#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "bsp/esp32_s3_touch_amoled_1_75.h"

#include "app_state.h"
#include "audio_mgr.h"
#include "hermes_ws.h"
#include "pmic_axp2101.h"
#include "tailscale_mgr.h"
#include "ui_manager.h"

static const char *TAG = "hermes_main";

/* Physical BOOT button on Waveshare ESP32-S3-Touch-AMOLED-1.75 (active LOW) */
#define BOOT_BUTTON_GPIO GPIO_NUM_0
#define NVS_NS_SETTINGS  "hermes_cfg"

static hermes_settings_t s_settings = {
    .brightness        = 80,
    .volume            = 75,
    .tailscale_enabled = true,
};

static volatile bool s_ptt_active = false;
static bool          s_last_transcript_added = false;

/* ============================================================================
 * Non-Blocking Command Queue (decouples LVGL UI callbacks from audio/net/NVS)
 * ========================================================================== */

typedef enum {
    APP_CMD_PTT_START = 0,
    APP_CMD_PTT_STOP,
    APP_CMD_SEND_PROMPT,
    APP_CMD_TAILSCALE_ENABLE,
    APP_CMD_SET_BRIGHTNESS,
    APP_CMD_SET_VOLUME,
    APP_CMD_WIFI_SCAN,
    APP_CMD_WIFI_CONNECT,
} app_cmd_type_t;

typedef struct {
    app_cmd_type_t type;
    int            int_val;
    bool           bool_val;
    const char    *str_val; /* Static Kconfig prompt strings */
    char           ssid[HERMES_WIFI_SSID_MAX];
    char           pass[HERMES_WIFI_PASS_MAX];
} app_cmd_t;

static QueueHandle_t s_cmd_queue = NULL;

/* ============================================================================
 * Persistent User Settings (NVS)
 * ========================================================================== */

static void settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t val = 0;
    if (nvs_get_i32(h, "bright", &val) == ESP_OK && val >= 10 && val <= 100) {
        s_settings.brightness = (int)val;
    }
    if (nvs_get_i32(h, "vol", &val) == ESP_OK && val >= 0 && val <= 100) {
        s_settings.volume = (int)val;
    }
    uint8_t ts = 1;
    if (nvs_get_u8(h, "ts_en", &ts) == ESP_OK) {
        s_settings.tailscale_enabled = (ts != 0);
    }
    nvs_close(h);
}

