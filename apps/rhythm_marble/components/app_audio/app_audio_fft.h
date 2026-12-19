// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_audio.h"

/* Private contract between the PCM feed task and the spectrum task. */

#define APP_AUDIO_FFT_SIZE 512

/** Creates the window, twiddle and band tables. Safe to call twice. */
esp_err_t app_audio_fft_init(void);

/** Rebuilds the band edges for a new source sample rate.
 * Called from the feed task after the codec reopens; a window computed during
 * the swap may use mixed edges, which is invisible at 15 ms per window. */
void app_audio_fft_set_rate(int sample_rate);

/** Copies mono samples into the spectrum queue without blocking. */
void app_audio_fft_push(const int16_t *samples, int count);

/** Waits for the next window, computes bands and publishes them.
 * Runs until the task is deleted; never returns. */
void app_audio_fft_task(void *arg);

/** Copies the newest published bands; false when they are stale. */
bool app_audio_fft_read(float *out, int count);

/** Number of published windows; used for diagnostics. */
uint32_t app_audio_fft_windows(void);
