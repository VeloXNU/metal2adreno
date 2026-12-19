#include "m2a_kgsl_pack.h"
#include "hw/adreno/adreno_blit.h"
#include "hw/adreno/adreno_render.h"
#include "hw/adreno/adreno_pipeline.h"
#include "m2a/m2a.h"
#include "m2a/m2a_compiler.h"
#include "hw/adreno/adreno_texture.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Compiled for Adreno 840 (gpu_id=840) via m2a_compile_cli from minimal Metal shaders. */
static const uint32_t k_vs_tiled_a840[32] = {
    0x00000000u, 0x03000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};

static const uint32_t k_fs_sample_tex_a840[32] = {
    0x00000006u, 0x03820000u, 0x00000005u, 0x02820000u,
    0x00000102u, 0x204880f5u, 0x00000000u, 0x00000500u,
    0xe4000181u, 0xa0c89ffcu, 0x00000000u, 0x14021000u,
    0x00002000u, 0x4f308902u, 0x00000102u, 0x204880f5u,
    0x00000000u, 0x00000500u, 0xe4000005u, 0xa0c89f04u,
    0x00000000u, 0x13000000u,
};

static const uint32_t k_fs_solid_uv_a840[32] = {
    0x00000005u, 0x03820000u, 0x00000004u, 0x02820000u,
    0x3f000000u, 0xe4558002u, 0x3f800000u, 0xe4558003u,
    0x00000000u, 0x14021000u, 0x00002000u, 0x4f308902u,
    0x00000000u, 0x03000000u,
};

static const uint32_t k_vs_tiled4_a840[32] = {
    0x00000000u, 0x03000000u,
};

static const uint32_t k_fs_sample_lod_a840[32] = {
    0x00000006u, 0x03820000u, 0x00000005u, 0x02820000u,
    0x00000102u, 0x204880f5u, 0x00000000u, 0x00000500u,
    0xe4000181u, 0xa0c89ffcu, 0x00000000u, 0x14021000u,
    0x00002000u, 0x4f308a02u, 0x00000102u, 0x204880f5u,
    0x00000000u, 0x00000500u, 0xe4000805u, 0xa1489f05u,
    0x00000000u, 0x13000000u,
};

static const uint32_t k_fs_fb_fetch_add_a840[64] = {
    0x00000004u, 0x03820000u, 0x00000003u, 0x02820000u,
    0x0063c10au, 0xc02600fcu, 0x00000000u, 0x14021000u,
    0x3d800000u, 0x284cc004u, 0x00000000u, 0x200c4900u,
    0x3f000000u, 0x204cc008u, 0x3dcccccdu, 0x204cc005u,
    0x00040000u, 0x40700900u, 0x3e4ccccdu, 0x204cc006u,
    0x3e99999au, 0x204cc007u, 0x00000000u, 0x20054900u,
    0x00000000u, 0x00000500u, 0x00000000u, 0xe45500a0u,
    0xc0114001u, 0xa0489f09u, 0x20058008u, 0x7384830du,
    0x00000000u, 0x03000000u,
};

static const uint32_t k_fs_dual_src_out_a840[32] = {
    0x00000009u, 0x03820000u, 0x00000008u, 0x02820000u,
    0x3e800000u, 0xe4558002u, 0x3f800000u, 0xe4558003u,
    0x3f000000u, 0xe4558004u, 0x3e800000u, 0xe4558005u,
    0x3f400000u, 0xe4558006u, 0x3f000000u, 0xe4558007u,
    0x00000000u, 0x14021000u, 0x00002000u, 0x4f308902u,
    0x00000000u, 0x03000000u,
};

static const uint32_t k_cs_img_store_a840[64] = {
    0x00000007u, 0x03820000u, 0x00000006u, 0x02820000u,
    0x00000000u, 0x204880f5u, 0x0063c100u, 0xc02680fcu,
    0x00000000u, 0x00000500u, 0x00e78000u, 0xc0360203u,
    0x00000000u, 0x14021000u, 0x100400c0u, 0x4a1000c0u,
    0x100500c1u, 0x421000c1u, 0x200300c0u, 0x46d000c3u,
    0x200300c1u, 0x46d000c4u, 0x00003400u, 0x20488006u,
    0x00003800u, 0x20488007u, 0x00003a00u, 0x20488008u,
    0x00003c00u, 0x20488009u, 0x000000c3u, 0x42181905u,
    0x00000000u, 0x00000500u, 0x05677b00u, 0xc0208006u,
    0x00000000u, 0xfbc21000u, 0x00000000u, 0xe3ca0000u,
    0x00000000u, 0x03000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};

/* Offsets in shader_bo (128B-aligned) */
enum {
    SH_OFF_VS_TILED     = 0u,
    SH_OFF_FS_SAMPLE    = 128u,
    SH_OFF_FS_SOLID_UV  = 256u,
    SH_OFF_VS_TILED4    = 384u,
    SH_OFF_FS_SAMPLE_LOD= 512u,
    SH_OFF_FS_FBFETCH   = 640u,
    SH_OFF_FS_DUAL_SRC  = 896u,
    SH_OFF_CS_IMG_STORE = 1024u,
    SH_OFF_CS_TEX_TO_IMG = 2048u,
    SH_OFF_CS_LDIB_TO_STIB = 3072u,
};

struct tiled_vtx {
    float pos[4];
    float uv[2];
};

struct tiled_vtx4 {
    float pos[4];
    float uv[4];
};

static void fill_vs_tiled_desc(struct a7xx_vs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo;
    d->shader_offset = off;
    d->shader_bytes = 128u;
    d->full_regs = 2u;
    d->half_regs = 0u;
    d->branchstack = 0u;
    d->constlen_vec4 = 8u;
    d->merged_regs = true;
    d->vertexid_regid = M2A_A7XX_REG_INVALID;
    d->instanceid_regid = M2A_A7XX_REG_INVALID;
    d->inputs[0] = (struct a7xx_vs_input_meta){ .location = 0u, .regid = 0x00u, .compmask = 0xfu };
    d->inputs[1] = (struct a7xx_vs_input_meta){ .location = 1u, .regid = 0x04u, .compmask = 0x3u };
    d->input_count = 2u;
    d->outputs[0] = (struct a7xx_vs_output_meta){ .slot = A7XX_VAR_POS, .regid = 0x00u, .compmask = 0xfu };
    d->outputs[1] = (struct a7xx_vs_output_meta){ .slot = A7XX_VAR_VAR0, .regid = 0x04u, .compmask = 0x3u };
    d->output_count = 2u;
}

static void fill_fs_sample_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo;
    d->shader_offset = off;
    d->shader_bytes = 128u;
    d->full_regs = 2u;
    d->half_regs = 0u;
    d->branchstack = 1u;
    d->constlen_vec4 = 0u;
    d->merged_regs = true;
    d->uses_bindless_tex = true;
    d->uses_bindless_samp = true;
    d->total_in = 2u;
    for (uint32_t i = 0u; i < 7u; i++) d->ij_regid[i] = M2A_A7XX_REG_INVALID;
    d->ij_regid[0] = 0x00u;
    d->coord_regid = M2A_A7XX_REG_INVALID;
    d->zwcoord_regid = M2A_A7XX_REG_INVALID;
    d->face_regid = M2A_A7XX_REG_INVALID;
    d->samp_id_regid = M2A_A7XX_REG_INVALID;
    d->smask_in_regid = M2A_A7XX_REG_INVALID;
    d->inputs[0] = (struct a7xx_fs_input_meta){
        .slot = A7XX_VAR_VAR0, .inloc = 0u, .compmask = 0x3u, .regid = M2A_A7XX_REG_INVALID
    };
    d->input_count = 1u;
    for (uint32_t i = 0u; i < 8u; i++) d->mrt_regid[i] = M2A_A7XX_REG_INVALID;
    d->mrt_regid[0] = 0x04u;
    d->posz_regid = M2A_A7XX_REG_INVALID;
}

static void fill_fs_solid_uv_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo;
    d->shader_offset = off;
    d->shader_bytes = 128u;
    d->full_regs = 1u;
    d->half_regs = 0u;
    d->branchstack = 1u;
    d->constlen_vec4 = 0u;
    d->merged_regs = true;
    d->total_in = 2u;
    for (uint32_t i = 0u; i < 7u; i++) d->ij_regid[i] = M2A_A7XX_REG_INVALID;
    d->ij_regid[0] = 0x00u;
    d->coord_regid = M2A_A7XX_REG_INVALID;
    d->zwcoord_regid = M2A_A7XX_REG_INVALID;
    d->face_regid = M2A_A7XX_REG_INVALID;
    d->samp_id_regid = M2A_A7XX_REG_INVALID;
    d->smask_in_regid = M2A_A7XX_REG_INVALID;
    d->inputs[0] = (struct a7xx_fs_input_meta){
        .slot = A7XX_VAR_VAR0, .inloc = 0u, .compmask = 0x3u, .regid = M2A_A7XX_REG_INVALID
    };
    d->input_count = 1u;
    for (uint32_t i = 0u; i < 8u; i++) d->mrt_regid[i] = M2A_A7XX_REG_INVALID;
    d->mrt_regid[0] = 0x02u;
    d->aliased_components = 0xcu; /* rt0.zw = (0.5, 1.0) via alias.rt */
    d->posz_regid = M2A_A7XX_REG_INVALID;
}

static void fill_vs_tiled4_desc(struct a7xx_vs_desc *d, struct m2a_bo *bo, uint64_t off) {
    fill_vs_tiled_desc(d, bo, off);
    d->inputs[1].compmask = 0xfu;
    d->outputs[1].compmask = 0xfu;
}

static void fill_fs_sample_lod_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    fill_fs_sample_desc(d, bo, off);
    d->full_regs = 3u;
    d->total_in = 3u;
    d->inputs[0].compmask = 0xfu;
    d->mrt_regid[0] = 0x05u;
}

static void fill_fs_fb_fetch_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo;
    d->shader_offset = off;
    d->shader_bytes = 256u;
    d->full_regs = 5u;
    d->half_regs = 0u;
    d->branchstack = 1u;
    d->constlen_vec4 = 0u;
    d->merged_regs = true;
    d->uses_fb_fetch = true;
    d->fbfetch_mrt_mask = 0x1u;
    d->total_in = 0u;
    for (uint32_t i = 0u; i < 7u; i++) d->ij_regid[i] = M2A_A7XX_REG_INVALID;
    d->coord_regid = 0x00u;
    d->zwcoord_regid = 0x02u;
    d->fragcoord_compmask = 0x3u;
    d->face_regid = M2A_A7XX_REG_INVALID;
    d->samp_id_regid = M2A_A7XX_REG_INVALID;
    d->smask_in_regid = M2A_A7XX_REG_INVALID;
    for (uint32_t i = 0u; i < 8u; i++) d->mrt_regid[i] = M2A_A7XX_REG_INVALID;
    d->mrt_regid[0] = 0x0du;
    d->posz_regid = M2A_A7XX_REG_INVALID;
}

static void fill_fs_dual_src_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo;
    d->shader_offset = off;
    d->shader_bytes = 128u;
    d->full_regs = 1u;
    d->half_regs = 0u;
    d->branchstack = 1u;
    d->constlen_vec4 = 0u;
    d->merged_regs = true;
    d->dual_src_blend = true;
    d->total_in = 2u;
    for (uint32_t i = 0u; i < 7u; i++) d->ij_regid[i] = M2A_A7XX_REG_INVALID;
    d->ij_regid[0] = 0x00u;
    d->coord_regid = M2A_A7XX_REG_INVALID;
    d->zwcoord_regid = M2A_A7XX_REG_INVALID;
    d->face_regid = M2A_A7XX_REG_INVALID;
    d->samp_id_regid = M2A_A7XX_REG_INVALID;
    d->smask_in_regid = M2A_A7XX_REG_INVALID;
    d->inputs[0] = (struct a7xx_fs_input_meta){
        .slot = A7XX_VAR_VAR0, .inloc = 0u, .compmask = 0x3u, .regid = M2A_A7XX_REG_INVALID
    };
    d->input_count = 1u;
    for (uint32_t i = 0u; i < 8u; i++) d->mrt_regid[i] = M2A_A7XX_REG_INVALID;
    d->mrt_regid[0] = 0x02u;
    d->mrt_regid[1] = M2A_A7XX_REG_INVALID;
    d->aliased_components = 0xfcu; /* rt0.zw + rt1.xyzw via alias.rt */
    d->posz_regid = M2A_A7XX_REG_INVALID;
}

static m2a_status_t submit_cb(struct m2a_cmdbuf *cb) {
    uint64_t ep = 0ULL;
    m2a_status_t st = m2a_cmdbuf_commit(cb, &ep);
    if (st != M2A_OK) return st;
    return m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
}

static m2a_status_t alloc_tex_bo_mips(struct m2a_device *dev, enum a7xx_pixel_format fmt,
                                      uint32_t w, uint32_t h, uint32_t mips, uint32_t usage,
                                      struct a7xx_tex_layout *out_l, struct m2a_bo **out_bo) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = fmt;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = w;
    td.height = h;
    td.mip_levels = mips;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = usage;
    m2a_status_t st = a7xx_tex_layout_init(out_l, &td, chip);
    if (st != M2A_OK) return st;
    uint64_t sz = out_l->total_size < 4096ULL ? 4096ULL : out_l->total_size;
    return m2a_bo_alloc(dev, sz, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, out_bo);
}

static m2a_status_t alloc_tex_bo(struct m2a_device *dev, enum a7xx_pixel_format fmt,
                                 uint32_t w, uint32_t h, uint32_t usage,
                                 struct a7xx_tex_layout *out_l, struct m2a_bo **out_bo) {
    return alloc_tex_bo_mips(dev, fmt, w, h, 1u, usage, out_l, out_bo);
}

