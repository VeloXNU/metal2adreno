#include "m2a/m2a_compiler.h"
#include "m2a/m2a.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir_air.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "freedreno/common/freedreno_dev_info.h"
#include "freedreno/ir3/ir3.h"
#include "freedreno/ir3/ir3_compiler.h"
#include "freedreno/ir3/ir3_nir.h"
#include "freedreno/ir3/ir3_shader.h"
#include "util/ralloc.h"

_Static_assert((uint32_t)M2A_NIR_SV_VERTEX_ID == (uint32_t)SYSTEM_VALUE_VERTEX_ID, "sv vertex_id");
_Static_assert((uint32_t)M2A_NIR_SV_INSTANCE_ID == (uint32_t)SYSTEM_VALUE_INSTANCE_ID, "sv instance_id");
_Static_assert((uint32_t)M2A_NIR_SV_VERTEX_ID_ZERO_BASE == (uint32_t)SYSTEM_VALUE_VERTEX_ID_ZERO_BASE, "sv vertex_id_zb");
_Static_assert((uint32_t)M2A_NIR_SV_FRAG_COORD == (uint32_t)SYSTEM_VALUE_FRAG_COORD, "sv frag_coord");
_Static_assert((uint32_t)M2A_NIR_SV_FRONT_FACE == (uint32_t)SYSTEM_VALUE_FRONT_FACE, "sv front_face");
_Static_assert((uint32_t)M2A_NIR_SV_SAMPLE_ID == (uint32_t)SYSTEM_VALUE_SAMPLE_ID, "sv sample_id");
_Static_assert((uint32_t)M2A_NIR_SV_SAMPLE_MASK_IN == (uint32_t)SYSTEM_VALUE_SAMPLE_MASK_IN, "sv smask_in");
_Static_assert((uint32_t)M2A_NIR_SV_BARY_PERSP_PIXEL == (uint32_t)SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL, "sv bary persp pix");
_Static_assert((uint32_t)M2A_NIR_SV_BARY_PERSP_SAMPLE == (uint32_t)SYSTEM_VALUE_BARYCENTRIC_PERSP_SAMPLE, "sv bary persp samp");
_Static_assert((uint32_t)M2A_NIR_SV_BARY_PERSP_CENTROID == (uint32_t)SYSTEM_VALUE_BARYCENTRIC_PERSP_CENTROID, "sv bary persp cent");
_Static_assert((uint32_t)M2A_NIR_SV_BARY_PERSP_CENTER_RHW == (uint32_t)SYSTEM_VALUE_BARYCENTRIC_PERSP_CENTER_RHW, "sv bary persp rhw");
_Static_assert((uint32_t)M2A_NIR_SV_BARY_LINEAR_PIXEL == (uint32_t)SYSTEM_VALUE_BARYCENTRIC_LINEAR_PIXEL, "sv bary lin pix");
_Static_assert((uint32_t)M2A_NIR_SV_BARY_LINEAR_CENTROID == (uint32_t)SYSTEM_VALUE_BARYCENTRIC_LINEAR_CENTROID, "sv bary lin cent");
_Static_assert((uint32_t)M2A_NIR_SV_BARY_LINEAR_SAMPLE == (uint32_t)SYSTEM_VALUE_BARYCENTRIC_LINEAR_SAMPLE, "sv bary lin samp");
_Static_assert((uint32_t)M2A_NIR_SV_LOCAL_INVOCATION_ID == (uint32_t)SYSTEM_VALUE_LOCAL_INVOCATION_ID, "sv local_inv_id");
_Static_assert((uint32_t)M2A_NIR_SV_WORKGROUP_ID == (uint32_t)SYSTEM_VALUE_WORKGROUP_ID, "sv workgroup_id");
_Static_assert((uint32_t)M2A_NIR_VERT_ATTRIB_GENERIC0 == (uint32_t)VERT_ATTRIB_GENERIC0, "vert generic0");
_Static_assert((uint32_t)M2A_NIR_VARYING_SLOT_POS == (uint32_t)VARYING_SLOT_POS, "var pos");
_Static_assert((uint32_t)M2A_NIR_VARYING_SLOT_PSIZ == (uint32_t)VARYING_SLOT_PSIZ, "var psiz");
_Static_assert((uint32_t)M2A_NIR_VARYING_SLOT_LAYER == (uint32_t)VARYING_SLOT_LAYER, "var layer");
_Static_assert((uint32_t)M2A_NIR_VARYING_SLOT_VIEWPORT == (uint32_t)VARYING_SLOT_VIEWPORT, "var viewport");
_Static_assert((uint32_t)M2A_NIR_VARYING_SLOT_PNTC == (uint32_t)VARYING_SLOT_PNTC, "var pntc");
_Static_assert((uint32_t)M2A_NIR_VARYING_SLOT_VAR0 == (uint32_t)VARYING_SLOT_VAR0, "var0");
_Static_assert((uint32_t)M2A_NIR_FRAG_RESULT_DEPTH == (uint32_t)FRAG_RESULT_DEPTH, "frag depth");
_Static_assert((uint32_t)M2A_NIR_FRAG_RESULT_STENCIL == (uint32_t)FRAG_RESULT_STENCIL, "frag stencil");
_Static_assert((uint32_t)M2A_NIR_FRAG_RESULT_COLOR == (uint32_t)FRAG_RESULT_COLOR, "frag color");
_Static_assert((uint32_t)M2A_NIR_FRAG_RESULT_SAMPLE_MASK == (uint32_t)FRAG_RESULT_SAMPLE_MASK, "frag smask");
_Static_assert((uint32_t)M2A_NIR_FRAG_RESULT_DATA0 == (uint32_t)FRAG_RESULT_DATA0, "frag data0");

struct m2a_compiler_ctx {
    struct fd_dev_id              dev_id;
    /* ir3_compiler retains this pointer for its entire lifetime. */
    struct fd_dev_id              ir3_dev_id;
    struct fd_dev_info            dev_info_copy;
    const struct fd_dev_info     *dev_info;
    struct ir3_compiler          *compiler;
    struct m2a_lower_a7xx_options lower_opts;
};

static void
set_err(char *err_buf, size_t err_cap, const char *msg)
{
    if (err_buf && err_cap > 0u) {
        (void)snprintf(err_buf, err_cap, "%s", msg ? msg : "unknown error");
    }
}

void
m2a_ir3_init_variant_const_state(struct ir3_shader_variant *v)
{
    if (!v || !v->const_state) {
        return;
    }
    v->const_state->consts_ubo.idx = -1;
    v->const_state->driver_params_ubo.idx = -1;
    v->const_state->primitive_map_ubo.idx = -1;
    v->const_state->primitive_param_ubo.idx = -1;
}

m2a_status_t
m2a_compiler_create(uint32_t gpu_id,
                    uint32_t chip_id,
                    const struct m2a_lower_a7xx_options *opts,
                    struct m2a_compiler_ctx **out_ctx)
{
    if (!out_ctx) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_ctx = NULL;

    struct m2a_compiler_ctx *ctx = calloc(1u, sizeof(*ctx));
    if (!ctx) {
        return M2A_ERR_NO_MEM;
    }

    ctx->dev_id.gpu_id = gpu_id != 0u ? gpu_id : M2A_DEFAULT_GPU_ID;
    ctx->dev_id.chip_id = chip_id != 0u ? (uint64_t)chip_id : (uint64_t)M2A_DEFAULT_CHIP_ID;
    ctx->ir3_dev_id = ctx->dev_id;
    ctx->dev_info = fd_dev_info_raw(&ctx->ir3_dev_id);
    if (!ctx->dev_info && ctx->dev_id.gpu_id >= 800u) {
        /* Older Mesa 25.0.7 dev_info table lacks Gen 8 entries; start from A750
         * and apply Adreno 840 (a8xx_base + a8xx_gen2) props from Mesa freedreno_devices.py. */
        ctx->ir3_dev_id.gpu_id = M2A_DEFAULT_GPU_ID;
        ctx->ir3_dev_id.chip_id = (uint64_t)M2A_DEFAULT_CHIP_ID;
        const struct fd_dev_info *base_info = fd_dev_info_raw(&ctx->ir3_dev_id);
        if (base_info) {
            ctx->dev_info_copy = *base_info;
            ctx->dev_info_copy.a6xx.reg_size_vec4 = 128u;
            ctx->dev_info_copy.a6xx.has_dp2acc = false;
            ctx->dev_info_copy.a6xx.supports_double_threadsize = false;
            ctx->dev_info_copy.a6xx.has_fs_tex_prefetch = false;
            ctx->dev_info_copy.a6xx.has_early_preamble = false;
            ctx->dev_info = &ctx->dev_info_copy;
        }
    }
    if (!ctx->dev_info) {
        free(ctx);
        return M2A_ERR_UNSUPPORTED;
    }

    glsl_type_singleton_init_or_ref();

    ctx->lower_opts.heap_tex_cap_mask  = 0x000fffffu;
    ctx->lower_opts.heap_samp_cap_mask = 0x0000ffffu;
    ctx->lower_opts.heap_buf_cap_mask  = 0x000fffffu;
    ctx->lower_opts.fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB;
    ctx->lower_opts.fb_read_slot       = 0u;
    ctx->lower_opts.fb_read_samples    = 1u;
    ctx->lower_opts.preserve_fp16      = true;
    if (opts) {
        if (opts->heap_tex_cap_mask != 0u) {
            ctx->lower_opts.heap_tex_cap_mask = opts->heap_tex_cap_mask;
        }
        if (opts->heap_samp_cap_mask != 0u) {
            ctx->lower_opts.heap_samp_cap_mask = opts->heap_samp_cap_mask;
        }
        if (opts->heap_buf_cap_mask != 0u) {
            ctx->lower_opts.heap_buf_cap_mask = opts->heap_buf_cap_mask;
        }
        if (opts->fb_read_set != 0u) {
            ctx->lower_opts.fb_read_set = opts->fb_read_set;
        }
        ctx->lower_opts.fb_read_slot = opts->fb_read_slot;
        if (opts->fb_read_samples != 0u) {
            ctx->lower_opts.fb_read_samples = opts->fb_read_samples;
        }
    }

