#include "hw/adreno/adreno_pipeline.h"
#include "m2a/m2a_compiler.h"

#include <math.h>
#include <string.h>

static void init_blob_cs(struct m2a_cs *cs, uint32_t *buf, uint32_t capacity_dwords) {
    (void)m2a_cs_init_external(cs, buf, capacity_dwords);
}

static uint32_t f32_to_u32(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

m2a_status_t a7xx_cs_emit_blob(struct m2a_cs *cs, const uint32_t *blob, uint32_t dwords) {
    if (dwords == 0u) {
        return M2A_OK;
    }
    if (!cs || !blob) {
        return M2A_ERR_INVALID_ARG;
    }
    return adreno_cs_gen(cs)->emit_cso_blob(cs, blob, dwords);
}

uint32_t adreno_translate_cso_blob(const struct m2a_chip_info *chip,
                                   const uint32_t *in_words, uint32_t in_dwords,
                                   uint32_t *out_words, uint32_t out_cap_dwords) {
    if (!in_words || in_dwords == 0u || !out_words || out_cap_dwords == 0u) {
        return 0u;
    }
    struct m2a_cs tcs;
    if (m2a_cs_init_external(&tcs, out_words, out_cap_dwords) != M2A_OK) {
        return 0u;
    }
    adreno_cs_bind_chip(&tcs, chip);
    if (a7xx_cs_emit_blob(&tcs, in_words, in_dwords) != M2A_OK) {
        return 0u;
    }
    return m2a_cs_dwords(&tcs);
}

static m2a_status_t emit_blob(struct m2a_cs *cs, const uint32_t *blob, uint32_t dwords) {
    return a7xx_cs_emit_blob(cs, blob, dwords);
}

static uint32_t calc_guardband_3_6(float offset, float scale) {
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

static uint32_t encode_line_half_width(float line_width) {
    float hw = (line_width > 0.0f ? line_width : 1.0f) * 0.5f;
    int32_t fixed = (int32_t)(hw * 4.0f);
    if (fixed < 0) {
        fixed = 0;
    }
    return (uint32_t)fixed & 0xffu;
}

m2a_status_t a7xx_rasterizer_cso_bake(struct a7xx_rasterizer_cso *out,
                                      const struct a7xx_rasterizer_desc *desc) {
    if (!out || !desc) {
        return M2A_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->depth_clamp_enable = desc->depth_clamp_enable;

    struct m2a_cs cs;
    init_blob_cs(&cs, out->pm4_blob, (uint32_t)(sizeof(out->pm4_blob) / sizeof(out->pm4_blob[0])));

    bool cull_front = (desc->cull_mode == A7XX_CULL_FRONT ||
                       desc->cull_mode == A7XX_CULL_FRONT_AND_BACK);
    bool cull_back  = (desc->cull_mode == A7XX_CULL_BACK ||
                       desc->cull_mode == A7XX_CULL_FRONT_AND_BACK);

    uint32_t su_cntl = (cull_front ? (1u << 0) : 0u) |
                       (cull_back ? (1u << 1) : 0u) |
                       (desc->front_cw ? (1u << 2) : 0u) |
                       (encode_line_half_width(desc->line_width) << 3) |
                       (desc->depth_bias_enable ? (1u << 11) : 0u) |
                       (1u << 13); /* RECTANGULAR line mode */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_SU_CNTL, su_cntl);

    bool z_clip = desc->depth_clip_enable;
    uint32_t cl_cntl = (!z_clip ? (1u << 1) : 0u) |
                       (!z_clip ? (1u << 2) : 0u) |
                       (1u << 5) | /* z_clamp_enable always on A7xx for [0,1] clamp */
                       (1u << 6) | /* zero_gb_scale_z = 1 ([0, 1] depth clip) */
                       (1u << 7);  /* vp_clip_code_ignore */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_CL_CNTL, cl_cntl);

    uint32_t poly_mode = (uint32_t)desc->polygon_mode & 0x3u;
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_POLYGON_MODE, poly_mode);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_PC_POLYGON_MODE, poly_mode);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_POLYGON_MODE2, poly_mode);

    uint32_t raster_cntl = desc->raster_discard ? (1u << 2) : 0u;
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_PC_RASTER_CNTL, raster_cntl);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_PC_RASTER_CNTL_V2, raster_cntl);

    /* RB_RENDER_CNTL: raster_mode=TYPE_TILED (0<<8), raster_direction=LR_TB (0<<9). */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_RENDER_CNTL, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_SU_RENDER_CNTL, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_PC_DGEN_SU_CONSERVATIVE_RAS_CNTL, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_SU_CONSERVATIVE_RAS_CNTL, 0u);

    /* Point size range: min = 1/16, max = 4092.0 */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_SU_POINT_MINMAX, (1u << 0) | (0xfffu << 16));
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_SU_POINT_SIZE, 0x0010u);

    out->pm4_dwords = m2a_cs_dwords(&cs);
    return out->pm4_dwords > 0u ? M2A_OK : M2A_ERR_NO_MEM;
}

static bool is_dual_src_factor(enum a7xx_blend_factor f) {
    return (f >= A7XX_FACTOR_SRC1_COLOR && f <= A7XX_FACTOR_ONE_MINUS_SRC1_ALPHA);
}

m2a_status_t a7xx_blend_cso_bake(struct a7xx_blend_cso *out,
                                 const struct a7xx_blend_desc *desc) {
    if (!out || !desc || desc->mrt_count > M2A_A7XX_MAX_MRTS) {
        return M2A_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->mrt_count = desc->mrt_count;
    out->alpha_to_coverage = desc->alpha_to_coverage;

    struct m2a_cs cs;
    init_blob_cs(&cs, out->pm4_blob, (uint32_t)(sizeof(out->pm4_blob) / sizeof(out->pm4_blob[0])));

    uint32_t num_rts = desc->alpha_to_coverage && desc->mrt_count == 0u ? 1u : desc->mrt_count;
    uint32_t enable_mask = 0u;
    bool dual_src = false;
    for (uint32_t i = 0u; i < desc->mrt_count; i++) {
        const struct a7xx_blend_attachment_desc *att = &desc->attachments[i];
        if (att->blend_enable) {
            enable_mask |= (1u << i);
        }
        if (is_dual_src_factor(att->src_color) || is_dual_src_factor(att->dst_color) ||
            is_dual_src_factor(att->src_alpha) || is_dual_src_factor(att->dst_alpha)) {
            dual_src = true;
        }
    }

    uint32_t sample_mask = desc->sample_mask ? (desc->sample_mask & 0xffffu) : 0xffffu;

    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_FS_OUTPUT_CNTL1, num_rts & 0xfu);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_FS_OUTPUT_CNTL1, num_rts & 0xfu);

    uint32_t sp_blend = (enable_mask & 0xffu) |
                        (1u << 8) |
                        (dual_src ? (1u << 9) : 0u) |
                        (desc->alpha_to_coverage ? (1u << 10) : 0u) |
                        (desc->alpha_to_one ? (1u << 11) : 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_BLEND_CNTL, sp_blend);

    uint32_t rb_blend = (enable_mask & 0xffu) |
                        (1u << 8) | /* independent_blend */
                        (dual_src ? (1u << 9) : 0u) |
                        (desc->alpha_to_coverage ? (1u << 10) : 0u) |
                        (desc->alpha_to_one ? (1u << 11) : 0u) |
                        (sample_mask << 16);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_BLEND_CNTL, rb_blend);

    m2a_cs_pkt4(&cs, M2A_REG_A7XX_RB_BLEND_RED_F32, 4u);
    for (uint32_t i = 0u; i < 4u; i++) {
        m2a_cs_emit(&cs, f32_to_u32(desc->blend_constants[i]));
    }

    uint8_t active_write_mask = 0u;
    for (uint32_t i = 0u; i < num_rts; i++) {
        if (i < desc->mrt_count) {
            const struct a7xx_blend_attachment_desc *att = &desc->attachments[i];
            uint32_t wmask = att->write_mask_none
                                 ? 0u
                                 : (att->write_mask ? (att->write_mask & 0xfu) : 0xfu);
            if (wmask != 0u) {
                active_write_mask |= (uint8_t)(1u << i);
            }
            uint32_t mrt_ctrl = (att->blend_enable ? 3u : 0u) |
                                (12u << 3) | /* ROP_COPY = 12 */
                                (wmask << 7);
            uint32_t blend_ctrl = (((uint32_t)att->src_color & 0x1fu) << 0) |
                                  (((uint32_t)att->color_op & 0x7u) << 5) |
                                  (((uint32_t)att->dst_color & 0x1fu) << 8) |
                                  (((uint32_t)att->src_alpha & 0x1fu) << 16) |
                                  (((uint32_t)att->alpha_op & 0x7u) << 21) |
                                  (((uint32_t)att->dst_alpha & 0x1fu) << 24);
            m2a_cs_pkt4(&cs, M2A_REG_A7XX_RB_MRT(i), 2u);
            m2a_cs_emit(&cs, mrt_ctrl);
            m2a_cs_emit(&cs, blend_ctrl);
        } else {
            m2a_cs_pkt4(&cs, M2A_REG_A7XX_RB_MRT(i), 2u);
            m2a_cs_emit(&cs, 0u);
            m2a_cs_emit(&cs, 0u);
        }
    }

    out->active_write_mask = active_write_mask;
    out->pm4_dwords = m2a_cs_dwords(&cs);
    return out->pm4_dwords > 0u ? M2A_OK : M2A_ERR_NO_MEM;
}

m2a_status_t a7xx_depth_stencil_cso_bake(struct a7xx_depth_stencil_cso *out,
                                         const struct a7xx_depth_stencil_desc *desc) {
    if (!out || !desc) {
        return M2A_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->depth_test_enable = desc->has_depth && desc->depth_test_enable;
    out->depth_write_enable = out->depth_test_enable && desc->depth_write_enable &&
                              (desc->depth_compare_op != A7XX_CMP_NEVER);
    bool st_en = desc->has_stencil && desc->stencil_test_enable;
    bool front_st_op = (desc->front.fail_op != A7XX_STENCIL_KEEP) ||
                       (desc->front.pass_op != A7XX_STENCIL_KEEP) ||
                       (desc->front.depth_fail_op != A7XX_STENCIL_KEEP);
    bool back_st_op = (desc->back.fail_op != A7XX_STENCIL_KEEP) ||
                      (desc->back.pass_op != A7XX_STENCIL_KEEP) ||
                      (desc->back.depth_fail_op != A7XX_STENCIL_KEEP);
    out->stencil_write_enable = st_en && ((front_st_op && desc->front.write_mask != 0u) ||
                                          (back_st_op && desc->back.write_mask != 0u));
    out->late_z = desc->late_z;

    struct m2a_cs cs;
    init_blob_cs(&cs, out->pm4_blob, (uint32_t)(sizeof(out->pm4_blob) / sizeof(out->pm4_blob[0])));

    uint32_t z_mode = desc->late_z ? 1u : 0u; /* A6XX_EARLY_Z = 0, A6XX_LATE_Z = 1 */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, z_mode);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_SU_DEPTH_PLANE_CNTL, z_mode);

    uint32_t depth_cntl = 0u;
    uint32_t su_depth = 0u;
    if (desc->has_depth) {
        bool z_test = desc->depth_test_enable;
        bool z_write = z_test && desc->depth_write_enable;
        bool z_read = z_test || desc->depth_bounds_enable;
        depth_cntl = (z_test ? (1u << 0) : 0u) |
                     (z_write ? (1u << 1) : 0u) |
                     (((uint32_t)desc->depth_compare_op & 0x7u) << 2) |
                     (1u << 5) | /* z_clamp_enable on A7xx */
                     (z_read ? (1u << 6) : 0u) |
                     (desc->depth_bounds_enable ? (1u << 7) : 0u);
        su_depth = z_test ? 1u : 0u;
    }
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_DEPTH_CNTL, depth_cntl);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_SU_DEPTH_CNTL, su_depth);

    uint32_t stencil_cntl = (st_en ? 0x7u : 0u) |
                            (((uint32_t)desc->front.compare_op & 0x7u) << 8) |
                            (((uint32_t)desc->front.fail_op & 0x7u) << 11) |
                            (((uint32_t)desc->front.pass_op & 0x7u) << 14) |
                            (((uint32_t)desc->front.depth_fail_op & 0x7u) << 17) |
                            (((uint32_t)desc->back.compare_op & 0x7u) << 20) |
                            (((uint32_t)desc->back.fail_op & 0x7u) << 23) |
                            (((uint32_t)desc->back.pass_op & 0x7u) << 26) |
                            (((uint32_t)desc->back.depth_fail_op & 0x7u) << 29);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_STENCIL_CONTROL, stencil_cntl);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_SU_STENCIL_CNTL, st_en ? 1u : 0u);

    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_STENCILREF,
                       (uint32_t)desc->front.reference | ((uint32_t)desc->back.reference << 8));
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_STENCILMASK,
                       (uint32_t)desc->front.compare_mask | ((uint32_t)desc->back.compare_mask << 8));
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_STENCILWRMASK,
                       (uint32_t)desc->front.write_mask | ((uint32_t)desc->back.write_mask << 8));

    m2a_cs_pkt4(&cs, M2A_REG_A7XX_RB_Z_BOUNDS_MIN, 2u);
    m2a_cs_emit(&cs, f32_to_u32(desc->depth_bounds_min));
    m2a_cs_emit(&cs, f32_to_u32(desc->depth_bounds_max));

    out->pm4_dwords = m2a_cs_dwords(&cs);
    return out->pm4_dwords > 0u ? M2A_OK : M2A_ERR_NO_MEM;
}

