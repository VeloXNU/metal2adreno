/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared Adreno Gen 7 / Gen 8 sysmem CCU partition & VPC/PC GMEM buffer setup. */
#include "hw/adreno/adreno_pm4.h"
#include "hw/a8xx/a8xx_regs.h"

void adreno_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    if (!cs) {
        return;
    }
    const struct adreno_gen_ops *gen = chip ? adreno_gen_ops_for_chip(chip) : adreno_cs_gen(cs);
    gen->emit_sysmem_ccu_cntl(cs, chip);
}

void a7xx_hw_emit_border_color_base(struct m2a_cs *cs, uint64_t border_color_iova) {
    if (!cs || !m2a_cs_reserve(cs, 6u)) {
        return;
    }
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_SP_TP_BORDER_COLOR_BASE_ADDR, border_color_iova);
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, border_color_iova);
}
