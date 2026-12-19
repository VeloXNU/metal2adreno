/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno Gen 8 (A8xx / Adreno 840) generation-specific caps, remap, and HW encoders. */
#include "hw/adreno/adreno_gen.h"
#include "hw/adreno/adreno_gmem.h"
#include "hw/adreno/adreno_pm4.h"
#include "hw/adreno/adreno_pipeline.h"
#include "hw/a8xx/a8xx_regs.h"

#include <string.h>

enum {
    A8XX_GEN_FMT_8_UINT           = 0x05u,
    A8XX_GEN_FMT_16_UINT          = 0x18u,
    A8XX_GEN_FMT_32_UINT          = 0x4bu,
    A8XX_GEN_FMT_32_32_UINT       = 0x68u,
    A8XX_GEN_FMT_32_32_32_32_UINT = 0x83u,
    A8XX_GEN_TEX_TYPE_BUFFER      = 4u,
};

static uint32_t a8xx_gen_remap_reg(uint32_t reg) {
    if (reg >= 0x8010u && reg < 0x8070u) return 0x82d0u + (reg - 0x8010u); /* GRAS_CL_VIEWPORT[0..15] */
    if (reg >= 0x8070u && reg < 0x8090u) return 0x80c0u + (reg - 0x8070u); /* GRAS_CL_VIEWPORT_ZCLAMP[0..15] */
    if (reg >= 0x80b0u && reg < 0x80d0u) return 0x8240u + (reg - 0x80b0u); /* GRAS_SC_SCREEN_SCISSOR[0..15] */
    if (reg >= 0x80d0u && reg < 0x80f0u) return 0x8270u + (reg - 0x80d0u); /* GRAS_SC_VIEWPORT_SCISSOR[0..15] */
    if (reg >= 0x8400u && reg <= 0x8406u) return 0x8500u + (reg - 0x8400u); /* GRAS_A2D_* */
    if (reg >= 0x9200u && reg <= 0x920fu) return 0x9240u + (reg - 0x9200u); /* VPC_VARYING_INTERP/PS_REPL[0..7] */
    if (reg >= 0x9212u && reg <= 0x9215u) return 0x9252u + (reg - 0x9212u); /* VPC_VARYING_LM_TRANSFER_CNTL[0..3] */
    switch (reg) {
        case 0x0980u: return 0x08e7u; /* CP_ALWAYS_ON_COUNTER */
        case 0x8000u: return 0x8200u; /* GRAS_CL_CNTL */
        case 0x8001u: return 0x8201u; /* GRAS_CL_VS_CLIP_CULL_DISTANCE */
        case 0x8004u: return 0x8204u; /* GRAS_CL_ARRAY_SIZE */
        case 0x8005u: return 0x8080u; /* GRAS_CL_INTERP_CNTL */
        case 0x8006u: return 0x8205u; /* GRAS_CL_GUARDBAND_CLIP_ADJ */
        case 0x8007u: return 0x8101u; /* GRAS_LRZ_CB_CNTL */
        case 0x8008u: return 0x8206u; /* GRAS_BIN_FOVEAT */
        case 0x8090u: return 0x8209u; /* GRAS_SU_CNTL */
        case 0x8091u: return 0x820au; /* GRAS_SU_POINT_MINMAX */
        case 0x8092u: return 0x820bu; /* GRAS_SU_POINT_SIZE */
        case 0x8094u: return 0x8089u; /* GRAS_SU_DEPTH_PLANE_CNTL */
        case 0x8098u: return 0x808du; /* GRAS_SU_DEPTH_BUFFER_INFO */
        case 0x8099u: return 0x820du; /* GRAS_SU_CONSERVATIVE_RAS_CNTL */
        case 0x809bu: return 0x820eu; /* GRAS_SU_VS_SIV_CNTL */
        case 0x80a0u: return 0x8230u; /* GRAS_SC_CNTL */
        case 0x80a1u: return 0x8231u; /* GRAS_SC_BIN_CNTL */
        case 0x80a2u: return 0x8232u; /* GRAS_SC_RAS_MSAA_CNTL */
        case 0x80a3u: return 0x8233u; /* GRAS_SC_DEST_MSAA_CNTL */
        case 0x80a4u: return 0x8237u; /* GRAS_SC_MSAA_SAMPLE_POS_CNTL */
        case 0x80a7u: return 0x8207u; /* GRAS_ROTATION_CNTL */
        case 0x80afu: return 0x8234u; /* GRAS_SC_SCREEN_SCISSOR_CNTL */
        case 0x80f0u: return 0x8235u; /* GRAS_SC_WINDOW_SCISSOR_TL */
        case 0x80f1u: return 0x8236u; /* GRAS_SC_WINDOW_SCISSOR_BR */
        case 0x80f4u: return 0x8208u; /* GRAS_VRS_CONFIG */
        case 0x8100u: return 0x8212u; /* GRAS_LRZ_CNTL */
        case 0x8101u: return 0x8102u; /* GRAS_LRZ_PS_INPUT_CNTL */
        case 0x8102u: return 0x8103u; /* GRAS_LRZ_MRT_BUFFER_INFO_0 */
        case 0x8103u: return 0x8104u; /* GRAS_LRZ_BUFFER_BASE */
        case 0x8105u: return 0x8108u; /* GRAS_LRZ_BUFFER_PITCH */
        case 0x8110u: return 0x8213u; /* GRAS_MODE_CNTL */
        case 0x8113u: return 0x810fu; /* GRAS_LRZ_DEPTH_BUFFER_INFO */
        case 0x8114u: return 0x8086u; /* GRAS_SU_DEPTH_CNTL */
        case 0x8115u: return 0x8087u; /* GRAS_SU_STENCIL_CNTL */
        case 0x8116u: return 0x8088u; /* GRAS_SU_RENDER_CNTL */
        case 0x840au: return 0x8507u; /* GRAS_A2D_SCISSOR_TL */
        case 0x840bu: return 0x8508u; /* GRAS_A2D_SCISSOR_BR */
        case 0x9101u: return 0x9307u; /* VPC_VS_CLIP_CULL_CNTL */
        case 0x9104u: return 0x930au; /* VPC_VS_SIV_CNTL */
        case 0x9107u: return 0x930du; /* VPC_RAST_STREAM_CNTL */
        case 0x9108u: return 0x930eu; /* VPC_RAST_CNTL */
        case 0x9109u: return 0x930fu; /* VPC_PC_CNTL */
        case 0x910bu: return 0x90c1u; /* VPC_STEREO_RENDERING_VIEWMASK */
        case 0x910cu: return 0x931au; /* VPC_STEREO_RENDERING_CNTL */
        case 0x9216u: return 0x9304u; /* VPC_SO_CNTL */
        case 0x9236u: return 0x9310u; /* VPC_REPLACE_MODE_CNTL */
        case 0x9300u: return 0x9312u; /* VPC_ROTATION_CNTL */
        case 0x9301u: return 0x9300u; /* VPC_VS_CNTL */
        case 0x9304u: return 0x9303u; /* VPC_PS_CNTL */
        case 0x9305u: return 0x9304u; /* VPC_SO_CNTL */
        case 0x9306u: return 0x9305u; /* VPC_SO_OVERRIDE */
        case 0x9307u: return 0x9306u; /* VPC_PS_RAST_CNTL */
        case 0x9308u: return 0x9314u; /* VPC_ATTR_BUF_GMEM_SIZE */
        case 0x9309u: return 0x9315u; /* VPC_ATTR_BUF_GMEM_BASE */
        case 0x9803u: return 0x9b15u; /* PC_RESTART_INDEX */
        case 0x9804u: return 0x9b00u; /* PC_MODE_CNTL */
        case 0x9806u: return 0x9b06u; /* PC_PS_CNTL */
        case 0x9808u: return 0x9b0bu; /* PC_DGEN_SO_CNTL */
        case 0x9809u: return 0x9812u; /* PC_DGEN_RAST_CNTL */
        case 0x980au: return 0x9b08u; /* PC_DGEN_SU_CONSERVATIVE_RAS_CNTL */
        case 0x9885u: return 0x9814u; /* PC_HS_BUFFER_SIZE */
        case 0x9886u: return 0x9815u; /* PC_TF_BUFFER_SIZE */
        case 0x9b00u: return 0x9b01u; /* PC_CNTL */
        case 0x9b01u: return 0x9b02u; /* PC_VS_CNTL */
        case 0x9b07u: return 0x9b09u; /* PC_STEREO_RENDERING_CNTL */
        case 0x9b09u: return 0x9b16u; /* PC_ATTR_BUF_GMEM_SIZE */
        case 0xab21u: return 0xab07u; /* SP_WINDOW_OFFSET */
        case 0xb608u: return 0xb606u; /* TPL1_BICUBIC_WEIGHTS_TABLE_0 */
        case 0xb609u: return 0xb607u; /* TPL1_BICUBIC_WEIGHTS_TABLE_1 */
        case 0xb60au: return 0xb608u; /* TPL1_BICUBIC_WEIGHTS_TABLE_2 */
        case 0xb60bu: return 0xb609u; /* TPL1_BICUBIC_WEIGHTS_TABLE_3 */
        case 0xb60cu: return 0xb60au; /* TPL1_BICUBIC_WEIGHTS_TABLE_4 */
        default: return reg;
    }
}

