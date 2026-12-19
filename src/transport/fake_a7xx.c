#include "m2a/m2a_transport.h"
#include "hw/common/m2a_cs.h"
#include "hw/a7xx/a7xx_regs.gen.h"
#include "hw/a8xx/a8xx_regs.gen.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FAKE_MAX_BOS      4096u
#define FAKE_MAX_MAPPINGS 4096u
#define FAKE_MAX_SYNCS    256u
#define FAKE_REG_FILE_SZ  65536u
#define FAKE_RM_BIN_END_OF_DRAWS 5u

enum fake_thread_state {
    FAKE_THREAD_BOTH = 0,
    FAKE_THREAD_BV   = 1,
    FAKE_THREAD_BR   = 2,
};

struct fake_draw_state_slot {
    uint64_t iova;
    uint32_t dwords;
    bool     enabled;
    bool     dirty;
};

struct fake_exec_state {
    enum fake_thread_state       tstate;
    bool                         concurrent_bin_disabled;
    bool                         pending_resolve_wfi;
    bool                         pending_ccu_wfi;
    bool                         rb_blit_scissor_written;
    uint32_t                     visibility_override;
    uint64_t                     vsc_draw_va;
    uint64_t                     vsc_size_va;
    uint64_t                     vsc_prim_va;
    uint32_t                     bin_queued;
    struct fake_draw_state_slot  draw_states[32];
};

struct fake_bo_entry {
    bool     in_use;
    uint64_t handle;
    uint64_t logical_size;
    uint64_t alloc_size;
    uint32_t flags;
    uint8_t *backing;
    bool     host_imported;
    uint64_t kernel_iova;
    bool     cache_dirty_for_gpu;
    bool     cache_dirty_for_cpu;
};

struct fake_mapping {
    bool     in_use;
    uint64_t bo_handle;
    uint64_t bo_off;
    uint64_t iova_start;
    uint64_t logical_bytes;
    uint64_t mapped_bytes;
    uint32_t prot_flags;
};

struct fake_queue_state {
    bool     in_use;
    uint64_t qid;
    uint64_t next_fence;
    uint64_t completed_fence;
};

struct fake_sync_entry {
    uint64_t sync_id;
    uint64_t value;
};

struct fake_a750_ctx {
    pthread_mutex_t           lock;
    struct m2a_gpu_caps       caps;
    struct m2a_fake_a750_config cfg;

    struct fake_bo_entry      bos[FAKE_MAX_BOS];
    struct fake_mapping       maps[FAKE_MAX_MAPPINGS];
    struct fake_queue_state   queues[M2A_MAX_QUEUES];
    struct fake_sync_entry    syncs[FAKE_MAX_SYNCS];
    uint32_t                  sync_count;

    uint64_t                  next_bo_handle;
    uint64_t                  next_qid;
    uint64_t                  kernel_va_bump;

    uint32_t                  regs[FAKE_REG_FILE_SZ];
    uint8_t                   gfx_bindless_dirty_mask;
    uint8_t                   cs_bindless_dirty_mask;
    struct m2a_fake_fault_info last_fault;
    bool                      has_fault;

    uint64_t                  submit_count;
    uint32_t                  last_submit_ib_count;
    uint64_t                  note_count;
    uint64_t                  cache_clean_count;
    uint64_t                  cache_inval_count;
};

static void record_fault(struct fake_a750_ctx *ctx, enum m2a_fake_fault_kind kind,
                         uint64_t iova, uint64_t access_bytes, uint64_t logical_size,
                         uint32_t opcode_or_reg, uint32_t ib_index, uint32_t dword_index,
                         const char *msg) {
    if (ctx->has_fault) {
        return;
    }
    ctx->has_fault = true;
    ctx->last_fault.kind = kind;
    ctx->last_fault.iova = iova;
    ctx->last_fault.access_bytes = access_bytes;
    ctx->last_fault.logical_size = logical_size;
    ctx->last_fault.opcode_or_reg = opcode_or_reg;
    ctx->last_fault.ib_index = ib_index;
    ctx->last_fault.dword_index = dword_index;
    snprintf(ctx->last_fault.detail, sizeof(ctx->last_fault.detail), "%s", msg ? msg : "");
}

static struct fake_bo_entry *find_bo(struct fake_a750_ctx *ctx, uint64_t handle) {
    for (uint32_t i = 0u; i < FAKE_MAX_BOS; i++) {
        if (ctx->bos[i].in_use && ctx->bos[i].handle == handle) {
            return &ctx->bos[i];
        }
    }
    return NULL;
}

static struct fake_mapping *find_mapping_for_range(struct fake_a750_ctx *ctx,
                                                   uint64_t iova, uint64_t bytes) {
    uint64_t end = 0u;
    if (!m2a_checked_add_u64(iova, bytes, &end)) {
        return NULL;
    }
    for (uint32_t i = 0u; i < FAKE_MAX_MAPPINGS; i++) {
        struct fake_mapping *m = &ctx->maps[i];
        if (!m->in_use) {
            continue;
        }
        if (iova >= m->iova_start && iova < m->iova_start + m->mapped_bytes) {
            return m;
        }
    }
    return NULL;
}

static bool gpu_mem_access(struct fake_a750_ctx *ctx, uint64_t iova, uint64_t bytes,
                           bool is_write, void *out_or_in_buf,
                           uint32_t ib_idx, uint32_t dw_idx) {
    if (bytes == 0u) {
        return true;
    }
    struct fake_mapping *m = find_mapping_for_range(ctx, iova, bytes);
    if (!m) {
        record_fault(ctx, M2A_FAKE_FAULT_UNMAPPED_IOVA, iova, bytes, 0u, 0u, ib_idx, dw_idx,
                     "GPU access to unmapped IOVA or guard page");
        return false;
    }
    uint64_t rel_off = iova - m->iova_start;
    uint64_t rel_end = 0u;
    if (!m2a_checked_add_u64(rel_off, bytes, &rel_end)) {
        record_fault(ctx, M2A_FAKE_FAULT_OOB_SUBPAGE, iova, bytes, m->logical_bytes, 0u,
                     ib_idx, dw_idx, "GPU address arithmetic overflow");
        return false;
    }
    if (rel_end > m->mapped_bytes) {
        record_fault(ctx, M2A_FAKE_FAULT_UNMAPPED_IOVA, iova, bytes, m->logical_bytes, 0u,
                     ib_idx, dw_idx, "GPU access crosses mapped VMA boundary into guard page");
        return false;
    }
    if (rel_end > m->logical_bytes) {
        record_fault(ctx, M2A_FAKE_FAULT_OOB_SUBPAGE, iova, bytes, m->logical_bytes, 0u,
                     ib_idx, dw_idx, "GPU sub-page out-of-bounds past logical_size");
        return false;
    }
    if (is_write && !(m->prot_flags & M2A_PROT_WRITE)) {
        record_fault(ctx, M2A_FAKE_FAULT_READ_ONLY_VIOLATION, iova, bytes, m->logical_bytes, 0u,
                     ib_idx, dw_idx, "GPU write to READ_ONLY shader/descriptor mapping");
        return false;
    }
    if (!is_write && !(m->prot_flags & M2A_PROT_READ)) {
        record_fault(ctx, M2A_FAKE_FAULT_READ_ONLY_VIOLATION, iova, bytes, m->logical_bytes, 0u,
                     ib_idx, dw_idx, "GPU read from non-readable mapping");
        return false;
    }

    struct fake_bo_entry *bo = find_bo(ctx, m->bo_handle);
    if (!bo || !bo->backing) {
        record_fault(ctx, M2A_FAKE_FAULT_UNMAPPED_IOVA, iova, bytes, m->logical_bytes, 0u,
                     ib_idx, dw_idx, "Backing BO missing");
        return false;
    }
    if (!is_write && ctx->cfg.strict_cache_sync &&
        !(ctx->caps.cap_flags & M2A_CAP_IO_COHERENT) &&
        bo->cache_dirty_for_gpu) {
        record_fault(ctx, M2A_FAKE_FAULT_CACHE_SYNC, iova, bytes, m->logical_bytes, 0u,
                     ib_idx, dw_idx, "GPU read on uncleaned non-coherent CPU-cached/imported BO");
        return false;
    }

    uint64_t bo_off = m->bo_off + rel_off;
    if (bo_off + bytes > bo->alloc_size) {
        record_fault(ctx, M2A_FAKE_FAULT_OOB_SUBPAGE, iova, bytes, m->logical_bytes, 0u,
                     ib_idx, dw_idx, "Backing BO size overrun");
        return false;
    }

    if (out_or_in_buf) {
        if (is_write) {
            memcpy(bo->backing + bo_off, out_or_in_buf, (size_t)bytes);
            bo->cache_dirty_for_cpu = true;
        } else {
            memcpy(out_or_in_buf, bo->backing + bo_off, (size_t)bytes);
        }
    }
    return true;
}

static bool is_banned_a6xx_reg(uint32_t reg) {
    /* Legacy A6xx register blocks (excluded on A7xx):
     * - 0xb800..0xbbff: legacy sequencer / bindless block
     * - 0xa8a8..0xa8af, 0xa9e4..0xa9e7: legacy non-bindless TEX_CONST
     * - 0xab1a..0xab20: legacy non-bindless IBO */
    if (reg >= 0xb800u && reg <= 0xbbffu) {
        return true;
    }
    if ((reg >= 0xa8a8u && reg <= 0xa8afu) || (reg >= 0xa9e4u && reg <= 0xa9e7u)) {
        return true;
    }
    if ((reg >= 0xab1au && reg <= 0xab1bu) || reg == 0xab20u) {
        return true;
    }
    return false;
}