    struct ir3_compiler_options c_opts = {
        .push_ubo_with_preamble      = true,
        .disable_cache               = true,
        .bindless_fb_read_descriptor = (int)ctx->lower_opts.fb_read_set,
        .bindless_fb_read_slot       = (int)ctx->lower_opts.fb_read_slot,
        /* Bindless SSBO descriptors are packed as FMT6_32_UINT (4B); lower 8/16-bit accesses to 32-bit. */
        .storage_16bit               = false,
        .storage_8bit                = false,
        .lower_base_vertex           = true,
        .shared_push_consts          = false,
    };

    ctx->compiler = ir3_compiler_create(NULL, &ctx->ir3_dev_id, ctx->dev_info, &c_opts);
    if (!ctx->compiler) {
        glsl_type_singleton_decref();
        free(ctx);
        return M2A_ERR_UNSUPPORTED;
    }
    /* metal2adreno does not emit SP_PS_OUTPUT_CONST_CNTL/MASK; disable alias.rt
     * so constant fragment outputs are written through normal registers. */
    ctx->compiler->has_alias_rt = false;
    if (ctx->dev_id.gpu_id >= 800u) {
        /* Adreno 840 (a8xx_gen2):
         * - no FS tex prefetch (freedreno_devices.py)
         * - lower fquantize2f16 (ir3_compiler.c gen>=8)
         * - disable early_preamble (keep normal preamble!) because Gen7 ir3_legalize
         *   omits the Gen8 OPC_SHPE (sy) uGPR barrier before early_preamble ends.
         * - Upstream Mesa ir3_compiler.c:328 only reduces delay_slots for gen == 7
         *   (2/5/1); Gen 8 (Adreno 840) requires 3/6. Also set cat3_src2_read = 0
         *   because Mesa 25.0.7 ir3_delay.c:43 treats all cat3 ops (including sel)
         *   as reading src2 late when gen >= 7, whereas upstream restricts that to
         *   mad/madsh only. */
        ctx->compiler->has_fs_tex_prefetch = false;
        ctx->compiler->has_early_preamble = false;
        ctx->compiler->nir_options.lower_fquantize2f16 = true;
        ctx->compiler->branchstack_size = 512u;
        ctx->compiler->delay_slots.alu_to_alu = 3u;
        ctx->compiler->delay_slots.non_alu = 6u;
        ctx->compiler->delay_slots.cat3_src2_read = 0u;
    }

    *out_ctx = ctx;
    return M2A_OK;
}

void
m2a_compiler_destroy(struct m2a_compiler_ctx *ctx)
{
    if (!ctx) {
        return;
    }
    if (ctx->compiler) {
        ir3_compiler_destroy(ctx->compiler);
    }
    glsl_type_singleton_decref();
    free(ctx);
}

m2a_status_t
m2a_compiler_get_hw_limits(const struct m2a_compiler_ctx *ctx,
                           struct m2a_hw_limits *out_limits)
{
    if (!ctx || !ctx->compiler || !out_limits) {
        return M2A_ERR_INVALID_ARG;
    }
    const struct ir3_compiler *c = ctx->compiler;
    uint32_t max_const = c->max_const_pipeline;
    if (c->max_const_compute > max_const) {
        max_const = c->max_const_compute;
    }
    out_limits->max_instrlen     = 65535u;
    out_limits->max_constlen     = max_const;
    out_limits->max_pvtmem_bytes = 64u * 1024u;
    out_limits->max_shared_bytes = c->compute_lb_size != 0u ? c->compute_lb_size : 64u * 1024u;
    out_limits->max_code_bytes   = 4u * 1024u * 1024u;
    return M2A_OK;
}

const struct nir_shader_compiler_options *
m2a_compiler_get_nir_options(const struct m2a_compiler_ctx *ctx)
{
    if (!ctx || !ctx->compiler) {
        return NULL;
    }
    return ir3_get_compiler_options(ctx->compiler);
}

static bool
lower_uclz_cb(nir_builder *b, nir_instr *instr, void *unused)
{
    (void)unused;
    if (instr->type != nir_instr_type_alu) {
        return false;
    }
    nir_alu_instr *alu = nir_instr_as_alu(instr);
    if (alu->op != nir_op_uclz) {
        return false;
    }
    b->cursor = nir_before_instr(instr);
    nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
    nir_def *r;
    if (x->bit_size == 64) {
        nir_def *hi = nir_unpack_64_2x32_split_y(b, x);
        nir_def *lo = nir_unpack_64_2x32_split_x(b, x);
        nir_def *chi = nir_isub(b, nir_imm_int(b, 31), nir_ufind_msb(b, hi));
        nir_def *clo = nir_isub(b, nir_imm_int(b, 31), nir_ufind_msb(b, lo));
        r = nir_bcsel(b, nir_ieq_imm(b, hi, 0), nir_iadd_imm(b, clo, 32), chi);
    } else if (x->bit_size < 32) {
        nir_def *c32 = nir_isub(b, nir_imm_int(b, 31), nir_ufind_msb(b, nir_u2u32(b, x)));
        r = nir_iadd_imm(b, c32, (uint64_t)(-(int64_t)(32u - x->bit_size)));
    } else {
        r = nir_isub(b, nir_imm_int(b, 31), nir_ufind_msb(b, x));
    }
    nir_def_replace(&alu->def, r);
    return true;
}

