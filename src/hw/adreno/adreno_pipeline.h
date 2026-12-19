#ifndef M2A_A7XX_PIPELINE_H
#define M2A_A7XX_PIPELINE_H

#include "hw/adreno/adreno_texture.h"
#include "hw/adreno/adreno_bindless.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M2A_A7XX_MAX_MRTS          8u
#define M2A_A7XX_MAX_VIEWPORTS     4u
#define M2A_A7XX_MAX_VERTEX_ATTRS  16u
#define M2A_A7XX_MAX_VARYINGS      16u
#define M2A_A7XX_MAX_IMMEDIATES    64u
#define M2A_A7XX_REG_INVALID       0xfcu /* regid(63, 0) */

enum a7xx_prim_type {
    A7XX_PRIM_POINTLIST = 9u,
    A7XX_PRIM_LINELIST  = 2u,
    A7XX_PRIM_LINESTRIP = 3u,
    A7XX_PRIM_TRILIST   = 4u,
    A7XX_PRIM_TRIFAN    = 5u,
    A7XX_PRIM_TRISTRIP  = 6u,
    A7XX_PRIM_RECTLIST  = 8u,
};

enum a7xx_index_size {
    A7XX_INDEX_8  = 0u,
    A7XX_INDEX_16 = 1u,
    A7XX_INDEX_32 = 2u,
};

enum a7xx_cull_mode {
    A7XX_CULL_NONE           = 0u,
    A7XX_CULL_FRONT          = 1u,
    A7XX_CULL_BACK           = 2u,
    A7XX_CULL_FRONT_AND_BACK = 3u,
};

enum a7xx_polygon_mode {
    A7XX_POLY_FILL  = 0u,
    A7XX_POLY_LINE  = 1u,
    A7XX_POLY_POINT = 2u,
};

enum a7xx_blend_factor {
    A7XX_FACTOR_ZERO                = 0u,
    A7XX_FACTOR_ONE                 = 1u,
    A7XX_FACTOR_SRC_COLOR           = 4u,
    A7XX_FACTOR_ONE_MINUS_SRC_COLOR = 5u,
    A7XX_FACTOR_SRC_ALPHA           = 6u,
    A7XX_FACTOR_ONE_MINUS_SRC_ALPHA = 7u,
    A7XX_FACTOR_DST_COLOR           = 8u,
    A7XX_FACTOR_ONE_MINUS_DST_COLOR = 9u,
    A7XX_FACTOR_DST_ALPHA           = 10u,
    A7XX_FACTOR_ONE_MINUS_DST_ALPHA = 11u,
    A7XX_FACTOR_CONST_COLOR         = 12u,
    A7XX_FACTOR_ONE_MINUS_CONST_COL = 13u,
    A7XX_FACTOR_CONST_ALPHA         = 14u,
    A7XX_FACTOR_ONE_MINUS_CONST_ALP = 15u,
    A7XX_FACTOR_SRC_ALPHA_SATURATE  = 16u,
    A7XX_FACTOR_SRC1_COLOR          = 20u,
    A7XX_FACTOR_ONE_MINUS_SRC1_COLOR = 21u,
    A7XX_FACTOR_SRC1_ALPHA          = 22u,
    A7XX_FACTOR_ONE_MINUS_SRC1_ALPHA = 23u,
};

enum a7xx_blend_op {
    A7XX_BLEND_ADD              = 0u,
    A7XX_BLEND_SUBTRACT         = 1u,
    A7XX_BLEND_REVERSE_SUBTRACT = 2u,
    A7XX_BLEND_MIN              = 3u,
    A7XX_BLEND_MAX              = 4u,
};

enum a7xx_stencil_op {
    A7XX_STENCIL_KEEP      = 0u,
    A7XX_STENCIL_ZERO      = 1u,
    A7XX_STENCIL_REPLACE   = 2u,
    A7XX_STENCIL_INCR_CLMP = 3u,
    A7XX_STENCIL_DECR_CLMP = 4u,
    A7XX_STENCIL_INVERT    = 5u,
    A7XX_STENCIL_INCR_WRAP = 6u,
    A7XX_STENCIL_DECR_WRAP = 7u,
};

