#include "m2a_kgsl_pack.h"
#include "m2a_diff_pack_fmt.h"

#include "hw/a7xx/a7xx_bindless.h"
#include "hw/a7xx/a7xx_blit.h"
#include "hw/a7xx/a7xx_pipeline.h"
#include "hw/a7xx/a7xx_pm4.h"
#include "hw/a7xx/a7xx_render.h"
#include "hw/a7xx/a7xx_texture.h"
#include "m2a/m2a_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t
pack_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void *
pack_map_ro(const char *path, size_t *out_size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return NULL;
    }
    *out_size = (size_t)st.st_size;
    void *p = mmap(NULL, *out_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}

static m2a_status_t
alloc_upload_bo(struct m2a_device *dev, uint64_t bytes, uint32_t flags,
                const void *data, struct m2a_bo **out_bo)
{
    uint64_t alloc_sz = bytes < 4096ULL ? 4096ULL : ((bytes + 4095ULL) & ~4095ULL);
    m2a_status_t st = m2a_bo_alloc(dev, alloc_sz, flags, false, out_bo);
    if (st != M2A_OK) {
        return st;
    }
    void *ptr = m2a_bo_cpu_map(*out_bo);
    if (!ptr) {
        m2a_bo_release(*out_bo);
        *out_bo = NULL;
        return M2A_ERR_IO;
    }
    if (data && bytes > 0ULL) {
        memcpy(ptr, data, (size_t)bytes);
    } else {
        memset(ptr, 0, (size_t)alloc_sz);
    }
    m2a_bo_sync_cache(*out_bo, 0ULL, alloc_sz, M2A_CACHE_CLEAN);
    return M2A_OK;
}

static uint32_t
fmt_bpp(uint32_t fmt)
{
    const struct a7xx_format_hw_info *fi = a7xx_get_format_info((enum a7xx_pixel_format)fmt);
    return (fi && fi->cpp) ? fi->cpp : 4u;
}

static m2a_status_t
upload_pack_tex(struct m2a_device *dev, const struct m2a_chip_info *chip,
                const struct m2a_pack_tex *pt, const uint8_t *payload,
                struct a7xx_tex_layout *out_l, struct m2a_bo **out_bo)
{
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = (enum a7xx_pixel_format)pt->format;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = pt->width ? pt->width : 1u;
    td.height = pt->height ? pt->height : 1u;
    td.depth = 1u;
    td.mip_levels = pt->mip_levels ? pt->mip_levels : 1u;
    td.array_layers = 1u;
    td.samples = pt->samples ? pt->samples : 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;

    m2a_status_t st = a7xx_tex_layout_init(out_l, &td, chip);
    if (st != M2A_OK) {
        return st;
    }
    st = m2a_bo_alloc(dev, out_l->total_size < 4096ULL ? 4096ULL : out_l->total_size,
                      M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, out_bo);
    if (st != M2A_OK) {
        return st;
    }
    uint8_t *dst = (uint8_t *)m2a_bo_cpu_map(*out_bo);
    memset(dst, 0, (size_t)out_l->total_size);
    uint32_t bpp = fmt_bpp(pt->format);
    if (pt->data_bytes > 0ULL && payload) {
        const uint8_t *src_base = payload + pt->data_payload_off;
        for (uint32_t m = 0u; m < td.mip_levels && m < 12u; m++) {
            uint32_t mw = td.width >> m;
            uint32_t mh = td.height >> m;
            if (mw == 0u) mw = 1u;
            if (mh == 0u) mh = 1u;
            uint32_t pitch = a7xx_tex_mip_pitch(out_l, m);
            uint64_t dst_off = a7xx_tex_surface_offset(out_l, m, 0u);
            const uint8_t *msrc = src_base + pt->mip_offsets[m];
            size_t row_bytes = (size_t)mw * bpp;
            for (uint32_t y = 0u; y < mh; y++) {
                memcpy(dst + dst_off + (size_t)y * pitch,
                       msrc + (size_t)y * row_bytes,
                       row_bytes);
            }
        }
    }
    m2a_bo_sync_cache(*out_bo, 0ULL, out_l->total_size, M2A_CACHE_CLEAN);
    return M2A_OK;
}

static void
fill_sampler_desc(const struct m2a_pack_sampler *s, struct a7xx_sampler_desc *out)
{
    memset(out, 0, sizeof(*out));
    out->mag_filter = s->mag_linear ? A7XX_TEX_FILTER_LINEAR : A7XX_TEX_FILTER_NEAREST;
    out->min_filter = s->min_linear ? A7XX_TEX_FILTER_LINEAR : A7XX_TEX_FILTER_NEAREST;
    out->mip_filter = (s->mip_filter == 2u) ? A7XX_MIPFILTER_LINEAR :
                      (s->mip_filter == 1u) ? A7XX_MIPFILTER_NEAREST : A7XX_MIPFILTER_NONE;
    enum a7xx_tex_wrap ws = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    if (s->wrap_s == 0u) ws = A7XX_TEX_WRAP_REPEAT;
    else if (s->wrap_s == 2u) ws = A7XX_TEX_WRAP_MIRROR_REPEAT;
    else if (s->wrap_s == 3u) ws = A7XX_TEX_WRAP_CLAMP_TO_BORDER;
    enum a7xx_tex_wrap wt = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    if (s->wrap_t == 0u) wt = A7XX_TEX_WRAP_REPEAT;
    else if (s->wrap_t == 2u) wt = A7XX_TEX_WRAP_MIRROR_REPEAT;
    else if (s->wrap_t == 3u) wt = A7XX_TEX_WRAP_CLAMP_TO_BORDER;
    out->wrap_s = ws;
    out->wrap_t = wt;
    out->wrap_r = wt;
    out->max_aniso = 1u;
    out->max_lod = s->max_lod;
    out->unnormalized_coords = (s->pixel_coord != 0u);
}

static void
fill_vs_desc(const struct m2a_pack_shader *sh, struct m2a_bo *shader_bo, uint64_t off,
             struct a7xx_vs_desc *out)
{
    memset(out, 0, sizeof(*out));
    out->shader_bo = shader_bo;
    out->shader_offset = off;
    out->shader_bytes = sh->code_bytes;
    out->full_regs = sh->full_regs;
    out->half_regs = sh->half_regs;
    out->branchstack = sh->branchstack;
    out->constlen_vec4 = sh->constlen;
    out->merged_regs = true;
    out->early_preamble = (sh->flags & M2A_PSF_EARLY_PREAMBLE) != 0u;
    out->uses_bindless_tex = sh->num_textures > 0u;
    out->uses_bindless_samp = sh->num_samplers > 0u || sh->num_textures > 0u;
    out->uses_bindless_ibo = (sh->num_ssbos + sh->num_images) > 0u;
    out->uses_bindless_ubo = sh->num_ubos > 0u;
    out->num_samp = sh->num_samplers;
    out->vertexid_regid = sh->vertexid_regid;
    out->instanceid_regid = sh->instanceid_regid;

    uint32_t ic = 0u;
    for (uint32_t i = 0u; i < sh->inputs_count && ic < M2A_A7XX_MAX_VERTEX_ATTRS; i++) {
        if (sh->inputs[i].sysval) continue;
        out->inputs[ic++] = (struct a7xx_vs_input_meta){
            .location = sh->inputs[i].slot,
            .regid    = sh->inputs[i].regid,
            .compmask = sh->inputs[i].compmask ? sh->inputs[i].compmask : 0xfu,
        };
    }
    out->input_count = ic;

    uint32_t oc = 0u;
    for (uint32_t i = 0u; i < sh->outputs_count && oc < M2A_A7XX_MAX_VARYINGS; i++) {
        out->outputs[oc++] = (struct a7xx_vs_output_meta){
            .slot     = sh->outputs[i].slot,
            .regid    = sh->outputs[i].regid,
            .compmask = sh->outputs[i].compmask ? sh->outputs[i].compmask : 0xfu,
        };
    }
    out->output_count = oc;

    uint32_t im = sh->imm_dwords > M2A_A7XX_MAX_IMMEDIATES ? M2A_A7XX_MAX_IMMEDIATES : sh->imm_dwords;
    out->immediate_dwords = im;
    out->immediates_dst_vec4 = sh->imm_dst_vec4;
    if (im > 0u) memcpy(out->immediates, sh->immediates, im * sizeof(uint32_t));
}

