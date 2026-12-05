# Hermes Pocket — Step-by-Step AI Prompt Guide

This guide shows how to recreate **Hermes Pocket** from an empty workspace using your own AI coding harness (Antigravity, Claude Code, Codex, Cursor, etc.).

Rather than replaying every trial-and-error debugging turn from the original build, this guide analyzes all **12 development and debugging prompts** used to build this project and **merges every bug fix directly into 5 clean, sequential prompts**. Running them in order produces working, tested code with the real-world ESP32-S3, LVGL, TailTiny, I2S, and Python 3.14+ pitfalls already prevented.

---

## Before You Start

Prepare your environment before running Prompt 1:

1. **Empty workspace folder:** Create and open an empty directory (e.g., `mkdir hermes-pocket && cd hermes-pocket`).
2. **Firmware toolchain (on your dev machine):** Install **ESP-IDF v5.5** (e.g., `~/esp/esp-idf`) and connect your **Waveshare ESP32-S3-Touch-AMOLED-1.75** via a USB-C data cable.
3. **Bridge host (your Hermes server, e.g., Linux or Mac):**
   - Python **3.10+** and `ffmpeg` installed on `PATH`
   - Tailscale running (`tailscale ip -4` gives your `100.x.y.z` bridge IP)
   - Standalone Hermes Agent running locally (default `http://127.0.0.1:8642/v1/chat/completions`)
4. **Tailscale Auth Key:** Generate an auth key (`tskey-auth-...`) in the Tailscale Admin Console.

> **Tip for any coding harness:** Run one prompt at a time, complete its **Verification Checkpoint**, and only move to the next prompt once the checkpoint passes. Never run `idf.py set-target esp32s3` again after Step 2 (it overwrites `firmware/sdkconfig`).

---

## How the Original Prompts Were Merged

During the original build, 12 prompts were needed to discover and fix hardware, network, and SDK issues. Here is how they were consolidated into 5 prompts:

| Merged Prompt | Original Prompts Merged | Real-World Errors Already Prevented |
|---|---|---|
| **Prompt 1: Local Speech Bridge** | #1 (bridge), #6, #7, #8 (bridge) | Removes OpenAI API key dependency; bypasses PyAV `metadata_errors` `TypeError` on Python 3.14+ via direct NumPy `float32` PCM arrays; strips WAV headers via `ffmpeg` and paces 4096 B WS frames by 20 ms |
| **Prompt 2: Firmware Core, DMA & Tailscale** | #1 (firmware), #2, #3, #4, #9 (logs) | Fixes WireGuard `errno=113` via SNTP clock gate (year >= 2025) + DERP; fixes `spi_master: setup_dma_priv_buffer` `ESP_ERR_NO_MEM` via 4 KB QSPI transfers + queue depth 2 + PSRAM LVGL buffers; fixes stuck `"Bridge not connected yet"` via immediate HTTP 101 sync; silences `WG_DEBUG_LOGGING` and MicroLink logs to `ESP_LOG_WARN` |
| **Prompt 3: PSRAM Audio & Non-Blocking PTT** | #8 (firmware), #9 (audio), #10 | Fixes choppy & half-speed ES8311 playback via 1 MB PSRAM accumulate-then-play + shared 2-ch stereo I2S L+R sample duplication + ES8311 mute; fixes missing `audio_end` & `esp_lv_adapter_lock(751)` timeouts via 320 KB PSRAM PTT local recording, Ping/Pong-interleaved upload, non-blocking `app_worker` queue, and spinlock telemetry shadows |
| **Prompt 4: 3D Hologram Watch Face & Lip-Sync** | #11 (Feature 1), #12 | Prevents the solid light-blue square press/recolor artifact (`lv_obj_remove_style_all`, circular clip, zero `image_recolor`, transparent default & pressed states); adds 32 ms atomic RMS speech tracking + speaking-only 50 ms holographic mouth overlay |
| **Prompt 5: On-Device Wi-Fi & Live Rebind** | #11 (Feature 2) | Adds non-blocking background Wi-Fi scanning, circular-safe `368×184` keyboard (locking tile swiping), NVS credential persistence, and live `tailtiny_rebind()` without rebooting |

