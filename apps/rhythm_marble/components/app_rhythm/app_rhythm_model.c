// SPDX-License-Identifier: Apache-2.0

#include "app_rhythm_model.h"

#include <math.h>
#include <string.h>

/* The ball flies in straight lines: there is no gravity, so a contact only has to
 * answer the surface. Reflection is specular and keeps the speed the ball arrived
 * with, which is what makes the field readable: the angle it leaves at is decided by
 * the needle it hit and nothing else. `START_SPEED` is therefore the speed the ball
 * runs at for the life of the field. */
#define APP_RHYTHM_BALL_START_SPEED 170.0f
#define APP_RHYTHM_MAX_SPEED 280.0f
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

static float clampf_local(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static void reflect_off_wall(float *position, float *velocity, float low, float high)
{
    if (*position < low) {
        *position = low;
        *velocity = fabsf(*velocity);
    } else if (*position > high) {
        *position = high;
        *velocity = -fabsf(*velocity);
    }
}

static void clamp_speed(app_rhythm_model_t *model)
{
    const float speed = sqrtf(model->ball_vx * model->ball_vx + model->ball_vy * model->ball_vy);
    if (speed > APP_RHYTHM_MAX_SPEED) {
        const float scale = APP_RHYTHM_MAX_SPEED / speed;
        model->ball_vx *= scale;
        model->ball_vy *= scale;
    }
}

/**
 * @brief Bounce off the needle capsules that are actually drawn.
 *
 * This is the whole point of the field: the needles are both what is drawn and
 * what the ball hits, so a loud frame moves the surface and the ball leaves at an
 * angle nobody can predict. Three details matter:
 *
 *  - the surface is each needle's own capsule, tail on the floating layer's base
 *    and cap on the tip, not the polyline between neighbouring tips. The polyline
 *    is a chord that lies *between* two tips, so where neighbours differ in
 *    amplitude the ball was pushed by a surface with no ink on it, which read as
 *    bouncing in mid air over the quiet needles next to a loud one;
 *  - a segment is 4.6 px and the ball is 16 px, so it covers several needles and
 *    only the nearest may supply the normal, or it reflects off a neighbour's
 *    slope and looks like it passed through;
 *  - the contact distance carries the drawn needle's half width, so the ball
 *    stops on the visible end of the needle instead of one half-width short of
 *    it.
 *
 * A contact is a mirror and nothing else: the tangential velocity is untouched and
 * the normal part flips, so the ball leaves with the speed it arrived with and the
 * needle's own slope is the only thing that decides where it goes. The band under
 * the contact deliberately contributes no impulse; a contact is also positional,
 * because the surface moves by itself and can swallow the ball between two frames.
 */
static bool collide_needles(app_rhythm_model_t *model, float contact_r)
{
    float best_d2 = contact_r * contact_r;
    float best_qx = 0.0f;
    float best_qy = 0.0f;
    int best = -1;

    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        const float a = app_rhythm_needle_angle(model, i) * APP_RHYTHM_DEG_TO_RAD;
        const float dir_x = cosf(a);
        const float dir_y = sinf(a);
        /* Tail on the rail, cap at the tip: exactly the capsule the renderer draws. */
        const float x0 = APP_RHYTHM_CX + dir_x * APP_RHYTHM_NEEDLE_BASE_R;
        const float y0 = APP_RHYTHM_CY + dir_y * APP_RHYTHM_NEEDLE_BASE_R;
        const float x1 = APP_RHYTHM_CX + dir_x * model->radius[i];
        const float y1 = APP_RHYTHM_CY + dir_y * model->radius[i];
        const float dx = x1 - x0;
        const float dy = y1 - y0;
        const float length_sq = dx * dx + dy * dy;
        float t = 0.0f;
        if (length_sq > 0.0001f) {
            t = clampf_local(((model->ball_x - x0) * dx + (model->ball_y - y0) * dy) /
                                 length_sq,
                             0.0f, 1.0f);
        }
        const float ex = model->ball_x - (x0 + t * dx);
        const float ey = model->ball_y - (y0 + t * dy);
        const float d2 = ex * ex + ey * ey;
        if (d2 < best_d2) {
            best_d2 = d2;
            best_qx = x0 + t * dx;
            best_qy = y0 + t * dy;
            best = i;
        }
    }
    if (best < 0) {
        return false;
    }

    /* The normal runs from the contact point to the ball: on the cap that is the
     * tip's own normal, which is what a ball landing on a rounded end feels. */
    float nx = model->ball_x - best_qx;
    float ny = model->ball_y - best_qy;
    const float length = sqrtf(nx * nx + ny * ny);
    if (length < 0.0001f) {
        /* Dead centre on the segment: fall back to the radial direction. */
        nx = best_qx - APP_RHYTHM_CX;
        ny = best_qy - APP_RHYTHM_CY;
        const float radial = sqrtf(nx * nx + ny * ny);
        nx = radial > 0.0f ? nx / radial : 0.0f;
        ny = radial > 0.0f ? ny / radial : 1.0f;
    } else {
        nx /= length;
        ny /= length;
    }

    const float normal_speed = model->ball_vx * nx + model->ball_vy * ny;
    if (normal_speed < 0.0f) {
        /* Moving into the surface: mirror the normal component and leave the
         * tangential one alone, so the angle out is the angle in. */
        model->ball_vx -= 2.0f * normal_speed * nx;
        model->ball_vy -= 2.0f * normal_speed * ny;
        /* The needles only exist inside the fan, so any needle contact is a catch:
         * the live stretch lights up for a moment. */
        model->flash = 1.0f;
        ++model->bounces;
    }
    model->ball_x = best_qx + nx * contact_r;
    model->ball_y = best_qy + ny * contact_r;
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
    if (distance >= model->tip_min - contact_r - 1.0f) {
        (void)collide_needles(model, contact_r);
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
    }

    reflect_off_wall(&model->ball_x, &model->ball_vx, APP_RHYTHM_BALL_R,
                     APP_RHYTHM_FIELD_W - APP_RHYTHM_BALL_R);
    reflect_off_wall(&model->ball_y, &model->ball_vy, APP_RHYTHM_BALL_R,
                     APP_RHYTHM_FIELD_H - APP_RHYTHM_BALL_R);
    clamp_speed(model);
}

void app_rhythm_model_step(app_rhythm_model_t *model, float dt)
{
    if (!model || dt <= 0.0f) {
        return;
    }
    dt = dt > 0.1f ? 0.1f : dt;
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
