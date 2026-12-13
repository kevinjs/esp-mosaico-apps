# app_rhythm

Draws the ball field: a 48-needle fan on the bowl's lower arc plus a ball that
bounces inside the circle and rides the deformed floor. The model is pure C with
no allocation, no locks and no globals; the drawing half is a GSP Canvas producer.

Public API: `app_rhythm_create()`, `app_rhythm_read()`, `app_rhythm_destroy()`.
The spectrum arrives as an `app_rhythm_spectrum_fn` callback, so this component
never links the audio producer.

## Scene contract

`ui/main.json` authors one image object named `field`, bound as `field`, at
`0,0 480x400`. GSP requires the authored target of a Canvas draw callback to be an
unscaled, profile-native opaque image; the scene must keep that size, because
`APP_RHYTHM_FIELD_W/H` and the dirty rectangles are canvas-local pixels.

`app_rhythm.c` includes the generated bundle header with
`GSP_BUNDLE_ENABLE_RAW_IDS` defined, which is what exposes the scene-local
`GSP_RHYTHM_BIND_FIELD` index. Without that define the bind macros stay `#undef`ed.

## Threading and ownership

- `app_rhythm_create()` must run on the application task after GSP started.
- The 20 ms tick is a GSP timer, so it runs in render-task context; object text
  updates and Canvas invalidation from there are legal.
- The draw callback runs in render-task context and must not block or call a
  GSP API that changes state. It reads only the model snapshot.
- `app_rhythm_read()` may be called from any task for diagnostics. Values are
  copied field by field, so a concurrent frame can tear a float; use it for logs,
  not for control decisions.
- `app_rhythm_destroy()` deletes the timer, stops the Canvas and flushes before
  freeing the callback context. GSP keeps the context pointer until then, so
  freeing earlier would leave the renderer with a dangling pointer.

## Two dirty rects per frame

Per-needle invalidation overflows LVGL's `LV_INV_BUF_SIZE` (32) and degrades every
frame to a full repaint; with exactly 32 entries nothing merges and the fragmented
flushes ghost the ring. This component therefore issues at most two full-width
bands per frame:

1. the needle band, the union of the previous and current tip/base y range, so the
   rows a shrinking needle vacated are repainted;
2. the ball band, the union of the previous and current ball centre ± radius.

Dirty rectangles are full width because the needle fan spans almost the whole
432 px of tip spread and the wave line joins neighbouring tips. Keep the band
count at two; do not switch to per-needle rectangles.

## Model notes

Band energies are gamma-shaped (`powf(1.6)`), normalized by an adaptive gain and
smoothed with attack 0.55 / release 0.18 plus a 0.12 slope limit per frame.
Radius, notch length and colour all derive from the smoothed amplitude, so a band
that shrinks repaints fully inside the band instead of leaving a ghost.

The ball integrates gravity 900 px/s² with restitution 0.86 and sub-steps whenever
it would travel more than 0.8 ball radii in one tick, so a loud frame cannot tunnel
it through the bowl. Loud frames also push the ball back towards the centre
(`APP_RHYTHM_WAVE_KICK`), which keeps the motion tied to the music instead of
settling against the wall.