---

## Step 1 — Prompt 1: Local No-Key Hermes Bridge (`/bridge`)

Copy and paste this prompt into your coding harness:

```text
Create a lightweight Python FastAPI + WebSocket bridge service in `/bridge` so an ESP32-S3 wearable can talk to a standalone Hermes Agent over Tailscale using a 100% local / no-API-key speech pipeline (no OpenAI API calls or keys).

Requirements:
1. Create `/bridge/bridge.py`, `/bridge/requirements.txt`, `/bridge/.env.example`, and `/bridge/test_bridge.py`.
2. Endpoints:
   - `GET /health`: returns JSON status, uptime, active WebSocket client count, Hermes URL, upstream reachability probe, STT/TTS provider names, and audio format (`16000 Hz`, `1 ch`, `16-bit`, `pcm_s16le`).
   - `WS /ws`: optional bearer auth (`BRIDGE_AUTH_TOKEN` via `?token=` or `Authorization: Bearer`). Immediately upon `ws.accept()`, send:
     `{"type":"hello","status":"ready","sample_rate":16000,"channels":1,"bits_per_sample":16}`.
   - Support JSON text messages: `ping` (-> `pong`), `text` (`{"type":"text","text":"...","tts":true}`), `audio_start`, `audio_end`, `cancel`, and `clear_history`, plus binary frames carrying raw 16 kHz 16-bit signed little-endian mono PCM.
3. STT (Local `faster-whisper`, Python 3.14+ safe):
   - Use `faster-whisper` (`model="base"`, `device="cpu"`, `compute_type="int8"`, configurable via `.env`) and also support `STT_PROVIDER=mock` for tests.
   - IMPORTANT: Bypass PyAV (`faster_whisper.audio.decode_audio`) completely so it never crashes with `TypeError: open() got an unexpected keyword argument 'metadata_errors'` on Python 3.14+.
   - Convert incoming raw s16le mono PCM bytes directly to a normalized 1D `np.float32` array (`np.frombuffer(pcm_data[:usable_len], dtype="<i2").astype(np.float32) / 32768.0`), resample to 16000 Hz with `np.interp` if `sample_rate != 16000`, and pass that NumPy array directly to `_faster_whisper_model.transcribe(audio, language=config.stt_language or None, vad_filter=True)`.
4. Hermes Agent upstream:
   - Forward prompts with per-session conversation history (`HERMES_MAX_HISTORY`, `HERMES_SYSTEM_PROMPT`) to `HERMES_URL` (default `http://127.0.0.1:8642/v1/chat/completions`) using OpenAI Chat Completions format, with fallback extraction for `reply`/`response`/`text`/`output`/`message`.
   - Emit `{"type":"state","state":"thinking"}`, `{"type":"transcript","text":"..."}` (for voice turns), and `{"type":"reply","user_text":"...","text":"..."}`.
5. TTS (No-key `edge-tts` or offline `piper-tts` -> `ffmpeg` raw PCM):
   - Default to `edge-tts` (`EDGE_TTS_VOICE=en-GB-RyanNeural`), also supporting `piper` (`PIPER_BIN`, `PIPER_MODEL_PATH`), `mock` (chime), and `none`.
   - Pipe synthesized audio through `ffmpeg -hide_banner -loglevel error -i pipe:0 -f s16le -acodec pcm_s16le -ar 16000 -ac 1 pipe:1` to produce exact raw 16 kHz mono s16le PCM with NO WAV header.
   - Stream outbound TTS as `{"type":"state","state":"speaking"}` -> `{"type":"audio_start","sample_rate":16000,"channels":1,"bits_per_sample":16,"total_bytes":N}` -> fixed 4096-byte binary frames with `await asyncio.sleep(0.02)` inter-frame pacing (so ESP32 lwIP TCP windows do not overflow) -> `{"type":"audio_end"}` -> `{"type":"state","state":"idle"}`.
