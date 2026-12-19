#ifndef M2A_A7XX_GMEM_H
#define M2A_A7XX_GMEM_H

#include "hw/adreno/adreno_pipeline.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M2A_A750_GMEM_TOTAL_BYTES       3145728u /* 3 MiB = 0x300000 */
#define M2A_A750_VPC_ATTR_SIZE_PER_CCU  0x00c000u /* 48 KiB per CCU */
#define M2A_A750_NUM_CCU                6u
#define M2A_A750_NUM_VSC_PIPES          32u
#define M2A_A750_TILE_ALIGN_W           96u
#define M2A_A750_TILE_ALIGN_H           32u
#define M2A_A750_TILE_MAX_W             1728u
#define M2A_A750_TILE_MAX_H             1728u
#define M2A_A750_MAX_GMEM_ATTACH        (M2A_A7XX_MAX_MRTS + 1u)

struct a7xx_gmem_attach_req {
    uint8_t cpp;                  /* total bytes per pixel (format_cpp * samples) */
    uint8_t samples;              /* MSAA sample count (1, 2, 4, 8) */
    bool    is_depth_stencil;
    bool    has_separate_stencil; /* e.g. D32F_S8; D24S8 packs both into 4B*samples */
};

struct a7xx_gmem_config {
    bool     possible;
    uint32_t fb_width;
    uint32_t fb_height;
    uint32_t layers;

    uint32_t tile_align_w;
    uint32_t tile_align_h;
    uint32_t bin_w;
    uint32_t bin_h;
    uint32_t nbins_x;
    uint32_t nbins_y;
    uint32_t nbins;

    uint32_t min_cpp;
    uint32_t cpp_total;
    uint32_t attach_count;
    uint32_t attach_gmem_offsets[M2A_A750_MAX_GMEM_ATTACH];
    uint32_t attach_stencil_offsets[M2A_A750_MAX_GMEM_ATTACH];
    uint32_t attach_gmem_sizes[M2A_A750_MAX_GMEM_ATTACH];

    uint32_t gmem_used_bytes;
    uint32_t total_gmem_bytes;
    uint32_t usable_gmem_bytes;
    uint32_t ccu_color_offset;
    uint32_t vpc_attr_base;
    uint32_t vpc_attr_size_per_ccu;

    /* VSC hardware binning pipe grid (max 32 pipes on A750). */
    uint32_t pipe_w;
    uint32_t pipe_h;
    uint32_t npipes_x;
    uint32_t npipes_y;
    uint32_t used_pipes;
    uint32_t pipe_config[M2A_A750_NUM_VSC_PIPES];
    uint32_t pipe_sizes[M2A_A750_NUM_VSC_PIPES];
    bool     hw_binning_possible;
    bool     hw_binning;
};

/*
 * Computes A750 3 MiB GMEM attachment offsets, enumerates valid (bin_w, bin_h)
 * tiles aligned to (tile_align_w, tile_align_h), and builds the VSC pipe grid.
 */
m2a_status_t a7xx_gmem_partition(const struct m2a_chip_info *chip,
                                 uint32_t fb_width,
                                 uint32_t fb_height,
                                 uint32_t layers,
                                 uint32_t attach_count,
                                 const struct a7xx_gmem_attach_req *reqs,
                                 bool force_multi_bin,
                                 struct a7xx_gmem_config *out_cfg);

#define adreno_gmem_partition a7xx_gmem_partition

#ifdef __cplusplus
}
#endif

#endif /* M2A_A7XX_GMEM_H */
