#ifndef M2A_A7XX_BLIT_H
#define M2A_A7XX_BLIT_H

#include "hw/adreno/adreno_texture.h"

#ifdef __cplusplus
extern "C" {
#endif

enum a7xx_blit_kind {
    A7XX_BLIT_CLEAR_COLOR         = 0,
    A7XX_BLIT_CLEAR_DEPTH_STENCIL = 1,
    A7XX_BLIT_COPY_TEX            = 2,
    A7XX_BLIT_COPY_BUF_TO_TEX     = 3,
    A7XX_BLIT_COPY_TEX_TO_BUF     = 4,
};

enum a7xx_ds_aspect_mask {
    A7XX_ASPECT_NONE    = 0u,
    A7XX_ASPECT_COLOR   = 1u << 0,
    A7XX_ASPECT_DEPTH   = 1u << 1,
    A7XX_ASPECT_STENCIL = 1u << 2,
};

struct m2a_blit_op {
    enum a7xx_blit_kind           kind;
    const struct m2a_chip_info   *chip;

    /* Source surface (for COPY_* ops). */
    struct m2a_bo                *src_bo;
    uint64_t                      src_offset;
    const struct a7xx_tex_layout *src_layout; /* NULL for buffer source */
    enum a7xx_pixel_format        src_format;
    uint32_t                      src_mip;
    uint32_t                      src_layer;
    uint32_t                      src_pitch; /* linear buffer pitch in bytes when src_layout==NULL */
    uint32_t                      src_x;
    uint32_t                      src_y;
    uint32_t                      src_width;  /* 0 defaults to width */
    uint32_t                      src_height; /* 0 defaults to height */

    /* Destination surface. */
    struct m2a_bo                *dst_bo;
    uint64_t                      dst_offset;
    const struct a7xx_tex_layout *dst_layout; /* NULL for buffer destination */
    enum a7xx_pixel_format        dst_format;
    uint32_t                      dst_mip;
    uint32_t                      dst_layer;
    uint32_t                      dst_pitch; /* linear buffer pitch in bytes when dst_layout==NULL */
    uint32_t                      dst_x;
    uint32_t                      dst_y;

    /* Shared copy/clear extent. */
    uint32_t                      width;
    uint32_t                      height;

    /* Clear values (for CLEAR_* ops). */
    float                         clear_color[4];
    float                         clear_depth;
    uint8_t                       clear_stencil;
    uint32_t                      aspect_mask; /* enum a7xx_ds_aspect_mask */

    bool                          bilinear;
    bool                          flush_after; /* clean CCU+blit cache after CP_BLIT */

    /* Optional external CS for offline unit inspection (bypasses cb IB allocation). */
    struct m2a_cs                *cs;
};

/* Emits A750 RB_2D / CP_BLIT packets directly into `cs` and updates `flush_st`. */
m2a_status_t a7xx_blit_emit_cs(struct m2a_cs *cs,
                               struct m2a_flush_state *flush_st,
                               const struct m2a_blit_op *op);

/* Records a 2D hardware clear/copy on `cb`, wiring flush hazards and CB-end flush. */
void a7xx_hw_emit_blit(struct m2a_cmdbuf *cb, const struct m2a_blit_op *op);

#ifdef __cplusplus
}
#endif

#endif /* M2A_A7XX_BLIT_H */