m2a_status_t a7xx_viewport_scissor_cso_bake(struct a7xx_viewport_scissor_cso *out,
                                            const struct a7xx_viewport_scissor_desc *desc) {
    if (!out || !desc || desc->viewport_count == 0u ||
        desc->viewport_count > M2A_A7XX_MAX_VIEWPORTS) {
        return M2A_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->viewport_count = desc->viewport_count;

    struct m2a_cs cs;
    init_blob_cs(&cs, out->pm4_blob, (uint32_t)(sizeof(out->pm4_blob) / sizeof(out->pm4_blob[0])));

    uint32_t gb_w = 511u;
    uint32_t gb_h = 511u;

    m2a_cs_pkt4(&cs, M2A_REG_A7XX_GRAS_CL_VPORT(0), desc->viewport_count * 6u);
    for (uint32_t i = 0u; i < desc->viewport_count; i++) {
        const struct a7xx_viewport *vp = &desc->viewports[i];
        float sx = vp->width * 0.5f;
        float sy = vp->height * 0.5f;
        float sz = desc->negative_one_to_one_z
                       ? 0.5f * (vp->max_depth - vp->min_depth)
                       : (vp->max_depth - vp->min_depth);
        float ox = vp->x + sx;
        float oy = vp->y + sy;
        float oz = desc->negative_one_to_one_z
                       ? 0.5f * (vp->min_depth + vp->max_depth)
                       : vp->min_depth;
        m2a_cs_emit(&cs, f32_to_u32(ox));
        m2a_cs_emit(&cs, f32_to_u32(sx));
        m2a_cs_emit(&cs, f32_to_u32(oy));
        m2a_cs_emit(&cs, f32_to_u32(sy));
        m2a_cs_emit(&cs, f32_to_u32(oz));
        m2a_cs_emit(&cs, f32_to_u32(sz));

        uint32_t gw = calc_guardband_3_6(ox, sx);
        uint32_t gh = calc_guardband_3_6(oy, sy);
        if (gw < gb_w) {
            gb_w = gw;
        }
        if (gh < gb_h) {
            gb_h = gh;
        }
    }

    m2a_cs_pkt4(&cs, M2A_REG_A7XX_GRAS_SC_VIEWPORT_SCISSOR(0), desc->viewport_count * 2u);
    for (uint32_t i = 0u; i < desc->viewport_count; i++) {
        const struct a7xx_viewport *vp = &desc->viewports[i];
        float x_lo = (vp->width >= 0.0f) ? vp->x : (vp->x + vp->width);
        float x_hi = (vp->width >= 0.0f) ? (vp->x + vp->width) : vp->x;
        float y_lo = (vp->height >= 0.0f) ? vp->y : (vp->y + vp->height);
        float y_hi = (vp->height >= 0.0f) ? (vp->y + vp->height) : vp->y;
        int32_t min_x = (int32_t)floorf(x_lo);
        int32_t max_x = (int32_t)ceilf(x_hi);
        int32_t min_y = (int32_t)floorf(y_lo);
        int32_t max_y = (int32_t)ceilf(y_hi);
        if (min_x < 0) {
            min_x = 0;
        }
        if (min_y < 0) {
            min_y = 0;
        }
        if (max_x <= min_x) {
            max_x = min_x + 1;
        }
        if (max_y <= min_y) {
            max_y = min_y + 1;
        }
        m2a_cs_emit(&cs, ((uint32_t)min_x & 0x7fffu) | (((uint32_t)min_y & 0x7fffu) << 16));
        m2a_cs_emit(&cs, ((uint32_t)(max_x - 1) & 0x7fffu) |
                             (((uint32_t)(max_y - 1) & 0x7fffu) << 16));
    }

    bool zero_one = !desc->depth_clamp_enable;
    m2a_cs_pkt4(&cs, M2A_REG_A7XX_GRAS_CL_Z_CLAMP(0), desc->viewport_count * 2u);
    for (uint32_t i = 0u; i < desc->viewport_count; i++) {
        const struct a7xx_viewport *vp = &desc->viewports[i];
        float zmin = zero_one ? 0.0f : fminf(vp->min_depth, vp->max_depth);
        float zmax = zero_one ? 1.0f : fmaxf(vp->min_depth, vp->max_depth);
        m2a_cs_emit(&cs, f32_to_u32(zmin));
        m2a_cs_emit(&cs, f32_to_u32(zmax));
    }

    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_GRAS_CL_GUARDBAND_CLIP_ADJ,
                       (gb_w & 0x1ffu) | ((gb_h & 0x1ffu) << 10));

    float rzmin = zero_one ? 0.0f : fminf(desc->viewports[0].min_depth, desc->viewports[0].max_depth);
    float rzmax = zero_one ? 1.0f : fmaxf(desc->viewports[0].min_depth, desc->viewports[0].max_depth);
    m2a_cs_pkt4(&cs, M2A_REG_A7XX_RB_Z_CLAMP_MIN, 2u);
    m2a_cs_emit(&cs, f32_to_u32(rzmin));
    m2a_cs_emit(&cs, f32_to_u32(rzmax));

    m2a_cs_pkt4(&cs, M2A_REG_A7XX_GRAS_SC_SCREEN_SCISSOR(0), desc->viewport_count * 2u);
    for (uint32_t i = 0u; i < desc->viewport_count; i++) {
        const struct a7xx_scissor *sc = &desc->scissors[i];
        uint32_t min_x = sc->x;
        uint32_t min_y = sc->y;
        uint32_t max_x = sc->width ? (min_x + sc->width - 1u) : 0u;
        uint32_t max_y = sc->height ? (min_y + sc->height - 1u) : 0u;
        if (!sc->width || !sc->height) {
            min_x = 1u;
            min_y = 1u;
            max_x = 0u;
            max_y = 0u;
        } else {
            uint64_t end_x64 = (uint64_t)sc->x + (uint64_t)sc->width;
            uint64_t end_y64 = (uint64_t)sc->y + (uint64_t)sc->height;
            uint32_t ex = (end_x64 > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)end_x64;
            uint32_t ey = (end_y64 > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)end_y64;
            if (!out->scissor_valid) {
                out->scissor_min_x = sc->x;
                out->scissor_min_y = sc->y;
                out->scissor_max_x = ex;
                out->scissor_max_y = ey;
                out->scissor_valid = true;
            } else {
                if (sc->x < out->scissor_min_x) out->scissor_min_x = sc->x;
                if (sc->y < out->scissor_min_y) out->scissor_min_y = sc->y;
                if (ex > out->scissor_max_x) out->scissor_max_x = ex;
                if (ey > out->scissor_max_y) out->scissor_max_y = ey;
            }
        }
        m2a_cs_emit(&cs, (min_x & 0x7fffu) | ((min_y & 0x7fffu) << 16));
        m2a_cs_emit(&cs, (max_x & 0x7fffu) | ((max_y & 0x7fffu) << 16));
    }

    out->pm4_dwords = m2a_cs_dwords(&cs);
    return out->pm4_dwords > 0u ? M2A_OK : M2A_ERR_NO_MEM;
}

