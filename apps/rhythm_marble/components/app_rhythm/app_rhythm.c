// SPDX-License-Identifier: Apache-2.0

#include "app_rhythm.h"
#include "app_rhythm_text.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The Canvas bind index is scene-local, so gspc hides raw IDs unless asked.
 * This app ships a single scene, which makes the mapping unambiguous. */
#define GSP_BUNDLE_ENABLE_RAW_IDS
#include "bundle_gsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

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
/* Catch spark: a ring and six small sparks expanding from the struck needle tip.
 * The effect lives for 0.26 s and is contained in the ball's own dirty box, so it
 * costs no extra present. */
#define APP_RHYTHM_HIT_FX_S 0.26f
#define APP_RHYTHM_HIT_FX_R 22.0f
/* Break burst: a non-arc contact clears the combo and fires a small orange ring
 * with debris from the contact point. Its size grows with the lost combo. */
#define APP_RHYTHM_MISS_FX_S 0.34f
#define APP_RHYTHM_MISS_FX_R 32.0f
/* Consecutive-catch counter: 5x7 vector digits (three at most) plus a fading
 * "+k" suffix, just below the cover disc between the cover and the deepest tip. */
#define APP_RHYTHM_COUNTER_PX 3
#define APP_RHYTHM_COUNTER_Y 356.0f
/* How long the "+k" gain tag lingers and fades. The alpha is quantised to this
 * many levels so the fade costs only a few small presents instead of one per
 * frame, and the committed count rolls over when the tag reaches zero. */
#define APP_RHYTHM_GAIN_FADE_S 0.60f
#define APP_RHYTHM_GAIN_FADE_STEPS 5
/* The game page keeps the cover disc as a dim backdrop layer: same circle, same
 * place, low opacity so it reads as wallpaper behind the bowl instead of
 * competing with the needles and the ball. The player page keeps it at full
 * strength. */
#define APP_RHYTHM_GAME_WASH_OPACITY 110u
#define APP_RHYTHM_GAME_COVER_OPACITY 72u

/* Two pages. The first is the game: the bowl, the ball, and the comb. The second
 * is the player, brought in by a horizontal swipe, laid out like the fleet game
 * page: one ring around the panel, a play/pause button in the middle, and three
 * neon polar strings around it that follow the spectrum.
 *
 * Both pages draw the same outer ring on the bowl rim, so turning the page leaves
 * it in place; the player paints its progress arc over that ring and the comb and
 * rim arc belong to the game alone. A full repaint at this present rate costs a
 * fifth of a second, which would read as a freeze between two pages that are
 * otherwise identical.
 *
 * The strings are the only thing that changes every frame on the player page.
 * The static backdrop (gradient field, track wash, base ring and the dim track
 * of the progress rim) is prerendered once per track into a PSRAM cache, so the
 * draw callback starts every clip with a row copy instead of recomputing the
 * gradient and the wash per pixel; only the string band (a 280x280 box around
 * the ring) is dirtied each tick. */
/* Player page geometry follows the fleet music page: a thin 4 px progress arc
 * runs on the panel rim and the cover disc sits at the centre. The play/pause
 * glyph is a translucent dark disc over the cover, so it reads the same at rest
 * as while lit. */
#define APP_RHYTHM_PLAY_R 31.0f
#define APP_RHYTHM_PLAY_HIT 56.0f
#define APP_RHYTHM_COVER_R 90.0f
/* Neon polar strings: three closed curves around the cover. r(theta) is a sum of
 * two integer-harmonic sines so every curve closes on itself; the base radius
 * leaves room for the full amplitude and its radial glow inside the cover ring
 * and outside the cover disc. */
#define APP_RHYTHM_STRINGS 3
#define APP_RHYTHM_STRING_BASE_R 116.0f
#define APP_RHYTHM_STRING_MAX_AMP 19.0f
#define APP_RHYTHM_STRING_FLOOR 0.035f
/* Base radius + full amplitude + glow reach: the square box around the ring is
 * 280x280 and sits clear of the progress arc (BOWL_R 228). */
#define APP_RHYTHM_STRING_REACH 140.0f
#define APP_RHYTHM_STRING_BOX 280
/* Curve samples: one per degree, interpolated per pixel from a fixed table. */
#define APP_RHYTHM_STRING_STEPS 360
/* Radius samples per turn for the draw-time curve table: 4 per degree, which
 * keeps the linear error far below 1/16 px even at full amplitude. */
#define APP_RHYTHM_STRING_EXP_STEPS 1440
#define APP_RHYTHM_SIN_STEPS 720
/* Radial glow is a 9-tap profile (offsets -4..+4 px) stored at 1/16 px steps,
 * so the per-pixel lookup is an integer index with linear interpolation. */
#define APP_RHYTHM_STRING_GLOW_HALF 4.5f
#define APP_RHYTHM_STRING_GLOW_SPAN 72
#define APP_RHYTHM_STRING_GLOW_TABLE (2 * APP_RHYTHM_STRING_GLOW_SPAN + 1)
#define APP_RHYTHM_STRING_ATTACK_S 0.040f
#define APP_RHYTHM_STRING_RELEASE_S 0.240f
/* Beat response: blend the group average with its loudest band, expand the
 * contrast of the resulting 0..1 energy, and let energy speed the phases up. The FFT publishes a new peak per band every 15 ms, so a raw beat
 * target carries frame-to-frame noise; the extra target low-pass keeps that
 * noise from turning into a visible 1 px twitch of the ring. */
#define APP_RHYTHM_STRING_TARGET_S 0.080f
#define APP_RHYTHM_STRING_PEAK_MIX 0.35f
#define APP_RHYTHM_STRING_CONTRAST 1.20f
#define APP_RHYTHM_STRING_SPEED_GAIN 0.60f
/* The progress ring is wider than the old 4.4 px stroke and its edge fades
 * over APP_RHYTHM_PROGRESS_SOFT pixels on each side with a smoothstep profile.
 * The wider, softer edge hides the sub-pixel steps of the head as it advances
 * and reads as a steady line instead of a shimmering one; the solid part still
 * spans the nominal half width, and the 50% contour stays on APP_RHYTHM_BOWL_R. */
#define APP_RHYTHM_PROGRESS_HALF_W 3.8f
#define APP_RHYTHM_PROGRESS_SOFT 1.6f
#define APP_RHYTHM_PROGRESS_HEAD_R 5.8f
/* Soft colour wash behind the cover disc, tinting the backdrop from a track's
 * palette the way the fleet page tints its background from the album art. */
#define APP_RHYTHM_WASH_R 168.0f
/* Top of the time line ("0:33 / 4:36") under the string ring. */
#define APP_RHYTHM_TIME_Y 416.0f
/* Long title/artist lines scroll horizontally instead of truncating: they run
 * once per period with a gap and start after a short readable pause. */
#define APP_RHYTHM_SCROLL_SPEED 26.0f
#define APP_RHYTHM_SCROLL_GAP 40.0f
#define APP_RHYTHM_SCROLL_PAUSE_S 1.5f
#define APP_RHYTHM_STATUS_PX 14
#define APP_RHYTHM_TITLE_PX 22
#define APP_RHYTHM_ARTIST_PX 15
#define APP_RHYTHM_STATUS_MAX_W 200
#define APP_RHYTHM_TITLE_MAX_W 250
#define APP_RHYTHM_ARTIST_MAX_W 260
#define APP_RHYTHM_STATUS_Y 26.0f
#define APP_RHYTHM_TITLE_Y 56.0f
#define APP_RHYTHM_ARTIST_Y 386.0f
/* Ring progress is repainted whenever the fill moves ~0.1 px along the
 * circumference (2*pi*228 px), which is below one tick of a five minute track,
 * so the arc advances every frame instead of stepping. */
#define APP_RHYTHM_PROGRESS_STEP 0.00008f
/* The progress head runs on the local tick clock; AVRCP position samples only
 * nudge its rate. A dead band absorbs the phone's one-second quantisation and
 * latency jitter; the ±3% rate clamp keeps the head moving evenly instead of
 * stop-and-go. A seek or a track change moves the head at APP_RHYTHM_PROGRESS_SEEK_STEP
 * per tick instead of jumping: every tick then dirties one small arc slice, so
 * a new song never needs a fragmented many-rectangle repaint of the whole rim. */
#define APP_RHYTHM_PROGRESS_DEADBAND_MS 600.0f
#define APP_RHYTHM_PROGRESS_SEEK_MS 3000.0f
#define APP_RHYTHM_PROGRESS_SEEK_STEP 0.07f
#define APP_RHYTHM_PROGRESS_RATE_MAX 0.03f
#define APP_RHYTHM_PROGRESS_CORRECT_S 10.0f
/* A progress invalidation can be absorbed while a frame is in flight, so the
 * arc's dirty rectangles are kept for several ticks and resubmitted like the
 * ball's. The player page runs slower than the game, so it carries one more
 * tick than APP_RHYTHM_DAMAGE_FRAMES. */
#define APP_RHYTHM_PROGRESS_DAMAGE_FRAMES 4
/* The volume card is inset from the panel edges so its corners stay inside the
 * round cell; a pull from the top edge opens it. */
#define APP_RHYTHM_CARD_X0 124.0f
#define APP_RHYTHM_CARD_X1 356.0f
#define APP_RHYTHM_CARD_Y0 34.0f
#define APP_RHYTHM_CARD_Y1 122.0f
#define APP_RHYTHM_CARD_R 20.0f
#define APP_RHYTHM_CARD_BAR_X0 174.0f
#define APP_RHYTHM_CARD_BAR_X1 330.0f
#define APP_RHYTHM_CARD_BAR_Y 78.0f
#define APP_RHYTHM_CARD_BAR_HALF_W 7.0f
#define APP_RHYTHM_CARD_KNOB_R 10.0f
#define APP_RHYTHM_CARD_BAR_HIT 20.0f
/* The volume card folds away on its own after this long without a touch. */
#define APP_RHYTHM_CARD_IDLE_US 3000000LL
/* A pull arms near the top edge and only opens the card once the finger has really
 * travelled downward, so brushing the glass cannot drop a panel over the field. A
 * swipe has to be long and mostly horizontal, so a scrub cannot turn a page. */
#define APP_RHYTHM_PULL_ZONE 60.0f
#define APP_RHYTHM_PULL_TRIGGER 26.0f
#define APP_RHYTHM_SWIPE_TRIGGER 55.0f
/* The player is polled five times a second, and a volume set is applied at most
 * sixteen times a second: a drag delivers a sample per touch frame, and the codec
 * write behind set_volume has no business running at that rate on this task. */
#define APP_RHYTHM_MEDIA_POLL_US 200000
#define APP_RHYTHM_VOLUME_APPLY_US 60000
/* After a local volume change the phone's echo is stale for a moment; ignoring it
 * for half a second keeps the knob from jumping back under the finger. */
#define APP_RHYTHM_VOLUME_ECHO_US 500000

/* Which gesture the finger is currently part of. Set on the first pressed sample
 * and cleared on release, because the observer reports samples, not transitions. */
enum app_rhythm_touch {
    APP_RHYTHM_TOUCH_IDLE = 0,
    APP_RHYTHM_TOUCH_SWIPE,
    APP_RHYTHM_TOUCH_PULL,
    APP_RHYTHM_TOUCH_SLIDER,
    APP_RHYTHM_TOUCH_BUTTON,
};

/* Per-pixel polar lookup for the string band: distance from the panel centre in
 * 1/16 px and angle at 16 steps per degree around the circle. Precomputed once
 * so the per-frame string pass never calls sqrt or atan2. */
typedef struct {
    uint16_t r16;
    uint16_t a16;
} string_polar_t;

/* Horizontal run of pixels in one row of the string box whose radius falls in
 * the band the strings can touch; the middle hole is where the cover disc sits. */
typedef struct {
    uint16_t x0;
    uint16_t x1;
    uint16_t h0;
    uint16_t h1;
} string_span_t;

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
    /* Rolling progress-arc damage, resubmitted for a few ticks so an
     * invalidation absorbed by an in-flight frame is retried. */
    gsp_rect_t progress_damage[APP_RHYTHM_PROGRESS_DAMAGE_FRAMES];
    int progress_damage_next;
    gsp_rect_t pending_rect;
    bool pending_valid;
    float radius_cache[APP_RHYTHM_BANDS];
    /* Fan centre the last repaint was asked for. Compared against the model so a
     * sub-pixel drift does not repaint the whole fan. */
    float arc_drawn;
    /* Catch flash the last repaint was asked for, so the fade is repainted frame by
     * frame and the frame that ends it still clears the last of it. */
    float flash_drawn;
    /* Counter state: the committed count and the pending "+k" tag with its fade
     * alpha, plus frozen copies for the draw callback. The heat value follows the
     * model's combo so the arc and the digits change colour together. */
    int combo_prev;
    int combo_base;
    int combo_gain;
    float combo_gain_age;
    uint32_t combo_gain_alpha;
    int combo_base_drawn;
    int combo_gain_drawn;
    uint32_t combo_gain_alpha_drawn;
    int combo_heat_drawn;
    /* Catch spark (game page only): the model reports where a needle was struck
     * and the renderer lets a ring and sparks expand from it. The drawn copy is
     * frozen like the model because the draw callback may run a tick later. */
    bool hit_fx;
    float hit_fx_x;
    float hit_fx_y;
    float hit_fx_age;
    float hit_fx_power;
    bool hit_fx_sweet;
    bool hit_fx_drawn;
    float hit_fx_drawn_x;
    float hit_fx_drawn_y;
    float hit_fx_drawn_age;
    float hit_fx_drawn_power;
    bool hit_fx_drawn_sweet;
    /* Break burst (game page only): fired when a non-arc contact clears the combo. */
    bool miss_fx;
    float miss_fx_x;
    float miss_fx_y;
    float miss_fx_age;
    int miss_fx_combo;
    bool miss_fx_drawn;
    float miss_fx_drawn_x;
    float miss_fx_drawn_y;
    float miss_fx_drawn_age;
    int miss_fx_drawn_combo;
    uint32_t bands;
    int64_t last_tick_us;
    esp_gsp_err_t last_error;

    /* Player page. Only the render task writes these: the tick and the pointer
     * observer both run there, so plain fields are enough and no lock is needed. */
    const app_rhythm_player_t *player;
    app_rhythm_media_t media;
    int64_t media_poll_us;
    int64_t volume_us;      /* when the last volume set was applied */
    float progress;         /* 0..1 fill the line shows */
    bool progress_synced;   /* progress holds a real baseline, not zero */
    bool progress_seeking;  /* easing toward a far target, one slice per tick */
    bool playing_drawn;
    int8_t btn_lit;         /* transport button under the finger, -1 for none */
    int8_t btn_lit_drawn;
    int volume_pending;     /* percent waiting for its codec write, -1 for none */
    uint8_t volume_drawn;
    bool wifi_drawn;        /* card status icon state currently painted */
    bool bt_drawn;
    /* Player string rings: energy per string (low/mid/high) and two harmonic
     * phases per string, advanced on the tick clock. */
    float string_energy[APP_RHYTHM_STRINGS];
    float string_target[APP_RHYTHM_STRINGS];
    float string_phase[APP_RHYTHM_STRINGS][2];
    uint16_t string_glow_base[APP_RHYTHM_STRING_GLOW_TABLE];
    uint16_t string_core_base[APP_RHYTHM_STRING_GLOW_TABLE];
    /* Per-tick string tables, rebuilt in the tick so the five canvas clips a
     * frame is split into all read the same frozen curve. The expanded table
     * holds the radius at 4 steps per degree (1/16 px units) so the pixel loop
     * does one lookup instead of interpolating; the colour tables pack three
     * 10-bit channel sums into one word so each hit is a single add. */
    int16_t string_curve[APP_RHYTHM_STRINGS][APP_RHYTHM_STRING_STEPS + 1];
    int16_t string_curve_exp[APP_RHYTHM_STRINGS][APP_RHYTHM_STRING_EXP_STEPS + 1];
    uint32_t string_col_tab[APP_RHYTHM_STRINGS][APP_RHYTHM_STRING_GLOW_TABLE];
    uint32_t string_col_core[APP_RHYTHM_STRING_GLOW_TABLE];
    string_polar_t *polar;  /* PSRAM: 280x280 radius/angle lookup for draw_strings */
    string_span_t *spans;   /* PSRAM: 280 row runs, rebuilt per tick for the live band */
    int string_row0;        /* first active row of spans, box-local */
    int string_row1;        /* one past the last active row */
    float span_rlo;         /* radial span of this tick's scan band, px */
    float span_rhi;
    uint16_t *bg_cache;     /* PSRAM: 480x480 prerendered player backdrop */
    uint32_t bg_track;      /* track id bg_cache was prerendered for */
    bool bg_ready;
    bool card_open;
    bool card_drawn;
    int64_t card_touch_us;  /* last touch while the card is open; 3 s idle closes it */
    bool page_player;       /* the page the user swiped to */
    bool page_drawn;        /* the page on screen */
    uint32_t cover_track;   /* track id whose palette the cover and wash paint */
    char time_drawn[24];    /* time line currently painted ("0:00 / 0:00") */
    rhythm_text_bitmap_t line_status;
    rhythm_text_bitmap_t line_title;
    rhythm_text_bitmap_t line_artist;
    bool title_scrollable;
    bool artist_scrollable;
    float title_scroll;
    float artist_scroll;
    float title_pause;
    float artist_pause;
    int title_offset_drawn;
    int artist_offset_drawn;
    /* Album art: the renderer owns the pixels and a tiny lock around the copy
     * from the cover task at the start and end of a track. */
    SemaphoreHandle_t cover_lock;
    uint16_t *cover_pixels;
    uint32_t cover_id;
    volatile uint32_t cover_gen;
    uint32_t cover_gen_seen;
    char status_shown[24];
    char title_shown[APP_RHYTHM_TEXT_BYTES];
    char artist_shown[APP_RHYTHM_TEXT_BYTES];
    volatile int8_t gesture_pending; /* 0 none, 1 next, -1 previous */
    bool touch_active;
    uint8_t touch_mode;
    float swipe_x0;
    float swipe_y0;
    bool swipe_fired;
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

