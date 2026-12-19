#include "M2APlugin.h"
#include "hw/adreno/adreno_pm4.h"

#include <dirent.h>
#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef M2A_ENABLE_COMPILER
#ifdef __APPLE__
static bool m2a_res_is_backboardd(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *pn = getprogname();
        cached = (pn && strcmp(pn, "backboardd") == 0) ? 1 : 0;
    }
    return cached != 0;
}
#endif
static uint64_t m2a_mono_us_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}
#endif

static atomic_uint g_m2a_astc_tex_cnt = 0u;

static inline BOOL m2a_mtl_fmt_is_yuv8_2p_rgb(MTLPixelFormat fmt) {
    switch ((NSUInteger)fmt) {
    case 0x1f4u: /* MTLPixelFormatYCBCR8_420_2P */
    case 0x1f6u: /* MTLPixelFormatYCBCR8_422_2P */
    case 0x1f7u: /* MTLPixelFormatYCBCR8_444_2P */
    case 0x208u: /* MTLPixelFormatYCBCR8_420_2P_sRGB */
    case 0x20au: /* MTLPixelFormatYCBCR8_422_2P_sRGB */
    case 0x20bu: /* MTLPixelFormatYCBCR8_444_2P_sRGB */
        return YES;
    default:
        return NO;
    }
}

static inline BOOL m2a_mtl_fmt_is_yuv8_2p_raw(MTLPixelFormat fmt) {
    switch ((NSUInteger)fmt) {
    case 0x21cu: /* MTLPixelFormatRGB8_420_2P */
    case 0x21du: /* MTLPixelFormatRGB8_422_2P */
    case 0x21eu: /* MTLPixelFormatRGB8_444_2P */
        return YES;
    default:
        return NO;
    }
}

static inline BOOL m2a_mtl_fmt_is_yuv8_2p(MTLPixelFormat fmt) {
    return m2a_mtl_fmt_is_yuv8_2p_rgb(fmt) || m2a_mtl_fmt_is_yuv8_2p_raw(fmt);
}

static inline uint8_t m2a_clamp_u8(int32_t v) {
    if (v <= 0) {
        return 0u;
    }
    if (v >= 255) {
        return 255u;
    }
    return (uint8_t)v;
}

enum a7xx_pixel_format m2a_a7xx_format_from_mtl(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatA8Unorm:
        return M2A_FMT_A8_UNORM;
    case MTLPixelFormatR8Unorm:
        return M2A_FMT_R8_UNORM;
    case MTLPixelFormatR8Snorm:
        return M2A_FMT_R8_SNORM;
    case MTLPixelFormatR8Uint:
        return M2A_FMT_R8_UINT;
    case MTLPixelFormatR8Sint:
        return M2A_FMT_R8_SINT;
    case MTLPixelFormatR16Unorm:
        return M2A_FMT_R16_UNORM;
    case MTLPixelFormatR16Snorm:
        return M2A_FMT_R16_SNORM;
    case MTLPixelFormatR16Uint:
        return M2A_FMT_R16_UINT;
    case MTLPixelFormatR16Sint:
        return M2A_FMT_R16_SINT;
    case MTLPixelFormatR16Float:
        return M2A_FMT_R16_FLOAT;
    case MTLPixelFormatRG8Unorm:
        return M2A_FMT_RG8_UNORM;
    case MTLPixelFormatRG8Snorm:
        return M2A_FMT_RG8_SNORM;
    case MTLPixelFormatRG8Uint:
        return M2A_FMT_RG8_UINT;
    case MTLPixelFormatRG8Sint:
        return M2A_FMT_RG8_SINT;
#if !defined(__APPLE__) || TARGET_OS_IPHONE
    case MTLPixelFormatBGR5A1Unorm:
#else
    case (MTLPixelFormat)43u:
#endif
        return M2A_FMT_BGR5A1_UNORM;
    case MTLPixelFormatRG16Unorm:
        return M2A_FMT_RG16_UNORM;
    case MTLPixelFormatRG16Snorm:
        return M2A_FMT_RG16_SNORM;
    case MTLPixelFormatRG16Uint:
        return M2A_FMT_RG16_UINT;
    case MTLPixelFormatRG16Sint:
        return M2A_FMT_RG16_SINT;
    case MTLPixelFormatRG16Float:
        return M2A_FMT_RG16_FLOAT;
    case MTLPixelFormatRGBA8Unorm:
        return M2A_FMT_RGBA8_UNORM;
    case MTLPixelFormatRGBA8Unorm_sRGB:
        return M2A_FMT_RGBA8_SRGB;
    case MTLPixelFormatRGBA8Snorm:
        return M2A_FMT_RGBA8_SNORM;
    case MTLPixelFormatRGBA8Uint:
        return M2A_FMT_RGBA8_UINT;
    case MTLPixelFormatRGBA8Sint:
        return M2A_FMT_RGBA8_SINT;
    case MTLPixelFormatBGRA8Unorm:
        return M2A_FMT_BGRA8_UNORM;
    case MTLPixelFormatBGRA8Unorm_sRGB:
        return M2A_FMT_BGRA8_SRGB;
    case MTLPixelFormatRGB10A2Unorm:
        return M2A_FMT_RGB10A2_UNORM;
    case MTLPixelFormatBGR10A2Unorm:
    case (MTLPixelFormat)554u: /* MTLPixelFormatBGR10_XR */
    case (MTLPixelFormat)555u: /* MTLPixelFormatBGR10_XR_sRGB */
        return M2A_FMT_BGR10A2_UNORM;
    case MTLPixelFormatRGBA16Unorm:
        return M2A_FMT_RGBA16_UNORM;
    case MTLPixelFormatRGBA16Snorm:
        return M2A_FMT_RGBA16_SNORM;
    case MTLPixelFormatRGBA16Uint:
        return M2A_FMT_RGBA16_UINT;
    case MTLPixelFormatRGBA16Sint:
        return M2A_FMT_RGBA16_SINT;
    case MTLPixelFormatRGBA16Float:
    case (MTLPixelFormat)552u: /* MTLPixelFormatBGRA10_XR */
    case (MTLPixelFormat)553u: /* MTLPixelFormatBGRA10_XR_sRGB */
        return M2A_FMT_RGBA16_FLOAT;
    case MTLPixelFormatR32Float:
        return M2A_FMT_R32_FLOAT;
    case MTLPixelFormatR32Uint:
        return M2A_FMT_R32_UINT;
    case MTLPixelFormatR32Sint:
        return M2A_FMT_R32_SINT;
    case MTLPixelFormatRG32Uint:
        return M2A_FMT_RG32_UINT;
    case MTLPixelFormatRG32Sint:
        return M2A_FMT_RG32_SINT;
    case MTLPixelFormatRG32Float:
        return M2A_FMT_RG32_FLOAT;
    case MTLPixelFormatRGBA32Float:
        return M2A_FMT_RGBA32_FLOAT;
    case MTLPixelFormatRGBA32Uint:
        return M2A_FMT_RGBA32_UINT;
    case MTLPixelFormatRGBA32Sint:
        return M2A_FMT_RGBA32_SINT;
    case MTLPixelFormatDepth16Unorm:
        return M2A_FMT_D16_UNORM;
    case MTLPixelFormatDepth32Float:
        return M2A_FMT_D32_FLOAT;
#if !defined(__APPLE__) || !TARGET_OS_IPHONE
    case MTLPixelFormatDepth24Unorm_Stencil8:
#else
    case (MTLPixelFormat)255u:
#endif
        return M2A_FMT_D24_UNORM_S8_UINT;
    case MTLPixelFormatDepth32Float_Stencil8:
        return M2A_FMT_D32_FLOAT_S8_UINT;
    case MTLPixelFormatStencil8:
    case MTLPixelFormatX32_Stencil8:
#if !defined(__APPLE__) || !TARGET_OS_IPHONE
    case MTLPixelFormatX24_Stencil8:
#else
    case (MTLPixelFormat)262u:
#endif
        return M2A_FMT_S8_UINT;
    case MTLPixelFormatASTC_4x4_sRGB:
        return M2A_FMT_ASTC_4x4_SRGB;
    case MTLPixelFormatASTC_5x4_sRGB:
        return M2A_FMT_ASTC_5x4_SRGB;
    case MTLPixelFormatASTC_5x5_sRGB:
        return M2A_FMT_ASTC_5x5_SRGB;
    case MTLPixelFormatASTC_6x5_sRGB:
        return M2A_FMT_ASTC_6x5_SRGB;
    case MTLPixelFormatASTC_6x6_sRGB:
        return M2A_FMT_ASTC_6x6_SRGB;
    case MTLPixelFormatASTC_8x5_sRGB:
        return M2A_FMT_ASTC_8x5_SRGB;
    case MTLPixelFormatASTC_8x6_sRGB:
        return M2A_FMT_ASTC_8x6_SRGB;
    case MTLPixelFormatASTC_8x8_sRGB:
        return M2A_FMT_ASTC_8x8_SRGB;
    case MTLPixelFormatASTC_10x5_sRGB:
        return M2A_FMT_ASTC_10x5_SRGB;
    case MTLPixelFormatASTC_10x6_sRGB:
        return M2A_FMT_ASTC_10x6_SRGB;
    case MTLPixelFormatASTC_10x8_sRGB:
        return M2A_FMT_ASTC_10x8_SRGB;
    case MTLPixelFormatASTC_10x10_sRGB:
        return M2A_FMT_ASTC_10x10_SRGB;
    case MTLPixelFormatASTC_12x10_sRGB:
        return M2A_FMT_ASTC_12x10_SRGB;
    case MTLPixelFormatASTC_12x12_sRGB:
        return M2A_FMT_ASTC_12x12_SRGB;
    case MTLPixelFormatASTC_4x4_LDR:
        return M2A_FMT_ASTC_4x4_LDR;
    case MTLPixelFormatASTC_5x4_LDR:
        return M2A_FMT_ASTC_5x4_LDR;
    case MTLPixelFormatASTC_5x5_LDR:
        return M2A_FMT_ASTC_5x5_LDR;
    case MTLPixelFormatASTC_6x5_LDR:
        return M2A_FMT_ASTC_6x5_LDR;
    case MTLPixelFormatASTC_6x6_LDR:
        return M2A_FMT_ASTC_6x6_LDR;
    case MTLPixelFormatASTC_8x5_LDR:
        return M2A_FMT_ASTC_8x5_LDR;
    case MTLPixelFormatASTC_8x6_LDR:
        return M2A_FMT_ASTC_8x6_LDR;
    case MTLPixelFormatASTC_8x8_LDR:
        return M2A_FMT_ASTC_8x8_LDR;
    case MTLPixelFormatASTC_10x5_LDR:
        return M2A_FMT_ASTC_10x5_LDR;
    case MTLPixelFormatASTC_10x6_LDR:
        return M2A_FMT_ASTC_10x6_LDR;
    case MTLPixelFormatASTC_10x8_LDR:
        return M2A_FMT_ASTC_10x8_LDR;
    case MTLPixelFormatASTC_10x10_LDR:
        return M2A_FMT_ASTC_10x10_LDR;
    case MTLPixelFormatASTC_12x10_LDR:
        return M2A_FMT_ASTC_12x10_LDR;
    case MTLPixelFormatASTC_12x12_LDR:
        return M2A_FMT_ASTC_12x12_LDR;
    case (MTLPixelFormat)0x1f4u:
    case (MTLPixelFormat)0x1f6u:
    case (MTLPixelFormat)0x1f7u:
    case (MTLPixelFormat)0x21cu:
    case (MTLPixelFormat)0x21du:
    case (MTLPixelFormat)0x21eu:
        return M2A_FMT_BGRA8_UNORM;
    case (MTLPixelFormat)0x208u:
    case (MTLPixelFormat)0x20au:
    case (MTLPixelFormat)0x20bu:
        return M2A_FMT_BGRA8_SRGB;
    default:
        if (fmt != MTLPixelFormatInvalid) {
            m2a_plugin_diag_hit(nil, M2A_DIAG_UNMAPPED_PIXEL_FORMAT,
                                "UNMAPPED_PIXEL_FORMAT", (uint64_t)fmt, 0ULL);
        }
        return M2A_FMT_BGRA8_UNORM;
    }
}

static inline BOOL m2a_mtl_tex_type_is_cube(MTLTextureType ttype) {
    return (ttype == MTLTextureTypeCube || ttype == (MTLTextureType)6u);
}

static inline uint32_t m2a_mtl_hw_array_layers(MTLTextureType ttype, NSUInteger arrayLength) {
    uint32_t arr = (arrayLength > 0u) ? (uint32_t)arrayLength : 1u;
    return m2a_mtl_tex_type_is_cube(ttype) ? (arr * 6u) : arr;
}

static enum a7xx_tex_type m2a_a7xx_tex_type_from_mtl(MTLTextureType ttype) {
    switch (ttype) {
    case MTLTextureType1D:
    case MTLTextureType1DArray:
        return A7XX_TEX_TYPE_1D;
    case MTLTextureTypeCube:
    case (MTLTextureType)6u:
        return A7XX_TEX_TYPE_CUBE;
    case MTLTextureType3D:
        return A7XX_TEX_TYPE_3D;
    default:
        return A7XX_TEX_TYPE_2D;
    }
}

static uint32_t m2a_a7xx_tex_usage_from_mtl(MTLTextureUsage usage,
                                            BOOL isLinear,
                                            BOOL allowOptimized) {
    uint32_t flags = 0u;
    if (usage & MTLTextureUsageShaderRead) {
        flags |= M2A_TEX_USAGE_SHADER_READ;
    }
    if (usage & MTLTextureUsageShaderWrite) {
        flags |= M2A_TEX_USAGE_SHADER_WRITE;
    }
    if (usage & MTLTextureUsageRenderTarget) {
        flags |= M2A_TEX_USAGE_RENDER_TARGET;
    }
    if (flags == 0u) {
        flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET;
    }
    if (usage & MTLTextureUsagePixelFormatView) {
        flags |= M2A_TEX_USAGE_MUTABLE;
    }
    if (isLinear) {
        flags |= M2A_TEX_USAGE_LINEAR;
    } else if (allowOptimized && usage != MTLTextureUsageUnknown &&
               !(usage & MTLTextureUsageShaderWrite)) {
        flags |= M2A_TEX_USAGE_ALLOW_UBWC;
    }
    return flags;
}

static struct m2a_bo *m2a_alloc_fallback_shader_bo(struct m2a_device *coreDev) {
    if (!coreDev) {
        return NULL;
    }
    m2a_plugin_diag_hit(nil, M2A_DIAG_FALLBACK_SHADER_BO,
                        "FALLBACK_SHADER_BO", (uint64_t)(uintptr_t)coreDev, 0ULL);
    struct m2a_bo *bo = NULL;
    if (m2a_bo_alloc(coreDev, M2A_SHADER_ALIGN,
                     M2A_BO_SHADER | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC, true, &bo) != M2A_OK ||
        !bo) {
        return NULL;
    }
    uint32_t *words = (uint32_t *)m2a_bo_cpu_map(bo);
    if (words) {
        memset(words, 0, M2A_SHADER_ALIGN);
        /* A7xx ir3 end instruction pair (end; nop) */
        words[0] = 0x00000000u;
        words[1] = 0x03000000u;
        m2a_bo_sync_cache(bo, 0ULL, M2A_SHADER_ALIGN, M2A_CACHE_CLEAN);
    }
    return bo;
}

