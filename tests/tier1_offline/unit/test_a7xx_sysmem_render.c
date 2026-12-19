#include "m2a_test_harness.h"
#include "test_suites.h"

#include "hw/adreno/adreno_bindless.h"
#include "hw/adreno/adreno_blit.h"
#include "hw/adreno/adreno_pipeline.h"
#include "hw/adreno/adreno_render.h"
#include "hw/adreno/adreno_texture.h"
#include "m2a_a750_shaders.h"
#include "m2a_scenario_runner.h"
#include "m2a/m2a_compiler.h"
#include "m2a/m2a_transport.h"

#include <string.h>

static struct m2a_chip_info make_a750_chip(void) {
    struct m2a_chip_info chip;
    memset(&chip, 0, sizeof(chip));
    chip.chip_id = 0x43051401u;
    chip.gpu_id = 750u;
    chip.gen = M2A_GEN_7XX;
    chip.ubwc_version = 4u;
    chip.highest_bank_bit = 16u;
    chip.ubwc_swizzle = 6u;
    return chip;
}

static bool cs_contains_pkt4(const uint32_t *words, uint32_t count, uint32_t reg) {
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (reg >= base && reg < base + n) {
                return true;
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            i += n;
        }
    }
    return false;
}

static bool cs_find_pkt4_val(const uint32_t *words, uint32_t count, uint32_t reg,
                             uint32_t *out_val) {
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

static bool cs_contains_pkt7_op(const uint32_t *words, uint32_t count, uint32_t opcode,
                                uint32_t *out_word0) {
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == opcode) {
                if (out_word0 && i + 1u < count) {
                    *out_word0 = words[i + 1u];
                }
                return true;
            }
            i += n;
        }
    }
    return false;
}

static void test_tex_layout_and_ubwc_downgrade(void) {
    struct m2a_chip_info chip = make_a750_chip();

    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RGBA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 128u;
    td.height = 128u;
    td.mip_levels = 4u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC;

    struct a7xx_tex_layout ubwc_l;
    M2A_ASSERT(a7xx_tex_layout_init(&ubwc_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(ubwc_l.ubwc_enabled);
    M2A_ASSERT(ubwc_l.tile_mode == A7XX_TILE_3);
    M2A_ASSERT(ubwc_l.ubwc_layer_size > 0ULL);

    /* ShaderWrite forces UBWC downgrade off cleanly (docs/HW-A7XX.md §3.4). */
    td.usage_flags |= M2A_TEX_USAGE_SHADER_WRITE;
    struct a7xx_tex_layout no_ubwc_l;
    M2A_ASSERT(a7xx_tex_layout_init(&no_ubwc_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(!no_ubwc_l.ubwc_enabled);
    M2A_ASSERT(no_ubwc_l.ubwc_layer_size == 0ULL);

    /* Depth/stencil forces A7XX_TILE_3 even if LINEAR flag is passed. */
    td.format = M2A_FMT_D24_UNORM_S8_UINT;
    td.mip_levels = 1u;
    td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR;
    struct a7xx_tex_layout ds_l;
    M2A_ASSERT(a7xx_tex_layout_init(&ds_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(ds_l.tile_mode == A7XX_TILE_3);
}

static void test_tex_const64_and_samp16_packing(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RGBA8_SRGB;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 64u;
    td.height = 32u;
    td.mip_levels = 3u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;

    struct a7xx_tex_layout l;
    M2A_ASSERT(a7xx_tex_layout_init(&l, &td, &chip) == M2A_OK);
    M2A_ASSERT(l.tile_mode == A7XX_TILE_LINEAR);

    struct a7xx_tex_view_desc view;
    memset(&view, 0, sizeof(view));
    view.layout = &l;
    view.base_iova = 0x12345000ULL;
    view.mip_count = 3u;
    view.layer_count = 1u;

    uint32_t tc[16];
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &view) == M2A_OK);
    M2A_ASSERT((tc[0] & 0x3u) == A7XX_TILE_LINEAR);
    M2A_ASSERT((tc[0] & (1u << 2)) != 0u); /* SRGB bit */
    M2A_ASSERT(((tc[0] >> 16) & 0xfu) == 2u); /* mip_count - 1 = 2 */
    M2A_ASSERT((tc[1] & 0x7fffu) == 64u);
    M2A_ASSERT(((tc[1] >> 15) & 0x7fffu) == 32u);
    M2A_ASSERT(((tc[2] >> 7) & 0x3fffffu) == a7xx_tex_mip_pitch(&l, 0u));
    M2A_ASSERT(tc[4] == 0x12345000u);

    struct a7xx_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.mag_filter = A7XX_TEX_FILTER_LINEAR;
    sd.min_filter = A7XX_TEX_FILTER_LINEAR;
    sd.mip_filter = A7XX_MIPFILTER_LINEAR;
    sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_t = A7XX_TEX_WRAP_REPEAT;
    sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.max_aniso = 4u;
    sd.max_lod = 3.0f;

    uint32_t samp[4];
    a7xx_pack_tex_samp16(samp, &sd);
    M2A_ASSERT((samp[0] & 1u) == 1u); /* miplinear */
    M2A_ASSERT(((samp[0] >> 1) & 0x3u) == A7XX_TEX_FILTER_LINEAR);
    M2A_ASSERT(((samp[0] >> 5) & 0x7u) == A7XX_TEX_WRAP_CLAMP_TO_EDGE);
    M2A_ASSERT(((samp[0] >> 8) & 0x7u) == A7XX_TEX_WRAP_REPEAT);
    M2A_ASSERT(((samp[0] >> 14) & 0x7u) == 2u); /* 4x aniso */
}

static void test_cso_prebake_and_dirty_dedup(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_bo dummy_vs_bo, dummy_fs_bo;
    memset(&dummy_vs_bo, 0, sizeof(dummy_vs_bo));
    memset(&dummy_fs_bo, 0, sizeof(dummy_fs_bo));
    dummy_vs_bo.iova = 0x10000000ULL;
    dummy_fs_bo.iova = 0x10001000ULL;

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, &dummy_vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, &dummy_fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = &chip;

    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    M2A_ASSERT(pipe.prog_dwords > 0u);
    M2A_ASSERT(cs_contains_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_SP_VS_CTRL_REG0));
    M2A_ASSERT(cs_contains_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_SP_FS_CTRL_REG0));
    M2A_ASSERT(cs_contains_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_HLSQ_UNKNOWN_A9AE));
    M2A_ASSERT(cs_contains_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_VPC_VS_PACK));

    struct a7xx_rasterizer_desc rd;
    memset(&rd, 0, sizeof(rd));
    rd.cull_mode = A7XX_CULL_BACK;
    rd.polygon_mode = A7XX_POLY_FILL;
    struct a7xx_rasterizer_cso rast0, rast1;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast0, &rd) == M2A_OK);
    rd.cull_mode = A7XX_CULL_NONE;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast1, &rd) == M2A_OK);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.attachments[0].blend_enable = true;
    bd.attachments[0].src_color = A7XX_FACTOR_SRC_ALPHA;
    bd.attachments[0].dst_color = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);

    uint32_t cs_buf[1024];
    struct m2a_cs cs = {cs_buf, cs_buf, cs_buf + 1024, NULL, NULL, NULL};

    struct a7xx_gfx_state st;
    a7xx_gfx_state_reset(&st);
    a7xx_gfx_state_bind_pipeline(&st, &pipe);
    a7xx_gfx_state_bind_rasterizer(&st, &rast0);
    a7xx_gfx_state_bind_blend(&st, &blend);
    /* Duplicate bindings must be deduplicated cleanly. */
    a7xx_gfx_state_bind_pipeline(&st, &pipe);
    a7xx_gfx_state_bind_rasterizer(&st, &rast0);
    a7xx_gfx_state_bind_bindless(&st, 1u, 0x20000000ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    a7xx_gfx_state_bind_bindless(&st, 1u, 0x20000000ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    M2A_ASSERT(st.dedup_skips == 3u);

    M2A_ASSERT(a7xx_gfx_state_flush_dirty(&st, &cs) == M2A_OK);
    M2A_ASSERT(st.dirty_mask == 0u);
    M2A_ASSERT(st.cso_flushes == 3u);
    uint32_t dw_first = m2a_cs_dwords(&cs);
    M2A_ASSERT(dw_first > 0u);

    /* Second flush with no changes emits zero dwords. */
    M2A_ASSERT(a7xx_gfx_state_flush_dirty(&st, &cs) == M2A_OK);
    M2A_ASSERT(m2a_cs_dwords(&cs) == dw_first);

    /* Changing only rasterizer emits only rasterizer CSO blob. */
    a7xx_gfx_state_bind_rasterizer(&st, &rast1);
    M2A_ASSERT(st.dirty_mask == A7XX_DIRTY_RAST);
    M2A_ASSERT(a7xx_gfx_state_flush_dirty(&st, &cs) == M2A_OK);
    M2A_ASSERT(m2a_cs_dwords(&cs) == dw_first + rast1.pm4_dwords);
}

static void test_sysmem_render_pass_and_deferred_flush(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *vb_bo = NULL, *ibo_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &ibo_bo) == M2A_OK);

    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(dev);
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .depth_clip_enable = true};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0, 0, 128, 128, 0, 1};
    vpd.scissors[0] = (struct a7xx_scissor){0, 0, 128, 128};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct a7xx_render_draw_cmd draws[2];
    memset(draws, 0, sizeof(draws));
    for (int i = 0; i < 2; i++) {
        draws[i].pipeline = &pipe; draws[i].rast = &rast; draws[i].blend = &blend;
        draws[i].ds = &ds; draws[i].vp = &vp; draws[i].vi = &vi;
        draws[i].vb_count = 1u;
        draws[i].vbs[0] = (struct a7xx_vertex_buffer_ref){vb_bo, 0ULL, 1024u, 32u};
        draws[i].vertex_or_index_count = 3u;
        draws[i].instance_count = 1u;
    }
    draws[1].indexed = true;
    draws[1].index_bo = ibo_bo;
    draws[1].index_size = A7XX_INDEX_16;
    draws[1].max_index_count = 3u;

    /* Verify offline PM4 generation into local CS. */
    uint32_t cs_words[2048];
    struct m2a_cs inspect_cs = {cs_words, cs_words, cs_words + 2048, NULL, NULL, NULL};
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 128u; pass.height = 128u; pass.color_count = 1u;
    pass.colors[0].bo = rt_bo; pass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR; pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.draws = draws; pass.draw_count = 2u; pass.cs = &inspect_cs;

    a7xx_hw_emit_render_pass(NULL, &pass);
    uint32_t dw = m2a_cs_dwords(&inspect_cs);
    M2A_ASSERT(dw > 30u);
    uint32_t marker_val = 0u;
    M2A_ASSERT(cs_contains_pkt7_op(cs_words, dw, M2A_CP_SET_MARKER, &marker_val));
    M2A_ASSERT((marker_val & 0xfu) == M2A_A7XX_RM_DIRECT_RENDER);
    M2A_ASSERT(cs_contains_pkt4(cs_words, dw, M2A_REG_A7XX_RB_MRT(0) + 2u));
    M2A_ASSERT(cs_contains_pkt4(cs_words, dw, M2A_REG_A7XX_RB_BIN_CONTROL));
    M2A_ASSERT(cs_contains_pkt7_op(cs_words, dw, M2A_CP_DRAW_INDX_OFFSET, NULL));
    M2A_ASSERT(cs_contains_pkt7_op(cs_words, dw, M2A_CP_BLIT, NULL));

    /* Now verify deferred CCU flush stays pending on CB until CB commit fires pre-commit hook! */
    pass.cs = NULL;
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &pass);
    struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);
    M2A_ASSERT(fst->hazards != NULL);
    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(ibo_bo); m2a_bo_release(vb_bo); m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo); m2a_bo_release(vs_bo);
    m2a_queue_destroy(q); m2a_device_destroy(dev); m2a_fake_a750_destroy(fctx);
}

static void test_a7xx_blit_packets(void) {
    struct m2a_bo src_bo, dst_bo;
    memset(&src_bo, 0, sizeof(src_bo));
    memset(&dst_bo, 0, sizeof(dst_bo));
    /* Unaligned src IOVA (+16 bytes) exercises TPL1_2D_SRC_CNTL.START_OFFSET_TEXELS. */
    src_bo.iova = 0x30000010ULL;
    dst_bo.iova = 0x40000000ULL;

    struct a7xx_tex_layout dst_l;
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RGBA8_UNORM; td.type = A7XX_TEX_TYPE_2D;
    td.width = 64u; td.height = 64u; td.mip_levels = 1u; td.array_layers = 1u;
    td.samples = 1u; td.usage_flags = M2A_TEX_USAGE_LINEAR | M2A_TEX_USAGE_RENDER_TARGET;
    M2A_ASSERT(a7xx_tex_layout_init(&dst_l, &td, NULL) == M2A_OK);

    struct m2a_blit_op op;
    memset(&op, 0, sizeof(op));
    op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
    op.src_bo = &src_bo; op.src_format = M2A_FMT_RGBA8_UNORM; op.src_pitch = 256u;
    op.dst_bo = &dst_bo; op.dst_layout = &dst_l; op.dst_format = M2A_FMT_RGBA8_UNORM;
    op.width = 64u; op.height = 64u; op.flush_after = true;

    uint32_t words[256];
    struct m2a_cs cs = {words, words, words + 256, NULL, NULL, NULL};
    struct m2a_flush_state fst;
    m2a_flush_state_init(&fst, NULL);
    M2A_ASSERT(a7xx_blit_emit_cs(&cs, &fst, &op) == M2A_OK);

    uint32_t dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(cs_contains_pkt4(words, dw, M2A_REG_A7XX_TPL1_2D_SRC_CNTL));
    M2A_ASSERT(cs_contains_pkt4(words, dw, M2A_REG_A7XX_RB_2D_BLIT_CNTL));
    M2A_ASSERT(cs_contains_pkt4(words, dw, M2A_REG_A7XX_GRAS_2D_SRC_TL_X));
    uint32_t blit_op = 0u;
    M2A_ASSERT(cs_contains_pkt7_op(words, dw, M2A_CP_BLIT, &blit_op));
    M2A_ASSERT(blit_op == 3u);
}

static void test_a7xx_fs_pixlod_bary_and_aliased_mrt(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_bo dummy_vs_bo, dummy_fs_bo;
    memset(&dummy_vs_bo, 0, sizeof(dummy_vs_bo));
    memset(&dummy_fs_bo, 0, sizeof(dummy_fs_bo));
    dummy_vs_bo.iova = 0x10000000ULL;
    dummy_fs_bo.iova = 0x10001000ULL;

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, &dummy_vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, &dummy_fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = &chip;

    for (uint32_t i = 0u; i < 7u; i++) {
        pd.fs.ij_regid[i] = M2A_A7XX_REG_INVALID;
    }
    pd.fs.ij_regid[3] = 0u; /* ij_linear_pixel */
    pd.fs.ij_regid[6] = 2u; /* ij_center_rhw */
    pd.fs.coord_regid = 4u;
    pd.fs.fragcoord_compmask = 0xfu;
    pd.fs.need_full_quad = true;
    pd.fs.need_pixlod = true;
    pd.fs.mrt_regid[0] = M2A_A7XX_REG_INVALID;
    pd.fs.aliased_components = 0xfu;
    pd.vs.vertexid_regid = 0u; /* r0.x must not be treated as REG_INVALID */
    pd.vs.instanceid_regid = M2A_A7XX_REG_INVALID;

    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    uint32_t val = 0u;
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_FS_CTRL_REG0, &val));
    M2A_ASSERT((val & (1u << 23)) != 0u); /* LODPIXMASK */
    M2A_ASSERT((val & (1u << 26)) != 0u); /* PIXLODENABLE */

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_HLSQ_CONTROL_2_REG, &val));
    M2A_ASSERT_EQ_U64((val >> 24) & 0xffu, 2ULL); /* ij_regid[6] center_rhw */

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_HLSQ_CONTROL_3_REG, &val));
    M2A_ASSERT_EQ_U64(val & 0xffu, (uint64_t)M2A_A7XX_REG_INVALID);
    M2A_ASSERT_EQ_U64((val >> 8) & 0xffu, 0ULL); /* ij_regid[3] linear_pix */
    M2A_ASSERT_EQ_U64((val >> 16) & 0xffu, (uint64_t)M2A_A7XX_REG_INVALID);
    M2A_ASSERT_EQ_U64((val >> 24) & 0xffu, (uint64_t)M2A_A7XX_REG_INVALID);

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_HLSQ_CONTROL_4_REG, &val));
    M2A_ASSERT_EQ_U64((val >> 16) & 0xffu, 4ULL); /* coord_regid */

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_GRAS_CNTL, &val));
    M2A_ASSERT((val & (1u << 3)) != 0u);
    M2A_ASSERT_EQ_U64((val >> 6) & 0xfu, 0xfULL);

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_RB_RENDER_CONTROL1, &val));
    M2A_ASSERT_EQ_U64((val >> 4) & 0x3u, 0ULL);
    M2A_ASSERT((val & (1u << 6)) != 0u);

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_VFD_CONTROL_1, &val));
    M2A_ASSERT_EQ_U64(val & 0xffu, 0ULL); /* r0.x preserved for vertexid */
    M2A_ASSERT_EQ_U64((val >> 8) & 0xffu, (uint64_t)M2A_A7XX_REG_INVALID);

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_FS_OUTPUT(0), &val));
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_FS_RENDER_COMPONENTS, &val));
    M2A_ASSERT_EQ_U64(val, 0xfULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_RB_RENDER_COMPONENTS, &val));
    M2A_ASSERT_EQ_U64(val, 0xfULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL, &val));
    M2A_ASSERT_EQ_U64(val, 1ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS, &val));
    M2A_ASSERT_EQ_U64(val, 0xfULL);

    /* Per-sample interpolation forces FRAGCOORDSAMPLEMODE=3 and need_size_persamp. */
    pd.fs.ij_regid[5] = 6u; /* ij_linear_sample */
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_RB_RENDER_CONTROL1, &val));
    M2A_ASSERT_EQ_U64((val >> 4) & 0x3u, 3ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_GRAS_LRZ_PS_INPUT_CNTL, &val));
    M2A_ASSERT_EQ_U64((val >> 1) & 0x3u, 3ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_RB_SAMPLE_CNTL, &val));
    M2A_ASSERT_EQ_U64(val, 1ULL);
}

static uint32_t f32_bits(float v) {
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static void test_viewport_yflip_guardband_and_scissor_clamping(void) {
    struct a7xx_viewport_scissor_desc upright_d;
    memset(&upright_d, 0, sizeof(upright_d));
    upright_d.viewport_count = 1u;
    upright_d.viewports[0] = (struct a7xx_viewport){10.0f, 20.0f, 200.0f, 120.0f, 0.0f, 1.0f};
    upright_d.scissors[0] = (struct a7xx_scissor){10u, 20u, 200u, 120u};

    struct a7xx_viewport_scissor_desc flipped_d = upright_d;
    flipped_d.viewports[0].y = 20.0f + 120.0f;
    flipped_d.viewports[0].height = -120.0f;

    struct a7xx_viewport_scissor_cso upright_cso, flipped_cso;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&upright_cso, &upright_d) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&flipped_cso, &flipped_d) == M2A_OK);

    uint32_t up_xoff = 0u, up_xscale = 0u, up_yoff = 0u, up_yscale = 0u;
    uint32_t fl_xoff = 0u, fl_xscale = 0u, fl_yoff = 0u, fl_yscale = 0u;
    M2A_ASSERT(cs_find_pkt4_val(upright_cso.pm4_blob, upright_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_VPORT(0) + 0u, &up_xoff));
    M2A_ASSERT(cs_find_pkt4_val(upright_cso.pm4_blob, upright_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_VPORT(0) + 1u, &up_xscale));
    M2A_ASSERT(cs_find_pkt4_val(upright_cso.pm4_blob, upright_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_VPORT(0) + 2u, &up_yoff));
    M2A_ASSERT(cs_find_pkt4_val(upright_cso.pm4_blob, upright_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_VPORT(0) + 3u, &up_yscale));

    M2A_ASSERT(cs_find_pkt4_val(flipped_cso.pm4_blob, flipped_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_VPORT(0) + 0u, &fl_xoff));
    M2A_ASSERT(cs_find_pkt4_val(flipped_cso.pm4_blob, flipped_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_VPORT(0) + 1u, &fl_xscale));
    M2A_ASSERT(cs_find_pkt4_val(flipped_cso.pm4_blob, flipped_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_VPORT(0) + 2u, &fl_yoff));
    M2A_ASSERT(cs_find_pkt4_val(flipped_cso.pm4_blob, flipped_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_VPORT(0) + 3u, &fl_yscale));

    M2A_ASSERT_EQ_U64(fl_xoff, up_xoff);
    M2A_ASSERT_EQ_U64(fl_xscale, up_xscale);
    M2A_ASSERT_EQ_U64(fl_yoff, f32_bits(80.0f));
    M2A_ASSERT_EQ_U64(fl_yoff, up_yoff);
    M2A_ASSERT_EQ_U64(up_yscale, f32_bits(60.0f));
    M2A_ASSERT_EQ_U64(fl_yscale, f32_bits(-60.0f));

    uint32_t up_gb = 0u, fl_gb = 0u;
    M2A_ASSERT(cs_find_pkt4_val(upright_cso.pm4_blob, upright_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_GUARDBAND_CLIP_ADJ, &up_gb));
    M2A_ASSERT(cs_find_pkt4_val(flipped_cso.pm4_blob, flipped_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_CL_GUARDBAND_CLIP_ADJ, &fl_gb));
    M2A_ASSERT_EQ_U64(fl_gb, up_gb);

    uint32_t up_vsc0 = 0u, up_vsc1 = 0u, fl_vsc0 = 0u, fl_vsc1 = 0u;
    M2A_ASSERT(cs_find_pkt4_val(upright_cso.pm4_blob, upright_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_SC_VIEWPORT_SCISSOR(0) + 0u, &up_vsc0));
    M2A_ASSERT(cs_find_pkt4_val(upright_cso.pm4_blob, upright_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_SC_VIEWPORT_SCISSOR(0) + 1u, &up_vsc1));
    M2A_ASSERT(cs_find_pkt4_val(flipped_cso.pm4_blob, flipped_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_SC_VIEWPORT_SCISSOR(0) + 0u, &fl_vsc0));
    M2A_ASSERT(cs_find_pkt4_val(flipped_cso.pm4_blob, flipped_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_SC_VIEWPORT_SCISSOR(0) + 1u, &fl_vsc1));
    M2A_ASSERT_EQ_U64(fl_vsc0, up_vsc0);
    M2A_ASSERT_EQ_U64(fl_vsc1, up_vsc1);

    /* Negative origin + negative extents must clamp cleanly to min>=0 without 0x7fff underflow. */
    struct a7xx_viewport_scissor_desc neg_d;
    memset(&neg_d, 0, sizeof(neg_d));
    neg_d.viewport_count = 1u;
    neg_d.viewports[0] = (struct a7xx_viewport){-5.0f, 30.0f, -10.0f, -50.0f, 0.0f, 1.0f};
    neg_d.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_viewport_scissor_cso neg_cso;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&neg_cso, &neg_d) == M2A_OK);
    uint32_t nvsc0 = 0u, nvsc1 = 0u;
    M2A_ASSERT(cs_find_pkt4_val(neg_cso.pm4_blob, neg_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_SC_VIEWPORT_SCISSOR(0) + 0u, &nvsc0));
    M2A_ASSERT(cs_find_pkt4_val(neg_cso.pm4_blob, neg_cso.pm4_dwords,
                                M2A_REG_A7XX_GRAS_SC_VIEWPORT_SCISSOR(0) + 1u, &nvsc1));
    M2A_ASSERT_EQ_U64(nvsc0, 0u);
    M2A_ASSERT_EQ_U64(nvsc1 & 0x7fffu, 0u);
    M2A_ASSERT_EQ_U64((nvsc1 >> 16) & 0x7fffu, 29u);
}

static void test_a7xx_vs_direct_driver_params_and_init_hw_consts(void) {
    struct m2a_chip_info chip = make_a750_chip();
    uint32_t init_words[512];
    struct m2a_cs init_cs = {init_words, init_words, init_words + 512, NULL, NULL, NULL};
    a7xx_hw_emit_init_hw(&init_cs, &chip);
    uint32_t init_dw = m2a_cs_dwords(&init_cs);

    uint32_t val = 0u;
    M2A_ASSERT(cs_find_pkt4_val(init_words, init_dw, M2A_REG_A7XX_HLSQ_VS_CNTL, &val));
    M2A_ASSERT_EQ_U64(val, ((8u >> 2) & 0xffu) | (1u << 8));
    M2A_ASSERT(cs_find_pkt4_val(init_words, init_dw, M2A_REG_A7XX_VFD_CONTROL_2, &val));
    M2A_ASSERT_EQ_U64(val, 0x0000fcfcu);
    M2A_ASSERT(cs_find_pkt4_val(init_words, init_dw, M2A_REG_A7XX_VFD_CONTROL_3, &val));
    M2A_ASSERT_EQ_U64(val, 0xfcfcfcfcu);
    M2A_ASSERT(cs_find_pkt4_val(init_words, init_dw, M2A_REG_A7XX_VFD_CONTROL_4, &val));
    M2A_ASSERT_EQ_U64(val, 0x000000fcu);
    M2A_ASSERT(cs_find_pkt4_val(init_words, init_dw, M2A_REG_A7XX_VFD_CONTROL_5, &val));
    M2A_ASSERT_EQ_U64(val, 0x0000fcfcu);
    M2A_ASSERT(cs_find_pkt4_val(init_words, init_dw, M2A_REG_A7XX_SP_HS_CONFIG, &val));
    M2A_ASSERT_EQ_U64(val, 0u);
    M2A_ASSERT(cs_find_pkt4_val(init_words, init_dw, M2A_REG_A7XX_SP_DS_CONFIG, &val));
    M2A_ASSERT_EQ_U64(val, 0u);
    M2A_ASSERT(cs_find_pkt4_val(init_words, init_dw, M2A_REG_A7XX_SP_GS_CONFIG, &val));
    M2A_ASSERT_EQ_U64(val, 0u);

    uint32_t bc_words[32];
    struct m2a_cs bc_cs = {bc_words, bc_words, bc_words + 32, NULL, NULL, NULL};
    a7xx_hw_emit_border_color_base(&bc_cs, 0x12345600ULL);
    uint32_t bc_dw = m2a_cs_dwords(&bc_cs);
    M2A_ASSERT(cs_find_pkt4_val(bc_words, bc_dw,
                                M2A_REG_A7XX_SP_TP_BORDER_COLOR_BASE_ADDR_LO, &val));
    M2A_ASSERT_EQ_U64(val, 0x12345600u);
    M2A_ASSERT(cs_find_pkt4_val(bc_words, bc_dw,
                                M2A_REG_A7XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR_LO, &val));
    M2A_ASSERT_EQ_U64(val, 0x12345600u);

    /* Direct VS driver_params load when has_driver_params_ubo == false. */
    struct m2a_bo vs_bo, fs_bo, rt_bo;
    memset(&vs_bo, 0, sizeof(vs_bo));
    memset(&fs_bo, 0, sizeof(fs_bo));
    memset(&rt_bo, 0, sizeof(rt_bo));
    vs_bo.iova = 0x10000000ULL;
    fs_bo.iova = 0x10001000ULL;
    rt_bo.iova = 0x10010000ULL;

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, &vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, &fs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.constlen_vec4 = 8u;
    pd.vs.num_driver_params = 4u;
    pd.vs.driver_params_dst_vec4 = 4u;
    pd.vs.has_driver_params_ubo = false;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = &chip;

    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    M2A_ASSERT(pipe.vs_direct_driver_params);
    M2A_ASSERT_EQ_U64(pipe.vs_driver_params_dst_vec4, 4u);
    M2A_ASSERT(cs_contains_pkt7_op(pipe.prog_blob, pipe.prog_dwords,
                                   M2A_CP_LOAD_STATE6_GEOM, NULL));

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .depth_clip_enable = true};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 64.0f, 64.0f, -64.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_vertex_input_desc vid = {0};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe;
    draw.rast = &rast;
    draw.blend = &blend;
    draw.ds = &ds;
    draw.vp = &vp;
    draw.vi = &vi;
    draw.vertex_or_index_count = 4u;
    draw.instance_count = 2u;
    draw.vertex_offset = 7;
    draw.first_instance = 11u;

    uint32_t rp_words[1024];
    struct m2a_cs rp_cs = {rp_words, rp_words, rp_words + 1024, NULL, NULL, NULL};
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 64u; pass.height = 64u; pass.color_count = 1u;
    pass.colors[0].bo = &rt_bo; pass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR; pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.draws = &draw; pass.draw_count = 1u; pass.cs = &rp_cs;
    a7xx_hw_emit_render_pass(NULL, &pass);

    uint32_t ls6_w0 = 0u;
    M2A_ASSERT(cs_contains_pkt7_op(rp_words, m2a_cs_dwords(&rp_cs),
                                   M2A_CP_LOAD_STATE6_GEOM, &ls6_w0));
    M2A_ASSERT_EQ_U64(ls6_w0 & 0x3fffu, 4u);
}

