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
#include "esp_timer.h"

static const char *TAG = "app.rhythm";

#define APP_RHYTHM_TICK_MS 20
#define APP_RHYTHM_TICK_S (APP_RHYTHM_TICK_MS / 1000.0f)
/* Degrees in, radians out. Named after its direction because the model carries its
 * angles in degrees and previously had a macro of the opposite value under a name
 * that read the same; see the note in app_rhythm_model.c. */
#define APP_RHYTHM_DEG_TO_RAD 0.0174532925f
#define APP_RHYTHM_RECT_MARGIN 4.0f
#define APP_RHYTHM_BALL_RIM_W 3.5f
/* Pixels of a merged rectangle that may be repainted for nothing: ~5000 px is
 * ~2 ms of drawing, which is cheaper than the ~9 ms second present it avoids. */
#define APP_RHYTHM_MERGE_WASTE_PX 5000
/* Dirty rectangles carried forward. An invalidation is silently dropped while a
 * frame is in flight, so the area submitted one frame ago must be submitted
 * again; three frames survive a drop without turning the ball's rectangle into a
 * trail across the field. */
#define APP_RHYTHM_DAMAGE_FRAMES 3
/* The fan is repainted as a whole, so a resting accelerometer's jitter must not
 * reach the renderer: 0.1 degree at the rim is a little over a third of a pixel,
 * and it only decides when the next repaint is worth asking for. */
#define APP_RHYTHM_ARC_REDRAW_DEG 0.1f

/* The field is a Canvas: the renderer hands back only the dirty rows, so the
 * whole bowl is redrawn per region instead of being tracked as objects. */
