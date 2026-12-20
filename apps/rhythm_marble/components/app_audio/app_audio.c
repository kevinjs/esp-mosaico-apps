// SPDX-License-Identifier: Apache-2.0

#include "app_audio.h"

#include <math.h>
#include <string.h>

#include "app_audio_fft.h"
#include "bsp/esp_mosaico.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "app.audio";

#define AUDIO_RATE 48000
#define AUDIO_CHANNELS 2
#define AUDIO_BLOCK_FRAMES 512
#define AUDIO_BLOCK_BYTES (AUDIO_BLOCK_FRAMES * (int)sizeof(int16_t))
/* Decoded/queued PCM lives in PSRAM; only the staging block handed to the
 * codec is internal, because I2S DMA cannot read PSRAM. */
#define AUDIO_RING_BYTES (192 * 1024)
#define AUDIO_RING_FALLBACK_BYTES (32 * 1024)
/* The phone already buffers ahead; a 0.25 s prefill keeps the latency of a
 * track change low while still absorbing the burst pattern of A2DP. */
#define AUDIO_BT_PREFILL_BYTES (24 * 1024)
#define AUDIO_BT_MAX_FRAMES 1024
/* A 16 kHz phone stream needs three output samples per input one; anything
 * outside this range is a decoder we do not support. */
#define AUDIO_BT_MIN_IN_RATE 16000
#define AUDIO_BT_MAX_IN_RATE 96000
#define AUDIO_BT_MAX_OUT (AUDIO_BT_MAX_FRAMES * 3 + 8)
/* Polyphase windowed-sinc resampler. A linear interpolator left audible
 * high-frequency distortion on 44.1 kHz phone streams (SNR below 20 dB above
 * 8 kHz); 48 Blackman-windowed taps with phase interpolation stay above 75 dB
 * across the audible band (24 taps fell to 46 dB at 18 kHz). The 0.95 cutoff
 * leaves a transition band below the source Nyquist so the images that fold
 * back into the 48 kHz band are suppressed. */
#define RS_TAPS 48
#define RS_HALF (RS_TAPS / 2)
#define RS_PHASES 256
#define RS_COEF_Q 14
#define RS_FC_SCALE 0.95f
#define RS_PI 3.14159265358979f
/* A seam in the PCM stream - a dropped packet, a starved ring, a source switch
 * - reaches the DAC as a step. That step is the click, and its flat spectrum is
 * what lights every band at once. Ramping the first ~1.5 ms across the seam
 * removes it without softening anything inside a block. */
#define AUDIO_RAMP_FRAMES 64
/* The 44.1 -> 48 kHz polyphase filter overshoots on loud treble material:
 * peaks of a full-scale phone stream can leave the resampler above int16 full
 * scale. Clamping those samples at 32767 is a hard flat top, heard as a brief
 * crackle on high notes. A block-gain limiter was tried first and made it
 * worse: pulling the gain down at a chunk boundary is a step in the waveform
 * and audibly clicks on every loud block. A memoryless soft knee instead:
 * samples below the knee are bit-exact, samples above it bend smoothly into
 * the ceiling with no gain jump and no pumping. */
#define AUDIO_LIM_KNEE 28672.0f /* -1.15 dBFS */
#define AUDIO_LIM_FULL 32760.0f /* inside the int16 range */
/* A jump above this between adjacent samples (about a third of full scale,
 * far beyond what quiet material produces) is what a glitch looks like. */
#define AUDIO_JUMP_THRESHOLD 12000
#define AUDIO_BT_STATS_US 5000000
#define AUDIO_RECEIVE_TIMEOUT_MS 50
/* Music sits well below full scale after the SBC round trip, and the phone's
 * own volume keys do not reach the codec without AVRCP absolute volume. The
 * output is silent until a phone streams: there is no built-in source, so the
 * codec stays muted while nothing is connected. */
#define AUDIO_BT_VOLUME 55
/* Phones hand over 100% on their own slider; the speaker clips hard above this,
 * which is heard as a shrill, buzzing stream rather than as loud music. */
#define AUDIO_BT_VOLUME_MAX 70

static esp_codec_dev_handle_t s_speaker;
static StreamBufferHandle_t s_ring;
static size_t s_prefill_bytes = AUDIO_BT_PREFILL_BYTES;
static app_audio_status_t s_status;
static bool s_started;
static bool s_unmuted;
static int s_volume = AUDIO_BT_VOLUME;
static int s_volume_applied;
/* Set once the user (or the phone) chose a level: from then on the volume is
 * kept instead of applying the phone's own default. */
