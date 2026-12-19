#include "m2a/m2a.h"
#include "core/m2a_internal.h"
#include "hw/adreno/adreno_pm4.h"
#include "hw/adreno/adreno_render.h"
#include "m2a_test_harness.h"
#include "test_suites.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

/* Spy transport wrapper to verify strict bo_cpu_unmap -> bo_vma_unmap -> bo_free order */
struct spy_ctx {
    const struct m2a_transport_ops *inner_ops;
    void                           *inner_ctx;
    char                            events[32][16];
    uint32_t                        event_count;
};

static void spy_record(struct spy_ctx *s, const char *name) {
    if (s->event_count < 32u) {
        snprintf(s->events[s->event_count++], 16u, "%s", name);
    }
}

static m2a_status_t spy_query_caps(void *v, struct m2a_gpu_caps *out) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    return s->inner_ops->query_caps(s->inner_ctx, out);
}
static m2a_status_t spy_bo_alloc(void *v, uint64_t b, uint32_t f, struct m2a_bo *o) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    return s->inner_ops->bo_alloc(s->inner_ctx, b, f, o);
}
static m2a_status_t spy_bo_vma_map(void *v, struct m2a_bo *bo, uint64_t off,
                                   uint64_t iova, uint64_t sz, uint32_t prot) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    return s->inner_ops->bo_vma_map(s->inner_ctx, bo, off, iova, sz, prot);
}
static void spy_bo_vma_unmap(void *v, struct m2a_bo *bo, uint64_t iova, uint64_t sz) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    spy_record(s, "vma_unmap");
    s->inner_ops->bo_vma_unmap(s->inner_ctx, bo, iova, sz);
}
static void *spy_bo_cpu_map(void *v, struct m2a_bo *bo) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    return s->inner_ops->bo_cpu_map(s->inner_ctx, bo);
}
static void spy_bo_cpu_unmap(void *v, struct m2a_bo *bo) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    spy_record(s, "cpu_unmap");
    s->inner_ops->bo_cpu_unmap(s->inner_ctx, bo);
}
static void spy_bo_sync_cache(void *v, struct m2a_bo *bo, uint64_t off, uint64_t bytes, uint32_t dir) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    if (s->inner_ops->bo_sync_cache) {
        s->inner_ops->bo_sync_cache(s->inner_ctx, bo, off, bytes, dir);
    }
}
static void spy_bo_free(void *v, struct m2a_bo *bo) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    spy_record(s, "bo_free");
    s->inner_ops->bo_free(s->inner_ctx, bo);
}
static m2a_status_t spy_queue_create(void *v, uint32_t p, uint32_t *qs, uint64_t *qid) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    return s->inner_ops->queue_create(s->inner_ctx, p, qs, qid);
}
static void spy_queue_destroy(void *v, uint32_t qs, uint64_t qid) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    s->inner_ops->queue_destroy(s->inner_ctx, qs, qid);
}
static m2a_status_t spy_submit(void *v, uint64_t qid, const struct m2a_ib *ibs, uint32_t n,
                               const struct m2a_sync_point *w, uint32_t wc,
                               const struct m2a_sync_point *sig, uint32_t sc, uint64_t *f) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    return s->inner_ops->submit(s->inner_ctx, qid, ibs, n, w, wc, sig, sc, f);
}
static m2a_status_t spy_wait_fence(void *v, uint64_t qid, uint64_t f, uint64_t t) {
    struct spy_ctx *s = (struct spy_ctx *)v;
    return s->inner_ops->wait_fence(s->inner_ctx, qid, f, t);
}

