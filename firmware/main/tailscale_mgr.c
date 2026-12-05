#include "tailscale_mgr.h"
#include "hermes_ws.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "tailtiny_internal.h"
#include "sdkconfig.h"

static const char *TAG = "tailscale_mgr";

#define NVS_NS_WIFI        "hermes_wifi"
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static EventGroupHandle_t     s_wifi_events = NULL;
static SemaphoreHandle_t      s_lock = NULL;
static tailtiny_t            *s_ml = NULL;

static volatile bool          s_desired_enabled = true;
static volatile bool          s_running = false;
static volatile bool          s_wifi_connected = false;
static volatile bool          s_time_synced = false;
static volatile bool          s_vpn_connected = false;
static volatile bool          s_scanning = false;
static volatile bool          s_manual_connecting = false;
static volatile int           s_last_disc_reason = 0;

static char                   s_wifi_ssid[HERMES_WIFI_SSID_MAX] = {0};
static char                   s_wifi_pass[HERMES_WIFI_PASS_MAX] = {0};
static char                   s_wifi_ip[24] = "0.0.0.0";
static char                   s_vpn_ip[24]  = "Off";

static tailscale_status_cb_t  s_status_cb = NULL;
static void                  *s_status_ctx = NULL;

static const char *pick_str(const char *primary, const char *fallback)
{
    if (primary && primary[0] != '\0') {
        return primary;
    }
    return fallback ? fallback : "";
}

static bool wifi_nvs_load(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t s_len = ssid_len;
    size_t p_len = pass_len;
    esp_err_t e1 = nvs_get_str(h, "ssid", ssid, &s_len);
    esp_err_t e2 = nvs_get_str(h, "pass", pass, &p_len);
    nvs_close(h);

    if (e1 == ESP_OK && ssid[0] != '\0') {
        if (e2 != ESP_OK && pass_len > 0) {
            pass[0] = '\0';
        }
        return true;
    }
    return false;
}

static esp_err_t wifi_nvs_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, "ssid", ssid ? ssid : "");
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", pass ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void notify_status(void)
{
    if (s_status_cb) {
        char ip_copy[24];
        tailscale_mgr_get_vpn_ip_str(ip_copy, sizeof(ip_copy));
        s_status_cb(s_wifi_connected, s_vpn_connected, ip_copy, s_status_ctx);
    }
}

static void on_tailtiny_state(tailtiny_t *ml_handle, tailtiny_state_t state, void *user_data)
{
    (void)user_data;
    if (state == ML_STATE_CONNECTED) {
        uint32_t ip = tailtiny_get_vpn_ip(ml_handle);
        char ip_str[16] = {0};
        tailtiny_ip_to_str(ip, ip_str);
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            snprintf(s_vpn_ip, sizeof(s_vpn_ip), "%s", ip_str);
            s_vpn_connected = true;
            xSemaphoreGive(s_lock);
        }
        ESP_LOGI(TAG, "Tailscale CONNECTED — VPN IP: %s", ip_str);
    } else {
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_vpn_connected = false;
            if (!s_desired_enabled) {
                snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Off");
            } else if (state == ML_STATE_CONNECTING || state == ML_STATE_REGISTERING) {
                snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Connecting...");
            } else if (state == ML_STATE_RECONNECTING) {
                snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Reconnecting...");
            } else if (state == ML_STATE_ERROR) {
                snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Auth Error");
            } else {
                snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Idle");
            }
            xSemaphoreGive(s_lock);
        }
        ESP_LOGI(TAG, "Tailscale state changed -> %d", (int)state);
    }
    notify_status();
}