struct app_rhythm {
    esp_gsp_handle_t ui;
    app_rhythm_spectrum_fn spectrum;
    void *spectrum_ctx;
    app_rhythm_tilt_fn tilt;
    void *tilt_ctx;
    app_rhythm_model_t model;
    /* Frozen copy of the model for the draw callback. The renderer may run the
     * callback after the tick that requested the repaint, and drawing live state
     * then paints outside the dirty rectangle that was just registered, leaving a
     * shard of the ball behind. */
    app_rhythm_model_t draw;
    void *timer;
    /* Rolling damage per region. Slot `damage_next` is the current frame; every
     * submission is the union of all filled slots, so the area dirtied two frames
     * ago is still dirtied now. */
    gsp_rect_t needle_damage[APP_RHYTHM_DAMAGE_FRAMES];
    gsp_rect_t ball_damage[APP_RHYTHM_DAMAGE_FRAMES];
    int damage_next;
    int damage_filled;
    gsp_rect_t pending_rect;
    bool pending_valid;
    float radius_cache[APP_RHYTHM_BANDS];
    /* Fan centre the last repaint was asked for. Compared against the model so a
     * sub-pixel drift does not repaint the whole fan. */
    float arc_drawn;
    /* Catch flash the last repaint was asked for, so the fade is repainted frame by
     * frame and the frame that ends it still clears the last of it. */
    float flash_drawn;
    uint32_t bands;
    int64_t last_tick_us;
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

/* Blends fg over dst in RGB565 with a 0..256 coverage. Doing the mix per channel
 * is what removes the staircase; a hard put_pixel made every diagonal needle a
 * visible row of steps. */
static inline uint16_t blend565(uint16_t dst, uint16_t fg, uint32_t alpha)
{
    if (alpha == 0) {
        return dst;
    }
    if (alpha >= 256u) {
        return fg;
    }
    const uint32_t inv = 256u - alpha;
    const uint32_t dr = (dst >> 11) & 0x1Fu;
    const uint32_t dg = (dst >> 5) & 0x3Fu;
    const uint32_t db = dst & 0x1Fu;
    const uint32_t fr = (fg >> 11) & 0x1Fu;
    const uint32_t fg_g = (fg >> 5) & 0x3Fu;
    const uint32_t fb = fg & 0x1Fu;
    const uint32_t r = (dr * inv + fr * alpha) >> 8;
    const uint32_t g = (dg * inv + fg_g * alpha) >> 8;
    const uint32_t b = (db * inv + fb * alpha) >> 8;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline int clip_left(const canvas_clip_t *clip)
{
    return clip->origin_x;
}

static inline int clip_top(const canvas_clip_t *clip)
{
    return clip->origin_y;
}

static inline int clip_right(const canvas_clip_t *clip)
{
    return clip->origin_x + clip->width;
}

static inline int clip_bottom(const canvas_clip_t *clip)
{
    return clip->origin_y + clip->height;
}

static inline void blend_pixel(canvas_clip_t *clip, int x, int y, uint16_t color,
                               uint32_t alpha)
{
    if (x < clip_left(clip) || y < clip_top(clip) || x >= clip_right(clip) ||
        y >= clip_bottom(clip)) {
        return;
    }
    uint16_t *pixel = (uint16_t *)(clip->pixels +
                                   (size_t)(y - clip->origin_y) * clip->stride +
                                   (size_t)(x - clip->origin_x) * sizeof(uint16_t));
    *pixel = blend565(*pixel, color, alpha);
}

/* Flat background plus the bowl disc. Only the ~1 px band on the rim takes the
 * square root, so anti-aliasing the circle costs almost nothing. */
static void fill_field(canvas_clip_t *clip)
{
    const uint16_t outside = rgb(5, 8, 11);
    const uint16_t inside = rgb(12, 20, 27);
    const float inner = APP_RHYTHM_BOWL_R - 0.5f;
    const float outer = APP_RHYTHM_BOWL_R + 0.5f;
    const int32_t inner_sq = (int32_t)(inner * inner);
    const int32_t outer_sq = (int32_t)(outer * outer);
    for (uint16_t row = 0; row < clip->height; ++row) {
        uint16_t *line = (uint16_t *)(clip->pixels + (size_t)row * clip->stride);
        const int32_t dy = (int32_t)(clip->origin_y + row) - (int32_t)APP_RHYTHM_CY;
        for (uint16_t column = 0; column < clip->width; ++column) {
            const int32_t dx = (int32_t)(clip->origin_x + column) - (int32_t)APP_RHYTHM_CX;
            const int32_t distance_sq = dx * dx + dy * dy;
            if (distance_sq <= inner_sq) {
                line[column] = inside;
            } else if (distance_sq >= outer_sq) {
                line[column] = outside;
            } else {
                const float distance = sqrtf((float)distance_sq);
                const float coverage = outer - distance;
                line[column] = blend565(outside, inside, (uint32_t)(coverage * 256.0f));
            }
        }
    }
}

/* Anti-aliased capsule from a to b. Coverage is the analytic distance to the
 * segment, so the needles and the chained rim stay smooth at any angle. */
static void draw_capsule(canvas_clip_t *clip, float ax, float ay, float bx, float by,
                         float half_width, uint16_t color)
{
    int min_x = (int)floorf(fminf(ax, bx) - half_width - 1.0f);
    int max_x = (int)ceilf(fmaxf(ax, bx) + half_width + 1.0f);
    int min_y = (int)floorf(fminf(ay, by) - half_width - 1.0f);
    int max_y = (int)ceilf(fmaxf(ay, by) + half_width + 1.0f);
    if (min_x < clip_left(clip)) {
        min_x = clip_left(clip);
    }
    if (min_y < clip_top(clip)) {
        min_y = clip_top(clip);
    }
    if (max_x > clip_right(clip) - 1) {
        max_x = clip_right(clip) - 1;
    }
    if (max_y > clip_bottom(clip) - 1) {
        max_y = clip_bottom(clip) - 1;
    }
    const float vx = bx - ax;
    const float vy = by - ay;
    const float length_sq = vx * vx + vy * vy;
    for (int y = min_y; y <= max_y; ++y) {
        for (int x = min_x; x <= max_x; ++x) {
            const float px = (float)x + 0.5f - ax;
            const float py = (float)y + 0.5f - ay;
            float t = 0.0f;
            if (length_sq > 0.0001f) {
                t = (px * vx + py * vy) / length_sq;
                t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
            }
            const float dx = px - t * vx;
            const float dy = py - t * vy;
            const float coverage = half_width + 0.5f - sqrtf(dx * dx + dy * dy);
            if (coverage <= 0.0f) {
                continue;
            }
            const uint32_t alpha = coverage >= 1.0f ? 256u : (uint32_t)(coverage * 256.0f);
            blend_pixel(clip, x, y, color, alpha);
        }
    }
}

static uint16_t needle_color(float amplitude)
{
    float t = amplitude < 0.0f ? 0.0f : (amplitude > 1.0f ? 1.0f : amplitude);
    const float r = 31.0f + (255.0f - 31.0f) * t;
    const float g = 111.0f + (76.0f - 111.0f) * t;
    const float b = 139.0f + (1.0f - 139.0f) * t;
    return rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

/* A ring with analytic coverage: one distance per pixel in the band, so the edge is
 * a true circle and every pixel is blended exactly once. Chaining capsules instead
 * gave two visible flaws: the 96-gon scalloped the radius by 0.12 px, and the two
 * capsules meeting at each joint blended the same edge pixel twice, which left a
 * periodic bright dot every 3.75 degrees. Cheap because the squared-distance test
 * rejects everything outside the band before the square root.
 */
static void draw_ring(canvas_clip_t *clip, float radius, float half_width, uint16_t color)
{
    const float reach = half_width + 0.5f;
    const float inner_sq = (radius - reach) * (radius - reach);
    const float outer_sq = (radius + reach) * (radius + reach);
    int min_x = (int)floorf(APP_RHYTHM_CX - radius - reach);
    int max_x = (int)ceilf(APP_RHYTHM_CX + radius + reach);
    int min_y = (int)floorf(APP_RHYTHM_CY - radius - reach);
    int max_y = (int)ceilf(APP_RHYTHM_CY + radius + reach);
    if (min_x < clip_left(clip)) {
        min_x = clip_left(clip);
    }
    if (min_y < clip_top(clip)) {
        min_y = clip_top(clip);
    }
    if (max_x > clip_right(clip) - 1) {
        max_x = clip_right(clip) - 1;
    }
    if (max_y > clip_bottom(clip) - 1) {
        max_y = clip_bottom(clip) - 1;
    }
    for (int y = min_y; y <= max_y; ++y) {
        const float dy = (float)y + 0.5f - APP_RHYTHM_CY;
        const float dy_sq = dy * dy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - APP_RHYTHM_CX;
            const float distance_sq = dx * dx + dy_sq;
            if (distance_sq < inner_sq || distance_sq > outer_sq) {
                continue;
            }
            const float coverage = reach - fabsf(sqrtf(distance_sq) - radius);
            if (coverage <= 0.0f) {
                continue;
            }
            const uint32_t alpha = coverage >= 1.0f ? 256u : (uint32_t)(coverage * 256.0f);
            blend_pixel(clip, x, y, color, alpha);
        }
    }
}

/* The live stretch of the rim: a solid core wider than the base track, with a soft
 * falloff outside it so the arc reads as glowing rather than as a painted band.
 * Core and halo are one pass, because a second scan over the same annulus costs more
 * than the blend it adds. The halo reaches further inward than outward; the header
 * says why, and it is the reason the ink never depends on which clip draws it.
 *
 * Both ends are a straight radial cut, anti-aliased over one pixel by the cross
 * product against the end directions. A 7 degree fade was tried first and read as a
 * ragged end rather than a clean one: the tail's small alphas step through only a few
 * RGB565 levels, so the ring under them looked chewed. The cut is perpendicular to
 * the arc, i.e. radial, so it lines up with the last needle's axis.
 *
 * Two things keep this cheap enough for a 42 fps frame. The per-row scan visits only
 * the annulus's x intervals, clipped to the wedge's own x range for that row, which
 * the two end rays bound with one linear inequality each; walking the wedge's
 * bounding box instead visits about ten times the pixels for the same result, and on
 * the device that was 4 fps. And the cut is a cross product, not an atan2 per pixel:
 * an atan2 in that loop cost 12 ms a frame. The span is always 60 degrees, well under
 * half a turn, so the two end rays bound the wedge on their own. */
static void draw_rim_arc(canvas_clip_t *clip, const app_rhythm_model_t *model)
{
    const float radius = APP_RHYTHM_BOWL_R;
    const float core = APP_RHYTHM_ARC_ACTIVE_HALF_W;
    /* A catch lights the whole live stretch for a moment. Only the colour and the
     * glow's strength change: widening the stroke would push ink past the fan's own
     * dirty rectangle and bring back the clipped-glow flicker. */
    const float flash = model->flash;
    const uint16_t color =
        flash > 0.0f
            ? blend565(rgb(25, 211, 255), rgb(255, 255, 255),
                       (uint32_t)(flash * 0.85f * 256.0f))
            : rgb(25, 211, 255);
    /* The half pixel turns the reach into an anti-aliased edge at zero alpha. */
    const float reach_in = APP_RHYTHM_ARC_GLOW_IN + 0.5f;
    const float reach_out = APP_RHYTHM_ARC_GLOW_OUT + 0.5f;
    const float inner_sq = (radius - reach_in) * (radius - reach_in);
    const float outer_sq = (radius + reach_out) * (radius + reach_out);
    const float limit = radius + (reach_in > reach_out ? reach_in : reach_out);
    const float span = APP_RHYTHM_ANGLE_MAX - APP_RHYTHM_ANGLE_MIN;
    const float from = model->arc_deg - span * 0.5f;
    const float to = model->arc_deg + span * 0.5f;
    const float from_rad = from * APP_RHYTHM_DEG_TO_RAD;
    const float to_rad = to * APP_RHYTHM_DEG_TO_RAD;
    const float from_x = cosf(from_rad);
    const float from_y = sinf(from_rad);
    const float to_x = cosf(to_rad);
    const float to_y = sinf(to_rad);
    /* Cross product over the radius is the distance past an end in pixels, so the
     * cut lands on a half-pixel edge exactly where the end direction points. */
    const float edge_scale = 1.0f / radius;
    /* Bounding box of the wedge, sampled on both edges: the inner edge is not inside
     * the outer one's box near the ends, and leaving it out chopped the stroke along
     * a horizontal line for about eight degrees at each end. The direction is rotated
     * by a constant step rather than evaluated per sample. */
    float box_min_x = APP_RHYTHM_CX + limit;
    float box_max_x = APP_RHYTHM_CX - limit;
    float box_min_y = APP_RHYTHM_CY + limit;
    float box_max_y = APP_RHYTHM_CY - limit;
    const float step_c = cosf(0.5f * APP_RHYTHM_DEG_TO_RAD);
    const float step_s = sinf(0.5f * APP_RHYTHM_DEG_TO_RAD);
    const int samples = (int)((to - from) * 2.0f) + 1;
    float ux = from_x;
    float uy = from_y;
    for (int i = 0; i <= samples; ++i) {
        for (int k = 0; k < 2; ++k) {
            const float r = k == 0 ? radius + reach_out : radius - reach_in;
            const float px = APP_RHYTHM_CX + ux * r;
            const float py = APP_RHYTHM_CY + uy * r;
            box_min_x = px < box_min_x ? px : box_min_x;
            box_max_x = px > box_max_x ? px : box_max_x;
            box_min_y = py < box_min_y ? py : box_min_y;
            box_max_y = py > box_max_y ? py : box_max_y;
        }
        const float next_x = ux * step_c - uy * step_s;
        uy = ux * step_s + uy * step_c;
        ux = next_x;
    }
    int min_x = (int)floorf(box_min_x);
    int max_x = (int)ceilf(box_max_x);
    int min_y = (int)floorf(box_min_y);
    int max_y = (int)ceilf(box_max_y);
    if (min_x < clip_left(clip)) {
        min_x = clip_left(clip);
    }
    if (min_y < clip_top(clip)) {
        min_y = clip_top(clip);
    }
    if (max_x > clip_right(clip) - 1) {
        max_x = clip_right(clip) - 1;
    }
    if (max_y > clip_bottom(clip) - 1) {
        max_y = clip_bottom(clip) - 1;
    }
    /* The halo sits at a little over half the core's brightness, which is what reads
     * as a glow rather than as a thicker line; a catch pushes it up toward the core. */
    const float glow = 0.55f + 0.4f * flash;
    for (int y = min_y; y <= max_y; ++y) {
        const float dy = (float)y + 0.5f - APP_RHYTHM_CY;
        const float dy_sq = dy * dy;
        if (dy_sq >= outer_sq) {
            continue;
        }
        const float dx_outer = sqrtf(outer_sq - dy_sq);
        float span_lo[2] = {APP_RHYTHM_CX - dx_outer, 0.0f};
        float span_hi[2] = {APP_RHYTHM_CX + dx_outer, 0.0f};
        int spans = 1;
        if (dy_sq <= inner_sq) {
            const float dx_inner = sqrtf(inner_sq - dy_sq);
            span_lo[0] = APP_RHYTHM_CX - dx_outer;
            span_hi[0] = APP_RHYTHM_CX - dx_inner;
            span_lo[1] = APP_RHYTHM_CX + dx_inner;
            span_hi[1] = APP_RHYTHM_CX + dx_outer;
            spans = 2;
        }
        /* The wedge's x range on this row. Each end ray is a half-plane, so on a
         * fixed row it becomes one linear bound on x; the pair of them is the wedge
         * because a 60 degree span is always shorter than half a turn. */
        float row_lo = -limit;
        float row_hi = limit;
        if (from_y > 1e-6f) {
            const float bound = from_x * dy / from_y;
            row_hi = bound < row_hi ? bound : row_hi;
        } else if (from_y < -1e-6f) {
            const float bound = from_x * dy / from_y;
            row_lo = bound > row_lo ? bound : row_lo;
        } else if (from_x * dy < 0.0f) {
            continue;
        }
        if (to_y > 1e-6f) {
            const float bound = to_x * dy / to_y;
            row_lo = bound > row_lo ? bound : row_lo;
        } else if (to_y < -1e-6f) {
            const float bound = to_x * dy / to_y;
            row_hi = bound < row_hi ? bound : row_hi;
        } else if (-to_x * dy < 0.0f) {
            continue;
        }
        for (int s = 0; s < spans; ++s) {
            float lo = span_lo[s];
            float hi = span_hi[s];
            const float wedge_lo = APP_RHYTHM_CX + row_lo;
            const float wedge_hi = APP_RHYTHM_CX + row_hi;
            lo = lo > wedge_lo ? lo : wedge_lo;
            hi = hi < wedge_hi ? hi : wedge_hi;
            /* One pixel of slack so the cut's anti-aliasing survives the clamp. */
            int xa = (int)floorf(lo) - 1;
            int xb = (int)ceilf(hi) + 1;
            if (xa < min_x) {
                xa = min_x;
            }
            if (xb > max_x) {
                xb = max_x;
            }
            for (int x = xa; x <= xb; ++x) {
                const float dx = (float)x + 0.5f - APP_RHYTHM_CX;
                const float distance = sqrtf(dx * dx + dy_sq);
                const float off = fabsf(distance - radius);
                /* The halo ramps out to a different distance on each side of the rim,
                 * so its slope changes where it meets the core. */
                const float reach_side = distance < radius ? reach_in : reach_out;
                float coverage = core + 0.5f - off;
                if (coverage < 0.0f) {
                    coverage = 0.0f;
                } else if (coverage > 1.0f) {
                    coverage = 1.0f;
                }
                if (off < reach_side) {
                    const float soft = glow * (1.0f - off / reach_side);
                    coverage = soft > coverage ? soft : coverage;
                }
                if (coverage <= 0.0f) {
                    continue;
                }
                /* One pixel of anti-aliasing across each radial cut, and nothing
                 * beyond it: the arc stops where the fan stops. */
                const float cut_in = (from_x * dy - from_y * dx) * edge_scale + 0.5f;
                const float cut_out = (to_y * dx - to_x * dy) * edge_scale + 0.5f;
                float edge = cut_in < cut_out ? cut_in : cut_out;
                if (edge <= 0.0f) {
                    continue;
                }
                if (edge > 1.0f) {
                    edge = 1.0f;
                }
                const float alpha_f = coverage * edge;
                blend_pixel(clip, x, y, color,
                            alpha_f >= 1.0f ? 256u : (uint32_t)(alpha_f * 256.0f));
            }
        }
    }
}
/* What the field has to say with colour is one thing: which stretch of the ring is
 * live. So the rail the comb stands on is drawn at background weight, the rim's full
 * circle is a dim track showing where the reflection arc can travel, and only the
 * fan's own span is drawn bright, wider than the track and glowing. The arc is
 * painted last so neither the needles nor the ball can dull the one mark that decides
 * whether a catch counts. */
static void draw_bowl(canvas_clip_t *clip, const app_rhythm_model_t *model)
{
    draw_ring(clip, APP_RHYTHM_NEEDLE_BASE_R, APP_RHYTHM_NEEDLE_HALF_W, rgb(20, 82, 100));
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        const float angle = app_rhythm_needle_angle(model, i) * APP_RHYTHM_DEG_TO_RAD;
        const float dir_x = cosf(angle);
        const float dir_y = sinf(angle);
        const float base_x = APP_RHYTHM_CX + dir_x * APP_RHYTHM_NEEDLE_BASE_R;
        const float base_y = APP_RHYTHM_CY + dir_y * APP_RHYTHM_NEEDLE_BASE_R;
        const float tip_x = APP_RHYTHM_CX + dir_x * model->radius[i];
        const float tip_y = APP_RHYTHM_CY + dir_y * model->radius[i];
        draw_capsule(clip, base_x, base_y, tip_x, tip_y, APP_RHYTHM_NEEDLE_HALF_W,
                     needle_color(model->amp[i]));
    }
    draw_ring(clip, APP_RHYTHM_BOWL_R, APP_RHYTHM_ARC_HALF_W, rgb(17, 64, 78));
    draw_rim_arc(clip, model);
}


/* Two-tone disc with both edges anti-aliased: the outer rim fades into the
 * background and the body fades into the rim. */
static void draw_ball(canvas_clip_t *clip, float ball_x, float ball_y)
{
    const uint16_t body = rgb(242, 246, 250);
    const uint16_t rim = rgb(255, 76, 1);
    const float body_r = APP_RHYTHM_BALL_R - APP_RHYTHM_BALL_RIM_W;
    const int min_x = (int)floorf(ball_x - APP_RHYTHM_BALL_R - 1.0f);
    const int max_x = (int)ceilf(ball_x + APP_RHYTHM_BALL_R + 1.0f);
    const int min_y = (int)floorf(ball_y - APP_RHYTHM_BALL_R - 1.0f);
    const int max_y = (int)ceilf(ball_y + APP_RHYTHM_BALL_R + 1.0f);
    for (int y = min_y; y <= max_y; ++y) {
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - ball_x;
            const float dy = (float)y + 0.5f - ball_y;
            const float distance = sqrtf(dx * dx + dy * dy);
            const float outer = APP_RHYTHM_BALL_R + 0.5f - distance;
            if (outer <= 0.0f) {
                continue;
            }
            const float inner = body_r + 0.5f - distance;
            const uint32_t inner_alpha =
                inner <= 0.0f ? 0u : (inner >= 1.0f ? 256u : (uint32_t)(inner * 256.0f));
            const uint16_t color = blend565(rim, body, inner_alpha);
            const uint32_t outer_alpha =
                outer >= 1.0f ? 256u : (uint32_t)(outer * 256.0f);
            blend_pixel(clip, x, y, color, outer_alpha);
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
    fill_field(&clip);
    draw_bowl(&clip, &state->draw);
    draw_ball(&clip, state->draw.ball_x, state->draw.ball_y);
}

/* Canvas-local rectangle from float edges, clamped to the field and guaranteed
 * to keep a non-empty interior because the renderer rejects empty dirty rects. */
static gsp_rect_t bounds_rect(float x1, float y1, float x2, float y2)
{
    int32_t left = (int32_t)floorf(x1);
    int32_t top = (int32_t)floorf(y1);
    int32_t right = (int32_t)ceilf(x2);
    int32_t bottom = (int32_t)ceilf(y2);
    left = left < 0 ? 0 : left;
    top = top < 0 ? 0 : top;
    right = right > APP_RHYTHM_FIELD_W ? APP_RHYTHM_FIELD_W : right;
    bottom = bottom > APP_RHYTHM_FIELD_H ? APP_RHYTHM_FIELD_H : bottom;
    if (right <= left) {
        right = left + 1 < APP_RHYTHM_FIELD_W ? left + 1 : APP_RHYTHM_FIELD_W;
    }
    if (bottom <= top) {
        bottom = top + 1 < APP_RHYTHM_FIELD_H ? top + 1 : APP_RHYTHM_FIELD_H;
    }
    return (gsp_rect_t) {
        .x1 = (int16_t)left,
        .y1 = (int16_t)top,
        .x2 = (int16_t)right,
        .y2 = (int16_t)bottom,
    };
}

static gsp_rect_t rect_union(gsp_rect_t a, gsp_rect_t b)
{
    return (gsp_rect_t) {
        .x1 = a.x1 < b.x1 ? a.x1 : b.x1,
        .y1 = a.y1 < b.y1 ? a.y1 : b.y1,
        .x2 = a.x2 > b.x2 ? a.x2 : b.x2,
        .y2 = a.y2 > b.y2 ? a.y2 : b.y2,
    };
}

/* Short-way difference of two fan centres in degrees, -180..180. Both are folded
 * into 0..360, so one step each way is enough. */
static float arc_delta(float a, float b)
{
    float d = a - b;
    if (d > 180.0f) {
        d -= 360.0f;
    } else if (d < -180.0f) {
        d += 360.0f;
    }
    return d;
}

/* Tight bounds of the needle fan, so the dirty rect covers it instead of a
 * full-width band. The 60 degree fan is 205 px wide and 50 px tall.
 *
 * The outer sample is the rim, plus the rect margin; that radius is also where the
 * arc's halo stops being drawn, because the draw callback only ever paints inside
 * the rect it was handed. Growing the sample to the halo's full reach instead made
 * the fan four rows taller and cost six frames a second (42 -> 35 measured): the
 * present path spends about 1.1 us per pixel, twice the drawing rate, so a few
 * thousand extra pixels per frame are not free. */
static gsp_rect_t needle_bounds(const app_rhythm_model_t *model)
{
    float x1 = 1e9f;
    float y1 = 1e9f;
    float x2 = -1e9f;
    float y2 = -1e9f;
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        const float angle = app_rhythm_needle_angle(model, i) * APP_RHYTHM_DEG_TO_RAD;
        const float dir_x = cosf(angle);
        const float dir_y = sinf(angle);
        const float radius[2] = {APP_RHYTHM_BOWL_R, model->radius[i]};
        for (int k = 0; k < 2; ++k) {
            const float px = APP_RHYTHM_CX + dir_x * radius[k];
            const float py = APP_RHYTHM_CY + dir_y * radius[k];
            x1 = fminf(x1, px);
            x2 = fmaxf(x2, px);
            y1 = fminf(y1, py);
            y2 = fmaxf(y2, py);
        }
    }
    return bounds_rect(x1 - APP_RHYTHM_RECT_MARGIN, y1 - APP_RHYTHM_RECT_MARGIN,
                       x2 + APP_RHYTHM_RECT_MARGIN, y2 + APP_RHYTHM_RECT_MARGIN);
}

static gsp_rect_t ball_bounds(float ball_x, float ball_y)
{
    const float margin = APP_RHYTHM_BALL_R + 1.0f;
    return bounds_rect(ball_x - margin, ball_y - margin, ball_x + margin, ball_y + margin);
}

static void invalidate(struct app_rhythm *state, gsp_rect_t rect)
{
    const esp_gsp_err_t err =
        esp_gsp_canvas_invalidate_dirty(state->ui, GSP_RHYTHM_BIND_FIELD, rect);
    if (err != ESP_GSP_OK) {
        /* A refused request leaves the previous frame on screen until that area is
         * dirtied again, which shows up as a shard of the ball's orange rim stuck
         * to the arc. Keep the area and fold it into the next tick. */
        state->last_error = err;
        state->pending_rect =
            state->pending_valid ? rect_union(state->pending_rect, rect) : rect;
        state->pending_valid = true;
    }
    ++state->bands;
}

static void rhythm_tick(esp_gsp_handle_t ui, void *ctx)
{
    struct app_rhythm *state = ctx;
    /* The timer runs on the render task, which can miss periods while a frame is
     * being presented. Integrating the nominal period would then move the ball
     * slower than the surface it is standing on, so take the real interval. */
    const int64_t now_us = esp_timer_get_time();
    const float dt = state->last_tick_us ? (float)(now_us - state->last_tick_us) * 1e-6f
                                         : APP_RHYTHM_TICK_S;
    state->last_tick_us = now_us;
    /* The producer may return false without filling the buffer, so zero it. */
    float bands[APP_RHYTHM_BANDS] = {0};
    const bool active = state->spectrum ? state->spectrum(bands, APP_RHYTHM_BANDS,
                                                          state->spectrum_ctx)
                                        : false;
    const app_rhythm_spectrum_t spectrum = {
        .bands = bands,
        .count = APP_RHYTHM_BANDS,
        .active = active,
    };
    app_rhythm_model_set_spectrum(&state->model, &spectrum);
    /* The fan follows the device: the tilt source reports where "down" is on the
     * panel, and the model eases the fan's centre there. A false reading holds the
     * fan, which is what a device with no IMU does for its whole life. */
    const float arc_before = state->model.arc_deg;
    float arc_target = arc_before;
    const bool tilted = state->tilt ? state->tilt(&arc_target, state->tilt_ctx) : false;
    app_rhythm_model_aim(&state->model, tilted, arc_target, dt);
    /* Only a move worth seeing is worth repainting: a resting device reports a
     * target that wobbles by a fraction of a degree, and repainting the fan for
     * that would spend the frame budget on nothing. */
    const float arc_step = arc_delta(state->model.arc_deg, state->arc_drawn);
    const bool arc_moved = fabsf(arc_step) >= APP_RHYTHM_ARC_REDRAW_DEG;
    if (arc_moved) {
        state->arc_drawn = state->model.arc_deg;
    }
    app_rhythm_model_step(&state->model, dt);
    memcpy(&state->draw, &state->model, sizeof(state->draw));

    /* The flash is lit ink like the needles, so it dirties the same rectangle. */
    const bool flash_moved = state->model.flash != state->flash_drawn;
    state->flash_drawn = state->model.flash;

    bool needles_moved = arc_moved || flash_moved;
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        if (fabsf(state->model.radius[i] - state->radius_cache[i]) >= 0.25f) {
            needles_moved = true;
        }
        state->radius_cache[i] = state->model.radius[i];
    }

