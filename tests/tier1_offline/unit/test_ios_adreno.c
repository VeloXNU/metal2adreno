#include "m2a/m2a.h"
#include "m2a/m2a_ios_abi.h"
#include "hw/adreno/adreno_pm4.h"
#include "m2a_test_harness.h"
#include "test_suites.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static void test_ios_service_and_env_config(void) {
    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;

    const char *prev_svc = getenv(M2A_IOS_ENV_SERVICE);
    const char *prev_open = getenv(M2A_IOS_ENV_OPEN_TYPE);
    char saved_svc[128];
    char saved_open[64];
    bool had_svc = (prev_svc != NULL);
    bool had_open = (prev_open != NULL);
    if (had_svc) {
        snprintf(saved_svc, sizeof(saved_svc), "%s", prev_svc);
    }
    if (had_open) {
        snprintf(saved_open, sizeof(saved_open), "%s", prev_open);
    }

    (void)unsetenv(M2A_IOS_ENV_SERVICE);
    (void)unsetenv(M2A_IOS_ENV_OPEN_TYPE);

    M2A_ASSERT(m2a_ios_adreno_create(NULL, &ops, &ctx) == M2A_OK);
    M2A_ASSERT(strcmp(m2a_ios_adreno_service_name(ctx), M2A_IOS_DEFAULT_SERVICE) == 0);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_open_type(ctx), 0u);
    m2a_ios_adreno_destroy(ctx);

    (void)setenv(M2A_IOS_ENV_SERVICE, "GenericGPUUserClient", 1);
    (void)setenv(M2A_IOS_ENV_OPEN_TYPE, "3", 1);
    ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(NULL, &ops, &ctx) == M2A_OK);
    M2A_ASSERT(strcmp(m2a_ios_adreno_service_name(ctx), "GenericGPUUserClient") == 0);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_open_type(ctx), 3u);
    m2a_ios_adreno_destroy(ctx);

    if (had_svc) {
        (void)setenv(M2A_IOS_ENV_SERVICE, saved_svc, 1);
    } else {
        (void)unsetenv(M2A_IOS_ENV_SERVICE);
    }
    if (had_open) {
        (void)setenv(M2A_IOS_ENV_OPEN_TYPE, saved_open, 1);
    } else {
        (void)unsetenv(M2A_IOS_ENV_OPEN_TYPE);
    }
}

static void test_ios_abi_submit_packing(void) {
    const struct m2a_ib ibs[2] = {
        { .iova = 0x12000000ULL, .dwords = 16u, .flags = 1u },
        { .iova = 0x12004000ULL, .dwords = 32u, .flags = 2u },
    };
    const struct m2a_sync_point waits[1] = {
        { .sync_id = 77ULL, .value = 3ULL },
    };
    const struct m2a_sync_point signals[1] = {
        { .sync_id = 88ULL, .value = 9ULL },
    };

    size_t need = 0u;
    M2A_ASSERT(m2a_ios_pack_submit_payload(5u, ibs, 2u, waits, 1u, signals, 1u,
                                           NULL, 0u, &need) == M2A_OK);
    size_t expected = sizeof(struct m2a_ios_abi_submit_hdr) +
                      2u * sizeof(struct m2a_ios_abi_ib_desc) +
                      sizeof(struct m2a_ios_abi_sync_desc) +
                      sizeof(struct m2a_ios_abi_sync_desc);
    M2A_ASSERT_EQ_U64(need, expected);

    uint8_t small[16];
    size_t written = 0u;
    M2A_ASSERT(m2a_ios_pack_submit_payload(5u, ibs, 2u, waits, 1u, signals, 1u,
                                           small, sizeof(small), &written) == M2A_ERR_BOUNDS);

    uint8_t buf[256];
    memset(buf, 0, sizeof(buf));
    M2A_ASSERT(m2a_ios_pack_submit_payload(5u, ibs, 2u, waits, 1u, signals, 1u,
                                           buf, sizeof(buf), &written) == M2A_OK);
    M2A_ASSERT_EQ_U64(written, expected);

    struct m2a_ios_abi_submit_hdr hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    M2A_ASSERT_EQ_U64(hdr.qid, 5u);
    M2A_ASSERT_EQ_U64(hdr.ib_count, 2u);
    M2A_ASSERT_EQ_U64(hdr.wait_count, 1u);
    M2A_ASSERT_EQ_U64(hdr.signal_count, 1u);

    struct m2a_ios_abi_ib_desc d1;
    memcpy(&d1, buf + sizeof(hdr) + sizeof(struct m2a_ios_abi_ib_desc), sizeof(d1));
    M2A_ASSERT_EQ_U64(d1.iova, 0x12004000ULL);
    M2A_ASSERT_EQ_U64(d1.dwords, 32u);
    M2A_ASSERT_EQ_U64(d1.flags, 2u);

    /* Integer overflow protection */
    M2A_ASSERT(m2a_ios_pack_submit_payload(5u, ibs, UINT32_MAX, NULL, 0u, NULL, 0u,
                                           NULL, 0u, &need) == M2A_ERR_OVERFLOW);
}

struct ios_spy_state {
    uint32_t open_calls;
    uint32_t close_calls;
    uint32_t seen_selectors[64];
    uint32_t seen_count;
    uint32_t map_calls;
    uint32_t unmap_calls;
    bool     fail_submit;
    uint64_t next_bo;
    uint64_t next_qid;
    uint64_t next_fence;
    uint8_t  scratch[8192];
};

static int32_t spy_open(void *u, const char *svc, uint32_t open_t, uint64_t *out_conn) {
    struct ios_spy_state *s = (struct ios_spy_state *)u;
    (void)svc;
    (void)open_t;
    s->open_calls++;
    *out_conn = 0x2002ULL;
    return 0;
}

static int32_t spy_close(void *u, uint64_t conn) {
    struct ios_spy_state *s = (struct ios_spy_state *)u;
    (void)conn;
    s->close_calls++;
    return 0;
}

static int32_t spy_call_method(void *u, uint64_t conn, uint32_t sel,
                               const uint64_t *is, uint32_t isc,
                               const void *ist, size_t issz,
                               uint64_t *os, uint32_t *osc,
                               void *ost, size_t *ossz) {
    struct ios_spy_state *s = (struct ios_spy_state *)u;
    (void)conn;
    (void)is;
    (void)isc;
    (void)ist;
    (void)issz;
    (void)os;
    (void)osc;
    if (s->seen_count < 64u) {
        s->seen_selectors[s->seen_count++] = sel;
    }
    if (sel == 100u) {
        struct m2a_ios_abi_caps_out caps;
        memset(&caps, 0, sizeof(caps));
        caps.abi_version = M2A_IOS_ABI_VERSION;
        caps.chip_id = 0x43051401u;
        caps.gpu_id = 750u;
        caps.gmem_bytes = 3u * 1024u * 1024u;
        caps.gmem_base = 0x10000000ULL;
        caps.uche_trap_base = 0x0ffffff000ULL;
        caps.va_start = 0x11000000ULL;
        caps.va_size = 0x10000000ULL;
        caps.host_page_size = 4096u;
        caps.cap_flags = M2A_CAP_CLIENT_IOVA | M2A_CAP_HOST_IMPORT;
        memcpy(ost, &caps, sizeof(caps));
        *ossz = sizeof(caps);
        return 0;
    }
    if (sel == 101u) {
        struct m2a_ios_abi_bo_alloc_out out;
        memset(&out, 0, sizeof(out));
        out.bo_handle = ++s->next_bo;
        out.alloc_size = 4096u;
        out.cpu_token = (uint32_t)out.bo_handle;
        memcpy(ost, &out, sizeof(out));
        *ossz = sizeof(out);
        return 0;
    }
    if (sel == 107u) {
        struct m2a_ios_abi_queue_create_out out;
        memset(&out, 0, sizeof(out));
        out.qid = ++s->next_qid;
        out.qslot = 0u;
        memcpy(ost, &out, sizeof(out));
        *ossz = sizeof(out);
        return 0;
    }
    if (sel == 109u) {
        if (s->fail_submit) {
            return -5;
        }
        struct m2a_ios_abi_submit_out out;
        memset(&out, 0, sizeof(out));
        out.fence = ++s->next_fence;
        out.status = 0;
        memcpy(ost, &out, sizeof(out));
        *ossz = sizeof(out);
        return 0;
    }
    return 0;
}

