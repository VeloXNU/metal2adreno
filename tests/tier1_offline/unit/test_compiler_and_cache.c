#include "m2a/m2a_compiler.h"
#include "hw/adreno/adreno_pipeline.h"
#include "hw/adreno/adreno_pm4.h"
#include "hw/adreno/adreno_render.h"
#include "m2a/m2a.h"
#include "m2a_test_harness.h"
#include "test_suites.h"

#include "nir_air.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "freedreno/ir3/ir3_shader.h"
#include "util/ralloc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
test_ir3_const_state_init(void)
{
    struct ir3_const_state cs;
    memset(&cs, 0, sizeof(cs));
    struct ir3_shader_variant v;
    memset(&v, 0, sizeof(v));
    v.const_state = &cs;

    m2a_ir3_init_variant_const_state(&v);
    M2A_ASSERT(cs.consts_ubo.idx == -1);
    M2A_ASSERT(cs.driver_params_ubo.idx == -1);
    M2A_ASSERT(cs.primitive_map_ubo.idx == -1);
    M2A_ASSERT(cs.primitive_param_ubo.idx == -1);

    /* Null-safe */
    m2a_ir3_init_variant_const_state(NULL);
    v.const_state = NULL;
    m2a_ir3_init_variant_const_state(&v);
}

static bool
shader_has_bindless_set(const nir_shader *nir, unsigned expected_set)
{
    nir_function_impl *impl = nir_shader_get_entrypoint((nir_shader *)nir);
    nir_foreach_block(blk, impl) {
        nir_foreach_instr(instr, blk) {
            if (instr->type != nir_instr_type_intrinsic) {
                continue;
            }
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_bindless_resource_ir3 &&
                nir_intrinsic_desc_set(intr) == expected_set) {
                return true;
            }
        }
    }
    return false;
}

static nir_shader *
build_test_compute_nir(const nir_shader_compiler_options *opts)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "t_comp");
    b.shader->info.workgroup_size[0] = 64;
    b.shader->info.workgroup_size[1] = 1;
    b.shader->info.workgroup_size[2] = 1;
    b.shader->info.num_ubos = 1;
    b.shader->info.num_ssbos = 2;

    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *lane = nir_channel(&b, gid, 0);
    nir_def *off = nir_imul_imm(&b, lane, 4u);

    /* Stage UBO (32-bit index -> Set 0) */
    nir_def *ubo_val = nir_load_ubo(&b, 1, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                    .align_mul = 4, .align_offset = 0,
                                    .range_base = 0, .range = 16);

    /* Stage SSBO read (32-bit index -> Set 0) */
    nir_def *ssbo_in = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 0), off, .align_mul = 4);

    /* Heap SSBO write via 64-bit gpuResourceID (gen_tag in upper 32b, slot 7 in lower 32b) */
    nir_def *gpu_res_id = nir_imm_int64(&b, (int64_t)((0xdeadbeefULL << 32) | 7ULL));
    nir_def *sum = nir_iadd(&b, ssbo_in, ubo_val);
    nir_store_ssbo(&b, sum, gpu_res_id, off, .write_mask = 0x1, .align_mul = 4);

    return b.shader;
}

static nir_shader *
build_test_vertex_nir(const nir_shader_compiler_options *opts)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, opts, "t_vert");
    b.shader->info.internal = false;
    b.shader->info.num_ubos = 1;

    nir_variable *in_pos = nir_variable_create(b.shader, nir_var_shader_in,
                                               glsl_vec4_type(), "in_pos");
    in_pos->data.location = VERT_ATTRIB_GENERIC0;
    in_pos->data.driver_location = 0;

    nir_variable *out_pos = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_vec4_type(), "gl_Position");
    out_pos->data.location = VARYING_SLOT_POS;
    out_pos->data.driver_location = 0;

    nir_def *pos = nir_load_var(&b, in_pos);
    nir_def *scale = nir_load_ubo(&b, 4, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                  .align_mul = 16, .align_offset = 0,
                                  .range_base = 0, .range = 16);
    nir_def *scaled = nir_fmul(&b, pos, scale);
    nir_store_var(&b, out_pos, scaled, 0xf);
    nir_assign_io_var_locations(b.shader, nir_var_shader_in,
                                &b.shader->num_inputs, MESA_SHADER_VERTEX);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out,
                                &b.shader->num_outputs, MESA_SHADER_VERTEX);
    nir_shader_gather_info(b.shader, b.impl);
    return b.shader;
}

static nir_shader *
build_test_fragment_nir(const nir_shader_compiler_options *opts)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, opts, "t_frag");
    b.shader->info.internal = false;
    b.shader->info.num_ubos = 1;
    b.shader->info.fs.uses_fbfetch_output = true;
    BITSET_SET(b.shader->info.textures_used, 0);

    nir_variable *in_uv = nir_variable_create(b.shader, nir_var_shader_in,
                                              glsl_vec2_type(), "in_uv");
    in_uv->data.location = VARYING_SLOT_VAR0;
    in_uv->data.driver_location = 0;
    in_uv->data.interpolation = INTERP_MODE_SMOOTH;

    nir_variable *out_col = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_vec4_type(), "out_color");
    out_col->data.location = FRAG_RESULT_DATA0;
    out_col->data.driver_location = 0;

    nir_def *uv = nir_load_var(&b, in_uv);
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = 0u;
    tex->sampler_index = 1u;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);

    nir_def *prev = nir_load_var(&b, out_col);
    nir_def *ubo_tint = nir_load_ubo(&b, 4, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                     .align_mul = 16, .align_offset = 0,
                                     .range_base = 0, .range = 16);
    nir_def *mixed = nir_fadd(&b, nir_fmul(&b, &tex->def, ubo_tint), prev);
    nir_store_var(&b, out_col, mixed, 0xf);
    nir_assign_io_var_locations(b.shader, nir_var_shader_in,
                                &b.shader->num_inputs, MESA_SHADER_FRAGMENT);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out,
                                &b.shader->num_outputs, MESA_SHADER_FRAGMENT);
    nir_shader_gather_info(b.shader, b.impl);
    return b.shader;
}

static void
test_lower_a7xx_and_compile_stages(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);
    M2A_ASSERT(ctx != NULL);

    struct m2a_hw_limits limits;
    memset(&limits, 0, sizeof(limits));
    M2A_ASSERT(m2a_compiler_get_hw_limits(ctx, &limits) == M2A_OK);
    M2A_ASSERT(limits.max_code_bytes > 0u);
    M2A_ASSERT(limits.max_constlen > 0u);

    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);
    M2A_ASSERT(nir_opts != NULL);

    struct m2a_lower_a7xx_options lower_opts;
    memset(&lower_opts, 0, sizeof(lower_opts));
    lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    lower_opts.fb_read_slot       = 0u;
    lower_opts.preserve_fp16      = true;

    /* 1. Compute stage + ADR-003 bindless Set 0 verification */
    nir_shader *cs = build_test_compute_nir(nir_opts);
    M2A_ASSERT(m2a_nir_lower_a7xx(cs, &lower_opts));
    M2A_ASSERT(shader_has_bindless_set(cs, M2A_BINDLESS_SET_STAGE_BUF));
    nir_validate_shader(cs, "test_compute_lowered");

    char err[256] = {0};
    struct m2a_shader_bin *cs_bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, cs, &cs_bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(cs_bin != NULL);
    M2A_ASSERT(cs_bin->stage == M2A_SHADER_STAGE_COMPUTE);
    M2A_ASSERT(cs_bin->gpu_id == M2A_DEFAULT_GPU_ID);
    M2A_ASSERT(cs_bin->chip_id == M2A_DEFAULT_CHIP_ID);
    M2A_ASSERT(cs_bin->code != NULL);
    M2A_ASSERT(cs_bin->code_bytes >= M2A_SHADER_ALIGN);
    M2A_ASSERT((cs_bin->code_bytes % M2A_SHADER_ALIGN) == 0u);
    M2A_ASSERT(((uintptr_t)cs_bin->code % M2A_SHADER_ALIGN) == 0u);
    M2A_ASSERT(cs_bin->instrlen >= 1u);
    M2A_ASSERT(cs_bin->local_size[0] == 64u);
    ralloc_free(cs);
    m2a_shader_bin_free(cs_bin);

    /* 2. Vertex stage */
    nir_shader *vs = build_test_vertex_nir(nir_opts);
    M2A_ASSERT(m2a_nir_lower_a7xx(vs, &lower_opts));
    nir_validate_shader(vs, "test_vertex_lowered");
    struct m2a_shader_bin *vs_bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, vs, &vs_bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(vs_bin != NULL);
    M2A_ASSERT(vs_bin->stage == M2A_SHADER_STAGE_VERTEX);
    M2A_ASSERT(vs_bin->writes_pos);
    M2A_ASSERT(vs_bin->code_bytes >= M2A_SHADER_ALIGN);
    M2A_ASSERT((vs_bin->code_bytes % M2A_SHADER_ALIGN) == 0u);
    ralloc_free(vs);
    m2a_shader_bin_free(vs_bin);

    /* 3. Fragment stage with stage buf (Set 6), stage tex (Set 1), stage sampler (Set 2), and fbfetch (Set 5) */
    nir_shader *fs = build_test_fragment_nir(nir_opts);
    M2A_ASSERT(m2a_nir_lower_a7xx(fs, &lower_opts));
    M2A_ASSERT(shader_has_bindless_set(fs, M2A_BINDLESS_SET_STAGE_BUF_FS));
    M2A_ASSERT(!shader_has_bindless_set(fs, M2A_BINDLESS_SET_STAGE_BUF));
    M2A_ASSERT(shader_has_bindless_set(fs, M2A_BINDLESS_SET_STAGE_TEX));
    M2A_ASSERT(shader_has_bindless_set(fs, M2A_BINDLESS_SET_STAGE_SAMP));
    nir_validate_shader(fs, "test_fragment_lowered");
    struct m2a_shader_bin *fs_bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, fs, &fs_bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(fs_bin != NULL);
    M2A_ASSERT(fs_bin->stage == M2A_SHADER_STAGE_FRAGMENT);
    M2A_ASSERT(fs_bin->outputs_count >= 1u);
    M2A_ASSERT(fs_bin->num_samplers == 0u);
    M2A_ASSERT(fs_bin->code_bytes >= M2A_SHADER_ALIGN);
    M2A_ASSERT((fs_bin->code_bytes % M2A_SHADER_ALIGN) == 0u);
    ralloc_free(fs);
    m2a_shader_bin_free(fs_bin);

    /* 4. Reject malformed metallib/bitcode cleanly */
    static const uint8_t bogus[32] = { 'B', 'A', 'D', '!' };
    struct m2a_shader_bin *bad_bin = NULL;
    M2A_ASSERT(m2a_compile_metallib_fn(ctx, bogus, sizeof(bogus), "missing",
                                       NULL, 0u, &bad_bin, err, sizeof(err)) != M2A_OK);
    M2A_ASSERT(bad_bin == NULL);

    m2a_compiler_destroy(ctx);
}

static void
test_shader_cache_security_and_roundtrip(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);

    struct m2a_hw_limits limits;
    M2A_ASSERT(m2a_compiler_get_hw_limits(ctx, &limits) == M2A_OK);

    nir_shader *cs = build_test_compute_nir(m2a_compiler_get_nir_options(ctx));
    char err[256] = {0};
    struct m2a_shader_bin *bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, cs, &bin, err, sizeof(err)) == M2A_OK);
    ralloc_free(cs);

    static const uint8_t air_sample[] = { 'M', 'T', 'L', 'B', 1, 2, 3, 4, 5, 6, 7, 8 };
    static const uint8_t fc_sample[]  = { 0x10, 0x20, 0x30, 0x40 };
    uint8_t digest_a[32];
    uint8_t digest_b[32];
    M2A_ASSERT(m2a_shader_cache_compute_digest(
                   air_sample, sizeof(air_sample), fc_sample, sizeof(fc_sample),
                   M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                   digest_a) == M2A_OK);
    M2A_ASSERT(m2a_shader_cache_compute_digest(
                   air_sample, sizeof(air_sample), fc_sample, sizeof(fc_sample),
                   M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                   digest_b) == M2A_OK);
    M2A_ASSERT(memcmp(digest_a, digest_b, 32u) == 0);

    M2A_ASSERT(m2a_shader_cache_compute_digest(
                   air_sample, sizeof(air_sample), fc_sample, sizeof(fc_sample),
                   M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER + 1u,
                   digest_b) == M2A_OK);
    M2A_ASSERT(memcmp(digest_a, digest_b, 32u) != 0);

    /* Serialize & deserialize roundtrip */
    uint8_t *blob = NULL;
    size_t blob_len = 0u;
    M2A_ASSERT(m2a_shader_cache_serialize(bin, M2A_SHADER_CACHE_ABI_VER, &blob, &blob_len) == M2A_OK);
    M2A_ASSERT(blob != NULL && blob_len > 128u);

    struct m2a_shader_bin *restored = NULL;
    M2A_ASSERT(m2a_shader_cache_deserialize(blob, blob_len,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &limits,
                                            &restored) == M2A_OK);
    M2A_ASSERT(restored != NULL);
    M2A_ASSERT(restored->stage == bin->stage);
    M2A_ASSERT(restored->code_bytes == bin->code_bytes);
    M2A_ASSERT(restored->instrlen == bin->instrlen);
    M2A_ASSERT(restored->constlen == bin->constlen);
    M2A_ASSERT(memcmp(restored->code, bin->code, bin->code_bytes) == 0);
    m2a_shader_bin_free(restored);

    /* Negative deserialization security checks */
    struct m2a_shader_bin *bad = NULL;
    M2A_ASSERT(m2a_shader_cache_deserialize(blob, blob_len - 1u,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &limits,
                                            &bad) != M2A_OK);
    M2A_ASSERT(bad == NULL);

    M2A_ASSERT(m2a_shader_cache_deserialize(blob, blob_len,
                                            740u, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &limits,
                                            &bad) != M2A_OK);

    struct m2a_hw_limits tiny_limits = limits;
    tiny_limits.max_code_bytes = 64u;
    M2A_ASSERT(m2a_shader_cache_deserialize(blob, blob_len,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &tiny_limits,
                                            &bad) == M2A_ERR_BOUNDS);

    uint8_t *tampered = malloc(blob_len);
    M2A_ASSERT(tampered != NULL);
    memcpy(tampered, blob, blob_len);
    tampered[blob_len - 1u] ^= 0x5au;
    M2A_ASSERT(m2a_shader_cache_deserialize(tampered, blob_len,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &limits,
                                            &bad) != M2A_OK);
    tampered[blob_len - 1u] ^= 0x5au;
    tampered[0] ^= 0x01u; /* break magic */
    M2A_ASSERT(m2a_shader_cache_deserialize(tampered, blob_len,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &limits,
                                            &bad) == M2A_ERR_BAD_HANDLE);
    free(tampered);
    free(blob);

    /* Secure filesystem cache directory & O_NOFOLLOW checks */
    char dir_tmpl[] = "/tmp/m2a_cache_test_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    M2A_ASSERT(dir != NULL);

    /* Loose directory permissions (0755) must be refused */
    M2A_ASSERT(chmod(dir, 0755) == 0);
    M2A_ASSERT(m2a_shader_cache_store(dir, digest_a, M2A_SHADER_CACHE_ABI_VER, bin) == M2A_ERR_BAD_HANDLE);

    /* Strict 0700 directory must allow atomic store + lookup */
    M2A_ASSERT(chmod(dir, 0700) == 0);
    M2A_ASSERT(m2a_shader_cache_store(dir, digest_a, M2A_SHADER_CACHE_ABI_VER, bin) == M2A_OK);

    struct m2a_shader_bin *cached = NULL;
    M2A_ASSERT(m2a_shader_cache_lookup(dir, digest_a, M2A_DEFAULT_GPU_ID,
                                       M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                       &limits, &cached) == M2A_OK);
    M2A_ASSERT(cached != NULL);
    M2A_ASSERT(cached->code_bytes == bin->code_bytes);
    M2A_ASSERT(memcmp(cached->code, bin->code, bin->code_bytes) == 0);
    m2a_shader_bin_free(cached);

    /* Verify entry file path and test group-writable file rejection + symlink rejection */
    static const char hex[] = "0123456789abcdef";
    char hex_a[65];
    char hex_b[65];
    for (size_t i = 0u; i < 32u; i++) {
        hex_a[i * 2u]      = hex[(digest_a[i] >> 4u) & 0xfu];
        hex_a[i * 2u + 1u] = hex[digest_a[i] & 0xfu];
        hex_b[i * 2u]      = hex[(digest_b[i] >> 4u) & 0xfu];
        hex_b[i * 2u + 1u] = hex[digest_b[i] & 0xfu];
    }
    hex_a[64] = '\0';
    hex_b[64] = '\0';

    char entry_path[256];
    char sym_path[256];
    (void)snprintf(entry_path, sizeof(entry_path), "%s/%s.m2ac", dir, hex_a);
    (void)snprintf(sym_path, sizeof(sym_path), "%s/%s.m2ac", dir, hex_b);

    M2A_ASSERT(chmod(entry_path, 0660) == 0);
    M2A_ASSERT(m2a_shader_cache_lookup(dir, digest_a, M2A_DEFAULT_GPU_ID,
                                       M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                       &limits, &cached) == M2A_ERR_BAD_HANDLE);
    M2A_ASSERT(chmod(entry_path, 0600) == 0);

    M2A_ASSERT(symlink(entry_path, sym_path) == 0);
    M2A_ASSERT(m2a_shader_cache_lookup(dir, digest_b, M2A_DEFAULT_GPU_ID,
                                       M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                       &limits, &cached) == M2A_ERR_IO);

    /* Lookup under loosened dir permissions must fail */
    M2A_ASSERT(chmod(dir, 0755) == 0);
    M2A_ASSERT(m2a_shader_cache_lookup(dir, digest_a, M2A_DEFAULT_GPU_ID,
                                       M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                       &limits, &cached) == M2A_ERR_BAD_HANDLE);
    M2A_ASSERT(chmod(dir, 0700) == 0);

    (void)unlink(sym_path);
    (void)unlink(entry_path);
    (void)rmdir(dir);

    m2a_shader_bin_free(bin);
    m2a_compiler_destroy(ctx);
}