static void on_tailtiny_peer(tailtiny_t *ml_handle, const tailtiny_peer_info_t *peer, void *user_data)
{
    (void)ml_handle;
    (void)user_data;
    if (!peer) return;
    char ip_str[16] = {0};
    tailtiny_ip_to_str(peer->vpn_ip, ip_str);
    ESP_LOGD(TAG, "Tailnet peer: %s (%s) online=%d %s",
             peer->hostname, ip_str, peer->online,
             peer->direct_path ? "DIRECT" : "DERP");
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_wifi_ssid[0] != '\0') {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)data;
        int reason = disc ? disc->reason : -1;
        s_last_disc_reason = reason;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%d)", reason);
        s_wifi_connected = false;
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            snprintf(s_wifi_ip, sizeof(s_wifi_ip), "Disconnected");
            xSemaphoreGive(s_lock);
        }
        notify_status();

        if (s_manual_connecting) {
            /* Signal manual connect failure on auth / not-found errors */
            if (reason == WIFI_REASON_AUTH_FAIL ||
                reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
                reason == WIFI_REASON_NO_AP_FOUND ||
                reason == WIFI_REASON_AUTH_EXPIRE ||
                reason == WIFI_REASON_MIC_FAILURE) {
                xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
            } else {
                esp_wifi_connect();
            }
        } else if (!s_scanning && s_wifi_ssid[0] != '\0') {
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            snprintf(s_wifi_ip, sizeof(s_wifi_ip), IPSTR, IP2STR(&ev->ip_info.ip));
            xSemaphoreGive(s_lock);
        }
        ESP_LOGI(TAG, "Wi-Fi connected to '%s' — IP: %s", s_wifi_ssid, s_wifi_ip);
        s_wifi_connected = true;
        xEventGroupClearBits(s_wifi_events, WIFI_FAIL_BIT);
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        notify_status();
    }
}

