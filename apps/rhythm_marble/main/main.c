// SPDX-License-Identifier: Apache-2.0
#include <math.h>
#include <string.h>

#include "app_audio.h"
#include "app_bt_audio.h"
#include "app_bt_media.h"
#include "app_config.h"
#include "app_cover.h"
#include "app_display.h"
#include "app_rhythm.h"
#include "bsp/esp_mosaico.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ui_bundle.h"

static const char *TAG = "rhythm_marble";

/* The field takes its tilt from the accelerometer: the fan hangs at the world's
 * low side, so turning the device slides it along the ring. Below this much gravity
 * in the panel's plane the direction is noise (the device is face up or face down),
 * and the fan holds its last angle instead of spinning. */
#define APP_TILT_MIN_G 0.45f
/* The IMU is sampled off the render task: one accelerometer burst takes about
 * 1.1 ms on the shared I2C bus, so at 20 ms it costs ~5% of a core and never
 * sits in a frame. The task also runs below the render task's priority, so a
 * sample cannot preempt a frame it would only lengthen. */
#define APP_TILT_PERIOD_MS 20
#define APP_TILT_TASK_PRIO 3

static volatile float s_tilt_deg;
static volatile bool s_tilt_valid;
static volatile app_rhythm_handle_t s_shake_target;

/* Shake-to-next: bsp_imu_get_accel reports g including gravity. Subtracting a
 * slow low-pass copy of the vector leaves linear acceleration, so a shake shows
 * up as |a - gravity| peaks whichever way the device is held. Peaks are found as
 * local maxima of the 50 Hz sample stream instead of by a drop-below-threshold
 * hysteresis: a real shake can cross zero between two 20 ms samples, so requiring
 * the swing to fall back under a fixed release level missed most crossings and a
 * sequence never counted past its first peak. A peak is a sample larger than the
 * two around it, at least 0.35 g and at least 100 ms after the last counted one.
 * A full shake is one back-and-forth (two peaks); skipping needs three full
 * shakes (six peaks) inside 4.2 s, and the cooldown keeps one shake from
 * skipping several. */
#define SHAKE_GRAVITY_ALPHA 0.05f /* ~0.4 s at 50 Hz: follows tilt, not a shake */
#define SHAKE_PEAK_G 0.35f
#define SHAKE_MIN_GAP_US 100000
#define SHAKE_WINDOW_US 4200000
#define SHAKE_SWINGS 6 /* three complete back-and-forth shakes */
#define SHAKE_COOLDOWN_US 2500000

static void tilt_task(void *arg)
{
    (void)arg;
    float gravity_x = 0.0f;
    float gravity_y = 0.0f;
    float gravity_z = 1.0f;
    bool gravity_primed = false;
    int shake_swings = 0;
    int64_t shake_start_us = 0;
    int64_t last_peak_us = 0;
    float shake_prev1 = 0.0f;
    float shake_prev2 = 0.0f;
    bool shake_primed = false;
    int64_t cooldown_until_us = esp_timer_get_time() + 3000000;
    for (;;) {
        float ax = 0.0f;
        float ay = 0.0f;
        float az = 0.0f;
        if (bsp_imu_get_accel(&ax, &ay, &az) == ESP_OK) {
            const float planar = sqrtf(ax * ax + ay * ay);
            /* The accelerometer reports "up": +z points out of the screen and +y up
             * the panel. World-down on the panel - where a marble would roll, and
             * where the fan has to hang - is (-ax, +ay) once screen y is counted
             * downward, so its angle is atan2(ay, -ax). */
            float deg = atan2f(ay, -ax) * (180.0f / 3.14159265f);
            if (deg < 0.0f) {
                deg += 360.0f;
            }
            if (planar >= APP_TILT_MIN_G) {
                s_tilt_deg = deg;
                s_tilt_valid = true;
            } else {
                s_tilt_valid = false;
            }

            if (!gravity_primed) {
                gravity_x = ax;
                gravity_y = ay;
                gravity_z = az;
                gravity_primed = true;
            } else {
                gravity_x += (ax - gravity_x) * SHAKE_GRAVITY_ALPHA;
                gravity_y += (ay - gravity_y) * SHAKE_GRAVITY_ALPHA;
                gravity_z += (az - gravity_z) * SHAKE_GRAVITY_ALPHA;
            }
            const float lx = ax - gravity_x;
            const float ly = ay - gravity_y;
            const float lz = az - gravity_z;
            const float swing = sqrtf(lx * lx + ly * ly + lz * lz);

            const int64_t now = esp_timer_get_time();
            const bool peak = shake_primed && shake_prev1 > shake_prev2 &&
                              shake_prev1 >= swing && shake_prev1 >= SHAKE_PEAK_G;
            if (peak && now >= cooldown_until_us && now - last_peak_us >= SHAKE_MIN_GAP_US) {
                last_peak_us = now;
                if (shake_swings == 0 || now - shake_start_us > SHAKE_WINDOW_US) {
                    shake_swings = 0;
                    shake_start_us = now;
                }
                ++shake_swings;
                if (shake_swings == 1) {
                    ESP_LOGI(TAG, "shake gesture (peak %.2f g)", shake_prev1);
                } else {
                    ESP_LOGI(TAG, "shake swing %d/%d (%.2f g)", shake_swings, SHAKE_SWINGS,
                             shake_prev1);
                }
                if (shake_swings >= SHAKE_SWINGS) {
                    shake_swings = 0;
                    cooldown_until_us = now + SHAKE_COOLDOWN_US;
                    app_rhythm_handle_t rhythm = s_shake_target;
                    if (rhythm != NULL) {
                        app_rhythm_shake(rhythm);
                        ESP_LOGI(TAG, "shake detected (%.2f g)", shake_prev1);
                    }
                }
            }
            shake_prev2 = shake_prev1;
            shake_prev1 = swing;
            shake_primed = true;
        } else {
            s_tilt_valid = false;
        }
        vTaskDelay(pdMS_TO_TICKS(APP_TILT_PERIOD_MS));
    }
}

