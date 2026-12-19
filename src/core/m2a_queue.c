#include "m2a_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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
    bool           is_chunk;
};

struct transient_slab_rec {
    struct m2a_bo *bo;
    uint8_t       *cpu_base;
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
    struct m2a_bo              *bo_cache[256];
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

    struct m2a_bo              *cs_slab_bo[M2A_CS_SLOT_COUNT];
    uint64_t                    cs_slab_used[M2A_CS_SLOT_COUNT];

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
    uint64_t                    last_submit_ioctl_ns;
    m2a_status_t                exec_status;
    bool                        committed;
    bool                        completed;
    bool                        did_coalesce;
    atomic_uint_fast32_t        refcnt;

    pthread_mutex_t             done_lock;
    pthread_cond_t              done_cond;
    struct m2a_cmdbuf          *retire_next;

    bool                        prof_enabled;
    bool                        prof_sample_rps;
    bool                        prof_started;
    bool                        prof_end_dw_valid;
    bool                        prof_result_valid;
    uint32_t                    prof_end_dw[4];
    struct m2a_bo              *prof_ts_bo;
    uint32_t                    prof_rp_count;
    int32_t                     prof_active_rp_idx;
    uint32_t                    prof_active_rp_start_flushes;
    bool                        prof_g24_valid;
    int32_t                     prof_g24_rp_idx;
    uint32_t                    prof_g24_draws;
    uint32_t                    prof_g24_sbins;
    uint32_t                    prof_g24_ew;
    bool                        prof_g8_valid;
    int32_t                     prof_g8_rp_idx;
    uint32_t                    prof_g8_draws;
    uint32_t                    prof_g8_sbins;
    uint32_t                    prof_g8_ew;
    struct m2a_prof_rp_record   prof_rps[M2A_PROF_MAX_RPS];
    struct m2a_prof_cb_result   prof_result;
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

    for (uint32_t i = 0u; i < M2A_CS_SLOT_COUNT; i++) {
        if (cb->cs_slab_bo[i]) {
            m2a_bo_release(cb->cs_slab_bo[i]);
            cb->cs_slab_bo[i] = NULL;
        }
        cb->cs_slab_used[i] = 0ULL;
    }

    cb->deferred_slot_count = 0u;
    M2A_FREE_NULL(cb->deferred_slots);
    M2A_FREE_NULL(cb->waits);
    M2A_FREE_NULL(cb->signals);

    if (cb->prof_ts_bo) {
        m2a_bo_release(cb->prof_ts_bo);
        cb->prof_ts_bo = NULL;
    }

    /* Reset and ASan-poison arena, returning blocks to device freelist */
    m2a_arena_release(&cb->arena, cb->dev ? cb->dev->arena_fl : NULL);
}

static bool cb_collect_prof_ts(struct m2a_cmdbuf *cb, struct m2a_prof_cb_result *out) {
    if (!cb || !out || !cb->prof_started || !cb->prof_ts_bo || cb->exec_status != M2A_OK) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    uint32_t rpc = cb->prof_rp_count;
    if (rpc > M2A_PROF_MAX_RPS) {
        rpc = M2A_PROF_MAX_RPS;
    }
    uint64_t sync_bytes = cb->prof_sample_rps
                              ? (M2A_PROF_G8_OFFSET + M2A_PROF_G8_TOTAL_BYTES)
                              : 16ULL;
    if (sync_bytes > cb->prof_ts_bo->alloc_size) {
        sync_bytes = cb->prof_ts_bo->alloc_size;
    }
    if ((cb->prof_ts_bo->flags & (M2A_BO_EXPLICIT_SYNC | M2A_BO_CPU_CACHED)) != 0u) {
        m2a_bo_sync_cache(cb->prof_ts_bo, 0ULL, sync_bytes, M2A_CACHE_INVALIDATE);
    }
    const uint64_t *ts = (const uint64_t *)m2a_bo_cpu_map(cb->prof_ts_bo);
    if (!ts) {
        return false;
    }
    uint64_t cb_t0 = ts[0];
    uint64_t cb_t1 = ts[1];
    out->cb_start_tick = cb_t0;
    out->cb_end_tick = cb_t1;
    out->has_cb_ts = (cb_t0 != 0ULL && cb_t1 >= cb_t0);
    out->gpu_hw_us = out->has_cb_ts ? m2a_aon_delta_us(cb_t0, cb_t1) : 0ULL;
    out->sampled_rps = cb->prof_sample_rps;
    out->rp_count = rpc;
    for (uint32_t i = 0u; i < rpc; i++) {
        out->rps[i] = cb->prof_rps[i];
        out->rps[i].start_tick = ts[2u + (size_t)i * 2u];
        out->rps[i].end_tick = ts[2u + (size_t)i * 2u + 1u];
    }
    if (cb->prof_sample_rps && cb->prof_g24_valid &&
        M2A_PROF_G24_OFFSET + 40ULL <= sync_bytes) {
        const uint64_t *g24_ts =
            (const uint64_t *)((const uint8_t *)ts + M2A_PROF_G24_OFFSET);
        uint32_t copy_cnt = (M2A_PROF_G24_OFFSET + 72ULL <= sync_bytes) ? 9u : 5u;
        for (uint32_t i = 0u; i < copy_cnt; i++) {
            out->g24_ticks[i] = g24_ts[i];
        }
        out->g24_valid = true;
        out->g24_is_last_rp =
            (cb->prof_g24_rp_idx >= 0 && (uint32_t)cb->prof_g24_rp_idx + 1u == rpc);
        out->g24_draws = cb->prof_g24_draws;
        out->g24_sbins = cb->prof_g24_sbins;
        out->g24_edge_wfis = cb->prof_g24_ew;
    }
    if (cb->prof_sample_rps && cb->prof_g8_valid &&
        M2A_PROF_G8_OFFSET + 40ULL <= sync_bytes) {
        const uint64_t *g8_ts =
            (const uint64_t *)((const uint8_t *)ts + M2A_PROF_G8_OFFSET);
        uint32_t copy_cnt = (M2A_PROF_G8_OFFSET + 72ULL <= sync_bytes) ? 9u : 5u;
        for (uint32_t i = 0u; i < copy_cnt; i++) {
            out->g8_ticks[i] = g8_ts[i];
        }
        out->g8_valid = true;
        out->g8_is_last_rp =
            (cb->prof_g8_rp_idx >= 0 && (uint32_t)cb->prof_g8_rp_idx + 1u == rpc);
        out->g8_draws = cb->prof_g8_draws;
        out->g8_sbins = cb->prof_g8_sbins;
        out->g8_edge_wfis = cb->prof_g8_ew;
    }
    cb->prof_result = *out;
    cb->prof_result_valid = true;
    return true;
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

        struct m2a_prof_cb_result prof_res;
        bool has_prof = cb_collect_prof_ts(cb, &prof_res);

        m2a_completion_fn fn = cb->completion_fn;
        struct m2a_completion_event ev;
        ev.commit_seq = cb->commit_seq;
        ev.epoch = cb->epoch;
        ev.qslot = qslot;
        ev.status = cb->exec_status;
        ev.user_ctx = cb->completion_ctx;
        ev.prof_ts = has_prof ? &prof_res : NULL;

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
    if (pthread_mutex_init(&q->vsc_lock, NULL) != 0) {
        pthread_mutex_destroy(&q->submit_lock);
        M2A_FREE_NULL(q);
        return M2A_ERR_NO_MEM;
    }

    uint32_t tr_slot = 0u;
    uint64_t tr_qid = 0u;
    m2a_status_t st = dev->tr_ops->queue_create(dev->tr_ctx, priority, &tr_slot, &tr_qid);
    if (st != M2A_OK) {
        pthread_mutex_destroy(&q->vsc_lock);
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
        pthread_mutex_destroy(&q->vsc_lock);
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
        /* Do not defer unmapping retired imports for the animation
         * grace period when the last queue is gone. */
        if (!dev->qslot_used_mask) {
            atomic_store_explicit(&dev->last_submit_ns, 0u, memory_order_relaxed);
        }
    }
    pthread_mutex_unlock(&dev->queue_lock);

    dev->tr_ops->queue_destroy(dev->tr_ctx, q->qslot, q->qid);
    if (q->vsc_bo) {
        m2a_bo_release(q->vsc_bo);
        q->vsc_bo = NULL;
    }
    (void)m2a_bo_pool_drain_deferred(dev, false);
    pthread_mutex_destroy(&q->vsc_lock);
    pthread_mutex_destroy(&q->submit_lock);
    M2A_FREE_NULL(q);
}

uint32_t m2a_queue_slot(const struct m2a_queue *q) {
    return q ? q->qslot : 0u;
}

uint64_t m2a_queue_id(const struct m2a_queue *q) {
    return q ? q->qid : 0u;
}