/* Logical varying slots decoupled from compiler internals. */
enum a7xx_varying_slot {
    A7XX_VAR_POS   = 0u,
    A7XX_VAR_PSIZ  = 1u,
    A7XX_VAR_VAR0  = 2u, /* generic varyings 0..15 => VAR0 + i */
    A7XX_VAR_LAYER = 22u,
    A7XX_VAR_PNTC  = 23u,
};

/* --------------------------------------------------------------------------
 * CSO Descriptions & Pre-baked PM4 Command Blobs
 * -------------------------------------------------------------------------- */

struct a7xx_rasterizer_desc {
    enum a7xx_cull_mode    cull_mode;
    bool                   front_cw;
    bool                   depth_clip_enable;
    bool                   depth_clamp_enable;
    bool                   depth_bias_enable;
    bool                   raster_discard;
    enum a7xx_polygon_mode polygon_mode;
    float                  line_width;
};

struct a7xx_rasterizer_cso {
    uint32_t       pm4_blob[48];
    uint32_t       pm4_dwords;
    bool           depth_clamp_enable;
    struct m2a_bo *state_bo;
    uint64_t       state_iova;
    uint32_t       state_dwords;
};

struct a7xx_blend_attachment_desc {
    bool                   blend_enable;
    enum a7xx_blend_factor src_color;
    enum a7xx_blend_factor dst_color;
    enum a7xx_blend_op     color_op;
    enum a7xx_blend_factor src_alpha;
    enum a7xx_blend_factor dst_alpha;
    enum a7xx_blend_op     alpha_op;
    uint8_t                write_mask; /* RGBA bitmask [0..3], default 0xf unless write_mask_none */
    bool                   write_mask_none;
};

struct a7xx_blend_desc {
    uint32_t                          mrt_count;
    struct a7xx_blend_attachment_desc attachments[M2A_A7XX_MAX_MRTS];
    float                             blend_constants[4];
    uint32_t                          sample_mask; /* 0 => 0xffff */
    bool                              alpha_to_coverage;
    bool                              alpha_to_one;
};

struct a7xx_blend_cso {
    uint32_t       pm4_blob[64];
    uint32_t       pm4_dwords;
    uint32_t       mrt_count;
    bool           alpha_to_coverage;
    uint8_t        active_write_mask;
    struct m2a_bo *state_bo;
    uint64_t       state_iova;
    uint32_t       state_dwords;
};

struct a7xx_stencil_face_desc {
    enum a7xx_compare_op compare_op;
    enum a7xx_stencil_op fail_op;
    enum a7xx_stencil_op pass_op;
    enum a7xx_stencil_op depth_fail_op;
    uint8_t              compare_mask;
    uint8_t              write_mask;
    uint8_t              reference;
};

struct a7xx_depth_stencil_desc {
    bool                         has_depth;
    bool                         has_stencil;
    bool                         depth_test_enable;
    bool                         depth_write_enable;
    enum a7xx_compare_op         depth_compare_op;
    bool                         depth_clamp_enable;
    bool                         depth_bounds_enable;
    float                        depth_bounds_min;
    float                        depth_bounds_max;
    bool                         stencil_test_enable;
    bool                         late_z;
    struct a7xx_stencil_face_desc front;
    struct a7xx_stencil_face_desc back;
};

struct a7xx_depth_stencil_cso {
    uint32_t       pm4_blob[32];
    uint32_t       pm4_dwords;
    bool           depth_test_enable;
    bool           depth_write_enable;
    bool           stencil_write_enable;
    bool           late_z;
    struct m2a_bo *state_bo;
    uint64_t       state_iova;
    uint32_t       state_dwords;
};

struct a7xx_viewport {
    float x;
    float y;
    float width;
    float height;
    float min_depth;
    float max_depth;
};

