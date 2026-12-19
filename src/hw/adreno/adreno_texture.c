#include "hw/adreno/adreno_texture.h"

#include <string.h>

enum {
    HW_FMT_A8_UNORM                    = 2u,
    HW_FMT_8_UNORM                     = 3u,
    HW_FMT_8_SNORM                     = 4u,
    HW_FMT_8_UINT                      = 5u,
    HW_FMT_8_SINT                      = 6u,
    HW_FMT_5_5_5_1_UNORM               = 10u,
    HW_FMT_8_8_UNORM                   = 15u,
    HW_FMT_8_8_SNORM                   = 16u,
    HW_FMT_8_8_UINT                    = 17u,
    HW_FMT_8_8_SINT                    = 18u,
    HW_FMT_16_UNORM                    = 21u,
    HW_FMT_16_SNORM                    = 22u,
    HW_FMT_16_FLOAT                    = 23u,
    HW_FMT_16_UINT                     = 24u,
    HW_FMT_16_SINT                     = 25u,
    HW_FMT_8_8_8_UNORM                 = 33u,
    HW_FMT_8_8_8_SNORM                 = 34u,
    HW_FMT_8_8_8_UINT                  = 35u,
    HW_FMT_8_8_8_SINT                  = 36u,
    HW_FMT_8_8_8_8_UNORM               = 48u,
    HW_FMT_8_8_8_8_SNORM               = 50u,
    HW_FMT_8_8_8_8_UINT                = 51u,
    HW_FMT_8_8_8_8_SINT                = 52u,
    HW_FMT_10_10_10_2_UNORM            = 54u,
    HW_FMT_10_10_10_2_UNORM_DEST       = 55u,
    HW_FMT_10_10_10_2_SNORM            = 57u,
    HW_FMT_16_16_UNORM                 = 67u,
    HW_FMT_16_16_SNORM                 = 68u,
    HW_FMT_16_16_FLOAT                 = 69u,
    HW_FMT_16_16_UINT                  = 70u,
    HW_FMT_16_16_SINT                  = 71u,
    HW_FMT_32_FLOAT                    = 74u,
    HW_FMT_32_UINT                     = 75u,
    HW_FMT_32_SINT                     = 76u,
    HW_FMT_16_16_16_UNORM              = 88u,
    HW_FMT_16_16_16_SNORM              = 89u,
    HW_FMT_16_16_16_FLOAT              = 90u,
    HW_FMT_16_16_16_UINT               = 91u,
    HW_FMT_16_16_16_SINT               = 92u,
    HW_FMT_16_16_16_16_UNORM           = 96u,
    HW_FMT_16_16_16_16_SNORM           = 97u,
    HW_FMT_16_16_16_16_FLOAT           = 98u,
    HW_FMT_16_16_16_16_UINT            = 99u,
    HW_FMT_16_16_16_16_SINT            = 100u,
    HW_FMT_32_32_FLOAT                 = 103u,
    HW_FMT_32_32_UINT                  = 104u,
    HW_FMT_32_32_SINT                  = 105u,
    HW_FMT_32_32_32_UINT               = 114u,
    HW_FMT_32_32_32_SINT               = 115u,
    HW_FMT_32_32_32_FLOAT              = 116u,
    HW_FMT_32_32_32_32_FLOAT           = 130u,
    HW_FMT_32_32_32_32_UINT            = 131u,
    HW_FMT_32_32_32_32_SINT            = 132u,
    HW_FMT_Z24_UNORM_S8_UINT_AS_RGBA8  = 145u,
    HW_FMT_Z24_UNORM_S8_UINT           = 160u,
    HW_FMT_ASTC_4x4                    = 193u,
    HW_FMT_ASTC_5x4                    = 194u,
    HW_FMT_ASTC_5x5                    = 195u,
    HW_FMT_ASTC_6x5                    = 196u,
    HW_FMT_ASTC_6x6                    = 197u,
    HW_FMT_ASTC_8x5                    = 198u,
    HW_FMT_ASTC_8x6                    = 199u,
    HW_FMT_ASTC_8x8                    = 200u,
    HW_FMT_ASTC_10x5                   = 201u,
    HW_FMT_ASTC_10x6                   = 202u,
    HW_FMT_ASTC_10x8                   = 203u,
    HW_FMT_ASTC_10x10                  = 204u,
    HW_FMT_ASTC_12x10                  = 205u,
    HW_FMT_ASTC_12x12                  = 206u,
    HW_FMT_NONE                        = 255u,

    HW_SWAP_WZYX = 0u,
    HW_SWAP_WXYZ = 1u,

    HW_DEPTH_NONE = 0u,
    HW_DEPTH_16   = 1u,
    HW_DEPTH_24_8 = 2u,
    HW_DEPTH_32   = 4u,

    HW_2D_IFMT_RAW         = 0u,
    HW_2D_IFMT_UNORM8_SRGB = 1u,
    HW_2D_IFMT_FLOAT16     = 3u,
    HW_2D_IFMT_FLOAT32     = 4u,
    HW_2D_IFMT_INT32       = 7u,
    HW_2D_IFMT_UNORM8      = 16u,
};