m2a_status_t a7xx_vertex_input_cso_bake(struct a7xx_vertex_input_cso *out,
                                        const struct a7xx_vertex_input_desc *desc) {
    if (!out || !desc || desc->binding_count > M2A_A7XX_MAX_VERTEX_ATTRS ||
        desc->attrib_count > M2A_A7XX_MAX_VERTEX_ATTRS) {
        return M2A_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->binding_count = desc->binding_count;
    for (uint32_t i = 0u; i < desc->binding_count; i++) {
        out->binding_strides[i] = desc->bindings[i].stride;
    }

    uint32_t max_loc = 0u;
    int32_t attr_map[M2A_A7XX_MAX_VERTEX_ATTRS];
    for (uint32_t i = 0u; i < M2A_A7XX_MAX_VERTEX_ATTRS; i++) {
        attr_map[i] = -1;
    }
    for (uint32_t i = 0u; i < desc->attrib_count; i++) {
        uint32_t loc = desc->attribs[i].location;
        if (loc >= M2A_A7XX_MAX_VERTEX_ATTRS || desc->attribs[i].binding >= desc->binding_count) {
            return M2A_ERR_INVALID_ARG;
        }
        attr_map[loc] = (int32_t)i;
        if (loc + 1u > max_loc) {
            max_loc = loc + 1u;
        }
    }
    out->attrib_count = max_loc;

    struct m2a_cs cs;
    init_blob_cs(&cs, out->pm4_blob, (uint32_t)(sizeof(out->pm4_blob) / sizeof(out->pm4_blob[0])));

    /* Always emit all 16 VFD_DECODE slots so unused decoders from prior draws are cleared. */
    m2a_cs_pkt4(&cs, M2A_REG_A7XX_VFD_DECODE(0), M2A_A7XX_MAX_VERTEX_ATTRS * 2u);
    for (uint32_t loc = 0u; loc < M2A_A7XX_MAX_VERTEX_ATTRS; loc++) {
        if (attr_map[loc] >= 0) {
            const struct a7xx_vertex_attrib_desc *at = &desc->attribs[attr_map[loc]];
            const struct a7xx_vertex_binding_desc *bd = &desc->bindings[at->binding];
            const struct a7xx_format_hw_info *fi = a7xx_get_format_info(at->format);
            bool is_float = (!fi->is_int && !fi->is_uint);
            uint32_t instr = (at->binding & 0x1fu) |
                             ((at->offset & 0xfffu) << 5) |
                             (bd->instanced ? (1u << 17) : 0u) |
                             (((uint32_t)fi->vtx_fmt & 0xffu) << 20) |
                             (((uint32_t)fi->swap & 0x3u) << 28) |
                             (1u << 30) |
                             (is_float ? (1u << 31) : 0u);
            m2a_cs_emit(&cs, instr);
            m2a_cs_emit(&cs, bd->instanced ? (bd->step_rate ? bd->step_rate : 1u) : 0u);
        } else {
            m2a_cs_emit(&cs, 0u);
            m2a_cs_emit(&cs, 0u);
        }
    }

    out->pm4_dwords = m2a_cs_dwords(&cs);
    return out->pm4_dwords > 0u ? M2A_OK : M2A_ERR_NO_MEM;
}

static void emit_stage_immediates(struct m2a_cs *cs, uint32_t opcode,
                                  enum m2a_a7xx_state_block sb,
                                  uint32_t dst_vec4, const uint32_t *dw, uint32_t count) {
    if (!dw || count == 0u) {
        return;
    }
    uint32_t padded[M2A_A7XX_MAX_IMMEDIATES];
    memset(padded, 0, sizeof(padded));
    uint32_t n = count > M2A_A7XX_MAX_IMMEDIATES ? M2A_A7XX_MAX_IMMEDIATES : count;
    memcpy(padded, dw, (size_t)n * sizeof(uint32_t));
    uint32_t units = (n + 3u) / 4u;
    a7xx_emit_load_state6_direct(cs, opcode, dst_vec4, M2A_A7XX_ST_CONSTANTS, sb,
                                 units, padded, units * 4u);
}

static void emit_stage_ubo_desc(struct m2a_cs *cs, uint32_t opcode,
                                enum m2a_a7xx_state_block sb,
                                uint32_t ubo_slot, uint64_t iova, uint64_t size_bytes) {
    if (iova == 0ULL || size_bytes == 0ULL) {
        return;
    }
    uint32_t desc[16];
    a7xx_pack_ubo_desc64(desc, iova, size_bytes);
    a7xx_emit_load_state6_direct(cs, opcode, ubo_slot, M2A_A7XX_ST_UBO, sb, 1u, desc, 2u);
}

static void emit_stage_obj_and_pvt(struct m2a_cs *cs, uint32_t first_exec_reg, uint32_t hw_stk_reg,
                                   uint64_t shader_iova, uint32_t pvtmem_bytes,
                                   bool pvtmem_per_wave, const struct m2a_bo *pvt_bo,
                                   uint32_t per_fiber, uint32_t per_sp) {
    bool has_pvt = (pvtmem_bytes > 0u && pvt_bo != NULL);
    uint32_t param = has_pvt ? ((per_fiber >> 9) & 0xffu) : 0u;
    uint32_t per_wave = (has_pvt && pvtmem_per_wave) ? (1u << 31) : 0u;
    uint32_t sz_reg = has_pvt ? (((per_sp >> 12) & 0x3ffffu) | per_wave) : 0u;
    uint32_t hw_stk = has_pvt ? ((per_sp >> 11) & 0x7ffffu) : 0u;
    m2a_cs_pkt4(cs, first_exec_reg, 7u);
    m2a_cs_emit(cs, 0u);
    m2a_cs_emit64(cs, shader_iova);
    m2a_cs_emit(cs, param);
    m2a_cs_emit64(cs, has_pvt ? pvt_bo->iova : 0ULL);
    m2a_cs_emit(cs, sz_reg);
    m2a_cs_write_reg32(cs, hw_stk_reg, hw_stk);
}

static uint32_t find_vs_output_regid(const struct a7xx_vs_desc *vs, uint8_t slot,
                                     uint8_t *out_mask) {
    for (uint32_t i = 0u; i < vs->output_count; i++) {
        if (vs->outputs[i].slot == slot) {
            if (out_mask) {
                *out_mask = vs->outputs[i].compmask;
            }
            return vs->outputs[i].regid;
        }
    }
    if (out_mask) {
        *out_mask = 0u;
    }
    return M2A_A7XX_REG_INVALID;
}

static void emit_vs_and_vfd(struct m2a_cs *cs, const struct a7xx_vs_desc *vs) {
    uint64_t vs_iova = vs->shader_bo->iova + vs->shader_offset;
    uint32_t instrlen = (vs->shader_bytes + 127u) / 128u;
    if (instrlen == 0u) {
        instrlen = 1u;
    }

    uint32_t non_bindless_samp =
        (vs->uses_bindless_tex || vs->uses_bindless_samp) ? 0u : vs->num_samp;
    uint32_t vs_cfg = (1u << 8) | /* enabled */
                      (vs->uses_bindless_tex ? (1u << 0) : 0u) |
                      (vs->uses_bindless_samp ? (1u << 1) : 0u) |
                      (vs->uses_bindless_ibo ? (1u << 2) : 0u) |
                      (vs->uses_bindless_ubo ? (1u << 3) : 0u) |
                      ((non_bindless_samp & 0xffu) << 9) |
                      ((non_bindless_samp & 0x1fu) << 17);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_VS_CONFIG, vs_cfg);

    uint32_t vs_cntl = (((vs->constlen_vec4 + 3u) >> 2) & 0xffu) | (1u << 8);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_VS_CNTL, vs_cntl);

    uint32_t vs_ctrl0 = ((vs->half_regs & 0x3fu) << 1) |
                        ((vs->full_regs & 0x3fu) << 7) |
                        ((vs->branchstack & 0x3fu) << 14) |
                        (vs->merged_regs ? (1u << 20) : 0u) |
                        (vs->early_preamble ? (1u << 21) : 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_VS_CTRL_REG0, vs_ctrl0);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_VS_INSTRLEN, instrlen);

    emit_stage_obj_and_pvt(cs, M2A_REG_A7XX_SP_VS_OBJ_FIRST_EXEC_OFFSET,
                           M2A_REG_A7XX_SP_VS_PVT_MEM_HW_STACK_OFFSET,
                           vs_iova, vs->pvtmem_bytes, vs->pvtmem_per_wave,
                           vs->pvtmem_bo, vs->pvtmem_per_fiber, vs->pvtmem_per_sp);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_VS_VGPR_CONFIG, 0u);

    emit_stage_immediates(cs, M2A_CP_LOAD_STATE6_GEOM, M2A_A7XX_SB_VS_SHADER,
                          vs->immediates_dst_vec4, vs->immediates, vs->immediate_dwords);
    if (vs->has_consts_ubo && vs->constant_data_size > 0u) {
        emit_stage_ubo_desc(cs, M2A_CP_LOAD_STATE6_GEOM, M2A_A7XX_SB_VS_SHADER,
                            vs->consts_ubo_slot, vs_iova + vs->constant_data_offset,
                            vs->constant_data_size);
    }
    if (vs->has_driver_params_ubo && vs->driver_params_bo && vs->driver_params_ubo_size > 0u) {
        emit_stage_ubo_desc(cs, M2A_CP_LOAD_STATE6_GEOM, M2A_A7XX_SB_VS_SHADER,
                            vs->driver_params_ubo_slot, vs->driver_params_bo->iova, 64ULL);
    } else if (vs->num_driver_params > 0u && vs->constlen_vec4 > vs->driver_params_dst_vec4) {
        uint32_t dp_dw[4] = { 0u, 0u, 0u, 0u };
        a7xx_emit_load_state6_direct(cs, M2A_CP_LOAD_STATE6_GEOM, vs->driver_params_dst_vec4,
                                     M2A_A7XX_ST_CONSTANTS, M2A_A7XX_SB_VS_SHADER,
                                     1u, dp_dw, 4u);
    }

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_MULTIVIEW_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_MULTIVIEW_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_MULTIVIEW_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_MULTIVIEW_MASK, 0u);

    uint32_t attr_cnt = 0u;
    int32_t attr_idx[M2A_A7XX_MAX_VERTEX_ATTRS];
    for (uint32_t i = 0u; i < M2A_A7XX_MAX_VERTEX_ATTRS; i++) {
        attr_idx[i] = -1;
    }
    for (uint32_t i = 0u; i < vs->input_count; i++) {
        uint8_t loc = vs->inputs[i].location;
        if (loc < M2A_A7XX_MAX_VERTEX_ATTRS && vs->inputs[i].regid != M2A_A7XX_REG_INVALID) {
            attr_idx[loc] = (int32_t)i;
            if ((uint32_t)loc + 1u > attr_cnt) {
                attr_cnt = (uint32_t)loc + 1u;
            }
        }
    }

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_CONTROL_0,
                       (attr_cnt & 0x3fu) | ((attr_cnt & 0x3fu) << 8));
    m2a_cs_pkt4(cs, M2A_REG_A7XX_VFD_DEST_CNTL(0), M2A_A7XX_MAX_VERTEX_ATTRS);
    for (uint32_t i = 0u; i < M2A_A7XX_MAX_VERTEX_ATTRS; i++) {
        if (attr_idx[i] >= 0) {
            const struct a7xx_vs_input_meta *in = &vs->inputs[attr_idx[i]];
            m2a_cs_emit(cs, (in->compmask & 0xfu) | (((uint32_t)in->regid & 0xffu) << 4));
        } else {
            m2a_cs_emit(cs, (M2A_A7XX_REG_INVALID << 4));
        }
    }

    uint32_t vtx_reg = vs->vertexid_regid;
    uint32_t inst_reg = vs->instanceid_regid;
    uint32_t vfd_ctl1 = (vtx_reg & 0xffu) |
                        ((inst_reg & 0xffu) << 8) |
                        (M2A_A7XX_REG_INVALID << 16) |
                        (M2A_A7XX_REG_INVALID << 24);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_CONTROL_1, vfd_ctl1);
    /* Turnip tu6_emit_hs/ds/gs: unused tess/GS sysval regids must be INVALID (0xfc), not 0 (r0.x). */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_CONTROL_2,
                       M2A_A7XX_REG_INVALID | (M2A_A7XX_REG_INVALID << 8));
    m2a_cs_pkt4(cs, M2A_REG_A7XX_VFD_CONTROL_3, 3u);
    m2a_cs_emit(cs, M2A_A7XX_REG_INVALID |
                        (M2A_A7XX_REG_INVALID << 8) |
                        (M2A_A7XX_REG_INVALID << 16) |
                        (M2A_A7XX_REG_INVALID << 24));
    m2a_cs_emit(cs, M2A_A7XX_REG_INVALID);
    m2a_cs_emit(cs, M2A_A7XX_REG_INVALID | (M2A_A7XX_REG_INVALID << 8));
}

