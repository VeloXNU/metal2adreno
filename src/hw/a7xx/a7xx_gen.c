/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 7 (A7xx / A750) generation-specific caps & HW encoders. */
#include "hw/adreno/adreno_gen.h"
#include "hw/adreno/adreno_gmem.h"
#include "hw/adreno/adreno_pm4.h"
#include "hw/adreno/adreno_pipeline.h"

#include <string.h>

enum {
    A7XX_GEN_FMT_8_UINT           = 0x05u,
    A7XX_GEN_FMT_16_UINT          = 0x18u,
    A7XX_GEN_FMT_32_UINT          = 0x4bu,
    A7XX_GEN_FMT_32_32_UINT       = 0x68u,
    A7XX_GEN_FMT_32_32_32_32_UINT = 0x83u,
    A7XX_GEN_TEX_TYPE_BUFFER      = 4u,
};

static uint32_t a7xx_gen_encode_set_marker(uint32_t mode_flags) {
    return mode_flags & 0x1fu;
}

static uint32_t a7xx_gen_encode_vsc_bin_size(uint32_t bin_w, uint32_t bin_h) {
    return ((bin_w >> 5) & 0x3fu) | (((bin_h >> 4) & 0x7fu) << 8);
}

static void a7xx_gen_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    if (!cs || !m2a_cs_reserve(cs, 12u)) {
        return;
    }
    /* Configure pipelined Sysmem CCU partition inside GMEM (depth@0, color@half_gmem).
     * On A7XX, RB_CCU_CNTL2 is pipelined and needs only CCU clean/inval events (no WFI). */
    uint32_t gmem_sz = (chip && chip->gmem_bytes) ? chip->gmem_bytes : M2A_A750_GMEM_TOTAL_BYTES;
    uint32_t color_off = (gmem_sz >= M2A_A750_GMEM_TOTAL_BYTES) ? 0x180000u : (gmem_sz / 2u);
    uint32_t color_off_12 = (color_off >> 12) & 0x1ffu;
    uint32_t color_off_hi = (color_off >> 21) & 0x1u;
    uint32_t ccu_cntl2 = (color_off_hi << 2) | (color_off_12 << 23);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_RB_CCU_CNTL2, ccu_cntl2);

    if (gmem_sz >= M2A_A750_GMEM_TOTAL_BYTES) {
        m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_VPC_ATTR_BUF_SIZE_GMEM, 0x20000u);
        m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_VPC_ATTR_BUF_BASE_GMEM, 0x1e0000u);
        m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_PC_ATTR_BUF_SIZE_GMEM, 0x20000u);
    }
}

static void a7xx_gen_emit_gmem_ccu_cntl(struct m2a_cs *cs, const struct a7xx_gmem_config *cfg) {
    if (!cs || !cfg) {
        return;
    }
    uint32_t color_off = cfg->ccu_color_offset;
    uint32_t color_off_hi = (color_off >> 21) & 0x1u;
    uint32_t color_off_12 = (color_off >> 12) & 0x1ffu;
    uint32_t ccu_cntl2 = (color_off_hi << 2) |
                         (3u << 21) | /* COLOR_CACHE_SIZE = EIGHTH */
                         (color_off_12 << 23);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_RB_CCU_CNTL2, ccu_cntl2);

    if (cfg->vpc_attr_size_per_ccu > 0u) {
        m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_VPC_ATTR_BUF_SIZE_GMEM, cfg->vpc_attr_size_per_ccu);
        m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_VPC_ATTR_BUF_BASE_GMEM, cfg->vpc_attr_base);
        m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_PC_ATTR_BUF_SIZE_GMEM, cfg->vpc_attr_size_per_ccu);
    }
}

static void a7xx_gen_compute_gmem_budget(uint32_t total_gmem, uint32_t num_ccu,
                                         uint32_t *out_vpc_per_ccu, uint32_t *out_vpc_base,
                                         uint32_t *out_ccu_offset, uint32_t *out_usable) {
    uint32_t vpc_per_ccu = M2A_A750_VPC_ATTR_SIZE_PER_CCU;
    uint32_t vpc_total = vpc_per_ccu * num_ccu;
    uint32_t color_cache = (num_ccu * 65536u) / 8u; /* CCU_CACHE_SIZE_EIGHTH */
    uint32_t vpc_base = total_gmem;
    uint32_t ccu_offset = total_gmem;
    if (total_gmem > vpc_total + color_cache + 24576u) {
        vpc_base = total_gmem - vpc_total;
        ccu_offset = vpc_base - color_cache;
    } else {
        vpc_per_ccu = 0u;
        ccu_offset = (total_gmem / 4096u) * 4096u;
    }
    *out_vpc_per_ccu = vpc_per_ccu;
    *out_vpc_base = vpc_base;
    *out_ccu_offset = ccu_offset;
    *out_usable = ccu_offset;
}

