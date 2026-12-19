#include "m2a_test_harness.h"
#include "test_suites.h"

#include "hw/adreno/adreno_bindless.h"
#include "hw/adreno/adreno_pm4.h"
#include "m2a/m2a.h"
#include "m2a/m2a_transport.h"
#include "m2a_pixel_diff.h"
#include "m2a_scenario_runner.h"

#include <math.h>
#include <string.h>

static bool cs_contains_pkt7(const struct m2a_cs *cs, uint32_t opcode) {
    uint32_t count = m2a_cs_dwords(cs);
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = cs->start[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == opcode) {
                return true;
            }
            uint32_t payload = w & 0x3fffu;
            i += payload;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t cnt = w & 0x7fu;
            i += cnt;
        }
    }
    return false;
}

static bool cs_contains_pkt4_reg(const struct m2a_cs *cs, uint32_t reg) {
    uint32_t count = m2a_cs_dwords(cs);
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = cs->start[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t base = (w >> 8) & 0x3ffffu;
            uint32_t cnt = w & 0x7fu;
            if (reg >= base && reg < base + cnt) {
                return true;
            }
            i += cnt;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t payload = w & 0x3fffu;
            i += payload;
        }
    }
    return false;
}

static bool cs_read_pkt4_reg(const struct m2a_cs *cs, uint32_t reg, uint32_t *out_val) {
    uint32_t count = m2a_cs_dwords(cs);
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = cs->start[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t base = (w >> 8) & 0x3ffffu;
            uint32_t cnt = w & 0x7fu;
            if (reg >= base && reg < base + cnt && (i + 1u + (reg - base)) < count) {
                if (out_val) {
                    *out_val = cs->start[i + 1u + (reg - base)];
                }
                return true;
            }
            i += cnt;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t payload = w & 0x3fffu;
            i += payload;
        }
    }
    return false;
}

static bool cs_find_load_state6(const struct m2a_cs *cs,
                                uint32_t dst_off,
                                uint32_t state_type,
                                uint32_t num_units,
                                uint32_t first_dw0,
                                uint32_t first_dw1) {
    uint32_t count = m2a_cs_dwords(cs);
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = cs->start[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t op = (w >> 16) & 0x7fu;
            uint32_t payload = w & 0x3fffu;
            if (op == M2A_CP_LOAD_STATE6_FRAG && payload >= 5u && (i + payload) < count) {
                uint32_t h0 = cs->start[i + 1u];
                uint32_t cur_off = h0 & 0x3fffu;
                uint32_t cur_type = (h0 >> 14) & 0x3u;
                uint32_t cur_sb = (h0 >> 18) & 0xfu;
                uint32_t cur_units = (h0 >> 22) & 0x3ffu;
                if (cur_off == dst_off && cur_type == state_type &&
                    cur_sb == M2A_A7XX_SB_CS_SHADER && cur_units == num_units &&
                    cs->start[i + 4u] == first_dw0 && cs->start[i + 5u] == first_dw1) {
                    return true;
                }
            }
            i += payload;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t cnt = w & 0x7fu;
            i += cnt;
        }
    }
    return false;
}

