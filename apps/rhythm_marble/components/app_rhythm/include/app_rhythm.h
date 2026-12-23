// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_rhythm_model.h"
#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Fills up to APP_RHYTHM_BANDS normalized band energies.
 * Returns false when the producer has no fresh audio for this frame. */
typedef bool (*app_rhythm_spectrum_fn)(float *out, int count, void *ctx);

/** Writes where the device says "down" is, in screen degrees (y grows downward, so
 * 90 is the bottom of the panel), and returns false when there is no usable reading.
 * The fan eases toward that angle, so the reflection arc follows the device. */
typedef bool (*app_rhythm_tilt_fn)(float *angle_deg, void *ctx);

typedef struct app_rhythm *app_rhythm_handle_t;

/** Room for one display line (UTF-8, as the phone sent it). */
#define APP_RHYTHM_TEXT_BYTES 64

/** Playback state the transport strip draws. The field owns this shape so the
 * renderer never has to know what is playing music. */
typedef struct {
    bool connected;   /*!< A phone is linked; the strip dims its transport row when not */
    bool wifi_connected; /*!< Device Wi-Fi link (album art) is up */
    bool playing;
    uint32_t duration_ms;
    uint32_t position_ms;  /*!< Sample taken at position_us */
    int64_t position_us;   /*!< esp_timer time position_ms was sampled; 0 when unknown */
    uint8_t volume;        /*!< Output volume, percent */
    uint32_t track_id;     /*!< Changes when the track does; the cover palette follows it */
    char title[APP_RHYTHM_TEXT_BYTES];  /*!< Cleaned track title for the player page */
    char artist[APP_RHYTHM_TEXT_BYTES]; /*!< Cleaned artist name for the player page */
} app_rhythm_media_t;

/** What the strip can ask for. Every member may be NULL, which leaves that control
 * inert; the strip still draws. */
typedef struct {
    bool (*read)(app_rhythm_media_t *out);
    void (*prev)(void);
    void (*toggle)(void);
    void (*next)(void);
    void (*set_volume)(int percent);
} app_rhythm_player_t;

/** Observable state for the composition root and diagnostics. */
typedef struct {
    uint32_t bounces;
    float ball_x;
    float ball_y;
    float arc_deg; /*!< Centre of the fan, screen degrees */
    float energy; /*!< Peak band amplitude of the last frame, 0..1 */
    uint32_t bands; /*!< Canvas dirty rects issued, one per tick */
    esp_gsp_err_t last_error;
} app_rhythm_snapshot_t;

/** Draws the bowl on the active scene and starts its 20 ms render tick.
 * The scene must provide a full-size Canvas image bound as "field".
 * spectrum and spectrum_ctx are retained for the lifetime of the handle. */
esp_gsp_err_t app_rhythm_create(esp_gsp_handle_t ui, app_rhythm_spectrum_fn spectrum,
                                void *spectrum_ctx, app_rhythm_handle_t *out_handle);

/** Attaches the tilt source the fan follows. Without one the fan stays where it is,
 * so a device with no IMU still plays. tilt and tilt_ctx are retained. */
esp_gsp_err_t app_rhythm_set_tilt(app_rhythm_handle_t handle, app_rhythm_tilt_fn tilt,
                                  void *tilt_ctx);

/** Attaches the playback source and the commands the strip sends. Retained by
 * reference for the lifetime of the handle, so the struct must stay alive; without
 * one the strip draws an idle transport and does nothing when touched. */
esp_gsp_err_t app_rhythm_set_player(app_rhythm_handle_t handle,
                                   const app_rhythm_player_t *player);

/** Reports a next-track gesture (double tap on the device back) from the
 * accelerometer task. The next tick asks the player for the next track, but
 * only while the player page is up: the game page is controlled by tilting the
 * device, so taps there are ignored. Safe from any task. */
void app_rhythm_gesture_next(app_rhythm_handle_t handle);

/** Reports a previous-track gesture (triple tap on the device back). Same page
 * rule and task safety as app_rhythm_gesture_next(). */
void app_rhythm_gesture_prev(app_rhythm_handle_t handle);

/** Size (width and height) of the square RGB565 cover art the player draws in
 * the centre of the disc. */
#define APP_RHYTHM_COVER_SIZE 154

/** Publishes decoded album art for `track_id`. `rgb565` holds size*size pixels
 * in the same RGB565 layout as the canvas; safe from any task. The renderer
 * copies it into PSRAM and only shows it while that track is current; a later
 * track without art falls back to the generated gradient disc. */
esp_err_t app_rhythm_set_cover(app_rhythm_handle_t handle, uint32_t track_id,
                               const uint16_t *rgb565, int size);

/** Copies the current snapshot; safe from any task. */
esp_gsp_err_t app_rhythm_read(app_rhythm_handle_t handle, app_rhythm_snapshot_t *out);

/** Stops the tick and the Canvas producer, then frees the handle. */
esp_gsp_err_t app_rhythm_destroy(app_rhythm_handle_t *handle);

#ifdef __cplusplus
}
#endif