static void a7xx_gen_emit_bin_control(struct m2a_cs *cs, uint32_t bin_w, uint32_t bin_h,
                                      bool binning_pass) {
    uint32_t bw = ((bin_w >> 5) & 0x3fu);
    uint32_t bh = (((bin_h >> 4) & 0x7fu) << 8);
    uint32_t rmode = binning_pass ? (1u << 18) : 0u;
    uint32_t bin_cntl = bw | bh | rmode | (1u << 21); /* FORCE_LRZ_WRITE_DIS */
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_GRAS_BIN_CONTROL, bin_cntl);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_RB_BIN_CONTROL, bin_cntl);
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_RB_BIN_CONTROL2, bw | bh);
}

static void a7xx_gen_emit_rb_z_clamp(struct m2a_cs *cs, uint32_t zmin, uint32_t zmax) {
    m2a_cs_pkt4_raw(cs, M2A_REG_A7XX_RB_Z_CLAMP_MIN, 2u);
    m2a_cs_emit(cs, zmin);
    m2a_cs_emit(cs, zmax);
}

static void a7xx_gen_emit_rp_inval_all(struct m2a_cs *cs) {
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD,
                           0x3fu | (1u << 6) | (1u << 7) | (0xffu << 9) | (0xffu << 17));
}

static void a7xx_gen_emit_cs_inval_state(struct m2a_cs *cs) {
    uint32_t inval_cmd = (1u << 5) | /* CS_STATE */
                         (1u << 6);  /* CS_IBO */
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, inval_cmd);
}

static void a7xx_gen_emit_inval_tpl1_bindless(struct m2a_cs *cs) {
    if (m2a_cs_reserve(cs, 2u)) {
        uint32_t inv_bindless = (0xffu << 9) | (0xffu << 17);
        m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, inv_bindless);
    }
}

static void a7xx_gen_emit_cs_bindless_inval(struct m2a_cs *cs, uint32_t active_sets) {
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD,
                           (active_sets & 0xffu) << 9);
}

static void a7xx_gen_emit_gfx_bindless_inval(struct m2a_cs *cs) {
    if (m2a_cs_reserve(cs, 2u)) {
        m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, (0xffu << 17));
    }
}

static m2a_status_t a7xx_gen_emit_cso_blob(struct m2a_cs *cs, const uint32_t *blob, uint32_t dwords) {
    if (!m2a_cs_reserve(cs, dwords)) {
        return M2A_ERR_NO_MEM;
    }
    memcpy(cs->cur, blob, (size_t)dwords * sizeof(uint32_t));
    cs->cur += dwords;
    return M2A_OK;
}

static uint32_t a7xx_ibo_buf_fmt(uint32_t elem_bytes, uint32_t *out_stride) {
    uint32_t stride = elem_bytes;
    uint32_t fmt = A7XX_GEN_FMT_32_UINT;
    if (stride == 16u) {
        fmt = A7XX_GEN_FMT_32_32_32_32_UINT;
    } else if (stride == 8u) {
        fmt = A7XX_GEN_FMT_32_32_UINT;
    } else if (stride == 2u) {
        fmt = A7XX_GEN_FMT_16_UINT;
    } else if (stride == 1u) {
        fmt = A7XX_GEN_FMT_8_UINT;
    } else {
        stride = 4u;
        fmt = A7XX_GEN_FMT_32_UINT;
    }
    *out_stride = stride;
    return fmt;
}

