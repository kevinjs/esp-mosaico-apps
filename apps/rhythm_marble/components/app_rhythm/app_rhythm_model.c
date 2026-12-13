// SPDX-License-Identifier: Apache-2.0

#include "app_rhythm_model.h"

#include <math.h>
#include <string.h>

#define APP_RHYTHM_GRAVITY 900.0f
#define APP_RHYTHM_RESTITUTION 0.92f
#define APP_RHYTHM_DRAG 0.9995f
#define APP_RHYTHM_MIN_SPEED 180.0f
#define APP_RHYTHM_MAX_SPEED 900.0f
#define APP_RHYTHM_GAMMA 1.5f
#define APP_RHYTHM_ATTACK 0.55f
#define APP_RHYTHM_RELEASE 0.18f
#define APP_RHYTHM_SLOPE 0.12f
#define APP_RHYTHM_SUBSTEP_PX 4.0f
#define APP_RHYTHM_DEG_PER_RAD 57.2957795f

float app_rhythm_needle_angle(int index)
{
    if (index <= 0) {
        return APP_RHYTHM_ANGLE_MIN;
    }
    if (index >= APP_RHYTHM_BANDS - 1) {
        return APP_RHYTHM_ANGLE_MAX;
    }
    const float step = (APP_RHYTHM_ANGLE_MAX - APP_RHYTHM_ANGLE_MIN) / (APP_RHYTHM_BANDS - 1);
    return APP_RHYTHM_ANGLE_MIN + step * (float)index;
}