static uint32_t m2a_bo_flags_from_mtl_options(MTLResourceOptions options) {
    MTLStorageMode sm = (MTLStorageMode)((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
    MTLCPUCacheMode cm = (MTLCPUCacheMode)((options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift);
    uint32_t flags = M2A_BO_GPU_READ_WRITE;
    if (sm != MTLStorageModePrivate) {
        flags |= (cm == 0u) ? M2A_BO_CPU_CACHED : M2A_BO_CPU_WC;
    }
    return flags;
}

static NSUInteger m2a_bytes_per_pixel(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatR8Snorm:
    case MTLPixelFormatR8Uint:
    case MTLPixelFormatR8Sint:
    case MTLPixelFormatStencil8:
        return 1u;
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Snorm:
    case MTLPixelFormatR16Uint:
    case MTLPixelFormatR16Sint:
    case MTLPixelFormatR16Float:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatRG8Snorm:
    case MTLPixelFormatRG8Uint:
    case MTLPixelFormatRG8Sint:
#if !defined(__APPLE__) || TARGET_OS_IPHONE
    case MTLPixelFormatBGR5A1Unorm:
#else
    case (MTLPixelFormat)43u:
#endif
    case MTLPixelFormatDepth16Unorm:
        return 2u;
    case MTLPixelFormatRG32Uint:
    case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatRGBA16Float:
    case (MTLPixelFormat)552u: /* MTLPixelFormatBGRA10_XR */
    case (MTLPixelFormat)553u: /* MTLPixelFormatBGRA10_XR_sRGB */
        return 8u;
    case MTLPixelFormatRGBA32Float:
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
    case MTLPixelFormatASTC_4x4_sRGB:
    case MTLPixelFormatASTC_5x4_sRGB:
    case MTLPixelFormatASTC_5x5_sRGB:
    case MTLPixelFormatASTC_6x5_sRGB:
    case MTLPixelFormatASTC_6x6_sRGB:
    case MTLPixelFormatASTC_8x5_sRGB:
    case MTLPixelFormatASTC_8x6_sRGB:
    case MTLPixelFormatASTC_8x8_sRGB:
    case MTLPixelFormatASTC_10x5_sRGB:
    case MTLPixelFormatASTC_10x6_sRGB:
    case MTLPixelFormatASTC_10x8_sRGB:
    case MTLPixelFormatASTC_10x10_sRGB:
    case MTLPixelFormatASTC_12x10_sRGB:
    case MTLPixelFormatASTC_12x12_sRGB:
    case MTLPixelFormatASTC_4x4_LDR:
    case MTLPixelFormatASTC_5x4_LDR:
    case MTLPixelFormatASTC_5x5_LDR:
    case MTLPixelFormatASTC_6x5_LDR:
    case MTLPixelFormatASTC_6x6_LDR:
    case MTLPixelFormatASTC_8x5_LDR:
    case MTLPixelFormatASTC_8x6_LDR:
    case MTLPixelFormatASTC_8x8_LDR:
    case MTLPixelFormatASTC_10x5_LDR:
    case MTLPixelFormatASTC_10x6_LDR:
    case MTLPixelFormatASTC_10x8_LDR:
    case MTLPixelFormatASTC_10x10_LDR:
    case MTLPixelFormatASTC_12x10_LDR:
    case MTLPixelFormatASTC_12x12_LDR:
        return 16u;
    default:
        return 4u;
    }
}

static enum a7xx_tex_swiz m2a_swiz_from_mtl(MTLTextureSwizzle s, enum a7xx_tex_swiz defVal) {
    switch (s) {
    case MTLTextureSwizzleZero:  return A7XX_TEX_SWIZ_ZERO;
    case MTLTextureSwizzleOne:   return A7XX_TEX_SWIZ_ONE;
    case MTLTextureSwizzleRed:   return A7XX_TEX_SWIZ_X;
    case MTLTextureSwizzleGreen: return A7XX_TEX_SWIZ_Y;
    case MTLTextureSwizzleBlue:  return A7XX_TEX_SWIZ_Z;
    case MTLTextureSwizzleAlpha: return A7XX_TEX_SWIZ_W;
    default:                     return defVal;
    }
}

static void m2a_fill_view_swizzle(MTLTextureSwizzleChannels ch, enum a7xx_tex_swiz outSwiz[4]) {
    if (ch.red == 0 && ch.green == 0 && ch.blue == 0 && ch.alpha == 0) {
        outSwiz[0] = A7XX_TEX_SWIZ_X;
        outSwiz[1] = A7XX_TEX_SWIZ_Y;
        outSwiz[2] = A7XX_TEX_SWIZ_Z;
        outSwiz[3] = A7XX_TEX_SWIZ_W;
        return;
    }
    outSwiz[0] = m2a_swiz_from_mtl(ch.red, A7XX_TEX_SWIZ_X);
    outSwiz[1] = m2a_swiz_from_mtl(ch.green, A7XX_TEX_SWIZ_Y);
    outSwiz[2] = m2a_swiz_from_mtl(ch.blue, A7XX_TEX_SWIZ_Z);
    outSwiz[3] = m2a_swiz_from_mtl(ch.alpha, A7XX_TEX_SWIZ_W);
}

static enum a7xx_tex_wrap m2a_wrap_from_mtl(MTLSamplerAddressMode mode) {
    switch ((NSUInteger)mode) {
    case 2u: /* MTLSamplerAddressModeRepeat */
        return A7XX_TEX_WRAP_REPEAT;
    case 3u: /* MTLSamplerAddressModeMirrorRepeat */
        return A7XX_TEX_WRAP_MIRROR_REPEAT;
    case 1u: /* MTLSamplerAddressModeMirrorClampToEdge */
        return A7XX_TEX_WRAP_MIRROR_CLAMP;
    case 4u: /* MTLSamplerAddressModeClampToBorderColor */
    case 5u: /* MTLSamplerAddressModeClampToZero */
        return A7XX_TEX_WRAP_CLAMP_TO_BORDER;
    default:
        return A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    }
}

#ifdef M2A_ENABLE_COMPILER
static float m2a_half_bits_to_float(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp  = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x03ffu;
    uint32_t fbits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            fbits = sign;
        } else {
            exp = 1u;
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1;
                exp--;
            }
            mant &= 0x03ffu;
            fbits = sign | ((exp + 127u - 15u) << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        fbits = sign | 0x7f800000u | (mant << 13);
    } else {
        fbits = sign | ((exp + 127u - 15u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    memcpy(&out, &fbits, sizeof(out));
    return out;
}

static enum a7xx_tex_wrap m2a_wrap_from_air(uint8_t addr) {
    switch (addr) {
    case 2u: /* AIR_SAMPLER_REPEAT */          return A7XX_TEX_WRAP_REPEAT;
    case 3u: /* AIR_SAMPLER_MIRRORED_REPEAT */ return A7XX_TEX_WRAP_MIRROR_REPEAT;
    case 0u: /* AIR_SAMPLER_CLAMP_TO_ZERO */
    case 4u: /* AIR_SAMPLER_CLAMP_TO_BORDER */ return A7XX_TEX_WRAP_CLAMP_TO_BORDER;
    case 1u: /* AIR_SAMPLER_CLAMP_TO_EDGE */
    default:                                   return A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    }
}

void m2a_plugin_pack_inline_sampler(struct m2a_device *dev, const struct m2a_inline_sampler *is, uint32_t outDwords4[4]) {
    if (!outDwords4) {
        return;
    }
    struct a7xx_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.gen = adreno_gen_ops_for_chip(dev ? m2a_device_chip_info(dev) : NULL);
    if (is) {
        sd.mag_filter = (is->mag_filter != 0u) ? A7XX_TEX_FILTER_LINEAR : A7XX_TEX_FILTER_NEAREST;
        sd.min_filter = (is->min_filter != 0u) ? A7XX_TEX_FILTER_LINEAR : A7XX_TEX_FILTER_NEAREST;
        sd.mip_filter = (is->mip_filter == 2u)
                            ? A7XX_MIPFILTER_LINEAR
                            : ((is->mip_filter == 1u) ? A7XX_MIPFILTER_NEAREST : A7XX_MIPFILTER_NONE);
        sd.wrap_s = m2a_wrap_from_air(is->address[0]);
        sd.wrap_t = m2a_wrap_from_air(is->address[1]);
        sd.wrap_r = m2a_wrap_from_air(is->address[2]);
        sd.max_aniso = is->max_anisotropy > 0u ? is->max_anisotropy : 1u;
        sd.unnormalized_coords = (is->pixel_coord != 0u);
        sd.min_lod = m2a_half_bits_to_float(is->lod_min_half);
        sd.max_lod = m2a_half_bits_to_float(is->lod_max_half);
        if (sd.max_lod < sd.min_lod) {
            sd.max_lod = sd.min_lod;
        }
        sd.border_color_idx = (is->address[0] == 0u || is->address[1] == 0u || is->address[2] == 0u)
                                  ? 0u : (uint32_t)is->border_color;
    } else {
        sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.max_aniso = 1u;
    }
    a7xx_pack_tex_samp16(outDwords4, &sd);
}
#endif

BOOL m2a_plugin_ensure_null_tex(struct m2a_plugin_device_state *st, struct m2a_bo **outBo,
                                uint32_t outDwords16[16]) {
    if (!st || !st->core_dev) {
        return NO;
    }
    if (!st->has_null_tex_const) {
        struct m2a_bo *bo = NULL;
        if (m2a_bo_alloc(st->core_dev, 4096ULL,
                         M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, true, &bo) == M2A_OK && bo) {
            void *p = m2a_bo_cpu_map(bo);
            if (p) {
                memset(p, 0, 4096u);
                m2a_bo_sync_cache(bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
            }
            struct a7xx_tex_desc td;
            memset(&td, 0, sizeof(td));
            td.format = M2A_FMT_RGBA8_UNORM;
            td.type = A7XX_TEX_TYPE_2D;
            td.width = 1u;
            td.height = 1u;
            td.depth = 1u;
            td.mip_levels = 1u;
            td.array_layers = 1u;
            td.samples = 1u;
            td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;
            struct a7xx_tex_layout layout;
            const struct m2a_chip_info *chip = m2a_device_chip_info(st->core_dev);
            if (a7xx_tex_layout_init(&layout, &td, chip) == M2A_OK) {
                struct a7xx_tex_view_desc view;
                memset(&view, 0, sizeof(view));
                view.layout = &layout;
                view.base_iova = bo->iova;
                view.format_override = M2A_FMT_RGBA8_UNORM;
                view.mip_count = 1u;
                view.layer_count = 1u;
                view.swiz[0] = A7XX_TEX_SWIZ_ZERO;
                view.swiz[1] = A7XX_TEX_SWIZ_ZERO;
                view.swiz[2] = A7XX_TEX_SWIZ_ZERO;
                view.swiz[3] = A7XX_TEX_SWIZ_ZERO;
                if (a7xx_pack_tex_const64(st->null_tex_const, &view) == M2A_OK) {
                    st->null_tex_bo = bo;
                    st->has_null_tex_const = YES;
                }
            }
            if (!st->has_null_tex_const) {
                m2a_bo_release(bo);
            }
        }
    }
    if (!st->has_null_tex_const) {
        return NO;
    }
    if (outBo) {
        *outBo = st->null_tex_bo;
    }
    if (outDwords16) {
        memcpy(outDwords16, st->null_tex_const, sizeof(st->null_tex_const));
    }
    return YES;
}

void m2a_plugin_ensure_default_samp(struct m2a_plugin_device_state *st, uint32_t outDwords4[4]) {
    if (st && !st->has_default_samp_const) {
        struct a7xx_sampler_desc sd;
        memset(&sd, 0, sizeof(sd));
        sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
        sd.max_aniso = 1u;
        sd.gen = adreno_gen_ops_for_chip(st->core_dev ? m2a_device_chip_info(st->core_dev) : NULL);
        a7xx_pack_tex_samp16(st->default_samp_const, &sd);
        st->has_default_samp_const = YES;
    }
    if (outDwords4) {
        if (st && st->has_default_samp_const) {
            memcpy(outDwords4, st->default_samp_const, sizeof(st->default_samp_const));
        } else {
            struct a7xx_sampler_desc sd;
            memset(&sd, 0, sizeof(sd));
            sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
            sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
            sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
            sd.max_aniso = 1u;
            a7xx_pack_tex_samp16(outDwords4, &sd);
        }
    }
}

static enum a7xx_blend_factor m2a_blend_factor_from_mtl(MTLBlendFactor f) {
    switch (f) {
    case MTLBlendFactorZero:                     return A7XX_FACTOR_ZERO;
    case MTLBlendFactorOne:                      return A7XX_FACTOR_ONE;
    case MTLBlendFactorSourceColor:              return A7XX_FACTOR_SRC_COLOR;
    case MTLBlendFactorOneMinusSourceColor:      return A7XX_FACTOR_ONE_MINUS_SRC_COLOR;
    case MTLBlendFactorSourceAlpha:              return A7XX_FACTOR_SRC_ALPHA;
    case MTLBlendFactorOneMinusSourceAlpha:      return A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    case MTLBlendFactorDestinationColor:         return A7XX_FACTOR_DST_COLOR;
    case MTLBlendFactorOneMinusDestinationColor: return A7XX_FACTOR_ONE_MINUS_DST_COLOR;
    case MTLBlendFactorDestinationAlpha:         return A7XX_FACTOR_DST_ALPHA;
    case MTLBlendFactorOneMinusDestinationAlpha: return A7XX_FACTOR_ONE_MINUS_DST_ALPHA;
    case MTLBlendFactorSourceAlphaSaturated:     return A7XX_FACTOR_SRC_ALPHA_SATURATE;
    case MTLBlendFactorBlendColor:               return A7XX_FACTOR_CONST_COLOR;
    case MTLBlendFactorOneMinusBlendColor:       return A7XX_FACTOR_ONE_MINUS_CONST_COL;
    case MTLBlendFactorBlendAlpha:               return A7XX_FACTOR_CONST_ALPHA;
    case MTLBlendFactorOneMinusBlendAlpha:       return A7XX_FACTOR_ONE_MINUS_CONST_ALP;
    case MTLBlendFactorSource1Color:             return A7XX_FACTOR_SRC1_COLOR;
    case MTLBlendFactorOneMinusSource1Color:     return A7XX_FACTOR_ONE_MINUS_SRC1_COLOR;
    case MTLBlendFactorSource1Alpha:             return A7XX_FACTOR_SRC1_ALPHA;
    case MTLBlendFactorOneMinusSource1Alpha:     return A7XX_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default:                                     return A7XX_FACTOR_ONE;
    }
}

static enum a7xx_blend_op m2a_blend_op_from_mtl(MTLBlendOperation op) {
    switch (op) {
    case MTLBlendOperationSubtract:        return A7XX_BLEND_SUBTRACT;
    case MTLBlendOperationReverseSubtract: return A7XX_BLEND_REVERSE_SUBTRACT;
    case MTLBlendOperationMin:             return A7XX_BLEND_MIN;
    case MTLBlendOperationMax:             return A7XX_BLEND_MAX;
    case MTLBlendOperationAdd:
    default:                               return A7XX_BLEND_ADD;
    }
}

static uint8_t m2a_write_mask_from_mtl(MTLColorWriteMask mask) {
    uint8_t out = 0u;
    if (mask & MTLColorWriteMaskRed)   { out |= 0x1u; }
    if (mask & MTLColorWriteMaskGreen) { out |= 0x2u; }
    if (mask & MTLColorWriteMaskBlue)  { out |= 0x4u; }
    if (mask & MTLColorWriteMaskAlpha) { out |= 0x8u; }
    return out;
}

static enum a7xx_pixel_format m2a_vtx_format_from_mtl(MTLVertexFormat fmt) {
    switch (fmt) {
    case MTLVertexFormatUChar:               return M2A_FMT_R8_UINT;
    case MTLVertexFormatChar:                return M2A_FMT_R8_SINT;
    case MTLVertexFormatUCharNormalized:     return M2A_FMT_R8_UNORM;
    case MTLVertexFormatCharNormalized:      return M2A_FMT_R8_SNORM;
    case MTLVertexFormatUChar2:              return M2A_FMT_RG8_UINT;
    case MTLVertexFormatChar2:               return M2A_FMT_RG8_SINT;
    case MTLVertexFormatUChar2Normalized:    return M2A_FMT_RG8_UNORM;
    case MTLVertexFormatChar2Normalized:     return M2A_FMT_RG8_SNORM;
    case MTLVertexFormatUChar3:              return M2A_FMT_RGB8_UINT;
    case MTLVertexFormatChar3:               return M2A_FMT_RGB8_SINT;
    case MTLVertexFormatUChar3Normalized:    return M2A_FMT_RGB8_UNORM;
    case MTLVertexFormatChar3Normalized:     return M2A_FMT_RGB8_SNORM;
    case MTLVertexFormatUChar4:              return M2A_FMT_RGBA8_UINT;
    case MTLVertexFormatChar4:               return M2A_FMT_RGBA8_SINT;
    case MTLVertexFormatUChar4Normalized:    return M2A_FMT_RGBA8_UNORM;
    case MTLVertexFormatChar4Normalized:     return M2A_FMT_RGBA8_SNORM;
    case MTLVertexFormatUChar4Normalized_BGRA: return M2A_FMT_BGRA8_UNORM;
    case MTLVertexFormatUShort:              return M2A_FMT_R16_UINT;
    case MTLVertexFormatShort:               return M2A_FMT_R16_SINT;
    case MTLVertexFormatUShortNormalized:    return M2A_FMT_R16_UNORM;
    case MTLVertexFormatShortNormalized:     return M2A_FMT_R16_SNORM;
    case MTLVertexFormatUShort2:             return M2A_FMT_RG16_UINT;
    case MTLVertexFormatShort2:              return M2A_FMT_RG16_SINT;
    case MTLVertexFormatUShort2Normalized:   return M2A_FMT_RG16_UNORM;
    case MTLVertexFormatShort2Normalized:    return M2A_FMT_RG16_SNORM;
    case MTLVertexFormatUShort3:             return M2A_FMT_RGB16_UINT;
    case MTLVertexFormatShort3:              return M2A_FMT_RGB16_SINT;
    case MTLVertexFormatUShort3Normalized:   return M2A_FMT_RGB16_UNORM;
    case MTLVertexFormatShort3Normalized:    return M2A_FMT_RGB16_SNORM;
    case MTLVertexFormatUShort4:             return M2A_FMT_RGBA16_UINT;
    case MTLVertexFormatShort4:              return M2A_FMT_RGBA16_SINT;
    case MTLVertexFormatUShort4Normalized:   return M2A_FMT_RGBA16_UNORM;
    case MTLVertexFormatShort4Normalized:    return M2A_FMT_RGBA16_SNORM;
    case MTLVertexFormatHalf:                return M2A_FMT_R16_FLOAT;
    case MTLVertexFormatHalf2:               return M2A_FMT_RG16_FLOAT;
    case MTLVertexFormatHalf3:               return M2A_FMT_RGB16_FLOAT;
    case MTLVertexFormatHalf4:               return M2A_FMT_RGBA16_FLOAT;
    case MTLVertexFormatFloat:               return M2A_FMT_R32_FLOAT;
    case MTLVertexFormatFloat2:              return M2A_FMT_RG32_FLOAT;
    case MTLVertexFormatFloat3:              return M2A_FMT_RGB32_FLOAT;
    case MTLVertexFormatFloat4:              return M2A_FMT_RGBA32_FLOAT;
    case MTLVertexFormatInt:                 return M2A_FMT_R32_SINT;
    case MTLVertexFormatUInt:                return M2A_FMT_R32_UINT;
    case MTLVertexFormatInt2:                return M2A_FMT_RG32_SINT;
    case MTLVertexFormatUInt2:               return M2A_FMT_RG32_UINT;
    case MTLVertexFormatInt3:                return M2A_FMT_RGB32_SINT;
    case MTLVertexFormatUInt3:               return M2A_FMT_RGB32_UINT;
    case MTLVertexFormatInt4:                return M2A_FMT_RGBA32_SINT;
    case MTLVertexFormatUInt4:               return M2A_FMT_RGBA32_UINT;
    case MTLVertexFormatUInt1010102Normalized: return M2A_FMT_RGB10A2_UNORM;
    case MTLVertexFormatInt1010102Normalized:  return M2A_FMT_RGB10A2_SNORM;
    default:
        return M2A_FMT_NONE;
    }
}

#ifdef M2A_ENABLE_COMPILER
static size_t m2a_fc_size_for_mtl_type(MTLDataType dt) {
    switch (dt) {
    case MTLDataTypeBool:
    case MTLDataTypeChar:
    case MTLDataTypeUChar:
        return 1u;
    case MTLDataTypeBool2:
    case MTLDataTypeChar2:
    case MTLDataTypeUChar2:
    case MTLDataTypeShort:
    case MTLDataTypeUShort:
    case MTLDataTypeHalf:
        return 2u;
    case MTLDataTypeBool3:
    case MTLDataTypeChar3:
    case MTLDataTypeUChar3:
        return 3u;
    case MTLDataTypeBool4:
    case MTLDataTypeChar4:
    case MTLDataTypeUChar4:
    case MTLDataTypeShort2:
    case MTLDataTypeUShort2:
    case MTLDataTypeHalf2:
    case MTLDataTypeInt:
    case MTLDataTypeUInt:
    case MTLDataTypeFloat:
        return 4u;
    case MTLDataTypeShort3:
    case MTLDataTypeUShort3:
    case MTLDataTypeHalf3:
        return 6u;
    case MTLDataTypeShort4:
    case MTLDataTypeUShort4:
    case MTLDataTypeHalf4:
    case MTLDataTypeInt2:
    case MTLDataTypeUInt2:
    case MTLDataTypeFloat2:
        return 8u;
    case MTLDataTypeInt3:
    case MTLDataTypeUInt3:
    case MTLDataTypeFloat3:
        return 12u;
    case MTLDataTypeInt4:
    case MTLDataTypeUInt4:
    case MTLDataTypeFloat4:
        return 16u;
    default:
        return 0u;
    }
}

static void m2a_extract_fc_values(MTLFunctionConstantValues *constantValues,
                                  M2ALibrary *library,
                                  const char *fnName,
                                  struct m2a_fc_value **outValues,
                                  uint32_t *outCount) {
    if (outValues) { *outValues = NULL; }
    if (outCount) { *outCount = 0u; }
    if (!constantValues || !outValues || !outCount) {
        return;
    }
#ifdef __APPLE__
    NSArray *idxArr = nil;
    NSArray *namedArr = nil;
    if ([constantValues respondsToSelector:@selector(newIndexedConstantArray)]) {
        idxArr = ((id (*)(id, SEL))objc_msgSend)(constantValues,
                                                  @selector(newIndexedConstantArray));
    }
    if ([constantValues respondsToSelector:@selector(newNamedConstantArray)]) {
        namedArr = ((id (*)(id, SEL))objc_msgSend)(constantValues,
                                                    @selector(newNamedConstantArray));
    }
    NSUInteger idxCnt = idxArr ? [idxArr count] : 0u;
    NSUInteger namedCnt = namedArr ? [namedArr count] : 0u;
    NSUInteger totalCap = idxCnt + namedCnt;
    if (totalCap > 0u) {
        struct m2a_fc_value *vals =
            (struct m2a_fc_value *)calloc((size_t)totalCap, sizeof(struct m2a_fc_value));
#ifdef M2A_ENABLE_COMPILER
        uint32_t *namedIndices = NULL;
        if (vals && namedCnt > 0u && library) {
            const char **namedPtrs = (const char **)calloc((size_t)namedCnt, sizeof(const char *));
            namedIndices = (uint32_t *)malloc((size_t)namedCnt * sizeof(uint32_t));
            if (namedPtrs && namedIndices) {
                for (NSUInteger i = 0u; i < namedCnt; i++) {
                    id item = [namedArr objectAtIndex:i];
                    if (item && [item respondsToSelector:@selector(name)]) {
                        NSString *fcNameStr = ((id (*)(id, SEL))objc_msgSend)(item, @selector(name));
                        namedPtrs[i] = fcNameStr ? [fcNameStr UTF8String] : NULL;
                    }
                    namedIndices[i] = UINT32_MAX;
                }
                [library resolveNamedFunctionConstants:namedPtrs
                                            outIndices:namedIndices
                                                 count:(uint32_t)namedCnt
                                           forFunction:fnName];
            } else {
                free(namedIndices);
                namedIndices = NULL;
            }
            free(namedPtrs);
        }
#endif
        if (vals) {
            uint32_t used = 0u;
            NSArray *lists[2] = { idxArr, namedArr };
            for (int li = 0; li < 2; li++) {
                NSArray *arr = lists[li];
                if (!arr) {
                    continue;
                }
                NSUInteger cnt = [arr count];
                for (NSUInteger i = 0u; i < cnt; i++) {
                    id item = [arr objectAtIndex:i];
                    if (!item || ![item respondsToSelector:@selector(dataType)] ||
                        ![item respondsToSelector:@selector(data)]) {
                        continue;
                    }
                    uint32_t resolvedIdx = UINT32_MAX;
                    if (li == 0 && [item respondsToSelector:@selector(index)]) {
                        NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(item, @selector(index));
                        if (idx <= UINT32_MAX) {
                            resolvedIdx = (uint32_t)idx;
                        }
                    } else if (li == 1) {
#ifdef M2A_ENABLE_COMPILER
                        if (namedIndices && i < namedCnt) {
                            resolvedIdx = namedIndices[i];
                        }
#else
                        (void)library;
                        (void)fnName;
#endif
                    }
                    if (resolvedIdx == UINT32_MAX && [item respondsToSelector:@selector(index)]) {
                        NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(item, @selector(index));
                        if (idx < UINT32_MAX) {
                            resolvedIdx = (uint32_t)idx;
                        }
                    }
                    MTLDataType dt = ((MTLDataType (*)(id, SEL))objc_msgSend)(item, @selector(dataType));
                    const void *ptr = ((const void *(*)(id, SEL))objc_msgSend)(item, @selector(data));
                    size_t sz = m2a_fc_size_for_mtl_type(dt);
                    if (resolvedIdx == UINT32_MAX || !ptr || sz == 0u || sz > 16u) {
                        continue;
                    }
                    uint8_t raw[16];
                    memset(raw, 0, sizeof(raw));
                    memcpy(raw, ptr, sz);
                    struct m2a_fc_value entry;
                    entry.index = resolvedIdx;
                    memcpy(&entry.bits_lo, raw, 8u);
                    memcpy(&entry.bits_hi, raw + 8u, 8u);
                    entry.supplied = true;
                    BOOL replaced = NO;
                    for (uint32_t k = 0u; k < used; k++) {
                        if (vals[k].index == resolvedIdx) {
                            vals[k] = entry;
                            replaced = YES;
                            break;
                        }
                    }
                    if (!replaced) {
                        vals[used++] = entry;
                    }
                }
            }
            for (uint32_t i = 1u; i < used; i++) {
                struct m2a_fc_value cur = vals[i];
                uint32_t j = i;
                while (j > 0u && vals[j - 1u].index > cur.index) {
                    vals[j] = vals[j - 1u];
                    j--;
                }
                vals[j] = cur;
            }
            if (used > 0u) {
                *outValues = vals;
                *outCount = used;
            } else {
                free(vals);
            }
        }
#ifdef M2A_ENABLE_COMPILER
        free(namedIndices);
#endif
    }
    [idxArr release];
    [namedArr release];
#else
    (void)library;
    (void)fnName;
    (void)m2a_fc_size_for_mtl_type;
#endif
}

static m2a_status_t m2a_compute_fn_digest(const void *airBytes,
                                          size_t airLen,
                                          const char *fnName,
                                          size_t fnLen,
                                          const struct m2a_fc_value *fcValues,
                                          uint32_t fcCount,
                                          uint32_t gpuId,
                                          uint32_t chipId,
                                          uint8_t outDigest[32]) {
    if (fcCount == 0u || !fcValues) {
        return m2a_shader_cache_compute_digest(airBytes, airLen,
                                               fnName, fnLen,
                                               gpuId, chipId,
                                               M2A_SHADER_CACHE_ABI_VER, outDigest);
    }
    size_t recBytes = 24u;
    size_t bufLen = fnLen + 1u + (size_t)fcCount * recBytes;
    uint8_t *buf = (uint8_t *)calloc(1u, bufLen);
    if (!buf) {
        return M2A_ERR_NO_MEM;
    }
    if (fnName && fnLen > 0u) {
        memcpy(buf, fnName, fnLen);
    }
    size_t off = fnLen + 1u;
    for (uint32_t i = 0u; i < fcCount; i++) {
        uint32_t sup = fcValues[i].supplied ? 1u : 0u;
        memcpy(buf + off, &fcValues[i].index, 4u);
        memcpy(buf + off + 4u, &fcValues[i].bits_lo, 8u);
        memcpy(buf + off + 12u, &fcValues[i].bits_hi, 8u);
        memcpy(buf + off + 20u, &sup, 4u);
        off += recBytes;
    }
    m2a_status_t st = m2a_shader_cache_compute_digest(airBytes, airLen,
                                                      buf, bufLen,
                                                      gpuId, chipId,
                                                      M2A_SHADER_CACHE_ABI_VER, outDigest);
    free(buf);
    return st;
}
#endif

/* --------------------------------------------------------------------------
 * M2ABuffer
 * -------------------------------------------------------------------------- */

@implementation M2ABuffer
@dynamic device, label;

- (instancetype)initWithDevice:(id<MTLDevice>)device
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                         bytes:(const void *)bytes
                    noCopyPtr:(void *)noCopyPtr
                   deallocator:(void (^)(void *, NSUInteger))deallocator
                          heap:(id<MTLHeap>)heap
                    heapOffset:(NSUInteger)heapOffset {
    self = [super initWithDevice:device];
    if (self) {
        _length = length;
        _options = options;
        _externalPtr = noCopyPtr;
        _deallocator = deallocator ? [deallocator copy] : nil;
        _parentHeap = [heap retain];
        _heapOffset = heapOffset;
        _promoteLock = OS_UNFAIR_LOCK_INIT;
        atomic_init(&_mirrorSyncCount, 0u);
        atomic_init(&_pendingSyncs, 0u);
        atomic_init(&_pendingReadbacks, 0u);
        atomic_init(&_mirrorPinned, false);
        atomic_init(&_mirrorPromoteFailed, false);

        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
        if (st && st->core_dev && length > 0u) {
            uint32_t bflags = m2a_bo_flags_from_mtl_options(options);
            m2a_status_t allocSt = M2A_OK;
            if (noCopyPtr) {
                bool preferPooledMirror = (st->nocopy_mirror_max_bytes > 0ULL &&
                                           (uint64_t)length <= st->nocopy_mirror_max_bytes);
                if (preferPooledMirror) {
                    allocSt = m2a_bo_alloc(st->core_dev, (uint64_t)length, bflags, YES, &_bo);
                    if (allocSt == M2A_OK && _bo) {
                        bool ok = m2a_plugin_copy_mirror_range_fast(_bo, noCopyPtr, (uint64_t)length,
                                                                    0ULL, (uint64_t)length);
                        if (ok) {
                            _mirrored = YES;
                            _mirrorInitialized = YES;
                            atomic_fetch_add_explicit(&st->nocopy_mirror_cnt, 1u, memory_order_relaxed);
                            atomic_fetch_add_explicit(&st->nocopy_mirror_kib,
                                                      ((uint64_t)length + 1023ULL) >> 10,
                                                      memory_order_relaxed);
                            atomic_fetch_add_explicit(&st->mirrored_created, 1u, memory_order_relaxed);
                        } else {
                            m2a_bo_release(_bo);
                            _bo = NULL;
                            allocSt = M2A_ERR_IO;
                        }
                    }
                    if (!_bo) {
                        allocSt = m2a_bo_import_host(st->core_dev, noCopyPtr, (uint64_t)length,
                                                     bflags, &_bo);
                        if (allocSt == M2A_OK && _bo) {
                            atomic_fetch_add_explicit(&st->nocopy_import_cnt, 1u, memory_order_relaxed);
                            atomic_fetch_add_explicit(&st->nocopy_import_kib,
                                                      ((uint64_t)length + 1023ULL) >> 10,
                                                      memory_order_relaxed);
                        }
                    }
                } else {
                    allocSt = m2a_bo_import_host(st->core_dev, noCopyPtr, (uint64_t)length,
                                                 bflags, &_bo);
                    if (allocSt == M2A_OK && _bo) {
                        atomic_fetch_add_explicit(&st->nocopy_import_cnt, 1u, memory_order_relaxed);
                        atomic_fetch_add_explicit(&st->nocopy_import_kib,
                                                  ((uint64_t)length + 1023ULL) >> 10,
                                                  memory_order_relaxed);
                    }
                    if (allocSt != M2A_OK) {
                        allocSt = m2a_bo_alloc(st->core_dev, (uint64_t)length, bflags, YES, &_bo);
                        if (allocSt == M2A_OK && _bo) {
                            bool ok = m2a_plugin_copy_mirror_range_fast(_bo, noCopyPtr, (uint64_t)length,
                                                                        0ULL, (uint64_t)length);
                            if (ok) {
                                _mirrored = YES;
                                _mirrorInitialized = YES;
                                atomic_fetch_add_explicit(&st->nocopy_mirror_cnt, 1u, memory_order_relaxed);
                                atomic_fetch_add_explicit(&st->nocopy_mirror_kib,
                                                          ((uint64_t)length + 1023ULL) >> 10,
                                                          memory_order_relaxed);
                                atomic_fetch_add_explicit(&st->mirrored_created, 1u, memory_order_relaxed);
                            } else {
                                m2a_bo_release(_bo);
                                _bo = NULL;
                                allocSt = M2A_ERR_IO;
                            }
                        }
                    }
                }
            } else {
                allocSt = m2a_bo_alloc(st->core_dev, (uint64_t)length, bflags, YES, &_bo);
                if (allocSt == M2A_OK && bytes && _bo) {
                    void *dst = m2a_bo_cpu_map(_bo);
                    if (dst) {
                        memcpy(dst, bytes, (size_t)length);
                        m2a_bo_sync_cache(_bo, 0u, (uint64_t)length, M2A_CACHE_CLEAN);
                    }
                }
            }
            if (!_bo) {
                struct m2a_bo_pool_stats ps;
                memset(&ps, 0, sizeof(ps));
                m2a_bo_pool_get_stats(st->core_dev, &ps);
                char oomKey[32];
                char oomLine[192];
                snprintf(oomKey, sizeof(oomKey), "buf:%llu", (unsigned long long)length);
                snprintf(oomLine, sizeof(oomLine),
                         "M2A_OOM pid=%d kind=buf len=%llu nocopy=%d st=%d pool=%u/%lluMB",
                         (int)getpid(), (unsigned long long)length, noCopyPtr ? 1 : 0,
                         (int)allocSt, (unsigned)ps.pooled_count,
                         (unsigned long long)(ps.pooled_bytes >> 20));
                m2a_plugin_diag_note(device, "OOM", "M2ABuffer", oomKey, oomLine);
                [self release];
                return nil;
            }
        }
    }
    return self;
}

- (void)dealloc {
    _mirrored = NO;
    if (_bo) {
        m2a_bo_release(_bo);
        _bo = NULL;
    }
    if (_deallocator && _externalPtr) {
        _deallocator(_externalPtr, _length);
    }
    [_deallocator release];
    _deallocator = nil;
    [_parentHeap release];
    _parentHeap = nil;
    [super dealloc];
}

- (struct m2a_bo *)coreBO {
    return _bo;
}

- (BOOL)isMirrored {
    return _mirrored;
}

- (BOOL)mirrorInitialized {
    return _mirrorInitialized;
}

- (void *)externalPtr {
    return _externalPtr;
}

- (void)pinMirroredBO {
    atomic_store_explicit(&_mirrorPinned, true, memory_order_release);
}

- (void)incPendingMirrorSync {
    atomic_fetch_add_explicit(&_pendingSyncs, 1u, memory_order_acq_rel);
}

- (void)decPendingMirrorSync {
    atomic_fetch_sub_explicit(&_pendingSyncs, 1u, memory_order_acq_rel);
}

- (void)incPendingMirrorReadback {
    atomic_fetch_add_explicit(&_pendingReadbacks, 1u, memory_order_acq_rel);
}

- (void)decPendingMirrorReadback {
    atomic_fetch_sub_explicit(&_pendingReadbacks, 1u, memory_order_acq_rel);
}

- (BOOL)maybePromoteToHostImportForCmdBuf:(struct m2a_cmdbuf *)coreCB {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    if (!st || !st->core_dev) {
        return NO;
    }
    const bool isCompositor = (st->bo_pool_max_bytes >= (512ULL * 1024ULL * 1024ULL));
    uint32_t promoteThresh = isCompositor ? 32u : ((_length >= 65536u) ? 2u : 4u);
    if (!_mirrored || !_externalPtr || _length == 0u ||
        atomic_load_explicit(&_mirrorPinned, memory_order_acquire) ||
        atomic_load_explicit(&_mirrorPromoteFailed, memory_order_acquire) ||
        atomic_load_explicit(&_mirrorSyncCount, memory_order_acquire) < promoteThresh ||
        atomic_load_explicit(&_pendingSyncs, memory_order_acquire) != 0u ||
        atomic_load_explicit(&_pendingReadbacks, memory_order_acquire) != 0u) {
        return NO;
    }
    /* Compositor (backboardd/SpringBoard): require 32 syncs + 1 per 32ms rate-limit
     * so transient animation buffers stop stalling while long-lived buffers promote. */
    if (isCompositor) {
        static atomic_uint_fast64_t g_bb_last_promote_ns = 0ULL;
        struct timespec pts;
        clock_gettime(CLOCK_MONOTONIC, &pts);
        uint64_t nowNs = (uint64_t)pts.tv_sec * 1000000000ULL + (uint64_t)pts.tv_nsec;
        uint64_t prevNs = atomic_load_explicit(&g_bb_last_promote_ns, memory_order_relaxed);
        if (prevNs > 0ULL && nowNs > prevNs && (nowNs - prevNs) < 32000000ULL) {
            return NO;
        }
        if (!atomic_compare_exchange_strong_explicit(&g_bb_last_promote_ns, &prevNs, nowNs,
                                                     memory_order_acq_rel, memory_order_relaxed)) {
            return NO;
        }
    }
    const struct m2a_gpu_caps *caps = m2a_device_caps(st->core_dev);
    uint64_t pg = (caps && caps->host_page_size > 0u) ? (uint64_t)caps->host_page_size : 4096ULL;
    if (((uintptr_t)_externalPtr & (uintptr_t)(pg - 1ULL)) != 0u) {
        atomic_store_explicit(&_mirrorPromoteFailed, true, memory_order_release);
        return NO;
    }
    os_unfair_lock_lock(&_promoteLock);
    if (!_mirrored || !_externalPtr || _length == 0u ||
        atomic_load_explicit(&_mirrorPinned, memory_order_acquire) ||
        atomic_load_explicit(&_mirrorPromoteFailed, memory_order_acquire) ||
        atomic_load_explicit(&_pendingSyncs, memory_order_acquire) != 0u ||
        atomic_load_explicit(&_pendingReadbacks, memory_order_acquire) != 0u) {
        os_unfair_lock_unlock(&_promoteLock);
        return NO;
    }
    uint32_t bflags = m2a_bo_flags_from_mtl_options(_options);
    struct m2a_bo *impBo = NULL;
    m2a_status_t ist = m2a_bo_import_host(st->core_dev, _externalPtr, (uint64_t)_length,
                                          bflags, &impBo);
    if (ist == M2A_OK && impBo) {
        struct m2a_bo *oldBo = _bo;
        if (oldBo && ((NSUInteger)[self storageMode] != 1u)) {
            (void)m2a_plugin_copy_mirror_range_fast(oldBo, _externalPtr, (uint64_t)_length,
                                                    0ULL, (uint64_t)_length);
        }
        if (coreCB && oldBo) {
            (void)m2a_cmdbuf_attach_bo(coreCB, oldBo);
        }
        _bo = impBo;
        atomic_thread_fence(memory_order_release);
        _mirrored = NO;
        os_unfair_lock_unlock(&_promoteLock);
        if (oldBo) {
            m2a_bo_release(oldBo);
        }
        atomic_fetch_add_explicit(&st->mirror_promote_cnt, 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&st->mirror_promote_kib,
                                  ((uint64_t)_length + 1023ULL) >> 10,
                                  memory_order_relaxed);
        return YES;
    }
    atomic_store_explicit(&_mirrorPromoteFailed, true, memory_order_release);
    os_unfair_lock_unlock(&_promoteLock);
    return NO;
}

- (struct m2a_bo *)rotateMirroredBOIfBusy {
    if (!_mirrored || !_bo || !_externalPtr || _length == 0u ||
        ((NSUInteger)[self storageMode] == 1u) || _hasBackingTextures ||
        atomic_load_explicit(&_mirrorPinned, memory_order_acquire) ||
        atomic_load_explicit(&_pendingReadbacks, memory_order_acquire) != 0u) {
        return _bo;
    }
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    if (!st || !st->core_dev) {
        return _bo;
    }
    os_unfair_lock_lock(&_promoteLock);
    if (!_mirrored || !_bo || !_externalPtr || _length == 0u || _hasBackingTextures ||
        atomic_load_explicit(&_mirrorPinned, memory_order_acquire) ||
        atomic_load_explicit(&_pendingReadbacks, memory_order_acquire) != 0u) {
        struct m2a_bo *cur = _bo;
        os_unfair_lock_unlock(&_promoteLock);
        return cur;
    }
    bool busy = (atomic_load_explicit(&_pendingSyncs, memory_order_acquire) > 0u) ||
                !m2a_device_bo_is_retired(st->core_dev, _bo);
    if (!busy) {
        struct m2a_bo *cur = _bo;
        os_unfair_lock_unlock(&_promoteLock);
        return cur;
    }
    uint32_t bflags = m2a_bo_flags_from_mtl_options(_options);
    struct m2a_bo *newBo = NULL;
    if (m2a_bo_alloc(st->core_dev, (uint64_t)_length, bflags, YES, &newBo) == M2A_OK && newBo) {
        if (m2a_plugin_copy_mirror_range_fast(newBo, _externalPtr, (uint64_t)_length,
                                              0ULL, (uint64_t)_length)) {
            struct m2a_bo *oldBo = _bo;
            _bo = newBo;
            _mirrorInitialized = YES;
            atomic_thread_fence(memory_order_release);
            os_unfair_lock_unlock(&_promoteLock);
            if (oldBo) {
                m2a_bo_release(oldBo);
            }
            return newBo;
        }
        m2a_bo_release(newBo);
    }
    struct m2a_bo *cur = _bo;
    os_unfair_lock_unlock(&_promoteLock);
    return cur;
}

- (void)syncMirroredTargetBO:(struct m2a_bo *)targetBO {
    if (!targetBO || !_externalPtr || _length == 0u ||
        ((NSUInteger)[self storageMode] == 1u)) {
        return;
    }
    if (m2a_plugin_copy_mirror_range_fast(targetBO, _externalPtr, (uint64_t)_length,
                                          0ULL, (uint64_t)_length)) {
        _mirrorInitialized = YES;
        atomic_fetch_add_explicit(&_mirrorSyncCount, 1u, memory_order_release);
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        if (st) {
            atomic_fetch_add_explicit(&st->mirror_sync_cnt, 1u, memory_order_relaxed);
            atomic_fetch_add_explicit(&st->mirror_sync_kib,
                                      ((uint64_t)_length + 1023ULL) >> 10,
                                      memory_order_relaxed);
        }
    }
}

- (void)syncMirroredContents {
    if ((NSUInteger)[self storageMode] == 1u) { /* MTLStorageModeManaged */
        return;
    }
    [self syncMirroredRange:NSMakeRange(0u, _length)];
}

- (void)syncMirroredRange:(NSRange)range {
    if (!_mirrored || !_bo || !_externalPtr || _length == 0u ||
        range.location >= _length || range.length == 0u) {
        return;
    }
    if (m2a_plugin_copy_mirror_range_fast(_bo, _externalPtr, (uint64_t)_length,
                                          (uint64_t)range.location, (uint64_t)range.length)) {
        _mirrorInitialized = YES;
        atomic_fetch_add_explicit(&_mirrorSyncCount, 1u, memory_order_release);
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        if (st) {
            atomic_fetch_add_explicit(&st->mirror_sync_cnt, 1u, memory_order_relaxed);
            atomic_fetch_add_explicit(&st->mirror_sync_kib,
                                      ((uint64_t)range.length + 1023ULL) >> 10,
                                      memory_order_relaxed);
        }
    }
}

- (void)syncMirroredReadback {
    if (!_mirrored || !_bo || !_externalPtr || _length == 0u) {
        return;
    }
    if (m2a_plugin_copy_mirror_readback(_bo, _externalPtr, (uint64_t)_length)) {
        _mirrorInitialized = YES;
    }
}

- (NSUInteger)length {
    return _length;
}

- (NSUInteger)allocatedSize {
    return _bo ? (NSUInteger)_bo->alloc_size : _length;
}

- (NSUInteger)resourceSize {
    return [self allocatedSize];
}

- (uint64_t)gpuAddress {
    if (_mirrored) {
        [self pinMirroredBO];
    }
    return _bo ? _bo->iova : 0ULL;
}

- (void *)contents {
    if (_externalPtr) {
        return _externalPtr;
    }
    return _bo ? m2a_bo_cpu_map(_bo) : NULL;
}

- (void)didModifyRange:(NSRange)range {
    if (_mirrored) {
        [self syncMirroredRange:range];
    } else if (_bo && range.length > 0u) {
        m2a_bo_sync_cache(_bo, (uint64_t)range.location, (uint64_t)range.length, M2A_CACHE_CLEAN);
    }
}

- (MTLResourceOptions)resourceOptions {
    return _options;
}

- (MTLStorageMode)storageMode {
    return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
}

- (MTLCPUCacheMode)cpuCacheMode {
    return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift);
}

- (MTLHazardTrackingMode)hazardTrackingMode {
    return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >>
                                   MTLResourceHazardTrackingModeShift);
}

- (id<MTLHeap>)heap {
    return _parentHeap;
}

- (NSUInteger)heapOffset {
    return _heapOffset;
}

- (BOOL)isAliasable {
    return NO;
}

- (void)makeAliasable {
}

- (NSUInteger)protectionOptions {
    return 0u;
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    (void)state;
    return MTLPurgeableStateNonVolatile;
}

- (void)waitUntilComplete {
}

- (IOSurfaceRef)iosurface {
    return NULL;
}

- (void)addDebugMarker:(NSString *)marker range:(NSRange)range {
    (void)marker;
    (void)range;
}

- (void)removeAllDebugMarkers {
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow {
    _hasBackingTextures = YES;
    return [[M2ATexture alloc] initWithDevice:_device
                                   descriptor:descriptor
                                    iosurface:NULL
                                        plane:0u
                                       buffer:self
                                 bufferOffset:offset
                            bufferBytesPerRow:bytesPerRow
                                         heap:nil
                                   heapOffset:0u];
}

- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage;
    return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}

- (MTLBufferSparseTier)sparseBufferTier {
    return MTLBufferSparseTierNone;
}

- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor
                                  offset:(NSUInteger)offset
                                   error:(NSError **)error {
    (void)descriptor;
    (void)offset;
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.buffer" code:-1 userInfo:nil];
    }
    return nil;
}

- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token {
    (void)task_id_token;
    return 0;
}

@end

/* --------------------------------------------------------------------------
 * M2ATextureLayout (Linear CPU->GPU Staging Layout for CoreUI / ImageIO)
 * -------------------------------------------------------------------------- */

@implementation M2ATextureLayout

- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLTextureDescriptor *)descriptor
          isHeapOrBufferBacked:(BOOL)backed {
    (void)backed;
    self = [super initWithDevice:device];
    if (self) {
        if (!descriptor) {
            [self release];
            return nil;
        }
        _pixelFormat = descriptor.pixelFormat;
        _hwFormat = m2a_a7xx_format_from_mtl(_pixelFormat);
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(_hwFormat);

        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
        const struct m2a_chip_info *chip =
            (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;

        uint32_t w = (uint32_t)(descriptor.width > 0u ? descriptor.width : 1u);
        uint32_t h = (uint32_t)(descriptor.height > 0u ? descriptor.height : 1u);
        uint32_t d = (uint32_t)(descriptor.depth > 0u ? descriptor.depth : 1u);
        uint32_t mips = (uint32_t)(descriptor.mipmapLevelCount > 0u ? descriptor.mipmapLevelCount : 1u);
        uint32_t samples = (uint32_t)(descriptor.sampleCount > 0u ? descriptor.sampleCount : 1u);

        struct a7xx_tex_desc td;
        memset(&td, 0, sizeof(td));
        td.format = _hwFormat;
        td.type = m2a_a7xx_tex_type_from_mtl(descriptor.textureType);
        td.width = w;
        td.height = h;
        td.depth = d;
        td.mip_levels = mips;
        td.array_layers = m2a_mtl_hw_array_layers(descriptor.textureType, descriptor.arrayLength);
        td.samples = samples;
        td.usage_flags = m2a_a7xx_tex_usage_from_mtl(descriptor.usage, YES,
                                                     descriptor.allowGPUOptimizedContents);

        if (a7xx_tex_layout_init(&_hwLayout, &td, chip) != M2A_OK) {
            [self release];
            return nil;
        }

        _alignment = 4096u;
        uint64_t alignedSz = (_hwLayout.total_size + 4095ULL) & ~4095ULL;
        _size = (NSUInteger)(alignedSz > 0ULL ? alignedSz : 4096ULL);
        _copyGranularity = (MTLSize){
            (NSUInteger)a7xx_fmt_block_w(fi),
            (NSUInteger)a7xx_fmt_block_h(fi),
            1u,
        };
        _watermark.val[0] = 0x4d32414c41593031ULL;
        _watermark.val[1] = 0x413735304c494e45ULL;
    }
    return self;
}

- (NSUInteger)size {
    return _size;
}

- (NSUInteger)alignment {
    return _alignment;
}

- (MTLSize)copyGranularity {
    return _copyGranularity;
}

- (M2ATextureLayoutWatermark)watermark {
    return _watermark;
}

- (void)initializeTextureMemory:(void *)textureMemory {
    if (textureMemory && _size > 0u) {
        memset(textureMemory, 0, (size_t)_size);
    }
}

- (void)finalizeTextureMemory:(void *)textureMemory {
    (void)textureMemory;
}

- (void)_copyLinearBytes:(void *)linearBytes
                  offset:(NSUInteger)linearOffset
             bytesPerRow:(NSUInteger)linearBytesPerRow
           bytesPerImage:(NSUInteger)linearBytesPerImage
           textureMemory:(void *)textureMemory
                   slice:(NSUInteger)textureSlice
                   level:(NSUInteger)textureLevel
                  region:(MTLRegion)region
                toTexMem:(BOOL)toTexMem {
    if (!linearBytes || !textureMemory || region.size.width == 0u ||
        region.size.height == 0u || textureLevel >= (NSUInteger)_hwLayout.mip_levels) {
        return;
    }
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(_hwFormat);
    uint32_t bw = a7xx_fmt_block_w(fi);
    uint32_t bh = a7xx_fmt_block_h(fi);
    uint64_t bpp = (uint64_t)((fi && fi->cpp > 0u) ? fi->cpp : m2a_bytes_per_pixel(_pixelFormat));

    uint64_t ox = (uint64_t)region.origin.x / (uint64_t)bw;
    uint64_t oy = (uint64_t)region.origin.y / (uint64_t)bh;
    uint64_t blocksW = ((uint64_t)region.size.width + (uint64_t)bw - 1ULL) / (uint64_t)bw;
    uint64_t blocksH = ((uint64_t)region.size.height + (uint64_t)bh - 1ULL) / (uint64_t)bh;

    uint64_t rowBytes = blocksW * bpp;
    uint64_t linRowStride = (linearBytesPerRow > 0u) ? (uint64_t)linearBytesPerRow : rowBytes;
    uint64_t linImgStride = (linearBytesPerImage > 0u) ? (uint64_t)linearBytesPerImage
                                                       : (blocksH * linRowStride);

    uint32_t lvl = (uint32_t)textureLevel;
    uint32_t slc = (uint32_t)textureSlice;
    uint64_t texPitch = (uint64_t)a7xx_tex_mip_pitch(&_hwLayout, lvl);
    if (texPitch == 0ULL) {
        texPitch = rowBytes;
    }
    uint64_t baseOff = a7xx_tex_surface_offset(&_hwLayout, lvl, slc);
    uint64_t depthCnt = (region.size.depth > 0u) ? (uint64_t)region.size.depth : 1ULL;
    uint64_t sliceStride = (_hwLayout.type == A7XX_TEX_TYPE_3D && lvl < _hwLayout.mip_levels)
                               ? (uint64_t)_hwLayout.slices[lvl].size0
                               : _hwLayout.layer_size;

    uint8_t *texBase = (uint8_t *)textureMemory;
    uint8_t *linBase = (uint8_t *)linearBytes + (uint64_t)linearOffset;
    uint64_t texLimit = (uint64_t)_size;

    for (uint64_t z = 0ULL; z < depthCnt; z++) {
        uint64_t zOff = baseOff + ((uint64_t)region.origin.z + z) * sliceStride;
        uint8_t *linZ = linBase + z * linImgStride;
        for (uint64_t y = 0ULL; y < blocksH; y++) {
            uint64_t texOff = zOff + (oy + y) * texPitch + ox * bpp;
            if (texOff >= texLimit) {
                continue;
            }
            uint64_t avail = texLimit - texOff;
            uint64_t n = rowBytes < avail ? rowBytes : avail;
            if (toTexMem) {
                memcpy(texBase + texOff, linZ + y * linRowStride, (size_t)n);
            } else {
                memcpy(linZ + y * linRowStride, texBase + texOff, (size_t)n);
            }
        }
    }
}

- (void)copyFromLinearBytes:(const void *)linearBytes
               linearOffset:(NSUInteger)linearOffset
          linearBytesPerRow:(NSUInteger)linearBytesPerRow
        linearBytesPerImage:(NSUInteger)linearBytesPerImage
            toTextureMemory:(void *)textureMemory
               textureSlice:(NSUInteger)textureSlice
               textureLevel:(NSUInteger)textureLevel
              textureRegion:(MTLRegion)textureRegion {
    [self _copyLinearBytes:(void *)linearBytes
                    offset:linearOffset
               bytesPerRow:linearBytesPerRow
             bytesPerImage:linearBytesPerImage
             textureMemory:textureMemory
                     slice:textureSlice
                     level:textureLevel
                    region:textureRegion
                  toTexMem:YES];
}

- (void)copyFromTextureMemory:(const void *)textureMemory
                 textureSlice:(NSUInteger)textureSlice
                 textureLevel:(NSUInteger)textureLevel
                textureRegion:(MTLRegion)textureRegion
                toLinearBytes:(void *)linearBytes
                 linearOffset:(NSUInteger)linearOffset
            linearBytesPerRow:(NSUInteger)linearBytesPerRow
          linearBytesPerImage:(NSUInteger)linearBytesPerImage {
    [self _copyLinearBytes:linearBytes
                    offset:linearOffset
               bytesPerRow:linearBytesPerRow
             bytesPerImage:linearBytesPerImage
             textureMemory:(void *)textureMemory
                     slice:textureSlice
                     level:textureLevel
                    region:textureRegion
                  toTexMem:NO];
}

@end

/* --------------------------------------------------------------------------
 * M2ATexture (with IOSurfaceRef Import & Export)
 * -------------------------------------------------------------------------- */

@implementation M2ATexture
@dynamic device, label;

- (void)_setupTexHeapSlot:(struct m2a_plugin_device_state *)st {
    if (_bo && _hasHwLayout) {
        _hasCachedTexConst64 = [self _packHwViewConst64:_cachedTexConst64 storage:NO];
    }
    if (!st || !st->tex_heap || !_bo || !_hasHwLayout) {
        return;
    }
    if (m2a_desc_heap_alloc_slot(st->tex_heap, &_gpuResourceID) == M2A_OK &&
        _hasCachedTexConst64) {
        (void)m2a_desc_heap_write_slot(st->tex_heap, _gpuResourceID,
                                       _cachedTexConst64, sizeof(_cachedTexConst64));
    }
}

- (instancetype)initWithParentTexture:(M2ATexture *)parent
                          pixelFormat:(MTLPixelFormat)pixelFormat
                          textureType:(MTLTextureType)textureType
                               levels:(NSRange)levelRange
                               slices:(NSRange)sliceRange
                              swizzle:(MTLTextureSwizzleChannels)swizzle {
    self = [super initWithDevice:[parent device]];
    if (self) {
        _textureType = textureType;
        _pixelFormat = pixelFormat;
        _parentTexture = [parent retain];
        _parentRelativeLevel = parent->_parentRelativeLevel + levelRange.location;
        _parentRelativeSlice = parent->_parentRelativeSlice + sliceRange.location;
        NSUInteger maxAvailMips = (parent->_mipmapLevelCount > levelRange.location)
                                      ? (parent->_mipmapLevelCount - levelRange.location)
                                      : 1u;
        NSUInteger parentSlices = (NSUInteger)m2a_mtl_hw_array_layers(parent->_textureType,
                                                                      parent->_arrayLength);
        NSUInteger maxAvailSlices = (parentSlices > sliceRange.location)
                                        ? (parentSlices - sliceRange.location)
                                        : 1u;
        _mipmapLevelCount = (levelRange.length > 0u && levelRange.length <= maxAvailMips)
                                ? levelRange.length
                                : maxAvailMips;
        NSUInteger viewSlices = (sliceRange.length > 0u && sliceRange.length <= maxAvailSlices)
                                    ? sliceRange.length
                                    : maxAvailSlices;
        _arrayLength = m2a_mtl_tex_type_is_cube(textureType)
                           ? ((viewSlices >= 6u) ? (viewSlices / 6u) : 1u)
                           : viewSlices;
        _width = (parent->_width >> levelRange.location);
        if (_width == 0u) {
            _width = 1u;
        }
        _height = (parent->_height >> levelRange.location);
        if (_height == 0u) {
            _height = 1u;
        }
        _depth = (parent->_depth >> levelRange.location);
        if (_depth == 0u) {
            _depth = 1u;
        }
        _sampleCount = parent->_sampleCount;
        _usage = parent->_usage;
        _options = parent->_options;
        _framebufferOnly = parent->_framebufferOnly;
        _isDrawable = parent->_isDrawable;
        _allowGPUOptimizedContents = parent->_allowGPUOptimizedContents;
        _minLOD = parent->_minLOD;
        _swizzle = swizzle;

        _bo = parent->_bo ? m2a_bo_retain(parent->_bo) : NULL;
        _iosurface = parent->_iosurface ? (IOSurfaceRef)CFRetain(parent->_iosurface) : NULL;
        _iosurfacePlane = parent->_iosurfacePlane;
        _backingBuffer = [parent->_backingBuffer retain];
        _bufferOffset = parent->_bufferOffset;
        _bufferBytesPerRow = parent->_bufferBytesPerRow;
        _unalignedIosShadow = parent->_unalignedIosShadow;
        _unalignedIosPitch = parent->_unalignedIosPitch;
        _parentHeap = [parent->_parentHeap retain];
        _heapOffset = parent->_heapOffset;

        _hwFormat = m2a_a7xx_format_from_mtl(_pixelFormat);
        _hwLayout = parent->_hwLayout;
        _hwLayout.type = m2a_a7xx_tex_type_from_mtl(_textureType);
        _hasHwLayout = parent->_hasHwLayout;

        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        if (parent->_hasHwLayout &&
            parent->_hwFormat == M2A_FMT_D32_FLOAT_S8_UINT &&
            _hwFormat == M2A_FMT_S8_UINT) {
            const struct m2a_chip_info *chip =
                (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;
            struct a7xx_tex_desc sdesc;
            memset(&sdesc, 0, sizeof(sdesc));
            sdesc.format = M2A_FMT_S8_UINT;
            sdesc.type = parent->_hwLayout.type;
            sdesc.width = (uint32_t)_width;
            sdesc.height = (uint32_t)_height;
            sdesc.depth = (uint32_t)_depth;
            sdesc.mip_levels = 1u;
            sdesc.array_layers = m2a_mtl_hw_array_layers(_textureType, _arrayLength);
            sdesc.samples = (uint32_t)_sampleCount;
            sdesc.usage_flags = m2a_a7xx_tex_usage_from_mtl(_usage, NO, NO);
            if (a7xx_tex_layout_init(&_hwLayout, &sdesc, chip) == M2A_OK) {
                _bufferOffset += (NSUInteger)parent->_hwLayout.stencil_offset;
                _bufferBytesPerRow = (NSUInteger)_hwLayout.pitch0;
                _hasHwLayout = YES;
            }
        }
        [self _setupTexHeapSlot:st];
    }
    return self;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLTextureDescriptor *)descriptor
                     iosurface:(IOSurfaceRef)iosurface
                         plane:(NSUInteger)plane
                        buffer:(M2ABuffer *)buffer
                  bufferOffset:(NSUInteger)bufferOffset
             bufferBytesPerRow:(NSUInteger)bytesPerRow
                          heap:(id<MTLHeap>)heap
                    heapOffset:(NSUInteger)heapOffset {
    self = [super initWithDevice:device];
    if (self) {
        _textureType = descriptor ? descriptor.textureType : MTLTextureType2D;
        _pixelFormat = descriptor ? descriptor.pixelFormat : MTLPixelFormatBGRA8Unorm;
        _width = (descriptor && descriptor.width > 0u) ? descriptor.width : 1u;
        _height = (descriptor && descriptor.height > 0u) ? descriptor.height : 1u;
        _depth = (descriptor && descriptor.depth > 0u) ? descriptor.depth : 1u;
        _mipmapLevelCount = (descriptor && descriptor.mipmapLevelCount > 0u)
                                ? descriptor.mipmapLevelCount : 1u;
        _sampleCount = (descriptor && descriptor.sampleCount > 0u) ? descriptor.sampleCount : 1u;
        _arrayLength = (descriptor && descriptor.arrayLength > 0u) ? descriptor.arrayLength : 1u;
        _usage = descriptor ? descriptor.usage : MTLTextureUsageUnknown;
        _options = descriptor ? descriptor.resourceOptions : 0u;
        if (descriptor && descriptor.storageMode == MTLStorageModeMemoryless) {
            _options = (_options & ~MTLResourceStorageModeMask) |
                       ((MTLResourceOptions)MTLStorageModeMemoryless << MTLResourceStorageModeShift);
        }
        _allowGPUOptimizedContents = descriptor ? descriptor.allowGPUOptimizedContents : YES;
        if (descriptor) {
            _swizzle = descriptor.swizzle;
        }
        if (m2a_plugin_single_sample_enabled() && _sampleCount > 1u) {
            _sampleCount = 1u;
            if (_textureType == MTLTextureType2DMultisample) {
                _textureType = MTLTextureType2D;
            } else if (_textureType == MTLTextureType2DMultisampleArray) {
                _textureType = MTLTextureType2DArray;
            }
        }
        _iosurfacePlane = plane;
        size_t iosPlaneCount = iosurface ? IOSurfaceGetPlaneCount(iosurface) : 0u;
        if (iosurface && iosPlaneCount > 0u && plane >= iosPlaneCount) {
            [self release];
            return nil;
        }
        if (iosurface && (!descriptor || descriptor.width == 0u)) {
            size_t pw = (iosPlaneCount > 0u) ? IOSurfaceGetWidthOfPlane(iosurface, plane)
                                             : IOSurfaceGetWidth(iosurface);
            if (pw > 0u) {
                _width = pw;
            }
        }
        if (iosurface && (!descriptor || descriptor.height == 0u)) {
            size_t ph = (iosPlaneCount > 0u) ? IOSurfaceGetHeightOfPlane(iosurface, plane)
                                             : IOSurfaceGetHeight(iosurface);
            if (ph > 0u) {
                _height = ph;
            }
        }
        _backingBuffer = [buffer retain];
        _bufferOffset = bufferOffset;
        _bufferBytesPerRow = bytesPerRow;
        _parentHeap = [heap retain];
        _heapOffset = heapOffset;

        MTLStorageMode sm = [self storageMode];
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
        const struct m2a_chip_info *chip =
            (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;

        _hwFormat = m2a_a7xx_format_from_mtl(_pixelFormat);
        const struct a7xx_format_hw_info *fi = a7xx_get_format_info(_hwFormat);
        BOOL isDS = (fi && (fi->is_depth || fi->is_stencil));
        BOOL isCompressed = (fi && fi->is_compressed);
        struct a7xx_tex_desc td;
        memset(&td, 0, sizeof(td));
        td.format = _hwFormat;
        td.type = m2a_a7xx_tex_type_from_mtl(_textureType);
        td.width = (uint32_t)_width;
        td.height = (uint32_t)_height;
        td.depth = (uint32_t)_depth;
        td.mip_levels = (uint32_t)_mipmapLevelCount;
        td.array_layers = m2a_mtl_hw_array_layers(_textureType, _arrayLength);
        td.samples = (uint32_t)_sampleCount;
        BOOL allowSharedTiled = (sm == MTLStorageModeShared &&
                                 iosurface == NULL && buffer == nil &&
                                 _sampleCount <= 1u && !isDS && !isCompressed &&
                                 _allowGPUOptimizedContents &&
                                 _textureType == MTLTextureType2D && _depth == 1u &&
                                 ((_usage & MTLTextureUsageRenderTarget) != 0u ||
                                  (_width >= 256u && _height >= 256u &&
                                   (uint64_t)_width * (uint64_t)_height >= 262144ULL &&
                                   fi && fi->cpp >= 1u &&
                                   fi->rb_fmt != 0xffu && fi->tex_fmt != 0xffu &&
                                   (_usage & MTLTextureUsageShaderRead) != 0u &&
                                   (_usage & MTLTextureUsageShaderWrite) == 0u)) &&
                                 _width >= 16u && _height >= 4u);
        /* CPU-accessible Shared 1x non-RT color and compressed textures use linear layout for direct replaceRegion:/getBytes:. */
        BOOL isLinear = (iosurface != NULL || buffer != nil || isCompressed ||
                         (sm == MTLStorageModeShared && _sampleCount <= 1u && !isDS && !allowSharedTiled));
        td.usage_flags = m2a_a7xx_tex_usage_from_mtl(_usage, isLinear, _allowGPUOptimizedContents);
        if (bytesPerRow > 0u) {
            td.explicit_pitch = (uint32_t)bytesPerRow;
        } else if (iosurface) {
            size_t iosPitch = (iosPlaneCount > 0u)
                                  ? IOSurfaceGetBytesPerRowOfPlane(iosurface, plane)
                                  : IOSurfaceGetBytesPerRow(iosurface);
            if (iosPitch == 0u) {
                iosPitch = IOSurfaceGetBytesPerRow(iosurface);
            }
            if (iosPitch > 0u) {
                td.explicit_pitch = (uint32_t)iosPitch;
                if (_bufferBytesPerRow == 0u) {
                    _bufferBytesPerRow = (NSUInteger)iosPitch;
                }
            }
        }
        BOOL useUnalignedIosShadow = NO;
        BOOL isYuv2pShadow = (iosurface != NULL &&
                              m2a_mtl_fmt_is_yuv8_2p(_pixelFormat) &&
                              iosPlaneCount >= 2u &&
                              _mipmapLevelCount == 1u &&
                              _arrayLength == 1u &&
                              _depth == 1u &&
                              !isDS);
        uint32_t origPitch = td.explicit_pitch;
        if (iosurface != NULL &&
            (isYuv2pShadow ||
             (td.explicit_pitch != 0u && ((td.explicit_pitch & 63u) != 0u) &&
              _mipmapLevelCount == 1u && _arrayLength == 1u && _depth == 1u && !isDS))) {
            useUnalignedIosShadow = YES;
            if (origPitch == 0u) {
                origPitch = (uint32_t)_width;
            }
            uint64_t alignedPitch = isYuv2pShadow ? 0ULL : (((uint64_t)origPitch + 63ULL) & ~63ULL);
            uint64_t shadowCpp = isYuv2pShadow
                                     ? 4ULL
                                     : (uint64_t)((fi && fi->cpp > 0u) ? fi->cpp : 0u);
            if (shadowCpp > 0ULL) {
                uint64_t bw = (!isYuv2pShadow && fi) ? (uint64_t)a7xx_fmt_block_w(fi) : 1ULL;
                uint64_t blocksW = ((uint64_t)_width + bw - 1ULL) / bw;
                uint64_t minRow = (!isYuv2pShadow && fi && fi->is_compressed)
                                      ? (blocksW * shadowCpp)
                                      : ((((uint64_t)_width + 15ULL) & ~15ULL) * shadowCpp);
                uint64_t minPitch = (minRow + 63ULL) & ~63ULL;
                if (minPitch > alignedPitch) {
                    alignedPitch = minPitch;
                }
            }
            td.explicit_pitch = (uint32_t)alignedPitch;
            _bufferBytesPerRow = (NSUInteger)alignedPitch;
        }
        m2a_status_t lst = a7xx_tex_layout_init(&_hwLayout, &td, chip);
        if (lst != M2A_OK && td.explicit_pitch != 0u) {
            td.explicit_pitch = 0u;
            lst = a7xx_tex_layout_init(&_hwLayout, &td, chip);
        }
        if (lst == M2A_OK) {
            _hasHwLayout = YES;
        }

        m2a_status_t allocSt = M2A_OK;
        if (iosurface) {
            _iosurface = (IOSurfaceRef)CFRetain(iosurface);
            _isDrawable = YES;
            if (useUnalignedIosShadow && _hasHwLayout && st && st->core_dev) {
                _unalignedIosShadow = YES;
                _unalignedIosPitch = (NSUInteger)origPitch;
                _bufferOffset = 0u;
                uint64_t bh = (fi && fi->is_compressed) ? (uint64_t)a7xx_fmt_block_h(fi) : 1ULL;
                uint64_t rowsH = ((uint64_t)_height + bh - 1ULL) / bh;
                uint64_t ay = (fi && fi->is_compressed) ? rowsH : ((rowsH + 3ULL) & ~3ULL);
                uint64_t totalBytes = _hwLayout.total_size;
                uint64_t minLin = ay * (uint64_t)_hwLayout.pitch0;
                if (minLin > totalBytes) {
                    totalBytes = minLin;
                }
                if (_hwLayout.slices[0].size0 < minLin) {
                    _hwLayout.slices[0].size0 = (uint32_t)minLin;
                }
                if (_hwLayout.layer_size < totalBytes) {
                    _hwLayout.layer_size = totalBytes;
                }
                if (_hwLayout.total_size < totalBytes) {
                    _hwLayout.total_size = totalBytes;
                }
                if (totalBytes == 0ULL) {
                    totalBytes = 4096ULL;
                }
                uint32_t shadowPlaneKey = isYuv2pShadow
                                              ? (0x10000u | (uint32_t)_pixelFormat)
                                              : (uint32_t)plane;
                allocSt = m2a_plugin_acquire_unaligned_ios_shadow(device, iosurface,
                                                                  shadowPlaneKey,
                                                                  (uint32_t)_hwLayout.pitch0,
                                                                  totalBytes,
                                                                  &_unalignedIosEntry);
                if (allocSt == M2A_OK && _unalignedIosEntry && _unalignedIosEntry->bo) {
                    _bo = m2a_bo_retain(_unalignedIosEntry->bo);
                    [self syncFromUnalignedIOSurface];
                }
            } else if (st && st->core_dev) {
                uint32_t sid = IOSurfaceGetID(iosurface);
                size_t surfBytes = IOSurfaceGetAllocSize(iosurface);
                size_t planeBytes = 0u;
                size_t iosPitch = (iosPlaneCount > 0u)
                                      ? IOSurfaceGetBytesPerRowOfPlane(iosurface, plane)
                                      : IOSurfaceGetBytesPerRow(iosurface);
                if (iosPitch == 0u) {
                    iosPitch = IOSurfaceGetBytesPerRow(iosurface);
                }
                if (iosPitch > 0u) {
                    size_t blockRows = isCompressed
                                           ? (((size_t)_height + a7xx_fmt_block_h(fi) - 1u) / a7xx_fmt_block_h(fi))
                                           : (size_t)_height;
                    planeBytes = iosPitch * blockRows;
                } else if (_hasHwLayout) {
                    planeBytes = (size_t)_hwLayout.total_size;
                }
                if (plane > 0u && planeBytes > 0u && (surfBytes == 0u || planeBytes < surfBytes)) {
                    surfBytes = planeBytes;
                } else if (surfBytes == 0u) {
                    surfBytes = _hasHwLayout ? (size_t)_hwLayout.total_size
                                             : (_width * _height * m2a_bytes_per_pixel(_pixelFormat));
                }
                BOOL iosNeedsWrite = (_usage == MTLTextureUsageUnknown) ||
                                     ((_usage & (MTLTextureUsageRenderTarget |
                                                 MTLTextureUsageShaderWrite)) != 0u);
                if (IOSurfaceGetAllocSize(iosurface) > 0u) {
                    allocSt = m2a_plugin_import_iosurface_cached(device, iosurface,
                                                                 iosNeedsWrite, &_bo);
                    if (allocSt == M2A_OK && _bo && iosPlaneCount > 0u && plane > 0u) {
                        void *base0 = IOSurfaceGetBaseAddress(iosurface);
                        void *planeBase = IOSurfaceGetBaseAddressOfPlane(iosurface, plane);
                        if (!base0 || !planeBase) {
                            (void)IOSurfaceLock(iosurface, kIOSurfaceLockReadOnly, NULL);
                            base0 = IOSurfaceGetBaseAddress(iosurface);
                            planeBase = IOSurfaceGetBaseAddressOfPlane(iosurface, plane);
                            (void)IOSurfaceUnlock(iosurface, kIOSurfaceLockReadOnly, NULL);
                        }
                        if (base0 && planeBase && (uintptr_t)planeBase >= (uintptr_t)base0) {
                            _bufferOffset = (NSUInteger)((uintptr_t)planeBase - (uintptr_t)base0);
                        }
                    }
                } else {
                    uint32_t iosFlags = M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED;
                    allocSt = m2a_ios_import_iosurface(st->core_dev, sid, (void *)iosurface,
                                                       (uint32_t)plane, (uint64_t)surfBytes,
                                                       iosFlags, &_bo);
                    if ((allocSt != M2A_OK || !_bo) && !iosNeedsWrite) {
                        allocSt = m2a_ios_import_iosurface(st->core_dev, sid, (void *)iosurface,
                                                           (uint32_t)plane, (uint64_t)surfBytes,
                                                           M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                                           &_bo);
                    }
                    if (allocSt == M2A_OK && _bo) {
                        atomic_fetch_add_explicit(&st->iosurf_fallback_cnt, 1u, memory_order_relaxed);
                    }
                }
            }
#ifdef __APPLE__
            {
                const char *pn = getprogname();
                if (pn && strcmp(pn, "iconservicesagent") == 0 &&
                    atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire) &&
                    _width >= 48u && _width <= 128u) {
                    static atomic_uint s_icon_ios_post = 0u;
                    uint32_t idx = atomic_fetch_add_explicit(&s_icon_ios_post, 1u, memory_order_relaxed);
                    if (idx < 12u) {
                        char ilog[118];
                        snprintf(ilog, sizeof(ilog),
                                 "M2A_ICON_IOS#%u %ux%u f=%u iosP=%u gpuP=%u un=%u sid=%u",
                                 idx, (unsigned)_width, (unsigned)_height,
                                 (unsigned)_pixelFormat, (unsigned)origPitch,
                                 (unsigned)(_hasHwLayout ? _hwLayout.pitch0 : _bufferBytesPerRow),
                                 _unalignedIosShadow ? 1u : 0u,
                                 (unsigned)IOSurfaceGetID(iosurface));
                        m2a_plugin_send_log_note_async(_device, ilog);
                    }
                }
            }
#endif
        } else if (buffer && [buffer coreBO]) {
            _bo = m2a_bo_retain([buffer coreBO]);
        } else if (sm != MTLStorageModeMemoryless && st && st->core_dev) {
            /* Memoryless attachments keep _bo == NULL (0 B BO, forced GMEM). */
            if (_hasHwLayout && !isCompressed && _hwLayout.tile_mode == A7XX_TILE_LINEAR &&
                _hwLayout.mip_levels == 1u && _hwLayout.array_layers == 1u &&
                _hwLayout.depth0 == 1u && bytesPerRow == 0u &&
                ((_usage & MTLTextureUsageRenderTarget) != 0u || _usage == MTLTextureUsageUnknown)) {
                uint64_t ax = ((uint64_t)_width + 15ULL) & ~15ULL;
                uint64_t minRow = ax * (uint64_t)_hwLayout.cpp;
                uint64_t alignBytes = (uint64_t)(1u << _hwLayout.pitchalign);
                if (alignBytes < 64ULL) {
                    alignBytes = 64ULL;
                }
                uint64_t minPitch = (minRow + alignBytes - 1ULL) & ~(alignBytes - 1ULL);
                if (minPitch > (uint64_t)_hwLayout.pitch0) {
                    _hwLayout.pitch0 = (uint32_t)minPitch;
                    _hwLayout.slices[0].pitch = (uint32_t)minPitch;
                }
            }
            uint64_t totalBytes = _hasHwLayout ? _hwLayout.total_size : 0ULL;
            if (_hasHwLayout && !isCompressed && _hwLayout.tile_mode == A7XX_TILE_LINEAR &&
                _hwLayout.mip_levels == 1u && _hwLayout.array_layers == 1u &&
                _hwLayout.depth0 == 1u) {
                uint64_t bh = (fi && fi->is_compressed) ? (uint64_t)a7xx_fmt_block_h(fi) : 1ULL;
                uint64_t rowsH = ((uint64_t)_height + bh - 1ULL) / bh;
                uint64_t ay = (fi && fi->is_compressed) ? rowsH : ((rowsH + 3ULL) & ~3ULL);
                uint64_t minLin = ay * (uint64_t)_hwLayout.pitch0;
                if (minLin > totalBytes) {
                    totalBytes = minLin;
                }
                if (_hwLayout.slices[0].size0 < minLin) {
                    _hwLayout.slices[0].size0 = (uint32_t)minLin;
                }
                if (_hwLayout.layer_size < totalBytes) {
                    _hwLayout.layer_size = totalBytes;
                }
                if (_hwLayout.total_size < totalBytes) {
                    _hwLayout.total_size = totalBytes;
                }
            }
            if (totalBytes == 0u) {
                NSUInteger bpp = m2a_bytes_per_pixel(_pixelFormat);
                totalBytes = (uint64_t)_width * (uint64_t)_height *
                             (uint64_t)_depth * (uint64_t)_arrayLength * (uint64_t)bpp;
            }
            if (totalBytes == 0u) {
                totalBytes = 4096u;
            }
            uint32_t bflags = m2a_bo_flags_from_mtl_options(_options);
            allocSt = m2a_bo_alloc(st->core_dev, totalBytes, bflags, YES, &_bo);
        }
        if (sm != MTLStorageModeMemoryless && st && st->core_dev && !_bo) {
            struct m2a_bo_pool_stats ps;
            memset(&ps, 0, sizeof(ps));
            m2a_bo_pool_get_stats(st->core_dev, &ps);
            char oomKey[48];
            char oomLine[192];
            snprintf(oomKey, sizeof(oomKey), "tex:%lux%lu:%d",
                     (unsigned long)_width, (unsigned long)_height, iosurface ? 1 : 0);
            snprintf(oomLine, sizeof(oomLine),
                     "M2A_OOM pid=%d kind=tex w=%lu h=%lu surf=%d st=%d pool=%u/%lluMB",
                     (int)getpid(), (unsigned long)_width, (unsigned long)_height,
                     iosurface ? 1 : 0, (int)allocSt, (unsigned)ps.pooled_count,
                     (unsigned long long)(ps.pooled_bytes >> 20));
            m2a_plugin_diag_note(device, "OOM", "M2ATexture", oomKey, oomLine);
            [self release];
            return nil;
        }

        if (isCompressed) {
            uint32_t acnt = atomic_fetch_add_explicit(&g_m2a_astc_tex_cnt, 1u, memory_order_relaxed) + 1u;
            char astcKey[64];
            char astcLine[192];
            snprintf(astcKey, sizeof(astcKey), "astc:%u:%lux%lu:%d:%d",
                     (unsigned)_hwFormat, (unsigned long)_width, (unsigned long)_height,
                     iosurface ? 1 : 0, buffer ? 1 : 0);
            snprintf(astcLine, sizeof(astcLine),
                     "M2A_ASTC_TEX pid=%d fmt=%u mtl=%lu sz=%ux%u p=%u surf=%d buf=%d cnt=%u",
                     (int)getpid(), (unsigned)_hwFormat, (unsigned long)_pixelFormat,
                     (unsigned)_width, (unsigned)_height,
                     (unsigned)(_hasHwLayout ? _hwLayout.pitch0 : 0u),
                     iosurface ? 1 : 0, buffer ? 1 : 0, (unsigned)acnt);
            m2a_plugin_diag_note(device, "ASTC", astcKey, astcKey, astcLine);
        }
        [self _setupTexHeapSlot:st];
    }
    return self;
}

- (void)dealloc {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    if (_gpuResourceID != 0u && st && st->tex_heap && st->core_dev) {
        uint64_t ep = m2a_device_next_epoch(st->core_dev);
        (void)m2a_desc_heap_free_slot_at_epoch(st->tex_heap, _gpuResourceID, ep);
        _gpuResourceID = 0u;
    }
    if (_bo) {
        m2a_bo_release(_bo);
        _bo = NULL;
    }
    if (_unalignedIosEntry) {
        m2a_plugin_release_unaligned_ios_shadow(_device, _unalignedIosEntry);
        _unalignedIosEntry = NULL;
    }
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = NULL;
    }
    [_backingBuffer release];
    _backingBuffer = nil;
    [_parentTexture release];
    _parentTexture = nil;
    [_parentHeap release];
    _parentHeap = nil;
    [super dealloc];
}

- (struct m2a_bo *)coreBO { return _bo; }
- (M2ATexture *)unalignedIOSurfaceRoot {
    M2ATexture *cur = self;
    while (cur->_parentTexture && [cur->_parentTexture isKindOfClass:[M2ATexture class]]) {
        cur = (M2ATexture *)cur->_parentTexture;
    }
    return cur->_unalignedIosShadow ? cur : nil;
}

- (void)incUnalignedIOSurfacePendingWrite {
    if (!_unalignedIosEntry) {
        return;
    }
    pthread_mutex_lock(&_unalignedIosEntry->io_lock);
    _unalignedIosEntry->pending_gpu_writes++;
    pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
}

- (void)decUnalignedIOSurfacePendingWrite {
    if (!_unalignedIosEntry) {
        return;
    }
    pthread_mutex_lock(&_unalignedIosEntry->io_lock);
    if (_unalignedIosEntry->pending_gpu_writes > 0u) {
        _unalignedIosEntry->pending_gpu_writes--;
    }
    pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
}

- (void)syncFromUnalignedIOSurface {
    if (!_unalignedIosShadow || !_iosurface || !_bo || !_unalignedIosEntry ||
        _unalignedIosPitch == 0u || _height == 0u) {
        return;
    }
    pthread_mutex_lock(&_unalignedIosEntry->io_lock);
    if (_unalignedIosEntry->pending_gpu_writes > 0u) {
        pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
        return;
    }
    uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(_iosurface);
    if (_unalignedIosEntry->seed_valid && curSeed == _unalignedIosEntry->synced_seed) {
        pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
        return;
    }
    uint8_t *gpuBase = (uint8_t *)m2a_bo_cpu_map(_bo);
    if (!gpuBase) {
        pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
        return;
    }
    uint64_t gpuPitch = _hasHwLayout ? (uint64_t)_hwLayout.pitch0 : (uint64_t)_bufferBytesPerRow;
    uint64_t iosPitch = (uint64_t)_unalignedIosPitch;
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(_hwFormat);
    uint64_t bpp = (uint64_t)((fi && fi->cpp > 0u) ? fi->cpp : m2a_bytes_per_pixel(_pixelFormat));
    uint64_t bw = (fi && fi->is_compressed) ? (uint64_t)a7xx_fmt_block_w(fi) : 1ULL;
    uint64_t bh = (fi && fi->is_compressed) ? (uint64_t)a7xx_fmt_block_h(fi) : 1ULL;
    uint64_t rowUnits = ((uint64_t)_width + bw - 1ULL) / bw;
    uint64_t rows = ((uint64_t)_height + bh - 1ULL) / bh;
    uint64_t rowCopy = rowUnits * bpp;
    if (rowCopy > iosPitch) {
        rowCopy = iosPitch;
    }
    if (rowCopy > gpuPitch) {
        rowCopy = gpuPitch;
    }
    uint64_t boLimit = _bo->alloc_size > 0ULL ? _bo->alloc_size : _bo->logical_size;
    size_t planeCnt = IOSurfaceGetPlaneCount(_iosurface);
    size_t surfBytes = IOSurfaceGetAllocSize(_iosurface);
    if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
        pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
        return;
    }
    if (m2a_mtl_fmt_is_yuv8_2p(_pixelFormat) && planeCnt >= 2u) {
        const uint8_t *yBase = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, 0u);
        const uint8_t *uvBase = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, 1u);
        size_t yPitch = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0u);
        size_t uvPitch = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1u);
        size_t w0 = IOSurfaceGetWidthOfPlane(_iosurface, 0u);
        size_t h0 = IOSurfaceGetHeightOfPlane(_iosurface, 0u);
        size_t w1 = IOSurfaceGetWidthOfPlane(_iosurface, 1u);
        size_t h1 = IOSurfaceGetHeightOfPlane(_iosurface, 1u);
        uint32_t sx = (w1 > 0u && w1 < w0) ? 1u : 0u;
        uint32_t sy = (h1 > 0u && h1 < h0) ? 1u : 0u;
        uint32_t fcc = IOSurfaceGetPixelFormat(_iosurface);
        if (yBase && uvBase && yPitch > 0u && uvPitch >= 2u && gpuPitch >= (uint64_t)_width * 4ULL) {
            if (m2a_mtl_fmt_is_yuv8_2p_raw(_pixelFormat)) {
                for (uint64_t y = 0ULL; y < (uint64_t)_height; y++) {
                    uint64_t gpuOff = y * gpuPitch;
                    if (gpuOff + (uint64_t)_width * 4ULL > boLimit || y >= h0) {
                        break;
                    }
                    uint64_t y1 = y >> sy;
                    if (y1 >= h1) {
                        break;
                    }
                    const uint8_t *yRow = yBase + y * yPitch;
                    const uint8_t *uvRow = uvBase + y1 * uvPitch;
                    uint8_t *dst = gpuBase + gpuOff;
                    for (uint64_t x = 0ULL; x < (uint64_t)_width; x++) {
                        uint64_t x1 = (x >> sx) * 2ULL;
                        if (x >= yPitch || x1 + 1ULL >= uvPitch) {
                            break;
                        }
                        dst[4ULL * x + 0ULL] = uvRow[x1 + 0ULL];
                        dst[4ULL * x + 1ULL] = yRow[x];
                        dst[4ULL * x + 2ULL] = uvRow[x1 + 1ULL];
                        dst[4ULL * x + 3ULL] = 255u;
                    }
                }
            } else {
                BOOL isFull = (fcc == 0x34323066u || fcc == 0x34323266u || fcc == 0x34343466u);
                int32_t matrix = 601;
                CFTypeRef matRef = IOSurfaceCopyValue(_iosurface, CFSTR("IOSurfaceYCbCrMatrix"));
                if (matRef) {
                    if (CFEqual(matRef, CFSTR("ITU_R_709_2"))) {
                        matrix = 709;
                    } else if (CFEqual(matRef, CFSTR("ITU_R_2020"))) {
                        matrix = 2020;
                    }
                    CFRelease(matRef);
                }
                int32_t yOff = isFull ? 0 : 16;
                int32_t yMul = isFull ? 1024 : 1192;
                int32_t rCr = 1634, gCb = -401, gCr = -833, bCb = 2066;
                if (isFull) {
                    if (matrix == 709) {
                        rCr = 1613; gCb = -192; gCr = -479; bCb = 1900;
                    } else if (matrix == 2020) {
                        rCr = 1510; gCb = -169; gCr = -585; bCb = 1926;
                    } else {
                        rCr = 1436; gCb = -352; gCr = -731; bCb = 1815;
                    }
                } else {
                    if (matrix == 709) {
                        rCr = 1836; gCb = -218; gCr = -546; bCb = 2163;
                    } else if (matrix == 2020) {
                        rCr = 1720; gCb = -192; gCr = -666; bCb = 2193;
                    } else {
                        rCr = 1634; gCb = -401; gCr = -833; bCb = 2066;
                    }
                }
                for (uint64_t y = 0ULL; y < (uint64_t)_height; y++) {
                    uint64_t gpuOff = y * gpuPitch;
                    if (gpuOff + (uint64_t)_width * 4ULL > boLimit || y >= h0) {
                        break;
                    }
                    uint64_t y1 = y >> sy;
                    if (y1 >= h1) {
                        break;
                    }
                    const uint8_t *yRow = yBase + y * yPitch;
                    const uint8_t *uvRow = uvBase + y1 * uvPitch;
                    uint8_t *dst = gpuBase + gpuOff;
                    for (uint64_t x = 0ULL; x < (uint64_t)_width; x++) {
                        uint64_t x1 = (x >> sx) * 2ULL;
                        if (x >= yPitch || x1 + 1ULL >= uvPitch) {
                            break;
                        }
                        int32_t Y = ((int32_t)yRow[x] - yOff) * yMul;
                        int32_t Cb = (int32_t)uvRow[x1 + 0ULL] - 128;
                        int32_t Cr = (int32_t)uvRow[x1 + 1ULL] - 128;
                        dst[4ULL * x + 2ULL] = m2a_clamp_u8((Y + rCr * Cr + 512) >> 10);
                        dst[4ULL * x + 1ULL] = m2a_clamp_u8((Y + gCb * Cb + gCr * Cr + 512) >> 10);
                        dst[4ULL * x + 0ULL] = m2a_clamp_u8((Y + bCb * Cb + 512) >> 10);
                        dst[4ULL * x + 3ULL] = 255u;
                    }
                }
            }
        }
    } else {
        const uint8_t *src = (const uint8_t *)((planeCnt > 0u)
                                                  ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane)
                                                  : IOSurfaceGetBaseAddress(_iosurface));
        if (src != NULL && gpuPitch > 0ULL && rowCopy > 0ULL) {
            for (uint64_t y = 0ULL; y < rows; y++) {
                uint64_t gpuOff = y * gpuPitch;
                uint64_t iosOff = y * iosPitch;
                if (gpuOff + rowCopy > boLimit) {
                    break;
                }
                if (planeCnt == 0u && surfBytes > 0u && iosOff + rowCopy > (uint64_t)surfBytes) {
                    break;
                }
                memcpy(gpuBase + gpuOff, src + iosOff, (size_t)rowCopy);
            }
        }
    }
    (void)IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
    if (boLimit > 0ULL) {
        m2a_bo_sync_cache(_bo, 0ULL, boLimit, M2A_CACHE_CLEAN);
    }
    _unalignedIosEntry->synced_seed = curSeed;
    _unalignedIosEntry->seed_valid = true;
    pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
}

