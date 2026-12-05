#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*audio_playback_done_cb_t)(void *user_ctx);

/**
 * @brief Initialize 16 kHz 16-bit stereo-duplex I2S + ES8311 speaker + ES7210 mic,
 *        allocate 1 MB PSRAM playback buffer + 320 KB PSRAM PTT recording buffer,
 *        and start dedicated Core 1 audio tasks.
 */
esp_err_t audio_mgr_init(int initial_volume_percent);

/**
 * @brief Register optional callback invoked when buffered TTS playback finishes.
 */
void audio_mgr_set_playback_done_cb(audio_playback_done_cb_t cb, void *user_ctx);

/**
 * @brief Set ES8311 speaker output volume (0..100).
 */
esp_err_t audio_mgr_set_volume(int volume_percent);

/**
 * @brief Get current speaker volume (0..100).
 */
int audio_mgr_get_volume(void);

/**
 * @brief Start recording 16 kHz mono s16le PCM from ES7210 into the 320 KB PSRAM buffer.
 *        Does not perform any network I/O during capture.
 */
esp_err_t audio_mgr_start_ptt_record(void);

/**
 * @brief Stop PTT microphone recording cleanly and return the captured PCM buffer.
 * @param out_pcm Receives pointer to captured 16 kHz mono s16le PCM in PSRAM (may be NULL).
 * @param out_len Receives byte count captured (may be NULL).
 */
void audio_mgr_stop_ptt_record(const uint8_t **out_pcm, size_t *out_len);

/**
 * @brief Check if PTT microphone recording is currently active.
 */
bool audio_mgr_is_capturing(void);

/**
 * @brief Begin a new incoming TTS PCM stream (resets 1 MB PSRAM buffer).
 */
void audio_mgr_stream_start(void);

/**
 * @brief Append incoming 16 kHz mono s16le PCM bytes into the 1 MB PSRAM buffer.
 */
esp_err_t audio_mgr_play_pcm(const uint8_t *pcm_data, size_t len);

/**
 * @brief Mark the end of the incoming TTS PCM stream so Core 1 plays the complete buffer.
 */
void audio_mgr_stream_end(void);

/**
 * @brief Immediately abort active/buffered playback and silence ES8311.
 */
void audio_mgr_stop_playback(void);

/**
 * @brief Returns true while TTS audio is accumulating or actively playing.
 */
bool audio_mgr_is_playing(void);

/**
 * @brief Get smoothed real-time audio amplitude level (0..100) for HUD animation.
 */
int audio_mgr_get_level(void);

/**
 * @brief Get smoothed, normalized TTS speech level (0..100) for lip-sync animation.
 *        Lock-free atomic read; always returns 0 when TTS playback is not active.
 */
int audio_mgr_get_speech_level(void);

#ifdef __cplusplus
}
#endif
