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
    bool output_open;
} app_audio_status_t;

/** Starts the built-in synth, the PCM ring and the codec output.
 * Idempotent; returns ESP_OK when the pipeline is already running. */
esp_err_t app_audio_start(void);

/** Copies the latest band energies; matches app_rhythm_spectrum_fn.
 * Returns false when the newest window is older than 250 ms. */
bool app_audio_spectrum(float *out, int count, void *ctx);

/** Copies pipeline counters; safe from any task. */
esp_err_t app_audio_status(app_audio_status_t *out);

#ifdef __cplusplus
}
#endif
