/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <stdatomic.h>
#include "esp_log.h"
#include "esp_cpu.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "audio_sink_service.h"
#include "audio_dsp_profiles.h"

#if defined(CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_DIGITAL)

/* The decoder task supplies 16-bit stereo PCM at 44.1 kHz. */
#define PCM_RATE 44100
#define OUTPUT_CHUNK_FRAMES 64
#if CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_SPDIF
#define OUTPUT_NAME "S/PDIF"
#define OUTPUT_WORDS_PER_FRAME 4
#else
#define OUTPUT_NAME "I2S"
#define OUTPUT_WORDS_PER_FRAME 2
_Static_assert(CONFIG_EXAMPLE_I2S_BCK_PIN != CONFIG_EXAMPLE_I2S_LRCK_PIN &&
               CONFIG_EXAMPLE_I2S_BCK_PIN != CONFIG_EXAMPLE_I2S_DATA_PIN &&
               CONFIG_EXAMPLE_I2S_LRCK_PIN != CONFIG_EXAMPLE_I2S_DATA_PIN,
               "I2S requires distinct GPIOs for BCLK, WS, and DOUT");
#endif
typedef struct __attribute__((aligned(4), may_alias)) {
    int16_t left, right;
} pcm_frame_t;
_Static_assert(RINGBUF_HIGHEST_WATER_LEVEL % sizeof(pcm_frame_t) == 0,
               "PCM ring capacity must preserve stereo-frame alignment");
/* Playback with EQ and a profile switch used 1176 bytes on ESP32. */
#ifndef AUDIO_WRITER_STACK_BYTES
#define AUDIO_WRITER_STACK_BYTES (2 * 1024)
#endif

/* log tag */
#define AUDIO_SNK_SRV_I2S_TAG    "SNK_SRV_I2S"

typedef struct {
    i2s_chan_handle_t tx_chan;        /* handle of i2s channel */
    audio_sink_chan_st_t chan_st;     /* i2s channel status */
    TaskHandle_t write_task_handle;   /* handle of writing task */
    RingbufHandle_t ringbuf;          /* handle of ringbuffer */
    SemaphoreHandle_t write_semaphore;/* handle of write semaphore */
    _Atomic bool stopping;
    SemaphoreHandle_t stopped;
    /* Includes PCM in the ring and the item currently held by the writer. */
    _Atomic uint32_t pending_pcm_frames;
    uint32_t dma_pcm_frames;
    _Atomic uint16_t ringbuffer_mode;         /* ringbuffer mode */
} audio_sink_srv_i2s_cb_t;

/*******************************
 * STATIC FUNCTION DECLARATIONS
 ******************************/

/* task handler for writing data to i2s */
static void audio_sink_srv_i2s_task_handler(void *arg);

/*******************************
 * STATIC VARIABLE DEFINITIONS
 ******************************/

/* audio sink service for i2s control block */
static audio_sink_srv_i2s_cb_t s_i2s_cb;
static _Atomic uint16_t s_gain = 65535;
/* Playback diagnostics: no allocation, one snapshot per five seconds. */
static _Atomic uint32_t s_pcm_overflows, s_pcm_dropped_frames;
static uint32_t s_pcm_underflows;
static uint64_t s_compute_cycles, s_compute_frames;
static uint32_t s_peak_cycles_per_frame;
static int64_t s_last_compute_report;
static portMUX_TYPE s_writer_stats_lock = portMUX_INITIALIZER_UNLOCKED;
static audio_sink_writer_stats_t s_writer_stats;
static bool s_writer_stats_ready;

bool audio_sink_srv_take_writer_stats(audio_sink_writer_stats_t *stats)
{
    portENTER_CRITICAL(&s_writer_stats_lock);
    bool ready = s_writer_stats_ready;
    if (ready) {
        *stats = s_writer_stats;
        s_writer_stats_ready = false;
    }
    portEXIT_CRITICAL(&s_writer_stats_lock);
    return ready;
}

static void record_compute(size_t frames, uint32_t cycles)
{
    if (!frames) return;
    s_compute_cycles += cycles;
    s_compute_frames += frames;
    uint32_t per_frame = cycles / frames;
    if (per_frame > s_peak_cycles_per_frame) s_peak_cycles_per_frame = per_frame;
}