/* Diagonal backdrop shared by both pages, matching the fleet music/selector
 * panels: near-black top-left to deep indigo bottom-right at 30 degrees. A flat
 * near-black field made the rings and buttons read as stickers on a debug frame
 * instead of layers over a lit panel. */
static void fill_field(canvas_clip_t *clip)
{
    for (uint16_t row = 0; row < clip->height; ++row) {
        uint16_t *line = (uint16_t *)(clip->pixels + (size_t)row * clip->stride);
        const uint32_t y = (uint32_t)(clip->origin_y + row);
        for (uint16_t column = 0; column < clip->width; ++column) {
            const uint32_t x = (uint32_t)(clip->origin_x + column);
            const uint32_t t = ((x * 128u + y * 222u) * 100u) >> 16; /* 0..255 */
            const uint32_t r = (t * 3u + 128u) >> 8;
            const uint32_t g = 1u + ((t * 3u + 128u) >> 8);
            const uint32_t b = 1u + ((t * 5u + 128u) >> 8);
            line[column] = (uint16_t)((r << 11) | (g << 5) | b);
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
static void draw_ring(canvas_clip_t *clip, float cx, float cy, float radius, float half_width,
                      uint16_t color)
{
    const float reach = half_width + 0.5f;
    const float inner_sq = (radius - reach) * (radius - reach);
    const float outer_sq = (radius + reach) * (radius + reach);
    int min_x = (int)floorf(cx - radius - reach);
    int max_x = (int)ceilf(cx + radius + reach);
    int min_y = (int)floorf(cy - radius - reach);
    int max_y = (int)ceilf(cy + radius + reach);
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
        const float dy = (float)y + 0.5f - cy;
        const float dy_sq = dy * dy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - cx;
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

/* One soft-edged ring with analytic coverage: the same circle as draw_ring, but
 * the edge fades over +/- `soft` px with a smoothstep profile instead of the
 * fixed 1 px linear ramp. Used for the player's progress ring so the wider
 * stroke blends into the backdrop without a hard staircase as it moves. */
static float soft_step(float x)
{
    x = x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
    return x * x * (3.0f - 2.0f * x);
}

static void draw_ring_soft(canvas_clip_t *clip, float cx, float cy, float radius,
                           float half_width, float soft, uint16_t color)
{
    const float reach = half_width + soft;
    const float inner_sq = (radius - reach) * (radius - reach);
    const float outer_sq = (radius + reach) * (radius + reach);
    int min_x = (int)floorf(cx - radius - reach - 1.0f);
    int max_x = (int)ceilf(cx + radius + reach + 1.0f);
    int min_y = (int)floorf(cy - radius - reach - 1.0f);
    int max_y = (int)ceilf(cy + radius + reach + 1.0f);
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
    const float span = 2.0f * soft;
    for (int y = min_y; y <= max_y; ++y) {
        const float dy = (float)y + 0.5f - cy;
        const float dy_sq = dy * dy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - cx;
            const float distance_sq = dx * dx + dy_sq;
            if (distance_sq <= inner_sq || distance_sq >= outer_sq) {
                continue;
            }
            const float alpha_f = soft_step((reach - fabsf(sqrtf(distance_sq) - radius)) / span);
            if (alpha_f <= 0.0f) {
                continue;
            }
            blend_pixel(clip, x, y, color,
                        alpha_f >= 1.0f ? 256u : (uint32_t)(alpha_f * 256.0f));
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
     * dirty rectangle and bring back the clipped-glow flicker. The middle of the
     * arc is a sweet zone painted gold; the arc warms toward gold with the combo so
     * a chain of catches is readable from the rim alone. */
    const float flash = model->flash;
    float combo_heat = (float)model->combo / (float)APP_RHYTHM_COMBO_MAX;
    combo_heat = combo_heat > 1.0f ? 1.0f : combo_heat;
    const uint16_t cyan = rgb(25, 211, 255);
    const uint16_t warm = rgb(255, 194, 64);
    const uint16_t gold = rgb(255, 230, 136);
    const uint16_t base_color =
        blend565(cyan, warm, (uint32_t)(combo_heat * 0.55f * 256.0f));
    const float center_rad = model->arc_deg * APP_RHYTHM_DEG_TO_RAD;
    const float sweet_cx = cosf(center_rad);
    const float sweet_cy = sinf(center_rad);
    const float sweet_cos_in =
        cosf((APP_RHYTHM_SWEET_HALF_DEG - 1.0f) * APP_RHYTHM_DEG_TO_RAD);
    const float sweet_cos_out =
        cosf((APP_RHYTHM_SWEET_HALF_DEG + 1.0f) * APP_RHYTHM_DEG_TO_RAD);
    const float sweet_span_cos = sweet_cos_in - sweet_cos_out;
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
     * as a glow rather than as a thicker line; a catch pushes it up toward the core
     * and a growing combo keeps it warm. */
    float glow = 0.50f + 0.35f * flash + 0.20f * combo_heat;
    glow = glow > 0.95f ? 0.95f : glow;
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
                /* Projection onto the arc's centre direction gives the angle
                 * off-centre with no atan2: the sweet zone is the stretch where
                 * that cosine clears the zone's own half angle. */
                const float inv_distance = distance > 0.0001f ? 1.0f / distance : 0.0f;
                const float along = (dx * sweet_cx + dy * sweet_cy) * inv_distance;
                float sweet = (along - sweet_cos_out) / sweet_span_cos;
                sweet = sweet < 0.0f ? 0.0f : (sweet > 1.0f ? 1.0f : sweet);
                const uint16_t ring_color =
                    blend565(base_color, gold, (uint32_t)(sweet * 256.0f));
                const uint16_t pixel_color =
                    flash > 0.0f
                        ? blend565(ring_color, rgb(255, 255, 255),
                                   (uint32_t)(flash * 0.85f * 256.0f))
                        : ring_color;
                blend_pixel(clip, x, y, pixel_color,
                            alpha_f >= 1.0f ? 256u : (uint32_t)(alpha_f * 256.0f));
            }
        }
    }
}
/* What the field has to say with colour is one thing: which stretch of the ring is
 * live. The rim's full circle is a dim track showing where the reflection arc can
 * travel, and only the fan's own span is drawn bright, wider than the track and
 * glowing. The arc is painted last so neither the needles nor the ball can dull the
 * one mark that decides whether a catch counts. The comb is the game's alone: on
 * the player page the same ring carries the track's progress instead. */
static void draw_bowl(canvas_clip_t *clip, const app_rhythm_model_t *model)
{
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
    draw_ring(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_BOWL_R, APP_RHYTHM_ARC_HALF_W,
              rgb(34, 52, 66));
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

/* ---------------------------- player strip -------------------------------- *
 * Everything the field draws besides the bowl: the disc in the middle, the
 * progress line and the transport row under the bowl, and the volume card that
 * a pull from the top edge opens. None of it is an object the renderer knows
 * about; it is painted inside whatever dirty rectangle the Canvas hands over,
 * so a region that only holds the ball still costs only the ball.
 */

/* Filled disc with the same analytic edge as the ball. */
static void draw_disc_alpha(canvas_clip_t *clip, float cx, float cy, float radius, uint16_t color,
                            uint32_t opacity)
{
    const float outer = radius + 0.5f;
    int min_x = (int)floorf(cx - outer);
    int max_x = (int)ceilf(cx + outer);
    int min_y = (int)floorf(cy - outer);
    int max_y = (int)ceilf(cy + outer);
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
        const float dy = (float)y + 0.5f - cy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - cx;
            const float coverage = outer - sqrtf(dx * dx + dy * dy);
            if (coverage <= 0.0f) {
                continue;
            }
            uint32_t alpha = coverage >= 1.0f ? 256u : (uint32_t)(coverage * 256.0f);
            if (opacity < 256u) {
                alpha = (alpha * opacity) >> 8;
            }
            blend_pixel(clip, x, y, color, alpha);
        }
    }
}

static void draw_disc(canvas_clip_t *clip, float cx, float cy, float radius, uint16_t color)
{
    draw_disc_alpha(clip, cx, cy, radius, color, 256u);
}

/* Catch spark: a thin ring and six small sparks expand from the needle tip the
 * ball struck. A sweet-zone catch turns them gold and a harder catch is
 * brighter. The whole effect stays inside APP_RHYTHM_HIT_FX_R + 8 px of the
 * strike point, which the tick adds to the ball's dirty box. */
static void draw_hit_fx(canvas_clip_t *clip, const struct app_rhythm *state)
{
    if (!state->hit_fx_drawn || state->hit_fx_drawn_age >= APP_RHYTHM_HIT_FX_S) {
        return;
    }
    const float t = state->hit_fx_drawn_age / APP_RHYTHM_HIT_FX_S;
    const float cx = state->hit_fx_drawn_x;
    const float cy = state->hit_fx_drawn_y;
    const float fade = 1.0f - t;
    const float alpha = fade * fade * (0.55f + 0.45f * state->hit_fx_drawn_power);
    const uint16_t color =
        state->hit_fx_drawn_sweet ? rgb(255, 214, 96) : rgb(150, 232, 255);
    const float ring_r = 5.0f + (APP_RHYTHM_HIT_FX_R - 5.0f) * t;
    const float half_w = 1.5f;
    const float outer = ring_r + half_w + 1.5f;
    int min_x = (int)floorf(cx - outer);
    int max_x = (int)ceilf(cx + outer);
    int min_y = (int)floorf(cy - outer);
    int max_y = (int)ceilf(cy + outer);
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
    const uint32_t ring_alpha = (uint32_t)(alpha * 256.0f);
    for (int y = min_y; y <= max_y; ++y) {
        const float dy = (float)y + 0.5f - cy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - cx;
            const float distance = sqrtf(dx * dx + dy * dy);
            const float coverage = half_w + 0.5f - fabsf(distance - ring_r);
            if (coverage <= 0.0f) {
                continue;
            }
            const uint32_t cov = coverage >= 1.0f ? 256u : (uint32_t)(coverage * 256.0f);
            blend_pixel(clip, x, y, color, (cov * ring_alpha) >> 8);
        }
    }
    if (t < 0.75f) {
        const float spark_alpha = (uint32_t)(alpha * 0.85f * 256.0f);
        const float spark_r = 7.0f + (APP_RHYTHM_HIT_FX_R + 5.0f) * t;
        for (int k = 0; k < 6; ++k) {
            const float angle = (float)k * 1.0471976f + 0.35f;
            draw_disc_alpha(clip, cx + cosf(angle) * spark_r, cy + sinf(angle) * spark_r, 1.7f,
                            color, spark_alpha);
        }
    }
}

/* Break burst: a warm orange ring, a short core flash and eight debris dots fly
 * out from the contact point when the ball touches a surface that is not the
 * needle arc. Bigger lost combos throw the ring further; everything stays inside
 * APP_RHYTHM_MISS_FX_R of the contact point, which the tick adds to the ball's
 * dirty box. */
static void draw_miss_fx(canvas_clip_t *clip, const struct app_rhythm *state)
{
    if (!state->miss_fx_drawn || state->miss_fx_drawn_age >= APP_RHYTHM_MISS_FX_S) {
        return;
    }
    const float t = state->miss_fx_drawn_age / APP_RHYTHM_MISS_FX_S;
    const float cx = state->miss_fx_drawn_x;
    const float cy = state->miss_fx_drawn_y;
    const float fade = 1.0f - t;
    const float alpha = fade * fade;
    int combo = state->miss_fx_drawn_combo;
    if (combo > APP_RHYTHM_COMBO_MAX) {
        combo = APP_RHYTHM_COMBO_MAX;
    }
    if (combo < 1) {
        combo = 1;
    }
    const float strength = (float)combo / (float)APP_RHYTHM_COMBO_MAX;
    const float ease = 1.0f - fade * fade;
    const float travel = 10.0f + 10.0f * strength;
    const float ring_r = 6.0f + travel * ease;
    const float half_w = 1.8f;
    const float outer = ring_r + half_w + 1.5f;
    const uint16_t color = rgb(255, 104, 72);
    int min_x = (int)floorf(cx - outer);
    int max_x = (int)ceilf(cx + outer);
    int min_y = (int)floorf(cy - outer);
    int max_y = (int)ceilf(cy + outer);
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
    uint32_t ring_alpha = (uint32_t)(alpha * 256.0f);
    ring_alpha = ring_alpha > 256u ? 256u : ring_alpha;
    for (int y = min_y; y <= max_y; ++y) {
        const float dy = (float)y + 0.5f - cy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - cx;
            const float distance = sqrtf(dx * dx + dy * dy);
            const float coverage = half_w + 0.5f - fabsf(distance - ring_r);
            if (coverage <= 0.0f) {
                continue;
            }
            const uint32_t cov = coverage >= 1.0f ? 256u : (uint32_t)(coverage * 256.0f);
            blend_pixel(clip, x, y, color, (cov * ring_alpha) >> 8);
        }
    }
    if (t < 0.6f) {
        const float core_fade = 1.0f - t / 0.6f;
        const uint32_t core_alpha = (uint32_t)(core_fade * alpha * 0.6f * 256.0f);
        draw_disc_alpha(clip, cx, cy, 4.0f + 6.0f * ease, rgb(255, 190, 110), core_alpha);
    }
    if (t < 0.8f) {
        const uint32_t spark_alpha = (uint32_t)(alpha * 0.9f * 256.0f);
        const float spark_r = ring_r + 2.8f;
        for (int k = 0; k < 8; ++k) {
            const float angle = (float)k * 0.7853982f + 0.25f;
            draw_disc_alpha(clip, cx + cosf(angle) * spark_r, cy + sinf(angle) * spark_r, 1.8f,
                            color, spark_alpha);
        }
    }
}

/* Disc with the same smoothstep edge as draw_ring_soft. The 50% contour is at
 * `radius`; the coverage is full `soft` px inside it and zero `soft` px out. */
static void draw_disc_soft(canvas_clip_t *clip, float cx, float cy, float radius, float soft,
                           uint16_t color, uint32_t opacity)
{
    const float outer = radius + soft + 0.5f;
    int min_x = (int)floorf(cx - outer);
    int max_x = (int)ceilf(cx + outer);
    int min_y = (int)floorf(cy - outer);
    int max_y = (int)ceilf(cy + outer);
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
    const float span = 2.0f * soft;
    for (int y = min_y; y <= max_y; ++y) {
        const float dy = (float)y + 0.5f - cy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - cx;
            const float alpha_f =
                soft_step((radius + soft - sqrtf(dx * dx + dy * dy)) / span);
            if (alpha_f <= 0.0f) {
                continue;
            }
            uint32_t alpha = alpha_f >= 1.0f ? 256u : (uint32_t)(alpha_f * 256.0f);
            if (opacity < 256u) {
                alpha = (alpha * opacity) >> 8;
            }
            blend_pixel(clip, x, y, color, alpha);
        }
    }
}

/* Rounded rectangle fill with a rim, from the usual box field: one distance per
 * pixel, and the rim is the same distance sampled 1.2 px inside the edge instead of a
 * second pass over the whole panel. Only the card uses this, and only when the card
 * itself is being repainted. */
