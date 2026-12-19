#include "m2a/m2a.h"
#include "m2a/m2a_cb_trace.h"
#include "m2a/m2a_compiler.h"
#include "m2a/m2a_transport.h"
#include "hw/adreno/adreno_bindless.h"
#include "hw/adreno/adreno_blit.h"
#include "hw/adreno/adreno_gmem.h"
#include "hw/adreno/adreno_pipeline.h"
#include "hw/adreno/adreno_pm4.h"
#include "hw/adreno/adreno_render.h"
#include "hw/adreno/adreno_texture.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define REPLAY_MAX_ATTACH_PER_RP M2A_CB_TRACE_MAX_MRTS

static uint64_t replay_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static const char *status_name(m2a_status_t st) {
    switch (st) {
    case M2A_OK:              return "OK";
    case M2A_ERR_INVALID_ARG: return "INVALID_ARG";
    case M2A_ERR_NO_MEM:      return "NO_MEM";
    case M2A_ERR_OUT_OF_VA:   return "OUT_OF_VA";
    case M2A_ERR_OVERFLOW:    return "OVERFLOW";
    case M2A_ERR_BAD_HANDLE:  return "BAD_HANDLE";
    case M2A_ERR_BUSY:        return "BUSY";
    case M2A_ERR_TIMEOUT:     return "TIMEOUT";
    case M2A_ERR_IO:          return "IO";
    case M2A_ERR_UNSUPPORTED: return "UNSUPPORTED";
    case M2A_ERR_GPU_FAULT:   return "GPU_FAULT";
    case M2A_ERR_BOUNDS:      return "BOUNDS";
    default:                  return "UNKNOWN";
    }
}

/* Minimal A7xx end; nop stub (4 dwords = 16 bytes, padded to 128 bytes) */
static const uint32_t k_stub_end_isa[4] = {
    0x00000000u, 0x03000000u, /* end */
    0x00000000u, 0x00000000u, /* nop */
};

struct replay_shader_obj {
    struct m2a_bo *bo;
    struct m2a_bo *dp_bo;
    struct m2a_bo *pvt_bo;
    uint32_t       bytes;
    uint32_t       const_off;
};

struct replay_rp_res {
    struct m2a_bo          *color_bos[REPLAY_MAX_ATTACH_PER_RP];
    struct a7xx_tex_layout  color_layouts[REPLAY_MAX_ATTACH_PER_RP];
    struct m2a_bo          *resolve_bos[REPLAY_MAX_ATTACH_PER_RP];
    struct a7xx_tex_layout  resolve_layouts[REPLAY_MAX_ATTACH_PER_RP];
    struct m2a_bo          *ds_bo;
    struct a7xx_tex_layout  ds_layout;
};

struct replay_tex_obj {
    struct m2a_bo          *bo;
    struct a7xx_tex_layout  layout;
    bool                    ready;
};

struct replay_buf_obj {
    struct m2a_bo *bo;
    uint32_t       size;
};

static m2a_status_t alloc_clean_bo(struct m2a_device *dev, uint64_t bytes, uint32_t flags,
                                   const void *init_data, size_t init_bytes,
                                   struct m2a_bo **out_bo) {
    uint64_t sz = (bytes < 4096ULL) ? 4096ULL : ((bytes + 4095ULL) & ~4095ULL);
    m2a_status_t st = m2a_bo_alloc(dev, sz, flags, false, out_bo);
    if (st != M2A_OK) {
        return st;
    }
    void *ptr = m2a_bo_cpu_map(*out_bo);
    if (!ptr) {
        m2a_bo_release(*out_bo);
        *out_bo = NULL;
        return M2A_ERR_IO;
    }
    memset(ptr, 0, (size_t)sz);
    if (init_data && init_bytes > 0u) {
        size_t cp = (init_bytes > (size_t)sz) ? (size_t)sz : init_bytes;
        memcpy(ptr, init_data, cp);
    }
    m2a_bo_sync_cache(*out_bo, 0ULL, sz, M2A_CACHE_CLEAN);
    return M2A_OK;
}

static void populate_vs_desc(const struct m2a_trace_shader *sh,
                             const struct replay_shader_obj *sobj,
                             struct a7xx_vs_desc *vs) {
    memset(vs, 0, sizeof(*vs));
    vs->shader_bo = sobj->bo;
    vs->shader_offset = 0ULL;
    vs->shader_bytes = sobj->bytes;

    if ((sh->flags & M2A_TSF_SLOTS_A7XX) != 0u) {
        vs->full_regs = sh->full_regs ? sh->full_regs : 1u;
        vs->half_regs = sh->half_regs;
        vs->branchstack = sh->branchstack;
        vs->constlen_vec4 = sh->constlen;
        vs->merged_regs = (sh->flags & M2A_TSF_MERGED_REGS) != 0u;
        vs->early_preamble = (sh->flags & M2A_TSF_EARLY_PREAMBLE) != 0u;
        vs->uses_bindless_tex = ((sh->flags & M2A_TSF_BINDLESS_TEX) != 0u) || (sh->num_textures > 0u);
        vs->uses_bindless_samp = ((sh->flags & M2A_TSF_BINDLESS_SAMP) != 0u) ||
                                 (sh->num_samplers > 0u) || (sh->num_textures > 0u);
        vs->uses_bindless_ibo = ((sh->flags & M2A_TSF_BINDLESS_IBO) != 0u) ||
                                ((sh->num_ssbos + sh->num_images) > 0u);
        vs->uses_bindless_ubo = ((sh->flags & M2A_TSF_BINDLESS_UBO) != 0u) || (sh->num_ubos > 0u);
        vs->num_samp = sh->num_samplers;
        vs->vertexid_regid = sh->vertexid_regid;
        vs->instanceid_regid = sh->instanceid_regid;
        vs->num_driver_params = sh->num_driver_params;
        vs->driver_params_dst_vec4 = sh->driver_params_dst_vec4;
        if (sh->consts_ubo_idx >= 0 && sh->constant_data_bytes > 0u) {
            vs->has_consts_ubo = true;
            vs->consts_ubo_slot = (uint32_t)sh->consts_ubo_idx;
            vs->constant_data_offset = sobj->const_off;
            vs->constant_data_size = sh->constant_data_bytes;
        }
        if (sh->driver_params_ubo_idx >= 0 && sh->driver_params_ubo_size > 0u && sobj->dp_bo) {
            vs->has_driver_params_ubo = true;
            vs->driver_params_ubo_slot = (uint32_t)sh->driver_params_ubo_idx;
            vs->driver_params_ubo_size = sh->driver_params_ubo_size;
            vs->driver_params_bo = sobj->dp_bo;
        }
        if (sh->pvtmem_bytes > 0u && sobj->pvt_bo) {
            vs->pvtmem_bytes = sh->pvtmem_bytes;
            vs->pvtmem_per_wave = (sh->flags & M2A_TSF_PVTMEM_PER_WAVE) != 0u;
            vs->pvtmem_bo = sobj->pvt_bo;
            vs->pvtmem_per_fiber = (sh->pvtmem_bytes + 511u) & ~511u;
            vs->pvtmem_per_sp = ((uint32_t)sobj->pvt_bo->logical_size) & ~4095u;
        }

        uint32_t ic = 0u;
        for (uint32_t i = 0u; i < sh->inputs_count && i < M2A_CB_TRACE_MAX_IO &&
                             ic < M2A_A7XX_MAX_VERTEX_ATTRS; i++) {
            if (sh->inputs[i].sysval) {
                continue;
            }
            vs->inputs[ic].location = sh->inputs[i].slot;
            vs->inputs[ic].regid = sh->inputs[i].regid;
            vs->inputs[ic].compmask = sh->inputs[i].compmask ? sh->inputs[i].compmask : 0xfu;
            ic++;
        }
        vs->input_count = ic;

        uint32_t oc = 0u;
        for (uint32_t i = 0u; i < sh->outputs_count && i < M2A_CB_TRACE_MAX_IO &&
                             oc < M2A_A7XX_MAX_VARYINGS; i++) {
            vs->outputs[oc].slot = sh->outputs[i].slot;
            vs->outputs[oc].regid = sh->outputs[i].regid;
            vs->outputs[oc].compmask = sh->outputs[i].compmask ? sh->outputs[i].compmask : 0xfu;
            oc++;
        }
        vs->output_count = oc;

        uint32_t im = sh->imm_dwords > M2A_A7XX_MAX_IMMEDIATES
                          ? M2A_A7XX_MAX_IMMEDIATES
                          : sh->imm_dwords;
        vs->immediate_dwords = im;
        vs->immediates_dst_vec4 = sh->imm_dst_vec4;
        if (im > 0u) {
            memcpy(vs->immediates, sh->immediates, (size_t)im * sizeof(uint32_t));
        }
        return;
    }

    struct m2a_shader_bin sb;
    memset(&sb, 0, sizeof(sb));
    sb.stage = M2A_SHADER_STAGE_VERTEX;
    sb.full_regs = sh->full_regs ? sh->full_regs : 2u;
    sb.half_regs = sh->half_regs;
    sb.branchstack = sh->branchstack;
    sb.constlen = sh->constlen;
    sb.early_preamble = (sh->flags & M2A_TSF_EARLY_PREAMBLE) != 0u;
    sb.writes_pos = (sh->flags & M2A_TSF_WRITES_POS) != 0u;
    sb.pvtmem_per_wave = (sh->flags & M2A_TSF_PVTMEM_PER_WAVE) != 0u;
    sb.bindless_tex = (sh->flags & M2A_TSF_BINDLESS_TEX) != 0u;
    sb.bindless_samp = (sh->flags & M2A_TSF_BINDLESS_SAMP) != 0u;
    sb.bindless_ibo = (sh->flags & M2A_TSF_BINDLESS_IBO) != 0u;
    sb.bindless_ubo = (sh->flags & M2A_TSF_BINDLESS_UBO) != 0u;
    sb.consts_ubo_idx = (sh->consts_ubo_idx >= 0 && sh->constant_data_bytes > 0u) ? sh->consts_ubo_idx : -1;
    sb.constant_data_offset = sobj->const_off;
    sb.constant_data_size = sh->constant_data_bytes;
    sb.driver_params_ubo_idx = (sh->driver_params_ubo_idx >= 0 && sh->driver_params_ubo_size > 0u) ? sh->driver_params_ubo_idx : -1;
    sb.driver_params_ubo_size = sh->driver_params_ubo_size;
    sb.num_driver_params = sh->num_driver_params;
    sb.driver_params_dst_vec4 = sh->driver_params_dst_vec4;
    sb.immediates_dst_vec4 = sh->imm_dst_vec4;
    sb.immediate_dwords = sh->imm_dwords > M2A_MAX_IMMEDIATES ? M2A_MAX_IMMEDIATES : sh->imm_dwords;
    if (sb.immediate_dwords > 0u) {
        memcpy(sb.immediates, sh->immediates, (size_t)sb.immediate_dwords * sizeof(uint32_t));
    }
    sb.num_ubos = sh->num_ubos;
    sb.num_ssbos = sh->num_ssbos;
    sb.num_images = sh->num_images;
    sb.num_textures = sh->num_textures;
    sb.num_samplers = sh->num_samplers;
    sb.inputs_count = sh->inputs_count > M2A_MAX_SHADER_IO ? M2A_MAX_SHADER_IO : sh->inputs_count;
    for (uint32_t i = 0u; i < sb.inputs_count; i++) {
        sb.inputs[i].slot = sh->inputs[i].slot;
        sb.inputs[i].regid = sh->inputs[i].regid;
        sb.inputs[i].inloc = sh->inputs[i].inloc;
        sb.inputs[i].compmask = sh->inputs[i].compmask;
        sb.inputs[i].half = sh->inputs[i].half;
        sb.inputs[i].flat = sh->inputs[i].flat;
        sb.inputs[i].sysval = sh->inputs[i].sysval;
        sb.inputs[i].bary = sh->inputs[i].bary;
    }
    sb.outputs_count = sh->outputs_count > M2A_MAX_SHADER_IO ? M2A_MAX_SHADER_IO : sh->outputs_count;
    for (uint32_t i = 0u; i < sb.outputs_count; i++) {
        sb.outputs[i].slot = sh->outputs[i].slot;
        sb.outputs[i].regid = sh->outputs[i].regid;
        sb.outputs[i].inloc = sh->outputs[i].inloc;
        sb.outputs[i].compmask = sh->outputs[i].compmask;
        sb.outputs[i].half = sh->outputs[i].half;
        sb.outputs[i].flat = sh->outputs[i].flat;
        sb.outputs[i].sysval = sh->outputs[i].sysval;
        sb.outputs[i].bary = sh->outputs[i].bary;
    }
    vs->merged_regs = true;
    a7xx_vs_desc_apply_shader_bin(vs, &sb);
    if (vs->has_driver_params_ubo && sobj->dp_bo) {
        vs->driver_params_bo = sobj->dp_bo;
    }
    if (sh->pvtmem_bytes > 0u && sobj->pvt_bo) {
        vs->pvtmem_bytes = sh->pvtmem_bytes;
        vs->pvtmem_per_wave = sb.pvtmem_per_wave;
        vs->pvtmem_bo = sobj->pvt_bo;
        vs->pvtmem_per_fiber = (sh->pvtmem_bytes + 511u) & ~511u;
        vs->pvtmem_per_sp = ((uint32_t)sobj->pvt_bo->logical_size) & ~4095u;
    }
}

