#include "audio_mgr.h"
#include "app_state.h"

#include <math.h>
#include <stdatomic.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "driver/i2s_std.h"
#include "bsp/esp32_s3_touch_amoled_1_75.h"

static const char *TAG = "audio_mgr";

/* 64 ms mono capture = 1024 samples = 2048 B mono (4096 B from 2-ch stereo I2S RX) */
#define AUDIO_CAPTURE_MONO_SAMPLES  1024
#define AUDIO_CAPTURE_MONO_BYTES    (AUDIO_CAPTURE_MONO_SAMPLES * 2)
#define AUDIO_CAPTURE_STEREO_BYTES  (AUDIO_CAPTURE_MONO_SAMPLES * 4)

/* Dedicated PTT recording buffer in PSRAM: 320 KB (~10.0 s @ 16 kHz 16-bit mono PCM) */
#define AUDIO_PTT_MAX_BYTES         (320 * 1024)

/* Full-utterance TTS playback buffer in PSRAM: 1 MB (~32.7 s @ 16 kHz 16-bit mono PCM) */
#define AUDIO_TTS_MAX_BYTES         (1024 * 1024)

/* Playback chunk: 512 mono samples (32 ms) -> 2048 B stereo L+R for crisp 30 Hz lip-sync RMS */
#define AUDIO_PLAY_MONO_SAMPLES     512
#define AUDIO_PLAY_MONO_BYTES       (AUDIO_PLAY_MONO_SAMPLES * 2)
#define AUDIO_PLAY_STEREO_BYTES     (AUDIO_PLAY_MONO_SAMPLES * 4)
#define AUDIO_SILENCE_STEREO_BYTES  2048

/* Core 1 playback task priority: higher than LVGL (6), lower than Wi-Fi (23) */
#define AUDIO_PLAY_TASK_PRIO        7
#define AUDIO_CAP_TASK_PRIO         6

static esp_codec_dev_handle_t s_spk_dev = NULL;
static esp_codec_dev_handle_t s_mic_dev = NULL;
static SemaphoreHandle_t      s_buf_mutex = NULL;
static SemaphoreHandle_t      s_rec_mutex = NULL;
static TaskHandle_t           s_play_task = NULL;
static TaskHandle_t           s_cap_task = NULL;

/* 1 MB PSRAM TTS playback buffer */
static uint8_t               *s_tts_buf = NULL;
static size_t                 s_tts_len = 0;
static volatile bool          s_receiving = false;
static volatile bool          s_ready_to_play = false;
static volatile bool          s_abort_playback = false;
static volatile bool          s_is_playing = false;

/* 320 KB PSRAM PTT recording buffer */
static uint8_t               *s_rec_buf = NULL;
static size_t                 s_rec_len = 0;
static volatile bool          s_capturing = false;
static volatile bool          s_cap_busy = false;

static volatile int           s_volume = 75;
static atomic_int             s_audio_level = 0;
static atomic_int             s_speech_level = 0;

static audio_playback_done_cb_t s_done_cb = NULL;
static void                    *s_done_ctx = NULL;

static int compute_pcm_level(const int16_t *samples, size_t count)
{
    if (!samples || count == 0) {
        return 0;
    }
    uint64_t sum_sq = 0;
    for (size_t i = 0; i < count; i++) {
        int32_t s = samples[i];
        sum_sq += (uint64_t)(s * s);
    }
    double rms = sqrt((double)sum_sq / (double)count);
    /* Noise floor gate + gentle compression tuned for 16 kHz TTS speech (RMS ~300..7500) */
    if (rms < 180.0) {
        return 0;
    }
    double norm = (rms - 180.0) / 6800.0;
    if (norm > 1.0) norm = 1.0;
    /* Mild sqrt curve gives expressive mouth movement on both soft and loud syllables */
    int level = (int)(sqrt(norm) * 100.0);
    if (level > 100) level = 100;
    if (level < 0) level = 0;
    return level;
}