static bool
lower_point_coord_cb(nir_builder *b, nir_intrinsic_instr *intr, void *unused)
{
    (void)unused;
    if (intr->intrinsic != nir_intrinsic_load_point_coord) {
        return false;
    }
    nir_variable *pc = nir_find_variable_with_location(b->shader, nir_var_shader_in,
                                                       VARYING_SLOT_PNTC);
    if (!pc) {
        pc = nir_create_variable_with_location(b->shader, nir_var_shader_in,
                                               VARYING_SLOT_PNTC, glsl_vec_type(2));
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_rewrite_uses(&intr->def, nir_load_var(b, pc));
    nir_instr_remove(&intr->instr);
    return true;
}

static bool
lower_half_deriv_cb(nir_builder *b, nir_intrinsic_instr *intr, void *unused)
{
    (void)unused;
    switch (intr->intrinsic) {
    case nir_intrinsic_ddx:
    case nir_intrinsic_ddx_fine:
    case nir_intrinsic_ddx_coarse:
    case nir_intrinsic_ddy:
    case nir_intrinsic_ddy_fine:
    case nir_intrinsic_ddy_coarse:
        break;
    default:
        return false;
    }
    if (intr->def.bit_size != 16) {
        return false;
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *wide = nir_f2f32(b, intr->src[0].ssa);
    nir_intrinsic_instr *d = nir_intrinsic_instr_create(b->shader, intr->intrinsic);
    d->num_components = intr->num_components;
    d->src[0] = nir_src_for_ssa(wide);
    nir_def_init(&d->instr, &d->def, intr->num_components, 32);
    nir_builder_instr_insert(b, &d->instr);
    nir_def_rewrite_uses(&intr->def, nir_f2f16(b, &d->def));
    nir_instr_remove(&intr->instr);
    return true;
}

static bool
is_near_subnormal_fp16_const(const nir_load_const_instr *lc)
{
    if (lc->def.bit_size != 16) {
        return false;
    }
    for (unsigned c = 0u; c < lc->def.num_components; c++) {
        uint16_t mag = lc->value[c].u16 & 0x7fffu;
        if (mag != 0u && mag < 0x1400u) { /* 0 < |half| < 2^-10 (~0.000977) */
            return true;
        }
    }
    return false;
}

static bool
is_fp16_float_alu_op(nir_op op)
{
    switch (op) {
    case nir_op_fadd:
    case nir_op_fsub:
    case nir_op_fmul:
    case nir_op_ffma:
    case nir_op_fdiv:
    case nir_op_frcp:
    case nir_op_fneg:
    case nir_op_fabs:
    case nir_op_fmin:
    case nir_op_fmax:
    case nir_op_fsat:
    case nir_op_fsqrt:
    case nir_op_frsq:
    case nir_op_fdot2:
    case nir_op_fdot3:
    case nir_op_fdot4:
        return true;
    default:
        return false;
    }
}

static bool
is_fp16_cmp_op(nir_op op)
{
    switch (op) {
    case nir_op_flt:
    case nir_op_fge:
    case nir_op_feq:
    case nir_op_fneu:
        return true;
    default:
        return false;
    }
}

static bool
is_used_as_fp16_float(const nir_def *def, unsigned depth)
{
    if (depth > 3u) {
        return false;
    }
    nir_foreach_use(use, def) {
        nir_instr *u = nir_src_parent_instr(use);
        if (u->type != nir_instr_type_alu) {
            continue;
        }
        nir_alu_instr *alu = nir_instr_as_alu(u);
        if (is_fp16_float_alu_op(alu->op) || is_fp16_cmp_op(alu->op) ||
            alu->op == nir_op_f2f32) {
            return true;
        }
        if ((alu->op == nir_op_bcsel && use != &alu->src[0].src) ||
            alu->op == nir_op_mov || alu->op == nir_op_vec2 ||
            alu->op == nir_op_vec3 || alu->op == nir_op_vec4) {
            if (is_used_as_fp16_float(&alu->def, depth + 1u)) {
                return true;
            }
        }
    }
    return false;
}

static nir_def *
swizzle_wide_src(nir_builder *b, nir_def *w, const uint8_t *swiz8, unsigned ncomp)
{
    unsigned swiz[NIR_MAX_VEC_COMPONENTS] = {0u};
    for (unsigned c = 0u; c < ncomp && c < NIR_MAX_VEC_COMPONENTS; c++) {
        swiz[c] = (unsigned)swiz8[c];
    }
    return nir_swizzle(b, w, swiz, ncomp);
}

/* Promote FP16 near-subnormal constant chains to FP32 so Adreno FTZ cannot flush
 * intermediate subnormals to 0.0h and invert signs / blow up denominators. */
static bool
promote_fp16_subnormal_chains(nir_shader *nir)
{
    bool progress = false;

    nir_foreach_function_impl(impl, nir) {
        bool has_candidate = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_load_const) {
                    nir_load_const_instr *lc = nir_instr_as_load_const(instr);
                    if (is_near_subnormal_fp16_const(lc) &&
                        is_used_as_fp16_float(&lc->def, 0u)) {
                        has_candidate = true;
                        break;
                    }
                }
            }
            if (has_candidate) {
                break;
            }
        }
        if (!has_candidate) {
            continue;
        }

        nir_index_ssa_defs(impl);
        unsigned nssa = impl->ssa_alloc;
        if (nssa == 0u) {
            continue;
        }

        nir_def **wide = calloc(nssa, sizeof(nir_def *));
        nir_alu_instr **orig_alu = calloc(nssa, sizeof(nir_alu_instr *));
        bool *replaced = calloc(nssa, sizeof(bool));
        if (!wide || !orig_alu || !replaced) {
            free(wide);
            free(orig_alu);
            free(replaced);
            continue;
        }

        nir_builder b = nir_builder_create(impl);
        bool impl_progress = false;

        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type == nir_instr_type_load_const) {
                    nir_load_const_instr *lc = nir_instr_as_load_const(instr);
                    if (lc->def.index < nssa &&
                        is_near_subnormal_fp16_const(lc) &&
                        is_used_as_fp16_float(&lc->def, 0u)) {
                        nir_const_value vals[NIR_MAX_VEC_COMPONENTS];
                        memset(vals, 0, sizeof(vals));
                        for (unsigned c = 0u; c < lc->def.num_components; c++) {
                            vals[c].f32 = (float)nir_const_value_as_float(lc->value[c], 16u);
                        }
                        b.cursor = nir_before_instr(instr);
                        wide[lc->def.index] = nir_build_imm(&b, lc->def.num_components, 32u, vals);
                        impl_progress = true;
                    }
                    continue;
                }
                if (instr->type != nir_instr_type_alu) {
                    continue;
                }
                nir_alu_instr *alu = nir_instr_as_alu(instr);
                if (alu->def.index >= nssa) {
                    continue;
                }
                unsigned num_srcs = nir_op_infos[alu->op].num_inputs;
                bool any_wide = false;
                for (unsigned i = 0u; i < num_srcs; i++) {
                    if (alu->op == nir_op_bcsel && i == 0u) {
                        continue;
                    }
                    unsigned sidx = alu->src[i].src.ssa->index;
                    if (sidx < nssa && wide[sidx] != NULL) {
                        any_wide = true;
                        break;
                    }
                }
                if (!any_wide) {
                    continue;
                }

                if (alu->op == nir_op_f2f32) {
                    nir_def *w = wide[alu->src[0].src.ssa->index];
                    b.cursor = nir_before_instr(instr);
                    nir_def *sw = swizzle_wide_src(&b, w, alu->src[0].swizzle,
                                                   alu->def.num_components);
                    nir_def_rewrite_uses(&alu->def, sw);
                    replaced[alu->def.index] = true;
                    impl_progress = true;
                } else if (is_fp16_cmp_op(alu->op)) {
                    nir_def *srcs32[NIR_MAX_VEC_COMPONENTS] = {NULL};
                    for (unsigned i = 0u; i < num_srcs; i++) {
                        unsigned sidx = alu->src[i].src.ssa->index;
                        unsigned ncomp = nir_ssa_alu_instr_src_components(alu, i);
                        b.cursor = nir_before_instr(instr);
                        if (sidx < nssa && wide[sidx] != NULL) {
                            srcs32[i] = swizzle_wide_src(&b, wide[sidx],
                                                         alu->src[i].swizzle, ncomp);
                        } else {
                            srcs32[i] = nir_f2f32(&b, nir_ssa_for_alu_src(&b, alu, i));
                        }
                    }
                    b.cursor = nir_before_instr(instr);
                    bool prev_exact = b.exact;
                    b.exact = alu->exact;
                    nir_def *cmp32 = nir_build_alu_src_arr(&b, alu->op, srcs32);
                    b.exact = prev_exact;
                    nir_def_rewrite_uses(&alu->def, cmp32);
                    replaced[alu->def.index] = true;
                    impl_progress = true;
                } else if (alu->def.bit_size == 16u &&
                           (is_fp16_float_alu_op(alu->op) ||
                            alu->op == nir_op_bcsel ||
                            alu->op == nir_op_mov ||
                            alu->op == nir_op_vec2 ||
                            alu->op == nir_op_vec3 ||
                            alu->op == nir_op_vec4)) {
                    nir_def *srcs32[NIR_MAX_VEC_COMPONENTS] = {NULL};
                    for (unsigned i = 0u; i < num_srcs; i++) {
                        b.cursor = nir_before_instr(instr);
                        if (alu->op == nir_op_bcsel && i == 0u) {
                            srcs32[0] = nir_ssa_for_alu_src(&b, alu, 0u);
                            continue;
                        }
                        unsigned sidx = alu->src[i].src.ssa->index;
                        unsigned ncomp = nir_ssa_alu_instr_src_components(alu, i);
                        if (sidx < nssa && wide[sidx] != NULL) {
                            srcs32[i] = swizzle_wide_src(&b, wide[sidx],
                                                         alu->src[i].swizzle, ncomp);
                        } else {
                            srcs32[i] = nir_f2f32(&b, nir_ssa_for_alu_src(&b, alu, i));
                        }
                    }
                    b.cursor = nir_before_instr(instr);
                    bool prev_exact = b.exact;
                    b.exact = alu->exact;
                    nir_def *w32 = nir_build_alu_src_arr(&b, alu->op, srcs32);
                    b.exact = prev_exact;
                    wide[alu->def.index] = w32;
                    orig_alu[alu->def.index] = alu;
                    replaced[alu->def.index] = true;
                    impl_progress = true;
                }
            }
        }

        if (impl_progress) {
            for (unsigned idx = 0u; idx < nssa; idx++) {
                if (!orig_alu[idx] || !wide[idx]) {
                    continue;
                }
                nir_def *orig_def = &orig_alu[idx]->def;
                nir_def *narrow16 = NULL;
                nir_foreach_use_safe(use, orig_def) {
                    nir_instr *parent = nir_src_parent_instr(use);
                    if (parent->type == nir_instr_type_alu) {
                        nir_alu_instr *palu = nir_instr_as_alu(parent);
                        if (palu->def.index < nssa && replaced[palu->def.index]) {
                            continue;
                        }
                    }
                    if (!narrow16) {
                        b.cursor = nir_after_instr(wide[idx]->parent_instr);
                        narrow16 = nir_f2f16(&b, wide[idx]);
                    }
                    nir_src_rewrite(use, narrow16);
                }
            }
            nir_metadata_preserve(impl, nir_metadata_control_flow);
            progress = true;
        }

        free(wide);
        free(orig_alu);
        free(replaced);
    }

    if (progress) {
        (void)nir_opt_dce(nir);
        nir_validate_shader(nir, "promote_fp16_subnormal_chains");
    }
    return progress;
}

static bool
widen_half_varying_cb(nir_builder *b, nir_intrinsic_instr *intr, void *unused)
{
    (void)unused;
    bool store = intr->intrinsic == nir_intrinsic_store_output &&
                 b->shader->info.stage == MESA_SHADER_VERTEX;
    bool load = (intr->intrinsic == nir_intrinsic_load_interpolated_input ||
                 intr->intrinsic == nir_intrinsic_load_input) &&
                b->shader->info.stage == MESA_SHADER_FRAGMENT;
    if (store) {
        if (nir_src_bit_size(intr->src[0]) != 16) {
            return false;
        }
        nir_alu_type t = nir_intrinsic_src_type(intr);
        nir_alu_type base = nir_alu_type_get_base_type(t);
        b->cursor = nir_before_instr(&intr->instr);
        nir_def *w = (base == nir_type_float) ? nir_f2f32(b, intr->src[0].ssa) :
                     (base == nir_type_int)   ? nir_i2i32(b, intr->src[0].ssa) :
                                                nir_u2u32(b, intr->src[0].ssa);
        nir_src_rewrite(&intr->src[0], w);
        nir_intrinsic_set_src_type(intr, (nir_alu_type)(base | 32));
        return true;
    }
    if (load) {
        if (intr->def.bit_size != 16) {
            return false;
        }
        nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_dest_type(intr));
        nir_intrinsic_instr *wide =
            nir_instr_as_intrinsic(nir_instr_clone(b->shader, &intr->instr));
        wide->def.bit_size = 32;
        nir_intrinsic_set_dest_type(wide, (nir_alu_type)(base | 32));
        b->cursor = nir_before_instr(&intr->instr);
        nir_builder_instr_insert(b, &wide->instr);
        nir_def *n = (base == nir_type_float) ? nir_f2f16(b, &wide->def) :
                                                nir_u2u16(b, &wide->def);
        nir_def_rewrite_uses(&intr->def, n);
        nir_instr_remove(&intr->instr);
        return true;
    }
    return false;
}