static void
fill_fs_desc(const struct m2a_pack_shader *sh, struct m2a_bo *shader_bo, uint64_t off,
             struct a7xx_fs_desc *out)
{
    memset(out, 0, sizeof(*out));
    out->shader_bo = shader_bo;
    out->shader_offset = off;
    out->shader_bytes = sh->code_bytes;
    out->full_regs = sh->full_regs;
    out->half_regs = sh->half_regs;
    out->branchstack = sh->branchstack;
    out->constlen_vec4 = sh->constlen;
    out->merged_regs = true;
    out->double_threadsize = (sh->flags & M2A_PSF_DOUBLE_THREADSIZE) != 0u;
    out->early_preamble = (sh->flags & M2A_PSF_EARLY_PREAMBLE) != 0u;
    out->prefetch_end_of_quad = (sh->flags & M2A_PSF_PREFETCH_EOQ) != 0u;
    out->need_full_quad = (sh->flags & M2A_PSF_NEED_FULL_QUAD) != 0u;
    out->need_pixlod = (sh->flags & M2A_PSF_NEED_PIXLOD) != 0u;
    out->uses_bindless_tex = sh->num_textures > 0u;
    out->uses_bindless_samp = sh->num_samplers > 0u || sh->num_textures > 0u;
    out->uses_bindless_ibo = (sh->num_ssbos + sh->num_images) > 0u;
    out->uses_bindless_ubo = sh->num_ubos > 0u;
    out->num_samp = sh->num_samplers;
    out->total_in = sh->total_in;
    for (uint32_t i = 0u; i < 7u; i++) out->ij_regid[i] = sh->ij_regid[i];
    out->coord_regid = sh->coord_regid;
    out->zwcoord_regid = sh->zwcoord_regid;
    out->face_regid = sh->face_regid;
    out->samp_id_regid = sh->samp_id_regid;
    out->smask_in_regid = sh->smask_in_regid;
    out->fragcoord_compmask = sh->fragcoord_compmask;
    out->frag_face = (sh->flags & M2A_PSF_FRAG_FACE) != 0u;
    out->uses_fb_fetch = (sh->flags & M2A_PSF_USES_FBFETCH) != 0u;
    out->mrt_half_mask = sh->mrt_half_mask;
    out->posz_regid = sh->posz_regid;

    uint32_t pc = sh->num_sampler_prefetch > 4u ? 4u : sh->num_sampler_prefetch;
    out->prefetch_count = pc;
    for (uint32_t i = 0u; i < pc; i++) {
        out->prefetches[i] = (struct a7xx_fs_prefetch_meta){
            .src              = sh->prefetches[i].src,
            .samp_id          = sh->prefetches[i].samp_id,
            .tex_id           = sh->prefetches[i].tex_id,
            .samp_bindless_id = sh->prefetches[i].samp_bindless_id,
            .tex_bindless_id  = sh->prefetches[i].tex_bindless_id,
            .dst              = sh->prefetches[i].dst,
            .wrmask           = sh->prefetches[i].wrmask,
            .half_precision   = sh->prefetches[i].half_precision != 0u,
            .bindless         = sh->prefetches[i].bindless != 0u,
        };
    }

    uint32_t ic = 0u;
    for (uint32_t i = 0u; i < sh->inputs_count && ic < M2A_A7XX_MAX_VARYINGS; i++) {
        if (sh->inputs[i].sysval) continue;
        out->inputs[ic++] = (struct a7xx_fs_input_meta){
            .slot     = sh->inputs[i].slot,
            .inloc    = sh->inputs[i].inloc,
            .compmask = sh->inputs[i].compmask ? sh->inputs[i].compmask : 0xfu,
            .regid    = sh->inputs[i].regid,
            .flat     = sh->inputs[i].flat != 0u,
        };
    }
    out->input_count = ic;

    for (uint32_t m = 0u; m < M2A_A7XX_MAX_MRTS; m++) {
        out->mrt_regid[m] = M2A_A7XX_REG_INVALID;
    }
    for (uint32_t i = 0u; i < sh->outputs_count; i++) {
        uint8_t slot = sh->outputs[i].slot;
        if (slot < M2A_A7XX_MAX_MRTS) {
            out->mrt_regid[slot] = sh->outputs[i].regid;
            uint32_t alias_mask = sh->outputs[i].bary;
            if (alias_mask == 0u && sh->outputs[i].regid == M2A_A7XX_REG_INVALID) {
                alias_mask = sh->outputs[i].compmask;
            }
            if (alias_mask != 0u) {
                out->aliased_components |= ((alias_mask & 0xfu) << (slot * 4u));
            }
        }
    }

    uint32_t im = sh->imm_dwords > M2A_A7XX_MAX_IMMEDIATES ? M2A_A7XX_MAX_IMMEDIATES : sh->imm_dwords;
    out->immediate_dwords = im;
    out->immediates_dst_vec4 = sh->imm_dst_vec4;
    if (im > 0u) memcpy(out->immediates, sh->immediates, im * sizeof(uint32_t));
}

struct pack_tex_obj {
    struct a7xx_tex_layout layout;
    struct m2a_bo         *bo;
};

struct out_pack_buf {
    struct m2a_out_entry *entries;
    uint32_t              count;
    uint32_t              cap;
    uint8_t              *payload;
    uint64_t              payload_size;
    uint64_t              payload_cap;
};

static void
out_pack_append(struct out_pack_buf *op, const struct m2a_pack_case *c,
                const void *bytes, uint32_t byte_len, uint32_t status, uint64_t ns)
{
    if (op->count == op->cap) {
        op->cap = op->cap ? op->cap * 2u : 128u;
        op->entries = realloc(op->entries, (size_t)op->cap * sizeof(*op->entries));
    }
    uint64_t off = op->payload_size;
    uint64_t need = off + byte_len;
    if (need > op->payload_cap) {
        uint64_t nc = op->payload_cap ? op->payload_cap * 2ULL : (1024ULL * 1024ULL);
        while (nc < need) nc *= 2ULL;
        op->payload = realloc(op->payload, (size_t)nc);
        op->payload_cap = nc;
    }
    if (byte_len > 0u) {
        if (bytes) memcpy(op->payload + off, bytes, byte_len);
        else memset(op->payload + off, 0, byte_len);
    }
    op->payload_size = need;

    struct m2a_out_entry *e = &op->entries[op->count++];
    memset(e, 0, sizeof(*e));
    snprintf(e->id, sizeof(e->id), "%s", c->id);
    e->out_format = c->out_format;
    e->width = c->out_width;
    e->height = c->out_height;
    e->bytes = byte_len;
    e->status = status;
    e->gpu_time_ns = ns;
    e->payload_off = off;
}

struct pack_pvtmem_cfg {
    struct m2a_bo *bo;
    uint32_t per_fiber;
    uint32_t per_sp;
};

static uint32_t
next_pow2_u32(uint32_t v)
{
    uint32_t p = 1u;
    while (p < v && p < 0x80000000u) p <<= 1;
    return p;
}

static m2a_status_t
alloc_pvtmem_bo(struct m2a_device *dev, uint32_t pvtmem_bytes, struct pack_pvtmem_cfg *out)
{
    memset(out, 0, sizeof(*out));
    uint32_t aligned = (pvtmem_bytes + 511u) & ~511u;
    if (aligned < 512u) aligned = 512u;
    uint32_t per_fiber = next_pow2_u32(aligned);
    /* Adreno 750: fibers_per_sp = 4096 (128 * 2 * 16), num_sp_cores = 6. */
    uint32_t fibers_per_sp = 4096u;
    uint32_t num_sp = 6u;
    uint32_t per_sp = (per_fiber * fibers_per_sp + 4095u) & ~4095u;
    uint64_t total = (uint64_t)num_sp * (uint64_t)per_sp;
    m2a_status_t st = m2a_bo_alloc(dev, total, M2A_BO_GPU_READ_WRITE, false, &out->bo);
    if (st != M2A_OK) return st;
    out->per_fiber = per_fiber;
    out->per_sp = per_sp;
    return M2A_OK;
}

static void
emit_gfx_pvtmem(struct m2a_cs *cs, struct m2a_cmdbuf *cb,
                const struct m2a_pack_shader *sh, const struct pack_pvtmem_cfg *pvt,
                bool is_fs)
{
    if (!sh || sh->pvtmem_bytes == 0u || !pvt || !pvt->bo) return;
    if (cb) m2a_cmdbuf_attach_bo(cb, pvt->bo);
    uint32_t param = (pvt->per_fiber >> 9) & 0xffu;
    uint32_t per_wave = (sh->flags & M2A_PSF_PVTMEM_PER_WAVE) ? (1u << 31) : 0u;
    uint32_t sz_reg = ((pvt->per_sp >> 12) & 0x3ffffu) | per_wave;
    uint32_t hw_stk = (pvt->per_sp >> 11) & 0x7ffffu;
    if (!m2a_cs_reserve(cs, 8u)) return;
    if (is_fs) {
        m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_FS_PVT_MEM_PARAM, 4u);
        m2a_cs_emit(cs, param);
        m2a_cs_emit64(cs, pvt->bo->iova);
        m2a_cs_emit(cs, sz_reg);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_FS_PVT_MEM_HW_STACK_OFFSET, hw_stk);
    } else {
        m2a_cs_pkt4(cs, M2A_REG_A7XX_SP_VS_PVT_MEM_PARAM, 4u);
        m2a_cs_emit(cs, param);
        m2a_cs_emit64(cs, pvt->bo->iova);
        m2a_cs_emit(cs, sz_reg);
        m2a_cs_write_reg32(cs, M2A_REG_A7XX_SP_VS_PVT_MEM_HW_STACK_OFFSET, hw_stk);
    }
}