void a7xx_pack_ibo_buf_desc64(uint32_t out_dwords[16], uint64_t iova,
                              uint64_t size_bytes, uint32_t elem_bytes) {
    if (!out_dwords) {
        return;
    }
    memset(out_dwords, 0, 16u * sizeof(uint32_t));

    uint32_t stride = 4u;
    uint32_t fmt = a7xx_ibo_buf_fmt(elem_bytes, &stride);
    uint64_t base = iova & ~0x3fULL;
    uint32_t texel_offset = (uint32_t)((iova & 0x3fULL) / stride);
    uint64_t elements = (size_bytes + (uint64_t)stride - 1ULL) / (uint64_t)stride;
    if (elements > 0x3fffffffULL) {
        elements = 0x3fffffffULL;
    }
    uint32_t width = (uint32_t)(elements & 0x7fffULL);
    uint32_t height = (uint32_t)((elements >> 15) & 0x7fffULL);

    /* FMT6_*_UINT buffer views are 1-channel; Turnip leaves all swizzles at 0 (X) for isam.v. */
    out_dwords[0] = (fmt << 22);
    out_dwords[1] = width | (height << 15);
    out_dwords[2] = (1u << 4) | ((texel_offset & 0x3fu) << 16) |
                    ((uint32_t)A7XX_GEN_TEX_TYPE_BUFFER << 29);
    out_dwords[4] = (uint32_t)(base & 0xffffffffULL);
    out_dwords[5] = (uint32_t)((base >> 32) & 0x1ffffULL);
}

static void a7xx_gen_pack_tex_memobj(uint32_t out_dwords[16],
                                     const struct adreno_tex_pack_params *p) {
    memset(out_dwords, 0, 16u * sizeof(uint32_t));
    out_dwords[0] = (p->tile_mode & 0x3u) |
                    (p->is_srgb ? (1u << 2) : 0u) |
                    ((p->swiz[0] & 0x7u) << 4) |
                    ((p->swiz[1] & 0x7u) << 7) |
                    ((p->swiz[2] & 0x7u) << 10) |
                    ((p->swiz[3] & 0x7u) << 13) |
                    ((p->mip_lvls_enc & 0xfu) << 16) |
                    ((p->samples_log2 & 0x3u) << 20) |
                    ((p->hw_fmt & 0xffu) << 22) |
                    ((p->eff_swap & 0x3u) << 30);

    out_dwords[1] = (p->width & 0x7fffu) |
                    ((p->height & 0x7fffu) << 15) |
                    (p->is_mutable ? (1u << 31) : 0u);

    out_dwords[2] = (p->pitchalign_val & 0xfu) |
                    ((p->pitch & 0x3fffffu) << 7) |
                    ((p->hw_type & 0x7u) << 29);

    uint32_t array_pitch_4k = (uint32_t)((p->layer_size >> 12) & 0x7fffffULL);
    out_dwords[3] = array_pitch_4k |
                    (p->tile_all ? (1u << 27) : 0u) |
                    (p->has_ubwc ? (1u << 28) : 0u);
    if (p->is_3d) {
        uint32_t min_ls = (p->min_level_size0 >> 12) & 0xfu;
        out_dwords[3] |= (min_ls << 23);
    }

    out_dwords[4] = (uint32_t)(p->base_addr & 0xffffffffULL);
    out_dwords[5] = (uint32_t)((p->base_addr >> 32) & 0x1ffffULL) |
                    ((p->depth & 0x1fffu) << 17);

    if (!p->is_storage) {
        float clamp = p->lod_clamp;
        if (clamp < 0.0f) clamp = 0.0f;
        if (clamp > 15.996f) clamp = 15.996f;
        out_dwords[6] = ((uint32_t)(clamp * 256.0f)) & 0xfffu;
    }

    if (p->has_ubwc) {
        out_dwords[7] = (uint32_t)(p->ubwc_addr & 0xffffffffULL);
        out_dwords[8] = (uint32_t)((p->ubwc_addr >> 32) & 0x1ffffULL);
        out_dwords[9] = (uint32_t)((p->ubwc_layer_size >> 4) & 0x1ffffULL);
        out_dwords[10] = ((p->ubwc_pitch >> 6) & 0x7fu) |
                         ((p->ubwc_logw & 0xfu) << 8) |
                         ((p->ubwc_logh & 0xfu) << 12);
    }
}

