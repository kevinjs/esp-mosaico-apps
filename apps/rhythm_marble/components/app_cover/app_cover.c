// SPDX-License-Identifier: Apache-2.0
//
// Album art lookup for Bluetooth AVRCP metadata:
//   Wi-Fi STA -> SNTP -> QQ Music (smartbox search -> song detail -> T002 cover)
//   -> artwork JPEG -> esp_new_jpeg -> RGB565 box-scaled to 154x154.
//
// The task runs below the audio/UI tasks, uses PSRAM for all large buffers and
// treats every failure as "no cover": the caller keeps its gradient disc and
// audio playback is never involved.

#include "app_cover.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_audio.h"
#include "app_config.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"

static const char *TAG = "app.cover";

#define COVER_TASK_STACK 12288
#define COVER_TASK_PRIO 2
#define COVER_TASK_CORE 1
#define COVER_REQUEST_BYTES 64
#define COVER_SIZE 154
#define COVER_SEARCH_MAX 8192
#define COVER_JPEG_MAX (256 * 1024)
#define COVER_DECODE_MAX (1024 * 1024)
#define COVER_HTTP_TIMEOUT_MS 8000
#define COVER_WIFI_TIMEOUT_MS 12000
#define COVER_WIFI_RECONNECT_US (2000LL * 1000)
#define COVER_WIFI_CONNECT_MIN_US (3000LL * 1000)
/* Wi-Fi driver allocations go through MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA even
 * when Wi-Fi/LWIP prefer PSRAM; internal free without DMA is mostly LP RAM
 * that Wi-Fi cannot use. Keep a DMA-capable headroom before starting it. */
#define COVER_DMA_CAPS (MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define COVER_WIFI_MIN_DMA (24 * 1024)
#define COVER_TIME_MIN 1700000000
/* Failed lookups are retried for the same track after this pause; the link
 * and the cover task keep running so the retry usually succeeds. */
#define COVER_RETRY_US (10LL * 1000 * 1000)
/* Bringing Wi-Fi up while A2DP is still filling its first buffers stalls the
 * shared radio and the I2S feed (measured: ~240 ms write stall, ~150 ms late
 * feed right after STREAMING starts), which the speaker plays as a burst of
 * noise. The task brings Wi-Fi up at start-up before the phone streams; this
 * bound only applies if a stream is already active at that moment. */
#define COVER_BT_SETTLE_US (6LL * 1000 * 1000)

#define COVER_BIT_CONNECTED (1u << 0)

static TaskHandle_t s_task;
static app_cover_ready_cb_t s_ready_cb;
static void *s_ready_ctx;
static SemaphoreHandle_t s_req_lock;
static StaticSemaphore_t s_req_lock_buf;

static struct {
    uint32_t track_id;
    char title[COVER_REQUEST_BYTES];
    char artist[COVER_REQUEST_BYTES];
} s_req;
static volatile bool s_req_pending;
static uint32_t s_last_requested_id;
static uint32_t s_retry_track_id;
static int64_t s_retry_at_us;
static EventGroupHandle_t s_wifi_events;
static bool s_wifi_ready;
static bool s_wifi_started_once;
static bool s_wifi_disabled;
static bool s_sntp_started;
static volatile int64_t s_wifi_next_connect_us;
static uint16_t *s_cover_work;

static void cover_lock(void)
{
    if (s_req_lock != NULL) {
        xSemaphoreTake(s_req_lock, portMAX_DELAY);
    }
}

static void cover_unlock(void)
{
    if (s_req_lock != NULL) {
        xSemaphoreGive(s_req_lock);
    }
}