static bool s_volume_pinned;

/* The codec is opened once, at AUDIO_RATE, and never closed again.
 *
 * Reopening it per phone rate was the source of two separate faults: the
 * ES8311 shares one I2S port with the microphone channel, so a rate switch
 * left the DAC configured for one rate while the clock ran at another, and
 * every close/open pair put a click on the speaker at the exact moment a
 * track restarted. A phone that streams at 44.1 kHz is resampled here
 * instead. */
static uint32_t s_rate = AUDIO_RATE;
/* Rate the phone declared, and the phase of the linear interpolator that
 * lifts it to AUDIO_RATE. Both are touched only from the BT callback task. */
static uint32_t s_src_rate = AUDIO_RATE;
static uint32_t s_rs_step;
static int64_t s_rs_pos;
static int64_t s_rs_total;
static uint32_t s_rs_table_rate;
static int16_t s_rs_hist[RS_TAPS];
static int16_t s_rs_coef[RS_PHASES + 1][RS_TAPS];
static volatile bool s_bt_active;
/* Set by the BT callback when the stream lost continuity (short queue write or
 * a restarted track); consumed by the feed task as a ramp request. */
static volatile bool s_bt_gap;
/* Set by the BT callback when whatever the ring holds belongs to a stream that
 * is gone; the feed task drains it, because only the consumer may empty the
 * ring reliably - see the flush block in feed_task(). */
static volatile bool s_ring_flush;
static volatile uint32_t s_bt_drops;
/* Resampled frames handed to the ring. Compared against the elapsed time in
 * the stats line: a shortfall is audio the link lost, which is audible as a
 * click even though nothing in this pipeline dropped a sample. */
static volatile uint32_t s_bt_frames;
/* Level diagnostics for the decoded stream, summed over whole chunks so the
 * feed task can report them as a window difference: average magnitude (in
 * 1/8 LSB units), samples close to full scale, and resampler clamp events.
 * They separate a clipped phone stream from a clipping output stage. */
static volatile uint32_t s_bt_in_frames;
static volatile uint32_t s_bt_in_abs;
static volatile uint32_t s_bt_in_hot;
static volatile uint32_t s_rs_clips;
/* Resampled samples above the soft knee, and the number of chunks that had at
 * least one of them. */
static volatile uint32_t s_lim_blocks;
/* Large sample-to-sample jumps in the decoded PCM and in the resampled stream
 * reaching the ring. A burst of them while the music stays at a normal pitch
 * is a crackle already present in the digital samples; none of them while the
 * speaker still buzzes points at the I2S feed or the codec instead. */
static volatile uint32_t s_bt_in_jumps;
static volatile uint32_t s_bt_out_jumps;
static volatile uint32_t s_bt_in_slew;
static int16_t s_bt_jump_prev;
static int16_t s_bt_out_prev;
/* Downmix and resample staging for the BT callback; PSRAM keeps them out of
 * internal RAM. */
static int16_t *s_bt_mono;
static int32_t *s_bt_raw;
static int16_t *s_bt_out;

static StreamBufferHandle_t create_ring(void)
{
    /* The block trigger keeps every receive a whole 16-bit-aligned block, so a
     * short read can never leave the PCM stream on an odd byte offset. */
    StreamBufferHandle_t ring =
        xStreamBufferCreateWithCaps(AUDIO_RING_BYTES, AUDIO_BLOCK_BYTES, MALLOC_CAP_SPIRAM);
    if (ring) {
        s_prefill_bytes = AUDIO_BT_PREFILL_BYTES;
        return ring;
    }
    ESP_LOGW(TAG, "PSRAM ring unavailable; falling back to internal RAM");
    ring = xStreamBufferCreate(AUDIO_RING_FALLBACK_BYTES, AUDIO_BLOCK_BYTES);
    if (ring) {
        /* The prefill must fit the smaller ring or the output never unmutes. */
        s_prefill_bytes = AUDIO_RING_FALLBACK_BYTES / 2;
    }
    return ring;
}

/* Writes whole 16-bit frames into the PCM ring. The ring must never hold a
 * partial frame: an odd byte count swaps the halves of every sample after it,
 * which is heard as noise rather than as a dropout. */
static int ring_write(const int16_t *frames, int count)
{
    const int room = (int)(xStreamBufferSpacesAvailable(s_ring) / sizeof(int16_t));
    const int keep = count > room ? room : count;
    if (keep <= 0) {
        return 0;
    }
    const size_t sent =
        xStreamBufferSend(s_ring, frames, (size_t)keep * sizeof(int16_t), pdMS_TO_TICKS(20));
    return (int)(sent / sizeof(int16_t));
}

