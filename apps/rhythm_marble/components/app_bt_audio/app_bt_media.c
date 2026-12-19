// SPDX-License-Identifier: Apache-2.0

#include "app_bt_media.h"

#include <string.h>

#include "app_audio.h"
#include "esp_avrc_api.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "app.media";

/* The bar wants position updates far more often than a phone sends them, and
 * iOS sends none at all, so this poll is the position source of record. */
#define MEDIA_POLL_MS 250
#define MEDIA_STATUS_EVERY 4 /* one GetPlayStatus per second */
#define MEDIA_TASK_STACK 4096
#define MEDIA_TASK_PRIO 4
#define MEDIA_TL_COUNT 16

/* Work the BTC task must not do itself: every esp_avrc_ct_send_* posts to the
 * same controller queue the callback is running on, so the callback only raises
 * flags and the media task does the talking. */
#define MEDIA_EVT_SUBSCRIBE (1u << 0)
#define MEDIA_EVT_META (1u << 1)
#define MEDIA_EVT_NOTIFY (1u << 2)

static app_bt_media_t s_media;
static SemaphoreHandle_t s_lock;
static uint8_t s_tl;
static volatile uint32_t s_events;
/* The phone asked to be told when the device changes the level, and it
 * registers again after every report. */
static bool s_volume_watched;

static void media_lock(void)
{
    if (s_lock) {
        (void)xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void media_unlock(void)
{
    if (s_lock) {
        (void)xSemaphoreGive(s_lock);
    }
}

static uint8_t next_tl(void)
{
    s_tl = (uint8_t)((s_tl + 1) % MEDIA_TL_COUNT);
    return s_tl;
}

static uint8_t volume_to_avrc(uint8_t percent)
{
    return (uint8_t)((uint32_t)percent * 127u / 100u);
}

static uint8_t volume_from_avrc(uint8_t volume)
{
    return (uint8_t)((uint32_t)volume * 100u / 127u);
}

/* Element attributes arrive one per response and are not NUL terminated. */
static void text_copy(char *dst, const uint8_t *src, int length)
{
    if (!src || length <= 0) {
        dst[0] = 0;
        return;
    }
    if (length > APP_BT_MEDIA_TEXT_BYTES - 1) {
        length = APP_BT_MEDIA_TEXT_BYTES - 1;
    }
    memcpy(dst, src, (size_t)length);
    dst[length] = 0;
}

static void media_status(void)
{
    (void)esp_avrc_ct_send_get_play_status_cmd(next_tl());
}

static void media_metadata(void)
{
    (void)esp_avrc_ct_send_metadata_cmd(next_tl(), ESP_AVRC_MD_ATTR_TITLE |
                                        ESP_AVRC_MD_ATTR_ARTIST | ESP_AVRC_MD_ATTR_ALBUM);
}

static void media_notify_all(void)
{
    (void)esp_avrc_ct_send_register_notification_cmd(next_tl(), ESP_AVRC_RN_PLAY_STATUS_CHANGE,
                                                     0);
    (void)esp_avrc_ct_send_register_notification_cmd(next_tl(), ESP_AVRC_RN_TRACK_CHANGE, 0);
    (void)esp_avrc_ct_send_register_notification_cmd(next_tl(), ESP_AVRC_RN_PLAY_POS_CHANGED,
                                                     1000);
}

static void ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT: {
        const bool up = param->conn_stat.connected;
        media_lock();
        s_media.connected = up;
        if (!up) {
            /* Nothing on the phone applies to the next one. */
            s_media.playing = false;
            s_media.duration_ms = 0;
            s_media.position_ms = 0;
            s_media.title[0] = 0;
            s_media.artist[0] = 0;
            s_media.album[0] = 0;
        }
        media_unlock();
        s_volume_watched = false;
        ESP_LOGI(TAG, "avrcp %s", up ? "connected" : "closed");
        if (up) {
            s_events |= MEDIA_EVT_SUBSCRIBE;
        }
        break;
    }
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT: {
        const uint8_t id = param->change_ntf.event_id;
        if (id == ESP_AVRC_RN_PLAY_STATUS_CHANGE) {
            media_lock();
            s_media.playing =
                param->change_ntf.event_parameter.playback == ESP_AVRC_PLAYBACK_PLAYING;
            media_unlock();
        } else if (id == ESP_AVRC_RN_TRACK_CHANGE) {
            /* A new track needs new text and a fresh duration. */
            s_events |= MEDIA_EVT_META;
        } else if (id == ESP_AVRC_RN_PLAY_POS_CHANGED) {
            media_lock();
            s_media.position_ms = param->change_ntf.event_parameter.play_pos;
            s_media.position_us = esp_timer_get_time();
            media_unlock();
        }
        /* Every notification is one-shot: the phone sends it once and waits for
         * the controller to register again. */
        s_events |= MEDIA_EVT_NOTIFY;
        break;
    }
    case ESP_AVRC_CT_METADATA_RSP_EVT: {
        char *dst = NULL;
        switch (param->meta_rsp.attr_id) {
        case ESP_AVRC_MD_ATTR_TITLE:
            dst = s_media.title;
            break;
        case ESP_AVRC_MD_ATTR_ARTIST:
            dst = s_media.artist;
            break;
        case ESP_AVRC_MD_ATTR_ALBUM:
            dst = s_media.album;
            break;
        default:
            break;
        }
        if (dst) {
            media_lock();
            text_copy(dst, param->meta_rsp.attr_text, param->meta_rsp.attr_length);
            media_unlock();
            ESP_LOGI(TAG, "metadata %u: \"%s\"", (unsigned)param->meta_rsp.attr_id, dst);
        }
        break;
    }
    case ESP_AVRC_CT_PLAY_STATUS_RSP_EVT:
        media_lock();
        s_media.duration_ms = param->play_status_rsp.song_length;
        s_media.position_ms = param->play_status_rsp.song_position;
        s_media.position_us = esp_timer_get_time();
        s_media.playing = param->play_status_rsp.play_status == ESP_AVRC_PLAYBACK_PLAYING;
        media_unlock();
        break;
    default:
        break;
    }
}