static void update_compute_stats(void)
{
    int64_t now = esp_timer_get_time();
    if (now - s_last_compute_report < 5000000 || !s_compute_frames) return;
    const uint64_t hz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * UINT64_C(1000000);
    uint32_t avg = s_compute_cycles * PCM_RATE * 1000 / (s_compute_frames * hz);
    uint32_t peak = (uint64_t)s_peak_cycles_per_frame * PCM_RATE * 1000 / hz;
    size_t bytes = 0;
    vRingbufferGetInfo(s_i2s_cb.ringbuf, NULL, NULL, NULL, NULL, &bytes);
    const audio_sink_writer_stats_t stats = {
        .avg_percent_tenths = avg,
        .peak_percent_tenths = peak,
        .pcm_frames = bytes / sizeof(pcm_frame_t),
        .underflows = s_pcm_underflows,
        .overflows = atomic_exchange(&s_pcm_overflows, 0),
        .dropped_frames = atomic_exchange(&s_pcm_dropped_frames, 0),
        .stack_free_min = uxTaskGetStackHighWaterMark(NULL),
    };
    portENTER_CRITICAL(&s_writer_stats_lock);
    s_writer_stats = stats;
    s_writer_stats_ready = true;
    portEXIT_CRITICAL(&s_writer_stats_lock);
    s_compute_cycles = s_compute_frames = 0;
    s_peak_cycles_per_frame = s_pcm_underflows = 0;
    s_last_compute_report = now;
}


void audio_sink_srv_set_gain(uint16_t gain)
{
    atomic_store_explicit(&s_gain, gain, memory_order_relaxed);
}

#if CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_SPDIF
/* Owned by the writer task; reset when a new service is opened. */
static unsigned s_block_frame;

