#ifndef M2A_SCENARIO_RUNNER_H
#define M2A_SCENARIO_RUNNER_H

#include "m2a/m2a.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct m2a_scenario_result {
    const char  *name;
    bool         passed;
    bool         is_render;
    m2a_status_t status;
    uint32_t     elements;
    uint64_t     int_max_abs_diff;
    uint32_t     float_max_ulp;
    uint32_t     poison_remaining;
    double       psnr_db;
    double       ssim;
    uint64_t     gpu_ticks;
    double       gpu_time_us;
};

/* Exposes the A750-compiled C01 reference compute shader words (64 dwords / 256 bytes). */
void m2a_c01_reference_shader(const uint32_t **out_words, uint32_t *out_word_count);

/*
 * Executes Tier 2 Scenario C01 (Compute Shader SSBO + Consts + Bindless Set 0)
 * on the given m2a_device, poisoning destination memory with 0xDEADBEEF beforehand,
 * asserting int max_abs_diff == 0 and float <= 1 ULP, and capturing ALWAYSON ticks.
 */
m2a_status_t m2a_run_c01_compute(struct m2a_device *dev, uint32_t num_elements,
                                 struct m2a_scenario_result *out);

/* Executes Direct Sysmem Render scenarios C02..C08 and C10. */
m2a_status_t m2a_run_render_scenario(struct m2a_device *dev, const char *scenario_id,
                                     struct m2a_scenario_result *out);

#ifdef __cplusplus
}
#endif

#endif /* M2A_SCENARIO_RUNNER_H */