static void populate_fs_desc(const struct m2a_trace_shader *sh,
                             const struct replay_shader_obj *sobj,
                             struct a7xx_fs_desc *fs) {
    memset(fs, 0, sizeof(*fs));
    fs->shader_bo = sobj->bo;
    fs->shader_offset = 0ULL;
    fs->shader_bytes = sobj->bytes;

    if ((sh->flags & M2A_TSF_SLOTS_A7XX) != 0u) {
        fs->full_regs = sh->full_regs ? sh->full_regs : 1u;
        fs->half_regs = sh->half_regs;
        fs->branchstack = sh->branchstack;
        fs->constlen_vec4 = sh->constlen;
        fs->merged_regs = (sh->flags & M2A_TSF_MERGED_REGS) != 0u;
        fs->double_threadsize = (sh->flags & M2A_TSF_DOUBLE_THREADSIZE) != 0u;
        fs->early_preamble = (sh->flags & M2A_TSF_EARLY_PREAMBLE) != 0u;
        fs->prefetch_end_of_quad = (sh->flags & M2A_TSF_PREFETCH_EOQ) != 0u;
        fs->need_full_quad = (sh->flags & M2A_TSF_NEED_FULL_QUAD) != 0u;
        fs->need_pixlod = (sh->flags & M2A_TSF_NEED_PIXLOD) != 0u;
        fs->uses_bindless_tex = ((sh->flags & M2A_TSF_BINDLESS_TEX) != 0u) || (sh->num_textures > 0u);
        fs->uses_bindless_samp = ((sh->flags & M2A_TSF_BINDLESS_SAMP) != 0u) ||
                                 (sh->num_samplers > 0u) || (sh->num_textures > 0u);
        fs->uses_bindless_ibo = ((sh->flags & M2A_TSF_BINDLESS_IBO) != 0u) ||
                                ((sh->num_ssbos + sh->num_images) > 0u);
        fs->uses_bindless_ubo = ((sh->flags & M2A_TSF_BINDLESS_UBO) != 0u) || (sh->num_ubos > 0u);
        fs->num_samp = sh->num_samplers;
        fs->total_in = sh->total_in;
        if (sh->consts_ubo_idx >= 0 && sh->constant_data_bytes > 0u) {
            fs->has_consts_ubo = true;
            fs->consts_ubo_slot = (uint32_t)sh->consts_ubo_idx;
            fs->constant_data_offset = sobj->const_off;
            fs->constant_data_size = sh->constant_data_bytes;
        }
        fs->num_driver_params = sh->num_driver_params;
        fs->driver_params_dst_vec4 = sh->driver_params_dst_vec4;
        if (sh->driver_params_ubo_idx >= 0 && sh->driver_params_ubo_size > 0u && sobj->dp_bo) {
            fs->has_driver_params_ubo = true;
            fs->driver_params_ubo_slot = (uint32_t)sh->driver_params_ubo_idx;
            fs->driver_params_ubo_size = sh->driver_params_ubo_size;
            fs->driver_params_bo = sobj->dp_bo;
        }
        if (sh->pvtmem_bytes > 0u && sobj->pvt_bo) {
            fs->pvtmem_bytes = sh->pvtmem_bytes;
            fs->pvtmem_per_wave = (sh->flags & M2A_TSF_PVTMEM_PER_WAVE) != 0u;
            fs->pvtmem_bo = sobj->pvt_bo;
            fs->pvtmem_per_fiber = (sh->pvtmem_bytes + 511u) & ~511u;
            fs->pvtmem_per_sp = ((uint32_t)sobj->pvt_bo->logical_size) & ~4095u;
        }
        for (uint32_t i = 0u; i < 7u; i++) {
            fs->ij_regid[i] = sh->ij_regid[i];
        }
        fs->coord_regid = sh->coord_regid;
        fs->zwcoord_regid = sh->zwcoord_regid;
        fs->face_regid = sh->face_regid;
        fs->samp_id_regid = sh->samp_id_regid;
        fs->smask_in_regid = sh->smask_in_regid;
        fs->fragcoord_compmask = sh->fragcoord_compmask;
        fs->frag_face = (sh->flags & M2A_TSF_FRAG_FACE) != 0u;
        fs->uses_fb_fetch = (sh->flags & M2A_TSF_USES_FBFETCH) != 0u;
        fs->uses_bindless_tex |= fs->uses_fb_fetch;
        fs->writes_pos = (sh->flags & M2A_TSF_WRITES_POS) != 0u;
        fs->writes_smask = (sh->flags & M2A_TSF_WRITES_SMASK) != 0u;
        fs->mrt_half_mask = sh->mrt_half_mask;
        fs->posz_regid = sh->posz_regid;

        uint32_t pc = sh->prefetch_count > 4u ? 4u : sh->prefetch_count;
        fs->prefetch_count = pc;
        for (uint32_t i = 0u; i < pc; i++) {
            fs->prefetches[i].src = sh->prefetches[i].src;
            fs->prefetches[i].samp_id = sh->prefetches[i].samp_id;
            fs->prefetches[i].tex_id = sh->prefetches[i].tex_id;
            fs->prefetches[i].samp_bindless_id = sh->prefetches[i].samp_bindless_id;
            fs->prefetches[i].tex_bindless_id = sh->prefetches[i].tex_bindless_id;
            fs->prefetches[i].dst = sh->prefetches[i].dst;
            fs->prefetches[i].wrmask = sh->prefetches[i].wrmask;
            fs->prefetches[i].half_precision = (sh->prefetches[i].half_precision != 0u);
            fs->prefetches[i].bindless = (sh->prefetches[i].bindless != 0u);
        }

        uint32_t ic = 0u;
        for (uint32_t i = 0u; i < sh->inputs_count && i < M2A_CB_TRACE_MAX_IO &&
                             ic < M2A_A7XX_MAX_VARYINGS; i++) {
            if (sh->inputs[i].sysval || sh->inputs[i].compmask == 0u ||
                (!sh->inputs[i].bary && sh->inputs[i].regid == M2A_A7XX_REG_INVALID)) {
                continue;
            }
            fs->inputs[ic].slot = sh->inputs[i].slot;
            fs->inputs[ic].inloc = sh->inputs[i].inloc;
            fs->inputs[ic].compmask = sh->inputs[i].compmask;
            fs->inputs[ic].regid = sh->inputs[i].regid;
            fs->inputs[ic].flat = (sh->inputs[i].flat != 0u);
            ic++;
        }
        fs->input_count = ic;

        for (uint32_t m = 0u; m < M2A_A7XX_MAX_MRTS; m++) {
            fs->mrt_regid[m] = M2A_A7XX_REG_INVALID;
        }
        for (uint32_t i = 0u; i < sh->outputs_count && i < M2A_CB_TRACE_MAX_IO; i++) {
            uint8_t slot = sh->outputs[i].slot;
            if (slot < M2A_A7XX_MAX_MRTS) {
                fs->mrt_regid[slot] = sh->outputs[i].regid;
                uint32_t alias_mask = sh->outputs[i].bary;
                if (alias_mask == 0u && sh->outputs[i].regid == M2A_A7XX_REG_INVALID) {
                    alias_mask = sh->outputs[i].compmask;
                }
                if (alias_mask != 0u) {
                    fs->aliased_components |= ((alias_mask & 0xfu) << (slot * 4u));
                }
            }
        }

        uint32_t im = sh->imm_dwords > M2A_A7XX_MAX_IMMEDIATES
                          ? M2A_A7XX_MAX_IMMEDIATES
                          : sh->imm_dwords;
        fs->immediate_dwords = im;
        fs->immediates_dst_vec4 = sh->imm_dst_vec4;
        if (im > 0u) {
            memcpy(fs->immediates, sh->immediates, (size_t)im * sizeof(uint32_t));
        }
        return;
    }

    struct m2a_shader_bin sb;
    memset(&sb, 0, sizeof(sb));
    sb.stage = M2A_SHADER_STAGE_FRAGMENT;
    sb.full_regs = sh->full_regs ? sh->full_regs : 2u;
    sb.half_regs = sh->half_regs;
    sb.branchstack = sh->branchstack;
    sb.constlen = sh->constlen;
    sb.early_preamble = (sh->flags & M2A_TSF_EARLY_PREAMBLE) != 0u;
    sb.uses_fbfetch = (sh->flags & M2A_TSF_USES_FBFETCH) != 0u;
    sb.writes_pos = (sh->flags & M2A_TSF_WRITES_POS) != 0u;
    sb.writes_smask = (sh->flags & M2A_TSF_WRITES_SMASK) != 0u;
    sb.frag_face = (sh->flags & M2A_TSF_FRAG_FACE) != 0u;
    sb.need_full_quad = (sh->flags & M2A_TSF_NEED_FULL_QUAD) != 0u;
    sb.need_pixlod = (sh->flags & M2A_TSF_NEED_PIXLOD) != 0u;
    sb.prefetch_end_of_quad = (sh->flags & M2A_TSF_PREFETCH_EOQ) != 0u;
    sb.double_threadsize = (sh->flags & M2A_TSF_DOUBLE_THREADSIZE) != 0u;
    sb.force_linear_dispatch = (sh->flags & M2A_TSF_FORCE_LINEAR_DISPATCH) != 0u;
    sb.pvtmem_per_wave = (sh->flags & M2A_TSF_PVTMEM_PER_WAVE) != 0u;
    sb.bindless_tex = (sh->flags & M2A_TSF_BINDLESS_TEX) != 0u;
    sb.bindless_samp = (sh->flags & M2A_TSF_BINDLESS_SAMP) != 0u;
    sb.bindless_ibo = (sh->flags & M2A_TSF_BINDLESS_IBO) != 0u;
    sb.bindless_ubo = (sh->flags & M2A_TSF_BINDLESS_UBO) != 0u;
    sb.consts_ubo_idx = (sh->consts_ubo_idx >= 0 && sh->constant_data_bytes > 0u) ? sh->consts_ubo_idx : -1;
    sb.constant_data_offset = sobj->const_off;
    sb.constant_data_size = sh->constant_data_bytes;
    sb.driver_params_ubo_idx = (sh->driver_params_ubo_idx >= 0 && sh->driver_params_ubo_size > 0u) ? sh->driver_params_ubo_idx : -1;
    sb.driver_params_ubo_size = sh->driver_params_ubo_size;
    sb.num_driver_params = sh->num_driver_params;
    sb.driver_params_dst_vec4 = sh->driver_params_dst_vec4;
    sb.immediates_dst_vec4 = sh->imm_dst_vec4;
    sb.immediate_dwords = sh->imm_dwords > M2A_MAX_IMMEDIATES ? M2A_MAX_IMMEDIATES : sh->imm_dwords;
    if (sb.immediate_dwords > 0u) {
        memcpy(sb.immediates, sh->immediates, (size_t)sb.immediate_dwords * sizeof(uint32_t));
    }
    sb.fragcoord_compmask = sh->fragcoord_compmask;
    sb.num_ubos = sh->num_ubos;
    sb.num_ssbos = sh->num_ssbos;
    sb.num_images = sh->num_images;
    sb.num_textures = sh->num_textures;
    sb.num_samplers = sh->num_samplers;
    sb.prefetch_count = sh->prefetch_count > M2A_MAX_SAMPLER_PREFETCH
                            ? M2A_MAX_SAMPLER_PREFETCH
                            : sh->prefetch_count;
    for (uint32_t i = 0u; i < sb.prefetch_count; i++) {
        sb.prefetches[i].src = sh->prefetches[i].src;
        sb.prefetches[i].samp_id = sh->prefetches[i].samp_id;
        sb.prefetches[i].tex_id = sh->prefetches[i].tex_id;
        sb.prefetches[i].dst = sh->prefetches[i].dst;
        sb.prefetches[i].samp_bindless_id = sh->prefetches[i].samp_bindless_id;
        sb.prefetches[i].tex_bindless_id = sh->prefetches[i].tex_bindless_id;
        sb.prefetches[i].wrmask = sh->prefetches[i].wrmask;
        sb.prefetches[i].half_precision = sh->prefetches[i].half_precision;
        sb.prefetches[i].bindless = sh->prefetches[i].bindless;
    }
    sb.inputs_count = sh->inputs_count > M2A_MAX_SHADER_IO ? M2A_MAX_SHADER_IO : sh->inputs_count;
    for (uint32_t i = 0u; i < sb.inputs_count; i++) {
        sb.inputs[i].slot = sh->inputs[i].slot;
        sb.inputs[i].regid = sh->inputs[i].regid;
        sb.inputs[i].inloc = sh->inputs[i].inloc;
        sb.inputs[i].compmask = sh->inputs[i].compmask;
        sb.inputs[i].half = sh->inputs[i].half;
        sb.inputs[i].flat = sh->inputs[i].flat;
        sb.inputs[i].sysval = sh->inputs[i].sysval;
        sb.inputs[i].bary = sh->inputs[i].bary;
    }
    sb.outputs_count = sh->outputs_count > M2A_MAX_SHADER_IO ? M2A_MAX_SHADER_IO : sh->outputs_count;
    for (uint32_t i = 0u; i < sb.outputs_count; i++) {
        sb.outputs[i].slot = sh->outputs[i].slot;
        sb.outputs[i].regid = sh->outputs[i].regid;
        sb.outputs[i].inloc = sh->outputs[i].inloc;
        sb.outputs[i].compmask = sh->outputs[i].compmask;
        sb.outputs[i].half = sh->outputs[i].half;
        sb.outputs[i].flat = sh->outputs[i].flat;
        sb.outputs[i].sysval = sh->outputs[i].sysval;
        sb.outputs[i].bary = sh->outputs[i].bary;
    }
    fs->merged_regs = true;
    a7xx_fs_desc_apply_shader_bin(fs, &sb, NULL);
    if (fs->has_driver_params_ubo && sobj->dp_bo) {
        fs->driver_params_bo = sobj->dp_bo;
    }
    if (sh->pvtmem_bytes > 0u && sobj->pvt_bo) {
        fs->pvtmem_bytes = sh->pvtmem_bytes;
        fs->pvtmem_per_wave = sb.pvtmem_per_wave;
        fs->pvtmem_bo = sobj->pvt_bo;
        fs->pvtmem_per_fiber = (sh->pvtmem_bytes + 511u) & ~511u;
        fs->pvtmem_per_sp = ((uint32_t)sobj->pvt_bo->logical_size) & ~4095u;
    }
}

