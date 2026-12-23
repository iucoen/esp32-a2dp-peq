/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <stdatomic.h>
#include "esp_avrc_api.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_audio_dec.h"
#include "esp_aac_dec.h"
#include "esp_sbc_dec.h"
#include "esp_audio_dec_reg.h"
#include "bt_app_core_utils.h"
#include "bredr_app_common_utils.h"
#include "a2dp_sink_common_utils.h"
#include "a2dp_sink_ext_codec_utils.h"
#include "audio_sink_service.h"
#include "audio_eq.h"

#include "esp_cpu.h"
#include "resample_48k.h"

#define BT_AV_TAG                    "BT_AV"

#define BT_A2DP_RAW_Q_DEPTH           24
#define BT_A2DP_DECODE_TASK_STACK     (2 * 1024)
#ifndef BT_A2DP_DECODE_TASK_PRIO
#define BT_A2DP_DECODE_TASK_PRIO      (tskIDLE_PRIORITY + 5)
#endif

static QueueHandle_t s_a2dp_raw_q;
static TaskHandle_t s_a2dp_dec_task;
static SemaphoreHandle_t s_a2dp_raw_mux;
static bool s_a2dp_raw_started;
static uint32_t s_a2dp_raw_pkt_cnt;
static esp_audio_dec_handle_t s_dec_hdl;
static bool s_dec_opened;
static unsigned s_pcm_channels;
static bool s_resample_enabled;
static struct {
    uint32_t block_cycles;
    uint32_t peak_cycles;
    uint64_t total_cycles;
    unsigned blocks;
} s_resample_compute;
static portMUX_TYPE s_resample_compute_lock = portMUX_INITIALIZER_UNLOCKED;
/* device name */
static const char local_device_name[] = CONFIG_RECEIVER_LOCAL_DEVICE_NAME;

/* event for stack up */
enum {
    BT_APP_EVT_STACK_UP = 0,
};

/********************************
 * STATIC FUNCTION DECLARATIONS
 *******************************/

/* Device callback function */
static void bt_app_dev_cb(esp_bt_dev_cb_event_t event, esp_bt_dev_cb_param_t *param);

/* GAP callback function */
static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);

/* callback function for A2DP sink */
static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param);

/* callback function for A2DP sink undecoded audio data */
static void bt_app_a2d_audio_data_cb(esp_a2d_conn_hdl_t conn_hdl, esp_a2d_audio_buff_t *audio_buf);

/* handler for bluetooth stack enabled events */
static void bt_av_hdl_stack_evt(uint16_t event, void *p_param);

/*******************************
 * STATIC FUNCTION DEFINITIONS
 ******************************/

static int bt_app_mcc_get_sample_rate(const esp_a2d_mcc_t *mcc)
{
    if (mcc->type == ESP_A2D_MCT_SBC) {
        const esp_a2d_cie_sbc_t *sbc = &mcc->cie.sbc_info;
        if (sbc->samp_freq & ESP_A2D_SBC_CIE_SF_48K) {
            return 48000;
        }
        if (sbc->samp_freq & ESP_A2D_SBC_CIE_SF_44K) {
            return 44100;
        }
        if (sbc->samp_freq & ESP_A2D_SBC_CIE_SF_32K) {
            return 32000;
        }
        if (sbc->samp_freq & ESP_A2D_SBC_CIE_SF_16K) {
            return 16000;
        }
        return 44100;
    }
    if (mcc->type == ESP_A2D_MCT_M24) {
        const esp_a2d_cie_m24_t *m24 = &mcc->cie.m24_info;
        if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_96K) {
            return 96000;
        }
        if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_88K) {
            return 88200;
        }
        if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_64K) {
            return 64000;
        }
        if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_48K) {
            return 48000;
        }
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) {
            return 44100;
        }
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_32K) {
            return 32000;
        }
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_24K) {
            return 24000;
        }
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_22K) {
            return 22050;
        }
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_16K) {
            return 16000;
        }
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_12K) {
            return 12000;
        }
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_11K) {
            return 11025;
        }
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_8K) {
            return 8000;
        }
        return 44100;
    }
    return 44100;
}

