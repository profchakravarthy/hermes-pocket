#include "ui_manager.h"
#include "audio_mgr.h"
#include "cyberbot_hologram.h"
#include "tailscale_mgr.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "bsp/esp32_s3_touch_amoled_1_75.h"
#include "bsp/touch.h"
#include "lvgl.h"
#include "sdkconfig.h"

static const char *TAG = "ui_mgr";

/* High-contrast holographic OLED palette */
#define COL_BG_BLACK       lv_color_hex(0x000000)
#define COL_CARD_BG        lv_color_hex(0x0E1420)
#define COL_CARD_BG_ALT    lv_color_hex(0x162032)
#define COL_CARD_BORDER    lv_color_hex(0x1F324D)
#define COL_TEXT_PRIMARY   lv_color_hex(0xF0F9FF)
#define COL_TEXT_MUTED     lv_color_hex(0x7C93B0)
#define COL_HOLO_CYAN      lv_color_hex(0x00E5FF)
#define COL_HOLO_ICE       lv_color_hex(0xCCFBF1)
#define COL_HOLO_TURQ      lv_color_hex(0x2DD4BF)
#define COL_HOLO_TRACK     lv_color_hex(0x072433)
#define COL_ACCENT_CYAN    lv_color_hex(0x38BDF8)
#define COL_ACCENT_EMERALD lv_color_hex(0x34D399)
#define COL_ACCENT_AMBER   lv_color_hex(0xFBBF24)
#define COL_ACCENT_ROSE    lv_color_hex(0xFB7185)
#define COL_ACCENT_INDIGO  lv_color_hex(0x818CF8)
#define COL_BUBBLE_USER    lv_color_hex(0x163858)
#define COL_BUBBLE_HERMES  lv_color_hex(0x121A28)

#define NUM_TILES          5
#define NUM_SCANLINES      16

typedef struct {
    const char *label;
    const char *prompt;
} ask_preset_t;

static const ask_preset_t s_presets[4] = {
    { CONFIG_HERMES_PRESET_1_LABEL, CONFIG_HERMES_PRESET_1_PROMPT },
    { CONFIG_HERMES_PRESET_2_LABEL, CONFIG_HERMES_PRESET_2_PROMPT },
    { CONFIG_HERMES_PRESET_3_LABEL, CONFIG_HERMES_PRESET_3_PROMPT },
    { CONFIG_HERMES_PRESET_4_LABEL, CONFIG_HERMES_PRESET_4_PROMPT },
};

/* Core tileview widgets */
static lv_obj_t *s_tileview = NULL;
static lv_obj_t *s_tiles[NUM_TILES] = {0};
static lv_obj_t *s_page_dots[NUM_TILES] = {0};

/* Tile 0: 3D Hologram Female Cyberbot Watch Face */
static lv_obj_t *s_hud_arc = NULL;
static lv_obj_t *s_hud_halo = NULL;
static lv_obj_t *s_holo_container = NULL;
static lv_obj_t *s_holo_img = NULL;
static lv_obj_t *s_mouth_outer = NULL;
static lv_obj_t *s_mouth_glow = NULL;
static lv_obj_t *s_scan_lines[NUM_SCANLINES] = {0};
static lv_obj_t *s_scan_sweep = NULL;
static lv_obj_t *s_clock_label = NULL;
static lv_obj_t *s_mini_wifi_lbl = NULL;
static lv_obj_t *s_mini_ts_dot = NULL;
static lv_obj_t *s_mini_ts_lbl = NULL;
static lv_obj_t *s_mini_bat_lbl = NULL;
static lv_obj_t *s_state_pill = NULL;
static lv_obj_t *s_state_label = NULL;
static lv_obj_t *s_hint_label = NULL;
static lv_timer_t *s_lipsync_timer = NULL;

/* Tile 1: On-Device Wi-Fi Scanner & Manual Entry */
static lv_obj_t *s_wifi_browse_view = NULL;
static lv_obj_t *s_wifi_entry_view = NULL;
static lv_obj_t *s_wifi_status_lbl = NULL;
static lv_obj_t *s_wifi_scan_btn = NULL;
static lv_obj_t *s_wifi_list = NULL;
static lv_obj_t *s_wifi_entry_title = NULL;
static lv_obj_t *s_wifi_ssid_ta = NULL;
static lv_obj_t *s_wifi_pass_ta = NULL;
static lv_obj_t *s_wifi_eye_lbl = NULL;
static lv_obj_t *s_wifi_kb = NULL;
static bool      s_wifi_pass_hidden = true;
static hermes_wifi_ap_t s_displayed_aps[HERMES_WIFI_SCAN_MAX_APS];
static int       s_displayed_ap_count = 0;

/* Tile 3: Chats */
static lv_obj_t *s_chat_list = NULL;
static lv_obj_t *s_chat_empty_lbl = NULL;
static int       s_chat_count = 0;

/* Tile 4: Settings */
static lv_obj_t *s_ts_switch = NULL;
static lv_obj_t *s_vpn_ip_label = NULL;
static lv_obj_t *s_wifi_ip_label = NULL;
static lv_obj_t *s_bridge_status_label = NULL;
static lv_obj_t *s_bright_slider = NULL;
static lv_obj_t *s_bright_val_label = NULL;
static lv_obj_t *s_vol_slider = NULL;
static lv_obj_t *s_vol_val_label = NULL;
static lv_obj_t *s_bat_label = NULL;
static lv_obj_t *s_bat_bar = NULL;

/* Runtime animation & state */
static volatile hermes_avatar_state_t s_avatar_state = HERMES_AVATAR_IDLE;
static hermes_avatar_state_t s_applied_avatar_state = HERMES_AVATAR_IDLE;
static int      s_last_conn_state = -1;
static bool     s_touch_ptt_active = false;
static uint32_t s_anim_tick = 0;

/* Lock-free/spinlock shadow structures staged by background tasks and applied inside
 * LVGL's own 50 ms timer callback so background tasks NEVER block on esp_lv_adapter_lock(). */
static portMUX_TYPE s_telemetry_mux = portMUX_INITIALIZER_UNLOCKED;

static struct {
    bool dirty;
    char vpn_ip[24];
    char wifi_ip[24];
    bool bridge_connected;
    int  peer_count;
} s_net_shadow = {0};

static struct {
    bool dirty;
    hermes_battery_info_t info;
} s_bat_shadow = {0};

static struct {
    bool dirty;
    int  count;
    hermes_wifi_ap_t aps[HERMES_WIFI_SCAN_MAX_APS];
} s_wifi_scan_shadow = {0};

static struct {
    bool dirty;
    char text[64];
    bool is_error;
    bool is_connected;
} s_wifi_status_shadow = {0};

/* Forward declarations */
static void wifi_open_entry_view(const char *prefill_ssid, bool manual_mode);
static void wifi_close_entry_view(void);

/* ============================================================================
 * Helpers & Page Dots
 * ========================================================================== */

static void update_page_dots(int active_idx)
{
    for (int i = 0; i < NUM_TILES; i++) {
        if (!s_page_dots[i]) continue;
        if (i == active_idx) {
            lv_obj_set_size(s_page_dots[i], 14, 5);
            lv_obj_set_style_bg_color(s_page_dots[i], COL_HOLO_CYAN, 0);
            lv_obj_set_style_bg_opa(s_page_dots[i], LV_OPA_COVER, 0);
        } else {
            lv_obj_set_size(s_page_dots[i], 5, 5);
            lv_obj_set_style_bg_color(s_page_dots[i], COL_TEXT_MUTED, 0);
            lv_obj_set_style_bg_opa(s_page_dots[i], LV_OPA_50, 0);
        }
    }
}

static void on_tileview_changed(lv_event_t *e)
{
    lv_obj_t *tv = lv_event_get_target(e);
    lv_obj_t *act = lv_tileview_get_tile_active(tv);
    for (int i = 0; i < NUM_TILES; i++) {
        if (act == s_tiles[i]) {
            update_page_dots(i);
            break;
        }
    }
}

static const char *battery_symbol_for(const hermes_battery_info_t *bat)
{
    if (bat->charging) return LV_SYMBOL_CHARGE;
    if (bat->percent >= 85) return LV_SYMBOL_BATTERY_FULL;
    if (bat->percent >= 60) return LV_SYMBOL_BATTERY_3;
    if (bat->percent >= 35) return LV_SYMBOL_BATTERY_2;
    if (bat->percent >= 15) return LV_SYMBOL_BATTERY_1;
    return LV_SYMBOL_BATTERY_EMPTY;
}

/* ============================================================================
 * Hologram Animations (`lv_anim_t`) & State-Reactive Styling
 * ========================================================================== */

static void holo_float_y_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, v);
}

static void scan_sweep_y_cb(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, v);
}

static void apply_avatar_theme(hermes_avatar_state_t st)
{
    s_applied_avatar_state = st;

    lv_color_t ring_col = COL_HOLO_CYAN;
    lv_color_t scan_col = COL_HOLO_CYAN;
    lv_opa_t   scan_opa = LV_OPA_10;
    lv_opa_t   sweep_opa = LV_OPA_30;
    const char *state_txt = "HERMES";
    const char *hint_txt  = "Hold face or BOOT";

    switch (st) {
    case HERMES_AVATAR_LISTENING:
        ring_col  = COL_HOLO_ICE;
        scan_col  = COL_HOLO_ICE;
        scan_opa  = LV_OPA_20;
        sweep_opa = LV_OPA_50;
        state_txt = "LISTENING";
        hint_txt  = "Release to send";
        break;
    case HERMES_AVATAR_THINKING:
        ring_col  = COL_ACCENT_AMBER;
        scan_col  = COL_ACCENT_CYAN;
        scan_opa  = LV_OPA_10;
        sweep_opa = LV_OPA_40;
        state_txt = "THINKING";
        hint_txt  = "Processing...";
        break;
    case HERMES_AVATAR_SPEAKING:
        ring_col  = COL_HOLO_TURQ;
        scan_col  = COL_HOLO_TURQ;
        scan_opa  = LV_OPA_20;
        sweep_opa = LV_OPA_40;
        state_txt = "SPEAKING";
        hint_txt  = "Hermes replying";
        break;
    case HERMES_AVATAR_IDLE:
    default:
        ring_col  = COL_HOLO_CYAN;
        scan_col  = COL_HOLO_CYAN;
        scan_opa  = LV_OPA_10;
        sweep_opa = LV_OPA_30;
        state_txt = "HERMES";
        hint_txt  = "Hold face or BOOT";
        break;
    }

    if (s_hud_arc) {
        lv_obj_set_style_arc_color(s_hud_arc, ring_col, LV_PART_INDICATOR);
    }
    if (s_hud_halo) {
        lv_obj_set_style_border_color(s_hud_halo, ring_col, 0);
    }
    for (int i = 0; i < NUM_SCANLINES; i++) {
        if (s_scan_lines[i]) {
            lv_obj_set_style_bg_color(s_scan_lines[i], scan_col, 0);
            lv_obj_set_style_bg_opa(s_scan_lines[i], scan_opa, 0);
        }
    }
    if (s_scan_sweep) {
        lv_obj_set_style_bg_color(s_scan_sweep, ring_col, 0);
        lv_obj_set_style_bg_opa(s_scan_sweep, sweep_opa, 0);
    }
    if (s_state_pill) {
        lv_obj_set_style_border_color(s_state_pill, ring_col, 0);
    }
    if (s_state_label) {
        lv_label_set_text(s_state_label, state_txt);
        lv_obj_set_style_text_color(s_state_label, ring_col, 0);
    }
    if (s_hint_label) {
        lv_label_set_text(s_hint_label, hint_txt);
    }

    /* Lip-sync timer runs ONLY while speaking; otherwise return cleanly to resting closed lips */
    if (st == HERMES_AVATAR_SPEAKING) {
        if (s_lipsync_timer) {
            lv_timer_resume(s_lipsync_timer);
        }
    } else {
        if (s_lipsync_timer) {
            lv_timer_pause(s_lipsync_timer);
        }
        if (s_mouth_outer) {
            lv_obj_set_hidden(s_mouth_outer, true);
        }
    }
}