static uint16_t f32_to_f16_test(float f) {
    uint32_t x = 0u;
    memcpy(&x, &f, 4u);
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = (int32_t)((x >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = x & 0x7fffffu;
    if (exp <= 0) return (uint16_t)sign;
    if (exp >= 31) return (uint16_t)(sign | 0x7c00u);
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static float f16_to_f32_test(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t f;
    if (exp == 0u) {
        if (mant == 0u) f = sign;
        else {
            float v = (float)mant / 1024.0f / 16384.0f;
            return (h & 0x8000u) ? -v : v;
        }
    } else if (exp == 31u) {
        f = sign | 0x7f800000u | (mant << 13);
    } else {
        f = sign | ((exp - 15u + 127u) << 23) | (mant << 13);
    }
    float out;
    memcpy(&out, &f, 4u);
    return out;
}

static uint8_t srgb_u8_to_lin_u8(uint8_t s) {
    float x = (float)s / 255.0f;
    float lin = (x <= 0.04045f) ? (x / 12.92f) : powf((x + 0.055f) / 1.055f, 2.4f);
    int v = (int)lroundf(lin * 255.0f);
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static uint8_t lin_u8_to_srgb_u8(uint8_t l) {
    float x = (float)l / 255.0f;
    float sr = (x <= 0.0031308f) ? (12.92f * x) : (1.055f * powf(x, 1.0f / 2.4f) - 0.055f);
    int v = (int)lroundf(sr * 255.0f);
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static uint32_t fmt_bpp(enum a7xx_pixel_format fmt) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    return (fi && fi->cpp) ? fi->cpp : 4u;
}

static void fill_pattern(uint8_t *dst, uint32_t pitch, enum a7xx_pixel_format fmt,
                         uint32_t w, uint32_t h) {
    uint32_t bpp = fmt_bpp(fmt);
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *row = dst + (size_t)y * pitch;
        for (uint32_t x = 0u; x < w; x++) {
            if (bpp == 1u) {
                row[x] = (uint8_t)((x * 37u + y * 97u + (x >> 4) * 13u + (y >> 4) * 29u) & 0xffu);
            } else if (bpp == 2u) {
                if (fmt == M2A_FMT_R16_FLOAT) {
                    float vf = (float)((x * 7u + y * 13u) & 0xffu) / 255.0f;
                    uint16_t hval = f32_to_f16_test(vf);
                    memcpy(row + (size_t)x * 2u, &hval, 2u);
                } else {
                    row[x * 2u + 0u] = (uint8_t)((x * 13u + y * 7u) & 0xffu);
                    row[x * 2u + 1u] = (uint8_t)((x * 3u + y * 19u + 41u) & 0xffu);
                }
            } else if (bpp == 4u) {
                uint8_t *p = row + (size_t)x * 4u;
                p[0] = (uint8_t)((x * 13u + y * 7u) & 0xffu);
                p[1] = (uint8_t)((x * 3u + y * 19u + 41u) & 0xffu);
                p[2] = (uint8_t)(((x >> 3) * 23u + (y >> 3) * 31u + 90u) & 0xffu);
                p[3] = (uint8_t)(128u + ((x + y) & 0x7fu));
            } else if (bpp == 8u) {
                uint16_t *p = (uint16_t *)(row + (size_t)x * 8u);
                p[0] = f32_to_f16_test((float)((x * 13u + y * 7u) & 0xffu) / 255.0f);
                p[1] = f32_to_f16_test((float)((x * 3u + y * 19u + 41u) & 0xffu) / 255.0f);
                p[2] = f32_to_f16_test((float)(((x >> 3) * 23u + (y >> 3) * 31u + 90u) & 0xffu) / 255.0f);
                p[3] = f32_to_f16_test((float)(128u + ((x + y) & 0x7fu)) / 255.0f);
            } else {
                uint32_t *p = (uint32_t *)(row + (size_t)x * bpp);
                for (uint32_t k = 0u; k < bpp / 4u; k++) {
                    p[k] = ((x + k * 17u) * 0x01010101u) ^ (y * 0x1020304u);
                }
            }
        }
    }
}

static bool test_blit_roundtrip(struct m2a_device *dev, struct m2a_queue *q,
                                const char *label, enum a7xx_pixel_format fmt,
                                uint32_t w, uint32_t h, bool via_buf) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    uint32_t bpp = fmt_bpp(fmt);
    uint32_t buf_pitch = (w * bpp + 63u) & ~63u;
    uint64_t buf_bytes = (uint64_t)buf_pitch * h;
    if (buf_bytes < 4096ULL) buf_bytes = 4096ULL;

    struct a7xx_tex_layout src_l, tiled_l, dst_l;
    struct m2a_bo *src_bo = NULL, *tiled_bo = NULL, *dst_bo = NULL;
    if (via_buf) {
        if (m2a_bo_alloc(dev, buf_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &src_bo) != M2A_OK ||
            m2a_bo_alloc(dev, buf_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &dst_bo) != M2A_OK) {
            fprintf(stderr, "TILED %s: buf alloc failed\n", label);
            return false;
        }
    } else {
        if (alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR, &src_l, &src_bo) != M2A_OK ||
            alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR, &dst_l, &dst_bo) != M2A_OK) {
            fprintf(stderr, "TILED %s: lin tex alloc failed\n", label);
            return false;
        }
    }
    if (alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET, &tiled_l, &tiled_bo) != M2A_OK) {
        fprintf(stderr, "TILED %s: tiled alloc failed\n", label);
        return false;
    }

    uint32_t src_pitch = via_buf ? buf_pitch : src_l.pitch0;
    uint32_t dst_pitch = via_buf ? buf_pitch : dst_l.pitch0;
    uint8_t *src_map = (uint8_t *)m2a_bo_cpu_map(src_bo);
    uint8_t *dst_map = (uint8_t *)m2a_bo_cpu_map(dst_bo);
    uint8_t *tiled_map = (uint8_t *)m2a_bo_cpu_map(tiled_bo);
    memset(src_map, 0xaa, via_buf ? buf_bytes : src_l.total_size);
    fill_pattern(src_map, src_pitch, fmt, w, h);
    memset(dst_map, 0x55, via_buf ? buf_bytes : dst_l.total_size);
    memset(tiled_map, 0x33, tiled_l.total_size);
    m2a_bo_sync_cache(src_bo, 0ULL, via_buf ? buf_bytes : src_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(dst_bo, 0ULL, via_buf ? buf_bytes : dst_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(tiled_bo, 0ULL, tiled_l.total_size, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;

    struct m2a_blit_op up;
    memset(&up, 0, sizeof(up));
    up.kind = via_buf ? A7XX_BLIT_COPY_BUF_TO_TEX : A7XX_BLIT_COPY_TEX;
    up.chip = chip;
    up.src_bo = src_bo;
    up.src_layout = via_buf ? NULL : &src_l;
    up.src_format = fmt;
    up.src_pitch = via_buf ? src_pitch : 0u;
    up.dst_bo = tiled_bo;
    up.dst_layout = &tiled_l;
    up.dst_format = fmt;
    up.width = w;
    up.height = h;
    up.flush_after = true;
    a7xx_hw_emit_blit(cb, &up);

    struct m2a_blit_op dn;
    memset(&dn, 0, sizeof(dn));
    dn.kind = via_buf ? A7XX_BLIT_COPY_TEX_TO_BUF : A7XX_BLIT_COPY_TEX;
    dn.chip = chip;
    dn.src_bo = tiled_bo;
    dn.src_layout = &tiled_l;
    dn.src_format = fmt;
    dn.dst_bo = dst_bo;
    dn.dst_layout = via_buf ? NULL : &dst_l;
    dn.dst_format = fmt;
    dn.dst_pitch = via_buf ? dst_pitch : 0u;
    dn.width = w;
    dn.height = h;
    dn.flush_after = true;
    a7xx_hw_emit_blit(cb, &dn);

    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) {
        printf("TILED_T1 %-28s FAIL submit=%d (tm=%u mut=%d pitch=%u)\n",
               label, (int)st, (unsigned)tiled_l.tile_mode, (int)tiled_l.is_mutable, tiled_l.pitch0);
        m2a_bo_release(src_bo); m2a_bo_release(tiled_bo); m2a_bo_release(dst_bo);
        return false;
    }

    m2a_bo_sync_cache(dst_bo, 0ULL, via_buf ? buf_bytes : dst_l.total_size, M2A_CACHE_INVALIDATE);
    uint32_t mismatches = 0u;
    uint32_t first_x = 0u, first_y = 0u;
    uint32_t exp_val = 0u, act_val = 0u;
    size_t row_bytes = (size_t)w * bpp;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *er = src_map + (size_t)y * src_pitch;
        const uint8_t *ar = dst_map + (size_t)y * dst_pitch;
        if (memcmp(er, ar, row_bytes) != 0) {
            for (uint32_t x = 0u; x < w; x++) {
                if (memcmp(er + (size_t)x * bpp, ar + (size_t)x * bpp, bpp) != 0) {
                    if (mismatches == 0u) {
                        first_x = x; first_y = y;
                        memcpy(&exp_val, er + (size_t)x * bpp, bpp < 4u ? bpp : 4u);
                        memcpy(&act_val, ar + (size_t)x * bpp, bpp < 4u ? bpp : 4u);
                    }
                    mismatches++;
                }
            }
        }
    }
    printf("TILED_T1 %-28s %s tm=%u mut=%d pitch=%u mismatches=%u",
           label, mismatches == 0u ? "PASS" : "FAIL",
           (unsigned)tiled_l.tile_mode, (int)tiled_l.is_mutable, tiled_l.pitch0, mismatches);
    if (mismatches > 0u) {
        printf(" first=(%u,%u) exp=0x%08x act=0x%08x", first_x, first_y, exp_val, act_val);
    }
    printf("\n");

    m2a_bo_release(src_bo);
    m2a_bo_release(tiled_bo);
    m2a_bo_release(dst_bo);
    return mismatches == 0u;
}

static bool test_blit_unaligned_src_ex(struct m2a_device *dev, struct m2a_queue *q,
                                       const char *label, enum a7xx_pixel_format fmt,
                                       uint32_t w, uint32_t h, uint32_t src_pitch, uint32_t src_off) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    uint32_t bpp = fmt_bpp(fmt);
    uint64_t src_bytes = (uint64_t)src_off + (uint64_t)src_pitch * h;
    if (src_bytes < 4096ULL) src_bytes = 4096ULL;
    uint32_t dst_pitch = (w * bpp + 63u) & ~63u;
    uint64_t dst_bytes = (uint64_t)dst_pitch * h;
    if (dst_bytes < 4096ULL) dst_bytes = 4096ULL;

    struct a7xx_tex_layout tiled_l;
    struct m2a_bo *src_bo = NULL, *tiled_bo = NULL, *dst_bo = NULL;
    uint32_t dst_usage = (bpp == 16u) ? (M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR)
                                      : (M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET);
    if (m2a_bo_alloc(dev, src_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &src_bo) != M2A_OK ||
        m2a_bo_alloc(dev, dst_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &dst_bo) != M2A_OK ||
        alloc_tex_bo(dev, fmt, w, h, dst_usage, &tiled_l, &tiled_bo) != M2A_OK) {
        fprintf(stderr, "TILED %s: alloc failed\n", label);
        return false;
    }

    uint8_t *src_map = (uint8_t *)m2a_bo_cpu_map(src_bo);
    uint8_t *dst_map = (uint8_t *)m2a_bo_cpu_map(dst_bo);
    uint8_t *tiled_map = (uint8_t *)m2a_bo_cpu_map(tiled_bo);
    memset(src_map, 0xaa, src_bytes);
    fill_pattern(src_map + src_off, src_pitch, fmt, w, h);
    memset(dst_map, 0x55, dst_bytes);
    memset(tiled_map, 0x33, tiled_l.total_size);
    m2a_bo_sync_cache(src_bo, 0ULL, src_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(dst_bo, 0ULL, dst_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(tiled_bo, 0ULL, tiled_l.total_size, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;

    struct m2a_blit_op up;
    memset(&up, 0, sizeof(up));
    up.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
    up.chip = chip;
    up.src_bo = src_bo;
    up.src_offset = src_off;
    up.src_layout = NULL;
    up.src_format = fmt;
    up.src_pitch = src_pitch;
    up.dst_bo = tiled_bo;
    up.dst_layout = &tiled_l;
    up.dst_format = fmt;
    up.width = w;
    up.height = h;
    up.flush_after = true;
    a7xx_hw_emit_blit(cb, &up);

    struct m2a_blit_op dn;
    memset(&dn, 0, sizeof(dn));
    dn.kind = A7XX_BLIT_COPY_TEX_TO_BUF;
    dn.chip = chip;
    dn.src_bo = tiled_bo;
    dn.src_layout = &tiled_l;
    dn.src_format = fmt;
    dn.dst_bo = dst_bo;
    dn.dst_layout = NULL;
    dn.dst_format = fmt;
    dn.dst_pitch = dst_pitch;
    dn.width = w;
    dn.height = h;
    dn.flush_after = true;
    a7xx_hw_emit_blit(cb, &dn);

    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) {
        printf("TILED_T1U %-27s FAIL submit=%d (tm=%u src_p=%u off=%u)\n",
               label, (int)st, (unsigned)tiled_l.tile_mode, src_pitch, src_off);
        m2a_bo_release(src_bo); m2a_bo_release(tiled_bo); m2a_bo_release(dst_bo);
        return false;
    }

    m2a_bo_sync_cache(dst_bo, 0ULL, dst_bytes, M2A_CACHE_INVALIDATE);
    uint32_t mismatches = 0u, first_x = 0u, first_y = 0u;
    uint32_t exp_val = 0u, act_val = 0u;
    size_t row_bytes = (size_t)w * bpp;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *er = src_map + src_off + (size_t)y * src_pitch;
        const uint8_t *ar = dst_map + (size_t)y * dst_pitch;
        if (memcmp(er, ar, row_bytes) != 0) {
            for (uint32_t x = 0u; x < w; x++) {
                if (memcmp(er + (size_t)x * bpp, ar + (size_t)x * bpp, bpp) != 0) {
                    if (mismatches == 0u) {
                        first_x = x; first_y = y;
                        memcpy(&exp_val, er + (size_t)x * bpp, bpp < 4u ? bpp : 4u);
                        memcpy(&act_val, ar + (size_t)x * bpp, bpp < 4u ? bpp : 4u);
                    }
                    mismatches++;
                }
            }
        }
    }
    printf("TILED_T1U %-27s %s tm=%u src_p=%u off=%u mismatches=%u",
           label, mismatches == 0u ? "PASS" : "FAIL",
           (unsigned)tiled_l.tile_mode, src_pitch, src_off, mismatches);
    if (mismatches > 0u) {
        printf(" first=(%u,%u) exp=0x%08x act=0x%08x", first_x, first_y, exp_val, act_val);
    }
    printf("\n");

    m2a_bo_release(src_bo);
    m2a_bo_release(tiled_bo);
    m2a_bo_release(dst_bo);
    return mismatches == 0u;
}

static bool test_blit_unaligned_src(struct m2a_device *dev, struct m2a_queue *q,
                                    const char *label, enum a7xx_pixel_format fmt,
                                    uint32_t w, uint32_t h, uint32_t src_pitch) {
    return test_blit_unaligned_src_ex(dev, q, label, fmt, w, h, src_pitch, 0u);
}

static bool test_tiled_sample(struct m2a_device *dev, struct m2a_queue *q,
                              struct m2a_bo *shader_bo, const char *label,
                              enum a7xx_pixel_format fmt, uint32_t w, uint32_t h,
                              bool use_tiled, bool mutable_flag, bool via_buf) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    uint32_t bpp = fmt_bpp(fmt);
    uint32_t buf_pitch = (w * bpp + 63u) & ~63u;
    uint64_t buf_bytes = (uint64_t)buf_pitch * h;
    if (buf_bytes < 4096ULL) buf_bytes = 4096ULL;

    struct a7xx_tex_layout src_l, rt_l, ctl_l;
    struct m2a_bo *src_bo = NULL, *upload_bo = NULL, *rt_bo = NULL, *ctl_bo = NULL;
    uint32_t tex_usage = M2A_TEX_USAGE_SHADER_READ |
                         (use_tiled ? M2A_TEX_USAGE_RENDER_TARGET : M2A_TEX_USAGE_LINEAR);
    if (alloc_tex_bo(dev, fmt, w, h, tex_usage, &src_l, &src_bo) != M2A_OK) return false;
    if (!mutable_flag) {
        src_l.is_mutable = false;
    }

    if (use_tiled) {
        if (via_buf) {
            if (m2a_bo_alloc(dev, buf_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &upload_bo) != M2A_OK) return false;
        } else {
            if (alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR, &ctl_l, &upload_bo) != M2A_OK) return false;
        }
    }
    if (alloc_tex_bo(dev, M2A_FMT_RGBA8_UNORM, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &rt_l, &rt_bo) != M2A_OK) return false;
    if (use_tiled) {
        if (alloc_tex_bo(dev, M2A_FMT_RGBA8_UNORM, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &ctl_l, &ctl_bo) != M2A_OK) return false;
    }

    uint32_t up_pitch = use_tiled ? (via_buf ? buf_pitch : ctl_l.pitch0) : src_l.pitch0;
    uint8_t *up_map = (uint8_t *)m2a_bo_cpu_map(use_tiled ? upload_bo : src_bo);
    fill_pattern(up_map, up_pitch, fmt, w, h);
    m2a_bo_sync_cache(use_tiled ? upload_bo : src_bo, 0ULL,
                      use_tiled ? (via_buf ? buf_bytes : ctl_l.total_size) : src_l.total_size,
                      M2A_CACHE_CLEAN);
    memset(m2a_bo_cpu_map(rt_bo), 0x11, rt_l.total_size);
    m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_CLEAN);

    uint32_t tconst[16], samp[4];
    struct a7xx_tex_view_desc tv;
    memset(&tv, 0, sizeof(tv));
    tv.layout = &src_l;
    tv.base_iova = src_bo->iova;
    tv.mip_count = 1u;
    tv.layer_count = 1u;
    (void)a7xx_pack_tex_const64(tconst, &tv);

    struct a7xx_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.mag_filter = A7XX_TEX_FILTER_NEAREST;
    sd.min_filter = A7XX_TEX_FILTER_NEAREST;
    sd.mip_filter = A7XX_MIPFILTER_NONE;
    sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.gen = adreno_gen_ops_for_chip(chip);
    a7xx_pack_tex_samp16(samp, &sd);

    struct m2a_bo *td_bo = NULL, *sd_bo = NULL, *vb = NULL;
    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &td_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &sd_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb) != M2A_OK) {
        return false;
    }
    memset(m2a_bo_cpu_map(td_bo), 0, 4096ULL);
    memset(m2a_bo_cpu_map(sd_bo), 0, 4096ULL);
    memcpy((uint8_t *)m2a_bo_cpu_map(td_bo) + (size_t)M2A_STAGE_TEX_BASE_FS * 64u, tconst, sizeof(tconst));
    memcpy((uint8_t *)m2a_bo_cpu_map(sd_bo) + (size_t)M2A_STAGE_SAMP_BASE_FS * 16u, samp, sizeof(samp));
    m2a_bo_sync_cache(td_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(sd_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct tiled_vtx verts[4] = {
        {{-1.0f, -1.0f, 0.5f, 1.0f}, {0.0f, 0.0f}},
        {{ 1.0f, -1.0f, 0.5f, 1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, 0.5f, 1.0f}, {0.0f, 1.0f}},
        {{ 1.0f,  1.0f, 0.5f, 1.0f}, {1.0f, 1.0f}},
    };
    struct tiled_vtx tri[6] = {verts[0], verts[1], verts[2], verts[2], verts[1], verts[3]};
    memcpy(m2a_bo_cpu_map(vb), tri, sizeof(tri));
    m2a_bo_sync_cache(vb, 0ULL, sizeof(tri), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_tiled_desc(&pd.vs, shader_bo, 0ULL);
    fill_fs_sample_desc(&pd.fs, shader_bo, 128ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    if (a7xx_graphics_pipeline_bake(&pipe, &pd) != M2A_OK) return false;

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, w, h};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = sizeof(struct tiled_vtx);
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RG32_FLOAT, 16u};
    a7xx_rasterizer_cso_bake(&rast, &rd);
    a7xx_blend_cso_bake(&blend, &bd);
    a7xx_depth_stencil_cso_bake(&ds, &dsd);
    a7xx_viewport_scissor_cso_bake(&vp, &vpd);
    a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe;
    draw.rast = &rast;
    draw.blend = &blend;
    draw.ds = &ds;
    draw.vp = &vp;
    draw.vi = &vi;
    draw.vb_count = 1u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(tri), sizeof(struct tiled_vtx)};
    draw.bindless_mask = (1u << M2A_BINDLESS_SET_STAGE_TEX) | (1u << M2A_BINDLESS_SET_STAGE_SAMP);
    draw.bindless[M2A_BINDLESS_SET_STAGE_TEX] = (struct a7xx_bindless_ref){td_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draw.bindless[M2A_BINDLESS_SET_STAGE_SAMP] = (struct a7xx_bindless_ref){sd_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};
    draw.vertex_or_index_count = 6u;
    draw.instance_count = 1u;

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = w;
    rp.height = h;
    rp.color_count = 1u;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[0].clear_color[3] = 1.0f;
    rp.draws = &draw;
    rp.draw_count = 1u;
    rp.flush_after = true;
    rp.chip = chip;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;
    if (use_tiled) {
        struct m2a_blit_op up;
        memset(&up, 0, sizeof(up));
        up.kind = via_buf ? A7XX_BLIT_COPY_BUF_TO_TEX : A7XX_BLIT_COPY_TEX;
        up.chip = chip;
        up.src_bo = upload_bo;
        up.src_layout = NULL;
        up.src_format = fmt;
        up.src_pitch = up_pitch;
        up.dst_bo = src_bo;
        up.dst_layout = &src_l;
        up.dst_format = fmt;
        up.width = w;
        up.height = h;
        up.flush_after = true;
        a7xx_hw_emit_blit(cb, &up);
    }
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) {
        printf("TILED_T2 %-28s FAIL submit=%d\n", label, (int)st);
        return false;
    }

    m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
    const uint8_t *rt_map = (const uint8_t *)m2a_bo_cpu_map(rt_bo);
    uint32_t mismatches = 0u, first_x = 0u, first_y = 0u;
    uint32_t exp_px = 0u, act_px = 0u;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *sr = up_map + (size_t)y * up_pitch;
        const uint8_t *dr = rt_map + (size_t)y * rt_l.pitch0;
        for (uint32_t x = 0u; x < w; x++) {
            uint8_t exp[4] = {0, 0, 0, 255};
            int tol = 1;
            if (fmt == M2A_FMT_A8_UNORM) {
                exp[3] = sr[x];
            } else if (fmt == M2A_FMT_R8_UNORM) {
                exp[0] = sr[x];
            } else if (fmt == M2A_FMT_RG8_UNORM) {
                exp[0] = sr[x * 2u + 0u];
                exp[1] = sr[x * 2u + 1u];
            } else if (fmt == M2A_FMT_R16_FLOAT) {
                uint16_t hv = 0u;
                memcpy(&hv, sr + x * 2u, 2u);
                int iv = (int)lroundf(f16_to_f32_test(hv) * 255.0f);
                exp[0] = (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
            } else if (fmt == M2A_FMT_BGRA8_UNORM) {
                exp[0] = sr[x * 4u + 2u];
                exp[1] = sr[x * 4u + 1u];
                exp[2] = sr[x * 4u + 0u];
                exp[3] = sr[x * 4u + 3u];
            } else if (fmt == M2A_FMT_BGRA8_SRGB) {
                exp[0] = srgb_u8_to_lin_u8(sr[x * 4u + 2u]);
                exp[1] = srgb_u8_to_lin_u8(sr[x * 4u + 1u]);
                exp[2] = srgb_u8_to_lin_u8(sr[x * 4u + 0u]);
                exp[3] = sr[x * 4u + 3u];
                tol = 2;
            } else if (fmt == M2A_FMT_RGBA16_FLOAT) {
                const uint16_t *hp = (const uint16_t *)(sr + (size_t)x * 8u);
                for (uint32_t c = 0u; c < 4u; c++) {
                    int iv = (int)lroundf(f16_to_f32_test(hp[c]) * 255.0f);
                    exp[c] = (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
                }
            } else {
                memcpy(exp, sr + x * 4u, 4u);
            }
            const uint8_t *act = dr + x * 4u;
            int d0 = abs((int)exp[0] - (int)act[0]);
            int d1 = abs((int)exp[1] - (int)act[1]);
            int d2 = abs((int)exp[2] - (int)act[2]);
            int d3 = abs((int)exp[3] - (int)act[3]);
            if (d0 > tol || d1 > tol || d2 > tol || d3 > tol) {
                if (mismatches == 0u) {
                    first_x = x; first_y = y;
                    memcpy(&exp_px, exp, 4u);
                    memcpy(&act_px, act, 4u);
                }
                mismatches++;
            }
        }
    }
    printf("TILED_T2 %-28s %s tm=%u mut=%d pitch=%u mismatches=%u",
           label, mismatches == 0u ? "PASS" : "FAIL",
           (unsigned)src_l.tile_mode, (int)src_l.is_mutable, src_l.pitch0, mismatches);
    if (mismatches > 0u) {
        printf(" first=(%u,%u) exp=0x%08x act=0x%08x", first_x, first_y, exp_px, act_px);
    }
    printf("\n");

    m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo);
    m2a_bo_release(rt_bo); m2a_bo_release(src_bo);
    if (upload_bo) m2a_bo_release(upload_bo);
    if (ctl_bo) m2a_bo_release(ctl_bo);
    return mismatches == 0u;
}

