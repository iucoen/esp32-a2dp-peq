#pragma once

#include "audio_dsp.h"

#define PEQ_SHMEM_FILENAME "peq-v1.live"
#define PEQ_SHMEM_DEFAULT "/var/run/a2dp-sink/" PEQ_SHMEM_FILENAME

typedef struct peq_shmem peq_shmem_t;

/* Keep the writer fd open for the duration of publication. Returns -errno on failure. */
int peq_shmem_open_writer(const char *path, peq_shmem_t **mapping);
peq_shmem_t *peq_shmem_open_reader(const char *path);
void peq_shmem_close(peq_shmem_t *mapping);

void peq_shmem_publish(peq_shmem_t *mapping, const peq_config_t *config, bool active, bool filters);
/* A zero-initialized stamp requests the first available snapshot. */
bool peq_shmem_read(const peq_shmem_t *mapping, uint32_t *stamp,
                   peq_config_t *config, bool *active, bool *filters);
