#ifndef M2A_COMPILER_H
#define M2A_COMPILER_H

#include "m2a/m2a_types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct nir_shader;
struct nir_shader_compiler_options;
struct ir3_shader_variant;
struct m2a_compiler_ctx;

#define M2A_DEFAULT_GPU_ID         750u
#define M2A_DEFAULT_CHIP_ID        0x43051401u
#define M2A_SHADER_CACHE_ABI_VER   11u
#define M2A_MAX_SHADER_IO          64u
#define M2A_MAX_UBO_PUSH_RANGES    64u
#define M2A_MAX_SAMPLER_PREFETCH   4u
#define M2A_MAX_INLINE_SAMPLERS    32u
#define M2A_MAX_IMMEDIATES         64u

/* Stage-isolated slot layout: Set 0 = VS/CS STAGE_BUF, Set 6 = FS STAGE_BUF, Set 1 = TEX, Set 2 = SAMP. */
#define M2A_STAGE_BUF_UBO_BASE_VS   0u
#define M2A_STAGE_BUF_IBO_BASE_VS  32u
#define M2A_STAGE_BUF_IMG_BASE_VS  64u
#define M2A_STAGE_BUF_UBO_BASE_FS   0u
#define M2A_STAGE_BUF_IBO_BASE_FS  32u
#define M2A_STAGE_BUF_IMG_BASE_FS  64u
#define M2A_STAGE_BUF_SLOT_COUNT   96u

#define M2A_STAGE_TEX_BASE_VS       0u
#define M2A_STAGE_TEX_BASE_FS      32u
#define M2A_STAGE_TEX_SLOT_COUNT   64u

#define M2A_STAGE_SAMP_BASE_VS      0u
#define M2A_STAGE_SAMP_BASE_FS     32u
#define M2A_STAGE_SAMP_SLOT_COUNT  64u

/* Mesa 25.0.7 compiler/shader_enums.h IDs (for pure-C / compiler-off builds). */
enum m2a_nir_sysval_id {
    M2A_NIR_SV_VERTEX_ID                 = 9u,
    M2A_NIR_SV_INSTANCE_ID               = 10u,
    M2A_NIR_SV_VERTEX_ID_ZERO_BASE       = 12u,
    M2A_NIR_SV_FRAG_COORD                = 19u,
    M2A_NIR_SV_FRONT_FACE                = 23u,
    M2A_NIR_SV_SAMPLE_ID                 = 25u,
    M2A_NIR_SV_SAMPLE_MASK_IN            = 28u,
    M2A_NIR_SV_BARY_PERSP_PIXEL          = 56u,
    M2A_NIR_SV_BARY_PERSP_SAMPLE         = 57u,
    M2A_NIR_SV_BARY_PERSP_CENTROID       = 58u,
    M2A_NIR_SV_BARY_PERSP_CENTER_RHW     = 59u,
    M2A_NIR_SV_BARY_LINEAR_PIXEL         = 60u,
    M2A_NIR_SV_BARY_LINEAR_CENTROID      = 61u,
    M2A_NIR_SV_BARY_LINEAR_SAMPLE        = 62u,
    M2A_NIR_SV_LOCAL_INVOCATION_ID       = 40u,
    M2A_NIR_SV_WORKGROUP_ID              = 45u,
};

enum m2a_nir_vert_attrib_id {
    M2A_NIR_VERT_ATTRIB_GENERIC0 = 15u,
};

enum m2a_nir_varying_slot_id {
    M2A_NIR_VARYING_SLOT_POS      = 0u,
    M2A_NIR_VARYING_SLOT_PSIZ     = 12u,
    M2A_NIR_VARYING_SLOT_LAYER    = 22u,
    M2A_NIR_VARYING_SLOT_VIEWPORT = 23u,
    M2A_NIR_VARYING_SLOT_PNTC     = 25u,
    M2A_NIR_VARYING_SLOT_VAR0     = 32u,
};

