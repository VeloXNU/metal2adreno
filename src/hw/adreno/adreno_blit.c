#include "hw/adreno/adreno_blit.h"

#include <math.h>
#include <string.h>

static uint32_t pack_unorm8(float v) {
    if (v <= 0.0f) {
        return 0u;
    }
    if (v >= 1.0f) {
        return 255u;
    }
    return (uint32_t)lroundf(v * 255.0f);
}

static uint32_t pack_snorm8(float v) {
    if (v <= -1.0f) {
        return (uint32_t)(int32_t)(-127) & 0xffu;
    }
    if (v >= 1.0f) {
        return 127u;
    }
    return (uint32_t)(int32_t)lroundf(v * 127.0f) & 0xffu;
}

static float linear_to_srgb_f32(float c) {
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

static uint16_t float32_to_fp16_bits(float f) {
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

static uint32_t pack_unorm24(float v) {
    if (v <= 0.0f) {
        return 0u;
    }
    if (v >= 1.0f) {
        return 0x00ffffffu;
    }
    double scaled = (double)v * 16777215.0 + 0.5;
    uint32_t u = (uint32_t)scaled;
    return u > 0x00ffffffu ? 0x00ffffffu : u;
}

static uint32_t float32_to_u32_bits(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static void encode_clear_dwords(const struct m2a_blit_op *op, enum a7xx_pixel_format dst_fmt,
                                uint32_t out_dw[4]) {
    memset(out_dw, 0, sizeof(uint32_t) * 4u);
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(dst_fmt);

    if (dst_fmt == M2A_FMT_D24_UNORM_S8_UINT) {
        uint32_t d24 = pack_unorm24(op->clear_depth);
        out_dw[0] = d24 & 0xffu;
        out_dw[1] = (d24 >> 8) & 0xffu;
        out_dw[2] = (d24 >> 16) & 0xffu;
        out_dw[3] = (uint32_t)op->clear_stencil;
        return;
    }
    if (dst_fmt == M2A_FMT_D32_FLOAT || dst_fmt == M2A_FMT_D16_UNORM ||
        dst_fmt == M2A_FMT_D32_FLOAT_S8_UINT) {
        out_dw[0] = float32_to_u32_bits(op->clear_depth);
        return;
    }
    if (dst_fmt == M2A_FMT_S8_UINT) {
        out_dw[0] = (uint32_t)op->clear_stencil;
        return;
    }

    if (fi->ifmt_2d == 16u || fi->ifmt_2d == 1u) { /* UNORM8 / UNORM8_SRGB */
        for (uint32_t i = 0u; i < 4u; i++) {
            float c = op->clear_color[i];
            if (fi->is_srgb && i < 3u) {
                c = linear_to_srgb_f32(c);
            }
            out_dw[i] = (dst_fmt == M2A_FMT_R8_SNORM) ? pack_snorm8(c) : pack_unorm8(c);
        }
    } else if (fi->ifmt_2d == 3u) { /* FLOAT16 */
        for (uint32_t i = 0u; i < 4u; i++) {
            out_dw[i] = float32_to_fp16_bits(op->clear_color[i]);
        }
    } else {
        for (uint32_t i = 0u; i < 4u; i++) {
            out_dw[i] = float32_to_u32_bits(op->clear_color[i]);
        }
    }
}

static uint32_t sp_2d_dst_fmt_from_rb_fmt(uint8_t rb_fmt) {
    /* Hardware SP_2D_DST_FORMAT requires FP16 encoding when RB targets 10:10:10:2_DEST (55). */
    return (rb_fmt == 55u) ? 98u : (uint32_t)rb_fmt;
}

static m2a_status_t validate_blit_op(const struct m2a_blit_op *op) {
    if (!op || !op->dst_bo || op->width == 0u || op->height == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    bool is_clear = (op->kind == A7XX_BLIT_CLEAR_COLOR ||
                     op->kind == A7XX_BLIT_CLEAR_DEPTH_STENCIL);
    if (!is_clear && !op->src_bo) {
        return M2A_ERR_INVALID_ARG;
    }
    if (op->dst_layout && (op->dst_mip >= op->dst_layout->mip_levels ||
                           op->dst_layer >= op->dst_layout->array_layers)) {
        return M2A_ERR_INVALID_ARG;
    }
    if (!is_clear && op->src_layout && (op->src_mip >= op->src_layout->mip_levels ||
                                        op->src_layer >= op->src_layout->array_layers)) {
        return M2A_ERR_INVALID_ARG;
    }
    return M2A_OK;
}

static uint32_t resolve_pitch_bytes(const struct a7xx_tex_layout *layout, uint32_t mip,
                                    uint32_t explicit_pitch, enum a7xx_pixel_format fmt,
                                    uint32_t w_fallback) {
    if (layout) {
        return a7xx_tex_mip_pitch(layout, mip);
    }
    if (explicit_pitch > 0u) {
        return explicit_pitch;
    }
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    uint32_t raw = w_fallback * (uint32_t)(fi->cpp ? fi->cpp : 4u);
    return (raw + 63u) & ~63u;
}

m2a_status_t a7xx_blit_emit_cs(struct m2a_cs *cs,
                               struct m2a_flush_state *flush_st,
                               const struct m2a_blit_op *op) {
    m2a_status_t rc = validate_blit_op(op);
    if (rc != M2A_OK || !cs) {
        return rc != M2A_OK ? rc : M2A_ERR_INVALID_ARG;
    }

    bool is_clear = (op->kind == A7XX_BLIT_CLEAR_COLOR ||
                     op->kind == A7XX_BLIT_CLEAR_DEPTH_STENCIL);

    enum a7xx_pixel_format dst_fmt = op->dst_format != M2A_FMT_NONE
                                         ? op->dst_format
                                         : (op->dst_layout ? op->dst_layout->format : M2A_FMT_NONE);
    enum a7xx_pixel_format src_fmt = op->src_format != M2A_FMT_NONE
                                         ? op->src_format
                                         : (op->src_layout ? op->src_layout->format : dst_fmt);
    const struct a7xx_format_hw_info *dst_fi = a7xx_get_format_info(dst_fmt);
    const struct a7xx_format_hw_info *src_fi = a7xx_get_format_info(src_fmt);
    if (dst_fi->cpp == 0u || (!is_clear && src_fi->cpp == 0u)) {
        return M2A_ERR_UNSUPPORTED;
    }

    uint64_t dst_iova = op->dst_bo->iova + op->dst_offset;
    if (op->dst_layout) {
        dst_iova += a7xx_tex_surface_offset(op->dst_layout, op->dst_mip, op->dst_layer);
    }
    uint32_t dst_pitch = resolve_pitch_bytes(op->dst_layout, op->dst_mip, op->dst_pitch,
                                             dst_fmt, op->dst_x + op->width);
    if (!op->dst_layout && op->dst_bo->alloc_size > 0ULL) {
        uint64_t last_y = (uint64_t)op->dst_y + (uint64_t)(op->height - 1u);
        uint64_t row_off = last_y * (uint64_t)dst_pitch;
        uint64_t x_end = (uint64_t)(op->dst_x + op->width) * (uint64_t)dst_fi->cpp;
        uint64_t dst_end = op->dst_offset + row_off + x_end;
        if (dst_end < op->dst_offset || row_off > op->dst_bo->alloc_size ||
            dst_end > op->dst_bo->alloc_size) {
            return M2A_ERR_INVALID_ARG;
        }
    }
    bool unaligned_dst = !op->dst_layout &&
                         (((dst_iova & 0x3fULL) != 0ULL) || ((dst_pitch & 0x3fU) != 0U));
    uint32_t sw = 0u;
    uint32_t sh = 0u;
    uint64_t src_iova = 0ULL;
    uint32_t src_pitch = 0u;
    if (!is_clear) {
        sw = op->src_width ? op->src_width : op->width;
        sh = op->src_height ? op->src_height : op->height;
        src_iova = op->src_bo->iova + op->src_offset;
        if (op->src_layout) {
            src_iova += a7xx_tex_surface_offset(op->src_layout, op->src_mip, op->src_layer);
        }
        src_pitch = resolve_pitch_bytes(op->src_layout, op->src_mip, op->src_pitch,
                                        src_fmt, op->src_x + sw);
    }
    bool unaligned_src = !is_clear && !op->src_layout && op->height > 1u &&
                         ((src_fi->cpp >= 16u) ? ((src_pitch & 0x3fu) != 0u)
                                               : ((src_pitch & 0xfu) != 0u));
    uint32_t per_row_dw = (unaligned_src && unaligned_dst) ? 40u : 24u;
    if ((unaligned_dst || unaligned_src) && op->height > (UINT32_MAX - 128u) / per_row_dw) {
        return M2A_ERR_NO_MEM;
    }
    uint32_t reserve_dw = (unaligned_dst || unaligned_src)
                              ? (128u + op->height * per_row_dw)
                              : 128u;
    if (!m2a_cs_reserve(cs, reserve_dw)) {
        return M2A_ERR_NO_MEM;
    }

    /* Park BV before pre-blit flush and 2D blit commands so BV and BR never race.
     * In-RP SYSMEM clears pass flush_st == NULL and already run under CP_SET_THREAD_BR. */
    if (flush_st != NULL && !flush_st->rp_static_emitted) {
        a7xx_emit_thread_control_ex(cs, M2A_CP_SET_THREAD_BR, false, true);
    }

    /* Consume pending write-to-read hazards before sampling source or overwriting partial target. */
    if (flush_st) {
        uint32_t need = 0u;
        if (!is_clear) {
            need |= m2a_flush_consume_read(flush_st, op->src_bo,
                                           M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |
                                               M2A_FLUSH_UCHE | M2A_INVAL_UCHE);
        }
        need |= m2a_flush_consume_read(flush_st, op->dst_bo,
                                       M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH);
        if (need != M2A_FLUSH_NONE) {
            if ((need & (M2A_FLUSH_UCHE | M2A_FLUSH_BLIT_CACHE | M2A_WAIT_MEM_WRITES)) != 0u) {
                need |= M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;
            }
            a7xx_hw_emit_flush(cs, flush_st, need);
        }
        /* Standalone 2D blits outside a render pass must run with SYSMEM CCU configuration.
         * On A7XX, RB_CCU_CNTL2 is pipelined and requires only CCU clean/invalidate events (no WFI). */
        if (flush_st->ccu_mode != 1u) {
            if (flush_st->ccu_mode == 2u) {
                a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);
                a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);
                if (flush_st->gpu_busy_no_wfi ||
                    adreno_cs_gen(cs)->caps.need_wfi_after_gmem_ccu_clean) {
                    a7xx_emit_wait_for_idle(cs);
                    flush_st->gpu_busy_no_wfi = false;
                }
            } else {
                a7xx_hw_emit_flush(cs, flush_st,
                                   M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |
                                   M2A_INVAL_CCU_COLOR | M2A_INVAL_CCU_DEPTH);
            }
            adreno_emit_sysmem_ccu_cntl(cs, op->chip);
            flush_st->ccu_mode = 1u;
        }
    }

    /* Resolve destination write mask (supports partial Depth/Stencil clear on D24S8). */
    uint32_t write_mask = 0xfu;
    if (op->kind == A7XX_BLIT_CLEAR_DEPTH_STENCIL && dst_fmt == M2A_FMT_D24_UNORM_S8_UINT) {
        uint32_t ds_bits = op->aspect_mask & (A7XX_ASPECT_DEPTH | A7XX_ASPECT_STENCIL);
        if (ds_bits == A7XX_ASPECT_DEPTH) {
            write_mask = 0x7u;
        } else if (ds_bits == A7XX_ASPECT_STENCIL) {
            write_mask = 0x8u;
        }
    }

    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_2D_UNKNOWN_8C01, 0u);

    uint32_t blit_cntl = (is_clear ? (1u << 7) : 0u) |
                         (((uint32_t)dst_fi->rb_fmt & 0xffu) << 8) |
                         ((write_mask & 0xfu) << 20) |
                         (((uint32_t)dst_fi->ifmt_2d & 0x1fu) << 24);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_RB_2D_BLIT_CNTL, blit_cntl);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_GRAS_2D_BLIT_CNTL, blit_cntl);

    /* Turnip tu_clear_blit.cc:514-519 leaves NORM (bit 0) clear in SP_2D_DST_FORMAT. */
    uint32_t sp_dst_fmt = (dst_fi->is_int ? (1u << 1) : 0u) |
                          (dst_fi->is_uint ? (1u << 2) : 0u) |
                          ((sp_2d_dst_fmt_from_rb_fmt(dst_fi->rb_fmt) & 0xffu) << 3) |
                          (dst_fi->is_srgb ? (1u << 11) : 0u) |
                          ((write_mask & 0xfu) << 12);
    m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_2D_DST_FORMAT, sp_dst_fmt);

    if (is_clear) {
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_TPL1_2D_SRC_CNTL,
                           ((uint32_t)A7XX_TEX_TYPE_2D & 0x7u) << 29);

        uint32_t clear_dw[4];
        encode_clear_dwords(op, dst_fmt, clear_dw);
        m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_2D_SRC_SOLID_C0, 4u);
        for (uint32_t i = 0u; i < 4u; i++) {
            m2a_cs_emit(cs, clear_dw[i]);
        }
    } else if (!unaligned_src) {
        uint64_t aligned_src_iova = src_iova;
        uint32_t src_w = op->src_layout
                             ? (op->src_layout->width0 >> op->src_mip)
                             : (op->src_x + sw);
        uint32_t src_h = op->src_layout
                             ? (op->src_layout->height0 >> op->src_mip)
                             : (op->src_y + sh);
        if (src_w == 0u) {
            src_w = 1u;
        }
        if (src_h == 0u) {
            src_h = 1u;
        }
        if (op->src_layout) {
            const struct a7xx_format_hw_info *slfi =
                a7xx_get_format_info(op->src_layout->format);
            if (slfi && slfi->is_compressed && !src_fi->is_compressed) {
                uint32_t sbw = a7xx_fmt_block_w(slfi);
                uint32_t sbh = a7xx_fmt_block_h(slfi);
                src_w = (src_w + sbw - 1u) / sbw;
                src_h = (src_h + sbh - 1u) / sbh;
            }
        }

        uint32_t src_cntl = ((uint32_t)A7XX_TEX_TYPE_2D & 0x7u) << 29;
        if (!op->src_layout && (((aligned_src_iova & 0x3fULL) != 0ULL) || ((src_pitch & 0x3fU) != 0U))) {
            adreno_cs_gen(cs)->encode_a2d_unaligned_src(aligned_src_iova, src_fi->cpp,
                                                        (uint32_t)A7XX_TEX_TYPE_IMG_BUFFER,
                                                        &aligned_src_iova, &src_cntl, NULL);
        }
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_TPL1_2D_SRC_CNTL, src_cntl);

        uint32_t src_info = a7xx_encode_sp_ps_2d_src_info(op->src_layout, src_fmt,
                                                          op->src_mip, op->bilinear);
        uint32_t src_samples = op->src_layout ? op->src_layout->samples : 1u;
        uint32_t dst_samples = op->dst_layout ? op->dst_layout->samples : 1u;
        if (src_samples > 1u && dst_samples <= 1u && !dst_fi->is_int && !dst_fi->is_uint) {
            src_info |= (1u << 18); /* SAMPLES_AVERAGE for 2D MSAA->1x resolve */
        }
        uint32_t src_size = (src_w & 0x7fffu) | ((src_h & 0x7fffu) << 15);
        uint32_t src_pitch_reg = (src_pitch << 3) & 0x00fffff8u;

        m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_PS_2D_SRC_INFO, 5u);
        m2a_cs_emit(cs, src_info);
        m2a_cs_emit(cs, src_size);
        m2a_cs_emit64(cs, aligned_src_iova);
        m2a_cs_emit(cs, src_pitch_reg);

        uint64_t src_flag_iova = 0ULL;
        uint32_t src_flag_pitch = 0u;
        if (op->src_layout && op->src_layout->ubwc_enabled &&
            a7xx_tex_mip_tile_mode(op->src_layout, op->src_mip) != A7XX_TILE_LINEAR) {
            src_flag_iova = op->src_bo->iova + op->src_offset +
                            a7xx_tex_ubwc_offset(op->src_layout, op->src_mip, op->src_layer);
            src_flag_pitch = op->src_layout->ubwc_slices[op->src_mip].pitch;
        }
        m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_PS_2D_SRC_FLAGS, 3u);
        m2a_cs_emit64(cs, src_flag_iova);
        m2a_cs_emit(cs, (src_flag_pitch >> 6) & 0xffu);
    }

    uint32_t dst_info = a7xx_encode_rb_2d_dst_info(op->dst_layout, dst_fmt, op->dst_mip);

    if (unaligned_dst || unaligned_src) {
        if (!unaligned_dst) {
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_2D_DST_INFO, 4u);
            m2a_cs_emit(cs, dst_info);
            m2a_cs_emit64(cs, dst_iova);
            m2a_cs_emit(cs, (dst_pitch >> 6) & 0xffffu);

            uint64_t dst_flag_iova = 0ULL;
            uint32_t dst_flag_pitch = 0u;
            if (op->dst_layout && op->dst_layout->ubwc_enabled &&
                a7xx_tex_mip_tile_mode(op->dst_layout, op->dst_mip) != A7XX_TILE_LINEAR) {
                dst_flag_iova = op->dst_bo->iova + op->dst_offset +
                                a7xx_tex_ubwc_offset(op->dst_layout, op->dst_mip, op->dst_layer);
                dst_flag_pitch = op->dst_layout->ubwc_slices[op->dst_mip].pitch;
            }
            m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_2D_DST_FLAGS, 3u);
            m2a_cs_emit64(cs, dst_flag_iova);
            m2a_cs_emit(cs, (dst_flag_pitch >> 6) & 0xffu);
        }

        uint32_t row_src_info = unaligned_src
                                    ? a7xx_encode_sp_ps_2d_src_info(NULL, src_fmt, 0u, op->bilinear)
                                    : 0u;

        for (uint32_t row = 0u; row < op->height; row++) {
            uint32_t row_src_x_off = 0u;
            if (unaligned_src) {
                uint64_t row_src_va = src_iova +
                                      (uint64_t)(op->src_y + row) * (uint64_t)src_pitch +
                                      (uint64_t)op->src_x * (uint64_t)src_fi->cpp;
                uint64_t aligned_src_va = row_src_va;
                uint32_t src_cntl = 0u;
                adreno_cs_gen(cs)->encode_a2d_unaligned_src(row_src_va, src_fi->cpp,
                                                            (uint32_t)A7XX_TEX_TYPE_IMG_BUFFER,
                                                            &aligned_src_va, &src_cntl,
                                                            &row_src_x_off);
                m2a_cs_write_reg32(cs, M2A_REG_A7XX_TPL1_2D_SRC_CNTL, src_cntl);

                uint32_t row_src_size = ((row_src_x_off + sw) & 0x7fffu) | (1u << 15);
                m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_PS_2D_SRC_INFO, 5u);
                m2a_cs_emit(cs, row_src_info);
                m2a_cs_emit(cs, row_src_size);
                m2a_cs_emit64(cs, aligned_src_va);
                m2a_cs_emit(cs, 0u);

                m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_PS_2D_SRC_FLAGS, 3u);
                m2a_cs_emit64(cs, 0ULL);
                m2a_cs_emit(cs, 0u);
            }

            if (unaligned_dst) {
                uint64_t row_va = dst_iova +
                                  (uint64_t)(op->dst_y + row) * (uint64_t)dst_pitch +
                                  (uint64_t)op->dst_x * (uint64_t)dst_fi->cpp;
                uint32_t row_x = (uint32_t)((row_va & 0x3fULL) / dst_fi->cpp);
                uint64_t aligned_va = row_va & ~0x3fULL;

                m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_2D_DST_INFO, 4u);
                m2a_cs_emit(cs, dst_info);
                m2a_cs_emit64(cs, aligned_va);
                m2a_cs_emit(cs, 0u);

                m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_2D_DST_FLAGS, 3u);
                m2a_cs_emit64(cs, 0ULL);
                m2a_cs_emit(cs, 0u);

                uint32_t dst_tl = row_x & 0x3fffu;
                uint32_t dst_br = (row_x + op->width - 1u) & 0x3fffu;
                m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_2D_DST_TL, 2u);
                m2a_cs_emit(cs, dst_tl);
                m2a_cs_emit(cs, dst_br);
            } else {
                uint32_t ry = op->dst_y + row;
                uint32_t dst_tl = (op->dst_x & 0x3fffu) | ((ry & 0x3fffu) << 16);
                uint32_t dst_br = ((op->dst_x + op->width - 1u) & 0x3fffu) |
                                  ((ry & 0x3fffu) << 16);
                m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_2D_DST_TL, 2u);
                m2a_cs_emit(cs, dst_tl);
                m2a_cs_emit(cs, dst_br);
            }

            if (!is_clear) {
                if (unaligned_src) {
                    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_2D_SRC_TL_X, 4u);
                    m2a_cs_emit(cs, (row_src_x_off << 8) & 0x01ffff00u);
                    m2a_cs_emit(cs, ((row_src_x_off + sw - 1u) << 8) & 0x01ffff00u);
                    m2a_cs_emit(cs, 0u);
                    m2a_cs_emit(cs, 0u);
                } else {
                    /* GRAS_2D_SRC_* takes 8 fractional bits (shifted left by 8). */
                    uint32_t sy = ((op->src_y + row) << 8) & 0x01ffff00u;
                    m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_2D_SRC_TL_X, 4u);
                    m2a_cs_emit(cs, (op->src_x << 8) & 0x01ffff00u);
                    m2a_cs_emit(cs, ((op->src_x + sw - 1u) << 8) & 0x01ffff00u);
                    m2a_cs_emit(cs, sy);
                    m2a_cs_emit(cs, sy);
                }
            }

            /* Execute 2D blit (CP_BLIT_0_OP = BLIT_OP_SCALE = 3). */
            m2a_cs_pkt7(cs, M2A_CP_BLIT, 1u);
            m2a_cs_emit(cs, 3u);
        }
    } else {
        /* Configure destination surface registers. */
        m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_2D_DST_INFO, 4u);
        m2a_cs_emit(cs, dst_info);
        m2a_cs_emit64(cs, dst_iova);
        m2a_cs_emit(cs, (dst_pitch >> 6) & 0xffffu);

        uint64_t dst_flag_iova = 0ULL;
        uint32_t dst_flag_pitch = 0u;
        if (op->dst_layout && op->dst_layout->ubwc_enabled &&
            a7xx_tex_mip_tile_mode(op->dst_layout, op->dst_mip) != A7XX_TILE_LINEAR) {
            dst_flag_iova = op->dst_bo->iova + op->dst_offset +
                            a7xx_tex_ubwc_offset(op->dst_layout, op->dst_mip, op->dst_layer);
            dst_flag_pitch = op->dst_layout->ubwc_slices[op->dst_mip].pitch;
        }
        m2a_cs_pkt4(cs, M2A_REG_A7XX_RB_2D_DST_FLAGS, 3u);
        m2a_cs_emit64(cs, dst_flag_iova);
        m2a_cs_emit(cs, (dst_flag_pitch >> 6) & 0xffu);

        /* Destination rectangle coordinates. */
        uint32_t dst_tl = (op->dst_x & 0x3fffu) | ((op->dst_y & 0x3fffu) << 16);
        uint32_t dst_br = ((op->dst_x + op->width - 1u) & 0x3fffu) |
                          (((op->dst_y + op->height - 1u) & 0x3fffu) << 16);
        m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_2D_DST_TL, 2u);
        m2a_cs_emit(cs, dst_tl);
        m2a_cs_emit(cs, dst_br);

        if (!is_clear) {
            /* GRAS_2D_SRC_* takes 8 fractional bits (shifted left by 8). */
            m2a_cs_pkt4(cs, M2A_REG_A7XX_GRAS_2D_SRC_TL_X, 4u);
            m2a_cs_emit(cs, (op->src_x << 8) & 0x01ffff00u);
            m2a_cs_emit(cs, ((op->src_x + sw - 1u) << 8) & 0x01ffff00u);
            m2a_cs_emit(cs, (op->src_y << 8) & 0x01ffff00u);
            m2a_cs_emit(cs, ((op->src_y + sh - 1u) << 8) & 0x01ffff00u);
        }

        /* Execute 2D blit (CP_BLIT_0_OP = BLIT_OP_SCALE = 3). */
        m2a_cs_pkt7(cs, M2A_CP_BLIT, 1u);
        m2a_cs_emit(cs, 3u);
    }

    if (flush_st) {
        uint32_t write_bits = M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE;
        if (dst_fi->is_depth || dst_fi->is_stencil) {
            write_bits |= M2A_FLUSH_CCU_DEPTH | M2A_FLUSH_BLIT_CACHE;
        }
        m2a_flush_record_write(flush_st, op->dst_bo, write_bits);
    }

    if (op->flush_after) {
        uint32_t fmask = M2A_FLUSH_CCU_COLOR | M2A_FLUSH_BLIT_CACHE |
                         M2A_INVAL_CCU_COLOR | M2A_INVAL_UCHE |
                         M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;
        if (dst_fi->is_depth || dst_fi->is_stencil) {
            fmask |= M2A_FLUSH_CCU_DEPTH | M2A_INVAL_CCU_DEPTH;
        }
        a7xx_hw_emit_flush(cs, flush_st, fmask);
    } else if (flush_st) {
        flush_st->gpu_busy_no_wfi = true;
    }

    return M2A_OK;
}

