# app_rhythm

Draws the ball field: a rim arc carrying 48 needles that reach inward from it plus a
ball that bounces on those needle tips. The fan's centre starts at the bottom of the
panel and follows the device's tilt from there. The field covers the whole 480x480
panel; there is no label strip. The model is pure C with no allocation, no locks
and no globals; the drawing half is a GSP Canvas producer.

Public API: `app_rhythm_create()`, `app_rhythm_read()`, `app_rhythm_destroy()`, and
`app_rhythm_set_tilt()` for the fan's lean source. The spectrum arrives as an
`app_rhythm_spectrum_fn` callback and the tilt as an `app_rhythm_tilt_fn` callback,
so this component links neither the audio producer nor the IMU.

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
  GSP API that changes state. It reads `state->draw`, a copy the tick makes right
  after the physics step and before the dirty rectangles are computed, never the
  live model: the renderer may run the callback after the next tick, and drawing
  live state then paints outside the rectangle that was just registered.
- `app_rhythm_read()` may be called from any task for diagnostics. Values are
  copied field by field, so a concurrent frame can tear a float; use it for logs,
  not for control decisions.
- `app_rhythm_destroy()` deletes the timer, stops the Canvas and flushes before
  freeing the callback context. GSP keeps the context pointer until then, so
  freeing earlier would leave the renderer with a dangling pointer.

## Following the device

`app_rhythm_set_tilt()` hands the field a callback that reports where world-down is
on the panel, in screen degrees; the fan's centre starts at 90 (the panel's bottom)
and is eased there by `app_rhythm_model_aim()`. The easing is a first-order lag
stepped with the real frame interval, `k = dt / (tau + dt)` with tau 0.12 s, so it
cannot overshoot however long a frame took, and the shorter way round is taken so a
tilt across 0 degrees does not swing the fan the long way. A `false` reading holds
the fan where it is, which is what a device without an IMU reports for its whole
life and what a face-up device reports too: with less than `APP_TILT_MIN_G` of
gravity in the panel's plane there is no direction to follow, only noise.

The fan is repainted as a whole, so `APP_RHYTHM_ARC_REDRAW_DEG` (0.1 degree, about
a third of a pixel at the rim) gates the invalidation: a resting device's target
wobbles by a fraction of a degree every sample, and repainting the fan for that
would spend the frame budget on nothing. The comparison runs against the angle the
last repaint was asked for, not the previous frame's, so slow drift still lands a
repaint instead of accumulating silently.

## Dirty rectangles

Per-needle invalidation overflows LVGL's `LV_INV_BUF_SIZE` (32) and degrades every
frame to a full repaint; with exactly 32 entries nothing merges and the fragmented
flushes ghost the ring. This component issues two tight rectangles instead: the
needle fan and the ball, each unioned with its own recent positions so a retracting
needle or a moved ball repaints what it vacated.

The two are merged into one present whenever the union wastes less than
`APP_RHYTHM_MERGE_WASTE_PX` (5000 px) on pixels neither region needs: a present
costs ~9 ms whatever its area, while drawing costs ~0.5 us per pixel, so up to
5000 wasted pixels (~1.6 ms) is worth paying to drop a whole present. Since a loud
beat now throws the ball clear of the fan, the rectangles merge on quiet frames and
stay separate on loud ones.

An invalidation can be lost without an error. The timer runs on the render task, so
a tick lands while a frame is already in flight, and a dirty request issued then is
absorbed rather than queued; the call still returns `ESP_GSP_OK`. The old bookkeeping
dropped that frame's rectangle and moved on, so the ball's footprint from the
skipped frame stayed on screen as a shard of its orange rim until something else
repainted that spot — exactly the reported symptom, which is why the ball's previous
position alone is not enough.

Both regions therefore keep `APP_RHYTHM_DAMAGE_FRAMES` (3) rectangles and every
submission is the union of all of them, so the area dirtied two frames ago is
dirtied again now. One lost frame is covered by that window; the ball moves at most
7 px per tick, so the window costs about 2000 px of extra drawing. A request that
does return an error is kept in `pending_rect` and folded into the next tick.

Measured on device (20 ms tick, 480x480 CO5300):

| Work | Cost |
| --- | --- |
| Draw the 216x57 fan | 4.1 ms |
| Draw the 44x39 ball | 1.3 ms |
| One present | ~9 ms, independent of area |
| Frame with the fan + ball dirty | ~23 ms, 43 fps (24 px stroke) |
| Same, stroke at 30 px | ~25 ms, 39.5 fps |
| Same, stroke at 36 or 48 px | ~30 ms, 33 fps |