static void
patch_cs_pvtmem(struct m2a_cs *cs, struct m2a_cmdbuf *cb,
                const struct m2a_pack_shader *sh, const struct pack_pvtmem_cfg *pvt)
{
    if (!sh || sh->pvtmem_bytes == 0u || !pvt || !pvt->bo) return;
    if (cb) m2a_cmdbuf_attach_bo(cb, pvt->bo);
    uint32_t dw = m2a_cs_dwords(cs);
    uint32_t hdr_obj = m2a_pm4_pkt4_hdr(M2A_REG_A7XX_SP_CS_OBJ_FIRST_EXEC_OFFSET, 7u);
    uint32_t hdr_stk = m2a_pm4_pkt4_hdr(M2A_REG_A7XX_SP_CS_PVT_MEM_HW_STACK_OFFSET, 1u);
    uint32_t param = (pvt->per_fiber >> 9) & 0xffu;
    uint32_t per_wave = (sh->flags & M2A_PSF_PVTMEM_PER_WAVE) ? (1u << 31) : 0u;
    uint32_t sz_reg = ((pvt->per_sp >> 12) & 0x3ffffu) | per_wave;
    uint32_t hw_stk = (pvt->per_sp >> 11) & 0x7ffffu;
    for (uint32_t i = 0u; i + 7u < dw; i++) {
        if (cs->start[i] == hdr_obj) {
            cs->start[i + 4u] = param;
            cs->start[i + 5u] = (uint32_t)(pvt->bo->iova & 0xffffffffULL);
            cs->start[i + 6u] = (uint32_t)(pvt->bo->iova >> 32);
            cs->start[i + 7u] = sz_reg;
        } else if (cs->start[i] == hdr_stk && i + 1u < dw) {
            cs->start[i + 1u] = hw_stk;
        }
    }
}

static void
emit_stage_consts_ubo(struct m2a_cs *cs, uint32_t opcode, enum m2a_a7xx_state_block sb,
                      const struct m2a_pack_shader *sh, uint64_t sh_iova,
                      struct m2a_bo *dp_bo)
{
    if (sh->consts_ubo_idx >= 0 && sh->constant_data_size > 0u) {
        uint32_t desc[16];
        a7xx_pack_ubo_desc64(desc, sh_iova + sh->constant_data_offset, sh->constant_data_size);
        a7xx_emit_load_state6_direct(cs, opcode, (uint32_t)sh->consts_ubo_idx,
                                     M2A_A7XX_ST_UBO, sb, 1u, desc, 2u);
    }
    if (sh->driver_params_ubo_idx >= 0 && sh->driver_params_ubo_size > 0u && dp_bo) {
        uint32_t desc[16];
        a7xx_pack_ubo_desc64(desc, dp_bo->iova, 64ULL);
        a7xx_emit_load_state6_direct(cs, opcode, (uint32_t)sh->driver_params_ubo_idx,
                                     M2A_A7XX_ST_UBO, sb, 1u, desc, 2u);
    }
}

/* Builds bindless set tables (0, 1, 2) for a slice of pack bindings, tracking BOs to free. */
static m2a_status_t
build_bindless_sets(struct m2a_device *dev, struct m2a_cmdbuf *cb,
                    const struct m2a_pack_bind *binds, uint32_t nbinds,
                    struct m2a_bo *const *ro_bufs, const struct m2a_pack_buf *buf_specs,
                    uint32_t n_ro_bufs, const struct pack_tex_obj *ro_texs,
                    uint32_t n_ro_texs,
                    struct m2a_bo *const *rw_buf_override,
                    struct m2a_bo *const *rw_img_bo_override,
                    const struct a7xx_tex_layout *rw_img_l_override,
                    const struct m2a_bo *temp_tex_bo,
                    const struct a7xx_tex_layout *temp_tex_l,
                    uint32_t temp_tex_slot,
                    struct m2a_bo *set_bos[6],
                    uint64_t set_iova[6],
                    uint32_t set_desc_sz[6])
{
    memset(set_bos, 0, sizeof(struct m2a_bo *) * 6u);
    memset(set_iova, 0, sizeof(uint64_t) * 6u);
    memset(set_desc_sz, 0, sizeof(uint32_t) * 6u);

    uint32_t max_slot[6] = {0};
    bool has_set[6] = {false};
    for (uint32_t i = 0u; i < nbinds; i++) {
        uint32_t s = binds[i].set;
        if (s >= 6u) continue;
        if (!has_set[s] || binds[i].slot > max_slot[s]) max_slot[s] = binds[i].slot;
        has_set[s] = true;
    }

    for (uint32_t s = 0u; s < 6u; s++) {
        if (!has_set[s]) continue;
        uint32_t stride = a7xx_bindless_set_stride_bytes(s);
        uint64_t tbl_sz = (uint64_t)(max_slot[s] + 1u) * stride;
        if (tbl_sz < 64ULL) tbl_sz = 64ULL;
        struct m2a_bo *tbo = NULL;
        m2a_status_t st = alloc_upload_bo(dev, tbl_sz, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, NULL, &tbo);
        if (st != M2A_OK) return st;
        uint8_t *map = (uint8_t *)m2a_bo_cpu_map(tbo);

        for (uint32_t i = 0u; i < nbinds; i++) {
            const struct m2a_pack_bind *b = &binds[i];
            if (b->set != s) continue;
            uint32_t desc[16];
            memset(desc, 0, sizeof(desc));

            if (b->kind == M2A_PACK_BIND_UBO || b->kind == M2A_PACK_BIND_IBO_RO ||
                b->kind == M2A_PACK_BIND_IBO_RW) {
                struct m2a_bo *bo = (rw_buf_override && rw_buf_override[i])
                                        ? rw_buf_override[i]
                                        : (b->res_idx < n_ro_bufs ? ro_bufs[b->res_idx] : NULL);
                uint64_t sz = (b->res_idx < n_ro_bufs && buf_specs[b->res_idx].data_bytes)
                                  ? buf_specs[b->res_idx].data_bytes : 64ULL;
                if (!bo) continue;
                m2a_cmdbuf_attach_bo(cb, bo);
                if (b->kind == M2A_PACK_BIND_UBO) {
                    a7xx_pack_ubo_desc64(desc, bo->iova, sz);
                } else {
                    a7xx_pack_ibo_buf_desc64(desc, bo->iova, sz, b->elem_bytes ? b->elem_bytes : 4u);
                }
            } else if (b->kind == M2A_PACK_BIND_TEX_2D || b->kind == M2A_PACK_BIND_TEX_2D_MS) {
                const struct a7xx_tex_layout *tl = NULL;
                struct m2a_bo *t_bo = NULL;
                if (temp_tex_bo && temp_tex_l && b->slot == temp_tex_slot) {
                    tl = temp_tex_l;
                    t_bo = (struct m2a_bo *)temp_tex_bo;
                } else if (b->res_idx < n_ro_texs) {
                    tl = &ro_texs[b->res_idx].layout;
                    t_bo = ro_texs[b->res_idx].bo;
                }
                if (!tl || !t_bo) continue;
                m2a_cmdbuf_attach_bo(cb, t_bo);
                struct a7xx_tex_view_desc tv;
                memset(&tv, 0, sizeof(tv));
                tv.layout = tl;
                tv.base_iova = t_bo->iova;
                tv.mip_count = tl->mip_levels;
                tv.layer_count = 1u;
                a7xx_pack_tex_const64(desc, &tv);
            } else if (b->kind == M2A_PACK_BIND_IMAGE_RW) {
                const struct a7xx_tex_layout *tl =
                    (rw_img_l_override && rw_img_bo_override && rw_img_bo_override[i])
                        ? &rw_img_l_override[i] : NULL;
                struct m2a_bo *t_bo =
                    (rw_img_bo_override && rw_img_bo_override[i]) ? rw_img_bo_override[i] : NULL;
                if (!tl && b->res_idx < n_ro_texs) {
                    tl = &ro_texs[b->res_idx].layout;
                    t_bo = ro_texs[b->res_idx].bo;
                }
                if (!tl || !t_bo) continue;
                m2a_cmdbuf_attach_bo(cb, t_bo);
                struct a7xx_tex_view_desc tv;
                memset(&tv, 0, sizeof(tv));
                tv.layout = tl;
                tv.base_iova = t_bo->iova;
                tv.mip_count = 1u;
                tv.layer_count = 1u;
                a7xx_pack_tex_const64(desc, &tv);
            } else if (b->kind == M2A_PACK_BIND_SAMPLER) {
                struct a7xx_sampler_desc sd;
                fill_sampler_desc(&b->sampler, &sd);
                a7xx_pack_tex_samp16(desc, &sd);
            }

            memcpy(map + (size_t)b->slot * stride, desc, stride);
        }

        m2a_bo_sync_cache(tbo, 0ULL, tbl_sz, M2A_CACHE_CLEAN);
        set_bos[s] = tbo;
        set_iova[s] = tbo->iova;
        set_desc_sz[s] = stride;
    }
    return M2A_OK;
}

