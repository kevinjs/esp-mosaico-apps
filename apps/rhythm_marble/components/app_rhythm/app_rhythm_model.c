// SPDX-License-Identifier: Apache-2.0

#include "app_rhythm_model.h"

#include <math.h>
#include <string.h>

/* The ball flies in straight lines: there is no gravity, so a contact only has to
 * answer the surface. The surface the ball meets is the comb of needle tips: a
 * 16 px ball covers six needles and only the nearest tip may supply the normal,
 * so every contact is a tip cap that is actually drawn. A long needle is struck
 * on its tip first, which makes the loud comb read as an arc that pokes inward
 * instead of as a picket fence the ball slides along.
 *
 * A resting needle reflects specularly; a needle that is moving, lit, in the
 * sweet zone or part of a combo pushes back harder - its own radial tip speed
 * joins the reflection and the restitution rises with motion, amplitude, sweet
 * zone and combo. Speed is capped at `APP_RHYTHM_MAX_SPEED` and relaxes back to
 * `APP_RHYTHM_BALL_START_SPEED` between hits so a rally has to keep earning its
 * pace. */
#define APP_RHYTHM_BALL_START_SPEED 170.0f
#define APP_RHYTHM_MAX_SPEED 420.0f
/* Speed above the start speed bleeds off with this time constant, so a burst of
 * loud catches stays fast for about a second and then settles back. */
#define APP_RHYTHM_SPEED_TAU_S 0.9f
/* A tip moving at this radial speed earns the full motion bonus. Spectrum attack
 * and release can move a tip 3.6 px per 20 ms tick (~180 px/s), so a loud beat
 * reaches the cap while small wobble adds almost nothing. */
#define APP_RHYTHM_NEEDLE_MOVE_REF 160.0f
/* Restitution 1 is the exact mirror a resting needle has always given; these
 * terms are added on top. Even a quiet needle is springy (base) so a soft track
 * does not turn the comb into a dead wall. */
#define APP_RHYTHM_KICK_BASE 0.22f
#define APP_RHYTHM_KICK_AMP 0.55f
#define APP_RHYTHM_KICK_MOTION 0.55f
#define APP_RHYTHM_KICK_SWEET 0.35f
#define APP_RHYTHM_KICK_COMBO 0.04f
#define APP_RHYTHM_KICK_MAX 2.10f
/* A contact slower than this along the normal is just the ball skimming the
 * comb, not a catch: it still separates positions but does not count. */
#define APP_RHYTHM_HIT_MIN_SPEED 30.0f
#define APP_RHYTHM_GAMMA 1.5f
#define APP_RHYTHM_ATTACK 0.55f
#define APP_RHYTHM_RELEASE 0.18f
#define APP_RHYTHM_SLOPE 0.12f
#define APP_RHYTHM_SUBSTEP_PX 4.0f
/* How long the live arc stays lit after a catch. Long enough to be seen at 40 fps
 * (nine frames), short enough that two catches in a row read as two. */
#define APP_RHYTHM_FLASH_S 0.22f
/* The model carries every angle in degrees, so the only conversion this file needs
 * is degrees in, radians out, and it is named after that direction. It used to be
 * called `DEG_PER_RAD` while holding 57.3, which is the opposite conversion: the
 * collision path multiplied the needle's degree angle by it, so every needle's
 * direction wrapped to a pseudo-random angle and the collision surface sat around
 * the whole circle instead of on the drawn comb. A caller that multiplies a degree
 * angle by 57.3 is an angle that lands somewhere else entirely. */
#define APP_RHYTHM_DEG_TO_RAD 0.0174532925f

float app_rhythm_needle_angle(const app_rhythm_model_t *model, int index)
{
    const float span = APP_RHYTHM_ANGLE_MAX - APP_RHYTHM_ANGLE_MIN;
    const float start = model->arc_deg - span * 0.5f;
    if (index <= 0) {
        return start;
    }
    if (index >= APP_RHYTHM_BANDS - 1) {
        return start + span;
    }
    return start + span * (float)index / (float)(APP_RHYTHM_BANDS - 1);
}

/* Signed difference a - b folded into -180..180. */
static float angle_delta(float a, float b)
{
    float d = a - b;
    while (d > 180.0f) {
        d -= 360.0f;
    }
    while (d < -180.0f) {
        d += 360.0f;
    }
    return d;
}

