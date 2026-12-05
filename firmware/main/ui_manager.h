#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "app_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize Waveshare CO5300 466x466 AMOLED + CST9217 touch + LVGL 9.6 UI.
 *        Allocates framebuffers and LVGL worker stack in PSRAM; hologram portrait lives in Flash XIP.
 */
esp_err_t ui_manager_init(const hermes_settings_t *initial_settings);

/**
 * @brief Thread-safe UI update methods (safe to call from any FreeRTOS task).
 */
void ui_set_avatar_state(hermes_avatar_state_t state);
void ui_set_conn_state(hermes_conn_state_t state, const char *detail_text);
void ui_set_status_hint(const char *hint);
void ui_add_chat_message(bool is_user, const char *text);
void ui_update_network_info(const char *vpn_ip, const char *wifi_ip, bool bridge_connected, int peer_count);
void ui_update_battery(const hermes_battery_info_t *bat);
void ui_show_main_screen(void);

/**
 * @brief Lock-free/shadow-staged updates for the on-device Wi-Fi Settings screen.
 */
void ui_set_wifi_scan_results(const hermes_wifi_ap_t *aps, int count);
void ui_set_wifi_status(const char *status_text, bool is_error, bool is_connected);

#ifdef __cplusplus
}
#endif