static uint8_t *cover_alloc_psram(size_t bytes)
{
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void cover_log_heap(const char *when)
{
    const uint32_t internal_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG,
             "%s: dma free %u (largest %u), internal free %u (largest %u), psram free %u",
             when, (unsigned)heap_caps_get_free_size(COVER_DMA_CAPS),
             (unsigned)heap_caps_get_largest_free_block(COVER_DMA_CAPS),
             (unsigned)heap_caps_get_free_size(internal_caps),
             (unsigned)heap_caps_get_largest_free_block(internal_caps),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

bool app_cover_wifi_connected(void)
{
    if (s_wifi_events == NULL) {
        return false;
    }
    return (xEventGroupGetBits(s_wifi_events) & COVER_BIT_CONNECTED) != 0;
}

void app_cover_notify(uint32_t track_id, const char *title, const char *artist)
{
    if (s_task == NULL || track_id == 0 || title == NULL || title[0] == '\0') {
        return;
    }
    if (s_req_lock == NULL) {
        return;
    }
    if (!xSemaphoreTake(s_req_lock, 0)) {
        return; /* a notification is already in flight; the next poll catches up */
    }
    if (track_id == s_last_requested_id) {
        xSemaphoreGive(s_req_lock);
        return;
    }
    if (track_id == s_retry_track_id && esp_timer_get_time() < s_retry_at_us) {
        xSemaphoreGive(s_req_lock);
        return;
    }
    s_last_requested_id = track_id;
    s_req.track_id = track_id;
    snprintf(s_req.title, sizeof(s_req.title), "%s", title);
    snprintf(s_req.artist, sizeof(s_req.artist), "%s", artist != NULL ? artist : "");
    s_req_pending = true;
    ESP_LOGI(TAG, "lookup queued: \"%s\" / \"%s\"", title, artist != NULL ? artist : "");
    xSemaphoreGive(s_req_lock);
    xTaskNotifyGive(s_task);
}

/* ------------------------------ Wi-Fi ------------------------------------ */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
        s_wifi_next_connect_us = esp_timer_get_time() + COVER_WIFI_CONNECT_MIN_US;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event =
            (const wifi_event_sta_disconnected_t *)data;
        if (s_wifi_events != NULL) {
            xEventGroupClearBits(s_wifi_events, COVER_BIT_CONNECTED);
        }
        /* The driver does not reconnect on its own after an established link
         * drops. The cover task polls the keepalive and asks again shortly. */
        s_wifi_next_connect_us = esp_timer_get_time() + COVER_WIFI_RECONNECT_US;
        ESP_LOGW(TAG, "wifi disconnected (reason %d); retrying",
                 event != NULL ? (int)event->reason : -1);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "wifi connected " IPSTR, IP2STR(&event->ip_info.ip));
        s_wifi_next_connect_us = 0;
        if (s_wifi_events != NULL) {
            xEventGroupSetBits(s_wifi_events, COVER_BIT_CONNECTED);
        }
    }
}

/* Asks the station to (re)connect, throttled so a missing AP does not spin
 * the radio while A2DP is streaming. */
static void cover_wifi_request_connect(void)
{
    if (!s_wifi_ready || s_wifi_events == NULL) {
        return;
    }
    if ((xEventGroupGetBits(s_wifi_events) & COVER_BIT_CONNECTED) != 0) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now < s_wifi_next_connect_us) {
        return;
    }
    s_wifi_next_connect_us = now + COVER_WIFI_CONNECT_MIN_US;
    const esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "wifi connect request: %s", esp_err_to_name(err));
    }
}

/* Delays the first Wi-Fi bring-up until the phone's stream has been running
 * for a few seconds, so driver init and radio calibration do not collide with
 * the first A2DP blocks. Start-up normally runs before any phone connects,
 * so this returns immediately. */
