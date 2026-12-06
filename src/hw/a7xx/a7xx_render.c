#include "hw/a7xx/a7xx_render.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define A7XX_VSC_PAD              0x40u
#define A7XX_VSC_PRIM_STRM_PITCH  (0x10000u + A7XX_VSC_PAD)
#define A7XX_VSC_DRAW_STRM_PITCH  (0x4000u + A7XX_VSC_PAD)

static uint32_t render_align_up(uint32_t val, uint32_t align) {
    return ((val + align - 1u) / align) * align;
}

static uint32_t attach_pitch(const struct a7xx_tex_layout *layout, uint32_t mip,
                             uint32_t explicit_pitch, enum a7xx_pixel_format fmt,
                             uint32_t width) {
    if (layout) {
        return a7xx_tex_mip_pitch(layout, mip);
    }
    if (explicit_pitch > 0u) {
        return explicit_pitch;
    }
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    uint32_t raw = width * (uint32_t)(fi->cpp ? fi->cpp : 4u);
    return (raw + 63u) & ~63u;
}

static uint64_t attach_array_pitch(const struct a7xx_tex_layout *layout, uint32_t pitch,
                                   uint32_t height) {
    if (layout && layout->layer_size > 0ULL) {
        return layout->layer_size;
    }
    return (uint64_t)pitch * (uint64_t)height;
}

static uint32_t resolve_attach_samples(uint32_t explicit_samples,
                                       const struct a7xx_tex_layout *layout) {
    if (explicit_samples > 0u) {
        return explicit_samples;
    }
    if (layout && layout->samples > 0u) {
        return layout->samples;
    }
    return 1u;
}

static inline bool color_attach_present(const struct a7xx_color_attachment *c) {
    return c && (c->bo != NULL || c->memoryless);
}

static void make_separate_stencil_layout(const struct a7xx_tex_layout *ds_layout,
                                         struct a7xx_tex_layout *out_s) {
    memset(out_s, 0, sizeof(*out_s));
    out_s->format = M2A_FMT_S8_UINT;
    out_s->type = ds_layout->type;
    out_s->tile_mode = ds_layout->stencil_tile_mode ? ds_layout->stencil_tile_mode : A7XX_TILE_3;
    out_s->width0 = ds_layout->width0;
    out_s->height0 = ds_layout->height0;
    out_s->depth0 = ds_layout->depth0;
    out_s->mip_levels = 1u;
    out_s->array_layers = ds_layout->array_layers;
    out_s->samples = ds_layout->samples;
    out_s->cpp = (uint8_t)(ds_layout->samples ? ds_layout->samples : 1u);
    out_s->cpp_shift = 0u;
    out_s->pitchalign = 7u; /* tiled cpp==1 uses pitchalign_shift=1 => 128B */
    out_s->tile_all = true;
    out_s->ubwc_enabled = false;
    out_s->pitch0 = ds_layout->stencil_pitch;
    out_s->layer_size = ds_layout->stencil_array_pitch;
    out_s->total_size = ds_layout->stencil_array_pitch *
                        (uint64_t)(ds_layout->array_layers ? ds_layout->array_layers : 1u);
    out_s->base_align = 4096u;
    out_s->slices[0].offset = 0u;
    out_s->slices[0].pitch = ds_layout->stencil_pitch;
    out_s->slices[0].size0 = (uint32_t)ds_layout->stencil_array_pitch;
}

static uint32_t compute_pass_samples(const struct m2a_render_pass *pass) {
    uint32_t samples = 1u;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        if (!color_attach_present(&pass->colors[i])) {
            continue;
        }
        uint32_t s = resolve_attach_samples(pass->colors[i].samples, pass->colors[i].layout);
        if (s > samples) {
            samples = s;
        }
    }
    if (pass->has_ds) {
        uint32_t s = resolve_attach_samples(pass->ds.samples, pass->ds.layout);
        if (s > samples) {
            samples = s;
        }
    }
    return samples;
}

m2a_status_t a7xx_render_plan_gmem(const struct m2a_render_pass *pass,
                                   const struct m2a_chip_info *chip,
                                   bool *out_use_gmem,
                                   struct a7xx_gmem_config *out_cfg) {
    if (!pass || !out_use_gmem || !out_cfg || pass->width == 0u || pass->height == 0u ||
        pass->color_count > M2A_A7XX_MAX_MRTS) {
        return M2A_ERR_INVALID_ARG;
    }

    memset(out_cfg, 0, sizeof(*out_cfg));
    *out_use_gmem = false;

    bool hard_gmem = pass->uses_fb_fetch;
    bool prefer_dont_care = false;
    uint32_t present_colors = 0u;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        present_colors++;
        uint32_t s = resolve_attach_samples(c->samples, c->layout);
        if (c->memoryless || c->resolve_bo != NULL || s > 1u) {
            hard_gmem = true;
        }
        if (c->store_op == A7XX_STORE_DONT_CARE) {
            prefer_dont_care = true;
        }
    }
    if (pass->has_ds) {
        uint32_t s = resolve_attach_samples(pass->ds.samples, pass->ds.layout);
        if (pass->ds.memoryless || s > 1u) {
            hard_gmem = true;
        }
        if (pass->ds.store_op == A7XX_STORE_DONT_CARE) {
            prefer_dont_care = true;
        }
    }

    /* Color-less, depth-less pass (e.g. FS storage image resolve) runs in SYSMEM. */
    if (present_colors == 0u && !pass->has_ds) {
        return M2A_OK;
    }

    if (pass->mode_pref == A7XX_RP_MODE_FORCE_SYSMEM && !hard_gmem) {
        return M2A_OK;
    }

    if (pass->mode_pref == A7XX_RP_MODE_AUTO && !hard_gmem) {
        for (uint32_t i = 0u; i < pass->color_count; i++) {
            const struct a7xx_color_attachment *c = &pass->colors[i];
            if (!color_attach_present(c)) {
                continue;
            }
            if (!c->memoryless && c->bo && c->store_op == A7XX_STORE_STORE &&
                c->layout != NULL &&
                a7xx_tex_mip_tile_mode(c->layout, c->mip_level) == A7XX_TILE_LINEAR &&
                (pass->height & 3u) != 0u &&
                (c->mip_level + 1u) < c->layout->mip_levels) {
                return M2A_OK;
            }
        }
    }

    bool want_gmem = hard_gmem ||
                     (pass->mode_pref == A7XX_RP_MODE_FORCE_GMEM) ||
                     prefer_dont_care ||
                     pass->force_hw_binning ||
                     (pass->draw_count >= 16u);
    if (!want_gmem) {
        return M2A_OK;
    }

    struct a7xx_gmem_attach_req reqs[M2A_A750_MAX_GMEM_ATTACH];
    uint32_t req_to_slot[M2A_A750_MAX_GMEM_ATTACH];
    uint32_t attach_count = 0u;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        enum a7xx_pixel_format fmt = c->layout ? c->layout->format : c->format;
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
        uint32_t s = resolve_attach_samples(c->samples, c->layout);
        uint32_t cpp = (fi->cpp ? fi->cpp : 4u) * s;
        reqs[attach_count].cpp = (uint8_t)(cpp <= 255u ? cpp : 255u);
        reqs[attach_count].samples = (uint8_t)s;
        reqs[attach_count].is_depth_stencil = false;
        reqs[attach_count].has_separate_stencil = false;
        req_to_slot[attach_count] = i;
        attach_count++;
    }
    if (pass->has_ds) {
        enum a7xx_pixel_format fmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
        uint32_t s = resolve_attach_samples(pass->ds.samples, pass->ds.layout);
        uint32_t cpp = (fi->cpp ? fi->cpp : 4u) * s;
        reqs[attach_count].cpp = (uint8_t)(cpp <= 255u ? cpp : 255u);
        reqs[attach_count].samples = (uint8_t)s;
        reqs[attach_count].is_depth_stencil = true;
        reqs[attach_count].has_separate_stencil = (fmt == M2A_FMT_D32_FLOAT_S8_UINT);
        req_to_slot[attach_count] = pass->color_count;
        attach_count++;
    }

    struct a7xx_gmem_config raw_cfg;
    m2a_status_t rc = a7xx_gmem_partition(chip, pass->width, pass->height, 1u,
                                          attach_count, reqs,
                                          pass->force_hw_binning, &raw_cfg);
    if (rc != M2A_OK) {
        return hard_gmem ? rc : M2A_OK;
    }

    *out_cfg = raw_cfg;
    memset(out_cfg->attach_gmem_offsets, 0, sizeof(out_cfg->attach_gmem_offsets));
    memset(out_cfg->attach_stencil_offsets, 0, sizeof(out_cfg->attach_stencil_offsets));
    memset(out_cfg->attach_gmem_sizes, 0, sizeof(out_cfg->attach_gmem_sizes));
    for (uint32_t k = 0u; k < attach_count; k++) {
        uint32_t slot = req_to_slot[k];
        out_cfg->attach_gmem_offsets[slot] = raw_cfg.attach_gmem_offsets[k];
        out_cfg->attach_stencil_offsets[slot] = raw_cfg.attach_stencil_offsets[k];
        out_cfg->attach_gmem_sizes[slot] = raw_cfg.attach_gmem_sizes[k];
    }

    if (pass->force_hw_binning && out_cfg->hw_binning_possible) {
        out_cfg->hw_binning = true;
    }
    *out_use_gmem = true;
    return M2A_OK;
}

static void emit_window_scissor(struct m2a_cs *cs, uint32_t x1, uint32_t y1,
                                uint32_t x2, uint32_t y2) {
    uint32_t tl = (x1 & 0x3fffu) | ((y1 & 0x3fffu) << 16);
    uint32_t br = (x2 & 0x3fffu) | ((y2 & 0x3fffu) << 16);
    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_SC_WINDOW_SCISSOR_TL, 2u);
    m2a_cs_emit(cs, tl);
    m2a_cs_emit(cs, br);

    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_2D_RESOLVE_CNTL_1, 2u);
    m2a_cs_emit(cs, tl);
    m2a_cs_emit(cs, br);
}

static void emit_window_offset(struct m2a_cs *cs, uint32_t x1, uint32_t y1) {
    uint32_t off = (x1 & 0x3fffu) | ((y1 & 0x3fffu) << 16);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_WINDOW_OFFSET, off);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_WINDOW_OFFSET2, off);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_WINDOW_OFFSET, off);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_TP_WINDOW_OFFSET, off);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_PS_2D_WINDOW_OFFSET, off);
}

static void emit_bin_control(struct m2a_cs *cs, uint32_t bin_w, uint32_t bin_h,
                             bool binning_pass) {
    uint32_t bw = ((bin_w >> 5) & 0x3fu);
    uint32_t bh = (((bin_h >> 4) & 0x7fu) << 8);
    uint32_t rmode = binning_pass ? (1u << 18) : 0u;
    uint32_t bin_cntl = bw | bh | rmode | (1u << 21); /* FORCE_LRZ_WRITE_DIS */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_BIN_CONTROL, bin_cntl);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BIN_CONTROL, bin_cntl);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BIN_CONTROL2, bw | bh);
}

static void emit_gmem_ccu_cntl(struct m2a_cs *cs, const struct a7xx_gmem_config *cfg) {
    uint32_t color_off = cfg->ccu_color_offset;
    uint32_t color_off_hi = (color_off >> 21) & 0x1u;
    uint32_t color_off_12 = (color_off >> 12) & 0x1ffu;
    uint32_t ccu_cntl2 = (color_off_hi << 2) |
                         (3u << 21) | /* COLOR_CACHE_SIZE = EIGHTH */
                         (color_off_12 << 23);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_CCU_CNTL2, ccu_cntl2);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_CCU_CNTL, (2u << 2) | (3u << 5));
    a7xx_emit_wait_for_idle(cs);

    if (cfg->vpc_attr_size_per_ccu > 0u) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_ATTR_BUF_SIZE_GMEM, cfg->vpc_attr_size_per_ccu);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_ATTR_BUF_BASE_GMEM, cfg->vpc_attr_base);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_ATTR_BUF_SIZE_GMEM, cfg->vpc_attr_size_per_ccu);
    }
}

