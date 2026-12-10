#include "m2a/m2a_compiler.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

#define M2A_DEFAULT_HEAP_TEX_CAP_MASK  0x000fffffu /* 1 Mi slots */
#define M2A_DEFAULT_HEAP_SAMP_CAP_MASK 0x0000ffffu /* 64 Ki slots */
#define M2A_DEFAULT_HEAP_BUF_CAP_MASK  0x000fffffu

static bool
src_is_bindless_ir3(nir_src src)
{
    if (!src.ssa || src.ssa->parent_instr->type != nir_instr_type_intrinsic) {
        return false;
    }
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(src.ssa->parent_instr);
    return intr->intrinsic == nir_intrinsic_bindless_resource_ir3;
}

static nir_def *
build_slot_handle(nir_builder *b,
                  nir_def *raw,
                  unsigned desc_set,
                  uint32_t cap_mask,
                  uint32_t slot_bias)
{
    nir_def *slot = raw;
    if (slot->bit_size == 64) {
        /* ADR-003: gpuResourceID[31:0] holds global_slot_idx; upper 32b is gen_tag. */
        slot = nir_u2u32(b, slot);
    } else if (slot->bit_size != 32) {
        slot = nir_u2u32(b, slot);
    }

    if (cap_mask != 0u && !nir_src_is_const(nir_src_for_ssa(slot))) {
        slot = nir_iand_imm(b, slot, (uint64_t)cap_mask);
    } else if (cap_mask != 0u && desc_set >= M2A_BINDLESS_SET_HEAP_TEX) {
        slot = nir_iand_imm(b, slot, (uint64_t)cap_mask);
    }

    if (slot_bias != 0u) {
        if (nir_src_is_const(nir_src_for_ssa(slot))) {
            slot = nir_imm_int(b, (int)(nir_src_as_uint(nir_src_for_ssa(slot)) + slot_bias));
        } else {
            slot = nir_iadd_imm(b, slot, (uint64_t)slot_bias);
        }
    }

    return nir_bindless_resource_ir3(b, 32, slot, .desc_set = desc_set);
}

