/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 8 (A8xx / Adreno 840) m2a_hw_ops vtable. */
#include "hw/a8xx/a8xx_gmem.h"
#include "hw/adreno/adreno_pm4.h"

static const struct m2a_hw_ops g_a8xx_hw_ops = {
    .emit_init_hw     = a8xx_hw_emit_init_hw,
    .emit_render_pass = adreno_hw_emit_render_pass,
    .emit_compute     = adreno_hw_emit_compute,
    .emit_blit        = adreno_hw_emit_blit,
    .emit_flush       = adreno_hw_emit_flush,
};

const struct m2a_hw_ops *m2a_a8xx_hw_ops(void) {
    return &g_a8xx_hw_ops;
}
