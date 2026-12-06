#ifndef M2A_CB_TRACE_H
#define M2A_CB_TRACE_H

#include "m2a/m2a_types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct m2a_shader_bin;
struct a7xx_vs_desc;
struct a7xx_fs_desc;
struct a7xx_blend_desc;
struct a7xx_depth_stencil_desc;
struct a7xx_rasterizer_desc;
struct a7xx_vertex_input_desc;
struct a7xx_viewport_scissor_desc;
struct a7xx_tex_desc;
struct a7xx_sampler_desc;
struct m2a_render_pass;
struct a7xx_gmem_config;

#define M2A_CB_TRACE_MAGIC          0x5441324du /* 'M2AT' */
#define M2A_CB_TRACE_META_MAGIC     0x4D32414Du /* 'M2AM' */
#define M2A_CB_TRACE_VERSION        1u
#define M2A_CB_TRACE_PROC_LEN       32u
#define M2A_CB_TRACE_NAME_LEN       64u
#define M2A_CB_TRACE_PATH_LEN       256u
#define M2A_CB_TRACE_MAX_IO         64u
#define M2A_CB_TRACE_MAX_PREFETCH   4u
#define M2A_CB_TRACE_MAX_UBO_RANGES 64u
#define M2A_CB_TRACE_MAX_IMMS       64u
#define M2A_CB_TRACE_MAX_MRTS       8u
#define M2A_CB_TRACE_MAX_VIEWPORTS  4u
#define M2A_CB_TRACE_MAX_ATTRS      16u
#define M2A_CB_TRACE_MAX_BUF_SNAP   65536u /* 64 KiB cap per unique buffer slice */

enum m2a_trace_shader_flags {
    M2A_TSF_EARLY_PREAMBLE        = 1u << 0,
    M2A_TSF_USES_FBFETCH          = 1u << 1,
    M2A_TSF_DUAL_SRC_BLEND        = 1u << 2,
    M2A_TSF_WRITES_POS            = 1u << 3,
    M2A_TSF_WRITES_SMASK          = 1u << 4,
    M2A_TSF_WRITES_PSIZE          = 1u << 5,
    M2A_TSF_FRAG_FACE             = 1u << 6,
    M2A_TSF_NEED_FULL_QUAD        = 1u << 7,
    M2A_TSF_NEED_PIXLOD           = 1u << 8,
    M2A_TSF_PREFETCH_EOQ          = 1u << 9,
    M2A_TSF_MERGED_REGS           = 1u << 10,
    M2A_TSF_DOUBLE_THREADSIZE     = 1u << 11,
    M2A_TSF_FORCE_LINEAR_DISPATCH = 1u << 12,
    M2A_TSF_SLOTS_A7XX            = 1u << 13, /* I/O slots already converted to A7xx space */
    M2A_TSF_PVTMEM_PER_WAVE       = 1u << 14,
    M2A_TSF_BINDLESS_TEX          = 1u << 15,
    M2A_TSF_BINDLESS_SAMP         = 1u << 16,
    M2A_TSF_BINDLESS_IBO          = 1u << 17,
    M2A_TSF_BINDLESS_UBO          = 1u << 18,
};

enum m2a_trace_op_kind {
    M2A_TRACE_OP_DRAW     = 0u,
    M2A_TRACE_OP_DISPATCH = 1u,
};

enum m2a_trace_bind_stage {
    M2A_TRACE_STAGE_VB = 0u,
    M2A_TRACE_STAGE_VS = 1u,
    M2A_TRACE_STAGE_FS = 2u,
    M2A_TRACE_STAGE_CS = 3u,
};

struct m2a_trace_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t cb_seq;
    char     proc_name[M2A_CB_TRACE_PROC_LEN];
    uint32_t shader_count;
    uint32_t rp_count;
    uint32_t op_count;
    uint32_t buf_bind_count;
    uint32_t tex_bind_count;
    uint32_t samp_bind_count;
    uint32_t buffer_count;
    uint32_t texture_count;
    uint32_t sampler_count;
    uint32_t reserved0;
    uint64_t shaders_offset;
    uint64_t rps_offset;
    uint64_t ops_offset;
    uint64_t buf_binds_offset;
    uint64_t tex_binds_offset;
    uint64_t samp_binds_offset;
    uint64_t buffers_offset;
    uint64_t textures_offset;
    uint64_t samplers_offset;
    uint64_t payload_offset;
    uint64_t payload_bytes;
    uint64_t total_bytes;
    uint64_t reserved1;
};