static int32_t spy_map64(void *u, uint64_t conn, uint32_t mt,
                         uint64_t *addr, uint64_t *sz, uint32_t opts) {
    struct ios_spy_state *s = (struct ios_spy_state *)u;
    (void)conn;
    (void)mt;
    (void)opts;
    s->map_calls++;
    *addr = (uint64_t)(uintptr_t)s->scratch;
    *sz = 4096u;
    return 0;
}

static int32_t spy_unmap64(void *u, uint64_t conn, uint32_t mt, uint64_t addr) {
    struct ios_spy_state *s = (struct ios_spy_state *)u;
    (void)conn;
    (void)mt;
    (void)addr;
    s->unmap_calls++;
    return 0;
}

static void test_ios_custom_selectors_and_vtable_spy(void) {
    struct ios_spy_state spy;
    memset(&spy, 0, sizeof(spy));

    struct m2a_ios_iokit_vtable vt;
    memset(&vt, 0, sizeof(vt));
    vt.service_matching_open = spy_open;
    vt.service_close = spy_close;
    vt.call_method = spy_call_method;
    vt.map_memory64 = spy_map64;
    vt.unmap_memory64 = spy_unmap64;

    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.service_name = "CustomTestService";
    cfg.open_type = 7u;
    cfg.use_custom_selectors = true;
    cfg.selectors.query_caps = 100u;
    cfg.selectors.bo_alloc = 101u;
    cfg.selectors.bo_free = 102u;
    cfg.selectors.bo_vma_map = 103u;
    cfg.selectors.bo_vma_unmap = 104u;
    cfg.selectors.bo_import_iosurface = 105u;
    cfg.selectors.bo_sync_cache = 106u;
    cfg.selectors.queue_create = 107u;
    cfg.selectors.queue_destroy = 108u;
    cfg.selectors.submit = 109u;
    cfg.selectors.wait_fence = 110u;
    cfg.iokit_vtable = &vt;
    cfg.iokit_user_ctx = &spy;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    M2A_ASSERT_EQ_U64(spy.open_calls, 1u);
    M2A_ASSERT_EQ_U64(spy.seen_selectors[0], 100u);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    struct m2a_bo *bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_cpu_map(bo) == spy.scratch);
    M2A_ASSERT_EQ_U64(spy.map_calls, 1u);

    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 1u, &q) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, bo, 4u) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    /* Submit failure path */
    spy.fail_submit = true;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, bo, 4u) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_ERR_GPU_FAULT);
    m2a_cmdbuf_release(cb);

    m2a_queue_destroy(q);
    m2a_bo_release(bo);
    M2A_ASSERT_EQ_U64(spy.unmap_calls, 1u);

    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
    M2A_ASSERT_EQ_U64(spy.close_calls, 1u);
}

static void test_ios_iosurface_import_and_vma_lifecycle(void) {
    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(NULL, &ops, &ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    const struct m2a_gpu_caps *caps = m2a_device_caps(dev);
    M2A_ASSERT((caps->cap_flags & M2A_CAP_CLIENT_IOVA) != 0u);
    M2A_ASSERT((caps->cap_flags & M2A_CAP_HOST_IMPORT) != 0u);
    M2A_ASSERT((caps->cap_flags & M2A_CAP_IO_COHERENT) == 0u);

    uint64_t surf_bytes = caps->host_page_size;
    uint32_t *backing = (uint32_t *)calloc(1u, (size_t)surf_bytes);
    M2A_ASSERT(backing != NULL);
    backing[0] = 0x12345678u;

    void *surf_ref = NULL;
    M2A_ASSERT(m2a_ios_mock_register_surface(ctx, 0x99u, backing, surf_bytes, &surf_ref) == M2A_OK);
    M2A_ASSERT(surf_ref != NULL);

    struct m2a_bo *bo = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, 0x99u, surf_ref, 0u, surf_bytes,
                                        M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, &bo) == M2A_OK);
    M2A_ASSERT(bo->vma_mapped);
    M2A_ASSERT((bo->flags & M2A_BO_IOSURFACE) != 0u);
    M2A_ASSERT((bo->flags & M2A_BO_HOST_IMPORTED) != 0u);
    M2A_ASSERT(m2a_addr_range_in_bounds(caps->va_start, caps->va_size, bo->iova, bo->alloc_size));

    bool mapped = false;
    M2A_ASSERT(m2a_ios_mock_verify_vma_mapped(ctx, bo->iova, bo->alloc_size, &mapped) == M2A_OK);
    M2A_ASSERT(mapped);

    uint32_t *cpu = (uint32_t *)m2a_bo_cpu_map(bo);
    M2A_ASSERT(cpu == backing);
    M2A_ASSERT_EQ_U64(cpu[0], 0x12345678u);

    m2a_bo_sync_cache(bo, 0u, surf_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(bo, 0u, surf_bytes, M2A_CACHE_INVALIDATE);

    uint64_t saved_iova = bo->iova;
    uint64_t saved_sz = bo->alloc_size;

    struct m2a_ios_transport_stats stats;
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &stats) == M2A_OK);
    M2A_ASSERT_EQ_U64(stats.iosurface_import_count, 1u);
    M2A_ASSERT_EQ_U64(stats.cache_clean_count, 1u);
    M2A_ASSERT_EQ_U64(stats.cache_inval_count, 1u);

    m2a_bo_release(bo);

    mapped = true;
    M2A_ASSERT(m2a_ios_mock_verify_vma_mapped(ctx, saved_iova, saved_sz, &mapped) == M2A_OK);
    M2A_ASSERT(!mapped);

    m2a_ios_mock_unregister_surface(ctx, 0x99u);
    free(backing);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
}

struct ios_mt_arg {
    struct m2a_device *dev;
    uint32_t           tid;
    bool               ok;
};

static void *ios_mt_worker(void *raw) {
    struct ios_mt_arg *arg = (struct ios_mt_arg *)raw;
    struct m2a_queue *q = NULL;
    if (m2a_queue_create(arg->dev, arg->tid, &q) != M2A_OK) {
        arg->ok = false;
        return NULL;
    }

    for (uint32_t i = 0u; i < 8u; i++) {
        struct m2a_bo *cs_bo = NULL;
        if (m2a_bo_alloc(arg->dev, 4096u, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) != M2A_OK) {
            m2a_queue_destroy(q);
            arg->ok = false;
            return NULL;
        }
        void *ptr = m2a_bo_cpu_map(cs_bo);
        if (ptr) {
            memset(ptr, 0, 64u);
        }
        struct m2a_cmdbuf *cb = NULL;
        if (m2a_cmdbuf_begin(q, &cb) != M2A_OK ||
            m2a_cmdbuf_add_ib(cb, cs_bo, 4u) != M2A_OK ||
            m2a_cmdbuf_commit(cb, NULL) != M2A_OK ||
            m2a_cmdbuf_wait_completed(cb, UINT64_MAX) != M2A_OK) {
            if (cb) {
                m2a_cmdbuf_release(cb);
            }
            m2a_bo_release(cs_bo);
            m2a_queue_destroy(q);
            arg->ok = false;
            return NULL;
        }
        m2a_cmdbuf_release(cb);
        m2a_bo_release(cs_bo);
    }

    m2a_queue_destroy(q);
    arg->ok = true;
    return NULL;
}

