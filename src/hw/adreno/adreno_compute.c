#include "hw/adreno/adreno_bindless.h"

#include <stdlib.h>
#include <string.h>

enum {
    M2A_A7XX_THREAD64  = 0u,
    M2A_A7XX_THREAD128 = 1u,
};

static uint32_t encode_const_ram_mode(uint32_t constlen_vec4) {
    if (constlen_vec4 > 256u) {
        return 3u; /* 512 */
    }
    if (constlen_vec4 > 192u) {
        return 2u; /* 256 */
    }
    if (constlen_vec4 > 128u) {
        return 1u; /* 192 */
    }
    return 0u; /* 128 */
}

static uint32_t encode_shared_size(uint32_t shared_bytes) {
    if (shared_bytes <= 1024u) {
        return 1u;
    }
    uint32_t kb = (shared_bytes - 1u) / 1024u;
    return kb > 31u ? 31u : (kb == 0u ? 1u : kb);
}

static uint32_t compute_tile_height(uint32_t local_y) {
    if ((local_y % 8u) == 0u) {
        return 3u;
    }
    if ((local_y % 4u) == 0u) {
        return 5u;
    }
    if ((local_y % 2u) == 0u) {
        return 9u;
    }
    return 17u;
}

static void emit_compute_packets(struct m2a_cs *cs,
                                 struct m2a_flush_state *flush_st,
                                 const struct m2a_compute_dispatch *disp,
                                 const uint64_t set_iova[M2A_A7XX_MAX_BINDLESS_SETS],
                                 uint32_t active_sets,
                                 uint64_t border_color_iova) {
    uint64_t shader_iova = disp->shader_bo->iova + disp->shader_offset;
    uint32_t lx = disp->local_size[0] ? disp->local_size[0] : 1u;
    uint32_t ly = disp->local_size[1] ? disp->local_size[1] : 1u;
    uint32_t lz = disp->local_size[2] ? disp->local_size[2] : 1u;
    uint32_t gx = disp->workgroups[0] ? disp->workgroups[0] : 1u;
    uint32_t gy = disp->workgroups[1] ? disp->workgroups[1] : 1u;
    uint32_t gz = disp->workgroups[2] ? disp->workgroups[2] : 1u;

    uint32_t full_regs = disp->full_regs ? disp->full_regs : 1u;
    uint32_t half_regs = disp->half_regs;
    /* Turnip tu_shader.cc:2309 / tu_cmd_buffer.cc:10236: A8xx (supports_double_threadsize=False)
     * always programs THREAD128 in SP_CS_CNTL_0, SP_CS_WGE_CNTL, and SP_CS_WIE_CNTL_1. */
    const struct adreno_gen_ops *gen = adreno_cs_gen(cs);
    uint32_t thrsz = (gen->caps.force_thread128_compute || disp->double_threadsize)
                         ? M2A_A7XX_THREAD128
                         : M2A_A7XX_THREAD64;
    uint32_t instrlen = (disp->shader_bytes + 127u) / 128u;
    if (instrlen == 0u) {
        instrlen = 1u;
    }
    uint32_t constlen_vec4 = disp->constlen_vec4;
    uint32_t const_quads = (constlen_vec4 + 3u) / 4u;

    /* Ensure prior deferred render/blit writes are drained before compute dispatch and
     * clear pending_resolve_wfi before CP_THREAD_CONTROL. */
    if (flush_st && (flush_st->pending_flush_bits | flush_st->hazard_write_union) != 0u) {
        uint32_t pre = m2a_flush_collect_cb_end(flush_st) | M2A_INVAL_UCHE |
                       M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;
        a7xx_hw_emit_flush(cs, flush_st, pre);
    } else if (flush_st && flush_st->gpu_busy_no_wfi) {
        a7xx_emit_wait_for_idle(cs);
        flush_st->gpu_busy_no_wfi = false;
    }

    /* Park BV before compute timestamps/marker/dispatch so BV and BR never race. */
    a7xx_emit_thread_control_ex(cs, M2A_CP_SET_THREAD_BR, false, true);

    if (disp->timestamp_bo) {
        uint64_t ts_iova = disp->timestamp_bo->iova + disp->timestamp_offset;
        a7xx_emit_wait_for_idle(cs);
        if (flush_st) {
            flush_st->gpu_busy_no_wfi = false;
        }
        a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, ts_iova);
    }

    a7xx_emit_set_marker(cs, M2A_A7XX_RM_COMPUTE);

    gen->emit_cs_inval_state(cs);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_MODE_CONTROL, 0x5u);
    if (border_color_iova != 0ULL) {
        a7xx_hw_emit_border_color_base(cs, border_color_iova);
    }

    uint32_t non_bindless_tex = disp->uses_bindless_tex ? 0u : disp->num_samp;
    uint32_t non_bindless_samp = disp->uses_bindless_samp ? 0u : disp->num_samp;
    uint32_t non_bindless_ibo = disp->uses_bindless_ibo ? 0u : disp->num_ibo;
    uint32_t sp_cs_cfg = (1u << 8) | /* ENABLED */
                         (disp->uses_bindless_tex ? (1u << 0) : 0u) |
                         (disp->uses_bindless_samp ? (1u << 1) : 0u) |
                         (disp->uses_bindless_ibo ? (1u << 2) : 0u) |
                         (disp->uses_bindless_ubo ? (1u << 3) : 0u) |
                         ((non_bindless_tex & 0xffu) << 9) |
                         ((non_bindless_samp & 0x1fu) << 17) |
                         ((non_bindless_ibo & 0x7fu) << 22);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_CONFIG, sp_cs_cfg);

    uint32_t cs_cntl = (const_quads & 0xffu) | (1u << 8);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_CS_CNTL, cs_cntl);

    uint32_t ctrl_reg0 = ((half_regs & 0x3fu) << 1) |
                         ((full_regs & 0x3fu) << 7) |
                         ((disp->branchstack & 0x3fu) << 14) |
                         ((thrsz & 1u) << 20) |
                         (disp->early_preamble ? (1u << 23) : 0u) |
                         (disp->merged_regs ? (1u << 31) : 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_CTRL_REG0, ctrl_reg0);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_INSTRLEN, instrlen);

    bool has_pvt = (disp->pvtmem_bytes > 0u && disp->pvtmem_bo != NULL);
    uint32_t pvt_param = has_pvt ? ((disp->pvtmem_per_fiber >> 9) & 0xffu) : 0u;
    uint32_t pvt_wave = (has_pvt && disp->pvtmem_per_wave) ? (1u << 31) : 0u;
    uint32_t pvt_sz = has_pvt ? (((disp->pvtmem_per_sp >> 12) & 0x3ffffu) | pvt_wave) : 0u;
    uint32_t pvt_stk = has_pvt ? ((disp->pvtmem_per_sp >> 11) & 0x7ffffu) : 0u;

    m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_CS_OBJ_FIRST_EXEC_OFFSET, 7u);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit64(cs, shader_iova);
    m2a_cs_emit(cs, pvt_param);
    m2a_cs_emit64(cs, has_pvt ? disp->pvtmem_bo->iova : 0ULL);
    m2a_cs_emit(cs, pvt_sz);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_PVT_MEM_HW_STACK_OFFSET, pvt_stk);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_VGPR_CONFIG, 0u);

    if (disp->has_consts_ubo && disp->constant_data_size > 0u) {
        uint32_t desc[16];
        a7xx_pack_ubo_desc64(desc, shader_iova + disp->constant_data_offset, disp->constant_data_size);
        a7xx_emit_load_state6_direct(cs, M2A_CP_LOAD_STATE6_FRAG, disp->consts_ubo_slot,
                                     M2A_A7XX_ST_UBO, M2A_A7XX_SB_CS_SHADER, 1u, desc, 2u);
    }
    if (disp->has_driver_params_ubo && disp->driver_params_bo && disp->driver_params_ubo_size > 0u) {
        uint32_t desc[16];
        a7xx_pack_ubo_desc64(desc, disp->driver_params_bo->iova + disp->driver_params_offset, 64ULL);
        a7xx_emit_load_state6_direct(cs, M2A_CP_LOAD_STATE6_FRAG, disp->driver_params_ubo_slot,
                                     M2A_A7XX_ST_UBO, M2A_A7XX_SB_CS_SHADER, 1u, desc, 2u);
    } else if (disp->driver_params_dwords && disp->driver_params_dword_count > 0u) {
        uint32_t cnt = disp->driver_params_dword_count > 16u ? 16u : disp->driver_params_dword_count;
        uint32_t padded = (cnt + 3u) & ~3u;
        uint32_t units = padded / 4u;
        uint32_t tmp[16];
        memset(tmp, 0, sizeof(tmp));
        memcpy(tmp, disp->driver_params_dwords, cnt * sizeof(uint32_t));
        a7xx_emit_load_state6_direct(cs, M2A_CP_LOAD_STATE6_FRAG,
                                     disp->driver_params_dst_vec4,
                                     M2A_A7XX_ST_CONSTANTS,
                                     M2A_A7XX_SB_CS_SHADER,
                                     units, tmp, padded);
    }

    if (disp->const_dwords && disp->const_dword_count > 0u) {
        uint32_t padded = (disp->const_dword_count + 3u) & ~3u;
        uint32_t units = padded / 4u;
        uint32_t *tmp = (uint32_t *)calloc(padded, sizeof(uint32_t));
        if (tmp) {
            memcpy(tmp, disp->const_dwords, disp->const_dword_count * sizeof(uint32_t));
            a7xx_emit_load_state6_direct(cs, M2A_CP_LOAD_STATE6_FRAG,
                                         disp->const_dst_vec4,
                                         M2A_A7XX_ST_CONSTANTS,
                                         M2A_A7XX_SB_CS_SHADER,
                                         units, tmp, padded);
            free(tmp);
        }
    }

    uint32_t ctrl_reg1 = (encode_shared_size(disp->shared_bytes) & 0x1fu) |
                         ((encode_const_ram_mode(constlen_vec4) & 0x3u) << 5);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_CTRL_REG1, ctrl_reg1);

    uint32_t tile_h = compute_tile_height(ly);
    uint32_t cs_cntl_1 = ((uint32_t)disp->linear_local_id_regid & 0xffu) |
                         ((thrsz & 1u) << 9) |
                         (1u << 11) | /* WORKGROUPRASTORDERZFIRSTEN */
                         (4u << 20) | /* WGTILEWIDTH */
                         ((tile_h & 0x3fu) << 26);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_CS_CNTL_1, cs_cntl_1);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_FS_CNTL_0, 0u);

    uint32_t sp_cntl_0 = ((uint32_t)disp->workgroup_id_regid & 0xffu) |
                         (((uint32_t)disp->workgroup_size_regid & 0xffu) << 8) |
                         (((uint32_t)disp->workgroup_offset_regid & 0xffu) << 16) |
                         (((uint32_t)disp->local_id_regid & 0xffu) << 24);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_CNTL_0, sp_cntl_0);

    uint32_t rast_order = disp->force_linear_dispatch ? 0u : 1u;
    uint32_t sp_cntl_1 = ((uint32_t)disp->linear_local_id_regid & 0xffu) |
                         ((thrsz & 1u) << 8) |
                         (rast_order << 15);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_CNTL_1, sp_cntl_1);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_CS_UNKNOWN_A9BE, 0u);

    a7xx_emit_cs_bindless_bases(cs, set_iova, active_sets);
    if (active_sets != 0u) {
        gen->emit_cs_bindless_inval(cs, active_sets);
    }

    uint32_t nd0 = 3u |
                   (((lx - 1u) & 0x3ffu) << 2) |
                   (((ly - 1u) & 0x3ffu) << 12) |
                   (((lz - 1u) & 0x3ffu) << 22);
    m2a_cs_pkt4(cs, M2A_REG_A7XX_HLSQ_CS_NDRANGE_0, 7u);
    m2a_cs_emit(cs, nd0);
    m2a_cs_emit(cs, lx * gx);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, ly * gy);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, lz * gz);
    m2a_cs_emit(cs, 0u);

    uint32_t last_ls = (((lx - 1u) & 0x3ffu) << 2) |
                       (((ly - 1u) & 0x3ffu) << 12) |
                       (((lz - 1u) & 0x3ffu) << 22);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_CS_LAST_LOCAL_SIZE, last_ls);

    a7xx_emit_exec_cs(cs, gx, gy, gz);

    uint32_t end_flush = M2A_FLUSH_UCHE | M2A_INVAL_UCHE | M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;
    a7xx_hw_emit_flush(cs, flush_st, end_flush);
    if (flush_st) {
        flush_st->rp_static_emitted = false;
        flush_st->sysmem_regs_valid = false;
        flush_st->mrt_state_valid = false;
        flush_st->lrz_clean = false;
        flush_st->last_msaa_samples = 0u;
    }

    if (disp->timestamp_bo) {
        uint64_t ts_iova = disp->timestamp_bo->iova + disp->timestamp_offset + 8ULL;
        a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, ts_iova);
        a7xx_emit_wait_mem_writes(cs);
        a7xx_emit_wait_for_idle(cs);
    }
}