static void test_bindless_set_sizes_and_packing(void) {
    M2A_ASSERT_EQ_U64((uint64_t)a7xx_bindless_set_desc_size(0u), (uint64_t)M2A_BINDLESS_DESCRIPTOR_64B);
    M2A_ASSERT_EQ_U64((uint64_t)a7xx_bindless_set_desc_size(1u), (uint64_t)M2A_BINDLESS_DESCRIPTOR_64B);
    M2A_ASSERT_EQ_U64((uint64_t)a7xx_bindless_set_desc_size(2u), (uint64_t)M2A_BINDLESS_DESCRIPTOR_16B);
    M2A_ASSERT_EQ_U64((uint64_t)a7xx_bindless_set_desc_size(3u), (uint64_t)M2A_BINDLESS_DESCRIPTOR_64B);
    M2A_ASSERT_EQ_U64((uint64_t)a7xx_bindless_set_desc_size(4u), (uint64_t)M2A_BINDLESS_DESCRIPTOR_16B);
    M2A_ASSERT_EQ_U64((uint64_t)a7xx_bindless_set_desc_size(5u), (uint64_t)M2A_BINDLESS_DESCRIPTOR_64B);

    M2A_ASSERT_EQ_U64(a7xx_bindless_set_stride_bytes(0u), 64ULL);
    M2A_ASSERT_EQ_U64(a7xx_bindless_set_stride_bytes(2u), 16ULL);
    M2A_ASSERT_EQ_U64(a7xx_bindless_set_stride_bytes(3u), 64ULL);
    M2A_ASSERT_EQ_U64(a7xx_bindless_set_stride_bytes(4u), 16ULL);

    uint32_t ubo_desc[16];
    a7xx_pack_ubo_desc64(ubo_desc, 0x1234567890ULL, 20ULL);
    M2A_ASSERT_EQ_U64(ubo_desc[0], 0x34567890ULL);
    M2A_ASSERT_EQ_U64(ubo_desc[1] & 0x1ffffu, 0x12ULL);
    M2A_ASSERT_EQ_U64((ubo_desc[1] >> 17) & 0x7fffu, 2ULL);
    for (uint32_t i = 2u; i < 16u; i++) {
        M2A_ASSERT_EQ_U64(ubo_desc[i], 0ULL);
    }

    uint32_t ibo_desc[16];
    a7xx_pack_ibo_buf_desc64(ibo_desc, 0x80001010ULL, 256ULL, 4u);
    M2A_ASSERT_EQ_U64((ibo_desc[0] >> 4) & 0xfffu, 0ULL); /* 1-ch UINT buffer swizzle is X,X,X,X */
    M2A_ASSERT_EQ_U64((ibo_desc[0] >> 22) & 0xffu, 0x4bu);
    M2A_ASSERT_EQ_U64(ibo_desc[1], 64ULL);
    M2A_ASSERT_EQ_U64((ibo_desc[2] >> 16) & 0x3fu, 4ULL); /* 0x10 / 4 */
    M2A_ASSERT_EQ_U64((ibo_desc[2] >> 29) & 0x7u, 4ULL);  /* TEX_TYPE_BUFFER */
    M2A_ASSERT_EQ_U64(ibo_desc[4], 0x80001000ULL);
    M2A_ASSERT_EQ_U64(ibo_desc[5], 0ULL);

    /* 16-bit device_buffer (FMT_16_UINT = 0x18) with DIV_ROUND_UP & unaligned base. */
    a7xx_pack_ibo_buf_desc64(ibo_desc, 0x80001006ULL, 7ULL, 2u);
    M2A_ASSERT_EQ_U64((ibo_desc[0] >> 4) & 0xfffu, 0ULL);
    M2A_ASSERT_EQ_U64((ibo_desc[0] >> 22) & 0xffu, 0x18u);
    M2A_ASSERT_EQ_U64(ibo_desc[1], 4ULL); /* ceil(7 / 2) */
    M2A_ASSERT_EQ_U64((ibo_desc[2] >> 16) & 0x3fu, 3ULL); /* 0x06 / 2 */
    M2A_ASSERT_EQ_U64(ibo_desc[4], 0x80001000ULL);

    /* 8-bit device_buffer (FMT_8_UINT = 0x05). */
    a7xx_pack_ibo_buf_desc64(ibo_desc, 0x80001005ULL, 19ULL, 1u);
    M2A_ASSERT_EQ_U64((ibo_desc[0] >> 4) & 0xfffu, 0ULL);
    M2A_ASSERT_EQ_U64((ibo_desc[0] >> 22) & 0xffu, 0x05u);
    M2A_ASSERT_EQ_U64(ibo_desc[1], 19ULL);
    M2A_ASSERT_EQ_U64((ibo_desc[2] >> 16) & 0x3fu, 5ULL);

    /* Multi-row IBO (> 32767 elements) splits across width (bits 0..14) and height (bits 15..29). */
    a7xx_pack_ibo_buf_desc64(ibo_desc, 0x80001000ULL, 131072ULL, 2u);
    M2A_ASSERT_EQ_U64((ibo_desc[0] >> 4) & 0xfffu, 0ULL);
    M2A_ASSERT_EQ_U64((ibo_desc[0] >> 22) & 0xffu, 0x18u);
    M2A_ASSERT_EQ_U64(ibo_desc[1], (2ULL << 15));
}

