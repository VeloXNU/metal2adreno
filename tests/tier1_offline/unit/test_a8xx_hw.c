/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Tier 1 offline unit & simulator tests for Adreno 840 (SM8850 / A8xx) backend. */
#include "m2a/m2a.h"
#include "m2a/m2a_transport.h"
#include "hw/common/m2a_cs.h"
#include "hw/a8xx/a8xx_gmem.h"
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
    assert(cs_find_reg32(&cs, M2A_REG_A8XX_TPL1_PS_ROTATION_CNTL, &val) && val == 0x00000004u);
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
    assert(m2a_fake_a750_read_reg(fctx, M2A_REG_A8XX_TPL1_PS_ROTATION_CNTL) == 0x00000004u);

    m2a_cmdbuf_release(cb);
    m2a_arena_destroy(&arena);
    m2a_bo_release(cs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
    printf("PASS test_a840_fake_transport_submit_roundtrip (regfile verified)\n");
}

int main(void) {
    test_a840_ops_dispatch_and_init_hw();
    test_a840_gmem_18mib_honor_win();
    test_a840_fake_transport_submit_roundtrip();
    printf("ALL Adreno 840 (SM8850 / A8xx) Tier 1 tests PASSED.\n");
    return 0;
}