/* BMC table adapted from the supplied public-domain/CC0 spdif.c. */
static const uint16_t bmc_table[256] = {
            0x3333, 0xb333, 0xd333, 0x5333, 0xcb33, 0x4b33, 0x2b33, 0xab33,
            0xcd33, 0x4d33, 0x2d33, 0xad33, 0x3533, 0xb533, 0xd533, 0x5533,
            0xccb3, 0x4cb3, 0x2cb3, 0xacb3, 0x34b3, 0xb4b3, 0xd4b3, 0x54b3,
            0x32b3, 0xb2b3, 0xd2b3, 0x52b3, 0xcab3, 0x4ab3, 0x2ab3, 0xaab3,
            0xccd3, 0x4cd3, 0x2cd3, 0xacd3, 0x34d3, 0xb4d3, 0xd4d3, 0x54d3,
            0x32d3, 0xb2d3, 0xd2d3, 0x52d3, 0xcad3, 0x4ad3, 0x2ad3, 0xaad3,
            0x3353, 0xb353, 0xd353, 0x5353, 0xcb53, 0x4b53, 0x2b53, 0xab53,
            0xcd53, 0x4d53, 0x2d53, 0xad53, 0x3553, 0xb553, 0xd553, 0x5553,
            0xcccb, 0x4ccb, 0x2ccb, 0xaccb, 0x34cb, 0xb4cb, 0xd4cb, 0x54cb,
            0x32cb, 0xb2cb, 0xd2cb, 0x52cb, 0xcacb, 0x4acb, 0x2acb, 0xaacb,
            0x334b, 0xb34b, 0xd34b, 0x534b, 0xcb4b, 0x4b4b, 0x2b4b, 0xab4b,
            0xcd4b, 0x4d4b, 0x2d4b, 0xad4b, 0x354b, 0xb54b, 0xd54b, 0x554b,
            0x332b, 0xb32b, 0xd32b, 0x532b, 0xcb2b, 0x4b2b, 0x2b2b, 0xab2b,
            0xcd2b, 0x4d2b, 0x2d2b, 0xad2b, 0x352b, 0xb52b, 0xd52b, 0x552b,
            0xccab, 0x4cab, 0x2cab, 0xacab, 0x34ab, 0xb4ab, 0xd4ab, 0x54ab,
            0x32ab, 0xb2ab, 0xd2ab, 0x52ab, 0xcaab, 0x4aab, 0x2aab, 0xaaab,
            0xcccd, 0x4ccd, 0x2ccd, 0xaccd, 0x34cd, 0xb4cd, 0xd4cd, 0x54cd,
            0x32cd, 0xb2cd, 0xd2cd, 0x52cd, 0xcacd, 0x4acd, 0x2acd, 0xaacd,
            0x334d, 0xb34d, 0xd34d, 0x534d, 0xcb4d, 0x4b4d, 0x2b4d, 0xab4d,
            0xcd4d, 0x4d4d, 0x2d4d, 0xad4d, 0x354d, 0xb54d, 0xd54d, 0x554d,
            0x332d, 0xb32d, 0xd32d, 0x532d, 0xcb2d, 0x4b2d, 0x2b2d, 0xab2d,
            0xcd2d, 0x4d2d, 0x2d2d, 0xad2d, 0x352d, 0xb52d, 0xd52d, 0x552d,
            0xccad, 0x4cad, 0x2cad, 0xacad, 0x34ad, 0xb4ad, 0xd4ad, 0x54ad,
            0x32ad, 0xb2ad, 0xd2ad, 0x52ad, 0xcaad, 0x4aad, 0x2aad, 0xaaad,
            0x3335, 0xb335, 0xd335, 0x5335, 0xcb35, 0x4b35, 0x2b35, 0xab35,
            0xcd35, 0x4d35, 0x2d35, 0xad35, 0x3535, 0xb535, 0xd535, 0x5535,
            0xccb5, 0x4cb5, 0x2cb5, 0xacb5, 0x34b5, 0xb4b5, 0xd4b5, 0x54b5,
            0x32b5, 0xb2b5, 0xd2b5, 0x52b5, 0xcab5, 0x4ab5, 0x2ab5, 0xaab5,
            0xccd5, 0x4cd5, 0x2cd5, 0xacd5, 0x34d5, 0xb4d5, 0xd4d5, 0x54d5,
            0x32d5, 0xb2d5, 0xd2d5, 0x52d5, 0xcad5, 0x4ad5, 0x2ad5, 0xaad5,
            0x3355, 0xb355, 0xd355, 0x5355, 0xcb55, 0x4b55, 0x2b55, 0xab55,
            0xcd55, 0x4d55, 0x2d55, 0xad55, 0x3555, 0xb555, 0xd555, 0x5555,
        };

static inline uint16_t bmc_byte(uint8_t value, bool previous)
{
    uint16_t code = bmc_table[value];
    return ((bool)(code >> 15) == previous) ? (uint16_t)(code ^ 0xffffu) : code;
}

static inline void spdif_subframe(uint32_t *dst, int32_t sample, unsigned frame, bool right)
{
    /* Input is signed 32-bit PCM; discard the low 8 bits for the 24-bit S/PDIF payload. */
    uint32_t pcm = (uint32_t)sample >> 8;
    /* Channel status bits 24–27 are zero for 44.1 kHz. */
    unsigned c = frame == 2;
    if (frame >= 32 && frame < 36)
        c = (0x0bu >> (frame - 32)) & 1u; /* consumer 24-bit PCM */
    unsigned p = __builtin_parity(pcm) ^ c;
    uint32_t preamble = right ? 0x1bu : (frame == 0 ? 0x17u : 0x1du);
    uint16_t lo = bmc_byte((uint8_t)pcm, true);
    uint16_t mid = bmc_byte((uint8_t)(pcm >> 8), lo & 1u);
    uint16_t hi = bmc_byte((uint8_t)(pcm >> 16), mid & 1u);
    uint16_t flags = bmc_byte((uint8_t)((c << 2) | (p << 3)), hi & 1u);
    dst[0] = (preamble << 24) | ((uint32_t)lo << 8) | (mid >> 8);
    dst[1] = ((uint32_t)mid << 24) | ((uint32_t)hi << 8) | (flags >> 8);
}