static bool test_render_to_tiled_ex(struct m2a_device *dev, struct m2a_queue *q,
                                    struct m2a_bo *shader_bo, const char *label,
                                    enum a7xx_pixel_format fmt, uint32_t w, uint32_t h,
                                    enum a7xx_render_mode_pref mode, bool try_tiled) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_layout tiled_l, lin_l, ctl_l;
    struct m2a_bo *tiled_bo = NULL, *lin_bo = NULL, *ctl_bo = NULL, *vb = NULL;
    uint32_t target_usage = M2A_TEX_USAGE_RENDER_TARGET |
                            (try_tiled ? M2A_TEX_USAGE_SHADER_READ : M2A_TEX_USAGE_LINEAR);
    if (alloc_tex_bo(dev, fmt, w, h, target_usage, &tiled_l, &tiled_bo) != M2A_OK ||
        alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &lin_l, &lin_bo) != M2A_OK ||
        alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &ctl_l, &ctl_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb) != M2A_OK) {
        return false;
    }

    struct tiled_vtx verts[4] = {
        {{-1.0f, -1.0f, 0.5f, 1.0f}, {0.0f, 0.0f}},
        {{ 1.0f, -1.0f, 0.5f, 1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, 0.5f, 1.0f}, {0.0f, 1.0f}},
        {{ 1.0f,  1.0f, 0.5f, 1.0f}, {1.0f, 1.0f}},
    };
    struct tiled_vtx tri[6] = {verts[0], verts[1], verts[2], verts[2], verts[1], verts[3]};
    memcpy(m2a_bo_cpu_map(vb), tri, sizeof(tri));
    m2a_bo_sync_cache(vb, 0ULL, sizeof(tri), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_tiled_desc(&pd.vs, shader_bo, 0ULL);
    fill_fs_solid_uv_desc(&pd.fs, shader_bo, 256ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = fmt;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    if (a7xx_graphics_pipeline_bake(&pipe, &pd) != M2A_OK) return false;

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, w, h};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = sizeof(struct tiled_vtx);
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RG32_FLOAT, 16u};
    a7xx_rasterizer_cso_bake(&rast, &rd);
    a7xx_blend_cso_bake(&blend, &bd);
    a7xx_depth_stencil_cso_bake(&ds, &dsd);
    a7xx_viewport_scissor_cso_bake(&vp, &vpd);
    a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend;
    draw.ds = &ds; draw.vp = &vp; draw.vi = &vi;
    draw.vb_count = 1u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(tri), sizeof(struct tiled_vtx)};
    draw.vertex_or_index_count = 6u; draw.instance_count = 1u;

    struct m2a_render_pass rp_ctl, rp_t;
    memset(&rp_ctl, 0, sizeof(rp_ctl));
    rp_ctl.width = w; rp_ctl.height = h; rp_ctl.color_count = 1u;
    rp_ctl.colors[0].bo = ctl_bo; rp_ctl.colors[0].layout = &ctl_l; rp_ctl.colors[0].format = fmt;
    rp_ctl.colors[0].load_op = A7XX_LOAD_CLEAR; rp_ctl.colors[0].store_op = A7XX_STORE_STORE;
    rp_ctl.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp_ctl.draws = &draw; rp_ctl.draw_count = 1u; rp_ctl.flush_after = true; rp_ctl.chip = chip;

    rp_t = rp_ctl;
    rp_t.colors[0].bo = tiled_bo; rp_t.colors[0].layout = &tiled_l;
    rp_t.mode_pref = mode;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp_ctl);
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp_t);
    struct m2a_blit_op dn;
    memset(&dn, 0, sizeof(dn));
    dn.kind = A7XX_BLIT_COPY_TEX;
    dn.chip = chip;
    dn.src_bo = tiled_bo; dn.src_layout = &tiled_l; dn.src_format = fmt;
    dn.dst_bo = lin_bo; dn.dst_layout = &lin_l; dn.dst_format = fmt;
    dn.width = w; dn.height = h; dn.flush_after = true;
    a7xx_hw_emit_blit(cb, &dn);

    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) {
        printf("TILED_T3 %-28s FAIL submit=%d\n", label, (int)st);
        return false;
    }

    m2a_bo_sync_cache(ctl_bo, 0ULL, ctl_l.total_size, M2A_CACHE_INVALIDATE);
    m2a_bo_sync_cache(lin_bo, 0ULL, lin_l.total_size, M2A_CACHE_INVALIDATE);
    const uint8_t *cm = (const uint8_t *)m2a_bo_cpu_map(ctl_bo);
    const uint8_t *lm = (const uint8_t *)m2a_bo_cpu_map(lin_bo);
    uint32_t bpp = fmt_bpp(fmt);
    uint32_t mismatches = 0u, first_x = 0u, first_y = 0u;
    uint32_t exp_px = 0u, act_px = 0u;
    bool all_zero_ctl = true;
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            const uint8_t *e = cm + (size_t)y * ctl_l.pitch0 + (size_t)x * bpp;
            const uint8_t *a = lm + (size_t)y * lin_l.pitch0 + (size_t)x * bpp;
            for (uint32_t k = 0u; k < bpp; k++) {
                if (e[k] != 0u) all_zero_ctl = false;
            }
            if (memcmp(e, a, bpp) != 0) {
                if (mismatches == 0u) {
                    first_x = x; first_y = y;
                    memcpy(&exp_px, e, bpp < 4u ? bpp : 4u);
                    memcpy(&act_px, a, bpp < 4u ? bpp : 4u);
                }
                mismatches++;
            }
        }
    }
    /* Also verify mid-top & mid-bottom pixels against analytical shader output (u,v,0.5,1.0). */
    bool math_ok = !all_zero_ctl;
    if (w >= 4u && h >= 4u &&
        (fmt == M2A_FMT_BGRA8_UNORM || fmt == M2A_FMT_BGRA8_SRGB ||
         fmt == M2A_FMT_RGBA8_UNORM || fmt == M2A_FMT_RGBA16_FLOAT)) {
        const struct { uint32_t sx; uint32_t sy; } pts[2] = {
            { w / 2u, h / 4u },
            { w / 2u, (h * 3u) / 4u },
        };
        for (uint32_t p = 0u; p < 2u; p++) {
            uint32_t sx = pts[p].sx, sy = pts[p].sy;
            float u = ((float)sx + 0.5f) / (float)w;
            float v = ((float)sy + 0.5f) / (float)h;
            uint8_t exp_r = (uint8_t)lroundf(u * 255.0f);
            uint8_t exp_g = (uint8_t)lroundf(v * 255.0f);
            uint8_t exp_b = 128u;
            if (fmt == M2A_FMT_BGRA8_SRGB) {
                exp_r = lin_u8_to_srgb_u8(exp_r);
                exp_g = lin_u8_to_srgb_u8(exp_g);
                exp_b = lin_u8_to_srgb_u8(exp_b);
            }
            const uint8_t *ap = lm + (size_t)sy * lin_l.pitch0 + (size_t)sx * bpp;
            uint8_t ar, ag, ab, aa;
            if (fmt == M2A_FMT_RGBA16_FLOAT) {
                const uint16_t *hp = (const uint16_t *)ap;
                ar = (uint8_t)lroundf(f16_to_f32_test(hp[0]) * 255.0f);
                ag = (uint8_t)lroundf(f16_to_f32_test(hp[1]) * 255.0f);
                ab = (uint8_t)lroundf(f16_to_f32_test(hp[2]) * 255.0f);
                aa = (uint8_t)lroundf(f16_to_f32_test(hp[3]) * 255.0f);
            } else if (fmt == M2A_FMT_BGRA8_UNORM || fmt == M2A_FMT_BGRA8_SRGB) {
                ab = ap[0]; ag = ap[1]; ar = ap[2]; aa = ap[3];
            } else {
                ar = ap[0]; ag = ap[1]; ab = ap[2]; aa = ap[3];
            }
            if (abs((int)ar - (int)exp_r) > 3 || abs((int)ag - (int)exp_g) > 3 ||
                abs((int)ab - (int)exp_b) > 3 || abs((int)aa - 255) > 2) {
                math_ok = false;
                if (mismatches == 0u) {
                    first_x = sx; first_y = sy;
                    exp_px = (uint32_t)exp_r | ((uint32_t)exp_g << 8) | ((uint32_t)exp_b << 16) | 0xff000000u;
                    act_px = (uint32_t)ar | ((uint32_t)ag << 8) | ((uint32_t)ab << 16) | ((uint32_t)aa << 24);
                }
                mismatches++;
            }
        }
    }
    bool pass = (mismatches == 0u && math_ok);
    printf("TILED_T3 %-28s %s tm=%u mode=%d pitch=%u mismatches=%u",
           label, pass ? "PASS" : "FAIL",
           (unsigned)tiled_l.tile_mode, (int)mode, tiled_l.pitch0, mismatches);
    if (!pass) {
        printf(" all0=%d first=(%u,%u) exp=0x%08x act=0x%08x",
               (int)all_zero_ctl, first_x, first_y, exp_px, act_px);
    }
    printf("\n");

    m2a_bo_release(vb); m2a_bo_release(tiled_bo); m2a_bo_release(lin_bo); m2a_bo_release(ctl_bo);
    return pass;
}

static bool test_render_to_tiled(struct m2a_device *dev, struct m2a_queue *q,
                                 struct m2a_bo *shader_bo, const char *label,
                                 enum a7xx_pixel_format fmt, uint32_t w, uint32_t h,
                                 enum a7xx_render_mode_pref mode) {
    return test_render_to_tiled_ex(dev, q, shader_bo, label, fmt, w, h, mode, true);
}

static bool test_astc4x4_sample(struct m2a_device *dev, struct m2a_queue *q,
                                 struct m2a_bo *shader_bo, const char *label,
                                 uint32_t w, uint32_t h, bool try_tiled, bool mutable_flag) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_layout src_l, rt_l;
    struct m2a_bo *src_bo = NULL, *rt_bo = NULL;
    uint32_t tex_usage = M2A_TEX_USAGE_SHADER_READ | (try_tiled ? 0u : M2A_TEX_USAGE_LINEAR);
    if (alloc_tex_bo(dev, M2A_FMT_ASTC_4x4_LDR, w, h, tex_usage, &src_l, &src_bo) != M2A_OK) return false;
    if (!mutable_flag) src_l.is_mutable = false;
    if (alloc_tex_bo(dev, M2A_FMT_RGBA8_UNORM, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &rt_l, &rt_bo) != M2A_OK) {
        m2a_bo_release(src_bo);
        return false;
    }

    uint32_t nbx = (w + 3u) / 4u;
    uint32_t nby = (h + 3u) / 4u;
    if (src_l.tile_mode == A7XX_TILE_LINEAR) {
        uint8_t *src_map = (uint8_t *)m2a_bo_cpu_map(src_bo);
        memset(src_map, 0, src_l.total_size);
        for (uint32_t by = 0u; by < nby; by++) {
            uint8_t *row = src_map + (size_t)by * src_l.pitch0;
            for (uint32_t bx = 0u; bx < nbx; bx++) {
                uint8_t *blk = row + (size_t)bx * 16u;
                uint8_t r8 = (uint8_t)((bx * 19u + 23u) & 0xffu);
                uint8_t g8 = (uint8_t)((by * 31u + 41u) & 0xffu);
                uint8_t b8 = (uint8_t)(((bx ^ by) * 13u + 61u) & 0xffu);
                uint16_t r16 = (uint16_t)((uint32_t)r8 * 257u);
                uint16_t g16 = (uint16_t)((uint32_t)g8 * 257u);
                uint16_t b16 = (uint16_t)((uint32_t)b8 * 257u);
                uint16_t a16 = 0xffffu;
                static const uint8_t kVoidHdr[8] = {0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
                memcpy(blk, kVoidHdr, 8u);
                memcpy(blk + 8u, &r16, 2u);
                memcpy(blk + 10u, &g16, 2u);
                memcpy(blk + 12u, &b16, 2u);
                memcpy(blk + 14u, &a16, 2u);
            }
        }
        m2a_bo_sync_cache(src_bo, 0ULL, src_l.total_size, M2A_CACHE_CLEAN);
    }
    memset(m2a_bo_cpu_map(rt_bo), 0x11, rt_l.total_size);
    m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_CLEAN);

    uint32_t tconst[16], samp[4];
    struct a7xx_tex_view_desc tv;
    memset(&tv, 0, sizeof(tv));
    tv.layout = &src_l;
    tv.base_iova = src_bo->iova;
    tv.mip_count = 1u;
    tv.layer_count = 1u;
    (void)a7xx_pack_tex_const64(tconst, &tv);

    struct a7xx_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.mag_filter = A7XX_TEX_FILTER_NEAREST;
    sd.min_filter = A7XX_TEX_FILTER_NEAREST;
    sd.mip_filter = A7XX_MIPFILTER_NONE;
    sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.gen = adreno_gen_ops_for_chip(chip);
    a7xx_pack_tex_samp16(samp, &sd);

    struct m2a_bo *td_bo = NULL, *sd_bo = NULL, *vb = NULL;
    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &td_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &sd_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb) != M2A_OK) {
        m2a_bo_release(rt_bo); m2a_bo_release(src_bo);
        return false;
    }
    memset(m2a_bo_cpu_map(td_bo), 0, 4096ULL);
    memset(m2a_bo_cpu_map(sd_bo), 0, 4096ULL);
    memcpy((uint8_t *)m2a_bo_cpu_map(td_bo) + (size_t)M2A_STAGE_TEX_BASE_FS * 64u, tconst, sizeof(tconst));
    memcpy((uint8_t *)m2a_bo_cpu_map(sd_bo) + (size_t)M2A_STAGE_SAMP_BASE_FS * 16u, samp, sizeof(samp));
    m2a_bo_sync_cache(td_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(sd_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct tiled_vtx verts[4] = {
        {{-1.0f, -1.0f, 0.5f, 1.0f}, {0.0f, 0.0f}},
        {{ 1.0f, -1.0f, 0.5f, 1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, 0.5f, 1.0f}, {0.0f, 1.0f}},
        {{ 1.0f,  1.0f, 0.5f, 1.0f}, {1.0f, 1.0f}},
    };
    struct tiled_vtx tri[6] = {verts[0], verts[1], verts[2], verts[2], verts[1], verts[3]};
    memcpy(m2a_bo_cpu_map(vb), tri, sizeof(tri));
    m2a_bo_sync_cache(vb, 0ULL, sizeof(tri), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_tiled_desc(&pd.vs, shader_bo, 0ULL);
    fill_fs_sample_desc(&pd.fs, shader_bo, 128ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    if (a7xx_graphics_pipeline_bake(&pipe, &pd) != M2A_OK) return false;

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, w, h};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = sizeof(struct tiled_vtx);
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RG32_FLOAT, 16u};
    a7xx_rasterizer_cso_bake(&rast, &rd);
    a7xx_blend_cso_bake(&blend, &bd);
    a7xx_depth_stencil_cso_bake(&ds, &dsd);
    a7xx_viewport_scissor_cso_bake(&vp, &vpd);
    a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe;
    draw.rast = &rast;
    draw.blend = &blend;
    draw.ds = &ds;
    draw.vp = &vp;
    draw.vi = &vi;
    draw.vb_count = 1u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(tri), sizeof(struct tiled_vtx)};
    draw.bindless_mask = (1u << M2A_BINDLESS_SET_STAGE_TEX) | (1u << M2A_BINDLESS_SET_STAGE_SAMP);
    draw.bindless[M2A_BINDLESS_SET_STAGE_TEX] = (struct a7xx_bindless_ref){td_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draw.bindless[M2A_BINDLESS_SET_STAGE_SAMP] = (struct a7xx_bindless_ref){sd_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};
    draw.vertex_or_index_count = 6u;
    draw.instance_count = 1u;

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = w;
    rp.height = h;
    rp.color_count = 1u;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[0].clear_color[3] = 1.0f;
    rp.draws = &draw;
    rp.draw_count = 1u;
    rp.flush_after = true;
    rp.chip = chip;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) {
        printf("TILED_ASTC %-28s FAIL submit=%d\n", label, (int)st);
        return false;
    }

    m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
    const uint8_t *rt_map = (const uint8_t *)m2a_bo_cpu_map(rt_bo);
    uint32_t mismatches = 0u, first_x = 0u, first_y = 0u;
    uint32_t exp_px = 0u, act_px = 0u;
    for (uint32_t y = 0u; y < h; y++) {
        uint32_t by = y / 4u;
        const uint8_t *dr = rt_map + (size_t)y * rt_l.pitch0;
        for (uint32_t x = 0u; x < w; x++) {
            uint32_t bx = x / 4u;
            uint8_t exp[4] = {
                (uint8_t)((bx * 19u + 23u) & 0xffu),
                (uint8_t)((by * 31u + 41u) & 0xffu),
                (uint8_t)(((bx ^ by) * 13u + 61u) & 0xffu),
                255u,
            };
            const uint8_t *act = dr + x * 4u;
            int d0 = abs((int)exp[0] - (int)act[0]);
            int d1 = abs((int)exp[1] - (int)act[1]);
            int d2 = abs((int)exp[2] - (int)act[2]);
            int d3 = abs((int)exp[3] - (int)act[3]);
            if (d0 > 1 || d1 > 1 || d2 > 1 || d3 > 1) {
                if (mismatches == 0u) {
                    first_x = x; first_y = y;
                    memcpy(&exp_px, exp, 4u);
                    memcpy(&act_px, act, 4u);
                }
                mismatches++;
            }
        }
    }
    printf("TILED_ASTC %-28s %s tm=%u mut=%d pitch=%u mismatches=%u",
           label, mismatches == 0u ? "PASS" : "FAIL",
           (unsigned)src_l.tile_mode, (int)src_l.is_mutable, src_l.pitch0, mismatches);
    if (mismatches > 0u) {
        printf(" first=(%u,%u) exp=0x%08x act=0x%08x", first_x, first_y, exp_px, act_px);
    }
    printf("\n");

    m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo);
    m2a_bo_release(rt_bo); m2a_bo_release(src_bo);
    return mismatches == 0u;
}