- (void)syncToUnalignedIOSurface {
    if (!_unalignedIosShadow || !_iosurface || !_bo || !_unalignedIosEntry ||
        _unalignedIosPitch == 0u || _height == 0u) {
        return;
    }
    pthread_mutex_lock(&_unalignedIosEntry->io_lock);
    uint8_t *gpuBase = (uint8_t *)m2a_bo_cpu_map(_bo);
    if (!gpuBase) {
        pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
        return;
    }
    uint64_t boLimit = _bo->alloc_size > 0ULL ? _bo->alloc_size : _bo->logical_size;
    if (boLimit > 0ULL) {
        m2a_bo_sync_cache(_bo, 0ULL, boLimit, M2A_CACHE_INVALIDATE);
    }
    uint64_t gpuPitch = _hasHwLayout ? (uint64_t)_hwLayout.pitch0 : (uint64_t)_bufferBytesPerRow;
    uint64_t iosPitch = (uint64_t)_unalignedIosPitch;
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(_hwFormat);
    uint64_t bpp = (uint64_t)((fi && fi->cpp > 0u) ? fi->cpp : m2a_bytes_per_pixel(_pixelFormat));
    uint64_t bw = (fi && fi->is_compressed) ? (uint64_t)a7xx_fmt_block_w(fi) : 1ULL;
    uint64_t bh = (fi && fi->is_compressed) ? (uint64_t)a7xx_fmt_block_h(fi) : 1ULL;
    uint64_t rowUnits = ((uint64_t)_width + bw - 1ULL) / bw;
    uint64_t rows = ((uint64_t)_height + bh - 1ULL) / bh;
    uint64_t rowCopy = rowUnits * bpp;
    if (rowCopy > iosPitch) {
        rowCopy = iosPitch;
    }
    if (rowCopy > gpuPitch) {
        rowCopy = gpuPitch;
    }
    size_t planeCnt = IOSurfaceGetPlaneCount(_iosurface);
    size_t surfBytes = IOSurfaceGetAllocSize(_iosurface);
    if (IOSurfaceLock(_iosurface, 0u, NULL) != kIOReturnSuccess) {
        pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
        return;
    }
    if (m2a_mtl_fmt_is_yuv8_2p_raw(_pixelFormat) && planeCnt >= 2u) {
        uint8_t *yBase = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, 0u);
        uint8_t *uvBase = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, 1u);
        size_t yPitch = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0u);
        size_t uvPitch = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1u);
        size_t w0 = IOSurfaceGetWidthOfPlane(_iosurface, 0u);
        size_t h0 = IOSurfaceGetHeightOfPlane(_iosurface, 0u);
        size_t w1 = IOSurfaceGetWidthOfPlane(_iosurface, 1u);
        size_t h1 = IOSurfaceGetHeightOfPlane(_iosurface, 1u);
        uint32_t sx = (w1 > 0u && w1 < w0) ? 1u : 0u;
        uint32_t sy = (h1 > 0u && h1 < h0) ? 1u : 0u;
        if (yBase && uvBase && yPitch > 0u && uvPitch >= 2u && gpuPitch >= (uint64_t)_width * 4ULL) {
            for (uint64_t y = 0ULL; y < (uint64_t)_height; y++) {
                uint64_t gpuOff = y * gpuPitch;
                if (gpuOff + (uint64_t)_width * 4ULL > boLimit || y >= h0) {
                    break;
                }
                const uint8_t *srcRow = gpuBase + gpuOff;
                uint8_t *yRow = yBase + y * yPitch;
                BOOL writeUV = (((y & ((1ULL << sy) - 1ULL)) == 0ULL) && ((y >> sy) < h1));
                uint8_t *uvRow = writeUV ? (uvBase + (y >> sy) * uvPitch) : NULL;
                for (uint64_t x = 0ULL; x < (uint64_t)_width; x++) {
                    if (x < yPitch) {
                        yRow[x] = srcRow[4ULL * x + 1ULL];
                    }
                    if (uvRow && ((x & ((1ULL << sx) - 1ULL)) == 0ULL)) {
                        uint64_t x1 = (x >> sx) * 2ULL;
                        if (x1 + 1ULL < uvPitch) {
                            uvRow[x1 + 0ULL] = srcRow[4ULL * x + 0ULL];
                            uvRow[x1 + 1ULL] = srcRow[4ULL * x + 2ULL];
                        }
                    }
                }
            }
        }
    } else if (!m2a_mtl_fmt_is_yuv8_2p_rgb(_pixelFormat)) {
        uint8_t *dst = (uint8_t *)((planeCnt > 0u)
                                      ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane)
                                      : IOSurfaceGetBaseAddress(_iosurface));