static void test_bo_destruction_order(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct spy_ctx spy;
    memset(&spy, 0, sizeof(spy));
    spy.inner_ops = fake_ops;
    spy.inner_ctx = fake_ctx;

    struct m2a_transport_ops spy_ops;
    memset(&spy_ops, 0, sizeof(spy_ops));
    spy_ops.query_caps = spy_query_caps;
    spy_ops.bo_alloc = spy_bo_alloc;
    spy_ops.bo_vma_map = spy_bo_vma_map;
    spy_ops.bo_vma_unmap = spy_bo_vma_unmap;
    spy_ops.bo_cpu_map = spy_bo_cpu_map;
    spy_ops.bo_cpu_unmap = spy_bo_cpu_unmap;
    spy_ops.bo_sync_cache = spy_bo_sync_cache;
    spy_ops.bo_free = spy_bo_free;
    spy_ops.queue_create = spy_queue_create;
    spy_ops.queue_destroy = spy_queue_destroy;
    spy_ops.submit = spy_submit;
    spy_ops.wait_fence = spy_wait_fence;

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(&spy_ops, &spy, NULL, &dev) == M2A_OK);

    struct m2a_bo *bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_GPU_READ_WRITE, false, &bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_cpu_map(bo) != NULL);
    m2a_bo_release(bo);

    M2A_ASSERT_EQ_U64(spy.event_count, 3u);
    M2A_ASSERT(strcmp(spy.events[0], "cpu_unmap") == 0);
    M2A_ASSERT(strcmp(spy.events[1], "vma_unmap") == 0);
    M2A_ASSERT(strcmp(spy.events[2], "bo_free") == 0);

    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_qslot_reuse_never_resets_retired_epoch(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, NULL, &dev) == M2A_OK);

    /* Create queue A (takes qslot 0) */
    struct m2a_queue *q0 = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q0) == M2A_OK);
    uint32_t slot0 = m2a_queue_slot(q0);

    struct m2a_bo *bo_pool_obj = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, true, &bo_pool_obj) == M2A_OK);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, bo_pool_obj) == M2A_OK);
    a7xx_emit_nop(&cs, 1u);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q0, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, bo_pool_obj, m2a_cs_dwords(&cs)) == M2A_OK);
    uint64_t ep1 = 0u;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep1) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(bo_pool_obj); /* Returned to pool with last_epoch[slot0] == ep1 */

    uint64_t ret_after_q0 = m2a_device_retired_epoch(dev, slot0);
    M2A_ASSERT(ret_after_q0 >= ep1);

    /* Destroy queue 0 -> qslot 0 becomes free after wait_idle */
    m2a_queue_destroy(q0);

    /* Recreate queue reusing qslot 0 -> retired_epoch[slot0] MUST NOT reset to 0! */
    struct m2a_queue *q0_reused = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q0_reused) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_queue_slot(q0_reused), slot0);
    M2A_ASSERT(m2a_device_retired_epoch(dev, slot0) >= ep1);

    /* O(1) pool reuse must immediately hit bo_pool_obj without scanning or resetting */
    struct m2a_bo *reused_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, true, &reused_bo) == M2A_OK);
    struct m2a_bo_pool_stats pstats;
    m2a_bo_pool_get_stats(dev, &pstats);
    M2A_ASSERT_EQ_U64(pstats.hit_count, 1u);

    m2a_bo_release(reused_bo);
    m2a_queue_destroy(q0_reused);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

struct cb_order_probe {
    struct m2a_device *dev;
    uint32_t           qslot;
    uint64_t           expected_epoch;
    atomic_bool        called;
    bool               epoch_already_advanced;
    bool               pool_alloc_succeeded_inside_cb;
};

static void verify_retire_order_cb(const struct m2a_completion_event *ev) {
    struct cb_order_probe *probe = (struct cb_order_probe *)ev->user_ctx;
    uint64_t ret = m2a_device_retired_epoch(probe->dev, probe->qslot);
    probe->epoch_already_advanced = (ret >= probe->expected_epoch);

    /* Deferred BOs must already be drained before completion cb; allocating inside cb must reuse CS BO */
    uint32_t rem_deferred = m2a_bo_pool_drain_deferred(probe->dev, false);
    struct m2a_bo *tmp = NULL;
    if (m2a_bo_alloc(probe->dev, 4096u, M2A_BO_CMD_STREAM, true, &tmp) == M2A_OK) {
        struct m2a_bo_pool_stats st;
        m2a_bo_pool_get_stats(probe->dev, &st);
        probe->pool_alloc_succeeded_inside_cb =
            (rem_deferred == 0u) && (st.hit_count >= 1u);
        m2a_bo_release(tmp);
    }
    atomic_store_explicit(&probe->called, true, memory_order_release);
}

static void test_retire_worker_strict_order(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, NULL, &dev) == M2A_OK);

    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, true, &cs_bo) == M2A_OK);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    a7xx_emit_nop(&cs, 2u);

    struct cb_order_probe probe;
    memset(&probe, 0, sizeof(probe));
    probe.dev = dev;
    probe.qslot = m2a_queue_slot(q);
    probe.expected_epoch = m2a_device_next_epoch(dev) + 1u;
    atomic_init(&probe.called, false);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_set_completion(cb, verify_retire_order_cb, &probe) == M2A_OK);
    m2a_bo_release(cs_bo); /* CB holds the last ref */

    uint64_t ep = 0u;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT_EQ_U64(ep, probe.expected_epoch);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    /* Ensure completion callback finished (wait_idle or wait for atomic flag) */
    M2A_ASSERT(m2a_device_wait_idle(dev) == M2A_OK);
    while (!atomic_load_explicit(&probe.called, memory_order_acquire)) {
        /* brief spin while callback finishes outside lock */
    }
    M2A_ASSERT(probe.epoch_already_advanced);
    M2A_ASSERT(probe.pool_alloc_succeeded_inside_cb);

    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

struct tsan_worker_ctx {
    struct m2a_device        *dev;
    struct m2a_residency_set *rs;
    struct m2a_bo            *shared_bo;
    uint32_t                  tid;
};