static void test_partially_aliased_mrt_and_bindless_ntex_zero(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_bo vs_bo, fs_bo;
    memset(&vs_bo, 0, sizeof(vs_bo));
    memset(&fs_bo, 0, sizeof(fs_bo));
    vs_bo.iova = 0x100000ULL;
    fs_bo.iova = 0x200000ULL;

    struct m2a_shader_bin vs_bin, fs_bin;
    memset(&vs_bin, 0, sizeof(vs_bin));
    vs_bin.stage = M2A_SHADER_STAGE_VERTEX;
    vs_bin.code_bytes = 128u;
    vs_bin.full_regs = 2u;
    vs_bin.branchstack = 1u;
    vs_bin.bindless_tex = true;
    vs_bin.bindless_samp = true;
    vs_bin.num_textures = 2u;
    vs_bin.num_samplers = 2u;
    vs_bin.writes_pos = true;
    vs_bin.outputs_count = 1u;
    vs_bin.outputs[0] = (struct m2a_shader_io){
        .slot = M2A_NIR_VARYING_SLOT_POS, .regid = 0u, .compmask = 0xfu,
    };

    memset(&fs_bin, 0, sizeof(fs_bin));
    fs_bin.stage = M2A_SHADER_STAGE_FRAGMENT;
    fs_bin.code_bytes = 128u;
    fs_bin.full_regs = 2u;
    fs_bin.branchstack = 1u;
    fs_bin.uses_fbfetch = true;
    fs_bin.num_samplers = 1u;
    fs_bin.outputs_count = 2u;
    /* MRT0 live in r0.x..w; MRT1 invalid regid (0xfc) with partial 2-comp alias (0x3). */
    fs_bin.outputs[0] = (struct m2a_shader_io){
        .slot = M2A_NIR_FRAG_RESULT_DATA0, .regid = 0u, .compmask = 0u, .bary = 0u,
    };
    fs_bin.outputs[1] = (struct m2a_shader_io){
        .slot = M2A_NIR_FRAG_RESULT_DATA0 + 1u,
        .regid = M2A_A7XX_REG_INVALID,
        .compmask = 0x3u,
        .bary = 0x3u,
    };

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.prim_type = A7XX_PRIM_TRISTRIP;
    pd.mrt_count = 2u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_SRGB;
    pd.mrt_formats[1] = M2A_FMT_RG8_UNORM;
    pd.vs.shader_bo = &vs_bo;
    pd.vs.shader_bytes = 128u;
    pd.vs.merged_regs = true;
    pd.fs.shader_bo = &fs_bo;
    pd.fs.shader_bytes = 128u;
    pd.fs.merged_regs = true;
    pd.chip = &chip;

    bool uses_fb = false;
    a7xx_vs_desc_apply_shader_bin(&pd.vs, &vs_bin);
    a7xx_fs_desc_apply_shader_bin(&pd.fs, &fs_bin, &uses_fb);
    M2A_ASSERT(uses_fb);
    M2A_ASSERT_EQ_U64(pd.vs.num_samp, 0ULL);
    M2A_ASSERT_EQ_U64(pd.fs.num_samp, 0ULL);
    M2A_ASSERT(pd.fs.uses_bindless_tex);
    M2A_ASSERT_EQ_U64(pd.fs.aliased_components, 0x30ULL);

    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    uint32_t val = 0u;
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_FS_RENDER_COMPONENTS, &val));
    M2A_ASSERT_EQ_U64(val, 0x3fULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_RB_RENDER_COMPONENTS, &val));
    M2A_ASSERT_EQ_U64(val, 0x3fULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL, &val));
    M2A_ASSERT_EQ_U64(val, 1ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS, &val));
    M2A_ASSERT_EQ_U64(val, 0x30ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_FS_OUTPUT(1u), &val));
    M2A_ASSERT_EQ_U64(val, 0xfcULL);

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_VS_CONFIG, &val));
    M2A_ASSERT((val & (1u << 0)) != 0u);
    M2A_ASSERT_EQ_U64((val >> 9) & 0xffu, 0ULL);  /* NTEX == 0 */
    M2A_ASSERT_EQ_U64((val >> 17) & 0x1fu, 0ULL); /* NSAMP == 0 */

    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords,
                                M2A_REG_A7XX_SP_FS_CONFIG, &val));
    M2A_ASSERT((val & (1u << 0)) != 0u);
    M2A_ASSERT_EQ_U64((val >> 9) & 0xffu, 0ULL);  /* NTEX == 0 */
    M2A_ASSERT_EQ_U64((val >> 17) & 0x1fu, 0ULL); /* NSAMP == 0 */
}

static void test_w17_late_z_persamp_and_write_mask_none(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_bo vs_bo, fs_bo;
    memset(&vs_bo, 0, sizeof(vs_bo));
    memset(&fs_bo, 0, sizeof(fs_bo));
    vs_bo.iova = 0x100000ULL;
    fs_bo.iova = 0x200000ULL;

    /* 1. Depth-writing FS (posz_regid=4, writes_pos=true) forces A6XX_LATE_Z (1) when
     * flushed with depth_test_enable=true; switching back to normal FS restores EARLY_Z (0),
     * including 2D draws with has_depth=false, depth_test_enable=false (never EARLY_LRZ_LATE_Z=2). */
    struct a7xx_graphics_pipeline_desc pd_z, pd_normal, pd_fbf;
    memset(&pd_z, 0, sizeof(pd_z));
    fill_vs_pos_col_desc(&pd_z.vs, &vs_bo, 0ULL);
    fill_fs_col_desc(&pd_z.fs, &fs_bo, 0ULL);
    pd_z.fs.posz_regid = 4u;
    pd_z.fs.writes_pos = true;
    pd_z.prim_type = A7XX_PRIM_TRISTRIP;
    pd_z.mrt_count = 1u;
    pd_z.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd_z.chip = &chip;

    memset(&pd_normal, 0, sizeof(pd_normal));
    fill_vs_pos_col_desc(&pd_normal.vs, &vs_bo, 0ULL);
    fill_fs_col_desc(&pd_normal.fs, &fs_bo, 0ULL);
    pd_normal.prim_type = A7XX_PRIM_TRISTRIP;
    pd_normal.mrt_count = 1u;
    pd_normal.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd_normal.chip = &chip;

    struct a7xx_graphics_pipeline pipe_z, pipe_normal, pipe_fbf;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_z, &pd_z) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_normal, &pd_normal) == M2A_OK);
    M2A_ASSERT(pipe_z.fs_force_late_z);
    M2A_ASSERT(!pipe_normal.fs_force_late_z);

    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.has_depth = true;
    dsd.depth_test_enable = true;
    dsd.depth_write_enable = true;
    dsd.depth_compare_op = A7XX_CMP_GEQUAL;
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    M2A_ASSERT(ds_cso.depth_test_enable);
    M2A_ASSERT(ds_cso.depth_write_enable);

    uint32_t cs_buf[1024];
    struct m2a_cs cs = {cs_buf, cs_buf, cs_buf + 1024, NULL, NULL, NULL};
    struct a7xx_gfx_state st;
    a7xx_gfx_state_reset(&st);
    a7xx_gfx_state_bind_depth_stencil(&st, &ds_cso);
    a7xx_gfx_state_bind_pipeline(&st, &pipe_z);
    M2A_ASSERT(a7xx_gfx_state_flush_dirty(&st, &cs) == M2A_OK);

    uint32_t rb_zmode = 99u, su_zmode = 99u;
    M2A_ASSERT(cs_find_pkt4_val(cs_buf, m2a_cs_dwords(&cs),
                                M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, &rb_zmode));
    M2A_ASSERT(cs_find_pkt4_val(cs_buf, m2a_cs_dwords(&cs),
                                M2A_REG_A7XX_GRAS_SU_DEPTH_PLANE_CNTL, &su_zmode));
    M2A_ASSERT_EQ_U64(rb_zmode, 1ULL);
    M2A_ASSERT_EQ_U64(su_zmode, 1ULL);

    uint32_t start_normal = m2a_cs_dwords(&cs);
    a7xx_gfx_state_bind_pipeline(&st, &pipe_normal);
    M2A_ASSERT(a7xx_gfx_state_flush_dirty(&st, &cs) == M2A_OK);
    M2A_ASSERT(cs_find_pkt4_val(cs_buf + start_normal,
                                m2a_cs_dwords(&cs) - start_normal,
                                M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, &rb_zmode));
    M2A_ASSERT(cs_find_pkt4_val(cs_buf + start_normal,
                                m2a_cs_dwords(&cs) - start_normal,
                                M2A_REG_A7XX_GRAS_SU_DEPTH_PLANE_CNTL, &su_zmode));
    M2A_ASSERT_EQ_U64(rb_zmode, 0ULL);
    M2A_ASSERT_EQ_U64(su_zmode, 0ULL);

    struct a7xx_depth_stencil_desc dsd_no_depth;
    memset(&dsd_no_depth, 0, sizeof(dsd_no_depth));
    struct a7xx_depth_stencil_cso ds_no_depth;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_no_depth, &dsd_no_depth) == M2A_OK);
    uint32_t start_2d = m2a_cs_dwords(&cs);
    a7xx_gfx_state_bind_depth_stencil(&st, &ds_no_depth);
    M2A_ASSERT(a7xx_gfx_state_flush_dirty(&st, &cs) == M2A_OK);
    M2A_ASSERT(cs_find_pkt4_val(cs_buf + start_2d,
                                m2a_cs_dwords(&cs) - start_2d,
                                M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, &rb_zmode));
    M2A_ASSERT(cs_find_pkt4_val(cs_buf + start_2d,
                                m2a_cs_dwords(&cs) - start_2d,
                                M2A_REG_A7XX_GRAS_SU_DEPTH_PLANE_CNTL, &su_zmode));
    M2A_ASSERT_EQ_U64(rb_zmode, 0ULL);
    M2A_ASSERT_EQ_U64(su_zmode, 0ULL);

    struct a7xx_depth_stencil_desc dsd_late = dsd;
    dsd_late.late_z = true;
    struct a7xx_depth_stencil_cso ds_late_z;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_late_z, &dsd_late) == M2A_OK);
    M2A_ASSERT(cs_find_pkt4_val(ds_late_z.pm4_blob, ds_late_z.pm4_dwords,
                                M2A_REG_A7XX_RB_DEPTH_PLANE_CNTL, &rb_zmode));
    M2A_ASSERT(cs_find_pkt4_val(ds_late_z.pm4_blob, ds_late_z.pm4_dwords,
                                M2A_REG_A7XX_GRAS_SU_DEPTH_PLANE_CNTL, &su_zmode));
    M2A_ASSERT_EQ_U64(rb_zmode, 1ULL);
    M2A_ASSERT_EQ_U64(su_zmode, 1ULL);

    /* 2. FB-fetch with samp_id_regid=12 and per_samp=false keeps RB/GRAS_SAMPLE_CNTL=0
     * and FRAGCOORDSAMPLEMODE=0 (CENTER), while preserving SAMPLEID bit in RB_RENDER_CONTROL1. */
    memset(&pd_fbf, 0, sizeof(pd_fbf));
    fill_vs_pos_col_desc(&pd_fbf.vs, &vs_bo, 0ULL);
    fill_fs_col_desc(&pd_fbf.fs, &fs_bo, 0ULL);
    pd_fbf.fs.uses_fb_fetch = true;
    pd_fbf.fs.samp_id_regid = 12u;
    pd_fbf.fs.coord_regid = 4u;
    pd_fbf.fs.zwcoord_regid = 6u;
    pd_fbf.fs.fragcoord_compmask = 0xfu;
    pd_fbf.fs.per_samp = false;
    pd_fbf.prim_type = A7XX_PRIM_TRISTRIP;
    pd_fbf.mrt_count = 1u;
    pd_fbf.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd_fbf.chip = &chip;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fbf, &pd_fbf) == M2A_OK);

    uint32_t val = 99u;
    M2A_ASSERT(cs_find_pkt4_val(pipe_fbf.prog_blob, pipe_fbf.prog_dwords,
                                M2A_REG_A7XX_RB_SAMPLE_CNTL, &val));
    M2A_ASSERT_EQ_U64(val, 0ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe_fbf.prog_blob, pipe_fbf.prog_dwords,
                                M2A_REG_A7XX_GRAS_SAMPLE_CNTL, &val));
    M2A_ASSERT_EQ_U64(val, 0ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe_fbf.prog_blob, pipe_fbf.prog_dwords,
                                M2A_REG_A7XX_RB_RENDER_CONTROL1, &val));
    M2A_ASSERT((val & (1u << 3)) != 0u);
    M2A_ASSERT_EQ_U64((val >> 4) & 0x3u, 0ULL); /* FRAGCOORD_CENTER */
    M2A_ASSERT(cs_find_pkt4_val(pipe_fbf.prog_blob, pipe_fbf.prog_dwords,
                                M2A_REG_A7XX_GRAS_LRZ_PS_INPUT_CNTL, &val));
    M2A_ASSERT_EQ_U64(val, 1ULL);

    pd_fbf.fs.per_samp = true;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fbf, &pd_fbf) == M2A_OK);
    M2A_ASSERT(cs_find_pkt4_val(pipe_fbf.prog_blob, pipe_fbf.prog_dwords,
                                M2A_REG_A7XX_RB_SAMPLE_CNTL, &val));
    M2A_ASSERT_EQ_U64(val, 1ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe_fbf.prog_blob, pipe_fbf.prog_dwords,
                                M2A_REG_A7XX_GRAS_SAMPLE_CNTL, &val));
    M2A_ASSERT_EQ_U64(val, 1ULL);
    M2A_ASSERT(cs_find_pkt4_val(pipe_fbf.prog_blob, pipe_fbf.prog_dwords,
                                M2A_REG_A7XX_RB_RENDER_CONTROL1, &val));
    M2A_ASSERT_EQ_U64((val >> 4) & 0x3u, 3ULL); /* FRAGCOORD_SAMPLE */

    /* 3. Blend CSO: write_mask_none=true emits component_enable=0, default zero emits 0xf. */
    struct a7xx_blend_desc bd;
    struct a7xx_blend_cso b_cso;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.attachments[0].write_mask = 0u;
    bd.attachments[0].write_mask_none = true;
    M2A_ASSERT(a7xx_blend_cso_bake(&b_cso, &bd) == M2A_OK);
    M2A_ASSERT(cs_find_pkt4_val(b_cso.pm4_blob, b_cso.pm4_dwords,
                                M2A_REG_A7XX_RB_MRT(0), &val));
    M2A_ASSERT_EQ_U64((val >> 7) & 0xfu, 0ULL);

    bd.attachments[0].write_mask_none = false;
    M2A_ASSERT(a7xx_blend_cso_bake(&b_cso, &bd) == M2A_OK);
    M2A_ASSERT(cs_find_pkt4_val(b_cso.pm4_blob, b_cso.pm4_dwords,
                                M2A_REG_A7XX_RB_MRT(0), &val));
    M2A_ASSERT_EQ_U64((val >> 7) & 0xfu, 0xfULL);
}

static void test_w19_gmem_pipeline_switch_emits_wfi_before_hlsq_inval(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);

    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe0, pipe1;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe0, &pd) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe1, &pd) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .depth_clip_enable = true};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0, 0, 64, 64, 0, 1};
    vpd.scissors[0] = (struct a7xx_scissor){0, 0, 64, 64};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 64u;
    pass.height = 64u;
    pass.color_count = 1u;
    pass.colors[0].bo = rt_bo;
    pass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.chip = chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);

    a7xx_render_bind_pipeline(enc, &pipe0);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_after_draw0 = m2a_cs_dwords(&enc->draw_cs);

    /* Draw 1 switches pipeline -> emits CP_SET_DRAW_STATE group 0 WITHOUT mid-RP CP_WAIT_FOR_IDLE. */
    a7xx_render_bind_pipeline(enc, &pipe1);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_after_draw1 = m2a_cs_dwords(&enc->draw_cs);

    /* Draw 2 keeps pipe1 and identical offsets/consts -> skips BOTH Group 0 and Group 9 CP_SET_DRAW_STATE. */
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_after_draw2 = m2a_cs_dwords(&enc->draw_cs);

    /* Draw 3 keeps pipe1 but changes first_vertex -> emits CP_SET_DRAW_STATE with ONLY Group 9. */
    a7xx_render_draw(enc, 3u, 1u, 3u, 0u);
    uint32_t dw_after_draw3 = m2a_cs_dwords(&enc->draw_cs);

    const uint32_t *draw_words = enc->draw_cs.start;
    M2A_ASSERT(draw_words != NULL);
    M2A_ASSERT(enc->state_cs_bo != NULL);
    M2A_ASSERT(dw_after_draw1 > dw_after_draw0);
    M2A_ASSERT(dw_after_draw2 > dw_after_draw1);
    M2A_ASSERT(dw_after_draw3 > dw_after_draw2);

    /* None of Draw 0/1/2/3 emit CP_WAIT_FOR_IDLE inside draw_cs when using CP_SET_DRAW_STATE. */
    M2A_ASSERT(!cs_contains_pkt7_op(draw_words, dw_after_draw3, M2A_CP_WAIT_FOR_IDLE, NULL));
    /* Draw 0 starts with CP_SET_DRAW_STATE containing Group 0 (pipeline) and Group 9 (consts+VFD). */
    M2A_ASSERT((draw_words[0] & 0xf07f0000u) == (M2A_PM4_TYPE7_HDR_TAG | (M2A_CP_SET_DRAW_STATE << 16)));
    M2A_ASSERT_EQ_U64((draw_words[1] >> 24) & 0x1fu, 0u);
    /* Draw 1 starts with CP_SET_DRAW_STATE containing Group 0 (pipe1 switch) and Group 7/9. */
    M2A_ASSERT((draw_words[dw_after_draw0] & 0xf07f0000u) == (M2A_PM4_TYPE7_HDR_TAG | (M2A_CP_SET_DRAW_STATE << 16)));
    M2A_ASSERT_EQ_U64((draw_words[dw_after_draw0 + 1u] >> 24) & 0x1fu, 0u);
    /* Draw 2 has unchanged state & offsets -> zero CP_SET_DRAW_STATE packets emitted. */
    M2A_ASSERT(!cs_contains_pkt7_op(draw_words + dw_after_draw1, dw_after_draw2 - dw_after_draw1,
                                     M2A_CP_SET_DRAW_STATE, NULL));
    /* Draw 3 changes first_vertex -> starts with CP_SET_DRAW_STATE containing only Group 9. */
    M2A_ASSERT((draw_words[dw_after_draw2] & 0xf07f0000u) == (M2A_PM4_TYPE7_HDR_TAG | (M2A_CP_SET_DRAW_STATE << 16)));
    M2A_ASSERT_EQ_U64((draw_words[dw_after_draw2 + 1u] >> 24) & 0x1fu, 9u);

    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static uint32_t cs_count_pkt7_val(const uint32_t *words, uint32_t count, uint32_t opcode,
                                  uint32_t mask, uint32_t match_val) {
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == opcode && n > 0u && i + 1u < count && (words[i + 1u] & mask) == match_val) {
                hits++;
            }
            i += n;
        }
    }
    return hits;
}

struct flush_capture_spy {
    const struct m2a_transport_ops *real;
    void                           *real_ctx;
    struct m2a_bo                  *cmd_bos[16];
    uint32_t                        cmd_bo_count;
    uint32_t                        captured_words[512];
    uint32_t                        captured_dwords;
};

static struct flush_capture_spy g_flush_spy;

static m2a_status_t flush_spy_bo_alloc(void *ctx, uint64_t bytes, uint32_t flags,
                                       struct m2a_bo *out) {
    m2a_status_t st = g_flush_spy.real->bo_alloc(ctx, bytes, flags, out);
    if (st == M2A_OK && (flags & M2A_BO_CMD_STREAM) && g_flush_spy.cmd_bo_count < 16u) {
        g_flush_spy.cmd_bos[g_flush_spy.cmd_bo_count++] = out;
    }
    return st;
}

static m2a_status_t flush_spy_submit(void *ctx, uint64_t qid,
                                     const struct m2a_ib *ibs, uint32_t ib_count,
                                     const struct m2a_sync_point *waits, uint32_t wait_count,
                                     const struct m2a_sync_point *signals, uint32_t signal_count,
                                     uint64_t *out_fence) {
    if (ib_count > 0u && ibs && g_flush_spy.captured_dwords == 0u) {
        uint32_t last_idx = ib_count - 1u;
        uint64_t target_iova = ibs[last_idx].iova;
        uint32_t target_dw = ibs[last_idx].dwords;
        for (uint32_t i = 0u; i < g_flush_spy.cmd_bo_count; i++) {
            struct m2a_bo *bo = g_flush_spy.cmd_bos[i];
            if (bo && bo->cpu_ptr && target_iova >= bo->iova &&
                target_iova < bo->iova + bo->alloc_size) {
                uint64_t off = target_iova - bo->iova;
                uint32_t copy_dw = target_dw < 512u ? target_dw : 512u;
                if (off + (uint64_t)copy_dw * 4ULL <= bo->alloc_size) {
                    memcpy(g_flush_spy.captured_words, (const uint8_t *)bo->cpu_ptr + off,
                           (size_t)copy_dw * 4u);
                    g_flush_spy.captured_dwords = copy_dw;
                }
                break;
            }
        }
    }
    return g_flush_spy.real->submit(ctx, qid, ibs, ib_count, waits, wait_count,
                                    signals, signal_count, out_fence);
}

