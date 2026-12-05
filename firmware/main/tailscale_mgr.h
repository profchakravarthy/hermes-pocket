#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "app_state.h"
#include "tailtiny.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*tailscale_status_cb_t)(bool wifi_up, bool vpn_up, const char *vpn_ip, void *ctx);

/**
 * @brief Initialize Wi-Fi STA (loading saved NVS credentials first, falling back to Kconfig)
 *        and start the TailTiny manager task.
 */
esp_err_t tailscale_mgr_init(bool initial_enabled, tailscale_status_cb_t cb, void *ctx);

/**
 * @brief Request Tailscale to turn On or Off asynchronously (safe to call from UI).
 */
void tailscale_mgr_set_enabled(bool enabled);

/**
 * @brief Perform a blocking Wi-Fi scan (call ONLY from background worker task, never LVGL!).
 * @param out_aps    Destination array for discovered APs (deduplicated, sorted by strongest RSSI).
 * @param max_aps    Capacity of out_aps.
 * @param out_count  Number of APs written.
 */
esp_err_t tailscale_mgr_scan_wifi(hermes_wifi_ap_t *out_aps, int max_aps, int *out_count);

/**
 * @brief Persist new Wi-Fi credentials to NVS, connect to the new network, and cleanly
 *        rebind/reconnect TailTiny + Hermes WebSocket without rebooting.
 *        Call ONLY from background worker task (never LVGL).
 * @param ssid           Target SSID.
 * @param password       WPA2/WPA3 password (empty string for open networks).
 * @param status_buf     Optional buffer receiving human-readable result ("Connected: x.x.x.x" or error).
 * @param status_buf_len Size of status_buf.
 */
esp_err_t tailscale_mgr_connect_wifi(const char *ssid, const char *password,
                                     char *status_buf, size_t status_buf_len);

bool tailscale_mgr_is_enabled(void);
bool tailscale_mgr_is_wifi_connected(void);
bool tailscale_mgr_is_time_synced(void);
bool tailscale_mgr_is_derp_connected(void);
bool tailscale_mgr_is_connected(void);

tailtiny_t *tailscale_mgr_get_handle(void);

void tailscale_mgr_get_vpn_ip_str(char *buf, size_t len);
void tailscale_mgr_get_wifi_ip_str(char *buf, size_t len);
void tailscale_mgr_get_wifi_ssid(char *buf, size_t len);
int  tailscale_mgr_get_peer_count(void);

#ifdef __cplusplus
}
#endif