static void cover_wait_for_bt_settle(void)
{
    if (!app_audio_bt_active()) {
        return;
    }
    const int64_t start = esp_timer_get_time();
    ESP_LOGI(TAG, "bluetooth streaming; Wi-Fi init deferred %u ms",
             (unsigned)(COVER_BT_SETTLE_US / 1000));
    while (app_audio_bt_active() && esp_timer_get_time() - start < COVER_BT_SETTLE_US) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* Brings the Wi-Fi driver up once. Once started it stays up for the life of
 * the app: the keepalive reconnects it after an AP drop, and each lookup waits
 * for the link instead of paying the init cost in the middle of a stream. */
static bool cover_wifi_init(void)
{
    if (s_wifi_ready) {
        return true;
    }
    if (s_wifi_disabled) {
        return false;
    }
    if (!s_wifi_started_once) {
        cover_wait_for_bt_settle();
    }
    if (s_wifi_events == NULL) {
        s_wifi_events = xEventGroupCreate();
        if (s_wifi_events == NULL) {
            return false;
        }
    }

    esp_err_t err;
    bool wifi_inited = false;
    app_config_wifi_t creds;
    err = app_config_load_wifi(&creds);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "wifi not configured (%s); album art disabled", esp_err_to_name(err));
        s_wifi_disabled = true;
        return false;
    }
    const size_t dma_free = heap_caps_get_free_size(COVER_DMA_CAPS);
    cover_log_heap("wifi pre-init");
    if (dma_free < COVER_WIFI_MIN_DMA) {
        ESP_LOGW(TAG, "dma heap %u B too small for Wi-Fi; album art disabled until reboot",
                 (unsigned)dma_free);
        mbedtls_platform_zeroize(&creds, sizeof(creds));
        s_wifi_disabled = true;
        return false;
    }
    s_wifi_started_once = true;

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "netif init failed: %s", esp_err_to_name(err));
        mbedtls_platform_zeroize(&creds, sizeof(creds));
        goto fail;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "event loop failed: %s", esp_err_to_name(err));
        mbedtls_platform_zeroize(&creds, sizeof(creds));
        goto fail;
    }
    if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == NULL) {
        esp_netif_create_default_wifi_sta();
    }
    /* The driver's stock 16/16/32 buffers were sized for throughput and
     * overflow the little DMA-capable RAM left beside A2DP. Album-art
     * lookup only moves a few hundred KB, so trim every queue and turn
     * aggregation off. */
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    init_cfg.static_rx_buf_num = 4;
    init_cfg.dynamic_rx_buf_num = 8;
    init_cfg.static_tx_buf_num = 4;
    init_cfg.dynamic_tx_buf_num = 8;
    init_cfg.cache_tx_buf_num = 4;
    init_cfg.rx_ba_win = 4;
    init_cfg.ampdu_rx_enable = 0;
    init_cfg.ampdu_tx_enable = 0;
    init_cfg.amsdu_tx_enable = 0;
    init_cfg.mgmt_sbuf_num = 6;
    init_cfg.csi_enable = 0;
    init_cfg.sta_disconnected_pm = false;
    cover_log_heap("wifi before init");
    err = esp_wifi_init(&init_cfg);
    if (err == ESP_OK) {
        wifi_inited = true;
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "wifi init failed: %s", esp_err_to_name(err));
        mbedtls_platform_zeroize(&creds, sizeof(creds));
        goto fail;
    }
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              wifi_event_handler, NULL, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                  wifi_event_handler, NULL, NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi handler failed: %s", esp_err_to_name(err));
        mbedtls_platform_zeroize(&creds, sizeof(creds));
        goto fail;
    }
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, creds.ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, creds.password, sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    mbedtls_platform_zeroize(&creds, sizeof(creds));
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    }
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "wifi start failed: %s", esp_err_to_name(err));
        goto fail;
    }
    /* The default station power save is kept: it yields the shared radio to
     * A2DP between beacons. A dropped link is reconnected by the cover task's
     * keepalive loop instead. */
    s_wifi_ready = true;
    cover_log_heap("wifi started");
    ESP_LOGI(TAG, "wifi started");
    return true;

fail:
    /* A half-initialised Wi-Fi deinit disturbs the shared radio next to A2DP;
     * one failed attempt disables album art for this boot instead of retrying
     * on every track. */
    if (wifi_inited) {
        (void)esp_wifi_deinit();
    }
    s_wifi_ready = false;
    s_wifi_started_once = false;
    s_wifi_disabled = true;
    ESP_LOGW(TAG, "album art disabled until reboot");
    cover_log_heap("wifi failed");
    return false;
}

static bool cover_wifi_connect(void)
{
    if (!cover_wifi_init()) {
        return false;
    }
    const int64_t deadline_us =
        esp_timer_get_time() + (int64_t)COVER_WIFI_TIMEOUT_MS * 1000;
    for (;;) {
        if ((xEventGroupGetBits(s_wifi_events) & COVER_BIT_CONNECTED) != 0) {
            return true;
        }
        cover_wifi_request_connect();
        const int64_t left_us = deadline_us - esp_timer_get_time();
        if (left_us <= 0) {
            ESP_LOGW(TAG, "wifi not connected yet; retrying in background");
            return false;
        }
        TickType_t wait = pdMS_TO_TICKS(1000);
        if (left_us < 1000000) {
            wait = pdMS_TO_TICKS((left_us + 999) / 1000);
        }
        if ((xEventGroupWaitBits(s_wifi_events, COVER_BIT_CONNECTED, pdFALSE, pdTRUE,
                                 wait) & COVER_BIT_CONNECTED) != 0) {
            return true;
        }
    }
}