Those frame rates are measured with the fan at the bottom of the panel, and the fan's
own box is what sets them: a 60 degree sector is 228x42 there but 198x153 when the
device is held diagonally, so the same build renders 39.5 fps one way up and 33 fps the
other. The ball's rect is ~40x44 either way, and merging it into the fan's is usually
free (the waste is zero while the ball is over the fan), so tilting the device moves the
frame budget far more than the ball does.

Presenting is the one place where pixels cost more than drawing them. With the fan
and the ball uploaded separately (~17k px a frame) the present path spends about
1.1 us per pixel, roughly twice the 0.5 us the drawing half pays, so a rectangle a
few thousand pixels too large is worth several frames a second: growing the fan's
rect by seven pixels of radius, four rows, took the field from 42 to 35 fps. The
rect therefore stops at the rim plus its margin, and the arc's halo ends inside that
radius by construction rather than by clipping (`APP_RHYTHM_ARC_GLOW_OUT`, 3 px).

That last point is a correctness rule, not only a budget one. The callback paints
only inside the clip it is handed, so any ink that reaches past one clip and not
another makes the same pixel a different colour depending on which rectangle drew it
most recently. The ball's own 34x34 box is such a clip: with a seven-pixel outward
glow it crossed the rim near the ball's orbit and left a bright patch of halo, and
the ball's orange edge blended into it, which read as orange residue on the arc that
survived until the fan happened to repaint there. Ink bounded by geometry cannot
disagree with itself.

The tick period is not free to choose. The timer runs on the render task, which
services it once per loop, so a period that does not fit inside a frame is rounded
up to the next multiple: a 25 ms tick measured **33.3 fps** (exactly 30 ms) with
the same code that renders 43 fps at 20 ms. Any change here needs a fresh
measurement, not an estimate.

Frame rate is set by the present path, not by the dirty area: shrinking the crown
from a 232x77 fan to 205x50 and going from five presents per frame to two moved the
number only from 19 to 20 fps as long as TE sync was on. See the app README for the
TE measurement that unlocked the current frame budget.


## Drawing

Everything is anti-aliased by analytic coverage: `draw_capsule()` blends each pixel
by its distance to the segment, `draw_ball()` anti-aliases both the rim and the
body edge, and `fill_field()` only pays a square root in the one-pixel band around
the rim. Hard `put_pixel` writes made every diagonal needle a visible staircase.

Both rings are fixed circles drawn by `draw_ring()`, and every pixel of the stroke is
blended exactly once from its analytic distance to the centre: the squared distance
rejects everything outside the band before the single square root, so the edge is the
true circle. The rim is the play area's boundary all the way round and the ball stays
inside its inner edge; the rail is 7 px smaller, so the band between them is a
constant width. An earlier version chained 96 capsules of 3.75 degrees: the chords
scalloped the radius by 0.12 px and, worse, the two capsules meeting at each joint
blended the same edge pixel twice, leaving a bright dot every 3.75 degrees. Sampling
the drawn rim every 0.5 degrees over the top half (bilinear radius scan of the
stroke's integrated weight, 96th harmonic) put that dot at 1.58% of the mean for the
capsules and 0.23% for the analytic ring, and cut the rim's weight jitter from 3.16%
to 1.84%. The rewrite came from the user asking whether the rings were not perfect
circles; at 1x the defect is not visible, only the 8x zoom shows the scallop.

The rim is two things on one circle, and only one of them is bright. The full circle
is a dim track showing where the reflection arc can travel; the fan's own span is
drawn by `draw_rim_arc()` as the live surface: a 5.6 px core, a halo that falls off
over 7 px inward and 3 px outward (`APP_RHYTHM_ARC_GLOW_IN` / `_OUT`), and a straight
radial cut at each end, anti-aliased over one pixel, that lands on the end needle's
own axis. The rail the comb stands on stays at background weight, because a lit rail
buries the quiet needles and, worse, makes every stretch of the ring look live: the
only thing this field's colour has to say is which arc catches.

The ends were wrong twice before they were right, and both faults are worth keeping.
A 7 degree fade was meant to avoid a chopped look, but the tail's small alphas step
through only a few RGB565 levels, so the dim rings under it looked chewed: the cut is
hard on purpose. And the wedge's bounding box was sampled on the outer edge only,
which is not a bounding box at all near the ends: the inner half of the stroke sat
outside it and was clipped along a horizontal line, ragged for about eight degrees at
each end of the arc and smooth beyond. Sampling both edges fixed it; measured on the
device, the rail's radius over 122-140 degrees now varies by 0.043 px (0.049 at the
far side of the ring, i.e. raster phase only).