void app_rhythm_model_aim(app_rhythm_model_t *model, bool valid, float target_deg, float dt)
{
    if (!model || !valid || dt <= 0.0f) {
        return;
    }
    /* First-order lag, stepped with the real interval: k = dt / (tau + dt) never
     * overshoots however long a frame took. */
    const float k = dt / (APP_RHYTHM_ARC_TAU_S + dt);
    model->arc_deg += angle_delta(target_deg, model->arc_deg) * k;
    model->arc_deg = fmodf(model->arc_deg, 360.0f);
    if (model->arc_deg < 0.0f) {
        model->arc_deg += 360.0f;
    }
}

void app_rhythm_model_init(app_rhythm_model_t *model)
{
    if (!model) {
        return;
    }
    memset(model, 0, sizeof(*model));
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        /* A silent band still shows NEEDLE_REST_LEN of stroke on the rail. */
        model->radius[i] = APP_RHYTHM_NEEDLE_REST_R;
        model->prev_radius[i] = APP_RHYTHM_NEEDLE_REST_R;
    }
    model->tip_min = APP_RHYTHM_NEEDLE_REST_R;
    model->arc_deg = APP_RHYTHM_ARC_CENTER_DEG;
    model->ball_x = APP_RHYTHM_CX;
    model->ball_y = APP_RHYTHM_CY + APP_RHYTHM_BOWL_R - APP_RHYTHM_BALL_R - 70.0f;
    model->ball_vx = APP_RHYTHM_BALL_START_SPEED;
}

float app_rhythm_model_radius_at(const app_rhythm_model_t *model, float angle_deg)
{
    if (!model) {
        return APP_RHYTHM_BOWL_R;
    }
    float angle = angle_deg;
    if (angle < 0.0f) {
        angle += 360.0f;
    }
    if (angle < APP_RHYTHM_ANGLE_MIN || angle > APP_RHYTHM_ANGLE_MAX) {
        return APP_RHYTHM_BOWL_R;
    }
    const float span = APP_RHYTHM_ANGLE_MAX - APP_RHYTHM_ANGLE_MIN;
    const float position = (angle - APP_RHYTHM_ANGLE_MIN) / span * (float)(APP_RHYTHM_BANDS - 1);
    int index = (int)position;
    if (index >= APP_RHYTHM_BANDS - 1) {
        return model->radius[APP_RHYTHM_BANDS - 1];
    }
    const float fraction = position - (float)index;
    return model->radius[index] * (1.0f - fraction) + model->radius[index + 1] * fraction;
}

void app_rhythm_model_set_spectrum(app_rhythm_model_t *model,
                                   const app_rhythm_spectrum_t *spectrum)
{
    if (!model) {
        return;
    }
    if (!spectrum || !spectrum->bands || spectrum->count <= 0) {
        return;
    }
    const int count = spectrum->count < APP_RHYTHM_BANDS ? spectrum->count : APP_RHYTHM_BANDS;
    if (!spectrum->active && !model->primed) {
        return;
    }
    model->primed = true;
    model->energy = 0.0f;
    for (int i = 0; i < count; ++i) {
        float value = spectrum->active ? spectrum->bands[i] : 0.0f;
        value = value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
        /* The spectrum already maps -50..-6 dB to 0..1, so the bands keep their
         * absolute spread. Two earlier normalizers were worse: a global gain
         * amplified every band to maximum, and a per-band auto-range collapsed to
         * zero on a steady loop. Gamma stays because linear band energy looks
         * flat on a circular field. */
        const float target = powf(value, APP_RHYTHM_GAMMA);

        const float previous = model->amp[i];
        float next = previous + (target - previous) * (target > previous ? APP_RHYTHM_ATTACK
                                                                        : APP_RHYTHM_RELEASE);
        const float delta = next - previous;
        if (delta > APP_RHYTHM_SLOPE) {
            next = previous + APP_RHYTHM_SLOPE;
        } else if (delta < -APP_RHYTHM_SLOPE) {
            next = previous - APP_RHYTHM_SLOPE;
        }
        model->amp[i] = next;
        /* Amplitude pulls the tip toward the centre; the tail stays on the rail. */
        model->radius[i] = APP_RHYTHM_NEEDLE_REST_R +
                           next * (APP_RHYTHM_NEEDLE_PEAK_R - APP_RHYTHM_NEEDLE_REST_R);
        model->energy = next > model->energy ? next : model->energy;
    }
    /* The collision gate needs the deepest tip of the whole fan, including bands
     * the producer did not fill this frame. */
    float tip_min = model->radius[0];
    for (int i = 1; i < APP_RHYTHM_BANDS; ++i) {
        if (model->radius[i] < tip_min) {
            tip_min = model->radius[i];
        }
    }
    model->tip_min = tip_min;
}

