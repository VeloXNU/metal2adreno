#include "hw/adreno/adreno_render.h"
#include "m2a/m2a_compiler.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define A7XX_VSC_PAD              0x40u
#define A7XX_VSC_PRIM_STRM_PITCH  (0x10000u + A7XX_VSC_PAD)
#define A7XX_VSC_DRAW_STRM_PITCH  (0x4000u + A7XX_VSC_PAD)
#define A7XX_DEMOTE_FB_MAX_DRAWS         96u
#define A7XX_DEMOTE_FB_MAX_FBFETCH       8u
#define A7XX_DEMOTE_FB_MAX_FBFETCH_LARGE 0u
#define A7XX_DEMOTE_FB_MAX_RAW_LARGE     0u
#define A7XX_DEMOTE_FB_LARGE_PIXELS      1500000ULL
#define A7XX_DEMOTE_LARGE_MAX_DRAWS      0u

static bool rp_is_large_fbfetch_surface(const struct m2a_render_pass *pass) {
    return pass != NULL &&
           (uint64_t)pass->width * (uint64_t)pass->height >= A7XX_DEMOTE_FB_LARGE_PIXELS;
}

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
    out_s->gen = ds_layout->gen;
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

static inline enum a7xx_store_op resolve_ds_depth_store_op(const struct a7xx_ds_attachment *ds) {
    return ds->separate_ds_store_ops ? ds->depth_store_op : ds->store_op;
}

static inline enum a7xx_store_op resolve_ds_stencil_store_op(const struct a7xx_ds_attachment *ds) {
    return ds->separate_ds_store_ops ? ds->stencil_store_op : ds->store_op;
}

static inline enum a7xx_pixel_format resolve_color_fmt(const struct a7xx_color_attachment *c) {
    if (!c) {
        return M2A_FMT_NONE;
    }
    return (c->format != M2A_FMT_NONE)
               ? c->format
               : (c->layout ? c->layout->format : M2A_FMT_NONE);
}

static inline enum a7xx_pixel_format resolve_msaa_dst_fmt(const struct a7xx_color_attachment *c) {
    if (!c) {
        return M2A_FMT_NONE;
    }
    if (c->resolve_format != M2A_FMT_NONE) {
        return c->resolve_format;
    }
    if (c->resolve_layout && c->resolve_layout->format != M2A_FMT_NONE) {
        return c->resolve_layout->format;
    }
    return resolve_color_fmt(c);
}

static inline bool color_attach_is_mutable_tiled(const struct a7xx_color_attachment *c) {
    return c && c->layout && c->layout->is_mutable &&
           a7xx_tex_mip_tile_mode(c->layout, c->mip_level) == A7XX_TILE_3;
}

static bool target_gmem_store_oob(const struct m2a_bo *bo,
                                  uint64_t offset,
                                  const struct a7xx_tex_layout *layout,
                                  enum a7xx_pixel_format fmt_hint,
                                  uint32_t explicit_pitch,
                                  uint32_t mip,
                                  uint32_t layer,
                                  uint32_t ax,
                                  uint32_t ay,
                                  uint32_t pass_height,
                                  bool is_store) {
    if (!bo || bo->alloc_size == 0ULL) {
        return false;
    }
    enum a7xx_tile_mode tm = layout ? a7xx_tex_mip_tile_mode(layout, mip)
                                    : A7XX_TILE_LINEAR;
    uint64_t slice_off = layout ? a7xx_tex_surface_offset(layout, mip, layer) : 0ULL;
    if (offset > UINT64_MAX - slice_off) {
        return true;
    }
    uint64_t base_off = offset + slice_off;
    if (base_off >= bo->alloc_size) {
        return true;
    }
    if (tm != A7XX_TILE_LINEAR) {
        if (layout && mip < layout->mip_levels) {
            uint64_t slice_sz = (uint64_t)layout->slices[mip].size0;
            if (slice_sz > bo->alloc_size - base_off) {
                return true;
            }
        }
        return false;
    }
    enum a7xx_pixel_format fmt = (fmt_hint != M2A_FMT_NONE)
                                     ? fmt_hint
                                     : (layout ? layout->format : M2A_FMT_NONE);
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    uint32_t cpp = (fi && fi->cpp > 0u) ? fi->cpp : 4u;
    uint64_t pitch = (uint64_t)(layout ? a7xx_tex_mip_pitch(layout, mip)
                                       : explicit_pitch);
    uint64_t min_row = (uint64_t)ax * (uint64_t)cpp;
    if (pitch == 0ULL) {
        pitch = min_row;
    }
    /* GMEM RB_BLIT store writes 16-pixel-aligned rows; narrower linear pitch wraps into row y+1. */
    if (is_store && pitch < min_row) {
        return true;
    }
    if (is_store && layout && (pass_height & 3u) != 0u && (mip + 1u) < layout->mip_levels) {
        return true;
    }
    uint64_t row_span = (pitch > min_row) ? pitch : min_row;
    uint64_t last_row_off = (uint64_t)(ay - 1u) * pitch;
    uint64_t end_bytes = base_off + last_row_off + row_span;
    if (end_bytes < base_off || end_bytes > bo->alloc_size) {
        return true;
    }
    return false;
}

static bool linear_gmem_store_oob(const struct m2a_render_pass *pass) {
    if (!pass || pass->width == 0u || pass->height == 0u) {
        return false;
    }
    uint32_t ax = render_align_up(pass->width, 16u);
    uint32_t ay = render_align_up(pass->height, 4u);
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        if (!c->memoryless && c->bo) {
            if (c->store_op == A7XX_STORE_STORE &&
                target_gmem_store_oob(c->bo, c->offset, c->layout, c->format, c->pitch,
                                      c->mip_level, c->array_layer, ax, ay, pass->height, true)) {
                return true;
            } else if (c->load_op == A7XX_LOAD_LOAD &&
                       target_gmem_store_oob(c->bo, c->offset, c->layout, c->format, c->pitch,
                                             c->mip_level, c->array_layer, ax, ay, pass->height, false)) {
                return true;
            }
        }
        if (c->resolve_bo) {
            enum a7xx_pixel_format rfmt = c->resolve_format != M2A_FMT_NONE
                                              ? c->resolve_format
                                              : c->format;
            if (target_gmem_store_oob(c->resolve_bo, c->resolve_offset, c->resolve_layout,
                                      rfmt, c->resolve_pitch, c->resolve_mip_level,
                                      c->resolve_array_layer, ax, ay, pass->height, true)) {
                return true;
            }
        }
    }
    if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo) {
        enum a7xx_pixel_format ds_fmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
        const struct a7xx_format_hw_info *dfi = a7xx_get_format_info(ds_fmt);
        bool store_d = dfi->is_depth && (resolve_ds_depth_store_op(&pass->ds) == A7XX_STORE_STORE);
        bool store_s = dfi->is_stencil && (resolve_ds_stencil_store_op(&pass->ds) == A7XX_STORE_STORE);
        bool load_d = dfi->is_depth && (pass->ds.depth_load_op == A7XX_LOAD_LOAD);
        bool load_s = dfi->is_stencil && (pass->ds.stencil_load_op == A7XX_LOAD_LOAD);
        if ((store_d || store_s) &&
            target_gmem_store_oob(pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                  pass->ds.format, pass->ds.pitch, 0u, 0u, ax, ay, pass->height, true)) {
            return true;
        }
        if ((load_d || load_s) &&
            target_gmem_store_oob(pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                  pass->ds.format, pass->ds.pitch, 0u, 0u, ax, ay, pass->height, false)) {
            return true;
        }
    }
    return false;
}

static bool rp_analyze_gmem_want(const struct m2a_render_pass *pass,
                                 bool *out_hard_gmem,
                                 bool *out_want_bin,
                                 bool *out_has_msaa_or_resolve) {
    bool must_gmem_hw = false;
    bool hard_gmem = pass->uses_fb_fetch;
    bool prefer_dont_care = false;
    bool any_clear_or_dc = false;
    bool any_load = false;
    bool any_tiled = false;
    bool has_msaa_or_resolve = false;
    uint32_t present_colors = 0u;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        present_colors++;
        uint32_t s = resolve_attach_samples(c->samples, c->layout);
        if (c->resolve_bo != NULL || s > 1u) {
            has_msaa_or_resolve = true;
        }
        if (c->memoryless || c->resolve_bo != NULL || s > 1u) {
            hard_gmem = true;
            must_gmem_hw = true;
        }
        if (c->load_op == A7XX_LOAD_CLEAR || c->load_op == A7XX_LOAD_DONT_CARE) {
            any_clear_or_dc = true;
        } else if (c->load_op == A7XX_LOAD_LOAD) {
            any_load = true;
        }
        if (c->store_op == A7XX_STORE_DONT_CARE) {
            prefer_dont_care = true;
        }
        if (c->layout && a7xx_tex_mip_tile_mode(c->layout, c->mip_level) != A7XX_TILE_LINEAR) {
            any_tiled = true;
        }
    }
    if (pass->has_ds && (pass->ds.bo != NULL || pass->ds.memoryless)) {
        uint32_t s = resolve_attach_samples(pass->ds.samples, pass->ds.layout);
        if (s > 1u) {
            has_msaa_or_resolve = true;
        }
        if (pass->ds.memoryless || s > 1u) {
            hard_gmem = true;
            must_gmem_hw = true;
        }
        if (pass->ds.depth_load_op == A7XX_LOAD_LOAD ||
            pass->ds.stencil_load_op == A7XX_LOAD_LOAD) {
            any_load = true;
        }
        if (resolve_ds_depth_store_op(&pass->ds) == A7XX_STORE_DONT_CARE ||
            resolve_ds_stencil_store_op(&pass->ds) == A7XX_STORE_DONT_CARE) {
            prefer_dont_care = true;
        }
        if (pass->ds.layout && pass->ds.layout->tile_mode != A7XX_TILE_LINEAR) {
            any_tiled = true;
        }
    }

    if (out_hard_gmem) {
        *out_hard_gmem = hard_gmem;
    }
    if (out_want_bin) {
        *out_want_bin = pass->force_hw_binning || pass->auto_hw_binning;
    }
    if (out_has_msaa_or_resolve) {
        *out_has_msaa_or_resolve = has_msaa_or_resolve;
    }

    /* Color-less, depth-less pass (e.g. FS storage image resolve) runs in SYSMEM. */
    if (present_colors == 0u && !pass->has_ds) {
        return false;
    }

    if (pass->mode_pref == A7XX_RP_MODE_FORCE_SYSMEM && !must_gmem_hw) {
        return false;
    }

    if (pass->mode_pref == A7XX_RP_MODE_AUTO && !must_gmem_hw && linear_gmem_store_oob(pass)) {
        return false;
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
                return false;
            }
        }
    }

    return hard_gmem ||
           (pass->mode_pref == A7XX_RP_MODE_FORCE_GMEM) ||
           prefer_dont_care ||
           any_tiled ||
           pass->force_hw_binning ||
           (pass->mode_pref == A7XX_RP_MODE_AUTO &&
            (uint64_t)pass->width * (uint64_t)pass->height >= 262144ULL &&
            any_clear_or_dc && !any_load);
}

static m2a_status_t rp_compute_gmem_config(const struct m2a_render_pass *pass,
                                           const struct m2a_chip_info *chip,
                                           bool hard_gmem,
                                           bool want_bin,
                                           bool *out_use_gmem,
                                           struct a7xx_gmem_config *out_cfg) {
    *out_use_gmem = false;
    out_cfg->possible = false;
    out_cfg->nbins = 0u;
    struct a7xx_gmem_attach_req reqs[M2A_A750_MAX_GMEM_ATTACH];
    uint32_t req_to_slot[M2A_A750_MAX_GMEM_ATTACH];
    uint32_t attach_count = 0u;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        enum a7xx_pixel_format fmt = resolve_color_fmt(c);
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
    if (pass->has_ds && (pass->ds.bo != NULL || pass->ds.memoryless)) {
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

    const struct adreno_gen_ops *gen = adreno_gen_ops_for_chip(chip);
    /* Gen8: auto binning may accelerate naturally split passes, but should
     * not subdivide a pass that fits in one tile. Keep explicit overrides. */
    bool force_split = want_bin && (pass->force_hw_binning ||
                                    gen->caps.force_split_auto_binning);
    struct a7xx_gmem_config raw_cfg;
    m2a_status_t rc = a7xx_gmem_partition(chip, pass->width, pass->height, 1u,
                                          attach_count, reqs,
                                          force_split, &raw_cfg);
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

    if (want_bin && out_cfg->nbins > 1u && out_cfg->hw_binning_possible) {
        out_cfg->hw_binning = true;
    }
    *out_use_gmem = true;
    return M2A_OK;
}

m2a_status_t a7xx_render_plan_gmem(const struct m2a_render_pass *pass,
                                   const struct m2a_chip_info *chip,
                                   bool *out_use_gmem,
                                   struct a7xx_gmem_config *out_cfg) {
    if (!pass || !out_use_gmem || !out_cfg || pass->width == 0u || pass->height == 0u ||
        pass->color_count > M2A_A7XX_MAX_MRTS) {
        return M2A_ERR_INVALID_ARG;
    }

    *out_use_gmem = false;
    out_cfg->possible = false;
    out_cfg->nbins = 0u;

    bool hard_gmem = false;
    bool want_bin = false;
    if (!rp_analyze_gmem_want(pass, &hard_gmem, &want_bin, NULL)) {
        return M2A_OK;
    }

    return rp_compute_gmem_config(pass, chip, hard_gmem, want_bin, out_use_gmem, out_cfg);
}

m2a_status_t a7xx_render_ensure_gmem_plan(struct a7xx_render_encoder *enc,
                                          const struct m2a_chip_info *chip) {
    if (!enc || !enc->pass) {
        return M2A_ERR_INVALID_ARG;
    }
    if (!enc->use_gmem || enc->gmem_planned) {
        return M2A_OK;
    }
    const struct m2a_chip_info *eff_chip =
        chip ? chip
             : (enc->pass->chip ? enc->pass->chip
                                : (enc->dev ? m2a_device_chip_info(enc->dev) : NULL));
    bool hard_gmem = false;
    bool want_bin = false;
    (void)rp_analyze_gmem_want(enc->pass, &hard_gmem, &want_bin, NULL);
    bool use_gmem = false;
    struct a7xx_gmem_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    m2a_status_t rc = rp_compute_gmem_config(enc->pass, eff_chip, hard_gmem, want_bin,
                                             &use_gmem, &cfg);
    if (rc != M2A_OK) {
        return rc;
    }
    if (use_gmem) {
        enc->gmem = cfg;
        enc->gmem_planned = true;
    } else {
        enc->use_gmem = false;
        enc->gmem_planned = false;
    }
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
    adreno_cs_gen(cs)->emit_bin_control(cs, bin_w, bin_h, binning_pass);
}

static void emit_gmem_ccu_cntl(struct m2a_cs *cs, const struct a7xx_gmem_config *cfg) {
    adreno_cs_gen(cs)->emit_gmem_ccu_cntl(cs, cfg);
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
        bop.dst_format = resolve_color_fmt(c);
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

    /* Turnip tu_clear_sysmem_attachment (tu_clear_blit.cc:4485-4490): 2D CP_BLIT (RB_2D)
     * clear and subsequent 3D DIRECT_RENDER draws in the same SYSMEM pass require
     * CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR + WFI so 2D clear and 3D draws never race. */
    if (cleared_color || cleared_ds) {
        bool need_fb_inval = cleared_color && (pass->uses_fb_fetch || enc->fb_desc_bo != NULL);
        uint32_t check_bits = M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE |
                              (cleared_ds ? M2A_FLUSH_CCU_DEPTH : 0u);
        bool need_hazard_inval =
            !need_fb_inval && enc->flush_st &&
            (enc->flush_st->hazard_write_union & check_bits) != 0u;
        uint32_t cleared_mask = M2A_FLUSH_CCU_COLOR | M2A_INVAL_CCU_COLOR | M2A_WAIT_FOR_IDLE;

        a7xx_emit_event_write7(cs, M2A_VGT_CCU_CLEAN_COLOR, 0u, 0u, 0u);
        if (cleared_ds) {
            a7xx_emit_event_write7(cs, M2A_VGT_CCU_CLEAN_DEPTH, 0u, 0u, 0u);
            cleared_mask |= M2A_FLUSH_CCU_DEPTH | M2A_INVAL_CCU_DEPTH;
        }
        if (adreno_cs_gen(cs)->caps.need_wfi_after_gmem_ccu_clean) {
            a7xx_emit_wait_for_idle(cs);
        }
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
        if (cleared_ds) {
            a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
        }
        if (need_fb_inval || need_hazard_inval) {
            if (adreno_cs_gen(cs)->caps.need_wfi_after_gmem_ccu_clean) {
                a7xx_emit_wait_for_idle(cs);
                a7xx_emit_wait_mem_writes(cs);
                cleared_mask |= M2A_WAIT_MEM_WRITES;
            }
            a7xx_emit_event_write7(cs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
            cleared_mask |= M2A_INVAL_UCHE;
        }
        a7xx_emit_wait_for_idle(cs);
        if (enc->flush_st) {
            m2a_flush_mark_emitted(enc->flush_st, cleared_mask);
            enc->flush_st->gpu_busy_no_wfi = false;
        }
    }
}

static void emit_mrt_and_ds_state(struct m2a_cs *cs,
                                  const struct m2a_render_pass *pass,
                                  const struct a7xx_gmem_config *gmem,
                                  struct m2a_flush_state *flush_st) {
    uint32_t mrt0_hw_fmt = 255u; /* FMT_NONE */
    bool sparse = (flush_st != NULL && flush_st->mrt_state_valid);
    uint8_t prev_mask = sparse ? flush_st->last_mrt_mask : 0xffu;
    uint8_t cur_mask = 0u;

    for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
        if (i < pass->color_count && (pass->colors[i].bo || (gmem && pass->colors[i].memoryless))) {
            cur_mask |= (uint8_t)(1u << i);
            const struct a7xx_color_attachment *c = &pass->colors[i];
            enum a7xx_pixel_format fmt = resolve_color_fmt(c);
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
                                    : ((uint32_t)fi->rb_fmt & 0xffu);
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
        } else if (!sparse || (prev_mask & (1u << i)) != 0u) {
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
    /* Reset LRZ buffer state every pass unless already known clean with no DS. */
    if (!flush_st || !flush_st->lrz_clean || pass->has_ds) {
        m2a_cs_write_reg64(cs, M2A_REG_A7XX_GRAS_LRZ_BUFFER_BASE, 0ULL);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_BUFFER_PITCH, 0u);
        m2a_cs_write_reg64(cs, M2A_REG_A7XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE, 0ULL);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_DEPTH_VIEW, 0u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_CNTL, 0u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_CNTL2, 0u);
    }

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
        if (flush_st) {
            flush_st->last_has_ds = true;
            flush_st->lrz_clean = false;
        }
    } else {
        if (!sparse || flush_st->last_has_ds) {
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
        if (flush_st) {
            flush_st->last_has_ds = false;
            flush_st->lrz_clean = true;
        }
    }
    if (flush_st) {
        flush_st->mrt_state_valid = true;
        flush_st->last_mrt_mask = cur_mask;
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
                                 bool is_mutable,
                                 const uint32_t clear_vals[4]) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    uint32_t samp_log2 = a7xx_samples_log2(samples);
    bool is_ds = fi->is_depth || fi->is_stencil;
    bool sample_0 = fi->is_int || fi->is_uint || is_ds;
    uint32_t dst_info = (((uint32_t)fi->rb_fmt & 0xffu) << 7) |
                        ((!is_ds && is_mutable)
                             ? ((((uint32_t)fi->swap & 0x3u) << 5) | (1u << 16))
                             : 0u);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_GMEM_MSAA_CNTL, (samp_log2 & 0x3u) << 3);
    /* Zero RB_BLIT_DST and RB_BLIT_FLAG_DST so prior load/store xfers do not linger. */
    m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_BLIT_DST_INFO, 4u);
    m2a_cs_emit(cs, dst_info);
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

