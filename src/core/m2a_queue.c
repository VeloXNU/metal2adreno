#include "m2a_internal.h"

#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

struct deferred_heap_free {
    struct m2a_desc_heap *heap;
    uint64_t              resource_id;
};

struct ubo_stage_entry {
    struct m2a_bo *src_bo;
    uint64_t       src_offset;
    struct m2a_bo *dst_bo;
    uint64_t       dst_offset;
    uint64_t       copy_bytes;
    uint64_t       aligned_bytes;
};

struct transient_slab_rec {
    struct m2a_bo *bo;
    uint64_t       used_bytes;
};

struct m2a_cmdbuf {
    struct m2a_device          *dev;
    struct m2a_queue           *queue;
    struct m2a_arena            arena;
    struct m2a_flush_state      flush_state;

    struct m2a_bo             **cs_bos;
    struct m2a_ib              *ibs;
    uint32_t                    ib_count;
    uint32_t                    ib_cap;

    struct m2a_bo             **bo_refs;
    struct m2a_bo              *bo_cache[64];
    uint32_t                    bo_ref_count;
    uint32_t                    bo_ref_cap;

    struct m2a_residency_set  **residencies;
    uint32_t                    residency_count;
    uint32_t                    residency_cap;

    struct m2a_desc_heap      **desc_heaps;
    uint32_t                    desc_heap_count;
    uint32_t                    desc_heap_cap;

    struct deferred_heap_free  *deferred_slots;
    uint32_t                    deferred_slot_count;
    uint32_t                    deferred_slot_cap;

    struct ubo_stage_entry     *ubo_stages;
    uint32_t                    ubo_stage_count;
    uint32_t                    ubo_stage_cap;
    struct m2a_bo              *ubo_stage_bo;
    uint64_t                    ubo_stage_cursor;

    struct transient_slab_rec  *transient_slabs;
    uint32_t                    transient_slab_count;
    uint32_t                    transient_slab_cap;
    uint32_t                    transient_desc_idx;
    uint32_t                    transient_data_idx;

    struct m2a_sync_point      *waits;
    uint32_t                    wait_count;
    uint32_t                    wait_cap;

    struct m2a_sync_point      *signals;
    uint32_t                    signal_count;
    uint32_t                    signal_cap;

    m2a_completion_fn           completion_fn;
    void                       *completion_ctx;
    m2a_cb_pre_commit_fn        pre_commit_fn;
    void                       *pre_commit_ctx;

    uint64_t                    epoch;
    uint64_t                    hw_fence;
    uint64_t                    commit_seq;
    m2a_status_t                exec_status;
    bool                        committed;
    bool                        completed;
    atomic_uint_fast32_t        refcnt;

    pthread_mutex_t             done_lock;
    pthread_cond_t              done_cond;
    struct m2a_cmdbuf          *retire_next;
};

static void cb_cleanup_resources(struct m2a_cmdbuf *cb) {
    memset(cb->bo_cache, 0, sizeof(cb->bo_cache));
    for (uint32_t i = 0u; i < cb->bo_ref_count; i++) {
        m2a_bo_release(cb->bo_refs[i]);
    }
    cb->bo_ref_count = 0u;
    M2A_FREE_NULL(cb->bo_refs);

    for (uint32_t i = 0u; i < cb->ib_count; i++) {
        m2a_bo_release(cb->cs_bos[i]);
    }
    cb->ib_count = 0u;
    M2A_FREE_NULL(cb->cs_bos);
    M2A_FREE_NULL(cb->ibs);

    for (uint32_t i = 0u; i < cb->residency_count; i++) {
        m2a_residency_set_release(cb->residencies[i]);
    }
    cb->residency_count = 0u;
    M2A_FREE_NULL(cb->residencies);

    for (uint32_t i = 0u; i < cb->desc_heap_count; i++) {
        m2a_desc_heap_reclaim_retired(cb->desc_heaps[i]);
    }
    cb->desc_heap_count = 0u;
    M2A_FREE_NULL(cb->desc_heaps);

    for (uint32_t i = 0u; i < cb->ubo_stage_count; i++) {
        m2a_bo_release(cb->ubo_stages[i].src_bo);
        m2a_bo_release(cb->ubo_stages[i].dst_bo);
    }
    cb->ubo_stage_count = 0u;
    cb->ubo_stage_cap = 0u;
    M2A_FREE_NULL(cb->ubo_stages);
    if (cb->ubo_stage_bo) {
        m2a_bo_release(cb->ubo_stage_bo);
        cb->ubo_stage_bo = NULL;
    }
    cb->ubo_stage_cursor = 0ULL;

    for (uint32_t i = 0u; i < cb->transient_slab_count; i++) {
        m2a_bo_release(cb->transient_slabs[i].bo);
    }
    cb->transient_slab_count = 0u;
    cb->transient_slab_cap = 0u;
    cb->transient_desc_idx = UINT32_MAX;
    cb->transient_data_idx = UINT32_MAX;
    M2A_FREE_NULL(cb->transient_slabs);

    cb->deferred_slot_count = 0u;
    M2A_FREE_NULL(cb->deferred_slots);
    M2A_FREE_NULL(cb->waits);
    M2A_FREE_NULL(cb->signals);

    /* Reset and ASan-poison arena, returning blocks to device freelist */
    m2a_arena_release(&cb->arena, cb->dev ? cb->dev->arena_fl : NULL);
}

static void cb_destroy_final(struct m2a_cmdbuf *cb) {
    if (!cb) {
        return;
    }
    cb_cleanup_resources(cb);
    pthread_cond_destroy(&cb->done_cond);
    pthread_mutex_destroy(&cb->done_lock);
    M2A_FREE_NULL(cb);
}

