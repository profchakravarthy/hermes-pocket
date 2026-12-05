# Hermes Pocket

A standalone voice and touch client for **Hermes Agent** over **Tailscale**, running on the **Waveshare ESP32-S3-Touch-AMOLED-1.75** circular wearable display.

<p align="center">
  <img src="docs/images/hermes-pocket-device.jpg" alt="Hermes Pocket running on Waveshare ESP32-S3-Touch-AMOLED-1.75" width="380" />
</p>

> **Want to recreate this build from scratch with an AI coding agent?** See the companion **[Step-by-Step Prompt Guide](docs/PROMPT_GUIDE.md)**, which distills every prompt and real-world bug fix from building this project into clean, copy-pasteable prompts.

---

## Table of Contents

1. [What Is Implemented](#what-is-implemented)
2. [System Architecture](#system-architecture)
3. [Repository Structure](#repository-structure)
4. [Hardware Specifications & Pin/Bus Usage](#hardware-specifications--pinbus-usage)
5. [Part 1: Bridge Setup (`/bridge`)](#part-1-bridge-setup-bridge)
6. [Part 2: Firmware Build, Configuration & Flashing (`/firmware`)](#part-2-firmware-build-configuration--flashing-firmware)
7. [On-Device 5-Screen Circular UI](#on-device-5-screen-circular-ui)
8. [WebSocket Protocol (`/ws`)](#websocket-protocol-ws)
9. [Customizing the Hologram Portrait](#customizing-the-hologram-portrait)
10. [Troubleshooting](#troubleshooting)

---

## What Is Implemented

- **Direct ESP32-S3 Tailscale Connectivity:** Uses vendored [TailTiny v3.3.0](https://github.com/asimmimx/tailtiny) (`WireGuard` + `DERP` relay + `STUN` + `DISCO`) directly on the ESP32-S3 so the wearable reaches your Hermes host across NAT/CGNAT without exposing any public ports.
- **100% No-Key / Local Speech Bridge (`bridge/bridge.py`):**
  - **STT:** Local [`faster-whisper`](https://github.com/SYSTRAN/faster-whisper) (`base`, `cpu`, `int8`) fed directly with a normalized `float32` NumPy array from raw 16 kHz s16le PCM (bypassing PyAV for Python 3.14+ compatibility).
  - **LLM Upstream:** Forwards prompts with per-session conversation history to an OpenAI-compatible Hermes Agent endpoint (default `http://127.0.0.1:8642/v1/chat/completions`), with fallback parsing for `reply` / `response` / `text` / `output` / `message` fields.
  - **TTS:** [`edge-tts`](https://github.com/rany2/edge-tts) (`en-GB-RyanNeural`, no API key) or optional offline [`piper-tts`](https://github.com/rhasspy/piper), piped through `ffmpeg` to raw 16 kHz, 16-bit signed little-endian mono PCM (no WAV header) and streamed in paced 4096-byte frames.
- **Jitter-Free PSRAM Audio Pipeline (`firmware/main/audio_mgr.c`):**
  - **PTT Capture:** Records up to **320 KB** (~10 s @ 16 kHz 16-bit mono) locally into PSRAM while PTT is held, then uploads in paced 4096-byte chunks interleaved with WebSocket Ping/Pong servicing so uploads never stall or drop `audio_end`.
  - **TTS Playback:** Accumulates complete incoming TTS utterances into a **1 MB PSRAM buffer** (~32.7 s) until `audio_end`, then plays seamlessly at 1.0x speed from a Core 1 FreeRTOS task with L+R stereo duplication on the shared 2-channel I2S duplex bus, muting the ES8311 amplifier on completion.
- **5-Screen Circular LVGL 9.6 UI (`firmware/main/ui_manager.c`):**
  - 3D hologram female cyberbot watch face (`320×320` RGB565 in Flash XIP) with circular HUD ring, scanlines, floating animation, state-reactive feedback, and real-time audio-reactive lip-sync driven by 32 ms RMS amplitude atomics.
  - On-device 2.4 GHz Wi-Fi scanner + manual entry with a round-screen-safe `368×184` keyboard, NVS credential persistence, and live `tailtiny_rebind()` reconnection without rebooting.
  - 4 configurable Quick Ask preset prompts, scrollable Chat history (up to 16 messages), and Settings (Tailscale switch, live IPs/peer count, brightness slider, volume slider, AXP2101 battery monitor).

---

## System Architecture

### End-to-End Topology

```mermaid
flowchart LR
    subgraph Device["Waveshare ESP32-S3-Touch-AMOLED-1.75"]
        UI["LVGL 9.6 UI (Core 0)<br/>5-Tile Circular Screen + Lip-Sync"]
        AUDIO["Audio Manager (Core 1)<br/>ES7210 Mic / ES8311 Spk<br/>320 KB PTT + 1 MB TTS PSRAM"]
        WORKER["App Worker & HW Monitor<br/>BOOT GPIO 0 / AXP2101 / NVS"]
        WS["RFC 6455 WebSocket Client<br/>hermes_ws.c (Core 1)"]
        TT["TailTiny v3.3.0<br/>WireGuard + DERP + SNTP"]
    end

    subgraph Net["Network"]
        WIFI["2.4 GHz Wi-Fi + NTP<br/>pool.ntp.org"]
        TS["Tailscale Tailnet<br/>Direct UDP or DERP Relay"]
    end

    subgraph Host["Hermes Host (Linux / Mac)"]
        BRIDGE["bridge.py (FastAPI :8765)<br/>GET /health | WS /ws"]
        STT["faster-whisper (Local CPU)<br/>NumPy float32 (No PyAV)"]
        TTS["edge-tts or piper-tts<br/>+ ffmpeg s16le 16 kHz mono"]
        HERMES["Hermes Agent<br/>/v1/chat/completions (:8642)"]
    end

    UI <-->|"Non-blocking queue<br/>+ spinlock shadows"| WORKER
    AUDIO -.->|"atomic_int s_speech_level<br/>(32 ms RMS)"| UI
    WORKER <--> AUDIO
    WORKER <--> WS
    WS <--> TT
    TT <--> WIFI
    WIFI <--> TS
    TS <-->|"ws://TAILSCALE_IP:8765/ws"| BRIDGE
    BRIDGE <--> STT
    BRIDGE <--> HERMES
    BRIDGE <--> TTS
```

### Push-to-Talk & TTS Lip-Sync Sequence

```mermaid
sequenceDiagram
    participant User
    participant UI as LVGL UI (Core 0)
    participant Audio as audio_mgr (Core 1)
    participant WS as hermes_ws (Core 1)
    participant Bridge as bridge.py (:8765)
    participant Hermes as Hermes Agent (:8642)

    User->>UI: Hold cyberbot face (200 ms) or BOOT (GPIO 0)
    UI->>Audio: APP_CMD_PTT_START (via app_worker queue)
    Note over Audio: Records ES7210 Left ch -> 320 KB PSRAM<br/>(no WebSocket traffic while holding)

    User->>UI: Release PTT
    UI->>Audio: APP_CMD_PTT_STOP -> returns PSRAM PCM buffer
    UI->>WS: hermes_ws_upload_ptt_pcm(pcm, len)
    WS->>Bridge: {"type":"audio_start", ...}
    loop 4096 B chunks @ 20 ms pace (interleaved with Ping/Pong)
        WS->>Bridge: Binary PCM frame
    end
    WS->>Bridge: {"type":"audio_end","tts":true}

    Bridge->>Bridge: faster-whisper STT (NumPy float32)
    Bridge->>WS: {"type":"transcript","text":"..."}
    WS->>UI: Add user bubble to Chats
    Bridge->>Hermes: POST /v1/chat/completions (with session history)
    Hermes-->>Bridge: Assistant reply text
    Bridge->>WS: {"type":"reply","user_text":"...","text":"..."}
    WS->>UI: Add Hermes bubble to Chats

    Bridge->>Bridge: edge-tts / piper-tts -> ffmpeg raw s16le 16 kHz mono
    Bridge->>WS: {"type":"state","state":"speaking"} + {"type":"audio_start"}
    loop 4096 B chunks @ 20 ms pace
        Bridge->>WS: Binary PCM frame
        WS->>Audio: Accumulate into 1 MB PSRAM buffer
    end
    Bridge->>WS: {"type":"audio_end"}
    WS->>Audio: Trigger playback_task

    loop 512 mono samples (32 ms) -> L+R stereo DMA
        Audio->>Audio: Compute smoothed RMS -> atomic s_speech_level (0..100)
        Audio->>Audio: esp_codec_dev_write() to ES8311
        UI->>UI: 50 ms lipsync_timer_cb scales mouth overlay
    end
    Audio->>Audio: Write silence + mute ES8311 + s_speech_level = 0
    Audio->>UI: Playback done -> HERMES_AVATAR_IDLE (pause lip-sync)
```

### ESP32-S3 Concurrency & Memory Layout

```mermaid
flowchart TD
    subgraph Core0["Core 0 — Display & Touch"]
        LVGL["LVGL 9.6 Task (10 KB stack in PSRAM)<br/>Double-buffered 48-line PSRAM draw buffers<br/>4096 B chunked QSPI DMA (queue depth = 2)"]
        T1["50 ms avatar_anim_timer_cb<br/>Drains spinlock telemetry shadows + HUD anim"]
        T2["50 ms lipsync_timer_cb<br/>Active ONLY in HERMES_AVATAR_SPEAKING"]
    end

    subgraph Core1["Core 1 — Real-Time Audio, App & Networking"]
        PLAY["audio_play (prio 7, 4 KB stack)<br/>Drains 1 MB PSRAM -> 2048 B internal DMA stereo"]
        CAP["audio_cap (prio 6, 4 KB stack)<br/>Reads 4096 B internal DMA -> 320 KB PSRAM"]
        APP["app_worker (prio 5, 6 KB stack)<br/>16-item FreeRTOS command queue (PTT/Wi-Fi/NVS)"]
        WST["hermes_ws (prio 5, 6 KB stack)<br/>TailTiny TCP + RFC 6455 RX/TX/Upload"]
        TSM["ts_mgr (prio 4, 6 KB stack)<br/>Wi-Fi + SNTP gate + TailTiny lifecycle"]
        HWM["hw_mon (prio 3, 4 KB stack)<br/>GPIO 0 PTT poll (30 ms) + AXP2101 (3 s)"]
        DERP["TailTiny DERP TLS Task<br/>CONFIG_ML_TASK_DERP_CORE=1"]
    end

    subgraph Mem["Memory Regions (ESP32-S3R8)"]
        SRAM["Internal SRAM / DMA<br/>Wi-Fi, lwIP, 4 KB QSPI DMA, 2-4 KB I2S DMA<br/>CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024"]
        PSRAM["8 MB Octal PSRAM<br/>1 MB TTS buf | 320 KB PTT rec | 320 KB WS upload<br/>32 KB WS RX/TX | LVGL framebuffers & stack"]
        FLASH["16 MB QIO Flash (XIP)<br/>204.8 KB cyberbot_hologram.c (320x320 RGB565)<br/>ota_0 (6 MB) | ota_1 (6 MB) | storage (3.875 MB)"]
    end

    LVGL -->|"app_request_* (non-blocking)"| APP
    HWM -->|"spinlock shadow writes"| T1
    PLAY -->|"atomic_store(s_speech_level)"| T2
```

---

## Repository Structure

```text
hermes-pocket/
├── README.md                          # This documentation
├── docs/
│   ├── PROMPT_GUIDE.md                # Step-by-step AI coding harness prompt guide
│   └── images/
│       └── hermes-pocket-device.jpg   # Hardware photo of the running device
├── bridge/
│   ├── bridge.py                      # FastAPI + WebSocket bridge (STT, Hermes, TTS)
│   ├── requirements.txt               # Python dependencies
│   ├── .env.example                   # Configuration template (copy to .env)
│   └── test_bridge.py                 # Pytest smoke tests (health, WS text/PTT, resampler)
└── firmware/
    ├── CMakeLists.txt                 # Registers external/tailtiny component
    ├── partitions.csv                 # 16 MB Flash partition table (6 MB ota_0/ota_1)
    ├── sdkconfig.defaults             # ESP32-S3R8, PSRAM, DMA, TailTiny & LVGL defaults
    ├── dependencies.lock              # Locked ESP Component Registry versions
    ├── assets/
    │   ├── cyberbot_hologram.png      # Source portrait image (swappable)
    │   └── convert_hologram.py        # Converts PNG/JPG -> circular-masked RGB565 C array
    ├── external/
    │   └── tailtiny/                  # Vendored TailTiny v3.3.0 (+ wireguard_lwip log patch)
    └── main/
        ├── CMakeLists.txt             # Main component sources & REQUIRES
        ├── idf_component.yml          # waveshare/esp32_s3_touch_amoled_1_75 ^3.0.1
        ├── Kconfig.projbuild          # menuconfig options (Network, Tailscale, Ask presets)
        ├── app_state.h                # Shared enums, limits, structs & action dispatchers
        ├── main.c                     # app_main, NVS settings, app_worker queue, hw_mon
        ├── tailscale_mgr.c / .h       # Wi-Fi STA, NVS Wi-Fi creds, SNTP gate, TailTiny, scan/rebind
        ├── hermes_ws.c / .h           # RFC 6455 WebSocket client over TailTiny TCP
        ├── audio_mgr.c / .h           # Shared 16 kHz stereo I2S duplex, ES8311/ES7210, PSRAM bufs, RMS
        ├── pmic_axp2101.c / .h        # AXP2101 I2C fuel gauge & VBAT reader
        ├── ui_manager.c / .h          # 5-tile LVGL 9.6 UI, circular keyboard, hologram & lip-sync
        └── cyberbot_hologram.c / .h   # Generated 320x320 RGB565 Flash-resident hologram image
```

### Vendored TailTiny Patch

`firmware/external/tailtiny` is vendored from TailTiny `v3.3.0` (`68351ae`) with two targeted patches in `components/tailtiny/components/wireguard_lwip/`:
- `CMakeLists.txt`: adds `log` to `REQUIRES`.
- `src/wireguardif.c`: sets `#define WG_DEBUG_LOGGING 0` (and guards `WG_DEBUG` with `esp_log_level_get`) so per-packet WireGuard debug logging over USB-Serial/JTAG never stalls the CPU or I2S audio task.

---

## Hardware Specifications & Pin/Bus Usage

Target board: **Waveshare ESP32-S3-Touch-AMOLED-1.75** (`ESP32-S3R8`, 240 MHz dual-core, 8 MB Octal PSRAM, 16 MB QIO Flash).

| Subsystem | Component | Implementation Details |
|---|---|---|
| Display | CO5300 466×466 QSPI AMOLED | `bsp_display_new()` with `max_transfer_sz = 4096`, `CONFIG_BSP_LCD_TRANS_QUEUE_DEPTH=2`, 2-pixel coordinate rounder callback (`co5300_rounder_event_cb`), LVGL 9.6 double-buffered 48-line PSRAM draw buffers |
| Touch | CST9217 capacitive touch | `bsp_touch_new()` with `mirror_x = 1`, `mirror_y = 1`, `swap_xy = 0`; 200 ms long-press threshold for PTT |
| Microphone | ES7210 ADC | Opened at 16000 Hz, 16-bit, 2-ch stereo (`I2S_MCLK_MULTIPLE_256`), 30 dB input gain; Left channel extracted to mono s16le PCM into 320 KB PSRAM buffer |
| Speaker | ES8311 Codec | Opened on shared 16000 Hz, 16-bit, 2-ch stereo I2S bus; each mono 16-bit TTS sample is duplicated `[s, s]` into a 2048 B DMA buffer; muted with trailing zero-fill when idle |
| PMIC / Battery | X-Powers AXP2101 | Shared BSP I2C bus at 7-bit address `0x34`; reads `STATUS1` (`0x00`), `STATUS2` (`0x01`), SoC (`0xA4`), and VBAT (`0x34`/`0x35`) every 3 s |
| Physical Button | `BOOT` (`GPIO 0`) | Active LOW with internal pull-up; 30 ms debounce in `hw_mon`; switches to Tile 0 and triggers PTT while held |

### Flash Partition Table (`firmware/partitions.csv`)

| Partition | Type | Subtype | Offset | Size |
|---|---|---|---|---|
| `nvs` | data | nvs | `0x9000` | 64 KB (`0x10000`) |
| `otadata` | data | ota | `0x19000` | 8 KB (`0x2000`) |
| `phy_init` | data | phy | `0x1B000` | 4 KB (`0x1000`) |
| `ota_0` | app | ota_0 | `0x20000` | 6 MB (`0x600000`) |
| `ota_1` | app | ota_1 | `0x620000` | 6 MB (`0x600000`) |
| `storage` | data | spiffs | `0xC20000` | 3.875 MB (`0x3E0000`) |

### NVS Namespaces

- `hermes_cfg`: persists `bright` (int32, `10..100`), `vol` (int32, `0..100`), and `ts_en` (uint8, `0` or `1`).
- `hermes_wifi`: persists `ssid` and `pass` entered on the on-device Wi-Fi screen. If present and non-empty, NVS credentials take priority over `sdkconfig` Wi-Fi defaults on boot.

---

## Part 1: Bridge Setup (`/bridge`)

Run `bridge/` on the machine that hosts your Hermes Agent and is connected to your Tailscale tailnet.

### Prerequisites

- Python **3.10+** (verified on Python 3.14 / 3.15)
- `ffmpeg` installed and available on `PATH` (required to transcode `edge-tts` MP3 or `piper` WAV to raw 16 kHz mono s16le PCM):
  - **Debian / Ubuntu:** `sudo apt update && sudo apt install -y ffmpeg`
  - **macOS:** `brew install ffmpeg`
- Tailscale running on the bridge host (`tailscale ip -4` gives you the `100.x.y.z` IP to put in firmware config)
- A running Hermes Agent endpoint (e.g. `hermes gateway` listening on `http://127.0.0.1:8642/v1/chat/completions`)

### Install & Run

```bash
cd bridge
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
cp .env.example .env
```

Edit `bridge/.env` with your local Hermes Agent URL/key and preferred speech settings, then start the server:

```bash
python bridge.py
```

Verify the service is healthy (from the host or another Tailscale device):

```bash
curl http://127.0.0.1:8765/health
```

Expected response shape:

```json
{
  "status": "ok",
  "service": "hermes-pocket-bridge",
  "uptime_seconds": 12.4,
  "active_clients": 0,
  "hermes_url": "http://127.0.0.1:8642/v1/chat/completions",
  "hermes_reachable": true,
  "stt_provider": "faster_whisper",
  "tts_provider": "edge",
  "audio_format": {
    "sample_rate": 16000,
    "channels": 1,
    "bits_per_sample": 16,
    "encoding": "pcm_s16le"
  }
}
```

### Run Bridge Smoke Tests

```bash
cd bridge
source .venv/bin/activate
pip install pytest
pytest test_bridge.py
```

### Bridge Environment Variables (`bridge/.env`)

| Variable | Default | Description |
|---|---|---|
| `HOST` | `0.0.0.0` | Bind address for Uvicorn |
| `PORT` | `8765` | TCP port for `GET /health` and `WS /ws` |
| `LOG_LEVEL` | `INFO` | Python logging level (`DEBUG`, `INFO`, `WARNING`, `ERROR`) |
| `BRIDGE_AUTH_TOKEN` | *(empty)* | Optional bearer token; if set, clients must pass `?token=...` or `Authorization: Bearer ...` |
| `HERMES_URL` | `http://127.0.0.1:8642/v1/chat/completions` | Upstream Hermes Agent HTTP endpoint |
| `HERMES_API_KEY` | *(empty)* | Optional `Authorization: Bearer` key sent to `HERMES_URL` |
| `HERMES_MODEL` | `hermes-agent` | `model` field sent in the Chat Completions payload |
| `HERMES_SYSTEM_PROMPT` | *(concise wearable prompt)* | System prompt prepended to every request |
| `HERMES_TIMEOUT_SECONDS` | `60` | HTTP request timeout to Hermes Agent |
| `HERMES_MAX_HISTORY` | `10` | Max user/assistant turn pairs kept per WebSocket session |
| `AUDIO_SAMPLE_RATE` | `16000` | PCM sample rate in Hz |
| `AUDIO_CHANNELS` | `1` | PCM channel count (`1` = mono) |
| `AUDIO_BITS_PER_SAMPLE` | `16` | PCM bit depth (`16` = s16le) |
| `AUDIO_CHUNK_BYTES` | `4096` | Configured chunk size metadata (outbound WS frames are fixed at 4096 bytes / 128 ms with 20 ms pacing) |
| `STT_PROVIDER` | `faster_whisper` | `faster_whisper` (`faster-whisper`, `local`) or `mock` |
| `STT_MODEL` | `base` | Whisper model size (`tiny`, `base`, `small`, etc.; first run downloads from Hugging Face) |
| `STT_DEVICE` | `cpu` | `cpu` or `cuda` |
| `STT_COMPUTE_TYPE` | `int8` | CTranslate2 quantization (`int8`, `float16`, `float32`) |
| `STT_LANGUAGE` | `en` | ISO language code, or empty for auto-detect |
| `TTS_PROVIDER` | `edge` | `edge` (no API key, uses Microsoft Edge neural TTS), `piper` (fully offline), `mock` (chime), or `none` |
| `EDGE_TTS_VOICE` | `en-GB-RyanNeural` | Voice name for `edge-tts` |
| `PIPER_BIN` | `piper` | Path to `piper` CLI binary when `TTS_PROVIDER=piper` |
| `PIPER_MODEL_PATH` | *(empty)* | Path to `.onnx` voice model when `TTS_PROVIDER=piper` |

> **Firewall note:** Ensure your bridge host allows inbound TCP on port `8765` over the `tailscale0` interface (e.g., `sudo ufw allow in on tailscale0 to any port 8765 proto tcp`).

---

## Part 2: Firmware Build, Configuration & Flashing (`/firmware`)

### Prerequisites

- **ESP-IDF v5.5** (tested with ESP-IDF v5.5.4) installed locally (e.g. `~/esp/esp-idf`)
- A **USB-C data cable** (not a charge-only cable) connecting your computer to the Waveshare ESP32-S3-Touch-AMOLED-1.75
- A **Tailscale Auth Key** (`tskey-auth-...`) generated from the [Tailscale Admin Console → Settings → Keys](https://login.tailscale.com/admin/settings/keys) (reusable keys are convenient during development)
- Your bridge host's **Tailscale IPv4 address** (`100.x.y.z`, from `tailscale ip -4`)

### Step 1: Activate ESP-IDF

```bash
source ~/esp/esp-idf/export.sh
cd firmware
```

### Step 2: Set Target (First-Time Setup Only)

```bash
idf.py set-target esp32s3
```

> **Caution:** Only run `idf.py set-target esp32s3` once on a fresh checkout. Running it again regenerates `firmware/sdkconfig` from `sdkconfig.defaults` and clears your saved Wi-Fi / Tailscale credentials in `sdkconfig`.

### Step 3: Configure Credentials via `menuconfig`

```bash
idf.py menuconfig
```

Navigate to **Hermes Pocket Configuration → Network & Tailscale** and set:

| Menu Item | Kconfig Symbol | Value |
|---|---|---|
| Wi-Fi SSID | `CONFIG_HERMES_WIFI_SSID` | Your 2.4 GHz Wi-Fi network name (optional if you prefer configuring on-device) |
| Wi-Fi Password | `CONFIG_HERMES_WIFI_PASSWORD` | Your Wi-Fi password |
| Tailscale Auth Key | `CONFIG_HERMES_TAILSCALE_AUTH_KEY` | `tskey-auth-...` |
| Tailscale Device Hostname | `CONFIG_HERMES_DEVICE_NAME` | Default: `hermes-pocket` |
| Hermes Tailscale IP (100.x.y.z) | `CONFIG_HERMES_TAILSCALE_IP` | Your bridge host's `100.x.y.z` IP |
| Hermes Bridge Port | `CONFIG_HERMES_BRIDGE_PORT` | Default: `8765` |
| Hermes Bridge Auth Token | `CONFIG_HERMES_BRIDGE_AUTH_TOKEN` | Optional; must match `BRIDGE_AUTH_TOKEN` in `bridge/.env` if set |

Optionally customize the 4 one-tap buttons under **Hermes Pocket Configuration → Ask Screen Preset Prompts** (`CONFIG_HERMES_PRESET_1_LABEL` .. `CONFIG_HERMES_PRESET_4_PROMPT`).

Press `S` to save to `firmware/sdkconfig` (which is git-ignored) and `Q` to quit.

### Step 4: Build the Firmware

```bash
idf.py build
```

A clean build produces `firmware/build/hermes_pocket.bin` (~1.98 MB, leaving ~68% free in the 6 MB `ota_0` partition).

### Step 5: Transfer / Flash to the Waveshare Device

1. Connect the Waveshare ESP32-S3-Touch-AMOLED-1.75 to your computer over USB-C.
2. Identify the serial port:
   - **macOS:** `ls /dev/cu.usbmodem*` (typically `/dev/cu.usbmodem1101` or similar)
   - **Linux:** `ls /dev/ttyACM*` (typically `/dev/ttyACM0`; ensure your user is in the `dialout` group)
3. Flash and open the live serial monitor:

```bash
idf.py -p /dev/cu.usbmodem* flash monitor
```

*(If the board does not auto-enter download mode, hold the physical **BOOT** button while plugging in USB-C or pressing Reset, release **BOOT**, then run the flash command.)*

Press `Ctrl+]` to exit `idf.py monitor`.

### Step 6: Verify Boot Sequence in Serial Logs

On a healthy boot you will see these milestones in order:

1. `Wi-Fi connected to '<SSID>' — IP: 192.168.x.x`
2. `SNTP clock synced: 2026-... UTC` *(required before TailTiny/WireGuard starts)*
3. `Tailscale CONNECTED — VPN IP: 100.x.y.z`
4. `Target peer <host> (100.x.y.z) ready: online=1 path=DIRECT|DERP derp=CONNECTED`
5. `WebSocket upgraded to 101 Switching Protocols`
6. `Bridge UI state -> CONNECTED`

On the watch face, the top status bar changes to a green dot + **`Online`**, and the clock updates from `--:--` to current UTC/local time once SNTP syncs.

---

## On-Device 5-Screen Circular UI

Swipe left/right across the 5 tiles (indicated by the 5 dots along the bottom curve):

| Tile | Screen | Controls & Behavior |
|---|---|---|
| **0** | **Watch Face (3D Hologram Cyberbot)** | Displays digital clock, compact Wi-Fi / Tailscale / Battery bar, floating `320×320` hologram portrait, circular HUD ring, inner glow halo, horizontal scanlines + shimmer bar, state pill (`HERMES` / `LISTENING` / `THINKING` / `SPEAKING`), and real-time audio-reactive lip-sync mouth overlay during TTS playback. **Press & hold the face (~200 ms) or hold physical `BOOT` (GPIO 0)** for push-to-talk (up to 10 s per utterance). |
| **1** | **Wi-Fi Scanner & Manual Connect** | Tap **Scan** to run a non-blocking 2.4 GHz scan (deduplicated, sorted by RSSI, up to 16 APs with `WPA` badge) or **Manual** to enter any SSID/password. Tapping an AP opens a circular-safe `368×184` keyboard (tile swiping locks while typing) with a password eye toggle. Submitting saves credentials to NVS (`hermes_wifi`), reconnects Wi-Fi, and calls `tailtiny_rebind()` without rebooting. |
| **2** | **Quick Ask** | 4 one-tap preset prompt buttons configured in `menuconfig` (defaults: *Daily Brief*, *System Status*, *Quick Ideas*, *Tell a Joke*). |
| **3** | **Chats** | Scrollable transcript and Hermes reply bubbles (retains up to `16` entries, `384` chars max per message). |
| **4** | **Settings** | Tailscale VPN On/Off switch, live VPN IP + peer count, Bridge connection state, Wi-Fi IP, AMOLED brightness slider (`10–100%`), ES8311 speaker volume slider (`0–100%`), and live AXP2101 battery percentage + voltage/charging bar. |

---

## WebSocket Protocol (`/ws`)

Both `bridge/bridge.py` and `firmware/main/hermes_ws.c` implement RFC 6455 WebSocket frames with JSON control messages and raw binary 16 kHz 16-bit signed little-endian mono PCM frames:

| Direction | Frame | Payload |
|---|---|---|
| Bridge → ESP32 | Text | `{"type":"hello","status":"ready","sample_rate":16000,"channels":1,"bits_per_sample":16}` |
| ESP32 → Bridge | Text | `{"type":"text","text":"...","tts":true}` |
| ESP32 → Bridge | Text | `{"type":"audio_start","sample_rate":16000,"channels":1,"bits_per_sample":16}` |
| ESP32 → Bridge | Binary | Raw 16 kHz mono s16le PCM chunks (4096 bytes each, 20 ms pacing) |
| ESP32 → Bridge | Text | `{"type":"audio_end","tts":true}` |
| ESP32 → Bridge | Text | `{"type":"cancel"}` or `{"type":"clear_history"}` or `{"type":"ping"}` |
| Bridge → ESP32 | Text | `{"type":"state","state":"thinking"\|"speaking"\|"idle"}` |
| Bridge → ESP32 | Text | `{"type":"transcript","text":"..."}` |
| Bridge → ESP32 | Text | `{"type":"reply","user_text":"...","text":"..."}` |
| Bridge → ESP32 | Text | `{"type":"audio_start","sample_rate":16000,"channels":1,"bits_per_sample":16,"total_bytes":N}` |
| Bridge → ESP32 | Binary | Raw 16 kHz mono s16le PCM chunks (4096 bytes each, 20 ms pacing, no WAV header) |
| Bridge → ESP32 | Text | `{"type":"audio_end"}` |
| Bridge → ESP32 | Text | `{"type":"error","message":"..."}` or `{"type":"pong","ts":...}` |

RFC 6455 Ping/Pong control frames are also actively handled: the firmware sends a Ping every 15 seconds when idle and immediately replies with Pong to server Pings even during PTT uploads.

---

## Customizing the Hologram Portrait

Replace `firmware/assets/cyberbot_hologram.png` with any square high-contrast portrait on a pure black (`#000000`) background and regenerate the Flash-resident LVGL 9 C array:

```bash
python3 firmware/assets/convert_hologram.py \
  firmware/assets/cyberbot_hologram.png \
  firmware/main/cyberbot_hologram \
  --size 320
```

- Uses **Pillow** if installed, or falls back automatically to built-in macOS `sips` with zero dependencies.
- Applies a smooth circular vignette fade-to-black starting at 84% radius and outputs little-endian `LV_COLOR_FORMAT_RGB565` into `firmware/main/cyberbot_hologram.c` / `.h` (204,800 bytes in Flash XIP, 0 bytes DRAM/PSRAM).
- If your replacement portrait has lips at a different vertical offset than `(0, +23)` from image center, adjust the `y_ofs` value (`23`) on `s_mouth_outer` in `firmware/main/ui_manager.c`, then rebuild and flash (`idf.py build flash`).

---

## Troubleshooting

| Symptom | Likely Cause & Fix |
|---|---|
| Serial stuck on `Waiting for SNTP sync from pool.ntp.org` | UDP port 123 (NTP) is blocked or Wi-Fi has no internet access. TailTiny/WireGuard requires accurate wall-clock time (year >= 2025) for TAI64N handshake timestamps. |
| Tailscale connects (`100.x.y.z`), but WebSocket fails to connect | Check `CONFIG_HERMES_TAILSCALE_IP` and `CONFIG_HERMES_BRIDGE_PORT` match your bridge host, verify `curl http://<TAILSCALE_IP>:8765/health` works from another Tailnet device, and ensure firewall allows TCP `8765` on `tailscale0`. |
| Bridge logs `RuntimeError: ffmpeg is required on PATH` | Install `ffmpeg` on the bridge host (`sudo apt install ffmpeg` or `brew install ffmpeg`) and restart `python bridge.py`. |
| Moving to a new Wi-Fi network away from home | Swipe to **Tile 1 (Wi-Fi)**, tap **Scan** (or **Manual**), enter credentials, and tap **Connect**. Credentials save to NVS and TailTiny rebinds live without reflashing or rebooting. |
| Want to wipe NVS-saved Wi-Fi and revert to `menuconfig` credentials | Erase flash (`idf.py -p <PORT> erase-flash`) and re-flash (`idf.py -p <PORT> flash`), or connect to another network on Tile 1. |
| `idf.py build` fails after switching machines | Make sure ESP-IDF **v5.5** is sourced (`source ~/esp/esp-idf/export.sh`). Managed components (`waveshare/esp32_s3_touch_amoled_1_75`) download automatically on first build from `firmware/dependencies.lock`. |
