#include "peq_shmem.h"

#include <stddef.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

_Static_assert(sizeof(unsigned int) == 4 && ATOMIC_INT_LOCK_FREE == 2,
               "shared PEQ requires lock-free 32-bit atomics");
enum { VALID = 1, ACTIVE = 1, FILTERS = 2 };
struct peq_shmem {
    atomic_uint stamp;
    atomic_uint flags, bands, preamp;
    atomic_uint coefficients[PEQ_MAX_BANDS][5];
};
_Static_assert(sizeof(peq_shmem_t) == (4 + PEQ_MAX_BANDS * 5) * 4,
               "unexpected PEQ shared memory layout");

int peq_shmem_open_writer(const char *path, peq_shmem_t **mapping)
{
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) return -errno;
    struct stat st;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0 || fstat(fd, &st) < 0) goto error;
    if (!S_ISREG(st.st_mode) || (st.st_size && st.st_size != sizeof(peq_shmem_t))) {
        close(fd);
        return -EINVAL;
    }
    if (!st.st_size && ftruncate(fd, sizeof(peq_shmem_t)) < 0) goto error;
    void *region = mmap(NULL, sizeof(peq_shmem_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (region == MAP_FAILED) goto error;
    *mapping = region;
    atomic_fetch_and(&(*mapping)->stamp, ~1u);
    return fd;

error: {
        int result = -errno;
        close(fd);
        return result;
    }
}

peq_shmem_t *peq_shmem_open_reader(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    void *region = MAP_FAILED;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == sizeof(peq_shmem_t))
        region = mmap(NULL, sizeof(peq_shmem_t), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    return region == MAP_FAILED ? NULL : region;
}

void peq_shmem_close(peq_shmem_t *mapping)
{
    if (mapping) munmap(mapping, sizeof(*mapping));
}

void peq_shmem_publish(peq_shmem_t *mapping, const peq_config_t *config, bool active, bool filters)
{
    /* Sequential consistency orders invalidation, payload accesses, and publication. */
    unsigned previous = atomic_fetch_and(&mapping->stamp, ~1u);
    atomic_store(&mapping->flags, (active ? ACTIVE : 0) | (filters ? FILTERS : 0));
    atomic_store(&mapping->preamp, config->preamp);
    atomic_store(&mapping->bands, config->bands);
    for (unsigned i = 0; i < config->bands; ++i) {
        const peq_coeff_t *c = &config->coeff[i];
        const int32_t coefficients[] = {c->b0, c->b1, c->b2, c->a1, c->a2};
        for (unsigned j = 0; j < 5; ++j)
            atomic_store(&mapping->coefficients[i][j], (uint32_t)coefficients[j]);
    }
    atomic_store(&mapping->stamp, ((previous & ~1u) + 2u) | VALID);
}

bool peq_shmem_read(const peq_shmem_t *mapping, uint32_t *stamp,
                   peq_config_t *config, bool *active, bool *filters)
{
    unsigned before = atomic_load(&mapping->stamp);
    if (!(before & VALID) || before == *stamp) return false;

    unsigned flags = atomic_load(&mapping->flags);
    unsigned bands = atomic_load(&mapping->bands);
    unsigned preamp = atomic_load(&mapping->preamp);
    if (bands > PEQ_MAX_BANDS || preamp > UINT16_MAX) return false;
    peq_config_t snapshot = { .bands = bands, .preamp = preamp };
    for (unsigned i = 0; i < bands; ++i) {
        int32_t c[5];
        for (unsigned j = 0; j < 5; ++j)
            c[j] = (int32_t)atomic_load(&mapping->coefficients[i][j]);
        if (c[3] == INT32_MIN || c[4] == INT32_MIN) return false;
        snapshot.coeff[i] = (peq_coeff_t){c[0], c[1], c[2], c[3], c[4]};
    }
    if (before != atomic_load(&mapping->stamp)) return false;

    *config = snapshot;
    *active = (flags & ACTIVE) != 0;
    *filters = (flags & FILTERS) != 0;
    *stamp = before;
    return true;
}