static bool is_banned_a6xx_opcode(uint32_t opcode) {
    switch (opcode) {
    case 0x1cu: /* legacy preempt enable */
    case 0x1eu: /* legacy preempt token */
    case 0x53u: /* legacy wait reg gte */
    case 0x5cu: /* legacy wait until read */
    case 0x5du: /* legacy wait ib pfd */
        return true;
    default:
        return false;
    }
}

static bool is_shader_start_reg(uint32_t reg) {
    return reg == M2A_REG_A7XX_SP_VS_OBJ_START_LO ||
           reg == M2A_REG_A7XX_SP_HS_OBJ_START_LO ||
           reg == M2A_REG_A7XX_SP_DS_OBJ_START_LO ||
           reg == M2A_REG_A7XX_SP_GS_OBJ_START_LO ||
           reg == M2A_REG_A7XX_SP_FS_OBJ_START_LO ||
           reg == M2A_REG_A7XX_SP_CS_OBJ_START_LO;
}

static bool is_fd750_8bpp_hw_fmt(uint32_t hw_fmt) {
    return hw_fmt == 2u || hw_fmt == 3u || hw_fmt == 4u || hw_fmt == 5u;
}

static bool check_reg_write_effects(struct fake_a750_ctx *ctx,
                                    struct fake_exec_state *estate,
                                    uint32_t reg, uint32_t val,
                                    uint32_t ib_idx, uint32_t dw_idx) {
    if (is_banned_a6xx_reg(reg)) {
        record_fault(ctx, M2A_FAKE_FAULT_A6XX_BANNED, 0u, 0u, 0u, reg, ib_idx, dw_idx,
                     "Write to legacy A6xx banned register offset");
        return false;
    }
    if (reg < FAKE_REG_FILE_SZ) {
        ctx->regs[reg] = val;
    }

    /* Bindless base HI write validates full 64-bit pointer & set bounds */
    if (reg >= M2A_REG_A7XX_SP_BINDLESS_BASE_BASE &&
        reg < M2A_REG_A7XX_SP_BINDLESS_BASE_BASE +
                  M2A_REG_A7XX_SP_BINDLESS_BASE_STRIDE * M2A_REG_A7XX_SP_BINDLESS_BASE_LENGTH) {
        uint32_t delta = reg - M2A_REG_A7XX_SP_BINDLESS_BASE_BASE;
        if ((delta % 2u) == 1u) {
            uint64_t raw = ((uint64_t)ctx->regs[reg] << 32) | (uint64_t)ctx->regs[reg - 1u];
            uint64_t addr = raw & ~3ULL;
            if (addr != 0u && !gpu_mem_access(ctx, addr, 16u, false, NULL, ib_idx, dw_idx)) {
                ctx->last_fault.kind = M2A_FAKE_FAULT_BINDLESS_OOB;
                ctx->last_fault.opcode_or_reg = reg - 1u;
                snprintf(ctx->last_fault.detail, sizeof(ctx->last_fault.detail),
                         "SP_BINDLESS_BASE points to unmapped/OOB IOVA");
                return false;
            }
            if (addr != 0u) {
                ctx->gfx_bindless_dirty_mask |= (uint8_t)(1u << (delta / 2u));
            }
        }
    } else if (reg >= M2A_REG_A7XX_SP_CS_BINDLESS_BASE_BASE &&
               reg < M2A_REG_A7XX_SP_CS_BINDLESS_BASE_BASE +
                         M2A_REG_A7XX_SP_CS_BINDLESS_BASE_STRIDE *
                             M2A_REG_A7XX_SP_CS_BINDLESS_BASE_LENGTH) {
        uint32_t delta = reg - M2A_REG_A7XX_SP_CS_BINDLESS_BASE_BASE;
        if ((delta % 2u) == 1u) {
            uint64_t raw = ((uint64_t)ctx->regs[reg] << 32) | (uint64_t)ctx->regs[reg - 1u];
            uint64_t addr = raw & ~3ULL;
            if (addr != 0u && !gpu_mem_access(ctx, addr, 16u, false, NULL, ib_idx, dw_idx)) {
                ctx->last_fault.kind = M2A_FAKE_FAULT_BINDLESS_OOB;
                ctx->last_fault.opcode_or_reg = reg - 1u;
                snprintf(ctx->last_fault.detail, sizeof(ctx->last_fault.detail),
                         "SP_CS_BINDLESS_BASE points to unmapped/OOB IOVA");
                return false;
            }
            if (addr != 0u) {
                ctx->cs_bindless_dirty_mask |= (uint8_t)(1u << (delta / 2u));
            }
        }
    }

    /* Shader start HI write validates 128-byte alignment */
    if (is_shader_start_reg(reg - 1u)) {
        uint64_t addr = ((uint64_t)ctx->regs[reg] << 32) | (uint64_t)ctx->regs[reg - 1u];
        if ((addr & (M2A_SHADER_ALIGN - 1u)) != 0u) {
            record_fault(ctx, M2A_FAKE_FAULT_SHADER_ALIGN, addr, M2A_SHADER_ALIGN, 0u,
                         reg - 1u, ib_idx, dw_idx, "Shader start address not 128B aligned");
            return false;
        }
        if (addr != 0u && !gpu_mem_access(ctx, addr, 4u, false, NULL, ib_idx, dw_idx)) {
            return false;
        }
    }

    bool gen8 = ctx->caps.gpu_id / 100u == 8u;
    /* On Gen8 SP_UPDATE_CNTL covers only per-stage state. Bindless
     * caches have separate invalidate registers, one per domain. */
    if (gen8 && reg == 0xab08u && (val & 1u)) {
        ctx->gfx_bindless_dirty_mask = 0u;
    } else if (gen8 && reg == 0xa9c0u && (val & 1u)) {
        ctx->cs_bindless_dirty_mask = 0u;
    } else if (reg == M2A_REG_A7XX_HLSQ_INVALIDATE_CMD && !gen8) {
        if ((val & ((1u << 0) | (1u << 4))) == ((1u << 0) | (1u << 4)) &&
            (val & (0xffu << 9)) != 0u &&
            (val & (0xffu << 17)) == 0u) {
            record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u, reg, ib_idx, dw_idx,
                         "GFX invalidate packet missing GFX_BINDLESS (bits 17..24)");
            return false;
        }
        ctx->gfx_bindless_dirty_mask &= (uint8_t)~((val >> 17) & 0xffu);
        ctx->cs_bindless_dirty_mask &= (uint8_t)~((val >> 9) & 0xffu);
    } else if (reg == M2A_REG_A7XX_RB_CCU_CNTL) {
        if (estate) {
            estate->pending_ccu_wfi = true;
        }
    } else if (reg == M2A_REG_A7XX_RB_BLIT_SCISSOR_BR) {
        if (estate) {
            estate->rb_blit_scissor_written = true;
        }
    }

    return true;
}

static bool validate_compute_state(struct fake_a750_ctx *ctx, uint32_t op,
                                   uint32_t ib_idx, uint32_t dw_idx) {
    if (ctx->cs_bindless_dirty_mask != 0u) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, ctx->cs_bindless_dirty_mask, 0u, 0u,
                     M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, ib_idx, dw_idx,
                     "SP_CS_BINDLESS_BASE modified without post-write M2A_REG_A7XX_HLSQ_INVALIDATE_CMD(cs_bindless)");
        return false;
    }
    uint32_t sp_cs_cfg = ctx->regs[M2A_REG_A7XX_SP_CS_CONFIG];
    if (((sp_cs_cfg & (1u << 0)) != 0u && ((sp_cs_cfg >> 9) & 0xffu) != 0u) ||
        ((sp_cs_cfg & (1u << 1)) != 0u && ((sp_cs_cfg >> 17) & 0x1fu) != 0u) ||
        ((sp_cs_cfg & (1u << 2)) != 0u && ((sp_cs_cfg >> 22) & 0x7fu) != 0u)) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, sp_cs_cfg, 0u, 0u,
                     M2A_REG_A7XX_SP_CS_CONFIG, ib_idx, dw_idx,
                     "SP_CS_CONFIG sets non-zero NTEX/NSAMP/NIBO alongside bindless enable");
        return false;
    }
    uint32_t t0 = (ctx->regs[M2A_REG_A7XX_SP_CS_CTRL_REG0] >> 20) & 1u;
    uint32_t t1 = (ctx->regs[M2A_REG_A7XX_HLSQ_CS_CNTL_1] >> 9) & 1u;
    uint32_t t2 = (ctx->regs[M2A_REG_A7XX_SP_CS_CNTL_1] >> 8) & 1u;
    if (t0 != t1 || t0 != t2) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, t0 | (t1 << 1) | (t2 << 2), 0u, 0u,
                     op, ib_idx, dw_idx,
                     "Compute THREADSIZE mismatch across SP_CS_CTRL_REG0/M2A_REG_A7XX_HLSQ_CS_CNTL_1/SP_CS_CNTL_1");
        return false;
    }
    return true;
}

