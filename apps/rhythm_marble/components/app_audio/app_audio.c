// SPDX-License-Identifier: Apache-2.0

#include "app_audio.h"

#include <math.h>
#include <string.h>

#include "app_audio_fft.h"
#include "bsp/esp_mosaico.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "app.audio";

#define AUDIO_RATE 48000
#define AUDIO_CHANNELS 2
#define AUDIO_BLOCK_FRAMES 512
#define AUDIO_BLOCK_BYTES (AUDIO_BLOCK_FRAMES * (int)sizeof(int16_t))
/* Decoded/queued PCM lives in PSRAM; only the staging block handed to the
 * codec is internal, because I2S DMA cannot read PSRAM. */
#define AUDIO_RING_BYTES (192 * 1024)
#define AUDIO_RING_FALLBACK_BYTES (32 * 1024)
#define AUDIO_PREFILL_BYTES (48 * 1024)
#define AUDIO_RECEIVE_TIMEOUT_MS 50
#define AUDIO_VOLUME 30
#define AUDIO_TWO_PI 6.28318530717959f

/* 120 BPM, 16th notes: one step is 6000 frames at 48 kHz. */
#define SYNTH_STEP_FRAMES 6000
#define SYNTH_STEP_COUNT 16

static const uint8_t s_bass_pattern[SYNTH_STEP_COUNT] = {
    45, 45, 52, 45, 48, 48, 55, 48, 45, 45, 52, 45, 43, 43, 50, 43,
};
static const uint8_t s_lead_pattern[SYNTH_STEP_COUNT] = {
    69, 72, 76, 79, 72, 76, 79, 84, 69, 72, 76, 79, 67, 71, 74, 79,
};

static esp_codec_dev_handle_t s_speaker;
static StreamBufferHandle_t s_ring;
static size_t s_prefill_bytes = AUDIO_PREFILL_BYTES;
static app_audio_status_t s_status;
static bool s_started;

static uint32_t s_step_index;
static uint32_t s_step_position;
static float s_bass_phase;
static float s_lead_phase;
static float s_kick_phase;
static float s_bass_hz;
static float s_lead_hz;
static float s_bass_env;
static float s_lead_env;
static float s_kick_env;
static float s_hat_env;
static uint32_t s_rng = 0x12345678u;

static float note_hz(uint8_t midi)
{
    return 440.0f * powf(2.0f, ((float)midi - 69.0f) / 12.0f);
}

static float noise_sample(void)
{
    s_rng = s_rng * 1664525u + 1013904223u;
    return (float)(s_rng >> 9) / 8388608.0f - 1.0f;
}

static void synth_start_step(void)
{
    const uint32_t index = s_step_index % SYNTH_STEP_COUNT;
    s_bass_hz = note_hz(s_bass_pattern[index]);
    s_lead_hz = note_hz(s_lead_pattern[index]);
    s_bass_env = 1.0f;
    s_lead_env = 1.0f;
    if ((index & 3u) == 0u) {
        s_kick_env = 1.0f;
        s_kick_phase = 0.0f;
    }
    if ((index & 1u) != 0u) {
        s_hat_env = 1.0f;
    }
}

static int16_t synth_sample(void)
{
    if (s_step_position == 0u) {
        synth_start_step();
    }
    s_bass_phase += s_bass_hz / (float)AUDIO_RATE;
    if (s_bass_phase >= 1.0f) {
        s_bass_phase -= 1.0f;
    }
    s_lead_phase += s_lead_hz / (float)AUDIO_RATE;
    if (s_lead_phase >= 1.0f) {
        s_lead_phase -= 1.0f;
    }
    const float square = s_bass_phase < 0.5f ? 1.0f : -1.0f;
    const float triangle = 4.0f * fabsf(s_lead_phase - 0.5f) - 1.0f;
    float mix = 0.34f * square * s_bass_env + 0.16f * triangle * s_lead_env;
    if (s_kick_env > 0.002f) {
        s_kick_phase += (55.0f + 110.0f * s_kick_env) / (float)AUDIO_RATE;
        if (s_kick_phase >= 1.0f) {
            s_kick_phase -= 1.0f;
        }
        mix += 0.60f * s_kick_env * sinf(AUDIO_TWO_PI * s_kick_phase);
        s_kick_env *= 0.99955f;
    }
    if (s_hat_env > 0.002f) {
        mix += 0.10f * s_hat_env * noise_sample();
        s_hat_env *= 0.9992f;
    }
    s_bass_env *= 0.9996f;
    s_lead_env *= 0.9997f;
    if (++s_step_position >= SYNTH_STEP_FRAMES) {
        s_step_position = 0;
        ++s_step_index;
    }
    return (int16_t)(tanhf(mix * 1.1f) * 26000.0f);
}