struct m2a_trace_shader_io {
    uint8_t slot;
    uint8_t regid;
    uint8_t inloc;
    uint8_t compmask;
    uint8_t half;
    uint8_t flat;
    uint8_t sysval;
    uint8_t bary;
};

struct m2a_trace_prefetch {
    uint8_t  src;
    uint8_t  samp_id;
    uint8_t  tex_id;
    uint8_t  dst;
    uint8_t  wrmask;
    uint8_t  half_precision;
    uint8_t  bindless;
    uint8_t  reserved;
    uint16_t samp_bindless_id;
    uint16_t tex_bindless_id;
};

struct m2a_trace_ubo_range {
    uint32_t block;
    uint32_t dst_offset_bytes;
    uint32_t src_start_bytes;
    uint32_t src_end_bytes;
    uint16_t bindless_base;
    uint8_t  bindless;
    uint8_t  reserved;
};

struct m2a_trace_shader {
    uint32_t stage;
    uint32_t flags;
    char     name[M2A_CB_TRACE_NAME_LEN];
    char     metallib_path[M2A_CB_TRACE_PATH_LEN];
    uint32_t gpu_id;
    uint32_t chip_id;
    uint32_t code_bytes;
    uint32_t code_dwords;
    uint32_t instrlen;
    uint32_t constlen;
    uint32_t pvtmem_bytes;
    uint32_t shared_bytes;
    uint32_t branchstack;
    uint32_t full_regs;
    uint32_t half_regs;
    uint32_t local_size[3];
    uint32_t num_ubos;
    uint32_t num_ssbos;
    uint32_t num_images;
    uint32_t num_textures;
    uint32_t num_samplers;

    uint8_t  fragcoord_compmask;
    uint8_t  vertexid_regid;
    uint8_t  instanceid_regid;
    uint8_t  local_id_regid;
    uint8_t  linear_local_id_regid;
    uint8_t  workgroup_id_regid;
    uint8_t  workgroup_size_regid;
    uint8_t  workgroup_offset_regid;
    uint8_t  coord_regid;
    uint8_t  zwcoord_regid;
    uint8_t  face_regid;
    uint8_t  samp_id_regid;
    uint8_t  smask_in_regid;
    uint8_t  posz_regid;
    uint8_t  mrt_half_mask;
    uint8_t  pad0;
    uint8_t  ij_regid[7];
    uint8_t  pad1;
    uint8_t  mrt_regid[M2A_CB_TRACE_MAX_MRTS];

    uint32_t total_in;
    uint32_t aliased_components;
    uint32_t inputs_count;
    uint32_t outputs_count;
    uint32_t prefetch_count;
    uint32_t num_ubo_ranges;

    struct m2a_trace_shader_io inputs[M2A_CB_TRACE_MAX_IO];
    struct m2a_trace_shader_io outputs[M2A_CB_TRACE_MAX_IO];
    struct m2a_trace_prefetch  prefetches[M2A_CB_TRACE_MAX_PREFETCH];
    struct m2a_trace_ubo_range ubo_ranges[M2A_CB_TRACE_MAX_UBO_RANGES];

    uint32_t constant_data_bytes;
    uint32_t imm_dst_vec4;
    uint32_t imm_dwords;
    uint32_t immediates[M2A_CB_TRACE_MAX_IMMS];
    int32_t  consts_ubo_idx;
    uint32_t constant_data_offset;
    int32_t  driver_params_ubo_idx;
    uint32_t driver_params_ubo_size;
    uint32_t num_driver_params;
    uint32_t driver_params_dst_vec4;
    uint64_t code_payload_off;
    uint64_t const_payload_off;
};

struct m2a_trace_color_attach {
    uint32_t format;
    uint32_t load_action;
    uint32_t store_action;
    float    clear_color[4];
    uint8_t  ubwc;
    uint8_t  memoryless;
    uint8_t  has_resolve;
    uint8_t  pad0;
    uint32_t mip_levels;
    uint32_t mip_level;
    uint32_t array_layer;
    uint32_t samples;
    uint32_t resolve_format;
    uint32_t resolve_mip_level;
    uint32_t resolve_array_layer;
};

