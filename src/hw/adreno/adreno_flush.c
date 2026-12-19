#include "hw/adreno/adreno_pm4.h"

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

    const uint32_t clean_bits = mask & (M2A_FLUSH_CCU_COLOR | M2A_INVAL_CCU_COLOR |
                                        M2A_FLUSH_CCU_DEPTH | M2A_INVAL_CCU_DEPTH |
                                        M2A_FLUSH_LRZ | M2A_FLUSH_BLIT_CACHE | M2A_FLUSH_UCHE);
    const uint32_t top_inval_bits = mask & (M2A_INVAL_TPL1_DESC | M2A_INVAL_UCHE | M2A_INVAL_CCHE);
    const bool gen_needs_clean_wfi = adreno_cs_gen(cs)->caps.need_wfi_after_gmem_ccu_clean;
    const bool ccu_inval_bits = (mask & (M2A_INVAL_CCU_COLOR | M2A_INVAL_CCU_DEPTH)) != 0u;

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

    /* A840 CCU clean and invalidate must be serialized so CCU lines write back before discard. */
    const bool did_pre_ccu_inval_wait = (gen_needs_clean_wfi && clean_bits != 0u && ccu_inval_bits);
    if (did_pre_ccu_inval_wait) {
        a7xx_emit_wait_for_idle(cs);
        a7xx_emit_wait_mem_writes(cs);
    }

    if (mask & M2A_INVAL_CCU_COLOR) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
    }
    if (mask & M2A_INVAL_CCU_DEPTH) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
    }

    /* Mesa 25.0.7 Turnip parity (tu6_emit_flushes): CP_EVENT_WRITE7 cleans and CACHE_INVALIDATE7
     * are ordered in the VGT/RB event pipeline and drained by a single trailing CP_WAIT_FOR_IDLE.
     * Only insert a pre-inval WFI + WAIT_MEM_WRITES when M2A_WAIT_MEM_WRITES was explicitly
     * requested (e.g. async SYSMEM->GMEM clean, blit/2D->3D, VB/compute, CB-end) or when
     * invalidating bindless descriptors via Type4 HLSQ_INVALIDATE_CMD. */
    const bool did_pre_inval_mem_wait =
        !did_pre_ccu_inval_wait &&
        (((mask & M2A_WAIT_MEM_WRITES) != 0u && top_inval_bits != 0u) ||
         (clean_bits != 0u && (mask & M2A_INVAL_TPL1_DESC) != 0u));
    if (did_pre_inval_mem_wait) {
        a7xx_emit_wait_for_idle(cs);
        a7xx_emit_wait_mem_writes(cs);
    }
    const bool did_any_mem_wait = did_pre_ccu_inval_wait || did_pre_inval_mem_wait;

    if (mask & M2A_INVAL_TPL1_DESC) {
        adreno_cs_gen(cs)->emit_inval_tpl1_bindless(cs);
    }
    if (mask & (M2A_INVAL_UCHE | M2A_INVAL_TPL1_DESC)) {
        a7xx_emit_event_write7(cs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
    } else if (mask & M2A_INVAL_CCHE) {
        a7xx_emit_cche_invalidate(cs);
    }

    if ((mask & M2A_WAIT_MEM_WRITES) && !did_any_mem_wait) {
        a7xx_emit_wait_mem_writes(cs);
    }
    const bool did_post_wfi = ((mask & M2A_WAIT_FOR_IDLE) != 0u || top_inval_bits != 0u);
    if (did_post_wfi) {
        a7xx_emit_wait_for_idle(cs);
    } else if (mask & M2A_WAIT_FOR_ME) {
        a7xx_emit_wait_for_me(cs);
    }

    if (st) {
        const uint32_t async_mem_clean_bits =
            clean_bits & (M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE);
        const bool async_clean =
            (async_mem_clean_bits != 0u && !did_any_mem_wait && !did_post_wfi &&
             (mask & M2A_WAIT_MEM_WRITES) == 0u);
        if (async_clean && st->hazard_write_union != 0u) {
            for (struct m2a_hazard_entry *e = st->hazards; e; e = e->next) {
                if ((e->pending_write_bits & async_mem_clean_bits) != 0u) {
                    e->pending_write_bits |= M2A_WAIT_MEM_WRITES;
                }
            }
            st->hazard_write_union |= M2A_WAIT_MEM_WRITES;
        }
        if (did_any_mem_wait || did_post_wfi) {
            st->gpu_busy_no_wfi = false;
        }
        uint32_t cleared_mask = mask;
        if (mask & M2A_INVAL_CCU_COLOR) {
            cleared_mask |= M2A_FLUSH_CCU_COLOR;
        }
        if (mask & M2A_INVAL_CCU_DEPTH) {
            cleared_mask |= M2A_FLUSH_CCU_DEPTH;
        }
        if (mask & M2A_INVAL_TPL1_DESC) {
            cleared_mask |= M2A_INVAL_UCHE;
        }
        if (mask & M2A_INVAL_UCHE) {
            cleared_mask |= M2A_INVAL_CCHE;
        }
        if (did_any_mem_wait || did_post_wfi) {
            cleared_mask |= M2A_WAIT_FOR_IDLE;
        }
        if (did_any_mem_wait) {
            cleared_mask |= M2A_WAIT_MEM_WRITES;
        }
        m2a_flush_mark_emitted(st, cleared_mask);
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
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    adreno_cs_bind_chip(&cs, chip);

    if (!st->rp_static_emitted) {
        a7xx_emit_thread_control_ex(&cs, M2A_CP_SET_THREAD_BR, false, true);
    }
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
