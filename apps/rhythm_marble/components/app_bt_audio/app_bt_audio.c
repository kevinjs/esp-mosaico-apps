// SPDX-License-Identifier: Apache-2.0

#include "app_bt_audio.h"

#include "app_audio.h"
#include "app_bt_media.h"
#include "esp_a2dp_api.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "app.bt";

/* Shown in the phone's Bluetooth list; keep it recognisable next to the other
 * devices in a room. */
#define APP_BT_NAME "Mosaico Rhythm"

/* Advertised by the phone in ESP_A2D_AUDIO_CFG_EVT, before any PCM arrives.
 * A phone that never configures the stream leaves it at the common default. */
static uint32_t s_codec_rate;

static uint32_t sbc_rate(const esp_a2d_mcc_t *mcc)
{
    if (!mcc || mcc->type != ESP_A2D_MCT_SBC) {
        return 44100;
    }
    const uint8_t freq = mcc->cie.sbc_info.samp_freq;
    if (freq & ESP_A2D_SBC_CIE_SF_48K) {
        return 48000;
    }
    if (freq & ESP_A2D_SBC_CIE_SF_44K) {
        return 44100;
    }
    if (freq & ESP_A2D_SBC_CIE_SF_32K) {
        return 32000;
    }
    if (freq & ESP_A2D_SBC_CIE_SF_16K) {
        return 16000;
    }
    return 44100;
}

/* Runs on the BTC task: log and forward, never block and never allocate. */
static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
    case ESP_A2D_PROF_STATE_EVT:
        ESP_LOGI(TAG, "profile %s",
                 param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS ? "ready" : "stopped");
        break;
    case ESP_A2D_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "connection state %d", param->conn_stat.state);
        if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            /* The ring stops being refilled here; app_audio mutes the output
             * so the device goes silent after the phone leaves. */
            app_audio_bt_stop();
        }
        break;
    case ESP_A2D_AUDIO_CFG_EVT: {
        const esp_a2d_cie_sbc_t *sbc = &param->audio_cfg.mcc.cie.sbc_info;
        s_codec_rate = sbc_rate(&param->audio_cfg.mcc);
        /* The codec type matters as much as the rate: the sink only ships an SBC
         * decoder, so anything else would arrive as noise. The configuration is
         * logged in full because the negotiated bitpool bounds the stream's
         * quality before any of our own processing runs. */
        ESP_LOGI(TAG,
                 "stream configured: type %u, %u Hz, ch_mode 0x%x, blocks 0x%x, "
                 "subbands 0x%x, alloc 0x%x, bitpool %u..%u",
                 (unsigned)param->audio_cfg.mcc.type, (unsigned)s_codec_rate,
                 (unsigned)sbc->ch_mode, (unsigned)sbc->block_len,
                 (unsigned)sbc->num_subbands, (unsigned)sbc->alloc_mthd,
                 (unsigned)sbc->min_bitpool, (unsigned)sbc->max_bitpool);
        /* The phone announces this after the stream starts, and the output may
         * still be at the rate we guessed: correct it now, or the first play of
         * a session runs at the wrong pitch. */
        app_audio_bt_rate(s_codec_rate);
        break;
    }
    case ESP_A2D_AUDIO_STATE_EVT:
        ESP_LOGI(TAG, "audio state %d%s", (int)param->audio_stat.state,
                 param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED ? " (started)"
                                                                       : "");
        if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
            /* A pause is not a disconnect: the stream keeps the output, and a
             * dry ring simply mutes until the phone resumes. */
            if (!s_codec_rate) {
                ESP_LOGW(TAG, "stream started before its configuration; assuming 44100 Hz");
            }
            app_audio_bt_stream(s_codec_rate ? s_codec_rate : 44100);
        }
        break;
    default:
        break;
    }
}

