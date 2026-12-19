#ifndef M2A_A7XX_TEXTURE_H
#define M2A_A7XX_TEXTURE_H

#include "hw/adreno/adreno_pm4.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M2A_A7XX_MAX_MIP_LEVELS 15u

enum a7xx_pixel_format {
    M2A_FMT_NONE = 0,
    M2A_FMT_A8_UNORM,
    M2A_FMT_R8_UNORM,
    M2A_FMT_R8_SNORM,
    M2A_FMT_R8_UINT,
    M2A_FMT_R8_SINT,
    M2A_FMT_BGR5A1_UNORM,
    M2A_FMT_R16_UNORM,
    M2A_FMT_R16_SNORM,
    M2A_FMT_R16_FLOAT,
    M2A_FMT_R16_UINT,
    M2A_FMT_R16_SINT,
    M2A_FMT_RG8_UNORM,
    M2A_FMT_RG8_SNORM,
    M2A_FMT_RG8_UINT,
    M2A_FMT_RG8_SINT,
    M2A_FMT_RGB8_UNORM,
    M2A_FMT_RGB8_SNORM,
    M2A_FMT_RGB8_UINT,
    M2A_FMT_RGB8_SINT,
    M2A_FMT_RG16_UNORM,
    M2A_FMT_RG16_SNORM,
    M2A_FMT_RG16_FLOAT,
    M2A_FMT_RG16_UINT,
    M2A_FMT_RG16_SINT,
    M2A_FMT_RGB16_UNORM,
    M2A_FMT_RGB16_SNORM,
    M2A_FMT_RGB16_FLOAT,
    M2A_FMT_RGB16_UINT,
    M2A_FMT_RGB16_SINT,
    M2A_FMT_RGBA8_UNORM,
    M2A_FMT_RGBA8_SRGB,
    M2A_FMT_RGBA8_SNORM,
    M2A_FMT_RGBA8_UINT,
    M2A_FMT_RGBA8_SINT,
    M2A_FMT_BGRA8_UNORM,
    M2A_FMT_BGRA8_SRGB,
    M2A_FMT_RGB10A2_UNORM,
    M2A_FMT_BGR10A2_UNORM,
    M2A_FMT_RGB10A2_SNORM,
    M2A_FMT_RGBA16_UNORM,
    M2A_FMT_RGBA16_SNORM,
    M2A_FMT_RGBA16_FLOAT,
    M2A_FMT_RGBA16_UINT,
    M2A_FMT_RGBA16_SINT,
    M2A_FMT_R32_FLOAT,
    M2A_FMT_R32_SINT,
    M2A_FMT_RG32_FLOAT,
    M2A_FMT_RG32_UINT,
    M2A_FMT_RG32_SINT,
    M2A_FMT_RGB32_FLOAT,
    M2A_FMT_RGB32_UINT,
    M2A_FMT_RGB32_SINT,
    M2A_FMT_RGBA32_FLOAT,
    M2A_FMT_RGBA32_SINT,
    M2A_FMT_R32_UINT,
    M2A_FMT_RGBA32_UINT,
    M2A_FMT_D16_UNORM,
    M2A_FMT_D32_FLOAT,
    M2A_FMT_D24_UNORM_S8_UINT,
    M2A_FMT_S8_UINT,
    M2A_FMT_D32_FLOAT_S8_UINT,
    M2A_FMT_ASTC_4x4_LDR,
    M2A_FMT_ASTC_5x4_LDR,
    M2A_FMT_ASTC_5x5_LDR,
    M2A_FMT_ASTC_6x5_LDR,
    M2A_FMT_ASTC_6x6_LDR,
    M2A_FMT_ASTC_8x5_LDR,
    M2A_FMT_ASTC_8x6_LDR,
    M2A_FMT_ASTC_8x8_LDR,
    M2A_FMT_ASTC_10x5_LDR,
    M2A_FMT_ASTC_10x6_LDR,
    M2A_FMT_ASTC_10x8_LDR,
    M2A_FMT_ASTC_10x10_LDR,
    M2A_FMT_ASTC_12x10_LDR,
    M2A_FMT_ASTC_12x12_LDR,
    M2A_FMT_ASTC_4x4_SRGB,
    M2A_FMT_ASTC_5x4_SRGB,
    M2A_FMT_ASTC_5x5_SRGB,
    M2A_FMT_ASTC_6x5_SRGB,
    M2A_FMT_ASTC_6x6_SRGB,
    M2A_FMT_ASTC_8x5_SRGB,
    M2A_FMT_ASTC_8x6_SRGB,
    M2A_FMT_ASTC_8x8_SRGB,
    M2A_FMT_ASTC_10x5_SRGB,
    M2A_FMT_ASTC_10x6_SRGB,
    M2A_FMT_ASTC_10x8_SRGB,
    M2A_FMT_ASTC_10x10_SRGB,
    M2A_FMT_ASTC_12x10_SRGB,
    M2A_FMT_ASTC_12x12_SRGB,
};