static void
test_fs_pixlod_branchstack_and_cache_roundtrip(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);

    struct m2a_hw_limits limits;
    M2A_ASSERT(m2a_compiler_get_hw_limits(ctx, &limits) == M2A_OK);

    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nir_opts, "t_pixlod");
    b.shader->info.internal = false;

    nir_variable *in_uv = nir_variable_create(b.shader, nir_var_shader_in,
                                              glsl_vec2_type(), "in_uv");
    in_uv->data.location = VARYING_SLOT_VAR0;
    in_uv->data.driver_location = 0;
    in_uv->data.interpolation = INTERP_MODE_SMOOTH;

    nir_variable *out_col = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_f16vec_type(4), "out_color");
    out_col->data.location = FRAG_RESULT_DATA0;
    out_col->data.driver_location = 0;

    nir_def *uv = nir_load_var(&b, in_uv);
    nir_def *dx = nir_ddx(&b, uv);
    nir_def *cond = nir_flt(&b, nir_channel(&b, dx, 0), nir_imm_float(&b, 0.5f));
    nir_variable *tmp = nir_local_variable_create(b.impl, glsl_vec4_type(), "tmp");
    nir_push_if(&b, cond);
    nir_store_var(&b, tmp, nir_vec4(&b, nir_channel(&b, dx, 0), nir_channel(&b, dx, 1),
                                    nir_imm_float(&b, 0.25f), nir_imm_float(&b, 1.0f)), 0xf);
    nir_push_else(&b, NULL);
    nir_store_var(&b, tmp, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f), 0xf);
    nir_pop_if(&b, NULL);

    nir_def *col16 = nir_f2f16(&b, nir_load_var(&b, tmp));
    nir_store_var(&b, out_col, col16, 0xf);

    nir_assign_io_var_locations(b.shader, nir_var_shader_in,
                                &b.shader->num_inputs, MESA_SHADER_FRAGMENT);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out,
                                &b.shader->num_outputs, MESA_SHADER_FRAGMENT);
    nir_shader_gather_info(b.shader, b.impl);

    struct m2a_lower_a7xx_options lower_opts;
    memset(&lower_opts, 0, sizeof(lower_opts));
    lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    lower_opts.fb_read_slot       = 0u;
    lower_opts.preserve_fp16      = true;

    (void)m2a_nir_lower_a7xx(b.shader, &lower_opts);
    /* Simulate air_to_nir path where nir_shader_gather_info() did not run. */
    b.shader->info.fs.needs_quad_helper_invocations = false;
    char err[256] = {0};
    struct m2a_shader_bin *bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, b.shader, &bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(bin != NULL);
    M2A_ASSERT(bin->need_full_quad);
    M2A_ASSERT(bin->need_pixlod);
    M2A_ASSERT(bin->outputs_count >= 1u);
    M2A_ASSERT_EQ_U64((uint64_t)bin->outputs[0].half, 1ULL);

    uint8_t *blob = NULL;
    size_t blob_len = 0u;
    M2A_ASSERT(m2a_shader_cache_serialize(bin, M2A_SHADER_CACHE_ABI_VER, &blob, &blob_len) == M2A_OK);

    struct m2a_shader_bin *restored = NULL;
    M2A_ASSERT(m2a_shader_cache_deserialize(blob, blob_len,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &limits,
                                            &restored) == M2A_OK);
    M2A_ASSERT(restored->need_full_quad == bin->need_full_quad);
    M2A_ASSERT(restored->need_pixlod == bin->need_pixlod);
    M2A_ASSERT(restored->branchstack == bin->branchstack);
    M2A_ASSERT(restored->outputs_count == bin->outputs_count);
    M2A_ASSERT(restored->outputs[0].half == bin->outputs[0].half);

    free(blob);
    m2a_shader_bin_free(restored);
    m2a_shader_bin_free(bin);
    ralloc_free(b.shader);
    m2a_compiler_destroy(ctx);
}

static bool
find_pkt4_reg(const uint32_t *words, uint32_t count, uint32_t reg, uint32_t *out_val)
{
    bool found = false;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (reg >= base && reg < base + n && i + 1u + (reg - base) < count) {
                if (out_val) {
                    *out_val = words[i + 1u + (reg - base)];
                }
                found = true;
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            i += n;
        }
    }
    return found;
}

static void
test_fs_sampler_prefetch_and_cache_roundtrip(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);

    struct m2a_hw_limits limits;
    M2A_ASSERT(m2a_compiler_get_hw_limits(ctx, &limits) == M2A_OK);

    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nir_opts, "t_prefetch");
    b.shader->info.internal = false;
    b.shader->info.num_ubos = 1;
    BITSET_SET(b.shader->info.textures_used, 0);

    nir_variable *in_uv = nir_variable_create(b.shader, nir_var_shader_in,
                                              glsl_vec2_type(), "in_uv");
    in_uv->data.location = VARYING_SLOT_VAR0;
    in_uv->data.driver_location = 0;
    in_uv->data.interpolation = INTERP_MODE_SMOOTH;

    nir_variable *out_col = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_vec4_type(), "out_color");
    out_col->data.location = FRAG_RESULT_DATA0;
    out_col->data.driver_location = 0;

    nir_def *uv = nir_load_var(&b, in_uv);
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = 0u;
    tex->sampler_index = 0u;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);

    nir_def *tint = nir_load_ubo(&b, 4, 32, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                 .align_mul = 16, .align_offset = 0,
                                 .range_base = 0, .range = 16);
    nir_store_var(&b, out_col, nir_fmul(&b, &tex->def, tint), 0xf);

    nir_assign_io_var_locations(b.shader, nir_var_shader_in,
                                &b.shader->num_inputs, MESA_SHADER_FRAGMENT);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out,
                                &b.shader->num_outputs, MESA_SHADER_FRAGMENT);
    nir_shader_gather_info(b.shader, b.impl);

    struct m2a_lower_a7xx_options lower_opts;
    memset(&lower_opts, 0, sizeof(lower_opts));
    lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    lower_opts.fb_read_slot       = 0u;
    lower_opts.preserve_fp16      = true;

    M2A_ASSERT(m2a_nir_lower_a7xx(b.shader, &lower_opts));

    char err[256] = {0};
    struct m2a_shader_bin *bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, b.shader, &bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(bin != NULL);
    M2A_ASSERT(bin->prefetch_count >= 1u);
    M2A_ASSERT(bin->prefetch_count <= M2A_MAX_SAMPLER_PREFETCH);
    M2A_ASSERT(bin->bindless_tex);
    M2A_ASSERT(bin->bindless_samp);
    M2A_ASSERT_EQ_U64(bin->num_samplers, 0ULL);

    /* Ensure early_preamble and prefetch_end_of_quad roundtrip alongside compiler-emitted prefetch. */
    bool orig_ep = bin->early_preamble;
    bool orig_eoq = bin->prefetch_end_of_quad;
    bin->early_preamble = true;
    bin->prefetch_end_of_quad = true;

    uint8_t *blob = NULL;
    size_t blob_len = 0u;
    M2A_ASSERT(m2a_shader_cache_serialize(bin, M2A_SHADER_CACHE_ABI_VER, &blob, &blob_len) == M2A_OK);

    struct m2a_shader_bin *restored = NULL;
    M2A_ASSERT(m2a_shader_cache_deserialize(blob, blob_len,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &limits,
                                            &restored) == M2A_OK);
    M2A_ASSERT(restored->early_preamble == bin->early_preamble);
    M2A_ASSERT(restored->prefetch_end_of_quad == bin->prefetch_end_of_quad);
    M2A_ASSERT_EQ_U64(restored->prefetch_count, bin->prefetch_count);
    for (uint32_t i = 0u; i < bin->prefetch_count; i++) {
        M2A_ASSERT_EQ_U64(restored->prefetches[i].src, bin->prefetches[i].src);
        M2A_ASSERT_EQ_U64(restored->prefetches[i].samp_id, bin->prefetches[i].samp_id);
        M2A_ASSERT_EQ_U64(restored->prefetches[i].tex_id, bin->prefetches[i].tex_id);
        M2A_ASSERT_EQ_U64(restored->prefetches[i].dst, bin->prefetches[i].dst);
        M2A_ASSERT_EQ_U64(restored->prefetches[i].samp_bindless_id, bin->prefetches[i].samp_bindless_id);
        M2A_ASSERT_EQ_U64(restored->prefetches[i].tex_bindless_id, bin->prefetches[i].tex_bindless_id);
        M2A_ASSERT_EQ_U64(restored->prefetches[i].wrmask, bin->prefetches[i].wrmask);
        M2A_ASSERT_EQ_U64(restored->prefetches[i].half_precision, bin->prefetches[i].half_precision);
        M2A_ASSERT_EQ_U64(restored->prefetches[i].bindless, bin->prefetches[i].bindless);
    }

    struct m2a_bo vs_bo, fs_bo;
    memset(&vs_bo, 0, sizeof(vs_bo));
    memset(&fs_bo, 0, sizeof(fs_bo));
    vs_bo.iova = 0x10000000ULL;
    fs_bo.iova = 0x20000000ULL;

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.vs.shader_bo = &vs_bo;
    pd.vs.shader_bytes = 256u;
    pd.vs.full_regs = 2u;
    pd.vs.merged_regs = true;
    pd.vs.vertexid_regid = M2A_A7XX_REG_INVALID;
    pd.vs.instanceid_regid = M2A_A7XX_REG_INVALID;
    pd.vs.output_count = 2u;
    pd.vs.outputs[0].slot = A7XX_VAR_POS;
    pd.vs.outputs[0].regid = 0u;
    pd.vs.outputs[0].compmask = 0xfu;
    pd.vs.outputs[1].slot = A7XX_VAR_VAR0;
    pd.vs.outputs[1].regid = 4u;
    pd.vs.outputs[1].compmask = 0x3u;

    pd.fs.shader_bo = &fs_bo;
    pd.fs.shader_bytes = restored->code_bytes;
    pd.fs.merged_regs = true;
    a7xx_fs_desc_apply_shader_bin(&pd.fs, restored, NULL);

    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    uint32_t pf_cntl = 0u, pf_cmd = 0u, fs_ctrl0 = 0u;
    M2A_ASSERT(find_pkt4_reg(pipe.prog_blob, pipe.prog_dwords,
                             M2A_REG_A7XX_SP_FS_PREFETCH_CNTL, &pf_cntl));
    M2A_ASSERT_EQ_U64(pf_cntl & 0x7u, restored->prefetch_count);
    M2A_ASSERT((pf_cntl & (1u << 4)) != 0u); /* END_OF_QUAD */

    M2A_ASSERT(find_pkt4_reg(pipe.prog_blob, pipe.prog_dwords,
                             M2A_REG_A7XX_SP_FS_PREFETCH(0), &pf_cmd));
    const struct m2a_shader_prefetch *p0 = &restored->prefetches[0];
    uint32_t expected_cmd = ((uint32_t)p0->src & 0x7fu) |
                            (((uint32_t)p0->samp_id & 0x7u) << 7) |
                            (((uint32_t)p0->tex_id & 0x7u) << 10) |
                            (((uint32_t)p0->dst & 0x3fu) << 13) |
                            (((uint32_t)p0->wrmask & 0xfu) << 19) |
                            (p0->half_precision ? (1u << 23) : 0u) |
                            (p0->bindless ? (1u << 25) : 0u) |
                            (1u << 26);
    M2A_ASSERT_EQ_U64(pf_cmd, expected_cmd);

    M2A_ASSERT(find_pkt4_reg(pipe.prog_blob, pipe.prog_dwords,
                             M2A_REG_A7XX_SP_FS_CTRL_REG0, &fs_ctrl0));
    M2A_ASSERT((fs_ctrl0 & (1u << 28)) != 0u); /* early_preamble */
    uint32_t fs_cfg = 0u;
    M2A_ASSERT(find_pkt4_reg(pipe.prog_blob, pipe.prog_dwords,
                             M2A_REG_A7XX_SP_FS_CONFIG, &fs_cfg));
    M2A_ASSERT((fs_cfg & (1u << 0)) != 0u); /* BINDLESS_TEX */
    M2A_ASSERT_EQ_U64((fs_cfg >> 9) & 0xffu, 0ULL);  /* NTEX == 0 */
    M2A_ASSERT_EQ_U64((fs_cfg >> 17) & 0x1fu, 0ULL); /* NSAMP == 0 */

    (void)orig_ep;
    (void)orig_eoq;
    free(blob);
    m2a_shader_bin_free(restored);
    m2a_shader_bin_free(bin);
    ralloc_free(b.shader);
    m2a_compiler_destroy(ctx);
}

static void
test_shader_cache_v4_and_sandbox_deny_noop(void)
{
    struct m2a_hw_limits lim;
    memset(&lim, 0, sizeof(lim));
    lim.max_code_bytes = 65536u;
    lim.max_instrlen = 256u;
    lim.max_constlen = 256u;
    lim.max_pvtmem_bytes = 4096u;
    lim.max_shared_bytes = 32768u;

    struct m2a_shader_bin src;
    memset(&src, 0, sizeof(src));
    src.stage = M2A_SHADER_STAGE_FRAGMENT;
    src.gpu_id = 750u;
    src.chip_id = 0x43051401u;
    src.code_bytes = 128u;
    src.code_dwords = 4u;
    src.instrlen = 1u;
    src.constlen = 4u;
    src.double_threadsize = true;
    src.force_linear_dispatch = false;
    src.pvtmem_per_wave = true;
    src.per_samp = true;
    src.has_kill = true;
    src.no_earlyz = true;
    src.early_fragment_tests = true;
    src.writes_stencilref = true;
    src.bindless_tex = true;
    src.bindless_samp = true;
    src.consts_ubo_idx = 2;
    src.constant_data_offset = 64u;
    src.constant_data_size = 16u;
    src.driver_params_ubo_idx = 1;
    src.driver_params_ubo_size = 64u;
    src.num_driver_params = 2u;
    src.driver_params_dst_vec4 = 1u;
    src.immediates_dst_vec4 = 2u;
    src.immediate_dwords = 4u;
    src.immediates[0] = 0x11223344u;
    src.immediates[3] = 0xdeadbeefu;
    src.null_texture_index = 3;
    src.inline_sampler_count = 1u;
    src.inline_samplers[0].slot = 1u;
    src.inline_samplers[0].mag_filter = 1u;
    src.inline_samplers[0].min_filter = 1u;
    src.inline_samplers[0].address[0] = 2u;
    src.code = calloc(1u, 128u);
    M2A_ASSERT(src.code != NULL);

    uint8_t *blob = NULL;
    size_t blob_len = 0u;
    M2A_ASSERT(m2a_shader_cache_serialize(&src, M2A_SHADER_CACHE_ABI_VER,
                                          &blob, &blob_len) == M2A_OK);
    struct m2a_shader_bin *out = NULL;
    M2A_ASSERT(m2a_shader_cache_deserialize(blob, blob_len, 750u, 0x43051401u,
                                            M2A_SHADER_CACHE_ABI_VER, &lim, &out) == M2A_OK);
    M2A_ASSERT(out != NULL);
    M2A_ASSERT(out->double_threadsize);
    M2A_ASSERT(out->pvtmem_per_wave);
    M2A_ASSERT(out->per_samp);
    M2A_ASSERT(out->has_kill);
    M2A_ASSERT(out->no_earlyz);
    M2A_ASSERT(out->early_fragment_tests);
    M2A_ASSERT(out->writes_stencilref);
    M2A_ASSERT_EQ_U64((uint64_t)out->consts_ubo_idx, 2u);
    M2A_ASSERT_EQ_U64(out->constant_data_offset, 64u);
    M2A_ASSERT_EQ_U64(out->constant_data_size, 16u);
    M2A_ASSERT_EQ_U64((uint64_t)out->driver_params_ubo_idx, 1u);
    M2A_ASSERT_EQ_U64(out->immediate_dwords, 4u);
    M2A_ASSERT_EQ_U64(out->immediates[0], 0x11223344u);
    M2A_ASSERT_EQ_U64((uint64_t)out->null_texture_index, 3u);
    M2A_ASSERT_EQ_U64(out->inline_sampler_count, 1u);
    M2A_ASSERT_EQ_U64(out->inline_samplers[0].slot, 1u);

    /* Sandbox denial (non-root EACCES on cache dir): lookup -> UNSUPPORTED, store -> silent OK. */
    if (geteuid() != 0u) {
        char tmpl[] = "/tmp/m2a_ro_cache_XXXXXX";
        char *dir = mkdtemp(tmpl);
        M2A_ASSERT(dir != NULL);
        uint8_t key[32];
        memset(key, 0x5au, sizeof(key));

        M2A_ASSERT(chmod(dir, 0500u) == 0);
        struct m2a_shader_bin *miss = NULL;
        M2A_ASSERT(m2a_shader_cache_lookup(dir, key, 750u, 0x43051401u,
                                           M2A_SHADER_CACHE_ABI_VER, &lim, &miss) == M2A_ERR_BAD_HANDLE);
        M2A_ASSERT(m2a_shader_cache_store(dir, key, M2A_SHADER_CACHE_ABI_VER, &src) == M2A_ERR_BAD_HANDLE);

        M2A_ASSERT(chmod(dir, 0000u) == 0);
        M2A_ASSERT(m2a_shader_cache_lookup(dir, key, 750u, 0x43051401u,
                                           M2A_SHADER_CACHE_ABI_VER, &lim, &miss) == M2A_ERR_UNSUPPORTED);
        M2A_ASSERT(m2a_shader_cache_store(dir, key, M2A_SHADER_CACHE_ABI_VER, &src) == M2A_OK);

        (void)chmod(dir, 0700u);
        (void)rmdir(dir);
    }

    m2a_shader_bin_free(out);
    free(blob);
    free(src.code);
}