static void *tsan_queue_hammer(void *arg) {
    struct tsan_worker_ctx *w = (struct tsan_worker_ctx *)arg;
    for (int iter = 0; iter < 15; iter++) {
        struct m2a_queue *q = NULL;
        if (m2a_queue_create(w->dev, 0u, &q) != M2A_OK) {
            continue;
        }
        for (int c = 0; c < 4; c++) {
            struct m2a_bo *cs_bo = NULL;
            if (m2a_bo_alloc(w->dev, 4096u, M2A_BO_CMD_STREAM, true, &cs_bo) != M2A_OK) {
                continue;
            }
            struct m2a_cs cs;
            m2a_cs_init(&cs, cs_bo);
            a7xx_emit_nop(&cs, 1u);

            struct m2a_cmdbuf *cb = NULL;
            m2a_cmdbuf_begin(q, &cb);
            m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs));
            m2a_cmdbuf_attach_bo(cb, w->shared_bo);
            m2a_cmdbuf_use_residency(cb, w->rs);
            m2a_bo_release(cs_bo);

            m2a_cmdbuf_commit(cb, NULL);
            m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
            m2a_cmdbuf_release(cb);
        }
        m2a_queue_destroy(q);
    }
    return NULL;
}

static void test_multiqueue_tsan_concurrency(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct m2a_device_config dcfg = { .bo_pool_max_bytes = 256u * 1024u };
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, &dcfg, &dev) == M2A_OK);

    struct m2a_bo *shared_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_GPU_READ_WRITE, false, &shared_bo) == M2A_OK);

    struct m2a_residency_set *rs = m2a_residency_set_create(dev);
    M2A_ASSERT(rs != NULL);
    M2A_ASSERT(m2a_residency_set_add_bo(rs, shared_bo) == M2A_OK);
    M2A_ASSERT(m2a_residency_set_commit(rs) >= 2u);

    enum { NTHREADS = 6 };
    pthread_t th[NTHREADS];
    struct tsan_worker_ctx wctx[NTHREADS];
    for (uint32_t i = 0u; i < NTHREADS; i++) {
        wctx[i].dev = dev;
        wctx[i].rs = rs;
        wctx[i].shared_bo = shared_bo;
        wctx[i].tid = i;
        M2A_ASSERT(pthread_create(&th[i], NULL, tsan_queue_hammer, &wctx[i]) == 0);
    }
    for (uint32_t i = 0u; i < NTHREADS; i++) {
        pthread_join(th[i], NULL);
    }

    m2a_residency_set_release(rs);
    m2a_bo_release(shared_bo);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_bo_pool_pressure_eviction(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct m2a_device_config dcfg = { .bo_pool_max_bytes = 16384u };
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, &dcfg, &dev) == M2A_OK);

    struct m2a_bo *b1 = NULL, *b2 = NULL, *b3 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_CMD_STREAM, true, &b1) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_CMD_STREAM, true, &b2) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_CMD_STREAM, true, &b3) == M2A_OK);

    m2a_bo_release(b1);
    m2a_bo_release(b2);
    m2a_bo_release(b3);

    struct m2a_bo_pool_stats st;
    m2a_bo_pool_get_stats(dev, &st);
    M2A_ASSERT(st.pooled_bytes <= 16384u);
    M2A_ASSERT(st.evict_count >= 1u);

    uint32_t evicted = m2a_bo_pool_evict(dev, 16384u);
    M2A_ASSERT(evicted >= 1u);
    m2a_bo_pool_get_stats(dev, &st);
    M2A_ASSERT_EQ_U64(st.pooled_bytes, 0u);

    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_bo_pool_logical_size_reuse_and_count_cap(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct m2a_device_config dcfg = { .bo_pool_max_bytes = 64u * 1024u * 1024u };
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, &dcfg, &dev) == M2A_OK);

    const uint32_t flags = M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED;
    struct m2a_bo *b_small = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 240u, flags, true, &b_small) == M2A_OK);
    uint64_t expected_iova = b_small->iova;
    m2a_bo_release(b_small);

    struct m2a_bo *b_larger = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 512u, flags, true, &b_larger) == M2A_OK);
    M2A_ASSERT_EQ_U64(b_larger->iova, expected_iova);
    M2A_ASSERT_EQ_U64(b_larger->logical_size, 512u);

    struct m2a_bo_pool_stats st;
    m2a_bo_pool_get_stats(dev, &st);
    M2A_ASSERT(st.hit_count >= 1u);
    m2a_bo_release(b_larger);

    enum { NUM_SMALL_BOS = 2064 };
    struct m2a_bo *arr[NUM_SMALL_BOS];
    for (uint32_t i = 0u; i < NUM_SMALL_BOS; i++) {
        arr[i] = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_GPU_READ_ONLY, true, &arr[i]) == M2A_OK);
    }
    for (uint32_t i = 0u; i < NUM_SMALL_BOS; i++) {
        m2a_bo_release(arr[i]);
    }

    m2a_bo_pool_get_stats(dev, &st);
    M2A_ASSERT(st.pooled_count <= 2048u);
    M2A_ASSERT(st.evict_count >= (NUM_SMALL_BOS - 2048u));

    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_cmdbuf_transient_slab_alloc_and_rollover(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 1u, &q) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    struct m2a_bo *desc_bo0 = NULL, *desc_bo1 = NULL, *data_bo0 = NULL;
    uint64_t off0 = 0u, off1 = 0u, off2 = 0u;
    void *p0 = NULL, *p1 = NULL, *p2 = NULL;

    M2A_ASSERT(m2a_cmdbuf_alloc_transient(cb, 240u, 64u, M2A_BO_DESC_HEAP,
                                          &desc_bo0, &off0, &p0) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_alloc_transient(cb, 512u, 64u, M2A_BO_DESC_HEAP,
                                          &desc_bo1, &off1, &p1) == M2A_OK);
    M2A_ASSERT(desc_bo0 == desc_bo1);
    M2A_ASSERT_EQ_U64(off0, 0u);
    M2A_ASSERT_EQ_U64(off1, 256u);
    M2A_ASSERT((off1 & 63u) == 0u);
    memset(p0, 0xaa, 240u);
    memset(p1, 0xbb, 512u);

    M2A_ASSERT(m2a_cmdbuf_alloc_transient(cb, 192u, 64u, 0u,
                                          &data_bo0, &off2, &p2) == M2A_OK);
    M2A_ASSERT(data_bo0 != desc_bo0);
    M2A_ASSERT_EQ_U64(off2, 0u);
    memset(p2, 0xcc, 192u);

    /* Force desc slab rollover past 512 KiB */
    struct m2a_bo *desc_bo_roll = NULL;
    uint64_t off_roll = 0u;
    void *p_roll = NULL;
    for (uint32_t i = 0u; i < 8u; i++) {
        M2A_ASSERT(m2a_cmdbuf_alloc_transient(cb, 80000u, 64u, M2A_BO_DESC_HEAP,
                                              &desc_bo_roll, &off_roll, &p_roll) == M2A_OK);
        M2A_ASSERT(p_roll != NULL);
        memset(p_roll, 0x55, 64u);
    }
    M2A_ASSERT(desc_bo_roll != desc_bo0);

    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM | M2A_BO_EXPLICIT_SYNC, true, &cs_bo) == M2A_OK);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    a7xx_emit_nop(&cs, 1u);
    m2a_bo_sync_cache(cs_bo, 0u, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs)) == M2A_OK);
    m2a_bo_release(cs_bo);

    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

