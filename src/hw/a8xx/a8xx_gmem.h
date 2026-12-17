/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 8 (A8xx / Adreno 840) GMEM partitioner (18 MiB GMEM, 6 CCU). */
#ifndef M2A_HW_A8XX_GMEM_H
#define M2A_HW_A8XX_GMEM_H

#include "hw/a7xx/a7xx_gmem.h"
#include "hw/a8xx/a8xx_regs.h"

m2a_status_t a8xx_gmem_partition(const struct m2a_chip_info *chip,
                                 uint32_t fb_width,
                                 uint32_t fb_height,
                                 uint32_t layers,
                                 uint32_t attach_count,
                                 const struct a7xx_gmem_attach_req *reqs,
                                 bool force_multi_bin,
                                 struct a7xx_gmem_config *out_cfg);

void a8xx_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip);
void a8xx_hw_emit_init_hw(struct m2a_cs *cs, const struct m2a_chip_info *chip);

#endif /* M2A_HW_A8XX_GMEM_H */
