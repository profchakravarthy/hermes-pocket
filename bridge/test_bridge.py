"""Smoke tests for Hermes Pocket Bridge (health, text prompt, and PTT PCM flow)."""

from __future__ import annotations

import json
from unittest.mock import AsyncMock, patch

from fastapi.testclient import TestClient

import bridge


def test_health_endpoint() -> None:
    client = TestClient(bridge.app)
    resp = client.get("/health")
    assert resp.status_code == 200
    body = resp.json()
    assert body["status"] == "ok"
    assert body["audio_format"]["sample_rate"] == 16000
    assert body["audio_format"]["channels"] == 1
    assert body["audio_format"]["bits_per_sample"] == 16


def test_websocket_text_and_ptt_flow() -> None:
    bridge.config.stt_provider = "mock"
    bridge.config.tts_provider = "mock"
    bridge.config.auth_token = ""

    with patch.object(
        bridge,
        "query_hermes_agent",
        new=AsyncMock(return_value="All systems nominal on your tailnet."),
    ):
        client = TestClient(bridge.app)
        with client.websocket_connect("/ws") as ws:
            hello = json.loads(ws.receive_text())
            assert hello["type"] == "hello"
            assert hello["sample_rate"] == 16000

            # 1. Text prompt flow
            ws.send_text(json.dumps({"type": "text", "text": "Status check"}))
            assert json.loads(ws.receive_text()) == {"type": "state", "state": "thinking"}
            reply = json.loads(ws.receive_text())
            assert reply["type"] == "reply"
            assert reply["text"] == "All systems nominal on your tailnet."
            assert json.loads(ws.receive_text()) == {"type": "state", "state": "speaking"}
            audio_start = json.loads(ws.receive_text())
            assert audio_start["type"] == "audio_start"
            assert audio_start["sample_rate"] == 16000

            pcm_received = bytearray()
            while True:
                msg = ws.receive()
                if msg.get("bytes") is not None:
                    pcm_received.extend(msg["bytes"])
                elif msg.get("text") is not None:
                    ev = json.loads(msg["text"])
                    if ev["type"] == "audio_end":
                        break
            assert len(pcm_received) == audio_start["total_bytes"]
            assert json.loads(ws.receive_text()) == {"type": "state", "state": "idle"}

            # 2. Push-to-talk 16 kHz mono PCM flow
            ws.send_text(json.dumps({"type": "audio_start", "sample_rate": 16000}))
            ws.send_bytes(b"\x01\x00" * 1600)  # 100 ms of PCM
            ws.send_text(json.dumps({"type": "audio_end"}))

            assert json.loads(ws.receive_text()) == {"type": "state", "state": "thinking"}
            transcript = json.loads(ws.receive_text())
            assert transcript["type"] == "transcript"
            assert "Mock transcription" in transcript["text"]
            assert json.loads(ws.receive_text()) == {"type": "state", "state": "thinking"}
            reply2 = json.loads(ws.receive_text())
            assert reply2["type"] == "reply"
            assert json.loads(ws.receive_text()) == {"type": "state", "state": "speaking"}
            audio_start2 = json.loads(ws.receive_text())
            assert audio_start2["type"] == "audio_start"

            while True:
                msg = ws.receive()
                if msg.get("text") is not None:
                    ev = json.loads(msg["text"])
                    if ev["type"] == "audio_end":
                        break
            assert json.loads(ws.receive_text()) == {"type": "state", "state": "idle"}


def test_resample_24k_to_16k() -> None:
    pcm_24k = bridge.generate_mock_chime_pcm(sample_rate=24000, duration_s=0.1)
    pcm_16k = bridge.resample_s16le_mono(pcm_24k, 24000, 16000)
    # 0.1s at 16 kHz * 2 bytes = 3200 bytes
    assert abs(len(pcm_16k) - 3200) <= 4