struct m2a_trace_rp {
    uint32_t width;
    uint32_t height;
    uint32_t sample_count;
    uint32_t use_gmem;
    uint32_t mode_pref;
    uint32_t color_count;
    struct m2a_trace_color_attach colors[M2A_CB_TRACE_MAX_MRTS];
    uint8_t  has_ds;
    uint8_t  ds_ubwc;
    uint8_t  ds_memoryless;
    uint8_t  fb_fetch;
    uint32_t ds_format;
    uint32_t depth_load;
    uint32_t depth_store;
    uint32_t stencil_load;
    uint32_t stencil_store;
    float    clear_depth;
    uint32_t clear_stencil;
    uint32_t ds_samples;
    uint32_t bin_w;
    uint32_t bin_h;
    uint32_t nbins_x;
    uint32_t nbins_y;
    uint32_t gmem_used_bytes;
    uint32_t ccu_color_offset;
    uint32_t vpc_attr_base;
    uint32_t hw_binning;
    uint32_t op_start;
    uint32_t op_count;
};

struct m2a_trace_blend_attach {
    uint8_t blend_enable;
    uint8_t src_color;
    uint8_t dst_color;
    uint8_t color_op;
    uint8_t src_alpha;
    uint8_t dst_alpha;
    uint8_t alpha_op;
    uint8_t write_mask;
};

struct m2a_trace_stencil_face {
    uint8_t compare_op;
    uint8_t fail_op;
    uint8_t pass_op;
    uint8_t depth_fail_op;
    uint8_t compare_mask;
    uint8_t write_mask;
    uint8_t reference;
    uint8_t pad0;
};

struct m2a_trace_vtx_binding {
    uint32_t stride;
    uint32_t step_rate;
    uint8_t  instanced;
    uint8_t  pad[3];
};

struct m2a_trace_vtx_attrib {
    uint32_t location;
    uint32_t binding;
    uint32_t format;
    uint32_t offset;
};

struct m2a_trace_viewport {
    float x;
    float y;
    float width;
    float height;
    float min_depth;
    float max_depth;
};

struct m2a_trace_scissor {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

struct m2a_trace_op {
    uint32_t rp_idx;
    uint32_t op_kind;
    uint32_t vs_idx;
    uint32_t fs_idx;
    uint32_t cs_idx;
    uint32_t prim_type;
    uint32_t pipeline_samples;
    uint32_t mrt_count;
    uint32_t mrt_formats[M2A_CB_TRACE_MAX_MRTS];

    uint32_t blend_mrt_count;
    uint32_t blend_sample_mask;
    float    blend_constants[4];
    uint8_t  alpha_to_coverage;
    uint8_t  alpha_to_one;
    uint8_t  pad_b[2];
    struct m2a_trace_blend_attach blend_attachments[M2A_CB_TRACE_MAX_MRTS];

    uint8_t  ds_has_depth;
    uint8_t  ds_has_stencil;
    uint8_t  ds_depth_test;
    uint8_t  ds_depth_write;
    uint8_t  ds_depth_compare_op;
    uint8_t  ds_depth_clamp;
    uint8_t  ds_depth_bounds;
    uint8_t  ds_stencil_test;
    uint8_t  ds_late_z;
    uint8_t  pad_ds[3];
    float    ds_bounds_min;
    float    ds_bounds_max;
    struct m2a_trace_stencil_face ds_front;
    struct m2a_trace_stencil_face ds_back;
    uint32_t stencil_ref_front;
    uint32_t stencil_ref_back;

    uint8_t  rast_cull_mode;
    uint8_t  rast_front_cw;
    uint8_t  rast_depth_clip;
    uint8_t  rast_depth_clamp;
    uint8_t  rast_depth_bias_enable;
    uint8_t  rast_discard;
    uint8_t  rast_polygon_mode;
    uint8_t  pad_r;
    float    rast_line_width;
    float    rast_depth_bias;
    float    rast_depth_bias_slope;
    float    rast_depth_bias_clamp;

    uint32_t vi_binding_count;
    uint32_t vi_attrib_count;
    struct m2a_trace_vtx_binding vi_bindings[M2A_CB_TRACE_MAX_ATTRS];
    struct m2a_trace_vtx_attrib  vi_attribs[M2A_CB_TRACE_MAX_ATTRS];

    uint32_t is_indexed;
    uint32_t index_type;
    uint32_t index_count;
    uint32_t instance_count;
    uint32_t vertex_count;
    uint32_t vertex_start;
    uint32_t index_offset;
    int32_t  base_vertex;
    uint32_t base_instance;
    uint32_t index_buf_idx;