/* Bounces off a field edge; returns true when the ball touched the wall. */
static bool reflect_off_wall(float *position, float *velocity, float low, float high)
{
    if (*position < low) {
        *position = low;
        *velocity = fabsf(*velocity);
        return true;
    }
    if (*position > high) {
        *position = high;
        *velocity = -fabsf(*velocity);
        return true;
    }
    return false;
}

static void clamp_speed(app_rhythm_model_t *model, float dt)
{
    float speed = sqrtf(model->ball_vx * model->ball_vx + model->ball_vy * model->ball_vy);
    if (speed <= APP_RHYTHM_BALL_START_SPEED) {
        return;
    }
    float target = speed > APP_RHYTHM_MAX_SPEED ? APP_RHYTHM_MAX_SPEED : speed;
    /* First-order decay toward the start speed, stepped with the real interval so
     * the relaxation is the same whatever the frame rate. */
    const float k = dt / (APP_RHYTHM_SPEED_TAU_S + dt);
    target -= (target - APP_RHYTHM_BALL_START_SPEED) * k;
    if (target < speed) {
        const float scale = target / speed;
        model->ball_vx *= scale;
        model->ball_vy *= scale;
    }
}

/**
 * @brief Bounce off the tips of the needles that are actually drawn.
 *
 * This is the whole point of the field: the needles are both what is drawn and
 * what the ball hits, so a loud frame moves the surface and the ball leaves at an
 * angle nobody can predict. Details that matter:
 *
 *  - the surface is the comb of needle *tips*, each a cap of
 *    `contact_r = ball radius + needle half width`. A ball is 16 px and tips are
 *    ~4.5 px apart, so the caps overlap and the ball can never slip between two
 *    needles; only the nearest tip supplies the normal. The old capsule test
 *    also made the ball hit the *sides* of a long needle as it rode near the
 *    rail: that normal is tangential to the approach, so the ball slid sideways
 *    with no bounce and the rim backstop did the actual reflecting, which read
 *    as a soft, dead comb exactly when the music was loud;
 *  - the normal runs from the tip to the ball. On the inner side of the comb it
 *    points back toward the centre, so a catch sends the ball away radially, the
 *    way an arc would;
 *  - the contact distance carries the drawn needle's half width, so the ball
 *    stops on the visible end of the needle instead of one half-width short of
 *    it.
 *
 * A contact with a resting needle is a mirror. A moving or lit band adds: the
 * tip's radial speed moves the surface the bounce is solved against, and the
 * restitution grows with motion, amplitude, the sweet zone and the combo. Every
 * real impact also reports to the renderer through `hit_x/hit_y` and bumps the
 * catch flash and combo.
 */