/* Builds the polyphase table for one source rate: RS_PHASES rows of RS_TAPS
 * Q14 taps, each row normalised to unity gain, plus one extra row for phase
 * 1.0 so adjacent rows interpolate without wrapping. */
static void rs_build_table(uint32_t rate)
{
    const float fc =
        RS_FC_SCALE * (rate <= AUDIO_RATE ? 1.0f : (float)AUDIO_RATE / (float)rate);
    for (int p = 0; p <= RS_PHASES; ++p) {
        const float phi = (float)p / (float)RS_PHASES;
        float taps[RS_TAPS];
        float sum = 0.0f;
        for (int t = 0; t < RS_TAPS; ++t) {
            const float k = (float)(t - RS_HALF + 1);
            const float x = phi - k;
            const float d = x * fc;
            const float sinc = fabsf(d) < 1e-6f ? 1.0f : sinf(RS_PI * d) / (RS_PI * d);
            const float u = x / (float)RS_HALF;
            const float window =
                (u > -1.0f && u < 1.0f)
                    ? 0.42f + 0.5f * cosf(RS_PI * u) + 0.08f * cosf(2.0f * RS_PI * u)
                    : 0.0f;
            taps[t] = sinc * window;
            sum += taps[t];
        }
        const float scale = sum != 0.0f ? (float)(1 << RS_COEF_Q) / sum : 0.0f;
        for (int t = 0; t < RS_TAPS; ++t) {
            float c = taps[t] * scale;
            c = c > 32767.0f ? 32767.0f : (c < -32767.0f ? -32767.0f : c);
            s_rs_coef[p][t] = (int16_t)lroundf(c);
        }
    }
    s_rs_table_rate = rate;
}

/* Restarts the stream timeline. Resets the interpolator and, when the phone
 * changes rate, rebuilds the filter table. */
static void rs_reset(void)
{
    s_rs_pos = 0;
    s_rs_total = 0;
    memset(s_rs_hist, 0, sizeof(s_rs_hist));
    s_bt_jump_prev = 0;
    s_bt_out_prev = 0;
    s_rs_step = (uint32_t)(((uint64_t)s_src_rate << 16) / AUDIO_RATE);
    if (s_src_rate != AUDIO_RATE && s_rs_table_rate != s_src_rate) {
        rs_build_table(s_src_rate);
    }
}

/* Resamples one chunk from the source rate onto the fixed codec rate.
 * `work` holds RS_TAPS samples of history followed by the chunk; output waits
 * until half a filter length of lookahead is available, so the tail of one
 * chunk joins the next without a seam. Returns frames written to `out`. */
static int rs_block(const int16_t *work, int chunk, int32_t *out, int cap)
{
    int n = 0;
    const int64_t last = s_rs_total + chunk - 1;
    while (n < cap) {
        const int64_t j = s_rs_pos >> 16;
        if (j + RS_HALF > last) {
            break;
        }
        const uint32_t frac = (uint32_t)(s_rs_pos & 0xFFFF);
        const uint32_t ph = (frac * RS_PHASES) >> 16;
        const int32_t sub = (int32_t)((frac * RS_PHASES) & 0xFFFF);
        const int base = (int)(j - (s_rs_total - RS_TAPS)) - RS_HALF + 1;
        const int16_t *c0 = s_rs_coef[ph];
        const int16_t *c1 = s_rs_coef[ph + 1];
        int32_t acc = 0;
        for (int t = 0; t < RS_TAPS; ++t) {
            const int32_t c = (int32_t)c0[t] + (((int32_t)(c1[t] - c0[t]) * sub) >> 16);
            acc += c * (int32_t)work[base + t];
        }
        const int32_t v = (acc + (1 << (RS_COEF_Q - 1))) >> RS_COEF_Q;
        if (v > 32767 || v < -32768) {
            ++s_rs_clips;
        }
        out[n++] = v;
        s_rs_pos += s_rs_step;
    }
    return n;
}

/* Turns the resampled chunk into int16 through a memoryless soft knee.
 * Samples inside the knee are passed through unchanged; above it the excess
 * is mapped with a tanh curve onto (knee, ceiling) so the waveform stays
 * continuous in value and slope. Returns the number of samples written. */