static bool validate_cp_blit_state(struct fake_a750_ctx *ctx,
                                   const struct fake_exec_state *estate,
                                   uint32_t ib_idx, uint32_t dw_idx) {
    if (estate->pending_ccu_wfi) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                     M2A_REG_A7XX_RB_CCU_CNTL, ib_idx, dw_idx,
                     "RB_CCU_CNTL modified without CP_WAIT_FOR_IDLE before CP_BLIT");
        return false;
    }
    uint32_t rb_cntl = ctx->regs[M2A_REG_A7XX_RB_2D_BLIT_CNTL];
    uint32_t gras_cntl = ctx->regs[ctx->caps.gpu_id / 100u == 8u
                                       ? M2A_A8XX_XML_GRAS_A2D_BLT_CNTL
                                       : M2A_REG_A7XX_GRAS_2D_BLIT_CNTL];
    if (rb_cntl != gras_cntl) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, rb_cntl, gras_cntl, 0u,
                     M2A_REG_A7XX_RB_2D_BLIT_CNTL, ib_idx, dw_idx,
                     "RB_2D_BLIT_CNTL != GRAS_2D_BLIT_CNTL");
        return false;
    }
    uint32_t dst_info = ctx->regs[M2A_REG_A7XX_RB_2D_DST_INFO];
    if ((dst_info & (1u << 12)) != 0u && is_fd750_8bpp_hw_fmt(dst_info & 0xffu)) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, dst_info, 0u, 0u,
                     M2A_REG_A7XX_RB_2D_DST_INFO, ib_idx, dw_idx,
                     "FD750 forbids 8bpp UBWC on RB_2D_DST_INFO");
        return false;
    }
    if ((rb_cntl & (1u << 7)) == 0u) {
        uint32_t src_info = ctx->regs[M2A_REG_A7XX_SP_PS_2D_SRC_INFO];
        if ((src_info & (1u << 12)) != 0u && is_fd750_8bpp_hw_fmt(src_info & 0xffu)) {
            record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, src_info, 0u, 0u,
                         M2A_REG_A7XX_SP_PS_2D_SRC_INFO, ib_idx, dw_idx,
                         "FD750 forbids 8bpp UBWC on SP_PS_2D_SRC_INFO");
            return false;
        }
    }
    return true;
}

static bool validate_draw_state(struct fake_a750_ctx *ctx, bool is_indexed,
                                uint64_t ibo_iova, uint32_t elem_bytes,
                                uint32_t first_idx, uint32_t count, uint32_t inst_cnt,
                                uint32_t ib_idx, uint32_t dw_idx) {
    if (count == 0u || inst_cnt == 0u) {
        return true;
    }

    if (is_indexed) {
        uint64_t end_idx = (uint64_t)first_idx + (uint64_t)count;
        uint64_t ibo_bytes = end_idx * (uint64_t)elem_bytes;
        if (ibo_iova == 0ULL || ibo_bytes == 0ULL ||
            !gpu_mem_access(ctx, ibo_iova, ibo_bytes, false, NULL, ib_idx, dw_idx)) {
            if (!ctx->has_fault) {
                record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, ibo_iova, ibo_bytes, 0u,
                             M2A_CP_DRAW_INDX_OFFSET, ib_idx, dw_idx,
                             "Indexed draw has invalid/unmapped index buffer");
            }
            return false;
        }
    }

    uint64_t vs_iova = ((uint64_t)ctx->regs[M2A_REG_A7XX_SP_VS_OBJ_START_HI] << 32) |
                       (uint64_t)ctx->regs[M2A_REG_A7XX_SP_VS_OBJ_START_LO];
    uint64_t fs_iova = ((uint64_t)ctx->regs[M2A_REG_A7XX_SP_FS_OBJ_START_HI] << 32) |
                       (uint64_t)ctx->regs[M2A_REG_A7XX_SP_FS_OBJ_START_LO];
    uint32_t vfd0 = ctx->regs[M2A_REG_A7XX_VFD_CONTROL_0];
    uint32_t fetch_cnt = vfd0 & 0x3fu;
    uint32_t decode_cnt = (vfd0 >> 8) & 0x3fu;

    if (vs_iova == 0ULL && fetch_cnt == 0u && decode_cnt == 0u) {
        return true;
    }
    if (vs_iova == 0ULL || fs_iova == 0ULL) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, vs_iova ? fs_iova : vs_iova, 4u, 0u,
                     M2A_CP_DRAW_INDX_OFFSET, ib_idx, dw_idx,
                     "Draw attempted with zero VS or FS shader address");
        return false;
    }

    if (ctx->gfx_bindless_dirty_mask != 0u) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, ctx->gfx_bindless_dirty_mask, 0u, 0u,
                     M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, ib_idx, dw_idx,
                     "SP_BINDLESS_BASE modified without M2A_REG_A7XX_HLSQ_INVALIDATE_CMD(gfx_bindless)");
        return false;
    }

    if (decode_cnt > 32u || fetch_cnt != decode_cnt) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                     M2A_REG_A7XX_VFD_CONTROL_0, ib_idx, dw_idx,
                     "VFD_CONTROL_0 fetch_cnt/decode_cnt mismatch or out of range");
        return false;
    }

    for (uint32_t loc = 0u; loc < decode_cnt; loc++) {
        uint32_t dest = ctx->regs[M2A_REG_A7XX_VFD_DEST_CNTL(loc)];
        uint32_t regid = (dest >> 4) & 0xffu;
        if (regid == 0xfcu) {
            continue;
        }
        uint32_t dec = ctx->regs[M2A_REG_A7XX_VFD_DECODE(loc)];
        if ((dec & (1u << 30)) == 0u || ((dec >> 20) & 0xffu) == 0u) {
            record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                         M2A_REG_A7XX_VFD_DECODE(loc), ib_idx, dw_idx,
                         "Active VFD_DEST_CNTL slot uses disabled/uninitialized VFD_DECODE");
            return false;
        }
        uint32_t binding = dec & 0x1fu;
        uint64_t vbase = ((uint64_t)ctx->regs[M2A_REG_A7XX_VFD_FETCH(binding) + 1u] << 32) |
                         (uint64_t)ctx->regs[M2A_REG_A7XX_VFD_FETCH(binding)];
        uint32_t vsize = ctx->regs[M2A_REG_A7XX_VFD_FETCH(binding) + 2u];
        if (vbase == 0ULL || vsize == 0u ||
            !gpu_mem_access(ctx, vbase, 4u, false, NULL, ib_idx, dw_idx)) {
            if (!ctx->has_fault) {
                record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, vbase, vsize, 0u,
                             M2A_REG_A7XX_VFD_FETCH(binding), ib_idx, dw_idx,
                             "VFD_FETCH binding has invalid/unmapped vertex buffer");
            }
            return false;
        }
    }

    bool gen8 = ctx->caps.gpu_id / 100u == 8u;
    uint32_t vs_pack_reg = gen8 ? M2A_A8XX_XML_VPC_VS_CNTL : M2A_REG_A7XX_VPC_VS_PACK;
    uint32_t vpc_stride = ctx->regs[vs_pack_reg] & 0xffu;
    uint32_t vpc_pos_loc = (ctx->regs[vs_pack_reg] >> 8) & 0xffu;
    uint32_t pc_stride = ctx->regs[gen8 ? M2A_A8XX_XML_PC_VS_CNTL : M2A_REG_A7XX_PC_VS_OUT_CNTL] & 0xffu;
    uint32_t num_nonpos = ctx->regs[gen8 ? M2A_A8XX_XML_VPC_PS_CNTL : M2A_REG_A7XX_VPC_CNTL_0] & 0xffu;
    uint32_t prim_cntl = ctx->regs[M2A_REG_A7XX_SP_VS_PRIMITIVE_CNTL] & 0x3fu;
    if (vpc_stride == 0u || vpc_stride != pc_stride || num_nonpos > vpc_stride ||
        vpc_pos_loc + 4u > vpc_stride || prim_cntl == 0u) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                     vs_pack_reg, ib_idx, dw_idx,
                     "VPC/PC/SP linkage stride mismatch or invalid POS_LOC / SP_VS_PRIMITIVE_CNTL");
        return false;
    }

    if (ctx->regs[M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL] != 0u) {
        uint32_t alias = ctx->regs[M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS];
        if (alias == 0u) {
            record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                         M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS, ib_idx, dw_idx,
                         "SP_PS_ALIASED_COMPONENTS_CONTROL enabled with zero mask");
            return false;
        }
        for (uint32_t m = 0u; m < 8u; m++) {
            uint32_t alias_m = (alias >> (m * 4u)) & 0xfu;
            if (alias_m == 0xfu &&
                (ctx->regs[M2A_REG_A7XX_SP_FS_OUTPUT(m)] & 0xffu) != 0xfcu) {
                record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                             M2A_REG_A7XX_SP_FS_OUTPUT(m), ib_idx, dw_idx,
                             "SP_PS_ALIASED_COMPONENTS enabled alongside live SP_FS_OUTPUT regid");
                return false;
            }
        }
    }

    /* Unused tess/GS stages must not leave ENABLED set or 0x00 (r0.x) regids in VFD_CONTROL_2..5. */
    uint64_t hs_iova = ((uint64_t)ctx->regs[M2A_REG_A7XX_SP_HS_OBJ_START_HI] << 32) |
                       (uint64_t)ctx->regs[M2A_REG_A7XX_SP_HS_OBJ_START_LO];
    uint64_t ds_iova = ((uint64_t)ctx->regs[M2A_REG_A7XX_SP_DS_OBJ_START_HI] << 32) |
                       (uint64_t)ctx->regs[M2A_REG_A7XX_SP_DS_OBJ_START_LO];
    uint64_t gs_iova = ((uint64_t)ctx->regs[M2A_REG_A7XX_SP_GS_OBJ_START_HI] << 32) |
                       (uint64_t)ctx->regs[M2A_REG_A7XX_SP_GS_OBJ_START_LO];
    if ((hs_iova == 0ULL && ((ctx->regs[M2A_REG_A7XX_SP_HS_CONFIG] & (1u << 8)) != 0u ||
                             (ctx->regs[M2A_REG_A7XX_HLSQ_HS_CNTL] & (1u << 8)) != 0u)) ||
        (ds_iova == 0ULL && ((ctx->regs[M2A_REG_A7XX_SP_DS_CONFIG] & (1u << 8)) != 0u ||
                             (ctx->regs[M2A_REG_A7XX_HLSQ_DS_CNTL] & (1u << 8)) != 0u)) ||
        (gs_iova == 0ULL && ((ctx->regs[M2A_REG_A7XX_SP_GS_CONFIG] & (1u << 8)) != 0u ||
                             (ctx->regs[M2A_REG_A7XX_HLSQ_GS_CNTL] & (1u << 8)) != 0u))) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                     M2A_REG_A7XX_SP_HS_CONFIG, ib_idx, dw_idx,
                     "Disabled HS/DS/GS stage has ENABLED bit set in SP_*_CONFIG or HLSQ_*_CNTL");
        return false;
    }

    if (hs_iova == 0ULL && ds_iova == 0ULL && gs_iova == 0ULL) {
        uint32_t vfd2 = ctx->regs[M2A_REG_A7XX_VFD_CONTROL_2];
        uint32_t vfd3 = ctx->regs[M2A_REG_A7XX_VFD_CONTROL_3];
        uint32_t vfd4 = ctx->regs[M2A_REG_A7XX_VFD_CONTROL_4];
        uint32_t vfd5 = ctx->regs[M2A_REG_A7XX_VFD_CONTROL_5];
        if ((vfd2 & 0xffffu) != 0xfcfcu || vfd3 != 0xfcfcfcfcu ||
            (vfd4 & 0xffu) != 0xfcu || (vfd5 & 0xffffu) != 0xfcfcu) {
            record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                         M2A_REG_A7XX_VFD_CONTROL_2, ib_idx, dw_idx,
                         "VFD_CONTROL_2..5 missing 0xfc INVALID regid initialization (r0.x alias hazard)");
            return false;
        }
    }

    uint32_t hlsq_vs = ctx->regs[M2A_REG_A7XX_HLSQ_VS_CNTL];
    uint32_t sp_vs = ctx->regs[M2A_REG_A7XX_SP_VS_CONFIG];
    uint32_t hlsq_fs = ctx->regs[M2A_REG_A7XX_HLSQ_FS_CNTL];
    uint32_t sp_fs = ctx->regs[M2A_REG_A7XX_SP_FS_CONFIG];
    if ((hlsq_vs & (1u << 8)) == 0u || (sp_vs & (1u << 8)) == 0u ||
        (hlsq_fs & (1u << 8)) == 0u || (sp_fs & (1u << 8)) == 0u) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                     M2A_REG_A7XX_HLSQ_VS_CNTL, ib_idx, dw_idx,
                     "HLSQ/SP VS/FS CNTL/CONFIG missing ENABLED bit");
        return false;
    }

    uint32_t rb_zmode = ctx->regs[M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL] & 0x3u;
    uint32_t su_zmode = ctx->regs[gen8 ? M2A_A8XX_XML_GRAS_SU_DEPTH_PLANE_CNTL : M2A_REG_A7XX_GRAS_SU_DEPTH_PLANE_CNTL] & 0x3u;
    uint32_t gras_lrz = ctx->regs[gen8 ? M2A_A8XX_XML_GRAS_LRZ_CNTL : M2A_REG_A7XX_GRAS_LRZ_CNTL];
    if (rb_zmode != su_zmode || rb_zmode == 3u) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, rb_zmode, su_zmode, 0u,
                     M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, ib_idx, dw_idx,
                     "RB/GRAS DEPTH_PLANE_CNTL Z_MODE mismatch or INVALID_ZTEST (3)");
        return false;
    }
    if (rb_zmode == 2u && (gras_lrz & 1u) == 0u) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, rb_zmode, gras_lrz, 0u,
                     M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, ib_idx, dw_idx,
                     "A6XX_EARLY_LRZ_LATE_Z (2) used while LRZ is disabled");
        return false;
    }

    return true;
}