static void cover_wait_clock(void)
{
    if (time(NULL) >= COVER_TIME_MIN) {
        return;
    }
    if (!s_sntp_started) {
        s_sntp_started = true;
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_init();
    }
    for (int i = 0; i < 32; ++i) {
        if (time(NULL) >= COVER_TIME_MIN) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    ESP_LOGW(TAG, "clock not synchronized; https may reject certificates");
}

/* ------------------------------ HTTPS ------------------------------------ */

static esp_err_t cover_http_get(const char *url, uint8_t *buf, size_t cap, size_t *out_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = COVER_HTTP_TIMEOUT_MS,
        .buffer_size = 4096,
        .buffer_size_tx = 512,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "MosaicoRhythm/1.0",
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        return ESP_FAIL;
    }
    esp_err_t err = ESP_FAIL;
    size_t total = 0;
    for (int hop = 0; hop < 4; ++hop) {
        if (esp_http_client_open(cli, 0) != ESP_OK) {
            break;
        }
        const int clen = esp_http_client_fetch_headers(cli);
        const int status = esp_http_client_get_status_code(cli);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            const esp_err_t redir = esp_http_client_set_redirection(cli);
            esp_http_client_close(cli);
            if (redir != ESP_OK) {
                break;
            }
            continue;
        }
        if (status != 200) {
            ESP_LOGW(TAG, "http %d", status);
            esp_http_client_close(cli);
            break;
        }
        total = 0;
        while (total < cap) {
            if (clen > 0 && total >= (size_t)clen) {
                break;
            }
            const int r = esp_http_client_read(cli, (char *)buf + total, (int)(cap - total));
            if (r <= 0) {
                break;
            }
            total += (size_t)r;
        }
        esp_http_client_close(cli);
        if (total > 0) {
            err = ESP_OK;
        }
        break;
    }
    esp_http_client_cleanup(cli);
    if (err == ESP_OK) {
        *out_len = total;
    }
    return err;
}

static size_t cover_url_encode(const char *src, char *dst, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t out = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && out + 4 < cap; ++p) {
        const unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            dst[out++] = (char)c;
        } else if (c == ' ') {
            dst[out++] = '+';
        } else {
            dst[out++] = '%';
            dst[out++] = hex[c >> 4];
            dst[out++] = hex[c & 0x0F];
        }
    }
    dst[out] = '\0';
    return out;
}

/* Copy one string value from a search JSON response for logging the hit. */
static void cover_json_string(const char *json, const char *key, char *out, size_t cap)
{
    out[0] = '\0';
    const char *p = strstr(json, key);
    if (p == NULL) {
        return;
    }
    p += strlen(key);
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1] != '\0') {
            ++p;
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
}

/* QQ Music's smartbox endpoint rejects queries carrying bracketed suffixes
 * such as "听海 (Live)", so strip (...) / （...） / [...] before searching. */
static void cover_qq_clean(const char *src, char *dst, size_t cap)
{
    size_t out = 0;
    int depth = 0;
    const unsigned char *p = (const unsigned char *)src;
    while (*p != '\0' && out + 1 < cap) {
        if (*p == '(' || *p == '[') {
            ++depth;
            ++p;
            continue;
        }
        if (*p == ')' || *p == ']') {
            if (depth > 0) {
                --depth;
            }
            ++p;
            continue;
        }
        if (p[0] == 0xEF && p[1] == 0xBC) {
            if (p[2] == 0x88 || p[2] == 0xBB) { /* （ or ［ */
                ++depth;
                p += 3;
                continue;
            }
            if (p[2] == 0x89 || p[2] == 0xBD) { /* ） or ］ */
                if (depth > 0) {
                    --depth;
                }
                p += 3;
                continue;
            }
        }
        if (depth > 0) {
            ++p;
            continue;
        }
        if (*p == ' ' && (out == 0 || dst[out - 1] == ' ')) {
            ++p;
            continue;
        }
        dst[out++] = (char)*p++;
    }
    while (out > 0 && dst[out - 1] == ' ') {
        --out;
    }
    dst[out] = '\0';
}