static inline void spdif_frame(uint32_t *dst, int32_t left, int32_t right)
{
    spdif_subframe(dst, left, s_block_frame, false);
    spdif_subframe(dst + 2, right, s_block_frame, true);
    if (++s_block_frame == 192) s_block_frame = 0;
}
#endif

/* A short write is retried from the remaining bytes. */
static bool send_output(const uint32_t *buf, size_t size, size_t *pending_frames)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (size) {
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_i2s_cb.tx_chan, p, size, &written, 100);
        if (written > size) return false;
        const size_t frame_bytes = OUTPUT_WORDS_PER_FRAME * sizeof(*buf);
        configASSERT(written % frame_bytes == 0);
        size_t frames = written / frame_bytes;
        configASSERT(frames <= *pending_frames);
        *pending_frames -= frames;
        atomic_fetch_sub(&s_i2s_cb.pending_pcm_frames, frames);
        p += written;
        size -= written;
        if ((err != ESP_OK && err != ESP_ERR_TIMEOUT) || !written) {
            ESP_LOGW(AUDIO_SNK_SRV_I2S_TAG, OUTPUT_NAME " write failed: %s", esp_err_to_name(err));
            return false;
        }
    }
    return true;
}

typedef struct {
    unsigned shift;
    unsigned correction_db;
} pcm_gain_t;

static inline pcm_gain_t pcm_gain_plan(int db)
{
    switch (db) {
    case -3:  return (pcm_gain_t){1, 3};
    case -6:  return (pcm_gain_t){1, 0};
    case -9:  return (pcm_gain_t){2, 3};
    case -10: return (pcm_gain_t){2, 2};
    case -12: return (pcm_gain_t){2, 0};
    case -15: return (pcm_gain_t){3, 3};
    case -18: return (pcm_gain_t){3, 0};
    case -20: return (pcm_gain_t){4, 4};
    default:  return (pcm_gain_t){0, 0};
    }
}

static inline int32_t add_two_db(int32_t y)
{
    /* Multiply by 1.2578125, or ~1.9923 dB */
    return y + (y >> 2) + (y >> 7);
}

static inline int32_t add_three_db(int32_t y)
{
    /* Multiply by (1.2578125 + 0.15625 = 1.4140625), or ~3.0094 dB */
    return add_two_db(y) + (y >> 3) + (y >> 5);
}

static inline int32_t apply_pcm_gain(int32_t sample, pcm_gain_t gain)
{
    /* Attenuate first so the correction has headroom at full scale. */
    int32_t y = sample >> gain.shift;
    switch (gain.correction_db) {
    case 2: return add_two_db(y);
    case 3: return add_three_db(y);
    case 4: return add_two_db(add_two_db(y));
    default: return y;
    }
}

#if CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO >= 0
#define GAIN_SWITCH_DEBOUNCE_US 20000
#define GAIN_SWITCH_RAMP_SHIFT 7
#define GAIN_SWITCH_RAMP_FRAMES (1 << GAIN_SWITCH_RAMP_SHIFT)

_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO),
               "The gain switch requires a GPIO with an internal pull-up");
_Static_assert(CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO != CONFIG_EXAMPLE_I2S_DATA_PIN,
               "The gain switch GPIO must differ from the audio data GPIO");
#if CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_I2S
_Static_assert(CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO != CONFIG_EXAMPLE_I2S_BCK_PIN &&
               CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO != CONFIG_EXAMPLE_I2S_LRCK_PIN,
               "The gain switch GPIO must differ from the I2S clock GPIOs");
#endif

/* Only the writer task uses this state. */
static struct {
    bool candidate_on;
    bool on;
    int64_t candidate_since;
    int mix;
} s_gain_switch;

static void poll_gain_switch(void)
{
    bool on = gpio_get_level(CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO) == 0;
    int64_t now = esp_timer_get_time();
    if (on != s_gain_switch.candidate_on) {
        s_gain_switch.candidate_on = on;
        s_gain_switch.candidate_since = now;
    } else if (now - s_gain_switch.candidate_since >= GAIN_SWITCH_DEBOUNCE_US) {
        s_gain_switch.on = on;
    }
}

