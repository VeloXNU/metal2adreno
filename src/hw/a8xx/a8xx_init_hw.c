/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 8 (A8xx / Adreno 840, SM8850 Kaanapali) HW init & CCU setup. */
#include "hw/a8xx/a8xx_gmem.h"
#include "hw/a7xx/a7xx_pm4.h"

void a8xx_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    if (!cs || !m2a_cs_reserve(cs, 16u)) {
        return;
    }
    /* A840 (6 CCUs, 18 MiB GMEM): sysmem per-CCU depth = 256 KiB (total 1.5 MiB),
     * per-CCU color = 128 KiB (total 768 KiB). Place color cache cleanly above depth. */
    uint32_t gmem_sz = (chip && chip->gmem_bytes) ? chip->gmem_bytes : M2A_A840_GMEM_BYTES;
    uint32_t depth_total = M2A_A840_NUM_CCU * M2A_A840_SYSMEM_CCU_DEPTH_PER; /* 0x180000 */
    uint32_t color_off = (gmem_sz > depth_total) ? depth_total : (gmem_sz / 2u);
    uint32_t color_off_12 = (color_off >> 12) & 0x1ffu;
    uint32_t color_off_hi = (color_off >> 21) & 0x1u;
    uint32_t ccu_cntl2 = (color_off_hi << 2) | (color_off_12 << 23);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_CCU_CNTL2, ccu_cntl2);
}

void a8xx_hw_emit_init_hw(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    if (!cs || !chip) {
        return;
    }
    if (!m2a_cs_reserve(cs, 160u)) {
        return;
    }

    /* Gen8 initial thread state: BR + CONCURRENT_BIN_DISABLE */
    a7xx_emit_thread_control_ex(cs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
    a7xx_emit_wait_for_idle(cs);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD,
                       0x3fu | (1u << 6) | (1u << 7) | (0xffu << 9) | (0xffu << 17));
    a7xx_emit_wait_for_idle(cs);

    /* Upstream Mesa freedreno_devices.py: a8xx_base_raw_magic_regs */
    for (uint32_t i = 0u; i < 6u; ++i) {
        m2a_cs_write_reg32(cs, M2A_REG_A8XX_GRAS_BIN_FOVEAT_XY_FDM_BASE + i, 0x00000000u);
    }

    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_UNKNOWN_8818,   0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_UNKNOWN_8819,   0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_UNKNOWN_881A,   0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_UNKNOWN_881B,   0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_UNKNOWN_881C,   0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_UNKNOWN_881D,   0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_UNKNOWN_881E,   0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_LRZ_CNTL2,      0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_RB_RESOLVE_CNTL_5, 0x00000001u);

    m2a_cs_write_reg32(cs, M2A_REG_A8XX_SP_UNKNOWN_AB01,   0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_SP_HLSQ_MODE_CNTL, 0x00000000u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_SP_UNKNOWN_AB23,   0x00000000u);

    m2a_cs_write_reg32(cs, M2A_REG_A8XX_TPL1_PS_ROTATION_CNTL, 0x00000004u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_TPL1_PS_SWIZZLE_CNTL,  0x00000000u);

    m2a_cs_write_reg32(cs, M2A_REG_A8XX_PC_UNKNOWN_980B, 0x00800280u);
    m2a_cs_write_reg32(cs, M2A_REG_A8XX_PC_MODE_CNTL,    0x00003f00u);

    /* Configure Sysmem CCU cache partition for Adreno 840 */
    a8xx_emit_sysmem_ccu_cntl(cs, chip);
}