static bool parse_and_exec_ib(struct fake_a750_ctx *ctx, uint64_t ib_iova, uint32_t dwords,
                              uint32_t ib_idx, uint32_t depth,
                              struct fake_exec_state *estate) {
    if (depth > 4u) {
        record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, ib_iova, (uint64_t)dwords * 4u, 0u,
                     0u, ib_idx, 0u, "IB nesting depth exceeded");
        return false;
    }
    if (dwords == 0u) {
        record_fault(ctx, M2A_FAKE_FAULT_EMPTY_IB, ib_iova, 0u, 0u, 0u, ib_idx, 0u,
                     "0-dword IB rejected");
        return false;
    }

    uint64_t bytes = (uint64_t)dwords * 4u;
    uint32_t *words = (uint32_t *)malloc((size_t)bytes);
    if (!words) {
        return false;
    }
    if (!gpu_mem_access(ctx, ib_iova, bytes, false, words, ib_idx, 0u)) {
        M2A_FREE_NULL(words);
        return false;
    }

    bool ok = true;
    uint32_t pos = 0u;
    while (pos < dwords) {
        uint32_t hdr = words[pos];
        uint32_t type = hdr & 0xf0000000u;

        if (type == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t cnt = hdr & 0x7fu;
            uint32_t cnt_par = (hdr >> 7) & 1u;
            uint32_t reg = (hdr >> 8) & 0x3ffffu;
            uint32_t reg_par = (hdr >> 27) & 1u;
            if (cnt_par != m2a_pm4_odd_parity(cnt) || reg_par != m2a_pm4_odd_parity(reg)) {
                record_fault(ctx, M2A_FAKE_FAULT_PM4_PARITY, ib_iova + (uint64_t)pos * 4u,
                             4u, bytes, hdr, ib_idx, pos, "PM4 Type-4 parity mismatch");
                ok = false;
                break;
            }
            if (pos + 1u + cnt > dwords) {
                record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, ib_iova + (uint64_t)pos * 4u,
                             ((uint64_t)cnt + 1u) * 4u, bytes, reg, ib_idx, pos,
                             "PM4 Type-4 packet exceeds IB length");
                ok = false;
                break;
            }
            for (uint32_t i = 0u; i < cnt; i++) {
                if (!check_reg_write_effects(ctx, estate, reg + i, words[pos + 1u + i], ib_idx, pos)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                break;
            }
            pos += 1u + cnt;
        } else if (type == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t cnt = hdr & 0x3fffu;
            uint32_t cnt_par = (hdr >> 15) & 1u;
            uint32_t op = (hdr >> 16) & 0x7fu;
            uint32_t op_par = (hdr >> 23) & 1u;
            if (cnt_par != m2a_pm4_odd_parity(cnt) || op_par != m2a_pm4_odd_parity(op)) {
                record_fault(ctx, M2A_FAKE_FAULT_PM4_PARITY, ib_iova + (uint64_t)pos * 4u,
                             4u, bytes, op, ib_idx, pos, "PM4 Type-7 parity mismatch");
                ok = false;
                break;
            }
            if (pos + 1u + cnt > dwords) {
                record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, ib_iova + (uint64_t)pos * 4u,
                             ((uint64_t)cnt + 1u) * 4u, bytes, op, ib_idx, pos,
                             "PM4 Type-7 packet exceeds IB length");
                ok = false;
                break;
            }
            if (is_banned_a6xx_opcode(op)) {
                record_fault(ctx, M2A_FAKE_FAULT_A6XX_BANNED, ib_iova + (uint64_t)pos * 4u,
                             4u, bytes, op, ib_idx, pos, "Banned legacy A6xx PM4 opcode");
                ok = false;
                break;
            }

            const uint32_t *payload = &words[pos + 1u];
            if (op == M2A_CP_THREAD_CONTROL) {
                if (estate->pending_resolve_wfi) {
                    record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u, op, ib_idx, pos,
                                 "Pending CCU_RESOLVE_CLEAN without CP_WAIT_FOR_IDLE before CP_THREAD_CONTROL");
                    ok = false;
                    break;
                }
                if (cnt != 1u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_THREAD_CONTROL requires 1 payload dword");
                    ok = false;
                    break;
                }
                uint32_t thr = payload[0] & M2A_CP_THREAD_CONTROL_0_THREAD__MASK;
                bool sync_thr = (payload[0] & M2A_CP_THREAD_CONTROL_0_SYNC_THREADS) != 0u;
                bool conc_dis = (payload[0] & M2A_CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE) != 0u;
                if (thr == M2A_CP_SET_THREAD_BV) {
                    if (estate->tstate == FAKE_THREAD_BR && !sync_thr) {
                        record_fault(ctx, M2A_FAKE_FAULT_THREAD_STATE, 0u, 0u, 0u, op,
                                     ib_idx, pos, "Illegal BR -> BV switch without BOTH+SYNC_THREADS");
                        ok = false;
                        break;
                    }
                    estate->tstate = FAKE_THREAD_BV;
                    estate->concurrent_bin_disabled = false;
                } else if (thr == M2A_CP_SET_THREAD_BR) {
                    if (estate->tstate == FAKE_THREAD_BV && !sync_thr) {
                        record_fault(ctx, M2A_FAKE_FAULT_THREAD_STATE, 0u, 0u, 0u, op,
                                     ib_idx, pos, "Illegal BV -> BR switch without BOTH+SYNC_THREADS");
                        ok = false;
                        break;
                    }
                    estate->tstate = FAKE_THREAD_BR;
                    estate->concurrent_bin_disabled = conc_dis;
                } else if (thr == M2A_CP_SET_THREAD_BOTH) {
                    if ((estate->tstate == FAKE_THREAD_BV || estate->tstate == FAKE_THREAD_BR) && !sync_thr) {
                        record_fault(ctx, M2A_FAKE_FAULT_THREAD_STATE, 0u, 0u, 0u, op,
                                     ib_idx, pos, "Returning from BV/BR to BOTH requires SYNC_THREADS");
                        ok = false;
                        break;
                    }
                    estate->tstate = FAKE_THREAD_BOTH;
                    estate->concurrent_bin_disabled = conc_dis;
                } else {
                    record_fault(ctx, M2A_FAKE_FAULT_THREAD_STATE, 0u, 0u, 0u, op, ib_idx, pos,
                                 "Invalid CP_THREAD_CONTROL thread value 0");
                    ok = false;
                    break;
                }
            } else if (op == M2A_CP_WAIT_FOR_IDLE) {
                estate->pending_resolve_wfi = false;
                estate->pending_ccu_wfi = false;
            } else if (op == M2A_CP_REG_TEST) {
                if (cnt < 1u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_REG_TEST missing control dword");
                    ok = false;
                    break;
                }
                bool pred_update = (payload[0] & (1u << 31)) != 0u;
                uint32_t exp_cnt = pred_update ? 3u : 1u;
                if (cnt != exp_cnt) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, cnt, exp_cnt, 0u, op, ib_idx, pos,
                                 "CP_REG_TEST unexpected payload length");
                    ok = false;
                    break;
                }
            } else if (op == M2A_CP_COND_REG_EXEC) {
                if (cnt < 2u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, cnt, 2u, 0u, op, ib_idx, pos,
                                 "CP_COND_REG_EXEC requires at least 2 payload dwords");
                    ok = false;
                    break;
                }
                uint32_t mode = (payload[0] >> 28) & 0xfu;
                if (mode == 1u) { /* PRED_TEST */
                    if (cnt != 2u) {
                        record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, cnt, 2u, 0u, op, ib_idx, pos,
                                     "CP_COND_REG_EXEC PRED_TEST requires 2 payload dwords");
                        ok = false;
                        break;
                    }
                    uint32_t skip_dw = payload[1] & 0xffffffu;
                    if (skip_dw == 0u || (uint64_t)pos + 1ULL + (uint64_t)cnt + (uint64_t)skip_dw > (uint64_t)dwords) {
                        record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, skip_dw, dwords - pos - 1u - cnt, 0u,
                                     op, ib_idx, pos, "CP_COND_REG_EXEC skip_dwords out of IB bounds");
                        ok = false;
                        break;
                    }
                }
            } else if (op == M2A_CP_BLIT) {
                if (!validate_cp_blit_state(ctx, estate, ib_idx, pos)) {
                    ok = false;
                    break;
                }
            } else if (op == M2A_CP_EXEC_CS || op == M2A_CP_EXEC_CS_INDIRECT) {
                if (!validate_compute_state(ctx, op, ib_idx, pos)) {
                    ok = false;
                    break;
                }
            } else if (op == M2A_CP_EVENT_WRITE7) {
                if (cnt < 1u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_EVENT_WRITE7 missing control word");
                    ok = false;
                    break;
                }
                uint32_t w0 = payload[0];
                uint32_t ev = w0 & M2A_CP_EVENT_WRITE7_0_EVENT__MASK;
                if (ev == M2A_VGT_CCU_RESOLVE_CLEAN) {
                    estate->pending_resolve_wfi = true;
                }
                bool wr_en = (w0 & M2A_CP_EVENT_WRITE7_0_WRITE_ENABLED) != 0u;
                if (ev == 6u || ev == 7u || ev == 10u || (ev >= 13u && ev <= 20u)) {
                    /* Legacy pre-A5xx/A6xx-only event codes */
                    if (ev != 17u && ev != 18u && ev != 19u && ev != 20u) {
                        record_fault(ctx, M2A_FAKE_FAULT_A6XX_BANNED, 0u, 0u, 0u, ev,
                                     ib_idx, pos, "Legacy pre-Gen7 event code in CP_EVENT_WRITE7");
                        ok = false;
                        break;
                    }
                }
                if (ev == M2A_VGT_BLIT) {
                    if (estate->pending_ccu_wfi) {
                        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                                     M2A_REG_A7XX_RB_CCU_CNTL, ib_idx, pos,
                                     "RB_CCU_CNTL modified without CP_WAIT_FOR_IDLE before VGT_BLIT");
                        ok = false;
                        break;
                    }
                    if (estate->rb_blit_scissor_written) {
                        uint32_t sc_tl = ctx->regs[M2A_REG_A7XX_RB_BLIT_SCISSOR_TL];
                        uint32_t sc_br = ctx->regs[M2A_REG_A7XX_RB_BLIT_SCISSOR_BR];
                        uint32_t tl_x = sc_tl & 0x3fffu;
                        uint32_t tl_y = (sc_tl >> 16) & 0x3fffu;
                        uint32_t br_x = sc_br & 0x3fffu;
                        uint32_t br_y = (sc_br >> 16) & 0x3fffu;
                        if ((tl_x & 15u) != 0u || (tl_y & 3u) != 0u ||
                            ((br_x + 1u) & 15u) != 0u || ((br_y + 1u) & 3u) != 0u) {
                            record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, sc_br, sc_tl, 0u,
                                         M2A_REG_A7XX_RB_BLIT_SCISSOR_BR, ib_idx, pos,
                                         "RB_BLIT_SCISSOR must be (16,4)-aligned for VGT_BLIT (A750 RB/CCU deadlock)");
                            ok = false;
                            break;
                        }
                    }
                    uint32_t blit_dst_info = ctx->regs[M2A_REG_A7XX_RB_BLIT_DST_INFO];
                    if ((blit_dst_info & (1u << 2)) != 0u &&
                        is_fd750_8bpp_hw_fmt((blit_dst_info >> 7) & 0xffu)) {
                        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, blit_dst_info, 0u, 0u,
                                     M2A_REG_A7XX_RB_BLIT_DST_INFO, ib_idx, pos,
                                     "FD750 forbids 8bpp UBWC on RB_BLIT_DST_INFO");
                        ok = false;
                        break;
                    }
                    uint32_t blit_info = ctx->regs[M2A_REG_A7XX_RB_BLIT_INFO];
                    uint32_t ev_type = blit_info & 0x3u;
                    uint32_t buf_id = (blit_info >> 12) & 0xfu;
                    bool is_ds = (blit_info & (1u << 3)) != 0u;
                    if (ev_type == 2u) { /* BLIT_EVENT_CLEAR */
                        if (ctx->regs[M2A_REG_A7XX_RB_BLIT_DST_LO] != 0u ||
                            ctx->regs[M2A_REG_A7XX_RB_BLIT_DST_HI] != 0u ||
                            ctx->regs[M2A_REG_A7XX_RB_BLIT_DST_PITCH] != 0u ||
                            ctx->regs[M2A_REG_A7XX_RB_BLIT_FLAG_DST_LO] != 0u ||
                            ctx->regs[M2A_REG_A7XX_RB_BLIT_FLAG_DST_HI] != 0u ||
                            ctx->regs[M2A_REG_A7XX_RB_BLIT_FLAG_DST_PITCH] != 0u) {
                            record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                                         M2A_REG_A7XX_RB_BLIT_DST_LO, ib_idx, pos,
                                         "BLIT_EVENT_CLEAR has stale non-zero RB_BLIT_DST/FLAG_DST");
                            ok = false;
                            break;
                        }
                    }
                    if (is_ds && (ctx->regs[M2A_REG_A7XX_RB_STENCIL_INFO] & 1u) != 0u &&
                        ctx->regs[M2A_REG_A7XX_RB_DEPTH_BUFFER_INFO] == 0u && buf_id == 8u) {
                        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, buf_id, 9u, 0u,
                                     M2A_REG_A7XX_RB_BLIT_INFO, ib_idx, pos,
                                     "S8_UINT stencil blit must use buffer_id=9, not 8");
                        ok = false;
                        break;
                    }
                }
                if (wr_en) {
                    if (cnt != 5u) {
                        record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op,
                                     ib_idx, pos, "CP_EVENT_WRITE7 WRITE_ENABLED requires 5 dwords");
                        ok = false;
                        break;
                    }
                    uint64_t addr = ((uint64_t)payload[2] << 32) | (uint64_t)payload[1];
                    uint32_t val[2] = { payload[3], payload[4] };
                    if (!gpu_mem_access(ctx, addr, 8u, true, val, ib_idx, pos)) {
                        ok = false;
                        break;
                    }
                }
            } else if (op == M2A_CP_MEM_WRITE) {
                if (cnt < 2u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_MEM_WRITE requires at least 2 address dwords");
                    ok = false;
                    break;
                }
                uint64_t addr = ((uint64_t)payload[1] << 32) | (uint64_t)payload[0];
                uint32_t data_cnt = cnt - 2u;
                if (data_cnt > 0u) {
                    if (!gpu_mem_access(ctx, addr, (uint64_t)data_cnt * 4u, true,
                                        (void *)&payload[2], ib_idx, pos)) {
                        ok = false;
                        break;
                    }
                }
            } else if (op == M2A_CP_LOAD_STATE6_GEOM ||
                       op == M2A_CP_LOAD_STATE6_FRAG ||
                       op == M2A_CP_LOAD_STATE6) {
                if (cnt < 3u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_LOAD_STATE6 requires at least 3 dwords");
                    ok = false;
                    break;
                }
                uint32_t state_type = (payload[0] >> 14) & 0x3u;
                uint32_t state_src = (payload[0] >> 16) & 0x3u;
                uint32_t num_unit = (payload[0] >> 22) & 0x3ffu;
                if (state_type == 1u && state_src == 0u && cnt < 3u + num_unit * 4u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_LOAD_STATE6 direct constants shorter than NUM_UNIT*4");
                    ok = false;
                    break;
                }
                if (state_src == 2u) { /* INDIRECT */
                    uint64_t ext_addr = ((uint64_t)payload[2] << 32) | (uint64_t)payload[1];
                    uint64_t ext_bytes = (state_type == 1u && num_unit > 0u)
                                             ? ((uint64_t)num_unit * 16u)
                                             : 16u;
                    if (ext_addr == 0ULL ||
                        !gpu_mem_access(ctx, ext_addr, ext_bytes, false, NULL, ib_idx, pos)) {
                        ok = false;
                        break;
                    }
                }
            } else if (op == M2A_CP_SET_DRAW_STATE) {
                if (cnt < 3u || (cnt % 3u) != 0u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_SET_DRAW_STATE requires 3*N payload dwords");
                    ok = false;
                    break;
                }
                for (uint32_t e = 0u; e < cnt; e += 3u) {
                    uint32_t shdr = payload[e];
                    uint64_t siova = ((uint64_t)payload[e + 2u] << 32) | (uint64_t)payload[e + 1u];
                    if ((shdr & (1u << 18)) != 0u) { /* DISABLE_ALL_GROUPS */
                        memset(estate->draw_states, 0, sizeof(estate->draw_states));
                        continue;
                    }
                    uint32_t gid = (shdr >> 24) & 0x1fu;
                    uint32_t sdwords = shdr & 0xffffu;
                    bool disable = (shdr & (1u << 17)) != 0u;
                    bool load_immed = (shdr & (1u << 19)) != 0u;
                    if (disable || sdwords == 0u) {
                        estate->draw_states[gid].iova = 0ULL;
                        estate->draw_states[gid].dwords = 0u;
                        estate->draw_states[gid].enabled = false;
                        estate->draw_states[gid].dirty = false;
                    } else {
                        estate->draw_states[gid].iova = siova;
                        estate->draw_states[gid].dwords = sdwords;
                        estate->draw_states[gid].enabled = true;
                        estate->draw_states[gid].dirty = true;
                        if (load_immed) {
                            if (!parse_and_exec_ib(ctx, siova, sdwords, ib_idx, depth + 1u, estate)) {
                                ok = false;
                                break;
                            }
                            estate->draw_states[gid].dirty = false;
                        }
                    }
                }
                if (!ok) {
                    break;
                }
            } else if (op == M2A_CP_DRAW_INDX_OFFSET) {
                if (cnt != 3u && cnt != 7u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_DRAW_INDX_OFFSET requires 3 or 7 payload dwords");
                    ok = false;
                    break;
                }
                for (uint32_t gid = 0u; gid < 32u; gid++) {
                    if (estate->draw_states[gid].enabled && estate->draw_states[gid].dirty) {
                        if (!parse_and_exec_ib(ctx, estate->draw_states[gid].iova,
                                               estate->draw_states[gid].dwords,
                                               ib_idx, depth + 1u, estate)) {
                            ok = false;
                            break;
                        }
                        estate->draw_states[gid].dirty = false;
                    }
                }
                if (!ok) {
                    break;
                }
                if (estate->pending_ccu_wfi) {
                    record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u,
                                 M2A_REG_A7XX_RB_CCU_CNTL, ib_idx, pos,
                                 "RB_CCU_CNTL modified without CP_WAIT_FOR_IDLE before draw");
                    ok = false;
                    break;
                }
                bool is_indexed = (cnt == 7u);
                uint32_t init_w = payload[0];
                if (estate->visibility_override == 0u && ((init_w >> 8) & 0x3u) != 1u) {
                    record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, init_w, 0u, 0u, op, ib_idx, pos,
                                 "CP_DRAW_INDX_OFFSET must set USE_VISIBILITY when visibility_override=0");
                    ok = false;
                    break;
                }
                uint32_t inst_cnt = payload[1];
                uint32_t count = payload[2];
                uint32_t first_idx = is_indexed ? payload[3] : 0u;
                uint64_t ibo_iova = is_indexed ? (((uint64_t)payload[5] << 32) | (uint64_t)payload[4]) : 0ULL;
                uint32_t isz = (init_w >> 10) & 0x3u;
                uint32_t elem_bytes = (isz == 2u) ? 4u : ((isz == 0u) ? 1u : 2u);
                if (!validate_draw_state(ctx, is_indexed, ibo_iova, elem_bytes,
                                         first_idx, count, inst_cnt, ib_idx, pos)) {
                    ok = false;
                    break;
                }
            } else if (op == M2A_CP_SET_PSEUDO_REG) {
                if ((cnt % 3u) != 0u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_SET_PSEUDO_REG requires 3*N payload dwords");
                    ok = false;
                    break;
                }
                for (uint32_t e = 0u; e < cnt; e += 3u) {
                    uint32_t reg_id = payload[e];
                    uint64_t pva = ((uint64_t)payload[e + 2u] << 32) | (uint64_t)payload[e + 1u];
                    if (reg_id == 8u) {
                        estate->vsc_draw_va = pva;
                    } else if (reg_id == 9u) {
                        estate->vsc_size_va = pva;
                    } else if (reg_id == 10u) {
                        estate->vsc_prim_va = pva;
                    }
                }
            } else if (op == M2A_CP_SET_BIN_DATA5_OFFSET) {
                if (cnt != 4u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_SET_BIN_DATA5_OFFSET requires 4 payload dwords");
                    ok = false;
                    break;
                }
                if (estate->vsc_draw_va == 0ULL || estate->vsc_size_va == 0ULL ||
                    estate->vsc_prim_va == 0ULL) {
                    record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_SET_BIN_DATA5_OFFSET without VSC pseudo registers");
                    ok = false;
                    break;
                }
                if (!gpu_mem_access(ctx, estate->vsc_draw_va + (uint64_t)payload[1], 4u,
                                    false, NULL, ib_idx, pos) ||
                    !gpu_mem_access(ctx, estate->vsc_size_va + (uint64_t)payload[2], 4u,
                                    false, NULL, ib_idx, pos) ||
                    !gpu_mem_access(ctx, estate->vsc_prim_va + (uint64_t)payload[3], 4u,
                                    false, NULL, ib_idx, pos)) {
                    ok = false;
                    break;
                }
                if (estate->bin_queued > 0u) {
                    record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, estate->bin_queued, 0u, 0u,
                                 op, ib_idx, pos,
                                 "CP_SET_BIN_DATA5_OFFSET queued before RM_BIN_END_OF_DRAWS");
                    ok = false;
                    break;
                }
                estate->bin_queued++;
            } else if (op == M2A_CP_SET_VISIBILITY_OVERRIDE) {
                if (cnt != 1u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_SET_VISIBILITY_OVERRIDE requires 1 payload dword");
                    ok = false;
                    break;
                }
                estate->visibility_override = payload[0] & 1u;
            } else if (op == M2A_CP_SET_MARKER) {
                if (cnt < 1u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_SET_MARKER requires 1 payload dword");
                    ok = false;
                    break;
                }
                if ((payload[0] & 0xfu) == FAKE_RM_BIN_END_OF_DRAWS) {
                    if (estate->bin_queued == 0u) {
                        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, 0u, 0u, 0u, op, ib_idx, pos,
                                     "RM_BIN_END_OF_DRAWS without queued bin data");
                        ok = false;
                        break;
                    }
                    estate->bin_queued--;
                }
            } else if (op == M2A_CP_INDIRECT_BUFFER) {
                if (cnt != 3u) {
                    record_fault(ctx, M2A_FAKE_FAULT_PM4_LENGTH, 0u, 0u, 0u, op, ib_idx, pos,
                                 "CP_INDIRECT_BUFFER requires 3 dwords");
                    ok = false;
                    break;
                }
                uint64_t sub_iova = ((uint64_t)payload[1] << 32) | (uint64_t)payload[0];
                uint32_t sub_dw = payload[2];
                if (!parse_and_exec_ib(ctx, sub_iova, sub_dw, ib_idx, depth + 1u, estate)) {
                    ok = false;
                    break;
                }
            }

            pos += 1u + cnt;
        } else {
            record_fault(ctx, M2A_FAKE_FAULT_PM4_HEADER, ib_iova + (uint64_t)pos * 4u,
                         4u, bytes, hdr, ib_idx, pos, "Invalid PM4 packet type (not Type-4/Type-7)");
            ok = false;
            break;
        }
    }

    if (ok && depth == 0u && estate->bin_queued != 0u) {
        record_fault(ctx, M2A_FAKE_FAULT_DRAW_STATE, estate->bin_queued, 0u, 0u,
                     M2A_CP_SET_BIN_DATA5_OFFSET, ib_idx, dwords,
                     "IB ended with queued bin data lacking RM_BIN_END_OF_DRAWS");
        ok = false;
    }

    if (ok && depth == 0u &&
        !(estate->tstate == FAKE_THREAD_BOTH ||
          (estate->tstate == FAKE_THREAD_BR && estate->concurrent_bin_disabled))) {
        record_fault(ctx, M2A_FAKE_FAULT_THREAD_STATE, ib_iova, bytes, 0u,
                     M2A_CP_THREAD_CONTROL, ib_idx, dwords,
                     "IB ended without CP_SET_THREAD_BOTH|SYNC or CP_SET_THREAD_BR|CONCURRENT_BIN_DISABLE");
        ok = false;
    }

    M2A_FREE_NULL(words);
    return ok;
}