static void silence_speaker(uint8_t *zero_buf, size_t zero_len)
{
    if (!s_spk_dev) {
        return;
    }
    memset(zero_buf, 0, zero_len);
    esp_codec_dev_write(s_spk_dev, zero_buf, (int)zero_len);
    esp_codec_dev_set_out_mute(s_spk_dev, true);
}

/* ============================================================================
 * Dedicated Core 1 Playback Task (Accumulate-in-PSRAM -> Seamless 1.0x Play)
 * ========================================================================== */

static void playback_task(void *arg)
{
    (void)arg;
    int16_t *stereo_dma = heap_caps_malloc(AUDIO_PLAY_STEREO_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!stereo_dma) {
        stereo_dma = malloc(AUDIO_PLAY_STEREO_BYTES);
    }
    if (!stereo_dma) {
        ESP_LOGE(TAG, "Failed to allocate stereo DMA playback scratch buffer");
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Audio playback task ready on Core %d (prio=%d, TTS=%u KB, PTT=%u KB PSRAM)",
             xPortGetCoreID(), AUDIO_PLAY_TASK_PRIO,
             (unsigned)(AUDIO_TTS_MAX_BYTES / 1024),
             (unsigned)(AUDIO_PTT_MAX_BYTES / 1024));

    while (1) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));

        if (s_abort_playback) {
            if (xSemaphoreTake(s_buf_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_tts_len = 0;
                s_receiving = false;
                s_ready_to_play = false;
                s_abort_playback = false;
                xSemaphoreGive(s_buf_mutex);
            }
            s_is_playing = false;
            atomic_store(&s_audio_level, 0);
            atomic_store(&s_speech_level, 0);
            silence_speaker((uint8_t *)stereo_dma, AUDIO_SILENCE_STEREO_BYTES);
            continue;
        }

        if (!s_ready_to_play) {
            continue;
        }

        size_t total_bytes = 0;
        if (xSemaphoreTake(s_buf_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            total_bytes = s_tts_len & ~(size_t)1U;
            s_ready_to_play = false;
            s_receiving = false;
            xSemaphoreGive(s_buf_mutex);
        }

        if (total_bytes == 0) {
            s_is_playing = false;
            if (s_done_cb) {
                s_done_cb(s_done_ctx);
            }
            continue;
        }

        float dur_s = (float)total_bytes / (float)(HERMES_AUDIO_SAMPLE_RATE * 2);
        ESP_LOGI(TAG, "Playing complete PSRAM TTS buffer: %u bytes (%.2f s @ 16 kHz 1.0x)",
                 (unsigned)total_bytes, dur_s);

        s_is_playing = true;
        if (s_spk_dev) {
            esp_codec_dev_set_out_vol(s_spk_dev, s_volume);
            esp_codec_dev_set_out_mute(s_spk_dev, false);
        }

        size_t offset = 0;
        float smooth_speech = 0.0f;
        while (offset < total_bytes && !s_abort_playback && !s_receiving) {
            size_t chunk_bytes = total_bytes - offset;
            if (chunk_bytes > AUDIO_PLAY_MONO_BYTES) {
                chunk_bytes = AUDIO_PLAY_MONO_BYTES;
            }
            size_t mono_samples = chunk_bytes / 2;
            const int16_t *src = (const int16_t *)(s_tts_buf + offset);

            for (size_t i = 0; i < mono_samples; i++) {
                int16_t s = src[i];
                stereo_dma[2 * i]     = s;
                stereo_dma[2 * i + 1] = s;
            }

            /* Short-term 32 ms RMS with fast attack / smooth release for natural lip-sync */
            int raw_lvl = compute_pcm_level(src, mono_samples);
            float alpha = (raw_lvl > smooth_speech) ? 0.65f : 0.35f;
            smooth_speech = smooth_speech + alpha * ((float)raw_lvl - smooth_speech);
            int out_lvl = (int)(smooth_speech + 0.5f);
            if (out_lvl > 100) out_lvl = 100;
            if (out_lvl < 0) out_lvl = 0;

            atomic_store(&s_audio_level, out_lvl);
            atomic_store(&s_speech_level, out_lvl);

            if (s_spk_dev) {
                esp_codec_dev_write(s_spk_dev, stereo_dma, (int)(mono_samples * 4));
            }
            offset += chunk_bytes;
        }

        silence_speaker((uint8_t *)stereo_dma, AUDIO_SILENCE_STEREO_BYTES);
        atomic_store(&s_audio_level, 0);
        atomic_store(&s_speech_level, 0);

        bool was_aborted = s_abort_playback;
        if (xSemaphoreTake(s_buf_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (!s_receiving) {
                s_tts_len = 0;
            }
            s_abort_playback = false;
            xSemaphoreGive(s_buf_mutex);
        }

        s_is_playing = false;
        ESP_LOGI(TAG, "Playback complete & ES8311 muted (aborted=%d)", (int)was_aborted);

        if (!was_aborted && !s_receiving && s_done_cb) {
            s_done_cb(s_done_ctx);
        }
    }
}

/* ============================================================================
 * Persistent Core 1 PTT Recording Task (Records purely to 320 KB PSRAM buffer)
 * ========================================================================== */

static void capture_task(void *arg)
{
    (void)arg;
    int16_t *stereo_in = heap_caps_malloc(AUDIO_CAPTURE_STEREO_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!stereo_in) {
        stereo_in = malloc(AUDIO_CAPTURE_STEREO_BYTES);
    }
    int16_t *mono_tmp = heap_caps_malloc(AUDIO_CAPTURE_MONO_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mono_tmp) {
        mono_tmp = malloc(AUDIO_CAPTURE_MONO_BYTES);
    }
    if (!stereo_in || !mono_tmp) {
        ESP_LOGE(TAG, "Failed to allocate PTT capture scratch buffers");
        free(stereo_in);
        free(mono_tmp);
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        if (!s_capturing) {
            continue;
        }

        s_cap_busy = true;
        ESP_LOGI(TAG, "PTT local PSRAM recording started (max %u KB / 10s)",
                 (unsigned)(AUDIO_PTT_MAX_BYTES / 1024));

        while (s_capturing) {
            if (!s_mic_dev) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            int ret = esp_codec_dev_read(s_mic_dev, stereo_in, AUDIO_CAPTURE_STEREO_BYTES);
            if (ret != ESP_CODEC_DEV_OK) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }

            /* Extract Left channel (ES7210 MIC1) as 16 kHz mono s16le PCM */
            for (size_t i = 0; i < AUDIO_CAPTURE_MONO_SAMPLES; i++) {
                mono_tmp[i] = stereo_in[2 * i];
            }
            atomic_store(&s_audio_level, compute_pcm_level(mono_tmp, AUDIO_CAPTURE_MONO_SAMPLES));

            if (xSemaphoreTake(s_rec_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                size_t avail = AUDIO_PTT_MAX_BYTES - s_rec_len;
                size_t to_copy = (AUDIO_CAPTURE_MONO_BYTES <= avail)
                                     ? AUDIO_CAPTURE_MONO_BYTES
                                     : (avail & ~(size_t)1U);
                if (to_copy > 0) {
                    memcpy(s_rec_buf + s_rec_len, mono_tmp, to_copy);
                    s_rec_len += to_copy;
                }
                bool full = (s_rec_len >= AUDIO_PTT_MAX_BYTES);
                xSemaphoreGive(s_rec_mutex);
                if (full) {
                    ESP_LOGW(TAG, "PTT PSRAM buffer reached 10s cap (%u bytes)",
                             (unsigned)AUDIO_PTT_MAX_BYTES);
                    s_capturing = false;
                }
            }
        }

        atomic_store(&s_audio_level, 0);
        s_cap_busy = false;
        ESP_LOGI(TAG, "PTT local PSRAM recording stopped (%u bytes captured)", (unsigned)s_rec_len);
    }
}

/* ============================================================================
 * Public API
 * ========================================================================== */

esp_err_t audio_mgr_init(int initial_volume_percent)
{
    if (initial_volume_percent < 0) initial_volume_percent = 0;
    if (initial_volume_percent > 100) initial_volume_percent = 100;
    s_volume = initial_volume_percent;

    s_buf_mutex = xSemaphoreCreateMutex();
    s_rec_mutex = xSemaphoreCreateMutex();
    if (!s_buf_mutex || !s_rec_mutex) {
        return ESP_ERR_NO_MEM;
    }

    s_tts_buf = heap_caps_malloc(AUDIO_TTS_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rec_buf = heap_caps_malloc(AUDIO_PTT_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_tts_buf || !s_rec_buf) {
        ESP_LOGE(TAG, "Failed to allocate PSRAM audio buffers (TTS=%p, PTT=%p)", s_tts_buf, s_rec_buf);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = bsp_i2c_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bsp_i2c_init failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Lock shared ES8311/ES7210 I2S duplex bus to exact 16000 Hz, 16-bit, 2-channel STEREO */
    i2s_std_config_t i2s_cfg = {
        .clk_cfg = {
            .sample_rate_hz = HERMES_AUDIO_SAMPLE_RATE,
            .clk_src        = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple  = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws   = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din  = BSP_I2S_DSIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };
    i2s_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;

    err = bsp_audio_init(&i2s_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bsp_audio_init failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_codec_dev_sample_info_t stereo_fs = {
        .bits_per_sample = HERMES_AUDIO_BITS_PER_SAMPLE,
        .channel         = 2,
        .channel_mask    = 0,
        .sample_rate     = HERMES_AUDIO_SAMPLE_RATE,
        .mclk_multiple   = I2S_MCLK_MULTIPLE_256,
    };

    s_spk_dev = bsp_audio_codec_speaker_init();
    if (s_spk_dev) {
        if (esp_codec_dev_open(s_spk_dev, &stereo_fs) != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "ES8311 speaker open failed");
        } else {
            esp_codec_dev_set_out_vol(s_spk_dev, s_volume);
            esp_codec_dev_set_out_mute(s_spk_dev, true);
            ESP_LOGI(TAG, "ES8311 speaker locked: 16000 Hz 16-bit 2-ch STEREO (vol=%d%%)", s_volume);
        }
    } else {
        ESP_LOGW(TAG, "ES8311 speaker init returned NULL");
    }

    s_mic_dev = bsp_audio_codec_microphone_init();
    if (s_mic_dev) {
        esp_codec_dev_set_in_gain(s_mic_dev, 30.0f);
        if (esp_codec_dev_open(s_mic_dev, &stereo_fs) != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "ES7210 microphone open failed");
        } else {
            ESP_LOGI(TAG, "ES7210 microphone ready: 16000 Hz 16-bit 2-ch STEREO (gain=30 dB)");
        }
    } else {
        ESP_LOGW(TAG, "ES7210 microphone init returned NULL");
    }

    BaseType_t ok1 = xTaskCreatePinnedToCore(
        playback_task, "audio_play", 4096, NULL, AUDIO_PLAY_TASK_PRIO, &s_play_task, 1);
    BaseType_t ok2 = xTaskCreatePinnedToCore(
        capture_task, "audio_cap", 4096, NULL, AUDIO_CAP_TASK_PRIO, &s_cap_task, 1);
    if (ok1 != pdPASS || ok2 != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio tasks");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

void audio_mgr_set_playback_done_cb(audio_playback_done_cb_t cb, void *user_ctx)
{
    s_done_cb = cb;
    s_done_ctx = user_ctx;
}

esp_err_t audio_mgr_set_volume(int volume_percent)
{
    if (volume_percent < 0) volume_percent = 0;
    if (volume_percent > 100) volume_percent = 100;
    s_volume = volume_percent;

    if (s_spk_dev) {
        esp_codec_dev_set_out_vol(s_spk_dev, volume_percent);
    }
    return ESP_OK;
}

int audio_mgr_get_volume(void)
{
    return s_volume;
}

esp_err_t audio_mgr_start_ptt_record(void)
{
    if (!s_rec_buf || !s_rec_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_capturing) {
        return ESP_OK;
    }

    audio_mgr_stop_playback();

    if (xSemaphoreTake(s_rec_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_rec_len = 0;
        xSemaphoreGive(s_rec_mutex);
    }

    s_capturing = true;
    if (s_cap_task) {
        xTaskNotifyGive(s_cap_task);
    }
    return ESP_OK;
}

void audio_mgr_stop_ptt_record(const uint8_t **out_pcm, size_t *out_len)
{
    s_capturing = false;

    /* Wait cleanly for capture_task to finish its in-flight 64 ms I2S read */
    for (int i = 0; i < 40 && s_cap_busy; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    atomic_store(&s_audio_level, 0);

    size_t captured = 0;
    if (s_rec_mutex && xSemaphoreTake(s_rec_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        captured = s_rec_len & ~(size_t)1U;
        xSemaphoreGive(s_rec_mutex);
    }

    if (out_pcm) *out_pcm = s_rec_buf;
    if (out_len) *out_len = captured;
}

bool audio_mgr_is_capturing(void)
{
    return s_capturing || s_cap_busy;
}

void audio_mgr_stream_start(void)
{
    if (!s_buf_mutex) return;
    if (s_is_playing) {
        s_abort_playback = true;
        if (s_play_task) {
            xTaskNotifyGive(s_play_task);
        }
        for (int i = 0; i < 20 && s_is_playing; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    if (xSemaphoreTake(s_buf_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_tts_len = 0;
        s_receiving = true;
        s_ready_to_play = false;
        s_abort_playback = false;
        xSemaphoreGive(s_buf_mutex);
    }
}

esp_err_t audio_mgr_play_pcm(const uint8_t *pcm_data, size_t len)
{
    if (!s_tts_buf || !s_buf_mutex || !pcm_data || len < 2) {
        return ESP_ERR_INVALID_STATE;
    }

    len &= ~(size_t)1U;
    if (xSemaphoreTake(s_buf_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (!s_receiving) {
            s_tts_len = 0;
            s_receiving = true;
            s_ready_to_play = false;
        }
        size_t avail = AUDIO_TTS_MAX_BYTES - s_tts_len;
        size_t to_copy = (len <= avail) ? len : (avail & ~(size_t)1U);
        if (to_copy > 0) {
            memcpy(s_tts_buf + s_tts_len, pcm_data, to_copy);
            s_tts_len += to_copy;
        } else {
            ESP_LOGW(TAG, "1 MB PSRAM TTS buffer full; truncating tail (%u B)", (unsigned)len);
        }
        xSemaphoreGive(s_buf_mutex);
        return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}

void audio_mgr_stream_end(void)
{
    if (!s_buf_mutex) return;
    size_t buffered = 0;
    if (xSemaphoreTake(s_buf_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        buffered = s_tts_len;
        s_receiving = false;
        s_ready_to_play = (buffered > 0);
        xSemaphoreGive(s_buf_mutex);
    }
    ESP_LOGI(TAG, "Accumulated %u bytes in PSRAM; triggering playback", (unsigned)buffered);
    if (s_play_task) {
        xTaskNotifyGive(s_play_task);
    }
}

void audio_mgr_stop_playback(void)
{
    if (!s_is_playing && !s_receiving && s_tts_len == 0) {
        return;
    }
    s_abort_playback = true;
    if (s_play_task) {
        xTaskNotifyGive(s_play_task);
    }
}

bool audio_mgr_is_playing(void)
{
    return s_is_playing || s_receiving || s_ready_to_play;
}

int audio_mgr_get_level(void)
{
    return atomic_load(&s_audio_level);
}

int audio_mgr_get_speech_level(void)
{
    return s_is_playing ? atomic_load(&s_speech_level) : 0;
}
