/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#ifndef __AUDIO_SINK_SERVICE_H__
#define __AUDIO_SINK_SERVICE_H__

#include <stdint.h>
#include <string.h>
#include <stdbool.h>

#define RINGBUF_HIGHEST_WATER_LEVEL    (32 * 1024)
#define RINGBUF_PREFETCH_WATER_LEVEL   (20 * 1024)

typedef enum {
    RINGBUFFER_MODE_PROCESSING,    /* ringbuffer is buffering incoming audio data */
    RINGBUFFER_MODE_PREFETCHING,   /* ringbuffer is buffering incoming audio data */
    RINGBUFFER_MODE_DROPPING       /* ringbuffer is not buffering (dropping) incoming audio data */
} audio_sink_ringbuffer_mode_t;

typedef enum {
    CHANNEL_STATUS_IDLE,
    CHANNEL_STATUS_OPENED,
    CHANNEL_STATUS_ENABLED
} audio_sink_chan_st_t;

/**
 * @brief  open audio sink service
 */
void audio_sink_srv_open(void);

/* Linear gain / 65536, 0 (mute) through 65535 (near unity). */
void audio_sink_srv_set_gain(uint16_t gain);

/**
 * @brief  close audio sink service
 */
void audio_sink_srv_close(void);

/**
 * @brief  start audio sink service
 */
void audio_sink_srv_start(void);

/**
 * @brief  stop audio sink service
 */
void audio_sink_srv_stop(void);

bool audio_sink_srv_running(void);
/* Pending PCM in the ring/writer plus the driver's DMA occupancy estimate. */
unsigned audio_sink_srv_queued_frames(void);

typedef struct {
    uint32_t avg_percent_tenths, peak_percent_tenths;
    uint32_t pcm_frames, underflows, overflows, dropped_frames;
    uint32_t stack_free_min;
} audio_sink_writer_stats_t;

/* Consume the latest completed five-second writer diagnostic snapshot, if any.
 * Safe from another core, including while the output service is closing. */
bool audio_sink_srv_take_writer_stats(audio_sink_writer_stats_t *stats);

/**
 * @brief  write data to ringbuffer
 *
 * @param [in] data  pointer to data stream
 * @param [in] size  data length in byte
 *
 * @return size if written ringbuffer successfully, 0 others
 */
size_t audio_sink_srv_data_output(const uint8_t *data, size_t size);

#endif /* __AUDIO_SINK_SERVICE_H__ */
