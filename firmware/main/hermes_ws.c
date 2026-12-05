#include "hermes_ws.h"
#include "tailscale_mgr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "cJSON.h"
#include "tailtiny.h"
#include "sdkconfig.h"

static const char *TAG = "hermes_ws";

#define WS_OPCODE_CONT        0x0
#define WS_OPCODE_TEXT        0x1
#define WS_OPCODE_BIN         0x2
#define WS_OPCODE_CLOSE       0x8
#define WS_OPCODE_PING        0x9
#define WS_OPCODE_PONG        0xA

#define WS_MAX_FRAME_PAYLOAD  (16 * 1024)
#define WS_UPLOAD_MAX_BYTES   (320 * 1024)
#define WS_UPLOAD_CHUNK_BYTES 4096
#define WS_UPLOAD_PACE_MS     20
#define WS_PING_INTERVAL_MS   15000

static hermes_ws_callbacks_t  s_cbs = {0};
static SemaphoreHandle_t      s_tx_mutex = NULL;
static SemaphoreHandle_t      s_upload_mutex = NULL;
static tailtiny_tcp_socket_t *s_sock = NULL;
static volatile bool          s_ws_connected = false;
static volatile bool          s_force_disconnect = false;

static uint8_t               *s_rx_buf = NULL;
static uint8_t               *s_tx_buf = NULL;

/* Dedicated PSRAM buffer for paced PTT upload driven inside ws_client_task */
static uint8_t               *s_upload_buf = NULL;
static size_t                 s_upload_total = 0;
static size_t                 s_upload_offset = 0;
static volatile bool          s_upload_pending = false;
static bool                   s_upload_started = false;

static void *psram_alloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = malloc(size);
    }
    return p;
}