static int bt_app_mcc_get_channel_count(const esp_a2d_mcc_t *mcc)
{
    if (mcc->type == ESP_A2D_MCT_SBC) {
        if (mcc->cie.sbc_info.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) {
            return 1;
        }
        return 2;
    }
    if (mcc->type == ESP_A2D_MCT_M24) {
        if (mcc->cie.m24_info.ch & ESP_A2D_M24_CIE_CH_1) {
            return 1;
        }
        return 2;
    }
    return 2;
}

static void bt_app_audio_decoder_close(void)
{
    s_pcm_channels = 0;
    s_resample_enabled = false;
    resample_48k_reset();
    portENTER_CRITICAL(&s_resample_compute_lock);
    memset(&s_resample_compute, 0, sizeof(s_resample_compute));
    portEXIT_CRITICAL(&s_resample_compute_lock);
    if (!s_dec_opened) {
        return;
    }
    esp_audio_dec_close(s_dec_hdl);
    s_dec_hdl = NULL;
    s_dec_opened = false;
}

static esp_audio_err_t bt_app_audio_decoder_apply_mcc(const esp_a2d_mcc_t *mcc)
{
    esp_audio_err_t ret;

    if (mcc == NULL) {
        return ESP_AUDIO_ERR_INVALID_PARAMETER;
    }
    if (mcc->type != ESP_A2D_MCT_SBC && mcc->type != ESP_A2D_MCT_M24) {
        ESP_LOGW(BT_AV_TAG, "Unsupported A2DP codec type: %d", mcc->type);
        return ESP_AUDIO_ERR_FAIL;
    }

    bt_app_audio_decoder_close();

    const int sample_rate = bt_app_mcc_get_sample_rate(mcc);
    const int channels = bt_app_mcc_get_channel_count(mcc);
    if (sample_rate != 44100 && sample_rate != 48000) {
        ESP_LOGW(BT_AV_TAG, "Unsupported A2DP rate for digital output: %d Hz", sample_rate);
        return ESP_AUDIO_ERR_FAIL;
    }

    if (mcc->type == ESP_A2D_MCT_SBC) {
        esp_sbc_dec_cfg_t sbc_cfg = ESP_SBC_DEC_CONFIG_DEFAULT();
        sbc_cfg.sbc_mode = ESP_SBC_MODE_STD;
        sbc_cfg.ch_num = channels;
        sbc_cfg.enable_plc = true;

        esp_audio_dec_cfg_t dec_cfg = {
            .type = ESP_AUDIO_TYPE_SBC,
            .cfg = &sbc_cfg,
            .cfg_sz = sizeof(esp_sbc_dec_cfg_t),
        };

        esp_sbc_dec_register();
        ret = esp_audio_dec_open(&dec_cfg, &s_dec_hdl);
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(BT_AV_TAG, "esp_audio_dec_open (SBC) failed: %d", ret);
            return ret;
        }
        ESP_LOGI(BT_AV_TAG, "SBC decoder open: %d Hz, %d ch", sample_rate, channels);
    } else {
        esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
        aac_cfg.sample_rate = sample_rate;
        aac_cfg.channel = channels;
        aac_cfg.bits_per_sample = ESP_AUDIO_BIT16;
        aac_cfg.no_adts_header = true;
        aac_cfg.aac_plus_enable = false;

        esp_audio_dec_cfg_t dec_cfg = {
            .type = ESP_AUDIO_TYPE_AAC,
            .cfg = &aac_cfg,
            .cfg_sz = sizeof(esp_aac_dec_cfg_t),
        };

        esp_aac_dec_register();
        ret = esp_audio_dec_open(&dec_cfg, &s_dec_hdl);
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(BT_AV_TAG, "esp_audio_dec_open (AAC) failed: %d", ret);
            return ret;
        }
        ESP_LOGI(BT_AV_TAG, "AAC decoder open: %" PRIu32 " Hz, %d ch, aac_plus=%d",
                 (uint32_t)aac_cfg.sample_rate, aac_cfg.channel, aac_cfg.aac_plus_enable);
    }

    s_pcm_channels = channels;
    s_resample_enabled = sample_rate == 48000;
    if (s_resample_enabled) {
        ESP_LOGI(BT_AV_TAG, "Resampling 48000 Hz PCM to 44100 Hz");
    }
    s_dec_opened = true;
    return ESP_AUDIO_ERR_OK;
}