6. Write pytest smoke tests in `/bridge/test_bridge.py` covering `/health`, `/ws` text + PTT mock flows, and resampling, and run them to verify everything passes.
```

### Verification Checkpoint 1

- Confirm `pytest bridge/test_bridge.py` passes.
- On your bridge host, install `ffmpeg`, create `.venv`, copy `bridge/.env.example` to `bridge/.env`, set `HERMES_URL` / `HERMES_API_KEY`, run `python bridge.py`, and verify `curl http://127.0.0.1:8765/health` returns `"status": "ok"`.

---

## Step 2 — Prompt 2: ESP32-S3 Firmware Core, Display DMA/PSRAM Tuning & Tailscale WebSocket (`/firmware`)

Copy and paste this prompt into your coding harness:

```text
Build the ESP-IDF v5.5 firmware in `/firmware` targeting the Waveshare ESP32-S3-Touch-AMOLED-1.75 (ESP32-S3R8, 8 MB Octal PSRAM, 16 MB QIO Flash) so it joins my Tailscale tailnet and connects to `/bridge` over WebSocket.

1. Project, Partition Table & Dependencies:
   - Create `partitions.csv` for 16 MB Flash with 6 MB `ota_0` and 6 MB `ota_1` partitions, `nvs` (64 KB), `otadata` (8 KB), `phy_init` (4 KB), and `storage` SPIFFS.
   - Add official Waveshare BSP dependency in `firmware/main/idf_component.yml`: `waveshare/esp32_s3_touch_amoled_1_75: ^3.0.1`.
   - Clone `https://github.com/asimmimx/tailtiny` (shallow) into `firmware/external/tailtiny`, register `external/tailtiny/components/tailtiny` via `EXTRA_COMPONENT_DIRS` in `firmware/CMakeLists.txt`, and verify `WG_DEBUG_LOGGING` is `0` in `wireguardif.c` so USB-Serial/JTAG debug spam never stalls the CPU or audio tasks.
   - Add `firmware/main/Kconfig.projbuild` options under "Hermes Pocket Configuration" for: Wi-Fi SSID, Wi-Fi Password, Tailscale Auth Key, Tailscale Device Hostname (`hermes-pocket`), Hermes Tailscale IP (`100.x.y.z`), Bridge Port (`8765`), optional Bridge Auth Token, and 4 Ask Screen Preset Prompts (label + prompt text).

2. PSRAM & QSPI Display DMA Discipline (`sdkconfig.defaults` + `ui_manager.c`):
   - Configure 8 MB Octal PSRAM (`CONFIG_SPIRAM=y`, `CONFIG_SPIRAM_MODE_OCT=y`, `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024`, `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=65536`, `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y`, `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y`).
   - CRITICAL DMA FIX: To prevent `spi_master: setup_dma_priv_buffer: Failed to allocate priv TX buffer` (`ESP_ERR_NO_MEM`), set `CONFIG_BSP_LCD_TRANS_QUEUE_DEPTH=2`, initialize `bsp_display_new()` with `max_transfer_sz = 4096`, use double-buffered 48-line LVGL draw buffers in PSRAM (`use_psram = true`), place the 10 KB LVGL task stack in PSRAM on Core 0 (`stack_in_psram = true`, `task_core_id = 0`), and register a 2-pixel coordinate rounder callback on `LV_EVENT_INVALIDATE_AREA` for the CO5300 panel.
   - Configure CST9217 touch (`mirror_x = 1`, `mirror_y = 1`, `lv_indev_set_long_press_time(indev, 200)`).
   - Pin TailTiny's DERP task to Core 1 (`CONFIG_ML_TASK_DERP_CORE=1`).