static void draw_box(canvas_clip_t *clip, float x0, float y0, float x1, float y1, float radius,
                     uint16_t fill, uint16_t rim)
{
    const float half_w = (x1 - x0) * 0.5f;
    const float half_h = (y1 - y0) * 0.5f;
    const float cx = x0 + half_w;
    const float cy = y0 + half_h;
    const float r = radius > half_w ? half_w : (radius > half_h ? half_h : radius);
    const float inner_w = half_w - r;
    const float inner_h = half_h - r;
    int min_x = (int)floorf(x0 - 1.0f);
    int max_x = (int)ceilf(x1 + 1.0f);
    int min_y = (int)floorf(y0 - 1.0f);
    int max_y = (int)ceilf(y1 + 1.0f);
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
        const float py = fabsf((float)y + 0.5f - cy) - inner_h;
        const float qy = py > 0.0f ? py : 0.0f;
        for (int x = min_x; x <= max_x; ++x) {
            const float px = fabsf((float)x + 0.5f - cx) - inner_w;
            const float qx = px > 0.0f ? px : 0.0f;
            const float distance = sqrtf(qx * qx + qy * qy) + fminf(fmaxf(px, py), 0.0f) - r;
            const float coverage = 0.5f - distance;
            if (coverage <= 0.0f) {
                continue;
            }
            blend_pixel(clip, x, y, distance > -1.2f ? rim : fill,
                        coverage >= 1.0f ? 256u : (uint32_t)(coverage * 256.0f));
        }
    }
}

/* One anti-aliased triangle, for the transport glyphs. Coverage is the distance to
 * the nearest edge, which is exact along the boundary; a 24 px icon has no interior
 * far enough from an edge for the approximation to show. */
static void draw_triangle(canvas_clip_t *clip, float ax, float ay, float bx, float by, float cx,
                          float cy, uint16_t color)
{
    const float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (fabsf(area) < 0.0001f) {
        return;
    }
    const float sign = area > 0.0f ? 1.0f : -1.0f;
    const float inv_ab = 1.0f / sqrtf((bx - ax) * (bx - ax) + (by - ay) * (by - ay));
    const float inv_bc = 1.0f / sqrtf((cx - bx) * (cx - bx) + (cy - by) * (cy - by));
    const float inv_ca = 1.0f / sqrtf((ax - cx) * (ax - cx) + (ay - cy) * (ay - cy));
    int min_x = (int)floorf(fminf(ax, fminf(bx, cx)) - 1.0f);
    int max_x = (int)ceilf(fmaxf(ax, fmaxf(bx, cx)) + 1.0f);
    int min_y = (int)floorf(fminf(ay, fminf(by, cy)) - 1.0f);
    int max_y = (int)ceilf(fmaxf(ay, fmaxf(by, cy)) + 1.0f);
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
        const float py = (float)y + 0.5f;
        for (int x = min_x; x <= max_x; ++x) {
            const float px = (float)x + 0.5f;
            const float e0 =
                (((bx - ax) * (py - ay) - (by - ay) * (px - ax)) * sign) * inv_ab;
            const float e1 =
                (((cx - bx) * (py - by) - (cy - by) * (px - bx)) * sign) * inv_bc;
            const float e2 =
                (((ax - cx) * (py - cy) - (ay - cy) * (px - cx)) * sign) * inv_ca;
            const float edge = fminf(e0, fminf(e1, e2)) + 0.5f;
            if (edge <= 0.0f) {
                continue;
            }
            blend_pixel(clip, x, y, color, edge >= 1.0f ? 256u : (uint32_t)(edge * 256.0f));
        }
    }
}

/* One anti-aliased circular arc with round caps, for the status icons on the
 * volume card. Angles are radians in y-down screen space with 0 <= a0 < a1 and
 * a1 <= 2*pi. Coverage is the distance to the arc centreline, clamped to the
 * nearest endpoint outside the angular span. */
static void draw_arc(canvas_clip_t *clip, float cx, float cy, float radius, float a0, float a1,
                     float half_width, uint16_t color)
{
    const float outer = radius + half_width + 1.0f;
    int min_x = (int)floorf(cx - outer);
    int max_x = (int)ceilf(cx + outer);
    int min_y = (int)floorf(cy - outer);
    int max_y = (int)ceilf(cy + outer);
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
    const float ex0 = cx + radius * cosf(a0);
    const float ey0 = cy + radius * sinf(a0);
    const float ex1 = cx + radius * cosf(a1);
    const float ey1 = cy + radius * sinf(a1);
    for (int y = min_y; y <= max_y; ++y) {
        const float py = (float)y + 0.5f;
        for (int x = min_x; x <= max_x; ++x) {
            const float px = (float)x + 0.5f;
            const float dx = px - cx;
            const float dy = py - cy;
            float angle = atan2f(dy, dx);
            if (angle < 0.0f) {
                angle += 6.28318530718f;
            }
            float distance;
            if (angle >= a0 && angle <= a1) {
                distance = fabsf(sqrtf(dx * dx + dy * dy) - radius);
            } else {
                const float d0 = (px - ex0) * (px - ex0) + (py - ey0) * (py - ey0);
                const float d1 = (px - ex1) * (px - ex1) + (py - ey1) * (py - ey1);
                distance = sqrtf(d0 < d1 ? d0 : d1);
            }
            const float coverage = half_width + 0.5f - distance;
            if (coverage <= 0.0f) {
                continue;
            }
            blend_pixel(clip, x, y, color,
                        coverage >= 1.0f ? 256u : (uint32_t)(coverage * 256.0f));
        }
    }
}

/* Wi-Fi status icon: a dot with three arcs opening upward, all centred on the
 * dot so the arcs sweep around the same point like the standard glyph. */
static void draw_wifi_icon(canvas_clip_t *clip, float cx, float cy, uint16_t color)
{
    const float up = 4.71238898f; /* 270 degrees: straight up in y-down space */
    const float span = 0.90f;     /* ~52 degrees each side of up */
    const float half_w = 1.35f;
    draw_disc(clip, cx, cy, 2.0f, color);
    draw_arc(clip, cx, cy, 5.2f, up - span, up + span, half_w, color);
    draw_arc(clip, cx, cy, 9.4f, up - span, up + span, half_w, color);
    draw_arc(clip, cx, cy, 13.6f, up - span, up + span, half_w, color);
}

/* Bluetooth status icon: the familiar rune of a vertical stroke, two crossing
 * strokes and the two right-hand diagonals back to the top and bottom tips. */
static void draw_bt_icon(canvas_clip_t *clip, float cx, float cy, uint16_t color)
{
    const float h = 8.8f;
    const float w = 4.8f;
    const float hw = 1.25f;
    draw_capsule(clip, cx, cy - h, cx, cy + h, hw, color);
    draw_capsule(clip, cx - w, cy - h * 0.55f, cx + w, cy + h * 0.55f, hw, color);
    draw_capsule(clip, cx + w, cy - h * 0.55f, cx - w, cy + h * 0.55f, hw, color);
    draw_capsule(clip, cx, cy - h, cx + w, cy - h * 0.55f, hw, color);
    draw_capsule(clip, cx, cy + h, cx + w, cy + h * 0.55f, hw, color);
}

/* The player page: its ring, progress arc, string rings and controls. All of it
 * is painted into whatever dirty rectangle the Canvas hands over, exactly like
 * the game's bowl, so a switch or a changed slice only repaints that region. */

/* Neon polar string ring for the player page. Each string is a closed curve
 * r(theta) = base + amplitude * (0.62*sin(n1*theta + p1) + 0.38*sin(n2*theta + p2))
 * with coprime harmonic numbers; the amplitude follows one third of the spectrum
 * (bass, mid, treble) through a fast-attack/slow-release envelope and keeps a
 * small breathing floor so the ring is alive at rest. The glow is a 9-tap radial
 * profile added onto the prerendered backdrop, with a thin white core on the
 * main string. */
#define APP_RHYTHM_TWO_PI 6.28318530718f

typedef struct {
    int n1;
    int n2;
    float speed1;
    float speed2;
    float weight;
    uint8_t r;
    uint8_t g;
    uint8_t b;
} string_def_t;

static const string_def_t k_string_defs[APP_RHYTHM_STRINGS] = {
    {3, 5, 3.3f, -2.1f, 1.00f, 0, 215, 255},
    {4, 7, -4.5f, 2.7f, 0.78f, 130, 75, 255},
    {6, 9, 6.3f, -3.9f, 0.58f, 255, 50, 160},
};

static float s_sin_tab[APP_RHYTHM_SIN_STEPS + 1];

static float string_sin(float rad)
{
    float turns = rad * (1.0f / APP_RHYTHM_TWO_PI);
    turns -= floorf(turns);
    const float pos = turns * (float)APP_RHYTHM_SIN_STEPS;
    int i = (int)pos;
    if (i >= APP_RHYTHM_SIN_STEPS) {
        i = APP_RHYTHM_SIN_STEPS - 1;
    }
    const float a = s_sin_tab[i];
    return a + (s_sin_tab[i + 1] - a) * (pos - (float)i);
}

static void strings_init_tables(struct app_rhythm *state)
{
    static const float profile[5] = {220.0f, 175.0f, 95.0f, 40.0f, 14.0f};
    const int span = APP_RHYTHM_STRING_GLOW_SPAN;
    for (int q = -span; q <= span; ++q) {
        const float ad = fabsf((float)q) / 16.0f;
        float w = 0.0f;
        if (ad < APP_RHYTHM_STRING_GLOW_HALF) {
            if (ad >= 4.0f) {
                w = profile[4] * (APP_RHYTHM_STRING_GLOW_HALF - ad) /
                    (APP_RHYTHM_STRING_GLOW_HALF - 4.0f);
            } else {
                const int i = (int)ad;
                const float f = ad - (float)i;
                w = profile[i] + (profile[i + 1] - profile[i]) * f;
            }
        }
        state->string_glow_base[q + span] = (uint16_t)lroundf(w);
        const float core = ad < 1.2f ? (1.0f - ad / 1.2f) * 150.0f : 0.0f;
        state->string_core_base[q + span] = (uint16_t)lroundf(core);
    }
    for (int i = 0; i <= APP_RHYTHM_SIN_STEPS; ++i) {
        s_sin_tab[i] = sinf(APP_RHYTHM_TWO_PI * (float)i / (float)APP_RHYTHM_SIN_STEPS);
    }
}