static m2a_status_t compute_rt0_crc32(struct m2a_device *dev, struct m2a_queue *q,
                                      const struct replay_rp_res *last_rp,
                                      uint32_t width, uint32_t height,
                                      enum a7xx_pixel_format fmt,
                                      uint32_t *out_crc, uint32_t *out_bytes) {
    if (!last_rp || !last_rp->color_bos[0]) {
        return M2A_ERR_INVALID_ARG;
    }
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info(fmt);
    uint32_t cpp = (fi && fi->cpp) ? fi->cpp : 4u;
    uint32_t row_bytes = width * cpp;
    uint32_t pitch = (row_bytes + 63u) & ~63u;
    uint64_t total_bytes = (uint64_t)pitch * (uint64_t)height;

    struct m2a_bo *dst_bo = NULL;
    m2a_status_t st = alloc_clean_bo(dev, total_bytes,
                                     M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                     NULL, 0u, &dst_bo);
    if (st != M2A_OK) {
        return st;
    }

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(q, &cb);
    if (st != M2A_OK) {
        m2a_bo_release(dst_bo);
        return st;
    }

    struct m2a_blit_op bop;
    memset(&bop, 0, sizeof(bop));
    bop.kind = A7XX_BLIT_COPY_TEX_TO_BUF;
    bop.chip = m2a_device_chip_info(dev);
    bop.src_bo = last_rp->color_bos[0];
    bop.src_layout = &last_rp->color_layouts[0];
    bop.src_format = fmt;
    bop.dst_bo = dst_bo;
    bop.dst_format = fmt;
    bop.dst_pitch = pitch;
    bop.width = width;
    bop.height = height;
    bop.flush_after = true;
    a7xx_hw_emit_blit(cb, &bop);
    a7xx_cb_ensure_end_flush(cb);

    uint64_t ep = 0ULL;
    st = m2a_cmdbuf_commit(cb, &ep);
    if (st == M2A_OK) {
        st = m2a_cmdbuf_wait_completed(cb, 5000000000ULL);
    }
    m2a_cmdbuf_release(cb);
    if (st != M2A_OK) {
        m2a_bo_release(dst_bo);
        return st;
    }

    m2a_bo_sync_cache(dst_bo, 0ULL, total_bytes, M2A_CACHE_INVALIDATE);
    const uint8_t *src = (const uint8_t *)m2a_bo_cpu_map(dst_bo);
    uint32_t packed_bytes = row_bytes * height;
    uint8_t *packed = (uint8_t *)malloc(packed_bytes);
    if (!src || !packed) {
        free(packed);
        m2a_bo_release(dst_bo);
        return M2A_ERR_NO_MEM;
    }
    for (uint32_t y = 0u; y < height; y++) {
        memcpy(packed + (size_t)y * row_bytes, src + (size_t)y * pitch, row_bytes);
    }
    *out_crc = m2a_trace_crc32(packed, packed_bytes);
    *out_bytes = packed_bytes;
    free(packed);
    m2a_bo_release(dst_bo);
    return M2A_OK;
}

static int run_overhead_benchmark(void) {
    const uint64_t iters = 50000000ULL;
    volatile uint64_t sink = 0ULL;

    uint64_t t0 = replay_now_ns();
    for (uint64_t i = 0ULL; i < iters; i++) {
        sink += (i & 1ULL);
    }
    uint64_t t1 = replay_now_ns();

    uint64_t t2 = replay_now_ns();
    for (uint64_t i = 0ULL; i < iters; i++) {
        if (M2A_TRACE_ENABLED()) {
            sink += 100ULL;
        }
        sink += (i & 1ULL);
    }
    uint64_t t3 = replay_now_ns();

    double base_ns = (double)(t1 - t0) / (double)iters;
    double chk_ns = (double)(t3 - t2) / (double)iters;
    double delta_ns = chk_ns - base_ns;
    printf("BENCHMARK_OVERHEAD iters=%" PRIu64 " baseline_ns=%.3f check_ns=%.3f delta_ns=%.3f sink=%" PRIu64 "\n",
           iters, base_ns, chk_ns, delta_ns, (uint64_t)sink);
    return 0;
}

static void print_usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s [--trace] <file.m2at> [--crc] [--verbose] [--dump-pm4] [--device /dev/kgsl-3d0]\n"
            "       %s --benchmark-overhead\n",
            argv0, argv0);
}

struct dump_vma_entry {
    uint64_t iova;
    uint64_t bytes;
    void    *cpu_ptr;
};

struct dump_tr_wrapper {
    const struct m2a_transport_ops *real_ops;
    void                           *real_ctx;
    struct m2a_transport_ops        ops;
    struct dump_vma_entry           entries[4096];
    uint32_t                        entry_count;
    uint32_t                        submit_seq;
};

static struct dump_tr_wrapper *g_dump_wrap = NULL;

static const void *dump_lookup_iova(const struct dump_tr_wrapper *w, uint64_t iova, uint64_t bytes) {
    for (uint32_t i = w->entry_count; i > 0u; i--) {
        const struct dump_vma_entry *e = &w->entries[i - 1u];
        if (e->cpu_ptr && iova >= e->iova && iova + bytes <= e->iova + e->bytes) {
            return (const uint8_t *)e->cpu_ptr + (iova - e->iova);
        }
    }
    return NULL;
}

