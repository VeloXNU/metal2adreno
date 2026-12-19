/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Tier 1 offline unit & simulator tests for Adreno 840 (SM8850 / A8xx) backend. */
#include "m2a/m2a.h"
#include "m2a/m2a_transport.h"
#include "hw/common/m2a_cs.h"
#include "hw/a8xx/a8xx_gmem.h"
#include "hw/adreno/adreno_render.h"
#include "hw/a8xx/a8xx_regs.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Scan a Type-4 PM4 stream for (reg_offset, value) pair. */
static bool cs_find_reg32(const struct m2a_cs *cs, uint32_t target_reg, uint32_t *out_val) {
    uint32_t len = m2a_cs_dwords(cs);
    uint32_t i = 0u;
    while (i < len) {
        uint32_t hdr = cs->start[i];
        uint32_t type = hdr >> 28;
        if (type == 4u) {
            uint32_t reg = (hdr >> 8) & 0x3ffffu;
            uint32_t cnt = hdr & 0x7fu;
            if (i + 1u + cnt > len) break;
            for (uint32_t k = 0u; k < cnt; ++k) {
                if (reg + k == target_reg) {
                    if (out_val) *out_val = cs->start[i + 1u + k];
                    return true;
                }
            }
            i += 1u + cnt;
        } else if (type == 7u) {
            uint32_t cnt = hdr & 0x7fffu;
            i += 1u + cnt;
        } else {
            i++;
        }
    }
    return false;
}

static struct m2a_chip_info make_a840_chip(void) {
    struct m2a_chip_info c;
    memset(&c, 0, sizeof(c));
    c.chip_id = M2A_A840_CHIP_ID;
    c.gpu_id = M2A_A840_GPU_ID;
    c.gen = M2A_GEN_8XX;
    c.gmem_bytes = M2A_A840_GMEM_BYTES;
    c.gmem_base = 0x00100000ULL;
    c.va_start = 0x10000000ULL;
    c.va_size = 0x100000000ULL;
    c.ubwc_version = M2A_A840_UBWC_VERSION;
    c.has_bv_br = true;
    c.has_hw_binning = true;
    c.load_consts_preamble = true;
    return c;
}

static void test_a840_ops_dispatch_and_init_hw(void) {
    struct m2a_chip_info a840 = make_a840_chip();
    struct m2a_chip_info a750 = a840;
    a750.gen = M2A_GEN_7XX;
    a750.gpu_id = 750u;

    assert(m2a_hw_ops_for_chip(&a840) == m2a_a8xx_hw_ops());
    assert(m2a_hw_ops_for_chip(&a750) == m2a_a7xx_hw_ops());

    uint32_t buf[512];
    struct m2a_cs cs;
    assert(m2a_cs_init_external(&cs, buf, 512u) == M2A_OK);
    m2a_hw_ops_for_chip(&a840)->emit_init_hw(&cs, &a840);
    assert(m2a_cs_dwords(&cs) > 30u);

    uint32_t val = 0u;
    assert(cs_find_reg32(&cs, M2A_REG_A8XX_PC_MODE_CNTL, &val) && val == 0x00003f00u);
    assert(cs_find_reg32(&cs, M2A_REG_A8XX_PC_UNKNOWN_980B, &val) && val == 0x00800280u);
    assert(cs_find_reg32(&cs, M2A_REG_A8XX_RB_RESOLVE_CNTL_5, &val) && val == 0x00000001u);
    assert(cs_find_reg32(&cs, M2A_REG_A8XX_TPL1_PS_ROTATION_CNTL, &val) && val == 0x00000000u);
    assert(cs_find_reg32(&cs, M2A_REG_A8XX_SP_UNKNOWN_AB23, &val) && val == 0x00000000u);
    for (uint32_t k = 0u; k < 6u; ++k) {
        assert(cs_find_reg32(&cs, M2A_REG_A8XX_GRAS_BIN_FOVEAT_XY_FDM_BASE + k, &val) && val == 0u);
    }
    assert(cs_find_reg32(&cs, M2A_REG_A7XX_RB_CCU_CNTL2, &val));
    printf("PASS test_a840_ops_dispatch_and_init_hw (dwords=%u)\n", m2a_cs_dwords(&cs));
}