static bool collide_needles(app_rhythm_model_t *model, float contact_r)
{
    float best_d2 = contact_r * contact_r;
    float best_tip_x = 0.0f;
    float best_tip_y = 0.0f;
    float best_dir_x = 0.0f;
    float best_dir_y = 1.0f;
    int best = -1;

    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        const float a = app_rhythm_needle_angle(model, i) * APP_RHYTHM_DEG_TO_RAD;
        const float dir_x = cosf(a);
        const float dir_y = sinf(a);
        const float tip_x = APP_RHYTHM_CX + dir_x * model->radius[i];
        const float tip_y = APP_RHYTHM_CY + dir_y * model->radius[i];
        const float ex = model->ball_x - tip_x;
        const float ey = model->ball_y - tip_y;
        const float d2 = ex * ex + ey * ey;
        if (d2 < best_d2) {
            best_d2 = d2;
            best_tip_x = tip_x;
            best_tip_y = tip_y;
            best_dir_x = dir_x;
            best_dir_y = dir_y;
            best = i;
        }
    }
    if (best < 0) {
        return false;
    }

    /* The normal runs from the tip to the ball: on the cap that is the tip's own
     * normal, which is what a ball landing on a rounded end feels. */
    float nx = model->ball_x - best_tip_x;
    float ny = model->ball_y - best_tip_y;
    const float length = sqrtf(nx * nx + ny * ny);
    if (length < 0.0001f) {
        /* Dead centre on the tip: fall back to the radial direction. */
        nx = best_dir_x;
        ny = best_dir_y;
    } else {
        nx /= length;
        ny /= length;
    }

    /* Solve the bounce in the moving tip's frame: a tip springing outward toward
     * the ball adds speed, a tip retracting inward takes some away. On a still
     * needle the surface term is zero and the restitution is one, which is the
     * exact mirror. A lit, fast, sweet or combo catch raises the restitution so
     * that the ball leaves visibly harder. */
    const float tip_speed = model->tip_v[best];
    const float surface_x = best_dir_x * tip_speed;
    const float surface_y = best_dir_y * tip_speed;
    const float relative_n =
        (model->ball_vx - surface_x) * nx + (model->ball_vy - surface_y) * ny;
    if (relative_n < 0.0f) {
        float motion = fabsf(tip_speed) / APP_RHYTHM_NEEDLE_MOVE_REF;
        motion = motion > 1.0f ? 1.0f : motion;
        const bool sweet =
            fabsf(angle_delta(app_rhythm_needle_angle(model, best), model->arc_deg)) <=
            APP_RHYTHM_SWEET_HALF_DEG;
        const bool catch = relative_n <= -APP_RHYTHM_HIT_MIN_SPEED;
        int combo = model->combo;
        if (catch) {
            /* A sweet-zone catch keeps a streak going; from the second sweet catch
             * in a row the step is worth the bonus instead of a single point. */
            int gain = 1;
            if (sweet) {
                ++model->sweet_streak;
                if (model->sweet_streak >= 2) {
                    gain = APP_RHYTHM_SWEET_BONUS;
                }
            } else {
                model->sweet_streak = 0;
            }
            combo += gain;
            model->combo = combo;
            model->gain = gain;
            model->flash = 1.0f;
            model->hit = true;
            model->hit_x = best_tip_x;
            model->hit_y = best_tip_y;
            model->sweet = sweet;
            const int combo_step =
                combo > APP_RHYTHM_COMBO_MAX ? APP_RHYTHM_COMBO_MAX : combo;
            float power = 0.25f + 0.45f * model->amp[best] + 0.30f * motion +
                          0.04f * (float)combo_step + (sweet ? 0.20f : 0.0f);
            power = power > 1.0f ? 1.0f : power;
            model->hit_power = power;
            ++model->bounces;
        }
        const int combo_step = combo > APP_RHYTHM_COMBO_MAX ? APP_RHYTHM_COMBO_MAX : combo;
        float restitution = 1.0f + APP_RHYTHM_KICK_BASE + APP_RHYTHM_KICK_AMP * model->amp[best] +
                            APP_RHYTHM_KICK_MOTION * motion +
                            APP_RHYTHM_KICK_COMBO * (float)combo_step;
        if (sweet) {
            restitution += APP_RHYTHM_KICK_SWEET;
        }
        if (restitution > APP_RHYTHM_KICK_MAX) {
            restitution = APP_RHYTHM_KICK_MAX;
        }
        model->ball_vx -= (1.0f + restitution) * relative_n * nx;
        model->ball_vy -= (1.0f + restitution) * relative_n * ny;
    }
    model->ball_x = best_tip_x + nx * contact_r;
    model->ball_y = best_tip_y + ny * contact_r;
    return true;
}