static void bt_app_resample_block_done(void)
{
    const uint32_t cycles = s_resample_compute.block_cycles;
    s_resample_compute.block_cycles = 0;
    portENTER_CRITICAL(&s_resample_compute_lock);
    s_resample_compute.total_cycles += cycles;
    if (cycles > s_resample_compute.peak_cycles) {
        s_resample_compute.peak_cycles = cycles;
    }
    ++s_resample_compute.blocks;
    portEXIT_CRITICAL(&s_resample_compute_lock);
}

static void bt_app_digital_pcm_output(const int16_t *samples, size_t frames)
{
    if (s_pcm_channels == 2) {
        audio_sink_srv_data_output((const uint8_t *)samples, frames * 2 * sizeof(*samples));
        return;
    }

    /* Expand mono after resampling so it needs only one transform per block. */
    static int16_t stereo[256][2];
    while (frames) {
        const size_t capacity = sizeof(stereo) / sizeof(stereo[0]);
        const size_t count = frames < capacity ? frames : capacity;
        for (size_t i = 0; i < count; ++i) {
            stereo[i][0] = stereo[i][1] = samples[i];
        }
        audio_sink_srv_data_output((const uint8_t *)stereo, count * sizeof(stereo[0]));
        samples += count;
        frames -= count;
    }
}

static void bt_app_decoded_pcm_output(const uint8_t *data, size_t bytes)
{
    if (!bytes) {
        return;
    }
    const size_t frame_bytes = s_pcm_channels * sizeof(int16_t);
    if (bytes % frame_bytes) {
        ESP_LOGE(BT_AV_TAG, "Decoder output is not a whole number of PCM frames");
        return;
    }
    const int16_t *input = (const int16_t *)data;
    size_t frames = bytes / frame_bytes;
    if (!s_resample_enabled) {
        bt_app_digital_pcm_output(input, frames);
        return;
    }
    while (frames) {
        const int16_t *output;
        const uint32_t start = esp_cpu_get_cycle_count();
        const size_t consumed = resample_48k_push(input, frames, s_pcm_channels, &output);
        s_resample_compute.block_cycles += esp_cpu_get_cycle_count() - start;
        if (output) {
            bt_app_resample_block_done();
            bt_app_digital_pcm_output(output, RESAMPLE_48K_OUTPUT_FRAMES);
        }
        input += consumed * s_pcm_channels;
        frames -= consumed;
    }
}