    uint32_t viewport_count;
    uint8_t  negative_one_to_one_z;
    uint8_t  pad_vp[3];
    struct m2a_trace_viewport viewports[M2A_CB_TRACE_MAX_VIEWPORTS];
    struct m2a_trace_scissor  scissors[M2A_CB_TRACE_MAX_VIEWPORTS];

    uint32_t buf_bind_start;
    uint32_t buf_bind_count;
    uint32_t tex_bind_start;
    uint32_t tex_bind_count;
    uint32_t samp_bind_start;
    uint32_t samp_bind_count;

    uint32_t vs_const_dwords;
    uint32_t vs_const_dst_vec4;
    uint32_t fs_const_dwords;
    uint32_t fs_const_dst_vec4;
    uint64_t vs_const_payload_off;
    uint64_t fs_const_payload_off;

    uint32_t cs_local_size[3];
    uint32_t cs_workgroups[3];
};

struct m2a_trace_buf_bind {
    uint32_t stage;
    uint32_t slot;
    uint32_t size;
    uint32_t stride;
    uint32_t offset;
    uint32_t inline_data_idx;
};

struct m2a_trace_tex_bind {
    uint32_t stage;
    uint32_t slot;
    uint32_t tex_idx;
};

struct m2a_trace_samp_bind {
    uint32_t stage;
    uint32_t slot;
    uint32_t samp_idx;
};

struct m2a_trace_buffer_snap {
    uint32_t orig_size;
    uint32_t snap_bytes;
    uint64_t payload_off;
};

struct m2a_trace_texture_desc {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t format;
    uint32_t mip_levels;
    uint32_t sample_count;
    uint32_t usage;
    uint32_t tex_type;
    uint32_t array_layers;
    uint32_t pitch;
    uint8_t  ubwc;
    uint8_t  pad[3];
    uint32_t payload_bytes;
    uint64_t payload_off;
};

struct m2a_trace_sampler_desc {
    uint8_t  mag_filter;
    uint8_t  min_filter;
    uint8_t  mip_filter;
    uint8_t  wrap_s;
    uint8_t  wrap_t;
    uint8_t  wrap_r;
    uint8_t  compare_enable;
    uint8_t  compare_func;
    uint8_t  unnormalized_coords;
    uint8_t  pad[3];
    uint32_t max_aniso;
    float    min_lod;
    float    max_lod;
    float    mip_lod_bias;
    uint32_t border_color_idx;
};

/* --------------------------------------------------------------------------
 * Zero-Overhead Runtime Gate & Recorder API
 * -------------------------------------------------------------------------- */

struct m2a_cb_recorder;

enum m2a_trace_out_mode {
    M2A_TRACE_OUT_OFF        = 0,
    M2A_TRACE_OUT_FILE       = 1,
    M2A_TRACE_OUT_LOG_ON_ERR = 2,
    M2A_TRACE_OUT_LOG_ALL    = 3,
};

typedef void (*m2a_trace_log_fn)(void *ctx, const char *line);

struct m2a_trace_draw_rec {
    uint32_t vs_idx;
    uint32_t fs_idx;
    uint32_t prim_type;
    uint32_t pipeline_samples;
    uint32_t mrt_count;
    uint32_t mrt_formats[M2A_CB_TRACE_MAX_MRTS];

    const struct a7xx_blend_desc            *blend;
    const struct a7xx_depth_stencil_desc    *ds;
    const struct a7xx_rasterizer_desc       *rast;
    const struct a7xx_vertex_input_desc     *vi;
    const struct a7xx_viewport_scissor_desc *vp;

    float    depth_bias;
    float    depth_bias_slope;
    float    depth_bias_clamp;
    uint32_t stencil_ref_front;
    uint32_t stencil_ref_back;

