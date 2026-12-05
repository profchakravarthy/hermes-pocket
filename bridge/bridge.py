"""Hermes Pocket Bridge Service.

Lightweight FastAPI + WebSocket bridge that lets a Waveshare
ESP32-S3-Touch-AMOLED-1.75 device talk to a standalone Hermes Agent over
Tailscale.

Endpoints:
  GET  /health  - Bridge status, audio format, and upstream Hermes health
  WS   /ws      - Bidirectional text + 16 kHz mono s16le PCM voice protocol
"""

from __future__ import annotations

import array
import asyncio
import io
import json
import logging
import math
import os
import shutil
import subprocess
import tempfile
import time
import wave
from dataclasses import dataclass, field
from typing import Any

import httpx
import numpy as np
import uvicorn
from dotenv import load_dotenv
from fastapi import FastAPI, Query, WebSocket, WebSocketDisconnect
from fastapi.responses import JSONResponse

load_dotenv()


# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------

def _env_int(name: str, default: int) -> int:
    raw = os.getenv(name, "").strip()
    if not raw:
        return default
    try:
        return int(raw)
    except ValueError:
        return default


def _env_float(name: str, default: float) -> float:
    raw = os.getenv(name, "").strip()
    if not raw:
        return default
    try:
        return float(raw)
    except ValueError:
        return default


@dataclass
class BridgeConfig:
    host: str = field(default_factory=lambda: os.getenv("HOST", "0.0.0.0"))
    port: int = field(default_factory=lambda: _env_int("PORT", 8765))
    log_level: str = field(default_factory=lambda: os.getenv("LOG_LEVEL", "INFO").upper())
    auth_token: str = field(default_factory=lambda: os.getenv("BRIDGE_AUTH_TOKEN", "").strip())

    # Hermes Agent upstream
    hermes_url: str = field(
        default_factory=lambda: os.getenv(
            "HERMES_URL", "http://127.0.0.1:8642/v1/chat/completions"
        ).strip()
    )
    hermes_api_key: str = field(
        default_factory=lambda: os.getenv("HERMES_API_KEY", "").strip()
    )
    hermes_model: str = field(
        default_factory=lambda: os.getenv("HERMES_MODEL", "hermes-agent").strip()
    )
    hermes_system_prompt: str = field(
        default_factory=lambda: os.getenv(
            "HERMES_SYSTEM_PROMPT",
            (
                "You are Hermes Pocket, a concise voice assistant running on a "
                "circular wearable ESP32-S3 smartwatch. Keep replies brief, clear, "
                "and conversational (1-3 sentences unless asked for detail)."
            ),
        ).strip()
    )
    hermes_timeout_s: float = field(
        default_factory=lambda: _env_float("HERMES_TIMEOUT_SECONDS", 60.0)
    )
    hermes_max_history: int = field(
        default_factory=lambda: _env_int("HERMES_MAX_HISTORY", 10)
    )

    # Audio format
    sample_rate: int = field(default_factory=lambda: _env_int("AUDIO_SAMPLE_RATE", 16000))
    channels: int = field(default_factory=lambda: _env_int("AUDIO_CHANNELS", 1))
    bits_per_sample: int = field(default_factory=lambda: _env_int("AUDIO_BITS_PER_SAMPLE", 16))
    audio_chunk_bytes: int = field(default_factory=lambda: _env_int("AUDIO_CHUNK_BYTES", 4096))

    # STT (local faster-whisper — no API key required)
    stt_provider: str = field(
        default_factory=lambda: os.getenv("STT_PROVIDER", "faster_whisper").strip().lower()
    )
    stt_model: str = field(
        default_factory=lambda: (
            os.getenv("STT_MODEL", "").strip()
            or os.getenv("STT_LOCAL_MODEL", "").strip()
            or "base"
        )
    )
    stt_device: str = field(
        default_factory=lambda: (
            os.getenv("STT_DEVICE", "").strip()
            or os.getenv("STT_LOCAL_DEVICE", "").strip()
            or "cpu"
        )
    )
    stt_compute_type: str = field(
        default_factory=lambda: (
            os.getenv("STT_COMPUTE_TYPE", "").strip()
            or os.getenv("STT_LOCAL_COMPUTE_TYPE", "").strip()
            or "int8"
        )
    )
    stt_language: str = field(default_factory=lambda: os.getenv("STT_LANGUAGE", "en").strip())

    # TTS (no-key edge-tts or local piper-tts -> ffmpeg -> 16 kHz mono s16le PCM)
    tts_provider: str = field(
        default_factory=lambda: os.getenv("TTS_PROVIDER", "edge").strip().lower()
    )
    edge_tts_voice: str = field(
        default_factory=lambda: os.getenv("EDGE_TTS_VOICE", "en-GB-RyanNeural").strip()
    )
    piper_bin: str = field(default_factory=lambda: os.getenv("PIPER_BIN", "piper").strip())
    piper_model_path: str = field(
        default_factory=lambda: os.getenv("PIPER_MODEL_PATH", "").strip()
    )