static bool
lower_buffer_or_image_intr(nir_builder *b,
                           nir_intrinsic_instr *intr,
                           const struct m2a_lower_a7xx_options *opts)
{
    unsigned buf_src = 0u;
    bool is_buf = false;
    bool is_img = false;

    switch (intr->intrinsic) {
    case nir_intrinsic_load_ubo:
    case nir_intrinsic_load_ssbo:
    case nir_intrinsic_ssbo_atomic:
    case nir_intrinsic_ssbo_atomic_swap:
    case nir_intrinsic_get_ssbo_size:
        buf_src = 0u;
        is_buf = true;
        break;
    case nir_intrinsic_store_ssbo:
        buf_src = 1u;
        is_buf = true;
        break;
    case nir_intrinsic_image_load:
    case nir_intrinsic_image_store:
    case nir_intrinsic_image_size:
    case nir_intrinsic_image_samples:
    case nir_intrinsic_image_atomic:
    case nir_intrinsic_image_atomic_swap:
        is_img = true;
        break;
    default:
        return false;
    }

    b->cursor = nir_before_instr(&intr->instr);
    bool is_fs = (b->shader->info.stage == MESA_SHADER_FRAGMENT);

    if (is_buf) {
        if (src_is_bindless_ir3(intr->src[buf_src])) {
            return false;
        }
        nir_def *orig = intr->src[buf_src].ssa;
        bool is_heap = (orig->bit_size == 64);
        bool is_ubo = (intr->intrinsic == nir_intrinsic_load_ubo);
        uint32_t bias = is_heap
                            ? 0u
                            : (is_ubo ? (is_fs ? M2A_STAGE_BUF_UBO_BASE_FS : M2A_STAGE_BUF_UBO_BASE_VS)
                                      : (is_fs ? M2A_STAGE_BUF_IBO_BASE_FS : M2A_STAGE_BUF_IBO_BASE_VS));
        uint32_t buf_set = is_fs ? M2A_BINDLESS_SET_STAGE_BUF_FS : M2A_BINDLESS_SET_STAGE_BUF;
        nir_def *handle = build_slot_handle(
            b, orig, buf_set,
            is_heap ? opts->heap_buf_cap_mask : 0u, bias);
        nir_src_rewrite(&intr->src[buf_src], handle);
        return true;
    }

    if (is_img) {
        if (src_is_bindless_ir3(intr->src[0])) {
            return false;
        }
        enum glsl_sampler_dim img_dim = nir_intrinsic_image_dim(intr);
        bool img_arr = nir_intrinsic_image_array(intr);
        enum pipe_format img_fmt = nir_intrinsic_format(intr);
        enum gl_access_qualifier img_acc = nir_intrinsic_access(intr);
        nir_alu_type extra_type = nir_type_invalid;
        nir_atomic_op extra_atomic = 0;

        nir_intrinsic_op bindless_op;
        switch (intr->intrinsic) {
        case nir_intrinsic_image_load:
            bindless_op = nir_intrinsic_bindless_image_load;
            extra_type = nir_intrinsic_dest_type(intr);
            break;
        case nir_intrinsic_image_store:
            bindless_op = nir_intrinsic_bindless_image_store;
            extra_type = nir_intrinsic_src_type(intr);
            break;
        case nir_intrinsic_image_size:
            bindless_op = nir_intrinsic_bindless_image_size;
            break;
        case nir_intrinsic_image_samples:
            bindless_op = nir_intrinsic_bindless_image_samples;
            break;
        case nir_intrinsic_image_atomic:
            bindless_op = nir_intrinsic_bindless_image_atomic;
            extra_atomic = nir_intrinsic_atomic_op(intr);
            break;
        case nir_intrinsic_image_atomic_swap:
            bindless_op = nir_intrinsic_bindless_image_atomic_swap;
            extra_atomic = nir_intrinsic_atomic_op(intr);
            break;
        default: return false;
        }
        nir_def *orig = intr->src[0].ssa;
        bool is_heap_img = (orig->bit_size == 64);
        uint32_t img_bias = is_heap_img ? 0u : (is_fs ? M2A_STAGE_BUF_IMG_BASE_FS : M2A_STAGE_BUF_IMG_BASE_VS);
        uint32_t img_set = is_heap_img
                               ? M2A_BINDLESS_SET_HEAP_TEX
                               : (is_fs ? M2A_BINDLESS_SET_STAGE_BUF_FS : M2A_BINDLESS_SET_STAGE_BUF);
        nir_def *handle = build_slot_handle(
            b, orig,
            img_set,
            is_heap_img ? opts->heap_tex_cap_mask : 0u,
            img_bias);
        intr->intrinsic = bindless_op;
        nir_src_rewrite(&intr->src[0], handle);
        nir_intrinsic_set_image_dim(intr, img_dim);
        nir_intrinsic_set_image_array(intr, img_arr);
        nir_intrinsic_set_format(intr, img_fmt);
        nir_intrinsic_set_access(intr, img_acc);
        if (bindless_op == nir_intrinsic_bindless_image_load) {
            nir_intrinsic_set_dest_type(intr, extra_type);
        } else if (bindless_op == nir_intrinsic_bindless_image_store) {
            nir_intrinsic_set_src_type(intr, extra_type);
        } else if (bindless_op == nir_intrinsic_bindless_image_atomic ||
                   bindless_op == nir_intrinsic_bindless_image_atomic_swap) {
            nir_intrinsic_set_atomic_op(intr, extra_atomic);
        }
        return true;
    }

    return false;
}

static bool
tex_needs_sampler(const nir_tex_instr *tex)
{
    switch (tex->op) {
    case nir_texop_txf:
    case nir_texop_txf_ms:
    case nir_texop_txs:
    case nir_texop_query_levels:
    case nir_texop_texture_samples:
    case nir_texop_samples_identical:
        return false;
    default:
        return true;
    }
}