struct a7xx_scissor {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

struct a7xx_viewport_scissor_desc {
    uint32_t            viewport_count;
    struct a7xx_viewport viewports[M2A_A7XX_MAX_VIEWPORTS];
    struct a7xx_scissor  scissors[M2A_A7XX_MAX_VIEWPORTS];
    bool                depth_clamp_enable;
    bool                negative_one_to_one_z;
};

struct a7xx_viewport_scissor_cso {
    uint32_t pm4_blob[96];
    uint32_t pm4_dwords;
    uint32_t viewport_count;
    bool     scissor_valid;
    uint32_t scissor_min_x;
    uint32_t scissor_min_y;
    uint32_t scissor_max_x; /* exclusive */
    uint32_t scissor_max_y; /* exclusive */
};

struct a7xx_vertex_binding_desc {
    uint32_t stride;
    bool     instanced;
    uint32_t step_rate; /* 1 for standard per-instance */
};

struct a7xx_vertex_attrib_desc {
    uint32_t               location;
    uint32_t               binding;
    enum a7xx_pixel_format format;
    uint32_t               offset;
};

struct a7xx_vertex_input_desc {
    uint32_t                       binding_count;
    struct a7xx_vertex_binding_desc bindings[M2A_A7XX_MAX_VERTEX_ATTRS];
    uint32_t                       attrib_count;
    struct a7xx_vertex_attrib_desc attribs[M2A_A7XX_MAX_VERTEX_ATTRS];
};

struct a7xx_vertex_input_cso {
    uint32_t       pm4_blob[96];
    uint32_t       pm4_dwords;
    uint32_t       attrib_count;
    uint32_t       binding_count;
    uint32_t       binding_strides[M2A_A7XX_MAX_VERTEX_ATTRS];
    struct m2a_bo *state_bo;
    uint64_t       state_iova;
    uint32_t       state_dwords;
};

/* --------------------------------------------------------------------------
 * Shader Stage Metadata & Linked Graphics Pipeline
 * -------------------------------------------------------------------------- */

struct a7xx_vs_input_meta {
    uint8_t location;
    uint8_t regid;
    uint8_t compmask;
};

struct a7xx_vs_output_meta {
    uint8_t slot; /* enum a7xx_varying_slot */
    uint8_t regid;
    uint8_t compmask;
};

struct a7xx_fs_input_meta {
    uint8_t slot;   /* enum a7xx_varying_slot */
    uint8_t inloc;  /* scalar component offset in VPC */
    uint8_t compmask;
    uint8_t regid;
    bool    flat;
};

struct a7xx_vs_desc {
    struct m2a_bo             *shader_bo;
    uint64_t                   shader_offset;
    uint32_t                   shader_bytes;
    uint32_t                   full_regs;
    uint32_t                   half_regs;
    uint32_t                   branchstack;
    uint32_t                   constlen_vec4;
    bool                       merged_regs;
    bool                       early_preamble;
    bool                       uses_bindless_tex;
    bool                       uses_bindless_samp;
    bool                       uses_bindless_ibo;
    bool                       uses_bindless_ubo;
    uint32_t                   num_samp;
    uint8_t                    vertexid_regid;
    uint8_t                    instanceid_regid;
    uint32_t                   input_count;
    struct a7xx_vs_input_meta  inputs[M2A_A7XX_MAX_VERTEX_ATTRS];
    uint32_t                   output_count;
    struct a7xx_vs_output_meta outputs[M2A_A7XX_MAX_VARYINGS];
    uint32_t                   immediate_dwords;
    uint32_t                   immediates_dst_vec4;
    uint32_t                   immediates[M2A_A7XX_MAX_IMMEDIATES];
    bool                       has_consts_ubo;
    uint32_t                   consts_ubo_slot;
    uint32_t                   constant_data_offset;
    uint32_t                   constant_data_size;
    bool                       has_driver_params_ubo;
    uint32_t                   driver_params_ubo_slot;
    uint32_t                   driver_params_ubo_size;
    uint32_t                   num_driver_params;
    uint32_t                   driver_params_dst_vec4;
    struct m2a_bo             *driver_params_bo;
    uint32_t                   pvtmem_bytes;
    bool                       pvtmem_per_wave;
    struct m2a_bo             *pvtmem_bo;
    uint32_t                   pvtmem_per_fiber;
    uint32_t                   pvtmem_per_sp;
};

struct a7xx_fs_prefetch_meta {
    uint8_t  src;
    uint8_t  samp_id;
    uint8_t  tex_id;
    uint16_t samp_bindless_id;
    uint16_t tex_bindless_id;
    uint8_t  dst;
    uint8_t  wrmask;
    bool     half_precision;
    bool     bindless;
};

struct a7xx_fs_desc {
    struct m2a_bo             *shader_bo;
    uint64_t                   shader_offset;
    uint32_t                   shader_bytes;
    uint32_t                   full_regs;
    uint32_t                   half_regs;
    uint32_t                   branchstack;
    uint32_t                   constlen_vec4;
    bool                       merged_regs;
    bool                       double_threadsize;
    bool                       early_preamble;
    bool                       prefetch_end_of_quad;
    bool                       need_full_quad;
    bool                       need_pixlod;
    bool                       uses_bindless_tex;
    bool                       uses_bindless_samp;
    bool                       uses_bindless_ibo;
    bool                       uses_bindless_ubo;
    uint32_t                   num_samp;
    uint32_t                   total_in;
    /* Indexed matching Mesa IJ_COUNT: persp_pix, persp_cent, persp_samp,
     * linear_pix, linear_cent, linear_samp, center_rhw. Unbound = 0xfc. */
    uint8_t                    ij_regid[7];
    uint8_t                    coord_regid;
    uint8_t                    zwcoord_regid;
    uint8_t                    face_regid;
    uint8_t                    samp_id_regid;
    uint8_t                    smask_in_regid;
    uint8_t                    fragcoord_compmask;
    bool                       frag_face;
    bool                       uses_fb_fetch;
    uint8_t                    fbfetch_mrt_mask;
    bool                       dual_src_blend;
    bool                       per_samp;
    bool                       has_kill;
    bool                       no_earlyz;
    bool                       early_fragment_tests;
    bool                       writes_pos;
    bool                       writes_smask;
    bool                       writes_stencilref;
    uint32_t                   prefetch_count;
    struct a7xx_fs_prefetch_meta prefetches[4];
    uint32_t                   input_count;
    struct a7xx_fs_input_meta  inputs[M2A_A7XX_MAX_VARYINGS];
    uint8_t                    mrt_regid[M2A_A7XX_MAX_MRTS];
    uint8_t                    mrt_half_mask;
    uint8_t                    posz_regid;
    uint32_t                   aliased_components;
    uint32_t                   immediate_dwords;
    uint32_t                   immediates_dst_vec4;
    uint32_t                   immediates[M2A_A7XX_MAX_IMMEDIATES];
    bool                       has_consts_ubo;
    uint32_t                   consts_ubo_slot;
    uint32_t                   constant_data_offset;
    uint32_t                   constant_data_size;
    bool                       has_driver_params_ubo;
    uint32_t                   driver_params_ubo_slot;
    uint32_t                   driver_params_ubo_size;
    uint32_t                   num_driver_params;
    uint32_t                   driver_params_dst_vec4;
    struct m2a_bo             *driver_params_bo;
    uint32_t                   pvtmem_bytes;
    bool                       pvtmem_per_wave;
    struct m2a_bo             *pvtmem_bo;
    uint32_t                   pvtmem_per_fiber;
    uint32_t                   pvtmem_per_sp;
};

struct a7xx_graphics_pipeline_desc {
    struct a7xx_vs_desc    vs;
    struct a7xx_fs_desc    fs;
    enum a7xx_prim_type    prim_type;
    uint32_t               samples; /* 0 = inherit renderpass samples; 1/2/4/8 = explicit */
    uint32_t               mrt_count;
    enum a7xx_pixel_format mrt_formats[M2A_A7XX_MAX_MRTS];
    const struct m2a_chip_info *chip;
};

struct a7xx_graphics_pipeline {
    struct m2a_bo          *vs_bo;
    struct m2a_bo          *fs_bo;
    struct m2a_bo          *aux_bos[4];
    enum a7xx_prim_type     prim_type;
    uint32_t                samples;
    uint32_t                mrt_count;
    uint8_t                 written_mrt_mask;
    uint8_t                 fbfetch_mrt_mask;
    bool                    uses_fb_fetch;
    bool                    fs_force_late_z;
    bool                    fs_has_kill;
    bool                    fs_early_fragment_tests;
    bool                    vs_direct_driver_params;
    uint32_t                vs_driver_params_dst_vec4;
    enum a7xx_pixel_format  mrt_formats[M2A_A7XX_MAX_MRTS];
    uint32_t                prog_blob[512];
    uint32_t                prog_dwords;
    struct m2a_bo          *state_bo;
    uint64_t                state_iova;
    uint32_t                state_dwords;
};

/* --------------------------------------------------------------------------
 * Dirty-bit Tracking & Shadow Binding Deduplication
 * -------------------------------------------------------------------------- */

enum a7xx_dirty_bit {
    A7XX_DIRTY_PIPELINE   = 1u << 0,
    A7XX_DIRTY_RAST       = 1u << 1,
    A7XX_DIRTY_BLEND      = 1u << 2,
    A7XX_DIRTY_DS         = 1u << 3,
    A7XX_DIRTY_VP_SCISSOR = 1u << 4,
    A7XX_DIRTY_VFD_ATTRS  = 1u << 5,
    A7XX_DIRTY_VFD_BUFS   = 1u << 6,
    A7XX_DIRTY_BINDLESS   = 1u << 7,
    A7XX_DIRTY_VS_CONSTS  = 1u << 8,
    A7XX_DIRTY_FS_CONSTS  = 1u << 9,
};

struct a7xx_const_push {
    const uint32_t *dwords;
    uint32_t        dword_count;
    uint32_t        dst_vec4;
};

struct a7xx_gfx_state {
    uint32_t                             dirty_mask;
    const struct a7xx_graphics_pipeline *pipeline;
    const struct a7xx_rasterizer_cso    *rast;
    const struct a7xx_blend_cso         *blend;
    const struct a7xx_depth_stencil_cso *ds;
    const struct a7xx_viewport_scissor_cso *vp;
    const struct a7xx_vertex_input_cso  *vi;

