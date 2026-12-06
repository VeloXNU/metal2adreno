#ifndef M2A_DIFF_PACK_FMT_H
#define M2A_DIFF_PACK_FMT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define M2A_PACK_MAGIC      0x4D324150u /* "M2AP" */
#define M2A_PACK_VERSION    1u
#define M2A_OUT_MAGIC       0x4D32414Fu /* "M2AO" */
#define M2A_OUT_VERSION     1u
#define M2A_MSPEC_MAGIC     0x4D324153u /* "M2AS" */
#define M2A_MSPEC_VERSION   1u

#define M2A_PACK_MAX_IO          64u
#define M2A_PACK_MAX_CS_BINDS    32u
#define M2A_PACK_MAX_FS_BINDS    32u
#define M2A_PACK_MAX_PASSES      2u
#define M2A_PACK_MAX_DRAWS       4u
#define M2A_PACK_MAX_VBS         2u
#define M2A_PACK_MAX_ATTRS       4u
#define M2A_PACK_MAX_PREFETCH    4u
#define M2A_PACK_MAX_IMMS        64u
#define M2A_PACK_MAX_FCS         64u

enum m2a_pack_stage {
    M2A_PACK_STAGE_VERTEX   = 1u,
    M2A_PACK_STAGE_FRAGMENT = 2u,
    M2A_PACK_STAGE_COMPUTE  = 3u,
};

enum m2a_pack_case_kind {
    M2A_PACK_CASE_COMPUTE = 1u,
    M2A_PACK_CASE_RENDER  = 2u,
};

enum m2a_pack_out_format {
    M2A_PACK_OUT_RGBA8   = 1u, /* width * height * 4 bytes */
    M2A_PACK_OUT_U32_F32 = 2u, /* width * 8 bytes */
    M2A_PACK_OUT_RAW_BYTES = 3u, /* generic byte buffer output */
};

enum m2a_pack_bind_kind {
    M2A_PACK_BIND_UBO        = 0u,
    M2A_PACK_BIND_IBO_RO     = 1u,
    M2A_PACK_BIND_IBO_RW     = 2u,
    M2A_PACK_BIND_TEX_2D     = 3u,
    M2A_PACK_BIND_TEX_2D_MS  = 4u,
    M2A_PACK_BIND_IMAGE_RW   = 5u,
    M2A_PACK_BIND_SAMPLER    = 6u,
};

enum m2a_pack_blend_mode {
    M2A_PACK_BLEND_OPAQUE   = 0u,
    M2A_PACK_BLEND_STRAIGHT = 1u,
    M2A_PACK_BLEND_PREMUL   = 2u,
};

enum m2a_pack_ds_mode {
    M2A_PACK_DS_NONE          = 0u,
    M2A_PACK_DS_LESS_ST_WRITE = 1u,
    M2A_PACK_DS_LESS_ST_TEST  = 2u,
};

enum m2a_pack_render_out_kind {
    M2A_PACK_ROUT_RT0          = 0u,
    M2A_PACK_ROUT_RT1          = 1u,
    M2A_PACK_ROUT_PASS0_RESOLVE = 2u,
    M2A_PACK_ROUT_SRGB_RAW     = 3u,
};

enum m2a_pack_shader_flags {
    M2A_PSF_EARLY_PREAMBLE        = 1u << 0,
    M2A_PSF_USES_FBFETCH          = 1u << 1,
    M2A_PSF_DUAL_SRC_BLEND        = 1u << 2,
    M2A_PSF_WRITES_POS            = 1u << 3,
    M2A_PSF_WRITES_SMASK          = 1u << 4,
    M2A_PSF_WRITES_PSIZE          = 1u << 5,
    M2A_PSF_FRAG_FACE             = 1u << 6,
    M2A_PSF_DOUBLE_THREADSIZE     = 1u << 7,
    M2A_PSF_FORCE_LINEAR_DISPATCH = 1u << 8,
    M2A_PSF_PER_SAMP              = 1u << 9,
    M2A_PSF_PREFETCH_EOQ          = 1u << 10,
    M2A_PSF_PVTMEM_PER_WAVE       = 1u << 11,
    M2A_PSF_NEED_FULL_QUAD        = 1u << 12,
    M2A_PSF_NEED_PIXLOD           = 1u << 13,
};

struct m2a_pack_io {
    uint8_t slot;
    uint8_t regid;
    uint8_t inloc;
    uint8_t compmask;
    uint8_t half;
    uint8_t flat;
    uint8_t sysval;
    uint8_t bary;
};