/* ------------------------------ Decode ----------------------------------- */

static void cover_box_scale(const uint16_t *src, int sw, int sh, uint16_t *dst, int dw)
{
    const int side = sw < sh ? sw : sh;
    const int sx = (sw - side) / 2;
    const int sy = (sh - side) / 2;
    for (int y = 0; y < dw; ++y) {
        const int y0 = sy + y * side / dw;
        int y1 = sy + (y + 1) * side / dw;
        if (y1 <= y0) {
            y1 = y0 + 1;
        }
        if (y1 > sy + side) {
            y1 = sy + side;
        }
        for (int x = 0; x < dw; ++x) {
            const int x0 = sx + x * side / dw;
            int x1 = sx + (x + 1) * side / dw;
            if (x1 <= x0) {
                x1 = x0 + 1;
            }
            if (x1 > sx + side) {
                x1 = sx + side;
            }
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; ++yy) {
                const uint16_t *row = src + (size_t)yy * sw;
                for (int xx = x0; xx < x1; ++xx) {
                    const uint16_t v = row[xx];
                    r += (v >> 11) & 0x1Fu;
                    g += (v >> 5) & 0x3Fu;
                    b += v & 0x1Fu;
                    ++n;
                }
            }
            dst[(size_t)y * dw + x] =
                (uint16_t)(((r / n) << 11) | ((g / n) << 5) | (b / n));
        }
    }
}

static bool cover_decode(const uint8_t *jpg, size_t len, uint16_t *out, int out_size)
{
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    jpeg_dec_handle_t dec = NULL;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        return false;
    }
    jpeg_dec_io_t io = {0};
    io.inbuf = (uint8_t *)jpg;
    io.inbuf_len = (int)len;
    jpeg_dec_header_info_t info = {0};
    if (jpeg_dec_parse_header(dec, &io, &info) != JPEG_ERR_OK) {
        jpeg_dec_close(dec);
        return false;
    }
    int out_len = 0;
    if (info.width < 32 || info.height < 32 || info.width > 1024 || info.height > 1024 ||
        jpeg_dec_get_outbuf_len(dec, &out_len) != JPEG_ERR_OK || out_len <= 0 ||
        out_len > COVER_DECODE_MAX) {
        jpeg_dec_close(dec);
        return false;
    }
    uint8_t *full = heap_caps_aligned_alloc(16, (size_t)out_len,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (full == NULL) {
        jpeg_dec_close(dec);
        return false;
    }
    io.outbuf = full;
    io.out_size = out_len;
    const jpeg_error_t ret = jpeg_dec_process(dec, &io);
    jpeg_dec_close(dec);
    if (ret != JPEG_ERR_OK) {
        heap_caps_free(full);
        return false;
    }
    cover_box_scale((const uint16_t *)full, info.width, info.height, out, out_size);
    heap_caps_free(full);
    return true;
}

/* ------------------------------ Sources ---------------------------------- */

/* QQ Music, following the public "y.qq.com/music/photo_new/T002R...M000<pmid>"
 * artwork URL scheme: smartbox search -> song mid -> song detail album pmid
 * -> 300x300 cover JPEG. */