struct busy_free_ctx {
    const struct m2a_transport_ops *inner_ops;
    void                           *inner_ctx;
    atomic_bool                     force_busy;
    atomic_uint_fast32_t            busy_free_attempts;
    atomic_uint_fast32_t            success_free_count;
};

static m2a_status_t busy_query_caps(void *v, struct m2a_gpu_caps *out) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    return c->inner_ops->query_caps(c->inner_ctx, out);
}
static m2a_status_t busy_bo_alloc(void *v, uint64_t b, uint32_t f, struct m2a_bo *o) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    return c->inner_ops->bo_alloc(c->inner_ctx, b, f, o);
}
static m2a_status_t busy_bo_vma_map(void *v, struct m2a_bo *bo, uint64_t off,
                                    uint64_t iova, uint64_t sz, uint32_t prot) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    return c->inner_ops->bo_vma_map(c->inner_ctx, bo, off, iova, sz, prot);
}
static void busy_bo_vma_unmap(void *v, struct m2a_bo *bo, uint64_t iova, uint64_t sz) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    if (!atomic_load_explicit(&c->force_busy, memory_order_acquire)) {
        c->inner_ops->bo_vma_unmap(c->inner_ctx, bo, iova, sz);
    }
}
static void *busy_bo_cpu_map(void *v, struct m2a_bo *bo) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    return c->inner_ops->bo_cpu_map(c->inner_ctx, bo);
}
static void busy_bo_cpu_unmap(void *v, struct m2a_bo *bo) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    c->inner_ops->bo_cpu_unmap(c->inner_ctx, bo);
}
static void busy_bo_sync_cache(void *v, struct m2a_bo *bo, uint64_t off, uint64_t bytes, uint32_t dir) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    if (c->inner_ops->bo_sync_cache) {
        c->inner_ops->bo_sync_cache(c->inner_ctx, bo, off, bytes, dir);
    }
}
static void busy_bo_free(void *v, struct m2a_bo *bo) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    if (atomic_load_explicit(&c->force_busy, memory_order_acquire)) {
        atomic_fetch_add_explicit(&c->busy_free_attempts, 1u, memory_order_acq_rel);
        bo->free_busy = true;
        return;
    }
    atomic_fetch_add_explicit(&c->success_free_count, 1u, memory_order_acq_rel);
    bo->free_busy = false;
    c->inner_ops->bo_free(c->inner_ctx, bo);
}
static m2a_status_t busy_queue_create(void *v, uint32_t p, uint32_t *qs, uint64_t *qid) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    return c->inner_ops->queue_create(c->inner_ctx, p, qs, qid);
}
static void busy_queue_destroy(void *v, uint32_t qs, uint64_t qid) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    c->inner_ops->queue_destroy(c->inner_ctx, qs, qid);
}
static m2a_status_t busy_submit(void *v, uint64_t qid, const struct m2a_ib *ibs, uint32_t n,
                                const struct m2a_sync_point *w, uint32_t wc,
                                const struct m2a_sync_point *sig, uint32_t sc, uint64_t *f) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    return c->inner_ops->submit(c->inner_ctx, qid, ibs, n, w, wc, sig, sc, f);
}
static m2a_status_t busy_wait_fence(void *v, uint64_t qid, uint64_t f, uint64_t t) {
    struct busy_free_ctx *c = (struct busy_free_ctx *)v;
    return c->inner_ops->wait_fence(c->inner_ctx, qid, f, t);
}