/* Internal codec: Bluedroid decodes SBC and hands over 16-bit stereo PCM. */
static void a2d_data_cb(const uint8_t *data, uint32_t len)
{
    app_audio_bt_push((const int16_t *)data, (int)(len / (2 * sizeof(int16_t))));
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "paired with \"%s\"", (const char *)param->auth_cmpl.device_name);
        } else {
            ESP_LOGW(TAG, "pairing failed: %d", param->auth_cmpl.stat);
        }
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        /* The device has no keypad: confirm the numeric comparison so a phone
         * that chose that flow does not sit waiting for input. */
        (void)esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT:
        ESP_LOGI(TAG, "link up, status 0x%x", param->acl_conn_cmpl_stat.stat);
        break;
    case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT:
        ESP_LOGI(TAG, "link down, reason 0x%x", param->acl_disconn_cmpl_stat.reason);
        app_audio_bt_stop();
        break;
    default:
        break;
    }
}

static esp_err_t stack_init(void)
{
#if CONFIG_BT_BLE_ENABLED
    /* Classic only: hand the BLE half of the controller back to the heap. */
    if (esp_bt_controller_mem_release(ESP_BT_MODE_BLE) != ESP_OK) {
        ESP_LOGW(TAG, "BLE memory release skipped");
    }
#endif

    ESP_LOGI(TAG, "init: controller, %u B internal heap",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "init: bluedroid, %u B internal heap",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    esp_bluedroid_config_t bluedroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    err = esp_bluedroid_init_with_cfg(&bluedroid_cfg);
    ESP_LOGI(TAG, "init: stack init -> %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        return err;
    }
    err = esp_bluedroid_enable();
    ESP_LOGI(TAG, "init: stack enable -> %s", esp_err_to_name(err));
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "init: bluedroid up, %u B internal heap",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    /* Just Works pairing: phones show a single "pair" prompt. */
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    (void)esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap));
    /* Legacy pairing still ends up here on older Android ROMs. */
    esp_bt_pin_code_t pin = {'1', '2', '3', '4'};
    (void)esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, pin);

    err = esp_bt_gap_set_device_name(APP_BT_NAME);
    ESP_LOGI(TAG, "init: name \"%s\" -> %s", APP_BT_NAME, esp_err_to_name(err));
    /* Audio/Video major class, loudspeaker minor: without a class of device a
     * phone lists the board as an unknown device and some do not offer audio
     * routing to it. The service bits (COD bits 18 and 21) advertise rendering
     * and audio, which is what makes iOS show a speaker. */
    esp_bt_cod_t cod = {
        .major = 0x04,
        .minor = 0x04,
        .service = (1u << 5) | (1u << 8),
    };
    (void)esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_ALL);
    (void)esp_bt_gap_register_callback(gap_cb);

    err = esp_a2d_register_callback(a2d_cb);
    if (err != ESP_OK) {
        return err;
    }
    /* AVRCP before A2DP: A2DP only starts cleanly once a target exists, and the
     * media side is what turns the phone's volume keys and the transport
     * buttons into something this device can act on. */
    err = app_bt_media_init();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_a2d_sink_init();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_a2d_sink_register_data_callback(a2d_data_cb);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
    ESP_LOGI(TAG, "init: discoverable -> %s", esp_err_to_name(err));
    return err;
}

static StaticSemaphore_t s_ready_buf;
static SemaphoreHandle_t s_ready_sem;

static void bt_task(void *arg)
{
    (void)arg;
    const esp_err_t err = stack_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "stack unavailable: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "\"%s\" discoverable, %u B internal heap free", APP_BT_NAME,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
    if (s_ready_sem != NULL) {
        xSemaphoreGive(s_ready_sem);
    }
    vTaskDelete(NULL);
}

esp_err_t app_bt_audio_start(void)
{
    static bool started;
    if (started) {
        return ESP_OK;
    }
    s_ready_sem = xSemaphoreCreateBinaryStatic(&s_ready_buf);
    if (s_ready_sem == NULL) {
        return ESP_ERR_NO_MEM;
    }
    /* Off the render core: the stack init parks the caller for ~1 s and then
     * keeps its own tasks running on this core. */
    if (xTaskCreatePinnedToCore(bt_task, "bt.audio", 8192, NULL, 4, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    started = true;
    return ESP_OK;
}

bool app_bt_audio_wait_ready(uint32_t timeout_ms)
{
    if (s_ready_sem == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_ready_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return false;
    }
    /* Leave the token in place so later callers see the same state. */
    xSemaphoreGive(s_ready_sem);
    return true;
}