void a7xx_hw_emit_blit(struct m2a_cmdbuf *cb, const struct m2a_blit_op *op) {
    if (!op) {
        return;
    }

    struct m2a_flush_state local_flush;
    struct m2a_flush_state *flush_st = cb ? m2a_cmdbuf_flush_state(cb) : NULL;
    if (!flush_st) {
        m2a_flush_state_init(&local_flush, NULL);
        flush_st = &local_flush;
    }

    if (cb) {
        if (op->src_bo && m2a_cmdbuf_attach_bo(cb, op->src_bo) != M2A_OK) {
            return;
        }
        if (op->dst_bo && m2a_cmdbuf_attach_bo(cb, op->dst_bo) != M2A_OK) {
            return;
        }
        a7xx_cb_ensure_end_flush(cb);
    }

    if (op->cs) {
        (void)a7xx_blit_emit_cs(op->cs, flush_st, op);
        return;
    }

    struct m2a_device *dev = cb ? m2a_cmdbuf_device(cb) : NULL;
    if (!cb || !dev || !op->dst_bo) {
        return;
    }

    uint64_t cs_bytes = 4096ULL;
    bool need_dst_unalign =
        !op->dst_layout &&
        (((op->dst_bo->iova + op->dst_offset) & 0x3fULL) != 0ULL || (op->dst_pitch & 0x3fU) != 0U);
    bool need_src_unalign = false;
    if (op->src_bo && !op->src_layout && op->height > 1u &&
        op->kind != A7XX_BLIT_CLEAR_COLOR && op->kind != A7XX_BLIT_CLEAR_DEPTH_STENCIL) {
        enum a7xx_pixel_format sfmt = op->src_format != M2A_FMT_NONE
                                          ? op->src_format
                                          : (op->dst_format != M2A_FMT_NONE
                                                 ? op->dst_format
                                                 : (op->dst_layout ? op->dst_layout->format
                                                                   : M2A_FMT_NONE));
        uint32_t sw = op->src_width ? op->src_width : op->width;
        uint32_t sp = resolve_pitch_bytes(NULL, 0u, op->src_pitch, sfmt, op->src_x + sw);
        need_src_unalign = ((sp & 0xfu) != 0u);
    }
    if (need_dst_unalign || need_src_unalign) {
        uint64_t need_dw = 128ULL + (uint64_t)op->height * 40ULL;
        cs_bytes = ((need_dw * 4ULL) + 4095ULL) & ~4095ULL;
    }

    uint64_t min_slice = (need_dst_unalign || need_src_unalign) ? cs_bytes : 512ULL;
    struct m2a_bo *cs_bo = NULL;
    uint64_t cs_off = 0ULL;
    uint64_t cs_cap = 0ULL;
    if (m2a_cmdbuf_cs_acquire(cb, M2A_CS_SLOT_PRIMARY, min_slice,
                              &cs_bo, &cs_off, &cs_cap) == M2A_OK && cs_bo) {
        struct m2a_cs local_cs;
        if (m2a_cs_init_slice(&local_cs, cs_bo, cs_off, cs_cap) == M2A_OK) {
            if (a7xx_blit_emit_cs(&local_cs, flush_st, op) == M2A_OK) {
                uint32_t dw = m2a_cs_dwords(&local_cs);
                if (dw > 0u) {
                    m2a_cmdbuf_cs_advance(cb, M2A_CS_SLOT_PRIMARY, cs_bo, cs_off,
                                          (uint64_t)dw * 4ULL);
                    (void)m2a_cmdbuf_add_ib_range(cb, cs_bo, cs_off, dw);
                }
            }
            m2a_bo_release(cs_bo);
            return;
        }
        m2a_bo_release(cs_bo);
        cs_bo = NULL;
    }

    if (m2a_bo_alloc(dev, cs_bytes, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) != M2A_OK) {
        return;
    }

    struct m2a_cs local_cs;
    if (m2a_cs_init(&local_cs, cs_bo) != M2A_OK) {
        m2a_bo_release(cs_bo);
        return;
    }

    if (a7xx_blit_emit_cs(&local_cs, flush_st, op) == M2A_OK && m2a_cs_dwords(&local_cs) > 0u) {
        m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&local_cs) * 4ULL,
                          M2A_CACHE_CLEAN);
        (void)m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&local_cs));
    }
    m2a_bo_release(cs_bo);
}
