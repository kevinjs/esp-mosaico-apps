// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Spectrum bands and needle count. The ball field owns its own copy so the
 * audio producer and the renderer can change rate independently. */
#define APP_RHYTHM_BANDS 48

/** Canvas placeholder in device pixels; the scene authors the same size. The
 * field covers the whole panel: there is no label strip. */
#define APP_RHYTHM_FIELD_W 480
#define APP_RHYTHM_FIELD_H 480

/** Bowl geometry in canvas coordinates (y grows downward). The ball rolls inside
 * the solid circle; the needle corona sits outside the rim so the two never
 * overlap. CY - BOWL_R = 35 above and CY + NEEDLE_MAX_R = 472 below, both inside
 * the 480 px canvas. The fan spans 60 degrees. */
#define APP_RHYTHM_CX 240.0f
#define APP_RHYTHM_CY 240.0f
#define APP_RHYTHM_BOWL_R 205.0f
#define APP_RHYTHM_BALL_R 16.0f
#define APP_RHYTHM_NEEDLE_BASE_R 207.0f
#define APP_RHYTHM_NEEDLE_MIN_R 213.0f
#define APP_RHYTHM_NEEDLE_MAX_R 232.0f
#define APP_RHYTHM_ANGLE_MIN 60.0f
#define APP_RHYTHM_ANGLE_MAX 120.0f

/** Immutable input for one model step: normalized 0..1 band energies. */
typedef struct {
    const float *bands;
    int count;
    /** False when the producer has no recent audio: the bowl relaxes. */
    bool active;
} app_rhythm_spectrum_t;

/** Model state. Callers own storage; no allocation, no locks, no globals. */
typedef struct {
    float amp[APP_RHYTHM_BANDS];    /*!< Smoothed band amplitude, 0..1 */
    float radius[APP_RHYTHM_BANDS]; /*!< Needle tip radius at each band */
    float ball_x;
    float ball_y;
    float ball_vx;
    float ball_vy;
    uint32_t bounces;
    float energy; /*!< Peak amplitude of the last step, 0..1 */
    bool primed;  /*!< False until the first spectrum arrives */
} app_rhythm_model_t;

/** Resets the bowl to rest with the ball dropped above its lowest point. */
void app_rhythm_model_init(app_rhythm_model_t *model);

/** Angle in degrees of one needle, from the right side toward the left. */
float app_rhythm_needle_angle(int index);

/** Interpolated bowl radius at a screen angle (degrees, y down). */
float app_rhythm_model_radius_at(const app_rhythm_model_t *model, float angle_deg);

/** Applies band energies: gamma, adaptive gain, attack/release, slope limit. */
void app_rhythm_model_set_spectrum(app_rhythm_model_t *model,
                                   const app_rhythm_spectrum_t *spectrum);

/** Advances gravity, wall and bowl collisions by dt seconds (clamped 1..100 ms). */
void app_rhythm_model_step(app_rhythm_model_t *model, float dt);

#ifdef __cplusplus
}
#endif