static void run_ios_mt_stress_with_mode(enum m2a_ios_abi_mode mode, uint32_t expected_abi) {
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.abi_mode = mode;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_abi_version(ctx), expected_abi);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    pthread_t th[4];
    struct ios_mt_arg args[4];
    for (uint32_t i = 0u; i < 4u; i++) {
        args[i].dev = dev;
        args[i].tid = i;
        args[i].ok = false;
        M2A_ASSERT(pthread_create(&th[i], NULL, ios_mt_worker, &args[i]) == 0);
    }
    for (uint32_t i = 0u; i < 4u; i++) {
        M2A_ASSERT(pthread_join(th[i], NULL) == 0);
        M2A_ASSERT(args[i].ok);
    }

    struct m2a_ios_transport_stats stats;
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &stats) == M2A_OK);
    M2A_ASSERT_EQ_U64(stats.submit_count, 32u);
    M2A_ASSERT_EQ_U64(stats.note_count, 32u);

    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
}

static void test_ios_multithread_submit_stress(void) {
    run_ios_mt_stress_with_mode(M2A_IOS_ABI_V1, M2A_IOS_ABI_VERSION);
    run_ios_mt_stress_with_mode(M2A_IOS_ABI_V2, M2A_IOS_ABI_VERSION_V2);
}

static void test_ios_abi_v1_v2_layout_invariants(void) {
    /* ABI v1 wire sizes */
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_caps_out), 72u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_bo_alloc_in), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_bo_alloc_out), 24u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_bo_free_in), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_vma_map_in), 40u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_vma_unmap_in), 24u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_import_in), 32u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_import_out), 24u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_cache_sync_in), 32u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_queue_create_in), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_queue_create_out), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_queue_destroy_in), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_ib_desc), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_sync_desc), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_submit_hdr), 24u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_submit_out), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_wait_fence_in), 24u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_priority_in), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_abi_note_in), 72u);

    /* ABI v2 wire sizes & field offsets */
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_tunnel_hdr), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_params), 24u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_device_info), 64u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_alloc_in), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_alloc_out), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_import_in), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_map_in), 32u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_map_out), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_free_in), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_cpu_map_in), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_cpu_map_out), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_bo_cpu_unmap_in), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_submit_buffer), 24u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_submit_in), 3104u);
    M2A_ASSERT_EQ_U64(offsetof(struct m2a_ios_v2_abi_submit_in, buffers), 32u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_submit_out), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_wait_fence_in), 16u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_timestamp_out), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_queue_in), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_queue_out), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_priority_in), 8u);
    M2A_ASSERT_EQ_U64(sizeof(struct m2a_ios_v2_abi_note_in), 128u);

    /* ABI v2 submit packing helper */
    const struct m2a_ib ibs[2] = {
        { .iova = 0x12000000ULL, .dwords = 16u, .flags = 0u },
        { .iova = 0x12004000ULL, .dwords = 32u, .flags = 0u },
    };
    const uint64_t handles[2] = { 101ULL, 202ULL };
    const struct m2a_sync_point waits[1] = { { .sync_id = 1ULL, .value = 77ULL } };
    struct m2a_ios_v2_abi_submit_in *sub =
        (struct m2a_ios_v2_abi_submit_in *)calloc(1u, sizeof(*sub));
    M2A_ASSERT(sub != NULL);
    M2A_ASSERT(m2a_ios_v2_pack_submit(9ULL, ibs, 2u, handles, waits, 1u,
                                      123456ULL, sub) == M2A_OK);
    M2A_ASSERT_EQ_U64(sub->buffer_count, 2u);
    M2A_ASSERT_EQ_U64(sub->queue, 9ULL);
    M2A_ASSERT_EQ_U64(sub->wait_fence, 77ULL);
    M2A_ASSERT_EQ_U64(sub->wait_timeout_ns, 123456ULL);
    M2A_ASSERT_EQ_U64(sub->buffers[0].handle, 101ULL);
    M2A_ASSERT_EQ_U64(sub->buffers[0].iova, 0x12000000ULL);
    M2A_ASSERT_EQ_U64(sub->buffers[0].bytes, 64ULL);
    M2A_ASSERT_EQ_U64(sub->buffers[1].handle, 202ULL);
    M2A_ASSERT_EQ_U64(sub->buffers[1].bytes, 128ULL);

    M2A_ASSERT(m2a_ios_v2_pack_submit(9ULL, ibs, M2A_IOS_V2_MAX_SUBMIT_BUFS + 1u,
                                      handles, NULL, 0u, 0u, sub) == M2A_ERR_OVERFLOW);
    const uint64_t bad_handles[2] = { 101ULL, 0ULL };
    M2A_ASSERT(m2a_ios_v2_pack_submit(9ULL, ibs, 2u, bad_handles,
                                      NULL, 0u, 0u, sub) == M2A_ERR_BAD_HANDLE);
    free(sub);
}