static bool
lower_tex_instr(nir_builder *b,
                nir_tex_instr *tex,
                const struct m2a_lower_a7xx_options *opts)
{
    bool progress = false;
    bool is_fs = (b->shader->info.stage == MESA_SHADER_FRAGMENT);
    b->cursor = nir_before_instr(&tex->instr);

    int tex_src_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
    if (tex_src_idx >= 0) {
        if (!src_is_bindless_ir3(tex->src[tex_src_idx].src)) {
            nir_def *handle = build_slot_handle(b, tex->src[tex_src_idx].src.ssa,
                                                M2A_BINDLESS_SET_HEAP_TEX,
                                                opts->heap_tex_cap_mask, 0u);
            nir_src_rewrite(&tex->src[tex_src_idx].src, handle);
            progress = true;
        }
    } else {
        uint32_t tex_bias = is_fs ? M2A_STAGE_TEX_BASE_FS : M2A_STAGE_TEX_BASE_VS;
        nir_def *tex_idx = nir_imm_int(b, (int)(tex->texture_index + tex_bias));
        nir_def *handle = nir_bindless_resource_ir3(
            b, 32, tex_idx, .desc_set = M2A_BINDLESS_SET_STAGE_TEX);
        nir_tex_instr_add_src(tex, nir_tex_src_texture_handle, handle);
        progress = true;
    }

    int samp_src_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_handle);
    if (samp_src_idx >= 0) {
        if (!src_is_bindless_ir3(tex->src[samp_src_idx].src)) {
            nir_def *handle = build_slot_handle(b, tex->src[samp_src_idx].src.ssa,
                                                M2A_BINDLESS_SET_HEAP_SAMP,
                                                opts->heap_samp_cap_mask, 0u);
            nir_src_rewrite(&tex->src[samp_src_idx].src, handle);
            progress = true;
        }
    } else if (tex_needs_sampler(tex)) {
        uint32_t samp_bias = is_fs ? M2A_STAGE_SAMP_BASE_FS : M2A_STAGE_SAMP_BASE_VS;
        nir_def *samp_idx = nir_imm_int(b, (int)(tex->sampler_index + samp_bias));
        nir_def *handle = nir_bindless_resource_ir3(
            b, 32, samp_idx, .desc_set = M2A_BINDLESS_SET_STAGE_SAMP);
        nir_tex_instr_add_src(tex, nir_tex_src_sampler_handle, handle);
        progress = true;
    }

    return progress;
}

static bool
lower_fb_fetch_load_output(nir_builder *b,
                           nir_intrinsic_instr *intr,
                           const struct m2a_lower_a7xx_options *opts)
{
    if (b->shader->info.stage != MESA_SHADER_FRAGMENT ||
        intr->intrinsic != nir_intrinsic_load_output) {
        return false;
    }

    nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
    if (!sem.fb_fetch_output) {
        return false;
    }

    uint32_t rt_idx = (sem.location >= FRAG_RESULT_DATA0)
                          ? (uint32_t)(sem.location - FRAG_RESULT_DATA0)
                          : 0u;

    b->cursor = nir_before_instr(&intr->instr);

    nir_def *fc_i32 = nir_f2i32(b, nir_load_frag_coord(b));
    nir_def *coord = nir_vec2(b, nir_channel(b, fc_i32, 0),
                              nir_channel(b, fc_i32, 1));
    nir_def *tex_idx = nir_imm_int(b, (int)(rt_idx + opts->fb_read_slot));
    nir_def *handle = nir_bindless_resource_ir3(
        b, 32, tex_idx, .desc_set = opts->fb_read_set);

    /*
     * Lower Metal [[color(n)]] directly without nir_lower_fb_read (which injects
     * VARYING_SLOT_LAYER and a non-bindless handle). For 1x single-sampled
     * passes use 2D txf (lod=0) so we do not enable SAMPLEID on a non-MSAA RP;
     * for MSAA passes (fb_read_samples > 1) use 2D MS txf_ms + sample_id.
     */
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 3);
    tex->is_array = false;
    tex->coord_components = 2;
    nir_alu_type dt = nir_intrinsic_dest_type(intr);
    tex->dest_type = (dt != nir_type_invalid) ? dt : nir_type_float32;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
    if (opts->fb_read_samples > 1u) {
        nir_def *sampid = nir_load_sample_id_no_per_sample(b);
        tex->op = nir_texop_txf_ms;
        tex->sampler_dim = GLSL_SAMPLER_DIM_MS;
        tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_ms_index, sampid);
    } else {
        tex->op = nir_texop_txf;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
    }
    tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, handle);

    nir_def_init(&tex->instr, &tex->def,
                 intr->def.num_components, intr->def.bit_size);
    nir_builder_instr_insert(b, &tex->instr);

    nir_def_rewrite_uses(&intr->def, &tex->def);
    nir_instr_remove(&intr->instr);

    b->shader->info.outputs_read |= BITFIELD64_BIT(FRAG_RESULT_DATA0 + rt_idx);
    b->shader->info.fs.uses_fbfetch_output = true;
    b->shader->info.fs.fbfetch_coherent = true;
    if (opts->out_fbfetch_mrt_mask && rt_idx < 8u) {
        *opts->out_fbfetch_mrt_mask |= (uint8_t)(1u << rt_idx);
    }
    return true;
}

