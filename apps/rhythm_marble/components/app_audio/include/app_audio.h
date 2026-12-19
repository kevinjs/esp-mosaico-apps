// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Bands published to the renderer. Matches APP_RHYTHM_BANDS. */
#define APP_AUDIO_BANDS 48

/** Pipeline state for the composition root and diagnostics. */
typedef struct {
    uint32_t blocks;      /*!< Stereo blocks written to the codec */
    uint32_t underruns;   /*!< Times the feed task found the ring empty */
    uint32_t windows;     /*!< Spectrum windows computed */
    uint32_t rate;        /*!< Sample rate the codec is open at */
    bool output_open;
    bool bt_active;       /*!< A phone owns the PCM ring */
} app_audio_status_t;

/** Starts the PCM ring, the codec output (muted) and the spectrum task.
 * There is no built-in source: the device stays silent until a phone streams.
 * Idempotent; returns ESP_OK when the pipeline is already running. */
esp_err_t app_audio_start(void);

/** Hands the output to the Bluetooth source at `sample_rate`.
 * The phone's rate is resampled onto the codec's fixed output rate, so the
 * DAC is never reconfigured mid-session.
 * Safe from the BT callback task. */
void app_audio_bt_stream(uint32_t sample_rate);

/** Queues interleaved stereo PCM from the Bluetooth decoder.
 * Downmixes to the mono path the spectrum and the codec share, then resamples
 * to the codec rate; never blocks. */
void app_audio_bt_push(const int16_t *stereo, int frames);

/** Applies the stream parameters the phone announced.
 * The phone sends its configuration after the stream starts; the resampler
 * restarts at the new ratio and the stale tail is dropped. */
void app_audio_bt_rate(uint32_t sample_rate);

/** Applies a volume pushed by the phone, as percent, while it owns the output.
 * Capped well below full scale: the speaker distorts long before the codec's
 * maximum, and the phone's own slider sits at 100% by default. */
void app_audio_bt_volume(uint8_t percent);

/** Marks the Bluetooth stream gone and silences the output until the next
 * phone stream fills the ring again. */
void app_audio_bt_stop(void);

/** True while a phone owns the PCM ring (even if paused). */
bool app_audio_bt_active(void);

/** Sets the codec volume in percent, from any source.
 *
 * A pinned level survives a new phone stream; without one the Bluetooth
 * stream uses its own default. */
void app_audio_set_output_volume(uint8_t percent);

/** Current codec volume in percent. */
uint8_t app_audio_output_volume(void);

/** Copies the latest band energies; matches app_rhythm_spectrum_fn.
 * Returns false when the newest window is older than 250 ms. */
bool app_audio_spectrum(float *out, int count, void *ctx);

/** Copies pipeline counters; safe from any task. */
esp_err_t app_audio_status(app_audio_status_t *out);

#ifdef __cplusplus
}
#endif