static void bt_app_a2d_raw_audio_task(void *arg)
{
    esp_a2d_audio_buff_t *audio_buf;
    uint32_t max_out_size = 4096;
    uint8_t *out_buf = (uint8_t *)malloc((size_t)max_out_size);
    if (out_buf == NULL) {
        ESP_LOGE(BT_AV_TAG, "raw dec: out buffer alloc failed");
        vTaskDelete(NULL);
        return;
    }

    int64_t last_stack_report = esp_timer_get_time();
    for (;;) {
        xQueueReceive(s_a2dp_raw_q, &audio_buf, portMAX_DELAY);

        xSemaphoreTake(s_a2dp_raw_mux, portMAX_DELAY);
        if (!s_dec_opened) {
            esp_a2d_audio_buff_free(audio_buf);
            xSemaphoreGive(s_a2dp_raw_mux);
            continue;
        }

        esp_audio_dec_in_raw_t in_raw = {
            .buffer = audio_buf->data,
            .len = audio_buf->data_len,
        };
        esp_audio_dec_out_frame_t out_frame = {
            .buffer = out_buf,
            .len = max_out_size,
        };

        while (in_raw.len > 0) {
            esp_audio_err_t dec_ret = esp_audio_dec_process(s_dec_hdl, &in_raw, &out_frame);
            if (dec_ret != ESP_AUDIO_ERR_OK && dec_ret != ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                ESP_LOGW(BT_AV_TAG, "esp_audio_dec_process failed: %d", dec_ret);
                break;
            }

            if (dec_ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                uint8_t *new_dec_buff = (uint8_t *)realloc(out_frame.buffer, (size_t)max_out_size * 2u);
                if (new_dec_buff == NULL) {
                    break;
                }
                max_out_size *= 2;
                out_buf = new_dec_buff;
                out_frame.buffer = new_dec_buff;
                out_frame.len = max_out_size;
                continue;
            }

            if (in_raw.consumed == 0 || in_raw.consumed > in_raw.len) {
                ESP_LOGW(BT_AV_TAG, "Decoder made no valid input progress");
                break;
            }
            bt_app_decoded_pcm_output(out_frame.buffer, out_frame.decoded_size);
            in_raw.buffer += in_raw.consumed;
            in_raw.len -= in_raw.consumed;
        }

        esp_a2d_audio_buff_free(audio_buf);
        xSemaphoreGive(s_a2dp_raw_mux);

        const int64_t now = esp_timer_get_time();
        if (now - last_stack_report >= 5000000) {
            ESP_LOGI(BT_AV_TAG, "Decoder stack_free_min=%u B",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
            last_stack_report = now;
        }
    }
}

void bt_a2d_sink_ext_codec_postproc_start(void)
{
    if (s_a2dp_raw_mux == NULL) {
        s_a2dp_raw_mux = xSemaphoreCreateMutex();
        if (s_a2dp_raw_mux == NULL) {
            return;
        }
    }
    if (xSemaphoreTake(s_a2dp_raw_mux, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (s_a2dp_raw_started) {
        xSemaphoreGive(s_a2dp_raw_mux);
        return;
    }

    s_a2dp_raw_q = xQueueCreate(BT_A2DP_RAW_Q_DEPTH, sizeof(esp_a2d_audio_buff_t *));
    if (s_a2dp_raw_q == NULL) {
        xSemaphoreGive(s_a2dp_raw_mux);
        ESP_LOGE(BT_AV_TAG, "A2DP raw queue create failed");
        return;
    }
    if (xTaskCreatePinnedToCore(bt_app_a2d_raw_audio_task, "a2dp_raw_dec", BT_A2DP_DECODE_TASK_STACK,
                    NULL, BT_A2DP_DECODE_TASK_PRIO, &s_a2dp_dec_task, 0) != pdPASS) {
        vQueueDelete(s_a2dp_raw_q);
        s_a2dp_raw_q = NULL;
        s_a2dp_dec_task = NULL;
        xSemaphoreGive(s_a2dp_raw_mux);
        ESP_LOGE(BT_AV_TAG, "A2DP raw decoder task create failed");
        return;
    }
    s_a2dp_raw_started = true;
    xSemaphoreGive(s_a2dp_raw_mux);
    ESP_LOGI(BT_AV_TAG, "A2DP raw postproc (queue %d) started", BT_A2DP_RAW_Q_DEPTH);
}

void bt_a2d_sink_ext_codec_postproc_flush(void)
{
    esp_a2d_audio_buff_t *audio_buf;

    if (s_a2dp_raw_mux == NULL) {
        return;
    }
    if (xSemaphoreTake(s_a2dp_raw_mux, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (s_a2dp_raw_q != NULL) {
        while (xQueueReceive(s_a2dp_raw_q, &audio_buf, 0) == pdTRUE) {
            esp_a2d_audio_buff_free(audio_buf);
        }
    }
    bt_app_audio_decoder_close();
    xSemaphoreGive(s_a2dp_raw_mux);
}

static void bt_app_register_a2dp_sink_seps(void)
{
    esp_a2d_mcc_t mcc_aac = {0};
    mcc_aac.type = ESP_A2D_MCT_M24;
    mcc_aac.cie.m24_info.drc = ESP_A2D_M24_CIE_DRC_NS;
    mcc_aac.cie.m24_info.obj_type = ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC |
                                    ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC;
    mcc_aac.cie.m24_info.samp_freq1 = ESP_A2D_M24_CIE_SF1_44K;
    mcc_aac.cie.m24_info.samp_freq2 = ESP_A2D_M24_CIE_SF2_48K;
    mcc_aac.cie.m24_info.ch = ESP_A2D_M24_CIE_CH_1 |
                              ESP_A2D_M24_CIE_CH_2;
    mcc_aac.cie.m24_info.vbr = ESP_A2D_M24_CIE_VBR_SUPPORT;
    mcc_aac.cie.m24_info.br1 = 0x7F & ESP_A2D_M24_CIE_BR1_MSK;
    mcc_aac.cie.m24_info.br2 = 0xFF & ESP_A2D_M24_CIE_BR2_MSK;
    mcc_aac.cie.m24_info.br3 = 0xFF & ESP_A2D_M24_CIE_BR3_MSK;
    ESP_ERROR_CHECK(esp_a2d_sink_register_stream_endpoint(0, &mcc_aac));

    esp_a2d_mcc_t mcc_sbc = {0};
    mcc_sbc.type = ESP_A2D_MCT_SBC;
    mcc_sbc.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_44K |
                                     ESP_A2D_SBC_CIE_SF_48K;
    mcc_sbc.cie.sbc_info.ch_mode = ESP_A2D_SBC_CIE_CH_MODE_MONO |
                                   ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL |
                                   ESP_A2D_SBC_CIE_CH_MODE_STEREO |
                                   ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
    mcc_sbc.cie.sbc_info.block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_4 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_8 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_12 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_16;
    mcc_sbc.cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_4 | ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
    mcc_sbc.cie.sbc_info.alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR | ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
    mcc_sbc.cie.sbc_info.min_bitpool = 2;
    mcc_sbc.cie.sbc_info.max_bitpool = 250;
    ESP_ERROR_CHECK(esp_a2d_sink_register_stream_endpoint(1, &mcc_sbc));
}

static void bt_app_dev_cb(esp_bt_dev_cb_event_t event, esp_bt_dev_cb_param_t *param)
{
    bredr_app_dev_evt_def_hdl(event, param);
}

static void bt_app_log_device_class(const char *phase)
{
    esp_bt_cod_t cod = {0};
    esp_err_t err = esp_bt_gap_get_cod(&cod);
    if (err == ESP_OK) {
        uint32_t raw = (cod.service << 13) | (cod.major << 8) |
                       (cod.minor << 2) | cod.reserved_2;
        ESP_LOGI(BT_AV_TAG, "%s device class: 0x%06" PRIx32
                 " (major=%u, minor=%u, services=0x%03x)",
                 phase, raw, (unsigned)cod.major, (unsigned)cod.minor,
                 (unsigned)cod.service);
    } else {
        ESP_LOGW(BT_AV_TAG, "%s: Read device class failed: %s", phase, esp_err_to_name(err));
    }
}

static esp_timer_handle_t s_cod_log_timer;
static unsigned s_registered_seps;
static atomic_bool s_discovery_enabled;

static void bt_app_enable_discovery(void)
{
    if (atomic_exchange(&s_discovery_enabled, true)) {
        return;
    }
    /* Set the discovery device class, preserving profile service bits. */
    esp_bt_cod_t cod = {
        .major = ESP_BT_COD_MAJOR_DEV_AV,
#if CONFIG_RECEIVER_DEVICE_TYPE_HEADPHONES
        .minor = 0x06, /* Headphones */
#elif CONFIG_RECEIVER_DEVICE_TYPE_HIFI_AUDIO
        .minor = 0x0a, /* Hi-Fi Audio */
#else
        .minor = 0x05, /* Loudspeaker */
#endif
    };
    ESP_ERROR_CHECK(esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_MAJOR_MINOR));
    /* Both requests run on the BTC queue in order: update the class
     * before making the device discoverable. */
    ESP_ERROR_CHECK(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE,
                                            ESP_BT_GENERAL_DISCOVERABLE));
    /* Bluetooth SIG Appearance values for the BLE side of this identity. */
#if CONFIG_RECEIVER_DEVICE_TYPE_HEADPHONES
    const uint16_t appearance = 0x0943; /* Headphones */
#elif CONFIG_RECEIVER_DEVICE_TYPE_HIFI_AUDIO
    const uint16_t appearance = 0x0840; /* Generic Audio Sink */
#else
    const uint16_t appearance = 0x0841; /* Standalone Speaker */
#endif
    ESP_ERROR_CHECK(audio_eq_start_advertising(appearance));
    ESP_LOGI(BT_AV_TAG, "Bluetooth discovery enabled");
}

static void bt_app_log_startup_class(void *arg)
{
    (void)arg;
    if (!atomic_load(&s_discovery_enabled)) {
        ESP_LOGW(BT_AV_TAG, "Endpoint registration did not enable discovery; enabling startup fallback");
        bt_app_enable_discovery();
        /* Allow the queued update to run before inspecting the local cache. */
        ESP_ERROR_CHECK(esp_timer_start_once(s_cod_log_timer, 100000));
        return;
    }
    bt_app_log_device_class("Startup");
}

static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    bredr_app_gap_evt_def_hdl(event, param);
}

static void bt_app_a2d_hdl(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

    switch (event) {
    case ESP_A2D_PROF_STATE_EVT: {
        if (ESP_A2D_INIT_SUCCESS == a2d->a2d_prof_stat.init_state) {
            ESP_LOGI(BT_AV_TAG, "A2DP PROF STATE: Init Complete");
            s_registered_seps = 0;
            atomic_store(&s_discovery_enabled, false);
            bt_app_register_a2dp_sink_seps();
            if (s_cod_log_timer == NULL) {
                const esp_timer_create_args_t timer_args = {
                    .callback = bt_app_log_startup_class,
                    .name = "cod_log",
                };
                ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_cod_log_timer));
            }
            ESP_ERROR_CHECK(esp_timer_start_once(s_cod_log_timer, 1000000));

            /* Get the default value of the delay value */
            esp_a2d_sink_get_delay_value();
        } else {
            ESP_LOGI(BT_AV_TAG, "A2DP PROF STATE: Deinit Complete");
        }
        break;
    }
    case ESP_A2D_SNK_PSC_CFG_EVT:
    case ESP_A2D_SNK_SET_DELAY_VALUE_EVT:
    case ESP_A2D_SNK_GET_DELAY_VALUE_EVT: {
        bt_a2d_evt_def_hdl(event, param);
        break;
    }
    case ESP_A2D_CONNECTION_STATE_EVT: {
        static const char *const states[] = {"Disconnected", "Connecting", "Connected", "Disconnecting"};
        const uint8_t *bda = a2d->conn_stat.remote_bda;
        ESP_LOGI(BT_AV_TAG, "A2DP connection state: %s, [%02x:%02x:%02x:%02x:%02x:%02x]",
                 states[a2d->conn_stat.state], bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
        if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            bt_a2d_sink_ext_codec_postproc_flush();
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            audio_sink_srv_stop();
            audio_sink_srv_close();
        } else if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            bt_app_log_device_class("Connected");
            esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            audio_sink_srv_start();
        } else if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTING) {
            audio_sink_srv_open();
        }
        break;
    }
    case ESP_A2D_AUDIO_STATE_EVT: {
        ESP_LOGI(BT_AV_TAG, "A2DP audio state: %s",
                 a2d->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED ? "Started" : "Suspended");
        if (a2d->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
            bt_a2d_sink_ext_codec_postproc_start();
        } else if (a2d->audio_stat.state == ESP_A2D_AUDIO_STATE_SUSPEND) {
            /* A2DP suspend is not a disconnect. The peer may resume without
             * sending another AUDIO_CFG event. Keep the decoder and its task
             * alive; the raw queue drains and the task blocks naturally. */
            ESP_LOGI(BT_AV_TAG, "A2DP suspended: keeping decoder open for resume");
        }
        break;
    }
    case ESP_A2D_AUDIO_CFG_EVT:
        xSemaphoreTake(s_a2dp_raw_mux, portMAX_DELAY);
        bt_app_audio_decoder_apply_mcc(&a2d->audio_cfg.mcc);
        xSemaphoreGive(s_a2dp_raw_mux);
        break;
    case ESP_A2D_SEP_REG_STATE_EVT: {
        bt_a2d_evt_ext_codec_hdl(event, param);
        if (a2d->a2d_sep_reg_stat.reg_state == ESP_A2D_SEP_REG_SUCCESS &&
            ++s_registered_seps == 2) {
            bt_app_enable_discovery();
        }
        break;
    }
    default:
        ESP_LOGE(BT_AV_TAG, "Invalid A2DP event: %d", event);
        break;
    }
}