static void emit_sysmem_clears(struct a7xx_render_encoder *enc,
                               const struct m2a_render_pass *pass) {
    struct m2a_cs *cs = enc->cs;
    bool cleared_color = false;
    bool cleared_ds = false;

    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!c->bo || c->load_op != A7XX_LOAD_CLEAR) {
            continue;
        }
        struct m2a_blit_op bop;
        memset(&bop, 0, sizeof(bop));
        bop.kind = A7XX_BLIT_CLEAR_COLOR;
        bop.chip = pass->chip;
        bop.dst_bo = c->bo;
        bop.dst_offset = c->offset;
        bop.dst_layout = c->layout;
        bop.dst_format = c->layout ? c->layout->format : c->format;
        bop.dst_mip = c->mip_level;
        bop.dst_layer = c->array_layer;
        bop.dst_pitch = c->pitch;
        bop.width = pass->width;
        bop.height = pass->height;
        memcpy(bop.clear_color, c->clear_color, sizeof(bop.clear_color));
        (void)a7xx_blit_emit_cs(cs, NULL, &bop);
        cleared_color = true;
    }

    if (pass->has_ds && pass->ds.bo) {
        uint32_t mask = 0u;
        enum a7xx_pixel_format ds_fmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(ds_fmt);
        if (fi->is_depth && pass->ds.depth_load_op == A7XX_LOAD_CLEAR) {
            mask |= A7XX_ASPECT_DEPTH;
        }
        if (fi->is_stencil && pass->ds.stencil_load_op == A7XX_LOAD_CLEAR) {
            mask |= A7XX_ASPECT_STENCIL;
        }
        if (mask != 0u) {
            if (ds_fmt == M2A_FMT_D32_FLOAT_S8_UINT) {
                if ((mask & A7XX_ASPECT_DEPTH) != 0u) {
                    struct m2a_blit_op bop;
                    memset(&bop, 0, sizeof(bop));
                    bop.kind = A7XX_BLIT_CLEAR_DEPTH_STENCIL;
                    bop.chip = pass->chip;
                    bop.dst_bo = pass->ds.bo;
                    bop.dst_offset = pass->ds.offset;
                    bop.dst_layout = pass->ds.layout;
                    bop.dst_format = M2A_FMT_D32_FLOAT;
                    bop.dst_pitch = pass->ds.pitch;
                    bop.width = pass->width;
                    bop.height = pass->height;
                    bop.clear_depth = pass->ds.clear_depth;
                    bop.aspect_mask = A7XX_ASPECT_DEPTH;
                    (void)a7xx_blit_emit_cs(cs, NULL, &bop);
                    cleared_ds = true;
                }
                if ((mask & A7XX_ASPECT_STENCIL) != 0u && pass->ds.layout) {
                    struct a7xx_tex_layout s_layout;
                    make_separate_stencil_layout(pass->ds.layout, &s_layout);
                    struct m2a_blit_op bop;
                    memset(&bop, 0, sizeof(bop));
                    bop.kind = A7XX_BLIT_CLEAR_DEPTH_STENCIL;
                    bop.chip = pass->chip;
                    bop.dst_bo = pass->ds.bo;
                    bop.dst_offset = pass->ds.offset + pass->ds.layout->stencil_offset;
                    bop.dst_layout = &s_layout;
                    bop.dst_format = M2A_FMT_S8_UINT;
                    bop.dst_pitch = pass->ds.layout->stencil_pitch;
                    bop.width = pass->width;
                    bop.height = pass->height;
                    bop.clear_stencil = pass->ds.clear_stencil;
                    bop.aspect_mask = A7XX_ASPECT_STENCIL;
                    (void)a7xx_blit_emit_cs(cs, NULL, &bop);
                    cleared_ds = true;
                }
            } else {
                struct m2a_blit_op bop;
                memset(&bop, 0, sizeof(bop));
                bop.kind = A7XX_BLIT_CLEAR_DEPTH_STENCIL;
                bop.chip = pass->chip;
                bop.dst_bo = pass->ds.bo;
                bop.dst_offset = pass->ds.offset;
                bop.dst_layout = pass->ds.layout;
                bop.dst_format = ds_fmt;
                bop.dst_pitch = pass->ds.pitch;
                bop.width = pass->width;
                bop.height = pass->height;
                bop.clear_depth = pass->ds.clear_depth;
                bop.clear_stencil = pass->ds.clear_stencil;
                bop.aspect_mask = mask;
                (void)a7xx_blit_emit_cs(cs, NULL, &bop);
                cleared_ds = true;
            }
        }
    }

    /* 2D clear writes via CCU color path; clean/invalidate CCU + WFI before 3D draws. */
    if (cleared_color || cleared_ds) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_CLEAN_COLOR, 0u, 0u, 0u);
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
    }
    if (cleared_ds) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_CLEAN_DEPTH, 0u, 0u, 0u);
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
    }
    if (cleared_color || cleared_ds) {
        a7xx_emit_wait_for_idle(cs);
    }
}

static void emit_mrt_and_ds_state(struct m2a_cs *cs,
                                  const struct m2a_render_pass *pass,
                                  const struct a7xx_gmem_config *gmem) {
    uint32_t mrt0_hw_fmt = 255u; /* FMT_NONE */

    for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
        if (i < pass->color_count && (pass->colors[i].bo || (gmem && pass->colors[i].memoryless))) {
            const struct a7xx_color_attachment *c = &pass->colors[i];
            enum a7xx_pixel_format fmt = c->layout ? c->layout->format : c->format;
            const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
            bool has_bo = (c->bo != NULL && !c->memoryless);
            uint32_t pitch = has_bo ? attach_pitch(c->layout, c->mip_level, c->pitch, fmt, pass->width) : 0u;
            uint64_t arr_pitch = has_bo ? attach_array_pitch(c->layout, pitch, pass->height) : 0ULL;
            uint64_t iova = has_bo ? (c->bo->iova + c->offset) : 0ULL;
            if (has_bo && c->layout) {
                iova += a7xx_tex_surface_offset(c->layout, c->mip_level, c->array_layer);
            }
            uint32_t buf_info = has_bo
                                    ? a7xx_encode_rb_mrt_buf_info(c->layout, fmt, c->mip_level)
                                    : ((uint32_t)fi->rb_fmt & 0xffu) | (((uint32_t)fi->swap & 0x3u) << 13);
            uint32_t base_gmem = gmem ? gmem->attach_gmem_offsets[i] : 0u;

            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_MRT(i) + 2u, 6u);
            m2a_cs_emit(cs, buf_info);
            m2a_cs_emit(cs, (pitch >> 6) & 0xffffu);
            m2a_cs_emit(cs, (uint32_t)(arr_pitch >> 6));
            m2a_cs_emit64(cs, iova);
            m2a_cs_emit(cs, base_gmem);

            uint64_t flag_iova = 0ULL;
            uint32_t flag_pitch = 0u;
            if (has_bo && c->layout && c->layout->ubwc_enabled &&
                a7xx_tex_mip_tile_mode(c->layout, c->mip_level) != A7XX_TILE_LINEAR) {
                flag_iova = c->bo->iova + c->offset +
                            a7xx_tex_ubwc_offset(c->layout, c->mip_level, c->array_layer);
                flag_pitch = c->layout->ubwc_slices[c->mip_level].pitch;
            }
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_MRT_FLAG_BUFFER(i), 3u);
            m2a_cs_emit64(cs, flag_iova);
            m2a_cs_emit(cs, (flag_pitch >> 6) & 0xffu);

            if (i == 0u) {
                mrt0_hw_fmt = fi->rb_fmt;
            }
        } else {
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_MRT(i) + 2u, 6u);
            m2a_cs_emit(cs, 0u);
            m2a_cs_emit(cs, 0u);
            m2a_cs_emit(cs, 0u);
            m2a_cs_emit64(cs, 0ULL);
            m2a_cs_emit(cs, 0u);

            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_MRT_FLAG_BUFFER(i), 3u);
            m2a_cs_emit64(cs, 0ULL);
            m2a_cs_emit(cs, 0u);
        }
    }

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_MRT_BUF_INFO_0, mrt0_hw_fmt & 0xffu);
    /* Reset LRZ buffer state every pass so prior-RP LRZ pointers/mode never linger. */
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_GRAS_LRZ_BUFFER_BASE, 0ULL);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_BUFFER_PITCH, 0u);
    m2a_cs_write_reg64(cs, M2A_REG_A7XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE, 0ULL);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_DEPTH_VIEW, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_CNTL2, 0u);

    if (pass->has_ds && (pass->ds.bo || (gmem && pass->ds.memoryless))) {
        enum a7xx_pixel_format fmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
        bool has_bo = (pass->ds.bo != NULL && !pass->ds.memoryless);
        enum a7xx_tile_mode tm = (has_bo && pass->ds.layout)
                                     ? a7xx_tex_mip_tile_mode(pass->ds.layout, 0u)
                                     : A7XX_TILE_3;
        bool ubwc = (has_bo && pass->ds.layout)
                        ? (pass->ds.layout->ubwc_enabled && tm != A7XX_TILE_LINEAR)
                        : false;
        uint32_t pitch = has_bo ? attach_pitch(pass->ds.layout, 0u, pass->ds.pitch, fmt, pass->width) : 0u;
        uint64_t arr_pitch = has_bo ? attach_array_pitch(pass->ds.layout, pitch, pass->height) : 0ULL;
        uint64_t ds_iova = has_bo ? (pass->ds.bo->iova + pass->ds.offset) : 0ULL;
        uint32_t ds_gmem = gmem ? gmem->attach_gmem_offsets[pass->color_count] : 0u;

        if (fi->is_depth) {
            uint32_t ds_info = ((uint32_t)fi->depth_fmt & 0x7u) |
                               (((uint32_t)tm & 0x3u) << 5) |
                               (ubwc ? (1u << 7) : 0u);
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_DEPTH_BUFFER_INFO, 6u);
            m2a_cs_emit(cs, ds_info);
            m2a_cs_emit(cs, (pitch >> 6) & 0xffffu);
            m2a_cs_emit(cs, (uint32_t)(arr_pitch >> 6));
            m2a_cs_emit64(cs, ds_iova);
            m2a_cs_emit(cs, ds_gmem);

            m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_SU_DEPTH_BUFFER_INFO,
                               (uint32_t)fi->depth_fmt & 0x7u);

            uint64_t flag_iova = 0ULL;
            uint32_t flag_pitch = 0u;
            if (ubwc) {
                flag_iova = pass->ds.bo->iova + pass->ds.offset +
                            a7xx_tex_ubwc_offset(pass->ds.layout, 0u, 0u);
                flag_pitch = pass->ds.layout->ubwc_slices[0].pitch;
            }
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_DEPTH_FLAG_BUFFER_BASE, 3u);
            m2a_cs_emit64(cs, flag_iova);
            m2a_cs_emit(cs, (flag_pitch >> 6) & 0xffu);
        } else {
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_DEPTH_BUFFER_INFO, 6u);
            for (uint32_t j = 0u; j < 6u; j++) {
                m2a_cs_emit(cs, 0u);
            }
            m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_SU_DEPTH_BUFFER_INFO, 0u);
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_DEPTH_FLAG_BUFFER_BASE, 3u);
            m2a_cs_emit64(cs, 0ULL);
            m2a_cs_emit(cs, 0u);
        }

        if (fmt == M2A_FMT_S8_UINT) {
            uint32_t st_info = 1u | (((uint32_t)tm & 0x3u) << 2); /* separate_stencil = 1 */
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_STENCIL_INFO, 6u);
            m2a_cs_emit(cs, st_info);
            m2a_cs_emit(cs, (pitch >> 6) & 0xffffu);
            m2a_cs_emit(cs, (uint32_t)(arr_pitch >> 6));
            m2a_cs_emit64(cs, ds_iova);
            m2a_cs_emit(cs, ds_gmem);
        } else if (fmt == M2A_FMT_D32_FLOAT_S8_UINT) {
            enum a7xx_tile_mode stm = (has_bo && pass->ds.layout)
                                          ? pass->ds.layout->stencil_tile_mode
                                          : A7XX_TILE_3;
            uint32_t spitch = (has_bo && pass->ds.layout) ? pass->ds.layout->stencil_pitch : 0u;
            uint64_t sarr_pitch = (has_bo && pass->ds.layout) ? pass->ds.layout->stencil_array_pitch : 0ULL;
            uint64_t st_iova = (has_bo && pass->ds.layout)
                                   ? (ds_iova + pass->ds.layout->stencil_offset)
                                   : 0ULL;
            uint32_t st_gmem = gmem ? gmem->attach_stencil_offsets[pass->color_count] : 0u;
            uint32_t st_info = 1u | (((uint32_t)stm & 0x3u) << 2); /* separate_stencil = 1 */
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_STENCIL_INFO, 6u);
            m2a_cs_emit(cs, st_info);
            m2a_cs_emit(cs, (spitch >> 6) & 0xffffu);
            m2a_cs_emit(cs, (uint32_t)(sarr_pitch >> 6));
            m2a_cs_emit64(cs, st_iova);
            m2a_cs_emit(cs, st_gmem);
        } else {
            m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_STENCIL_INFO, 0u);
        }
    } else {
        m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_DEPTH_BUFFER_INFO, 6u);
        for (uint32_t j = 0u; j < 6u; j++) {
            m2a_cs_emit(cs, 0u);
        }
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_SU_DEPTH_BUFFER_INFO, 0u);
        m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_DEPTH_FLAG_BUFFER_BASE, 3u);
        m2a_cs_emit64(cs, 0ULL);
        m2a_cs_emit(cs, 0u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_STENCIL_INFO, 0u);
    }
}

/* --------------------------------------------------------------------------
 * GMEM Tile Clear / Load / Store Helpers (RB_BLIT_*)
 * -------------------------------------------------------------------------- */

static uint8_t pack_unorm8(float v) {
    if (v <= 0.0f) {
        return 0u;
    }
    if (v >= 1.0f) {
        return 255u;
    }
    return (uint8_t)(v * 255.0f + 0.5f);
}

static uint32_t pack_unorm24(float v) {
    if (v <= 0.0f) {
        return 0u;
    }
    if (v >= 1.0f) {
        return 0xffffffu;
    }
    return (uint32_t)((double)v * 16777215.0 + 0.5);
}

static uint8_t pack_snorm8_gmem(float v) {
    if (v <= -1.0f) {
        return (uint8_t)(int8_t)(-127);
    }
    if (v >= 1.0f) {
        return 127u;
    }
    return (uint8_t)(int8_t)lroundf(v * 127.0f);
}

