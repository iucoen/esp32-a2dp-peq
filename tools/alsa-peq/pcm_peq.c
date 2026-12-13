#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <endian.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "peq_shmem.h"

/* The shared DSP owns a single stereo playback state per process. */
static atomic_flag in_use = ATOMIC_FLAG_INIT;

struct peq_pcm {
    snd_pcm_extplug_t ext;
    peq_shmem_t *live;
    char *live_path;
    uint32_t stamp;
};

static void apply_live(struct peq_pcm *pcm)
{
    peq_config_t config;
    bool active, filters;
    if (pcm->live && peq_shmem_read(pcm->live, &pcm->stamp, &config, &active, &filters))
        audio_eq_apply_config(active ? &config : NULL, filters, pcm->ext.rate);
}

static int peq_hw_params(snd_pcm_extplug_t *ext, snd_pcm_hw_params_t *params)
{
    (void)params;
    if (ext->rate == 44100) return 0;
    SNDERR("btpeq: requires 44100 Hz, got %u Hz", ext->rate);
    return -EINVAL;
}

static int peq_prepare(snd_pcm_extplug_t *ext)
{
    audio_eq_reset();
    struct peq_pcm *pcm = ext->private_data;
    if (!pcm->live && pcm->live_path) pcm->live = peq_shmem_open_reader(pcm->live_path);
    pcm->stamp = 0;
    apply_live(pcm);
    return 0;
}

static int peq_close(snd_pcm_extplug_t *ext)
{
    struct peq_pcm *pcm = ext->private_data;
    peq_shmem_close(pcm->live);
    free(pcm->live_path);
    free(pcm);
    atomic_flag_clear(&in_use);
    return 0;
}

static uint8_t *sample_address(const snd_pcm_channel_area_t *area, snd_pcm_uframes_t frame)
{
    return (uint8_t *)area->addr + area->first / 8 + frame * (area->step / 8);
}

static snd_pcm_sframes_t peq_transfer(snd_pcm_extplug_t *ext,
                                      const snd_pcm_channel_area_t *dst, snd_pcm_uframes_t dst_offset,
                                      const snd_pcm_channel_area_t *src, snd_pcm_uframes_t src_offset,
                                      snd_pcm_uframes_t frames)
{
    apply_live(ext->private_data);
    const bool s24 = ext->slave_format == SND_PCM_FORMAT_S24_LE;
    for (snd_pcm_uframes_t frame = 0; frame < frames; ++frame) {
        int32_t input[2], output[2];
        for (unsigned ch = 0; ch < 2; ++ch) {
            uint32_t word;
            memcpy(&word, sample_address(&src[ch], src_offset + frame), sizeof(word));
            input[ch] = (int32_t)le32toh(word);
        }
        audio_eq_process_s32(input, output);
        for (unsigned ch = 0; ch < 2; ++ch) {
            /* S24_LE has a 32-bit container with the sample in the low 24 bits. */
            uint32_t word = htole32(s24 ? (uint32_t)output[ch] >> 8 : (uint32_t)output[ch]);
            memcpy(sample_address(&dst[ch], dst_offset + frame), &word, sizeof(word));
        }
    }
    return frames;
}

static const snd_pcm_extplug_callback_t callbacks = {
    .transfer = peq_transfer,
    .hw_params = peq_hw_params,
    .init = peq_prepare,
    .close = peq_close,
};

SND_PCM_PLUGIN_DEFINE_FUNC(btpeq)
{
    if (stream != SND_PCM_STREAM_PLAYBACK) return -EINVAL;

    snd_config_t *slave = NULL;
    snd_pcm_format_t slave_format = SND_PCM_FORMAT_UNKNOWN;
    const char *live_path = PEQ_SHMEM_DEFAULT;
    snd_config_iterator_t i, next;
    snd_config_for_each(i, next, conf) {
        snd_config_t *node = snd_config_iterator_entry(i);
        const char *id;
        if (snd_config_get_id(node, &id) < 0) continue;
        if (!strcmp(id, "type") || !strcmp(id, "comment") || !strcmp(id, "hint")) continue;
        if (!strcmp(id, "slave")) {
            slave = node;
        } else if (!strcmp(id, "slave_format")) {
            const char *format;
            if (snd_config_get_string(node, &format) < 0) return -EINVAL;
            slave_format = snd_pcm_format_value(format);
            if (slave_format != SND_PCM_FORMAT_S24_LE && slave_format != SND_PCM_FORMAT_S32_LE)
                return -EINVAL;
        } else if (!strcmp(id, "live")) {
            if (snd_config_get_string(node, &live_path) < 0) return -EINVAL;
        } else {
            SNDERR("btpeq: unknown field '%s'", id);
            return -EINVAL;
        }
    }
    if (!slave) return -EINVAL;
    if (atomic_flag_test_and_set(&in_use)) return -EBUSY;

    struct peq_pcm *pcm = calloc(1, sizeof(*pcm));
    if (!pcm) {
        atomic_flag_clear(&in_use);
        return -ENOMEM;
    }
    snd_pcm_extplug_t *ext = &pcm->ext;
    ext->private_data = pcm;
    if (*live_path) {
        pcm->live_path = strdup(live_path);
        if (!pcm->live_path) {
            peq_close(ext);
            return -ENOMEM;
        }
    }
    ext->version = SND_PCM_EXTPLUG_VERSION;
    ext->name = "Fixed-point stereo PEQ";
    ext->callback = &callbacks;
    int err = snd_pcm_extplug_create(ext, name, root, slave, stream, mode);
    if (err < 0) {
        peq_close(ext);
        return err;
    }

    const unsigned int formats[] = { SND_PCM_FORMAT_S24_LE, SND_PCM_FORMAT_S32_LE };
    const unsigned int selected_format = slave_format;
    const bool automatic = slave_format == SND_PCM_FORMAT_UNKNOWN;
    if ((err = snd_pcm_extplug_set_param(ext, SND_PCM_EXTPLUG_HW_CHANNELS, 2)) < 0 ||
        (err = snd_pcm_extplug_set_slave_param(ext, SND_PCM_EXTPLUG_HW_CHANNELS, 2)) < 0 ||
        (err = snd_pcm_extplug_set_param(ext, SND_PCM_EXTPLUG_HW_FORMAT, SND_PCM_FORMAT_S32_LE)) < 0 ||
        (err = snd_pcm_extplug_set_slave_param_list(ext, SND_PCM_EXTPLUG_HW_FORMAT,
                                               automatic ? 2 : 1,
                                               automatic ? formats : &selected_format)) < 0) {
        snd_pcm_extplug_delete(ext);
        return err;
    }
    audio_eq_reset();
    *pcmp = ext->pcm;
    return 0;
}

SND_PCM_PLUGIN_SYMBOL(btpeq)