static uint32_t a8xx_gen_encode_set_marker(uint32_t mode_flags) {
    uint32_t mode = mode_flags & 0xfu;
    uint32_t uses_gmem = (mode_flags & M2A_A7XX_RM_USES_GMEM) ? (1u << 7) : 0u;
    return mode | uses_gmem;
}

static uint32_t a8xx_gen_encode_vsc_bin_size(uint32_t bin_w, uint32_t bin_h) {
    return ((bin_w >> 5) & 0x3ffu) | (((bin_h >> 4) & 0x7ffu) << 16);
}

static void a8xx_gen_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    if (!cs || !m2a_cs_reserve(cs, 32u)) {
        return;
    }
    /* Upstream Mesa fd6_gmem_cache.h top-down layout for A8XX (A840: 6 CCUs, 18 MiB GMEM):
     *   bv_pos (32 KiB/CCU) -> attr (128 KiB/CCU) -> pos (64 KiB/CCU) ->
     *   color CCU (128 KiB/CCU, FULL) -> depth CCU (192 KiB/CCU, THREE_QUARTER). */
    uint32_t gmem_sz = (chip && chip->gmem_bytes) ? chip->gmem_bytes : M2A_A840_GMEM_BYTES;
    uint32_t num_ccu = M2A_A840_NUM_CCU;
    uint32_t bv_pos_sz = 32u * 1024u;
    uint32_t attr_sz   = 128u * 1024u;
    uint32_t pos_sz    = 64u * 1024u;
    uint32_t color_sz  = M2A_A840_SYSMEM_CCU_COLOR_PER;
    uint32_t depth_sz  = 192u * 1024u; /* a8xx_gen2 (Adreno 840): THREE_QUARTER (192 KiB/CCU) */
    uint32_t off = gmem_sz;
    uint32_t bv_pos_off = (off > num_ccu * bv_pos_sz) ? (off - num_ccu * bv_pos_sz) : 0u;
    off = bv_pos_off;
    uint32_t attr_off = (off > num_ccu * attr_sz) ? (off - num_ccu * attr_sz) : 0u;
    off = attr_off;
    uint32_t pos_off = (off > num_ccu * pos_sz) ? (off - num_ccu * pos_sz) : 0u;
    off = pos_off;
    uint32_t color_off = (off > num_ccu * color_sz) ? (off - num_ccu * color_sz) : 0u;
    off = color_off;
    uint32_t depth_off = (off > num_ccu * depth_sz) ? (off - num_ccu * depth_sz) : 0u;

    uint32_t ccu_cntl = ((color_off >> 12) & 0x3fffu) |
                        (0u << 14) |
                        (((depth_off >> 12) & 0x3fffu) << 16) |
                        (3u << 30);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_RB_CCU_CACHE_CNTL, ccu_cntl);

    /* VPC/PC GMEM attribute/position buffers (sysmem layout) */
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_ATTR_BUF_GMEM_SIZE, attr_sz);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_ATTR_BUF_GMEM_BASE, attr_off);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_PC_ATTR_BUF_GMEM_SIZE, attr_sz);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_POS_BUF_GMEM_SIZE, pos_sz);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_POS_BUF_GMEM_BASE, pos_off);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_PC_POS_BUF_GMEM_SIZE, pos_sz);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_BV_POS_BUF_GMEM_BASE, bv_pos_off);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_BV_POS_BUF_GMEM_SIZE, bv_pos_sz);
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_PC_BV_POS_BUF_GMEM_SIZE, bv_pos_sz);
}