static void settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SETTINGS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i32(h, "bright", s_settings.brightness);
    nvs_set_i32(h, "vol", s_settings.volume);
    nvs_set_u8(h, "ts_en", s_settings.tailscale_enabled ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

/* ============================================================================
 * Connectivity Badge Synchronization
 * ========================================================================== */

static void refresh_connectivity_ui(void)
{
    char vpn_ip[24] = {0};
    char wifi_ip[24] = {0};
    tailscale_mgr_get_vpn_ip_str(vpn_ip, sizeof(vpn_ip));
    tailscale_mgr_get_wifi_ip_str(wifi_ip, sizeof(wifi_ip));
    bool ws_up = hermes_ws_is_connected();
    int peers = tailscale_mgr_get_peer_count();

    ui_update_network_info(vpn_ip, wifi_ip, ws_up, peers);

    if (ws_up) {
        ui_set_conn_state(HERMES_CONN_READY, "Online");
    } else if (!tailscale_mgr_is_wifi_connected()) {
        ui_set_conn_state(HERMES_CONN_WIFI_CONNECTING, "Wi-Fi");
    } else if (!tailscale_mgr_is_enabled()) {
        ui_set_conn_state(HERMES_CONN_TAILSCALE_OFF, "VPN Off");
    } else if (!tailscale_mgr_is_connected()) {
        ui_set_conn_state(HERMES_CONN_TAILSCALE_CONNECTING, "Tailnet");
    } else {
        ui_set_conn_state(HERMES_CONN_BRIDGE_CONNECTING, "Bridge");
    }
}

/* ============================================================================
 * Application Worker Task (executes all audio / WebSocket / NVS work off LVGL)
 * ========================================================================== */

static void handle_ptt_start(void)
{
    if (s_ptt_active) return;

    if (!hermes_ws_is_connected()) {
        ESP_LOGW(TAG, "PTT ignored: bridge WebSocket not connected");
        ui_set_status_hint("Bridge not connected yet");
        return;
    }

    s_ptt_active = true;
    s_last_transcript_added = false;
    ui_set_avatar_state(HERMES_AVATAR_LISTENING);

    /* Record purely into the 320 KB PSRAM buffer while PTT is held (no WS I/O yet) */
    if (audio_mgr_start_ptt_record() != ESP_OK) {
        s_ptt_active = false;
        ui_set_avatar_state(HERMES_AVATAR_IDLE);
        ui_set_status_hint("Mic start failed");
    }
}

static void handle_ptt_stop(void)
{
    if (!s_ptt_active) return;
    s_ptt_active = false;

    const uint8_t *pcm = NULL;
    size_t pcm_len = 0;
    audio_mgr_stop_ptt_record(&pcm, &pcm_len);

    if (pcm_len < 640) { /* < 20 ms at 16 kHz s16le */
        ESP_LOGW(TAG, "PTT capture too short (%u bytes); skipping upload", (unsigned)pcm_len);
        ui_set_avatar_state(HERMES_AVATAR_IDLE);
        ui_set_status_hint("Hold a little longer");
        return;
    }

    if (!hermes_ws_is_connected()) {
        ESP_LOGW(TAG, "PTT released but bridge disconnected");
        ui_set_avatar_state(HERMES_AVATAR_IDLE);
        ui_set_status_hint("Bridge not connected yet");
        return;
    }

    ui_set_avatar_state(HERMES_AVATAR_THINKING);

    /* Hand buffered PSRAM audio to hermes_ws for paced upload + guaranteed audio_end */
    if (hermes_ws_upload_ptt_pcm(pcm, pcm_len) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to queue PTT audio upload (%u bytes)", (unsigned)pcm_len);
        ui_set_avatar_state(HERMES_AVATAR_IDLE);
        ui_set_status_hint("Upload failed");
    }
}

static void handle_send_prompt(const char *prompt)
{
    if (!prompt || prompt[0] == '\0') return;
    if (!hermes_ws_is_connected()) {
        ESP_LOGW(TAG, "Prompt ignored: bridge not connected");
        ui_set_status_hint("Bridge not connected yet");
        return;
    }

    s_last_transcript_added = true;
    ui_add_chat_message(true, prompt);
    ui_set_avatar_state(HERMES_AVATAR_THINKING);

    if (hermes_ws_send_text_prompt(prompt) != ESP_OK) {
        ui_set_avatar_state(HERMES_AVATAR_IDLE);
        ui_set_status_hint("Failed to send prompt");
    }
}

static void app_worker_task(void *arg)
{
    (void)arg;
    app_cmd_t cmd;
    while (1) {
        if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        switch (cmd.type) {
        case APP_CMD_PTT_START:
            handle_ptt_start();
            break;
        case APP_CMD_PTT_STOP:
            handle_ptt_stop();
            break;
        case APP_CMD_SEND_PROMPT:
            handle_send_prompt(cmd.str_val);
            break;
        case APP_CMD_TAILSCALE_ENABLE:
            s_settings.tailscale_enabled = cmd.bool_val;
            settings_save();
            if (!cmd.bool_val) {
                hermes_ws_disconnect();
            }
            tailscale_mgr_set_enabled(cmd.bool_val);
            refresh_connectivity_ui();
            break;
        case APP_CMD_SET_BRIGHTNESS: {
            int pct = cmd.int_val;
            if (pct < 10) pct = 10;
            if (pct > 100) pct = 100;
            s_settings.brightness = pct;
            bsp_display_brightness_set(pct);
            settings_save();
            break;
        }
        case APP_CMD_SET_VOLUME: {
            int pct = cmd.int_val;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            s_settings.volume = pct;
            audio_mgr_set_volume(pct);
            settings_save();
            break;
        }
        case APP_CMD_WIFI_SCAN: {
            hermes_wifi_ap_t aps[HERMES_WIFI_SCAN_MAX_APS];
            int count = 0;
            esp_err_t err = tailscale_mgr_scan_wifi(aps, HERMES_WIFI_SCAN_MAX_APS, &count);
            if (err == ESP_OK) {
                char msg[64];
                snprintf(msg, sizeof(msg), "Found %d network%s", count, count == 1 ? "" : "s");
                ui_set_wifi_status(msg, false, tailscale_mgr_is_wifi_connected());
                ui_set_wifi_scan_results(aps, count);
            } else {
                ui_set_wifi_status("Scan failed — retry", true, false);
                ui_set_wifi_scan_results(NULL, 0);
            }
            break;
        }
        case APP_CMD_WIFI_CONNECT: {
            char status_msg[64] = {0};
            esp_err_t err = tailscale_mgr_connect_wifi(
                cmd.ssid, cmd.pass, status_msg, sizeof(status_msg));
            ui_set_wifi_status(status_msg, err != ESP_OK, err == ESP_OK);
            refresh_connectivity_ui();
            break;
        }
        default:
            break;
        }
    }
}

/* ============================================================================
 * Non-Blocking Application Action Dispatchers (safe to call from LVGL & GPIO)
 * ========================================================================== */

static void enqueue_cmd(const app_cmd_t *cmd)
{
    if (!s_cmd_queue || !cmd) return;
    if (xQueueSend(s_cmd_queue, cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "App command queue full (dropping cmd=%d)", (int)cmd->type);
    }
}

void app_request_ptt_start(void)
{
    app_cmd_t cmd = { .type = APP_CMD_PTT_START };
    enqueue_cmd(&cmd);
}

void app_request_ptt_stop(void)
{
    app_cmd_t cmd = { .type = APP_CMD_PTT_STOP };
    enqueue_cmd(&cmd);
}

void app_request_send_prompt(const char *prompt)
{
    app_cmd_t cmd = { .type = APP_CMD_SEND_PROMPT, .str_val = prompt };
    enqueue_cmd(&cmd);
}

void app_request_tailscale_enable(bool enable)
{
    app_cmd_t cmd = { .type = APP_CMD_TAILSCALE_ENABLE, .bool_val = enable };
    enqueue_cmd(&cmd);
}

void app_request_set_brightness(int percent)
{
    app_cmd_t cmd = { .type = APP_CMD_SET_BRIGHTNESS, .int_val = percent };
    enqueue_cmd(&cmd);
}

void app_request_set_volume(int percent)
{
    app_cmd_t cmd = { .type = APP_CMD_SET_VOLUME, .int_val = percent };
    enqueue_cmd(&cmd);
}

void app_request_wifi_scan(void)
{
    app_cmd_t cmd = { .type = APP_CMD_WIFI_SCAN };
    enqueue_cmd(&cmd);
}

void app_request_wifi_connect(const char *ssid, const char *password)
{
    app_cmd_t cmd = { .type = APP_CMD_WIFI_CONNECT };
    if (ssid) {
        snprintf(cmd.ssid, sizeof(cmd.ssid), "%s", ssid);
    }
    if (password) {
        snprintf(cmd.pass, sizeof(cmd.pass), "%s", password);
    }
    enqueue_cmd(&cmd);
}

/* ============================================================================
 * WebSocket & Tailscale Callbacks
 * ========================================================================== */

static void on_tailscale_status(bool wifi_up, bool vpn_up, const char *vpn_ip, void *ctx)
{
    (void)vpn_up;
    (void)vpn_ip;
    (void)ctx;
    if (wifi_up) {
        char ssid[HERMES_WIFI_SSID_MAX] = {0};
        char ip[24] = {0};
        char msg[64];
        tailscale_mgr_get_wifi_ssid(ssid, sizeof(ssid));
        tailscale_mgr_get_wifi_ip_str(ip, sizeof(ip));
        snprintf(msg, sizeof(msg), "%s (%s)", ssid[0] ? ssid : "Wi-Fi", ip);
        ui_set_wifi_status(msg, false, true);
    }
    refresh_connectivity_ui();
}

static void on_ws_connected(bool connected, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "Hermes Bridge WebSocket %s", connected ? "CONNECTED" : "DISCONNECTED");
    if (connected) {
        ui_set_status_hint("Hold orb or BOOT to talk");
    } else if (s_ptt_active) {
        s_ptt_active = false;
        audio_mgr_stop_ptt_record(NULL, NULL);
        ui_set_avatar_state(HERMES_AVATAR_IDLE);
    }
    refresh_connectivity_ui();
}

