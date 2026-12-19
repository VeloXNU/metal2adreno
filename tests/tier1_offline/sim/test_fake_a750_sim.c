#include "m2a/m2a.h"
#include "hw/adreno/adreno_pm4.h"
#include "m2a_scenario_runner.h"
#include "m2a_test_harness.h"

#include <string.h>

static void test_fake_a750_36bit_and_39bit_valid_streams(void) {
    uint32_t va_modes[2] = { 36u, 39u };
    for (int m = 0; m < 2; m++) {
        struct m2a_fake_a750_config cfg = {
            .va_bits = va_modes[m],
            .host_page_size = 16384u,
            .client_iova = true,
            .io_coherent = false,
            .post_submit_note = true,
            .strict_cache_sync = true,
        };
        const struct m2a_transport_ops *ops = NULL;
        void *fctx = NULL;
        M2A_ASSERT(m2a_fake_a750_create(&cfg, &ops, &fctx) == M2A_OK);

        struct m2a_device *dev = NULL;
        M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);

        const struct m2a_gpu_caps *caps = m2a_device_caps(dev);
        M2A_ASSERT_EQ_U64(caps->chip_id, 0x43051401u);
        M2A_ASSERT_EQ_U64(caps->gmem_bytes, 0x300000u);
        M2A_ASSERT(caps->uche_trap_base >= caps->va_start + caps->va_size);

        struct m2a_queue *q = NULL;
        M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

        struct m2a_bo *cs_bo = NULL;
        struct m2a_bo *ib2_bo = NULL;
        struct m2a_bo *dst_bo = NULL;
        struct m2a_bo *shader_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, false, &cs_bo) == M2A_OK);
        M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, false, &ib2_bo) == M2A_OK);
        M2A_ASSERT(m2a_bo_alloc(dev, 256u, M2A_BO_GPU_READ_WRITE, false, &dst_bo) == M2A_OK);
        M2A_ASSERT(m2a_bo_alloc(dev, 512u, M2A_BO_SHADER, false, &shader_bo) == M2A_OK);

        /* IB2 performs CP_MEM_WRITE within logical_size */
        struct m2a_cs cs2;
        M2A_ASSERT(m2a_cs_init(&cs2, ib2_bo) == M2A_OK);
        uint32_t magic[2] = { 0xCAFEBABEu, 0xDEAD1234u };
        a7xx_emit_mem_write(&cs2, dst_bo->iova + 248u, magic, 2u); /* [248..256) exact fit */

        struct m2a_cs cs1;
        M2A_ASSERT(m2a_cs_init(&cs1, cs_bo) == M2A_OK);
        m2a_a7xx_hw_ops()->emit_init_hw(&cs1, m2a_device_chip_info(dev));

        /* Exercise Set 0..5 bindless bases (A7xx has 8 sets) */
        for (uint32_t s = 0u; s < 6u; s++) {
            a7xx_emit_bindless_base(&cs1, false, s, dst_bo->iova, M2A_BINDLESS_DESCRIPTOR_64B);
        }
        /* Valid 128B aligned shader start */
        m2a_cs_write_reg64(&cs1, M2A_REG_A7XX_SP_FS_OBJ_START, shader_bo->iova);

        /* Valid BOTH|SYNC -> BV -> BOTH|SYNC -> BR -> BOTH|SYNC state machine */
        a7xx_emit_thread_control(&cs1, M2A_CP_SET_THREAD_BOTH, true);
        a7xx_emit_thread_control(&cs1, M2A_CP_SET_THREAD_BV, false);
        a7xx_emit_thread_control(&cs1, M2A_CP_SET_THREAD_BOTH, true);
        a7xx_emit_thread_control(&cs1, M2A_CP_SET_THREAD_BR, false);
        a7xx_emit_indirect_buffer(&cs1, ib2_bo->iova, m2a_cs_dwords(&cs2));
        a7xx_emit_thread_control(&cs1, M2A_CP_SET_THREAD_BOTH, true);

        struct m2a_flush_state fst;
        struct m2a_arena arena;
        m2a_arena_init(&arena, 4096u);
        m2a_flush_state_init(&fst, &arena);
        m2a_flush_record_write(&fst, dst_bo, M2A_FLUSH_CCU_COLOR);
        uint32_t end_mask = m2a_flush_collect_cb_end(&fst);
        m2a_a7xx_hw_ops()->emit_flush(&cs1, &fst, end_mask);

        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        /* 0-dword IB must be filtered out silently without faulting */
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, ib2_bo, 0u) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs1)) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, ib2_bo) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, dst_bo) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, shader_bo) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);

        /* Verify CP_MEM_WRITE landed and UCHE_TRAP_BASE matches runtime cap */
        uint32_t *dst_ptr = (uint32_t *)m2a_bo_cpu_map(dst_bo);
        M2A_ASSERT(dst_ptr != NULL);
        M2A_ASSERT_EQ_U64(dst_ptr[62], magic[0]);
        M2A_ASSERT_EQ_U64(dst_ptr[63], magic[1]);
        uint64_t trap_lo = m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_UCHE_TRAP_BASE_LO);
        uint64_t trap_hi = m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_UCHE_TRAP_BASE_HI);
        M2A_ASSERT_EQ_U64((trap_hi << 32) | trap_lo, caps->uche_trap_base);
        M2A_ASSERT(m2a_fake_a750_note_count(fctx) >= 1u);

        m2a_arena_destroy(&arena);
        m2a_cmdbuf_release(cb);
        m2a_bo_release(shader_bo);
        m2a_bo_release(dst_bo);
        m2a_bo_release(ib2_bo);
        m2a_bo_release(cs_bo);
        m2a_queue_destroy(q);
        m2a_device_destroy(dev);
        m2a_fake_a750_destroy(fctx);
    }
}