struct m2a_pack_prefetch {
    uint8_t  src;
    uint8_t  samp_id;
    uint8_t  tex_id;
    uint8_t  dst;
    uint8_t  wrmask;
    uint8_t  half_precision;
    uint8_t  bindless;
    uint8_t  pad;
    uint16_t samp_bindless_id;
    uint16_t tex_bindless_id;
};

struct m2a_pack_shader {
    char     name[64];
    uint32_t stage;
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
    uint32_t flags;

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

    uint32_t total_in;
    uint32_t inputs_count;
    uint32_t outputs_count;
    struct m2a_pack_io inputs[M2A_PACK_MAX_IO];
    struct m2a_pack_io outputs[M2A_PACK_MAX_IO];

    uint32_t num_sampler_prefetch;
    struct m2a_pack_prefetch prefetches[M2A_PACK_MAX_PREFETCH];

    int32_t  consts_ubo_idx;
    uint32_t constant_data_offset;
    uint32_t constant_data_size;
    int32_t  driver_params_ubo_idx;
    uint32_t driver_params_ubo_size;
    uint32_t num_driver_params;
    uint32_t driver_params_dst_vec4;

    uint32_t imm_dst_vec4;
    uint32_t imm_dwords;
    uint32_t immediates[M2A_PACK_MAX_IMMS];

    uint64_t code_payload_off;
};

struct m2a_pack_sampler {
    uint8_t mag_linear;
    uint8_t min_linear;
    uint8_t mip_filter; /* 0=none, 1=nearest, 2=linear */
    uint8_t wrap_s;     /* 0=repeat, 1=clamp_edge, 2=mirror, 3=clamp_zero */
    uint8_t wrap_t;
    uint8_t pixel_coord;
    uint8_t pad[2];
    float   max_lod;
};

struct m2a_pack_tex {
    uint32_t width;
    uint32_t height;
    uint32_t mip_levels;
    uint32_t samples;
    uint32_t format; /* enum a7xx_pixel_format */
    uint32_t mip_offsets[12];
    uint64_t data_payload_off;
    uint64_t data_bytes;
};

struct m2a_pack_buf {
    uint64_t data_payload_off;
    uint64_t data_bytes;
};

struct m2a_pack_bind {
    uint32_t kind;      /* enum m2a_pack_bind_kind */
    uint32_t set;       /* 0..5 */
    uint32_t slot;      /* slot within set */
    uint32_t res_idx;   /* buffer idx, texture idx, or inline sampler idx */
    uint32_t elem_bytes;
    uint32_t is_output;
    struct m2a_pack_sampler sampler;
};

struct m2a_pack_draw {
    uint32_t vs_shader_idx;
    uint32_t fs_shader_idx;
    uint32_t cull_mode;  /* 0=none, 1=front, 2=back */
    uint32_t blend_mode; /* enum m2a_pack_blend_mode */
    uint32_t ds_mode;    /* enum m2a_pack_ds_mode */
    uint32_t stencil_ref;
    float    vp_x, vp_y, vp_w, vp_h;
    uint32_t sc_x, sc_y, sc_w, sc_h;

    uint32_t vb_count;
    uint32_t vb_buf_idx[M2A_PACK_MAX_VBS];
    uint32_t vb_stride[M2A_PACK_MAX_VBS];
    uint32_t vb_step_instance[M2A_PACK_MAX_VBS];

    uint32_t attr_count;
    uint32_t attr_loc[M2A_PACK_MAX_ATTRS];
    uint32_t attr_binding[M2A_PACK_MAX_ATTRS];
    uint32_t attr_offset[M2A_PACK_MAX_ATTRS];
    uint32_t attr_format[M2A_PACK_MAX_ATTRS]; /* 0 => RGBA32_FLOAT */

    uint32_t ib_buf_idx; /* ~0u if non-indexed */
    uint32_t vertex_or_index_count;
    uint32_t first_vertex_or_index;
    uint32_t instance_count;

    uint32_t num_fs_binds;
    struct m2a_pack_bind fs_binds[M2A_PACK_MAX_FS_BINDS];
    uint32_t temp_tex_bind_slot; /* ~0u if none; overrides slot with prev pass RT */
    uint32_t temp_tex_pass_idx;
};

