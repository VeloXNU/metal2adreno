#include "hw/common/m2a_cs.h"

m2a_status_t m2a_cs_init(struct m2a_cs *cs, struct m2a_bo *bo) {
    if (!cs || !bo || bo->logical_size < 4u) {
        return M2A_ERR_INVALID_ARG;
    }
    void *ptr = m2a_bo_cpu_map(bo);
    if (!ptr) {
        return M2A_ERR_IO;
    }
    uint64_t dwords = bo->logical_size / 4u;
    cs->bo = bo;
    cs->start = (uint32_t *)ptr;
    cs->cur = cs->start;
    cs->end = cs->start + dwords;
    return M2A_OK;
}

m2a_status_t m2a_cs_init_external(struct m2a_cs *cs, uint32_t *buf, uint32_t cap_dwords) {
    if (!cs || !buf || cap_dwords == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    cs->bo = NULL;
    cs->start = buf;
    cs->cur = buf;
    cs->end = buf + cap_dwords;
    return M2A_OK;
}

void m2a_cs_reset(struct m2a_cs *cs) {
    if (!cs) {
        return;
    }
    cs->cur = cs->start;
}