static void emit_vpc_linkage(struct m2a_cs *cs, const struct a7xx_vs_desc *vs,
                             const struct a7xx_fs_desc *fs) {
    struct link_var {
        uint8_t regid;
        uint8_t compmask;
        uint8_t loc;
    } vars[32];
    uint32_t cnt = 0u;
    uint32_t max_loc = 0u;

    /* Map FS varying inputs first at their ir3-assigned inloc positions. */
    uint32_t interp_modes[8] = {0};
    uint32_t ps_repl_modes[8] = {0};
    uint32_t interp_regs = 0u;

    for (uint32_t i = 0u; i < fs->input_count && cnt < 30u; i++) {
        const struct a7xx_fs_input_meta *fin = &fs->inputs[i];
        if (fin->slot == A7XX_VAR_POS || fin->slot == A7XX_VAR_PSIZ) {
            continue;
        }
        uint8_t vs_mask = 0u;
        uint32_t regid = find_vs_output_regid(vs, fin->slot, &vs_mask);
        uint32_t imode = 0u;
        uint32_t pmode = 0u;
        uint32_t shift = 0u;
        if (fin->slot == A7XX_VAR_PNTC) {
            uint8_t pmask = fin->compmask ? fin->compmask : 0x3u;
            uint32_t comp_bits = 0u;
            if (pmask & 0x1u) { pmode |= (1u << shift); shift += 2u; comp_bits = 1u; }
            if (pmask & 0x2u) { pmode |= (2u << shift); shift += 2u; comp_bits = 2u; }
            if (pmask & 0x4u) { imode |= (2u << shift); shift += 2u; comp_bits = 3u; }
            if (pmask & 0x8u) { imode |= (3u << 6);     shift += 2u; comp_bits = 4u; }
            if ((uint32_t)fin->inloc + comp_bits > max_loc) {
                max_loc = (uint32_t)fin->inloc + comp_bits;
            }
        } else if (regid == M2A_A7XX_REG_INVALID) {
            uint8_t mask = (fin->slot == A7XX_VAR_LAYER || fin->compmask == 0u)
                               ? 0x1u
                               : fin->compmask;
            uint32_t comp_bits = 0u;
            for (uint32_t c = 0u; c < 4u; c++) {
                if (mask & (1u << c)) {
                    imode |= (2u << shift); /* INTERP_ZERO when VS omits varying */
                    shift += 2u;
                    comp_bits = c + 1u;
                }
            }
            if ((uint32_t)fin->inloc + comp_bits > max_loc) {
                max_loc = (uint32_t)fin->inloc + comp_bits;
            }
        } else {
            uint8_t mask = (uint8_t)(fin->compmask & vs_mask);
            if (!mask) {
                mask = fin->compmask ? fin->compmask : 0xfu;
            }
            vars[cnt].regid = (uint8_t)regid;
            vars[cnt].compmask = mask;
            vars[cnt].loc = fin->inloc;
            cnt++;

            uint32_t comp_bits = 0u;
            for (uint32_t c = 0u; c < 4u; c++) {
                if (mask & (1u << c)) {
                    comp_bits = c + 1u;
                }
            }
            if ((uint32_t)fin->inloc + comp_bits > max_loc) {
                max_loc = (uint32_t)fin->inloc + comp_bits;
            }

            if (fin->flat || fin->slot == A7XX_VAR_LAYER) {
                for (uint32_t c = 0u; c < 4u; c++) {
                    if (mask & (1u << c)) {
                        imode |= (1u << shift); /* INTERP_FLAT = 1 */
                        shift += 2u;
                    }
                }
            }
        }
        if (imode != 0u || pmode != 0u) {
            uint32_t bit_off = (uint32_t)fin->inloc * 2u;
            uint32_t n = bit_off / 32u;
            uint32_t s = bit_off % 32u;
            if (n < 8u) {
                interp_modes[n] |= (imode << s);
                ps_repl_modes[n] |= (pmode << s);
                if (s + shift > 32u && n + 1u < 8u) {
                    interp_modes[n + 1u] |= (imode >> (32u - s));
                    ps_repl_modes[n + 1u] |= (pmode >> (32u - s));
                    interp_regs = (n + 2u > interp_regs) ? (n + 2u) : interp_regs;
                } else if (n + 1u > interp_regs) {
                    interp_regs = n + 1u;
                }
            }
        }
    }
    (void)interp_regs;

    if (fs->total_in > max_loc) {
        max_loc = fs->total_in;
    }

    uint32_t pos_loc = 0xffu;
    uint32_t pos_regid = find_vs_output_regid(vs, A7XX_VAR_POS, NULL);
    if (pos_regid != M2A_A7XX_REG_INVALID) {
        pos_loc = max_loc;
        vars[cnt].regid = (uint8_t)pos_regid;
        vars[cnt].compmask = 0xfu;
        vars[cnt].loc = (uint8_t)pos_loc;
        cnt++;
        max_loc += 4u;
    }

    uint8_t psiz_mask = 0u;
    uint32_t psiz_loc = 0xffu;
    uint32_t psiz_regid = find_vs_output_regid(vs, A7XX_VAR_PSIZ, &psiz_mask);
    if (psiz_regid != M2A_A7XX_REG_INVALID) {
        psiz_loc = max_loc;
        vars[cnt].regid = (uint8_t)psiz_regid;
        vars[cnt].compmask = 0x1u;
        vars[cnt].loc = (uint8_t)psiz_loc;
        cnt++;
        max_loc += 1u;
    }

    if (cnt == 0u) {
        vars[0].regid = 0u;
        vars[0].compmask = 0x1u;
        vars[0].loc = (uint8_t)max_loc;
        cnt = 1u;
        max_loc += 1u;
    }

    uint32_t sp_out_dwords = (cnt + 1u) / 2u;
    uint32_t sp_dst_dwords = (cnt + 3u) / 4u;
    uint32_t sp_out[16] = {0};
    uint32_t sp_dst[8] = {0};

    for (uint32_t i = 0u; i < cnt; i++) {
        uint32_t entry16 = ((uint32_t)vars[i].regid & 0xffu) |
                           (((uint32_t)vars[i].compmask & 0xfu) << 8);
        sp_out[i / 2u] |= entry16 << ((i & 1u) * 16u);
        sp_dst[i / 4u] |= ((uint32_t)vars[i].loc & 0xffu) << ((i & 3u) * 8u);
    }

    m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_VS_OUT(0), sp_out_dwords);
    for (uint32_t i = 0u; i < sp_out_dwords; i++) {
        m2a_cs_emit(cs, sp_out[i]);
    }
    m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_VS_VPC_DST(0), sp_dst_dwords);
    for (uint32_t i = 0u; i < sp_dst_dwords; i++) {
        m2a_cs_emit(cs, sp_dst[i]);
    }

    uint32_t vs_pack = (max_loc & 0xffu) |
                       ((pos_loc & 0xffu) << 8) |
                       ((psiz_loc & 0xffu) << 16);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_VS_PACK, vs_pack);

    uint32_t clip_cntl = (0xffu << 8) | (0xffu << 16);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_VS_CLIP_CNTL, clip_cntl);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_VS_CLIP_CNTL_V2, clip_cntl);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_VS_CL_CNTL, 0u);

    uint32_t pc_vs_out = (max_loc & 0xffu) |
                         (psiz_regid != M2A_A7XX_REG_INVALID ? (1u << 8) : 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_VS_OUT_CNTL, pc_vs_out);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_VS_PRIMITIVE_CNTL, cnt & 0x3fu);

    uint32_t layer_cntl = 0xffu | (0xffu << 8) | (0xffu << 16);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_VS_LAYER_CNTL, layer_cntl);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_VS_LAYER_CNTL_V2, layer_cntl);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_VS_LAYER_CNTL, 0u);

    /* Always zero-reset all 8 interp/ps_repl registers to prevent cross-pipeline leakage. */
    m2a_cs_pkt4(cs, M2A_REG_A7XX_VPC_VARYING_INTERP(0), 8u);
    for (uint32_t i = 0u; i < 8u; i++) {
        m2a_cs_emit(cs, interp_modes[i]);
    }
    m2a_cs_pkt4(cs, M2A_REG_A7XX_VPC_VARYING_PS_REPL(0), 8u);
    for (uint32_t i = 0u; i < 8u; i++) {
        m2a_cs_emit(cs, ps_repl_modes[i]);
    }
}

static uint32_t compute_fs_sysval_regs(const struct a7xx_fs_desc *fs) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < 7u; i++) {
        if (fs->ij_regid[i] != M2A_A7XX_REG_INVALID) {
            cnt += (i == 6u) ? 1u : 2u; /* center_rhw is 1 scalar reg; ij is vec2 */
        }
    }
    if (fs->face_regid != M2A_A7XX_REG_INVALID) {
        cnt += 1u;
    }
    if (fs->samp_id_regid != M2A_A7XX_REG_INVALID) {
        cnt += 1u;
    }
    if (fs->smask_in_regid != M2A_A7XX_REG_INVALID) {
        cnt += 1u;
    }
    if (fs->coord_regid != M2A_A7XX_REG_INVALID) {
        cnt += 2u;
    }
    if (fs->zwcoord_regid != M2A_A7XX_REG_INVALID) {
        cnt += 2u;
    }
    return cnt;
}

