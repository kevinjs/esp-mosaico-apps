// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_rhythm_model.h"
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Fills up to APP_RHYTHM_BANDS normalized band energies.
 * Returns false when the producer has no fresh audio for this frame. */
typedef bool (*app_rhythm_spectrum_fn)(float *out, int count, void *ctx);

typedef struct app_rhythm *app_rhythm_handle_t;

/** Observable state for the composition root and diagnostics. */
typedef struct {
    uint32_t bounces;
    float ball_x;
    float ball_y;
    float energy; /*!< Peak band amplitude of the last frame, 0..1 */
    uint32_t needle_bands; /*!< Canvas dirty rects issued for the needle fan */
    uint32_t ball_bands;   /*!< Canvas dirty rects issued for the ball */
    esp_gsp_err_t last_error;
} app_rhythm_snapshot_t;

/** Draws the bowl on the active scene and starts its 20 ms render tick.
 * The scene must provide a full-size Canvas image bound as "field".
 * spectrum and spectrum_ctx are retained for the lifetime of the handle. */
esp_gsp_err_t app_rhythm_create(esp_gsp_handle_t ui, app_rhythm_spectrum_fn spectrum,
                                void *spectrum_ctx, app_rhythm_handle_t *out_handle);

/** Copies the current snapshot; safe from any task. */
esp_gsp_err_t app_rhythm_read(app_rhythm_handle_t handle, app_rhythm_snapshot_t *out);

/** Stops the tick and the Canvas producer, then frees the handle. */
esp_gsp_err_t app_rhythm_destroy(app_rhythm_handle_t *handle);

#ifdef __cplusplus
}
#endif