static void test_ios_v2_mock_full_lifecycle(void) {
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.abi_mode = M2A_IOS_ABI_V2;
    cfg.open_type = 0x20u;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_abi_version(ctx), M2A_IOS_ABI_VERSION_V2);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_open_type(ctx), 0x20u);
    M2A_ASSERT(!m2a_ios_adreno_tunnel_active(ctx, NULL));

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);
    const struct m2a_gpu_caps *caps = m2a_device_caps(dev);
    M2A_ASSERT_EQ_U64(caps->chip_id, 0x43051401u);
    M2A_ASSERT_EQ_U64(caps->gpu_id, 750u);
    M2A_ASSERT((caps->cap_flags & M2A_CAP_CLIENT_IOVA) != 0u);
    M2A_ASSERT((caps->cap_flags & M2A_CAP_HOST_IMPORT) != 0u);

    /* Allocate BO + CPU map/unmap + GPU VMA map */
    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            false, &cs_bo) == M2A_OK);
    void *cs_cpu = m2a_bo_cpu_map(cs_bo);
    M2A_ASSERT(cs_cpu != NULL);
    /* Re-mapping an already-mapped v2 BO returns the cached CPU address */
    M2A_ASSERT(m2a_bo_cpu_map(cs_bo) == cs_cpu);
    memset(cs_cpu, 0, 64u);
    m2a_bo_sync_cache(cs_bo, 0u, 64u, M2A_CACHE_CLEAN);

    bool mapped = false;
    M2A_ASSERT(m2a_ios_mock_verify_vma_mapped(ctx, cs_bo->iova, cs_bo->alloc_size, &mapped) == M2A_OK);
    M2A_ASSERT(mapped);

    /* Unaligned host import is rejected cleanly in v2 */
    uint8_t *page_buf = NULL;
    M2A_ASSERT(posix_memalign((void **)&page_buf, caps->host_page_size, caps->host_page_size) == 0);
    M2A_ASSERT(page_buf != NULL);
    memset(page_buf, 0x5a, caps->host_page_size);

    struct m2a_bo *bad_bo = NULL;
    M2A_ASSERT(m2a_bo_import_host(dev, page_buf + 4u, 256u,
                                  M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                  &bad_bo) == M2A_ERR_INVALID_ARG);

    /* Aligned host import + IOSurface import */
    struct m2a_bo *host_bo = NULL;
    M2A_ASSERT(m2a_bo_import_host(dev, page_buf, caps->host_page_size,
                                  M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                  &host_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_cpu_map(host_bo) == page_buf);
    m2a_bo_sync_cache(host_bo, 0u, caps->host_page_size, M2A_CACHE_CLEAN);

    void *surf_ref = NULL;
    M2A_ASSERT(m2a_ios_mock_register_surface(ctx, 0x77u, page_buf, caps->host_page_size,
                                             &surf_ref) == M2A_OK);
    struct m2a_bo *surf_bo = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, 0x77u, surf_ref, 0u, caps->host_page_size,
                                        M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                        &surf_bo) == M2A_OK);

    /* Queue create + v2 submit (resolving iova -> handle) + wait fence + timestamp + priority */
    ops->set_priority(ctx, 3u, 1u);
    uint64_t ts0 = ops->read_timestamp(ctx);
    M2A_ASSERT(ts0 > 0u);

    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 1u, &q) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, host_bo) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, surf_bo) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, 4u) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    /* Unmapped IOVA submit fails with M2A_ERR_BAD_HANDLE in v2 iova->handle lookup */
    const struct m2a_ib bad_ib = { .iova = caps->va_start + 0x1234000ULL, .dwords = 4u, .flags = 0u };
    uint64_t bad_fence = 0u;
    M2A_ASSERT(ops->submit(ctx, 1u, &bad_ib, 1u, NULL, 0u, NULL, 0u, &bad_fence) == M2A_ERR_BAD_HANDLE);

    struct m2a_ios_transport_stats stats;
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &stats) == M2A_OK);
    M2A_ASSERT_EQ_U64(stats.bo_alloc_count, 1u);
    M2A_ASSERT_EQ_U64(stats.iosurface_import_count, 1u);
    M2A_ASSERT_EQ_U64(stats.vma_map_count, 3u);
    M2A_ASSERT_EQ_U64(stats.submit_count, 1u);
    M2A_ASSERT_EQ_U64(stats.wait_fence_count, 1u);
    M2A_ASSERT_EQ_U64(stats.note_count, 1u);
    M2A_ASSERT_EQ_U64(stats.cache_clean_count, 4u);
    M2A_ASSERT_EQ_U64(stats.iosurf_clean_skip_count, 1u);

    uint64_t saved_iova = cs_bo->iova;
    uint64_t saved_sz = cs_bo->alloc_size;

    m2a_queue_destroy(q);
    m2a_bo_release(surf_bo);
    m2a_bo_release(host_bo);
    m2a_bo_release(cs_bo);

    mapped = true;
    M2A_ASSERT(m2a_ios_mock_verify_vma_mapped(ctx, saved_iova, saved_sz, &mapped) == M2A_OK);
    M2A_ASSERT(!mapped);

    m2a_ios_mock_unregister_surface(ctx, 0x77u);
    free(page_buf);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
}

static void test_ios_v2_tunnel_wrapping_and_env_overrides(void) {
    /* 1. Programmatic config with carrier scan (carrier = 7) */
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.abi_mode = M2A_IOS_ABI_V2;
    cfg.tunnel_magic = 0x54554e4cu;
    cfg.tunnel_carrier_sel = 7u;
    cfg.tunnel_carrier_fixed = false;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_abi_version(ctx), M2A_IOS_ABI_VERSION_V2);

    uint32_t carrier = 0u;
    M2A_ASSERT(m2a_ios_adreno_tunnel_active(ctx, &carrier));
    M2A_ASSERT_EQ_U64(carrier, 7u);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    struct m2a_bo *bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            false, &bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_cpu_map(bo) != NULL);

    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, bo, 4u) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    m2a_queue_destroy(q);
    m2a_bo_release(bo);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);

    /* 2. Environment variable overrides: M2A_IOS_ABI_VERSION + M2A_IOS_TUNNEL_MAGIC + CARRIER */
    const char *prev_abi_ver = getenv(M2A_IOS_ENV_ABI_VERSION);
    const char *prev_abi = getenv(M2A_IOS_ENV_ABI);
    const char *prev_tmagic = getenv(M2A_IOS_ENV_TUNNEL_MAGIC);
    const char *prev_tcar = getenv(M2A_IOS_ENV_TUNNEL_CARRIER);

    char saved_abi_ver[32], saved_abi[32], saved_tmagic[32], saved_tcar[32];
    bool had_abi_ver = (prev_abi_ver != NULL);
    bool had_abi = (prev_abi != NULL);
    bool had_tmagic = (prev_tmagic != NULL);
    bool had_tcar = (prev_tcar != NULL);
    if (had_abi_ver) snprintf(saved_abi_ver, sizeof(saved_abi_ver), "%s", prev_abi_ver);
    if (had_abi) snprintf(saved_abi, sizeof(saved_abi), "%s", prev_abi);
    if (had_tmagic) snprintf(saved_tmagic, sizeof(saved_tmagic), "%s", prev_tmagic);
    if (had_tcar) snprintf(saved_tcar, sizeof(saved_tcar), "%s", prev_tcar);

    (void)unsetenv(M2A_IOS_ENV_ABI);
    (void)setenv(M2A_IOS_ENV_ABI_VERSION, "v2", 1);
    (void)setenv(M2A_IOS_ENV_TUNNEL_MAGIC, "0x54554e4c", 1);
    (void)setenv(M2A_IOS_ENV_TUNNEL_CARRIER, "3", 1);

    ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(NULL, &ops, &ctx) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_abi_version(ctx), M2A_IOS_ABI_VERSION_V2);
    carrier = 0u;
    M2A_ASSERT(m2a_ios_adreno_tunnel_active(ctx, &carrier));
    M2A_ASSERT_EQ_U64(carrier, 3u);
    m2a_ios_adreno_destroy(ctx);

    if (had_abi_ver) (void)setenv(M2A_IOS_ENV_ABI_VERSION, saved_abi_ver, 1);
    else (void)unsetenv(M2A_IOS_ENV_ABI_VERSION);
    if (had_abi) (void)setenv(M2A_IOS_ENV_ABI, saved_abi, 1);
    else (void)unsetenv(M2A_IOS_ENV_ABI);
    if (had_tmagic) (void)setenv(M2A_IOS_ENV_TUNNEL_MAGIC, saved_tmagic, 1);
    else (void)unsetenv(M2A_IOS_ENV_TUNNEL_MAGIC);
    if (had_tcar) (void)setenv(M2A_IOS_ENV_TUNNEL_CARRIER, saved_tcar, 1);
    else (void)unsetenv(M2A_IOS_ENV_TUNNEL_CARRIER);
}

static int32_t v2_auto_spy_call(void *u, uint64_t conn, uint32_t sel,
                                const uint64_t *is, uint32_t isc,
                                const void *ist, size_t issz,
                                uint64_t *os, uint32_t *osc,
                                void *ost, size_t *ossz) {
    struct ios_spy_state *s = (struct ios_spy_state *)u;
    (void)conn;
    (void)is;
    (void)isc;
    (void)ist;
    (void)issz;
    (void)os;
    (void)osc;
    if (s->seen_count < 64u) {
        s->seen_selectors[s->seen_count++] = sel;
    }
    if (sel == M2A_IOS_V2_SEL_QUERY) {
        struct m2a_ios_v2_abi_params p = {
            .gpu_va_base = 0x11000000ULL,
            .gpu_va_size = 0x20000000ULL,
            .max_bo_bytes = 0x10000000ULL,
        };
        memcpy(ost, &p, sizeof(p));
        *ossz = sizeof(p);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_GET_DEV_INFO) {
        struct m2a_ios_v2_abi_device_info d;
        memset(&d, 0, sizeof(d));
        d.chip_id = 0x43051401u;
        d.gmem_bytes = 3u * 1024u * 1024u;
        d.gmem_base = 0x10000000ULL;
        d.uche_trap_base = 0x0ffffff000ULL;
        d.va_start = 0x11000000ULL;
        d.va_size = 0x20000000ULL;
        memcpy(ost, &d, sizeof(d));
        *ossz = sizeof(d);
        return 0;
    }
    return -2;
}