static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
    case ESP_A2D_PROF_STATE_EVT:
    case ESP_A2D_SNK_PSC_CFG_EVT:
    case ESP_A2D_SNK_SET_DELAY_VALUE_EVT:
    case ESP_A2D_SNK_GET_DELAY_VALUE_EVT:
    case ESP_A2D_CONNECTION_STATE_EVT:
    case ESP_A2D_AUDIO_STATE_EVT:
    case ESP_A2D_AUDIO_CFG_EVT:
    case ESP_A2D_SEP_REG_STATE_EVT: {
        bt_app_work_dispatch(bt_app_a2d_hdl, event, param, sizeof(esp_a2d_cb_param_t), NULL, NULL);
        break;
    }
    default:
        ESP_LOGE(BT_AV_TAG, "Invalid A2DP event: %d", event);
        break;
    }
}

static void bt_app_a2d_audio_data_cb(esp_a2d_conn_hdl_t conn_hdl, esp_a2d_audio_buff_t *audio_buf)
{
    (void)conn_hdl;

    if (audio_buf == NULL || audio_buf->data == NULL || audio_buf->data_len == 0) {
        if (audio_buf != NULL) {
            esp_a2d_audio_buff_free(audio_buf);
        }
        return;
    }

    if (!s_a2dp_raw_started) {
        esp_a2d_audio_buff_free(audio_buf);
        return;
    }

    if (++s_a2dp_raw_pkt_cnt % 100 == 0) {
        ESP_LOGI(BT_AV_TAG, "Undecoded audio package count: %" PRIu32, s_a2dp_raw_pkt_cnt);
    }

    if (xQueueSend(s_a2dp_raw_q, &audio_buf, 0) != pdTRUE) {
        ESP_LOGW(BT_AV_TAG, "raw queue full, drop packet");
        esp_a2d_audio_buff_free(audio_buf);
    }
}