3. Startup, SNTP, Tailscale & WebSocket Synchronization (`tailscale_mgr.c`, `hermes_ws.c`):
   - Keep all MicroLink, TailTiny, WireGuard, and DISCO log tags at `ESP_LOG_WARN` in `app_main()`.
   - CRITICAL WIREGUARD FIX: Immediately after Wi-Fi gets an IP, start SNTP (`pool.ntp.org`) and block until system time has `year >= 2025` BEFORE calling `tailtiny_init()` / `tailtiny_start()`. Enable DERP relay, STUN, and DISCO fallback (`enable_derp = true`, `enable_stun = true`, `enable_disco = true`, `priority_peer_ip = bridge_ip`) so peers behind CGNAT are reachable.
   - Wait for `derp.connected` and target peer presence in the TailTiny peer table before calling `tailtiny_tcp_connect()`.
   - Implement an RFC 6455 WebSocket client (`hermes_ws.c`, pinned to Core 1, PSRAM RX/TX buffers) supporting optional `Authorization: Bearer`, periodic client Pings (15 s), and immediate Pong replies to server Pings.
   - CRITICAL UI SYNC FIX: Immediately mark the bridge connected and update the LVGL status indicator (using `bsp_display_lock` — note it returns `esp_err_t` where `ESP_OK == 0`, not `bool`) as soon as the WebSocket HTTP 101 handshake succeeds; log `Bridge UI state -> CONNECTED` to serial. Do not block waiting for an initial JSON message before showing Connected.

4. Hardware Support & Base Circular LVGL 9.6 UI:
   - Add `pmic_axp2101.c` using the shared BSP I2C bus (`0x34`) to read battery percentage, voltage, charging state, and VBUS presence.
   - Add `main.c` with NVS persistence (`hermes_cfg`: brightness, volume, Tailscale enabled), physical `BOOT` button (`GPIO 0`, active LOW, 30 ms debounce), and a 4-tile circular LVGL UI (Main, Ask, Chats, Settings) — we will upgrade the audio pipeline, cyberbot watch face, and Wi-Fi scanner in the next prompts.
   - Create `.gitignore` ignoring `bridge/.env`, `bridge/.venv/`, `firmware/build/`, `firmware/sdkconfig`, `firmware/sdkconfig.old`, and `firmware/managed_components/`.

Run `idf.py set-target esp32s3 && idf.py build` and fix all warnings or errors.
```

### Verification Checkpoint 2

- Run `cd firmware && idf.py menuconfig`, enter your Wi-Fi SSID/password, Tailscale auth key, and bridge Tailscale IP (`100.x.y.z`), then run `idf.py build && idf.py -p <PORT> flash monitor`.
- Confirm serial logs print: `SNTP clock synced`, `Tailscale CONNECTED`, `WebSocket upgraded to 101`, and `Bridge UI state -> CONNECTED`, with zero `spi_master` DMA errors.

---

## Step 3 — Prompt 3: Jitter-Free PSRAM PTT & 1.0x Speed TTS Audio Pipeline

Copy and paste this prompt into your coding harness:

```text
Implement a rock-solid, jitter-free PSRAM audio pipeline and strict LVGL lock discipline in `/firmware` (`audio_mgr.c`, `hermes_ws.c`, `main.c`, `ui_manager.c`):

