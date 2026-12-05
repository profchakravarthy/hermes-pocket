# Hermes Pocket

Talk to your standalone **Hermes Agent** over **Tailscale** from a **Waveshare ESP32-S3-Touch-AMOLED-1.75** circular wearable display.

## Project Structure

- [`bridge/`](bridge/) — Lightweight Python FastAPI + WebSocket service (`bridge.py`) handling `GET /health` and `WS /ws` (16 kHz mono s16le PCM voice + text prompts -> Hermes Agent -> text reply + 16 kHz mono s16le PCM TTS).
- [`firmware/`](firmware/) — ESP-IDF v5.5 firmware targeting ESP32-S3R8 (8 MB Octal PSRAM, 16 MB Flash) with:
  - Official Waveshare BSP (`waveshare/esp32_s3_touch_amoled_1_75^3.0.1`)
  - [TailTiny](https://github.com/asimmimx/tailtiny) Tailscale WireGuard/DERP client component
  - Circular 466×466 LVGL 9.6 horizontal-swipe UI with PSRAM framebuffers & PSRAM LVGL task stack

## 1. Run the Hermes Bridge (`/bridge`)

```bash
cd bridge
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
cp .env.example .env
# Edit .env with HERMES_URL, HERMES_API_KEY, and your STT/TTS provider settings
python bridge.py
```

Verify health:

```bash
curl http://127.0.0.1:8765/health
```

### WebSocket Protocol (`/ws`)

| Direction | Frame Type | Payload |
|---|---|---|
| Bridge → ESP32 | Text (JSON) | `{"type":"hello","status":"ready","sample_rate":16000,"channels":1,"bits_per_sample":16}` |
| ESP32 → Bridge | Text (JSON) | `{"type":"text","text":"...","tts":true}` |
| ESP32 → Bridge | Text + Binary | `{"type":"audio_start","sample_rate":16000,"channels":1,"bits_per_sample":16}` → raw 16 kHz mono s16le PCM chunks → `{"type":"audio_end","tts":true}` |
| Bridge → ESP32 | Text (JSON) | `{"type":"state","state":"thinking"\|"speaking"\|"idle"}`, `{"type":"transcript","text":"..."}`, `{"type":"reply","user_text":"...","text":"..."}` |
| Bridge → ESP32 | Text + Binary | `{"type":"audio_start",...}` → raw 16 kHz mono s16le PCM chunks → `{"type":"audio_end"}` |

## 2. Configure & Flash Firmware (`/firmware`)

Requires **ESP-IDF v5.5**.

```bash
source ~/esp/esp-idf/export.sh
cd firmware
idf.py set-target esp32s3
idf.py menuconfig
```

Under **Hermes Pocket Configuration → Network & Tailscale**, configure:
- **Wi-Fi SSID** (`CONFIG_HERMES_WIFI_SSID`)
- **Wi-Fi Password** (`CONFIG_HERMES_WIFI_PASSWORD`)
- **Tailscale Auth Key** (`CONFIG_HERMES_TAILSCALE_AUTH_KEY`)
- **Hermes Tailscale IP** (`CONFIG_HERMES_TAILSCALE_IP`, e.g. `100.x.y.z`)
- **Hermes Bridge Port** (`CONFIG_HERMES_BRIDGE_PORT`, default `8765`)

Optionally customize the 4 one-tap Ask buttons under **Hermes Pocket Configuration → Ask Screen Preset Prompts**.

Build & flash:

```bash
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

## Circular UI Overview

Swipe horizontally across 4 screens:
1. **Main** — Animated Hermes orb (`Idle` / `Listening` / `Thinking` / `Speaking`) + live connection badge. Hold the orb (~200 ms) or hold the physical **BOOT** button (GPIO 0) for push-to-talk.
2. **Ask** — 4 configurable one-tap preset prompt buttons.
3. **Chats** — Scrollable recent prompt/response bubbles.
4. **Settings** — Tailscale On/Off switch, live VPN/Bridge/Wi-Fi IP status, AMOLED brightness slider, ES8311 speaker volume slider, and live AXP2101 battery percentage.