static void expect_fault_on_cs(const char *label, struct m2a_device *dev, struct m2a_queue *q,
                               void *fctx, struct m2a_bo *cs_bo, uint32_t dwords,
                               enum m2a_fake_fault_kind expected_kind) {
    (void)dev;
    m2a_fake_a750_clear_fault(fctx);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, dwords) == M2A_OK);
    m2a_status_t st = m2a_cmdbuf_commit(cb, NULL);
    M2A_ASSERT(st == M2A_ERR_GPU_FAULT);
    (void)m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    m2a_cmdbuf_release(cb);

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    if (fi.kind != expected_kind) {
        fprintf(stderr, "Mutation '%s': expected fault %d, got %d (%s)\n",
                label, (int)expected_kind, (int)fi.kind, fi.detail);
        g_m2a_test_failures++;
    }
}

static void test_mutation_twins_fault_injection(void) {
    struct m2a_fake_a750_config cfg = {
        .va_bits = 36u,
        .host_page_size = 16384u,
        .client_iova = true,
        .io_coherent = false,
        .post_submit_note = true,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&cfg, &ops, &fctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *cs_bo = NULL;
    struct m2a_bo *target_bo = NULL;
    struct m2a_bo *ro_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, false, &cs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 100u, M2A_BO_GPU_READ_WRITE, false, &target_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 512u, M2A_BO_SHADER, false, &ro_bo) == M2A_OK);

    struct m2a_cs cs;
    uint32_t val = 0x11223344u;

    /* 1. Sub-page 1-byte/word OOB past logical_size=100 (still inside 16K physical page!) */
    m2a_cs_init(&cs, cs_bo);
    a7xx_emit_mem_write(&cs, target_bo->iova + 100u, &val, 1u);
    expect_fault_on_cs("subpage_oob", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_OOB_SUBPAGE);

    /* 2. Guard Page OOB past alloc_size (16384) */
    m2a_cs_init(&cs, cs_bo);
    a7xx_emit_mem_write(&cs, target_bo->iova + target_bo->alloc_size, &val, 1u);
    expect_fault_on_cs("guard_page_oob", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_UNMAPPED_IOVA);

    /* 3. READ_ONLY shader BO write violation */
    m2a_cs_init(&cs, cs_bo);
    a7xx_emit_mem_write(&cs, ro_bo->iova, &val, 1u);
    expect_fault_on_cs("read_only_violation", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_READ_ONLY_VIOLATION);

    /* 4. Bad PM4 parity bit */
    m2a_cs_init(&cs, cs_bo);
    a7xx_emit_nop(&cs, 1u);
    cs.start[0] ^= (1u << 15); /* corrupt count parity */
    expect_fault_on_cs("pm4_parity", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_PM4_PARITY);

    /* 5. Truncated PM4 length */
    m2a_cs_init(&cs, cs_bo);
    m2a_cs_pkt7(&cs, M2A_CP_NOP, 5u); /* claim 5 dwords, provide 0 */
    expect_fault_on_cs("pm4_length", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_PM4_LENGTH);

    /* 6. Banned legacy A6xx register offset (0xb800) */
    m2a_cs_init(&cs, cs_bo);
    m2a_cs_write_reg32(&cs, 0xb800u, 1u);
    expect_fault_on_cs("a6xx_banned_reg", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_A6XX_BANNED);

    /* 7. Illegal BV -> BR direct transition without BOTH + SYNC_THREADS */
    m2a_cs_init(&cs, cs_bo);
    a7xx_emit_thread_control(&cs, M2A_CP_SET_THREAD_BV, false);
    a7xx_emit_thread_control(&cs, M2A_CP_SET_THREAD_BR, false);
    expect_fault_on_cs("bv_br_state", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_THREAD_STATE);

    /* 8. Unaligned shader start address (not 128B aligned) */
    m2a_cs_init(&cs, cs_bo);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_SP_CS_OBJ_START, ro_bo->iova + 64u);
    expect_fault_on_cs("shader_align", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_SHADER_ALIGN);

    /* 9. Bindless base pointing to unmapped IOVA */
    m2a_cs_init(&cs, cs_bo);
    a7xx_emit_bindless_base(&cs, false, 3u, 0xdead0000ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    expect_fault_on_cs("bindless_unmapped", dev, q, fctx, cs_bo, m2a_cs_dwords(&cs),
                       M2A_FAKE_FAULT_BINDLESS_OOB);

    /* 10. Direct transport test: uncleaned imported BO triggers strict_cache_sync fault */
    uint8_t host_buf[256];
    memset(host_buf, 0x77, sizeof(host_buf));
    struct m2a_bo *imp_bo = NULL;
    M2A_ASSERT(m2a_bo_import_host(dev, host_buf, sizeof(host_buf),
                                  M2A_BO_GPU_READ_ONLY, &imp_bo) == M2A_OK);
    m2a_fake_a750_clear_fault(fctx);
    struct m2a_ib raw_ib = { .iova = imp_bo->iova, .dwords = 1u, .flags = 0u };
    uint64_t raw_fence = 0u;
    M2A_ASSERT(ops->submit(fctx, m2a_queue_id(q), &raw_ib, 1u, NULL, 0u, NULL, 0u, &raw_fence) ==
               M2A_ERR_GPU_FAULT);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64((uint64_t)fi.kind, (uint64_t)M2A_FAKE_FAULT_CACHE_SYNC);

    m2a_bo_release(imp_bo);
    m2a_bo_release(ro_bo);
    m2a_bo_release(target_bo);
    m2a_bo_release(cs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_fake_a750_compute_dispatch_validation(void) {
    struct m2a_fake_a750_config cfg = {
        .va_bits = 39u,
        .host_page_size = 4096u,
        .client_iova = false,
        .io_coherent = false,
        .post_submit_note = false,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&cfg, &ops, &fctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *shader_bo = NULL;
    struct m2a_bo *src_bo = NULL;
    struct m2a_bo *dst_bo = NULL;
    struct m2a_bo *ts_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &shader_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 1024u, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &src_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 1024u, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &dst_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 64u, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &ts_bo) == M2A_OK);

    uint8_t zeros[256];
    memset(zeros, 0, sizeof(zeros));
    memcpy(m2a_bo_cpu_map(shader_bo), zeros, sizeof(zeros));
    m2a_bo_sync_cache(shader_bo, 0u, sizeof(zeros), M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    const uint32_t consts[4] = { 1u, 2u, 0x3f800000u, 0u };
    const struct m2a_compute_buf_binding bindings[2] = {
        { .set = 0u, .slot = 0u, .kind = M2A_BINDLESS_BUF_IBO_RO, .bo = src_bo, .size_bytes = 1024u, .elem_bytes = 4u },
        { .set = 0u, .slot = 1u, .kind = M2A_BINDLESS_BUF_IBO_RW, .bo = dst_bo, .size_bytes = 1024u, .elem_bytes = 4u },
    };

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.shader_bo = shader_bo;
    disp.shader_bytes = 256u;
    disp.full_regs = 3u;
    disp.branchstack = 1u;
    disp.constlen_vec4 = 4u;
    disp.merged_regs = true;
    disp.early_preamble = true;
    disp.local_id_regid = 0x00u;
    disp.linear_local_id_regid = 0xfcu;
    disp.workgroup_id_regid = 0xc0u;
    disp.workgroup_size_regid = 0xfcu;
    disp.workgroup_offset_regid = 0xfcu;
    disp.uses_bindless_ibo = true;
    disp.num_ibo = 2u;
    disp.local_size[0] = 64u;
    disp.local_size[1] = 1u;
    disp.local_size[2] = 1u;
    disp.workgroups[0] = 2u;
    disp.workgroups[1] = 1u;
    disp.workgroups[2] = 1u;
    disp.const_dwords = consts;
    disp.const_dword_count = 4u;
    disp.bindings = bindings;
    disp.binding_count = 2u;
    disp.timestamp_bo = ts_bo;

    m2a_a7xx_hw_ops()->emit_compute(cb, &disp);

    uint64_t epoch = 0u;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(ts_bo);
    m2a_bo_release(dst_bo);
    m2a_bo_release(src_bo);
    m2a_bo_release(shader_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_fake_a750_sysmem_scenarios_pm4_validation(void) {
    struct m2a_fake_a750_config cfg = {
        .va_bits = 39u,
        .host_page_size = 4096u,
        .client_iova = false,
        .io_coherent = false,
        .post_submit_note = false,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&cfg, &ops, &fctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);

    static const char *const ids[] = {"C02", "C03", "C04", "C05", "C06", "C07", "C08", "C10"};
    for (size_t i = 0u; i < sizeof(ids) / sizeof(ids[0]); i++) {
        struct m2a_scenario_result res;
        struct m2a_fake_fault_info fi;
        /* FakeA750 checks PM4 parity, IB bounds, RO protection & zero A6xx regs without rasterizing pixels. */
        (void)m2a_run_render_scenario(dev, ids[i], &res);
        M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    }

    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

int main(void) {
    printf("=== m2a Tier 1 FakeA750 Simulation & Mutation Suite ===\n");
    M2A_RUN_TEST(test_fake_a750_36bit_and_39bit_valid_streams);
    M2A_RUN_TEST(test_mutation_twins_fault_injection);
    M2A_RUN_TEST(test_fake_a750_compute_dispatch_validation);
    M2A_RUN_TEST(test_fake_a750_sysmem_scenarios_pm4_validation);

    if (g_m2a_test_failures != 0) {
        fprintf(stderr, "TOTAL FAILURES: %d\n", g_m2a_test_failures);
        return 1;
    }
    printf("ALL TIER 1 SIM & MUTATION TESTS PASSED\n");
    return 0;
}