static uint8_t s_volume = 127;

static void bt_app_avrc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    if (event == ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT) {
        s_volume = param->set_abs_vol.volume & 0x7f;
        uint16_t gain = volume_gain(s_volume);
        audio_sink_srv_set_gain(gain);
        ESP_LOGI(BT_AV_TAG, "Volume requested: %u, linear gain: (%u/65536)", s_volume, gain);
    } else if (event == ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT &&
               param->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
        esp_avrc_rn_param_t response = { .volume = s_volume };
        esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &response);
    }
}

static void bt_av_hdl_stack_evt(uint16_t event, void *p_param)
{
    ESP_LOGD(BT_AV_TAG, "%s event: %d", __func__, event);

    switch (event) {
    /* when do the stack up, this event comes */
    case BT_APP_EVT_STACK_UP: {
        ESP_ERROR_CHECK(esp_bt_gap_set_device_name(local_device_name));
        esp_bt_dev_register_callback(bt_app_dev_cb);
        esp_bt_gap_register_callback(bt_app_gap_cb);

        ESP_ERROR_CHECK(esp_avrc_tg_register_callback(bt_app_avrc_tg_cb));
        ESP_ERROR_CHECK(esp_avrc_tg_init());
        esp_avrc_rn_evt_cap_mask_t events = {0};
        esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &events, ESP_AVRC_RN_VOLUME_CHANGE);
        ESP_ERROR_CHECK(esp_avrc_tg_set_rn_evt_cap(&events));

        esp_a2d_register_callback(&bt_app_a2d_cb);
        assert(esp_a2d_sink_init() == ESP_OK);

        esp_a2d_sink_register_audio_data_callback(bt_app_a2d_audio_data_cb);

        /* Get local device name */
        esp_bt_gap_get_device_name();

        /* Discovery is enabled after both codec endpoints are registered and
         * the configured device class has been queued. */
        break;
    }
    /* others */
    default:
        ESP_LOGE(BT_AV_TAG, "%s unhandled event: %d", __func__, event);
        break;
    }
}

