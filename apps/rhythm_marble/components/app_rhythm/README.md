# app_rhythm

Draws the ball field: a stationary rim arc with 48 needles reaching inward from it
plus a ball that bounces on those needle tips. The field covers the whole 480x480
panel; there is no label strip. The model is pure C with no allocation, no locks
and no globals; the drawing half is a GSP Canvas producer.

Public API: `app_rhythm_create()`, `app_rhythm_read()`, `app_rhythm_destroy()`.
The spectrum arrives as an `app_rhythm_spectrum_fn` callback, so this component
never links the audio producer.

## Scene contract

`ui/main.json` authors one image object named `field`, bound as `field`, at
`0,0 480x480`. GSP requires the authored target of a Canvas draw callback to be an
unscaled, profile-native opaque image, so the placeholder is an opaque PNG packed
as `rle16`; an SVG is compiled with an alpha channel and the device rejects it with
"placeholder is incompatible". `APP_RHYTHM_FIELD_W/H` must match the authored size
because every dirty rectangle is canvas-local.

`app_rhythm.c` includes the generated bundle header with
`GSP_BUNDLE_ENABLE_RAW_IDS` defined, which is what exposes the scene-local
`GSP_RHYTHM_BIND_FIELD` index. Without that define the bind macros stay `#undef`ed.

## Threading and ownership

- `app_rhythm_create()` must run on the application task after GSP started.
- The 20 ms tick is a GSP timer, so it runs in render-task context; Canvas
  invalidation from there is legal.
- The draw callback runs in render-task context and must not block or call a
  GSP API that changes state. It reads only the model snapshot.
- `app_rhythm_read()` may be called from any task for diagnostics. Values are
  copied field by field, so a concurrent frame can tear a float; use it for logs,
  not for control decisions.
- `app_rhythm_destroy()` deletes the timer, stops the Canvas and flushes before
  freeing the callback context. GSP keeps the context pointer until then, so
  freeing earlier would leave the renderer with a dangling pointer.

## Dirty rectangles

Per-needle invalidation overflows LVGL's `LV_INV_BUF_SIZE` (32) and degrades every
frame to a full repaint; with exactly 32 entries nothing merges and the fragmented
flushes ghost the ring. This component issues two tight rectangles instead: the
needle fan and the ball, each unioned with its own previous position so a
retracting needle or a moved ball repaints what it vacated.

The two are merged into one present whenever the union wastes less than
`APP_RHYTHM_MERGE_WASTE_PX` (5000 px) on pixels neither region needs: a present
costs ~9 ms whatever its area, while drawing costs ~0.5 us per pixel. The ball
rides the tips most of the time, so the waste is usually small.

Measured on device (20 ms tick, 480x480 CO5300):

| Work | Cost |
| --- | --- |
| Draw the 216x57 fan | 4.1 ms |
| Draw the 44x39 ball | 1.3 ms |
| One present | ~9 ms, independent of area |
| Frame with the fan + ball dirty | ~24 ms, 41 fps |

Frame rate is set by the present path, not by the dirty area: shrinking the crown
from a 232x77 fan to 205x50 and going from five presents per frame to two moved the
number only from 19 to 20 fps as long as TE sync was on. See the app README for the
TE measurement that unlocked the current 41 fps.


## Drawing

Everything is anti-aliased by analytic coverage: `draw_capsule()` blends each pixel
by its distance to the segment, `draw_ball()` anti-aliases both the rim and the
body edge, and `fill_field()` only pays a square root in the one-pixel band around
the rim. Hard `put_pixel` writes made every diagonal needle a visible staircase.

The rim arc is a fixed circle: it is drawn as 47 capsules chained through the
needle tails at a constant `APP_RHYTHM_BOWL_R`, so the chord error is 0.01 px and
the stroke never depends on the band values. Drawing the needles first and the arc
last hides their tails and keeps the arc unbroken. An earlier version connected the
needle *tips* with a polyline, which turned the arc into a moving zigzag: measured
on the device, the per-column stroke radius now stays within 204.4..205.9 px against
a 205 px design radius.

## Model notes

The spectrum already maps -50..-6 dB to 0..1 in `app_audio_fft`, so the model only
applies gamma (`powf(1.5)`) and smoothing: attack 0.55, release 0.18 and a 0.12
slope limit per frame. Two normalizers were tried and removed: a global gain
amplified every band to its maximum, and a per-band auto-range collapsed to zero on
a steady loop.

The ball rolls on the rim outside the fan and on the needle tips inside it. The
tips are the only moving wall, and the same `radius[]` array feeds the drawing and
the collision, so what you see is literally what the ball hits. Three details make
the contact behave:

- the reflection normal is the **segment's** normal, not the radial one, which is
  what lets the waveform steer the bounce;
- a segment is 4.6 px and the ball is 16 px, so the ball covers about seven of
  them and only the nearest may supply the normal, or it reflects off a
  neighbour's slope and appears to pass through;
- the ball is pushed back out unconditionally, because the surface also moves by
  itself and can swallow the ball between two frames. The rim stays as a
  non-reflecting backstop so a collapsing valley cannot leak the ball out.

Physics sub-steps are capped at 4 px of travel so a 900 px/s ball cannot skip a
single loud tip. Gravity is 900 px/s² with restitution 0.92, and every contact
restores at least 180 px/s: restitution always takes energy back, and without the
floor the ball settles into one groove and the music stops moving it. The ball is
drawn last, so it simply occludes whatever passes under it.