static uint32_t
run_compute_case(struct m2a_device *dev, struct m2a_queue *q,
                 const struct m2a_chip_info *chip,
                 struct m2a_bo *shader_bo, const uint64_t *shader_offs,
                 const struct m2a_pack_shader *shaders, uint32_t nshaders,
                 struct m2a_bo *const *ro_bufs, const struct m2a_pack_buf *buf_specs,
                 uint32_t n_ro_bufs, const struct pack_tex_obj *ro_texs,
                 uint32_t n_ro_texs, const struct pack_pvtmem_cfg *pvt,
                 const struct m2a_pack_case *c,
                 struct out_pack_buf *op, void *kgsl)
{
    uint64_t t0 = pack_now_ns();
    if (c->cs_shader_idx >= nshaders) {
        out_pack_append(op, c, NULL, c->out_bytes, 1u, pack_now_ns() - t0);
        return 1u;
    }
    const struct m2a_pack_shader *sh = &shaders[c->cs_shader_idx];

    struct m2a_bo *rw_bufs[M2A_PACK_MAX_CS_BINDS] = {NULL};
    struct m2a_bo *rw_imgs[M2A_PACK_MAX_CS_BINDS] = {NULL};
    struct a7xx_tex_layout rw_img_ls[M2A_PACK_MAX_CS_BINDS];
    memset(rw_img_ls, 0, sizeof(rw_img_ls));

    struct m2a_bo *out_buf = NULL;
    uint32_t out_buf_sz = 0u;
    struct m2a_bo *out_img = NULL;
    const struct a7xx_tex_layout *out_img_l = NULL;

    for (uint32_t i = 0u; i < c->num_cs_binds && i < M2A_PACK_MAX_CS_BINDS; i++) {
        const struct m2a_pack_bind *b = &c->cs_binds[i];
        if (b->kind == M2A_PACK_BIND_IBO_RW) {
            uint64_t sz = (b->res_idx < n_ro_bufs && buf_specs[b->res_idx].data_bytes)
                              ? buf_specs[b->res_idx].data_bytes
                              : (c->out_bytes ? c->out_bytes : 64ULL);
            const void *initp = (b->res_idx < n_ro_bufs && ro_bufs[b->res_idx])
                                    ? m2a_bo_cpu_map(ro_bufs[b->res_idx]) : NULL;
            if (alloc_upload_bo(dev, sz, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                                initp, &rw_bufs[i]) != M2A_OK) {
                goto fail_cleanup;
            }
            if (b->is_output && !out_buf) {
                out_buf = rw_bufs[i];
                out_buf_sz = (uint32_t)sz;
            }
        } else if (b->kind == M2A_PACK_BIND_IMAGE_RW) {
            struct a7xx_tex_desc td;
            memset(&td, 0, sizeof(td));
            td.format = M2A_FMT_RGBA8_UNORM;
            td.type = A7XX_TEX_TYPE_2D;
            td.width = c->out_width ? c->out_width : 64u;
            td.height = c->out_height ? c->out_height : 64u;
            td.depth = 1u;
            td.mip_levels = 1u;
            td.array_layers = 1u;
            td.samples = 1u;
            td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_SHADER_WRITE | M2A_TEX_USAGE_LINEAR;
            if (b->res_idx < n_ro_texs) {
                td.format = ro_texs[b->res_idx].layout.format;
                td.width = ro_texs[b->res_idx].layout.width0;
                td.height = ro_texs[b->res_idx].layout.height0;
            }
            if (a7xx_tex_layout_init(&rw_img_ls[i], &td, chip) != M2A_OK) goto fail_cleanup;
            if (m2a_bo_alloc(dev, rw_img_ls[i].total_size < 4096ULL ? 4096ULL : rw_img_ls[i].total_size,
                             M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rw_imgs[i]) != M2A_OK) {
                goto fail_cleanup;
            }
            memset(m2a_bo_cpu_map(rw_imgs[i]), 0, (size_t)rw_img_ls[i].total_size);
            m2a_bo_sync_cache(rw_imgs[i], 0ULL, rw_img_ls[i].total_size, M2A_CACHE_CLEAN);
            if (b->is_output && !out_img) {
                out_img = rw_imgs[i];
                out_img_l = &rw_img_ls[i];
            }
        }
    }

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) goto fail_cleanup;

    struct m2a_bo *set_bos[6];
    uint64_t set_iova[6];
    uint32_t set_desc_sz[6];
    if (build_bindless_sets(dev, cb, c->cs_binds, c->num_cs_binds,
                            ro_bufs, buf_specs, n_ro_bufs, ro_texs, n_ro_texs,
                            rw_bufs, rw_imgs, rw_img_ls, NULL, NULL, ~0u,
                            set_bos, set_iova, set_desc_sz) != M2A_OK) {
        m2a_cmdbuf_release(cb);
        goto fail_cleanup;
    }

    uint32_t lx = c->local_size[0] ? c->local_size[0] : (sh->local_size[0] ? sh->local_size[0] : 64u);
    uint32_t ly = c->local_size[1] ? c->local_size[1] : (sh->local_size[1] ? sh->local_size[1] : 1u);
    uint32_t lz = c->local_size[2] ? c->local_size[2] : (sh->local_size[2] ? sh->local_size[2] : 1u);
    uint32_t gx = c->workgroups[0] ? c->workgroups[0] : 1u;
    uint32_t gy = c->workgroups[1] ? c->workgroups[1] : 1u;
    uint32_t gz = c->workgroups[2] ? c->workgroups[2] : 1u;

    struct m2a_bo *dp_bo = NULL;
    bool need_dp = (sh->driver_params_ubo_idx >= 0 && sh->driver_params_ubo_size > 0u);
    if (need_dp) {
        uint32_t sg = (sh->flags & M2A_PSF_DOUBLE_THREADSIZE) ? 128u : 64u;
        uint32_t sg_shift = (sh->flags & M2A_PSF_DOUBLE_THREADSIZE) ? 7u : 6u;
        uint32_t dp_dw[16] = {
            gx, gy, gz, 3u,
            0u, 0u, 0u, sg,
            lx, ly, lz, sg_shift,
            0u, 0u, 0u, 0u,
        };
        if (alloc_upload_bo(dev, 64ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                            dp_dw, &dp_bo) != M2A_OK) {
            goto fail_cleanup;
        }
        m2a_cmdbuf_attach_bo(cb, dp_bo);
    }

    struct m2a_bo *cs_bo = NULL;
    struct m2a_cs local_cs;
    bool need_custom_cs = (sh->consts_ubo_idx >= 0 && sh->constant_data_size > 0u) || need_dp ||
                          (sh->pvtmem_bytes > 0u && pvt && pvt->bo);
    if (need_custom_cs) {
        if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) != M2A_OK ||
            m2a_cs_init(&local_cs, cs_bo) != M2A_OK) {
            if (cs_bo) m2a_bo_release(cs_bo);
            if (dp_bo) m2a_bo_release(dp_bo);
            for (uint32_t s = 0u; s < 6u; s++) if (set_bos[s]) m2a_bo_release(set_bos[s]);
            m2a_cmdbuf_release(cb);
            goto fail_cleanup;
        }
        emit_stage_consts_ubo(&local_cs, M2A_CP_LOAD_STATE6_FRAG, M2A_A7XX_SB_CS_SHADER,
                              sh, shader_bo->iova + shader_offs[c->cs_shader_idx], dp_bo);
    }

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.shader_bo = shader_bo;
    disp.shader_offset = shader_offs[c->cs_shader_idx];
    disp.shader_bytes = sh->code_bytes;
    disp.full_regs = sh->full_regs;
    disp.half_regs = sh->half_regs;
    disp.branchstack = sh->branchstack;
    disp.constlen_vec4 = sh->constlen;
    disp.shared_bytes = sh->shared_bytes;
    disp.merged_regs = true;
    disp.double_threadsize = (sh->flags & M2A_PSF_DOUBLE_THREADSIZE) != 0u;
    disp.early_preamble = (sh->flags & M2A_PSF_EARLY_PREAMBLE) != 0u;
    disp.force_linear_dispatch = (sh->flags & M2A_PSF_FORCE_LINEAR_DISPATCH) != 0u;
    disp.uses_bindless_tex = sh->num_textures > 0u;
    disp.uses_bindless_samp = sh->num_samplers > 0u || sh->num_textures > 0u;
    disp.uses_bindless_ibo = (sh->num_ssbos + sh->num_images) > 0u;
    disp.uses_bindless_ubo = sh->num_ubos > 0u;
    disp.num_samp = sh->num_samplers;
    disp.num_ibo = sh->num_ssbos + sh->num_images;
    disp.local_id_regid = sh->local_id_regid;
    disp.linear_local_id_regid = sh->linear_local_id_regid;
    disp.workgroup_id_regid = sh->workgroup_id_regid;
    disp.workgroup_size_regid = sh->workgroup_size_regid;
    disp.workgroup_offset_regid = sh->workgroup_offset_regid;
    disp.local_size[0] = c->local_size[0] ? c->local_size[0] : (sh->local_size[0] ? sh->local_size[0] : 64u);
    disp.local_size[1] = c->local_size[1] ? c->local_size[1] : (sh->local_size[1] ? sh->local_size[1] : 1u);
    disp.local_size[2] = c->local_size[2] ? c->local_size[2] : (sh->local_size[2] ? sh->local_size[2] : 1u);
    disp.workgroups[0] = c->workgroups[0] ? c->workgroups[0] : 1u;
    disp.workgroups[1] = c->workgroups[1] ? c->workgroups[1] : 1u;
    disp.workgroups[2] = c->workgroups[2] ? c->workgroups[2] : 1u;
    disp.const_dwords = sh->imm_dwords ? sh->immediates : NULL;
    disp.const_dword_count = sh->imm_dwords;
    disp.const_dst_vec4 = sh->imm_dst_vec4;
    disp.chip = chip;
    for (uint32_t s = 0u; s < 6u; s++) disp.set_iova_override[s] = set_iova[s];
    if (need_custom_cs) disp.cs = &local_cs;

    for (uint32_t s = 0u; s < 6u; s++) {
        if (set_bos[s]) {
            m2a_cmdbuf_attach_bo(cb, set_bos[s]);
            m2a_bo_release(set_bos[s]);
        }
    }
    a7xx_hw_emit_compute(cb, &disp);
    if (need_custom_cs) {
        patch_cs_pvtmem(&local_cs, cb, sh, pvt);
        m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&local_cs) * 4ULL, M2A_CACHE_CLEAN);
        m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&local_cs));
        m2a_bo_release(cs_bo);
    }

    uint64_t ep = 0ULL;
    m2a_status_t st = m2a_cmdbuf_commit(cb, &ep);
    if (st == M2A_OK) st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    m2a_cmdbuf_release(cb);
    if (dp_bo) m2a_bo_release(dp_bo);
    uint64_t kgsl_ns = kgsl ? m2a_android_kgsl_last_gpu_time_ns(kgsl) : (pack_now_ns() - t0);

    if (st != M2A_OK) {
        out_pack_append(op, c, NULL, c->out_bytes, 2u, kgsl_ns);
        goto fail_cleanup_ok;
    }

    if (out_img && out_img_l && c->out_bytes > 0u) {
        m2a_bo_sync_cache(out_img, 0ULL, out_img_l->total_size, M2A_CACHE_INVALIDATE);
        uint8_t *tmp = malloc(c->out_bytes);
        uint32_t w = c->out_width ? c->out_width : out_img_l->width0;
        uint32_t h = c->out_height ? c->out_height : out_img_l->height0;
        uint32_t bpp = fmt_bpp((uint32_t)out_img_l->format);
        const uint8_t *src = (const uint8_t *)m2a_bo_cpu_map(out_img);
        for (uint32_t y = 0u; y < h; y++) {
            size_t row = (size_t)w * bpp;
            if ((size_t)(y + 1u) * row <= c->out_bytes) {
                memcpy(tmp + (size_t)y * row, src + (size_t)y * out_img_l->pitch0, row);
            }
        }
        out_pack_append(op, c, tmp, c->out_bytes, 0u, kgsl_ns);
        free(tmp);
    } else if (out_buf && c->out_bytes > 0u) {
        m2a_bo_sync_cache(out_buf, 0ULL, out_buf_sz, M2A_CACHE_INVALIDATE);
        uint32_t cp = c->out_bytes < out_buf_sz ? c->out_bytes : out_buf_sz;
        out_pack_append(op, c, m2a_bo_cpu_map(out_buf), cp, 0u, kgsl_ns);
    } else {
        out_pack_append(op, c, NULL, c->out_bytes, 3u, kgsl_ns);
    }

    for (uint32_t i = 0u; i < M2A_PACK_MAX_CS_BINDS; i++) {
        if (rw_bufs[i]) m2a_bo_release(rw_bufs[i]);
        if (rw_imgs[i]) m2a_bo_release(rw_imgs[i]);
    }
    return 0u;