static void dump_ib_packets(const struct dump_tr_wrapper *w, uint64_t iova, uint32_t dwords,
                            uint32_t submit_id, uint32_t ib_idx, uint32_t depth) {
    const uint32_t *words = (const uint32_t *)dump_lookup_iova(w, iova, (uint64_t)dwords * 4ULL);
    printf("  [SUB#%u IB%s#%u] iova=0x%" PRIx64 " dw=%u (%u B)\n",
           submit_id, depth ? "2" : "", ib_idx, iova, dwords, dwords * 4u);
    if (!words) {
        printf("    <unmapped/no cpu_ptr>\n");
        return;
    }
    uint32_t pos = 0u;
    while (pos < dwords) {
        uint32_t hdr = words[pos];
        uint32_t type = hdr & 0xf0000000u;
        if (type == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t cnt = hdr & 0x7fu;
            uint32_t reg = (hdr >> 8) & 0x3ffffu;
            printf("    %s%04u: T4 reg=0x%04x cnt=%u :", depth ? "  " : "", pos, reg, cnt);
            for (uint32_t i = 0u; i < cnt && pos + 1u + i < dwords; i++) {
                printf(" 0x%08x", words[pos + 1u + i]);
            }
            printf("\n");
            pos += 1u + cnt;
        } else if (type == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t cnt = hdr & 0x3fffu;
            uint32_t op = (hdr >> 16) & 0x7fu;
            printf("    %s%04u: T7 op=0x%02x cnt=%u :", depth ? "  " : "", pos, op, cnt);
            uint32_t show = cnt > 8u ? 8u : cnt;
            for (uint32_t i = 0u; i < show && pos + 1u + i < dwords; i++) {
                printf(" 0x%08x", words[pos + 1u + i]);
            }
            if (cnt > show) printf(" ...");
            printf("\n");
            if (op == M2A_CP_INDIRECT_BUFFER && cnt == 3u && pos + 4u <= dwords && depth < 2u) {
                uint64_t sub_va = ((uint64_t)words[pos + 2u] << 32) | words[pos + 1u];
                uint32_t sub_dw = words[pos + 3u];
                dump_ib_packets(w, sub_va, sub_dw, submit_id, ib_idx, depth + 1u);
            }
            pos += 1u + cnt;
        } else {
            printf("    %s%04u: RAW 0x%08x\n", depth ? "  " : "", pos, hdr);
            pos++;
        }
    }
}

static m2a_status_t dump_bo_vma_map(void *ctx, struct m2a_bo *bo, uint64_t bo_off,
                                    uint64_t iova, uint64_t map_bytes, uint32_t prot_flags) {
    struct dump_tr_wrapper *w = g_dump_wrap;
    m2a_status_t st = w->real_ops->bo_vma_map(ctx, bo, bo_off, iova, map_bytes, prot_flags);
    if (st == M2A_OK && w->entry_count < 4096u) {
        void *cp = w->real_ops->bo_cpu_map ? w->real_ops->bo_cpu_map(ctx, bo) : NULL;
        w->entries[w->entry_count].iova = iova;
        w->entries[w->entry_count].bytes = map_bytes;
        w->entries[w->entry_count].cpu_ptr = cp ? (uint8_t *)cp + bo_off : NULL;
        w->entry_count++;
    }
    return st;
}

static m2a_status_t dump_submit(void *ctx, uint64_t qid,
                                const struct m2a_ib *ibs, uint32_t ib_count,
                                const struct m2a_sync_point *waits, uint32_t wait_count,
                                const struct m2a_sync_point *signals, uint32_t signal_count,
                                uint64_t *out_fence) {
    struct dump_tr_wrapper *w = g_dump_wrap;
    uint32_t sid = w->submit_seq++;
    printf("=== PM4_DUMP SUBMIT#%u ib_count=%u ===\n", sid, ib_count);
    for (uint32_t i = 0u; i < ib_count; i++) {
        dump_ib_packets(w, ibs[i].iova, ibs[i].dwords, sid, i, 0u);
    }
    return w->real_ops->submit(ctx, qid, ibs, ib_count, waits, wait_count,
                               signals, signal_count, out_fence);
}