static bool
instr_needs_quad_helper(const nir_instr *instr)
{
    if (instr->type == nir_instr_type_tex) {
        return nir_tex_instr_has_implicit_derivative(nir_instr_as_tex(instr));
    }
    if (instr->type != nir_instr_type_intrinsic) {
        return false;
    }
    switch (nir_instr_as_intrinsic(instr)->intrinsic) {
    case nir_intrinsic_ddx:
    case nir_intrinsic_ddx_fine:
    case nir_intrinsic_ddx_coarse:
    case nir_intrinsic_ddy:
    case nir_intrinsic_ddy_fine:
    case nir_intrinsic_ddy_coarse:
    case nir_intrinsic_quad_vote_any:
    case nir_intrinsic_quad_vote_all:
    case nir_intrinsic_quad_broadcast:
    case nir_intrinsic_quad_swap_horizontal:
    case nir_intrinsic_quad_swap_vertical:
    case nir_intrinsic_quad_swap_diagonal:
    case nir_intrinsic_quad_swizzle_amd:
        return true;
    default:
        return false;
    }
}

/* air_to_nir populates nir->info directly without nir_shader_gather_info(),
 * so gather quad helper invocation needs for FS derivatives / implicit LOD. */
static void
mark_fs_quad_helper_invocations(nir_shader *nir)
{
    if (nir->info.stage != MESA_SHADER_FRAGMENT ||
        nir->info.fs.needs_quad_helper_invocations) {
        return;
    }
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr_needs_quad_helper(instr)) {
                    nir->info.fs.needs_quad_helper_invocations = true;
                    return;
                }
            }
        }
    }
}

/* Mark scratch bytes touched by store_scratch in blocks other than entry. */
static void
collect_other_block_scratch_writes(nir_function_impl *impl,
                                   nir_block *entry,
                                   uint8_t *dirty_other,
                                   uint32_t sz)
{
    nir_foreach_block(block, impl) {
        if (block == entry) {
            continue;
        }
        nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) {
                continue;
            }
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_store_scratch) {
                continue;
            }
            uint32_t bit_size = intr->src[0].ssa->bit_size;
            if (!nir_src_is_const(intr->src[1]) ||
                (bit_size != 8u && bit_size != 16u && bit_size != 32u && bit_size != 64u)) {
                memset(dirty_other, 1, sz);
                return;
            }
            uint64_t off = nir_src_as_uint(intr->src[1]);
            uint32_t elem_bytes = bit_size / 8u;
            uint32_t ncomp = intr->src[0].ssa->num_components;
            uint32_t wmask = nir_intrinsic_has_write_mask(intr)
                                 ? nir_intrinsic_write_mask(intr)
                                 : (uint32_t)nir_component_mask(ncomp);
            for (uint32_t c = 0u; c < ncomp; c++) {
                if (!(wmask & (1u << c))) {
                    continue;
                }
                uint64_t boff = off + (uint64_t)c * elem_bytes;
                if (boff + elem_bytes > sz) {
                    memset(dirty_other, 1, sz);
                    return;
                }
                memset(dirty_other + boff, 1, elem_bytes);
            }
        }
    }
}

static bool
try_fold_const_load_scratch(nir_builder *b,
                            nir_intrinsic_instr *intr,
                            const uint8_t *cur_val,
                            const uint8_t *cur_known,
                            const uint8_t *dirty_other,
                            uint32_t sz)
{
    uint32_t bit_size = intr->def.bit_size;
    uint32_t ncomp = intr->def.num_components;
    if (!nir_src_is_const(intr->src[0]) ||
        ncomp == 0u || ncomp > NIR_MAX_VEC_COMPONENTS ||
        (bit_size != 8u && bit_size != 16u && bit_size != 32u && bit_size != 64u)) {
        return false;
    }
    uint32_t elem_bytes = bit_size / 8u;
    uint64_t off = nir_src_as_uint(intr->src[0]);
    uint64_t total = (uint64_t)ncomp * elem_bytes;
    if (off > sz || total > sz - off) {
        return false;
    }
    for (uint64_t k = 0u; k < total; k++) {
        if (!cur_known[off + k] || (dirty_other && dirty_other[off + k])) {
            return false;
        }
    }
    nir_const_value vals[NIR_MAX_VEC_COMPONENTS];
    memset(vals, 0, sizeof(vals));
    for (uint32_t c = 0u; c < ncomp; c++) {
        uint64_t u = 0u;
        uint64_t boff = off + (uint64_t)c * elem_bytes;
        for (uint32_t k = 0u; k < elem_bytes; k++) {
            u |= ((uint64_t)cur_val[boff + k]) << (8u * k);
        }
        switch (bit_size) {
        case 8u:  vals[c].u8  = (uint8_t)u;  break;
        case 16u: vals[c].u16 = (uint16_t)u; break;
        case 32u: vals[c].u32 = (uint32_t)u; break;
        case 64u: vals[c].u64 = u;           break;
        default:  return false;
        }
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *imm = nir_build_imm(b, ncomp, bit_size, vals);
    nir_def_rewrite_uses(&intr->def, imm);
    nir_instr_remove(&intr->instr);
    return true;
}

bool
m2a_opt_fold_const_scratch(struct nir_shader *nir)
{
    if (!nir || nir->scratch_size == 0u || nir->scratch_size > 4096u) {
        return false;
    }
    unsigned fn_count = 0u;
    nir_foreach_function_impl(fi, nir) {
        (void)fi;
        fn_count++;
    }
    if (fn_count != 1u) {
        return false;
    }

    uint32_t sz = (uint32_t)nir->scratch_size;
    uint8_t cur_val[4096];
    uint8_t cur_known[4096];
    uint8_t dirty_other[4096];
    memset(cur_val, 0, sz);
    memset(cur_known, 0, sz);
    memset(dirty_other, 0, sz);

    nir_function_impl *impl = nir_shader_get_entrypoint(nir);
    nir_block *entry = nir_start_block(impl);
    nir_builder b = nir_builder_create(impl);
    bool progress = false;

    /* Pass 1: track scratch bytes modified outside the entry block. */
    collect_other_block_scratch_writes(impl, entry, dirty_other, sz);

    /* Pass 2: walk entry block linearly, tracking known bytes and folding reads. */
    nir_foreach_instr_safe(instr, entry) {
        if (instr->type != nir_instr_type_intrinsic) {
            continue;
        }
        nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
        if (intr->intrinsic == nir_intrinsic_store_scratch) {
            uint32_t bit_size = intr->src[0].ssa->bit_size;
            if (!nir_src_is_const(intr->src[1]) ||
                (bit_size != 8u && bit_size != 16u && bit_size != 32u && bit_size != 64u)) {
                memset(cur_known, 0, sz);
                continue;
            }
            uint64_t off = nir_src_as_uint(intr->src[1]);
            uint32_t elem_bytes = bit_size / 8u;
            uint32_t ncomp = intr->src[0].ssa->num_components;
            uint32_t wmask = nir_intrinsic_has_write_mask(intr)
                                 ? nir_intrinsic_write_mask(intr)
                                 : (uint32_t)nir_component_mask(ncomp);
            nir_const_value *cv = nir_src_as_const_value(intr->src[0]);
            for (uint32_t c = 0u; c < ncomp; c++) {
                if (!(wmask & (1u << c))) {
                    continue;
                }
                uint64_t boff = off + (uint64_t)c * elem_bytes;
                if (boff + elem_bytes > sz) {
                    memset(cur_known, 0, sz);
                    break;
                }
                if (!cv) {
                    memset(cur_known + boff, 0, elem_bytes);
                    continue;
                }
                uint64_t v = 0u;
                switch (bit_size) {
                case 8u:  v = cv[c].u8;  break;
                case 16u: v = cv[c].u16; break;
                case 32u: v = cv[c].u32; break;
                case 64u: v = cv[c].u64; break;
                default:  break;
                }
                for (uint32_t k = 0u; k < elem_bytes; k++) {
                    cur_val[boff + k] = (uint8_t)((v >> (8u * k)) & 0xffu);
                    cur_known[boff + k] = 1u;
                }
            }
        } else if (intr->intrinsic == nir_intrinsic_load_scratch) {
            if (try_fold_const_load_scratch(&b, intr, cur_val, cur_known, NULL, sz)) {
                progress = true;
            }
        }
    }

    /* Pass 3: fold immutable entry-block constant bytes in all other blocks. */
    bool any_immutable = false;
    for (uint32_t k = 0u; k < sz; k++) {
        if (cur_known[k] && !dirty_other[k]) {
            any_immutable = true;
            break;
        }
    }
    if (any_immutable) {
        nir_foreach_block(block, impl) {
            if (block == entry) {
                continue;
            }
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) {
                    continue;
                }
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic == nir_intrinsic_load_scratch &&
                    try_fold_const_load_scratch(&b, intr, cur_val, cur_known, dirty_other, sz)) {
                    progress = true;
                }
            }
        }
    }

    nir_metadata_preserve(impl, progress ? nir_metadata_control_flow : nir_metadata_all);
    return progress;
}

