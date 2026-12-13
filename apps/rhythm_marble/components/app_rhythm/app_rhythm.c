// SPDX-License-Identifier: Apache-2.0

#include "app_rhythm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The Canvas bind index is scene-local, so gspc hides raw IDs unless asked.
 * This app ships a single scene, which makes the mapping unambiguous. */
#define GSP_BUNDLE_ENABLE_RAW_IDS
#include "bundle_gsp.h"
#include "esp_log.h"

static const char *TAG = "app.rhythm";

#define APP_RHYTHM_TICK_MS 20
#define APP_RHYTHM_TICK_S (APP_RHYTHM_TICK_MS / 1000.0f)
#define APP_RHYTHM_DEG_PER_RAD 0.0174532925f
#define APP_RHYTHM_NEEDLE_BASE (APP_RHYTHM_BOWL_R - 34.0f)
#define APP_RHYTHM_SCORE_STEP 5

/* Two full-width bands per frame keep the Canvas at two dirty rects no matter
 * how many needles move; per-needle rectangles overflow LVGL's invalidation
 * table and turn every frame into a full repaint. */
struct app_rhythm {
    esp_gsp_handle_t ui;
    app_rhythm_spectrum_fn spectrum;
    void *spectrum_ctx;
    app_rhythm_model_t model;
    void *timer;
    float needle_top;
    float needle_bottom;
    float ball_top;
    float ball_bottom;
    float radius_cache[APP_RHYTHM_BANDS];
    uint32_t shown_score;
    uint32_t bands;
    esp_gsp_err_t last_error;
};

typedef struct {
    uint8_t *pixels;
    size_t stride;
    uint16_t origin_x;
    uint16_t origin_y;
    uint16_t width;
    uint16_t height;
} canvas_clip_t;

static inline uint16_t rgb(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((uint16_t)(r & 0xF8u) << 8) | ((uint16_t)(g & 0xFCu) << 3) |
                      ((uint16_t)b >> 3));
}