static bool tilt_angle(float *angle_deg, void *ctx)
{
    (void)ctx;
    if (!s_tilt_valid) {
        return false;
    }
    *angle_deg = s_tilt_deg;
    return true;
}

/* Copy a UTF-8 substring without splitting a multi-byte character. */
static void copy_utf8(char *dst, size_t cap, const char *src, size_t len)
{
    if (cap == 0) {
        return;
    }
    size_t in = 0;
    size_t out = 0;
    while (in < len && src[in] != '\0') {
        const unsigned char c = (unsigned char)src[in];
        size_t step = 1;
        if ((c & 0xE0u) == 0xC0u) {
            step = 2;
        } else if ((c & 0xF0u) == 0xE0u) {
            step = 3;
        } else if ((c & 0xF8u) == 0xF0u) {
            step = 4;
        }
        if (in + step > len || out + step >= cap) {
            break;
        }
        memcpy(dst + out, src + in, step);
        in += step;
        out += step;
    }
    dst[out] = '\0';
}

/* The phone sometimes packs "title — artist" into the artist attribute while the
 * title attribute carries scrolling lyrics. Splitting on the em dash / hyphen
 * gives the page a stable title and artist; without one, the raw fields are used. */
static void media_text(const app_bt_media_t *media, char *title, char *artist)
{
    title[0] = '\0';
    artist[0] = '\0';
    const char *sep = strstr(media->artist, " — ");
    size_t sep_len = 5;
    if (sep == NULL) {
        sep = strstr(media->artist, " - ");
        sep_len = 3;
    }
    if (sep != NULL && sep != media->artist) {
        copy_utf8(title, APP_RHYTHM_TEXT_BYTES, media->artist, (size_t)(sep - media->artist));
        const char *rest = sep + sep_len;
        copy_utf8(artist, APP_RHYTHM_TEXT_BYTES, rest, strlen(rest));
    } else {
        copy_utf8(title, APP_RHYTHM_TEXT_BYTES, media->title, strlen(media->title));
        copy_utf8(artist, APP_RHYTHM_TEXT_BYTES, media->artist, strlen(media->artist));
        /* Some senders pack "Title — Artist" into the title attribute while the
         * artist attribute already holds the artist alone. Strip the suffix so
         * the display and the cover lookup both see the clean title. */
        const char *tsep = strstr(title, " — ");
        if (tsep != NULL && tsep != title) {
            copy_utf8(title, APP_RHYTHM_TEXT_BYTES, title, (size_t)(tsep - title));
            if (artist[0] == '\0') {
                const char *rest = tsep + 5;
                copy_utf8(artist, APP_RHYTHM_TEXT_BYTES, rest, strlen(rest));
            }
        }
    }
}

static uint32_t track_id_of(const char *title, const char *artist)
{
    if (!title[0] && !artist[0]) {
        return 0;
    }
    uint32_t hash = 2166136261u;
    for (const char *p = title; *p; ++p) {
        hash = (hash ^ (uint8_t)*p) * 16777619u;
    }
    for (const char *p = artist; *p; ++p) {
        hash = (hash ^ (uint8_t)*p) * 16777619u;
    }
    return hash ? hash : 1u;
}

static bool player_read(app_rhythm_media_t *out)
{
    app_bt_media_t media;
    if (app_bt_media_read(&media) != ESP_OK) {
        return false;
    }
    char title[APP_RHYTHM_TEXT_BYTES];
    char artist[APP_RHYTHM_TEXT_BYTES];
    media_text(&media, title, artist);
    *out = (app_rhythm_media_t) {
        .connected = media.connected,
        .playing = media.playing,
        .duration_ms = media.duration_ms,
        .position_ms = media.position_ms,
        .position_us = media.position_us,
        .volume = media.volume,
        .track_id = track_id_of(title, artist),
    };
    memcpy(out->title, title, sizeof(out->title));
    memcpy(out->artist, artist, sizeof(out->artist));
    if (media.connected && title[0] != '\0') {
        app_cover_notify(out->track_id, title, artist);
    }
    return true;
}