static bool
nir_has_unsupported_float_atomic(const nir_shader *nir)
{
    if (!nir) {
        return false;
    }
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) {
                    continue;
                }
                const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                case nir_intrinsic_ssbo_atomic:
                case nir_intrinsic_shared_atomic:
                case nir_intrinsic_global_atomic:
                case nir_intrinsic_image_atomic:
                case nir_intrinsic_bindless_image_atomic: {
                    nir_atomic_op aop = nir_intrinsic_atomic_op(intr);
                    if (aop == nir_atomic_op_fadd ||
                        aop == nir_atomic_op_fmin ||
                        aop == nir_atomic_op_fmax) {
                        return true;
                    }
                    break;
                }
                default:
                    break;
                }
            }
        }
    }
    return false;
}

static bool
nir_exceeds_spill_budget(const nir_shader *nir, uint64_t max_pairs)
{
    if (!nir || max_pairs == 0ULL) {
        return false;
    }
    nir_foreach_function_impl(impl, nir) {
        uint64_t blocks = 0ULL;
        uint64_t defs = 0ULL;
        nir_foreach_block(block, impl) {
            blocks++;
            nir_foreach_instr(instr, block) {
                if (nir_instr_def(instr) != NULL) {
                    defs++;
                }
            }
        }
        if (blocks > 0ULL && defs > (max_pairs / blocks)) {
            return true;
        }
    }
    return false;
}

static enum m2a_shader_stage
to_m2a_stage(gl_shader_stage stage)
{
    switch (stage) {
    case MESA_SHADER_VERTEX:   return M2A_SHADER_STAGE_VERTEX;
    case MESA_SHADER_FRAGMENT: return M2A_SHADER_STAGE_FRAGMENT;
    case MESA_SHADER_COMPUTE:
    case MESA_SHADER_KERNEL:   return M2A_SHADER_STAGE_COMPUTE;
    default:                   return M2A_SHADER_STAGE_NONE;
    }
}

static m2a_status_t
compile_variant_internal(struct m2a_compiler_ctx *ctx,
                         void *mem_ctx,
                         struct nir_shader *nir,
                         const char *label,
                         uint8_t *out_fbfetch_mrt_mask,
                         struct ir3_shader_variant **out_variant,
                         char *err_buf,
                         size_t err_cap)
{
    if (!ctx || !ctx->compiler || !mem_ctx || !nir || !out_variant) {
        set_err(err_buf, err_cap, "invalid compiler argument");
        return M2A_ERR_INVALID_ARG;
    }
    *out_variant = NULL;
    if (out_fbfetch_mrt_mask) {
        *out_fbfetch_mrt_mask = 0u;
    }

    enum m2a_shader_stage stage = to_m2a_stage(nir->info.stage);
    if (stage == M2A_SHADER_STAGE_NONE) {
        set_err(err_buf, err_cap, "unsupported shader stage");
        return M2A_ERR_UNSUPPORTED;
    }

    if (!nir->options) {
        nir->options = ir3_get_compiler_options(ctx->compiler);
    }

    bool had_fbfetch =
        (nir->info.stage == MESA_SHADER_FRAGMENT) && nir->info.fs.uses_fbfetch_output;
    bool had_fbfetch_coherent =
        (nir->info.stage == MESA_SHADER_FRAGMENT) && nir->info.fs.fbfetch_coherent;

    if (nir->scratch_size > 0u && nir->scratch_size <= 4096u) {
        for (unsigned iter = 0u; iter < 8u; iter++) {
            bool p = false;
            p |= nir_copy_prop(nir);
            p |= nir_opt_constant_folding(nir);
            p |= m2a_opt_fold_const_scratch(nir);
            p |= nir_opt_undef(nir);
            p |= nir_opt_dead_cf(nir);
            p |= nir_opt_dce(nir);
            if (!p) {
                break;
            }
        }
        (void)nir_remove_dead_variables(nir, nir_var_function_temp, NULL);
    }

    struct m2a_lower_a7xx_options lower_opts = ctx->lower_opts;
    uint8_t lowered_fb_mask = 0u;
    lower_opts.out_fbfetch_mrt_mask = &lowered_fb_mask;
    (void)m2a_nir_lower_a7xx(nir, &lower_opts);
    if (out_fbfetch_mrt_mask) {
        uint8_t info_mask =
            (nir->info.stage == MESA_SHADER_FRAGMENT)
                ? (uint8_t)((nir->info.outputs_read >> FRAG_RESULT_DATA0) & 0xffULL)
                : 0u;
        *out_fbfetch_mrt_mask = (uint8_t)(lowered_fb_mask | info_mask);
    }

    nir_lower_system_values(nir);
    nir_lower_compute_system_values(nir, NULL);
    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_shader_intrinsics_pass(nir, lower_point_coord_cb,
                                   nir_metadata_control_flow, NULL);
    }
    if (nir->info.stage == MESA_SHADER_COMPUTE ||
        nir->info.stage == MESA_SHADER_KERNEL) {
        nir_lower_io(nir, nir_var_shader_in | nir_var_shader_out,
                     ir3_glsl_type_size,
                     nir_lower_io_use_interpolated_input_intrinsics);
    }
    nir_shader_intrinsics_pass(nir, lower_half_deriv_cb,
                               nir_metadata_control_flow, NULL);
    nir_shader_instructions_pass(nir, lower_uclz_cb,
                                 nir_metadata_control_flow, NULL);

    struct ir3_shader_options s_opts = {
        .api_wavesize  = IR3_SINGLE_OR_DOUBLE,
        .real_wavesize = IR3_SINGLE_OR_DOUBLE,
    };

    ir3_nir_lower_io_to_temporaries(nir);
    if (nir->scratch_size > 0u) {
        (void)nir_lower_scratch_to_var(nir);
    }
    mark_fs_quad_helper_invocations(nir);
    if (nir_has_unsupported_float_atomic(nir)) {
        set_err(err_buf, err_cap, "float atomic unsupported on ir3");
        return M2A_ERR_UNSUPPORTED;
    }
    bool is_comp_stage =
        (stage == M2A_SHADER_STAGE_COMPUTE);
    if (nir_exceeds_spill_budget(nir, is_comp_stage ? 128000000ULL : 384000000ULL)) {
        set_err(err_buf, err_cap, "shader exceeds pre-finalize ir3 spill matrix budget");
        return M2A_ERR_UNSUPPORTED;
    }
    (void)promote_fp16_subnormal_chains(nir);
    ir3_finalize_nir(ctx->compiler, &s_opts.nir_options, nir);

    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_remove_dead_variables(nir, nir_var_shader_in, NULL);
        nir_assign_io_var_locations(nir, nir_var_shader_in,
                                    &nir->num_inputs, MESA_SHADER_FRAGMENT);
    }

    struct ir3_shader *shader = rzalloc_size(mem_ctx, sizeof(*shader));
    if (!shader) {
        set_err(err_buf, err_cap, "out of memory allocating ir3_shader");
        return M2A_ERR_NO_MEM;
    }
    shader->compiler = ctx->compiler;
    shader->type     = nir->info.stage;
    shader->options  = s_opts;
    shader->nir      = nir;
    ir3_nir_post_finalize(shader);
    if (nir_shader_intrinsics_pass(nir, widen_half_varying_cb,
                                   nir_metadata_control_flow, NULL)) {
        ir3_optimize_loop(ctx->compiler, &shader->options.nir_options, nir);
    }

    if (had_fbfetch) {
        nir->info.fs.uses_fbfetch_output = true;
    }
    if (had_fbfetch_coherent) {
        nir->info.fs.fbfetch_coherent = true;
    }

    struct ir3_shader_variant *v = rzalloc_size(shader, sizeof(*v));
    if (!v) {
        set_err(err_buf, err_cap, "out of memory allocating ir3_shader_variant");
        return M2A_ERR_NO_MEM;
    }
    v->type = shader->type;
    v->compiler = ctx->compiler;
    v->shader_options = shader->options;
    v->const_state = rzalloc_size(v, sizeof(*v->const_state));
    if (!v->const_state) {
        set_err(err_buf, err_cap, "out of memory allocating ir3_const_state");
        return M2A_ERR_NO_MEM;
    }
    m2a_ir3_init_variant_const_state(v);
    v->mergedregs = ctx->compiler->gen >= 6;
    v->num_ssbos = nir->info.num_ssbos;
    v->num_ibos = nir->info.num_ssbos + nir->info.num_images;
    v->name = ralloc_strdup(v, label ? label : (nir->info.name ? nir->info.name : "m2a"));
    if (v->type == MESA_SHADER_FRAGMENT) {
        v->fs.early_fragment_tests = nir->info.fs.early_fragment_tests;
        v->fs.color_is_dual_source = nir->info.fs.color_is_dual_source;
        v->fs.uses_fbfetch_output  = nir->info.fs.uses_fbfetch_output;
        v->fs.fbfetch_coherent     = nir->info.fs.fbfetch_coherent;
    } else if (v->type == MESA_SHADER_COMPUTE || v->type == MESA_SHADER_KERNEL) {
        v->cs.force_linear_dispatch = shader->cs.force_linear_dispatch;
        v->cs.req_local_mem = nir->info.shared_size;
    }

    shader->variants = v;
    shader->variant_count = 1u;

    if (nir_exceeds_spill_budget(nir, is_comp_stage ? 16777216ULL : 256000000ULL)) {
        set_err(err_buf, err_cap, "shader exceeds post-finalize ir3 spill matrix budget");
        return M2A_ERR_UNSUPPORTED;
    }

    int ret = ir3_compile_shader_nir(ctx->compiler, shader, v);
    if (ret != 0) {
        set_err(err_buf, err_cap, "ir3_compile_shader_nir failed");
        return M2A_ERR_UNSUPPORTED;
    }

    uint32_t *assembled = ir3_shader_assemble(v);
    if (!assembled || v->info.size == 0u) {
        if (assembled) {
            ralloc_free(assembled);
        }
        set_err(err_buf, err_cap, "ir3_shader_assemble failed");
        return M2A_ERR_UNSUPPORTED;
    }
    if (ctx->dev_id.gpu_id >= 800u) {
        /* Upstream Mesa ir3-cat6.xml ("ir3: Fix gen8 ldc encoding"):
         * On Gen8 (gpu_id >= 800), bit 21 of #cat6-ldc-common (ldc / ldc.k) is SP
         * (1 = full 32-bit GPR SRC1, 0 = half 16-bit hr[SRC1]). */
        uint32_t instr_cnt = v->info.size / 8u;
        for (uint32_t i = 0u; i < instr_cnt; i++) {
            uint64_t q = (uint64_t)assembled[i * 2u] |
                         ((uint64_t)assembled[i * 2u + 1u] << 32);
            if (((q >> 61) & 0x7ULL) == 6ULL &&
                ((q >> 54) & 0x1fULL) == 0ULL &&
                ((q >> 52) & 0x2ULL) == 2ULL &&
                ((q >> 49) & 0x3ULL) == 3ULL &&
                ((q >> 40) & 0x1ULL) == 0ULL &&
                ((q >> 22) & 0x1ULL) == 1ULL &&
                ((q >> 14) & 0x3fULL) == 0x1eULL &&
                ((q >> 4) & 0x3ULL) == 0ULL) {
                assembled[i * 2u] |= (1u << 21);
            }
        }
    }
    v->bin = assembled;
    *out_variant = v;
    return M2A_OK;
}