static int limit_block(const int32_t *in, int n, int16_t *out)
{
    if (n <= 0) {
        return 0;
    }
    bool hot = false;
    const float span = AUDIO_LIM_FULL - AUDIO_LIM_KNEE;
    for (int i = 0; i < n; ++i) {
        const float x = (float)in[i];
        const float a = fabsf(x);
        if (a <= AUDIO_LIM_KNEE) {
            out[i] = (int16_t)in[i];
            continue;
        }
        hot = true;
        float y = AUDIO_LIM_KNEE + span * tanhf((a - AUDIO_LIM_KNEE) / span);
        if (x < 0.0f) {
            y = -y;
        }
        out[i] = (int16_t)lroundf(y);
    }
    if (hot) {
        ++s_lim_blocks;
    }
    return n;
}

/* Full hardware bring-up from an unknown state.
 *
 * The codec has no reset pin and this board keeps its 3.3 V rail up across a
 * warm reboot, so the chip inherits the state machine the previous run left,
 * and a soft reset does not clear its analog blocks. Replay the driver's own
 * suspend sequence first (DAC/ADC/PGA off, all bias and reference generators
 * off, VMID down), hold it long enough for the reference capacitors to bleed,
 * then replay the open / set_fs / start writes for 48 kHz 16-bit stereo at
 * 12.288 MHz MCLK, ending with volume 0 and CSM on. */
static void codec_reset_replay(void)
{
    static const uint8_t kPowerDown[] = {
        /* es8311_suspend(): mute DAC, power down ADC/DAC, bias, VREF, VMID. */
        0x32, 0x00, 0x17, 0x00, 0x0E, 0xFF, 0x12, 0x02,
        0x14, 0x00, 0x0D, 0xFA, 0x15, 0x00, 0x02, 0x10,
        0x00, 0x00, 0x00, 0x1F, 0x01, 0x30, 0x01, 0x00,
        0x45, 0x00, 0x0D, 0xFC, 0x02, 0x00,
    };
    static const uint8_t kInit[] = {
        /* es8311_open() */
        0x0D, 0xFA, 0x44, 0x08, 0x44, 0x08, 0x01, 0x30,
        0x02, 0x00, 0x03, 0x10, 0x16, 0x24, 0x04, 0x10,
        0x05, 0x00, 0x0B, 0x00, 0x0C, 0x00, 0x10, 0x1F,
        0x11, 0x7F, 0x00, 0x80, 0x01, 0x3F, 0x06, 0x03,
        0x13, 0x10, 0x1B, 0x0A, 0x1C, 0x6A, 0x44, 0x08,
        /* es8311_set_fs(): 16-bit I2S, 48 kHz from 12.288 MHz MCLK. */
        0x09, 0x0C, 0x0A, 0x0C, 0x02, 0x00, 0x05, 0x00,
        0x03, 0x10, 0x04, 0x10, 0x07, 0x00, 0x08, 0xFF,
        0x06, 0x03,
        /* es8311_start(): power up analog and DAC, bypass DAC EQ. */
        0x00, 0x80, 0x01, 0x3F, 0x09, 0x0C, 0x0A, 0x0C,
        0x17, 0xBF, 0x0E, 0x02, 0x12, 0x00, 0x14, 0x1A,
        0x0D, 0x01, 0x15, 0x40, 0x37, 0x08, 0x45, 0x00,
        /* Silence, then unmute. */
        0x32, 0x00, 0x31, 0x00,
    };
    for (size_t i = 0; i + 1 < sizeof(kPowerDown); i += 2) {
        (void)esp_codec_dev_write_reg(s_speaker, kPowerDown[i], kPowerDown[i + 1]);
    }
    vTaskDelay(pdMS_TO_TICKS(120));
    for (size_t i = 0; i + 1 < sizeof(kInit); i += 2) {
        (void)esp_codec_dev_write_reg(s_speaker, kInit[i], kInit[i + 1]);
    }
    ESP_LOGI(TAG, "es8311 reset: power-down + replay applied");
}