static void emit_fs_and_outputs(struct m2a_cs *cs, const struct a7xx_graphics_pipeline_desc *desc) {
    const struct a7xx_fs_desc *fs = &desc->fs;
    uint64_t fs_iova = fs->shader_bo->iova + fs->shader_offset;
    uint32_t instrlen = (fs->shader_bytes + 127u) / 128u;
    if (instrlen == 0u) {
        instrlen = 1u;
    }

    uint32_t non_bindless_samp =
        (fs->uses_bindless_tex || fs->uses_bindless_samp || fs->uses_fb_fetch) ? 0u : fs->num_samp;
    uint32_t fs_cfg = (1u << 8) |
                      ((fs->uses_bindless_tex || fs->uses_fb_fetch) ? (1u << 0) : 0u) |
                      (fs->uses_bindless_samp ? (1u << 1) : 0u) |
                      (fs->uses_bindless_ibo ? (1u << 2) : 0u) |
                      (fs->uses_bindless_ubo ? (1u << 3) : 0u) |
                      ((non_bindless_samp & 0xffu) << 9) |
                      ((non_bindless_samp & 0x1fu) << 17);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_CONFIG, fs_cfg);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_FS_CNTL,
                       (((fs->constlen_vec4 + 3u) >> 2) & 0xffu) | (1u << 8));

    const struct adreno_gen_ops *gen = desc->chip ? adreno_gen_ops_for_chip(desc->chip)
                                                  : adreno_cs_gen(cs);
    bool enable_var = fs->total_in > 0u;
    uint32_t thrsz = fs->double_threadsize ? 1u : 0u;
    uint32_t fs_ctrl0 = ((fs->half_regs & 0x3fu) << 1) |
                        ((fs->full_regs & 0x3fu) << 7) |
                        ((fs->branchstack & 0x3fu) << 14) |
                        (thrsz << 20) |
                        (enable_var ? (1u << 22) : 0u) |
                        (fs->need_full_quad ? (1u << 23) : 0u) | /* LODPIXMASK */
                        (1u << 24) | /* A7xx unk24 */
                        (fs->need_pixlod ? (1u << 26) : 0u) |    /* PIXLODENABLE */
                        (fs->early_preamble ? (1u << 28) : 0u) |
                        (fs->merged_regs ? (1u << 31) : 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_CTRL_REG0, fs_ctrl0);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_INSTRLEN, instrlen);

    emit_stage_obj_and_pvt(cs, M2A_REG_A7XX_SP_FS_OBJ_FIRST_EXEC_OFFSET,
                           M2A_REG_A7XX_SP_FS_PVT_MEM_HW_STACK_OFFSET,
                           fs_iova, fs->pvtmem_bytes, fs->pvtmem_per_wave,
                           fs->pvtmem_bo, fs->pvtmem_per_fiber, fs->pvtmem_per_sp);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_VGPR_CONFIG, 0u);

    emit_stage_immediates(cs, M2A_CP_LOAD_STATE6_FRAG, M2A_A7XX_SB_FS_SHADER,
                          fs->immediates_dst_vec4, fs->immediates, fs->immediate_dwords);
    if (fs->has_consts_ubo && fs->constant_data_size > 0u) {
        emit_stage_ubo_desc(cs, M2A_CP_LOAD_STATE6_FRAG, M2A_A7XX_SB_FS_SHADER,
                            fs->consts_ubo_slot, fs_iova + fs->constant_data_offset,
                            fs->constant_data_size);
    }
    if (fs->has_driver_params_ubo && fs->driver_params_bo && fs->driver_params_ubo_size > 0u) {
        emit_stage_ubo_desc(cs, M2A_CP_LOAD_STATE6_FRAG, M2A_A7XX_SB_FS_SHADER,
                            fs->driver_params_ubo_slot, fs->driver_params_bo->iova, 64ULL);
    } else if (fs->num_driver_params > 0u && fs->constlen_vec4 > fs->driver_params_dst_vec4) {
        uint32_t dp_dw[4] = { thrsz ? 128u : 64u, 0u, 0u, 0u };
        a7xx_emit_load_state6_direct(cs, M2A_CP_LOAD_STATE6_FRAG, fs->driver_params_dst_vec4,
                                     M2A_A7XX_ST_CONSTANTS, M2A_A7XX_SB_FS_SHADER,
                                     1u, dp_dw, 4u);
    }

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VFD_CONTROL_6, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_PC_PS_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_UNKNOWN_8110, 0x2u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_FS_UNKNOWN_A9AA, 0u);

    /* SP_FS_PREFETCH_CNTL + prefetch commands (CONSTSLOTID=0x1ff, CONSTSLOTID4COORD=0x1ff). */
    uint32_t max_pf = gen->caps.max_fs_prefetch;
    uint32_t pcnt = (fs->prefetch_count > max_pf) ? max_pf : fs->prefetch_count;
    bool ij_persp_pix_valid = (fs->ij_regid[0] != M2A_A7XX_REG_INVALID);
    uint32_t prefetch_cntl = (pcnt & 0x7u) |
                             (ij_persp_pix_valid ? 0u : (1u << 3)) |
                             (fs->prefetch_end_of_quad ? (1u << 4) : 0u) |
                             (0x1ffu << 6) |
                             (0x1ffu << 16);
    m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_FS_PREFETCH_CNTL, 1u + pcnt);
    m2a_cs_emit(cs, prefetch_cntl);
    for (uint32_t i = 0u; i < pcnt; i++) {
        const struct a7xx_fs_prefetch_meta *p = &fs->prefetches[i];
        uint32_t cmd = ((uint32_t)p->src & 0x7fu) |
                       (((uint32_t)p->samp_id & 0x7u) << 7) |
                       (((uint32_t)p->tex_id & 0x7u) << 10) |
                       (((uint32_t)p->dst & 0x3fu) << 13) |
                       (((uint32_t)p->wrmask & 0xfu) << 19) |
                       (p->half_precision ? (1u << 23) : 0u) |
                       (p->bindless ? (1u << 25) : 0u) |
                       (1u << 26); /* TEX_PREFETCH_SAM = 1 */
        m2a_cs_emit(cs, cmd);
    }
    if (pcnt > 0u) {
        m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_FS_BINDLESS_PREFETCH(0), pcnt);
        for (uint32_t i = 0u; i < pcnt; i++) {
            const struct a7xx_fs_prefetch_meta *p = &fs->prefetches[i];
            m2a_cs_emit(cs, ((uint32_t)p->samp_bindless_id & 0xffffu) |
                                (((uint32_t)p->tex_bindless_id & 0xffffu) << 16));
        }
    }

    /* HLSQ_CONTROL_1..5_REG (A750 prim_alloc_threshold = 0x7). */
    uint32_t prim_thresh = 0x7u;
    (void)desc->chip;
    m2a_cs_pkt4(cs, M2A_REG_A7XX_HLSQ_CONTROL_1_REG, 5u);
    m2a_cs_emit(cs, prim_thresh & 0xffu);
    m2a_cs_emit(cs, ((uint32_t)fs->face_regid) |
                        ((uint32_t)fs->samp_id_regid << 8) |
                        ((uint32_t)fs->smask_in_regid << 16) |
                        ((uint32_t)fs->ij_regid[6] << 24));
    m2a_cs_emit(cs, ((uint32_t)fs->ij_regid[0]) |
                        ((uint32_t)fs->ij_regid[3] << 8) |
                        ((uint32_t)fs->ij_regid[1] << 16) |
                        ((uint32_t)fs->ij_regid[4] << 24));
    m2a_cs_emit(cs, ((uint32_t)fs->ij_regid[2]) |
                        ((uint32_t)fs->ij_regid[5] << 8) |
                        ((uint32_t)fs->coord_regid << 16) |
                        ((uint32_t)fs->zwcoord_regid << 24));
    m2a_cs_emit(cs, M2A_A7XX_REG_INVALID | (M2A_A7XX_REG_INVALID << 8));

    uint32_t sysval_regs = compute_fs_sysval_regs(fs);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_UNKNOWN_A9AE,
                       (sysval_regs & 0xffu) | (1u << 8) | (1u << 9));
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_HLSQ_FS_CNTL_0,
                       (thrsz & 1u) | (enable_var ? (1u << 1) : 0u));

    /* FB-fetch nir_lower_fb_read emits load_sample_id without uses_sample_shading;
     * match Turnip tu6_emit_fs_inputs (per_samp only when shader/pipeline requests it). */
    bool per_samp = fs->per_samp ||
                    (fs->ij_regid[2] != M2A_A7XX_REG_INVALID) ||
                    (fs->ij_regid[5] != M2A_A7XX_REG_INVALID);
    /* A740+/A8xx set has_implicit_fragface_fragcoord_ij_linear = true in Mesa Turnip:
     * do not force IJ_LINEAR_PIXEL solely for frag_face/fragcoord, and set FACENESS/CENTERRHW
     * on GRAS_CL_INTERP_CNTL to match RB_PS_INPUT_CNTL. */
    bool need_size = !gen->caps.implicit_fragface_ij_linear &&
                     (fs->frag_face || (fs->fragcoord_compmask != 0u));
    bool need_size_persamp = false;
    if (fs->ij_regid[6] != M2A_A7XX_REG_INVALID) {
        if (per_samp) {
            need_size_persamp = true;
        } else {
            need_size = true;
        }
    }
    uint32_t interp_base = (fs->ij_regid[0] != M2A_A7XX_REG_INVALID ? (1u << 0) : 0u) |
                           (fs->ij_regid[1] != M2A_A7XX_REG_INVALID ? (1u << 1) : 0u) |
                           (fs->ij_regid[2] != M2A_A7XX_REG_INVALID ? (1u << 2) : 0u) |
                           ((fs->ij_regid[3] != M2A_A7XX_REG_INVALID || need_size) ? (1u << 3) : 0u) |
                           (fs->ij_regid[4] != M2A_A7XX_REG_INVALID ? (1u << 4) : 0u) |
                           ((fs->ij_regid[5] != M2A_A7XX_REG_INVALID || need_size_persamp) ? (1u << 5) : 0u) |
                           (((uint32_t)fs->fragcoord_compmask & 0xfu) << 6);
    uint32_t gras_cntl = interp_base |
                         (gen->caps.gras_cntl_fragface_bits && fs->frag_face ? (1u << 10) : 0u) |
                         (gen->caps.gras_cntl_fragface_bits &&
                                  (fs->ij_regid[6] != M2A_A7XX_REG_INVALID)
                              ? (1u << 11)
                              : 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_CNTL, gras_cntl);

    uint32_t rb_rc0 = interp_base | (enable_var ? (1u << 10) : 0u);
    uint32_t fragcoord_samp_mode = per_samp ? 3u : 0u; /* FRAGCOORD_SAMPLE : FRAGCOORD_CENTER */
    uint32_t rb_rc1 = (fs->smask_in_regid != M2A_A7XX_REG_INVALID ? (1u << 0) : 0u) |
                      (fs->frag_face ? (1u << 2) : 0u) |
                      (fs->samp_id_regid != M2A_A7XX_REG_INVALID ? (1u << 3) : 0u) |
                      (fragcoord_samp_mode << 4) |
                      (fs->ij_regid[6] != M2A_A7XX_REG_INVALID ? (1u << 6) : 0u);
    m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_RENDER_CONTROL0, 2u);
    m2a_cs_emit(cs, rb_rc0);
    m2a_cs_emit(cs, rb_rc1);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_SAMPLE_CNTL, per_samp ? 1u : 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_PS_INPUT_CNTL,
                       (fs->samp_id_regid != M2A_A7XX_REG_INVALID ? 1u : 0u) |
                       (fragcoord_samp_mode << 1));
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_SAMPLE_CNTL, per_samp ? 1u : 0u);

    uint32_t varmask[4] = {0u, 0u, 0u, 0u};
    for (uint32_t i = 0u; i < fs->input_count; i++) {
        const struct a7xx_fs_input_meta *fin = &fs->inputs[i];
        if ((uint32_t)fin->inloc >= fs->total_in) {
            continue;
        }
        uint32_t last_c = 0u;
        for (uint32_t c = 0u; c < 4u; c++) {
            if (fin->compmask & (1u << c)) {
                last_c = c + 1u;
            }
        }
        for (uint32_t c = 0u; c < last_c; c++) {
            uint32_t cloc = (uint32_t)fin->inloc + c;
            if (cloc < 128u) {
                varmask[cloc / 32u] |= (1u << (cloc % 32u));
            }
        }
    }
    m2a_cs_pkt4(cs, M2A_REG_A7XX_VPC_VAR(0), 4u);
    for (uint32_t i = 0u; i < 4u; i++) {
        m2a_cs_emit(cs, ~varmask[i]);
    }

    uint32_t vpc_cntl0 = (fs->total_in & 0xffu) |
                         (0xffu << 8) |
                         (enable_var ? (1u << 16) : 0u) |
                         (0xffu << 24);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_VPC_CNTL_0, vpc_cntl0);

    /* FS outputs & MRT formats (0u = r0.x is a valid register; unused uses 0xfc) */
    uint32_t posz_reg = fs->posz_regid;
    uint32_t fs_out_cntl0 = (fs->dual_src_blend ? 1u : 0u) |
                            ((posz_reg & 0xffu) << 8) |
                            (M2A_A7XX_REG_INVALID << 16) |
                            (M2A_A7XX_REG_INVALID << 24);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_OUTPUT_CNTL0, fs_out_cntl0);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_FS_OUTPUT_CNTL0,
                       (fs->dual_src_blend ? 1u : 0u) |
                       (posz_reg != M2A_A7XX_REG_INVALID ? (1u << 1) : 0u));

    uint32_t render_comps = 0u;
    for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
        uint32_t rt_aliased = (fs->aliased_components >> (i * 4u)) & 0xfu;
        if (fs->mrt_regid[i] != M2A_A7XX_REG_INVALID) {
            render_comps |= (0xfu << (i * 4u));
        } else if (rt_aliased != 0u) {
            render_comps |= (rt_aliased << (i * 4u));
        }
    }
    m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_FS_OUTPUT(0), M2A_A7XX_MAX_MRTS);
    for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
        bool is_half = ((fs->mrt_half_mask & (1u << i)) != 0u);
        uint32_t reg = fs->mrt_regid[i];
        m2a_cs_emit(cs, (reg & 0xffu) |
                            ((reg != M2A_A7XX_REG_INVALID && is_half) ? (1u << 8) : 0u));
    }
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_RENDER_COMPONENTS, render_comps);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_RENDER_COMPONENTS, render_comps);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL,
                       fs->aliased_components != 0u ? 1u : 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS,
                       fs->aliased_components);

    uint32_t srgb_mask = 0u;
    for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
        if (i < desc->mrt_count && desc->mrt_formats[i] != M2A_FMT_NONE) {
            const struct a7xx_format_hw_info *fi = a7xx_get_format_info(desc->mrt_formats[i]);
            m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_MRT(i),
                               a7xx_encode_sp_fs_mrt_reg(desc->mrt_formats[i]));
            if (fi->is_srgb) {
                srgb_mask |= (1u << i);
            }
        } else {
            m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_MRT(i), 0u);
        }
    }
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_SRGB_CNTL, srgb_mask);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_SRGB_CNTL, srgb_mask);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_LRZ_CNTL, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_LRZ_CNTL2, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_FSR_CONFIG, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FSR_CONFIG, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_FSR_CONFIG, 0u);
    uint32_t sc_written_mask = 0u;
    for (uint32_t i = 0u; i < desc->mrt_count && i < M2A_A7XX_MAX_MRTS; i++) {
        uint32_t rt_aliased = (fs->aliased_components >> (i * 4u)) & 0xfu;
        if (desc->mrt_formats[i] != M2A_FMT_NONE &&
            (fs->mrt_regid[i] != M2A_A7XX_REG_INVALID || rt_aliased != 0u)) {
            sc_written_mask |= (1u << i);
        }
    }
    uint32_t sc_fb_mask = desc->fs.uses_fb_fetch
                              ? (desc->fs.fbfetch_mrt_mask ? desc->fs.fbfetch_mrt_mask : 0xffu)
                              : 0u;
    bool self_overlap_fb = desc->fs.uses_fb_fetch && ((sc_written_mask & sc_fb_mask) != 0u);
    uint32_t sc_cntl = self_overlap_fb ? (2u | (3u << 3)) : 2u; /* CCUSINGLECACHELINESIZE=2, FLUSH_PER_OVERLAP only for self-overlapping fbfetch */
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_SC_CNTL, sc_cntl);
}