static void strings_build_polar(struct app_rhythm *state)
{
    const size_t rows = APP_RHYTHM_STRING_BOX;
    const size_t count = rows * rows;
    state->polar = heap_caps_malloc(count * sizeof(string_polar_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    state->spans = heap_caps_malloc(rows * sizeof(string_span_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (state->polar == NULL || state->spans == NULL) {
        ESP_LOGW(TAG, "no PSRAM for the string lookup; the ring stays empty");
        return;
    }
    const float ox = APP_RHYTHM_CX - APP_RHYTHM_STRING_REACH;
    const float oy = APP_RHYTHM_CY - APP_RHYTHM_STRING_REACH;
    const float r_min = APP_RHYTHM_STRING_BASE_R - APP_RHYTHM_STRING_MAX_AMP -
                        APP_RHYTHM_STRING_GLOW_HALF;
    const float r_max = APP_RHYTHM_STRING_BASE_R + APP_RHYTHM_STRING_MAX_AMP +
                        APP_RHYTHM_STRING_GLOW_HALF;
    const float r_min_sq = r_min * r_min;
    const float r_max_sq = r_max * r_max;
    for (int y = 0; y < APP_RHYTHM_STRING_BOX; ++y) {
        const float dy = (oy + (float)y + 0.5f) - APP_RHYTHM_CY;
        const float dy_sq = dy * dy;
        string_polar_t *row = &state->polar[(size_t)y * APP_RHYTHM_STRING_BOX];
        for (int x = 0; x < APP_RHYTHM_STRING_BOX; ++x) {
            const float dx = (ox + (float)x + 0.5f) - APP_RHYTHM_CX;
            const float d_sq = dx * dx + dy_sq;
            if (d_sq < r_min_sq || d_sq > r_max_sq) {
                row[x] = (string_polar_t) {0, 0};
                continue;
            }
            float angle = atan2f(dy, dx);
            if (angle < 0.0f) {
                angle += APP_RHYTHM_TWO_PI;
            }
            int a = (int)lroundf(angle * (360.0f * 16.0f / APP_RHYTHM_TWO_PI));
            if (a >= 360 * 16) {
                a = 0;
            }
            row[x] = (string_polar_t) {
                .r16 = (uint16_t)lroundf(sqrtf(d_sq) * 16.0f),
                .a16 = (uint16_t)a,
            };
        }
    }
}

/* Converts a horizontal offset interval (canvas pixels from the panel centre)
 * into a conservative box-local column range [xa, xb) for the row scan. */
static void string_dx_run(float dxa, float dxb, int *xa, int *xb)
{
    const float edge = APP_RHYTHM_STRING_REACH - 0.5f;
    /* The +512 keeps the truncating cast a floor for negative offsets too; the
     * 0.1 slack on each end makes the range conservative by a fraction of a
     * pixel instead of calling floorf/ceilf per row. */
    int a = (int)(dxa + edge - 0.1f + 512.0f) - 512;
    int b = (int)(dxb + edge + 0.1f + 512.0f) - 512 + 1;
    if (a < 0) {
        a = 0;
    }
    if (b > APP_RHYTHM_STRING_BOX) {
        b = APP_RHYTHM_STRING_BOX;
    }
    if (b <= a) {
        a = 0;
        b = 0;
    }
    *xa = a;
    *xb = b;
}

/* Rebuilds the row runs for the radial span the three curves occupy right now:
 * the strings only ever paint inside [rlo, rhi], so scanning the whole static
 * annulus would touch pixels that cannot light up. The runs are the exact
 * horizontal slices of that sub-annulus, found analytically instead of by
 * walking the polar table. */
static void strings_build_spans(struct app_rhythm *state, int rlo16, int rhi16)
{
    if (state->spans == NULL) {
        return;
    }
    const float r_min = APP_RHYTHM_STRING_BASE_R - APP_RHYTHM_STRING_MAX_AMP -
                        APP_RHYTHM_STRING_GLOW_HALF;
    const float r_max = APP_RHYTHM_STRING_BASE_R + APP_RHYTHM_STRING_MAX_AMP +
                        APP_RHYTHM_STRING_GLOW_HALF;
    float rlo = (float)rlo16 / 16.0f;
    float rhi = (float)rhi16 / 16.0f;
    if (rlo < r_min) {
        rlo = r_min;
    }
    if (rhi > r_max) {
        rhi = r_max;
    }
    if (rhi < rlo) {
        const float t = rlo;
        rlo = rhi;
        rhi = t;
    }
    state->span_rlo = rlo;
    state->span_rhi = rhi;
    const float oy = APP_RHYTHM_CY - APP_RHYTHM_STRING_REACH;
    const float rlo_sq = rlo * rlo;
    const float rhi_sq = rhi * rhi;
    int first = APP_RHYTHM_STRING_BOX;
    int last = 0;
    for (int y = 0; y < APP_RHYTHM_STRING_BOX; ++y) {
        const float dy = (oy + (float)y + 0.5f) - APP_RHYTHM_CY;
        const float ady = fabsf(dy);
        string_span_t sp = {0, 0, 0, 0};
        if (ady < rhi) {
            float out_sq = rhi_sq - ady * ady;
            const float out = sqrtf(out_sq > 0.0f ? out_sq : 0.0f);
            if (ady < rlo) {
                float lo_sq = rlo_sq - ady * ady;
                const float inner = sqrtf(lo_sq > 0.0f ? lo_sq : 0.0f);
                int a, b;
                string_dx_run(-out, -inner, &a, &b);
                sp.x0 = (uint16_t)a;
                sp.x1 = (uint16_t)b;
                string_dx_run(inner, out, &a, &b);
                sp.h0 = (uint16_t)a;
                sp.h1 = (uint16_t)b;
            } else {
                int a, b;
                string_dx_run(-out, out, &a, &b);
                sp.x0 = (uint16_t)a;
                sp.x1 = (uint16_t)b;
            }
        }
        state->spans[y] = sp;
        if (sp.x1 > sp.x0 || sp.h1 > sp.h0) {
            if (y < first) {
                first = y;
            }
            last = y + 1;
        }
    }
    state->string_row0 = first <= last ? first : 0;
    state->string_row1 = first <= last ? last : 0;
}

/* Rebuilds the per-tick curve samples and radial-weight tables from the current
 * envelopes and phases, so the several canvas clips a frame is split into all
 * read one frozen set instead of recomputing it per clip. */
static void strings_prepare(struct app_rhythm *state)
{
    float energies[APP_RHYTHM_STRINGS];
    int r_lo = 0x7FFF;
    int r_hi = -0x7FFF;
    for (int s = 0; s < APP_RHYTHM_STRINGS; ++s) {
        float e = state->string_energy[s];
        e = e < 0.0f ? 0.0f : (e > 1.0f ? 1.0f : e);
        energies[s] = e;
        const float amp = APP_RHYTHM_STRING_MAX_AMP * k_string_defs[s].weight *
                          (APP_RHYTHM_STRING_FLOOR +
                           (1.0f - APP_RHYTHM_STRING_FLOOR) * e);
        const float p1 = state->string_phase[s][0];
        const float p2 = state->string_phase[s][1];
        const float n1 = (float)k_string_defs[s].n1;
        const float n2 = (float)k_string_defs[s].n2;
        const float step = APP_RHYTHM_TWO_PI / (float)APP_RHYTHM_STRING_STEPS;
        int16_t *curve = state->string_curve[s];
        for (int k = 0; k < APP_RHYTHM_STRING_STEPS; ++k) {
            const float th = step * (float)k;
            const float v = 0.62f * string_sin(n1 * th + p1) +
                            0.38f * string_sin(n2 * th + p2);
            const int r = (int)lroundf((APP_RHYTHM_STRING_BASE_R + amp * v) * 16.0f);
            curve[k] = (int16_t)r;
            if (r < r_lo) {
                r_lo = r;
            }
            if (r > r_hi) {
                r_hi = r;
            }
        }
        curve[APP_RHYTHM_STRING_STEPS] = curve[0];
        /* The draw loop subtracts these offsets from the pixel radius, so the
         * glow span is baked in here and each test costs one subtract. */
        int16_t *exp = state->string_curve_exp[s];
        for (int a = 0; a < APP_RHYTHM_STRING_EXP_STEPS; ++a) {
            const int k = a >> 2;
            const int frac = a & 3;
            const int c = curve[k];
            const int v = c + (((curve[k + 1] - c) * frac + 2) >> 2);
            exp[a] = (int16_t)(v - APP_RHYTHM_STRING_GLOW_SPAN);
        }
        exp[APP_RHYTHM_STRING_EXP_STEPS] = exp[0];
        const uint32_t iq8 = (uint32_t)((0.58f + 0.42f * e) * 256.0f + 0.5f);
        const uint32_t cr = k_string_defs[s].r;
        const uint32_t cg = k_string_defs[s].g;
        const uint32_t cb = k_string_defs[s].b;
        uint32_t *ctab = state->string_col_tab[s];
        for (int q = 0; q < APP_RHYTHM_STRING_GLOW_TABLE; ++q) {
            const uint32_t w = ((uint32_t)state->string_glow_base[q] * iq8) >> 8;
            ctab[q] = ((w * cr) >> 8) | (((w * cg) >> 8) << 10) |
                      (((w * cb) >> 8) << 20);
        }
    }
    const uint32_t core_q8 =
        (uint32_t)((0.55f + 0.45f * energies[0]) * 256.0f + 0.5f);
    for (int q = 0; q < APP_RHYTHM_STRING_GLOW_TABLE; ++q) {
        const uint32_t cw =
            ((uint32_t)state->string_core_base[q] * core_q8) >> 8;
        state->string_col_core[q] = cw | (cw << 10) | (cw << 20);
    }
    strings_build_spans(state, r_lo - APP_RHYTHM_STRING_GLOW_SPAN,
                        r_hi + APP_RHYTHM_STRING_GLOW_SPAN);
}

/* Aggregates the 48 bands into low (0..10), mid (11..27) and high (28..47)
 * energy and advances each string's envelope and harmonic phases. A missing or
 * silent producer drives the envelopes back to zero; the string still breathes
 * at its amplitude floor. */
static void strings_step(struct app_rhythm *state, const float *bands, bool active, float dt)
{
    static const uint8_t first[APP_RHYTHM_STRINGS] = {0, 11, 28};
    static const uint8_t last[APP_RHYTHM_STRINGS] = {11, 28, 48};
    for (int s = 0; s < APP_RHYTHM_STRINGS; ++s) {
        float target = 0.0f;
        if (active) {
            float sum = 0.0f;
            float peak = 0.0f;
            for (int b = first[s]; b < last[s]; ++b) {
                float v = bands[b];
                v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                sum += v;
                if (v > peak) {
                    peak = v;
                }
            }
            const float mean = sum / (float)(last[s] - first[s]);
            /* The average carries the overall level; mixing in the loudest band
             * of the group lets a kick or a snare punch the curve on the beat
             * that produced it instead of being diluted across the group. */
            target = mean + (peak - mean) * APP_RHYTHM_STRING_PEAK_MIX;
            target = powf(target, APP_RHYTHM_STRING_CONTRAST);
        }
        float drive = state->string_target[s];
        drive += (target - drive) * (dt / (APP_RHYTHM_STRING_TARGET_S + dt));
        state->string_target[s] = drive;
        float env = state->string_energy[s];
        const float tau = drive > env ? APP_RHYTHM_STRING_ATTACK_S : APP_RHYTHM_STRING_RELEASE_S;
        env += (drive - env) * (dt / (tau + dt));
        if (env < 0.002f) {
            env = 0.0f;
        }
        state->string_energy[s] = env;
        const float speed = 1.0f + APP_RHYTHM_STRING_SPEED_GAIN * env;
        const float speeds[2] = {k_string_defs[s].speed1, k_string_defs[s].speed2};
        for (int j = 0; j < 2; ++j) {
            float p = state->string_phase[s][j] + speeds[j] * speed * dt;
            while (p >= APP_RHYTHM_TWO_PI) {
                p -= APP_RHYTHM_TWO_PI;
            }
            while (p < -APP_RHYTHM_TWO_PI) {
                p += APP_RHYTHM_TWO_PI;
            }
            state->string_phase[s][j] = p;
        }
    }
    strings_prepare(state);
}

static void draw_strings(canvas_clip_t *clip, const struct app_rhythm *state)
{
    if (state->polar == NULL || state->spans == NULL) {
        return;
    }
    const int bx0 = (int)(APP_RHYTHM_CX - APP_RHYTHM_STRING_REACH);
    const int by0 = (int)(APP_RHYTHM_CY - APP_RHYTHM_STRING_REACH);
    int y0 = by0 + state->string_row0;
    int y1 = by0 + state->string_row1;
    if (y0 < clip_top(clip)) {
        y0 = clip_top(clip);
    }
    if (y1 > clip_bottom(clip)) {
        y1 = clip_bottom(clip);
    }
    if (y1 <= y0) {
        return;
    }
    const int clip_x0 = clip_left(clip);
    const int clip_x1 = clip_right(clip);
    const int16_t *e0 = state->string_curve_exp[0];
    const int16_t *e1 = state->string_curve_exp[1];
    const int16_t *e2 = state->string_curve_exp[2];
    const uint32_t *t0 = state->string_col_tab[0];
    const uint32_t *t1 = state->string_col_tab[1];
    const uint32_t *t2 = state->string_col_tab[2];
    const uint32_t *tc = state->string_col_core;
    uint8_t *pixels = clip->pixels;
    const size_t stride = clip->stride;
    const int clip_ox = clip_left(clip);
    const int clip_oy = clip_top(clip);
    for (int y = y0; y < y1; ++y) {
        const string_span_t sp = state->spans[y - by0];
        uint8_t *dst_row = pixels + (size_t)(y - clip_oy) * stride;
        for (int run = 0; run < 2; ++run) {
            const int sx0 = run == 0 ? sp.x0 : sp.h0;
            const int sx1 = run == 0 ? sp.x1 : sp.h1;
            if (sx1 <= sx0) {
                continue;
            }
            int xa = bx0 + (int)sx0;
            int xb = bx0 + (int)sx1;
            if (xa < clip_x0) {
                xa = clip_x0;
            }
            if (xb > clip_x1) {
                xb = clip_x1;
            }
            if (xb <= xa) {
                continue;
            }
            const string_polar_t *prow =
                &state->polar[(size_t)(y - by0) * APP_RHYTHM_STRING_BOX + (xa - bx0)];
            uint8_t *dst = dst_row + (size_t)(xa - clip_ox) * sizeof(uint16_t);
            for (int x = xa; x < xb; ++x, ++prow, dst += sizeof(uint16_t)) {
                const uint32_t pv = *(const uint32_t *)prow;
                const int r16 = (int)(pv & 0xFFFFu);
                const int a = (int)(pv >> 18);
                uint32_t acc = 0;
                int wi = r16 - e0[a];
                if ((unsigned)wi < APP_RHYTHM_STRING_GLOW_TABLE) {
                    acc += t0[wi];
                    acc += tc[wi];
                }
                wi = r16 - e1[a];
                if ((unsigned)wi < APP_RHYTHM_STRING_GLOW_TABLE) {
                    acc += t1[wi];
                }
                wi = r16 - e2[a];
                if ((unsigned)wi < APP_RHYTHM_STRING_GLOW_TABLE) {
                    acc += t2[wi];
                }
                if (acc == 0) {
                    continue;
                }
                uint16_t *pixel = (uint16_t *)dst;
                const uint16_t px = *pixel;
                int r = (px >> 11) & 0x1Fu;
                int g = (px >> 5) & 0x3Fu;
                int b = px & 0x1Fu;
                r = ((r << 3) | (r >> 2)) + (int)(acc & 0x3FFu);
                g = ((g << 2) | (g >> 4)) + (int)((acc >> 10) & 0x3FFu);
                b = ((b << 3) | (b >> 2)) + (int)((acc >> 20) & 0x3FFu);
                r = r > 255 ? 255 : r;
                g = g > 255 ? 255 : g;
                b = b > 255 ? 255 : b;
                *pixel = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
            }
        }
    }
}

/* Progress arc from 12 o'clock, clockwise, over the shared rim ring. The radial
 * edge is a smoothstep feather (APP_RHYTHM_PROGRESS_SOFT either side of the
 * nominal half width) and both angular cuts are smoothstepped over 1 px, so a
 * head stepping a fraction of a pixel per tick does not show as a hard moving
 * staircase; it carries a bright head dot, so the current position reads at a
 * glance. 100% is drawn as a plain soft ring so there is no seam where the two
 * ends meet. */
static void draw_progress_arc(canvas_clip_t *clip, float fraction)
{
    if (fraction <= 0.0f) {
        return;
    }
    const float radius = APP_RHYTHM_BOWL_R;
    /* A clip wholly inside the rim's hole (for example the string band) has no
     * rim pixels at all; rejecting it here skips scanning thousands of pixels
     * that the distance test would only discard. */
    const float feather = APP_RHYTHM_PROGRESS_HALF_W + APP_RHYTHM_PROGRESS_SOFT;
    const float head_reach = APP_RHYTHM_PROGRESS_HEAD_R + 1.5f;
    const float inner = radius - feather;
    const float outer = radius + (feather > head_reach ? feather : head_reach);
    const float x_l = (float)clip_left(clip) + 0.5f - APP_RHYTHM_CX;
    const float x_r = (float)clip_right(clip) - 0.5f - APP_RHYTHM_CX;
    const float y_t = (float)clip_top(clip) + 0.5f - APP_RHYTHM_CY;
    const float y_b = (float)clip_bottom(clip) - 0.5f - APP_RHYTHM_CY;
    const float max_dx = fmaxf(fabsf(x_l), fabsf(x_r));
    const float max_dy = fmaxf(fabsf(y_t), fabsf(y_b));
    if (max_dx * max_dx + max_dy * max_dy < inner * inner) {
        return;
    }
    const float min_dx = (x_l <= 0.0f && x_r >= 0.0f)
                             ? 0.0f
                             : fminf(fabsf(x_l), fabsf(x_r));
    const float min_dy = (y_t <= 0.0f && y_b >= 0.0f)
                             ? 0.0f
                             : fminf(fabsf(y_t), fabsf(y_b));
    if (min_dx * min_dx + min_dy * min_dy > outer * outer) {
        return;
    }
    if (fraction >= 0.9995f) {
        draw_ring_soft(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, radius,
                       APP_RHYTHM_PROGRESS_HALF_W, APP_RHYTHM_PROGRESS_SOFT,
                       rgb(124, 92, 255));
        return;
    }
    const float reach = APP_RHYTHM_PROGRESS_HALF_W + APP_RHYTHM_PROGRESS_SOFT;
    const float inner_sq = (radius - reach) * (radius - reach);
    const float outer_sq = (radius + reach) * (radius + reach);
    const float limit = radius + reach + 1.0f;
    int min_x = (int)floorf(APP_RHYTHM_CX - limit);
    int max_x = (int)ceilf(APP_RHYTHM_CX + limit);
    int min_y = (int)floorf(APP_RHYTHM_CY - limit);
    int max_y = (int)ceilf(APP_RHYTHM_CY + limit);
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
    const float sweep = fraction * 360.0f;
    const float px_per_deg = radius * APP_RHYTHM_DEG_TO_RAD;
    const float rad_to_deg = 57.2957795f;
    const float span = 2.0f * APP_RHYTHM_PROGRESS_SOFT;
    const uint16_t color = rgb(124, 92, 255);
    for (int y = min_y; y <= max_y; ++y) {
        const float dy = (float)y + 0.5f - APP_RHYTHM_CY;
        const float dy_sq = dy * dy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - APP_RHYTHM_CX;
            const float distance_sq = dx * dx + dy_sq;
            if (distance_sq <= inner_sq || distance_sq >= outer_sq) {
                continue;
            }
            const float distance = sqrtf(distance_sq);
            const float radial = soft_step((reach - fabsf(distance - radius)) / span);
            if (radial <= 0.0f) {
                continue;
            }
            float angle = atan2f(dx, -dy) * rad_to_deg;
            if (angle < 0.0f) {
                angle += 360.0f;
            }
            const float end_edge = soft_step((sweep - angle) * px_per_deg + 0.5f);
            const float start_edge = soft_step(angle * px_per_deg + 0.5f);
            const float edge = end_edge < start_edge ? end_edge : start_edge;
            if (edge <= 0.0f) {
                continue;
            }
            const float alpha_f = radial * edge;
            blend_pixel(clip, x, y, color,
                        alpha_f >= 1.0f ? 256u : (uint32_t)(alpha_f * 256.0f));
        }
    }
    /* Rounded start cap at twelve o'clock, then the bright head dot that rides
     * the moving end of the arc. */
    draw_disc_soft(clip, APP_RHYTHM_CX, APP_RHYTHM_CY - radius, APP_RHYTHM_PROGRESS_HALF_W,
                   APP_RHYTHM_PROGRESS_SOFT, color, 256u);
    const float angle = sweep * APP_RHYTHM_DEG_TO_RAD;
    const float head_x = APP_RHYTHM_CX + sinf(angle) * radius;
    const float head_y = APP_RHYTHM_CY - cosf(angle) * radius;
    draw_disc_soft(clip, head_x, head_y, APP_RHYTHM_PROGRESS_HEAD_R, 1.2f, rgb(214, 204, 255),
                   256u);
    draw_disc_soft(clip, head_x, head_y, APP_RHYTHM_PROGRESS_HEAD_R * 0.45f, 0.8f,
                   rgb(255, 255, 255), 256u);
}

static void draw_center_button(canvas_clip_t *clip, bool playing, bool lit)
{
    const uint16_t disc = lit ? rgb(10, 26, 36) : rgb(6, 10, 18);
    draw_disc_alpha(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_PLAY_R, disc,
                    lit ? 190u : 128u);
    draw_ring(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_PLAY_R - 0.8f, 0.9f,
              lit ? rgb(255, 255, 255) : rgb(196, 214, 235));
    const uint16_t ink = rgb(244, 249, 255);
    if (playing) {
        draw_capsule(clip, APP_RHYTHM_CX - 6.5f, APP_RHYTHM_CY - 11.0f, APP_RHYTHM_CX - 6.5f,
                     APP_RHYTHM_CY + 11.0f, 3.2f, ink);
        draw_capsule(clip, APP_RHYTHM_CX + 6.5f, APP_RHYTHM_CY - 11.0f, APP_RHYTHM_CX + 6.5f,
                     APP_RHYTHM_CY + 11.0f, 3.2f, ink);
    } else {
        draw_triangle(clip, APP_RHYTHM_CX - 8.0f, APP_RHYTHM_CY - 12.0f, APP_RHYTHM_CX - 8.0f,
                      APP_RHYTHM_CY + 12.0f, APP_RHYTHM_CX + 13.0f, APP_RHYTHM_CY, ink);
    }
}

/* Blends one rasterised text line on the panel at y_top. With viewport_width 0
 * the whole line is centred; otherwise the line scrolls through a clipped
 * centreed viewport, wrapping with a gap so the loop is seamless. */
static void draw_text_line_adv(canvas_clip_t *clip, const rhythm_text_bitmap_t *line, float y_top,
                               uint16_t color, int viewport_width, float scroll_offset)
{
    if (line == NULL || line->alpha == NULL || line->width <= 0 || line->height <= 0) {
        return;
    }
    const int y0 = (int)lroundf(y_top);
    int min_y = y0;
    int max_y = y0 + line->height - 1;
    if (min_y < clip_top(clip)) {
        min_y = clip_top(clip);
    }
    if (max_y > clip_bottom(clip) - 1) {
        max_y = clip_bottom(clip) - 1;
    }
    if (viewport_width <= 0 || line->width <= viewport_width) {
        const int x0 = (int)lroundf(APP_RHYTHM_CX - (float)line->width * 0.5f);
        int min_x = x0;
        int max_x = x0 + line->width - 1;
        if (min_x < clip_left(clip)) {
            min_x = clip_left(clip);
        }
        if (max_x > clip_right(clip) - 1) {
            max_x = clip_right(clip) - 1;
        }
        for (int y = min_y; y <= max_y; ++y) {
            const uint8_t *row = &line->alpha[(size_t)(y - y0) * line->width];
            for (int x = min_x; x <= max_x; ++x) {
                const uint32_t a = row[x - x0];
                if (a != 0) {
                    blend_pixel(clip, x, y, color, a >= 255u ? 256u : a);
                }
            }
        }
        return;
    }

    int vx0 = (int)floorf(APP_RHYTHM_CX - (float)viewport_width * 0.5f);
    int vx1 = vx0 + viewport_width - 1;
    if (vx0 < clip_left(clip)) {
        vx0 = clip_left(clip);
    }
    if (vx1 > clip_right(clip) - 1) {
        vx1 = clip_right(clip) - 1;
    }
    if (vx1 <= vx0) {
        return;
    }
    const int period = line->width + (int)APP_RHYTHM_SCROLL_GAP;
    int off = (int)floorf(scroll_offset) % period;
    if (off < 0) {
        off += period;
    }
    const int base0 = (int)floorf(APP_RHYTHM_CX - (float)viewport_width * 0.5f) - off;
    for (int copy = 0; copy < 2; ++copy) {
        const int base = base0 + copy * period;
        int min_x = base > vx0 ? base : vx0;
        int max_x = base + line->width - 1;
        if (max_x > vx1) {
            max_x = vx1;
        }
        if (max_x < min_x) {
            continue;
        }
        for (int y = min_y; y <= max_y; ++y) {
            const uint8_t *row = &line->alpha[(size_t)(y - y0) * line->width];
            for (int x = min_x; x <= max_x; ++x) {
                const int src = x - base;
                if (src < 0 || src >= line->width) {
                    continue;
                }
                const uint32_t a = row[src];
                if (a != 0) {
                    blend_pixel(clip, x, y, color, a >= 255u ? 256u : a);
                }
            }
        }
    }
}

static void draw_text_line(canvas_clip_t *clip, const rhythm_text_bitmap_t *line, float y_top,
                           uint16_t color)
{
    draw_text_line_adv(clip, line, y_top, color, 0, 0.0f);
}

/* ------------------------- cover disc and time line ------------------------ *
 * There is no album art on this link, so the cover is a duotone disc whose pair of
 * colours is picked from the track id: every track still gives the page its own
 * tint, the way the fleet music page takes its backdrop colour from the cover.
 * The wash behind it fades to nothing at WASH_R, so it never touches the rim. */

typedef struct {
    uint16_t from;
    uint16_t to;
} cover_palette_t;

static uint32_t cover_key(const app_rhythm_media_t *media)
{
    return media->connected ? media->track_id : 0u;
}

static cover_palette_t cover_palette(uint32_t key)
{
    if (key == 0u) {
        return (cover_palette_t) {rgb(34, 52, 110), rgb(64, 38, 130)};
    }
    switch (key % 5u) {
    case 0:
        return (cover_palette_t) {rgb(36, 112, 255), rgb(53, 208, 255)};
    case 1:
        return (cover_palette_t) {rgb(96, 72, 255), rgb(216, 86, 255)};
    case 2:
        return (cover_palette_t) {rgb(255, 82, 120), rgb(255, 170, 74)};
    case 3:
        return (cover_palette_t) {rgb(16, 184, 146), rgb(53, 208, 255)};
    default:
        return (cover_palette_t) {rgb(242, 96, 60), rgb(124, 92, 255)};
    }
}

static void draw_wash(canvas_clip_t *clip, uint32_t key, uint32_t opacity)
{
    const cover_palette_t pal = cover_palette(key);
    const uint16_t color = blend565(pal.from, pal.to, 150u);
    const float radius = APP_RHYTHM_WASH_R;
    const float r2_max = radius * radius;
    int min_x = (int)floorf(APP_RHYTHM_CX - radius);
    int max_x = (int)ceilf(APP_RHYTHM_CX + radius);
    int min_y = (int)floorf(APP_RHYTHM_CY - radius);
    int max_y = (int)ceilf(APP_RHYTHM_CY + radius);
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
    const float inv = 1.0f / r2_max;
    for (int y = min_y; y <= max_y; ++y) {
        const float dy = (float)y + 0.5f - APP_RHYTHM_CY;
        const float dy_sq = dy * dy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - APP_RHYTHM_CX;
            const float u = 1.0f - (dx * dx + dy_sq) * inv;
            if (u <= 0.0f) {
                continue;
            }
            const float a = u * u * 0.34f;
            blend_pixel(clip, x, y, color, (uint32_t)(a * (float)opacity));
        }
    }
}

/* Duotone disc along the down-right diagonal with an analytic edge. */
static void draw_gradient_disc(canvas_clip_t *clip, float cx, float cy, float radius,
                               uint16_t from, uint16_t to, uint32_t opacity)
{
    const float outer = radius + 0.5f;
    const float inv = 1.0f / (2.8284271f * radius);
    int min_x = (int)floorf(cx - outer);
    int max_x = (int)ceilf(cx + outer);
    int min_y = (int)floorf(cy - outer);
    int max_y = (int)ceilf(cy + outer);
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
        const float dy = (float)y + 0.5f - cy;
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - cx;
            const float coverage = outer - sqrtf(dx * dx + dy * dy);
            if (coverage <= 0.0f) {
                continue;
            }
            float t = 0.5f + (dx + dy) * inv;
            t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
            const uint16_t color = blend565(from, to, (uint32_t)(t * 256.0f));
            const uint32_t alpha =
                coverage >= 1.0f ? opacity : (uint32_t)(coverage * (float)opacity);
            blend_pixel(clip, x, y, color, alpha);
        }
    }
}