static void test_a840_gmem_18mib_honor_win(void) {
    struct m2a_chip_info a840 = make_a840_chip();
    struct a7xx_gmem_attach_req reqs[2] = {
        { .cpp = 4u, .samples = 1u, .is_depth_stencil = false, .has_separate_stencil = false },
        { .cpp = 4u, .samples = 1u, .is_depth_stencil = true,  .has_separate_stencil = false },
    };

    /* Honor WIN 6.83" OLED portrait 1280x2800 with 18 MiB Adreno 840 GMEM */
    struct a7xx_gmem_config cfg;
    assert(a8xx_gmem_partition(&a840, 1280u, 2800u, 1u, 2u, reqs, false, &cfg) == M2A_OK);
    assert(cfg.possible && cfg.nbins >= 1u && cfg.nbins <= 6u && cfg.used_pipes >= 1u);
    assert(cfg.total_gmem_bytes == M2A_A840_GMEM_BYTES);
    assert(cfg.gmem_used_bytes <= M2A_A840_GMEM_BYTES);

    /* MSAA 4x 1800x2880 multi-bin stress partition */
    reqs[0].cpp = 16u; reqs[0].samples = 4u;
    reqs[1].cpp = 16u; reqs[1].samples = 4u;
    assert(a8xx_gmem_partition(&a840, 1800u, 2880u, 1u, 2u, reqs, true, &cfg) == M2A_OK);
    assert(cfg.possible && cfg.nbins >= 2u && cfg.nbins <= 16u && cfg.gmem_used_bytes <= M2A_A840_GMEM_BYTES);
    printf("PASS test_a840_gmem_18mib_honor_win (nbins=%u gmem_used=%u KiB / %u KiB)\n",
           cfg.nbins, cfg.gmem_used_bytes / 1024u, cfg.total_gmem_bytes / 1024u);
}