static void test_a7xx_blit_turnip_a750_parity(void) {
    struct m2a_chip_info chip = make_a750_chip();
    const uint32_t expected_tc =
        M2A_CP_SET_THREAD_BR | M2A_CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE;
    const uint32_t tc_mask = 0x3u | M2A_CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE;

    /* 1. Aligned src IOVA with unaligned src_pitch (16 B): must use IMG_BUFFER + RB_CCU_CNTL2 + zero NORM + zero FLAGS. */
    struct m2a_bo src_bo, dst_bo;
    memset(&src_bo, 0, sizeof(src_bo));
    memset(&dst_bo, 0, sizeof(dst_bo));
    src_bo.iova = 0x30000000ULL;
    dst_bo.iova = 0x40000000ULL;

    /* Verify 8bpp (R8_UNORM) disables UBWC on FD750 (A750) while falling back to linear for width < 16. */
    struct a7xx_tex_desc r8_td;
    memset(&r8_td, 0, sizeof(r8_td));
    r8_td.format = M2A_FMT_R8_UNORM;
    r8_td.type = A7XX_TEX_TYPE_2D;
    r8_td.width = 128u;
    r8_td.height = 128u;
    r8_td.mip_levels = 5u;
    r8_td.array_layers = 1u;
    r8_td.samples = 1u;
    r8_td.usage_flags =
        M2A_TEX_USAGE_ALLOW_UBWC | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout r8_l;
    M2A_ASSERT(a7xx_tex_layout_init(&r8_l, &r8_td, &chip) == M2A_OK);
    M2A_ASSERT(!r8_l.ubwc_enabled);
    M2A_ASSERT_EQ_U64(r8_l.ubwc_layer_size, 0ULL);
    M2A_ASSERT(!r8_l.tile_all);
    M2A_ASSERT_EQ_U64(a7xx_tex_mip_tile_mode(&r8_l, 0u), (uint32_t)A7XX_TILE_3);
    M2A_ASSERT_EQ_U64(a7xx_tex_mip_tile_mode(&r8_l, 4u), (uint32_t)A7XX_TILE_LINEAR);

    struct a7xx_tex_desc ubwc_td = r8_td;
    ubwc_td.format = M2A_FMT_RGBA8_UNORM;
    struct a7xx_tex_layout ubwc_l;
    M2A_ASSERT(a7xx_tex_layout_init(&ubwc_l, &ubwc_td, &chip) == M2A_OK);
    M2A_ASSERT(ubwc_l.ubwc_enabled);
    M2A_ASSERT(!ubwc_l.tile_all);
    M2A_ASSERT_EQ_U64(a7xx_tex_mip_tile_mode(&ubwc_l, 0u), (uint32_t)A7XX_TILE_3);
    M2A_ASSERT_EQ_U64(a7xx_tex_mip_tile_mode(&ubwc_l, 4u), (uint32_t)A7XX_TILE_LINEAR);

    struct m2a_blit_op op;
    memset(&op, 0, sizeof(op));
    op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
    op.chip = &chip;
    op.src_bo = &src_bo;
    op.src_format = M2A_FMT_RGBA8_UNORM;
    op.src_pitch = 16u; /* Unaligned <64B pitch with 64B-aligned IOVA */
    op.dst_bo = &dst_bo;
    op.dst_layout = &ubwc_l;
    op.dst_format = M2A_FMT_RGBA8_UNORM;
    op.dst_mip = 0u;
    op.width = 4u;
    op.height = 4u;
    op.flush_after = true;

    uint32_t words[256];
    struct m2a_cs cs = {words, words, words + 256, NULL, NULL, NULL};
    struct m2a_flush_state fst;
    m2a_flush_state_init(&fst, NULL);
    M2A_ASSERT(a7xx_blit_emit_cs(&cs, &fst, &op) == M2A_OK);

    uint32_t dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(cs_count_pkt7_val(words, dw, M2A_CP_THREAD_CONTROL, tc_mask, expected_tc) >= 1u);
    M2A_ASSERT(cs_contains_pkt4(words, dw, M2A_REG_A7XX_RB_CCU_CNTL2));
    M2A_ASSERT(cs_contains_pkt4(words, dw, M2A_REG_A7XX_RB_2D_DST_FLAGS));
    M2A_ASSERT(cs_contains_pkt4(words, dw, M2A_REG_A7XX_SP_PS_2D_SRC_FLAGS));

    uint32_t sp_dst_fmt = 0xffffffffu;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_SP_2D_DST_FORMAT, &sp_dst_fmt));
    M2A_ASSERT_EQ_U64(sp_dst_fmt & 1u, 0u); /* SP_2D_DST_FORMAT.NORM must be 0 */

    uint32_t src_cntl = 0u;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_TPL1_2D_SRC_CNTL, &src_cntl));
    M2A_ASSERT_EQ_U64((src_cntl >> 29) & 0x7u, (uint32_t)A7XX_TEX_TYPE_IMG_BUFFER);

    uint32_t dst_flag_lo = 0u;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_2D_DST_FLAGS, &dst_flag_lo));
    M2A_ASSERT(dst_flag_lo != 0u); /* UBWC mip 0 has non-zero DST_FLAGS address */

    uint32_t src_flag_lo = 0xffffffffu;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_SP_PS_2D_SRC_FLAGS, &src_flag_lo));
    M2A_ASSERT_EQ_U64(src_flag_lo, 0u); /* Linear buffer source explicitly zeroes SRC_FLAGS */

    /* 2. Non-UBWC texture target must explicitly zero RB_2D_DST_FLAGS and SP_2D_DST_FORMAT.NORM=0 for RGBA8. */
    struct a7xx_tex_desc lin_td = ubwc_td;
    lin_td.format = M2A_FMT_RGBA8_UNORM;
    lin_td.mip_levels = 1u;
    lin_td.usage_flags = M2A_TEX_USAGE_LINEAR | M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout lin_l;
    M2A_ASSERT(a7xx_tex_layout_init(&lin_l, &lin_td, &chip) == M2A_OK);

    memset(&op, 0, sizeof(op));
    op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
    op.chip = &chip;
    op.src_bo = &src_bo;
    op.src_format = M2A_FMT_RGBA8_UNORM;
    op.src_pitch = 512u;
    op.dst_bo = &dst_bo;
    op.dst_layout = &lin_l;
    op.dst_format = M2A_FMT_RGBA8_UNORM;
    op.width = 64u;
    op.height = 64u;
    struct m2a_cs cs_lin = {words, words, words + 256, NULL, NULL, NULL};
    m2a_flush_state_init(&fst, NULL);
    M2A_ASSERT(a7xx_blit_emit_cs(&cs_lin, &fst, &op) == M2A_OK);
    dw = m2a_cs_dwords(&cs_lin);
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_2D_DST_FLAGS, &dst_flag_lo));
    M2A_ASSERT_EQ_U64(dst_flag_lo, 0u);
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_SP_2D_DST_FORMAT, &sp_dst_fmt));
    M2A_ASSERT_EQ_U64(sp_dst_fmt & 1u, 0u);

    /* Linear mip fallback on UBWC RGBA8 mip 4 (8x8): DST_FLAGS=0, INFO.FLAGS=0, descriptor FLAG=0. */
    memset(&op, 0, sizeof(op));
    op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
    op.chip = &chip;
    op.src_bo = &src_bo;
    op.src_format = M2A_FMT_RGBA8_UNORM;
    op.src_pitch = 32u;
    op.dst_bo = &dst_bo;
    op.dst_layout = &ubwc_l;
    op.dst_format = M2A_FMT_RGBA8_UNORM;
    op.dst_mip = 4u;
    op.width = 8u;
    op.height = 8u;
    op.flush_after = true;
    struct m2a_cs cs_m4 = {words, words, words + 256, NULL, NULL, NULL};
    m2a_flush_state_init(&fst, NULL);
    M2A_ASSERT(a7xx_blit_emit_cs(&cs_m4, &fst, &op) == M2A_OK);
    dw = m2a_cs_dwords(&cs_m4);
    uint32_t m4_dst_info = 0xffffffffu, m4_dst_flag_lo = 0xffffffffu;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_2D_DST_INFO, &m4_dst_info));
    M2A_ASSERT_EQ_U64(m4_dst_info & (1u << 12), 0u);
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_2D_DST_FLAGS, &m4_dst_flag_lo));
    M2A_ASSERT_EQ_U64(m4_dst_flag_lo, 0u);
    uint32_t tex_dw[16];
    struct a7xx_tex_view_desc tv = {
        .layout = &ubwc_l, .base_iova = dst_bo.iova, .base_mip = 4u, .mip_count = 1u, .layer_count = 1u,
    };
    M2A_ASSERT(a7xx_pack_tex_const64(tex_dw, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64(tex_dw[3] & (1u << 28), 0u);
    M2A_ASSERT_EQ_U64(tex_dw[7], 0u);

    /* 3. Unaligned linear dst (TEX_TO_BUF, dst_pitch = 20, height = 4): 4 CP_BLITs with 64B-aligned DST and pitch=0. */
    struct m2a_bo read_bo;
    memset(&read_bo, 0, sizeof(read_bo));
    read_bo.iova = 0x50000010ULL;
    memset(&op, 0, sizeof(op));
    op.kind = A7XX_BLIT_COPY_TEX_TO_BUF;
    op.chip = &chip;
    op.src_bo = &dst_bo;
    op.src_layout = &ubwc_l;
    op.src_format = M2A_FMT_RGBA8_UNORM;
    op.src_mip = 0u;
    op.dst_bo = &read_bo;
    op.dst_format = M2A_FMT_RGBA8_UNORM;
    op.dst_pitch = 20u;
    op.width = 5u;
    op.height = 4u;
    op.flush_after = true;
    struct m2a_cs cs_row = {words, words, words + 256, NULL, NULL, NULL};
    m2a_flush_state_init(&fst, NULL);
    M2A_ASSERT(a7xx_blit_emit_cs(&cs_row, &fst, &op) == M2A_OK);
    dw = m2a_cs_dwords(&cs_row);
    M2A_ASSERT_EQ_U64(cs_count_pkt7_val(words, dw, M2A_CP_BLIT, 0xffffffffu, 3u), 4u);
    uint32_t dst_lo = 0xffffffffu, dst_pitch_reg = 0xffffffffu;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_2D_DST, &dst_lo));
    M2A_ASSERT_EQ_U64(dst_lo & 0x3fULL, 0u);
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_2D_DST_PITCH, &dst_pitch_reg));
    M2A_ASSERT_EQ_U64(dst_pitch_reg, 0u);

    /* 4. Compute dispatch and CB-end flush hook both emit CP_THREAD_CONTROL(BR | CONCURRENT_BIN_DISABLE). */
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u,
        .host_page_size = 4096u,
        .client_iova = false,
        .io_coherent = false,
        .post_submit_note = false,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *real_ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &real_ops, &fctx) == M2A_OK);

    memset(&g_flush_spy, 0, sizeof(g_flush_spy));
    g_flush_spy.real = real_ops;
    g_flush_spy.real_ctx = fctx;
    struct m2a_transport_ops spy_ops = *real_ops;
    spy_ops.bo_alloc = flush_spy_bo_alloc;
    spy_ops.submit = flush_spy_submit;

    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(&spy_ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    const uint32_t *sh_words = NULL;
    uint32_t sh_count = 0u;
    m2a_c01_reference_shader(&sh_words, &sh_count);
    struct m2a_bo *sh_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &sh_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(sh_bo), sh_words, (size_t)sh_count * 4u);
    m2a_bo_sync_cache(sh_bo, 0ULL, (uint64_t)sh_count * 4u, M2A_CACHE_CLEAN);

    struct m2a_cs comp_cs = {words, words, words + 256, NULL, NULL, NULL};
    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.shader_bo = sh_bo;
    disp.shader_bytes = sh_count * 4u;
    disp.full_regs = 1u;
    disp.local_size[0] = 64u;
    disp.local_size[1] = 1u;
    disp.local_size[2] = 1u;
    disp.workgroups[0] = 1u;
    disp.workgroups[1] = 1u;
    disp.workgroups[2] = 1u;
    disp.cs = &comp_cs;
    a7xx_hw_emit_compute(NULL, &disp);
    M2A_ASSERT(cs_count_pkt7_val(words, m2a_cs_dwords(&comp_cs),
                                 M2A_CP_THREAD_CONTROL, tc_mask, expected_tc) >= 1u);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    a7xx_cb_ensure_end_flush(cb);
    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    M2A_ASSERT(g_flush_spy.captured_dwords >= 2u);
    M2A_ASSERT(cs_count_pkt7_val(g_flush_spy.captured_words, g_flush_spy.captured_dwords,
                                 M2A_CP_THREAD_CONTROL, tc_mask, expected_tc) >= 1u);

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(sh_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_w29_scaled_bilinear_blit_and_explicit_pitch_layout(void) {
    struct m2a_chip_info chip;
    memset(&chip, 0, sizeof(chip));
    chip.chip_id = 0x43051401u;
    chip.gpu_id = 750u;
    chip.gen = 7u;
    chip.ubwc_version = 4u;

    /* 1. Linear RGBA16F IOSurface with 64B-aligned explicit_pitch (not 128B aligned) must succeed. */
    struct a7xx_tex_desc surf_td;
    memset(&surf_td, 0, sizeof(surf_td));
    surf_td.format = M2A_FMT_RGBA16_FLOAT;
    surf_td.type = A7XX_TEX_TYPE_2D;
    surf_td.width = 1800u;
    surf_td.height = 2880u;
    surf_td.mip_levels = 1u;
    surf_td.array_layers = 1u;
    surf_td.samples = 1u;
    surf_td.usage_flags =
        M2A_TEX_USAGE_LINEAR | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET;
    surf_td.explicit_pitch = 14464u; /* 1800*8=14400, 64B-aligned, not 128B-aligned */
    struct a7xx_tex_layout surf_l;
    M2A_ASSERT(a7xx_tex_layout_init(&surf_l, &surf_td, &chip) == M2A_OK);
    M2A_ASSERT_EQ_U64(surf_l.tile_mode, (uint32_t)A7XX_TILE_LINEAR);
    M2A_ASSERT_EQ_U64(surf_l.pitchalign, 6u);
    M2A_ASSERT_EQ_U64(surf_l.pitch0, 14464u);

    /* 2. Scaled bilinear 2D blit (128x128 -> 64x64) emits independent GRAS_2D_SRC vs DST extents. */
    struct a7xx_tex_desc mip_td;
    memset(&mip_td, 0, sizeof(mip_td));
    mip_td.format = M2A_FMT_RGBA8_UNORM;
    mip_td.type = A7XX_TEX_TYPE_2D;
    mip_td.width = 128u;
    mip_td.height = 128u;
    mip_td.mip_levels = 4u;
    mip_td.array_layers = 1u;
    mip_td.samples = 1u;
    mip_td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC;
    struct a7xx_tex_layout mip_l;
    M2A_ASSERT(a7xx_tex_layout_init(&mip_l, &mip_td, &chip) == M2A_OK);

    struct m2a_bo tex_bo;
    memset(&tex_bo, 0, sizeof(tex_bo));
    tex_bo.iova = 0x60000000ULL;

    struct m2a_blit_op op;
    memset(&op, 0, sizeof(op));
    op.kind = A7XX_BLIT_COPY_TEX;
    op.chip = &chip;
    op.src_bo = &tex_bo;
    op.src_layout = &mip_l;
    op.src_format = M2A_FMT_RGBA8_UNORM;
    op.src_mip = 0u;
    op.src_width = 128u;
    op.src_height = 128u;
    op.dst_bo = &tex_bo;
    op.dst_layout = &mip_l;
    op.dst_format = M2A_FMT_RGBA8_UNORM;
    op.dst_mip = 1u;
    op.width = 64u;
    op.height = 64u;
    op.bilinear = true;
    op.flush_after = true;

    uint32_t words[256];
    struct m2a_cs cs = {words, words, words + 256, NULL, NULL, NULL};
    struct m2a_flush_state fst;
    m2a_flush_state_init(&fst, NULL);
    M2A_ASSERT(a7xx_blit_emit_cs(&cs, &fst, &op) == M2A_OK);
    uint32_t dw = m2a_cs_dwords(&cs);

    uint32_t src_info = 0u, dst_br = 0u, src_br_x = 0u, src_br_y = 0u;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_SP_PS_2D_SRC_INFO, &src_info));
    M2A_ASSERT((src_info & (1u << 16)) != 0u);
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_GRAS_2D_DST_BR, &dst_br));
    M2A_ASSERT_EQ_U64(dst_br, 63u | (63u << 16));
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_GRAS_2D_SRC_BR_X, &src_br_x));
    M2A_ASSERT_EQ_U64(src_br_x, 127u << 8);
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_GRAS_2D_SRC_BR_Y, &src_br_y));
    M2A_ASSERT_EQ_U64(src_br_y, 127u << 8);
}

static void test_w30_tex_const9_ubwc_array_pitch(void) {
    struct m2a_chip_info chip = make_a750_chip();

    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RGBA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 256u;
    td.height = 256u;
    td.mip_levels = 1u;
    td.array_layers = 2u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC;
    struct a7xx_tex_layout l;
    M2A_ASSERT(a7xx_tex_layout_init(&l, &td, &chip) == M2A_OK);
    M2A_ASSERT(l.ubwc_enabled);
    M2A_ASSERT(l.ubwc_layer_size > 0ULL);

    struct a7xx_tex_view_desc tv;
    memset(&tv, 0, sizeof(tv));
    tv.layout = &l;
    tv.base_iova = 0x50000000ULL;
    tv.format_override = M2A_FMT_RGBA8_UNORM;
    tv.base_mip = 0u;
    tv.mip_count = 1u;
    tv.base_layer = 0u;
    tv.layer_count = 2u;
    tv.swiz[0] = A7XX_TEX_SWIZ_X;
    tv.swiz[1] = A7XX_TEX_SWIZ_Y;
    tv.swiz[2] = A7XX_TEX_SWIZ_Z;
    tv.swiz[3] = A7XX_TEX_SWIZ_W;

    uint32_t dwords[16];
    M2A_ASSERT(a7xx_pack_tex_const64(dwords, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64(dwords[9], (uint32_t)((l.ubwc_layer_size >> 4) & 0x1ffffULL));
}

static uint32_t tc0_swiz(const uint32_t tc[16], uint32_t comp) {
    return (tc[0] >> (4u + comp * 3u)) & 0x7u;
}

static void test_w41_tex_swizzle_vtx_formats_and_dual_src_blend(void) {
    struct m2a_chip_info chip = make_a750_chip();

    /* 1. Format swizzle composition on default XYZW and custom view swizzles. */
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 16u;
    td.height = 16u;
    td.mip_levels = 1u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;

    struct a7xx_tex_layout l;
    struct a7xx_tex_view_desc tv;
    uint32_t tc[16];

    /* R8_UNORM + identity {X,Y,Z,W} -> {X, ZERO, ZERO, ONE} */
    td.format = M2A_FMT_R8_UNORM;
    M2A_ASSERT(a7xx_tex_layout_init(&l, &td, &chip) == M2A_OK);
    memset(&tv, 0, sizeof(tv));
    tv.layout = &l;
    tv.base_iova = 0x50000000ULL;
    tv.swiz[0] = A7XX_TEX_SWIZ_X;
    tv.swiz[1] = A7XX_TEX_SWIZ_Y;
    tv.swiz[2] = A7XX_TEX_SWIZ_Z;
    tv.swiz[3] = A7XX_TEX_SWIZ_W;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 0u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 1u), A7XX_TEX_SWIZ_ZERO);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 2u), A7XX_TEX_SWIZ_ZERO);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 3u), A7XX_TEX_SWIZ_ONE);

    /* R8_UNORM + custom {ZERO,ZERO,ZERO,X} -> {ZERO,ZERO,ZERO,X}; {X,X,X,W} -> {X,X,X,ONE} */
    tv.swiz[0] = A7XX_TEX_SWIZ_ZERO;
    tv.swiz[1] = A7XX_TEX_SWIZ_ZERO;
    tv.swiz[2] = A7XX_TEX_SWIZ_ZERO;
    tv.swiz[3] = A7XX_TEX_SWIZ_X;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 0u), A7XX_TEX_SWIZ_ZERO);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 3u), A7XX_TEX_SWIZ_X);

    tv.swiz[0] = A7XX_TEX_SWIZ_X;
    tv.swiz[1] = A7XX_TEX_SWIZ_X;
    tv.swiz[2] = A7XX_TEX_SWIZ_X;
    tv.swiz[3] = A7XX_TEX_SWIZ_W;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 0u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 1u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 2u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 3u), A7XX_TEX_SWIZ_ONE);

    /* RG8_UNORM + identity -> {X, Y, ZERO, ONE} */
    td.format = M2A_FMT_RG8_UNORM;
    M2A_ASSERT(a7xx_tex_layout_init(&l, &td, &chip) == M2A_OK);
    tv.layout = &l;
    tv.swiz[0] = A7XX_TEX_SWIZ_X;
    tv.swiz[1] = A7XX_TEX_SWIZ_Y;
    tv.swiz[2] = A7XX_TEX_SWIZ_Z;
    tv.swiz[3] = A7XX_TEX_SWIZ_W;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 0u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 1u), A7XX_TEX_SWIZ_Y);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 2u), A7XX_TEX_SWIZ_ZERO);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 3u), A7XX_TEX_SWIZ_ONE);

    /* A8_UNORM keeps native HW_FMT_A8_UNORM {X, Y, Z, W} */
    td.format = M2A_FMT_A8_UNORM;
    M2A_ASSERT(a7xx_tex_layout_init(&l, &td, &chip) == M2A_OK);
    tv.layout = &l;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 0u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 3u), A7XX_TEX_SWIZ_W);

    /* BGRA8_UNORM & BGR10A2_UNORM have WXYZ swap (=1) and {X, Y, Z, W} */
    td.format = M2A_FMT_BGRA8_UNORM;
    M2A_ASSERT(a7xx_tex_layout_init(&l, &td, &chip) == M2A_OK);
    tv.layout = &l;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64((tc[0] >> 30) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 3u), A7XX_TEX_SWIZ_W);

    td.format = M2A_FMT_BGR10A2_UNORM;
    M2A_ASSERT(a7xx_tex_layout_init(&l, &td, &chip) == M2A_OK);
    tv.layout = &l;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64((tc[0] >> 30) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 3u), A7XX_TEX_SWIZ_W);

    /* 2. Vertex input format decoding (Half2, UShort2Norm, RGBA16Snorm, RG32Uint, BGRA8). */
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    vid.binding_count = 1u;
    vid.bindings[0].stride = 40u;
    vid.attrib_count = 5u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RG16_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RG16_UNORM, 4u};
    vid.attribs[2] = (struct a7xx_vertex_attrib_desc){2u, 0u, M2A_FMT_RGBA16_SNORM, 8u};
    vid.attribs[3] = (struct a7xx_vertex_attrib_desc){3u, 0u, M2A_FMT_RG32_UINT, 16u};
    vid.attribs[4] = (struct a7xx_vertex_attrib_desc){4u, 0u, M2A_FMT_BGRA8_UNORM, 24u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);
    uint32_t v0 = 0u, v1 = 0u, v2 = 0u, v3 = 0u, v4 = 0u;
    M2A_ASSERT(cs_find_pkt4_val(vi.pm4_blob, vi.pm4_dwords, M2A_REG_A7XX_VFD_DECODE(0), &v0));
    M2A_ASSERT(cs_find_pkt4_val(vi.pm4_blob, vi.pm4_dwords, M2A_REG_A7XX_VFD_DECODE(1), &v1));
    M2A_ASSERT(cs_find_pkt4_val(vi.pm4_blob, vi.pm4_dwords, M2A_REG_A7XX_VFD_DECODE(2), &v2));
    M2A_ASSERT(cs_find_pkt4_val(vi.pm4_blob, vi.pm4_dwords, M2A_REG_A7XX_VFD_DECODE(3), &v3));
    M2A_ASSERT(cs_find_pkt4_val(vi.pm4_blob, vi.pm4_dwords, M2A_REG_A7XX_VFD_DECODE(4), &v4));
    M2A_ASSERT_EQ_U64((v0 >> 20) & 0xffu, 69u);  /* FMT6_16_16_FLOAT */
    M2A_ASSERT((v0 & (1u << 31)) != 0u);
    M2A_ASSERT_EQ_U64((v1 >> 20) & 0xffu, 67u);  /* FMT6_16_16_UNORM */
    M2A_ASSERT((v1 & (1u << 31)) != 0u);
    M2A_ASSERT_EQ_U64((v2 >> 20) & 0xffu, 97u);  /* FMT6_16_16_16_16_SNORM */
    M2A_ASSERT_EQ_U64((v3 >> 20) & 0xffu, 104u); /* FMT6_32_32_UINT */
    M2A_ASSERT((v3 & (1u << 31)) == 0u);         /* pure uint => is_float=0 */
    M2A_ASSERT_EQ_U64((v4 >> 28) & 0x3u, 1u);    /* WXYZ swap for BGRA8_UNORM */

    /* 3. Dual-source blending CSO & FS output enable bits. */
    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].blend_enable = true;
    bd.attachments[0].src_color = A7XX_FACTOR_ONE;
    bd.attachments[0].dst_color = A7XX_FACTOR_ONE_MINUS_SRC1_COLOR;
    bd.attachments[0].color_op = A7XX_BLEND_ADD;
    bd.attachments[0].src_alpha = A7XX_FACTOR_ONE;
    bd.attachments[0].dst_alpha = A7XX_FACTOR_ONE_MINUS_SRC1_ALPHA;
    bd.attachments[0].alpha_op = A7XX_BLEND_ADD;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso bcso;
    M2A_ASSERT(a7xx_blend_cso_bake(&bcso, &bd) == M2A_OK);
    uint32_t sp_bc = 0u, rb_bc = 0u;
    M2A_ASSERT(cs_find_pkt4_val(bcso.pm4_blob, bcso.pm4_dwords, M2A_REG_A7XX_SP_BLEND_CNTL, &sp_bc));
    M2A_ASSERT(cs_find_pkt4_val(bcso.pm4_blob, bcso.pm4_dwords, M2A_REG_A7XX_RB_BLEND_CNTL, &rb_bc));
    M2A_ASSERT((sp_bc & (1u << 9)) != 0u);
    M2A_ASSERT((rb_bc & (1u << 9)) != 0u);

    struct m2a_bo vs_bo, fs_bo;
    memset(&vs_bo, 0, sizeof(vs_bo));
    memset(&fs_bo, 0, sizeof(fs_bo));
    vs_bo.iova = 0x10000000ULL;
    fs_bo.iova = 0x10010000ULL;
    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.chip = &chip;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.vs.shader_bo = &vs_bo;
    pd.vs.shader_bytes = 64u;
    pd.vs.full_regs = 1u;
    pd.vs.vertexid_regid = M2A_A7XX_REG_INVALID;
    pd.vs.instanceid_regid = M2A_A7XX_REG_INVALID;
    pd.fs.shader_bo = &fs_bo;
    pd.fs.shader_bytes = 64u;
    pd.fs.full_regs = 2u;
    pd.fs.dual_src_blend = true;
    pd.fs.posz_regid = M2A_A7XX_REG_INVALID;
    pd.fs.coord_regid = M2A_A7XX_REG_INVALID;
    pd.fs.zwcoord_regid = M2A_A7XX_REG_INVALID;
    pd.fs.face_regid = M2A_A7XX_REG_INVALID;
    pd.fs.samp_id_regid = M2A_A7XX_REG_INVALID;
    pd.fs.smask_in_regid = M2A_A7XX_REG_INVALID;
    for (uint32_t j = 0u; j < 7u; j++) {
        pd.fs.ij_regid[j] = M2A_A7XX_REG_INVALID;
    }
    for (uint32_t j = 0u; j < M2A_A7XX_MAX_MRTS; j++) {
        pd.fs.mrt_regid[j] = M2A_A7XX_REG_INVALID;
    }
    pd.fs.mrt_regid[0] = 0u;
    pd.fs.mrt_regid[1] = 4u;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    uint32_t sp_out0 = 0u, rb_out0 = 0u;
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_SP_FS_OUTPUT_CNTL0, &sp_out0));
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_RB_FS_OUTPUT_CNTL0, &rb_out0));
    M2A_ASSERT((sp_out0 & 1u) != 0u);
    M2A_ASSERT((rb_out0 & 1u) != 0u);
}