static uint16_t needle_color(float amplitude)
{
    float t = amplitude < 0.0f ? 0.0f : (amplitude > 1.0f ? 1.0f : amplitude);
    const float r = 31.0f + (255.0f - 31.0f) * t;
    const float g = 111.0f + (76.0f - 111.0f) * t;
    const float b = 139.0f + (1.0f - 139.0f) * t;
    return rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

static void put_pixel(canvas_clip_t *clip, int x, int y, uint16_t color)
{
    if (x < clip->origin_x || y < clip->origin_y ||
        x >= clip->origin_x + clip->width || y >= clip->origin_y + clip->height) {
        return;
    }
    int32_t column = x - clip->origin_x;
    int32_t row = y - clip->origin_y;
    *(uint16_t *)(clip->pixels + (size_t)row * clip->stride + (size_t)column * sizeof(uint16_t)) =
        color;
}

static void draw_line(canvas_clip_t *clip, float fx0, float fy0, float fx1, float fy1,
                      int thickness, uint16_t color)
{
    int x0 = (int)lroundf(fx0);
    int y0 = (int)lroundf(fy0);
    int x1 = (int)lroundf(fx1);
    int y1 = (int)lroundf(fy1);
    int dx = abs(x1 - x0);
    int dy = -abs(y1 - y0);
    const int sx = x0 < x1 ? 1 : -1;
    const int sy = y0 < y1 ? 1 : -1;
    int error = dx + dy;
    for (;;) {
        for (int oy = 0; oy < thickness; ++oy) {
            for (int ox = 0; ox < thickness; ++ox) {
                put_pixel(clip, x0 + ox, y0 + oy, color);
            }
        }
        if (x0 == x1 && y0 == y1) {
            break;
        }
        const int step = 2 * error;
        if (step >= dy) {
            error += dy;
            x0 += sx;
        }
        if (step <= dx) {
            error += dx;
            y0 += sy;
        }
    }
}

static void fill_region(canvas_clip_t *clip)
{
    const uint16_t outside = rgb(6, 10, 14);
    const uint16_t inside = rgb(12, 20, 27);
    const int32_t radius_sq = (int32_t)(APP_RHYTHM_BOWL_R * APP_RHYTHM_BOWL_R);
    for (uint16_t row = 0; row < clip->height; ++row) {
        uint16_t *line = (uint16_t *)(clip->pixels + (size_t)row * clip->stride);
        const int32_t dy = (int32_t)(clip->origin_y + row) - (int32_t)APP_RHYTHM_CY;
        for (uint16_t column = 0; column < clip->width; ++column) {
            const int32_t dx = (int32_t)(clip->origin_x + column) - (int32_t)APP_RHYTHM_CX;
            line[column] = dx * dx + dy * dy <= radius_sq ? inside : outside;
        }
    }
}

static void draw_bowl(canvas_clip_t *clip, const app_rhythm_model_t *model)
{
    const uint16_t wave_color = rgb(25, 211, 255);
    float previous_x = 0.0f;
    float previous_y = 0.0f;
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        const float angle = app_rhythm_needle_angle(i) * APP_RHYTHM_DEG_PER_RAD;
        const float dir_x = cosf(angle);
        const float dir_y = sinf(angle);
        const float tip_x = APP_RHYTHM_CX + dir_x * model->radius[i];
        const float tip_y = APP_RHYTHM_CY + dir_y * model->radius[i];
        /* Needles commit length and colour together: a pixel left unpainted by
         * a shrinking needle stays on screen as a ghost of the previous frame. */
        draw_line(clip,
                  APP_RHYTHM_CX + dir_x * APP_RHYTHM_NEEDLE_BASE,
                  APP_RHYTHM_CY + dir_y * APP_RHYTHM_NEEDLE_BASE,
                  tip_x, tip_y, 2, needle_color(model->amp[i]));
        if (i > 0) {
            draw_line(clip, previous_x, previous_y, tip_x, tip_y, 3, wave_color);
        }
        previous_x = tip_x;
        previous_y = tip_y;
    }
}

static void draw_ball(canvas_clip_t *clip, float ball_x, float ball_y)
{
    const uint16_t body = rgb(242, 246, 250);
    const uint16_t rim = rgb(255, 76, 1);
    const int32_t outer_sq = (int32_t)(APP_RHYTHM_BALL_R * APP_RHYTHM_BALL_R);
    const int32_t inner_sq = (int32_t)((APP_RHYTHM_BALL_R - 3.0f) * (APP_RHYTHM_BALL_R - 3.0f));
    const int low_x = (int)lroundf(ball_x) - (int)APP_RHYTHM_BALL_R;
    const int low_y = (int)lroundf(ball_y) - (int)APP_RHYTHM_BALL_R;
    for (int y = low_y; y <= low_y + (int)(APP_RHYTHM_BALL_R * 2.0f); ++y) {
        const int32_t dy = y - (int)lroundf(ball_y);
        for (int x = low_x; x <= low_x + (int)(APP_RHYTHM_BALL_R * 2.0f); ++x) {
            const int32_t dx = x - (int)lroundf(ball_x);
            const int32_t distance = dx * dx + dy * dy;
            if (distance > outer_sq) {
                continue;
            }
            put_pixel(clip, x, y, distance <= inner_sq ? body : rim);
        }
    }
}

static void canvas_draw(const esp_gsp_canvas_surface_t *surface, void *user_ctx)
{
    struct app_rhythm *state = user_ctx;
    if (!surface || !surface->pixels) {
        return;
    }
    if (surface->pixel_format != ESP_GSP_CANVAS_PIXEL_RGB565) {
        /* The present target is RGB565, so this only happens after a profile
         * change; clear the region so the failure is blank instead of garbage. */
        for (uint16_t row = 0; row < surface->height; ++row) {
            memset((uint8_t *)surface->pixels + (size_t)row * surface->stride_bytes, 0,
                   (size_t)surface->width * 2u);
        }
        return;
    }
    canvas_clip_t clip = {
        .pixels = surface->pixels,
        .stride = surface->stride_bytes,
        .origin_x = surface->x,
        .origin_y = surface->y,
        .width = surface->width,
        .height = surface->height,
    };
    fill_region(&clip);
    draw_bowl(&clip, &state->model);
    draw_ball(&clip, state->model.ball_x, state->model.ball_y);
}