static void *retire_worker_thread(void *arg) {
    struct m2a_device *dev = (struct m2a_device *)arg;
#ifdef __APPLE__
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif

    for (;;) {
        pthread_mutex_lock(&dev->retire_lock);
        while (!dev->retire_stop && dev->retire_head == NULL) {
            pthread_cond_wait(&dev->retire_cond, &dev->retire_lock);
        }
        if (dev->retire_stop && dev->retire_head == NULL) {
            pthread_mutex_unlock(&dev->retire_lock);
            break;
        }
        struct m2a_cmdbuf *cb = dev->retire_head;
        dev->retire_head = cb->retire_next;
        if (!dev->retire_head) {
            dev->retire_tail = NULL;
        }
        cb->retire_next = NULL;
        pthread_mutex_unlock(&dev->retire_lock);

        /* Wait for hardware fence on this CB's queue */
        m2a_status_t wst = dev->tr_ops->wait_fence(dev->tr_ctx, cb->queue->qid,
                                                   cb->hw_fence, UINT64_MAX);
        if (wst != M2A_OK && cb->exec_status == M2A_OK) {
            cb->exec_status = wst;
        }

        /* STRICT RETIRE ORDER (prevents callback self-deadlock & ObjC leaks):
         * 1) Advance device->retired_epoch[qslot] = cb->epoch
         * 2) Process delayed Global Heap slots & release BO/residency refs
         * 3) Reset/ASan-poison cb->arena & release CS BOs back to BO pool */
        uint32_t qslot = cb->queue->qslot;
        atomic_store_explicit(&dev->retired_epoch[qslot], cb->epoch, memory_order_release);

        for (uint32_t i = 0u; i < cb->deferred_slot_count; i++) {
            (void)m2a_desc_heap_free_slot_at_epoch(cb->deferred_slots[i].heap,
                                                   cb->deferred_slots[i].resource_id,
                                                   cb->epoch);
            (void)m2a_desc_heap_reclaim_retired(cb->deferred_slots[i].heap);
        }

        m2a_completion_fn fn = cb->completion_fn;
        struct m2a_completion_event ev;
        ev.commit_seq = cb->commit_seq;
        ev.epoch = cb->epoch;
        ev.qslot = qslot;
        ev.status = cb->exec_status;
        ev.user_ctx = cb->completion_ctx;

        cb_cleanup_resources(cb);

        atomic_fetch_sub_explicit(&cb->queue->in_flight_count, 1u, memory_order_release);
        uint32_t prev_tot = (uint32_t)atomic_fetch_sub_explicit(&dev->total_in_flight, 1u, memory_order_acq_rel);

        /* 4) Wake threads blocked on waitUntilCompleted */
        pthread_mutex_lock(&cb->done_lock);
        cb->completed = true;
        pthread_cond_broadcast(&cb->done_cond);
        pthread_mutex_unlock(&cb->done_lock);

        /* 5) Fire lightweight C completion callback payload (outside all locks) */
        if (fn) {
            fn(&ev);
        }

        (void)prev_tot;
        (void)m2a_bo_pool_drain_deferred(dev, false);

        /* Release retire worker's reference to CB */
        m2a_cmdbuf_release(cb);

        /* Notify device_wait_idle if queue drained */
        pthread_mutex_lock(&dev->retire_lock);
        if (dev->retire_head == NULL) {
            pthread_cond_broadcast(&dev->retire_idle_cond);
        }
        pthread_mutex_unlock(&dev->retire_lock);
    }

    return NULL;
}

m2a_status_t m2a_retire_worker_start(struct m2a_device *dev) {
    if (pthread_mutex_init(&dev->retire_lock, NULL) != 0) {
        return M2A_ERR_NO_MEM;
    }
    if (pthread_cond_init(&dev->retire_cond, NULL) != 0) {
        pthread_mutex_destroy(&dev->retire_lock);
        return M2A_ERR_NO_MEM;
    }
    if (pthread_cond_init(&dev->retire_idle_cond, NULL) != 0) {
        pthread_cond_destroy(&dev->retire_cond);
        pthread_mutex_destroy(&dev->retire_lock);
        return M2A_ERR_NO_MEM;
    }
    dev->retire_stop = false;
    if (pthread_create(&dev->retire_thread, NULL, retire_worker_thread, dev) != 0) {
        pthread_cond_destroy(&dev->retire_idle_cond);
        pthread_cond_destroy(&dev->retire_cond);
        pthread_mutex_destroy(&dev->retire_lock);
        return M2A_ERR_NO_MEM;
    }
    dev->retire_running = true;
    return M2A_OK;
}

void m2a_retire_worker_stop(struct m2a_device *dev) {
    if (!dev || !dev->retire_running) {
        return;
    }
    pthread_mutex_lock(&dev->retire_lock);
    dev->retire_stop = true;
    pthread_cond_broadcast(&dev->retire_cond);
    pthread_mutex_unlock(&dev->retire_lock);

    pthread_join(dev->retire_thread, NULL);
    dev->retire_running = false;

    pthread_cond_destroy(&dev->retire_idle_cond);
    pthread_cond_destroy(&dev->retire_cond);
    pthread_mutex_destroy(&dev->retire_lock);
}

void m2a_retire_enqueue(struct m2a_device *dev, struct m2a_cmdbuf *cb) {
    pthread_mutex_lock(&dev->retire_lock);
    cb->retire_next = NULL;
    if (dev->retire_tail) {
        dev->retire_tail->retire_next = cb;
    } else {
        dev->retire_head = cb;
    }
    dev->retire_tail = cb;
    pthread_cond_signal(&dev->retire_cond);
    pthread_mutex_unlock(&dev->retire_lock);
}