static void test_w42_storage_const_sparse_mrt_zero_attach_and_cs_image(void) {
    struct m2a_chip_info chip = make_a750_chip();

    /* 1. a7xx_pack_storage_const64() matches Turnip storage_descriptor fields. */
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_BGR10A2_UNORM;
    td.type = A7XX_TEX_TYPE_CUBE;
    td.width = 64u;
    td.height = 64u;
    td.depth = 1u;
    td.mip_levels = 3u;
    td.array_layers = 6u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_WRITE | M2A_TEX_USAGE_LINEAR;
    struct a7xx_tex_layout tl;
    M2A_ASSERT(a7xx_tex_layout_init(&tl, &td, &chip) == M2A_OK);

    struct a7xx_tex_view_desc tv;
    memset(&tv, 0, sizeof(tv));
    tv.layout = &tl;
    tv.base_iova = 0x20000000ULL;
    tv.base_mip = 0u;
    tv.mip_count = 3u;
    tv.base_layer = 0u;
    tv.layer_count = 6u;
    tv.min_lod_clamp = 2.5f;

    uint32_t sd[16];
    M2A_ASSERT(a7xx_pack_storage_const64(sd, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64((sd[0] >> 16) & 0xfu, 0u);   /* MIPLVLS == 0 */
    M2A_ASSERT_EQ_U64((sd[0] >> 20) & 0x3u, 0u);   /* SAMPLES == 0 */
    M2A_ASSERT_EQ_U64((sd[0] >> 22) & 0xffu, 55u); /* HW_FMT_10_10_10_2_UNORM_DEST */
    M2A_ASSERT_EQ_U64((sd[0] >> 30) & 0x3u, 1u);   /* WXYZ swap for BGR10A2 */
    M2A_ASSERT_EQ_U64(sd[2] & 0xfu, 0u);           /* PITCHALIGN == 0 */
    M2A_ASSERT_EQ_U64((sd[2] >> 29) & 0x7u, (uint64_t)A7XX_TEX_TYPE_2D); /* CUBE -> 2D */
    M2A_ASSERT_EQ_U64((sd[5] >> 17) & 0x1fffu, 6u);/* storage_depth = 6 */
    M2A_ASSERT_EQ_U64(sd[6], 0u);                  /* no min_lod_clamp */

    /* 1b. Cube layout & sampled descriptor checks: array_layers 1->6 (0x6000 for 8x8 RG8), depth=1; 12-layer CubeArray -> tex depth=2, storage=12. */
    struct a7xx_tex_desc c1_desc;
    memset(&c1_desc, 0, sizeof(c1_desc));
    c1_desc.format = M2A_FMT_RG8_UNORM;
    c1_desc.type = A7XX_TEX_TYPE_CUBE;
    c1_desc.width = 8u;
    c1_desc.height = 8u;
    c1_desc.depth = 1u;
    c1_desc.mip_levels = 1u;
    c1_desc.array_layers = 1u;
    c1_desc.samples = 1u;
    c1_desc.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;
    struct a7xx_tex_layout c1_lay;
    M2A_ASSERT(a7xx_tex_layout_init(&c1_lay, &c1_desc, &chip) == M2A_OK);
    M2A_ASSERT_EQ_U64(c1_lay.array_layers, 6u);
    M2A_ASSERT_EQ_U64(c1_lay.total_size, 6ULL * c1_lay.layer_size);
    M2A_ASSERT_EQ_U64(c1_lay.total_size, 0x6000ULL);
    struct a7xx_tex_view_desc c1_view;
    memset(&c1_view, 0, sizeof(c1_view));
    c1_view.layout = &c1_lay;
    c1_view.base_iova = 0x30000000ULL;
    c1_view.mip_count = 1u;
    c1_view.layer_count = 6u;
    uint32_t c1_td[16];
    M2A_ASSERT(a7xx_pack_tex_const64(c1_td, &c1_view) == M2A_OK);
    M2A_ASSERT_EQ_U64((c1_td[2] >> 29) & 0x7u, (uint64_t)A7XX_TEX_TYPE_CUBE);
    M2A_ASSERT_EQ_U64((c1_td[5] >> 17) & 0x1fffu, 1u);

    struct a7xx_tex_desc c2_desc = c1_desc;
    c2_desc.array_layers = 12u;
    c2_desc.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_SHADER_WRITE | M2A_TEX_USAGE_LINEAR;
    struct a7xx_tex_layout c2_lay;
    M2A_ASSERT(a7xx_tex_layout_init(&c2_lay, &c2_desc, &chip) == M2A_OK);
    M2A_ASSERT_EQ_U64(c2_lay.array_layers, 12u);
    struct a7xx_tex_view_desc c2_view = c1_view;
    c2_view.layout = &c2_lay;
    c2_view.layer_count = 12u;
    uint32_t c2_td[16], c2_sd[16];
    M2A_ASSERT(a7xx_pack_tex_const64(c2_td, &c2_view) == M2A_OK);
    M2A_ASSERT(a7xx_pack_storage_const64(c2_sd, &c2_view) == M2A_OK);
    M2A_ASSERT_EQ_U64((c2_td[2] >> 29) & 0x7u, (uint64_t)A7XX_TEX_TYPE_CUBE);
    M2A_ASSERT_EQ_U64((c2_td[5] >> 17) & 0x1fffu, 2u);
    M2A_ASSERT_EQ_U64((c2_sd[5] >> 17) & 0x1fffu, 12u);

    /* 2. Sparse MRT pass in SYSMEM and GMEM (colors[0] empty, colors[1] valid + DS). */
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;
    struct m2a_bo *c1_bo = NULL;
    struct m2a_bo *ds_bo = NULL;
    struct m2a_bo *ib_bo = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 64u * 64u * 4u, M2A_BO_GPU_READ_WRITE, false, &c1_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 64u * 64u * 4u, M2A_BO_GPU_READ_WRITE, false, &ds_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536u, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &ib_bo) == M2A_OK);

    struct m2a_render_pass sp_pass;
    memset(&sp_pass, 0, sizeof(sp_pass));
    sp_pass.chip = &chip;
    sp_pass.width = 64u;
    sp_pass.height = 64u;
    sp_pass.color_count = 2u;
    sp_pass.colors[1].bo = c1_bo;
    sp_pass.colors[1].format = M2A_FMT_BGRA8_UNORM;
    sp_pass.colors[1].pitch = 256u;
    sp_pass.colors[1].samples = 1u;
    sp_pass.colors[1].load_op = A7XX_LOAD_LOAD;
    sp_pass.colors[1].store_op = A7XX_STORE_STORE;
    sp_pass.has_ds = true;
    sp_pass.ds.bo = ds_bo;
    sp_pass.ds.format = M2A_FMT_D24_UNORM_S8_UINT;
    sp_pass.ds.pitch = 256u;
    sp_pass.ds.samples = 1u;
    sp_pass.ds.depth_load_op = A7XX_LOAD_CLEAR;
    sp_pass.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    sp_pass.ds.store_op = A7XX_STORE_DONT_CARE;

    bool use_gmem = false;
    struct a7xx_gmem_config gcfg;
    M2A_ASSERT(a7xx_render_plan_gmem(&sp_pass, &chip, &use_gmem, &gcfg) == M2A_OK);
    M2A_ASSERT(use_gmem);
    M2A_ASSERT_EQ_U64(gcfg.attach_gmem_sizes[0], 0u);
    M2A_ASSERT(gcfg.attach_gmem_sizes[1] > 0u);
    M2A_ASSERT(gcfg.attach_gmem_sizes[2] > 0u);
    M2A_ASSERT(gcfg.attach_gmem_offsets[2] >= gcfg.attach_gmem_offsets[1] + gcfg.attach_gmem_sizes[1]);

    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    sp_pass.cs = &cs;
    sp_pass.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &sp_pass, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    const uint32_t *words = (const uint32_t *)m2a_bo_cpu_map(ib_bo);
    uint32_t dw = m2a_cs_dwords(&cs);
    uint32_t mrt0_info = 0xffffffffu, mrt1_info = 0u;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_MRT(0) + 2u, &mrt0_info));
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_MRT(1) + 2u, &mrt1_info));
    M2A_ASSERT_EQ_U64(mrt0_info, 0u);
    M2A_ASSERT(mrt1_info != 0u);

    /* 3. Zero-attachment render pass plans to SYSMEM and encodes cleanly. */
    struct m2a_render_pass zero_pass;
    memset(&zero_pass, 0, sizeof(zero_pass));
    zero_pass.chip = &chip;
    zero_pass.width = 64u;
    zero_pass.height = 64u;
    zero_pass.color_count = 0u;
    zero_pass.has_ds = false;
    zero_pass.mode_pref = A7XX_RP_MODE_AUTO;
    M2A_ASSERT(a7xx_render_plan_gmem(&zero_pass, &chip, &use_gmem, &gcfg) == M2A_OK);
    M2A_ASSERT(!use_gmem);
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    zero_pass.cs = &cs;
    enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &zero_pass, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    /* 4. Compute dispatch with M2A_BINDLESS_BUF_RAW_64B at slot M2A_STAGE_BUF_IMG_BASE_VS + 0 (64). */
    struct m2a_compute_buf_binding cbind;
    memset(&cbind, 0, sizeof(cbind));
    cbind.set = 0u;
    cbind.slot = M2A_STAGE_BUF_IMG_BASE_VS;
    cbind.kind = M2A_BINDLESS_BUF_RAW_64B;
    cbind.bo = c1_bo;
    memcpy(cbind.raw_desc, sd, sizeof(sd));

    struct m2a_compute_dispatch cdisp;
    memset(&cdisp, 0, sizeof(cdisp));
    cdisp.chip = &chip;
    cdisp.bindings = &cbind;
    cdisp.binding_count = 1u;
    cdisp.uses_bindless_ibo = true;

    uint64_t set_iova[M2A_A7XX_MAX_BINDLESS_SETS];
    uint32_t active_sets = 0u;
    M2A_ASSERT(a7xx_bindless_prepare_compute(cb, dev, &cdisp, set_iova, &active_sets) == M2A_OK);
    M2A_ASSERT((active_sets & 1u) != 0u);
    M2A_ASSERT(set_iova[0] != 0ULL);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib_bo);
    m2a_bo_release(ds_bo);
    m2a_bo_release(c1_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_w43_gmem_fb_fetch_bgra_swap_identity(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;
    struct m2a_bo *rt_bo = NULL;
    struct m2a_bo *ib_bo = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 64u * 64u * 4u, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536u, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &ib_bo) == M2A_OK);

    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);

    /* 1. GMEM pass with BGRA8_UNORM + uses_fb_fetch must set SWAP == 0 (HW_SWAP_WZYX). */
    struct m2a_render_pass gpass;
    memset(&gpass, 0, sizeof(gpass));
    gpass.chip = &chip;
    gpass.width = 64u;
    gpass.height = 64u;
    gpass.color_count = 1u;
    gpass.colors[0].bo = rt_bo;
    gpass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    gpass.colors[0].pitch = 256u;
    gpass.colors[0].samples = 1u;
    gpass.colors[0].load_op = A7XX_LOAD_CLEAR;
    gpass.colors[0].store_op = A7XX_STORE_STORE;
    gpass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    gpass.uses_fb_fetch = true;
    gpass.cs = &cs;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &gpass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    M2A_ASSERT(enc->fb_desc_bo != NULL);
    const uint32_t *gdesc =
        (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->fb_desc_bo) + enc->fb_desc_off);
    M2A_ASSERT(gdesc != NULL);
    M2A_ASSERT_EQ_U64((gdesc[0] >> 30) & 0x3u, 0u); /* HW_SWAP_WZYX in GMEM TILE_2 */
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    /* 2. SYSMEM pass binding an fb-fetch pipeline must keep BGRA8 HW_SWAP_WXYZ (3). */
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    struct m2a_render_pass spass;
    memset(&spass, 0, sizeof(spass));
    spass.chip = &chip;
    spass.width = 64u;
    spass.height = 64u;
    spass.color_count = 1u;
    spass.colors[0].bo = rt_bo;
    spass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    spass.colors[0].pitch = 256u;
    spass.colors[0].samples = 1u;
    spass.colors[0].load_op = A7XX_LOAD_LOAD;
    spass.colors[0].store_op = A7XX_STORE_STORE;
    spass.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    spass.cs = &cs;

    enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &spass, &enc) == M2A_OK);
    M2A_ASSERT(!enc->use_gmem);
    struct a7xx_graphics_pipeline pipe;
    memset(&pipe, 0, sizeof(pipe));
    pipe.uses_fb_fetch = true;
    a7xx_render_bind_pipeline(enc, &pipe);
    M2A_ASSERT(enc->fb_desc_bo != NULL);
    const uint32_t *sdesc =
        (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->fb_desc_bo) + enc->fb_desc_off);
    M2A_ASSERT(sdesc != NULL);
    M2A_ASSERT_EQ_U64((sdesc[0] >> 30) & 0x3u, 1u); /* HW_SWAP_WXYZ in SYSMEM */
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib_bo);
    m2a_bo_release(rt_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static bool draw_cs_has_ds_gid(const uint32_t *w, uint32_t dw, uint32_t gid_want,
                               uint32_t *out_enable_mask);

static void test_w44_indexed_prim_restart_and_fb_barrier(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *vb_bo = NULL, *idx_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &idx_bo) == M2A_OK);

    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(idx_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    /* 1. Pipeline Group 0 must NOT clobber PC/VPC_PRIMITIVE_CNTL_0. */
    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRISTRIP;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.fs.uses_fb_fetch = true;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe, pipe_nofb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    M2A_ASSERT(!cs_contains_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0));
    M2A_ASSERT(!cs_contains_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0));
    uint32_t sc_val = 0u;
    M2A_ASSERT(cs_find_pkt4_val(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_GRAS_SC_CNTL, &sc_val) &&
               sc_val == (2u | (3u << 3)));
    struct a7xx_graphics_pipeline_desc pd_nofb = pd;
    pd_nofb.fs.uses_fb_fetch = false;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd_nofb) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .depth_clip_enable = true};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0, 0, 64, 64, 0, 1};
    vpd.scissors[0] = (struct a7xx_scissor){0, 0, 64, 64};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 64u;
    pass.height = 64u;
    pass.color_count = 1u;
    pass.colors[0].bo = rt_bo;
    pass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[0].samples = 1u;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.uses_fb_fetch = true;
    pass.chip = &chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);

    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);

    /* 2. Draw 0 (UInt16 indexed, non-fb) enables primitive restart + 0xffff. */
    a7xx_render_draw_indexed(enc, idx_bo, 0ULL, A7XX_INDEX_16, 6u, 6u, 1u, 0u, 0, 0u);
    uint32_t dw0 = m2a_cs_dwords(&enc->draw_cs);

    /* Draw 1 (UInt32 indexed, non-fb -> fb transition) switches index to 0xffffffff, with WFI->CACHE_INVALIDATE7. */
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw_indexed(enc, idx_bo, 0ULL, A7XX_INDEX_32, 6u, 6u, 1u, 0u, 0, 0u);
    uint32_t dw1 = m2a_cs_dwords(&enc->draw_cs);

    /* Draw 2 (non-indexed, fb -> fb) disables PC/VPC_PRIMITIVE_CNTL_0 and relies on FLUSH_PER_OVERLAP. */
    a7xx_render_draw(enc, 4u, 1u, 0u, 0u);
    uint32_t dw2 = m2a_cs_dwords(&enc->draw_cs);

    const uint32_t *w = enc->draw_cs.start;
    M2A_ASSERT(w != NULL && dw0 > 0u && dw1 > dw0 && dw2 > dw1);

    uint32_t v = 0u;
    M2A_ASSERT(cs_find_pkt4_val(w, dw0, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0, &v) && v == 1u);
    M2A_ASSERT(cs_find_pkt4_val(w, dw0, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0, &v) && v == 1u);
    M2A_ASSERT(cs_find_pkt4_val(w, dw0, M2A_REG_A7XX_PC_RESTART_INDEX, &v) && v == 0xffffu);

    M2A_ASSERT(!cs_contains_pkt4(w + dw0, dw1 - dw0, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0));
    M2A_ASSERT(cs_find_pkt4_val(w + dw0, dw1 - dw0, M2A_REG_A7XX_PC_RESTART_INDEX, &v) && v == 0xffffffffu);

    M2A_ASSERT(cs_find_pkt4_val(w + dw1, dw2 - dw1, M2A_REG_A7XX_PC_PRIMITIVE_CNTL_0, &v) && v == 0u);
    M2A_ASSERT(cs_find_pkt4_val(w + dw1, dw2 - dw1, M2A_REG_A7XX_VPC_PRIMITIVE_CNTL_0, &v) && v == 0u);

    /* 3. Verify surgical GMEM FLUSH_PER_OVERLAP in FORCE_GMEM:
     * Draw 0 (non-fb) runs NO_FLUSH (no gid=10 emitted).
     * Draw 1 (non-fb -> fb) & Draw 2 (fb -> fb): 0 SW barriers (CCU_CLEAN_COLOR / CACHE_INVALIDATE7 / WFI). */
    M2A_ASSERT(!draw_cs_has_ds_gid(w, dw2, 10u, NULL));
    M2A_ASSERT(enc->gmem_overlap_state_iova == 0ULL);

    const uint32_t *d1 = w + dw0;
    uint32_t d1_len = dw1 - dw0;
    uint32_t d1_ccu = 0u, d1_inv = 0u, d1_wfi = 0u;
    for (uint32_t i = 0u; i < d1_len; i++) {
        uint32_t pkt = d1[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            if (op == M2A_CP_EVENT_WRITE7 && i + 1u < d1_len) {
                uint32_t ev = d1[i + 1u] & 0xffu;
                if (ev == (uint32_t)M2A_VGT_CCU_CLEAN_COLOR) {
                    d1_ccu++;
                } else if (ev == (uint32_t)M2A_VGT_CACHE_INVALIDATE7) {
                    d1_inv++;
                }
            } else if (op == M2A_CP_WAIT_FOR_IDLE) {
                d1_wfi++;
            }
            i += n;
        }
    }
    M2A_ASSERT_EQ_U64(d1_ccu, 0ULL);
    M2A_ASSERT_EQ_U64(d1_inv, 0ULL);
    M2A_ASSERT_EQ_U64(d1_wfi, 0ULL);

    const uint32_t *d2 = w + dw1;
    uint32_t d2_len = dw2 - dw1;
    uint32_t d2_ccu = 0u, d2_inv = 0u, d2_wfi = 0u;
    for (uint32_t i = 0u; i < d2_len; i++) {
        uint32_t pkt = d2[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            if (op == M2A_CP_EVENT_WRITE7 && i + 1u < d2_len) {
                uint32_t ev = d2[i + 1u] & 0xffu;
                if (ev == (uint32_t)M2A_VGT_CCU_CLEAN_COLOR) {
                    d2_ccu++;
                } else if (ev == (uint32_t)M2A_VGT_CACHE_INVALIDATE7) {
                    d2_inv++;
                }
            } else if (op == M2A_CP_WAIT_FOR_IDLE) {
                d2_wfi++;
            }
            i += n;
        }
    }
    M2A_ASSERT_EQ_U64(d2_ccu, 0ULL);
    M2A_ASSERT_EQ_U64(d2_inv, 0ULL);
    M2A_ASSERT_EQ_U64(d2_wfi, 0ULL);

    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(idx_bo);
    m2a_bo_release(vb_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static uint32_t count_sysmem_pkt7_op(const uint32_t *w, uint32_t dw, uint32_t op_want) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < dw; i++) {
        uint32_t pkt = w[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            if (op == op_want) {
                cnt++;
            }
            i += n;
        }
    }
    return cnt;
}

static uint32_t count_sysmem_pkt7_event7(const uint32_t *w, uint32_t dw, uint32_t ev_want) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < dw; i++) {
        uint32_t pkt = w[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            if (op == M2A_CP_EVENT_WRITE7 && i + 1u < dw && (w[i + 1u] & 0xffu) == ev_want) {
                cnt++;
            }
            i += n;
        }
    }
    return cnt;
}