static void integrate(app_rhythm_model_t *model, float dt)
{
    model->ball_x += model->ball_vx * dt;
    model->ball_y += model->ball_vy * dt;

    const float contact_r = APP_RHYTHM_BALL_R + APP_RHYTHM_NEEDLE_HALF_W;
    float dx = model->ball_x - APP_RHYTHM_CX;
    float dy = model->ball_y - APP_RHYTHM_CY;
    float distance = sqrtf(dx * dx + dy * dy);
    /* The ball rides the rail, not the rim: the ball's surface is tangent to the
     * needle bases, which sit on the rail, so a ball rolling along it passes the
     * fan's ends without meeting a wall and the band between rail and rim stays
     * open. The rail's stroke is the needle's half width, so that tangency is exact
     * instead of a guessed clearance. */
    const float limit =
        APP_RHYTHM_NEEDLE_BASE_R - APP_RHYTHM_BALL_R - APP_RHYTHM_NEEDLE_HALF_W;

    /* The needles are the wall everywhere, not only inside the fan: searching the
     * whole circle keeps the end needles solid from outside, so there is no
     * boundary the ball can pop across. The gate skips the walk while the ball
     * cannot possibly reach the deepest cap. */
    bool needle_contact = false;
    if (distance >= model->tip_min - contact_r - 1.0f) {
        needle_contact = collide_needles(model, contact_r);
        dx = model->ball_x - APP_RHYTHM_CX;
        dy = model->ball_y - APP_RHYTHM_CY;
        distance = sqrtf(dx * dx + dy * dy);
    }
    /* Backstop: the rim is a hard circle, so a collapsing valley can never leak the
     * ball out through the arc, and it mirrors like the wall it is where there are
     * no needles. */
    if (distance > limit && distance > 0.001f) {
        const float nx = dx / distance;
        const float ny = dy / distance;
        model->ball_x = APP_RHYTHM_CX + nx * limit;
        model->ball_y = APP_RHYTHM_CY + ny * limit;
        const float normal_speed = model->ball_vx * nx + model->ball_vy * ny;
        if (normal_speed > 0.0f) {
            model->ball_vx -= 2.0f * normal_speed * nx;
            model->ball_vy -= 2.0f * normal_speed * ny;
            ++model->bounces;
        }
        /* Touching the rim outside the needle comb is a non-arc contact: the
         * rally is over and the consecutive counter starts again from zero. A
         * needle catch that pushed the ball outward against the backstop in the
         * same substep is still an arc contact and keeps the count. */
        if (!needle_contact && (model->combo > 0 || model->sweet_streak > 0)) {
            if (model->combo > 0) {
                model->combo_reset = true;
                model->reset_x = model->ball_x;
                model->reset_y = model->ball_y;
                model->reset_combo = model->combo;
            }
            model->combo = 0;
            model->sweet_streak = 0;
        }
    }

    const bool wall_x = reflect_off_wall(&model->ball_x, &model->ball_vx, APP_RHYTHM_BALL_R,
                                        APP_RHYTHM_FIELD_W - APP_RHYTHM_BALL_R);
    const bool wall_y = reflect_off_wall(&model->ball_y, &model->ball_vy, APP_RHYTHM_BALL_R,
                                        APP_RHYTHM_FIELD_H - APP_RHYTHM_BALL_R);
    if (wall_x || wall_y) {
        if (model->combo > 0) {
            model->combo_reset = true;
            model->reset_x = model->ball_x;
            model->reset_y = model->ball_y;
            model->reset_combo = model->combo;
        }
        model->combo = 0;
        model->sweet_streak = 0;
    }
    clamp_speed(model, dt);
}

void app_rhythm_model_step(app_rhythm_model_t *model, float dt)
{
    if (!model || dt <= 0.0f) {
        return;
    }
    dt = dt > 0.1f ? 0.1f : dt;
    /* Tip speed drives the collision's moving-surface term. The spectrum is
     * applied once per tick before this call, so the whole interval's change is
     * this step's surface velocity. */
    const float inv_dt = 1.0f / dt;
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        model->tip_v[i] = (model->radius[i] - model->prev_radius[i]) * inv_dt;
        model->prev_radius[i] = model->radius[i];
    }
    /* One-shot catch/break reports: only this step's contacts are visible to the
     * renderer. The consecutive counter is not time-limited; it resets only
     * when the ball touches something that is not the needle arc. */
    model->hit = false;
    model->gain = 0;
    model->combo_reset = false;
    /* The catch flash is linear in time, so it fades at the same rate whatever the
     * frame rate is doing. */
    if (model->flash > 0.0f) {
        model->flash -= dt / APP_RHYTHM_FLASH_S;
        if (model->flash < 0.0f) {
            model->flash = 0.0f;
        }
    }
    /* A needle segment is only 4.6 px long, so a step longer than that can jump
     * over a single tip and miss the bounce that tip was supposed to give. */
    const float travel = sqrtf(model->ball_vx * model->ball_vx +
                               model->ball_vy * model->ball_vy) * dt;
    int steps = (int)(travel / APP_RHYTHM_SUBSTEP_PX) + 1;
    steps = steps > 8 ? 8 : steps;
    for (int i = 0; i < steps; ++i) {
        integrate(model, dt / (float)steps);
    }
}