static void apply_sta_config(const char *ssid, const char *pass)
{
    wifi_config_t wifi_cfg = { 0 };
    wifi_cfg.sta.threshold.authmode = (pass && pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wifi_cfg.sta.pmf_cfg.capable = true;
    wifi_cfg.sta.pmf_cfg.required = false;
    if (ssid) {
        strncpy((char *)wifi_cfg.sta.ssid, ssid, sizeof(wifi_cfg.sta.ssid) - 1);
    }
    if (pass) {
        strncpy((char *)wifi_cfg.sta.password, pass, sizeof(wifi_cfg.sta.password) - 1);
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
}

static esp_err_t start_wifi(void)
{
    s_wifi_events = xEventGroupCreate();
    if (!s_wifi_events) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        return loop_err;
    }
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    /* Prefer NVS-saved Wi-Fi credentials; fall back to sdkconfig defaults if NVS is empty */
    if (wifi_nvs_load(s_wifi_ssid, sizeof(s_wifi_ssid), s_wifi_pass, sizeof(s_wifi_pass))) {
        ESP_LOGI(TAG, "Loaded saved Wi-Fi SSID from NVS: '%s'", s_wifi_ssid);
    } else {
        const char *ssid = pick_str(CONFIG_HERMES_WIFI_SSID, CONFIG_ML_WIFI_SSID);
        const char *pass = pick_str(CONFIG_HERMES_WIFI_PASSWORD, CONFIG_ML_WIFI_PASSWORD);
        snprintf(s_wifi_ssid, sizeof(s_wifi_ssid), "%s", ssid);
        snprintf(s_wifi_pass, sizeof(s_wifi_pass), "%s", pass);
        ESP_LOGI(TAG, "Using default sdkconfig Wi-Fi SSID: '%s'", s_wifi_ssid);
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    apply_sta_config(s_wifi_ssid, s_wifi_pass);
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    if (s_wifi_ssid[0] == '\0') {
        ESP_LOGW(TAG, "Wi-Fi SSID empty — use on-device Wi-Fi screen or idf.py menuconfig");
    } else {
        ESP_LOGI(TAG, "Connecting to Wi-Fi SSID '%s'...", s_wifi_ssid);
    }
    return ESP_OK;
}

static bool sntp_wait_until_synced(void)
{
    time_t now = 0;
    struct tm timeinfo = {0};
    time(&now);
    gmtime_r(&now, &timeinfo);

    if ((timeinfo.tm_year + 1900) >= 2025) {
        s_time_synced = true;
        return true;
    }

    ESP_LOGI(TAG, "Initializing SNTP (pool.ntp.org) before starting MicroLink/WireGuard...");
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Syncing Clock...");
        xSemaphoreGive(s_lock);
    }
    notify_status();

    if (!esp_sntp_enabled()) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_init();
    } else {
        esp_sntp_restart();
    }

    int attempts = 0;
    while (s_desired_enabled && s_wifi_connected) {
        time(&now);
        gmtime_r(&now, &timeinfo);
        int year = timeinfo.tm_year + 1900;
        if (year >= 2025) {
            s_time_synced = true;
            char ts_buf[32];
            strftime(ts_buf, sizeof(ts_buf), "%Y-%m-%d %H:%M:%S UTC", &timeinfo);
            ESP_LOGI(TAG, "SNTP clock synced: %s (epoch=%lld)", ts_buf, (long long)now);
            return true;
        }
        if ((attempts % 4) == 0) {
            ESP_LOGI(TAG, "Waiting for SNTP sync from pool.ntp.org (current year=%d)...", year);
        }
        attempts++;
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    ESP_LOGW(TAG, "SNTP wait interrupted (wifi=%d, enabled=%d)",
             s_wifi_connected, s_desired_enabled);
    return false;
}

static void tailscale_manager_task(void *arg)
{
    (void)arg;
    const char *auth_key = pick_str(CONFIG_HERMES_TAILSCALE_AUTH_KEY, CONFIG_ML_TAILSCALE_AUTH_KEY);
    const char *dev_name = pick_str(CONFIG_HERMES_DEVICE_NAME, CONFIG_ML_DEVICE_NAME);
    if (dev_name[0] == '\0') {
        dev_name = tailtiny_default_device_name();
    }

    uint32_t priority_ip = 0;
    if (CONFIG_HERMES_TAILSCALE_IP[0] != '\0') {
        priority_ip = tailtiny_parse_ip(CONFIG_HERMES_TAILSCALE_IP);
    }

    while (1) {
        if (s_desired_enabled && !s_running) {
            if (!s_wifi_connected) {
                if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                    snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Wait Wi-Fi");
                    xSemaphoreGive(s_lock);
                }
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }

            /* Block until SNTP syncs system clock (year >= 2025) BEFORE starting MicroLink/WG */
            if (!s_time_synced) {
                if (!sntp_wait_until_synced()) {
                    vTaskDelay(pdMS_TO_TICKS(500));
                    continue;
                }
            }

            if (auth_key[0] == '\0') {
                ESP_LOGW(TAG, "Tailscale auth key empty — set CONFIG_HERMES_TAILSCALE_AUTH_KEY in menuconfig");
                if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                    snprintf(s_vpn_ip, sizeof(s_vpn_ip), "No Auth Key");
                    xSemaphoreGive(s_lock);
                }
                notify_status();
                vTaskDelay(pdMS_TO_TICKS(3000));
                continue;
            }

            if (!s_ml) {
                tailtiny_config_t ml_cfg = {
                    .auth_key          = auth_key,
                    .device_name       = dev_name,
                    .enable_derp       = true,
                    .enable_stun       = true,
                    .enable_disco      = true,
                    .max_peers         = CONFIG_ML_MAX_PEERS,
                    .wifi_tx_power_dbm = 13,
                    .priority_peer_ip  = priority_ip,
                };
                s_ml = tailtiny_init(&ml_cfg);
                if (!s_ml) {
                    ESP_LOGE(TAG, "tailtiny_init() failed");
                    vTaskDelay(pdMS_TO_TICKS(3000));
                    continue;
                }
                tailtiny_set_state_callback(s_ml, on_tailtiny_state, NULL);
                tailtiny_set_peer_callback(s_ml, on_tailtiny_peer, NULL);
            }

            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Connecting...");
                xSemaphoreGive(s_lock);
            }
            notify_status();

            ESP_LOGI(TAG, "Starting TailTiny (device=%s, derp=ON, priority_peer=%s)...",
                     dev_name, CONFIG_HERMES_TAILSCALE_IP);
            esp_err_t err = tailtiny_start(s_ml);
            if (err == ESP_OK) {
                s_running = true;
            } else {
                ESP_LOGE(TAG, "tailtiny_start() failed: %s", esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(3000));
            }
        } else if (!s_desired_enabled && s_running) {
            ESP_LOGI(TAG, "Stopping TailTiny (user switched Tailscale OFF)...");
            s_vpn_connected = false;
            if (s_ml) {
                esp_err_t err = tailtiny_stop(s_ml);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "tailtiny_stop() returned %s", esp_err_to_name(err));
                }
            }
            s_running = false;
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Off");
                xSemaphoreGive(s_lock);
            }
            notify_status();
        }

        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