enum a7xx_tile_mode {
    A7XX_TILE_LINEAR = 0,
    A7XX_TILE_2      = 2,
    A7XX_TILE_3      = 3,
};

enum a7xx_tex_type {
    A7XX_TEX_TYPE_1D         = 0,
    A7XX_TEX_TYPE_2D         = 1,
    A7XX_TEX_TYPE_CUBE       = 2,
    A7XX_TEX_TYPE_3D         = 3,
    A7XX_TEX_TYPE_BUFFER     = 4,
    A7XX_TEX_TYPE_IMG_BUFFER = 5,
};

enum a7xx_tex_swiz {
    A7XX_TEX_SWIZ_X    = 0,
    A7XX_TEX_SWIZ_Y    = 1,
    A7XX_TEX_SWIZ_Z    = 2,
    A7XX_TEX_SWIZ_W    = 3,
    A7XX_TEX_SWIZ_ZERO = 4,
    A7XX_TEX_SWIZ_ONE  = 5,
};

enum a7xx_tex_filter {
    A7XX_TEX_FILTER_NEAREST = 0,
    A7XX_TEX_FILTER_LINEAR  = 1,
    A7XX_TEX_FILTER_ANISO   = 2,
    A7XX_TEX_FILTER_CUBIC   = 3,
};

enum a7xx_tex_wrap {
    A7XX_TEX_WRAP_REPEAT          = 0,
    A7XX_TEX_WRAP_CLAMP_TO_EDGE   = 1,
    A7XX_TEX_WRAP_MIRROR_REPEAT   = 2,
    A7XX_TEX_WRAP_CLAMP_TO_BORDER = 3,
    A7XX_TEX_WRAP_MIRROR_CLAMP    = 4,
};

enum a7xx_tex_mipfilter {
    A7XX_MIPFILTER_NONE    = 0,
    A7XX_MIPFILTER_NEAREST = 1,
    A7XX_MIPFILTER_LINEAR  = 2,
};

enum a7xx_compare_op {
    A7XX_CMP_NEVER   = 0,
    A7XX_CMP_LESS    = 1,
    A7XX_CMP_EQUAL   = 2,
    A7XX_CMP_LEQUAL  = 3,
    A7XX_CMP_GREATER = 4,
    A7XX_CMP_NEQUAL  = 5,
    A7XX_CMP_GEQUAL  = 6,
    A7XX_CMP_ALWAYS  = 7,
};

enum a7xx_tex_usage_flags {
    M2A_TEX_USAGE_SHADER_READ   = 1u << 0,
    M2A_TEX_USAGE_SHADER_WRITE  = 1u << 1,
    M2A_TEX_USAGE_RENDER_TARGET = 1u << 2,
    M2A_TEX_USAGE_LINEAR        = 1u << 3,
    M2A_TEX_USAGE_ALLOW_UBWC    = 1u << 4,
    M2A_TEX_USAGE_MUTABLE       = 1u << 5,
};

struct a7xx_format_hw_info {
    uint8_t  cpp;
    uint8_t  channels;
    uint8_t  vtx_fmt;
    uint8_t  tex_fmt;
    uint8_t  rb_fmt;
    uint8_t  swap;
    uint8_t  depth_fmt;
    uint8_t  ifmt_2d;
    bool     is_srgb;
    bool     is_depth;
    bool     is_stencil;
    bool     is_int;
    bool     is_uint;
    bool     has_alpha;
    uint8_t  block_w;
    uint8_t  block_h;
    bool     is_compressed;
};

static inline uint32_t a7xx_fmt_block_w(const struct a7xx_format_hw_info *fi) {
    return (fi && fi->block_w > 1u) ? (uint32_t)fi->block_w : 1u;
}

static inline uint32_t a7xx_fmt_block_h(const struct a7xx_format_hw_info *fi) {
    return (fi && fi->block_h > 1u) ? (uint32_t)fi->block_h : 1u;
}

struct a7xx_tex_slice {
    uint32_t offset;
    uint32_t pitch;
    uint32_t size0;
};

struct a7xx_tex_desc {
    enum a7xx_pixel_format format;
    enum a7xx_tex_type     type;
    uint32_t               width;
    uint32_t               height;
    uint32_t               depth;
    uint32_t               mip_levels;
    uint32_t               array_layers;
    uint32_t               samples;
    uint32_t               usage_flags;
    uint32_t               explicit_pitch; /* 0 => auto-compute aligned pitch */
};

