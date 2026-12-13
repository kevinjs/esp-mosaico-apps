# ESP-Mosaico rhythm_marble

Scaffolded with `python mosaico.py project init esp_mosaico_apps` and moved into
`apps/rhythm_marble/`. The app targets ESP-Mosaico only; the field draws through a
GSP Canvas callback, so there is no PC backend yet.

This app lives two levels below `projects/`. `CMakeLists.txt` reaches the workspace
with four `../` (`../../../../submodule`); `main/idf_component.yml` resolves
`override_path` relative to `main/`, so it needs five (`../../../../../submodule`).
Copy this directory to start another app in the same repository and adjust those
paths plus the project name, log tag and USB product string.

From the workspace root:

```sh
python mosaico.py recover
python mosaico.py iris system-update --project projects/esp_mosaico_apps/apps/rhythm_marble
```

The PC host backend (`project sim`) has not been ported: the field is a Canvas
producer, so it needs a host drawing target before simulation is meaningful.

## What the field does

A rim arc carries 48 needles that reach inward toward the centre as the music plays,
and the ball bounces on those needles themselves: the wall is the capsule the
renderer draws, so the surface moves and the bounce direction is not predictable
from the song. The needles stand on a rail ring set 7 px inside the arc, and the ball
rides that rail too, so the band between the two rings runs the whole way round and
the comb reads as a layer resting on the rim rather than as teeth cut into it.

The fan follows the device. `main` starts the BMI270 and publishes where world-down
is on the panel from a 20 ms task, and the field eases the fan's centre there with a
0.12 s lag, so turning the device slides the live stretch of the ring around it. A
device held face up or face down reports no direction in the panel's plane and the
fan holds its last angle; the app also runs with no IMU at all, where the fan simply
stays at the bottom. See [`app_rhythm`](components/app_rhythm/README.md) for the
threshold, the filter and why the fan is not repainted for sub-pixel movement.

That arc is the game: the player tilts the device to bring the live stretch into the
ball's path, and the ball leaves on the mirror angle of whatever needle it hit. The
needles exist only inside the fan, so every touch is a catch and lights the whole
stretch for a moment; `bounces` counts those contacts and the rim's own replies alike.
The ball keeps its speed for the life of the field, which is what makes a catch read:
nothing else changes the angle it leaves at.

A catch only counts inside the fan, so the field spends its colour on exactly one
thing: which stretch of the rim is live. The rail is drawn at background weight, the
rim's full circle is a dim track showing the range the arc can travel over, and the
fan's own span is the only bright mark: wider than the track, glowing, and cut off on
a straight radial edge at both ends. The rest is dark on purpose. A lit rail buried the quiet
blue needles, and a uniformly bright rim said every part of the circle was live.

The field fills
the whole 480x480 panel: there is no label strip, no score and no player chrome.
Audio comes from a built-in 120 BPM synth, so the app makes sound with no assets
and no network; an A2DP sink producer can be added behind `app_audio_spectrum()`.

| Component | Responsibility |
| --- | --- |
| `app_rhythm` | Portable ball/wave model plus the Canvas draw callback and the 20 ms tick |
| `app_audio` | I2S/codec output, the PCM ring, the synth producer and the 512-point FFT |
| `app_display` | BSP panel, touch and the GSP present target |
| `app_config` | Device-side shared configuration reads |
| `main` | Device startup, IMU sampling and composition only |

## Design notes: the traps this app is built around

1. **Frame rate is set by the present path, not by the dirty area.** Two tight
   rectangles per frame (the needle fan and the ball) are merged into one present
   whenever the union wastes under 5000 px, because a present costs ~9 ms whatever
   its area and drawing costs ~0.5 us per pixel. Shrinking the crown did nothing
   while TE sync was on: five presents per frame gave 19 fps and two gave 20.
   The reason is in `esp_display_present`: for a GRAM panel the only modes are
   `MODE_NONE` (tiles written straight to GRAM) and `MODE_TE_SYNC` (compose the
   whole frame, then push it on a TE edge near). The full-frame push measures
   `Ttx=24562 us` against `Tf=16764 us`, i.e. 147% of a panel period, so the
   engine logs "no safe full-frame window" and the field runs at 20 fps. With the
   TE wait off, the two dirty tiles go out as partial writes and the same code
   renders 43 fps (23 ms per frame: 5.4 ms drawing, ~18 ms presenting) with a 24 px
   needle stroke; lengthening the stroke first to 30 px and then to 48 px showed the
   step is not gradual: 30 px still holds 39.5 fps, while 36 px and 48 px both settle
   at 33 fps, so the field ships at 30 px. The dirty area is the frame budget's real
   currency, and the fan's shape is part of it: a 60 degree sector's box is 228x42
   with the fan at the bottom of the panel but 198x153 with it diagonal, so the same
   build renders 39.5 fps flat and 33 fps held at 45 degrees. Six
   sampled frames showed no tear, and 24.5 ms of transfer cannot be protected by
   vsync anyway. `components/app_display/app_display.c` carries that decision.
   The tick period is part of that budget: it is serviced once per render-loop
   pass, so a 25 ms tick measured 33.3 fps (exactly 30 ms) where 20 ms renders 43.
2. **Spectrum sampling sits immediately before the DMA write.** Sampling at the
   decoder/synth exit looks ahead by however much the ring holds (here up to
   ~2 s). `app_audio.c` pushes the block to the FFT queue in `feed_task`, right
   before `esp_codec_dev_write()`.