static bool recv_exact(tailtiny_tcp_socket_t *sock, uint8_t *dst, size_t len, uint32_t timeout_ms)
{
    size_t got = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (got < len) {
        if (s_force_disconnect || !tailscale_mgr_is_enabled()) {
            return false;
        }
        int64_t rem_ms = (deadline - esp_timer_get_time()) / 1000LL;
        if (rem_ms <= 0) {
            return false;
        }
        uint32_t step = (rem_ms > 500) ? 500 : (uint32_t)rem_ms;
        int n = tailtiny_tcp_recv(sock, dst + got, len - got, step);
        if (n < 0) {
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

static esp_err_t ws_send_frame(uint8_t opcode, const uint8_t *payload, size_t len)
{
    if (!s_ws_connected || !s_sock || !s_tx_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len > WS_MAX_FRAME_PAYLOAD) {
        return ESP_ERR_INVALID_SIZE;
    }

    if (xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (!s_ws_connected || !s_sock) {
        xSemaphoreGive(s_tx_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    size_t hdr_len = 0;
    s_tx_buf[hdr_len++] = (uint8_t)(0x80U | (opcode & 0x0FU)); /* FIN=1 */
    if (len < 126) {
        s_tx_buf[hdr_len++] = (uint8_t)(0x80U | len);          /* MASK=1 */
    } else if (len <= 65535) {
        s_tx_buf[hdr_len++] = (uint8_t)(0x80U | 126U);
        s_tx_buf[hdr_len++] = (uint8_t)((len >> 8) & 0xFFU);
        s_tx_buf[hdr_len++] = (uint8_t)(len & 0xFFU);
    } else {
        s_tx_buf[hdr_len++] = (uint8_t)(0x80U | 127U);
        for (int i = 7; i >= 0; i--) {
            s_tx_buf[hdr_len++] = (uint8_t)(((uint64_t)len >> (i * 8)) & 0xFFU);
        }
    }

    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    memcpy(s_tx_buf + hdr_len, mask, 4);
    hdr_len += 4;

    for (size_t i = 0; i < len; i++) {
        s_tx_buf[hdr_len + i] = payload[i] ^ mask[i & 3U];
    }

    esp_err_t err = tailtiny_tcp_send(s_sock, s_tx_buf, hdr_len + len);
    if (err != ESP_OK) {
        s_ws_connected = false;
    }
    xSemaphoreGive(s_tx_mutex);
    return err;
}

static bool ws_http_handshake(tailtiny_tcp_socket_t *sock, const char *host_ip, uint16_t port)
{
    uint8_t nonce[16];
    esp_fill_random(nonce, sizeof(nonce));

    unsigned char ws_key[32] = {0};
    size_t key_len = 0;
    if (mbedtls_base64_encode(ws_key, sizeof(ws_key) - 1, &key_len, nonce, sizeof(nonce)) != 0) {
        return false;
    }

    char req[512];
    int req_len;
    if (CONFIG_HERMES_BRIDGE_AUTH_TOKEN[0] != '\0') {
        req_len = snprintf(
            req, sizeof(req),
            "GET /ws HTTP/1.1\r\n"
            "Host: %s:%u\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: %s\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "Authorization: Bearer %s\r\n"
            "\r\n",
            host_ip, (unsigned)port, (const char *)ws_key, CONFIG_HERMES_BRIDGE_AUTH_TOKEN);
    } else {
        req_len = snprintf(
            req, sizeof(req),
            "GET /ws HTTP/1.1\r\n"
            "Host: %s:%u\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: %s\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "\r\n",
            host_ip, (unsigned)port, (const char *)ws_key);
    }

    if (req_len <= 0 || req_len >= (int)sizeof(req)) {
        return false;
    }

    if (tailtiny_tcp_send(sock, req, (size_t)req_len) != ESP_OK) {
        ESP_LOGW(TAG, "WebSocket handshake send failed");
        return false;
    }

    char resp[512];
    size_t total = 0;
    bool found_end = false;
    int64_t deadline = esp_timer_get_time() + 10000000LL; /* 10s */

    while (total < sizeof(resp) - 1 && esp_timer_get_time() < deadline) {
        uint8_t ch = 0;
        int n = tailtiny_tcp_recv(sock, &ch, 1, 500);
        if (n < 0) {
            return false;
        }
        if (n == 0) {
            continue;
        }
        resp[total++] = (char)ch;
        resp[total] = '\0';
        if (total >= 4 && memcmp(resp + total - 4, "\r\n\r\n", 4) == 0) {
            found_end = true;
            break;
        }
    }

    if (!found_end) {
        ESP_LOGW(TAG, "WebSocket handshake timed out waiting for HTTP headers");
        return false;
    }

    if (strstr(resp, " 101 ") == NULL && strstr(resp, " 101\r") == NULL) {
        ESP_LOGE(TAG, "WebSocket upgrade rejected: %.80s", resp);
        return false;
    }

    ESP_LOGI(TAG, "WebSocket upgraded to 101 Switching Protocols (%s:%u)", host_ip, (unsigned)port);
    return true;
}

static void handle_text_message(const char *json_str)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        ESP_LOGW(TAG, "Invalid JSON from bridge: %.64s", json_str);
        return;
    }

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type) || !type->valuestring) {
        cJSON_Delete(root);
        return;
    }

    const char *ev = type->valuestring;
    if (strcmp(ev, "hello") == 0) {
        ESP_LOGI(TAG, "Bridge hello received (already marked connected on HTTP 101)");
        if (s_ws_connected && s_cbs.on_connected) {
            s_cbs.on_connected(true, s_cbs.ctx);
        }
    } else if (strcmp(ev, "state") == 0) {
        const cJSON *st = cJSON_GetObjectItemCaseSensitive(root, "state");
        if (cJSON_IsString(st) && st->valuestring && s_cbs.on_state) {
            if (strcmp(st->valuestring, "thinking") == 0) {
                s_cbs.on_state(HERMES_AVATAR_THINKING, s_cbs.ctx);
            } else if (strcmp(st->valuestring, "speaking") == 0) {
                s_cbs.on_state(HERMES_AVATAR_SPEAKING, s_cbs.ctx);
            } else if (strcmp(st->valuestring, "listening") == 0) {
                s_cbs.on_state(HERMES_AVATAR_LISTENING, s_cbs.ctx);
            } else {
                s_cbs.on_state(HERMES_AVATAR_IDLE, s_cbs.ctx);
            }
        }
    } else if (strcmp(ev, "transcript") == 0) {
        const cJSON *txt = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(txt) && txt->valuestring && s_cbs.on_transcript) {
            s_cbs.on_transcript(txt->valuestring, s_cbs.ctx);
        }
    } else if (strcmp(ev, "reply") == 0) {
        const cJSON *txt = cJSON_GetObjectItemCaseSensitive(root, "text");
        const cJSON *usr = cJSON_GetObjectItemCaseSensitive(root, "user_text");
        if (cJSON_IsString(txt) && txt->valuestring && s_cbs.on_reply) {
            s_cbs.on_reply(
                (cJSON_IsString(usr) && usr->valuestring) ? usr->valuestring : NULL,
                txt->valuestring,
                s_cbs.ctx);
        }
    } else if (strcmp(ev, "audio_start") == 0) {
        if (s_cbs.on_audio_start) {
            s_cbs.on_audio_start(s_cbs.ctx);
        }
    } else if (strcmp(ev, "audio_end") == 0) {
        if (s_cbs.on_audio_end) {
            s_cbs.on_audio_end(s_cbs.ctx);
        }
    } else if (strcmp(ev, "error") == 0) {
        const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "message");
        if (cJSON_IsString(msg) && msg->valuestring) {
            ESP_LOGW(TAG, "Bridge error: %s", msg->valuestring);
            if (s_cbs.on_error) {
                s_cbs.on_error(msg->valuestring, s_cbs.ctx);
            }
        }
    }

    cJSON_Delete(root);
}