/* ============================================================================
 * On-Device Wi-Fi Scan & Live Reconnect (called from background app_worker)
 * ========================================================================== */

static int cmp_ap_rssi_desc(const void *a, const void *b)
{
    const hermes_wifi_ap_t *pa = (const hermes_wifi_ap_t *)a;
    const hermes_wifi_ap_t *pb = (const hermes_wifi_ap_t *)b;
    return (int)pb->rssi - (int)pa->rssi;
}

esp_err_t tailscale_mgr_scan_wifi(hermes_wifi_ap_t *out_aps, int max_aps, int *out_count)
{
    if (!out_aps || max_aps <= 0 || !out_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    s_scanning = true;
    /* If disconnected and actively retrying, stop pending connect so scan never hits ESP_ERR_WIFI_STATE */
    if (!s_wifi_connected) {
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };

    ESP_LOGI(TAG, "Starting background Wi-Fi scan...");
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
        s_scanning = false;
        if (!s_wifi_connected && s_wifi_ssid[0] != '\0') {
            esp_wifi_connect();
        }
        return err;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num > 32) {
        ap_num = 32;
    }

    wifi_ap_record_t *records = NULL;
    if (ap_num > 0) {
        records = calloc(ap_num, sizeof(wifi_ap_record_t));
        if (records && esp_wifi_scan_get_ap_records(&ap_num, records) == ESP_OK) {
            int unique = 0;
            for (uint16_t i = 0; i < ap_num; i++) {
                const char *ssid = (const char *)records[i].ssid;
                if (ssid[0] == '\0') continue;

                /* Deduplicate SSIDs, keeping strongest RSSI */
                int existing = -1;
                for (int j = 0; j < unique; j++) {
                    if (strcmp(out_aps[j].ssid, ssid) == 0) {
                        existing = j;
                        break;
                    }
                }
                if (existing >= 0) {
                    if (records[i].rssi > out_aps[existing].rssi) {
                        out_aps[existing].rssi = records[i].rssi;
                        out_aps[existing].locked = (records[i].authmode != WIFI_AUTH_OPEN);
                    }
                } else if (unique < max_aps) {
                    snprintf(out_aps[unique].ssid, sizeof(out_aps[unique].ssid), "%s", ssid);
                    out_aps[unique].rssi = records[i].rssi;
                    out_aps[unique].locked = (records[i].authmode != WIFI_AUTH_OPEN);
                    unique++;
                }
            }
            if (unique > 1) {
                qsort(out_aps, (size_t)unique, sizeof(hermes_wifi_ap_t), cmp_ap_rssi_desc);
            }
            *out_count = unique;
        }
        free(records);
    }

    s_scanning = false;
    if (!s_wifi_connected && s_wifi_ssid[0] != '\0') {
        esp_wifi_connect();
    }

    ESP_LOGI(TAG, "Wi-Fi scan complete: %d unique networks found", *out_count);
    return ESP_OK;
}