fail_cleanup:
    out_pack_append(op, c, NULL, c->out_bytes, 2u, pack_now_ns() - t0);
fail_cleanup_ok:
    for (uint32_t i = 0u; i < M2A_PACK_MAX_CS_BINDS; i++) {
        if (rw_bufs[i]) m2a_bo_release(rw_bufs[i]);
        if (rw_imgs[i]) m2a_bo_release(rw_imgs[i]);
    }
    return 1u;
}

static void
setup_blend_cso(const struct m2a_pack_draw *dr, uint32_t color_cnt, struct a7xx_blend_cso *out)
{
    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = color_cnt ? color_cnt : 1u;
    bd.sample_mask = 0xffffu;
    for (uint32_t m = 0u; m < bd.mrt_count; m++) {
        bd.attachments[m].write_mask = 0xfu;
        if (dr->blend_mode != M2A_PACK_BLEND_OPAQUE && m == 0u) {
            bd.attachments[m].blend_enable = true;
            bd.attachments[m].color_op = A7XX_BLEND_ADD;
            bd.attachments[m].alpha_op = A7XX_BLEND_ADD;
            enum a7xx_blend_factor sf = (dr->blend_mode == M2A_PACK_BLEND_PREMUL)
                                            ? A7XX_FACTOR_ONE : A7XX_FACTOR_SRC_ALPHA;
            bd.attachments[m].src_color = sf;
            bd.attachments[m].src_alpha = sf;
            bd.attachments[m].dst_color = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
            bd.attachments[m].dst_alpha = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
        }
    }
    (void)a7xx_blend_cso_bake(out, &bd);
}

static void
setup_ds_cso(const struct m2a_pack_draw *dr, bool has_ds, struct a7xx_depth_stencil_cso *out)
{
    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.has_depth = has_ds;
    dsd.has_stencil = has_ds;
    if (dr->ds_mode == M2A_PACK_DS_NONE) {
        dsd.depth_compare_op = A7XX_CMP_ALWAYS;
    } else if (dr->ds_mode == M2A_PACK_DS_LESS_ST_WRITE) {
        dsd.depth_test_enable = true;
        dsd.depth_write_enable = true;
        dsd.depth_compare_op = A7XX_CMP_LESS;
        dsd.stencil_test_enable = true;
        dsd.front = (struct a7xx_stencil_face_desc){
            A7XX_CMP_ALWAYS, A7XX_STENCIL_KEEP, A7XX_STENCIL_REPLACE, A7XX_STENCIL_KEEP,
            0xffu, 0xffu, (uint8_t)dr->stencil_ref
        };
        dsd.back = dsd.front;
    } else {
        dsd.depth_test_enable = true;
        dsd.depth_write_enable = true;
        dsd.depth_compare_op = A7XX_CMP_LESS;
        dsd.stencil_test_enable = true;
        dsd.front = (struct a7xx_stencil_face_desc){
            A7XX_CMP_EQUAL, A7XX_STENCIL_KEEP, A7XX_STENCIL_KEEP, A7XX_STENCIL_KEEP,
            0xffu, 0x00u, (uint8_t)dr->stencil_ref
        };
        dsd.back = dsd.front;
    }
    (void)a7xx_depth_stencil_cso_bake(out, &dsd);
}

static uint32_t
run_render_case(struct m2a_device *dev, struct m2a_queue *q,
                const struct m2a_chip_info *chip,
                struct m2a_bo *shader_bo, const uint64_t *shader_offs,
                const struct m2a_pack_shader *shaders, uint32_t nshaders,
                struct m2a_bo *const *ro_bufs, const struct m2a_pack_buf *buf_specs,
                uint32_t n_ro_bufs, const struct pack_tex_obj *ro_texs,
                uint32_t n_ro_texs, const struct pack_pvtmem_cfg *pvt,
                const struct m2a_pack_case *c,
                struct out_pack_buf *op, void *kgsl)
{
    uint64_t t0 = pack_now_ns();
    if (c->num_passes == 0u || c->num_passes > M2A_PACK_MAX_PASSES) {
        out_pack_append(op, c, NULL, c->out_bytes, 1u, pack_now_ns() - t0);
        return 1u;
    }

    struct m2a_bo *rt_bos[M2A_PACK_MAX_PASSES][2] = {{NULL}};
    struct a7xx_tex_layout rt_ls[M2A_PACK_MAX_PASSES][2];
    struct m2a_bo *res_bos[M2A_PACK_MAX_PASSES] = {NULL};
    struct a7xx_tex_layout res_ls[M2A_PACK_MAX_PASSES];
    struct m2a_bo *ds_bos[M2A_PACK_MAX_PASSES] = {NULL};
    struct a7xx_tex_layout ds_ls[M2A_PACK_MAX_PASSES];
    struct m2a_bo *dp_bos[M2A_PACK_MAX_PASSES * M2A_PACK_MAX_DRAWS] = {NULL};
    struct m2a_bo *set_bos[M2A_PACK_MAX_PASSES * M2A_PACK_MAX_DRAWS * 6u] = {NULL};
    uint32_t dp_cnt = 0u, set_cnt = 0u;
    memset(rt_ls, 0, sizeof(rt_ls));
    memset(res_ls, 0, sizeof(res_ls));
    memset(ds_ls, 0, sizeof(ds_ls));

    struct m2a_cmdbuf *cb = NULL;
    if (m2a_cmdbuf_begin(q, &cb) != M2A_OK) goto fail_render;