static bool emit_tile_clears_and_loads(struct m2a_cs *cs,
                                       const struct m2a_render_pass *pass,
                                       const struct a7xx_gmem_config *cfg,
                                       uint8_t fbfetch_mask,
                                       bool unaligned_edge_tile) {
    bool did_op = false;
    uint8_t touched_color_mask = 0u;
    uint32_t color_buf_id = 0u;

    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        enum a7xx_pixel_format fmt = resolve_color_fmt(c);
        uint32_t samples = resolve_attach_samples(c->samples, c->layout);
        bool c_mut = color_attach_is_mutable_tiled(c);
        if (c->load_op == A7XX_LOAD_CLEAR) {
            uint32_t clear_vals[4];
            pack_gmem_clear_vals(fmt, c->clear_color, 1.0f, 0u, clear_vals);
            emit_gmem_blit_clear(cs, (color_buf_id++) & 0x7u, fmt, samples,
                                 cfg->attach_gmem_offsets[i], 0xfu, c_mut, clear_vals);
            touched_color_mask |= (uint8_t)(1u << i);
            did_op = true;
        } else if (c->load_op == A7XX_LOAD_LOAD && c->bo && !c->memoryless) {
            emit_gmem_blit_xfer(cs, true, (color_buf_id++) & 0x7u, samples,
                                cfg->attach_gmem_offsets[i], c->bo, c->offset,
                                c->layout, fmt, c->pitch, c->mip_level,
                                c->array_layer, pass->width, pass->height);
            touched_color_mask |= (uint8_t)(1u << i);
            did_op = true;
        } else if (c->load_op == A7XX_LOAD_DONT_CARE && !c->memoryless &&
                   (c->store_op == A7XX_STORE_STORE || c->resolve_bo != NULL) &&
                   unaligned_edge_tile &&
                   (pass->uses_fb_fetch || (fbfetch_mask & (1u << i)) != 0u ||
                    fmt == M2A_FMT_RGBA16_FLOAT || fmt == M2A_FMT_RGBA32_FLOAT)) {
            float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            uint32_t clear_vals[4];
            pack_gmem_clear_vals(fmt, zero, 1.0f, 0u, clear_vals);
            emit_gmem_blit_clear(cs, (color_buf_id++) & 0x7u, fmt, samples,
                                 cfg->attach_gmem_offsets[i], 0xfu, c_mut, clear_vals);
            touched_color_mask |= (uint8_t)(1u << i);
            did_op = true;
        }
    }

    if (pass->has_ds && (pass->ds.bo != NULL || pass->ds.memoryless)) {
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
                emit_gmem_blit_clear(cs, 8u, M2A_FMT_D32_FLOAT, samples, ds_gmem, 0xfu, false, clear_vals);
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
                emit_gmem_blit_clear(cs, 9u, M2A_FMT_S8_UINT, samples, st_gmem, 0xfu, false, clear_vals);
                did_op = true;
            }
        } else {
            /* Execute Load BEFORE Clear so partial D/S load+clear preserves the loaded aspect. */
            bool loaded_ds = false;
            if ((load_d || load_s) && pass->ds.bo && !pass->ds.memoryless) {
                emit_gmem_blit_xfer(cs, true, ds_buf_id, samples, ds_gmem,
                                    pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                    fmt, pass->ds.pitch, 0u, 0u, pass->width, pass->height);
                loaded_ds = true;
                did_op = true;
            }
            if (clear_d || clear_s) {
                if (loaded_ds) {
                    /* Separate load and clear on the same ds_buf_id into distinct resolve groups. */
                    a7xx_emit_event_write7(cs, M2A_VGT_CCU_END_RESOLVE_GROUP, 0u, 0u, 0u);
                }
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
                emit_gmem_blit_clear(cs, ds_buf_id, fmt, samples, ds_gmem, cmask, false, clear_vals);
                did_op = true;
            }
        }
    }

    bool emitted_wfi = false;
    if (did_op) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_END_RESOLVE_GROUP, 0u, 0u, 0u);
        if ((touched_color_mask & fbfetch_mask) != 0u) {
            a7xx_emit_event_write7(cs, M2A_VGT_CCU_RESOLVE_CLEAN, 0u, 0u, 0u);
            if (adreno_cs_gen(cs)->caps.need_wfi_after_gmem_ccu_clean) {
                a7xx_emit_wait_for_idle(cs);
            }
            a7xx_emit_event_write7(cs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
            if (adreno_cs_gen(cs)->caps.need_wfi_after_gmem_ccu_clean) {
                a7xx_emit_wait_for_idle(cs);
                emitted_wfi = true;
            }
        }
    }
    return emitted_wfi;
}

static void emit_tile_stores_and_resolves(struct a7xx_render_encoder *enc,
                                          struct m2a_cs *cs,
                                          const struct m2a_render_pass *pass,
                                          const struct a7xx_gmem_config *cfg) {
    (void)enc;
    bool did_op = false;
    uint32_t color_buf_id = 0u;

    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        uint32_t samples = resolve_attach_samples(c->samples, c->layout);
        uint32_t gmem_off = cfg->attach_gmem_offsets[i];

        if (c->resolve_bo) {
            enum a7xx_pixel_format rfmt = resolve_msaa_dst_fmt(c);
            emit_gmem_blit_xfer(cs, false, (color_buf_id++) & 0x7u, samples, gmem_off,
                                c->resolve_bo, c->resolve_offset, c->resolve_layout,
                                rfmt, c->resolve_pitch,
                                c->resolve_mip_level, c->resolve_array_layer,
                                pass->width, pass->height);
            did_op = true;
        }

        if (!c->memoryless && c->bo && c->store_op == A7XX_STORE_STORE) {
            enum a7xx_pixel_format fmt = resolve_color_fmt(c);
            emit_gmem_blit_xfer(cs, false, (color_buf_id++) & 0x7u, samples, gmem_off,
                                c->bo, c->offset, c->layout, fmt, c->pitch,
                                c->mip_level, c->array_layer, pass->width, pass->height);
            did_op = true;
        }
    }

    if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo) {
        enum a7xx_pixel_format fmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
        bool store_d = fi->is_depth && (resolve_ds_depth_store_op(&pass->ds) == A7XX_STORE_STORE);
        bool store_s = fi->is_stencil && (resolve_ds_stencil_store_op(&pass->ds) == A7XX_STORE_STORE);
        if (store_d || store_s) {
            uint32_t samples = resolve_attach_samples(pass->ds.samples, pass->ds.layout);
            uint32_t ds_gmem = cfg->attach_gmem_offsets[pass->color_count];
            if (fmt == M2A_FMT_D32_FLOAT_S8_UINT) {
                if (store_d) {
                    emit_gmem_blit_xfer(cs, false, 8u, samples, ds_gmem,
                                        pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                        M2A_FMT_D32_FLOAT, pass->ds.pitch, 0u, 0u,
                                        pass->width, pass->height);
                    did_op = true;
                }
                if (store_s && pass->ds.layout) {
                    struct a7xx_tex_layout s_layout;
                    make_separate_stencil_layout(pass->ds.layout, &s_layout);
                    emit_gmem_blit_xfer(cs, false, 9u, samples,
                                        cfg->attach_stencil_offsets[pass->color_count],
                                        pass->ds.bo, pass->ds.offset + pass->ds.layout->stencil_offset,
                                        &s_layout, M2A_FMT_S8_UINT, pass->ds.layout->stencil_pitch,
                                        0u, 0u, pass->width, pass->height);
                    did_op = true;
                }
            } else {
                uint32_t ds_buf_id = fi->is_depth ? 8u : 9u;
                emit_gmem_blit_xfer(cs, false, ds_buf_id, samples, ds_gmem,
                                    pass->ds.bo, pass->ds.offset, pass->ds.layout,
                                    fmt, pass->ds.pitch, 0u, 0u, pass->width, pass->height);
                did_op = true;
            }
        }
    }

    if (did_op) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_END_RESOLVE_GROUP, 0u, 0u, 0u);
    }
}

static m2a_status_t pack_fb_fetch_descriptors(struct a7xx_render_encoder *enc,
                                              const struct m2a_chip_info *chip) {
    const struct m2a_render_pass *pass = enc->pass;
    if (!enc->fb_desc_bo || pass->color_count == 0u) {
        return M2A_OK;
    }

    uint8_t *base_ptr = (uint8_t *)m2a_bo_cpu_map(enc->fb_desc_bo);
    if (!base_ptr) {
        return M2A_ERR_IO;
    }
    base_ptr += enc->fb_desc_off;
    memset(base_ptr, 0, enc->fb_desc_owned ? 4096u : 512u);

    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        enum a7xx_pixel_format fmt = resolve_color_fmt(c);
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
        uint32_t samples = resolve_attach_samples(c->samples, c->layout);
        uint32_t samp_log2 = a7xx_samples_log2(samples);
        uint32_t desc[16];
        memset(desc, 0, sizeof(desc));

        const struct adreno_gen_ops *gen = adreno_gen_ops_for_chip(chip);
        if (enc->use_gmem) {
            uint32_t cpp = (fi->cpp ? fi->cpp : 4u) * samples;
            uint32_t pitch = enc->gmem.bin_w * cpp;
            uint64_t gmem_iova = enc->gmem.attach_gmem_offsets[i] +
                                 (gen->caps.gmem_tile2_uses_base_iova && chip ? chip->gmem_base : 0ULL);
            uint32_t swiz0 = A7XX_TEX_SWIZ_X;
            uint32_t swiz1 = (fmt == M2A_FMT_A8_UNORM || fi->channels >= 2u)
                                 ? A7XX_TEX_SWIZ_Y : A7XX_TEX_SWIZ_ZERO;
            uint32_t swiz2 = (fmt == M2A_FMT_A8_UNORM || fi->channels >= 3u)
                                 ? A7XX_TEX_SWIZ_Z : A7XX_TEX_SWIZ_ZERO;
            uint32_t swiz3 = (fmt == M2A_FMT_A8_UNORM)
                                 ? A7XX_TEX_SWIZ_W
                                 : ((fi->channels >= 4u && fi->has_alpha)
                                        ? A7XX_TEX_SWIZ_W : A7XX_TEX_SWIZ_ONE);
            /* GMEM TILE_2 ignores swap and stores WZYX unless MUTABLEEN is set. */
            bool gmem_mutable = color_attach_is_mutable_tiled(c);
            uint32_t gmem_swap = gmem_mutable ? ((uint32_t)fi->swap & 0x3u) : 0u;
            struct adreno_tex_pack_params tp = {
                .base_addr    = gmem_iova,
                .width        = pass->width,
                .height       = pass->height,
                .depth        = 1u,
                .pitch        = pitch,
                .hw_fmt       = (uint32_t)fi->tex_fmt,
                .hw_type      = (uint32_t)A7XX_TEX_TYPE_2D,
                .tile_mode    = (uint32_t)A7XX_TILE_2,
                .eff_swap     = gmem_swap,
                .swiz         = { swiz0, swiz1, swiz2, swiz3 },
                .samples_log2 = samp_log2,
                .is_srgb      = fi->is_srgb,
                .is_mutable   = gmem_mutable,
            };
            gen->pack_tex_memobj(desc, &tp);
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
                struct adreno_tex_pack_params tp = {
                    .base_addr    = sys_iova,
                    .width        = pass->width,
                    .height       = pass->height,
                    .depth        = 1u,
                    .pitch        = pitch,
                    .hw_fmt       = (uint32_t)fi->tex_fmt,
                    .hw_type      = (uint32_t)A7XX_TEX_TYPE_2D,
                    .tile_mode    = (uint32_t)A7XX_TILE_LINEAR,
                    .eff_swap     = (uint32_t)fi->swap & 0x3u,
                    .swiz         = { A7XX_TEX_SWIZ_X, A7XX_TEX_SWIZ_Y,
                                      A7XX_TEX_SWIZ_Z, A7XX_TEX_SWIZ_W },
                    .samples_log2 = samp_log2,
                    .is_srgb      = fi->is_srgb,
                };
                gen->pack_tex_memobj(desc, &tp);
            }
        }
        memcpy(base_ptr + (size_t)i * 64u, desc, sizeof(desc));
    }
    if (enc->fb_desc_owned) {
        m2a_bo_sync_cache(enc->fb_desc_bo, enc->fb_desc_off,
                          (uint64_t)pass->color_count * 64ULL, M2A_CACHE_CLEAN);
    }
    return M2A_OK;
}

static m2a_status_t ensure_fb_fetch_descriptor(struct a7xx_render_encoder *enc,
                                               const struct m2a_chip_info *chip) {
    const struct m2a_render_pass *pass = enc->pass;
    if (enc->fb_desc_bo || pass->color_count == 0u || !enc->dev) {
        return M2A_OK;
    }

    m2a_status_t rc = M2A_OK;
    if (enc->cb) {
        void *cpu_ptr = NULL;
        rc = m2a_cmdbuf_alloc_transient(enc->cb, 512ULL, 64ULL, M2A_BO_DESC_HEAP,
                                        &enc->fb_desc_bo, &enc->fb_desc_off, &cpu_ptr);
        if (rc != M2A_OK) {
            return rc;
        }
        enc->fb_desc_owned = false;
    } else {
        rc = m2a_bo_alloc(enc->dev, 4096ULL,
                          M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED,
                          true, &enc->fb_desc_bo);
        if (rc != M2A_OK) {
            return rc;
        }
        enc->fb_desc_off = 0ULL;
        enc->fb_desc_owned = true;
    }

    if (enc->use_gmem && !enc->gmem_planned) {
        rc = a7xx_render_ensure_gmem_plan(enc, chip);
        if (rc != M2A_OK) {
            return rc;
        }
    }

    rc = pack_fb_fetch_descriptors(enc, chip);
    if (rc != M2A_OK) {
        return rc;
    }

    a7xx_gfx_state_bind_bindless(&enc->gfx, 5u,
                                 enc->fb_desc_bo->iova + enc->fb_desc_off,
                                 M2A_BINDLESS_DESCRIPTOR_64B);
    return M2A_OK;
}

/* Re-establish a clean CP/HLSQ/VFD/VPC/RB baseline at the start of every render pass IB. */
static void emit_rp_static_regs(struct m2a_cs *cs,
                                struct a7xx_render_encoder *enc,
                                const struct m2a_chip_info *chip) {
    /* Turnip Gen7 keeps CP in BR | CONCURRENT_BIN_DISABLE everywhere (no BOTH/BV). */
    a7xx_emit_thread_control_ex(cs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_emit_skip_ib2_enable_global(cs, 0u);
    const struct adreno_gen_ops *gen = chip ? adreno_gen_ops_for_chip(chip)
                                                  : adreno_cs_gen(cs);
    gen->emit_rp_inval_all(cs);
    a7xx_emit_disable_draw_states(cs);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_MODE_CONTROL, 0x5u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_TP_MODE_CNTL, gen->caps.sp_tp_mode_cntl);
    if (gen->caps.has_sp_float_cntl) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FLOAT_CNTL, 0u);
    }
    if (gen->caps.has_bicubic_weights_in_rp) {
        m2a_cs_pkt4(cs, M2A_REG_A7XX_TPL1_BICUBIC_WEIGHTS_TABLE_0, 5u);
        m2a_cs_emit(cs, 0u);
        m2a_cs_emit(cs, 0x3fe05ff4u);
        m2a_cs_emit(cs, 0x3fa0ebeeu);
        m2a_cs_emit(cs, 0x3f5193edu);
        m2a_cs_emit(cs, 0x3f0243f0u);
    }
    if (enc && enc->dev) {
        struct m2a_bo *bc_bo = m2a_device_border_color_bo(enc->dev);
        if (bc_bo) {
            if (enc->cb) {
                (void)m2a_cmdbuf_attach_bo(enc->cb, bc_bo);
            }
            a7xx_hw_emit_border_color_base(cs, bc_bo->iova);
        }
    }
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_ADD_OFFSET, 0x1u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_MODE_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_ALPHA_CONTROL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_DITHER_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_DITHER_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_MAX_LAYER_INDEX, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8811, 0x10u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8818, 0u);
    if (gen->caps.has_rb_88f0_8e09) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_88F0, 0u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8E09, 0x4u);
    }
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_CONTROL_5_REG, 0xfcu);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_POINT_COORD_INVERT, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_DISABLE, 0x1u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_SO_STREAM_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_SO_STREAM_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0, 0u);
    if (gen->caps.has_gpu750_vpc_magic && chip && chip->gpu_id >= 750u) {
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

    /* Ensure prior GMEM/SYSMEM work finished reading q->vsc_bo and non-context VSC regs. */
    if (!enc->flush_st || enc->flush_st->gpu_busy_no_wfi) {
        a7xx_emit_wait_for_idle(cs);
        if (enc->flush_st) {
            enc->flush_st->gpu_busy_no_wfi = false;
        }
    }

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
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_MODE_CNTL, 1u); /* BINNING_PASS */

    uint32_t vsc_bin_sz = adreno_cs_gen(cs)->encode_vsc_bin_size(cfg->bin_w, cfg->bin_h);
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
    a7xx_emit_wait_mem_writes(cs);
    if (enc->flush_st) {
        m2a_flush_mark_emitted(enc->flush_st, M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE);
        enc->flush_st->gpu_busy_no_wfi = false;
    }
    a7xx_emit_wait_for_me(cs);

    a7xx_emit_set_visibility_override(cs, 0u);
    a7xx_emit_set_mode(cs, 0u);
}

static bool rp_can_skip_empty_bin(const struct m2a_render_pass *pass) {
    if (!pass) {
        return false;
    }
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        if (c->resolve_bo != NULL) {
            return false;
        }
        if (!c->memoryless && c->bo != NULL &&
            c->load_op == A7XX_LOAD_CLEAR && c->store_op == A7XX_STORE_STORE) {
            return false;
        }
    }
    if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo != NULL) {
        bool clear_store_d = (pass->ds.depth_load_op == A7XX_LOAD_CLEAR &&
                              resolve_ds_depth_store_op(&pass->ds) == A7XX_STORE_STORE);
        bool clear_store_s = (pass->ds.stencil_load_op == A7XX_LOAD_CLEAR &&
                              resolve_ds_stencil_store_op(&pass->ds) == A7XX_STORE_STORE);
        if (clear_store_d || clear_store_s) {
            return false;
        }
    }
    return true;
}