static void a8xx_gen_emit_gmem_ccu_cntl(struct m2a_cs *cs, const struct a7xx_gmem_config *cfg) {
    if (!cs || !cfg || !m2a_cs_reserve(cs, 24u)) {
        return;
    }
    uint32_t num_ccu = M2A_A840_NUM_CCU;
    uint32_t bv_pos_sz = 32u * 1024u;
    uint32_t attr_sz   = 48u * 1024u;
    uint32_t pos_sz    = 24u * 1024u;
    uint32_t color_sz  = 16u * 1024u;
    uint32_t depth_sz  = 256u * 1024u;
    uint32_t gmem_sz   = cfg->total_gmem_bytes ? cfg->total_gmem_bytes : M2A_A840_GMEM_BYTES;
    uint32_t bv_pos_off = (gmem_sz > num_ccu * bv_pos_sz) ? (gmem_sz - num_ccu * bv_pos_sz) : 0u;
    uint32_t attr_off   = (bv_pos_off > num_ccu * attr_sz) ? (bv_pos_off - num_ccu * attr_sz) : 0u;
    uint32_t pos_off    = (attr_off > num_ccu * pos_sz) ? (attr_off - num_ccu * pos_sz) : 0u;
    uint32_t color_off  = cfg->ccu_color_offset
                              ? cfg->ccu_color_offset
                              : ((pos_off > num_ccu * color_sz) ? (pos_off - num_ccu * color_sz) : 0u);
    uint32_t depth_off  = (color_off > num_ccu * depth_sz) ? (color_off - num_ccu * depth_sz) : 0u;
    uint32_t ccu_cntl = ((color_off >> 12) & 0x3fffu) |
                        (3u << 14) | /* COLOR_CACHE_SIZE = EIGHTH */
                        (((depth_off >> 12) & 0x3fffu) << 16) |
                        (0u << 30);  /* DEPTH_CACHE_SIZE = FULL */
    m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_RB_CCU_CACHE_CNTL, ccu_cntl);
    if (cfg->vpc_attr_size_per_ccu > 0u) {
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_ATTR_BUF_GMEM_SIZE, attr_sz);
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_ATTR_BUF_GMEM_BASE, attr_off);
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_PC_ATTR_BUF_GMEM_SIZE, attr_sz);
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_POS_BUF_GMEM_SIZE, pos_sz);
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_POS_BUF_GMEM_BASE, pos_off);
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_PC_POS_BUF_GMEM_SIZE, pos_sz);
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_BV_POS_BUF_GMEM_SIZE, bv_pos_sz);
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_VPC_BV_POS_BUF_GMEM_BASE, bv_pos_off);
        m2a_cs_write_reg32_raw(cs, M2A_A8XX_XML_PC_BV_POS_BUF_GMEM_SIZE, bv_pos_sz);
    }
}