void a7xx_emit_msaa_state(struct m2a_cs *cs, uint32_t samples, bool msaa_disable) {
    if (!cs) {
        return;
    }
    uint32_t samp_log2 = a7xx_samples_log2(samples);
    bool disable = msaa_disable || (samp_log2 == 0u);
    uint32_t dest = (samp_log2 & 0x3u) | (disable ? (1u << 2) : 0u);

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_SAMPLE_CONFIG, 0u);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_SAMPLE_CONFIG, 0u);
    if (adreno_cs_gen(cs)->caps.has_sp_tp_sample_config) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_TP_SAMPLE_CONFIG, 0u);
    }

    m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_TP_RAS_MSAA_CNTL, 2u);
    m2a_cs_emit(cs, samp_log2 & 0x3u);
    m2a_cs_emit(cs, dest);

    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_RAS_MSAA_CNTL, 2u);
    m2a_cs_emit(cs, samp_log2 & 0x3u);
    m2a_cs_emit(cs, dest);

    m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_RAS_MSAA_CNTL, 2u);
    m2a_cs_emit(cs, samp_log2 & 0x3u);
    m2a_cs_emit(cs, dest);
}

m2a_status_t a7xx_graphics_pipeline_bake(struct a7xx_graphics_pipeline *out,
                                         const struct a7xx_graphics_pipeline_desc *desc) {
    if (!out || !desc || !desc->vs.shader_bo || !desc->fs.shader_bo ||
        desc->vs.shader_bytes == 0u || desc->fs.shader_bytes == 0u ||
        desc->mrt_count > M2A_A7XX_MAX_MRTS) {
        return M2A_ERR_INVALID_ARG;
    }

    uint64_t vs_iova = desc->vs.shader_bo->iova + desc->vs.shader_offset;
    uint64_t fs_iova = desc->fs.shader_bo->iova + desc->fs.shader_offset;
    if ((vs_iova & 0x7fULL) != 0ULL || (fs_iova & 0x7fULL) != 0ULL) {
        return M2A_ERR_INVALID_ARG;
    }

    memset(out, 0, sizeof(*out));
    out->vs_bo         = desc->vs.shader_bo;
    out->fs_bo         = desc->fs.shader_bo;
    out->aux_bos[0]    = desc->vs.driver_params_bo;
    out->aux_bos[1]    = desc->fs.driver_params_bo;
    out->aux_bos[2]    = desc->vs.pvtmem_bo;
    out->aux_bos[3]    = desc->fs.pvtmem_bo;
    out->prim_type     = desc->prim_type ? desc->prim_type : A7XX_PRIM_TRILIST;
    out->samples       = desc->samples;
    out->mrt_count     = desc->mrt_count;
    out->uses_fb_fetch = desc->fs.uses_fb_fetch;
    out->fs_early_fragment_tests = desc->fs.early_fragment_tests;
    out->fs_has_kill = desc->fs.has_kill;
    out->fs_force_late_z = !desc->fs.early_fragment_tests &&
                           (desc->fs.no_earlyz ||
                            desc->fs.writes_pos ||
                            (desc->fs.posz_regid != M2A_A7XX_REG_INVALID) ||
                            desc->fs.writes_smask ||
                            desc->fs.writes_stencilref);
    out->vs_direct_driver_params = (!desc->vs.has_driver_params_ubo &&
                                    desc->vs.num_driver_params > 0u &&
                                    desc->vs.constlen_vec4 > desc->vs.driver_params_dst_vec4);
    out->vs_driver_params_dst_vec4 = desc->vs.driver_params_dst_vec4;
    uint8_t written_mrt_mask = 0u;
    for (uint32_t i = 0u; i < desc->mrt_count; i++) {
        out->mrt_formats[i] = desc->mrt_formats[i];
        uint32_t rt_aliased = (desc->fs.aliased_components >> (i * 4u)) & 0xfu;
        if (desc->mrt_formats[i] != M2A_FMT_NONE &&
            (desc->fs.mrt_regid[i] != M2A_A7XX_REG_INVALID || rt_aliased != 0u)) {
            written_mrt_mask |= (uint8_t)(1u << i);
        }
    }
    out->written_mrt_mask = written_mrt_mask;
    out->fbfetch_mrt_mask = desc->fs.uses_fb_fetch
                                ? (desc->fs.fbfetch_mrt_mask ? desc->fs.fbfetch_mrt_mask : 0xffu)
                                : 0u;

    struct m2a_cs cs;
    init_blob_cs(&cs, out->prog_blob, (uint32_t)(sizeof(out->prog_blob) / sizeof(out->prog_blob[0])));

    /* Invalidate GFX VS..FS state and IBOs only (matching Turnip tu6_emit_program_config;
     * GFX bindless invalidation happens in emit_bindless_sets via CP_SET_DRAW_STATE). */
    uint32_t inval = 0x1fu |     /* VS/HS/DS/GS/FS_STATE */
                     (1u << 7); /* GFX_IBO */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, inval);

    /* Explicitly disable unused tessellation/GS stages after HLSQ_INVALIDATE_CMD (tu6_emit_xs_config). */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_HS_CONFIG, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_HS_CNTL, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_DS_CONFIG, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_DS_CNTL, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_GS_CONFIG, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_GS_CNTL, 0u);

    emit_vs_and_vfd(&cs, &desc->vs);
    emit_vpc_linkage(&cs, &desc->vs, &desc->fs);
    emit_fs_and_outputs(&cs, desc);
    if (desc->samples > 0u) {
        a7xx_emit_msaa_state(&cs, desc->samples, false);
    }

    out->prog_dwords = m2a_cs_dwords(&cs);
    return out->prog_dwords > 0u ? M2A_OK : M2A_ERR_NO_MEM;
}

void a7xx_gfx_state_reset(struct a7xx_gfx_state *st) {
    if (st) {
        memset(st, 0, sizeof(*st));
    }
}

#define DEFINE_CSO_BINDER(fn_name, field, dirty_flag, cso_type)                          \
    void fn_name(struct a7xx_gfx_state *st, const struct cso_type *val) {                \
        if (!st || !val) {                                                               \
            return;                                                                      \
        }                                                                                \
        if (st->field == val) {                                                          \
            st->dedup_skips++;                                                           \
            return;                                                                      \
        }                                                                                \
        st->field = val;                                                                 \
        st->dirty_mask |= (dirty_flag);                                                  \
    }

DEFINE_CSO_BINDER(a7xx_gfx_state_bind_pipeline, pipeline, A7XX_DIRTY_PIPELINE, a7xx_graphics_pipeline)
DEFINE_CSO_BINDER(a7xx_gfx_state_bind_rasterizer, rast, A7XX_DIRTY_RAST, a7xx_rasterizer_cso)
DEFINE_CSO_BINDER(a7xx_gfx_state_bind_blend, blend, A7XX_DIRTY_BLEND, a7xx_blend_cso)
DEFINE_CSO_BINDER(a7xx_gfx_state_bind_depth_stencil, ds, A7XX_DIRTY_DS, a7xx_depth_stencil_cso)
DEFINE_CSO_BINDER(a7xx_gfx_state_bind_viewport_scissor, vp, A7XX_DIRTY_VP_SCISSOR, a7xx_viewport_scissor_cso)
DEFINE_CSO_BINDER(a7xx_gfx_state_bind_vertex_input, vi, A7XX_DIRTY_VFD_ATTRS, a7xx_vertex_input_cso)

void a7xx_gfx_state_bind_vb(struct a7xx_gfx_state *st, uint32_t binding,
                            uint64_t iova, uint32_t size, uint32_t stride) {
    if (!st || binding >= M2A_A7XX_MAX_VERTEX_ATTRS) {
        return;
    }
    if ((st->vb_active_mask & (1u << binding)) &&
        st->vb_iova[binding] == iova &&
        st->vb_size[binding] == size &&
        st->vb_stride[binding] == stride) {
        st->dedup_skips++;
        return;
    }
    st->vb_iova[binding] = iova;
    st->vb_size[binding] = size;
    st->vb_stride[binding] = stride;
    st->vb_active_mask |= (1u << binding);
    st->dirty_mask |= A7XX_DIRTY_VFD_BUFS;
}

void a7xx_gfx_state_bind_bindless(struct a7xx_gfx_state *st, uint32_t set_idx,
                                  uint64_t iova, uint32_t desc_sz) {
    if (!st || set_idx >= M2A_A7XX_BINDLESS_BASE_COUNT) {
        return;
    }
    if ((st->set_mask & (1u << set_idx)) &&
        st->set_iova[set_idx] == iova &&
        st->set_desc_sz[set_idx] == desc_sz) {
        st->dedup_skips++;
        return;
    }
    st->set_iova[set_idx] = iova;
    st->set_desc_sz[set_idx] = desc_sz;
    st->set_mask |= (1u << set_idx);
    st->dirty_mask |= A7XX_DIRTY_BINDLESS;
}

void a7xx_gfx_state_set_vs_consts(struct a7xx_gfx_state *st, uint32_t dst_vec4,
                                  const uint32_t *dwords, uint32_t dword_count) {
    if (!st) {
        return;
    }
    st->vs_consts.dst_vec4    = dst_vec4;
    st->vs_consts.dwords      = dwords;
    st->vs_consts.dword_count = dword_count;
    if (dwords && dword_count > 0u) {
        st->dirty_mask |= A7XX_DIRTY_VS_CONSTS;
    }
}

void a7xx_gfx_state_set_fs_consts(struct a7xx_gfx_state *st, uint32_t dst_vec4,
                                  const uint32_t *dwords, uint32_t dword_count) {
    if (!st) {
        return;
    }
    st->fs_consts.dst_vec4    = dst_vec4;
    st->fs_consts.dwords      = dwords;
    st->fs_consts.dword_count = dword_count;
    if (dwords && dword_count > 0u) {
        st->dirty_mask |= A7XX_DIRTY_FS_CONSTS;
    }
}

static m2a_status_t emit_vfd_buffers(struct a7xx_gfx_state *st, struct m2a_cs *cs) {
    uint32_t mask = st->vb_active_mask;
    while (mask != 0u) {
        uint32_t b = (uint32_t)__builtin_ctz(mask);
        mask &= ~(1u << b);
        if (!m2a_cs_reserve(cs, 5u)) {
            return M2A_ERR_NO_MEM;
        }
        uint32_t stride = st->vb_stride[b];
        if (stride == 0u && st->vi && b < st->vi->binding_count) {
            stride = st->vi->binding_strides[b];
        }
        m2a_cs_pkt4(cs, M2A_REG_A7XX_VFD_FETCH(b), 4u);
        m2a_cs_emit64(cs, st->vb_iova[b]);
        m2a_cs_emit(cs, st->vb_size[b]);
        m2a_cs_emit(cs, stride);
    }
    return M2A_OK;
}

static m2a_status_t emit_bindless_sets(struct a7xx_gfx_state *st, struct m2a_cs *cs) {
    uint32_t mask = st->set_mask;
    if (mask == 0u) {
        return M2A_OK;
    }
    while (mask != 0u) {
        uint32_t s = (uint32_t)__builtin_ctz(mask);
        mask &= ~(1u << s);
        a7xx_emit_bindless_base(cs, false, s, st->set_iova[s], st->set_desc_sz[s]);
    }
    /* Match Turnip tu6_emit_descriptor_sets: invalidate TPL1/HLSQ bindless cache after updating SP_BINDLESS_BASE. */
    adreno_cs_gen(cs)->emit_gfx_bindless_inval(cs);
    return M2A_OK;
}