static void needle_range(const app_rhythm_model_t *model, float *out_top, float *out_bottom)
{
    float top = 1e9f;
    float bottom = -1e9f;
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        const float angle = app_rhythm_needle_angle(i) * APP_RHYTHM_DEG_PER_RAD;
        const float dir_y = sinf(angle);
        const float base_y = APP_RHYTHM_CY + dir_y * APP_RHYTHM_NEEDLE_BASE;
        const float tip_y = APP_RHYTHM_CY + dir_y * model->radius[i];
        top = fminf(top, fminf(base_y, tip_y));
        bottom = fmaxf(bottom, fmaxf(base_y, tip_y));
    }
    *out_top = top;
    *out_bottom = bottom;
}

static gsp_rect_t band_rect(float top, float bottom)
{
    float low = top - 2.0f;
    float high = bottom + 2.0f;
    low = low < 0.0f ? 0.0f : low;
    high = high > (float)APP_RHYTHM_FIELD_H ? (float)APP_RHYTHM_FIELD_H : high;
    gsp_rect_t rect = {
        .x1 = 0,
        .y1 = (int16_t)low,
        .x2 = APP_RHYTHM_FIELD_W,
        .y2 = (int16_t)high,
    };
    return rect;
}

static void invalidate_band(struct app_rhythm *state, gsp_rect_t rect)
{
    const esp_gsp_err_t err =
        esp_gsp_canvas_invalidate_dirty(state->ui, GSP_RHYTHM_BIND_FIELD, rect);
    if (err != ESP_GSP_OK) {
        state->last_error = err;
    }
}

static void update_score(struct app_rhythm *state)
{
    const uint32_t shown = state->model.bounces / APP_RHYTHM_SCORE_STEP;
    if (shown == state->shown_score) {
        return;
    }
    char text[16];
    snprintf(text, sizeof(text), "HITS %03u", (unsigned)state->model.bounces);
    const esp_gsp_err_t err = gsp_rhythm_score_set_text(state->ui, text);
    if (err == ESP_GSP_OK) {
        state->shown_score = shown;
    } else {
        state->last_error = err;
    }
}

static void rhythm_tick(esp_gsp_handle_t ui, void *ctx)
{
    struct app_rhythm *state = ctx;
    float bands[APP_RHYTHM_BANDS];
    const bool active = state->spectrum ? state->spectrum(bands, APP_RHYTHM_BANDS,
                                                          state->spectrum_ctx)
                                        : false;
    const app_rhythm_spectrum_t spectrum = {
        .bands = bands,
        .count = APP_RHYTHM_BANDS,
        .active = active,
    };
    app_rhythm_model_set_spectrum(&state->model, &spectrum);
    app_rhythm_model_step(&state->model, APP_RHYTHM_TICK_S);

    bool needles_moved = false;
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        if (fabsf(state->model.radius[i] - state->radius_cache[i]) >= 0.5f) {
            needles_moved = true;
        }
        state->radius_cache[i] = state->model.radius[i];
    }

    /* One band per tick. A second invalidation costs another TE-synced commit
     * cycle, which caps the render rate long before the pixel count does; the
     * panel only advances 34 rows per partition. The band is the union of the
     * previous and current needle extents plus both ball positions, so a moved
     * ball or a shrinking needle never leaves a ghost behind. */
    float top = state->needle_top;
    float bottom = state->needle_bottom;
    if (needles_moved) {
        float needle_top = 0.0f;
        float needle_bottom = 0.0f;
        needle_range(&state->model, &needle_top, &needle_bottom);
        top = fminf(top, needle_top);
        bottom = fmaxf(bottom, needle_bottom);
        state->needle_top = needle_top;
        state->needle_bottom = needle_bottom;
    }

    const float ball_top = state->model.ball_y - APP_RHYTHM_BALL_R;
    const float ball_bottom = state->model.ball_y + APP_RHYTHM_BALL_R;
    top = fminf(top, fminf(ball_top, state->ball_top));
    bottom = fmaxf(bottom, fmaxf(ball_bottom, state->ball_bottom));
    state->ball_top = ball_top;
    state->ball_bottom = ball_bottom;
    invalidate_band(state, band_rect(top, bottom));
    ++state->bands;

    update_score(state);
}