config = BridgeConfig()

logging.basicConfig(
    level=getattr(logging, config.log_level, logging.INFO),
    format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
)
logger = logging.getLogger("hermes-bridge")

app = FastAPI(title="Hermes Pocket Bridge", version="1.0.0")
_active_clients: set[WebSocket] = set()
_start_time = time.time()
_faster_whisper_model: Any = None


# ---------------------------------------------------------------------------
# Audio Helpers (16 kHz mono s16le PCM)
# ---------------------------------------------------------------------------

def pcm_to_wav_bytes(
    pcm_data: bytes,
    sample_rate: int = 16000,
    channels: int = 1,
    bits_per_sample: int = 16,
) -> bytes:
    """Wrap raw signed little-endian PCM bytes in a standard RIFF WAV container."""
    buf = io.BytesIO()
    with wave.open(buf, "wb") as wf:
        wf.setnchannels(channels)
        wf.setsampwidth(bits_per_sample // 8)
        wf.setframerate(sample_rate)
        wf.writeframes(pcm_data)
    return buf.getvalue()


def resample_s16le_mono(pcm_data: bytes, src_rate: int, dst_rate: int) -> bytes:
    """Resample 16-bit signed little-endian mono PCM using linear interpolation."""
    if src_rate <= 0 or dst_rate <= 0 or src_rate == dst_rate or len(pcm_data) < 4:
        return pcm_data

    # Ensure even byte length for int16 samples
    usable_len = len(pcm_data) - (len(pcm_data) % 2)
    src = array.array("h")
    src.frombytes(pcm_data[:usable_len])
    src_len = len(src)
    if src_len < 2:
        return pcm_data

    ratio = src_rate / dst_rate
    dst_len = max(1, int(round(src_len / ratio)))
    dst = array.array("h", [0] * dst_len)

    for i in range(dst_len):
        pos = i * ratio
        idx = int(pos)
        frac = pos - idx
        if idx + 1 < src_len:
            sample = src[idx] + frac * (src[idx + 1] - src[idx])
        else:
            sample = src[src_len - 1]
        if sample > 32767:
            sample = 32767
        elif sample < -32768:
            sample = -32768
        dst[i] = int(sample)

    return dst.tobytes()


def wav_bytes_to_pcm_16k_mono(wav_data: bytes, target_rate: int = 16000) -> bytes:
    """Decode WAV bytes into 16-bit signed LE mono PCM at target_rate."""
    with wave.open(io.BytesIO(wav_data), "rb") as wf:
        channels = wf.getnchannels()
        sampwidth = wf.getsampwidth()
        framerate = wf.getframerate()
        frames = wf.readframes(wf.getnframes())

    if sampwidth != 2:
        raise ValueError(f"Unsupported WAV sample width: {sampwidth * 8}-bit")

    samples = array.array("h")
    samples.frombytes(frames)

    if channels > 1:
        mono = array.array("h")
        for i in range(0, len(samples) - channels + 1, channels):
            avg = sum(samples[i : i + channels]) // channels
            mono.append(max(-32768, min(32767, avg)))
        pcm = mono.tobytes()
    else:
        pcm = samples.tobytes()

    if framerate != target_rate:
        pcm = resample_s16le_mono(pcm, framerate, target_rate)
    return pcm


def generate_mock_chime_pcm(sample_rate: int = 16000, duration_s: float = 0.25) -> bytes:
    """Generate a gentle two-tone 16 kHz mono s16le chime for mock TTS testing."""
    num_samples = int(sample_rate * duration_s)
    half = num_samples // 2
    samples = array.array("h")
    for i in range(num_samples):
        freq = 587.33 if i < half else 880.0  # D5 -> A5
        t = i / sample_rate
        env = math.sin(math.pi * (i % half) / max(1, half))
        val = int(6000 * env * math.sin(2.0 * math.pi * freq * t))
        samples.append(val)
    return samples.tobytes()


# ---------------------------------------------------------------------------
# Speech-to-Text (STT)
# ---------------------------------------------------------------------------

async def transcribe_pcm(
    pcm_data: bytes,
    sample_rate: int = 16000,
    channels: int = 1,
    bits_per_sample: int = 16,
) -> str:
    """Convert incoming 16 kHz mono PCM audio to text."""
    if not pcm_data:
        return ""

    if sample_rate != config.sample_rate:
        pcm_data = resample_s16le_mono(pcm_data, sample_rate, config.sample_rate)
        sample_rate = config.sample_rate

    provider = config.stt_provider
    if provider == "mock":
        duration = len(pcm_data) / float(sample_rate * channels * (bits_per_sample // 8))
        return f"Mock transcription ({duration:.1f}s of audio)"

    if provider in ("faster_whisper", "faster-whisper", "local"):
        return await asyncio.to_thread(_transcribe_faster_whisper, pcm_data, sample_rate)

    raise ValueError(
        f"Unsupported STT_PROVIDER: {provider!r} (expected 'faster_whisper' or 'mock')"
    )


def _transcribe_faster_whisper(pcm_data: bytes, sample_rate: int) -> str:
    global _faster_whisper_model
    from faster_whisper import WhisperModel  # type: ignore[import-not-found]

    if _faster_whisper_model is None:
        logger.info(
            "Loading faster-whisper model=%s device=%s compute_type=%s",
            config.stt_model,
            config.stt_device,
            config.stt_compute_type,
        )
        _faster_whisper_model = WhisperModel(
            config.stt_model,
            device=config.stt_device,
            compute_type=config.stt_compute_type,
        )

    usable_len = len(pcm_data) - (len(pcm_data) % 2)
    if usable_len <= 0:
        return ""

    # Bypass faster-whisper's PyAV decode_audio() by feeding a normalized
    # 16 kHz mono float32 NumPy array directly into WhisperModel.transcribe().
    audio = np.frombuffer(pcm_data[:usable_len], dtype="<i2").astype(np.float32) / 32768.0
    if sample_rate != 16000 and sample_rate > 0 and audio.size > 1:
        target_len = max(1, int(round(audio.size * 16000.0 / sample_rate)))
        x_old = np.linspace(0.0, 1.0, num=audio.size, endpoint=False)
        x_new = np.linspace(0.0, 1.0, num=target_len, endpoint=False)
        audio = np.interp(x_new, x_old, audio).astype(np.float32)

    segments, _ = _faster_whisper_model.transcribe(
        audio,
        language=config.stt_language or None,
        vad_filter=True,
    )
    return " ".join(seg.text.strip() for seg in segments).strip()


# ---------------------------------------------------------------------------
# Hermes Agent Client
# ---------------------------------------------------------------------------

async def query_hermes_agent(
    prompt: str,
    history: list[dict[str, str]],
) -> str:
    """Forward a user prompt to the local Hermes Agent endpoint and return its text reply."""
    headers = {"Content-Type": "application/json"}
    if config.hermes_api_key:
        headers["Authorization"] = f"Bearer {config.hermes_api_key}"

    messages: list[dict[str, str]] = []
    if config.hermes_system_prompt:
        messages.append({"role": "system", "content": config.hermes_system_prompt})
    messages.extend(history[-(config.hermes_max_history * 2) :])
    messages.append({"role": "user", "content": prompt})

    # Standard OpenAI-compatible payload used by Hermes Agent (`hermes gateway`)
    payload: dict[str, Any] = {
        "model": config.hermes_model,
        "messages": messages,
        "stream": False,
    }

    async with httpx.AsyncClient(timeout=config.hermes_timeout_s) as client:
        resp = await client.post(config.hermes_url, headers=headers, json=payload)
        resp.raise_for_status()
        data = resp.json()

    # OpenAI Chat Completions format
    if isinstance(data, dict):
        choices = data.get("choices")
        if isinstance(choices, list) and choices:
            message = choices[0].get("message") or {}
            content = message.get("content")
            if isinstance(content, str):
                return content.strip()
        # Fallback for custom Hermes endpoints returning {"reply": ...} or {"response": ...}
        for key in ("reply", "response", "text", "output", "message"):
            val = data.get(key)
            if isinstance(val, str) and val.strip():
                return val.strip()

    raise ValueError(f"Unexpected response format from Hermes Agent: {data!r}")


# ---------------------------------------------------------------------------
# Text-to-Speech (TTS) -> 16 kHz mono s16le PCM
# ---------------------------------------------------------------------------

async def synthesize_tts_pcm(text: str) -> bytes:
    """Convert reply text into 16 kHz, 16-bit signed LE mono PCM bytes."""
    clean_text = text.strip()
    if not clean_text:
        return b""

    provider = config.tts_provider
    if provider == "none":
        return b""
    if provider == "mock":
        return generate_mock_chime_pcm(config.sample_rate)

    if provider in ("edge", "edge-tts", "edge_tts"):
        return await _synthesize_edge_tts(clean_text)

    if provider in ("piper", "piper-tts", "piper_tts"):
        return await asyncio.to_thread(_synthesize_piper, clean_text)

    raise ValueError(
        f"Unsupported TTS_PROVIDER: {provider!r} (expected 'edge', 'piper', 'mock', or 'none')"
    )


def _ffmpeg_to_pcm_16k_mono(audio_bytes: bytes) -> bytes:
    """Pipe arbitrary encoded audio (MP3/WAV) through ffmpeg into 16 kHz mono s16le PCM."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg is required on PATH to convert TTS audio to 16 kHz mono PCM")

    proc = subprocess.run(
        [
            ffmpeg,
            "-hide_banner",
            "-loglevel",
            "error",
            "-i",
            "pipe:0",
            "-f",
            "s16le",
            "-acodec",
            "pcm_s16le",
            "-ar",
            str(config.sample_rate),
            "-ac",
            str(config.channels),
            "pipe:1",
        ],
        input=audio_bytes,
        capture_output=True,
        check=True,
        timeout=30,
    )
    return proc.stdout


def _synthesize_piper(text: str) -> bytes:
    if not config.piper_model_path:
        raise ValueError("PIPER_MODEL_PATH must be set when TTS_PROVIDER=piper")
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tmp:
        wav_path = tmp.name
    try:
        subprocess.run(
            [config.piper_bin, "--model", config.piper_model_path, "--output_file", wav_path],
            input=text.encode("utf-8"),
            capture_output=True,
            check=True,
            timeout=30,
        )
        with open(wav_path, "rb") as f:
            wav_bytes = f.read()
        if shutil.which("ffmpeg"):
            return _ffmpeg_to_pcm_16k_mono(wav_bytes)
        return wav_bytes_to_pcm_16k_mono(wav_bytes, target_rate=config.sample_rate)
    finally:
        if os.path.exists(wav_path):
            os.remove(wav_path)


async def _synthesize_edge_tts(text: str) -> bytes:
    import edge_tts  # type: ignore[import-not-found]

    communicate = edge_tts.Communicate(text, config.edge_tts_voice)
    mp3_chunks: list[bytes] = []
    async for chunk in communicate.stream():
        if chunk.get("type") == "audio":
            mp3_chunks.append(chunk["data"])
    mp3_bytes = b"".join(mp3_chunks)
    if not mp3_bytes:
        return b""

    return await asyncio.to_thread(_ffmpeg_to_pcm_16k_mono, mp3_bytes)


# ---------------------------------------------------------------------------
# FastAPI Routes
# ---------------------------------------------------------------------------

@app.get("/health")
async def health() -> JSONResponse:
    """Health check endpoint for monitoring and device diagnostics."""
    hermes_reachable = False
    try:
        # Derive base URL (e.g. http://127.0.0.1:8642) for a fast connectivity probe
        parts = httpx.URL(config.hermes_url)
        probe_url = f"{parts.scheme}://{parts.netloc.decode('ascii')}/health"
        async with httpx.AsyncClient(timeout=2.0) as client:
            r = await client.get(probe_url)
            hermes_reachable = r.status_code < 500
    except Exception:
        hermes_reachable = False

    return JSONResponse(
        {
            "status": "ok",
            "service": "hermes-pocket-bridge",
            "uptime_seconds": round(time.time() - _start_time, 1),
            "active_clients": len(_active_clients),
            "hermes_url": config.hermes_url,
            "hermes_reachable": hermes_reachable,
            "stt_provider": config.stt_provider,
            "tts_provider": config.tts_provider,
            "audio_format": {
                "sample_rate": config.sample_rate,
                "channels": config.channels,
                "bits_per_sample": config.bits_per_sample,
                "encoding": "pcm_s16le",
            },
        }
    )


async def _send_json(ws: WebSocket, payload: dict[str, Any]) -> None:
    await ws.send_text(json.dumps(payload, separators=(",", ":")))


async def _handle_prompt_turn(
    ws: WebSocket,
    user_text: str,
    history: list[dict[str, str]],
    want_tts: bool = True,
) -> None:
    """Query Hermes Agent for user_text, emit reply JSON, and stream 16 kHz PCM TTS."""
    await _send_json(ws, {"type": "state", "state": "thinking"})

    try:
        reply_text = await query_hermes_agent(user_text, history)
    except Exception as exc:
        logger.exception("Hermes Agent request failed")
        await _send_json(
            ws,
            {"type": "error", "message": f"Hermes error: {exc}"},
        )
        await _send_json(ws, {"type": "state", "state": "idle"})
        return

    history.append({"role": "user", "content": user_text})
    history.append({"role": "assistant", "content": reply_text})
    if len(history) > config.hermes_max_history * 2:
        del history[: len(history) - config.hermes_max_history * 2]

    await _send_json(
        ws,
        {
            "type": "reply",
            "user_text": user_text,
            "text": reply_text,
        },
    )

    if want_tts and config.tts_provider != "none":
        try:
            pcm_audio = await synthesize_tts_pcm(reply_text)
        except Exception as exc:
            logger.exception("TTS synthesis failed")
            await _send_json(
                ws,
                {"type": "error", "message": f"TTS error: {exc}"},
            )
            await _send_json(ws, {"type": "state", "state": "idle"})
            return

        if pcm_audio:
            # Ensure exact 16-bit sample alignment (raw s16le mono PCM, no WAV header)
            usable_len = len(pcm_audio) - (len(pcm_audio) % 2)
            pcm_audio = pcm_audio[:usable_len]

            await _send_json(ws, {"type": "state", "state": "speaking"})
            await _send_json(
                ws,
                {
                    "type": "audio_start",
                    "sample_rate": config.sample_rate,
                    "channels": config.channels,
                    "bits_per_sample": config.bits_per_sample,
                    "total_bytes": len(pcm_audio),
                },
            )
            chunk_size = 4096  # Fixed 4096-byte frames (128 ms @ 16 kHz s16le mono)
            for offset in range(0, len(pcm_audio), chunk_size):
                await ws.send_bytes(pcm_audio[offset : offset + chunk_size])
                # 20 ms inter-frame pacing prevents MicroLink lwIP TCP window overflow
                await asyncio.sleep(0.02)
            await _send_json(ws, {"type": "audio_end"})

    await _send_json(ws, {"type": "state", "state": "idle"})


@app.websocket("/ws")
async def websocket_endpoint(
    ws: WebSocket,
    token: str | None = Query(default=None),
) -> None:
    """Bidirectional WebSocket endpoint for ESP32-S3 Hermes Pocket devices."""
    if config.auth_token:
        header_auth = ws.headers.get("authorization", "")
        bearer = header_auth[7:].strip() if header_auth.lower().startswith("bearer ") else ""
        if token != config.auth_token and bearer != config.auth_token:
            await ws.close(code=4401, reason="Unauthorized")
            return

    await ws.accept()
    _active_clients.add(ws)
    client_addr = f"{ws.client.host}:{ws.client.port}" if ws.client else "unknown"
    logger.info("WebSocket client connected: %s (active=%d)", client_addr, len(_active_clients))

    history: list[dict[str, str]] = []
    audio_buf = bytearray()
    capturing_audio = False
    in_sample_rate = config.sample_rate
    in_channels = config.channels
    in_bits = config.bits_per_sample

    try:
        await _send_json(
            ws,
            {
                "type": "hello",
                "status": "ready",
                "sample_rate": config.sample_rate,
                "channels": config.channels,
                "bits_per_sample": config.bits_per_sample,
            },
        )

        while True:
            message = await ws.receive()
            msg_type = message.get("type")
            if msg_type == "websocket.disconnect":
                break

            # Raw 16 kHz mono PCM binary frames from ESP32-S3 push-to-talk
            raw_bytes = message.get("bytes")
            if raw_bytes is not None:
                if capturing_audio:
                    audio_buf.extend(raw_bytes)
                else:
                    # Tolerate clients that stream PCM without an explicit audio_start
                    capturing_audio = True
                    audio_buf.extend(raw_bytes)
                continue

            raw_text = message.get("text")
            if raw_text is None:
                continue

            try:
                event = json.loads(raw_text)
            except json.JSONDecodeError:
                # Allow plain-text prompts for quick CLI/wscat testing
                plain = raw_text.strip()
                if plain:
                    await _handle_prompt_turn(ws, plain, history, want_tts=True)
                continue

            ev_type = str(event.get("type", "")).lower()

            if ev_type == "ping":
                await _send_json(ws, {"type": "pong", "ts": int(time.time())})

            elif ev_type == "text":
                prompt = str(event.get("text", "")).strip()
                want_tts = bool(event.get("tts", True))
                if not prompt:
                    await _send_json(ws, {"type": "error", "message": "Empty text prompt"})
                    continue
                logger.info("Text prompt from %s: %s", client_addr, prompt)
                await _handle_prompt_turn(ws, prompt, history, want_tts=want_tts)

            elif ev_type == "audio_start":
                audio_buf.clear()
                capturing_audio = True
                in_sample_rate = int(event.get("sample_rate", config.sample_rate))
                in_channels = int(event.get("channels", config.channels))
                in_bits = int(event.get("bits_per_sample", config.bits_per_sample))
                logger.info(
                    "PTT audio_start from %s (%d Hz, %d ch, %d-bit)",
                    client_addr,
                    in_sample_rate,
                    in_channels,
                    in_bits,
                )

            elif ev_type == "audio_end":
                capturing_audio = False
                pcm_bytes = bytes(audio_buf)
                audio_buf.clear()
                want_tts = bool(event.get("tts", True))
                logger.info("PTT audio_end from %s (%d bytes)", client_addr, len(pcm_bytes))

                if len(pcm_bytes) < 640:  # < 20 ms at 16 kHz s16le
                    await _send_json(ws, {"type": "error", "message": "Audio too short"})
                    await _send_json(ws, {"type": "state", "state": "idle"})
                    continue

                await _send_json(ws, {"type": "state", "state": "thinking"})
                try:
                    transcript = await transcribe_pcm(
                        pcm_bytes,
                        sample_rate=in_sample_rate,
                        channels=in_channels,
                        bits_per_sample=in_bits,
                    )
                except Exception as exc:
                    logger.exception("STT failed")
                    await _send_json(ws, {"type": "error", "message": f"STT error: {exc}"})
                    await _send_json(ws, {"type": "state", "state": "idle"})
                    continue

                if not transcript:
                    await _send_json(ws, {"type": "error", "message": "No speech detected"})
                    await _send_json(ws, {"type": "state", "state": "idle"})
                    continue

                logger.info("Transcript from %s: %s", client_addr, transcript)
                await _send_json(ws, {"type": "transcript", "text": transcript})
                await _handle_prompt_turn(ws, transcript, history, want_tts=want_tts)

            elif ev_type == "cancel":
                capturing_audio = False
                audio_buf.clear()
                await _send_json(ws, {"type": "state", "state": "idle"})

            elif ev_type == "clear_history":
                history.clear()
                await _send_json(ws, {"type": "history_cleared"})

            else:
                await _send_json(
                    ws, {"type": "error", "message": f"Unknown message type: {ev_type}"}
                )

    except WebSocketDisconnect:
        logger.info("WebSocket client disconnected: %s", client_addr)
    except Exception:
        logger.exception("Unexpected WebSocket error for %s", client_addr)
    finally:
        _active_clients.discard(ws)


if __name__ == "__main__":
    uvicorn.run(
        "bridge:app",
        host=config.host,
        port=config.port,
        log_level=config.log_level.lower(),
    )
