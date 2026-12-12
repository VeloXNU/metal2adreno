#include "m2a_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define M2A_BO_POOL_MAX_COUNT       2048u
#define M2A_BO_DEFERRED_MAX_BYTES   (512ULL * 1024ULL * 1024ULL)
#define M2A_BO_DEFERRED_MAX_COUNT   2048u

static uint32_t size_to_bucket(uint64_t bytes) {
    if (bytes == 0u) {
        return 0u;
    }
    uint32_t bit = (uint32_t)(63 - __builtin_clzll(bytes));
    if (bit >= M2A_BO_POOL_BUCKETS) {
        return M2A_BO_POOL_BUCKETS - 1u;
    }
    return bit;
}

static uint32_t bo_flags_to_prot(uint32_t flags) {
    if (flags & (M2A_BO_SHADER | M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY)) {
        uint32_t prot = M2A_PROT_READ;
        if (flags & M2A_BO_SHADER) {
            prot |= M2A_PROT_EXEC;
        }
        return prot;
    }
    return M2A_PROT_READ | M2A_PROT_WRITE;
}

static inline bool bo_flags_pool_compat(uint32_t cur_flags, uint32_t req_flags) {
    const uint32_t kCacheMask = M2A_BO_CPU_CACHED | M2A_BO_CPU_WC | M2A_BO_EXPLICIT_SYNC;
    return (cur_flags & ~kCacheMask) == (req_flags & ~kCacheMask);
}

bool m2a_bo_is_retired(const struct m2a_device *dev, const struct m2a_bo *bo) {
    if (!dev || !bo) {
        return false;
    }
    for (uint32_t q = 0u; q < M2A_MAX_QUEUES; q++) {
        uint64_t used_ep = bo->last_epoch[q];
        if (used_ep > 0u) {
            uint64_t ret_ep = atomic_load_explicit(&dev->retired_epoch[q], memory_order_acquire);
            if (used_ep > ret_ep) {
                return false;
            }
        }
    }
    return true;
}

static void pool_unlink_locked(struct m2a_bo_pool *pool, struct m2a_bo *bo) {
    uint32_t b = bo->pool_bucket;
    if (bo->pool_prev) {
        bo->pool_prev->pool_next = bo->pool_next;
    } else {
        pool->heads[b] = bo->pool_next;
    }
    if (bo->pool_next) {
        bo->pool_next->pool_prev = bo->pool_prev;
    } else {
        pool->tails[b] = bo->pool_prev;
    }
    bo->pool_prev = NULL;
    bo->pool_next = NULL;
    bo->in_pool = false;
    pool->pooled_bytes -= bo->alloc_size;
    pool->pooled_count--;
}

static void pool_push_locked(struct m2a_bo_pool *pool, struct m2a_bo *bo) {
    uint32_t b = size_to_bucket(bo->alloc_size);
    bo->pool_bucket = b;
    bo->pool_lru_seq = ++pool->lru_clock;
    bo->pool_prev = pool->tails[b];
    bo->pool_next = NULL;
    if (pool->tails[b]) {
        pool->tails[b]->pool_next = bo;
    } else {
        pool->heads[b] = bo;
    }
    pool->tails[b] = bo;
    bo->in_pool = true;
    pool->pooled_bytes += bo->alloc_size;
    pool->pooled_count++;
}

static void deferred_push_locked(struct m2a_bo_pool *pool, struct m2a_bo *bo) {
    bo->in_pool = false;
    bo->pool_prev = pool->deferred_tail;
    bo->pool_next = NULL;
    if (pool->deferred_tail) {
        pool->deferred_tail->pool_next = bo;
    } else {
        pool->deferred_head = bo;
    }
    pool->deferred_tail = bo;
    pool->deferred_bytes += bo->alloc_size;
    pool->deferred_count++;
}