    bool     is_indexed;
    uint32_t index_type;
    uint32_t index_count;
    uint32_t instance_count;
    uint32_t vertex_count;
    uint32_t vertex_start;
    uint32_t index_offset;
    int32_t  base_vertex;
    uint32_t base_instance;
    uint32_t index_buf_idx;
};

#if defined(M2A_ENABLE_CB_TRACE) && M2A_ENABLE_CB_TRACE

extern atomic_int g_m2a_trace_state; /* 0=uninit, 1=disabled, 2=enabled */

void                    m2a_trace_init_once(void);
void                    m2a_trace_reinit_for_test(void);
enum m2a_trace_out_mode m2a_trace_get_mode(void);

static inline bool m2a_trace_is_enabled(void) {
    int st = atomic_load_explicit(&g_m2a_trace_state, memory_order_acquire);
    if (__builtin_expect(st == 0, 0)) {
        m2a_trace_init_once();
        st = atomic_load_explicit(&g_m2a_trace_state, memory_order_acquire);
    }
    return __builtin_expect(st == 2, 0);
}

#define M2A_TRACE_ENABLED() (__builtin_expect(m2a_trace_is_enabled(), 0))

struct m2a_cb_recorder *m2a_cb_recorder_create(void);
void                    m2a_cb_recorder_destroy(struct m2a_cb_recorder *rec);

/* Deduplicated shader registration (returns UINT32_MAX on OOM/error). */
uint32_t m2a_cb_recorder_add_shader_bin(struct m2a_cb_recorder *rec,
                                        const struct m2a_shader_bin *bin,
                                        const char *name,
                                        const char *metallib_path);
uint32_t m2a_cb_recorder_add_shader_raw(struct m2a_cb_recorder *rec,
                                        const struct m2a_trace_shader *sh,
                                        const void *code_bytes,
                                        const void *const_bytes);

/* Deduplicated buffer snapshot (clamped to M2A_CB_TRACE_MAX_BUF_SNAP). */
uint32_t m2a_cb_recorder_add_buffer_snap(struct m2a_cb_recorder *rec,
                                         const void *key_ptr,
                                         uint64_t key_off,
                                         const void *data,
                                         uint32_t orig_size,
                                         uint32_t snap_bytes);

/* Deduplicated texture / sampler descriptors. */
uint32_t m2a_cb_recorder_add_texture(struct m2a_cb_recorder *rec,
                                     const void *key_ptr,
                                     const struct m2a_trace_texture_desc *desc,
                                     const void *pixel_data);
uint32_t m2a_cb_recorder_add_sampler(struct m2a_cb_recorder *rec,
                                     const struct a7xx_sampler_desc *samp);

/* RenderPass & Draw recording. */
uint32_t m2a_cb_recorder_begin_rp(struct m2a_cb_recorder *rec,
                                  const struct m2a_render_pass *pass,
                                  const uint32_t color_mip_levels[M2A_CB_TRACE_MAX_MRTS],
                                  const uint8_t color_ubwc[M2A_CB_TRACE_MAX_MRTS],
                                  bool ds_ubwc,
                                  const struct a7xx_gmem_config *gmem_cfg,
                                  bool use_gmem);

void m2a_cb_recorder_end_rp(struct m2a_cb_recorder *rec,
                            uint32_t rp_idx,
                            const struct a7xx_gmem_config *gmem_cfg,
                            bool use_gmem,
                            bool uses_fb_fetch);

uint32_t m2a_cb_recorder_begin_draw(struct m2a_cb_recorder *rec,
                                    uint32_t rp_idx,
                                    const struct m2a_trace_draw_rec *draw);
void     m2a_cb_recorder_draw_bind_buf(struct m2a_cb_recorder *rec,
                                       uint32_t op_idx,
                                       uint32_t stage,
                                       uint32_t slot,
                                       uint32_t size,
                                       uint32_t stride,
                                       uint32_t offset,
                                       uint32_t inline_data_idx);
void     m2a_cb_recorder_draw_bind_tex(struct m2a_cb_recorder *rec,
                                       uint32_t op_idx,
                                       uint32_t stage,
                                       uint32_t slot,
                                       uint32_t tex_idx);
void     m2a_cb_recorder_draw_bind_samp(struct m2a_cb_recorder *rec,
                                        uint32_t op_idx,
                                        uint32_t stage,
                                        uint32_t slot,
                                        uint32_t samp_idx);

/* Serialize to <M2A_TRACE_DIR>/<proc>_cb<N>.m2at and destroy recorder.
 * On EACCES/EPERM/EROFS, silently disables tracing for the process. */
m2a_status_t m2a_cb_recorder_write_to_path(struct m2a_cb_recorder *rec, const char *path);
m2a_status_t m2a_cb_recorder_write_and_destroy(struct m2a_cb_recorder *rec);

/* Compact metadata-only Base64 log-chunk serializer (M2AT_BEGIN / M2AT_DATA / M2AT_END). */
m2a_status_t m2a_cb_recorder_serialize_meta(const struct m2a_cb_recorder *rec,
                                            uint8_t **out_buf,
                                            size_t *out_len);
m2a_status_t m2a_cb_recorder_flush_log(struct m2a_cb_recorder *rec,
                                       m2a_trace_log_fn log_fn,
                                       void *ctx);

#else /* !M2A_ENABLE_CB_TRACE */

static inline bool m2a_trace_is_enabled(void) {
    return false;
}

static inline enum m2a_trace_out_mode m2a_trace_get_mode(void) {
    return M2A_TRACE_OUT_OFF;
}

#define M2A_TRACE_ENABLED() (0)
#define m2a_trace_reinit_for_test() ((void)0)
#define m2a_cb_recorder_create() ((struct m2a_cb_recorder *)NULL)
#define m2a_cb_recorder_destroy(rec) ((void)(rec))
#define m2a_cb_recorder_add_shader_bin(rec, bin, name, path) ((void)(rec), (void)(bin), (void)(name), (void)(path), UINT32_MAX)
#define m2a_cb_recorder_add_shader_raw(rec, sh, code, cdata) ((void)(rec), (void)(sh), (void)(code), (void)(cdata), UINT32_MAX)
#define m2a_cb_recorder_add_buffer_snap(rec, kp, ko, d, os, sb) ((void)(rec), (void)(kp), (void)(ko), (void)(d), (void)(os), (void)(sb), UINT32_MAX)
#define m2a_cb_recorder_add_texture(rec, kp, desc, px) ((void)(rec), (void)(kp), (void)(desc), (void)(px), UINT32_MAX)
#define m2a_cb_recorder_add_sampler(rec, samp) ((void)(rec), (void)(samp), UINT32_MAX)
#define m2a_cb_recorder_begin_rp(rec, pass, mips, cubwc, dubwc, gmem, ug) ((void)(rec), (void)(pass), (void)(mips), (void)(cubwc), (void)(dubwc), (void)(gmem), (void)(ug), UINT32_MAX)
#define m2a_cb_recorder_end_rp(rec, idx, gmem, ug, fb) ((void)(rec), (void)(idx), (void)(gmem), (void)(ug), (void)(fb))
#define m2a_cb_recorder_begin_draw(rec, rp, d) ((void)(rec), (void)(rp), (void)(d), UINT32_MAX)
#define m2a_cb_recorder_draw_bind_buf(rec, op, st, sl, sz, str, off, idx) ((void)(rec), (void)(op), (void)(st), (void)(sl), (void)(sz), (void)(str), (void)(off), (void)(idx))
#define m2a_cb_recorder_draw_bind_tex(rec, op, st, sl, ti) ((void)(rec), (void)(op), (void)(st), (void)(sl), (void)(ti))
#define m2a_cb_recorder_draw_bind_samp(rec, op, st, sl, si) ((void)(rec), (void)(op), (void)(st), (void)(sl), (void)(si))
#define m2a_cb_recorder_write_to_path(rec, path) ((void)(rec), (void)(path), M2A_OK)
#define m2a_cb_recorder_write_and_destroy(rec) ((void)(rec), M2A_OK)
#define m2a_cb_recorder_serialize_meta(rec, ob, ol) ((void)(rec), (void)(ob), (void)(ol), M2A_ERR_UNSUPPORTED)
#define m2a_cb_recorder_flush_log(rec, fn, ctx) ((void)(rec), (void)(fn), (void)(ctx), M2A_OK)

#endif /* M2A_ENABLE_CB_TRACE */

uint32_t m2a_trace_crc32(const void *data, size_t len);

/* Trace loader / validator (always compiled for tools & offline unit tests). */
struct m2a_trace_loaded {
    uint8_t *file_buf;
    size_t   file_size;
    const struct m2a_trace_hdr          *hdr;
    const struct m2a_trace_shader       *shaders;
    const struct m2a_trace_rp           *rps;
    const struct m2a_trace_op           *ops;
    const struct m2a_trace_buf_bind     *buf_binds;
    const struct m2a_trace_tex_bind     *tex_binds;
    const struct m2a_trace_samp_bind    *samp_binds;
    const struct m2a_trace_buffer_snap  *buffers;
    const struct m2a_trace_texture_desc *textures;
    const struct m2a_trace_sampler_desc *samplers;
    const uint8_t                       *payload;
};

m2a_status_t m2a_trace_load_file(const char *path, struct m2a_trace_loaded *out);
void         m2a_trace_unload(struct m2a_trace_loaded *loaded);

#ifdef __cplusplus
}
#endif

#endif /* M2A_CB_TRACE_H */