static bool
lower_a7xx_instr(nir_builder *b, nir_instr *instr, void *cb_data)
{
    const struct m2a_lower_a7xx_options *opts = cb_data;
    if (instr->type == nir_instr_type_intrinsic) {
        nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
        if (intr->intrinsic == nir_intrinsic_load_output) {
            return lower_fb_fetch_load_output(b, intr, opts);
        }
        return lower_buffer_or_image_intr(b, intr, opts);
    }
    if (instr->type == nir_instr_type_tex) {
        return lower_tex_instr(b, nir_instr_as_tex(instr), opts);
    }
    return false;
}

bool
m2a_nir_lower_a7xx(struct nir_shader *nir,
                   const struct m2a_lower_a7xx_options *in_opts)
{
    if (!nir) {
        return false;
    }

    struct m2a_lower_a7xx_options opts = {
        .heap_tex_cap_mask  = M2A_DEFAULT_HEAP_TEX_CAP_MASK,
        .heap_samp_cap_mask = M2A_DEFAULT_HEAP_SAMP_CAP_MASK,
        .heap_buf_cap_mask  = M2A_DEFAULT_HEAP_BUF_CAP_MASK,
        .fb_read_set        = M2A_BINDLESS_SET_INTERNAL_FB,
        .fb_read_slot       = 0u,
        .fb_read_samples    = 1u,
        .preserve_fp16      = true,
    };
    if (in_opts) {
        if (in_opts->heap_tex_cap_mask != 0u) {
            opts.heap_tex_cap_mask = in_opts->heap_tex_cap_mask;
        }
        if (in_opts->heap_samp_cap_mask != 0u) {
            opts.heap_samp_cap_mask = in_opts->heap_samp_cap_mask;
        }
        if (in_opts->heap_buf_cap_mask != 0u) {
            opts.heap_buf_cap_mask = in_opts->heap_buf_cap_mask;
        }
        if (in_opts->fb_read_set != 0u) {
            opts.fb_read_set = in_opts->fb_read_set;
        }
        opts.fb_read_slot = in_opts->fb_read_slot;
        if (in_opts->fb_read_samples != 0u) {
            opts.fb_read_samples = in_opts->fb_read_samples;
        }
        opts.preserve_fp16 = true; /* PERFORMANCE.md: never auto-demote float to half */
        opts.out_fbfetch_mrt_mask = in_opts->out_fbfetch_mrt_mask;
    }

    return nir_shader_instructions_pass(nir, lower_a7xx_instr,
                                        nir_metadata_control_flow, &opts);
}
