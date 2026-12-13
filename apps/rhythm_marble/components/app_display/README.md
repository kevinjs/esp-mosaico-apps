# app_display

Adapts the BSP panel and optional touch to GSP's display configuration. It owns
application display policy (RGB565, byte order, rotation, TE and render alignment),
not UI behavior.
The public dependency is ESP-GSP; BSP, display-present, LCD and logging are private
implementation dependencies. There is no dependency on `app_rhythm`, `app_audio` or
`main`.

```c
esp_gsp_esp_lcd_config_t display;
esp_err_t err = app_display_init(&display);
/* On ESP_OK, pass &display to esp_gsp_esp_lcd_start with the bundle config. */
```

The CO5300 QSPI panel requires both the refresh window's X origin and width to
be multiples of 4 pixels. `app_display_init()` explicitly sets GSP's
`render_alignment.x_pixels = 4` and `render_alignment.width_pixels = 4` on the
device. Keep both values: GSP defaults to no expansion, and the BSP's area rounder
only handles LVGL. Existing generated applications must apply the same change
to their device display configuration; updating the template does not patch them.

The presenter runs with the TE wait **off** on this panel, and the Kconfig option
still enables the panel's TE output (nothing consumes it). That is deliberate:
`esp_display_present` only supports `MODE_NONE` and `MODE_TE_SYNC` for GRAM
panels, and `MODE_TE_SYNC` composes the whole 480x480 frame and pushes it on a TE
edge. Measured here, that push takes `Ttx=24562 us` against `Tf=16764 us` (147% of
a panel period), so the presenter itself logs "no safe full-frame window" and a
field that dirties a 216x57 crown drops to 20 fps. With the wait off the same
field writes its two dirty tiles as partial transfers and renders 41 fps. Also set
`drawbuf.buffers = 2` so a tile transfer overlaps the next render.

After changing display initialization, verify partial refresh on the physical
panel: repeated counter updates, the celebration animation, and scrolling in
applications that provide it. Check for shifted pixels, corruption and stale
regions. Host simulation and Iris screenshots cannot establish panel alignment;
Iris captures the pixel buffer before the panel transfer.

Call once from boot, before GSP starts; do not call from ISR or concurrently.
Configuration is copied to caller storage only on success. Hardware handles are
borrowed from the singleton BSP and remain alive until reboot. Optional touch
failure yields `ESP_OK` with `display.touch == NULL`; display failure propagates.
The caller owns configuration storage, not hardware handles; do not free those
handles or reinitialize the BSP while GSP uses them. Resolution, pixel clock (Hz),
rotation and TE wiring come from BSP settings. NULL output returns
`ESP_ERR_INVALID_ARG`; missing panel/io returns `ESP_ERR_INVALID_STATE`; other
display initialization errors propagate from the BSP.
Hardware initialization may block using driver timeouts; there is no additional
application deadline. Partial hardware initialization is not rolled back. Keep
Recovery running if UI startup cannot proceed.

Private helpers remain static in the source file. If private headers become
necessary, put them under `private/` and declare only `PRIV_INCLUDE_DIRS`.