static inline int32_t apply_switched_gain(int32_t sample, pcm_gain_t off_gain,
                                          pcm_gain_t on_gain, int mix)
{
    if (mix == 0) return apply_pcm_gain(sample, off_gain);
    if (mix == GAIN_SWITCH_RAMP_FRAMES) return apply_pcm_gain(sample, on_gain);

    int32_t off = apply_pcm_gain(sample, off_gain);
    int32_t on = apply_pcm_gain(sample, on_gain);
    return off + (int32_t)((((int64_t)on - off) * mix) >> GAIN_SWITCH_RAMP_SHIFT);
}
#endif

/* The PCM ringbuffer contains aligned stereo frames. */
static bool write_pcm_frames(const pcm_frame_t *data, size_t frames, size_t *pending_frames)
{
    static uint32_t out[OUTPUT_CHUNK_FRAMES * OUTPUT_WORDS_PER_FRAME];
    const pcm_gain_t off_gain = pcm_gain_plan(CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_GAIN_DB);
#if CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO >= 0
    const pcm_gain_t on_gain = pcm_gain_plan(CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_GAIN_ON_DB);
#endif
    size_t n = 0;
    uint32_t compute_start = esp_cpu_get_cycle_count();
    for (size_t i = 0; i < frames; ++i) {
        if (n == 0) {
            audio_eq_profiles_prepare(PCM_RATE);
            audio_eq_set_volume(atomic_load_explicit(&s_gain, memory_order_relaxed));
#if CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO >= 0
            poll_gain_switch();
#endif
        }
        const int16_t input[2] = {data[i].left, data[i].right};
        int32_t output[2];
        audio_eq_process(input, output);
#if CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO >= 0
        int target = s_gain_switch.on ? GAIN_SWITCH_RAMP_FRAMES : 0;
        if (s_gain_switch.mix != target) {
            s_gain_switch.mix += s_gain_switch.on ? 1 : -1;
        }
        output[0] = apply_switched_gain(output[0], off_gain, on_gain, s_gain_switch.mix);
        output[1] = apply_switched_gain(output[1], off_gain, on_gain, s_gain_switch.mix);
#else
        output[0] = apply_pcm_gain(output[0], off_gain);
        output[1] = apply_pcm_gain(output[1], off_gain);
#endif
        uint32_t *dst = out + OUTPUT_WORDS_PER_FRAME * n++;
#if CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_SPDIF
        spdif_frame(dst, output[0], output[1]);
#else
        dst[0] = (uint32_t)output[0];
        dst[1] = (uint32_t)output[1];
#endif
        if (n == OUTPUT_CHUNK_FRAMES) {
            record_compute(n, esp_cpu_get_cycle_count() - compute_start);
            if (!send_output(out, sizeof(out), pending_frames)) return false;
            n = 0;
            compute_start = esp_cpu_get_cycle_count();
        }
    }
    record_compute(n, esp_cpu_get_cycle_count() - compute_start);
    return !n || send_output(out, n * OUTPUT_WORDS_PER_FRAME * sizeof(*out), pending_frames);
}


static void write_pcm(const uint8_t *data, size_t size)
{
    configASSERT(size % sizeof(pcm_frame_t) == 0);
    configASSERT((uintptr_t)data % _Alignof(pcm_frame_t) == 0);
    size_t pending_frames = size / sizeof(pcm_frame_t);
    bool written = write_pcm_frames((const pcm_frame_t *)data, pending_frames, &pending_frames);
    /* A failed DMA write drops the unsubmitted remainder of this ring item. */
    atomic_fetch_sub(&s_i2s_cb.pending_pcm_frames, pending_frames);
#if CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_SPDIF
    if (!written) {
        s_block_frame = 0;
    }
#else
    (void)written;
#endif
    update_compute_stats();
}



/*******************************
 * STATIC FUNCTION DEFINITIONS
 ******************************/