static bool test_tiled_mip_sample(struct m2a_device *dev, struct m2a_queue *q,
                                  struct m2a_bo *shader_bo, const char *label,
                                  enum a7xx_pixel_format fmt, uint32_t w, uint32_t h,
                                  uint32_t mips) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    uint32_t bpp = fmt_bpp(fmt);
    struct a7xx_tex_layout src_l, rt_l;
    struct m2a_bo *src_bo = NULL, *up_bo = NULL, *rt_bo = NULL;
    if (alloc_tex_bo_mips(dev, fmt, w, h, mips, M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET, &src_l, &src_bo) != M2A_OK) return false;
    uint32_t up_pitch = (w * bpp + 63u) & ~63u;
    uint64_t up_bytes = (uint64_t)up_pitch * h;
    if (up_bytes < 4096ULL) up_bytes = 4096ULL;
    if (m2a_bo_alloc(dev, up_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &up_bo) != M2A_OK) {
        m2a_bo_release(src_bo); return false;
    }

    struct m2a_bo *td_bo = NULL, *sd_bo = NULL, *vb = NULL;
    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &td_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &sd_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb) != M2A_OK) {
        return false;
    }
    uint32_t tconst[16], samp[4];
    struct a7xx_tex_view_desc tv;
    memset(&tv, 0, sizeof(tv));
    tv.layout = &src_l;
    tv.base_iova = src_bo->iova;
    tv.mip_count = mips;
    tv.layer_count = 1u;
    (void)a7xx_pack_tex_const64(tconst, &tv);
    struct a7xx_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.mag_filter = A7XX_TEX_FILTER_NEAREST;
    sd.min_filter = A7XX_TEX_FILTER_NEAREST;
    sd.mip_filter = A7XX_MIPFILTER_NEAREST;
    sd.min_lod = 0.0f;
    sd.max_lod = (float)(mips - 1u);
    sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.gen = adreno_gen_ops_for_chip(chip);
    a7xx_pack_tex_samp16(samp, &sd);
    memset(m2a_bo_cpu_map(td_bo), 0, 4096ULL);
    memset(m2a_bo_cpu_map(sd_bo), 0, 4096ULL);
    memcpy((uint8_t *)m2a_bo_cpu_map(td_bo) + (size_t)M2A_STAGE_TEX_BASE_FS * 64u, tconst, sizeof(tconst));
    memcpy((uint8_t *)m2a_bo_cpu_map(sd_bo) + (size_t)M2A_STAGE_SAMP_BASE_FS * 16u, samp, sizeof(samp));
    m2a_bo_sync_cache(td_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(sd_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_tiled4_desc(&pd.vs, shader_bo, SH_OFF_VS_TILED4);
    fill_fs_sample_lod_desc(&pd.fs, shader_bo, SH_OFF_FS_SAMPLE_LOD);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    if (a7xx_graphics_pipeline_bake(&pipe, &pd) != M2A_OK) return false;

    struct a7xx_rasterizer_cso rast; struct a7xx_blend_cso blend; struct a7xx_depth_stencil_cso ds; struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu}; bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = sizeof(struct tiled_vtx4);
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    a7xx_rasterizer_cso_bake(&rast, &rd); a7xx_blend_cso_bake(&blend, &bd);
    a7xx_depth_stencil_cso_bake(&ds, &dsd); a7xx_vertex_input_cso_bake(&vi, &vid);

    bool ok = true;
    for (uint32_t m = 0u; m < mips; m++) {
        uint32_t mw = w >> m; if (!mw) mw = 1u;
        uint32_t mh = h >> m; if (!mh) mh = 1u;
        uint32_t m_up_pitch = (mw * bpp + 63u) & ~63u;
        uint8_t *up_map = (uint8_t *)m2a_bo_cpu_map(up_bo);
        fill_pattern(up_map, m_up_pitch, fmt, mw, mh);
        m2a_bo_sync_cache(up_bo, 0ULL, (uint64_t)m_up_pitch * mh, M2A_CACHE_CLEAN);

        if (alloc_tex_bo(dev, M2A_FMT_RGBA8_UNORM, mw, mh, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &rt_l, &rt_bo) != M2A_OK) return false;
        memset(m2a_bo_cpu_map(rt_bo), 0x11, rt_l.total_size);
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_CLEAN);

        struct tiled_vtx4 verts[4] = {
            {{-1.0f, -1.0f, 0.5f, 1.0f}, {0.0f, 0.0f, (float)m, 0.0f}},
            {{ 1.0f, -1.0f, 0.5f, 1.0f}, {1.0f, 0.0f, (float)m, 0.0f}},
            {{-1.0f,  1.0f, 0.5f, 1.0f}, {0.0f, 1.0f, (float)m, 0.0f}},
            {{ 1.0f,  1.0f, 0.5f, 1.0f}, {1.0f, 1.0f, (float)m, 0.0f}},
        };
        struct tiled_vtx4 tri[6] = {verts[0], verts[1], verts[2], verts[2], verts[1], verts[3]};
        memcpy(m2a_bo_cpu_map(vb), tri, sizeof(tri));
        m2a_bo_sync_cache(vb, 0ULL, sizeof(tri), M2A_CACHE_CLEAN);

        struct a7xx_viewport_scissor_cso vp;
        struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
        vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)mw, (float)mh, 0.0f, 1.0f};
        vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, mw, mh};
        a7xx_viewport_scissor_cso_bake(&vp, &vpd);

        struct a7xx_render_draw_cmd draw;
        memset(&draw, 0, sizeof(draw));
        draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend; draw.ds = &ds; draw.vp = &vp; draw.vi = &vi;
        draw.vb_count = 1u;
        draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(tri), sizeof(struct tiled_vtx4)};
        draw.bindless_mask = (1u << M2A_BINDLESS_SET_STAGE_TEX) | (1u << M2A_BINDLESS_SET_STAGE_SAMP);
        draw.bindless[M2A_BINDLESS_SET_STAGE_TEX] = (struct a7xx_bindless_ref){td_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
        draw.bindless[M2A_BINDLESS_SET_STAGE_SAMP] = (struct a7xx_bindless_ref){sd_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};
        draw.vertex_or_index_count = 6u; draw.instance_count = 1u;

        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = mw; rp.height = mh; rp.color_count = 1u;
        rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.colors[0].clear_color[3] = 1.0f;
        rp.draws = &draw; rp.draw_count = 1u; rp.flush_after = true; rp.chip = chip;

        struct m2a_cmdbuf *cb = NULL;
        if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;
        struct m2a_blit_op up;
        memset(&up, 0, sizeof(up));
        up.kind = A7XX_BLIT_COPY_BUF_TO_TEX; up.chip = chip;
        up.src_bo = up_bo; up.src_format = fmt; up.src_pitch = m_up_pitch;
        up.dst_bo = src_bo; up.dst_layout = &src_l; up.dst_format = fmt; up.dst_mip = m;
        up.width = mw; up.height = mh; up.flush_after = true;
        a7xx_hw_emit_blit(cb, &up);
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        m2a_status_t st = submit_cb(cb);
        m2a_cmdbuf_release(cb);
        if (st != M2A_OK) {
            printf("TILED_MIP %-27s mip=%u FAIL submit=%d\n", label, m, (int)st);
            m2a_bo_release(rt_bo); ok = false; continue;
        }
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
        const uint8_t *dr = (const uint8_t *)m2a_bo_cpu_map(rt_bo);
        uint32_t mismatches = 0u, first_x = 0u, first_y = 0u, exp_px = 0u, act_px = 0u;
        for (uint32_t y = 0u; y < mh; y++) {
            const uint8_t *sr = up_map + (size_t)y * m_up_pitch;
            const uint8_t *ar = dr + (size_t)y * rt_l.pitch0;
            for (uint32_t x = 0u; x < mw; x++) {
                uint8_t exp[4] = {0, 0, 0, 255};
                if (fmt == M2A_FMT_R8_UNORM) exp[0] = sr[x];
                else { exp[0] = sr[x*4+2]; exp[1] = sr[x*4+1]; exp[2] = sr[x*4+0]; exp[3] = sr[x*4+3]; }
                const uint8_t *act = ar + x * 4u;
                if (abs((int)exp[0]-(int)act[0])>1 || abs((int)exp[1]-(int)act[1])>1 ||
                    abs((int)exp[2]-(int)act[2])>1 || abs((int)exp[3]-(int)act[3])>1) {
                    if (mismatches == 0u) { first_x = x; first_y = y; memcpy(&exp_px, exp, 4u); memcpy(&act_px, act, 4u); }
                    mismatches++;
                }
            }
        }
        printf("TILED_MIP %-27s m=%u (%ux%u) %s tm=%u mismatches=%u",
               label, m, mw, mh, mismatches == 0u ? "PASS" : "FAIL",
               (unsigned)a7xx_tex_mip_tile_mode(&src_l, m), mismatches);
        if (mismatches > 0u) printf(" first=(%u,%u) exp=0x%08x act=0x%08x", first_x, first_y, exp_px, act_px);
        printf("\n");
        if (mismatches > 0u) ok = false;
        m2a_bo_release(rt_bo);
    }
    m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo);
    m2a_bo_release(up_bo); m2a_bo_release(src_bo);
    return ok;
}

static bool test_astc_weighted_sample(struct m2a_device *dev, struct m2a_queue *q,
                                      struct m2a_bo *shader_bo, const char *label,
                                      enum a7xx_pixel_format fmt, uint32_t w, uint32_t h,
                                      uint32_t bw, uint32_t bh,
                                      const uint8_t blk[16], const uint32_t *exp_blk_px) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_layout src_l, rt_l;
    struct m2a_bo *src_bo = NULL, *rt_bo = NULL;
    if (alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR, &src_l, &src_bo) != M2A_OK) return false;
    if (alloc_tex_bo(dev, M2A_FMT_RGBA8_UNORM, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &rt_l, &rt_bo) != M2A_OK) {
        m2a_bo_release(src_bo); return false;
    }
    uint32_t nbx = (w + bw - 1u) / bw, nby = (h + bh - 1u) / bh;
    uint8_t *src_map = (uint8_t *)m2a_bo_cpu_map(src_bo);
    memset(src_map, 0, src_l.total_size);
    for (uint32_t by = 0u; by < nby; by++) {
        uint8_t *row = src_map + (size_t)by * src_l.pitch0;
        for (uint32_t bx = 0u; bx < nbx; bx++) {
            memcpy(row + (size_t)bx * 16u, blk, 16u);
        }
    }
    m2a_bo_sync_cache(src_bo, 0ULL, src_l.total_size, M2A_CACHE_CLEAN);
    memset(m2a_bo_cpu_map(rt_bo), 0x11, rt_l.total_size);
    m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_CLEAN);

    uint32_t tconst[16], samp[4];
    struct a7xx_tex_view_desc tv; memset(&tv, 0, sizeof(tv));
    tv.layout = &src_l; tv.base_iova = src_bo->iova; tv.mip_count = 1u; tv.layer_count = 1u;
    (void)a7xx_pack_tex_const64(tconst, &tv);
    struct a7xx_sampler_desc sd; memset(&sd, 0, sizeof(sd));
    sd.mag_filter = A7XX_TEX_FILTER_NEAREST; sd.min_filter = A7XX_TEX_FILTER_NEAREST;
    sd.mip_filter = A7XX_MIPFILTER_NONE;
    sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE; sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE; sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.gen = adreno_gen_ops_for_chip(chip);
    a7xx_pack_tex_samp16(samp, &sd);

    struct m2a_bo *td_bo = NULL, *sd_bo = NULL, *vb = NULL;
    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &td_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &sd_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb) != M2A_OK) return false;
    memset(m2a_bo_cpu_map(td_bo), 0, 4096ULL); memset(m2a_bo_cpu_map(sd_bo), 0, 4096ULL);
    memcpy((uint8_t *)m2a_bo_cpu_map(td_bo) + (size_t)M2A_STAGE_TEX_BASE_FS * 64u, tconst, sizeof(tconst));
    memcpy((uint8_t *)m2a_bo_cpu_map(sd_bo) + (size_t)M2A_STAGE_SAMP_BASE_FS * 16u, samp, sizeof(samp));
    m2a_bo_sync_cache(td_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(sd_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct tiled_vtx verts[4] = {
        {{-1.0f, -1.0f, 0.5f, 1.0f}, {0.0f, 0.0f}}, {{1.0f, -1.0f, 0.5f, 1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, 0.5f, 1.0f}, {0.0f, 1.0f}}, {{1.0f,  1.0f, 0.5f, 1.0f}, {1.0f, 1.0f}},
    };
    struct tiled_vtx tri[6] = {verts[0], verts[1], verts[2], verts[2], verts[1], verts[3]};
    memcpy(m2a_bo_cpu_map(vb), tri, sizeof(tri)); m2a_bo_sync_cache(vb, 0ULL, sizeof(tri), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd; memset(&pd, 0, sizeof(pd));
    fill_vs_tiled_desc(&pd.vs, shader_bo, 0ULL);
    fill_fs_sample_desc(&pd.fs, shader_bo, SH_OFF_FS_SAMPLE);
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM; pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    if (a7xx_graphics_pipeline_bake(&pipe, &pd) != M2A_OK) return false;

    struct a7xx_rasterizer_cso rast; struct a7xx_blend_cso blend; struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp; struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu}; bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, w, h};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = sizeof(struct tiled_vtx);
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RG32_FLOAT, 16u};
    a7xx_rasterizer_cso_bake(&rast, &rd); a7xx_blend_cso_bake(&blend, &bd);
    a7xx_depth_stencil_cso_bake(&ds, &dsd); a7xx_viewport_scissor_cso_bake(&vp, &vpd);
    a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draw; memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend; draw.ds = &ds; draw.vp = &vp; draw.vi = &vi;
    draw.vb_count = 1u; draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(tri), sizeof(struct tiled_vtx)};
    draw.bindless_mask = (1u << M2A_BINDLESS_SET_STAGE_TEX) | (1u << M2A_BINDLESS_SET_STAGE_SAMP);
    draw.bindless[M2A_BINDLESS_SET_STAGE_TEX] = (struct a7xx_bindless_ref){td_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draw.bindless[M2A_BINDLESS_SET_STAGE_SAMP] = (struct a7xx_bindless_ref){sd_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};
    draw.vertex_or_index_count = 6u; draw.instance_count = 1u;

    struct m2a_render_pass rp; memset(&rp, 0, sizeof(rp));
    rp.width = w; rp.height = h; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.draws = &draw; rp.draw_count = 1u; rp.flush_after = true; rp.chip = chip;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) { printf("TILED_ASTCW %-26s FAIL submit=%d\n", label, (int)st); return false; }

    m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
    const uint8_t *rt_map = (const uint8_t *)m2a_bo_cpu_map(rt_bo);
    uint32_t mismatches = 0u, first_x = 0u, first_y = 0u, exp_px = 0u, act_px = 0u;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *dr = rt_map + (size_t)y * rt_l.pitch0;
        for (uint32_t x = 0u; x < w; x++) {
            uint32_t ep = exp_blk_px[(y % bh) * bw + (x % bw)];
            const uint8_t *e = (const uint8_t *)&ep;
            const uint8_t *act = dr + x * 4u;
            if (abs((int)e[0]-(int)act[0])>2 || abs((int)e[1]-(int)act[1])>2 ||
                abs((int)e[2]-(int)act[2])>2 || abs((int)e[3]-(int)act[3])>2) {
                if (mismatches == 0u) { first_x = x; first_y = y; exp_px = ep; memcpy(&act_px, act, 4u); }
                mismatches++;
            }
        }
    }
    printf("TILED_ASTCW %-26s %s pitch=%u mismatches=%u",
           label, mismatches == 0u ? "PASS" : "FAIL", src_l.pitch0, mismatches);
    if (mismatches > 0u) printf(" first=(%u,%u) exp=0x%08x act=0x%08x", first_x, first_y, exp_px, act_px);
    printf("\n");
    m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo);
    m2a_bo_release(rt_bo); m2a_bo_release(src_bo);
    return mismatches == 0u;
}