static void
test_w20_renderbox_fbfetch_no_layer_and_bindless_prefetch(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);

    struct m2a_hw_limits limits;
    M2A_ASSERT(m2a_compiler_get_hw_limits(ctx, &limits) == M2A_OK);

    /*
     * 1) Synthetic NIR FS simulating RenderBox Draw 3: dead VARYING_SLOT_VAR0 input +
     *    FB-fetch load_output(FRAG_RESULT_DATA0/DATA1). Must lower without injecting
     *    VARYING_SLOT_LAYER and strip dead FS inputs.
     */
    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nir_opts, "w20_fbfetch");
    b.shader->info.internal = false;
    b.shader->info.fs.origin_upper_left = true;

    nir_variable *dead_in = nir_variable_create(b.shader, nir_var_shader_in,
                                                glsl_vec2_type(), "primitive_position");
    dead_in->data.location = VARYING_SLOT_VAR0;
    dead_in->data.driver_location = 0;
    dead_in->data.interpolation = INTERP_MODE_NOPERSPECTIVE;

    nir_variable *out_col = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_vec4_type(), "color");
    out_col->data.location = FRAG_RESULT_DATA0;
    out_col->data.driver_location = 0;

    nir_io_semantics sem = {
        .location = FRAG_RESULT_DATA0,
        .num_slots = 1,
        .fb_fetch_output = true,
        .fb_fetch_output_coherent = true,
    };
    nir_def *fb = nir_load_output(&b, 4, 32, nir_imm_int(&b, 0),
                                  .dest_type = nir_type_float32,
                                  .io_semantics = sem);
    nir_store_var(&b, out_col, fb, 0xf);
    b.shader->info.outputs_read |= BITFIELD64_BIT(FRAG_RESULT_DATA0);
    b.shader->info.fs.uses_fbfetch_output = true;
    b.shader->info.fs.fbfetch_coherent = true;
    nir_assign_io_var_locations(b.shader, nir_var_shader_in,
                                &b.shader->num_inputs, MESA_SHADER_FRAGMENT);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out,
                                &b.shader->num_outputs, MESA_SHADER_FRAGMENT);

    char err[256] = {0};
    struct m2a_shader_bin *syn_bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, b.shader, &syn_bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(syn_bin != NULL);
    M2A_ASSERT(syn_bin->uses_fbfetch);
    M2A_ASSERT(syn_bin->bindless_tex);
    M2A_ASSERT(!syn_bin->per_samp);
    M2A_ASSERT_EQ_U64(syn_bin->num_samplers, 0ULL);

    struct a7xx_fs_desc fs_desc;
    bool uses_fb = false;
    memset(&fs_desc, 0, sizeof(fs_desc));
    a7xx_fs_desc_apply_shader_bin(&fs_desc, syn_bin, &uses_fb);
    M2A_ASSERT(uses_fb);
    M2A_ASSERT_EQ_U64(fs_desc.input_count, 0ULL);
    M2A_ASSERT_EQ_U64(fs_desc.total_in, 0ULL);
    M2A_ASSERT(fs_desc.coord_regid != M2A_A7XX_REG_INVALID);
    M2A_ASSERT_EQ_U64(fs_desc.samp_id_regid, M2A_A7XX_REG_INVALID);

    uint8_t *blob = NULL;
    size_t blob_len = 0u;
    M2A_ASSERT(m2a_shader_cache_serialize(syn_bin, M2A_SHADER_CACHE_ABI_VER, &blob, &blob_len) == M2A_OK);
    struct m2a_shader_bin *round = NULL;
    M2A_ASSERT(m2a_shader_cache_deserialize(blob, blob_len,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER, &limits, &round) == M2A_OK);
    M2A_ASSERT(round != NULL && round->uses_fbfetch && round->bindless_tex && !round->per_samp);
    m2a_shader_bin_free(round);
    free(blob);
    m2a_shader_bin_free(syn_bin);
    ralloc_free(b.shader);

    /* 1b) MSAA (fb_read_samples=4) retains txf_ms + SAMPLE_ID without per_samp. */
    struct m2a_lower_a7xx_options ms_opts = { .fb_read_samples = 4u };
    struct m2a_compiler_ctx *ctx_ms = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, &ms_opts, &ctx_ms) == M2A_OK);
    nir_builder b_ms = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nir_opts, "w22_fbfetch_msaa");
    b_ms.shader->info.internal = false;
    b_ms.shader->info.fs.origin_upper_left = true;
    nir_variable *out_ms = nir_variable_create(b_ms.shader, nir_var_shader_out, glsl_vec4_type(), "color");
    out_ms->data.location = FRAG_RESULT_DATA0;
    out_ms->data.driver_location = 0;
    nir_def *fb_ms = nir_load_output(&b_ms, 4, 32, nir_imm_int(&b_ms, 0),
                                     .dest_type = nir_type_float32,
                                     .io_semantics = sem);
    nir_store_var(&b_ms, out_ms, fb_ms, 0xf);
    b_ms.shader->info.outputs_read |= BITFIELD64_BIT(FRAG_RESULT_DATA0);
    b_ms.shader->info.fs.uses_fbfetch_output = true;
    b_ms.shader->info.fs.fbfetch_coherent = true;
    nir_assign_io_var_locations(b_ms.shader, nir_var_shader_out,
                                &b_ms.shader->num_outputs, MESA_SHADER_FRAGMENT);
    struct m2a_shader_bin *ms_bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx_ms, b_ms.shader, &ms_bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(ms_bin != NULL && ms_bin->uses_fbfetch && ms_bin->bindless_tex && !ms_bin->per_samp);
    memset(&fs_desc, 0, sizeof(fs_desc));
    a7xx_fs_desc_apply_shader_bin(&fs_desc, ms_bin, &uses_fb);
    M2A_ASSERT(uses_fb);
    M2A_ASSERT(fs_desc.samp_id_regid != M2A_A7XX_REG_INVALID);
    m2a_shader_bin_free(ms_bin);
    ralloc_free(b_ms.shader);
    m2a_compiler_destroy(ctx_ms);

    /*
     * 2) If RenderBox default.metallib corpus is present on host, verify exact real
     *    Draw 2 and Draw 3 fc0 variants of primitive_color_fragment.
     */
    const char *rb_path = ".cache/gate0/air/corpus/OS/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib";
    FILE *fp = fopen(rb_path, "rb");
    if (!fp) {
        rb_path = "../../.cache/gate0/air/corpus/OS/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib";
        fp = fopen(rb_path, "rb");
    }
    if (fp) {
        M2A_ASSERT(fseek(fp, 0, SEEK_END) == 0);
        long rsz = ftell(fp);
        M2A_ASSERT(rsz > 0 && fseek(fp, 0, SEEK_SET) == 0);
        uint8_t *rbuf = malloc((size_t)rsz);
        M2A_ASSERT(rbuf != NULL);
        M2A_ASSERT(fread(rbuf, 1u, (size_t)rsz, fp) == (size_t)rsz);
        fclose(fp);

        void *mem = ralloc_context(NULL);
        struct air_metallib lib;
        const char *aerr = NULL;
        M2A_ASSERT(air_metallib_parse(mem, rbuf, (size_t)rsz, &lib, &aerr));
        const struct air_metallib_function *fn = NULL;
        for (unsigned i = 0u; i < lib.num_functions; i++) {
            if (strcmp(lib.functions[i].name, "primitive_color_fragment") == 0) {
                fn = &lib.functions[i];
                break;
            }
        }
        M2A_ASSERT(fn != NULL);

        struct air_constant_value fc_draw2 = {
            .index = 0u,
            .bits = 0x0002400000000085ULL,
            .bits_hi = 0x0000004c00007c73ULL,
            .supplied = true,
        };
        struct air_to_nir_options aopts2 = { .constants = &fc_draw2, .num_constants = 1u };
        nir_shader *nir2 = air_to_nir(mem, fn->bitcode, fn->bitcode_size,
                                      fn->name, &aopts2, nir_opts, NULL, &aerr);
        M2A_ASSERT(nir2 != NULL);
        struct m2a_shader_bin *bin2 = NULL;
        M2A_ASSERT(m2a_ir3_compile_nir(ctx, nir2, &bin2, err, sizeof(err)) == M2A_OK);
        M2A_ASSERT(bin2->uses_fbfetch && bin2->bindless_tex && !bin2->per_samp);
        memset(&fs_desc, 0, sizeof(fs_desc));
        a7xx_fs_desc_apply_shader_bin(&fs_desc, bin2, &uses_fb);
        M2A_ASSERT(uses_fb);
        M2A_ASSERT_EQ_U64(fs_desc.input_count, 1ULL);
        M2A_ASSERT_EQ_U64(fs_desc.inputs[0].slot, A7XX_VAR_VAR0);
        M2A_ASSERT_EQ_U64(fs_desc.inputs[0].inloc, 0ULL);
        M2A_ASSERT_EQ_U64(fs_desc.inputs[0].compmask, 0x3ULL);
        M2A_ASSERT_EQ_U64(fs_desc.total_in, 2ULL);
        M2A_ASSERT(fs_desc.coord_regid != M2A_A7XX_REG_INVALID);
        M2A_ASSERT_EQ_U64(fs_desc.samp_id_regid, M2A_A7XX_REG_INVALID);
        m2a_shader_bin_free(bin2);

        struct air_constant_value fc_draw3 = {
            .index = 0u,
            .bits = 0x0000400000000045ULL,
            .bits_hi = 0x0000006d00007c73ULL,
            .supplied = true,
        };
        struct air_to_nir_options aopts3 = { .constants = &fc_draw3, .num_constants = 1u };
        nir_shader *nir3 = air_to_nir(mem, fn->bitcode, fn->bitcode_size,
                                      fn->name, &aopts3, nir_opts, NULL, &aerr);
        M2A_ASSERT(nir3 != NULL);
        struct m2a_shader_bin *bin3 = NULL;
        M2A_ASSERT(m2a_ir3_compile_nir(ctx, nir3, &bin3, err, sizeof(err)) == M2A_OK);
        M2A_ASSERT(bin3->uses_fbfetch && bin3->bindless_tex && !bin3->per_samp);
        memset(&fs_desc, 0, sizeof(fs_desc));
        a7xx_fs_desc_apply_shader_bin(&fs_desc, bin3, &uses_fb);
        M2A_ASSERT(uses_fb);
        M2A_ASSERT_EQ_U64(fs_desc.input_count, 0ULL);
        M2A_ASSERT_EQ_U64(fs_desc.total_in, 0ULL);
        M2A_ASSERT(fs_desc.coord_regid != M2A_A7XX_REG_INVALID);
        M2A_ASSERT_EQ_U64(fs_desc.samp_id_regid, M2A_A7XX_REG_INVALID);
        m2a_shader_bin_free(bin3);

        ralloc_free(mem);
        free(rbuf);
    }

    m2a_compiler_destroy(ctx);
}

static unsigned
count_load_scratch(const nir_shader *nir)
{
    unsigned n = 0u;
    nir_foreach_function_impl(impl, (nir_shader *)nir) {
        nir_foreach_block(blk, impl) {
            nir_foreach_instr(instr, blk) {
                if (instr->type == nir_instr_type_intrinsic &&
                    nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_scratch) {
                    n++;
                }
            }
        }
    }
    return n;
}

static void
test_opt_fold_const_scratch_soundness(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);
    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);

    /* (a) Entry-block const store + entry & child-block loads -> both fold cleanly. */
    {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, nir_opts, "scratch_a");
        b.shader->scratch_size = 16u;
        nir_variable *out0 = nir_variable_create(b.shader, nir_var_shader_temp, glsl_uint_type(), "o0");
        nir_variable *out1 = nir_variable_create(b.shader, nir_var_shader_temp, glsl_uint_type(), "o1");
        nir_store_scratch(&b, nir_imm_int(&b, 0x12345678u), nir_imm_int(&b, 0u),
                          .align_mul = 4u, .write_mask = 0x1u);
        nir_def *v_entry = nir_load_scratch(&b, 1u, 32u, nir_imm_int(&b, 0u), .align_mul = 4u);
        nir_store_var(&b, out0, v_entry, 0x1u);
        nir_def *cond = nir_ieq_imm(&b, nir_load_local_invocation_index(&b), 0u);
        nir_push_if(&b, cond);
        {
            nir_def *v_child = nir_load_scratch(&b, 1u, 32u, nir_imm_int(&b, 0u), .align_mul = 4u);
            nir_store_var(&b, out1, v_child, 0x1u);
        }
        nir_pop_if(&b, NULL);

        M2A_ASSERT(m2a_opt_fold_const_scratch(b.shader));
        M2A_ASSERT_EQ_U64(count_load_scratch(b.shader), 0ULL);
        ralloc_free(b.shader);
    }

    /* (b) Entry-block store + child-block store to same offset:
     *     entry load before if folds, load after if MUST NOT fold. */
    {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, nir_opts, "scratch_b");
        b.shader->scratch_size = 16u;
        nir_variable *out0 = nir_variable_create(b.shader, nir_var_shader_temp, glsl_uint_type(), "o0");
        nir_variable *out1 = nir_variable_create(b.shader, nir_var_shader_temp, glsl_uint_type(), "o1");
        nir_store_scratch(&b, nir_imm_int(&b, 0x11111111u), nir_imm_int(&b, 0u),
                          .align_mul = 4u, .write_mask = 0x1u);
        nir_def *v_before = nir_load_scratch(&b, 1u, 32u, nir_imm_int(&b, 0u), .align_mul = 4u);
        nir_store_var(&b, out0, v_before, 0x1u);
        nir_def *cond = nir_ieq_imm(&b, nir_load_local_invocation_index(&b), 0u);
        nir_push_if(&b, cond);
        {
            nir_store_scratch(&b, nir_imm_int(&b, 0x22222222u), nir_imm_int(&b, 0u),
                              .align_mul = 4u, .write_mask = 0x1u);
        }
        nir_pop_if(&b, NULL);
        nir_def *v_after = nir_load_scratch(&b, 1u, 32u, nir_imm_int(&b, 0u), .align_mul = 4u);
        nir_store_var(&b, out1, v_after, 0x1u);

        M2A_ASSERT(m2a_opt_fold_const_scratch(b.shader));
        M2A_ASSERT_EQ_U64(count_load_scratch(b.shader), 1ULL);
        ralloc_free(b.shader);
    }

    /* (c) Entry-block const store overwritten by non-const store -> subsequent loads NOT folded. */
    {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, nir_opts, "scratch_c");
        b.shader->scratch_size = 16u;
        nir_variable *out0 = nir_variable_create(b.shader, nir_var_shader_temp, glsl_uint_type(), "o0");
        nir_variable *out1 = nir_variable_create(b.shader, nir_var_shader_temp, glsl_uint_type(), "o1");
        nir_def *dyn = nir_load_local_invocation_index(&b);
        nir_store_scratch(&b, nir_imm_int(&b, (int)0xaaaa0000u), nir_imm_int(&b, 0),
                          .align_mul = 4u, .write_mask = 0x1u);
        nir_store_scratch(&b, dyn, nir_imm_int(&b, 0u), .align_mul = 4u, .write_mask = 0x1u);
        nir_def *v_entry = nir_load_scratch(&b, 1u, 32u, nir_imm_int(&b, 0u), .align_mul = 4u);
        nir_store_var(&b, out0, v_entry, 0x1u);
        nir_push_if(&b, nir_ieq_imm(&b, dyn, 0u));
        {
            nir_def *v_child = nir_load_scratch(&b, 1u, 32u, nir_imm_int(&b, 0u), .align_mul = 4u);
            nir_store_var(&b, out1, v_child, 0x1u);
        }
        nir_pop_if(&b, NULL);

        M2A_ASSERT(!m2a_opt_fold_const_scratch(b.shader));
        M2A_ASSERT_EQ_U64(count_load_scratch(b.shader), 2ULL);
        ralloc_free(b.shader);
    }

    /* (d) Dynamic-offset store in child block prevents cross-block folding. */
    {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, nir_opts, "scratch_d");
        b.shader->scratch_size = 16u;
        nir_variable *out0 = nir_variable_create(b.shader, nir_var_shader_temp, glsl_uint_type(), "o0");
        nir_def *dyn = nir_load_local_invocation_index(&b);
        nir_store_scratch(&b, nir_imm_int(&b, (int)0xdeadbeefu), nir_imm_int(&b, 0),
                          .align_mul = 4u, .write_mask = 0x1u);
        nir_push_if(&b, nir_ieq_imm(&b, dyn, 0u));
        {
            nir_store_scratch(&b, nir_imm_int(&b, 1u), dyn, .align_mul = 4u, .write_mask = 0x1u);
            nir_def *v_child = nir_load_scratch(&b, 1u, 32u, nir_imm_int(&b, 0u), .align_mul = 4u);
            nir_store_var(&b, out0, v_child, 0x1u);
        }
        nir_pop_if(&b, NULL);

        M2A_ASSERT(!m2a_opt_fold_const_scratch(b.shader));
        M2A_ASSERT_EQ_U64(count_load_scratch(b.shader), 1ULL);
        ralloc_free(b.shader);
    }

    M2A_ASSERT(!m2a_opt_fold_const_scratch(NULL));
    m2a_compiler_destroy(ctx);
}