int main(int argc, char **argv) {
    const char *trace_path = NULL;
    const char *device_path = "/dev/kgsl-3d0";
    bool want_crc = false;
    bool verbose = false;
    bool bench = false;
    bool dump_pm4 = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--crc") == 0) {
            want_crc = true;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--dump-pm4") == 0) {
            dump_pm4 = true;
        } else if (strcmp(argv[i], "--benchmark-overhead") == 0) {
            bench = true;
        } else if (strcmp(argv[i], "--device") == 0 && (i + 1) < argc) {
            device_path = argv[++i];
        } else if (strcmp(argv[i], "--trace") == 0 && (i + 1) < argc) {
            trace_path = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (argv[i][0] != '-' && !trace_path) {
            trace_path = argv[i];
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }

    if (bench) {
        return run_overhead_benchmark();
    }
    if (!trace_path) {
        print_usage(argv[0]);
        return 2;
    }

    struct m2a_trace_loaded tr;
    m2a_status_t st = m2a_trace_load_file(trace_path, &tr);
    if (st != M2A_OK) {
        fprintf(stderr, "m2a_cb_replay: failed to load %s: %d (%s)\n",
                trace_path, (int)st, status_name(st));
        return 1;
    }

    printf("TRACE proc=%.32s cb_seq=%u shaders=%u rps=%u ops=%u bufs=%u texs=%u samps=%u bytes=%" PRIu64 "\n",
           tr.hdr->proc_name, tr.hdr->cb_seq, tr.hdr->shader_count, tr.hdr->rp_count,
           tr.hdr->op_count, tr.hdr->buffer_count, tr.hdr->texture_count,
           tr.hdr->sampler_count, tr.hdr->total_bytes);

    const struct m2a_transport_ops *tr_ops = NULL;
    void *tr_ctx = NULL;
#ifdef M2A_REPLAY_KGSL
    struct m2a_android_kgsl_config kcfg;
    memset(&kcfg, 0, sizeof(kcfg));
    kcfg.device_path = device_path;
    kcfg.enable_profiling = true;
    st = m2a_android_kgsl_create(&kcfg, &tr_ops, &tr_ctx);
    if (st != M2A_OK) {
        fprintf(stderr, "m2a_android_kgsl_create(%s) failed: %d (%s)\n",
                device_path, (int)st, status_name(st));
        m2a_trace_unload(&tr);
        return 1;
    }
#else
    (void)device_path;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.va_bits = 36u;
    fcfg.client_iova = true;
    fcfg.io_coherent = false;
    fcfg.post_submit_note = true;
    fcfg.strict_cache_sync = true;
    st = m2a_fake_a750_create(&fcfg, &tr_ops, &tr_ctx);
    if (st != M2A_OK) {
        fprintf(stderr, "m2a_fake_a750_create failed: %d (%s)\n", (int)st, status_name(st));
        m2a_trace_unload(&tr);
        return 1;
    }
#endif

    struct dump_tr_wrapper *dump_wrap = NULL;
    if (dump_pm4) {
        dump_wrap = (struct dump_tr_wrapper *)calloc(1u, sizeof(*dump_wrap));
        if (dump_wrap) {
            dump_wrap->real_ops = tr_ops;
            dump_wrap->real_ctx = tr_ctx;
            dump_wrap->ops = *tr_ops;
            dump_wrap->ops.bo_vma_map = dump_bo_vma_map;
            dump_wrap->ops.submit = dump_submit;
            g_dump_wrap = dump_wrap;
            tr_ops = &dump_wrap->ops;
        }
    }

    struct m2a_device_config dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    struct m2a_device *dev = NULL;
    st = m2a_device_create(tr_ops, tr_ctx, &dcfg, &dev);
    if (st != M2A_OK) {
        fprintf(stderr, "m2a_device_create failed: %d (%s)\n", (int)st, status_name(st));
#ifdef M2A_REPLAY_KGSL
        m2a_android_kgsl_destroy(tr_ctx);
#else
        m2a_fake_a750_destroy(tr_ctx);
#endif
        m2a_trace_unload(&tr);
        return 1;
    }

    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
#ifdef M2A_REPLAY_KGSL
    printf("KGSL_DEVICE chip_id=0x%08x gpu_id=%u gen=%d gmem=%u bytes hbb=%u ubwc=v%u prot=%d\n",
           chip->chip_id, chip->gpu_id, (int)chip->gen, chip->gmem_bytes,
           chip->highest_bank_bit, chip->ubwc_version,
           chip->kernel_protected_regs ? 1 : 0);
#endif
    struct m2a_queue *q = NULL;
    if (m2a_queue_create(dev, 0u, &q) != M2A_OK) {
        fprintf(stderr, "m2a_queue_create failed\n");
        m2a_device_destroy(dev);
#ifdef M2A_REPLAY_KGSL
        m2a_android_kgsl_destroy(tr_ctx);
#else
        m2a_fake_a750_destroy(tr_ctx);
#endif
        m2a_trace_unload(&tr);
        return 1;
    }

    struct m2a_desc_heap *tex_heap = NULL;
    struct m2a_desc_heap *samp_heap = NULL;
    struct m2a_desc_heap_config tcfg = { .kind = M2A_DESC_HEAP_TEXTURE, .max_slots = 128u, .chunk_slots = 64u };
    struct m2a_desc_heap_config scfg = { .kind = M2A_DESC_HEAP_SAMPLER, .max_slots = 64u, .chunk_slots = 32u };
    (void)m2a_desc_heap_create(dev, &tcfg, &tex_heap);
    (void)m2a_desc_heap_create(dev, &scfg, &samp_heap);

    struct replay_shader_obj *shaders = tr.hdr->shader_count
        ? (struct replay_shader_obj *)calloc(tr.hdr->shader_count, sizeof(*shaders))
        : NULL;
    struct replay_buf_obj *bufs = tr.hdr->buffer_count
        ? (struct replay_buf_obj *)calloc(tr.hdr->buffer_count, sizeof(*bufs))
        : NULL;
    struct replay_tex_obj *texs = tr.hdr->texture_count
        ? (struct replay_tex_obj *)calloc(tr.hdr->texture_count, sizeof(*texs))
        : NULL;
    struct replay_rp_res *rp_res = tr.hdr->rp_count
        ? (struct replay_rp_res *)calloc(tr.hdr->rp_count, sizeof(*rp_res))
        : NULL;

    struct m2a_bo *dummy_ubo = NULL;
    struct m2a_bo *dummy_tex_bo = NULL;
    struct a7xx_tex_layout dummy_tex_layout;
    memset(&dummy_tex_layout, 0, sizeof(dummy_tex_layout));

    bool setup_ok = true;
    if (alloc_clean_bo(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                       NULL, 0u, &dummy_ubo) != M2A_OK) {
        setup_ok = false;
    }
    {
        struct a7xx_tex_desc dtd;
        memset(&dtd, 0, sizeof(dtd));
        dtd.format = M2A_FMT_RGBA8_UNORM;
        dtd.type = A7XX_TEX_TYPE_2D;
        dtd.width = 4u;
        dtd.height = 4u;
        dtd.depth = 1u;
        dtd.mip_levels = 1u;
        dtd.array_layers = 1u;
        dtd.samples = 1u;
        dtd.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;
        if (a7xx_tex_layout_init(&dummy_tex_layout, &dtd, chip) != M2A_OK ||
            alloc_clean_bo(dev, dummy_tex_layout.total_size,
                           M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                           NULL, 0u, &dummy_tex_bo) != M2A_OK) {
            setup_ok = false;
        }
    }

    for (uint32_t i = 0u; setup_ok && i < tr.hdr->shader_count; i++) {
        const struct m2a_trace_shader *sh = &tr.shaders[i];
        const void *code = (sh->code_bytes > 0u && tr.payload)
                               ? (tr.payload + sh->code_payload_off)
                               : (const void *)k_stub_end_isa;
        uint32_t code_sz = (sh->code_bytes > 0u) ? sh->code_bytes : sizeof(k_stub_end_isa);
        uint32_t const_off = 0u;
        uint32_t bo_need = code_sz;
        if (sh->constant_data_bytes > 0u && tr.payload) {
            const_off = sh->constant_data_offset ? sh->constant_data_offset
                                                 : ((code_sz + 127u) & ~127u);
            if (const_off + sh->constant_data_bytes > bo_need) {
                bo_need = const_off + sh->constant_data_bytes;
            }
        } else {
            const_off = sh->constant_data_offset;
        }
        uint32_t aligned_sz = (bo_need + 127u) & ~127u;
        if (alloc_clean_bo(dev, aligned_sz, M2A_BO_SHADER | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                           code, code_sz, &shaders[i].bo) != M2A_OK) {
            setup_ok = false;
            break;
        }
        if (sh->constant_data_bytes > 0u && tr.payload) {
            uint8_t *smap = (uint8_t *)m2a_bo_cpu_map(shaders[i].bo);
            if (smap) {
                memcpy(smap + const_off, tr.payload + sh->const_payload_off, sh->constant_data_bytes);
                m2a_bo_sync_cache(shaders[i].bo, const_off, sh->constant_data_bytes, M2A_CACHE_CLEAN);
            }
        }
        shaders[i].bytes = aligned_sz;
        shaders[i].const_off = const_off;
        if (sh->driver_params_ubo_idx >= 0 && sh->driver_params_ubo_size > 0u) {
            uint32_t dsz = sh->driver_params_ubo_size < 64u ? 64u : sh->driver_params_ubo_size;
            if (alloc_clean_bo(dev, dsz, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                               NULL, 0u, &shaders[i].dp_bo) != M2A_OK) {
                setup_ok = false;
                break;
            }
        }
        if (sh->pvtmem_bytes > 0u) {
            uint32_t pvt_sz = (sh->pvtmem_bytes + 4095u) & ~4095u;
            if (pvt_sz < 4096u) {
                pvt_sz = 4096u;
            }
            if (alloc_clean_bo(dev, pvt_sz, M2A_BO_GPU_READ_WRITE,
                               NULL, 0u, &shaders[i].pvt_bo) != M2A_OK) {
                setup_ok = false;
                break;
            }
        }
    }

    for (uint32_t i = 0u; setup_ok && i < tr.hdr->buffer_count; i++) {
        const struct m2a_trace_buffer_snap *bs = &tr.buffers[i];
        uint32_t alloc_sz = bs->orig_size ? bs->orig_size : (bs->snap_bytes ? bs->snap_bytes : 256u);
        const void *init = (bs->snap_bytes > 0u && tr.payload)
                               ? (tr.payload + bs->payload_off)
                               : NULL;
        if (alloc_clean_bo(dev, alloc_sz, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                           init, bs->snap_bytes, &bufs[i].bo) != M2A_OK) {
            setup_ok = false;
            break;
        }
        bufs[i].size = alloc_sz;
    }

    for (uint32_t i = 0u; setup_ok && i < tr.hdr->texture_count; i++) {
        const struct m2a_trace_texture_desc *td_src = &tr.textures[i];
        struct a7xx_tex_desc td;
        memset(&td, 0, sizeof(td));
        td.format = td_src->format ? (enum a7xx_pixel_format)td_src->format : M2A_FMT_RGBA8_UNORM;
        td.type = (enum a7xx_tex_type)td_src->tex_type;
        td.width = td_src->width ? td_src->width : 4u;
        td.height = td_src->height ? td_src->height : 4u;
        td.depth = td_src->depth ? td_src->depth : 1u;
        td.mip_levels = td_src->mip_levels ? td_src->mip_levels : 1u;
        td.array_layers = td_src->array_layers ? td_src->array_layers : 1u;
        td.samples = td_src->sample_count ? td_src->sample_count : 1u;
        td.usage_flags = M2A_TEX_USAGE_SHADER_READ |
                         (td_src->ubwc ? M2A_TEX_USAGE_ALLOW_UBWC : M2A_TEX_USAGE_LINEAR);
        if (a7xx_tex_layout_init(&texs[i].layout, &td, chip) != M2A_OK ||
            alloc_clean_bo(dev, texs[i].layout.total_size,
                           M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                           (td_src->payload_bytes && tr.payload) ? (tr.payload + td_src->payload_off) : NULL,
                           td_src->payload_bytes, &texs[i].bo) != M2A_OK) {
            setup_ok = false;
            break;
        }
        texs[i].ready = true;
    }

    struct m2a_cmdbuf *cb = NULL;
    if (setup_ok && m2a_cmdbuf_begin(q, &cb) != M2A_OK) {
        setup_ok = false;
    }

    uint64_t t_encode_start = replay_now_ns();
    for (uint32_t rpi = 0u; setup_ok && rpi < tr.hdr->rp_count; rpi++) {
        uint64_t t_rp_start = replay_now_ns();
        const struct m2a_trace_rp *trp = &tr.rps[rpi];
        struct m2a_render_pass pass;
        memset(&pass, 0, sizeof(pass));
        pass.width = trp->width;
        pass.height = trp->height;
        pass.color_count = trp->color_count > M2A_A7XX_MAX_MRTS ? M2A_A7XX_MAX_MRTS : trp->color_count;
        pass.chip = chip;
        pass.uses_fb_fetch = (trp->fb_fetch != 0u);
        pass.mode_pref = trp->use_gmem
                             ? A7XX_RP_MODE_FORCE_GMEM
                             : (enum a7xx_render_mode_pref)trp->mode_pref;

        for (uint32_t c = 0u; c < pass.color_count; c++) {
            const struct m2a_trace_color_attach *ca = &trp->colors[c];
            enum a7xx_pixel_format fmt = ca->format ? (enum a7xx_pixel_format)ca->format
                                                    : M2A_FMT_BGRA8_UNORM;
            uint32_t samples = ca->samples ? ca->samples : (trp->sample_count ? trp->sample_count : 1u);
            struct a7xx_tex_desc td;
            memset(&td, 0, sizeof(td));
            td.format = fmt;
            td.type = A7XX_TEX_TYPE_2D;
            td.width = trp->width;
            td.height = trp->height;
            td.depth = 1u;
            td.mip_levels = ca->mip_levels ? ca->mip_levels : 1u;
            td.array_layers = 1u;
            td.samples = samples;
            td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ |
                             (ca->ubwc ? M2A_TEX_USAGE_ALLOW_UBWC : M2A_TEX_USAGE_LINEAR);
            if (a7xx_tex_layout_init(&rp_res[rpi].color_layouts[c], &td, chip) != M2A_OK) {
                setup_ok = false;
                break;
            }
            if (!ca->memoryless) {
                if (alloc_clean_bo(dev, rp_res[rpi].color_layouts[c].total_size,
                                   M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                   NULL, 0u, &rp_res[rpi].color_bos[c]) != M2A_OK) {
                    setup_ok = false;
                    break;
                }
            }
            pass.colors[c].bo = rp_res[rpi].color_bos[c];
            pass.colors[c].layout = &rp_res[rpi].color_layouts[c];
            pass.colors[c].format = fmt;
            pass.colors[c].pitch = rp_res[rpi].color_layouts[c].pitch0;
            pass.colors[c].mip_level = ca->mip_level;
            pass.colors[c].array_layer = ca->array_layer;
            pass.colors[c].load_op = (enum a7xx_load_op)ca->load_action;
            pass.colors[c].store_op = (enum a7xx_store_op)ca->store_action;
            memcpy(pass.colors[c].clear_color, ca->clear_color, sizeof(pass.colors[c].clear_color));
            pass.colors[c].samples = samples;
            pass.colors[c].memoryless = (ca->memoryless != 0u);
        }

        if (setup_ok && trp->has_ds) {
            enum a7xx_pixel_format dfmt = trp->ds_format
                                              ? (enum a7xx_pixel_format)trp->ds_format
                                              : M2A_FMT_D24_UNORM_S8_UINT;
            uint32_t dsamples = trp->ds_samples ? trp->ds_samples : (trp->sample_count ? trp->sample_count : 1u);
            struct a7xx_tex_desc dtd;
            memset(&dtd, 0, sizeof(dtd));
            dtd.format = dfmt;
            dtd.type = A7XX_TEX_TYPE_2D;
            dtd.width = trp->width;
            dtd.height = trp->height;
            dtd.depth = 1u;
            dtd.mip_levels = 1u;
            dtd.array_layers = 1u;
            dtd.samples = dsamples;
            dtd.usage_flags = M2A_TEX_USAGE_RENDER_TARGET |
                              (trp->ds_ubwc ? M2A_TEX_USAGE_ALLOW_UBWC : M2A_TEX_USAGE_LINEAR);
            if (a7xx_tex_layout_init(&rp_res[rpi].ds_layout, &dtd, chip) != M2A_OK) {
                setup_ok = false;
            } else if (!trp->ds_memoryless) {
                if (alloc_clean_bo(dev, rp_res[rpi].ds_layout.total_size,
                                   M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                   NULL, 0u, &rp_res[rpi].ds_bo) != M2A_OK) {
                    setup_ok = false;
                }
            }
            if (setup_ok) {
                pass.has_ds = true;
                pass.ds.bo = rp_res[rpi].ds_bo;
                pass.ds.layout = &rp_res[rpi].ds_layout;
                pass.ds.format = dfmt;
                pass.ds.pitch = rp_res[rpi].ds_layout.pitch0;
                pass.ds.depth_load_op = (enum a7xx_load_op)trp->depth_load;
                pass.ds.stencil_load_op = (enum a7xx_load_op)trp->stencil_load;
                pass.ds.store_op = (enum a7xx_store_op)trp->depth_store;
                pass.ds.clear_depth = trp->clear_depth;
                pass.ds.clear_stencil = (uint8_t)trp->clear_stencil;
                pass.ds.samples = dsamples;
                pass.ds.memoryless = (trp->ds_memoryless != 0u);
            }
        }

        struct a7xx_render_encoder *enc = NULL;
        if (!setup_ok || a7xx_render_pass_begin(cb, &pass, &enc) != M2A_OK || !enc) {
            setup_ok = false;
            break;
        }

        if (tex_heap) {
            m2a_desc_heap_sync_for_gpu(tex_heap);
            (void)m2a_cmdbuf_use_desc_heap(cb, tex_heap);
            a7xx_gfx_state_bind_bindless(&enc->gfx, M2A_BINDLESS_SET_HEAP_TEX,
                                         m2a_desc_heap_base_iova(tex_heap),
                                         M2A_BINDLESS_DESCRIPTOR_64B);
        }
        if (samp_heap) {
            m2a_desc_heap_sync_for_gpu(samp_heap);
            (void)m2a_cmdbuf_use_desc_heap(cb, samp_heap);
            a7xx_gfx_state_bind_bindless(&enc->gfx, M2A_BINDLESS_SET_HEAP_SAMP,
                                         m2a_desc_heap_base_iova(samp_heap),
                                         M2A_BINDLESS_DESCRIPTOR_16B);
        }

        uint32_t op_cnt = trp->op_count;
        struct a7xx_graphics_pipeline *pipes = op_cnt ? calloc(op_cnt, sizeof(*pipes)) : NULL;
        struct a7xx_rasterizer_cso *rasts = op_cnt ? calloc(op_cnt, sizeof(*rasts)) : NULL;
        struct a7xx_blend_cso *blends = op_cnt ? calloc(op_cnt, sizeof(*blends)) : NULL;
        struct a7xx_depth_stencil_cso *dss = op_cnt ? calloc(op_cnt, sizeof(*dss)) : NULL;
        struct a7xx_viewport_scissor_cso *vps = op_cnt ? calloc(op_cnt, sizeof(*vps)) : NULL;
        struct a7xx_vertex_input_cso *vis = op_cnt ? calloc(op_cnt, sizeof(*vis)) : NULL;

        for (uint32_t oi = 0u; oi < op_cnt; oi++) {
            const struct m2a_trace_op *op = &tr.ops[trp->op_start + oi];
            if (op->op_kind != M2A_TRACE_OP_DRAW) {
                continue;
            }
            if (op->vs_idx >= tr.hdr->shader_count || op->fs_idx >= tr.hdr->shader_count) {
                setup_ok = false;
                break;
            }

            const struct m2a_trace_shader *vs_tr = &tr.shaders[op->vs_idx];
            const struct m2a_trace_shader *fs_tr = &tr.shaders[op->fs_idx];

            struct a7xx_graphics_pipeline_desc pd;
            memset(&pd, 0, sizeof(pd));
            populate_vs_desc(vs_tr, &shaders[op->vs_idx], &pd.vs);
            populate_fs_desc(fs_tr, &shaders[op->fs_idx], &pd.fs);
            pd.prim_type = op->prim_type ? (enum a7xx_prim_type)op->prim_type : A7XX_PRIM_TRILIST;
            pd.samples = op->pipeline_samples ? op->pipeline_samples : 1u;
            pd.mrt_count = op->mrt_count ? op->mrt_count : pass.color_count;
            if (pd.mrt_count > M2A_A7XX_MAX_MRTS) {
                pd.mrt_count = M2A_A7XX_MAX_MRTS;
            }
            for (uint32_t m = 0u; m < pd.mrt_count; m++) {
                pd.mrt_formats[m] = op->mrt_formats[m]
                                        ? (enum a7xx_pixel_format)op->mrt_formats[m]
                                        : pass.colors[m].format;
            }
            pd.chip = chip;

            if (a7xx_graphics_pipeline_bake(&pipes[oi], &pd) != M2A_OK) {
                setup_ok = false;
                break;
            }

            struct a7xx_rasterizer_desc rd;
            memset(&rd, 0, sizeof(rd));
            rd.cull_mode = (enum a7xx_cull_mode)op->rast_cull_mode;
            rd.front_cw = (op->rast_front_cw != 0u);
            rd.depth_clip_enable = (op->rast_depth_clip != 0u) || (!op->rast_depth_clamp);
            rd.depth_clamp_enable = (op->rast_depth_clamp != 0u);
            rd.depth_bias_enable = (op->rast_depth_bias_enable != 0u);
            rd.raster_discard = (op->rast_discard != 0u);
            rd.polygon_mode = (enum a7xx_polygon_mode)op->rast_polygon_mode;
            rd.line_width = op->rast_line_width > 0.0f ? op->rast_line_width : 1.0f;
            (void)a7xx_rasterizer_cso_bake(&rasts[oi], &rd);

            struct a7xx_blend_desc bd;
            memset(&bd, 0, sizeof(bd));
            bd.mrt_count = op->blend_mrt_count ? op->blend_mrt_count : pd.mrt_count;
            if (bd.mrt_count == 0u) {
                bd.mrt_count = 1u;
            }
            if (bd.mrt_count > M2A_A7XX_MAX_MRTS) {
                bd.mrt_count = M2A_A7XX_MAX_MRTS;
            }
            bd.sample_mask = op->blend_sample_mask ? op->blend_sample_mask : 0xffffu;
            memcpy(bd.blend_constants, op->blend_constants, sizeof(bd.blend_constants));
            bd.alpha_to_coverage = (op->alpha_to_coverage != 0u);
            bd.alpha_to_one = (op->alpha_to_one != 0u);
            for (uint32_t m = 0u; m < bd.mrt_count; m++) {
                bd.attachments[m].blend_enable = (op->blend_attachments[m].blend_enable != 0u);
                bd.attachments[m].src_color = (enum a7xx_blend_factor)op->blend_attachments[m].src_color;
                bd.attachments[m].dst_color = (enum a7xx_blend_factor)op->blend_attachments[m].dst_color;
                bd.attachments[m].color_op = (enum a7xx_blend_op)op->blend_attachments[m].color_op;
                bd.attachments[m].src_alpha = (enum a7xx_blend_factor)op->blend_attachments[m].src_alpha;
                bd.attachments[m].dst_alpha = (enum a7xx_blend_factor)op->blend_attachments[m].dst_alpha;
                bd.attachments[m].alpha_op = (enum a7xx_blend_op)op->blend_attachments[m].alpha_op;
                bd.attachments[m].write_mask = op->blend_attachments[m].write_mask
                                                   ? op->blend_attachments[m].write_mask
                                                   : 0xfu;
            }
            (void)a7xx_blend_cso_bake(&blends[oi], &bd);

            struct a7xx_depth_stencil_desc dsd;
            memset(&dsd, 0, sizeof(dsd));
            dsd.has_depth = (op->ds_has_depth != 0u) || pass.has_ds;
            dsd.has_stencil = (op->ds_has_stencil != 0u) || pass.has_ds;
            dsd.depth_test_enable = (op->ds_depth_test != 0u);
            dsd.depth_write_enable = (op->ds_depth_write != 0u);
            dsd.depth_compare_op = (enum a7xx_compare_op)op->ds_depth_compare_op;
            dsd.depth_clamp_enable = (op->ds_depth_clamp != 0u);
            dsd.depth_bounds_enable = (op->ds_depth_bounds != 0u);
            dsd.depth_bounds_min = op->ds_bounds_min;
            dsd.depth_bounds_max = op->ds_bounds_max;
            dsd.stencil_test_enable = (op->ds_stencil_test != 0u);
            dsd.late_z = (op->ds_late_z != 0u);
            dsd.front.compare_op = (enum a7xx_compare_op)op->ds_front.compare_op;
            dsd.front.fail_op = (enum a7xx_stencil_op)op->ds_front.fail_op;
            dsd.front.pass_op = (enum a7xx_stencil_op)op->ds_front.pass_op;
            dsd.front.depth_fail_op = (enum a7xx_stencil_op)op->ds_front.depth_fail_op;
            dsd.front.compare_mask = op->ds_front.compare_mask;
            dsd.front.write_mask = op->ds_front.write_mask;
            dsd.front.reference = op->stencil_ref_front
                                      ? (uint8_t)op->stencil_ref_front
                                      : op->ds_front.reference;
            dsd.back.compare_op = (enum a7xx_compare_op)op->ds_back.compare_op;
            dsd.back.fail_op = (enum a7xx_stencil_op)op->ds_back.fail_op;
            dsd.back.pass_op = (enum a7xx_stencil_op)op->ds_back.pass_op;
            dsd.back.depth_fail_op = (enum a7xx_stencil_op)op->ds_back.depth_fail_op;
            dsd.back.compare_mask = op->ds_back.compare_mask;
            dsd.back.write_mask = op->ds_back.write_mask;
            dsd.back.reference = op->stencil_ref_back
                                     ? (uint8_t)op->stencil_ref_back
                                     : op->ds_back.reference;
            (void)a7xx_depth_stencil_cso_bake(&dss[oi], &dsd);

            struct a7xx_viewport_scissor_desc vpd;
            memset(&vpd, 0, sizeof(vpd));
            vpd.viewport_count = op->viewport_count ? op->viewport_count : 1u;
            if (vpd.viewport_count > M2A_A7XX_MAX_VIEWPORTS) {
                vpd.viewport_count = M2A_A7XX_MAX_VIEWPORTS;
            }
            vpd.negative_one_to_one_z = (op->negative_one_to_one_z != 0u);
            vpd.depth_clamp_enable = rd.depth_clamp_enable;
            for (uint32_t v = 0u; v < vpd.viewport_count; v++) {
                if (op->viewport_count > 0u) {
                    vpd.viewports[v].x = op->viewports[v].x;
                    vpd.viewports[v].y = op->viewports[v].y;
                    vpd.viewports[v].width = op->viewports[v].width;
                    vpd.viewports[v].height = op->viewports[v].height;
                    vpd.viewports[v].min_depth = op->viewports[v].min_depth;
                    vpd.viewports[v].max_depth = op->viewports[v].max_depth;
                    vpd.scissors[v].x = op->scissors[v].x;
                    vpd.scissors[v].y = op->scissors[v].y;
                    vpd.scissors[v].width = op->scissors[v].width;
                    vpd.scissors[v].height = op->scissors[v].height;
                } else {
                    vpd.viewports[v].width = (float)pass.width;
                    vpd.viewports[v].height = (float)pass.height;
                    vpd.viewports[v].max_depth = 1.0f;
                    vpd.scissors[v].width = pass.width;
                    vpd.scissors[v].height = pass.height;
                }
            }
            (void)a7xx_viewport_scissor_cso_bake(&vps[oi], &vpd);

            struct a7xx_vertex_input_desc vid;
            memset(&vid, 0, sizeof(vid));
            vid.binding_count = op->vi_binding_count > M2A_A7XX_MAX_VERTEX_ATTRS
                                    ? M2A_A7XX_MAX_VERTEX_ATTRS
                                    : op->vi_binding_count;
            for (uint32_t b = 0u; b < vid.binding_count; b++) {
                vid.bindings[b].stride = op->vi_bindings[b].stride;
                vid.bindings[b].instanced = (op->vi_bindings[b].instanced != 0u);
                vid.bindings[b].step_rate = op->vi_bindings[b].step_rate ? op->vi_bindings[b].step_rate : 1u;
            }
            vid.attrib_count = op->vi_attrib_count > M2A_A7XX_MAX_VERTEX_ATTRS
                                   ? M2A_A7XX_MAX_VERTEX_ATTRS
                                   : op->vi_attrib_count;
            for (uint32_t a = 0u; a < vid.attrib_count; a++) {
                vid.attribs[a].location = op->vi_attribs[a].location;
                vid.attribs[a].binding = op->vi_attribs[a].binding;
                vid.attribs[a].format = (enum a7xx_pixel_format)op->vi_attribs[a].format;
                vid.attribs[a].offset = op->vi_attribs[a].offset;
            }
            (void)a7xx_vertex_input_cso_bake(&vis[oi], &vid);

            a7xx_render_bind_pipeline(enc, &pipes[oi]);
            a7xx_render_bind_prim_type(enc, op->prim_type ? (enum a7xx_prim_type)op->prim_type
                                                          : A7XX_PRIM_TRILIST);
            a7xx_render_bind_rasterizer(enc, &rasts[oi]);
            a7xx_render_bind_blend(enc, &blends[oi]);
            a7xx_render_bind_depth_stencil(enc, &dss[oi]);
            a7xx_render_bind_viewport_scissor(enc, &vps[oi]);
            a7xx_render_bind_vertex_input(enc, &vis[oi]);

            /* Bind stage-isolated Set 0 (VS UBOs) + Set 6 (FS UBOs) + VFD vertex buffers */
            uint32_t max_vs_slot = 0u;
            uint32_t max_fs_slot = 0u;
            bool need_vs_set = (vs_tr->num_ubos > 0u ||
                                (vs_tr->flags & M2A_TSF_BINDLESS_UBO) != 0u);
            bool need_fs_set = (fs_tr->num_ubos > 0u ||
                                (fs_tr->flags & M2A_TSF_BINDLESS_UBO) != 0u);
            if (vs_tr->num_ubos > 0u) {
                uint32_t end_vs = M2A_STAGE_BUF_UBO_BASE_VS + vs_tr->num_ubos;
                if (end_vs > max_vs_slot) max_vs_slot = end_vs;
            }
            if (fs_tr->num_ubos > 0u) {
                uint32_t end_fs = M2A_STAGE_BUF_UBO_BASE_FS + fs_tr->num_ubos;
                if (end_fs > max_fs_slot) max_fs_slot = end_fs;
            }
            for (uint32_t b = 0u; b < op->buf_bind_count; b++) {
                const struct m2a_trace_buf_bind *bb = &tr.buf_binds[op->buf_bind_start + b];
                if (bb->stage == M2A_TRACE_STAGE_VS && bb->slot < 31u) {
                    need_vs_set = true;
                    uint32_t end = M2A_STAGE_BUF_UBO_BASE_VS + bb->slot + 1u;
                    if (end > max_vs_slot) max_vs_slot = end;
                } else if (bb->stage == M2A_TRACE_STAGE_FS && bb->slot < 31u) {
                    need_fs_set = true;
                    uint32_t end = M2A_STAGE_BUF_UBO_BASE_FS + bb->slot + 1u;
                    if (end > max_fs_slot) max_fs_slot = end;
                }
                if ((bb->stage == M2A_TRACE_STAGE_VB ||
                     (bb->stage == M2A_TRACE_STAGE_VS && bb->stride > 0u)) &&
                    bb->slot < M2A_A7XX_MAX_VERTEX_ATTRS) {
                    struct m2a_bo *vbo = (bb->inline_data_idx < tr.hdr->buffer_count)
                                             ? bufs[bb->inline_data_idx].bo
                                             : dummy_ubo;
                    uint32_t vsz = bb->size ? bb->size : 256u;
                    a7xx_render_bind_vb(enc, bb->slot, vbo, 0ULL, vsz, bb->stride);
                }
            }
            if (max_vs_slot > M2A_STAGE_BUF_SLOT_COUNT) max_vs_slot = M2A_STAGE_BUF_SLOT_COUNT;
            if (max_fs_slot > M2A_STAGE_BUF_SLOT_COUNT) max_fs_slot = M2A_STAGE_BUF_SLOT_COUNT;
            const struct {
                uint32_t trace_stage;
                uint32_t set_id;
                uint32_t base;
                uint32_t max_slot;
                bool     needed;
            } stage_sets[2] = {
                { M2A_TRACE_STAGE_VS, M2A_BINDLESS_SET_STAGE_BUF,    M2A_STAGE_BUF_UBO_BASE_VS, max_vs_slot, need_vs_set },
                { M2A_TRACE_STAGE_FS, M2A_BINDLESS_SET_STAGE_BUF_FS, M2A_STAGE_BUF_UBO_BASE_FS, max_fs_slot, need_fs_set },
            };
            for (uint32_t si = 0u; si < 2u; si++) {
                if (!stage_sets[si].needed || stage_sets[si].max_slot == 0u) continue;
                uint32_t max_ubo_slot = stage_sets[si].max_slot;
                uint64_t tbl_bytes = (uint64_t)max_ubo_slot * M2A_BINDLESS_BUF_DESC_SIZE;
                struct m2a_bo *set_bo = NULL;
                if (alloc_clean_bo(dev, tbl_bytes,
                                   M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                   NULL, 0u, &set_bo) == M2A_OK) {
                    uint8_t *map = (uint8_t *)m2a_bo_cpu_map(set_bo);
                    for (uint32_t s = 0u; s < max_ubo_slot; s++) {
                        uint32_t d[16];
                        a7xx_pack_ubo_desc64(d, dummy_ubo->iova, dummy_ubo->logical_size);
                        memcpy(map + (size_t)s * M2A_BINDLESS_BUF_DESC_SIZE, d, sizeof(d));
                    }
                    for (uint32_t b = 0u; b < op->buf_bind_count; b++) {
                        const struct m2a_trace_buf_bind *bb = &tr.buf_binds[op->buf_bind_start + b];
                        if (bb->stage == stage_sets[si].trace_stage && bb->slot < 31u) {
                            uint32_t slot = stage_sets[si].base + bb->slot;
                            if (slot < max_ubo_slot) {
                                struct m2a_bo *bbo = (bb->inline_data_idx < tr.hdr->buffer_count)
                                                         ? bufs[bb->inline_data_idx].bo
                                                         : dummy_ubo;
                                uint64_t span = bb->size ? bb->size : bbo->logical_size;
                                uint32_t d[16];
                                a7xx_pack_ubo_desc64(d, bbo->iova, span);
                                memcpy(map + (size_t)slot * M2A_BINDLESS_BUF_DESC_SIZE, d, sizeof(d));
                            }
                        }
                    }
                    m2a_bo_sync_cache(set_bo, 0ULL, tbl_bytes, M2A_CACHE_CLEAN);
                    a7xx_render_bind_bindless(enc, stage_sets[si].set_id,
                                              set_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
                    m2a_bo_release(set_bo);
                }
            }

            /* Bind stage-isolated Set 1 (Textures) */
            uint32_t max_tex_slot = 0u;
            bool need_set1 = (vs_tr->num_textures > 0u || fs_tr->num_textures > 0u ||
                              (vs_tr->flags & M2A_TSF_BINDLESS_TEX) != 0u ||
                              (fs_tr->flags & M2A_TSF_BINDLESS_TEX) != 0u);
            if (vs_tr->num_textures > 0u) {
                uint32_t end_vs = M2A_STAGE_TEX_BASE_VS + vs_tr->num_textures;
                if (end_vs > max_tex_slot) max_tex_slot = end_vs;
            }
            if (fs_tr->num_textures > 0u) {
                uint32_t end_fs = M2A_STAGE_TEX_BASE_FS + fs_tr->num_textures;
                if (end_fs > max_tex_slot) max_tex_slot = end_fs;
            }
            for (uint32_t t = 0u; t < op->tex_bind_count; t++) {
                const struct m2a_trace_tex_bind *tb = &tr.tex_binds[op->tex_bind_start + t];
                if (tb->slot < 32u) {
                    need_set1 = true;
                    uint32_t base = (tb->stage == M2A_TRACE_STAGE_FS)
                                        ? M2A_STAGE_TEX_BASE_FS
                                        : M2A_STAGE_TEX_BASE_VS;
                    if (base + tb->slot + 1u > max_tex_slot) {
                        max_tex_slot = base + tb->slot + 1u;
                    }
                }
            }
            if (max_tex_slot > M2A_STAGE_TEX_SLOT_COUNT) {
                max_tex_slot = M2A_STAGE_TEX_SLOT_COUNT;
            }
            if (need_set1 && max_tex_slot > 0u) {
                uint64_t tbl_bytes = (uint64_t)max_tex_slot * M2A_BINDLESS_TEX_DESC_SIZE;
                struct m2a_bo *set1_bo = NULL;
                if (alloc_clean_bo(dev, tbl_bytes,
                                   M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                   NULL, 0u, &set1_bo) == M2A_OK) {
                    uint8_t *map = (uint8_t *)m2a_bo_cpu_map(set1_bo);
                    struct a7xx_tex_view_desc tv;
                    memset(&tv, 0, sizeof(tv));
                    tv.layout = &dummy_tex_layout;
                    tv.base_iova = dummy_tex_bo->iova;
                    tv.mip_count = 1u;
                    tv.layer_count = 1u;
                    tv.swiz[0] = A7XX_TEX_SWIZ_X;
                    tv.swiz[1] = A7XX_TEX_SWIZ_Y;
                    tv.swiz[2] = A7XX_TEX_SWIZ_Z;
                    tv.swiz[3] = A7XX_TEX_SWIZ_W;
                    uint32_t dummy_td[16];
                    (void)a7xx_pack_tex_const64(dummy_td, &tv);
                    for (uint32_t s = 0u; s < max_tex_slot; s++) {
                        memcpy(map + (size_t)s * M2A_BINDLESS_TEX_DESC_SIZE, dummy_td, sizeof(dummy_td));
                    }
                    for (uint32_t t = 0u; t < op->tex_bind_count; t++) {
                        const struct m2a_trace_tex_bind *tb = &tr.tex_binds[op->tex_bind_start + t];
                        uint32_t slot = ((tb->stage == M2A_TRACE_STAGE_FS)
                                             ? M2A_STAGE_TEX_BASE_FS
                                             : M2A_STAGE_TEX_BASE_VS) +
                                        tb->slot;
                        if (slot < max_tex_slot && tb->tex_idx < tr.hdr->texture_count &&
                            texs[tb->tex_idx].ready) {
                            tv.layout = &texs[tb->tex_idx].layout;
                            tv.base_iova = texs[tb->tex_idx].bo->iova;
                            tv.mip_count = texs[tb->tex_idx].layout.mip_levels;
                            uint32_t td_dw[16];
                            if (a7xx_pack_tex_const64(td_dw, &tv) == M2A_OK) {
                                memcpy(map + (size_t)slot * M2A_BINDLESS_TEX_DESC_SIZE,
                                       td_dw, sizeof(td_dw));
                            }
                            (void)m2a_cmdbuf_attach_bo(cb, texs[tb->tex_idx].bo);
                        }
                    }
                    m2a_bo_sync_cache(set1_bo, 0ULL, tbl_bytes, M2A_CACHE_CLEAN);
                    a7xx_render_bind_bindless(enc, M2A_BINDLESS_SET_STAGE_TEX,
                                              set1_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
                    m2a_bo_release(set1_bo);
                }
            }

            /* Bind stage-isolated Set 2 (Samplers) */
            uint32_t max_samp_slot = 0u;
            bool need_set2 = (vs_tr->num_samplers > 0u || fs_tr->num_samplers > 0u ||
                              (vs_tr->flags & M2A_TSF_BINDLESS_SAMP) != 0u ||
                              (fs_tr->flags & M2A_TSF_BINDLESS_SAMP) != 0u || need_set1);
            if (vs_tr->num_samplers > 0u) {
                uint32_t end_vs = M2A_STAGE_SAMP_BASE_VS + vs_tr->num_samplers;
                if (end_vs > max_samp_slot) max_samp_slot = end_vs;
            }
            if (fs_tr->num_samplers > 0u) {
                uint32_t end_fs = M2A_STAGE_SAMP_BASE_FS + fs_tr->num_samplers;
                if (end_fs > max_samp_slot) max_samp_slot = end_fs;
            }
            if (need_set2 && max_samp_slot == 0u) max_samp_slot = M2A_STAGE_SAMP_BASE_FS + 1u;
            for (uint32_t sp = 0u; sp < op->samp_bind_count; sp++) {
                const struct m2a_trace_samp_bind *sb = &tr.samp_binds[op->samp_bind_start + sp];
                if (sb->slot < 16u) {
                    need_set2 = true;
                    uint32_t base = (sb->stage == M2A_TRACE_STAGE_FS)
                                        ? M2A_STAGE_SAMP_BASE_FS
                                        : M2A_STAGE_SAMP_BASE_VS;
                    if (base + sb->slot + 1u > max_samp_slot) {
                        max_samp_slot = base + sb->slot + 1u;
                    }
                }
            }
            if (max_samp_slot > M2A_STAGE_SAMP_SLOT_COUNT) {
                max_samp_slot = M2A_STAGE_SAMP_SLOT_COUNT;
            }
            if (need_set2 && max_samp_slot > 0u) {
                uint64_t tbl_bytes = (uint64_t)max_samp_slot * M2A_BINDLESS_SAMP_DESC_SIZE;
                struct m2a_bo *set2_bo = NULL;
                if (alloc_clean_bo(dev, tbl_bytes,
                                   M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                   NULL, 0u, &set2_bo) == M2A_OK) {
                    uint8_t *map = (uint8_t *)m2a_bo_cpu_map(set2_bo);
                    struct a7xx_sampler_desc sd_def;
                    memset(&sd_def, 0, sizeof(sd_def));
                    sd_def.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
                    sd_def.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
                    sd_def.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
                    sd_def.max_aniso = 1u;
                    uint32_t sd_dw[4];
                    a7xx_pack_tex_samp16(sd_dw, &sd_def);
                    for (uint32_t s = 0u; s < max_samp_slot; s++) {
                        memcpy(map + (size_t)s * M2A_BINDLESS_SAMP_DESC_SIZE, sd_dw, sizeof(sd_dw));
                    }
                    for (uint32_t sp = 0u; sp < op->samp_bind_count; sp++) {
                        const struct m2a_trace_samp_bind *sb = &tr.samp_binds[op->samp_bind_start + sp];
                        uint32_t slot = ((sb->stage == M2A_TRACE_STAGE_FS)
                                             ? M2A_STAGE_SAMP_BASE_FS
                                             : M2A_STAGE_SAMP_BASE_VS) +
                                        sb->slot;
                        if (slot < max_samp_slot && sb->samp_idx < tr.hdr->sampler_count) {
                            const struct m2a_trace_sampler_desc *ts = &tr.samplers[sb->samp_idx];
                            struct a7xx_sampler_desc sd;
                            memset(&sd, 0, sizeof(sd));
                            sd.mag_filter = (enum a7xx_tex_filter)ts->mag_filter;
                            sd.min_filter = (enum a7xx_tex_filter)ts->min_filter;
                            sd.mip_filter = (enum a7xx_tex_mipfilter)ts->mip_filter;
                            sd.wrap_s = (enum a7xx_tex_wrap)ts->wrap_s;
                            sd.wrap_t = (enum a7xx_tex_wrap)ts->wrap_t;
                            sd.wrap_r = (enum a7xx_tex_wrap)ts->wrap_r;
                            sd.compare_enable = (ts->compare_enable != 0u);
                            sd.compare_op = (enum a7xx_compare_op)ts->compare_func;
                            sd.unnormalized_coords = (ts->unnormalized_coords != 0u);
                            sd.max_aniso = ts->max_aniso ? ts->max_aniso : 1u;
                            sd.min_lod = ts->min_lod;
                            sd.max_lod = ts->max_lod;
                            sd.mip_lod_bias = ts->mip_lod_bias;
                            a7xx_pack_tex_samp16(sd_dw, &sd);
                            memcpy(map + (size_t)slot * M2A_BINDLESS_SAMP_DESC_SIZE,
                                   sd_dw, sizeof(sd_dw));
                        }
                    }
                    m2a_bo_sync_cache(set2_bo, 0ULL, tbl_bytes, M2A_CACHE_CLEAN);
                    a7xx_render_bind_bindless(enc, M2A_BINDLESS_SET_STAGE_SAMP,
                                              set2_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B);
                    m2a_bo_release(set2_bo);
                }
            }

            if (op->is_indexed) {
                struct m2a_bo *ibo = (op->index_buf_idx < tr.hdr->buffer_count)
                                         ? bufs[op->index_buf_idx].bo
                                         : dummy_ubo;
                enum a7xx_index_size isz = (enum a7xx_index_size)op->index_type;
                uint32_t eb = (isz == A7XX_INDEX_32) ? 4u : (isz == A7XX_INDEX_8 ? 1u : 2u);
                uint32_t max_idx = (uint32_t)(ibo->logical_size / eb);
                a7xx_render_draw_indexed(enc, ibo, (uint64_t)op->index_offset, isz, max_idx,
                                         op->index_count ? op->index_count : 4u,
                                         op->instance_count ? op->instance_count : 1u,
                                         0u, op->base_vertex, op->base_instance);
            } else {
                a7xx_render_draw(enc,
                                 op->vertex_count ? op->vertex_count : 3u,
                                 op->instance_count ? op->instance_count : 1u,
                                 op->vertex_start, op->base_instance);
            }
        }

        if (a7xx_render_pass_end(enc) != M2A_OK) {
            setup_ok = false;
        }
        uint64_t t_rp_end = replay_now_ns();
        if (verbose) {
            printf("  RP#%u: %ux%u cc=%u gmem=%d (%ux%u, bins=%ux%u) ds=%u fmt=%u ops=%u encode_ms=%.3f\n",
                   rpi, trp->width, trp->height, pass.color_count,
                   trp->use_gmem ? 1 : 0, trp->bin_w, trp->bin_h, trp->nbins_x, trp->nbins_y,
                   pass.has_ds ? 1u : 0u, (uint32_t)pass.ds.format, op_cnt,
                   (double)(t_rp_end - t_rp_start) / 1e6);
        }

        free(pipes);
        free(rasts);
        free(blends);
        free(dss);
        free(vps);
        free(vis);
    }

    if (setup_ok) {
        a7xx_cb_ensure_end_flush(cb);
    }

    uint32_t ib_cnt = cb ? m2a_cmdbuf_ib_count(cb) : 0u;
    uint32_t total_dw = cb ? m2a_cmdbuf_total_dwords(cb) : 0u;
    uint64_t t_submit = replay_now_ns();
    uint64_t epoch = 0ULL;
    m2a_status_t exec_st = setup_ok ? m2a_cmdbuf_commit(cb, &epoch) : M2A_ERR_NO_MEM;
    if (exec_st == M2A_OK) {
        exec_st = m2a_cmdbuf_wait_completed(cb, 5000000000ULL);
    }
    uint64_t t_done = replay_now_ns();
    if (cb) {
        m2a_cmdbuf_release(cb);
    }

    int exit_rc = (exec_st == M2A_OK) ? 0 : 1;
#ifdef M2A_REPLAY_KGSL
    uint64_t kgsl_ns = m2a_android_kgsl_last_gpu_time_ns(tr_ctx);
    printf("REPLAY_KGSL status=%d (%s) ibs=%u dwords=%u encode_ms=%.3f submit_ms=%.3f gpu_ms=%.3f total_ms=%.3f\n",
           (int)exec_st, status_name(exec_st), ib_cnt, total_dw,
           (double)(t_submit - t_encode_start) / 1e6,
           (double)(t_done - t_submit) / 1e6,
           (double)kgsl_ns / 1e6,
           (double)(t_done - t_encode_start) / 1e6);
    if (exec_st != M2A_OK) {
        fprintf(stderr, "KGSL_ERROR: status=%d (%s) — check dmesg/KGSL context reset or timeout\n",
                (int)exec_st, status_name(exec_st));
    }
#else
    struct m2a_fake_fault_info ff;
    bool has_ff = m2a_fake_a750_last_fault(tr_ctx, &ff);
    printf("REPLAY_OFFLINE status=%d (%s) ibs=%u dwords=%u submits=%" PRIu64 " encode_ms=%.3f total_ms=%.3f\n",
           (int)exec_st, status_name(exec_st), ib_cnt, total_dw,
           m2a_fake_a750_submit_count(tr_ctx),
           (double)(t_submit - t_encode_start) / 1e6,
           (double)(t_done - t_encode_start) / 1e6);
    if (has_ff) {
        fprintf(stderr, "FAKE_FAULT kind=%d iova=0x%" PRIx64 " op_or_reg=0x%x detail=%s\n",
                (int)ff.kind, ff.iova, ff.opcode_or_reg, ff.detail);
        exit_rc = 1;
    }
#endif

    if (want_crc && exec_st == M2A_OK && tr.hdr->rp_count > 0u) {
        uint32_t last_idx = tr.hdr->rp_count - 1u;
        const struct m2a_trace_rp *lrp = &tr.rps[last_idx];
        if (lrp->color_count > 0u && rp_res[last_idx].color_bos[0]) {
            enum a7xx_pixel_format fmt = lrp->colors[0].format
                                             ? (enum a7xx_pixel_format)lrp->colors[0].format
                                             : M2A_FMT_BGRA8_UNORM;
            uint32_t crc = 0u, rbytes = 0u;
            m2a_status_t cst = compute_rt0_crc32(dev, q, &rp_res[last_idx],
                                                 lrp->width, lrp->height, fmt, &crc, &rbytes);
            if (cst == M2A_OK) {
                printf("CRC32 rt0=0x%08x bytes=%u rp=%u\n", crc, rbytes, last_idx);
            } else {
                fprintf(stderr, "CRC32 readback failed: %d (%s)\n", (int)cst, status_name(cst));
                exit_rc = 1;
            }
        }
    }

    (void)m2a_device_wait_idle(dev);
    m2a_queue_destroy(q);

    if (dummy_ubo) m2a_bo_release(dummy_ubo);
    if (dummy_tex_bo) m2a_bo_release(dummy_tex_bo);
    if (shaders) {
        for (uint32_t i = 0u; i < tr.hdr->shader_count; i++) {
            if (shaders[i].bo) m2a_bo_release(shaders[i].bo);
            if (shaders[i].dp_bo) m2a_bo_release(shaders[i].dp_bo);
            if (shaders[i].pvt_bo) m2a_bo_release(shaders[i].pvt_bo);
        }
        free(shaders);
    }
    if (bufs) {
        for (uint32_t i = 0u; i < tr.hdr->buffer_count; i++) {
            if (bufs[i].bo) m2a_bo_release(bufs[i].bo);
        }
        free(bufs);
    }
    if (texs) {
        for (uint32_t i = 0u; i < tr.hdr->texture_count; i++) {
            if (texs[i].bo) m2a_bo_release(texs[i].bo);
        }
        free(texs);
    }
    if (rp_res) {
        for (uint32_t r = 0u; r < tr.hdr->rp_count; r++) {
            for (uint32_t c = 0u; c < REPLAY_MAX_ATTACH_PER_RP; c++) {
                if (rp_res[r].color_bos[c]) m2a_bo_release(rp_res[r].color_bos[c]);
                if (rp_res[r].resolve_bos[c]) m2a_bo_release(rp_res[r].resolve_bos[c]);
            }
            if (rp_res[r].ds_bo) m2a_bo_release(rp_res[r].ds_bo);
        }
        free(rp_res);
    }
    if (tex_heap) m2a_desc_heap_destroy(tex_heap);
    if (samp_heap) m2a_desc_heap_destroy(samp_heap);
    m2a_device_destroy(dev);
#ifdef M2A_REPLAY_KGSL
    m2a_android_kgsl_destroy(tr_ctx);
#else
    m2a_fake_a750_destroy(tr_ctx);
#endif
    m2a_trace_unload(&tr);
    free(dump_wrap);
    return exit_rc;
}