static uint32_t pack_unorm_bits_gmem(float v, uint32_t max_val) {
    if (v <= 0.0f) {
        return 0u;
    }
    if (v >= 1.0f) {
        return max_val;
    }
    uint32_t u = (uint32_t)lroundf(v * (float)max_val);
    return u > max_val ? max_val : u;
}

static float linear_to_srgb_gmem(float c) {
    if (c <= 0.0f) {
        return 0.0f;
    }
    if (c >= 1.0f) {
        return 1.0f;
    }
    if (c < 0.0031308f) {
        return 12.92f * c;
    }
    return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static uint16_t f32_to_fp16_gmem(float f) {
    uint32_t x = 0u;
    memcpy(&x, &f, sizeof(x));
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = (int32_t)((x >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = x & 0x7fffffu;

    if (((x >> 23) & 0xffu) == 0xffu) {
        return (uint16_t)(sign | 0x7c00u | (mant ? 0x0200u : 0u));
    }
    if (exp <= 0) {
        return (uint16_t)sign;
    }
    if (exp >= 31) {
        return (uint16_t)(sign | 0x7c00u);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static uint32_t pack_gmem_rgba8(const float color[4], bool srgb) {
    float r = srgb ? linear_to_srgb_gmem(color[0]) : color[0];
    float g = srgb ? linear_to_srgb_gmem(color[1]) : color[1];
    float b = srgb ? linear_to_srgb_gmem(color[2]) : color[2];
    return (uint32_t)pack_unorm8(r) |
           ((uint32_t)pack_unorm8(g) << 8) |
           ((uint32_t)pack_unorm8(b) << 16) |
           ((uint32_t)pack_unorm8(color[3]) << 24);
}

static void pack_gmem_clear_vals(enum a7xx_pixel_format fmt,
                                 const float color[4],
                                 float depth,
                                 uint8_t stencil,
                                 uint32_t out_vals[4]) {
    memset(out_vals, 0, 4u * sizeof(uint32_t));
    switch (fmt) {
    case M2A_FMT_D24_UNORM_S8_UINT:
        out_vals[0] = (pack_unorm24(depth) & 0xffffffu) | ((uint32_t)stencil << 24);
        return;
    case M2A_FMT_D32_FLOAT:
    case M2A_FMT_D32_FLOAT_S8_UINT:
        memcpy(&out_vals[0], &depth, sizeof(float));
        return;
    case M2A_FMT_S8_UINT:
        out_vals[0] = (uint32_t)stencil;
        return;
    case M2A_FMT_D16_UNORM: {
        float d = depth < 0.0f ? 0.0f : (depth > 1.0f ? 1.0f : depth);
        out_vals[0] = (uint32_t)(d * 65535.0f + 0.5f);
        return;
    }
    case M2A_FMT_A8_UNORM:
        out_vals[0] = (uint32_t)pack_unorm8(color[3]);
        return;
    case M2A_FMT_R8_UNORM:
        out_vals[0] = (uint32_t)pack_unorm8(color[0]);
        return;
    case M2A_FMT_R8_SNORM:
        out_vals[0] = (uint32_t)pack_snorm8_gmem(color[0]);
        return;
    case M2A_FMT_R8_UINT:
        out_vals[0] = (color[0] > 0.0f) ? ((uint32_t)color[0] & 0xffu) : 0u;
        return;
    case M2A_FMT_BGR5A1_UNORM:
        out_vals[0] = pack_unorm_bits_gmem(color[0], 31u) |
                      (pack_unorm_bits_gmem(color[1], 31u) << 5) |
                      (pack_unorm_bits_gmem(color[2], 31u) << 10) |
                      (pack_unorm_bits_gmem(color[3], 1u) << 15);
        return;
    case M2A_FMT_R16_UNORM:
        out_vals[0] = pack_unorm_bits_gmem(color[0], 65535u);
        return;
    case M2A_FMT_R16_FLOAT:
        out_vals[0] = (uint32_t)f32_to_fp16_gmem(color[0]);
        return;
    case M2A_FMT_R16_UINT:
        out_vals[0] = (color[0] > 0.0f) ? ((uint32_t)color[0] & 0xffffu) : 0u;
        return;
    case M2A_FMT_R16_SINT:
        out_vals[0] = (uint32_t)(int16_t)lroundf(color[0]) & 0xffffu;
        return;
    case M2A_FMT_RG8_UNORM:
        out_vals[0] = (uint32_t)pack_unorm8(color[0]) |
                      ((uint32_t)pack_unorm8(color[1]) << 8);
        return;
    case M2A_FMT_RG16_FLOAT:
        out_vals[0] = (uint32_t)f32_to_fp16_gmem(color[0]) |
                      ((uint32_t)f32_to_fp16_gmem(color[1]) << 16);
        return;
    case M2A_FMT_RGBA8_SRGB:
    case M2A_FMT_BGRA8_SRGB:
        out_vals[0] = pack_gmem_rgba8(color, true);
        return;
    case M2A_FMT_RGB10A2_UNORM:
    case M2A_FMT_BGR10A2_UNORM:
        out_vals[0] = pack_unorm_bits_gmem(color[0], 1023u) |
                      (pack_unorm_bits_gmem(color[1], 1023u) << 10) |
                      (pack_unorm_bits_gmem(color[2], 1023u) << 20) |
                      (pack_unorm_bits_gmem(color[3], 3u) << 30);
        return;
    case M2A_FMT_RGBA16_FLOAT:
        out_vals[0] = (uint32_t)f32_to_fp16_gmem(color[0]) |
                      ((uint32_t)f32_to_fp16_gmem(color[1]) << 16);
        out_vals[1] = (uint32_t)f32_to_fp16_gmem(color[2]) |
                      ((uint32_t)f32_to_fp16_gmem(color[3]) << 16);
        return;
    case M2A_FMT_R32_FLOAT:
        memcpy(&out_vals[0], &color[0], sizeof(float));
        return;
    case M2A_FMT_RG32_FLOAT:
        memcpy(&out_vals[0], color, 2u * sizeof(float));
        return;
    case M2A_FMT_RGBA32_FLOAT:
        memcpy(out_vals, color, 4u * sizeof(float));
        return;
    case M2A_FMT_R32_UINT:
        out_vals[0] = (color[0] > 0.0f) ? (uint32_t)color[0] : 0u;
        return;
    case M2A_FMT_RGBA32_UINT:
        for (uint32_t i = 0u; i < 4u; i++) {
            out_vals[i] = (color[i] > 0.0f) ? (uint32_t)color[i] : 0u;
        }
        return;
    default:
        out_vals[0] = pack_gmem_rgba8(color, false);
        return;
    }
}

static void emit_rb_blit_scissor(struct m2a_cs *cs, uint32_t w, uint32_t h, bool align) {
    uint32_t x2 = align ? render_align_up(w, 16u) : w;
    uint32_t y2 = align ? render_align_up(h, 4u) : h;
    m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLIT_SCISSOR_TL, 2u);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, ((x2 - 1u) & 0x3fffu) | (((y2 - 1u) & 0x3fffu) << 16));
}

static void emit_gmem_blit_clear(struct m2a_cs *cs,
                                 uint32_t buffer_id,
                                 enum a7xx_pixel_format fmt,
                                 uint32_t samples,
                                 uint32_t gmem_offset,
                                 uint8_t clear_mask,
                                 const uint32_t clear_vals[4]) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    uint32_t samp_log2 = a7xx_samples_log2(samples);
    bool is_ds = fi->is_depth || fi->is_stencil;
    bool sample_0 = fi->is_int || fi->is_uint || is_ds;

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_GMEM_MSAA_CNTL, (samp_log2 & 0x3u) << 3);
    /* Zero RB_BLIT_DST and RB_BLIT_FLAG_DST so prior load/store xfers do not linger. */
    m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLIT_DST_INFO, 4u);
    m2a_cs_emit(cs, ((uint32_t)fi->rb_fmt & 0xffu) << 7);
    m2a_cs_emit64(cs, 0ULL);
    m2a_cs_emit(cs, 0u);
    m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLIT_FLAG_DST, 3u);
    m2a_cs_emit64(cs, 0ULL);
    m2a_cs_emit(cs, 0u);
    uint32_t info = 2u | /* BLIT_EVENT_CLEAR */
                    (sample_0 ? (1u << 2) : 0u) |
                    (is_ds ? (1u << 3) : 0u) |
                    (((uint32_t)clear_mask & 0xfu) << 4) |
                    ((buffer_id & 0xfu) << 12);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_INFO, info);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_BASE_GMEM, gmem_offset);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_88D0, 0u);
    m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW0, 4u);
    m2a_cs_emit(cs, clear_vals[0]);
    m2a_cs_emit(cs, clear_vals[1]);
    m2a_cs_emit(cs, clear_vals[2]);
    m2a_cs_emit(cs, clear_vals[3]);
    a7xx_emit_event_write7(cs, M2A_VGT_BLIT, 0u, 0u, 0u);
}

static void emit_gmem_blit_xfer(struct m2a_cs *cs,
                                bool is_load,
                                uint32_t buffer_id,
                                uint32_t src_samples,
                                uint32_t gmem_offset,
                                struct m2a_bo *sys_bo,
                                uint64_t sys_offset,
                                const struct a7xx_tex_layout *sys_layout,
                                enum a7xx_pixel_format sys_fmt,
                                uint32_t sys_pitch,
                                uint32_t mip,
                                uint32_t layer,
                                uint32_t pass_width,
                                uint32_t pass_height) {
    (void)pass_height;
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(sys_fmt);
    uint32_t samp_log2 = a7xx_samples_log2(src_samples);
    bool is_ds = fi->is_depth || fi->is_stencil;
    bool sample_0 = fi->is_int || fi->is_uint || is_ds;

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_GMEM_MSAA_CNTL, (samp_log2 & 0x3u) << 3);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_88D0, 0u);
    uint32_t info = (is_load ? 3u : 0u) | /* LOAD=3, STORE=0 */
                    (sample_0 ? (1u << 2) : 0u) |
                    (is_ds ? (1u << 3) : 0u) |
                    ((buffer_id & 0xfu) << 12);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_INFO, info);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_BASE_GMEM, gmem_offset);

    uint32_t dst_info = a7xx_encode_rb_blit_dst_info(sys_layout, sys_fmt, mip, false);
    uint64_t iova = sys_bo->iova + sys_offset;
    if (sys_layout) {
        iova += a7xx_tex_surface_offset(sys_layout, mip, layer);
    }
    uint32_t pitch = attach_pitch(sys_layout, mip, sys_pitch, sys_fmt, pass_width);

    m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLIT_DST_INFO, 4u);
    m2a_cs_emit(cs, dst_info);
    m2a_cs_emit64(cs, iova);
    m2a_cs_emit(cs, (pitch >> 6) & 0xffffu);

    if (sys_layout && sys_layout->ubwc_enabled &&
        a7xx_tex_mip_tile_mode(sys_layout, mip) != A7XX_TILE_LINEAR) {
        uint64_t flag_iova = sys_bo->iova + sys_offset +
                             a7xx_tex_ubwc_offset(sys_layout, mip, layer);
        uint32_t flag_pitch = sys_layout->ubwc_slices[mip].pitch;
        m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLIT_FLAG_DST, 3u);
        m2a_cs_emit64(cs, flag_iova);
        m2a_cs_emit(cs, (flag_pitch >> 6) & 0xffu);
    } else {
        m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLIT_FLAG_DST, 3u);
        m2a_cs_emit64(cs, 0ULL);
        m2a_cs_emit(cs, 0u);
    }

    a7xx_emit_event_write7(cs, M2A_VGT_BLIT, 0u, 0u, 0u);
}