static void on_ws_state(hermes_avatar_state_t state, void *ctx)
{
    (void)ctx;
    if (s_ptt_active) {
        return;
    }
    if (state == HERMES_AVATAR_IDLE && audio_mgr_is_playing()) {
        return;
    }
    ui_set_avatar_state(state);
}

static void on_audio_playback_done(void *ctx)
{
    (void)ctx;
    if (!s_ptt_active) {
        ui_set_avatar_state(HERMES_AVATAR_IDLE);
    }
}

static void on_ws_transcript(const char *text, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "Transcript: %s", text);
    s_last_transcript_added = true;
    ui_add_chat_message(true, text);
}

static void on_ws_reply(const char *user_text, const char *reply_text, void *ctx)
{
    (void)ctx;
    if (user_text && !s_last_transcript_added) {
        ui_add_chat_message(true, user_text);
    }
    s_last_transcript_added = false;
    ESP_LOGI(TAG, "Hermes reply: %s", reply_text);
    ui_add_chat_message(false, reply_text);
}

static void on_ws_audio_start(void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "TTS audio stream start (accumulating in PSRAM until audio_end)");
    audio_mgr_stream_start();
}

static void on_ws_audio_chunk(const uint8_t *pcm, size_t len, void *ctx)
{
    (void)ctx;
    audio_mgr_play_pcm(pcm, len);
}