static void a7xx_gen_pack_tex_samp16(uint32_t out_dwords[4],
                                     const struct adreno_samp_pack_params *s) {
    bool miplinear = (s->mip_filter == 2u); /* A7XX_MIPFILTER_LINEAR */
    out_dwords[0] = (miplinear ? 1u : 0u) |
                    ((s->mag_filter & 0x3u) << 1) |
                    ((s->min_filter & 0x3u) << 3) |
                    ((s->wrap_s & 0x7u) << 5) |
                    ((s->wrap_t & 0x7u) << 8) |
                    ((s->wrap_r & 0x7u) << 11) |
                    ((s->aniso & 0x7u) << 14) |
                    (((uint32_t)s->bias_fx & 0x1fffu) << 19);

    out_dwords[1] = (s->compare_enable ? ((s->compare_op & 0x7u) << 1) : 0u) |
                    (s->unnormalized_coords ? (1u << 5) : 0u) |
                    (s->max_lod << 8) |
                    (s->min_lod << 20);

    out_dwords[2] = (s->border_color_idx << 7);
    out_dwords[3] = 0u;
}

static void a7xx_gen_encode_a2d_unaligned_src(uint64_t src_va, uint32_t cpp,
                                              uint32_t tex_type_img_buf,
                                              uint64_t *out_aligned_va,
                                              uint32_t *out_src_cntl,
                                              uint32_t *out_x_off) {
    uint32_t off_texels = (uint32_t)((src_va & 0x3fULL) / cpp);
    *out_aligned_va = src_va & ~0x3fULL;
    *out_src_cntl = ((off_texels & 0x3fu) << 16) |
                    ((tex_type_img_buf & 0x7u) << 29);
    if (out_x_off) {
        *out_x_off = 0u;
    }
}

static const struct adreno_gen_ops g_a7xx_gen_ops = {
    .caps = {
        .gen                         = M2A_GEN_7XX,
        .max_gmem_bytes              = M2A_A750_GMEM_TOTAL_BYTES,
        .tile_max_w                  = M2A_A750_TILE_MAX_W,
        .tile_max_h                  = M2A_A750_TILE_MAX_H,
        .sp_tp_mode_cntl             = 0xa2u,
        .max_fs_prefetch             = 4u,
        .gras_sc_cntl_overlap_base   = 2u,
        .force_split_auto_binning    = true,
        .has_auto_hw_binning         = true,
        .has_gmem_overlap            = true,
        .has_ubwc                    = true,
        .gmem_tile2_uses_base_iova   = true,
        .need_wfi_after_gmem_ccu_clean = false,
        .has_sp_float_cntl           = true,
        .has_bicubic_weights_in_rp   = true,
        .has_rb_88f0_8e09            = true,
        .has_rb_8e06                 = true,
        .has_sp_tp_sample_config     = true,
        .has_gpu750_vpc_magic        = true,
        .force_thread128_compute     = false,
        .implicit_fragface_ij_linear = false,
        .gras_cntl_fragface_bits     = false,
    },
    .remap_reg                 = NULL,
    .encode_set_marker         = a7xx_gen_encode_set_marker,
    .encode_vsc_bin_size       = a7xx_gen_encode_vsc_bin_size,
    .emit_sysmem_ccu_cntl      = a7xx_gen_emit_sysmem_ccu_cntl,
    .emit_gmem_ccu_cntl        = a7xx_gen_emit_gmem_ccu_cntl,
    .compute_gmem_budget       = a7xx_gen_compute_gmem_budget,
    .emit_bin_control          = a7xx_gen_emit_bin_control,
    .emit_rb_z_clamp           = a7xx_gen_emit_rb_z_clamp,
    .emit_rp_inval_all         = a7xx_gen_emit_rp_inval_all,
    .emit_cs_inval_state       = a7xx_gen_emit_cs_inval_state,
    .emit_inval_tpl1_bindless  = a7xx_gen_emit_inval_tpl1_bindless,
    .emit_cs_bindless_inval    = a7xx_gen_emit_cs_bindless_inval,
    .emit_gfx_bindless_inval   = a7xx_gen_emit_gfx_bindless_inval,
    .emit_cso_blob             = a7xx_gen_emit_cso_blob,
    .pack_ibo_buf_desc64       = a7xx_pack_ibo_buf_desc64,
    .pack_tex_memobj           = a7xx_gen_pack_tex_memobj,
    .pack_tex_samp16           = a7xx_gen_pack_tex_samp16,
    .encode_a2d_unaligned_src  = a7xx_gen_encode_a2d_unaligned_src,
};

const struct adreno_gen_ops *m2a_a7xx_gen_ops(void) {
    return &g_a7xx_gen_ops;
}

void a7xx_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    a7xx_gen_emit_sysmem_ccu_cntl(cs, chip);
}