/* Advance paced PSRAM PTT upload by one step (audio_start -> 4096B chunk -> audio_end).
 * Called inside ws_client_task interleaved with RX polling so Ping->Pong never stalls. */
static void pump_ptt_upload(int64_t now_ms, int64_t *last_chunk_ms)
{
    if (!s_upload_pending || !s_ws_connected) {
        return;
    }

    if (xSemaphoreTake(s_upload_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }

    if (!s_upload_pending) {
        xSemaphoreGive(s_upload_mutex);
        return;
    }

    if (!s_upload_started) {
        const char *start_msg =
            "{\"type\":\"audio_start\",\"sample_rate\":16000,\"channels\":1,\"bits_per_sample\":16}";
        esp_err_t err = ws_send_frame(WS_OPCODE_TEXT, (const uint8_t *)start_msg, strlen(start_msg));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to send PTT audio_start");
            s_upload_pending = false;
            s_upload_started = false;
        } else {
            s_upload_started = true;
            s_upload_offset = 0;
            *last_chunk_ms = now_ms;
            ESP_LOGI(TAG, "Uploading buffered PTT audio (%u bytes in %u-byte chunks)...",
                     (unsigned)s_upload_total, (unsigned)WS_UPLOAD_CHUNK_BYTES);
        }
        xSemaphoreGive(s_upload_mutex);
        return;
    }

    if (s_upload_offset < s_upload_total) {
        if (now_ms - *last_chunk_ms >= WS_UPLOAD_PACE_MS) {
            size_t rem = s_upload_total - s_upload_offset;
            size_t chunk = (rem > WS_UPLOAD_CHUNK_BYTES) ? WS_UPLOAD_CHUNK_BYTES : rem;
            esp_err_t err = ws_send_frame(WS_OPCODE_BIN, s_upload_buf + s_upload_offset, chunk);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "PTT chunk send failed at %u/%u bytes",
                         (unsigned)s_upload_offset, (unsigned)s_upload_total);
                s_upload_pending = false;
                s_upload_started = false;
            } else {
                s_upload_offset += chunk;
                *last_chunk_ms = now_ms;
            }
        }
        xSemaphoreGive(s_upload_mutex);
        return;
    }

    /* All PCM bytes transmitted — ALWAYS send explicit audio_end */
    const char *end_msg = "{\"type\":\"audio_end\",\"tts\":true}";
    esp_err_t err = ws_send_frame(WS_OPCODE_TEXT, (const uint8_t *)end_msg, strlen(end_msg));
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Sent PTT audio_end (%u bytes)", (unsigned)s_upload_total);
    } else {
        ESP_LOGE(TAG, "Failed to send PTT audio_end (%u bytes)", (unsigned)s_upload_total);
    }
    s_upload_pending = false;
    s_upload_started = false;
    s_upload_total = 0;
    s_upload_offset = 0;
    xSemaphoreGive(s_upload_mutex);
}