static bool rp_has_preserved_load(const struct m2a_render_pass *pass) {
    if (!pass) {
        return false;
    }
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        if (!c->memoryless && c->bo != NULL && c->load_op == A7XX_LOAD_LOAD) {
            return true;
        }
    }
    if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo != NULL) {
        if (pass->ds.depth_load_op == A7XX_LOAD_LOAD ||
            pass->ds.stencil_load_op == A7XX_LOAD_LOAD) {
            return true;
        }
    }
    return false;
}

static uint32_t count_scissor_covered_tiles(const struct a7xx_render_encoder *enc) {
    if (!enc || !enc->has_draw_scissor || enc->scissor_union_full) {
        return enc ? enc->gmem.nbins : 0u;
    }
    if (enc->draw_scissor_x0 >= enc->draw_scissor_x1 ||
        enc->draw_scissor_y0 >= enc->draw_scissor_y1) {
        return 0u;
    }
    const struct a7xx_gmem_config *cfg = &enc->gmem;
    if (cfg->bin_w == 0u || cfg->bin_h == 0u) {
        return cfg->nbins;
    }
    uint32_t tx_first = enc->draw_scissor_x0 / cfg->bin_w;
    uint32_t tx_last = (enc->draw_scissor_x1 - 1u) / cfg->bin_w;
    uint32_t ty_first = enc->draw_scissor_y0 / cfg->bin_h;
    uint32_t ty_last = (enc->draw_scissor_y1 - 1u) / cfg->bin_h;
    if (tx_first >= cfg->nbins_x || ty_first >= cfg->nbins_y) {
        return 0u;
    }
    if (tx_last >= cfg->nbins_x) {
        tx_last = cfg->nbins_x - 1u;
    }
    if (ty_last >= cfg->nbins_y) {
        ty_last = cfg->nbins_y - 1u;
    }
    return (tx_last - tx_first + 1u) * (ty_last - ty_first + 1u);
}

static void record_draw_scissor_union(struct a7xx_render_encoder *enc) {
    if (!enc || enc->scissor_union_full || !enc->pass) {
        return;
    }
    const struct a7xx_viewport_scissor_cso *vp = enc->gfx.vp;
    if (!vp) {
        enc->scissor_union_full = true;
        return;
    }
    if (!vp->scissor_valid) {
        enc->has_draw_scissor = true;
        return;
    }
    uint32_t x0 = vp->scissor_min_x;
    uint32_t y0 = vp->scissor_min_y;
    uint32_t x1 = (vp->scissor_max_x > enc->pass->width) ? enc->pass->width : vp->scissor_max_x;
    uint32_t y1 = (vp->scissor_max_y > enc->pass->height) ? enc->pass->height : vp->scissor_max_y;
    if (x0 >= x1 || y0 >= y1) {
        enc->has_draw_scissor = true;
        return;
    }
    if (!enc->has_draw_scissor ||
        enc->draw_scissor_x0 >= enc->draw_scissor_x1 ||
        enc->draw_scissor_y0 >= enc->draw_scissor_y1) {
        enc->draw_scissor_x0 = x0;
        enc->draw_scissor_y0 = y0;
        enc->draw_scissor_x1 = x1;
        enc->draw_scissor_y1 = y1;
        enc->has_draw_scissor = true;
        return;
    }
    if (x0 < enc->draw_scissor_x0) enc->draw_scissor_x0 = x0;
    if (y0 < enc->draw_scissor_y0) enc->draw_scissor_y0 = y0;
    if (x1 > enc->draw_scissor_x1) enc->draw_scissor_x1 = x1;
    if (y1 > enc->draw_scissor_y1) enc->draw_scissor_y1 = y1;
}

static uint32_t pending_write_bits_for_bo(const struct m2a_flush_state *st,
                                          const struct m2a_bo *bo) {
    if (!st || !bo || st->hazard_write_union == 0u) {
        return 0u;
    }
    for (const struct m2a_hazard_entry *e = st->hazards; e; e = e->next) {
        if (e->bo_handle == bo->handle) {
            return e->pending_write_bits;
        }
    }
    return 0u;
}

static uint32_t consume_gmem_attach_hazards(struct m2a_flush_state *st,
                                            const struct m2a_render_pass *pass,
                                            uint32_t already_mask) {
    if (!st || !pass || st->hazard_write_union == 0u) {
        return 0u;
    }
    uint32_t haz = 0u;
    const uint32_t write_only_ignore = M2A_INVAL_UCHE | already_mask;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!c->memoryless && c->bo) {
            if (c->load_op == A7XX_LOAD_LOAD) {
                haz |= m2a_flush_consume_read(st, c->bo, 0u);
            } else if (c->store_op == A7XX_STORE_STORE) {
                if ((pending_write_bits_for_bo(st, c->bo) & ~write_only_ignore) != 0u) {
                    haz |= m2a_flush_consume_read(st, c->bo, 0u);
                }
            }
        }
        if (c->resolve_bo) {
            if ((pending_write_bits_for_bo(st, c->resolve_bo) & ~write_only_ignore) != 0u) {
                haz |= m2a_flush_consume_read(st, c->resolve_bo, 0u);
            }
        }
    }
    if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo) {
        enum a7xx_pixel_format dfmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
        const struct a7xx_format_hw_info *dfi = a7xx_get_format_info(dfmt);
        bool load_d = dfi->is_depth && (pass->ds.depth_load_op == A7XX_LOAD_LOAD);
        bool load_s = dfi->is_stencil && (pass->ds.stencil_load_op == A7XX_LOAD_LOAD);
        bool store_d = dfi->is_depth && (resolve_ds_depth_store_op(&pass->ds) == A7XX_STORE_STORE);
        bool store_s = dfi->is_stencil && (resolve_ds_stencil_store_op(&pass->ds) == A7XX_STORE_STORE);
        if (load_d || load_s) {
            haz |= m2a_flush_consume_read(st, pass->ds.bo, 0u);
        } else if (store_d || store_s) {
            if ((pending_write_bits_for_bo(st, pass->ds.bo) & ~write_only_ignore) != 0u) {
                haz |= m2a_flush_consume_read(st, pass->ds.bo, 0u);
            }
        }
    }
    return haz;
}

static void emit_gmem_render_tiles(struct a7xx_render_encoder *enc,
                                   const struct m2a_chip_info *chip) {
    struct m2a_cs *cs = enc->cs;
    const struct m2a_render_pass *pass = enc->pass;
    const struct a7xx_gmem_config *cfg = &enc->gmem;

    uint32_t draw_dwords = enc->draw_cs_bo ? m2a_cs_dwords(&enc->draw_cs) : 0u;
    uint64_t draw_iova = enc->draw_cs_bo ? (enc->draw_cs_bo->iova + enc->draw_cs_off) : 0ULL;

    bool hw_bin = (pass->force_hw_binning || pass->auto_hw_binning) && cfg->hw_binning &&
                  (enc->vsc_bo != NULL) && (draw_dwords > 0u);
    bool rp_skip_ok = rp_can_skip_empty_bin(pass);
    bool can_skip_empty_bin = hw_bin && rp_skip_ok;
    bool scissor_cull = rp_skip_ok && enc->has_draw_scissor && !enc->scissor_union_full;

    if (!m2a_cs_reserve(cs, 384u)) {
        return;
    }

    if (pass->timestamp_bo) {
        uint64_t ts_iova = pass->timestamp_bo->iova + pass->timestamp_offset;
        a7xx_emit_wait_for_idle(cs);
        if (enc->flush_st) {
            enc->flush_st->gpu_busy_no_wfi = false;
        }
        a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, ts_iova);
    }

    uint64_t prof_rp_start = enc->cb ? m2a_cmdbuf_prof_active_rp_iova(enc->cb) : 0ULL;
    if (prof_rp_start != 0ULL) {
        a7xx_emit_prof_timestamp_no_wfi(cs, prof_rp_start);
    }
    uint64_t g24_iova = 0ULL;
    uint64_t g8_iova = 0ULL;
    if (enc->cb && ((pass->width == 1800u && pass->height == 2880u) ||
                    (pass->width == 1272u && pass->height == 2800u))) {
        if (cfg->nbins >= 24u) {
            g24_iova = m2a_cmdbuf_prof_g24_begin(enc->cb, enc->gmem_draw_count,
                                                 count_scissor_covered_tiles(enc));
        } else if (cfg->nbins <= 16u) {
            g8_iova = m2a_cmdbuf_prof_g8_begin(enc->cb, enc->gmem_draw_count,
                                               count_scissor_covered_tiles(enc));
        }
    }
    uint64_t gts_iova = (g24_iova != 0ULL) ? g24_iova : g8_iova;
    bool gts_is_g8 = (g24_iova == 0ULL && g8_iova != 0ULL);
    if (gts_iova != 0ULL && m2a_cs_reserve(cs, 4u)) {
        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 0ULL);
    }

    if (!enc->flush_st || !enc->flush_st->rp_static_emitted) {
        emit_rp_static_regs(cs, enc, chip);
    } else {
        a7xx_emit_disable_draw_states(cs);
    }

    /* A750 GMEM tile render begin registers (RB_UNKNOWN_8812 = 0x0). */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8812, 0x0u);
    if (adreno_cs_gen(cs)->caps.has_rb_8e06) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8E06, 0x0u);
    }
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8007, 0x0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8110, 0x2u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_CLEAR_MODE, 1u); /* CLEAR_MODE_GMEM */

    bool prev_gmem = (enc->flush_st && enc->flush_st->ccu_mode == 2u);
    bool same_gmem_ccu = (prev_gmem &&
                          enc->flush_st->last_gmem_ccu_offset == cfg->ccu_color_offset &&
                          enc->flush_st->last_gmem_vpc_base == cfg->vpc_attr_base &&
                          enc->flush_st->last_gmem_vpc_size == cfg->vpc_attr_size_per_ccu);
    uint32_t pending_all = enc->flush_st
                               ? (enc->flush_st->pending_flush_bits | enc->flush_st->hazard_write_union)
                               : 0u;
    if (prev_gmem && (pending_all & (M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH)) == 0u) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
        if (pass->has_ds) {
            a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
        }
        uint32_t begin_flush = enc->deferred_read_flush_bits |
                               consume_gmem_attach_hazards(enc->flush_st, pass, 0u);
        if (!pass->tracked_read_hazards) {
            begin_flush |= M2A_INVAL_UCHE | (pending_all & M2A_FLUSH_UCHE);
        }
        if (!same_gmem_ccu && enc->flush_st->gpu_busy_no_wfi) {
            begin_flush |= M2A_WAIT_FOR_IDLE;
        }
        if (((begin_flush | enc->flush_st->pending_flush_bits) &
             (M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
            begin_flush |= M2A_WAIT_FOR_IDLE;
        }
        if ((begin_flush & M2A_WAIT_FOR_IDLE) != 0u &&
            (pending_all & M2A_INVAL_UCHE) != 0u) {
            begin_flush |= M2A_INVAL_UCHE;
        }
        a7xx_hw_emit_flush(cs, enc->flush_st, begin_flush);
        if (!same_gmem_ccu) {
            emit_gmem_ccu_cntl(cs, cfg);
        }
    } else if (enc->flush_st && enc->flush_st->ccu_mode == 1u) {
        /* SYSMEM -> GMEM: drain SYSMEM frontend VPC @ 0x1E0000 before relocating
         * VPC_ATTR_BUF_BASE_GMEM and touching GMEM tiles [0x0..0x2AC000). */
        uint32_t begin_flush = M2A_FLUSH_CCU_COLOR | M2A_INVAL_CCU_COLOR |
                               M2A_WAIT_FOR_IDLE | enc->deferred_read_flush_bits;
        if (pass->has_ds || (pending_all & M2A_FLUSH_CCU_DEPTH) != 0u) {
            begin_flush |= M2A_FLUSH_CCU_DEPTH | M2A_INVAL_CCU_DEPTH;
        }
        begin_flush |= consume_gmem_attach_hazards(enc->flush_st, pass, begin_flush);
        if (!pass->tracked_read_hazards) {
            begin_flush |= M2A_INVAL_UCHE | (pending_all & M2A_FLUSH_UCHE);
        }
        if (((begin_flush | enc->flush_st->pending_flush_bits) &
             (M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
            begin_flush |= M2A_WAIT_FOR_IDLE;
        }
        a7xx_hw_emit_flush(cs, enc->flush_st, begin_flush);
        emit_gmem_ccu_cntl(cs, cfg);
    } else {
        uint32_t begin_flush = M2A_INVAL_CCU_COLOR |
                               M2A_INVAL_UCHE | M2A_WAIT_FOR_IDLE |
                               enc->deferred_read_flush_bits;
        if (pass->has_ds || !enc->flush_st || (pending_all & M2A_FLUSH_CCU_DEPTH) != 0u) {
            begin_flush |= M2A_INVAL_CCU_DEPTH;
        }
        if (!enc->flush_st) {
            begin_flush |= M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH;
        } else {
            begin_flush |= (pending_all & (M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH));
            begin_flush |= consume_gmem_attach_hazards(enc->flush_st, pass, begin_flush);
        }
        a7xx_hw_emit_flush(cs, enc->flush_st, begin_flush);
        if (!same_gmem_ccu) {
            emit_gmem_ccu_cntl(cs, cfg);
        }
    }
    enc->deferred_read_flush_bits = 0u;
    if (enc->flush_st) {
        enc->flush_st->ccu_mode = 2u;
        enc->flush_st->last_gmem_ccu_offset = cfg->ccu_color_offset;
        enc->flush_st->last_gmem_vpc_base = cfg->vpc_attr_base;
        enc->flush_st->last_gmem_vpc_size = cfg->vpc_attr_size_per_ccu;
        enc->flush_st->rp_static_emitted = true;
        enc->flush_st->sysmem_regs_valid = false;
    }
    emit_mrt_and_ds_state(cs, pass, cfg, enc->flush_st);
    if (!enc->flush_st || enc->flush_st->last_msaa_samples != enc->pass_samples) {
        a7xx_emit_msaa_state(cs, enc->pass_samples, enc->pass_samples <= 1u);
        if (enc->flush_st) {
            enc->flush_st->last_msaa_samples = (uint8_t)enc->pass_samples;
        }
    }

    if (gts_iova != 0ULL && m2a_cs_reserve(cs, 4u)) {
        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 8ULL);
    }
    if (hw_bin) {
        emit_gmem_vsc_and_binning(cs, enc, draw_iova, draw_dwords);
        a7xx_emit_skip_ib2_enable_local(cs, 1u);
    }
    if (gts_iova != 0ULL && m2a_cs_reserve(cs, 4u)) {
        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 16ULL);
    }

    emit_bin_control(cs, cfg->bin_w, cfg->bin_h, false);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_MODE_CNTL, 0u);
    emit_rb_blit_scissor(cs, pass->width, pass->height, true);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_88D0, 0u);
    if (!hw_bin) {
        a7xx_emit_set_visibility_override(cs, 1u);
        a7xx_emit_set_mode(cs, 0u);
    }

    uint32_t edge_wfis = 0u;
    uint32_t sample_tx = (cfg->nbins_x > 1u) ? 1u : 0u;
    uint32_t sample_ty = (cfg->nbins_y > 2u) ? 2u : ((cfg->nbins_y > 1u) ? 1u : 0u);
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
                    if (scissor_cull &&
                        (enc->draw_scissor_x0 >= enc->draw_scissor_x1 ||
                         enc->draw_scissor_y0 >= enc->draw_scissor_y1 ||
                         x2 <= enc->draw_scissor_x0 || x1 >= enc->draw_scissor_x1 ||
                         y2 <= enc->draw_scissor_y0 || y1 >= enc->draw_scissor_y1)) {
                        continue;
                    }

                    if (!m2a_cs_reserve(cs, 544u)) {
                        return;
                    }

                    bool tile_cond = can_skip_empty_bin && (pipe < M2A_A750_NUM_VSC_PIPES) &&
                                     (slot < 32u);
                    uint32_t *tile_cond_dw = NULL;
                    if (tile_cond) {
                        a7xx_emit_reg_test(cs, M2A_REG_A7XX_VSC_STATE(pipe), slot, true);
                        tile_cond_dw = a7xx_emit_cond_reg_exec_pred_begin(cs);
                    }

                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RENDER_START | M2A_A7XX_RM_USES_GMEM);
                    emit_window_scissor(cs, x1, y1, x2 - 1u, y2 - 1u);
                    emit_window_offset(cs, x1, y1);

                    if (hw_bin) {
                        m2a_cs_pkt7(cs, M2A_CP_SET_BIN_DATA5_OFFSET, 4u);
                        m2a_cs_emit(cs, cfg->pipe_sizes[pipe] | ((slot & 0x1fu) << 22));
                        m2a_cs_emit(cs, pipe * A7XX_VSC_DRAW_STRM_PITCH);
                        m2a_cs_emit(cs, pipe * 4u);
                        m2a_cs_emit(cs, pipe * A7XX_VSC_PRIM_STRM_PITCH);
                    }

                    bool sample_tile = (gts_iova != 0ULL && tx == sample_tx && ty == sample_ty);
                    if (sample_tile) {
                        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 40ULL);
                    }
                    const struct m2a_render_pass *tile_load_pass = pass;
                    struct m2a_render_pass tile_pass_copy;
                    if (!enc->elide_color0_load && enc->elide_color0_rect_count > 0u &&
                        !pass->has_ds && pass->color_count > 0u &&
                        (pass->colors[0].load_op == A7XX_LOAD_LOAD ||
                         pass->colors[0].load_op == A7XX_LOAD_CLEAR)) {
                        uint32_t px2 = (x2 > pass->width) ? pass->width : x2;
                        uint32_t py2 = (y2 > pass->height) ? pass->height : y2;
                        for (uint32_t ri = 0u; ri < enc->elide_color0_rect_count; ri++) {
                            if (enc->elide_color0_rects[ri].x0 <= x1 &&
                                enc->elide_color0_rects[ri].y0 <= y1 &&
                                enc->elide_color0_rects[ri].x1 >= px2 &&
                                enc->elide_color0_rects[ri].y1 >= py2) {
                                tile_pass_copy = *pass;
                                tile_pass_copy.colors[0].load_op = A7XX_LOAD_DONT_CARE;
                                tile_load_pass = &tile_pass_copy;
                                break;
                            }
                        }
                    }
                    uint8_t fb_mask = enc->tile_init_fbfetch_mask;
                    bool unaligned_edge_tile =
                        (((pass->width & 15u) != 0u && x2 > pass->width) ||
                         ((pass->height & 3u) != 0u && y2 > pass->height));
                    if (emit_tile_clears_and_loads(cs, tile_load_pass, cfg, fb_mask, unaligned_edge_tile)) {
                        edge_wfis++;
                    }
                    if (sample_tile) {
                        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 48ULL);
                    }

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

                    if (hw_bin) {
                        a7xx_emit_skip_ib2_enable_global(cs, 0u);
                    }
                    if (sample_tile) {
                        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 56ULL);
                    }
                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM);
                    emit_tile_stores_and_resolves(enc, cs, pass, cfg);
                    if (sample_tile) {
                        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 64ULL);
                    }
                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RENDER_END);
                    if (tile_cond) {
                        a7xx_emit_cond_reg_exec_end(cs, tile_cond_dw);
                    }
                }
                slot_row += row_w;
            }
        }
    }

    if (gts_iova != 0ULL) {
        if (gts_is_g8) {
            m2a_cmdbuf_prof_g8_set_ew(enc->cb, edge_wfis);
        } else {
            m2a_cmdbuf_prof_g24_set_ew(enc->cb, edge_wfis);
        }
        if (m2a_cs_reserve(cs, 4u)) {
            a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 24ULL);
        }
    }
    if (m2a_cs_reserve(cs, 28u)) {
        if (hw_bin) {
            a7xx_emit_skip_ib2_enable_local(cs, 0u);
        }
        if (pass->has_ds || !enc->cb) {
            a7xx_emit_event_write7(cs, M2A_VGT_LRZ_FLUSH, 0u, 0u, 0u);
        }
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_RESOLVE_CLEAN, 0u, 0u, 0u);
        a7xx_emit_disable_draw_states(cs);
        if (!enc->cb || !enc->flush_st || pass->flush_after || pass->timestamp_bo) {
            a7xx_emit_wait_for_idle(cs);
            a7xx_emit_wait_mem_writes(cs);
            if (enc->flush_st) {
                enc->flush_st->gpu_busy_no_wfi = false;
            }
        } else {
            enc->flush_st->gpu_busy_no_wfi = true;
        }
        if (gts_iova != 0ULL) {
            a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 32ULL);
        }
    }
    (void)chip;
}

