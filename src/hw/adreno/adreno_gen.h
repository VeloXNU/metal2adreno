/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno generation abstraction (caps + ops vtable) decoupling A7xx and A8xx. */
#ifndef M2A_ADRENO_GEN_H
#define M2A_ADRENO_GEN_H

#include "m2a/m2a.h"

#ifdef __cplusplus
extern "C" {
#endif

struct m2a_cs;
struct a7xx_gmem_config;

struct adreno_tex_pack_params {
    uint64_t base_addr;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t pitch;
    uint32_t pitchalign_val;
    uint32_t hw_fmt;
    uint32_t hw_type;
    uint32_t tile_mode;
    uint32_t eff_swap;
    uint32_t swiz[4];
    uint32_t samples_log2;
    uint32_t mip_levels;
    uint32_t mip_lvls_enc;
    uint64_t layer_size;
    uint32_t min_level_size0;
    bool     is_3d;
    bool     is_srgb;
    bool     is_mutable;
    bool     tile_all;
    bool     is_storage;
    bool     has_ubwc;
    uint64_t ubwc_addr;
    uint32_t ubwc_pitch;
    uint64_t ubwc_layer_size;
    uint32_t ubwc_logw;
    uint32_t ubwc_logh;
    float    lod_clamp;
};

struct adreno_samp_pack_params {
    uint32_t mag_filter;
    uint32_t min_filter;
    uint32_t mip_filter;
    uint32_t wrap_s;
    uint32_t wrap_t;
    uint32_t wrap_r;
    uint32_t aniso;
    int32_t  bias_fx;
    uint32_t min_lod;
    uint32_t max_lod;
    bool     compare_enable;
    uint32_t compare_op;
    bool     unnormalized_coords;
    uint32_t border_color_idx;
};

struct adreno_gen_caps {
    enum m2a_hw_gen gen;
    uint32_t        max_gmem_bytes;
    uint32_t        tile_max_w;
    uint32_t        tile_max_h;
    uint32_t        sp_tp_mode_cntl;
    uint32_t        max_fs_prefetch;
    uint32_t        gras_sc_cntl_overlap_base;
    bool            force_split_auto_binning;
    bool            has_auto_hw_binning;
    bool            has_gmem_overlap;
    bool            has_ubwc;
    bool            gmem_tile2_uses_base_iova;
    bool            need_wfi_after_gmem_ccu_clean;
    bool            has_sp_float_cntl;
    bool            has_bicubic_weights_in_rp;
    bool            has_rb_88f0_8e09;
    bool            has_rb_8e06;
    bool            has_sp_tp_sample_config;
    bool            has_gpu750_vpc_magic;
    bool            force_thread128_compute;
    bool            implicit_fragface_ij_linear;
    bool            gras_cntl_fragface_bits;
};

struct adreno_gen_ops {
    struct adreno_gen_caps caps;

    uint32_t (*remap_reg)(uint32_t reg);
    uint32_t (*encode_set_marker)(uint32_t mode_flags);
    uint32_t (*encode_vsc_bin_size)(uint32_t bin_w, uint32_t bin_h);

    void (*emit_sysmem_ccu_cntl)(struct m2a_cs *cs, const struct m2a_chip_info *chip);
    void (*emit_gmem_ccu_cntl)(struct m2a_cs *cs, const struct a7xx_gmem_config *cfg);
    void (*compute_gmem_budget)(uint32_t total_gmem, uint32_t num_ccu,
                                uint32_t *out_vpc_per_ccu, uint32_t *out_vpc_base,
                                uint32_t *out_ccu_offset, uint32_t *out_usable);
    void (*emit_bin_control)(struct m2a_cs *cs, uint32_t bin_w, uint32_t bin_h, bool binning_pass);
    void (*emit_rb_z_clamp)(struct m2a_cs *cs, uint32_t zmin, uint32_t zmax);

    void (*emit_rp_inval_all)(struct m2a_cs *cs);
    void (*emit_cs_inval_state)(struct m2a_cs *cs);
    void (*emit_inval_tpl1_bindless)(struct m2a_cs *cs);
    void (*emit_cs_bindless_inval)(struct m2a_cs *cs, uint32_t active_sets);
    void (*emit_gfx_bindless_inval)(struct m2a_cs *cs);

    m2a_status_t (*emit_cso_blob)(struct m2a_cs *cs, const uint32_t *blob, uint32_t dwords);

    void (*pack_ibo_buf_desc64)(uint32_t out_dwords[16], uint64_t iova,
                                uint64_t size_bytes, uint32_t elem_bytes);
    void (*pack_tex_memobj)(uint32_t out_dwords[16], const struct adreno_tex_pack_params *p);
    void (*pack_tex_samp16)(uint32_t out_dwords[4], const struct adreno_samp_pack_params *s);

    void (*encode_a2d_unaligned_src)(uint64_t src_va, uint32_t cpp, uint32_t tex_type_img_buf,
                                     uint64_t *out_aligned_va, uint32_t *out_src_cntl,
                                     uint32_t *out_x_off);
};

const struct adreno_gen_ops *m2a_a7xx_gen_ops(void);
const struct adreno_gen_ops *m2a_a8xx_gen_ops(void);
const struct adreno_gen_ops *adreno_gen_ops_for_chip(const struct m2a_chip_info *chip);

#ifdef __cplusplus
}
#endif

#endif /* M2A_ADRENO_GEN_H */
