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

/** Bowl geometry in canvas coordinates (y grows downward). The rim circle is the
 * play area's boundary, drawn as a closed ring all the way round, and the ball stays
 * inside its inner edge. The needles hang from a rail a few pixels inside it and
 * span 60 degrees at the bottom.
 * CY +/- BOWL_R = 12..468, inside the 480 px canvas. */
#define APP_RHYTHM_CX 240.0f
#define APP_RHYTHM_CY 240.0f
#define APP_RHYTHM_BOWL_R 228.0f
#define APP_RHYTHM_BALL_R 16.0f
/** The needle layer floats above the ring. Tails sit `NEEDLE_GAP` inside the rim
 * stroke on a rail ring drawn all the way round, and every needle keeps
 * `NEEDLE_REST_LEN` of visible length, so the comb and the ball it carries are one
 * layer resting on the rim instead of teeth cut into it. The ball rides the rail,
 * not the rim: without that the layer's ends would be radial walls and a ball
 * rolling along the ring could never get into the fan. */
#define APP_RHYTHM_NEEDLE_GAP 9.0f
#define APP_RHYTHM_NEEDLE_REST_LEN 2.0f
/** Tip radius of a fully lit band. */
#define APP_RHYTHM_NEEDLE_PEAK_R 192.0f
/** The rail the needles stand on: a full circle inside the rim, drawn thicker and
 * brighter than the rim because it is the surface that catches the ball, so it is
 * the one the player has to be able to see. */
#define APP_RHYTHM_NEEDLE_BASE_R (APP_RHYTHM_BOWL_R - APP_RHYTHM_NEEDLE_GAP)
/** Tip radius of a band at rest. */
#define APP_RHYTHM_NEEDLE_REST_R (APP_RHYTHM_NEEDLE_BASE_R - APP_RHYTHM_NEEDLE_REST_LEN)
/** Half width of the drawn needle capsule. */
#define APP_RHYTHM_NEEDLE_HALF_W 1.6f
/** Half width of the rail stroke. It is thicker than the rim because the rail, not
 * the rim, is the surface the ball bounces off: the thick inner ring is what tells
 * the player where a catch happens. The ball's limit is measured from the rail's
 * inner edge, so a thicker rail moves the play surface rather than hiding it. */
#define APP_RHYTHM_RAIL_HALF_W 3.0f
/** Half width of the rim arc stroke. */
#define APP_RHYTHM_ARC_HALF_W 1.6f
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
    float tip_min;                  /*!< Deepest tip radius, the collision gate */
    float wall_amp;                 /*!< Largest inward amp step since the last
                                     *   physics step; drives the wall speed */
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

/** Interpolated needle tip radius at a screen angle (degrees, y down). */
float app_rhythm_model_radius_at(const app_rhythm_model_t *model, float angle_deg);

/** Applies band energies: gamma, adaptive gain, attack/release, slope limit. */
void app_rhythm_model_set_spectrum(app_rhythm_model_t *model,
                                   const app_rhythm_spectrum_t *spectrum);

/** Advances gravity and the collisions (the rim circle plus every drawn needle
 * capsule) by dt seconds, clamped to 1..100 ms. */
void app_rhythm_model_step(app_rhythm_model_t *model, float dt);

#ifdef __cplusplus
}
#endif
