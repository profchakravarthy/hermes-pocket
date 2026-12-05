#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HERMES_AUDIO_SAMPLE_RATE     16000
#define HERMES_AUDIO_CHANNELS        1
#define HERMES_AUDIO_BITS_PER_SAMPLE 16

#define HERMES_CHAT_MAX_ENTRIES      16
#define HERMES_CHAT_TEXT_MAX         384

#define HERMES_WIFI_SCAN_MAX_APS     16
#define HERMES_WIFI_SSID_MAX         33
#define HERMES_WIFI_PASS_MAX         65

typedef enum {
    HERMES_AVATAR_IDLE = 0,
    HERMES_AVATAR_LISTENING,
    HERMES_AVATAR_THINKING,
    HERMES_AVATAR_SPEAKING,
} hermes_avatar_state_t;

typedef enum {
    HERMES_CONN_WIFI_CONNECTING = 0,
    HERMES_CONN_TAILSCALE_OFF,
    HERMES_CONN_TAILSCALE_CONNECTING,
    HERMES_CONN_BRIDGE_CONNECTING,
    HERMES_CONN_READY,
    HERMES_CONN_ERROR,
} hermes_conn_state_t;

typedef struct {
    bool is_user;
    char text[HERMES_CHAT_TEXT_MAX];
} hermes_chat_entry_t;

typedef struct {
    int  percent;          /* 0..100, or -1 if unavailable */
    int  voltage_mv;       /* Battery voltage in mV, or 0 */
    bool charging;
    bool vbus_present;
    bool battery_present;
} hermes_battery_info_t;

typedef struct {
    int  brightness;       /* 10..100 % */
    int  volume;           /* 0..100 % */
    bool tailscale_enabled;
} hermes_settings_t;

typedef struct {
    char   ssid[HERMES_WIFI_SSID_MAX];
    int8_t rssi;
    bool   locked;
} hermes_wifi_ap_t;

/* Non-blocking application action dispatchers (safe to call from LVGL callbacks) */
void app_request_ptt_start(void);
void app_request_ptt_stop(void);
void app_request_send_prompt(const char *prompt);
void app_request_tailscale_enable(bool enable);
void app_request_set_brightness(int percent);
void app_request_set_volume(int percent);
void app_request_wifi_scan(void);
void app_request_wifi_connect(const char *ssid, const char *password);

#ifdef __cplusplus
}
#endif