static void emit_tile_clears_and_loads(struct m2a_cs *cs,
                                       const struct m2a_render_pass *pass,
                                       const struct a7xx_gmem_config *cfg,
                                       bool uses_fb_fetch) {
    bool did_op = false;
    uint32_t color_buf_id = 0u;
    emit_rb_blit_scissor(cs, pass->width, pass->height, true);

    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        enum a7xx_pixel_format fmt = c->layout ? c->layout->format : c->format;
        uint32_t samples = resolve_attach_samples(c->samples, c->layout);
        if (c->load_op == A7XX_LOAD_CLEAR) {
            uint32_t clear_vals[4];
            pack_gmem_clear_vals(fmt, c->clear_color, 1.0f, 0u, clear_vals);
            emit_gmem_blit_clear(cs, (color_buf_id++) & 0x7u, fmt, samples,
                                 cfg->attach_gmem_offsets[i], 0xfu, clear_vals);
            did_op = true;
        } else if (c->load_op == A7XX_LOAD_LOAD && c->bo && !c->memoryless) {
            emit_gmem_blit_xfer(cs, true, (color_buf_id++) & 0x7u, samples,
                                cfg->attach_gmem_offsets[i], c->bo, c->offset,
                                c->layout, fmt, c->pitch, c->mip_level,
                                c->array_layer, pass->width, pass->height);
            did_op = true;
        }
    }

    if (pass->has_ds) {
        enum a7xx_pixel_format fmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
        uint32_t samples = resolve_attach_samples(pass->ds.samples, pass->ds.layout);
        uint32_t ds_gmem = cfg->attach_gmem_offsets[pass->color_count];
        /* Turnip tu_resolve_group_include_buffer: depth -> 0x8, stencil-only -> 0x9. */
        uint32_t ds_buf_id = fi->is_depth ? 8u : 9u;
        bool clear_d = fi->is_depth && (pass->ds.depth_load_op == A7XX_LOAD_CLEAR);
        bool clear_s = fi->is_stencil && (pass->ds.stencil_load_op == A7XX_LOAD_CLEAR);
        bool load_d = fi->is_depth && (pass->ds.depth_load_op == A7XX_LOAD_LOAD);
        bool load_s = fi->is_stencil && (pass->ds.stencil_load_op == A7XX_LOAD_LOAD);

        if (fmt == M2A_FMT_D32_FLOAT_S8_UINT) {
            uint32_t st_gmem = cfg->attach_stencil_offsets[pass->color_count];
            float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            uint32_t clear_vals[4];
            if (load_d && pass->ds.bo && !pass->ds.memoryless) {
                emit_gmem_blit_xfer(cs, true, 8u, samples, ds_gmem,
                                    pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                    M2A_FMT_D32_FLOAT, pass->ds.pitch, 0u, 0u,
                                    pass->width, pass->height);
                did_op = true;
            }
            if (clear_d) {
                pack_gmem_clear_vals(M2A_FMT_D32_FLOAT, zero, pass->ds.clear_depth, 0u, clear_vals);
                emit_gmem_blit_clear(cs, 8u, M2A_FMT_D32_FLOAT, samples, ds_gmem, 0xfu, clear_vals);
                did_op = true;
            }
            if (load_s && pass->ds.bo && !pass->ds.memoryless && pass->ds.layout) {
                struct a7xx_tex_layout s_layout;
                make_separate_stencil_layout(pass->ds.layout, &s_layout);
                emit_gmem_blit_xfer(cs, true, 9u, samples, st_gmem,
                                    pass->ds.bo, pass->ds.offset + pass->ds.layout->stencil_offset,
                                    &s_layout, M2A_FMT_S8_UINT, pass->ds.layout->stencil_pitch,
                                    0u, 0u, pass->width, pass->height);
                did_op = true;
            }
            if (clear_s) {
                pack_gmem_clear_vals(M2A_FMT_S8_UINT, zero, 0.0f, pass->ds.clear_stencil, clear_vals);
                emit_gmem_blit_clear(cs, 9u, M2A_FMT_S8_UINT, samples, st_gmem, 0xfu, clear_vals);
                did_op = true;
            }
        } else {
            /* Execute Load BEFORE Clear so partial D/S load+clear preserves the loaded aspect. */
            if ((load_d || load_s) && pass->ds.bo && !pass->ds.memoryless) {
                emit_gmem_blit_xfer(cs, true, ds_buf_id, samples, ds_gmem,
                                    pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                    fmt, pass->ds.pitch, 0u, 0u, pass->width, pass->height);
                did_op = true;
            }
            if (clear_d || clear_s) {
                uint8_t cmask = 0u;
                if (fmt == M2A_FMT_D24_UNORM_S8_UINT) {
                    cmask = (uint8_t)((clear_d ? 0x7u : 0u) | (clear_s ? 0x8u : 0u));
                } else {
                    cmask = 0xfu;
                }
                float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                uint32_t clear_vals[4];
                pack_gmem_clear_vals(fmt, zero, pass->ds.clear_depth,
                                     pass->ds.clear_stencil, clear_vals);
                emit_gmem_blit_clear(cs, ds_buf_id, fmt, samples, ds_gmem, cmask, clear_vals);
                did_op = true;
            }
        }
    }

    if (did_op) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_END_RESOLVE_GROUP, 0u, 0u, 0u);
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_RESOLVE_CLEAN, 0u, 0u, 0u);
        if (uses_fb_fetch) {
            a7xx_emit_event_write7(cs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
        }
        a7xx_emit_wait_for_idle(cs);
    }
}

static void emit_tile_stores_and_resolves(struct a7xx_render_encoder *enc,
                                          struct m2a_cs *cs,
                                          const struct m2a_render_pass *pass,
                                          const struct a7xx_gmem_config *cfg) {
    (void)enc;
    bool did_op = false;
    uint32_t color_buf_id = 0u;
    emit_rb_blit_scissor(cs, pass->width, pass->height, true);

    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        uint32_t samples = resolve_attach_samples(c->samples, c->layout);
        uint32_t gmem_off = cfg->attach_gmem_offsets[i];

        if (c->resolve_bo) {
            enum a7xx_pixel_format rfmt = c->resolve_layout
                                              ? c->resolve_layout->format
                                              : (c->resolve_format != M2A_FMT_NONE
                                                     ? c->resolve_format
                                                     : (c->layout ? c->layout->format : c->format));
            emit_gmem_blit_xfer(cs, false, (color_buf_id++) & 0x7u, samples, gmem_off,
                                c->resolve_bo, c->resolve_offset, c->resolve_layout,
                                rfmt, c->resolve_pitch,
                                c->resolve_mip_level, c->resolve_array_layer,
                                pass->width, pass->height);
            did_op = true;
        }

        if (!c->memoryless && c->bo && c->store_op == A7XX_STORE_STORE) {
            enum a7xx_pixel_format fmt = c->layout ? c->layout->format : c->format;
            emit_gmem_blit_xfer(cs, false, (color_buf_id++) & 0x7u, samples, gmem_off,
                                c->bo, c->offset, c->layout, fmt, c->pitch,
                                c->mip_level, c->array_layer, pass->width, pass->height);
            did_op = true;
        }
    }

    if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo &&
        pass->ds.store_op == A7XX_STORE_STORE) {
        enum a7xx_pixel_format fmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
        uint32_t samples = resolve_attach_samples(pass->ds.samples, pass->ds.layout);
        uint32_t ds_gmem = cfg->attach_gmem_offsets[pass->color_count];
        if (fmt == M2A_FMT_D32_FLOAT_S8_UINT) {
            emit_gmem_blit_xfer(cs, false, 8u, samples, ds_gmem,
                                pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                M2A_FMT_D32_FLOAT, pass->ds.pitch, 0u, 0u,
                                pass->width, pass->height);
            if (pass->ds.layout) {
                struct a7xx_tex_layout s_layout;
                make_separate_stencil_layout(pass->ds.layout, &s_layout);
                emit_gmem_blit_xfer(cs, false, 9u, samples,
                                    cfg->attach_stencil_offsets[pass->color_count],
                                    pass->ds.bo, pass->ds.offset + pass->ds.layout->stencil_offset,
                                    &s_layout, M2A_FMT_S8_UINT, pass->ds.layout->stencil_pitch,
                                    0u, 0u, pass->width, pass->height);
            }
            did_op = true;
        } else {
            uint32_t ds_buf_id = fi->is_depth ? 8u : 9u;
            emit_gmem_blit_xfer(cs, false, ds_buf_id, samples, ds_gmem,
                                pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                fmt, pass->ds.pitch, 0u, 0u, pass->width, pass->height);
            did_op = true;
        }
    }

    if (did_op) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_END_RESOLVE_GROUP, 0u, 0u, 0u);
    }
}

static m2a_status_t ensure_fb_fetch_descriptor(struct a7xx_render_encoder *enc,
                                               const struct m2a_chip_info *chip) {
    const struct m2a_render_pass *pass = enc->pass;
    if (enc->fb_desc_bo || pass->color_count == 0u || !enc->dev) {
        return M2A_OK;
    }

    m2a_status_t rc = m2a_bo_alloc(enc->dev, 4096ULL,
                                   M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED,
                                   true, &enc->fb_desc_bo);
    if (rc != M2A_OK) {
        return rc;
    }
    if (enc->cb) {
        rc = m2a_cmdbuf_attach_bo(enc->cb, enc->fb_desc_bo);
        if (rc != M2A_OK) {
            return rc;
        }
    }

    uint8_t *base_ptr = (uint8_t *)m2a_bo_cpu_map(enc->fb_desc_bo);
    if (!base_ptr) {
        return M2A_ERR_IO;
    }
    memset(base_ptr, 0, 4096u);

    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        enum a7xx_pixel_format fmt = c->layout ? c->layout->format : c->format;
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
        uint32_t samples = resolve_attach_samples(c->samples, c->layout);
        uint32_t samp_log2 = a7xx_samples_log2(samples);
        uint32_t desc[16];
        memset(desc, 0, sizeof(desc));

        if (enc->use_gmem) {
            uint32_t cpp = (fi->cpp ? fi->cpp : 4u) * samples;
            uint32_t pitch = enc->gmem.bin_w * cpp;
            uint64_t gmem_iova = (chip ? chip->gmem_base : 0ULL) +
                                 (uint64_t)enc->gmem.attach_gmem_offsets[i];
            uint32_t swiz0 = A7XX_TEX_SWIZ_X;
            uint32_t swiz1 = (fmt == M2A_FMT_A8_UNORM || fi->channels >= 2u)
                                 ? A7XX_TEX_SWIZ_Y : A7XX_TEX_SWIZ_ZERO;
            uint32_t swiz2 = (fmt == M2A_FMT_A8_UNORM || fi->channels >= 3u)
                                 ? A7XX_TEX_SWIZ_Z : A7XX_TEX_SWIZ_ZERO;
            uint32_t swiz3 = (fmt == M2A_FMT_A8_UNORM)
                                 ? A7XX_TEX_SWIZ_W
                                 : ((fi->channels >= 4u && fi->has_alpha)
                                        ? A7XX_TEX_SWIZ_W : A7XX_TEX_SWIZ_ONE);
            /* GMEM TILE_2 stores RB attachments in identity WZYX channel order (swap=0). */
            desc[0] = ((uint32_t)A7XX_TILE_2 & 0x3u) |
                      (fi->is_srgb ? (1u << 2) : 0u) |
                      ((swiz0 & 0x7u) << 4) |
                      ((swiz1 & 0x7u) << 7) |
                      ((swiz2 & 0x7u) << 10) |
                      ((swiz3 & 0x7u) << 13) |
                      ((samp_log2 & 0x3u) << 20) |
                      (((uint32_t)fi->tex_fmt & 0xffu) << 22);
            desc[1] = (pass->width & 0x7fffu) | ((pass->height & 0x7fffu) << 15);
            desc[2] = ((pitch & 0x3fffffu) << 7) | (((uint32_t)A7XX_TEX_TYPE_2D & 0x7u) << 29);
            desc[4] = (uint32_t)(gmem_iova & 0xffffffffULL);
            desc[5] = (uint32_t)((gmem_iova >> 32) & 0x1ffffULL) | (1u << 17);
        } else if (!c->memoryless && c->bo) {
            if (c->layout) {
                struct a7xx_tex_view_desc tv;
                memset(&tv, 0, sizeof(tv));
                tv.layout = c->layout;
                tv.base_iova = c->bo->iova + c->offset;
                tv.format_override = fmt;
                tv.base_mip = c->mip_level;
                tv.mip_count = 1u;
                tv.base_layer = c->array_layer;
                tv.layer_count = 1u;
                tv.swiz[0] = A7XX_TEX_SWIZ_X;
                tv.swiz[1] = A7XX_TEX_SWIZ_Y;
                tv.swiz[2] = A7XX_TEX_SWIZ_Z;
                tv.swiz[3] = A7XX_TEX_SWIZ_W;
                (void)a7xx_pack_tex_const64(desc, &tv);
            } else {
                uint32_t pitch = attach_pitch(NULL, c->mip_level, c->pitch, fmt, pass->width);
                uint64_t sys_iova = c->bo->iova + c->offset;
                desc[0] = ((uint32_t)A7XX_TILE_LINEAR & 0x3u) |
                          (fi->is_srgb ? (1u << 2) : 0u) |
                          ((0u & 0x7u) << 4) |
                          ((1u & 0x7u) << 7) |
                          ((2u & 0x7u) << 10) |
                          ((3u & 0x7u) << 13) |
                          ((samp_log2 & 0x3u) << 20) |
                          (((uint32_t)fi->tex_fmt & 0xffu) << 22) |
                          (((uint32_t)fi->swap & 0x3u) << 30);
                desc[1] = (pass->width & 0x7fffu) | ((pass->height & 0x7fffu) << 15);
                desc[2] = ((pitch & 0x3fffffu) << 7) | (((uint32_t)A7XX_TEX_TYPE_2D & 0x7u) << 29);
                desc[4] = (uint32_t)(sys_iova & 0xffffffffULL);
                desc[5] = (uint32_t)((sys_iova >> 32) & 0x1ffffULL) | (1u << 17);
            }
        }
        memcpy(base_ptr + (size_t)i * 64u, desc, sizeof(desc));
    }
    m2a_bo_sync_cache(enc->fb_desc_bo, 0ULL, (uint64_t)pass->color_count * 64ULL, M2A_CACHE_CLEAN);

    a7xx_gfx_state_bind_bindless(&enc->gfx, 5u,
                                 enc->fb_desc_bo->iova, M2A_BINDLESS_DESCRIPTOR_64B);
    return M2A_OK;
}

/* Re-establish a clean CP/HLSQ/VFD/VPC/RB baseline at the start of every render pass IB. */
static void emit_rp_static_regs(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    /* Turnip Gen7 keeps CP in BR | CONCURRENT_BIN_DISABLE everywhere (no BOTH/BV). */
    a7xx_emit_thread_control_ex(cs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_emit_skip_ib2_enable_global(cs, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD,
                       0x3fu | (1u << 6) | (1u << 7) | (0xffu << 9) | (0xffu << 17));
    a7xx_emit_wait_for_idle(cs);
    a7xx_emit_disable_draw_states(cs);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_MODE_CONTROL, 0x5u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_TP_MODE_CNTL, 0xa2u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FLOAT_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_ADD_OFFSET, 0x1u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_MODE_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_ALPHA_CONTROL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_DITHER_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_DITHER_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_MAX_LAYER_INDEX, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8811, 0x10u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8818, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_88F0, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8E09, 0x4u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_CONTROL_5_REG, 0xfcu);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_POINT_COORD_INVERT, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_DISABLE, 0x1u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_STREAM_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_SO_STREAM_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0, 0u);
    if (chip && chip->gpu_id >= 750u) {
        m2a_cs_write_reg32(cs, 0x930au, 0u);
        m2a_cs_write_reg32(cs, 0x960au, 1u);
    }
}

