#ifndef M2A_A7XX_BINDLESS_H
#define M2A_A7XX_BINDLESS_H

#include "hw/adreno/adreno_pm4.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M2A_A7XX_MAX_BINDLESS_SETS 7u

enum m2a_a7xx_bindless_desc_size a7xx_bindless_set_desc_size(uint32_t set_idx);
uint32_t a7xx_bindless_set_stride_bytes(uint32_t set_idx);

/* Packs a 64-byte UBO descriptor slot into 16 dwords. */
void a7xx_pack_ubo_desc64(uint32_t out_dwords[16], uint64_t iova, uint64_t size_bytes);

/* Packs a 64-byte linear buffer IBO descriptor into 16 dwords. */
void a7xx_pack_ibo_buf_desc64(uint32_t out_dwords[16], uint64_t iova,
                              uint64_t size_bytes, uint32_t elem_bytes);
void a8xx_pack_ibo_buf_desc64(uint32_t out_dwords[16], uint64_t iova,
                              uint64_t size_bytes, uint32_t elem_bytes);

/* Allocates and populates per-set descriptor tables for compute bindings, attaching BOs to cb. */
m2a_status_t a7xx_bindless_prepare_compute(struct m2a_cmdbuf *cb,
                                           struct m2a_device *dev,
                                           const struct m2a_compute_dispatch *disp,
                                           uint64_t out_set_iova[M2A_A7XX_MAX_BINDLESS_SETS],
                                           uint32_t *out_active_mask);

/* Emits SP_CS_BINDLESS_BASE[0..5] for all non-zero set IOVAs. */
void a7xx_emit_cs_bindless_bases(struct m2a_cs *cs,
                                  const uint64_t set_iova[M2A_A7XX_MAX_BINDLESS_SETS],
                                  uint32_t active_mask);

#ifdef __cplusplus
}
#endif

#endif /* M2A_A7XX_BINDLESS_H */