static m2a_status_t fake_query_caps(void *vctx, struct m2a_gpu_caps *out) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx || !out) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&ctx->lock);
    *out = ctx->caps;
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static m2a_status_t fake_bo_alloc(void *vctx, uint64_t bytes, uint32_t flags, struct m2a_bo *out) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx || bytes == 0u || !out) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t aligned = 0u;
    if (!m2a_align_up_u64(bytes, ctx->caps.host_page_size, &aligned)) {
        return M2A_ERR_OVERFLOW;
    }

    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)aligned);
    if (!buf) {
        return M2A_ERR_NO_MEM;
    }

    pthread_mutex_lock(&ctx->lock);
    uint32_t slot = FAKE_MAX_BOS;
    for (uint32_t i = 0u; i < FAKE_MAX_BOS; i++) {
        if (!ctx->bos[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot >= FAKE_MAX_BOS) {
        pthread_mutex_unlock(&ctx->lock);
        M2A_FREE_NULL(buf);
        return M2A_ERR_NO_MEM;
    }

    uint64_t handle = ++ctx->next_bo_handle;
    struct fake_bo_entry *bo = &ctx->bos[slot];
    memset(bo, 0, sizeof(*bo));
    bo->in_use = true;
    bo->handle = handle;
    bo->logical_size = bytes;
    bo->alloc_size = aligned;
    bo->flags = flags;
    bo->backing = buf;
    bo->cache_dirty_for_gpu = (flags & (M2A_BO_CPU_CACHED | M2A_BO_DESC_HEAP)) != 0u;

    memset(out, 0, sizeof(*out));
    out->handle = handle;
    out->logical_size = bytes;
    out->alloc_size = aligned;
    out->flags = flags;

    /* Non-CLIENT_IOVA fallback (e.g. simulating kernel-assigned IOVA) */
    if (!(ctx->caps.cap_flags & M2A_CAP_CLIENT_IOVA)) {
        uint64_t iova = ctx->kernel_va_bump;
        ctx->kernel_va_bump += aligned + ctx->caps.host_page_size;
        bo->kernel_iova = iova;
        out->iova = iova;
        for (uint32_t m = 0u; m < FAKE_MAX_MAPPINGS; m++) {
            if (!ctx->maps[m].in_use) {
                ctx->maps[m].in_use = true;
                ctx->maps[m].bo_handle = handle;
                ctx->maps[m].bo_off = 0u;
                ctx->maps[m].iova_start = iova;
                ctx->maps[m].logical_bytes = bytes;
                ctx->maps[m].mapped_bytes = aligned;
                ctx->maps[m].prot_flags = (flags & (M2A_BO_SHADER | M2A_BO_DESC_HEAP |
                                                    M2A_BO_GPU_READ_ONLY))
                                              ? M2A_PROT_READ
                                              : (M2A_PROT_READ | M2A_PROT_WRITE);
                break;
            }
        }
    }

    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static m2a_status_t fake_bo_vma_map(void *vctx, struct m2a_bo *bo, uint64_t bo_off,
                                    uint64_t iova, uint64_t map_bytes, uint32_t prot_flags) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx || !bo || map_bytes == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    if (!m2a_addr_range_in_bounds(ctx->caps.va_start, ctx->caps.va_size, iova, map_bytes)) {
        return M2A_ERR_OUT_OF_VA;
    }

    pthread_mutex_lock(&ctx->lock);
    struct fake_bo_entry *fb = find_bo(ctx, bo->handle);
    if (!fb || !m2a_range_in_bounds(0u, fb->alloc_size, bo_off, map_bytes)) {
        pthread_mutex_unlock(&ctx->lock);
        return M2A_ERR_INVALID_ARG;
    }

    uint32_t slot = FAKE_MAX_MAPPINGS;
    for (uint32_t i = 0u; i < FAKE_MAX_MAPPINGS; i++) {
        if (!ctx->maps[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot >= FAKE_MAX_MAPPINGS) {
        pthread_mutex_unlock(&ctx->lock);
        return M2A_ERR_NO_MEM;
    }

    uint64_t logical = map_bytes;
    if (bo_off < fb->logical_size) {
        uint64_t rem = fb->logical_size - bo_off;
        if (rem < logical) {
            logical = rem;
        }
    } else {
        logical = 0u;
    }

    ctx->maps[slot].in_use = true;
    ctx->maps[slot].bo_handle = bo->handle;
    ctx->maps[slot].bo_off = bo_off;
    ctx->maps[slot].iova_start = iova;
    ctx->maps[slot].logical_bytes = logical;
    ctx->maps[slot].mapped_bytes = map_bytes;
    ctx->maps[slot].prot_flags = prot_flags;
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static void fake_bo_vma_unmap(void *vctx, struct m2a_bo *bo, uint64_t iova, uint64_t map_bytes) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx || !bo) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t i = 0u; i < FAKE_MAX_MAPPINGS; i++) {
        if (ctx->maps[i].in_use && ctx->maps[i].bo_handle == bo->handle &&
            ctx->maps[i].iova_start == iova && ctx->maps[i].mapped_bytes == map_bytes) {
            memset(&ctx->maps[i], 0, sizeof(ctx->maps[i]));
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
}

static m2a_status_t fake_bo_import_host(void *vctx, void *host_addr, uint64_t bytes,
                                        uint32_t flags, struct m2a_bo *out) {
    m2a_status_t st = fake_bo_alloc(vctx, bytes, flags | M2A_BO_HOST_IMPORTED, out);
    if (st != M2A_OK) {
        return st;
    }
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    pthread_mutex_lock(&ctx->lock);
    struct fake_bo_entry *fb = find_bo(ctx, out->handle);
    if (fb && host_addr) {
        memcpy(fb->backing, host_addr, (size_t)bytes);
        fb->host_imported = true;
        fb->cache_dirty_for_gpu = true;
    }
    pthread_mutex_unlock(&ctx->lock);
    return M2A_OK;
}

static void *fake_bo_cpu_map(void *vctx, struct m2a_bo *bo) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx || !bo) {
        return NULL;
    }
    pthread_mutex_lock(&ctx->lock);
    struct fake_bo_entry *fb = find_bo(ctx, bo->handle);
    void *ptr = fb ? fb->backing : NULL;
    pthread_mutex_unlock(&ctx->lock);
    return ptr;
}

static void fake_bo_cpu_unmap(void *vctx, struct m2a_bo *bo) {
    (void)vctx;
    (void)bo;
}

static void fake_bo_sync_cache(void *vctx, struct m2a_bo *bo,
                               uint64_t offset, uint64_t bytes, uint32_t dir) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    (void)offset;
    (void)bytes;
    if (!ctx || !bo) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    struct fake_bo_entry *fb = find_bo(ctx, bo->handle);
    if (fb) {
        if (dir & M2A_CACHE_CLEAN) {
            fb->cache_dirty_for_gpu = false;
            ctx->cache_clean_count++;
        }
        if (dir & M2A_CACHE_INVALIDATE) {
            fb->cache_dirty_for_cpu = false;
            ctx->cache_inval_count++;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
}

static void fake_bo_free(void *vctx, struct m2a_bo *bo) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx || !bo) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t i = 0u; i < FAKE_MAX_MAPPINGS; i++) {
        if (ctx->maps[i].in_use && ctx->maps[i].bo_handle == bo->handle) {
            memset(&ctx->maps[i], 0, sizeof(ctx->maps[i]));
        }
    }
    struct fake_bo_entry *fb = find_bo(ctx, bo->handle);
    if (fb) {
        M2A_FREE_NULL(fb->backing);
        memset(fb, 0, sizeof(*fb));
    }
    pthread_mutex_unlock(&ctx->lock);
}

