/* Generated via Mesa 25.0.7 libnir + libfreedreno_ir3 for A750 (0x43051401) */
#ifndef M2A_SHADERS_GEN_H
#define M2A_SHADERS_GEN_H

#include "hw/adreno/adreno_pipeline.h"
#include <string.h>

static const uint32_t vs_pos_col_bin[32] = {
    0x00000000u, 0x03000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_vs_pos_col_desc(struct a7xx_vs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 128u;
    d->full_regs = 2u; d->half_regs = 0u; d->branchstack = 0u;
    d->constlen_vec4 = 8u; d->merged_regs = true; d->early_preamble = false;
    d->vertexid_regid = 0xfcu; d->instanceid_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_vs_input_meta){ .location = 0u, .regid = 0x00u, .compmask = 0xfu };
    d->inputs[1] = (struct a7xx_vs_input_meta){ .location = 1u, .regid = 0x04u, .compmask = 0xfu };
    d->input_count = 2u;
    d->outputs[0] = (struct a7xx_vs_output_meta){ .slot = A7XX_VAR_POS, .regid = 0x00u, .compmask = 0xfu };
    d->outputs[1] = (struct a7xx_vs_output_meta){ .slot = (A7XX_VAR_VAR0 + 0), .regid = 0x04u, .compmask = 0xfu };
    d->output_count = 2u;
}

static const uint32_t vs_pos_uv_bin[32] = {
    0x00000000u, 0x03000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_vs_pos_uv_desc(struct a7xx_vs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 128u;
    d->full_regs = 2u; d->half_regs = 0u; d->branchstack = 0u;
    d->constlen_vec4 = 8u; d->merged_regs = true; d->early_preamble = false;
    d->vertexid_regid = 0xfcu; d->instanceid_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_vs_input_meta){ .location = 0u, .regid = 0x00u, .compmask = 0xfu };
    d->inputs[1] = (struct a7xx_vs_input_meta){ .location = 1u, .regid = 0x04u, .compmask = 0xfu };
    d->input_count = 2u;
    d->outputs[0] = (struct a7xx_vs_output_meta){ .slot = A7XX_VAR_POS, .regid = 0x00u, .compmask = 0xfu };
    d->outputs[1] = (struct a7xx_vs_output_meta){ .slot = (A7XX_VAR_VAR0 + 0), .regid = 0x04u, .compmask = 0xfu };
    d->output_count = 2u;
}

static const uint32_t vs_instanced_bin[32] = {
    0x00040000u, 0x40180900u, 0x00000000u, 0x03000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_vs_instanced_desc(struct a7xx_vs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 128u;
    d->full_regs = 3u; d->half_regs = 0u; d->branchstack = 0u;
    d->constlen_vec4 = 8u; d->merged_regs = true; d->early_preamble = false;
    d->vertexid_regid = 0xfcu; d->instanceid_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_vs_input_meta){ .location = 0u, .regid = 0x00u, .compmask = 0xfu };
    d->inputs[1] = (struct a7xx_vs_input_meta){ .location = 1u, .regid = 0x04u, .compmask = 0xfu };
    d->inputs[2] = (struct a7xx_vs_input_meta){ .location = 2u, .regid = 0x08u, .compmask = 0xfu };
    d->input_count = 3u;
    d->outputs[0] = (struct a7xx_vs_output_meta){ .slot = A7XX_VAR_POS, .regid = 0x00u, .compmask = 0xfu };
    d->outputs[1] = (struct a7xx_vs_output_meta){ .slot = (A7XX_VAR_VAR0 + 0), .regid = 0x08u, .compmask = 0xfu };
    d->output_count = 2u;
}