static void a8xx_gen_compute_gmem_budget(uint32_t total_gmem, uint32_t num_ccu,
                                         uint32_t *out_vpc_per_ccu, uint32_t *out_vpc_base,
                                         uint32_t *out_ccu_offset, uint32_t *out_usable) {
    /* A840 (a8xx_gen2 + a8xx_vpc_cache_lg, 6 CCU) GMEM top-down reservations:
     * bv_pos (32K/CCU) + attr (48K/CCU) + pos (24K/CCU) +
     * color CCU (16K/CCU, EIGHTH) + depth CCU (256K/CCU, FULL). */
    uint32_t vpc_per_ccu = M2A_A750_VPC_ATTR_SIZE_PER_CCU;
    uint32_t bv_pos = num_ccu * 32u * 1024u;
    uint32_t attr = num_ccu * 48u * 1024u;
    uint32_t pos = num_ccu * 24u * 1024u;
    uint32_t color_cache = num_ccu * 16u * 1024u;
    uint32_t depth_cache = num_ccu * 256u * 1024u;
    uint32_t total_res = bv_pos + attr + pos + color_cache + depth_cache;
    uint32_t vpc_base = total_gmem;
    uint32_t ccu_offset = total_gmem;
    uint32_t usable = total_gmem;
    if (total_gmem > total_res + 24576u) {
        uint32_t bv_pos_off = total_gmem - bv_pos;
        vpc_base = bv_pos_off - attr;
        uint32_t pos_off = vpc_base - pos;
        ccu_offset = pos_off - color_cache;
        usable = ccu_offset - depth_cache;
    } else {
        vpc_per_ccu = 0u;
        ccu_offset = (total_gmem / 4096u) * 4096u;
        usable = ccu_offset;
    }
    *out_vpc_per_ccu = vpc_per_ccu;
    *out_vpc_base = vpc_base;
    *out_ccu_offset = ccu_offset;
    *out_usable = usable;
}

static void a8xx_gen_emit_bin_control(struct m2a_cs *cs, uint32_t bin_w, uint32_t bin_h,
                                      bool binning_pass) {
    uint32_t bw = ((bin_w >> 5) & 0x3ffu);
    uint32_t bh = (((bin_h >> 4) & 0x7ffu) << 16);
    uint32_t rmode = binning_pass ? (1u << 11) : 0u;
    uint32_t bin_cntl = bw | bh | rmode | (1u << 31); /* A8XX FORCE_LRZ_WRITE_DIS */
    uint32_t bin_sz = bw | bh;
    uint32_t dim = (bin_w & 0x7fffu) | ((bin_h & 0x7fffu) << 16);
    m2a_cs_write_reg32_raw(cs, 0x8231u, bin_cntl); /* GRAS_SC_BIN_CNTL */
    m2a_cs_write_reg32_raw(cs, 0x8800u, bin_cntl); /* RB_CNTL */
    m2a_cs_write_reg32_raw(cs, 0xb304u, bin_sz);   /* TPL1_BIN_SIZE */
    m2a_cs_write_reg32_raw(cs, 0xb2d6u, bin_sz);   /* TPL1_A2D_BIN_SIZE */
    m2a_cs_write_reg32_raw(cs, 0xab06u, bin_sz);   /* SP_BIN_SIZE */
    m2a_cs_pkt4_raw(cs, 0x8930u, 8u);              /* RB_MRT_GMEM_DIMENSION[0..7] */
    for (uint32_t i = 0u; i < 8u; i++) {
        m2a_cs_emit(cs, dim);
    }
    m2a_cs_write_reg32_raw(cs, 0x8813u, dim);      /* RB_DEPTH_GMEM_DIMENSION */
    m2a_cs_write_reg32_raw(cs, 0x8814u, dim);      /* RB_STENCIL_GMEM_DIMENSION */
    m2a_cs_write_reg32_raw(cs, 0x8815u, dim);      /* RB_RESOLVE_GMEM_DIMENSION */
    m2a_cs_write_reg32_raw(cs, 0x88e6u, 0u);       /* RB_RESOLVE_GMEM_BUFFER_CNTL */
    m2a_cs_write_reg32_raw(cs, 0x88d3u, bin_sz);   /* RB_RESOLVE_CNTL_3 */
}