static bool test_gmem_fb_fetch(struct m2a_device *dev, struct m2a_queue *q,
                               struct m2a_bo *shader_bo, const char *label,
                               uint32_t w, uint32_t h, enum a7xx_render_mode_pref mode) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_layout rt_l, lin_l;
    struct m2a_bo *rt_bo = NULL, *lin_bo = NULL, *vb = NULL;
    if (alloc_tex_bo(dev, M2A_FMT_BGRA8_UNORM, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ, &rt_l, &rt_bo) != M2A_OK ||
        alloc_tex_bo(dev, M2A_FMT_BGRA8_UNORM, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &lin_l, &lin_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb) != M2A_OK) return false;

    struct tiled_vtx verts[4] = {
        {{-1.0f, -1.0f, 0.5f, 1.0f}, {0.4f, 0.6f}}, {{1.0f, -1.0f, 0.5f, 1.0f}, {0.4f, 0.6f}},
        {{-1.0f,  1.0f, 0.5f, 1.0f}, {0.4f, 0.6f}}, {{1.0f,  1.0f, 0.5f, 1.0f}, {0.4f, 0.6f}},
    };
    struct tiled_vtx tri[6] = {verts[0], verts[1], verts[2], verts[2], verts[1], verts[3]};
    memcpy(m2a_bo_cpu_map(vb), tri, sizeof(tri));
    m2a_bo_sync_cache(vb, 0ULL, sizeof(tri), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd1, pd2;
    memset(&pd1, 0, sizeof(pd1));
    fill_vs_tiled_desc(&pd1.vs, shader_bo, 0ULL);
    fill_fs_solid_uv_desc(&pd1.fs, shader_bo, SH_OFF_FS_SOLID_UV);
    pd1.prim_type = A7XX_PRIM_TRILIST; pd1.mrt_count = 1u; pd1.mrt_formats[0] = M2A_FMT_BGRA8_UNORM; pd1.chip = chip;
    memset(&pd2, 0, sizeof(pd2));
    fill_vs_tiled_desc(&pd2.vs, shader_bo, 0ULL);
    fill_fs_fb_fetch_desc(&pd2.fs, shader_bo, SH_OFF_FS_FBFETCH);
    pd2.prim_type = A7XX_PRIM_TRILIST; pd2.mrt_count = 1u; pd2.mrt_formats[0] = M2A_FMT_BGRA8_UNORM; pd2.chip = chip;
    struct a7xx_graphics_pipeline pipe1, pipe2;
    if (a7xx_graphics_pipeline_bake(&pipe1, &pd1) != M2A_OK ||
        a7xx_graphics_pipeline_bake(&pipe2, &pd2) != M2A_OK) return false;

    struct a7xx_rasterizer_cso rast; struct a7xx_blend_cso blend; struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp; struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu}; bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, w, h};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = sizeof(struct tiled_vtx);
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RG32_FLOAT, 16u};
    a7xx_rasterizer_cso_bake(&rast, &rd); a7xx_blend_cso_bake(&blend, &bd);
    a7xx_depth_stencil_cso_bake(&ds, &dsd); a7xx_viewport_scissor_cso_bake(&vp, &vpd);
    a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draws[2];
    memset(draws, 0, sizeof(draws));
    for (int d = 0; d < 2; d++) {
        draws[d].pipeline = (d == 0) ? &pipe1 : &pipe2;
        draws[d].rast = &rast; draws[d].blend = &blend; draws[d].ds = &ds; draws[d].vp = &vp; draws[d].vi = &vi;
        draws[d].vb_count = 1u;
        draws[d].vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(tri), sizeof(struct tiled_vtx)};
        draws[d].vertex_or_index_count = 6u; draws[d].instance_count = 1u;
    }

    struct m2a_render_pass rp; memset(&rp, 0, sizeof(rp));
    rp.width = w; rp.height = h; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = mode; rp.uses_fb_fetch = true;
    rp.draws = draws; rp.draw_count = 2u; rp.flush_after = true; rp.chip = chip;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
    struct m2a_blit_op dn; memset(&dn, 0, sizeof(dn));
    dn.kind = A7XX_BLIT_COPY_TEX; dn.chip = chip;
    dn.src_bo = rt_bo; dn.src_layout = &rt_l; dn.src_format = M2A_FMT_BGRA8_UNORM;
    dn.dst_bo = lin_bo; dn.dst_layout = &lin_l; dn.dst_format = M2A_FMT_BGRA8_UNORM;
    dn.width = w; dn.height = h; dn.flush_after = true;
    a7xx_hw_emit_blit(cb, &dn);
    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) { printf("TILED_FBF %-27s FAIL submit=%d\n", label, (int)st); return false; }

    /* BGRA8 expected: R=0.3->77, G=0.5->128, B=0.55->140, A=1.0->255 => BGRA=(140,128,77,255) */
    m2a_bo_sync_cache(lin_bo, 0ULL, lin_l.total_size, M2A_CACHE_INVALIDATE);
    const uint8_t *lm = (const uint8_t *)m2a_bo_cpu_map(lin_bo);
    const uint8_t exp[4] = {140u, 128u, 77u, 255u};
    uint32_t mismatches = 0u, first_x = 0u, first_y = 0u, act_px = 0u;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *ar = lm + (size_t)y * lin_l.pitch0;
        for (uint32_t x = 0u; x < w; x++) {
            const uint8_t *act = ar + x * 4u;
            if (abs((int)exp[0]-(int)act[0])>2 || abs((int)exp[1]-(int)act[1])>2 ||
                abs((int)exp[2]-(int)act[2])>2 || abs((int)exp[3]-(int)act[3])>2) {
                if (mismatches == 0u) { first_x = x; first_y = y; memcpy(&act_px, act, 4u); }
                mismatches++;
            }
        }
    }
    printf("TILED_FBF %-27s %s mode=%d mismatches=%u",
           label, mismatches == 0u ? "PASS" : "FAIL", (int)mode, mismatches);
    if (mismatches > 0u) printf(" first=(%u,%u) exp=0xff4d808c act=0x%08x", first_x, first_y, act_px);
    printf("\n");
    m2a_bo_release(vb); m2a_bo_release(rt_bo); m2a_bo_release(lin_bo);
    return mismatches == 0u;
}

static bool test_blend_and_dual_src(struct m2a_device *dev, struct m2a_queue *q,
                                    struct m2a_bo *shader_bo, const char *label,
                                    enum a7xx_pixel_format fmt, uint32_t w, uint32_t h,
                                    enum a7xx_render_mode_pref mode, bool dual_src) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_layout rt_l, lin_l;
    struct m2a_bo *rt_bo = NULL, *lin_bo = NULL, *vb1 = NULL, *vb2 = NULL;
    if (alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ, &rt_l, &rt_bo) != M2A_OK ||
        alloc_tex_bo(dev, fmt, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &lin_l, &lin_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb1) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb2) != M2A_OK) return false;

    struct tiled_vtx v1[4] = {
        {{-1.0f,-1.0f,0.5f,1.0f},{0.4f,0.6f}}, {{1.0f,-1.0f,0.5f,1.0f},{0.4f,0.6f}},
        {{-1.0f, 1.0f,0.5f,1.0f},{0.4f,0.6f}}, {{1.0f, 1.0f,0.5f,1.0f},{0.4f,0.6f}},
    };
    struct tiled_vtx v2[4] = {
        {{-1.0f,-1.0f,0.5f,1.0f},{0.2f,0.3f}}, {{1.0f,-1.0f,0.5f,1.0f},{0.2f,0.3f}},
        {{-1.0f, 1.0f,0.5f,1.0f},{0.2f,0.3f}}, {{1.0f, 1.0f,0.5f,1.0f},{0.2f,0.3f}},
    };
    struct tiled_vtx t1[6] = {v1[0], v1[1], v1[2], v1[2], v1[1], v1[3]};
    struct tiled_vtx t2[6] = {v2[0], v2[1], v2[2], v2[2], v2[1], v2[3]};
    memcpy(m2a_bo_cpu_map(vb1), t1, sizeof(t1)); m2a_bo_sync_cache(vb1, 0ULL, sizeof(t1), M2A_CACHE_CLEAN);
    memcpy(m2a_bo_cpu_map(vb2), t2, sizeof(t2)); m2a_bo_sync_cache(vb2, 0ULL, sizeof(t2), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd1, pd2;
    memset(&pd1, 0, sizeof(pd1));
    fill_vs_tiled_desc(&pd1.vs, shader_bo, 0ULL);
    fill_fs_solid_uv_desc(&pd1.fs, shader_bo, SH_OFF_FS_SOLID_UV);
    pd1.prim_type = A7XX_PRIM_TRILIST; pd1.mrt_count = 1u; pd1.mrt_formats[0] = fmt; pd1.chip = chip;
    memset(&pd2, 0, sizeof(pd2));
    fill_vs_tiled_desc(&pd2.vs, shader_bo, 0ULL);
    if (dual_src) fill_fs_dual_src_desc(&pd2.fs, shader_bo, SH_OFF_FS_DUAL_SRC);
    else          fill_fs_solid_uv_desc(&pd2.fs, shader_bo, SH_OFF_FS_SOLID_UV);
    pd2.prim_type = A7XX_PRIM_TRILIST; pd2.mrt_count = 1u; pd2.mrt_formats[0] = fmt; pd2.chip = chip;
    struct a7xx_graphics_pipeline pipe1, pipe2;
    if (a7xx_graphics_pipeline_bake(&pipe1, &pd1) != M2A_OK ||
        a7xx_graphics_pipeline_bake(&pipe2, &pd2) != M2A_OK) return false;

    struct a7xx_rasterizer_cso rast; struct a7xx_blend_cso blend1, blend2; struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp; struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd1 = {.mrt_count = 1u, .sample_mask = 0xffffu}; bd1.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_desc bd2 = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd2.attachments[0] = (struct a7xx_blend_attachment_desc){
        .blend_enable = true,
        .src_color = A7XX_FACTOR_ONE,
        .dst_color = dual_src ? A7XX_FACTOR_ONE_MINUS_SRC1_COLOR : A7XX_FACTOR_ONE_MINUS_SRC_COLOR,
        .color_op = A7XX_BLEND_ADD,
        .src_alpha = A7XX_FACTOR_ONE,
        .dst_alpha = A7XX_FACTOR_ZERO,
        .alpha_op = A7XX_BLEND_ADD,
        .write_mask = 0xfu,
    };
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, w, h};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = sizeof(struct tiled_vtx);
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RG32_FLOAT, 16u};
    a7xx_rasterizer_cso_bake(&rast, &rd);
    a7xx_blend_cso_bake(&blend1, &bd1); a7xx_blend_cso_bake(&blend2, &bd2);
    a7xx_depth_stencil_cso_bake(&ds, &dsd); a7xx_viewport_scissor_cso_bake(&vp, &vpd);
    a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draws[2]; memset(draws, 0, sizeof(draws));
    draws[0].pipeline = &pipe1; draws[0].blend = &blend1;
    draws[0].vbs[0] = (struct a7xx_vertex_buffer_ref){vb1, 0ULL, sizeof(t1), sizeof(struct tiled_vtx)};
    draws[1].pipeline = &pipe2; draws[1].blend = &blend2;
    draws[1].vbs[0] = (struct a7xx_vertex_buffer_ref){vb2, 0ULL, sizeof(t2), sizeof(struct tiled_vtx)};
    for (int d = 0; d < 2; d++) {
        draws[d].rast = &rast; draws[d].ds = &ds; draws[d].vp = &vp; draws[d].vi = &vi;
        draws[d].vb_count = 1u; draws[d].vertex_or_index_count = 6u; draws[d].instance_count = 1u;
    }

    struct m2a_render_pass rp; memset(&rp, 0, sizeof(rp));
    rp.width = w; rp.height = h; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = fmt;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = mode; rp.draws = draws; rp.draw_count = 2u; rp.flush_after = true; rp.chip = chip;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) return false;
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
    struct m2a_blit_op dn; memset(&dn, 0, sizeof(dn));
    dn.kind = A7XX_BLIT_COPY_TEX; dn.chip = chip;
    dn.src_bo = rt_bo; dn.src_layout = &rt_l; dn.src_format = fmt;
    dn.dst_bo = lin_bo; dn.dst_layout = &lin_l; dn.dst_format = fmt;
    dn.width = w; dn.height = h; dn.flush_after = true;
    a7xx_hw_emit_blit(cb, &dn);
    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) { printf("TILED_BLND %-26s FAIL submit=%d\n", label, (int)st); return false; }

    /* dual_src: R=0.40(102), G=0.75(191), B=0.375(96), A=1.0(255)
     * normal:   R=0.52(133), G=0.72(184), B=0.75(191),  A=1.0(255) */
    uint8_t er = dual_src ? 102u : 133u;
    uint8_t eg = dual_src ? 191u : 184u;
    uint8_t eb = dual_src ? 96u : 191u;
    uint32_t bpp = fmt_bpp(fmt);
    m2a_bo_sync_cache(lin_bo, 0ULL, lin_l.total_size, M2A_CACHE_INVALIDATE);
    const uint8_t *lm = (const uint8_t *)m2a_bo_cpu_map(lin_bo);
    uint32_t mismatches = 0u, first_x = 0u, first_y = 0u, act_px = 0u;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *ar = lm + (size_t)y * lin_l.pitch0;
        for (uint32_t x = 0u; x < w; x++) {
            const uint8_t *ap = ar + (size_t)x * bpp;
            uint8_t cr, cg, cbv, ca;
            if (fmt == M2A_FMT_RGBA16_FLOAT) {
                const uint16_t *hp = (const uint16_t *)ap;
                cr = (uint8_t)lroundf(f16_to_f32_test(hp[0]) * 255.0f);
                cg = (uint8_t)lroundf(f16_to_f32_test(hp[1]) * 255.0f);
                cbv = (uint8_t)lroundf(f16_to_f32_test(hp[2]) * 255.0f);
                ca = (uint8_t)lroundf(f16_to_f32_test(hp[3]) * 255.0f);
            } else {
                cbv = ap[0]; cg = ap[1]; cr = ap[2]; ca = ap[3];
            }
            if (abs((int)cr-(int)er)>3 || abs((int)cg-(int)eg)>3 ||
                abs((int)cbv-(int)eb)>3 || abs((int)ca-255)>2) {
                if (mismatches == 0u) {
                    first_x = x; first_y = y;
                    act_px = (uint32_t)cr | ((uint32_t)cg<<8) | ((uint32_t)cbv<<16) | ((uint32_t)ca<<24);
                }
                mismatches++;
            }
        }
    }
    uint32_t exp_px = (uint32_t)er | ((uint32_t)eg<<8) | ((uint32_t)eb<<16) | 0xff000000u;
    printf("TILED_BLND %-26s %s mode=%d dual=%d mismatches=%u",
           label, mismatches == 0u ? "PASS" : "FAIL", (int)mode, (int)dual_src, mismatches);
    if (mismatches > 0u) printf(" first=(%u,%u) exp=0x%08x act=0x%08x", first_x, first_y, exp_px, act_px);
    printf("\n");
    m2a_bo_release(vb1); m2a_bo_release(vb2); m2a_bo_release(rt_bo); m2a_bo_release(lin_bo);
    return mismatches == 0u;
}