static const uint32_t vs_ui_quad_bin[32] = {
    0x00000000u, 0x03000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_vs_ui_quad_desc(struct a7xx_vs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 128u;
    d->full_regs = 4u; d->half_regs = 0u; d->branchstack = 0u;
    d->constlen_vec4 = 8u; d->merged_regs = true; d->early_preamble = false;
    d->vertexid_regid = 0xfcu; d->instanceid_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_vs_input_meta){ .location = 0u, .regid = 0x00u, .compmask = 0xfu };
    d->inputs[1] = (struct a7xx_vs_input_meta){ .location = 1u, .regid = 0x04u, .compmask = 0xfu };
    d->inputs[2] = (struct a7xx_vs_input_meta){ .location = 2u, .regid = 0x08u, .compmask = 0xfu };
    d->inputs[3] = (struct a7xx_vs_input_meta){ .location = 3u, .regid = 0x0cu, .compmask = 0xfu };
    d->input_count = 4u;
    d->outputs[0] = (struct a7xx_vs_output_meta){ .slot = A7XX_VAR_POS, .regid = 0x00u, .compmask = 0xfu };
    d->outputs[1] = (struct a7xx_vs_output_meta){ .slot = (A7XX_VAR_VAR0 + 0), .regid = 0x04u, .compmask = 0xfu };
    d->outputs[2] = (struct a7xx_vs_output_meta){ .slot = (A7XX_VAR_VAR0 + 1), .regid = 0x08u, .compmask = 0xfu };
    d->outputs[3] = (struct a7xx_vs_output_meta){ .slot = (A7XX_VAR_VAR0 + 2), .regid = 0x0cu, .compmask = 0xfu };
    d->output_count = 4u;
}

static const uint32_t fs_col_bin[32] = {
    0x00002000u, 0x47308b02u, 0x00000000u, 0x03000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_fs_col_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 128u;
    d->full_regs = 2u; d->half_regs = 0u; d->branchstack = 0u;
    d->constlen_vec4 = 0u; d->merged_regs = true; d->double_threadsize = false;
    d->early_preamble = false; d->prefetch_end_of_quad = false;
    d->prefetch_count = 0u;
    d->uses_bindless_tex = false; d->uses_bindless_samp = false; d->num_samp = 0u;
    d->total_in = 4u; d->fragcoord_compmask = 0x0u; d->frag_face = false;
    d->ij_regid[0] = 0x00u;
    d->ij_regid[1] = 0xfcu;
    d->ij_regid[2] = 0xfcu;
    d->ij_regid[3] = 0xfcu;
    d->ij_regid[4] = 0xfcu;
    d->ij_regid[5] = 0xfcu;
    d->ij_regid[6] = 0xfcu;
    d->coord_regid = 0xfcu; d->zwcoord_regid = 0xfcu;
    d->face_regid = 0xfcu; d->samp_id_regid = 0xfcu; d->smask_in_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 0), .inloc = 0u, .compmask = 0xfu, .regid = 0xfcu, .flat = false };
    d->input_count = 1u;
    d->mrt_regid[0] = 0x02u;
    d->mrt_regid[1] = 0xfcu;
    d->mrt_regid[2] = 0xfcu;
    d->mrt_regid[3] = 0xfcu;
    d->mrt_regid[4] = 0xfcu;
    d->mrt_regid[5] = 0xfcu;
    d->mrt_regid[6] = 0xfcu;
    d->mrt_regid[7] = 0xfcu;
    d->posz_regid = 0xfcu;
}

