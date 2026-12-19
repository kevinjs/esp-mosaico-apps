// SPDX-License-Identifier: Apache-2.0

#include "app_display.h"

#include "bsp/esp_mosaico.h"
#include "esp_check.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "gsp_board";

static esp_err_t board_display_init(esp_display_present_target_config_t *out_target)
{
    ESP_RETURN_ON_FALSE(out_target != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "present target is null");

    const bsp_display_config_t config = BSP_DISPLAY_DEFAULT_CONFIG();
    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(bsp_display_new(&config, &panel), TAG,
                        "initialize CO5300");
    ESP_RETURN_ON_FALSE(panel != NULL && bsp_display_get_panel_io() != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "panel/io missing");

    *out_target = (esp_display_present_target_config_t) {
        .hw = {
            .panel = panel,
            .io = bsp_display_get_panel_io(),
            .panel_type = ESP_DISPLAY_PRESENT_PANEL_IO,
            .input_pixel_format = ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565,
            .rotation = ESP_DISPLAY_PRESENT_ROTATE_0,
            .swap_bytes = true,
            /* TE stays off on purpose. For a GRAM panel this component only
             * offers MODE_NONE (tiles written straight to GRAM) and MODE_TE_SYNC
             * (compose the whole frame, then push it on a TE edge). The field
             * only ever dirties a ~216x57 crown, and the full-frame push costs
             * 24.5 ms per present against a 16.7 ms panel period, so the engine
             * itself logs "required=147%; no safe full-frame window" and the
             * field drops to 20 fps. Partial writes of the two dirty tiles cost
             * ~1.3 ms of bus time each, so the unsynced window is small enough
             * that no tear was visible in six sampled frames. */
            .te_enabled = false,
        },
        .fb = {
            .mode = ESP_DISPLAY_PRESENT_MODE_AUTO,
        },
        .drawbuf = {
            .lines = 34,
            /* Two tile buffers overlap the transfer with the next render. */
            .buffers = 2,
        },
    };
    const char *te_out =
#if CONFIG_BSP_CO5300_ENABLE_TE
        "enabled, not waited on";
#else
        "disabled";
#endif
    ESP_LOGI(TAG, "GSP present target %dx%d RGB565 TE wait=off, panel TE out %s",
             BSP_LCD_H_RES, BSP_LCD_V_RES, te_out);
    return ESP_OK;
}

static esp_err_t board_touch_init(esp_lcd_touch_handle_t *out_touch)
{
    ESP_RETURN_ON_FALSE(out_touch != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "touch output is null");
    const esp_err_t err = bsp_touch_new(BSP_LCD_ROTATION_DEFAULT, out_touch);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch unavailable (%s); continuing without it",
                 esp_err_to_name(err));
        *out_touch = NULL;
        return ESP_OK;
    }
    return ESP_OK;
}

esp_err_t app_display_init(esp_gsp_esp_lcd_config_t *out_config)
{
    ESP_RETURN_ON_FALSE(out_config != NULL, ESP_ERR_INVALID_ARG, TAG, "output is null");
    esp_gsp_esp_lcd_config_t config = ESP_GSP_ESP_LCD_CONFIG_INIT();
    /* CO5300 QSPI requires both the X origin and width in multiples of 4 pixels.
     * GSP defaults to no expansion; the BSP rounder only covers LVGL. */
    config.render_alignment = (esp_display_present_render_alignment_t) {
        .x_pixels = 4,
        .width_pixels = 4,
    };
    /* FreeType renders song titles from the render tick; the autofitter keeps
     * AF_GlyphHintsRec on the stack, which does not fit the 12 KiB default.
     * The stack lives in PSRAM so the ~24 KiB stays available as internal DMA
     * RAM for the Wi-Fi driver behind the album-art lookup. */
    config.task_stack_size = 24576;
    config.task_stack_size_freetype = 24576;
    config.task_stack_psram = true;
    ESP_RETURN_ON_ERROR(board_display_init(&config.display), TAG, "display initialization");
    ESP_RETURN_ON_ERROR(board_touch_init(&config.touch), TAG, "touch initialization");
    *out_config = config;
    return ESP_OK;
}