static m2a_status_t fake_queue_create(void *vctx, uint32_t priority,
                                      uint32_t *out_qslot, uint64_t *out_qid) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    (void)priority;
    if (!ctx || !out_qslot || !out_qid) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&ctx->lock);
    for (uint32_t i = 0u; i < M2A_MAX_QUEUES; i++) {
        if (!ctx->queues[i].in_use) {
            ctx->queues[i].in_use = true;
            ctx->queues[i].qid = ++ctx->next_qid;
            ctx->queues[i].next_fence = 0u;
            ctx->queues[i].completed_fence = 0u;
            *out_qslot = i;
            *out_qid = ctx->queues[i].qid;
            pthread_mutex_unlock(&ctx->lock);
            return M2A_OK;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return M2A_ERR_NO_MEM;
}

static void fake_queue_destroy(void *vctx, uint32_t qslot, uint64_t qid) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx || qslot >= M2A_MAX_QUEUES) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    if (ctx->queues[qslot].in_use && ctx->queues[qslot].qid == qid) {
        memset(&ctx->queues[qslot], 0, sizeof(ctx->queues[qslot]));
    }
    pthread_mutex_unlock(&ctx->lock);
}

static struct fake_sync_entry *get_or_create_sync(struct fake_a750_ctx *ctx, uint64_t sync_id) {
    for (uint32_t i = 0u; i < ctx->sync_count; i++) {
        if (ctx->syncs[i].sync_id == sync_id) {
            return &ctx->syncs[i];
        }
    }
    if (ctx->sync_count >= FAKE_MAX_SYNCS) {
        return NULL;
    }
    struct fake_sync_entry *se = &ctx->syncs[ctx->sync_count++];
    se->sync_id = sync_id;
    se->value = 0u;
    return se;
}