static void on_scanned_ap_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_displayed_ap_count) return;
    wifi_open_entry_view(s_displayed_aps[idx].ssid, false);
}

static void rebuild_wifi_list_in_lvgl(const hermes_wifi_ap_t *aps, int count)
{
    if (!s_wifi_list) return;
    lv_obj_clean(s_wifi_list);

    s_displayed_ap_count = (count > HERMES_WIFI_SCAN_MAX_APS) ? HERMES_WIFI_SCAN_MAX_APS : count;
    if (s_displayed_ap_count > 0) {
        memcpy(s_displayed_aps, aps, (size_t)s_displayed_ap_count * sizeof(hermes_wifi_ap_t));
    }

    if (s_displayed_ap_count == 0) {
        lv_obj_t *empty = lv_label_create(s_wifi_list);
        lv_label_set_text(empty, "No networks found.\nTap Scan or Manual.");
        lv_obj_set_width(empty, 280);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(empty, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(empty, COL_TEXT_MUTED, 0);
        lv_obj_set_style_pad_top(empty, 48, 0);
        return;
    }

    for (int i = 0; i < s_displayed_ap_count; i++) {
        const hermes_wifi_ap_t *ap = &s_displayed_aps[i];

        lv_obj_t *btn = lv_button_create(s_wifi_list);
        lv_obj_set_size(btn, 304, 46);
        lv_obj_set_style_radius(btn, 14, 0);
        lv_obj_set_style_bg_color(btn, COL_CARD_BG, 0);
        lv_obj_set_style_bg_color(btn, COL_CARD_BG_ALT, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, COL_CARD_BORDER, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_pad_hor(btn, 12, 0);
        lv_obj_set_style_pad_ver(btn, 4, 0);
        lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_add_event_cb(btn, on_scanned_ap_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        /* Left: SSID name */
        lv_obj_t *ssid_lbl = lv_label_create(btn);
        lv_label_set_text(ssid_lbl, ap->ssid);
        lv_label_set_long_mode(ssid_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(ssid_lbl, 168);
        lv_obj_set_style_text_font(ssid_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(ssid_lbl, COL_TEXT_PRIMARY, 0);

        /* Right: Lock badge + RSSI + Wi-Fi signal icon */
        lv_obj_t *meta = lv_obj_create(btn);
        lv_obj_set_size(meta, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(meta, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(meta, 0, 0);
        lv_obj_set_style_pad_all(meta, 0, 0);
        lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(meta, 6, 0);
        lv_obj_set_clickable(meta, false);
        lv_obj_set_scrollable(meta, false);

        if (ap->locked) {
            lv_obj_t *lock_lbl = lv_label_create(meta);
            lv_label_set_text(lock_lbl, "WPA");
            lv_obj_set_style_text_font(lock_lbl, &lv_font_montserrat_12, 0);
            lv_obj_set_style_text_color(lock_lbl, COL_ACCENT_AMBER, 0);
        }

        lv_color_t sig_col = (ap->rssi >= -60) ? COL_ACCENT_EMERALD :
                             (ap->rssi >= -75) ? COL_ACCENT_CYAN : COL_ACCENT_ROSE;

        lv_obj_t *rssi_lbl = lv_label_create(meta);
        lv_label_set_text_fmt(rssi_lbl, "%s %d", LV_SYMBOL_WIFI, (int)ap->rssi);
        lv_obj_set_style_text_font(rssi_lbl, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(rssi_lbl, sig_col, 0);
    }
}

static void apply_pending_telemetry_in_lvgl(void)
{
    /* Update digital clock every ~1s */
    if ((s_anim_tick % 20) == 0 && s_clock_label) {
        time_t now = 0;
        struct tm ti = {0};
        time(&now);
        localtime_r(&now, &ti);
        if ((ti.tm_year + 1900) >= 2025) {
            lv_label_set_text_fmt(s_clock_label, "%02d:%02d", ti.tm_hour, ti.tm_min);
        } else {
            lv_label_set_text(s_clock_label, "--:--");
        }
    }

    if (s_net_shadow.dirty) {
        char vpn_ip[24];
        char wifi_ip[24];
        bool bridge_connected;
        int peer_count;
        portENTER_CRITICAL(&s_telemetry_mux);
        memcpy(vpn_ip, s_net_shadow.vpn_ip, sizeof(vpn_ip));
        memcpy(wifi_ip, s_net_shadow.wifi_ip, sizeof(wifi_ip));
        bridge_connected = s_net_shadow.bridge_connected;
        peer_count = s_net_shadow.peer_count;
        s_net_shadow.dirty = false;
        portEXIT_CRITICAL(&s_telemetry_mux);

        /* Settings screen network card */
        if (s_vpn_ip_label) {
            if (peer_count > 0) {
                lv_label_set_text_fmt(s_vpn_ip_label, "VPN IP: %s (%d peers)", vpn_ip, peer_count);
            } else {
                lv_label_set_text_fmt(s_vpn_ip_label, "VPN IP: %s", vpn_ip);
            }
        }
        if (s_wifi_ip_label) {
            lv_label_set_text_fmt(s_wifi_ip_label, "Wi-Fi: %s", wifi_ip);
        }
        if (s_bridge_status_label) {
            lv_label_set_text_fmt(s_bridge_status_label, "Bridge: %s:%d (%s)",
                                  CONFIG_HERMES_TAILSCALE_IP,
                                  CONFIG_HERMES_BRIDGE_PORT,
                                  bridge_connected ? "Connected" : "Waiting");
            lv_obj_set_style_text_color(s_bridge_status_label,
                                        bridge_connected ? COL_ACCENT_EMERALD : COL_TEXT_MUTED, 0);
        }

        /* Compact top-arc Wi-Fi indicator on Hologram Watch Face */
        if (s_mini_wifi_lbl) {
            bool wifi_ok = tailscale_mgr_is_wifi_connected();
            lv_obj_set_style_text_color(s_mini_wifi_lbl,
                                        wifi_ok ? COL_HOLO_CYAN : COL_TEXT_MUTED, 0);
        }
    }

    if (s_bat_shadow.dirty) {
        hermes_battery_info_t bat;
        portENTER_CRITICAL(&s_telemetry_mux);
        bat = s_bat_shadow.info;
        s_bat_shadow.dirty = false;
        portEXIT_CRITICAL(&s_telemetry_mux);

        /* Compact top-arc Battery indicator on Hologram Watch Face */
        if (s_mini_bat_lbl) {
            if (bat.percent >= 0) {
                lv_color_t col = (bat.percent <= 20) ? COL_ACCENT_ROSE :
                                 (bat.percent <= 45) ? COL_ACCENT_AMBER : COL_ACCENT_EMERALD;
                lv_label_set_text_fmt(s_mini_bat_lbl, "%s %d%%", battery_symbol_for(&bat), bat.percent);
                lv_obj_set_style_text_color(s_mini_bat_lbl, col, 0);
            } else if (bat.vbus_present) {
                lv_label_set_text(s_mini_bat_lbl, LV_SYMBOL_CHARGE " USB");
                lv_obj_set_style_text_color(s_mini_bat_lbl, COL_HOLO_CYAN, 0);
            } else {
                lv_label_set_text(s_mini_bat_lbl, LV_SYMBOL_BATTERY_EMPTY " --");
                lv_obj_set_style_text_color(s_mini_bat_lbl, COL_TEXT_MUTED, 0);
            }
        }

        /* Settings screen Battery card */
        if (bat.percent >= 0) {
            if (s_bat_label) {
                if (bat.charging) {
                    lv_label_set_text_fmt(s_bat_label, "Battery: %d%% (Charging)", bat.percent);
                } else if (bat.voltage_mv > 0) {
                    lv_label_set_text_fmt(s_bat_label, "Battery: %d%% (%d.%02dV)",
                                          bat.percent,
                                          bat.voltage_mv / 1000,
                                          (bat.voltage_mv % 1000) / 10);
                } else {
                    lv_label_set_text_fmt(s_bat_label, "Battery: %d%%", bat.percent);
                }
                lv_color_t col = (bat.percent <= 20) ? COL_ACCENT_ROSE :
                                 (bat.percent <= 45) ? COL_ACCENT_AMBER : COL_ACCENT_EMERALD;
                lv_obj_set_style_text_color(s_bat_label, col, 0);
                if (s_bat_bar) {
                    lv_obj_set_style_bg_color(s_bat_bar, col, LV_PART_INDICATOR);
                }
            }
            if (s_bat_bar) {
                lv_bar_set_value(s_bat_bar, bat.percent, LV_ANIM_ON);
            }
        } else if (bat.vbus_present) {
            if (s_bat_label) {
                lv_label_set_text(s_bat_label, "Battery: USB Power (No Batt)");
                lv_obj_set_style_text_color(s_bat_label, COL_ACCENT_CYAN, 0);
            }
            if (s_bat_bar) {
                lv_bar_set_value(s_bat_bar, 100, LV_ANIM_OFF);
            }
        } else {
            if (s_bat_label) {
                lv_label_set_text(s_bat_label, "Battery (AXP2101): N/A");
                lv_obj_set_style_text_color(s_bat_label, COL_TEXT_MUTED, 0);
            }
        }
    }

    if (s_wifi_scan_shadow.dirty) {
        hermes_wifi_ap_t local_aps[HERMES_WIFI_SCAN_MAX_APS];
        int count = 0;
        portENTER_CRITICAL(&s_telemetry_mux);
        count = s_wifi_scan_shadow.count;
        if (count > HERMES_WIFI_SCAN_MAX_APS) count = HERMES_WIFI_SCAN_MAX_APS;
        if (count > 0) {
            memcpy(local_aps, s_wifi_scan_shadow.aps, (size_t)count * sizeof(hermes_wifi_ap_t));
        }
        s_wifi_scan_shadow.dirty = false;
        portEXIT_CRITICAL(&s_telemetry_mux);

        rebuild_wifi_list_in_lvgl(local_aps, count);
        if (s_wifi_scan_btn) {
            lv_obj_remove_state(s_wifi_scan_btn, LV_STATE_DISABLED);
        }
    }

    if (s_wifi_status_shadow.dirty) {
        char msg[64];
        bool is_err, is_conn;
        portENTER_CRITICAL(&s_telemetry_mux);
        memcpy(msg, s_wifi_status_shadow.text, sizeof(msg));
        is_err = s_wifi_status_shadow.is_error;
        is_conn = s_wifi_status_shadow.is_connected;
        s_wifi_status_shadow.dirty = false;
        portEXIT_CRITICAL(&s_telemetry_mux);

        if (s_wifi_status_lbl) {
            lv_label_set_text(s_wifi_status_lbl, msg);
            lv_color_t col = is_err ? COL_ACCENT_ROSE :
                             is_conn ? COL_ACCENT_EMERALD : COL_HOLO_CYAN;
            lv_obj_set_style_text_color(s_wifi_status_lbl, col, 0);
        }
    }
}

static void lipsync_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_mouth_outer || !s_mouth_glow) {
        return;
    }

    if (s_avatar_state != HERMES_AVATAR_SPEAKING) {
        lv_obj_set_hidden(s_mouth_outer, true);
        lv_timer_pause(s_lipsync_timer);
        return;
    }

    int lvl = audio_mgr_get_speech_level();
    if (lvl < 6) {
        /* Silence / pause between syllables -> closed resting hologram lips */
        lv_obj_set_hidden(s_mouth_outer, true);
        return;
    }

    /* Map smoothed speech RMS level (6..100) to natural elliptical holographic lip opening */
    int w = 22 + (lvl * 22) / 100;   /* 22..44 px horizontal lip span */
    int h = 4 + (lvl * 13) / 100;    /*  4..17 px vertical mouth aperture */

    lv_obj_set_size(s_mouth_outer, w, h);
    lv_obj_align(s_mouth_outer, LV_ALIGN_CENTER, 0, 23);

    lv_color_t rim_col = (lvl > 60) ? COL_HOLO_ICE : COL_HOLO_CYAN;
    lv_opa_t rim_opa = (lv_opa_t)(165 + (lvl * 90) / 100);
    lv_obj_set_style_border_color(s_mouth_outer, rim_col, 0);
    lv_obj_set_style_border_opa(s_mouth_outer, rim_opa, 0);
    lv_obj_set_style_shadow_opa(s_mouth_outer, (lv_opa_t)(40 + lvl), 0);

    int gw = (w > 12) ? (w - 10) : 10;
    int gh = (lvl > 55) ? 3 : 2;
    lv_obj_set_size(s_mouth_glow, gw, gh);
    lv_obj_set_style_bg_opa(s_mouth_glow, (lv_opa_t)(90 + (lvl * 145) / 100), 0);

    lv_obj_set_hidden(s_mouth_outer, false);
}

static void avatar_anim_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    s_anim_tick++;
    apply_pending_telemetry_in_lvgl();

    hermes_avatar_state_t st = s_avatar_state;
    if (st != s_applied_avatar_state) {
        apply_avatar_theme(st);
    }

    int audio_lvl = audio_mgr_get_level();
    float phase = (float)s_anim_tick * 0.12f;

    if (st == HERMES_AVATAR_IDLE) {
        /* Calm cyan breathing glow around perimeter HUD */
        lv_arc_set_angles(s_hud_arc, 0, 360);
        lv_opa_t arc_opa = (lv_opa_t)(135 + (int)(65.0f * sinf(phase * 0.55f)));
        lv_obj_set_style_arc_opa(s_hud_arc, arc_opa, LV_PART_INDICATOR);

        lv_opa_t halo_opa = (lv_opa_t)(45 + (int)(35.0f * sinf(phase * 0.55f)));
        lv_obj_set_style_border_opa(s_hud_halo, halo_opa, 0);
        lv_obj_set_size(s_hud_halo, 344, 344);
    } else if (st == HERMES_AVATAR_LISTENING) {
        /* Bright pulsing turquoise/white feedback strictly on circular HUD ring, halo & scanlines */
        uint16_t start = (uint16_t)((s_anim_tick * 7) % 360);
        lv_arc_set_angles(s_hud_arc, start, (start + 260) % 360);
        lv_obj_set_style_arc_opa(s_hud_arc, LV_OPA_COVER, LV_PART_INDICATOR);

        int sz = 342 + (audio_lvl / 4) + (int)(5.0f * sinf(phase * 2.2f));
        lv_obj_set_size(s_hud_halo, sz, sz);
        lv_obj_set_style_border_opa(s_hud_halo, LV_OPA_90, 0);

        if (s_scan_sweep) {
            lv_opa_t sw_opa = (lv_opa_t)(90 + (audio_lvl / 2));
            if (sw_opa > 180) sw_opa = 180;
            lv_obj_set_style_bg_opa(s_scan_sweep, sw_opa, 0);
        }
    } else if (st == HERMES_AVATAR_THINKING) {
        /* Smooth rotating HUD comet arc */
        uint16_t start = (uint16_t)((s_anim_tick * 13) % 360);
        lv_arc_set_angles(s_hud_arc, start, (start + 115) % 360);
        lv_obj_set_style_arc_opa(s_hud_arc, LV_OPA_COVER, LV_PART_INDICATOR);

        lv_obj_set_size(s_hud_halo, 348, 348);
        lv_opa_t halo_opa = (lv_opa_t)(55 + (int)(45.0f * sinf(phase * 1.8f)));
        lv_obj_set_style_border_opa(s_hud_halo, halo_opa, 0);
    } else if (st == HERMES_AVATAR_SPEAKING) {
        /* Rhythmic turquoise/ice-white pulse on circular HUD synced to live TTS speaker output */
        int spk_lvl = audio_mgr_get_speech_level();
        lv_arc_set_angles(s_hud_arc, 0, 360);
        lv_obj_set_style_arc_opa(s_hud_arc, LV_OPA_COVER, LV_PART_INDICATOR);

        int base = (spk_lvl > 5) ? spk_lvl : 24;
        int sz = 342 + (base / 3) + (int)(4.0f * sinf(phase * 2.0f));
        lv_obj_set_size(s_hud_halo, sz, sz);
        lv_obj_set_style_border_opa(s_hud_halo, LV_OPA_90, 0);
    }
}

/* ============================================================================
 * Tile 0: 3D Hologram Female Cyberbot Watch Face
 * ========================================================================== */

static void on_avatar_ptt_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_LONG_PRESSED) {
        if (!s_touch_ptt_active) {
            s_touch_ptt_active = true;
            app_request_ptt_start();
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_touch_ptt_active) {
            s_touch_ptt_active = false;
            app_request_ptt_stop();
        }
    }
}

static void build_main_tile(lv_obj_t *parent)
{
    lv_obj_set_style_bg_color(parent, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(parent, false);

    /* 1. Outer glowing cyan perimeter HUD arc (456x456 hugging the 466x466 circular bezel) */
    s_hud_arc = lv_arc_create(parent);
    lv_obj_set_size(s_hud_arc, 456, 456);
    lv_obj_center(s_hud_arc);
    lv_arc_set_bg_angles(s_hud_arc, 0, 360);
    lv_arc_set_angles(s_hud_arc, 0, 360);
    lv_obj_remove_style(s_hud_arc, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(s_hud_arc, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_hud_arc, COL_HOLO_TRACK, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_hud_arc, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_hud_arc, COL_HOLO_CYAN, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_hud_arc, true, LV_PART_INDICATOR);
    lv_obj_set_clickable(s_hud_arc, false);

    /* 2. Inner holographic glow halo framing the 320x320 cyberbot portrait */
    s_hud_halo = lv_obj_create(parent);
    lv_obj_set_size(s_hud_halo, 344, 344);
    lv_obj_align(s_hud_halo, LV_ALIGN_CENTER, 0, 6);
    lv_obj_set_style_radius(s_hud_halo, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_hud_halo, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_hud_halo, 2, 0);
    lv_obj_set_style_border_color(s_hud_halo, COL_HOLO_CYAN, 0);
    lv_obj_set_style_border_opa(s_hud_halo, LV_OPA_50, 0);
    lv_obj_set_clickable(s_hud_halo, false);
    lv_obj_set_scrollable(s_hud_halo, false);

    /* 3. Circular-clipped transparent PTT container holding hologram + synced lip overlay */
    s_holo_container = lv_obj_create(parent);
    lv_obj_remove_style_all(s_holo_container);
    lv_obj_set_size(s_holo_container, 320, 320);
    lv_obj_align(s_holo_container, LV_ALIGN_CENTER, 0, 8);
    lv_obj_set_style_radius(s_holo_container, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(s_holo_container, true, 0);
    lv_obj_set_style_bg_opa(s_holo_container, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(s_holo_container, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(s_holo_container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(s_holo_container, 0, LV_STATE_PRESSED);
    lv_obj_set_style_outline_width(s_holo_container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_outline_width(s_holo_container, 0, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(s_holo_container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(s_holo_container, 0, LV_STATE_PRESSED);
    lv_obj_set_style_pad_all(s_holo_container, 0, 0);
    lv_obj_set_clickable(s_holo_container, true);
    lv_obj_set_scrollable(s_holo_container, false);
    lv_obj_add_event_cb(s_holo_container, on_avatar_ptt_event, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(s_holo_container, on_avatar_ptt_event, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_holo_container, on_avatar_ptt_event, LV_EVENT_PRESS_LOST, NULL);

    /* 3a. 320x320 3D Hologram Female Cyberbot Portrait (Flash XIP, pure black AMOLED bg) */
    s_holo_img = lv_image_create(s_holo_container);
    lv_obj_remove_style_all(s_holo_img);
    lv_image_set_src(s_holo_img, &cyberbot_hologram_img);
    lv_obj_set_size(s_holo_img, 320, 320);
    lv_obj_center(s_holo_img);
    lv_obj_set_style_radius(s_holo_img, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(s_holo_img, true, 0);
    lv_obj_set_style_bg_opa(s_holo_img, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(s_holo_img, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_style_image_recolor_opa(s_holo_img, LV_OPA_0, LV_STATE_DEFAULT);
    lv_obj_set_style_image_recolor_opa(s_holo_img, LV_OPA_0, LV_STATE_PRESSED);
    lv_obj_set_clickable(s_holo_img, false);
    lv_obj_set_scrollable(s_holo_img, false);

    /* 3b. Real-time audio-reactive holographic lip-sync overlay aligned directly over lips (y=183) */
    s_mouth_outer = lv_obj_create(s_holo_container);
    lv_obj_remove_style_all(s_mouth_outer);
    lv_obj_set_size(s_mouth_outer, 28, 6);
    lv_obj_align(s_mouth_outer, LV_ALIGN_CENTER, 0, 23);
    lv_obj_set_style_radius(s_mouth_outer, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mouth_outer, lv_color_hex(0x02121C), 0);
    lv_obj_set_style_bg_opa(s_mouth_outer, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_mouth_outer, 2, 0);
    lv_obj_set_style_border_color(s_mouth_outer, COL_HOLO_CYAN, 0);
    lv_obj_set_style_border_opa(s_mouth_outer, LV_OPA_90, 0);
    lv_obj_set_style_shadow_width(s_mouth_outer, 8, 0);
    lv_obj_set_style_shadow_color(s_mouth_outer, COL_HOLO_CYAN, 0);
    lv_obj_set_style_shadow_opa(s_mouth_outer, LV_OPA_50, 0);
    lv_obj_set_style_pad_all(s_mouth_outer, 0, 0);
    lv_obj_set_clickable(s_mouth_outer, false);
    lv_obj_set_scrollable(s_mouth_outer, false);
    lv_obj_set_hidden(s_mouth_outer, true);

    s_mouth_glow = lv_obj_create(s_mouth_outer);
    lv_obj_remove_style_all(s_mouth_glow);
    lv_obj_set_size(s_mouth_glow, 16, 2);
    lv_obj_center(s_mouth_glow);
    lv_obj_set_style_radius(s_mouth_glow, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mouth_glow, COL_HOLO_ICE, 0);
    lv_obj_set_style_bg_opa(s_mouth_glow, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_mouth_glow, 0, 0);
    lv_obj_set_clickable(s_mouth_glow, false);
    lv_obj_set_scrollable(s_mouth_glow, false);

    /* Smooth vertical floating/breathing lv_anim_t on hologram container (moves face + lips together) */
    lv_anim_t float_anim;
    lv_anim_init(&float_anim);
    lv_anim_set_var(&float_anim, s_holo_container);
    lv_anim_set_exec_cb(&float_anim, holo_float_y_cb);
    lv_anim_set_values(&float_anim, 3, 13);
    lv_anim_set_duration(&float_anim, 2400);
    lv_anim_set_playback_duration(&float_anim, 2400);
    lv_anim_set_repeat_count(&float_anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&float_anim, lv_anim_path_ease_in_out);
    lv_anim_start(&float_anim);

    /* 4. Thin semi-transparent holographic horizontal scanlines overlay */
    lv_obj_t *scan_box = lv_obj_create(parent);
    lv_obj_set_size(scan_box, 316, 316);
    lv_obj_align(scan_box, LV_ALIGN_CENTER, 0, 8);
    lv_obj_set_style_radius(scan_box, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(scan_box, true, 0);
    lv_obj_set_style_bg_opa(scan_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(scan_box, 0, 0);
    lv_obj_set_style_pad_all(scan_box, 0, 0);
    lv_obj_set_clickable(scan_box, false);
    lv_obj_set_scrollable(scan_box, false);

    for (int i = 0; i < NUM_SCANLINES; i++) {
        lv_obj_t *line = lv_obj_create(scan_box);
        lv_obj_set_size(line, 316, 1);
        lv_obj_set_pos(line, 0, 12 + i * 19);
        lv_obj_set_style_bg_color(line, COL_HOLO_CYAN, 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_10, 0);
        lv_obj_set_style_border_width(line, 0, 0);
        lv_obj_set_clickable(line, false);
        lv_obj_set_scrollable(line, false);
        s_scan_lines[i] = line;
    }

    /* Slow-gliding holographic shimmer scan bar */
    s_scan_sweep = lv_obj_create(scan_box);
    lv_obj_set_size(s_scan_sweep, 316, 3);
    lv_obj_set_pos(s_scan_sweep, 0, 0);
    lv_obj_set_style_bg_color(s_scan_sweep, COL_HOLO_ICE, 0);
    lv_obj_set_style_bg_opa(s_scan_sweep, LV_OPA_30, 0);
    lv_obj_set_style_border_width(s_scan_sweep, 0, 0);
    lv_obj_set_clickable(s_scan_sweep, false);
    lv_obj_set_scrollable(s_scan_sweep, false);

    lv_anim_t sweep_anim;
    lv_anim_init(&sweep_anim);
    lv_anim_set_var(&sweep_anim, s_scan_sweep);
    lv_anim_set_exec_cb(&sweep_anim, scan_sweep_y_cb);
    lv_anim_set_values(&sweep_anim, 0, 312);
    lv_anim_set_duration(&sweep_anim, 3400);
    lv_anim_set_repeat_count(&sweep_anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&sweep_anim);

    /* 5. Top curve: Digital Clock + compact Wi-Fi / Tailscale / Battery strip */
    s_clock_label = lv_label_create(parent);
    lv_label_set_text(s_clock_label, "--:--");
    lv_obj_set_style_text_font(s_clock_label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_clock_label, COL_TEXT_PRIMARY, 0);
    lv_obj_align(s_clock_label, LV_ALIGN_TOP_MID, 0, 22);

    lv_obj_t *status_row = lv_obj_create(parent);
    lv_obj_set_size(status_row, LV_SIZE_CONTENT, 24);
    lv_obj_align(status_row, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_style_bg_color(status_row, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(status_row, LV_OPA_60, 0);
    lv_obj_set_style_radius(status_row, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(status_row, 0, 0);
    lv_obj_set_style_pad_hor(status_row, 10, 0);
    lv_obj_set_style_pad_ver(status_row, 2, 0);
    lv_obj_set_flex_flow(status_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(status_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(status_row, 10, 0);
    lv_obj_set_clickable(status_row, false);
    lv_obj_set_scrollable(status_row, false);

    s_mini_wifi_lbl = lv_label_create(status_row);
    lv_label_set_text(s_mini_wifi_lbl, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(s_mini_wifi_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_mini_wifi_lbl, COL_TEXT_MUTED, 0);

    lv_obj_t *ts_grp = lv_obj_create(status_row);
    lv_obj_set_size(ts_grp, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(ts_grp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ts_grp, 0, 0);
    lv_obj_set_style_pad_all(ts_grp, 0, 0);
    lv_obj_set_flex_flow(ts_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ts_grp, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ts_grp, 4, 0);
    lv_obj_set_clickable(ts_grp, false);
    lv_obj_set_scrollable(ts_grp, false);

    s_mini_ts_dot = lv_obj_create(ts_grp);
    lv_obj_set_size(s_mini_ts_dot, 8, 8);
    lv_obj_set_style_radius(s_mini_ts_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mini_ts_dot, COL_ACCENT_AMBER, 0);
    lv_obj_set_style_border_width(s_mini_ts_dot, 0, 0);
    lv_obj_set_clickable(s_mini_ts_dot, false);

    s_mini_ts_lbl = lv_label_create(ts_grp);
    lv_label_set_text(s_mini_ts_lbl, "Wi-Fi...");
    lv_obj_set_style_text_font(s_mini_ts_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_mini_ts_lbl, COL_TEXT_PRIMARY, 0);

    s_mini_bat_lbl = lv_label_create(status_row);
    lv_label_set_text(s_mini_bat_lbl, LV_SYMBOL_BATTERY_FULL " --%");
    lv_obj_set_style_text_font(s_mini_bat_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_mini_bat_lbl, COL_ACCENT_EMERALD, 0);

    /* 6. Bottom curve: Compact State Pill + Hint (cleanly below cyberbot chin) */
    s_state_pill = lv_obj_create(parent);
    lv_obj_set_size(s_state_pill, LV_SIZE_CONTENT, 30);
    lv_obj_align(s_state_pill, LV_ALIGN_BOTTOM_MID, 0, -56);
    lv_obj_set_style_radius(s_state_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_state_pill, lv_color_hex(0x06101B), 0);
    lv_obj_set_style_bg_opa(s_state_pill, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_state_pill, 1, 0);
    lv_obj_set_style_border_color(s_state_pill, COL_HOLO_CYAN, 0);
    lv_obj_set_style_pad_hor(s_state_pill, 16, 0);
    lv_obj_set_style_pad_ver(s_state_pill, 4, 0);
    lv_obj_set_clickable(s_state_pill, false);
    lv_obj_set_scrollable(s_state_pill, false);

    s_state_label = lv_label_create(s_state_pill);
    lv_label_set_text(s_state_label, "HERMES");
    lv_obj_set_style_text_font(s_state_label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_state_label, COL_HOLO_CYAN, 0);
    lv_obj_center(s_state_label);

    s_hint_label = lv_label_create(parent);
    lv_label_set_text(s_hint_label, "Hold face or BOOT");
    lv_obj_set_style_text_font(s_hint_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_hint_label, COL_TEXT_MUTED, 0);
    lv_obj_align(s_hint_label, LV_ALIGN_BOTTOM_MID, 0, -34);
}

/* ============================================================================
 * Tile 1: On-Device Wi-Fi Scanner & Manual Connect (Round-Screen Keyboard UX)
 * ========================================================================== */

static void wifi_open_entry_view(const char *prefill_ssid, bool manual_mode)
{
    if (!s_wifi_browse_view || !s_wifi_entry_view) return;

    lv_textarea_set_text(s_wifi_ssid_ta, prefill_ssid ? prefill_ssid : "");
    lv_textarea_set_text(s_wifi_pass_ta, "");
    s_wifi_pass_hidden = true;
    lv_textarea_set_password_mode(s_wifi_pass_ta, true);
    if (s_wifi_eye_lbl) {
        lv_label_set_text(s_wifi_eye_lbl, LV_SYMBOL_EYE_CLOSE);
    }

    if (manual_mode || !prefill_ssid || prefill_ssid[0] == '\0') {
        lv_label_set_text(s_wifi_entry_title, "Manual Wi-Fi");
        lv_keyboard_set_textarea(s_wifi_kb, s_wifi_ssid_ta);
        lv_obj_add_state(s_wifi_ssid_ta, LV_STATE_FOCUSED);
        lv_obj_remove_state(s_wifi_pass_ta, LV_STATE_FOCUSED);
    } else {
        lv_label_set_text(s_wifi_entry_title, "Enter Password");
        lv_keyboard_set_textarea(s_wifi_kb, s_wifi_pass_ta);
        lv_obj_remove_state(s_wifi_ssid_ta, LV_STATE_FOCUSED);
        lv_obj_add_state(s_wifi_pass_ta, LV_STATE_FOCUSED);
    }

    lv_obj_set_hidden(s_wifi_browse_view, true);
    lv_obj_set_hidden(s_wifi_entry_view, false);
    /* Lock horizontal tile swiping while keyboard is active so keys never trigger swipes */
    if (s_tileview) {
        lv_obj_set_scrollable(s_tileview, false);
    }
}

static void wifi_close_entry_view(void)
{
    if (!s_wifi_browse_view || !s_wifi_entry_view) return;
    lv_obj_set_hidden(s_wifi_entry_view, true);
    lv_obj_set_hidden(s_wifi_browse_view, false);
    if (s_tileview) {
        lv_obj_set_scrollable(s_tileview, true);
    }
}

static void on_wifi_scan_clicked(lv_event_t *e)
{
    (void)e;
    if (s_wifi_scan_btn) {
        lv_obj_add_state(s_wifi_scan_btn, LV_STATE_DISABLED);
    }
    if (s_wifi_status_lbl) {
        lv_label_set_text(s_wifi_status_lbl, "Scanning nearby Wi-Fi...");
        lv_obj_set_style_text_color(s_wifi_status_lbl, COL_HOLO_CYAN, 0);
    }
    /* Non-blocking dispatch to background app_worker */
    app_request_wifi_scan();
}

static void on_wifi_manual_clicked(lv_event_t *e)
{
    (void)e;
    wifi_open_entry_view("", true);
}

static void on_wifi_ta_focused(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);
    if (s_wifi_kb && ta) {
        lv_keyboard_set_textarea(s_wifi_kb, ta);
    }
}

static void on_wifi_eye_clicked(lv_event_t *e)
{
    (void)e;
    s_wifi_pass_hidden = !s_wifi_pass_hidden;
    lv_textarea_set_password_mode(s_wifi_pass_ta, s_wifi_pass_hidden);
    if (s_wifi_eye_lbl) {
        lv_label_set_text(s_wifi_eye_lbl, s_wifi_pass_hidden ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_EYE_OPEN);
    }
}

static void wifi_submit_credentials(void)
{
    const char *ssid = lv_textarea_get_text(s_wifi_ssid_ta);
    const char *pass = lv_textarea_get_text(s_wifi_pass_ta);

    if (!ssid || ssid[0] == '\0') {
        if (s_wifi_entry_title) {
            lv_label_set_text(s_wifi_entry_title, "Enter SSID first");
        }
        lv_keyboard_set_textarea(s_wifi_kb, s_wifi_ssid_ta);
        return;
    }

    char ssid_copy[HERMES_WIFI_SSID_MAX];
    char pass_copy[HERMES_WIFI_PASS_MAX];
    snprintf(ssid_copy, sizeof(ssid_copy), "%s", ssid);
    snprintf(pass_copy, sizeof(pass_copy), "%s", pass ? pass : "");

    wifi_close_entry_view();
    if (s_wifi_status_lbl) {
        lv_label_set_text_fmt(s_wifi_status_lbl, "Connecting to %s...", ssid_copy);
        lv_obj_set_style_text_color(s_wifi_status_lbl, COL_ACCENT_AMBER, 0);
    }
    /* Non-blocking dispatch to background app_worker (saves to NVS + reconnects + rebinds TailTiny) */
    app_request_wifi_connect(ssid_copy, pass_copy);
}

static void on_wifi_connect_clicked(lv_event_t *e)
{
    (void)e;
    wifi_submit_credentials();
}

static void on_wifi_cancel_clicked(lv_event_t *e)
{
    (void)e;
    wifi_close_entry_view();
}

static void on_wifi_kb_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        /* If user hit checkmark on SSID field, advance focus to Password; on Password, submit */
        if (lv_keyboard_get_textarea(s_wifi_kb) == s_wifi_ssid_ta) {
            lv_keyboard_set_textarea(s_wifi_kb, s_wifi_pass_ta);
            lv_obj_remove_state(s_wifi_ssid_ta, LV_STATE_FOCUSED);
            lv_obj_add_state(s_wifi_pass_ta, LV_STATE_FOCUSED);
        } else {
            wifi_submit_credentials();
        }
    } else if (code == LV_EVENT_CANCEL) {
        wifi_close_entry_view();
    }
}

static void build_wifi_tile(lv_obj_t *parent)
{
    lv_obj_set_style_bg_color(parent, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(parent, false);

    /* ---------- Sub-View A: Wi-Fi Scanner & Network List ---------- */
    s_wifi_browse_view = lv_obj_create(parent);
    lv_obj_set_size(s_wifi_browse_view, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(s_wifi_browse_view);
    lv_obj_set_style_bg_opa(s_wifi_browse_view, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_wifi_browse_view, 0, 0);
    lv_obj_set_style_pad_all(s_wifi_browse_view, 0, 0);
    lv_obj_set_scrollable(s_wifi_browse_view, false);

    lv_obj_t *title = lv_label_create(s_wifi_browse_view);
    lv_label_set_text(title, LV_SYMBOL_WIFI "  Wi-Fi");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, COL_TEXT_PRIMARY, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 26);

    s_wifi_status_lbl = lv_label_create(s_wifi_browse_view);
    lv_label_set_text(s_wifi_status_lbl, "Tap Scan to find networks");
    lv_label_set_long_mode(s_wifi_status_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_wifi_status_lbl, 290);
    lv_obj_set_style_text_align(s_wifi_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_wifi_status_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_wifi_status_lbl, COL_HOLO_CYAN, 0);
    lv_obj_align(s_wifi_status_lbl, LV_ALIGN_TOP_MID, 0, 56);

    /* Scan + Manual buttons row */
    lv_obj_t *btn_row = lv_obj_create(s_wifi_browse_view);
    lv_obj_set_size(btn_row, 286, 42);
    lv_obj_align(btn_row, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_set_style_bg_opa(btn_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn_row, 0, 0);
    lv_obj_set_style_pad_all(btn_row, 0, 0);
    lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(btn_row, false);

    s_wifi_scan_btn = lv_button_create(btn_row);
    lv_obj_set_size(s_wifi_scan_btn, 134, 38);
    lv_obj_set_style_radius(s_wifi_scan_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_wifi_scan_btn, lv_color_hex(0x0B2B3B), 0);
    lv_obj_set_style_border_width(s_wifi_scan_btn, 1, 0);
    lv_obj_set_style_border_color(s_wifi_scan_btn, COL_HOLO_CYAN, 0);
    lv_obj_set_style_shadow_width(s_wifi_scan_btn, 0, 0);
    lv_obj_add_event_cb(s_wifi_scan_btn, on_wifi_scan_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *scan_lbl = lv_label_create(s_wifi_scan_btn);
    lv_label_set_text(scan_lbl, LV_SYMBOL_REFRESH " Scan");
    lv_obj_set_style_text_font(scan_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(scan_lbl, COL_HOLO_CYAN, 0);
    lv_obj_center(scan_lbl);

    lv_obj_t *manual_btn = lv_button_create(btn_row);
    lv_obj_set_size(manual_btn, 134, 38);
    lv_obj_set_style_radius(manual_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(manual_btn, lv_color_hex(0x181E3A), 0);
    lv_obj_set_style_border_width(manual_btn, 1, 0);
    lv_obj_set_style_border_color(manual_btn, COL_ACCENT_INDIGO, 0);
    lv_obj_set_style_shadow_width(manual_btn, 0, 0);
    lv_obj_add_event_cb(manual_btn, on_wifi_manual_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *man_lbl = lv_label_create(manual_btn);
    lv_label_set_text(man_lbl, LV_SYMBOL_EDIT " Manual");
    lv_obj_set_style_text_font(man_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(man_lbl, COL_ACCENT_INDIGO, 0);
    lv_obj_center(man_lbl);

    /* Scrollable AP list safely inscribed inside circular screen */
    s_wifi_list = lv_obj_create(s_wifi_browse_view);
    lv_obj_set_size(s_wifi_list, 326, 268);
    lv_obj_align(s_wifi_list, LV_ALIGN_TOP_MID, 0, 130);
    lv_obj_set_style_bg_opa(s_wifi_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_wifi_list, 0, 0);
    lv_obj_set_style_pad_hor(s_wifi_list, 8, 0);
    lv_obj_set_style_pad_ver(s_wifi_list, 4, 0);
    lv_obj_set_flex_flow(s_wifi_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_wifi_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_wifi_list, 8, 0);
    lv_obj_set_scroll_dir(s_wifi_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_wifi_list, LV_SCROLLBAR_MODE_AUTO);

    lv_obj_t *init_hint = lv_label_create(s_wifi_list);
    lv_label_set_text(init_hint, "Tap Scan to discover nearby\n2.4 GHz networks, or Manual\nto type SSID & password.");
    lv_obj_set_width(init_hint, 280);
    lv_obj_set_style_text_align(init_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(init_hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(init_hint, COL_TEXT_MUTED, 0);
    lv_obj_set_style_pad_top(init_hint, 54, 0);

    /* ---------- Sub-View B: Round-Screen Safe Keyboard Credential Entry ---------- */
    s_wifi_entry_view = lv_obj_create(parent);
    lv_obj_set_size(s_wifi_entry_view, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_center(s_wifi_entry_view);
    lv_obj_set_style_bg_color(s_wifi_entry_view, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(s_wifi_entry_view, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_wifi_entry_view, 0, 0);
    lv_obj_set_style_pad_all(s_wifi_entry_view, 0, 0);
    lv_obj_set_scrollable(s_wifi_entry_view, false);
    lv_obj_set_hidden(s_wifi_entry_view, true);

    s_wifi_entry_title = lv_label_create(s_wifi_entry_view);
    lv_label_set_text(s_wifi_entry_title, "Connect Wi-Fi");
    lv_obj_set_style_text_font(s_wifi_entry_title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_wifi_entry_title, COL_HOLO_CYAN, 0);
    lv_obj_align(s_wifi_entry_title, LV_ALIGN_TOP_MID, 0, 30);

    /* SSID text area at y=58 (chord width at y=58 is 310 px -> 276 px fits cleanly) */
    s_wifi_ssid_ta = lv_textarea_create(s_wifi_entry_view);
    lv_obj_set_size(s_wifi_ssid_ta, 276, 38);
    lv_obj_align(s_wifi_ssid_ta, LV_ALIGN_TOP_MID, 0, 58);
    lv_textarea_set_one_line(s_wifi_ssid_ta, true);
    lv_textarea_set_max_length(s_wifi_ssid_ta, HERMES_WIFI_SSID_MAX - 1);
    lv_textarea_set_placeholder_text(s_wifi_ssid_ta, "Wi-Fi SSID");
    lv_obj_set_style_bg_color(s_wifi_ssid_ta, COL_CARD_BG, 0);
    lv_obj_set_style_text_color(s_wifi_ssid_ta, COL_TEXT_PRIMARY, 0);
    lv_obj_set_style_text_font(s_wifi_ssid_ta, &lv_font_montserrat_14, 0);
    lv_obj_set_style_border_color(s_wifi_ssid_ta, COL_CARD_BORDER, 0);
    lv_obj_set_style_border_color(s_wifi_ssid_ta, COL_HOLO_CYAN, LV_STATE_FOCUSED);
    lv_obj_set_style_radius(s_wifi_ssid_ta, 10, 0);
    lv_obj_add_event_cb(s_wifi_ssid_ta, on_wifi_ta_focused, LV_EVENT_FOCUSED, NULL);

    /* Password row at y=102 (chord width ~388 px -> 312 px fits with generous circular margin) */
    lv_obj_t *pass_row = lv_obj_create(s_wifi_entry_view);
    lv_obj_set_size(pass_row, 312, 40);
    lv_obj_align(pass_row, LV_ALIGN_TOP_MID, 0, 102);
    lv_obj_set_style_bg_opa(pass_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pass_row, 0, 0);
    lv_obj_set_style_pad_all(pass_row, 0, 0);
    lv_obj_set_flex_flow(pass_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pass_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(pass_row, false);

    s_wifi_pass_ta = lv_textarea_create(pass_row);
    lv_obj_set_size(s_wifi_pass_ta, 260, 38);
    lv_textarea_set_one_line(s_wifi_pass_ta, true);
    lv_textarea_set_password_mode(s_wifi_pass_ta, true);
    lv_textarea_set_max_length(s_wifi_pass_ta, HERMES_WIFI_PASS_MAX - 1);
    lv_textarea_set_placeholder_text(s_wifi_pass_ta, "Password (empty if open)");
    lv_obj_set_style_bg_color(s_wifi_pass_ta, COL_CARD_BG, 0);
    lv_obj_set_style_text_color(s_wifi_pass_ta, COL_TEXT_PRIMARY, 0);
    lv_obj_set_style_text_font(s_wifi_pass_ta, &lv_font_montserrat_14, 0);
    lv_obj_set_style_border_color(s_wifi_pass_ta, COL_CARD_BORDER, 0);
    lv_obj_set_style_border_color(s_wifi_pass_ta, COL_HOLO_CYAN, LV_STATE_FOCUSED);
    lv_obj_set_style_radius(s_wifi_pass_ta, 10, 0);
    lv_obj_add_event_cb(s_wifi_pass_ta, on_wifi_ta_focused, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *eye_btn = lv_button_create(pass_row);
    lv_obj_set_size(eye_btn, 44, 38);
    lv_obj_set_style_radius(eye_btn, 10, 0);
    lv_obj_set_style_bg_color(eye_btn, COL_CARD_BG_ALT, 0);
    lv_obj_set_style_border_width(eye_btn, 1, 0);
    lv_obj_set_style_border_color(eye_btn, COL_CARD_BORDER, 0);
    lv_obj_set_style_shadow_width(eye_btn, 0, 0);
    lv_obj_add_event_cb(eye_btn, on_wifi_eye_clicked, LV_EVENT_CLICKED, NULL);

    s_wifi_eye_lbl = lv_label_create(eye_btn);
    lv_label_set_text(s_wifi_eye_lbl, LV_SYMBOL_EYE_CLOSE);
    lv_obj_set_style_text_font(s_wifi_eye_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_wifi_eye_lbl, COL_HOLO_CYAN, 0);
    lv_obj_center(s_wifi_eye_lbl);

    /* Circular-safe LVGL Keyboard: 368x184 centered at y=150..334 (chord at y=334 is 420 px ->
     * >= 26 px margin inside the 466x466 curved bezel at all four corners!) */
    s_wifi_kb = lv_keyboard_create(s_wifi_entry_view);
    lv_obj_set_size(s_wifi_kb, 368, 184);
    lv_obj_align(s_wifi_kb, LV_ALIGN_TOP_MID, 0, 150);
    lv_obj_set_style_bg_color(s_wifi_kb, lv_color_hex(0x0A0F18), 0);
    lv_obj_set_style_radius(s_wifi_kb, 14, 0);
    lv_obj_set_style_pad_all(s_wifi_kb, 4, 0);
    lv_obj_set_style_pad_row(s_wifi_kb, 4, 0);
    lv_obj_set_style_pad_column(s_wifi_kb, 4, 0);
    lv_obj_set_style_bg_color(s_wifi_kb, COL_CARD_BG_ALT, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_wifi_kb, COL_TEXT_PRIMARY, LV_PART_ITEMS);
    lv_obj_set_style_text_font(s_wifi_kb, &lv_font_montserrat_14, LV_PART_ITEMS);
    lv_obj_set_style_radius(s_wifi_kb, 8, LV_PART_ITEMS);
    lv_keyboard_set_textarea(s_wifi_kb, s_wifi_pass_ta);
    lv_obj_add_event_cb(s_wifi_kb, on_wifi_kb_event, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_wifi_kb, on_wifi_kb_event, LV_EVENT_CANCEL, NULL);

    /* Bottom action row at y=346..388 (chord at y=388 is 347 px -> 264 px fits comfortably!) */
    lv_obj_t *act_row = lv_obj_create(s_wifi_entry_view);
    lv_obj_set_size(act_row, 264, 42);
    lv_obj_align(act_row, LV_ALIGN_TOP_MID, 0, 346);
    lv_obj_set_style_bg_opa(act_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(act_row, 0, 0);
    lv_obj_set_style_pad_all(act_row, 0, 0);
    lv_obj_set_flex_flow(act_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(act_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(act_row, false);

    lv_obj_t *cancel_btn = lv_button_create(act_row);
    lv_obj_set_size(cancel_btn, 118, 38);
    lv_obj_set_style_radius(cancel_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(cancel_btn, COL_CARD_BG, 0);
    lv_obj_set_style_border_width(cancel_btn, 1, 0);
    lv_obj_set_style_border_color(cancel_btn, COL_TEXT_MUTED, 0);
    lv_obj_set_style_shadow_width(cancel_btn, 0, 0);
    lv_obj_add_event_cb(cancel_btn, on_wifi_cancel_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *cancel_lbl = lv_label_create(cancel_btn);
    lv_label_set_text(cancel_lbl, LV_SYMBOL_CLOSE " Cancel");
    lv_obj_set_style_text_font(cancel_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(cancel_lbl, COL_TEXT_PRIMARY, 0);
    lv_obj_center(cancel_lbl);

    lv_obj_t *conn_btn = lv_button_create(act_row);
    lv_obj_set_size(conn_btn, 134, 38);
    lv_obj_set_style_radius(conn_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(conn_btn, lv_color_hex(0x0D3B32), 0);
    lv_obj_set_style_border_width(conn_btn, 1, 0);
    lv_obj_set_style_border_color(conn_btn, COL_ACCENT_EMERALD, 0);
    lv_obj_set_style_shadow_width(conn_btn, 0, 0);
    lv_obj_add_event_cb(conn_btn, on_wifi_connect_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *conn_lbl = lv_label_create(conn_btn);
    lv_label_set_text(conn_lbl, LV_SYMBOL_OK " Connect");
    lv_obj_set_style_text_font(conn_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(conn_lbl, COL_ACCENT_EMERALD, 0);
    lv_obj_center(conn_lbl);
}

/* ============================================================================
 * Tile 2: Quick Ask Screen (4 Configurable Preset Prompt Buttons)
 * ========================================================================== */

static void on_preset_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= 4) return;
    ESP_LOGI(TAG, "Preset #%d tapped: %s", idx + 1, s_presets[idx].label);
    if (s_tileview) {
        lv_tileview_set_tile_by_index(s_tileview, 0, 0, LV_ANIM_ON);
    }
    app_request_send_prompt(s_presets[idx].prompt);
}

static void build_ask_tile(lv_obj_t *parent)
{
    lv_obj_set_style_bg_color(parent, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(parent, false);

    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, "Quick Ask");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_22, 0);
    lv_obj_set_style_text_color(title, COL_TEXT_PRIMARY, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 32);

    lv_obj_t *grid = lv_obj_create(parent);
    lv_obj_set_size(grid, 316, 286);
    lv_obj_align(grid, LV_ALIGN_CENTER, 0, 10);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(grid, 0, 0);
    lv_obj_set_style_pad_all(grid, 4, 0);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(grid, 14, 0);
    lv_obj_set_style_pad_column(grid, 14, 0);
    lv_obj_set_scrollable(grid, false);

    const lv_color_t accents[4] = {
        COL_HOLO_CYAN, COL_ACCENT_EMERALD, COL_ACCENT_INDIGO, COL_ACCENT_AMBER
    };

    for (int i = 0; i < 4; i++) {
        lv_obj_t *btn = lv_button_create(grid);
        lv_obj_set_size(btn, 142, 126);
        lv_obj_set_style_radius(btn, 22, 0);
        lv_obj_set_style_bg_color(btn, COL_CARD_BG, 0);
        lv_obj_set_style_bg_color(btn, COL_CARD_BG_ALT, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(btn, 2, 0);
        lv_obj_set_style_border_color(btn, accents[i], 0);
        lv_obj_set_style_border_opa(btn, LV_OPA_70, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_pad_all(btn, 10, 0);
        lv_obj_add_event_cb(btn, on_preset_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *lbl = lv_label_create(btn);
        lv_label_set_text(lbl, s_presets[i].label);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(lbl, 118);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(lbl, COL_TEXT_PRIMARY, 0);
        lv_obj_center(lbl);
    }
}

/* ============================================================================
 * Tile 3: Chats Screen (Scrollable Recent History)
 * ========================================================================== */

static void build_chats_tile(lv_obj_t *parent)
{
    lv_obj_set_style_bg_color(parent, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(parent, false);

    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, "Chats");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_22, 0);
    lv_obj_set_style_text_color(title, COL_TEXT_PRIMARY, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 30);

    s_chat_list = lv_obj_create(parent);
    lv_obj_set_size(s_chat_list, 336, 326);
    lv_obj_align(s_chat_list, LV_ALIGN_CENTER, 0, 12);
    lv_obj_set_style_bg_opa(s_chat_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_chat_list, 0, 0);
    lv_obj_set_style_pad_hor(s_chat_list, 8, 0);
    lv_obj_set_style_pad_ver(s_chat_list, 6, 0);
    lv_obj_set_flex_flow(s_chat_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_chat_list, 10, 0);
    lv_obj_set_scroll_dir(s_chat_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_chat_list, LV_SCROLLBAR_MODE_AUTO);

    s_chat_empty_lbl = lv_label_create(s_chat_list);
    lv_label_set_text(s_chat_empty_lbl, "No messages yet.\nHold hologram or use Quick Ask.");
    lv_obj_set_width(s_chat_empty_lbl, 300);
    lv_obj_set_style_text_align(s_chat_empty_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_chat_empty_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_chat_empty_lbl, COL_TEXT_MUTED, 0);
    lv_obj_set_style_pad_top(s_chat_empty_lbl, 90, 0);
}

/* ============================================================================
 * Tile 4: Settings Screen (Tailscale, IP, Brightness, Volume, Battery)
 * ========================================================================== */

static void on_ts_switch_changed(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool checked = lv_obj_has_state(sw, LV_STATE_CHECKED);
    app_request_tailscale_enable(checked);
}

static void on_brightness_changed(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    int val = (int)lv_slider_get_value(sl);
    if (s_bright_val_label) {
        lv_label_set_text_fmt(s_bright_val_label, "%d%%", val);
    }
    app_request_set_brightness(val);
}

static void on_volume_changed(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    int val = (int)lv_slider_get_value(sl);
    if (s_vol_val_label) {
        lv_label_set_text_fmt(s_vol_val_label, "%d%%", val);
    }
    app_request_set_volume(val);
}

static lv_obj_t *create_settings_card(lv_obj_t *parent)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_width(card, 304);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_bg_color(card, COL_CARD_BG, 0);
    lv_obj_set_style_border_color(card, COL_CARD_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_pad_hor(card, 14, 0);
    lv_obj_set_style_pad_ver(card, 10, 0);
    lv_obj_set_scrollable(card, false);
    return card;
}

static void build_settings_tile(lv_obj_t *parent, const hermes_settings_t *init_cfg)
{
    lv_obj_set_style_bg_color(parent, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(parent, false);

    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, LV_SYMBOL_SETTINGS "  Settings");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, COL_TEXT_PRIMARY, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 26);

    lv_obj_t *list = lv_obj_create(parent);
    lv_obj_set_size(list, 330, 336);
    lv_obj_align(list, LV_ALIGN_CENTER, 0, 14);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_hor(list, 10, 0);
    lv_obj_set_style_pad_ver(list, 4, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 10, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);

    /* 1. Tailscale On/Off Switch + Live IP Status */
    lv_obj_t *ts_card = create_settings_card(list);
    lv_obj_set_flex_flow(ts_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(ts_card, 6, 0);

    lv_obj_t *ts_row = lv_obj_create(ts_card);
    lv_obj_set_size(ts_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(ts_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ts_row, 0, 0);
    lv_obj_set_style_pad_all(ts_row, 0, 0);
    lv_obj_set_flex_flow(ts_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ts_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *ts_lbl = lv_label_create(ts_row);
    lv_label_set_text(ts_lbl, "Tailscale VPN");
    lv_obj_set_style_text_font(ts_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(ts_lbl, COL_TEXT_PRIMARY, 0);

    s_ts_switch = lv_switch_create(ts_row);
    lv_obj_set_style_bg_color(s_ts_switch, COL_ACCENT_EMERALD, LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (init_cfg && init_cfg->tailscale_enabled) {
        lv_obj_add_state(s_ts_switch, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(s_ts_switch, on_ts_switch_changed, LV_EVENT_VALUE_CHANGED, NULL);

    s_vpn_ip_label = lv_label_create(ts_card);
    lv_label_set_text(s_vpn_ip_label, "VPN IP: Wait Wi-Fi");
    lv_obj_set_style_text_font(s_vpn_ip_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_vpn_ip_label, COL_ACCENT_CYAN, 0);

    s_bridge_status_label = lv_label_create(ts_card);
    lv_label_set_text_fmt(s_bridge_status_label, "Bridge: %s:%d (Wait)",
                          CONFIG_HERMES_TAILSCALE_IP, CONFIG_HERMES_BRIDGE_PORT);
    lv_obj_set_style_text_font(s_bridge_status_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_bridge_status_label, COL_TEXT_MUTED, 0);

    s_wifi_ip_label = lv_label_create(ts_card);
    lv_label_set_text(s_wifi_ip_label, "Wi-Fi: Connecting...");
    lv_obj_set_style_text_font(s_wifi_ip_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_wifi_ip_label, COL_TEXT_MUTED, 0);

    /* 2. Display Brightness Slider */
    lv_obj_t *br_card = create_settings_card(list);
    lv_obj_set_flex_flow(br_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(br_card, 8, 0);

    lv_obj_t *br_row = lv_obj_create(br_card);
    lv_obj_set_size(br_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(br_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(br_row, 0, 0);
    lv_obj_set_style_pad_all(br_row, 0, 0);
    lv_obj_set_flex_flow(br_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(br_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *br_lbl = lv_label_create(br_row);
    lv_label_set_text(br_lbl, "Brightness");
    lv_obj_set_style_text_font(br_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(br_lbl, COL_TEXT_PRIMARY, 0);

    int init_br = init_cfg ? init_cfg->brightness : 80;
    s_bright_val_label = lv_label_create(br_row);
    lv_label_set_text_fmt(s_bright_val_label, "%d%%", init_br);
    lv_obj_set_style_text_font(s_bright_val_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_bright_val_label, COL_ACCENT_AMBER, 0);

    s_bright_slider = lv_slider_create(br_card);
    lv_obj_set_width(s_bright_slider, LV_PCT(100));
    lv_slider_set_range(s_bright_slider, 10, 100);
    lv_slider_set_value(s_bright_slider, init_br, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bright_slider, COL_ACCENT_AMBER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_bright_slider, COL_TEXT_PRIMARY, LV_PART_KNOB);
    lv_obj_add_event_cb(s_bright_slider, on_brightness_changed, LV_EVENT_VALUE_CHANGED, NULL);

    /* 3. Speaker Volume Slider */
    lv_obj_t *vol_card = create_settings_card(list);
    lv_obj_set_flex_flow(vol_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(vol_card, 8, 0);

    lv_obj_t *vol_row = lv_obj_create(vol_card);
    lv_obj_set_size(vol_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(vol_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(vol_row, 0, 0);
    lv_obj_set_style_pad_all(vol_row, 0, 0);
    lv_obj_set_flex_flow(vol_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(vol_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *vol_lbl = lv_label_create(vol_row);
    lv_label_set_text(vol_lbl, "Speaker Volume");
    lv_obj_set_style_text_font(vol_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(vol_lbl, COL_TEXT_PRIMARY, 0);

    int init_vol = init_cfg ? init_cfg->volume : 75;
    s_vol_val_label = lv_label_create(vol_row);
    lv_label_set_text_fmt(s_vol_val_label, "%d%%", init_vol);
    lv_obj_set_style_text_font(s_vol_val_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_vol_val_label, COL_ACCENT_CYAN, 0);

    s_vol_slider = lv_slider_create(vol_card);
    lv_obj_set_width(s_vol_slider, LV_PCT(100));
    lv_slider_set_range(s_vol_slider, 0, 100);
    lv_slider_set_value(s_vol_slider, init_vol, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_vol_slider, COL_ACCENT_CYAN, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_vol_slider, COL_TEXT_PRIMARY, LV_PART_KNOB);
    lv_obj_add_event_cb(s_vol_slider, on_volume_changed, LV_EVENT_VALUE_CHANGED, NULL);

    /* 4. AXP2101 Battery Percentage Card */
    lv_obj_t *bat_card = create_settings_card(list);
    lv_obj_set_flex_flow(bat_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(bat_card, 6, 0);

    s_bat_label = lv_label_create(bat_card);
    lv_label_set_text(s_bat_label, "Battery (AXP2101): --%");
    lv_obj_set_style_text_font(s_bat_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_bat_label, COL_ACCENT_EMERALD, 0);

    s_bat_bar = lv_bar_create(bat_card);
    lv_obj_set_size(s_bat_bar, LV_PCT(100), 10);
    lv_bar_set_range(s_bat_bar, 0, 100);
    lv_bar_set_value(s_bat_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bat_bar, COL_CARD_BORDER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bat_bar, COL_ACCENT_EMERALD, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bat_bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bat_bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
}

/* ============================================================================
 * Public API
 * ========================================================================== */

static void co5300_rounder_event_cb(lv_event_t *e)
{
    lv_area_t *area = (lv_area_t *)lv_event_get_param(e);
    area->x1 = (area->x1 >> 1) << 1;
    area->y1 = (area->y1 >> 1) << 1;
    area->x2 = ((area->x2 >> 1) << 1) + 1;
    area->y2 = ((area->y2 >> 1) << 1) + 1;
}

esp_err_t ui_manager_init(const hermes_settings_t *initial_settings)
{
    bsp_display_cfg_t disp_cfg = {
        .lv_adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG(),
        .rotation = ESP_LV_ADAPTER_ROTATE_0,
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
        .touch_flags = {
            .swap_xy  = 0,
            .mirror_x = 1,
            .mirror_y = 1,
        },
    };
    disp_cfg.lv_adapter_cfg.task_stack_size = 10 * 1024;
    disp_cfg.lv_adapter_cfg.task_core_id    = 0;
    disp_cfg.lv_adapter_cfg.stack_in_psram  = true;

    esp_err_t err = esp_lv_adapter_init(&disp_cfg.lv_adapter_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lv_adapter_init() failed: %s", esp_err_to_name(err));
        return err;
    }

    const bsp_display_config_t panel_cfg = {
        .max_transfer_sz = 4096,
    };
    esp_lcd_panel_handle_t panel_handle = NULL;
    esp_lcd_panel_io_handle_t io_handle = NULL;
    err = bsp_display_new(&panel_cfg, &panel_handle, &io_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bsp_display_new() failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_lv_adapter_display_config_t lv_disp_cfg = {
        .panel = panel_handle,
        .panel_io = io_handle,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = disp_cfg.rotation,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
            .buffer_height = 48,
            .use_psram = true,
            .enable_ppa_accel = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = disp_cfg.tear_avoid_mode,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&lv_disp_cfg);
    if (!disp) {
        ESP_LOGE(TAG, "esp_lv_adapter_register_display() failed");
        return ESP_FAIL;
    }
    lv_display_add_event_cb(disp, co5300_rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);

    esp_lcd_touch_handle_t tp = NULL;
    err = bsp_touch_new(&disp_cfg, &tp);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bsp_touch_new() failed: %s", esp_err_to_name(err));
        return err;
    }
    const esp_lv_adapter_touch_config_t touch_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, tp);
    lv_indev_t *indev = esp_lv_adapter_register_touch(&touch_cfg);

    bsp_display_brightness_init();
    int init_br = initial_settings ? initial_settings->brightness : 80;
    bsp_display_brightness_set(init_br);

    err = esp_lv_adapter_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lv_adapter_start() failed: %s", esp_err_to_name(err));
        return err;
    }

    if (indev) {
        lv_indev_set_long_press_time(indev, 200);
    }

    if (bsp_display_lock(2000) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to lock LVGL display during UI init");
        return ESP_ERR_TIMEOUT;
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    /* 5-tile horizontal swipe circular UI:
     *   0: Hologram Cyberbot Watch Face
     *   1: On-Device Wi-Fi Scanner & Manual Connect
     *   2: Quick Ask
     *   3: Chats
     *   4: Settings */
    s_tileview = lv_tileview_create(scr);
    lv_obj_set_size(s_tileview, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(s_tileview, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(s_tileview, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(s_tileview, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_tileview, on_tileview_changed, LV_EVENT_VALUE_CHANGED, NULL);

    s_tiles[0] = lv_tileview_add_tile(s_tileview, 0, 0, LV_DIR_RIGHT);
    s_tiles[1] = lv_tileview_add_tile(s_tileview, 1, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    s_tiles[2] = lv_tileview_add_tile(s_tileview, 2, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    s_tiles[3] = lv_tileview_add_tile(s_tileview, 3, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    s_tiles[4] = lv_tileview_add_tile(s_tileview, 4, 0, LV_DIR_LEFT);

    build_main_tile(s_tiles[0]);
    build_wifi_tile(s_tiles[1]);
    build_ask_tile(s_tiles[2]);
    build_chats_tile(s_tiles[3]);
    build_settings_tile(s_tiles[4], initial_settings);

    /* Persistent bottom page dots hugging the bottom arc */
    lv_obj_t *dot_row = lv_obj_create(scr);
    lv_obj_set_size(dot_row, LV_SIZE_CONTENT, 12);
    lv_obj_align(dot_row, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_set_style_bg_opa(dot_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(dot_row, 0, 0);
    lv_obj_set_style_pad_all(dot_row, 0, 0);
    lv_obj_set_flex_flow(dot_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dot_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(dot_row, 7, 0);
    lv_obj_set_clickable(dot_row, false);
    lv_obj_set_scrollable(dot_row, false);

    for (int i = 0; i < NUM_TILES; i++) {
        s_page_dots[i] = lv_obj_create(dot_row);
        lv_obj_set_style_radius(s_page_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(s_page_dots[i], 0, 0);
    }
    update_page_dots(0);

    s_lipsync_timer = lv_timer_create(lipsync_timer_cb, 50, NULL);
    lv_timer_pause(s_lipsync_timer);

    apply_avatar_theme(HERMES_AVATAR_IDLE);
    lv_timer_create(avatar_anim_timer_cb, 50, NULL);

    bsp_display_unlock();
    ESP_LOGI(TAG, "3D Hologram Watch Face & 5-screen circular LVGL UI initialized");
    return ESP_OK;
}

void ui_set_avatar_state(hermes_avatar_state_t state)
{
    s_avatar_state = state;
    if (bsp_display_lock(500) == ESP_OK) {
        apply_avatar_theme(state);
        bsp_display_unlock();
    }
}

void ui_set_conn_state(hermes_conn_state_t state, const char *detail_text)
{
    if (bsp_display_lock(500) != ESP_OK) {
        return;
    }

    lv_color_t dot_col = COL_ACCENT_AMBER;
    const char *fallback = "Sync...";

    switch (state) {
    case HERMES_CONN_WIFI_CONNECTING:
        dot_col = COL_ACCENT_AMBER;
        fallback = "Wi-Fi";
        break;
    case HERMES_CONN_TAILSCALE_OFF:
        dot_col = COL_TEXT_MUTED;
        fallback = "VPN Off";
        break;
    case HERMES_CONN_TAILSCALE_CONNECTING:
        dot_col = COL_HOLO_CYAN;
        fallback = "Tailnet";
        break;
    case HERMES_CONN_BRIDGE_CONNECTING:
        dot_col = COL_ACCENT_INDIGO;
        fallback = "Bridge";
        break;
    case HERMES_CONN_READY:
        dot_col = COL_ACCENT_EMERALD;
        fallback = "Online";
        break;
    case HERMES_CONN_ERROR:
    default:
        dot_col = COL_ACCENT_ROSE;
        fallback = "Offline";
        break;
    }

    if (s_mini_ts_dot) {
        lv_obj_set_style_bg_color(s_mini_ts_dot, dot_col, 0);
    }
    if (s_mini_ts_lbl) {
        lv_label_set_text(s_mini_ts_lbl, (detail_text && detail_text[0]) ? detail_text : fallback);
    }
    if (state == HERMES_CONN_READY && s_last_conn_state != (int)HERMES_CONN_READY) {
        if (s_hint_label && s_avatar_state == HERMES_AVATAR_IDLE) {
            lv_label_set_text(s_hint_label, "Hold face or BOOT");
        }
        ESP_LOGI(TAG, "Bridge UI state -> CONNECTED");
    }
    s_last_conn_state = (int)state;

    bsp_display_unlock();
}

void ui_set_status_hint(const char *hint)
{
    if (!hint) return;
    if (bsp_display_lock(500) == ESP_OK) {
        if (s_hint_label) {
            lv_label_set_text(s_hint_label, hint);
        }
        bsp_display_unlock();
    }
}

void ui_add_chat_message(bool is_user, const char *text)
{
    if (!text || text[0] == '\0') return;
    if (bsp_display_lock(500) != ESP_OK) return;

    if (s_chat_empty_lbl) {
        lv_obj_delete(s_chat_empty_lbl);
        s_chat_empty_lbl = NULL;
    }

    if (s_chat_count >= HERMES_CHAT_MAX_ENTRIES) {
        lv_obj_t *oldest = lv_obj_get_child(s_chat_list, 0);
        if (oldest) {
            lv_obj_delete(oldest);
            s_chat_count--;
        }
    }

    lv_obj_t *row = lv_obj_create(s_chat_list);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row,
                          is_user ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(row, false);

    lv_obj_t *bubble = lv_obj_create(row);
    lv_obj_set_width(bubble, 260);
    lv_obj_set_height(bubble, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(bubble, 16, 0);
    lv_obj_set_style_bg_color(bubble, is_user ? COL_BUBBLE_USER : COL_BUBBLE_HERMES, 0);
    lv_obj_set_style_border_width(bubble, 1, 0);
    lv_obj_set_style_border_color(bubble, is_user ? COL_HOLO_CYAN : COL_CARD_BORDER, 0);
    lv_obj_set_style_pad_hor(bubble, 12, 0);
    lv_obj_set_style_pad_ver(bubble, 8, 0);
    lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(bubble, 3, 0);
    lv_obj_set_scrollable(bubble, false);

    lv_obj_t *who = lv_label_create(bubble);
    lv_label_set_text(who, is_user ? "You" : "Hermes");
    lv_obj_set_style_text_font(who, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(who, is_user ? COL_HOLO_CYAN : COL_ACCENT_EMERALD, 0);

    lv_obj_t *msg = lv_label_create(bubble);
    lv_label_set_text(msg, text);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, 232);
    lv_obj_set_style_text_font(msg, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(msg, COL_TEXT_PRIMARY, 0);

    s_chat_count++;
    lv_obj_scroll_to_view(row, LV_ANIM_ON);

    bsp_display_unlock();
}

void ui_update_network_info(const char *vpn_ip, const char *wifi_ip, bool bridge_connected, int peer_count)
{
    portENTER_CRITICAL(&s_telemetry_mux);
    snprintf(s_net_shadow.vpn_ip, sizeof(s_net_shadow.vpn_ip), "%s", vpn_ip ? vpn_ip : "");
    snprintf(s_net_shadow.wifi_ip, sizeof(s_net_shadow.wifi_ip), "%s", wifi_ip ? wifi_ip : "");
    s_net_shadow.bridge_connected = bridge_connected;
    s_net_shadow.peer_count = peer_count;
    s_net_shadow.dirty = true;
    portEXIT_CRITICAL(&s_telemetry_mux);
}

void ui_update_battery(const hermes_battery_info_t *bat)
{
    if (!bat) return;
    portENTER_CRITICAL(&s_telemetry_mux);
    s_bat_shadow.info = *bat;
    s_bat_shadow.dirty = true;
    portEXIT_CRITICAL(&s_telemetry_mux);
}

void ui_set_wifi_scan_results(const hermes_wifi_ap_t *aps, int count)
{
    if (count < 0) count = 0;
    if (count > HERMES_WIFI_SCAN_MAX_APS) count = HERMES_WIFI_SCAN_MAX_APS;
    portENTER_CRITICAL(&s_telemetry_mux);
    s_wifi_scan_shadow.count = count;
    if (aps && count > 0) {
        memcpy(s_wifi_scan_shadow.aps, aps, (size_t)count * sizeof(hermes_wifi_ap_t));
    }
    s_wifi_scan_shadow.dirty = true;
    portEXIT_CRITICAL(&s_telemetry_mux);
}

void ui_set_wifi_status(const char *status_text, bool is_error, bool is_connected)
{
    if (!status_text) return;
    portENTER_CRITICAL(&s_telemetry_mux);
    snprintf(s_wifi_status_shadow.text, sizeof(s_wifi_status_shadow.text), "%s", status_text);
    s_wifi_status_shadow.is_error = is_error;
    s_wifi_status_shadow.is_connected = is_connected;
    s_wifi_status_shadow.dirty = true;
    portEXIT_CRITICAL(&s_telemetry_mux);
}

void ui_show_main_screen(void)
{
    if (bsp_display_lock(300) == ESP_OK) {
        wifi_close_entry_view();
        if (s_tileview) {
            lv_tileview_set_tile_by_index(s_tileview, 0, 0, LV_ANIM_ON);
        }
        bsp_display_unlock();
    }
}