static void test_ios_v2_auto_detect_via_spy(void) {
    struct ios_spy_state spy;
    memset(&spy, 0, sizeof(spy));

    struct m2a_ios_iokit_vtable vt;
    memset(&vt, 0, sizeof(vt));
    vt.service_matching_open = spy_open;
    vt.service_close = spy_close;
    vt.call_method = v2_auto_spy_call;

    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.service_name = "AutoDetectV2Test";
    cfg.abi_mode = M2A_IOS_ABI_AUTO;
    cfg.iokit_vtable = &vt;
    cfg.iokit_user_ctx = &spy;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_abi_version(ctx), M2A_IOS_ABI_VERSION_V2);
    M2A_ASSERT(spy.seen_count >= 3u);
    M2A_ASSERT_EQ_U64(spy.seen_selectors[0], M2A_IOS_SEL_QUERY_CAPS);
    M2A_ASSERT_EQ_U64(spy.seen_selectors[1], M2A_IOS_V2_SEL_QUERY);
    M2A_ASSERT_EQ_U64(spy.seen_selectors[2], M2A_IOS_V2_SEL_GET_DEV_INFO);

    m2a_ios_adreno_destroy(ctx);
    M2A_ASSERT_EQ_U64(spy.close_calls, 1u);
}

static void test_ios_v2_cache_sync_and_iosurface_map_pairing(void) {
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.abi_mode = M2A_IOS_ABI_V2;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_ios_adreno_abi_version(ctx), M2A_IOS_ABI_VERSION_V2);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    const uint64_t surf_bytes = 16384ULL;
    void *backing = NULL;
    M2A_ASSERT(posix_memalign(&backing, M2A_GPU_PAGE_SIZE, (size_t)surf_bytes) == 0);
    M2A_ASSERT(backing != NULL);
    memset(backing, 0x5a, (size_t)surf_bytes);

    void *mock_ref = NULL;
    const uint32_t surf_id = 0x7001u;
    M2A_ASSERT(m2a_ios_mock_register_surface(ctx, surf_id, backing, surf_bytes, &mock_ref) == M2A_OK);

    struct m2a_bo *surf_bo = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, surf_id, mock_ref, 0u, surf_bytes,
                                        M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                        &surf_bo) == M2A_OK);
    void *mapped = m2a_bo_cpu_map(surf_bo);
    M2A_ASSERT(mapped == backing);
    m2a_bo_sync_cache(surf_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(surf_bo, 0ULL, 4096ULL, M2A_CACHE_INVALIDATE);
    m2a_bo_cpu_unmap(surf_bo);

    struct m2a_bo *plane1_bo = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, surf_id, mock_ref, 1u, 8192ULL,
                                        M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                        &plane1_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_cpu_map(plane1_bo) == backing);
    m2a_bo_cpu_unmap(plane1_bo);

    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &cs_bo) == M2A_OK);
    void *cs_map = m2a_bo_cpu_map(cs_bo);
    M2A_ASSERT(cs_map != NULL);
    memset(cs_map, 0x11, 256u);
    m2a_bo_sync_cache(cs_bo, 0ULL, 256ULL, M2A_CACHE_CLEAN);

    struct m2a_ios_transport_stats stats;
    memset(&stats, 0, sizeof(stats));
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &stats) == M2A_OK);
    M2A_ASSERT(stats.iosurface_import_count == 2u);
    M2A_ASSERT(stats.cache_clean_count >= 2u);
    M2A_ASSERT(stats.cache_inval_count >= 1u);

    m2a_bo_release(cs_bo);
    m2a_bo_release(plane1_bo);
    m2a_bo_release(surf_bo);
    m2a_ios_mock_unregister_surface(ctx, surf_id);
    free(backing);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
}

static void test_ios_bo_hash_over_2048(void) {
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.force_mock_backend = true;
    cfg.abi_mode = M2A_IOS_ABI_V2;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    enum { N_BOS = 2500 };
    struct m2a_bo **bos = (struct m2a_bo **)calloc(N_BOS, sizeof(struct m2a_bo *));
    M2A_ASSERT(bos != NULL);

    for (uint32_t i = 0u; i < N_BOS; i++) {
        M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL,
                                M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                                false, &bos[i]) == M2A_OK);
        struct m2a_cs cs;
        M2A_ASSERT(m2a_cs_init(&cs, bos[i]) == M2A_OK);
        a7xx_emit_nop(&cs, 1u);
    }

    /* Free and reallocate a subset to exercise tombstone reuse & swap-with-last VMA compaction */
    for (uint32_t i = 0u; i < N_BOS; i += 5u) {
        m2a_bo_release(bos[i]);
        bos[i] = NULL;
    }
    for (uint32_t i = 0u; i < N_BOS; i += 5u) {
        M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL,
                                M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                                false, &bos[i]) == M2A_OK);
        struct m2a_cs cs;
        M2A_ASSERT(m2a_cs_init(&cs, bos[i]) == M2A_OK);
        a7xx_emit_nop(&cs, 1u);
    }

    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 1u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, bos[N_BOS - 1u], 2u) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);

    for (uint32_t i = 0u; i < N_BOS; i++) {
        m2a_bo_release(bos[i]);
    }
    free(bos);

    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
}

struct v2_surf_perm_spy {
    uint64_t next_handle;
    void    *surf_backing;
    uint64_t surf_bytes;
    uint32_t last_map_permissions;
    uint32_t map_count;
};

static int32_t v2_surf_perm_lookup(void *u, uint32_t surface_id, void *surface_ref,
                                   uint32_t plane, uint64_t *out_bytes,
                                   void **out_base_addr, uint32_t *out_surface_id,
                                   void **out_retained_ref) {
    struct v2_surf_perm_spy *s = (struct v2_surf_perm_spy *)u;
    (void)surface_ref;
    (void)plane;
    *out_bytes = s->surf_bytes;
    *out_base_addr = s->surf_backing;
    *out_surface_id = surface_id;
    *out_retained_ref = NULL;
    return 0;
}

static void v2_surf_perm_release(void *u, void *retained) {
    (void)u;
    (void)retained;
}

static int32_t v2_surf_perm_call(void *u, uint64_t conn, uint32_t sel,
                                 const uint64_t *is, uint32_t isc,
                                 const void *ist, size_t issz,
                                 uint64_t *os, uint32_t *osc,
                                 void *ost, size_t *ossz) {
    struct v2_surf_perm_spy *s = (struct v2_surf_perm_spy *)u;
    (void)conn; (void)is; (void)isc; (void)os; (void)osc;
    if (sel == M2A_IOS_V2_SEL_QUERY) {
        struct m2a_ios_v2_abi_params p = {
            .gpu_va_base = 0x11000000ULL,
            .gpu_va_size = 0x20000000ULL,
            .max_bo_bytes = 0x10000000ULL,
        };
        memcpy(ost, &p, sizeof(p));
        *ossz = sizeof(p);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_GET_DEV_INFO) {
        struct m2a_ios_v2_abi_device_info d;
        memset(&d, 0, sizeof(d));
        d.chip_id = 0x43051401u;
        d.gmem_bytes = 3u * 1024u * 1024u;
        d.gmem_base = 0x10000000ULL;
        d.uche_trap_base = 0x0ffffff000ULL;
        d.va_start = 0x11000000ULL;
        d.va_size = 0x20000000ULL;
        memcpy(ost, &d, sizeof(d));
        *ossz = sizeof(d);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_BO_IMPORT) {
        struct m2a_ios_v2_abi_bo_alloc_out out = { .handle = ++s->next_handle };
        memcpy(ost, &out, sizeof(out));
        *ossz = sizeof(out);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_BO_MAP) {
        struct m2a_ios_v2_abi_bo_map_in req;
        if (issz != sizeof(req)) {
            return -1;
        }
        memcpy(&req, ist, sizeof(req));
        s->last_map_permissions = req.permissions;
        s->map_count++;
        struct m2a_ios_v2_abi_bo_map_out out = { .iova = req.iova };
        memcpy(ost, &out, sizeof(out));
        *ossz = sizeof(out);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_BO_FREE) {
        return 0;
    }
    return -2;
}

