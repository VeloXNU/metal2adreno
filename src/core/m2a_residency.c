#include "m2a_internal.h"

#include <stdlib.h>
#include <string.h>

struct m2a_residency_set {
    struct m2a_device   *dev;
    pthread_rwlock_t     rwlock;
    atomic_uint_fast32_t refcnt;
    atomic_uint_fast64_t generation;
    struct m2a_bo      **entries;
    uint32_t             count;
    uint32_t             capacity;
    bool                 dirty;
};

struct m2a_residency_set *m2a_residency_set_create(struct m2a_device *dev) {
    if (!dev) {
        return NULL;
    }
    struct m2a_residency_set *rs = (struct m2a_residency_set *)calloc(1u, sizeof(*rs));
    if (!rs) {
        return NULL;
    }
    if (pthread_rwlock_init(&rs->rwlock, NULL) != 0) {
        M2A_FREE_NULL(rs);
        return NULL;
    }
    rs->dev = dev;
    atomic_init(&rs->refcnt, 1u);
    atomic_init(&rs->generation, 1u);
    return rs;
}

struct m2a_residency_set *m2a_residency_set_retain(struct m2a_residency_set *rs) {
    if (!rs) {
        return NULL;
    }
    atomic_fetch_add_explicit(&rs->refcnt, 1u, memory_order_relaxed);
    return rs;
}

void m2a_residency_set_release(struct m2a_residency_set *rs) {
    if (!rs) {
        return;
    }
    uint32_t prev = (uint32_t)atomic_fetch_sub_explicit(&rs->refcnt, 1u, memory_order_acq_rel);
    if (prev != 1u) {
        return;
    }
    for (uint32_t i = 0u; i < rs->count; i++) {
        m2a_bo_release(rs->entries[i]);
    }
    M2A_FREE_NULL(rs->entries);
    pthread_rwlock_destroy(&rs->rwlock);
    M2A_FREE_NULL(rs);
}

m2a_status_t m2a_residency_set_add_bo(struct m2a_residency_set *rs, struct m2a_bo *bo) {
    if (!rs || !bo) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_rwlock_wrlock(&rs->rwlock);
    for (uint32_t i = 0u; i < rs->count; i++) {
        if (rs->entries[i] == bo) {
            pthread_rwlock_unlock(&rs->rwlock);
            return M2A_OK;
        }
    }
    if (rs->count == rs->capacity) {
        uint32_t new_cap = rs->capacity ? rs->capacity * 2u : 16u;
        struct m2a_bo **ne = (struct m2a_bo **)realloc(rs->entries, new_cap * sizeof(*ne));
        if (!ne) {
            pthread_rwlock_unlock(&rs->rwlock);
            return M2A_ERR_NO_MEM;
        }
        rs->entries = ne;
        rs->capacity = new_cap;
    }
    rs->entries[rs->count++] = m2a_bo_retain(bo);
    rs->dirty = true;
    pthread_rwlock_unlock(&rs->rwlock);
    return M2A_OK;
}

bool m2a_residency_set_remove_bo(struct m2a_residency_set *rs, const struct m2a_bo *bo) {
    if (!rs || !bo) {
        return false;
    }
    pthread_rwlock_wrlock(&rs->rwlock);
    for (uint32_t i = 0u; i < rs->count; i++) {
        if (rs->entries[i] == bo) {
            struct m2a_bo *removed = rs->entries[i];
            rs->entries[i] = rs->entries[rs->count - 1u];
            rs->entries[rs->count - 1u] = NULL;
            rs->count--;
            rs->dirty = true;
            pthread_rwlock_unlock(&rs->rwlock);
            m2a_bo_release(removed);
            return true;
        }
    }
    pthread_rwlock_unlock(&rs->rwlock);
    return false;
}

uint64_t m2a_residency_set_commit(struct m2a_residency_set *rs) {
    if (!rs) {
        return 0u;
    }
    pthread_rwlock_wrlock(&rs->rwlock);
    uint64_t gen = atomic_load_explicit(&rs->generation, memory_order_relaxed);
    if (rs->dirty) {
        gen = atomic_fetch_add_explicit(&rs->generation, 1u, memory_order_acq_rel) + 1u;
        rs->dirty = false;
    }
    pthread_rwlock_unlock(&rs->rwlock);
    return gen;
}

uint64_t m2a_residency_set_generation(const struct m2a_residency_set *rs) {
    if (!rs) {
        return 0u;
    }
    return atomic_load_explicit(&rs->generation, memory_order_acquire);
}

uint32_t m2a_residency_set_count(const struct m2a_residency_set *rs) {
    if (!rs) {
        return 0u;
    }
    pthread_rwlock_rdlock((pthread_rwlock_t *)&rs->rwlock);
    uint32_t cnt = rs->count;
    pthread_rwlock_unlock((pthread_rwlock_t *)&rs->rwlock);
    return cnt;
}

m2a_status_t m2a_residency_set_snapshot_bos(struct m2a_residency_set *rs,
                                            struct m2a_bo ***out_bos,
                                            uint32_t *out_count) {
    if (!rs || !out_bos || !out_count) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_rwlock_rdlock(&rs->rwlock);
    uint32_t cnt = rs->count;
    struct m2a_bo **list = NULL;
    if (cnt > 0u) {
        list = (struct m2a_bo **)malloc(cnt * sizeof(*list));
        if (!list) {
            pthread_rwlock_unlock(&rs->rwlock);
            return M2A_ERR_NO_MEM;
        }
        for (uint32_t i = 0u; i < cnt; i++) {
            list[i] = m2a_bo_retain(rs->entries[i]);
        }
    }
    pthread_rwlock_unlock(&rs->rwlock);
    *out_bos = list;
    *out_count = cnt;
    return M2A_OK;
}