struct m2a_pack_pass {
    uint32_t width;
    uint32_t height;
    uint32_t samples;
    uint32_t color_count;
    uint32_t color_fmt[2];
    uint32_t has_ds;
    uint32_t ds_fmt;
    uint32_t load_op;    /* 0=load, 1=clear, 2=dont_care */
    uint32_t store_op;   /* 0=store, 1=dont_care */
    uint32_t mode_pref;  /* 0=auto, 1=sysmem, 2=gmem */
    uint32_t uses_fb_fetch;
    uint32_t msaa_resolve;
    float    clear_color[2][4];
    uint32_t num_draws;
    struct m2a_pack_draw draws[M2A_PACK_MAX_DRAWS];
};

struct m2a_pack_case {
    char     id[64];
    uint32_t kind;       /* enum m2a_pack_case_kind */
    uint32_t out_format; /* enum m2a_pack_out_format */
    uint32_t out_width;
    uint32_t out_height;
    uint32_t out_bytes;
    uint32_t render_out_kind; /* enum m2a_pack_render_out_kind */

    /* Compute fields */
    uint32_t cs_shader_idx;
    uint32_t local_size[3];
    uint32_t workgroups[3];
    uint32_t num_cs_binds;
    struct m2a_pack_bind cs_binds[M2A_PACK_MAX_CS_BINDS];

    /* Render fields */
    uint32_t num_passes;
    struct m2a_pack_pass passes[M2A_PACK_MAX_PASSES];
};

struct m2a_pack_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t num_shaders;
    uint32_t num_textures;
    uint32_t num_buffers;
    uint32_t num_cases;
    uint64_t shaders_offset;
    uint64_t textures_offset;
    uint64_t buffers_offset;
    uint64_t cases_offset;
    uint64_t payload_offset;
    uint64_t total_bytes;
};

/* Output Pack (mac_golden.pack & android_out.pack) */
struct m2a_out_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t num_entries;
    uint32_t pad0;
    uint64_t entries_offset;
    uint64_t payload_offset;
    uint64_t total_bytes;
};

struct m2a_out_entry {
    char     id[64];
    uint32_t out_format;
    uint32_t width;
    uint32_t height;
    uint32_t bytes;
    uint32_t status; /* 0 = OK */
    uint32_t pad0;
    uint64_t gpu_time_ns;
    uint64_t payload_off;
};

/* Mac Reflection-Driven Batch Spec (for Part 2 QuartzCore / RenderBox Mac run) */
enum m2a_mspec_fc_type {
    M2A_MFC_BOOL  = 1u,
    M2A_MFC_UINT  = 2u,
    M2A_MFC_INT   = 3u,
    M2A_MFC_FLOAT = 4u,
    M2A_MFC_HALF  = 5u,
    M2A_MFC_UCHAR = 6u,
    M2A_MFC_USHORT = 7u,
    M2A_MFC_FLOAT2 = 8u,
    M2A_MFC_FLOAT4 = 9u,
    M2A_MFC_UINT4  = 10u,
};

struct m2a_mspec_fc {
    uint32_t index;
    uint32_t type;
    uint64_t bits_lo;
    uint64_t bits_hi;
    uint8_t  supplied;
    uint8_t  pad[7];
};

struct m2a_mspec_case {
    char     id[64];
    char     metallib_name[64];
    char     fn_name[96];
    char     vs_metallib_name[64]; /* for render: generated passthrough or metallib */
    char     vs_fn_name[96];
    uint32_t kind;       /* enum m2a_pack_case_kind */
    uint32_t out_format; /* enum m2a_pack_out_format */
    uint32_t out_width;
    uint32_t out_height;
    uint32_t out_bytes;
    uint32_t workgroups[3];
    uint32_t local_size[3];
    uint32_t num_fcs;
    struct m2a_mspec_fc fcs[M2A_PACK_MAX_FCS];
    uint32_t num_binds;
    struct m2a_pack_bind binds[M2A_PACK_MAX_FS_BINDS];
    uint32_t vb_buf_idx; /* ~0u if none */
    uint32_t vb_stride;
    uint32_t attr_count;
    uint32_t attr_loc[M2A_PACK_MAX_ATTRS];
    uint32_t attr_offset[M2A_PACK_MAX_ATTRS];
    uint32_t vertex_count;
    uint32_t uses_fb_fetch;
    float    clear_color[4];
};

struct m2a_mspec_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t num_textures;
    uint32_t num_buffers;
    uint32_t num_cases;
    uint32_t pad0;
    uint64_t textures_offset;
    uint64_t buffers_offset;
    uint64_t cases_offset;
    uint64_t payload_offset;
    uint64_t total_bytes;
};

#ifdef __cplusplus
}
#endif

#endif /* M2A_DIFF_PACK_FMT_H */