static m2a_status_t alloc_upload_clear3d_bo(struct m2a_device *dev,
                                            uint32_t flags,
                                            const void *data,
                                            uint64_t bytes,
                                            struct m2a_bo **out_bo) {
    struct m2a_bo *bo = NULL;
    m2a_status_t rc = m2a_bo_alloc(dev, bytes, flags, false, &bo);
    if (rc != M2A_OK || !bo) {
        m2a_bo_release(bo);
        return (rc != M2A_OK) ? rc : M2A_ERR_NO_MEM;
    }
    void *mapped = m2a_bo_cpu_map(bo);
    if (!mapped) {
        m2a_bo_release(bo);
        return M2A_ERR_IO;
    }
    memcpy(mapped, data, (size_t)bytes);
    m2a_bo_sync_cache(bo, 0ULL, bytes, M2A_CACHE_CLEAN);
    *out_bo = bo;
    return M2A_OK;
}

void a7xx_sysmem_clear3d_destroy(struct a7xx_sysmem_clear3d *c3) {
    if (!c3) {
        return;
    }
    m2a_bo_release(c3->vs_bo);
    m2a_bo_release(c3->fs_bo);
    m2a_bo_release(c3->vbo);
    free(c3);
}

m2a_status_t a7xx_sysmem_clear3d_create(struct m2a_device *dev,
                                        const struct m2a_shader_bin *vs_bin,
                                        const struct m2a_shader_bin *fs_bin,
                                        uint32_t color_const_vec4,
                                        struct a7xx_sysmem_clear3d **out_c3) {
    if (!dev || !vs_bin || !fs_bin || !vs_bin->code || vs_bin->code_bytes == 0u ||
        !fs_bin->code || fs_bin->code_bytes == 0u || !out_c3) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_c3 = NULL;

    struct a7xx_sysmem_clear3d *c3 = (struct a7xx_sysmem_clear3d *)calloc(1u, sizeof(*c3));
    if (!c3) {
        return M2A_ERR_NO_MEM;
    }
    c3->color_const_vec4 = color_const_vec4;

    static const float k_clear3d_verts[12] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         3.0f, -1.0f, 0.0f, 1.0f,
        -1.0f,  3.0f, 0.0f, 1.0f,
    };
    const uint32_t sh_flags = M2A_BO_SHADER | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC;
    const uint32_t vb_flags = M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC;
    m2a_status_t rc = alloc_upload_clear3d_bo(dev, sh_flags, vs_bin->code, vs_bin->code_bytes,
                                              &c3->vs_bo);
    if (rc != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return rc;
    }
    rc = alloc_upload_clear3d_bo(dev, sh_flags, fs_bin->code, fs_bin->code_bytes, &c3->fs_bo);
    if (rc != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return rc;
    }
    rc = alloc_upload_clear3d_bo(dev, vb_flags, k_clear3d_verts, sizeof(k_clear3d_verts),
                                 &c3->vbo);
    if (rc != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return rc;
    }

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.vs.merged_regs = true;
    pd.fs.merged_regs = true;
    a7xx_vs_desc_apply_shader_bin(&pd.vs, vs_bin);
    a7xx_fs_desc_apply_shader_bin(&pd.fs, fs_bin, NULL);
    pd.vs.shader_bo = c3->vs_bo;
    pd.vs.shader_bytes = vs_bin->code_bytes;
    pd.fs.shader_bo = c3->fs_bo;
    pd.fs.shader_bytes = fs_bin->code_bytes;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.samples = 1u;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(dev);

    rc = a7xx_graphics_pipeline_bake(&c3->pipe, &pd);
    if (rc != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return rc;
    }

    struct a7xx_rasterizer_desc rd;
    memset(&rd, 0, sizeof(rd));
    rd.cull_mode = A7XX_CULL_NONE;
    rd.polygon_mode = A7XX_POLY_FILL;
    rd.depth_clip_enable = true;
    rd.line_width = 1.0f;
    rc = a7xx_rasterizer_cso_bake(&c3->rast, &rd);
    if (rc != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return rc;
    }

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    rc = a7xx_blend_cso_bake(&c3->blend, &bd);
    if (rc != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return rc;
    }

    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    rc = a7xx_depth_stencil_cso_bake(&c3->ds, &dsd);
    if (rc != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return rc;
    }

    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    vid.binding_count = 1u;
    vid.bindings[0].stride = 16u;
    vid.attrib_count = 1u;
    vid.attribs[0].location = 0u;
    vid.attribs[0].binding = 0u;
    vid.attribs[0].format = M2A_FMT_RGBA32_FLOAT;
    vid.attribs[0].offset = 0u;
    rc = a7xx_vertex_input_cso_bake(&c3->vi, &vid);
    if (rc != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return rc;
    }

    const struct m2a_chip_info *c3_chip = dev ? m2a_device_chip_info(dev) : NULL;

    struct m2a_cs pre_cs;
    (void)m2a_cs_init_external(&pre_cs, c3->pre_mrt_blob,
                               (uint32_t)(sizeof(c3->pre_mrt_blob) / sizeof(c3->pre_mrt_blob[0])));
    adreno_cs_bind_chip(&pre_cs, c3_chip);
    a7xx_emit_disable_draw_states(&pre_cs);
    if (c3->pipe.prog_dwords > 0u) {
        if (a7xx_cs_emit_blob(&pre_cs, c3->pipe.prog_blob, c3->pipe.prog_dwords) != M2A_OK) {
            a7xx_sysmem_clear3d_destroy(c3);
            return M2A_ERR_NO_MEM;
        }
    }
    c3->pre_mrt_dwords = m2a_cs_dwords(&pre_cs);

    struct m2a_cs post_cs;
    (void)m2a_cs_init_external(&post_cs, c3->post_mrt_blob,
                               (uint32_t)(sizeof(c3->post_mrt_blob) / sizeof(c3->post_mrt_blob[0])));
    adreno_cs_bind_chip(&post_cs, c3_chip);
    if (a7xx_cs_emit_blob(&post_cs, c3->rast.pm4_blob, c3->rast.pm4_dwords) != M2A_OK ||
        a7xx_cs_emit_blob(&post_cs, c3->blend.pm4_blob, c3->blend.pm4_dwords) != M2A_OK ||
        a7xx_cs_emit_blob(&post_cs, c3->ds.pm4_blob, c3->ds.pm4_dwords) != M2A_OK ||
        !m2a_cs_reserve(&post_cs, 4u)) {
        a7xx_sysmem_clear3d_destroy(c3);
        return M2A_ERR_NO_MEM;
    }
    m2a_cs_write_reg32(&post_cs, M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, 0u);
    m2a_cs_write_reg32(&post_cs, M2A_REG_A7XX_GRAS_SU_DEPTH_PLANE_CNTL, 0u);
    if (a7xx_cs_emit_blob(&post_cs, c3->vi.pm4_blob, c3->vi.pm4_dwords) != M2A_OK) {
        a7xx_sysmem_clear3d_destroy(c3);
        return M2A_ERR_NO_MEM;
    }
    c3->post_mrt_dwords = m2a_cs_dwords(&post_cs);

    struct m2a_cs tail_cs;
    (void)m2a_cs_init_external(&tail_cs, c3->tail_blob,
                               (uint32_t)(sizeof(c3->tail_blob) / sizeof(c3->tail_blob[0])));
    adreno_cs_bind_chip(&tail_cs, c3_chip);
    if (!m2a_cs_reserve(&tail_cs, 16u)) {
        a7xx_sysmem_clear3d_destroy(c3);
        return M2A_ERR_NO_MEM;
    }
    m2a_cs_pkt4(&tail_cs, M2A_REG_A7XX_VFD_FETCH(0), 4u);
    m2a_cs_emit64(&tail_cs, c3->vbo->iova);
    m2a_cs_emit(&tail_cs, 48u);
    m2a_cs_emit(&tail_cs, 16u);
    m2a_cs_write_reg32(&tail_cs, M2A_REG_A7XX_VFD_INDEX_OFFSET, 0u);
    m2a_cs_write_reg32(&tail_cs, M2A_REG_A7XX_VFD_INSTANCE_START_OFFSET, 0u);
    m2a_cs_write_reg32(&tail_cs, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0, 0u);
    m2a_cs_write_reg32(&tail_cs, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0, 0u);
    c3->tail_dwords = m2a_cs_dwords(&tail_cs);

    *out_c3 = c3;
    return M2A_OK;
}

static void append_pm4_blob(struct m2a_cs *cs, const uint32_t *blob, uint32_t dwords) {
    if (dwords == 0u || !blob) {
        return;
    }
    memcpy(cs->cur, blob, (size_t)dwords * sizeof(uint32_t));
    cs->cur += dwords;
}

static uint32_t clear3d_f32_to_u32(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t clear3d_guardband_3_6(float offset, float scale) {
    const float gb_min = -32768.0f;
    const float gb_max = 32767.0f;
    float abs_scale = fabsf(scale);
    if (abs_scale < 1e-12f) {
        return 511u;
    }
    float gb_min_ndc = (gb_min - offset) / abs_scale;
    float gb_max_ndc = (gb_max - offset) / abs_scale;
    float gb_adj = fminf(-gb_min_ndc, gb_max_ndc);
    if (gb_adj < 1.0f || isinf(gb_adj)) {
        return 511u;
    }
    int exp = 0;
    float mant = frexpf(gb_adj, &exp);
    if (exp <= 0 || exp > 8) {
        return 511u;
    }
    uint32_t mant_u = (uint32_t)truncf(mant * 128.0f) - 64u;
    return ((uint32_t)(exp - 1) << 6) | (mant_u & 0x3fu);
}

static void emit_clear3d_viewport_scissor(struct m2a_cs *cs, uint32_t w, uint32_t h) {
    float sx = (float)w * 0.5f;
    float sy = (float)h * 0.5f;
    float ox = sx;
    float oy = sy;
    uint32_t gw = clear3d_guardband_3_6(ox, sx);
    uint32_t gh = clear3d_guardband_3_6(oy, sy);
    uint32_t gb_w = (gw < 511u) ? gw : 511u;
    uint32_t gb_h = (gh < 511u) ? gh : 511u;

    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_CL_VPORT(0), 6u);
    m2a_cs_emit(cs, clear3d_f32_to_u32(ox));
    m2a_cs_emit(cs, clear3d_f32_to_u32(sx));
    m2a_cs_emit(cs, clear3d_f32_to_u32(oy));
    m2a_cs_emit(cs, clear3d_f32_to_u32(sy));
    m2a_cs_emit(cs, 0u);          /* 0.0f */
    m2a_cs_emit(cs, 0x3f800000u); /* 1.0f */

    uint32_t sc_max_x = (w > 0u) ? (w - 1u) : 0u;
    uint32_t sc_max_y = (h > 0u) ? (h - 1u) : 0u;
    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_SC_VIEWPORT_SCISSOR(0), 2u);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, (sc_max_x & 0x7fffu) | ((sc_max_y & 0x7fffu) << 16));

    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_CL_Z_CLAMP(0), 2u);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, 0x3f800000u);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_CL_GUARDBAND_CLIP_ADJ,
                       (gb_w & 0x1ffu) | ((gb_h & 0x1ffu) << 10));

    adreno_cs_gen(cs)->emit_rb_z_clamp(cs, 0u, 0x3f800000u);

    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_SC_SCREEN_SCISSOR(0), 2u);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit(cs, (sc_max_x & 0x7fffu) | ((sc_max_y & 0x7fffu) << 16));
}

static bool can_use_sysmem_clear3d(const struct a7xx_render_encoder *enc,
                                   const struct m2a_render_pass *pass) {
    if (!enc || !enc->dev || !m2a_device_clear3d(enc->dev) || !pass) {
        return false;
    }
    if (pass->has_ds || pass->uses_fb_fetch || enc->fb_desc_bo != NULL) {
        return false;
    }
    if (pass->width == 0u || pass->height == 0u ||
        pass->width > 16384u || pass->height > 16384u) {
        return false;
    }
    if (pass->color_count == 0u) {
        return false;
    }
    const struct a7xx_color_attachment *c0 = &pass->colors[0];
    if (!c0->bo || c0->memoryless || c0->load_op != A7XX_LOAD_CLEAR) {
        return false;
    }
    for (uint32_t i = 1u; i < pass->color_count; i++) {
        if (pass->colors[i].bo && pass->colors[i].load_op == A7XX_LOAD_CLEAR) {
            return false;
        }
    }
    if (resolve_attach_samples(c0->samples, c0->layout) != 1u) {
        return false;
    }
    enum a7xx_pixel_format fmt0 = resolve_color_fmt(c0);
    if (fmt0 == M2A_FMT_A8_UNORM) {
        return false;
    }
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt0);
    if (!fi || fi->is_int || fi->is_uint || fi->is_depth || fi->is_stencil ||
        fi->rb_fmt == 0xffu) {
        return false;
    }
    return true;
}