static bool test_cs_storage_image_2d(struct m2a_device *dev, struct m2a_queue *q,
                                     struct m2a_bo *shader_bo, const char *label,
                                     enum a7xx_pixel_format fmt, uint32_t w, uint32_t h) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_layout l;
    struct m2a_bo *img_bo = NULL;
    uint32_t usage = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_SHADER_WRITE | M2A_TEX_USAGE_LINEAR;
    if (alloc_tex_bo(dev, fmt, w, h, usage, &l, &img_bo) != M2A_OK) {
        printf("  %-26s FAIL alloc\n", label);
        return false;
    }

    uint32_t *px_init = (uint32_t *)m2a_bo_cpu_map(img_bo);
    for (uint64_t i = 0u; i < img_bo->alloc_size / 4u; i++) {
        px_init[i] = 0xDEADBEEFu;
    }
    m2a_bo_sync_cache(img_bo, 0ULL, img_bo->alloc_size, M2A_CACHE_CLEAN);

    struct a7xx_tex_view_desc vd;
    memset(&vd, 0, sizeof(vd));
    vd.layout = &l;
    vd.base_iova = img_bo->iova;
    vd.format_override = M2A_FMT_NONE;
    vd.mip_count = 1u;
    vd.layer_count = 1u;

    uint32_t sdesc[16];
    if (a7xx_pack_storage_const64(sdesc, &vd) != M2A_OK) {
        printf("  %-26s FAIL pack_storage_const64\n", label);
        m2a_bo_release(img_bo);
        return false;
    }

    uint32_t gx = (w + 7u) / 8u;
    uint32_t gy = (h + 7u) / 8u;
    uint32_t dp_dw[16] = {
        gx, gy, 1u, 3u,
        0u, 0u, 0u, 128u,
        8u, 8u, 1u, 7u,
        0u, 0u, 0u, 0u,
    };
    struct m2a_bo *dp_bo = NULL;
    if (m2a_bo_alloc(dev, 64ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &dp_bo) != M2A_OK) {
        m2a_bo_release(img_bo);
        return false;
    }
    memcpy(m2a_bo_cpu_map(dp_bo), dp_dw, sizeof(dp_dw));
    m2a_bo_sync_cache(dp_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

    struct m2a_compute_buf_binding bind;
    memset(&bind, 0, sizeof(bind));
    bind.set = M2A_BINDLESS_SET_STAGE_BUF;
    bind.slot = M2A_STAGE_BUF_IMG_BASE_VS + 0u;
    bind.kind = M2A_BINDLESS_BUF_RAW_64B;
    bind.bo = img_bo;
    memcpy(bind.raw_desc, sdesc, sizeof(sdesc));

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.chip = chip;
    disp.shader_bo = shader_bo;
    disp.shader_offset = SH_OFF_CS_IMG_STORE;
    disp.shader_bytes = sizeof(k_cs_img_store_a840);
    disp.full_regs = 2u;
    disp.half_regs = 0u;
    disp.branchstack = 1u;
    disp.constlen_vec4 = 4u;
    disp.merged_regs = true;
    disp.local_id_regid = 0u;
    disp.linear_local_id_regid = 0xfcu;
    disp.workgroup_id_regid = 192u;
    disp.workgroup_size_regid = 0xfcu;
    disp.workgroup_offset_regid = 0xfcu;
    disp.uses_bindless_ibo = true;
    disp.num_ibo = 1u;
    disp.min_stage_buf_slots = M2A_STAGE_BUF_SLOT_COUNT;
    disp.local_size[0] = 8u;
    disp.local_size[1] = 8u;
    disp.local_size[2] = 1u;
    disp.workgroups[0] = gx;
    disp.workgroups[1] = gy;
    disp.workgroups[2] = 1u;
    disp.has_driver_params_ubo = true;
    disp.driver_params_ubo_slot = 1u;
    disp.driver_params_ubo_size = 64u;
    disp.driver_params_bo = dp_bo;
    disp.bindings = &bind;
    disp.binding_count = 1u;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) {
        m2a_bo_release(dp_bo);
        m2a_bo_release(img_bo);
        return false;
    }
    m2a_cmdbuf_attach_bo(cb, dp_bo);
    m2a_cmdbuf_attach_bo(cb, img_bo);
    m2a_hw_ops_for_chip(chip)->emit_compute(cb, &disp);
    m2a_status_t sst = submit_cb(cb);
    m2a_cmdbuf_release(cb);

    m2a_bo_sync_cache(img_bo, 0ULL, img_bo->alloc_size, M2A_CACHE_INVALIDATE);
    const uint8_t *got = (const uint8_t *)m2a_bo_cpu_map(img_bo);
    const uint32_t pitch = l.pitch0;
    const uint32_t pts[5][2] = {{0u, 0u}, {1u, 0u}, {0u, 1u}, {w / 2u, h / 2u}, {w - 1u, h - 1u}};
    uint32_t bad = 0u;
    /* val = (0.25, 0.50, 0.75, 1.0): RGBA8=[0x40,0x80,0xbf,0xff], BGRA8=[0xbf,0x80,0x40,0xff] (allow +-1 ULP) */
    uint8_t er = 0x40u, eg = 0x80u, eb = 0xbfu, ea = 0xffu;
    uint8_t exp_px[4];
    if (fmt == M2A_FMT_BGRA8_UNORM) {
        exp_px[0] = eb; exp_px[1] = eg; exp_px[2] = er; exp_px[3] = ea;
    } else {
        exp_px[0] = er; exp_px[1] = eg; exp_px[2] = eb; exp_px[3] = ea;
    }
    printf("  %-26s sub=%d pitch=%u iova=0x%llx sdesc[0..5]=%08x,%08x,%08x,%08x,%08x,%08x\n",
           label, (int)sst, pitch, (unsigned long long)img_bo->iova,
           sdesc[0], sdesc[1], sdesc[2], sdesc[3], sdesc[4], sdesc[5]);
    for (uint32_t p = 0u; p < 5u; p++) {
        uint32_t x = pts[p][0], y = pts[p][1];
        const uint8_t *px = got + (size_t)y * pitch + (size_t)x * 4u;
        bool match = true;
        for (int c = 0; c < 4; c++) {
            int d = (int)px[c] - (int)exp_px[c];
            if (d < -2 || d > 2) match = false;
        }
        if (!match) bad++;
        printf("    (%2u,%2u) got=%02x%02x%02x%02x exp~=%02x%02x%02x%02x %s\n",
               x, y, px[0], px[1], px[2], px[3], exp_px[0], exp_px[1], exp_px[2], exp_px[3],
               match ? "OK" : "MISS");
    }
    m2a_bo_release(dp_bo);
    m2a_bo_release(img_bo);
    return (sst == M2A_OK && bad == 0u);
}

static const uint32_t k_cs_tex_to_img_a840[64] = {
    0x0000000au, 0x03820000u, 0x00000009u, 0x02820000u,
    0x00000000u, 0x204880f5u, 0x0063c100u, 0xc02682fcu,
    0x00000000u, 0x00000500u, 0x00e78000u, 0xc0360203u,
    0x00000002u, 0x204890f5u, 0x00000000u, 0x00000500u,
    0xe0000181u, 0xa0c89ffcu, 0x00000000u, 0x14021000u,
    0x100400c0u, 0x4a1000c0u, 0x100500c1u, 0x421000c1u,
    0x200300c0u, 0x46d000c3u, 0x200300c1u, 0x46d000c4u,
    0x00000002u, 0x204880f5u, 0x000000c3u, 0x42181903u,
    0x00000000u, 0x00000100u, 0x00000003u, 0x208c4905u,
    0x00000000u, 0x00000100u, 0x28010005u, 0x40100905u,
    0x00000000u, 0x00000500u, 0x00000000u, 0xe45500a0u,
    0xe001400bu, 0xa1489f07u, 0x03677b00u, 0xd0228207u,
    0x00000000u, 0xfbc21000u, 0x00000000u, 0xe3ca0000u,
    0x00000000u, 0x03000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};

static const uint32_t k_cs_ldib_to_stib_a840[64] = {
    0x00000008u, 0x03820000u, 0x00000007u, 0x02820000u,
    0x00000000u, 0x204880f5u, 0x0063c100u, 0xc02680fcu,
    0x0063c100u, 0xc02682fcu, 0x00000000u, 0x00000500u,
    0x00e78000u, 0xc0360203u, 0x00000000u, 0x14021000u,
    0x100400c0u, 0x4a1000c0u, 0x100500c1u, 0x421000c1u,
    0x200300c0u, 0x46d000c3u, 0x200300c1u, 0x46d000c4u,
    0x000000c3u, 0x42181903u, 0x00000000u, 0x00000500u,
    0x0361bb00u, 0xc0228005u, 0x03677b00u, 0xd0228205u,
    0x00000000u, 0xfbc21000u, 0x00000000u, 0xe3ca0000u,
    0x00000000u, 0x03000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};

static uint32_t cs_verify_5pts(const uint8_t *got, uint32_t pitch, uint32_t w, uint32_t h,
                               const uint8_t exp_px[4]) {
    const uint32_t pts[5][2] = {{0u, 0u}, {1u, 0u}, {0u, 1u}, {w / 2u, h / 2u}, {w - 1u, h - 1u}};
    uint32_t bad = 0u;
    for (uint32_t p = 0u; p < 5u; p++) {
        uint32_t x = pts[p][0], y = pts[p][1];
        const uint8_t *px = got + (size_t)y * pitch + (size_t)x * 4u;
        bool match = true;
        for (int c = 0; c < 4; c++) {
            int d = (int)px[c] - (int)exp_px[c];
            if (d < -2 || d > 2) match = false;
        }
        if (!match) bad++;
        printf("    (%2u,%2u) got=%02x%02x%02x%02x exp~=%02x%02x%02x%02x %s\n",
               x, y, px[0], px[1], px[2], px[3], exp_px[0], exp_px[1], exp_px[2], exp_px[3],
               match ? "OK" : "MISS");
    }
    return bad;
}

static bool test_cs_storage_image_tile3(struct m2a_device *dev, struct m2a_queue *q,
                                        struct m2a_bo *shader_bo, const char *label,
                                        uint32_t w, uint32_t h) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_layout l, lin_l;
    struct m2a_bo *img_bo = NULL, *lin_bo = NULL;
    uint32_t usage = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_SHADER_WRITE;
    if (alloc_tex_bo(dev, M2A_FMT_BGRA8_UNORM, w, h, usage, &l, &img_bo) != M2A_OK ||
        alloc_tex_bo(dev, M2A_FMT_BGRA8_UNORM, w, h, M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR, &lin_l, &lin_bo) != M2A_OK) {
        printf("  %-26s FAIL alloc\n", label);
        m2a_bo_release(img_bo);
        m2a_bo_release(lin_bo);
        return false;
    }

    uint32_t *px_init = (uint32_t *)m2a_bo_cpu_map(img_bo);
    for (uint64_t i = 0u; i < img_bo->alloc_size / 4u; i++) px_init[i] = 0xDEADBEEFu;
    m2a_bo_sync_cache(img_bo, 0ULL, img_bo->alloc_size, M2A_CACHE_CLEAN);

    struct a7xx_tex_view_desc vd;
    memset(&vd, 0, sizeof(vd));
    vd.layout = &l;
    vd.base_iova = img_bo->iova;
    vd.format_override = M2A_FMT_NONE;
    vd.mip_count = 1u;
    vd.layer_count = 1u;
    uint32_t sdesc[16];
    if (a7xx_pack_storage_const64(sdesc, &vd) != M2A_OK) {
        printf("  %-26s FAIL pack_storage_const64\n", label);
        m2a_bo_release(img_bo);
        m2a_bo_release(lin_bo);
        return false;
    }

    uint32_t gx = (w + 7u) / 8u, gy = (h + 7u) / 8u;
    uint32_t dp_dw[16] = {gx, gy, 1u, 3u, 0u, 0u, 0u, 128u, 8u, 8u, 1u, 7u, 0u, 0u, 0u, 0u};
    struct m2a_bo *dp_bo = NULL;
    if (m2a_bo_alloc(dev, 64ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &dp_bo) != M2A_OK) {
        m2a_bo_release(img_bo);
        m2a_bo_release(lin_bo);
        return false;
    }
    memcpy(m2a_bo_cpu_map(dp_bo), dp_dw, sizeof(dp_dw));
    m2a_bo_sync_cache(dp_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

    struct m2a_compute_buf_binding bind;
    memset(&bind, 0, sizeof(bind));
    bind.set = M2A_BINDLESS_SET_STAGE_BUF;
    bind.slot = M2A_STAGE_BUF_IMG_BASE_VS + 0u;
    bind.kind = M2A_BINDLESS_BUF_RAW_64B;
    bind.bo = img_bo;
    memcpy(bind.raw_desc, sdesc, sizeof(sdesc));

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.chip = chip;
    disp.shader_bo = shader_bo;
    disp.shader_offset = SH_OFF_CS_IMG_STORE;
    disp.shader_bytes = sizeof(k_cs_img_store_a840);
    disp.full_regs = 2u; disp.half_regs = 0u; disp.branchstack = 1u; disp.constlen_vec4 = 4u;
    disp.merged_regs = true;
    disp.local_id_regid = 0u; disp.linear_local_id_regid = 0xfcu;
    disp.workgroup_id_regid = 192u; disp.workgroup_size_regid = 0xfcu; disp.workgroup_offset_regid = 0xfcu;
    disp.uses_bindless_ibo = true; disp.num_ibo = 1u; disp.min_stage_buf_slots = M2A_STAGE_BUF_SLOT_COUNT;
    disp.local_size[0] = 8u; disp.local_size[1] = 8u; disp.local_size[2] = 1u;
    disp.workgroups[0] = gx; disp.workgroups[1] = gy; disp.workgroups[2] = 1u;
    disp.has_driver_params_ubo = true; disp.driver_params_ubo_slot = 1u; disp.driver_params_ubo_size = 64u;
    disp.driver_params_bo = dp_bo; disp.bindings = &bind; disp.binding_count = 1u;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) {
        m2a_bo_release(dp_bo); m2a_bo_release(img_bo); m2a_bo_release(lin_bo);
        return false;
    }
    m2a_cmdbuf_attach_bo(cb, dp_bo);
    m2a_cmdbuf_attach_bo(cb, img_bo);
    m2a_cmdbuf_attach_bo(cb, lin_bo);
    m2a_hw_ops_for_chip(chip)->emit_compute(cb, &disp);

    struct m2a_blit_op dn;
    memset(&dn, 0, sizeof(dn));
    dn.kind = A7XX_BLIT_COPY_TEX; dn.chip = chip;
    dn.src_bo = img_bo; dn.src_layout = &l; dn.src_format = M2A_FMT_BGRA8_UNORM;
    dn.dst_bo = lin_bo; dn.dst_layout = &lin_l; dn.dst_format = M2A_FMT_BGRA8_UNORM;
    dn.width = w; dn.height = h; dn.flush_after = true;
    a7xx_hw_emit_blit(cb, &dn);

    m2a_status_t sst = submit_cb(cb);
    m2a_cmdbuf_release(cb);
    m2a_bo_sync_cache(lin_bo, 0ULL, lin_bo->alloc_size, M2A_CACHE_INVALIDATE);
    const uint8_t *got = (const uint8_t *)m2a_bo_cpu_map(lin_bo);
    const uint8_t exp_px[4] = {0xbfu, 0x80u, 0x40u, 0xffu};
    printf("  %-26s sub=%d tm=%u ubwc=%u pitch=%u lin_p=%u sdesc[0..5]=%08x,%08x,%08x,%08x,%08x,%08x\n",
           label, (int)sst, (unsigned)l.tile_mode, (unsigned)l.ubwc_enabled, l.pitch0, lin_l.pitch0,
           sdesc[0], sdesc[1], sdesc[2], sdesc[3], sdesc[4], sdesc[5]);
    uint32_t bad = cs_verify_5pts(got, lin_l.pitch0, w, h, exp_px);
    m2a_bo_release(dp_bo); m2a_bo_release(img_bo); m2a_bo_release(lin_bo);
    return (sst == M2A_OK && bad == 0u);
}

static uint32_t cs_verify_5pts_fp16(const uint8_t *got, uint32_t pitch, uint32_t w, uint32_t h,
                                     const uint16_t exp_px[4]) {
    const uint32_t pts[5][2] = {{0u, 0u}, {1u, 0u}, {0u, 1u}, {w / 2u, h / 2u}, {w - 1u, h - 1u}};
    uint32_t bad = 0u;
    for (uint32_t p = 0u; p < 5u; p++) {
        uint32_t x = pts[p][0], y = pts[p][1];
        uint16_t px[4];
        memcpy(px, got + (size_t)y * pitch + (size_t)x * 8u, sizeof(px));
        bool match = true;
        for (int c = 0; c < 4; c++) {
            int d = (int)px[c] - (int)exp_px[c];
            if (d < -8 || d > 8) match = false;
        }
        if (!match) bad++;
        printf("    (%3u,%2u) got=%04x,%04x,%04x,%04x exp~=%04x,%04x,%04x,%04x %s\n",
               x, y, px[0], px[1], px[2], px[3], exp_px[0], exp_px[1], exp_px[2], exp_px[3],
               match ? "OK" : "MISS");
    }
    return bad;
}