The arc is also the one place where drawing cost was measurable. It scans per row
over the annulus's two x intervals, folds the halo into the same pass, and cuts the
ends with a cross product instead of an angle: the first version walked the wedge's
bounding box with an `atan2` per pixel and cost 12 ms a frame for the angles alone,
taking the field from 42 fps to 25. The current pass fits in the frame budget (41.2
to 42.2 fps measured).

An earlier version built the rim from 47 capsules spanning the fan only and connected
the needle *tips* with a polyline, which turned the arc into a moving zigzag; the ring
never depends on the band values now.

## Player page

The second page (reached by a horizontal swipe) keeps the outer progress ring and
places the cover disc in the centre. Around the cover it draws three neon polar
strings instead of a bar ring. Each string is a closed curve

`r(theta) = 116 + amplitude * (0.62*sin(n1*theta + p1) + 0.38*sin(n2*theta + p2))`

with coprime harmonics so it closes on itself: the main string uses (3, 5) in
cyan with a white core, the companion (4, 7) in violet, and the treble string
(6, 9) in pink. The amplitude follows the energy of one third of the
spectrum — low (bands 0..10), mid (11..27), high (28..47) — computed as a blend
of the group average and its loudest band (45% peak) raised to a 1.35 contrast
curve, through a fast-attack (15 ms) / short-release (160 ms) envelope that
returns to zero when the producer has no audio, while an amplitude floor of
0.035 keeps the ring breathing at rest. Phases advance on the tick clock and
speed up by up to 75% with energy.
The glow is a 9-tap radial profile added over the backdrop; a precomputed 280x280
polar lookup (radius in 1/16 px, angle at 16 steps per degree) keeps the per-frame
pass free of `sqrt` and `atan2`. Each tick freezes the curve at 4 samples per
degree with the glow span baked in, packs each string's weighted channel
contribution into one 10-bit-per-channel word, and rebuilds the scan runs
analytically for the radial
span the live amplitudes occupy, so quiet frames only visit a thin band and a hit
costs a single table lookup and add.

The player backdrop (gradient field, track wash, dim base circle at 116 px and the
dim track of the progress rim) is prerendered once per track into a 480x480 PSRAM
cache; the draw callback starts each clip with a row copy from that cache instead
of recomputing the gradient and wash per pixel. Each tick submits a single
dirty rectangle covering the active string band: the rows the live radial span
`[span_rlo, span_rhi]` occupies, as wide as the outer radius that tick. One
rectangle keeps the GRAM transfer a contiguous top-to-bottom pass; splitting
the band into cap and side rectangles saved area but the panel has no TE sync,
so the pieces reached GRAM out of order and showed a horizontal seam across the
cover disc and upper strings.

A pull from the top edge opens the volume card on the player page. Any pointer
sample on the slider restarts its idle timer; a touch outside the slider or
three seconds without a touch closes the card again.

## Model notes

The spectrum already maps -50..-6 dB to 0..1 in `app_audio_fft`, so the model only
applies gamma (`powf(1.5)`) and smoothing: attack 0.55, release 0.18 and a 0.12
slope limit per frame. Two normalizers were tried and removed: a global gain
amplified every band to its maximum, and a per-band auto-range collapsed to zero on
a steady loop.

The ball rolls on the rail and on the 48 needle capsules. Each capsule is the wall
the renderer draws: tail on the rail, rounded cap on the tip, half width
`APP_RHYTHM_NEEDLE_HALF_W`. The same `radius[]` array feeds the drawing and the
collision, and both compute the endpoints with the same `cosf`/`sinf`, so what you
see is literally what the ball hits. Four details make the contact behave:

- the wall is **each needle's own capsule**, not the polyline between neighbouring
  tips. The polyline is a chord that spans the gap between two needles, so where
  neighbours differ in amplitude the ball was pushed by a surface carrying no ink:
  it bounced in mid air over the quiet blue needles next to a loud orange one,
  which is the single most reported symptom of this field;
- the normal runs from the contact point to the ball, so a landing on a rounded
  cap still tilts and the waveform steers the bounce;
- a segment is 4.6 px and the ball is 16 px, so it covers several needles and only
  the nearest may supply the normal, or it reflects off a neighbour's cap and
  appears to pass through;
- the contact distance is `APP_RHYTHM_BALL_R + APP_RHYTHM_NEEDLE_HALF_W`, not the
  bare ball radius, so the ball rests on the drawn end of the needle instead of
  1.6 px inside the capsule, which read as bouncing before touching.

