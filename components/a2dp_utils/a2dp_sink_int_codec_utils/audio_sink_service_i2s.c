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
#include <inttypes.h>
#include "esp_a2dp_api.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "driver/i2s_std.h"
#include "audio_sink_service.h"
#include "audio_eq.h"

#if defined(CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_EXTERNAL_I2S)

/* Decoder PCM is 16-bit; S/PDIF always carries a 24-bit payload. */
#define PCM_BYTES 2
#define SPDIF_CHUNK_FRAMES 64
typedef struct __attribute__((aligned(4), may_alias)) {
    int16_t left, right;
} pcm_frame_t;
_Static_assert(RINGBUF_HIGHEST_WATER_LEVEL % sizeof(pcm_frame_t) == 0,
               "PCM ring capacity must preserve stereo-frame alignment");
/* ESP-IDF task stack sizes are in bytes. Keep the tested allocation by default. */
#ifndef SPDIF_WRITER_STACK_BYTES
#define SPDIF_WRITER_STACK_BYTES (8 * 1024)
#endif
#ifndef SPDIF_OUTPUT_PIN
#define SPDIF_OUTPUT_PIN CONFIG_EXAMPLE_I2S_DATA_PIN
#endif

/* log tag */
#define AUDIO_SNK_SRV_I2S_TAG    "SNK_SRV_I2S"

