#ifndef M2A_A7XX_RENDER_H
#define M2A_A7XX_RENDER_H

#include "hw/a7xx/a7xx_blit.h"
#include "hw/a7xx/a7xx_gmem.h"
#include "hw/a7xx/a7xx_pipeline.h"

#ifdef __cplusplus
extern "C" {
#endif

enum a7xx_render_mode_pref {
    A7XX_RP_MODE_AUTO         = 0,
    A7XX_RP_MODE_FORCE_SYSMEM = 1,
    A7XX_RP_MODE_FORCE_GMEM   = 2,
};

enum a7xx_load_op {
    A7XX_LOAD_LOAD      = 0,
    A7XX_LOAD_CLEAR     = 1,
    A7XX_LOAD_DONT_CARE = 2,
};

enum a7xx_store_op {
    A7XX_STORE_STORE     = 0,
    A7XX_STORE_DONT_CARE = 1,
};

struct a7xx_color_attachment {
    struct m2a_bo                *bo;
    uint64_t                      offset;
    const struct a7xx_tex_layout *layout; /* NULL => use format + pitch linearly */
    enum a7xx_pixel_format        format;
    uint32_t                      pitch;
    uint32_t                      mip_level;
    uint32_t                      array_layer;
    enum a7xx_load_op             load_op;
    enum a7xx_store_op            store_op;
    float                         clear_color[4];

    /* M1b GMEM / Memoryless / MSAA Resolve fields (zero-init defaults to 1x backing BO). */
    uint32_t                      samples;
    bool                          memoryless;
    struct m2a_bo                *resolve_bo;
    uint64_t                      resolve_offset;
    const struct a7xx_tex_layout *resolve_layout;
    enum a7xx_pixel_format        resolve_format;
    uint32_t                      resolve_pitch;
    uint32_t                      resolve_mip_level;
    uint32_t                      resolve_array_layer;
};

struct a7xx_ds_attachment {
    struct m2a_bo                *bo;
    uint64_t                      offset;
    const struct a7xx_tex_layout *layout;
    enum a7xx_pixel_format        format;
    uint32_t                      pitch;
    enum a7xx_load_op             depth_load_op;
    enum a7xx_load_op             stencil_load_op;
    enum a7xx_store_op            store_op;
    float                         clear_depth;
    uint8_t                       clear_stencil;

    /* M1b GMEM / Memoryless / MSAA fields. */
    uint32_t                      samples;
    bool                          memoryless;
};

struct a7xx_vertex_buffer_ref {
    struct m2a_bo *bo;
    uint64_t       offset;
    uint32_t       size;
    uint32_t       stride;
};

struct a7xx_bindless_ref {
    struct m2a_bo *bo;
    uint64_t       offset;
    uint32_t       desc_sz; /* M2A_A7XX_BINDLESS_SZ_16 or _64 */
};

struct a7xx_render_draw_cmd {
    const struct a7xx_graphics_pipeline *pipeline;
    const struct a7xx_rasterizer_cso    *rast;
    const struct a7xx_blend_cso         *blend;
    const struct a7xx_depth_stencil_cso *ds;
    const struct a7xx_viewport_scissor_cso *vp;
    const struct a7xx_vertex_input_cso  *vi;

    uint32_t                      vb_count;
    struct a7xx_vertex_buffer_ref vbs[M2A_A7XX_MAX_VERTEX_ATTRS];

    uint32_t                      bindless_mask;
    struct a7xx_bindless_ref      bindless[M2A_A7XX_BINDLESS_BASE_COUNT];

    const uint32_t               *vs_consts;
    uint32_t                      vs_const_dwords;
    uint32_t                      vs_const_dst_vec4;
    const uint32_t               *fs_consts;
    uint32_t                      fs_const_dwords;
    uint32_t                      fs_const_dst_vec4;

    bool                          indexed;
    struct m2a_bo                *index_bo;
    uint64_t                      index_offset;
    enum a7xx_index_size          index_size;
    uint32_t                      max_index_count;

    uint32_t                      vertex_or_index_count;
    uint32_t                      instance_count;
    uint32_t                      first_vertex_or_index;
    int32_t                       vertex_offset;
    uint32_t                      first_instance;
};

struct m2a_render_pass {
    uint32_t                      width;
    uint32_t                      height;
    uint32_t                      color_count;
    struct a7xx_color_attachment  colors[M2A_A7XX_MAX_MRTS];
    bool                          has_ds;
    struct a7xx_ds_attachment     ds;

    const struct a7xx_render_draw_cmd *draws;
    uint32_t                      draw_count;

    struct m2a_bo                *timestamp_bo;
    uint64_t                      timestamp_offset;

    const struct m2a_chip_info   *chip;
    bool                          flush_after; /* flush immediately in pass_end if true */
    struct m2a_cs                *cs;          /* optional external CS for unit tests */

    /* M1b GMEM / Framebuffer Fetch / Binning control. */
    enum a7xx_render_mode_pref    mode_pref;
    bool                          uses_fb_fetch;
    bool                          force_hw_binning;
    bool                          emit_draw_breadcrumbs; /* diagnostic only: write CP_SCRATCH[0..1] around draws */
};

/* Zero-heap-alloc imperative Sysmem + GMEM render pass encoder. */
struct a7xx_render_encoder {
    struct m2a_cmdbuf        *cb;
    struct m2a_device        *dev;
    struct m2a_flush_state   *flush_st;
    struct m2a_flush_state    local_flush;
    struct m2a_bo            *owned_cs_bo;
    struct m2a_cs             owned_cs;
    struct m2a_cs            *cs;
    struct a7xx_gfx_state     gfx;
    const struct m2a_render_pass *pass;
    bool                      active;

    /* M1b GMEM tile rendering state. */
    bool                      use_gmem;
    struct a7xx_gmem_config   gmem;
    struct m2a_bo            *draw_cs_bo;
    struct m2a_cs             draw_cs;
    struct m2a_bo            *state_cs_bo;
    struct m2a_cs             state_cs;
    struct m2a_bo            *vsc_bo;
    struct m2a_bo            *fb_desc_bo;
    uint32_t                  pass_samples;
    uint32_t                  gmem_draw_count;
    bool                      prev_draw_was_fb_fetch;
    bool                      has_prim_override;
    enum a7xx_prim_type       prim_type_override;
    bool                      has_dynamic_blend_constants;
    float                     dynamic_blend_constants[4];
    bool                      has_dynamic_stencil_ref;
    uint8_t                   dynamic_stencil_ref_front;
    uint8_t                   dynamic_stencil_ref_back;
    bool                      prim_restart_valid;
    bool                      prim_restart_enabled;
    uint32_t                  restart_index_cached;
    bool                      encode_failed;
};

/* Evaluates GMEM routing policy and fills `out_cfg` if GMEM tiling is chosen. */
m2a_status_t a7xx_render_plan_gmem(const struct m2a_render_pass *pass,
                                   const struct m2a_chip_info *chip,
                                   bool *out_use_gmem,
                                   struct a7xx_gmem_config *out_cfg);

m2a_status_t a7xx_render_pass_begin(struct m2a_cmdbuf *cb,
                                    const struct m2a_render_pass *pass,
                                    struct a7xx_render_encoder **out_enc);

void a7xx_render_bind_pipeline(struct a7xx_render_encoder *enc,
                               const struct a7xx_graphics_pipeline *pipe);
void a7xx_render_bind_prim_type(struct a7xx_render_encoder *enc,
                                enum a7xx_prim_type prim_type);
void a7xx_render_bind_rasterizer(struct a7xx_render_encoder *enc,
                                 const struct a7xx_rasterizer_cso *rast);
void a7xx_render_bind_blend(struct a7xx_render_encoder *enc,
                            const struct a7xx_blend_cso *blend);
void a7xx_render_bind_depth_stencil(struct a7xx_render_encoder *enc,
                                    const struct a7xx_depth_stencil_cso *ds);
void a7xx_render_bind_viewport_scissor(struct a7xx_render_encoder *enc,
                                       const struct a7xx_viewport_scissor_cso *vp);
void a7xx_render_bind_vertex_input(struct a7xx_render_encoder *enc,
                                   const struct a7xx_vertex_input_cso *vi);
void a7xx_render_bind_vb(struct a7xx_render_encoder *enc, uint32_t binding,
                         struct m2a_bo *bo, uint64_t offset, uint32_t size, uint32_t stride);
void a7xx_render_bind_bindless(struct a7xx_render_encoder *enc, uint32_t set_idx,
                               struct m2a_bo *bo, uint64_t offset, uint32_t desc_sz);
void a7xx_render_set_vs_consts(struct a7xx_render_encoder *enc, uint32_t dst_vec4,
                               const uint32_t *dwords, uint32_t dword_count);
void a7xx_render_set_fs_consts(struct a7xx_render_encoder *enc, uint32_t dst_vec4,
                               const uint32_t *dwords, uint32_t dword_count);
void a7xx_render_set_blend_constants(struct a7xx_render_encoder *enc,
                                     float r, float g, float b, float a);
void a7xx_render_set_stencil_ref(struct a7xx_render_encoder *enc,
                                 uint8_t front_ref, uint8_t back_ref);

void a7xx_render_draw(struct a7xx_render_encoder *enc, uint32_t vertex_count,
                      uint32_t instance_count, uint32_t first_vertex,
                      uint32_t first_instance);

void a7xx_render_draw_indexed(struct a7xx_render_encoder *enc,
                              struct m2a_bo *index_bo, uint64_t index_offset,
                              enum a7xx_index_size index_size, uint32_t max_index_count,
                              uint32_t index_count, uint32_t instance_count,
                              uint32_t first_index, int32_t vertex_offset,
                              uint32_t first_instance);

m2a_status_t a7xx_render_pass_end(struct a7xx_render_encoder *enc);

/* Flushes deferred CCU/UCHE writes at CB end unconditionally to DRAM. */
m2a_status_t a7xx_render_flush_cb_end(struct m2a_cmdbuf *cb);

/* High-level m2a_hw_ops entry point driving begin -> draws -> end. */
void a7xx_hw_emit_render_pass(struct m2a_cmdbuf *cb, const struct m2a_render_pass *pass);

#ifdef __cplusplus
}
#endif

#endif /* M2A_A7XX_RENDER_H */