static StreamBufferHandle_t create_ring(void)
{
    /* The block trigger keeps every receive a whole 16-bit-aligned block, so a
     * short read can never leave the PCM stream on an odd byte offset. */
    StreamBufferHandle_t ring =
        xStreamBufferCreateWithCaps(AUDIO_RING_BYTES, AUDIO_BLOCK_BYTES, MALLOC_CAP_SPIRAM);
    if (ring) {
        s_prefill_bytes = AUDIO_PREFILL_BYTES;
        return ring;
    }
    ESP_LOGW(TAG, "PSRAM ring unavailable; falling back to internal RAM");
    ring = xStreamBufferCreate(AUDIO_RING_FALLBACK_BYTES, AUDIO_BLOCK_BYTES);
    if (ring) {
        /* The prefill must fit the smaller ring or the output never unmutes. */
        s_prefill_bytes = AUDIO_RING_FALLBACK_BYTES / 2;
    }
    return ring;
}

static void synth_task(void *arg)
{
    (void)arg;
    int16_t block[AUDIO_BLOCK_FRAMES];
    for (;;) {
        for (int i = 0; i < AUDIO_BLOCK_FRAMES; ++i) {
            block[i] = synth_sample();
        }
        /* A full ring paces the synth; it never drops samples. */
        (void)xStreamBufferSend(s_ring, block, sizeof(block), portMAX_DELAY);
    }
}

static void feed_task(void *arg)
{
    (void)arg;
    int16_t mono[AUDIO_BLOCK_FRAMES];
    int16_t stereo[AUDIO_BLOCK_FRAMES * AUDIO_CHANNELS];
    bool unmuted = false;
    for (;;) {
        if (!unmuted) {
            const size_t queued = xStreamBufferBytesAvailable(s_ring);
            if (queued < s_prefill_bytes) {
                /* Never start the DAC on a half-empty ring: the first stall is
                 * an audible dropout, not just a dropped frame. */
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            (void)esp_codec_dev_set_out_vol(s_speaker, AUDIO_VOLUME);
            unmuted = true;
            ESP_LOGI(TAG, "prefill %u B; output on", (unsigned)queued);
        }
        const size_t received = xStreamBufferReceive(s_ring, mono, sizeof(mono),
                                                    pdMS_TO_TICKS(AUDIO_RECEIVE_TIMEOUT_MS));
        if (received < sizeof(int16_t)) {
            /* Unreachable while the synth keeps up: the trigger level hands over
             * whole blocks, so this only fires when the ring ran dry. */
            ++s_status.underruns;
            continue;
        }
        const int frames = (int)(received / sizeof(int16_t));
        /* Spectrum sampling belongs here: this is the block about to reach the
         * I2S DMA, so the visuals track what the listener hears. */
        app_audio_fft_push(mono, frames);
        for (int i = 0; i < frames; ++i) {
            stereo[i * 2] = mono[i];
            stereo[i * 2 + 1] = mono[i];
        }
        if (esp_codec_dev_write(s_speaker, stereo, frames * (int)sizeof(int16_t) * AUDIO_CHANNELS) ==
            ESP_CODEC_DEV_OK) {
            ++s_status.blocks;
        } else {
            ++s_status.underruns;
        }
    }
}

esp_err_t app_audio_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(app_audio_fft_init(), TAG, "spectrum table init failed");
    s_speaker = bsp_audio_codec_speaker_init();
    ESP_RETURN_ON_FALSE(s_speaker != NULL, ESP_FAIL, TAG, "speaker codec unavailable");
    esp_codec_dev_sample_info_t info = {
        .sample_rate = AUDIO_RATE,
        .bits_per_sample = 16,
        .channel = AUDIO_CHANNELS,
    };
    /* Open silent: the first DMA block may still hold uninitialised samples. */
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_speaker, &info) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG,
                        "speaker open failed");
    (void)esp_codec_dev_set_out_vol(s_speaker, 0);
    s_status.output_open = true;

    s_ring = create_ring();
    ESP_RETURN_ON_FALSE(s_ring != NULL, ESP_ERR_NO_MEM, TAG, "PCM ring allocation failed");

    if (xTaskCreatePinnedToCore(synth_task, "audio.synth", 4096, NULL, 3, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    /* 3 KB of staging buffers live on this stack before the codec call chain. */
    if (xTaskCreatePinnedToCore(feed_task, "audio.feed", 6144, NULL, 7, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(app_audio_fft_task, "audio.spec", 4096, NULL, 4, NULL, 1) !=
        pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    ESP_LOGI(TAG, "%d Hz stereo, prefill %u B, synth 120 BPM", AUDIO_RATE,
             (unsigned)s_prefill_bytes);
    return ESP_OK;
}

bool app_audio_spectrum(float *out, int count, void *ctx)
{
    (void)ctx;
    return app_audio_fft_read(out, count);
}

esp_err_t app_audio_status(app_audio_status_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = s_status;
    out->windows = app_audio_fft_windows();
    return ESP_OK;
}
