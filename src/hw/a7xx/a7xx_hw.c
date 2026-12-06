#include "hw/a7xx/a7xx_pm4.h"

static const struct m2a_hw_ops g_a7xx_hw_ops = {
    .emit_init_hw     = a7xx_hw_emit_init_hw,
    .emit_render_pass = a7xx_hw_emit_render_pass,
    .emit_compute     = a7xx_hw_emit_compute,
    .emit_blit        = a7xx_hw_emit_blit,
    .emit_flush       = a7xx_hw_emit_flush,
};

const struct m2a_hw_ops *m2a_a7xx_hw_ops(void) {
    return &g_a7xx_hw_ops;
}
