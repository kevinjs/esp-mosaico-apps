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
 * span 60 degrees around the fan's centre, which starts at the bottom of the panel
 * and follows the device from there.
 *
 * The bowl is centred on the panel and inscribed in it: CY +/- BOWL_R = 12..468,
 * inside the round cell's 480 px. The player page has its own controls inside the
 * same rings, so the game page keeps the full-size bowl it had before the player
 * existed. */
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
#define APP_RHYTHM_NEEDLE_GAP 7.0f
#define APP_RHYTHM_NEEDLE_REST_LEN 5.0f
/** Tip radius of a fully lit band. The stroke between rest and peak is 30 px, chosen
 * by measurement rather than by eye: 48 px (peak 168) makes the fan's dirty rectangle
 * 40 rows taller and the field settles at 33 fps, and the step from 30 to 36 px is
 * where that frame is lost (39.5 fps -> 33.4), so 30 px is the longest travel that
 * still fits the budget. A beat moves the tips six times their rest length, so the
 * comb's motion is still the loudest thing in the field after the arc itself. */
#define APP_RHYTHM_NEEDLE_PEAK_R 186.0f
/** The rail the needles stand on: a full circle inside the rim, drawn at background
 * weight. It is a bed, not a light source: what the player has to read is which
 * stretch of the rim is live, so a lit rail would only compete with that. */
#define APP_RHYTHM_NEEDLE_BASE_R (APP_RHYTHM_BOWL_R - APP_RHYTHM_NEEDLE_GAP)
/** Tip radius of a band at rest. */
#define APP_RHYTHM_NEEDLE_REST_R (APP_RHYTHM_NEEDLE_BASE_R - APP_RHYTHM_NEEDLE_REST_LEN)
/** Half width of the drawn needle capsule, shared with the rail: the rail's stroke
 * and the needle bases are then the same circle, and the ball's limit is derived
 * from it so the ball's surface is exactly tangent to the bases it rolls on. */
#define APP_RHYTHM_NEEDLE_HALF_W 1.6f
/** Half width of the rim's base track: the full circle the reflection arc can move
 * over. Drawn dim, because its job is to show the arc's range, not to compete with
 * the arc itself. */
#define APP_RHYTHM_ARC_HALF_W 1.6f
/** Half width of the live stretch of the rim. A catch only counts inside the fan, so
 * that stretch is the one bright thing in the field and it is drawn heavier than the
 * track it sits on. */
#define APP_RHYTHM_ARC_ACTIVE_HALF_W 2.8f
/** Reach of the soft halo around the live stretch, measured inward and outward
 * from the rim: the core fades over these distances so the arc reads as glowing
 * rather than as a wider stroke. The halo ends with the arc at the fan's own ends,
 * on the same straight radial cut.
 *
 * The two reaches differ because the outward one is bounded by the dirty rectangle
 * that carries the fan. The draw callback only paints inside the clip it is handed,
 * so any ink that reaches past that rectangle is drawn by the wider clips and not
 * by the tighter ones: the ball's own box crossing the rim left a bright patch of
 * glow, and the orange rim blended into it, at every frame the ball passed. Inward
 * the glow has room to fade over 7 px; outward it stops at 231.5, a hair inside the
 * 232 the fan's rectangle reaches. */
#define APP_RHYTHM_ARC_GLOW_IN 7.0f
#define APP_RHYTHM_ARC_GLOW_OUT 3.0f
#define APP_RHYTHM_ANGLE_MIN 60.0f
#define APP_RHYTHM_ANGLE_MAX 120.0f
/** Where the fan starts, and how long it takes to follow the device. The panel's
 * bottom is 90 degrees; the lag hides accelerometer noise without feeling heavy, and
 * it is a first-order filter, so a steady tilt settles with no overshoot. */
#define APP_RHYTHM_ARC_CENTER_DEG 90.0f
#define APP_RHYTHM_ARC_TAU_S 0.12f
/** Half width of the arc's sweet zone around its centre, in degrees. Catches in
 * this stretch return more bounce and light the ripple gold. */
#define APP_RHYTHM_SWEET_HALF_DEG 10.0f
/** Consecutive sweet-zone catches: the first one counts like any other catch, and
 * every further sweet catch in the same run adds this many points instead of one. */
#define APP_RHYTHM_SWEET_BONUS 3
/** Catches in a row before the combo bounce bonus and arc warmth stop growing. */
#define APP_RHYTHM_COMBO_MAX 10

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
    float arc_deg;                  /*!< Centre of the fan, screen degrees */
    float ball_x;
    float ball_y;
    float ball_vx;
    float ball_vy;
    uint32_t bounces;
    float tip_v[APP_RHYTHM_BANDS];      /*!< Radial tip speed px/s from the last step */
    float prev_radius[APP_RHYTHM_BANDS]; /*!< Tip radius at the previous step */
    float energy; /*!< Peak amplitude of the last step, 0..1 */
    float flash;  /*!< 1 right after a catch, decaying to 0; the arc's own pulse */
    int combo;          /*!< Consecutive catches on the needle arc; non-arc contacts reset it */
    int sweet_streak;   /*!< Sweet-zone catches in a row; broken by any other contact */
    /* One-shot catch report for the renderer, cleared at the start of every step.
     * `hit_x/hit_y` is the needle tip that was struck, in field coordinates. */
    bool hit;
    bool sweet;       /*!< The last catch landed in the sweet zone */
    float hit_x;
    float hit_y;
    float hit_power;  /*!< 0..1, how loud, fast and sweet the catch was */
    int gain;         /*!< Points this step's catch added to the combo (0 if none) */
    /* One-shot break report: a non-arc contact reset the combo this step. The ball
     * position is the contact point, and `reset_combo` is what was lost so the
     * renderer can scale the burst. */
    bool combo_reset;
    float reset_x;
    float reset_y;
    int reset_combo;
    bool primed;  /*!< False until the first spectrum arrives */
} app_rhythm_model_t;

/** Resets the bowl to rest and sends the ball off across the field at its constant
 * `START_SPEED`. */
void app_rhythm_model_init(app_rhythm_model_t *model);

/** Angle in degrees of one needle, laid out across the fan's span around
 * `model->arc_deg`. Wraps past 0 and 360 like any screen angle. */
float app_rhythm_needle_angle(const app_rhythm_model_t *model, int index);

/** Eases the fan's centre toward `target_deg` along the shorter way round. A false
 * `valid` holds the fan where it is, which is what a lost tilt reading should do. */
void app_rhythm_model_aim(app_rhythm_model_t *model, bool valid, float target_deg, float dt);

/** Interpolated needle tip radius at a screen angle (degrees, y down). */
float app_rhythm_model_radius_at(const app_rhythm_model_t *model, float angle_deg);

/** Applies band energies: gamma, adaptive gain, attack/release, slope limit. */
void app_rhythm_model_set_spectrum(app_rhythm_model_t *model,
                                   const app_rhythm_spectrum_t *spectrum);

/** Advances the ball's straight-line flight and the collisions (the rim circle plus
 * every drawn needle capsule) by dt seconds, clamped to 1..100 ms. There is no
 * gravity: a resting needle mirrors the ball, while a needle that is moving or
 * strongly lit returns extra speed from its tip motion and band energy, with
 * the total capped at `APP_RHYTHM_MAX_SPEED`. */
void app_rhythm_model_step(app_rhythm_model_t *model, float dt);

#ifdef __cplusplus
}
#endif