static void test_p5e_back_to_back_sysmem_fast_path(void) {
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, chip) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    uint32_t words[16384];
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u; rp.height = 64u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp.chip = chip;

    /* RP#1 (first SYSMEM RP in CB): emits pipelined RB_CCU_CNTL2 (no RB_CCU_CNTL), CCU_CLEAN_DEPTH, and HLSQ_INVALIDATE_CMD. */
    memset(words, 0, sizeof(words));
    struct m2a_cs cs1 = {words, words, words + 16384, NULL, NULL, NULL};
    rp.cs = &cs1;
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw1 = m2a_cs_dwords(&cs1);
    M2A_ASSERT(cs_contains_pkt4(words, dw1, M2A_REG_A7XX_RB_CCU_CNTL2));
    M2A_ASSERT(cs_contains_pkt4(words, dw1, M2A_REG_A7XX_RB_WINDOW_OFFSET));
    M2A_ASSERT(!cs_contains_pkt4(words, dw1, M2A_REG_A7XX_RB_CCU_CNTL));
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw1, M2A_VGT_CCU_CLEAN_DEPTH), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw1, M2A_VGT_LRZ_FLUSH), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(words, dw1, M2A_CP_WAIT_FOR_IDLE), 1ULL); /* Turnip single post-inval WFI */

    /* RP#2 (back-to-back SYSMEM RP): skips RB_CCU_CNTL, RB_CCU_CNTL2, RB_WINDOW_OFFSET,
     * CCU_CLEAN_DEPTH, VGT_LRZ_FLUSH, and CCU_INVALIDATE_COLOR, while fencing
     * CCU_CLEAN_COLOR -> CACHE_INVALIDATE7 -> single WFI (Turnip parity). */
    memset(words, 0, sizeof(words));
    struct m2a_cs cs2 = {words, words, words + 16384, NULL, NULL, NULL};
    rp.cs = &cs2;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT(!cs_contains_pkt4(words, dw2, M2A_REG_A7XX_RB_CCU_CNTL));
    M2A_ASSERT(!cs_contains_pkt4(words, dw2, M2A_REG_A7XX_RB_CCU_CNTL2));
    M2A_ASSERT(!cs_contains_pkt4(words, dw2, M2A_REG_A7XX_RB_WINDOW_OFFSET));
    M2A_ASSERT(!cs_contains_pkt4(words, dw2, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD));
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw2, M2A_VGT_CCU_CLEAN_DEPTH), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw2, M2A_VGT_LRZ_FLUSH), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw2, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw2, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw2, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(words, dw2, M2A_CP_WAIT_MEM_WRITES), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(words, dw2, M2A_CP_WAIT_FOR_IDLE), 1ULL);

    /* RP#3 (GMEM RP): switches ccu_mode to 2. */
    memset(words, 0, sizeof(words));
    struct m2a_cs cs3 = {words, words, words + 16384, NULL, NULL, NULL};
    rp.cs = &cs3;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    /* RP#4 (SYSMEM after GMEM): emits pipelined RB_CCU_CNTL2, skips RB_CCU_CNTL / HLSQ_INVALIDATE_CMD / CCU_CLEAN,
     * and fences CACHE_INVALIDATE7 with post-inval WFI. */
    memset(words, 0, sizeof(words));
    struct m2a_cs cs4 = {words, words, words + 16384, NULL, NULL, NULL};
    rp.cs = &cs4;
    rp.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw4 = m2a_cs_dwords(&cs4);
    M2A_ASSERT(cs_contains_pkt4(words, dw4, M2A_REG_A7XX_RB_CCU_CNTL2));
    M2A_ASSERT(!cs_contains_pkt4(words, dw4, M2A_REG_A7XX_RB_CCU_CNTL));
    M2A_ASSERT(!cs_contains_pkt4(words, dw4, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD));
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw4, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw4, M2A_VGT_CCU_CLEAN_DEPTH), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw4, M2A_VGT_CCU_INVALIDATE_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw4, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(words, dw4, M2A_CP_WAIT_FOR_IDLE), 1ULL);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p5h_unaligned_src_pitch_b2t_row_split(void) {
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

    struct m2a_chip_info chip = make_a750_chip();
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RG8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 1u;
    td.height = 128u;
    td.mip_levels = 1u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ;
    struct a7xx_tex_layout dst_l;
    M2A_ASSERT(a7xx_tex_layout_init(&dst_l, &td, &chip) == M2A_OK);

    struct m2a_bo *src_bo = NULL;
    struct m2a_bo *dst_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY, false, &src_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, dst_l.total_size, M2A_BO_GPU_READ_WRITE, false, &dst_bo) == M2A_OK);

    struct m2a_blit_op op;
    memset(&op, 0, sizeof(op));
    op.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
    op.chip = &chip;
    op.src_bo = src_bo;
    op.src_offset = 0ULL;
    op.src_format = M2A_FMT_RG8_UNORM;
    op.src_pitch = 2u; /* Unaligned <16B pitch (MapKit 1x128 RG8 upload) */
    op.dst_bo = dst_bo;
    op.dst_layout = &dst_l;
    op.dst_format = M2A_FMT_RG8_UNORM;
    op.width = 1u;
    op.height = 128u;
    op.flush_after = true;

    uint32_t words[8192];
    memset(words, 0, sizeof(words));
    struct m2a_cs cs = {words, words, words + 8192, NULL, NULL, NULL};
    struct m2a_flush_state fst;
    m2a_flush_state_init(&fst, NULL);
    M2A_ASSERT(a7xx_blit_emit_cs(&cs, &fst, &op) == M2A_OK);

    uint32_t dw = m2a_cs_dwords(&cs);
    uint32_t blit_cnt = 0u;
    uint32_t pitch_cnt = 0u;
    uint32_t size_cnt = 0u;
    uint32_t src_lo_cnt = 0u;
    for (uint32_t i = 0u; i < dw; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            for (uint32_t k = 0u; k < n && (i + 1u + k) < dw; k++) {
                uint32_t reg = base + k;
                uint32_t val = words[i + 1u + k];
                if (reg == M2A_REG_A7XX_SP_PS_2D_SRC_PITCH) {
                    M2A_ASSERT_EQ_U64(val, 0ULL);
                    pitch_cnt++;
                } else if (reg == M2A_REG_A7XX_SP_PS_2D_SRC_SIZE) {
                    uint32_t h = (val >> 15) & 0x7fffu;
                    M2A_ASSERT_EQ_U64(h, 1ULL);
                    size_cnt++;
                } else if (reg == M2A_REG_A7XX_SP_PS_2D_SRC_LO) {
                    M2A_ASSERT((i + 1u + k + 1u) < dw);
                    uint64_t va = (uint64_t)val | ((uint64_t)words[i + 1u + k + 1u] << 32);
                    M2A_ASSERT(va >= (src_bo->iova & ~0x3fULL));
                    M2A_ASSERT(va < src_bo->iova + 256ULL);
                    src_lo_cnt++;
                }
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t pop = (w >> 16) & 0x7fu;
            if (pop == M2A_CP_BLIT) {
                blit_cnt++;
            }
            i += n;
        }
    }
    M2A_ASSERT_EQ_U64(blit_cnt, 128ULL);
    M2A_ASSERT_EQ_U64(pitch_cnt, 128ULL);
    M2A_ASSERT_EQ_U64(size_cnt, 128ULL);
    M2A_ASSERT_EQ_U64(src_lo_cnt, 128ULL);

    /* Also exercise a7xx_hw_emit_blit() dynamic cs_bo sizing + fake submit. */
    a7xx_hw_emit_blit(cb, &op);
    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_queue_wait_idle(q) == M2A_OK);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(dst_bo);
    m2a_bo_release(src_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_sysmem_pipelined_hazard_and_state_elision(void) {
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL;
    struct m2a_bo *bo_a = NULL, *bo_b = NULL, *bo_c = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE, false, &bo_a) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE, false, &bo_b) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE, false, &bo_c) == M2A_OK);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, chip) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    /* Case A: tracked_read_hazards = true: 3 back-to-back SYSMEM RPs in one CB. */
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);
    M2A_ASSERT(fst != NULL);

    uint32_t words0[16384], words1[16384], words2[16384];
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u; rp.height = 64u; rp.color_count = 1u;
    rp.colors[0].bo = bo_a; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp.tracked_read_hazards = true;
    rp.chip = chip;

    /* RP 0 writes bo_a */
    memset(words0, 0, sizeof(words0));
    struct m2a_cs cs0 = {words0, words0, words0 + 16384, NULL, NULL, NULL};
    rp.cs = &cs0;
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw0 = m2a_cs_dwords(&cs0);
    uint32_t flushes_after_rp0 = fst->emitted_flush_count;
    M2A_ASSERT(flushes_after_rp0 >= 1u);

    /* RP 1 writes bo_b (does NOT read bo_a): 0 flush between independent SYSMEM RPs + smaller CS. */
    memset(words1, 0, sizeof(words1));
    struct m2a_cs cs1 = {words1, words1, words1 + 16384, NULL, NULL, NULL};
    rp.colors[0].bo = bo_b;
    rp.cs = &cs1;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw1 = m2a_cs_dwords(&cs1);
    M2A_ASSERT_EQ_U64(fst->emitted_flush_count, flushes_after_rp0);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words1, dw1, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words1, dw1, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT(dw1 < dw0);

    /* RP 2 writes bo_c and reads bo_a then bo_b:
     * reading bo_a triggers 1 flush (cleaning CCU_COLOR for all prior dirty BOs),
     * so reading bo_b does NOT trigger a second flush. */
    memset(words2, 0, sizeof(words2));
    struct m2a_cs cs2 = {words2, words2, words2 + 16384, NULL, NULL, NULL};
    rp.colors[0].bo = bo_c;
    rp.cs = &cs2;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT_EQ_U64(fst->emitted_flush_count, flushes_after_rp0);
    a7xx_render_note_read_bo(enc, bo_a);
    M2A_ASSERT_EQ_U64(fst->emitted_flush_count, flushes_after_rp0 + 1u);
    a7xx_render_note_read_bo(enc, bo_b);
    M2A_ASSERT_EQ_U64(fst->emitted_flush_count, flushes_after_rp0 + 1u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words2, dw2, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words2, dw2, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    m2a_cmdbuf_release(cb);

    /* Case B: tracked_read_hazards = false still flushes conservatively on back-to-back SYSMEM RPs. */
    struct m2a_cmdbuf *cb2 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb2) == M2A_OK);
    struct m2a_flush_state *fst2 = m2a_cmdbuf_flush_state(cb2);
    rp.tracked_read_hazards = false;
    rp.colors[0].bo = bo_a;
    memset(words0, 0, sizeof(words0));
    struct m2a_cs c2_0 = {words0, words0, words0 + 16384, NULL, NULL, NULL};
    rp.cs = &c2_0;
    M2A_ASSERT(a7xx_render_pass_begin(cb2, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t f2_0 = fst2->emitted_flush_count;

    memset(words1, 0, sizeof(words1));
    struct m2a_cs c2_1 = {words1, words1, words1 + 16384, NULL, NULL, NULL};
    rp.colors[0].bo = bo_b;
    rp.cs = &c2_1;
    M2A_ASSERT(a7xx_render_pass_begin(cb2, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    M2A_ASSERT_EQ_U64(fst2->emitted_flush_count, f2_0 + 1u);
    m2a_cmdbuf_release(cb2);

    /* Case C: Cleared SYSMEM blur chain with tracked_read_hazards = true:
     * emit_sysmem_clears() enforces Turnip tu_clear_sysmem_attachment parity
     * (CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR + WFI after 2D CP_BLIT clear) so 2D clear
     * and 3D draws in the same SYSMEM pass never race. */
    struct m2a_cmdbuf *cb3 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb3) == M2A_OK);
    struct m2a_flush_state *fst3 = m2a_cmdbuf_flush_state(cb3);
    rp.tracked_read_hazards = true;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;

    /* RP0 clears & writes bo_a */
    rp.colors[0].bo = bo_a;
    memset(words0, 0, sizeof(words0));
    struct m2a_cs c3_0 = {words0, words0, words0 + 16384, NULL, NULL, NULL};
    rp.cs = &c3_0;
    M2A_ASSERT(a7xx_render_pass_begin(cb3, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t f3_0 = fst3->emitted_flush_count;
    M2A_ASSERT(f3_0 >= 1u);

    /* RP1 clears bo_b (draining prior 3D CCU before 2D clear and emitting Turnip 2D->3D barrier), then reads bo_a. */
    rp.colors[0].bo = bo_b;
    memset(words1, 0, sizeof(words1));
    struct m2a_cs c3_1 = {words1, words1, words1 + 16384, NULL, NULL, NULL};
    rp.cs = &c3_1;
    M2A_ASSERT(a7xx_render_pass_begin(cb3, &rp, &enc) == M2A_OK);
    a7xx_render_note_read_bo(enc, bo_a);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw3_1 = m2a_cs_dwords(&c3_1);
    M2A_ASSERT(count_sysmem_pkt7_event7(words1, dw3_1, M2A_VGT_CCU_CLEAN_COLOR) >= 1ULL);
    M2A_ASSERT(count_sysmem_pkt7_event7(words1, dw3_1, M2A_VGT_CCU_INVALIDATE_COLOR) >= 1ULL);
    M2A_ASSERT(count_sysmem_pkt7_event7(words1, dw3_1, M2A_VGT_CACHE_INVALIDATE7) >= 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(words1, dw3_1, M2A_CP_WAIT_MEM_WRITES), 0ULL);
    M2A_ASSERT(count_sysmem_pkt7_op(words1, dw3_1, M2A_CP_WAIT_FOR_IDLE) >= 1ULL);

    /* RP2 clears bo_a then reads bo_b (begin+clear already cleaned CCU + invalidated UCHE, consuming bo_b hazard). */
    rp.colors[0].bo = bo_a;
    memset(words2, 0, sizeof(words2));
    struct m2a_cs c3_2 = {words2, words2, words2 + 16384, NULL, NULL, NULL};
    rp.cs = &c3_2;
    M2A_ASSERT(a7xx_render_pass_begin(cb3, &rp, &enc) == M2A_OK);
    a7xx_render_note_read_bo(enc, bo_b);
    M2A_ASSERT(fst3->hazards == NULL && fst3->hazard_write_union == 0u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    M2A_ASSERT(fst3->hazards != NULL);
    m2a_flush_mark_emitted(fst3, ~0u);
    M2A_ASSERT(fst3->hazards == NULL && fst3->hazard_write_union == 0u);

    /* Case E: Independent cleared SYSMEM RP (clears bo_c, does NOT read prior target bo_a):
     * emits CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR + WFI for Turnip 2D->3D clear coherency. */
    rp.colors[0].bo = bo_c;
    memset(words1, 0, sizeof(words1));
    struct m2a_cs c3_e = {words1, words1, words1 + 16384, NULL, NULL, NULL};
    rp.cs = &c3_e;
    M2A_ASSERT(a7xx_render_pass_begin(cb3, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw3_e = m2a_cs_dwords(&c3_e);
    M2A_ASSERT(count_sysmem_pkt7_event7(words1, dw3_e, M2A_VGT_CCU_CLEAN_COLOR) >= 1ULL);
    M2A_ASSERT(count_sysmem_pkt7_event7(words1, dw3_e, M2A_VGT_CCU_INVALIDATE_COLOR) >= 1ULL);
    M2A_ASSERT(count_sysmem_pkt7_op(words1, dw3_e, M2A_CP_WAIT_FOR_IDLE) >= 1ULL);
    m2a_cmdbuf_release(cb3);

    /* Case D: CCU-only clean preserves M2A_INVAL_UCHE on other dirty BOs. */
    struct m2a_cmdbuf *cb4 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb4) == M2A_OK);
    struct m2a_flush_state *fst4 = m2a_cmdbuf_flush_state(cb4);
    rp.tracked_read_hazards = true;
    rp.colors[0].load_op = A7XX_LOAD_LOAD;
    rp.colors[0].bo = bo_a;
    memset(words0, 0, sizeof(words0));
    struct m2a_cs c4_0 = {words0, words0, words0 + 16384, NULL, NULL, NULL};
    rp.cs = &c4_0;
    M2A_ASSERT(a7xx_render_pass_begin(cb4, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    m2a_flush_mark_emitted(fst4, M2A_FLUSH_CCU_COLOR);
    M2A_ASSERT(fst4->hazards != NULL && fst4->hazard_write_union == M2A_INVAL_UCHE);

    rp.colors[0].bo = bo_b;
    memset(words1, 0, sizeof(words1));
    struct m2a_cs c4_1 = {words1, words1, words1 + 16384, NULL, NULL, NULL};
    rp.cs = &c4_1;
    M2A_ASSERT(a7xx_render_pass_begin(cb4, &rp, &enc) == M2A_OK);
    a7xx_render_note_read_bo(enc, bo_a);
    M2A_ASSERT(fst4->hazards == NULL && fst4->hazard_write_union == 0u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw4_1 = m2a_cs_dwords(&c4_1);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words1, dw4_1, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words1, dw4_1, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    m2a_cmdbuf_release(cb4);

    m2a_bo_release(bo_c);
    m2a_bo_release(bo_b);
    m2a_bo_release(bo_a);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p6g_color_blit_pipelined_read_hazard(void) {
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
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *src_bo = NULL, *dst_bo = NULL, *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_layout lay;
    M2A_ASSERT(a7xx_tex_layout_init(&lay, &td, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, lay.total_size, M2A_BO_GPU_READ_WRITE, false, &src_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, lay.total_size, M2A_BO_GPU_READ_WRITE, false, &dst_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, lay.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);

    uint32_t blit_w[4096];
    memset(blit_w, 0, sizeof(blit_w));
    struct m2a_cs bcs = {blit_w, blit_w, blit_w + 4096u, NULL, NULL, NULL};
    struct m2a_blit_op op;
    memset(&op, 0, sizeof(op));
    op.kind = A7XX_BLIT_COPY_TEX;
    op.chip = chip;
    op.src_bo = src_bo; op.src_layout = &lay; op.src_format = M2A_FMT_RGBA8_UNORM;
    op.dst_bo = dst_bo; op.dst_layout = &lay; op.dst_format = M2A_FMT_RGBA8_UNORM;
    op.width = 64u; op.height = 64u;
    op.flush_after = false;
    M2A_ASSERT(a7xx_blit_emit_cs(&bcs, fst, &op) == M2A_OK);
    M2A_ASSERT((fst->hazard_write_union & M2A_FLUSH_BLIT_CACHE) == 0u);

    uint32_t rp_w[8192];
    memset(rp_w, 0, sizeof(rp_w));
    struct m2a_cs rpcs = {rp_w, rp_w, rp_w + 8192u, NULL, NULL, NULL};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u; rp.height = 64u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &lay;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp.tracked_read_hazards = true;
    rp.chip = chip;
    rp.cs = &rpcs;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_note_read_bo(enc, dst_bo);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    uint32_t dw = m2a_cs_dwords(&rpcs);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(rp_w, dw, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(rp_w, dw, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(rp_w, dw, M2A_VGT_CCU_RESOLVE_CLEAN), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(rp_w, dw, M2A_CP_WAIT_MEM_WRITES), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(rp_w, dw, M2A_CP_WAIT_FOR_IDLE), 1ULL);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_bo_release(dst_bo);
    m2a_bo_release(src_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r34_border_color_per_cb_and_bb_seq_note(void) {
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *bc_bo = NULL, *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &bc_bo) == M2A_OK);
    m2a_device_set_border_color_bo(dev, bc_bo);
    M2A_ASSERT(m2a_device_border_color_bo(dev) == bc_bo);
    M2A_ASSERT(m2a_device_bo_is_retired(dev, bc_bo));
    m2a_device_send_bb_seq_note(dev, 1u, 1u, 0u);
    m2a_device_send_bb_seq_note(dev, 2u, 1u, 1u);

    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_layout lay;
    M2A_ASSERT(a7xx_tex_layout_init(&lay, &td, chip) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    /* Both CB#1 and CB#2 must re-emit SP_TP_BORDER_COLOR_BASE_ADDR and SP_PS_TP_BORDER_COLOR_BASE_ADDR. */
    for (uint32_t cbi = 0u; cbi < 2u; cbi++) {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        uint32_t words[8192];
        memset(words, 0, sizeof(words));
        struct m2a_cs rpcs = {words, words, words + 8192u, NULL, NULL, NULL};
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 64u; rp.height = 64u; rp.color_count = 1u;
        rp.colors[0].bo = rt_bo; rp.colors[0].layout = &lay;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR;
        rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.mode_pref = (cbi == 0u) ? A7XX_RP_MODE_FORCE_SYSMEM : A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = chip;
        rp.cs = &rpcs;
        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
        uint32_t dw = m2a_cs_dwords(&rpcs);
        uint32_t lo = 0u;
        M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_SP_TP_BORDER_COLOR_BASE_ADDR_LO, &lo) &&
                   lo == (uint32_t)(bc_bo->iova & 0xffffffffULL));
        M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR_LO, &lo) &&
                   lo == (uint32_t)(bc_bo->iova & 0xffffffffULL));
        m2a_cmdbuf_release(cb);
    }

    m2a_device_set_border_color_bo(dev, NULL);
    m2a_bo_release(bc_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r34_tiled_bgra_swap_mutableen_and_view_override(void) {
    struct m2a_chip_info chip = make_a750_chip();

    /* 1. Non-mutable TILE_3 BGRA8_UNORM / BGRA8_SRGB / BGR10A2_UNORM must emit
     *    SWAP = WZYX (0) and MUTABLEEN = 0 across CCU, RB_BLIT, RB_2D, SP_2D, TPL1, IBO. */
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_BGRA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 128u;
    td.height = 128u;
    td.depth = 1u;
    td.mip_levels = 1u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC;

    struct a7xx_tex_layout l_nomut;
    M2A_ASSERT(a7xx_tex_layout_init(&l_nomut, &td, &chip) == M2A_OK);
    M2A_ASSERT_EQ_U64(l_nomut.tile_mode, (uint64_t)A7XX_TILE_3);
    M2A_ASSERT(l_nomut.ubwc_enabled);
    M2A_ASSERT(!l_nomut.is_mutable);

    struct a7xx_tex_view_desc tv;
    memset(&tv, 0, sizeof(tv));
    tv.layout = &l_nomut;
    tv.base_iova = 0x40000000ULL;
    tv.mip_count = 1u;
    tv.layer_count = 1u;

    uint32_t tc[16], sc[16];
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT(a7xx_pack_storage_const64(sc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64((tc[0] >> 30) & 0x3u, 0u);
    M2A_ASSERT_EQ_U64((sc[0] >> 30) & 0x3u, 0u);
    M2A_ASSERT_EQ_U64((tc[1] >> 31) & 0x1u, 0u);
    M2A_ASSERT_EQ_U64((sc[1] >> 31) & 0x1u, 0u);

    uint32_t mrt_nomut = a7xx_encode_rb_mrt_buf_info(&l_nomut, M2A_FMT_BGRA8_UNORM, 0u);
    uint32_t blt_nomut = a7xx_encode_rb_blit_dst_info(&l_nomut, M2A_FMT_BGRA8_UNORM, 0u, false);
    uint32_t d2d_nomut = a7xx_encode_rb_2d_dst_info(&l_nomut, M2A_FMT_BGRA8_UNORM, 0u);
    uint32_t s2d_nomut = a7xx_encode_sp_ps_2d_src_info(&l_nomut, M2A_FMT_BGRA8_UNORM, 0u, false);
    M2A_ASSERT_EQ_U64((mrt_nomut >> 13) & 0x3u, 0u);
    M2A_ASSERT_EQ_U64((mrt_nomut >> 16) & 0x1u, 0u);
    M2A_ASSERT_EQ_U64((blt_nomut >> 5) & 0x3u, 0u);
    M2A_ASSERT_EQ_U64((blt_nomut >> 16) & 0x1u, 0u);
    M2A_ASSERT_EQ_U64((d2d_nomut >> 10) & 0x3u, 0u);
    M2A_ASSERT_EQ_U64((d2d_nomut >> 17) & 0x1u, 0u);
    M2A_ASSERT_EQ_U64((s2d_nomut >> 10) & 0x3u, 0u);
    M2A_ASSERT_EQ_U64((s2d_nomut >> 29) & 0x1u, 0u);

    /* Non-mutable cross-swap view (BGRA8 parent -> RGBA8 view) swaps X <-> Z in TPL1 swizzle. */
    tv.format_override = M2A_FMT_RGBA8_UNORM;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 0u), A7XX_TEX_SWIZ_Z);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 1u), A7XX_TEX_SWIZ_Y);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 2u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 3u), A7XX_TEX_SWIZ_W);

    /* 2. Mutable TILE_3 BGRA8_UNORM keeps UBWC, sets MUTABLEEN=1, and honors SWAP=WXYZ (1)
     *    on BGRA8 views and SWAP=WZYX (0) on RGBA8 views. */
    td.usage_flags |= M2A_TEX_USAGE_MUTABLE;
    struct a7xx_tex_layout l_mut;
    M2A_ASSERT(a7xx_tex_layout_init(&l_mut, &td, &chip) == M2A_OK);
    M2A_ASSERT_EQ_U64(l_mut.tile_mode, (uint64_t)A7XX_TILE_3);
    M2A_ASSERT(l_mut.ubwc_enabled);
    M2A_ASSERT(l_mut.is_mutable);

    tv.layout = &l_mut;
    tv.format_override = M2A_FMT_BGRA8_UNORM;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT(a7xx_pack_storage_const64(sc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64((tc[0] >> 30) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64((sc[0] >> 30) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64((tc[1] >> 31) & 0x1u, 1u);
    M2A_ASSERT_EQ_U64((sc[1] >> 31) & 0x1u, 1u);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 0u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 2u), A7XX_TEX_SWIZ_Z);

    tv.format_override = M2A_FMT_RGBA8_UNORM;
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    M2A_ASSERT_EQ_U64((tc[0] >> 30) & 0x3u, 0u);
    M2A_ASSERT_EQ_U64((tc[1] >> 31) & 0x1u, 1u);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 0u), A7XX_TEX_SWIZ_X);
    M2A_ASSERT_EQ_U64(tc0_swiz(tc, 2u), A7XX_TEX_SWIZ_Z);

    uint32_t mrt_mut = a7xx_encode_rb_mrt_buf_info(&l_mut, M2A_FMT_BGRA8_UNORM, 0u);
    uint32_t blt_mut = a7xx_encode_rb_blit_dst_info(&l_mut, M2A_FMT_BGRA8_UNORM, 0u, false);
    uint32_t d2d_mut = a7xx_encode_rb_2d_dst_info(&l_mut, M2A_FMT_BGRA8_UNORM, 0u);
    uint32_t s2d_mut = a7xx_encode_sp_ps_2d_src_info(&l_mut, M2A_FMT_BGRA8_UNORM, 0u, false);
    M2A_ASSERT_EQ_U64((mrt_mut >> 13) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64((mrt_mut >> 16) & 0x1u, 1u);
    M2A_ASSERT_EQ_U64((blt_mut >> 5) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64((blt_mut >> 16) & 0x1u, 1u);
    M2A_ASSERT_EQ_U64((d2d_mut >> 10) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64((d2d_mut >> 17) & 0x1u, 1u);
    M2A_ASSERT_EQ_U64((s2d_mut >> 10) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64((s2d_mut >> 29) & 0x1u, 1u);

    /* 3. Color attachment view format override (c->format != c->layout->format) is honored. */
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;
    struct m2a_bo *rt_bo = NULL;
    struct m2a_bo *ib_bo = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct a7xx_tex_desc pdesc = td;
    pdesc.format = M2A_FMT_RGBA8_UNORM;
    struct a7xx_tex_layout play;
    M2A_ASSERT(a7xx_tex_layout_init(&play, &pdesc, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, play.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536u, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &ib_bo) == M2A_OK);

    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.chip = &chip;
    rp.width = 128u;
    rp.height = 128u;
    rp.color_count = 1u;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].layout = &play;
    rp.colors[0].format = M2A_FMT_BGRA8_SRGB; /* view overrides RGBA8_UNORM parent */
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.uses_fb_fetch = true;
    rp.cs = &cs;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    const uint32_t *fb_desc =
        (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->fb_desc_bo) + enc->fb_desc_off);
    M2A_ASSERT(fb_desc != NULL);
    M2A_ASSERT((fb_desc[0] & (1u << 2)) != 0u);      /* SRGB from view format */
    M2A_ASSERT_EQ_U64((fb_desc[0] >> 30) & 0x3u, 1u);/* WXYZ swap on mutable GMEM */
    M2A_ASSERT_EQ_U64((fb_desc[1] >> 31) & 0x1u, 1u);/* MUTABLEEN on GMEM FB-fetch */
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    const uint32_t *words = (const uint32_t *)m2a_bo_cpu_map(ib_bo);
    uint32_t dw = m2a_cs_dwords(&cs);
    uint32_t mrt_val = 0u;
    M2A_ASSERT(cs_find_pkt4_val(words, dw, M2A_REG_A7XX_RB_MRT(0) + 2u, &mrt_val));
    M2A_ASSERT_EQ_U64((mrt_val >> 13) & 0x3u, 1u);
    M2A_ASSERT_EQ_U64((mrt_val >> 16) & 0x1u, 1u);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib_bo);
    m2a_bo_release(rt_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r34_compute_min_stage_buf_slots(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    /* Even with zero explicit bindings, min_stage_buf_slots binds a zeroed Set 0 table. */
    struct m2a_compute_dispatch cdisp;
    memset(&cdisp, 0, sizeof(cdisp));
    cdisp.chip = &chip;
    cdisp.min_stage_buf_slots = M2A_STAGE_BUF_SLOT_COUNT;

    uint64_t set_iova[M2A_A7XX_MAX_BINDLESS_SETS];
    uint32_t active_sets = 0u;
    M2A_ASSERT(a7xx_bindless_prepare_compute(cb, dev, &cdisp, set_iova, &active_sets) == M2A_OK);
    M2A_ASSERT((active_sets & 1u) != 0u);
    M2A_ASSERT(set_iova[0] != 0ULL);

    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r56_sysmem_overlap_and_clear3d_catchup(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *ib_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &ib_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd_nofb, pd_fb;
    memset(&pd_nofb, 0, sizeof(pd_nofb));
    fill_vs_pos_col_desc(&pd_nofb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_nofb.fs, fs_bo, 0ULL);
    pd_nofb.prim_type = A7XX_PRIM_TRILIST;
    pd_nofb.mrt_count = 1u;
    pd_nofb.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd_nofb.chip = &chip;
    pd_fb = pd_nofb;
    pd_fb.fs.uses_fb_fetch = true;
    pd_fb.fs.fbfetch_mrt_mask = 0x1u;

    struct a7xx_graphics_pipeline pipe_nofb, pipe_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd_nofb) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb, &pd_fb) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_viewport_scissor_cso vp;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_shader_bin c3_vs, c3_fs;
    memset(&c3_vs, 0, sizeof(c3_vs));
    c3_vs.stage = M2A_SHADER_STAGE_VERTEX;
    c3_vs.code = (uint32_t *)vs_pos_col_bin;
    c3_vs.code_bytes = sizeof(vs_pos_col_bin);
    c3_vs.instrlen = 1u;
    c3_vs.full_regs = 2u;
    c3_vs.writes_pos = true;
    c3_vs.inputs_count = 1u;
    c3_vs.inputs[0].slot = M2A_NIR_VERT_ATTRIB_GENERIC0;
    c3_vs.inputs[0].regid = 0u;
    c3_vs.inputs[0].compmask = 0xfu;
    c3_vs.outputs_count = 1u;
    c3_vs.outputs[0].slot = M2A_NIR_VARYING_SLOT_POS;
    c3_vs.outputs[0].regid = 0u;
    c3_vs.outputs[0].compmask = 0xfu;
    memset(&c3_fs, 0, sizeof(c3_fs));
    c3_fs.stage = M2A_SHADER_STAGE_FRAGMENT;
    c3_fs.code = (uint32_t *)fs_col_bin;
    c3_fs.code_bytes = sizeof(fs_col_bin);
    c3_fs.instrlen = 1u;
    c3_fs.full_regs = 2u;
    c3_fs.constlen = 4u;
    c3_fs.driver_params_ubo_idx = -1;
    c3_fs.consts_ubo_idx = -1;
    c3_fs.outputs_count = 1u;
    c3_fs.outputs[0].slot = M2A_NIR_FRAG_RESULT_DATA0;
    c3_fs.outputs[0].regid = 0u;
    c3_fs.outputs[0].compmask = 0xfu;
    struct a7xx_sysmem_clear3d *c3 = NULL;
    M2A_ASSERT(a7xx_sysmem_clear3d_create(dev, &c3_vs, &c3_fs, 0u, &c3) == M2A_OK);
    m2a_device_set_clear3d(dev, c3);

    /* Case 1 (r57 hybrid): Direct SYSMEM keeps non-fb_fetch at NO_FLUSH, emits 1 SYSMEM RAW barrier
     * for nofb -> fb, elides RAW/WAR for consecutive fb -> fb, and emits 1 WAR WFI for fb -> nofb. */
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u; rp.height = 64u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.uses_fb_fetch = true;
    rp.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp.chip = &chip;
    rp.cs = &cs;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT(!enc->use_gmem);
    uint32_t dw_begin = m2a_cs_dwords(&cs);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_c1_n0 = m2a_cs_dwords(&cs);
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_c1_f0 = m2a_cs_dwords(&cs);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_c1_f1 = m2a_cs_dwords(&cs);
    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    const uint32_t *ib_w = (const uint32_t *)m2a_bo_cpu_map(ib_bo);
    uint32_t dw_draws = m2a_cs_dwords(&cs);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c1_n0, dw_c1_f0 - dw_c1_n0, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c1_n0, dw_c1_f0 - dw_c1_n0, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c1_n0, dw_c1_f0 - dw_c1_n0, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c1_n0, dw_c1_f0 - dw_c1_n0, M2A_VGT_CACHE_FLUSH7), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c1_f0, dw_c1_f1 - dw_c1_f0, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c1_f0, dw_c1_f1 - dw_c1_f0, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(ib_w + dw_c1_f0, dw_c1_f1 - dw_c1_f0, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(ib_w + dw_c1_f1, dw_draws - dw_c1_f1, M2A_CP_WAIT_FOR_IDLE), 1ULL);
    (void)dw_begin;
    struct a7xx_rp_end_stats st1;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st1) == M2A_OK);
    M2A_ASSERT(!st1.used_gmem);
    M2A_ASSERT_EQ_U64(st1.fb_raw_barriers, 1ULL);
    M2A_ASSERT_EQ_U64(st1.fb_war_barriers, 1ULL);

    /* Case 2: Direct SYSMEM clear3d + lazy fb_fetch (uses_fb_fetch=false) emits 1 catch-up
     * SYSMEM RAW barrier before Draw 0 (clear3d -> fb), 0 for fb -> fb, and 1 WAR WFI for fb -> nofb. */
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.uses_fb_fetch = false;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT(enc->used_3d_clear);
    uint32_t dw_c3 = m2a_cs_dwords(&cs);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_d0 = m2a_cs_dwords(&cs);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_d0b = m2a_cs_dwords(&cs);
    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_d1 = m2a_cs_dwords(&cs);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c3, dw_d0 - dw_c3, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c3, dw_d0 - dw_c3, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c3, dw_d0 - dw_c3, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_c3, dw_d0 - dw_c3, M2A_VGT_CACHE_FLUSH7), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(ib_w + dw_d0, dw_d0b - dw_d0, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(ib_w + dw_d0, dw_d0b - dw_d0, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(ib_w + dw_d0b, dw_d1 - dw_d0b, M2A_CP_WAIT_FOR_IDLE), 1ULL);
    struct a7xx_rp_end_stats st2;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st2) == M2A_OK);
    M2A_ASSERT_EQ_U64(st2.fb_raw_barriers, 1ULL);
    M2A_ASSERT_EQ_U64(st2.fb_war_barriers, 1ULL);

    m2a_cmdbuf_release(cb);
    m2a_device_set_clear3d(dev, NULL);
    a7xx_sysmem_clear3d_destroy(c3);
    m2a_bo_release(vb_bo);
    m2a_bo_release(ib_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r63_fbfetch_demote_split_thresholds(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL;
    struct m2a_bo *ib_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &ib_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 1024u, .height = 1024u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd_nofb, pd_fb;
    memset(&pd_nofb, 0, sizeof(pd_nofb));
    fill_vs_pos_col_desc(&pd_nofb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_nofb.fs, fs_bo, 0ULL);
    pd_nofb.prim_type = A7XX_PRIM_TRILIST;
    pd_nofb.mrt_count = 1u;
    pd_nofb.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd_nofb.chip = &chip;
    pd_fb = pd_nofb;
    pd_fb.fs.uses_fb_fetch = true;
    pd_fb.fs.fbfetch_mrt_mask = 0x1u;

    struct a7xx_graphics_pipeline pipe_nofb, pipe_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd_nofb) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb, &pd_fb) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_cs cs;
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 1024u; rp.height = 1024u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.uses_fb_fetch = true;
    rp.mode_pref = A7XX_RP_MODE_AUTO;
    rp.chip = &chip;
    rp.cs = &cs;

    /* Sub-test 1: 34 total draws with 3 fb_fetch draws (<=96 draws, <=8 fb_fetch) demotes to SYSMEM. */
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    for (uint32_t d = 0u; d < 31u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    for (uint32_t d = 0u; d < 3u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_OK);
    struct a7xx_rp_end_stats st1;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st1) == M2A_OK);
    M2A_ASSERT(!st1.used_gmem);

    /* Sub-test 2: 12 total draws with 9 fb_fetch draws (<=96 draws, >8 fb_fetch) stays in GMEM
     * with gmem_overlap_active enabled and speculative RAW/WAR barriers NOP'd in GMEM (0 barriers). */
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    for (uint32_t d = 0u; d < 2u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    for (uint32_t d = 0u; d < 9u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_FB_FETCH);
    M2A_ASSERT(enc->gmem_overlap_active);
    struct a7xx_rp_end_stats st2;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st2) == M2A_OK);
    M2A_ASSERT(st2.used_gmem);
    M2A_ASSERT_EQ_U64(st2.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st2.fb_war_barriers, 0ULL);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(ib_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static bool draw_cs_has_ds_gid(const uint32_t *w, uint32_t dw, uint32_t gid_want,
                               uint32_t *out_enable_mask) {
    for (uint32_t i = 0u; i < dw; i++) {
        uint32_t pkt = w[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            if (op == M2A_CP_SET_DRAW_STATE) {
                for (uint32_t k = 0u; k + 2u < n && i + 1u + k + 2u < dw; k += 3u) {
                    uint32_t hdr = w[i + 1u + k];
                    uint32_t gid = (hdr >> 24) & 0x1fu;
                    if (gid == gid_want) {
                        if (out_enable_mask) {
                            *out_enable_mask = (hdr >> 20) & 0x7u;
                        }
                        return true;
                    }
                }
            }
            i += n;
        }
    }
    return false;
}

static void verify_cs_pkt7_parity(const uint32_t *w, uint32_t dw) {
    for (uint32_t i = 0u; i < dw; i++) {
        uint32_t pkt = w[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t c = pkt & 0x7fu;
            M2A_ASSERT(i + c < dw);
            i += c;
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t c = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            M2A_ASSERT_EQ_U64(pkt, m2a_pm4_pkt7_hdr(op, c));
            M2A_ASSERT(i + c < dw);
            i += c;
        }
    }
}

static void check_r65_spec_gmem_overlap_nop_patching(bool gen8) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT((gen8 ? m2a_fake_a840_create : m2a_fake_a750_create)(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    if (gen8) chip = *m2a_device_chip_info(dev);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 512u, .height = 512u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd_nofb, pd_fb0, pd_fb1;
    memset(&pd_nofb, 0, sizeof(pd_nofb));
    fill_vs_pos_col_desc(&pd_nofb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_nofb.fs, fs_bo, 0ULL);
    pd_nofb.prim_type = A7XX_PRIM_TRILIST;
    pd_nofb.mrt_count = 1u;
    pd_nofb.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd_nofb.chip = &chip;
    pd_fb0 = pd_nofb;
    pd_fb0.fs.uses_fb_fetch = true;
    pd_fb0.fs.fbfetch_mrt_mask = 0x1u;
    pd_fb1 = pd_nofb;
    pd_fb1.mrt_count = 2u;
    pd_fb1.mrt_formats[1] = M2A_FMT_BGRA8_UNORM;
    pd_fb1.fs.uses_fb_fetch = true;
    pd_fb1.fs.fbfetch_mrt_mask = 0x2u;

    struct a7xx_graphics_pipeline pipe_nofb, pipe_fb0, pipe_fb1;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd_nofb) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb0, &pd_fb0) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb1, &pd_fb1) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    /* Render pass has memoryless color[1] so it stays in GMEM once color[1] is touched. */
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 512u; rp.height = 512u; rp.color_count = 2u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[1].memoryless = true;
    rp.colors[1].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp.uses_fb_fetch = true;
    rp.mode_pref = A7XX_RP_MODE_AUTO;
    rp.chip = &chip;

    /* Case A: touching memoryless color[1] keeps GMEM. Both speculative
     * barriers become NOPs. Group 10 handles WAR on the GMEM path. */
    struct m2a_cmdbuf *cbA = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cbA) == M2A_OK);
    struct a7xx_render_encoder *encA = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cbA, &rp, &encA) == M2A_OK);
    M2A_ASSERT_EQ_U64(encA->gmem_spec_overlap_from_start, 1ULL);
    M2A_ASSERT(encA->state_cs_bo != NULL && encA->draw_cs_bo != NULL);
    a7xx_render_bind_rasterizer(encA, &rast);
    a7xx_render_bind_blend(encA, &blend);
    a7xx_render_bind_depth_stencil(encA, &ds);
    a7xx_render_bind_vertex_input(encA, &vi);
    a7xx_render_bind_vb(encA, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(encA, &pipe_nofb);
    a7xx_render_draw(encA, 3u, 1u, 0u, 0u); /* Draw 0: writes color[0], NO_FLUSH */
    a7xx_render_bind_pipeline(encA, &pipe_fb0);
    a7xx_render_draw(encA, 3u, 1u, 0u, 0u); /* Draw 1: fb_fetch color[0], spec RAW */
    a7xx_render_bind_pipeline(encA, &pipe_nofb);
    a7xx_render_draw(encA, 3u, 1u, 0u, 0u); /* Draw 2: non-fb_fetch color[0], spec WAR */
    a7xx_render_bind_pipeline(encA, &pipe_fb1);
    a7xx_render_draw(encA, 3u, 1u, 0u, 0u); /* Draw 3: touches memoryless color[1] -> stays GMEM */
    /* Case A: draws 0..2 NOP both RAW and WAR barriers! */
    M2A_ASSERT_EQ_U64(encA->spec_fb_barrier_count, 2ULL);
    M2A_ASSERT_EQ_U64(encA->fb_raw_barriers, 1ULL);
    M2A_ASSERT_EQ_U64(encA->fb_war_barriers, 1ULL);
    M2A_ASSERT_EQ_U64((encA->tile_init_fbfetch_mask & 0x1u) != 0u, 1ULL);

    const uint32_t *drawA = encA->draw_cs.start;
    uint32_t ddwA = m2a_cs_dwords(&encA->draw_cs);
    struct m2a_cs *pcsA = encA->cs;
    const uint32_t *priA = pcsA->start;
    uint32_t ds_maskA = 0u;
    M2A_ASSERT(draw_cs_has_ds_gid(drawA, ddwA, 10u, &ds_maskA));
    M2A_ASSERT_EQ_U64(ds_maskA, M2A_A7XX_DS_GMEM);

    struct a7xx_rp_end_stats stA;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(encA, &stA) == M2A_OK);
    M2A_ASSERT(stA.used_gmem);
    M2A_ASSERT_EQ_U64(stA.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(stA.fb_war_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(drawA, ddwA, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(drawA, ddwA, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(drawA, ddwA, M2A_CP_NOP), 2ULL);
    verify_cs_pkt7_parity(drawA, ddwA);
    uint32_t pdwA = m2a_cs_dwords(pcsA);
    M2A_ASSERT(count_sysmem_pkt7_event7(priA, pdwA, M2A_VGT_CCU_RESOLVE_CLEAN) >= 2ULL);

    uint64_t epA = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cbA, &epA) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cbA, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fiA;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fiA));
    m2a_cmdbuf_release(cbA);

    /* Case B: SYSMEM demote (Draws 0..2 only, memoryless color[1] untouched).
     * Speculative barriers remain intact (NOT NOP'd) and execute on the fake device. */
    struct m2a_cmdbuf *cbB = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cbB) == M2A_OK);
    struct a7xx_render_encoder *encB = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cbB, &rp, &encB) == M2A_OK);
    a7xx_render_bind_rasterizer(encB, &rast);
    a7xx_render_bind_blend(encB, &blend);
    a7xx_render_bind_depth_stencil(encB, &ds);
    a7xx_render_bind_vertex_input(encB, &vi);
    a7xx_render_bind_vb(encB, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(encB, &pipe_nofb);
    a7xx_render_draw(encB, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(encB, &pipe_fb0);
    a7xx_render_draw(encB, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(encB, &pipe_nofb);
    a7xx_render_draw(encB, 3u, 1u, 0u, 0u);
    const uint32_t *drawB = encB->draw_cs.start;
    uint32_t ddwB = m2a_cs_dwords(&encB->draw_cs);
    struct a7xx_rp_end_stats stB;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(encB, &stB) == M2A_OK);
    M2A_ASSERT(!stB.used_gmem);
    M2A_ASSERT_EQ_U64(stB.fb_raw_barriers, 1ULL);
    M2A_ASSERT_EQ_U64(stB.fb_war_barriers, 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(drawB, ddwB, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(drawB, ddwB, M2A_CP_WAIT_FOR_IDLE), gen8 ? 3ULL : 2ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(drawB, ddwB, M2A_CP_NOP), 0ULL);
    verify_cs_pkt7_parity(drawB, ddwB);

    uint64_t epB = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cbB, &epB) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cbB, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fiB;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fiB));
    m2a_cmdbuf_release(cbB);

    m2a_bo_release(vb_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r65_spec_gmem_overlap_nop_patching(void) {
    check_r65_spec_gmem_overlap_nop_patching(false);
}

static void test_a840_spec_gmem_overlap_nop_patching(void) {
    check_r65_spec_gmem_overlap_nop_patching(true);
}

static void test_r67_large_fbfetch_raw_barrier_cap(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 1800u, .height = 2880u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd_nofb, pd_fb0;
    memset(&pd_nofb, 0, sizeof(pd_nofb));
    fill_vs_pos_col_desc(&pd_nofb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_nofb.fs, fs_bo, 0ULL);
    pd_nofb.prim_type = A7XX_PRIM_TRILIST;
    pd_nofb.mrt_count = 1u;
    pd_nofb.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd_nofb.chip = &chip;
    pd_fb0 = pd_nofb;
    pd_fb0.fs.uses_fb_fetch = true;
    pd_fb0.fs.fbfetch_mrt_mask = 0x1u;

    struct a7xx_graphics_pipeline pipe_nofb, pipe_fb0;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd_nofb) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb0, &pd_fb0) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 1800u; rp.height = 2880u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.uses_fb_fetch = true;
    rp.mode_pref = A7XX_RP_MODE_AUTO;
    rp.chip = &chip;

    /* Case A: 1 non-fb draw + 2 consecutive fb_fetch draws on 1800x2880 -> stays in GMEM (large fb_fetch cap=0). */
    struct m2a_cmdbuf *cbA = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cbA) == M2A_OK);
    struct a7xx_render_encoder *encA = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cbA, &rp, &encA) == M2A_OK);
    a7xx_render_bind_rasterizer(encA, &rast);
    a7xx_render_bind_blend(encA, &blend);
    a7xx_render_bind_depth_stencil(encA, &ds);
    a7xx_render_bind_vertex_input(encA, &vi);
    a7xx_render_bind_vb(encA, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(encA, &pipe_nofb);
    a7xx_render_draw(encA, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(encA, &pipe_fb0);
    for (uint32_t d = 0u; d < 2u; d++) {
        a7xx_render_draw(encA, 3u, 1u, 0u, 0u);
    }
    struct a7xx_rp_end_stats stA;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(encA, &stA) == M2A_OK);
    M2A_ASSERT(stA.used_gmem && !stA.demoted_sysmem);
    M2A_ASSERT_EQ_U64(stA.fb_raw_barriers, 0ULL);
    uint64_t epA = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cbA, &epA) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cbA, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fiA;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fiA));
    m2a_cmdbuf_release(cbA);

    /* Case B: 4 alternating nofb->fb0 pairs (4 fb_fetch <= 8, 4th RAW triggers >=3) -> stays GMEM, barriers NOP'd. */
    struct m2a_cmdbuf *cbB = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cbB) == M2A_OK);
    struct a7xx_render_encoder *encB = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cbB, &rp, &encB) == M2A_OK);
    a7xx_render_bind_rasterizer(encB, &rast);
    a7xx_render_bind_blend(encB, &blend);
    a7xx_render_bind_depth_stencil(encB, &ds);
    a7xx_render_bind_vertex_input(encB, &vi);
    a7xx_render_bind_vb(encB, 0u, vb_bo, 0ULL, 4096u, 32u);
    for (uint32_t p = 0u; p < 4u; p++) {
        a7xx_render_bind_pipeline(encB, &pipe_nofb);
        a7xx_render_draw(encB, 3u, 1u, 0u, 0u);
        a7xx_render_bind_pipeline(encB, &pipe_fb0);
        a7xx_render_draw(encB, 3u, 1u, 0u, 0u);
    }
    const uint32_t *drawB = encB->draw_cs.start;
    uint32_t ddwB = m2a_cs_dwords(&encB->draw_cs);
    uint32_t ds_maskB = 0u;
    M2A_ASSERT(draw_cs_has_ds_gid(drawB, ddwB, 10u, &ds_maskB));
    M2A_ASSERT_EQ_U64(ds_maskB, M2A_A7XX_DS_GMEM);
    struct a7xx_rp_end_stats stB;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(encB, &stB) == M2A_OK);
    M2A_ASSERT(stB.used_gmem);
    M2A_ASSERT(!stB.demoted_sysmem);
    M2A_ASSERT_EQ_U64(stB.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(stB.fb_war_barriers, 0ULL);
    verify_cs_pkt7_parity(drawB, ddwB);
    uint64_t epB = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cbB, &epB) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cbB, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fiB;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fiB));
    m2a_cmdbuf_release(cbB);

    m2a_bo_release(vb_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r67_pre_begin_hoisted_read_hazard_before_clear3d(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *texA_bo = NULL, *texB_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &texA_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &texB_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_viewport_scissor_cso vp;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_shader_bin c3_vs, c3_fs;
    memset(&c3_vs, 0, sizeof(c3_vs));
    c3_vs.stage = M2A_SHADER_STAGE_VERTEX;
    c3_vs.code = (uint32_t *)vs_pos_col_bin;
    c3_vs.code_bytes = sizeof(vs_pos_col_bin);
    c3_vs.instrlen = 1u;
    c3_vs.full_regs = 2u;
    c3_vs.writes_pos = true;
    c3_vs.inputs_count = 1u;
    c3_vs.inputs[0].slot = M2A_NIR_VERT_ATTRIB_GENERIC0;
    c3_vs.inputs[0].regid = 0u;
    c3_vs.inputs[0].compmask = 0xfu;
    c3_vs.outputs_count = 1u;
    c3_vs.outputs[0].slot = M2A_NIR_VARYING_SLOT_POS;
    c3_vs.outputs[0].regid = 0u;
    c3_vs.outputs[0].compmask = 0xfu;
    memset(&c3_fs, 0, sizeof(c3_fs));
    c3_fs.stage = M2A_SHADER_STAGE_FRAGMENT;
    c3_fs.code = (uint32_t *)fs_col_bin;
    c3_fs.code_bytes = sizeof(fs_col_bin);
    c3_fs.instrlen = 1u;
    c3_fs.full_regs = 2u;
    c3_fs.constlen = 4u;
    c3_fs.driver_params_ubo_idx = -1;
    c3_fs.consts_ubo_idx = -1;
    c3_fs.outputs_count = 1u;
    c3_fs.outputs[0].slot = M2A_NIR_FRAG_RESULT_DATA0;
    c3_fs.outputs[0].regid = 0u;
    c3_fs.outputs[0].compmask = 0xfu;
    struct a7xx_sysmem_clear3d *c3 = NULL;
    M2A_ASSERT(a7xx_sysmem_clear3d_create(dev, &c3_vs, &c3_fs, 0u, &c3) == M2A_OK);
    m2a_device_set_clear3d(dev, c3);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    /* RP 1: write texA in SYSMEM, recording CCU_COLOR + UCHE_INVAL write hazard. */
    struct m2a_render_pass rp1;
    memset(&rp1, 0, sizeof(rp1));
    rp1.width = 64u; rp1.height = 64u; rp1.color_count = 1u;
    rp1.colors[0].bo = texA_bo; rp1.colors[0].layout = &rt_l;
    rp1.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp1.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp1.colors[0].store_op = A7XX_STORE_STORE;
    rp1.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp1.tracked_read_hazards = true;
    rp1.chip = &chip;
    struct a7xx_render_encoder *enc1 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp1, &enc1) == M2A_OK);
    a7xx_render_bind_rasterizer(enc1, &rast);
    a7xx_render_bind_viewport_scissor(enc1, &vp);
    a7xx_render_bind_blend(enc1, &blend);
    a7xx_render_bind_depth_stencil(enc1, &ds);
    a7xx_render_bind_vertex_input(enc1, &vi);
    a7xx_render_bind_vb(enc1, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc1, &pipe);
    a7xx_render_draw(enc1, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc1) == M2A_OK);

    /* Consume texA read hazard BEFORE RP 2 begins (mimicking _ensureHwEncoderStarted). */
    struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);
    M2A_ASSERT(fst != NULL);
    uint32_t haz = m2a_flush_consume_read(fst, texA_bo, M2A_INVAL_UCHE);
    M2A_ASSERT((haz & (M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE)) ==
               (M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE));

    /* RP 2: LOAD_CLEAR on texB using clear3d, followed by note_read_bo(texA) and Draw 0. */
    struct m2a_render_pass rp2;
    memset(&rp2, 0, sizeof(rp2));
    rp2.width = 64u; rp2.height = 64u; rp2.color_count = 1u;
    rp2.colors[0].bo = texB_bo; rp2.colors[0].layout = &rt_l;
    rp2.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp2.colors[0].load_op = A7XX_LOAD_CLEAR; rp2.colors[0].store_op = A7XX_STORE_STORE;
    rp2.colors[0].clear_color[3] = 1.0f;
    rp2.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp2.tracked_read_hazards = true;
    rp2.chip = &chip;
    struct a7xx_render_encoder *enc2 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp2, &enc2) == M2A_OK);
    const uint32_t *rp2_w = enc2->cs->start;
    uint32_t dw_after_begin = m2a_cs_dwords(enc2->cs);
    a7xx_render_bind_rasterizer(enc2, &rast);
    a7xx_render_bind_viewport_scissor(enc2, &vp);
    a7xx_render_bind_blend(enc2, &blend);
    a7xx_render_bind_depth_stencil(enc2, &ds);
    a7xx_render_bind_vertex_input(enc2, &vi);
    a7xx_render_bind_vb(enc2, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc2, &pipe);
    a7xx_render_note_read_bo(enc2, texA_bo);
    uint32_t dw_after_note = m2a_cs_dwords(enc2->cs);
    M2A_ASSERT_EQ_U64(dw_after_note, dw_after_begin);
    a7xx_render_draw(enc2, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st2;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc2, &st2) == M2A_OK);
    M2A_ASSERT(!st2.used_gmem);
    M2A_ASSERT(st2.used_clear3d);

    /* Find the clear3d CP_DRAW_INDX_OFFSET inside rp2 begin tokens; verify CCU_CLEAN_COLOR +
     * CACHE_INVALIDATE7 happened BEFORE it, and ZERO barriers happened after it before Draw 0. */
    uint32_t clear_draw_dw = dw_after_begin;
    for (uint32_t i = 0u; i < dw_after_begin; ) {
        uint32_t pkt = rp2_w[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += 1u + (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t op = (pkt >> 16) & 0x7fu;
            uint32_t n = pkt & 0x3fffu;
            if (op == M2A_CP_DRAW_INDX_OFFSET) {
                clear_draw_dw = i;
                break;
            }
            i += 1u + n;
        } else {
            i++;
        }
    }
    M2A_ASSERT(clear_draw_dw < dw_after_begin);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(rp2_w, clear_draw_dw, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(rp2_w, clear_draw_dw, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(rp2_w + clear_draw_dw, dw_after_begin - clear_draw_dw,
                                               M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(rp2_w + dw_after_begin, dw_after_note - dw_after_begin,
                                           M2A_CP_WAIT_FOR_IDLE), 0ULL);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_cmdbuf_release(cb);

    m2a_device_set_clear3d(dev, NULL);
    a7xx_sysmem_clear3d_destroy(c3);
    m2a_bo_release(vb_bo);
    m2a_bo_release(texB_bo);
    m2a_bo_release(texA_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r69_large_fbfetch_zero_war_and_2draw_cap(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_lg_bo = NULL, *rt_sm_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td_lg = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 1800u, .height = 2880u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_desc td_sm = td_lg;
    td_sm.width = 512u;
    td_sm.height = 512u;
    struct a7xx_tex_layout lg_l, sm_l;
    M2A_ASSERT(a7xx_tex_layout_init(&lg_l, &td_lg, &chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&sm_l, &td_sm, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, lg_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_lg_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, sm_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_sm_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd_nofb, pd_fb0;
    memset(&pd_nofb, 0, sizeof(pd_nofb));
    fill_vs_pos_col_desc(&pd_nofb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_nofb.fs, fs_bo, 0ULL);
    pd_nofb.prim_type = A7XX_PRIM_TRILIST;
    pd_nofb.mrt_count = 1u;
    pd_nofb.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd_nofb.chip = &chip;
    pd_fb0 = pd_nofb;
    pd_fb0.fs.uses_fb_fetch = true;
    pd_fb0.fs.fbfetch_mrt_mask = 0x1u;
    struct a7xx_graphics_pipeline pipe_nofb, pipe_fb0;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd_nofb) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb0, &pd_fb0) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_render_pass rp_lg;
    memset(&rp_lg, 0, sizeof(rp_lg));
    rp_lg.width = 1800u; rp_lg.height = 2880u; rp_lg.color_count = 1u;
    rp_lg.colors[0].bo = rt_lg_bo; rp_lg.colors[0].layout = &lg_l;
    rp_lg.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp_lg.colors[0].load_op = A7XX_LOAD_LOAD; rp_lg.colors[0].store_op = A7XX_STORE_STORE;
    rp_lg.uses_fb_fetch = true;
    rp_lg.mode_pref = A7XX_RP_MODE_AUTO;
    rp_lg.chip = &chip;

    struct m2a_render_pass rp_sm = rp_lg;
    rp_sm.width = 512u; rp_sm.height = 512u;
    rp_sm.colors[0].bo = rt_sm_bo; rp_sm.colors[0].layout = &sm_l;

    /* 1) 1800x2880 [regular -> fb_fetch -> fb_fetch]: stays in GMEM with 0 barriers (large fb_fetch cap=0). */
    struct m2a_cmdbuf *cb1 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb1) == M2A_OK);
    struct a7xx_render_encoder *enc1 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb1, &rp_lg, &enc1) == M2A_OK);
    a7xx_render_bind_rasterizer(enc1, &rast);
    a7xx_render_bind_blend(enc1, &blend);
    a7xx_render_bind_depth_stencil(enc1, &ds);
    a7xx_render_bind_vertex_input(enc1, &vi);
    a7xx_render_bind_vb(enc1, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc1, &pipe_nofb);
    a7xx_render_draw(enc1, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc1, &pipe_fb0);
    a7xx_render_draw(enc1, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc1, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st1;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc1, &st1) == M2A_OK);
    M2A_ASSERT(st1.used_gmem && !st1.demoted_sysmem);
    M2A_ASSERT_EQ_U64(st1.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st1.fb_war_barriers, 0ULL);
    uint64_t ep1 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb1, &ep1) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb1, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb1);

    /* 2) 1800x2880 [regular -> fb_fetch -> regular] (would_war): stays in GMEM, barriers NOP'd. */
    struct m2a_cmdbuf *cb2 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb2) == M2A_OK);
    struct a7xx_render_encoder *enc2 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb2, &rp_lg, &enc2) == M2A_OK);
    a7xx_render_bind_rasterizer(enc2, &rast);
    a7xx_render_bind_blend(enc2, &blend);
    a7xx_render_bind_depth_stencil(enc2, &ds);
    a7xx_render_bind_vertex_input(enc2, &vi);
    a7xx_render_bind_vb(enc2, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc2, &pipe_nofb);
    a7xx_render_draw(enc2, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc2, &pipe_fb0);
    a7xx_render_draw(enc2, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc2, &pipe_nofb);
    a7xx_render_draw(enc2, 3u, 1u, 0u, 0u);
    const uint32_t *draw2 = enc2->draw_cs.start;
    uint32_t ddw2 = m2a_cs_dwords(&enc2->draw_cs);
    struct a7xx_rp_end_stats st2;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc2, &st2) == M2A_OK);
    M2A_ASSERT(st2.used_gmem && !st2.demoted_sysmem);
    M2A_ASSERT_EQ_U64(st2.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st2.fb_war_barriers, 0ULL);
    verify_cs_pkt7_parity(draw2, ddw2);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(draw2, ddw2, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(draw2, ddw2, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    uint64_t ep2 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb2, &ep2) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb2, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb2);

    /* 3) 1800x2880 [regular -> fb_fetch x 3] (>2 fb_fetch draws): stays in GMEM, 0 barriers. */
    struct m2a_cmdbuf *cb3 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb3) == M2A_OK);
    struct a7xx_render_encoder *enc3 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb3, &rp_lg, &enc3) == M2A_OK);
    a7xx_render_bind_rasterizer(enc3, &rast);
    a7xx_render_bind_blend(enc3, &blend);
    a7xx_render_bind_depth_stencil(enc3, &ds);
    a7xx_render_bind_vertex_input(enc3, &vi);
    a7xx_render_bind_vb(enc3, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc3, &pipe_nofb);
    a7xx_render_draw(enc3, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc3, &pipe_fb0);
    a7xx_render_draw(enc3, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc3, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc3, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st3;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc3, &st3) == M2A_OK);
    M2A_ASSERT(st3.used_gmem && !st3.demoted_sysmem);
    M2A_ASSERT_EQ_U64(st3.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st3.fb_war_barriers, 0ULL);
    uint64_t ep3 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb3, &ep3) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb3, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb3);

    /* 4) 512x512 [regular -> fb_fetch -> regular -> fb_fetch]: still demotes to SYSMEM. */
    struct m2a_cmdbuf *cb4 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb4) == M2A_OK);
    struct a7xx_render_encoder *enc4 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb4, &rp_sm, &enc4) == M2A_OK);
    a7xx_render_bind_rasterizer(enc4, &rast);
    a7xx_render_bind_blend(enc4, &blend);
    a7xx_render_bind_depth_stencil(enc4, &ds);
    a7xx_render_bind_vertex_input(enc4, &vi);
    a7xx_render_bind_vb(enc4, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc4, &pipe_nofb);
    a7xx_render_draw(enc4, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc4, &pipe_fb0);
    a7xx_render_draw(enc4, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc4, &pipe_nofb);
    a7xx_render_draw(enc4, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc4, &pipe_fb0);
    a7xx_render_draw(enc4, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st4;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc4, &st4) == M2A_OK);
    M2A_ASSERT(!st4.used_gmem && st4.demoted_sysmem);
    M2A_ASSERT_EQ_U64(st4.fb_raw_barriers, 2ULL);
    M2A_ASSERT_EQ_U64(st4.fb_war_barriers, 1ULL);
    uint64_t ep4 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb4, &ep4) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb4, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_cmdbuf_release(cb4);

    m2a_bo_release(vb_bo);
    m2a_bo_release(rt_sm_bo);
    m2a_bo_release(rt_lg_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r70_sysmem_ccu_target_coherence_and_tile_single_wfi(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *rt2_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 512u, .height = 512u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(!rt_l.is_mutable);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt2_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd, pd_fb;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = &chip;
    pd_fb = pd;
    pd_fb.fs.uses_fb_fetch = true;
    pd_fb.fs.fbfetch_mrt_mask = 0x1u;
    struct a7xx_graphics_pipeline pipe, pipe_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb, &pd_fb) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 512u, 512u};
    struct a7xx_viewport_scissor_cso vp;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    /* 1) Back-to-back SYSMEM RPs rendering to same non-mutable color target rt_bo:
     *    RP2 emits 0 CCU_CLEAN_COLOR / CACHE_INVALIDATE7 / WFI, while RP3 reading rt_bo as texture
     *    STILL flushes CCU_CLEAN_COLOR + CACHE_INVALIDATE7. */
    struct m2a_cmdbuf *cb1 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb1) == M2A_OK);
    uint32_t words[16384];
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 512u; rp.height = 512u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp.tracked_read_hazards = true;
    rp.chip = &chip;

    struct a7xx_render_encoder *enc = NULL;
    struct m2a_cs cs1 = {words, words, words + 16384, NULL, NULL, NULL};
    rp.cs = &cs1;
    M2A_ASSERT(a7xx_render_pass_begin(cb1, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    memset(words, 0, sizeof(words));
    struct m2a_cs cs2 = {words, words, words + 16384, NULL, NULL, NULL};
    rp.cs = &cs2;
    M2A_ASSERT(a7xx_render_pass_begin(cb1, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw2, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw2, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(words, dw2, M2A_CP_WAIT_FOR_IDLE), 0ULL);

    memset(words, 0, sizeof(words));
    struct m2a_cs cs3 = {words, words, words + 16384, NULL, NULL, NULL};
    rp.colors[0].bo = rt2_bo;
    rp.cs = &cs3;
    M2A_ASSERT(a7xx_render_pass_begin(cb1, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_note_read_bo(enc, rt_bo);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw3 = m2a_cs_dwords(&cs3);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw3, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw3, M2A_VGT_CACHE_INVALIDATE7), 1ULL);

    /* 2) Non-CCU pending write hazard (M2A_FLUSH_UCHE) on rt2_bo forces flush when reused as SYSMEM RT. */
    struct m2a_flush_state *fst1 = m2a_cmdbuf_flush_state(cb1);
    M2A_ASSERT(fst1 != NULL);
    m2a_flush_record_write(fst1, rt2_bo, M2A_FLUSH_UCHE);
    memset(words, 0, sizeof(words));
    struct m2a_cs cs4 = {words, words, words + 16384, NULL, NULL, NULL};
    rp.cs = &cs4;
    M2A_ASSERT(a7xx_render_pass_begin(cb1, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw4 = m2a_cs_dwords(&cs4);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw4, M2A_VGT_CACHE_FLUSH7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(words, dw4, M2A_VGT_CCU_INVALIDATE_COLOR), 1ULL);
    M2A_ASSERT(count_sysmem_pkt7_op(words, dw4, M2A_CP_WAIT_FOR_IDLE) >= 1ULL);
    m2a_cmdbuf_release(cb1);

    /* 3) GMEM LOAD_CLEAR + fb_fetch per-tile sync uses pipelined CCU_RESOLVE_CLEAN -> CACHE_INVALIDATE7 without WFI. */
    struct m2a_bo *gm_bo = NULL;
    struct a7xx_tex_desc td_gm = td;
    td_gm.width = 1024u;
    td_gm.height = 1024u;
    td_gm.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout gm_l;
    M2A_ASSERT(a7xx_tex_layout_init(&gm_l, &td_gm, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, gm_l.total_size, M2A_BO_GPU_READ_WRITE, false, &gm_bo) == M2A_OK);

    struct m2a_cmdbuf *cb2 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb2) == M2A_OK);
    uint32_t *gm_words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(gm_words != NULL);
    struct m2a_cs gm_cs = {gm_words, gm_words, gm_words + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp_gm;
    memset(&rp_gm, 0, sizeof(rp_gm));
    rp_gm.width = 1024u; rp_gm.height = 1024u; rp_gm.color_count = 1u;
    rp_gm.colors[0].bo = gm_bo; rp_gm.colors[0].layout = &gm_l;
    rp_gm.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp_gm.colors[0].load_op = A7XX_LOAD_CLEAR; rp_gm.colors[0].store_op = A7XX_STORE_STORE;
    rp_gm.uses_fb_fetch = true;
    rp_gm.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp_gm.chip = &chip;
    rp_gm.cs = &gm_cs;

    struct a7xx_render_encoder *enc2 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb2, &rp_gm, &enc2) == M2A_OK);
    a7xx_render_bind_rasterizer(enc2, &rast);
    a7xx_render_bind_blend(enc2, &blend);
    a7xx_render_bind_depth_stencil(enc2, &ds);
    a7xx_render_bind_vertex_input(enc2, &vi);
    a7xx_render_bind_vb(enc2, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc2, &pipe_fb);
    a7xx_render_draw(enc2, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st_gm;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc2, &st_gm) == M2A_OK);
    M2A_ASSERT(st_gm.used_gmem && st_gm.final_nbins > 1u);

    uint32_t gm_dw = m2a_cs_dwords(&gm_cs);
    uint32_t seq_matches = 0u;
    uint32_t op_ring[4] = {0u, 0u, 0u, 0u};
    uint32_t ev_ring[4] = {0u, 0u, 0u, 0u};
    uint32_t pkt_idx = 0u;
    for (uint32_t i = 0u; i < gm_dw; ) {
        uint32_t hdr = gm_words[i];
        if ((hdr & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            op_ring[pkt_idx & 3u] = 0u;
            ev_ring[pkt_idx & 3u] = 0u;
            pkt_idx++;
            i += 1u + (hdr & 0x7fu);
        } else if ((hdr & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t op = (hdr >> 16) & 0x7fu;
            uint32_t n = hdr & 0x3fffu;
            uint32_t ev = (op == M2A_CP_EVENT_WRITE7 && n >= 1u && (i + 1u) < gm_dw)
                              ? (gm_words[i + 1u] & 0xffu)
                              : 0u;
            op_ring[pkt_idx & 3u] = op;
            ev_ring[pkt_idx & 3u] = ev;
            if (pkt_idx >= 2u &&
                op_ring[(pkt_idx - 2u) & 3u] == M2A_CP_EVENT_WRITE7 &&
                ev_ring[(pkt_idx - 2u) & 3u] == M2A_VGT_CCU_RESOLVE_CLEAN &&
                op_ring[(pkt_idx - 1u) & 3u] == M2A_CP_EVENT_WRITE7 &&
                ev_ring[(pkt_idx - 1u) & 3u] == M2A_VGT_CACHE_INVALIDATE7 &&
                op != M2A_CP_WAIT_FOR_IDLE) {
                seq_matches++;
            }
            pkt_idx++;
            i += 1u + n;
        } else {
            i++;
        }
    }
    M2A_ASSERT_EQ_U64(seq_matches, st_gm.final_nbins);

    struct m2a_bo *exec_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)gm_dw * 4ULL,
                            M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(exec_bo), gm_words, (size_t)gm_dw * 4u);
    m2a_bo_sync_cache(exec_bo, 0ULL, (uint64_t)gm_dw * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb2, exec_bo) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb2, exec_bo, gm_dw) == M2A_OK);
    m2a_bo_release(exec_bo);
    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb2, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb2, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_cmdbuf_release(cb2);

    free(gm_words);
    m2a_bo_release(gm_bo);
    m2a_bo_release(vb_bo);
    m2a_bo_release(rt2_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r74_turnip_single_wfi_ccu_to_uche_flush(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fake_ctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fake_ctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fake_ctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_bo *bo_live = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE, false, &bo_live) == M2A_OK);

    struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);
    M2A_ASSERT(fst != NULL);

    /* Case 1: Pure SYSMEM CCU->UCHE flush emits single post-inval WFI, 0 WAIT_MEM_WRITES,
     * and does NOT pollute overlapping live hazards with M2A_WAIT_MEM_WRITES. */
    m2a_flush_record_write(fst, bo_live,
                           M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH | M2A_INVAL_UCHE);
    uint32_t w1[64];
    struct m2a_cs cs1 = {w1, w1, w1 + 64u, NULL, NULL, NULL};
    a7xx_hw_emit_flush(&cs1, fst, M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE);
    uint32_t dw1 = m2a_cs_dwords(&cs1);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(w1, dw1, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(w1, dw1, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w1, dw1, M2A_CP_WAIT_MEM_WRITES), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w1, dw1, M2A_CP_WAIT_FOR_IDLE), 1ULL);
    M2A_ASSERT((fst->hazard_write_union & M2A_WAIT_MEM_WRITES) == 0u);
    M2A_ASSERT_EQ_U64(m2a_flush_consume_read(fst, bo_live, M2A_INVAL_UCHE),
                      (uint64_t)(M2A_FLUSH_CCU_DEPTH | M2A_INVAL_UCHE));

    /* Case 2: Explicit M2A_WAIT_MEM_WRITES retains pre-inval WFI + WAIT_MEM_WRITES + post-inval WFI. */
    uint32_t w2[64];
    struct m2a_cs cs2 = {w2, w2, w2 + 64u, NULL, NULL, NULL};
    a7xx_hw_emit_flush(&cs2, fst, M2A_FLUSH_CCU_COLOR | M2A_WAIT_MEM_WRITES | M2A_INVAL_UCHE);
    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w2, dw2, M2A_CP_WAIT_MEM_WRITES), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w2, dw2, M2A_CP_WAIT_FOR_IDLE), 2ULL);

    /* Case 3: Bindless descriptor invalidation (Type4 HLSQ_INVALIDATE_CMD) retains pre-inval WFI + WAIT_MEM_WRITES + post-inval WFI. */
    uint32_t w3[64];
    struct m2a_cs cs3 = {w3, w3, w3 + 64u, NULL, NULL, NULL};
    a7xx_hw_emit_flush(&cs3, fst, M2A_FLUSH_CCU_COLOR | M2A_INVAL_TPL1_DESC);
    uint32_t dw3 = m2a_cs_dwords(&cs3);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w3, dw3, M2A_CP_WAIT_MEM_WRITES), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w3, dw3, M2A_CP_WAIT_FOR_IDLE), 2ULL);

    m2a_bo_release(bo_live);
    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fake_ctx);
}

