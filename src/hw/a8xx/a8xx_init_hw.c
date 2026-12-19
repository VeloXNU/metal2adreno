/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 8 (A8xx / Adreno 840, SM8850 Kaanapali) HW init & CCU setup. */
#include "hw/a8xx/a8xx_gmem.h"
#include "hw/adreno/adreno_pm4.h"

void a8xx_hw_emit_init_hw(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    if (!cs || !chip) {
        return;
    }
    adreno_cs_bind_gen(cs, m2a_a8xx_gen_ops());
    if (!m2a_cs_reserve(cs, 220u)) {
        return;
    }

    /* Gen8 initial thread state: BR + CONCURRENT_BIN_DISABLE */
    a7xx_emit_thread_control_ex(cs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
    a7xx_emit_wait_for_idle(cs);

    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, 0x3fu);
    m2a_cs_write_reg32_raw(cs, 0xa9c0u, 1u); /* SP_CS_BINDLESS_INVALIDATE */
    m2a_cs_write_reg32_raw(cs, 0xab08u, 1u); /* SP_GFX_BINDLESS_INVALIDATE */
    a7xx_emit_wait_for_idle(cs);

    /* Core context static regs (Turnip tu6_init_static_regs<A8XX>) */
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_SP_GFX_USIZE, 0u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_SP_UNKNOWN_A9A8, 0u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_SP_MODE_CONTROL, 0x5u);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_TPL1_MODE_CNTL, 0x10a2u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_CONTROL_5_REG, 0xfcu);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_VFD_MODE_CNTL, 0x3u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_VFD_ADD_OFFSET, 0x1u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_RB_UNKNOWN_8811, 0x10u);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_GRAS_MODE_CNTL, 0x2u);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_REPLACE_MODE_CNTL, 0u);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_ROTATION_CNTL, 0u);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_SO_OVERRIDE, 0x1u);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_UNKNOWN_CNTL, 0u);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_GRAS_SC_SCREEN_SCISSOR_CNTL, 0u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_RB_ALPHA_CONTROL, 0u);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_SP_ALPHA_TEST_CNTL, 0u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_VFD_CONTROL_2, 0x0000fcfcu);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_VS_CNTL, ((8u >> 2) & 0xffu) | (1u << 8));

    /* Upstream Mesa freedreno_devices.py: a8xx_base_raw_magic_regs */
    for (uint32_t i = 0u; i < 6u; ++i) {
        m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_GRAS_BIN_FOVEAT_XY_FDM_BASE + i, 0x00000000u);
    }

    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_UNKNOWN_8818,   0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_UNKNOWN_8819,   0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_UNKNOWN_881A,   0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_UNKNOWN_881B,   0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_UNKNOWN_881C,   0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_UNKNOWN_881D,   0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_UNKNOWN_881E,   0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_LRZ_CNTL2,      0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_RB_RESOLVE_CNTL_5, 0x00000001u);

    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_SP_UNKNOWN_AB01,   0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_SP_HLSQ_MODE_CNTL, 0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_SP_UNKNOWN_AB23,   0x00000000u);

    /* Turnip tu6_init_static_regs overwrites magic_raw's 0x4 with 0. */
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_TPL1_PS_ROTATION_CNTL, 0x00000000u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_TPL1_PS_SWIZZLE_CNTL,  0x00000000u);

    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_PC_UNKNOWN_980B, 0x00800280u);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A8XX_PC_MODE_CNTL,    0x00003f00u);

    /* Configure Sysmem CCU cache partition & VPC/PC GMEM buffers for Adreno 840 */
    adreno_emit_sysmem_ccu_cntl(cs, chip);
}