m2a_status_t
m2a_ir3_compile_variant(struct m2a_compiler_ctx *ctx,
                        void *mem_ctx,
                        struct nir_shader *nir,
                        const char *label,
                        struct ir3_shader_variant **out_variant,
                        char *err_buf,
                        size_t err_cap)
{
    return compile_variant_internal(ctx, mem_ctx, nir, label, NULL,
                                    out_variant, err_buf, err_cap);
}

m2a_status_t
m2a_ir3_compile_nir(struct m2a_compiler_ctx *ctx,
                    struct nir_shader *nir,
                    struct m2a_shader_bin **out_bin,
                    char *err_buf,
                    size_t err_cap)
{
    if (!ctx || !ctx->compiler || !nir || !out_bin) {
        set_err(err_buf, err_cap, "invalid compiler argument");
        return M2A_ERR_INVALID_ARG;
    }
    *out_bin = NULL;

    enum m2a_shader_stage stage = to_m2a_stage(nir->info.stage);
    void *tmp_ctx = ralloc_context(NULL);
    if (!tmp_ctx) {
        return M2A_ERR_NO_MEM;
    }
    struct ir3_shader_variant *v = NULL;
    uint8_t fbfetch_mrt_mask = 0u;
    m2a_status_t st = compile_variant_internal(ctx, tmp_ctx, nir, NULL,
                                               &fbfetch_mrt_mask, &v, err_buf, err_cap);
    if (st != M2A_OK) {
        ralloc_free(tmp_ctx);
        return st;
    }

    uint64_t aligned_sz64 = 0u;
    if (!m2a_align_up_u64(v->info.size, M2A_SHADER_ALIGN, &aligned_sz64) ||
        aligned_sz64 > 4u * 1024u * 1024u) {
        ralloc_free(tmp_ctx);
        set_err(err_buf, err_cap, "assembled ISA exceeds size bounds");
        return M2A_ERR_BOUNDS;
    }

    struct m2a_shader_bin *bin = calloc(1u, sizeof(*bin));
    if (!bin) {
        ralloc_free(tmp_ctx);
        return M2A_ERR_NO_MEM;
    }

    bin->stage = stage;
    bin->gpu_id = ctx->dev_id.gpu_id;
    bin->chip_id = (uint32_t)ctx->dev_id.chip_id;
    bin->code_bytes = (uint32_t)aligned_sz64;
    bin->code_dwords = v->info.sizedwords;
    bin->instrlen = v->instrlen;
    bin->constlen = v->constlen;
    bin->pvtmem_bytes = v->pvtmem_size;
    bin->shared_bytes = v->shared_size;
    bin->branchstack = ir3_shader_branchstack_hw(v);
    bin->full_regs = v->info.max_reg >= 0 ? (uint32_t)(v->info.max_reg + 1) : 0u;
    bin->half_regs = v->info.max_half_reg >= 0 ? (uint32_t)(v->info.max_half_reg + 1) : 0u;
    for (unsigned i = 0u; i < 3u; i++) {
        bin->local_size[i] = v->local_size[i];
    }

    bin->num_ubos     = nir->info.num_ubos;
    bin->num_ssbos    = nir->info.num_ssbos;
    bin->num_images   = nir->info.num_images;
    bin->num_textures = nir->info.num_textures;
    /* All textures, samplers, images, and fb_read ops are lowered to bindless
     * (m2a_nir_lower_a7xx + bindless_fb_read_descriptor >= 0), whereas ir3 still
     * populates v->num_samp from textures_used/num_images and increments it
     * unconditionally on fb_read. Keep non-bindless sampler slot count at 0.
     */
    bin->num_samplers = 0u;
    bin->null_texture_index = -1;

    bin->bindless_tex         = v->bindless_tex || (bin->num_textures > 0u) || v->fs.uses_fbfetch_output;
    bin->bindless_samp        = v->bindless_samp;
    bin->bindless_ibo         = v->bindless_ibo || (bin->num_ssbos + bin->num_images > 0u);
    bin->bindless_ubo         = v->bindless_ubo || (bin->num_ubos > 0u);
    bin->early_preamble       = v->early_preamble;
    bin->uses_fbfetch         = v->fs.uses_fbfetch_output;
    bin->fbfetch_mrt_mask     = fbfetch_mrt_mask
                                    ? fbfetch_mrt_mask
                                    : (bin->uses_fbfetch ? 0xffu : 0u);
    bin->dual_src_blend       = v->dual_src_blend;
    bin->writes_pos           = v->writes_pos;
    bin->writes_smask         = v->writes_smask;
    bin->writes_psize         = v->writes_psize;
    bin->frag_face            = v->frag_face;
    bin->need_full_quad       = v->need_full_quad;
    bin->need_pixlod          = v->need_pixlod;
    bin->prefetch_end_of_quad = v->prefetch_end_of_quad;
    bin->double_threadsize    = v->info.double_threadsize;
    bin->force_linear_dispatch = v->cs.force_linear_dispatch;
    bin->pvtmem_per_wave      = v->pvtmem_per_wave;
    bin->per_samp             = v->per_samp;
    bin->has_kill             = v->has_kill;
    bin->no_earlyz            = v->no_earlyz;
    bin->early_fragment_tests = v->fs.early_fragment_tests;
    bin->writes_stencilref    = v->writes_stencilref;
    bin->fragcoord_compmask   = v->fragcoord_compmask;
    uint32_t pf_n = v->num_sampler_prefetch;
    if (pf_n > M2A_MAX_SAMPLER_PREFETCH) {
        pf_n = M2A_MAX_SAMPLER_PREFETCH;
    }
    bin->prefetch_count = pf_n;
    for (uint32_t i = 0u; i < pf_n; i++) {
        const struct ir3_sampler_prefetch *sp = &v->sampler_prefetch[i];
        bin->prefetches[i].src              = sp->src;
        bin->prefetches[i].samp_id          = sp->samp_id;
        bin->prefetches[i].tex_id           = sp->tex_id;
        bin->prefetches[i].dst              = sp->dst;
        bin->prefetches[i].samp_bindless_id = (uint16_t)sp->samp_bindless_id;
        bin->prefetches[i].tex_bindless_id  = (uint16_t)sp->tex_bindless_id;
        bin->prefetches[i].wrmask           = sp->wrmask;
        bin->prefetches[i].half_precision   = sp->half_precision;
        bin->prefetches[i].bindless         = sp->bindless ? 1u : 0u;
    }

    bin->code = aligned_alloc(M2A_SHADER_ALIGN, bin->code_bytes);
    if (!bin->code) {
        m2a_shader_bin_free(bin);
        ralloc_free(tmp_ctx);
        return M2A_ERR_NO_MEM;
    }
    memset(bin->code, 0, bin->code_bytes);
    memcpy(bin->code, v->bin, v->info.size);

    uint32_t in_n = v->inputs_count;
    if (in_n > M2A_MAX_SHADER_IO) {
        in_n = M2A_MAX_SHADER_IO;
    }
    bin->inputs_count = in_n;
    for (uint32_t i = 0u; i < in_n; i++) {
        bin->inputs[i].slot     = v->inputs[i].slot;
        bin->inputs[i].regid    = v->inputs[i].regid;
        bin->inputs[i].inloc    = v->inputs[i].inloc;
        bin->inputs[i].compmask = v->inputs[i].compmask;
        bin->inputs[i].half     = v->inputs[i].half ? 1u : 0u;
        bin->inputs[i].flat     = v->inputs[i].flat ? 1u : 0u;
        bin->inputs[i].sysval   = v->inputs[i].sysval ? 1u : 0u;
        bin->inputs[i].bary     = v->inputs[i].bary ? 1u : 0u;
    }

    uint32_t out_n = v->outputs_count;
    if (out_n > M2A_MAX_SHADER_IO) {
        out_n = M2A_MAX_SHADER_IO;
    }
    bin->outputs_count = out_n;
    for (uint32_t i = 0u; i < out_n; i++) {
        bin->outputs[i].slot     = v->outputs[i].slot;
        bin->outputs[i].regid    = v->outputs[i].regid;
        bin->outputs[i].compmask = (uint8_t)v->outputs[i].aliased_components;
        bin->outputs[i].bary     = (uint8_t)v->outputs[i].aliased_components;
        bin->outputs[i].half     = v->outputs[i].half ? 1u : 0u;
    }

    uint32_t ubo_n = v->const_state->ubo_state.num_enabled;
    if (ubo_n > M2A_MAX_UBO_PUSH_RANGES) {
        ubo_n = M2A_MAX_UBO_PUSH_RANGES;
    }
    bin->num_ubo_ranges = ubo_n;
    for (uint32_t i = 0u; i < ubo_n; i++) {
        const struct ir3_ubo_range *r = &v->const_state->ubo_state.range[i];
        bin->ubo_ranges[i].block            = r->ubo.block;
        bin->ubo_ranges[i].dst_offset_bytes = r->offset;
        bin->ubo_ranges[i].src_start_bytes  = r->start;
        bin->ubo_ranges[i].src_end_bytes    = r->end;
        bin->ubo_ranges[i].bindless_base    = r->ubo.bindless_base;
        bin->ubo_ranges[i].bindless         = r->ubo.bindless ? 1u : 0u;
    }

    bin->consts_ubo_idx         = v->const_state->consts_ubo.idx;
    bin->constant_data_offset   = v->info.constant_data_offset;
    bin->constant_data_size     = v->constant_data_size;
    bin->driver_params_ubo_idx  = v->const_state->driver_params_ubo.idx;
    bin->driver_params_ubo_size = v->const_state->driver_params_ubo.size;
    bin->num_driver_params      = v->const_state->num_driver_params;
    bin->driver_params_dst_vec4 = v->const_state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
    bin->immediates_dst_vec4    = v->const_state->allocs.max_const_offset_vec4;
    if (!ctx->compiler->load_shader_consts_via_preamble &&
        v->const_state->immediates_count > 0u) {
        uint32_t ic = v->const_state->immediates_count;
        if (ic > M2A_MAX_IMMEDIATES) {
            ic = M2A_MAX_IMMEDIATES;
        }
        bin->immediate_dwords = ic;
        memcpy(bin->immediates, v->const_state->immediates, (size_t)ic * sizeof(uint32_t));
    }

    if (v->constant_data && v->constant_data_size > 0u) {
        bin->constant_data = malloc(v->constant_data_size);
        if (!bin->constant_data) {
            m2a_shader_bin_free(bin);
            ralloc_free(tmp_ctx);
            return M2A_ERR_NO_MEM;
        }
        memcpy(bin->constant_data, v->constant_data, v->constant_data_size);
    }

    ralloc_free(tmp_ctx);
    *out_bin = bin;
    return M2A_OK;
}