static bool cover_qq_lookup(const char *title, const char *artist, char *url, size_t url_cap,
                            uint8_t *json, uint8_t *jpg, size_t jpg_cap, size_t *jpg_len)
{
    char clean_title[COVER_REQUEST_BYTES];
    char clean_artist[COVER_REQUEST_BYTES];
    cover_qq_clean(title, clean_title, sizeof(clean_title));
    cover_qq_clean(artist, clean_artist, sizeof(clean_artist));
    if (clean_title[0] == '\0') {
        return false;
    }
    char encoded_title[192];
    char encoded_artist[192];
    cover_url_encode(clean_title, encoded_title, sizeof(encoded_title));
    cover_url_encode(clean_artist, encoded_artist, sizeof(encoded_artist));
    if (encoded_title[0] == '\0') {
        return false;
    }
    if (encoded_artist[0] != '\0') {
        snprintf(url, url_cap,
                 "https://c.y.qq.com/splcloud/fcgi-bin/smartbox_new.fcg?key=%s+%s&format=json",
                 encoded_title, encoded_artist);
    } else {
        snprintf(url, url_cap,
                 "https://c.y.qq.com/splcloud/fcgi-bin/smartbox_new.fcg?key=%s&format=json",
                 encoded_title);
    }
    size_t json_len = 0;
    bool ok = cover_http_get(url, json, COVER_SEARCH_MAX - 1, &json_len) == ESP_OK;
    if (ok) {
        json[json_len] = '\0';
    }
    const char *song = ok ? strstr((const char *)json, "\"song\":") : NULL;
    const char *mid_key = song != NULL ? strstr(song, "\"mid\":\"") : NULL;
    if (mid_key == NULL) {
        ESP_LOGI(TAG, "qq no match for \"%s\" / \"%s\"", title, artist);
        return false;
    }
    const char *item = strstr(song, "\"itemlist\":[");
    if (item == NULL) {
        item = song;
    }
    char hit_song[96];
    char hit_singer[96];
    cover_json_string(item, "\"name\":\"", hit_song, sizeof(hit_song));
    cover_json_string(item, "\"singer\":\"", hit_singer, sizeof(hit_singer));
    char song_mid[48];
    const char *p = mid_key + strlen("\"mid\":\"");
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < sizeof(song_mid)) {
        song_mid[n++] = *p++;
    }
    song_mid[n] = '\0';
    if (n == 0) {
        return false;
    }
    snprintf(url, url_cap,
             "https://c.y.qq.com/v8/fcg-bin/fcg_play_single_song.fcg?songmid=%s&format=json"
             "&platform=yqq",
             song_mid);
    json_len = 0;
    if (cover_http_get(url, json, COVER_SEARCH_MAX - 1, &json_len) != ESP_OK) {
        ESP_LOGW(TAG, "qq song detail failed for \"%s\"", hit_song);
        return false;
    }
    json[json_len] = '\0';
    const char *album = strstr((const char *)json, "\"album\":");
    const char *pmid_key = album != NULL ? strstr(album, "\"pmid\":\"") : NULL;
    if (pmid_key != NULL) {
        p = pmid_key + strlen("\"pmid\":\"");
    } else {
        pmid_key = album != NULL ? strstr(album, "\"mid\":\"") : NULL;
        p = pmid_key != NULL ? pmid_key + strlen("\"mid\":\"") : NULL;
    }
    if (p == NULL) {
        ESP_LOGW(TAG, "qq album pmid missing for \"%s\"", hit_song);
        return false;
    }
    char album_pmid[64];
    n = 0;
    while (*p && *p != '"' && n + 1 < sizeof(album_pmid)) {
        album_pmid[n++] = *p++;
    }
    album_pmid[n] = '\0';
    if (n == 0) {
        return false;
    }
    char hit_album[128];
    cover_json_string(album, "\"name\":\"", hit_album, sizeof(hit_album));
    snprintf(url, url_cap,
             "https://y.qq.com/music/photo_new/T002R300x300M000%s.jpg?max_age=2592000",
             album_pmid);
    *jpg_len = 0;
    if (cover_http_get(url, jpg, jpg_cap, jpg_len) != ESP_OK) {
        ESP_LOGW(TAG, "qq artwork download failed for \"%s\"", hit_album);
        return false;
    }
    ESP_LOGI(TAG, "qq matched: \"%s\" / \"%s\" / album \"%s\" (pmid %s)",
             hit_song, hit_singer, hit_album, album_pmid);
    return true;
}

/* ------------------------------ Task ------------------------------------- */