esp_gsp_err_t app_rhythm_create(esp_gsp_handle_t ui, app_rhythm_spectrum_fn spectrum,
                                void *spectrum_ctx, app_rhythm_handle_t *out_handle)
{
    if (!ui || !out_handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    struct app_rhythm *state = calloc(1, sizeof(*state));
    if (!state) {
        return ESP_GSP_ERR_NO_MEM;
    }
    state->ui = ui;
    state->spectrum = spectrum;
    state->spectrum_ctx = spectrum_ctx;
    app_rhythm_model_init(&state->model);
    /* Seed the band from the resting fan and ball so the first tick unions with
     * real extents instead of a sentinel covering the whole canvas. */
    needle_range(&state->model, &state->needle_top, &state->needle_bottom);
    state->ball_top = state->model.ball_y - APP_RHYTHM_BALL_R;
    state->ball_bottom = state->model.ball_y + APP_RHYTHM_BALL_R;
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        state->radius_cache[i] = state->model.radius[i];
    }
    esp_gsp_err_t err = esp_gsp_canvas_set_draw_cb(ui, GSP_RHYTHM_BIND_FIELD, canvas_draw, state);
    if (err == ESP_GSP_OK) {
        err = gsp_rhythm_score_set_text(ui, "HITS 000");
    }
    if (err == ESP_GSP_OK) {
        state->timer = esp_gsp_timer_create(ui, APP_RHYTHM_TICK_MS, rhythm_tick, state);
        if (!state->timer) {
            err = ESP_GSP_ERR_NO_MEM;
        }
    }
    if (err != ESP_GSP_OK) {
        ESP_LOGE(TAG, "ball field unavailable: %d", (int)err);
        free(state);
        return err;
    }
    *out_handle = state;
    ESP_LOGI(TAG, "ball field ready (%d bands)", APP_RHYTHM_BANDS);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_rhythm_read(app_rhythm_handle_t handle, app_rhythm_snapshot_t *out)
{
    if (!handle || !out) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out = (app_rhythm_snapshot_t) {
        .bounces = handle->model.bounces,
        .ball_x = handle->model.ball_x,
        .ball_y = handle->model.ball_y,
        .energy = handle->model.energy,
        .bands = handle->bands,
        .last_error = handle->last_error,
    };
    return ESP_GSP_OK;
}

esp_gsp_err_t app_rhythm_destroy(app_rhythm_handle_t *handle)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_rhythm *state = *handle;
    if (!state) {
        return ESP_GSP_OK;
    }
    if (state->timer) {
        const esp_gsp_err_t err = esp_gsp_timer_delete(state->ui, state->timer);
        if (err != ESP_GSP_OK) {
            return err;
        }
        state->timer = NULL;
    }
    /* The renderer may still hold the draw callback: stop the producer and wait
     * for the render queue before releasing its context. */
    (void)esp_gsp_canvas_stop(state->ui, GSP_RHYTHM_BIND_FIELD);
    (void)esp_gsp_flush(state->ui, 250);
    free(state);
    *handle = NULL;
    return ESP_GSP_OK;
}