static bool test_cs_copy_2d_fmt_ls(struct m2a_device *dev, struct m2a_queue *q,
                                   struct m2a_bo *shader_bo, const char *label,
                                   enum a7xx_pixel_format src_fmt,
                                   enum a7xx_pixel_format dst_fmt,
                                   uint32_t w, uint32_t h, bool use_tex_samp,
                                   uint32_t lx, uint32_t ly) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_tex_layout src_l, dst_l;
    struct m2a_bo *src_bo = NULL, *dst_bo = NULL;
    struct m2a_bo *dp_bo = NULL, *tex_tbl_bo = NULL, *samp_tbl_bo = NULL;
    uint32_t lin_rw = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_SHADER_WRITE | M2A_TEX_USAGE_LINEAR;
    if (alloc_tex_bo(dev, src_fmt, w, h, M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR, &src_l, &src_bo) != M2A_OK ||
        alloc_tex_bo(dev, dst_fmt, w, h, lin_rw, &dst_l, &dst_bo) != M2A_OK) {
        printf("  %-30s FAIL alloc\n", label);
        m2a_bo_release(src_bo); m2a_bo_release(dst_bo);
        return false;
    }

    uint8_t *src_map = (uint8_t *)m2a_bo_cpu_map(src_bo);
    if (src_fmt == M2A_FMT_RGBA16_FLOAT) {
        /* R=0.25, G=0.5, B=0.75, A=1.0 in IEEE 754 binary16 */
        const uint16_t fill16[4] = {0x3400u, 0x3800u, 0x3a00u, 0x3c00u};
        for (uint32_t y = 0u; y < h; y++) {
            for (uint32_t x = 0u; x < w; x++) {
                memcpy(src_map + (size_t)y * src_l.pitch0 + (size_t)x * 8u, fill16, sizeof(fill16));
            }
        }
    } else if (src_fmt == M2A_FMT_BGRA8_UNORM && dst_fmt == M2A_FMT_RGBA16_FLOAT) {
        /* B=0x40 (~0.251), G=0x80 (~0.502), R=0xc0 (~0.753), A=0xff (1.0) */
        const uint8_t fill8[4] = {0x40u, 0x80u, 0xc0u, 0xffu};
        for (uint32_t y = 0u; y < h; y++) {
            for (uint32_t x = 0u; x < w; x++) {
                memcpy(src_map + (size_t)y * src_l.pitch0 + (size_t)x * 4u, fill8, sizeof(fill8));
            }
        }
    } else {
        const uint8_t fill8[4] = {
            use_tex_samp ? 0x11u : 0x44u,
            use_tex_samp ? 0x22u : 0x55u,
            use_tex_samp ? 0x33u : 0x66u,
            0xffu
        };
        for (uint32_t y = 0u; y < h; y++) {
            for (uint32_t x = 0u; x < w; x++) {
                memcpy(src_map + (size_t)y * src_l.pitch0 + (size_t)x * 4u, fill8, sizeof(fill8));
            }
        }
    }
    m2a_bo_sync_cache(src_bo, 0ULL, src_bo->alloc_size, M2A_CACHE_CLEAN);

    uint32_t *dst_init = (uint32_t *)m2a_bo_cpu_map(dst_bo);
    for (uint64_t i = 0u; i < dst_bo->alloc_size / 4u; i++) dst_init[i] = 0xDEADBEEFu;
    m2a_bo_sync_cache(dst_bo, 0ULL, dst_bo->alloc_size, M2A_CACHE_CLEAN);

    struct a7xx_tex_view_desc svd, dvd;
    memset(&svd, 0, sizeof(svd));
    svd.layout = &src_l; svd.base_iova = src_bo->iova; svd.format_override = M2A_FMT_NONE;
    svd.mip_count = 1u; svd.layer_count = 1u;
    memset(&dvd, 0, sizeof(dvd));
    dvd.layout = &dst_l; dvd.base_iova = dst_bo->iova; dvd.format_override = M2A_FMT_NONE;
    dvd.mip_count = 1u; dvd.layer_count = 1u;

    uint32_t src_desc[16], dst_desc[16];
    m2a_status_t pst = use_tex_samp ? a7xx_pack_tex_const64(src_desc, &svd)
                                    : a7xx_pack_storage_const64(src_desc, &svd);
    if (pst != M2A_OK || a7xx_pack_storage_const64(dst_desc, &dvd) != M2A_OK) {
        printf("  %-26s FAIL pack_const64\n", label);
        m2a_bo_release(src_bo); m2a_bo_release(dst_bo);
        return false;
    }

    uint32_t gx = (w + lx - 1u) / lx, gy = (h + ly - 1u) / ly;
    uint32_t dp_dw[16] = {gx, gy, 1u, 3u, 0u, 0u, 0u, 128u, lx, ly, 1u, 7u, 0u, 0u, 0u, 0u};
    if (m2a_bo_alloc(dev, 64ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &dp_bo) != M2A_OK) {
        m2a_bo_release(src_bo); m2a_bo_release(dst_bo);
        return false;
    }
    memcpy(m2a_bo_cpu_map(dp_bo), dp_dw, sizeof(dp_dw));
    m2a_bo_sync_cache(dp_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

    struct m2a_compute_buf_binding binds[2];
    memset(binds, 0, sizeof(binds));
    uint32_t bind_cnt = 0u;

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.chip = chip;
    disp.shader_bo = shader_bo;
    disp.shader_offset = use_tex_samp ? SH_OFF_CS_TEX_TO_IMG : SH_OFF_CS_LDIB_TO_STIB;
    disp.shader_bytes = 256u;
    disp.full_regs = 3u; disp.half_regs = 0u; disp.branchstack = 1u; disp.constlen_vec4 = 4u;
    disp.merged_regs = true;
    disp.local_id_regid = 0u; disp.linear_local_id_regid = 0xfcu;
    disp.workgroup_id_regid = 192u; disp.workgroup_size_regid = 0xfcu; disp.workgroup_offset_regid = 0xfcu;
    disp.uses_bindless_ibo = true; disp.num_ibo = 2u; disp.min_stage_buf_slots = M2A_STAGE_BUF_SLOT_COUNT;
    disp.local_size[0] = lx; disp.local_size[1] = ly; disp.local_size[2] = 1u;
    disp.workgroups[0] = gx; disp.workgroups[1] = gy; disp.workgroups[2] = 1u;
    disp.has_driver_params_ubo = true; disp.driver_params_ubo_slot = 1u; disp.driver_params_ubo_size = 64u;
    disp.driver_params_bo = dp_bo;

    if (use_tex_samp) {
        if (m2a_bo_alloc(dev, 64ULL, M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &tex_tbl_bo) != M2A_OK ||
            m2a_bo_alloc(dev, 64ULL, M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &samp_tbl_bo) != M2A_OK) {
            m2a_bo_release(tex_tbl_bo); m2a_bo_release(samp_tbl_bo);
            m2a_bo_release(dp_bo); m2a_bo_release(src_bo); m2a_bo_release(dst_bo);
            return false;
        }
        memset(m2a_bo_cpu_map(tex_tbl_bo), 0, 64u);
        memcpy(m2a_bo_cpu_map(tex_tbl_bo), src_desc, sizeof(src_desc));
        m2a_bo_sync_cache(tex_tbl_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

        struct a7xx_sampler_desc sd;
        memset(&sd, 0, sizeof(sd));
        sd.mag_filter = A7XX_TEX_FILTER_NEAREST;
        sd.min_filter = A7XX_TEX_FILTER_NEAREST;
        sd.mip_filter = A7XX_MIPFILTER_NONE;
        sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.unnormalized_coords = true;
        sd.gen = adreno_gen_ops_for_chip(chip);
        uint32_t samp_dw[4];
        a7xx_pack_tex_samp16(samp_dw, &sd);
        memset(m2a_bo_cpu_map(samp_tbl_bo), 0, 64u);
        memcpy(m2a_bo_cpu_map(samp_tbl_bo), samp_dw, sizeof(samp_dw));
        m2a_bo_sync_cache(samp_tbl_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

        disp.uses_bindless_tex = true;
        disp.uses_bindless_samp = true;
        disp.num_samp = 1u;
        disp.set_iova_override[M2A_BINDLESS_SET_STAGE_TEX] = tex_tbl_bo->iova;
        disp.set_iova_override[M2A_BINDLESS_SET_STAGE_SAMP] = samp_tbl_bo->iova;
    } else {
        binds[bind_cnt].set = M2A_BINDLESS_SET_STAGE_BUF;
        binds[bind_cnt].slot = M2A_STAGE_BUF_IMG_BASE_VS + 0u;
        binds[bind_cnt].kind = M2A_BINDLESS_BUF_RAW_64B;
        binds[bind_cnt].bo = src_bo;
        memcpy(binds[bind_cnt].raw_desc, src_desc, sizeof(src_desc));
        bind_cnt++;
    }

    binds[bind_cnt].set = M2A_BINDLESS_SET_STAGE_BUF;
    binds[bind_cnt].slot = M2A_STAGE_BUF_IMG_BASE_VS + 1u;
    binds[bind_cnt].kind = M2A_BINDLESS_BUF_RAW_64B;
    binds[bind_cnt].bo = dst_bo;
    memcpy(binds[bind_cnt].raw_desc, dst_desc, sizeof(dst_desc));
    bind_cnt++;
    disp.bindings = binds;
    disp.binding_count = bind_cnt;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) {
        m2a_bo_release(tex_tbl_bo); m2a_bo_release(samp_tbl_bo);
        m2a_bo_release(dp_bo); m2a_bo_release(src_bo); m2a_bo_release(dst_bo);
        return false;
    }
    m2a_cmdbuf_attach_bo(cb, dp_bo);
    m2a_cmdbuf_attach_bo(cb, src_bo);
    m2a_cmdbuf_attach_bo(cb, dst_bo);
    if (tex_tbl_bo) m2a_cmdbuf_attach_bo(cb, tex_tbl_bo);
    if (samp_tbl_bo) m2a_cmdbuf_attach_bo(cb, samp_tbl_bo);
    m2a_hw_ops_for_chip(chip)->emit_compute(cb, &disp);
    m2a_status_t sst = submit_cb(cb);
    m2a_cmdbuf_release(cb);

    m2a_bo_sync_cache(dst_bo, 0ULL, dst_bo->alloc_size, M2A_CACHE_INVALIDATE);
    const uint8_t *got = (const uint8_t *)m2a_bo_cpu_map(dst_bo);
    printf("  %-30s sub=%d src_p=%u dst_p=%u src_d0..3=%08x,%08x,%08x,%08x\n",
           label, (int)sst, src_l.pitch0, dst_l.pitch0,
           src_desc[0], src_desc[1], src_desc[2], src_desc[3]);
    uint32_t bad = 0u;
    if (dst_fmt == M2A_FMT_RGBA16_FLOAT) {
        const uint16_t exp16[4] = {0x3a04u, 0x3804u, 0x3408u, 0x3c00u};
        bad = cs_verify_5pts_fp16(got, dst_l.pitch0, w, h, exp16);
    } else if (src_fmt == M2A_FMT_RGBA16_FLOAT && dst_fmt == M2A_FMT_RGBA8_UNORM) {
        const uint8_t exp8[4] = {0x40u, 0x80u, 0xc0u, 0xffu};
        bad = cs_verify_5pts(got, dst_l.pitch0, w, h, exp8);
    } else {
        const uint8_t exp8[4] = {
            use_tex_samp ? 0x11u : 0x44u,
            use_tex_samp ? 0x22u : 0x55u,
            use_tex_samp ? 0x33u : 0x66u,
            0xffu
        };
        bad = cs_verify_5pts(got, dst_l.pitch0, w, h, exp8);
    }

    m2a_bo_release(tex_tbl_bo); m2a_bo_release(samp_tbl_bo);
    m2a_bo_release(dp_bo); m2a_bo_release(src_bo); m2a_bo_release(dst_bo);
    return (sst == M2A_OK && bad == 0u);
}

static bool test_cs_copy_2d_fmt(struct m2a_device *dev, struct m2a_queue *q,
                                struct m2a_bo *shader_bo, const char *label,
                                enum a7xx_pixel_format src_fmt,
                                enum a7xx_pixel_format dst_fmt,
                                uint32_t w, uint32_t h, bool use_tex_samp) {
    return test_cs_copy_2d_fmt_ls(dev, q, shader_bo, label, src_fmt, dst_fmt,
                                  w, h, use_tex_samp, 8u, 8u);
}

static bool test_sysmem_raw_ccu_to_tex_512(struct m2a_device *dev, struct m2a_queue *q,
                                          struct m2a_bo *shader_bo, const char *label) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    const uint32_t w = 512u, h = 512u;
    struct a7xx_tex_layout l1, l2, lin_ctl_l;
    struct m2a_bo *bo1 = NULL, *bo2 = NULL, *ctl_bo = NULL;
    struct m2a_bo *vb = NULL, *td_bo = NULL, *sd_bo = NULL;
    uint32_t usage = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;
    if (alloc_tex_bo(dev, M2A_FMT_RGBA8_UNORM, w, h, usage, &l1, &bo1) != M2A_OK ||
        alloc_tex_bo(dev, M2A_FMT_RGBA8_UNORM, w, h, usage, &l2, &bo2) != M2A_OK ||
        alloc_tex_bo(dev, M2A_FMT_RGBA8_UNORM, w, h, usage, &lin_ctl_l, &ctl_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &vb) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &td_bo) != M2A_OK ||
        m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &sd_bo) != M2A_OK) {
        printf("  %-30s FAIL alloc\n", label);
        m2a_bo_release(bo1); m2a_bo_release(bo2); m2a_bo_release(ctl_bo);
        m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo);
        return false;
    }

    struct tiled_vtx verts[4] = {
        {{-1.0f, -1.0f, 0.5f, 1.0f}, {0.0f, 0.0f}},
        {{ 1.0f, -1.0f, 0.5f, 1.0f}, {1.0f, 0.0f}},
        {{-1.0f,  1.0f, 0.5f, 1.0f}, {0.0f, 1.0f}},
        {{ 1.0f,  1.0f, 0.5f, 1.0f}, {1.0f, 1.0f}},
    };
    struct tiled_vtx tri[6] = {verts[0], verts[1], verts[2], verts[2], verts[1], verts[3]};
    memcpy(m2a_bo_cpu_map(vb), tri, sizeof(tri));
    m2a_bo_sync_cache(vb, 0ULL, sizeof(tri), M2A_CACHE_CLEAN);

    memset(m2a_bo_cpu_map(bo1), 0x11, l1.total_size);
    memset(m2a_bo_cpu_map(bo2), 0x22, l2.total_size);
    memset(m2a_bo_cpu_map(ctl_bo), 0x11, lin_ctl_l.total_size);
    m2a_bo_sync_cache(bo1, 0ULL, l1.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(bo2, 0ULL, l2.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ctl_bo, 0ULL, lin_ctl_l.total_size, M2A_CACHE_CLEAN);

    uint32_t tconst[16], samp[4];
    struct a7xx_tex_view_desc tv;
    memset(&tv, 0, sizeof(tv));
    tv.layout = &l1; tv.base_iova = bo1->iova; tv.mip_count = 1u; tv.layer_count = 1u;
    (void)a7xx_pack_tex_const64(tconst, &tv);

    struct a7xx_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.mag_filter = A7XX_TEX_FILTER_NEAREST; sd.min_filter = A7XX_TEX_FILTER_NEAREST;
    sd.mip_filter = A7XX_MIPFILTER_NONE;
    sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE; sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE; sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.gen = adreno_gen_ops_for_chip(chip);
    a7xx_pack_tex_samp16(samp, &sd);

    memset(m2a_bo_cpu_map(td_bo), 0, 4096ULL);
    memset(m2a_bo_cpu_map(sd_bo), 0, 4096ULL);
    memcpy((uint8_t *)m2a_bo_cpu_map(td_bo) + (size_t)M2A_STAGE_TEX_BASE_FS * 64u, tconst, sizeof(tconst));
    memcpy((uint8_t *)m2a_bo_cpu_map(sd_bo) + (size_t)M2A_STAGE_SAMP_BASE_FS * 16u, samp, sizeof(samp));
    m2a_bo_sync_cache(td_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(sd_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd1, pd2;
    memset(&pd1, 0, sizeof(pd1));
    fill_vs_tiled_desc(&pd1.vs, shader_bo, SH_OFF_VS_TILED);
    fill_fs_solid_uv_desc(&pd1.fs, shader_bo, SH_OFF_FS_SOLID_UV);
    pd1.prim_type = A7XX_PRIM_TRILIST; pd1.mrt_count = 1u; pd1.mrt_formats[0] = M2A_FMT_RGBA8_UNORM; pd1.chip = chip;
    memset(&pd2, 0, sizeof(pd2));
    fill_vs_tiled_desc(&pd2.vs, shader_bo, SH_OFF_VS_TILED);
    fill_fs_sample_desc(&pd2.fs, shader_bo, SH_OFF_FS_SAMPLE);
    pd2.prim_type = A7XX_PRIM_TRILIST; pd2.mrt_count = 1u; pd2.mrt_formats[0] = M2A_FMT_RGBA8_UNORM; pd2.chip = chip;
    struct a7xx_graphics_pipeline pipe1, pipe2;
    if (a7xx_graphics_pipeline_bake(&pipe1, &pd1) != M2A_OK ||
        a7xx_graphics_pipeline_bake(&pipe2, &pd2) != M2A_OK) {
        m2a_bo_release(bo1); m2a_bo_release(bo2); m2a_bo_release(ctl_bo);
        m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo);
        return false;
    }

    struct a7xx_rasterizer_cso rast; struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds; struct a7xx_viewport_scissor_cso vp; struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu}; bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, w, h};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = sizeof(struct tiled_vtx);
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RG32_FLOAT, 16u};
    a7xx_rasterizer_cso_bake(&rast, &rd); a7xx_blend_cso_bake(&blend, &bd);
    a7xx_depth_stencil_cso_bake(&ds, &dsd); a7xx_viewport_scissor_cso_bake(&vp, &vpd);
    a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draw1, draw2;
    memset(&draw1, 0, sizeof(draw1));
    draw1.pipeline = &pipe1; draw1.rast = &rast; draw1.blend = &blend; draw1.ds = &ds; draw1.vp = &vp; draw1.vi = &vi;
    draw1.vb_count = 1u; draw1.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(tri), sizeof(struct tiled_vtx)};
    draw1.vertex_or_index_count = 6u; draw1.instance_count = 1u;

    draw2 = draw1;
    draw2.pipeline = &pipe2;
    draw2.bindless_mask = (1u << M2A_BINDLESS_SET_STAGE_TEX) | (1u << M2A_BINDLESS_SET_STAGE_SAMP);
    draw2.bindless[M2A_BINDLESS_SET_STAGE_TEX] = (struct a7xx_bindless_ref){td_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draw2.bindless[M2A_BINDLESS_SET_STAGE_SAMP] = (struct a7xx_bindless_ref){sd_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};

    struct m2a_render_pass rp_ctl, rp1, rp2;
    memset(&rp_ctl, 0, sizeof(rp_ctl));
    rp_ctl.width = w; rp_ctl.height = h; rp_ctl.color_count = 1u;
    rp_ctl.colors[0].bo = ctl_bo; rp_ctl.colors[0].layout = &lin_ctl_l; rp_ctl.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp_ctl.colors[0].load_op = A7XX_LOAD_CLEAR; rp_ctl.colors[0].store_op = A7XX_STORE_STORE;
    rp_ctl.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp_ctl.draws = &draw1; rp_ctl.draw_count = 1u; rp_ctl.flush_after = true; rp_ctl.chip = chip;

    rp1 = rp_ctl;
    rp1.colors[0].bo = bo1; rp1.colors[0].layout = &l1; rp1.flush_after = false;

    rp2 = rp_ctl;
    rp2.colors[0].bo = bo2; rp2.colors[0].layout = &l2; rp2.draws = &draw2; rp2.flush_after = true;

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) {
        m2a_bo_release(bo1); m2a_bo_release(bo2); m2a_bo_release(ctl_bo);
        m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo);
        return false;
    }
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp_ctl);
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp1);
    {
        uint32_t fbuf[64];
        struct m2a_cs fcs;
        if (m2a_cs_init_external(&fcs, fbuf, 64u) == M2A_OK) {
            adreno_cs_bind_chip(&fcs, chip);
            /* Intentionally omit M2A_WAIT_MEM_WRITES to exercise A840 CCU->UCHE serialization. */
            a7xx_hw_emit_flush(&fcs, m2a_cmdbuf_flush_state(cb), M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE);
            uint32_t fdw = m2a_cs_dwords(&fcs);
            struct m2a_bo *fbo = NULL;
            if (fdw > 0u && m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &fbo) == M2A_OK) {
                memcpy(m2a_bo_cpu_map(fbo), fbuf, (size_t)fdw * 4u);
                m2a_bo_sync_cache(fbo, 0ULL, (uint64_t)fdw * 4u, M2A_CACHE_CLEAN);
                (void)m2a_cmdbuf_add_ib(cb, fbo, fdw);
                m2a_bo_release(fbo);
            }
        }
    }
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp2);
    m2a_status_t st = submit_cb(cb);
    m2a_cmdbuf_release(cb);

    m2a_bo_sync_cache(ctl_bo, 0ULL, lin_ctl_l.total_size, M2A_CACHE_INVALIDATE);
    m2a_bo_sync_cache(bo2, 0ULL, l2.total_size, M2A_CACHE_INVALIDATE);
    const uint8_t *cm = (const uint8_t *)m2a_bo_cpu_map(ctl_bo);
    const uint8_t *am = (const uint8_t *)m2a_bo_cpu_map(bo2);
    uint32_t mismatches = 0u, first_x = 0u, first_y = 0u, exp_px = 0u, act_px = 0u;
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            const uint8_t *e = cm + (size_t)y * lin_ctl_l.pitch0 + (size_t)x * 4u;
            const uint8_t *a = am + (size_t)y * l2.pitch0 + (size_t)x * 4u;
            if (memcmp(e, a, 4u) != 0) {
                if (mismatches == 0u) {
                    first_x = x; first_y = y;
                    memcpy(&exp_px, e, 4u); memcpy(&act_px, a, 4u);
                }
                mismatches++;
            }
        }
    }
    printf("TILED_SYNC %-27s %s sub=%d mismatches=%u",
           label, (st == M2A_OK && mismatches == 0u) ? "PASS" : "FAIL", (int)st, mismatches);
    if (mismatches > 0u) printf(" first=(%u,%u) exp=0x%08x act=0x%08x", first_x, first_y, exp_px, act_px);
    printf("\n");
    m2a_bo_release(bo1); m2a_bo_release(bo2); m2a_bo_release(ctl_bo);
    m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo);
    return (st == M2A_OK && mismatches == 0u);
}

