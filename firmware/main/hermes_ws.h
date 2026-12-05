#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_state.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*on_connected)(bool connected, void *ctx);
    void (*on_state)(hermes_avatar_state_t state, void *ctx);
    void (*on_transcript)(const char *text, void *ctx);
    void (*on_reply)(const char *user_text, const char *reply_text, void *ctx);
    void (*on_audio_start)(void *ctx);
    void (*on_audio_chunk)(const uint8_t *pcm_data, size_t len, void *ctx);
    void (*on_audio_end)(void *ctx);
    void (*on_error)(const char *message, void *ctx);
    void *ctx;
} hermes_ws_callbacks_t;

/**
 * @brief Start background WebSocket client task targeting Hermes Bridge over TailTiny.
 */
esp_err_t hermes_ws_start(const hermes_ws_callbacks_t *cbs);

/**
 * @brief Force disconnect current WebSocket session (e.g., when Tailscale is toggled off).
 */
void hermes_ws_disconnect(void);

bool hermes_ws_is_connected(void);

/**
 * @brief Send a JSON text prompt (called off the LVGL thread).
 */
esp_err_t hermes_ws_send_text_prompt(const char *prompt);

/**
 * @brief Queue a complete recorded 16 kHz mono PCM buffer for paced WebSocket upload.
 *        `hermes_ws` sends `audio_start`, streams 4096-byte chunks paced while continuing
 *        to service incoming Ping/Pong frames, and always finishes with `audio_end`.
 */
esp_err_t hermes_ws_upload_ptt_pcm(const uint8_t *pcm_data, size_t len);

esp_err_t hermes_ws_send_cancel(void);

#ifdef __cplusplus
}
#endif
