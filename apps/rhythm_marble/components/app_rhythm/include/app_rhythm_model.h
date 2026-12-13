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

/** Bowl geometry in canvas coordinates (y grows downward). The rim circle is both
 * the collision surface and the stationary arc the needles hang from: the ball
 * rolls inside it and the needles reach from the rim toward the centre, so the
 * rim itself never moves with the music. CY +/- BOWL_R = 35..445, inside the
 * 480 px canvas. The fan spans 60 degrees. */
#define APP_RHYTHM_CX 240.0f
#define APP_RHYTHM_CY 240.0f
#define APP_RHYTHM_BOWL_R 205.0f
#define APP_RHYTHM_BALL_R 16.0f
/** The needle layer floats above the arc. Tails sit `NEEDLE_GAP` inside the rim
 * stroke and every needle keeps `NEEDLE_REST_LEN` of visible length, so even a
 * silent band is drawn as a short stroke with a dark band under it: the comb and
 * the ball it carries read as one layer resting on the arc rather than as teeth
 * cut into it. */
#define APP_RHYTHM_NEEDLE_GAP 7.0f
#define APP_RHYTHM_NEEDLE_REST_LEN 3.0f
/** Tip radius of a fully lit band at the middle of the fan. */
#define APP_RHYTHM_NEEDLE_PEAK_R 175.0f
/** Tip radius at rest in the middle of the fan: the base the tips start from. */
#define APP_RHYTHM_NEEDLE_REST_R \
    (APP_RHYTHM_BOWL_R - APP_RHYTHM_NEEDLE_GAP - APP_RHYTHM_NEEDLE_REST_LEN)
/** Needles at each end of the fan blend back into the arc across this many
 * needles. Without the taper the end needles stand as radial walls a few degrees
 * outside the fan, and a ball rolling along the arc rattles against their sides in
 * a spot where nothing is drawn under it. */
#define APP_RHYTHM_NEEDLE_TAPER 6
/** Half width of the drawn needle capsule. The renderer draws it and the model
 * adds it to the ball radius, so the ball stops on the needle's visible end
 * instead of stopping one half-width short of it. */
#define APP_RHYTHM_NEEDLE_HALF_W 1.6f
/** Half width of the rim arc stroke. The ball rolls on its inner edge, so the
 * rim limit has to subtract it or the ball sinks 1.6 px into the arc. */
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

/** 0..1 blend of one needle into the arc, 1 in the middle of the fan and 0 at
 * its two ends. Both the drawing and the collision scale the layer offset by it. */
float app_rhythm_needle_taper(int index);

/** Radius of one needle's tail: the rim minus the tapered floating offset. The
 * renderer draws from here and the model collides from here. */
float app_rhythm_needle_base_r(int index);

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