static void test_bo_free_busy_quarantine_and_deferred_drain(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct busy_free_ctx bctx;
    memset(&bctx, 0, sizeof(bctx));
    bctx.inner_ops = fake_ops;
    bctx.inner_ctx = fake_ctx;
    atomic_init(&bctx.force_busy, true);
    atomic_init(&bctx.busy_free_attempts, 0u);
    atomic_init(&bctx.success_free_count, 0u);

    struct m2a_transport_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.query_caps = busy_query_caps;
    ops.bo_alloc = busy_bo_alloc;
    ops.bo_vma_map = busy_bo_vma_map;
    ops.bo_vma_unmap = busy_bo_vma_unmap;
    ops.bo_cpu_map = busy_bo_cpu_map;
    ops.bo_cpu_unmap = busy_bo_cpu_unmap;
    ops.bo_sync_cache = busy_bo_sync_cache;
    ops.bo_free = busy_bo_free;
    ops.queue_create = busy_queue_create;
    ops.queue_destroy = busy_queue_destroy;
    ops.submit = busy_submit;
    ops.wait_fence = busy_wait_fence;

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(&ops, &bctx, NULL, &dev) == M2A_OK);

    struct m2a_bo *b1 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_GPU_READ_WRITE, false, &b1) == M2A_OK);
    uint64_t quarantined_iova = b1->iova;
    m2a_bo_release(b1);

    M2A_ASSERT_EQ_U64(atomic_load_explicit(&bctx.busy_free_attempts, memory_order_acquire), 1u);
    M2A_ASSERT_EQ_U64(atomic_load_explicit(&bctx.success_free_count, memory_order_acquire), 0u);

    /* Next allocation MUST NOT collide with quarantined_iova while free_busy is active */
    struct m2a_bo *b2 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_GPU_READ_WRITE, false, &b2) == M2A_OK);
    M2A_ASSERT(b2->iova != quarantined_iova);

    /* Unblock BO_FREE and drain deferred list -> VMA is reclaimed and reused cleanly */
    atomic_store_explicit(&bctx.force_busy, false, memory_order_release);
    uint32_t drained = m2a_bo_pool_drain_deferred(dev, true);
    M2A_ASSERT_EQ_U64(drained, 1u);
    M2A_ASSERT_EQ_U64(atomic_load_explicit(&bctx.success_free_count, memory_order_acquire), 1u);

    m2a_bo_release(b2);
    M2A_ASSERT_EQ_U64(atomic_load_explicit(&bctx.success_free_count, memory_order_acquire), 2u);

    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

struct defer_gate_ctx {
    const struct m2a_transport_ops *inner_ops;
    void                           *inner_ctx;
    struct m2a_device              *dev;
    pthread_mutex_t                 mu;
    pthread_cond_t                  cv;
    bool                            release_fence;
    atomic_bool                     saw_inflight_in_submit;
    atomic_uint                     bo_free_calls;
    atomic_bool                     inject_busy_on_first_free;
    atomic_bool                     first_free_done;
};

static m2a_status_t delayed_query_caps(void *v, struct m2a_gpu_caps *out) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    return g->inner_ops->query_caps(g->inner_ctx, out);
}
static m2a_status_t delayed_bo_alloc(void *v, uint64_t b, uint32_t f, struct m2a_bo *o) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    return g->inner_ops->bo_alloc(g->inner_ctx, b, f, o);
}
static m2a_status_t delayed_bo_vma_map(void *v, struct m2a_bo *bo, uint64_t off,
                                       uint64_t iova, uint64_t sz, uint32_t prot) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    return g->inner_ops->bo_vma_map(g->inner_ctx, bo, off, iova, sz, prot);
}
static void delayed_bo_vma_unmap(void *v, struct m2a_bo *bo, uint64_t iova, uint64_t sz) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    g->inner_ops->bo_vma_unmap(g->inner_ctx, bo, iova, sz);
}
static void *delayed_bo_cpu_map(void *v, struct m2a_bo *bo) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    return g->inner_ops->bo_cpu_map(g->inner_ctx, bo);
}
static void delayed_bo_cpu_unmap(void *v, struct m2a_bo *bo) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    g->inner_ops->bo_cpu_unmap(g->inner_ctx, bo);
}
static void delayed_bo_sync_cache(void *v, struct m2a_bo *bo, uint64_t off, uint64_t bytes, uint32_t dir) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    if (g->inner_ops->bo_sync_cache) {
        g->inner_ops->bo_sync_cache(g->inner_ctx, bo, off, bytes, dir);
    }
}
static void delayed_bo_free(void *v, struct m2a_bo *bo) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    unsigned n = atomic_fetch_add_explicit(&g->bo_free_calls, 1u, memory_order_acq_rel);
    bool first_busy = false;
    if (n == 0u &&
        atomic_exchange_explicit(&g->inject_busy_on_first_free, false, memory_order_acq_rel) &&
        g->dev) {
        atomic_fetch_add_explicit(&g->dev->total_in_flight, 1u, memory_order_acq_rel);
        first_busy = true;
    }
    g->inner_ops->bo_free(g->inner_ctx, bo);
    if (first_busy) {
        atomic_store_explicit(&g->first_free_done, true, memory_order_release);
    }
}
static m2a_status_t delayed_queue_create(void *v, uint32_t p, uint32_t *qs, uint64_t *qid) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    return g->inner_ops->queue_create(g->inner_ctx, p, qs, qid);
}
static void delayed_queue_destroy(void *v, uint32_t qs, uint64_t qid) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    g->inner_ops->queue_destroy(g->inner_ctx, qs, qid);
}
static m2a_status_t delayed_submit(void *v, uint64_t qid, const struct m2a_ib *ibs, uint32_t n,
                                   const struct m2a_sync_point *w, uint32_t wc,
                                   const struct m2a_sync_point *sig, uint32_t sc, uint64_t *f) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    if (g->dev && atomic_load_explicit(&g->dev->total_in_flight, memory_order_acquire) >= 1u) {
        atomic_store_explicit(&g->saw_inflight_in_submit, true, memory_order_release);
    }
    return g->inner_ops->submit(g->inner_ctx, qid, ibs, n, w, wc, sig, sc, f);
}
static m2a_status_t delayed_wait_fence(void *v, uint64_t qid, uint64_t f, uint64_t t) {
    struct defer_gate_ctx *g = (struct defer_gate_ctx *)v;
    pthread_mutex_lock(&g->mu);
    while (!g->release_fence) {
        pthread_cond_wait(&g->cv, &g->mu);
    }
    pthread_mutex_unlock(&g->mu);
    return g->inner_ops->wait_fence(g->inner_ctx, qid, f, t);
}

