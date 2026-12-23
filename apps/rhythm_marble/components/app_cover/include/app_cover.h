// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Called from the cover task once a square RGB565 cover is ready. The pixels
 * are valid only for the duration of the callback; return quickly and copy
 * them if they are kept. */
typedef void (*app_cover_ready_cb_t)(uint32_t track_id, const uint16_t *rgb565, int size,
                                     void *ctx);

/** Starts the low-priority cover lookup task. Safe to call once; failure only
 * disables album art, never the rest of the application. */
esp_err_t app_cover_start(app_cover_ready_cb_t ready_cb, void *ctx);

/** Tells the cover task which track is on screen. Cheap and non-blocking, safe
 * to call from the render task. Duplicate track ids are ignored. */
void app_cover_notify(uint32_t track_id, const char *title, const char *artist);

/** True while the cover task's Wi-Fi station is associated and has an IP.
 * Cheap and non-blocking, safe from any task. */
bool app_cover_wifi_connected(void);

#ifdef __cplusplus
}
#endif