static void test_t1_aon_tick_math_and_rp_ts_summary(void) {
    /* 19.2 MHz Always-On counter: 19,200 ticks = 1000 us; 105,600 ticks = 5500 us */
    M2A_ASSERT_EQ_U64(m2a_aon_ticks_to_us(0ULL), 0ULL);
    M2A_ASSERT_EQ_U64(m2a_aon_ticks_to_us(19ULL), 1ULL);
    M2A_ASSERT_EQ_U64(m2a_aon_ticks_to_us(19200ULL), 1000ULL);
    M2A_ASSERT_EQ_U64(m2a_aon_ticks_to_us(105600ULL), 5500ULL);
    M2A_ASSERT_EQ_U64(m2a_aon_ticks_to_us(19200000ULL), 1000000ULL);
    M2A_ASSERT_EQ_U64(m2a_aon_delta_us(0ULL, 19200ULL), 0ULL);
    M2A_ASSERT_EQ_U64(m2a_aon_delta_us(500ULL, 500ULL), 0ULL);
    M2A_ASSERT_EQ_U64(m2a_aon_delta_us(500ULL, 400ULL), 0ULL);
    M2A_ASSERT_EQ_U64(m2a_aon_delta_us(1000ULL, 20200ULL), 1000ULL);
    M2A_ASSERT(m2a_aon_ticks_to_us(UINT64_MAX) > 0ULL);

    struct m2a_prof_ts_agg agg;
    memset(&agg, 0, sizeof(agg));
    for (uint32_t i = 1u; i <= 20u; i++) {
        struct m2a_prof_cb_result res;
        memset(&res, 0, sizeof(res));
        res.has_cb_ts = true;
        res.gpu_hw_us = (uint64_t)i * 100ULL;
        if ((i % 5u) == 0u) {
            res.sampled_rps = true;
            res.rp_count = 2u;
            res.rps[0].width = 1800u;
            res.rps[0].height = 2880u;
            res.rps[0].use_gmem = 1u;
            res.rps[0].nbins = 24u;
            res.rps[0].draw_count = 10u + i;
            res.rps[0].flush_count = 2u;
            res.rps[0].start_tick = 1000ULL;
            res.rps[0].end_tick = 1000ULL + (uint64_t)i * 1920ULL; /* i * 100 us */

            res.rps[1].width = 900u;
            res.rps[1].height = 1440u;
            res.rps[1].use_gmem = 0u;
            res.rps[1].nbins = 0u;
            res.rps[1].draw_count = 4u;
            res.rps[1].flush_count = 1u;
            res.rps[1].start_tick = 50000ULL;
            res.rps[1].end_tick = 50000ULL + 9600ULL; /* 500 us */
        }
        m2a_prof_ts_agg_record(&agg, &res);
    }

    char line[128];
    M2A_ASSERT(m2a_prof_ts_agg_snapshot_and_format(&agg, line, sizeof(line)));
    M2A_ASSERT(strlen(line) <= M2A_PROF_TS_LINE_MAX);
    M2A_ASSERT(strstr(line, "M2A_RP_TS n=20 avg=1050 p95=2000 mx=2000") != NULL);
    M2A_ASSERT(strstr(line, "1800x2880G24/30/2:2000") != NULL);
    /* Snapshot resets accumulator */
    M2A_ASSERT(!m2a_prof_ts_agg_snapshot_and_format(&agg, line, sizeof(line)));
}