The needle layer floats above the rim on a second ring: a rail at
`APP_RHYTHM_NEEDLE_BASE_R` (`BOWL_R - NEEDLE_GAP`, 7 px inside the rim) drawn all
the way round, with every needle keeping `NEEDLE_REST_LEN` (5 px) of stroke above
it. The ball rides the **rail**, not the rim, so the band between the two rings is
continuous across the whole circle and the comb plus the ball it carries read as one
layer resting on the arc.

A band travels 30 px between rest (`NEEDLE_REST_R`, 216) and full (`NEEDLE_PEAK_R`,
186), so a beat moves the tips most of the way from the rail to the ball's own orbit
and the comb is the loudest moving thing in the field after the arc. That travel is
also what the dirty rectangle costs, and the cost arrives as a step rather than a
slope: 24 px of travel renders 43 fps, 30 px still holds 39.5, but 36 px and 48 px
both fall to 33 (30 ms a frame), so the budget loses a whole slot between 30 and
36 px. 30 px is therefore the longest stroke that stays off that ledge; shortening it
further, or narrowing the fan's 60 degree span, is the lever back.

The rail is not decoration, it is what keeps the fan enterable. If the ball rode
the rim instead while the layer stayed inside it, the layer's two end needles would
be radial walls: the ball's centre at the rim limit is 5.6 px radially inside a
resting tip 216 px out, so from 4.5 degrees away the two are already closer than
`BALL_R + NEEDLE_HALF_W`. The ball could never roll into the fan, and a taper that
blended the ends back into the arc (the earlier attempt) closed the band into a
pocket, which is exactly what it looked like on the device. Riding the rail puts the
ball's centre 17.6 px inside the needle bases, far enough that the ends need no
throat at all.

The ball's limit is `NEEDLE_BASE_R - BALL_R - NEEDLE_HALF_W` = 203.4. Taking the
rail's own stroke out of the ball's radius makes the ball's surface exactly tangent
to the circle the needle bases sit on, so the fan's two ends behave like every other
tooth instead of like a boundary, and the band between rail and rim stays open.
In front of a resting needle the tip's cap is the nearest ink, so the capsule's own
contact distance (`BALL_R + NEEDLE_HALF_W`) stops the ball at 200.4 with its surface
on the needle's drawn end; away from the needles the rail's limit does the same at
203.4 on the bases' ink. Either way the drawn ball meets drawn ink, with no gap to
read.

The ball is pushed back out unconditionally, because the surface also moves by
itself and can swallow the ball between two frames. The rim is a mirror backstop as
well, so a collapsing valley cannot leak the ball out.

There is no gravity. The ball flies in straight lines at
`APP_RHYTHM_BALL_START_SPEED` (170 px/s), and a contact is a mirror and nothing else:
the tangential velocity is untouched and the normal component flips, so the ball
leaves with the speed it arrived with and the needle's own slope is the only thing
that decides where it goes. Speed is still capped at 280 px/s as a guard, and physics
sub-steps are capped at 4 px of travel so a 170 px/s ball cannot skip a whole needle
between two steps.

Two earlier versions put energy into the contact and both read wrong. A constant
per-contact impulse accumulated over the several contacts a second the bowl sees and
left the ball orbiting the rim, which looked like twitching. A kick scaled by the
band under the contact point, plus the wall's own inward speed, made the direction
depend on the music rather than on the surface the ball hit. Mirror-only also means
the field has no rest state: the ball never settles, because nothing is taking energy
out.

The needles only exist inside the fan, so every needle contact is a catch: the model
sets `flash` to 1 and `app_rhythm_model_step()` fades it to 0 over
`APP_RHYTHM_FLASH_S` (0.22 s). The renderer turns the live stretch toward white and
strengthens its glow by `flash`, and nothing else changes — the stroke is not widened,
because ink past the fan's rectangle is exactly the clipping problem the halo's
outward reach is bounded to avoid. `bounces` counts a catch and the rim's own reply
alike, so it is a contact count, not a score.

A contact has to be answered on the ink the player can see, and until recently it was
not. The model carries angles in degrees, but the collision multiplied the needle's
degree angle by `DEG_PER_RAD` (57.3) — the opposite conversion — so every needle's
direction wrapped to another angle and the ball was pushed by a needle somewhere else
on the ring: it bounced in mid air outside the arc, before touching anything, and the
normal changed from contact to contact, which is what made the rule feel arbitrary.
Both this file and `app_rhythm.c` carried a macro of that name holding opposite values,
and the collision happened to use the model's. The conversion is now `DEG_TO_RAD` on
both sides; a contact's angular offset from the fan's centre stays inside the fan's own
60 degrees, i.e. ±30, which is the check that the surface and the drawing agree.