static void test_pixel_diff_helpers(void) {
    const uint32_t u_exp[4] = { 10u, 20u, 30u, 40u };
    const uint32_t u_ok[4]  = { 10u, 20u, 30u, 40u };
    const uint32_t u_bad[4] = { 10u, 20u, 35u, 40u };
    struct m2a_int_diff_stats ist;

    M2A_ASSERT(m2a_diff_u32_exact(u_ok, u_exp, 4u, &ist));
    M2A_ASSERT_EQ_U64(ist.max_abs_diff, 0ULL);
    M2A_ASSERT_EQ_U64(ist.mismatch_count, 0ULL);

    M2A_ASSERT(!m2a_diff_u32_exact(u_bad, u_exp, 4u, &ist));
    M2A_ASSERT_EQ_U64(ist.max_abs_diff, 5ULL);
    M2A_ASSERT_EQ_U64(ist.mismatch_count, 1ULL);
    M2A_ASSERT_EQ_U64(ist.first_mismatch_idx, 2ULL);

    const float f_exp[3]  = { 1.0f, -2.5f, 0.0f };
    const float f_1ulp[3] = { nextafterf(1.0f, 2.0f), -2.5f, -0.0f };
    const float f_2ulp[3] = { nextafterf(nextafterf(1.0f, 2.0f), 2.0f), -2.5f, 0.0f };
    struct m2a_float_diff_stats fst;

    M2A_ASSERT(m2a_diff_f32_ulp(f_1ulp, f_exp, 3u, 1u, &fst));
    M2A_ASSERT_EQ_U64(fst.max_ulp_diff, 1ULL);
    M2A_ASSERT(!m2a_diff_f32_ulp(f_2ulp, f_exp, 3u, 1u, &fst));
    M2A_ASSERT_EQ_U64(fst.max_ulp_diff, 2ULL);

    uint8_t img_a[4u * 4u * 4u];
    uint8_t img_b[4u * 4u * 4u];
    for (size_t i = 0u; i < sizeof(img_a); i++) {
        img_a[i] = (uint8_t)((i * 7u) & 0xffu);
        img_b[i] = img_a[i];
    }
    struct m2a_image_diff_stats imst;
    M2A_ASSERT(m2a_diff_rgba8(img_a, img_b, 4u, 4u, 16u, &imst));
    M2A_ASSERT_EQ_U64(imst.max_abs_u8, 0ULL);
    M2A_ASSERT(imst.ssim > 0.9999);

    img_b[0] = (uint8_t)(img_a[0] ^ 0x04u);
    M2A_ASSERT(m2a_diff_rgba8(img_a, img_b, 4u, 4u, 16u, &imst));
    M2A_ASSERT(imst.max_abs_u8 > 0u);
    M2A_ASSERT(imst.rmse > 0.0);
}