m2a_status_t m2a_queue_create(struct m2a_device *dev, uint32_t priority, struct m2a_queue **out_q) {
    if (!dev || !out_q) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_queue *q = (struct m2a_queue *)calloc(1u, sizeof(*q));
    if (!q) {
        return M2A_ERR_NO_MEM;
    }
    if (pthread_mutex_init(&q->submit_lock, NULL) != 0) {
        M2A_FREE_NULL(q);
        return M2A_ERR_NO_MEM;
    }

    uint32_t tr_slot = 0u;
    uint64_t tr_qid = 0u;
    m2a_status_t st = dev->tr_ops->queue_create(dev->tr_ctx, priority, &tr_slot, &tr_qid);
    if (st != M2A_OK) {
        pthread_mutex_destroy(&q->submit_lock);
        M2A_FREE_NULL(q);
        return st;
    }

    pthread_mutex_lock(&dev->queue_lock);
    uint32_t chosen_slot = M2A_MAX_QUEUES;
    if (tr_slot < M2A_MAX_QUEUES && !(dev->qslot_used_mask & (1u << tr_slot))) {
        chosen_slot = tr_slot;
    } else {
        for (uint32_t i = 0u; i < M2A_MAX_QUEUES; i++) {
            if (!(dev->qslot_used_mask & (1u << i))) {
                chosen_slot = i;
                break;
            }
        }
    }
    if (chosen_slot >= M2A_MAX_QUEUES) {
        pthread_mutex_unlock(&dev->queue_lock);
        dev->tr_ops->queue_destroy(dev->tr_ctx, tr_slot, tr_qid);
        pthread_mutex_destroy(&q->submit_lock);
        M2A_FREE_NULL(q);
        return M2A_ERR_NO_MEM;
    }

    dev->qslot_used_mask |= (1u << chosen_slot);
    dev->queues[chosen_slot] = q;
    /* CRITICAL INVARIANT (ADR-004): NEVER reset dev->retired_epoch[chosen_slot] here! */
    pthread_mutex_unlock(&dev->queue_lock);

    q->dev = dev;
    q->qslot = chosen_slot;
    q->qid = tr_qid;
    q->priority = priority;
    atomic_init(&q->last_submitted_epoch, 0u);
    atomic_init(&q->in_flight_count, 0u);

    *out_q = q;
    return M2A_OK;
}

m2a_status_t m2a_queue_wait_idle(struct m2a_queue *q) {
    if (!q || !q->dev) {
        return M2A_ERR_INVALID_ARG;
    }
    struct m2a_device *dev = q->dev;
    uint64_t target = atomic_load_explicit(&q->last_submitted_epoch, memory_order_acquire);

    /* Wait until retire_worker has processed all submissions on this queue */
    while (atomic_load_explicit(&q->in_flight_count, memory_order_acquire) > 0u ||
           atomic_load_explicit(&dev->retired_epoch[q->qslot], memory_order_acquire) < target) {
        pthread_mutex_lock(&dev->retire_lock);
        if (atomic_load_explicit(&q->in_flight_count, memory_order_acquire) > 0u) {
            pthread_cond_wait(&dev->retire_idle_cond, &dev->retire_lock);
        }
        pthread_mutex_unlock(&dev->retire_lock);
    }
    return M2A_OK;
}

void m2a_queue_destroy(struct m2a_queue *q) {
    if (!q) {
        return;
    }
    struct m2a_device *dev = q->dev;
    (void)m2a_queue_wait_idle(q);

    pthread_mutex_lock(&dev->queue_lock);
    if (q->qslot < M2A_MAX_QUEUES && dev->queues[q->qslot] == q) {
        dev->queues[q->qslot] = NULL;
        dev->qslot_used_mask &= ~(1u << q->qslot);
    }
    pthread_mutex_unlock(&dev->queue_lock);

    dev->tr_ops->queue_destroy(dev->tr_ctx, q->qslot, q->qid);
    pthread_mutex_destroy(&q->submit_lock);
    M2A_FREE_NULL(q);
}

uint32_t m2a_queue_slot(const struct m2a_queue *q) {
    return q ? q->qslot : 0u;
}

uint64_t m2a_queue_id(const struct m2a_queue *q) {
    return q ? q->qid : 0u;
}

m2a_status_t m2a_cmdbuf_begin(struct m2a_queue *q, struct m2a_cmdbuf **out_cb) {
    if (!q || !q->dev || !out_cb) {
        return M2A_ERR_INVALID_ARG;
    }
    struct m2a_cmdbuf *cb = (struct m2a_cmdbuf *)calloc(1u, sizeof(*cb));
    if (!cb) {
        return M2A_ERR_NO_MEM;
    }
    if (pthread_mutex_init(&cb->done_lock, NULL) != 0) {
        M2A_FREE_NULL(cb);
        return M2A_ERR_NO_MEM;
    }
    if (pthread_cond_init(&cb->done_cond, NULL) != 0) {
        pthread_mutex_destroy(&cb->done_lock);
        M2A_FREE_NULL(cb);
        return M2A_ERR_NO_MEM;
    }

    cb->dev = q->dev;
    cb->queue = q;
    cb->transient_desc_idx = UINT32_MAX;
    cb->transient_data_idx = UINT32_MAX;
    m2a_arena_acquire(&cb->arena, q->dev->arena_fl);
    m2a_flush_state_init(&cb->flush_state, &cb->arena);
    atomic_init(&cb->refcnt, 1u);

    *out_cb = cb;
    return M2A_OK;
}

struct m2a_device *m2a_cmdbuf_device(struct m2a_cmdbuf *cb) {
    return cb ? cb->dev : NULL;
}

struct m2a_arena *m2a_cmdbuf_arena(struct m2a_cmdbuf *cb) {
    return cb ? &cb->arena : NULL;
}

struct m2a_flush_state *m2a_cmdbuf_flush_state(struct m2a_cmdbuf *cb) {
    return cb ? &cb->flush_state : NULL;
}

uint32_t m2a_cmdbuf_ib_count(const struct m2a_cmdbuf *cb) {
    return cb ? cb->ib_count : 0u;
}

uint32_t m2a_cmdbuf_total_dwords(const struct m2a_cmdbuf *cb) {
    if (!cb) {
        return 0u;
    }
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < cb->ib_count; i++) {
        total += cb->ibs[i].dwords;
    }
    return total;
}