static bool emit_sysmem_clear3d_draw(struct a7xx_render_encoder *enc,
                                     const struct m2a_render_pass *pass) {
    const struct a7xx_sysmem_clear3d *c3 =
        (enc && enc->dev) ? m2a_device_clear3d(enc->dev) : NULL;
    if (!c3 || !enc->cs) {
        return false;
    }

    uint32_t need_dw = c3->pre_mrt_dwords + c3->post_mrt_dwords + c3->tail_dwords + 64u;
    if (need_dw < 512u) {
        need_dw = 512u;
    }
    struct m2a_cs *cs = enc->cs;
    if (!m2a_cs_reserve(cs, need_dw)) {
        return false;
    }

    if (enc->cb) {
        if (c3->pipe.vs_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, c3->pipe.vs_bo);
        }
        if (c3->pipe.fs_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, c3->pipe.fs_bo);
        }
        for (uint32_t i = 0u; i < 4u; i++) {
            if (c3->pipe.aux_bos[i]) {
                (void)m2a_cmdbuf_attach_bo(enc->cb, c3->pipe.aux_bos[i]);
            }
        }
        if (c3->vbo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, c3->vbo);
        }
    }

    append_pm4_blob(cs, c3->pre_mrt_blob, c3->pre_mrt_dwords);

    enum a7xx_pixel_format fmt0 = resolve_color_fmt(&pass->colors[0]);
    const struct a7xx_format_hw_info *fi0 = a7xx_get_format_info(fmt0);
    uint32_t srgb0 = (fi0 && fi0->is_srgb) ? 1u : 0u;
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_MRT(0), a7xx_encode_sp_fs_mrt_reg(fmt0));
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_SRGB_CNTL, srgb0);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_SRGB_CNTL, srgb0);

    append_pm4_blob(cs, c3->post_mrt_blob, c3->post_mrt_dwords);
    emit_clear3d_viewport_scissor(cs, pass->width, pass->height);
    append_pm4_blob(cs, c3->tail_blob, 5u); /* VFD_FETCH(0): pkt4 + 4 dwords */

    uint32_t color_dw[4] = { 0u, 0u, 0u, 0u };
    for (uint32_t i = 0u; i < 4u; i++) {
        memcpy(&color_dw[i], &pass->colors[0].clear_color[i], sizeof(uint32_t));
    }
    a7xx_emit_load_state6_direct(cs, M2A_CP_LOAD_STATE6_FRAG, c3->color_const_vec4,
                                 M2A_A7XX_ST_CONSTANTS, M2A_A7XX_SB_FS_SHADER,
                                 1u, color_dw, 4u);

    append_pm4_blob(cs, c3->tail_blob + 5u, c3->tail_dwords - 5u);

    uint32_t initiator = ((uint32_t)A7XX_PRIM_TRILIST & 0x3fu) | (2u << 6);
    m2a_cs_pkt7(cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(cs, initiator);
    m2a_cs_emit(cs, 1u);
    m2a_cs_emit(cs, 3u);

    enc->prim_restart_valid = false;
    enc->vfd_offsets_valid = false;
    enc->used_mrt_mask |= 1u;
    enc->dirty_mrt_mask |= 1u;
    enc->dirty_mrt_no_overlap_mask |= 1u;
    enc->used_3d_clear = true;
    return true;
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
        if (enc->flush_st) {
            enc->flush_st->gpu_busy_no_wfi = false;
        }
        a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, ts_iova);
    }

    uint64_t prof_rp_start = enc->cb ? m2a_cmdbuf_prof_active_rp_iova(enc->cb) : 0ULL;
    if (prof_rp_start != 0ULL) {
        a7xx_emit_prof_timestamp_no_wfi(cs, prof_rp_start);
    }

    emit_window_scissor(cs, 0u, 0u, w_br, h_br);

    bool prev_sysmem = (enc->flush_st && enc->flush_st->ccu_mode == 1u);
    bool prev_sysmem_regs = (prev_sysmem && enc->flush_st->sysmem_regs_valid &&
                             enc->flush_st->rp_static_emitted);
    if (!prev_sysmem_regs) {
        emit_window_offset(cs, 0u, 0u);
        emit_bin_control(cs, 0u, 0u, false);

        if (!enc->flush_st || !enc->flush_st->rp_static_emitted) {
            emit_rp_static_regs(cs, enc, chip);
        } else {
            a7xx_emit_skip_ib2_enable_global(cs, 0u);
            a7xx_emit_disable_draw_states(cs);
        }

        /* Direct Sysmem setup registers: RB_BUFFER_CNTL (0x8812) = all buffers in sysmem (A7xx & A8xx). */
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8812, 0x3ffu);
        if (adreno_cs_gen(cs)->caps.has_rb_8e06) {
            m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_UNKNOWN_8E06, 0x02082000u);
        }
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8007, 0u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8110, 0x2u);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_BLIT_CLEAR_MODE, 0u);
    }

    a7xx_emit_set_marker(cs, M2A_A7XX_RM_DIRECT_RENDER);

    /* Flush/invalidate CCU at Direct Sysmem transition or when tracked read hazards require it.
     * On clean GMEM -> SYSMEM (after CCU_RESOLVE_CLEAN+WFI at GMEM end) or back-to-back SYSMEM
     * RPs with tracked_read_hazards, skip redundant CCU_CLEAN and WFI stalls. */
    uint32_t pending_all = enc->flush_st
                               ? (enc->flush_st->pending_flush_bits | enc->flush_st->hazard_write_union)
                               : 0u;
    pending_all |= enc->deferred_read_flush_bits;
    bool prev_gmem = (enc->flush_st && enc->flush_st->ccu_mode == 2u);
    bool clean_gmem_to_sysmem = prev_gmem &&
                                (pending_all & (M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH)) == 0u &&
                                !pass->uses_fb_fetch &&
                                enc->fb_desc_bo == NULL;
    bool has_sysmem_clear = false;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        if (pass->colors[i].bo && pass->colors[i].load_op == A7XX_LOAD_CLEAR) {
            has_sysmem_clear = true;
            break;
        }
    }
    bool use_3d_clear = has_sysmem_clear && can_use_sysmem_clear3d(enc, pass);
    bool has_2d_clear = has_sysmem_clear && !use_3d_clear;

    if (clean_gmem_to_sysmem) {
        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
        if (pass->has_ds) {
            a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
        }
        uint32_t read_haz = enc->deferred_read_flush_bits;
        for (uint32_t i = 0u; i < pass->color_count; i++) {
            const struct a7xx_color_attachment *c = &pass->colors[i];
            if (!c->memoryless && c->bo) {
                if (c->load_op == A7XX_LOAD_LOAD ||
                    (pending_write_bits_for_bo(enc->flush_st, c->bo) & ~(uint32_t)M2A_INVAL_UCHE) != 0u) {
                    read_haz |= m2a_flush_consume_read(enc->flush_st, c->bo, 0u);
                }
            }
        }
        if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo) {
            enum a7xx_pixel_format dfmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
            const struct a7xx_format_hw_info *dfi = a7xx_get_format_info(dfmt);
            bool load_d = dfi->is_depth && (pass->ds.depth_load_op == A7XX_LOAD_LOAD);
            bool load_s = dfi->is_stencil && (pass->ds.stencil_load_op == A7XX_LOAD_LOAD);
            if (load_d || load_s ||
                (pending_write_bits_for_bo(enc->flush_st, pass->ds.bo) & ~(uint32_t)M2A_INVAL_UCHE) != 0u) {
                read_haz |= m2a_flush_consume_read(enc->flush_st, pass->ds.bo, 0u);
            }
        }
        if (!pass->tracked_read_hazards) {
            read_haz |= M2A_INVAL_UCHE | (pending_all & M2A_FLUSH_UCHE);
        }
        if (enc->flush_st && enc->flush_st->gpu_busy_no_wfi) {
            /* Drain prior GMEM RB_BLIT resolves before switching VPC_ATTR_BUF_BASE_GMEM to 0x1E0000. */
            read_haz |= M2A_WAIT_FOR_IDLE;
        }
        if (((read_haz | (enc->flush_st ? enc->flush_st->pending_flush_bits : 0u)) &
             (M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
            read_haz |= M2A_WAIT_FOR_IDLE;
        }
        if ((read_haz & M2A_WAIT_FOR_IDLE) != 0u &&
            (pending_all & M2A_INVAL_UCHE) != 0u) {
            read_haz |= M2A_INVAL_UCHE;
        }
        a7xx_hw_emit_flush(cs, enc->flush_st, read_haz);
    } else {
        uint32_t ds_pending = pass->tracked_read_hazards
                                  ? ((enc->flush_st ? enc->flush_st->pending_flush_bits : 0u) |
                                     enc->deferred_read_flush_bits)
                                  : pending_all;
        bool pipelined_sysmem = prev_sysmem &&
                                !has_2d_clear &&
                                !pass->has_ds &&
                                (ds_pending & M2A_FLUSH_CCU_DEPTH) == 0u &&
                                !pass->uses_fb_fetch &&
                                enc->fb_desc_bo == NULL;
        uint32_t begin_flush = (pipelined_sysmem && pass->tracked_read_hazards)
                                   ? enc->deferred_read_flush_bits
                                   : (M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE | enc->deferred_read_flush_bits);
        if (!pipelined_sysmem) {
            begin_flush |= M2A_INVAL_CCU_COLOR | M2A_WAIT_FOR_IDLE;
        }
        if (!prev_sysmem || pass->has_ds || (ds_pending & M2A_FLUSH_CCU_DEPTH) != 0u) {
            begin_flush |= M2A_FLUSH_CCU_DEPTH | M2A_INVAL_CCU_DEPTH;
        }
        if (enc->flush_st) {
            uint32_t read_haz = 0u;
            for (uint32_t i = 0u; i < pass->color_count; i++) {
                const struct a7xx_color_attachment *c = &pass->colors[i];
                if (!c->bo || c->memoryless) {
                    continue;
                }
                if (pipelined_sysmem && pass->tracked_read_hazards &&
                    !(c->layout && c->layout->is_mutable)) {
                    read_haz |= m2a_flush_consume_ccu_color_target(enc->flush_st, c->bo);
                } else {
                    read_haz |= m2a_flush_consume_read(enc->flush_st, c->bo, 0u);
                }
            }
            if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo) {
                read_haz |= m2a_flush_consume_read(enc->flush_st, pass->ds.bo, 0u);
            }
            begin_flush |= read_haz;
            if (pipelined_sysmem) {
                if ((read_haz & (M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
                    begin_flush |= M2A_INVAL_CCU_COLOR | M2A_WAIT_FOR_IDLE;
                } else if (((enc->flush_st->pending_flush_bits | enc->deferred_read_flush_bits) &
                            (M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
                    begin_flush |= M2A_WAIT_FOR_IDLE;
                }
            }
        }
        a7xx_hw_emit_flush(cs, enc->flush_st, begin_flush);
    }
    enc->deferred_read_flush_bits = 0u;
    if (!prev_sysmem || !prev_sysmem_regs) {
        adreno_emit_sysmem_ccu_cntl(cs, chip);
    }
    if (!prev_sysmem_regs) {
        a7xx_emit_set_visibility_override(cs, 1u);
        a7xx_emit_set_mode(cs, 0u);
    }

    if (use_3d_clear) {
        emit_mrt_and_ds_state(cs, pass, NULL, enc->flush_st);
        if (!enc->flush_st || enc->flush_st->last_msaa_samples != 1u) {
            a7xx_emit_msaa_state(cs, 1u, true);
        }
        if (!emit_sysmem_clear3d_draw(enc, pass)) {
            emit_sysmem_clears(enc, pass);
        }
    } else {
        emit_sysmem_clears(enc, pass);
        emit_mrt_and_ds_state(cs, pass, NULL, enc->flush_st);
        if (!enc->flush_st || enc->flush_st->last_msaa_samples != 1u) {
            a7xx_emit_msaa_state(cs, 1u, true);
        }
    }
    if (enc->flush_st) {
        enc->flush_st->ccu_mode = 1u;
        enc->flush_st->rp_static_emitted = true;
        enc->flush_st->sysmem_regs_valid = true;
        enc->flush_st->last_msaa_samples = 1u;
    }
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
        if (enc->fb_desc_owned) {
            m2a_bo_release(enc->fb_desc_bo);
        }
        enc->fb_desc_bo = NULL;
        enc->fb_desc_off = 0ULL;
        enc->fb_desc_owned = false;
    }
}

static bool color_attach_is_dead_memless(const struct a7xx_render_encoder *enc, uint32_t i);

static bool rp_sysmem_demote_eligible(const struct m2a_render_pass *pass,
                                      const struct a7xx_render_encoder *enc,
                                      enum a7xx_demote_reject *out_reason) {
    if (!pass || pass->mode_pref != A7XX_RP_MODE_AUTO) {
        if (out_reason) *out_reason = A7XX_DEMOTE_OTHER;
        return false;
    }
    if (pass->has_ds) {
        if (out_reason) *out_reason = A7XX_DEMOTE_HAS_DS;
        return false;
    }
    uint32_t present_colors = 0u;
    uint8_t live_color_mask = 0u;
    uint8_t present_all_mask = 0u;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        present_all_mask |= (uint8_t)(1u << i);
        if (enc && color_attach_is_dead_memless(enc, i)) {
            continue;
        }
        present_colors++;
        live_color_mask |= (uint8_t)(1u << i);
        if (c->memoryless || !c->bo || c->resolve_bo != NULL ||
            resolve_attach_samples(c->samples, c->layout) > 1u) {
            if (out_reason) *out_reason = A7XX_DEMOTE_MSAA_MEMLESS;
            return false;
        }
        if (c->store_op != A7XX_STORE_STORE ||
            (!c->layout && c->load_op == A7XX_LOAD_CLEAR)) {
            if (out_reason) *out_reason = A7XX_DEMOTE_LOAD_STORE;
            return false;
        }
    }
    if (present_colors == 0u) {
        if (out_reason) *out_reason = A7XX_DEMOTE_OTHER;
        return false;
    }
    if (pass->uses_fb_fetch || (enc && enc->fb_desc_bo != NULL)) {
        const struct m2a_chip_info *chip = pass->chip
                                               ? pass->chip
                                               : ((enc && enc->dev) ? m2a_device_chip_info(enc->dev) : NULL);
        bool has_ov = (chip != NULL && adreno_gen_ops_for_chip(chip)->caps.has_gmem_overlap);
        if (!enc || !enc->fbfetch_demote_possible || present_colors != 1u ||
            enc->gmem_draw_count > A7XX_DEMOTE_FB_MAX_DRAWS ||
            enc->fb_fetch_draw_count > A7XX_DEMOTE_FB_MAX_FBFETCH ||
            (has_ov && (enc->fb_raw_barriers > 0u || enc->fb_war_barriers > 0u)) ||
            (rp_is_large_fbfetch_surface(pass) &&
             (enc->fb_fetch_draw_count > A7XX_DEMOTE_FB_MAX_FBFETCH_LARGE ||
              enc->fb_raw_barriers > A7XX_DEMOTE_FB_MAX_RAW_LARGE ||
              enc->fb_war_barriers > 0u)) ||
            ((enc->fbfetch_mrt_mask & present_all_mask) & ~live_color_mask) != 0u) {
            if (out_reason) *out_reason = A7XX_DEMOTE_FB_FETCH;
            return false;
        }
    }
    if (out_reason) *out_reason = A7XX_DEMOTE_OK;
    return true;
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
    bool gmem_planned = false;
    struct a7xx_gmem_config gmem_cfg;
    memset(&gmem_cfg, 0, sizeof(gmem_cfg));
    bool hard_gmem = false;
    bool want_bin = false;
    bool has_msaa_or_res = false;
    bool want_gmem = rp_analyze_gmem_want(pass, &hard_gmem, &want_bin, &has_msaa_or_res);
    bool can_defer_plan = want_gmem &&
                          pass->mode_pref == A7XX_RP_MODE_AUTO &&
                          !pass->force_hw_binning &&
                          !pass->uses_fb_fetch &&
                          !has_msaa_or_res &&
                          (chip == NULL || chip->gmem_bytes == 0u || chip->gmem_bytes >= 524288u);
    if (want_gmem) {
        if (can_defer_plan) {
            use_gmem = true;
            gmem_planned = false;
        } else {
            m2a_status_t plan_rc = rp_compute_gmem_config(pass, chip, hard_gmem, want_bin,
                                                          &use_gmem, &gmem_cfg);
            if (plan_rc != M2A_OK) {
                return plan_rc;
            }
            gmem_planned = use_gmem;
        }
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
    uint32_t backed_colors = 0u;
    bool backed_ok = true;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        if (c->load_op == A7XX_LOAD_CLEAR ||
            (c->load_op == A7XX_LOAD_LOAD && c->bo && !c->memoryless)) {
            enc->tile_init_mask |= (uint8_t)(1u << i);
        }
        if (c->memoryless) {
            enc->memless_color_mask |= (uint8_t)(1u << i);
        } else {
            backed_colors++;
            backed_ok &= (c->bo != NULL && c->resolve_bo == NULL &&
                          resolve_attach_samples(c->samples, c->layout) <= 1u &&
                          c->store_op == A7XX_STORE_STORE &&
                          (c->layout != NULL || c->load_op != A7XX_LOAD_CLEAR));
        }
    }
    enc->fbfetch_demote_possible =
        (pass->mode_pref == A7XX_RP_MODE_AUTO && !pass->has_ds &&
         backed_colors == 1u && backed_ok);
    enc->use_gmem = use_gmem;
    enc->gmem_planned = gmem_planned;
    if (gmem_planned) {
        enc->gmem = gmem_cfg;
    }
    enc->pass_samples = compute_pass_samples(pass);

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
        if (!pass->cs) {
            a7xx_prof_emit_cb_start(cb);
        }
    }

    bool likely_demote = false;
    if (use_gmem && !pass->force_hw_binning &&
        (uint64_t)pass->width * (uint64_t)pass->height < 1500000ULL) {
        likely_demote = rp_sysmem_demote_eligible(pass, NULL, NULL);
    }

    if (pass->cs) {
        enc->cs = pass->cs;
        adreno_cs_bind_chip(enc->cs, chip);
    } else if (enc->cb) {
        uint64_t cs_min = use_gmem ? (likely_demote ? 8192ULL : 32768ULL) : 4096ULL;
        uint64_t cs_cap = 0ULL;
        m2a_status_t rc = m2a_cmdbuf_cs_acquire(enc->cb, M2A_CS_SLOT_PRIMARY, cs_min,
                                                &enc->owned_cs_bo, &enc->owned_cs_off, &cs_cap);
        if (rc != M2A_OK ||
            m2a_cs_init_slice(&enc->owned_cs, enc->owned_cs_bo, enc->owned_cs_off, cs_cap) != M2A_OK) {
            release_encoder_bos(enc);
            if (!arena) {
                free(enc);
            }
            return (rc != M2A_OK) ? rc : M2A_ERR_IO;
        }
        enc->cs = &enc->owned_cs;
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

    if (enc->cb) {
        uint64_t st_min = use_gmem ? (likely_demote ? 4096ULL : 32768ULL) : 4096ULL;
        uint64_t st_cap = 0ULL;
        m2a_status_t src = m2a_cmdbuf_cs_acquire(enc->cb, M2A_CS_SLOT_STATE, st_min,
                                                 &enc->state_cs_bo, &enc->state_cs_off, &st_cap);
        if (src != M2A_OK ||
            m2a_cs_init_slice(&enc->state_cs, enc->state_cs_bo, enc->state_cs_off, st_cap) != M2A_OK) {
            release_encoder_bos(enc);
            if (!arena) {
                free(enc);
            }
            return (src != M2A_OK) ? src : M2A_ERR_IO;
        }
    } else if (enc->dev) {
        m2a_status_t src = m2a_bo_alloc(enc->dev, 131072ULL,
                                        M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                        true, &enc->state_cs_bo);
        if (src != M2A_OK || m2a_cs_init(&enc->state_cs, enc->state_cs_bo) != M2A_OK) {
            release_encoder_bos(enc);
            if (!arena) {
                free(enc);
            }
            return src != M2A_OK ? src : M2A_ERR_IO;
        }
    }

    if (use_gmem && (enc->cb || enc->dev)) {
        m2a_status_t rc = M2A_OK;
        if (enc->cb) {
            uint64_t dr_min = likely_demote ? 4096ULL : 32768ULL;
            uint64_t dr_cap = 0ULL;
            rc = m2a_cmdbuf_cs_acquire(enc->cb, M2A_CS_SLOT_DRAW, dr_min,
                                       &enc->draw_cs_bo, &enc->draw_cs_off, &dr_cap);
            if (rc != M2A_OK ||
                m2a_cs_init_slice(&enc->draw_cs, enc->draw_cs_bo, enc->draw_cs_off, dr_cap) != M2A_OK) {
                release_encoder_bos(enc);
                if (!arena) {
                    free(enc);
                }
                return (rc != M2A_OK) ? rc : M2A_ERR_IO;
            }
        } else {
            rc = m2a_bo_alloc(enc->dev, 262144ULL,
                              M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                              true, &enc->draw_cs_bo);
            if (rc != M2A_OK || m2a_cs_init(&enc->draw_cs, enc->draw_cs_bo) != M2A_OK) {
                release_encoder_bos(enc);
                if (!arena) {
                    free(enc);
                }
                return rc != M2A_OK ? rc : M2A_ERR_IO;
            }
        }

        bool allow_auto_bin = adreno_gen_ops_for_chip(chip)->caps.has_auto_hw_binning;
        enc->want_vsc_draws = (pass->force_hw_binning || (pass->auto_hw_binning && allow_auto_bin)) &&
                              (enc->gmem_planned ? (enc->gmem.hw_binning && enc->gmem.nbins > 1u) : true);
        enc->gmem_spec_overlap_from_start =
            (enc->use_gmem && enc->fbfetch_demote_possible &&
             enc->state_cs_bo != NULL && enc->draw_cs_bo != NULL &&
             adreno_gen_ops_for_chip(chip)->caps.has_gmem_overlap &&
             (pass->uses_fb_fetch || enc->memless_color_mask != 0u));
        if (pass->force_hw_binning && enc->gmem.hw_binning) {
            uint64_t vsc_bytes = (uint64_t)A7XX_VSC_PRIM_STRM_PITCH * M2A_A750_NUM_VSC_PIPES +
                                 (uint64_t)A7XX_VSC_DRAW_STRM_PITCH * M2A_A750_NUM_VSC_PIPES +
                                 (uint64_t)M2A_A750_NUM_VSC_PIPES * 4ULL;
            struct m2a_queue *q = cb ? m2a_cmdbuf_queue(cb) : NULL;
            rc = q ? m2a_queue_acquire_vsc_bo(q, vsc_bytes, &enc->vsc_bo)
                   : m2a_bo_alloc(enc->dev, vsc_bytes, M2A_BO_GPU_READ_WRITE, true, &enc->vsc_bo);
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
    }
    if (cb) {
        (void)m2a_cmdbuf_prof_rp_begin(cb, pass->width, pass->height,
                                       enc->flush_st ? enc->flush_st->emitted_flush_count : 0u);
    }

    if (!use_gmem) {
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
        if (pipe->state_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, pipe->state_bo);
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
        if (enc->cb && rast && rast->state_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, rast->state_bo);
        }
        a7xx_gfx_state_bind_rasterizer(&enc->gfx, rast);
    }
}

void a7xx_render_bind_blend(struct a7xx_render_encoder *enc,
                            const struct a7xx_blend_cso *blend) {
    if (enc && enc->active) {
        if (enc->cb && blend && blend->state_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, blend->state_bo);
        }
        a7xx_gfx_state_bind_blend(&enc->gfx, blend);
    }
}