static void audio_sink_srv_i2s_task_handler(void *arg)
{
    uint8_t *data = NULL;
    size_t item_size = 0;
    /**
     * The total length of DMA buffer of I2S is:
     * `dma_frame_num * dma_desc_num * i2s_channel_num * i2s_data_bit_width / 8`.
     * Transmit `dma_frame_num * dma_desc_num` bytes to DMA is trade-off.
     */
    const size_t item_size_upto = 360 * sizeof(pcm_frame_t);

    audio_eq_profiles_reset();
#if CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO >= 0
    memset(&s_gain_switch, 0, sizeof(s_gain_switch));
#endif
    for (;;) {
        if (pdTRUE == xSemaphoreTake(s_i2s_cb.write_semaphore, portMAX_DELAY)) {
            if (s_i2s_cb.stopping) goto stopped;
            for (;;) {
                if (s_i2s_cb.stopping) goto stopped;
                item_size = 0;
                /* receive data from ringbuffer and write it to I2S DMA transmit buffer */
                data = (uint8_t *)xRingbufferReceiveUpTo(s_i2s_cb.ringbuf, &item_size, (TickType_t)pdMS_TO_TICKS(20), item_size_upto);
                if (item_size == 0) {
                    ++s_pcm_underflows;
                    ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "ringbuffer underflowed! mode changed: RINGBUFFER_MODE_PREFETCHING");
                    s_i2s_cb.ringbuffer_mode = RINGBUFFER_MODE_PREFETCHING;
                    break;
                }

                if (s_i2s_cb.chan_st == CHANNEL_STATUS_ENABLED) {
                    write_pcm(data, item_size);
                } else {
                    atomic_fetch_sub(&s_i2s_cb.pending_pcm_frames, item_size / sizeof(pcm_frame_t));
                }
                vRingbufferReturnItem(s_i2s_cb.ringbuf, (void *)data);
            }
        }
    }
stopped:
    xSemaphoreGive(s_i2s_cb.stopped);
    vTaskSuspend(NULL);
}

/*******************************
 * EXTERNAL FUNCTION DEFINITIONS
 ******************************/

void audio_sink_srv_open(void)
{
    if (s_i2s_cb.chan_st != CHANNEL_STATUS_IDLE) {
        ESP_LOGW(AUDIO_SNK_SRV_I2S_TAG, "Service already open, skipping initialization");
        return;
    }
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
#if CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_SPDIF
    /* Each PCM stereo frame occupies two 32-bit stereo I2S frames.
     * Preserve the original DMA duration where the 4092-byte limit allows. */
    chan_cfg.dma_frame_num = chan_cfg.dma_frame_num <= 255 ?
                             chan_cfg.dma_frame_num * 2 : 510;
    s_block_frame = 0;
#endif
    i2s_std_config_t std_cfg = {
#if CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_SPDIF
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(PCM_RATE * 2),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
#else
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(PCM_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
#endif
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
#if CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_SPDIF
            .bclk = I2S_GPIO_UNUSED,
            .ws = I2S_GPIO_UNUSED,
#else
            .bclk = CONFIG_EXAMPLE_I2S_BCK_PIN,
            .ws = CONFIG_EXAMPLE_I2S_LRCK_PIN,
#endif
            .dout = CONFIG_EXAMPLE_I2S_DATA_PIN,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    /* initialize I2S channel */
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &s_i2s_cb.tx_chan, NULL));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_i2s_cb.tx_chan, &std_cfg));
    i2s_chan_info_t info;
    ESP_ERROR_CHECK(i2s_channel_get_info(s_i2s_cb.tx_chan, &info));
    s_i2s_cb.dma_pcm_frames = info.total_dma_buf_size /
                              (OUTPUT_WORDS_PER_FRAME * sizeof(uint32_t));
#if CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO >= 0
    const gpio_config_t gain_switch_gpio = {
        .pin_bit_mask = UINT64_C(1) << CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&gain_switch_gpio));
#endif
    s_i2s_cb.chan_st = CHANNEL_STATUS_OPENED;
}