static FILE *
open_qc_metallib(void)
{
    static const char *const paths[] = {
        ".cache/gate0/air/quartzcore_air64.metallib",
        "../../.cache/gate0/air/quartzcore_air64.metallib",
        "../../../.cache/gate0/air/quartzcore_air64.metallib",
    };
    for (size_t i = 0u; i < sizeof(paths) / sizeof(paths[0]); i++) {
        FILE *fp = fopen(paths[i], "rb");
        if (fp) {
            return fp;
        }
    }
    return NULL;
}

static void
test_metallib_list_fc_names(void)
{
    struct m2a_fc_name_entry *entries = NULL;
    uint32_t count = 0u;
    M2A_ASSERT(m2a_metallib_list_fc_names(NULL, 0u, NULL, &entries, &count) == M2A_ERR_INVALID_ARG);
    m2a_metallib_free_fc_names(NULL, 0u);

    FILE *fp = open_qc_metallib();
    if (fp) {
        M2A_ASSERT(fseek(fp, 0, SEEK_END) == 0);
        long qsz = ftell(fp);
        M2A_ASSERT(qsz > 0 && fseek(fp, 0, SEEK_SET) == 0);
        uint8_t *qbuf = malloc((size_t)qsz);
        M2A_ASSERT(qbuf != NULL);
        M2A_ASSERT(fread(qbuf, 1u, (size_t)qsz, fp) == (size_t)qsz);
        fclose(fp);

        M2A_ASSERT(m2a_metallib_list_fc_names(qbuf, (size_t)qsz, "nonexistent_fn_xyz",
                                              &entries, &count) == M2A_ERR_BAD_HANDLE);
        M2A_ASSERT(m2a_metallib_list_fc_names(qbuf, (size_t)qsz, "fixed_frag_lph_cph",
                                              &entries, &count) == M2A_OK);
        M2A_ASSERT(entries != NULL && count >= 50u);
        for (uint32_t i = 0u; i < 5u && i < count; i++) {
            uint32_t idx = UINT32_MAX;
            M2A_ASSERT(m2a_metallib_lookup_fc_index(qbuf, (size_t)qsz, "fixed_frag_lph_cph",
                                                    entries[i].name, &idx) == M2A_OK);
            M2A_ASSERT_EQ_U64((uint64_t)idx, (uint64_t)entries[i].index);
        }
        m2a_metallib_free_fc_names(entries, count);
        free(qbuf);
    }
}

static unsigned
count_nir_blocks(const nir_shader *nir)
{
    unsigned blks = 0u;
    nir_foreach_function_impl(impl, (nir_shader *)nir) {
        nir_foreach_block(blk, impl) {
            (void)blk;
            blks++;
        }
    }
    return blks;
}

static void
test_w40_fixed_frag_lph_fast_prune(void)
{
    FILE *fp = open_qc_metallib();
    if (!fp) {
        return;
    }
    M2A_ASSERT(fseek(fp, 0, SEEK_END) == 0);
    long qsz = ftell(fp);
    M2A_ASSERT(qsz > 0 && fseek(fp, 0, SEEK_SET) == 0);
    uint8_t *qbuf = malloc((size_t)qsz);
    M2A_ASSERT(qbuf != NULL);
    M2A_ASSERT(fread(qbuf, 1u, (size_t)qsz, fp) == (size_t)qsz);
    fclose(fp);

    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);
    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);

    void *mem = ralloc_context(NULL);
    struct air_metallib lib;
    const char *perr = NULL;
    M2A_ASSERT(air_metallib_parse(mem, qbuf, (size_t)qsz, &lib, &perr));
    const struct air_metallib_function *fn = NULL;
    for (unsigned i = 0u; i < lib.num_functions; i++) {
        if (strcmp(lib.functions[i].name, "fixed_frag_lph_cph") == 0) {
            fn = &lib.functions[i];
            break;
        }
    }
    M2A_ASSERT(fn != NULL);

    struct air_constant_value *fc = NULL;
    unsigned nfc = air_module_function_constants(mem, fn->bitcode, fn->bitcode_size, &fc);
    M2A_ASSERT(nfc >= 50u);

    /* Case 1: 0-FC baseline translates directly to compact CFG (< 500 blocks vs 8416). */
    struct air_to_nir_options aopts = { .constants = fc, .num_constants = nfc };
    const char *aerr = NULL;
    nir_shader *nir0 = air_to_nir(mem, fn->bitcode, fn->bitcode_size, NULL,
                                  &aopts, nir_opts, NULL, &aerr);
    M2A_ASSERT(nir0 != NULL);
    M2A_ASSERT(count_nir_blocks(nir0) < 500u);
    char err[256] = {0};
    struct m2a_shader_bin *bin0 = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, nir0, &bin0, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(bin0 != NULL);
    m2a_shader_bin_free(bin0);

    /* Case 2: Realistic textured composite FCs also stay < 500 blocks and compile cleanly. */
    struct m2a_fc_name_entry *entries = NULL;
    uint32_t entry_cnt = 0u;
    M2A_ASSERT(m2a_metallib_list_fc_names(qbuf, (size_t)qsz, "fixed_frag_lph_cph",
                                          &entries, &entry_cnt) == M2A_OK);
    for (unsigned i = 0u; i < nfc; i++) {
        fc[i].supplied = true;
        fc[i].bits = 0ULL;
        for (uint32_t j = 0u; j < entry_cnt; j++) {
            if (entries[j].index == fc[i].index && entries[j].name &&
                (strcmp(entries[j].name, "fc_attachment_count") == 0 ||
                 strcmp(entries[j].name, "fc_has_attachment_0") == 0 ||
                 strcmp(entries[j].name, "fc_has_image_0A") == 0)) {
                fc[i].bits = 1ULL;
            }
        }
    }
    nir_shader *nir1 = air_to_nir(mem, fn->bitcode, fn->bitcode_size, NULL,
                                  &aopts, nir_opts, NULL, &aerr);
    M2A_ASSERT(nir1 != NULL);
    M2A_ASSERT(count_nir_blocks(nir1) < 500u);
    struct m2a_shader_bin *bin1 = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, nir1, &bin1, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(bin1 != NULL);
    m2a_shader_bin_free(bin1);

    m2a_metallib_free_fc_names(entries, entry_cnt);
    ralloc_free(mem);
    m2a_compiler_destroy(ctx);
    free(qbuf);
}

extern void disasm_a3xx(uint32_t *dwords, int sizedwords, int level, FILE *out, unsigned gpu_id);

static void
assert_no_post_shpe(const struct m2a_shader_bin *bin, const char *label)
{
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_dwords > 0u);
    FILE *fp = tmpfile();
    M2A_ASSERT(fp != NULL);
    disasm_a3xx((uint32_t *)bin->code, (int)bin->code_dwords, 0, fp,
                bin->gpu_id ? bin->gpu_id : M2A_DEFAULT_GPU_ID);
    rewind(fp);
    char line[512];
    bool saw_shpe = false;
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strstr(line, "shpe") != NULL) {
            saw_shpe = true;
            continue;
        }
        if (saw_shpe) {
            size_t ws = strspn(line, " \t\r\n");
            if (line[ws] == '\0') {
                continue;
            }
            if (!(line[0] == 'l' && strchr(line, ':') != NULL)) {
                fprintf(stderr, "post-shpe instruction in [%s]: %s\n",
                        label ? label : "?", line);
                M2A_ASSERT(0);
            }
            saw_shpe = false;
        }
    }
    M2A_ASSERT(!saw_shpe);
    fclose(fp);
}

static bool
load_corpus_file(const char *rel, uint8_t **out_buf, size_t *out_sz)
{
    static const char *prefixes[] = { "", "../", "../../", "../../../", "../../../../" };
    char path[512];
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", prefixes[i], rel);
        FILE *fp = fopen(path, "rb");
        if (!fp) {
            continue;
        }
        if (fseek(fp, 0, SEEK_END) != 0) {
            fclose(fp);
            return false;
        }
        long sz = ftell(fp);
        if (sz <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
            fclose(fp);
            return false;
        }
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        if (!buf) {
            fclose(fp);
            return false;
        }
        if (fread(buf, 1u, (size_t)sz, fp) != (size_t)sz) {
            free(buf);
            fclose(fp);
            return false;
        }
        fclose(fp);
        *out_buf = buf;
        *out_sz = (size_t)sz;
        return true;
    }
    return false;
}