esp_err_t tailscale_mgr_connect_wifi(const char *ssid, const char *password,
                                     char *status_buf, size_t status_buf_len)
{
    if (!ssid || ssid[0] == '\0') {
        if (status_buf && status_buf_len > 0) {
            snprintf(status_buf, status_buf_len, "SSID cannot be empty");
        }
        return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGI(TAG, "Switching Wi-Fi to '%s' (saving to NVS)...", ssid);

    /* Close active WebSocket first so it cleanly reconnects over the new network */
    hermes_ws_disconnect();

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        snprintf(s_wifi_ssid, sizeof(s_wifi_ssid), "%s", ssid);
        snprintf(s_wifi_pass, sizeof(s_wifi_pass), "%s", password ? password : "");
        snprintf(s_wifi_ip, sizeof(s_wifi_ip), "Connecting...");
        xSemaphoreGive(s_lock);
    }

    /* Persist new credentials to NVS immediately */
    esp_err_t nvs_err = wifi_nvs_save(s_wifi_ssid, s_wifi_pass);
    if (nvs_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to persist Wi-Fi credentials to NVS: %s", esp_err_to_name(nvs_err));
    }

    s_manual_connecting = true;
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(150));
    apply_sta_config(s_wifi_ssid, s_wifi_pass);
    esp_wifi_connect();

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE,
        pdFALSE,
        pdMS_TO_TICKS(15000));

    s_manual_connecting = false;

    if (bits & WIFI_CONNECTED_BIT) {
        char ip_now[24] = {0};
        tailscale_mgr_get_wifi_ip_str(ip_now, sizeof(ip_now));
        if (status_buf && status_buf_len > 0) {
            snprintf(status_buf, status_buf_len, "Connected: %s", ip_now);
        }

        /* Rebind active TailTiny session to the new Wi-Fi interface without rebooting */
        if (s_desired_enabled && s_running && s_ml) {
            ESP_LOGI(TAG, "Rebinding TailTiny to new Wi-Fi interface (%s)...", ip_now);
            esp_err_t rb_err = tailtiny_rebind(s_ml);
            if (rb_err != ESP_OK) {
                ESP_LOGW(TAG, "tailtiny_rebind returned %s; restarting TailTiny cleanly",
                         esp_err_to_name(rb_err));
                tailtiny_stop(s_ml);
                s_running = false;
                s_vpn_connected = false;
            }
        }
        notify_status();
        return ESP_OK;
    }

    ESP_LOGW(TAG, "Wi-Fi connect to '%s' failed (reason=%d)", s_wifi_ssid, s_last_disc_reason);
    if (status_buf && status_buf_len > 0) {
        if (s_last_disc_reason == WIFI_REASON_NO_AP_FOUND) {
            snprintf(status_buf, status_buf_len, "Failed — network not found");
        } else {
            snprintf(status_buf, status_buf_len, "Failed — check password");
        }
    }
    notify_status();
    return ESP_FAIL;
}

esp_err_t tailscale_mgr_init(bool initial_enabled, tailscale_status_cb_t cb, void *ctx)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    s_desired_enabled = initial_enabled;
    s_status_cb = cb;
    s_status_ctx = ctx;

    snprintf(s_vpn_ip, sizeof(s_vpn_ip), initial_enabled ? "Wait Wi-Fi" : "Off");

    esp_err_t err = start_wifi();
    if (err != ESP_OK) {
        return err;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(
        tailscale_manager_task, "ts_mgr", 6144, NULL, 4, NULL, 1);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

void tailscale_mgr_set_enabled(bool enabled)
{
    s_desired_enabled = enabled;
    if (!enabled && !s_running) {
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            snprintf(s_vpn_ip, sizeof(s_vpn_ip), "Off");
            xSemaphoreGive(s_lock);
        }
        notify_status();
    }
}

bool tailscale_mgr_is_enabled(void)
{
    return s_desired_enabled;
}

bool tailscale_mgr_is_wifi_connected(void)
{
    return s_wifi_connected;
}

bool tailscale_mgr_is_time_synced(void)
{
    return s_time_synced;
}

bool tailscale_mgr_is_derp_connected(void)
{
    return s_running && s_ml && s_ml->derp.connected;
}

bool tailscale_mgr_is_connected(void)
{
    return s_running && s_vpn_connected && s_ml && tailtiny_is_connected(s_ml);
}

tailtiny_t *tailscale_mgr_get_handle(void)
{
    return s_ml;
}

void tailscale_mgr_get_vpn_ip_str(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(buf, len, "%s", s_vpn_ip);
        xSemaphoreGive(s_lock);
    } else {
        snprintf(buf, len, "Unknown");
    }
}

void tailscale_mgr_get_wifi_ip_str(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(buf, len, "%s", s_wifi_ip);
        xSemaphoreGive(s_lock);
    } else {
        snprintf(buf, len, "0.0.0.0");
    }
}

void tailscale_mgr_get_wifi_ssid(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    if (s_lock && xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        snprintf(buf, len, "%s", s_wifi_ssid);
        xSemaphoreGive(s_lock);
    } else {
        buf[0] = '\0';
    }
}

int tailscale_mgr_get_peer_count(void)
{
    if (s_ml && s_running) {
        return tailtiny_get_peer_count(s_ml);
    }
    return 0;
}