void audio_sink_srv_close(void)
{
    if (s_i2s_cb.write_task_handle) {
        s_i2s_cb.stopping = true;
        xSemaphoreGive(s_i2s_cb.write_semaphore);
        xSemaphoreTake(s_i2s_cb.stopped, portMAX_DELAY);
    }
    audio_sink_srv_stop();
    if (s_i2s_cb.stopped) vSemaphoreDelete(s_i2s_cb.stopped);

    if (s_i2s_cb.write_task_handle) {
        vTaskDelete(s_i2s_cb.write_task_handle);
        s_i2s_cb.write_task_handle = NULL;
    }
    if (s_i2s_cb.ringbuf) {
        vRingbufferDelete(s_i2s_cb.ringbuf);
        s_i2s_cb.ringbuf = NULL;
    }
    if (s_i2s_cb.write_semaphore) {
        vSemaphoreDelete(s_i2s_cb.write_semaphore);
        s_i2s_cb.write_semaphore = NULL;
    }
    if (s_i2s_cb.chan_st == CHANNEL_STATUS_OPENED) {
        ESP_ERROR_CHECK(i2s_del_channel(s_i2s_cb.tx_chan));
#if CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO >= 0
        ESP_ERROR_CHECK(gpio_reset_pin(CONFIG_EXAMPLE_A2DP_SINK_GAIN_SWITCH_GPIO));
#endif
        s_i2s_cb.chan_st = CHANNEL_STATUS_IDLE;
    }
    memset(&s_i2s_cb, 0, sizeof(audio_sink_srv_i2s_cb_t));
}

void audio_sink_srv_start(void)
{
    if (s_i2s_cb.chan_st != CHANNEL_STATUS_OPENED) {
        ESP_LOGE(AUDIO_SNK_SRV_I2S_TAG, "%s, TX channel wrong state: %d", __func__, s_i2s_cb.chan_st);
        return;
    }
    ESP_ERROR_CHECK(i2s_channel_enable(s_i2s_cb.tx_chan));

    ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "ringbuffer data empty! mode changed: RINGBUFFER_MODE_PREFETCHING");
    s_i2s_cb.ringbuffer_mode = RINGBUFFER_MODE_PREFETCHING;
    if ((s_i2s_cb.write_semaphore == NULL) && (s_i2s_cb.write_semaphore = xSemaphoreCreateBinary()) == NULL) {
        ESP_LOGE(AUDIO_SNK_SRV_I2S_TAG, "%s, Semaphore create failed", __func__);
        goto err_sem;
    }
    if ((s_i2s_cb.ringbuf == NULL) &&
        (s_i2s_cb.ringbuf = xRingbufferCreate(RINGBUF_HIGHEST_WATER_LEVEL, RINGBUF_TYPE_BYTEBUF)) == NULL) {
        ESP_LOGE(AUDIO_SNK_SRV_I2S_TAG, "%s, ringbuffer create failed", __func__);
        goto err_rb;
    }
    if (s_i2s_cb.write_task_handle == NULL) {
        s_i2s_cb.stopped = xSemaphoreCreateBinary();
        if (!s_i2s_cb.stopped) goto err_task;
        if (xTaskCreatePinnedToCore(audio_sink_srv_i2s_task_handler, "BtI2STask", AUDIO_WRITER_STACK_BYTES, NULL,
                        configMAX_PRIORITIES - 3, &s_i2s_cb.write_task_handle, 1) != pdPASS) {
            ESP_LOGE(AUDIO_SNK_SRV_I2S_TAG, "%s, Task create failed", __func__);
            goto err_task;
        }
    }
    s_i2s_cb.chan_st = CHANNEL_STATUS_ENABLED;
    ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, OUTPUT_NAME " service started");
    return;

err_task:
    if (s_i2s_cb.stopped) vSemaphoreDelete(s_i2s_cb.stopped);
    s_i2s_cb.stopped = NULL;
    vRingbufferDelete(s_i2s_cb.ringbuf);
    s_i2s_cb.ringbuf = NULL;
err_rb:
    vSemaphoreDelete(s_i2s_cb.write_semaphore);
    s_i2s_cb.write_semaphore = NULL;
err_sem:
    i2s_channel_disable(s_i2s_cb.tx_chan);
}

void audio_sink_srv_stop(void)
{
    if (s_i2s_cb.chan_st == CHANNEL_STATUS_ENABLED) {
        ESP_ERROR_CHECK(i2s_channel_disable(s_i2s_cb.tx_chan));
        s_i2s_cb.chan_st = CHANNEL_STATUS_OPENED;
        ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, OUTPUT_NAME " service stopped");
    }
}

