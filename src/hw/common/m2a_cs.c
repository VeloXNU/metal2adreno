#include "hw/common/m2a_cs.h"

m2a_status_t m2a_cs_init(struct m2a_cs *cs, struct m2a_bo *bo) {
    if (!bo) {
        return M2A_ERR_INVALID_ARG;
    }
    return m2a_cs_init_slice(cs, bo, 0ULL, bo->logical_size);
}

m2a_status_t m2a_cs_init_slice(struct m2a_cs *cs, struct m2a_bo *bo,
                               uint64_t byte_offset, uint64_t cap_bytes) {
    if (!cs || !bo || cap_bytes < 4u || (byte_offset & 3ULL) != 0ULL ||
        byte_offset > bo->logical_size || cap_bytes > (bo->logical_size - byte_offset)) {
        return M2A_ERR_INVALID_ARG;
    }
    void *ptr = m2a_bo_cpu_map(bo);
    if (!ptr) {
        return M2A_ERR_IO;
    }
    uint64_t dwords = cap_bytes / 4u;
    cs->bo = bo;
    cs->start = (uint32_t *)((uint8_t *)ptr + byte_offset);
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
