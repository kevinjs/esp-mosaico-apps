// SPDX-License-Identifier: Apache-2.0

#include "app_audio_fft.h"

#include <math.h>
#include <string.h>

#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#define FFT_STALE_US 250000
#define FFT_PERIOD_MS 15
#define FFT_QUEUE_BYTES (APP_AUDIO_FFT_SIZE * 2 * 8)
#define FFT_PI 3.14159265358979f

static float s_re[APP_AUDIO_FFT_SIZE];
static float s_im[APP_AUDIO_FFT_SIZE];
static float s_window[APP_AUDIO_FFT_SIZE];
static float s_twiddle_re[APP_AUDIO_FFT_SIZE / 2];
static float s_twiddle_im[APP_AUDIO_FFT_SIZE / 2];
static int s_band_low[APP_AUDIO_BANDS];
static int s_band_high[APP_AUDIO_BANDS];
static int16_t s_scratch[APP_AUDIO_FFT_SIZE];

static float s_bands[APP_AUDIO_BANDS];
static volatile int64_t s_published_us;
static volatile uint32_t s_windows;
static StreamBufferHandle_t s_queue;
static bool s_initialized;

static void bit_reverse(void)
{
    const int count = APP_AUDIO_FFT_SIZE;
    for (int i = 1, j = 0; i < count; ++i) {
        int bit = count >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j |= bit;
        if (i < j) {
            const float re = s_re[i];
            const float im = s_im[i];
            s_re[i] = s_re[j];
            s_im[i] = s_im[j];
            s_re[j] = re;
            s_im[j] = im;
        }
    }
}

static void transform(void)
{
    const int count = APP_AUDIO_FFT_SIZE;
    bit_reverse();
    for (int length = 2; length <= count; length <<= 1) {
        const int half = length >> 1;
        const int stride = count / length;
        for (int base = 0; base < count; base += length) {
            for (int k = 0; k < half; ++k) {
                const float wr = s_twiddle_re[k * stride];
                const float wi = s_twiddle_im[k * stride];
                const int a = base + k;
                const int b = a + half;
                const float tr = s_re[b] * wr - s_im[b] * wi;
                const float ti = s_re[b] * wi + s_im[b] * wr;
                s_re[b] = s_re[a] - tr;
                s_im[b] = s_im[a] - ti;
                s_re[a] += tr;
                s_im[a] += ti;
            }
        }
    }
}

static void build_bands(const int16_t *samples)
{
    const int count = APP_AUDIO_FFT_SIZE;
    for (int i = 0; i < count; ++i) {
        s_re[i] = (float)samples[i] * s_window[i];
        s_im[i] = 0.0f;
    }
    transform();
    /* Normalise to full-scale amplitude, then undo the Hann coherent gain (0.5)
     * so the window does not hide 6 dB. Without the 1/32768 the magnitudes stay
     * in int16 units, every band reads far above the -6 dB ceiling and the whole
     * spectrum saturates at 1.0. */
    const float scale = 4.0f / ((float)count * 32768.0f);
    for (int band = 0; band < APP_AUDIO_BANDS; ++band) {
        float peak = 0.0f;
        for (int bin = s_band_low[band]; bin < s_band_high[band]; ++bin) {
            const float re = s_re[bin];
            const float im = s_im[bin];
            const float magnitude = sqrtf(re * re + im * im) * scale;
            peak = magnitude > peak ? magnitude : peak;
        }
        /* Fleet calibration: a -50..-6 dB window with a gamma curve keeps quiet
         * passages visible without pinning loud ones to the top. */
        const float db = 20.0f * log10f(peak + 1e-7f);
        float value = (db + 50.0f) / 44.0f;
        value = value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
        s_bands[band] = value;
    }
    s_published_us = esp_timer_get_time();
    ++s_windows;
}

/* Log-spaced bands from 40 Hz to 0.45 fs. The edges are stored as bin indices,
 * so a source that runs at 44.1 kHz needs its own table: reusing the 48 kHz one
 * shifts every band by 8% and clips the top of the spectrum. */
static void build_band_table(int sample_rate)
{
    const int count = APP_AUDIO_FFT_SIZE;
    const float bin_hz = (float)sample_rate / (float)count;
    const float low_hz = 40.0f;
    const float high_hz = 0.45f * (float)sample_rate;
    float edge = low_hz;
    for (int band = 0; band < APP_AUDIO_BANDS; ++band) {
        const float next = low_hz * powf(high_hz / low_hz, (float)(band + 1) / APP_AUDIO_BANDS);
        int low = (int)floorf(edge / bin_hz);
        int high = (int)ceilf(next / bin_hz);
        low = low < 1 ? 1 : (low > count / 2 - 1 ? count / 2 - 1 : low);
        high = high <= low ? low + 1 : high;
        high = high > count / 2 ? count / 2 : high;
        s_band_low[band] = low;
        s_band_high[band] = high;
        edge = next;
    }
}

void app_audio_fft_set_rate(int sample_rate)
{
    if (!s_initialized || sample_rate < 8000 || sample_rate > 96000) {
        return;
    }
    build_band_table(sample_rate);
}

esp_err_t app_audio_fft_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    const int count = APP_AUDIO_FFT_SIZE;
    for (int i = 0; i < count / 2; ++i) {
        const float angle = 2.0f * FFT_PI * (float)i / (float)count;
        s_twiddle_re[i] = cosf(angle);
        s_twiddle_im[i] = -sinf(angle);
    }
    for (int i = 0; i < count; ++i) {
        const float position = 2.0f * FFT_PI * (float)i / (float)(count - 1);
        s_window[i] = 0.5f - 0.5f * cosf(position);
    }
    /* Matches the rate the codec is opened at by app_audio_start(). */
    build_band_table(48000);
    s_queue = xStreamBufferCreate(FFT_QUEUE_BYTES, APP_AUDIO_FFT_SIZE * 2);
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }
    s_initialized = true;
    return ESP_OK;
}

void app_audio_fft_push(const int16_t *samples, int count)
{
    if (!s_initialized || !samples || count <= 0) {
        return;
    }
    /* Sampled right before the DMA write, so visuals track what is audible. */
    (void)xStreamBufferSend(s_queue, samples, (size_t)count * sizeof(int16_t), 0);
}

void app_audio_fft_task(void *arg)
{
    (void)arg;
    const size_t window_bytes = APP_AUDIO_FFT_SIZE * sizeof(int16_t);
    for (;;) {
        /* Drop backlog instead of replaying it: a starved render task must not
         * make the visuals lag behind the speaker. */
        while (xStreamBufferBytesAvailable(s_queue) > window_bytes) {
            (void)xStreamBufferReceive(s_queue, s_scratch, window_bytes, 0);
        }
        if (xStreamBufferReceive(s_queue, s_scratch, window_bytes, portMAX_DELAY) ==
            window_bytes) {
            build_bands(s_scratch);
            vTaskDelay(pdMS_TO_TICKS(FFT_PERIOD_MS));
        }
    }
}

bool app_audio_fft_read(float *out, int count)
{
    if (!out || count <= 0 || !s_initialized) {
        return false;
    }
    const int64_t now = esp_timer_get_time();
    if (now - s_published_us > FFT_STALE_US) {
        return false;
    }
    const int limit = count < APP_AUDIO_BANDS ? count : APP_AUDIO_BANDS;
    for (int i = 0; i < limit; ++i) {
        out[i] = s_bands[i];
    }
    return true;
}

uint32_t app_audio_fft_windows(void)
{
    return s_windows;
}
