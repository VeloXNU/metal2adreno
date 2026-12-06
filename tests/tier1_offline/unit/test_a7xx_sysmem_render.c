#include "m2a_test_harness.h"
#include "test_suites.h"

#include "hw/a7xx/a7xx_bindless.h"
#include "hw/a7xx/a7xx_blit.h"
#include "hw/a7xx/a7xx_pipeline.h"
#include "hw/a7xx/a7xx_render.h"
#include "hw/a7xx/a7xx_texture.h"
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
    struct m2a_cs cs = {cs_buf, cs_buf, cs_buf + 1024, NULL};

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
    struct m2a_cs inspect_cs = {cs_words, cs_words, cs_words + 2048, NULL};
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
    struct m2a_cs cs = {words, words, words + 256, NULL};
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
    struct m2a_cs init_cs = {init_words, init_words, init_words + 512, NULL};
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
    struct m2a_cs bc_cs = {bc_words, bc_words, bc_words + 32, NULL};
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
    struct m2a_cs rp_cs = {rp_words, rp_words, rp_words + 1024, NULL};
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
    struct m2a_cs cs = {cs_buf, cs_buf, cs_buf + 1024, NULL};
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

    /* Draw 2 keeps pipe1 -> does NOT re-emit group 0 and has no CP_WAIT_FOR_IDLE. */
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_after_draw2 = m2a_cs_dwords(&enc->draw_cs);

    const uint32_t *draw_words = enc->draw_cs.start;
    M2A_ASSERT(draw_words != NULL);
    M2A_ASSERT(enc->state_cs_bo != NULL);
    M2A_ASSERT(dw_after_draw1 > dw_after_draw0);
    M2A_ASSERT(dw_after_draw2 > dw_after_draw1);

    /* None of Draw 0/1/2 emit CP_WAIT_FOR_IDLE inside draw_cs when using CP_SET_DRAW_STATE. */
    M2A_ASSERT(!cs_contains_pkt7_op(draw_words, dw_after_draw2, M2A_CP_WAIT_FOR_IDLE, NULL));
    /* Draw 0 starts with CP_SET_DRAW_STATE containing Group 0 (pipeline) and Group 9 (consts+VFD). */
    M2A_ASSERT((draw_words[0] & 0xf07f0000u) == (M2A_PM4_TYPE7_HDR_TAG | (M2A_CP_SET_DRAW_STATE << 16)));
    M2A_ASSERT_EQ_U64((draw_words[1] >> 24) & 0x1fu, 0u);
    /* Draw 1 starts with CP_SET_DRAW_STATE containing Group 0 (pipe1 switch) and Group 7/9. */
    M2A_ASSERT((draw_words[dw_after_draw0] & 0xf07f0000u) == (M2A_PM4_TYPE7_HDR_TAG | (M2A_CP_SET_DRAW_STATE << 16)));
    M2A_ASSERT_EQ_U64((draw_words[dw_after_draw0 + 1u] >> 24) & 0x1fu, 0u);
    /* Draw 2 starts with CP_SET_DRAW_STATE containing only Group 9 (no Group 0 re-emission). */
    M2A_ASSERT((draw_words[dw_after_draw1] & 0xf07f0000u) == (M2A_PM4_TYPE7_HDR_TAG | (M2A_CP_SET_DRAW_STATE << 16)));
    M2A_ASSERT_EQ_U64((draw_words[dw_after_draw1 + 1u] >> 24) & 0x1fu, 9u);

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
    struct m2a_cs cs = {words, words, words + 256, NULL};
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
    struct m2a_cs cs_lin = {words, words, words + 256, NULL};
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
    struct m2a_cs cs_m4 = {words, words, words + 256, NULL};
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
    struct m2a_cs cs_row = {words, words, words + 256, NULL};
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

    struct m2a_cs comp_cs = {words, words, words + 256, NULL};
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
    struct m2a_cs cs = {words, words, words + 256, NULL};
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

    /* 4. Compute dispatch with M2A_BINDLESS_BUF_RAW_64B at slot M2A_STAGE_BUF_IMG_BASE_VS + 0 (128). */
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
    const uint32_t *gdesc = (const uint32_t *)m2a_bo_cpu_map(enc->fb_desc_bo);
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
    const uint32_t *sdesc = (const uint32_t *)m2a_bo_cpu_map(enc->fb_desc_bo);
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

    /* 3. Verify GMEM FB-fetch barrier ordering in Draw 1 (non-fb -> fb): WFI -> CACHE_INVALIDATE7, and no extra CACHE_INVALIDATE7 in Draw 2. */
    uint32_t wfi_pre = UINT32_MAX, inv_idx = UINT32_MAX;
    const uint32_t *d1 = w + dw0;
    uint32_t d1_len = dw1 - dw0;
    for (uint32_t i = 0u; i < d1_len; i++) {
        uint32_t pkt = d1[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            if (op == M2A_CP_WAIT_FOR_IDLE && inv_idx == UINT32_MAX && wfi_pre == UINT32_MAX) {
                wfi_pre = i;
            } else if (op == M2A_CP_EVENT_WRITE7 && i + 1u < d1_len &&
                       (d1[i + 1u] & 0xffu) == (uint32_t)M2A_VGT_CACHE_INVALIDATE7 &&
                       inv_idx == UINT32_MAX) {
                inv_idx = i;
            }
            i += n;
        }
    }
    M2A_ASSERT(wfi_pre != UINT32_MAX && inv_idx != UINT32_MAX);
    M2A_ASSERT(wfi_pre < inv_idx);

    const uint32_t *d2 = w + dw1;
    uint32_t d2_len = dw2 - dw1;
    uint32_t d2_inv = 0u;
    for (uint32_t i = 0u; i < d2_len; i++) {
        uint32_t pkt = d2[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            if (op == M2A_CP_EVENT_WRITE7 && i + 1u < d2_len &&
                (d2[i + 1u] & 0xffu) == (uint32_t)M2A_VGT_CACHE_INVALIDATE7) {
                d2_inv++;
            }
            i += n;
        }
    }
    M2A_ASSERT_EQ_U64(d2_inv, 0ULL);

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
}