enum m2a_nir_frag_result_id {
    M2A_NIR_FRAG_RESULT_DEPTH       = 0u,
    M2A_NIR_FRAG_RESULT_STENCIL     = 1u,
    M2A_NIR_FRAG_RESULT_COLOR       = 2u,
    M2A_NIR_FRAG_RESULT_SAMPLE_MASK = 3u,
    M2A_NIR_FRAG_RESULT_DATA0       = 4u,
};

/* ADR-003 Bindless Descriptor Set Allocation (Gen7 SP_*_BINDLESS_BASE[0..7]) */
enum m2a_bindless_set {
    M2A_BINDLESS_SET_STAGE_BUF    = 0u, /* 64 B VS/CS UBO / SSBO / IBO */
    M2A_BINDLESS_SET_STAGE_TEX    = 1u, /* 64 B direct stage textures */
    M2A_BINDLESS_SET_STAGE_SAMP   = 2u, /* 16 B direct stage samplers */
    M2A_BINDLESS_SET_HEAP_TEX     = 3u, /* 64 B global texture descriptor heap */
    M2A_BINDLESS_SET_HEAP_SAMP    = 4u, /* 16 B global sampler descriptor heap */
    M2A_BINDLESS_SET_INTERNAL_FB  = 5u, /* 64 B framebuffer fetch / internal */
    M2A_BINDLESS_SET_STAGE_BUF_FS = 6u, /* 64 B FS UBO / SSBO / IBO */
    M2A_BINDLESS_SET_COUNT        = 7u,
};

enum m2a_shader_stage {
    M2A_SHADER_STAGE_NONE     = 0u,
    M2A_SHADER_STAGE_VERTEX   = 1u,
    M2A_SHADER_STAGE_FRAGMENT = 2u,
    M2A_SHADER_STAGE_COMPUTE  = 3u,
};

struct m2a_lower_a7xx_options {
    uint32_t heap_tex_cap_mask;   /* Power-of-2 mask (cap - 1), 0 = default */
    uint32_t heap_samp_cap_mask;  /* Power-of-2 mask (cap - 1), 0 = default */
    uint32_t heap_buf_cap_mask;   /* Power-of-2 mask (cap - 1), 0 = default */
    uint32_t fb_read_set;         /* Default: M2A_BINDLESS_SET_INTERNAL_FB (5) */
    uint32_t fb_read_slot;        /* Default: 0 */
    uint32_t fb_read_samples;     /* 0 or 1 = single-sampled 2D txf (no SAMPLEID); >1 = MSAA txf_ms */
    bool     preserve_fp16;       /* Never auto-demote FP32 to FP16 */
    uint8_t *out_fbfetch_mrt_mask; /* Optional bitmask of FRAG_RESULT_DATA0..7 fb_fetch reads */
};

struct m2a_fc_value {
    uint32_t index;
    uint64_t bits_lo;
    uint64_t bits_hi;
    bool     supplied;
};

struct m2a_shader_io {
    uint8_t slot;
    uint8_t regid;
    uint8_t inloc;
    uint8_t compmask;
    uint8_t half;
    uint8_t flat;
    uint8_t sysval;
    uint8_t bary;
};

struct m2a_ubo_push_range {
    uint32_t block;
    uint32_t dst_offset_bytes;
    uint32_t src_start_bytes;
    uint32_t src_end_bytes;
    uint16_t bindless_base;
    uint8_t  bindless;
    uint8_t  reserved;
};

struct m2a_shader_prefetch {
    uint8_t  src;
    uint8_t  samp_id;
    uint8_t  tex_id;
    uint8_t  dst;
    uint16_t samp_bindless_id;
    uint16_t tex_bindless_id;
    uint8_t  wrmask;
    uint8_t  half_precision;
    uint8_t  bindless;
    uint8_t  reserved;
};

struct m2a_inline_sampler {
    uint8_t  slot;
    uint8_t  address[3];     /* air_sampler_address: 0=zero, 1=edge, 2=repeat, 3=mirror, 4=border */
    uint8_t  mag_filter;     /* air_sampler_filter: 0=nearest, 1=linear */
    uint8_t  min_filter;
    uint8_t  mip_filter;     /* 0=none, 1=nearest, 2=linear */
    uint8_t  compare_func;
    uint8_t  max_anisotropy;
    uint8_t  border_color;
    uint8_t  pixel_coord;
    uint8_t  reserved;
    uint16_t lod_min_half;
    uint16_t lod_max_half;
};