    /* Shadow vertex buffer state for VFD_FETCH(i) dedup. */
    uint64_t vb_iova[M2A_A7XX_MAX_VERTEX_ATTRS];
    uint32_t vb_size[M2A_A7XX_MAX_VERTEX_ATTRS];
    uint32_t vb_stride[M2A_A7XX_MAX_VERTEX_ATTRS];
    uint32_t vb_active_mask;

    /* Shadow bindless sets (Set 0..5) for dedup. */
    uint64_t set_iova[M2A_A7XX_BINDLESS_BASE_COUNT];
    uint32_t set_desc_sz[M2A_A7XX_BINDLESS_BASE_COUNT];
    uint32_t set_mask;

    struct a7xx_const_push vs_consts;
    struct a7xx_const_push fs_consts;

    /* Counters for Tier 1 telemetry / tests. */
    uint32_t cso_flushes;
    uint32_t dedup_skips;
};

/* Emits A750 MSAA sample configuration across SP_TP, GRAS, and RB blocks. */
m2a_status_t a7xx_cs_emit_blob(struct m2a_cs *cs, const uint32_t *blob, uint32_t dwords);
uint32_t adreno_translate_cso_blob(const struct m2a_chip_info *chip,
                                   const uint32_t *in_words, uint32_t in_dwords,
                                   uint32_t *out_words, uint32_t out_cap_dwords);
void a7xx_emit_msaa_state(struct m2a_cs *cs, uint32_t samples, bool msaa_disable);

/* Pre-bakes CSO state blobs. */
m2a_status_t a7xx_rasterizer_cso_bake(struct a7xx_rasterizer_cso *out,
                                      const struct a7xx_rasterizer_desc *desc);
m2a_status_t a7xx_blend_cso_bake(struct a7xx_blend_cso *out,
                                 const struct a7xx_blend_desc *desc);
m2a_status_t a7xx_depth_stencil_cso_bake(struct a7xx_depth_stencil_cso *out,
                                         const struct a7xx_depth_stencil_desc *desc);
m2a_status_t a7xx_viewport_scissor_cso_bake(struct a7xx_viewport_scissor_cso *out,
                                            const struct a7xx_viewport_scissor_desc *desc);
m2a_status_t a7xx_vertex_input_cso_bake(struct a7xx_vertex_input_cso *out,
                                        const struct a7xx_vertex_input_desc *desc);
m2a_status_t a7xx_graphics_pipeline_bake(struct a7xx_graphics_pipeline *out,
                                         const struct a7xx_graphics_pipeline_desc *desc);

/* Initializes and updates dirty state on `st`. Pointer equality deduplicates CSOs. */
void a7xx_gfx_state_reset(struct a7xx_gfx_state *st);
void a7xx_gfx_state_bind_pipeline(struct a7xx_gfx_state *st,
                                  const struct a7xx_graphics_pipeline *pipe);
void a7xx_gfx_state_bind_rasterizer(struct a7xx_gfx_state *st,
                                    const struct a7xx_rasterizer_cso *rast);
void a7xx_gfx_state_bind_blend(struct a7xx_gfx_state *st,
                               const struct a7xx_blend_cso *blend);
void a7xx_gfx_state_bind_depth_stencil(struct a7xx_gfx_state *st,
                                       const struct a7xx_depth_stencil_cso *ds);
void a7xx_gfx_state_bind_viewport_scissor(struct a7xx_gfx_state *st,
                                          const struct a7xx_viewport_scissor_cso *vp);
void a7xx_gfx_state_bind_vertex_input(struct a7xx_gfx_state *st,
                                      const struct a7xx_vertex_input_cso *vi);
void a7xx_gfx_state_bind_vb(struct a7xx_gfx_state *st, uint32_t binding,
                            uint64_t iova, uint32_t size, uint32_t stride);
void a7xx_gfx_state_bind_bindless(struct a7xx_gfx_state *st, uint32_t set_idx,
                                  uint64_t iova, uint32_t desc_sz);
void a7xx_gfx_state_set_vs_consts(struct a7xx_gfx_state *st, uint32_t dst_vec4,
                                  const uint32_t *dwords, uint32_t dword_count);
void a7xx_gfx_state_set_fs_consts(struct a7xx_gfx_state *st, uint32_t dst_vec4,
                                  const uint32_t *dwords, uint32_t dword_count);

/* Scans dirty bits via __builtin_ctz and emits only modified state packets. */
m2a_status_t a7xx_gfx_state_flush_dirty(struct a7xx_gfx_state *st, struct m2a_cs *cs);

/* Emits a single dirty group flag or z-mode update into `cs` (used for CP_SET_DRAW_STATE sub-IBs). */
m2a_status_t a7xx_gfx_state_emit_flag(struct a7xx_gfx_state *st, uint32_t flag, struct m2a_cs *cs);
m2a_status_t a7xx_gfx_state_emit_z_mode(const struct a7xx_gfx_state *st, struct m2a_cs *cs);

struct m2a_shader_bin;

/* Populate A7xx VS/FS pipeline stage descriptors from a compiled m2a_shader_bin. */
void a7xx_vs_desc_apply_shader_bin(struct a7xx_vs_desc *vs,
                                   const struct m2a_shader_bin *vs_bin);
void a7xx_fs_desc_apply_shader_bin(struct a7xx_fs_desc *fs,
                                   const struct m2a_shader_bin *fs_bin,
                                   bool *out_uses_fb_fetch);

#ifdef __cplusplus
}
#endif

#endif /* M2A_A7XX_PIPELINE_H */