static const uint32_t fs_mrt2_bin[32] = {
    0x00002000u, 0x47308b02u, 0x40022802u, 0x40100006u,
    0x00000004u, 0x200cc007u, 0x00000003u, 0x200cc008u,
    0x00000005u, 0x200cc009u, 0x00000000u, 0x03000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_fs_mrt2_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 128u;
    d->full_regs = 3u; d->half_regs = 0u; d->branchstack = 0u;
    d->constlen_vec4 = 0u; d->merged_regs = true; d->double_threadsize = false;
    d->early_preamble = false; d->prefetch_end_of_quad = false;
    d->prefetch_count = 0u;
    d->uses_bindless_tex = false; d->uses_bindless_samp = false; d->num_samp = 0u;
    d->total_in = 4u; d->fragcoord_compmask = 0x0u; d->frag_face = false;
    d->ij_regid[0] = 0x00u;
    d->ij_regid[1] = 0xfcu;
    d->ij_regid[2] = 0xfcu;
    d->ij_regid[3] = 0xfcu;
    d->ij_regid[4] = 0xfcu;
    d->ij_regid[5] = 0xfcu;
    d->ij_regid[6] = 0xfcu;
    d->coord_regid = 0xfcu; d->zwcoord_regid = 0xfcu;
    d->face_regid = 0xfcu; d->samp_id_regid = 0xfcu; d->smask_in_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 0), .inloc = 0u, .compmask = 0xfu, .regid = 0xfcu, .flat = false };
    d->input_count = 1u;
    d->mrt_regid[0] = 0x02u;
    d->mrt_regid[1] = 0x06u;
    d->mrt_regid[2] = 0xfcu;
    d->mrt_regid[3] = 0xfcu;
    d->mrt_regid[4] = 0xfcu;
    d->mrt_regid[5] = 0xfcu;
    d->mrt_regid[6] = 0xfcu;
    d->mrt_regid[7] = 0xfcu;
    d->posz_regid = 0xfcu;
}

static const uint32_t fs_tex_bin[32] = {
    0x00000005u, 0x03820000u, 0x00000004u, 0x02820000u,
    0x00000002u, 0x204888f5u, 0x00000000u, 0x14021000u,
    0xe0000181u, 0xa0c89ffcu, 0x00002000u, 0x4f3080fcu,
    0x00000000u, 0x13000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_fs_tex_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 128u;
    d->full_regs = 2u; d->half_regs = 0u; d->branchstack = 1u;
    d->constlen_vec4 = 0u; d->merged_regs = true; d->double_threadsize = false;
    d->early_preamble = true; d->prefetch_end_of_quad = true;
    d->prefetch_count = 1u;
    d->prefetches[0] = (struct a7xx_fs_prefetch_meta){ .src = 0u, .samp_id = 2u, .tex_id = 1u, .samp_bindless_id = 0u, .tex_bindless_id = 0u, .dst = 2u, .wrmask = 0xfu, .half_precision = false, .bindless = true };
    d->uses_bindless_tex = true; d->uses_bindless_samp = true; d->num_samp = 0u;
    d->total_in = 2u; d->fragcoord_compmask = 0x0u; d->frag_face = false;
    d->ij_regid[0] = 0x00u;
    d->ij_regid[1] = 0xfcu;
    d->ij_regid[2] = 0xfcu;
    d->ij_regid[3] = 0xfcu;
    d->ij_regid[4] = 0xfcu;
    d->ij_regid[5] = 0xfcu;
    d->ij_regid[6] = 0xfcu;
    d->coord_regid = 0xfcu; d->zwcoord_regid = 0xfcu;
    d->face_regid = 0xfcu; d->samp_id_regid = 0xfcu; d->smask_in_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 0), .inloc = 0u, .compmask = 0xfu, .regid = 0xfcu, .flat = false };
    d->input_count = 1u;
    d->mrt_regid[0] = 0x02u;
    d->mrt_regid[1] = 0xfcu;
    d->mrt_regid[2] = 0xfcu;
    d->mrt_regid[3] = 0xfcu;
    d->mrt_regid[4] = 0xfcu;
    d->mrt_regid[5] = 0xfcu;
    d->mrt_regid[6] = 0xfcu;
    d->mrt_regid[7] = 0xfcu;
    d->posz_regid = 0xfcu;
}