static void a8xx_gen_emit_rb_z_clamp(struct m2a_cs *cs, uint32_t zmin, uint32_t zmax) {
    m2a_cs_write_reg32_raw(cs, 0x88b0u, zmin);
    m2a_cs_write_reg32_raw(cs, 0x88c0u, zmax);
}

static void a8xx_gen_emit_rp_inval_all(struct m2a_cs *cs) {
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, 0x3fu);
    m2a_cs_write_reg32_raw(cs, 0xa9c0u, 1u); /* SP_CS_BINDLESS_INVALIDATE */
    m2a_cs_write_reg32_raw(cs, 0xab08u, 1u); /* SP_GFX_BINDLESS_INVALIDATE */
}

static void a8xx_gen_emit_cs_inval_state(struct m2a_cs *cs) {
    m2a_cs_write_reg32_raw(cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, (1u << 5)); /* CS_STATE */
}

static void a8xx_gen_emit_inval_tpl1_bindless(struct m2a_cs *cs) {
    if (m2a_cs_reserve(cs, 4u)) {
        m2a_cs_write_reg32_raw(cs, 0xa9c0u, 1u); /* SP_CS_BINDLESS_INVALIDATE */
        m2a_cs_write_reg32_raw(cs, 0xab08u, 1u); /* SP_GFX_BINDLESS_INVALIDATE */
    }
}

static void a8xx_gen_emit_cs_bindless_inval(struct m2a_cs *cs, uint32_t active_sets) {
    (void)active_sets;
    m2a_cs_write_reg32_raw(cs, 0xa9c0u, 1u); /* SP_CS_BINDLESS_INVALIDATE */
}

static void a8xx_gen_emit_gfx_bindless_inval(struct m2a_cs *cs) {
    if (m2a_cs_reserve(cs, 2u)) {
        m2a_cs_write_reg32_raw(cs, 0xab08u, 1u); /* SP_GFX_BINDLESS_INVALIDATE */
    }
}

