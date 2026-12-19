#ifndef M2A_A7XX_PM4_H
#define M2A_A7XX_PM4_H

#include "hw/common/m2a_cs.h"
#include "hw/adreno/adreno_gen.h"
#include "hw/a7xx/a7xx_regs.gen.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline void adreno_cs_bind_gen(struct m2a_cs *cs, const struct adreno_gen_ops *gen) {
    if (cs) {
        m2a_cs_bind_gen(cs, gen, gen ? gen->remap_reg : NULL);
    }
}

static inline void adreno_cs_bind_chip(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    adreno_cs_bind_gen(cs, adreno_gen_ops_for_chip(chip));
}

static inline const struct adreno_gen_ops *adreno_cs_gen(const struct m2a_cs *cs) {
    if (cs && cs->gen) {
        return cs->gen;
    }
    return m2a_a7xx_gen_ops();
}

static inline void a7xx_emit_nop(struct m2a_cs *cs, uint32_t payload_dwords) {
    if (!m2a_cs_reserve(cs, 1u + payload_dwords)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_NOP, payload_dwords);
    for (uint32_t i = 0u; i < payload_dwords; i++) {
        m2a_cs_emit(cs, 0u);
    }
}

static inline void a7xx_emit_wait_for_idle(struct m2a_cs *cs) {
    if (!m2a_cs_reserve(cs, 1u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_WAIT_FOR_IDLE, 0u);
}

static inline void a7xx_emit_wait_mem_writes(struct m2a_cs *cs) {
    if (!m2a_cs_reserve(cs, 1u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_WAIT_MEM_WRITES, 0u);
}

static inline void a7xx_emit_wait_for_me(struct m2a_cs *cs) {
    if (!m2a_cs_reserve(cs, 1u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_WAIT_FOR_ME, 0u);
}

static inline void a7xx_emit_thread_control_ex(struct m2a_cs *cs,
                                               enum m2a_a7xx_cp_thread thread,
                                               bool sync_threads,
                                               bool concurrent_bin_disable) {
    if (!m2a_cs_reserve(cs, 2u)) {
        return;
    }
    uint32_t word0 = M2A_CP_THREAD_CONTROL_0_THREAD((uint32_t)thread);
    if (concurrent_bin_disable) {
        word0 |= M2A_CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE;
    }
    if (sync_threads) {
        word0 |= M2A_CP_THREAD_CONTROL_0_SYNC_THREADS;
    }
    m2a_cs_pkt7(cs, M2A_CP_THREAD_CONTROL, 1u);
    m2a_cs_emit(cs, word0);
}

static inline void a7xx_emit_thread_control(struct m2a_cs *cs,
                                            enum m2a_a7xx_cp_thread thread,
                                            bool sync_threads) {
    a7xx_emit_thread_control_ex(cs, thread, sync_threads, false);
}

#define M2A_A7XX_DS_BINNING (1u << 0)
#define M2A_A7XX_DS_GMEM    (1u << 1)
#define M2A_A7XX_DS_SYSMEM  (1u << 2)
#define M2A_A7XX_DS_ALL     (M2A_A7XX_DS_BINNING | M2A_A7XX_DS_GMEM | M2A_A7XX_DS_SYSMEM)

static inline void a7xx_emit_disable_draw_states(struct m2a_cs *cs) {
    if (!m2a_cs_reserve(cs, 4u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_SET_DRAW_STATE, 3u);
    m2a_cs_emit(cs, (1u << 18)); /* DISABLE_ALL_GROUPS */
    m2a_cs_emit64(cs, 0ULL);
}

static inline void a7xx_emit_set_draw_state_entry(struct m2a_cs *cs,
                                                  uint32_t group_id,
                                                  uint32_t dwords,
                                                  uint64_t iova,
                                                  uint32_t enable_mask,
                                                  bool dirty) {
    uint32_t hdr = (dwords & 0xffffu) |
                   ((enable_mask & 0x7u) << 20) |
                   ((group_id & 0x1fu) << 24);
    if (dirty) {
        hdr |= (1u << 16);
    }
    if (dwords == 0u || iova == 0ULL) {
        hdr = (1u << 17) | ((group_id & 0x1fu) << 24);
        iova = 0ULL;
    }
    m2a_cs_emit(cs, hdr);
    m2a_cs_emit64(cs, iova);
}

static inline void a7xx_emit_event_write7(struct m2a_cs *cs,
                                          enum m2a_a7xx_vgt_event_type event,
                                          uint32_t extra_flags,
                                          uint64_t addr,
                                          uint64_t payload) {
    uint32_t word0 = M2A_CP_EVENT_WRITE7_0_EVENT((uint32_t)event) | extra_flags;
    bool write_en = (word0 & M2A_CP_EVENT_WRITE7_0_WRITE_ENABLED) != 0u;
    uint32_t count = write_en ? 5u : 1u;
    if (!m2a_cs_reserve(cs, 1u + count)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_EVENT_WRITE7, count);
    m2a_cs_emit(cs, word0);
    if (write_en) {
        m2a_cs_emit64(cs, addr);
        m2a_cs_emit(cs, (uint32_t)(payload & 0xffffffffu));
        m2a_cs_emit(cs, (uint32_t)(payload >> 32));
    }
}

static inline void a7xx_emit_mem_write(struct m2a_cs *cs, uint64_t dst_iova,
                                       const uint32_t *words, uint32_t count) {
    if (!words || count == 0u || !m2a_cs_reserve(cs, 3u + count)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_MEM_WRITE, 2u + count);
    m2a_cs_emit64(cs, dst_iova);
    for (uint32_t i = 0u; i < count; i++) {
        m2a_cs_emit(cs, words[i]);
    }
}

static inline void a7xx_emit_indirect_buffer(struct m2a_cs *cs, uint64_t ib_iova,
                                             uint32_t dwords) {
    if (dwords == 0u || !m2a_cs_reserve(cs, 4u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_INDIRECT_BUFFER, 3u);
    m2a_cs_emit64(cs, ib_iova);
    m2a_cs_emit(cs, dwords);
}

static inline void a7xx_emit_bindless_base(struct m2a_cs *cs, bool is_compute,
                                           uint32_t set_idx, uint64_t base_iova,
                                           enum m2a_a7xx_bindless_desc_size desc_sz) {
    if (set_idx >= M2A_A7XX_BINDLESS_BASE_COUNT || !m2a_cs_reserve(cs, 3u)) {
        return;
    }
    uint32_t reg = is_compute
                       ? M2A_REG_A7XX_SP_CS_BINDLESS_BASE(set_idx)
                       : M2A_REG_A7XX_SP_BINDLESS_BASE(set_idx);
    uint64_t encoded = (base_iova & ~3ULL) | ((uint64_t)desc_sz & 3ULL);
    m2a_cs_write_reg64(cs, reg, encoded);
}

enum m2a_a7xx_state_type {
    M2A_A7XX_ST_SHADER    = 0u,
    M2A_A7XX_ST_CONSTANTS = 1u,
    M2A_A7XX_ST_UBO       = 2u,
    M2A_A7XX_ST_IBO       = 3u,
};

enum m2a_a7xx_state_src {
    M2A_A7XX_SS_DIRECT   = 0u,
    M2A_A7XX_SS_BINDLESS = 1u,
    M2A_A7XX_SS_INDIRECT = 2u,
    M2A_A7XX_SS_UBO      = 3u,
};

enum m2a_a7xx_state_block {
    M2A_A7XX_SB_VS_TEX    = 0x0u,
    M2A_A7XX_SB_FS_TEX    = 0x4u,
    M2A_A7XX_SB_CS_TEX    = 0x5u,
    M2A_A7XX_SB_VS_SHADER = 0x8u,
    M2A_A7XX_SB_HS_SHADER = 0x9u,
    M2A_A7XX_SB_DS_SHADER = 0xau,
    M2A_A7XX_SB_GS_SHADER = 0xbu,
    M2A_A7XX_SB_FS_SHADER = 0xcu,
    M2A_A7XX_SB_CS_SHADER = 0xdu,
    M2A_A7XX_SB_IBO       = 0xeu,
    M2A_A7XX_SB_CS_IBO    = 0xfu,
};

enum m2a_a7xx_marker {
    M2A_A7XX_RM_DIRECT_RENDER    = 1u,
    M2A_A7XX_RM_BIN_VISIBILITY   = 2u,
    M2A_A7XX_RM_BIN_DIRECT       = 3u,
    M2A_A7XX_RM_BIN_RENDER_START = 4u,
    M2A_A7XX_RM_BIN_END_OF_DRAWS = 5u,
    M2A_A7XX_RM_BIN_RESOLVE      = 6u,
    M2A_A7XX_RM_BIN_RENDER_END   = 7u,
    M2A_A7XX_RM_COMPUTE          = 8u,
    M2A_A7XX_RM_USES_GMEM        = 1u << 4,
};

static inline void a7xx_emit_set_marker(struct m2a_cs *cs, uint32_t mode_flags) {
    if (!m2a_cs_reserve(cs, 2u)) {
        return;
    }
    const struct adreno_gen_ops *gen = adreno_cs_gen(cs);
    uint32_t word0 = gen->encode_set_marker ? gen->encode_set_marker(mode_flags)
                                            : (mode_flags & 0x1fu);
    m2a_cs_pkt7(cs, M2A_CP_SET_MARKER, 1u);
    m2a_cs_emit(cs, word0);
}

static inline void a7xx_emit_reg_to_mem(struct m2a_cs *cs, uint32_t reg_offset,
                                        uint32_t reg_count, bool is_64b, uint64_t dst_iova) {
    if (!m2a_cs_reserve(cs, 4u)) {
        return;
    }
    reg_offset = m2a_cs_remap_reg(cs, reg_offset);
    uint32_t word0 = (reg_offset & 0x3ffffu) | ((reg_count & 0xfffu) << 18);
    if (is_64b) {
        word0 |= (1u << 30);
    }
    m2a_cs_pkt7(cs, M2A_CP_REG_TO_MEM, 3u);
    m2a_cs_emit(cs, word0);
    m2a_cs_emit64(cs, dst_iova);
}

static inline void a7xx_emit_load_state6_direct(struct m2a_cs *cs, uint32_t opcode,
                                                uint32_t dst_off,
                                                enum m2a_a7xx_state_type st,
                                                enum m2a_a7xx_state_block sb,
                                                uint32_t num_unit,
                                                const uint32_t *dwords,
                                                uint32_t dword_count) {
    if (!dwords || dword_count == 0u || !m2a_cs_reserve(cs, 4u + dword_count)) {
        return;
    }
    uint32_t word0 = (dst_off & 0x3fffu) |
                     (((uint32_t)st & 0x3u) << 14) |
                     (((uint32_t)M2A_A7XX_SS_DIRECT & 0x3u) << 16) |
                     (((uint32_t)sb & 0xfu) << 18) |
                     ((num_unit & 0x3ffu) << 22);
    m2a_cs_pkt7(cs, opcode, 3u + dword_count);
    m2a_cs_emit(cs, word0);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, 0u);
    for (uint32_t i = 0u; i < dword_count; i++) {
        m2a_cs_emit(cs, dwords[i]);
    }
}

static inline void a7xx_emit_exec_cs(struct m2a_cs *cs, uint32_t ngroups_x,
                                     uint32_t ngroups_y, uint32_t ngroups_z) {
    if (!m2a_cs_reserve(cs, 5u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_EXEC_CS, 4u);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, ngroups_x);
    m2a_cs_emit(cs, ngroups_y);
    m2a_cs_emit(cs, ngroups_z);
}

static inline void a7xx_emit_cche_invalidate(struct m2a_cs *cs) {
    if (!m2a_cs_reserve(cs, 1u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_CCHE_INVALIDATE, 0u);
}

static inline void a7xx_emit_set_mode(struct m2a_cs *cs, uint32_t mode) {
    if (!m2a_cs_reserve(cs, 2u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_SET_MODE, 1u);
    m2a_cs_emit(cs, mode);
}

static inline void a7xx_emit_set_visibility_override(struct m2a_cs *cs, uint32_t val) {
    if (!m2a_cs_reserve(cs, 2u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_SET_VISIBILITY_OVERRIDE, 1u);
    m2a_cs_emit(cs, val);
}

static inline void a7xx_emit_skip_ib2_enable_global(struct m2a_cs *cs, uint32_t val) {
    if (!m2a_cs_reserve(cs, 2u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_SKIP_IB2_ENABLE_GLOBAL, 1u);
    m2a_cs_emit(cs, val);
}

static inline void a7xx_emit_skip_ib2_enable_local(struct m2a_cs *cs, uint32_t val) {
    if (!m2a_cs_reserve(cs, 2u)) {
        return;
    }
    m2a_cs_pkt7(cs, M2A_CP_SKIP_IB2_ENABLE_LOCAL, 1u);
    m2a_cs_emit(cs, val);
}

static inline void a7xx_emit_reg_test(struct m2a_cs *cs,
                                      uint32_t reg_offset,
                                      uint32_t bit,
                                      bool skip_wfm) {
    if (!m2a_cs_reserve(cs, 2u)) {
        return;
    }
    uint32_t word0 = (reg_offset & 0x3ffffu) |
                     ((bit & 0x1fu) << 20) |
                     (skip_wfm ? (1u << 25) : 0u);
    m2a_cs_pkt7(cs, M2A_CP_REG_TEST, 1u);
    m2a_cs_emit(cs, word0);
}

static inline uint32_t *a7xx_emit_cond_reg_exec_pred_begin(struct m2a_cs *cs) {
    if (!m2a_cs_reserve(cs, 3u)) {
        return NULL;
    }
    m2a_cs_pkt7(cs, M2A_CP_COND_REG_EXEC, 2u);
    m2a_cs_emit(cs, (1u << 28)); /* MODE = PRED_TEST (1), PRED_BIT = 0 */
    uint32_t *dw_patch = cs->cur;
    m2a_cs_emit(cs, 0u);
    return dw_patch;
}

static inline void a7xx_emit_cond_reg_exec_end(struct m2a_cs *cs, uint32_t *dw_patch) {
    if (!dw_patch || !cs || !cs->cur || cs->cur <= dw_patch) {
        return;
    }
    uint32_t skipped = (uint32_t)(cs->cur - dw_patch - 1);
    if (skipped > 0u) {
        *dw_patch = (skipped & 0xffffffu);
    } else {
        cs->cur -= 3;
    }
}

void adreno_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip);
void a7xx_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip);
void a8xx_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip);
void a7xx_hw_emit_init_hw(struct m2a_cs *cs, const struct m2a_chip_info *chip);
void a7xx_hw_emit_border_color_base(struct m2a_cs *cs, uint64_t border_color_iova);
void a7xx_hw_emit_render_pass(struct m2a_cmdbuf *cb, const struct m2a_render_pass *pass);
void a7xx_hw_emit_compute(struct m2a_cmdbuf *cb, const struct m2a_compute_dispatch *disp);
void a7xx_hw_emit_blit(struct m2a_cmdbuf *cb, const struct m2a_blit_op *op);
void a7xx_hw_emit_flush(struct m2a_cs *cs, struct m2a_flush_state *st, uint32_t need_mask);
void a7xx_cb_ensure_end_flush(struct m2a_cmdbuf *cb);

#define adreno_hw_emit_render_pass a7xx_hw_emit_render_pass
#define adreno_hw_emit_compute     a7xx_hw_emit_compute
#define adreno_hw_emit_blit        a7xx_hw_emit_blit
#define adreno_hw_emit_flush       a7xx_hw_emit_flush

#ifdef __cplusplus
}
#endif

#endif /* M2A_A7XX_PM4_H */