#ifdef __APPLE__
        {
            const char *pn = getprogname();
            if (pn && strcmp(pn, "iconservicesagent") == 0) {
                static atomic_uint s_icon_unalign_logs = 0u;
                uint32_t uIdx = atomic_fetch_add_explicit(&s_icon_unalign_logs, 1u, memory_order_relaxed);
                if (uIdx < 4u) {
                    uint32_t nz = 0u, tot = 0u, px0 = 0u;
                    for (uint64_t y = 0ULL; y < rows; y++) {
                        uint64_t gpuOff = y * gpuPitch;
                        if (gpuOff + rowCopy > boLimit) {
                            break;
                        }
                        uint32_t rowPx = (uint32_t)(rowCopy / 4ULL);
                        const uint32_t *rp = (const uint32_t *)(gpuBase + gpuOff);
                        for (uint32_t x = 0u; x < rowPx; x++) {
                            uint32_t v = rp[x];
                            tot++;
                            if (v != 0u) {
                                if (px0 == 0u) {
                                    px0 = v;
                                }
                                nz++;
                            }
                        }
                    }
                    char ulog[118];
                    snprintf(ulog, sizeof(ulog),
                             "M2A_ICON_UNALIGN#%u %ux%u iosP=%llu gpuP=%llu f=%u nz=%u/%u px0=0x%x",
                             uIdx, (unsigned)_width, (unsigned)_height,
                             (unsigned long long)iosPitch, (unsigned long long)gpuPitch,
                             (unsigned)_pixelFormat, nz, tot, px0);
                    m2a_plugin_send_log_note_async(_device, ulog);
                }
            }
        }
#endif
        if (dst != NULL && gpuPitch > 0ULL && rowCopy > 0ULL) {
            for (uint64_t y = 0ULL; y < rows; y++) {
                uint64_t gpuOff = y * gpuPitch;
                uint64_t iosOff = y * iosPitch;
                if (gpuOff + rowCopy > boLimit) {
                    break;
                }
                if (planeCnt == 0u && surfBytes > 0u && iosOff + rowCopy > (uint64_t)surfBytes) {
                    break;
                }
                memcpy(dst + iosOff, gpuBase + gpuOff, (size_t)rowCopy);
            }
        }
    }
    (void)IOSurfaceUnlock(_iosurface, 0u, NULL);
    _unalignedIosEntry->synced_seed = (uint32_t)IOSurfaceGetSeed(_iosurface);
    _unalignedIosEntry->seed_valid = true;
    pthread_mutex_unlock(&_unalignedIosEntry->io_lock);
}

- (void)rebindBackingBufferBO:(struct m2a_bo *)newBO cmdBuf:(struct m2a_cmdbuf *)coreCB {
    if (!newBO || _bo == newBO) {
        return;
    }
    if (coreCB && _bo) {
        (void)m2a_cmdbuf_attach_bo(coreCB, _bo);
    }
    if (_bo) {
        m2a_bo_release(_bo);
    }
    _bo = m2a_bo_retain(newBO);
    if (_hasHwLayout) {
        _hasCachedTexConst64 = [self _packHwViewConst64:_cachedTexConst64 storage:NO];
        if (_hasCachedTexConst64 && _gpuResourceID != 0u) {
            struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
            if (st && st->tex_heap) {
                (void)m2a_desc_heap_write_slot(st->tex_heap, _gpuResourceID,
                                               _cachedTexConst64, sizeof(_cachedTexConst64));
            }
        }
    }
}
- (const struct a7xx_tex_layout *)hwLayout { return _hasHwLayout ? &_hwLayout : NULL; }
- (enum a7xx_pixel_format)hwPixelFormat { return _hwFormat; }
- (BOOL)_packHwViewConst64:(uint32_t *)outDwords16 storage:(BOOL)isStorage {
    if (!outDwords16 || !_bo || !_hasHwLayout) {
        return NO;
    }
    struct a7xx_tex_view_desc view;
    memset(&view, 0, sizeof(view));
    view.layout = &_hwLayout;
    view.base_iova = _bo->iova + _bufferOffset;
    view.format_override = _hwFormat;
    view.base_mip = (uint32_t)_parentRelativeLevel;
    view.mip_count = (uint32_t)_mipmapLevelCount;
    view.base_layer = (uint32_t)_parentRelativeSlice;
    view.layer_count = m2a_mtl_hw_array_layers(_textureType, _arrayLength);
    m2a_fill_view_swizzle(_swizzle, view.swiz);
    m2a_status_t st = isStorage ? a7xx_pack_storage_const64(outDwords16, &view)
                                : a7xx_pack_tex_const64(outDwords16, &view);
    return st == M2A_OK ? YES : NO;
}
- (BOOL)packHwTexConst64:(uint32_t *)outDwords16 {
    if (outDwords16 && _hasCachedTexConst64) {
        memcpy(outDwords16, _cachedTexConst64, sizeof(_cachedTexConst64));
        return YES;
    }
    return [self _packHwViewConst64:outDwords16 storage:NO];
}
- (BOOL)packHwStorageConst64:(uint32_t *)outDwords16 {
    return [self _packHwViewConst64:outDwords16 storage:YES];
}
- (MTLTextureType)textureType { return _textureType; }
- (MTLPixelFormat)pixelFormat { return _pixelFormat; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth; }
- (NSUInteger)mipmapLevelCount { return _mipmapLevelCount; }
- (NSUInteger)sampleCount { return _sampleCount; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (MTLTextureUsage)usage { return _usage; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode {
    return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
}
- (MTLCPUCacheMode)cpuCacheMode {
    return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift);
}
- (MTLHazardTrackingMode)hazardTrackingMode {
    return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >>
                                   MTLResourceHazardTrackingModeShift);
}
- (NSUInteger)allocatedSize { return _bo ? (NSUInteger)_bo->alloc_size : 0u; }
- (NSUInteger)resourceSize { return [self allocatedSize]; }
- (NSUInteger)protectionOptions { return 0u; }
- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _iosurfacePlane; }
- (id<MTLBuffer>)buffer { return _backingBuffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bufferBytesPerRow; }
- (id<MTLTexture>)parentTexture { return _parentTexture; }
- (NSUInteger)parentRelativeLevel { return _parentRelativeLevel; }
- (NSUInteger)parentRelativeSlice { return _parentRelativeSlice; }
- (id<MTLHeap>)heap { return _parentHeap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (id<MTLResource>)rootResource { return _parentTexture ? (id<MTLResource>)_parentTexture : self; }
- (BOOL)isFramebufferOnly { return _framebufferOnly; }
- (BOOL)isDrawable { return _isDrawable; }
- (BOOL)allowGPUOptimizedContents { return _allowGPUOptimizedContents; }
- (BOOL)isShareable { return (_iosurface != NULL); }
- (NSUInteger)firstMipmapInTail { return 0u; }
- (NSUInteger)tailSizeInBytes { return 0u; }
- (BOOL)isSparse { return NO; }
- (MTLTextureSparseTier)sparseTextureTier { return MTLTextureSparseTierNone; }
- (float)minLOD { return _minLOD; }
- (void)setMinLOD:(float)minLODVal { _minLOD = minLODVal; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (NSUInteger)rotation { return 0u; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (void)waitUntilComplete {}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    (void)state;
    return MTLPurgeableStateNonVolatile;
}
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token {
    (void)task_id_token;
    return 0;
}
- (MTLSharedTextureHandle *)newSharedTextureHandle {
    return nil;
}
- (id<MTLTexture>)m2aNewTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                       textureType:(MTLTextureType)textureType
                                            levels:(NSRange)levelRange
                                            slices:(NSRange)sliceRange
                                           swizzle:(MTLTextureSwizzleChannels)swizzle
                                        hasSwizzle:(BOOL)hasSwizzle {
    return [[M2ATexture alloc] initWithParentTexture:self
                                         pixelFormat:pixelFormat
                                         textureType:textureType
                                              levels:levelRange
                                              slices:sliceRange
                                             swizzle:hasSwizzle ? swizzle : _swizzle];
}

- (id<MTLTexture>)newTextureViewWithDescriptor:(MTLTextureViewDescriptor *)descriptor {
    if (!descriptor) {
        return [self newTextureViewWithPixelFormat:_pixelFormat];
    }
    return [self m2aNewTextureViewWithPixelFormat:descriptor.pixelFormat
                                      textureType:descriptor.textureType
                                           levels:descriptor.levelRange
                                           slices:descriptor.sliceRange
                                          swizzle:descriptor.swizzle
                                       hasSwizzle:YES];
}
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLResourceID)gpuResourceID {
    if (_backingBuffer && [_backingBuffer isMirrored]) {
        [_backingBuffer pinMirroredBO];
    }
    MTLResourceID rid = { _gpuResourceID };
    return rid;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    return [self m2aNewTextureViewWithPixelFormat:pixelFormat
                                      textureType:_textureType
                                           levels:NSMakeRange(0u, _mipmapLevelCount)
                                           slices:NSMakeRange(0u, (NSUInteger)m2a_mtl_hw_array_layers(_textureType, _arrayLength))
                                          swizzle:_swizzle
                                       hasSwizzle:NO];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange {
    return [self m2aNewTextureViewWithPixelFormat:pixelFormat
                                      textureType:textureType
                                           levels:levelRange
                                           slices:sliceRange
                                          swizzle:_swizzle
                                       hasSwizzle:NO];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    return [self m2aNewTextureViewWithPixelFormat:pixelFormat
                                      textureType:textureType
                                           levels:levelRange
                                           slices:sliceRange
                                          swizzle:swizzle
                                       hasSwizzle:YES];
}

- (void)_transferRegion:(MTLRegion)region
                  level:(NSUInteger)level
                  slice:(NSUInteger)slice
                 cpuPtr:(void *)cpuPtr
            bytesPerRow:(NSUInteger)bytesPerRow
          bytesPerImage:(NSUInteger)bytesPerImage
             writeToGpu:(BOOL)writeToGpu {
    if (!_bo || !cpuPtr || region.size.width == 0u || region.size.height == 0u) {
        return;
    }

    uint32_t effLevel = (uint32_t)(level + _parentRelativeLevel);
    uint32_t effSlice = (uint32_t)(slice + _parentRelativeSlice);
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(_hwFormat);
    uint32_t bw = a7xx_fmt_block_w(fi);
    uint32_t bh = a7xx_fmt_block_h(fi);
    uint64_t ox = (uint64_t)region.origin.x / (uint64_t)bw;
    uint64_t oy = (uint64_t)region.origin.y / (uint64_t)bh;
    uint64_t blocksW = ((uint64_t)region.size.width + (uint64_t)bw - 1ULL) / (uint64_t)bw;
    uint64_t blocksH = ((uint64_t)region.size.height + (uint64_t)bh - 1ULL) / (uint64_t)bh;
    uint64_t bpp = (uint64_t)((fi && fi->cpp > 0u) ? fi->cpp : m2a_bytes_per_pixel(_pixelFormat));
    uint64_t rowBytes = blocksW * bpp;
    uint64_t cpuRowStride = (bytesPerRow > 0u) ? (uint64_t)bytesPerRow : rowBytes;
    uint64_t cpuImgStride = (bytesPerImage > 0u) ? (uint64_t)bytesPerImage
                                                 : (blocksH * cpuRowStride);

    if (_hasHwLayout && a7xx_tex_mip_tile_mode(&_hwLayout, effLevel) != A7XX_TILE_LINEAR) {
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        if (st && st->core_dev && bpp > 0ULL && rowBytes > 0ULL) {
            const struct m2a_chip_info *chip = m2a_device_chip_info(st->core_dev);
            uint64_t stagePitch = (rowBytes + 63ULL) & ~63ULL;
            if (blocksH <= UINT64_MAX / stagePitch) {
                uint64_t stageBytes = blocksH * stagePitch;
                const bool profBrk = (writeToGpu && m2a_plugin_bb_prof_enabled() && m2a_plugin_is_backboardd());
                uint64_t ts0 = 0ULL, tsAlloc = 0ULL, tsCopy = 0ULL, tsSync = 0ULL, tsBlit = 0ULL;
                if (profBrk) {
                    struct timespec tsb;
                    clock_gettime(CLOCK_MONOTONIC, &tsb);
                    ts0 = (uint64_t)tsb.tv_sec * 1000000000ULL + (uint64_t)tsb.tv_nsec;
                }
                struct m2a_bo *stageBO = NULL;
                if (m2a_bo_alloc(st->core_dev, stageBytes,
                                 M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                 true, &stageBO) == M2A_OK && stageBO) {
                    uint8_t *stagePtr = (uint8_t *)m2a_bo_cpu_map(stageBO);
                    if (profBrk) {
                        struct timespec tsb;
                        clock_gettime(CLOCK_MONOTONIC, &tsb);
                        tsAlloc = (uint64_t)tsb.tv_sec * 1000000000ULL + (uint64_t)tsb.tv_nsec;
                    }
                    if (stagePtr) {
                        if (writeToGpu) {
                            const uint8_t *cpuZ = (const uint8_t *)cpuPtr;
                            uint64_t regH = (uint64_t)region.size.height;
                            bool contiguous = (regH == blocksH &&
                                               rowBytes == cpuRowStride && rowBytes == stagePitch);
#ifdef __APPLE__
                            if (stageBytes >= (1ULL << 20) && regH >= 256ULL) {
                                const uint64_t kSlices = 4ULL;
                                dispatch_apply((size_t)kSlices,
                                               dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0),
                                               ^(size_t sliceIdx) {
                                    uint64_t y0 = (regH * (uint64_t)sliceIdx) / kSlices;
                                    uint64_t y1 = (regH * ((uint64_t)sliceIdx + 1ULL)) / kSlices;
                                    if (y1 <= y0) return;
                                    if (contiguous) {
                                        memcpy(stagePtr + y0 * rowBytes,
                                               cpuZ + y0 * rowBytes,
                                               (size_t)((y1 - y0) * rowBytes));
                                    } else {
                                        for (uint64_t y = y0; y < y1; y++) {
                                            memcpy(stagePtr + y * stagePitch,
                                                   cpuZ + y * cpuRowStride,
                                                   (size_t)rowBytes);
                                        }
                                    }
                                });
                            } else
#endif
                            if (contiguous) {
                                memcpy(stagePtr, cpuZ, (size_t)(regH * rowBytes));
                            } else {
                                for (uint64_t y = 0ULL; y < regH; y++) {
                                    memcpy(stagePtr + y * stagePitch, cpuZ + y * cpuRowStride,
                                           (size_t)rowBytes);
                                }
                            }
                            if (profBrk) {
                                struct timespec tsb;
                                clock_gettime(CLOCK_MONOTONIC, &tsb);
                                tsCopy = (uint64_t)tsb.tv_sec * 1000000000ULL + (uint64_t)tsb.tv_nsec;
                            }
                            m2a_bo_sync_cache(stageBO, 0ULL, stageBytes, M2A_CACHE_CLEAN);
                            if (profBrk) {
                                struct timespec tsb;
                                clock_gettime(CLOCK_MONOTONIC, &tsb);
                                tsSync = (uint64_t)tsb.tv_sec * 1000000000ULL + (uint64_t)tsb.tv_nsec;
                            }
                        }
                        enum a7xx_pixel_format copyFmt = _hwFormat;
                        if (copyFmt == M2A_FMT_RGBA8_SRGB) {
                            copyFmt = M2A_FMT_RGBA8_UNORM;
                        } else if (copyFmt == M2A_FMT_BGRA8_SRGB) {
                            copyFmt = M2A_FMT_BGRA8_UNORM;
                        }
                        bool blitDone = false;
                        pthread_mutex_lock(&st->blit_lock);
                        if (!st->blit_queue) {
                            (void)m2a_queue_create(st->core_dev, 0u, &st->blit_queue);
                        }
                        if (st->blit_queue) {
                            struct m2a_cmdbuf *cb = NULL;
                            if (m2a_cmdbuf_begin(st->blit_queue, &cb) == M2A_OK && cb) {
                                if (!st->blit_init_hw_emitted && chip) {
                                    struct m2a_bo *initBo = NULL;
                                    if (m2a_bo_alloc(st->core_dev, 4096ULL,
                                                     M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                                                     true, &initBo) == M2A_OK && initBo) {
                                        struct m2a_cs initCs;
                                        if (m2a_cs_init(&initCs, initBo) == M2A_OK) {
                                            m2a_hw_ops_for_chip(chip)->emit_init_hw(&initCs, chip);
                                            uint32_t dw = m2a_cs_dwords(&initCs);
                                            if (dw > 0u) {
                                                m2a_bo_sync_cache(initBo, 0ULL,
                                                                  (uint64_t)dw * 4ULL,
                                                                  M2A_CACHE_CLEAN);
                                                (void)m2a_cmdbuf_add_ib(cb, initBo, dw);
                                                st->blit_init_hw_emitted = YES;
                                            }
                                        }
                                        m2a_bo_release(initBo);
                                    }
                                }
                                struct m2a_blit_op op;
                                memset(&op, 0, sizeof(op));
                                op.chip = chip;
                                op.width = (uint32_t)region.size.width;
                                op.height = (uint32_t)region.size.height;
                                op.flush_after = true;
                                if (writeToGpu) {
                                    op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
                                    op.src_bo = stageBO;
                                    op.src_format = copyFmt;
                                    op.src_pitch = (uint32_t)stagePitch;
                                    op.dst_bo = _bo;
                                    op.dst_offset = (uint64_t)_bufferOffset;
                                    op.dst_layout = &_hwLayout;
                                    op.dst_format = copyFmt;
                                    op.dst_mip = effLevel;
                                    op.dst_layer = effSlice;
                                    op.dst_x = (uint32_t)region.origin.x;
                                    op.dst_y = (uint32_t)region.origin.y;
                                } else {
                                    op.kind = A7XX_BLIT_COPY_TEX_TO_BUF;
                                    op.src_bo = _bo;
                                    op.src_offset = (uint64_t)_bufferOffset;
                                    op.src_layout = &_hwLayout;
                                    op.src_format = copyFmt;
                                    op.src_mip = effLevel;
                                    op.src_layer = effSlice;
                                    op.src_x = (uint32_t)region.origin.x;
                                    op.src_y = (uint32_t)region.origin.y;
                                    op.dst_bo = stageBO;
                                    op.dst_format = copyFmt;
                                    op.dst_pitch = (uint32_t)stagePitch;
                                }
                                (void)m2a_cmdbuf_attach_bo(cb, stageBO);
                                (void)m2a_cmdbuf_attach_bo(cb, _bo);
                                a7xx_hw_emit_blit(cb, &op);
                                uint64_t ep = 0ULL;
                                if (m2a_cmdbuf_commit(cb, &ep) == M2A_OK) {
                                    if (!writeToGpu) {
                                        (void)m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
                                    }
                                    blitDone = true;
                                }
                                m2a_cmdbuf_release(cb);
                            }
                        }
                        pthread_mutex_unlock(&st->blit_lock);
                        if (!writeToGpu && blitDone) {
                            m2a_bo_sync_cache(stageBO, 0ULL, stageBytes, M2A_CACHE_INVALIDATE);
                            uint8_t *cpuZMut = (uint8_t *)cpuPtr;
                            for (uint64_t y = 0ULL; y < (uint64_t)region.size.height; y++) {
                                memcpy(cpuZMut + y * cpuRowStride, stagePtr + y * stagePitch,
                                       (size_t)rowBytes);
                            }
                        }
                    }
                    m2a_bo_release(stageBO);
                    if (profBrk && ts0 > 0ULL && tsSync > 0ULL) {
                        struct timespec tsb;
                        clock_gettime(CLOCK_MONOTONIC, &tsb);
                        tsBlit = (uint64_t)tsb.tv_sec * 1000000000ULL + (uint64_t)tsb.tv_nsec;
                        uint64_t totUs = (tsBlit > ts0) ? ((tsBlit - ts0) / 1000ULL) : 0ULL;
                        if (totUs >= 2000ULL) {
                            static atomic_uint s_repl_brk = 0u;
                            if (atomic_fetch_add_explicit(&s_repl_brk, 1u, memory_order_relaxed) < 32u) {
                                uint64_t aUs = (tsAlloc > ts0) ? ((tsAlloc - ts0) / 1000ULL) : 0ULL;
                                uint64_t cUs = (tsCopy > tsAlloc) ? ((tsCopy - tsAlloc) / 1000ULL) : 0ULL;
                                uint64_t sUs = (tsSync > tsCopy) ? ((tsSync - tsCopy) / 1000ULL) : 0ULL;
                                uint64_t bUs = (tsBlit > tsSync) ? ((tsBlit - tsSync) / 1000ULL) : 0ULL;
                                char bline[118];
                                snprintf(bline, sizeof(bline),
                                         "M2A_REPL_BRK %ux%u sb=%llu alloc=%llu copy=%llu sync=%llu blit=%llu",
                                         (unsigned)region.size.width, (unsigned)region.size.height,
                                         (unsigned long long)stageBytes,
                                         (unsigned long long)aUs, (unsigned long long)cUs,
                                         (unsigned long long)sUs, (unsigned long long)bUs);
                                m2a_plugin_send_log_note_async(_device, bline);
                            }
                        }
                    }
                }
            }
        }
        return;
    }

    uint8_t *gpuBase = (uint8_t *)m2a_bo_cpu_map(_bo);
    if (!gpuBase) {
        return;
    }
    uint64_t gpuPitch = _hasHwLayout ? (uint64_t)a7xx_tex_mip_pitch(&_hwLayout, effLevel)
                                     : cpuRowStride;
    if (gpuPitch == 0ULL) {
        gpuPitch = rowBytes;
    }

    uint64_t baseOff = (uint64_t)_bufferOffset +
                       (_hasHwLayout ? a7xx_tex_surface_offset(&_hwLayout, effLevel, effSlice) : 0ULL);
    uint64_t depthCnt = (region.size.depth > 0u) ? (uint64_t)region.size.depth : 1ULL;
    uint64_t sliceStride = 0ULL;
    if (_hasHwLayout && _hwLayout.type == A7XX_TEX_TYPE_3D && effLevel < _hwLayout.mip_levels) {
        sliceStride = (uint64_t)_hwLayout.slices[effLevel].size0;
    } else if (_hasHwLayout && _hwLayout.type != A7XX_TEX_TYPE_3D) {
        sliceStride = _hwLayout.layer_size;
    } else {
        uint64_t texBlocksH = ((uint64_t)_height + (uint64_t)bh - 1ULL) / (uint64_t)bh;
        sliceStride = texBlocksH * gpuPitch;
    }

    uint64_t syncMin = UINT64_MAX;
    uint64_t syncMax = 0ULL;
    uint64_t boLimit = _bo->logical_size;

    for (uint64_t z = 0ULL; z < depthCnt; z++) {
        uint64_t zOff = baseOff + ((uint64_t)region.origin.z + z) * sliceStride;
        for (uint64_t y = 0ULL; y < blocksH; y++) {
            uint64_t gpuOff = zOff + (oy + y) * gpuPitch + ox * bpp;
            if (gpuOff >= boLimit) {
                continue;
            }
            uint64_t avail = boLimit - gpuOff;
            uint64_t n = rowBytes < avail ? rowBytes : avail;
            if (gpuOff < syncMin) {
                syncMin = gpuOff;
            }
            if (gpuOff + n > syncMax) {
                syncMax = gpuOff + n;
            }
        }
    }
    if (syncMax <= syncMin) {
        return;
    }
    if (!writeToGpu) {
        M2ATexture *iosRoot = [self unalignedIOSurfaceRoot];
        if (iosRoot) {
            [iosRoot syncFromUnalignedIOSurface];
        }
        if (_backingBuffer && [_backingBuffer isMirrored] && ![_backingBuffer mirrorInitialized]) {
            [_backingBuffer syncMirroredContents];
        }
        m2a_bo_sync_cache(_bo, syncMin, syncMax - syncMin, M2A_CACHE_INVALIDATE);
    }

    uint8_t *extBase = (writeToGpu && _backingBuffer && [_backingBuffer isMirrored])
                           ? (uint8_t *)[_backingBuffer externalPtr]
                           : NULL;
    uint64_t extLen = extBase ? (uint64_t)[_backingBuffer length] : 0ULL;
    uint8_t *cpuBase = (uint8_t *)cpuPtr;
    uint64_t fastOff = baseOff + (uint64_t)region.origin.z * sliceStride + oy * gpuPitch;
    if (depthCnt == 1ULL && ox == 0ULL &&
        rowBytes == gpuPitch && rowBytes == cpuRowStride &&
        rowBytes > 0ULL && blocksH <= (UINT64_MAX / rowBytes) &&
        fastOff < boLimit && (blocksH * rowBytes) <= (boLimit - fastOff)) {
        uint64_t fastBytes = blocksH * rowBytes;
        if (writeToGpu) {
            memcpy(gpuBase + fastOff, cpuBase, (size_t)fastBytes);
            if (extBase && fastOff < extLen) {
                uint64_t extAvail = extLen - fastOff;
                uint64_t en = fastBytes < extAvail ? fastBytes : extAvail;
                memcpy(extBase + fastOff, cpuBase, (size_t)en);
            }
        } else {
            memcpy(cpuBase, gpuBase + fastOff, (size_t)fastBytes);
        }
    } else {
        for (uint64_t z = 0ULL; z < depthCnt; z++) {
            uint64_t zOff = baseOff + ((uint64_t)region.origin.z + z) * sliceStride;
            const uint8_t *cpuZ = cpuBase + z * cpuImgStride;
            uint8_t *cpuZMut = cpuBase + z * cpuImgStride;
            for (uint64_t y = 0ULL; y < blocksH; y++) {
                uint64_t gpuOff = zOff + (oy + y) * gpuPitch + ox * bpp;
                if (gpuOff >= boLimit) {
                    continue;
                }
                uint64_t avail = boLimit - gpuOff;
                uint64_t n = rowBytes < avail ? rowBytes : avail;
                if (writeToGpu) {
                    memcpy(gpuBase + gpuOff, cpuZ + y * cpuRowStride, (size_t)n);
                    if (extBase && gpuOff < extLen) {
                        uint64_t extAvail = extLen - gpuOff;
                        uint64_t en = n < extAvail ? n : extAvail;
                        memcpy(extBase + gpuOff, cpuZ + y * cpuRowStride, (size_t)en);
                    }
                } else {
                    memcpy(cpuZMut + y * cpuRowStride, gpuBase + gpuOff, (size_t)n);
                }
            }
        }
    }
    if (writeToGpu) {
        uint32_t wdir = ((_bo->flags & M2A_BO_IOSURFACE) != 0u)
                            ? (M2A_CACHE_CLEAN | M2A_CACHE_INVALIDATE)
                            : M2A_CACHE_CLEAN;
        m2a_bo_sync_cache(_bo, syncMin, syncMax - syncMin, wdir);
        M2ATexture *iosRoot = [self unalignedIOSurfaceRoot];
        if (iosRoot) {
            [iosRoot syncToUnalignedIOSurface];
        }
    }
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    uint64_t t0Ns = 0ULL;
    if (m2a_plugin_is_backboardd()) {
        struct timespec rt0;
        clock_gettime(CLOCK_MONOTONIC, &rt0);
        t0Ns = (uint64_t)rt0.tv_sec * 1000000000ULL + (uint64_t)rt0.tv_nsec;
    }
    if (_iosurface != NULL && m2a_plugin_is_backboardd()) {
        m2a_bb_shadow_invalidate_sid(m2a_plugin_device_state_for(_device),
                                     (uint32_t)IOSurfaceGetID(_iosurface));
    }
#ifdef __APPLE__
    if (atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire)) {
        const char *pn = getprogname();
        if (pn && strcmp(pn, "iconservicesagent") == 0) {
            static atomic_uint s_icon_cpu_post = 0u;
            uint32_t cidx = atomic_fetch_add_explicit(&s_icon_cpu_post, 1u, memory_order_relaxed);
            if (cidx < 6u) {
                char cl[118];
                snprintf(cl, sizeof(cl), "M2A_ICON_CPU_POST#%u op=rep %ux%u f=%u p=%llu",
                         cidx, (unsigned)region.size.width, (unsigned)region.size.height,
                         (unsigned)_pixelFormat, (unsigned long long)bytesPerRow);
                m2a_plugin_send_log_note_async(_device, cl);
            }
        }
    }
#endif
    [self _transferRegion:region
                    level:level
                    slice:slice
                   cpuPtr:(void *)pixelBytes
              bytesPerRow:bytesPerRow
            bytesPerImage:bytesPerImage
               writeToGpu:YES];
    if (t0Ns > 0ULL) {
        m2a_plugin_log_bb_stall(_device, "repl", t0Ns,
                                (uint64_t)region.size.width * (uint64_t)region.size.height, 2000ULL);
    }
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region
            mipmapLevel:level
                  slice:0u
              withBytes:pixelBytes
            bytesPerRow:bytesPerRow
          bytesPerImage:0u];
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice {
#ifdef __APPLE__
    if (atomic_load_explicit(&g_m2a_icon_post_stitch, memory_order_acquire)) {
        const char *pn = getprogname();
        if (pn && strcmp(pn, "iconservicesagent") == 0) {
            static atomic_uint s_icon_cpu_post_get = 0u;
            uint32_t cidx = atomic_fetch_add_explicit(&s_icon_cpu_post_get, 1u, memory_order_relaxed);
            if (cidx < 6u) {
                char cl[118];
                snprintf(cl, sizeof(cl), "M2A_ICON_CPU_POST#%u op=get %ux%u f=%u p=%llu",
                         cidx, (unsigned)region.size.width, (unsigned)region.size.height,
                         (unsigned)_pixelFormat, (unsigned long long)bytesPerRow);
                m2a_plugin_send_log_note_async(_device, cl);
            }
        }
    }
#endif
    [self _transferRegion:region
                    level:level
                    slice:slice
                   cpuPtr:pixelBytes
              bytesPerRow:bytesPerRow
            bytesPerImage:bytesPerImage
               writeToGpu:NO];
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes
       bytesPerRow:bytesPerRow
     bytesPerImage:0u
        fromRegion:region
       mipmapLevel:level
             slice:0u];
}