struct m2a_shader_bin {
    enum m2a_shader_stage stage;
    uint32_t gpu_id;
    uint32_t chip_id;

    uint32_t *code;             /* M2A_SHADER_ALIGN (128B) aligned ISA buffer */
    uint32_t  code_bytes;       /* Total byte size (>= M2A_SHADER_ALIGN, % 128 == 0) */
    uint32_t  code_dwords;      /* ISA dwords */
    uint32_t  instrlen;         /* Hardware instruction groups */
    uint32_t  constlen;         /* Hardware constant register vec4 count */
    uint32_t  pvtmem_bytes;     /* Scratch memory per fiber */
    uint32_t  shared_bytes;     /* Threadgroup shared memory */
    uint32_t  branchstack;      /* Flow-control nesting depth */

    uint32_t  full_regs;        /* Count of 32-bit GPR vecs/components used */
    uint32_t  half_regs;        /* Count of 16-bit half GPRs used */
    uint32_t  local_size[3];

    uint32_t  num_ubos;
    uint32_t  num_ssbos;
    uint32_t  num_images;
    uint32_t  num_textures;
    uint32_t  num_samplers;

    bool      bindless_tex;
    bool      bindless_samp;
    bool      bindless_ibo;
    bool      bindless_ubo;
    bool      early_preamble;
    bool      uses_fbfetch;
    bool      dual_src_blend;
    bool      writes_pos;
    bool      writes_smask;
    bool      writes_psize;
    bool      frag_face;
    bool      need_full_quad;
    bool      need_pixlod;
    bool      prefetch_end_of_quad;
    bool      double_threadsize;
    bool      force_linear_dispatch;
    bool      pvtmem_per_wave;
    bool      per_samp;
    bool      has_kill;
    bool      no_earlyz;
    bool      early_fragment_tests;
    bool      writes_stencilref;
    uint8_t   fbfetch_mrt_mask;
    uint8_t   fragcoord_compmask;
    int32_t   null_texture_index;
    uint32_t  inline_sampler_count;
    struct m2a_inline_sampler inline_samplers[M2A_MAX_INLINE_SAMPLERS];
    uint32_t  prefetch_count;
    struct m2a_shader_prefetch prefetches[M2A_MAX_SAMPLER_PREFETCH];

    uint32_t                 inputs_count;
    struct m2a_shader_io     inputs[M2A_MAX_SHADER_IO];
    uint32_t                 outputs_count;
    struct m2a_shader_io     outputs[M2A_MAX_SHADER_IO];
    uint32_t                 num_ubo_ranges;
    struct m2a_ubo_push_range ubo_ranges[M2A_MAX_UBO_PUSH_RANGES];

    int32_t   consts_ubo_idx;
    uint32_t  constant_data_offset;
    void     *constant_data;
    uint32_t  constant_data_size;

    int32_t   driver_params_ubo_idx;
    uint32_t  driver_params_ubo_size;
    uint32_t  num_driver_params;
    uint32_t  driver_params_dst_vec4;

    uint32_t  immediates_dst_vec4;
    uint32_t  immediate_dwords;
    uint32_t  immediates[M2A_MAX_IMMEDIATES];
};

struct m2a_hw_limits {
    uint32_t max_instrlen;
    uint32_t max_constlen;
    uint32_t max_pvtmem_bytes;
    uint32_t max_shared_bytes;
    uint32_t max_code_bytes;
};

m2a_status_t m2a_compiler_create(uint32_t gpu_id,
                                 uint32_t chip_id,
                                 const struct m2a_lower_a7xx_options *opts,
                                 struct m2a_compiler_ctx **out_ctx);
void m2a_compiler_destroy(struct m2a_compiler_ctx *ctx);