static void emit_gmem_vsc_and_binning(struct m2a_cs *cs,
                                      struct a7xx_render_encoder *enc,
                                      uint64_t draw_cs_iova,
                                      uint32_t draw_dwords) {
    const struct m2a_render_pass *pass = enc->pass;
    const struct a7xx_gmem_config *cfg = &enc->gmem;

    uint64_t prim_va = enc->vsc_bo->iova;
    uint64_t draw_va = prim_va + (uint64_t)A7XX_VSC_PRIM_STRM_PITCH * M2A_A750_NUM_VSC_PIPES;
    uint64_t size_va = draw_va + (uint64_t)A7XX_VSC_DRAW_STRM_PITCH * M2A_A750_NUM_VSC_PIPES;

    /* Latch VSC stream addresses while CONCURRENT_BIN_DISABLE is active (BR). */
    m2a_cs_pkt7(cs, M2A_CP_SET_PSEUDO_REG, 9u);
    m2a_cs_emit(cs, 8u); /* DRAW_STRM_ADDRESS */
    m2a_cs_emit64(cs, draw_va);
    m2a_cs_emit(cs, 9u); /* DRAW_STRM_SIZE_ADDRESS */
    m2a_cs_emit64(cs, size_va);
    m2a_cs_emit(cs, 10u); /* PRIM_STRM_ADDRESS */
    m2a_cs_emit64(cs, prim_va);

    emit_bin_control(cs, cfg->bin_w, cfg->bin_h, true);
    emit_window_scissor(cs, 0u, 0u, pass->width - 1u, pass->height - 1u);

    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_VISIBILITY);
    a7xx_emit_set_visibility_override(cs, 1u);
    a7xx_emit_set_mode(cs, 1u);
    a7xx_emit_wait_for_idle(cs);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_MODE_CNTL, 1u); /* BINNING_PASS */

    uint32_t vsc_bin_sz = ((cfg->bin_w >> 5) & 0x3fu) | (((cfg->bin_h >> 4) & 0x7fu) << 8);
    uint32_t vsc_bin_cnt = ((cfg->nbins_x & 0x3ffu) << 1) | ((cfg->nbins_y & 0x3ffu) << 11);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VSC_BIN_SIZE, vsc_bin_sz);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VSC_BIN_COUNT, vsc_bin_cnt);

    m2a_cs_pkt4(cs, M2A_REG_A7XX_VSC_PIPE_CONFIG(0), M2A_A750_NUM_VSC_PIPES);
    for (uint32_t p = 0u; p < M2A_A750_NUM_VSC_PIPES; p++) {
        m2a_cs_emit(cs, cfg->pipe_config[p]);
    }

    m2a_cs_pkt4(cs, M2A_REG_A7XX_VSC_PRIM_STRM_PITCH, 2u);
    m2a_cs_emit(cs, A7XX_VSC_PRIM_STRM_PITCH);
    m2a_cs_emit(cs, A7XX_VSC_PRIM_STRM_PITCH - A7XX_VSC_PAD);

    m2a_cs_pkt4(cs, M2A_REG_A7XX_VSC_DRAW_STRM_PITCH, 2u);
    m2a_cs_emit(cs, A7XX_VSC_DRAW_STRM_PITCH);
    m2a_cs_emit(cs, A7XX_VSC_DRAW_STRM_PITCH - A7XX_VSC_PAD);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VSC_UNKNOWN_0D08, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_UNK_2C, 0u, 0u, 0u);
    emit_window_offset(cs, 0u, 0u);

    if (draw_cs_iova != 0ULL && draw_dwords > 0u) {
        m2a_cs_pkt7(cs, M2A_CP_INDIRECT_BUFFER, 3u);
        m2a_cs_emit64(cs, draw_cs_iova);
        m2a_cs_emit(cs, draw_dwords);
        a7xx_emit_disable_draw_states(cs);
    }

    a7xx_emit_event_write7(cs, M2A_VGT_UNK_2D, 0u, 0u, 0u);
    a7xx_emit_event_write7(cs, M2A_VGT_CACHE_CLEAN, 0u, 0u, 0u);
    a7xx_emit_wait_for_idle(cs);
    a7xx_emit_wait_for_me(cs);

    a7xx_emit_set_visibility_override(cs, 0u);
    a7xx_emit_set_mode(cs, 0u);
}

static void emit_gmem_render_tiles(struct a7xx_render_encoder *enc,
                                   const struct m2a_chip_info *chip) {
    struct m2a_cs *cs = enc->cs;
    const struct m2a_render_pass *pass = enc->pass;
    const struct a7xx_gmem_config *cfg = &enc->gmem;

    uint32_t draw_dwords = enc->draw_cs_bo ? m2a_cs_dwords(&enc->draw_cs) : 0u;
    uint64_t draw_iova = enc->draw_cs_bo ? enc->draw_cs_bo->iova : 0ULL;
    if (enc->draw_cs_bo && draw_dwords > 0u) {
        m2a_bo_sync_cache(enc->draw_cs_bo, 0ULL, (uint64_t)draw_dwords * 4ULL, M2A_CACHE_CLEAN);
    }

    bool hw_bin = pass->force_hw_binning && cfg->hw_binning &&
                  (enc->vsc_bo != NULL) && (draw_dwords > 0u);

    if (!m2a_cs_reserve(cs, 384u)) {
        return;
    }

    if (pass->timestamp_bo) {
        uint64_t ts_iova = pass->timestamp_bo->iova + pass->timestamp_offset;
        a7xx_emit_wait_for_idle(cs);
        a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, ts_iova);
    }

    emit_rp_static_regs(cs, chip);

    /* A750 GMEM tile render begin registers (RB_UNKNOWN_8812 = 0x0). */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8812, 0x0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8E06, 0x0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8007, 0x0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8110, 0x2u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_CLEAR_MODE, 1u); /* CLEAR_MODE_GMEM */

    uint32_t begin_flush = M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |
                           M2A_INVAL_CCU_COLOR | M2A_INVAL_CCU_DEPTH |
                           M2A_INVAL_UCHE | M2A_WAIT_FOR_IDLE;
    if (enc->flush_st) {
        for (uint32_t i = 0u; i < pass->color_count; i++) {
            if (pass->colors[i].bo) {
                begin_flush |= m2a_flush_consume_read(enc->flush_st, pass->colors[i].bo,
                                                      M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE);
            }
        }
        if (pass->has_ds && pass->ds.bo) {
            begin_flush |= m2a_flush_consume_read(enc->flush_st, pass->ds.bo,
                                                  M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE);
        }
    }
    a7xx_hw_emit_flush(cs, enc->flush_st, begin_flush);
    emit_gmem_ccu_cntl(cs, cfg);
    emit_mrt_and_ds_state(cs, pass, cfg);
    a7xx_emit_msaa_state(cs, enc->pass_samples, enc->pass_samples <= 1u);

    if (hw_bin) {
        emit_gmem_vsc_and_binning(cs, enc, draw_iova, draw_dwords);
        a7xx_emit_skip_ib2_enable_local(cs, 1u);
    } else if (cfg->hw_binning_possible && cfg->used_pipes > 0u) {
        m2a_cs_pkt4(cs, M2A_REG_A7XX_VSC_STATE(0), cfg->used_pipes);
        for (uint32_t p = 0u; p < cfg->used_pipes; p++) {
            m2a_cs_emit(cs, ~0u);
        }
    }

    for (uint32_t py = 0u; py < cfg->npipes_y; py++) {
        uint32_t pipe_row = py * cfg->npipes_x;
        for (uint32_t p_i = 0u; p_i < cfg->npipes_x; p_i++) {
            uint32_t px = (py & 1u) ? (cfg->npipes_x - 1u - p_i) : p_i;
            uint32_t pipe = pipe_row + px;
            uint32_t tx1 = px * cfg->pipe_w;
            uint32_t ty1 = py * cfg->pipe_h;
            uint32_t tx2 = tx1 + cfg->pipe_w;
            if (tx2 > cfg->nbins_x) {
                tx2 = cfg->nbins_x;
            }
            uint32_t ty2 = ty1 + cfg->pipe_h;
            if (ty2 > cfg->nbins_y) {
                ty2 = cfg->nbins_y;
            }
            uint32_t row_w = tx2 - tx1;
            uint32_t slot_row = 0u;

            for (uint32_t ty = ty1; ty < ty2; ty++) {
                for (uint32_t t_i = 0u; t_i < row_w; t_i++) {
                    uint32_t ltx = (ty & 1u) ? (row_w - 1u - t_i) : t_i;
                    uint32_t tx = tx1 + ltx;
                    uint32_t slot = slot_row + ltx;

                    if (!m2a_cs_reserve(cs, 512u)) {
                        return;
                    }

                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RENDER_START | M2A_A7XX_RM_USES_GMEM);
                    emit_bin_control(cs, cfg->bin_w, cfg->bin_h, false);
                    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_MODE_CNTL, 0u);

                    uint32_t x1 = cfg->bin_w * tx;
                    uint32_t y1 = cfg->bin_h * ty;
                    uint32_t x2 = x1 + cfg->bin_w;
                    uint32_t y2 = y1 + cfg->bin_h;
                    if (x2 > 16384u) {
                        x2 = 16384u;
                    }
                    if (y2 > 16384u) {
                        y2 = 16384u;
                    }
                    emit_window_scissor(cs, x1, y1, x2 - 1u, y2 - 1u);
                    emit_window_offset(cs, x1, y1);

                    if (hw_bin) {
                        a7xx_emit_wait_for_me(cs);
                        a7xx_emit_set_mode(cs, 0u);
                        m2a_cs_pkt7(cs, M2A_CP_SET_BIN_DATA5_OFFSET, 4u);
                        m2a_cs_emit(cs, cfg->pipe_sizes[pipe] | ((slot & 0x1fu) << 22));
                        m2a_cs_emit(cs, pipe * A7XX_VSC_DRAW_STRM_PITCH);
                        m2a_cs_emit(cs, pipe * 4u);
                        m2a_cs_emit(cs, pipe * A7XX_VSC_PRIM_STRM_PITCH);
                        a7xx_emit_set_visibility_override(cs, 0u);
                        a7xx_emit_set_mode(cs, 0u);
                    } else {
                        a7xx_emit_set_visibility_override(cs, 1u);
                        a7xx_emit_set_mode(cs, 0u);
                    }

                    emit_tile_clears_and_loads(cs, pass, cfg,
                                               pass->uses_fb_fetch || enc->fb_desc_bo != NULL);

                    if (draw_iova != 0ULL && draw_dwords > 0u) {
                        if (hw_bin) {
                            a7xx_emit_skip_ib2_enable_global(cs, 1u);
                        }
                        m2a_cs_pkt7(cs, M2A_CP_INDIRECT_BUFFER, 3u);
                        m2a_cs_emit64(cs, draw_iova);
                        m2a_cs_emit(cs, draw_dwords);
                        if (hw_bin) {
                            a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_END_OF_DRAWS |
                                                     M2A_A7XX_RM_USES_GMEM);
                        }
                        a7xx_emit_disable_draw_states(cs);
                    } else if (hw_bin) {
                        a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_END_OF_DRAWS |
                                                 M2A_A7XX_RM_USES_GMEM);
                    }

                    a7xx_emit_skip_ib2_enable_global(cs, 0u);
                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM);
                    emit_tile_stores_and_resolves(enc, cs, pass, cfg);

                    a7xx_emit_wait_for_idle(cs);
                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RENDER_END);
                }
                slot_row += row_w;
            }
        }
    }

    if (m2a_cs_reserve(cs, 16u)) {
        if (hw_bin) {
            a7xx_emit_skip_ib2_enable_local(cs, 0u);
        }
        a7xx_emit_event_write7(cs, M2A_VGT_LRZ_FLUSH, 0u, 0u, 0u);
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_RESOLVE_CLEAN, 0u, 0u, 0u);
        a7xx_emit_disable_draw_states(cs);
        a7xx_emit_wait_for_idle(cs);
    }
    (void)chip;
}