static void
test_w45_linked_visible_functions(void)
{
    M2A_ASSERT(M2A_SHADER_CACHE_ABI_VER >= 8u);

    uint8_t *rb_buf = NULL, *ir_buf = NULL;
    size_t rb_sz = 0u, ir_sz = 0u;
    if (!load_corpus_file(".cache/gate0/air/corpus/OS/System/Library/PrivateFrameworks/"
                          "RenderBox.framework/default.metallib", &rb_buf, &rb_sz) ||
        !load_corpus_file(".cache/gate0/air/corpus/OS/System/Library/PrivateFrameworks/"
                          "IconRendering.framework/default.metallib", &ir_buf, &ir_sz)) {
        printf("  [skip w45 linked visible test: corpus not present]\n");
        free(rb_buf);
        free(ir_buf);
        return;
    }

    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);

    struct m2a_shader_bin *bin = NULL;
    char err[256] = {0};

    struct m2a_fc_value custom_fc = {
        .index    = 0u,
        .bits_lo  = 0xc0ULL, /* fill_tex | shape_tex | custom_tex active */
        .bits_hi  = 0ULL,
        .supplied = true,
    };

    /* Negative: unlinked custom_effect_fragment must fail mentioning MTL_VISIBLE_FN_REF. */
    M2A_ASSERT(m2a_compile_metallib_fn(ctx, rb_buf, rb_sz, "custom_effect_fragment",
                                       &custom_fc, 1u, &bin, err, sizeof(err)) != M2A_OK);
    M2A_ASSERT(strstr(err, "MTL_VISIBLE_FN_REF") != NULL);
    M2A_ASSERT(bin == NULL);

    /* Case 1: custom_effect_fragment + custom_fn -> IconRendering::clampToEdges_v1. */
    struct m2a_linked_fn_desc lf1 = {
        .linked_name   = "custom_fn",
        .source_name   = "clampToEdges_v1",
        .metallib_data = ir_buf,
        .metallib_size = ir_sz,
    };
    memset(err, 0, sizeof(err));
    m2a_status_t st1 = m2a_compile_metallib_fn_linked(ctx, rb_buf, rb_sz, "custom_effect_fragment",
                                                      &custom_fc, 1u, &lf1, 1u, &bin, err, sizeof(err));
    if (st1 != M2A_OK) {
        fprintf(stderr, "W45 case1 err: %s\n", err);
    }
    M2A_ASSERT(st1 == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    M2A_ASSERT(bin->inline_sampler_count >= 2u);
    assert_no_post_shpe(bin, "ce+clampToEdges_v1");
    m2a_shader_bin_free(bin);
    bin = NULL;

    /* Case 2: custom_effect_fragment + custom_fn -> RenderBox::displacementMap_v1 (with FC 1 = 0). */
    struct m2a_fc_value dm_fc = { .index = 1u, .bits_lo = 0ULL, .supplied = true };
    struct m2a_linked_fn_desc lf2 = {
        .linked_name   = "custom_fn",
        .source_name   = "displacementMap_v1",
        .metallib_data = rb_buf,
        .metallib_size = rb_sz,
        .fc_values     = &dm_fc,
        .num_fc        = 1u,
    };
    memset(err, 0, sizeof(err));
    m2a_status_t st2 = m2a_compile_metallib_fn_linked(ctx, rb_buf, rb_sz, "custom_effect_fragment",
                                                      &custom_fc, 1u, &lf2, 1u, &bin, err, sizeof(err));
    if (st2 != M2A_OK) {
        fprintf(stderr, "W45 case2 err: %s\n", err);
    }
    M2A_ASSERT(st2 == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    assert_no_post_shpe(bin, "ce+displacementMap_v1");
    m2a_shader_bin_free(bin);
    bin = NULL;

    /* Case 3: primitive_image_fragment with shader_state[1] bit 30 (custom_blend live). */
    struct m2a_fc_value prim_fc = {
        .index    = 0u,
        .bits_lo  = ((uint64_t)0x40000000u) << 32,
        .bits_hi  = 0ULL,
        .supplied = true,
    };
    struct m2a_linked_fn_desc lf3 = {
        .linked_name   = "custom_blend",
        .source_name   = "clampedPlusL_v1",
        .metallib_data = ir_buf,
        .metallib_size = ir_sz,
    };
    memset(err, 0, sizeof(err));
    m2a_status_t st3 = m2a_compile_metallib_fn_linked(ctx, rb_buf, rb_sz, "primitive_image_fragment",
                                                      &prim_fc, 1u, &lf3, 1u, &bin, err, sizeof(err));
    if (st3 != M2A_OK) {
        fprintf(stderr, "W45 case3 err: %s\n", err);
    }
    M2A_ASSERT(st3 == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    assert_no_post_shpe(bin, "pimg+clampedPlusL_v1");
    m2a_shader_bin_free(bin);
    bin = NULL;

    /* Case 4: primitive_custom_fragment_depth + custom_fn -> glassHighlight_v1 (fn ptr passed into sample_custom). */
    struct m2a_fc_value prim_custom_fc = {
        .index    = 0u,
        .bits_lo  = 0x30000ULL, /* custom_has_fill_tex | shape_tex | custom_tex active */
        .bits_hi  = 0ULL,
        .supplied = true,
    };
    struct m2a_linked_fn_desc lf4 = {
        .linked_name   = "custom_fn",
        .source_name   = "glassHighlight_v1",
        .metallib_data = ir_buf,
        .metallib_size = ir_sz,
    };
    memset(err, 0, sizeof(err));
    m2a_status_t st4 = m2a_compile_metallib_fn_linked(ctx, rb_buf, rb_sz, "primitive_custom_fragment_depth",
                                                      &prim_custom_fc, 1u, &lf4, 1u, &bin, err, sizeof(err));
    if (st4 != M2A_OK) {
        fprintf(stderr, "W45 case4 err: %s\n", err);
    }
    M2A_ASSERT(st4 == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    assert_no_post_shpe(bin, "pcd+glassHighlight_v1");
    m2a_shader_bin_free(bin);
    bin = NULL;

    /* Case 5: custom_effect_fragment + custom_fn -> RenderBox::glassBackground_v1 (fc1 = 0). */
    struct m2a_fc_value gb_fc = { .index = 1u, .bits_lo = 0ULL, .supplied = true };
    struct m2a_linked_fn_desc lf5 = {
        .linked_name   = "custom_fn",
        .source_name   = "glassBackground_v1",
        .metallib_data = rb_buf,
        .metallib_size = rb_sz,
        .fc_values     = &gb_fc,
        .num_fc        = 1u,
    };
    memset(err, 0, sizeof(err));
    m2a_status_t st5 = m2a_compile_metallib_fn_linked(ctx, rb_buf, rb_sz, "custom_effect_fragment",
                                                      &custom_fc, 1u, &lf5, 1u, &bin, err, sizeof(err));
    if (st5 != M2A_OK) {
        fprintf(stderr, "W45 case5 err: %s\n", err);
    }
    M2A_ASSERT(st5 == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    assert_no_post_shpe(bin, "ce+glassBackground_v1(fc1=0)");
    m2a_shader_bin_free(bin);
    bin = NULL;

    /* Case 6: custom_effect_fragment + glassBackground_v1 (fc1 = 1). */
    struct m2a_fc_value gb_fc1 = { .index = 1u, .bits_lo = 1ULL, .supplied = true };
    struct m2a_linked_fn_desc lf6 = {
        .linked_name   = "custom_fn",
        .source_name   = "glassBackground_v1",
        .metallib_data = rb_buf,
        .metallib_size = rb_sz,
        .fc_values     = &gb_fc1,
        .num_fc        = 1u,
    };
    memset(err, 0, sizeof(err));
    m2a_status_t st6 = m2a_compile_metallib_fn_linked(ctx, rb_buf, rb_sz, "custom_effect_fragment",
                                                      &custom_fc, 1u, &lf6, 1u, &bin, err, sizeof(err));
    if (st6 != M2A_OK) {
        fprintf(stderr, "W45 case6 err: %s\n", err);
    }
    M2A_ASSERT(st6 == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    assert_no_post_shpe(bin, "ce+glassBackground_v1(fc1=1)");
    m2a_shader_bin_free(bin);
    bin = NULL;

    /* Case 7: primitive_custom_fragment_depth + glassBackground_v1 (fc1 = 0). */
    memset(err, 0, sizeof(err));
    m2a_status_t st7 = m2a_compile_metallib_fn_linked(ctx, rb_buf, rb_sz, "primitive_custom_fragment_depth",
                                                      &prim_custom_fc, 1u, &lf5, 1u, &bin, err, sizeof(err));
    if (st7 != M2A_OK) {
        fprintf(stderr, "W45 case7 err: %s\n", err);
    }
    M2A_ASSERT(st7 == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    assert_no_post_shpe(bin, "pcd+glassBackground_v1(fc1=0)");
    m2a_shader_bin_free(bin);

    m2a_compiler_destroy(ctx);
    free(rb_buf);
    free(ir_buf);
}

static void
test_fp16_fine_derivatives_compile(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);

    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nir_opts, "t_fp16_fine_deriv");
    b.shader->info.internal = false;

    nir_variable *in_uv = nir_variable_create(b.shader, nir_var_shader_in,
                                              glsl_f16vec_type(4), "in_h4");
    in_uv->data.location = VARYING_SLOT_VAR0;
    in_uv->data.driver_location = 0;
    in_uv->data.interpolation = INTERP_MODE_SMOOTH;

    nir_variable *out_col = nir_variable_create(b.shader, nir_var_shader_out,
                                                glsl_f16vec_type(4), "out_h4");
    out_col->data.location = FRAG_RESULT_DATA0;
    out_col->data.driver_location = 0;

    nir_def *h = nir_load_var(&b, in_uv);
    nir_def *dx = nir_ddx_fine(&b, h);
    nir_def *dy = nir_ddy_fine(&b, h);
    nir_def *sum = nir_fadd(&b, nir_fabs(&b, dx), nir_fabs(&b, dy));
    nir_store_var(&b, out_col, sum, 0xf);

    nir_assign_io_var_locations(b.shader, nir_var_shader_in,
                                &b.shader->num_inputs, MESA_SHADER_FRAGMENT);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out,
                                &b.shader->num_outputs, MESA_SHADER_FRAGMENT);
    nir_shader_gather_info(b.shader, b.impl);

    struct m2a_lower_a7xx_options lower_opts;
    memset(&lower_opts, 0, sizeof(lower_opts));
    lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    lower_opts.fb_read_slot       = 0u;
    lower_opts.preserve_fp16      = true;
    (void)m2a_nir_lower_a7xx(b.shader, &lower_opts);

    char err[256] = {0};
    struct m2a_shader_bin *bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, b.shader, &bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    M2A_ASSERT(bin->need_full_quad);
    m2a_shader_bin_free(bin);
    ralloc_free(b.shader);
    m2a_compiler_destroy(ctx);
}

static void
test_shader_pack_roundtrip_and_validation(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);

    struct m2a_hw_limits limits;
    M2A_ASSERT(m2a_compiler_get_hw_limits(ctx, &limits) == M2A_OK);

    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);
    struct m2a_lower_a7xx_options lower_opts;
    memset(&lower_opts, 0, sizeof(lower_opts));
    lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    lower_opts.fb_read_slot       = 0u;
    lower_opts.preserve_fp16      = true;

    nir_shader *vs = build_test_vertex_nir(nir_opts);
    M2A_ASSERT(m2a_nir_lower_a7xx(vs, &lower_opts));
    char err[256] = {0};
    struct m2a_shader_bin *bin1 = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, vs, &bin1, err, sizeof(err)) == M2A_OK);
    ralloc_free(vs);

    nir_shader *fs = build_test_fragment_nir(nir_opts);
    M2A_ASSERT(m2a_nir_lower_a7xx(fs, &lower_opts));
    struct m2a_shader_bin *bin2 = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, fs, &bin2, err, sizeof(err)) == M2A_OK);
    ralloc_free(fs);

    uint8_t *blob1 = NULL, *blob2 = NULL;
    size_t blob1_len = 0u, blob2_len = 0u;
    M2A_ASSERT(m2a_shader_cache_serialize(bin1, M2A_SHADER_CACHE_ABI_VER, &blob1, &blob1_len) == M2A_OK);
    M2A_ASSERT(m2a_shader_cache_serialize(bin2, M2A_SHADER_CACHE_ABI_VER, &blob2, &blob2_len) == M2A_OK);

    uint8_t d_hi[32], d_lo[32], d_miss[32];
    memset(d_hi, 0x99, sizeof(d_hi));
    memset(d_lo, 0x22, sizeof(d_lo));
    memset(d_miss, 0x55, sizeof(d_miss));

    /* Deliberately provide unsorted order + duplicate digest to verify sort & dedup. */
    struct m2a_shader_pack_input inputs[3];
    memcpy(inputs[0].digest, d_hi, 32u);
    inputs[0].blob = blob2;
    inputs[0].blob_len = blob2_len;
    memcpy(inputs[1].digest, d_lo, 32u);
    inputs[1].blob = blob1;
    inputs[1].blob_len = blob1_len;
    memcpy(inputs[2].digest, d_hi, 32u);
    inputs[2].blob = blob2;
    inputs[2].blob_len = blob2_len;

    char pack_tmpl[] = "/tmp/m2a_pack_test_XXXXXX";
    int tmp_fd = mkstemp(pack_tmpl);
    M2A_ASSERT(tmp_fd >= 0);
    close(tmp_fd);

    M2A_ASSERT(m2a_shader_pack_write_file(pack_tmpl, M2A_DEFAULT_GPU_ID,
                                          M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                          inputs, 3u) == M2A_OK);

    struct m2a_shader_pack *pack = NULL;
    M2A_ASSERT(m2a_shader_pack_open(pack_tmpl, M2A_DEFAULT_GPU_ID,
                                    M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                    &pack) == M2A_OK);
    M2A_ASSERT(pack != NULL);
    M2A_ASSERT_EQ_U64(m2a_shader_pack_count(pack), 2ULL);

    struct m2a_shader_bin *out1 = NULL, *out2 = NULL, *out_miss = NULL;
    M2A_ASSERT(m2a_shader_pack_lookup(pack, d_lo, M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                      M2A_SHADER_CACHE_ABI_VER, &limits, &out1) == M2A_OK);
    M2A_ASSERT(out1 != NULL && out1->code_bytes == bin1->code_bytes);
    M2A_ASSERT(memcmp(out1->code, bin1->code, bin1->code_bytes) == 0);
    m2a_shader_bin_free(out1);

    M2A_ASSERT(m2a_shader_pack_lookup(pack, d_hi, M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                      M2A_SHADER_CACHE_ABI_VER, &limits, &out2) == M2A_OK);
    M2A_ASSERT(out2 != NULL && out2->code_bytes == bin2->code_bytes);
    M2A_ASSERT(memcmp(out2->code, bin2->code, bin2->code_bytes) == 0);
    m2a_shader_bin_free(out2);

    M2A_ASSERT(m2a_shader_pack_lookup(pack, d_miss, M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                      M2A_SHADER_CACHE_ABI_VER, &limits, &out_miss) != M2A_OK);
    M2A_ASSERT(out_miss == NULL);
    m2a_shader_pack_close(pack);

    /* Reject ABI & GPU ID mismatches */
    M2A_ASSERT(m2a_shader_pack_open(pack_tmpl, M2A_DEFAULT_GPU_ID,
                                    M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER + 1u,
                                    &pack) == M2A_ERR_BAD_HANDLE);
    M2A_ASSERT(m2a_shader_pack_open(pack_tmpl, 740u,
                                    M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                    &pack) == M2A_ERR_BAD_HANDLE);

    /* Payload tamper inside pack must be rejected by BLAKE3 check at lookup */
    FILE *fp = fopen(pack_tmpl, "r+b");
    M2A_ASSERT(fp != NULL);
    M2A_ASSERT(fseek(fp, -1, SEEK_END) == 0);
    int last_b = fgetc(fp);
    M2A_ASSERT(last_b != EOF);
    M2A_ASSERT(fseek(fp, -1, SEEK_END) == 0);
    M2A_ASSERT(fputc((last_b ^ 0x55) & 0xff, fp) != EOF);
    fclose(fp);

    M2A_ASSERT(m2a_shader_pack_open(pack_tmpl, M2A_DEFAULT_GPU_ID,
                                    M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                    &pack) == M2A_OK);
    M2A_ASSERT(m2a_shader_pack_lookup(pack, d_hi, M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                      M2A_SHADER_CACHE_ABI_VER, &limits, &out_miss) != M2A_OK);
    M2A_ASSERT(out_miss == NULL);
    m2a_shader_pack_close(pack);

    /* Magic tamper must reject at open */
    fp = fopen(pack_tmpl, "r+b");
    M2A_ASSERT(fp != NULL);
    M2A_ASSERT(fputc('X', fp) != EOF);
    fclose(fp);
    M2A_ASSERT(m2a_shader_pack_open(pack_tmpl, M2A_DEFAULT_GPU_ID,
                                    M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                    &pack) == M2A_ERR_BAD_HANDLE);

    /* Empty pack (0 entries) opens cleanly and misses lookups */
    M2A_ASSERT(m2a_shader_pack_write_file(pack_tmpl, M2A_DEFAULT_GPU_ID,
                                          M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                          NULL, 0u) == M2A_OK);
    M2A_ASSERT(m2a_shader_pack_open(pack_tmpl, M2A_DEFAULT_GPU_ID,
                                    M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                    &pack) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_shader_pack_count(pack), 0ULL);
    M2A_ASSERT(m2a_shader_pack_lookup(pack, d_lo, M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                      M2A_SHADER_CACHE_ABI_VER, &limits, &out_miss) != M2A_OK);
    m2a_shader_pack_close(pack);

    (void)unlink(pack_tmpl);
    free(blob1);
    free(blob2);
    m2a_shader_bin_free(bin1);
    m2a_shader_bin_free(bin2);
    m2a_compiler_destroy(ctx);
}

static void
test_bindless_64bit_storage_image_uses_heap_tex_set(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);
    M2A_ASSERT(ctx != NULL);

    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);
    M2A_ASSERT(nir_opts != NULL);

    struct m2a_lower_a7xx_options lower_opts;
    memset(&lower_opts, 0, sizeof(lower_opts));
    lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;

    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, nir_opts, "t_img_sets");
    b.shader->info.workgroup_size[0] = 8;
    b.shader->info.workgroup_size[1] = 8;
    b.shader->info.workgroup_size[2] = 1;
    b.shader->info.num_images = 1;

    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *coord = nir_pad_vector(&b, gid, 4);
    nir_def *val = nir_imm_vec4(&b, 1.0f, 0.5f, 0.25f, 1.0f);

    /* 32-bit direct image_store -> M2A_BINDLESS_SET_STAGE_BUF (Set 0) with M2A_STAGE_BUF_IMG_BASE_VS */
    nir_image_store(&b, nir_imm_int(&b, 2), coord, nir_imm_int(&b, 0), val, nir_imm_int(&b, 0),
                    .image_dim = GLSL_SAMPLER_DIM_2D, .format = PIPE_FORMAT_RGBA8888_UNORM,
                    .src_type = nir_type_float32);

    /* 64-bit heap image_store -> M2A_BINDLESS_SET_HEAP_TEX (Set 3) with heap_tex_cap_mask */
    nir_def *heap_rid = nir_imm_int64(&b, (int64_t)((0x1234ULL << 32) | 9ULL));
    nir_image_store(&b, heap_rid, coord, nir_imm_int(&b, 0), val, nir_imm_int(&b, 0),
                    .image_dim = GLSL_SAMPLER_DIM_2D, .format = PIPE_FORMAT_RGBA8888_UNORM,
                    .src_type = nir_type_float32);

    M2A_ASSERT(m2a_nir_lower_a7xx(b.shader, &lower_opts));
    nir_validate_shader(b.shader, "test_bindless_64bit_storage_image");

    bool saw_stage_img = false;
    bool saw_heap_img = false;
    nir_function_impl *impl = nir_shader_get_entrypoint(b.shader);
    nir_foreach_block(blk, impl) {
        nir_foreach_instr(instr, blk) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_bindless_image_store) continue;
            nir_intrinsic_instr *res = nir_instr_as_intrinsic(intr->src[0].ssa->parent_instr);
            M2A_ASSERT(res->intrinsic == nir_intrinsic_bindless_resource_ir3);
            unsigned dset = nir_intrinsic_desc_set(res);
            if (dset == M2A_BINDLESS_SET_STAGE_BUF) {
                saw_stage_img = true;
            } else if (dset == M2A_BINDLESS_SET_HEAP_TEX) {
                saw_heap_img = true;
            }
        }
    }
    M2A_ASSERT(saw_stage_img);
    M2A_ASSERT(saw_heap_img);

    ralloc_free(b.shader);
    m2a_compiler_destroy(ctx);
}

static void
test_compile_clear3d_shaders_and_zero_imm(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);

    struct m2a_shader_bin *vs_bin = NULL;
    struct m2a_shader_bin *fs_bin = NULL;
    char err[256] = {0};
    M2A_ASSERT(m2a_ir3_compile_clear3d_shaders(ctx, &vs_bin, &fs_bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(vs_bin != NULL && fs_bin != NULL);
    M2A_ASSERT(vs_bin->stage == M2A_SHADER_STAGE_VERTEX);
    M2A_ASSERT(vs_bin->writes_pos);
    M2A_ASSERT(vs_bin->inputs_count >= 1u);
    M2A_ASSERT(fs_bin->stage == M2A_SHADER_STAGE_FRAGMENT);
    M2A_ASSERT(fs_bin->constlen >= 1u);
    M2A_ASSERT_EQ_U64(fs_bin->immediate_dwords, 0ULL);
    M2A_ASSERT_EQ_U64(fs_bin->num_ubo_ranges, 0ULL);
    M2A_ASSERT_EQ_U64(fs_bin->num_driver_params, 0ULL);
    M2A_ASSERT(fs_bin->driver_params_ubo_idx < 0);
    M2A_ASSERT(fs_bin->outputs_count >= 1u);

    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.strict_cache_sync = true;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct a7xx_sysmem_clear3d *c3 = NULL;
    M2A_ASSERT(a7xx_sysmem_clear3d_create(dev, vs_bin, fs_bin, 0u, &c3) == M2A_OK);
    M2A_ASSERT(c3 != NULL);
    m2a_device_set_clear3d(dev, c3);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_SRGB, .type = A7XX_TEX_TYPE_2D,
        .width = 128u, .height = 128u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, m2a_device_chip_info(dev)) == M2A_OK);
    struct m2a_bo *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 128u; rp.height = 128u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_SRGB;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[0].clear_color[0] = 0.25f;
    rp.colors[0].clear_color[1] = 0.5f;
    rp.colors[0].clear_color[2] = 0.75f;
    rp.colors[0].clear_color[3] = 1.0f;
    rp.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp.tracked_read_hazards = true;
    rp.chip = m2a_device_chip_info(dev);

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    struct a7xx_rp_end_stats st;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(!st.used_gmem);
    M2A_ASSERT(st.used_clear3d);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_device_set_clear3d(dev, NULL);
    a7xx_sysmem_clear3d_destroy(c3);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
    m2a_shader_bin_free(vs_bin);
    m2a_shader_bin_free(fs_bin);
    m2a_compiler_destroy(ctx);
}

static void
format_hex32(const uint8_t digest[32], char out_hex[65])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; i++) {
        out_hex[i * 2u]      = hex[(digest[i] >> 4u) & 0xfu];
        out_hex[i * 2u + 1u] = hex[digest[i] & 0xfu];
    }
    out_hex[64] = '\0';
}