static void draw_art_disc(canvas_clip_t *clip, const uint16_t *pixels, int size,
                          uint32_t opacity)
{
    const float radius = APP_RHYTHM_COVER_R;
    const float outer = radius + 0.5f;
    const float scale = (float)size / (2.0f * radius);
    int min_x = (int)floorf(APP_RHYTHM_CX - outer);
    int max_x = (int)ceilf(APP_RHYTHM_CX + outer);
    int min_y = (int)floorf(APP_RHYTHM_CY - outer);
    int max_y = (int)ceilf(APP_RHYTHM_CY + outer);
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
        for (int x = min_x; x <= max_x; ++x) {
            const float dx = (float)x + 0.5f - APP_RHYTHM_CX;
            const float coverage = outer - sqrtf(dx * dx + dy * dy);
            if (coverage <= 0.0f) {
                continue;
            }
            int u = (int)lroundf((dx + radius) * scale - 0.5f);
            int v = (int)lroundf((dy + radius) * scale - 0.5f);
            if (u < 0) {
                u = 0;
            } else if (u >= size) {
                u = size - 1;
            }
            if (v < 0) {
                v = 0;
            } else if (v >= size) {
                v = size - 1;
            }
            const uint16_t color = pixels[(size_t)v * size + u];
            const uint32_t alpha =
                coverage >= 1.0f ? opacity : (uint32_t)(coverage * (float)opacity);
            blend_pixel(clip, x, y, color, alpha);
        }
    }
}

static void draw_cover(canvas_clip_t *clip, const struct app_rhythm *state, uint32_t key,
                       uint32_t opacity)
{
    const uint16_t under = rgb(4, 6, 12);
    bool drew_art = false;
    if (state->cover_lock != NULL && key != 0 && state->cover_pixels != NULL &&
        xSemaphoreTake(state->cover_lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (state->cover_id == key) {
            draw_art_disc(clip, state->cover_pixels, APP_RHYTHM_COVER_SIZE, opacity);
            drew_art = true;
        }
        xSemaphoreGive(state->cover_lock);
    }
    if (drew_art) {
        draw_ring(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_COVER_R - 1.0f, 1.0f,
                  opacity >= 256u ? rgb(168, 176, 204)
                                  : blend565(under, rgb(168, 176, 204), opacity));
        return;
    }
    const cover_palette_t pal = cover_palette(key);
    draw_gradient_disc(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_COVER_R, pal.from,
                       pal.to, opacity);
    const uint16_t glint = blend565(pal.from, rgb(255, 255, 255), 100u);
    draw_ring(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_COVER_R - 1.0f, 1.0f,
              opacity >= 256u ? glint : blend565(under, glint, opacity));
}

/* 5x7 pixel font for the time line: digits, colon and slash only. */
static const uint8_t *time_glyph(char ch)
{
    static const uint8_t digits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    };
    static const uint8_t colon[7] = {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00};
    static const uint8_t slash[7] = {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00};
    static const uint8_t plus[7] = {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00};
    if (ch >= '0' && ch <= '9') {
        return digits[ch - '0'];
    }
    if (ch == ':') {
        return colon;
    }
    if (ch == '/') {
        return slash;
    }
    if (ch == '+') {
        return plus;
    }
    return NULL;
}

static void fill_rect(canvas_clip_t *clip, int x0, int y0, int x1, int y1, uint16_t color)
{
    if (x0 < clip_left(clip)) {
        x0 = clip_left(clip);
    }
    if (y0 < clip_top(clip)) {
        y0 = clip_top(clip);
    }
    if (x1 > clip_right(clip) - 1) {
        x1 = clip_right(clip) - 1;
    }
    if (y1 > clip_bottom(clip) - 1) {
        y1 = clip_bottom(clip) - 1;
    }
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            blend_pixel(clip, x, y, color, 256u);
        }
    }
}

static void draw_time_text(canvas_clip_t *clip, const char *text)
{
    const int scale = 2;
    const int advance = 6 * scale;
    const int len = (int)strlen(text);
    if (len <= 0) {
        return;
    }
    const int width = len * advance - scale;
    const int x0 = (int)(APP_RHYTHM_CX + 0.5f) - width / 2;
    const int y0 = (int)APP_RHYTHM_TIME_Y;
    const uint16_t color = rgb(138, 138, 153);
    for (int i = 0; i < len; ++i) {
        const uint8_t *glyph = time_glyph(text[i]);
        if (!glyph) {
            continue;
        }
        const int gx = x0 + i * advance;
        for (int row = 0; row < 7; ++row) {
            const uint8_t bits = glyph[row];
            if (!bits) {
                continue;
            }
            for (int col = 0; col < 5; ++col) {
                if (bits & (1u << (4 - col))) {
                    fill_rect(clip, gx + col * scale, y0 + row * scale, gx + col * scale + scale - 1,
                              y0 + row * scale + scale - 1, color);
                }
            }
        }
    }
}

/* Consecutive-catch counter on the game page: the committed count, plus a "+k"
 * gain tag that lingers and fades when a catch lands. The tag is drawn in the
 * same row ("n+1") and blended toward the dark field as it fades; when it is
 * gone the counter shows the new total. A non-arc contact sets it straight back
 * to zero. Zero is dim; live values heat from cyan to gold with the combo, and a
 * sweet-zone bonus tag is gold. */
static void draw_combo_counter(canvas_clip_t *clip, int base, int gain, uint32_t gain_alpha,
                               int heat)
{
    if (base < 0) {
        base = 0;
    } else if (base > 999) {
        base = 999;
    }
    char text[10];
    int len = 0;
    if (base >= 100) {
        text[len++] = (char)('0' + (base / 100) % 10);
    }
    if (base >= 10) {
        text[len++] = (char)('0' + (base / 10) % 10);
    }
    text[len++] = (char)('0' + base % 10);
    const int base_len = len;
    if (gain > 0) {
        if (gain > 999) {
            gain = 999;
        }
        char tag[4];
        int n = 0;
        int g = gain;
        do {
            tag[n++] = (char)('0' + g % 10);
            g /= 10;
        } while (g > 0);
        text[len++] = '+';
        while (n > 0) {
            text[len++] = tag[--n];
        }
    }
    if (heat < 0) {
        heat = 0;
    }
    uint16_t main_color;
    if (heat == 0) {
        main_color = rgb(88, 102, 120);
    } else {
        float heat_f = (float)heat / (float)APP_RHYTHM_COMBO_MAX;
        heat_f = heat_f > 1.0f ? 1.0f : heat_f;
        main_color = blend565(rgb(120, 226, 255), rgb(255, 220, 120),
                              (uint32_t)((0.35f + 0.65f * heat_f) * 256.0f));
    }
    uint16_t tag_color = main_color;
    if (gain >= 2) {
        tag_color = rgb(255, 226, 120);
    }
    const uint16_t under = rgb(4, 6, 12);
    if (gain_alpha > 255u) {
        gain_alpha = 255u;
    }
    const uint16_t tag_faded = blend565(under, tag_color, gain_alpha);
    const int scale = APP_RHYTHM_COUNTER_PX;
    const int advance = 6 * scale;
    const int width = len * advance - scale;
    const int x0 = (int)(APP_RHYTHM_CX + 0.5f) - width / 2;
    const int y0 = (int)APP_RHYTHM_COUNTER_Y;
    for (int i = 0; i < len; ++i) {
        const uint8_t *glyph = time_glyph(text[i]);
        if (!glyph) {
            continue;
        }
        const uint16_t color = i < base_len ? main_color : tag_faded;
        const int gx = x0 + i * advance;
        for (int row = 0; row < 7; ++row) {
            const uint8_t bits = glyph[row];
            if (!bits) {
                continue;
            }
            for (int col = 0; col < 5; ++col) {
                if (bits & (1u << (4 - col))) {
                    fill_rect(clip, gx + col * scale, y0 + row * scale,
                              gx + col * scale + scale - 1, y0 + row * scale + scale - 1,
                              color);
                }
            }
        }
    }
}

static void draw_player(canvas_clip_t *clip, const struct app_rhythm *state)
{
    if (state->bg_cache == NULL) {
        draw_wash(clip, state->cover_track, 256u);
        draw_ring(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_STRING_BASE_R, 0.5f,
                  rgb(28, 32, 52));
        draw_ring_soft(clip, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_BOWL_R,
                       APP_RHYTHM_PROGRESS_HALF_W, APP_RHYTHM_PROGRESS_SOFT, rgb(28, 32, 52));
    }
    draw_strings(clip, state);
    draw_progress_arc(clip, state->progress);
    if (state->bg_cache == NULL) {
        draw_cover(clip, state, state->cover_track, 256u);
        draw_center_button(clip, state->playing_drawn, state->btn_lit_drawn == 1);
    }
    draw_time_text(clip, state->time_drawn);
    draw_text_line(clip, &state->line_status, APP_RHYTHM_STATUS_Y, rgb(124, 92, 255));
    draw_text_line_adv(clip, &state->line_title, APP_RHYTHM_TITLE_Y, rgb(242, 242, 242),
                       APP_RHYTHM_TITLE_MAX_W, state->title_scroll);
    draw_text_line_adv(clip, &state->line_artist, APP_RHYTHM_ARTIST_Y, rgb(138, 138, 153),
                       APP_RHYTHM_ARTIST_MAX_W, state->artist_scroll);
}

/* The volume card, opened by pulling down from the top edge: a rounded panel that
 * carries the Wi-Fi and Bluetooth status icons across the top, then a speaker
 * glyph and the volume slider. It is drawn over either page. */