static void emit_sysmem_begin_regs(struct a7xx_render_encoder *enc,
                                   const struct m2a_render_pass *pass,
                                   const struct m2a_chip_info *chip) {
    struct m2a_cs *cs = enc->cs;
    uint32_t w_br = pass->width ? (pass->width - 1u) : 0u;
    uint32_t h_br = pass->height ? (pass->height - 1u) : 0u;

    if (pass->timestamp_bo) {
        uint64_t ts_iova = pass->timestamp_bo->iova + pass->timestamp_offset;
        a7xx_emit_wait_for_idle(cs);
        a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, ts_iova);
    }

    emit_window_scissor(cs, 0u, 0u, w_br, h_br);
    emit_window_offset(cs, 0u, 0u);

    /* force_lrz_write_dis = (1 << 21), render_mode = RENDERING_PASS (0). */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_BIN_CONTROL, (1u << 21));
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BIN_CONTROL, (1u << 21));
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BIN_CONTROL2, 0u);

    emit_rp_static_regs(cs, chip);

    /* A750 Direct Sysmem setup registers (RB_UNKNOWN_8812 = all buffers in sysmem). */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8812, 0x3ffu);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8E06, 0x02082000u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8007, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8110, 0x2u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_CLEAR_MODE, 0u);

    a7xx_emit_set_marker(cs, M2A_A7XX_RM_DIRECT_RENDER);

    /* Flush/invalidate CCU at Direct Sysmem transition before any clears or draws. */
    uint32_t begin_flush = M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |
                           M2A_INVAL_CCU_COLOR | M2A_INVAL_CCU_DEPTH |
                           M2A_INVAL_UCHE | M2A_WAIT_FOR_IDLE;
    if (enc->flush_st) {
        for (uint32_t i = 0u; i < pass->color_count; i++) {
            if (pass->colors[i].bo) {
                begin_flush |= m2a_flush_consume_read(enc->flush_st, pass->colors[i].bo,
                                                      M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE);
            }
        }
        if (pass->has_ds && pass->ds.bo) {
            begin_flush |= m2a_flush_consume_read(enc->flush_st, pass->ds.bo,
                                                  M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE);
        }
    }
    a7xx_hw_emit_flush(cs, enc->flush_st, begin_flush);
    a7xx_emit_sysmem_ccu_cntl(cs, chip);

    a7xx_emit_set_visibility_override(cs, 1u);
    a7xx_emit_set_mode(cs, 0u);

    emit_sysmem_clears(enc, pass);
    emit_mrt_and_ds_state(cs, pass, NULL);
    a7xx_emit_msaa_state(cs, 1u, true);
}

static struct m2a_cs *active_draw_cs(struct a7xx_render_encoder *enc) {
    if (enc->use_gmem && enc->draw_cs_bo) {
        return &enc->draw_cs;
    }
    return enc->cs;
}

static void release_encoder_bos(struct a7xx_render_encoder *enc) {
    if (enc->owned_cs_bo) {
        m2a_bo_release(enc->owned_cs_bo);
        enc->owned_cs_bo = NULL;
    }
    if (enc->draw_cs_bo) {
        m2a_bo_release(enc->draw_cs_bo);
        enc->draw_cs_bo = NULL;
    }
    if (enc->state_cs_bo) {
        m2a_bo_release(enc->state_cs_bo);
        enc->state_cs_bo = NULL;
    }
    if (enc->vsc_bo) {
        m2a_bo_release(enc->vsc_bo);
        enc->vsc_bo = NULL;
    }
    if (enc->fb_desc_bo) {
        m2a_bo_release(enc->fb_desc_bo);
        enc->fb_desc_bo = NULL;
    }
}

m2a_status_t a7xx_render_pass_begin(struct m2a_cmdbuf *cb,
                                    const struct m2a_render_pass *pass,
                                    struct a7xx_render_encoder **out_enc) {
    if (!pass || !out_enc || pass->width == 0u || pass->height == 0u ||
        pass->color_count > M2A_A7XX_MAX_MRTS) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_device *dev = cb ? m2a_cmdbuf_device(cb) : NULL;
    const struct m2a_chip_info *chip = pass->chip
                                           ? pass->chip
                                           : (dev ? m2a_device_chip_info(dev) : NULL);

    bool use_gmem = false;
    struct a7xx_gmem_config gmem_cfg;
    m2a_status_t plan_rc = a7xx_render_plan_gmem(pass, chip, &use_gmem, &gmem_cfg);
    if (plan_rc != M2A_OK) {
        return plan_rc;
    }

    struct a7xx_render_encoder *enc = NULL;
    struct m2a_arena *arena = cb ? m2a_cmdbuf_arena(cb) : NULL;
    if (arena) {
        enc = (struct a7xx_render_encoder *)m2a_arena_alloc(arena, sizeof(*enc), 16u);
    } else {
        enc = (struct a7xx_render_encoder *)calloc(1u, sizeof(*enc));
    }
    if (!enc) {
        return M2A_ERR_NO_MEM;
    }
    memset(enc, 0, sizeof(*enc));
    enc->cb = cb;
    enc->dev = dev;
    enc->pass = pass;
    enc->use_gmem = use_gmem;
    enc->gmem = gmem_cfg;
    enc->pass_samples = compute_pass_samples(pass);
    a7xx_gfx_state_reset(&enc->gfx);

    enc->flush_st = cb ? m2a_cmdbuf_flush_state(cb) : NULL;
    if (!enc->flush_st) {
        m2a_flush_state_init(&enc->local_flush, arena);
        enc->flush_st = &enc->local_flush;
    }

    if (cb) {
        for (uint32_t i = 0u; i < pass->color_count; i++) {
            if (pass->colors[i].bo &&
                m2a_cmdbuf_attach_bo(cb, pass->colors[i].bo) != M2A_OK) {
                return M2A_ERR_IO;
            }
            if (pass->colors[i].resolve_bo &&
                m2a_cmdbuf_attach_bo(cb, pass->colors[i].resolve_bo) != M2A_OK) {
                return M2A_ERR_IO;
            }
        }
        if (pass->has_ds && pass->ds.bo &&
            m2a_cmdbuf_attach_bo(cb, pass->ds.bo) != M2A_OK) {
            return M2A_ERR_IO;
        }
        if (pass->timestamp_bo &&
            m2a_cmdbuf_attach_bo(cb, pass->timestamp_bo) != M2A_OK) {
            return M2A_ERR_IO;
        }
        a7xx_cb_ensure_end_flush(cb);
    }

    if (pass->cs) {
        enc->cs = pass->cs;
    } else {
        if (!enc->dev) {
            if (!arena) {
                free(enc);
            }
            return M2A_ERR_INVALID_ARG;
        }
        uint64_t cs_sz = use_gmem ? 262144ULL : 65536ULL;
        m2a_status_t rc = m2a_bo_alloc(enc->dev, cs_sz,
                                       M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                       true, &enc->owned_cs_bo);
        if (rc != M2A_OK) {
            if (!arena) {
                free(enc);
            }
            return rc;
        }
        rc = m2a_cs_init(&enc->owned_cs, enc->owned_cs_bo);
        if (rc != M2A_OK) {
            release_encoder_bos(enc);
            if (!arena) {
                free(enc);
            }
            return rc;
        }
        enc->cs = &enc->owned_cs;
    }

    if (!m2a_cs_reserve(enc->cs, 512u)) {
        release_encoder_bos(enc);
        if (!arena) {
            free(enc);
        }
        return M2A_ERR_NO_MEM;
    }

    if (enc->dev) {
        m2a_status_t src = m2a_bo_alloc(enc->dev, 131072ULL,
                                        M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                        true, &enc->state_cs_bo);
        if (src != M2A_OK || m2a_cs_init(&enc->state_cs, enc->state_cs_bo) != M2A_OK ||
            (cb && m2a_cmdbuf_attach_bo(cb, enc->state_cs_bo) != M2A_OK)) {
            release_encoder_bos(enc);
            if (!arena) {
                free(enc);
            }
            return src != M2A_OK ? src : M2A_ERR_IO;
        }
    }

    if (use_gmem && enc->dev) {
        m2a_status_t rc = m2a_bo_alloc(enc->dev, 262144ULL,
                                       M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                       true, &enc->draw_cs_bo);
        if (rc != M2A_OK || m2a_cs_init(&enc->draw_cs, enc->draw_cs_bo) != M2A_OK ||
            (cb && m2a_cmdbuf_attach_bo(cb, enc->draw_cs_bo) != M2A_OK)) {
            release_encoder_bos(enc);
            if (!arena) {
                free(enc);
            }
            return rc != M2A_OK ? rc : M2A_ERR_IO;
        }

        if (pass->force_hw_binning && enc->gmem.hw_binning) {
            uint64_t vsc_bytes = (uint64_t)A7XX_VSC_PRIM_STRM_PITCH * M2A_A750_NUM_VSC_PIPES +
                                 (uint64_t)A7XX_VSC_DRAW_STRM_PITCH * M2A_A750_NUM_VSC_PIPES +
                                 (uint64_t)M2A_A750_NUM_VSC_PIPES * 4ULL;
            rc = m2a_bo_alloc(enc->dev, vsc_bytes, M2A_BO_GPU_READ_WRITE, true, &enc->vsc_bo);
            if (rc != M2A_OK || (cb && m2a_cmdbuf_attach_bo(cb, enc->vsc_bo) != M2A_OK)) {
                release_encoder_bos(enc);
                if (!arena) {
                    free(enc);
                }
                return rc != M2A_OK ? rc : M2A_ERR_IO;
            }
        }

        if (pass->uses_fb_fetch) {
            rc = ensure_fb_fetch_descriptor(enc, chip);
            if (rc != M2A_OK) {
                release_encoder_bos(enc);
                if (!arena) {
                    free(enc);
                }
                return rc;
            }
        }
    } else if (!use_gmem) {
        emit_sysmem_begin_regs(enc, pass, chip);
        if (pass->uses_fb_fetch) {
            (void)ensure_fb_fetch_descriptor(enc, chip);
        }
    }

    enc->active = true;
    enc->has_prim_override = false;
    *out_enc = enc;
    return M2A_OK;
}

void a7xx_render_bind_pipeline(struct a7xx_render_encoder *enc,
                               const struct a7xx_graphics_pipeline *pipe) {
    if (!enc || !enc->active || !pipe) {
        return;
    }
    if (enc->cb) {
        if (pipe->vs_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, pipe->vs_bo);
        }
        if (pipe->fs_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, pipe->fs_bo);
        }
        for (uint32_t i = 0u; i < 4u; i++) {
            if (pipe->aux_bos[i]) {
                (void)m2a_cmdbuf_attach_bo(enc->cb, pipe->aux_bos[i]);
            }
        }
    }
    enc->has_prim_override = false;
    a7xx_gfx_state_bind_pipeline(&enc->gfx, pipe);
    if (pipe->uses_fb_fetch && !enc->fb_desc_bo && enc->pass) {
        const struct m2a_chip_info *chip =
            enc->pass->chip ? enc->pass->chip : (enc->dev ? m2a_device_chip_info(enc->dev) : NULL);
        (void)ensure_fb_fetch_descriptor(enc, chip);
    }
}

void a7xx_render_bind_prim_type(struct a7xx_render_encoder *enc,
                                enum a7xx_prim_type prim_type) {
    if (!enc || !enc->active) {
        return;
    }
    enc->has_prim_override = true;
    enc->prim_type_override = prim_type;
}

void a7xx_render_bind_rasterizer(struct a7xx_render_encoder *enc,
                                 const struct a7xx_rasterizer_cso *rast) {
    if (enc && enc->active) {
        a7xx_gfx_state_bind_rasterizer(&enc->gfx, rast);
    }
}

void a7xx_render_bind_blend(struct a7xx_render_encoder *enc,
                            const struct a7xx_blend_cso *blend) {
    if (enc && enc->active) {
        a7xx_gfx_state_bind_blend(&enc->gfx, blend);
    }
}

void a7xx_render_bind_depth_stencil(struct a7xx_render_encoder *enc,
                                    const struct a7xx_depth_stencil_cso *ds) {
    if (enc && enc->active) {
        a7xx_gfx_state_bind_depth_stencil(&enc->gfx, ds);
    }
}

void a7xx_render_bind_viewport_scissor(struct a7xx_render_encoder *enc,
                                       const struct a7xx_viewport_scissor_cso *vp) {
    if (enc && enc->active) {
        a7xx_gfx_state_bind_viewport_scissor(&enc->gfx, vp);
    }
}

void a7xx_render_bind_vertex_input(struct a7xx_render_encoder *enc,
                                   const struct a7xx_vertex_input_cso *vi) {
    if (enc && enc->active) {
        a7xx_gfx_state_bind_vertex_input(&enc->gfx, vi);
    }
}

void a7xx_render_bind_vb(struct a7xx_render_encoder *enc, uint32_t binding,
                         struct m2a_bo *bo, uint64_t offset, uint32_t size, uint32_t stride) {
    if (!enc || !enc->active || !bo) {
        return;
    }
    if (enc->cb) {
        (void)m2a_cmdbuf_attach_bo(enc->cb, bo);
    }
    if (enc->flush_st) {
        uint32_t haz = m2a_flush_consume_read(enc->flush_st, bo,
                                              M2A_FLUSH_UCHE | M2A_INVAL_UCHE | M2A_FLUSH_CCU_COLOR);
        if (haz != M2A_FLUSH_NONE) {
            a7xx_hw_emit_flush(active_draw_cs(enc), enc->flush_st, haz | M2A_WAIT_MEM_WRITES);
        }
    }
    a7xx_gfx_state_bind_vb(&enc->gfx, binding, bo->iova + offset, size, stride);
}

void a7xx_render_bind_bindless(struct a7xx_render_encoder *enc, uint32_t set_idx,
                               struct m2a_bo *bo, uint64_t offset, uint32_t desc_sz) {
    if (!enc || !enc->active || !bo) {
        return;
    }
    if (enc->cb) {
        (void)m2a_cmdbuf_attach_bo(enc->cb, bo);
    }
    a7xx_gfx_state_bind_bindless(&enc->gfx, set_idx, bo->iova + offset, desc_sz);
}