m2a_status_t m2a_compiler_get_hw_limits(const struct m2a_compiler_ctx *ctx,
                                        struct m2a_hw_limits *out_limits);

const struct nir_shader_compiler_options *
m2a_compiler_get_nir_options(const struct m2a_compiler_ctx *ctx);

/* Lower AIR-produced NIR into Adreno A7xx ADR-003 bindless form (Set 0..5). */
bool m2a_nir_lower_a7xx(struct nir_shader *nir,
                        const struct m2a_lower_a7xx_options *opts);

/* Required ir3_shader_variant const_state UBO sentinel initialization. */
void m2a_ir3_init_variant_const_state(struct ir3_shader_variant *v);

/* Compile lowered/AIR NIR and retain assembled ir3_shader_variant under mem_ctx. */
m2a_status_t m2a_ir3_compile_variant(struct m2a_compiler_ctx *ctx,
                                     void *mem_ctx,
                                     struct nir_shader *nir,
                                     const char *label,
                                     struct ir3_shader_variant **out_variant,
                                     char *err_buf,
                                     size_t err_cap);

/* Compile lowered/AIR NIR to 128B-aligned A7xx ISA + reflection metadata. */
m2a_status_t m2a_ir3_compile_nir(struct m2a_compiler_ctx *ctx,
                                 struct nir_shader *nir,
                                 struct m2a_shader_bin **out_bin,
                                 char *err_buf,
                                 size_t err_cap);

/* Compile internal fullscreen-triangle 3D SYSMEM clear VS + FS pair (c0.xyzw clear color). */
m2a_status_t m2a_ir3_compile_clear3d_shaders(struct m2a_compiler_ctx *ctx,
                                             struct m2a_shader_bin **out_vs,
                                             struct m2a_shader_bin **out_fs,
                                             char *err_buf,
                                             size_t err_cap);

struct m2a_linked_fn_desc {
    const char                *linked_name;
    const char                *source_name;
    const void                *metallib_data;
    size_t                     metallib_size;
    const struct m2a_fc_value *fc_values;
    uint32_t                   num_fc;
};

/* End-to-end AIR (.metallib or LLVM bitcode) -> NIR -> A7xx ISA. */
m2a_status_t m2a_compile_metallib_fn(struct m2a_compiler_ctx *ctx,
                                     const void *data,
                                     size_t size,
                                     const char *fn_name,
                                     const struct m2a_fc_value *fc_values,
                                     uint32_t num_fc,
                                     struct m2a_shader_bin **out_bin,
                                     char *err_buf,
                                     size_t err_cap);

m2a_status_t m2a_compile_metallib_fn_linked(struct m2a_compiler_ctx *ctx,
                                            const void *data,
                                            size_t size,
                                            const char *fn_name,
                                            const struct m2a_fc_value *fc_values,
                                            uint32_t num_fc,
                                            const struct m2a_linked_fn_desc *linked_fns,
                                            uint32_t num_linked_fns,
                                            struct m2a_shader_bin **out_bin,
                                            char *err_buf,
                                            size_t err_cap);

/* Resolve a named Metal function constant inside a metallib/AIR bitcode module to its index. */
m2a_status_t m2a_metallib_lookup_fc_index(const void *data,
                                          size_t size,
                                          const char *fn_name,
                                          const char *fc_name,
                                          uint32_t *out_index);

struct m2a_fc_name_entry {
    char    *name;
    uint32_t index;
};

/* Parse a metallib/AIR module once and return all named function constants and indices. */
m2a_status_t m2a_metallib_list_fc_names(const void *data,
                                        size_t size,
                                        const char *fn_name,
                                        struct m2a_fc_name_entry **out_entries,
                                        uint32_t *out_count);
void m2a_metallib_free_fc_names(struct m2a_fc_name_entry *entries,
                                uint32_t count);

/* Fold immutable entry-block constant scratch stores/loads prior to lowering. */
bool m2a_opt_fold_const_scratch(struct nir_shader *nir);

void m2a_shader_bin_free(struct m2a_shader_bin *bin);