static void test_init_hw_kernel_protected_toggle(void) {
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

    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, false, &cs_bo) == M2A_OK);

    struct m2a_chip_info chip_prot = *m2a_device_chip_info(dev);
    chip_prot.kernel_protected_regs = true;

    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    a7xx_hw_emit_init_hw(&cs, &chip_prot);
    M2A_ASSERT(cs_contains_pkt7(&cs, M2A_CP_THREAD_CONTROL));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_SP_MODE_CONTROL));
    M2A_ASSERT(!cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_RBBM_NC_MODE_CNTL));
    M2A_ASSERT(!cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_UCHE_TRAP_BASE));

    m2a_cs_reset(&cs);
    chip_prot.kernel_protected_regs = false;
    a7xx_hw_emit_init_hw(&cs, &chip_prot);
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_RBBM_NC_MODE_CNTL));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_UCHE_TRAP_BASE));

    m2a_bo_release(cs_bo);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_compute_dispatch_pm4_packets(void) {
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
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    const uint32_t *sh_words = NULL;
    uint32_t sh_count = 0u;
    m2a_c01_reference_shader(&sh_words, &sh_count);

    struct m2a_bo *shader_bo = NULL;
    struct m2a_bo *src_bo = NULL;
    struct m2a_bo *dst_bo = NULL;
    struct m2a_bo *ts_bo = NULL;
    struct m2a_bo *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &shader_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 512u, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &src_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 512u, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &dst_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 64u, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &ts_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &cs_bo) == M2A_OK);

    memcpy(m2a_bo_cpu_map(shader_bo), sh_words, (size_t)sh_count * 4u);
    m2a_bo_sync_cache(shader_bo, 0u, (size_t)sh_count * 4u, M2A_CACHE_CLEAN);

    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);

    const uint32_t consts[4] = { 3u, 7u, 0x3f800000u, 0x40000000u };
    const struct m2a_compute_buf_binding bindings[2] = {
        { .set = 0u, .slot = 0u, .kind = M2A_BINDLESS_BUF_IBO_RO, .bo = src_bo, .size_bytes = 512u, .elem_bytes = 4u },
        { .set = 0u, .slot = 1u, .kind = M2A_BINDLESS_BUF_IBO_RW, .bo = dst_bo, .size_bytes = 512u, .elem_bytes = 4u },
    };

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.shader_bo = shader_bo;
    disp.shader_bytes = sh_count * 4u;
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
    disp.workgroups[0] = 1u;
    disp.workgroups[1] = 1u;
    disp.workgroups[2] = 1u;
    disp.const_dwords = consts;
    disp.const_dword_count = 4u;
    disp.bindings = bindings;
    disp.binding_count = 2u;
    disp.timestamp_bo = ts_bo;
    disp.cs = &cs;

    m2a_a7xx_hw_ops()->emit_compute(cb, &disp);

    M2A_ASSERT(cs_contains_pkt7(&cs, M2A_CP_SET_MARKER));
    M2A_ASSERT(cs_contains_pkt7(&cs, M2A_CP_LOAD_STATE6_FRAG));
    M2A_ASSERT(cs_contains_pkt7(&cs, M2A_CP_EXEC_CS));
    M2A_ASSERT(cs_contains_pkt7(&cs, M2A_CP_REG_TO_MEM));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_SP_CS_CONFIG));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_HLSQ_CS_CNTL));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_SP_CS_CTRL_REG0));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_SP_CS_INSTRLEN));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_SP_CS_BINDLESS_BASE(0u)));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_HLSQ_CS_NDRANGE_0));
    M2A_ASSERT(cs_contains_pkt4_reg(&cs, M2A_REG_A7XX_HLSQ_CS_LAST_LOCAL_SIZE));
    uint32_t sp_cntl0 = 0u;
    M2A_ASSERT(cs_read_pkt4_reg(&cs, M2A_REG_A7XX_SP_CS_CNTL_0, &sp_cntl0));
    M2A_ASSERT_EQ_U64(sp_cntl0 & 0xffu, 0xc0ULL);
    M2A_ASSERT_EQ_U64((sp_cntl0 >> 24) & 0xffu, 0x00ULL);

    /* Verify driver_params UBO with non-zero offset & non-preamble ST_CONSTANTS path. */
    struct m2a_bo *dp_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 512u, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &dp_bo) == M2A_OK);
    m2a_cs_reset(&cs);
    disp.has_driver_params_ubo = true;
    disp.driver_params_ubo_slot = 2u;
    disp.driver_params_ubo_size = 12u;
    disp.driver_params_bo = dp_bo;
    disp.driver_params_offset = 0x80ULL;
    m2a_a7xx_hw_ops()->emit_compute(cb, &disp);
    uint64_t expected_iova = dp_bo->iova + 0x80ULL;
    uint32_t exp_ubo[16];
    a7xx_pack_ubo_desc64(exp_ubo, expected_iova, 64ULL);
    M2A_ASSERT(cs_find_load_state6(&cs, 2u, M2A_A7XX_ST_UBO, 1u, exp_ubo[0], exp_ubo[1]));

    m2a_cs_reset(&cs);
    const uint32_t dp_dwords[12] = { 2u, 14u, 1u, 3u, 0u, 0u, 0u, 64u, 64u, 4u, 1u, 6u };
    disp.has_driver_params_ubo = false;
    disp.driver_params_bo = NULL;
    disp.driver_params_offset = 0ULL;
    disp.driver_params_dwords = dp_dwords;
    disp.driver_params_dword_count = 12u;
    disp.driver_params_dst_vec4 = 6u;
    m2a_a7xx_hw_ops()->emit_compute(cb, &disp);
    M2A_ASSERT(cs_find_load_state6(&cs, 6u, M2A_A7XX_ST_CONSTANTS, 3u, 2u, 14u));

    m2a_bo_release(dp_bo);

    m2a_cs_reset(&cs);
    disp.driver_params_dwords = NULL;
    disp.driver_params_dword_count = 0u;
    disp.driver_params_dst_vec4 = 0u;
    m2a_a7xx_hw_ops()->emit_compute(cb, &disp);

    m2a_bo_sync_cache(cs_bo, 0u, (uint64_t)m2a_cs_dwords(&cs) * 4u, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info ffi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &ffi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(cs_bo);
    m2a_bo_release(ts_bo);
    m2a_bo_release(dst_bo);
    m2a_bo_release(src_bo);
    m2a_bo_release(shader_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

void run_a7xx_compute_and_diff_tests(void) {
    M2A_RUN_TEST(test_bindless_set_sizes_and_packing);
    M2A_RUN_TEST(test_pixel_diff_helpers);
    M2A_RUN_TEST(test_init_hw_kernel_protected_toggle);
    M2A_RUN_TEST(test_compute_dispatch_pm4_packets);
}