void a7xx_hw_emit_compute(struct m2a_cmdbuf *cb, const struct m2a_compute_dispatch *disp) {
    if (!disp || !disp->shader_bo || disp->shader_bytes == 0u) {
        return;
    }

    uint64_t shader_iova = disp->shader_bo->iova + disp->shader_offset;
    if ((shader_iova & 0x7fULL) != 0ULL) {
        return;
    }

    struct m2a_device *dev = cb ? m2a_cmdbuf_device(cb) : NULL;
    const struct m2a_chip_info *chip = disp->chip ? disp->chip
                                                  : (dev ? m2a_device_chip_info(dev) : NULL);
    (void)chip;

    if (cb) {
        if (m2a_cmdbuf_attach_bo(cb, disp->shader_bo) != M2A_OK) {
            return;
        }
        if (disp->driver_params_bo && m2a_cmdbuf_attach_bo(cb, disp->driver_params_bo) != M2A_OK) {
            return;
        }
        if (disp->pvtmem_bo && m2a_cmdbuf_attach_bo(cb, disp->pvtmem_bo) != M2A_OK) {
            return;
        }
        if (disp->timestamp_bo && m2a_cmdbuf_attach_bo(cb, disp->timestamp_bo) != M2A_OK) {
            return;
        }
    }

    uint64_t set_iova[M2A_A7XX_MAX_BINDLESS_SETS];
    uint32_t active_sets = 0u;
    if (a7xx_bindless_prepare_compute(cb, dev, disp, set_iova, &active_sets) != M2A_OK) {
        return;
    }

    struct m2a_flush_state local_flush;
    struct m2a_flush_state *flush_st = cb ? m2a_cmdbuf_flush_state(cb) : NULL;
    if (!flush_st) {
        m2a_flush_state_init(&local_flush, NULL);
        flush_st = &local_flush;
    }

    struct m2a_bo *bc_bo = dev ? m2a_device_border_color_bo(dev) : NULL;
    uint64_t bc_iova = 0ULL;
    if (bc_bo) {
        if (cb && m2a_cmdbuf_attach_bo(cb, bc_bo) != M2A_OK) {
            return;
        }
        bc_iova = bc_bo->iova;
    }

    if (disp->cs) {
        emit_compute_packets(disp->cs, flush_st, disp, set_iova, active_sets, bc_iova);
        return;
    }

    if (!cb || !dev) {
        return;
    }

    struct m2a_bo *cs_bo = NULL;
    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) != M2A_OK) {
        return;
    }

    struct m2a_cs local_cs;
    if (m2a_cs_init(&local_cs, cs_bo) != M2A_OK) {
        m2a_bo_release(cs_bo);
        return;
    }
    if (!m2a_cs_reserve(&local_cs, 160u + disp->const_dword_count + disp->driver_params_dword_count + 8u)) {
        m2a_bo_release(cs_bo);
        return;
    }
    emit_compute_packets(&local_cs, flush_st, disp, set_iova, active_sets, bc_iova);
    if (m2a_cs_dwords(&local_cs) > 0u) {
        m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&local_cs) * 4ULL,
                          M2A_CACHE_CLEAN);
        (void)m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&local_cs));
    }
    m2a_bo_release(cs_bo);
}