static m2a_status_t emit_dynamic_consts(struct m2a_cs *cs, uint32_t opcode,
                                        enum m2a_a7xx_state_block sb,
                                        const struct a7xx_const_push *cp) {
    if (!cp->dwords || cp->dword_count == 0u) {
        return M2A_OK;
    }
    uint32_t units = (cp->dword_count + 3u) / 4u;
    uint32_t padded[M2A_A7XX_MAX_IMMEDIATES];
    if (units * 4u > M2A_A7XX_MAX_IMMEDIATES) {
        return M2A_ERR_INVALID_ARG;
    }
    memset(padded, 0, (size_t)(units * 4u) * sizeof(uint32_t));
    memcpy(padded, cp->dwords, (size_t)cp->dword_count * sizeof(uint32_t));
    a7xx_emit_load_state6_direct(cs, opcode, cp->dst_vec4, M2A_A7XX_ST_CONSTANTS, sb,
                                 units, padded, units * 4u);
    return M2A_OK;
}

m2a_status_t a7xx_gfx_state_emit_flag(struct a7xx_gfx_state *st, uint32_t flag, struct m2a_cs *cs) {
    if (!st || !cs) {
        return M2A_ERR_INVALID_ARG;
    }
    m2a_status_t rc = M2A_OK;
    switch (flag) {
    case A7XX_DIRTY_PIPELINE:
        if (st->pipeline) {
            rc = emit_blob(cs, st->pipeline->prog_blob, st->pipeline->prog_dwords);
            st->cso_flushes++;
        }
        break;
    case A7XX_DIRTY_RAST:
        if (st->rast) {
            rc = emit_blob(cs, st->rast->pm4_blob, st->rast->pm4_dwords);
            st->cso_flushes++;
        }
        break;
    case A7XX_DIRTY_BLEND:
        if (st->blend) {
            rc = emit_blob(cs, st->blend->pm4_blob, st->blend->pm4_dwords);
            st->cso_flushes++;
        }
        break;
    case A7XX_DIRTY_DS:
        if (st->ds) {
            rc = emit_blob(cs, st->ds->pm4_blob, st->ds->pm4_dwords);
            st->cso_flushes++;
        }
        break;
    case A7XX_DIRTY_VP_SCISSOR:
        if (st->vp) {
            rc = emit_blob(cs, st->vp->pm4_blob, st->vp->pm4_dwords);
            st->cso_flushes++;
        }
        break;
    case A7XX_DIRTY_VFD_ATTRS:
        if (st->vi) {
            rc = emit_blob(cs, st->vi->pm4_blob, st->vi->pm4_dwords);
            st->cso_flushes++;
        }
        break;
    case A7XX_DIRTY_VFD_BUFS:
        rc = emit_vfd_buffers(st, cs);
        break;
    case A7XX_DIRTY_BINDLESS:
        rc = emit_bindless_sets(st, cs);
        break;
    case A7XX_DIRTY_VS_CONSTS:
        rc = emit_dynamic_consts(cs, M2A_CP_LOAD_STATE6_GEOM,
                                 M2A_A7XX_SB_VS_SHADER, &st->vs_consts);
        break;
    case A7XX_DIRTY_FS_CONSTS:
        rc = emit_dynamic_consts(cs, M2A_CP_LOAD_STATE6_FRAG,
                                 M2A_A7XX_SB_FS_SHADER, &st->fs_consts);
        break;
    default:
        break;
    }
    return rc;
}

m2a_status_t a7xx_gfx_state_emit_z_mode(const struct a7xx_gfx_state *st, struct m2a_cs *cs) {
    if (!st || !cs) {
        return M2A_ERR_INVALID_ARG;
    }
    if (!st->ds && !st->pipeline) {
        return M2A_OK;
    }
    bool early_frag = st->pipeline && st->pipeline->fs_early_fragment_tests;
    bool z_or_s_write = st->ds && (st->ds->depth_write_enable || st->ds->stencil_write_enable);
    bool a2c = st->blend && st->blend->alpha_to_coverage;
    bool force_late = (st->pipeline && st->pipeline->fs_force_late_z) ||
                      (st->ds && st->ds->late_z) ||
                      a2c ||
                      (st->pipeline && st->pipeline->fs_has_kill && z_or_s_write);
    /* a6xx_ztest_mode: EARLY_Z=0, LATE_Z=1 (NEVER EARLY_LRZ_LATE_Z=2 when LRZ is disabled). */
    uint32_t z_mode = early_frag ? 0u : (force_late ? 1u : 0u);
    if (!m2a_cs_reserve(cs, 4u)) {
        return M2A_ERR_NO_MEM;
    }
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, z_mode);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_SU_DEPTH_PLANE_CNTL, z_mode);
    return M2A_OK;
}

m2a_status_t a7xx_gfx_state_flush_dirty(struct a7xx_gfx_state *st, struct m2a_cs *cs) {
    if (!st || !cs) {
        return M2A_ERR_INVALID_ARG;
    }
    uint32_t dirty = st->dirty_mask;
    bool need_z_mode = (dirty & (A7XX_DIRTY_PIPELINE | A7XX_DIRTY_DS | A7XX_DIRTY_BLEND)) != 0u;
    m2a_status_t rc = M2A_OK;

    while (dirty != 0u && rc == M2A_OK) {
        uint32_t bit = (uint32_t)__builtin_ctz(dirty);
        uint32_t flag = 1u << bit;
        dirty &= ~flag;
        rc = a7xx_gfx_state_emit_flag(st, flag, cs);
    }

    if (rc == M2A_OK && need_z_mode) {
        rc = a7xx_gfx_state_emit_z_mode(st, cs);
    }

    if (rc == M2A_OK) {
        st->dirty_mask = 0u;
    }
    return rc;
}

void a7xx_vs_desc_apply_shader_bin(struct a7xx_vs_desc *vs,
                                   const struct m2a_shader_bin *vs_bin) {
    if (!vs || !vs_bin) {
        return;
    }
    vs->full_regs = vs_bin->full_regs ? vs_bin->full_regs : 1u;
    vs->half_regs = vs_bin->half_regs;
    vs->branchstack = vs_bin->branchstack;
    vs->constlen_vec4 = vs_bin->constlen;
    vs->early_preamble = vs_bin->early_preamble;
    vs->uses_bindless_ibo = vs_bin->bindless_ibo || (vs_bin->num_ssbos + vs_bin->num_images > 0u);
    vs->uses_bindless_ubo = vs_bin->bindless_ubo || (vs_bin->num_ubos > 0u);
    vs->uses_bindless_tex = vs_bin->bindless_tex || (vs_bin->num_textures > 0u) || vs->uses_bindless_ibo;
    vs->uses_bindless_samp = vs_bin->bindless_samp || (vs_bin->inline_sampler_count > 0u) ||
                             (vs_bin->num_samplers > 0u) || (vs_bin->num_textures > 0u);
    vs->num_samp = (vs->uses_bindless_tex || vs->uses_bindless_samp) ? 0u : vs_bin->num_samplers;
    vs->vertexid_regid = M2A_A7XX_REG_INVALID;
    vs->instanceid_regid = M2A_A7XX_REG_INVALID;
    if (vs_bin->immediate_dwords > 0u) {
        uint32_t ic = vs_bin->immediate_dwords > M2A_A7XX_MAX_IMMEDIATES
                          ? M2A_A7XX_MAX_IMMEDIATES : vs_bin->immediate_dwords;
        vs->immediate_dwords = ic;
        vs->immediates_dst_vec4 = vs_bin->immediates_dst_vec4;
        memcpy(vs->immediates, vs_bin->immediates, (size_t)ic * sizeof(uint32_t));
    }
    if (vs_bin->consts_ubo_idx >= 0 && vs_bin->constant_data_size > 0u) {
        vs->has_consts_ubo = true;
        vs->consts_ubo_slot = (uint32_t)vs_bin->consts_ubo_idx;
        vs->constant_data_offset = vs_bin->constant_data_offset;
        vs->constant_data_size = vs_bin->constant_data_size;
    }
    vs->num_driver_params = vs_bin->num_driver_params;
    vs->driver_params_dst_vec4 = vs_bin->driver_params_dst_vec4;
    if (vs_bin->driver_params_ubo_idx >= 0 && vs_bin->driver_params_ubo_size > 0u) {
        vs->has_driver_params_ubo = true;
        vs->driver_params_ubo_slot = (uint32_t)vs_bin->driver_params_ubo_idx;
        vs->driver_params_ubo_size = vs_bin->driver_params_ubo_size;
    }
    vs->pvtmem_bytes = vs_bin->pvtmem_bytes;
    vs->pvtmem_per_wave = vs_bin->pvtmem_per_wave;

    uint32_t in_cnt = vs_bin->inputs_count;
    if (in_cnt > M2A_MAX_SHADER_IO) {
        in_cnt = M2A_MAX_SHADER_IO;
    }
    uint32_t attr_out = 0u;
    for (uint32_t i = 0u; i < in_cnt; i++) {
        if (vs_bin->inputs[i].sysval) {
            uint8_t s = vs_bin->inputs[i].slot;
            if (s == M2A_NIR_SV_VERTEX_ID || s == M2A_NIR_SV_VERTEX_ID_ZERO_BASE) {
                vs->vertexid_regid = vs_bin->inputs[i].regid;
            } else if (s == M2A_NIR_SV_INSTANCE_ID) {
                vs->instanceid_regid = vs_bin->inputs[i].regid;
            }
            continue;
        }
        /* Skip dead inputs that ir3 lowered away or left unassigned. */
        if (vs_bin->inputs[i].regid == M2A_A7XX_REG_INVALID ||
            vs_bin->inputs[i].compmask == 0u) {
            continue;
        }
        uint8_t slot = vs_bin->inputs[i].slot;
        uint8_t loc = (slot >= M2A_NIR_VERT_ATTRIB_GENERIC0)
                          ? (uint8_t)(slot - M2A_NIR_VERT_ATTRIB_GENERIC0)
                          : slot;
        if (loc < M2A_A7XX_MAX_VERTEX_ATTRS && attr_out < M2A_A7XX_MAX_VERTEX_ATTRS) {
            vs->inputs[attr_out].location = loc;
            vs->inputs[attr_out].regid = vs_bin->inputs[i].regid;
            vs->inputs[attr_out].compmask = vs_bin->inputs[i].compmask;
            attr_out++;
        }
    }
    vs->input_count = attr_out;

    uint32_t out_cnt = vs_bin->outputs_count;
    if (out_cnt > M2A_A7XX_MAX_VARYINGS) {
        out_cnt = M2A_A7XX_MAX_VARYINGS;
    }
    vs->output_count = out_cnt;
    uint32_t var_out = 0u;
    for (uint32_t i = 0u; i < out_cnt; i++) {
        uint8_t oslot = vs_bin->outputs[i].slot;
        if (oslot == M2A_NIR_VARYING_SLOT_POS || (i == 0u && vs_bin->writes_pos)) {
            vs->outputs[i].slot = A7XX_VAR_POS;
        } else if (oslot == M2A_NIR_VARYING_SLOT_PSIZ) {
            vs->outputs[i].slot = A7XX_VAR_PSIZ;
        } else if (oslot == M2A_NIR_VARYING_SLOT_LAYER) {
            vs->outputs[i].slot = A7XX_VAR_LAYER;
        } else if (oslot == M2A_NIR_VARYING_SLOT_PNTC) {
            vs->outputs[i].slot = A7XX_VAR_PNTC;
        } else if (oslot >= M2A_NIR_VARYING_SLOT_VAR0 &&
                   (oslot - M2A_NIR_VARYING_SLOT_VAR0) < M2A_A7XX_MAX_VARYINGS) {
            vs->outputs[i].slot =
                (uint8_t)(A7XX_VAR_VAR0 + (oslot - M2A_NIR_VARYING_SLOT_VAR0));
        } else {
            vs->outputs[i].slot = (uint8_t)(A7XX_VAR_VAR0 + var_out++);
        }
        vs->outputs[i].regid = vs_bin->outputs[i].regid;
        vs->outputs[i].compmask =
            vs_bin->outputs[i].compmask ? vs_bin->outputs[i].compmask : 0xfu;
    }
}