static void test_a840_fake_transport_submit_roundtrip(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u,
        .host_page_size = 16384u,
        .client_iova = true,
        .io_coherent = false,
        .post_submit_note = true,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *tr_ops = NULL;
    void *fctx = NULL;
    assert(m2a_fake_a840_create(&fcfg, &tr_ops, &fctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    assert(m2a_device_create(tr_ops, fctx, NULL, &dev) == M2A_OK && dev != NULL);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    assert(chip->gen == M2A_GEN_8XX && chip->gpu_id == 840u && chip->chip_id == M2A_A840_CHIP_ID);
    assert(chip->gmem_bytes == M2A_A840_GMEM_BYTES && chip->ubwc_version == M2A_A840_UBWC_VERSION);

    struct m2a_queue *q = NULL;
    assert(m2a_queue_create(dev, 0u, &q) == M2A_OK && q != NULL);

    struct m2a_bo *cs_bo = NULL;
    assert(m2a_bo_alloc(dev, 4096u, M2A_BO_CMD_STREAM, false, &cs_bo) == M2A_OK && cs_bo != NULL);

    struct m2a_cs cs;
    assert(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    const struct m2a_hw_ops *hw = m2a_hw_ops_for_chip(chip);
    assert(hw == m2a_a8xx_hw_ops());
    hw->emit_init_hw(&cs, chip);

    struct m2a_flush_state fst;
    struct m2a_arena arena;
    m2a_arena_init(&arena, 4096u);
    m2a_flush_state_init(&fst, &arena);
    hw->emit_flush(&cs, &fst, M2A_FLUSH_CCU_COLOR | M2A_FLUSH_UCHE);
    assert(m2a_cs_dwords(&cs) > 30u);

    struct m2a_cmdbuf *cb = NULL;
    assert(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    assert(m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs)) == M2A_OK);
    assert(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    assert(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);

    /* Verify simulated GPU register file received Adreno 840 magic regs */
    assert(m2a_fake_a750_read_reg(fctx, M2A_REG_A8XX_PC_MODE_CNTL) == 0x00003f00u);
    assert(m2a_fake_a750_read_reg(fctx, M2A_REG_A8XX_PC_UNKNOWN_980B) == 0x00800280u);
    assert(m2a_fake_a750_read_reg(fctx, M2A_REG_A8XX_RB_RESOLVE_CNTL_5) == 0x00000001u);
    assert(m2a_fake_a750_read_reg(fctx, M2A_REG_A8XX_TPL1_PS_ROTATION_CNTL) == 0x00000000u);

    m2a_cmdbuf_release(cb);
    m2a_arena_destroy(&arena);
    m2a_bo_release(cs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
    printf("PASS test_a840_fake_transport_submit_roundtrip (regfile verified)\n");
}

static void test_a840_auto_binning(void) {
    struct m2a_chip_info chip = make_a840_chip();
    struct m2a_render_pass pass = {0};
    pass.width = 1272;
    pass.height = 2800;
    pass.color_count = 1;
    pass.colors[0].memoryless = true;
    pass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    pass.colors[0].samples = 1;
    pass.uses_fb_fetch = true;
    pass.auto_hw_binning = true;
    struct a7xx_gmem_config cfg;
    bool use;
    assert(a7xx_render_plan_gmem(&pass, &chip, &use, &cfg) == M2A_OK);
    assert(use && cfg.nbins == 1 && !cfg.hw_binning);
    assert(cfg.bin_w >= pass.width && cfg.bin_h >= pass.height);
    pass.force_hw_binning = true;
    assert(a7xx_render_plan_gmem(&pass, &chip, &use, &cfg) == M2A_OK);
    assert(use && cfg.nbins > 1 && cfg.hw_binning);
    pass.force_hw_binning = false;
    pass.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    assert(a7xx_render_plan_gmem(&pass, &chip, &use, &cfg) == M2A_OK);
    assert(use && cfg.nbins > 1 && cfg.attach_gmem_sizes[0] <= cfg.usable_gmem_bytes);
    puts("PASS test_a840_auto_binning");
}

static void test_a840_texture_layout(void) {
    struct m2a_chip_info chip = make_a840_chip();
    struct a7xx_tex_desc desc = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 1272, .height = 2800, .depth = 1,
        .mip_levels = 1, .array_layers = 1, .samples = 1,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ
    };
    struct a7xx_tex_layout l;
    assert(a7xx_tex_layout_init(&l, &desc, &chip) == M2A_OK);
    assert(l.gen == m2a_a8xx_gen_ops() && l.tile_mode == A7XX_TILE_3 && !l.ubwc_enabled);
    assert(l.pitch0 >= desc.width * 4 && l.total_size >= l.pitch0 * desc.height);
    desc.usage_flags |= M2A_TEX_USAGE_ALLOW_UBWC;
    assert(a7xx_tex_layout_init(&l, &desc, &chip) == M2A_OK);
    assert(l.gen == m2a_a8xx_gen_ops() && l.tile_mode == A7XX_TILE_3 && l.ubwc_enabled);
    desc.usage_flags &= ~(uint32_t)M2A_TEX_USAGE_ALLOW_UBWC;
    desc.explicit_pitch = 5120;
    assert(a7xx_tex_layout_init(&l, &desc, &chip) == M2A_OK);
    assert(l.tile_mode == A7XX_TILE_LINEAR && l.pitch0 == desc.explicit_pitch);
    desc.explicit_pitch = 0;
    desc.usage_flags |= M2A_TEX_USAGE_LINEAR;
    assert(a7xx_tex_layout_init(&l, &desc, &chip) == M2A_OK);
    assert(l.tile_mode == A7XX_TILE_LINEAR && !l.ubwc_enabled);
    puts("PASS test_a840_texture_layout");
}

static bool cs_any_reg32(const struct m2a_cs *cs, uint32_t target_reg,
                         bool check_forbidden_val, uint32_t forbidden_val,
                         uint32_t *out_last_val) {
    uint32_t len = m2a_cs_dwords(cs);
    uint32_t i = 0u;
    bool found = false;
    while (i < len) {
        uint32_t hdr = cs->start[i];
        uint32_t type = hdr >> 28;
        if (type == 4u) {
            uint32_t reg = (hdr >> 8) & 0x3ffffu;
            uint32_t cnt = hdr & 0x7fu;
            if (i + 1u + cnt > len) break;
            for (uint32_t k = 0u; k < cnt; ++k) {
                if (reg + k == target_reg) {
                    uint32_t v = cs->start[i + 1u + k];
                    if (check_forbidden_val) assert(v != forbidden_val);
                    if (out_last_val) *out_last_val = v;
                    found = true;
                }
            }
            i += 1u + cnt;
        } else if (type == 7u) {
            uint32_t cnt = hdr & 0x7fffu;
            i += 1u + cnt;
        } else {
            i++;
        }
    }
    return found;
}

static void assert_a840_sysmem_ccu_stream(const struct m2a_cs *cs) {
    /* Must NEVER emit A7xx raw VPC/PC regs or overlapping 0xc0000000 CCU_CNTL on A840. */
    assert(!cs_any_reg32(cs, M2A_A8XX_XML_VPC_GS_CLIP_CULL_CNTL, false, 0u, NULL)); /* 0x9308 */
    assert(!cs_any_reg32(cs, M2A_A8XX_XML_VPC_DS_CLIP_CULL_CNTL, false, 0u, NULL)); /* 0x9309 */
    assert(!cs_any_reg32(cs, M2A_A8XX_XML_PC_STEREO_RENDERING_CNTL, false, 0u, NULL)); /* 0x9b09 */

    uint32_t ccu_cntl = 0u;
    assert(cs_any_reg32(cs, M2A_A8XX_XML_RB_CCU_CACHE_CNTL, true, 0xc0000000u, &ccu_cntl));
    uint32_t color_off = (ccu_cntl & 0x3fffu) << 12;
    uint32_t depth_off = ((ccu_cntl >> 16) & 0x3fffu) << 12;
    assert(color_off != depth_off);
    assert(color_off > depth_off);

    uint32_t vpc_base = 0u;
    assert(cs_any_reg32(cs, M2A_A8XX_XML_VPC_ATTR_BUF_GMEM_BASE, false, 0u, &vpc_base));
    assert(vpc_base > color_off);
}

static void test_a840_gmem_to_sysmem_and_blit_ccu(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u,
        .host_page_size = 16384u,
        .client_iova = true,
        .io_coherent = false,
        .post_submit_note = true,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *tr_ops = NULL;
    void *fctx = NULL;
    assert(m2a_fake_a840_create(&fcfg, &tr_ops, &fctx) == M2A_OK);

    struct m2a_device *dev = NULL;
    assert(m2a_device_create(tr_ops, fctx, NULL, &dev) == M2A_OK && dev != NULL);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    assert(chip->gen == M2A_GEN_8XX);

    struct m2a_queue *q = NULL;
    assert(m2a_queue_create(dev, 0u, &q) == M2A_OK && q != NULL);
    struct m2a_cmdbuf *cb = NULL;
    assert(m2a_cmdbuf_begin(q, &cb) == M2A_OK && cb != NULL);

    struct m2a_bo *rt_bo = NULL;
    assert(m2a_bo_alloc(dev, 256ULL * 256ULL * 4ULL, M2A_BO_GPU_READ_WRITE, true, &rt_bo) == M2A_OK);

    /* 1) GMEM pass sets ccu_mode = 2. */
    uint32_t rp1_buf[4096];
    struct m2a_cs rp1_cs;
    assert(m2a_cs_init_external(&rp1_cs, rp1_buf, 4096u) == M2A_OK);
    struct m2a_render_pass rp1 = {0};
    rp1.width = 256u;
    rp1.height = 256u;
    rp1.color_count = 1u;
    rp1.colors[0].bo = rt_bo;
    rp1.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp1.colors[0].pitch = 256u * 4u;
    rp1.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp1.colors[0].store_op = A7XX_STORE_STORE;
    rp1.chip = chip;
    rp1.cs = &rp1_cs;
    rp1.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    struct a7xx_render_encoder *enc = NULL;
    assert(a7xx_render_pass_begin(cb, &rp1, &enc) == M2A_OK && enc != NULL);
    assert(a7xx_render_pass_end(enc) == M2A_OK);

    struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);
    assert(fst != NULL && fst->ccu_mode == 2u);

    /* 2) GMEM -> SYSMEM transition must emit A840 CCU/VPC regs and zero A7xx raw offsets. */
    uint32_t rp2_buf[4096];
    struct m2a_cs rp2_cs;
    assert(m2a_cs_init_external(&rp2_cs, rp2_buf, 4096u) == M2A_OK);
    struct m2a_render_pass rp2 = rp1;
    rp2.cs = &rp2_cs;
    rp2.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    assert(a7xx_render_pass_begin(cb, &rp2, &enc) == M2A_OK && enc != NULL);
    assert(a7xx_render_pass_end(enc) == M2A_OK);
    assert(fst->ccu_mode == 1u);
    assert_a840_sysmem_ccu_stream(&rp2_cs);

    /* 3) GMEM -> 2D BLIT transition must also emit A840 CCU/VPC regs and zero A7xx raw offsets. */
    fst->ccu_mode = 2u;
    uint32_t blit_buf[1024];
    struct m2a_cs blit_cs;
    assert(m2a_cs_init_external(&blit_cs, blit_buf, 1024u) == M2A_OK);
    adreno_cs_bind_chip(&blit_cs, chip);
    struct m2a_blit_op bop = {0};
    bop.kind = A7XX_BLIT_CLEAR_COLOR;
    bop.dst_bo = rt_bo;
    bop.dst_format = M2A_FMT_BGRA8_UNORM;
    bop.dst_pitch = 256u * 4u;
    bop.width = 256u;
    bop.height = 256u;
    bop.chip = chip;
    bop.cs = &blit_cs;
    assert(a7xx_blit_emit_cs(&blit_cs, fst, &bop) == M2A_OK);
    assert(fst->ccu_mode == 1u);
    assert_a840_sysmem_ccu_stream(&blit_cs);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
    puts("PASS test_a840_gmem_to_sysmem_and_blit_ccu");
}

int main(void) {
    test_a840_texture_layout();
    test_a840_auto_binning();
    test_a840_ops_dispatch_and_init_hw();
    test_a840_gmem_18mib_honor_win();
    test_a840_fake_transport_submit_roundtrip();
    test_a840_gmem_to_sysmem_and_blit_ccu();
    printf("ALL Adreno 840 (SM8850 / A8xx) Tier 1 tests PASSED.\n");
    return 0;
}