bool audio_sink_srv_running(void) { return s_i2s_cb.chan_st == CHANNEL_STATUS_ENABLED; }
unsigned audio_sink_srv_queued_frames(void)
{
    if (!s_i2s_cb.ringbuf) return RINGBUF_PREFETCH_WATER_LEVEL / sizeof(pcm_frame_t);
    unsigned pending = atomic_load(&s_i2s_cb.pending_pcm_frames);
    unsigned dma = 0;
    if (s_i2s_cb.chan_st == CHANNEL_STATUS_ENABLED) {
        i2s_tuning_info_t info;
        /* A NULL tuning configuration queries occupancy without changing clocks.
         * The driver reports whole-percent fill at DMA descriptor granularity. */
        if (i2s_channel_tune_rate(s_i2s_cb.tx_chan, NULL, &info) == ESP_OK) {
            unsigned percent = info.water_mark > 100 ? 100 : info.water_mark;
            dma = (s_i2s_cb.dma_pcm_frames * percent + 99) / 100;
        } else {
            dma = s_i2s_cb.dma_pcm_frames;
        }
    }
    return pending + dma;
}

/* Sole decoder producer; all queued data consists of complete stereo frames. */
static size_t enqueue_pcm(const void *data, size_t frames)
{
    size_t item_size = 0;
    if (s_i2s_cb.ringbuffer_mode == RINGBUFFER_MODE_DROPPING) {
        atomic_fetch_add(&s_pcm_dropped_frames, frames);
        vRingbufferGetInfo(s_i2s_cb.ringbuf, NULL, NULL, NULL, NULL, &item_size);
        if (item_size <= RINGBUF_PREFETCH_WATER_LEVEL) {
            ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "ringbuffer data decreased! mode changed: RINGBUFFER_MODE_PROCESSING");
            s_i2s_cb.ringbuffer_mode = RINGBUFFER_MODE_PROCESSING;
        }
        return 0;
    }

    /* Publish the count first so core 1 can consume immediately after the send. */
    atomic_fetch_add(&s_i2s_cb.pending_pcm_frames, frames);
    BaseType_t done = xRingbufferSend(s_i2s_cb.ringbuf, (void *)data,
                                    frames * sizeof(pcm_frame_t), (TickType_t)0);
    if (!done) {
        atomic_fetch_sub(&s_i2s_cb.pending_pcm_frames, frames);
        atomic_fetch_add(&s_pcm_overflows, 1);
        atomic_fetch_add(&s_pcm_dropped_frames, frames);
        ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "ringbuffer overflowed, ready to decrease data! mode changed: RINGBUFFER_MODE_DROPPING");
        s_i2s_cb.ringbuffer_mode = RINGBUFFER_MODE_DROPPING;
    }

    if (s_i2s_cb.ringbuffer_mode == RINGBUFFER_MODE_PREFETCHING) {
        vRingbufferGetInfo(s_i2s_cb.ringbuf, NULL, NULL, NULL, NULL, &item_size);
        if (item_size >= RINGBUF_PREFETCH_WATER_LEVEL) {
            ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "ringbuffer data increased! mode changed: RINGBUFFER_MODE_PROCESSING");
            s_i2s_cb.ringbuffer_mode = RINGBUFFER_MODE_PROCESSING;
            if (pdFALSE == xSemaphoreGive(s_i2s_cb.write_semaphore)) {
                ESP_LOGE(AUDIO_SNK_SRV_I2S_TAG, "semaphore give failed");
            }
        }
    }
    return done ? frames : 0;
}

size_t audio_sink_srv_data_output(const uint8_t *data, size_t size)
{
    if (s_i2s_cb.ringbuf == NULL) return 0;
    if (size % sizeof(pcm_frame_t)) {
        ESP_LOGE(AUDIO_SNK_SRV_I2S_TAG, "PCM write is not a whole number of frames: %u bytes", (unsigned)size);
        return 0;
    }
    return enqueue_pcm(data, size / sizeof(pcm_frame_t)) * sizeof(pcm_frame_t);
}

#endif /* defined(CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_DIGITAL) */