static bool test_cs_copy_2d(struct m2a_device *dev, struct m2a_queue *q,
                            struct m2a_bo *shader_bo, const char *label,
                            uint32_t w, uint32_t h, bool use_tex_samp) {
    return test_cs_copy_2d_fmt(dev, q, shader_bo, label,
                               M2A_FMT_BGRA8_UNORM, M2A_FMT_BGRA8_UNORM,
                               w, h, use_tex_samp);
}

int m2a_kgsl_run_tiled_self_test(struct m2a_device *dev) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct m2a_queue *q = NULL;
    if (m2a_queue_create(dev, 0u, &q) != M2A_OK) return 1;

    struct m2a_bo *init_bo = NULL;
    struct m2a_cmdbuf *init_cb = NULL;
    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &init_bo) == M2A_OK) {
        struct m2a_cs ics;
        if (m2a_cs_init(&ics, init_bo) == M2A_OK && m2a_cmdbuf_begin(q, &init_cb) == M2A_OK) {
            m2a_hw_ops_for_chip(chip)->emit_init_hw(&ics, chip);
            m2a_bo_sync_cache(init_bo, 0ULL, (uint64_t)m2a_cs_dwords(&ics) * 4ULL, M2A_CACHE_CLEAN);
            (void)m2a_cmdbuf_add_ib(init_cb, init_bo, m2a_cs_dwords(&ics));
            (void)submit_cb(init_cb);
            m2a_cmdbuf_release(init_cb);
        }
        m2a_bo_release(init_bo);
    }

    struct m2a_bo *shader_bo = NULL;
    if (m2a_bo_alloc(dev, 8192ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &shader_bo) != M2A_OK) {
        m2a_queue_destroy(q);
        return 1;
    }
    uint8_t *sh_map = (uint8_t *)m2a_bo_cpu_map(shader_bo);
    memset(sh_map, 0, 4096u);
    memcpy(sh_map + SH_OFF_VS_TILED, k_vs_tiled_a840, sizeof(k_vs_tiled_a840));
    memcpy(sh_map + SH_OFF_FS_SAMPLE, k_fs_sample_tex_a840, sizeof(k_fs_sample_tex_a840));
    memcpy(sh_map + SH_OFF_FS_SOLID_UV, k_fs_solid_uv_a840, sizeof(k_fs_solid_uv_a840));
    memcpy(sh_map + SH_OFF_VS_TILED4, k_vs_tiled4_a840, sizeof(k_vs_tiled4_a840));
    memcpy(sh_map + SH_OFF_FS_SAMPLE_LOD, k_fs_sample_lod_a840, sizeof(k_fs_sample_lod_a840));
    memcpy(sh_map + SH_OFF_FS_FBFETCH, k_fs_fb_fetch_add_a840, sizeof(k_fs_fb_fetch_add_a840));
    memcpy(sh_map + SH_OFF_FS_DUAL_SRC, k_fs_dual_src_out_a840, sizeof(k_fs_dual_src_out_a840));
    memcpy(sh_map + SH_OFF_CS_IMG_STORE, k_cs_img_store_a840, sizeof(k_cs_img_store_a840));
    memcpy(sh_map + SH_OFF_CS_TEX_TO_IMG, k_cs_tex_to_img_a840, sizeof(k_cs_tex_to_img_a840));
    memcpy(sh_map + SH_OFF_CS_LDIB_TO_STIB, k_cs_ldib_to_stib_a840, sizeof(k_cs_ldib_to_stib_a840));
    m2a_bo_sync_cache(shader_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    bool ok = true;
    ok &= test_blit_roundtrip(dev, q, "R8_1024_tex", M2A_FMT_R8_UNORM, 1024u, 1024u, false);
    ok &= test_blit_roundtrip(dev, q, "R8_1024_buf", M2A_FMT_R8_UNORM, 1024u, 1024u, true);
    ok &= test_blit_roundtrip(dev, q, "BGRA8_512_tex", M2A_FMT_BGRA8_UNORM, 512u, 512u, false);
    ok &= test_blit_roundtrip(dev, q, "BGRA8_512_buf", M2A_FMT_BGRA8_UNORM, 512u, 512u, true);
    ok &= test_blit_roundtrip(dev, q, "BGRA8_1272x2800_tex", M2A_FMT_BGRA8_UNORM, 1272u, 2800u, false);
    ok &= test_blit_roundtrip(dev, q, "RGBA8_256_tex", M2A_FMT_RGBA8_UNORM, 256u, 256u, false);
    ok &= test_blit_roundtrip(dev, q, "RGBA8_194x237_tex", M2A_FMT_RGBA8_UNORM, 194u, 237u, false);
    ok &= test_blit_roundtrip(dev, q, "RGBA8_194x237_buf", M2A_FMT_RGBA8_UNORM, 194u, 237u, true);
    ok &= test_blit_roundtrip(dev, q, "RGBA16F_128_tex", M2A_FMT_RGBA16_FLOAT, 128u, 128u, false);
    ok &= test_blit_unaligned_src(dev, q, "BGRA8_1272x2800_buf_p5088", M2A_FMT_BGRA8_UNORM, 1272u, 2800u, 5088u);
    ok &= test_blit_unaligned_src(dev, q, "R8_100x100_buf_p100", M2A_FMT_R8_UNORM, 100u, 100u, 100u);

    ok &= test_tiled_sample(dev, q, shader_bo, "ctl_lin_RGBA8_256", M2A_FMT_RGBA8_UNORM, 256u, 256u, false, false, false);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_R8_1024", M2A_FMT_R8_UNORM, 1024u, 1024u, true, true, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut0_R8_1024", M2A_FMT_R8_UNORM, 1024u, 1024u, true, false, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_BGRA8_512", M2A_FMT_BGRA8_UNORM, 512u, 512u, true, true, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut0_BGRA8_512", M2A_FMT_BGRA8_UNORM, 512u, 512u, true, false, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_RGBA8_256", M2A_FMT_RGBA8_UNORM, 256u, 256u, true, true, false);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_RGBA8_194x237", M2A_FMT_RGBA8_UNORM, 194u, 237u, true, true, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut0_RGBA8_194x237", M2A_FMT_RGBA8_UNORM, 194u, 237u, true, false, true);
    ok &= test_astc4x4_sample(dev, q, shader_bo, "astc4x4_lin_mut0_256", 256u, 256u, false, false);
    ok &= test_astc4x4_sample(dev, q, shader_bo, "astc4x4_lin_mut1_256", 256u, 256u, false, true);
    ok &= test_astc4x4_sample(dev, q, shader_bo, "astc4x4_lin_mut0_1272x2800", 1272u, 2800u, false, false);
    ok &= test_astc4x4_sample(dev, q, shader_bo, "astc4x4_lin_mut1_1272x2800", 1272u, 2800u, false, true);

    ok &= test_render_to_tiled(dev, q, shader_bo, "rt_BGRA8_256_sysmem", M2A_FMT_BGRA8_UNORM, 256u, 256u, A7XX_RP_MODE_FORCE_SYSMEM);
    ok &= test_render_to_tiled(dev, q, shader_bo, "rt_BGRA8_256_gmem", M2A_FMT_BGRA8_UNORM, 256u, 256u, A7XX_RP_MODE_FORCE_GMEM);
    ok &= test_render_to_tiled(dev, q, shader_bo, "rt_RGBA8_194x237_sysmem", M2A_FMT_RGBA8_UNORM, 194u, 237u, A7XX_RP_MODE_FORCE_SYSMEM);
    ok &= test_render_to_tiled(dev, q, shader_bo, "rt_RGBA8_194x237_gmem", M2A_FMT_RGBA8_UNORM, 194u, 237u, A7XX_RP_MODE_FORCE_GMEM);

    /* Step 1 extended A840 blind-spot coverage */
    ok &= test_blit_unaligned_src_ex(dev, q, "RGBA16F_204x204_buf_p1632", M2A_FMT_RGBA16_FLOAT, 204u, 204u, 1632u, 0u);
    ok &= test_blit_unaligned_src_ex(dev, q, "BGRA8_64x64_buf_off16", M2A_FMT_BGRA8_UNORM, 64u, 64u, 256u, 16u);
    ok &= test_blit_unaligned_src_ex(dev, q, "BGRA8_64x64_buf_off32", M2A_FMT_BGRA8_UNORM, 64u, 64u, 256u, 32u);
    ok &= test_blit_unaligned_src_ex(dev, q, "ASTC_raw_318x700_p5088", M2A_FMT_RGBA32_UINT, 318u, 700u, 5088u, 0u);

    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_A8_256", M2A_FMT_A8_UNORM, 256u, 256u, true, true, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_RG8_256", M2A_FMT_RG8_UNORM, 256u, 256u, true, true, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_R16F_256", M2A_FMT_R16_FLOAT, 256u, 256u, true, true, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_RGBA16F_204", M2A_FMT_RGBA16_FLOAT, 204u, 204u, true, true, true);
    ok &= test_tiled_sample(dev, q, shader_bo, "tiled_mut1_BGRA8srgb_256", M2A_FMT_BGRA8_SRGB, 256u, 256u, true, true, true);

    ok &= test_tiled_mip_sample(dev, q, shader_bo, "mip4_BGRA8_512", M2A_FMT_BGRA8_UNORM, 512u, 512u, 4u);
    ok &= test_tiled_mip_sample(dev, q, shader_bo, "mip4_R8_1024", M2A_FMT_R8_UNORM, 1024u, 1024u, 4u);
    ok &= test_tiled_mip_sample(dev, q, shader_bo, "mip4_BGRA8_64_linfb", M2A_FMT_BGRA8_UNORM, 64u, 64u, 4u);

    static const uint8_t k_astc4_w[16] = {0x42,0x80,0x29,0xb8,0x51,0xe0,0x91,0x79,0x00,0xff,0x01,0x00,0x8d,0x8d,0x8d,0x8d};
    static const uint32_t k_astc4_ldr_px[16] = {
        0xaa9a6a56u,0x80c82814u,0xff3cf0dcu,0xd56aae9au, 0xaa9a6a56u,0x80c82814u,0xff3cf0dcu,0xd56aae9au,
        0xaa9a6a56u,0x80c82814u,0xff3cf0dcu,0xd56aae9au, 0xaa9a6a56u,0x80c82814u,0xff3cf0dcu,0xd56aae9au,
    };
    static const uint32_t k_astc4_srgb_px[16] = {
        0xaa522518u,0x80930502u,0xff0cdeb7u,0xd5256c52u, 0xaa522518u,0x80930502u,0xff0cdeb7u,0xd5256c52u,
        0xaa522518u,0x80930502u,0xff0cdeb7u,0xd5256c52u, 0xaa522518u,0x80930502u,0xff0cdeb7u,0xd5256c52u,
    };
    static const uint8_t k_astc8_w[16] = {0x41,0x81,0x29,0xb8,0x51,0xe0,0x91,0x79,0x00,0xff,0x01,0x00,0x8d,0x8d,0x8d,0x8d};
    static const uint32_t k_astc8_ldr_px[64] = {
        0xff3cf0dcu,0xa89c6653u,0x80c82814u,0x80c82814u,0x80c82814u,0xc7799985u,0xff3cf0dcu,0xff3cf0dcu,
        0xc7799985u,0xc0828c78u,0xb88b806bu,0xb094735fu,0x88bf3421u,0xa89c6653u,0xc7799985u,0xc7799985u,
        0x90b7412du,0xd768b29du,0xef4dd7c3u,0xdf5fbeaau,0x90b7412du,0x88bf3421u,0x90b7412du,0x90b7412du,
        0xa89c6653u,0xe756cbb7u,0xef4dd7c3u,0xd768b29du,0xa89c6653u,0xa89c6653u,0xa0a55a46u,0x80c82814u,
        0xd768b29du,0xef4dd7c3u,0xd768b29du,0xa89c6653u,0xd768b29du,0xd768b29du,0xc0828c78u,0x80c82814u,
        0xef4dd7c3u,0xef4dd7c3u,0xc7799985u,0xa0a55a46u,0xef4dd7c3u,0xf745e4d0u,0xdf5fbeaau,0x90b7412du,
        0xb88b806bu,0xb88b806bu,0xc0828c78u,0xcf71a591u,0xf745e4d0u,0xd768b29du,0xb88b806bu,0xc7799985u,
        0x80c82814u,0x80c82814u,0xb88b806bu,0xff3cf0dcu,0xff3cf0dcu,0xb88b806bu,0xa0a55a46u,0xff3cf0dcu,
    };
    ok &= test_astc_weighted_sample(dev, q, shader_bo, "astcw_4x4_ldr_64", M2A_FMT_ASTC_4x4_LDR, 64u, 64u, 4u, 4u, k_astc4_w, k_astc4_ldr_px);
    ok &= test_astc_weighted_sample(dev, q, shader_bo, "astcw_4x4_srgb_64", M2A_FMT_ASTC_4x4_SRGB, 64u, 64u, 4u, 4u, k_astc4_w, k_astc4_srgb_px);
    ok &= test_astc_weighted_sample(dev, q, shader_bo, "astcw_8x8_ldr_64", M2A_FMT_ASTC_8x8_LDR, 64u, 64u, 8u, 8u, k_astc8_w, k_astc8_ldr_px);
    ok &= test_astc_weighted_sample(dev, q, shader_bo, "astcw_4x4_ldr_1272x2800", M2A_FMT_ASTC_4x4_LDR, 1272u, 2800u, 4u, 4u, k_astc4_w, k_astc4_ldr_px);

    ok &= test_render_to_tiled(dev, q, shader_bo, "rt_BGRA8srgb_256_sysmem", M2A_FMT_BGRA8_SRGB, 256u, 256u, A7XX_RP_MODE_FORCE_SYSMEM);
    ok &= test_render_to_tiled(dev, q, shader_bo, "rt_BGRA8srgb_256_gmem", M2A_FMT_BGRA8_SRGB, 256u, 256u, A7XX_RP_MODE_FORCE_GMEM);
    ok &= test_render_to_tiled_ex(dev, q, shader_bo, "rt_BGRA8srgb_1272x2800_tm0_gm", M2A_FMT_BGRA8_SRGB, 1272u, 2800u, A7XX_RP_MODE_FORCE_GMEM, false);
    ok &= test_render_to_tiled_ex(dev, q, shader_bo, "rt_BGRA8_1272x2800_tm3_gm", M2A_FMT_BGRA8_UNORM, 1272u, 2800u, A7XX_RP_MODE_FORCE_GMEM, true);
    ok &= test_render_to_tiled(dev, q, shader_bo, "rt_RGBA16F_204_sysmem", M2A_FMT_RGBA16_FLOAT, 204u, 204u, A7XX_RP_MODE_FORCE_SYSMEM);
    ok &= test_render_to_tiled(dev, q, shader_bo, "rt_RGBA16F_204_gmem", M2A_FMT_RGBA16_FLOAT, 204u, 204u, A7XX_RP_MODE_FORCE_GMEM);

    ok &= test_gmem_fb_fetch(dev, q, shader_bo, "fbf_BGRA8_256_sysmem", 256u, 256u, A7XX_RP_MODE_FORCE_SYSMEM);
    ok &= test_gmem_fb_fetch(dev, q, shader_bo, "fbf_BGRA8_256_gmem", 256u, 256u, A7XX_RP_MODE_FORCE_GMEM);
    ok &= test_gmem_fb_fetch(dev, q, shader_bo, "fbf_BGRA8_1272x2800_gmem", 1272u, 2800u, A7XX_RP_MODE_FORCE_GMEM);

    ok &= test_blend_and_dual_src(dev, q, shader_bo, "blnd_BGRA8_256_sys", M2A_FMT_BGRA8_UNORM, 256u, 256u, A7XX_RP_MODE_FORCE_SYSMEM, false);
    ok &= test_blend_and_dual_src(dev, q, shader_bo, "blnd_BGRA8_256_gmem", M2A_FMT_BGRA8_UNORM, 256u, 256u, A7XX_RP_MODE_FORCE_GMEM, false);
    ok &= test_blend_and_dual_src(dev, q, shader_bo, "dual_BGRA8_256_sys", M2A_FMT_BGRA8_UNORM, 256u, 256u, A7XX_RP_MODE_FORCE_SYSMEM, true);
    ok &= test_blend_and_dual_src(dev, q, shader_bo, "dual_BGRA8_256_gmem", M2A_FMT_BGRA8_UNORM, 256u, 256u, A7XX_RP_MODE_FORCE_GMEM, true);
    ok &= test_blend_and_dual_src(dev, q, shader_bo, "dual_RGBA16F_256_gmem", M2A_FMT_RGBA16_FLOAT, 256u, 256u, A7XX_RP_MODE_FORCE_GMEM, true);

    ok &= test_cs_storage_image_2d(dev, q, shader_bo, "cs_img_RGBA8_64x64", M2A_FMT_RGBA8_UNORM, 64u, 64u);
    ok &= test_cs_storage_image_2d(dev, q, shader_bo, "cs_img_BGRA8_87x87", M2A_FMT_BGRA8_UNORM, 87u, 87u);
    ok &= test_cs_storage_image_tile3(dev, q, shader_bo, "cs_img_TILE3_BGRA8_87x87", 87u, 87u);
    ok &= test_cs_copy_2d(dev, q, shader_bo, "cs_tex_to_img_BGRA8_87x87", 87u, 87u, true);
    ok &= test_cs_copy_2d(dev, q, shader_bo, "cs_ldib_to_stib_BGRA8_87x87", 87u, 87u, false);
    ok &= test_cs_copy_2d_fmt(dev, q, shader_bo, "cs_tex_BGRA8_to_RGBA16F_126x60",
                              M2A_FMT_BGRA8_UNORM, M2A_FMT_RGBA16_FLOAT, 126u, 60u, true);
    ok &= test_cs_copy_2d_fmt(dev, q, shader_bo, "cs_tex_RGBA16F_to_RGBA8_62x29",
                              M2A_FMT_RGBA16_FLOAT, M2A_FMT_RGBA8_UNORM, 62u, 29u, true);
    ok &= test_sysmem_raw_ccu_to_tex_512(dev, q, shader_bo, "sysmem_raw_ccu_to_tex_512");

    printf("TILED_SELF_TEST %s\n", ok ? "ALL_PASS" : "SOME_FAIL");
    m2a_bo_release(shader_bo);
    m2a_queue_destroy(q);
    return ok ? 0 : 2;
}