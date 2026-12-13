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

/** Canvas placeholder in device pixels; the scene authors the same size. */
#define APP_RHYTHM_FIELD_W 480
#define APP_RHYTHM_FIELD_H 400

/** Bowl geometry in canvas coordinates (y grows downward). The needle fan is
 * drawn on the lower arc; the ball bounces inside the whole circle. The circle
 * must fit the field: CY - BOWL_R = 14 above, and CY + BOWL_R + NEEDLE_MAX = 392
 * below, so the longest needle still lands inside the 400 px canvas. */
#define APP_RHYTHM_CX 240.0f
#define APP_RHYTHM_CY 184.0f
#define APP_RHYTHM_BOWL_R 170.0f
#define APP_RHYTHM_BALL_R 14.0f
#define APP_RHYTHM_NEEDLE_MAX 38.0f
#define APP_RHYTHM_ANGLE_MIN 28.0f
#define APP_RHYTHM_ANGLE_MAX 152.0f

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
    float radius[APP_RHYTHM_BANDS]; /*!< Bowl radius at each needle */
    float ball_x;
    float ball_y;
    float ball_vx;
    float ball_vy;
    uint32_t bounces;
    float gain;      /*!< Adaptive normalizer tracking the loudest band */
    float energy;    /*!< Peak amplitude of the last step, 0..1 */
    bool primed;     /*!< False until the first spectrum arrives */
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