static m2a_status_t a8xx_gen_emit_cso_blob(struct m2a_cs *cs, const uint32_t *blob, uint32_t dwords) {
    /* Translate pre-baked A7xx TYPE4 register headers into native A8xx registers and
     * companion regs (PC_VS_INPUT_CNTL, SP_MRT_BLEND_CNTL, RB_PS_CNTL, RB_LB_PARAM_LIMIT,
     * GRAS_RAST_CNTL, GRAS_SU_STEREO_CNTL). */
    uint32_t i = 0u;
    uint32_t vfd_attr_cnt = 0u;
    bool fs_wave_pair_ok = false;
    while (i < dwords) {
        uint32_t hdr = blob[i];
        uint32_t tag = hdr & 0xf0000000u;
        if (tag == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t cnt = hdr & 0x7fu;
            uint32_t reg = (hdr >> 8) & 0x3ffffu;
            if (i + 1u + cnt > dwords) {
                return M2A_ERR_INVALID_ARG;
            }
            if (reg == M2A_REG_A7XX_PC_RASTER_CNTL_V2 ||
                reg == M2A_REG_A7XX_VPC_VS_CLIP_CNTL_V2 ||
                reg == M2A_REG_A7XX_VPC_VS_LAYER_CNTL_V2 ||
                reg == M2A_REG_A7XX_SP_TP_SAMPLE_CONFIG) {
                i += 1u + cnt;
                continue;
            }
            if (reg == M2A_REG_A7XX_RB_Z_CLAMP_MIN && cnt == 2u) {
                if (!m2a_cs_reserve(cs, 4u)) {
                    return M2A_ERR_NO_MEM;
                }
                a8xx_gen_emit_rb_z_clamp(cs, blob[i + 1u], blob[i + 2u]);
                i += 3u;
                continue;
            }
            if (!m2a_cs_reserve(cs, 1u + cnt + 4u)) {
                return M2A_ERR_NO_MEM;
            }
            m2a_cs_pkt4_raw(cs, a8xx_gen_remap_reg(reg), cnt);
            for (uint32_t k = 0u; k < cnt; k++) {
                uint32_t v = blob[i + 1u + k];
                if (reg == M2A_REG_A7XX_RB_DEPTH_CNTL && cnt == 1u) {
                    v |= (1u << 8); /* A8XX RB_DEPTH_CNTL_O_DEPTH_01_CLAMP_EN */
                } else if (reg == M2A_REG_A7XX_GRAS_SC_CNTL && cnt == 1u) {
                    v &= ~7u; /* Gen8 GRAS_SC_CNTL has no CCUSINGLECACHELINESIZE */
                } else if (reg == M2A_REG_A7XX_HLSQ_INVALIDATE_CMD && cnt == 1u) {
                    v &= 0x3fu; /* A8XX SP_UPDATE_CNTL: VS/HS/DS/GS/FS/CS_STATE only */
                } else if (reg == M2A_REG_A7XX_HLSQ_UNKNOWN_A9AE && cnt == 1u) {
                    /* A8XX_WAVE_PAIR_ENABLE (0) dispatches two FS wave pairs together (freedreno_devices.py
                     * has_fs_wave_pair_mode = True). Safe for branchless FS (branchstack == 0) where paired
                     * waves cannot diverge; keep A8XX_WAVE_PAIR_DISABLE (1) for branching FS since Mesa 25.0.7
                     * ir3 lacks dual-wave reconvergence (jp) marking. */
                    v = (v & ~(3u << 11)) | (fs_wave_pair_ok ? 0u : (1u << 11));
                }
                m2a_cs_emit(cs, v);
            }
            if (reg == M2A_REG_A7XX_VPC_POLYGON_MODE && cnt == 1u) {
                m2a_cs_write_reg32_raw(cs, 0x8211u, blob[i + 1u]); /* GRAS_RAST_CNTL */
            } else if (reg == M2A_REG_A7XX_GRAS_SU_CNTL && cnt == 1u) {
                m2a_cs_write_reg32_raw(cs, 0x820cu, 0u);           /* GRAS_SU_STEREO_CNTL */
            } else if (reg == M2A_REG_A7XX_VFD_CONTROL_0 && cnt == 1u) {
                vfd_attr_cnt = blob[i + 1u] & 0x3fu;
            } else if (reg == M2A_REG_A7XX_VFD_CONTROL_1 && cnt == 1u) {
                uint32_t v1 = blob[i + 1u];
                uint32_t sb_cnt = (((v1 & 0xffu) != M2A_A7XX_REG_INVALID) ? 1u : 0u) +
                                  ((((v1 >> 8) & 0xffu) != M2A_A7XX_REG_INVALID) ? 1u : 0u);
                m2a_cs_write_reg32_raw(cs, 0x9b0cu,
                                       (vfd_attr_cnt & 0x3fu) | ((sb_cnt & 0x7u) << 6)); /* PC_VS_INPUT_CNTL */
            } else if (reg == M2A_REG_A7XX_SP_FS_CTRL_REG0 && cnt == 1u) {
                uint32_t fc = blob[i + 1u];
                fs_wave_pair_ok = (((fc >> 14) & 0x3fu) == 0u);
                uint32_t rb_ps = ((fc >> 26) & 1u) | (((fc >> 23) & 1u) << 1);
                m2a_cs_write_reg32_raw(cs, 0x881fu, rb_ps);        /* RB_PS_CNTL */
            } else if (reg == M2A_REG_A7XX_HLSQ_CONTROL_1_REG && cnt >= 1u) {
                m2a_cs_write_reg32_raw(cs, 0x8866u, blob[i + 1u] & 0x7u); /* RB_LB_PARAM_LIMIT */
            } else if (reg >= M2A_REG_A7XX_RB_MRT(0) &&
                       reg <= M2A_REG_A7XX_RB_MRT(M2A_A7XX_MAX_MRTS - 1u) &&
                       ((reg - M2A_REG_A7XX_RB_MRT(0)) & 7u) == 0u && cnt >= 1u) {
                uint32_t mrt_idx = (reg - M2A_REG_A7XX_RB_MRT(0)) >> 3;
                m2a_cs_write_reg32_raw(cs, 0xaa04u + mrt_idx, blob[i + 1u] & 0x783u); /* SP_MRT_BLEND_CNTL */
            } else if (cnt == 1u && blob[i + 1u] == 0u) {
                if (reg == M2A_REG_A7XX_SP_HS_CONFIG) {
                    m2a_cs_write_reg64_raw(cs, 0xa834u, 0ULL); /* SP_HS_BASE */
                } else if (reg == M2A_REG_A7XX_SP_DS_CONFIG) {
                    m2a_cs_write_reg64_raw(cs, 0xa85cu, 0ULL); /* SP_DS_BASE */
                } else if (reg == M2A_REG_A7XX_SP_GS_CONFIG) {
                    m2a_cs_write_reg64_raw(cs, 0xa88du, 0ULL); /* SP_GS_BASE */
                }
            }
            i += 1u + cnt;
        } else if (tag == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t cnt = hdr & 0x3fffu;
            if (i + 1u + cnt > dwords) {
                return M2A_ERR_INVALID_ARG;
            }
            if (!m2a_cs_reserve(cs, 1u + cnt)) {
                return M2A_ERR_NO_MEM;
            }
            for (uint32_t k = 0u; k < 1u + cnt; k++) {
                m2a_cs_emit(cs, blob[i + k]);
            }
            i += 1u + cnt;
        } else {
            if (!m2a_cs_reserve(cs, 1u)) {
                return M2A_ERR_NO_MEM;
            }
            m2a_cs_emit(cs, hdr);
            i += 1u;
        }
    }
    return M2A_OK;
}

