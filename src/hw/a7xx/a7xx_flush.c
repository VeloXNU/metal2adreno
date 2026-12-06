#include "hw/a7xx/a7xx_pm4.h"

#include <string.h>

void a7xx_hw_emit_flush(struct m2a_cs *cs, struct m2a_flush_state *st, uint32_t need_mask) {
    if (!cs) {
        return;
    }
    uint32_t mask = need_mask;
    if (st) {
        mask |= st->pending_flush_bits;
    }
    if (mask == M2A_FLUSH_NONE) {
        return;
    }

    if (mask & M2A_SYNC_THREADS) {
        a7xx_emit_thread_control_ex(cs, M2A_CP_SET_THREAD_BR, true, true);
    }

    /* Clean CCU before invalidating so dirty cachelines are written back to DRAM. */
    if (mask & (M2A_FLUSH_CCU_COLOR | M2A_INVAL_CCU_COLOR)) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_CLEAN_COLOR, 0u, 0u, 0u);
    }
    if (mask & (M2A_FLUSH_CCU_DEPTH | M2A_INVAL_CCU_DEPTH)) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_CLEAN_DEPTH, 0u, 0u, 0u);
    }
    if (mask & M2A_FLUSH_LRZ) {
        a7xx_emit_event_write7(cs, M2A_VGT_LRZ_FLUSH, 0u, 0u, 0u);
    }
    if (mask & M2A_FLUSH_BLIT_CACHE) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_RESOLVE_CLEAN, 0u, 0u, 0u);
    }
    if (mask & M2A_FLUSH_UCHE) {
        a7xx_emit_event_write7(cs, M2A_VGT_CACHE_FLUSH7, 0u, 0u, 0u);
    }

    if (mask & M2A_INVAL_CCU_COLOR) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
    }
    if (mask & M2A_INVAL_CCU_DEPTH) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
    }
    if (mask & M2A_INVAL_TPL1_DESC) {
        if (m2a_cs_reserve(cs, 2u)) {
            uint32_t inv_bindless = (0xffu << 9) | (0xffu << 17);
            m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, inv_bindless);
        }
    }
    if (mask & (M2A_INVAL_UCHE | M2A_INVAL_TPL1_DESC)) {
        a7xx_emit_event_write7(cs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
    } else if (mask & M2A_INVAL_CCHE) {
        a7xx_emit_cche_invalidate(cs);
    }

    if (mask & M2A_WAIT_MEM_WRITES) {
        a7xx_emit_wait_mem_writes(cs);
    }
    if (mask & M2A_WAIT_FOR_IDLE) {
        a7xx_emit_wait_for_idle(cs);
    } else if (mask & M2A_WAIT_FOR_ME) {
        a7xx_emit_wait_for_me(cs);
    }

    if (st) {
        st->pending_flush_bits &= ~mask;
        st->emitted_flush_count++;
    }
}

static m2a_status_t a7xx_cb_end_flush_hook(struct m2a_cmdbuf *cb, void *user_ctx) {
    (void)user_ctx;
    if (!cb) {
        return M2A_OK;
    }

    struct m2a_device *dev = m2a_cmdbuf_device(cb);
    struct m2a_flush_state *st = m2a_cmdbuf_flush_state(cb);
    if (!dev || !st) {
        return M2A_OK;
    }

    uint32_t end_mask = m2a_flush_collect_cb_end(st) |
                        M2A_FLUSH_CCU_COLOR |
                        M2A_FLUSH_CCU_DEPTH |
                        M2A_FLUSH_UCHE |
                        M2A_INVAL_CCU_COLOR |
                        M2A_INVAL_CCU_DEPTH |
                        M2A_INVAL_UCHE |
                        M2A_WAIT_MEM_WRITES |
                        M2A_WAIT_FOR_IDLE;

    uint32_t flush_dw[64];
    struct m2a_cs cs;
    m2a_status_t rc = m2a_cs_init_external(&cs, flush_dw, 64u);
    if (rc != M2A_OK) {
        return rc;
    }

    a7xx_emit_thread_control_ex(&cs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_hw_emit_flush(&cs, st, end_mask);
    uint32_t dw = m2a_cs_dwords(&cs);
    if (dw == 0u) {
        return M2A_OK;
    }
    if (m2a_cmdbuf_try_append_last_ib(cb, flush_dw, dw)) {
        return M2A_OK;
    }

    struct m2a_bo *cs_bo = NULL;
    rc = m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo);
    if (rc != M2A_OK) {
        return rc;
    }
    void *dst = m2a_bo_cpu_map(cs_bo);
    if (!dst) {
        m2a_bo_release(cs_bo);
        return M2A_ERR_IO;
    }
    uint64_t copy_bytes = (uint64_t)dw * 4ULL;
    memcpy(dst, flush_dw, (size_t)copy_bytes);
    m2a_bo_sync_cache(cs_bo, 0ULL, copy_bytes, M2A_CACHE_CLEAN);
    rc = m2a_cmdbuf_add_ib(cb, cs_bo, dw);
    m2a_bo_release(cs_bo);
    return rc;
}

void a7xx_cb_ensure_end_flush(struct m2a_cmdbuf *cb) {
    if (!cb) {
        return;
    }
    (void)m2a_cmdbuf_set_pre_commit(cb, a7xx_cb_end_flush_hook, NULL);
}
