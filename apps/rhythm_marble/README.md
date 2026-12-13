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

A circle of 48 needles on the bowl's lower arc follows the music; the ball
bounces inside the circle and rides the deformed floor. `HITS` counts bounces.
Audio comes from a built-in 120 BPM synth, so the app makes sound with no assets
and no network; an A2DP sink producer can be added behind `app_audio_spectrum()`.

| Component | Responsibility |
| --- | --- |
| `app_rhythm` | Portable ball/wave model plus the Canvas draw callback and the 20 ms tick |
| `app_audio` | I2S/codec output, the PCM ring, the synth producer and the 512-point FFT |
| `app_display` | BSP panel, touch and the GSP present target |
| `app_config` | Device-side shared configuration reads |
| `main` | Device startup and composition only |

## Design notes: the two traps this app is built around

1. **Refresh stays at one dirty band per frame.** Per-needle invalidation
   (the ESP32-S3 version's 48 bands) overflows LVGL's `LV_INV_BUF_SIZE` (32) and
   every frame degrades to a full 480x480 repaint; with exactly 32 bands nothing
   merges and the fragmented flushes ghost the needle ring. Here the field is a
   Canvas with a direct draw callback, and one full-width band carries the union
   of the previous and current needle extents plus both ball positions. Do not
   switch to per-needle rectangles, and do not add a second band for the ball:
   measured on device, one band renders 21-22 fps against 19 fps for two.
   The presenter advances 34 rows per commit (`drawbuf=34x1`,
   `region_capacity=32640`), so a 160-row fan costs five commits of roughly
   9-10 ms each; the cap is commit granularity, not pixel bandwidth.
2. **Spectrum sampling sits immediately before the DMA write.** Sampling at the
   decoder/synth exit looks ahead by however much the ring holds (here up to
   ~2 s). `app_audio.c` pushes the block to the FFT queue in `feed_task`, right
   before `esp_codec_dev_write()`.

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
the scene: layout, fonts, colours and the label bar, no needles and no ball,
because the field draws through `esp_gsp_canvas_set_draw_cb()`:

```sh
python mosaico.py project sim --project projects/esp_mosaico_apps/apps/rhythm_marble
```

Adding `components/app_rhythm/host/CMakeLists.txt` re-enables the native preview,
because the GSP simulator honours Canvas draw callbacks for hosts advertising
`bridge_media_version: 1`. Such a host adapter must feed a synthetic spectrum
instead of `app_audio`, which depends on the codec, the BSP and FreeRTOS.

Dependency direction is `main -> app_rhythm -> ESP-GSP`,
`main -> app_audio -> BSP codec`, `main -> app_display -> BSP/ESP-GSP`, and
`main -> app_config -> esp_mosaico_app_recovery`. No application component depends on
`main` or on its sibling. `app_rhythm` never links `app_audio`: the spectrum arrives
as an `app_rhythm_spectrum_fn` callback. Public headers live in `include/`; private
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