static m2a_status_t fake_submit(void *vctx, uint64_t qid,
                                const struct m2a_ib *ibs, uint32_t ib_count,
                                const struct m2a_sync_point *waits, uint32_t wait_count,
                                const struct m2a_sync_point *signals, uint32_t signal_count,
                                uint64_t *out_fence) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return M2A_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&ctx->lock);
    struct fake_queue_state *q = NULL;
    for (uint32_t i = 0u; i < M2A_MAX_QUEUES; i++) {
        if (ctx->queues[i].in_use && ctx->queues[i].qid == qid) {
            q = &ctx->queues[i];
            break;
        }
    }
    if (!q) {
        pthread_mutex_unlock(&ctx->lock);
        return M2A_ERR_BAD_HANDLE;
    }

    for (uint32_t w = 0u; w < wait_count; w++) {
        struct fake_sync_entry *se = get_or_create_sync(ctx, waits[w].sync_id);
        if (!se || se->value < waits[w].value) {
            pthread_mutex_unlock(&ctx->lock);
            return M2A_ERR_TIMEOUT;
        }
    }

    bool ok = true;
    bool pending_wfi = false;
    bool pending_ccu_wfi = false;
    ctx->cs_bindless_dirty_mask = 0u;
    for (uint32_t i = 0u; i < ib_count; i++) {
        struct fake_exec_state estate;
        memset(&estate, 0, sizeof(estate));
        estate.tstate = FAKE_THREAD_BOTH;
        estate.concurrent_bin_disabled = true;
        estate.visibility_override = 1u;
        estate.pending_resolve_wfi = pending_wfi;
        estate.pending_ccu_wfi = pending_ccu_wfi;
        if (!parse_and_exec_ib(ctx, ibs[i].iova, ibs[i].dwords, i, 0u, &estate)) {
            ok = false;
            break;
        }
        pending_wfi = estate.pending_resolve_wfi;
        pending_ccu_wfi = estate.pending_ccu_wfi;
    }

    uint64_t fence = ++q->next_fence;
    q->completed_fence = fence;
    ctx->submit_count++;
    ctx->last_submit_ib_count = ib_count;

    if (ok) {
        for (uint32_t s = 0u; s < signal_count; s++) {
            struct fake_sync_entry *se = get_or_create_sync(ctx, signals[s].sync_id);
            if (se && signals[s].value > se->value) {
                se->value = signals[s].value;
            }
        }
    }

    if (out_fence) {
        *out_fence = fence;
    }
    pthread_mutex_unlock(&ctx->lock);
    return ok ? M2A_OK : M2A_ERR_GPU_FAULT;
}