void a7xx_render_bind_depth_stencil(struct a7xx_render_encoder *enc,
                                    const struct a7xx_depth_stencil_cso *ds) {
    if (enc && enc->active) {
        if (enc->cb && ds && ds->state_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, ds->state_bo);
        }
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
        if (enc->cb && vi && vi->state_bo) {
            (void)m2a_cmdbuf_attach_bo(enc->cb, vi->state_bo);
        }
        a7xx_gfx_state_bind_vertex_input(&enc->gfx, vi);
    }
}

void a7xx_render_note_read_bo(struct a7xx_render_encoder *enc, const struct m2a_bo *bo) {
    if (!enc || !enc->active || !enc->flush_st || enc->flush_st->hazard_write_union == 0u || !bo) {
        return;
    }
    uint32_t haz = m2a_flush_consume_read(enc->flush_st, bo, M2A_INVAL_UCHE);
    if (haz == M2A_FLUSH_NONE) {
        return;
    }
    if ((haz & (M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
        haz |= M2A_WAIT_FOR_IDLE;
    }
    if (!enc->use_gmem) {
        if (enc->cs && m2a_cs_reserve(enc->cs, 32u)) {
            a7xx_hw_emit_flush(enc->cs, enc->flush_st, haz);
        }
    } else {
        enc->deferred_read_flush_bits |= haz;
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
            if (enc->use_gmem) {
                enc->deferred_read_flush_bits |= haz | M2A_WAIT_MEM_WRITES;
            } else {
                a7xx_hw_emit_flush(active_draw_cs(enc), enc->flush_st, haz | M2A_WAIT_MEM_WRITES);
            }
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
    float vals[4] = { r, g, b, a };
    if (!enc->has_dynamic_blend_constants ||
        memcmp(enc->dynamic_blend_constants, vals, sizeof(vals)) != 0) {
        memcpy(enc->dynamic_blend_constants, vals, sizeof(vals));
        enc->has_dynamic_blend_constants = true;
        enc->dynamic_blend_dirty = true;
    }
}

void a7xx_render_set_stencil_ref(struct a7xx_render_encoder *enc,
                                 uint8_t front_ref, uint8_t back_ref) {
    if (!enc || !enc->active) {
        return;
    }
    if (!enc->has_dynamic_stencil_ref ||
        enc->dynamic_stencil_ref_front != front_ref ||
        enc->dynamic_stencil_ref_back != back_ref) {
        enc->dynamic_stencil_ref_front = front_ref;
        enc->dynamic_stencil_ref_back = back_ref;
        enc->has_dynamic_stencil_ref = true;
        enc->dynamic_stencil_dirty = true;
    }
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
    uint32_t enable_mask;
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
        if (enc->cb) {
            m2a_cmdbuf_cs_advance(enc->cb, M2A_CS_SLOT_STATE, enc->state_cs_bo,
                                  enc->state_cs_off, (uint64_t)used * 4ULL);
        } else {
            m2a_bo_sync_cache(enc->state_cs_bo, enc->state_cs_off,
                              (uint64_t)used * 4ULL, M2A_CACHE_CLEAN);
        }
    }
    uint64_t alloc_bytes = 131072ULL;
    if ((uint64_t)needed_dwords * 4ULL > alloc_bytes) {
        alloc_bytes = ((uint64_t)needed_dwords * 4ULL + 4095ULL) & ~4095ULL;
    }
    struct m2a_bo *new_bo = NULL;
    uint64_t new_off = 0ULL;
    uint64_t new_cap = 0ULL;
    if (enc->cb) {
        if (m2a_cmdbuf_cs_acquire(enc->cb, M2A_CS_SLOT_STATE, alloc_bytes,
                                  &new_bo, &new_off, &new_cap) != M2A_OK ||
            !new_bo ||
            m2a_cs_init_slice(&enc->state_cs, new_bo, new_off, new_cap) != M2A_OK) {
            m2a_bo_release(new_bo);
            enc->encode_failed = true;
            return false;
        }
    } else {
        if (m2a_bo_alloc(enc->dev, alloc_bytes,
                         M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                         true, &new_bo) != M2A_OK ||
            !new_bo ||
            m2a_cs_init(&enc->state_cs, new_bo) != M2A_OK) {
            m2a_bo_release(new_bo);
            enc->encode_failed = true;
            return false;
        }
        new_off = 0ULL;
    }
    m2a_bo_release(enc->state_cs_bo);
    enc->state_cs_bo = new_bo;
    enc->state_cs_off = new_off;
    enc->gmem_overlap_state_iova = 0ULL;
    if (!m2a_cs_reserve(&enc->state_cs, needed_dwords)) {
        enc->encode_failed = true;
        return false;
    }
    return true;
}

static uint64_t ensure_gmem_overlap_state_iova(struct a7xx_render_encoder *enc) {
    if (!enc) {
        return 0ULL;
    }
    if (enc->gmem_overlap_state_iova != 0ULL) {
        return enc->gmem_overlap_state_iova;
    }
    if (!ensure_state_cs_space(enc, 4u)) {
        return 0ULL;
    }
    uint32_t start_dw = m2a_cs_dwords(&enc->state_cs);
    m2a_cs_write_reg32(&enc->state_cs, M2A_REG_A7XX_GRAS_SC_CNTL,
                       adreno_cs_gen(&enc->state_cs)->caps.gras_sc_cntl_overlap_base |
                       (3u << 3));
    uint32_t end_dw = m2a_cs_dwords(&enc->state_cs);
    if (end_dw != start_dw + 2u) {
        return 0ULL;
    }
    enc->gmem_overlap_state_iova =
        enc->state_cs_bo->iova + enc->state_cs_off + (uint64_t)start_dw * 4ULL;
    return enc->gmem_overlap_state_iova;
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
    out_slot->enable_mask = M2A_A7XX_DS_ALL;
    out_slot->iova = enc->state_cs_bo->iova + enc->state_cs_off + (uint64_t)start_dw * 4ULL;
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
    uint8_t cur_write_mask = enc->gfx.pipeline ? enc->gfx.pipeline->written_mrt_mask : 0u;
    if (enc->gfx.blend) {
        cur_write_mask &= enc->gfx.blend->active_write_mask;
    }
    uint8_t cur_read_mask =
        cur_fb_fetch ? (enc->gfx.pipeline->fbfetch_mrt_mask ? enc->gfx.pipeline->fbfetch_mrt_mask
                                                            : 0xffu)
                     : 0u;
    bool cur_self_overlap_fb = cur_fb_fetch && ((cur_read_mask & cur_write_mask) != 0u);
    if (enc->fbfetch_demote_possible) {
        bool large_fb = rp_is_large_fbfetch_surface(enc->pass);
        bool would_raw = cur_fb_fetch && (enc->gmem_draw_count > 0u || enc->used_3d_clear) &&
                         ((enc->dirty_mrt_no_overlap_mask & cur_read_mask) != 0u);
        bool would_war = !cur_fb_fetch && enc->gmem_draw_count > 0u &&
                         ((enc->pending_fb_read_mask & cur_write_mask) != 0u);
        uint32_t max_fbfetch = large_fb ? A7XX_DEMOTE_FB_MAX_FBFETCH_LARGE : A7XX_DEMOTE_FB_MAX_FBFETCH;
        if (enc->vsc_bo != NULL ||
            ((cur_write_mask | cur_read_mask) & enc->memless_color_mask) != 0u ||
            enc->gmem_draw_count >= A7XX_DEMOTE_FB_MAX_DRAWS ||
            (cur_fb_fetch && enc->fb_fetch_draw_count >= max_fbfetch) ||
            (large_fb && would_war) ||
            (large_fb && would_raw &&
             enc->fb_raw_barriers >= A7XX_DEMOTE_FB_MAX_RAW_LARGE)) {
            enc->fbfetch_demote_possible = false;
            if (enc->gmem_spec_overlap_from_start && !enc->spec_fb_barrier_overflow) {
                enc->pending_fb_read_mask = 0u;
            }
        }
    }
    bool may_demote = enc->fbfetch_demote_possible;
    bool has_gmem_overlap = adreno_cs_gen(dcs)->caps.has_gmem_overlap;
    if (enc->use_gmem && !may_demote && !enc->gmem_overlap_active && has_gmem_overlap) {
        if (cur_fb_fetch || enc->pass->uses_fb_fetch || enc->fb_desc_bo != NULL ||
            enc->memless_color_mask != 0u) {
            enc->gmem_overlap_active = true;
        }
    }
    bool use_gmem_overlap = (enc->use_gmem && !may_demote && enc->gmem_overlap_active && has_gmem_overlap);
    bool did_wfi = false;
    /* Group 0 handles same-target reads. Group 10 adds hardware overlap
     * ordering for cross-target reads and subsequent writes, GMEM only.
     * Keep the explicit barriers until SYSMEM replay has been ruled out. */
    bool raw = cur_fb_fetch && (enc->gmem_draw_count || enc->used_3d_clear) &&
               (enc->dirty_mrt_no_overlap_mask & cur_read_mask);
    bool war = !cur_fb_fetch && enc->gmem_draw_count &&
               (enc->pending_fb_read_mask & cur_write_mask);
    bool spec_raw = false;
    bool spec_war = false;
    bool hw_overlap = use_gmem_overlap && enc->state_cs_bo;
    if (hw_overlap && cur_fb_fetch) {
        enc->dirty_mrt_no_overlap_mask &= (uint8_t)~cur_read_mask;
    }
    if (!hw_overlap && (raw || war)) {
        bool speculative = may_demote && enc->gmem_spec_overlap_from_start &&
                           enc->use_gmem && dcs == &enc->draw_cs;
        uint32_t start = m2a_cs_dwords(dcs);
        if (war) {
            a7xx_emit_wait_for_idle(dcs);
        } else if (enc->use_gmem) {
            a7xx_emit_event_write7(dcs, M2A_VGT_CCU_CLEAN_COLOR, 0u, 0u, 0u);
            if (adreno_cs_gen(dcs)->caps.need_wfi_after_gmem_ccu_clean) {
                a7xx_emit_wait_for_idle(dcs);
                a7xx_emit_wait_mem_writes(dcs);
            }
            a7xx_emit_event_write7(dcs, M2A_VGT_CACHE_INVALIDATE7, 0u, 0u, 0u);
            a7xx_emit_wait_for_idle(dcs);
        } else {
            a7xx_hw_emit_flush(dcs, enc->flush_st,
                               M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE | M2A_WAIT_FOR_IDLE);
        }
        if (speculative) {
            uint32_t len = m2a_cs_dwords(dcs) - start;
            if (!enc->spec_fb_barrier_overflow && len && len <= UINT16_MAX &&
                enc->spec_fb_barrier_count < A7XX_MAX_SPEC_FB_BARRIERS) {
                uint32_t idx = enc->spec_fb_barrier_count++;
                enc->spec_fb_barriers[idx].dw_off = start;
                enc->spec_fb_barriers[idx].dw_len = (uint16_t)len;
                enc->spec_fb_barriers[idx].is_war = war;
                spec_raw = raw;
                spec_war = war;
            } else {
                enc->spec_fb_barrier_overflow = true;
            }
        }
        did_wfi = true;
        enc->pending_fb_read_mask = 0u;
        if (raw) {
            enc->fb_raw_barriers++;
            enc->dirty_mrt_no_overlap_mask = 0u;
            enc->dirty_mrt_mask = 0u;
            if (!spec_raw) enc->tile_init_mask = 0u;
        } else {
            enc->fb_war_barriers++;
        }
    }
    if (did_wfi && !spec_raw && !spec_war) {
        enc->gmem_pending_fb_read_mask = 0u;
    }
    if (cur_fb_fetch && (!did_wfi || spec_raw) && (enc->tile_init_mask & cur_read_mask) != 0u) {
        uint8_t need_init = (uint8_t)(enc->tile_init_mask & cur_read_mask);
        enc->tile_init_fbfetch_mask |= need_init;
        enc->tile_init_mask &= (uint8_t)~need_init;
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

        struct a7xx_draw_state_slot slots[11];
        uint32_t slot_cnt = 0u;

        for (uint32_t i = 0u; i < (uint32_t)(sizeof(pre_z_groups) / sizeof(pre_z_groups[0])); i++) {
            uint32_t flag = pre_z_groups[i].flag;
            if ((orig_dirty & flag) == 0u) {
                continue;
            }
            /* Pre-baked CSO state_bo is already translated at allocation time for the active gen. */
            bool allow_raw_cso = true;
            if (allow_raw_cso && flag == A7XX_DIRTY_PIPELINE && enc->gfx.pipeline &&
                enc->gfx.pipeline->state_iova != 0ULL) {
                uint32_t sd = enc->gfx.pipeline->state_dwords
                                  ? enc->gfx.pipeline->state_dwords
                                  : enc->gfx.pipeline->prog_dwords;
                if (sd > 0u) {
                    slots[slot_cnt].gid = 0u;
                    slots[slot_cnt].dwords = sd;
                    slots[slot_cnt].enable_mask = M2A_A7XX_DS_ALL;
                    slots[slot_cnt].iova = enc->gfx.pipeline->state_iova;
                    slot_cnt++;
                    enc->gfx.cso_flushes++;
                    continue;
                }
            }
            if (allow_raw_cso && flag == A7XX_DIRTY_RAST && enc->gfx.rast &&
                enc->gfx.rast->state_iova != 0ULL) {
                uint32_t sd = enc->gfx.rast->state_dwords
                                  ? enc->gfx.rast->state_dwords
                                  : enc->gfx.rast->pm4_dwords;
                if (sd > 0u) {
                    slots[slot_cnt].gid = 1u;
                    slots[slot_cnt].dwords = sd;
                    slots[slot_cnt].enable_mask = M2A_A7XX_DS_ALL;
                    slots[slot_cnt].iova = enc->gfx.rast->state_iova;
                    slot_cnt++;
                    enc->gfx.cso_flushes++;
                    continue;
                }
            }
            if (allow_raw_cso && flag == A7XX_DIRTY_BLEND && enc->gfx.blend &&
                enc->gfx.blend->state_iova != 0ULL) {
                uint32_t sd = enc->gfx.blend->state_dwords
                                  ? enc->gfx.blend->state_dwords
                                  : enc->gfx.blend->pm4_dwords;
                if (sd > 0u) {
                    slots[slot_cnt].gid = 2u;
                    slots[slot_cnt].dwords = sd;
                    slots[slot_cnt].enable_mask = M2A_A7XX_DS_GMEM | M2A_A7XX_DS_SYSMEM;
                    slots[slot_cnt].iova = enc->gfx.blend->state_iova;
                    slot_cnt++;
                    enc->gfx.cso_flushes++;
                    continue;
                }
            }
            if (allow_raw_cso && flag == A7XX_DIRTY_DS && enc->gfx.ds &&
                enc->gfx.ds->state_iova != 0ULL) {
                uint32_t sd = enc->gfx.ds->state_dwords
                                  ? enc->gfx.ds->state_dwords
                                  : enc->gfx.ds->pm4_dwords;
                if (sd > 0u) {
                    slots[slot_cnt].gid = 3u;
                    slots[slot_cnt].dwords = sd;
                    slots[slot_cnt].enable_mask = M2A_A7XX_DS_GMEM | M2A_A7XX_DS_SYSMEM;
                    slots[slot_cnt].iova = enc->gfx.ds->state_iova;
                    slot_cnt++;
                    enc->gfx.cso_flushes++;
                    continue;
                }
            }
            if (allow_raw_cso && flag == A7XX_DIRTY_VFD_ATTRS && enc->gfx.vi &&
                enc->gfx.vi->state_iova != 0ULL) {
                uint32_t sd = enc->gfx.vi->state_dwords
                                  ? enc->gfx.vi->state_dwords
                                  : enc->gfx.vi->pm4_dwords;
                if (sd > 0u) {
                    slots[slot_cnt].gid = 5u;
                    slots[slot_cnt].dwords = sd;
                    slots[slot_cnt].enable_mask = M2A_A7XX_DS_ALL;
                    slots[slot_cnt].iova = enc->gfx.vi->state_iova;
                    slot_cnt++;
                    enc->gfx.cso_flushes++;
                    continue;
                }
            }
            if (emit_state_group_flag(enc, flag,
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
                    slots[slot_cnt].enable_mask = M2A_A7XX_DS_GMEM | M2A_A7XX_DS_SYSMEM;
                    slots[slot_cnt].iova = enc->state_cs_bo->iova + enc->state_cs_off +
                                           (uint64_t)start_dw * 4ULL;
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

        /* Group 9: dynamic constants (reloaded whenever Group 0 invalidated state) + dynamic overrides + VFD offsets.
         * Skip re-emitting Group 9 on consecutive draws when constants, pipeline, overrides, and offsets are unchanged. */
        bool has_vs_consts = (enc->gfx.vs_consts.dwords != NULL && enc->gfx.vs_consts.dword_count > 0u);
        bool has_fs_consts = (enc->gfx.fs_consts.dwords != NULL && enc->gfx.fs_consts.dword_count > 0u);
        bool pipe_changed = ((orig_dirty & A7XX_DIRTY_PIPELINE) != 0u);
        bool offsets_changed = (!enc->vfd_offsets_valid ||
                                enc->last_vtx_offset != vtx_offset ||
                                enc->last_first_inst != first_inst);
        bool need_dp = (enc->gfx.pipeline && enc->gfx.pipeline->vs_direct_driver_params);
        bool need_g9 = offsets_changed ||
                       enc->dynamic_blend_dirty ||
                       enc->dynamic_stencil_dirty ||
                       (has_vs_consts && ((orig_dirty & A7XX_DIRTY_VS_CONSTS) != 0u || pipe_changed)) ||
                       (has_fs_consts && ((orig_dirty & A7XX_DIRTY_FS_CONSTS) != 0u || pipe_changed)) ||
                       (need_dp && pipe_changed);
        if (need_g9) {
            if (!ensure_state_cs_space(enc, 216u)) {
                return;
            }
            uint32_t start_dw = m2a_cs_dwords(&enc->state_cs);
            if (has_vs_consts) {
                (void)a7xx_gfx_state_emit_flag(&enc->gfx, A7XX_DIRTY_VS_CONSTS, &enc->state_cs);
            }
            if (has_fs_consts) {
                (void)a7xx_gfx_state_emit_flag(&enc->gfx, A7XX_DIRTY_FS_CONSTS, &enc->state_cs);
            }
            if (need_dp) {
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
                slots[slot_cnt].enable_mask = M2A_A7XX_DS_ALL;
                slots[slot_cnt].iova = enc->state_cs_bo->iova + enc->state_cs_off +
                                       (uint64_t)start_dw * 4ULL;
                slot_cnt++;
            }
            enc->vfd_offsets_valid = true;
            enc->last_vtx_offset = vtx_offset;
            enc->last_first_inst = first_inst;
            enc->dynamic_blend_dirty = false;
            enc->dynamic_stencil_dirty = false;
        }

        bool need_gmem_overlap =
            (use_gmem_overlap || (may_demote && enc->gmem_spec_overlap_from_start)) &&
            ((cur_fb_fetch && !cur_self_overlap_fb) ||
             (!cur_fb_fetch &&
              ((enc->gmem_pending_fb_read_mask & cur_write_mask) != 0u)));
        if (need_gmem_overlap) {
            if ((orig_dirty & A7XX_DIRTY_PIPELINE) != 0u || !enc->gmem_gid10_enabled) {
                uint64_t ov_iova = ensure_gmem_overlap_state_iova(enc);
                if (!ov_iova) {
                    enc->encode_failed = true;
                    return;
                } else {
                    slots[slot_cnt].gid = 10u;
                    slots[slot_cnt].dwords = 2u;
                    slots[slot_cnt].enable_mask = M2A_A7XX_DS_GMEM;
                    slots[slot_cnt].iova = ov_iova;
                    slot_cnt++;
                    enc->gmem_overlap_emitted = true;
                    enc->gmem_gid10_enabled = true;
                }
            }
            enc->gmem_ov_draws++;
        } else {
            if (enc->gmem_gid10_enabled) {
                slots[slot_cnt].gid = 10u;
                slots[slot_cnt].dwords = 0u;
                slots[slot_cnt].enable_mask = 0u;
                slots[slot_cnt].iova = 0ULL;
                slot_cnt++;
                enc->gmem_gid10_enabled = false;
            }
            if (cur_self_overlap_fb || (orig_dirty & A7XX_DIRTY_PIPELINE) != 0u) {
                enc->gmem_overlap_emitted = cur_self_overlap_fb;
            }
            if (!cur_fb_fetch) {
                enc->gmem_nf_draws++;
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
                                               slots[i].iova, slots[i].enable_mask, true);
            }
        }
        record_draw_scissor_union(enc);
        enc->gfx.dirty_mask = 0u;
        enc->prev_draw_was_fb_fetch = cur_fb_fetch;
        if (cur_fb_fetch) {
            enc->fb_fetch_draw_count++;
        }
        enc->used_mrt_mask |= cur_write_mask;
        if (!enc->use_gmem || !cur_fb_fetch || may_demote) {
            enc->dirty_mrt_mask |= cur_write_mask;
        }
        bool hw_self_overlap = has_gmem_overlap;
        if ((!cur_self_overlap_fb || !hw_self_overlap) && (!enc->gmem_gid10_enabled || may_demote)) {
            enc->dirty_mrt_no_overlap_mask |= cur_write_mask;
        }
        enc->pending_fb_read_mask |= cur_read_mask;
        enc->gmem_pending_fb_read_mask |= cur_read_mask;
        enc->fbfetch_mrt_mask |= cur_read_mask;
        enc->gmem_draw_count++;
        return;
    }

    /* Inline fallback when no device/state_cs BO is attached (synthetic stack-CS tests). */
    bool pipe_dirty = (enc->gfx.dirty_mask & A7XX_DIRTY_PIPELINE) != 0u;
    if (!did_wfi && enc->gmem_draw_count > 0u && pipe_dirty) {
        if (m2a_cs_reserve(dcs, 2u)) {
            a7xx_emit_wait_for_idle(dcs);
        }
    }

    (void)a7xx_gfx_state_flush_dirty(&enc->gfx, dcs);
    enc->gmem_overlap_emitted = cur_self_overlap_fb;
    enc->gmem_gid10_enabled = false;
    if (!cur_fb_fetch) {
        enc->gmem_nf_draws++;
    }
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
    record_draw_scissor_union(enc);
    m2a_cs_write_reg32(dcs, M2A_REG_A7XX_VFD_INDEX_OFFSET, vtx_offset);
    m2a_cs_write_reg32(dcs, M2A_REG_A7XX_VFD_INSTANCE_START_OFFSET, first_inst);
    enc->prev_draw_was_fb_fetch = cur_fb_fetch;
    if (cur_fb_fetch) {
        enc->fb_fetch_draw_count++;
    }
    enc->used_mrt_mask |= cur_write_mask;
    if (!enc->use_gmem || !cur_fb_fetch || may_demote) {
        enc->dirty_mrt_mask |= cur_write_mask;
    }
    bool hw_self_overlap_fb = adreno_cs_gen(dcs)->caps.has_gmem_overlap;
    if (!cur_self_overlap_fb || !hw_self_overlap_fb) {
        enc->dirty_mrt_no_overlap_mask |= cur_write_mask;
    }
    enc->pending_fb_read_mask |= cur_read_mask;
    enc->gmem_pending_fb_read_mask |= cur_read_mask;
    enc->fbfetch_mrt_mask |= cur_read_mask;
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
    if (!m2a_cs_reserve(dcs, (bc ? 14u : 10u) + 96u + 40u)) {
        enc->encode_failed = true;
        return;
    }
    emit_draw_common(enc, dcs, first_vertex, first_instance);
    if (enc->encode_failed || !m2a_cs_reserve(dcs, (bc ? 14u : 10u) + 40u)) {
        enc->encode_failed = true;
        return;
    }
    if (!enc->prim_restart_valid || enc->prim_restart_enabled) {
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0, 0u);
        m2a_cs_write_reg32(dcs, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0, 0u);
        enc->prim_restart_enabled = false;
        enc->prim_restart_valid = true;
    }
    enum a7xx_prim_type pt = enc->has_prim_override ? enc->prim_type_override : enc->gfx.pipeline->prim_type;
    uint32_t prim = (uint32_t)pt & 0x3fu;
    uint32_t vis_cull = (enc->use_gmem && enc->want_vsc_draws) ? (1u << 8) : 0u;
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
    if (!m2a_cs_reserve(dcs, (bc ? 20u : 16u) + 96u + 40u)) {
        enc->encode_failed = true;
        return;
    }
    emit_draw_common(enc, dcs, (uint32_t)vertex_offset, first_instance);
    if (enc->encode_failed || !m2a_cs_reserve(dcs, (bc ? 20u : 16u) + 40u)) {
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
    uint32_t vis_cull = (enc->use_gmem && enc->want_vsc_draws) ? (1u << 8) : 0u;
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

static bool color_attach_is_dead_memless(const struct a7xx_render_encoder *enc, uint32_t i) {
    const struct a7xx_color_attachment *c = &enc->pass->colors[i];
    if (!c->memoryless || c->resolve_bo != NULL || c->store_op != A7XX_STORE_DONT_CARE) {
        return false;
    }
    if ((enc->used_mrt_mask & (1u << i)) != 0u ||
        (enc->fbfetch_mrt_mask & (1u << i)) != 0u) {
        return false;
    }
    return true;
}

static bool color_attach_is_dead_for_gmem(const struct a7xx_render_encoder *enc, uint32_t i) {
    const struct a7xx_color_attachment *c = &enc->pass->colors[i];
    if (c->resolve_bo != NULL || c->store_op != A7XX_STORE_DONT_CARE) {
        return false;
    }
    if ((enc->used_mrt_mask & (1u << i)) != 0u ||
        (enc->fbfetch_mrt_mask & (1u << i)) != 0u) {
        return false;
    }
    return true;
}

static bool rp_is_noop_discard(const struct a7xx_render_encoder *enc) {
    const struct m2a_render_pass *pass = enc->pass;
    if (!pass || pass->mode_pref != A7XX_RP_MODE_AUTO || enc->gmem_draw_count > 0u ||
        (enc->draw_cs_bo && m2a_cs_dwords(&enc->draw_cs) > 0u) ||
        pass->timestamp_bo != NULL || pass->flush_after) {
        return false;
    }
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        const struct a7xx_color_attachment *c = &pass->colors[i];
        if (!color_attach_present(c)) {
            continue;
        }
        if (c->resolve_bo != NULL) {
            return false;
        }
        if (!c->memoryless && c->bo != NULL && c->store_op == A7XX_STORE_STORE) {
            return false;
        }
    }
    if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo != NULL) {
        if (resolve_ds_depth_store_op(&pass->ds) == A7XX_STORE_STORE ||
            resolve_ds_stencil_store_op(&pass->ds) == A7XX_STORE_STORE) {
            return false;
        }
    }
    return true;
}

bool a7xx_render_is_noop_discard(const struct a7xx_render_encoder *enc) {
    return (enc && enc->active) ? rp_is_noop_discard(enc) : false;
}

static bool can_elide_color0_pass(const struct m2a_render_pass *p) {
    if (!p || p->color_count == 0u || p->has_ds) {
        return false;
    }
    const struct a7xx_color_attachment *c0 = &p->colors[0];
    if (c0->memoryless || !c0->bo) {
        return false;
    }
    if (c0->load_op != A7XX_LOAD_LOAD && c0->load_op != A7XX_LOAD_CLEAR) {
        return false;
    }
    if (c0->store_op != A7XX_STORE_STORE) {
        return false;
    }
    return true;
}

static uint32_t sort_unique_u32(uint32_t *arr, uint32_t n) {
    for (uint32_t i = 1u; i < n; i++) {
        uint32_t key = arr[i];
        uint32_t j = i;
        while (j > 0u && arr[j - 1u] > key) {
            arr[j] = arr[j - 1u];
            j--;
        }
        arr[j] = key;
    }
    uint32_t out = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        if (out == 0u || arr[i] != arr[out - 1u]) {
            arr[out++] = arr[i];
        }
    }
    return out;
}

bool a7xx_rects_cover_target(const uint32_t (*rects)[4], uint32_t count,
                             uint32_t width, uint32_t height) {
    if (!rects || count == 0u || width == 0u || height == 0u) {
        return false;
    }
    if (count > M2A_A7XX_MAX_COVER_RECTS) {
        count = M2A_A7XX_MAX_COVER_RECTS;
    }
    uint32_t clamped[M2A_A7XX_MAX_COVER_RECTS][4];
    uint32_t valid = 0u;
    uint32_t xs[2u * M2A_A7XX_MAX_COVER_RECTS + 2u];
    uint32_t ys[2u * M2A_A7XX_MAX_COVER_RECTS + 2u];
    uint32_t nx = 0u, ny = 0u;
    xs[nx++] = 0u;
    xs[nx++] = width;
    ys[ny++] = 0u;
    ys[ny++] = height;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t x0 = rects[i][0];
        uint32_t y0 = rects[i][1];
        uint32_t x1 = (rects[i][2] > width) ? width : rects[i][2];
        uint32_t y1 = (rects[i][3] > height) ? height : rects[i][3];
        if (x1 <= x0 || y1 <= y0) {
            continue;
        }
        if (x0 == 0u && y0 == 0u && x1 >= width && y1 >= height) {
            return true;
        }
        clamped[valid][0] = x0;
        clamped[valid][1] = y0;
        clamped[valid][2] = x1;
        clamped[valid][3] = y1;
        valid++;
        xs[nx++] = x0;
        xs[nx++] = x1;
        ys[ny++] = y0;
        ys[ny++] = y1;
    }
    if (valid == 0u) {
        return false;
    }
    nx = sort_unique_u32(xs, nx);
    ny = sort_unique_u32(ys, ny);
    for (uint32_t xi = 0u; xi + 1u < nx; xi++) {
        uint32_t cx0 = xs[xi];
        uint32_t cx1 = xs[xi + 1u];
        for (uint32_t yi = 0u; yi + 1u < ny; yi++) {
            uint32_t cy0 = ys[yi];
            uint32_t cy1 = ys[yi + 1u];
            bool covered = false;
            for (uint32_t r = 0u; r < valid; r++) {
                if (clamped[r][0] <= cx0 && clamped[r][2] >= cx1 &&
                    clamped[r][1] <= cy0 && clamped[r][3] >= cy1) {
                    covered = true;
                    break;
                }
            }
            if (!covered) {
                return false;
            }
        }
    }
    return true;
}

void a7xx_render_elide_color0_load(struct a7xx_render_encoder *enc) {
    if (!enc || !enc->active || !can_elide_color0_pass(enc->pass)) {
        return;
    }
    enc->elide_color0_load = true;
}

void a7xx_render_add_color0_cover_rect(struct a7xx_render_encoder *enc,
                                       uint32_t x0, uint32_t y0,
                                       uint32_t x1, uint32_t y1) {
    if (!enc || !enc->active || !can_elide_color0_pass(enc->pass)) {
        return;
    }
    if (x1 > enc->pass->width) {
        x1 = enc->pass->width;
    }
    if (y1 > enc->pass->height) {
        y1 = enc->pass->height;
    }
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    if (x0 == 0u && y0 == 0u && x1 >= enc->pass->width && y1 >= enc->pass->height) {
        enc->elide_color0_load = true;
        return;
    }
    if (enc->elide_color0_rect_count < M2A_A7XX_MAX_COVER_RECTS) {
        uint32_t idx = enc->elide_color0_rect_count++;
        enc->elide_color0_rects[idx].x0 = x0;
        enc->elide_color0_rects[idx].y0 = y0;
        enc->elide_color0_rects[idx].x1 = x1;
        enc->elide_color0_rects[idx].y1 = y1;
        uint32_t rflat[M2A_A7XX_MAX_COVER_RECTS][4];
        for (uint32_t i = 0u; i < enc->elide_color0_rect_count; i++) {
            rflat[i][0] = enc->elide_color0_rects[i].x0;
            rflat[i][1] = enc->elide_color0_rects[i].y0;
            rflat[i][2] = enc->elide_color0_rects[i].x1;
            rflat[i][3] = enc->elide_color0_rects[i].y1;
        }
        if (a7xx_rects_cover_target(rflat, enc->elide_color0_rect_count,
                                    enc->pass->width, enc->pass->height)) {
            enc->elide_color0_load = true;
        }
    }
}

m2a_status_t a7xx_render_emit_pre_gmem_blit(struct a7xx_render_encoder *enc,
                                            const struct m2a_blit_op *op) {
    if (!enc || !enc->active || !enc->use_gmem || !enc->cs || !op) {
        return M2A_ERR_INVALID_ARG;
    }
    if (enc->cb) {
        if (op->src_bo && m2a_cmdbuf_attach_bo(enc->cb, op->src_bo) != M2A_OK) {
            return M2A_ERR_IO;
        }
        if (op->dst_bo && m2a_cmdbuf_attach_bo(enc->cb, op->dst_bo) != M2A_OK) {
            return M2A_ERR_IO;
        }
    }
    return a7xx_blit_emit_cs(enc->cs, enc->flush_st, op);
}

enum a7xx_demote_reject a7xx_render_demote_reason(const struct a7xx_render_encoder *enc) {
    if (!enc || !enc->use_gmem || !enc->pass ||
        enc->pass->mode_pref != A7XX_RP_MODE_AUTO ||
        enc->vsc_bo != NULL) {
        return A7XX_DEMOTE_OTHER;
    }
    enum a7xx_demote_reject reason = A7XX_DEMOTE_OTHER;
    if (!rp_sysmem_demote_eligible(enc->pass, enc, &reason)) {
        return reason;
    }
    if (!enc->draw_cs_bo || m2a_cs_dwords(&enc->draw_cs) == 0u) {
        return A7XX_DEMOTE_OK;
    }
    uint64_t rp_area = (uint64_t)enc->pass->width * (uint64_t)enc->pass->height;
    if (rp_area >= 1500000ULL && enc->gmem_draw_count > A7XX_DEMOTE_LARGE_MAX_DRAWS) {
        return A7XX_DEMOTE_DRAWS;
    }
    return A7XX_DEMOTE_OK;
}

bool a7xx_render_can_demote_sysmem(const struct a7xx_render_encoder *enc) {
    return a7xx_render_demote_reason(enc) == A7XX_DEMOTE_OK;
}

m2a_status_t a7xx_render_pass_end_with_stats(struct a7xx_render_encoder *enc,
                                             struct a7xx_rp_end_stats *out_stats) {
    if (!enc || !enc->active) {
        return M2A_ERR_INVALID_ARG;
    }
    enc->active = false;
    const struct m2a_render_pass *orig_pass = enc->pass;
    const struct m2a_render_pass *pass = orig_pass;
    struct m2a_cs *cs = enc->cs;
    const struct m2a_chip_info *chip = pass->chip
                                           ? pass->chip
                                           : (enc->dev ? m2a_device_chip_info(enc->dev) : NULL);

    struct a7xx_rp_end_stats local_stats;
    memset(&local_stats, 0, sizeof(local_stats));
    local_stats.orig_nbins = (enc->use_gmem && enc->gmem_planned) ? enc->gmem.nbins : 0u;
    local_stats.used_mrt_mask = enc->used_mrt_mask;

    if (enc->use_gmem && rp_is_noop_discard(enc)) {
        if (enc->cb) {
            m2a_cmdbuf_prof_rp_cancel(enc->cb);
        }
        local_stats.used_gmem = false;
        local_stats.noop_skipped = true;
        local_stats.final_nbins = 0u;
        if (out_stats) {
            *out_stats = local_stats;
        }
        release_encoder_bos(enc);
        if (!enc->cb || !m2a_cmdbuf_arena(enc->cb)) {
            free(enc);
        }
        return M2A_OK;
    }

    if (enc->state_cs_bo && m2a_cs_dwords(&enc->state_cs) > 0u) {
        uint32_t sdw = m2a_cs_dwords(&enc->state_cs);
        if (enc->cb) {
            m2a_cmdbuf_cs_advance(enc->cb, M2A_CS_SLOT_STATE, enc->state_cs_bo,
                                  enc->state_cs_off, (uint64_t)sdw * 4ULL);
        } else {
            m2a_bo_sync_cache(enc->state_cs_bo, enc->state_cs_off,
                              (uint64_t)sdw * 4ULL, M2A_CACHE_CLEAN);
        }
    }

    uint32_t ddw = enc->draw_cs_bo ? m2a_cs_dwords(&enc->draw_cs) : 0u;
    bool did_sysmem_replay = false;
    if (a7xx_render_can_demote_sysmem(enc) && m2a_cs_reserve(cs, 512u)) {
        enc->use_gmem = false;
        enc->gmem_planned = false;
        if (enc->fb_desc_bo != NULL) {
            (void)pack_fb_fetch_descriptors(enc, chip);
        }
        emit_sysmem_begin_regs(enc, pass, chip);
        if (enc->draw_cs_bo && ddw > 0u) {
            if (ddw <= 256u && m2a_cs_reserve(cs, ddw)) {
                memcpy(cs->cur, enc->draw_cs.start, (size_t)ddw * 4u);
                cs->cur += ddw;
            } else {
                if (enc->cb) {
                    m2a_cmdbuf_cs_advance(enc->cb, M2A_CS_SLOT_DRAW, enc->draw_cs_bo,
                                          enc->draw_cs_off, (uint64_t)ddw * 4ULL);
                } else {
                    m2a_bo_sync_cache(enc->draw_cs_bo, enc->draw_cs_off,
                                      (uint64_t)ddw * 4ULL, M2A_CACHE_CLEAN);
                }
                if (m2a_cs_reserve(cs, 8u)) {
                    uint64_t d_iova = enc->draw_cs_bo->iova + enc->draw_cs_off;
                    m2a_cs_pkt7(cs, M2A_CP_INDIRECT_BUFFER, 3u);
                    m2a_cs_emit64(cs, d_iova);
                    m2a_cs_emit(cs, ddw);
                }
            }
        }
        did_sysmem_replay = true;
    }

    struct m2a_render_pass pruned;
    if (enc->use_gmem) {
        uint32_t pruned_cnt = 0u;
        uint32_t pruned_memless_cnt = 0u;
        for (uint32_t i = 0u; i < pass->color_count; i++) {
            if (color_attach_present(&pass->colors[i]) && color_attach_is_dead_for_gmem(enc, i)) {
                pruned_cnt++;
                if (pass->colors[i].memoryless) {
                    pruned_memless_cnt++;
                }
            }
        }
        bool prune_dead_ds = (enc->gmem_draw_count == 0u && pass->has_ds &&
                              (pass->ds.bo != NULL || pass->ds.memoryless) &&
                              pass->ds.depth_load_op != A7XX_LOAD_LOAD &&
                              pass->ds.stencil_load_op != A7XX_LOAD_LOAD &&
                              resolve_ds_depth_store_op(&pass->ds) == A7XX_STORE_DONT_CARE &&
                              resolve_ds_stencil_store_op(&pass->ds) == A7XX_STORE_DONT_CARE);
        if (pruned_cnt > 0u || prune_dead_ds) {
            pruned = *pass;
            if (prune_dead_ds) {
                pruned.has_ds = false;
            }
            uint32_t active_attach = pruned.has_ds ? 1u : 0u;
            for (uint32_t i = 0u; i < pruned.color_count; i++) {
                if (color_attach_present(&pruned.colors[i]) &&
                    color_attach_is_dead_for_gmem(enc, i)) {
                    pruned.colors[i].memoryless = false;
                    pruned.colors[i].bo = NULL;
                } else if (color_attach_present(&pruned.colors[i])) {
                    active_attach++;
                }
            }
            if (active_attach > 0u) {
                bool new_use_gmem = false;
                struct a7xx_gmem_config new_cfg;
                if (a7xx_render_plan_gmem(&pruned, chip, &new_use_gmem, &new_cfg) == M2A_OK &&
                    new_use_gmem && new_cfg.possible &&
                    (!enc->gmem_planned || new_cfg.nbins <= enc->gmem.nbins)) {
                    if (!enc->gmem_planned) {
                        local_stats.orig_nbins = new_cfg.nbins;
                    }
                    enc->gmem = new_cfg;
                    enc->gmem_planned = true;
                    enc->pass = &pruned;
                    pass = enc->pass;
                    local_stats.pruned_memless_count = pruned_memless_cnt;
                    if (enc->fb_desc_bo != NULL) {
                        (void)pack_fb_fetch_descriptors(enc, chip);
                    }
                }
            }
        }

        if (!enc->gmem_planned) {
            (void)a7xx_render_ensure_gmem_plan(enc, chip);
            if (enc->use_gmem && enc->gmem_planned) {
                local_stats.orig_nbins = enc->gmem.nbins;
            } else if (m2a_cs_reserve(cs, 512u)) {
                if (enc->elide_color0_load && can_elide_color0_pass(pass)) {
                    if (pass != &pruned) {
                        pruned = *pass;
                    }
                    pruned.colors[0].load_op = A7XX_LOAD_DONT_CARE;
                    enc->pass = &pruned;
                    pass = enc->pass;
                }
                enc->use_gmem = false;
                if (enc->fb_desc_bo != NULL) {
                    (void)pack_fb_fetch_descriptors(enc, chip);
                }
                emit_sysmem_begin_regs(enc, pass, chip);
                if (enc->draw_cs_bo && ddw > 0u) {
                    if (ddw <= 256u && m2a_cs_reserve(cs, ddw)) {
                        memcpy(cs->cur, enc->draw_cs.start, (size_t)ddw * 4u);
                        cs->cur += ddw;
                    } else {
                        if (enc->cb) {
                            m2a_cmdbuf_cs_advance(enc->cb, M2A_CS_SLOT_DRAW, enc->draw_cs_bo,
                                                  enc->draw_cs_off, (uint64_t)ddw * 4ULL);
                        } else {
                            m2a_bo_sync_cache(enc->draw_cs_bo, enc->draw_cs_off,
                                              (uint64_t)ddw * 4ULL, M2A_CACHE_CLEAN);
                        }
                        if (m2a_cs_reserve(cs, 8u)) {
                            uint64_t d_iova = enc->draw_cs_bo->iova + enc->draw_cs_off;
                            m2a_cs_pkt7(cs, M2A_CP_INDIRECT_BUFFER, 3u);
                            m2a_cs_emit64(cs, d_iova);
                            m2a_cs_emit(cs, ddw);
                        }
                    }
                }
                did_sysmem_replay = true;
            }
        }
    }

    if (enc->use_gmem && enc->elide_color0_load && can_elide_color0_pass(pass)) {
        if (pass != &pruned) {
            pruned = *pass;
        }
        pruned.colors[0].load_op = A7XX_LOAD_DONT_CARE;
        enc->pass = &pruned;
        pass = enc->pass;
    }

    if (enc->use_gmem && enc->spec_fb_barrier_count > 0u &&
        enc->draw_cs_bo != NULL && enc->draw_cs.start != NULL) {
        uint32_t total_dw = m2a_cs_dwords(&enc->draw_cs);
        for (uint32_t i = 0u; i < enc->spec_fb_barrier_count; i++) {
            uint32_t off = enc->spec_fb_barriers[i].dw_off;
            uint32_t len = enc->spec_fb_barriers[i].dw_len;
            if (len >= 1u && off + len <= total_dw) {
                enc->draw_cs.start[off] = m2a_pm4_pkt7_hdr(M2A_CP_NOP, len - 1u);
                for (uint32_t j = 1u; j < len; j++) {
                    enc->draw_cs.start[off + j] = 0u;
                }
                if (enc->spec_fb_barriers[i].is_war) {
                    if (enc->fb_war_barriers > 0u) {
                        enc->fb_war_barriers--;
                    }
                } else {
                    if (enc->fb_raw_barriers > 0u) {
                        enc->fb_raw_barriers--;
                    }
                }
            }
        }
        enc->spec_fb_barrier_count = 0u;
    }

    if (enc->use_gmem && enc->draw_cs_bo && ddw > 0u) {
        if (enc->cb) {
            m2a_cmdbuf_cs_advance(enc->cb, M2A_CS_SLOT_DRAW, enc->draw_cs_bo,
                                  enc->draw_cs_off, (uint64_t)ddw * 4ULL);
        } else {
            m2a_bo_sync_cache(enc->draw_cs_bo, enc->draw_cs_off,
                              (uint64_t)ddw * 4ULL, M2A_CACHE_CLEAN);
        }
    } else if (!did_sysmem_replay && enc->draw_cs_bo && ddw > 0u) {
        if (enc->cb) {
            m2a_cmdbuf_cs_advance(enc->cb, M2A_CS_SLOT_DRAW, enc->draw_cs_bo,
                                  enc->draw_cs_off, (uint64_t)ddw * 4ULL);
        } else {
            m2a_bo_sync_cache(enc->draw_cs_bo, enc->draw_cs_off,
                              (uint64_t)ddw * 4ULL, M2A_CACHE_CLEAN);
        }
    }

    if (enc->use_gmem) {

        bool can_skip = rp_can_skip_empty_bin(pass);
        bool has_load = rp_has_preserved_load(pass);
        bool scissor_cull = can_skip && enc->has_draw_scissor && !enc->scissor_union_full;
        uint32_t cov_tiles = scissor_cull ? count_scissor_covered_tiles(enc) : enc->gmem.nbins;
        bool allow_auto_bin = adreno_gen_ops_for_chip(chip)->caps.has_auto_hw_binning;
        bool activate_vsc = (enc->vsc_bo == NULL) && enc->want_vsc_draws &&
                            enc->gmem.hw_binning && enc->gmem.hw_binning_possible &&
                            enc->gmem.nbins > 1u && enc->gmem_draw_count > 0u &&
                            (pass->force_hw_binning ||
                             (allow_auto_bin && (!scissor_cull || cov_tiles > 1u) &&
                              ((can_skip && has_load && enc->gmem.nbins >= 4u) ||
                               (can_skip && enc->gmem.nbins >= 16u && enc->gmem_draw_count >= 1u) ||
                               (can_skip && enc->gmem.nbins >= 8u && enc->gmem_draw_count >= 2u) ||
                               (enc->gmem.nbins >= 8u && enc->gmem_draw_count >= 3u) ||
                               (enc->gmem.nbins >= 2u && enc->gmem_draw_count >= 12u))));
        if (activate_vsc) {
            uint64_t vsc_bytes = (uint64_t)A7XX_VSC_PRIM_STRM_PITCH * M2A_A750_NUM_VSC_PIPES +
                                 (uint64_t)A7XX_VSC_DRAW_STRM_PITCH * M2A_A750_NUM_VSC_PIPES +
                                 (uint64_t)M2A_A750_NUM_VSC_PIPES * 4ULL;
            struct m2a_queue *q = enc->cb ? m2a_cmdbuf_queue(enc->cb) : NULL;
            m2a_status_t vrc = q ? m2a_queue_acquire_vsc_bo(q, vsc_bytes, &enc->vsc_bo)
                                 : (enc->dev ? m2a_bo_alloc(enc->dev, vsc_bytes,
                                                            M2A_BO_GPU_READ_WRITE, true, &enc->vsc_bo)
                                             : M2A_ERR_INVALID_ARG);
            if (vrc == M2A_OK && enc->vsc_bo && enc->cb) {
                if (m2a_cmdbuf_attach_bo(enc->cb, enc->vsc_bo) != M2A_OK) {
                    m2a_bo_release(enc->vsc_bo);
                    enc->vsc_bo = NULL;
                }
            } else if (vrc != M2A_OK) {
                enc->vsc_bo = NULL;
            }
        }
    }

    local_stats.used_gmem = enc->use_gmem;
    local_stats.used_hw_binning = (enc->use_gmem && enc->vsc_bo != NULL &&
                                   enc->draw_cs_bo != NULL && m2a_cs_dwords(&enc->draw_cs) > 0u);
    local_stats.used_clear3d = enc->used_3d_clear;
    local_stats.demoted_sysmem = did_sysmem_replay;
    local_stats.final_nbins = enc->use_gmem ? enc->gmem.nbins : 0u;
    local_stats.fb_raw_barriers = enc->fb_raw_barriers;
    local_stats.fb_war_barriers = enc->fb_war_barriers;
    local_stats.fbfetch_mrt_mask = enc->fbfetch_mrt_mask;
    local_stats.tile_init_fbfetch_mask = enc->tile_init_fbfetch_mask;
    local_stats.gmem_overlap_active = enc->gmem_overlap_active;
    local_stats.gmem_ov_draws = enc->gmem_ov_draws;
    local_stats.gmem_nf_draws = enc->gmem_nf_draws;
    uint8_t clr_mask = 0u;
    for (uint32_t i = 0u; i < pass->color_count; i++) {
        if (color_attach_present(&pass->colors[i]) &&
            pass->colors[i].load_op == A7XX_LOAD_CLEAR) {
            clr_mask |= (uint8_t)(1u << i);
        }
    }
    local_stats.color_clear_mask = clr_mask;

    if (enc->use_gmem) {
        emit_gmem_render_tiles(enc, chip);
    } else if (m2a_cs_reserve(cs, 16u)) {
        if (!enc->cb) {
            a7xx_emit_skip_ib2_enable_global(cs, 0u);
        }
        if (pass->has_ds || !enc->cb) {
            a7xx_emit_event_write7(cs, M2A_VGT_LRZ_FLUSH, 0u, 0u, 0u);
        }
        a7xx_emit_disable_draw_states(cs);
        if (!enc->cb || pass->flush_after || pass->timestamp_bo != NULL) {
            a7xx_emit_wait_for_idle(cs);
            if (enc->flush_st) {
                enc->flush_st->gpu_busy_no_wfi = false;
            }
        } else if (enc->flush_st) {
            enc->flush_st->gpu_busy_no_wfi = true;
        }
    }

    /* Record deferred CCU/UCHE write hazards instead of flushing eagerly mid-CB. */
    if (enc->flush_st) {
        uint32_t wbits = enc->use_gmem ? M2A_INVAL_UCHE : (M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE);
        for (uint32_t i = 0u; i < pass->color_count; i++) {
            const struct a7xx_color_attachment *c = &pass->colors[i];
            if (c->resolve_bo) {
                m2a_flush_record_write(enc->flush_st, c->resolve_bo, wbits);
            }
            if (!c->memoryless && c->bo && c->store_op == A7XX_STORE_STORE) {
                m2a_flush_record_write(enc->flush_st, c->bo, wbits);
            }
        }
        if (pass->has_ds && !pass->ds.memoryless && pass->ds.bo) {
            enum a7xx_pixel_format dfmt = pass->ds.layout ? pass->ds.layout->format : pass->ds.format;
            const struct a7xx_format_hw_info *dfi = a7xx_get_format_info(dfmt);
            bool store_d = dfi->is_depth && (resolve_ds_depth_store_op(&pass->ds) == A7XX_STORE_STORE);
            bool store_s = dfi->is_stencil && (resolve_ds_stencil_store_op(&pass->ds) == A7XX_STORE_STORE);
            if (store_d || store_s) {
                uint32_t dbits = enc->use_gmem ? M2A_INVAL_UCHE : (M2A_FLUSH_CCU_DEPTH | M2A_INVAL_UCHE);
                m2a_flush_record_write(enc->flush_st, pass->ds.bo, dbits);
            }
        }
    }

    if (pass->flush_after) {
        a7xx_hw_emit_flush(cs, enc->flush_st,
                           M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |
                           M2A_FLUSH_UCHE | M2A_INVAL_CCU_COLOR |
                           M2A_INVAL_CCU_DEPTH | M2A_INVAL_UCHE |
                           M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE);
    }

    if (enc->cb && m2a_cs_reserve(cs, 4u)) {
        uint64_t prof_end_iova = m2a_cmdbuf_prof_rp_end(
            enc->cb,
            enc->use_gmem,
            enc->use_gmem ? enc->gmem.nbins : 0u,
            enc->gmem_draw_count,
            enc->flush_st ? enc->flush_st->emitted_flush_count : 0u);
        if (prof_end_iova != 0ULL) {
            a7xx_emit_prof_timestamp_no_wfi(cs, prof_end_iova);
        }
    } else if (enc->cb) {
        m2a_cmdbuf_prof_rp_cancel(enc->cb);
    }

    if (pass->timestamp_bo) {
        uint64_t ts_end_iova = pass->timestamp_bo->iova + pass->timestamp_offset + 8ULL;
        a7xx_emit_wait_for_idle(cs);
        a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, ts_end_iova);
        a7xx_emit_wait_mem_writes(cs);
        a7xx_emit_wait_for_idle(cs);
        if (enc->flush_st) {
            enc->flush_st->gpu_busy_no_wfi = false;
        }
    }

    enc->pass = orig_pass;

    if (out_stats) {
        *out_stats = local_stats;
    }

    m2a_status_t rc = M2A_OK;
    if (enc->owned_cs_bo) {
        uint32_t pdw = m2a_cs_dwords(cs);
        if (enc->cb && pdw > 0u) {
            m2a_cmdbuf_cs_advance(enc->cb, M2A_CS_SLOT_PRIMARY, enc->owned_cs_bo,
                                  enc->owned_cs_off, (uint64_t)pdw * 4ULL);
            rc = m2a_cmdbuf_add_ib_range(enc->cb, enc->owned_cs_bo, enc->owned_cs_off, pdw);
        } else if (pdw > 0u) {
            m2a_bo_sync_cache(enc->owned_cs_bo, enc->owned_cs_off,
                              (uint64_t)pdw * 4ULL, M2A_CACHE_CLEAN);
        }
    }
    release_encoder_bos(enc);

    if (!enc->cb || !m2a_cmdbuf_arena(enc->cb)) {
        free(enc);
    }
    return rc;
}