static m2a_status_t
extract_metallib_bitcode(void *mem_ctx,
                         const void *data,
                         size_t size,
                         const char *fn_name,
                         const void **out_bc,
                         size_t *out_bc_size,
                         bool *out_library_wrapper,
                         char *err_buf,
                         size_t err_cap)
{
    const void *slice_data = data;
    size_t slice_size = size;
    const void *unwrapped = NULL;
    size_t unwrapped_sz = 0u;
    if (m2a_unwrap_fat_metallib_slice(data, size, &unwrapped, &unwrapped_sz) && unwrapped) {
        slice_data = unwrapped;
        slice_size = unwrapped_sz;
    }

    const uint8_t *raw = (const uint8_t *)slice_data;
    if (slice_size >= 4u && memcmp(raw, "MTLB", 4u) == 0u) {
        const char *parse_err = NULL;
        struct air_metallib lib;
        if (!air_metallib_parse(mem_ctx, slice_data, slice_size, &lib, &parse_err)) {
            set_err(err_buf, err_cap, parse_err ? parse_err : "MTLB parse failed");
            return M2A_ERR_BAD_HANDLE;
        }
        const struct air_metallib_function *picked = NULL;
        for (unsigned i = 0u; i < lib.num_functions; i++) {
            const struct air_metallib_function *f = &lib.functions[i];
            if (fn_name) {
                if (f->name && strcmp(f->name, fn_name) == 0) {
                    picked = f;
                    break;
                }
            } else if (f->type == 0 || f->type == 1 || f->type == 2) {
                picked = f;
                break;
            }
        }
        if (!picked && lib.num_functions > 0u && !fn_name) {
            picked = &lib.functions[0];
        }
        if (!picked) {
            set_err(err_buf, err_cap, "requested shader function not found in metallib");
            return M2A_ERR_BAD_HANDLE;
        }
        *out_bc = picked->bitcode;
        *out_bc_size = picked->bitcode_size;
        if (out_library_wrapper) {
            *out_library_wrapper = (picked->type == 4);
        }
    } else {
        *out_bc = slice_data;
        *out_bc_size = slice_size;
        if (out_library_wrapper) {
            *out_library_wrapper = false;
        }
    }
    return M2A_OK;
}

m2a_status_t
m2a_metallib_list_fc_names(const void *data,
                           size_t size,
                           const char *fn_name,
                           struct m2a_fc_name_entry **out_entries,
                           uint32_t *out_count)
{
    if (out_entries) {
        *out_entries = NULL;
    }
    if (out_count) {
        *out_count = 0u;
    }
    if (!data || size < 4u || !out_entries || !out_count) {
        return M2A_ERR_INVALID_ARG;
    }
    void *mem_ctx = ralloc_context(NULL);
    if (!mem_ctx) {
        return M2A_ERR_NO_MEM;
    }
    const void *bc = NULL;
    size_t bc_size = 0u;
    m2a_status_t rc = extract_metallib_bitcode(mem_ctx, data, size, fn_name,
                                               &bc, &bc_size, NULL, NULL, 0u);
    if (rc != M2A_OK) {
        ralloc_free(mem_ctx);
        return rc;
    }
    struct air_fc_name_entry *air_entries = NULL;
    unsigned count = air_module_list_function_constants(mem_ctx, bc, bc_size, &air_entries);
    if (count == 0u || !air_entries) {
        ralloc_free(mem_ctx);
        return M2A_OK;
    }
    struct m2a_fc_name_entry *res =
        (struct m2a_fc_name_entry *)calloc((size_t)count, sizeof(struct m2a_fc_name_entry));
    if (!res) {
        ralloc_free(mem_ctx);
        return M2A_ERR_NO_MEM;
    }
    for (unsigned i = 0u; i < count; i++) {
        if (air_entries[i].name) {
            size_t slen = strlen(air_entries[i].name);
            res[i].name = (char *)malloc(slen + 1u);
            if (!res[i].name) {
                m2a_metallib_free_fc_names(res, (uint32_t)count);
                ralloc_free(mem_ctx);
                return M2A_ERR_NO_MEM;
            }
            memcpy(res[i].name, air_entries[i].name, slen + 1u);
        }
        res[i].index = (uint32_t)air_entries[i].index;
    }
    ralloc_free(mem_ctx);
    *out_entries = res;
    *out_count = (uint32_t)count;
    return M2A_OK;
}

void
m2a_metallib_free_fc_names(struct m2a_fc_name_entry *entries,
                           uint32_t count)
{
    if (!entries) {
        return;
    }
    for (uint32_t i = 0u; i < count; i++) {
        free(entries[i].name);
    }
    free(entries);
}

m2a_status_t
m2a_metallib_lookup_fc_index(const void *data,
                             size_t size,
                             const char *fn_name,
                             const char *fc_name,
                             uint32_t *out_index)
{
    if (!data || size < 4u || !fc_name || !out_index) {
        return M2A_ERR_INVALID_ARG;
    }
    void *mem_ctx = ralloc_context(NULL);
    const void *bc = NULL;
    size_t bc_size = 0u;
    m2a_status_t rc = extract_metallib_bitcode(mem_ctx, data, size, fn_name,
                                               &bc, &bc_size, NULL, NULL, 0u);
    if (rc != M2A_OK) {
        ralloc_free(mem_ctx);
        return rc;
    }
    unsigned idx = 0u;
    bool ok = air_module_lookup_function_constant(bc, bc_size, fc_name, &idx);
    ralloc_free(mem_ctx);
    if (!ok) {
        return M2A_ERR_BAD_HANDLE;
    }
    *out_index = (uint32_t)idx;
    return M2A_OK;
}