@end

/* --------------------------------------------------------------------------
 * M2ALibrary & M2AFunction
 * -------------------------------------------------------------------------- */

static uint64_t m2a_rd64le(const uint8_t *p) {
    uint64_t v = 0u;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | (uint64_t)p[i];
    }
    return v;
}

static uint32_t m2a_rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t m2a_rd16le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static NSData *m2a_unwrap_fat_metallib(NSData *data) {
    if (!data || [data length] < 8u) {
        return data;
    }
    const void *b = [data bytes];
    size_t sz = (size_t)[data length];
    const void *slice = NULL;
    size_t sliceSz = 0u;
    if (b && m2a_unwrap_fat_metallib_slice(b, sz, &slice, &sliceSz) &&
        slice && slice != b && sliceSz > 0u) {
        return [NSData dataWithBytes:slice length:(NSUInteger)sliceSz];
    }
    return data;
}

static MTLFunctionType m2a_mtl_func_type_from_air(int airType) {
    switch (airType) {
    case 0:
        return MTLFunctionTypeVertex;
    case 1:
        return MTLFunctionTypeFragment;
    case 2:
        return MTLFunctionTypeKernel;
    default:
        return MTLFunctionTypeVisible;
    }
}

static BOOL m2a_data_is_air_container(const uint8_t *bytes, size_t len) {
    if (!bytes || len < 4u) {
        return NO;
    }
    if (memcmp(bytes, "MTLB", 4u) == 0) {
        return YES;
    }
    if (bytes[0] == 'B' && bytes[1] == 'C' && bytes[2] == 0xc0u && bytes[3] == 0xdeu) {
        return YES;
    }
    if (m2a_rd32le(bytes) == 0x0b17c0deu) {
        return YES;
    }
    return NO;
}

@implementation M2ALibrary

- (instancetype)initWithDevice:(id<MTLDevice>)device data:(NSData *)data type:(MTLLibraryType)type {
    self = [super initWithDevice:device];
    if (self) {
        data = m2a_unwrap_fat_metallib(data);
        _libraryData = [data retain];
        _type = type;

        NSMutableArray *names = [[NSMutableArray alloc] init];
        if (data && [data length] >= 0x58u) {
            const uint8_t *b = (const uint8_t *)[data bytes];
            size_t sz = (size_t)[data length];
            if (b && memcmp(b, "MTLB", 4u) == 0) {
                uint64_t total = m2a_rd64le(b + 0x10u);
                uint64_t funcsOff = m2a_rd64le(b + 0x18u);
                if (total <= sz && funcsOff + 4u <= sz) {
                    const uint8_t *p = b + funcsOff;
                    uint32_t fcount = m2a_rd32le(p);
                    p += 4u;
                    if (fcount > 0u && fcount <= 65536u) {
                        _fnMeta = (struct m2a_lib_fn_meta *)calloc(fcount, sizeof(*_fnMeta));
                    }
                    for (uint32_t idx = 0u; idx < fcount && _fnMeta; idx++) {
                        if (p + 4u > b + sz) {
                            break;
                        }
                        uint32_t elen = m2a_rd32le(p);
                        const uint8_t *q = p + 4u;
                        const uint8_t *endp = p + elen;
                        if (elen < 4u || endp > b + sz) {
                            break;
                        }
                        const char *fnNamePtr = NULL;
                        uint16_t fnNameLen = 0u;
                        int airType = 4;
                        while (q + 6u <= endp && memcmp(q, "ENDT", 4u) != 0) {
                            uint16_t vlen = m2a_rd16le(q + 4u);
                            const uint8_t *val = q + 6u;
                            if (val + vlen > endp) {
                                break;
                            }
                            if (memcmp(q, "NAME", 4u) == 0) {
                                fnNamePtr = (const char *)val;
                                fnNameLen = vlen;
                            } else if (memcmp(q, "TYPE", 4u) == 0 && vlen >= 1u) {
                                airType = (int)val[0];
                            }
                            q = val + vlen;
                        }
                        if (fnNamePtr && fnNameLen > 0u) {
                            size_t slen = strnlen(fnNamePtr, fnNameLen);
                            char *copyStr = (char *)malloc(slen + 1u);
                            if (copyStr) {
                                memcpy(copyStr, fnNamePtr, slen);
                                copyStr[slen] = '\0';
                                _fnMeta[_fnMetaCount].name = copyStr;
                                _fnMeta[_fnMetaCount].type = m2a_mtl_func_type_from_air(airType);
                                _fnMetaCount++;
                                NSString *nsName = [NSString stringWithUTF8String:copyStr];
                                if (nsName) {
                                    [names addObject:nsName];
                                }
                            }
                        }
                        p = endp;
                    }
                }
            }
        }
#ifdef M2A_ENABLE_COMPILER
        if (data && [data length] > 0u) {
            if (m2a_shader_cache_compute_digest([data bytes], (size_t)[data length],
                                                "M2ALIB", 6u, 0u, 0u,
                                                M2A_SHADER_CACHE_ABI_VER,
                                                _libDigest) == M2A_OK) {
                _hasLibDigest = YES;
            }
        }
#endif
        _functionNames = [[NSArray array] retain];
        if ([names count] > 0u) {
            [_functionNames release];
            _functionNames = [names copy];
        }
        [names release];
    }
    return self;
}

- (void)dealloc {
#ifdef M2A_ENABLE_COMPILER
    if (_fcCache) {
        for (uint32_t i = 0u; i < _fcCacheCount; i++) {
            free(_fcCache[i].fn_name);
            m2a_metallib_free_fc_names(_fcCache[i].entries, _fcCache[i].count);
        }
        free(_fcCache);
        _fcCache = NULL;
        _fcCacheCount = 0u;
        _fcCacheCap = 0u;
    }
#endif
    if (_fnMeta) {
        for (uint32_t i = 0u; i < _fnMetaCount; i++) {
            free(_fnMeta[i].name);
        }
        free(_fnMeta);
        _fnMeta = NULL;
        _fnMetaCount = 0u;
    }
    [_libraryData release];
    _libraryData = nil;
    [_functionNames release];
    _functionNames = nil;
    [super dealloc];
}

- (NSData *)libraryData { return _libraryData; }
- (const uint8_t *)libraryDigest { return _hasLibDigest ? _libDigest : NULL; }
#ifdef M2A_ENABLE_COMPILER
- (void)resolveNamedFunctionConstants:(const char * const *)fcNames
                           outIndices:(uint32_t *)outIndices
                                count:(uint32_t)count
                          forFunction:(const char *)fnName {
    if (!outIndices || count == 0u) {
        return;
    }
    for (uint32_t i = 0u; i < count; i++) {
        outIndices[i] = UINT32_MAX;
    }
    if (!fcNames || !_libraryData || [_libraryData length] < 4u) {
        return;
    }
    const char *key = (fnName && fnName[0] != '\0') ? fnName : "";
    @synchronized(self) {
        struct m2a_lib_fc_cache_entry *cached = NULL;
        for (uint32_t i = 0u; i < _fcCacheCount; i++) {
            if (_fcCache[i].fn_name && strcmp(_fcCache[i].fn_name, key) == 0) {
                cached = &_fcCache[i];
                break;
            }
        }
        if (!cached) {
            struct m2a_fc_name_entry *entries = NULL;
            uint32_t entryCount = 0u;
            const void *bytes = [_libraryData bytes];
            size_t len = (size_t)[_libraryData length];
            (void)m2a_metallib_list_fc_names(bytes, len,
                                             fnName && fnName[0] != '\0' ? fnName : NULL,
                                             &entries, &entryCount);
            if (_fcCacheCount == _fcCacheCap) {
                uint32_t newCap = (_fcCacheCap > 0u) ? (_fcCacheCap * 2u) : 8u;
                struct m2a_lib_fc_cache_entry *grown =
                    (struct m2a_lib_fc_cache_entry *)realloc(_fcCache,
                                                              (size_t)newCap * sizeof(*grown));
                if (grown) {
                    _fcCache = grown;
                    _fcCacheCap = newCap;
                }
            }
            if (_fcCacheCount < _fcCacheCap) {
                size_t klen = strlen(key);
                char *kcopy = (char *)malloc(klen + 1u);
                if (kcopy) {
                    memcpy(kcopy, key, klen + 1u);
                    cached = &_fcCache[_fcCacheCount++];
                    cached->fn_name = kcopy;
                    cached->entries = entries;
                    cached->count = entryCount;
                } else {
                    m2a_metallib_free_fc_names(entries, entryCount);
                }
            } else {
                m2a_metallib_free_fc_names(entries, entryCount);
            }
        }
        if (cached && cached->entries && cached->count > 0u) {
            for (uint32_t i = 0u; i < count; i++) {
                const char *target = fcNames[i];
                if (!target) {
                    continue;
                }
                for (uint32_t j = 0u; j < cached->count; j++) {
                    if (cached->entries[j].name &&
                        strcmp(cached->entries[j].name, target) == 0) {
                        outIndices[i] = cached->entries[j].index;
                        break;
                    }
                }
            }
        }
    }
}
#endif
- (MTLLibraryType)type { return _type; }
- (NSArray *)functionNames { return _functionNames; }
- (NSArray *)externFunctionNames { return _functionNames; }
- (NSString *)installName { return nil; }

- (MTLFunctionReflection *)reflectionForFunctionWithName:(NSString *)functionName {
    (void)functionName;
    return nil;
}

- (id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                                                   error:(NSError **)error {
    (void)descriptor;
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.library" code:-2 userInfo:nil];
    }
    return nil;
}

- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                            completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newIntersectionFunctionWithDescriptor:descriptor error:&err];
    if (completionHandler) {
        completionHandler(fn, err);
    }
    [fn release];
}

- (MTLFunctionType)_lookupFunctionType:(NSString *)functionName found:(BOOL *)outFound {
    if (outFound) {
        *outFound = NO;
    }
    if (!functionName || !_fnMeta) {
        return MTLFunctionTypeVisible;
    }
    const char *utf8 = [functionName UTF8String];
    if (!utf8) {
        return MTLFunctionTypeVisible;
    }
    for (uint32_t i = 0u; i < _fnMetaCount; i++) {
        if (_fnMeta[i].name && strcmp(_fnMeta[i].name, utf8) == 0) {
            if (outFound) {
                *outFound = YES;
            }
            return _fnMeta[i].type;
        }
    }
    return MTLFunctionTypeVisible;
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
    return [self newFunctionWithName:functionName constantValues:nil error:NULL];
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
                        constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error {
    uint64_t t0Ns = 0ULL;
    if (m2a_plugin_is_backboardd()) {
        struct timespec ft0;
        clock_gettime(CLOCK_MONOTONIC, &ft0);
        t0Ns = (uint64_t)ft0.tv_sec * 1000000000ULL + (uint64_t)ft0.tv_nsec;
    }
    BOOL found = NO;
    MTLFunctionType ftype = [self _lookupFunctionType:functionName found:&found];
    if (!found && _libraryData && [_libraryData length] >= 0x58u) {
        const uint8_t *b = (const uint8_t *)[_libraryData bytes];
        if (b && memcmp(b, "MTLB", 4u) == 0 && _fnMetaCount > 0u) {
            if (error) {
                *error = [NSError errorWithDomain:@"com.metal2adreno.library"
                                             code:-1
                                         userInfo:nil];
            }
            return nil;
        }
    }
    id<MTLFunction> fnObj = [[M2AFunction alloc] initWithDevice:_device
                                                        library:self
                                                           name:functionName
                                                   functionType:ftype
                                                 constantValues:constantValues
                                                          error:error];
    if (t0Ns > 0ULL) {
        m2a_plugin_log_bb_stall(_device, "fn", t0Ns, 0ULL, 2000ULL);
    }
    return fnObj;
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
                        constantValues:(MTLFunctionConstantValues *)constantValues
                       pipelineLibrary:(id)pipelineLibrary
                                 error:(NSError **)error {
    (void)pipelineLibrary;
    return [self newFunctionWithName:functionName
                      constantValues:constantValues
                               error:error];
}

- (void)newFunctionWithName:(NSString *)functionName
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:functionName constantValues:constantValues error:&err];
    if (completionHandler) {
        completionHandler(fn, err);
    }
    [fn release];
}

static void m2a_append_linked_array(NSMutableArray *dst, NSArray *arr) {
    if (!arr) {
        return;
    }
    for (id obj in arr) {
        if (![obj isKindOfClass:[M2AFunction class]]) {
            continue;
        }
        M2AFunction *fn = (M2AFunction *)obj;
        NSString *nm = [fn name];
        BOOL dup = NO;
        if (nm) {
            for (M2AFunction *existing in dst) {
                NSString *en = [existing name];
                if (en && [en isEqualToString:nm]) {
                    dup = YES;
                    break;
                }
            }
        }
        if (!dup) {
            [dst addObject:fn];
        }
    }
}

static NSArray *m2a_collect_linked_functions(id linkedObj) {
    if (!linkedObj) {
        return nil;
    }
    NSMutableArray *out = [[NSMutableArray alloc] init];
    if ([linkedObj respondsToSelector:@selector(functions)]) {
        m2a_append_linked_array(out, ((id (*)(id, SEL))objc_msgSend)(linkedObj, @selector(functions)));
    }
    if ([linkedObj respondsToSelector:@selector(privateFunctions)]) {
        m2a_append_linked_array(out, ((id (*)(id, SEL))objc_msgSend)(linkedObj, @selector(privateFunctions)));
    }
    if ([linkedObj respondsToSelector:@selector(binaryFunctions)]) {
        m2a_append_linked_array(out, ((id (*)(id, SEL))objc_msgSend)(linkedObj, @selector(binaryFunctions)));
    }
    if ([linkedObj respondsToSelector:@selector(groups)]) {
        id groups = ((id (*)(id, SEL))objc_msgSend)(linkedObj, @selector(groups));
        if ([groups isKindOfClass:[NSDictionary class]]) {
            for (id grp in [(NSDictionary *)groups allValues]) {
                if ([grp isKindOfClass:[NSArray class]]) {
                    m2a_append_linked_array(out, (NSArray *)grp);
                }
            }
        }
    }
    if ([out count] == 0u) {
        [out release];
        return nil;
    }
    NSArray *res = [out copy];
    [out release];
    return res;
}

#ifdef M2A_ENABLE_COMPILER
static void m2a_fold_linked_digest(uint8_t baseDigest[32], NSArray *linkedFunctions) {
    if (!linkedFunctions || [linkedFunctions count] == 0u) {
        return;
    }
    size_t cap = 32u;
    for (M2AFunction *lf in linkedFunctions) {
        const char *nm = [lf name] ? [[lf name] UTF8String] : "";
        cap += 4u + strlen(nm) + 32u;
    }
    uint8_t *buf = (uint8_t *)calloc(1u, cap);
    if (!buf) {
        return;
    }
    memcpy(buf, baseDigest, 32u);
    size_t off = 32u;
    for (M2AFunction *lf in linkedFunctions) {
        const char *nm = [lf name] ? [[lf name] UTF8String] : "";
        uint32_t nlen = (uint32_t)strlen(nm);
        memcpy(buf + off, &nlen, 4u);
        off += 4u;
        if (nlen > 0u) {
            memcpy(buf + off, nm, nlen);
            off += nlen;
        }
        const void *lh = [lf bitCodeHash];
        if (lh) {
            memcpy(buf + off, lh, 32u);
        }
        off += 32u;
    }
    (void)m2a_shader_cache_compute_digest(buf, off, "M2ALNK", 6u, 0u, 0u,
                                          M2A_SHADER_CACHE_ABI_VER, baseDigest);
    free(buf);
}
#endif

- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                       error:(NSError **)error {
    NSString *sourceName = descriptor ? descriptor.name : @"main";
    MTLFunctionConstantValues *fcv = descriptor ? descriptor.constantValues : nil;
    NSString *specName = nil;
    if (descriptor && [descriptor respondsToSelector:@selector(specializedName)]) {
        specName = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(specializedName));
    }
    NSString *publicName = (specName && [specName length] > 0u) ? specName : sourceName;
    NSArray *descLinked = nil;
    if (descriptor && [descriptor respondsToSelector:@selector(linkedFunctions)]) {
        id lf = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(linkedFunctions));
        descLinked = m2a_collect_linked_functions(lf);
    }
    BOOL found = NO;
    MTLFunctionType ftype = [self _lookupFunctionType:sourceName found:&found];
    if (!found && _libraryData && [_libraryData length] >= 0x58u) {
        const uint8_t *b = (const uint8_t *)[_libraryData bytes];
        if (b && memcmp(b, "MTLB", 4u) == 0 && _fnMetaCount > 0u) {
            [descLinked release];
            if (error) {
                *error = [NSError errorWithDomain:@"com.metal2adreno.library"
                                             code:-1
                                         userInfo:nil];
            }
            return nil;
        }
    }
    M2AFunction *fn = [[M2AFunction alloc] initWithDevice:_device
                                                  library:self
                                                     name:publicName
                                               sourceName:sourceName
                                             functionType:ftype
                                           constantValues:fcv
                                          linkedFunctions:descLinked
                                                    error:error];
    [descLinked release];
    return fn;
}

- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithDescriptor:descriptor error:&err];
    if (completionHandler) {
        completionHandler(fn, err);
    }
    [fn release];
}

@end

@implementation M2AFunction