static const uint32_t fs_tex_lod_bin[32] = {
    0x00000005u, 0x03820000u, 0x00000004u, 0x02820000u,
    0x00000002u, 0x204888f5u, 0x00000000u, 0x14021000u,
    0xe0000181u, 0xa0c89ffcu, 0x00002000u, 0x4f308a02u,
    0x00000002u, 0x204890f5u, 0x00000000u, 0x00000400u,
    0xe0000805u, 0xa1489f05u, 0x00000000u, 0x13000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_fs_tex_lod_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 128u;
    d->full_regs = 3u; d->half_regs = 0u; d->branchstack = 1u;
    d->constlen_vec4 = 0u; d->merged_regs = true; d->double_threadsize = false;
    d->early_preamble = true; d->prefetch_end_of_quad = false;
    d->prefetch_count = 0u;
    d->uses_bindless_tex = true; d->uses_bindless_samp = true; d->num_samp = 0u;
    d->total_in = 3u; d->fragcoord_compmask = 0x0u; d->frag_face = false;
    d->ij_regid[0] = 0x00u;
    d->ij_regid[1] = 0xfcu;
    d->ij_regid[2] = 0xfcu;
    d->ij_regid[3] = 0xfcu;
    d->ij_regid[4] = 0xfcu;
    d->ij_regid[5] = 0xfcu;
    d->ij_regid[6] = 0xfcu;
    d->coord_regid = 0xfcu; d->zwcoord_regid = 0xfcu;
    d->face_regid = 0xfcu; d->samp_id_regid = 0xfcu; d->smask_in_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 0), .inloc = 0u, .compmask = 0xfu, .regid = 0xfcu, .flat = false };
    d->input_count = 1u;
    d->mrt_regid[0] = 0x05u;
    d->mrt_regid[1] = 0xfcu;
    d->mrt_regid[2] = 0xfcu;
    d->mrt_regid[3] = 0xfcu;
    d->mrt_regid[4] = 0xfcu;
    d->mrt_regid[5] = 0xfcu;
    d->mrt_regid[6] = 0xfcu;
    d->mrt_regid[7] = 0xfcu;
    d->posz_regid = 0xfcu;
}

static const uint32_t fs_sdf_rounded_rect_bin[96] = {
    0x00002000u, 0x47300902u, 0x20042004u, 0x473c0a04u,
    0x20072007u, 0x47340008u, 0x200b200bu, 0x4734000cu,
    0x20082008u, 0x47340009u, 0x20092009u, 0x473c890au,
    0xbf000000u, 0x204cc007u, 0x00000008u, 0x80100008u,
    0x00042803u, 0x4070000du, 0x00052803u, 0x4070000eu,
    0x00070003u, 0x40100003u, 0x00070002u, 0x40100002u,
    0x0000800du, 0x40d0000du, 0x0000800eu, 0x40d0000eu,
    0x00008003u, 0x40d00003u, 0x00008002u, 0x40d00002u,
    0x40060004u, 0x40100004u, 0x40060005u, 0x40100005u,
    0x80040002u, 0x63868002u, 0x80050003u, 0x63870003u,
    0x3f000000u, 0x204cc010u, 0x28000002u, 0x4050000fu,
    0x00030002u, 0x40500002u, 0x28000003u, 0x40500803u,
    0x28000002u, 0x40300002u, 0x00030003u, 0x40700803u,
    0x0003800fu, 0x6387880fu, 0x00000000u, 0x00000100u,
    0x0000000fu, 0x80d0000fu, 0x0002000fu, 0x4018100fu,
    0x4006000fu, 0x4018000fu, 0x0010c00fu, 0x6384040fu,
    0x000f000cu, 0x40780014u, 0x00140009u, 0x40700a11u,
    0x00000000u, 0x03000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_fs_sdf_rounded_rect_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 384u;
    d->full_regs = 6u; d->half_regs = 0u; d->branchstack = 0u;
    d->constlen_vec4 = 0u; d->merged_regs = true; d->double_threadsize = false;
    d->early_preamble = false; d->prefetch_end_of_quad = false;
    d->prefetch_count = 0u;
    d->uses_bindless_tex = false; d->uses_bindless_samp = false; d->num_samp = 0u;
    d->total_in = 12u; d->fragcoord_compmask = 0x0u; d->frag_face = false;
    d->ij_regid[0] = 0x00u;
    d->ij_regid[1] = 0xfcu;
    d->ij_regid[2] = 0xfcu;
    d->ij_regid[3] = 0xfcu;
    d->ij_regid[4] = 0xfcu;
    d->ij_regid[5] = 0xfcu;
    d->ij_regid[6] = 0xfcu;
    d->coord_regid = 0xfcu; d->zwcoord_regid = 0xfcu;
    d->face_regid = 0xfcu; d->samp_id_regid = 0xfcu; d->smask_in_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 0), .inloc = 0u, .compmask = 0xfu, .regid = 0xfcu, .flat = false };
    d->inputs[1] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 1), .inloc = 4u, .compmask = 0xfu, .regid = 0xfcu, .flat = true };
    d->inputs[2] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 2), .inloc = 8u, .compmask = 0xfu, .regid = 0xfcu, .flat = true };
    d->input_count = 3u;
    d->mrt_regid[0] = 0x11u;
    d->mrt_regid[1] = 0xfcu;
    d->mrt_regid[2] = 0xfcu;
    d->mrt_regid[3] = 0xfcu;
    d->mrt_regid[4] = 0xfcu;
    d->mrt_regid[5] = 0xfcu;
    d->mrt_regid[6] = 0xfcu;
    d->mrt_regid[7] = 0xfcu;
    d->posz_regid = 0xfcu;
}