static void deferred_unlink_locked(struct m2a_bo_pool *pool, struct m2a_bo *bo) {
    if (bo->pool_prev) {
        bo->pool_prev->pool_next = bo->pool_next;
    } else {
        pool->deferred_head = bo->pool_next;
    }
    if (bo->pool_next) {
        bo->pool_next->pool_prev = bo->pool_prev;
    } else {
        pool->deferred_tail = bo->pool_prev;
    }
    bo->pool_prev = NULL;
    bo->pool_next = NULL;
    pool->deferred_bytes -= bo->alloc_size;
    pool->deferred_count--;
}

/* Strict destruction order: bo_cpu_unmap -> bo_vma_unmap -> bo_free -> m2a_vma_free -> free(bo).
 * Returns false when transport sets bo->free_busy (keeping VMA quarantined). */
static bool bo_destroy_final(struct m2a_device *dev, struct m2a_bo *bo) {
    if (!dev || !bo) {
        return true;
    }
    m2a_bo_cpu_unmap(bo);
    if (bo->vma_mapped && dev->tr_ops->bo_vma_unmap) {
        dev->tr_ops->bo_vma_unmap(dev->tr_ctx, bo, bo->vma_mapped_base, bo->vma_mapped_bytes);
    }
    bo->free_busy = false;
    dev->tr_ops->bo_free(dev->tr_ctx, bo);
    if (bo->free_busy) {
        return false;
    }
    if (bo->vma_mapped) {
        if (dev->vma) {
            m2a_vma_free(dev->vma, bo->vma_mapped_base);
        }
        bo->vma_mapped = false;
        bo->iova = 0u;
    }
    M2A_FREE_NULL(bo);
    return true;
}