void a8xx_pack_ibo_buf_desc64(uint32_t out_dwords[16], uint64_t iova,
                              uint64_t size_bytes, uint32_t elem_bytes) {
    if (!out_dwords) {
        return;
    }
    memset(out_dwords, 0, 16u * sizeof(uint32_t));

    uint32_t stride = elem_bytes;
    uint32_t fmt = A8XX_GEN_FMT_32_UINT;
    if (stride == 16u) {
        fmt = A8XX_GEN_FMT_32_32_32_32_UINT;
    } else if (stride == 8u) {
        fmt = A8XX_GEN_FMT_32_32_UINT;
    } else if (stride == 2u) {
        fmt = A8XX_GEN_FMT_16_UINT;
    } else if (stride == 1u) {
        fmt = A8XX_GEN_FMT_8_UINT;
    } else {
        stride = 4u;
        fmt = A8XX_GEN_FMT_32_UINT;
    }

    uint64_t elements = (size_bytes + (uint64_t)stride - 1ULL) / (uint64_t)stride;
    if (elements > 0xffffffffULL) {
        elements = 0xffffffffULL;
    }

    /* A8xx DESC_BUFFER (a8xx_descriptors.xml): A8XX_SWIZ_X = 3 */
    out_dwords[0] = (uint32_t)(iova & 0xffffffffULL);
    out_dwords[1] = (uint32_t)((iova >> 32) & 0x1ffffULL) |
                    ((uint32_t)A8XX_GEN_TEX_TYPE_BUFFER << 17) |
                    (1u << 20); /* STRUCTSIZETEXELS = 1 */
    out_dwords[2] = (uint32_t)elements;
    out_dwords[3] = (fmt & 0xffu) | (3u << 10) | (3u << 13) | (3u << 16) | (3u << 19);
}

static void a8xx_gen_pack_tex_memobj(uint32_t out_dwords[16],
                                     const struct adreno_tex_pack_params *p) {
    /* A8xx TEX_MEMOBJ_0..9 (Mesa a8xx_descriptors.xml + a8xx_enums.xml).
     * A8xx swizzle enum: IDENTITY=0, ZERO=1, ONE=2, X=3, Y=4, Z=5, W=6. */
    static const uint32_t kA8Swiz[6] = { 3u, 4u, 5u, 6u, 1u, 2u };
    uint32_t s0 = (p->swiz[0] < 6u) ? kA8Swiz[p->swiz[0]] : 0u;
    uint32_t s1 = (p->swiz[1] < 6u) ? kA8Swiz[p->swiz[1]] : 0u;
    uint32_t s2 = (p->swiz[2] < 6u) ? kA8Swiz[p->swiz[2]] : 0u;
    uint32_t s3 = (p->swiz[3] < 6u) ? kA8Swiz[p->swiz[3]] : 0u;

    memset(out_dwords, 0, 16u * sizeof(uint32_t));
    out_dwords[0] = (uint32_t)(p->base_addr & 0xffffffc0ULL);
    out_dwords[1] = (uint32_t)((p->base_addr >> 32) & 0x1ffffULL) |
                    ((p->hw_type & 0x7u) << 17) |
                    ((p->depth & 0xfffu) << 20);
    out_dwords[2] = (p->width & 0x7fffu) |
                    ((p->height & 0x7fffu) << 15) |
                    ((p->samples_log2 & 0x3u) << 30);
    out_dwords[3] = (p->hw_fmt & 0xffu) |
                    ((p->eff_swap & 0x3u) << 8) |
                    ((s0 & 0x7u) << 10) |
                    ((s1 & 0x7u) << 13) |
                    ((s2 & 0x7u) << 16) |
                    ((s3 & 0x7u) << 19);
    out_dwords[4] = (p->tile_mode & 0x3u) |
                    (p->has_ubwc ? (1u << 2) : 0u) |
                    (p->tile_all ? (1u << 4) : 0u) |
                    (p->is_srgb ? (1u << 5) : 0u);
    out_dwords[5] = (p->is_mutable ? (1u << 31) : 0u);
    out_dwords[6] = ((p->pitch * 8u) & 0xffffffu) |
                    ((p->pitchalign_val & 0xfu) << 24) |
                    ((p->mip_lvls_enc & 0xfu) << 28);
    out_dwords[7] = (uint32_t)((p->layer_size >> 12) & 0x7fffffULL);
    if (p->is_3d) {
        uint32_t min_ls = (p->min_level_size0 >> 12) & 0xfu;
        out_dwords[7] |= (min_ls << 24);
    }
    if (p->has_ubwc) {
        out_dwords[4] |= (uint32_t)(p->ubwc_addr & 0xffffffc0ULL);
        out_dwords[5] |= (uint32_t)((p->ubwc_addr >> 32) & 0x1ffffULL) |
                         (((p->ubwc_pitch >> 6) & 0xffu) << 17);
        out_dwords[8] = (uint32_t)((p->ubwc_layer_size >> 12) & 0x7fffULL) |
                        ((p->ubwc_logw & 0xfu) << 24) |
                        ((p->ubwc_logh & 0xfu) << 28);
    }
    if (!p->is_storage) {
        float clamp = p->lod_clamp;
        if (clamp < 0.0f) clamp = 0.0f;
        if (clamp > 15.996f) clamp = 15.996f;
        out_dwords[9] = (((uint32_t)(clamp * 256.0f)) & 0xfffu) << 19;
    }
}