1. Shared 16 kHz Stereo-Duplex I2S Bus (`audio_mgr.c`):
   - Lock the shared ES8311 speaker / ES7210 microphone I2S duplex bus via `bsp_audio_init()` to exact `16000 Hz`, `16-bit`, `I2S_SLOT_MODE_STEREO` (`I2S_STD_SLOT_BOTH`, `I2S_MCLK_MULTIPLE_256`), and open both codecs with `esp_codec_dev_sample_info_t { .sample_rate = 16000, .bits_per_sample = 16, .channel = 2 }`.
   - For ES7210 mic capture (30 dB input gain), read stereo I2S frames and extract the Left channel (`stereo_in[2 * i]`) into mono s16le PCM.
   - CRITICAL 1.0x SPEED FIX: For ES8311 speaker output, duplicate every 16-bit mono TTS sample into an L+R stereo pair (`stereo_dma[2 * i] = s; stereo_dma[2 * i + 1] = s;`) before calling `esp_codec_dev_write()` so 16 kHz mono audio plays at exact 1.0x speed instead of half speed.
   - On playback finish or abort, write a 2048-byte zero buffer and mute the ES8311 (`esp_codec_dev_set_out_mute(s_spk_dev, true)`) so there is no trailing static.

2. Eliminate Tailscale/DERP Playback Jitter:
   - Allocate a 1 MB PSRAM TTS buffer (`MALLOC_CAP_SPIRAM`) to accumulate incoming binary PCM frames until `{"type":"audio_end"}` arrives, then trigger a dedicated Core 1 `audio_play` task (priority 7: higher than LVGL, lower than Wi-Fi) to play the complete buffer seamlessly in 512-sample (32 ms) chunks via an internal DMA stereo scratch buffer.

3. Reliable PSRAM Push-to-Talk Recording & Ping-Safe Upload:
   - Allocate a 320 KB PSRAM PTT recording buffer (~10 s @ 16 kHz 16-bit mono) and a Core 1 `audio_cap` task (priority 6). Record purely into PSRAM while the user holds PTT (zero WebSocket traffic while holding).
   - When PTT is released, stop capture cleanly (skip if < 640 bytes), then copy the buffered PCM to `hermes_ws` (`hermes_ws_upload_ptt_pcm()`).
   - Inside `ws_client_task`'s unified loop, interleave paced PTT upload (`audio_start` -> 4096-byte binary chunks spaced by 20 ms -> guaranteed `audio_end`, logging `Sent PTT audio_end (<N> bytes)`) with non-blocking RX polling so incoming WebSocket Ping frames are ALWAYS answered with Pong during uploads and while waiting for replies.

4. Strict LVGL Lock Safety (Eliminate `esp_lv_adapter_lock` Timeouts):
   - Add a Core 1 `app_worker` task with a 16-item FreeRTOS command queue (`app_request_ptt_start`, `app_request_ptt_stop`, `app_request_send_prompt`, `app_request_tailscale_enable`, `app_request_set_brightness`, `app_request_set_volume`) so LVGL callbacks and GPIO handlers NEVER block on audio, network, or NVS I/O.
   - Stage periodic telemetry updates (`ui_update_network_info`, `ui_update_battery`) into spinlock-protected shadow structs (`portMUX_TYPE`) that are drained inside LVGL's own 50 ms timer callback — background tasks must never contend for `bsp_display_lock` for periodic telemetry.

Rebuild with `idf.py build` (do NOT run `idf.py set-target`) and fix any errors or warnings.
```

### Verification Checkpoint 3

- Flash and hold the physical **BOOT** button (or touch screen) to ask Hermes a question.
- Confirm serial logs show `Sent PTT audio_end (<N> bytes)` -> `Accumulated <M> bytes in PSRAM` -> `Playing complete PSRAM TTS buffer ... @ 16 kHz 1.0x`, with smooth, normal-speed audio and zero `Failed to acquire LVGL lock` messages.

---

## Step 4 — Prompt 4: 3D Hologram Cyberbot Watch Face & Real-Time Lip-Sync

Copy and paste this prompt into your coding harness:

```text
Upgrade the Main screen (Tile 0) in `/firmware` to a 3D hologram female cyberbot watch face with real-time audio-reactive lip-sync, without breaking the PSRAM PTT pipeline, LVGL lock safety, or Tailscale WebSocket.