void a7xx_fs_desc_apply_shader_bin(struct a7xx_fs_desc *fs,
                                   const struct m2a_shader_bin *fs_bin,
                                   bool *out_uses_fb_fetch) {
    if (out_uses_fb_fetch) {
        *out_uses_fb_fetch = false;
    }
    if (!fs || !fs_bin) {
        return;
    }
    fs->full_regs = fs_bin->full_regs ? fs_bin->full_regs : 1u;
    fs->half_regs = fs_bin->half_regs;
    fs->branchstack = fs_bin->branchstack;
    fs->constlen_vec4 = fs_bin->constlen;
    fs->double_threadsize = fs_bin->double_threadsize;
    fs->early_preamble = fs_bin->early_preamble;
    fs->need_full_quad = fs_bin->need_full_quad;
    fs->need_pixlod = fs_bin->need_pixlod;
    fs->prefetch_end_of_quad = fs_bin->prefetch_end_of_quad;
    if (fs_bin->immediate_dwords > 0u) {
        uint32_t ic = fs_bin->immediate_dwords > M2A_A7XX_MAX_IMMEDIATES
                          ? M2A_A7XX_MAX_IMMEDIATES : fs_bin->immediate_dwords;
        fs->immediate_dwords = ic;
        fs->immediates_dst_vec4 = fs_bin->immediates_dst_vec4;
        memcpy(fs->immediates, fs_bin->immediates, (size_t)ic * sizeof(uint32_t));
    }
    if (fs_bin->consts_ubo_idx >= 0 && fs_bin->constant_data_size > 0u) {
        fs->has_consts_ubo = true;
        fs->consts_ubo_slot = (uint32_t)fs_bin->consts_ubo_idx;
        fs->constant_data_offset = fs_bin->constant_data_offset;
        fs->constant_data_size = fs_bin->constant_data_size;
    }
    fs->num_driver_params = fs_bin->num_driver_params;
    fs->driver_params_dst_vec4 = fs_bin->driver_params_dst_vec4;
    if (fs_bin->driver_params_ubo_idx >= 0 && fs_bin->driver_params_ubo_size > 0u) {
        fs->has_driver_params_ubo = true;
        fs->driver_params_ubo_slot = (uint32_t)fs_bin->driver_params_ubo_idx;
        fs->driver_params_ubo_size = fs_bin->driver_params_ubo_size;
    }
    fs->pvtmem_bytes = fs_bin->pvtmem_bytes;
    fs->pvtmem_per_wave = fs_bin->pvtmem_per_wave;

    uint32_t pcnt = fs_bin->prefetch_count;
    if (pcnt > 4u) {
        pcnt = 4u;
    }
    fs->prefetch_count = pcnt;
    for (uint32_t i = 0u; i < pcnt; i++) {
        fs->prefetches[i].src = fs_bin->prefetches[i].src;
        fs->prefetches[i].samp_id = fs_bin->prefetches[i].samp_id;
        fs->prefetches[i].tex_id = fs_bin->prefetches[i].tex_id;
        fs->prefetches[i].dst = fs_bin->prefetches[i].dst;
        fs->prefetches[i].samp_bindless_id = fs_bin->prefetches[i].samp_bindless_id;
        fs->prefetches[i].tex_bindless_id = fs_bin->prefetches[i].tex_bindless_id;
        fs->prefetches[i].wrmask = fs_bin->prefetches[i].wrmask;
        fs->prefetches[i].half_precision = (fs_bin->prefetches[i].half_precision != 0u);
        fs->prefetches[i].bindless = (fs_bin->prefetches[i].bindless != 0u);
    }

    fs->uses_bindless_ibo = fs_bin->bindless_ibo || (fs_bin->num_ssbos + fs_bin->num_images > 0u);
    fs->uses_bindless_ubo = fs_bin->bindless_ubo || (fs_bin->num_ubos > 0u);
    fs->uses_bindless_tex = fs_bin->bindless_tex || (fs_bin->num_textures > 0u) ||
                            fs_bin->uses_fbfetch || fs->uses_bindless_ibo;
    fs->uses_bindless_samp = fs_bin->bindless_samp || (fs_bin->inline_sampler_count > 0u) ||
                             (fs_bin->num_samplers > 0u) || (fs_bin->num_textures > 0u);
    fs->num_samp =
        (fs->uses_bindless_tex || fs->uses_bindless_samp || fs_bin->uses_fbfetch) ? 0u : fs_bin->num_samplers;
    fs->frag_face = fs_bin->frag_face;
    fs->fragcoord_compmask = fs_bin->fragcoord_compmask;
    fs->uses_fb_fetch = fs_bin->uses_fbfetch;
    fs->fbfetch_mrt_mask = fs_bin->fbfetch_mrt_mask;
    fs->dual_src_blend = fs_bin->dual_src_blend;
    fs->per_samp = fs_bin->per_samp;
    fs->has_kill = fs_bin->has_kill;
    fs->no_earlyz = fs_bin->no_earlyz;
    fs->early_fragment_tests = fs_bin->early_fragment_tests;
    fs->writes_pos = fs_bin->writes_pos;
    fs->writes_smask = fs_bin->writes_smask;
    fs->writes_stencilref = fs_bin->writes_stencilref;
    if (out_uses_fb_fetch && fs_bin->uses_fbfetch) {
        *out_uses_fb_fetch = true;
    }

    for (uint32_t i = 0u; i < 7u; i++) {
        fs->ij_regid[i] = M2A_A7XX_REG_INVALID;
    }
    fs->coord_regid = M2A_A7XX_REG_INVALID;
    fs->zwcoord_regid = M2A_A7XX_REG_INVALID;
    fs->face_regid = M2A_A7XX_REG_INVALID;
    fs->samp_id_regid = M2A_A7XX_REG_INVALID;
    fs->smask_in_regid = M2A_A7XX_REG_INVALID;
    fs->total_in = 0u;

    uint32_t in_cnt = fs_bin->inputs_count;
    if (in_cnt > M2A_MAX_SHADER_IO) {
        in_cnt = M2A_MAX_SHADER_IO;
    }
    uint32_t var_in = 0u;
    for (uint32_t i = 0u; i < in_cnt; i++) {
        if (fs_bin->inputs[i].sysval) {
            uint8_t s = fs_bin->inputs[i].slot;
            uint8_t reg = fs_bin->inputs[i].regid;
            switch (s) {
            case M2A_NIR_SV_BARY_PERSP_PIXEL:      fs->ij_regid[0] = reg; break;
            case M2A_NIR_SV_BARY_PERSP_CENTROID:   fs->ij_regid[1] = reg; break;
            case M2A_NIR_SV_BARY_PERSP_SAMPLE:     fs->ij_regid[2] = reg; break;
            case M2A_NIR_SV_BARY_LINEAR_PIXEL:     fs->ij_regid[3] = reg; break;
            case M2A_NIR_SV_BARY_LINEAR_CENTROID:  fs->ij_regid[4] = reg; break;
            case M2A_NIR_SV_BARY_LINEAR_SAMPLE:    fs->ij_regid[5] = reg; break;
            case M2A_NIR_SV_BARY_PERSP_CENTER_RHW: fs->ij_regid[6] = reg; break;
            case M2A_NIR_SV_FRAG_COORD:
                fs->coord_regid = reg;
                if (reg != M2A_A7XX_REG_INVALID) {
                    fs->zwcoord_regid = (uint8_t)(reg + 2u);
                }
                break;
            case M2A_NIR_SV_FRONT_FACE:    fs->face_regid = reg; break;
            case M2A_NIR_SV_SAMPLE_ID:     fs->samp_id_regid = reg; break;
            case M2A_NIR_SV_SAMPLE_MASK_IN: fs->smask_in_regid = reg; break;
            default: break;
            }
            continue;
        }
        /* Match ir3_next_varying(): skip inactive varyings with compmask==0 or no bary+regid. */
        if (fs_bin->inputs[i].compmask == 0u ||
            (!fs_bin->inputs[i].bary && fs_bin->inputs[i].regid == M2A_A7XX_REG_INVALID)) {
            continue;
        }
        if (var_in < M2A_A7XX_MAX_VARYINGS) {
            uint8_t islot = fs_bin->inputs[i].slot;
            if (islot == M2A_NIR_VARYING_SLOT_PNTC) {
                fs->inputs[var_in].slot = A7XX_VAR_PNTC;
            } else if (islot == M2A_NIR_VARYING_SLOT_LAYER) {
                fs->inputs[var_in].slot = A7XX_VAR_LAYER;
            } else if (islot == M2A_NIR_VARYING_SLOT_PSIZ) {
                fs->inputs[var_in].slot = A7XX_VAR_PSIZ;
            } else if (islot >= M2A_NIR_VARYING_SLOT_VAR0 &&
                       (islot - M2A_NIR_VARYING_SLOT_VAR0) < M2A_A7XX_MAX_VARYINGS) {
                fs->inputs[var_in].slot = (uint8_t)(A7XX_VAR_VAR0 + (islot - M2A_NIR_VARYING_SLOT_VAR0));
            } else {
                fs->inputs[var_in].slot = (uint8_t)(A7XX_VAR_VAR0 + var_in);
            }
            fs->inputs[var_in].inloc = fs_bin->inputs[i].inloc;
            fs->inputs[var_in].compmask = fs_bin->inputs[i].compmask;
            fs->inputs[var_in].regid = fs_bin->inputs[i].regid;
            fs->inputs[var_in].flat = (fs_bin->inputs[i].flat != 0u);
            uint32_t comp_bits = 0u;
            for (uint32_t c = 0u; c < 4u; c++) {
                if (fs_bin->inputs[i].compmask & (1u << c)) {
                    comp_bits = c + 1u;
                }
            }
            uint32_t end_loc = (uint32_t)fs_bin->inputs[i].inloc + comp_bits;
            if (end_loc > fs->total_in) {
                fs->total_in = end_loc;
            }
            var_in++;
        }
    }
    fs->input_count = var_in;

    for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
        fs->mrt_regid[i] = M2A_A7XX_REG_INVALID;
    }
    fs->posz_regid = M2A_A7XX_REG_INVALID;
    fs->mrt_half_mask = 0u;
    fs->aliased_components = 0u;

    uint32_t out_cnt = fs_bin->outputs_count;
    if (out_cnt > M2A_MAX_SHADER_IO) {
        out_cnt = M2A_MAX_SHADER_IO;
    }
    for (uint32_t i = 0u; i < out_cnt; i++) {
        uint8_t oslot = fs_bin->outputs[i].slot;
        uint8_t oreg = fs_bin->outputs[i].regid;
        if (oslot == M2A_NIR_FRAG_RESULT_DEPTH) {
            fs->posz_regid = oreg;
        } else if (oslot == M2A_NIR_FRAG_RESULT_COLOR ||
                   (oslot >= M2A_NIR_FRAG_RESULT_DATA0 &&
                    oslot < M2A_NIR_FRAG_RESULT_DATA0 + M2A_A7XX_MAX_MRTS)) {
            uint32_t mrt = (oslot == M2A_NIR_FRAG_RESULT_COLOR)
                               ? 0u
                               : (uint32_t)(oslot - M2A_NIR_FRAG_RESULT_DATA0);
            fs->mrt_regid[mrt] = oreg;
            if (fs_bin->outputs[i].half) {
                fs->mrt_half_mask |= (uint8_t)(1u << mrt);
            }
            uint32_t alias_mask = fs_bin->outputs[i].bary;
            if (alias_mask == 0u && oreg == M2A_A7XX_REG_INVALID) {
                alias_mask = fs_bin->outputs[i].compmask;
            }
            if (alias_mask != 0u) {
                fs->aliased_components |=
                    ((alias_mask & 0xfu) << (mrt * 4u));
            }
        }
    }
}