static bool cover_fetch(uint32_t track_id, const char *title, const char *artist)
{
    if (!cover_wifi_connect()) {
        return false;
    }
    cover_wait_clock();

    const size_t url_cap = 512 + 192 + 192;
    char *url = (char *)cover_alloc_psram(url_cap);
    uint8_t *json = cover_alloc_psram(COVER_SEARCH_MAX);
    uint8_t *jpg = cover_alloc_psram(COVER_JPEG_MAX);
    bool published = false;
    if (url == NULL || json == NULL || jpg == NULL || s_cover_work == NULL) {
        ESP_LOGW(TAG, "out of PSRAM for cover fetch");
        goto done;
    }
    const int64_t t0 = esp_timer_get_time();
    size_t jpg_len = 0;
    bool got = cover_qq_lookup(title, artist, url, url_cap, json, jpg, COVER_JPEG_MAX, &jpg_len);
    if (!got) {
        goto done;
    }
    if (!cover_decode(jpg, jpg_len, s_cover_work, COVER_SIZE)) {
        ESP_LOGW(TAG, "artwork decode failed");
        goto done;
    }
    if (s_ready_cb != NULL) {
        s_ready_cb(track_id, s_cover_work, COVER_SIZE, s_ready_ctx);
    }
    published = true;
    ESP_LOGI(TAG, "cover ready in %u ms (%u KB jpg)",
             (unsigned)((esp_timer_get_time() - t0) / 1000), (unsigned)(jpg_len / 1024));

done:
    if (url != NULL) {
        heap_caps_free(url);
    }
    if (json != NULL) {
        heap_caps_free(json);
    }
    if (jpg != NULL) {
        heap_caps_free(jpg);
    }
    return published;
}

static void cover_task(void *arg)
{
    (void)arg;
    char title[COVER_REQUEST_BYTES];
    char artist[COVER_REQUEST_BYTES];
    uint32_t track_id = 0;

    /* Join Wi-Fi as soon as the app is up, before the phone starts streaming
     * and long before the first cover lookup. Vibe Mode connects at boot the
     * same way; doing it here keeps the driver/radio work out of the audio
     * start-up and means a lookup only waits for an established link. */
    if (cover_wifi_connect()) {
        ESP_LOGI(TAG, "wifi ready before playback");
    }
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)) == 0) {
            /* Idle tick: bring the link back after an AP drop or a failed
             * start-up attempt without waiting for the next track. */
            cover_wifi_request_connect();
            continue;
        }
        for (;;) {
            cover_lock();
            if (!s_req_pending) {
                cover_unlock();
                break;
            }
            s_req_pending = false;
            track_id = s_req.track_id;
            snprintf(title, sizeof(title), "%s", s_req.title);
            snprintf(artist, sizeof(artist), "%s", s_req.artist);
            cover_unlock();

            const bool ok = cover_fetch(track_id, title, artist);
            cover_lock();
            if (ok) {
                s_retry_track_id = 0;
            } else {
                /* Let a later poll queue the same track again once the Wi-Fi
                 * link or the metadata service has had time to recover. */
                s_retry_track_id = track_id;
                s_retry_at_us = esp_timer_get_time() + COVER_RETRY_US;
                s_last_requested_id = 0;
            }
            cover_unlock();
            /* Give the render task time to consume the published cover before
             * the work buffer can be reused by a later track. */
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

esp_err_t app_cover_start(app_cover_ready_cb_t ready_cb, void *ctx)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    if (s_req_lock == NULL) {
        s_req_lock = xSemaphoreCreateMutexStatic(&s_req_lock_buf);
        if (s_req_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_cover_work == NULL) {
        s_cover_work = (uint16_t *)cover_alloc_psram((size_t)COVER_SIZE * COVER_SIZE * 2);
        if (s_cover_work == NULL) {
            ESP_LOGW(TAG, "no PSRAM for cover work buffer; album art disabled");
            return ESP_ERR_NO_MEM;
        }
    }
    s_ready_cb = ready_cb;
    s_ready_ctx = ctx;
    if (xTaskCreatePinnedToCoreWithCaps(cover_task, "app.cover", COVER_TASK_STACK, NULL,
                                        COVER_TASK_PRIO, &s_task, COVER_TASK_CORE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS &&
        xTaskCreatePinnedToCore(cover_task, "app.cover", COVER_TASK_STACK, NULL, COVER_TASK_PRIO,
                                &s_task, COVER_TASK_CORE) != pdPASS) {
        s_task = NULL;
        ESP_LOGW(TAG, "cover task create failed; album art disabled");
        return ESP_ERR_NO_MEM;
    }
    cover_log_heap("cover start");
    ESP_LOGI(TAG, "cover lookup ready (%dpx, low-priority task)", COVER_SIZE);
    return ESP_OK;
}