    const gsp_rect_t needle_now = needle_bounds(&state->model);
    const gsp_rect_t ball_now = ball_bounds(state->model.ball_x, state->model.ball_y);
    state->needle_damage[state->damage_next] = needle_now;
    state->ball_damage[state->damage_next] = ball_now;
    if (state->damage_filled < APP_RHYTHM_DAMAGE_FRAMES) {
        ++state->damage_filled;
    }
    gsp_rect_t needle = needle_now;
    gsp_rect_t ball_union = ball_now;
    for (int i = 0; i < state->damage_filled; ++i) {
        needle = rect_union(needle, state->needle_damage[i]);
        ball_union = rect_union(ball_union, state->ball_damage[i]);
    }
    state->damage_next = (state->damage_next + 1) % APP_RHYTHM_DAMAGE_FRAMES;

    if (state->pending_valid) {
        /* A request the renderer refused outright; it still owes a repaint. */
        needle = rect_union(needle, state->pending_rect);
        needles_moved = true;
        state->pending_valid = false;
    }

    /* A present costs ~9 ms whatever its area, while drawing costs ~0.5 us per
     * pixel, so merging two regions is worth it as long as the union wastes less
     * than that. While the ball is over the fan the waste is small; when it flies
     * to the middle, two presents are cheaper than one big repaint. */
    if (needles_moved) {
        const gsp_rect_t both = rect_union(needle, ball_union);
        const int32_t both_px =
            (int32_t)(both.x2 - both.x1) * (int32_t)(both.y2 - both.y1);
        const int32_t used_px =
            (int32_t)(needle.x2 - needle.x1) * (int32_t)(needle.y2 - needle.y1) +
            (int32_t)(ball_union.x2 - ball_union.x1) *
                (int32_t)(ball_union.y2 - ball_union.y1);
        if (both_px - used_px <= APP_RHYTHM_MERGE_WASTE_PX) {
            invalidate(state, both);
        } else {
            invalidate(state, needle);
            invalidate(state, ball_union);
        }
    } else {
        invalidate(state, ball_union);
    }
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
    state->arc_drawn = state->model.arc_deg;
    memcpy(&state->draw, &state->model, sizeof(state->draw));
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        state->radius_cache[i] = state->model.radius[i];
    }
    esp_gsp_err_t err = esp_gsp_canvas_set_draw_cb(ui, GSP_RHYTHM_BIND_FIELD, canvas_draw, state);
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

esp_gsp_err_t app_rhythm_set_tilt(app_rhythm_handle_t handle, app_rhythm_tilt_fn tilt,
                                  void *tilt_ctx)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    handle->tilt = tilt;
    handle->tilt_ctx = tilt_ctx;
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
        .arc_deg = handle->model.arc_deg,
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