void a7xx_render_set_vs_consts(struct a7xx_render_encoder *enc, uint32_t dst_vec4,
                               const uint32_t *dwords, uint32_t dword_count) {
    if (enc && enc->active) {
        a7xx_gfx_state_set_vs_consts(&enc->gfx, dst_vec4, dwords, dword_count);
    }
}

void a7xx_render_set_fs_consts(struct a7xx_render_encoder *enc, uint32_t dst_vec4,
                               const uint32_t *dwords, uint32_t dword_count) {
    if (enc && enc->active) {
        a7xx_gfx_state_set_fs_consts(&enc->gfx, dst_vec4, dwords, dword_count);
    }
}

void a7xx_render_set_blend_constants(struct a7xx_render_encoder *enc,
                                     float r, float g, float b, float a) {
    if (!enc || !enc->active) {
        return;
    }
    enc->dynamic_blend_constants[0] = r;
    enc->dynamic_blend_constants[1] = g;
    enc->dynamic_blend_constants[2] = b;
    enc->dynamic_blend_constants[3] = a;
    enc->has_dynamic_blend_constants = true;
}

void a7xx_render_set_stencil_ref(struct a7xx_render_encoder *enc,
                                 uint8_t front_ref, uint8_t back_ref) {
    if (!enc || !enc->active) {
        return;
    }
    enc->dynamic_stencil_ref_front = front_ref;
    enc->dynamic_stencil_ref_back = back_ref;
    enc->has_dynamic_stencil_ref = true;
}

static void emit_dynamic_blend_and_stencil_ref(const struct a7xx_render_encoder *enc,
                                               struct m2a_cs *cs) {
    if (enc->has_dynamic_blend_constants) {
        uint32_t dw[4];
        memcpy(dw, enc->dynamic_blend_constants, sizeof(dw));
        m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLEND_RED_F32, 4u);
        for (uint32_t i = 0u; i < 4u; i++) {
            m2a_cs_emit(cs, dw[i]);
        }
    }
    if (enc->has_dynamic_stencil_ref) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_STENCILREF,
                           (uint32_t)enc->dynamic_stencil_ref_front |
                               ((uint32_t)enc->dynamic_stencil_ref_back << 8));
    }
}

struct a7xx_draw_state_slot {
    uint32_t gid;
    uint32_t dwords;
    uint64_t iova;
};

static bool ensure_state_cs_space(struct a7xx_render_encoder *enc, uint32_t needed_dwords) {
    if (!enc || !enc->state_cs_bo || enc->encode_failed) {
        return false;
    }
    if (m2a_cs_reserve(&enc->state_cs, needed_dwords)) {
        return true;
    }
    if (!enc->dev) {
        enc->encode_failed = true;
        return false;
    }
    uint32_t used = m2a_cs_dwords(&enc->state_cs);
    if (used > 0u) {
        m2a_bo_sync_cache(enc->state_cs_bo, 0ULL, (uint64_t)used * 4ULL, M2A_CACHE_CLEAN);
    }
    uint64_t alloc_bytes = 131072ULL;
    if ((uint64_t)needed_dwords * 4ULL > alloc_bytes) {
        alloc_bytes = ((uint64_t)needed_dwords * 4ULL + 4095ULL) & ~4095ULL;
    }
    struct m2a_bo *new_bo = NULL;
    if (m2a_bo_alloc(enc->dev, alloc_bytes,
                     M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                     true, &new_bo) != M2A_OK ||
        !new_bo) {
        enc->encode_failed = true;
        return false;
    }
    if ((enc->cb && m2a_cmdbuf_attach_bo(enc->cb, new_bo) != M2A_OK) ||
        m2a_cs_init(&enc->state_cs, new_bo) != M2A_OK) {
        m2a_bo_release(new_bo);
        enc->encode_failed = true;
        return false;
    }
    m2a_bo_release(enc->state_cs_bo);
    enc->state_cs_bo = new_bo;
    if (!m2a_cs_reserve(&enc->state_cs, needed_dwords)) {
        enc->encode_failed = true;
        return false;
    }
    return true;
}

static bool emit_state_group_flag(struct a7xx_render_encoder *enc,
                                  uint32_t flag,
                                  uint32_t gid,
                                  uint32_t reserve_dw,
                                  struct a7xx_draw_state_slot *out_slot) {
    if (!ensure_state_cs_space(enc, reserve_dw)) {
        return false;
    }
    uint32_t start_dw = m2a_cs_dwords(&enc->state_cs);
    if (a7xx_gfx_state_emit_flag(&enc->gfx, flag, &enc->state_cs) != M2A_OK) {
        return false;
    }
    uint32_t end_dw = m2a_cs_dwords(&enc->state_cs);
    if (end_dw <= start_dw) {
        return false;
    }
    out_slot->gid = gid;
    out_slot->dwords = end_dw - start_dw;
    out_slot->iova = enc->state_cs_bo->iova + (uint64_t)start_dw * 4ULL;
    return true;
}

static void emit_draw_common(struct a7xx_render_encoder *enc, struct m2a_cs *dcs,
                             uint32_t vtx_offset, uint32_t first_inst) {
    if (enc->encode_failed) {
        return;
    }
    /* Reserve space up front so CS exhaustion cannot leave half-emitted draw state. */
    if (!m2a_cs_reserve(dcs, 96u)) {
        enc->encode_failed = true;
        return;
    }
    /* Tile-local / Sysmem Framebuffer Fetch RMW barrier between draws writing/reading target. */
    bool cur_fb_fetch = (enc->gfx.pipeline && enc->gfx.pipeline->uses_fb_fetch);
    bool did_wfi = false;
    if (cur_fb_fetch && enc->gmem_draw_count > 0u) {
        if (enc->use_gmem) {
            if (!enc->prev_draw_was_fb_fetch) {
                a7xx_emit_wait_for_idle(dcs);
                a7xx_emit_event_write7(dcs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
                did_wfi = true;
            }
        } else {
            a7xx_hw_emit_flush(dcs, enc->flush_st,
                               M2A_FLUSH_CCU_COLOR | M2A_INVAL_CCU_COLOR |
                               M2A_FLUSH_UCHE | M2A_INVAL_UCHE |
                               M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE);
            did_wfi = true;
        }
    }

    if (enc->state_cs_bo != NULL) {
        static const struct {
            uint32_t flag;
            uint32_t gid;
            uint32_t reserve_dw;
        } pre_z_groups[] = {
            { A7XX_DIRTY_PIPELINE,   0u, 576u },
            { A7XX_DIRTY_RAST,       1u,  64u },
            { A7XX_DIRTY_BLEND,      2u,  96u },
            { A7XX_DIRTY_DS,         3u,  64u },
            { A7XX_DIRTY_VP_SCISSOR, 4u, 128u },
            { A7XX_DIRTY_VFD_ATTRS,  5u, 128u },
            { A7XX_DIRTY_VFD_BUFS,   6u, 128u },
        };
        uint32_t orig_dirty = enc->gfx.dirty_mask;
        bool need_z_mode =
            (orig_dirty & (A7XX_DIRTY_PIPELINE | A7XX_DIRTY_DS | A7XX_DIRTY_BLEND)) != 0u;

        struct a7xx_draw_state_slot slots[10];
        uint32_t slot_cnt = 0u;

        for (uint32_t i = 0u; i < (uint32_t)(sizeof(pre_z_groups) / sizeof(pre_z_groups[0])); i++) {
            if ((orig_dirty & pre_z_groups[i].flag) != 0u &&
                emit_state_group_flag(enc, pre_z_groups[i].flag,
                                      pre_z_groups[i].gid, pre_z_groups[i].reserve_dw,
                                      &slots[slot_cnt])) {
                slot_cnt++;
            }
            if (enc->encode_failed) {
                return;
            }
        }

        if (need_z_mode && (enc->gfx.ds || enc->gfx.pipeline)) {
            if (!ensure_state_cs_space(enc, 16u)) {
                return;
            }
            uint32_t start_dw = m2a_cs_dwords(&enc->state_cs);
            if (a7xx_gfx_state_emit_z_mode(&enc->gfx, &enc->state_cs) == M2A_OK) {
                uint32_t end_dw = m2a_cs_dwords(&enc->state_cs);
                if (end_dw > start_dw) {
                    slots[slot_cnt].gid = 7u;
                    slots[slot_cnt].dwords = end_dw - start_dw;
                    slots[slot_cnt].iova = enc->state_cs_bo->iova + (uint64_t)start_dw * 4ULL;
                    slot_cnt++;
                }
            }
        }

        if ((orig_dirty & A7XX_DIRTY_BINDLESS) != 0u &&
            emit_state_group_flag(enc, A7XX_DIRTY_BINDLESS, 8u, 64u, &slots[slot_cnt])) {
            slot_cnt++;
        }
        if (enc->encode_failed) {
            return;
        }

        /* Group 9: dynamic constants (reloaded whenever Group 0 invalidated state) + dynamic overrides + VFD offsets. */
        if (!ensure_state_cs_space(enc, 216u)) {
            return;
        }
        {
            uint32_t start_dw = m2a_cs_dwords(&enc->state_cs);
            if ((orig_dirty & (A7XX_DIRTY_VS_CONSTS | A7XX_DIRTY_PIPELINE)) != 0u) {
                (void)a7xx_gfx_state_emit_flag(&enc->gfx, A7XX_DIRTY_VS_CONSTS, &enc->state_cs);
            }
            if ((orig_dirty & (A7XX_DIRTY_FS_CONSTS | A7XX_DIRTY_PIPELINE)) != 0u) {
                (void)a7xx_gfx_state_emit_flag(&enc->gfx, A7XX_DIRTY_FS_CONSTS, &enc->state_cs);
            }
            if (enc->gfx.pipeline && enc->gfx.pipeline->vs_direct_driver_params) {
                uint32_t dp_dw[4] = { 0u, vtx_offset, first_inst, 0u };
                a7xx_emit_load_state6_direct(&enc->state_cs, M2A_CP_LOAD_STATE6_GEOM,
                                             enc->gfx.pipeline->vs_driver_params_dst_vec4,
                                             M2A_A7XX_ST_CONSTANTS, M2A_A7XX_SB_VS_SHADER,
                                             1u, dp_dw, 4u);
            }
            if (m2a_cs_reserve(&enc->state_cs, 16u)) {
                emit_dynamic_blend_and_stencil_ref(enc, &enc->state_cs);
                m2a_cs_write_reg32(&enc->state_cs, M2A_REG_A7XX_VFD_INDEX_OFFSET, vtx_offset);
                m2a_cs_write_reg32(&enc->state_cs, M2A_REG_A7XX_VFD_INSTANCE_START_OFFSET, first_inst);
            }
            uint32_t end_dw = m2a_cs_dwords(&enc->state_cs);
            if (end_dw > start_dw) {
                slots[slot_cnt].gid = 9u;
                slots[slot_cnt].dwords = end_dw - start_dw;
                slots[slot_cnt].iova = enc->state_cs_bo->iova + (uint64_t)start_dw * 4ULL;
                slot_cnt++;
            }
        }

        if (slot_cnt > 0u) {
            if (!m2a_cs_reserve(dcs, 1u + 3u * slot_cnt)) {
                enc->encode_failed = true;
                return;
            }
            m2a_cs_pkt7(dcs, M2A_CP_SET_DRAW_STATE, 3u * slot_cnt);
            for (uint32_t i = 0u; i < slot_cnt; i++) {
                a7xx_emit_set_draw_state_entry(dcs, slots[i].gid, slots[i].dwords,
                                               slots[i].iova, M2A_A7XX_DS_ALL, true);
            }
        }
        enc->gfx.dirty_mask = 0u;
        enc->prev_draw_was_fb_fetch = cur_fb_fetch;
        enc->gmem_draw_count++;
        return;
    }

    /* Inline fallback when no device/state_cs BO is attached (synthetic stack-CS tests). */
    if (!did_wfi && enc->gmem_draw_count > 0u &&
        (enc->gfx.dirty_mask & A7XX_DIRTY_PIPELINE) != 0u) {
        if (m2a_cs_reserve(dcs, 2u)) {
            a7xx_emit_wait_for_idle(dcs);
        }
    }

    (void)a7xx_gfx_state_flush_dirty(&enc->gfx, dcs);
    if (enc->gfx.pipeline && enc->gfx.pipeline->vs_direct_driver_params) {
        uint32_t dp_dw[4] = { 0u, vtx_offset, first_inst, 0u };
        a7xx_emit_load_state6_direct(dcs, M2A_CP_LOAD_STATE6_GEOM,
                                     enc->gfx.pipeline->vs_driver_params_dst_vec4,
                                     M2A_A7XX_ST_CONSTANTS, M2A_A7XX_SB_VS_SHADER,
                                     1u, dp_dw, 4u);
    }
    if (!m2a_cs_reserve(dcs, 24u)) {
        enc->encode_failed = true;
        return;
    }
    emit_dynamic_blend_and_stencil_ref(enc, dcs);
    m2a_cs_write_reg32(dcs, M2A_REG_A7XX_VFD_INDEX_OFFSET, vtx_offset);
    m2a_cs_write_reg32(dcs, M2A_REG_A7XX_VFD_INSTANCE_START_OFFSET, first_inst);
    enc->prev_draw_was_fb_fetch = cur_fb_fetch;
    enc->gmem_draw_count++;
}

void a7xx_render_draw(struct a7xx_render_encoder *enc, uint32_t vertex_count,
                      uint32_t instance_count, uint32_t first_vertex,
                      uint32_t first_instance) {
    if (!enc || !enc->active || enc->encode_failed || !enc->gfx.pipeline ||
        vertex_count == 0u || instance_count == 0u) {
        return;
    }
    struct m2a_cs *dcs = active_draw_cs(enc);
    uint32_t draw_idx = enc->gmem_draw_count;
    bool bc = (enc->pass && enc->pass->emit_draw_breadcrumbs);
    if (!m2a_cs_reserve(dcs, (bc ? 14u : 10u) + 96u)) {
        enc->encode_failed = true;
        return;
    }
    emit_draw_common(enc, dcs, first_vertex, first_instance);
    if (enc->encode_failed || !m2a_cs_reserve(dcs, bc ? 14u : 10u)) {
        enc->encode_failed = true;
        return;
    }
    if (!enc->prim_restart_valid || enc->prim_restart_enabled) {
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0, 0u);
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0, 0u);
        enc->prim_restart_valid = true;
        enc->prim_restart_enabled = false;
    }
    enum a7xx_prim_type pt = enc->has_prim_override ? enc->prim_type_override : enc->gfx.pipeline->prim_type;
    uint32_t prim = (uint32_t)pt & 0x3fu;
    uint32_t vis_cull = (enc->use_gmem && enc->vsc_bo != NULL) ? (1u << 8) : 0u;
    uint32_t initiator = prim | (2u << 6) | vis_cull;
    if (bc) {
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_CP_SCRATCH(0), 0xD0000000u | (draw_idx & 0xffffu));
    }
    m2a_cs_pkt7(dcs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(dcs, initiator);
    m2a_cs_emit(dcs, instance_count);
    m2a_cs_emit(dcs, vertex_count);
    if (bc) {
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_CP_SCRATCH(1), 0xE0000000u | (draw_idx & 0xffffu));
    }
}

