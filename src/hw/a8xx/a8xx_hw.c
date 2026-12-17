/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 8 (A8xx / Adreno 840) m2a_hw_ops vtable and chip dispatch. */
#include "hw/a8xx/a8xx_gmem.h"
#include "hw/a7xx/a7xx_pm4.h"

static const struct m2a_hw_ops g_a8xx_hw_ops = {
    .emit_init_hw     = a8xx_hw_emit_init_hw,
    .emit_render_pass = a7xx_hw_emit_render_pass,
    .emit_compute     = a7xx_hw_emit_compute,
    .emit_blit        = a7xx_hw_emit_blit,
    .emit_flush       = a7xx_hw_emit_flush,
};

const struct m2a_hw_ops *m2a_a8xx_hw_ops(void) {
    return &g_a8xx_hw_ops;
}

const struct m2a_hw_ops *m2a_hw_ops_for_chip(const struct m2a_chip_info *chip) {
    if (chip && chip->gen == M2A_GEN_8XX) {
        return m2a_a8xx_hw_ops();
    }
    return m2a_a7xx_hw_ops();
}