static void draw_card(canvas_clip_t *clip, int volume, bool wifi_on, bool bt_on)
{
    const uint16_t ink = rgb(126, 152, 172);
    const uint16_t off = rgb(60, 78, 94);
    draw_box(clip, APP_RHYTHM_CARD_X0, APP_RHYTHM_CARD_Y0, APP_RHYTHM_CARD_X1,
             APP_RHYTHM_CARD_Y1, APP_RHYTHM_CARD_R, rgb(15, 21, 29), rgb(39, 55, 70));
    draw_wifi_icon(clip, 225.5f, 58.0f, wifi_on ? rgb(25, 211, 255) : off);
    draw_bt_icon(clip, 259.5f, 53.0f, bt_on ? rgb(132, 110, 255) : off);
    draw_box(clip, 138.0f, 73.0f, 148.0f, 83.0f, 1.0f, ink, ink);
    draw_triangle(clip, 148.0f, 73.0f, 148.0f, 83.0f, 158.0f, 88.0f, ink);
    draw_triangle(clip, 148.0f, 73.0f, 158.0f, 88.0f, 158.0f, 68.0f, ink);
    draw_capsule(clip, APP_RHYTHM_CARD_BAR_X0, APP_RHYTHM_CARD_BAR_Y, APP_RHYTHM_CARD_BAR_X1,
                 APP_RHYTHM_CARD_BAR_Y, APP_RHYTHM_CARD_BAR_HALF_W, rgb(28, 38, 48));
    const float span = APP_RHYTHM_CARD_BAR_X1 - APP_RHYTHM_CARD_BAR_X0;
    const float level = volume <= 0 ? 0.0f : (volume >= 100 ? 1.0f : (float)volume / 100.0f);
    const float knob_x = APP_RHYTHM_CARD_BAR_X0 + span * level;
    draw_capsule(clip, APP_RHYTHM_CARD_BAR_X0, APP_RHYTHM_CARD_BAR_Y, knob_x,
                 APP_RHYTHM_CARD_BAR_Y, APP_RHYTHM_CARD_BAR_HALF_W, rgb(25, 211, 255));
    draw_disc(clip, knob_x, APP_RHYTHM_CARD_BAR_Y, APP_RHYTHM_CARD_KNOB_R, rgb(242, 247, 251));
}

/* The only affordance the pull has is the rim itself: the old top handle sat on
 * the outer ring and read as stray tangential pixels, so it is gone. */

/* The player backdrop is static for a whole track, so it is prerendered once into
 * a PSRAM cache and each dirty clip starts with a row copy of it instead of
 * recomputing the gradient and the wash per pixel. */
static void copy_bg_clip(canvas_clip_t *clip, const uint16_t *bg)
{
    for (uint16_t row = 0; row < clip->height; ++row) {
        const uint16_t *src =
            bg + (size_t)(clip->origin_y + row) * APP_RHYTHM_FIELD_W + clip->origin_x;
        uint8_t *dst = clip->pixels + (size_t)row * clip->stride;
        memcpy(dst, src, (size_t)clip->width * sizeof(uint16_t));
    }
}

static void build_player_bg(struct app_rhythm *state)
{
    canvas_clip_t full = {
        .pixels = (uint8_t *)state->bg_cache,
        .stride = (size_t)APP_RHYTHM_FIELD_W * sizeof(uint16_t),
        .origin_x = 0,
        .origin_y = 0,
        .width = APP_RHYTHM_FIELD_W,
        .height = APP_RHYTHM_FIELD_H,
    };
    fill_field(&full);
    draw_wash(&full, state->cover_track, 256u);
    draw_ring(&full, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_STRING_BASE_R, 0.5f,
              rgb(28, 32, 52));
    draw_ring_soft(&full, APP_RHYTHM_CX, APP_RHYTHM_CY, APP_RHYTHM_BOWL_R,
                   APP_RHYTHM_PROGRESS_HALF_W, APP_RHYTHM_PROGRESS_SOFT, rgb(28, 32, 52));
    draw_cover(&full, state, state->cover_track, 256u);
    draw_center_button(&full, state->playing_drawn, state->btn_lit_drawn == 1);
    state->bg_track = state->cover_track;
    state->bg_ready = true;
}

static gsp_rect_t arc_ring_rect(void);
static gsp_rect_t arc_span_rect(float from, float to);
static gsp_rect_t arc_head_rect(float fraction);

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
    if (state->page_drawn) {
        if (state->bg_cache != NULL) {
            if (!state->bg_ready || state->bg_track != state->cover_track) {
                build_player_bg(state);
            }
            copy_bg_clip(&clip, state->bg_cache);
        } else {
            fill_field(&clip);
        }
        draw_player(&clip, state);
    } else {
        /* The cover disc is the same fixed circle on both pages, so drawing it
         * here from the same cover table keeps it still across a page turn; on
         * this page it is dimmed to a backdrop layer behind the bowl. */
        fill_field(&clip);
        draw_wash(&clip, state->cover_track, APP_RHYTHM_GAME_WASH_OPACITY);
        draw_cover(&clip, state, state->cover_track, APP_RHYTHM_GAME_COVER_OPACITY);
        draw_combo_counter(&clip, state->combo_base_drawn, state->combo_gain_drawn,
                           state->combo_gain_alpha_drawn, state->combo_heat_drawn);
        draw_bowl(&clip, &state->draw);
        draw_ball(&clip, state->draw.ball_x, state->draw.ball_y);
        draw_hit_fx(&clip, state);
        draw_miss_fx(&clip, state);
    }
    if (state->card_drawn) {
        draw_card(&clip, state->volume_drawn, state->wifi_drawn, state->bt_drawn);
    }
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

/* --------------------- player page: touch and repaint ---------------------- */

/* Everything the player page draws: text stack, cover, wash, string ring and time.
 * One rectangle covers a whole page turn. */
static gsp_rect_t player_widget_rect(void)
{
    return bounds_rect(APP_RHYTHM_CX - 176.0f, 12.0f, APP_RHYTHM_CX + 176.0f, 438.0f);
}

/* Submits the dirty rectangle for the live string band. It is the same fixed
 * 280x280 box every tick, not a tight box around the current radial span: on
 * this GRAM panel a partial update is sensitive to where the write window
 * starts, so a y origin that moved with the span every tick shifted the fixed
 * pixels inside the window (the cover disc) by 1 px up and down. Keeping the
 * rectangle (and therefore every strip boundary the presenter cuts from it)
 * identical every frame leaves those pixels planted. The box edges are also
 * multiples of 4 for the CO5300 window alignment. */
static void invalidate_strings(struct app_rhythm *state)
{
    if (state->spans == NULL) {
        return;
    }
    const int bx0 = (int)(APP_RHYTHM_CX - APP_RHYTHM_STRING_REACH);
    const int by0 = (int)(APP_RHYTHM_CY - APP_RHYTHM_STRING_REACH);
    invalidate(state, (gsp_rect_t) {
                          .x1 = (int16_t)bx0,
                          .y1 = (int16_t)by0,
                          .x2 = (int16_t)(bx0 + APP_RHYTHM_STRING_BOX),
                          .y2 = (int16_t)(by0 + APP_RHYTHM_STRING_BOX),
                      });
}

static gsp_rect_t wash_bounds(void)
{
    const float reach = APP_RHYTHM_WASH_R + 2.0f;
    return bounds_rect(APP_RHYTHM_CX - reach, APP_RHYTHM_CY - reach, APP_RHYTHM_CX + reach,
                       APP_RHYTHM_CY + reach);
}

static gsp_rect_t time_bounds(void)
{
    return bounds_rect(APP_RHYTHM_CX - 84.0f, APP_RHYTHM_TIME_Y - 2.0f, APP_RHYTHM_CX + 84.0f,
                       APP_RHYTHM_TIME_Y + 16.0f);
}

static gsp_rect_t text_bounds(const rhythm_text_bitmap_t *line, float y_top)
{
    if (line == NULL || line->alpha == NULL || line->width <= 0 || line->height <= 0) {
        return bounds_rect(0.0f, 0.0f, 1.0f, 1.0f);
    }
    const float left = floorf(APP_RHYTHM_CX - (float)line->width * 0.5f) - 2.0f;
    const float top = floorf(y_top) - 2.0f;
    return bounds_rect(left, top, left + (float)line->width + 4.0f,
                       top + (float)line->height + 4.0f);
}

/* Text line redrawn wherever the line is centred or scrolling. */
static gsp_rect_t text_view_bounds(const rhythm_text_bitmap_t *line, int height_fallback,
                                   int max_width, float y_top)
{
    const int height = (line != NULL && line->height > 0) ? line->height : height_fallback;
    const float left = floorf(APP_RHYTHM_CX - (float)max_width * 0.5f) - 2.0f;
    const float top = floorf(y_top) - 2.0f;
    return bounds_rect(left, top, left + (float)max_width + 4.0f,
                       top + (float)height + 4.0f);
}

static gsp_rect_t cover_bounds(void)
{
    const float reach = APP_RHYTHM_COVER_R + 2.0f;
    return bounds_rect(APP_RHYTHM_CX - reach, APP_RHYTHM_CY - reach, APP_RHYTHM_CX + reach,
                       APP_RHYTHM_CY + reach);
}

static gsp_rect_t combo_bounds(void)
{
    /* Wide enough for the longest faded form "999+9" (5 glyphs). */
    return bounds_rect(APP_RHYTHM_CX - 56.0f, APP_RHYTHM_COUNTER_Y - 2.0f,
                       APP_RHYTHM_CX + 56.0f,
                       APP_RHYTHM_COUNTER_Y + 7.0f * APP_RHYTHM_COUNTER_PX + 2.0f);
}

/* Re-rasterises one text line only when its string changes. */
static void sync_text_line(struct app_rhythm *state, rhythm_text_bitmap_t *line, char *shown,
                           size_t cap, const char *text, int px, int max_width, float y_top,
                           bool shown_page)
{
    if (shown == NULL || text == NULL || cap == 0) {
        return;
    }
    if (strncmp(shown, text, cap - 1) == 0) {
        return;
    }
    if (shown_page && line->alpha != NULL) {
        invalidate(state, text_bounds(line, y_top));
    }
    app_rhythm_text_free(line);
    strncpy(shown, text, cap - 1);
    shown[cap - 1] = '\0';
    if (shown[0] != '\0') {
        if (!app_rhythm_text_render(text, px, max_width, line)) {
            memset(line, 0, sizeof(*line));
        }
    }
    if (shown_page && line->alpha != NULL) {
        invalidate(state, text_bounds(line, y_top));
    }
}

/* Title/artist lines are rendered in full; when they outgrow the viewport the
 * renderer scrolls them through the same centred band instead of truncating. */
static void sync_scroll_line(struct app_rhythm *state, rhythm_text_bitmap_t *line, char *shown,
                             size_t cap, const char *text, int px, int max_width, float y_top,
                             bool shown_page, bool *scrollable, float *scroll, float *pause,
                             int *drawn_offset)
{
    if (shown == NULL || text == NULL || cap == 0) {
        return;
    }
    if (strncmp(shown, text, cap - 1) == 0) {
        return;
    }
    const int fallback_h = app_rhythm_text_height(px);
    if (shown_page) {
        invalidate(state, text_view_bounds(line, fallback_h, max_width, y_top));
    }
    app_rhythm_text_free(line);
    strncpy(shown, text, cap - 1);
    shown[cap - 1] = '\0';
    *scrollable = false;
    *scroll = 0.0f;
    *pause = APP_RHYTHM_SCROLL_PAUSE_S;
    *drawn_offset = 0;
    if (shown[0] != '\0') {
        if (app_rhythm_text_render(text, px, 0, line)) {
            *scrollable = line->width > max_width;
        } else {
            memset(line, 0, sizeof(*line));
        }
    }
    if (shown_page) {
        invalidate(state, text_view_bounds(line, fallback_h, max_width, y_top));
    }
}

static void update_scroll_line(struct app_rhythm *state, const rhythm_text_bitmap_t *line,
                               int height_fallback, bool scrollable, float *scroll, float *pause,
                               int *drawn_offset, int max_width, float y_top, bool shown,
                               float dt)
{
    if (!scrollable || line->alpha == NULL || line->width <= 0) {
        return;
    }
    if (*pause > 0.0f) {
        *pause -= dt;
        if (*pause > 0.0f) {
            return;
        }
    }
    const float period = (float)line->width + APP_RHYTHM_SCROLL_GAP;
    *scroll += dt * APP_RHYTHM_SCROLL_SPEED;
    if (*scroll >= period) {
        *scroll -= period;
    }
    const int off = (int)floorf(*scroll);
    if (off != *drawn_offset) {
        *drawn_offset = off;
        if (shown) {
            invalidate(state, text_view_bounds(line, height_fallback, max_width, y_top));
        }
    }
}

/* Bounding box of the progress arc between two fractions (top = 0, clockwise).
 * The radial span covers the whole progress stroke and the head dot, not just
 * the stroke's outer edge: the earlier box hugged the outer radius, so each
 * sliver repaint only painted the outer part of the band and the inner half was
 * left showing the dim track, which is why the arc looked broken and blobby. */
static gsp_rect_t arc_span_rect(float from, float to)
{
    const float half = APP_RHYTHM_PROGRESS_HALF_W + APP_RHYTHM_PROGRESS_SOFT + 1.0f;
    const float head = APP_RHYTHM_PROGRESS_HEAD_R + 1.5f;
    const float glow = APP_RHYTHM_ARC_GLOW_IN + 1.0f;
    float reach = half > head ? half : head;
    if (glow > reach) {
        reach = glow;
    }
    const float r_out = APP_RHYTHM_BOWL_R + reach;
    const float r_in = APP_RHYTHM_BOWL_R - reach;
    const float a0 = from * 360.0f;
    const float a1 = to * 360.0f;
    int steps = (int)ceilf((a1 - a0) / 3.0f);
    if (steps < 1) {
        steps = 1;
    }
    float x1 = APP_RHYTHM_CX + r_out;
    float x2 = APP_RHYTHM_CX - r_out;
    float y1 = APP_RHYTHM_CY + r_out;
    float y2 = APP_RHYTHM_CY - r_out;
    for (int i = 0; i <= steps; ++i) {
        const float a = (a0 + (a1 - a0) * (float)i / (float)steps) * APP_RHYTHM_DEG_TO_RAD;
        const float px = sinf(a);
        const float py = -cosf(a);
        for (int k = 0; k < 2; ++k) {
            const float r = k == 0 ? r_out : r_in;
            const float x = APP_RHYTHM_CX + px * r;
            const float y = APP_RHYTHM_CY + py * r;
            x1 = x < x1 ? x : x1;
            x2 = x > x2 ? x : x2;
            y1 = y < y1 ? y : y1;
            y2 = y > y2 ? y : y2;
        }
    }
    return bounds_rect(x1 - 1.0f, y1 - 1.0f, x2 + 1.0f, y2 + 1.0f);
}

/* One rectangle around the whole progress ring: a page turn repaints it in a
 * single dirty area instead of a fan of overlapping arc chunks. */
static gsp_rect_t arc_ring_rect(void)
{
    const float reach = APP_RHYTHM_BOWL_R + APP_RHYTHM_ARC_GLOW_IN + 2.0f;
    return bounds_rect(APP_RHYTHM_CX - reach, APP_RHYTHM_CY - reach, APP_RHYTHM_CX + reach,
                       APP_RHYTHM_CY + reach);
}

/* Bounding box of the bright head dot at the end of the progress arc. */
static gsp_rect_t arc_head_rect(float fraction)
{
    const float angle = fraction * 360.0f * APP_RHYTHM_DEG_TO_RAD;
    const float hx = APP_RHYTHM_CX + sinf(angle) * APP_RHYTHM_BOWL_R;
    const float hy = APP_RHYTHM_CY - cosf(angle) * APP_RHYTHM_BOWL_R;
    const float reach = APP_RHYTHM_PROGRESS_HEAD_R + 2.0f;
    return bounds_rect(hx - reach, hy - reach, hx + reach, hy + reach);
}

static bool rect_has_area(gsp_rect_t rect)
{
    return rect.x2 > rect.x1 && rect.y2 > rect.y1;
}

/* Builds the damage for one progress change. The head only ever moves a small
 * step per tick (a seek is eased at APP_RHYTHM_PROGRESS_SEEK_STEP), so this is
 * always one narrow slice around the old and new head: a fragmented set of
 * arc rectangles would overflow the renderer's invalidation list and leave
 * unrepainted stretches of the rim behind a seek. */
static void progress_queue_change(struct app_rhythm *state, float from, float to,
                                  gsp_rect_t *single)
{
    (void)state;
    *single = (gsp_rect_t) {0};
    const float lo = from < to ? from : to;
    const float hi = from < to ? to : from;
    const bool head_from = from > 0.0f && from < 0.9995f;
    const bool head_to = to > 0.0f && to < 0.9995f;
    gsp_rect_t rect = arc_span_rect(lo, hi);
    if (head_from) {
        rect = rect_union(rect, arc_head_rect(from));
    }
    if (head_to) {
        rect = rect_union(rect, arc_head_rect(to));
    }
    *single = rect;
}

/* Ages the rolling progress damage one tick and resubmits whatever is still
 * active, so an invalidation absorbed by an in-flight frame is retried. */
static void progress_flush_damage(struct app_rhythm *state, gsp_rect_t rect_now)
{
    const int slot = state->progress_damage_next;
    state->progress_damage[slot] = rect_now;
    state->progress_damage_next = (slot + 1) % APP_RHYTHM_PROGRESS_DAMAGE_FRAMES;
    gsp_rect_t damage = {0};
    bool any = false;
    for (int i = 0; i < APP_RHYTHM_PROGRESS_DAMAGE_FRAMES; ++i) {
        if (!rect_has_area(state->progress_damage[i])) {
            continue;
        }
        damage = any ? rect_union(damage, state->progress_damage[i]) : state->progress_damage[i];
        any = true;
    }
    if (any) {
        invalidate(state, damage);
    }
}