static void feed_task(void *arg)
{
    (void)arg;
    int16_t mono[AUDIO_BLOCK_FRAMES];
    int16_t stereo[AUDIO_BLOCK_FRAMES * AUDIO_CHANNELS];
    /* Last sample that reached the DAC, so a ramp starts from the level the
     * listener actually heard rather than from zero. */
    static int16_t s_last_out;
    int64_t stat_us = 0;
    uint32_t stat_frames = 0;
    uint32_t stat_underruns = 0;
    uint32_t stat_drops = 0;
    uint32_t stat_in_frames = 0;
    uint32_t stat_in_abs = 0;
    uint32_t stat_hot = 0;
    uint32_t stat_clips = 0;
    uint32_t stat_lim = 0;
    uint32_t stat_in_jumps = 0;
    uint32_t stat_out_jumps = 0;
    uint32_t stat_in_slew = 0;
    uint32_t stat_max_late = 0;
    uint32_t stat_late_slow = 0;
    uint32_t stat_max_write = 0;
    int64_t last_write_end_us = 0;
    for (;;) {
        if (s_ring_flush) {
            /* xStreamBufferReset() refuses to do anything while a producer is
             * blocked on a full ring - which is exactly the state a source
             * switch starts in - so the stale tail survived every switch and
             * the listener heard seconds-old audio on top of the new stream.
             * Draining from the consumer side always works. */
            int guard = 0;
            while (xStreamBufferReceive(s_ring, mono, sizeof(mono), 0) > 0) {
                if (++guard > 512) {
                    break;
                }
            }
            s_ring_flush = false;
            s_unmuted = false;
            /* The I2S TX channel runs with auto_clear, so leaving the ring
             * unread already feeds zeros to the codec. Do not touch the codec
             * volume here: toggling ES8311 over I2C during transitions is an
             * audible click, and the original feedback path never needed it. */
        }
        if (!s_unmuted) {
            const size_t queued = xStreamBufferBytesAvailable(s_ring);
            if (queued < s_prefill_bytes) {
                /* Never start the DAC on a half-empty ring: the first stall is
                 * an audible dropout, not just a dropped frame. */
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            s_volume_applied = s_volume;
            (void)esp_codec_dev_set_out_vol(s_speaker, s_volume);
            s_unmuted = true;
            /* The output starts here, so the statistics window starts here too:
             * underruns counted while the phone was paused or during the prior
             * source must not be read as faults in this stream. */
            stat_us = esp_timer_get_time();
            stat_frames = s_bt_frames;
            stat_underruns = s_status.underruns;
            stat_drops = s_bt_drops;
            stat_in_frames = s_bt_in_frames;
            stat_in_abs = s_bt_in_abs;
            stat_hot = s_bt_in_hot;
            stat_clips = s_rs_clips;
            stat_lim = s_lim_blocks;
            stat_in_jumps = s_bt_in_jumps;
            stat_out_jumps = s_bt_out_jumps;
            stat_in_slew = s_bt_in_slew;
            stat_max_late = 0;
            stat_late_slow = 0;
            stat_max_write = 0;
            last_write_end_us = 0;
            ESP_LOGI(TAG, "prefill %u B at %u Hz; output on", (unsigned)queued,
                     (unsigned)s_rate);
        } else if (s_volume != s_volume_applied) {
            s_volume_applied = s_volume;
            (void)esp_codec_dev_set_out_vol(s_speaker, s_volume);
        }
        int frames;
        const size_t received =
            xStreamBufferReceive(s_ring, mono, sizeof(mono), pdMS_TO_TICKS(AUDIO_RECEIVE_TIMEOUT_MS));
        if (received < sizeof(int16_t)) {
            /* The trigger level hands over whole blocks, so this only fires
             * when the phone's stream ran dry (paused or gone). The TX DMA
             * clears to zeros while nothing arrives, so keep the output state
             * untouched and simply wait for the next block: muting or forcing
             * a re-prefill here caused a click and a gap whenever the phone
             * paused briefly or changed tracks. */
            ++s_status.underruns;
            s_bt_gap = true;
            continue;
        }
        frames = (int)(received / sizeof(int16_t));
        if (s_bt_gap) {
            s_bt_gap = false;
            const int ramp = frames < AUDIO_RAMP_FRAMES ? frames : AUDIO_RAMP_FRAMES;
            const float from = (float)s_last_out;
            for (int i = 0; i < ramp; ++i) {
                const float t = (float)(i + 1) / (float)ramp;
                mono[i] = (int16_t)(from * (1.0f - t) + (float)mono[i] * t);
            }
        }
        /* Spectrum sampling belongs here: this is the block about to reach the
         * I2S DMA, so the visuals track what the listener hears. */
        app_audio_fft_push(mono, frames);
        for (int i = 0; i < frames; ++i) {
            stereo[i * 2] = mono[i];
            stereo[i * 2 + 1] = mono[i];
        }
        /* DMA buffer is 30 ms; a feed gap beyond 18 ms is the first sign the
         * codec write was preempted long enough to matter. */
        const int64_t write_start_us = esp_timer_get_time();
        if (last_write_end_us > 0 && write_start_us > last_write_end_us) {
            const uint32_t late = (uint32_t)(write_start_us - last_write_end_us);
            if (late > stat_max_late) {
                stat_max_late = late;
            }
            if (late > 18000u) {
                ++stat_late_slow;
            }
        }
        const esp_err_t write_err =
            esp_codec_dev_write(s_speaker, stereo, frames * (int)sizeof(int16_t) * AUDIO_CHANNELS);
        const int64_t write_end_us = esp_timer_get_time();
        if (write_err == ESP_CODEC_DEV_OK) {
            ++s_status.blocks;
            if (write_end_us > write_start_us) {
                const uint32_t dur = (uint32_t)(write_end_us - write_start_us);
                if (dur > stat_max_write) {
                    stat_max_write = dur;
                }
            }
            last_write_end_us = write_end_us;
        } else {
            ++s_status.underruns;
            last_write_end_us = 0;
        }
        s_last_out = mono[frames - 1];

        /* One line every few seconds while a phone owns the output. The frame
         * pair separates our own drops from audio the link never delivered:
         * "got" below "want" is a hole no rate change explains, and a hole is
         * exactly what the listener hears as a click. */
        const int64_t now_us = esp_timer_get_time();
        const int64_t since_us = now_us - stat_us;
        if (since_us >= AUDIO_BT_STATS_US) {
            if (s_bt_active) {
                const uint32_t got = s_bt_frames - stat_frames;
                const uint32_t want = (uint32_t)((int64_t)s_rate * since_us / 1000000);
                const uint32_t in_frames = s_bt_in_frames - stat_in_frames;
                const uint32_t in_abs = s_bt_in_abs - stat_in_abs;
                const uint32_t in_avg =
                    in_frames ? (uint32_t)((uint64_t)in_abs * 8u / in_frames) : 0;
                const uint32_t slew_sum = s_bt_in_slew - stat_in_slew;
                const uint32_t in_slew =
                    in_frames ? (uint32_t)((uint64_t)slew_sum * 4u / in_frames) : 0;
                ESP_LOGI(TAG,
                         "bt: %u/%u frames, %u underruns, %u dropped B, ring %u B, "
                         "in avg %u slew %u, hot %u clip %u lim %u jmp %u/%u, "
                         "feed late max %u slow %u wmax %u us",
                         (unsigned)got, (unsigned)want,
                         (unsigned)(s_status.underruns - stat_underruns),
                         (unsigned)(s_bt_drops - stat_drops),
                         (unsigned)xStreamBufferBytesAvailable(s_ring), (unsigned)in_avg,
                         (unsigned)in_slew,
                         (unsigned)(s_bt_in_hot - stat_hot),
                         (unsigned)(s_rs_clips - stat_clips),
                         (unsigned)(s_lim_blocks - stat_lim),
                         (unsigned)(s_bt_in_jumps - stat_in_jumps),
                         (unsigned)(s_bt_out_jumps - stat_out_jumps),
                         (unsigned)stat_max_late, (unsigned)stat_late_slow,
                         (unsigned)stat_max_write);
                stat_drops = s_bt_drops;
                stat_in_frames = s_bt_in_frames;
                stat_in_abs = s_bt_in_abs;
                stat_hot = s_bt_in_hot;
                stat_clips = s_rs_clips;
                stat_lim = s_lim_blocks;
                stat_in_jumps = s_bt_in_jumps;
                stat_out_jumps = s_bt_out_jumps;
                stat_in_slew = s_bt_in_slew;
                stat_max_late = 0;
                stat_late_slow = 0;
                stat_max_write = 0;
            }
            stat_us = now_us;
            stat_frames = s_bt_frames;
            stat_underruns = s_status.underruns;
        }
    }
}

esp_err_t app_audio_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(app_audio_fft_init(), TAG, "spectrum table init failed");
    /* The common phone stream is 44.1 kHz; build its table once here so the
     * BT callback only resets the timeline instead of doing trig on its stack. */
    rs_build_table(44100);
    s_speaker = bsp_audio_codec_speaker_init();
    ESP_RETURN_ON_FALSE(s_speaker != NULL, ESP_FAIL, TAG, "speaker codec unavailable");
    codec_reset_replay();
    esp_codec_dev_sample_info_t info = {
        .sample_rate = AUDIO_RATE,
        .bits_per_sample = 16,
        .channel = AUDIO_CHANNELS,
    };
    /* Open silent: the first DMA block may still hold uninitialised samples. */
    ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_speaker, &info) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG,
                        "speaker open failed");
    (void)esp_codec_dev_set_out_vol(s_speaker, 0);
    s_status.output_open = true;
    ESP_LOGI(TAG, "start: codec open, volume muted");

    s_ring = create_ring();
    ESP_RETURN_ON_FALSE(s_ring != NULL, ESP_ERR_NO_MEM, TAG, "PCM ring allocation failed");
    ESP_LOGI(TAG, "start: ring %u B", (unsigned)xStreamBufferBytesAvailable(s_ring));

    /* The BT callback runs on the controller task: staging there must not grow
     * that stack, so both scratch buffers live here instead. */
    s_bt_mono = heap_caps_malloc((AUDIO_BT_MAX_FRAMES + RS_TAPS) * sizeof(int16_t),
                                 MALLOC_CAP_SPIRAM);
    s_bt_raw = heap_caps_malloc(AUDIO_BT_MAX_OUT * sizeof(int32_t), MALLOC_CAP_SPIRAM);
    s_bt_out = heap_caps_malloc(AUDIO_BT_MAX_OUT * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!s_bt_mono || !s_bt_raw || !s_bt_out) {
        ESP_LOGW(TAG, "bluetooth scratch unavailable; bluetooth audio stays silent");
    }

    ESP_LOGI(TAG, "%d Hz stereo, prefill %u B (Bluetooth only, silent when idle)", AUDIO_RATE,
             (unsigned)s_prefill_bytes);
    /* The DAC feed must not share core 0 with the Wi-Fi driver task (prio 23):
     * bringing Wi-Fi up while A2DP streams preempted this task for ~240 ms and
     * starved the 30 ms I2S DMA, which is heard as a burst of noise. Core 1
     * carries the Bluedroid host tasks (top prio 22), so 21 keeps the feed
     * above render/cover while staying below HCI. */
    if (xTaskCreatePinnedToCore(feed_task, "audio.feed", 6144, NULL, 21, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "start: feed task up");
    if (xTaskCreatePinnedToCore(app_audio_fft_task, "audio.spec", 4096, NULL, 4, NULL, 1) !=
        pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    ESP_LOGI(TAG, "start: spectrum task up");
    return ESP_OK;
}

bool app_audio_spectrum(float *out, int count, void *ctx)
{
    (void)ctx;
    return app_audio_fft_read(out, count);
}

/* Clamps a declared rate to what the resampler can carry. */
static uint32_t clamp_rate(uint32_t rate)
{
    if (rate < AUDIO_BT_MIN_IN_RATE) {
        return AUDIO_BT_MIN_IN_RATE;
    }
    return rate > AUDIO_BT_MAX_IN_RATE ? AUDIO_BT_MAX_IN_RATE : rate;
}

void app_audio_bt_stream(uint32_t sample_rate)
{
    if (!s_started || sample_rate == 0) {
        return;
    }
    const uint32_t rate = clamp_rate(sample_rate);
    if (s_bt_active) {
        /* Starting again after a pause or a track change: the phone resumes at
         * a level unrelated to where it stopped, so that join is a seam too.
         * Drop whatever the ring still holds and wait for the same prefill as a
         * fresh start, or the first frames run straight into a starved ring. */
        s_src_rate = rate;
        rs_reset();
        s_ring_flush = true;
        s_unmuted = false;
        s_bt_gap = true;
        return;
    }
    s_src_rate = rate;
    s_bt_active = true;
    if (!s_volume_pinned) {
        s_volume = AUDIO_BT_VOLUME;
    }
    s_unmuted = false;
    /* Drop anything stale: the phone's stream starts from zero. */
    s_ring_flush = true;
    rs_reset();
    /* The first phone block is a seam and gets the ramp treatment. */
    s_bt_gap = true;
    ESP_LOGI(TAG, "bluetooth source active (%u Hz in, %d Hz out, volume %d)", (unsigned)rate,
             AUDIO_RATE, s_volume);
}

void app_audio_bt_rate(uint32_t sample_rate)
{
    if (!s_started || sample_rate == 0) {
        return;
    }
    const uint32_t rate = clamp_rate(sample_rate);
    if (rate == s_src_rate) {
        return;
    }
    /* The phone announces the stream parameters after it starts streaming. The
     * step the resampler uses is fixed once a block is in flight, so restart
     * it - and drop what it already produced - rather than let half a ring of
     * wrong-pitch audio through. */
    s_src_rate = rate;
    rs_reset();
    if (!s_bt_active) {
        return;
    }
    s_ring_flush = true;
    s_unmuted = false;
    s_bt_gap = true;
    ESP_LOGI(TAG, "stream rate now %u Hz; resampling to %d Hz", (unsigned)rate, AUDIO_RATE);
}

void app_audio_bt_push(const int16_t *stereo, int frames)
{
    if (!s_started || !s_bt_active || !s_bt_mono || !s_bt_raw || !s_bt_out || !stereo ||
        frames <= 0) {
        return;
    }
    while (frames > 0) {
        const int chunk = frames > AUDIO_BT_MAX_FRAMES ? AUDIO_BT_MAX_FRAMES : frames;
        /* Staging layout: filter history, then this chunk's mono samples. */
        memcpy(s_bt_mono, s_rs_hist, sizeof(s_rs_hist));
        int16_t *const body = s_bt_mono + RS_TAPS;
        for (int i = 0; i < chunk; ++i) {
            /* Average in 32 bits: (l + r) as int16 would wrap on loud passages. */
            const int32_t sum = (int32_t)stereo[i * 2] + (int32_t)stereo[i * 2 + 1];
            const int16_t m = (int16_t)(sum / 2);
            body[i] = m;
            const uint32_t mag = (uint32_t)(m < 0 ? -m : m);
            s_bt_in_abs += mag >> 3;
            if (mag >= 32000u) {
                ++s_bt_in_hot;
            }
            const int32_t jump = (int32_t)m - (int32_t)s_bt_jump_prev;
            s_bt_in_slew += (uint32_t)(jump < 0 ? -jump : jump) >> 2;
            if (jump > AUDIO_JUMP_THRESHOLD || jump < -AUDIO_JUMP_THRESHOLD) {
                ++s_bt_in_jumps;
            }
            s_bt_jump_prev = m;
        }
        s_bt_in_frames += (uint32_t)chunk;
        /* The ring and the codec run at AUDIO_RATE whatever the phone sends,
         * which is why no rate switch can ever reach the DAC mid-track. */
        const int16_t *out = body;
        int produced = chunk;
        if (s_src_rate != AUDIO_RATE) {
            const int raw = rs_block(s_bt_mono, chunk, s_bt_raw, AUDIO_BT_MAX_OUT);
            produced = limit_block(s_bt_raw, raw, s_bt_out);
            out = s_bt_out;
        }
        if (produced > 0) {
            for (int i = 0; i < produced; ++i) {
                const int32_t jump = (int32_t)out[i] - (int32_t)s_bt_out_prev;
                if (jump > AUDIO_JUMP_THRESHOLD || jump < -AUDIO_JUMP_THRESHOLD) {
                    ++s_bt_out_jumps;
                }
                s_bt_out_prev = out[i];
            }
            const int keep = ring_write(out, produced);
            if (keep < produced) {
                /* The phone delivered faster than the DAC drains. The tail of
                 * this chunk is lost, so the seam needs a ramp like any other. */
                s_bt_drops += (uint32_t)(produced - keep) * sizeof(int16_t);
                s_bt_gap = true;
            }
            if (keep > 0) {
                s_bt_frames += (uint32_t)keep;
            }
        }
        if (chunk >= RS_TAPS) {
            memcpy(s_rs_hist, body + chunk - RS_TAPS, sizeof(s_rs_hist));
        } else {
            memmove(s_rs_hist, s_rs_hist + chunk, (size_t)(RS_TAPS - chunk) * sizeof(int16_t));
            memcpy(s_rs_hist + RS_TAPS - chunk, body, (size_t)chunk * sizeof(int16_t));
        }
        s_rs_total += chunk;
        stereo += chunk * 2;
        frames -= chunk;
    }
}

void app_audio_bt_stop(void)
{
    if (!s_started || !s_bt_active) {
        return;
    }
    s_bt_active = false;
    s_unmuted = false;
    s_ring_flush = true;
    rs_reset();
    s_bt_gap = true;
    ESP_LOGI(TAG, "bluetooth source idle; output muted");
}

bool app_audio_bt_active(void)
{
    return s_bt_active;
}

void app_audio_bt_volume(uint8_t percent)
{
    if (!s_started || !s_bt_active) {
        return;
    }
    s_volume = percent > AUDIO_BT_VOLUME_MAX ? AUDIO_BT_VOLUME_MAX : (int)percent;
}

void app_audio_set_output_volume(uint8_t percent)
{
    s_volume_pinned = true;
    s_volume = percent > 100 ? 100 : (int)percent;
}

uint8_t app_audio_output_volume(void)
{
    return (uint8_t)(s_volume < 0 ? 0 : (s_volume > 100 ? 100 : s_volume));
}

esp_err_t app_audio_status(app_audio_status_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = s_status;
    out->windows = app_audio_fft_windows();
    out->rate = s_rate;
    out->bt_active = s_bt_active;
    return ESP_OK;
}
