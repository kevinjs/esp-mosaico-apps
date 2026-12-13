// SPDX-License-Identifier: Apache-2.0
#include <math.h>

#include "app_audio.h"
#include "app_config.h"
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

static void tilt_task(void *arg)
{
    (void)arg;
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

/* The composition root retains owned handles, never controller internals. */
static struct {
    esp_gsp_handle_t ui;
    app_rhythm_handle_t rhythm;
} application;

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

    /* Audio starts first so the first rendered frames already carry spectrum.
     * A silent device still shows the bowl and the bouncing ball. */
    const esp_err_t audio_err = app_audio_start();
    if (audio_err != ESP_OK) {
        ESP_LOGE(TAG, "Audio unavailable (0x%x); field runs silent", audio_err);
    }
    /* The IMU is optional: without it the fan simply stays where it started. */
    const bsp_imu_config_t imu_config = BSP_IMU_CONFIG_DEFAULT();
    esp_err_t imu_err = bsp_imu_init();
    if (imu_err == ESP_OK) {
        imu_err = bsp_imu_start(&imu_config);
    }
    if (imu_err != ESP_OK) {
        ESP_LOGW(TAG, "IMU unavailable (%s); the fan will not follow the device",
                 esp_err_to_name(imu_err));
    } else if (xTaskCreatePinnedToCore(tilt_task, "imu.tilt", 3072, NULL, APP_TILT_TASK_PRIO, NULL,
                                       0) != pdPASS) {
        ESP_LOGW(TAG, "tilt task unavailable; the fan will not follow the device");
        imu_err = ESP_ERR_NO_MEM;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(
        app_rhythm_create(application.ui, app_audio_spectrum, NULL, &application.rhythm));
    if (imu_err == ESP_OK && application.rhythm) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(app_rhythm_set_tilt(application.rhythm, tilt_angle, NULL));
    }
    /* GSP retains the callback context. Device UI/controller live until reboot;
     * teardown requires quiescing GSP before app_rhythm_destroy(), then closing UI. */
    ESP_LOGI(TAG, "Rhythm marble ready");
}