m2a_status_t m2a_queue_acquire_vsc_bo(struct m2a_queue *q, uint64_t min_bytes,
                                      struct m2a_bo **out_bo) {
    if (!q || !q->dev || min_bytes == 0ULL || !out_bo) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&q->vsc_lock);
    if (!q->vsc_bo || q->vsc_bo->alloc_size < min_bytes) {
        struct m2a_bo *new_bo = NULL;
        m2a_status_t st = m2a_bo_alloc(q->dev, min_bytes, M2A_BO_GPU_READ_WRITE, false, &new_bo);
        if (st != M2A_OK || !new_bo) {
            pthread_mutex_unlock(&q->vsc_lock);
            return (st != M2A_OK) ? st : M2A_ERR_NO_MEM;
        }
        void *cpu = m2a_bo_cpu_map(new_bo);
        if (cpu) {
            memset(cpu, 0, (size_t)new_bo->alloc_size);
            m2a_bo_sync_cache(new_bo, 0ULL, new_bo->alloc_size, M2A_CACHE_CLEAN);
        }
        if (q->vsc_bo) {
            m2a_bo_release(q->vsc_bo);
        }
        q->vsc_bo = new_bo;
    }
    *out_bo = m2a_bo_retain(q->vsc_bo);
    pthread_mutex_unlock(&q->vsc_lock);
    return M2A_OK;
}