/*******************************
 * MAIN ENTRY POINT
 ******************************/

/* Report the same capability set on both Bluetooth hosts. Allocated bytes
 * cover heap allocations. Static data is accounted for by the linker. */
static void log_heap_usage(void *phase)
{
    multi_heap_info_t info;
    heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI("MEMORY", "Heap internal 8-bit (%s): free=%u B allocated=%u B min_free=%u B largest=%u B",
             (const char *)phase, (unsigned)info.total_free_bytes,
             (unsigned)info.total_allocated_bytes, (unsigned)info.minimum_free_bytes,
             (unsigned)info.largest_free_block);
}

static configRUN_TIME_COUNTER_TYPE previous_idle[2];
static int64_t previous_cpu_sample_us;

static void log_resampler_usage(void)
{
    portENTER_CRITICAL(&s_resample_compute_lock);
    const uint64_t total_cycles = s_resample_compute.total_cycles;
    const uint32_t peak_cycles = s_resample_compute.peak_cycles;
    const unsigned blocks = s_resample_compute.blocks;
    s_resample_compute.total_cycles = 0;
    s_resample_compute.peak_cycles = 0;
    s_resample_compute.blocks = 0;
    /* Keep the decoder's partial block for the next completed-block sample. */
    portEXIT_CRITICAL(&s_resample_compute_lock);
    if (!blocks) return;

    /* Normalize by the audio duration of the completed output blocks. */
    const uint64_t block_budget = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * UINT64_C(1000000)
                                  * RESAMPLE_48K_OUTPUT_FRAMES / 44100u;
    const uint32_t avg = total_cycles * 1000u / (blocks * block_budget);
    const uint32_t peak = peak_cycles * UINT64_C(1000) / block_budget;
    ESP_LOGI("CPU", "Resampler compute: avg=%" PRIu32 ".%" PRIu32
             "%% peak=%" PRIu32 ".%" PRIu32 "%% of core 0",
             avg / 10, avg % 10, peak / 10, peak % 10);
}