static const struct a7xx_format_hw_info g_format_table[] = {
    [M2A_FMT_NONE] = {
        .cpp = 0u, .channels = 0u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_NONE,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW,
    },
    [M2A_FMT_A8_UNORM] = {
        .cpp = 1u, .channels = 1u, .vtx_fmt = HW_FMT_8_UNORM, .tex_fmt = HW_FMT_A8_UNORM,
        .rb_fmt = HW_FMT_A8_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = true,
    },
    [M2A_FMT_R8_UNORM] = {
        .cpp = 1u, .channels = 1u, .vtx_fmt = HW_FMT_8_UNORM, .tex_fmt = HW_FMT_8_UNORM,
        .rb_fmt = HW_FMT_8_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = false,
    },
    [M2A_FMT_R8_SNORM] = {
        .cpp = 1u, .channels = 1u, .vtx_fmt = HW_FMT_8_SNORM, .tex_fmt = HW_FMT_8_SNORM,
        .rb_fmt = HW_FMT_8_SNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = false,
    },
    [M2A_FMT_R8_UINT] = {
        .cpp = 1u, .channels = 1u, .vtx_fmt = HW_FMT_8_UINT, .tex_fmt = HW_FMT_8_UINT,
        .rb_fmt = HW_FMT_8_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_R8_SINT] = {
        .cpp = 1u, .channels = 1u, .vtx_fmt = HW_FMT_8_SINT, .tex_fmt = HW_FMT_8_SINT,
        .rb_fmt = HW_FMT_8_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_BGR5A1_UNORM] = {
        .cpp = 2u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_5_5_5_1_UNORM,
        .rb_fmt = HW_FMT_5_5_5_1_UNORM, .swap = HW_SWAP_WXYZ, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = true,
    },
    [M2A_FMT_R16_UNORM] = {
        .cpp = 2u, .channels = 1u, .vtx_fmt = HW_FMT_16_UNORM, .tex_fmt = HW_FMT_16_UNORM,
        .rb_fmt = HW_FMT_16_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = false,
    },
    [M2A_FMT_R16_SNORM] = {
        .cpp = 2u, .channels = 1u, .vtx_fmt = HW_FMT_16_SNORM, .tex_fmt = HW_FMT_16_SNORM,
        .rb_fmt = HW_FMT_16_SNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = false,
    },
    [M2A_FMT_R16_FLOAT] = {
        .cpp = 2u, .channels = 1u, .vtx_fmt = HW_FMT_16_FLOAT, .tex_fmt = HW_FMT_16_FLOAT,
        .rb_fmt = HW_FMT_16_FLOAT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT16, .has_alpha = false,
    },
    [M2A_FMT_R16_UINT] = {
        .cpp = 2u, .channels = 1u, .vtx_fmt = HW_FMT_16_UINT, .tex_fmt = HW_FMT_16_UINT,
        .rb_fmt = HW_FMT_16_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_R16_SINT] = {
        .cpp = 2u, .channels = 1u, .vtx_fmt = HW_FMT_16_SINT, .tex_fmt = HW_FMT_16_SINT,
        .rb_fmt = HW_FMT_16_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_RG8_UNORM] = {
        .cpp = 2u, .channels = 2u, .vtx_fmt = HW_FMT_8_8_UNORM, .tex_fmt = HW_FMT_8_8_UNORM,
        .rb_fmt = HW_FMT_8_8_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = false,
    },
    [M2A_FMT_RG8_SNORM] = {
        .cpp = 2u, .channels = 2u, .vtx_fmt = HW_FMT_8_8_SNORM, .tex_fmt = HW_FMT_8_8_SNORM,
        .rb_fmt = HW_FMT_8_8_SNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = false,
    },
    [M2A_FMT_RG8_UINT] = {
        .cpp = 2u, .channels = 2u, .vtx_fmt = HW_FMT_8_8_UINT, .tex_fmt = HW_FMT_8_8_UINT,
        .rb_fmt = HW_FMT_8_8_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_RG8_SINT] = {
        .cpp = 2u, .channels = 2u, .vtx_fmt = HW_FMT_8_8_SINT, .tex_fmt = HW_FMT_8_8_SINT,
        .rb_fmt = HW_FMT_8_8_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_RGB8_UNORM] = {
        .cpp = 3u, .channels = 3u, .vtx_fmt = HW_FMT_8_8_8_UNORM, .tex_fmt = HW_FMT_8_8_8_UNORM,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .has_alpha = false,
    },
    [M2A_FMT_RGB8_SNORM] = {
        .cpp = 3u, .channels = 3u, .vtx_fmt = HW_FMT_8_8_8_SNORM, .tex_fmt = HW_FMT_8_8_8_SNORM,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .has_alpha = false,
    },
    [M2A_FMT_RGB8_UINT] = {
        .cpp = 3u, .channels = 3u, .vtx_fmt = HW_FMT_8_8_8_UINT, .tex_fmt = HW_FMT_8_8_8_UINT,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_RGB8_SINT] = {
        .cpp = 3u, .channels = 3u, .vtx_fmt = HW_FMT_8_8_8_SINT, .tex_fmt = HW_FMT_8_8_8_SINT,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_RG16_UNORM] = {
        .cpp = 4u, .channels = 2u, .vtx_fmt = HW_FMT_16_16_UNORM, .tex_fmt = HW_FMT_16_16_UNORM,
        .rb_fmt = HW_FMT_16_16_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = false,
    },
    [M2A_FMT_RG16_SNORM] = {
        .cpp = 4u, .channels = 2u, .vtx_fmt = HW_FMT_16_16_SNORM, .tex_fmt = HW_FMT_16_16_SNORM,
        .rb_fmt = HW_FMT_16_16_SNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = false,
    },
    [M2A_FMT_RG16_FLOAT] = {
        .cpp = 4u, .channels = 2u, .vtx_fmt = HW_FMT_16_16_FLOAT, .tex_fmt = HW_FMT_16_16_FLOAT,
        .rb_fmt = HW_FMT_16_16_FLOAT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT16, .has_alpha = false,
    },
    [M2A_FMT_RG16_UINT] = {
        .cpp = 4u, .channels = 2u, .vtx_fmt = HW_FMT_16_16_UINT, .tex_fmt = HW_FMT_16_16_UINT,
        .rb_fmt = HW_FMT_16_16_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_RG16_SINT] = {
        .cpp = 4u, .channels = 2u, .vtx_fmt = HW_FMT_16_16_SINT, .tex_fmt = HW_FMT_16_16_SINT,
        .rb_fmt = HW_FMT_16_16_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_RGB16_UNORM] = {
        .cpp = 6u, .channels = 3u, .vtx_fmt = HW_FMT_16_16_16_UNORM, .tex_fmt = HW_FMT_16_16_16_UNORM,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .has_alpha = false,
    },
    [M2A_FMT_RGB16_SNORM] = {
        .cpp = 6u, .channels = 3u, .vtx_fmt = HW_FMT_16_16_16_SNORM, .tex_fmt = HW_FMT_16_16_16_SNORM,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .has_alpha = false,
    },
    [M2A_FMT_RGB16_FLOAT] = {
        .cpp = 6u, .channels = 3u, .vtx_fmt = HW_FMT_16_16_16_FLOAT, .tex_fmt = HW_FMT_16_16_16_FLOAT,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .has_alpha = false,
    },
    [M2A_FMT_RGB16_UINT] = {
        .cpp = 6u, .channels = 3u, .vtx_fmt = HW_FMT_16_16_16_UINT, .tex_fmt = HW_FMT_16_16_16_UINT,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_RGB16_SINT] = {
        .cpp = 6u, .channels = 3u, .vtx_fmt = HW_FMT_16_16_16_SINT, .tex_fmt = HW_FMT_16_16_16_SINT,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_RGBA8_UNORM] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_8_8_8_8_UNORM, .tex_fmt = HW_FMT_8_8_8_8_UNORM,
        .rb_fmt = HW_FMT_8_8_8_8_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = true,
    },
    [M2A_FMT_RGBA8_SRGB] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_8_8_8_8_UNORM,
        .rb_fmt = HW_FMT_8_8_8_8_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8_SRGB, .is_srgb = true, .has_alpha = true,
    },
    [M2A_FMT_RGBA8_SNORM] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_8_8_8_8_SNORM, .tex_fmt = HW_FMT_8_8_8_8_SNORM,
        .rb_fmt = HW_FMT_8_8_8_8_SNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = true,
    },
    [M2A_FMT_RGBA8_UINT] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_8_8_8_8_UINT, .tex_fmt = HW_FMT_8_8_8_8_UINT,
        .rb_fmt = HW_FMT_8_8_8_8_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = true,
    },
    [M2A_FMT_RGBA8_SINT] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_8_8_8_8_SINT, .tex_fmt = HW_FMT_8_8_8_8_SINT,
        .rb_fmt = HW_FMT_8_8_8_8_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = true,
    },
    [M2A_FMT_BGRA8_UNORM] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_8_8_8_8_UNORM, .tex_fmt = HW_FMT_8_8_8_8_UNORM,
        .rb_fmt = HW_FMT_8_8_8_8_UNORM, .swap = HW_SWAP_WXYZ, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .has_alpha = true,
    },
    [M2A_FMT_BGRA8_SRGB] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_8_8_8_8_UNORM,
        .rb_fmt = HW_FMT_8_8_8_8_UNORM, .swap = HW_SWAP_WXYZ, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_UNORM8_SRGB, .is_srgb = true, .has_alpha = true,
    },
    [M2A_FMT_RGB10A2_UNORM] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_10_10_10_2_UNORM, .tex_fmt = HW_FMT_10_10_10_2_UNORM,
        .rb_fmt = HW_FMT_10_10_10_2_UNORM_DEST, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT16, .has_alpha = true,
    },
    [M2A_FMT_BGR10A2_UNORM] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_10_10_10_2_UNORM, .tex_fmt = HW_FMT_10_10_10_2_UNORM,
        .rb_fmt = HW_FMT_10_10_10_2_UNORM_DEST, .swap = HW_SWAP_WXYZ, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT16, .has_alpha = true,
    },
    [M2A_FMT_RGB10A2_SNORM] = {
        .cpp = 4u, .channels = 4u, .vtx_fmt = HW_FMT_10_10_10_2_SNORM, .tex_fmt = HW_FMT_NONE,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .has_alpha = true,
    },
    [M2A_FMT_RGBA16_UNORM] = {
        .cpp = 8u, .channels = 4u, .vtx_fmt = HW_FMT_16_16_16_16_UNORM, .tex_fmt = HW_FMT_16_16_16_16_UNORM,
        .rb_fmt = HW_FMT_16_16_16_16_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = true,
    },
    [M2A_FMT_RGBA16_SNORM] = {
        .cpp = 8u, .channels = 4u, .vtx_fmt = HW_FMT_16_16_16_16_SNORM, .tex_fmt = HW_FMT_16_16_16_16_SNORM,
        .rb_fmt = HW_FMT_16_16_16_16_SNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = true,
    },
    [M2A_FMT_RGBA16_FLOAT] = {
        .cpp = 8u, .channels = 4u, .vtx_fmt = HW_FMT_16_16_16_16_FLOAT, .tex_fmt = HW_FMT_16_16_16_16_FLOAT,
        .rb_fmt = HW_FMT_16_16_16_16_FLOAT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT16, .has_alpha = true,
    },
    [M2A_FMT_RGBA16_UINT] = {
        .cpp = 8u, .channels = 4u, .vtx_fmt = HW_FMT_16_16_16_16_UINT, .tex_fmt = HW_FMT_16_16_16_16_UINT,
        .rb_fmt = HW_FMT_16_16_16_16_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = true,
    },
    [M2A_FMT_RGBA16_SINT] = {
        .cpp = 8u, .channels = 4u, .vtx_fmt = HW_FMT_16_16_16_16_SINT, .tex_fmt = HW_FMT_16_16_16_16_SINT,
        .rb_fmt = HW_FMT_16_16_16_16_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = true,
    },
    [M2A_FMT_R32_FLOAT] = {
        .cpp = 4u, .channels = 1u, .vtx_fmt = HW_FMT_32_FLOAT, .tex_fmt = HW_FMT_32_FLOAT,
        .rb_fmt = HW_FMT_32_FLOAT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = false,
    },
    [M2A_FMT_R32_SINT] = {
        .cpp = 4u, .channels = 1u, .vtx_fmt = HW_FMT_32_SINT, .tex_fmt = HW_FMT_32_SINT,
        .rb_fmt = HW_FMT_32_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_RG32_FLOAT] = {
        .cpp = 8u, .channels = 2u, .vtx_fmt = HW_FMT_32_32_FLOAT, .tex_fmt = HW_FMT_32_32_FLOAT,
        .rb_fmt = HW_FMT_32_32_FLOAT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = false,
    },
    [M2A_FMT_RG32_UINT] = {
        .cpp = 8u, .channels = 2u, .vtx_fmt = HW_FMT_32_32_UINT, .tex_fmt = HW_FMT_32_32_UINT,
        .rb_fmt = HW_FMT_32_32_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_RG32_SINT] = {
        .cpp = 8u, .channels = 2u, .vtx_fmt = HW_FMT_32_32_SINT, .tex_fmt = HW_FMT_32_32_SINT,
        .rb_fmt = HW_FMT_32_32_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_RGB32_FLOAT] = {
        .cpp = 12u, .channels = 3u, .vtx_fmt = HW_FMT_32_32_32_FLOAT, .tex_fmt = HW_FMT_32_32_32_FLOAT,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = false,
    },
    [M2A_FMT_RGB32_UINT] = {
        .cpp = 12u, .channels = 3u, .vtx_fmt = HW_FMT_32_32_32_UINT, .tex_fmt = HW_FMT_32_32_32_UINT,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_RGB32_SINT] = {
        .cpp = 12u, .channels = 3u, .vtx_fmt = HW_FMT_32_32_32_SINT, .tex_fmt = HW_FMT_32_32_32_SINT,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_int = true, .has_alpha = false,
    },
    [M2A_FMT_RGBA32_FLOAT] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_32_32_32_32_FLOAT, .tex_fmt = HW_FMT_32_32_32_32_FLOAT,
        .rb_fmt = HW_FMT_32_32_32_32_FLOAT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .has_alpha = true,
    },
    [M2A_FMT_RGBA32_SINT] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_32_32_32_32_SINT, .tex_fmt = HW_FMT_32_32_32_32_SINT,
        .rb_fmt = HW_FMT_32_32_32_32_SINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_int = true, .has_alpha = true,
    },
    [M2A_FMT_R32_UINT] = {
        .cpp = 4u, .channels = 1u, .vtx_fmt = HW_FMT_32_UINT, .tex_fmt = HW_FMT_32_UINT,
        .rb_fmt = HW_FMT_32_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_RGBA32_UINT] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_32_32_32_32_UINT, .tex_fmt = HW_FMT_32_32_32_32_UINT,
        .rb_fmt = HW_FMT_32_32_32_32_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_uint = true, .has_alpha = true,
    },
    [M2A_FMT_D16_UNORM] = {
        .cpp = 2u, .channels = 1u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_16_UNORM,
        .rb_fmt = HW_FMT_16_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_16,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .is_depth = true, .has_alpha = false,
    },
    [M2A_FMT_D32_FLOAT] = {
        .cpp = 4u, .channels = 1u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_32_FLOAT,
        .rb_fmt = HW_FMT_32_FLOAT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_32,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .is_depth = true, .has_alpha = false,
    },
    [M2A_FMT_D24_UNORM_S8_UINT] = {
        .cpp = 4u, .channels = 2u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_Z24_UNORM_S8_UINT,
        .rb_fmt = HW_FMT_8_8_8_8_UNORM, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_24_8,
        .ifmt_2d = HW_2D_IFMT_UNORM8, .is_depth = true, .is_stencil = true, .has_alpha = true,
    },
    [M2A_FMT_S8_UINT] = {
        .cpp = 1u, .channels = 1u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_8_UINT,
        .rb_fmt = HW_FMT_8_UINT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_INT32, .is_stencil = true, .is_uint = true, .has_alpha = false,
    },
    [M2A_FMT_D32_FLOAT_S8_UINT] = {
        .cpp = 4u, .channels = 2u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_32_FLOAT,
        .rb_fmt = HW_FMT_32_FLOAT, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_32,
        .ifmt_2d = HW_2D_IFMT_FLOAT32, .is_depth = true, .is_stencil = true, .has_alpha = false,
    },
    [M2A_FMT_ASTC_4x4_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_4x4,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 4u, .block_h = 4u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_5x4_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_5x4,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 5u, .block_h = 4u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_5x5_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_5x5,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 5u, .block_h = 5u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_6x5_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_6x5,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 6u, .block_h = 5u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_6x6_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_6x6,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 6u, .block_h = 6u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_8x5_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_8x5,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 8u, .block_h = 5u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_8x6_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_8x6,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 8u, .block_h = 6u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_8x8_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_8x8,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 8u, .block_h = 8u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_10x5_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_10x5,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 10u, .block_h = 5u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_10x6_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_10x6,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 10u, .block_h = 6u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_10x8_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_10x8,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 10u, .block_h = 8u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_10x10_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_10x10,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 10u, .block_h = 10u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_12x10_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_12x10,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 12u, .block_h = 10u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_12x12_LDR] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_12x12,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = false, .has_alpha = true,
        .block_w = 12u, .block_h = 12u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_4x4_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_4x4,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 4u, .block_h = 4u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_5x4_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_5x4,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 5u, .block_h = 4u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_5x5_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_5x5,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 5u, .block_h = 5u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_6x5_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_6x5,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 6u, .block_h = 5u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_6x6_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_6x6,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 6u, .block_h = 6u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_8x5_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_8x5,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 8u, .block_h = 5u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_8x6_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_8x6,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 8u, .block_h = 6u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_8x8_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_8x8,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 8u, .block_h = 8u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_10x5_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_10x5,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 10u, .block_h = 5u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_10x6_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_10x6,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 10u, .block_h = 6u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_10x8_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_10x8,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 10u, .block_h = 8u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_10x10_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_10x10,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 10u, .block_h = 10u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_12x10_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_12x10,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 12u, .block_h = 10u, .is_compressed = true,
    },
    [M2A_FMT_ASTC_12x12_SRGB] = {
        .cpp = 16u, .channels = 4u, .vtx_fmt = HW_FMT_NONE, .tex_fmt = HW_FMT_ASTC_12x12,
        .rb_fmt = HW_FMT_NONE, .swap = HW_SWAP_WZYX, .depth_fmt = HW_DEPTH_NONE,
        .ifmt_2d = HW_2D_IFMT_RAW, .is_srgb = true, .has_alpha = true,
        .block_w = 12u, .block_h = 12u, .is_compressed = true,
    },
};

