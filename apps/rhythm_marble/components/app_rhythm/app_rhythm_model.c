// SPDX-License-Identifier: Apache-2.0

#include "app_rhythm_model.h"

#include <math.h>
#include <string.h>

#define APP_RHYTHM_GRAVITY 900.0f
#define APP_RHYTHM_RESTITUTION 0.86f
#define APP_RHYTHM_DRAG 0.9995f
#define APP_RHYTHM_MAX_SPEED 900.0f
#define APP_RHYTHM_GAMMA 1.5f
#define APP_RHYTHM_ATTACK 0.55f
#define APP_RHYTHM_RELEASE 0.18f
#define APP_RHYTHM_SLOPE 0.12f
#define APP_RHYTHM_WAVE_KICK 150.0f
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

static void integrate(app_rhythm_model_t *model, float dt)
{
    model->ball_vy += APP_RHYTHM_GRAVITY * dt;
    model->ball_vx *= APP_RHYTHM_DRAG;
    model->ball_x += model->ball_vx * dt;
    model->ball_y += model->ball_vy * dt;

    /* The ball rolls on the solid rim. The needles now reach inward from that
     * same rim, but they are decoration only: the collision surface stays a
     * fixed circle, so the ball never reacts to the music's shape. */
    const float dx = model->ball_x - APP_RHYTHM_CX;
    const float dy = model->ball_y - APP_RHYTHM_CY;
    const float distance = sqrtf(dx * dx + dy * dy);
    const float limit = APP_RHYTHM_BOWL_R - APP_RHYTHM_BALL_R;
    if (distance > limit && distance > 0.001f) {
        const float nx = dx / distance;
        const float ny = dy / distance;
        model->ball_x = APP_RHYTHM_CX + nx * limit;
        model->ball_y = APP_RHYTHM_CY + ny * limit;
        const float normal_speed = model->ball_vx * nx + model->ball_vy * ny;
        if (normal_speed > 0.0f) {
            model->ball_vx -= (1.0f + APP_RHYTHM_RESTITUTION) * normal_speed * nx;
            model->ball_vy -= (1.0f + APP_RHYTHM_RESTITUTION) * normal_speed * ny;
            /* Loud frames push the ball back into the bowl so the motion
             * follows the music instead of settling into a rest state. */
            const float kick = APP_RHYTHM_WAVE_KICK * model->amp[APP_RHYTHM_BANDS / 2];
            model->ball_vx -= nx * kick;
            model->ball_vy -= ny * kick;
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
    /* Sub-step fast balls so a 20 ms tick cannot tunnel through the bowl. */
    const float travel = sqrtf(model->ball_vx * model->ball_vx +
                               model->ball_vy * model->ball_vy) * dt;
    const int steps = travel > APP_RHYTHM_BALL_R * 0.8f
                          ? (int)(travel / (APP_RHYTHM_BALL_R * 0.8f)) + 1
                          : 1;
    for (int i = 0; i < steps; ++i) {
        integrate(model, dt / (float)steps);
    }
}