1. Swappable Hologram Portrait Asset (`/firmware/assets/`):
   - Generate or provide a high-contrast, futuristic cyan/electric-blue 3D hologram portrait of a female cyberbot on a pure black (`#000000`) background at `/firmware/assets/cyberbot_hologram.png`.
   - Write `/firmware/assets/convert_hologram.py` (supporting Pillow with a zero-dependency macOS `sips` fallback) that center-crops to square, applies a smooth circular vignette fade-to-black starting at 84% radius, thresholds near-black pixels to pure `#000000`, and emits an LVGL 9 little-endian `LV_COLOR_FORMAT_RGB565` Flash-resident C array (`firmware/main/cyberbot_hologram.c` / `.h`).
   - Run it at `--size 320` (204,800 bytes in Flash XIP, 0 bytes DRAM/PSRAM) and register `cyberbot_hologram.c` in `firmware/main/CMakeLists.txt`.

2. Circular Hologram Watch Face (Zero Square Touch/Recolor Artifacts):
   - Keep the `#000000` AMOLED background pure black at all times:
     * Wrap the `320×320` `lv_image` in a `320×320` clickable `s_holo_container` using `lv_obj_remove_style_all()`, `LV_RADIUS_CIRCLE`, `clip_corner = true`, and EXPLICITLY set `lv_obj_set_style_bg_opa(..., LV_OPA_TRANSP, LV_STATE_DEFAULT)` AND `lv_obj_set_style_bg_opa(..., LV_OPA_TRANSP, LV_STATE_PRESSED)` (note: in LVGL, `LV_STATE_DEFAULT` is `0`, so set both states in separate calls).
     * NEVER use `lv_obj_set_style_image_recolor` / `image_recolor_opa` on the portrait (it tints `#000000` background pixels into a light-blue rectangle). Explicitly keep `image_recolor_opa = LV_OPA_0` for both `LV_STATE_DEFAULT` and `LV_STATE_PRESSED`.
   - Attach PTT touch events (`LV_EVENT_LONG_PRESSED`, `LV_EVENT_RELEASED`, `LV_EVENT_PRESS_LOST`) and a gentle vertical floating `lv_anim_t` (`y = 3..13`, 2400 ms ease-in-out) to `s_holo_container`.
   - Layer lightweight holographic effects strictly on circular elements:
     * Outer `456×456` glowing cyan HUD arc (`s_hud_arc`) and inner circular glow halo (`s_hud_halo`).
     * Circularly clipped `316×316` scanlines overlay (`16` thin horizontal lines + slow-gliding shimmer sweep bar).
     * State-reactive feedback strictly on HUD arc, halo, scanlines, and bottom state pill (`HERMES`, `LISTENING`, `THINKING`, `SPEAKING`).
   - Position the digital clock (`HH:MM` once SNTP year >= 2025, else `--:--`) and compact Wi-Fi / Tailscale / Battery strip cleanly along the top curve, and the state pill + hint along the bottom curve.

3. Real-Time Audio-Reactive Lip-Sync:
   - In `audio_mgr.c`, during each 512-sample (32 ms) TTS playback chunk, compute noise-gated (`rms >= 180`), `sqrt`-compressed RMS amplitude (`0..100`) with asymmetric EMA smoothing (fast attack `0.65`, smooth release `0.35`), store it in lock-free `atomic_int s_speech_level` (reset to `0` on playback end/abort), and expose `int audio_mgr_get_speech_level(void)`.
   - Measure the exact pixel center of the cyberbot's lips in the `320×320` portrait and place a lightweight dark-core + glowing cyan rim + inner vocal glow bar overlay (`s_mouth_outer`, `s_mouth_glow`) as a child of `s_holo_container` at that exact center offset (so it floats in lockstep with her face).
   - Create a dedicated 50 ms LVGL timer (`s_lipsync_timer`) that starts paused, resumes ONLY in `HERMES_AVATAR_SPEAKING`, scales mouth width/height/glow from `audio_mgr_get_speech_level()` (hiding cleanly during brief pauses `< 6`), and pauses + hides back to her closed resting lips as soon as playback finishes.
   - Use non-deprecated LVGL 9.6 APIs (`lv_obj_set_hidden`, `lv_obj_set_clickable`, `lv_obj_set_scrollable`).