3. **FFT magnitudes are normalised to full scale, not left in sample units.**
   `2/N` alone returns values in int16 units, so 20*log10 lands 40 dB above the
   -6 dB ceiling and every band clamps to 1.0. The needles then all sit at maximum
   and the ring looks frozen. `app_audio_fft.c` scales by `4/(N*32768)` (full
   scale plus the Hann coherent gain); a real spectrum then reads 0.2-0.9 with
   visible motion per beat.
4. **The draw callback must not read live state, and a lost invalidation must not
   be forgotten.** Both produced the same symptom: an orange shard of the ball's
   rim left on the surface until the ball touched that spot again. The tick steps
   the model and only then computes dirty rectangles, but the renderer may run the
   callback after the following tick, so drawing `state->model` painted the ball
   outside the rectangle that had just been registered; the tick now copies the
   model into `state->draw` and the callback reads only that. Separately, a tick
   that lands while a frame is in flight has its dirty request absorbed rather than
   queued and still gets `ESP_GSP_OK` back, so the frame it should have repainted
   was never repainted; each region now carries three frames of damage and
   resubmits all of it, and a request that really errors is kept in
   `state->pending_rect`.

Audio memory follows the same rule set: the PCM ring lives in PSRAM, only the
staging block handed to the codec is internal RAM (I2S DMA cannot read PSRAM),
and the codec opens at volume 0 until the ring holds 48 KB so the first stall is
not an audible pop. If PSRAM is unavailable the ring falls back to 32 KB in
internal RAM and the prefill drops to 16 KB, because a prefill larger than the
ring would keep the output muted forever.

Run `recover` before the first install on a blank or unverified device.
Use `system-update` for new apps or changed resources/layouts. Use `app-update`
only for code changes with an identical full partition table and resources.

To add an Iris UART link, run from the generated project directory with ESP-IDF
activated:

```sh
idf.py -B build-uart -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.application.defaults;sdkconfig.uart.defaults" build
```

For USB Serial/JTAG, replace `uart` with `usj` in the build directory and overlay
filename. These optional overlays retain the default transports. UART uses the
UART0 console pins at 115200 baud. Separate build directories keep each generated
`sdkconfig` independent; changing defaults does not override an existing config.

Application components:

- `components/app_config`: device-side shared configuration reads from Vibe Mode.
- `components/app_rhythm`: portable ball/wave model, Canvas draw callback and the 20 ms tick.
- `components/app_audio`: codec output, the PCM ring, the synth producer and the FFT.
- `components/app_display`: BSP-to-GSP display and optional touch policy.
- `main`: device startup and dependency composition only.
- `components/app_rhythm/ui/main.json`: authored scene; generated bindings and bundles stay in the build.

There is no PC host backend in this app. `project sim` looks for one under
`components/*/host`, so without it the CLI packs `ui/main.json` and only previews
the scene: layout and colours, no needles and no ball,
because the field draws through `esp_gsp_canvas_set_draw_cb()`:

```sh
python mosaico.py project sim --project projects/esp_mosaico_apps/apps/rhythm_marble
```

Adding `components/app_rhythm/host/CMakeLists.txt` re-enables the native preview,
because the GSP simulator honours Canvas draw callbacks for hosts advertising
`bridge_media_version: 1`. Such a host adapter must feed a synthetic spectrum
instead of `app_audio`, which depends on the codec, the BSP and FreeRTOS.

Dependency direction is `main -> app_rhythm -> ESP-GSP`,
`main -> app_audio -> BSP codec`, `main -> app_display -> BSP/ESP-GSP`,
`main -> BSP IMU` for the fan's lean, and
`main -> app_config -> esp_mosaico_app_recovery`. No application component depends on
`main` or on its sibling. `app_rhythm` never links `app_audio` or the BSP: the
spectrum and the lean arrive as callbacks. Public headers live in `include/`; private
state stays in implementation files. Each component README includes its contract and
usage.

Device startup reads the saved `wifi_ssid` and `wifi_password` through
`app_config_load_wifi()` and the public `mosaico_shared_get()` API. Configure Wi-Fi
in Vibe Mode; shared values live in `sysmeta/shared` and remain available when
switching to an application. Startup logs availability only and clears the
temporary credentials. Missing or invalid configuration leaves the UI running.
This app does not start a Wi-Fi connection; use the loaded snapshot when
adding a device networking component. An empty saved password means an open
network; a missing password key means configuration is incomplete.

For API keys, tokens and other shared strings, configure a custom key in
Vibe Mode > Settings > Shared information and follow the example in
[`app_config`](components/app_config/README.md). Default to this public read path
for user-provisioned shared configuration. Keep secrets out of source and logs,
and preserve NVS on errors.
[`AGENTS.md`](../../AGENTS.md) carries these conventions into generated projects.

When adding behavior, keep `main` as a composition root. Add cohesive `app_*`
components only for independent responsibilities, declare public/private CMake
dependencies explicitly, and keep the graph acyclic. Avoid cross-module globals;
pass handles, context and value snapshots. Keep each public API comment within
three lines, describing its purpose and key preconditions/results. Put detailed
ownership, lifecycle, threading and timeout contracts in the component README;
document units and ranges beside fields.
Third-party dependencies retain upstream names. Pins and workspace overrides live
in `main/idf_component.yml` and the root CMake configuration. Apply local patches
in a dedicated dependency checkout and select it with `override_path`; never edit
`managed_components/` in place.

Git, editor and hook entry files stay at the repository root; format rules,
project policy and setup instructions live in the root `tools/quality/`. See its
README to enable hooks. The `tools/quality/policy.json` prefix rule checks local
application component names.
Architecture and API semantics also require code review; formatter/static-analysis
success alone does not establish those contracts.