static void test_deferred_free_while_in_flight_drains_on_idle(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct defer_gate_ctx g;
    memset(&g, 0, sizeof(g));
    g.inner_ops = fake_ops;
    g.inner_ctx = fake_ctx;
    pthread_mutex_init(&g.mu, NULL);
    pthread_cond_init(&g.cv, NULL);
    g.release_fence = false;

    struct m2a_transport_ops gops;
    memset(&gops, 0, sizeof(gops));
    gops.query_caps = delayed_query_caps;
    gops.bo_alloc = delayed_bo_alloc;
    gops.bo_vma_map = delayed_bo_vma_map;
    gops.bo_vma_unmap = delayed_bo_vma_unmap;
    gops.bo_cpu_map = delayed_bo_cpu_map;
    gops.bo_cpu_unmap = delayed_bo_cpu_unmap;
    gops.bo_sync_cache = delayed_bo_sync_cache;
    gops.bo_free = delayed_bo_free;
    gops.queue_create = delayed_queue_create;
    gops.queue_destroy = delayed_queue_destroy;
    gops.submit = delayed_submit;
    gops.wait_fence = delayed_wait_fence;

    struct m2a_device_config dcfg = { .bo_pool_max_bytes = 64u * 1024u * 1024u };
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(&gops, &g, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM | M2A_BO_EXPLICIT_SYNC, true, &cs_bo) == M2A_OK);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    a7xx_emit_nop(&cs, 1u);
    m2a_bo_sync_cache(cs_bo, 0u, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs)) == M2A_OK);
    m2a_bo_release(cs_bo);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);

    /* Release an unrelated retired non-pooled BO while GPU CB is in flight -> deferred! */
    struct m2a_bo *unrel = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_GPU_READ_WRITE, false, &unrel) == M2A_OK);
    m2a_bo_release(unrel);
    pthread_mutex_lock(&dev->bo_pool.lock);
    M2A_ASSERT_EQ_U64(dev->bo_pool.deferred_count, 1u);
    pthread_mutex_unlock(&dev->bo_pool.lock);

    /* Let CB finish -> retire worker drains deferred list automatically when idle */
    pthread_mutex_lock(&g.mu);
    g.release_fence = true;
    pthread_cond_broadcast(&g.cv);
    pthread_mutex_unlock(&g.mu);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    M2A_ASSERT(m2a_device_wait_idle(dev) == M2A_OK);
    (void)m2a_bo_pool_drain_deferred(dev, false);
    pthread_mutex_lock(&dev->bo_pool.lock);
    M2A_ASSERT_EQ_U64(dev->bo_pool.deferred_count, 0u);
    pthread_mutex_unlock(&dev->bo_pool.lock);

    pthread_cond_destroy(&g.cv);
    pthread_mutex_destroy(&g.mu);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_render_draw_skipped_on_encode_failed(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    struct m2a_bo *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 64u * 64u * 4u, M2A_BO_GPU_READ_WRITE, true, &rt_bo) == M2A_OK);
    struct m2a_bo *sh_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_SHADER, true, &sh_bo) == M2A_OK);

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u;
    rp.height = 64u;
    rp.color_count = 1u;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.chip = m2a_device_chip_info(dev);

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);

    struct a7xx_graphics_pipeline pipe;
    memset(&pipe, 0, sizeof(pipe));
    pipe.vs_bo = sh_bo;
    pipe.fs_bo = sh_bo;
    pipe.prim_type = A7XX_PRIM_TRILIST;
    pipe.mrt_count = 1u;
    pipe.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    a7xx_render_bind_pipeline(enc, &pipe);

    uint32_t before_dw = enc->use_gmem ? m2a_cs_dwords(&enc->draw_cs) : m2a_cs_dwords(enc->cs);
    enc->encode_failed = true;
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t after_dw = enc->use_gmem ? m2a_cs_dwords(&enc->draw_cs) : m2a_cs_dwords(enc->cs);
    M2A_ASSERT_EQ_U64(after_dw, before_dw);

    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    m2a_bo_release(sh_bo);
    m2a_bo_release(rt_bo);
    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_deferred_drain_stops_when_concurrent_submit_starts(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct defer_gate_ctx g;
    memset(&g, 0, sizeof(g));
    g.inner_ops = fake_ops;
    g.inner_ctx = fake_ctx;
    pthread_mutex_init(&g.mu, NULL);
    pthread_cond_init(&g.cv, NULL);
    g.release_fence = false;
    atomic_init(&g.saw_inflight_in_submit, false);
    atomic_init(&g.bo_free_calls, 0u);
    atomic_init(&g.inject_busy_on_first_free, false);
    atomic_init(&g.first_free_done, false);

    struct m2a_transport_ops gops;
    memset(&gops, 0, sizeof(gops));
    gops.query_caps = delayed_query_caps;
    gops.bo_alloc = delayed_bo_alloc;
    gops.bo_vma_map = delayed_bo_vma_map;
    gops.bo_vma_unmap = delayed_bo_vma_unmap;
    gops.bo_cpu_map = delayed_bo_cpu_map;
    gops.bo_cpu_unmap = delayed_bo_cpu_unmap;
    gops.bo_sync_cache = delayed_bo_sync_cache;
    gops.bo_free = delayed_bo_free;
    gops.queue_create = delayed_queue_create;
    gops.queue_destroy = delayed_queue_destroy;
    gops.submit = delayed_submit;
    gops.wait_fence = delayed_wait_fence;

    struct m2a_device_config dcfg = { .bo_pool_max_bytes = 64u * 1024u * 1024u };
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(&gops, &g, &dcfg, &dev) == M2A_OK);
    g.dev = dev;
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM | M2A_BO_EXPLICIT_SYNC, true, &cs_bo) == M2A_OK);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    a7xx_emit_nop(&cs, 1u);
    m2a_bo_sync_cache(cs_bo, 0u, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs)) == M2A_OK);
    m2a_bo_release(cs_bo);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(atomic_load_explicit(&g.saw_inflight_in_submit, memory_order_acquire));

    /* Release 3 retired non-pooled BOs while CB is in flight -> all 3 deferred. */
    for (uint32_t i = 0u; i < 3u; i++) {
        struct m2a_bo *unrel = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_GPU_READ_WRITE, false, &unrel) == M2A_OK);
        m2a_bo_release(unrel);
    }
    pthread_mutex_lock(&dev->bo_pool.lock);
    M2A_ASSERT_EQ_U64(dev->bo_pool.deferred_count, 3u);
    pthread_mutex_unlock(&dev->bo_pool.lock);

    /* Simulate a new submission starting immediately after the 1st BO free in the batch. */
    atomic_store_explicit(&g.inject_busy_on_first_free, true, memory_order_release);
    pthread_mutex_lock(&g.mu);
    g.release_fence = true;
    pthread_cond_broadcast(&g.cv);
    pthread_mutex_unlock(&g.mu);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);
    while (!atomic_load_explicit(&g.first_free_done, memory_order_acquire)) {
    }

    /* Barrier CB on the single FIFO retire worker guarantees CB1's drain returned. */
    struct m2a_cmdbuf *cb2 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb2) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb2, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb2, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb2);
    M2A_ASSERT(m2a_device_wait_idle(dev) == M2A_OK);

    /* 1st BO freed, remaining 2 re-deferred mid-batch because total_in_flight became > 0. */
    M2A_ASSERT_EQ_U64(atomic_load_explicit(&g.bo_free_calls, memory_order_acquire), 1u);
    pthread_mutex_lock(&dev->bo_pool.lock);
    M2A_ASSERT_EQ_U64(dev->bo_pool.deferred_count, 2u);
    pthread_mutex_unlock(&dev->bo_pool.lock);
    M2A_ASSERT_EQ_U64(m2a_bo_pool_drain_deferred(dev, false), 0u);

    /* Once concurrent submission completes (total_in_flight -> 0), remaining 2 drain cleanly. */
    atomic_fetch_sub_explicit(&dev->total_in_flight, 1u, memory_order_acq_rel);
    M2A_ASSERT_EQ_U64(m2a_bo_pool_drain_deferred(dev, false), 2u);
    M2A_ASSERT_EQ_U64(atomic_load_explicit(&g.bo_free_calls, memory_order_acquire), 3u);
    pthread_mutex_lock(&dev->bo_pool.lock);
    M2A_ASSERT_EQ_U64(dev->bo_pool.deferred_count, 0u);
    pthread_mutex_unlock(&dev->bo_pool.lock);

    pthread_cond_destroy(&g.cv);
    pthread_mutex_destroy(&g.mu);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_bo_pool_evict_ex_nonblocking_while_inflight(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct defer_gate_ctx g;
    memset(&g, 0, sizeof(g));
    g.inner_ops = fake_ops;
    g.inner_ctx = fake_ctx;
    pthread_mutex_init(&g.mu, NULL);
    pthread_cond_init(&g.cv, NULL);
    g.release_fence = true;
    atomic_init(&g.bo_free_calls, 0u);

    struct m2a_transport_ops gops;
    memset(&gops, 0, sizeof(gops));
    gops.query_caps = delayed_query_caps;
    gops.bo_alloc = delayed_bo_alloc;
    gops.bo_vma_map = delayed_bo_vma_map;
    gops.bo_vma_unmap = delayed_bo_vma_unmap;
    gops.bo_cpu_map = delayed_bo_cpu_map;
    gops.bo_cpu_unmap = delayed_bo_cpu_unmap;
    gops.bo_sync_cache = delayed_bo_sync_cache;
    gops.bo_free = delayed_bo_free;
    gops.queue_create = delayed_queue_create;
    gops.queue_destroy = delayed_queue_destroy;
    gops.submit = delayed_submit;
    gops.wait_fence = delayed_wait_fence;

    struct m2a_device_config dcfg = { .bo_pool_max_bytes = 64u * 1024u * 1024u };
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(&gops, &g, &dcfg, &dev) == M2A_OK);
    g.dev = dev;

    struct m2a_bo *b0 = NULL, *b1 = NULL, *b2 = NULL, *b3 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_GPU_READ_WRITE, true, &b0) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_GPU_READ_WRITE, true, &b1) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_GPU_READ_WRITE, true, &b2) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 8192u, M2A_BO_GPU_READ_WRITE, true, &b3) == M2A_OK);
    m2a_bo_release(b0);
    m2a_bo_release(b1);
    m2a_bo_release(b2);
    m2a_bo_release(b3);

    struct m2a_bo_pool_stats st;
    m2a_bo_pool_get_stats(dev, &st);
    M2A_ASSERT_EQ_U64(st.pooled_count, 4u);

    /* With GPU work in flight, stop_if_busy=true moves target BOs to deferred without bo_free. */
    atomic_store_explicit(&dev->total_in_flight, 1u, memory_order_release);
    uint32_t freed_nonblock = m2a_bo_pool_evict_ex(dev, 16384u, true);
    M2A_ASSERT_EQ_U64(freed_nonblock, 0u);
    M2A_ASSERT_EQ_U64(atomic_load_explicit(&g.bo_free_calls, memory_order_acquire), 0u);
    m2a_bo_pool_get_stats(dev, &st);
    M2A_ASSERT_EQ_U64(st.pooled_count, 2u);
    pthread_mutex_lock(&dev->bo_pool.lock);
    M2A_ASSERT_EQ_U64(dev->bo_pool.deferred_count, 2u);
    pthread_mutex_unlock(&dev->bo_pool.lock);

    /* Once idle, drain_deferred frees the 2 deferred BOs cleanly. */
    atomic_store_explicit(&dev->total_in_flight, 0u, memory_order_release);
    M2A_ASSERT_EQ_U64(m2a_bo_pool_drain_deferred(dev, false), 2u);
    M2A_ASSERT_EQ_U64(atomic_load_explicit(&g.bo_free_calls, memory_order_acquire), 2u);

    /* With stop_if_busy=false even while total_in_flight==1, remaining pooled BOs free immediately. */
    atomic_store_explicit(&dev->total_in_flight, 1u, memory_order_release);
    M2A_ASSERT_EQ_U64(m2a_bo_pool_evict_ex(dev, 0u, false), 2u);
    M2A_ASSERT_EQ_U64(atomic_load_explicit(&g.bo_free_calls, memory_order_acquire), 4u);
    atomic_store_explicit(&dev->total_in_flight, 0u, memory_order_release);

    pthread_cond_destroy(&g.cv);
    pthread_mutex_destroy(&g.mu);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

void run_epoch_qslot_and_retire_tests(void) {
    M2A_RUN_TEST(test_bo_destruction_order);
    M2A_RUN_TEST(test_bo_pool_pressure_eviction);
    M2A_RUN_TEST(test_bo_pool_evict_ex_nonblocking_while_inflight);
    M2A_RUN_TEST(test_bo_pool_logical_size_reuse_and_count_cap);
    M2A_RUN_TEST(test_bo_free_busy_quarantine_and_deferred_drain);
    M2A_RUN_TEST(test_deferred_free_while_in_flight_drains_on_idle);
    M2A_RUN_TEST(test_deferred_drain_stops_when_concurrent_submit_starts);
    M2A_RUN_TEST(test_render_draw_skipped_on_encode_failed);
    M2A_RUN_TEST(test_cmdbuf_transient_slab_alloc_and_rollover);
    M2A_RUN_TEST(test_qslot_reuse_never_resets_retired_epoch);
    M2A_RUN_TEST(test_retire_worker_strict_order);
    M2A_RUN_TEST(test_multiqueue_tsan_concurrency);
}