    for (uint32_t pi = 0u; pi < c->num_passes; pi++) {
        const struct m2a_pack_pass *p = &c->passes[pi];
        uint32_t samples = p->samples ? p->samples : 1u;
        uint32_t color_cnt = p->color_count ? p->color_count : 1u;
        if (color_cnt > 2u) color_cnt = 2u;

        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = p->width;
        rp.height = p->height;
        rp.color_count = color_cnt;
        rp.chip = chip;
        rp.mode_pref = (enum a7xx_render_mode_pref)p->mode_pref;
        rp.uses_fb_fetch = p->uses_fb_fetch != 0u;

        for (uint32_t m = 0u; m < color_cnt; m++) {
            uint32_t fmt = p->color_fmt[m] ? p->color_fmt[m] : M2A_FMT_RGBA8_UNORM;
            struct a7xx_tex_desc td;
            memset(&td, 0, sizeof(td));
            td.format = (enum a7xx_pixel_format)fmt;
            td.type = A7XX_TEX_TYPE_2D;
            td.width = p->width;
            td.height = p->height;
            td.depth = 1u;
            td.mip_levels = 1u;
            td.array_layers = 1u;
            td.samples = samples;
            td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ |
                             (samples == 1u ? M2A_TEX_USAGE_LINEAR : 0u);
            if (a7xx_tex_layout_init(&rt_ls[pi][m], &td, chip) != M2A_OK ||
                m2a_bo_alloc(dev, rt_ls[pi][m].total_size < 4096ULL ? 4096ULL : rt_ls[pi][m].total_size,
                             M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bos[pi][m]) != M2A_OK) {
                goto fail_render_cb;
            }
            if (samples == 1u) {
                memset(m2a_bo_cpu_map(rt_bos[pi][m]), 0, (size_t)rt_ls[pi][m].total_size);
                m2a_bo_sync_cache(rt_bos[pi][m], 0ULL, rt_ls[pi][m].total_size, M2A_CACHE_CLEAN);
            }

            rp.colors[m].bo = rt_bos[pi][m];
            rp.colors[m].layout = &rt_ls[pi][m];
            rp.colors[m].format = (enum a7xx_pixel_format)fmt;
            rp.colors[m].pitch = rt_ls[pi][m].pitch0;
            rp.colors[m].samples = samples;
            rp.colors[m].load_op = (enum a7xx_load_op)p->load_op;
            rp.colors[m].store_op = (enum a7xx_store_op)p->store_op;
            for (uint32_t k = 0u; k < 4u; k++) rp.colors[m].clear_color[k] = p->clear_color[m][k];

            if (p->msaa_resolve && m == 0u && samples > 1u) {
                struct a7xx_tex_desc rtd = td;
                rtd.samples = 1u;
                rtd.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;
                if (a7xx_tex_layout_init(&res_ls[pi], &rtd, chip) != M2A_OK ||
                    m2a_bo_alloc(dev, res_ls[pi].total_size < 4096ULL ? 4096ULL : res_ls[pi].total_size,
                                 M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &res_bos[pi]) != M2A_OK) {
                    goto fail_render_cb;
                }
                rp.colors[m].resolve_bo = res_bos[pi];
                rp.colors[m].resolve_layout = &res_ls[pi];
                rp.colors[m].resolve_format = rtd.format;
                rp.colors[m].resolve_pitch = res_ls[pi].pitch0;
            }
        }

        if (p->has_ds) {
            struct a7xx_tex_desc dtd;
            memset(&dtd, 0, sizeof(dtd));
            dtd.format = (enum a7xx_pixel_format)(p->ds_fmt ? p->ds_fmt : M2A_FMT_D24_UNORM_S8_UINT);
            dtd.type = A7XX_TEX_TYPE_2D;
            dtd.width = p->width;
            dtd.height = p->height;
            dtd.depth = 1u;
            dtd.mip_levels = 1u;
            dtd.array_layers = 1u;
            dtd.samples = samples;
            dtd.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
            if (a7xx_tex_layout_init(&ds_ls[pi], &dtd, chip) != M2A_OK ||
                m2a_bo_alloc(dev, ds_ls[pi].total_size < 4096ULL ? 4096ULL : ds_ls[pi].total_size,
                             M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &ds_bos[pi]) != M2A_OK) {
                goto fail_render_cb;
            }
            rp.has_ds = true;
            rp.ds.bo = ds_bos[pi];
            rp.ds.layout = &ds_ls[pi];
            rp.ds.format = dtd.format;
            rp.ds.pitch = ds_ls[pi].pitch0;
            rp.ds.samples = samples;
            rp.ds.depth_load_op = A7XX_LOAD_CLEAR;
            rp.ds.stencil_load_op = A7XX_LOAD_CLEAR;
            rp.ds.store_op = A7XX_STORE_DONT_CARE;
            rp.ds.clear_depth = 1.0f;
            rp.ds.clear_stencil = 0u;
        }

        struct a7xx_render_encoder *enc = NULL;
        if (a7xx_render_pass_begin(cb, &rp, &enc) != M2A_OK || !enc) {
            goto fail_render_cb;
        }

        struct a7xx_graphics_pipeline pipes[M2A_PACK_MAX_DRAWS];
        struct a7xx_rasterizer_cso rasts[M2A_PACK_MAX_DRAWS];
        struct a7xx_blend_cso blends[M2A_PACK_MAX_DRAWS];
        struct a7xx_depth_stencil_cso dss[M2A_PACK_MAX_DRAWS];
        struct a7xx_viewport_scissor_cso vps[M2A_PACK_MAX_DRAWS];
        struct a7xx_vertex_input_cso vis[M2A_PACK_MAX_DRAWS];

        for (uint32_t di = 0u; di < p->num_draws && di < M2A_PACK_MAX_DRAWS; di++) {
            const struct m2a_pack_draw *dr = &p->draws[di];
            if (dr->vs_shader_idx >= nshaders || dr->fs_shader_idx >= nshaders) {
                (void)a7xx_render_pass_end(enc);
                goto fail_render_cb;
            }
            const struct m2a_pack_shader *vs = &shaders[dr->vs_shader_idx];
            const struct m2a_pack_shader *fs = &shaders[dr->fs_shader_idx];

            struct a7xx_graphics_pipeline_desc pd;
            memset(&pd, 0, sizeof(pd));
            fill_vs_desc(vs, shader_bo, shader_offs[dr->vs_shader_idx], &pd.vs);
            fill_fs_desc(fs, shader_bo, shader_offs[dr->fs_shader_idx], &pd.fs);
            pd.prim_type = A7XX_PRIM_TRILIST;
            pd.samples = samples;
            pd.mrt_count = color_cnt;
            for (uint32_t m = 0u; m < color_cnt; m++) pd.mrt_formats[m] = rp.colors[m].format;
            pd.chip = chip;

            if (a7xx_graphics_pipeline_bake(&pipes[di], &pd) != M2A_OK) {
                (void)a7xx_render_pass_end(enc);
                goto fail_render_cb;
            }

            struct a7xx_rasterizer_desc rd;
            memset(&rd, 0, sizeof(rd));
            rd.cull_mode = (enum a7xx_cull_mode)dr->cull_mode;
            rd.depth_clip_enable = true;
            rd.polygon_mode = A7XX_POLY_FILL;
            rd.line_width = 1.0f;
            (void)a7xx_rasterizer_cso_bake(&rasts[di], &rd);

            setup_blend_cso(dr, color_cnt, &blends[di]);
            setup_ds_cso(dr, p->has_ds != 0u, &dss[di]);

            struct a7xx_viewport_scissor_desc vpd;
            memset(&vpd, 0, sizeof(vpd));
            vpd.viewport_count = 1u;
            vpd.viewports[0] = (struct a7xx_viewport){
                dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 0.0f, 1.0f
            };
            vpd.scissors[0] = (struct a7xx_scissor){dr->sc_x, dr->sc_y, dr->sc_w, dr->sc_h};
            (void)a7xx_viewport_scissor_cso_bake(&vps[di], &vpd);

            struct a7xx_vertex_input_desc vid;
            memset(&vid, 0, sizeof(vid));
            vid.binding_count = dr->vb_count;
            for (uint32_t b = 0u; b < dr->vb_count && b < M2A_PACK_MAX_VBS; b++) {
                vid.bindings[b].stride = dr->vb_stride[b];
                vid.bindings[b].instanced = dr->vb_step_instance[b] != 0u;
                vid.bindings[b].step_rate = 1u;
            }
            vid.attrib_count = dr->attr_count;
            for (uint32_t a = 0u; a < dr->attr_count && a < M2A_PACK_MAX_ATTRS; a++) {
                vid.attribs[a] = (struct a7xx_vertex_attrib_desc){
                    dr->attr_loc[a], dr->attr_binding[a],
                    (enum a7xx_pixel_format)(dr->attr_format[a] ? dr->attr_format[a] : M2A_FMT_RGBA32_FLOAT),
                    dr->attr_offset[a]
                };
            }
            (void)a7xx_vertex_input_cso_bake(&vis[di], &vid);

            a7xx_render_bind_pipeline(enc, &pipes[di]);
            a7xx_render_bind_rasterizer(enc, &rasts[di]);
            a7xx_render_bind_blend(enc, &blends[di]);
            a7xx_render_bind_depth_stencil(enc, &dss[di]);
            a7xx_render_bind_viewport_scissor(enc, &vps[di]);
            a7xx_render_bind_vertex_input(enc, &vis[di]);

            for (uint32_t b = 0u; b < dr->vb_count && b < M2A_PACK_MAX_VBS; b++) {
                uint32_t bi = dr->vb_buf_idx[b];
                if (bi < n_ro_bufs && ro_bufs[bi]) {
                    a7xx_render_bind_vb(enc, b, ro_bufs[bi], 0ULL,
                                        (uint32_t)buf_specs[bi].data_bytes, dr->vb_stride[b]);
                }
            }

            if (dr->num_fs_binds > 0u) {
                const struct m2a_bo *tbo = NULL;
                const struct a7xx_tex_layout *tl = NULL;
                if (dr->temp_tex_bind_slot != ~0u && dr->temp_tex_pass_idx < pi) {
                    uint32_t tp = dr->temp_tex_pass_idx;
                    tbo = res_bos[tp] ? res_bos[tp] : rt_bos[tp][0];
                    tl  = res_bos[tp] ? &res_ls[tp] : &rt_ls[tp][0];
                }
                struct m2a_bo *draw_sets[6];
                uint64_t draw_iova[6];
                uint32_t draw_dsz[6];
                if (build_bindless_sets(dev, cb, dr->fs_binds, dr->num_fs_binds,
                                        ro_bufs, buf_specs, n_ro_bufs, ro_texs, n_ro_texs,
                                        NULL, NULL, NULL, tbo, tl, dr->temp_tex_bind_slot,
                                        draw_sets, draw_iova, draw_dsz) != M2A_OK) {
                    (void)a7xx_render_pass_end(enc);
                    goto fail_render_cb;
                }
                for (uint32_t s = 0u; s < 6u; s++) {
                    if (draw_sets[s]) {
                        a7xx_render_bind_bindless(enc, s, draw_sets[s], 0ULL,
                                                  (uint32_t)a7xx_bindless_set_desc_size(s));
                        set_bos[set_cnt++] = draw_sets[s];
                    }
                }
            }

            struct m2a_bo *dp_bo = NULL;
            if (fs->driver_params_ubo_idx >= 0 && fs->driver_params_ubo_size > 0u) {
                uint32_t dpw[4] = {(fs->flags & M2A_PSF_DOUBLE_THREADSIZE) ? 128u : 64u, 0u, 0u, 0u};
                if (alloc_upload_bo(dev, 64ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                    dpw, &dp_bo) == M2A_OK) {
                    m2a_cmdbuf_attach_bo(cb, dp_bo);
                    dp_bos[dp_cnt++] = dp_bo;
                }
            }
            struct m2a_cs *dcs = enc->use_gmem ? &enc->draw_cs : enc->cs;
            if (m2a_cs_reserve(dcs, 8u)) {
                m2a_cs_write_reg32(dcs, M2A_REG_A7XX_SP_MODE_CONTROL, 0x5u);
                m2a_cs_write_reg32(dcs, M2A_REG_A7XX_SP_TP_MODE_CNTL, 0xa2u);
                m2a_cs_write_reg32(dcs, M2A_REG_A7XX_SP_FLOAT_CNTL, 0u);
            }
            (void)a7xx_gfx_state_flush_dirty(&enc->gfx, dcs);
            emit_gfx_pvtmem(dcs, cb, vs, pvt, false);
            emit_gfx_pvtmem(dcs, cb, fs, pvt, true);
            emit_stage_consts_ubo(dcs, M2A_CP_LOAD_STATE6_GEOM, M2A_A7XX_SB_VS_SHADER,
                                  vs, shader_bo->iova + shader_offs[dr->vs_shader_idx], NULL);
            emit_stage_consts_ubo(dcs, M2A_CP_LOAD_STATE6_FRAG, M2A_A7XX_SB_FS_SHADER,
                                  fs, shader_bo->iova + shader_offs[dr->fs_shader_idx], dp_bo);

            if (dr->ib_buf_idx != ~0u && dr->ib_buf_idx < n_ro_bufs && ro_bufs[dr->ib_buf_idx]) {
                a7xx_render_draw_indexed(enc, ro_bufs[dr->ib_buf_idx], 0ULL, A7XX_INDEX_16,
                                         dr->vertex_or_index_count, dr->vertex_or_index_count,
                                         dr->instance_count ? dr->instance_count : 1u,
                                         dr->first_vertex_or_index, 0, 0u);
            } else {
                a7xx_render_draw(enc, dr->vertex_or_index_count,
                                 dr->instance_count ? dr->instance_count : 1u,
                                 dr->first_vertex_or_index, 0u);
            }
        }

        if (a7xx_render_pass_end(enc) != M2A_OK) goto fail_render_cb;
    }