static void progress_reset_damage(struct app_rhythm *state)
{
    memset(state->progress_damage, 0, sizeof(state->progress_damage));
    state->progress_damage_next = 0;
}

static gsp_rect_t card_rect(void)
{
    return bounds_rect(APP_RHYTHM_CARD_X0 - 1.0f, APP_RHYTHM_CARD_Y0 - 1.0f,
                       APP_RHYTHM_CARD_X1 + 1.0f, APP_RHYTHM_CARD_Y1 + 1.0f);
}

static gsp_rect_t slider_rect(void)
{
    const float reach = APP_RHYTHM_CARD_KNOB_R + 1.0f;
    return bounds_rect(APP_RHYTHM_CARD_BAR_X0 - reach, APP_RHYTHM_CARD_BAR_Y - reach,
                       APP_RHYTHM_CARD_BAR_X1 + reach, APP_RHYTHM_CARD_BAR_Y + reach);
}

static gsp_rect_t play_button_rect(void)
{
    const float reach = APP_RHYTHM_PLAY_R + 1.0f;
    return bounds_rect(APP_RHYTHM_CX - reach, APP_RHYTHM_CY - reach, APP_RHYTHM_CX + reach,
                       APP_RHYTHM_CY + reach);
}

static int button_at(float x, float y)
{
    const float dxp = x - APP_RHYTHM_CX;
    const float dyp = y - APP_RHYTHM_CY;
    if (dxp * dxp + dyp * dyp <= APP_RHYTHM_PLAY_HIT * APP_RHYTHM_PLAY_HIT) {
        return 1;
    }
    return -1;
}

/* Maps a point on the card's slider to a volume. Outside the track it pins to an
 * end, which is what a finger that ran off the panel edge expects. */
static int volume_at(float x)
{
    const float span = APP_RHYTHM_CARD_BAR_X1 - APP_RHYTHM_CARD_BAR_X0;
    float level = (x - APP_RHYTHM_CARD_BAR_X0) / span;
    level = level < 0.0f ? 0.0f : (level > 1.0f ? 1.0f : level);
    return (int)(level * 100.0f + 0.5f);
}

/* Turns the page if the gesture that is under way is a long enough horizontal
 * swipe; each edge clamps, so the game page has nothing to its left. */
static bool page_swipe(struct app_rhythm *state, float x, float y)
{
    if (state->swipe_fired) {
        return false;
    }
    const float dx = x - state->swipe_x0;
    const float dy = y - state->swipe_y0;
    if (fabsf(dx) < APP_RHYTHM_SWIPE_TRIGGER || fabsf(dx) < 1.5f * fabsf(dy)) {
        return false;
    }
    if (dx < 0.0f && !state->page_player) {
        state->page_player = true;
        state->swipe_fired = true;
        return true;
    }
    if (dx > 0.0f && state->page_player) {
        state->page_player = false;
        state->swipe_fired = true;
        return true;
    }
    return false;
}

static void player_press(struct app_rhythm *state, float x, float y)
{
    if (state->card_open) {
        /* The slider is the card's only control; any other touch closes it. */
        if (fabsf(y - APP_RHYTHM_CARD_BAR_Y) <= APP_RHYTHM_CARD_BAR_HIT) {
            const int volume = volume_at(x);
            state->touch_mode = APP_RHYTHM_TOUCH_SLIDER;
            state->volume_pending = volume;
            state->media.volume = (uint8_t)volume;
            return;
        }
        state->card_open = false;
        state->touch_mode = APP_RHYTHM_TOUCH_IDLE;
        return;
    }
    if (y <= APP_RHYTHM_PULL_ZONE) {
        state->touch_mode = APP_RHYTHM_TOUCH_PULL;
        state->swipe_x0 = x;
        state->swipe_y0 = y;
        state->swipe_fired = false;
        return;
    }
    if (state->page_player) {
        const int button = button_at(x, y);
        if (button >= 0) {
            state->touch_mode = APP_RHYTHM_TOUCH_BUTTON;
            state->btn_lit = (int8_t)button;
            return;
        }
    }
    /* Whatever else the finger lands on is the start of a page swipe; a press that
     * never travels far enough simply does nothing. */
    state->touch_mode = APP_RHYTHM_TOUCH_SWIPE;
    state->swipe_x0 = x;
    state->swipe_y0 = y;
    state->swipe_fired = false;
}

static void player_move(struct app_rhythm *state, float x, float y)
{
    switch (state->touch_mode) {
    case APP_RHYTHM_TOUCH_SLIDER: {
        const int volume = volume_at(x);
        state->volume_pending = volume;
        state->media.volume = (uint8_t)volume;
        break;
    }
    case APP_RHYTHM_TOUCH_BUTTON:
        state->btn_lit = (int8_t)button_at(x, y);
        break;
    case APP_RHYTHM_TOUCH_PULL: {
        /* A pull that starts in the top band may still be meant as a page swipe if
         * it goes sideways instead of down. */
        if (page_swipe(state, x, y)) {
            break;
        }
        const float dy = y - state->swipe_y0;
        if (dy > APP_RHYTHM_PULL_TRIGGER) {
            state->card_open = true;
            state->touch_mode = APP_RHYTHM_TOUCH_IDLE;
        }
        break;
    }
    case APP_RHYTHM_TOUCH_SWIPE:
        (void)page_swipe(state, x, y);
        break;
    default:
        break;
    }
}

static void player_release(struct app_rhythm *state, float x, float y)
{
    if (state->touch_mode == APP_RHYTHM_TOUCH_BUTTON && state->player) {
        const int button = button_at(x, y);
        if (button == 1 && button == state->btn_lit && state->player->toggle) {
            state->player->toggle();
            ESP_LOGI(TAG, "transport toggle");
        }
    }
    state->btn_lit = -1;
    state->touch_mode = APP_RHYTHM_TOUCH_IDLE;
    state->touch_active = false;
}

/* Touch arrives as samples rather than transitions, on the render task immediately
 * before gesture routing. Nothing here repaints: the tick compares the page's state
 * with what is on screen and dirties it, so every invalidation this app issues comes
 * from one place. */
static void pointer_observer(esp_gsp_handle_t ui, int32_t x, int32_t y, bool pressed,
                             void *user_ctx)
{
    struct app_rhythm *state = user_ctx;
    (void)ui;
    if (!pressed) {
        if (state->touch_active) {
            player_release(state, (float)x, (float)y);
        }
    } else if (state->touch_active) {
        player_move(state, (float)x, (float)y);
    } else {
        state->touch_active = true;
        player_press(state, (float)x, (float)y);
    }
    /* Any pointer sample while the card is up restarts its idle countdown; the
     * tick closes it once the finger has been away for three seconds. */
    if (state->card_open) {
        state->card_touch_us = esp_timer_get_time();
    }
}

static void media_refresh(struct app_rhythm *state, int64_t now_us)
{
    if (now_us - state->media_poll_us < APP_RHYTHM_MEDIA_POLL_US) {
        return;
    }
    state->media_poll_us = now_us;
    if (state->player && state->player->read) {
        app_rhythm_media_t media;
        if (state->player->read(&media)) {
            /* A volume this device just set is ahead of the phone's echo by a poll or two,
             * and taking the echo would pull the knob back under the finger. */
            const uint8_t local = state->media.volume;
            state->media = media;
            if (now_us - state->volume_us < APP_RHYTHM_VOLUME_ECHO_US) {
                state->media.volume = local;
            }
            return;
        }
    }
}

/* The phone reports a position sample, not a clock: a page that only repaints on its
 * own tick has to carry the sample forward or the line advances in one-second
 * steps. */
static uint32_t media_position_ms(const struct app_rhythm *state, int64_t now_us)
{
    const app_rhythm_media_t *media = &state->media;
    if (!media->playing || media->position_us <= 0) {
        return media->position_ms;
    }
    uint32_t position = media->position_ms;
    const int64_t elapsed = (now_us - media->position_us) / 1000;
    if (elapsed > 0) {
        position += (uint32_t)elapsed;
    }
    if (media->duration_ms > 0 && position > media->duration_ms) {
        position = media->duration_ms;
    }
    return position;
}

/* Polls the player, applies a pending volume, dirties whatever the page now shows
 * differently from what it last painted, and switches pages when a swipe asked for
 * it. */
static void player_sync(struct app_rhythm *state, int64_t now_us, float dt)
{
    media_refresh(state, now_us);

    if (state->volume_pending >= 0 &&
        now_us - state->volume_us >= APP_RHYTHM_VOLUME_APPLY_US) {
        if (state->player && state->player->set_volume) {
            state->player->set_volume(state->volume_pending);
        }
        state->media.volume = (uint8_t)state->volume_pending;
        state->volume_pending = -1;
        state->volume_us = now_us;
    }

    const app_rhythm_media_t *media = &state->media;
    /* The page that is off screen still tracks what it would show, so turning to it
     * needs no second pass: the switch repaints all of it anyway. */
    const bool shown = state->page_drawn;
    const float previous = state->progress;
    gsp_rect_t progress_rect = {0};
    float target = 0.0f;
    if (media->duration_ms > 0) {
        target = (float)media_position_ms(state, now_us) / (float)media->duration_ms;
        target = target > 1.0f ? 1.0f : (target < 0.0f ? 0.0f : target);
    }
    float progress = previous;
    if (media->duration_ms == 0) {
        progress = 0.0f;
        state->progress_synced = false;
        state->progress_seeking = false;
    } else if (!state->progress_synced) {
        /* First reading: start exactly where the phone says. */
        progress = target;
        state->progress_synced = true;
        state->progress_seeking = false;
    } else if (!media->playing) {
        /* Paused: the stored position is the truth and stops moving. */
        progress = target;
        state->progress_seeking = false;
    } else {
        /* The phone reports position in coarse, delayed samples. Let the arc
         * advance on the local tick clock at a steady rate and use the sample
         * only for a gentle rate trim: a small dead band absorbs AVRCP jitter
         * instead of stalling the head, and the ±3% clamp removes the visible
         * one-hertz surge. A large offset is a seek and eases there at a
         * capped step per tick below, so the rim is never dirtied in one big
         * fragmented patch. */
        const float base_step = dt * 1000.0f / (float)media->duration_ms;
        const float nominal = previous + base_step;
        const float err_ms = (target - nominal) * (float)media->duration_ms;
        float p = nominal;
        if (state->progress_seeking || fabsf(err_ms) > APP_RHYTHM_PROGRESS_SEEK_MS) {
            if (!state->progress_seeking) {
                ESP_LOGI(TAG, "progress seek %.3f -> %.3f (%d ms off)", previous, target,
                         (int)err_ms);
            }
            state->progress_seeking = true;
            p = target;
        } else if (fabsf(err_ms) > APP_RHYTHM_PROGRESS_DEADBAND_MS) {
            float rate = err_ms * 0.001f / APP_RHYTHM_PROGRESS_CORRECT_S;
            if (rate > APP_RHYTHM_PROGRESS_RATE_MAX) {
                rate = APP_RHYTHM_PROGRESS_RATE_MAX;
            } else if (rate < -APP_RHYTHM_PROGRESS_RATE_MAX) {
                rate = -APP_RHYTHM_PROGRESS_RATE_MAX;
            }
            p = previous + base_step * (1.0f + rate);
        }
        progress = p > 1.0f ? 1.0f : (p < 0.0f ? 0.0f : p);
    }
    /* Ease large moves (seek, track change, pause jump) so each tick dirties a
     * narrow arc slice; the rim is erased progressively instead of through one
     * oversized or many-rectangle invalidation. */
    if (state->progress_synced && fabsf(progress - previous) > APP_RHYTHM_PROGRESS_SEEK_STEP) {
        progress = previous +
                   (progress > previous ? APP_RHYTHM_PROGRESS_SEEK_STEP
                                        : -APP_RHYTHM_PROGRESS_SEEK_STEP);
    }
    if (state->progress_seeking && fabsf(progress - target) <= 1e-5f) {
        state->progress_seeking = false;
    }
    if (!shown) {
        /* The page is off screen; track the fill so turning to it paints the
         * current position without a second poll. */
        state->progress = progress;
    } else if (fabsf(progress - previous) >= APP_RHYTHM_PROGRESS_STEP) {
        state->progress = progress;
        progress_queue_change(state, previous, progress, &progress_rect);
        const bool was_full = previous >= 0.9995f;
        const bool is_full = progress >= 0.9995f;
        if (was_full != is_full) {
            /* A full ring is painted without the anti-aliased cut at twelve
             * o'clock, so that seam changes when the fill crosses either way. */
            progress_rect = rect_union(progress_rect, arc_span_rect(0.0f, 0.004f));
        }
    }
    const uint32_t key = cover_key(media);
    if (key != state->cover_track) {
        state->cover_track = key;
        state->bg_ready = false;
        /* The wash and cover are drawn on both pages, so a track change dirties
         * their circle whether the player or the game is on screen. */
        invalidate(state, wash_bounds());
    }
    char time_text[24];
    const uint32_t pos_ms = media->duration_ms > 0
                                ? media_position_ms(state, now_us)
                                : media->position_ms;
    uint32_t pos_s = pos_ms / 1000u;
    uint32_t dur_s = media->duration_ms / 1000u;
    if (pos_s > 5999u) {
        pos_s = 5999u;
    }
    if (dur_s > 5999u) {
        dur_s = 5999u;
    }
    snprintf(time_text, sizeof(time_text), "%u:%02u / %u:%02u", (unsigned)(pos_s / 60u),
             (unsigned)(pos_s % 60u), (unsigned)(dur_s / 60u), (unsigned)(dur_s % 60u));
    if (strcmp(time_text, state->time_drawn) != 0) {
        strcpy(state->time_drawn, time_text);
        if (shown) {
            invalidate(state, time_bounds());
        }
    }
    const char *status =
        !media->connected ? "请连接蓝牙" : (media->playing ? "蓝牙播放中" : "已暂停");
    sync_text_line(state, &state->line_status, state->status_shown, sizeof(state->status_shown),
                   status, APP_RHYTHM_STATUS_PX, APP_RHYTHM_STATUS_MAX_W, APP_RHYTHM_STATUS_Y,
                   shown);
    sync_scroll_line(state, &state->line_title, state->title_shown, sizeof(state->title_shown),
                     media->title, APP_RHYTHM_TITLE_PX, APP_RHYTHM_TITLE_MAX_W,
                     APP_RHYTHM_TITLE_Y, shown, &state->title_scrollable, &state->title_scroll,
                     &state->title_pause, &state->title_offset_drawn);
    sync_scroll_line(state, &state->line_artist, state->artist_shown, sizeof(state->artist_shown),
                     media->artist, APP_RHYTHM_ARTIST_PX, APP_RHYTHM_ARTIST_MAX_W,
                     APP_RHYTHM_ARTIST_Y, shown, &state->artist_scrollable, &state->artist_scroll,
                     &state->artist_pause, &state->artist_offset_drawn);
    update_scroll_line(state, &state->line_title, app_rhythm_text_height(APP_RHYTHM_TITLE_PX),
                       state->title_scrollable, &state->title_scroll, &state->title_pause,
                       &state->title_offset_drawn, APP_RHYTHM_TITLE_MAX_W, APP_RHYTHM_TITLE_Y,
                       shown, dt);
    update_scroll_line(state, &state->line_artist, app_rhythm_text_height(APP_RHYTHM_ARTIST_PX),
                       state->artist_scrollable, &state->artist_scroll, &state->artist_pause,
                       &state->artist_offset_drawn, APP_RHYTHM_ARTIST_MAX_W,
                       APP_RHYTHM_ARTIST_Y, shown, dt);
    const uint32_t cover_gen = __atomic_load_n(&state->cover_gen, __ATOMIC_ACQUIRE);
    if (cover_gen != state->cover_gen_seen) {
        state->cover_gen_seen = cover_gen;
        state->bg_ready = false;
        /* Album art arrives on both pages: the game page shows the same cover
         * disc behind the bowl. */
        invalidate(state, cover_bounds());
    }
    if (media->playing != state->playing_drawn) {
        state->playing_drawn = media->playing;
        state->bg_ready = false;
        if (shown) {
            invalidate(state, play_button_rect());
        }
    }
    if (state->btn_lit != state->btn_lit_drawn) {
        const int previous = state->btn_lit_drawn;
        state->btn_lit_drawn = state->btn_lit;
        state->bg_ready = false;
        if (shown && (previous >= 0 || state->btn_lit >= 0)) {
            invalidate(state, play_button_rect());
        }
    }
    if (state->card_open && !state->touch_active &&
        now_us - state->card_touch_us >= APP_RHYTHM_CARD_IDLE_US) {
        state->card_open = false;
    }
    if (media->volume != state->volume_drawn) {
        state->volume_drawn = media->volume;
        if (state->card_drawn) {
            invalidate(state, slider_rect());
        }
    }
    if (state->card_open != state->card_drawn) {
        state->card_drawn = state->card_open;
        state->volume_drawn = media->volume;
        state->wifi_drawn = media->wifi_connected;
        state->bt_drawn = media->connected;
        invalidate(state, card_rect());
    } else if (state->card_drawn &&
               (media->wifi_connected != state->wifi_drawn ||
                media->connected != state->bt_drawn)) {
        state->wifi_drawn = media->wifi_connected;
        state->bt_drawn = media->connected;
        invalidate(state, card_rect());
    }

    if (state->page_player != state->page_drawn) {
        const bool to_player = state->page_player;
        state->page_drawn = to_player;
        progress_reset_damage(state);
        progress_rect = (gsp_rect_t) {0};
        const bool had_card = state->card_open;
        if (had_card) {
            state->card_open = false;
            state->card_drawn = false;
        }
        if (to_player) {
            /* The ball is the game's: it has to go before the controls arrive. */
            invalidate(state, ball_bounds(state->draw.ball_x, state->draw.ball_y));
            if (state->hit_fx) {
                /* A live spark can reach outside the ball's box; clear all of it
                 * before the player page paints over the field. */
                const float reach = APP_RHYTHM_HIT_FX_R + 8.0f;
                invalidate(state,
                           bounds_rect(state->hit_fx_x - reach, state->hit_fx_y - reach,
                                       state->hit_fx_x + reach, state->hit_fx_y + reach));
            }
            if (state->miss_fx) {
                const float reach = APP_RHYTHM_MISS_FX_R + 2.0f;
                invalidate(state,
                           bounds_rect(state->miss_fx_x - reach, state->miss_fx_y - reach,
                                       state->miss_fx_x + reach, state->miss_fx_y + reach));
            }
            invalidate(state, player_widget_rect());
            invalidate(state, arc_ring_rect());
            invalidate(state, time_bounds());
        } else {
            invalidate(state, player_widget_rect());
            invalidate(state, arc_ring_rect());
            invalidate(state, time_bounds());
            invalidate(state, ball_bounds(state->draw.ball_x, state->draw.ball_y));
        }
        /* The comb and the live rim arc belong to the game page, so their area
         * changes with the page whether or not the audio is moving them. */
        invalidate(state, needle_bounds(&state->draw));
        if (had_card) {
            invalidate(state, card_rect());
        }
        ESP_LOGI(TAG, "page %s", to_player ? "player" : "game");
    }
    if (shown) {
        progress_flush_damage(state, progress_rect);
    }
}