static void test_ios_v2_iosurface_ro_vs_rw_permissions(void) {
    uint8_t *backing = NULL;
    const uint64_t surf_bytes = 16384ULL;
    M2A_ASSERT(posix_memalign((void **)&backing, M2A_GPU_PAGE_SIZE, (size_t)surf_bytes) == 0);
    M2A_ASSERT(backing != NULL);
    memset(backing, 0x3c, (size_t)surf_bytes);

    struct v2_surf_perm_spy spy;
    memset(&spy, 0, sizeof(spy));
    spy.surf_backing = backing;
    spy.surf_bytes = surf_bytes;

    struct m2a_ios_iokit_vtable vt;
    memset(&vt, 0, sizeof(vt));
    vt.service_matching_open = spy_open;
    vt.service_close = spy_close;
    vt.call_method = v2_surf_perm_call;
    vt.iosurface_lookup = v2_surf_perm_lookup;
    vt.iosurface_release = v2_surf_perm_release;

    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.abi_mode = M2A_IOS_ABI_V2;
    cfg.iokit_vtable = &vt;
    cfg.iokit_user_ctx = &spy;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    struct m2a_bo *bo_ro = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, 0x8001u, backing, 0u, surf_bytes,
                                        M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                        &bo_ro) == M2A_OK);
    M2A_ASSERT_EQ_U64(spy.map_count, 1u);
    M2A_ASSERT_EQ_U64(spy.last_map_permissions, 1u);

    struct m2a_bo *bo_rw = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, 0x8002u, backing, 0u, surf_bytes,
                                        M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                        &bo_rw) == M2A_OK);
    M2A_ASSERT_EQ_U64(spy.map_count, 2u);
    M2A_ASSERT_EQ_U64(spy.last_map_permissions, 3u);

    m2a_bo_sync_cache(bo_ro, 0ULL, surf_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(bo_rw, 0ULL, surf_bytes, M2A_CACHE_INVALIDATE);
    struct m2a_ios_transport_stats st;
    memset(&st, 0, sizeof(st));
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT(st.cache_clean_count >= 1u);
    M2A_ASSERT(st.cache_inval_count >= 1u);

    m2a_bo_release(bo_rw);
    m2a_bo_release(bo_ro);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
    free(backing);
}

struct v2_import_nmem_spy {
    uint64_t next_handle;
    uint32_t import_calls;
    uint32_t alloc_calls;
    uint32_t free_calls;
    void    *surf_backing;
    uint64_t surf_bytes;
};

static int32_t v2_import_nmem_lookup(void *u, uint32_t surface_id, void *surface_ref,
                                     uint32_t plane, uint64_t *out_bytes,
                                     void **out_base_addr, uint32_t *out_surface_id,
                                     void **out_retained_ref) {
    struct v2_import_nmem_spy *s = (struct v2_import_nmem_spy *)u;
    (void)surface_ref;
    (void)plane;
    *out_bytes = s->surf_bytes;
    *out_base_addr = s->surf_backing;
    *out_surface_id = surface_id;
    *out_retained_ref = NULL;
    return 0;
}

static int32_t v2_import_nmem_call(void *u, uint64_t conn, uint32_t sel,
                                   const uint64_t *is, uint32_t isc,
                                   const void *ist, size_t issz,
                                   uint64_t *os, uint32_t *osc,
                                   void *ost, size_t *ossz) {
    struct v2_import_nmem_spy *s = (struct v2_import_nmem_spy *)u;
    (void)conn; (void)is; (void)isc; (void)os; (void)osc;
    if (sel == M2A_IOS_V2_SEL_QUERY) {
        struct m2a_ios_v2_abi_params p = {
            .gpu_va_base = 0x11000000ULL,
            .gpu_va_size = 0x20000000ULL,
            .max_bo_bytes = 0x10000000ULL,
        };
        memcpy(ost, &p, sizeof(p));
        *ossz = sizeof(p);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_GET_DEV_INFO) {
        struct m2a_ios_v2_abi_device_info d;
        memset(&d, 0, sizeof(d));
        d.chip_id = 0x43051401u;
        d.gmem_bytes = 3u * 1024u * 1024u;
        d.gmem_base = 0x10000000ULL;
        d.uche_trap_base = 0x0ffffff000ULL;
        d.va_start = 0x11000000ULL;
        d.va_size = 0x20000000ULL;
        memcpy(ost, &d, sizeof(d));
        *ossz = sizeof(d);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_BO_ALLOC) {
        s->alloc_calls++;
        struct m2a_ios_v2_abi_bo_alloc_out out = { .handle = ++s->next_handle };
        memcpy(ost, &out, sizeof(out));
        *ossz = sizeof(out);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_BO_IMPORT) {
        s->import_calls++;
        if (s->import_calls == 1u) {
            return (int32_t)0xe00002beu; /* kIOReturnNoResources -> M2A_ERR_NO_MEM */
        }
        struct m2a_ios_v2_abi_bo_alloc_out out = { .handle = ++s->next_handle };
        memcpy(ost, &out, sizeof(out));
        *ossz = sizeof(out);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_BO_MAP) {
        struct m2a_ios_v2_abi_bo_map_in req;
        if (issz != sizeof(req)) {
            return -1;
        }
        memcpy(&req, ist, sizeof(req));
        struct m2a_ios_v2_abi_bo_map_out out = { .iova = req.iova };
        memcpy(ost, &out, sizeof(out));
        *ossz = sizeof(out);
        return 0;
    }
    if (sel == M2A_IOS_V2_SEL_BO_FREE) {
        s->free_calls++;
        return 0;
    }
    return -2;
}