    (void)a7xx_render_flush_cb_end(cb);
    uint64_t ep = 0ULL;
    m2a_status_t st = m2a_cmdbuf_commit(cb, &ep);
    if (st == M2A_OK) st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    m2a_cmdbuf_release(cb);
    cb = NULL;
    uint64_t kgsl_ns = kgsl ? m2a_android_kgsl_last_gpu_time_ns(kgsl) : (pack_now_ns() - t0);

    if (st != M2A_OK) {
        out_pack_append(op, c, NULL, c->out_bytes, 2u, kgsl_ns);
        goto cleanup_only;
    }

    uint32_t last_p = c->num_passes - 1u;
    struct m2a_bo *out_bo = NULL;
    const struct a7xx_tex_layout *out_l = NULL;
    if (c->render_out_kind == M2A_PACK_ROUT_RT1) {
        out_bo = rt_bos[last_p][1]; out_l = &rt_ls[last_p][1];
    } else if (c->render_out_kind == M2A_PACK_ROUT_PASS0_RESOLVE) {
        out_bo = res_bos[0]; out_l = &res_ls[0];
    } else if (res_bos[last_p]) {
        out_bo = res_bos[last_p]; out_l = &res_ls[last_p];
    } else {
        out_bo = rt_bos[last_p][0]; out_l = &rt_ls[last_p][0];
    }

    if (!out_bo || !out_l) {
        out_pack_append(op, c, NULL, c->out_bytes, 3u, kgsl_ns);
        goto cleanup_only;
    }

    m2a_bo_sync_cache(out_bo, 0ULL, out_l->total_size, M2A_CACHE_INVALIDATE);
    uint8_t *img = malloc(c->out_bytes);
    const uint8_t *src = (const uint8_t *)m2a_bo_cpu_map(out_bo);
    uint32_t bpp = fmt_bpp((uint32_t)out_l->format);
    if (out_l->format == M2A_FMT_RG8_UNORM &&
        c->out_bytes == (uint32_t)c->out_width * c->out_height * 4u) {
        for (uint32_t y = 0u; y < c->out_height; y++) {
            const uint8_t *row_s = src + (size_t)y * out_l->pitch0;
            uint8_t *row_d = img + (size_t)y * c->out_width * 4u;
            for (uint32_t x = 0u; x < c->out_width; x++) {
                row_d[x * 4u + 0u] = row_s[x * 2u + 0u];
                row_d[x * 4u + 1u] = row_s[x * 2u + 1u];
                row_d[x * 4u + 2u] = 0u;
                row_d[x * 4u + 3u] = 255u;
            }
        }
    } else {
        size_t row_bytes = (size_t)c->out_width * bpp;
        for (uint32_t y = 0u; y < c->out_height; y++) {
            memcpy(img + (size_t)y * row_bytes, src + (size_t)y * out_l->pitch0, row_bytes);
        }
    }
    out_pack_append(op, c, img, c->out_bytes, 0u, kgsl_ns);
    free(img);

cleanup_only:
    for (uint32_t i = 0u; i < dp_cnt; i++) if (dp_bos[i]) m2a_bo_release(dp_bos[i]);
    for (uint32_t i = 0u; i < set_cnt; i++) if (set_bos[i]) m2a_bo_release(set_bos[i]);
    for (uint32_t p = 0u; p < M2A_PACK_MAX_PASSES; p++) {
        for (uint32_t m = 0u; m < 2u; m++) if (rt_bos[p][m]) m2a_bo_release(rt_bos[p][m]);
        if (res_bos[p]) m2a_bo_release(res_bos[p]);
        if (ds_bos[p]) m2a_bo_release(ds_bos[p]);
    }
    return 0u;

fail_render_cb:
    if (cb) m2a_cmdbuf_release(cb);
fail_render:
    out_pack_append(op, c, NULL, c->out_bytes, 2u, pack_now_ns() - t0);
    for (uint32_t i = 0u; i < dp_cnt; i++) if (dp_bos[i]) m2a_bo_release(dp_bos[i]);
    for (uint32_t i = 0u; i < set_cnt; i++) if (set_bos[i]) m2a_bo_release(set_bos[i]);
    for (uint32_t p = 0u; p < M2A_PACK_MAX_PASSES; p++) {
        for (uint32_t m = 0u; m < 2u; m++) if (rt_bos[p][m]) m2a_bo_release(rt_bos[p][m]);
        if (res_bos[p]) m2a_bo_release(res_bos[p]);
        if (ds_bos[p]) m2a_bo_release(ds_bos[p]);
    }
    return 1u;
}

