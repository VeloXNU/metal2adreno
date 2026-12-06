#include "m2a/m2a.h"
#include "hw/a7xx/a7xx_pm4.h"
#include "hw/a7xx/a7xx_render.h"
#include "m2a_test_harness.h"
#include "test_suites.h"

#include <pthread.h>
#include <string.h>

static void test_desc_heap_never_moving_base_and_epoch_reclaim(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, NULL, &dev) == M2A_OK);

    struct m2a_desc_heap_config tcfg = {
        .kind = M2A_DESC_HEAP_TEXTURE,
        .max_slots = 512u,
        .chunk_slots = 64u,
    };
    struct m2a_desc_heap *tex_heap = NULL;
    M2A_ASSERT(m2a_desc_heap_create(dev, &tcfg, &tex_heap) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_desc_heap_slot_stride(tex_heap), 64u);

    uint64_t base0 = m2a_desc_heap_base_iova(tex_heap);
    M2A_ASSERT(base0 != 0u);

    /* Grow across multiple demand-mapped VMA chunks -> base_iova MUST NEVER MOVE */
    uint64_t ids[200];
    for (uint32_t i = 0u; i < 200u; i++) {
        M2A_ASSERT(m2a_desc_heap_alloc_slot(tex_heap, &ids[i]) == M2A_OK);
        uint32_t payload[16];
        memset(payload, (int)(i + 1u), sizeof(payload));
        M2A_ASSERT(m2a_desc_heap_write_slot(tex_heap, ids[i], payload, sizeof(payload)) == M2A_OK);
        M2A_ASSERT_EQ_U64(m2a_desc_heap_base_iova(tex_heap), base0);
    }
    M2A_ASSERT(m2a_desc_heap_mapped_slots(tex_heap) >= 200u);
    M2A_ASSERT(m2a_desc_heap_consume_inval_dirty(tex_heap) == true);
    M2A_ASSERT(m2a_desc_heap_consume_inval_dirty(tex_heap) == false);

    /* Epoch-gated delayed slot reclamation */
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, true, &cs_bo) == M2A_OK);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    a7xx_emit_nop(&cs, 1u);

    uint64_t target_id = ids[5];
    uint32_t target_idx = (uint32_t)(target_id & 0xffffffffu);
    uint32_t target_gen = (uint32_t)(target_id >> 32);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_use_desc_heap(cb, tex_heap) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_defer_heap_slot(cb, tex_heap, target_id) == M2A_OK);

    /* Before commit/retire, ID is valid */
    M2A_ASSERT(m2a_desc_heap_validate_id(tex_heap, target_id));
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(cs_bo);

    /* After CB retires, old gen_tag must be rejected and slot idx reused with bumped gen_tag */
    M2A_ASSERT(!m2a_desc_heap_validate_id(tex_heap, target_id));
    uint64_t next_id = 0u;
    M2A_ASSERT(m2a_desc_heap_alloc_slot(tex_heap, &next_id) == M2A_OK);
    M2A_ASSERT_EQ_U64((uint32_t)(next_id & 0xffffffffu), target_idx);
    M2A_ASSERT_EQ_U64((uint32_t)(next_id >> 32), target_gen + 1u);

    /* Also test non-CLIENT_IOVA fixed-cap sampler heap */
    struct m2a_fake_a750_config kgsl_cfg = {
        .va_bits = 36u,
        .host_page_size = 4096u,
        .client_iova = false,
        .io_coherent = false,
        .post_submit_note = false,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *kgsl_ops = NULL;
    void *kgsl_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&kgsl_cfg, &kgsl_ops, &kgsl_ctx) == M2A_OK);
    struct m2a_device *kdev = NULL;
    M2A_ASSERT(m2a_device_create(kgsl_ops, kgsl_ctx, NULL, &kdev) == M2A_OK);

    struct m2a_desc_heap_config scfg = {
        .kind = M2A_DESC_HEAP_SAMPLER,
        .max_slots = 256u,
        .chunk_slots = 256u,
    };
    struct m2a_desc_heap *samp_heap = NULL;
    M2A_ASSERT(m2a_desc_heap_create(kdev, &scfg, &samp_heap) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_desc_heap_slot_stride(samp_heap), 16u);
    M2A_ASSERT(m2a_desc_heap_base_iova(samp_heap) != 0u);

    m2a_desc_heap_destroy(samp_heap);
    m2a_device_destroy(kdev);
    m2a_fake_a750_destroy(kgsl_ctx);

    m2a_queue_destroy(q);
    m2a_desc_heap_destroy(tex_heap);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

struct cb_hazard_thread_arg {
    struct m2a_queue *q;
    struct m2a_bo    *shared_rt;
};