static uint32_t align_u32(uint32_t v, uint32_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

static uint64_t align_u64(uint64_t v, uint64_t align) {
    return (v + align - 1ULL) & ~(align - 1ULL);
}

static uint32_t minify_u32(uint32_t v, uint32_t level) {
    uint32_t m = v >> level;
    return m ? m : 1u;
}

static uint32_t log2_floor_u32(uint32_t v) {
    return (v > 0u) ? (31u - (uint32_t)__builtin_clz(v)) : 0u;
}

static uint32_t log2_ceil_u32(uint32_t v) {
    if (v <= 1u) {
        return 0u;
    }
    return 32u - (uint32_t)__builtin_clz(v - 1u);
}

static uint32_t next_pow2_u32(uint32_t v) {
    if (v <= 1u) {
        return 1u;
    }
    return 1u << log2_ceil_u32(v);
}

static void ubwc_block_dims(uint32_t cpp, uint32_t samples, enum a7xx_pixel_format fmt,
                            uint32_t *out_bw, uint32_t *out_bh) {
    /* R8G8 single-sample special case matching Freedreno fdl6_get_ubwc_blockwidth. */
    if (fmt == M2A_FMT_RG8_UNORM && samples <= 1u) {
        *out_bw = 16u;
        *out_bh = 8u;
        return;
    }
    /* Special case for 1bpp/2bpp + MSAA (cpp is already multiplied by samples). */
    if (samples > 1u && (cpp / samples) <= 2u) {
        if (samples == 2u) {
            *out_bw = 8u;
            *out_bh = 4u;
        } else if (samples == 4u) {
            *out_bw = 4u;
            *out_bh = 4u;
        } else if (samples == 8u) {
            *out_bw = 4u;
            *out_bh = 2u;
        } else {
            *out_bw = 0u;
            *out_bh = 0u;
        }
        return;
    }
    switch (cpp) {
    case 1u:
    case 2u:
    case 4u:
        *out_bw = 16u;
        *out_bh = 4u;
        break;
    case 8u:
        *out_bw = 8u;
        *out_bh = 4u;
        break;
    case 16u:
        *out_bw = 4u;
        *out_bh = 4u;
        break;
    case 32u:
        *out_bw = 4u;
        *out_bh = 2u;
        break;
    default:
        *out_bw = 0u;
        *out_bh = 0u;
        break;
    }
}

const struct a7xx_format_hw_info *a7xx_get_format_info(enum a7xx_pixel_format fmt) {
    if ((size_t)fmt >= M2A_ARRAY_SIZE(g_format_table)) {
        return &g_format_table[M2A_FMT_NONE];
    }
    return &g_format_table[fmt];
}

enum a7xx_tile_mode a7xx_tex_mip_tile_mode(const struct a7xx_tex_layout *layout, uint32_t level) {
    if (!layout || layout->tile_mode == A7XX_TILE_LINEAR) {
        return A7XX_TILE_LINEAR;
    }
    if (!layout->tile_all && minify_u32(layout->width0, level) < 16u) {
        return A7XX_TILE_LINEAR;
    }
    return layout->tile_mode;
}

uint32_t a7xx_tex_mip_pitch(const struct a7xx_tex_layout *layout, uint32_t level) {
    if (!layout) {
        return 0u;
    }
    uint32_t align_bytes = 1u << layout->pitchalign;
    return align_u32(minify_u32(layout->pitch0, level), align_bytes);
}

m2a_status_t a7xx_tex_layout_init(struct a7xx_tex_layout *out,
                                  const struct a7xx_tex_desc *desc,
                                  const struct m2a_chip_info *chip) {
    if (!out || !desc || desc->width == 0u || desc->height == 0u) {
        return M2A_ERR_INVALID_ARG;
    }
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(desc->format);
    if (fi->cpp == 0u) {
        return M2A_ERR_UNSUPPORTED;
    }

    uint32_t mips = desc->mip_levels ? desc->mip_levels : 1u;
    if (mips > M2A_A7XX_MAX_MIP_LEVELS) {
        return M2A_ERR_INVALID_ARG;
    }
    uint32_t layers = desc->array_layers ? desc->array_layers : 1u;
    if (desc->type == A7XX_TEX_TYPE_CUBE && (layers % 6u) != 0u) {
        layers *= 6u;
    }
    uint32_t depth = desc->depth ? desc->depth : 1u;
    uint32_t samples = desc->samples ? desc->samples : 1u;

    memset(out, 0, sizeof(*out));
    out->format = desc->format;
    out->type = desc->type;
    out->width0 = desc->width;
    out->height0 = desc->height;
    out->depth0 = depth;
    out->mip_levels = mips;
    out->array_layers = layers;
    out->samples = samples;
    out->cpp = (uint8_t)(fi->cpp * samples);
    out->cpp_shift = (uint8_t)log2_floor_u32(out->cpp);

    bool is_ds = fi->is_depth || fi->is_stencil;
    bool is_comp = fi->is_compressed;
    uint32_t bw = a7xx_fmt_block_w(fi);
    uint32_t bh = a7xx_fmt_block_h(fi);
    uint32_t nblocksx0 = (desc->width + bw - 1u) / bw;
    bool linear_req = (desc->usage_flags & M2A_TEX_USAGE_LINEAR) != 0u;
    bool shader_write = (desc->usage_flags & M2A_TEX_USAGE_SHADER_WRITE) != 0u;
    bool ubwc_req = (desc->usage_flags & M2A_TEX_USAGE_ALLOW_UBWC) != 0u;

    const struct adreno_gen_ops *gen = adreno_gen_ops_for_chip(chip);
    /* Depth/stencil hardware requires tiled layout; linear is disallowed for DS. */
    if (is_ds) {
        out->tile_mode = A7XX_TILE_3;
        out->tile_all = true;
    } else if (linear_req || is_comp || desc->width < 16u || desc->height < 4u ||
        desc->type == A7XX_TEX_TYPE_1D || desc->explicit_pitch != 0u) {
        out->tile_mode = A7XX_TILE_LINEAR;
    } else {
        out->tile_mode = A7XX_TILE_3;
    }
    out->is_mutable = !is_ds && (out->tile_mode == A7XX_TILE_3) &&
                      ((desc->usage_flags & M2A_TEX_USAGE_MUTABLE) != 0u);

    /*
     * Enforce ShaderWrite UBWC downgrade rule (docs/HW-A7XX.md §3.4) and A750
     * Turnip parity (tu_image.cc / freedreno_devices.py):
     * - Disable UBWC if ShaderWrite is set or chip UBWC is unavailable.
     * - FD750 (A750) sets has_8bpp_ubwc = false: disable UBWC for 8bpp formats.
     * - FD750 sets has_ubwc_linear_mipmap_fallback = true: keep tile_all = false
     *   on color UBWC textures so mips with width < 16 fall back to TILE_LINEAR.
     */
    bool chip_ubwc = (chip && gen->caps.has_ubwc) ? (chip->ubwc_version > 0u) : false;
    bool is_r8g8 = (desc->format == M2A_FMT_RG8_UNORM && samples <= 1u);
    bool is_8bpp = (fi->cpp == 1u);
    uint32_t ubwc_bw = 0u, ubwc_bh = 0u;
    ubwc_block_dims(out->cpp, samples, desc->format, &ubwc_bw, &ubwc_bh);
    out->ubwc_enabled = ubwc_req && chip_ubwc && !shader_write && !is_8bpp && !is_comp &&
                        (desc->format != M2A_FMT_D32_FLOAT_S8_UINT) &&
                        (out->tile_mode != A7XX_TILE_LINEAR) &&
                        !(depth > 1u && mips > 1u) && (ubwc_bw > 0u);

    uint32_t heightalign = 1u;
    uint32_t pitchalign_shift = 0u;
    if (out->tile_mode != A7XX_TILE_LINEAR) {
        heightalign = 16u;
        pitchalign_shift = out->cpp_shift;
        if (is_r8g8 || out->cpp == 1u) {
            pitchalign_shift = 1u;
            heightalign = 32u;
        } else if (out->cpp == 2u) {
            pitchalign_shift = 2u;
        }
        out->base_align = (out->ubwc_enabled || is_ds || is_r8g8)
                              ? 4096u
                              : (out->cpp == 1u ? 64u : (out->cpp == 2u ? 128u : 256u));
    } else {
        out->base_align = 64u;
        if (desc->explicit_pitch != 0u || is_comp) {
            /* Hardware linear surfaces only require 64B (1 << 6) pitch granularity. */
            pitchalign_shift = 0u;
        } else {
            pitchalign_shift = out->cpp_shift;
        }
    }

    out->pitchalign = (uint8_t)(pitchalign_shift + 6u);
    uint32_t align_bytes = 1u << out->pitchalign;
    if (desc->explicit_pitch != 0u) {
        if ((desc->explicit_pitch & (align_bytes - 1u)) != 0u ||
            desc->explicit_pitch < nblocksx0 * out->cpp) {
            return M2A_ERR_INVALID_ARG;
        }
        out->pitch0 = desc->explicit_pitch;
    } else {
        out->pitch0 = align_u32(nblocksx0 * out->cpp, align_bytes);
    }

    uint32_t ubwc_w0 = (mips > 1u) ? next_pow2_u32(desc->width) : desc->width;
    uint32_t ubwc_h0 = (mips > 1u) ? next_pow2_u32(desc->height) : desc->height;
    uint32_t ubwc_h_align = (mips > 1u) ? 64u : 16u;
    if (out->ubwc_enabled && ubwc_bw > 0u) {
        out->ubwc_width0 = align_u32((ubwc_w0 + ubwc_bw - 1u) / ubwc_bw, 64u);
        ubwc_h0 = align_u32((ubwc_h0 + ubwc_bh - 1u) / ubwc_bh, ubwc_h_align);
    }

    uint64_t total = 0ULL;
    for (uint32_t lvl = 0u; lvl < mips; lvl++) {
        enum a7xx_tile_mode tm = a7xx_tex_mip_tile_mode(out, lvl);
        uint32_t pitch = a7xx_tex_mip_pitch(out, lvl);
        uint32_t h = minify_u32(desc->height, lvl);
        uint32_t d = minify_u32(depth, lvl);
        uint32_t nblocksy = (h + bh - 1u) / bh;
        if (tm != A7XX_TILE_LINEAR) {
            nblocksy = align_u32(nblocksy, heightalign);
        }
        if (lvl == mips - 1u) {
            nblocksy = align_u32(nblocksy, 4u);
        }

        uint32_t sz0 = pitch * nblocksy;
        if (desc->type == A7XX_TEX_TYPE_3D) {
            sz0 = align_u32(sz0, 4096u);
        }

        out->slices[lvl].offset = (uint32_t)total;
        out->slices[lvl].pitch = pitch;
        out->slices[lvl].size0 = sz0;
        total += (uint64_t)sz0 * (uint64_t)d;

        if (out->ubwc_enabled && tm != A7XX_TILE_LINEAR) {
            total = align_u64(total, 4096ULL);
            uint32_t meta_pitch = align_u32(minify_u32(out->ubwc_width0, lvl), 64u);
            uint32_t meta_h = align_u32(minify_u32(ubwc_h0, lvl), ubwc_h_align);
            uint32_t meta_sz = align_u32(meta_pitch * meta_h, 4096u);
            out->ubwc_slices[lvl].offset = (uint32_t)out->ubwc_layer_size;
            out->ubwc_slices[lvl].pitch = meta_pitch;
            out->ubwc_slices[lvl].size0 = meta_sz;
            out->ubwc_layer_size += (uint64_t)meta_sz;
        }
    }

    if (desc->type != A7XX_TEX_TYPE_3D) {
        out->layer_size = align_u64(total, 4096ULL);
        out->total_size = out->layer_size * (uint64_t)layers;
    } else {
        out->layer_size = total;
        out->total_size = total;
    }

    if (out->ubwc_enabled) {
        uint64_t ubwc_total = out->ubwc_layer_size * (uint64_t)layers * (uint64_t)depth;
        for (uint32_t lvl = 0u; lvl < mips; lvl++) {
            out->slices[lvl].offset += (uint32_t)ubwc_total;
        }
        out->total_size += ubwc_total;
    }

    if (desc->format == M2A_FMT_D32_FLOAT_S8_UINT) {
        struct a7xx_tex_desc sdesc = *desc;
        sdesc.format = M2A_FMT_S8_UINT;
        sdesc.mip_levels = 1u;
        sdesc.usage_flags &= ~(uint32_t)M2A_TEX_USAGE_ALLOW_UBWC;
        struct a7xx_tex_layout slayout;
        m2a_status_t src = a7xx_tex_layout_init(&slayout, &sdesc, chip);
        if (src != M2A_OK) {
            return src;
        }
        out->total_size = align_u64(out->total_size, 4096ULL);
        out->stencil_offset = out->total_size;
        out->stencil_pitch = slayout.pitch0;
        out->stencil_array_pitch = slayout.layer_size;
        out->stencil_tile_mode = slayout.tile_mode;
        out->total_size += align_u64(slayout.total_size, 4096ULL);
    }

    out->gen = gen;
    return M2A_OK;
}

uint64_t a7xx_tex_surface_offset(const struct a7xx_tex_layout *layout,
                                 uint32_t level, uint32_t layer) {
    if (!layout || level >= layout->mip_levels) {
        return 0ULL;
    }
    uint64_t stride = (layout->type == A7XX_TEX_TYPE_3D)
                          ? (uint64_t)layout->slices[level].size0
                          : layout->layer_size;
    return (uint64_t)layout->slices[level].offset + stride * (uint64_t)layer;
}

uint64_t a7xx_tex_ubwc_offset(const struct a7xx_tex_layout *layout,
                              uint32_t level, uint32_t layer) {
    if (!layout || !layout->ubwc_enabled || level >= layout->mip_levels) {
        return 0ULL;
    }
    return (uint64_t)layout->ubwc_slices[level].offset +
           layout->ubwc_layer_size * (uint64_t)layer;
}

static uint32_t a7xx_effective_swap(const struct a7xx_format_hw_info *fi,
                                    enum a7xx_tile_mode tm,
                                    bool is_mutable) {
    if (!fi) {
        return HW_SWAP_WZYX;
    }
    /* Turnip fd6_pipe2swap: CCU ignores COLOR_SWAP and always uses WZYX when
     * tiled unless MUTABLEEN is set, whereas TPL1 always honors SWAP. */
    if (tm != A7XX_TILE_LINEAR && !is_mutable) {
        return HW_SWAP_WZYX;
    }
    return (uint32_t)fi->swap & 0x3u;
}

static void fill_format_swiz(enum a7xx_pixel_format fmt,
                             const struct a7xx_format_hw_info *fi,
                             enum a7xx_tex_swiz out_swiz[4]) {
    /* HW_FMT_A8_UNORM natively expands to (0, 0, 0, A) in XYZW. */
    if (fmt == M2A_FMT_A8_UNORM || !fi || fi->channels >= 4u) {
        out_swiz[0] = A7XX_TEX_SWIZ_X;
        out_swiz[1] = A7XX_TEX_SWIZ_Y;
        out_swiz[2] = A7XX_TEX_SWIZ_Z;
        out_swiz[3] = A7XX_TEX_SWIZ_W;
        return;
    }
    out_swiz[0] = A7XX_TEX_SWIZ_X;
    out_swiz[1] = (fi->channels >= 2u) ? A7XX_TEX_SWIZ_Y : A7XX_TEX_SWIZ_ZERO;
    out_swiz[2] = (fi->channels >= 3u) ? A7XX_TEX_SWIZ_Z : A7XX_TEX_SWIZ_ZERO;
    out_swiz[3] = A7XX_TEX_SWIZ_ONE;
}

static m2a_status_t pack_tex_or_storage_const64(uint32_t out_dwords[16],
                                                const struct a7xx_tex_view_desc *view,
                                                bool is_storage) {
    if (!out_dwords || !view || !view->layout) {
        return M2A_ERR_INVALID_ARG;
    }
    const struct a7xx_tex_layout *l = view->layout;
    enum a7xx_pixel_format fmt = (view->format_override != M2A_FMT_NONE)
                                     ? view->format_override
                                     : l->format;
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    uint32_t hw_fmt = is_storage
                          ? ((fi->rb_fmt != 0u && fi->rb_fmt != HW_FMT_NONE)
                                 ? (uint32_t)fi->rb_fmt
                                 : (uint32_t)fi->tex_fmt)
                          : (uint32_t)fi->tex_fmt;
    if (fi->cpp == 0u || hw_fmt == HW_FMT_NONE) {
        return M2A_ERR_UNSUPPORTED;
    }
    if (view->base_mip >= l->mip_levels || view->base_layer >= l->array_layers) {
        return M2A_ERR_BOUNDS;
    }

    uint32_t mip_count = view->mip_count ? view->mip_count : (l->mip_levels - view->base_mip);
    if (view->base_mip + mip_count > l->mip_levels) {
        return M2A_ERR_BOUNDS;
    }
    uint32_t layer_count = view->layer_count ? view->layer_count : (l->array_layers - view->base_layer);
    uint32_t depth = (l->type == A7XX_TEX_TYPE_3D)
                         ? minify_u32(l->depth0, view->base_mip)
                         : layer_count;
    if (!is_storage && l->type == A7XX_TEX_TYPE_CUBE && depth >= 6u) {
        depth /= 6u;
    }

    uint32_t w = minify_u32(l->width0, view->base_mip);
    uint32_t h = minify_u32(l->height0, view->base_mip);
    const struct a7xx_format_hw_info *lfi = a7xx_get_format_info(l->format);
    uint32_t lbw = a7xx_fmt_block_w(lfi);
    uint32_t lbh = a7xx_fmt_block_h(lfi);
    uint32_t vbw = a7xx_fmt_block_w(fi);
    uint32_t vbh = a7xx_fmt_block_h(fi);
    if (lbw > 1u && vbw == 1u) {
        w = (w + lbw - 1u) / lbw;
    } else if (lbw == 1u && vbw > 1u) {
        w *= vbw;
    }
    if (lbh > 1u && vbh == 1u) {
        h = (h + lbh - 1u) / lbh;
    } else if (lbh == 1u && vbh > 1u) {
        h *= vbh;
    }
    enum a7xx_tile_mode tm = a7xx_tex_mip_tile_mode(l, view->base_mip);
    uint32_t pitch = a7xx_tex_mip_pitch(l, view->base_mip);
    uint64_t base_addr = view->base_iova + a7xx_tex_surface_offset(l, view->base_mip, view->base_layer);
    uint32_t samples_log2 = is_storage ? 0u : log2_floor_u32(l->samples ? l->samples : 1u);
    uint32_t mip_lvls_enc = is_storage ? 0u : ((mip_count - 1u) & 0xfu);
    enum a7xx_tex_type hw_type = (is_storage && l->type == A7XX_TEX_TYPE_CUBE)
                                     ? A7XX_TEX_TYPE_2D
                                     : l->type;

    enum a7xx_tex_swiz format_swiz[4];
    fill_format_swiz(fmt, fi, format_swiz);
    bool is_mutable = l->is_mutable && (tm == A7XX_TILE_3);
    if (!is_storage && tm != A7XX_TILE_LINEAR && !is_mutable &&
        view->format_override != M2A_FMT_NONE && view->format_override != l->format) {
        const struct a7xx_format_hw_info *pfi = a7xx_get_format_info(l->format);
        if (pfi && !pfi->is_depth && !pfi->is_stencil && pfi->swap != fi->swap &&
            format_swiz[0] == A7XX_TEX_SWIZ_X && format_swiz[2] == A7XX_TEX_SWIZ_Z) {
            format_swiz[0] = A7XX_TEX_SWIZ_Z;
            format_swiz[2] = A7XX_TEX_SWIZ_X;
        }
    }

    /* All-zero view->swiz[] means default identity XYZW; compose with format_swiz. */
    bool default_swiz = (view->swiz[0] == 0 && view->swiz[1] == 0 &&
                         view->swiz[2] == 0 && view->swiz[3] == 0);
    enum a7xx_tex_swiz out_swiz[4];
    for (uint32_t c = 0u; c < 4u; c++) {
        enum a7xx_tex_swiz us = default_swiz
                                    ? (enum a7xx_tex_swiz)c
                                    : view->swiz[c];
        out_swiz[c] = (us <= A7XX_TEX_SWIZ_W) ? format_swiz[us] : us;
    }
    uint32_t eff_swap = a7xx_effective_swap(fi, l->tile_mode, l->is_mutable);

    memset(out_dwords, 0, 16u * sizeof(uint32_t));

    const struct adreno_gen_ops *gen = l->gen ? l->gen : m2a_a7xx_gen_ops();
    bool mip_ubwc = l->ubwc_enabled && (tm != A7XX_TILE_LINEAR);
    uint32_t pitchalign_val = (!is_storage && l->pitchalign >= 6u)
                                  ? (uint32_t)(l->pitchalign - 6u)
                                  : 0u;
    uint64_t ubwc_addr = 0ULL;
    uint32_t ubwc_pitch = 0u;
    uint32_t logw = 0u;
    uint32_t logh = 0u;
    if (mip_ubwc) {
        uint32_t ubwc_bw = 0u, ubwc_bh = 0u;
        ubwc_block_dims(l->cpp, l->samples, fmt, &ubwc_bw, &ubwc_bh);
        ubwc_addr = view->base_iova + a7xx_tex_ubwc_offset(l, view->base_mip, view->base_layer);
        ubwc_pitch = align_u32(minify_u32(l->ubwc_width0, view->base_mip), 64u);
        logw = ubwc_bw ? log2_ceil_u32((w + ubwc_bw - 1u) / ubwc_bw) : 0u;
        logh = ubwc_bh ? log2_ceil_u32((h + ubwc_bh - 1u) / ubwc_bh) : 0u;
    }
    float clamp = 0.0f;
    if (!is_storage) {
        clamp = view->min_lod_clamp - (float)view->base_mip;
        if (clamp < 0.0f) {
            clamp = 0.0f;
        }
        if (clamp > 15.996f) {
            clamp = 15.996f;
        }
    }

    struct adreno_tex_pack_params tp = {
        .base_addr       = base_addr,
        .width           = w,
        .height          = h,
        .depth           = depth,
        .pitch           = pitch,
        .pitchalign_val  = pitchalign_val,
        .hw_fmt          = hw_fmt,
        .hw_type         = (uint32_t)hw_type,
        .tile_mode       = (uint32_t)tm,
        .eff_swap        = eff_swap,
        .swiz            = { (uint32_t)out_swiz[0], (uint32_t)out_swiz[1],
                             (uint32_t)out_swiz[2], (uint32_t)out_swiz[3] },
        .samples_log2    = samples_log2,
        .mip_levels      = l->mip_levels,
        .mip_lvls_enc    = mip_lvls_enc,
        .layer_size      = l->layer_size,
        .min_level_size0 = (l->mip_levels > 0u) ? l->slices[l->mip_levels - 1u].size0 : 0u,
        .is_3d           = (l->type == A7XX_TEX_TYPE_3D),
        .is_srgb         = fi->is_srgb,
        .is_mutable      = is_mutable,
        .tile_all        = l->tile_all,
        .is_storage      = is_storage,
        .has_ubwc        = mip_ubwc,
        .ubwc_addr       = ubwc_addr,
        .ubwc_pitch      = ubwc_pitch,
        .ubwc_layer_size = l->ubwc_layer_size,
        .ubwc_logw       = logw,
        .ubwc_logh       = logh,
        .lod_clamp       = clamp,
    };
    gen->pack_tex_memobj(out_dwords, &tp);

    return M2A_OK;
}

m2a_status_t a7xx_pack_tex_const64(uint32_t out_dwords[16],
                                   const struct a7xx_tex_view_desc *view) {
    return pack_tex_or_storage_const64(out_dwords, view, false);
}

m2a_status_t a7xx_pack_storage_const64(uint32_t out_dwords[16],
                                       const struct a7xx_tex_view_desc *view) {
    return pack_tex_or_storage_const64(out_dwords, view, true);
}

static uint32_t clamp_ufixed_8_4(float v) {
    if (v < 0.0f) {
        v = 0.0f;
    }
    if (v > (4095.0f / 256.0f)) {
        v = 4095.0f / 256.0f;
    }
    return ((uint32_t)(v * 256.0f)) & 0xfffu;
}

void a7xx_pack_tex_samp16(uint32_t out_dwords[4],
                          const struct a7xx_sampler_desc *samp) {
    if (!out_dwords) {
        return;
    }
    memset(out_dwords, 0, 4u * sizeof(uint32_t));
    if (!samp) {
        return;
    }

    uint32_t aniso = 0u;
    if (samp->max_aniso >= 16u) {
        aniso = 4u;
    } else if (samp->max_aniso >= 8u) {
        aniso = 3u;
    } else if (samp->max_aniso >= 4u) {
        aniso = 2u;
    } else if (samp->max_aniso >= 2u) {
        aniso = 1u;
    }

    float bias = samp->mip_lod_bias;
    if (bias < -16.0f) {
        bias = -16.0f;
    } else if (bias > 15.996f) {
        bias = 15.996f;
    }
    int32_t bias_fx = (int32_t)(bias * 256.0f);

    uint32_t min_lod = clamp_ufixed_8_4(samp->min_lod);
    uint32_t max_lod = clamp_ufixed_8_4(samp->max_lod);
    if (samp->mip_filter == A7XX_MIPFILTER_NONE) {
        min_lod = 0u;
        max_lod = 0u;
    }

    const struct adreno_gen_ops *gen = samp->gen ? samp->gen : m2a_a7xx_gen_ops();
    struct adreno_samp_pack_params sp = {
        .mag_filter          = (uint32_t)samp->mag_filter,
        .min_filter          = (uint32_t)samp->min_filter,
        .mip_filter          = (uint32_t)samp->mip_filter,
        .wrap_s              = (uint32_t)samp->wrap_s,
        .wrap_t              = (uint32_t)samp->wrap_t,
        .wrap_r              = (uint32_t)samp->wrap_r,
        .aniso               = aniso,
        .bias_fx             = bias_fx,
        .min_lod             = min_lod,
        .max_lod             = max_lod,
        .compare_enable      = samp->compare_enable,
        .compare_op          = (uint32_t)samp->compare_op,
        .unnormalized_coords = samp->unnormalized_coords,
        .border_color_idx    = samp->border_color_idx,
    };
    gen->pack_tex_samp16(out_dwords, &sp);
}

uint32_t a7xx_samples_log2(uint32_t samples) {
    if (samples >= 8u) {
        return 3u;
    }
    if (samples >= 4u) {
        return 2u;
    }
    if (samples >= 2u) {
        return 1u;
    }
    return 0u;
}

uint32_t a7xx_encode_rb_mrt_buf_info(const struct a7xx_tex_layout *layout,
                                     enum a7xx_pixel_format fmt, uint32_t level) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    enum a7xx_tile_mode tm = layout ? a7xx_tex_mip_tile_mode(layout, level) : A7XX_TILE_LINEAR;
    bool ubwc = layout ? (layout->ubwc_enabled && tm != A7XX_TILE_LINEAR) : false;
    bool is_mutable = layout ? (layout->is_mutable && tm == A7XX_TILE_3) : false;
    uint32_t eff_swap = a7xx_effective_swap(fi, layout ? layout->tile_mode : A7XX_TILE_LINEAR,
                                            layout ? layout->is_mutable : false);
    return ((uint32_t)fi->rb_fmt & 0xffu) |
           (((uint32_t)tm & 0x3u) << 8) |
           (ubwc ? (1u << 11) : 0u) |
           (eff_swap << 13) |
           (is_mutable ? (1u << 16) : 0u);
}