static int
write_out_pack(const struct out_pack_buf *op, const char *path)
{
    uint64_t hdr_sz = sizeof(struct m2a_out_hdr);
    uint64_t ent_sz = (uint64_t)op->count * sizeof(struct m2a_out_entry);
    uint64_t off_ent = hdr_sz;
    uint64_t off_pl = off_ent + ent_sz;
    uint64_t total = off_pl + op->payload_size;

    struct m2a_out_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = M2A_OUT_MAGIC;
    hdr.version = M2A_OUT_VERSION;
    hdr.num_entries = op->count;
    hdr.entries_offset = off_ent;
    hdr.payload_offset = off_pl;
    hdr.total_bytes = total;

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "ERROR opening %s: %s\n", path, strerror(errno));
        return 1;
    }
    bool ok = fwrite(&hdr, 1u, sizeof(hdr), fp) == sizeof(hdr);
    if (ok && ent_sz) ok &= fwrite(op->entries, 1u, (size_t)ent_sz, fp) == (size_t)ent_sz;
    if (ok && op->payload_size) ok &= fwrite(op->payload, 1u, (size_t)op->payload_size, fp) == (size_t)op->payload_size;
    fclose(fp);
    printf("WROTE_ANDROID_PACK %s entries=%u bytes=%llu\n",
           path, op->count, (unsigned long long)total);
    return ok ? 0 : 1;
}

int
m2a_kgsl_run_pack(struct m2a_device *dev, void *kgsl,
                  const char *pack_path, const char *out_path,
                  int verbose)
{
    uint64_t t_start = pack_now_ns();
    size_t pack_sz = 0u;
    void *map = pack_map_ro(pack_path, &pack_sz);
    if (!map || pack_sz < sizeof(struct m2a_pack_hdr)) {
        fprintf(stderr, "ERROR opening pack %s\n", pack_path);
        return 1;
    }
    const uint8_t *base = (const uint8_t *)map;
    const struct m2a_pack_hdr *hdr = (const struct m2a_pack_hdr *)base;
    if (hdr->magic != M2A_PACK_MAGIC || hdr->version != M2A_PACK_VERSION ||
        hdr->total_bytes > pack_sz) {
        fprintf(stderr, "ERROR invalid M2APACK1 header in %s\n", pack_path);
        munmap(map, pack_sz);
        return 1;
    }

    const struct m2a_pack_shader *shaders =
        (const struct m2a_pack_shader *)(base + hdr->shaders_offset);
    const struct m2a_pack_tex *tex_specs =
        (const struct m2a_pack_tex *)(base + hdr->textures_offset);
    const struct m2a_pack_buf *buf_specs =
        (const struct m2a_pack_buf *)(base + hdr->buffers_offset);
    const struct m2a_pack_case *cases =
        (const struct m2a_pack_case *)(base + hdr->cases_offset);
    const uint8_t *payload = base + hdr->payload_offset;

    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct m2a_queue *q = NULL;
    if (m2a_queue_create(dev, 0u, &q) != M2A_OK) {
        munmap(map, pack_sz);
        return 1;
    }

    /* Emit A7xx init_hw once. */
    {
        struct m2a_bo *init_bo = NULL;
        struct m2a_cmdbuf *icb = NULL;
        if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &init_bo) == M2A_OK &&
            m2a_cmdbuf_begin(q, &icb) == M2A_OK) {
            struct m2a_cs ics;
            m2a_cs_init(&ics, init_bo);
            m2a_a7xx_hw_ops()->emit_init_hw(&ics, chip);
            m2a_bo_sync_cache(init_bo, 0ULL, (uint64_t)m2a_cs_dwords(&ics) * 4ULL, M2A_CACHE_CLEAN);
            m2a_cmdbuf_add_ib(icb, init_bo, m2a_cs_dwords(&ics));
            uint64_t ep = 0ULL;
            if (m2a_cmdbuf_commit(icb, &ep) == M2A_OK) {
                (void)m2a_cmdbuf_wait_completed(icb, UINT64_MAX);
            }
            m2a_cmdbuf_release(icb);
        }
        if (init_bo) m2a_bo_release(init_bo);
    }

    /* Upload all shaders into one contiguous shader BO. */
    uint64_t total_sh_bytes = 0ULL;
    uint64_t *shader_offs = calloc(hdr->num_shaders ? hdr->num_shaders : 1u, sizeof(uint64_t));
    for (uint32_t i = 0u; i < hdr->num_shaders; i++) {
        shader_offs[i] = total_sh_bytes;
        total_sh_bytes += (shaders[i].code_bytes + 127ULL) & ~127ULL;
    }
    struct m2a_bo *shader_bo = NULL;
    if (alloc_upload_bo(dev, total_sh_bytes ? total_sh_bytes : 4096ULL,
                        M2A_BO_SHADER | M2A_BO_CPU_CACHED, NULL, &shader_bo) != M2A_OK) {
        fprintf(stderr, "ERROR allocating shader BO (%llu bytes)\n",
                (unsigned long long)total_sh_bytes);
        free(shader_offs);
        m2a_queue_destroy(q);
        munmap(map, pack_sz);
        return 1;
    }
    uint8_t *sh_ptr = (uint8_t *)m2a_bo_cpu_map(shader_bo);
    for (uint32_t i = 0u; i < hdr->num_shaders; i++) {
        if (shaders[i].code_bytes > 0u) {
            memcpy(sh_ptr + shader_offs[i], payload + shaders[i].code_payload_off,
                   shaders[i].code_bytes);
        }
    }
    m2a_bo_sync_cache(shader_bo, 0ULL, total_sh_bytes ? total_sh_bytes : 4096ULL, M2A_CACHE_CLEAN);

    /* Upload read-only buffers and textures. */
    struct m2a_bo **ro_bufs = calloc(hdr->num_buffers ? hdr->num_buffers : 1u, sizeof(*ro_bufs));
    for (uint32_t i = 0u; i < hdr->num_buffers; i++) {
        if (alloc_upload_bo(dev, buf_specs[i].data_bytes,
                            M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                            buf_specs[i].data_bytes ? (payload + buf_specs[i].data_payload_off) : NULL,
                            &ro_bufs[i]) != M2A_OK) {
            fprintf(stderr, "ERROR allocating ro buffer %u\n", i);
        }
    }

    struct pack_tex_obj *ro_texs = calloc(hdr->num_textures ? hdr->num_textures : 1u, sizeof(*ro_texs));
    for (uint32_t i = 0u; i < hdr->num_textures; i++) {
        (void)upload_pack_tex(dev, chip, &tex_specs[i], payload, &ro_texs[i].layout, &ro_texs[i].bo);
    }

    struct pack_pvtmem_cfg pvt = {0};
    uint32_t max_pvt = 0u;
    for (uint32_t i = 0u; i < hdr->num_shaders; i++) {
        if (shaders[i].pvtmem_bytes > max_pvt) max_pvt = shaders[i].pvtmem_bytes;
    }
    if (max_pvt > 0u && alloc_pvtmem_bo(dev, max_pvt, &pvt) != M2A_OK) {
        fprintf(stderr, "WARN allocating shared pvtmem (%u B/fiber)\n", max_pvt);
    }

    struct out_pack_buf op;
    memset(&op, 0, sizeof(op));
    uint32_t ok_cnt = 0u, fail_cnt = 0u;

    for (uint32_t ci = 0u; ci < hdr->num_cases; ci++) {
        const struct m2a_pack_case *c = &cases[ci];
        uint32_t st = 0u;
        if (c->kind == M2A_PACK_CASE_COMPUTE) {
            st = run_compute_case(dev, q, chip, shader_bo, shader_offs, shaders, hdr->num_shaders,
                                  ro_bufs, buf_specs, hdr->num_buffers, ro_texs, hdr->num_textures,
                                  &pvt, c, &op, kgsl);
        } else {
            st = run_render_case(dev, q, chip, shader_bo, shader_offs, shaders, hdr->num_shaders,
                                 ro_bufs, buf_specs, hdr->num_buffers, ro_texs, hdr->num_textures,
                                 &pvt, c, &op, kgsl);
        }
        if (st == 0u) ok_cnt++;
        else fail_cnt++;
        if (verbose || st != 0u) {
            printf("CASE[%u/%u] %-24s status=%u\n", ci + 1u, hdr->num_cases, c->id, st);
        }
    }

    int rc = write_out_pack(&op, out_path);
    double dt_ms = (double)(pack_now_ns() - t_start) / 1e6;
    printf("ANDROID_PACK_DONE cases=%u ok=%u fail=%u elapsed_ms=%.2f\n",
           hdr->num_cases, ok_cnt, fail_cnt, dt_ms);

    free(op.entries);
    free(op.payload);
    if (pvt.bo) m2a_bo_release(pvt.bo);
    for (uint32_t i = 0u; i < hdr->num_textures; i++) if (ro_texs[i].bo) m2a_bo_release(ro_texs[i].bo);
    free(ro_texs);
    for (uint32_t i = 0u; i < hdr->num_buffers; i++) if (ro_bufs[i]) m2a_bo_release(ro_bufs[i]);
    free(ro_bufs);
    m2a_bo_release(shader_bo);
    free(shader_offs);
    m2a_queue_destroy(q);
    munmap(map, pack_sz);
    return (rc == 0 && fail_cnt == 0u) ? 0 : 1;
}