static void *parallel_cb_record(void *arg) {
    struct cb_hazard_thread_arg *a = (struct cb_hazard_thread_arg *)arg;
    for (int i = 0; i < 20; i++) {
        struct m2a_cmdbuf *cb = NULL;
        if (m2a_cmdbuf_begin(a->q, &cb) != M2A_OK) {
            abort();
        }
        struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);
        /* Record writes & reads in CB-local arena (NEVER mutating shared_rt!) */
        m2a_flush_record_write(fst, a->shared_rt, M2A_FLUSH_CCU_COLOR);
        uint32_t need = m2a_flush_consume_read(fst, a->shared_rt, M2A_INVAL_UCHE);
        if (need != (M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE)) {
            abort();
        }
        /* Second read without intervening write coalesces to 0 */
        if (m2a_flush_consume_read(fst, a->shared_rt, M2A_INVAL_UCHE) != 0u) {
            abort();
        }
        /* Another write left unconsumed -> CB-end unconditional flush catches it */
        m2a_flush_record_write(fst, a->shared_rt, M2A_FLUSH_CCU_DEPTH);
        uint32_t end_flush = m2a_flush_collect_cb_end(fst);
        if ((end_flush & M2A_FLUSH_CCU_DEPTH) == 0u) {
            abort();
        }

        m2a_cmdbuf_commit(cb, NULL);
        m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
        m2a_cmdbuf_release(cb);
    }
    return NULL;
}

static void test_per_cb_hazard_coalescing_and_thread_isolation(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, NULL, &dev) == M2A_OK);

    struct m2a_bo *shared_rt = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 65536u, M2A_BO_GPU_READ_WRITE, false, &shared_rt) == M2A_OK);

    struct m2a_queue *q0 = NULL, *q1 = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q0) == M2A_OK);
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q1) == M2A_OK);

    struct cb_hazard_thread_arg a0 = { q0, shared_rt };
    struct cb_hazard_thread_arg a1 = { q1, shared_rt };
    pthread_t t0, t1;
    M2A_ASSERT(pthread_create(&t0, NULL, parallel_cb_record, &a0) == 0);
    M2A_ASSERT(pthread_create(&t1, NULL, parallel_cb_record, &a1) == 0);
    pthread_join(t0, NULL);
    pthread_join(t1, NULL);

    m2a_queue_destroy(q0);
    m2a_queue_destroy(q1);
    m2a_bo_release(shared_rt);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_w52_inline_cb_end_flush_single_ib(void) {
    const struct m2a_transport_ops *fake_ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(NULL, &fake_ops, &fake_ctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(fake_ops, fake_ctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    /* 1. Direct m2a_cs_init_external + m2a_cmdbuf_try_append_last_ib sanity & bounds check */
    uint32_t ext_dw[16];
    struct m2a_cs ecs;
    M2A_ASSERT(m2a_cs_init_external(&ecs, ext_dw, 16u) == M2A_OK);
    M2A_ASSERT(ecs.bo == NULL);
    a7xx_emit_nop(&ecs, 2u);
    M2A_ASSERT_EQ_U64(m2a_cs_dwords(&ecs), 3u);

    struct m2a_bo *small_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL,
                            M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                            true, &small_bo) == M2A_OK);
    struct m2a_cs scs;
    M2A_ASSERT(m2a_cs_init(&scs, small_bo) == M2A_OK);
    a7xx_emit_nop(&scs, 1u);

    struct m2a_cmdbuf *cb0 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb0) == M2A_OK);
    M2A_ASSERT(!m2a_cmdbuf_try_append_last_ib(cb0, ext_dw, 3u)); /* no IB yet */
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb0, small_bo, m2a_cs_dwords(&scs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_try_append_last_ib(cb0, ext_dw, 3u));
    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb0), 1u);
    M2A_ASSERT_EQ_U64(m2a_cmdbuf_total_dwords(cb0), 5u);
    M2A_ASSERT(!m2a_cmdbuf_try_append_last_ib(cb0, ext_dw, 2048u)); /* exceeds BO size */
    m2a_cmdbuf_release(cb0);
    m2a_bo_release(small_bo);

    /* 2. Single-RP CB with a7xx_cb_ensure_end_flush commits cleanly with ib_count == 1 (no coalescing BO) */
    struct m2a_bo *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 64u * 64u * 4u, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u;
    rp.height = 64u;
    rp.color_count = 1u;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    a7xx_cb_ensure_end_flush(cb);
    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb), 1u);

    struct m2a_bo_pool_stats ps_before, ps_after;
    m2a_bo_pool_get_stats(dev, &ps_before);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_bo_pool_get_stats(dev, &ps_after);
    M2A_ASSERT_EQ_U64(ps_after.hit_count, ps_before.hit_count);
    M2A_ASSERT_EQ_U64(ps_after.miss_count, ps_before.miss_count);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_last_submit_ib_count(fake_ctx), 1u);

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fake_ctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

void run_desc_heap_and_flush_tests(void) {
    M2A_RUN_TEST(test_desc_heap_never_moving_base_and_epoch_reclaim);
    M2A_RUN_TEST(test_per_cb_hazard_coalescing_and_thread_isolation);
    M2A_RUN_TEST(test_w52_inline_cb_end_flush_single_ib);
}