static void test_ios_v2_post_submit_note_mask_and_import_no_mem_retry(void) {
    /* Part A: cap_flags_mask = ~M2A_CAP_POST_SUBMIT_NOTE suppresses per-submit NOTE syscalls,
     * while explicit send_log_note still works. */
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.abi_mode = M2A_IOS_ABI_V2;
    cfg.cap_flags_mask = (uint32_t)~((uint32_t)M2A_CAP_POST_SUBMIT_NOTE);

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    M2A_ASSERT((m2a_device_caps(dev)->cap_flags & M2A_CAP_POST_SUBMIT_NOTE) == 0u);

    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            false, &cs_bo) == M2A_OK);
    uint32_t *dw = (uint32_t *)m2a_bo_cpu_map(cs_bo);
    M2A_ASSERT(dw != NULL);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    a7xx_emit_nop(&cs, 1u);

    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 1u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    struct m2a_ios_transport_stats stats;
    memset(&stats, 0, sizeof(stats));
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &stats) == M2A_OK);
    M2A_ASSERT_EQ_U64(stats.submit_count, 1u);
    M2A_ASSERT_EQ_U64(stats.note_count, 0u);

    m2a_device_send_log_note(dev, "M2A_MASK_EXPLICIT_NOTE");
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &stats) == M2A_OK);
    M2A_ASSERT_EQ_U64(stats.note_count, 1u);

    m2a_queue_destroy(q);
    m2a_bo_release(cs_bo);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);

    /* Part B: kIOReturnNoResources (0xe00002be) in ios_v2_bo_import_addr maps to M2A_ERR_NO_MEM,
     * triggering m2a_bo_import_host pool evict + retry. */
    uint8_t *backing = NULL;
    const uint64_t surf_bytes = 16384ULL;
    M2A_ASSERT(posix_memalign((void **)&backing, M2A_GPU_PAGE_SIZE, (size_t)surf_bytes) == 0);
    M2A_ASSERT(backing != NULL);
    memset(backing, 0x5a, (size_t)surf_bytes);

    struct v2_import_nmem_spy spy;
    memset(&spy, 0, sizeof(spy));
    spy.surf_backing = backing;
    spy.surf_bytes = surf_bytes;

    struct m2a_ios_iokit_vtable vt;
    memset(&vt, 0, sizeof(vt));
    vt.service_matching_open = spy_open;
    vt.service_close = spy_close;
    vt.call_method = v2_import_nmem_call;
    vt.iosurface_lookup = v2_import_nmem_lookup;
    vt.iosurface_release = v2_surf_perm_release;

    m2a_ios_default_config(&cfg);
    cfg.abi_mode = M2A_IOS_ABI_V2;
    cfg.iokit_vtable = &vt;
    cfg.iokit_user_ctx = &spy;

    ops = NULL;
    ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);
    dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    struct m2a_bo *pooled = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, surf_bytes, M2A_BO_GPU_READ_WRITE, true, &pooled) == M2A_OK);
    m2a_bo_release(pooled);
    M2A_ASSERT_EQ_U64(spy.free_calls, 0u);

    struct m2a_bo *imp_bo = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, 0x9001u, backing, 0u, surf_bytes,
                                        M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                        &imp_bo) == M2A_OK);
    M2A_ASSERT(imp_bo != NULL);
    M2A_ASSERT_EQ_U64(spy.import_calls, 2u);
    M2A_ASSERT(spy.free_calls >= 1u);

    m2a_bo_release(imp_bo);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
    free(backing);
}

static void test_ios_v2_vma_cache_hit_and_invalidation(void) {
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.force_mock_backend = true;
    cfg.abi_mode = M2A_IOS_ABI_V2;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    struct m2a_bo *cs0 = NULL;
    struct m2a_bo *cs1 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL,
                            M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            false, &cs0) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL,
                            M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            false, &cs1) == M2A_OK);

    struct m2a_cs s0, s1;
    M2A_ASSERT(m2a_cs_init(&s0, cs0) == M2A_OK);
    a7xx_emit_nop(&s0, 1u);
    M2A_ASSERT(m2a_cs_init(&s1, cs1) == M2A_OK);
    a7xx_emit_nop(&s1, 1u);

    uint32_t qslot = 0u;
    uint64_t qid = 0u;
    M2A_ASSERT(ops->queue_create(ctx, 1u, &qslot, &qid) == M2A_OK);

    uint64_t stale_iova = cs0->iova;
    uint32_t stale_dw = m2a_cs_dwords(&s0);
    struct m2a_ib ib0 = { .iova = stale_iova, .dwords = stale_dw, .flags = 0u };
    struct m2a_ib ib1 = { .iova = cs1->iova, .dwords = m2a_cs_dwords(&s1), .flags = 0u };
    uint64_t fence = 0u;
    M2A_ASSERT(ops->submit(ctx, qid, &ib0, 1u, NULL, 0u, NULL, 0u, &fence) == M2A_OK);
    M2A_ASSERT(ops->wait_fence(ctx, qid, fence, UINT64_MAX) == M2A_OK);
    M2A_ASSERT(ops->submit(ctx, qid, &ib1, 1u, NULL, 0u, NULL, 0u, &fence) == M2A_OK);
    M2A_ASSERT(ops->wait_fence(ctx, qid, fence, UINT64_MAX) == M2A_OK);

    /* Release cs0 -> ios_bo_free untracks VMA and invalidates vma_cache entry. */
    m2a_bo_release(cs0);
    M2A_ASSERT(ops->submit(ctx, qid, &ib0, 1u, NULL, 0u, NULL, 0u, &fence) == M2A_ERR_BAD_HANDLE);

    ops->queue_destroy(ctx, qslot, qid);
    m2a_bo_release(cs1);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
}

static void test_ios_v2_iosurface_seed_cache_sync_gate(void) {
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.abi_mode = M2A_IOS_ABI_V2;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    const uint64_t small_bytes = 16384ULL;
    void *small_backing = NULL;
    M2A_ASSERT(posix_memalign(&small_backing, M2A_GPU_PAGE_SIZE, (size_t)small_bytes) == 0);
    memset(small_backing, 0x3c, (size_t)small_bytes);

    void *small_ref = NULL;
    const uint32_t small_sid = 0x7101u;
    M2A_ASSERT(m2a_ios_mock_register_surface(ctx, small_sid, small_backing, small_bytes, &small_ref) == M2A_OK);

    struct m2a_bo *ro_surf = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, small_sid, small_ref, 0u, small_bytes,
                                        M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                        &ro_surf) == M2A_OK);

    struct m2a_ios_transport_stats st;
    /* First whole-surface clean on RO IOSurface must run and latch seed=1. */
    m2a_bo_sync_cache(ro_surf, 0ULL, small_bytes, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_run_count, 1u);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_skip_count, 0u);

    /* Repeated whole-surface clean with unchanged seed must skip. */
    m2a_bo_sync_cache(ro_surf, 0ULL, small_bytes, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_run_count, 1u);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_skip_count, 1u);

    /* Bumping mock surface seed forces one clean, then skips again. */
    m2a_ios_mock_bump_surface_seed(ctx, small_sid);
    m2a_bo_sync_cache(ro_surf, 0ULL, small_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ro_surf, 0ULL, small_bytes, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_run_count, 2u);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_skip_count, 2u);

    /* Partial write range and explicit CLEAN|INVALIDATE must always flush. */
    m2a_bo_sync_cache(ro_surf, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ro_surf, 0ULL, small_bytes, M2A_CACHE_CLEAN | M2A_CACHE_INVALIDATE);
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_run_count, 4u);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_skip_count, 2u);

    /* >16 MiB GPU-only framebuffer IOSurface must skip whole-surface pre-clean. */
    const uint64_t big_bytes = 17ULL * 1024ULL * 1024ULL;
    void *big_backing = NULL;
    M2A_ASSERT(posix_memalign(&big_backing, M2A_GPU_PAGE_SIZE, (size_t)big_bytes) == 0);
    void *big_ref = NULL;
    const uint32_t big_sid = 0x7102u;
    M2A_ASSERT(m2a_ios_mock_register_surface(ctx, big_sid, big_backing, big_bytes, &big_ref) == M2A_OK);

    struct m2a_bo *big_surf = NULL;
    M2A_ASSERT(m2a_ios_import_iosurface(dev, big_sid, big_ref, 0u, big_bytes,
                                        M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                        &big_surf) == M2A_OK);
    m2a_bo_sync_cache(big_surf, 0ULL, big_bytes, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_run_count, 4u);
    M2A_ASSERT_EQ_U64(st.iosurf_clean_skip_count, 3u);

    m2a_bo_release(big_surf);
    m2a_bo_release(ro_surf);
    m2a_ios_mock_unregister_surface(ctx, big_sid);
    m2a_ios_mock_unregister_surface(ctx, small_sid);
    free(big_backing);
    free(small_backing);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
}