static const uint32_t fs_gauss_blur_bin[192] = {
    0x00000019u, 0x03820000u, 0x00000018u, 0x02820000u,
    0xc0800000u, 0x204cc0c4u, 0xc0400000u, 0x204cc0c5u,
    0xc0000000u, 0x204cc0c6u, 0x40400000u, 0x204cc0c7u,
    0x00000002u, 0x204888f5u, 0x00000000u, 0x00001000u,
    0xe0000181u, 0xa0c89ffcu, 0x00000000u, 0x00001000u,
    0x00c7b900u, 0xc02600c0u, 0x00c400c0u, 0x507019c8u,
    0x00c500c0u, 0x407009cau, 0x280300c0u, 0x407009ceu,
    0x00c600c0u, 0x407009ccu, 0x280b00c0u, 0x407000d2u,
    0x00c700c0u, 0x407009d0u, 0x280b00c1u, 0x407000d3u,
    0x00000010u, 0x204888f5u, 0x00000000u, 0x00001000u,
    0x04800190u, 0xc7060000u, 0x04800198u, 0xc7060004u,
    0x048001a0u, 0xc7060008u, 0x00c78100u, 0xc0360003u,
    0x00000000u, 0x14021000u, 0x00002000u, 0x4f308906u,
    0x00000002u, 0x204880f5u, 0x10040006u, 0x4018090eu,
    0x50100006u, 0x40100015u, 0x50110007u, 0x4010001au,
    0x10020006u, 0x4018090bu, 0x10000006u, 0x40180909u,
    0xe000001du, 0xa0c89f1du, 0x10100006u, 0x40180921u,
    0x0000001au, 0xe4450016u, 0xe000002bu, 0xa0c89f24u,
    0x10060006u, 0x40100023u, 0xe0000017u, 0xa0c89f16u,
    0x10070007u, 0x40100028u, 0x10080006u, 0x40100029u,
    0xe0000013u, 0xa0c89f10u, 0x10090007u, 0x4010002au,
    0x100a0006u, 0x40100006u, 0xe0000043u, 0xa0c89f2bu,
    0x100b0007u, 0x40100007u, 0x3d5d67c9u, 0x204cc008u,
    0x00000000u, 0x00001000u, 0x00000028u, 0xe4450024u,
    0xe0000047u, 0xa0c89f09u, 0x3c84d7dfu, 0x204cc00du,
    0x3df914c2u, 0x204cc014u, 0x3e4743ceu, 0x204cc01bu,
    0x3e6879c6u, 0x204cc01cu, 0x00000020u, 0x300cc000u,
    0xe0000053u, 0xa0c89f20u, 0x00000027u, 0x200cc001u,
    0x00000000u, 0x00001000u, 0xe000000du, 0xa0c89f27u,
    0x00080016u, 0x40700016u, 0x00080017u, 0x40700017u,
    0x00080018u, 0x40700018u, 0x00080019u, 0x40700019u,
    0x0016000du, 0x63880010u, 0x0017000du, 0x63888011u,
    0x0018000du, 0x63890012u, 0x0019000du, 0x63898013u,
    0x00100014u, 0x638e801du, 0x00110014u, 0x638f001eu,
    0x00120014u, 0x638f801fu, 0x00130014u, 0x63800000u,
    0x001d001bu, 0x63920024u, 0x001e001bu, 0x63928025u,
    0x001f001bu, 0x63930026u, 0x0000001bu, 0x63808001u,
    0x0024001cu, 0x63810002u, 0x0025001cu, 0x63818003u,
    0x0026001cu, 0x63820004u, 0x0002001bu, 0x6395802bu,
    0x0001001cu, 0x6382801cu, 0x0003001bu, 0x6396002cu,
    0x0004001bu, 0x6396802du, 0x002b0014u, 0x63848009u,
    0x001c001bu, 0x6397001bu, 0x002c0014u, 0x6385000au,
    0x002d0014u, 0x6385800bu, 0x00090008u, 0x73900020u,
    0x001b0014u, 0x63860014u, 0x000a0008u, 0x63908021u,
    0x000b0008u, 0x63910022u, 0x00140008u, 0x63918023u,
    0x2020800du, 0x6393830eu, 0x00000000u, 0x03000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_fs_gauss_blur_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 768u;
    d->full_regs = 12u; d->half_regs = 0u; d->branchstack = 1u;
    d->constlen_vec4 = 8u; d->merged_regs = true; d->double_threadsize = false;
    d->early_preamble = true; d->prefetch_end_of_quad = false;
    d->prefetch_count = 1u;
    d->prefetches[0] = (struct a7xx_fs_prefetch_meta){ .src = 0u, .samp_id = 2u, .tex_id = 1u, .samp_bindless_id = 0u, .tex_bindless_id = 0u, .dst = 2u, .wrmask = 0xfu, .half_precision = false, .bindless = true };
    d->uses_bindless_tex = true; d->uses_bindless_samp = true; d->uses_bindless_ubo = true; d->num_samp = 1u;
    d->total_in = 4u; d->fragcoord_compmask = 0x0u; d->frag_face = false; d->uses_fb_fetch = false;
    d->ij_regid[0] = 0x00u; d->ij_regid[1] = 0xfcu; d->ij_regid[2] = 0xfcu;
    d->ij_regid[3] = 0xfcu; d->ij_regid[4] = 0xfcu; d->ij_regid[5] = 0xfcu; d->ij_regid[6] = 0xfcu;
    d->coord_regid = 0xfcu; d->zwcoord_regid = 0xfcu;
    d->face_regid = 0xfcu; d->samp_id_regid = 0xfcu; d->smask_in_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 0), .inloc = 0u, .compmask = 0x3u, .regid = 0xfcu, .flat = false };
    d->input_count = 1u;
    d->mrt_regid[0] = 0x0eu;
    d->mrt_regid[1] = 0xfcu;
    d->mrt_regid[2] = 0xfcu;
    d->mrt_regid[3] = 0xfcu;
    d->mrt_regid[4] = 0xfcu;
    d->mrt_regid[5] = 0xfcu;
    d->mrt_regid[6] = 0xfcu;
    d->mrt_regid[7] = 0xfcu;
    d->posz_regid = 0xfcu;
}

