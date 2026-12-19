/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 8 (A8xx / Adreno 840) GMEM partitioner (18 MiB GMEM, 6 CCU). */
#include "hw/a8xx/a8xx_gmem.h"

m2a_status_t a8xx_gmem_partition(const struct m2a_chip_info *chip,
                                 uint32_t fb_width,
                                 uint32_t fb_height,
                                 uint32_t layers,
                                 uint32_t attach_count,
                                 const struct a7xx_gmem_attach_req *reqs,
                                 bool force_multi_bin,
                                 struct a7xx_gmem_config *out_cfg) {
    struct m2a_chip_info eff = {0};
    if (chip) {
        eff = *chip;
    }
    if (eff.gen != M2A_GEN_8XX) {
        eff.gen = M2A_GEN_8XX;
    }
    if (eff.gmem_bytes == 0u) {
        eff.gmem_bytes = M2A_A840_GMEM_BYTES;
    }
    if (eff.gpu_id == 0u) {
        eff.gpu_id = M2A_A840_GPU_ID;
    }
    return adreno_gmem_partition(&eff, fb_width, fb_height, layers,
                                 attach_count, reqs, force_multi_bin, out_cfg);
}