static void log_runtime_usage(void *arg)
{
    (void)arg;
    const int64_t now = esp_timer_get_time();
    const uint64_t elapsed = (uint64_t)(now - previous_cpu_sample_us);
    previous_cpu_sample_us = now;
    unsigned idle_tenths[2];
    for (int core = 0; core < 2; ++core) {
        const configRUN_TIME_COUNTER_TYPE idle = ulTaskGetIdleRunTimeCounterForCore(core);
        const uint64_t idle_delta = idle - previous_idle[core];
        previous_idle[core] = idle;
        /* Counters are updated on task switches, so sampling can straddle a
         * tick on the other core. Bound the displayed percentage to 100%. */
        idle_tenths[core] = elapsed ? (unsigned)(idle_delta * 1000 / elapsed) : 0;
        if (idle_tenths[core] > 1000) idle_tenths[core] = 1000;
    }
    ESP_LOGI("CPU", "Idle: core0=%u.%u%% core1=%u.%u%%",
             idle_tenths[0] / 10, idle_tenths[0] % 10,
             idle_tenths[1] / 10, idle_tenths[1] % 10);
    log_resampler_usage();
    audio_sink_writer_stats_t writer;
    if (audio_sink_srv_take_writer_stats(&writer)) {
        ESP_LOGI("CPU", "Writer compute: avg=%" PRIu32 ".%" PRIu32 "%% peak=%" PRIu32 ".%" PRIu32
                 "%% PCM=%" PRIu32 " frames underflows=%" PRIu32 " overflows=%" PRIu32
                 " dropped=%" PRIu32 " frames stack_free_min=%" PRIu32 " B",
                 writer.avg_percent_tenths / 10, writer.avg_percent_tenths % 10,
                 writer.peak_percent_tenths / 10, writer.peak_percent_tenths % 10,
                 writer.pcm_frames, writer.underflows, writer.overflows,
                 writer.dropped_frames, writer.stack_free_min);
    }
    log_heap_usage("periodic");
}

static void start_runtime_usage_log(void)
{
    log_heap_usage("initialized");
    previous_cpu_sample_us = esp_timer_get_time();
    for (int core = 0; core < 2; ++core) {
        previous_idle[core] = ulTaskGetIdleRunTimeCounterForCore(core);
    }
    const esp_timer_create_args_t args = {
        .callback = log_runtime_usage,
        .name = "runtime_usage",
        .skip_unhandled_events = true,
    };
    esp_timer_handle_t timer;
    esp_err_t err = esp_timer_create(&args, &timer);
    if (err == ESP_OK) {
        err = esp_timer_start_periodic(timer, 5000000);
        if (err != ESP_OK) esp_timer_delete(timer);
    }
    if (err != ESP_OK) ESP_LOGW("MEMORY", "Runtime logging failed: %s", esp_err_to_name(err));
}

void app_main(void)
{
    log_heap_usage("boot");
    s_a2dp_raw_mux = xSemaphoreCreateMutex();
    assert(s_a2dp_raw_mux != NULL);
    ESP_ERROR_CHECK(bredr_app_common_init());
    ESP_ERROR_CHECK(audio_eq_ble_init(local_device_name));

    bt_app_task_start_up();
    /* bluetooth device name, connection mode and profile set up */
    bt_app_work_dispatch(bt_av_hdl_stack_evt, BT_APP_EVT_STACK_UP, NULL, 0, NULL, NULL);
    start_runtime_usage_log();
}