Rebuild with `idf.py build` and fix any errors or warnings.
```

### Verification Checkpoint 4

- Flash and press/hold the cyberbot face: verify the background stays pure `#000000` black with **no** square blue rectangle, while the outer circular HUD ring, halo, scanlines, and `"LISTENING"` pill react cleanly.
- Trigger a voice or Quick Ask reply and confirm the holographic lips open and close smoothly in sync with the ES8311 speaker output and close cleanly when Hermes stops speaking.

---

## Step 5 — Prompt 5: On-Device Wi-Fi Scanner, Round-Screen Keyboard & Live Tailscale Rebind

Copy and paste this prompt into your coding harness:

```text
Add an on-device Wi-Fi Scanner & Manual Connect screen as Tile 1 (between Watch Face and Quick Ask, expanding the horizontal tileview to 5 tiles) in `/firmware`, preserving strict LVGL lock safety and PSRAM audio:

1. Non-Blocking Wi-Fi Scanning & NVS Persistence (`tailscale_mgr.c`, `main.c`):
   - Add NVS namespace `hermes_wifi` (`ssid`, `pass`). On boot, prefer NVS-saved Wi-Fi credentials and fall back to `sdkconfig` defaults only if NVS is empty.
   - Implement `tailscale_mgr_scan_wifi()` (called ONLY from `app_worker`, never inside LVGL callbacks): pause reconnect loops while scanning so `esp_wifi_scan_start()` never hits `ESP_ERR_WIFI_STATE`, deduplicate SSIDs keeping the strongest RSSI, sort descending by RSSI, and return up to 16 APs with lock status.
   - Implement `tailscale_mgr_connect_wifi()` (called from `app_worker`): disconnect `hermes_ws`, persist credentials to NVS, reconnect Wi-Fi STA (15 s wait for `WIFI_CONNECTED_BIT` or auth/not-found failure), and on success call `tailtiny_rebind()` (falling back to clean `tailtiny_stop()` restart if rebind fails) so Tailscale and the Hermes Bridge WebSocket recover automatically without rebooting.
   - Stage scan results and Wi-Fi status strings into spinlock shadow structs drained inside LVGL's 50 ms timer.

2. Tile 1 UI & Circular-Safe Keyboard (`ui_manager.c`):
   - Browse view: **Scan** button (disabled while scanning) and **Manual** button above a `326×268` scrollable list of discovered 2.4 GHz networks showing SSID, `WPA` badge, and color-coded RSSI. Tapping an AP opens the password entry view prefilled with that SSID.
   - Entry view: SSID textarea (`276×38`), password textarea (`260×38`, password mode on by default) with a show/hide eye toggle button, **Cancel** and **Connect** buttons, and an `lv_keyboard` sized to `368×184` positioned inside the circular safe area (`y=150..334` on the `466×466` round screen) so corner keys are never clipped.
   - Lock horizontal tileview scrolling (`lv_obj_set_scrollable(s_tileview, false)`) while the keyboard view is open, and restore scrolling on Connect/Cancel.

Rebuild with `idf.py build` and fix any errors or warnings.
```

### Verification Checkpoint 5

- Flash, swipe right to **Tile 1 (Wi-Fi)**, tap **Scan**, select a 2.4 GHz network (or tap **Manual**), verify every corner key of the `368×184` keyboard is tappable, and tap **Connect**.
- Confirm the status updates to `Connected: <IP>`, Tailscale rebinds without a reboot, the Watch Face returns to **`Online`**, and the new Wi-Fi persists across a power cycle.

---

## Optional Step 6 — Initialize a Clean Local Git Repository