static const uint32_t fs_fbfetch_bindless_bin[96] = {
    0x00000007u, 0x03820000u, 0x00000006u, 0x02820000u,
    0x00000000u, 0x204888f5u, 0x0063c000u, 0xc02600fcu,
    0x00000000u, 0x00001000u, 0x00c78100u, 0xc0360003u,
    0x00000000u, 0x14021000u, 0x20042004u, 0x4f340007u,
    0x00002000u, 0x4730890eu, 0x000fffffu, 0x204cc0c0u,
    0x0000ffffu, 0x204cc0c1u, 0x00c01000u, 0x439000c2u,
    0x00c11001u, 0x439000c3u, 0x3d800000u, 0x204cc008u,
    0x00000002u, 0x200c4902u, 0x0000000cu, 0x2008c009u,
    0x00080002u, 0x40700902u, 0x00000004u, 0x204880f5u,
    0x00000002u, 0x20054902u, 0x00c01002u, 0x439000c0u,
    0x00c11003u, 0x439808c1u, 0x00000000u, 0x00000100u,
    0x00000007u, 0xe4450304u, 0x00000009u, 0xe4450005u,
    0x00000000u, 0xe45500a0u, 0x00000000u, 0xe45500a1u,
    0xb4100005u, 0xa08a9f0au, 0x000000c2u, 0x200cd010u,
    0x000000c3u, 0x200cc012u, 0x000000c0u, 0x200cc011u,
    0x000000c1u, 0x200cc013u, 0x00000000u, 0x00000200u,
    0x00000012u, 0xe4450011u, 0x2208001du, 0xa0c89f14u,
    0x00000000u, 0x00000100u, 0x00000013u, 0xe4450012u,
    0x2228001du, 0xa0c89f00u, 0x00000014u, 0x50180b14u,
    0x28010014u, 0x40700b14u, 0x10050014u, 0x40700b14u,
    0x20149004u, 0x63850304u, 0x00000000u, 0x03000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};