static void test_ios_v2_nocopy_readonly_cache_sync_gate(void) {
    struct m2a_ios_transport_cfg cfg;
    m2a_ios_default_config(&cfg);
    cfg.abi_mode = M2A_IOS_ABI_V2;

    const struct m2a_transport_ops *ops = NULL;
    void *ctx = NULL;
    M2A_ASSERT(m2a_ios_adreno_create(&cfg, &ops, &ctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, ctx, NULL, &dev) == M2A_OK);

    const uint64_t buf_bytes = 32768ULL;
    void *ro_backing = NULL;
    void *sro_backing = NULL;
    void *rw_backing = NULL;
    M2A_ASSERT(posix_memalign(&ro_backing, M2A_GPU_PAGE_SIZE, (size_t)buf_bytes) == 0);
    M2A_ASSERT(posix_memalign(&sro_backing, M2A_GPU_PAGE_SIZE, (size_t)buf_bytes) == 0);
    M2A_ASSERT(posix_memalign(&rw_backing, M2A_GPU_PAGE_SIZE, (size_t)buf_bytes) == 0);

    /* 1. Private READONLY noCopy BO: whole pre-clean skips; partial/inval still cleans. */
    m2a_ios_mock_set_host_vm_flags(ctx, M2A_IOS_VM_FLAG_READONLY | M2A_IOS_VM_FLAG_MAX_READONLY);
    struct m2a_bo *ro_bo = NULL;
    M2A_ASSERT(m2a_bo_import_host(dev, ro_backing, buf_bytes,
                                  M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, &ro_bo) == M2A_OK);
    M2A_ASSERT((ro_bo->flags & M2A_BO_IMMUTABLE_RO) != 0u);

    m2a_bo_sync_cache(ro_bo, 0ULL, buf_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ro_bo, 0ULL, buf_bytes, M2A_CACHE_CLEAN);
    struct m2a_ios_transport_stats st;
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.nocopy_ro_skip_count, 2u);
    M2A_ASSERT_EQ_U64(st.nocopy_ro_skip_kib, 64u);
    M2A_ASSERT_EQ_U64(st.nocopy_clean_run_count, 0u);

    m2a_bo_sync_cache(ro_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ro_bo, 0ULL, buf_bytes, M2A_CACHE_CLEAN | M2A_CACHE_INVALIDATE);
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.nocopy_ro_skip_count, 2u);
    M2A_ASSERT_EQ_U64(st.nocopy_clean_run_count, 2u);
    M2A_ASSERT_EQ_U64(st.nocopy_sro_clean_count, 0u);

    /* 2. Bare Shared READONLY noCopy BO (no MAX_READONLY/FILE_BACKED/COW_OR_PRIV): still cleans. */
    m2a_ios_mock_set_host_vm_flags(ctx, M2A_IOS_VM_FLAG_READONLY | M2A_IOS_VM_FLAG_SHARED);
    struct m2a_bo *sro_bo = NULL;
    M2A_ASSERT(m2a_bo_import_host(dev, sro_backing, buf_bytes,
                                  M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, &sro_bo) == M2A_OK);
    M2A_ASSERT((sro_bo->flags & M2A_BO_IMMUTABLE_RO) == 0u);
    m2a_bo_sync_cache(sro_bo, 0ULL, buf_bytes, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.nocopy_ro_skip_count, 2u);
    M2A_ASSERT_EQ_U64(st.nocopy_sro_clean_count, 1u);
    M2A_ASSERT_EQ_U64(st.nocopy_sro_clean_kib, 32u);
    M2A_ASSERT_EQ_U64(st.nocopy_clean_run_count, 3u);

    /* 2b. Shared READONLY with MAX_READONLY, FILE_BACKED, or COW_OR_PRIV: skips repeat clean. */
    const uint32_t imm_masks[3] = {
        M2A_IOS_VM_FLAG_READONLY | M2A_IOS_VM_FLAG_SHARED | M2A_IOS_VM_FLAG_MAX_READONLY,
        M2A_IOS_VM_FLAG_READONLY | M2A_IOS_VM_FLAG_SHARED | M2A_IOS_VM_FLAG_FILE_BACKED,
        M2A_IOS_VM_FLAG_READONLY | M2A_IOS_VM_FLAG_SHARED | M2A_IOS_VM_FLAG_COW_OR_PRIV,
    };
    struct m2a_bo *imm_bos[3] = { NULL, NULL, NULL };
    for (uint32_t i = 0u; i < 3u; i++) {
        m2a_ios_mock_set_host_vm_flags(ctx, imm_masks[i]);
        M2A_ASSERT(m2a_bo_import_host(dev, sro_backing, buf_bytes,
                                      M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                      &imm_bos[i]) == M2A_OK);
        M2A_ASSERT((imm_bos[i]->flags & M2A_BO_IMMUTABLE_RO) != 0u);
        m2a_bo_sync_cache(imm_bos[i], 0ULL, buf_bytes, M2A_CACHE_CLEAN);
    }
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.nocopy_ro_skip_count, 5u);
    M2A_ASSERT_EQ_U64(st.nocopy_ro_skip_kib, 160u);
    M2A_ASSERT_EQ_U64(st.nocopy_sro_clean_count, 1u);
    M2A_ASSERT_EQ_U64(st.nocopy_clean_run_count, 3u);
    for (uint32_t i = 0u; i < 3u; i++) {
        m2a_bo_release(imm_bos[i]);
    }

    /* 3. Writable noCopy BO (flags == 0): must clean normally without ro/sro counts. */
    m2a_ios_mock_set_host_vm_flags(ctx, 0u);
    struct m2a_bo *rw_bo = NULL;
    M2A_ASSERT(m2a_bo_import_host(dev, rw_backing, buf_bytes,
                                  M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, &rw_bo) == M2A_OK);
    M2A_ASSERT((rw_bo->flags & M2A_BO_IMMUTABLE_RO) == 0u);
    m2a_bo_sync_cache(rw_bo, 0ULL, buf_bytes, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_ios_adreno_get_stats(ctx, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.nocopy_ro_skip_count, 5u);
    M2A_ASSERT_EQ_U64(st.nocopy_sro_clean_count, 1u);
    M2A_ASSERT_EQ_U64(st.nocopy_clean_run_count, 4u);

    m2a_bo_release(rw_bo);
    m2a_bo_release(sro_bo);
    m2a_bo_release(ro_bo);
    free(rw_backing);
    free(sro_backing);
    free(ro_backing);
    m2a_device_destroy(dev);
    m2a_ios_adreno_destroy(ctx);
}

void run_ios_adreno_tests(void) {
    printf("Suite: ios_adreno Transport & ABI\n");
    M2A_RUN_TEST(test_ios_service_and_env_config);
    M2A_RUN_TEST(test_ios_abi_submit_packing);
    M2A_RUN_TEST(test_ios_abi_v1_v2_layout_invariants);
    M2A_RUN_TEST(test_ios_custom_selectors_and_vtable_spy);
    M2A_RUN_TEST(test_ios_iosurface_import_and_vma_lifecycle);
    M2A_RUN_TEST(test_ios_v2_mock_full_lifecycle);
    M2A_RUN_TEST(test_ios_v2_tunnel_wrapping_and_env_overrides);
    M2A_RUN_TEST(test_ios_v2_auto_detect_via_spy);
    M2A_RUN_TEST(test_ios_v2_cache_sync_and_iosurface_map_pairing);
    M2A_RUN_TEST(test_ios_v2_iosurface_ro_vs_rw_permissions);
    M2A_RUN_TEST(test_ios_v2_post_submit_note_mask_and_import_no_mem_retry);
    M2A_RUN_TEST(test_ios_v2_vma_cache_hit_and_invalidation);
    M2A_RUN_TEST(test_ios_v2_iosurface_seed_cache_sync_gate);
    M2A_RUN_TEST(test_ios_v2_nocopy_readonly_cache_sync_gate);
    M2A_RUN_TEST(test_ios_bo_hash_over_2048);
    M2A_RUN_TEST(test_ios_multithread_submit_stress);
}