m2a_status_t a7xx_render_pass_end(struct a7xx_render_encoder *enc) {
    return a7xx_render_pass_end_with_stats(enc, NULL);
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
    uint64_t cs_off = 0ULL;
    uint64_t cs_cap = 0ULL;
    m2a_status_t rc = m2a_cmdbuf_cs_acquire(cb, M2A_CS_SLOT_PRIMARY, 256ULL,
                                            &cs_bo, &cs_off, &cs_cap);
    if (rc != M2A_OK) {
        return rc;
    }
    struct m2a_cs cs;
    rc = m2a_cs_init_slice(&cs, cs_bo, cs_off, cs_cap);
    if (rc != M2A_OK) {
        m2a_bo_release(cs_bo);
        return rc;
    }
    a7xx_hw_emit_flush(&cs, st, mask);
    uint32_t dwords = m2a_cs_dwords(&cs);
    if (dwords > 0u) {
        m2a_cmdbuf_cs_advance(cb, M2A_CS_SLOT_PRIMARY, cs_bo, cs_off, (uint64_t)dwords * 4ULL);
        rc = m2a_cmdbuf_add_ib_range(cb, cs_bo, cs_off, dwords);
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

void a7xx_emit_prof_timestamp_no_wfi(struct m2a_cs *cs, uint64_t dst_iova) {
    if (!cs || dst_iova == 0ULL) {
        return;
    }
    a7xx_emit_reg_to_mem(cs, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER, 2u, true, dst_iova);
}

void a7xx_prof_emit_cb_start(struct m2a_cmdbuf *cb) {
    if (!cb || !m2a_cmdbuf_prof_is_enabled(cb) || m2a_cmdbuf_prof_is_started(cb)) {
        return;
    }
    uint64_t start_iova = m2a_cmdbuf_prof_ensure_started(cb);
    if (start_iova == 0ULL) {
        return;
    }
    uint32_t end_dw[4] = { 0u, 0u, 0u, 0u };
    struct m2a_cs ecs;
    if (m2a_cs_init_external(&ecs, end_dw, 4u) == M2A_OK) {
        struct m2a_device *dev = m2a_cmdbuf_device(cb);
        const struct m2a_chip_info *chip = dev ? m2a_device_chip_info(dev) : NULL;
        adreno_cs_bind_chip(&ecs, chip);
        a7xx_emit_prof_timestamp_no_wfi(&ecs, start_iova + 8ULL);
        if (m2a_cs_dwords(&ecs) == 4u) {
            m2a_cmdbuf_prof_set_end_dwords(cb, end_dw);
        }
    }
    struct m2a_bo *cs_bo = NULL;
    uint64_t cs_off = 0ULL;
    uint64_t cs_cap = 0ULL;
    if (m2a_cmdbuf_cs_acquire(cb, M2A_CS_SLOT_PRIMARY, 16ULL,
                              &cs_bo, &cs_off, &cs_cap) == M2A_OK &&
        cs_bo) {
        struct m2a_cs pcs;
        if (m2a_cs_init_slice(&pcs, cs_bo, cs_off, cs_cap) == M2A_OK) {
            a7xx_emit_prof_timestamp_no_wfi(&pcs, start_iova);
            uint32_t pdw = m2a_cs_dwords(&pcs);
            if (pdw > 0u) {
                m2a_cmdbuf_cs_advance(cb, M2A_CS_SLOT_PRIMARY, cs_bo, cs_off,
                                      (uint64_t)pdw * 4ULL);
                (void)m2a_cmdbuf_add_ib_range(cb, cs_bo, cs_off, pdw);
            }
        }
        m2a_bo_release(cs_bo);
    }
}