static inline void fill_fs_fbfetch_bindless_desc(struct a7xx_fs_desc *d, struct m2a_bo *bo, uint64_t off) {
    memset(d, 0, sizeof(*d));
    d->shader_bo = bo; d->shader_offset = off; d->shader_bytes = 384u;
    d->full_regs = 6u; d->half_regs = 0u; d->branchstack = 1u;
    d->constlen_vec4 = 4u; d->merged_regs = true; d->double_threadsize = false;
    d->early_preamble = true; d->prefetch_end_of_quad = false;
    d->prefetch_count = 0u;
    d->uses_bindless_tex = true; d->uses_bindless_samp = true; d->uses_bindless_ubo = true; d->num_samp = 1u;
    d->total_in = 8u; d->fragcoord_compmask = 0x3u; d->frag_face = false; d->uses_fb_fetch = true;
    d->ij_regid[0] = 0x00u; d->ij_regid[1] = 0xfcu; d->ij_regid[2] = 0xfcu;
    d->ij_regid[3] = 0xfcu; d->ij_regid[4] = 0xfcu; d->ij_regid[5] = 0xfcu; d->ij_regid[6] = 0xfcu;
    d->coord_regid = 0x02u; d->zwcoord_regid = 0xfcu;
    d->face_regid = 0xfcu; d->samp_id_regid = 0x0cu; d->smask_in_regid = 0xfcu;
    d->inputs[0] = (struct a7xx_fs_input_meta){ .slot = (A7XX_VAR_VAR0 + 0), .inloc = 0u, .compmask = 0x3u, .regid = 0xfcu, .flat = false };
    d->inputs[1] = (struct a7xx_fs_input_meta){ .slot = A7XX_VAR_LAYER, .inloc = 4u, .compmask = 0x1u, .regid = 0xfcu, .flat = true };
    d->input_count = 2u;
    d->mrt_regid[0] = 0x04u;
    d->mrt_regid[1] = 0xfcu;
    d->mrt_regid[2] = 0xfcu;
    d->mrt_regid[3] = 0xfcu;
    d->mrt_regid[4] = 0xfcu;
    d->mrt_regid[5] = 0xfcu;
    d->mrt_regid[6] = 0xfcu;
    d->mrt_regid[7] = 0xfcu;
    d->posz_regid = 0xfcu;
}

#endif