m2a_status_t
m2a_compile_metallib_fn_linked(struct m2a_compiler_ctx *ctx,
                               const void *data,
                               size_t size,
                               const char *fn_name,
                               const struct m2a_fc_value *fc_values,
                               uint32_t num_fc,
                               const struct m2a_linked_fn_desc *linked_fns,
                               uint32_t num_linked_fns,
                               struct m2a_shader_bin **out_bin,
                               char *err_buf,
                               size_t err_cap)
{
    if (!ctx || !data || size < 4u || !out_bin) {
        set_err(err_buf, err_cap, "invalid argument");
        return M2A_ERR_INVALID_ARG;
    }
    *out_bin = NULL;

    void *mem_ctx = ralloc_context(NULL);
    const void *bc = NULL;
    size_t bc_size = 0u;
    bool library_wrapper = false;
    m2a_status_t extract_rc = extract_metallib_bitcode(mem_ctx, data, size, fn_name,
                                                       &bc, &bc_size, &library_wrapper,
                                                       err_buf, err_cap);
    if (extract_rc != M2A_OK) {
        ralloc_free(mem_ctx);
        return extract_rc;
    }

    struct air_constant_value *fc = NULL;
    unsigned num_decl = air_module_function_constants(mem_ctx, bc, bc_size, &fc);
    for (uint32_t u = 0u; u < num_fc; u++) {
        for (unsigned i = 0u; i < num_decl; i++) {
            if (fc[i].index == fc_values[u].index) {
                fc[i].bits     = fc_values[u].bits_lo;
                fc[i].bits_hi  = fc_values[u].bits_hi;
                fc[i].supplied = fc_values[u].supplied;
            }
        }
    }

    struct air_linked_function *air_lf = NULL;
    unsigned num_air_lf = 0u;
    if (linked_fns && num_linked_fns > 0u) {
        air_lf = rzalloc_array(mem_ctx, struct air_linked_function, num_linked_fns);
        for (uint32_t li = 0u; li < num_linked_fns; li++) {
            const struct m2a_linked_fn_desc *ld = &linked_fns[li];
            const char *sname = ld->source_name ? ld->source_name : ld->linked_name;
            if (!ld->linked_name || !ld->metallib_data || ld->metallib_size < 4u) {
                continue;
            }
            const void *lbc = NULL;
            size_t lbc_size = 0u;
            m2a_status_t lrc = extract_metallib_bitcode(mem_ctx, ld->metallib_data,
                                                        ld->metallib_size, sname,
                                                        &lbc, &lbc_size, NULL,
                                                        err_buf, err_cap);
            if (lrc != M2A_OK) {
                ralloc_free(mem_ctx);
                return lrc;
            }
            struct air_constant_value *lfc = NULL;
            unsigned lnum_decl = air_module_function_constants(mem_ctx, lbc, lbc_size, &lfc);
            for (uint32_t u = 0u; u < ld->num_fc; u++) {
                for (unsigned fi = 0u; fi < lnum_decl; fi++) {
                    if (lfc[fi].index == ld->fc_values[u].index) {
                        lfc[fi].bits     = ld->fc_values[u].bits_lo;
                        lfc[fi].bits_hi  = ld->fc_values[u].bits_hi;
                        lfc[fi].supplied = ld->fc_values[u].supplied;
                    }
                }
            }
            air_lf[num_air_lf++] = (struct air_linked_function){
                .name          = ld->linked_name,
                .bitcode       = lbc,
                .size          = lbc_size,
                .constants     = lfc,
                .num_constants = lnum_decl,
            };
        }
    }

    struct air_to_nir_options options = {
        .constants            = fc,
        .num_constants        = num_decl,
        .linked_functions     = air_lf,
        .num_linked_functions = num_air_lf,
        .library_wrapper      = library_wrapper && (num_air_lf == 0u),
    };
    struct air_shader_info info;
    memset(&info, 0, sizeof(info));
    const char *air_err = NULL;
    nir_shader *nir = air_to_nir(mem_ctx, bc, bc_size, NULL, &options,
                                 ir3_get_compiler_options(ctx->compiler),
                                 &info, &air_err);
    if (!nir) {
        set_err(err_buf, err_cap, air_err ? air_err : "air_to_nir failed");
        ralloc_free(mem_ctx);
        return M2A_ERR_UNSUPPORTED;
    }

    m2a_status_t st = m2a_ir3_compile_nir(ctx, nir, out_bin, err_buf, err_cap);
    if (st == M2A_OK && *out_bin) {
        struct m2a_shader_bin *b = *out_bin;
        b->null_texture_index = -1;
        uint32_t icnt = 0u;
        for (unsigned i = 0u; i < info.num_resources; i++) {
            const struct air_resource *r = &info.resources[i];
            if (r->kind == AIR_RESOURCE_TEXTURE && r->null_texture) {
                b->null_texture_index = (int32_t)r->index;
            }
            if (r->kind != AIR_RESOURCE_SAMPLER || !r->inline_sampler ||
                icnt >= M2A_MAX_INLINE_SAMPLERS) {
                continue;
            }
            struct m2a_inline_sampler *is = &b->inline_samplers[icnt++];
            is->slot           = (uint8_t)r->index;
            is->address[0]     = (uint8_t)r->sampler.address[0];
            is->address[1]     = (uint8_t)r->sampler.address[1];
            is->address[2]     = (uint8_t)r->sampler.address[2];
            is->mag_filter     = (uint8_t)r->sampler.mag_filter;
            is->min_filter     = (uint8_t)r->sampler.min_filter;
            is->mip_filter     = (uint8_t)r->sampler.mip_filter;
            is->compare_func   = (uint8_t)r->sampler.compare_func;
            is->max_anisotropy = (uint8_t)r->sampler.max_anisotropy;
            is->border_color   = (uint8_t)r->sampler.border_color;
            is->pixel_coord    = r->sampler.pixel_coord ? 1u : 0u;
            is->reserved       = 0u;
            is->lod_min_half   = r->sampler.lod_min;
            is->lod_max_half   = r->sampler.lod_max;
        }
        b->inline_sampler_count = icnt;
        if (icnt > 0u) {
            b->bindless_samp = true;
        }
    }
    ralloc_free(mem_ctx);
    return st;
}

m2a_status_t
m2a_compile_metallib_fn(struct m2a_compiler_ctx *ctx,
                        const void *data,
                        size_t size,
                        const char *fn_name,
                        const struct m2a_fc_value *fc_values,
                        uint32_t num_fc,
                        struct m2a_shader_bin **out_bin,
                        char *err_buf,
                        size_t err_cap)
{
    return m2a_compile_metallib_fn_linked(ctx, data, size, fn_name, fc_values, num_fc,
                                          NULL, 0u, out_bin, err_buf, err_cap);
}

m2a_status_t
m2a_ir3_compile_clear3d_shaders(struct m2a_compiler_ctx *ctx,
                                struct m2a_shader_bin **out_vs,
                                struct m2a_shader_bin **out_fs,
                                char *err_buf,
                                size_t err_cap)
{
    if (!ctx || !ctx->compiler || !out_vs || !out_fs) {
        set_err(err_buf, err_cap, "invalid clear3d compiler argument");
        return M2A_ERR_INVALID_ARG;
    }
    *out_vs = NULL;
    *out_fs = NULL;

    const struct nir_shader_compiler_options *nir_opts =
        m2a_compiler_get_nir_options(ctx);
    if (!nir_opts) {
        set_err(err_buf, err_cap, "missing nir options for clear3d");
        return M2A_ERR_INVALID_ARG;
    }

    nir_builder vb = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, nir_opts, "m2a_clear3d_vs");
    vb.shader->info.internal = false;
    nir_variable *in_pos = nir_variable_create(vb.shader, nir_var_shader_in,
                                               glsl_vec4_type(), "in_pos");
    in_pos->data.location = VERT_ATTRIB_GENERIC0;
    in_pos->data.driver_location = 0;
    nir_variable *out_pos = nir_variable_create(vb.shader, nir_var_shader_out,
                                                glsl_vec4_type(), "gl_Position");
    out_pos->data.location = VARYING_SLOT_POS;
    out_pos->data.driver_location = 0;
    nir_store_var(&vb, out_pos, nir_load_var(&vb, in_pos), 0xf);
    nir_assign_io_var_locations(vb.shader, nir_var_shader_in,
                                &vb.shader->num_inputs, MESA_SHADER_VERTEX);
    nir_assign_io_var_locations(vb.shader, nir_var_shader_out,
                                &vb.shader->num_outputs, MESA_SHADER_VERTEX);
    nir_shader_gather_info(vb.shader, vb.impl);

    struct m2a_shader_bin *vs_bin = NULL;
    m2a_status_t rc = m2a_ir3_compile_nir(ctx, vb.shader, &vs_bin, err_buf, err_cap);
    ralloc_free(vb.shader);
    if (rc != M2A_OK || !vs_bin) {
        m2a_shader_bin_free(vs_bin);
        return (rc != M2A_OK) ? rc : M2A_ERR_UNSUPPORTED;
    }

    nir_builder fb = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nir_opts, "m2a_clear3d_fs");
    fb.shader->info.internal = false;
    nir_variable *out_col = nir_variable_create(fb.shader, nir_var_shader_out,
                                                glsl_vec4_type(), "out_color");
    out_col->data.location = FRAG_RESULT_DATA0;
    out_col->data.driver_location = 0;
    nir_def *clear_col = nir_load_const_ir3(&fb, 4, 32, nir_imm_int(&fb, 0), .base = 0);
    nir_store_var(&fb, out_col, clear_col, 0xf);
    nir_assign_io_var_locations(fb.shader, nir_var_shader_out,
                                &fb.shader->num_outputs, MESA_SHADER_FRAGMENT);
    nir_shader_gather_info(fb.shader, fb.impl);

    struct m2a_shader_bin *fs_bin = NULL;
    rc = m2a_ir3_compile_nir(ctx, fb.shader, &fs_bin, err_buf, err_cap);
    ralloc_free(fb.shader);
    if (rc != M2A_OK || !fs_bin) {
        m2a_shader_bin_free(vs_bin);
        m2a_shader_bin_free(fs_bin);
        return (rc != M2A_OK) ? rc : M2A_ERR_UNSUPPORTED;
    }

    *out_vs = vs_bin;
    *out_fs = fs_bin;
    return M2A_OK;
}

void
m2a_shader_bin_free(struct m2a_shader_bin *bin)
{
    if (!bin) {
        return;
    }
    free(bin->code);
    free(bin->constant_data);
    free(bin);
}