static const app_rhythm_player_t player = {
    .read = player_read,
    .prev = app_bt_media_prev,
    .toggle = app_bt_media_toggle,
    .next = app_bt_media_next,
    .set_volume = app_bt_media_set_volume,
};

/* The composition root retains owned handles, never controller internals. */
static struct {
    esp_gsp_handle_t ui;
    app_rhythm_handle_t rhythm;
} application;

static void cover_ready(uint32_t track_id, const uint16_t *rgb565, int size, void *ctx)
{
    (void)ctx;
    app_rhythm_handle_t rhythm = application.rhythm;
    if (rhythm != NULL) {
        (void)app_rhythm_set_cover(rhythm, track_id, rgb565, size);
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    ESP_ERROR_CHECK(nvs_flash_init());
    /* Recovery must remain reachable even when the UI bundle cannot be loaded. */
    iris_ota_support_start();

    /* Provision shared credentials in Vibe Mode; consume them through app_config.
     * This application only reports availability; networking owns connection policy. */
    app_config_wifi_t wifi;
    const esp_err_t wifi_err = app_config_load_wifi(&wifi);
    if (wifi_err == ESP_OK) {
        ESP_LOGI(TAG, "Shared Wi-Fi configuration available");
    } else if (wifi_err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "Wi-Fi unconfigured; set it up in Vibe Mode");
    } else {
        ESP_LOGW(TAG, "Shared Wi-Fi configuration unavailable (%s); check Vibe Mode settings",
                 esp_err_to_name(wifi_err));
    }
    mbedtls_platform_zeroize(&wifi, sizeof(wifi));

    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }
    /* Rendered-fps evidence every 5 s; drop this when the field is stable. */
    display.perf_log = true;
    ESP_ERROR_CHECK(iris_screen_mirror_init());
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&config, &display, &application.ui));
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));

    /* Bring the radio stack up first: esp_bt_controller_init runs the PHY init,
     * including a full RF calibration on the first boot after an update when
     * NVS has no usable calibration data. Opening and unmuting the codec
     * before that calibration leaves the ES8311 hissing for the whole session,
     * so the codec waits for the stack; the bound keeps a radio failure from
     * holding the UI silent. Without Bluetooth the device stays silent. */
    if (app_bt_audio_start() != ESP_OK) {
        ESP_LOGW(TAG, "Bluetooth audio unavailable; the device stays silent");
    }
    if (!app_bt_audio_wait_ready(4000)) {
        ESP_LOGW(TAG, "Bluetooth stack not ready; starting audio anyway");
    }
    ESP_LOGI(TAG, "composition: bluetooth task up");

    /* Audio starts once the radio is initialized so the first rendered frames
     * already carry spectrum once a phone streams. */
    const esp_err_t audio_err = app_audio_start();
    if (audio_err != ESP_OK) {
        ESP_LOGE(TAG, "Audio unavailable (0x%x); field runs silent", audio_err);
    }

    /* The field comes before the sensor: everything the screen needs is local,
     * so a sensor transaction that stalls on the shared I2C bus must never keep
     * the panel blank. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(
        app_rhythm_create(application.ui, app_audio_spectrum, NULL, &application.rhythm));
    if (application.rhythm) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(app_rhythm_set_player(application.rhythm, &player));
        s_shake_target = application.rhythm;
        if (app_cover_start(cover_ready, NULL) != ESP_OK) {
            ESP_LOGW(TAG, "album art unavailable; gradient cover stays");
        }
    }
    ESP_LOGI(TAG, "composition: field up");

    /* The IMU is optional: without it the fan simply stays where it started. */
    const bsp_imu_config_t imu_config = BSP_IMU_CONFIG_DEFAULT();
    esp_err_t imu_err = bsp_imu_init();
    ESP_LOGI(TAG, "composition: imu init (%s)", esp_err_to_name(imu_err));
    if (imu_err == ESP_OK) {
        imu_err = bsp_imu_start(&imu_config);
        ESP_LOGI(TAG, "composition: imu start (%s)", esp_err_to_name(imu_err));
    }
    if (imu_err != ESP_OK) {
        ESP_LOGW(TAG, "IMU unavailable (%s); the fan will not follow the device",
                 esp_err_to_name(imu_err));
    } else if (xTaskCreatePinnedToCore(tilt_task, "imu.tilt", 3072, NULL, APP_TILT_TASK_PRIO, NULL,
                                       0) != pdPASS) {
        ESP_LOGW(TAG, "tilt task unavailable; the fan will not follow the device");
        imu_err = ESP_ERR_NO_MEM;
    }
    if (imu_err == ESP_OK && application.rhythm) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(app_rhythm_set_tilt(application.rhythm, tilt_angle, NULL));
    }
    /* GSP retains the callback context. Device UI/controller live until reboot;
     * teardown requires quiescing GSP before app_rhythm_destroy(), then closing UI. */
    ESP_LOGI(TAG, "Rhythm marble ready");
}
