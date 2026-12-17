/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 8 (A8xx / Adreno 840, SM8850 Kaanapali) register offsets & specs.
 * Derived from upstream Mesa Freedreno (a6xx.xml / a8xx_descriptors.xml / freedreno_devices.py). */
#ifndef M2A_HW_A8XX_REGS_H
#define M2A_HW_A8XX_REGS_H

#include "hw/a7xx/a7xx_regs.gen.h"
#include "hw/a8xx/a8xx_regs.gen.h"
#include <stdint.h>

/* Adreno 840 (SM8850 / Kaanapali) chip constants (Mesa freedreno_devices.py) */
#define M2A_A840_CHIP_ID                 0x44050A31u
#define M2A_A840_GPU_ID                  840u
#define M2A_A840_GMEM_BYTES              (18u * 1024u * 1024u)
#define M2A_A840_NUM_CCU                 6u
#define M2A_A840_SYSMEM_CCU_COLOR_PER    (128u * 1024u)
#define M2A_A840_SYSMEM_CCU_DEPTH_PER    (256u * 1024u)
#define M2A_A840_GMEM_CCU_COLOR_PER      (16u * 1024u)
#define M2A_A840_GMEM_CCU_DEPTH_PER      (256u * 1024u)
#define M2A_A840_MAX_WAVES               32u
#define M2A_A840_MAX_WG_WAVES            16u
#define M2A_A840_UBWC_VERSION            5u

/* A8xx-specific register offsets (Mesa a6xx.xml variants="A8XX-") */
#define M2A_REG_A8XX_GRAS_BIN_FOVEAT             0x8206u
#define M2A_REG_A8XX_GRAS_BIN_FOVEAT_XY_BASE     0x8220u /* 6 regs: 0x8220..0x8225 */
#define M2A_REG_A8XX_GRAS_BIN_FOVEAT_XY_FDM_BASE 0x8228u /* 6 regs: 0x8228..0x822d */

#define M2A_REG_A8XX_RB_UNKNOWN_8818             0x8818u
#define M2A_REG_A8XX_RB_UNKNOWN_8819             0x8819u
#define M2A_REG_A8XX_RB_UNKNOWN_881A             0x881au
#define M2A_REG_A8XX_RB_UNKNOWN_881B             0x881bu
#define M2A_REG_A8XX_RB_UNKNOWN_881C             0x881cu
#define M2A_REG_A8XX_RB_UNKNOWN_881D             0x881du
#define M2A_REG_A8XX_RB_UNKNOWN_881E             0x881eu
#define M2A_REG_A8XX_RB_LRZ_CNTL2                0x8899u
#define M2A_REG_A8XX_RB_RESOLVE_CNTL_5           0x88f1u
#define M2A_REG_A8XX_RB_BIN_FOVEAT_XY_BASE       0x8950u /* 6 regs: 0x8950..0x8955 */

#define M2A_REG_A8XX_PC_UNKNOWN_980B             0x980bu
#define M2A_REG_A8XX_PC_MODE_CNTL                0x9b00u /* Relocated from A7xx 0x9804 */

#define M2A_REG_A8XX_SP_UNKNOWN_AB01             0xab01u
#define M2A_REG_A8XX_SP_HLSQ_MODE_CNTL           0xab02u
#define M2A_REG_A8XX_SP_UNKNOWN_AB23             0xab23u

#define M2A_REG_A8XX_TPL1_PS_ROTATION_CNTL       0xb182u
#define M2A_REG_A8XX_TPL1_PS_SWIZZLE_CNTL        0xb183u

#endif /* M2A_HW_A8XX_REGS_H */