static void
test_shader_negative_cache_roundtrip_and_validation(void)
{
    char dir_tmpl[] = "/tmp/m2a_neg_cache_test_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    M2A_ASSERT(dir != NULL);
    M2A_ASSERT(chmod(dir, 0700) == 0);

    uint8_t hash_a[32];
    uint8_t hash_b[32];
    memset(hash_a, 0xa1, sizeof(hash_a));
    memset(hash_b, 0xb2, sizeof(hash_b));

    char hex_a[65];
    char hex_b[65];
    format_hex32(hash_a, hex_a);
    format_hex32(hash_b, hex_b);

    char fail_path_a[256];
    char fail_path_b[256];
    (void)snprintf(fail_path_a, sizeof(fail_path_a), "%s/%s.fail", dir, hex_a);
    (void)snprintf(fail_path_b, sizeof(fail_path_b), "%s/%s.fail", dir, hex_b);

    /* 1. Transient / OK statuses must never be persisted to negative cache. */
    M2A_ASSERT(m2a_shader_cache_store_fail(dir, hash_a,
                                           M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                           M2A_SHADER_CACHE_ABI_VER,
                                           M2A_ERR_NO_MEM, "fn_oom", "oom") == M2A_ERR_INVALID_ARG);
    M2A_ASSERT(m2a_shader_cache_store_fail(dir, hash_a,
                                           M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                           M2A_SHADER_CACHE_ABI_VER,
                                           M2A_ERR_IO, "fn_io", "io") == M2A_ERR_INVALID_ARG);
    M2A_ASSERT(m2a_shader_cache_store_fail(dir, hash_a,
                                           M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                           M2A_SHADER_CACHE_ABI_VER,
                                           M2A_OK, "fn_ok", "ok") == M2A_ERR_INVALID_ARG);

    int32_t out_st = -1;
    char out_fn[64];
    char out_err[128];
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_ERR_IO);

    /* 2. Round-trip store_fail / lookup_fail + truncation safety for fn_name & err_msg. */
    char long_fn[128];
    char long_err[256];
    memset(long_fn, 'F', sizeof(long_fn) - 1u);
    long_fn[sizeof(long_fn) - 1u] = '\0';
    memset(long_err, 'E', sizeof(long_err) - 1u);
    long_err[sizeof(long_err) - 1u] = '\0';

    M2A_ASSERT(m2a_shader_cache_store_fail(dir, hash_a,
                                           M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                           M2A_SHADER_CACHE_ABI_VER,
                                           M2A_ERR_UNSUPPORTED,
                                           long_fn, long_err) == M2A_OK);

    struct stat fst;
    M2A_ASSERT(stat(fail_path_a, &fst) == 0);
    M2A_ASSERT_EQ_U64((uint64_t)fst.st_size, 248ULL);

    /* Verify magic header bytes match M2A_NEG_CACHE_MAGIC. */
    uint8_t raw_buf[248];
    int fd = open(fail_path_a, O_RDONLY);
    M2A_ASSERT(fd >= 0);
    M2A_ASSERT(read(fd, raw_buf, sizeof(raw_buf)) == (ssize_t)sizeof(raw_buf));
    close(fd);
    uint32_t disk_magic = 0u;
    memcpy(&disk_magic, raw_buf, sizeof(disk_magic));
    M2A_ASSERT_EQ_U64(disk_magic, (uint64_t)M2A_NEG_CACHE_MAGIC);

    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_OK);
    M2A_ASSERT(out_st == M2A_ERR_UNSUPPORTED);
    M2A_ASSERT_EQ_U64(strlen(out_fn), 63ULL);
    M2A_ASSERT_EQ_U64(strlen(out_err), 127ULL);
    M2A_ASSERT(memcmp(out_fn, long_fn, 63u) == 0);
    M2A_ASSERT(memcmp(out_err, long_err, 127u) == 0);

    /* Caller-side smaller output buffer truncation + optional NULL outputs. */
    char small_fn[10];
    char small_err[12];
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, small_fn, sizeof(small_fn),
                                            small_err, sizeof(small_err)) == M2A_OK);
    M2A_ASSERT_EQ_U64(strlen(small_fn), 9ULL);
    M2A_ASSERT_EQ_U64(strlen(small_err), 11ULL);
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, NULL, 0u, NULL, 0u) == M2A_OK);

    /* NULL fn_name / err_msg store_fail round-trip. */
    M2A_ASSERT(m2a_shader_cache_store_fail(dir, hash_b,
                                           M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                           M2A_SHADER_CACHE_ABI_VER,
                                           M2A_ERR_BOUNDS, NULL, NULL) == M2A_OK);
    memset(out_fn, 'X', sizeof(out_fn));
    memset(out_err, 'Y', sizeof(out_err));
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_b,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_OK);
    M2A_ASSERT(out_st == M2A_ERR_BOUNDS);
    M2A_ASSERT(out_fn[0] == '\0');
    M2A_ASSERT(out_err[0] == '\0');

    /* 3. ABI version bump invalidation. */
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER + 1u,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_ERR_BAD_HANDLE);

    /* 4. gpu_id / chip_id mismatch rejection. */
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID + 1u, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_ERR_BAD_HANDLE);
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID + 1u,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_ERR_BAD_HANDLE);

    /* 5. Corrupted checksum & truncated file rejection. */
    uint8_t corrupt_buf[248];
    memcpy(corrupt_buf, raw_buf, sizeof(corrupt_buf));
    corrupt_buf[sizeof(corrupt_buf) - 1u] ^= 0x5au; /* flip blake3 byte */
    fd = open(fail_path_a, O_WRONLY | O_TRUNC);
    M2A_ASSERT(fd >= 0);
    M2A_ASSERT(write(fd, corrupt_buf, sizeof(corrupt_buf)) == (ssize_t)sizeof(corrupt_buf));
    close(fd);
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_ERR_BAD_HANDLE);

    /* Flip payload byte without updating checksum -> rejected. */
    memcpy(corrupt_buf, raw_buf, sizeof(corrupt_buf));
    corrupt_buf[24] ^= 0x01u;
    fd = open(fail_path_a, O_WRONLY | O_TRUNC);
    M2A_ASSERT(fd >= 0);
    M2A_ASSERT(write(fd, corrupt_buf, sizeof(corrupt_buf)) == (ssize_t)sizeof(corrupt_buf));
    close(fd);
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_ERR_BAD_HANDLE);

    /* Truncated file -> M2A_ERR_BOUNDS. */
    fd = open(fail_path_a, O_WRONLY | O_TRUNC);
    M2A_ASSERT(fd >= 0);
    M2A_ASSERT(write(fd, raw_buf, 100u) == 100);
    close(fd);
    M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_a,
                                            M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                            M2A_SHADER_CACHE_ABI_VER,
                                            &out_st, out_fn, sizeof(out_fn),
                                            out_err, sizeof(out_err)) == M2A_ERR_BOUNDS);

    /* Sandbox denial (non-root EACCES): lookup_fail -> UNSUPPORTED, store_fail -> OK. */
    if (geteuid() != 0u) {
        M2A_ASSERT(chmod(dir, 0000u) == 0);
        M2A_ASSERT(m2a_shader_cache_lookup_fail(dir, hash_b,
                                                M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                                M2A_SHADER_CACHE_ABI_VER,
                                                &out_st, out_fn, sizeof(out_fn),
                                                out_err, sizeof(out_err)) == M2A_ERR_UNSUPPORTED);
        M2A_ASSERT(m2a_shader_cache_store_fail(dir, hash_b,
                                               M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                               M2A_SHADER_CACHE_ABI_VER,
                                               M2A_ERR_UNSUPPORTED,
                                               "fn_ro", "ro") == M2A_OK);
        M2A_ASSERT(chmod(dir, 0700u) == 0);
    }

    (void)unlink(fail_path_a);
    (void)unlink(fail_path_b);
    (void)rmdir(dir);
}

static void
test_b43_split_stage_buf_sets_and_transient_min_off(void)
{
    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);
    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);

    struct m2a_lower_a7xx_options lower_opts;
    memset(&lower_opts, 0, sizeof(lower_opts));
    lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    lower_opts.preserve_fp16      = true;

    /* VS UBO lowers to Set 0 with UBO base 0. */
    nir_builder b_vs = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, nir_opts, "vs_set0");
    b_vs.shader->info.num_ubos = 1u;
    nir_def *vu = nir_load_ubo(&b_vs, 4, 32, nir_imm_int(&b_vs, 2), nir_imm_int(&b_vs, 0),
                               .align_mul = 16, .align_offset = 0, .range = 16);
    nir_variable *vpos = nir_create_variable_with_location(b_vs.shader, nir_var_shader_out,
                                                           VARYING_SLOT_POS, glsl_vec4_type());
    nir_store_var(&b_vs, vpos, vu, 0xf);
    M2A_ASSERT(m2a_nir_lower_a7xx(b_vs.shader, &lower_opts));
    M2A_ASSERT(shader_has_bindless_set(b_vs.shader, M2A_BINDLESS_SET_STAGE_BUF));
    M2A_ASSERT(!shader_has_bindless_set(b_vs.shader, M2A_BINDLESS_SET_STAGE_BUF_FS));
    ralloc_free(b_vs.shader);

    /* FS UBO and direct image lower to Set 6 with base 0 / 64. */
    nir_builder b_fs = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nir_opts, "fs_set6");
    b_fs.shader->info.num_ubos = 1u;
    b_fs.shader->info.num_images = 1u;
    nir_def *fu = nir_load_ubo(&b_fs, 4, 32, nir_imm_int(&b_fs, 1), nir_imm_int(&b_fs, 0),
                               .align_mul = 16, .align_offset = 0, .range = 16);
    nir_image_store(&b_fs, nir_imm_int(&b_fs, 3), nir_imm_ivec4(&b_fs, 0, 0, 0, 0),
                    nir_imm_int(&b_fs, 0), fu, nir_imm_int(&b_fs, 0),
                    .image_dim = GLSL_SAMPLER_DIM_2D, .format = PIPE_FORMAT_RGBA8888_UNORM,
                    .src_type = nir_type_float32);
    nir_variable *fout = nir_create_variable_with_location(b_fs.shader, nir_var_shader_out,
                                                           FRAG_RESULT_DATA0, glsl_vec4_type());
    nir_store_var(&b_fs, fout, fu, 0xf);
    M2A_ASSERT(m2a_nir_lower_a7xx(b_fs.shader, &lower_opts));
    M2A_ASSERT(shader_has_bindless_set(b_fs.shader, M2A_BINDLESS_SET_STAGE_BUF_FS));
    M2A_ASSERT(!shader_has_bindless_set(b_fs.shader, M2A_BINDLESS_SET_STAGE_BUF));
    bool saw_ubo = false, saw_img = false;
    nir_function_impl *fimpl = nir_shader_get_entrypoint(b_fs.shader);
    nir_foreach_block(blk, fimpl) {
        nir_foreach_instr(instr, blk) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_bindless_resource_ir3 &&
                nir_intrinsic_desc_set(intr) == M2A_BINDLESS_SET_STAGE_BUF_FS) {
                uint64_t slot = nir_src_as_uint(intr->src[0]);
                if (slot == M2A_STAGE_BUF_UBO_BASE_FS + 1u) saw_ubo = true;
                if (slot == M2A_STAGE_BUF_IMG_BASE_FS + 3u) saw_img = true;
            }
        }
    }
    M2A_ASSERT(saw_ubo && saw_img);
    ralloc_free(b_fs.shader);
    m2a_compiler_destroy(ctx);

    /* Verify m2a_cmdbuf_alloc_transient_min_off honors min_offset=2048 and caches cpu_base. */
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    struct m2a_bo *b0 = NULL, *b1 = NULL;
    uint64_t off0 = 0ULL, off1 = 0ULL;
    void *ptr0 = NULL, *ptr1 = NULL;
    M2A_ASSERT(m2a_cmdbuf_alloc_transient_min_off(
                   cb, 128ULL, 64ULL, 2048ULL,
                   M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                   &b0, &off0, &ptr0) == M2A_OK);
    M2A_ASSERT(b0 != NULL && ptr0 != NULL && off0 >= 2048ULL);
    M2A_ASSERT(m2a_cmdbuf_alloc_transient_min_off(
                   cb, 128ULL, 64ULL, 2048ULL,
                   M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                   &b1, &off1, &ptr1) == M2A_OK);
    M2A_ASSERT(b1 == b0 && off1 >= off0 + 128ULL);
    M2A_ASSERT((uint8_t *)ptr1 - (uint8_t *)ptr0 == (ptrdiff_t)(off1 - off0));

    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void