struct m2a_queue *m2a_cmdbuf_queue(const struct m2a_cmdbuf *cb) {
    return cb ? cb->queue : NULL;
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
    cb->prof_active_rp_idx = -1;
    cb->prof_g24_rp_idx = -1;
    cb->prof_g8_rp_idx = -1;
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

m2a_status_t m2a_cmdbuf_cs_acquire(struct m2a_cmdbuf *cb,
                                   uint32_t slot,
                                   uint64_t min_bytes,
                                   struct m2a_bo **out_bo,
                                   uint64_t *out_offset,
                                   uint64_t *out_cap_bytes) {
    if (!cb || !cb->dev || cb->committed || slot >= M2A_CS_SLOT_COUNT ||
        min_bytes == 0ULL || !out_bo || !out_offset || !out_cap_bytes) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t align = (slot == M2A_CS_SLOT_PRIMARY) ? 4ULL : 64ULL;
    struct m2a_bo *bo = cb->cs_slab_bo[slot];
    uint64_t off = 0ULL;
    if (bo && m2a_align_up_u64(cb->cs_slab_used[slot], align, &off) &&
        off < bo->logical_size && (bo->logical_size - off) >= min_bytes) {
        *out_bo = m2a_bo_retain(bo);
        *out_offset = off;
        *out_cap_bytes = bo->logical_size - off;
        return M2A_OK;
    }

    uint64_t min_aligned = 0ULL;
    if (!m2a_align_up_u64(min_bytes, 4096ULL, &min_aligned)) {
        return M2A_ERR_OVERFLOW;
    }
    uint64_t slab_bytes = (min_aligned > 262144ULL) ? min_aligned : 262144ULL;
    struct m2a_bo *new_bo = NULL;
    m2a_status_t st = m2a_bo_alloc(cb->dev, slab_bytes,
                                   M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                   true, &new_bo);
    if (st != M2A_OK || !new_bo) {
        return (st != M2A_OK) ? st : M2A_ERR_NO_MEM;
    }
    if (!m2a_bo_cpu_map(new_bo)) {
        m2a_bo_release(new_bo);
        return M2A_ERR_IO;
    }
    m2a_status_t ast = m2a_cmdbuf_attach_bo(cb, new_bo);
    if (ast != M2A_OK) {
        m2a_bo_release(new_bo);
        return ast;
    }

    if (cb->cs_slab_bo[slot]) {
        if (cb->cs_slab_used[slot] > 0ULL) {
            uint64_t len = (cb->cs_slab_used[slot] + 63ULL) & ~63ULL;
            if (len > cb->cs_slab_bo[slot]->alloc_size) {
                len = cb->cs_slab_bo[slot]->alloc_size;
            }
            m2a_bo_sync_cache(cb->cs_slab_bo[slot], 0ULL, len, M2A_CACHE_CLEAN);
        }
        m2a_bo_release(cb->cs_slab_bo[slot]);
    }
    cb->cs_slab_bo[slot] = new_bo;
    cb->cs_slab_used[slot] = 0ULL;

    *out_bo = m2a_bo_retain(new_bo);
    *out_offset = 0ULL;
    *out_cap_bytes = new_bo->logical_size;
    return M2A_OK;
}

void m2a_cmdbuf_cs_advance(struct m2a_cmdbuf *cb,
                           uint32_t slot,
                           struct m2a_bo *bo,
                           uint64_t start_offset,
                           uint64_t used_bytes) {
    if (!cb || slot >= M2A_CS_SLOT_COUNT || !bo || cb->cs_slab_bo[slot] != bo) {
        return;
    }
    uint64_t end = 0ULL;
    if (!m2a_checked_add_u64(start_offset, used_bytes, &end) || end > bo->logical_size) {
        return;
    }
    if (end > cb->cs_slab_used[slot]) {
        cb->cs_slab_used[slot] = end;
    }
}

m2a_status_t m2a_cmdbuf_add_ib_range(struct m2a_cmdbuf *cb,
                                     struct m2a_bo *cs_bo,
                                     uint64_t byte_offset,
                                     uint32_t dwords) {
    if (!cb || !cs_bo || cb->committed || (byte_offset & 3ULL) != 0ULL) {
        return M2A_ERR_INVALID_ARG;
    }
    /* Gen7 Rule #3: Strictly filter 0-byte / 0-dword IBs before submission */
    if (dwords == 0u) {
        return M2A_OK;
    }
    uint64_t bytes = (uint64_t)dwords * 4u;
    uint64_t end = 0ULL;
    if (!m2a_checked_add_u64(byte_offset, bytes, &end) || end > cs_bo->logical_size) {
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
    cb->ibs[cb->ib_count].iova = cs_bo->iova + byte_offset;
    cb->ibs[cb->ib_count].dwords = dwords;
    cb->ibs[cb->ib_count].flags = 0u;
    cb->ib_count++;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_add_ib(struct m2a_cmdbuf *cb, struct m2a_bo *cs_bo, uint32_t dwords) {
    return m2a_cmdbuf_add_ib_range(cb, cs_bo, 0ULL, dwords);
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
    if (cb->cs_slab_bo[M2A_CS_SLOT_PRIMARY] == bo && used_end > cb->cs_slab_used[M2A_CS_SLOT_PRIMARY]) {
        cb->cs_slab_used[M2A_CS_SLOT_PRIMARY] = used_end;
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
    uint32_t h = (uint32_t)(((uintptr_t)bo >> 6) & 255u);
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
    const bool bounded_slice = (span_bytes != 0ULL && span_bytes < avail);
    uint64_t copy_len = bounded_slice ? span_bytes : avail;
    if (copy_len > M2A_A7XX_UBO_MAX_STAGE_BYTES) {
        copy_len = M2A_A7XX_UBO_MAX_STAGE_BYTES;
    }
    const uint8_t *src = (const uint8_t *)m2a_bo_cpu_map(src_bo);
    if (!src || copy_len == 0ULL || !cb || !cb->dev || cb->committed) {
        *out_iova = raw_iova;
        *out_span = span_bytes;
        return M2A_OK;
    }

    const bool use_chunk = (!bounded_slice && avail > M2A_A7XX_UBO_ALIGN_BYTES);
    if (use_chunk) {
        for (uint32_t i = 0u; i < cb->ubo_stage_count; i++) {
            const struct ubo_stage_entry *e = &cb->ubo_stages[i];
            if (!e->is_chunk || e->src_bo != src_bo || src_offset < e->src_offset) {
                continue;
            }
            uint64_t delta = src_offset - e->src_offset;
            if ((delta & (M2A_A7XX_UBO_ALIGN_BYTES - 1ULL)) == 0ULL &&
                delta + copy_len <= e->copy_bytes) {
                *out_iova = e->dst_bo->iova + e->dst_offset + delta;
                *out_span = copy_len;
                return M2A_OK;
            }
        }
    } else {
        for (uint32_t i = 0u; i < cb->ubo_stage_count; i++) {
            const struct ubo_stage_entry *e = &cb->ubo_stages[i];
            if (!e->is_chunk && e->src_bo == src_bo && e->src_offset == src_offset &&
                e->copy_bytes >= copy_len) {
                *out_iova = e->dst_bo->iova + e->dst_offset;
                *out_span = copy_len;
                return M2A_OK;
            }
        }
    }

    uint64_t stage_src_off = src_offset;
    uint64_t stage_copy_len = copy_len;
    uint64_t out_delta = 0ULL;
    if (use_chunk) {
        uint64_t phase = src_offset & (M2A_A7XX_UBO_ALIGN_BYTES - 1ULL);
        uint64_t chunk_base = ((src_offset - phase) & ~32767ULL) + phase;
        uint64_t delta = src_offset - chunk_base;
        uint64_t chunk_avail = src_bo->logical_size - chunk_base;
        uint64_t chunk_max = M2A_A7XX_UBO_MAX_STAGE_BYTES + 32768ULL;
        uint64_t chunk_copy = (chunk_avail > chunk_max) ? chunk_max : chunk_avail;
        stage_src_off = chunk_base;
        stage_copy_len = chunk_copy;
        out_delta = delta;
    }

    uint64_t aligned_len =
        (stage_copy_len + (M2A_A7XX_UBO_ALIGN_BYTES - 1ULL)) & ~(M2A_A7XX_UBO_ALIGN_BYTES - 1ULL);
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
    ubo_stage_copy_and_sync(cb->ubo_stage_bo, dst_off, src + stage_src_off, stage_copy_len, aligned_len);

    cb->ubo_stages[cb->ubo_stage_count++] = (struct ubo_stage_entry){
        .src_bo = m2a_bo_retain(src_bo),
        .src_offset = stage_src_off,
        .dst_bo = m2a_bo_retain(cb->ubo_stage_bo),
        .dst_offset = dst_off,
        .copy_bytes = stage_copy_len,
        .aligned_bytes = aligned_len,
        .is_chunk = use_chunk,
    };

    *out_iova = cb->ubo_stage_bo->iova + dst_off + out_delta;
    *out_span = copy_len;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_alloc_transient_min_off(struct m2a_cmdbuf *cb,
                                                uint64_t bytes,
                                                uint64_t align,
                                                uint64_t min_offset,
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
        uint64_t base_cur = (rec->used_bytes > min_offset) ? rec->used_bytes : min_offset;
        uint64_t off = 0ULL;
        uint64_t end = 0ULL;
        if (rec->bo && m2a_align_up_u64(base_cur, eff_align, &off) &&
            m2a_checked_add_u64(off, bytes, &end) &&
            end <= rec->bo->logical_size) {
            uint8_t *base = rec->cpu_base;
            if (!base) {
                base = (uint8_t *)m2a_bo_cpu_map(rec->bo);
                if (!base) {
                    return M2A_ERR_IO;
                }
                rec->cpu_base = base;
            }
            rec->used_bytes = end;
            *out_bo = rec->bo;
            *out_offset = off;
            *out_cpu_ptr = base + off;
            return M2A_OK;
        }
    }

    uint64_t start_off = 0ULL;
    if (!m2a_align_up_u64(min_offset, eff_align, &start_off)) {
        return M2A_ERR_OVERFLOW;
    }
    uint64_t total_req = 0ULL;
    if (!m2a_checked_add_u64(start_off, bytes, &total_req)) {
        return M2A_ERR_OVERFLOW;
    }
    uint64_t aligned_req = 0ULL;
    if (!m2a_align_up_u64(total_req, 64ULL, &aligned_req)) {
        return M2A_ERR_OVERFLOW;
    }
    uint64_t min_slab = (cb->transient_slab_count == 0u) ? 524288ULL : 1048576ULL;
    uint64_t slab_bytes = (aligned_req > min_slab) ? aligned_req : min_slab;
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
    uint8_t *base = (uint8_t *)m2a_bo_cpu_map(new_slab);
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
    cb->transient_slabs[idx].cpu_base = base;
    cb->transient_slabs[idx].used_bytes = total_req;
    *active_idx = idx;

    *out_bo = new_slab;
    *out_offset = start_off;
    *out_cpu_ptr = base + start_off;
    return M2A_OK;
}

m2a_status_t m2a_cmdbuf_alloc_transient(struct m2a_cmdbuf *cb,
                                        uint64_t bytes,
                                        uint64_t align,
                                        uint32_t bo_flags,
                                        struct m2a_bo **out_bo,
                                        uint64_t *out_offset,
                                        void **out_cpu_ptr) {
    return m2a_cmdbuf_alloc_transient_min_off(cb, bytes, align, 0ULL, bo_flags,
                                              out_bo, out_offset, out_cpu_ptr);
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
    if ((bo->flags & (M2A_BO_EXPLICIT_SYNC | M2A_BO_IMMUTABLE_RO)) != 0u) {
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

    if (cb->prof_started && cb->prof_end_dw_valid && cb->ib_count > 0u) {
        if (!m2a_cmdbuf_try_append_last_ib(cb, cb->prof_end_dw, 4u)) {
            struct m2a_bo *end_bo = NULL;
            uint64_t end_off = 0ULL;
            uint64_t end_cap = 0ULL;
            if (m2a_cmdbuf_cs_acquire(cb, M2A_CS_SLOT_PRIMARY, 16ULL,
                                      &end_bo, &end_off, &end_cap) == M2A_OK &&
                end_bo) {
                if (end_cap >= 16ULL) {
                    uint8_t *ebase = (uint8_t *)m2a_bo_cpu_map(end_bo);
                    if (ebase) {
                        memcpy(ebase + end_off, cb->prof_end_dw, 16u);
                        m2a_cmdbuf_cs_advance(cb, M2A_CS_SLOT_PRIMARY, end_bo, end_off, 16ULL);
                        (void)m2a_cmdbuf_add_ib_range(cb, end_bo, end_off, 4u);
                    }
                }
                m2a_bo_release(end_bo);
            }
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

    /* Clean exact written range of active CS slabs once per CB submit. */
    for (uint32_t s = 0u; s < M2A_CS_SLOT_COUNT; s++) {
        struct m2a_bo *sbo = cb->cs_slab_bo[s];
        uint64_t used = cb->cs_slab_used[s];
        if (sbo && used > 0ULL) {
            uint64_t len = (used + 63ULL) & ~63ULL;
            if (len > sbo->alloc_size) {
                len = sbo->alloc_size;
            }
            m2a_bo_sync_cache(sbo, 0ULL, len, M2A_CACHE_CLEAN);
        }
    }

    /* Zero-copy contiguous IB1 coalescing for multi-RP CBs,
     * falling back to BO coalescing only when distinct segments exceed M2A_MAX_NATIVE_IBS. */
    const struct m2a_ib *submit_ibs = cb->ibs;
    uint32_t submit_ib_count = cb->ib_count;
    struct m2a_ib merged_ibs[M2A_MAX_NATIVE_IBS];
    struct m2a_bo *merged_bos[M2A_MAX_NATIVE_IBS];
    if (cb->ib_count > 1u) {
        uint32_t mcnt = 0u;
        bool merge_ok = true;
        for (uint32_t i = 0u; i < cb->ib_count; i++) {
            uint64_t prev_end = 0ULL;
            if (mcnt > 0u &&
                merged_bos[mcnt - 1u] == cb->cs_bos[i] &&
                merged_ibs[mcnt - 1u].flags == cb->ibs[i].flags &&
                m2a_checked_add_u64(merged_ibs[mcnt - 1u].iova,
                                    (uint64_t)merged_ibs[mcnt - 1u].dwords * 4ULL,
                                    &prev_end) &&
                prev_end == cb->ibs[i].iova &&
                (uint64_t)merged_ibs[mcnt - 1u].dwords + (uint64_t)cb->ibs[i].dwords <=
                    (uint64_t)UINT32_MAX) {
                merged_ibs[mcnt - 1u].dwords += cb->ibs[i].dwords;
            } else if (mcnt < M2A_MAX_NATIVE_IBS) {
                merged_ibs[mcnt] = cb->ibs[i];
                merged_bos[mcnt] = cb->cs_bos[i];
                mcnt++;
            } else {
                merge_ok = false;
                break;
            }
        }
        if (merge_ok && mcnt > 0u) {
            submit_ibs = merged_ibs;
            submit_ib_count = mcnt;
        }
    }
    struct m2a_ib coalesced_ib;
    if (submit_ib_count > M2A_MAX_NATIVE_IBS && coalesce_cmdbuf_ibs(dev, cb, &coalesced_ib)) {
        submit_ibs = &coalesced_ib;
        submit_ib_count = 1u;
        cb->did_coalesce = true;
    }

    pthread_mutex_lock(&q->submit_lock);

    uint64_t epoch = atomic_fetch_add_explicit(&dev->next_epoch, 1u, memory_order_acq_rel) + 1u;
    uint64_t cseq = atomic_fetch_add_explicit(&dev->commit_seq_gen, 1u, memory_order_acq_rel) + 1u;

    const struct m2a_ib *clean_ibs = cb->ibs;
    struct m2a_bo *const *clean_bos = cb->cs_bos;
    uint32_t clean_count = cb->ib_count;
    if (submit_ibs == merged_ibs) {
        clean_ibs = merged_ibs;
        clean_bos = merged_bos;
        clean_count = submit_ib_count;
    }
    for (uint32_t i = 0u; i < clean_count; i++) {
        struct m2a_bo *csbo = clean_bos[i];
        if (!csbo) {
            continue;
        }
        csbo->last_epoch[q->qslot] = epoch;
        if (!(csbo->flags & M2A_BO_EXPLICIT_SYNC) &&
            (csbo->flags & (M2A_BO_HOST_IMPORTED | M2A_BO_CPU_CACHED | M2A_BO_DESC_HEAP))) {
            uint64_t clean_bytes = ((uint64_t)clean_ibs[i].dwords * 4ULL + 63ULL) & ~63ULL;
            if (clean_bytes > csbo->alloc_size) {
                clean_bytes = csbo->alloc_size;
            }
            if (clean_bytes > 0ULL) {
                uint64_t off = (clean_ibs[i].iova >= csbo->iova &&
                                clean_ibs[i].iova < csbo->iova + csbo->alloc_size)
                                   ? (clean_ibs[i].iova - csbo->iova)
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

    /* Advertise in-flight submission before calling into the kernel so concurrent BoFree
     * deferrals never race ahead of a live submit and stall on nt01_hwsched_drain_vm. */
    atomic_fetch_add_explicit(&dev->total_in_flight, 1u, memory_order_acq_rel);

    uint64_t hw_fence = 0u;
    struct timespec t_sub_start = {0, 0}, t_sub_end = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &t_sub_start);
    uint64_t sub_mark_ns = (uint64_t)t_sub_start.tv_sec * 1000000000ULL + (uint64_t)t_sub_start.tv_nsec;
    atomic_store_explicit(&dev->last_submit_ns, sub_mark_ns, memory_order_relaxed);
    m2a_status_t st = dev->tr_ops->submit(dev->tr_ctx, q->qid,
                                          submit_ibs, submit_ib_count,
                                          cb->waits, cb->wait_count,
                                          cb->signals, cb->signal_count,
                                          &hw_fence);
    clock_gettime(CLOCK_MONOTONIC, &t_sub_end);
    uint64_t s0_ns = (uint64_t)t_sub_start.tv_sec * 1000000000ULL + (uint64_t)t_sub_start.tv_nsec;
    uint64_t s1_ns = (uint64_t)t_sub_end.tv_sec * 1000000000ULL + (uint64_t)t_sub_end.tv_nsec;
    cb->last_submit_ioctl_ns = (s1_ns >= s0_ns) ? (s1_ns - s0_ns) : 0ULL;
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

bool m2a_cmdbuf_did_coalesce(const struct m2a_cmdbuf *cb) {
    return cb && cb->did_coalesce;
}

uint64_t m2a_cmdbuf_last_submit_ioctl_ns(const struct m2a_cmdbuf *cb) {
    return cb ? cb->last_submit_ioctl_ns : 0ULL;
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

m2a_status_t m2a_cmdbuf_prof_enable(struct m2a_cmdbuf *cb, bool sample_rps) {
    if (!cb || cb->committed) {
        return M2A_ERR_INVALID_ARG;
    }
    cb->prof_enabled = true;
    cb->prof_sample_rps = sample_rps;
    return M2A_OK;
}

bool m2a_cmdbuf_prof_is_enabled(const struct m2a_cmdbuf *cb) {
    return cb && cb->prof_enabled;
}

bool m2a_cmdbuf_prof_is_started(const struct m2a_cmdbuf *cb) {
    return cb && cb->prof_started;
}

uint64_t m2a_cmdbuf_prof_ensure_started(struct m2a_cmdbuf *cb) {
    if (!cb || !cb->dev || cb->committed || !cb->prof_enabled || cb->prof_started) {
        return 0ULL;
    }
    struct m2a_bo *bo = NULL;
    m2a_status_t st = m2a_bo_alloc(cb->dev, 4096ULL,
                                   M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                   true, &bo);
    if (st != M2A_OK || !bo) {
        return 0ULL;
    }
    void *cpu = m2a_bo_cpu_map(bo);
    if (!cpu || m2a_cmdbuf_attach_bo(cb, bo) != M2A_OK) {
        m2a_bo_release(bo);
        return 0ULL;
    }
    uint64_t clear_bytes = cb->prof_sample_rps ? (M2A_PROF_G8_OFFSET + M2A_PROF_G8_TOTAL_BYTES) : 64ULL;
    if (clear_bytes > bo->alloc_size) {
        clear_bytes = bo->alloc_size;
    }
    memset(cpu, 0, (size_t)clear_bytes);
    m2a_bo_sync_cache(bo, 0ULL, clear_bytes, M2A_CACHE_CLEAN);
    cb->prof_ts_bo = bo;
    cb->prof_started = true;
    return bo->iova;
}

void m2a_cmdbuf_prof_set_end_dwords(struct m2a_cmdbuf *cb, const uint32_t dw[4]) {
    if (!cb || !dw) {
        return;
    }
    memcpy(cb->prof_end_dw, dw, sizeof(cb->prof_end_dw));
    cb->prof_end_dw_valid = true;
}

uint64_t m2a_cmdbuf_prof_rp_begin(struct m2a_cmdbuf *cb, uint32_t width, uint32_t height,
                                  uint32_t start_flushes) {
    if (!cb || cb->committed || !cb->prof_started || !cb->prof_sample_rps || !cb->prof_ts_bo) {
        return 0ULL;
    }
    if (cb->prof_active_rp_idx >= 0 || cb->prof_rp_count >= M2A_PROF_MAX_RPS) {
        return 0ULL;
    }
    uint32_t idx = cb->prof_rp_count++;
    memset(&cb->prof_rps[idx], 0, sizeof(cb->prof_rps[idx]));
    cb->prof_rps[idx].width = width;
    cb->prof_rps[idx].height = height;
    cb->prof_active_rp_idx = (int32_t)idx;
    cb->prof_active_rp_start_flushes = start_flushes;
    return cb->prof_ts_bo->iova + 16ULL + (uint64_t)idx * 16ULL;
}

void m2a_cmdbuf_prof_rp_set_meta(struct m2a_cmdbuf *cb, const struct m2a_prof_rp_meta *meta) {
    if (!cb || !meta || !cb->prof_enabled || !cb->prof_sample_rps ||
        cb->prof_active_rp_idx < 0 ||
        (uint32_t)cb->prof_active_rp_idx >= cb->prof_rp_count ||
        (uint32_t)cb->prof_active_rp_idx >= M2A_PROF_MAX_RPS) {
        return;
    }
    struct m2a_prof_rp_meta *dst = &cb->prof_rps[(uint32_t)cb->prof_active_rp_idx].meta;
    *dst = *meta;
    dst->top_fn[sizeof(dst->top_fn) - 1u] = '\0';
}

uint64_t m2a_cmdbuf_prof_active_rp_iova(const struct m2a_cmdbuf *cb) {
    if (!cb || !cb->prof_started || !cb->prof_sample_rps || !cb->prof_ts_bo ||
        cb->prof_active_rp_idx < 0 || (uint32_t)cb->prof_active_rp_idx >= cb->prof_rp_count) {
        return 0ULL;
    }
    return cb->prof_ts_bo->iova + 16ULL + (uint64_t)cb->prof_active_rp_idx * 16ULL;
}

uint64_t m2a_cmdbuf_prof_rp_end(struct m2a_cmdbuf *cb, bool use_gmem, uint32_t nbins,
                                uint32_t draw_count, uint32_t end_flushes) {
    if (!cb || !cb->prof_started || !cb->prof_sample_rps || !cb->prof_ts_bo ||
        cb->prof_active_rp_idx < 0 || (uint32_t)cb->prof_active_rp_idx >= cb->prof_rp_count) {
        return 0ULL;
    }
    uint32_t idx = (uint32_t)cb->prof_active_rp_idx;
    struct m2a_prof_rp_record *rec = &cb->prof_rps[idx];
    rec->use_gmem = use_gmem ? 1u : 0u;
    rec->nbins = nbins;
    rec->draw_count = draw_count;
    rec->flush_count = (end_flushes >= cb->prof_active_rp_start_flushes)
                           ? (end_flushes - cb->prof_active_rp_start_flushes)
                           : 0u;
    cb->prof_active_rp_idx = -1;
    return cb->prof_ts_bo->iova + 16ULL + (uint64_t)idx * 16ULL + 8ULL;
}

void m2a_cmdbuf_prof_rp_cancel(struct m2a_cmdbuf *cb) {
    if (!cb || cb->prof_active_rp_idx < 0) {
        return;
    }
    if ((uint32_t)cb->prof_active_rp_idx + 1u == cb->prof_rp_count && cb->prof_rp_count > 0u) {
        cb->prof_rp_count--;
    }
    cb->prof_active_rp_idx = -1;
}

uint64_t m2a_cmdbuf_prof_g24_begin(struct m2a_cmdbuf *cb, uint32_t draws, uint32_t sbins) {
    if (!cb || cb->committed || !cb->prof_started || !cb->prof_sample_rps ||
        !cb->prof_ts_bo || cb->prof_g24_valid) {
        return 0ULL;
    }
    if (M2A_PROF_G24_OFFSET + M2A_PROF_G24_TOTAL_BYTES > cb->prof_ts_bo->alloc_size) {
        return 0ULL;
    }
    cb->prof_g24_valid = true;
    cb->prof_g24_rp_idx = cb->prof_active_rp_idx;
    cb->prof_g24_draws = draws;
    cb->prof_g24_sbins = sbins;
    cb->prof_g24_ew = 0u;
    return cb->prof_ts_bo->iova + M2A_PROF_G24_OFFSET;
}

void m2a_cmdbuf_prof_g24_set_ew(struct m2a_cmdbuf *cb, uint32_t edge_wfis) {
    if (cb) {
        cb->prof_g24_ew = edge_wfis;
    }
}

uint64_t m2a_cmdbuf_prof_g8_begin(struct m2a_cmdbuf *cb, uint32_t draws, uint32_t sbins) {
    if (!cb || cb->committed || !cb->prof_started || !cb->prof_sample_rps ||
        !cb->prof_ts_bo || cb->prof_g8_valid) {
        return 0ULL;
    }
    if (M2A_PROF_G8_OFFSET + M2A_PROF_G8_TOTAL_BYTES > cb->prof_ts_bo->alloc_size) {
        return 0ULL;
    }
    cb->prof_g8_valid = true;
    cb->prof_g8_rp_idx = cb->prof_active_rp_idx;
    cb->prof_g8_draws = draws;
    cb->prof_g8_sbins = sbins;
    cb->prof_g8_ew = 0u;
    return cb->prof_ts_bo->iova + M2A_PROF_G8_OFFSET;
}

void m2a_cmdbuf_prof_g8_set_ew(struct m2a_cmdbuf *cb, uint32_t edge_wfis) {
    if (cb) {
        cb->prof_g8_ew = edge_wfis;
    }
}

bool m2a_cmdbuf_prof_get_result(const struct m2a_cmdbuf *cb, struct m2a_prof_cb_result *out) {
    if (!cb || !out || !cb->prof_result_valid) {
        return false;
    }
    *out = cb->prof_result;
    return true;
}

static void prof_ts_insert_top_rp(struct m2a_prof_rp_sig top[3],
                                  const struct m2a_prof_rp_record *rp,
                                  uint64_t rp_us) {
    if (!rp || rp->width == 0u || rp->height == 0u) {
        return;
    }
    for (uint32_t i = 0u; i < 3u; i++) {
        if (top[i].width == rp->width && top[i].height == rp->height &&
            top[i].use_gmem == rp->use_gmem && top[i].nbins == rp->nbins &&
            top[i].draw_count == rp->draw_count && top[i].flush_count == rp->flush_count) {
            if (rp_us > top[i].max_us) {
                top[i].max_us = rp_us;
                while (i > 0u && top[i].max_us > top[i - 1u].max_us) {
                    struct m2a_prof_rp_sig tmp = top[i - 1u];
                    top[i - 1u] = top[i];
                    top[i] = tmp;
                    i--;
                }
            }
            return;
        }
    }
    uint32_t slot = 3u;
    for (uint32_t i = 0u; i < 3u; i++) {
        if (top[i].width == 0u || rp_us > top[i].max_us) {
            slot = i;
            break;
        }
    }
    if (slot >= 3u) {
        return;
    }
    for (uint32_t j = 2u; j > slot; j--) {
        top[j] = top[j - 1u];
    }
    top[slot].width = rp->width;
    top[slot].height = rp->height;
    top[slot].nbins = rp->nbins;
    top[slot].draw_count = rp->draw_count;
    top[slot].flush_count = rp->flush_count;
    top[slot].use_gmem = rp->use_gmem;
    top[slot].max_us = rp_us;
}

void m2a_prof_ts_agg_record(struct m2a_prof_ts_agg *agg,
                            const struct m2a_prof_cb_result *res) {
    if (!agg || !res || !res->has_cb_ts) {
        return;
    }
    uint32_t hw_u32 = (res->gpu_hw_us > (uint64_t)UINT32_MAX)
                          ? UINT32_MAX
                          : (uint32_t)res->gpu_hw_us;
    if (agg->sample_count < M2A_PROF_TS_MAX_SAMPLES) {
        agg->samples[agg->sample_count++] = hw_u32;
    } else {
        agg->samples[agg->count % M2A_PROF_TS_MAX_SAMPLES] = hw_u32;
    }
    agg->count++;
    agg->sum_us += res->gpu_hw_us;
    if (hw_u32 > agg->max_us) {
        agg->max_us = hw_u32;
    }
    if (res->sampled_rps) {
        uint32_t rpc = (res->rp_count <= M2A_PROF_MAX_RPS) ? res->rp_count : M2A_PROF_MAX_RPS;
        bool is_max_cb = (hw_u32 > agg->max_cb_us);
        if (is_max_cb) {
            agg->max_cb_us = hw_u32;
            agg->max_cb_g24_cnt = 0u;
            agg->max_cb_g24_us = 0u;
            agg->max_cb_g_cnt = 0u;
            agg->max_cb_g_us = 0u;
            agg->max_cb_s_cnt = 0u;
            agg->max_cb_s_us = 0u;
            agg->max_cb_g24_list_cnt = 0u;
            memset(agg->max_cb_g24_meta, 0, sizeof(agg->max_cb_g24_meta));
            agg->max_cb_g8_list_cnt = 0u;
            memset(agg->max_cb_g8_meta, 0, sizeof(agg->max_cb_g8_meta));
            agg->max_cb_sm_draws[0] = 0u;
            agg->max_cb_sm_draws[1] = 0u;
            agg->max_cb_sm_rp_us[0] = 0u;
            agg->max_cb_sm_rp_us[1] = 0u;
            agg->max_cb_sm_w[0] = 0u;
            agg->max_cb_sm_w[1] = 0u;
            agg->max_cb_sm_h[0] = 0u;
            agg->max_cb_sm_h[1] = 0u;
            agg->max_cb_sm_flushes[0] = 0u;
            agg->max_cb_sm_flushes[1] = 0u;
            memset(agg->max_cb_sm_meta, 0, sizeof(agg->max_cb_sm_meta));
        }
        for (uint32_t i = 0u; i < rpc; i++) {
            const struct m2a_prof_rp_record *rp = &res->rps[i];
            if (rp->start_tick != 0ULL && rp->end_tick >= rp->start_tick) {
                uint64_t rp_us = m2a_aon_delta_us(rp->start_tick, rp->end_tick);
                uint32_t rp_u32 = (rp_us > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)rp_us;
                if (is_max_cb) {
                    if (rp->use_gmem && rp->nbins >= 24u) {
                        agg->max_cb_g24_cnt++;
                        agg->max_cb_g24_us += rp_u32;
                        if (agg->max_cb_g24_list_cnt < 4u) {
                            uint32_t gi = agg->max_cb_g24_list_cnt++;
                            agg->max_cb_g24_draws[gi] = rp->draw_count;
                            agg->max_cb_g24_rp_us[gi] = rp_u32;
                            agg->max_cb_g24_meta[gi] = rp->meta;
                        } else {
                            uint32_t min_idx = 0u;
                            for (uint32_t k = 1u; k < 4u; k++) {
                                if (agg->max_cb_g24_rp_us[k] < agg->max_cb_g24_rp_us[min_idx]) {
                                    min_idx = k;
                                }
                            }
                            if (rp_u32 > agg->max_cb_g24_rp_us[min_idx]) {
                                agg->max_cb_g24_draws[min_idx] = rp->draw_count;
                                agg->max_cb_g24_rp_us[min_idx] = rp_u32;
                                agg->max_cb_g24_meta[min_idx] = rp->meta;
                            }
                        }
                    } else if (rp->use_gmem) {
                        agg->max_cb_g_cnt++;
                        agg->max_cb_g_us += rp_u32;
                        if (rp->nbins <= 16u) {
                            if (agg->max_cb_g8_list_cnt < 6u) {
                                uint32_t gi = agg->max_cb_g8_list_cnt++;
                                agg->max_cb_g8_draws[gi] = rp->draw_count;
                                agg->max_cb_g8_rp_us[gi] = rp_u32;
                                agg->max_cb_g8_meta[gi] = rp->meta;
                            } else {
                                uint32_t min_idx = 0u;
                                for (uint32_t k = 1u; k < 6u; k++) {
                                    if (agg->max_cb_g8_rp_us[k] < agg->max_cb_g8_rp_us[min_idx]) {
                                        min_idx = k;
                                    }
                                }
                                if (rp_u32 > agg->max_cb_g8_rp_us[min_idx]) {
                                    agg->max_cb_g8_draws[min_idx] = rp->draw_count;
                                    agg->max_cb_g8_rp_us[min_idx] = rp_u32;
                                    agg->max_cb_g8_meta[min_idx] = rp->meta;
                                }
                            }
                        }
                    } else {
                        agg->max_cb_s_cnt++;
                        agg->max_cb_s_us += rp_u32;
                        if (rp_u32 > agg->max_cb_sm_rp_us[0]) {
                            agg->max_cb_sm_rp_us[1] = agg->max_cb_sm_rp_us[0];
                            agg->max_cb_sm_draws[1] = agg->max_cb_sm_draws[0];
                            agg->max_cb_sm_w[1] = agg->max_cb_sm_w[0];
                            agg->max_cb_sm_h[1] = agg->max_cb_sm_h[0];
                            agg->max_cb_sm_flushes[1] = agg->max_cb_sm_flushes[0];
                            agg->max_cb_sm_meta[1] = agg->max_cb_sm_meta[0];
                            agg->max_cb_sm_rp_us[0] = rp_u32;
                            agg->max_cb_sm_draws[0] = rp->draw_count;
                            agg->max_cb_sm_w[0] = rp->width;
                            agg->max_cb_sm_h[0] = rp->height;
                            agg->max_cb_sm_flushes[0] = rp->flush_count;
                            agg->max_cb_sm_meta[0] = rp->meta;
                        } else if (rp_u32 > agg->max_cb_sm_rp_us[1]) {
                            agg->max_cb_sm_rp_us[1] = rp_u32;
                            agg->max_cb_sm_draws[1] = rp->draw_count;
                            agg->max_cb_sm_w[1] = rp->width;
                            agg->max_cb_sm_h[1] = rp->height;
                            agg->max_cb_sm_flushes[1] = rp->flush_count;
                            agg->max_cb_sm_meta[1] = rp->meta;
                        }
                    }
                }
                prof_ts_insert_top_rp(agg->top_rps, rp, rp_us);
                if (rp->use_gmem && ((rp->width == 1800u && rp->height == 2880u) || (rp->width == 1272u && rp->height == 2800u))) {
                    if (rp->nbins >= 24u && rp_u32 > agg->g24_max_rp_us) {
                        agg->g24_max_rp_us = rp_u32;
                        agg->g24_max_rp_draws = rp->draw_count;
                        agg->g24_max_rp_meta = rp->meta;
                    } else if (rp->nbins <= 16u && rp_u32 > agg->g8_max_rp_us) {
                        agg->g8_max_rp_us = rp_u32;
                        agg->g8_max_rp_draws = rp->draw_count;
                        agg->g8_max_rp_meta = rp->meta;
                    }
                }
                if (rp->use_gmem) {
                    agg->gmem_sum_us += rp_us;
                    agg->gmem_cnt++;
                    if (rp->nbins < 24u && rp->width > 0u && rp->height > 0u &&
                        rp_us > agg->top_g_rp.max_us) {
                        agg->top_g_rp.width = rp->width;
                        agg->top_g_rp.height = rp->height;
                        agg->top_g_rp.nbins = rp->nbins;
                        agg->top_g_rp.draw_count = rp->draw_count;
                        agg->top_g_rp.flush_count = rp->flush_count;
                        agg->top_g_rp.use_gmem = rp->use_gmem;
                        agg->top_g_rp.max_us = rp_us;
                    }
                } else {
                    agg->sys_sum_us += rp_us;
                    agg->sys_cnt++;
                    if (rp->width > 0u && rp->height > 0u &&
                        rp_us > agg->top_sys_rp.max_us) {
                        agg->top_sys_rp.width = rp->width;
                        agg->top_sys_rp.height = rp->height;
                        agg->top_sys_rp.nbins = rp->nbins;
                        agg->top_sys_rp.draw_count = rp->draw_count;
                        agg->top_sys_rp.flush_count = rp->flush_count;
                        agg->top_sys_rp.use_gmem = rp->use_gmem;
                        agg->top_sys_rp.max_us = rp_us;
                    }
                }
            }
        }
    }
    if (res->g24_valid && res->g24_ticks[0] != 0ULL &&
        res->g24_ticks[4] >= res->g24_ticks[0]) {
        uint64_t tot = m2a_aon_delta_us(res->g24_ticks[0], res->g24_ticks[4]);
        agg->g24_cnt++;
        if (tot >= (uint64_t)agg->g24_max_tot_us) {
            agg->g24_max_tot_us = (tot > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)tot;
            agg->g24_pre_us = (uint32_t)m2a_aon_delta_us(res->g24_ticks[0], res->g24_ticks[1]);
            agg->g24_vsc_us = (uint32_t)m2a_aon_delta_us(res->g24_ticks[1], res->g24_ticks[2]);
            agg->g24_bin_us = (uint32_t)m2a_aon_delta_us(res->g24_ticks[2], res->g24_ticks[3]);
            agg->g24_drn_us = (res->g24_is_last_rp && res->cb_end_tick >= res->g24_ticks[3])
                                  ? (uint32_t)m2a_aon_delta_us(res->g24_ticks[3], res->cb_end_tick)
                                  : 0u;
            agg->g24_draws = res->g24_draws;
            agg->g24_sbins = res->g24_sbins;
            agg->g24_ew = res->g24_edge_wfis;
            if (res->g24_ticks[5] != 0ULL && res->g24_ticks[8] >= res->g24_ticks[5]) {
                agg->g24_tload_us = (uint32_t)m2a_aon_delta_us(res->g24_ticks[5], res->g24_ticks[6]);
                agg->g24_tdraw_us = (uint32_t)m2a_aon_delta_us(res->g24_ticks[6], res->g24_ticks[7]);
                agg->g24_tstore_us = (uint32_t)m2a_aon_delta_us(res->g24_ticks[7], res->g24_ticks[8]);
            } else {
                agg->g24_tload_us = 0u;
                agg->g24_tdraw_us = 0u;
                agg->g24_tstore_us = 0u;
            }
        }
    }
    if (res->g8_valid && res->g8_ticks[0] != 0ULL &&
        res->g8_ticks[4] >= res->g8_ticks[0]) {
        uint64_t tot = m2a_aon_delta_us(res->g8_ticks[0], res->g8_ticks[4]);
        agg->g8_cnt++;
        if (tot >= (uint64_t)agg->g8_max_tot_us) {
            agg->g8_max_tot_us = (tot > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)tot;
            agg->g8_pre_us = (uint32_t)m2a_aon_delta_us(res->g8_ticks[0], res->g8_ticks[1]);
            agg->g8_vsc_us = (uint32_t)m2a_aon_delta_us(res->g8_ticks[1], res->g8_ticks[2]);
            agg->g8_bin_us = (uint32_t)m2a_aon_delta_us(res->g8_ticks[2], res->g8_ticks[3]);
            agg->g8_drn_us = (res->g8_is_last_rp && res->cb_end_tick >= res->g8_ticks[3])
                                 ? (uint32_t)m2a_aon_delta_us(res->g8_ticks[3], res->cb_end_tick)
                                 : 0u;
            agg->g8_draws = res->g8_draws;
            agg->g8_sbins = res->g8_sbins;
            agg->g8_ew = res->g8_edge_wfis;
            if (res->g8_ticks[5] != 0ULL && res->g8_ticks[8] >= res->g8_ticks[5]) {
                agg->g8_tload_us = (uint32_t)m2a_aon_delta_us(res->g8_ticks[5], res->g8_ticks[6]);
                agg->g8_tdraw_us = (uint32_t)m2a_aon_delta_us(res->g8_ticks[6], res->g8_ticks[7]);
                agg->g8_tstore_us = (uint32_t)m2a_aon_delta_us(res->g8_ticks[7], res->g8_ticks[8]);
            } else {
                agg->g8_tload_us = 0u;
                agg->g8_tdraw_us = 0u;
                agg->g8_tstore_us = 0u;
            }
        }
    }
}

bool m2a_prof_ts_agg_snapshot_and_format(struct m2a_prof_ts_agg *agg,
                                         char *out, size_t out_cap) {
    if (!agg || !out || out_cap < 32u || agg->count == 0u || agg->sample_count == 0u) {
        return false;
    }
    uint32_t n = agg->sample_count;
    if (n > M2A_PROF_TS_MAX_SAMPLES) {
        n = M2A_PROF_TS_MAX_SAMPLES;
    }
    for (uint32_t i = 1u; i < n; i++) {
        uint32_t key = agg->samples[i];
        uint32_t j = i;
        while (j > 0u && agg->samples[j - 1u] > key) {
            agg->samples[j] = agg->samples[j - 1u];
            j--;
        }
        agg->samples[j] = key;
    }
    uint32_t p95_idx = (n * 95u) / 100u;
    if (p95_idx >= n) {
        p95_idx = n - 1u;
    }
    uint32_t p95_us = agg->samples[p95_idx];
    uint64_t avg_us = agg->sum_us / (uint64_t)agg->count;

    size_t eff_cap = (out_cap - 1u < M2A_PROF_TS_LINE_MAX)
                         ? (out_cap - 1u)
                         : (size_t)M2A_PROF_TS_LINE_MAX;
    int nw = snprintf(out, eff_cap + 1u,
                      "M2A_RP_TS n=%u avg=%llu p95=%u mx=%u",
                      agg->count, (unsigned long long)avg_us, p95_us, agg->max_us);
    size_t pos = (nw > 0) ? ((size_t)nw <= eff_cap ? (size_t)nw : eff_cap) : 0u;
    out[pos] = '\0';

    for (uint32_t i = 0u; i < 3u; i++) {
        const struct m2a_prof_rp_sig *rp = &agg->top_rps[i];
        if (rp->width == 0u) {
            break;
        }
        char sig[48];
        int sw = snprintf(sig, sizeof(sig), " %ux%u%c%u/%u/%u:%llu",
                          rp->width, rp->height,
                          rp->use_gmem ? 'G' : 'S',
                          rp->nbins, rp->draw_count, rp->flush_count,
                          (unsigned long long)rp->max_us);
        if (sw > 0 && pos + (size_t)sw <= eff_cap) {
            memcpy(out + pos, sig, (size_t)sw);
            pos += (size_t)sw;
            out[pos] = '\0';
        }
    }

    memset(agg, 0, sizeof(*agg));
    return true;
}

static pthread_mutex_t       g_prof_ts_lock = PTHREAD_MUTEX_INITIALIZER;
static struct m2a_prof_ts_agg g_prof_ts_agg;

void m2a_prof_ts_global_record(const struct m2a_prof_cb_result *res) {
    if (!res || !res->has_cb_ts) {
        return;
    }
    pthread_mutex_lock(&g_prof_ts_lock);
    m2a_prof_ts_agg_record(&g_prof_ts_agg, res);
    pthread_mutex_unlock(&g_prof_ts_lock);
}

bool m2a_prof_ts_global_snapshot_and_format(char *out, size_t out_cap) {
    pthread_mutex_lock(&g_prof_ts_lock);
    bool ok = m2a_prof_ts_agg_snapshot_and_format(&g_prof_ts_agg, out, out_cap);
    pthread_mutex_unlock(&g_prof_ts_lock);
    return ok;
}

static void format_bin_ts_line(char *out, size_t cap, const char *tag,
                               uint32_t cnt, uint32_t mx, uint32_t pre, uint32_t vsc,
                               uint32_t bin, uint32_t drn, uint32_t draws, uint32_t sbins,
                               uint32_t ew, uint32_t tl, uint32_t td, uint32_t ts) {
    if (!out || cap == 0u) {
        return;
    }
    if (cnt == 0u) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap,
             "%s n=%u mx=%u pre=%u vsc=%u bin=%u drn=%u d=%u sb=%u ew=%u tl=%u/%u/%u",
             tag, cnt, mx, pre, vsc, bin, drn, draws, sbins, ew, tl, td, ts);
}

static size_t append_bounded_str(char *out, size_t pos, size_t eff_cap, const char *s) {
    if (!out || !s || pos >= eff_cap) {
        return pos;
    }
    size_t len = strlen(s);
    if (pos + len <= eff_cap) {
        memcpy(out + pos, s, len);
        pos += len;
        out[pos] = '\0';
    }
    return pos;
}

static void format_rp_meta_line(char *out, size_t cap, const char *tag,
                                uint32_t draws, uint32_t max_us,
                                const struct m2a_prof_rp_meta *m) {
    if (!out || cap == 0u) {
        return;
    }
    if (max_us == 0u || !m) {
        out[0] = '\0';
        return;
    }
    size_t eff_cap = cap - 1u;
    if (eff_cap > M2A_PROF_TS_LINE_MAX) {
        eff_cap = M2A_PROF_TS_LINE_MAX;
    }
    snprintf(out, eff_cap + 1u,
             "%s d=%u/%u us=%u rt=%u:%u:%u l=%u top=%.14s:%u/%uK:%u.%uM",
             tag, draws, (unsigned)m->fb_draws, max_us,
             (unsigned)(m->rt_flags & 1u),
             (unsigned)((m->rt_flags >> 1) & 1u),
             (unsigned)((m->rt_flags >> 2) & 1u),
             (unsigned)((m->rt_flags & 8u) ? 1u : ((m->rt_flags & 16u) ? 2u : 0u)),
             m->top_fn[0] ? m->top_fn : "-",
             (unsigned)m->top_draws, (unsigned)m->top_code_kb,
             (unsigned)(m->top_kpx_d10 / 10u), (unsigned)(m->top_kpx_d10 % 10u));
    out[eff_cap] = '\0';
}

bool m2a_prof_ts_global_snapshot_and_format_v4(char *rp_out, size_t rp_cap,
                                               char *g24_out, size_t g24_cap,
                                               char *g8_out, size_t g8_cap,
                                               char *split_out, size_t split_cap,
                                               char *cb_g24_out, size_t cb_g24_cap,
                                               char *cb_g8_out, size_t cb_g8_cap,
                                               char *g24_meta_out, size_t g24_meta_cap,
                                               char *g8_meta_out, size_t g8_meta_cap,
                                               char *cb_sm_out, size_t cb_sm_cap) {
    pthread_mutex_lock(&g_prof_ts_lock);
    format_bin_ts_line(g24_out, g24_cap, "M2A_G24_TS",
                       g_prof_ts_agg.g24_cnt, g_prof_ts_agg.g24_max_tot_us,
                       g_prof_ts_agg.g24_pre_us, g_prof_ts_agg.g24_vsc_us,
                       g_prof_ts_agg.g24_bin_us, g_prof_ts_agg.g24_drn_us,
                       g_prof_ts_agg.g24_draws, g_prof_ts_agg.g24_sbins,
                       g_prof_ts_agg.g24_ew, g_prof_ts_agg.g24_tload_us,
                       g_prof_ts_agg.g24_tdraw_us, g_prof_ts_agg.g24_tstore_us);
    format_bin_ts_line(g8_out, g8_cap, "M2A_G8_TS",
                       g_prof_ts_agg.g8_cnt, g_prof_ts_agg.g8_max_tot_us,
                       g_prof_ts_agg.g8_pre_us, g_prof_ts_agg.g8_vsc_us,
                       g_prof_ts_agg.g8_bin_us, g_prof_ts_agg.g8_drn_us,
                       g_prof_ts_agg.g8_draws, g_prof_ts_agg.g8_sbins,
                       g_prof_ts_agg.g8_ew, g_prof_ts_agg.g8_tload_us,
                       g_prof_ts_agg.g8_tdraw_us, g_prof_ts_agg.g8_tstore_us);
    format_rp_meta_line(g24_meta_out, g24_meta_cap, "M2A_G24_MAX",
                        g_prof_ts_agg.g24_max_rp_draws, g_prof_ts_agg.g24_max_rp_us,
                        &g_prof_ts_agg.g24_max_rp_meta);
    format_rp_meta_line(g8_meta_out, g8_meta_cap, "M2A_G8_MAX",
                        g_prof_ts_agg.g8_max_rp_draws, g_prof_ts_agg.g8_max_rp_us,
                        &g_prof_ts_agg.g8_max_rp_meta);

    if (split_out && split_cap > 0u) {
        if (g_prof_ts_agg.gmem_cnt + g_prof_ts_agg.sys_cnt > 0u) {
            size_t eff_cap = split_cap - 1u;
            if (eff_cap > M2A_PROF_TS_LINE_MAX) {
                eff_cap = M2A_PROF_TS_LINE_MAX;
            }
            snprintf(split_out, eff_cap + 1u,
                     "M2A_RP_SPLIT g=%llu/%u s=%llu/%u gmx=%ux%uG%u/%u:%llu smx=%ux%u/%u:%llu mxcb=%u(%u:%u/%u:%u/%u:%u)",
                     (unsigned long long)g_prof_ts_agg.gmem_sum_us, g_prof_ts_agg.gmem_cnt,
                     (unsigned long long)g_prof_ts_agg.sys_sum_us, g_prof_ts_agg.sys_cnt,
                     g_prof_ts_agg.top_g_rp.width, g_prof_ts_agg.top_g_rp.height,
                     g_prof_ts_agg.top_g_rp.nbins, g_prof_ts_agg.top_g_rp.draw_count,
                     (unsigned long long)g_prof_ts_agg.top_g_rp.max_us,
                     g_prof_ts_agg.top_sys_rp.width, g_prof_ts_agg.top_sys_rp.height,
                     g_prof_ts_agg.top_sys_rp.draw_count,
                     (unsigned long long)g_prof_ts_agg.top_sys_rp.max_us,
                     g_prof_ts_agg.max_cb_us,
                     g_prof_ts_agg.max_cb_g24_cnt, g_prof_ts_agg.max_cb_g24_us,
                     g_prof_ts_agg.max_cb_g_cnt, g_prof_ts_agg.max_cb_g_us,
                     g_prof_ts_agg.max_cb_s_cnt, g_prof_ts_agg.max_cb_s_us);
            split_out[eff_cap] = '\0';
        } else {
            split_out[0] = '\0';
        }
    }

    if (cb_g24_out && cb_g24_cap > 0u) {
        if (g_prof_ts_agg.max_cb_us > 0u &&
            (g_prof_ts_agg.max_cb_g24_list_cnt > 0u || g_prof_ts_agg.max_cb_sm_rp_us[0] > 0u)) {
            size_t eff_cap = cb_g24_cap - 1u;
            if (eff_cap > M2A_PROF_TS_LINE_MAX) {
                eff_cap = M2A_PROF_TS_LINE_MAX;
            }
            int nw = snprintf(cb_g24_out, eff_cap + 1u, "M2A_CB_G24 cb=%u g24=[",
                              g_prof_ts_agg.max_cb_us);
            size_t pos = (nw > 0) ? (size_t)nw : 0u;
            if (pos > eff_cap) pos = eff_cap;
            for (uint32_t gi = 0u; gi < g_prof_ts_agg.max_cb_g24_list_cnt; gi++) {
                char item[40];
                const struct m2a_prof_rp_meta *gm = &g_prof_ts_agg.max_cb_g24_meta[gi];
                if (gm->top_fn[0] != '\0') {
                    snprintf(item, sizeof(item), "%s%u/%u:%u:%.6s", (gi > 0u) ? "," : "",
                             g_prof_ts_agg.max_cb_g24_draws[gi], (unsigned)gm->fb_draws,
                             g_prof_ts_agg.max_cb_g24_rp_us[gi], gm->top_fn);
                } else {
                    snprintf(item, sizeof(item), "%s%u:%u", (gi > 0u) ? "," : "",
                             g_prof_ts_agg.max_cb_g24_draws[gi], g_prof_ts_agg.max_cb_g24_rp_us[gi]);
                }
                pos = append_bounded_str(cb_g24_out, pos, eff_cap, item);
            }
            pos = append_bounded_str(cb_g24_out, pos, eff_cap, "]");
            if (g_prof_ts_agg.max_cb_sm_rp_us[0] > 0u) {
                char sm[48];
                if (g_prof_ts_agg.max_cb_sm_rp_us[1] > 0u) {
                    snprintf(sm, sizeof(sm), " sm=[%u:%u,%u:%u]",
                             g_prof_ts_agg.max_cb_sm_draws[0], g_prof_ts_agg.max_cb_sm_rp_us[0],
                             g_prof_ts_agg.max_cb_sm_draws[1], g_prof_ts_agg.max_cb_sm_rp_us[1]);
                } else {
                    snprintf(sm, sizeof(sm), " sm=[%u:%u]",
                             g_prof_ts_agg.max_cb_sm_draws[0], g_prof_ts_agg.max_cb_sm_rp_us[0]);
                }
                pos = append_bounded_str(cb_g24_out, pos, eff_cap, sm);
            }
            cb_g24_out[eff_cap] = '\0';
        } else {
            cb_g24_out[0] = '\0';
        }
    }

    if (cb_g8_out && cb_g8_cap > 0u) {
        if (g_prof_ts_agg.max_cb_us > 0u && g_prof_ts_agg.max_cb_g8_list_cnt > 0u) {
            size_t eff_cap = cb_g8_cap - 1u;
            if (eff_cap > M2A_PROF_TS_LINE_MAX) {
                eff_cap = M2A_PROF_TS_LINE_MAX;
            }
            int nw = snprintf(cb_g8_out, eff_cap + 1u, "M2A_CB_G8 cb=%u g8=[",
                              g_prof_ts_agg.max_cb_us);
            size_t pos = (nw > 0) ? (size_t)nw : 0u;
            if (pos > eff_cap) pos = eff_cap;
            for (uint32_t gi = 0u; gi < g_prof_ts_agg.max_cb_g8_list_cnt; gi++) {
                char item[40];
                const struct m2a_prof_rp_meta *gm = &g_prof_ts_agg.max_cb_g8_meta[gi];
                if (gm->top_fn[0] != '\0') {
                    snprintf(item, sizeof(item), "%s%u/%u:%u:%.6s", (gi > 0u) ? "," : "",
                             g_prof_ts_agg.max_cb_g8_draws[gi], (unsigned)gm->fb_draws,
                             g_prof_ts_agg.max_cb_g8_rp_us[gi], gm->top_fn);
                } else {
                    snprintf(item, sizeof(item), "%s%u:%u", (gi > 0u) ? "," : "",
                             g_prof_ts_agg.max_cb_g8_draws[gi], g_prof_ts_agg.max_cb_g8_rp_us[gi]);
                }
                pos = append_bounded_str(cb_g8_out, pos, eff_cap, item);
            }
            pos = append_bounded_str(cb_g8_out, pos, eff_cap, "]");
            cb_g8_out[eff_cap] = '\0';
        } else {
            cb_g8_out[0] = '\0';
        }
    }

    if (cb_sm_out && cb_sm_cap > 0u) {
        if (g_prof_ts_agg.max_cb_us > 0u && g_prof_ts_agg.max_cb_sm_rp_us[0] > 0u) {
            size_t eff_cap = cb_sm_cap - 1u;
            if (eff_cap > M2A_PROF_TS_LINE_MAX) {
                eff_cap = M2A_PROF_TS_LINE_MAX;
            }
            int nw = snprintf(cb_sm_out, eff_cap + 1u, "M2A_CB_SM cb=%u [",
                              g_prof_ts_agg.max_cb_us);
            size_t pos = (nw > 0) ? (size_t)nw : 0u;
            if (pos > eff_cap) pos = eff_cap;
            for (uint32_t si = 0u; si < 2u; si++) {
                if (g_prof_ts_agg.max_cb_sm_rp_us[si] == 0u) break;
                const struct m2a_prof_rp_meta *sm = &g_prof_ts_agg.max_cb_sm_meta[si];
                char item[72];
                if (sm->top_fn[0] != '\0') {
                    snprintf(item, sizeof(item), "%s%ux%u/%u:%u:%.12s:%uK:r%x:f%u",
                             (si > 0u) ? "," : "",
                             g_prof_ts_agg.max_cb_sm_w[si], g_prof_ts_agg.max_cb_sm_h[si],
                             g_prof_ts_agg.max_cb_sm_draws[si], g_prof_ts_agg.max_cb_sm_rp_us[si],
                             sm->top_fn, (unsigned)sm->top_code_kb,
                             (unsigned)sm->rt_flags, g_prof_ts_agg.max_cb_sm_flushes[si]);
                } else {
                    snprintf(item, sizeof(item), "%s%ux%u/%u:%u:r%x:f%u",
                             (si > 0u) ? "," : "",
                             g_prof_ts_agg.max_cb_sm_w[si], g_prof_ts_agg.max_cb_sm_h[si],
                             g_prof_ts_agg.max_cb_sm_draws[si], g_prof_ts_agg.max_cb_sm_rp_us[si],
                             (unsigned)sm->rt_flags, g_prof_ts_agg.max_cb_sm_flushes[si]);
                }
                pos = append_bounded_str(cb_sm_out, pos, eff_cap, item);
            }
            pos = append_bounded_str(cb_sm_out, pos, eff_cap, "]");
            cb_sm_out[eff_cap] = '\0';
        } else {
            cb_sm_out[0] = '\0';
        }
    }

    bool ok = m2a_prof_ts_agg_snapshot_and_format(&g_prof_ts_agg, rp_out, rp_cap);
    pthread_mutex_unlock(&g_prof_ts_lock);
    return ok;
}

bool m2a_prof_ts_global_snapshot_and_format_v3(char *rp_out, size_t rp_cap,
                                               char *g24_out, size_t g24_cap,
                                               char *g8_out, size_t g8_cap,
                                               char *split_out, size_t split_cap,
                                               char *cb_g24_out, size_t cb_g24_cap,
                                               char *cb_g8_out, size_t cb_g8_cap,
                                               char *g24_meta_out, size_t g24_meta_cap,
                                               char *g8_meta_out, size_t g8_meta_cap) {
    return m2a_prof_ts_global_snapshot_and_format_v4(rp_out, rp_cap, g24_out, g24_cap,
                                                     g8_out, g8_cap, split_out, split_cap,
                                                     cb_g24_out, cb_g24_cap, cb_g8_out, cb_g8_cap,
                                                     g24_meta_out, g24_meta_cap, g8_meta_out, g8_meta_cap,
                                                     NULL, 0u);
}

bool m2a_prof_ts_global_snapshot_and_format_v2(char *rp_out, size_t rp_cap,
                                               char *g24_out, size_t g24_cap,
                                               char *g8_out, size_t g8_cap,
                                               char *split_out, size_t split_cap,
                                               char *cb_g24_out, size_t cb_g24_cap,
                                               char *cb_g8_out, size_t cb_g8_cap) {
    return m2a_prof_ts_global_snapshot_and_format_v3(rp_out, rp_cap, g24_out, g24_cap,
                                                     g8_out, g8_cap, split_out, split_cap,
                                                     cb_g24_out, cb_g24_cap, cb_g8_out, cb_g8_cap,
                                                     NULL, 0u, NULL, 0u);
}

bool m2a_prof_ts_global_snapshot_and_format_ex(char *rp_out, size_t rp_cap,
                                               char *g24_out, size_t g24_cap,
                                               char *split_out, size_t split_cap) {
    return m2a_prof_ts_global_snapshot_and_format_v2(rp_out, rp_cap, g24_out, g24_cap,
                                                     NULL, 0u, split_out, split_cap,
                                                     NULL, 0u, NULL, 0u);
}
