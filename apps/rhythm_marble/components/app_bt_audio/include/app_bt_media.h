// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Room for one line of track text, UTF-8 as the phone sent it. */
#define APP_BT_MEDIA_TEXT_BYTES 64

/** What the phone says it is playing, plus the volume this device is at.
 *
 * position_ms is a sample taken at position_us: a player that repaints on its
 * own clock should advance it with the elapsed time instead of waiting for the
 * next poll, otherwise the bar moves in one-second steps. */
typedef struct {
    bool connected;       /*!< AVRCP link is up */
    bool playing;
    uint32_t duration_ms;
    uint32_t position_ms;
    int64_t position_us; /*!< esp_timer time position_ms was sampled */
    uint8_t volume;      /*!< local volume, percent */
    char title[APP_BT_MEDIA_TEXT_BYTES];
    char artist[APP_BT_MEDIA_TEXT_BYTES];
    char album[APP_BT_MEDIA_TEXT_BYTES];
} app_bt_media_t;

/** Registers AVRCP (target and controller) and starts the polling task.
 *
 * The stack owner calls this once Bluedroid is enabled and before A2DP starts,
 * because AVRCP only comes up alongside A2DP. Returns before any phone is
 * connected; the media snapshot stays idle until one is. */
esp_err_t app_bt_media_init(void);

/** Copies the current media snapshot; safe from any task. */
esp_err_t app_bt_media_read(app_bt_media_t *out);

/** Play/pause toggle, next and previous track, sent to the phone. */
void app_bt_media_toggle(void);
void app_bt_media_next(void);
void app_bt_media_prev(void);

/** Sets the output volume in percent and reports it to the phone, so the
 * system volume slider shows the level this device actually runs at. */
void app_bt_media_set_volume(int percent);

#ifdef __cplusplus
}
#endif