m2a_status_t m2a_cmdbuf_add_ib(struct m2a_cmdbuf *cb, struct m2a_bo *cs_bo, uint32_t dwords) {
    if (!cb || !cs_bo || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    /* Gen7 Rule #3: Strictly filter 0-byte / 0-dword IBs before submission */
    if (dwords == 0u) {
        return M2A_OK;
    }
    uint64_t bytes = (uint64_t)dwords * 4u;
    if (bytes > cs_bo->logical_size) {
        return M2A_ERR_BOUNDS;
    }

    if (cb->ib_count == cb->ib_cap) {
        uint32_t nc = cb->ib_cap ? cb->ib_cap * 2u : 8u;
        struct m2a_bo **nb = (struct m2a_bo **)realloc(cb->cs_bos, nc * sizeof(*nb));
        if (!nb) {
            return M2A_ERR_NO_MEM;
        }
        cb->cs_bos = nb;
        struct m2a_ib *ni = (struct m2a_ib *)realloc(cb->ibs, nc * sizeof(*ni));
        if (!ni) {
            return M2A_ERR_NO_MEM;
        }
        cb->ibs = ni;
        cb->ib_cap = nc;
    }

    cb->cs_bos[cb->ib_count] = m2a_bo_retain(cs_bo);
    cb->ibs[cb->ib_count].iova = cs_bo->iova;
    cb->ibs[cb->ib_count].dwords = dwords;
    cb->ibs[cb->ib_count].flags = 0u;
    cb->ib_count++;
    return M2A_OK;
}

bool m2a_cmdbuf_try_append_last_ib(struct m2a_cmdbuf *cb,
                                   const uint32_t *dwords,
                                   uint32_t dw_count) {
    if (!cb || cb->committed || cb->ib_count == 0u || !dwords || dw_count == 0u) {
        return false;
    }
    uint32_t idx = cb->ib_count - 1u;
    struct m2a_bo *bo = cb->cs_bos[idx];
    if (!bo || cb->ibs[idx].iova < bo->iova) {
        return false;
    }
    if (dw_count > UINT32_MAX - cb->ibs[idx].dwords) {
        return false;
    }
    uint64_t off = cb->ibs[idx].iova - bo->iova;
    uint64_t cur_bytes = (uint64_t)cb->ibs[idx].dwords * 4ULL;
    uint64_t add_bytes = (uint64_t)dw_count * 4ULL;
    uint64_t used_end = 0ULL;
    if (!m2a_checked_add_u64(off, cur_bytes, &used_end) ||
        !m2a_checked_add_u64(used_end, add_bytes, &used_end)) {
        return false;
    }
    uint64_t max_bytes = (bo->logical_size > 0ULL && bo->logical_size < bo->alloc_size)
                             ? bo->logical_size
                             : bo->alloc_size;
    if (used_end > max_bytes) {
        return false;
    }
    uint8_t *base = (uint8_t *)m2a_bo_cpu_map(bo);
    if (!base) {
        return false;
    }
    memcpy(base + off + cur_bytes, dwords, (size_t)add_bytes);
    cb->ibs[idx].dwords += dw_count;
    if ((bo->flags & M2A_BO_EXPLICIT_SYNC) != 0u) {
        m2a_bo_sync_cache(bo, off + cur_bytes, add_bytes, M2A_CACHE_CLEAN);
    }
    return true;
}

bool m2a_cmdbuf_ib_info(const struct m2a_cmdbuf *cb, uint32_t idx,
                        uint64_t *out_iova, uint32_t *out_dwords) {
    if (!cb || idx >= cb->ib_count) {
        return false;
    }
    if (out_iova) {
        *out_iova = cb->ibs[idx].iova;
    }
    if (out_dwords) {
        *out_dwords = cb->ibs[idx].dwords;
    }
    return true;
}

m2a_status_t m2a_cmdbuf_attach_bo(struct m2a_cmdbuf *cb, struct m2a_bo *bo) {
    if (!cb || !bo || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    uint32_t h = (uint32_t)(((uintptr_t)bo >> 6) & 63u);
    if (cb->bo_cache[h] == bo) {
        return M2A_OK;
    }
    if (cb->bo_ref_count > 0u && cb->bo_refs[cb->bo_ref_count - 1u] == bo) {
        cb->bo_cache[h] = bo;
        return M2A_OK;
    }
    for (uint32_t i = 0u; i < cb->bo_ref_count; i++) {
        if (cb->bo_refs[i] == bo) {
            cb->bo_cache[h] = bo;
            return M2A_OK;
        }
    }
    if (cb->bo_ref_count == cb->bo_ref_cap) {
        uint32_t nc = cb->bo_ref_cap ? cb->bo_ref_cap * 2u : 16u;
        struct m2a_bo **nb = (struct m2a_bo **)realloc(cb->bo_refs, nc * sizeof(*nb));
        if (!nb) {
            return M2A_ERR_NO_MEM;
        }
        cb->bo_refs = nb;
        cb->bo_ref_cap = nc;
    }
    cb->bo_refs[cb->bo_ref_count++] = m2a_bo_retain(bo);
    cb->bo_cache[h] = bo;
    return M2A_OK;
}

static m2a_status_t ubo_stage_ensure_slab(struct m2a_cmdbuf *cb, uint64_t aligned_len) {
    if (cb->ubo_stage_bo && cb->ubo_stage_cursor + aligned_len <= cb->ubo_stage_bo->logical_size) {
        return M2A_OK;
    }
    uint64_t slab_bytes = (aligned_len > 262144ULL) ? aligned_len : 262144ULL;
    struct m2a_bo *new_slab = NULL;
    m2a_status_t st = m2a_bo_alloc(cb->dev, slab_bytes,
                                   M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                   true, &new_slab);
    if (st != M2A_OK || !new_slab) {
        return (st != M2A_OK) ? st : M2A_ERR_NO_MEM;
    }
    m2a_status_t ast = m2a_cmdbuf_attach_bo(cb, new_slab);
    if (ast != M2A_OK) {
        m2a_bo_release(new_slab);
        return ast;
    }
    if (cb->ubo_stage_bo) {
        m2a_bo_release(cb->ubo_stage_bo);
    }
    cb->ubo_stage_bo = new_slab;
    cb->ubo_stage_cursor = 0ULL;
    return M2A_OK;
}

static void ubo_stage_copy_and_sync(struct m2a_bo *dst_bo, uint64_t dst_offset,
                                    const uint8_t *src_ptr, uint64_t copy_bytes,
                                    uint64_t aligned_bytes) {
    uint8_t *dst = (uint8_t *)m2a_bo_cpu_map(dst_bo);
    if (!dst || !src_ptr) {
        return;
    }
    memcpy(dst + dst_offset, src_ptr, (size_t)copy_bytes);
    if (aligned_bytes > copy_bytes) {
        memset(dst + dst_offset + copy_bytes, 0, (size_t)(aligned_bytes - copy_bytes));
    }
    m2a_bo_sync_cache(dst_bo, dst_offset, aligned_bytes, M2A_CACHE_CLEAN);
}

m2a_status_t m2a_cmdbuf_stage_aligned_ubo(struct m2a_cmdbuf *cb,
                                          struct m2a_bo *src_bo,
                                          uint64_t src_offset,
                                          uint64_t span_bytes,
                                          uint64_t *out_iova,
                                          uint64_t *out_span) {
    if (!src_bo || !out_iova || !out_span) {
        return M2A_ERR_INVALID_ARG;
    }
    uint64_t raw_iova = src_bo->iova + src_offset;
    if ((raw_iova & (M2A_A7XX_UBO_ALIGN_BYTES - 1ULL)) == 0ULL) {
        *out_iova = raw_iova;
        *out_span = span_bytes;
        return M2A_OK;
    }

    uint64_t avail = (src_offset < src_bo->logical_size) ? (src_bo->logical_size - src_offset) : 0ULL;
    uint64_t copy_len = (span_bytes != 0ULL && span_bytes < avail) ? span_bytes : avail;
    if (copy_len > M2A_A7XX_UBO_MAX_STAGE_BYTES) {
        copy_len = M2A_A7XX_UBO_MAX_STAGE_BYTES;
    }
    const uint8_t *src = (const uint8_t *)m2a_bo_cpu_map(src_bo);
    if (!src || copy_len == 0ULL || !cb || !cb->dev || cb->committed) {
        *out_iova = raw_iova;
        *out_span = span_bytes;
        return M2A_OK;
    }

    for (uint32_t i = 0u; i < cb->ubo_stage_count; i++) {
        const struct ubo_stage_entry *e = &cb->ubo_stages[i];
        if (e->src_bo == src_bo && e->src_offset == src_offset && e->copy_bytes >= copy_len) {
            *out_iova = e->dst_bo->iova + e->dst_offset;
            *out_span = copy_len;
            return M2A_OK;
        }
    }

    uint64_t aligned_len =
        (copy_len + (M2A_A7XX_UBO_ALIGN_BYTES - 1ULL)) & ~(M2A_A7XX_UBO_ALIGN_BYTES - 1ULL);
    if (cb->ubo_stage_count == cb->ubo_stage_cap) {
        uint32_t nc = cb->ubo_stage_cap ? cb->ubo_stage_cap * 2u : 16u;
        struct ubo_stage_entry *ne =
            (struct ubo_stage_entry *)realloc(cb->ubo_stages, nc * sizeof(*ne));
        if (!ne) {
            return M2A_ERR_NO_MEM;
        }
        cb->ubo_stages = ne;
        cb->ubo_stage_cap = nc;
    }

    m2a_status_t st = ubo_stage_ensure_slab(cb, aligned_len);
    if (st != M2A_OK) {
        return st;
    }
    if (!m2a_bo_cpu_map(cb->ubo_stage_bo)) {
        return M2A_ERR_IO;
    }

    uint64_t dst_off = cb->ubo_stage_cursor;
    cb->ubo_stage_cursor += aligned_len;
    ubo_stage_copy_and_sync(cb->ubo_stage_bo, dst_off, src + src_offset, copy_len, aligned_len);

    cb->ubo_stages[cb->ubo_stage_count++] = (struct ubo_stage_entry){
        .src_bo = m2a_bo_retain(src_bo),
        .src_offset = src_offset,
        .dst_bo = m2a_bo_retain(cb->ubo_stage_bo),
        .dst_offset = dst_off,
        .copy_bytes = copy_len,
        .aligned_bytes = aligned_len,
    };

    *out_iova = cb->ubo_stage_bo->iova + dst_off;
    *out_span = copy_len;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_alloc_transient(struct m2a_cmdbuf *cb,
                                        uint64_t bytes,
                                        uint64_t align,
                                        uint32_t bo_flags,
                                        struct m2a_bo **out_bo,
                                        uint64_t *out_offset,
                                        void **out_cpu_ptr) {
    if (!cb || !cb->dev || cb->committed || bytes == 0ULL ||
        !out_bo || !out_offset || !out_cpu_ptr) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t eff_align = (align == 0ULL) ? 64ULL : align;
    if (!m2a_is_pow2_u64(eff_align)) {
        return M2A_ERR_INVALID_ARG;
    }
    if (eff_align < 16ULL) {
        eff_align = 16ULL;
    }

    bool is_desc = ((bo_flags & M2A_BO_DESC_HEAP) != 0u);
    uint32_t *active_idx = is_desc ? &cb->transient_desc_idx : &cb->transient_data_idx;

    if (*active_idx < cb->transient_slab_count) {
        struct transient_slab_rec *rec = &cb->transient_slabs[*active_idx];
        uint64_t off = 0ULL;
        uint64_t end = 0ULL;
        if (rec->bo && m2a_align_up_u64(rec->used_bytes, eff_align, &off) &&
            m2a_checked_add_u64(off, bytes, &end) &&
            end <= rec->bo->logical_size) {
            uint8_t *base = (uint8_t *)m2a_bo_cpu_map(rec->bo);
            if (!base) {
                return M2A_ERR_IO;
            }
            rec->used_bytes = end;
            *out_bo = rec->bo;
            *out_offset = off;
            *out_cpu_ptr = base + off;
            return M2A_OK;
        }
    }

    uint64_t aligned_req = 0ULL;
    if (!m2a_align_up_u64(bytes, 64ULL, &aligned_req)) {
        return M2A_ERR_OVERFLOW;
    }
    uint64_t slab_bytes = (aligned_req > 262144ULL) ? aligned_req : 262144ULL;
    uint32_t slab_flags = is_desc
                              ? (M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC)
                              : (M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC);

    if (cb->transient_slab_count == cb->transient_slab_cap) {
        uint32_t nc = cb->transient_slab_cap ? cb->transient_slab_cap * 2u : 4u;
        struct transient_slab_rec *ns =
            (struct transient_slab_rec *)realloc(cb->transient_slabs, nc * sizeof(*ns));
        if (!ns) {
            return M2A_ERR_NO_MEM;
        }
        cb->transient_slabs = ns;
        cb->transient_slab_cap = nc;
    }

    struct m2a_bo *new_slab = NULL;
    m2a_status_t st = m2a_bo_alloc(cb->dev, slab_bytes, slab_flags, true, &new_slab);
    if (st != M2A_OK || !new_slab) {
        return (st != M2A_OK) ? st : M2A_ERR_NO_MEM;
    }
    void *base = m2a_bo_cpu_map(new_slab);
    if (!base) {
        m2a_bo_release(new_slab);
        return M2A_ERR_IO;
    }
    m2a_status_t ast = m2a_cmdbuf_attach_bo(cb, new_slab);
    if (ast != M2A_OK) {
        m2a_bo_release(new_slab);
        return ast;
    }

    uint32_t idx = cb->transient_slab_count++;
    cb->transient_slabs[idx].bo = new_slab;
    cb->transient_slabs[idx].used_bytes = bytes;
    *active_idx = idx;

    *out_bo = new_slab;
    *out_offset = 0ULL;
    *out_cpu_ptr = base;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_use_residency(struct m2a_cmdbuf *cb, struct m2a_residency_set *rs) {
    if (!cb || !rs || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < cb->residency_count; i++) {
        if (cb->residencies[i] == rs) {
            return M2A_OK;
        }
    }
    if (cb->residency_count == cb->residency_cap) {
        uint32_t nc = cb->residency_cap ? cb->residency_cap * 2u : 4u;
        struct m2a_residency_set **nr =
            (struct m2a_residency_set **)realloc(cb->residencies, nc * sizeof(*nr));
        if (!nr) {
            return M2A_ERR_NO_MEM;
        }
        cb->residencies = nr;
        cb->residency_cap = nc;
    }
    cb->residencies[cb->residency_count++] = m2a_residency_set_retain(rs);
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_use_desc_heap(struct m2a_cmdbuf *cb, struct m2a_desc_heap *heap) {
    if (!cb || !heap || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < cb->desc_heap_count; i++) {
        if (cb->desc_heaps[i] == heap) {
            return M2A_OK;
        }
    }
    if (cb->desc_heap_count == cb->desc_heap_cap) {
        uint32_t nc = cb->desc_heap_cap ? cb->desc_heap_cap * 2u : 4u;
        struct m2a_desc_heap **nh =
            (struct m2a_desc_heap **)realloc(cb->desc_heaps, nc * sizeof(*nh));
        if (!nh) {
            return M2A_ERR_NO_MEM;
        }
        cb->desc_heaps = nh;
        cb->desc_heap_cap = nc;
    }
    cb->desc_heaps[cb->desc_heap_count++] = heap;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_defer_heap_slot(struct m2a_cmdbuf *cb, struct m2a_desc_heap *heap,
                                        uint64_t resource_id) {
    if (!cb || !heap || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    if (cb->deferred_slot_count == cb->deferred_slot_cap) {
        uint32_t nc = cb->deferred_slot_cap ? cb->deferred_slot_cap * 2u : 16u;
        struct deferred_heap_free *nd =
            (struct deferred_heap_free *)realloc(cb->deferred_slots, nc * sizeof(*nd));
        if (!nd) {
            return M2A_ERR_NO_MEM;
        }
        cb->deferred_slots = nd;
        cb->deferred_slot_cap = nc;
    }
    cb->deferred_slots[cb->deferred_slot_count].heap = heap;
    cb->deferred_slots[cb->deferred_slot_count].resource_id = resource_id;
    cb->deferred_slot_count++;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_add_wait(struct m2a_cmdbuf *cb, uint64_t sync_id, uint64_t value) {
    if (!cb || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    if (cb->wait_count == cb->wait_cap) {
        uint32_t nc = cb->wait_cap ? cb->wait_cap * 2u : 4u;
        struct m2a_sync_point *nw =
            (struct m2a_sync_point *)realloc(cb->waits, nc * sizeof(*nw));
        if (!nw) {
            return M2A_ERR_NO_MEM;
        }
        cb->waits = nw;
        cb->wait_cap = nc;
    }
    cb->waits[cb->wait_count].sync_id = sync_id;
    cb->waits[cb->wait_count].value = value;
    cb->wait_count++;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_add_signal(struct m2a_cmdbuf *cb, uint64_t sync_id, uint64_t value) {
    if (!cb || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    if (cb->signal_count == cb->signal_cap) {
        uint32_t nc = cb->signal_cap ? cb->signal_cap * 2u : 4u;
        struct m2a_sync_point *ns =
            (struct m2a_sync_point *)realloc(cb->signals, nc * sizeof(*ns));
        if (!ns) {
            return M2A_ERR_NO_MEM;
        }
        cb->signals = ns;
        cb->signal_cap = nc;
    }
    cb->signals[cb->signal_count].sync_id = sync_id;
    cb->signals[cb->signal_count].value = value;
    cb->signal_count++;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_set_completion(struct m2a_cmdbuf *cb, m2a_completion_fn fn, void *user_ctx) {
    if (!cb || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    cb->completion_fn = fn;
    cb->completion_ctx = user_ctx;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_set_pre_commit(struct m2a_cmdbuf *cb, m2a_cb_pre_commit_fn fn, void *user_ctx) {
    if (!cb || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    cb->pre_commit_fn = fn;
    cb->pre_commit_ctx = user_ctx;
    return M2A_OK;
}

static void stamp_and_clean_bo(struct m2a_bo *bo, uint32_t qslot, uint64_t epoch) {
    if (!bo) {
        return;
    }
    bo->last_epoch[qslot] = epoch;
    if ((bo->flags & M2A_BO_EXPLICIT_SYNC) != 0u) {
        return;
    }
    if (bo->flags & (M2A_BO_HOST_IMPORTED | M2A_BO_CPU_CACHED | M2A_BO_DESC_HEAP)) {
        m2a_bo_sync_cache(bo, 0u, bo->alloc_size, M2A_CACHE_CLEAN);
    }
}

static bool coalesce_cmdbuf_ibs(struct m2a_device *dev, struct m2a_cmdbuf *cb,
                                struct m2a_ib *out_ib) {
    if (!dev || !cb || !out_ib || cb->ib_count <= 1u) {
        return false;
    }
    uint64_t total_dwords = 0ULL;
    for (uint32_t i = 0u; i < cb->ib_count; i++) {
        struct m2a_bo *bo = cb->cs_bos[i];
        uint32_t dw = cb->ibs[i].dwords;
        if (!bo || dw == 0u || cb->ibs[i].iova < bo->iova || !m2a_bo_cpu_map(bo)) {
            return false;
        }
        uint64_t off = cb->ibs[i].iova - bo->iova;
        uint64_t len_bytes = (uint64_t)dw * 4ULL;
        if (off + len_bytes < off || off + len_bytes > bo->logical_size) {
            return false;
        }
        total_dwords += (uint64_t)dw;
        if (total_dwords > (uint64_t)UINT32_MAX) {
            return false;
        }
    }
    uint64_t total_bytes = total_dwords * 4ULL;
    if (total_bytes == 0ULL) {
        return false;
    }

    struct m2a_bo *coalesced_bo = NULL;
    if (m2a_bo_alloc(dev, total_bytes,
                     M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                     true, &coalesced_bo) != M2A_OK || !coalesced_bo) {
        return false;
    }
    uint8_t *dst = (uint8_t *)m2a_bo_cpu_map(coalesced_bo);
    if (!dst) {
        m2a_bo_release(coalesced_bo);
        return false;
    }

    uint64_t cursor = 0ULL;
    for (uint32_t i = 0u; i < cb->ib_count; i++) {
        struct m2a_bo *bo = cb->cs_bos[i];
        const uint8_t *src = (const uint8_t *)m2a_bo_cpu_map(bo);
        uint64_t off = cb->ibs[i].iova - bo->iova;
        uint64_t len_bytes = (uint64_t)cb->ibs[i].dwords * 4ULL;
        memcpy(dst + cursor, src + off, (size_t)len_bytes);
        cursor += len_bytes;
    }
    m2a_bo_sync_cache(coalesced_bo, 0ULL, total_bytes, M2A_CACHE_CLEAN);

    if (m2a_cmdbuf_attach_bo(cb, coalesced_bo) != M2A_OK) {
        m2a_bo_release(coalesced_bo);
        return false;
    }
    m2a_bo_release(coalesced_bo);

    out_ib->iova = coalesced_bo->iova;
    out_ib->dwords = (uint32_t)total_dwords;
    out_ib->flags = 0u;
    return true;
}

m2a_status_t m2a_cmdbuf_commit(struct m2a_cmdbuf *cb, uint64_t *out_epoch) {
    if (!cb || !cb->queue || !cb->dev || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_queue *q = cb->queue;
    struct m2a_device *dev = cb->dev;

    if (cb->pre_commit_fn) {
        m2a_cb_pre_commit_fn fn = cb->pre_commit_fn;
        void *pctx = cb->pre_commit_ctx;
        cb->pre_commit_fn = NULL;
        cb->pre_commit_ctx = NULL;
        m2a_status_t pst = fn(cb, pctx);
        if (pst != M2A_OK) {
            return pst;
        }
    }

    /* Refresh any unaligned-UBO bounce slices in case caller updated buffer contents post-encode. */
    for (uint32_t u = 0u; u < cb->ubo_stage_count; u++) {
        const struct ubo_stage_entry *e = &cb->ubo_stages[u];
        const uint8_t *src = (const uint8_t *)m2a_bo_cpu_map(e->src_bo);
        if (src) {
            ubo_stage_copy_and_sync(e->dst_bo, e->dst_offset,
                                    src + e->src_offset, e->copy_bytes, e->aligned_bytes);
        }
    }

    /* Snapshot residency sets into cb->bo_refs before taking submit lock */
    for (uint32_t r = 0u; r < cb->residency_count; r++) {
        struct m2a_bo **rbos = NULL;
        uint32_t rcnt = 0u;
        m2a_status_t rst = m2a_residency_set_snapshot_bos(cb->residencies[r], &rbos, &rcnt);
        if (rst != M2A_OK) {
            return rst;
        }
        for (uint32_t j = 0u; j < rcnt; j++) {
            m2a_status_t ast = m2a_cmdbuf_attach_bo(cb, rbos[j]);
            m2a_bo_release(rbos[j]);
            if (ast != M2A_OK) {
                for (uint32_t k = j + 1u; k < rcnt; k++) {
                    m2a_bo_release(rbos[k]);
                }
                M2A_FREE_NULL(rbos);
                return ast;
            }
        }
        M2A_FREE_NULL(rbos);
    }

    /* Sync global descriptor heaps before submit */
    for (uint32_t h = 0u; h < cb->desc_heap_count; h++) {
        m2a_desc_heap_sync_for_gpu(cb->desc_heaps[h]);
    }

    /* Clean exact written range of transient descriptor & inline-data slabs */
    for (uint32_t t = 0u; t < cb->transient_slab_count; t++) {
        struct m2a_bo *tbo = cb->transient_slabs[t].bo;
        uint64_t used = cb->transient_slabs[t].used_bytes;
        if (tbo && used > 0ULL) {
            uint64_t len = (used + 63ULL) & ~63ULL;
            if (len > tbo->alloc_size) {
                len = tbo->alloc_size;
            }
            m2a_bo_sync_cache(tbo, 0ULL, len, M2A_CACHE_CLEAN);
        }
    }

    /* Coalesce multi-RP primary IBs into one primary IB1 (Turnip cmd->cs parity). */
    const struct m2a_ib *submit_ibs = cb->ibs;
    uint32_t submit_ib_count = cb->ib_count;
    struct m2a_ib coalesced_ib;
    if (cb->ib_count > 1u && coalesce_cmdbuf_ibs(dev, cb, &coalesced_ib)) {
        submit_ibs = &coalesced_ib;
        submit_ib_count = 1u;
    }

    pthread_mutex_lock(&q->submit_lock);

    uint64_t epoch = atomic_fetch_add_explicit(&dev->next_epoch, 1u, memory_order_acq_rel) + 1u;
    uint64_t cseq = atomic_fetch_add_explicit(&dev->commit_seq_gen, 1u, memory_order_acq_rel) + 1u;

    for (uint32_t i = 0u; i < cb->ib_count; i++) {
        struct m2a_bo *csbo = cb->cs_bos[i];
        if (!csbo) {
            continue;
        }
        csbo->last_epoch[q->qslot] = epoch;
        if (!(csbo->flags & M2A_BO_EXPLICIT_SYNC) &&
            (csbo->flags & (M2A_BO_HOST_IMPORTED | M2A_BO_CPU_CACHED | M2A_BO_DESC_HEAP))) {
            uint64_t clean_bytes = ((uint64_t)cb->ibs[i].dwords * 4ULL + 63ULL) & ~63ULL;
            if (clean_bytes > csbo->alloc_size) {
                clean_bytes = csbo->alloc_size;
            }
            if (clean_bytes > 0ULL) {
                uint64_t off = (cb->ibs[i].iova >= csbo->iova &&
                                cb->ibs[i].iova < csbo->iova + csbo->alloc_size)
                                   ? (cb->ibs[i].iova - csbo->iova)
                                   : 0ULL;
                if (off + clean_bytes > csbo->alloc_size) {
                    off = 0ULL;
                    clean_bytes = csbo->alloc_size;
                }
                m2a_bo_sync_cache(csbo, off, clean_bytes, M2A_CACHE_CLEAN);
            }
        }
    }
    for (uint32_t i = 0u; i < cb->bo_ref_count; i++) {
        stamp_and_clean_bo(cb->bo_refs[i], q->qslot, epoch);
    }

    uint64_t hw_fence = 0u;
    m2a_status_t st = dev->tr_ops->submit(dev->tr_ctx, q->qid,
                                          submit_ibs, submit_ib_count,
                                          cb->waits, cb->wait_count,
                                          cb->signals, cb->signal_count,
                                          &hw_fence);
    if (st == M2A_OK && (dev->caps.cap_flags & M2A_CAP_POST_SUBMIT_NOTE) && dev->tr_ops->send_note) {
        uint32_t words[2] = { (uint32_t)(epoch & 0xffffffffu), (uint32_t)(epoch >> 32) };
        dev->tr_ops->send_note(dev->tr_ctx, M2A_NOTE_POST_SUBMIT_ENCODE_DONE, words, 2u);
    }

    cb->epoch = epoch;
    cb->hw_fence = hw_fence;
    cb->commit_seq = cseq;
    cb->exec_status = st;
    cb->committed = true;

    atomic_store_explicit(&q->last_submitted_epoch, epoch, memory_order_release);
    atomic_fetch_add_explicit(&q->in_flight_count, 1u, memory_order_acq_rel);
    atomic_fetch_add_explicit(&dev->total_in_flight, 1u, memory_order_acq_rel);

    /* Retain a reference for retire_worker before enqueueing */
    atomic_fetch_add_explicit(&cb->refcnt, 1u, memory_order_relaxed);
    m2a_retire_enqueue(dev, cb);

    pthread_mutex_unlock(&q->submit_lock);

    if (out_epoch) {
        *out_epoch = epoch;
    }
    return st;
}

m2a_status_t m2a_cmdbuf_wait_completed(struct m2a_cmdbuf *cb, uint64_t timeout_ns) {
    if (!cb || !cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    (void)timeout_ns;
    pthread_mutex_lock(&cb->done_lock);
    while (!cb->completed) {
        pthread_cond_wait(&cb->done_cond, &cb->done_lock);
    }
    m2a_status_t st = cb->exec_status;
    pthread_mutex_unlock(&cb->done_lock);
    return st;
}

void m2a_cmdbuf_release(struct m2a_cmdbuf *cb) {
    if (!cb) {
        return;
    }
    uint32_t prev = (uint32_t)atomic_fetch_sub_explicit(&cb->refcnt, 1u, memory_order_acq_rel);
    if (prev == 1u) {
        cb_destroy_final(cb);
    }
}