typedef struct {
    i2s_chan_handle_t tx_chan;        /* handle of i2s channel */
    audio_sink_chan_st_t chan_st;     /* i2s channel status */
    TaskHandle_t write_task_handle;   /* handle of writing task */
    RingbufHandle_t ringbuf;          /* handle of ringbuffer */
    SemaphoreHandle_t write_semaphore;/* handle of write semaphore */
    uint32_t sample_rate;
    unsigned input_channels;
    uint16_t ringbuffer_mode;         /* ringbuffer mode */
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
/* Temporary playback diagnostics: no allocation, one report per five seconds. */
static _Atomic uint32_t s_pcm_overflows, s_pcm_dropped_frames;
static uint32_t s_pcm_underflows;
static uint64_t s_compute_cycles, s_compute_frames;
static uint32_t s_peak_cycles_per_frame;
static int64_t s_last_compute_report;

static void record_compute(size_t frames, uint32_t cycles)
{
    if (!frames) return;
    s_compute_cycles += cycles;
    s_compute_frames += frames;
    uint32_t per_frame = cycles / frames;
    if (per_frame > s_peak_cycles_per_frame) s_peak_cycles_per_frame = per_frame;
}

static void report_compute(void)
{
    int64_t now = esp_timer_get_time();
    if (now - s_last_compute_report < 5000000 || !s_compute_frames) return;
    const uint64_t hz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * UINT64_C(1000000);
    uint32_t avg = s_compute_cycles * s_i2s_cb.sample_rate * 1000 / (s_compute_frames * hz);
    uint32_t peak = (uint64_t)s_peak_cycles_per_frame * s_i2s_cb.sample_rate * 1000 / hz;
    size_t bytes = 0;
    vRingbufferGetInfo(s_i2s_cb.ringbuf, NULL, NULL, NULL, NULL, &bytes);
    ESP_LOGI(AUDIO_SNK_SRV_I2S_TAG,
             "Writer compute: avg=%" PRIu32 ".%" PRIu32 "%% peak=%" PRIu32 ".%" PRIu32
             "%% PCM=%u samples underflows=%" PRIu32 " overflows=%" PRIu32 " dropped=%" PRIu32 " samples",
             avg / 10, avg % 10, peak / 10, peak % 10,
             (unsigned)(bytes / sizeof(pcm_frame_t)), s_pcm_underflows,
             atomic_exchange(&s_pcm_overflows, 0), atomic_exchange(&s_pcm_dropped_frames, 0));
    s_compute_cycles = s_compute_frames = 0;
    s_peak_cycles_per_frame = s_pcm_underflows = 0;
    s_last_compute_report = now;
}


void audio_sink_srv_set_gain(uint16_t gain)
{
    atomic_store_explicit(&s_gain, gain, memory_order_relaxed);
}

/* Owned by the original writer task; reset when a new service is opened. */
static uint32_t s_encoder_rate;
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

static unsigned spdif_rate_code(uint32_t rate)
{
    switch (rate) {
    case 22050: return 4;
    case 24000: return 6;
    case 32000: return 3;
    case 44100: return 0;
    case 48000: return 2;
    case 88200: return 8;
    case 96000: return 10;
    case 176400: return 12;
    case 192000: return 14;
    default: return 1; /* sample frequency not indicated */
    }
}

static inline void spdif_subframe(uint32_t *dst, int32_t sample, unsigned frame, bool right)
{
    /* Input is signed 32-bit PCM; discard the low 8 bits for the 24-bit S/PDIF payload. */
    uint32_t pcm = (uint32_t)sample >> 8;
    unsigned c = frame == 2;
    if (frame >= 24 && frame < 28)
        c = (spdif_rate_code(s_encoder_rate) >> (frame - 24)) & 1u;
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

static inline int16_t pcm16(const uint8_t *p)
{
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* A short write is retried without advancing the encoder again. */
static bool spdif_send(const uint32_t *buf, size_t size)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (size) {
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_i2s_cb.tx_chan, p, size, &written, 100);
        if (written > size) return false;
        p += written;
        size -= written;
        if ((err != ESP_OK && err != ESP_ERR_TIMEOUT) || !written) {
            ESP_LOGW(AUDIO_SNK_SRV_I2S_TAG, "S/PDIF write failed: %s", esp_err_to_name(err));
            return false;
        }
    }
    return true;
}

/* The PCM ringbuffer contains aligned stereo frames at every input channel count. */
static bool spdif_write_pcm_impl(const pcm_frame_t *data, size_t frames)
{
    static uint32_t out[SPDIF_CHUNK_FRAMES * 4]; /* sole writer owns this buffer; keep off task stack */
    if (s_encoder_rate != s_i2s_cb.sample_rate) {
        s_encoder_rate = s_i2s_cb.sample_rate;
        s_block_frame = 0;
        audio_eq_profiles_reset();
    }
    size_t n = 0;
    uint32_t compute_start = esp_cpu_get_cycle_count();
    for (size_t i = 0; i < frames; ++i) {
        if (n == 0) {
            audio_eq_profiles_prepare(s_encoder_rate);
            audio_eq_set_volume(atomic_load_explicit(&s_gain, memory_order_relaxed));
        }
        const int16_t input[2] = {data[i].left, data[i].right};
        int32_t output[2];
        audio_eq_process(input, output);
        /* EQ output remains signed 32-bit PCM until S/PDIF truncation. */
        spdif_frame(out + 4 * n++, output[0], output[1]);
        if (n == SPDIF_CHUNK_FRAMES) {
            record_compute(n, esp_cpu_get_cycle_count() - compute_start);
            if (!spdif_send(out, sizeof(out))) return false;
            n = 0;
            compute_start = esp_cpu_get_cycle_count();
        }
    }
    record_compute(n, esp_cpu_get_cycle_count() - compute_start);
    return !n || spdif_send(out, n * 4 * sizeof(uint32_t));
}


static void spdif_write_pcm(const uint8_t *data, size_t size)
{
    configASSERT(size % sizeof(pcm_frame_t) == 0);
    configASSERT((uintptr_t)data % _Alignof(pcm_frame_t) == 0);
    if (!spdif_write_pcm_impl((const pcm_frame_t *)data, size / sizeof(pcm_frame_t))) {
        s_block_frame = 0;
    }
    report_compute();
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

    for (;;) {
        if (pdTRUE == xSemaphoreTake(s_i2s_cb.write_semaphore, portMAX_DELAY)) {
            for (;;) {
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
                    spdif_write_pcm(data, item_size);
                }
                vRingbufferReturnItem(s_i2s_cb.ringbuf, (void *)data);
            }
        }
    }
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
    /* Each PCM stereo frame occupies two 32-bit stereo I2S frames.
     * Preserve the original DMA duration where the 4092-byte limit allows. */
    chan_cfg.dma_frame_num = chan_cfg.dma_frame_num <= 255 ?
                             chan_cfg.dma_frame_num * 2 : 510;
    s_i2s_cb.sample_rate = 44100;
    s_i2s_cb.input_channels = 2;
    s_encoder_rate = 0;
    s_block_frame = 0;
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100 * 2),
        .slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_GPIO_UNUSED,
            .ws = I2S_GPIO_UNUSED,
            .dout = SPDIF_OUTPUT_PIN,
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
    s_i2s_cb.chan_st = CHANNEL_STATUS_OPENED;
}

void audio_sink_srv_close(void)
{
    audio_sink_srv_stop();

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
        if (xTaskCreatePinnedToCore(audio_sink_srv_i2s_task_handler, "BtI2STask", SPDIF_WRITER_STACK_BYTES, NULL,
                        configMAX_PRIORITIES - 3, &s_i2s_cb.write_task_handle, 1) != pdPASS) {
            ESP_LOGE(AUDIO_SNK_SRV_I2S_TAG, "%s, Task create failed", __func__);
            goto err_task;
        }
    }
    s_i2s_cb.chan_st = CHANNEL_STATUS_ENABLED;
    ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "S/PDIF service started");
    return;

err_task:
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
        ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "S/PDIF service stopped");
    }
}