/* Keyless BLAKE3-256 content-addressed disk shader cache (ADR-005). */
m2a_status_t m2a_shader_cache_compute_digest(const void *air_bytes,
                                             size_t air_len,
                                             const void *fc_bytes,
                                             size_t fc_len,
                                             uint32_t gpu_id,
                                             uint32_t chip_id,
                                             uint32_t abi_version,
                                             uint8_t out_digest[32]);

m2a_status_t m2a_shader_cache_serialize(const struct m2a_shader_bin *bin,
                                        uint32_t abi_version,
                                        uint8_t **out_buf,
                                        size_t *out_len);

m2a_status_t m2a_shader_cache_deserialize(const void *buf,
                                          size_t len,
                                          uint32_t expected_gpu_id,
                                          uint32_t expected_chip_id,
                                          uint32_t expected_abi_version,
                                          const struct m2a_hw_limits *hw_limits,
                                          struct m2a_shader_bin **out_bin);

m2a_status_t m2a_shader_cache_lookup(const char *cache_dir,
                                     const uint8_t key_digest[32],
                                     uint32_t expected_gpu_id,
                                     uint32_t expected_chip_id,
                                     uint32_t expected_abi_version,
                                     const struct m2a_hw_limits *hw_limits,
                                     struct m2a_shader_bin **out_bin);

m2a_status_t m2a_shader_cache_store(const char *cache_dir,
                                    const uint8_t key_digest[32],
                                    uint32_t abi_version,
                                    const struct m2a_shader_bin *bin);

/* Persistent negative shader compile cache (<hex_hash>.fail). */
#define M2A_NEG_CACHE_MAGIC 0x4641324Du

m2a_status_t m2a_shader_cache_store_fail(const char *cache_dir,
                                         const uint8_t hash[32],
                                         uint32_t gpu_id,
                                         uint32_t chip_id,
                                         uint32_t abi_version,
                                         int32_t fail_status,
                                         const char *fn_name,
                                         const char *err_msg);

m2a_status_t m2a_shader_cache_lookup_fail(const char *cache_dir,
                                          const uint8_t hash[32],
                                          uint32_t gpu_id,
                                          uint32_t chip_id,
                                          uint32_t abi_version,
                                          int32_t *out_fail_status,
                                          char *out_fn_name,
                                          size_t fn_cap,
                                          char *out_err_msg,
                                          size_t err_cap);

/* Read-only mmap'd shader prewarm pack (M2APACK1, sorted BLAKE3 index). */
struct m2a_shader_pack;

struct m2a_shader_pack_input {
    uint8_t        digest[32];
    const uint8_t *blob;
    size_t         blob_len;
};

m2a_status_t m2a_shader_pack_build_mem(uint32_t gpu_id,
                                       uint32_t chip_id,
                                       uint32_t abi_version,
                                       const struct m2a_shader_pack_input *entries,
                                       uint32_t entry_count,
                                       uint8_t **out_buf,
                                       size_t *out_len);

m2a_status_t m2a_shader_pack_write_file(const char *path,
                                        uint32_t gpu_id,
                                        uint32_t chip_id,
                                        uint32_t abi_version,
                                        const struct m2a_shader_pack_input *entries,
                                        uint32_t entry_count);

m2a_status_t m2a_shader_pack_open(const char *path,
                                  uint32_t expected_gpu_id,
                                  uint32_t expected_chip_id,
                                  uint32_t expected_abi_version,
                                  struct m2a_shader_pack **out_pack);

void m2a_shader_pack_close(struct m2a_shader_pack *pack);
uint32_t m2a_shader_pack_count(const struct m2a_shader_pack *pack);

m2a_status_t m2a_shader_pack_lookup(const struct m2a_shader_pack *pack,
                                    const uint8_t key_digest[32],
                                    uint32_t expected_gpu_id,
                                    uint32_t expected_chip_id,
                                    uint32_t expected_abi_version,
                                    const struct m2a_hw_limits *hw_limits,
                                    struct m2a_shader_bin **out_bin);

#ifdef __cplusplus
}
#endif

#endif /* M2A_COMPILER_H */