static void a8xx_gen_pack_tex_samp16(uint32_t out_dwords[4],
                                     const struct adreno_samp_pack_params *s) {
    bool miplinear = (s->mip_filter == 2u); /* A7XX_MIPFILTER_LINEAR */
    bool mip_none  = (s->mip_filter == 0u); /* A7XX_MIPFILTER_NONE */
    out_dwords[0] = (miplinear ? 1u : 0u) |
                    (mip_none ? (1u << 1) : 0u) |
                    ((s->mag_filter & 0x3u) << 2) |
                    ((s->min_filter & 0x3u) << 4) |
                    ((s->wrap_s & 0x7u) << 6) |
                    ((s->wrap_t & 0x7u) << 9) |
                    ((s->wrap_r & 0x7u) << 12) |
                    (((uint32_t)s->bias_fx & 0x1fffu) << 16) |
                    ((s->aniso & 0x7u) << 29);

    out_dwords[1] = (s->max_lod & 0xfffu) |
                    ((s->min_lod & 0xfffu) << 12) |
                    (s->compare_enable ? ((s->compare_op & 0x7u) << 26) : 0u) |
                    (s->unnormalized_coords ? (1u << 31) : 0u);

    out_dwords[2] = (s->border_color_idx << 7);
    out_dwords[3] = 0u;
}

static void a8xx_gen_encode_a2d_unaligned_src(uint64_t src_va, uint32_t cpp,
                                              uint32_t tex_type_img_buf,
                                              uint64_t *out_aligned_va,
                                              uint32_t *out_src_cntl,
                                              uint32_t *out_x_off) {
    /* Gen8 TPL1_A2D_BLT_CNTL drops the sub-64B texel offset bits;
     * crop from the 64B-aligned row base using GRAS_A2D_SRC_X*. */
    *out_src_cntl = (tex_type_img_buf & 0x7u) << 29;
    if (out_x_off) {
        *out_x_off = (uint32_t)((src_va & 0x3fULL) / cpp);
        *out_aligned_va = src_va & ~0x3fULL;
    }
}

static const struct adreno_gen_ops g_a8xx_gen_ops = {
    .caps = {
        .gen                         = M2A_GEN_8XX,
        .max_gmem_bytes              = M2A_A840_GMEM_BYTES,
        .tile_max_w                  = 16416u,
        .tile_max_h                  = 16384u,
        .sp_tp_mode_cntl             = 0x10a2u,
        .max_fs_prefetch             = 4u,
        .gras_sc_cntl_overlap_base   = 0u,
        .force_split_auto_binning    = false,
        .has_auto_hw_binning         = true,
        .has_gmem_overlap            = true,
        .has_ubwc                    = true,
        .gmem_tile2_uses_base_iova   = false,
        .need_wfi_after_gmem_ccu_clean = false,
        .has_sp_float_cntl           = false,
        .has_bicubic_weights_in_rp   = false,
        .has_rb_88f0_8e09            = false,
        .has_rb_8e06                 = false,
        .has_sp_tp_sample_config     = false,
        .has_gpu750_vpc_magic        = false,
        .force_thread128_compute     = true,
        .implicit_fragface_ij_linear = true,
        .gras_cntl_fragface_bits     = true,
    },
    .remap_reg                 = a8xx_gen_remap_reg,
    .encode_set_marker         = a8xx_gen_encode_set_marker,
    .encode_vsc_bin_size       = a8xx_gen_encode_vsc_bin_size,
    .emit_sysmem_ccu_cntl      = a8xx_gen_emit_sysmem_ccu_cntl,
    .emit_gmem_ccu_cntl        = a8xx_gen_emit_gmem_ccu_cntl,
    .compute_gmem_budget       = a8xx_gen_compute_gmem_budget,
    .emit_bin_control          = a8xx_gen_emit_bin_control,
    .emit_rb_z_clamp           = a8xx_gen_emit_rb_z_clamp,
    .emit_rp_inval_all         = a8xx_gen_emit_rp_inval_all,
    .emit_cs_inval_state       = a8xx_gen_emit_cs_inval_state,
    .emit_inval_tpl1_bindless  = a8xx_gen_emit_inval_tpl1_bindless,
    .emit_cs_bindless_inval    = a8xx_gen_emit_cs_bindless_inval,
    .emit_gfx_bindless_inval   = a8xx_gen_emit_gfx_bindless_inval,
    .emit_cso_blob             = a8xx_gen_emit_cso_blob,
    .pack_ibo_buf_desc64       = a8xx_pack_ibo_buf_desc64,
    .pack_tex_memobj           = a8xx_gen_pack_tex_memobj,
    .pack_tex_samp16           = a8xx_gen_pack_tex_samp16,
    .encode_a2d_unaligned_src  = a8xx_gen_encode_a2d_unaligned_src,
};

const struct adreno_gen_ops *m2a_a8xx_gen_ops(void) {
    return &g_a8xx_gen_ops;
}

void a8xx_emit_sysmem_ccu_cntl(struct m2a_cs *cs, const struct m2a_chip_info *chip) {
    a8xx_gen_emit_sysmem_ccu_cntl(cs, chip);
}