void audio_sink_srv_codec_info_update(esp_a2d_mcc_t *mcc)
{
    ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "A2DP audio stream configuration, codec type: %d", mcc->type);
    const bool was_enabled = s_i2s_cb.chan_st == CHANNEL_STATUS_ENABLED;
    audio_sink_srv_stop();

    if (mcc->type == ESP_A2D_MCT_SBC) {
        int sample_rate = 16000;
        int ch_count = 2;
        if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_32K) {
            sample_rate = 32000;
        } else if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_44K) {
            sample_rate = 44100;
        } else if (mcc->cie.sbc_info.samp_freq & ESP_A2D_SBC_CIE_SF_48K) {
            sample_rate = 48000;
        }

        if (mcc->cie.sbc_info.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) {
            ch_count = 1;
        }
        i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate * 2u);
        ESP_ERROR_CHECK(i2s_channel_reconfig_std_clock(s_i2s_cb.tx_chan, &clk_cfg));
        /* The output remains 32-bit stereo even for mono decoder input. */
        s_i2s_cb.sample_rate = sample_rate;
        s_i2s_cb.input_channels = ch_count;
        ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "Audio player configured, sample rate: %d", sample_rate);
    } else if (mcc->type == ESP_A2D_MCT_M24) {
        int sample_rate = 16000;
        int ch_count = 2;
        if (mcc->cie.m24_info.samp_freq2 & ESP_A2D_M24_CIE_SF2_96K) {
            sample_rate = 96000;
        } else if (mcc->cie.m24_info.samp_freq2 & ESP_A2D_M24_CIE_SF2_88K) {
            sample_rate = 88200;
        } else if (mcc->cie.m24_info.samp_freq2 & ESP_A2D_M24_CIE_SF2_64K) {
            sample_rate = 64000;
        } else if (mcc->cie.m24_info.samp_freq2 & ESP_A2D_M24_CIE_SF2_48K) {
            sample_rate = 48000;
        } else if (mcc->cie.m24_info.samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) {
            sample_rate = 44100;
        } else if (mcc->cie.m24_info.samp_freq1 & ESP_A2D_M24_CIE_SF1_32K) {
            sample_rate = 32000;
        } else if (mcc->cie.m24_info.samp_freq1 & ESP_A2D_M24_CIE_SF1_24K) {
            sample_rate = 24000;
        } else if (mcc->cie.m24_info.samp_freq1 & ESP_A2D_M24_CIE_SF1_22K) {
            sample_rate = 22050;
        } else if (mcc->cie.m24_info.samp_freq1 & ESP_A2D_M24_CIE_SF1_16K) {
            sample_rate = 16000;
        } else if (mcc->cie.m24_info.samp_freq1 & ESP_A2D_M24_CIE_SF1_12K) {
            sample_rate = 12000;
        } else if (mcc->cie.m24_info.samp_freq1 & ESP_A2D_M24_CIE_SF1_11K) {
            sample_rate = 11025;
        } else if (mcc->cie.m24_info.samp_freq1 & ESP_A2D_M24_CIE_SF1_8K) {
            sample_rate = 8000;
        }

        if (mcc->cie.m24_info.ch & ESP_A2D_M24_CIE_CH_1) {
            ch_count = 1;
        }
        i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate * 2u);
        ESP_ERROR_CHECK(i2s_channel_reconfig_std_clock(s_i2s_cb.tx_chan, &clk_cfg));
        /* The output remains 32-bit stereo even for mono decoder input. */
        s_i2s_cb.sample_rate = sample_rate;
        s_i2s_cb.input_channels = ch_count;
        ESP_LOGD(AUDIO_SNK_SRV_I2S_TAG, "Audio player configured, sample rate: %d", sample_rate);
    }

    /* Configuration can also arrive while the connection is already active. */
    if (was_enabled) {
        audio_sink_srv_start();
    }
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

    BaseType_t done = xRingbufferSend(s_i2s_cb.ringbuf, (void *)data,
                                    frames * sizeof(pcm_frame_t), (TickType_t)0);
    if (!done) {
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
    const size_t frame_bytes = s_i2s_cb.input_channels * PCM_BYTES;
    if (size % frame_bytes) {
        ESP_LOGE(AUDIO_SNK_SRV_I2S_TAG, "PCM write is not a whole number of frames: %u bytes", (unsigned)size);
        return 0;
    }
    const size_t frames = size / frame_bytes;
    if (s_i2s_cb.input_channels == 2)
        return enqueue_pcm(data, frames) * frame_bytes;

    /* Keep conversion storage off the decoder stack; its sole producer owns it. */
    static pcm_frame_t stereo[256];
    size_t accepted = 0;
    while (accepted < frames) {
        size_t count = frames - accepted;
        if (count > sizeof(stereo) / sizeof(stereo[0])) count = sizeof(stereo) / sizeof(stereo[0]);
        for (size_t i = 0; i < count; ++i) {
            int16_t sample = pcm16(data + (accepted + i) * PCM_BYTES);
            stereo[i] = (pcm_frame_t){sample, sample};
        }
        if (!enqueue_pcm(stereo, count)) {
            atomic_fetch_add(&s_pcm_dropped_frames, frames - accepted - count);
            break;
        }
        accepted += count;
    }
    return accepted * frame_bytes;
}

#endif /* defined(CONFIG_EXAMPLE_A2DP_SINK_OUTPUT_EXTERNAL_I2S) */