uint32_t a7xx_encode_sp_fs_mrt_reg(enum a7xx_pixel_format fmt) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    return ((uint32_t)fi->rb_fmt & 0xffu) |
           (fi->is_int ? (1u << 8) : 0u) |
           (fi->is_uint ? (1u << 9) : 0u);
}

uint32_t a7xx_encode_rb_blit_dst_info(const struct a7xx_tex_layout *layout,
                                      enum a7xx_pixel_format fmt, uint32_t level,
                                      bool mutable_en) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    enum a7xx_tile_mode tm = layout ? a7xx_tex_mip_tile_mode(layout, level) : A7XX_TILE_LINEAR;
    bool ubwc = layout ? (layout->ubwc_enabled && tm != A7XX_TILE_LINEAR) : false;
    bool is_mutable = (tm == A7XX_TILE_3) && (mutable_en || (layout && layout->is_mutable));
    uint32_t eff_swap = a7xx_effective_swap(fi, layout ? layout->tile_mode : A7XX_TILE_LINEAR,
                                            mutable_en || (layout && layout->is_mutable));
    uint32_t samples_log2 = a7xx_samples_log2(layout ? layout->samples : 1u);
    return ((uint32_t)tm & 0x3u) |
           (ubwc ? (1u << 2) : 0u) |
           ((samples_log2 & 0x3u) << 3) |
           (eff_swap << 5) |
           (((uint32_t)fi->rb_fmt & 0xffu) << 7) |
           (is_mutable ? (1u << 16) : 0u);
}