test_callee_returns_pointer_struct_and_ptr(void)
{
    /* LLVM bitcode assembled from test_ret_ptr.ll (3216 bytes). */
    static const uint8_t bc[3216] = {
        0xde, 0xc0, 0x17, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x7c, 0x0c, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff, 0x42, 0x43, 0xc0, 0xde, 0x35, 0x14, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
        0x62, 0x0c, 0x30, 0x24, 0x4a, 0x59, 0xbe, 0x66, 0xcd, 0xfb, 0xb5, 0x7f, 0x0b, 0x51, 0x80, 0x4c,
        0x01, 0x00, 0x00, 0x00, 0x21, 0x0c, 0x00, 0x00, 0x91, 0x02, 0x00, 0x00, 0x0b, 0x02, 0x21, 0x00,
        0x02, 0x00, 0x00, 0x00, 0x17, 0x00, 0x00, 0x00, 0x07, 0x81, 0x23, 0x91, 0x41, 0xc8, 0x04, 0x49,
        0x06, 0x10, 0x32, 0x39, 0x92, 0x01, 0x84, 0x0c, 0x25, 0x05, 0x08, 0x19, 0x1e, 0x04, 0x8b, 0x62,
        0x80, 0x14, 0x45, 0x02, 0x42, 0x92, 0x0b, 0x42, 0xa4, 0x10, 0x32, 0x14, 0x38, 0x08, 0x18, 0x4b,
        0x0a, 0x32, 0x52, 0x88, 0x48, 0x70, 0xc4, 0x21, 0x23, 0x44, 0x12, 0x87, 0x8c, 0x10, 0x41, 0x92,
        0x02, 0x64, 0xc8, 0x08, 0xb1, 0x14, 0x20, 0x43, 0x46, 0x88, 0x20, 0xc9, 0x01, 0x32, 0x52, 0x84,
        0x58, 0x0e, 0x90, 0x91, 0x22, 0x44, 0x90, 0xa1, 0x82, 0xa2, 0x02, 0x19, 0xc3, 0x07, 0xcb, 0x15,
        0x09, 0x52, 0x8c, 0x0c, 0x89, 0x20, 0x00, 0x00, 0x34, 0x00, 0x00, 0x00, 0x22, 0x66, 0x04, 0x10,
        0xb2, 0x42, 0x82, 0x49, 0x11, 0x52, 0x42, 0x82, 0x49, 0x91, 0x71, 0xc2, 0x50, 0x48, 0x0a, 0x09,
        0x26, 0x45, 0xc6, 0x05, 0x42, 0x52, 0x26, 0x08, 0x2c, 0x9a, 0x2c, 0x08, 0x66, 0xba, 0xe6, 0x81,
        0x1e, 0xe4, 0xa1, 0x1e, 0xc6, 0x81, 0x1e, 0xdc, 0xa0, 0x1d, 0xca, 0x81, 0x1e, 0xc2, 0x81, 0x1d,
        0xf4, 0x40, 0x0f, 0xe8, 0xa1, 0x1c, 0xf0, 0x81, 0x1e, 0xea, 0x41, 0x1e, 0xca, 0x41, 0x0e, 0xc8,
        0x01, 0x05, 0x61, 0xb2, 0x40, 0x98, 0xa9, 0x9a, 0x07, 0x7a, 0x90, 0x87, 0x7a, 0x18, 0x07, 0x7a,
        0x70, 0x83, 0x76, 0x28, 0x07, 0x7a, 0x08, 0x07, 0x76, 0xd0, 0x03, 0x3d, 0x98, 0x87, 0x70, 0x68,
        0x07, 0x78, 0x60, 0x87, 0x72, 0x90, 0x07, 0x14, 0x8c, 0x19, 0x80, 0x61, 0x04, 0xa1, 0x98, 0x29,
        0x9b, 0x07, 0x7a, 0x90, 0x87, 0x7a, 0x18, 0x07, 0x7a, 0x70, 0x83, 0x71, 0x78, 0x07, 0x79, 0x28,
        0x87, 0x74, 0x68, 0x87, 0x70, 0x38, 0x87, 0x72, 0xd0, 0x03, 0x3d, 0x98, 0x85, 0x70, 0x68, 0x07,
        0x78, 0x60, 0x87, 0x72, 0x90, 0x07, 0x34, 0x08, 0x62, 0x0a, 0x71, 0xc2, 0x30, 0x45, 0x08, 0x62,
        0x04, 0x60, 0x8e, 0x00, 0x0c, 0x86, 0x11, 0x84, 0xa5, 0x14, 0x2a, 0x84, 0xc1, 0x8a, 0x60, 0xd8,
        0x30, 0x02, 0x51, 0xcc, 0x11, 0x20, 0x46, 0x78, 0x70, 0x8e, 0x20, 0x28, 0x4a, 0x0c, 0xc3, 0x48,
        0x26, 0x4b, 0x59, 0xc5, 0x50, 0x81, 0xbd, 0xb5, 0x06, 0x02, 0x00, 0x00, 0x13, 0xb8, 0x70, 0x48,
        0x07, 0x79, 0xb0, 0x03, 0x3a, 0xf8, 0x05, 0x7b, 0x90, 0x83, 0x3c, 0x68, 0x83, 0x70, 0x80, 0x07,
        0x78, 0x60, 0x87, 0x72, 0x68, 0x83, 0x76, 0x08, 0x87, 0x71, 0x78, 0x87, 0x79, 0xc0, 0x07, 0x39,
        0xb8, 0x03, 0x37, 0x80, 0x03, 0x37, 0x80, 0x83, 0x0d, 0xb7, 0x51, 0x0e, 0x6d, 0x00, 0x0f, 0x7a,
        0x60, 0x07, 0x74, 0xa0, 0x07, 0x76, 0x40, 0x07, 0x7a, 0x60, 0x07, 0x74, 0xd0, 0x06, 0xe9, 0x10,
        0x07, 0x7a, 0x80, 0x07, 0x7a, 0x80, 0x07, 0x6d, 0x90, 0x0e, 0x78, 0xa0, 0x07, 0x78, 0xa0, 0x07,
        0x78, 0xd0, 0x06, 0xe9, 0x10, 0x07, 0x76, 0xa0, 0x07, 0x71, 0x60, 0x07, 0x7a, 0x10, 0x07, 0x76,
        0xd0, 0x06, 0xe9, 0x30, 0x07, 0x72, 0xa0, 0x07, 0x73, 0x20, 0x07, 0x7a, 0x30, 0x07, 0x72, 0xd0,
        0x06, 0xe9, 0x60, 0x07, 0x74, 0xa0, 0x07, 0x76, 0x40, 0x07, 0x7a, 0x60, 0x07, 0x74, 0xd0, 0x06,
        0xe6, 0x30, 0x07, 0x72, 0xa0, 0x07, 0x73, 0x20, 0x07, 0x7a, 0x30, 0x07, 0x72, 0xd0, 0x06, 0xe6,
        0x60, 0x07, 0x74, 0xa0, 0x07, 0x76, 0x40, 0x07, 0x7a, 0x60, 0x07, 0x74, 0xd0, 0x06, 0xf6, 0x10,
        0x07, 0x76, 0xa0, 0x07, 0x71, 0x60, 0x07, 0x7a, 0x10, 0x07, 0x76, 0xd0, 0x06, 0xf6, 0x20, 0x07,
        0x74, 0xa0, 0x07, 0x73, 0x20, 0x07, 0x7a, 0x30, 0x07, 0x72, 0xd0, 0x06, 0xf6, 0x30, 0x07, 0x72,
        0xa0, 0x07, 0x73, 0x20, 0x07, 0x7a, 0x30, 0x07, 0x72, 0xd0, 0x06, 0xf6, 0x40, 0x07, 0x78, 0xa0,
        0x07, 0x76, 0x40, 0x07, 0x7a, 0x60, 0x07, 0x74, 0xd0, 0x06, 0xf6, 0x60, 0x07, 0x74, 0xa0, 0x07,
        0x76, 0x40, 0x07, 0x7a, 0x60, 0x07, 0x74, 0xd0, 0x06, 0xf6, 0x90, 0x07, 0x76, 0xa0, 0x07, 0x71,
        0x20, 0x07, 0x78, 0xa0, 0x07, 0x71, 0x20, 0x07, 0x78, 0xd0, 0x06, 0xf6, 0x10, 0x07, 0x72, 0x80,
        0x07, 0x7a, 0x10, 0x07, 0x72, 0x80, 0x07, 0x7a, 0x10, 0x07, 0x72, 0x80, 0x07, 0x6d, 0x60, 0x0f,
        0x71, 0x90, 0x07, 0x72, 0xa0, 0x07, 0x72, 0x50, 0x07, 0x76, 0xa0, 0x07, 0x72, 0x50, 0x07, 0x76,
        0xd0, 0x06, 0xf6, 0x20, 0x07, 0x75, 0x60, 0x07, 0x7a, 0x20, 0x07, 0x75, 0x60, 0x07, 0x7a, 0x20,
        0x07, 0x75, 0x60, 0x07, 0x6d, 0x60, 0x0f, 0x75, 0x10, 0x07, 0x72, 0xa0, 0x07, 0x75, 0x10, 0x07,
        0x72, 0xa0, 0x07, 0x75, 0x10, 0x07, 0x72, 0xd0, 0x06, 0xf6, 0x10, 0x07, 0x70, 0x20, 0x07, 0x74,
        0xa0, 0x07, 0x71, 0x00, 0x07, 0x72, 0x40, 0x07, 0x7a, 0x10, 0x07, 0x70, 0x20, 0x07, 0x74, 0xd0,
        0x06, 0xee, 0x80, 0x07, 0x7a, 0x10, 0x07, 0x76, 0xa0, 0x07, 0x73, 0x20, 0x07, 0x1a, 0x21, 0x4c,
        0x0e, 0xc1, 0xe1, 0x85, 0x7e, 0xb7, 0xcb, 0x2f, 0x35, 0xfb, 0xfe, 0x72, 0x9d, 0xcb, 0xed, 0xb4,
        0x3b, 0xfd, 0x0a, 0xbb, 0xe9, 0xe9, 0xb3, 0x3c, 0x6c, 0x4f, 0xd3, 0xf3, 0x2f, 0xb1, 0x3c, 0x9c,
        0x76, 0xbf, 0x6e, 0xe1, 0xd8, 0x18, 0x16, 0x96, 0x95, 0x5b, 0x35, 0x71, 0x4d, 0xdc, 0xa2, 0x85,
        0x69, 0xb8, 0x56, 0x6e, 0x16, 0x36, 0xb7, 0x72, 0xe3, 0x5b, 0xad, 0x8c, 0x33, 0xe3, 0xc2, 0x30,
        0x59, 0xee, 0x35, 0x1f, 0xcb, 0xc3, 0xf4, 0x31, 0xfa, 0x45, 0x2f, 0xcf, 0xe9, 0x5f, 0x79, 0x99,
        0xfe, 0x85, 0xd3, 0xe5, 0x2e, 0x36, 0x7b, 0x48, 0x05, 0x30, 0x08, 0x02, 0x0c, 0x00, 0x00, 0x00,
        0x40, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x03, 0x0c, 0xa9, 0x98, 0x27, 0x41, 0x80, 0x01, 0x00,
        0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x80, 0x00, 0x60, 0x80, 0x21, 0xd5, 0x06, 0x35, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x30, 0xa4, 0x5a, 0x83, 0xcd,
        0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x60, 0x80, 0x21, 0x95,
        0x29, 0x6c, 0x13, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03,
        0x0c, 0xa9, 0xc2, 0x41, 0xa3, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x18, 0x40, 0x62, 0x83, 0x40, 0x51, 0x4a, 0x01, 0x00, 0x80, 0x2c, 0x10, 0x00, 0x00, 0x00,
        0x08, 0x00, 0x00, 0x00, 0x32, 0x1e, 0x98, 0x10, 0x19, 0x11, 0x4c, 0x90, 0x8c, 0x09, 0x26, 0x47,
        0xc6, 0x04, 0x43, 0x5a, 0xe5, 0x50, 0x80, 0x02, 0x45, 0x50, 0x12, 0x23, 0x00, 0x25, 0x50, 0x06,
        0x00, 0x00, 0x00, 0x00, 0xb1, 0x18, 0x00, 0x00, 0xc1, 0x00, 0x00, 0x00, 0x33, 0x08, 0x80, 0x1c,
        0xc4, 0xe1, 0x1c, 0x66, 0x14, 0x01, 0x3d, 0x88, 0x43, 0x38, 0x84, 0xc3, 0x8c, 0x42, 0x80, 0x07,
        0x79, 0x78, 0x07, 0x73, 0x98, 0x71, 0x0c, 0xe6, 0x00, 0x0f, 0xed, 0x10, 0x0e, 0xf4, 0x80, 0x0e,
        0x33, 0x0c, 0x42, 0x1e, 0xc2, 0xc1, 0x1d, 0xce, 0xa1, 0x1c, 0x66, 0x30, 0x05, 0x3d, 0x88, 0x43,
        0x38, 0x84, 0x83, 0x1b, 0xcc, 0x03, 0x3d, 0xc8, 0x43, 0x3d, 0x8c, 0x03, 0x3d, 0xcc, 0x78, 0x8c,
        0x74, 0x70, 0x07, 0x7b, 0x08, 0x07, 0x79, 0x48, 0x87, 0x70, 0x70, 0x07, 0x7a, 0x70, 0x03, 0x76,
        0x78, 0x87, 0x70, 0x20, 0x87, 0x19, 0xcc, 0x11, 0x0e, 0xec, 0x90, 0x0e, 0xe1, 0x30, 0x0f, 0x6e,
        0x30, 0x0f, 0xe3, 0xf0, 0x0e, 0xf0, 0x50, 0x0e, 0x33, 0x10, 0xc4, 0x1d, 0xde, 0x21, 0x1c, 0xd8,
        0x21, 0x1d, 0xc2, 0x61, 0x1e, 0x66, 0x30, 0x89, 0x3b, 0xbc, 0x83, 0x3b, 0xd0, 0x43, 0x39, 0xb4,
        0x03, 0x3c, 0xbc, 0x83, 0x3c, 0x84, 0x03, 0x3b, 0xcc, 0xf0, 0x14, 0x76, 0x60, 0x07, 0x7b, 0x68,
        0x07, 0x37, 0x68, 0x87, 0x72, 0x68, 0x07, 0x37, 0x80, 0x87, 0x70, 0x90, 0x87, 0x70, 0x60, 0x07,
        0x76, 0x28, 0x07, 0x76, 0xf8, 0x05, 0x76, 0x78, 0x87, 0x77, 0x80, 0x87, 0x5f, 0x08, 0x87, 0x71,
        0x18, 0x87, 0x72, 0x98, 0x87, 0x79, 0x98, 0x81, 0x2c, 0xee, 0xf0, 0x0e, 0xee, 0xe0, 0x0e, 0xf5,
        0xc0, 0x0e, 0xec, 0x30, 0x03, 0x62, 0xc8, 0xa1, 0x1c, 0xe4, 0xa1, 0x1c, 0xcc, 0xa1, 0x1c, 0xe4,
        0xa1, 0x1c, 0xdc, 0x61, 0x1c, 0xca, 0x21, 0x1c, 0xc4, 0x81, 0x1d, 0xca, 0x61, 0x06, 0xd6, 0x90,
        0x43, 0x39, 0xc8, 0x43, 0x39, 0x98, 0x43, 0x39, 0xc8, 0x43, 0x39, 0xb8, 0xc3, 0x38, 0x94, 0x43,
        0x38, 0x88, 0x03, 0x3b, 0x94, 0xc3, 0x2f, 0xbc, 0x83, 0x3c, 0xfc, 0x82, 0x3b, 0xd4, 0x03, 0x3b,
        0xb0, 0xc3, 0x0c, 0xc7, 0x69, 0x87, 0x70, 0x58, 0x87, 0x72, 0x70, 0x83, 0x74, 0x68, 0x07, 0x78,
        0x60, 0x87, 0x74, 0x18, 0x87, 0x74, 0xa0, 0x87, 0x19, 0xce, 0x53, 0x0f, 0xee, 0x00, 0x0f, 0xf2,
        0x50, 0x0e, 0xe4, 0x90, 0x0e, 0xe3, 0x40, 0x0f, 0xe1, 0x20, 0x0e, 0xec, 0x50, 0x0e, 0x33, 0x20,
        0x28, 0x1d, 0xdc, 0xc1, 0x1e, 0xc2, 0x41, 0x1e, 0xd2, 0x21, 0x1c, 0xdc, 0x81, 0x1e, 0xdc, 0xe0,
        0x1c, 0xe4, 0xe1, 0x1d, 0xea, 0x01, 0x1e, 0x66, 0x18, 0x51, 0x38, 0xb0, 0x43, 0x3a, 0x9c, 0x83,
        0x3b, 0xcc, 0x50, 0x24, 0x76, 0x60, 0x07, 0x7b, 0x68, 0x07, 0x37, 0x60, 0x87, 0x77, 0x78, 0x07,
        0x78, 0x98, 0x51, 0x4c, 0xf4, 0x90, 0x0f, 0xf0, 0x50, 0x0e, 0x33, 0x1e, 0x6a, 0x1e, 0xca, 0x61,
        0x1c, 0xe8, 0x21, 0x1d, 0xde, 0xc1, 0x1d, 0x7e, 0x01, 0x1e, 0xe4, 0xa1, 0x1c, 0xcc, 0x21, 0x1d,
        0xf0, 0x61, 0x06, 0x54, 0x85, 0x83, 0x38, 0xcc, 0xc3, 0x3b, 0xb0, 0x43, 0x3d, 0xd0, 0x43, 0x39,
        0xfc, 0xc2, 0x3c, 0xe4, 0x43, 0x3b, 0x88, 0xc3, 0x3b, 0xb0, 0xc3, 0x8c, 0xc5, 0x0a, 0x87, 0x79,
        0x98, 0x87, 0x77, 0x18, 0x87, 0x74, 0x08, 0x07, 0x7a, 0x28, 0x07, 0x72, 0x98, 0x81, 0x5c, 0xe3,
        0x10, 0x0e, 0xec, 0xc0, 0x0e, 0xe5, 0x50, 0x0e, 0xf3, 0x30, 0x23, 0xc1, 0xd2, 0x41, 0x1e, 0xe4,
        0xe1, 0x17, 0xd8, 0xe1, 0x1d, 0xde, 0x01, 0x1e, 0x66, 0x48, 0x19, 0x3b, 0xb0, 0x83, 0x3d, 0xb4,
        0x83, 0x1b, 0x84, 0xc3, 0x38, 0x8c, 0x43, 0x39, 0xcc, 0xc3, 0x3c, 0xb8, 0xc1, 0x39, 0xc8, 0xc3,
        0x3b, 0xd4, 0x03, 0x3c, 0xcc, 0x48, 0xb4, 0x71, 0x08, 0x07, 0x76, 0x60, 0x07, 0x71, 0x08, 0x87,
        0x71, 0x58, 0x87, 0x19, 0xdb, 0xc6, 0x0e, 0xec, 0x60, 0x0f, 0xed, 0xe0, 0x06, 0xf0, 0x20, 0x0f,
        0xe5, 0x30, 0x0f, 0xe5, 0x20, 0x0f, 0xf6, 0x50, 0x0e, 0x6e, 0x10, 0x0e, 0xe3, 0x30, 0x0e, 0xe5,
        0x30, 0x0f, 0xf3, 0xe0, 0x06, 0xe9, 0xe0, 0x0e, 0xe4, 0x50, 0x0e, 0xf8, 0x30, 0x23, 0xe2, 0xec,
        0x61, 0x1c, 0xc2, 0x81, 0x1d, 0xd8, 0xe1, 0x17, 0xec, 0x21, 0x1d, 0xe6, 0x21, 0x1d, 0xc4, 0x21,
        0x1d, 0xd8, 0x21, 0x1d, 0xe8, 0x21, 0x1f, 0x66, 0x20, 0x9d, 0x3b, 0xbc, 0x43, 0x3d, 0xb8, 0x03,
        0x39, 0x94, 0x83, 0x39, 0xcc, 0x58, 0xbc, 0x70, 0x70, 0x07, 0x77, 0x78, 0x07, 0x7a, 0x08, 0x07,
        0x7a, 0x48, 0x87, 0x77, 0x70, 0x87, 0x19, 0xcb, 0xe7, 0x0e, 0xef, 0x30, 0x0f, 0xe1, 0xe0, 0x0e,
        0xe9, 0x40, 0x0f, 0xe9, 0xa0, 0x0f, 0xe5, 0x30, 0xc3, 0x01, 0x03, 0x73, 0xa8, 0x07, 0x77, 0x18,
        0x87, 0x5f, 0x98, 0x87, 0x70, 0x70, 0x87, 0x74, 0xa0, 0x87, 0x74, 0xd0, 0x87, 0x72, 0x98, 0x81,
        0x84, 0x41, 0x39, 0xe0, 0xc3, 0x38, 0xb0, 0x43, 0x3d, 0x90, 0x43, 0x39, 0xcc, 0x40, 0xc4, 0xa0,
        0x1d, 0xca, 0xa1, 0x1d, 0xe0, 0x41, 0x1e, 0xde, 0xc1, 0x1c, 0x66, 0x24, 0x63, 0x30, 0x0e, 0xe1,
        0xc0, 0x0e, 0xec, 0x30, 0x0f, 0xe9, 0x40, 0x0f, 0xe5, 0x30, 0x43, 0x21, 0x83, 0x75, 0x18, 0x07,
        0x73, 0x48, 0x87, 0x5f, 0xa0, 0x87, 0x7c, 0x80, 0x87, 0x72, 0x98, 0xb1, 0x94, 0x01, 0x3c, 0x8c,
        0xc3, 0x3c, 0x94, 0xc3, 0x38, 0xd0, 0x43, 0x3a, 0xbc, 0x83, 0x3b, 0xcc, 0xc3, 0x8c, 0xc5, 0x0c,
        0x48, 0x21, 0x15, 0x42, 0x61, 0x1e, 0xe6, 0x21, 0x1d, 0xce, 0xc1, 0x1d, 0x52, 0x81, 0x14, 0x66,
        0x4c, 0x67, 0x30, 0x0e, 0xef, 0x20, 0x0f, 0xef, 0xe0, 0x06, 0xef, 0x50, 0x0f, 0xf4, 0x30, 0x0f,
        0xe9, 0x40, 0x0e, 0xe5, 0xe0, 0x06, 0xe6, 0x20, 0x0f, 0xe1, 0xd0, 0x0e, 0xe5, 0x00, 0x00, 0x00,
        0x79, 0x20, 0x00, 0x00, 0x5a, 0x00, 0x00, 0x00, 0x72, 0x1e, 0x48, 0x20, 0x43, 0x88, 0x0c, 0x19,
        0x09, 0x72, 0x32, 0x48, 0x20, 0x23, 0x81, 0x8c, 0x91, 0x91, 0xd1, 0x44, 0xa0, 0x10, 0x28, 0x64,
        0x3c, 0x31, 0x32, 0x42, 0x8e, 0x90, 0x21, 0xa3, 0xc8, 0x30, 0x7e, 0x01, 0xd0, 0x22, 0x25, 0xd1,
        0xa5, 0x60, 0xcb, 0xb1, 0x15, 0x00, 0x00, 0x00, 0x61, 0x69, 0x72, 0x2e, 0x6d, 0x61, 0x78, 0x5f,
        0x74, 0x65, 0x78, 0x74, 0x75, 0x72, 0x65, 0x73, 0x61, 0x69, 0x72, 0x2e, 0x74, 0x65, 0x78, 0x74,
        0x75, 0x72, 0x65, 0x61, 0x69, 0x72, 0x2e, 0x6c, 0x6f, 0x63, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x5f,
        0x69, 0x6e, 0x64, 0x65, 0x78, 0x61, 0x69, 0x72, 0x2e, 0x77, 0x72, 0x69, 0x74, 0x65, 0x61, 0x69,
        0x72, 0x2e, 0x61, 0x72, 0x67, 0x5f, 0x74, 0x79, 0x70, 0x65, 0x5f, 0x6e, 0x61, 0x6d, 0x65, 0x74,
        0x65, 0x78, 0x74, 0x75, 0x72, 0x65, 0x32, 0x64, 0x3c, 0x66, 0x6c, 0x6f, 0x61, 0x74, 0x2c, 0x20,
        0x77, 0x72, 0x69, 0x74, 0x65, 0x3e, 0x61, 0x69, 0x72, 0x2e, 0x73, 0x61, 0x6d, 0x70, 0x6c, 0x65,
        0x74, 0x65, 0x78, 0x74, 0x75, 0x72, 0x65, 0x32, 0x64, 0x3c, 0x66, 0x6c, 0x6f, 0x61, 0x74, 0x2c,
        0x20, 0x73, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x3e, 0x61, 0x69, 0x72, 0x2e, 0x73, 0x61, 0x6d, 0x70,
        0x6c, 0x65, 0x72, 0x73, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x72, 0x61, 0x69, 0x72, 0x2e, 0x74, 0x68,
        0x72, 0x65, 0x61, 0x64, 0x5f, 0x70, 0x6f, 0x73, 0x69, 0x74, 0x69, 0x6f, 0x6e, 0x5f, 0x69, 0x6e,
        0x5f, 0x67, 0x72, 0x69, 0x64, 0x75, 0x69, 0x6e, 0x74, 0x32, 0x00, 0x00, 0x23, 0x08, 0x8b, 0x31,
        0x82, 0xb0, 0x1c, 0x23, 0x08, 0x0b, 0x32, 0x82, 0xb0, 0x24, 0x23, 0x08, 0x8b, 0x32, 0x82, 0x00,
        0x08, 0x23, 0x08, 0xcb, 0x32, 0x82, 0xb0, 0x30, 0x33, 0x0c, 0x4d, 0xe0, 0xcc, 0x30, 0x3c, 0x50,
        0x34, 0x03, 0x30, 0x03, 0x12, 0x09, 0x43, 0x34, 0x11, 0x85, 0x31, 0x03, 0x32, 0x09, 0xc3, 0x34,
        0x1d, 0x05, 0x32, 0xc3, 0xf1, 0x24, 0x43, 0x34, 0x15, 0xca, 0x0c, 0x04, 0xb5, 0x14, 0xcc, 0x0c,
        0x04, 0x96, 0x69, 0xdb, 0x0c, 0x83, 0x74, 0x71, 0x32, 0x12, 0x98, 0xa0, 0x8c, 0xd8, 0xd8, 0xec,
        0xda, 0x5c, 0xda, 0xde, 0xc8, 0xea, 0xd8, 0xca, 0x5c, 0xcc, 0xd8, 0xc2, 0xce, 0xe6, 0x46, 0x09,
        0xa8, 0x5c, 0xc2, 0xd2, 0xe4, 0x5c, 0xec, 0xca, 0xe4, 0xe6, 0xd2, 0xde, 0xdc, 0x46, 0x09, 0xaa,
        0x54, 0xc2, 0xd2, 0xe4, 0x5c, 0xd6, 0xca, 0xe4, 0xdc, 0xca, 0xd8, 0x46, 0x09, 0x38, 0x00, 0x00,
        0xa9, 0x18, 0x00, 0x00, 0x2d, 0x00, 0x00, 0x00, 0x0b, 0x0a, 0x72, 0x28, 0x87, 0x77, 0x80, 0x07,
        0x7a, 0x58, 0x70, 0x98, 0x43, 0x3d, 0xb8, 0xc3, 0x38, 0xb0, 0x43, 0x39, 0xd0, 0xc3, 0x82, 0xe6,
        0x1c, 0xc6, 0xa1, 0x0d, 0xe8, 0x41, 0x1e, 0xc2, 0xc1, 0x1d, 0xe6, 0x21, 0x1d, 0xe8, 0x21, 0x1d,
        0xde, 0xc1, 0x1d, 0x16, 0x34, 0xe3, 0x60, 0x0e, 0xe7, 0x50, 0x0f, 0xe1, 0x20, 0x0f, 0xe4, 0x40,
        0x0f, 0xe1, 0x20, 0x0f, 0xe7, 0x50, 0x0e, 0xf4, 0xb0, 0x80, 0x81, 0x07, 0x79, 0x28, 0x87, 0x70,
        0x60, 0x07, 0x76, 0x78, 0x87, 0x71, 0x08, 0x07, 0x7a, 0x28, 0x07, 0x72, 0x58, 0x70, 0x9c, 0xc3,
        0x38, 0xb4, 0x01, 0x3b, 0xa4, 0x83, 0x3d, 0x94, 0xc3, 0x02, 0x6b, 0x1c, 0xd8, 0x21, 0x1c, 0xdc,
        0xe1, 0x1c, 0xdc, 0x20, 0x1c, 0xe4, 0x61, 0x1c, 0xdc, 0x20, 0x1c, 0xe8, 0x81, 0x1e, 0xc2, 0x61,
        0x1c, 0xd0, 0xa1, 0x1c, 0xc8, 0x61, 0x1c, 0xc2, 0x81, 0x1d, 0xd8, 0x61, 0xc1, 0x01, 0x0f, 0xf4,
        0x20, 0x0f, 0xe1, 0x50, 0x0f, 0xf4, 0x80, 0x0e, 0x0b, 0x88, 0x75, 0x18, 0x07, 0x73, 0x48, 0x87,
        0x05, 0xcf, 0x38, 0xbc, 0x83, 0x3b, 0xd8, 0x43, 0x39, 0xc8, 0xc3, 0x39, 0x94, 0x83, 0x3b, 0x8c,
        0x43, 0x39, 0x8c, 0x03, 0x3d, 0xc8, 0x03, 0x3b, 0x00, 0x00, 0x00, 0x00, 0xd1, 0x10, 0x00, 0x00,
        0x06, 0x00, 0x00, 0x00, 0x07, 0xcc, 0x3c, 0xa4, 0x83, 0x3b, 0x9c, 0x03, 0x3b, 0x94, 0x03, 0x3d,
        0xa0, 0x83, 0x3c, 0x94, 0x43, 0x38, 0x90, 0xc3, 0x01, 0x00, 0x00, 0x00, 0x61, 0x20, 0x00, 0x00,
        0x12, 0x00, 0x00, 0x00, 0x13, 0x04, 0x41, 0x2c, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x74, 0x46, 0x03, 0x00, 0xb3, 0x11, 0x01, 0x01, 0x00, 0xb3, 0x11, 0x01, 0x11, 0x00, 0xb3, 0x0d,
        0x01, 0x21, 0x70, 0x10, 0x0e, 0x04, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x26, 0x21, 0x48, 0xb5,
        0x3d, 0x08, 0x54, 0x65, 0x0d, 0xc3, 0x44, 0x5c, 0xe6, 0x40, 0x48, 0x00, 0xf3, 0x58, 0x84, 0x20,
        0xd1, 0x36, 0x21, 0x48, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x61, 0x20, 0x00, 0x00,
        0x07, 0x00, 0x00, 0x00, 0x13, 0x04, 0xc1, 0x68, 0x42, 0x00, 0x70, 0x10, 0x0e, 0x04, 0x00, 0x00,
        0x02, 0x00, 0x00, 0x00, 0xe6, 0x10, 0x3c, 0xd6, 0x10, 0x4c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x61, 0x20, 0x00, 0x00, 0x2b, 0x00, 0x00, 0x00, 0x13, 0x04, 0x41, 0x2c, 0x10, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00, 0x24, 0x6b, 0x80, 0xd8, 0x08, 0x00, 0xc9, 0x11, 0x00, 0x2a, 0x23, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x23, 0x06, 0x06, 0x00, 0x82, 0x60, 0xe1, 0x1f, 0x8e, 0x54, 0x8c, 0x18,
        0x1c, 0x00, 0x0c, 0x82, 0x01, 0x62, 0x21, 0x47, 0x30, 0x9a, 0x10, 0x00, 0x23, 0x06, 0x05, 0x00,
        0x83, 0x60, 0x90, 0x5c, 0xc1, 0x68, 0xc2, 0x10, 0x8c, 0x26, 0x04, 0xc0, 0x68, 0x42, 0x21, 0x8c,
        0x18, 0x34, 0x00, 0x08, 0x82, 0xc1, 0x84, 0x11, 0x42, 0xb0, 0x28, 0x09, 0x82, 0x48, 0xa3, 0x09,
        0x01, 0x30, 0x62, 0x90, 0x00, 0x20, 0x08, 0x06, 0x54, 0x16, 0x39, 0x01, 0x65, 0x6d, 0x38, 0x10,
        0x0f, 0x00, 0x00, 0x00, 0xb6, 0x51, 0x08, 0x8e, 0x13, 0x0d, 0x86, 0x21, 0x4c, 0x8f, 0x3d, 0x10,
        0x12, 0xc0, 0x3c, 0x06, 0x31, 0x18, 0xc8, 0x60, 0x1a, 0x82, 0xf4, 0xd8, 0x85, 0x30, 0x59, 0xe6,
        0x30, 0x48, 0x91, 0x60, 0x15, 0x02, 0x55, 0x99, 0x45, 0x20, 0x59, 0xc6, 0x20, 0x3d, 0x96, 0x35,
        0x0c, 0x83, 0x34, 0x59, 0x07, 0x11, 0x19, 0x01, 0x60, 0x1c, 0xc3, 0x83, 0x5c, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x71, 0x20, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x32, 0x0e, 0x10, 0x22,
        0x84, 0x00, 0xca, 0x04, 0x18, 0xe0, 0x4d, 0x80, 0x02, 0xe7, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x65, 0x0c, 0x00, 0x00, 0x3d, 0x00, 0x00, 0x00, 0x12, 0x03, 0x94, 0xe8, 0x01, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x00, 0x7b, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x4c, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x58, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x58, 0x00, 0x00, 0x00,
        0x06, 0x00, 0x00, 0x00, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0x00, 0x00, 0x00,
        0x1c, 0x00, 0x00, 0x00, 0x9d, 0x00, 0x00, 0x00, 0x60, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00, 0x30, 0x00, 0x00,
        0x0c, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff, 0x00, 0x30, 0x00, 0x00, 0x1b, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
        0x1b, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00, 0x24, 0x00, 0x00,
        0x2b, 0x00, 0x00, 0x00, 0x1b, 0x00, 0x00, 0x00, 0x2b, 0x00, 0x00, 0x00, 0x1b, 0x00, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff, 0x08, 0x24, 0x00, 0x00, 0x46, 0x00, 0x00, 0x00, 0x1b, 0x00, 0x00, 0x00,
        0x46, 0x00, 0x00, 0x00, 0x1b, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x08, 0x24, 0x00, 0x00,
        0x61, 0x00, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x61, 0x00, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff, 0x08, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5d, 0x0c, 0x00, 0x00,
        0x43, 0x00, 0x00, 0x00, 0x12, 0x03, 0x94, 0xfd, 0x01, 0x00, 0x00, 0x00, 0x6d, 0x61, 0x6b, 0x65,
        0x5f, 0x73, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x72, 0x70, 0x61, 0x73, 0x73, 0x74, 0x68, 0x72, 0x6f,
        0x75, 0x67, 0x68, 0x5f, 0x74, 0x65, 0x78, 0x6b, 0x5f, 0x73, 0x74, 0x69, 0x74, 0x63, 0x68, 0x5f,
        0x72, 0x65, 0x74, 0x5f, 0x70, 0x74, 0x72, 0x61, 0x69, 0x72, 0x2e, 0x63, 0x6f, 0x6e, 0x76, 0x65,
        0x72, 0x74, 0x2e, 0x66, 0x2e, 0x76, 0x32, 0x66, 0x33, 0x32, 0x2e, 0x75, 0x2e, 0x76, 0x32, 0x69,
        0x33, 0x32, 0x61, 0x69, 0x72, 0x2e, 0x73, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x5f, 0x74, 0x65, 0x78,
        0x74, 0x75, 0x72, 0x65, 0x5f, 0x32, 0x64, 0x2e, 0x76, 0x34, 0x66, 0x33, 0x32, 0x61, 0x69, 0x72,
        0x2e, 0x77, 0x72, 0x69, 0x74, 0x65, 0x5f, 0x74, 0x65, 0x78, 0x74, 0x75, 0x72, 0x65, 0x5f, 0x32,
        0x64, 0x2e, 0x76, 0x34, 0x66, 0x33, 0x32, 0x31, 0x38, 0x2e, 0x31, 0x2e, 0x33, 0x61, 0x69, 0x72,
        0x36, 0x34, 0x5f, 0x76, 0x32, 0x39, 0x2d, 0x61, 0x70, 0x70, 0x6c, 0x65, 0x2d, 0x6d, 0x61, 0x63,
        0x6f, 0x73, 0x78, 0x32, 0x37, 0x2e, 0x30, 0x2e, 0x30, 0x2f, 0x68, 0x6f, 0x6d, 0x65, 0x2f, 0x6a,
        0x6c, 0x77, 0x2f, 0x2e, 0x67, 0x65, 0x6d, 0x69, 0x6e, 0x69, 0x2f, 0x61, 0x6e, 0x74, 0x69, 0x67,
        0x72, 0x61, 0x76, 0x69, 0x74, 0x79, 0x2f, 0x62, 0x72, 0x61, 0x69, 0x6e, 0x2f, 0x37, 0x61, 0x31,
        0x63, 0x30, 0x61, 0x32, 0x65, 0x2d, 0x35, 0x62, 0x35, 0x62, 0x2d, 0x34, 0x61, 0x34, 0x38, 0x2d,
        0x39, 0x33, 0x61, 0x66, 0x2d, 0x39, 0x63, 0x37, 0x35, 0x65, 0x38, 0x66, 0x38, 0x61, 0x30, 0x32,
        0x39, 0x2f, 0x73, 0x63, 0x72, 0x61, 0x74, 0x63, 0x68, 0x2f, 0x74, 0x65, 0x73, 0x74, 0x5f, 0x72,
        0x65, 0x74, 0x5f, 0x70, 0x74, 0x72, 0x2e, 0x6c, 0x6c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };

    struct m2a_compiler_ctx *ctx = NULL;
    M2A_ASSERT(m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) == M2A_OK);
    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);

    void *mem = ralloc_context(NULL);
    struct air_to_nir_options aopts;
    memset(&aopts, 0, sizeof(aopts));
    struct air_shader_info info;
    memset(&info, 0, sizeof(info));
    const char *aerr = NULL;
    nir_shader *nir = air_to_nir(mem, bc, sizeof(bc), "k_stitch_ret_ptr",
                                 &aopts, nir_opts, &info, &aerr);
    if (!nir) {
        fprintf(stderr, "test_callee_returns_pointer_struct_and_ptr air_to_nir err: %s\n",
                aerr ? aerr : "?");
    }
    M2A_ASSERT(nir != NULL);
    nir_validate_shader(nir, "test_callee_returns_pointer_struct_and_ptr");

    struct m2a_lower_a7xx_options lower_opts;
    memset(&lower_opts, 0, sizeof(lower_opts));
    lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    M2A_ASSERT(m2a_nir_lower_a7xx(nir, &lower_opts));

    char err[256] = {0};
    struct m2a_shader_bin *bin = NULL;
    M2A_ASSERT(m2a_ir3_compile_nir(ctx, nir, &bin, err, sizeof(err)) == M2A_OK);
    M2A_ASSERT(bin != NULL && bin->code != NULL && bin->code_bytes > 0u);
    m2a_shader_bin_free(bin);
    ralloc_free(mem);
    m2a_compiler_destroy(ctx);
}