static void rhythm_tick(esp_gsp_handle_t ui, void *ctx)
{
    struct app_rhythm *state = ctx;
    if (state->gesture_pending != 0) {
        const int8_t gesture = state->gesture_pending;
        state->gesture_pending = 0;
        /* Tap gestures only belong to the player page: the game page is steered
         * by tilting the device, and an accidental tap while playing must not
         * change the song mid-rally. */
        if (state->page_player && state->media.connected && state->player) {
            if (gesture > 0 && state->player->next) {
                state->player->next();
                ESP_LOGI(TAG, "transport next (gesture)");
            } else if (gesture < 0 && state->player->prev) {
                state->player->prev();
                ESP_LOGI(TAG, "transport prev (gesture)");
            }
        }
    }
    /* The timer runs on the render task, which can miss periods while a frame is
     * being presented. Integrating the nominal period would then move the ball
     * slower than the surface it is standing on, so take the real interval. */
    const int64_t now_us = esp_timer_get_time();
    const float dt = state->last_tick_us ? (float)(now_us - state->last_tick_us) * 1e-6f
                                         : APP_RHYTHM_TICK_S;
    state->last_tick_us = now_us;
    /* The producer may return false without filling the buffer, so zero it. */
    float bands[APP_RHYTHM_BANDS] = {0};
    bool active = state->spectrum ? state->spectrum(bands, APP_RHYTHM_BANDS,
                                                    state->spectrum_ctx)
                                  : false;
    strings_step(state, bands, active, dt);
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

    /* Catch spark: the model reports at most one real catch per tick. It is a
     * game-page effect, so catches that happen while the player page is up are
     * dropped instead of appearing when the user swipes back. */
    if (state->page_player && state->page_drawn) {
        state->hit_fx = false;
    } else if (state->model.hit) {
        state->hit_fx = true;
        state->hit_fx_x = state->model.hit_x;
        state->hit_fx_y = state->model.hit_y;
        state->hit_fx_age = 0.0f;
        state->hit_fx_power = state->model.hit_power;
        state->hit_fx_sweet = state->model.sweet;
    } else if (state->hit_fx) {
        state->hit_fx_age += dt;
        if (state->hit_fx_age >= APP_RHYTHM_HIT_FX_S) {
            state->hit_fx = false;
        }
    }
    state->hit_fx_drawn = state->hit_fx;
    state->hit_fx_drawn_x = state->hit_fx_x;
    state->hit_fx_drawn_y = state->hit_fx_y;
    state->hit_fx_drawn_age = state->hit_fx_age;
    state->hit_fx_drawn_power = state->hit_fx_power;
    state->hit_fx_drawn_sweet = state->hit_fx_sweet;

    /* Break burst: same game-page-only rule as the catch spark. The model reports
     * a non-arc contact only when it actually cleared a live combo. */
    if (state->page_player && state->page_drawn) {
        state->miss_fx = false;
    } else if (state->model.combo_reset) {
        state->miss_fx = true;
        state->miss_fx_x = state->model.reset_x;
        state->miss_fx_y = state->model.reset_y;
        state->miss_fx_age = 0.0f;
        state->miss_fx_combo = state->model.reset_combo;
    } else if (state->miss_fx) {
        state->miss_fx_age += dt;
        if (state->miss_fx_age >= APP_RHYTHM_MISS_FX_S) {
            state->miss_fx = false;
        }
    }
    state->miss_fx_drawn = state->miss_fx;
    state->miss_fx_drawn_x = state->miss_fx_x;
    state->miss_fx_drawn_y = state->miss_fx_y;
    state->miss_fx_drawn_age = state->miss_fx_age;
    state->miss_fx_drawn_combo = state->miss_fx_combo;

    /* The flash is lit ink like the needles, so it dirties the same rectangle.
     * A change of combo also recolours the rim arc, which lives in the same box. */
    const bool flash_moved = state->model.flash != state->flash_drawn;
    state->flash_drawn = state->model.flash;
    const int combo_now = state->model.combo > 999 ? 999 : state->model.combo;
    const bool combo_moved = combo_now != state->combo_heat_drawn;
    state->combo_heat_drawn = combo_now;

    /* Counter: a catch shows the gain as a fading "+k" tag next to the old count
     * ("n+k"); once the tag has faded the count rolls over to the new total. A
     * non-arc contact drops the display straight to zero. The fade alpha is
     * quantised so the small counter rect is only dirtied when the level changes. */
    bool counter_changed = false;
    if (combo_now < state->combo_prev) {
        if (state->combo_base != 0 || state->combo_gain != 0) {
            state->combo_base = 0;
            state->combo_gain = 0;
            state->combo_gain_age = 0.0f;
            counter_changed = true;
        }
    } else if (combo_now > state->combo_prev) {
        state->combo_base = state->combo_prev;
        state->combo_gain = combo_now - state->combo_prev;
        state->combo_gain_age = 0.0f;
        counter_changed = true;
    } else if (state->combo_gain > 0) {
        state->combo_gain_age += dt;
        if (state->combo_gain_age >= APP_RHYTHM_GAIN_FADE_S) {
            state->combo_base = combo_now;
            state->combo_gain = 0;
            state->combo_gain_age = 0.0f;
            counter_changed = true;
        }
    } else if (state->combo_base != combo_now) {
        state->combo_base = combo_now;
        counter_changed = true;
    }
    state->combo_prev = combo_now;
    uint32_t gain_alpha = 0;
    if (state->combo_gain > 0) {
        float remaining = 1.0f - state->combo_gain_age / APP_RHYTHM_GAIN_FADE_S;
        remaining = remaining < 0.0f ? 0.0f : remaining;
        int level = (int)ceilf(remaining * (float)APP_RHYTHM_GAIN_FADE_STEPS);
        if (level < 1) {
            level = 1;
        } else if (level > APP_RHYTHM_GAIN_FADE_STEPS) {
            level = APP_RHYTHM_GAIN_FADE_STEPS;
        }
        gain_alpha = (uint32_t)((level * 255) / APP_RHYTHM_GAIN_FADE_STEPS);
    }
    if (state->combo_base != state->combo_base_drawn ||
        state->combo_gain != state->combo_gain_drawn ||
        gain_alpha != state->combo_gain_alpha_drawn) {
        counter_changed = true;
    }
    state->combo_base_drawn = state->combo_base;
    state->combo_gain_drawn = state->combo_gain;
    state->combo_gain_alpha_drawn = gain_alpha;

    bool needles_moved = arc_moved || flash_moved || combo_moved;
    for (int i = 0; i < APP_RHYTHM_BANDS; ++i) {
        if (fabsf(state->model.radius[i] - state->radius_cache[i]) >= 0.25f) {
            needles_moved = true;
        }
        state->radius_cache[i] = state->model.radius[i];
    }

    const gsp_rect_t needle_now = needle_bounds(&state->model);
    gsp_rect_t ball_now = ball_bounds(state->model.ball_x, state->model.ball_y);
    if (state->hit_fx) {
        /* The spark ring reaches this far from the strike point; its box rides
         * along with the ball's damage window so it never costs a second present. */
        const float reach = APP_RHYTHM_HIT_FX_R + 8.0f;
        ball_now = rect_union(ball_now,
                              bounds_rect(state->hit_fx_x - reach, state->hit_fx_y - reach,
                                          state->hit_fx_x + reach, state->hit_fx_y + reach));
    }
    if (state->miss_fx) {
        const float reach = APP_RHYTHM_MISS_FX_R + 2.0f;
        ball_now = rect_union(ball_now,
                              bounds_rect(state->miss_fx_x - reach, state->miss_fx_y - reach,
                                          state->miss_fx_x + reach, state->miss_fx_y + reach));
    }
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
        /* A request the renderer refused outright; it still owes a repaint, and it
         * may belong to either page, so it is submitted on its own instead of being
         * folded into the fan's rectangle. */
        const gsp_rect_t pending = state->pending_rect;
        state->pending_valid = false;
        invalidate(state, pending);
    }

    /* A present costs ~9 ms whatever its area, while drawing costs ~0.5 us per
     * pixel, so merging two regions is worth it as long as the union wastes less
     * than that. While the ball is over the fan the waste is small; when it flies
     * to the middle, two presents are cheaper than one big repaint.
     *
     * The player page draws neither the comb nor the arc: its own string ring is
     * the only thing that moves there, and the player tick dirties that band. The model still
     * steps while that page is up, which is how the game page finds the ball where
     * it would have got to. */
    if (!state->page_drawn) {
        /* The counter rect rides with the ball's submission when merging wastes
         * little, so a counter repaint never costs a second present on its own. */
        const gsp_rect_t counter_rect = combo_bounds();
        bool counter_merged = false;
        if (counter_changed) {
            const gsp_rect_t merged = rect_union(ball_union, counter_rect);
            const int32_t merged_px =
                (int32_t)(merged.x2 - merged.x1) * (int32_t)(merged.y2 - merged.y1);
            const int32_t used_px =
                (int32_t)(ball_union.x2 - ball_union.x1) *
                    (int32_t)(ball_union.y2 - ball_union.y1) +
                (int32_t)(counter_rect.x2 - counter_rect.x1) *
                    (int32_t)(counter_rect.y2 - counter_rect.y1);
            if (merged_px - used_px <= APP_RHYTHM_MERGE_WASTE_PX) {
                ball_union = merged;
                counter_merged = true;
            }
        }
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
        if (counter_changed && !counter_merged) {
            invalidate(state, counter_rect);
        }
    }
    /* The page's own controls are never merged with the field: they sit inside the
     * bowl, so a union would repaint the whole interior for nothing. */
    const bool player_was_shown = state->page_drawn;
    player_sync(state, now_us, dt);
    /* The strings breathe and drift every tick, so the whole band is dirtied while
     * the player page is up. A page turn already dirtied the whole player widget,
     * so the first frame on the page does not need this band on its own. */
    if (state->page_drawn && player_was_shown) {
        invalidate_strings(state);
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
    state->btn_lit = -1;
    state->btn_lit_drawn = -1;
    state->volume_pending = -1;
    (void)app_rhythm_text_init();
    state->cover_lock = xSemaphoreCreateMutex();
    if (state->cover_lock != NULL) {
        state->cover_pixels = heap_caps_malloc((size_t)APP_RHYTHM_COVER_SIZE *
                                                   APP_RHYTHM_COVER_SIZE * sizeof(uint16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (state->cover_pixels == NULL) {
            ESP_LOGW(TAG, "no PSRAM for album art; gradient cover stays");
        }
    }
    app_rhythm_model_init(&state->model);
    state->arc_drawn = state->model.arc_deg;
    memcpy(&state->draw, &state->model, sizeof(state->draw));
    strings_init_tables(state);
    state->string_phase[0][0] = 0.4f;
    state->string_phase[0][1] = 1.2f;
    state->string_phase[1][0] = 2.1f;
    state->string_phase[1][1] = 0.3f;
    state->string_phase[2][0] = 1.1f;
    state->string_phase[2][1] = 2.6f;
    strings_build_polar(state);
    strings_prepare(state);
    state->bg_cache = heap_caps_malloc((size_t)APP_RHYTHM_FIELD_W * APP_RHYTHM_FIELD_H *
                                           sizeof(uint16_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (state->bg_cache == NULL) {
        ESP_LOGW(TAG, "no PSRAM for the player backdrop cache; drawing it per frame");
    }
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
    /* A board with no touch panel simply never calls this back, which is the same
     * device as one whose glass is dead: the field still plays. */
    const esp_gsp_err_t touch_err = esp_gsp_set_pointer_observer(ui, pointer_observer, state);
    if (touch_err != ESP_GSP_OK) {
        ESP_LOGW(TAG, "transport is inert, no pointer observer (%d)", (int)touch_err);
    }
    *out_handle = state;
    ESP_LOGI(TAG, "ball field ready (%d bands)", APP_RHYTHM_BANDS);
    return ESP_GSP_OK;
}

esp_gsp_err_t app_rhythm_set_player(app_rhythm_handle_t handle,
                                   const app_rhythm_player_t *player)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    handle->player = player;
    /* The next poll picks the player up immediately instead of after the usual
     * interval, so a caller that attaches late does not wait. */
    handle->media_poll_us = 0;
    return ESP_GSP_OK;
}

void app_rhythm_gesture_next(app_rhythm_handle_t handle)
{
    if (handle != NULL) {
        handle->gesture_pending = 1;
    }
}

void app_rhythm_gesture_prev(app_rhythm_handle_t handle)
{
    if (handle != NULL) {
        handle->gesture_pending = -1;
    }
}

esp_err_t app_rhythm_set_cover(app_rhythm_handle_t handle, uint32_t track_id,
                               const uint16_t *rgb565, int size)
{
    if (handle == NULL || rgb565 == NULL || size != APP_RHYTHM_COVER_SIZE) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    if (handle->cover_lock == NULL || handle->cover_pixels == NULL) {
        return ESP_GSP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(handle->cover_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_GSP_ERR_TIMEOUT;
    }
    memcpy(handle->cover_pixels, rgb565,
           (size_t)size * (size_t)size * sizeof(uint16_t));
    handle->cover_id = track_id;
    __atomic_add_fetch(&handle->cover_gen, 1u, __ATOMIC_RELEASE);
    xSemaphoreGive(handle->cover_lock);
    ESP_LOGI(TAG, "cover published for track %08lx", (unsigned long)track_id);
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
    app_rhythm_text_free(&state->line_status);
    app_rhythm_text_free(&state->line_title);
    app_rhythm_text_free(&state->line_artist);
    if (state->cover_pixels != NULL) {
        heap_caps_free(state->cover_pixels);
    }
    if (state->bg_cache != NULL) {
        heap_caps_free(state->bg_cache);
    }
    if (state->polar != NULL) {
        heap_caps_free(state->polar);
    }
    if (state->spans != NULL) {
        heap_caps_free(state->spans);
    }
    if (state->cover_lock != NULL) {
        vSemaphoreDelete(state->cover_lock);
    }
    free(state);
    *handle = NULL;
    return ESP_GSP_OK;
}