- (instancetype)initWithDevice:(id<MTLDevice>)device
                       library:(M2ALibrary *)library
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType {
    return [self initWithDevice:device
                        library:library
                           name:name
                     sourceName:name
                   functionType:functionType
                 constantValues:nil
                linkedFunctions:nil
                          error:NULL];
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                       library:(M2ALibrary *)library
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType
                constantValues:(MTLFunctionConstantValues *)constantValues
                         error:(NSError **)error {
    return [self initWithDevice:device
                        library:library
                           name:name
                     sourceName:name
                   functionType:functionType
                 constantValues:constantValues
                linkedFunctions:nil
                          error:error];
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                       library:(M2ALibrary *)library
                          name:(NSString *)name
                    sourceName:(NSString *)sourceName
                  functionType:(MTLFunctionType)functionType
                constantValues:(MTLFunctionConstantValues *)constantValues
               linkedFunctions:(NSArray *)linkedFunctions
                         error:(NSError **)error {
    self = [super initWithDevice:device];
    if (self) {
        _library = [library retain];
        _name = [name copy];
        _sourceName = [((sourceName && [sourceName length] > 0u) ? sourceName : name) copy];
        _functionType = functionType;
        _linkedFunctions = linkedFunctions ? [linkedFunctions copy] : nil;
        memset(_bitCodeHash, 0, sizeof(_bitCodeHash));
        const char *utf8 = _sourceName ? [_sourceName UTF8String] : "";
        size_t len = utf8 ? strlen(utf8) : 0u;
#ifdef M2A_ENABLE_COMPILER
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
        uint64_t fc_t0 = m2a_mono_us_now();
        m2a_extract_fc_values(constantValues, library, utf8, &_fcValues, &_fcCount);
        if (st) {
            uint64_t fc_dt = m2a_mono_us_now() - fc_t0;
            atomic_fetch_add_explicit(&st->fc_extract_us, fc_dt, memory_order_relaxed);
        }
        NSData *libData = [library libraryData];
        const struct m2a_gpu_caps *caps =
            (st && st->core_dev) ? m2a_device_caps(st->core_dev) : NULL;
        uint32_t gpu_id = caps ? caps->gpu_id : M2A_DEFAULT_GPU_ID;
        uint32_t chip_id = caps ? caps->chip_id : M2A_DEFAULT_CHIP_ID;
        const uint8_t *libDigest = [library libraryDigest];
        if (libDigest) {
            (void)m2a_compute_fn_digest(libDigest, 32u,
                                        utf8, len, _fcValues, _fcCount,
                                        gpu_id, chip_id, _bitCodeHash);
        } else if (libData && [libData length] > 0u) {
            (void)m2a_compute_fn_digest([libData bytes], (size_t)[libData length],
                                        utf8, len, _fcValues, _fcCount,
                                        gpu_id, chip_id, _bitCodeHash);
        } else {
            (void)m2a_compute_fn_digest(utf8, len, NULL, 0u,
                                        _fcValues, _fcCount,
                                        gpu_id, chip_id, _bitCodeHash);
        }
        if (_linkedFunctions && [_linkedFunctions count] > 0u) {
            m2a_fold_linked_digest(_bitCodeHash, _linkedFunctions);
        }
        if (constantValues != nil && _functionType != MTLFunctionTypeVisible) {
            NSError *localErr = nil;
            if (![self ensureCompiledWithError:&localErr]) {
                if (_needsLinkedFunctions && (!_linkedFunctions || [_linkedFunctions count] == 0u)) {
                    if (error) {
                        *error = nil;
                    }
                } else {
                    if (error) {
                        *error = localErr;
                    }
                    [self release];
                    return nil;
                }
            }
        }
#else
        (void)constantValues;
        (void)error;
        for (size_t i = 0u; i < len; i++) {
            _bitCodeHash[i % sizeof(_bitCodeHash)] ^= (uint8_t)utf8[i];
        }
#endif
    }
    return self;
}

- (M2AFunction *)newLinkedFunctionWithLinkedFunctions:(NSArray *)linkedFunctions
                                                error:(NSError **)error {
    NSMutableArray *merged = [[NSMutableArray alloc] init];
    if (_linkedFunctions) {
        m2a_append_linked_array(merged, _linkedFunctions);
    }
    m2a_append_linked_array(merged, linkedFunctions);
    M2AFunction *copyFn = [[M2AFunction alloc] initWithDevice:_device
                                                      library:_library
                                                         name:_name
                                                   sourceName:_sourceName
                                                 functionType:_functionType
                                               constantValues:nil
                                              linkedFunctions:merged
                                                        error:nil];
    [merged release];
    if (!copyFn) {
        return nil;
    }
#ifdef M2A_ENABLE_COMPILER
    if (_fcCount > 0u && _fcValues) {
        free(copyFn->_fcValues);
        copyFn->_fcValues = (struct m2a_fc_value *)calloc(_fcCount, sizeof(struct m2a_fc_value));
        if (copyFn->_fcValues) {
            memcpy(copyFn->_fcValues, _fcValues, (size_t)_fcCount * sizeof(struct m2a_fc_value));
            copyFn->_fcCount = _fcCount;
        }
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        const struct m2a_gpu_caps *caps =
            (st && st->core_dev) ? m2a_device_caps(st->core_dev) : NULL;
        uint32_t gpu_id = caps ? caps->gpu_id : M2A_DEFAULT_GPU_ID;
        uint32_t chip_id = caps ? caps->chip_id : M2A_DEFAULT_CHIP_ID;
        const char *utf8 = _sourceName ? [_sourceName UTF8String] : "";
        size_t len = utf8 ? strlen(utf8) : 0u;
        const uint8_t *libDigest = [_library libraryDigest];
        NSData *libData = [_library libraryData];
        if (libDigest) {
            (void)m2a_compute_fn_digest(libDigest, 32u,
                                        utf8, len, copyFn->_fcValues, copyFn->_fcCount,
                                        gpu_id, chip_id, copyFn->_bitCodeHash);
        } else if (libData && [libData length] > 0u) {
            (void)m2a_compute_fn_digest([libData bytes], (size_t)[libData length],
                                        utf8, len, copyFn->_fcValues, copyFn->_fcCount,
                                        gpu_id, chip_id, copyFn->_bitCodeHash);
        }
        if (copyFn->_linkedFunctions && [copyFn->_linkedFunctions count] > 0u) {
            m2a_fold_linked_digest(copyFn->_bitCodeHash, copyFn->_linkedFunctions);
        }
    }
#endif
    if (![copyFn ensureCompiledWithError:error]) {
        [copyFn release];
        return nil;
    }
    return copyFn;
}

- (void)dealloc {
    if (_shaderBO) {
        m2a_bo_release(_shaderBO);
        _shaderBO = NULL;
    }
#ifdef M2A_ENABLE_COMPILER
    if (_compiledBin && _ownsCompiledBin) {
        m2a_shader_bin_free(_compiledBin);
    }
    _compiledBin = NULL;
    _ownsCompiledBin = NO;
    free(_fcValues);
    _fcValues = NULL;
    _fcCount = 0u;
#endif
    [_compileError release];
    _compileError = nil;
    [_linkedFunctions release];
    _linkedFunctions = nil;
    [_sourceName release];
    _sourceName = nil;
    [_library release];
    _library = nil;
    [_name release];
    _name = nil;
    [super dealloc];
}

#ifdef M2A_ENABLE_COMPILER
static bool m2a_mem_cache_store_locked(struct m2a_plugin_device_state *st,
                                       const uint8_t digest[32],
                                       struct m2a_shader_bin *bin,
                                       struct m2a_bo *shader_bo,
                                       bool compile_failed,
                                       bool needs_linked_fn,
                                       int32_t fail_status) {
    if (!st) {
        return false;
    }
    if (st->mem_shader_count == st->mem_shader_cap) {
        uint32_t newCap = (st->mem_shader_cap > 0u) ? (st->mem_shader_cap * 2u) : 64u;
        struct m2a_mem_shader_entry *grown =
            (struct m2a_mem_shader_entry *)realloc(st->mem_shader_cache,
                                                   (size_t)newCap * sizeof(*grown));
        if (!grown) {
            return false;
        }
        st->mem_shader_cache = grown;
        st->mem_shader_cap = newCap;
    }
    struct m2a_mem_shader_entry *entry =
        &st->mem_shader_cache[st->mem_shader_count++];
    memset(entry, 0, sizeof(*entry));
    memcpy(entry->digest, digest, 32u);
    entry->bin = bin;
    entry->shader_bo = shader_bo ? m2a_bo_retain(shader_bo) : NULL;
    entry->compile_failed = compile_failed;
    entry->needs_linked_fn = needs_linked_fn;
    entry->fail_status = fail_status;
    return true;
}
#endif

#ifdef M2A_ENABLE_COMPILER
static int m2a_hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return (int)(ch - '0');
    if (ch >= 'a' && ch <= 'f') return (int)(ch - 'a' + 10);
    if (ch >= 'A' && ch <= 'F') return (int)(ch - 'A' + 10);
    return -1;
}

static bool m2a_parse_m2ac_filename(const char *name, uint8_t out_digest[32]) {
    if (!name || strlen(name) != 69u || strcmp(name + 64u, ".m2ac") != 0) {
        return false;
    }
    for (uint32_t i = 0u; i < 32u; i++) {
        int hi = m2a_hex_nibble(name[i * 2u]);
        int lo = m2a_hex_nibble(name[i * 2u + 1u]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out_digest[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool m2a_mem_cache_has_digest_locked(const struct m2a_plugin_device_state *st,
                                            const uint8_t digest[32]) {
    for (uint32_t ci = 0u; ci < st->mem_shader_count; ci++) {
        if (memcmp(st->mem_shader_cache[ci].digest, digest, 32u) == 0) {
            return true;
        }
    }
    return false;
}
#endif

void m2a_plugin_preload_shader_cache_async(id<MTLDevice> dev) {
#if defined(M2A_ENABLE_COMPILER) && defined(__APPLE__)
    struct m2a_plugin_device_state *st0 = dev ? m2a_plugin_device_state_for(dev) : NULL;
    if (!st0 || !st0->core_dev || st0->shader_cache_dir[0] == '\0' ||
        st0->bo_pool_max_bytes < (512ULL * 1024ULL * 1024ULL)) {
        return;
    }
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    dispatch_queue_t q = dispatch_queue_create("com.m2a.shader.preload", attr);
    if (!q) {
        return;
    }
    id<MTLDevice> refDev = [(id)dev retain];
    dispatch_async(q, ^{
        struct timespec ts0, ts1;
        clock_gettime(CLOCK_MONOTONIC, &ts0);
        uint32_t loaded = 0u;
        uint32_t skipped = 0u;
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(refDev);
        if (st && st->core_dev && st->shader_cache_dir[0] != '\0') {
            char dirPath[sizeof(st->shader_cache_dir)];
            snprintf(dirPath, sizeof(dirPath), "%s", st->shader_cache_dir);
            const struct m2a_gpu_caps *caps = m2a_device_caps(st->core_dev);
            uint32_t gpu_id = caps ? caps->gpu_id : M2A_DEFAULT_GPU_ID;
            uint32_t chip_id = caps ? caps->chip_id : M2A_DEFAULT_CHIP_ID;
            DIR *dp = opendir(dirPath);
            if (dp) {
                struct dirent *de = NULL;
                uint32_t seen = 0u;
                while ((de = readdir(dp)) != NULL && seen < 512u) {
                    uint8_t digest[32];
                    if (!m2a_parse_m2ac_filename(de->d_name, digest)) {
                        continue;
                    }
                    seen++;
                    pthread_mutex_lock(&st->compiler_lock);
                    bool exists = m2a_mem_cache_has_digest_locked(st, digest);
                    pthread_mutex_unlock(&st->compiler_lock);
                    if (exists) {
                        skipped++;
                        continue;
                    }
                    struct m2a_shader_bin *bin = NULL;
                    if (m2a_shader_cache_lookup(dirPath, digest, gpu_id, chip_id,
                                                M2A_SHADER_CACHE_ABI_VER,
                                                &st->hw_limits, &bin) != M2A_OK || !bin) {
                        continue;
                    }
                    struct m2a_bo *shaderBO = NULL;
                    if (bin->code && bin->code_bytes > 0u) {
                        if (m2a_bo_alloc(st->core_dev, (uint64_t)bin->code_bytes,
                                         M2A_BO_SHADER | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                         true, &shaderBO) == M2A_OK && shaderBO) {
                            void *dst = m2a_bo_cpu_map(shaderBO);
                            if (dst) {
                                memcpy(dst, bin->code, bin->code_bytes);
                                m2a_bo_sync_cache(shaderBO, 0ULL, (uint64_t)bin->code_bytes,
                                                  M2A_CACHE_CLEAN);
                            }
                        }
                    }
                    if (!shaderBO) {
                        m2a_shader_bin_free(bin);
                        continue;
                    }
                    pthread_mutex_lock(&st->compiler_lock);
                    bool stored = false;
                    if (!m2a_mem_cache_has_digest_locked(st, digest)) {
                        stored = m2a_mem_cache_store_locked(st, digest, bin, shaderBO,
                                                            false, false, 0);
                    }
                    pthread_mutex_unlock(&st->compiler_lock);
                    if (!stored) {
                        m2a_shader_bin_free(bin);
                    } else {
                        loaded++;
                    }
                    m2a_bo_release(shaderBO);
                }
                closedir(dp);
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &ts1);
        uint64_t ms = (uint64_t)((ts1.tv_sec - ts0.tv_sec) * 1000LL +
                                 (ts1.tv_nsec - ts0.tv_nsec) / 1000000LL);
        char line[96];
        snprintf(line, sizeof(line), "M2A_SH_PRELOAD loaded=%u skipped=%u ms=%llu",
                 loaded, skipped, (unsigned long long)ms);
        m2a_plugin_send_log_note_async(refDev, line);
        if (st && st->core_dev) {
            struct m2a_bo *warmBOs[320];
            uint32_t warmCount = 0u;
            uint64_t warmBytes = 0ULL;
            static const struct { uint64_t bytes; uint32_t flags; uint32_t count; } warmSpec[] = {
                {  16ULL * 1024ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, 32u },
                {  32ULL * 1024ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, 24u },
                {  64ULL * 1024ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, 16u },
                { 128ULL * 1024ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, 16u },
                { 512ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 12u },
                {   1ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 8u },
                {   2ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 6u },
                {   4ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 16u },
                {   6ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 8u },
                {   8ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 4u },
                {  12ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 4u },
                {  16ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 3u },
                {  24ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, 14u },
                {  64ULL * 1024ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, 16u },
                { 128ULL * 1024ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, 16u },
                { 256ULL * 1024ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, 8u },
                {  64ULL * 1024ULL, M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, 16u },
                { 128ULL * 1024ULL, M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, 16u },
                { 256ULL * 1024ULL, M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, 8u },
            };
            struct timespec wt0, wt1;
            clock_gettime(CLOCK_MONOTONIC, &wt0);
            for (size_t si = 0u; si < sizeof(warmSpec) / sizeof(warmSpec[0]); si++) {
                for (uint32_t ci = 0u; ci < warmSpec[si].count && warmCount < 320u; ci++) {
                    struct m2a_bo *wbo = NULL;
                    if (m2a_bo_alloc(st->core_dev, warmSpec[si].bytes,
                                     warmSpec[si].flags, true, &wbo) == M2A_OK && wbo) {
                        if ((warmSpec[si].flags & M2A_BO_CPU_CACHED) ||
                            warmSpec[si].bytes == (16ULL * 1024ULL * 1024ULL)) {
                            volatile uint8_t *p = (volatile uint8_t *)m2a_bo_cpu_map(wbo);
                            if (p != NULL) {
                                for (uint64_t off = 0ULL; off < warmSpec[si].bytes; off += 16384ULL) {
                                    p[off] = 0u;
                                }
                            }
                        }
                        warmBOs[warmCount++] = wbo;
                        warmBytes += warmSpec[si].bytes;
                    }
                }
            }
            for (uint32_t wi = 0u; wi < warmCount; wi++) {
                m2a_bo_release(warmBOs[wi]);
            }
            clock_gettime(CLOCK_MONOTONIC, &wt1);
            uint64_t wms = (uint64_t)((wt1.tv_sec - wt0.tv_sec) * 1000LL +
                                      (wt1.tv_nsec - wt0.tv_nsec) / 1000000LL);
            char wline[96];
            snprintf(wline, sizeof(wline), "M2A_BO_PREWARM ok=%u mb=%llu ms=%llu",
                     warmCount, (unsigned long long)(warmBytes >> 20), (unsigned long long)wms);
            m2a_plugin_send_log_note_async(refDev, wline);
        }
        [(id)refDev release];
    });
    dispatch_release(q);
#else
    (void)dev;
#endif
}


- (NSData *)extractRawBitcode {
    NSData *libData = [_library libraryData];
    const char *wanted = _sourceName ? [_sourceName UTF8String]
                                     : (_name ? [_name UTF8String] : NULL);
    if (!libData || !wanted || wanted[0] == '\0' || [libData length] < 0x58u) {
        return nil;
    }
    const uint8_t *b = (const uint8_t *)[libData bytes];
    size_t sz = (size_t)[libData length];
    if (!b || memcmp(b, "MTLB", 4u) != 0) {
        return nil;
    }
    uint64_t listAt = m2a_rd64le(b + 24u);
    uint64_t bitcodeAt = m2a_rd64le(b + 72u);
    uint64_t bitcodeSize = m2a_rd64le(b + 80u);
    if (listAt > (uint64_t)(sz - 4u) || bitcodeAt > (uint64_t)sz ||
        bitcodeSize > (uint64_t)sz - bitcodeAt) {
        return nil;
    }
    uint32_t fcount = m2a_rd32le(b + listAt);
    size_t at = (size_t)listAt + 4u;
    size_t wantLen = strlen(wanted);
    for (uint32_t i = 0u; i < fcount && i < 65536u; i++) {
        if (at + 4u > sz) {
            return nil;
        }
        uint32_t elen = m2a_rd32le(b + at);
        if (elen < 8u || elen > sz - at) {
            return nil;
        }
        size_t end = at + (size_t)elen;
        const uint8_t *namePtr = NULL;
        size_t nameLen = 0u;
        uint64_t bcBytes = 0ULL;
        uint64_t bcOff = 0ULL;
        bool hasSize = false;
        bool hasOff = false;
        for (size_t t = at + 4u; t + 4u <= end && memcmp(b + t, "ENDT", 4u) != 0;) {
            if (t + 6u > end) {
                return nil;
            }
            uint16_t vlen = m2a_rd16le(b + t + 4u);
            const uint8_t *val = b + t + 6u;
            if (vlen > end - (t + 6u)) {
                return nil;
            }
            if (memcmp(b + t, "NAME", 4u) == 0) {
                namePtr = val;
                nameLen = strnlen((const char *)val, vlen);
            } else if (memcmp(b + t, "MDSZ", 4u) == 0 && vlen >= 8u) {
                bcBytes = m2a_rd64le(val);
                hasSize = true;
            } else if (memcmp(b + t, "OFFT", 4u) == 0 && vlen >= 24u) {
                bcOff = m2a_rd64le(val + 16u);
                hasOff = true;
            }
            t += 6u + (size_t)vlen;
        }
        if (namePtr && nameLen == wantLen && memcmp(namePtr, wanted, wantLen) == 0) {
            if (!hasSize || !hasOff || bcOff > bitcodeSize || bcBytes > bitcodeSize - bcOff) {
                return nil;
            }
            return [NSData dataWithBytes:(b + bitcodeAt + bcOff)
                                  length:(NSUInteger)bcBytes];
        }
        at = end;
    }
    return nil;
}

- (BOOL)ensureCompiledWithError:(NSError **)error {
    @synchronized(self) {
        if (_compiledAttempted) {
            if (_compileFailed && error) {
                *error = _compileError;
            }
            return !_compileFailed;
        }
        _compiledAttempted = YES;

        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
        if (!st || !st->core_dev) {
            _compileFailed = YES;
            if (error) {
                _compileError = [[NSError errorWithDomain:@"com.metal2adreno.compiler"
                                                     code:-1
                                                 userInfo:nil] retain];
                *error = _compileError;
            }
            return NO;
        }

        NSData *libData = [_library libraryData];
        const uint8_t *bytes = libData ? (const uint8_t *)[libData bytes] : NULL;
        size_t byteLen = libData ? (size_t)[libData length] : 0u;

#ifdef M2A_ENABLE_COMPILER
        if (bytes && byteLen >= 4u && m2a_data_is_air_container(bytes, byteLen) && st->compiler_ctx) {
            const struct m2a_gpu_caps *caps = m2a_device_caps(st->core_dev);
            uint32_t gpu_id = caps ? caps->gpu_id : M2A_DEFAULT_GPU_ID;
            uint32_t chip_id = caps ? caps->chip_id : M2A_DEFAULT_CHIP_ID;
            const char *fnUtf8 = _sourceName ? [_sourceName UTF8String]
                                             : (_name ? [_name UTF8String] : NULL);

            pthread_mutex_lock(&st->compiler_lock);
            struct m2a_shader_bin *bin = NULL;
            struct m2a_bo *cachedBO = NULL;
            bool cachedFail = false;
            bool cachedNeedsLink = false;
            int32_t cachedFailSt = -1;
            for (uint32_t ci = 0u; ci < st->mem_shader_count; ci++) {
                if (memcmp(st->mem_shader_cache[ci].digest, _bitCodeHash, 32u) == 0) {
                    atomic_fetch_add_explicit(&st->compile_hits, 1u, memory_order_relaxed);
                    if (st->mem_shader_cache[ci].compile_failed) {
                        cachedFail = true;
                        cachedNeedsLink = st->mem_shader_cache[ci].needs_linked_fn;
                        cachedFailSt = st->mem_shader_cache[ci].fail_status;
                    } else {
                        bin = st->mem_shader_cache[ci].bin;
                        cachedBO = st->mem_shader_cache[ci].shader_bo;
                    }
                    break;
                }
            }

            if (cachedFail) {
                pthread_mutex_unlock(&st->compiler_lock);
                _compileFailed = YES;
                _needsLinkedFunctions = cachedNeedsLink ? YES : NO;
                _compileError = [[NSError errorWithDomain:@"com.metal2adreno.compiler"
                                                     code:(NSInteger)cachedFailSt
                                                 userInfo:nil] retain];
                if (error) {
                    *error = _compileError;
                }
                return NO;
            }

            uint64_t shT0Ns = 0ULL;
            if (!bin) {
                struct timespec sh_ts0;
                clock_gettime(CLOCK_MONOTONIC, &sh_ts0);
                shT0Ns = (uint64_t)sh_ts0.tv_sec * 1000000000ULL + (uint64_t)sh_ts0.tv_nsec;
            }
            if (bin) {
                _ownsCompiledBin = NO;
                _shaderBO = cachedBO ? m2a_bo_retain(cachedBO) : NULL;
            } else {
                if (!bin && st->shader_pack) {
                    if (m2a_shader_pack_lookup(st->shader_pack, _bitCodeHash,
                                               gpu_id, chip_id, M2A_SHADER_CACHE_ABI_VER,
                                               &st->hw_limits, &bin) == M2A_OK && bin) {
                        atomic_fetch_add_explicit(&st->compile_hits, 1u, memory_order_relaxed);
                    }
                }
                if (!bin && st->shader_cache_dir[0] != '\0') {
                    m2a_status_t cst_lkp = m2a_shader_cache_lookup(st->shader_cache_dir, _bitCodeHash,
                                                                   gpu_id, chip_id, M2A_SHADER_CACHE_ABI_VER,
                                                                   &st->hw_limits, &bin);
                    if (cst_lkp == M2A_ERR_UNSUPPORTED) {
                        st->shader_cache_dir[0] = '\0';
                    } else if (cst_lkp == M2A_OK && bin) {
                        atomic_fetch_add_explicit(&st->compile_hits, 1u, memory_order_relaxed);
                    }
                }
                if (!bin && st->shader_cache_dir[0] != '\0') {
                    int32_t cachedNegFailSt = -1;
                    char cachedNegFn[64];
                    char cachedNegErr[128];
                    memset(cachedNegFn, 0, sizeof(cachedNegFn));
                    memset(cachedNegErr, 0, sizeof(cachedNegErr));
                    m2a_status_t neg_lkp = m2a_shader_cache_lookup_fail(
                        st->shader_cache_dir, _bitCodeHash, gpu_id, chip_id,
                        M2A_SHADER_CACHE_ABI_VER, &cachedNegFailSt,
                        cachedNegFn, sizeof(cachedNegFn),
                        cachedNegErr, sizeof(cachedNegErr));
                    if (neg_lkp == M2A_ERR_UNSUPPORTED) {
                        st->shader_cache_dir[0] = '\0';
                    } else if (neg_lkp == M2A_OK) {
                        atomic_fetch_add_explicit(&st->compile_hits, 1u, memory_order_relaxed);
                        (void)m2a_mem_cache_store_locked(st, _bitCodeHash, NULL, NULL,
                                                         true, false, cachedNegFailSt);
                        pthread_mutex_unlock(&st->compiler_lock);
                        const char *fnName = (cachedNegFn[0] != '\0')
                                                 ? cachedNegFn
                                                 : (fnUtf8 ? fnUtf8 : "-");
                        const char *errMsg = (cachedNegErr[0] != '\0') ? cachedNegErr : "-";
                        char cerrLine[200];
                        snprintf(cerrLine, sizeof(cerrLine),
                                 "M2A_CERR_CACHED pid=%d fn=%.40s st=%d err=%.96s",
                                 (int)getpid(), fnName, (int)cachedNegFailSt, errMsg);
                        m2a_plugin_diag_note(_device, "CF", fnName, errMsg, cerrLine);
                        _compileFailed = YES;
                        _needsLinkedFunctions = NO;
                        _compileError = [[NSError errorWithDomain:@"com.metal2adreno.compiler"
                                                             code:(NSInteger)cachedNegFailSt
                                                         userInfo:nil] retain];
                        if (error) {
                            *error = _compileError;
                        }
                        return NO;
                    }
                }

                if (!bin) {
                    char errBuf[256];
                    memset(errBuf, 0, sizeof(errBuf));
                    uint32_t nlinked = _linkedFunctions ? (uint32_t)[_linkedFunctions count] : 0u;
                    struct m2a_linked_fn_desc *larr = NULL;
                    if (nlinked > 0u) {
                        larr = (struct m2a_linked_fn_desc *)calloc(nlinked, sizeof(*larr));
                        if (larr) {
                            uint32_t li = 0u;
                            for (M2AFunction *lf in _linkedFunctions) {
                                M2ALibrary *llib = [lf library];
                                NSData *ldata = llib ? [llib libraryData] : nil;
                                if (!ldata || [ldata length] < 4u) {
                                    continue;
                                }
                                larr[li].linked_name   = [lf name] ? [[lf name] UTF8String] : NULL;
                                larr[li].source_name   = [lf sourceName] ? [[lf sourceName] UTF8String]
                                                                         : larr[li].linked_name;
                                larr[li].metallib_data = [ldata bytes];
                                larr[li].metallib_size = (size_t)[ldata length];
                                larr[li].fc_values     = [lf fcValues];
                                larr[li].num_fc        = [lf fcCount];
                                li++;
                            }
                            nlinked = li;
                        } else {
                            nlinked = 0u;
                        }
                    }
#ifdef __APPLE__
                    qos_class_t savedQos = QOS_CLASS_UNSPECIFIED;
                    int savedRel = 0;
                    bool loweredQos = false;
                    if (!m2a_res_is_backboardd() &&
                        pthread_get_qos_class_np(pthread_self(), &savedQos, &savedRel) == 0 &&
                        (savedQos == QOS_CLASS_USER_INTERACTIVE ||
                         savedQos == QOS_CLASS_USER_INITIATED ||
                         savedQos == QOS_CLASS_DEFAULT)) {
                        if (pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0) == 0) {
                            loweredQos = true;
                        }
                    }
#endif
                    uint64_t t0 = m2a_mono_us_now();
                    m2a_status_t cst =
                        (nlinked > 0u && larr)
                            ? m2a_compile_metallib_fn_linked(st->compiler_ctx, bytes, byteLen,
                                                             fnUtf8, _fcValues, _fcCount,
                                                             larr, nlinked, &bin,
                                                             errBuf, sizeof(errBuf))
                            : m2a_compile_metallib_fn(st->compiler_ctx, bytes, byteLen,
                                                      fnUtf8, _fcValues, _fcCount,
                                                      &bin, errBuf, sizeof(errBuf));
                    uint64_t dt = m2a_mono_us_now() - t0;
#ifdef __APPLE__
                    if (loweredQos) {
                        (void)pthread_set_qos_class_self_np(savedQos, savedRel);
                    }
#endif
                    free(larr);
                    atomic_fetch_add_explicit(&st->compile_calls, 1u, memory_order_relaxed);
                    atomic_fetch_add_explicit(&st->compile_total_us, dt, memory_order_relaxed);
                    if (dt > (uint64_t)atomic_load_explicit(&st->compile_max_us, memory_order_relaxed)) {
                        pthread_mutex_lock(&st->perf_lock);
                        if (dt > (uint64_t)atomic_load_explicit(&st->compile_max_us, memory_order_relaxed)) {
                            atomic_store_explicit(&st->compile_max_us, dt, memory_order_relaxed);
                            snprintf(st->compile_max_name, sizeof(st->compile_max_name),
                                     "%s", fnUtf8 ? fnUtf8 : "-");
                        }
                        pthread_mutex_unlock(&st->perf_lock);
                    }
                    if (cst != M2A_OK || !bin) {
                        bool needsLink = (strstr(errBuf, "MTL_VISIBLE_FN_REF") != NULL);
                        bool hasLinked = (_linkedFunctions && [_linkedFunctions count] > 0u);
                        (void)m2a_mem_cache_store_locked(st, _bitCodeHash, NULL, NULL,
                                                         true, needsLink, (int32_t)cst);
                        if (st->shader_cache_dir[0] != '\0' &&
                            (!needsLink || hasLinked) &&
                            cst != M2A_ERR_NO_MEM && cst != M2A_ERR_IO) {
                            (void)m2a_shader_cache_store_fail(st->shader_cache_dir, _bitCodeHash,
                                                              gpu_id, chip_id,
                                                              M2A_SHADER_CACHE_ABI_VER,
                                                              (int32_t)cst, fnUtf8, errBuf);
                        }
                        pthread_mutex_unlock(&st->compiler_lock);
                        m2a_plugin_maybe_log_perf(_device);
                        _compileFailed = YES;
                        _needsLinkedFunctions = needsLink ? YES : NO;
                        if (!needsLink || hasLinked) {
                            m2a_plugin_diag_compile_fail(_device,
                                                         fnUtf8 ? fnUtf8 : "COMPILE_FAILED",
                                                         (int64_t)cst, (uint64_t)byteLen);
                            if (errBuf[0] != '\0') {
                                char cerrLine[192];
                                snprintf(cerrLine, sizeof(cerrLine),
                                         "M2A_CERR pid=%d fn=%.40s st=%d err=%.96s",
                                         (int)getpid(), fnUtf8 ? fnUtf8 : "-", (int)cst, errBuf);
                                m2a_plugin_diag_note(_device, "CE",
                                                     fnUtf8 ? fnUtf8 : "-", errBuf, cerrLine);
                            }
                        }
                        _compileError = [[NSError errorWithDomain:@"com.metal2adreno.compiler"
                                                             code:(NSInteger)cst
                                                         userInfo:nil] retain];
                        if (error) {
                            *error = _compileError;
                        }
                        return NO;
                    }
                    if (st->shader_cache_dir[0] != '\0') {
                        (void)m2a_shader_cache_store(st->shader_cache_dir, _bitCodeHash,
                                                     M2A_SHADER_CACHE_ABI_VER, bin);
                    }
                }

                if (bin->code && bin->code_bytes > 0u) {
                    if (m2a_bo_alloc(st->core_dev, (uint64_t)bin->code_bytes,
                                     M2A_BO_SHADER | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                                     true, &_shaderBO) == M2A_OK &&
                        _shaderBO) {
                        void *dst = m2a_bo_cpu_map(_shaderBO);
                        if (dst) {
                            memcpy(dst, bin->code, bin->code_bytes);
                            m2a_bo_sync_cache(_shaderBO, 0ULL, (uint64_t)bin->code_bytes, M2A_CACHE_CLEAN);
                        }
                    }
                }

                _ownsCompiledBin = YES;
                if (_shaderBO &&
                    m2a_mem_cache_store_locked(st, _bitCodeHash, bin, _shaderBO,
                                               false, false, 0)) {
                    _ownsCompiledBin = NO;
                }
            }
            pthread_mutex_unlock(&st->compiler_lock);
            if (shT0Ns != 0ULL) {
                m2a_plugin_log_bb_stall(_device, "sh_load", shT0Ns,
                                        bin ? (uint64_t)bin->code_bytes : 0ULL, 2000ULL);
            }
            m2a_plugin_maybe_log_perf(_device);

            _compiledBin = bin;
            _shaderBytes = bin->code_bytes;
            if (bin->stage == M2A_SHADER_STAGE_VERTEX) {
                _functionType = MTLFunctionTypeVertex;
            } else if (bin->stage == M2A_SHADER_STAGE_FRAGMENT) {
                _functionType = MTLFunctionTypeFragment;
            } else if (bin->stage == M2A_SHADER_STAGE_COMPUTE) {
                _functionType = MTLFunctionTypeKernel;
            }
            return (_shaderBO != NULL);
        }
#endif

        /* Precompiled raw ISA or graceful fallback when compiler is disabled / no AIR payload. */
        if (bytes && byteLen >= M2A_SHADER_ALIGN && !m2a_data_is_air_container(bytes, byteLen)) {
            uint32_t alignedBytes = (uint32_t)((byteLen + (M2A_SHADER_ALIGN - 1u)) &
                                               ~(size_t)(M2A_SHADER_ALIGN - 1u));
            if (m2a_bo_alloc(st->core_dev, (uint64_t)alignedBytes,
                             M2A_BO_SHADER | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                             true, &_shaderBO) == M2A_OK &&
                _shaderBO) {
                void *dst = m2a_bo_cpu_map(_shaderBO);
                if (dst) {
                    memset(dst, 0, alignedBytes);
                    memcpy(dst, bytes, byteLen);
                    m2a_bo_sync_cache(_shaderBO, 0ULL, (uint64_t)alignedBytes, M2A_CACHE_CLEAN);
                    _shaderBytes = alignedBytes;
                    return YES;
                }
            }
        }

        _shaderBO = m2a_alloc_fallback_shader_bo(st->core_dev);
        _shaderBytes = _shaderBO ? M2A_SHADER_ALIGN : 0u;
        return (_shaderBO != NULL);
    }
}

- (BOOL)needsLinkedFunctions { return _needsLinkedFunctions; }
- (struct m2a_bo *)shaderBO { return _shaderBO; }
- (uint32_t)shaderBytes { return _shaderBytes; }
#ifdef M2A_ENABLE_COMPILER
- (const struct m2a_shader_bin *)compiledBin { return _compiledBin; }
- (uint32_t)fcCount { return _fcCount; }
- (const struct m2a_fc_value *)fcValues { return _fcValues; }
#endif

- (NSString *)name { return _name; }
- (NSString *)sourceName { return _sourceName; }
- (M2ALibrary *)library { return _library; }
- (MTLFunctionType)functionType { return _functionType; }
- (NSUInteger)patchType { return 0u; }
- (NSInteger)patchControlPointCount { return 0; }
- (NSArray *)vertexAttributes { return [NSArray array]; }
- (NSArray *)stageInputAttributes { return [NSArray array]; }
- (NSMutableDictionary *)functionConstantsDictionary { return [NSMutableDictionary dictionary]; }
- (const void *)bitCodeHash { return _bitCodeHash; }
- (MTLFunctionOptions)options { return 0u; }

- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex {
    return [[M2AArgumentEncoder alloc] initWithDevice:_device bufferIndex:bufferIndex];
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
                                                reflection:(MTLAutoreleasedArgument *)reflection {
    if (reflection) {
        *reflection = nil;
    }
    return [[M2AArgumentEncoder alloc] initWithDevice:_device bufferIndex:bufferIndex];
}
#pragma clang diagnostic pop

@end

/* --------------------------------------------------------------------------
 * Pipelines, Sampler, DepthStencil
 * -------------------------------------------------------------------------- */

static enum a7xx_compare_op m2a_a7xx_cmp_from_mtl(NSUInteger cmp) {
    switch (cmp) {
    case MTLCompareFunctionNever:
        return A7XX_CMP_NEVER;
    case MTLCompareFunctionLess:
        return A7XX_CMP_LESS;
    case MTLCompareFunctionEqual:
        return A7XX_CMP_EQUAL;
    case MTLCompareFunctionLessEqual:
        return A7XX_CMP_LEQUAL;
    case MTLCompareFunctionGreater:
        return A7XX_CMP_GREATER;
    case MTLCompareFunctionNotEqual:
        return A7XX_CMP_NEQUAL;
    case MTLCompareFunctionGreaterEqual:
        return A7XX_CMP_GEQUAL;
    default:
        return A7XX_CMP_ALWAYS;
    }
}

#ifdef M2A_ENABLE_COMPILER
static struct m2a_bo *m2a_alloc_driver_params_bo(struct m2a_device *dev,
                                                 bool is_fs,
                                                 bool double_threadsize) {
    if (!dev) {
        return NULL;
    }
    struct m2a_bo *bo = NULL;
    if (m2a_bo_alloc(dev, 64ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, true, &bo) != M2A_OK ||
        !bo) {
        return NULL;
    }
    uint32_t *dw = (uint32_t *)m2a_bo_cpu_map(bo);
    if (dw) {
        memset(dw, 0, 64u);
        if (is_fs) {
            dw[0] = double_threadsize ? 128u : 64u;
        }
        m2a_bo_sync_cache(bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);
    }
    return bo;
}

static struct m2a_bo *m2a_alloc_pvtmem_bo(struct m2a_device *dev, uint32_t pvtmem_bytes,
                                          uint32_t *out_per_fiber, uint32_t *out_per_sp) {
    if (!dev || pvtmem_bytes == 0u) {
        return NULL;
    }
    uint32_t aligned = (pvtmem_bytes + 511u) & ~511u;
    if (aligned < 512u) {
        aligned = 512u;
    }
    uint32_t per_fiber = 512u;
    while (per_fiber < aligned && per_fiber < 0x80000000u) {
        per_fiber <<= 1;
    }
    /* Adreno 750: fibers_per_sp = 4096 (128 * 2 * 16), num_sp_cores = 6. */
    uint32_t sp_count = 6u;
    uint32_t fibers_per_sp = 4096u;
    uint32_t per_sp = (per_fiber * fibers_per_sp + 4095u) & ~4095u;
    uint64_t total = (uint64_t)sp_count * (uint64_t)per_sp;
    struct m2a_bo *bo = NULL;
    if (m2a_bo_alloc(dev, total, M2A_BO_GPU_READ_WRITE, false, &bo) != M2A_OK || !bo) {
        return NULL;
    }
    if (out_per_fiber) {
        *out_per_fiber = per_fiber;
    }
    if (out_per_sp) {
        *out_per_sp = per_sp;
    }
    return bo;
}
#endif

@implementation M2ARenderPipelineState

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLRenderPipelineDescriptor *)descriptor {
    return [self initWithDevice:device descriptor:descriptor error:NULL];
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLRenderPipelineDescriptor *)descriptor
                         error:(NSError **)error {
    self = [super initWithDevice:device];
    if (self) {
        _maxTotalThreadsPerThreadgroup = 1024u;
        _gpuResourceID = m2a_plugin_next_trace_id();
        if (descriptor && descriptor.label) {
            [self setLabel:descriptor.label];
        }

        if (descriptor && descriptor.vertexFunction &&
            [descriptor.vertexFunction isKindOfClass:[M2AFunction class]]) {
            _vertexFunction = [(M2AFunction *)descriptor.vertexFunction retain];
        }
        if (descriptor && descriptor.fragmentFunction &&
            [descriptor.fragmentFunction isKindOfClass:[M2AFunction class]]) {
            _fragmentFunction = [(M2AFunction *)descriptor.fragmentFunction retain];
        }

        NSArray *fragLinkedArr = nil;
        NSArray *vertLinkedArr = nil;
        if (descriptor) {
            id fragLinked = [descriptor respondsToSelector:@selector(fragmentLinkedFunctions)]
                                ? ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(fragmentLinkedFunctions))
                                : nil;
            id vertLinked = [descriptor respondsToSelector:@selector(vertexLinkedFunctions)]
                                ? ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(vertexLinkedFunctions))
                                : nil;
            fragLinkedArr = m2a_collect_linked_functions(fragLinked);
            vertLinkedArr = m2a_collect_linked_functions(vertLinked);
        }

        if (vertLinkedArr && [vertLinkedArr count] > 0u && _vertexFunction) {
            M2AFunction *linkedVs = [_vertexFunction newLinkedFunctionWithLinkedFunctions:vertLinkedArr
                                                                                    error:error];
            [vertLinkedArr release];
            vertLinkedArr = nil;
            if (!linkedVs) {
                [fragLinkedArr release];
                [self release];
                return nil;
            }
            [_vertexFunction release];
            _vertexFunction = linkedVs;
        } else {
            [vertLinkedArr release];
            if (_vertexFunction && ![_vertexFunction ensureCompiledWithError:error]) {
                [fragLinkedArr release];
                [self release];
                return nil;
            }
        }

        if (fragLinkedArr && [fragLinkedArr count] > 0u && _fragmentFunction) {
            M2AFunction *linkedFs = [_fragmentFunction newLinkedFunctionWithLinkedFunctions:fragLinkedArr
                                                                                      error:error];
            [fragLinkedArr release];
            fragLinkedArr = nil;
            if (!linkedFs) {
                [self release];
                return nil;
            }
            [_fragmentFunction release];
            _fragmentFunction = linkedFs;
        } else {
            [fragLinkedArr release];
            if (_fragmentFunction && ![_fragmentFunction ensureCompiledWithError:error]) {
                [self release];
                return nil;
            }
        }

        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
        for (uint32_t b = 0u; b < 31u; b++) {
            _mtlVbToVfd[b] = -1;
            _mtlVbStrides[b] = 0u;
        }
        _vsNullTexIdx = -1;
        _fsNullTexIdx = -1;
        struct a7xx_graphics_pipeline_desc pd;
        memset(&pd, 0, sizeof(pd));
        pd.prim_type = A7XX_PRIM_TRILIST;
        pd.mrt_count = 1u;
        pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
        pd.chip = (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL;

        struct a7xx_blend_desc bd;
        memset(&bd, 0, sizeof(bd));
        bd.mrt_count = 1u;
        bd.sample_mask = 0xffffu;
        bd.attachments[0].write_mask = 0xfu;

        if (descriptor) {
            uint32_t maxMrt = 0u;
            if (descriptor.colorAttachments) {
                for (uint32_t m = 0u; m < M2A_A7XX_MAX_MRTS; m++) {
                    MTLRenderPipelineColorAttachmentDescriptor *ca =
                        [descriptor.colorAttachments objectAtIndexedSubscript:m];
                    if (ca && ca.pixelFormat != MTLPixelFormatInvalid) {
                        pd.mrt_formats[m] = m2a_a7xx_format_from_mtl(ca.pixelFormat);
                        maxMrt = m + 1u;
                    }
                    if (ca) {
                        bd.attachments[m].blend_enable = ca.blendingEnabled ? true : false;
                        bd.attachments[m].src_color = m2a_blend_factor_from_mtl(ca.sourceRGBBlendFactor);
                        bd.attachments[m].dst_color = m2a_blend_factor_from_mtl(ca.destinationRGBBlendFactor);
                        bd.attachments[m].color_op = m2a_blend_op_from_mtl(ca.rgbBlendOperation);
                        bd.attachments[m].src_alpha = m2a_blend_factor_from_mtl(ca.sourceAlphaBlendFactor);
                        bd.attachments[m].dst_alpha = m2a_blend_factor_from_mtl(ca.destinationAlphaBlendFactor);
                        bd.attachments[m].alpha_op = m2a_blend_op_from_mtl(ca.alphaBlendOperation);
                        uint8_t wm = m2a_write_mask_from_mtl(ca.writeMask);
                        if (ca.pixelFormat != MTLPixelFormatInvalid) {
                            if (ca.writeMask == MTLColorWriteMaskNone) {
                                bd.attachments[m].write_mask = 0u;
                                bd.attachments[m].write_mask_none = true;
                            } else {
                                bd.attachments[m].write_mask = wm;
                                bd.attachments[m].write_mask_none = false;
                            }
                        } else {
                            bd.attachments[m].write_mask = 0u;
                            bd.attachments[m].write_mask_none = true;
                        }
                    }
                }
                pd.mrt_count = maxMrt;
                bd.mrt_count = maxMrt;
            }
            if (descriptor.rasterSampleCount > 1u && !m2a_plugin_single_sample_enabled()) {
                pd.samples = (uint32_t)descriptor.rasterSampleCount;
            }
            bd.alpha_to_coverage = descriptor.alphaToCoverageEnabled ? true : false;
        }

        if (_vertexFunction) {
            const char *vn = [_vertexFunction name] ? [[_vertexFunction name] UTF8String] : NULL;
            if (vn) {
                snprintf(_vsNameBuf, sizeof(_vsNameBuf), "%s", vn);
            }
            pd.vs.shader_bo = [_vertexFunction shaderBO];
            pd.vs.shader_bytes = [_vertexFunction shaderBytes];
            pd.vs.full_regs = 2u;
            pd.vs.merged_regs = true;
            pd.vs.vertexid_regid = M2A_A7XX_REG_INVALID;
            pd.vs.instanceid_regid = M2A_A7XX_REG_INVALID;
#ifdef M2A_ENABLE_COMPILER
            const struct m2a_shader_bin *vsBin = [_vertexFunction compiledBin];
            if (vsBin) {
                a7xx_vs_desc_apply_shader_bin(&pd.vs, vsBin);
                if (vsBin->driver_params_ubo_idx >= 0 && vsBin->driver_params_ubo_size > 0u &&
                    st && st->core_dev) {
                    struct m2a_bo *dp = m2a_alloc_driver_params_bo(st->core_dev, false, false);
                    if (dp) {
                        _auxBOs[0] = dp;
                        pd.vs.driver_params_bo = dp;
                    }
                }
                if (vsBin->pvtmem_bytes > 0u && st && st->core_dev) {
                    struct m2a_bo *pbo = m2a_alloc_pvtmem_bo(st->core_dev, vsBin->pvtmem_bytes,
                                                             &pd.vs.pvtmem_per_fiber,
                                                             &pd.vs.pvtmem_per_sp);
                    if (pbo) {
                        _auxBOs[2] = pbo;
                        pd.vs.pvtmem_bo = pbo;
                    }
                }
                _vsUsesTex = pd.vs.uses_bindless_tex;
                _vsUsesSamp = pd.vs.uses_bindless_samp;
                _vsUsesUbo = pd.vs.uses_bindless_ubo;
                _vsUsesIbo = pd.vs.uses_bindless_ibo;
                _vsUsesBuf = _vsUsesUbo || _vsUsesIbo;
                _vsNumTex = vsBin->num_textures;
                _vsNumImages = vsBin->num_images;
                _vsNumUbos = vsBin->num_ubos;
                _vsNumSsbos = vsBin->num_ssbos;
                _vsNullTexIdx = vsBin->null_texture_index;
                _vsInlineSampCount = vsBin->inline_sampler_count > M2A_MAX_INLINE_SAMPLERS
                                         ? M2A_MAX_INLINE_SAMPLERS : vsBin->inline_sampler_count;
                for (uint32_t k = 0u; k < _vsInlineSampCount; k++) {
                    _vsInlineSamps[k] = vsBin->inline_samplers[k];
                }
            }
#endif
        }

        if (_fragmentFunction) {
            const char *fn = [_fragmentFunction name] ? [[_fragmentFunction name] UTF8String] : NULL;
            if (fn) {
                snprintf(_fsNameBuf, sizeof(_fsNameBuf), "%s", fn);
            }
            pd.fs.shader_bo = [_fragmentFunction shaderBO];
            pd.fs.shader_bytes = [_fragmentFunction shaderBytes];
            pd.fs.full_regs = 2u;
            pd.fs.merged_regs = true;
            for (uint32_t i = 0u; i < 7u; i++) {
                pd.fs.ij_regid[i] = M2A_A7XX_REG_INVALID;
            }
            pd.fs.coord_regid = M2A_A7XX_REG_INVALID;
            pd.fs.zwcoord_regid = M2A_A7XX_REG_INVALID;
            pd.fs.face_regid = M2A_A7XX_REG_INVALID;
            pd.fs.samp_id_regid = M2A_A7XX_REG_INVALID;
            pd.fs.smask_in_regid = M2A_A7XX_REG_INVALID;
            for (uint32_t i = 0u; i < M2A_A7XX_MAX_MRTS; i++) {
                pd.fs.mrt_regid[i] = M2A_A7XX_REG_INVALID;
            }
            pd.fs.mrt_regid[0] = 0u;
            pd.fs.posz_regid = M2A_A7XX_REG_INVALID;
#ifdef M2A_ENABLE_COMPILER
            const struct m2a_shader_bin *fsBin = [_fragmentFunction compiledBin];
            if (fsBin) {
                bool usesFb = false;
                a7xx_fs_desc_apply_shader_bin(&pd.fs, fsBin, &usesFb);
                if (usesFb) {
                    _usesFramebufferFetch = YES;
                }
                if (fsBin->driver_params_ubo_idx >= 0 && fsBin->driver_params_ubo_size > 0u &&
                    st && st->core_dev) {
                    struct m2a_bo *dp = m2a_alloc_driver_params_bo(st->core_dev, true, fsBin->double_threadsize);
                    if (dp) {
                        _auxBOs[1] = dp;
                        pd.fs.driver_params_bo = dp;
                    }
                }
                if (fsBin->pvtmem_bytes > 0u && st && st->core_dev) {
                    struct m2a_bo *pbo = m2a_alloc_pvtmem_bo(st->core_dev, fsBin->pvtmem_bytes,
                                                             &pd.fs.pvtmem_per_fiber,
                                                             &pd.fs.pvtmem_per_sp);
                    if (pbo) {
                        _auxBOs[3] = pbo;
                        pd.fs.pvtmem_bo = pbo;
                    }
                }
                _fsUsesTex = pd.fs.uses_bindless_tex;
                _fsUsesSamp = pd.fs.uses_bindless_samp;
                _fsUsesUbo = pd.fs.uses_bindless_ubo;
                _fsUsesIbo = pd.fs.uses_bindless_ibo;
                _fsUsesBuf = _fsUsesUbo || _fsUsesIbo;
                _fsNumTex = fsBin->num_textures;
                _fsNumImages = fsBin->num_images;
                _fsNumUbos = fsBin->num_ubos;
                _fsNumSsbos = fsBin->num_ssbos;
                _fsNullTexIdx = fsBin->null_texture_index;
                _fsInlineSampCount = fsBin->inline_sampler_count > M2A_MAX_INLINE_SAMPLERS
                                         ? M2A_MAX_INLINE_SAMPLERS : fsBin->inline_sampler_count;
                for (uint32_t k = 0u; k < _fsInlineSampCount; k++) {
                    _fsInlineSamps[k] = fsBin->inline_samplers[k];
                }
                _fsCodeBytes = fsBin->code_bytes;
                _fsPvtBytes = fsBin->pvtmem_bytes;
                _fsFullRegs = (uint16_t)fsBin->full_regs;
                _fsHalfRegs = (uint16_t)fsBin->half_regs;
                _fsMetaFlags = (uint8_t)((fsBin->double_threadsize ? 1u : 0u) |
                                         (fsBin->early_preamble ? 2u : 0u) |
                                         (fsBin->uses_fbfetch ? 4u : 0u));
            }
#endif
        }

        if (pd.vs.shader_bo && pd.fs.shader_bo) {
            if (a7xx_graphics_pipeline_bake(&_hwPipeline, &pd) == M2A_OK) {
                (void)m2a_plugin_alloc_cso_state(device, _hwPipeline.prog_blob,
                                                 _hwPipeline.prog_dwords,
                                                 &_hwPipeline.state_bo,
                                                 &_hwPipeline.state_iova,
                                                 &_hwPipeline.state_dwords);
                _hasHwPipeline = YES;
            }
        }

        if (a7xx_blend_cso_bake(&_hwBlend, &bd) == M2A_OK) {
            (void)m2a_plugin_alloc_cso_state(device, _hwBlend.pm4_blob,
                                             _hwBlend.pm4_dwords,
                                             &_hwBlend.state_bo,
                                             &_hwBlend.state_iova,
                                             &_hwBlend.state_dwords);
            _hasHwBlend = YES;
        }
        _hwBlendDesc = bd;
        _mrtCount = pd.mrt_count;
        _samples = pd.samples ? pd.samples : 1u;
        for (uint32_t m = 0u; m < M2A_A7XX_MAX_MRTS; m++) {
            _mrtFormats[m] = pd.mrt_formats[m];
        }

        struct a7xx_vertex_input_desc vid;
        memset(&vid, 0, sizeof(vid));
        if (descriptor && descriptor.vertexDescriptor) {
            MTLVertexDescriptor *vd = descriptor.vertexDescriptor;
            BOOL usedBuf[31];
            memset(usedBuf, 0, sizeof(usedBuf));
            BOOL hasHighBuf = NO;

            if (vd.layouts) {
                for (uint32_t b = 0u; b < 31u; b++) {
                    MTLVertexBufferLayoutDescriptor *lay = [vd.layouts objectAtIndexedSubscript:b];
                    if (lay && lay.stride != MTLBufferLayoutStrideDynamic) {
                        _mtlVbStrides[b] = (uint32_t)lay.stride;
                    }
                }
            }
            if (vd.attributes) {
                for (uint32_t a = 0u; a < M2A_A7XX_MAX_VERTEX_ATTRS; a++) {
                    MTLVertexAttributeDescriptor *attr = [vd.attributes objectAtIndexedSubscript:a];
                    if (!attr || attr.format == MTLVertexFormatInvalid || attr.bufferIndex >= 31u) {
                        continue;
                    }
                    if (m2a_vtx_format_from_mtl(attr.format) == M2A_FMT_NONE) {
                        continue;
                    }
                    usedBuf[attr.bufferIndex] = YES;
                    if (attr.bufferIndex >= M2A_A7XX_MAX_VERTEX_ATTRS) {
                        hasHighBuf = YES;
                    }
                }
            }

            if (!hasHighBuf) {
                uint32_t maxB = 0u;
                for (uint32_t b = 0u; b < M2A_A7XX_MAX_VERTEX_ATTRS; b++) {
                    if (usedBuf[b]) {
                        _mtlVbToVfd[b] = (int8_t)b;
                        maxB = b + 1u;
                    }
                }
                vid.binding_count = maxB;
                for (uint32_t b = 0u; b < maxB; b++) {
                    MTLVertexBufferLayoutDescriptor *lay =
                        vd.layouts ? [vd.layouts objectAtIndexedSubscript:b] : nil;
                    BOOL isConst = (lay && lay.stepFunction == MTLVertexStepFunctionConstant);
                    vid.bindings[b].stride = isConst ? 0u : _mtlVbStrides[b];
                    vid.bindings[b].instanced = (lay && lay.stepFunction == MTLVertexStepFunctionPerInstance);
                    vid.bindings[b].step_rate = (vid.bindings[b].instanced && lay.stepRate > 0u)
                                                    ? (uint32_t)lay.stepRate
                                                    : 1u;
                }
            } else {
                uint32_t vfdSlot = 0u;
                for (uint32_t b = 0u; b < 31u && vfdSlot < M2A_A7XX_MAX_VERTEX_ATTRS; b++) {
                    if (!usedBuf[b]) {
                        continue;
                    }
                    _mtlVbToVfd[b] = (int8_t)vfdSlot;
                    MTLVertexBufferLayoutDescriptor *lay =
                        vd.layouts ? [vd.layouts objectAtIndexedSubscript:b] : nil;
                    BOOL isConst = (lay && lay.stepFunction == MTLVertexStepFunctionConstant);
                    vid.bindings[vfdSlot].stride = isConst ? 0u : _mtlVbStrides[b];
                    vid.bindings[vfdSlot].instanced = (lay && lay.stepFunction == MTLVertexStepFunctionPerInstance);
                    vid.bindings[vfdSlot].step_rate = (vid.bindings[vfdSlot].instanced && lay.stepRate > 0u)
                                                          ? (uint32_t)lay.stepRate
                                                          : 1u;
                    vfdSlot++;
                }
                vid.binding_count = vfdSlot;
            }

            if (vd.attributes) {
                for (uint32_t a = 0u; a < M2A_A7XX_MAX_VERTEX_ATTRS; a++) {
                    MTLVertexAttributeDescriptor *attr = [vd.attributes objectAtIndexedSubscript:a];
                    if (!attr || attr.format == MTLVertexFormatInvalid || attr.bufferIndex >= 31u) {
                        continue;
                    }
                    enum a7xx_pixel_format afmt = m2a_vtx_format_from_mtl(attr.format);
                    int8_t vfdSlot = _mtlVbToVfd[attr.bufferIndex];
                    if (afmt == M2A_FMT_NONE || vfdSlot < 0 ||
                        vid.attrib_count >= M2A_A7XX_MAX_VERTEX_ATTRS) {
                        continue;
                    }
                    vid.attribs[vid.attrib_count].location = a;
                    vid.attribs[vid.attrib_count].binding = (uint32_t)vfdSlot;
                    vid.attribs[vid.attrib_count].format = afmt;
                    vid.attribs[vid.attrib_count].offset = (uint32_t)attr.offset;
                    vid.attrib_count++;
                }
            }
        }
        if (a7xx_vertex_input_cso_bake(&_hwVertexInput, &vid) == M2A_OK) {
            (void)m2a_plugin_alloc_cso_state(device, _hwVertexInput.pm4_blob,
                                             _hwVertexInput.pm4_dwords,
                                             &_hwVertexInput.state_bo,
                                             &_hwVertexInput.state_iova,
                                             &_hwVertexInput.state_dwords);
            _hasHwVertexInput = YES;
        }
        _hwVertexInputDesc = vid;

#ifdef M2A_ENABLE_COMPILER
        uint32_t vsInlCnt = _vsInlineSampCount;
        uint32_t fsInlCnt = _fsInlineSampCount;
#else
        uint32_t vsInlCnt = 0u;
        uint32_t fsInlCnt = 0u;
#endif
        BOOL vsNeedS = (_vsUsesSamp || vsInlCnt > 0u);
        BOOL fsNeedS = (_fsUsesSamp || fsInlCnt > 0u);
        if (vsNeedS || fsNeedS) {
            if (st && st->core_dev) {
                uint32_t maxSlot = 0u;
                uint32_t vsMaxS = 15u;
                uint32_t fsMaxS = 15u;
                if (vsNeedS) {
#ifdef M2A_ENABLE_COMPILER
                    for (uint32_t k = 0u; k < vsInlCnt; k++) {
                        if (_vsInlineSamps[k].slot > vsMaxS) {
                            vsMaxS = _vsInlineSamps[k].slot;
                        }
                    }
#endif
                    if (vsMaxS >= 32u) vsMaxS = 31u;
                    maxSlot = M2A_STAGE_SAMP_BASE_VS + vsMaxS;
                }
                if (fsNeedS) {
#ifdef M2A_ENABLE_COMPILER
                    for (uint32_t k = 0u; k < fsInlCnt; k++) {
                        if (_fsInlineSamps[k].slot > fsMaxS) {
                            fsMaxS = _fsInlineSamps[k].slot;
                        }
                    }
#endif
                    if (fsMaxS >= 32u) fsMaxS = 31u;
                    if (M2A_STAGE_SAMP_BASE_FS + fsMaxS > maxSlot) {
                        maxSlot = M2A_STAGE_SAMP_BASE_FS + fsMaxS;
                    }
                }
                if (maxSlot < M2A_STAGE_SAMP_SLOT_COUNT) {
                    uint32_t sampWords[M2A_STAGE_SAMP_SLOT_COUNT * 4u];
                    memset(sampWords, 0, (size_t)(maxSlot + 1u) * 16u);
                    uint32_t defSamp[4];
                    m2a_plugin_ensure_default_samp(st, defSamp);
                    if (vsNeedS) {
                        for (uint32_t s = 0u; s <= vsMaxS; s++) {
                            memcpy(&sampWords[(size_t)(M2A_STAGE_SAMP_BASE_VS + s) * 4u],
                                   defSamp, sizeof(defSamp));
                        }
                    }
                    if (fsNeedS) {
                        for (uint32_t s = 0u; s <= fsMaxS; s++) {
                            memcpy(&sampWords[(size_t)(M2A_STAGE_SAMP_BASE_FS + s) * 4u],
                                   defSamp, sizeof(defSamp));
                        }
                    }
#ifdef M2A_ENABLE_COMPILER
                    for (uint32_t k = 0u; k < vsInlCnt; k++) {
                        uint32_t slot = M2A_STAGE_SAMP_BASE_VS + _vsInlineSamps[k].slot;
                        if (slot <= maxSlot) {
                            m2a_plugin_pack_inline_sampler(st ? st->core_dev : NULL, &_vsInlineSamps[k],
                                                           &sampWords[(size_t)slot * 4u]);
                        }
                    }
                    for (uint32_t k = 0u; k < fsInlCnt; k++) {
                        uint32_t slot = M2A_STAGE_SAMP_BASE_FS + _fsInlineSamps[k].slot;
                        if (slot <= maxSlot) {
                            m2a_plugin_pack_inline_sampler(st ? st->core_dev : NULL, &_fsInlineSamps[k],
                                                           &sampWords[(size_t)slot * 4u]);
                        }
                    }
#endif
                    uint64_t sampIOVA = 0ULL;
                    if (m2a_plugin_alloc_pso_state(device, sampWords, (maxSlot + 1u) * 4u,
                                                   &_prebakedSampBO, &sampIOVA) &&
                        _prebakedSampBO != NULL) {
                        _prebakedSampOff = sampIOVA - _prebakedSampBO->iova;
                    }
                }
            }
        }

        _allocatedSize = (_vertexFunction ? [_vertexFunction shaderBytes] : 0u) +
                         (_fragmentFunction ? [_fragmentFunction shaderBytes] : 0u);
    }
    return self;
}

- (void)dealloc {
    for (uint32_t i = 0u; i < 4u; i++) {
        if (_auxBOs[i]) {
            m2a_bo_release(_auxBOs[i]);
            _auxBOs[i] = NULL;
        }
    }
    [_vertexFunction release];
    _vertexFunction = nil;
    [_fragmentFunction release];
    _fragmentFunction = nil;
    [super dealloc];
}

- (M2AFunction *)vertexFunction { return _vertexFunction; }
- (M2AFunction *)fragmentFunction { return _fragmentFunction; }

- (const struct a7xx_graphics_pipeline *)hwPipeline {
    return _hasHwPipeline ? &_hwPipeline : NULL;
}

- (const struct a7xx_blend_cso *)hwBlend {
    return _hasHwBlend ? &_hwBlend : NULL;
}

- (const struct a7xx_vertex_input_cso *)hwVertexInput {
    return _hasHwVertexInput ? &_hwVertexInput : NULL;
}

- (const struct a7xx_blend_desc *)hwBlendDesc {
    return &_hwBlendDesc;
}

- (const struct a7xx_vertex_input_desc *)hwVertexInputDesc {
    return &_hwVertexInputDesc;
}

- (uint32_t)mrtCount { return _mrtCount; }
- (const enum a7xx_pixel_format *)mrtFormats { return _mrtFormats; }
- (uint32_t)pipelineSamples { return _samples; }

- (int8_t)vfdSlotForMtlBufferIndex:(NSUInteger)mtlIndex {
    return (mtlIndex < 31u) ? _mtlVbToVfd[mtlIndex] : -1;
}

- (uint32_t)strideForMtlBufferIndex:(NSUInteger)mtlIndex {
    return (mtlIndex < 31u) ? _mtlVbStrides[mtlIndex] : 0u;
}

- (BOOL)usesFramebufferFetch {
    return _usesFramebufferFetch;
}
- (BOOL)vsUsesBuf { return _vsUsesBuf; }
- (BOOL)fsUsesBuf { return _fsUsesBuf; }
- (BOOL)vsUsesTex { return _vsUsesTex; }
- (BOOL)fsUsesTex { return _fsUsesTex; }
- (BOOL)vsUsesSamp { return _vsUsesSamp; }
- (BOOL)fsUsesSamp { return _fsUsesSamp; }
- (uint32_t)vsNumTex { return _vsNumTex; }
- (uint32_t)fsNumTex { return _fsNumTex; }
- (uint32_t)vsNumImages { return _vsNumImages; }
- (uint32_t)fsNumImages { return _fsNumImages; }
- (int32_t)vsNullTexIdx { return _vsNullTexIdx; }
- (int32_t)fsNullTexIdx { return _fsNullTexIdx; }
#ifdef M2A_ENABLE_COMPILER
- (uint32_t)vsInlineSamplers:(const struct m2a_inline_sampler **)outSamps {
    if (outSamps) { *outSamps = _vsInlineSamps; }
    return _vsInlineSampCount;
}
- (uint32_t)fsInlineSamplers:(const struct m2a_inline_sampler **)outSamps {
    if (outSamps) { *outSamps = _fsInlineSamps; }
    return _fsInlineSampCount;
}
#endif

- (struct m2a_bo *)prebakedSampBO { return _prebakedSampBO; }
- (uint64_t)prebakedSampOff { return _prebakedSampOff; }

- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxTotalThreadsPerThreadgroup; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDefault; }
- (NSUInteger)allocatedSize { return _allocatedSize; }
- (MTLResourceID)gpuResourceID {
    MTLResourceID rid = { _gpuResourceID };
    return rid;
}
- (MTLRenderPipelineReflection *)reflection { return nil; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0u; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return 0u; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return 0u; }
- (NSUInteger)objectThreadExecutionWidth { return 0u; }
- (NSUInteger)meshThreadExecutionWidth { return 0u; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return 0u; }
- (MTLSize)requiredThreadsPerTileThreadgroup {
    MTLSize sz = { 0u, 0u, 0u };
    return sz;
}
- (MTLSize)requiredThreadsPerObjectThreadgroup {
    MTLSize sz = { 0u, 0u, 0u };
    return sz;
}
- (MTLSize)requiredThreadsPerMeshThreadgroup {
    MTLSize sz = { 0u, 0u, 0u };
    return sz;
}
- (id<MTLFunctionHandle>)functionHandleWithName:(NSString *)name stage:(MTLRenderStages)stage {
    (void)name; (void)stage;
    return nil;
}
- (id<MTLFunctionHandle>)functionHandleWithBinaryFunction:(id<MTL4BinaryFunction>)function
                                                      stage:(MTLRenderStages)stage {
    (void)function; (void)stage;
    return nil;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithBinaryFunctions:(MTL4RenderPipelineBinaryFunctionsDescriptor *)binaryFunctionsDescriptor
                                                                    error:(NSError **)error {
    (void)binaryFunctionsDescriptor;
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.pipeline" code:-1 userInfo:nil];
    }
    return nil;
}
- (MTL4PipelineDescriptor *)newRenderPipelineDescriptorForSpecialization {
    Class cls = NSClassFromString(@"MTL4PipelineDescriptor");
    return cls ? [[[cls alloc] init] autorelease] : nil;
}
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions {
    (void)imageblockDimensions;
    return 0u;
}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function
                                              stage:(MTLRenderStages)stage {
    (void)function; (void)stage;
    return nil;
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor
                                                               stage:(MTLRenderStages)stage {
    (void)descriptor; (void)stage;
    return nil;
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor
                                                                         stage:(MTLRenderStages)stage {
    (void)descriptor; (void)stage;
    return nil;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)additionalBinaryFunctions
                                                                              error:(NSError **)error {
    (void)additionalBinaryFunctions;
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.pipeline" code:-1 userInfo:nil];
    }
    return nil;
}

@end

@implementation M2AComputePipelineState

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLComputePipelineDescriptor *)descriptor {
    return [self initWithDevice:device descriptor:descriptor error:NULL];
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLComputePipelineDescriptor *)descriptor
                         error:(NSError **)error {
    self = [super initWithDevice:device];
    if (self) {
        _maxTotalThreadsPerThreadgroup = 1024u;
        _threadExecutionWidth = 64u;
        _gpuResourceID = m2a_plugin_next_trace_id();
        _fullRegs = 1u;
        _mergedRegs = YES;
        _localIdRegid = M2A_A7XX_REG_INVALID;
        _linearLocalIdRegid = M2A_A7XX_REG_INVALID;
        _workgroupIdRegid = M2A_A7XX_REG_INVALID;
        _workgroupSizeRegid = M2A_A7XX_REG_INVALID;
        _workgroupOffsetRegid = M2A_A7XX_REG_INVALID;
        _localSize[0] = 64u;
        _localSize[1] = 1u;
        _localSize[2] = 1u;

        if (descriptor && descriptor.label) {
            [self setLabel:descriptor.label];
        }

        if (descriptor && descriptor.computeFunction &&
            [descriptor.computeFunction isKindOfClass:[M2AFunction class]]) {
            _computeFunction = [(M2AFunction *)descriptor.computeFunction retain];
            id csLinked = [descriptor respondsToSelector:@selector(linkedFunctions)]
                              ? ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(linkedFunctions))
                              : nil;
            NSArray *csLinkedArr = m2a_collect_linked_functions(csLinked);
            if (csLinkedArr && [csLinkedArr count] > 0u) {
                M2AFunction *linkedCs = [_computeFunction newLinkedFunctionWithLinkedFunctions:csLinkedArr
                                                                                        error:error];
                [csLinkedArr release];
                if (!linkedCs) {
                    [self release];
                    return nil;
                }
                [_computeFunction release];
                _computeFunction = linkedCs;
            } else {
                [csLinkedArr release];
                if (![_computeFunction ensureCompiledWithError:error]) {
                    [self release];
                    return nil;
                }
            }
            struct m2a_bo *bo = [_computeFunction shaderBO];
            if (bo) {
                _shaderBO = m2a_bo_retain(bo);
                _shaderBytes = [_computeFunction shaderBytes];
                _allocatedSize = _shaderBytes;
            }
#ifdef M2A_ENABLE_COMPILER
            const struct m2a_shader_bin *bin = [_computeFunction compiledBin];
            if (bin) {
                _fullRegs = bin->full_regs ? bin->full_regs : 1u;
                _halfRegs = bin->half_regs;
                _branchstack = bin->branchstack;
                _constlenVec4 = bin->constlen;
                _staticSharedBytes = bin->shared_bytes;
                _staticThreadgroupMemoryLength = bin->shared_bytes;
                _earlyPreamble = bin->early_preamble;
                _doubleThreadsize = bin->double_threadsize;
                _forceLinearDispatch = bin->force_linear_dispatch;
                _usesBindlessUbo = bin->bindless_ubo || (bin->num_ubos > 0u);
                _usesBindlessIbo = bin->bindless_ibo || (bin->num_ssbos + bin->num_images > 0u);
                _usesBindlessTex = bin->bindless_tex || (bin->num_textures > 0u);
                _usesBindlessSamp = bin->bindless_samp || (bin->inline_sampler_count > 0u) ||
                                    (bin->num_samplers > 0u) || (bin->num_textures > 0u);
                _numSamp = bin->num_samplers;
                _numIbo = bin->num_ssbos + bin->num_images;
                _numTextures = bin->num_textures;
                _numImages = bin->num_images;
                _nullTexIdx = bin->null_texture_index;
                _inlineSampCount = bin->inline_sampler_count > M2A_MAX_INLINE_SAMPLERS
                                       ? M2A_MAX_INLINE_SAMPLERS : bin->inline_sampler_count;
                for (uint32_t k = 0u; k < _inlineSampCount; k++) {
                    _inlineSamps[k] = bin->inline_samplers[k];
                }
                for (uint32_t k = 0u; k < 3u; k++) {
                    _localSize[k] = bin->local_size[k] ? bin->local_size[k] : 1u;
                }
                for (uint32_t i = 0u; i < bin->inputs_count; i++) {
                    if (bin->inputs[i].sysval) {
                        if (bin->inputs[i].slot == M2A_NIR_SV_LOCAL_INVOCATION_ID) {
                            _localIdRegid = bin->inputs[i].regid;
                        } else if (bin->inputs[i].slot == M2A_NIR_SV_WORKGROUP_ID) {
                            _workgroupIdRegid = bin->inputs[i].regid;
                        }
                    }
                }
                if (bin->immediate_dwords > 0u) {
                    uint32_t dwords = bin->immediate_dwords > M2A_MAX_IMMEDIATES
                                          ? M2A_MAX_IMMEDIATES : bin->immediate_dwords;
                    _constDwords = (uint32_t *)malloc((size_t)dwords * sizeof(uint32_t));
                    if (_constDwords) {
                        memcpy(_constDwords, bin->immediates, (size_t)dwords * sizeof(uint32_t));
                        _constDwordCount = dwords;
                        _constDstVec4 = bin->immediates_dst_vec4;
                    }
                }
                if (bin->consts_ubo_idx >= 0 && bin->constant_data_size > 0u) {
                    _hasConstsUbo = YES;
                    _constsUboSlot = (uint32_t)bin->consts_ubo_idx;
                    _constantDataOffset = bin->constant_data_offset;
                    _constantDataSize = bin->constant_data_size;
                }
                _numDriverParams = bin->num_driver_params;
                _driverParamsDstVec4 = bin->driver_params_dst_vec4;
                struct m2a_plugin_device_state *cst = m2a_plugin_device_state_for(device);
                if (bin->driver_params_ubo_idx >= 0 && bin->driver_params_ubo_size > 0u) {
                    _hasDriverParamsUbo = YES;
                    _driverParamsUboSlot = (uint32_t)bin->driver_params_ubo_idx;
                    _driverParamsUboSize = bin->driver_params_ubo_size;
                }
                if (bin->pvtmem_bytes > 0u && cst && cst->core_dev) {
                    _pvtmemBO = m2a_alloc_pvtmem_bo(cst->core_dev, bin->pvtmem_bytes,
                                                    &_pvtmemPerFiber, &_pvtmemPerSp);
                    if (_pvtmemBO) {
                        _pvtmemBytes = bin->pvtmem_bytes;
                        _pvtmemPerWave = bin->pvtmem_per_wave;
                    }
                }
            }
#endif
        }

        if (!_shaderBO) {
            struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
            _shaderBO = st ? m2a_alloc_fallback_shader_bo(st->core_dev) : NULL;
            _shaderBytes = _shaderBO ? M2A_SHADER_ALIGN : 0u;
            _allocatedSize = _shaderBytes;
        }
    }
    return self;
}

- (void)dealloc {
    if (_driverParamsBO) {
        m2a_bo_release(_driverParamsBO);
        _driverParamsBO = NULL;
    }
    if (_pvtmemBO) {
        m2a_bo_release(_pvtmemBO);
        _pvtmemBO = NULL;
    }
    if (_shaderBO) {
        m2a_bo_release(_shaderBO);
        _shaderBO = NULL;
    }
    free(_constDwords);
    _constDwords = NULL;
    _constDwordCount = 0u;
    [_computeFunction release];
    _computeFunction = nil;
    [super dealloc];
}

- (void)fillComputeDispatch:(struct m2a_compute_dispatch *)outDisp {
    if (!outDisp) {
        return;
    }
    memset(outDisp, 0, sizeof(*outDisp));
    outDisp->shader_bo = _shaderBO;
    outDisp->shader_offset = 0ULL;
    outDisp->shader_bytes = _shaderBytes;
    outDisp->full_regs = _fullRegs;
    outDisp->half_regs = _halfRegs;
    outDisp->branchstack = _branchstack;
    outDisp->constlen_vec4 = _constlenVec4;
    outDisp->shared_bytes = _staticSharedBytes;
    outDisp->merged_regs = _mergedRegs;
    outDisp->early_preamble = _earlyPreamble;
    outDisp->double_threadsize = _doubleThreadsize;
    outDisp->force_linear_dispatch = _forceLinearDispatch;
    outDisp->local_id_regid = _localIdRegid;
    outDisp->linear_local_id_regid = _linearLocalIdRegid;
    outDisp->workgroup_id_regid = _workgroupIdRegid;
    outDisp->workgroup_size_regid = _workgroupSizeRegid;
    outDisp->workgroup_offset_regid = _workgroupOffsetRegid;
    outDisp->uses_bindless_ubo = _usesBindlessUbo;
    outDisp->uses_bindless_ibo = _usesBindlessIbo;
    outDisp->uses_bindless_tex = _usesBindlessTex;
    outDisp->uses_bindless_samp = _usesBindlessSamp;
    outDisp->num_samp = _numSamp;
    outDisp->num_ibo = _numIbo;
    outDisp->local_size[0] = _localSize[0];
    outDisp->local_size[1] = _localSize[1];
    outDisp->local_size[2] = _localSize[2];
    outDisp->const_dwords = _constDwords;
    outDisp->const_dword_count = _constDwordCount;
    outDisp->const_dst_vec4 = _constDstVec4;
    outDisp->has_consts_ubo = _hasConstsUbo;
    outDisp->consts_ubo_slot = _constsUboSlot;
    outDisp->constant_data_offset = _constantDataOffset;
    outDisp->constant_data_size = _constantDataSize;
    outDisp->has_driver_params_ubo = _hasDriverParamsUbo;
    outDisp->driver_params_ubo_slot = _driverParamsUboSlot;
    outDisp->driver_params_ubo_size = _driverParamsUboSize;
    outDisp->driver_params_bo = _driverParamsBO;
    outDisp->pvtmem_bytes = _pvtmemBytes;
    outDisp->pvtmem_per_wave = _pvtmemPerWave;
    outDisp->pvtmem_bo = _pvtmemBO;
    outDisp->pvtmem_per_fiber = _pvtmemPerFiber;
    outDisp->pvtmem_per_sp = _pvtmemPerSp;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxTotalThreadsPerThreadgroup; }
- (M2AFunction *)computeFunction { return _computeFunction; }
- (uint32_t)numTextures { return _numTextures; }
- (uint32_t)numImages { return _numImages; }
- (int32_t)nullTexIdx { return _nullTexIdx; }
- (BOOL)usesBindlessTex { return _usesBindlessTex; }
- (BOOL)usesBindlessSamp { return _usesBindlessSamp; }
- (BOOL)usesBindlessBuf { return _usesBindlessUbo || _usesBindlessIbo; }
- (uint32_t)numDriverParams { return _numDriverParams; }
- (uint32_t)driverParamsDstVec4 { return _driverParamsDstVec4; }
#ifdef M2A_ENABLE_COMPILER
- (uint32_t)inlineSamplers:(const struct m2a_inline_sampler **)outSamps {
    if (outSamps) { *outSamps = _inlineSamps; }
    return _inlineSampCount;
}
#endif
- (NSUInteger)threadExecutionWidth { return _threadExecutionWidth; }
- (NSUInteger)staticThreadgroupMemoryLength { return _staticThreadgroupMemoryLength; }
- (MTLSize)requiredThreadsPerThreadgroup {
    MTLSize sz = { 0u, 0u, 0u };
    return sz;
}
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (MTLShaderValidation)shaderValidation { return MTLShaderValidationDefault; }
- (NSUInteger)allocatedSize { return _allocatedSize; }
- (MTLResourceID)gpuResourceID {
    MTLResourceID rid = { _gpuResourceID };
    return rid;
}
- (MTLComputePipelineReflection *)reflection { return nil; }
- (MTLForwardProgressUsage)forwardProgressUsage { return MTLForwardProgressUsageAutomatic; }
- (id<MTLFunctionHandle>)functionHandleWithName:(NSString *)name {
    (void)name;
    return nil;
}
- (id<MTLFunctionHandle>)functionHandleWithBinaryFunction:(id<MTL4BinaryFunction>)function {
    (void)function;
    return nil;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithBinaryFunctions:(NSArray *)additionalBinaryFunctions
                                                                      error:(NSError **)error {
    (void)additionalBinaryFunctions;
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.pipeline" code:-1 userInfo:nil];
    }
    return nil;
}
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)imageblockDimensions {
    (void)imageblockDimensions;
    return 0u;
}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function {
    (void)function;
    return nil;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray *)functions
                                                                                error:(NSError **)error {
    (void)functions;
    if (error) {
        *error = [NSError errorWithDomain:@"com.metal2adreno.pipeline" code:-1 userInfo:nil];
    }
    return nil;
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor {
    (void)descriptor;
    return nil;
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor {
    (void)descriptor;
    return nil;
}
- (NSUInteger)recommendedPersistentThreadgroupsPerGridForThreadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    (void)threadsPerThreadgroup;
    return 0u;
}

@end

@implementation M2ASamplerState

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLSamplerDescriptor *)descriptor {
    self = [super initWithDevice:device];
    if (self) {
        if (descriptor && descriptor.label) {
            [self setLabel:descriptor.label];
        }
        memset(&_hwDesc, 0, sizeof(_hwDesc));
        _hwDesc.mag_filter = (descriptor && descriptor.magFilter != 0u)
                                 ? A7XX_TEX_FILTER_LINEAR : A7XX_TEX_FILTER_NEAREST;
        _hwDesc.min_filter = (descriptor && descriptor.minFilter != 0u)
                                 ? A7XX_TEX_FILTER_LINEAR : A7XX_TEX_FILTER_NEAREST;
        _hwDesc.mip_filter = (descriptor && descriptor.mipFilter == 2u)
                                 ? A7XX_MIPFILTER_LINEAR
                                 : ((descriptor && descriptor.mipFilter == 1u)
                                        ? A7XX_MIPFILTER_NEAREST : A7XX_MIPFILTER_NONE);
        _hwDesc.wrap_s = m2a_wrap_from_mtl(descriptor ? descriptor.sAddressMode : 0u);
        _hwDesc.wrap_t = m2a_wrap_from_mtl(descriptor ? descriptor.tAddressMode : 0u);
        _hwDesc.wrap_r = m2a_wrap_from_mtl(descriptor ? descriptor.rAddressMode : 0u);
        _hwDesc.max_aniso = (descriptor && descriptor.maxAnisotropy > 0u)
                                ? (uint32_t)descriptor.maxAnisotropy : 1u;
        _hwDesc.min_lod = descriptor ? descriptor.lodMinClamp : 0.0f;
        _hwDesc.max_lod = (descriptor && descriptor.lodMaxClamp > 0.0f)
                              ? descriptor.lodMaxClamp : 1000.0f;
        _hwDesc.compare_enable = (descriptor && descriptor.compareFunction != MTLCompareFunctionNever);
        _hwDesc.compare_op = descriptor
                                 ? m2a_a7xx_cmp_from_mtl(descriptor.compareFunction)
                                 : A7XX_CMP_NEVER;
        _hwDesc.unnormalized_coords = (descriptor && !descriptor.normalizedCoordinates);
        if (descriptor) {
            BOOL isClampToZero = (descriptor.sAddressMode == 5u ||
                                  descriptor.tAddressMode == 5u ||
                                  descriptor.rAddressMode == 5u);
            if (!isClampToZero) {
                switch (descriptor.borderColor) {
                case MTLSamplerBorderColorOpaqueBlack:
                    _hwDesc.border_color_idx = 1u;
                    break;
                case MTLSamplerBorderColorOpaqueWhite:
                    _hwDesc.border_color_idx = 2u;
                    break;
                default:
                    _hwDesc.border_color_idx = 0u;
                    break;
                }
            }
        }

        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
        _hwDesc.gen = adreno_gen_ops_for_chip(
            (st && st->core_dev) ? m2a_device_chip_info(st->core_dev) : NULL);
        a7xx_pack_tex_samp16(_cachedSampConst16, &_hwDesc);
        _hasCachedSampConst16 = YES;

        if (st && st->samp_heap) {
            if (m2a_desc_heap_alloc_slot(st->samp_heap, &_gpuResourceID) == M2A_OK) {
                (void)m2a_desc_heap_write_slot(st->samp_heap, _gpuResourceID,
                                               _cachedSampConst16, sizeof(_cachedSampConst16));
            }
        }
    }
    return self;
}

- (void)dealloc {
    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(_device);
    if (_gpuResourceID != 0u && st && st->samp_heap && st->core_dev) {
        uint64_t ep = m2a_device_next_epoch(st->core_dev);
        (void)m2a_desc_heap_free_slot_at_epoch(st->samp_heap, _gpuResourceID, ep);
        _gpuResourceID = 0u;
    }
    [super dealloc];
}

- (const struct a7xx_sampler_desc *)hwSamplerDesc {
    return &_hwDesc;
}

- (void)packHwSamp16:(uint32_t *)outDwords4 {
    if (outDwords4) {
        if (_hasCachedSampConst16) {
            memcpy(outDwords4, _cachedSampConst16, sizeof(_cachedSampConst16));
        } else {
            a7xx_pack_tex_samp16(outDwords4, &_hwDesc);
        }
    }
}

- (MTLResourceID)gpuResourceID {
    MTLResourceID rid = { _gpuResourceID };
    return rid;
}

@end

static enum a7xx_stencil_op m2a_stencil_op_from_mtl(MTLStencilOperation op) {
    switch (op) {
    case MTLStencilOperationZero:           return A7XX_STENCIL_ZERO;
    case MTLStencilOperationReplace:        return A7XX_STENCIL_REPLACE;
    case MTLStencilOperationIncrementClamp: return A7XX_STENCIL_INCR_CLMP;
    case MTLStencilOperationDecrementClamp: return A7XX_STENCIL_DECR_CLMP;
    case MTLStencilOperationInvert:         return A7XX_STENCIL_INVERT;
    case MTLStencilOperationIncrementWrap:  return A7XX_STENCIL_INCR_WRAP;
    case MTLStencilOperationDecrementWrap:  return A7XX_STENCIL_DECR_WRAP;
    case MTLStencilOperationKeep:
    default:                                return A7XX_STENCIL_KEEP;
    }
}

static BOOL m2a_fill_stencil_face(MTLStencilDescriptor *sd,
                                  struct a7xx_stencil_face_desc *out) {
    out->compare_op = A7XX_CMP_ALWAYS;
    out->fail_op = A7XX_STENCIL_KEEP;
    out->pass_op = A7XX_STENCIL_KEEP;
    out->depth_fail_op = A7XX_STENCIL_KEEP;
    out->compare_mask = 0xffu;
    out->write_mask = 0u;
    out->reference = 0u;
    if (!sd) {
        return NO;
    }
    out->compare_op = m2a_a7xx_cmp_from_mtl(sd.stencilCompareFunction);
    out->fail_op = m2a_stencil_op_from_mtl(sd.stencilFailureOperation);
    out->pass_op = m2a_stencil_op_from_mtl(sd.depthStencilPassOperation);
    out->depth_fail_op = m2a_stencil_op_from_mtl(sd.depthFailureOperation);
    out->compare_mask = (uint8_t)(sd.readMask & 0xffu);
    out->write_mask = (uint8_t)(sd.writeMask & 0xffu);
    BOOL writes = (out->write_mask != 0u) &&
                  (out->fail_op != A7XX_STENCIL_KEEP ||
                   out->pass_op != A7XX_STENCIL_KEEP ||
                   out->depth_fail_op != A7XX_STENCIL_KEEP);
    return (out->compare_op != A7XX_CMP_ALWAYS || writes) ? YES : NO;
}

@implementation M2ADepthStencilState

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor {
    self = [super initWithDevice:device];
    if (self) {
        if (descriptor && descriptor.label) {
            [self setLabel:descriptor.label];
        }
        struct a7xx_depth_stencil_desc dsd;
        memset(&dsd, 0, sizeof(dsd));
        if (descriptor) {
            dsd.has_depth = true;
            dsd.depth_write_enable = descriptor.isDepthWriteEnabled ? true : false;
            dsd.depth_compare_op = m2a_a7xx_cmp_from_mtl(descriptor.depthCompareFunction);
            dsd.depth_test_enable = (dsd.depth_compare_op != A7XX_CMP_ALWAYS || dsd.depth_write_enable);
            BOOL frontActive = m2a_fill_stencil_face(descriptor.frontFaceStencil, &dsd.front);
            BOOL backActive = m2a_fill_stencil_face(descriptor.backFaceStencil, &dsd.back);
            if (frontActive || backActive) {
                dsd.has_stencil = true;
                dsd.stencil_test_enable = true;
            }
        } else {
            dsd.depth_compare_op = A7XX_CMP_ALWAYS;
            (void)m2a_fill_stencil_face(nil, &dsd.front);
            (void)m2a_fill_stencil_face(nil, &dsd.back);
        }
        if (a7xx_depth_stencil_cso_bake(&_hwCSO, &dsd) == M2A_OK) {
            _hasHwCSO = YES;
            if (_hwCSO.pm4_dwords > 0u) {
                (void)m2a_plugin_alloc_cso_state(device, _hwCSO.pm4_blob, _hwCSO.pm4_dwords,
                                                 &_hwCSO.state_bo, &_hwCSO.state_iova,
                                                 &_hwCSO.state_dwords);
            }
        }
        _hwDesc = dsd;
    }
    return self;
}

- (const struct a7xx_depth_stencil_cso *)hwDepthStencilCSO {
    return _hasHwCSO ? &_hwCSO : NULL;
}

- (const struct a7xx_depth_stencil_desc *)hwDepthStencilDesc {
    return &_hwDesc;
}

- (MTLResourceID)gpuResourceID {
    MTLResourceID rid = { 0u };
    return rid;
}

@end

/* --------------------------------------------------------------------------
 * M2AHeap, M2AEvent, M2ASharedEvent, M2AFence, M2AResidencySet
 * -------------------------------------------------------------------------- */

@implementation M2AHeap

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLHeapDescriptor *)descriptor {
    self = [super initWithDevice:device];
    if (self) {
        _size = descriptor ? descriptor.size : 0u;
        _options = descriptor ? descriptor.resourceOptions : 0u;
        _heapType = descriptor ? descriptor.type : MTLHeapTypeAutomatic;
    }
    return self;
}

- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize { return _usedSize; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)allocatedSize { return _size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    (void)alignment;
    return (_size > _usedSize) ? (_size - _usedSize) : 0u;
}
- (MTLStorageMode)storageMode {
    return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
}
- (MTLCPUCacheMode)cpuCacheMode {
    return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift);
}
- (MTLHazardTrackingMode)hazardTrackingMode {
    return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >>
                                   MTLResourceHazardTrackingModeShift);
}
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLHeapType)type { return _heapType; }
- (NSUInteger)protectionOptions { return 0u; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    (void)state;
    return MTLPurgeableStateNonVolatile;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [self newBufferWithLength:length options:options offset:0u];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length
                             options:(MTLResourceOptions)options
                              offset:(NSUInteger)offset {
    _usedSize += length;
    return [[M2ABuffer alloc] initWithDevice:_device
                                      length:length
                                     options:options
                                       bytes:NULL
                                   noCopyPtr:NULL
                                 deallocator:nil
                                        heap:self
                                  heapOffset:offset];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    return [self newTextureWithDescriptor:descriptor offset:0u];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                    offset:(NSUInteger)offset {
    return [[M2ATexture alloc] initWithDevice:_device
                                   descriptor:descriptor
                                    iosurface:NULL
                                        plane:0u
                                       buffer:nil
                                 bufferOffset:0u
                            bufferBytesPerRow:0u
                                         heap:self
                                   heapOffset:offset];
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size {
    (void)size;
    return nil;
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    (void)descriptor;
    return nil;
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size
                                                          offset:(NSUInteger)offset {
    (void)size; (void)offset;
    return nil;
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor
                                                                offset:(NSUInteger)offset {
    (void)descriptor; (void)offset;
    return nil;
}

@end

@implementation M2AEvent
@dynamic device, label;

- (instancetype)initWithDevice:(id<MTLDevice>)device syncID:(uint64_t)syncID {
    self = [super initWithDevice:device];
    if (self) {
        _syncID = syncID;
    }
    return self;
}

- (uint64_t)syncID {
    return _syncID;
}

@end

@interface M2ASharedEventWaiter : NSObject {
@public
    uint64_t         _targetValue;
    dispatch_queue_t _queue;
    void           (^_block)(id<MTLSharedEvent>, uint64_t);
}
- (instancetype)initWithValue:(uint64_t)value
                        queue:(dispatch_queue_t)queue
                        block:(void (^)(id<MTLSharedEvent>, uint64_t))block;
@end

@implementation M2ASharedEventWaiter
- (instancetype)initWithValue:(uint64_t)value
                        queue:(dispatch_queue_t)queue
                        block:(void (^)(id<MTLSharedEvent>, uint64_t))block {
    self = [super init];
    if (self) {
        _targetValue = value;
        _queue = queue;
        if (_queue) {
            dispatch_retain(_queue);
        }
        _block = [block copy];
    }
    return self;
}
- (void)dealloc {
    [_block release];
    _block = nil;
    if (_queue) {
        dispatch_release(_queue);
        _queue = NULL;
    }
    [super dealloc];
}
@end

struct m2a_shared_event_fire_ctx {
    id<MTLSharedEvent>    event;
    M2ASharedEventWaiter *waiter;
    uint64_t              value;
    dispatch_queue_t      queue;
};

static void m2a_shared_event_fire_trampoline(void *raw) {
    struct m2a_shared_event_fire_ctx *ctx = (struct m2a_shared_event_fire_ctx *)raw;
    if (!ctx) {
        return;
    }
    @autoreleasepool {
        if (ctx->waiter && ctx->waiter->_block) {
            ctx->waiter->_block(ctx->event, ctx->value);
        }
        [(id)ctx->waiter release];
        [(id)ctx->event release];
    }
    if (ctx->queue) {
        dispatch_release(ctx->queue);
    }
    free(ctx);
}

@implementation M2ASharedEvent

- (instancetype)initWithDevice:(id<MTLDevice>)device syncID:(uint64_t)syncID {
    self = [super initWithDevice:device syncID:syncID];
    if (self) {
        pthread_mutex_init(&_evLock, NULL);
        pthread_cond_init(&_evCond, NULL);
        _pendingListeners = [[NSMutableArray alloc] init];
    }
    return self;
}

- (void)dealloc {
    pthread_cond_destroy(&_evCond);
    pthread_mutex_destroy(&_evLock);
    [_pendingListeners release];
    _pendingListeners = nil;
    [super dealloc];
}

- (void)_fireWaiter:(M2ASharedEventWaiter *)waiter value:(uint64_t)value {
    if (!waiter || !waiter->_block) {
        return;
    }
    if (waiter->_queue) {
        struct m2a_shared_event_fire_ctx *ctx =
            (struct m2a_shared_event_fire_ctx *)calloc(1u, sizeof(*ctx));
        if (ctx) {
            ctx->event = (id<MTLSharedEvent>)[self retain];
            ctx->waiter = [waiter retain];
            ctx->value = value;
            ctx->queue = waiter->_queue;
            dispatch_retain(ctx->queue);
            dispatch_async_f(ctx->queue, ctx, m2a_shared_event_fire_trampoline);
            return;
        }
    }
    waiter->_block(self, value);
}

- (uint64_t)signaledValue {
    pthread_mutex_lock(&_evLock);
    uint64_t v = _signaledValue;
    pthread_mutex_unlock(&_evLock);
    return v;
}

- (void)setSignaledValue:(uint64_t)signaledValue {
    NSMutableArray *ready = nil;
    uint64_t cur = 0u;
    pthread_mutex_lock(&_evLock);
    if (signaledValue > _signaledValue) {
        _signaledValue = signaledValue;
        pthread_cond_broadcast(&_evCond);
    }
    cur = _signaledValue;
    if ([_pendingListeners count] > 0u) {
        NSUInteger cnt = [_pendingListeners count];
        for (NSUInteger i = cnt; i > 0u; i--) {
            M2ASharedEventWaiter *w = (M2ASharedEventWaiter *)[_pendingListeners objectAtIndex:(i - 1u)];
            if (w->_targetValue <= cur) {
                if (!ready) {
                    ready = [[NSMutableArray alloc] init];
                }
                [ready insertObject:w atIndex:0u];
                [_pendingListeners removeObjectAtIndex:(i - 1u)];
            }
        }
    }
    pthread_mutex_unlock(&_evLock);
    if (ready) {
        NSUInteger rc = [ready count];
        for (NSUInteger i = 0u; i < rc; i++) {
            M2ASharedEventWaiter *w = (M2ASharedEventWaiter *)[ready objectAtIndex:i];
            [self _fireWaiter:w value:cur];
        }
        [ready release];
    }
}

- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    pthread_mutex_lock(&_evLock);
    if (_signaledValue >= value) {
        pthread_mutex_unlock(&_evLock);
        return YES;
    }
    if (milliseconds == 0u) {
        pthread_mutex_unlock(&_evLock);
        return NO;
    }
    if (milliseconds > 86400000ULL) {
        while (_signaledValue < value) {
            pthread_cond_wait(&_evCond, &_evLock);
        }
        pthread_mutex_unlock(&_evLock);
        return YES;
    }
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    uint64_t addNs = milliseconds * 1000000ULL;
    uint64_t totalNs = (uint64_t)deadline.tv_nsec + addNs;
    deadline.tv_sec += (time_t)(totalNs / 1000000000ULL);
    deadline.tv_nsec = (long)(totalNs % 1000000000ULL);
    while (_signaledValue < value) {
        int rc = pthread_cond_timedwait(&_evCond, &_evLock, &deadline);
        if (_signaledValue >= value) {
            pthread_mutex_unlock(&_evLock);
            return YES;
        }
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    BOOL ok = (_signaledValue >= value);
    pthread_mutex_unlock(&_evLock);
    return ok;
}

- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(void (^)(id<MTLSharedEvent>, uint64_t))block {
    if (!block) {
        return;
    }
    dispatch_queue_t dq = NULL;
    if (listener && [listener respondsToSelector:@selector(dispatchQueue)]) {
        dq = [listener dispatchQueue];
    }
    M2ASharedEventWaiter *waiter =
        [[M2ASharedEventWaiter alloc] initWithValue:value queue:dq block:block];
    if (!waiter) {
        return;
    }
    BOOL fireNow = NO;
    uint64_t curVal = 0u;
    pthread_mutex_lock(&_evLock);
    if (_signaledValue >= value) {
        fireNow = YES;
        curVal = _signaledValue;
    } else if (_pendingListeners) {
        [_pendingListeners addObject:waiter];
    }
    pthread_mutex_unlock(&_evLock);
    if (fireNow) {
        [self _fireWaiter:waiter value:curVal];
    }
    [waiter release];
}

- (id)newSharedEventHandle {
    m2a_plugin_diag_hit(_device, M2A_DIAG_SHARED_EVENT_NEW_HANDLE,
                        "SHARED_EVENT_NEW_HANDLE", _signaledValue, 0ULL);
    return [[MTLSharedEventHandle alloc] init];
}

@end

@implementation M2AFence
@dynamic device, label;

- (instancetype)initWithDevice:(id<MTLDevice>)device syncID:(uint64_t)syncID {
    self = [super initWithDevice:device];
    if (self) {
        _syncID = syncID;
    }
    return self;
}

- (uint64_t)syncID {
    return _syncID;
}

@end

static M2ABuffer *m2a_residency_mirrored_buf(id<MTLAllocation> allocation) {
    if ([allocation isKindOfClass:[M2ABuffer class]]) {
        M2ABuffer *b = (M2ABuffer *)allocation;
        return [b isMirrored] ? b : nil;
    }
    if ([allocation isKindOfClass:[M2ATexture class]]) {
        M2ATexture *t = (M2ATexture *)allocation;
        M2ABuffer *b = t->_backingBuffer;
        return (b && [b isMirrored]) ? b : nil;
    }
    return nil;
}

@implementation M2AResidencySet
@dynamic device, label;

- (instancetype)initWithDevice:(id<MTLDevice>)device
                    descriptor:(MTLResidencySetDescriptor *)descriptor
                         error:(NSError **)error {
    self = [super initWithDevice:device];
    if (self) {
        if (descriptor && descriptor.label) {
            [self setLabel:descriptor.label];
        }
        struct m2a_plugin_device_state *st = m2a_plugin_device_state_for(device);
        if (!st || !st->core_dev) {
            if (error) {
                *error = [NSError errorWithDomain:@"com.metal2adreno.residency" code:-1 userInfo:nil];
            }
            [self release];
            return nil;
        }
        _coreResidencySet = m2a_residency_set_create(st->core_dev);
        if (!_coreResidencySet) {
            if (error) {
                *error = [NSError errorWithDomain:@"com.metal2adreno.residency" code:-2 userInfo:nil];
            }
            [self release];
            return nil;
        }
        _allocations = [[NSMutableArray alloc] init];
        _mirroredBuffers = nil;
        atomic_init(&_mirroredCount, 0u);
        _generation = m2a_residency_set_generation(_coreResidencySet);
    }
    return self;
}

- (void)dealloc {
    if (_coreResidencySet) {
        m2a_residency_set_release(_coreResidencySet);
        _coreResidencySet = NULL;
    }
    [_mirroredBuffers release];
    _mirroredBuffers = nil;
    [_allocations release];
    _allocations = nil;
    [super dealloc];
}

- (struct m2a_residency_set *)coreResidencySet {
    return _coreResidencySet;
}

- (uint32_t)mirroredBufferCount {
    return (uint32_t)atomic_load_explicit(&_mirroredCount, memory_order_acquire);
}

- (NSArray *)copyMirroredBuffers {
    @synchronized(self) {
        return (_mirroredBuffers && [_mirroredBuffers count] > 0u) ? [_mirroredBuffers copy] : nil;
    }
}

- (uint64_t)allocatedSize {
    @synchronized(self) {
        return _allocatedSize;
    }
}

- (NSUInteger)allocationCount {
    @synchronized(self) {
        return [_allocations count];
    }
}

- (uint64_t)generation {
    @synchronized(self) {
        return _generation;
    }
}

- (void)addAllocation:(id<MTLAllocation>)allocation {
    if (!allocation) {
        return;
    }
    @synchronized(self) {
        if ([allocation isKindOfClass:[M2ABuffer class]]) {
            struct m2a_bo *bo = [(M2ABuffer *)allocation coreBO];
            if (bo && _coreResidencySet) {
                (void)m2a_residency_set_add_bo(_coreResidencySet, bo);
            }
        } else if ([allocation isKindOfClass:[M2ATexture class]]) {
            struct m2a_bo *bo = [(M2ATexture *)allocation coreBO];
            if (bo && _coreResidencySet) {
                (void)m2a_residency_set_add_bo(_coreResidencySet, bo);
            }
        }
        M2ABuffer *mb = m2a_residency_mirrored_buf(allocation);
        if (mb) {
            [mb pinMirroredBO];
            if (!_mirroredBuffers) {
                _mirroredBuffers = [[NSMutableArray alloc] init];
            }
            [_mirroredBuffers addObject:mb];
            atomic_store_explicit(&_mirroredCount, (uint32_t)[_mirroredBuffers count],
                                  memory_order_release);
        }
        [_allocations addObject:allocation];
        _allocatedSize += [allocation allocatedSize];
    }
}

- (void)addAllocations:(const id<MTLAllocation> *)allocations count:(NSUInteger)count {
    if (!allocations) {
        return;
    }
    for (NSUInteger i = 0u; i < count; i++) {
        [self addAllocation:allocations[i]];
    }
}

- (void)removeAllocation:(id<MTLAllocation>)allocation {
    if (!allocation) {
        return;
    }
    @synchronized(self) {
        if ([allocation isKindOfClass:[M2ABuffer class]]) {
            struct m2a_bo *bo = [(M2ABuffer *)allocation coreBO];
            if (bo && _coreResidencySet) {
                (void)m2a_residency_set_remove_bo(_coreResidencySet, bo);
            }
        } else if ([allocation isKindOfClass:[M2ATexture class]]) {
            struct m2a_bo *bo = [(M2ATexture *)allocation coreBO];
            if (bo && _coreResidencySet) {
                (void)m2a_residency_set_remove_bo(_coreResidencySet, bo);
            }
        }
        M2ABuffer *mb = m2a_residency_mirrored_buf(allocation);
        if (mb && _mirroredBuffers) {
            NSUInteger idx = [_mirroredBuffers indexOfObjectIdenticalTo:mb];
            if (idx != NSNotFound) {
                [_mirroredBuffers removeObjectAtIndex:idx];
                atomic_store_explicit(&_mirroredCount, (uint32_t)[_mirroredBuffers count],
                                      memory_order_release);
            }
        }
        NSUInteger sz = [allocation allocatedSize];
        _allocatedSize = (_allocatedSize >= sz) ? (_allocatedSize - sz) : 0u;
        [_allocations removeObject:allocation];
    }
}

- (void)removeAllocations:(const id<MTLAllocation> *)allocations count:(NSUInteger)count {
    if (!allocations) {
        return;
    }
    for (NSUInteger i = 0u; i < count; i++) {
        [self removeAllocation:allocations[i]];
    }
}

- (void)removeAllAllocations {
    @synchronized(self) {
        NSArray *copy = [_allocations copy];
        for (NSUInteger i = 0u; i < [copy count]; i++) {
            [self removeAllocation:(id<MTLAllocation>)[copy objectAtIndex:i]];
        }
        [copy release];
        if (_mirroredBuffers) {
            [_mirroredBuffers removeAllObjects];
            atomic_store_explicit(&_mirroredCount, 0u, memory_order_release);
        }
    }
}

- (void)commit {
    @synchronized(self) {
        if (_coreResidencySet) {
            _generation = m2a_residency_set_commit(_coreResidencySet);
        }
    }
}

- (BOOL)containsAllocation:(id<MTLAllocation>)allocation {
    if (!allocation) {
        return NO;
    }
    @synchronized(self) {
        NSUInteger cnt = [_allocations count];
        for (NSUInteger i = 0u; i < cnt; i++) {
            if ([_allocations objectAtIndex:i] == (id)allocation) {
                return YES;
            }
        }
        return NO;
    }
}

- (NSArray *)allAllocations {
    @synchronized(self) {
        return [[_allocations copy] autorelease];
    }
}

- (void)requestResidency {
    [self commit];
}

- (void)endResidency {
}

@end

/* --------------------------------------------------------------------------
 * M2AArgumentEncoder (MTLArgumentBuffersTier2)
 * -------------------------------------------------------------------------- */

static NSUInteger m2a_arg_slot_size(MTLDataType dt) {
    switch ((NSUInteger)dt) {
    case MTLDataTypeTexture:
    case MTLDataTypeSampler:
    case MTLDataTypePointer:
    case 61u: /* RenderPipeline */
    case 62u: /* ComputePipeline */
    case 63u: /* IndirectCommandBuffer */
    case 115u: /* VisibleFunctionTable */
    case 116u: /* IntersectionFunctionTable */
    case 117u: /* PrimitiveAccelerationStructure */
    case 118u: /* InstanceAccelerationStructure */
        return 8u;
    case MTLDataTypeFloat4:
    case MTLDataTypeInt4:
    case MTLDataTypeUInt4:
        return 16u;
    case MTLDataTypeFloat3:
    case MTLDataTypeInt3:
    case MTLDataTypeUInt3:
        return 16u;
    case MTLDataTypeFloat2:
    case MTLDataTypeInt2:
    case MTLDataTypeUInt2:
    case MTLDataTypeHalf4:
    case MTLDataTypeShort4:
    case MTLDataTypeUShort4:
        return 8u;
    default:
        return 8u;
    }
}

@implementation M2AArgumentEncoder
@dynamic device, label;

- (instancetype)initWithDevice:(id<MTLDevice>)device
                     arguments:(NSArray *)arguments {
    self = [super initWithDevice:device];
    if (self) {
        _alignment = 8u;
        _fixedSlotStride = 8u;
        NSUInteger n = arguments ? [arguments count] : 0u;
        m2a_plugin_diag_hit(device, M2A_DIAG_ARG_ENC, "ARG_ENC_ARGS", (uint64_t)n, 0ULL);
        if (n > 0u) {
            _slots = (struct m2a_arg_slot *)calloc((size_t)n, sizeof(struct m2a_arg_slot));
            if (_slots) {
                _slotCount = (uint32_t)n;
                NSUInteger curOff = 0u;
                for (NSUInteger i = 0u; i < n; i++) {
                    id d = [arguments objectAtIndex:i];
                    NSUInteger idx = i;
                    MTLDataType dt = MTLDataTypePointer;
                    NSUInteger arrLen = 1u;
                    if (d && [d respondsToSelector:@selector(index)]) {
                        idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(index));
                    }
                    if (d && [d respondsToSelector:@selector(dataType)]) {
                        dt = ((MTLDataType (*)(id, SEL))objc_msgSend)(d, @selector(dataType));
                    }
                    if (d && [d respondsToSelector:@selector(arrayLength)]) {
                        NSUInteger al = ((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(arrayLength));
                        if (al > 0u) {
                            arrLen = al;
                        }
                    }
                    NSUInteger elemSz = m2a_arg_slot_size(dt);
                    NSUInteger slotAlign = (elemSz >= 16u) ? 16u : 8u;
                    curOff = (curOff + (slotAlign - 1u)) & ~(slotAlign - 1u);
                    if (slotAlign > _alignment) {
                        _alignment = slotAlign;
                    }
                    _slots[i].index = idx;
                    _slots[i].offset = curOff;
                    _slots[i].size = elemSz * arrLen;
                    _slots[i].dataType = dt;
                    _slots[i].arrayLength = arrLen;
                    curOff += elemSz * arrLen;
                }
                _encodedLength = (curOff + 7u) & ~(NSUInteger)7u;
            }
        }
        if (_encodedLength < 8u) {
            _encodedLength = 8u;
        }
    }
    return self;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                   bufferIndex:(NSUInteger)bufferIndex {
    self = [super initWithDevice:device];
    if (self) {
        _alignment = 8u;
        _useFixedStride = YES;
        _fixedSlotStride = 8u;
        _encodedLength = 64u * _fixedSlotStride;
        m2a_plugin_diag_hit(device, M2A_DIAG_ARG_ENC, "ARG_ENC_FN",
                            (uint64_t)bufferIndex, 1ULL);
    }
    return self;
}

- (void)dealloc {
    free(_slots);
    _slots = NULL;
    [_argumentBuffer release];
    _argumentBuffer = nil;
    [super dealloc];
}

- (NSUInteger)encodedLength { return _encodedLength; }
- (NSUInteger)alignment { return _alignment; }

- (void)_syncArgBytes:(NSUInteger)off len:(NSUInteger)len {
    if (!_argumentBuffer || len == 0u) {
        return;
    }
    if ([_argumentBuffer isKindOfClass:[M2ABuffer class]]) {
        M2ABuffer *mb = (M2ABuffer *)_argumentBuffer;
        struct m2a_bo *bo = [mb coreBO];
        if (![mb isMirrored] && bo && off + len <= bo->alloc_size) {
            m2a_bo_sync_cache(bo, (uint64_t)off, (uint64_t)len, M2A_CACHE_CLEAN);
        }
    }
}

- (BOOL)_byteOffsetForIndex:(NSUInteger)index outOffset:(NSUInteger *)outOff outSize:(NSUInteger *)outSize {
    if (!outOff) {
        return NO;
    }
    if (_useFixedStride) {
        NSUInteger off = _argumentOffset + index * _fixedSlotStride;
        if (off + _fixedSlotStride > _argumentOffset + _encodedLength) {
            return NO;
        }
        *outOff = off;
        if (outSize) *outSize = _fixedSlotStride;
        return YES;
    }
    for (uint32_t i = 0u; i < _slotCount; i++) {
        NSUInteger baseIdx = _slots[i].index;
        NSUInteger cnt = _slots[i].arrayLength > 0u ? _slots[i].arrayLength : 1u;
        if (index >= baseIdx && index < baseIdx + cnt) {
            NSUInteger elemSz = m2a_arg_slot_size(_slots[i].dataType);
            NSUInteger elemIdx = index - baseIdx;
            *outOff = _argumentOffset + _slots[i].offset + elemIdx * elemSz;
            if (outSize) *outSize = elemSz;
            return YES;
        }
    }
    return NO;
}

- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer offset:(NSUInteger)offset {
    id<MTLBuffer> retained = [argumentBuffer retain];
    [_argumentBuffer release];
    _argumentBuffer = retained;
    _argumentOffset = offset;
}

- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer
              startOffset:(NSUInteger)startOffset
             arrayElement:(NSUInteger)arrayElement {
    [self setArgumentBuffer:argumentBuffer
                     offset:startOffset + arrayElement * _encodedLength];
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    NSUInteger byteOff = 0u;
    if (!_argumentBuffer || ![self _byteOffsetForIndex:index outOffset:&byteOff outSize:NULL]) {
        return;
    }
    uint8_t *base = (uint8_t *)[_argumentBuffer contents];
    NSUInteger bufLen = [_argumentBuffer length];
    if (!base || byteOff + sizeof(uint64_t) > bufLen) {
        return;
    }
    uint64_t addr = 0ULL;
    if (buffer) {
        if ([buffer isKindOfClass:[M2ABuffer class]]) {
            addr = [(M2ABuffer *)buffer gpuAddress] + (uint64_t)offset;
        } else if ([buffer respondsToSelector:@selector(gpuAddress)]) {
            addr = ((uint64_t (*)(id, SEL))objc_msgSend)(buffer, @selector(gpuAddress)) + (uint64_t)offset;
        }
    }
    memcpy(base + byteOff, &addr, sizeof(addr));
    [self _syncArgBytes:byteOff len:sizeof(addr)];
}

- (void)setBuffers:(const id<MTLBuffer> *)buffers
           offsets:(const NSUInteger *)offsets
         withRange:(NSRange)range {
    for (NSUInteger i = 0u; i < range.length; i++) {
        id<MTLBuffer> b = buffers ? buffers[i] : nil;
        NSUInteger off = offsets ? offsets[i] : 0u;
        [self setBuffer:b offset:off atIndex:range.location + i];
    }
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    NSUInteger byteOff = 0u;
    if (!_argumentBuffer || ![self _byteOffsetForIndex:index outOffset:&byteOff outSize:NULL]) {
        return;
    }
    uint8_t *base = (uint8_t *)[_argumentBuffer contents];
    NSUInteger bufLen = [_argumentBuffer length];
    if (!base || byteOff + sizeof(uint64_t) > bufLen) {
        return;
    }
    uint64_t rid = 0ULL;
    if (texture) {
        MTLResourceID r = [texture gpuResourceID];
        memcpy(&rid, &r, sizeof(rid));
    }
    memcpy(base + byteOff, &rid, sizeof(rid));
    [self _syncArgBytes:byteOff len:sizeof(rid)];
}

- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0u; i < range.length; i++) {
        id<MTLTexture> t = textures ? textures[i] : nil;
        [self setTexture:t atIndex:range.location + i];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    NSUInteger byteOff = 0u;
    if (!_argumentBuffer || ![self _byteOffsetForIndex:index outOffset:&byteOff outSize:NULL]) {
        return;
    }
    uint8_t *base = (uint8_t *)[_argumentBuffer contents];
    NSUInteger bufLen = [_argumentBuffer length];
    if (!base || byteOff + sizeof(uint64_t) > bufLen) {
        return;
    }
    uint64_t rid = 0ULL;
    if (sampler) {
        if ([sampler isKindOfClass:[M2ASamplerState class]]) {
            MTLResourceID r = [(M2ASamplerState *)sampler gpuResourceID];
            memcpy(&rid, &r, sizeof(rid));
        } else if ([sampler respondsToSelector:@selector(gpuResourceID)]) {
            MTLResourceID r = ((MTLResourceID (*)(id, SEL))objc_msgSend)(sampler, @selector(gpuResourceID));
            memcpy(&rid, &r, sizeof(rid));
        }
    }
    memcpy(base + byteOff, &rid, sizeof(rid));
    [self _syncArgBytes:byteOff len:sizeof(rid)];
}

- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0u; i < range.length; i++) {
        id<MTLSamplerState> s = samplers ? samplers[i] : nil;
        [self setSamplerState:s atIndex:range.location + i];
    }
}

- (void *)constantDataAtIndex:(NSUInteger)index {
    NSUInteger byteOff = 0u;
    NSUInteger slotSz = 0u;
    if (!_argumentBuffer || ![self _byteOffsetForIndex:index outOffset:&byteOff outSize:&slotSz]) {
        return NULL;
    }
    uint8_t *base = (uint8_t *)[_argumentBuffer contents];
    NSUInteger bufLen = [_argumentBuffer length];
    if (!base || byteOff + slotSz > bufLen) {
        return NULL;
    }
    return base + byteOff;
}

- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index {
    (void)index;
    return nil;
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index {
    NSUInteger byteOff = 0u;
    if (!_argumentBuffer || ![self _byteOffsetForIndex:index outOffset:&byteOff outSize:NULL]) return;
    uint8_t *base = (uint8_t *)[_argumentBuffer contents];
    NSUInteger bufLen = [_argumentBuffer length];
    if (!base || byteOff + sizeof(uint64_t) > bufLen) return;
    uint64_t rid = 0ULL;
    if (pipeline && [pipeline respondsToSelector:@selector(gpuResourceID)]) {
        MTLResourceID r = ((MTLResourceID (*)(id, SEL))objc_msgSend)(pipeline, @selector(gpuResourceID));
        memcpy(&rid, &r, sizeof(rid));
    }
    memcpy(base + byteOff, &rid, sizeof(rid));
    [self _syncArgBytes:byteOff len:sizeof(rid)];
}

- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> *)pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0u; i < range.length; i++) {
        [self setRenderPipelineState:(pipelines ? pipelines[i] : nil) atIndex:range.location + i];
    }
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index {
    NSUInteger byteOff = 0u;
    if (!_argumentBuffer || ![self _byteOffsetForIndex:index outOffset:&byteOff outSize:NULL]) return;
    uint8_t *base = (uint8_t *)[_argumentBuffer contents];
    NSUInteger bufLen = [_argumentBuffer length];
    if (!base || byteOff + sizeof(uint64_t) > bufLen) return;
    uint64_t rid = 0ULL;
    if (pipeline && [pipeline respondsToSelector:@selector(gpuResourceID)]) {
        MTLResourceID r = ((MTLResourceID (*)(id, SEL))objc_msgSend)(pipeline, @selector(gpuResourceID));
        memcpy(&rid, &r, sizeof(rid));
    }
    memcpy(base + byteOff, &rid, sizeof(rid));
    [self _syncArgBytes:byteOff len:sizeof(rid)];
}

- (void)setComputePipelineStates:(const id<MTLComputePipelineState> *)pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0u; i < range.length; i++) {
        [self setComputePipelineState:(pipelines ? pipelines[i] : nil) atIndex:range.location + i];
    }
}

- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer atIndex:(NSUInteger)index {
    (void)indirectCommandBuffer; (void)index;
}
- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> *)buffers withRange:(NSRange)range {
    (void)buffers; (void)range;
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure atIndex:(NSUInteger)index {
    (void)accelerationStructure; (void)index;
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)visibleFunctionTable atIndex:(NSUInteger)index {
    (void)visibleFunctionTable; (void)index;
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)visibleFunctionTables withRange:(NSRange)range {
    (void)visibleFunctionTables; (void)range;
}
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable atIndex:(NSUInteger)index {
    (void)intersectionFunctionTable; (void)index;
}
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)intersectionFunctionTables withRange:(NSRange)range {
    (void)intersectionFunctionTables; (void)range;
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState atIndex:(NSUInteger)index {
    (void)depthStencilState; (void)index;
}
- (void)setDepthStencilStates:(const id<MTLDepthStencilState> *)depthStencilStates withRange:(NSRange)range {
    (void)depthStencilStates; (void)range;
}

@end