void
run_compiler_and_cache_tests(void)
{
    printf("Suite: compiler and shader cache\n");
    M2A_RUN_TEST(test_ir3_const_state_init);
    M2A_RUN_TEST(test_lower_a7xx_and_compile_stages);
    M2A_RUN_TEST(test_shader_cache_security_and_roundtrip);
    M2A_RUN_TEST(test_fs_pixlod_branchstack_and_cache_roundtrip);
    M2A_RUN_TEST(test_fs_sampler_prefetch_and_cache_roundtrip);
    M2A_RUN_TEST(test_shader_cache_v4_and_sandbox_deny_noop);
    M2A_RUN_TEST(test_w20_renderbox_fbfetch_no_layer_and_bindless_prefetch);
    M2A_RUN_TEST(test_opt_fold_const_scratch_soundness);
    M2A_RUN_TEST(test_metallib_list_fc_names);
    M2A_RUN_TEST(test_w40_fixed_frag_lph_fast_prune);
    M2A_RUN_TEST(test_w45_linked_visible_functions);
    M2A_RUN_TEST(test_fp16_fine_derivatives_compile);
    M2A_RUN_TEST(test_shader_pack_roundtrip_and_validation);
    M2A_RUN_TEST(test_bindless_64bit_storage_image_uses_heap_tex_set);
    M2A_RUN_TEST(test_compile_clear3d_shaders_and_zero_imm);
    M2A_RUN_TEST(test_shader_negative_cache_roundtrip_and_validation);
    M2A_RUN_TEST(test_b43_split_stage_buf_sets_and_transient_min_off);
    M2A_RUN_TEST(test_callee_returns_pointer_struct_and_ptr);
}