static void test_t1_non_wfi_prof_timestamp_pm4(void) {
    /* 1) Direct non-WFI helper emits CP_REG_TO_MEM only, zero WFI / WAIT_MEM_WRITES. */
    uint32_t raw_dw[16];
    struct m2a_cs raw_cs = { raw_dw, raw_dw, raw_dw + 16u, NULL, NULL, NULL };
    uint64_t dst_iova = 0x123456789abcULL;
    a7xx_emit_prof_timestamp_no_wfi(&raw_cs, dst_iova);
    uint32_t raw_cnt = m2a_cs_dwords(&raw_cs);
    M2A_ASSERT_EQ_U64(raw_cnt, 4ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(raw_dw, raw_cnt, M2A_CP_REG_TO_MEM), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(raw_dw, raw_cnt, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(raw_dw, raw_cnt, M2A_CP_WAIT_MEM_WRITES), 0ULL);
    uint32_t reg_w0 = 0u;
    M2A_ASSERT(cs_contains_pkt7_op(raw_dw, raw_cnt, M2A_CP_REG_TO_MEM, &reg_w0));
    M2A_ASSERT_EQ_U64(reg_w0 & 0x3ffffu, M2A_REG_A7XX_CP_ALWAYS_ON_COUNTER);
    M2A_ASSERT_EQ_U64((reg_w0 >> 18) & 0xfffu, 2ULL);
    M2A_ASSERT((reg_w0 & (1u << 30)) != 0u);
    M2A_ASSERT_EQ_U64(raw_dw[2], (uint32_t)(dst_iova & 0xffffffffULL));
    M2A_ASSERT_EQ_U64(raw_dw[3], (uint32_t)(dst_iova >> 32));

    /* 2) Compare full SYSMEM + GMEM render pass WFI count with vs without profiling timestamps. */
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 64u * 64u * 4u, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);
    struct m2a_chip_info chip = make_a750_chip();

    for (int mode = 0; mode < 2; mode++) {
        uint64_t wfi_base = 0ULL;
        uint64_t wfi_prof = 0ULL;
        uint64_t r2m_base = 0ULL;
        uint64_t r2m_prof = 0ULL;

        for (int prof = 0; prof < 2; prof++) {
            struct m2a_cmdbuf *cb = NULL;
            M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
            if (prof != 0) {
                M2A_ASSERT(m2a_cmdbuf_prof_enable(cb, true) == M2A_OK);
            }
            struct m2a_render_pass rp;
            memset(&rp, 0, sizeof(rp));
            rp.width = 64u;
            rp.height = 64u;
            rp.color_count = 1u;
            rp.colors[0].bo = rt_bo;
            rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
            rp.colors[0].pitch = 256u;
            rp.colors[0].load_op = A7XX_LOAD_CLEAR;
            rp.colors[0].store_op = A7XX_STORE_STORE;
            rp.chip = &chip;
            rp.mode_pref = (mode == 0) ? A7XX_RP_MODE_FORCE_SYSMEM : A7XX_RP_MODE_FORCE_GMEM;

            struct a7xx_render_encoder *enc = NULL;
            M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
            M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

            uint64_t ep = 0ULL;
            M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
            M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);

            struct m2a_fake_fault_info fi;
            M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
            if (prof != 0) {
                struct m2a_prof_cb_result pres;
                M2A_ASSERT(m2a_cmdbuf_prof_get_result(cb, &pres));
                M2A_ASSERT_EQ_U64(pres.rp_count, 1ULL);
                M2A_ASSERT_EQ_U64(pres.rps[0].width, 64ULL);
                M2A_ASSERT_EQ_U64(pres.rps[0].height, 64ULL);
                M2A_ASSERT_EQ_U64(pres.rps[0].use_gmem, (mode == 1) ? 1ULL : 0ULL);
            }
            m2a_cmdbuf_release(cb);
        }

        /* Verify exact PM4 packet counts via external CS capture with & without active prof RP */
        for (int prof = 0; prof < 2; prof++) {
            struct m2a_cmdbuf *cb = NULL;
            M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
            if (prof != 0) {
                M2A_ASSERT(m2a_cmdbuf_prof_enable(cb, true) == M2A_OK);
                M2A_ASSERT(m2a_cmdbuf_prof_ensure_started(cb) != 0ULL);
            }
            uint32_t cs_dw[1024];
            struct m2a_cs ext_cs = { cs_dw, cs_dw, cs_dw + 1024u, NULL, NULL, NULL };
            struct m2a_render_pass rp;
            memset(&rp, 0, sizeof(rp));
            rp.width = 64u;
            rp.height = 64u;
            rp.color_count = 1u;
            rp.colors[0].bo = rt_bo;
            rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
            rp.colors[0].pitch = 256u;
            rp.colors[0].load_op = A7XX_LOAD_CLEAR;
            rp.colors[0].store_op = A7XX_STORE_STORE;
            rp.chip = &chip;
            rp.cs = &ext_cs;
            rp.mode_pref = (mode == 0) ? A7XX_RP_MODE_FORCE_SYSMEM : A7XX_RP_MODE_FORCE_GMEM;

            struct a7xx_render_encoder *enc = NULL;
            M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
            M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

            uint32_t ndw = m2a_cs_dwords(&ext_cs);
            uint64_t wfi = count_sysmem_pkt7_op(cs_dw, ndw, M2A_CP_WAIT_FOR_IDLE);
            uint64_t r2m = count_sysmem_pkt7_op(cs_dw, ndw, M2A_CP_REG_TO_MEM);
            if (prof == 0) {
                wfi_base = wfi;
                r2m_base = r2m;
            } else {
                wfi_prof = wfi;
                r2m_prof = r2m;
            }
            m2a_cmdbuf_release(cb);
        }
        M2A_ASSERT_EQ_U64(wfi_prof, wfi_base);
        M2A_ASSERT_EQ_U64(r2m_prof, r2m_base + 2ULL);
    }

    m2a_bo_release(rt_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_t6_sysmem_dontcare_ds_and_fbfetch_single_wfi_flush_trim(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 512u, .height = 512u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_desc td_ds = {
        .format = M2A_FMT_D32_FLOAT, .type = A7XX_TEX_TYPE_2D,
        .width = 512u, .height = 512u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt_l, ds_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&ds_l, &td_ds, &chip) == M2A_OK);
    struct m2a_bo *rt0_bo = NULL, *rt1_bo = NULL, *rt2_bo = NULL, *ds_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt1_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt2_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, ds_l.total_size, M2A_BO_GPU_READ_WRITE, false, &ds_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd, pd_fb;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = &chip;
    pd_fb = pd;
    pd_fb.fs.uses_fb_fetch = true;
    pd_fb.fs.fbfetch_mrt_mask = 0x1u;
    struct a7xx_graphics_pipeline pipe, pipe_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb, &pd_fb) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 512u, 512u};
    struct a7xx_viewport_scissor_cso vp;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);
    M2A_ASSERT(fst != NULL);

    uint32_t *w1 = (uint32_t *)calloc(16384u, sizeof(uint32_t));
    uint32_t *w2 = (uint32_t *)calloc(16384u, sizeof(uint32_t));
    uint32_t *w3 = (uint32_t *)calloc(16384u, sizeof(uint32_t));
    uint32_t *w4 = (uint32_t *)calloc(16384u, sizeof(uint32_t));
    M2A_ASSERT(w1 && w2 && w3 && w4);

    /* 1. D32_FLOAT DS with separate_ds_store_ops=true, depth=DONT_CARE, stencil=0 (STORE_STORE default)
     * and MRT1=DONT_CARE must NOT record M2A_FLUSH_CCU_DEPTH or MRT1 write hazard. */
    struct m2a_cs cs1 = {w1, w1, w1 + 16384u, NULL, NULL, NULL};
    struct m2a_render_pass rp1;
    memset(&rp1, 0, sizeof(rp1));
    rp1.width = 512u; rp1.height = 512u; rp1.color_count = 2u;
    rp1.colors[0].bo = rt0_bo; rp1.colors[0].layout = &rt_l;
    rp1.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp1.colors[0].load_op = A7XX_LOAD_LOAD; rp1.colors[0].store_op = A7XX_STORE_STORE;
    rp1.colors[1].bo = rt1_bo; rp1.colors[1].layout = &rt_l;
    rp1.colors[1].format = M2A_FMT_BGRA8_UNORM;
    rp1.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp1.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp1.has_ds = true;
    rp1.ds.bo = ds_bo; rp1.ds.layout = &ds_l; rp1.ds.format = M2A_FMT_D32_FLOAT;
    rp1.ds.separate_ds_store_ops = true;
    rp1.ds.depth_store_op = A7XX_STORE_DONT_CARE;
    rp1.ds.stencil_store_op = A7XX_STORE_STORE;
    rp1.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp1.tracked_read_hazards = true;
    rp1.chip = &chip;
    rp1.cs = &cs1;
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp1, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    M2A_ASSERT_EQ_U64(fst->hazard_write_union, (uint64_t)(M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE));
    M2A_ASSERT_EQ_U64(m2a_flush_consume_read(fst, ds_bo, M2A_INVAL_UCHE), 0ULL);
    M2A_ASSERT_EQ_U64(m2a_flush_consume_read(fst, rt1_bo, M2A_INVAL_UCHE), 0ULL);

    /* 2. Even if ds_bo WAS dirty in hazards, a subsequent color-only SYSMEM RP stays pipelined
     * (0 CCU_CLEAN_COLOR, 0 CCU_CLEAN_DEPTH, 0 WFI). */
    m2a_flush_record_write(fst, ds_bo, M2A_FLUSH_CCU_DEPTH | M2A_INVAL_UCHE);
    struct m2a_cs cs2 = {w2, w2, w2 + 16384u, NULL, NULL, NULL};
    struct m2a_render_pass rp2;
    memset(&rp2, 0, sizeof(rp2));
    rp2.width = 512u; rp2.height = 512u; rp2.color_count = 1u;
    rp2.colors[0].bo = rt2_bo; rp2.colors[0].layout = &rt_l;
    rp2.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp2.colors[0].load_op = A7XX_LOAD_LOAD; rp2.colors[0].store_op = A7XX_STORE_STORE;
    rp2.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp2.tracked_read_hazards = true;
    rp2.chip = &chip;
    rp2.cs = &cs2;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp2, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(w2, dw2, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(w2, dw2, M2A_VGT_CCU_CLEAN_DEPTH), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w2, dw2, M2A_CP_WAIT_FOR_IDLE), 0ULL);

    /* 3. SYSMEM pass with uses_fb_fetch=true uses single WFI and 0 WAIT_MEM_WRITES at begin
     * (no double-WFI on pure CCU_CLEAN -> UCHE_INVAL). */
    struct m2a_cs cs3 = {w3, w3, w3 + 16384u, NULL, NULL, NULL};
    struct m2a_render_pass rp3 = rp2;
    rp3.colors[0].bo = rt1_bo;
    rp3.uses_fb_fetch = true;
    rp3.cs = &cs3;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp3, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw3 = m2a_cs_dwords(&cs3);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w3, dw3, M2A_CP_WAIT_MEM_WRITES), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w3, dw3, M2A_CP_WAIT_FOR_IDLE), 1ULL);

    /* 4. Subsequent pass reading already-cleaned rt0_bo triggers 0 CCU_CLEAN / UCHE_INVAL / WFI. */
    struct m2a_cs cs4 = {w4, w4, w4 + 16384u, NULL, NULL, NULL};
    struct m2a_render_pass rp4 = rp2;
    rp4.colors[0].bo = rt2_bo;
    rp4.cs = &cs4;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp4, &enc) == M2A_OK);
    a7xx_render_note_read_bo(enc, rt0_bo);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    uint32_t dw4 = m2a_cs_dwords(&cs4);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(w4, dw4, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(w4, dw4, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w4, dw4, M2A_CP_WAIT_FOR_IDLE), 0ULL);

    free(w1); free(w2); free(w3); free(w4);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(ds_bo);
    m2a_bo_release(rt2_bo);
    m2a_bo_release(rt1_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static uint32_t count_gm_rb_blit_op(const uint32_t *words, uint32_t dw, uint32_t blit_op) {
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < dw; ) {
        uint32_t hdr = words[i];
        if ((hdr & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t base = (hdr >> 8) & 0x3ffffu;
            uint32_t cnt4 = hdr & 0x7fu;
            if (M2A_REG_A7XX_RB_BLIT_INFO >= base &&
                M2A_REG_A7XX_RB_BLIT_INFO < base + cnt4 &&
                (i + 1u + (M2A_REG_A7XX_RB_BLIT_INFO - base)) < dw) {
                if ((words[i + 1u + (M2A_REG_A7XX_RB_BLIT_INFO - base)] & 3u) == blit_op) {
                    cnt++;
                }
            }
            i += 1u + cnt4;
        } else if ((hdr & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            i += 1u + (hdr & 0x3fffu);
        } else {
            i++;
        }
    }
    return cnt;
}

static void test_b30_gmem_elide_color0_load(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_chip_info chip = make_a750_chip();
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_BGRA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 1024u;
    td.height = 1024u;
    td.mip_levels = 1u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR;
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    struct m2a_bo *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline pipe;
    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = &chip;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_rasterizer_desc rdesc = {
        .cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f,
    };
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rdesc) == M2A_OK);

    struct a7xx_blend_cso blend;
    struct a7xx_blend_desc bdesc = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bdesc.attachments[0].write_mask = 0xfu;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bdesc) == M2A_OK);

    struct a7xx_depth_stencil_cso ds;
    struct a7xx_depth_stencil_desc dsdesc = {.depth_compare_op = A7XX_CMP_ALWAYS};
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsdesc) == M2A_OK);

    struct a7xx_vertex_input_cso vi;
    struct a7xx_vertex_input_desc vdesc;
    memset(&vdesc, 0, sizeof(vdesc));
    vdesc.binding_count = 1u; vdesc.bindings[0].stride = 32u;
    vdesc.attrib_count = 1u; vdesc.attribs[0].location = 0u; vdesc.attribs[0].format = M2A_FMT_RGBA32_FLOAT;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vdesc) == M2A_OK);

    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_viewport_scissor_desc vpdesc;
    memset(&vpdesc, 0, sizeof(vpdesc));
    vpdesc.viewport_count = 1u;
    vpdesc.viewports[0].width = 1024.0f; vpdesc.viewports[0].height = 1024.0f;
    vpdesc.viewports[0].max_depth = 1.0f;
    vpdesc.scissors[0].width = 1024u; vpdesc.scissors[0].height = 1024u;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpdesc) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    uint32_t *words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(words != NULL);
    struct m2a_cs cs = {words, words, words + 32768u, NULL, NULL, NULL};

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 1024u; rp.height = 1024u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.chip = &chip;
    rp.cs = &cs;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_elide_color0_load(enc);
    a7xx_render_draw(enc, 6u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.used_gmem && st.final_nbins > 1u);

    uint32_t dw = m2a_cs_dwords(&cs);
    M2A_ASSERT_EQ_U64(count_gm_rb_blit_op(words, dw, 3u), 0ULL);
    M2A_ASSERT_EQ_U64(count_gm_rb_blit_op(words, dw, 0u), st.final_nbins);

    free(words);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_bo_release(rt_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_b33_gmem_partial_tile_elide_color0_load(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_chip_info chip = make_a750_chip();
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_BGRA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 1024u;
    td.height = 1024u;
    td.mip_levels = 1u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR;
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    struct m2a_bo *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline pipe;
    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = &chip;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_rasterizer_desc rdesc = {
        .cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f,
    };
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rdesc) == M2A_OK);

    struct a7xx_blend_cso blend;
    struct a7xx_blend_desc bdesc = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bdesc.attachments[0].write_mask = 0xfu;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bdesc) == M2A_OK);

    struct a7xx_depth_stencil_cso ds;
    struct a7xx_depth_stencil_desc dsdesc = {.depth_compare_op = A7XX_CMP_ALWAYS};
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsdesc) == M2A_OK);

    struct a7xx_vertex_input_cso vi;
    struct a7xx_vertex_input_desc vdesc;
    memset(&vdesc, 0, sizeof(vdesc));
    vdesc.binding_count = 1u; vdesc.bindings[0].stride = 32u;
    vdesc.attrib_count = 1u; vdesc.attribs[0].location = 0u; vdesc.attribs[0].format = M2A_FMT_RGBA32_FLOAT;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vdesc) == M2A_OK);

    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_viewport_scissor_desc vpdesc;
    memset(&vpdesc, 0, sizeof(vpdesc));
    vpdesc.viewport_count = 1u;
    vpdesc.viewports[0].width = 1024.0f; vpdesc.viewports[0].height = 1024.0f;
    vpdesc.viewports[0].max_depth = 1.0f;
    vpdesc.scissors[0].width = 1024u; vpdesc.scissors[0].height = 1024u;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpdesc) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    uint32_t *words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(words != NULL);
    struct m2a_cs cs = {words, words, words + 32768u, NULL, NULL, NULL};

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 1024u; rp.height = 1024u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.chip = &chip;
    rp.cs = &cs;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    uint32_t bin_w = enc->gmem.bin_w;
    uint32_t bin_h = enc->gmem.bin_h;
    uint32_t nbins_x = enc->gmem.nbins_x;
    uint32_t nbins_y = enc->gmem.nbins_y;
    uint32_t covered = 0u;
    if (nbins_y >= 2u) {
        a7xx_render_add_color0_cover_rect(enc, 0u, 0u, 1024u, bin_h);
        covered = nbins_x;
    } else {
        a7xx_render_add_color0_cover_rect(enc, 0u, 0u, bin_w, 1024u);
        covered = nbins_y;
    }
    a7xx_render_draw(enc, 6u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.used_gmem && st.final_nbins > 1u);
    M2A_ASSERT(covered > 0u && covered < st.final_nbins);

    uint32_t dw = m2a_cs_dwords(&cs);
    M2A_ASSERT_EQ_U64(count_gm_rb_blit_op(words, dw, 3u), st.final_nbins - covered);
    M2A_ASSERT_EQ_U64(count_gm_rb_blit_op(words, dw, 0u), st.final_nbins);

    free(words);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_bo_release(rt_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_b35_multi_rect_cover_and_clear_elision(void) {
    /* 1. Exact 2D grid coverage verification */
    const uint32_t full2x2[4][4] = {
        {0u, 0u, 50u, 50u},
        {50u, 0u, 100u, 50u},
        {0u, 50u, 50u, 100u},
        {50u, 50u, 100u, 100u},
    };
    M2A_ASSERT(a7xx_rects_cover_target(full2x2, 4u, 100u, 100u));

    const uint32_t gap2x2[4][4] = {
        {0u, 0u, 49u, 50u},
        {50u, 0u, 100u, 50u},
        {0u, 50u, 50u, 100u},
        {50u, 50u, 100u, 100u},
    };
    M2A_ASSERT(!a7xx_rects_cover_target(gap2x2, 4u, 100u, 100u));

    /* 2. AUTO + LOAD_CLEAR pass demoting to SYSMEM elides 3D clear once cover rects fill target */
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 128u, .height = 192u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    struct m2a_bo *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 128.0f, 192.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 128u, 192u};
    struct a7xx_viewport_scissor_cso vp;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    uint32_t *w1 = (uint32_t *)calloc(16384u, sizeof(uint32_t));
    M2A_ASSERT(w1 != NULL);
    struct m2a_cs cs1 = {w1, w1, w1 + 16384u, NULL, NULL, NULL};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 128u; rp.height = 192u; rp.color_count = 2u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[1].memoryless = true;
    rp.colors[1].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[1].load_op = A7XX_LOAD_DONT_CARE;
    rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp.mode_pref = A7XX_RP_MODE_AUTO;
    rp.chip = &chip;
    rp.cs = &cs1;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_add_color0_cover_rect(enc, 0u, 0u, 64u, 192u);
    M2A_ASSERT(!enc->elide_color0_load);
    a7xx_render_add_color0_cover_rect(enc, 64u, 0u, 128u, 192u);
    M2A_ASSERT(enc->elide_color0_load);
    a7xx_render_draw(enc, 6u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st;
    memset(&st, 0, sizeof(st));
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.demoted_sysmem);
    M2A_ASSERT(!st.used_clear3d);

    free(w1);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_b38_prof_gmx_and_no_td(void) {
    char rp_out[160], g24_out[160], split_out[192];
    /* Drain any prior global prof samples before testing */
    (void)m2a_prof_ts_global_snapshot_and_format_ex(rp_out, sizeof(rp_out),
                                                    g24_out, sizeof(g24_out),
                                                    split_out, sizeof(split_out));

    struct m2a_prof_cb_result res;
    memset(&res, 0, sizeof(res));
    res.has_cb_ts = true;
    res.gpu_hw_us = 2500ULL;
    res.sampled_rps = true;
    res.rp_count = 3u;

    /* RP0: 24-bin G24 pass (should NOT appear in gmx=) */
    res.rps[0].width = 1800u;
    res.rps[0].height = 2880u;
    res.rps[0].use_gmem = 1u;
    res.rps[0].nbins = 24u;
    res.rps[0].draw_count = 40u;
    res.rps[0].start_tick = 1000ULL;
    res.rps[0].end_tick = 1000ULL + 19200ULL; /* 1000 us */

    /* RP1: non-G24 8-bin GMEM pass (should appear in gmx=) */
    res.rps[1].width = 1800u;
    res.rps[1].height = 2880u;
    res.rps[1].use_gmem = 1u;
    res.rps[1].nbins = 8u;
    res.rps[1].draw_count = 14u;
    res.rps[1].start_tick = 21000ULL;
    res.rps[1].end_tick = 21000ULL + 15360ULL; /* 800 us */

    /* RP2: SYSMEM pass */
    res.rps[2].width = 512u;
    res.rps[2].height = 512u;
    res.rps[2].use_gmem = 0u;
    res.rps[2].nbins = 0u;
    res.rps[2].draw_count = 5u;
    res.rps[2].start_tick = 40000ULL;
    res.rps[2].end_tick = 40000ULL + 5760ULL; /* 300 us */

    res.g24_valid = true;
    res.g24_is_last_rp = false;
    res.g24_draws = 40u;
    res.g24_sbins = 24u;
    res.g24_edge_wfis = 0u;
    res.g24_ticks[0] = 1000ULL;
    res.g24_ticks[1] = 1000ULL + 96ULL;    /* 5 us pre */
    res.g24_ticks[2] = 1000ULL + 1920ULL;  /* 95 us vsc */
    res.g24_ticks[3] = 1000ULL + 19200ULL; /* 900 us bin */
    res.g24_ticks[4] = 1000ULL + 19200ULL; /* 1000 us tot */
    res.g24_ticks[5] = 3000ULL;
    res.g24_ticks[6] = 3000ULL + 192ULL;   /* 10 us load */
    res.g24_ticks[7] = 3000ULL + 1920ULL;  /* 90 us draw */
    res.g24_ticks[8] = 3000ULL + 2304ULL;  /* 20 us store */

    m2a_prof_ts_global_record(&res);
    M2A_ASSERT(m2a_prof_ts_global_snapshot_and_format_ex(rp_out, sizeof(rp_out),
                                                         g24_out, sizeof(g24_out),
                                                         split_out, sizeof(split_out)));
    M2A_ASSERT(strstr(split_out, "gmx=1800x2880G8/14:800") != NULL);
    M2A_ASSERT(strstr(split_out, "smx=512x512/5:300") != NULL);
    M2A_ASSERT(strstr(g24_out, "M2A_G24_TS ") != NULL);
    M2A_ASSERT(strstr(g24_out, "td=") == NULL);
}

static void test_b39_gmem_surgical_overlap_and_gid10_disable(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc rt_td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 512u, .height = 512u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &rt_td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 2u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.mrt_formats[1] = M2A_FMT_BGRA8_UNORM;
    pd.chip = &chip;

    struct a7xx_graphics_pipeline pipe_w0, pipe_w1, pipe_fb0;
    pd.fs.mrt_regid[0] = 0u;
    pd.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd.fs.uses_fb_fetch = false;
    pd.fs.fbfetch_mrt_mask = 0x0u;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w0, &pd) == M2A_OK);

    pd.fs.mrt_regid[0] = M2A_A7XX_REG_INVALID;
    pd.fs.mrt_regid[1] = 0u;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w1, &pd) == M2A_OK);

    pd.fs.mrt_regid[0] = 0u;
    pd.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd.fs.uses_fb_fetch = true;
    pd.fs.fbfetch_mrt_mask = 0x1u;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb0, &pd) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0].width = 512.0f; vpd.viewports[0].height = 512.0f; vpd.viewports[0].max_depth = 1.0f;
    vpd.scissors[0].width = 512u; vpd.scissors[0].height = 512u;
    struct a7xx_viewport_scissor_cso vp;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 512u; rp.height = 512u; rp.color_count = 2u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_LOAD; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[1].memoryless = true;
    rp.colors[1].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp.uses_fb_fetch = true;
    rp.mode_pref = A7XX_RP_MODE_AUTO;
    rp.chip = &chip;

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);

    /* Draw 0: pre-fb_fetch keeps NO_FLUSH (nf_draws=1, !gid=10). */
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw0 = m2a_cs_dwords(&enc->draw_cs);
    const uint32_t *dcs = (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->draw_cs_bo) + enc->draw_cs_off);
    M2A_ASSERT(!draw_cs_has_ds_gid(dcs, dw0, 10u, NULL));
    M2A_ASSERT(!enc->gmem_gid10_enabled);

    /* Draw 1: fb_fetch read MRT0 -> disables gid=10, Group 0 FLUSH_PER_OVERLAP, gmem_pending_fb_read_mask == 0x1. */
    a7xx_render_bind_pipeline(enc, &pipe_fb0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw1 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(enc->gmem_pending_fb_read_mask, 0x1ULL);
    M2A_ASSERT(!enc->gmem_gid10_enabled);

    /* Draw 2: non-conflicting MRT1 write flips may_demote=false, emits 0 WFI,
     * preserves gmem_pending_fb_read_mask == 0x1, and runs NO_FLUSH! */
    a7xx_render_bind_pipeline(enc, &pipe_w1);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw2 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT(!enc->fbfetch_demote_possible);
    M2A_ASSERT_EQ_U64(enc->gmem_pending_fb_read_mask, 0x1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(dcs + dw1, dw2 - dw1, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT(!draw_cs_has_ds_gid(dcs + dw1, dw2 - dw1, 10u, NULL));

    /* Draw 3: conflicting WAR write to MRT0 -> 0 WFI, emits gid=10 DS_GMEM. */
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw3 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(dcs + dw2, dw3 - dw2, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    uint32_t ds_mask3 = 0u;
    M2A_ASSERT(draw_cs_has_ds_gid(dcs + dw2, dw3 - dw2, 10u, &ds_mask3));
    M2A_ASSERT_EQ_U64(ds_mask3, M2A_A7XX_DS_GMEM);
    M2A_ASSERT(enc->gmem_gid10_enabled);

    /* Draw 4: subsequent MRT0 write -> 0 WFI and keeps gid=10 active. */
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw4 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(dcs + dw3, dw4 - dw3, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT(enc->gmem_gid10_enabled);

    /* Draw 5: fb_fetch read MRT0 -> disables gid=10 (1u << 17), 0 RAW barriers! */
    a7xx_render_bind_pipeline(enc, &pipe_fb0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw5 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT(!enc->gmem_gid10_enabled);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(dcs + dw4, dw5 - dw4, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(dcs + dw4, dw5 - dw4, M2A_CP_WAIT_FOR_IDLE), 0ULL);

    struct a7xx_rp_end_stats st;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.used_gmem);
    M2A_ASSERT_EQ_U64(st.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st.fb_war_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st.gmem_nf_draws, 2ULL);
    M2A_ASSERT_EQ_U64(st.gmem_ov_draws, 2ULL);
    verify_cs_pkt7_parity(dcs, dw5);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_b42_gmem_to_sysmem_single_wfi_piggyback_uche_inval(void) {
    struct m2a_chip_info chip = make_a750_chip();
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *bo_a = NULL, *bo_b = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 128u, .height = 128u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout tl;
    M2A_ASSERT(a7xx_tex_layout_init(&tl, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, tl.total_size, M2A_BO_GPU_READ_WRITE, false, &bo_a) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, tl.total_size, M2A_BO_GPU_READ_WRITE, false, &bo_b) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0].width = 128.0f; vpd.viewports[0].height = 128.0f; vpd.viewports[0].max_depth = 1.0f;
    vpd.scissors[0].width = 128u; vpd.scissors[0].height = 128u;
    struct a7xx_viewport_scissor_cso vp;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    uint32_t *w1 = calloc(32768u, sizeof(uint32_t));
    uint32_t *w2 = calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(w1 != NULL && w2 != NULL);

    /* RP1: GMEM pass writes bo_a -> records deferred M2A_INVAL_UCHE hazard on bo_a. */
    struct m2a_cs cs1 = {w1, w1, w1 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp1;
    memset(&rp1, 0, sizeof(rp1));
    rp1.width = 128u; rp1.height = 128u; rp1.color_count = 1u;
    rp1.colors[0].bo = bo_a; rp1.colors[0].layout = &tl;
    rp1.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp1.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp1.colors[0].store_op = A7XX_STORE_STORE;
    rp1.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp1.tracked_read_hazards = true;
    rp1.chip = &chip;
    rp1.cs = &cs1;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp1, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st1;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st1) == M2A_OK);
    M2A_ASSERT(st1.used_gmem);
    uint32_t dw1 = m2a_cs_dwords(&cs1);

    /* RP2: SYSMEM pass reads bo_a via texture fetch while writing bo_b ->
     * piggybacks CACHE_INVALIDATE7 onto RP2's single GMEM->SYSMEM transition WFI (1 WFI total, not 2). */
    struct m2a_cs cs2 = {w2, w2, w2 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp2 = rp1;
    rp2.colors[0].bo = bo_b;
    rp2.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp2.cs = &cs2;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp2, &enc) == M2A_OK);
    a7xx_render_note_read_bo(enc, bo_a);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st2;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st2) == M2A_OK);
    M2A_ASSERT(!st2.used_gmem);
    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_event7(w2, dw2, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_sysmem_pkt7_op(w2, dw2, M2A_CP_WAIT_FOR_IDLE), 1ULL);

    struct m2a_bo *ex[2] = {NULL, NULL};
    const uint32_t *warr[2] = {w1, w2};
    const uint32_t dwarr[2] = {dw1, dw2};
    for (uint32_t i = 0u; i < 2u; i++) {
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dwarr[i] * 4ULL,
                                M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &ex[i]) == M2A_OK);
        memcpy(m2a_bo_cpu_map(ex[i]), warr[i], (size_t)dwarr[i] * 4u);
        m2a_bo_sync_cache(ex[i], 0ULL, (uint64_t)dwarr[i] * 4ULL, M2A_CACHE_CLEAN);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, ex[i]) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, ex[i], dwarr[i]) == M2A_OK);
        m2a_bo_release(ex[i]);
    }
    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    free(w1); free(w2);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(bo_b);
    m2a_bo_release(bo_a);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_b44_prof_g8_and_cb_breakdown_format(void) {
    struct m2a_prof_cb_result res;
    memset(&res, 0, sizeof(res));
    res.has_cb_ts = true;
    res.sampled_rps = true;
    res.cb_start_tick = 10000ULL;
    res.cb_end_tick = 20000ULL + 192000ULL; /* ~10000 us */
    res.gpu_hw_us = 10092ULL;
    res.rp_count = 6u;
    res.rps[0] = (struct m2a_prof_rp_record){
        .width = 1800u, .height = 2880u, .nbins = 24u, .draw_count = 105u, .use_gmem = 1u,
        .start_tick = 10000ULL, .end_tick = 10000ULL + 80000ULL
    };
    res.rps[1] = (struct m2a_prof_rp_record){
        .width = 1800u, .height = 2880u, .nbins = 8u, .draw_count = 20u, .use_gmem = 1u,
        .start_tick = 90000ULL, .end_tick = 90000ULL + 20000ULL
    };
    res.rps[2] = (struct m2a_prof_rp_record){
        .width = 1800u, .height = 2880u, .nbins = 8u, .draw_count = 35u, .use_gmem = 1u,
        .start_tick = 110000ULL, .end_tick = 110000ULL + 25000ULL
    };
    res.rps[3] = (struct m2a_prof_rp_record){
        .width = 1800u, .height = 2880u, .nbins = 0u, .draw_count = 2u, .use_gmem = 0u,
        .start_tick = 135000ULL, .end_tick = 135000ULL + 12000ULL
    };
    res.rps[4] = (struct m2a_prof_rp_record){
        .width = 900u, .height = 1440u, .nbins = 0u, .draw_count = 4u, .use_gmem = 0u,
        .start_tick = 147000ULL, .end_tick = 147000ULL + 8000ULL
    };
    res.rps[5] = (struct m2a_prof_rp_record){
        .width = 1800u, .height = 2880u, .nbins = 24u, .draw_count = 16u, .use_gmem = 1u,
        .start_tick = 155000ULL, .end_tick = 155000ULL + 15000ULL
    };
    res.g8_valid = true;
    res.g8_draws = 35u;
    res.g8_sbins = 8u;
    res.g8_edge_wfis = 0u;
    res.g8_ticks[0] = 1000ULL;
    res.g8_ticks[1] = 1100ULL;
    res.g8_ticks[2] = 2000ULL;
    res.g8_ticks[3] = 26000ULL;
    res.g8_ticks[4] = 26200ULL;
    res.g8_ticks[5] = 3000ULL;
    res.g8_ticks[6] = 3400ULL;
    res.g8_ticks[7] = 5400ULL;
    res.g8_ticks[8] = 6000ULL;

    char rp[128], g24[128], g8[128], split[128], cbg24[128], cbg8[128];
    m2a_prof_ts_global_record(&res);
    M2A_ASSERT(m2a_prof_ts_global_snapshot_and_format_v2(
        rp, sizeof(rp), g24, sizeof(g24), g8, sizeof(g8),
        split, sizeof(split), cbg24, sizeof(cbg24), cbg8, sizeof(cbg8)));
    M2A_ASSERT(strncmp(g8, "M2A_G8_TS n=1 ", 14u) == 0);
    M2A_ASSERT(strlen(split) <= M2A_PROF_TS_LINE_MAX);
    M2A_ASSERT(strstr(split, "g24=[") == NULL);
    M2A_ASSERT(strncmp(cbg24, "M2A_CB_G24 cb=10092 g24=[105:", 29u) == 0);
    M2A_ASSERT(strstr(cbg24, "sm=[2:") != NULL);
    M2A_ASSERT(strlen(cbg24) <= M2A_PROF_TS_LINE_MAX);
    M2A_ASSERT(strncmp(cbg8, "M2A_CB_G8 cb=10092 g8=[20:", 26u) == 0);
    M2A_ASSERT(strlen(cbg8) <= M2A_PROF_TS_LINE_MAX);
}