static void ws_client_task(void *arg)
{
    (void)arg;
    const char *bridge_ip_str = CONFIG_HERMES_TAILSCALE_IP;
    uint32_t bridge_ip = tailtiny_parse_ip(bridge_ip_str);
    uint16_t bridge_port = (uint16_t)CONFIG_HERMES_BRIDGE_PORT;

    while (1) {
        if (!tailscale_mgr_is_connected() || bridge_ip == 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        s_force_disconnect = false;
        tailtiny_t *ml = tailscale_mgr_get_handle();
        if (!ml) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        if (!tailscale_mgr_is_derp_connected()) {
            ESP_LOGI(TAG, "Waiting for DERP relay before connecting to %s:%u...",
                     bridge_ip_str, (unsigned)bridge_port);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        bool peer_found = false;
        int peer_count = tailtiny_get_peer_count(ml);
        for (int i = 0; i < peer_count; i++) {
            tailtiny_peer_info_t info;
            if (tailtiny_get_peer_info(ml, i, &info) == ESP_OK && info.vpn_ip == bridge_ip) {
                peer_found = true;
                ESP_LOGI(TAG, "Target peer %s (%s) ready: online=%d path=%s derp=CONNECTED",
                         info.hostname, bridge_ip_str, info.online,
                         info.direct_path ? "DIRECT" : "DERP");
                break;
            }
        }
        if (!peer_found) {
            ESP_LOGI(TAG, "Waiting for peer %s in TailTiny peer table (known=%d, derp=CONNECTED)...",
                     bridge_ip_str, peer_count);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        ESP_LOGI(TAG, "Connecting to Hermes Bridge ws://%s:%u/ws over TailTiny...",
                 bridge_ip_str, (unsigned)bridge_port);

        tailtiny_tcp_socket_t *sock = tailtiny_tcp_connect(ml, bridge_ip, bridge_port, 20000);
        if (!sock) {
            ESP_LOGW(TAG, "TCP connect to %s:%u failed (derp=%d, peers=%d), retrying in 4s...",
                     bridge_ip_str, (unsigned)bridge_port,
                     tailscale_mgr_is_derp_connected(), tailtiny_get_peer_count(ml));
            vTaskDelay(pdMS_TO_TICKS(4000));
            continue;
        }

        if (!ws_http_handshake(sock, bridge_ip_str, bridge_port)) {
            tailtiny_tcp_close(sock);
            vTaskDelay(pdMS_TO_TICKS(4000));
            continue;
        }

        s_sock = sock;
        s_ws_connected = true;
        ESP_LOGI(TAG, "WebSocket handshake complete (HTTP 101) — marking bridge CONNECTED immediately");
        if (s_cbs.on_connected) {
            s_cbs.on_connected(true, s_cbs.ctx);
        }

        int64_t last_ping_ms = esp_timer_get_time() / 1000LL;
        int64_t last_chunk_ms = last_ping_ms;
        uint8_t active_opcode = 0;

        /* Unified RX + Paced PTT Upload loop:
         * Continuously polls incoming frames (especially Ping -> Pong!) even while
         * uploading 4096-byte PTT PCM chunks or waiting for Hermes replies. */
        while (s_ws_connected && !s_force_disconnect && tailscale_mgr_is_enabled()) {
            int64_t now_ms = esp_timer_get_time() / 1000LL;

            /* 1. Pump one paced PTT upload step if queued */
            if (s_upload_pending) {
                pump_ptt_upload(now_ms, &last_chunk_ms);
                if (!s_ws_connected) {
                    break;
                }
            }

            /* 2. Poll incoming WebSocket frames (short timeout during upload so pacing stays crisp) */
            uint32_t rx_wait_ms = s_upload_pending ? WS_UPLOAD_PACE_MS : 100;
            uint8_t hdr[2];
            int n = tailtiny_tcp_recv(sock, &hdr[0], 1, rx_wait_ms);
            if (n < 0) {
                ESP_LOGW(TAG, "Bridge TCP connection closed");
                break;
            }
            if (n == 0) {
                now_ms = esp_timer_get_time() / 1000LL;
                if (now_ms - last_ping_ms >= WS_PING_INTERVAL_MS) {
                    last_ping_ms = now_ms;
                    ws_send_frame(WS_OPCODE_PING, (const uint8_t *)"hp", 2);
                }
                continue;
            }

            if (!recv_exact(sock, &hdr[1], 1, 5000)) {
                break;
            }

            uint8_t opcode = hdr[0] & 0x0FU;
            bool masked = (hdr[1] & 0x80U) != 0;
            uint64_t payload_len = hdr[1] & 0x7FU;

            if (payload_len == 126) {
                uint8_t ext[2];
                if (!recv_exact(sock, ext, 2, 5000)) break;
                payload_len = ((uint64_t)ext[0] << 8) | ext[1];
            } else if (payload_len == 127) {
                uint8_t ext[8];
                if (!recv_exact(sock, ext, 8, 5000)) break;
                payload_len = 0;
                for (int i = 0; i < 8; i++) {
                    payload_len = (payload_len << 8) | ext[i];
                }
            }

            uint8_t mask_key[4] = {0};
            if (masked && !recv_exact(sock, mask_key, 4, 5000)) {
                break;
            }

            if (payload_len > WS_MAX_FRAME_PAYLOAD) {
                ESP_LOGW(TAG, "Skipping oversized WS frame (%llu bytes)", (unsigned long long)payload_len);
                uint8_t drain[256];
                uint64_t rem = payload_len;
                bool ok = true;
                while (rem > 0) {
                    size_t chunk = (rem > sizeof(drain)) ? sizeof(drain) : (size_t)rem;
                    if (!recv_exact(sock, drain, chunk, 5000)) {
                        ok = false;
                        break;
                    }
                    rem -= chunk;
                }
                if (!ok) break;
                continue;
            }

            if (payload_len > 0 && !recv_exact(sock, s_rx_buf, (size_t)payload_len, 10000)) {
                break;
            }
            if (masked) {
                for (size_t i = 0; i < (size_t)payload_len; i++) {
                    s_rx_buf[i] ^= mask_key[i & 3U];
                }
            }

            /* Handle control frames first (RFC 6455 allows control frames between fragments) */
            if (opcode == WS_OPCODE_PING) {
                ws_send_frame(WS_OPCODE_PONG, s_rx_buf, (size_t)payload_len);
                continue;
            } else if (opcode == WS_OPCODE_PONG) {
                continue;
            } else if (opcode == WS_OPCODE_CLOSE) {
                ESP_LOGI(TAG, "Bridge requested WebSocket close");
                break;
            }

            uint8_t eff_op = (opcode == WS_OPCODE_CONT) ? active_opcode : opcode;
            if (opcode == WS_OPCODE_TEXT || opcode == WS_OPCODE_BIN) {
                active_opcode = opcode;
            }

            if (eff_op == WS_OPCODE_TEXT) {
                s_rx_buf[payload_len] = '\0';
                handle_text_message((const char *)s_rx_buf);
            } else if (eff_op == WS_OPCODE_BIN) {
                if (payload_len > 0 && s_cbs.on_audio_chunk) {
                    s_cbs.on_audio_chunk(s_rx_buf, (size_t)payload_len, s_cbs.ctx);
                }
            }
        }

        s_ws_connected = false;
        if (xSemaphoreTake(s_upload_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            s_upload_pending = false;
            s_upload_started = false;
            s_upload_total = 0;
            s_upload_offset = 0;
            xSemaphoreGive(s_upload_mutex);
        }
        if (xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            tailtiny_tcp_close(sock);
            s_sock = NULL;
            xSemaphoreGive(s_tx_mutex);
        }

        if (s_cbs.on_connected) {
            s_cbs.on_connected(false, s_cbs.ctx);
        }

        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

esp_err_t hermes_ws_start(const hermes_ws_callbacks_t *cbs)
{
    if (cbs) {
        s_cbs = *cbs;
    }

    s_tx_mutex = xSemaphoreCreateMutex();
    s_upload_mutex = xSemaphoreCreateMutex();
    if (!s_tx_mutex || !s_upload_mutex) {
        return ESP_ERR_NO_MEM;
    }

    s_rx_buf = psram_alloc(WS_MAX_FRAME_PAYLOAD + 1);
    s_tx_buf = psram_alloc(WS_MAX_FRAME_PAYLOAD + 16);
    s_upload_buf = psram_alloc(WS_UPLOAD_MAX_BYTES);
    if (!s_rx_buf || !s_tx_buf || !s_upload_buf) {
        ESP_LOGE(TAG, "Failed to allocate WebSocket PSRAM buffers");
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(
        ws_client_task, "hermes_ws", 6144, NULL, 5, NULL, 1);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

void hermes_ws_disconnect(void)
{
    s_force_disconnect = true;
    s_ws_connected = false;
}

bool hermes_ws_is_connected(void)
{
    return s_ws_connected;
}

esp_err_t hermes_ws_send_text_prompt(const char *prompt)
{
    if (!prompt || prompt[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(root, "type", "text");
    cJSON_AddStringToObject(root, "text", prompt);
    cJSON_AddBoolToObject(root, "tts", true);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str) return ESP_ERR_NO_MEM;

    esp_err_t err = ws_send_frame(WS_OPCODE_TEXT, (const uint8_t *)json_str, strlen(json_str));
    cJSON_free(json_str);
    return err;
}

esp_err_t hermes_ws_upload_ptt_pcm(const uint8_t *pcm_data, size_t len)
{
    if (!s_ws_connected || !s_upload_buf || !s_upload_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!pcm_data || len < 2) {
        return ESP_ERR_INVALID_ARG;
    }

    len &= ~(size_t)1U;
    if (len > WS_UPLOAD_MAX_BYTES) {
        len = WS_UPLOAD_MAX_BYTES;
    }

    if (xSemaphoreTake(s_upload_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    memcpy(s_upload_buf, pcm_data, len);
    s_upload_total = len;
    s_upload_offset = 0;
    s_upload_started = false;
    s_upload_pending = true;
    xSemaphoreGive(s_upload_mutex);
    return ESP_OK;
}

esp_err_t hermes_ws_send_cancel(void)
{
    const char *msg = "{\"type\":\"cancel\"}";
    return ws_send_frame(WS_OPCODE_TEXT, (const uint8_t *)msg, strlen(msg));
}