static bool m2a_pool_is_animating(const struct m2a_device *dev) {
    if (!dev || dev->bo_pool.max_bytes < (512ULL * 1024ULL * 1024ULL)) {
        return false;
    }
    uint64_t last_ns = (uint64_t)atomic_load_explicit(&dev->last_submit_ns, memory_order_relaxed);
    if (last_ns == 0ULL) {
        return false;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    return (now_ns >= last_ns && (now_ns - last_ns) < 250000000ULL);
}

static uint32_t destroy_or_defer_list(struct m2a_device *dev, struct m2a_bo *list, bool stop_if_busy) {
    uint32_t freed_cnt = 0u;
    struct m2a_bo *busy_head = NULL;
    struct m2a_bo *busy_tail = NULL;
    while (list) {
        if (stop_if_busy &&
            (atomic_load_explicit(&dev->total_in_flight, memory_order_acquire) > 0u ||
             m2a_pool_is_animating(dev))) {
            if (busy_tail) {
                busy_tail->pool_next = list;
            } else {
                busy_head = list;
            }
            break;
        }
        struct m2a_bo *next = list->pool_next;
        list->pool_next = NULL;
        list->pool_prev = NULL;
        if (bo_destroy_final(dev, list)) {
            freed_cnt++;
        } else {
            if (busy_tail) {
                busy_tail->pool_next = list;
            } else {
                busy_head = list;
            }
            busy_tail = list;
        }
        list = next;
    }
    if (busy_head) {
        pthread_mutex_lock(&dev->bo_pool.lock);
        struct m2a_bo *cur = busy_head;
        while (cur) {
            struct m2a_bo *nxt = cur->pool_next;
            cur->pool_next = NULL;
            cur->pool_prev = NULL;
            deferred_push_locked(&dev->bo_pool, cur);
            cur = nxt;
        }
        pthread_mutex_unlock(&dev->bo_pool.lock);
    }
    return freed_cnt;
}

uint32_t m2a_bo_pool_drain_deferred(struct m2a_device *dev, bool force) {
    if (!dev) {
        return 0u;
    }
    struct m2a_bo *reclaim_list = NULL;
    pthread_mutex_lock(&dev->bo_pool.lock);
    uint32_t inflight = (uint32_t)atomic_load_explicit(&dev->total_in_flight, memory_order_acquire);
    bool over_cap = (dev->bo_pool.deferred_bytes >= M2A_BO_DEFERRED_MAX_BYTES ||
                     dev->bo_pool.deferred_count >= M2A_BO_DEFERRED_MAX_COUNT);
    if (!force && !over_cap && (inflight > 0u || m2a_pool_is_animating(dev))) {
        pthread_mutex_unlock(&dev->bo_pool.lock);
        return 0u;
    }
    struct m2a_bo *c = dev->bo_pool.deferred_head;
    while (c) {
        struct m2a_bo *next = c->pool_next;
        if ((force && inflight == 0u) || m2a_bo_is_retired(dev, c)) {
            deferred_unlink_locked(&dev->bo_pool, c);
            c->pool_next = reclaim_list;
            reclaim_list = c;
        }
        c = next;
    }
    pthread_mutex_unlock(&dev->bo_pool.lock);
    return destroy_or_defer_list(dev, reclaim_list, (!force && !over_cap));
}

void m2a_bo_pool_init(struct m2a_bo_pool *pool, uint64_t max_bytes) {
    memset(pool, 0, sizeof(*pool));
    pthread_mutex_init(&pool->lock, NULL);
    pool->max_bytes = max_bytes;
}

void m2a_bo_pool_destroy(struct m2a_device *dev) {
    if (!dev) {
        return;
    }
    struct m2a_bo_pool *pool = &dev->bo_pool;
    struct m2a_bo *to_free_head = NULL;

    pthread_mutex_lock(&pool->lock);
    for (uint32_t b = 0u; b < M2A_BO_POOL_BUCKETS; b++) {
        struct m2a_bo *cur = pool->heads[b];
        while (cur) {
            struct m2a_bo *next = cur->pool_next;
            pool_unlink_locked(pool, cur);
            cur->pool_next = to_free_head;
            to_free_head = cur;
            cur = next;
        }
    }
    pthread_mutex_unlock(&pool->lock);

    (void)destroy_or_defer_list(dev, to_free_head, false);
    (void)m2a_bo_pool_drain_deferred(dev, true);

    /* Tear down any permanently pinned entries cleanly at device destruction. */
    pthread_mutex_lock(&pool->lock);
    struct m2a_bo *rem = pool->deferred_head;
    pool->deferred_head = NULL;
    pool->deferred_tail = NULL;
    pool->deferred_bytes = 0u;
    pool->deferred_count = 0u;
    pthread_mutex_unlock(&pool->lock);
    while (rem) {
        struct m2a_bo *next = rem->pool_next;
        if (!bo_destroy_final(dev, rem)) {
            if (rem->vma_mapped) {
                if (dev->vma) {
                    m2a_vma_free(dev->vma, rem->vma_mapped_base);
                }
                rem->vma_mapped = false;
                rem->iova = 0u;
            }
            M2A_FREE_NULL(rem);
        }
        rem = next;
    }

    pthread_mutex_destroy(&pool->lock);
}

static m2a_status_t map_bo_vma_with_recovery(struct m2a_device *dev, struct m2a_bo *bo,
                                             uint64_t vma_align) {
    if (!(dev->caps.cap_flags & M2A_CAP_CLIENT_IOVA)) {
        return M2A_OK;
    }
    uint64_t iova = 0u;
    uint64_t guard = 0u;
    m2a_status_t st = m2a_vma_alloc(dev->vma, bo->alloc_size, vma_align, true, &iova, &guard);
    if (st == M2A_ERR_NO_MEM || st == M2A_ERR_OUT_OF_VA) {
        (void)m2a_bo_pool_drain_deferred(dev, true);
        (void)m2a_bo_pool_evict(dev, 0u);
        st = m2a_vma_alloc(dev->vma, bo->alloc_size, vma_align, true, &iova, &guard);
    }
    if (st != M2A_OK) {
        return st;
    }
    st = dev->tr_ops->bo_vma_map(dev->tr_ctx, bo, 0u, iova, bo->alloc_size, bo->prot_flags);
    if (st != M2A_OK) {
        if (st != M2A_ERR_IO) {
            m2a_vma_free(dev->vma, iova);
        }
        (void)m2a_bo_pool_drain_deferred(dev, true);
        (void)m2a_bo_pool_evict(dev, 0u);
        iova = 0u;
        guard = 0u;
        st = m2a_vma_alloc(dev->vma, bo->alloc_size, vma_align, true, &iova, &guard);
        if (st != M2A_OK) {
            return st;
        }
        st = dev->tr_ops->bo_vma_map(dev->tr_ctx, bo, 0u, iova, bo->alloc_size, bo->prot_flags);
        if (st != M2A_OK) {
            if (st != M2A_ERR_IO) {
                m2a_vma_free(dev->vma, iova);
            }
            return st;
        }
    }
    bo->iova = iova;
    bo->vma_mapped = true;
    bo->vma_mapped_base = iova;
    bo->vma_mapped_bytes = bo->alloc_size;
    bo->vma_guard_bytes = guard;
    return M2A_OK;
}

static m2a_status_t cleanup_unmapped_bo(struct m2a_device *dev, struct m2a_bo *bo, m2a_status_t err) {
    bo->free_busy = false;
    dev->tr_ops->bo_free(dev->tr_ctx, bo);
    if (bo->free_busy) {
        pthread_mutex_lock(&dev->bo_pool.lock);
        deferred_push_locked(&dev->bo_pool, bo);
        pthread_mutex_unlock(&dev->bo_pool.lock);
        return err;
    }
    M2A_FREE_NULL(bo);
    return err;
}

m2a_status_t m2a_bo_alloc(struct m2a_device *dev, uint64_t logical_bytes, uint32_t flags,
                          bool use_pool, struct m2a_bo **out_bo) {
    if (!dev || logical_bytes == 0u || !out_bo) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t alloc_aligned = 0u;
    if (!m2a_align_up_u64(logical_bytes, dev->caps.host_page_size, &alloc_aligned)) {
        return M2A_ERR_OVERFLOW;
    }
    if (use_pool) {
        if (alloc_aligned <= (4ULL * 1024ULL * 1024ULL)) {
            uint64_t p2 = dev->caps.host_page_size;
            if (p2 < 4096ULL) {
                p2 = 4096ULL;
            }
            if (alloc_aligned > p2) {
                int lz = __builtin_clzll(alloc_aligned - 1ULL);
                p2 = (lz > 0) ? (1ULL << (64 - lz)) : alloc_aligned;
            }
            alloc_aligned = p2;
        } else {
            uint64_t rounded = 0u;
            if (!m2a_align_up_u64(alloc_aligned, 4194304ULL, &rounded)) {
                return M2A_ERR_OVERFLOW;
            }
            alloc_aligned = rounded;
        }
    }

    /* Try pool reuse first when requested */
    if (use_pool) {
        uint32_t b = size_to_bucket(alloc_aligned);
        pthread_mutex_lock(&dev->bo_pool.lock);
        for (struct m2a_bo *cur = dev->bo_pool.heads[b]; cur; cur = cur->pool_next) {
            if (cur->alloc_size == alloc_aligned &&
                bo_flags_pool_compat(cur->flags, flags) &&
                m2a_bo_is_retired(dev, cur)) {
                pool_unlink_locked(&dev->bo_pool, cur);
                dev->bo_pool.hit_count++;
                cur->flags = flags;
                cur->logical_size = logical_bytes;
                atomic_store_explicit(&cur->refcnt, 1u, memory_order_release);
                pthread_mutex_unlock(&dev->bo_pool.lock);
                *out_bo = cur;
                return M2A_OK;
            }
        }
        if (alloc_aligned >= (1ULL * 1024ULL * 1024ULL)) {
            uint64_t max_slack = alloc_aligned << 1;
            struct m2a_bo *best = NULL;
            uint32_t max_b = (b + 1u < M2A_BO_POOL_BUCKETS) ? (b + 1u) : b;
            for (uint32_t bi = b; bi <= max_b; bi++) {
                for (struct m2a_bo *cur = dev->bo_pool.heads[bi]; cur; cur = cur->pool_next) {
                    if (bo_flags_pool_compat(cur->flags, flags) &&
                        cur->alloc_size >= alloc_aligned &&
                        cur->alloc_size <= max_slack &&
                        (!best || cur->alloc_size < best->alloc_size) &&
                        m2a_bo_is_retired(dev, cur)) {
                        best = cur;
                    }
                }
            }
            if (best) {
                pool_unlink_locked(&dev->bo_pool, best);
                dev->bo_pool.hit_count++;
                best->flags = flags;
                best->logical_size = logical_bytes;
                atomic_store_explicit(&best->refcnt, 1u, memory_order_release);
                pthread_mutex_unlock(&dev->bo_pool.lock);
                *out_bo = best;
                return M2A_OK;
            }
        }
        dev->bo_pool.miss_count++;
        pthread_mutex_unlock(&dev->bo_pool.lock);
    }

    struct m2a_bo *bo = (struct m2a_bo *)calloc(1u, sizeof(*bo));
    if (!bo) {
        return M2A_ERR_NO_MEM;
    }

    uint64_t tr_bytes = use_pool ? alloc_aligned : logical_bytes;
    m2a_status_t st = dev->tr_ops->bo_alloc(dev->tr_ctx, tr_bytes, flags, bo);
    if (st == M2A_ERR_NO_MEM) {
        uint32_t freed = m2a_bo_pool_drain_deferred(dev, true) + m2a_bo_pool_evict(dev, 0u);
        if (freed > 0u) {
            memset(bo, 0, sizeof(*bo));
            st = dev->tr_ops->bo_alloc(dev->tr_ctx, tr_bytes, flags, bo);
        }
    }
    if (st != M2A_OK) {
        M2A_FREE_NULL(bo);
        return st;
    }

    bo->logical_size = logical_bytes;
    if (bo->alloc_size < alloc_aligned) {
        bo->alloc_size = alloc_aligned;
    }
    bo->flags = flags;
    bo->prot_flags = bo_flags_to_prot(flags);
    bo->pool_owned = use_pool;
    bo->owner_dev = dev;
    atomic_init(&bo->refcnt, 1u);

    uint64_t vma_align = m2a_max_u64(M2A_GPU_PAGE_SIZE, dev->caps.host_page_size);
    if ((flags & M2A_BO_SHADER) && vma_align < M2A_SHADER_ALIGN) {
        vma_align = M2A_SHADER_ALIGN;
    }
    st = map_bo_vma_with_recovery(dev, bo, vma_align);
    if (st != M2A_OK) {
        return cleanup_unmapped_bo(dev, bo, st);
    }

    *out_bo = bo;
    return M2A_OK;
}

m2a_status_t m2a_bo_import_host(struct m2a_device *dev, void *host_addr, uint64_t logical_bytes,
                                uint32_t flags, struct m2a_bo **out_bo) {
    if (!dev || !host_addr || logical_bytes == 0u || !out_bo) {
        return M2A_ERR_INVALID_ARG;
    }
    if (!(dev->caps.cap_flags & M2A_CAP_HOST_IMPORT) || !dev->tr_ops->bo_import_host) {
        return M2A_ERR_UNSUPPORTED;
    }

    uint64_t alloc_aligned = 0u;
    if (!m2a_align_up_u64(logical_bytes, dev->caps.host_page_size, &alloc_aligned)) {
        return M2A_ERR_OVERFLOW;
    }

    struct m2a_bo *bo = (struct m2a_bo *)calloc(1u, sizeof(*bo));
    if (!bo) {
        return M2A_ERR_NO_MEM;
    }

    uint32_t imp_flags = flags | M2A_BO_HOST_IMPORTED;
    m2a_status_t st = dev->tr_ops->bo_import_host(dev->tr_ctx, host_addr, logical_bytes, imp_flags, bo);
    if (st == M2A_ERR_NO_MEM) {
        uint32_t freed = m2a_bo_pool_drain_deferred(dev, true) + m2a_bo_pool_evict(dev, 0u);
        if (freed > 0u) {
            memset(bo, 0, sizeof(*bo));
            st = dev->tr_ops->bo_import_host(dev->tr_ctx, host_addr, logical_bytes, imp_flags, bo);
        }
    }
    if (st != M2A_OK) {
        M2A_FREE_NULL(bo);
        return st;
    }

    bo->logical_size = logical_bytes;
    if (bo->alloc_size < alloc_aligned) {
        bo->alloc_size = alloc_aligned;
    }
    bo->flags = imp_flags | (bo->flags & M2A_BO_IMMUTABLE_RO);
    bo->prot_flags = bo_flags_to_prot(imp_flags);
    bo->pool_owned = false; /* Imported host surfaces are never pooled */
    bo->owner_dev = dev;
    atomic_init(&bo->refcnt, 1u);

    uint64_t vma_align = m2a_max_u64(M2A_GPU_PAGE_SIZE, dev->caps.host_page_size);
    st = map_bo_vma_with_recovery(dev, bo, vma_align);
    if (st != M2A_OK) {
        return cleanup_unmapped_bo(dev, bo, st);
    }

    *out_bo = bo;
    return M2A_OK;
}

m2a_status_t m2a_bo_wrap_imported_handle(struct m2a_device *dev, uint64_t handle,
                                         uint64_t logical_bytes, uint32_t flags,
                                         struct m2a_bo **out_bo) {
    if (!dev || handle == 0u || logical_bytes == 0u || !out_bo) {
        return M2A_ERR_INVALID_ARG;
    }
    uint64_t alloc_aligned = 0u;
    if (!m2a_align_up_u64(logical_bytes, dev->caps.host_page_size, &alloc_aligned)) {
        return M2A_ERR_OVERFLOW;
    }
    struct m2a_bo *bo = (struct m2a_bo *)calloc(1u, sizeof(*bo));
    if (!bo) {
        return M2A_ERR_NO_MEM;
    }
    uint32_t wrap_flags = (flags & ~(uint32_t)M2A_BO_HOST_IMPORTED) | M2A_BO_EXPLICIT_SYNC;
    bo->handle = handle;
    bo->logical_size = logical_bytes;
    bo->alloc_size = alloc_aligned;
    bo->flags = wrap_flags;
    bo->prot_flags = bo_flags_to_prot(wrap_flags);
    bo->pool_owned = false;
    bo->owner_dev = dev;
    atomic_init(&bo->refcnt, 1u);

    uint64_t vma_align = m2a_max_u64(M2A_GPU_PAGE_SIZE, dev->caps.host_page_size);
    m2a_status_t st = map_bo_vma_with_recovery(dev, bo, vma_align);
    if (st != M2A_OK) {
        return cleanup_unmapped_bo(dev, bo, st);
    }
    *out_bo = bo;
    return M2A_OK;
}

struct m2a_bo *m2a_bo_retain(struct m2a_bo *bo) {
    if (!bo) {
        return NULL;
    }
    atomic_fetch_add_explicit(&bo->refcnt, 1u, memory_order_relaxed);
    return bo;
}

void m2a_bo_release(struct m2a_bo *bo) {
    if (!bo) {
        return;
    }
    uint32_t prev = (uint32_t)atomic_fetch_sub_explicit(&bo->refcnt, 1u, memory_order_acq_rel);
    if (prev != 1u) {
        return;
    }

    struct m2a_device *dev = bo->owner_dev;
    if (!dev) {
        M2A_FREE_NULL(bo);
        return;
    }

    if (bo->pool_owned && !(bo->flags & M2A_BO_HOST_IMPORTED)) {
        struct m2a_bo *evict_list = NULL;
        pthread_mutex_lock(&dev->bo_pool.lock);
        uint32_t inflight = (uint32_t)atomic_load_explicit(&dev->total_in_flight, memory_order_acquire);
        bool defer_evict = (inflight > 0u &&
                            dev->bo_pool.deferred_bytes < M2A_BO_DEFERRED_MAX_BYTES &&
                            dev->bo_pool.deferred_count < M2A_BO_DEFERRED_MAX_COUNT);
        pool_push_locked(&dev->bo_pool, bo);
        /* Pressure eviction while pool exceeds max_bytes or max pooled BO count (global LRU). */
        while (dev->bo_pool.pooled_bytes > dev->bo_pool.max_bytes ||
               dev->bo_pool.pooled_count > M2A_BO_POOL_MAX_COUNT) {
            struct m2a_bo *victim = NULL;
            for (uint32_t b = 0u; b < M2A_BO_POOL_BUCKETS; b++) {
                for (struct m2a_bo *c = dev->bo_pool.heads[b]; c; c = c->pool_next) {
                    if (m2a_bo_is_retired(dev, c)) {
                        if (!victim || c->pool_lru_seq < victim->pool_lru_seq) {
                            victim = c;
                        }
                        break;
                    }
                }
            }
            if (!victim) {
                break;
            }
            pool_unlink_locked(&dev->bo_pool, victim);
            dev->bo_pool.evict_count++;
            if (defer_evict) {
                deferred_push_locked(&dev->bo_pool, victim);
                if (dev->bo_pool.deferred_bytes >= M2A_BO_DEFERRED_MAX_BYTES ||
                    dev->bo_pool.deferred_count >= M2A_BO_DEFERRED_MAX_COUNT) {
                    defer_evict = false;
                }
            } else {
                victim->pool_next = evict_list;
                evict_list = victim;
            }
        }
        bool can_stop = (dev->bo_pool.deferred_bytes < M2A_BO_DEFERRED_MAX_BYTES &&
                         dev->bo_pool.deferred_count < M2A_BO_DEFERRED_MAX_COUNT);
        pthread_mutex_unlock(&dev->bo_pool.lock);

        (void)destroy_or_defer_list(dev, evict_list, can_stop);
        return;
    }

    {
        bool retired = m2a_bo_is_retired(dev, bo);
        uint32_t inflight = (uint32_t)atomic_load_explicit(&dev->total_in_flight, memory_order_acquire);
        if (!retired || inflight > 0u || m2a_pool_is_animating(dev)) {
            pthread_mutex_lock(&dev->bo_pool.lock);
            bool can_defer = !retired ||
                             (dev->bo_pool.deferred_bytes < M2A_BO_DEFERRED_MAX_BYTES &&
                              dev->bo_pool.deferred_count < M2A_BO_DEFERRED_MAX_COUNT);
            if (can_defer) {
                deferred_push_locked(&dev->bo_pool, bo);
                pthread_mutex_unlock(&dev->bo_pool.lock);
                return;
            }
            pthread_mutex_unlock(&dev->bo_pool.lock);
        }
    }

    (void)destroy_or_defer_list(dev, bo, false);
}

void *m2a_bo_cpu_map(struct m2a_bo *bo) {
    if (!bo || !bo->owner_dev) {
        return NULL;
    }
    if (atomic_load_explicit(&bo->cpu_mapped_fast, memory_order_acquire)) {
        return bo->cpu_ptr;
    }
    struct m2a_device *dev = bo->owner_dev;
    pthread_mutex_lock(&dev->cpu_map_lock);
    if (bo->cpu_mapped) {
        void *cached = bo->cpu_ptr;
        atomic_store_explicit(&bo->cpu_mapped_fast, true, memory_order_release);
        pthread_mutex_unlock(&dev->cpu_map_lock);
        return cached;
    }
    if (!dev->tr_ops->bo_cpu_map) {
        pthread_mutex_unlock(&dev->cpu_map_lock);
        return NULL;
    }
    void *ptr = dev->tr_ops->bo_cpu_map(dev->tr_ctx, bo);
    if (ptr) {
        bo->cpu_ptr = ptr;
        bo->cpu_mapped = true;
        atomic_store_explicit(&bo->cpu_mapped_fast, true, memory_order_release);
    }
    pthread_mutex_unlock(&dev->cpu_map_lock);
    return ptr;
}

void m2a_bo_cpu_unmap(struct m2a_bo *bo) {
    if (!bo || !bo->owner_dev) {
        return;
    }
    struct m2a_device *dev = bo->owner_dev;
    pthread_mutex_lock(&dev->cpu_map_lock);
    if (!bo->cpu_mapped) {
        atomic_store_explicit(&bo->cpu_mapped_fast, false, memory_order_release);
        pthread_mutex_unlock(&dev->cpu_map_lock);
        return;
    }
    atomic_store_explicit(&bo->cpu_mapped_fast, false, memory_order_release);
    if (dev->tr_ops->bo_cpu_unmap) {
        dev->tr_ops->bo_cpu_unmap(dev->tr_ctx, bo);
    }
    bo->cpu_mapped = false;
    bo->cpu_ptr = NULL;
    pthread_mutex_unlock(&dev->cpu_map_lock);
}

void m2a_bo_sync_cache(struct m2a_bo *bo, uint64_t offset, uint64_t bytes, uint32_t dir) {
    if (!bo || !bo->owner_dev) {
        return;
    }
    if ((bo->owner_dev->caps.cap_flags & M2A_CAP_IO_COHERENT) != 0u &&
        (bo->flags & M2A_BO_HOST_IMPORTED) == 0u) {
        return;
    }
    if (!m2a_range_in_bounds(0u, bo->alloc_size, offset, bytes)) {
        return;
    }
    if (bo->owner_dev->tr_ops->bo_sync_cache) {
        bo->owner_dev->tr_ops->bo_sync_cache(bo->owner_dev->tr_ctx, bo, offset, bytes, dir);
    }
}

uint32_t m2a_bo_pool_evict_ex(struct m2a_device *dev, uint64_t target_free_bytes, bool stop_if_busy) {
    if (!dev) {
        return 0u;
    }
    uint64_t freed = 0u;
    uint32_t evict_cnt = 0u;
    struct m2a_bo *evict_list = NULL;

    pthread_mutex_lock(&dev->bo_pool.lock);
    bool busy = stop_if_busy &&
                (atomic_load_explicit(&dev->total_in_flight, memory_order_acquire) > 0u);
    uint64_t soft_def_bytes = (M2A_BO_DEFERRED_MAX_BYTES * 3ULL) / 4ULL;
    uint32_t soft_def_count = (M2A_BO_DEFERRED_MAX_COUNT * 3u) / 4u;
    for (int32_t b = (int32_t)M2A_BO_POOL_BUCKETS - 1; b >= 0; b--) {
        struct m2a_bo *c = dev->bo_pool.heads[b];
        while (c) {
            struct m2a_bo *next = c->pool_next;
            if (busy &&
                (dev->bo_pool.deferred_bytes + freed >= soft_def_bytes ||
                 dev->bo_pool.deferred_count + evict_cnt >= soft_def_count)) {
                break;
            }
            if (m2a_bo_is_retired(dev, c)) {
                uint64_t sz = c->alloc_size;
                pool_unlink_locked(&dev->bo_pool, c);
                dev->bo_pool.evict_count++;
                c->pool_next = evict_list;
                evict_list = c;
                freed += sz;
                evict_cnt++;
                if (target_free_bytes > 0u && freed >= target_free_bytes) {
                    break;
                }
            }
            c = next;
        }
        if ((target_free_bytes > 0u && freed >= target_free_bytes) ||
            (busy &&
             (dev->bo_pool.deferred_bytes + freed >= soft_def_bytes ||
              dev->bo_pool.deferred_count + evict_cnt >= soft_def_count))) {
            break;
        }
    }
    pthread_mutex_unlock(&dev->bo_pool.lock);

    return destroy_or_defer_list(dev, evict_list, stop_if_busy);
}

uint32_t m2a_bo_pool_evict(struct m2a_device *dev, uint64_t target_free_bytes) {
    return m2a_bo_pool_evict_ex(dev, target_free_bytes, false);
}

void m2a_bo_pool_get_stats(struct m2a_device *dev, struct m2a_bo_pool_stats *out) {
    if (!dev || !out) {
        return;
    }
    pthread_mutex_lock(&dev->bo_pool.lock);
    out->pooled_bytes = dev->bo_pool.pooled_bytes;
    out->pooled_count = dev->bo_pool.pooled_count;
    out->hit_count = dev->bo_pool.hit_count;
    out->miss_count = dev->bo_pool.miss_count;
    out->evict_count = dev->bo_pool.evict_count;
    pthread_mutex_unlock(&dev->bo_pool.lock);
}