static void test_b45_prof_rp_meta_and_v3_format(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            false, &ib_bo) == M2A_OK);
    uint32_t *dw = (uint32_t *)m2a_bo_cpu_map(ib_bo);
    M2A_ASSERT(dw != NULL);
    dw[0] = m2a_pm4_pkt7_hdr(M2A_CP_NOP, 0u);
    m2a_bo_sync_cache(ib_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_prof_enable(cb, true) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_prof_ensure_started(cb) != 0ULL);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, ib_bo) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, ib_bo, 1u) == M2A_OK);

    M2A_ASSERT(m2a_cmdbuf_prof_rp_begin(cb, 1800u, 2880u, 0u) != 0ULL);
    struct m2a_prof_rp_meta m0;
    memset(&m0, 0, sizeof(m0));
    m0.fb_draws = 4u;
    m0.rt_flags = 0x1u | 0x2u | 0x4u | 0x8u; /* ios + tiled + ubwc + LOAD */
    m0.top_draws = 9u;
    m0.top_code_kb = 17u;
    m0.top_kpx_d10 = 52u; /* 5.2M */
    snprintf(m0.top_fn, sizeof(m0.top_fn), "%s", "glass_backgr");
    m2a_cmdbuf_prof_rp_set_meta(cb, &m0);
    M2A_ASSERT(m2a_cmdbuf_prof_rp_end(cb, true, 8u, 10u, 0u) != 0ULL);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_prof_cb_result prof;
    M2A_ASSERT(m2a_cmdbuf_prof_get_result(cb, &prof));
    M2A_ASSERT_EQ_U64(prof.rp_count, 1ULL);
    M2A_ASSERT_EQ_U64(prof.rps[0].meta.fb_draws, 4ULL);
    M2A_ASSERT_EQ_U64(prof.rps[0].meta.top_code_kb, 17ULL);
    M2A_ASSERT(strcmp(prof.rps[0].meta.top_fn, "glass_backgr") == 0);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);

    struct m2a_prof_cb_result res;
    memset(&res, 0, sizeof(res));
    res.has_cb_ts = true;
    res.sampled_rps = true;
    res.cb_start_tick = 10000ULL;
    res.cb_end_tick = 210000ULL;
    res.gpu_hw_us = 10416ULL;
    res.rp_count = 3u;
    res.rps[0] = (struct m2a_prof_rp_record){
        .width = 1800u, .height = 2880u, .nbins = 24u, .draw_count = 19u, .use_gmem = 1u,
        .start_tick = 10000ULL, .end_tick = 58000ULL,
        .meta = { .fb_draws = 5u, .rt_flags = 0x16u, .top_draws = 12u, .top_code_kb = 17u,
                  .top_kpx_d10 = 620u, .top_fn = "glass_backgr" }
    };
    res.rps[1] = (struct m2a_prof_rp_record){
        .width = 1800u, .height = 2880u, .nbins = 8u, .draw_count = 9u, .use_gmem = 1u,
        .start_tick = 60000ULL, .end_tick = 109000ULL,
        .meta = { .fb_draws = 4u, .rt_flags = 0x09u, .top_draws = 3u, .top_code_kb = 17u,
                  .top_kpx_d10 = 52u, .top_fn = "glass_sdf_cr" }
    };
    res.rps[2] = (struct m2a_prof_rp_record){
        .width = 1800u, .height = 2880u, .nbins = 8u, .draw_count = 17u, .use_gmem = 1u,
        .start_tick = 110000ULL, .end_tick = 122000ULL,
        .meta = { .fb_draws = 2u, .rt_flags = 0x01u, .top_draws = 11u, .top_code_kb = 1u,
                  .top_kpx_d10 = 570u, .top_fn = "TimgA3Xhfn_I" }
    };

    char rp[128], g24[128], g8[128], split[128], cbg24[128], cbg8[128], g24m[128], g8m[128];
    m2a_prof_ts_global_record(&res);
    M2A_ASSERT(m2a_prof_ts_global_snapshot_and_format_v3(
        rp, sizeof(rp), g24, sizeof(g24), g8, sizeof(g8),
        split, sizeof(split), cbg24, sizeof(cbg24), cbg8, sizeof(cbg8),
        g24m, sizeof(g24m), g8m, sizeof(g8m)));
    M2A_ASSERT(strncmp(cbg24, "M2A_CB_G24 cb=10416 g24=[19/5:", 30u) == 0);
    M2A_ASSERT(strstr(cbg24, ":glass_") != NULL);
    M2A_ASSERT(strlen(cbg24) <= M2A_PROF_TS_LINE_MAX);
    M2A_ASSERT(strncmp(cbg8, "M2A_CB_G8 cb=10416 g8=[9/4:", 27u) == 0);
    M2A_ASSERT(strstr(cbg8, ":glass_") != NULL);
    M2A_ASSERT(strlen(cbg8) <= M2A_PROF_TS_LINE_MAX);
    M2A_ASSERT(strncmp(g24m, "M2A_G24_MAX d=19/5 us=2500 ", 27u) == 0);
    M2A_ASSERT(strstr(g24m, "rt=0:1:1 l=2 top=glass_backgr:12/17K:62.0M") != NULL);
    M2A_ASSERT(strlen(g24m) <= M2A_PROF_TS_LINE_MAX);
    M2A_ASSERT(strncmp(g8m, "M2A_G8_MAX d=9/4 us=2552 ", 25u) == 0);
    M2A_ASSERT(strstr(g8m, "rt=1:0:0 l=1 top=glass_sdf_cr:3/17K:5.2M") != NULL);
    M2A_ASSERT(strlen(g8m) <= M2A_PROF_TS_LINE_MAX);
}

static void test_b46_bb_ubwc_shadow_layout_and_blits(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct a7xx_tex_desc lin_desc = {
        .format = M2A_FMT_BGRA8_UNORM,
        .type = A7XX_TEX_TYPE_2D,
        .width = 1800u,
        .height = 2880u,
        .depth = 1u,
        .mip_levels = 1u,
        .array_layers = 1u,
        .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
        .explicit_pitch = 7296u,
    };
    struct a7xx_tex_layout lin_layout;
    M2A_ASSERT(a7xx_tex_layout_init(&lin_layout, &lin_desc, chip) == M2A_OK);
    M2A_ASSERT(lin_layout.tile_mode == A7XX_TILE_LINEAR);
    M2A_ASSERT(!lin_layout.ubwc_enabled);

    struct a7xx_tex_desc sh_desc = {
        .format = M2A_FMT_BGRA8_UNORM,
        .type = A7XX_TEX_TYPE_2D,
        .width = 1800u,
        .height = 2880u,
        .depth = 1u,
        .mip_levels = 1u,
        .array_layers = 1u,
        .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout sh_layout;
    M2A_ASSERT(a7xx_tex_layout_init(&sh_layout, &sh_desc, chip) == M2A_OK);
    M2A_ASSERT(sh_layout.tile_mode == A7XX_TILE_3);
    M2A_ASSERT(sh_layout.ubwc_enabled);
    M2A_ASSERT(!sh_layout.is_mutable);

    struct m2a_bo *lin_bo = NULL;
    struct m2a_bo *sh_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, lin_layout.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_EXPLICIT_SYNC,
                            false, &lin_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, sh_layout.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_EXPLICIT_SYNC,
                            false, &sh_bo) == M2A_OK);

    uint32_t c_unorm[16], c_srgb[16];
    struct a7xx_tex_view_desc view = {
        .layout = &sh_layout,
        .base_iova = sh_bo->iova,
        .mip_count = 1u,
        .layer_count = 1u,
        .format_override = M2A_FMT_BGRA8_UNORM,
    };
    M2A_ASSERT(a7xx_pack_tex_const64(c_unorm, &view) == M2A_OK);
    M2A_ASSERT((c_unorm[0] & (1u << 2)) == 0u);
    M2A_ASSERT((c_unorm[3] & (1u << 28)) != 0u);
    view.format_override = M2A_FMT_BGRA8_SRGB;
    M2A_ASSERT(a7xx_pack_tex_const64(c_srgb, &view) == M2A_OK);
    M2A_ASSERT((c_srgb[0] & (1u << 2)) != 0u);
    M2A_ASSERT((c_srgb[3] & (1u << 28)) != 0u);

    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    struct m2a_blit_op sync_in = {
        .kind = A7XX_BLIT_COPY_TEX,
        .chip = chip,
        .src_bo = lin_bo,
        .src_layout = &lin_layout,
        .src_format = M2A_FMT_BGRA8_UNORM,
        .src_pitch = lin_layout.pitch0,
        .dst_bo = sh_bo,
        .dst_layout = &sh_layout,
        .dst_format = M2A_FMT_BGRA8_UNORM,
        .dst_pitch = sh_layout.pitch0,
        .width = 1800u,
        .height = 2880u,
        .flush_after = false,
    };
    a7xx_hw_emit_blit(cb, &sync_in);

    struct m2a_blit_op res_out = {
        .kind = A7XX_BLIT_COPY_TEX,
        .chip = chip,
        .src_bo = sh_bo,
        .src_layout = &sh_layout,
        .src_format = M2A_FMT_BGRA8_UNORM,
        .src_pitch = sh_layout.pitch0,
        .dst_bo = lin_bo,
        .dst_layout = &lin_layout,
        .dst_format = M2A_FMT_BGRA8_UNORM,
        .dst_pitch = lin_layout.pitch0,
        .width = 1800u,
        .height = 2880u,
        .flush_after = false,
    };
    a7xx_hw_emit_blit(cb, &res_out);
    a7xx_cb_ensure_end_flush(cb);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);

    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);
    m2a_bo_release(sh_bo);
    m2a_bo_release(lin_bo);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_b47_bb_ubwc_shadow_dirty_rect_blit(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 39u, .host_page_size = 4096u, .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, NULL, &dev) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    M2A_ASSERT(chip != NULL);

    struct a7xx_tex_desc lin_desc = {
        .format = M2A_FMT_BGRA8_UNORM,
        .type = A7XX_TEX_TYPE_2D,
        .width = 1800u,
        .height = 2880u,
        .depth = 1u,
        .mip_levels = 1u,
        .array_layers = 1u,
        .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    struct a7xx_tex_layout lin_layout;
    M2A_ASSERT(a7xx_tex_layout_init(&lin_layout, &lin_desc, chip) == M2A_OK);

    struct a7xx_tex_desc sh_desc = {
        .format = M2A_FMT_BGRA8_UNORM,
        .type = A7XX_TEX_TYPE_2D,
        .width = 1800u,
        .height = 2880u,
        .depth = 1u,
        .mip_levels = 1u,
        .array_layers = 1u,
        .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout sh_layout;
    M2A_ASSERT(a7xx_tex_layout_init(&sh_layout, &sh_desc, chip) == M2A_OK);
    M2A_ASSERT(sh_layout.tile_mode == A7XX_TILE_3 && sh_layout.ubwc_enabled);

    struct m2a_bo *lin_bo = NULL;
    struct m2a_bo *sh_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, lin_layout.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_EXPLICIT_SYNC,
                            false, &lin_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, sh_layout.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_EXPLICIT_SYNC,
                            false, &sh_bo) == M2A_OK);

    struct m2a_blit_op partial = {
        .kind = A7XX_BLIT_COPY_TEX,
        .chip = chip,
        .src_bo = sh_bo,
        .src_layout = &sh_layout,
        .src_format = M2A_FMT_BGRA8_UNORM,
        .src_pitch = sh_layout.pitch0,
        .src_x = 1024u,
        .src_y = 64u,
        .dst_bo = lin_bo,
        .dst_layout = &lin_layout,
        .dst_format = M2A_FMT_BGRA8_UNORM,
        .dst_pitch = lin_layout.pitch0,
        .dst_x = 1024u,
        .dst_y = 64u,
        .width = 768u,
        .height = 1152u,
        .flush_after = false,
    };

    uint32_t words[256];
    struct m2a_cs cs = {words, words, words + 256, NULL, NULL, NULL};
    struct m2a_flush_state fst;
    m2a_flush_state_init(&fst, NULL);
    M2A_ASSERT(a7xx_blit_emit_cs(&cs, &fst, &partial) == M2A_OK);
    uint32_t dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(cs_contains_pkt4(words, dw, M2A_REG_A7XX_GRAS_2D_DST_TL));
    M2A_ASSERT(cs_contains_pkt4(words, dw, M2A_REG_A7XX_GRAS_2D_SRC_TL_X));
    uint32_t blit_op = 0u;
    M2A_ASSERT(cs_contains_pkt7_op(words, dw, M2A_CP_BLIT, &blit_op));
    M2A_ASSERT(blit_op == 3u);

    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    a7xx_hw_emit_blit(cb, &partial);
    a7xx_cb_ensure_end_flush(cb);
    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);

    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);
    m2a_bo_release(sh_bo);
    m2a_bo_release(lin_bo);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_tiled_mip_linear_fallback_bgra_swap(void) {
    struct m2a_chip_info chip;
    memset(&chip, 0, sizeof(chip));
    chip.gen = M2A_GEN_8XX;
    chip.gpu_id = 840u;

    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.type = A7XX_TEX_TYPE_2D;
    td.format = M2A_FMT_BGRA8_UNORM;
    td.width = 64u;
    td.height = 64u;
    td.depth = 1u;
    td.array_layers = 1u;
    td.mip_levels = 4u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_RENDER_TARGET;

    struct a7xx_tex_layout lay;
    M2A_ASSERT(a7xx_tex_layout_init(&lay, &td, &chip) == M2A_OK);
    M2A_ASSERT_EQ_U64(lay.tile_mode, (uint64_t)A7XX_TILE_3);
    M2A_ASSERT_EQ_U64(a7xx_tex_mip_tile_mode(&lay, 3u), (uint64_t)A7XX_TILE_LINEAR);

    struct a7xx_tex_view_desc tv;
    memset(&tv, 0, sizeof(tv));
    tv.layout = &lay;
    tv.base_iova = 0x80000000ULL;
    tv.base_mip = 3u;
    tv.mip_count = 1u;
    tv.layer_count = 1u;

    uint32_t tc[16];
    M2A_ASSERT(a7xx_pack_tex_const64(tc, &tv) == M2A_OK);
    /* Both mip-level TEX view and RB MRT for a TILE_3 texture must preserve WZYX (0) swap
     * even on small mip levels that fall back to TILE_LINEAR. */
    M2A_ASSERT_EQ_U64((tc[3] >> 8) & 0x3u, 0u);
    uint32_t mrt = a7xx_encode_rb_mrt_buf_info(&lay, M2A_FMT_BGRA8_UNORM, 3u);
    M2A_ASSERT_EQ_U64((mrt >> 8) & 0x3u, (uint64_t)A7XX_TILE_LINEAR);
    M2A_ASSERT_EQ_U64((mrt >> 13) & 0x3u, 0u);
}

void run_a7xx_sysmem_render_tests(void) {
    M2A_RUN_TEST(test_tex_layout_and_ubwc_downgrade);
    M2A_RUN_TEST(test_tex_const64_and_samp16_packing);
    M2A_RUN_TEST(test_cso_prebake_and_dirty_dedup);
    M2A_RUN_TEST(test_sysmem_render_pass_and_deferred_flush);
    M2A_RUN_TEST(test_a7xx_blit_packets);
    M2A_RUN_TEST(test_a7xx_blit_turnip_a750_parity);
    M2A_RUN_TEST(test_a7xx_fs_pixlod_bary_and_aliased_mrt);
    M2A_RUN_TEST(test_viewport_yflip_guardband_and_scissor_clamping);
    M2A_RUN_TEST(test_a7xx_vs_direct_driver_params_and_init_hw_consts);
    M2A_RUN_TEST(test_partially_aliased_mrt_and_bindless_ntex_zero);
    M2A_RUN_TEST(test_w17_late_z_persamp_and_write_mask_none);
    M2A_RUN_TEST(test_w19_gmem_pipeline_switch_emits_wfi_before_hlsq_inval);
    M2A_RUN_TEST(test_w29_scaled_bilinear_blit_and_explicit_pitch_layout);
    M2A_RUN_TEST(test_w30_tex_const9_ubwc_array_pitch);
    M2A_RUN_TEST(test_w41_tex_swizzle_vtx_formats_and_dual_src_blend);
    M2A_RUN_TEST(test_w42_storage_const_sparse_mrt_zero_attach_and_cs_image);
    M2A_RUN_TEST(test_w43_gmem_fb_fetch_bgra_swap_identity);
    M2A_RUN_TEST(test_w44_indexed_prim_restart_and_fb_barrier);
    M2A_RUN_TEST(test_p5e_back_to_back_sysmem_fast_path);
    M2A_RUN_TEST(test_p5h_unaligned_src_pitch_b2t_row_split);
    M2A_RUN_TEST(test_sysmem_pipelined_hazard_and_state_elision);
    M2A_RUN_TEST(test_p6g_color_blit_pipelined_read_hazard);
    M2A_RUN_TEST(test_r34_border_color_per_cb_and_bb_seq_note);
    M2A_RUN_TEST(test_r34_tiled_bgra_swap_mutableen_and_view_override);
    M2A_RUN_TEST(test_r34_compute_min_stage_buf_slots);
    M2A_RUN_TEST(test_r56_sysmem_overlap_and_clear3d_catchup);
    M2A_RUN_TEST(test_r63_fbfetch_demote_split_thresholds);
    M2A_RUN_TEST(test_r65_spec_gmem_overlap_nop_patching);
    M2A_RUN_TEST(test_a840_spec_gmem_overlap_nop_patching);
    M2A_RUN_TEST(test_r67_large_fbfetch_raw_barrier_cap);
    M2A_RUN_TEST(test_r67_pre_begin_hoisted_read_hazard_before_clear3d);
    M2A_RUN_TEST(test_r69_large_fbfetch_zero_war_and_2draw_cap);
    M2A_RUN_TEST(test_r70_sysmem_ccu_target_coherence_and_tile_single_wfi);
    M2A_RUN_TEST(test_r74_turnip_single_wfi_ccu_to_uche_flush);
    M2A_RUN_TEST(test_t1_aon_tick_math_and_rp_ts_summary);
    M2A_RUN_TEST(test_t1_non_wfi_prof_timestamp_pm4);
    M2A_RUN_TEST(test_t6_sysmem_dontcare_ds_and_fbfetch_single_wfi_flush_trim);
    M2A_RUN_TEST(test_b30_gmem_elide_color0_load);
    M2A_RUN_TEST(test_b33_gmem_partial_tile_elide_color0_load);
    M2A_RUN_TEST(test_b35_multi_rect_cover_and_clear_elision);
    M2A_RUN_TEST(test_b38_prof_gmx_and_no_td);
    M2A_RUN_TEST(test_b39_gmem_surgical_overlap_and_gid10_disable);
    M2A_RUN_TEST(test_b42_gmem_to_sysmem_single_wfi_piggyback_uche_inval);
    M2A_RUN_TEST(test_b44_prof_g8_and_cb_breakdown_format);
    M2A_RUN_TEST(test_b45_prof_rp_meta_and_v3_format);
    M2A_RUN_TEST(test_b46_bb_ubwc_shadow_layout_and_blits);
    M2A_RUN_TEST(test_b47_bb_ubwc_shadow_dirty_rect_blit);
    M2A_RUN_TEST(test_tiled_mip_linear_fallback_bgra_swap);
}