void app_rhythm_model_init(app_rhythm_model_t *model)
{
    if (!model) {
        return;
    }
    memset(model, 0, sizeof(*model));
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        model->radius[i] = APP_RHYTHM_NEEDLE_REST_R;
    }
    model->tip_min = APP_RHYTHM_NEEDLE_REST_R;
    model->ball_x = APP_RHYTHM_CX;
    model->ball_y = APP_RHYTHM_CY + APP_RHYTHM_BOWL_R - APP_RHYTHM_BALL_R - 70.0f;
    model->ball_vx = 90.0f;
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
    if (!model || !spectrum || !spectrum->bands || spectrum->count <= 0) {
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
        /* Amplitude pulls the tip toward the centre; the tail stays on the rim. */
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
        *velocity = fabsf(*velocity) * APP_RHYTHM_RESTITUTION;
    } else if (*position > high) {
        *position = high;
        *velocity = -fabsf(*velocity) * APP_RHYTHM_RESTITUTION;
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

/* A moving wall is the only energy source in the field, and restitution always
 * takes some back, so every contact restores at least the floor speed. Without it
 * the ball settles into one groove and the music stops moving it. */
static void bounce_speed_floor(app_rhythm_model_t *model)
{
    const float speed = sqrtf(model->ball_vx * model->ball_vx + model->ball_vy * model->ball_vy);
    if (speed > APP_RHYTHM_MIN_SPEED || speed < 0.01f) {
        return;
    }
    const float scale = APP_RHYTHM_MIN_SPEED / speed;
    model->ball_vx *= scale;
    model->ball_vy *= scale;
}

/**
 * @brief Bounce off the polyline through the needle tips.
 *
 * This is the whole point of the field: the tips are both what is drawn and what
 * the ball hits, so a loud frame tilts the surface and the ball leaves at an
 * angle nobody can predict. Three details matter:
 *
 *  - the normal is the *segment's* normal, not the radial one, otherwise the
 *    waveform would not be able to steer the bounce at all;
 *  - a segment is 4.6 px and the ball is 16 px, so it covers several segments at
 *    once and only the nearest one may supply the normal, or the ball reflects
 *    off a neighbour's slope and looks like it passed through;
 *  - the ball is pushed back out unconditionally, because the surface also moves
 *    on its own and can swallow the ball between two frames.
 */
static bool collide_needles(app_rhythm_model_t *model)
{
    const float ball_r = APP_RHYTHM_BALL_R;
    float best_d2 = ball_r * ball_r;
    float best_qx = 0.0f;
    float best_qy = 0.0f;
    float best_dx = 0.0f;
    float best_dy = 0.0f;
    bool hit = false;

    for (int i = 0; i < APP_RHYTHM_BANDS - 1; ++i) {
        const float a0 = app_rhythm_needle_angle(i) * APP_RHYTHM_DEG_PER_RAD;
        const float a1 = app_rhythm_needle_angle(i + 1) * APP_RHYTHM_DEG_PER_RAD;
        const float x0 = APP_RHYTHM_CX + cosf(a0) * model->radius[i];
        const float y0 = APP_RHYTHM_CY + sinf(a0) * model->radius[i];
        const float x1 = APP_RHYTHM_CX + cosf(a1) * model->radius[i + 1];
        const float y1 = APP_RHYTHM_CY + sinf(a1) * model->radius[i + 1];
        const float dx = x1 - x0;
        const float dy = y1 - y0;
        const float length_sq = dx * dx + dy * dy;
        if (length_sq < 0.0001f) {
            continue;
        }
        const float t = clampf_local(((model->ball_x - x0) * dx + (model->ball_y - y0) * dy) /
                                         length_sq,
                                     0.0f, 1.0f);
        const float qx = x0 + t * dx;
        const float qy = y0 + t * dy;
        const float ex = model->ball_x - qx;
        const float ey = model->ball_y - qy;
        const float d2 = ex * ex + ey * ey;
        if (d2 < best_d2) {
            best_d2 = d2;
            best_qx = qx;
            best_qy = qy;
            best_dx = dx;
            best_dy = dy;
            hit = true;
        }
    }
    if (!hit) {
        return false;
    }

    /* Segment normal, flipped to point at the centre: the tips are the inside of
     * the bowl, so the normal always faces the ball. */
    float nx = -best_dy;
    float ny = best_dx;
    const float length = sqrtf(nx * nx + ny * ny);
    nx /= length;
    ny /= length;
    if (nx * (best_qx - APP_RHYTHM_CX) + ny * (best_qy - APP_RHYTHM_CY) > 0.0f) {
        nx = -nx;
        ny = -ny;
    }

    const float normal_speed = model->ball_vx * nx + model->ball_vy * ny;
    if (normal_speed < 0.0f) {
        /* Moving into the surface: reflect, then give the contact a floor. */
        model->ball_vx -= (1.0f + APP_RHYTHM_RESTITUTION) * normal_speed * nx;
        model->ball_vy -= (1.0f + APP_RHYTHM_RESTITUTION) * normal_speed * ny;
        bounce_speed_floor(model);
        ++model->bounces;
    }
    model->ball_x = best_qx + nx * ball_r;
    model->ball_y = best_qy + ny * ball_r;
    return true;
}

static void integrate(app_rhythm_model_t *model, float dt)
{
    model->ball_vy += APP_RHYTHM_GRAVITY * dt;
    model->ball_vx *= APP_RHYTHM_DRAG;
    model->ball_x += model->ball_vx * dt;
    model->ball_y += model->ball_vy * dt;

    float dx = model->ball_x - APP_RHYTHM_CX;
    float dy = model->ball_y - APP_RHYTHM_CY;
    float distance = sqrtf(dx * dx + dy * dy);
    const float limit = APP_RHYTHM_BOWL_R - APP_RHYTHM_BALL_R;
    const float angle = atan2f(dy, dx) * APP_RHYTHM_DEG_PER_RAD;

    if (angle >= APP_RHYTHM_ANGLE_MIN && angle <= APP_RHYTHM_ANGLE_MAX) {
        /* Inside the fan the moving tips are the wall. The gate skips the polyline
         * walk while the ball cannot possibly reach the deepest tip. */
        if (distance >= model->tip_min - APP_RHYTHM_BALL_R - 1.0f) {
            (void)collide_needles(model);
            dx = model->ball_x - APP_RHYTHM_CX;
            dy = model->ball_y - APP_RHYTHM_CY;
            distance = sqrtf(dx * dx + dy * dy);
        }
        /* Backstop without a bounce: the rim is a hard circle, so a collapsing
         * valley can never leak the ball out through the arc. */
        if (distance > limit && distance > 0.001f) {
            model->ball_x = APP_RHYTHM_CX + dx / distance * limit;
            model->ball_y = APP_RHYTHM_CY + dy / distance * limit;
        }
    } else if (distance > limit && distance > 0.001f) {
        /* Outside the fan the wall is the fixed rim. */
        const float nx = dx / distance;
        const float ny = dy / distance;
        model->ball_x = APP_RHYTHM_CX + nx * limit;
        model->ball_y = APP_RHYTHM_CY + ny * limit;
        const float normal_speed = model->ball_vx * nx + model->ball_vy * ny;
        if (normal_speed > 0.0f) {
            model->ball_vx -= (1.0f + APP_RHYTHM_RESTITUTION) * normal_speed * nx;
            model->ball_vy -= (1.0f + APP_RHYTHM_RESTITUTION) * normal_speed * ny;
            bounce_speed_floor(model);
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
    /* A needle segment is only 4.6 px long, so a step longer than that can jump
     * over a single loud tip and miss the bounce that tip was supposed to give. */
    const float travel = sqrtf(model->ball_vx * model->ball_vx +
                               model->ball_vy * model->ball_vy) * dt;
    int steps = (int)(travel / APP_RHYTHM_SUBSTEP_PX) + 1;
    steps = steps > 8 ? 8 : steps;
    for (int i = 0; i < steps; ++i) {
        integrate(model, dt / (float)steps);
    }
}