uint32_t a7xx_encode_rb_2d_dst_info(const struct a7xx_tex_layout *layout,
                                    enum a7xx_pixel_format fmt, uint32_t level) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    enum a7xx_tile_mode tm = layout ? a7xx_tex_mip_tile_mode(layout, level) : A7XX_TILE_LINEAR;
    bool ubwc = layout ? (layout->ubwc_enabled && tm != A7XX_TILE_LINEAR) : false;
    bool is_mutable = layout ? (layout->is_mutable && tm == A7XX_TILE_3) : false;
    uint32_t eff_swap = a7xx_effective_swap(fi, layout ? layout->tile_mode : A7XX_TILE_LINEAR,
                                            layout ? layout->is_mutable : false);
    uint32_t samples_log2 = a7xx_samples_log2(layout ? layout->samples : 1u);
    return ((uint32_t)fi->rb_fmt & 0xffu) |
           (((uint32_t)tm & 0x3u) << 8) |
           (eff_swap << 10) |
           (ubwc ? (1u << 12) : 0u) |
           (fi->is_srgb ? (1u << 13) : 0u) |
           ((samples_log2 & 0x3u) << 14) |
           (is_mutable ? (1u << 17) : 0u);
}

uint32_t a7xx_encode_sp_ps_2d_src_info(const struct a7xx_tex_layout *layout,
                                       enum a7xx_pixel_format fmt, uint32_t level,
                                       bool bilinear_filter) {
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    enum a7xx_tile_mode tm = layout ? a7xx_tex_mip_tile_mode(layout, level) : A7XX_TILE_LINEAR;
    bool ubwc = layout ? (layout->ubwc_enabled && tm != A7XX_TILE_LINEAR) : false;
    bool is_mutable = layout ? (layout->is_mutable && tm == A7XX_TILE_3) : false;
    uint32_t eff_swap = a7xx_effective_swap(fi, layout ? layout->tile_mode : A7XX_TILE_LINEAR,
                                            layout ? layout->is_mutable : false);
    uint32_t samples_log2 = a7xx_samples_log2(layout ? layout->samples : 1u);
    return ((uint32_t)fi->tex_fmt & 0xffu) |
           (((uint32_t)tm & 0x3u) << 8) |
           (eff_swap << 10) |
           (ubwc ? (1u << 12) : 0u) |
           (fi->is_srgb ? (1u << 13) : 0u) |
           ((samples_log2 & 0x3u) << 14) |
           (bilinear_filter ? (1u << 16) : 0u) |
           (1u << 20) |
           (1u << 22) |
           (is_mutable ? (1u << 29) : 0u);
}