static m2a_status_t fake_wait_fence(void *vctx, uint64_t qid, uint64_t fence, uint64_t timeout_ns) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    (void)timeout_ns;
    if (!ctx) {
        return M2A_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&ctx->lock);
    m2a_status_t st = M2A_OK;
    bool found = false;
    for (uint32_t i = 0u; i < M2A_MAX_QUEUES; i++) {
        if (ctx->queues[i].in_use && ctx->queues[i].qid == qid) {
            found = true;
            if (ctx->queues[i].completed_fence < fence) {
                st = M2A_ERR_TIMEOUT;
            }
            break;
        }
    }
    pthread_mutex_unlock(&ctx->lock);
    return found ? st : M2A_ERR_BAD_HANDLE;
}

static uint64_t fake_read_timestamp(void *vctx) {
    (void)vctx;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void fake_set_priority(void *vctx, uint32_t fg, uint32_t bg) {
    (void)vctx;
    (void)fg;
    (void)bg;
}

static void fake_send_note(void *vctx, uint32_t kind, const uint32_t *words, uint32_t count) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    (void)kind;
    (void)words;
    (void)count;
    if (!ctx) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    ctx->note_count++;
    pthread_mutex_unlock(&ctx->lock);
}

static const struct m2a_transport_ops g_fake_a750_ops = {
    .query_caps     = fake_query_caps,
    .bo_alloc       = fake_bo_alloc,
    .bo_vma_map     = fake_bo_vma_map,
    .bo_vma_unmap   = fake_bo_vma_unmap,
    .bo_import_host = fake_bo_import_host,
    .bo_cpu_map     = fake_bo_cpu_map,
    .bo_cpu_unmap   = fake_bo_cpu_unmap,
    .bo_sync_cache  = fake_bo_sync_cache,
    .bo_free        = fake_bo_free,
    .queue_create   = fake_queue_create,
    .queue_destroy  = fake_queue_destroy,
    .submit         = fake_submit,
    .wait_fence     = fake_wait_fence,
    .read_timestamp = fake_read_timestamp,
    .set_priority   = fake_set_priority,
    .send_note      = fake_send_note,
};

m2a_status_t m2a_fake_a750_create(const struct m2a_fake_a750_config *cfg,
                                  const struct m2a_transport_ops **out_ops,
                                  void **out_ctx) {
    if (!out_ops || !out_ctx) {
        return M2A_ERR_INVALID_ARG;
    }

    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)calloc(1u, sizeof(*ctx));
    if (!ctx) {
        return M2A_ERR_NO_MEM;
    }
    if (pthread_mutex_init(&ctx->lock, NULL) != 0) {
        M2A_FREE_NULL(ctx);
        return M2A_ERR_NO_MEM;
    }

    struct m2a_fake_a750_config eff = {
        .va_bits = 36u,
        .host_page_size = 0u,
        .client_iova = true,
        .io_coherent = false,
        .post_submit_note = true,
        .strict_cache_sync = true,
    };
    if (cfg) {
        eff = *cfg;
        if (eff.va_bits != 36u && eff.va_bits != 39u) {
            eff.va_bits = 36u;
        }
    }
    ctx->cfg = eff;

    long sys_pg = sysconf(_SC_PAGESIZE);
    uint32_t host_pg = eff.host_page_size
                           ? eff.host_page_size
                           : (sys_pg > 0 ? (uint32_t)sys_pg : M2A_GPU_PAGE_SIZE);

    ctx->caps.chip_id = 0x43051401u;
    ctx->caps.gpu_id = 750u;
    ctx->caps.gmem_bytes = 0x300000u; /* 3 MiB GMEM */
    ctx->caps.gmem_base = 0x01000000ULL;
    ctx->caps.va_start = 0x0010000000ULL;
    if (eff.va_bits == 39u) {
        ctx->caps.va_size = 0x7000000000ULL;
        ctx->caps.uche_trap_base = 0x7800000000ULL;
    } else {
        ctx->caps.va_size = 0x0e00000000ULL;
        ctx->caps.uche_trap_base = 0x0f00000000ULL;
    }
    ctx->caps.host_page_size = host_pg;
    ctx->caps.highest_bank_bit = 16u;
    ctx->caps.ubwc_swizzle = 0x6u;
    ctx->caps.macrotile_mode = 1u;
    ctx->caps.ubwc_version = 4u;
    ctx->caps.cap_flags = M2A_CAP_HOST_IMPORT;
    if (eff.client_iova) {
        ctx->caps.cap_flags |= M2A_CAP_CLIENT_IOVA;
    }
    if (eff.io_coherent) {
        ctx->caps.cap_flags |= M2A_CAP_IO_COHERENT;
    }
    if (eff.post_submit_note) {
        ctx->caps.cap_flags |= M2A_CAP_POST_SUBMIT_NOTE;
    }

    ctx->kernel_va_bump = ctx->caps.va_start;

    *out_ops = &g_fake_a750_ops;
    *out_ctx = ctx;
    return M2A_OK;
}

m2a_status_t m2a_fake_a840_create(const struct m2a_fake_a750_config *cfg,
                                  const struct m2a_transport_ops **out_ops,
                                  void **out_ctx) {
    m2a_status_t st = m2a_fake_a750_create(cfg, out_ops, out_ctx);
    if (st != M2A_OK) {
        return st;
    }
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)(*out_ctx);
    ctx->caps.chip_id = 0x44050A31u;            /* Adreno 840 (SM8850 Kaanapali) */
    ctx->caps.gpu_id = 840u;
    ctx->caps.gmem_bytes = 18u * 1024u * 1024u; /* 18 MiB GMEM */
    ctx->caps.ubwc_version = 5u;
    return M2A_OK;
}

void m2a_fake_a750_destroy(void *vctx) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return;
    }
    for (uint32_t i = 0u; i < FAKE_MAX_BOS; i++) {
        if (ctx->bos[i].in_use) {
            M2A_FREE_NULL(ctx->bos[i].backing);
        }
    }
    pthread_mutex_destroy(&ctx->lock);
    M2A_FREE_NULL(ctx);
}

bool m2a_fake_a750_last_fault(void *vctx, struct m2a_fake_fault_info *out) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return false;
    }
    pthread_mutex_lock(&ctx->lock);
    bool had = ctx->has_fault;
    if (had && out) {
        *out = ctx->last_fault;
    }
    pthread_mutex_unlock(&ctx->lock);
    return had;
}

void m2a_fake_a750_clear_fault(void *vctx) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    ctx->has_fault = false;
    memset(&ctx->last_fault, 0, sizeof(ctx->last_fault));
    pthread_mutex_unlock(&ctx->lock);
}

uint64_t m2a_fake_a750_submit_count(void *vctx) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    pthread_mutex_lock(&ctx->lock);
    uint64_t v = ctx->submit_count;
    pthread_mutex_unlock(&ctx->lock);
    return v;
}

uint32_t m2a_fake_a750_last_submit_ib_count(void *vctx) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    pthread_mutex_lock(&ctx->lock);
    uint32_t v = ctx->last_submit_ib_count;
    pthread_mutex_unlock(&ctx->lock);
    return v;
}

uint64_t m2a_fake_a750_note_count(void *vctx) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    pthread_mutex_lock(&ctx->lock);
    uint64_t v = ctx->note_count;
    pthread_mutex_unlock(&ctx->lock);
    return v;
}

uint64_t m2a_fake_a750_cache_clean_count(void *vctx) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    pthread_mutex_lock(&ctx->lock);
    uint64_t v = ctx->cache_clean_count;
    pthread_mutex_unlock(&ctx->lock);
    return v;
}

uint64_t m2a_fake_a750_cache_inval_count(void *vctx) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx) {
        return 0u;
    }
    pthread_mutex_lock(&ctx->lock);
    uint64_t v = ctx->cache_inval_count;
    pthread_mutex_unlock(&ctx->lock);
    return v;
}

uint64_t m2a_fake_a750_read_reg(void *vctx, uint32_t reg_offset) {
    struct fake_a750_ctx *ctx = (struct fake_a750_ctx *)vctx;
    if (!ctx || reg_offset >= FAKE_REG_FILE_SZ) {
        return 0u;
    }
    pthread_mutex_lock(&ctx->lock);
    uint64_t v = ctx->regs[reg_offset];
    pthread_mutex_unlock(&ctx->lock);
    return v;
}