static void on_ws_audio_end(void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "TTS audio_end received — starting full PSRAM playback");
    audio_mgr_stream_end();
}

static void on_ws_error(const char *message, void *ctx)
{
    (void)ctx;
    ui_set_status_hint(message);
}

/* ============================================================================
 * Physical BOOT Button (GPIO 0) PTT Monitor + Battery Telemetry Task
 * ========================================================================== */

static void hardware_monitor_task(void *arg)
{
    (void)arg;

    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << BOOT_BUTTON_GPIO),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    bool prev_pressed = false;
    uint32_t loop_ticks = 0;

    while (1) {
        bool pressed = (gpio_get_level(BOOT_BUTTON_GPIO) == 0);
        if (pressed && !prev_pressed) {
            vTaskDelay(pdMS_TO_TICKS(30));
            if (gpio_get_level(BOOT_BUTTON_GPIO) == 0) {
                prev_pressed = true;
                ui_show_main_screen();
                app_request_ptt_start();
            }
        } else if (!pressed && prev_pressed) {
            prev_pressed = false;
            app_request_ptt_stop();
        }

        /* Refresh battery and network telemetry every 3 seconds */
        if ((loop_ticks % 100) == 0) {
            hermes_battery_info_t bat;
            pmic_axp2101_read_battery(&bat);
            ui_update_battery(&bat);
            refresh_connectivity_ui();
        }

        loop_ticks++;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

/* ============================================================================
 * app_main
 * ========================================================================== */

void app_main(void)
{
    /* Keep MicroLink/TailTiny, WireGuard, and DISCO at WARN so USB-Serial/JTAG
     * logging never stalls the CPU, WireGuard, or I2S audio task. */
    esp_log_level_set("tailtiny",      ESP_LOG_WARN);
    esp_log_level_set("ml_derp",       ESP_LOG_WARN);
    esp_log_level_set("ml_wg_mgr",     ESP_LOG_WARN);
    esp_log_level_set("ml_coord",      ESP_LOG_WARN);
    esp_log_level_set("ml_tcp",        ESP_LOG_WARN);
    esp_log_level_set("ml_udp",        ESP_LOG_WARN);
    esp_log_level_set("ml_net_io",     ESP_LOG_WARN);
    esp_log_level_set("ml_stun",       ESP_LOG_WARN);
    esp_log_level_set("ml_noise",      ESP_LOG_WARN);
    esp_log_level_set("ml_h2",         ESP_LOG_WARN);
    esp_log_level_set("ml_peer_nvs",   ESP_LOG_WARN);
    esp_log_level_set("ml_zc",         ESP_LOG_WARN);
    esp_log_level_set("ml_config",     ESP_LOG_WARN);
    esp_log_level_set("wireguardif",   ESP_LOG_WARN);
    esp_log_level_set("wireguard",     ESP_LOG_WARN);
    esp_log_level_set("tailscale_mgr", ESP_LOG_INFO);
    esp_log_level_set("hermes_ws",     ESP_LOG_INFO);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    settings_load();

    /* Increase app_worker stack slightly for Wi-Fi scan records + NVS */
    s_cmd_queue = xQueueCreate(16, sizeof(app_cmd_t));
    ESP_ERROR_CHECK(s_cmd_queue ? ESP_OK : ESP_ERR_NO_MEM);
    xTaskCreatePinnedToCore(app_worker_task, "app_worker", 6144, NULL, 5, NULL, 1);

    ESP_LOGI(TAG, "=== Hermes Pocket Booting (ESP32-S3R8) ===");
    ESP_LOGI(TAG, "Internal SRAM free: %lu B | PSRAM free: %lu B",
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* 1. Initialize circular AMOLED display, CST9217 touch, and LVGL UI (PSRAM framebuffers) */
    ESP_ERROR_CHECK(ui_manager_init(&s_settings));

    /* 2. Initialize AXP2101 PMIC on shared BSP I2C bus */
    pmic_axp2101_init();

    /* 3. Initialize 16 kHz stereo-duplex I2S + ES8311 + ES7210 + PSRAM TTS/PTT buffers */
    audio_mgr_init(s_settings.volume);
    audio_mgr_set_playback_done_cb(on_audio_playback_done, NULL);

    /* 4. Start Wi-Fi + TailTiny WireGuard/DERP manager */
    ESP_ERROR_CHECK(tailscale_mgr_init(s_settings.tailscale_enabled, on_tailscale_status, NULL));

    /* 5. Start Hermes Bridge WebSocket client over TailTiny TCP */
    hermes_ws_callbacks_t ws_cbs = {
        .on_connected   = on_ws_connected,
        .on_state       = on_ws_state,
        .on_transcript  = on_ws_transcript,
        .on_reply       = on_ws_reply,
        .on_audio_start = on_ws_audio_start,
        .on_audio_chunk = on_ws_audio_chunk,
        .on_audio_end   = on_ws_audio_end,
        .on_error       = on_ws_error,
        .ctx            = NULL,
    };
    ESP_ERROR_CHECK(hermes_ws_start(&ws_cbs));

    /* 6. Start BOOT button PTT & AXP2101 battery monitor task */
    xTaskCreatePinnedToCore(hardware_monitor_task, "hw_mon", 4096, NULL, 3, NULL, 1);

    ESP_LOGI(TAG, "Post-init Internal SRAM free: %lu B (largest DMA block: %lu B) | PSRAM free: %lu B",
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