void a7xx_render_draw_indexed(struct a7xx_render_encoder *enc,
                              struct m2a_bo *index_bo, uint64_t index_offset,
                              enum a7xx_index_size index_size, uint32_t max_index_count,
                              uint32_t index_count, uint32_t instance_count,
                              uint32_t first_index, int32_t vertex_offset,
                              uint32_t first_instance) {
    if (!enc || !enc->active || enc->encode_failed || !enc->gfx.pipeline || !index_bo ||
        index_count == 0u || instance_count == 0u) {
        return;
    }
    if (enc->cb) {
        (void)m2a_cmdbuf_attach_bo(enc->cb, index_bo);
    }
    struct m2a_cs *dcs = active_draw_cs(enc);
    uint32_t draw_idx = enc->gmem_draw_count;
    bool bc = (enc->pass && enc->pass->emit_draw_breadcrumbs);
    if (!m2a_cs_reserve(dcs, (bc ? 20u : 16u) + 96u)) {
        enc->encode_failed = true;
        return;
    }
    emit_draw_common(enc, dcs, (uint32_t)vertex_offset, first_instance);
    if (enc->encode_failed || !m2a_cs_reserve(dcs, bc ? 20u : 16u)) {
        enc->encode_failed = true;
        return;
    }
    uint32_t restart_idx = (index_size == A7XX_INDEX_16)
                               ? 0xffffu
                               : ((index_size == A7XX_INDEX_8) ? 0xffu : 0xffffffffu);
    if (!enc->prim_restart_valid || !enc->prim_restart_enabled) {
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0, 1u);
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0, 1u);
        enc->prim_restart_enabled = true;
    }
    if (!enc->prim_restart_valid || enc->restart_index_cached != restart_idx) {
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_PC_RESTART_INDEX, restart_idx);
        enc->restart_index_cached = restart_idx;
    }
    enc->prim_restart_valid = true;
    enum a7xx_prim_type pt = enc->has_prim_override ? enc->prim_type_override : enc->gfx.pipeline->prim_type;
    uint32_t prim = (uint32_t)pt & 0x3fu;
    uint32_t vis_cull = (enc->use_gmem && enc->vsc_bo != NULL) ? (1u << 8) : 0u;
    uint32_t initiator = prim | vis_cull | (((uint32_t)index_size & 0x3u) << 10);
    uint64_t ibo_iova = index_bo->iova + index_offset;
    uint32_t max_cnt = max_index_count ? max_index_count : (first_index + index_count);

    if (bc) {
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_CP_SCRATCH(0), 0xD0000000u | (draw_idx & 0xffffu));
    }
    m2a_cs_pkt7(dcs, M2A_CP_DRAW_INDX_OFFSET, 7u);
    m2a_cs_emit(dcs, initiator);
    m2a_cs_emit(dcs, instance_count);
    m2a_cs_emit(dcs, index_count);
    m2a_cs_emit(dcs, first_index);
    m2a_cs_emit64(dcs, ibo_iova);
    m2a_cs_emit(dcs, max_cnt);
    if (bc) {
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_CP_SCRATCH(1), 0xE0000000u | (draw_idx & 0xffffu));
    }
}

m2a_status_t a7xx_render_pass_end(struct a7xx_render_encoder *enc) {
    if (!enc || !enc->active) {
        return M2A_ERR_INVALID_ARG;
    }
    enc->active = false;
    const struct m2a_render_pass *pass = enc->pass;
    struct m2a_cs *cs = enc->cs;
    const struct m2a_chip_info *chip = pass->chip
                                           ? pass->chip
                                           : (enc->dev ? m2a_device_chip_info(enc->dev) : NULL);

    if (enc->state_cs_bo && m2a_cs_dwords(&enc->state_cs) > 0u) {
        m2a_bo_sync_cache(enc->state_cs_bo, 0ULL,
                          (uint64_t)m2a_cs_dwords(&enc->state_cs) * 4ULL,
                          M2A_CACHE_CLEAN);
    }
    if (enc->draw_cs_bo && m2a_cs_dwords(&enc->draw_cs) > 0u) {
        m2a_bo_sync_cache(enc->draw_cs_bo, 0ULL,
                          (uint64_t)m2a_cs_dwords(&enc->draw_cs) * 4ULL,
                          M2A_CACHE_CLEAN);
    }

    if (enc->use_gmem) {
        emit_gmem_render_tiles(enc, chip);
    } else if (m2a_cs_reserve(cs, 16u)) {
        a7xx_emit_skip_ib2_enable_global(cs, 0u);
        a7xx_emit_event_write7(cs, M2A_VGT_LRZ_FLUSH, 0u, 0u, 0u);
        a7xx_emit_disable_draw_states(cs);
        a7xx_emit_wait_for_idle(cs);
    }

    /* Record deferred CCU/UCHE write hazards instead of flushing eagerly mid-CB. */
    if (enc->flush_st) {
        uint32_t wbits = enc->use_gmem
                             ? (M2A_FLUSH_UCHE | M2A_INVAL_UCHE | M2A_WAIT_MEM_WRITES)
                             : (M2A_FLUSH_CCU_COLOR | M2A_FLUSH_UCHE);
        for (uint32_t i = 0u; i < pass->color_count; i++) {
            const struct a7xx_color_attachment *c = &pass->colors[i];
            if (c->resolve_bo) {
                m2a_flush_record_write(enc->flush_st, c->resolve_bo, wbits);
            }
            if (!c->memoryless && c->bo && c->store_op == A7XX_STORE_STORE) {
                m2a_flush_record_write(enc->flush_st, c->bo, wbits);
            }
        }
        if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo &&
            pass->ds.store_op == A7XX_STORE_STORE) {
            uint32_t dbits = enc->use_gmem ? wbits : (M2A_FLUSH_CCU_DEPTH | M2A_FLUSH_UCHE);
            m2a_flush_record_write(enc->flush_st, pass->ds.bo, dbits);
        }
    }

    if (pass->flush_after) {
        a7xx_hw_emit_flush(cs, enc->flush_st,
                           M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |
                           M2A_FLUSH_UCHE | M2A_INVAL_CCU_COLOR |
                           M2A_INVAL_CCU_DEPTH | M2A_INVAL_UCHE |
                           M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE);
    }

    if (pass->timestamp_bo) {
        uint64_t ts_end_iova = pass->timestamp_bo->iova + pass->timestamp_offset + 8ULL;
        a7xx_emit_wait_for_idle(cs);
        a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, ts_end_iova);
        a7xx_emit_wait_mem_writes(cs);
        a7xx_emit_wait_for_idle(cs);
    }

    m2a_status_t rc = M2A_OK;
    if (enc->owned_cs_bo) {
        if (enc->cb && m2a_cs_dwords(cs) > 0u) {
            m2a_bo_sync_cache(enc->owned_cs_bo, 0ULL,
                              (uint64_t)m2a_cs_dwords(cs) * 4ULL, M2A_CACHE_CLEAN);
            rc = m2a_cmdbuf_add_ib(enc->cb, enc->owned_cs_bo, m2a_cs_dwords(cs));
        }
    }
    release_encoder_bos(enc);

    if (!enc->cb || !m2a_cmdbuf_arena(enc->cb)) {
        free(enc);
    }
    return rc;
}

m2a_status_t a7xx_render_flush_cb_end(struct m2a_cmdbuf *cb) {
    if (!cb) {
        return M2A_ERR_INVALID_ARG;
    }
    struct m2a_device *dev = m2a_cmdbuf_device(cb);
    struct m2a_flush_state *st = m2a_cmdbuf_flush_state(cb);
    if (!dev || !st) {
        return M2A_ERR_INVALID_ARG;
    }

    uint32_t mask = m2a_flush_collect_cb_end(st) |
                    M2A_FLUSH_CCU_COLOR |
                    M2A_FLUSH_CCU_DEPTH |
                    M2A_FLUSH_UCHE |
                    M2A_INVAL_CCU_COLOR |
                    M2A_INVAL_CCU_DEPTH |
                    M2A_INVAL_UCHE |
                    M2A_WAIT_MEM_WRITES |
                    M2A_WAIT_FOR_IDLE;

    struct m2a_bo *cs_bo = NULL;
    m2a_status_t rc = m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                                   true, &cs_bo);
    if (rc != M2A_OK) {
        return rc;
    }
    struct m2a_cs cs;
    rc = m2a_cs_init(&cs, cs_bo);
    if (rc != M2A_OK) {
        m2a_bo_release(cs_bo);
        return rc;
    }
    a7xx_hw_emit_flush(&cs, st, mask);
    if (m2a_cs_dwords(&cs) > 0u) {
        m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
        rc = m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&cs));
    }
    m2a_bo_release(cs_bo);
    return rc;
}

void a7xx_hw_emit_render_pass(struct m2a_cmdbuf *cb, const struct m2a_render_pass *pass) {
    if (!pass) {
        return;
    }
    struct a7xx_render_encoder *enc = NULL;
    if (a7xx_render_pass_begin(cb, pass, &enc) != M2A_OK) {
        return;
    }

    for (uint32_t d = 0u; d < pass->draw_count; d++) {
        const struct a7xx_render_draw_cmd *cmd = &pass->draws[d];
        if (cmd->pipeline) {
            a7xx_render_bind_pipeline(enc, cmd->pipeline);
        }
        if (cmd->rast) {
            a7xx_render_bind_rasterizer(enc, cmd->rast);
        }
        if (cmd->blend) {
            a7xx_render_bind_blend(enc, cmd->blend);
        }
        if (cmd->ds) {
            a7xx_render_bind_depth_stencil(enc, cmd->ds);
        }
        if (cmd->vp) {
            a7xx_render_bind_viewport_scissor(enc, cmd->vp);
        }
        if (cmd->vi) {
            a7xx_render_bind_vertex_input(enc, cmd->vi);
        }
        for (uint32_t b = 0u; b < cmd->vb_count; b++) {
            if (cmd->vbs[b].bo) {
                a7xx_render_bind_vb(enc, b, cmd->vbs[b].bo, cmd->vbs[b].offset,
                                    cmd->vbs[b].size, cmd->vbs[b].stride);
            }
        }
        uint32_t bmask = cmd->bindless_mask;
        while (bmask != 0u) {
            uint32_t s = (uint32_t)__builtin_ctz(bmask);
            bmask &= ~(1u << s);
            if (s < M2A_A7XX_BINDLESS_BASE_COUNT && cmd->bindless[s].bo) {
                a7xx_render_bind_bindless(enc, s, cmd->bindless[s].bo,
                                          cmd->bindless[s].offset,
                                          cmd->bindless[s].desc_sz);
            }
        }
        if (cmd->vs_consts && cmd->vs_const_dwords > 0u) {
            a7xx_render_set_vs_consts(enc, cmd->vs_const_dst_vec4,
                                      cmd->vs_consts, cmd->vs_const_dwords);
        }
        if (cmd->fs_consts && cmd->fs_const_dwords > 0u) {
            a7xx_render_set_fs_consts(enc, cmd->fs_const_dst_vec4,
                                      cmd->fs_consts, cmd->fs_const_dwords);
        }

        if (cmd->indexed) {
            a7xx_render_draw_indexed(enc, cmd->index_bo, cmd->index_offset,
                                     cmd->index_size, cmd->max_index_count,
                                     cmd->vertex_or_index_count, cmd->instance_count,
                                     cmd->first_vertex_or_index, cmd->vertex_offset,
                                     cmd->first_instance);
        } else {
            a7xx_render_draw(enc, cmd->vertex_or_index_count, cmd->instance_count,
                             cmd->first_vertex_or_index, cmd->first_instance);
        }
    }

    (void)a7xx_render_pass_end(enc);
}