struct a7xx_tex_layout {
    enum a7xx_pixel_format format;
    enum a7xx_tex_type     type;
    enum a7xx_tile_mode    tile_mode;
    uint32_t               width0;
    uint32_t               height0;
    uint32_t               depth0;
    uint32_t               mip_levels;
    uint32_t               array_layers;
    uint32_t               samples;
    uint8_t                cpp;
    uint8_t                cpp_shift;
    uint8_t                pitchalign; /* log2(pitchalign_bytes) */
    bool                   tile_all;
    bool                   ubwc_enabled;
    bool                   is_mutable;
    const struct adreno_gen_ops *gen;
    uint32_t               pitch0;
    uint32_t               ubwc_width0;
    uint64_t               layer_size;
    uint64_t               ubwc_layer_size;
    uint64_t               total_size;
    uint32_t               base_align;
    struct a7xx_tex_slice  slices[M2A_A7XX_MAX_MIP_LEVELS];
    struct a7xx_tex_slice  ubwc_slices[M2A_A7XX_MAX_MIP_LEVELS];
    uint64_t               stencil_offset;
    uint32_t               stencil_pitch;
    uint64_t               stencil_array_pitch;
    enum a7xx_tile_mode    stencil_tile_mode;
};

struct a7xx_tex_view_desc {
    const struct a7xx_tex_layout *layout;
    uint64_t                      base_iova;
    enum a7xx_pixel_format        format_override; /* M2A_FMT_NONE => layout->format */
    uint32_t                      base_mip;
    uint32_t                      mip_count;
    uint32_t                      base_layer;
    uint32_t                      layer_count;
    float                         min_lod_clamp;
    enum a7xx_tex_swiz            swiz[4];
};

struct a7xx_sampler_desc {
    enum a7xx_tex_filter    mag_filter;
    enum a7xx_tex_filter    min_filter;
    enum a7xx_tex_mipfilter mip_filter;
    enum a7xx_tex_wrap      wrap_s;
    enum a7xx_tex_wrap      wrap_t;
    enum a7xx_tex_wrap      wrap_r;
    uint32_t                max_aniso;
    float                   mip_lod_bias;
    float                   min_lod;
    float                   max_lod;
    bool                    compare_enable;
    enum a7xx_compare_op    compare_op;
    bool                    unnormalized_coords;
    uint32_t                border_color_idx;
    const struct adreno_gen_ops *gen;
};

/* Returns A7xx hardware format encoding metadata for the given pixel format. */
const struct a7xx_format_hw_info *a7xx_get_format_info(enum a7xx_pixel_format fmt);

/* Computes A750 pitch, slice, and UBWC layout, downgrading UBWC on ShaderWrite. */
m2a_status_t a7xx_tex_layout_init(struct a7xx_tex_layout *out,
                                  const struct a7xx_tex_desc *desc,
                                  const struct m2a_chip_info *chip);

/* Returns tile mode for a specific mip level (small mips fall back to linear). */
enum a7xx_tile_mode a7xx_tex_mip_tile_mode(const struct a7xx_tex_layout *layout, uint32_t level);

/* Returns pitch in bytes for a specific mip level. */
uint32_t a7xx_tex_mip_pitch(const struct a7xx_tex_layout *layout, uint32_t level);

/* Returns byte offset of (level, layer) inside the texture BO. */
uint64_t a7xx_tex_surface_offset(const struct a7xx_tex_layout *layout,
                                 uint32_t level, uint32_t layer);

/* Returns UBWC metadata byte offset of (level, layer) inside the texture BO. */
uint64_t a7xx_tex_ubwc_offset(const struct a7xx_tex_layout *layout,
                              uint32_t level, uint32_t layer);

/* Packs a 64-byte A750 texture constant descriptor (TEX_CONST_0..15). */
m2a_status_t a7xx_pack_tex_const64(uint32_t out_dwords[16],
                                   const struct a7xx_tex_view_desc *view);

/* Packs a 64-byte A750 storage image descriptor (IBO/TEX_CONST_0..15). */
m2a_status_t a7xx_pack_storage_const64(uint32_t out_dwords[16],
                                       const struct a7xx_tex_view_desc *view);

/* Packs a 16-byte A750 sampler descriptor (TEX_SAMP_0..3). */
void a7xx_pack_tex_samp16(uint32_t out_dwords[4],
                          const struct a7xx_sampler_desc *samp);

/* Returns hardware log2 sample count encoding (1->0, 2->1, 4->2, 8->3). */
uint32_t a7xx_samples_log2(uint32_t samples);

/* Encodes RB/SP surface info words for MRT, GMEM Blit/Resolve, and 2D Blit targets. */
uint32_t a7xx_encode_rb_mrt_buf_info(const struct a7xx_tex_layout *layout,
                                     enum a7xx_pixel_format fmt, uint32_t level);
uint32_t a7xx_encode_sp_fs_mrt_reg(enum a7xx_pixel_format fmt);
uint32_t a7xx_encode_rb_blit_dst_info(const struct a7xx_tex_layout *layout,
                                      enum a7xx_pixel_format fmt, uint32_t level,
                                      bool mutable_en);
uint32_t a7xx_encode_rb_2d_dst_info(const struct a7xx_tex_layout *layout,
                                    enum a7xx_pixel_format fmt, uint32_t level);
uint32_t a7xx_encode_sp_ps_2d_src_info(const struct a7xx_tex_layout *layout,
                                       enum a7xx_pixel_format fmt, uint32_t level,
                                       bool bilinear_filter);

#ifdef __cplusplus
}
#endif

#endif /* M2A_A7XX_TEXTURE_H */