static void tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT: {
        const uint8_t percent = volume_from_avrc(param->set_abs_vol.volume);
        media_lock();
        s_media.volume = percent;
        media_unlock();
        app_audio_bt_volume(percent);
        ESP_LOGI(TAG, "phone set volume %u%%", (unsigned)percent);
        break;
    }
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
        if (param->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            s_volume_watched = true;
            media_lock();
            const uint8_t volume = volume_to_avrc(s_media.volume);
            media_unlock();
            esp_avrc_rn_param_t rsp = {.volume = volume};
            (void)esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM,
                                          &rsp);
        }
        break;
    default:
        break;
    }
}

static void media_task(void *arg)
{
    (void)arg;
    uint32_t tick = 0;
    for (;;) {
        const uint32_t events = s_events;
        s_events = 0;
        if (events & MEDIA_EVT_SUBSCRIBE) {
            media_notify_all();
            media_metadata();
            media_status();
        } else {
            if (events & MEDIA_EVT_META) {
                media_metadata();
            }
            if (events & MEDIA_EVT_NOTIFY) {
                media_notify_all();
            }
        }
        if (s_media.connected && (++tick % MEDIA_STATUS_EVERY) == 0) {
            media_status();
        }
        vTaskDelay(pdMS_TO_TICKS(MEDIA_POLL_MS));
    }
}

esp_err_t app_bt_media_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return ESP_ERR_NO_MEM;
        }
    }
    s_media.volume = app_audio_output_volume();

    esp_err_t err = esp_avrc_tg_register_callback(tg_cb);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_avrc_tg_init();
    if (err != ESP_OK) {
        return err;
    }
    esp_avrc_rn_evt_cap_mask_t caps = {0};
    esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &caps,
                                       ESP_AVRC_RN_VOLUME_CHANGE);
    (void)esp_avrc_tg_set_rn_evt_cap(&caps);

    err = esp_avrc_ct_register_callback(ct_cb);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_avrc_ct_init();
    if (err != ESP_OK) {
        return err;
    }
    if (xTaskCreatePinnedToCore(media_task, "bt.media", MEDIA_TASK_STACK, NULL, MEDIA_TASK_PRIO,
                                NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "avrcp ready, volume %u%%", (unsigned)s_media.volume);
    return ESP_OK;
}

esp_err_t app_bt_media_read(app_bt_media_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    media_lock();
    *out = s_media;
    media_unlock();
    return ESP_OK;
}

static void send_key(uint8_t key)
{
    (void)esp_avrc_ct_send_passthrough_cmd(next_tl(), key, ESP_AVRC_PT_CMD_STATE_PRESSED);
    (void)esp_avrc_ct_send_passthrough_cmd(next_tl(), key, ESP_AVRC_PT_CMD_STATE_RELEASED);
}

void app_bt_media_toggle(void)
{
    /* The phone owns the transport state; the toggle follows what it last told
     * us, and the next status poll corrects it either way. */
    send_key(s_media.playing ? ESP_AVRC_PT_CMD_PAUSE : ESP_AVRC_PT_CMD_PLAY);
}

void app_bt_media_next(void)
{
    send_key(ESP_AVRC_PT_CMD_FORWARD);
}

void app_bt_media_prev(void)
{
    send_key(ESP_AVRC_PT_CMD_BACKWARD);
}

void app_bt_media_set_volume(int percent)
{
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    media_lock();
    s_media.volume = (uint8_t)percent;
    const bool watched = s_volume_watched;
    media_unlock();
    app_audio_set_output_volume((uint8_t)percent);
    if (watched) {
        esp_avrc_rn_param_t rsp = {.volume = volume_to_avrc((uint8_t)percent)};
        if (esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED, &rsp) ==
            ESP_OK) {
            s_volume_watched = false;
        }
    }
}