```text
Initialize a local Git repository in the workspace root:
1. Ensure `.gitignore` excludes `bridge/.env`, `bridge/.venv/`, `bridge/__pycache__/`, `firmware/build/`, `firmware/sdkconfig`, `firmware/sdkconfig.old`, `firmware/managed_components/`, `firmware/.cache/`, `.DS_Store`, and any `.zip` archives.
2. Remove `firmware/external/tailtiny/.git` so our patched TailTiny v3.3.0 (`wireguard_lwip` logging fix) is vendored cleanly inside the main repository.
3. Verify no Tailscale auth keys, Wi-Fi passwords, or API keys appear in any staged file, then create the initial commit on `main`.
```

---

## Reference: Root Causes & Fixes Baked Into These Prompts

If you adapt this setup to another ESP32-S3 board or speech stack, these are the 7 exact failure modes encountered during development and how this codebase solves each one:

| Failure Mode Encountered | Root Cause | Fix Baked Into Prompts |
|---|---|---|
| `W ml_tcp: WG tunnel not up ... errno=113` | ESP32 boots at epoch `1970`; WireGuard TAI64N rejects stale timestamps, and CGNAT peers need DERP | Sync SNTP (`pool.ntp.org`, year >= 2025) *before* `tailtiny_init()`, enable DERP/STUN/DISCO, gate TCP connect on `derp.connected` + peer table |
| `spi_master: setup_dma_priv_buffer: Failed to allocate priv TX buffer` (`ESP_ERR_NO_MEM`) | Waveshare BSP defaults to huge SPI transfer size + queue depth 10, exhausting internal DMA SRAM | Set `max_transfer_sz = 4096`, `CONFIG_BSP_LCD_TRANS_QUEUE_DEPTH=2`, `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024`, PSRAM LVGL framebuffers + PSRAM LVGL stack |
| UI stuck on `"Bridge not connected yet"` despite active WS Ping/Pong | UI relied on delayed/missed state transition after HTTP 101 | Mark connected immediately upon HTTP 101 in `hermes_ws.c`, prioritize `ws_up` in `refresh_connectivity_ui()`, check `bsp_display_lock() == ESP_OK` |
| `faster-whisper` crash on Python 3.14 (`TypeError: open() ... metadata_errors`) | PyAV incompatibilities inside `faster_whisper.audio.decode_audio()` | Bypass PyAV entirely; pass normalized `np.float32` array from `np.frombuffer(pcm, dtype="<i2") / 32768.0` directly to `WhisperModel.transcribe()` |
| Choppy and half-speed (0.5x) TTS playback on ES8311 | WireGuard/MicroLink `ESP_LOG_DEBUG` stalled CPU/USB-JTAG; DERP jitter starved live streaming; shared I2S bus was 2-ch stereo fed mono samples | Revert logs to `ESP_LOG_WARN` + `WG_DEBUG_LOGGING 0`; accumulate full TTS into 1 MB PSRAM until `audio_end`; duplicate mono samples `[s, s]` to L+R stereo DMA; mute ES8311 after silence flush |
| PTT sends `audio_start` without `audio_end` + `esp_lv_adapter_lock(751)` timeout | Live WS streaming during PTT blocked callbacks and starved Ping/Pong + LVGL lock | Record PTT into 320 KB PSRAM buffer, upload in paced 4096 B chunks interleaved with Ping/Pong inside `ws_client_task`, dispatch all UI actions via `app_worker` queue, stage telemetry in spinlock shadows |
| Solid light-blue rectangle over cyberbot portrait on touch/Listening | LVGL `image_recolor` tints `#000000` pixels and default theme applies `LV_STATE_PRESSED` fills | Strip default styles (`lv_obj_remove_style_all`), remove all `image_recolor` calls, circular-clip container + image, set `LV_OPA_TRANSP` separately on `LV_STATE_DEFAULT` and `LV_STATE_PRESSED` |
