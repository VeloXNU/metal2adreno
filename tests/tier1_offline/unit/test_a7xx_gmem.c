#include "m2a_test_harness.h"
#include "test_suites.h"

#include "hw/a7xx/a7xx_bindless.h"
#include "hw/a7xx/a7xx_gmem.h"
#include "hw/a7xx/a7xx_render.h"
#include "m2a/m2a.h"
#include "m2a/m2a_compiler.h"
#include "m2a_a750_shaders.h"

#include <stdlib.h>
#include <string.h>

static struct m2a_chip_info make_gmem_test_chip(void) {
    struct m2a_chip_info chip;
    memset(&chip, 0, sizeof(chip));
    chip.chip_id = 0x43051401u;
    chip.gpu_id = 750u;
    chip.gen = M2A_GEN_7XX;
    chip.gmem_bytes = M2A_A750_GMEM_TOTAL_BYTES;
    chip.gmem_base = 0x0c000000ULL;
    chip.va_start = 0x10000000ULL;
    chip.va_size = 0x20000000ULL;
    chip.ubwc_version = 4u;
    chip.highest_bank_bit = 16u;
    chip.ubwc_swizzle = 6u;
    return chip;
}

static bool gmem_cs_has_pkt4(const uint32_t *words, uint32_t count, uint32_t reg) {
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
            i += (w & 0x3fffu);
        }
    }
    return false;
}

static uint32_t gmem_cs_count_pkt7_val(const uint32_t *words, uint32_t count,
                                       uint32_t opcode, uint32_t mask, uint32_t match_val) {
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (w & 0x7fu);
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

static uint32_t gmem_cs_count_vgt_blit(const uint32_t *words, uint32_t count, uint32_t blit_type) {
    uint32_t cur_type = 0xffffffffu;
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            for (uint32_t k = 0u; k < n && i + 1u + k < count; k++) {
                if (base + k == M2A_REG_A7XX_RB_BLIT_INFO) {
                    cur_type = words[i + 1u + k] & 0x3u;
                }
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == M2A_CP_EVENT_WRITE7 && n >= 1u && i + 1u < count) {
                uint32_t ev = words[i + 1u] & M2A_CP_EVENT_WRITE7_0_EVENT__MASK;
                if (ev == M2A_VGT_BLIT && cur_type == blit_type) {
                    hits++;
                }
            }
            i += n;
        }
    }
    return hits;
}

static void test_gmem_partitioner_bounds_and_alignments(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    struct a7xx_gmem_config cfg;

    /* 1. 1440x900 RGBA8: exceeds usable 3 MiB GMEM, splits into >= 2 aligned bins. */
    struct a7xx_gmem_attach_req r1440 = {.cpp = 4u, .samples = 1u};
    M2A_ASSERT(a7xx_gmem_partition(&chip, 1440u, 900u, 1u, 1u, &r1440, false, &cfg) == M2A_OK);
    M2A_ASSERT(cfg.possible);
    M2A_ASSERT(cfg.bin_w % cfg.tile_align_w == 0u);
    M2A_ASSERT(cfg.bin_h % cfg.tile_align_h == 0u);
    M2A_ASSERT(cfg.nbins >= 2u);
    M2A_ASSERT(cfg.attach_gmem_offsets[0] == 0u);
    M2A_ASSERT(cfg.attach_gmem_sizes[0] <= cfg.usable_gmem_bytes);
    M2A_ASSERT(cfg.gmem_used_bytes <= cfg.usable_gmem_bytes);
    M2A_ASSERT(cfg.usable_gmem_bytes <= M2A_A750_GMEM_TOTAL_BYTES);

    /* 2. 2880x1800 RGBA8: scale test triggers multi-bin HW binning within 3 MiB. */
    M2A_ASSERT(a7xx_gmem_partition(&chip, 2880u, 1800u, 1u, 1u, &r1440, false, &cfg) == M2A_OK);
    M2A_ASSERT(cfg.nbins >= 4u);
    M2A_ASSERT(cfg.hw_binning);
    M2A_ASSERT(cfg.used_pipes >= 1u && cfg.used_pipes <= M2A_A750_NUM_VSC_PIPES);
    M2A_ASSERT(cfg.gmem_used_bytes <= M2A_A750_GMEM_TOTAL_BYTES);

    /* 3. 512x512 4x MSAA RGBA8 (16 B/px) + 4x MSAA D24S8 (16 B/px). */
    struct a7xx_gmem_attach_req r_msaa[2] = {
        {.cpp = 16u, .samples = 4u, .is_depth_stencil = false},
        {.cpp = 16u, .samples = 4u, .is_depth_stencil = true},
    };
    M2A_ASSERT(a7xx_gmem_partition(&chip, 512u, 512u, 1u, 2u, r_msaa, false, &cfg) == M2A_OK);
    M2A_ASSERT((cfg.attach_gmem_offsets[0] & 4095u) == 0u);
    M2A_ASSERT((cfg.attach_gmem_offsets[1] & 4095u) == 0u);
    M2A_ASSERT(cfg.attach_gmem_offsets[0] + cfg.attach_gmem_sizes[0] <= cfg.attach_gmem_offsets[1]);
    M2A_ASSERT(cfg.attach_gmem_offsets[1] + cfg.attach_gmem_sizes[1] <= cfg.usable_gmem_bytes);
    M2A_ASSERT(cfg.gmem_used_bytes <= M2A_A750_GMEM_TOTAL_BYTES);

    /* 4. 1 B/px R8 attachment triggers tile_align_w doubling (96 -> 192, % 64 == 0). */
    struct a7xx_gmem_attach_req r_cpp1[2] = {
        {.cpp = 1u, .samples = 1u},
        {.cpp = 4u, .samples = 1u, .is_depth_stencil = true},
    };
    M2A_ASSERT(a7xx_gmem_partition(&chip, 384u, 256u, 1u, 2u, r_cpp1, false, &cfg) == M2A_OK);
    M2A_ASSERT(cfg.tile_align_w == 192u);
    M2A_ASSERT((cfg.tile_align_w % 64u) == 0u);
}

static void test_gmem_bv_br_markers_memoryless_dontcare(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);

    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *res_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout res_l;
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 384u, .height = 256u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&res_l, &td, m2a_device_chip_info(dev)) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, res_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &res_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.samples = 4u;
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
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.has_depth = true, .depth_test_enable = true, .depth_write_enable = true, .depth_compare_op = A7XX_CMP_LESS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 384.0f, 256.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 384u, 256u};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 64u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct a7xx_render_draw_cmd draw = {
        .pipeline = &pipe, .rast = &rast, .blend = &blend, .ds = &ds, .vp = &vp, .vi = &vi,
        .vb_count = 1u, .vbs = { {vb_bo, 0ULL, 4096u, 64u} },
        .vertex_or_index_count = 3u, .instance_count = 1u,
    };

    /* Memoryless 4x Color (NULL bo, resolve -> res_bo) + Memoryless 4x D24S8 (NULL bo, DontCare). */
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 384u;
    pass.height = 256u;
    pass.color_count = 1u;
    pass.colors[0].bo = NULL;
    pass.colors[0].memoryless = true;
    pass.colors[0].samples = 4u;
    pass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_DONT_CARE;
    pass.colors[0].resolve_bo = res_bo;
    pass.colors[0].resolve_layout = &res_l;
    pass.has_ds = true;
    pass.ds.bo = NULL;
    pass.ds.memoryless = true;
    pass.ds.samples = 4u;
    pass.ds.format = M2A_FMT_D24_UNORM_S8_UINT;
    pass.ds.depth_load_op = A7XX_LOAD_CLEAR;
    pass.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    pass.ds.store_op = A7XX_STORE_DONT_CARE;
    pass.draws = &draw;
    pass.draw_count = 1u;
    pass.force_hw_binning = true;
    pass.chip = m2a_device_chip_info(dev);

    /* 1) Inspect IB1 stream emitted with real device BOs via pass.cs */
    uint32_t *ib_words = (uint32_t *)malloc(32768u * sizeof(uint32_t));
    struct m2a_cs inspect_cs = {ib_words, ib_words, ib_words + 32768u, NULL};
    pass.cs = &inspect_cs;

    struct m2a_cmdbuf *cb_inspect = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_inspect) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb_inspect, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    M2A_ASSERT(enc->gmem.nbins >= 2u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 64u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    m2a_cmdbuf_release(cb_inspect);

    uint32_t dw = m2a_cs_dwords(&inspect_cs);
    M2A_ASSERT(gmem_cs_has_pkt4(ib_words, dw, M2A_REG_A7XX_RB_CCU_CNTL2));
    M2A_ASSERT(gmem_cs_has_pkt4(ib_words, dw, M2A_REG_A7XX_VPC_ATTR_BUF_BASE_GMEM));
    M2A_ASSERT(gmem_cs_has_pkt4(ib_words, dw, M2A_REG_A7XX_VSC_BIN_SIZE));
    M2A_ASSERT(gmem_cs_has_pkt4(ib_words, dw, M2A_REG_A7XX_RB_RAS_MSAA_CNTL));
    /* Gen7 Turnip model: BR | CONCURRENT_BIN_DISABLE everywhere, 0 BV/BOTH transitions, LRZ_FLUSH + DISABLE_ALL_GROUPS */
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_THREAD_CONTROL, 0x3u, M2A_CP_SET_THREAD_BV) == 0u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_THREAD_CONTROL, 0x3u, M2A_CP_SET_THREAD_BOTH) == 0u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_THREAD_CONTROL,
                                      0x3u | M2A_CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE,
                                      M2A_CP_SET_THREAD_BR | M2A_CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE) >= 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_EVENT_WRITE7,
                                      M2A_CP_EVENT_WRITE7_0_EVENT__MASK, M2A_VGT_LRZ_FLUSH) >= 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_DRAW_STATE,
                                      (1u << 18), (1u << 18)) >= 2u);
    /* Markers: VISIBILITY, RENDER_START|USES_GMEM, RESOLVE|USES_GMEM, RENDER_END */
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0x1fu, M2A_A7XX_RM_BIN_VISIBILITY) == 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0x1fu,
                                      M2A_A7XX_RM_BIN_RENDER_START | M2A_A7XX_RM_USES_GMEM) >= 2u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0x1fu,
                                      M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM) >= 2u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0x1fu, M2A_A7XX_RM_BIN_RENDER_END) >= 2u);
    /* Per-bin: 2 clears (color + depth), 0 loads, ONLY 1 store per bin (resolve_bo, NOT DontCare DS) */
    uint32_t nbins = gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0x1fu, M2A_A7XX_RM_BIN_RENDER_END);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SKIP_IB2_ENABLE_LOCAL, 0xffffffffu, 1u) == 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SKIP_IB2_ENABLE_GLOBAL, 0xffffffffu, 1u) == nbins);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_BIN_DATA5_OFFSET, 0u, 0u) == nbins);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_VISIBILITY_OVERRIDE, 0xffffffffu, 0u) == 1u + nbins);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0x1fu,
                                      M2A_A7XX_RM_BIN_END_OF_DRAWS | M2A_A7XX_RM_USES_GMEM) == nbins);
    M2A_ASSERT(gmem_cs_count_vgt_blit(ib_words, dw, 2u) == 2u * nbins); /* CLEAR */
    M2A_ASSERT(gmem_cs_count_vgt_blit(ib_words, dw, 3u) == 0u);          /* LOAD */
    M2A_ASSERT(gmem_cs_count_vgt_blit(ib_words, dw, 0u) == 1u * nbins);  /* STORE (resolve only) */
    free(ib_words);

    /* 2) Submit real CB through FakeA750Transport to verify BV/BR/IB2/VSC zero-fault execution */
    pass.cs = NULL;
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    m2a_a7xx_hw_ops()->emit_render_pass(cb, &pass);
    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(res_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_fbfetch_set5_and_ubwc4_msaa(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();

    /* UBWC 4.0 layout checks: MSAA 4x RGBA16F (cpp=32), MSAA 4x R8, and ShaderWrite downgrade. */
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
        .width = 128u, .height = 128u, .mip_levels = 1u, .array_layers = 1u, .samples = 4u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout l16f;
    M2A_ASSERT(a7xx_tex_layout_init(&l16f, &td, &chip) == M2A_OK);
    M2A_ASSERT(l16f.cpp == 32u);
    M2A_ASSERT(l16f.ubwc_enabled);
    M2A_ASSERT(l16f.ubwc_layer_size > 0ULL);

    td.usage_flags |= M2A_TEX_USAGE_SHADER_WRITE;
    struct a7xx_tex_layout l_downgraded;
    M2A_ASSERT(a7xx_tex_layout_init(&l_downgraded, &td, &chip) == M2A_OK);
    M2A_ASSERT(!l_downgraded.ubwc_enabled);
    M2A_ASSERT(l_downgraded.ubwc_layer_size == 0ULL);

    td.format = M2A_FMT_R8_UNORM;
    td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC;
    struct a7xx_tex_layout lr8;
    M2A_ASSERT(a7xx_tex_layout_init(&lr8, &td, &chip) == M2A_OK);
    M2A_ASSERT(lr8.cpp == 4u);
    /* FD750 (A750) sets has_8bpp_ubwc = false, so 8bpp R8_UNORM disables UBWC. */
    M2A_ASSERT(!lr8.ubwc_enabled);
    M2A_ASSERT(lr8.ubwc_layer_size == 0ULL);

    td.format = M2A_FMT_RGBA8_UNORM;
    td.samples = 1u;
    td.mip_levels = 5u;
    struct a7xx_tex_layout lrgba;
    M2A_ASSERT(a7xx_tex_layout_init(&lrgba, &td, &chip) == M2A_OK);
    M2A_ASSERT(lrgba.ubwc_enabled);
    M2A_ASSERT(!lrgba.tile_all);
    M2A_ASSERT(a7xx_tex_mip_tile_mode(&lrgba, 0u) == A7XX_TILE_3);
    M2A_ASSERT(a7xx_tex_mip_tile_mode(&lrgba, 4u) == A7XX_TILE_LINEAR);

    /* 1D and height < 4 textures (e.g. 256x1 gradient LUTs) must stay linear with UBWC disabled. */
    struct a7xx_tex_desc td_1d = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_1D,
        .width = 256u, .height = 1u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout l1d;
    M2A_ASSERT(a7xx_tex_layout_init(&l1d, &td_1d, &chip) == M2A_OK);
    M2A_ASSERT(l1d.tile_mode == A7XX_TILE_LINEAR);
    M2A_ASSERT(!l1d.ubwc_enabled);

    td_1d.type = A7XX_TEX_TYPE_2D;
    struct a7xx_tex_layout lh1;
    M2A_ASSERT(a7xx_tex_layout_init(&lh1, &td_1d, &chip) == M2A_OK);
    M2A_ASSERT(lh1.tile_mode == A7XX_TILE_LINEAR);
    M2A_ASSERT(!lh1.ubwc_enabled);

    struct a7xx_rasterizer_desc rd_cw = {
        .cull_mode = A7XX_CULL_BACK,
        .front_cw = true,
        .polygon_mode = A7XX_POLY_FILL,
        .line_width = 1.0f,
    };
    struct a7xx_rasterizer_cso rcso_cw;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rcso_cw, &rd_cw) == M2A_OK);
    M2A_ASSERT(rcso_cw.pm4_dwords >= 2u);
    M2A_ASSERT((rcso_cw.pm4_blob[1] & (1u << 2)) != 0u); /* GRAS_SU_CNTL.FRONT_CW */

    /* Verify Framebuffer Fetch pass binds Set 5 & runs cleanly on FakeA750Transport. */
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_uv_bin, sizeof(vs_pos_uv_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_fbfetch_bindless_bin, sizeof(fs_fbfetch_bindless_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_uv_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_fbfetch_bindless_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt_l;
    td.format = M2A_FMT_RGBA8_UNORM; td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_uv_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_fbfetch_bindless_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(dev);
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_vertex_input_cso vi;
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 128u; pass.height = 128u; pass.color_count = 1u;
    pass.colors[0].bo = rt_bo; pass.colors[0].layout = &rt_l;
    pass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR; pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.uses_fb_fetch = true;
    pass.chip = m2a_device_chip_info(dev);

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    M2A_ASSERT(enc->fb_desc_bo != NULL);
    M2A_ASSERT((enc->gfx.set_mask & (1u << 5)) != 0u);
    M2A_ASSERT(enc->gfx.set_iova[5] == enc->fb_desc_bo->iova);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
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

static bool gmem_find_pkt4_last(const uint32_t *words, uint32_t count,
                                uint32_t target_reg, uint32_t *out_val) {
    bool found = false;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (target_reg >= base && target_reg < base + n) {
                uint32_t idx = i + 1u + (target_reg - base);
                if (idx < count) {
                    if (out_val) {
                        *out_val = words[idx];
                    }
                    found = true;
                }
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            i += (w & 0x3fffu);
        }
    }
    return found;
}

static void test_gmem_multi_rp_multi_ib_vfd_vpc_reset(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    struct m2a_bo *rt0_bo = NULL, *rt1_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt0_l, rt1_l;
    struct a7xx_tex_desc td0 = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 706u, .height = 272u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_desc td1 = td0;
    td1.format = M2A_FMT_RG8_UNORM;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td0, chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&rt1_l, &td1, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt1_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt1_bo) == M2A_OK);
    m2a_bo_sync_cache(rt0_bo, 0ULL, rt0_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(rt1_bo, 0ULL, rt1_l.total_size, M2A_CACHE_CLEAN);

    /* Pipeline 0 (with attributes, flat varying, and lazy FB fetch). */
    struct a7xx_graphics_pipeline_desc pd0;
    memset(&pd0, 0, sizeof(pd0));
    fill_vs_pos_col_desc(&pd0.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd0.fs, fs_bo, 0ULL);
    pd0.fs.uses_fb_fetch = true;
    pd0.fs.inputs[0].flat = true;
    pd0.prim_type = A7XX_PRIM_TRILIST;
    pd0.mrt_count = 1u;
    pd0.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd0.chip = chip;
    struct a7xx_graphics_pipeline pipe0;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe0, &pd0) == M2A_OK);

    /* Pipeline 1 (vi=0/0 bufferless VS + fs total_in=0 like plane__vertex/filter_blur_fragment). */
    struct a7xx_graphics_pipeline_desc pd1;
    memset(&pd1, 0, sizeof(pd1));
    fill_vs_pos_col_desc(&pd1.vs, vs_bo, 0ULL);
    pd1.vs.input_count = 0u;
    pd1.vs.output_count = 1u; /* POS only */
    fill_fs_col_desc(&pd1.fs, fs_bo, 0ULL);
    pd1.fs.input_count = 0u;
    pd1.fs.total_in = 0u;
    pd1.prim_type = A7XX_PRIM_TRILIST;
    pd1.mrt_count = 1u;
    pd1.mrt_formats[0] = M2A_FMT_RG8_UNORM;
    pd1.chip = chip;
    struct a7xx_graphics_pipeline pipe1;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe1, &pd1) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi0, vi_empty;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 706.0f, 272.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 706u, 272u};
    struct a7xx_vertex_input_desc vid0 = {.binding_count = 1u, .attrib_count = 2u};
    vid0.bindings[0].stride = 32u;
    vid0.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid0.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_desc vid_empty = {0};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi0, &vid0) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_empty, &vid_empty) == M2A_OK);
    M2A_ASSERT(vi_empty.pm4_dwords > 0u); /* clears all 16 VFD_DECODE slots */

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    /* RP#0 (IB#0): starts with uses_fb_fetch=false, turns on lazy FB fetch mid-pass. */
    struct m2a_render_pass rp0;
    memset(&rp0, 0, sizeof(rp0));
    rp0.width = 706u; rp0.height = 272u; rp0.color_count = 1u;
    rp0.colors[0].bo = rt0_bo; rp0.colors[0].layout = &rt0_l;
    rp0.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp0.colors[0].load_op = A7XX_LOAD_CLEAR; rp0.colors[0].store_op = A7XX_STORE_STORE;
    rp0.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp0.chip = chip;
    struct a7xx_render_encoder *enc0 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp0, &enc0) == M2A_OK);
    M2A_ASSERT(enc0->use_gmem);
    a7xx_render_bind_pipeline(enc0, &pipe0);
    M2A_ASSERT(enc0->fb_desc_bo != NULL); /* lazily allocated on pipe0 bind */
    a7xx_render_bind_rasterizer(enc0, &rast);
    a7xx_render_bind_blend(enc0, &blend);
    a7xx_render_bind_depth_stencil(enc0, &ds);
    a7xx_render_bind_viewport_scissor(enc0, &vp);
    a7xx_render_bind_vertex_input(enc0, &vi0);
    a7xx_render_bind_vb(enc0, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc0, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc0) == M2A_OK);

    /* RP#1 (IB#1): A7XX_LOAD_LOAD on UBWC RG8 + vi_empty + total_in=0 + primType TRISTRIP! */
    struct m2a_render_pass rp1;
    memset(&rp1, 0, sizeof(rp1));
    rp1.width = 706u; rp1.height = 272u; rp1.color_count = 1u;
    rp1.colors[0].bo = rt1_bo; rp1.colors[0].layout = &rt1_l;
    rp1.colors[0].format = M2A_FMT_RG8_UNORM;
    rp1.colors[0].load_op = A7XX_LOAD_LOAD; rp1.colors[0].store_op = A7XX_STORE_STORE;
    rp1.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp1.chip = chip;
    struct a7xx_render_encoder *enc1 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp1, &enc1) == M2A_OK);
    M2A_ASSERT(enc1->use_gmem);
    a7xx_render_bind_pipeline(enc1, &pipe1);
    a7xx_render_bind_rasterizer(enc1, &rast);
    a7xx_render_bind_blend(enc1, &blend);
    a7xx_render_bind_depth_stencil(enc1, &ds);
    a7xx_render_bind_viewport_scissor(enc1, &vp);
    a7xx_render_bind_vertex_input(enc1, &vi_empty);
    a7xx_render_bind_prim_type(enc1, A7XX_PRIM_TRISTRIP);
    a7xx_render_draw(enc1, 4u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc1) == M2A_OK);

    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb), 2u);
    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    /* Verify RP#1 pipeline state cleared VFD/VPC/FS outputs and honored TRISTRIP. */
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_VFD_CONTROL_0), 0u);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_VFD_DECODE(0)), 0u);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_VFD_DEST_CNTL(0)),
                      M2A_A7XX_REG_INVALID << 4);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_VPC_VARYING_INTERP(0)), 0u);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_VPC_VARYING_PS_REPL(0)), 0u);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_SP_FS_OUTPUT(1)),
                      M2A_A7XX_REG_INVALID);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_VFD_ADD_OFFSET), 1u);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_VPC_SO_DISABLE), 1u);

    uint32_t pipe1_reg = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(pipe1.prog_blob, pipe1.prog_dwords,
                                   M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, &pipe1_reg));
    M2A_ASSERT_EQ_U64(pipe1_reg, 0x9fu);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt1_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_fake_a750_catches_vfd_vpc_hlsq_mutations(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    /* Case 1: GFX invalidate with CS-only bits (0x3fu << 9) missing bits 17..24. */
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_INVALIDATE_CMD, (1u << 0) | (1u << 4) | (0x3fu << 9));
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    struct m2a_ib ib = { cs_bo->iova, m2a_cs_dwords(&cs), 0u };
    uint32_t qslot = 0u;
    uint64_t qid = 0u;
    M2A_ASSERT(tops->queue_create(fctx, 0u, &qslot, &qid) == M2A_OK);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Case 2: Active VFD_DEST_CNTL without enabled VFD_DECODE (VERT_ATTRIB_GENERIC0=15 bug). */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_SP_VS_OBJ_START, vs_bo->iova);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_SP_FS_OBJ_START, fs_bo->iova);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_CONTROL_0, 1u | (1u << 8));
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_DEST_CNTL(0), 0xfu); /* live regid 0 */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_DECODE(0), 0u);      /* disabled! */
    m2a_cs_pkt7(&cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(&cs, A7XX_PRIM_TRILIST | (2u << 6));
    m2a_cs_emit(&cs, 1u);
    m2a_cs_emit(&cs, 3u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Case 3: SP_PS_ALIASED_COMPONENTS_CONTROL=1 alongside live SP_FS_OUTPUT(0) regid=0. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_CONTROL_0, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_VS_PACK, 4u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_PC_VS_OUT_CNTL, 4u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_CNTL_0, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_VS_PRIMITIVE_CNTL, 1u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_FS_OUTPUT(0), 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS, 0xfu);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL, 1u);
    m2a_cs_pkt7(&cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(&cs, A7XX_PRIM_TRILIST | (2u << 6));
    m2a_cs_emit(&cs, 1u);
    m2a_cs_emit(&cs, 3u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);

    tops->queue_destroy(fctx, qslot, qid);
    m2a_bo_release(cs_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_5rp_iconservices_s8_shrink_bindless(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.strict_cache_sync = true;
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    struct m2a_bo *tex_tbl0 = NULL, *tex_tbl1 = NULL;
    struct m2a_bo *c0_bo = NULL, *c1_bo = NULL, *c2_bo = NULL, *s8_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &tex_tbl0) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &tex_tbl1) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(tex_tbl0, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(tex_tbl1, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout c0_l, c1_l, c2_l, s8_l;
    struct a7xx_tex_desc td_rgba = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 706u, .height = 272u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_desc td_s8 = td_rgba;
    td_s8.format = M2A_FMT_S8_UINT;
    td_s8.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    M2A_ASSERT(a7xx_tex_layout_init(&c0_l, &td_rgba, chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&c1_l, &td_rgba, chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&c2_l, &td_rgba, chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&s8_l, &td_s8, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, c0_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &c0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, c1_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &c1_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, c2_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &c2_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, s8_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &s8_bo) == M2A_OK);
    m2a_bo_sync_cache(c0_bo, 0ULL, c0_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(c1_bo, 0ULL, c1_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(c2_bo, 0ULL, c2_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(s8_bo, 0ULL, s8_l.total_size, M2A_CACHE_CLEAN);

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

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds_cso;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 706.0f, 272.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 706u, 272u};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    /* Emit init_hw first as first queue CB (just like iOS/KGSL). */
    struct m2a_bo *init_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &init_bo) == M2A_OK);
    struct m2a_cs init_cs;
    M2A_ASSERT(m2a_cs_init(&init_cs, init_bo) == M2A_OK);
    a7xx_hw_emit_init_hw(&init_cs, chip);
    m2a_bo_sync_cache(init_bo, 0ULL, (uint64_t)m2a_cs_dwords(&init_cs) * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, init_bo, m2a_cs_dwords(&init_cs)) == M2A_OK);

    /* 5 consecutive RPs modeled on iconservicesagent cb=9 & SpringBoard cb:
     * RP#0: cc=3 UBWC + S8_UINT (ld=clear/load, st=store) -> RP#1..#3: cc=1 shrink ->
     * RP#4: cc=3 with LOAD on S8_UINT + bindless set 1 rebind across two draws. */
    for (uint32_t rp_idx = 0u; rp_idx < 5u; rp_idx++) {
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 706u;
        rp.height = 272u;
        rp.color_count = (rp_idx == 0u || rp_idx == 4u) ? 3u : 1u;
        rp.colors[0].bo = c0_bo; rp.colors[0].layout = &c0_l;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = (rp_idx == 0u) ? A7XX_LOAD_CLEAR : A7XX_LOAD_LOAD;
        rp.colors[0].store_op = A7XX_STORE_STORE;
        if (rp.color_count == 3u) {
            rp.colors[1].bo = c1_bo; rp.colors[1].layout = &c1_l;
            rp.colors[1].format = M2A_FMT_RGBA8_UNORM;
            rp.colors[1].load_op = (rp_idx == 0u) ? A7XX_LOAD_CLEAR : A7XX_LOAD_LOAD;
            rp.colors[1].store_op = A7XX_STORE_STORE;
            rp.colors[2].bo = c2_bo; rp.colors[2].layout = &c2_l;
            rp.colors[2].format = M2A_FMT_RGBA8_UNORM;
            rp.colors[2].load_op = (rp_idx == 0u) ? A7XX_LOAD_CLEAR : A7XX_LOAD_LOAD;
            rp.colors[2].store_op = A7XX_STORE_STORE;
        }
        if (rp_idx == 0u || rp_idx == 4u) {
            rp.has_ds = true;
            rp.ds.bo = s8_bo;
            rp.ds.layout = &s8_l;
            rp.ds.format = M2A_FMT_S8_UINT;
            rp.ds.stencil_load_op = (rp_idx == 0u) ? A7XX_LOAD_CLEAR : A7XX_LOAD_LOAD;
            rp.ds.store_op = A7XX_STORE_STORE;
        }
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = chip;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_rasterizer(enc, &rast);
        a7xx_render_bind_blend(enc, &blend);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp);
        a7xx_render_bind_vertex_input(enc, &vi);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_bind_bindless(enc, 1u, tex_tbl0, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        if (rp_idx == 4u) {
            /* Draw #1 rebinds Set 1 (backboardd cb=3 Draw#0 -> Draw#1). */
            a7xx_render_bind_bindless(enc, 1u, tex_tbl1, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
            a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        }
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    }

    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb), 6u);
    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    /* Verify shrunk RP#3 cleared unused RB_MRT(1/2) & RB_MRT_FLAG_BUFFER(1/2),
     * then RP#4 restored S8 stencil cleanly and kept LRZ base zeroed. */
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_GRAS_LRZ_BUFFER_BASE_LO), 0u);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_GRAS_LRZ_BUFFER_BASE_HI), 0u);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_RB_DEPTH_FLAG_BUFFER_BASE_LO), 0u);

    m2a_bo_release(init_bo);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(s8_bo);
    m2a_bo_release(c2_bo);
    m2a_bo_release(c1_bo);
    m2a_bo_release(c0_bo);
    m2a_bo_release(tex_tbl1);
    m2a_bo_release(tex_tbl0);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_fake_a750_catches_multi_rp_lrz_s8_bindless_bugs(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *tbl_bo = NULL, *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &tbl_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) == M2A_OK);
    m2a_bo_sync_cache(vs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(tbl_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    uint32_t qslot = 0u;
    uint64_t qid = 0u;
    M2A_ASSERT(tops->queue_create(fctx, 0u, &qslot, &qid) == M2A_OK);

    struct m2a_cs cs;
    struct m2a_fake_fault_info fi;
    struct m2a_ib ib = { cs_bo->iova, 0u, 0u };

    /* Case A: BLIT_EVENT_CLEAR with stale non-zero RB_BLIT_DST. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_RB_BLIT_DST, tbl_bo->iova);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_BLIT_INFO, 2u); /* CLEAR */
    a7xx_emit_event_write7(&cs, M2A_VGT_BLIT, 0u, 0u, 0u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Case B: S8_UINT separate stencil blit using depth buffer_id=8 instead of 9. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_RB_BLIT_DST, 0ULL);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_BLIT_DST_PITCH, 0u);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_RB_BLIT_FLAG_DST, 0ULL);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_BLIT_FLAG_DST_PITCH, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_DEPTH_BUFFER_INFO, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_STENCIL_INFO, 1u); /* separate_stencil */
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_RB_BLIT_INFO, 2u | (1u << 3) | (8u << 12));
    a7xx_emit_event_write7(&cs, M2A_VGT_BLIT, 0u, 0u, 0u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Case C: SP_BINDLESS_BASE modified without HLSQ_INVALIDATE_CMD(gfx_bindless) before draw. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_SP_VS_OBJ_START, vs_bo->iova);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_SP_FS_OBJ_START, fs_bo->iova);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_CONTROL_0, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_VS_PACK, 4u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_PC_VS_OUT_CNTL, 4u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_CNTL_0, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_VS_PRIMITIVE_CNTL, 1u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL, 0u);
    a7xx_emit_bindless_base(&cs, false, 1u, tbl_bo->iova, M2A_BINDLESS_DESCRIPTOR_64B);
    m2a_cs_pkt7(&cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(&cs, A7XX_PRIM_TRILIST | (2u << 6));
    m2a_cs_emit(&cs, 1u);
    m2a_cs_emit(&cs, 3u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Case D: CP_SET_THREAD_BR without CONCURRENT_BIN_DISABLE at IB end. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    a7xx_emit_thread_control_ex(&cs, M2A_CP_SET_THREAD_BR, false, false);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_THREAD_STATE);

    tops->queue_destroy(fctx, qslot, qid);
    m2a_bo_release(cs_bo);
    m2a_bo_release(tbl_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static bool gmem_cs_find_pkt4(const uint32_t *words, uint32_t count, uint32_t reg, uint32_t *out) {
    bool found = false;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (reg >= base && reg < base + n && i + 1u + (reg - base) < count) {
                if (out) {
                    *out = words[i + 1u + (reg - base)];
                }
                found = true;
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            i += (w & 0x3fffu);
        }
    }
    return found;
}

static void test_iconservices_0xe18007_invariants_and_pntc_linkage(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 36u,
        .host_page_size = 4096u,
        .client_iova = true,
        .post_submit_note = false,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *ibo_bo = NULL, *bc_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &ibo_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, false, &bc_bo) == M2A_OK);
    m2a_bo_sync_cache(vs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ibo_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(bc_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt_l;
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 256u, .height = 256u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo) == M2A_OK);
    m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_CLEAN);

    /* Model RenderBox vertex-less draw: attrs=0, VFD_CONTROL_1=(vertex=r0.x, inst=r0.y),
     * PNTC + omitted LAYER linkage, direct driver_params, early_preamble=1. */
    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.vs.shader_bo = vs_bo;
    pd.vs.shader_bytes = 256u;
    pd.vs.merged_regs = true;
    pd.vs.early_preamble = true;
    pd.vs.full_regs = 4u;
    pd.vs.half_regs = 2u;
    pd.vs.constlen_vec4 = 8u;
    pd.vs.num_driver_params = 4u;
    pd.vs.driver_params_dst_vec4 = 4u;
    pd.vs.vertexid_regid = 0u;
    pd.vs.instanceid_regid = 1u;
    pd.vs.output_count = 3u;
    pd.vs.outputs[0] = (struct a7xx_vs_output_meta){.slot = A7XX_VAR_POS, .regid = 0u, .compmask = 0xfu};
    pd.vs.outputs[1] = (struct a7xx_vs_output_meta){.slot = A7XX_VAR_PSIZ, .regid = 4u, .compmask = 0x1u};
    pd.vs.outputs[2] = (struct a7xx_vs_output_meta){.slot = A7XX_VAR_VAR0, .regid = 8u, .compmask = 0xfu};

    pd.fs.shader_bo = fs_bo;
    pd.fs.shader_bytes = 256u;
    pd.fs.merged_regs = true;
    pd.fs.early_preamble = true;
    pd.fs.full_regs = 4u;
    pd.fs.half_regs = 2u;
    pd.fs.constlen_vec4 = 4u;
    pd.fs.ij_regid[0] = 0u;
    pd.fs.input_count = 3u;
    pd.fs.inputs[0] = (struct a7xx_fs_input_meta){.slot = A7XX_VAR_VAR0, .regid = 4u, .inloc = 0u, .compmask = 0xfu};
    pd.fs.inputs[1] = (struct a7xx_fs_input_meta){.slot = A7XX_VAR_PNTC, .regid = 8u, .inloc = 4u, .compmask = 0x3u};
    pd.fs.inputs[2] = (struct a7xx_fs_input_meta){.slot = A7XX_VAR_LAYER, .regid = 10u, .inloc = 6u, .compmask = 0x1u};
    pd.fs.total_in = 7u;
    pd.fs.mrt_regid[0] = 0u;

    pd.prim_type = A7XX_PRIM_TRISTRIP;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;

    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    /* PNTC (inloc 4..6) + omitted LAYER (inloc 6..7) must keep max_loc=7 without truncation. */
    uint32_t vpc_cntl0 = 0u, vpc_pack = 0u, vfd1 = 0u, vfd2 = 0u, hs_cfg = 0u;
    M2A_ASSERT(gmem_cs_find_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_VPC_CNTL_0, &vpc_cntl0));
    M2A_ASSERT_EQ_U64(vpc_cntl0 & 0xffu, 7u);
    M2A_ASSERT(gmem_cs_find_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_VPC_VS_PACK, &vpc_pack));
    M2A_ASSERT_EQ_U64(vpc_pack & 0xffu, 12u);
    M2A_ASSERT(gmem_cs_find_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_VFD_CONTROL_1, &vfd1));
    M2A_ASSERT_EQ_U64(vfd1, 0xfcfc0100u);
    M2A_ASSERT(gmem_cs_find_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_VFD_CONTROL_2, &vfd2));
    M2A_ASSERT_EQ_U64(vfd2, 0x0000fcfcu);
    M2A_ASSERT(gmem_cs_find_pkt4(pipe.prog_blob, pipe.prog_dwords, M2A_REG_A7XX_SP_HS_CONFIG, &hs_cfg));
    M2A_ASSERT_EQ_U64(hs_cfg, 0u);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds_cso;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 256.0f, 256.0f, -256.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 256u, 256u};
    struct a7xx_vertex_input_desc vid = {0};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_bo *init_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &init_bo) == M2A_OK);
    struct m2a_cs init_cs;
    M2A_ASSERT(m2a_cs_init(&init_cs, init_bo) == M2A_OK);
    a7xx_hw_emit_init_hw(&init_cs, chip);
    a7xx_hw_emit_border_color_base(&init_cs, bc_bo->iova);
    m2a_bo_sync_cache(init_bo, 0ULL, (uint64_t)m2a_cs_dwords(&init_cs) * 4ULL, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, init_bo, m2a_cs_dwords(&init_cs)) == M2A_OK);

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 256u; rp.height = 256u; rp.color_count = 1u;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.chip = chip;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_draw_indexed(enc, ibo_bo, 0ULL, A7XX_INDEX_16, 4u, 8u, 2u, 0u, 0, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    uint64_t epoch = 0u;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(init_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(bc_bo);
    m2a_bo_release(ibo_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_fake_a750_catches_0xe18007_vfd_hlsq_vpc_bugs(void) {
    struct m2a_fake_a750_config fcfg = {
        .va_bits = 36u,
        .host_page_size = 4096u,
        .client_iova = true,
        .post_submit_note = false,
        .strict_cache_sync = true,
    };
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) == M2A_OK);
    m2a_bo_sync_cache(vs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    uint32_t qslot = 0u;
    uint64_t qid = 0u;
    M2A_ASSERT(tops->queue_create(fctx, 0u, &qslot, &qid) == M2A_OK);

    struct m2a_cs cs;
    struct m2a_fake_fault_info fi;
    struct m2a_ib ib = { cs_bo->iova, 0u, 0u };

    /* Mutation 1: Draw with uninitialized VFD_CONTROL_2..5 (0x00000000 aliasing r0.x). */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_SP_VS_OBJ_START, vs_bo->iova);
    m2a_cs_write_reg64(&cs, M2A_REG_A7XX_SP_FS_OBJ_START, fs_bo->iova);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_CONTROL_0, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_VS_PACK, 4u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_PC_VS_OUT_CNTL, 4u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_CNTL_0, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_VS_PRIMITIVE_CNTL, 1u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_VS_CONFIG, 1u << 8);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_VS_CNTL, 1u << 8);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_FS_CONFIG, 1u << 8);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_FS_CNTL, 1u << 8);
    m2a_cs_pkt7(&cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(&cs, A7XX_PRIM_TRILIST | (2u << 6));
    m2a_cs_emit(&cs, 1u);
    m2a_cs_emit(&cs, 3u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Mutation 2: Disabled HS stage with ENABLED bit left set in SP_HS_CONFIG. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_CONTROL_2, 0x0000fcfcu);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_CONTROL_3, 0xfcfcfcfcu);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_CONTROL_4, 0x000000fcu);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VFD_CONTROL_5, 0x0000fcfcu);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_HS_CONFIG, 1u << 8);
    m2a_cs_pkt7(&cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(&cs, A7XX_PRIM_TRILIST | (2u << 6));
    m2a_cs_emit(&cs, 1u);
    m2a_cs_emit(&cs, 3u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Mutation 3: HLSQ_VS_CNTL missing ENABLED bit. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_SP_HS_CONFIG, 0u);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_VS_CNTL, 2u); /* ENABLED=0 */
    m2a_cs_pkt7(&cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(&cs, A7XX_PRIM_TRILIST | (2u << 6));
    m2a_cs_emit(&cs, 1u);
    m2a_cs_emit(&cs, 3u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Mutation 4: VPC_VS_PACK POS_LOC + 4 > STRIDE_IN_VPC. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_HLSQ_VS_CNTL, 2u | (1u << 8));
    m2a_cs_write_reg32(&cs, M2A_REG_A7XX_VPC_VS_PACK, 4u | (2u << 8));
    m2a_cs_pkt7(&cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(&cs, A7XX_PRIM_TRILIST | (2u << 6));
    m2a_cs_emit(&cs, 1u);
    m2a_cs_emit(&cs, 3u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);

    /* Mutation 5: Truncated CP_LOAD_STATE6_GEOM direct ST6_CONSTANTS packet. */
    M2A_ASSERT(m2a_cs_init(&cs, cs_bo) == M2A_OK);
    m2a_cs_pkt7(&cs, M2A_CP_LOAD_STATE6_GEOM, 5u); /* needs 3 + 1*4 = 7 */
    m2a_cs_emit(&cs, (0u & 0x3fffu) | (M2A_A7XX_ST_CONSTANTS << 14) |
                         (M2A_A7XX_SS_DIRECT << 16) | (M2A_A7XX_SB_VS_SHADER << 18) | (1u << 22));
    m2a_cs_emit(&cs, 0u);
    m2a_cs_emit(&cs, 0u);
    m2a_cs_emit(&cs, 0u);
    m2a_cs_emit(&cs, 0u);
    m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&cs) * 4ULL, M2A_CACHE_CLEAN);
    ib.dwords = m2a_cs_dwords(&cs);
    M2A_ASSERT(tops->submit(fctx, qid, &ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_PM4_LENGTH);

    tops->queue_destroy(fctx, qslot, qid);
    m2a_bo_release(cs_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_mixed_aliased_mrt_components(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.strict_cache_sync = true;
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL, *rt1_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt_l;
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt1_bo) == M2A_OK);
    m2a_bo_sync_cache(rt0_bo, 0ULL, rt_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(rt1_bo, 0ULL, rt_l.total_size, M2A_CACHE_CLEAN);

    struct m2a_shader_bin fs_bin;
    memset(&fs_bin, 0, sizeof(fs_bin));
    fs_bin.stage = M2A_SHADER_STAGE_FRAGMENT;
    fs_bin.code_bytes = sizeof(fs_col_bin);
    fs_bin.full_regs = 2u;
    fs_bin.outputs_count = 2u;
    fs_bin.outputs[0] = (struct m2a_shader_io){
        .slot = M2A_NIR_FRAG_RESULT_COLOR, .regid = 0u, .compmask = 0u, .bary = 0u, .half = 1u,
    };
    /* RenderBox plane_color_fragment pattern: rt1.x in hr1.x (0x104) + rt1.y aliased (0x2). */
    fs_bin.outputs[1] = (struct m2a_shader_io){
        .slot = M2A_NIR_FRAG_RESULT_DATA0 + 1u, .regid = 4u, .compmask = 0x2u, .bary = 0x2u, .half = 1u,
    };

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    pd.vs.outputs[0] = (struct a7xx_vs_output_meta){ .slot = A7XX_VAR_POS, .regid = 0u, .compmask = 0xfu };
    pd.fs.shader_bo = fs_bo;
    pd.fs.shader_bytes = sizeof(fs_col_bin);
    pd.fs.merged_regs = true;
    a7xx_fs_desc_apply_shader_bin(&pd.fs, &fs_bin, NULL);
    M2A_ASSERT_EQ_U64(pd.fs.mrt_regid[1], 4u);
    M2A_ASSERT((pd.fs.mrt_half_mask & (1u << 1)) != 0u);
    M2A_ASSERT_EQ_U64(pd.fs.aliased_components, 0x20u);

    pd.prim_type = A7XX_PRIM_TRISTRIP;
    pd.mrt_count = 2u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.mrt_formats[1] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    uint32_t alias_ctl = 0u, alias_comp = 0u, mrt1_reg = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(pipe.prog_blob, pipe.prog_dwords,
                                   M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL, &alias_ctl));
    M2A_ASSERT(gmem_find_pkt4_last(pipe.prog_blob, pipe.prog_dwords,
                                   M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS, &alias_comp));
    M2A_ASSERT(gmem_find_pkt4_last(pipe.prog_blob, pipe.prog_dwords,
                                   M2A_REG_A7XX_SP_FS_OUTPUT(1), &mrt1_reg));
    M2A_ASSERT_EQ_U64(alias_ctl, 1u);
    M2A_ASSERT_EQ_U64(alias_comp, 0x20u);
    M2A_ASSERT_EQ_U64(mrt1_reg, 0x104u);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds_cso;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi_empty;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_vertex_input_desc vid_empty = {0};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_empty, &vid_empty) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u;
    rp.height = 64u;
    rp.color_count = 2u;
    rp.colors[0].bo = rt0_bo;
    rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[1].bo = rt1_bo;
    rp.colors[1].layout = &rt_l;
    rp.colors[1].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[1].load_op = A7XX_LOAD_CLEAR;
    rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.chip = chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_vertex_input(enc, &vi_empty);
    a7xx_render_bind_prim_type(enc, A7XX_PRIM_TRISTRIP);
    a7xx_render_draw(enc, 4u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt1_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_12rp_coalesced_single_ib_and_resolve_wfi(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.strict_cache_sync = true;
    const struct m2a_transport_ops *real_tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &real_tops, &fctx) == M2A_OK);

    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(real_tops, fctx, &dcfg, &dev) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    /* Check FD750 magic_raw (0x930a=0, 0x960a=1) in a7xx_hw_emit_init_hw. */
    struct m2a_bo *init_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &init_bo) == M2A_OK);
    struct m2a_cs init_cs;
    M2A_ASSERT(m2a_cs_init(&init_cs, init_bo) == M2A_OK);
    a7xx_hw_emit_init_hw(&init_cs, chip);
    uint32_t r930a = 99u, r960a = 99u;
    M2A_ASSERT(gmem_find_pkt4_last((const uint32_t *)m2a_bo_cpu_map(init_bo),
                                   m2a_cs_dwords(&init_cs), 0x930au, &r930a));
    M2A_ASSERT(gmem_find_pkt4_last((const uint32_t *)m2a_bo_cpu_map(init_bo),
                                   m2a_cs_dwords(&init_cs), 0x960au, &r960a));
    M2A_ASSERT_EQ_U64(r930a, 0u);
    M2A_ASSERT_EQ_U64(r960a, 1u);
    m2a_bo_release(init_bo);

    /* Negative check: CCU_RESOLVE_CLEAN without WFI before CP_THREAD_CONTROL must fault. */
    struct m2a_bo *bad_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &bad_bo) == M2A_OK);
    struct m2a_cs bad_cs;
    M2A_ASSERT(m2a_cs_init(&bad_cs, bad_bo) == M2A_OK);
    a7xx_emit_thread_control_ex(&bad_cs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_emit_event_write7(&bad_cs, M2A_VGT_CCU_RESOLVE_CLEAN, 0u, 0u, 0u);
    a7xx_emit_disable_draw_states(&bad_cs);
    a7xx_emit_thread_control_ex(&bad_cs, M2A_CP_SET_THREAD_BR, false, true);
    m2a_bo_sync_cache(bad_bo, 0ULL, (uint64_t)m2a_cs_dwords(&bad_cs) * 4ULL, M2A_CACHE_CLEAN);
    uint64_t qid = 0ULL;
    uint32_t qslot = 0u;
    M2A_ASSERT(real_tops->queue_create(fctx, 0u, &qslot, &qid) == M2A_OK);
    struct m2a_ib bad_ib = { .iova = bad_bo->iova, .dwords = m2a_cs_dwords(&bad_cs), .flags = 0u };
    M2A_ASSERT(real_tops->submit(fctx, qid, &bad_ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_ERR_GPU_FAULT);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(fi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_fake_a750_clear_fault(fctx);
    real_tops->queue_destroy(fctx, qslot, qid);
    m2a_bo_release(bad_bo);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);

    /* Positive 12-RP + flush (13 IBs -> coalesced 1 IB1) using fake_a750. */
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &real_tops, &fctx) == M2A_OK);
    M2A_ASSERT(m2a_device_create(real_tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt_l;
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo) == M2A_OK);
    m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    pd.vs.outputs[0] = (struct a7xx_vs_output_meta){ .slot = A7XX_VAR_POS, .regid = 0u, .compmask = 0xfu };
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRISTRIP;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds_cso;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi_empty;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_vertex_input_desc vid_empty = {0};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_empty, &vid_empty) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    for (uint32_t r = 0u; r < 12u; r++) {
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 64u;
        rp.height = 64u;
        rp.color_count = 1u;
        rp.colors[0].bo = rt_bo;
        rp.colors[0].layout = &rt_l;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR;
        rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = chip;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_rasterizer(enc, &rast);
        a7xx_render_bind_blend(enc, &blend);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp);
        a7xx_render_bind_vertex_input(enc, &vi_empty);
        a7xx_render_bind_prim_type(enc, A7XX_PRIM_TRISTRIP);
        a7xx_render_draw(enc, 4u, 1u, 0u, 0u);
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    }
    struct m2a_bo *fl_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &fl_bo) == M2A_OK);
    struct m2a_cs fl_cs;
    M2A_ASSERT(m2a_cs_init(&fl_cs, fl_bo) == M2A_OK);
    struct m2a_flush_state fl_st;
    m2a_flush_state_init(&fl_st, NULL);
    a7xx_hw_emit_flush(&fl_cs, &fl_st, M2A_FLUSH_CCU_COLOR | M2A_FLUSH_UCHE);
    a7xx_emit_wait_for_idle(&fl_cs);
    m2a_bo_sync_cache(fl_bo, 0ULL, (uint64_t)m2a_cs_dwords(&fl_cs) * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, fl_bo, m2a_cs_dwords(&fl_cs)) == M2A_OK);
    m2a_bo_release(fl_bo);
    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb), 13u);

    uint64_t epoch = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &epoch) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(m2a_fake_a750_submit_count(fctx), 1ULL);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_last_submit_ib_count(fctx), 1ULL);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static uint32_t count_pkt7_event7(const uint32_t *words, uint32_t count, uint32_t event_id) {
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t op = (w >> 16) & 0x7fu;
            uint32_t n = w & 0x3fffu;
            if (op == M2A_CP_EVENT_WRITE7 && i + 1u < count &&
                (words[i + 1u] & 0x3fu) == event_id) {
                hits++;
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (w & 0x7fu);
        }
    }
    return hits;
}

static uint32_t count_pkt7_op(const uint32_t *words, uint32_t count, uint32_t target_op) {
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t op = (w >> 16) & 0x7fu;
            uint32_t n = w & 0x3fffu;
            if (op == target_op) {
                hits++;
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (w & 0x7fu);
        }
    }
    return hits;
}

static void test_gmem_fbfetch_barrier_and_descriptor_swap_swiz(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    struct m2a_bo *rt0_bo = NULL, *rt1_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt0_l, rt1_l;
    struct a7xx_tex_desc td0 = {
        .format = M2A_FMT_BGRA8_SRGB, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_desc td1 = td0;
    td1.format = M2A_FMT_RG8_UNORM;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td0, chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&rt1_l, &td1, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt1_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt1_bo) == M2A_OK);
    m2a_bo_sync_cache(rt0_bo, 0ULL, rt0_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(rt1_bo, 0ULL, rt1_l.total_size, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd_nofb;
    memset(&pd_nofb, 0, sizeof(pd_nofb));
    fill_vs_pos_col_desc(&pd_nofb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_nofb.fs, fs_bo, 0ULL);
    pd_nofb.fs.uses_fb_fetch = false;
    pd_nofb.prim_type = A7XX_PRIM_TRILIST;
    pd_nofb.mrt_count = 2u;
    pd_nofb.mrt_formats[0] = M2A_FMT_BGRA8_SRGB;
    pd_nofb.mrt_formats[1] = M2A_FMT_RG8_UNORM;
    pd_nofb.chip = chip;
    struct a7xx_graphics_pipeline pipe_nofb, pipe_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd_nofb) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd_fb = pd_nofb;
    pd_fb.fs.uses_fb_fetch = true;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb, &pd_fb) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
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
    pass.color_count = 2u;
    pass.colors[0].bo = rt0_bo;
    pass.colors[0].layout = &rt0_l;
    pass.colors[0].format = M2A_FMT_BGRA8_SRGB;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.colors[1].bo = rt1_bo;
    pass.colors[1].layout = &rt1_l;
    pass.colors[1].format = M2A_FMT_RG8_UNORM;
    pass.colors[1].load_op = A7XX_LOAD_CLEAR;
    pass.colors[1].store_op = A7XX_STORE_DONT_CARE;
    pass.uses_fb_fetch = true;
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.chip = chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    M2A_ASSERT(enc->fb_desc_bo != NULL);

    /* Verify GMEM FB-fetch descriptor swap & alpha swizzle. */
    const uint32_t *fb_descs = (const uint32_t *)m2a_bo_cpu_map(enc->fb_desc_bo);
    M2A_ASSERT(fb_descs != NULL);
    /* Color 0: BGRA8_SRGB -> TILE_2, sRGB=1, swiz3=W(3), swap=WZYX(0). */
    M2A_ASSERT_EQ_U64(fb_descs[0] & 0x3u, (uint64_t)A7XX_TILE_2);
    M2A_ASSERT((fb_descs[0] & (1u << 2)) != 0u);
    M2A_ASSERT_EQ_U64((fb_descs[0] >> 13) & 0x7u, (uint64_t)A7XX_TEX_SWIZ_W);
    M2A_ASSERT_EQ_U64((fb_descs[0] >> 30) & 0x3u, 0ULL);
    /* Color 1: RG8_UNORM -> TILE_2, sRGB=0, swiz3=ONE(5), swap=WZYX(0). */
    M2A_ASSERT_EQ_U64(fb_descs[16] & 0x3u, (uint64_t)A7XX_TILE_2);
    M2A_ASSERT((fb_descs[16] & (1u << 2)) == 0u);
    M2A_ASSERT_EQ_U64((fb_descs[16] >> 13) & 0x7u, (uint64_t)A7XX_TEX_SWIZ_ONE);
    M2A_ASSERT_EQ_U64((fb_descs[16] >> 30) & 0x3u, 0ULL);

    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_blend(enc, &blend);
    a7xx_render_bind_depth_stencil(enc, &ds);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    /* Draw 0 (non-FB-fetch) and Draw 1 (non-FB-fetch): neither emits FB-fetch barrier. */
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    /* Draw 2 (FB-fetch): emits only CACHE_INVALIDATE7 + WFI in IB2. */
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);

    const uint32_t *dcs_words = (const uint32_t *)enc->draw_cs.start;
    uint32_t dcs_dw = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CCU_RESOLVE_CLEAN), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CACHE_CLEAN), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_words, dcs_dw, M2A_CP_CCHE_INVALIDATE), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_words, dcs_dw, M2A_CP_WAIT_FOR_ME), 0ULL);

    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(rt1_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void collect_scratch_and_draws(const uint32_t *words, uint32_t count,
                                      uint32_t *tags, uint32_t max_tags,
                                      uint32_t *out_tag_count, uint32_t *out_scratch_cnt) {
    uint32_t tcnt = 0u;
    uint32_t scnt = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            for (uint32_t k = 0u; k < n && i + 1u + k < count; k++) {
                uint32_t reg = base + k;
                if (reg == M2A_REG_A7XX_CP_SCRATCH(0) || reg == M2A_REG_A7XX_CP_SCRATCH(1)) {
                    scnt++;
                    if (tcnt < max_tags) {
                        tags[tcnt++] = words[i + 1u + k];
                    }
                }
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == M2A_CP_DRAW_INDX_OFFSET && tcnt < max_tags) {
                tags[tcnt++] = 0xFFFFFFFFu;
            }
            i += n;
        }
    }
    *out_tag_count = tcnt;
    *out_scratch_cnt = scnt;
}

static void test_draw_breadcrumbs(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *vb_bo = NULL, *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(vs_pos_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(fs_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    uint16_t *ib_ptr = (uint16_t *)m2a_bo_cpu_map(ib_bo);
    ib_ptr[0] = 0u;
    ib_ptr[1] = 1u;
    ib_ptr[2] = 2u;
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ib_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rtl;
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&rtl, &td, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rtl.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    for (uint32_t mode = 0u; mode < 2u; mode++) {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass pass;
        memset(&pass, 0, sizeof(pass));
        pass.width = 64u;
        pass.height = 64u;
        pass.color_count = 1u;
        pass.colors[0].bo = rt_bo;
        pass.colors[0].layout = &rtl;
        pass.colors[0].format = M2A_FMT_BGRA8_UNORM;
        pass.colors[0].load_op = A7XX_LOAD_CLEAR;
        pass.colors[0].store_op = A7XX_STORE_STORE;
        pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        pass.chip = chip;
        pass.emit_draw_breadcrumbs = (mode == 1u);

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_rasterizer(enc, &rast);
        a7xx_render_bind_blend(enc, &blend);
        a7xx_render_bind_depth_stencil(enc, &ds);
        a7xx_render_bind_viewport_scissor(enc, &vp);
        a7xx_render_bind_vertex_input(enc, &vi);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 6u, 3u, 1u, 0u, 0, 0u);

        uint32_t tags[16];
        uint32_t tcnt = 0u, scnt = 0u;
        collect_scratch_and_draws((const uint32_t *)enc->draw_cs.start,
                                  m2a_cs_dwords(&enc->draw_cs),
                                  tags, 16u, &tcnt, &scnt);
        if (mode == 0u) {
            M2A_ASSERT_EQ_U64(scnt, 0ULL);
            M2A_ASSERT_EQ_U64(tcnt, 2ULL);
        } else {
            M2A_ASSERT_EQ_U64(scnt, 4ULL);
            M2A_ASSERT_EQ_U64(tcnt, 6ULL);
            M2A_ASSERT_EQ_U64(tags[0], 0xD0000000ULL);
            M2A_ASSERT_EQ_U64(tags[1], 0xFFFFFFFFULL);
            M2A_ASSERT_EQ_U64(tags[2], 0xE0000000ULL);
            M2A_ASSERT_EQ_U64(tags[3], 0xD0000001ULL);
            M2A_ASSERT_EQ_U64(tags[4], 0xFFFFFFFFULL);
            M2A_ASSERT_EQ_U64(tags[5], 0xE0000001ULL);
        }
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_bo_release(rt_bo);
    m2a_bo_release(ib_bo);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_4draw_multirt_rcmp_f0(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL, *vb_bo = NULL, *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(vs_pos_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(fs_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    float *vb_f = (float *)m2a_bo_cpu_map(vb_bo);
    for (uint32_t v = 0u; v < 10u; v++) {
        float x = (v & 1u) ? 0.5f : -0.5f;
        float y = (v & 2u) ? 0.5f : -0.5f;
        vb_f[v * 8u + 0u] = x;
        vb_f[v * 8u + 1u] = y;
        vb_f[v * 8u + 2u] = 0.0f;
        vb_f[v * 8u + 3u] = 1.0f;
        vb_f[v * 8u + 4u] = 1.0f;
        vb_f[v * 8u + 5u] = 1.0f;
        vb_f[v * 8u + 6u] = 1.0f;
        vb_f[v * 8u + 7u] = 1.0f;
    }
    static const uint16_t k_idx[14] = { 0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u };
    memcpy(m2a_bo_cpu_map(ib_bo), k_idx, sizeof(k_idx));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ib_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt0_l;
    struct a7xx_tex_desc td0 = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 55u, .height = 56u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td0, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt0_bo) == M2A_OK);
    memset(m2a_bo_cpu_map(rt0_bo), 0, rt0_l.total_size);
    m2a_bo_sync_cache(rt0_bo, 0ULL, rt0_l.total_size, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd0;
    memset(&pd0, 0, sizeof(pd0));
    fill_vs_pos_col_desc(&pd0.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd0.fs, fs_bo, 0ULL);
    pd0.prim_type = A7XX_PRIM_TRISTRIP;
    pd0.mrt_count = 3u;
    pd0.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd0.mrt_formats[1] = M2A_FMT_R8_UNORM;
    pd0.mrt_formats[2] = M2A_FMT_BGRA8_UNORM;
    pd0.chip = chip;
    struct a7xx_graphics_pipeline pipe_rt0;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_rt0, &pd0) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd1 = pd0;
    pd1.fs.mrt_regid[0] = M2A_A7XX_REG_INVALID;
    pd1.fs.mrt_regid[1] = 0x02u;
    pd1.fs.mrt_regid[2] = M2A_A7XX_REG_INVALID;
    pd1.fs.posz_regid = 0x02u;
    pd1.fs.writes_pos = true;
    struct a7xx_graphics_pipeline pipe_rt1;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_rt1, &pd1) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend_off, blend_on;
    struct a7xx_depth_stencil_cso ds_cso;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd_off = {.mrt_count = 3u, .sample_mask = 0xffffu};
    bd_off.attachments[0].write_mask = 0xfu;
    bd_off.attachments[1].write_mask = 0xfu;
    bd_off.attachments[2].write_mask = 0xfu;
    struct a7xx_blend_desc bd_on = bd_off;
    bd_on.attachments[0].blend_enable = true;
    bd_on.attachments[0].src_color = A7XX_FACTOR_ONE;
    bd_on.attachments[0].dst_color = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd_on.attachments[0].color_op = A7XX_BLEND_ADD;
    bd_on.attachments[0].src_alpha = A7XX_FACTOR_ONE;
    bd_on.attachments[0].dst_alpha = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd_on.attachments[0].alpha_op = A7XX_BLEND_ADD;
    struct a7xx_depth_stencil_desc dsd = {.has_depth = true, .depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 55.0f, 56.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 55u, 56u};
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_off, &bd_off) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_on, &bd_on) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 55u;
    pass.height = 56u;
    pass.color_count = 3u;
    pass.colors[0].bo = rt0_bo;
    pass.colors[0].layout = &rt0_l;
    pass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_LOAD;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.colors[1].format = M2A_FMT_R8_UNORM;
    pass.colors[1].samples = 1u;
    pass.colors[1].memoryless = true;
    pass.colors[1].load_op = A7XX_LOAD_DONT_CARE;
    pass.colors[1].store_op = A7XX_STORE_DONT_CARE;
    pass.colors[2].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[2].samples = 1u;
    pass.colors[2].memoryless = true;
    pass.colors[2].load_op = A7XX_LOAD_DONT_CARE;
    pass.colors[2].store_op = A7XX_STORE_DONT_CARE;
    pass.has_ds = true;
    pass.ds.format = M2A_FMT_D32_FLOAT;
    pass.ds.samples = 1u;
    pass.ds.memoryless = true;
    pass.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
    pass.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    pass.ds.store_op = A7XX_STORE_DONT_CARE;
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.chip = chip;
    pass.emit_draw_breadcrumbs = true;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp);
    a7xx_render_bind_vertex_input(enc, &vi);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);

    /* Draw 0: pipe_rt0, blend_off, ic=4 -> RT0 */
    a7xx_render_bind_pipeline(enc, &pipe_rt0);
    a7xx_render_bind_blend(enc, &blend_off);
    a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    /* Draw 1: pipe_rt1 (rcmp=0xf0, writes_pos=true), blend_off, ic=4 -> RT1 */
    a7xx_render_bind_pipeline(enc, &pipe_rt1);
    a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    /* Draw 2: pipe_rt0, blend_on, ic=10 -> RT0 */
    a7xx_render_bind_pipeline(enc, &pipe_rt0);
    a7xx_render_bind_blend(enc, &blend_on);
    a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 10u, 1u, 4u, 0, 0u);

    /* Draw 3: pipe_rt0, blend_off, ic=4 -> RT0 */
    a7xx_render_bind_blend(enc, &blend_off);
    a7xx_render_draw_indexed(enc, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    a7xx_cb_ensure_end_flush(cb);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_SP_FS_RENDER_COMPONENTS), 0xfULL);

    m2a_bo_release(rt0_bo);
    m2a_bo_release(ib_bo);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_b1_b4_alias_rcmp_f0(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL, *rt_rp1_bo = NULL, *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(vs_pos_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(fs_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    static const uint16_t k_idx[14] = { 0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u, 0u, 1u };
    memcpy(m2a_bo_cpu_map(ib_bo), k_idx, sizeof(k_idx));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ib_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt0_l, rt_rp1_l;
    struct a7xx_tex_desc td0 = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 55u, .height = 56u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_desc td1 = td0;
    td1.width = 128u;
    td1.height = 128u;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td0, chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&rt_rp1_l, &td1, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_rp1_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_rp1_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd0;
    memset(&pd0, 0, sizeof(pd0));
    fill_vs_pos_col_desc(&pd0.vs, vs_bo, 0ULL);
    pd0.vs.input_count = 0u;
    pd0.vs.output_count = 1u;
    fill_fs_col_desc(&pd0.fs, fs_bo, 0ULL);
    pd0.fs.mrt_regid[1] = 0x04u;
    pd0.fs.aliased_components = 0x20u;
    pd0.prim_type = A7XX_PRIM_TRISTRIP;
    pd0.mrt_count = 3u;
    pd0.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd0.mrt_formats[1] = M2A_FMT_R8_UNORM;
    pd0.mrt_formats[2] = M2A_FMT_BGRA8_UNORM;
    pd0.chip = chip;
    struct a7xx_graphics_pipeline pipe_rt0;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_rt0, &pd0) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd1 = pd0;
    pd1.fs.mrt_regid[0] = M2A_A7XX_REG_INVALID;
    pd1.fs.mrt_regid[1] = 0x02u;
    pd1.fs.mrt_regid[2] = M2A_A7XX_REG_INVALID;
    pd1.fs.aliased_components = 0x20u;
    pd1.fs.posz_regid = 0x02u;
    pd1.fs.writes_pos = true;
    struct a7xx_graphics_pipeline pipe_rt1;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_rt1, &pd1) == M2A_OK);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend_rt0, blend_rt1;
    struct a7xx_depth_stencil_cso ds_cso;
    struct a7xx_viewport_scissor_cso vp56, vp128;
    struct a7xx_vertex_input_cso vi_empty;
    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_blend_desc bd0 = {.mrt_count = 3u, .sample_mask = 0xffffu};
    bd0.attachments[0].write_mask = 0xfu;
    bd0.attachments[1].write_mask_none = true;
    bd0.attachments[2].write_mask_none = true;
    struct a7xx_blend_desc bd1 = {.mrt_count = 3u, .sample_mask = 0xffffu};
    bd1.attachments[0].write_mask_none = true;
    bd1.attachments[1].write_mask = 0x1u;
    bd1.attachments[2].write_mask_none = true;
    struct a7xx_depth_stencil_desc dsd = {.has_depth = true, .depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_viewport_scissor_desc vpd56 = {.viewport_count = 1u};
    vpd56.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 55.0f, 56.0f, 0.0f, 1.0f};
    vpd56.scissors[0] = (struct a7xx_scissor){0u, 0u, 55u, 56u};
    struct a7xx_viewport_scissor_desc vpd128 = {.viewport_count = 1u};
    vpd128.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f};
    vpd128.scissors[0] = (struct a7xx_scissor){0u, 0u, 128u, 128u};
    struct a7xx_vertex_input_desc vid_empty = {0};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_rt0, &bd0) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_rt1, &bd1) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp56, &vpd56) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp128, &vpd128) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_empty, &vid_empty) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    struct m2a_render_pass rp0;
    memset(&rp0, 0, sizeof(rp0));
    rp0.width = 55u;
    rp0.height = 56u;
    rp0.color_count = 3u;
    rp0.colors[0].bo = rt0_bo;
    rp0.colors[0].layout = &rt0_l;
    rp0.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp0.colors[0].load_op = A7XX_LOAD_LOAD;
    rp0.colors[0].store_op = A7XX_STORE_STORE;
    rp0.colors[1].format = M2A_FMT_R8_UNORM;
    rp0.colors[1].samples = 1u;
    rp0.colors[1].memoryless = true;
    rp0.colors[1].load_op = A7XX_LOAD_DONT_CARE;
    rp0.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp0.colors[2].format = M2A_FMT_BGRA8_UNORM;
    rp0.colors[2].samples = 1u;
    rp0.colors[2].memoryless = true;
    rp0.colors[2].load_op = A7XX_LOAD_DONT_CARE;
    rp0.colors[2].store_op = A7XX_STORE_DONT_CARE;
    rp0.has_ds = true;
    rp0.ds.format = M2A_FMT_D32_FLOAT;
    rp0.ds.samples = 1u;
    rp0.ds.memoryless = true;
    rp0.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
    rp0.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    rp0.ds.store_op = A7XX_STORE_DONT_CARE;
    rp0.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp0.chip = chip;
    rp0.emit_draw_breadcrumbs = true;

    struct a7xx_render_encoder *enc0 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp0, &enc0) == M2A_OK);
    a7xx_render_bind_rasterizer(enc0, &rast);
    a7xx_render_bind_depth_stencil(enc0, &ds_cso);
    a7xx_render_bind_viewport_scissor(enc0, &vp56);
    a7xx_render_bind_vertex_input(enc0, &vi_empty);
    a7xx_render_bind_pipeline(enc0, &pipe_rt0);
    a7xx_render_bind_blend(enc0, &blend_rt0);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);
    a7xx_render_bind_pipeline(enc0, &pipe_rt1);
    a7xx_render_bind_blend(enc0, &blend_rt1);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);
    a7xx_render_bind_pipeline(enc0, &pipe_rt0);
    a7xx_render_bind_blend(enc0, &blend_rt0);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 10u, 1u, 4u, 0, 0u);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc0) == M2A_OK);

    struct m2a_render_pass rp1 = rp0;
    rp1.width = 128u;
    rp1.height = 128u;
    rp1.colors[0].bo = rt_rp1_bo;
    rp1.colors[0].layout = &rt_rp1_l;
    rp1.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp1.has_ds = false;
    struct a7xx_render_encoder *enc1 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp1, &enc1) == M2A_OK);
    a7xx_render_bind_rasterizer(enc1, &rast);
    a7xx_render_bind_depth_stencil(enc1, &ds_cso);
    a7xx_render_bind_viewport_scissor(enc1, &vp128);
    a7xx_render_bind_vertex_input(enc1, &vi_empty);
    a7xx_render_bind_pipeline(enc1, &pipe_rt0);
    a7xx_render_bind_blend(enc1, &blend_rt0);
    a7xx_render_draw_indexed(enc1, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc1) == M2A_OK);

    a7xx_cb_ensure_end_flush(cb);
    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb), 2ULL);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_last_submit_ib_count(fctx), 1ULL);
    m2a_cmdbuf_release(cb);

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL), 1ULL);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_SP_PS_ALIASED_COMPONENTS), 0x20ULL);

    m2a_bo_release(rt_rp1_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(ib_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_b5_b8_state_and_cso_pingpong(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    /* 1. Verify CSO pointer-dedup skips identical address and flushes on ping-pong slot switch. */
    struct a7xx_rasterizer_cso rast[2];
    struct a7xx_viewport_scissor_cso vp[2];
    struct a7xx_rasterizer_desc rd0 = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_desc rd1 = {.cull_mode = A7XX_CULL_BACK, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_viewport_scissor_desc vpd0 = {.viewport_count = 1u};
    vpd0.viewports[0] = (struct a7xx_viewport){0.0f, 56.0f, 55.0f, -56.0f, 0.0f, 1.0f};
    vpd0.scissors[0] = (struct a7xx_scissor){0u, 0u, 55u, 56u};
    struct a7xx_viewport_scissor_desc vpd1 = {.viewport_count = 1u};
    vpd1.viewports[0] = (struct a7xx_viewport){0.0f, 32.0f, 32.0f, -32.0f, 0.0f, 1.0f};
    vpd1.scissors[0] = (struct a7xx_scissor){0u, 0u, 32u, 32u};
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast[0], &rd0) == M2A_OK);
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast[1], &rd1) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp[0], &vpd0) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp[1], &vpd1) == M2A_OK);

    struct a7xx_gfx_state gst;
    a7xx_gfx_state_reset(&gst);
    a7xx_gfx_state_bind_rasterizer(&gst, &rast[0]);
    a7xx_gfx_state_bind_viewport_scissor(&gst, &vp[0]);
    M2A_ASSERT_EQ_U64(gst.dirty_mask & (A7XX_DIRTY_RAST | A7XX_DIRTY_VP_SCISSOR),
                      (uint64_t)(A7XX_DIRTY_RAST | A7XX_DIRTY_VP_SCISSOR));
    gst.dirty_mask = 0u;
    uint32_t skips_before = gst.dedup_skips;
    a7xx_gfx_state_bind_rasterizer(&gst, &rast[0]);
    a7xx_gfx_state_bind_viewport_scissor(&gst, &vp[0]);
    M2A_ASSERT_EQ_U64(gst.dirty_mask, 0ULL);
    M2A_ASSERT_EQ_U64(gst.dedup_skips, (uint64_t)(skips_before + 2u));
    a7xx_gfx_state_bind_rasterizer(&gst, &rast[1]);
    a7xx_gfx_state_bind_viewport_scissor(&gst, &vp[1]);
    M2A_ASSERT_EQ_U64(gst.dirty_mask & (A7XX_DIRTY_RAST | A7XX_DIRTY_VP_SCISSOR),
                      (uint64_t)(A7XX_DIRTY_RAST | A7XX_DIRTY_VP_SCISSOR));

    /* 2. Exercise B5..B8 state transitions on fake_a750: init_hw, depth 0x7b->0x79, Y-flip,
     * ping-pong mid-RP CSO update, per-draw Group 8 set0/set3/set4 + lazy set5, and 12 RPs -> 1 IB1. */
    struct m2a_bo *vs_bo = NULL, *vs_pos_bo = NULL, *fs_bo = NULL, *ib_bo = NULL;
    struct m2a_bo *rt0_bo = NULL, *rt_extra_bo = NULL, *bc_bo = NULL;
    struct m2a_bo *heap_tex_bo = NULL, *heap_samp_bo = NULL, *tbl_draw[4] = {NULL, NULL, NULL, NULL};
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(vs_pos_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(vs_pos_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_pos_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, sizeof(fs_col_bin), M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, true, &bc_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, true, &heap_tex_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, true, &heap_samp_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(vs_pos_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    static const uint16_t k_idx[14] = {0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u, 0u, 1u};
    memcpy(m2a_bo_cpu_map(ib_bo), k_idx, sizeof(k_idx));
    memset(m2a_bo_cpu_map(bc_bo), 0, 4096u);
    memset(m2a_bo_cpu_map(heap_tex_bo), 0, 4096u);
    memset(m2a_bo_cpu_map(heap_samp_bo), 0, 4096u);
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vs_pos_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ib_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(bc_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(heap_tex_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(heap_samp_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    for (uint32_t d = 0u; d < 4u; d++) {
        M2A_ASSERT(m2a_bo_alloc(dev, 8192ULL, M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                                true, &tbl_draw[d]) == M2A_OK);
        memset(m2a_bo_cpu_map(tbl_draw[d]), 0, 8192u);
        m2a_bo_sync_cache(tbl_draw[d], 0ULL, 8192ULL, M2A_CACHE_CLEAN);
    }

    /* Emit init_hw before the multi-RP batch. */
    struct m2a_cmdbuf *init_cb = NULL;
    struct m2a_bo *init_bo = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &init_cb) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &init_bo) == M2A_OK);
    struct m2a_cs init_cs;
    M2A_ASSERT(m2a_cs_init(&init_cs, init_bo) == M2A_OK);
    a7xx_hw_emit_init_hw(&init_cs, chip);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(init_cb, bc_bo) == M2A_OK);
    a7xx_hw_emit_border_color_base(&init_cs, bc_bo->iova);
    m2a_bo_sync_cache(init_bo, 0ULL, (uint64_t)m2a_cs_dwords(&init_cs) * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(init_cb, init_bo, m2a_cs_dwords(&init_cs)) == M2A_OK);
    m2a_bo_release(init_bo);
    M2A_ASSERT(m2a_cmdbuf_commit(init_cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(init_cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(init_cb);

    struct a7xx_tex_layout rt0_l, rt_extra_l;
    struct a7xx_tex_desc td0 = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 55u, .height = 56u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_desc td1 = td0;
    td1.width = 64u;
    td1.height = 64u;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td0, chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&rt_extra_l, &td1, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_extra_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_extra_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd0;
    memset(&pd0, 0, sizeof(pd0));
    fill_vs_pos_col_desc(&pd0.vs, vs_pos_bo, 0ULL);
    pd0.vs.input_count = 0u;
    pd0.vs.output_count = 1u;
    fill_fs_col_desc(&pd0.fs, fs_bo, 0ULL);
    pd0.fs.mrt_regid[1] = 0x04u;
    pd0.fs.aliased_components = 0x20u;
    pd0.prim_type = A7XX_PRIM_TRISTRIP;
    pd0.mrt_count = 3u;
    pd0.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd0.mrt_formats[1] = M2A_FMT_R8_UNORM;
    pd0.mrt_formats[2] = M2A_FMT_BGRA8_UNORM;
    pd0.chip = chip;
    struct a7xx_graphics_pipeline pipe_d0, pipe_d2_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_d0, &pd0) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd2 = pd0;
    fill_vs_pos_col_desc(&pd2.vs, vs_bo, 0ULL);
    pd2.vs.input_count = 0u;
    pd2.fs.uses_fb_fetch = true;
    pd2.fs.uses_bindless_tex = true;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_d2_fb, &pd2) == M2A_OK);

    struct a7xx_blend_cso blend_off, blend_on;
    struct a7xx_blend_desc bd_off = {.mrt_count = 3u, .sample_mask = 0xffffu};
    bd_off.attachments[0].write_mask = 0xfu;
    bd_off.attachments[1].write_mask_none = true;
    bd_off.attachments[2].write_mask_none = true;
    struct a7xx_blend_desc bd_on = bd_off;
    bd_on.attachments[0].blend_enable = true;
    bd_on.attachments[0].src_color = A7XX_FACTOR_ONE;
    bd_on.attachments[0].dst_color = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd_on.attachments[0].color_op = A7XX_BLEND_ADD;
    bd_on.attachments[0].src_alpha = A7XX_FACTOR_ONE;
    bd_on.attachments[0].dst_alpha = A7XX_FACTOR_ONE_MINUS_SRC_ALPHA;
    bd_on.attachments[0].alpha_op = A7XX_BLEND_ADD;
    struct a7xx_depth_stencil_cso ds_zw1, ds_zw0;
    struct a7xx_depth_stencil_desc dsd1 = {
        .has_depth = true, .depth_test_enable = true, .depth_write_enable = true,
        .depth_compare_op = A7XX_CMP_GEQUAL,
    };
    struct a7xx_depth_stencil_desc dsd0 = {
        .has_depth = true, .depth_test_enable = true, .depth_write_enable = false,
        .depth_compare_op = A7XX_CMP_GEQUAL,
    };
    struct a7xx_viewport_scissor_cso vp64;
    struct a7xx_viewport_scissor_desc vpd64 = {.viewport_count = 1u};
    vpd64.viewports[0] = (struct a7xx_viewport){0.0f, 64.0f, 64.0f, -64.0f, 0.0f, 1.0f};
    vpd64.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_vertex_input_cso vi_empty;
    struct a7xx_vertex_input_desc vid_empty = {0};
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_off, &bd_off) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_on, &bd_on) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_zw1, &dsd1) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_zw0, &dsd0) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp64, &vpd64) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_empty, &vid_empty) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    struct m2a_render_pass rp0;
    memset(&rp0, 0, sizeof(rp0));
    rp0.width = 55u;
    rp0.height = 56u;
    rp0.color_count = 3u;
    rp0.colors[0].bo = rt0_bo;
    rp0.colors[0].layout = &rt0_l;
    rp0.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp0.colors[0].load_op = A7XX_LOAD_LOAD;
    rp0.colors[0].store_op = A7XX_STORE_STORE;
    rp0.colors[1].format = M2A_FMT_R8_UNORM;
    rp0.colors[1].samples = 1u;
    rp0.colors[1].memoryless = true;
    rp0.colors[1].load_op = A7XX_LOAD_DONT_CARE;
    rp0.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp0.colors[2].format = M2A_FMT_BGRA8_UNORM;
    rp0.colors[2].samples = 1u;
    rp0.colors[2].memoryless = true;
    rp0.colors[2].load_op = A7XX_LOAD_DONT_CARE;
    rp0.colors[2].store_op = A7XX_STORE_DONT_CARE;
    rp0.has_ds = true;
    rp0.ds.format = M2A_FMT_D32_FLOAT;
    rp0.ds.samples = 1u;
    rp0.ds.memoryless = true;
    rp0.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
    rp0.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    rp0.ds.store_op = A7XX_STORE_DONT_CARE;
    rp0.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp0.uses_fb_fetch = false; /* Must lazily initialize set 5 when pipe_d2_fb binds. */
    rp0.chip = chip;
    rp0.emit_draw_breadcrumbs = true;

    struct a7xx_render_encoder *enc0 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp0, &enc0) == M2A_OK);
    M2A_ASSERT(enc0->fb_desc_bo == NULL);
    a7xx_render_bind_rasterizer(enc0, &rast[0]);
    a7xx_render_bind_depth_stencil(enc0, &ds_zw1);
    a7xx_render_bind_viewport_scissor(enc0, &vp[0]);
    a7xx_render_bind_vertex_input(enc0, &vi_empty);
    a7xx_render_bind_bindless(enc0, 3u, heap_tex_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    a7xx_render_bind_bindless(enc0, 4u, heap_samp_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B);
    a7xx_render_bind_bindless(enc0, 0u, tbl_draw[0], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    a7xx_render_bind_pipeline(enc0, &pipe_d0);
    a7xx_render_bind_blend(enc0, &blend_off);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    /* Mid-RP ping-pong rasterizer + viewport + set 0 rebind. */
    a7xx_render_bind_rasterizer(enc0, &rast[1]);
    a7xx_render_bind_viewport_scissor(enc0, &vp[1]);
    a7xx_render_bind_bindless(enc0, 0u, tbl_draw[1], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);

    /* D2: switch depth_write 1 -> 0 (0x7b -> 0x79) and trigger lazy FB-fetch set 5. */
    a7xx_render_bind_depth_stencil(enc0, &ds_zw0);
    a7xx_render_bind_bindless(enc0, 0u, tbl_draw[2], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    a7xx_render_bind_pipeline(enc0, &pipe_d2_fb);
    M2A_ASSERT(enc0->fb_desc_bo != NULL);
    a7xx_render_bind_blend(enc0, &blend_on);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 10u, 1u, 4u, 0, 0u);

    a7xx_render_bind_bindless(enc0, 0u, tbl_draw[3], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
    a7xx_render_bind_blend(enc0, &blend_off);
    a7xx_render_draw_indexed(enc0, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc0) == M2A_OK);

    for (uint32_t r = 0u; r < 11u; r++) {
        struct m2a_render_pass rpn = rp0;
        rpn.width = 64u;
        rpn.height = 64u;
        rpn.colors[0].bo = rt_extra_bo;
        rpn.colors[0].layout = &rt_extra_l;
        rpn.colors[0].load_op = (r == 0u) ? A7XX_LOAD_CLEAR : A7XX_LOAD_LOAD;
        rpn.has_ds = true;
        struct a7xx_render_encoder *encn = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rpn, &encn) == M2A_OK);
        a7xx_render_bind_rasterizer(encn, &rast[0]);
        a7xx_render_bind_depth_stencil(encn, &ds_zw1);
        a7xx_render_bind_viewport_scissor(encn, &vp64);
        a7xx_render_bind_vertex_input(encn, &vi_empty);
        a7xx_render_bind_bindless(encn, 3u, heap_tex_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_bind_bindless(encn, 4u, heap_samp_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B);
        a7xx_render_bind_bindless(encn, 0u, tbl_draw[0], 0ULL, M2A_BINDLESS_DESCRIPTOR_64B);
        a7xx_render_bind_pipeline(encn, &pipe_d0);
        a7xx_render_bind_blend(encn, &blend_off);
        a7xx_render_draw_indexed(encn, ib_bo, 0ULL, A7XX_INDEX_16, 14u, 4u, 1u, 0u, 0, 0u);
        M2A_ASSERT(a7xx_render_pass_end(encn) == M2A_OK);
    }

    a7xx_cb_ensure_end_flush(cb);
    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb), 12ULL);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_last_submit_ib_count(fctx), 1ULL);
    m2a_cmdbuf_release(cb);

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_RB_DEPTH_CNTL), 0x7bULL);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_read_reg(fctx, M2A_REG_A7XX_GRAS_SU_DEPTH_CNTL), 1ULL);

    for (uint32_t d = 0u; d < 4u; d++) {
        m2a_bo_release(tbl_draw[d]);
    }
    m2a_bo_release(heap_samp_bo);
    m2a_bo_release(heap_tex_bo);
    m2a_bo_release(bc_bo);
    m2a_bo_release(rt_extra_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(ib_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_pos_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

struct ubo_stage_spy_ctx {
    void                          *inner_ctx;
    const struct m2a_transport_ops *inner_ops;
    struct m2a_bo                 *mapped_bos[32];
    uint32_t                       mapped_count;
};

static struct ubo_stage_spy_ctx *g_ubo_spy = NULL;

static m2a_status_t spy_query_caps(void *ctx, struct m2a_gpu_caps *out) {
    (void)ctx;
    return g_ubo_spy->inner_ops->query_caps(g_ubo_spy->inner_ctx, out);
}
static m2a_status_t spy_bo_alloc(void *ctx, uint64_t bytes, uint32_t flags, struct m2a_bo *out) {
    (void)ctx;
    m2a_status_t st = g_ubo_spy->inner_ops->bo_alloc(g_ubo_spy->inner_ctx, bytes, flags, out);
    if (st == M2A_OK && g_ubo_spy->mapped_count < 32u) {
        g_ubo_spy->mapped_bos[g_ubo_spy->mapped_count++] = out;
    }
    return st;
}
static m2a_status_t spy_bo_vma_map(void *ctx, struct m2a_bo *bo, uint64_t bo_off,
                                   uint64_t iova, uint64_t map_bytes, uint32_t prot_flags) {
    (void)ctx;
    return g_ubo_spy->inner_ops->bo_vma_map(
        g_ubo_spy->inner_ctx, bo, bo_off, iova, map_bytes, prot_flags);
}
static void spy_bo_vma_unmap(void *ctx, struct m2a_bo *bo, uint64_t iova, uint64_t map_bytes) {
    (void)ctx;
    g_ubo_spy->inner_ops->bo_vma_unmap(g_ubo_spy->inner_ctx, bo, iova, map_bytes);
}
static m2a_status_t spy_bo_import_host(void *ctx, void *host_addr, uint64_t bytes,
                                       uint32_t flags, struct m2a_bo *out) {
    (void)ctx;
    return g_ubo_spy->inner_ops->bo_import_host(g_ubo_spy->inner_ctx, host_addr, bytes, flags, out);
}
static void *spy_bo_cpu_map(void *ctx, struct m2a_bo *bo) {
    (void)ctx;
    return g_ubo_spy->inner_ops->bo_cpu_map(g_ubo_spy->inner_ctx, bo);
}
static void spy_bo_cpu_unmap(void *ctx, struct m2a_bo *bo) {
    (void)ctx;
    g_ubo_spy->inner_ops->bo_cpu_unmap(g_ubo_spy->inner_ctx, bo);
}
static void spy_bo_sync_cache(void *ctx, struct m2a_bo *bo,
                              uint64_t offset, uint64_t bytes, uint32_t dir) {
    (void)ctx;
    g_ubo_spy->inner_ops->bo_sync_cache(g_ubo_spy->inner_ctx, bo, offset, bytes, dir);
}
static void spy_bo_free(void *ctx, struct m2a_bo *bo) {
    (void)ctx;
    for (uint32_t i = 0u; i < g_ubo_spy->mapped_count; i++) {
        if (g_ubo_spy->mapped_bos[i] == bo) {
            g_ubo_spy->mapped_bos[i] = NULL;
        }
    }
    g_ubo_spy->inner_ops->bo_free(g_ubo_spy->inner_ctx, bo);
}
static m2a_status_t spy_queue_create(void *ctx, uint32_t priority,
                                     uint32_t *out_qslot, uint64_t *out_qid) {
    (void)ctx;
    return g_ubo_spy->inner_ops->queue_create(g_ubo_spy->inner_ctx, priority, out_qslot, out_qid);
}
static void spy_queue_destroy(void *ctx, uint32_t qslot, uint64_t qid) {
    (void)ctx;
    g_ubo_spy->inner_ops->queue_destroy(g_ubo_spy->inner_ctx, qslot, qid);
}
static m2a_status_t spy_submit(void *ctx, uint64_t qid,
                               const struct m2a_ib *ibs, uint32_t ib_count,
                               const struct m2a_sync_point *waits, uint32_t wait_count,
                               const struct m2a_sync_point *signals, uint32_t signal_count,
                               uint64_t *out_fence) {
    (void)ctx;
    return g_ubo_spy->inner_ops->submit(g_ubo_spy->inner_ctx, qid, ibs, ib_count,
                                        waits, wait_count, signals, signal_count, out_fence);
}
static m2a_status_t spy_wait_fence(void *ctx, uint64_t qid, uint64_t fence, uint64_t timeout_ns) {
    (void)ctx;
    return g_ubo_spy->inner_ops->wait_fence(g_ubo_spy->inner_ctx, qid, fence, timeout_ns);
}
static uint64_t spy_read_timestamp(void *ctx) {
    (void)ctx;
    return g_ubo_spy->inner_ops->read_timestamp(g_ubo_spy->inner_ctx);
}

static const uint8_t *spy_ptr_for_iova(const struct ubo_stage_spy_ctx *spy, uint64_t iova,
                                       uint64_t bytes) {
    for (uint32_t i = 0u; i < spy->mapped_count; i++) {
        struct m2a_bo *bo = spy->mapped_bos[i];
        if (!bo) {
            continue;
        }
        if (iova >= bo->iova && iova + bytes <= bo->iova + bo->logical_size) {
            const uint8_t *p = (const uint8_t *)m2a_bo_cpu_map(bo);
            return p ? p + (iova - bo->iova) : NULL;
        }
    }
    return NULL;
}

static void test_ubo_stage_aligned_bounce_and_commit_refresh(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *inner_ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &inner_ops, &fctx) == M2A_OK);

    struct ubo_stage_spy_ctx spy;
    memset(&spy, 0, sizeof(spy));
    spy.inner_ctx = fctx;
    spy.inner_ops = inner_ops;
    g_ubo_spy = &spy;

    struct m2a_transport_ops spy_ops = {
        .query_caps = spy_query_caps,
        .bo_alloc = spy_bo_alloc,
        .bo_vma_map = spy_bo_vma_map,
        .bo_vma_unmap = spy_bo_vma_unmap,
        .bo_import_host = spy_bo_import_host,
        .bo_cpu_map = spy_bo_cpu_map,
        .bo_cpu_unmap = spy_bo_cpu_unmap,
        .bo_sync_cache = spy_bo_sync_cache,
        .bo_free = spy_bo_free,
        .queue_create = spy_queue_create,
        .queue_destroy = spy_queue_destroy,
        .submit = spy_submit,
        .wait_fence = spy_wait_fence,
        .read_timestamp = spy_read_timestamp,
    };

    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(&spy_ops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *src_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 8192ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &src_bo) == M2A_OK);
    uint8_t *src = (uint8_t *)m2a_bo_cpu_map(src_bo);
    M2A_ASSERT(src != NULL);
    for (uint32_t i = 0u; i < 8192u; i++) {
        src[i] = (uint8_t)((i * 7u + 3u) & 0xffu);
    }

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    /* Aligned offsets take fast path with no bounce allocation. */
    uint64_t iova0 = 0ULL, span0 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb, src_bo, 0ULL, 128ULL, &iova0, &span0) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova0, src_bo->iova);
    M2A_ASSERT_EQ_U64(span0, 128ULL);

    uint64_t iova64 = 0ULL, span64 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb, src_bo, 64ULL, 96ULL, &iova64, &span64) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova64, src_bo->iova + 64ULL);
    M2A_ASSERT_EQ_U64(span64, 96ULL);

    /* Unaligned offsets (36, 124, 6152) bounce to 64B-aligned slab slots. */
    uint64_t iova36 = 0ULL, span36 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb, src_bo, 36ULL, 40ULL, &iova36, &span36) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova36 & 0x3fULL, 0ULL);
    M2A_ASSERT(iova36 != src_bo->iova + 36ULL);
    M2A_ASSERT_EQ_U64(span36, 40ULL);

    const uint8_t *staged36 = spy_ptr_for_iova(&spy, iova36, 64ULL);
    M2A_ASSERT(staged36 != NULL);
    M2A_ASSERT(memcmp(staged36, src + 36u, 40u) == 0);
    for (uint32_t z = 40u; z < 64u; z++) {
        M2A_ASSERT_EQ_U64(staged36[z], 0ULL);
    }

    uint64_t iova124 = 0ULL, span124 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb, src_bo, 124ULL, 88ULL, &iova124, &span124) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova124 & 0x3fULL, 0ULL);
    M2A_ASSERT(iova124 >= iova36 + 64ULL);

    /* Dedup returns identical staged IOVA for repeated (src_bo, 124). */
    uint64_t iova124_dup = 0ULL, span124_dup = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb, src_bo, 124ULL, 88ULL,
                                            &iova124_dup, &span124_dup) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova124_dup, iova124);

    uint64_t iova6152 = 0ULL, span6152 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb, src_bo, 6152ULL, 52ULL,
                                            &iova6152, &span6152) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova6152 & 0x3fULL, 0ULL);

    /* Compute bindless UBO stages unaligned 36 to 64B, while IBO preserves 4B texel_offset=9. */
    struct m2a_compute_buf_binding comp_binds[2] = {
        { .set = 0u, .slot = 0u, .kind = M2A_BINDLESS_BUF_UBO, .bo = src_bo, .offset = 36ULL, .size_bytes = 40ULL },
        { .set = 0u, .slot = 1u, .kind = M2A_BINDLESS_BUF_IBO_RO, .bo = src_bo, .offset = 36ULL, .size_bytes = 40ULL, .elem_bytes = 4u },
    };
    struct m2a_compute_dispatch comp_disp;
    memset(&comp_disp, 0, sizeof(comp_disp));
    comp_disp.bindings = comp_binds;
    comp_disp.binding_count = 2u;
    uint64_t set_iova[M2A_A7XX_MAX_BINDLESS_SETS];
    uint32_t active_mask = 0u;
    M2A_ASSERT(a7xx_bindless_prepare_compute(cb, dev, &comp_disp, set_iova, &active_mask) == M2A_OK);
    M2A_ASSERT((active_mask & 1u) != 0u);
    const uint32_t *set0 = (const uint32_t *)spy_ptr_for_iova(&spy, set_iova[0], 128ULL);
    M2A_ASSERT(set0 != NULL);
    M2A_ASSERT_EQ_U64((uint64_t)(set0[0] & 0x3fu), 0ULL);
    uint64_t comp_ubo_iova = ((uint64_t)(set0[1] & 0x1ffffu) << 32) | (uint64_t)set0[0];
    M2A_ASSERT_EQ_U64(comp_ubo_iova, iova36);
    uint32_t ibo_texel_off = (set0[16u + 2u] >> 16) & 0x3fu;
    M2A_ASSERT_EQ_U64(ibo_texel_off, 9ULL);

    /* Post-stage / pre-commit source mutation must refresh staged slab on commit. */
    uint8_t updated[88];
    for (uint32_t i = 0u; i < 88u; i++) {
        updated[i] = (uint8_t)(0xa0u ^ (i & 0x3fu));
    }
    memcpy(src + 124u, updated, sizeof(updated));

    /* Drop caller src_bo ref before commit to verify cmdbuf retains src_bo until retire. */
    m2a_bo_release(src_bo);
    src_bo = NULL;

    /* Commit a minimal NO-OP IB so commit + retire runs full refresh & cleanup path. */
    struct m2a_bo *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 256ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);
    struct m2a_cs ib_cs;
    M2A_ASSERT(m2a_cs_init(&ib_cs, ib_bo) == M2A_OK);
    a7xx_emit_nop(&ib_cs, 0u);
    m2a_bo_sync_cache(ib_bo, 0ULL, 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, ib_bo, m2a_cs_dwords(&ib_cs)) == M2A_OK);
    m2a_bo_release(ib_bo);

    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);

    const uint8_t *staged124 = spy_ptr_for_iova(&spy, iova124, 128ULL);
    M2A_ASSERT(staged124 != NULL);
    M2A_ASSERT(memcmp(staged124, updated, sizeof(updated)) == 0);

    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
    g_ubo_spy = NULL;
}

static void test_w30_gmem_clear_ds_scissor_and_dynamic_state(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();

    /* 1. RGBA16_FLOAT GMEM clear packing + D/S Load-before-Clear + linear store scissor via FORCE_GMEM CS */
    struct m2a_bo col_bo = {.iova = 0x20000000ULL};
    struct m2a_bo ds_bo = {.iova = 0x21000000ULL};
    struct a7xx_tex_desc lin_td;
    memset(&lin_td, 0, sizeof(lin_td));
    lin_td.format = M2A_FMT_RGBA16_FLOAT;
    lin_td.type = A7XX_TEX_TYPE_2D;
    lin_td.width = 100u;
    lin_td.height = 50u;
    lin_td.mip_levels = 1u;
    lin_td.array_layers = 1u;
    lin_td.samples = 1u;
    lin_td.usage_flags = M2A_TEX_USAGE_LINEAR | M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout lin_l;
    M2A_ASSERT(a7xx_tex_layout_init(&lin_l, &lin_td, &chip) == M2A_OK);

    uint32_t *rp_words = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    M2A_ASSERT(rp_words != NULL);
    struct m2a_cs rp_cs = {rp_words, rp_words, rp_words + 4096u, NULL};
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 100u;
    pass.height = 50u;
    pass.color_count = 1u;
    pass.colors[0].bo = &col_bo;
    pass.colors[0].layout = &lin_l;
    pass.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.colors[0].clear_color[0] = 0.5f;
    pass.colors[0].clear_color[1] = 1.0f;
    pass.colors[0].clear_color[2] = 0.0f;
    pass.colors[0].clear_color[3] = 1.0f;
    pass.colors[0].samples = 1u;
    pass.has_ds = true;
    pass.ds.bo = &ds_bo;
    pass.ds.format = M2A_FMT_D24_UNORM_S8_UINT;
    pass.ds.depth_load_op = A7XX_LOAD_CLEAR;
    pass.ds.stencil_load_op = A7XX_LOAD_LOAD;
    pass.ds.store_op = A7XX_STORE_DONT_CARE;
    pass.ds.clear_depth = 1.0f;
    pass.ds.clear_stencil = 7u;
    pass.ds.samples = 1u;
    pass.chip = &chip;
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.cs = &rp_cs;

    struct a7xx_render_encoder *cs_enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &pass, &cs_enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(cs_enc) == M2A_OK);
    uint32_t rp_dw = m2a_cs_dwords(&rp_cs);

    /* Separate color-only RGBA16F pass to verify DW0/DW1 unambiguously via gmem_find_pkt4_last. */
    struct m2a_render_pass f16_pass = pass;
    f16_pass.has_ds = false;
    uint32_t *f16_words = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    M2A_ASSERT(f16_words != NULL);
    struct m2a_cs f16_cs = {f16_words, f16_words, f16_words + 4096u, NULL};
    f16_pass.cs = &f16_cs;
    struct a7xx_render_encoder *f16_enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &f16_pass, &f16_enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(f16_enc) == M2A_OK);
    uint32_t dw0 = 0u, dw1 = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(f16_words, m2a_cs_dwords(&f16_cs), M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW0, &dw0));
    M2A_ASSERT(gmem_find_pkt4_last(f16_words, m2a_cs_dwords(&f16_cs), M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW1, &dw1));
    M2A_ASSERT_EQ_U64(dw0, 0x3c003800u); /* (0.5h=0x3800, 1.0h=0x3c00) */
    M2A_ASSERT_EQ_U64(dw1, 0x3c000000u); /* (0.0h=0x0000, 1.0h=0x3c00) */
    free(f16_words);

    /* Verify D/S Load and Clear both emit VGT_BLIT with Load strictly BEFORE D/S Clear. */
    M2A_ASSERT(gmem_cs_count_vgt_blit(rp_words, rp_dw, 3u) >= 1u);
    M2A_ASSERT(gmem_cs_count_vgt_blit(rp_words, rp_dw, 2u) >= 2u);
    uint32_t first_load_idx = UINT32_MAX, last_clear_idx = 0u, cur_blit_info = 0u;
    for (uint32_t i = 0u; i < rp_dw; i++) {
        uint32_t w = rp_words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (M2A_REG_A7XX_RB_BLIT_INFO >= base && M2A_REG_A7XX_RB_BLIT_INFO < base + n) {
                cur_blit_info = rp_words[i + 1u + (M2A_REG_A7XX_RB_BLIT_INFO - base)];
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == M2A_CP_EVENT_WRITE7 && n >= 1u &&
                (rp_words[i + 1u] & M2A_CP_EVENT_WRITE7_0_EVENT__MASK) == M2A_VGT_BLIT) {
                if ((cur_blit_info & 0x3u) == 3u && first_load_idx == UINT32_MAX) {
                    first_load_idx = i;
                }
                if ((cur_blit_info & 0x3u) == 2u) {
                    last_clear_idx = i;
                }
            }
            i += n;
        }
    }
    M2A_ASSERT(first_load_idx < last_clear_idx);

    /* GMEM RB_BLIT_SCISSOR must align 100x50 to (16,4) -> 112x52 for VGT_BLIT (Mesa Turnip parity). */
    uint32_t sc_br = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, rp_dw, M2A_REG_A7XX_RB_BLIT_SCISSOR_BR, &sc_br));
    M2A_ASSERT_EQ_U64(sc_br, 111u | (51u << 16));

    /* A8_UNORM + RGBA8_SRGB GMEM clear packing parity (single-attachment passes to check last pkt4) */
    struct m2a_render_pass a8_pass;
    memset(&a8_pass, 0, sizeof(a8_pass));
    a8_pass.width = 64u;
    a8_pass.height = 64u;
    a8_pass.color_count = 1u;
    a8_pass.colors[0].bo = &col_bo;
    a8_pass.colors[0].format = M2A_FMT_A8_UNORM;
    a8_pass.colors[0].pitch = 64u;
    a8_pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    a8_pass.colors[0].store_op = A7XX_STORE_DONT_CARE;
    a8_pass.colors[0].clear_color[3] = 0.5f;
    a8_pass.colors[0].samples = 1u;
    a8_pass.chip = &chip;
    a8_pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    memset(rp_words, 0, 4096u * sizeof(uint32_t));
    struct m2a_cs a8_cs = {rp_words, rp_words, rp_words + 4096u, NULL};
    a8_pass.cs = &a8_cs;
    struct a7xx_render_encoder *a8_enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &a8_pass, &a8_enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(a8_enc) == M2A_OK);
    uint32_t a8_c0 = 0u, srgb_c1 = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, m2a_cs_dwords(&a8_cs), M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW0, &a8_c0));
    M2A_ASSERT_EQ_U64(a8_c0, 128u);

    a8_pass.colors[0].format = M2A_FMT_RGBA8_SRGB;
    a8_pass.colors[0].pitch = 256u;
    a8_pass.colors[0].clear_color[0] = 0.5f;
    a8_pass.colors[0].clear_color[3] = 0.5f;
    memset(rp_words, 0, 4096u * sizeof(uint32_t));
    struct m2a_cs srgb_cs = {rp_words, rp_words, rp_words + 4096u, NULL};
    a8_pass.cs = &srgb_cs;
    a8_enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &a8_pass, &a8_enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(a8_enc) == M2A_OK);
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, m2a_cs_dwords(&srgb_cs), M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW0, &srgb_c1));
    M2A_ASSERT_EQ_U64(srgb_c1 & 0xffu, 188u);        /* linear 0.5 -> sRGB ~0.735 -> 188 */
    M2A_ASSERT_EQ_U64((srgb_c1 >> 24) & 0xffu, 128u); /* alpha stays linear -> 128 */

    /* 2. Dynamic blend constants & stencil ref override CSO in Group 9 on fake_a7xx */
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 64u * 64u * 4u, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &rt_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(dev);
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct m2a_render_pass rpass;
    memset(&rpass, 0, sizeof(rpass));
    rpass.width = 64u;
    rpass.height = 64u;
    rpass.color_count = 1u;
    rpass.colors[0].bo = rt_bo;
    rpass.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rpass.colors[0].pitch = 256u;
    rpass.colors[0].load_op = A7XX_LOAD_CLEAR;
    rpass.colors[0].store_op = A7XX_STORE_STORE;
    rpass.chip = pd.chip;

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rpass, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_set_blend_constants(enc, 0.25f, 0.5f, 0.75f, 1.0f);
    a7xx_render_set_stencil_ref(enc, 0x2au, 0x55u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info ffi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &ffi));

    /* Verify inline pass.cs emits exact RB_BLEND_RED_F32 & RB_STENCILREF after CSOs. */
    struct m2a_render_pass ipass = rpass;
    memset(rp_words, 0, 4096u * sizeof(uint32_t));
    struct m2a_cs dyn_cs = {rp_words, rp_words, rp_words + 4096u, NULL};
    ipass.cs = &dyn_cs;
    struct a7xx_render_encoder *ienc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &ipass, &ienc) == M2A_OK);
    a7xx_render_bind_pipeline(ienc, &pipe);
    a7xx_render_bind_blend(ienc, &blend_cso);
    a7xx_render_bind_depth_stencil(ienc, &ds_cso);
    a7xx_render_bind_vertex_input(ienc, &vi_cso);
    a7xx_render_set_blend_constants(ienc, 0.25f, 0.5f, 0.75f, 1.0f);
    a7xx_render_set_stencil_ref(ienc, 0x2au, 0x55u);
    a7xx_render_draw(ienc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(ienc) == M2A_OK);
    uint32_t idw = m2a_cs_dwords(&dyn_cs);
    uint32_t red_dw = 0u, st_ref = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, idw, M2A_REG_A7XX_RB_BLEND_RED_F32, &red_dw));
    M2A_ASSERT_EQ_U64(red_dw, 0x3e800000u); /* 0.25f */
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, idw, M2A_REG_A7XX_RB_STENCILREF, &st_ref));
    M2A_ASSERT_EQ_U64(st_ref, 0x552au);
    free(rp_words);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static uint32_t gmem_cs_count_pkt7(const uint32_t *words, uint32_t count, uint32_t opcode) {
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (w & 0x7fu);
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == opcode) {
                hits++;
            }
            i += n;
        }
    }
    return hits;
}

static void test_w31_hw_binning_and_new_formats(void) {
    /* 1. Verify M2A_FMT_BGR5A1_UNORM, M2A_FMT_R16_FLOAT, M2A_FMT_RG16_FLOAT info & clear vals. */
    const struct a7xx_format_hw_info *bgr5a1 = a7xx_get_format_info(M2A_FMT_BGR5A1_UNORM);
    M2A_ASSERT_EQ_U64(bgr5a1->cpp, 2u);
    M2A_ASSERT_EQ_U64(bgr5a1->tex_fmt, 10u); /* FMT6_5_5_5_1_UNORM */
    M2A_ASSERT_EQ_U64(bgr5a1->rb_fmt, 10u);
    M2A_ASSERT_EQ_U64(bgr5a1->swap, 1u); /* WXYZ */
    M2A_ASSERT(bgr5a1->has_alpha);

    const struct a7xx_format_hw_info *r16f = a7xx_get_format_info(M2A_FMT_R16_FLOAT);
    M2A_ASSERT_EQ_U64(r16f->cpp, 2u);
    M2A_ASSERT_EQ_U64(r16f->tex_fmt, 23u);
    M2A_ASSERT_EQ_U64(r16f->rb_fmt, 23u);
    M2A_ASSERT_EQ_U64(r16f->ifmt_2d, 3u);

    const struct a7xx_format_hw_info *rg16f = a7xx_get_format_info(M2A_FMT_RG16_FLOAT);
    M2A_ASSERT_EQ_U64(rg16f->cpp, 4u);
    M2A_ASSERT_EQ_U64(rg16f->tex_fmt, 69u);
    M2A_ASSERT_EQ_U64(rg16f->rb_fmt, 69u);
    M2A_ASSERT_EQ_U64(rg16f->ifmt_2d, 3u);

    struct m2a_chip_info chip = make_gmem_test_chip();
    struct m2a_bo col_bo;
    memset(&col_bo, 0, sizeof(col_bo));
    col_bo.iova = 0x18000000ULL;

    uint32_t *rp_words = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    M2A_ASSERT(rp_words != NULL);

    struct m2a_render_pass p5551;
    memset(&p5551, 0, sizeof(p5551));
    p5551.width = 64u;
    p5551.height = 64u;
    p5551.color_count = 1u;
    p5551.colors[0].bo = &col_bo;
    p5551.colors[0].format = M2A_FMT_BGR5A1_UNORM;
    p5551.colors[0].pitch = 128u;
    p5551.colors[0].load_op = A7XX_LOAD_CLEAR;
    p5551.colors[0].store_op = A7XX_STORE_DONT_CARE;
    p5551.colors[0].clear_color[0] = 1.0f;
    p5551.colors[0].clear_color[1] = 0.0f;
    p5551.colors[0].clear_color[2] = 0.0f;
    p5551.colors[0].clear_color[3] = 1.0f;
    p5551.colors[0].samples = 1u;
    p5551.chip = &chip;
    p5551.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    struct m2a_cs p5551_cs = {rp_words, rp_words, rp_words + 4096u, NULL};
    p5551.cs = &p5551_cs;
    struct a7xx_render_encoder *e5551 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &p5551, &e5551) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(e5551) == M2A_OK);
    uint32_t c5551 = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, m2a_cs_dwords(&p5551_cs), M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW0, &c5551));
    M2A_ASSERT_EQ_U64(c5551, 0x801fu); /* R=31, G=0, B=0, A=1 */

    p5551.colors[0].format = M2A_FMT_RG16_FLOAT;
    p5551.colors[0].pitch = 256u;
    p5551.colors[0].clear_color[0] = 1.0f;
    p5551.colors[0].clear_color[1] = 0.5f;
    memset(rp_words, 0, 4096u * sizeof(uint32_t));
    struct m2a_cs rg16_cs = {rp_words, rp_words, rp_words + 4096u, NULL};
    p5551.cs = &rg16_cs;
    e5551 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &p5551, &e5551) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(e5551) == M2A_OK);
    uint32_t c_rg16 = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, m2a_cs_dwords(&rg16_cs), M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW0, &c_rg16));
    M2A_ASSERT_EQ_U64(c_rg16, 0x38003c00u); /* (1.0h=0x3c00, 0.5h=0x3800) */
    free(rp_words);

    /* 2. Verify non-fb-fetch multi-bin HW binning drops per-tile clear WFI while emitting bin culling. */
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *res_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rl;
    struct a7xx_tex_desc rtd = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 768u, .height = 512u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&rl, &rtd, m2a_device_chip_info(dev)) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rl.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &res_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.samples = 4u;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = m2a_device_chip_info(dev);
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    uint32_t *bin_words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(bin_words != NULL);
    struct m2a_cs bcs = {bin_words, bin_words, bin_words + 32768u, NULL};
    struct m2a_render_pass bpass;
    memset(&bpass, 0, sizeof(bpass));
    bpass.width = 768u;
    bpass.height = 512u;
    bpass.color_count = 1u;
    bpass.colors[0].memoryless = true;
    bpass.colors[0].samples = 4u;
    bpass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    bpass.colors[0].load_op = A7XX_LOAD_CLEAR;
    bpass.colors[0].store_op = A7XX_STORE_DONT_CARE;
    bpass.colors[0].resolve_bo = res_bo;
    bpass.colors[0].resolve_layout = &rl;
    bpass.force_hw_binning = true;
    bpass.chip = pd.chip;
    bpass.cs = &bcs;

    struct m2a_cmdbuf *cb_bin = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_bin) == M2A_OK);
    struct a7xx_render_encoder *benc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb_bin, &bpass, &benc) == M2A_OK);
    M2A_ASSERT(benc->gmem.hw_binning);
    uint32_t nbins = benc->gmem.nbins;
    M2A_ASSERT(nbins >= 3u);
    a7xx_render_bind_pipeline(benc, &pipe);
    a7xx_render_bind_blend(benc, &blend_cso);
    a7xx_render_bind_vertex_input(benc, &vi_cso);
    a7xx_render_draw(benc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(benc) == M2A_OK);
    uint32_t bdw = m2a_cs_dwords(&bcs);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(bin_words, bdw, M2A_CP_SET_BIN_DATA5_OFFSET), nbins);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(bin_words, bdw, M2A_CP_SET_MARKER, 0x1fu,
                                             M2A_A7XX_RM_BIN_END_OF_DRAWS | M2A_A7XX_RM_USES_GMEM),
                      nbins);
    /* 2 per-tile WFIs (after clear/load + after store) + 6 RP-level WFIs. */
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(bin_words, bdw, M2A_CP_WAIT_FOR_IDLE), 2u * nbins + 6u);
    m2a_cmdbuf_release(cb_bin);
    free(bin_words);

    /* 3. Negative fake_a7xx test: 2x CP_SET_BIN_DATA5_OFFSET without RM_BIN_END_OF_DRAWS faults. */
    struct m2a_bo *vsc_bo = NULL, *bad_ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE, false, &vsc_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &bad_ib_bo) == M2A_OK);
    struct m2a_cs bad_cs;
    M2A_ASSERT(m2a_cs_init(&bad_cs, bad_ib_bo) == M2A_OK);
    a7xx_emit_thread_control_ex(&bad_cs, M2A_CP_SET_THREAD_BR, false, true);
    m2a_cs_pkt7(&bad_cs, M2A_CP_SET_PSEUDO_REG, 9u);
    m2a_cs_emit(&bad_cs, 8u);
    m2a_cs_emit64(&bad_cs, vsc_bo->iova);
    m2a_cs_emit(&bad_cs, 9u);
    m2a_cs_emit64(&bad_cs, vsc_bo->iova + 512u);
    m2a_cs_emit(&bad_cs, 10u);
    m2a_cs_emit64(&bad_cs, vsc_bo->iova + 1024u);
    for (uint32_t k = 0u; k < 2u; k++) {
        m2a_cs_pkt7(&bad_cs, M2A_CP_SET_BIN_DATA5_OFFSET, 4u);
        m2a_cs_emit(&bad_cs, (4u << 16) | (k << 22));
        m2a_cs_emit(&bad_cs, 0u);
        m2a_cs_emit(&bad_cs, 0u);
        m2a_cs_emit(&bad_cs, 0u);
    }
    m2a_bo_sync_cache(bad_ib_bo, 0ULL, (uint64_t)m2a_cs_dwords(&bad_cs) * 4ULL, M2A_CACHE_CLEAN);
    struct m2a_cmdbuf *cb_bad = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_bad) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb_bad, vsc_bo) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb_bad, bad_ib_bo, m2a_cs_dwords(&bad_cs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb_bad, NULL) == M2A_ERR_GPU_FAULT);
    struct m2a_fake_fault_info ffi;
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &ffi));
    M2A_ASSERT_EQ_U64(ffi.kind, M2A_FAKE_FAULT_DRAW_STATE);
    m2a_cmdbuf_release(cb_bad);
    m2a_bo_release(bad_ib_bo);

    /* Also test 1x CP_SET_BIN_DATA5_OFFSET ending IB without RM_BIN_END_OF_DRAWS. */
    m2a_fake_a750_clear_fault(fctx);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &bad_ib_bo) == M2A_OK);
    M2A_ASSERT(m2a_cs_init(&bad_cs, bad_ib_bo) == M2A_OK);
    a7xx_emit_thread_control_ex(&bad_cs, M2A_CP_SET_THREAD_BR, false, true);
    m2a_cs_pkt7(&bad_cs, M2A_CP_SET_PSEUDO_REG, 9u);
    m2a_cs_emit(&bad_cs, 8u);
    m2a_cs_emit64(&bad_cs, vsc_bo->iova);
    m2a_cs_emit(&bad_cs, 9u);
    m2a_cs_emit64(&bad_cs, vsc_bo->iova + 512u);
    m2a_cs_emit(&bad_cs, 10u);
    m2a_cs_emit64(&bad_cs, vsc_bo->iova + 1024u);
    m2a_cs_pkt7(&bad_cs, M2A_CP_SET_BIN_DATA5_OFFSET, 4u);
    m2a_cs_emit(&bad_cs, (4u << 16));
    m2a_cs_emit(&bad_cs, 0u);
    m2a_cs_emit(&bad_cs, 0u);
    m2a_cs_emit(&bad_cs, 0u);
    m2a_bo_sync_cache(bad_ib_bo, 0ULL, (uint64_t)m2a_cs_dwords(&bad_cs) * 4ULL, M2A_CACHE_CLEAN);
    cb_bad = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_bad) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb_bad, vsc_bo) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb_bad, bad_ib_bo, m2a_cs_dwords(&bad_cs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb_bad, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &ffi));
    M2A_ASSERT_EQ_U64(ffi.kind, M2A_FAKE_FAULT_DRAW_STATE);

    m2a_cmdbuf_release(cb_bad);
    m2a_bo_release(bad_ib_bo);
    m2a_bo_release(vsc_bo);
    m2a_bo_release(res_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_w32_use_visibility_and_r16_formats(void) {
    /* 1. Verify R16_UNORM / R16_UINT / R16_SINT format table metadata & GMEM clear packing. */
    const struct a7xx_format_hw_info *r16u = a7xx_get_format_info(M2A_FMT_R16_UNORM);
    M2A_ASSERT_EQ_U64(r16u->cpp, 2u);
    M2A_ASSERT_EQ_U64(r16u->tex_fmt, 21u);
    M2A_ASSERT_EQ_U64(r16u->rb_fmt, 21u);

    const struct a7xx_format_hw_info *r16ui = a7xx_get_format_info(M2A_FMT_R16_UINT);
    M2A_ASSERT_EQ_U64(r16ui->cpp, 2u);
    M2A_ASSERT_EQ_U64(r16ui->tex_fmt, 24u);
    M2A_ASSERT_EQ_U64(r16ui->rb_fmt, 24u);
    M2A_ASSERT(r16ui->is_uint);

    const struct a7xx_format_hw_info *r16si = a7xx_get_format_info(M2A_FMT_R16_SINT);
    M2A_ASSERT_EQ_U64(r16si->cpp, 2u);
    M2A_ASSERT_EQ_U64(r16si->tex_fmt, 25u);
    M2A_ASSERT_EQ_U64(r16si->rb_fmt, 25u);
    M2A_ASSERT(r16si->is_int);

    struct m2a_chip_info chip = make_gmem_test_chip();
    struct m2a_bo col_bo;
    memset(&col_bo, 0, sizeof(col_bo));
    col_bo.iova = 0x18000000ULL;

    uint32_t *rp_words = (uint32_t *)calloc(4096u, sizeof(uint32_t));
    M2A_ASSERT(rp_words != NULL);

    struct m2a_render_pass p16;
    memset(&p16, 0, sizeof(p16));
    p16.width = 64u;
    p16.height = 64u;
    p16.color_count = 1u;
    p16.colors[0].bo = &col_bo;
    p16.colors[0].format = M2A_FMT_R16_UINT;
    p16.colors[0].pitch = 128u;
    p16.colors[0].load_op = A7XX_LOAD_CLEAR;
    p16.colors[0].store_op = A7XX_STORE_DONT_CARE;
    p16.colors[0].clear_color[0] = 4321.0f;
    p16.colors[0].samples = 1u;
    p16.chip = &chip;
    p16.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    struct m2a_cs c16 = {rp_words, rp_words, rp_words + 4096u, NULL};
    p16.cs = &c16;
    struct a7xx_render_encoder *e16 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &p16, &e16) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(e16) == M2A_OK);
    uint32_t dw16 = 0u;
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, m2a_cs_dwords(&c16), M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW0, &dw16));
    M2A_ASSERT_EQ_U64(dw16, 4321u);

    p16.colors[0].format = M2A_FMT_R16_SINT;
    p16.colors[0].clear_color[0] = -5.0f;
    memset(rp_words, 0, 4096u * sizeof(uint32_t));
    struct m2a_cs s16 = {rp_words, rp_words, rp_words + 4096u, NULL};
    p16.cs = &s16;
    e16 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &p16, &e16) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end(e16) == M2A_OK);
    M2A_ASSERT(gmem_find_pkt4_last(rp_words, m2a_cs_dwords(&s16), M2A_REG_A7XX_RB_BLIT_CLEAR_COLOR_DW0, &dw16));
    M2A_ASSERT_EQ_U64(dw16, 0xfffbu);

    /* 2. Verify non-VSC passes emit IGNORE_VISIBILITY and forced HW-binning passes emit USE_VISIBILITY. */
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *idx_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &idx_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(dev);
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);
    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    memset(rp_words, 0, 4096u * sizeof(uint32_t));
    struct m2a_cs dcs = {rp_words, rp_words, rp_words + 4096u, NULL};
    struct m2a_render_pass dp;
    memset(&dp, 0, sizeof(dp));
    dp.width = 64u;
    dp.height = 64u;
    dp.color_count = 1u;
    dp.colors[0].bo = &col_bo;
    dp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    dp.colors[0].pitch = 256u;
    dp.colors[0].load_op = A7XX_LOAD_DONT_CARE;
    dp.colors[0].store_op = A7XX_STORE_STORE;
    dp.chip = pd.chip;
    dp.cs = &dcs;
    struct a7xx_render_encoder *denc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(NULL, &dp, &denc) == M2A_OK);
    a7xx_render_bind_pipeline(denc, &pipe);
    a7xx_render_bind_blend(denc, &blend_cso);
    a7xx_render_bind_vertex_input(denc, &vi_cso);
    a7xx_render_draw(denc, 3u, 1u, 0u, 0u);
    a7xx_render_draw_indexed(denc, idx_bo, 0ULL, A7XX_INDEX_16, 3u, 3u, 1u, 0u, 0, 0u);
    M2A_ASSERT(a7xx_render_pass_end(denc) == M2A_OK);
    uint32_t ddw = m2a_cs_dwords(&dcs);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(rp_words, ddw, M2A_CP_DRAW_INDX_OFFSET, 3u << 8, 0u), 2u);

    struct m2a_bo *bin_col_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 131072ULL, M2A_BO_GPU_READ_WRITE, false, &bin_col_bo) == M2A_OK);
    memset(rp_words, 0, 4096u * sizeof(uint32_t));
    struct m2a_cs bcs = {rp_words, rp_words, rp_words + 4096u, NULL};
    struct m2a_render_pass bp;
    memset(&bp, 0, sizeof(bp));
    bp.width = 512u;
    bp.height = 512u;
    bp.color_count = 1u;
    bp.colors[0].bo = bin_col_bo;
    bp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    bp.colors[0].pitch = 2048u;
    bp.colors[0].load_op = A7XX_LOAD_DONT_CARE;
    bp.colors[0].store_op = A7XX_STORE_STORE;
    bp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    bp.force_hw_binning = true;
    bp.chip = pd.chip;
    bp.cs = &bcs;
    struct m2a_cmdbuf *cb_vis = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_vis) == M2A_OK);
    denc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb_vis, &bp, &denc) == M2A_OK);
    M2A_ASSERT(denc->use_gmem && denc->vsc_bo != NULL && denc->draw_cs_bo != NULL);
    a7xx_render_bind_pipeline(denc, &pipe);
    a7xx_render_bind_blend(denc, &blend_cso);
    a7xx_render_bind_vertex_input(denc, &vi_cso);
    a7xx_render_draw(denc, 3u, 1u, 0u, 0u);
    a7xx_render_draw_indexed(denc, idx_bo, 0ULL, A7XX_INDEX_16, 3u, 3u, 1u, 0u, 0, 0u);
    const uint32_t *draw_words = (const uint32_t *)m2a_bo_cpu_map(denc->draw_cs_bo);
    uint32_t draw_dw = m2a_cs_dwords(&denc->draw_cs);
    M2A_ASSERT(draw_words != NULL && draw_dw > 0u);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(draw_words, draw_dw, M2A_CP_DRAW_INDX_OFFSET, 1u << 8, 1u << 8), 2u);
    M2A_ASSERT(a7xx_render_pass_end(denc) == M2A_OK);
    m2a_cmdbuf_release(cb_vis);
    m2a_bo_release(bin_col_bo);
    free(rp_words);

    /* 3. Negative fake_a7xx test: CP_SET_VISIBILITY_OVERRIDE(0) + IGNORE_VISIBILITY draw faults. */
    struct m2a_bo *bad_ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &bad_ib_bo) == M2A_OK);
    struct m2a_cs bad_cs;
    M2A_ASSERT(m2a_cs_init(&bad_cs, bad_ib_bo) == M2A_OK);
    a7xx_emit_thread_control_ex(&bad_cs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_emit_set_visibility_override(&bad_cs, 0u);
    m2a_cs_pkt7(&bad_cs, M2A_CP_DRAW_INDX_OFFSET, 3u);
    m2a_cs_emit(&bad_cs, (uint32_t)A7XX_PRIM_TRILIST | (2u << 6)); /* missing USE_VISIBILITY */
    m2a_cs_emit(&bad_cs, 1u);
    m2a_cs_emit(&bad_cs, 3u);
    m2a_bo_sync_cache(bad_ib_bo, 0ULL, (uint64_t)m2a_cs_dwords(&bad_cs) * 4ULL, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb_bad = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_bad) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb_bad, bad_ib_bo, m2a_cs_dwords(&bad_cs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb_bad, NULL) == M2A_ERR_GPU_FAULT);
    struct m2a_fake_fault_info ffi;
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &ffi));
    M2A_ASSERT_EQ_U64(ffi.kind, M2A_FAKE_FAULT_DRAW_STATE);

    m2a_cmdbuf_release(cb_bad);
    m2a_bo_release(bad_ib_bo);
    m2a_bo_release(idx_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static uint32_t gmem_count_and_check_pkt4_all(const uint32_t *words, uint32_t count,
                                              uint32_t reg, uint32_t expected_val,
                                              bool *all_match) {
    uint32_t hits = 0u;
    bool ok = true;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (reg >= base && reg < base + n && i + 1u + (reg - base) < count) {
                if (words[i + 1u + (reg - base)] != expected_val) {
                    ok = false;
                }
                hits++;
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            i += (w & 0x3fffu);
        }
    }
    if (all_match) {
        *all_match = ok;
    }
    return hits;
}

static void test_w33_gmem_linear_resolve_aligned_scissor_and_fake_guard(void) {
    /* 1. MercuryPosterExtension SUB#12 parity: 1800x2880, 4x MSAA memoryless BGRA8_SRGB + D32_FLOAT
     *    resolving to an A7XX_TILE_LINEAR 1800x2880 BO (explicit pitch 7232). Every RB_BLIT_SCISSOR_BR
     *    must be (16,4)-aligned to (1807, 2879), and fake_a7xx must accept it with 0 faults. */
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct a7xx_tex_desc rtd;
    memset(&rtd, 0, sizeof(rtd));
    rtd.format = M2A_FMT_BGRA8_SRGB;
    rtd.type = A7XX_TEX_TYPE_2D;
    rtd.width = 1800u;
    rtd.height = 2880u;
    rtd.mip_levels = 1u;
    rtd.array_layers = 1u;
    rtd.samples = 1u;
    rtd.usage_flags = M2A_TEX_USAGE_LINEAR | M2A_TEX_USAGE_RENDER_TARGET;
    rtd.explicit_pitch = 7232u;
    struct a7xx_tex_layout rl;
    M2A_ASSERT(a7xx_tex_layout_init(&rl, &rtd, chip) == M2A_OK);
    M2A_ASSERT_EQ_U64(rl.tile_mode, A7XX_TILE_LINEAR);

    struct m2a_bo *res_bo = NULL, *vs_bo = NULL, *fs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rl.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                            false, &res_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.samples = 4u;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_SRGB;
    pd.chip = chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_bo *ib1_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            false, &ib1_bo) == M2A_OK);
    struct m2a_cs ib1_cs;
    M2A_ASSERT(m2a_cs_init(&ib1_cs, ib1_bo) == M2A_OK);
    a7xx_emit_thread_control_ex(&ib1_cs, M2A_CP_SET_THREAD_BR, false, true);

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 1800u;
    pass.height = 2880u;
    pass.color_count = 1u;
    pass.colors[0].memoryless = true;
    pass.colors[0].samples = 4u;
    pass.colors[0].format = M2A_FMT_BGRA8_SRGB;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_DONT_CARE;
    pass.colors[0].resolve_bo = res_bo;
    pass.colors[0].resolve_layout = &rl;
    pass.colors[0].resolve_format = M2A_FMT_BGRA8_SRGB;
    pass.colors[0].resolve_pitch = 7232u;
    pass.has_ds = true;
    pass.ds.memoryless = true;
    pass.ds.samples = 4u;
    pass.ds.format = M2A_FMT_D32_FLOAT;
    pass.ds.depth_load_op = A7XX_LOAD_CLEAR;
    pass.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    pass.ds.store_op = A7XX_STORE_DONT_CARE;
    pass.ds.clear_depth = 1.0f;
    pass.chip = chip;
    pass.cs = &ib1_cs;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    const uint32_t *ib1_words = (const uint32_t *)m2a_bo_cpu_map(ib1_bo);
    uint32_t ib1_dw = m2a_cs_dwords(&ib1_cs);
    bool all_aligned = false;
    uint32_t br_hits = gmem_count_and_check_pkt4_all(
        ib1_words, ib1_dw, M2A_REG_A7XX_RB_BLIT_SCISSOR_BR, 1807u | (2879u << 16), &all_aligned);
    M2A_ASSERT(br_hits > 0u);
    M2A_ASSERT(all_aligned);

    m2a_bo_sync_cache(ib1_bo, 0ULL, (uint64_t)ib1_dw * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, ib1_bo, ib1_dw) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    struct m2a_fake_fault_info ffi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &ffi));

    /* 2. AUTO-mode Sysmem fallback check for non-last linear mip with height % 4 != 0. */
    struct a7xx_tex_desc lin_mip_td;
    memset(&lin_mip_td, 0, sizeof(lin_mip_td));
    lin_mip_td.format = M2A_FMT_BGRA8_UNORM;
    lin_mip_td.type = A7XX_TEX_TYPE_2D;
    lin_mip_td.width = 100u;
    lin_mip_td.height = 50u;
    lin_mip_td.mip_levels = 2u;
    lin_mip_td.array_layers = 1u;
    lin_mip_td.samples = 1u;
    lin_mip_td.usage_flags = M2A_TEX_USAGE_LINEAR | M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout lin_mip_l;
    M2A_ASSERT(a7xx_tex_layout_init(&lin_mip_l, &lin_mip_td, chip) == M2A_OK);

    struct m2a_render_pass auto_pass;
    memset(&auto_pass, 0, sizeof(auto_pass));
    auto_pass.width = 100u;
    auto_pass.height = 50u;
    auto_pass.color_count = 1u;
    auto_pass.colors[0].bo = res_bo;
    auto_pass.colors[0].layout = &lin_mip_l;
    auto_pass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    auto_pass.colors[0].mip_level = 0u;
    auto_pass.colors[0].load_op = A7XX_LOAD_DONT_CARE;
    auto_pass.colors[0].store_op = A7XX_STORE_STORE;
    auto_pass.colors[0].samples = 1u;
    auto_pass.draw_count = 32u;
    auto_pass.chip = chip;
    bool use_gmem = true;
    struct a7xx_gmem_config gcfg;
    M2A_ASSERT(a7xx_render_plan_gmem(&auto_pass, chip, &use_gmem, &gcfg) == M2A_OK);
    M2A_ASSERT(!use_gmem);

    /* 3. Negative fake_a7xx test: unaligned RB_BLIT_SCISSOR_BR (1799, 2879) + VGT_BLIT faults. */
    struct m2a_bo *bad_ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            false, &bad_ib_bo) == M2A_OK);
    struct m2a_cs bad_cs;
    M2A_ASSERT(m2a_cs_init(&bad_cs, bad_ib_bo) == M2A_OK);
    a7xx_emit_thread_control_ex(&bad_cs, M2A_CP_SET_THREAD_BR, false, true);
    m2a_cs_pkt4(&bad_cs, M2A_REG_A7XX_RB_BLIT_SCISSOR_TL, 2u);
    m2a_cs_emit(&bad_cs, 0u);
    m2a_cs_emit(&bad_cs, 1799u | (2879u << 16));
    m2a_cs_pkt4(&bad_cs, M2A_REG_A7XX_RB_BLIT_INFO, 1u);
    m2a_cs_emit(&bad_cs, 2u); /* BLIT_EVENT_CLEAR */
    m2a_cs_pkt4(&bad_cs, M2A_REG_A7XX_RB_BLIT_DST_LO, 3u);
    m2a_cs_emit(&bad_cs, 0u);
    m2a_cs_emit(&bad_cs, 0u);
    m2a_cs_emit(&bad_cs, 0u);
    m2a_cs_pkt4(&bad_cs, M2A_REG_A7XX_RB_BLIT_FLAG_DST_LO, 3u);
    m2a_cs_emit(&bad_cs, 0u);
    m2a_cs_emit(&bad_cs, 0u);
    m2a_cs_emit(&bad_cs, 0u);
    a7xx_emit_event_write7(&bad_cs, M2A_VGT_BLIT, 0u, 0u, 0u);
    m2a_bo_sync_cache(bad_ib_bo, 0ULL, (uint64_t)m2a_cs_dwords(&bad_cs) * 4ULL, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb_bad = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_bad) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb_bad, bad_ib_bo, m2a_cs_dwords(&bad_cs)) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb_bad, NULL) == M2A_ERR_GPU_FAULT);
    M2A_ASSERT(m2a_fake_a750_last_fault(fctx, &ffi));
    M2A_ASSERT_EQ_U64(ffi.kind, M2A_FAKE_FAULT_DRAW_STATE);

    m2a_cmdbuf_release(cb_bad);
    m2a_bo_release(bad_ib_bo);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib1_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_bo_release(res_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_w34_default_gmem_visibility_override_unless_forced(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *res_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE, false, &res_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.samples = 4u;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_SRGB;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    uint32_t *words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(words != NULL);

    /* 1. Default multi-bin 1800x2880 (force_hw_binning = false): no VSC BO, visibility_override=1. */
    struct m2a_cs cs_def = {words, words, words + 32768u, NULL};
    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 1800u;
    pass.height = 2880u;
    pass.color_count = 1u;
    pass.colors[0].memoryless = true;
    pass.colors[0].samples = 4u;
    pass.colors[0].format = M2A_FMT_BGRA8_SRGB;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_DONT_CARE;
    pass.colors[0].resolve_bo = res_bo;
    pass.colors[0].resolve_format = M2A_FMT_BGRA8_SRGB;
    pass.colors[0].resolve_pitch = 7232u;
    pass.chip = &chip;
    pass.cs = &cs_def;
    struct m2a_cmdbuf *cb_def = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_def) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb_def, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    M2A_ASSERT(enc->draw_cs_bo != NULL);
    M2A_ASSERT(enc->vsc_bo == NULL);
    uint32_t nbins = enc->gmem.nbins;
    M2A_ASSERT(nbins > 2u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    m2a_cmdbuf_release(cb_def);
    uint32_t dw = m2a_cs_dwords(&cs_def);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(words, dw, M2A_CP_SET_BIN_DATA5_OFFSET), 0u);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(words, dw, M2A_CP_SKIP_IB2_ENABLE_LOCAL), 0u);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(words, dw, M2A_CP_SET_VISIBILITY_OVERRIDE, 0x1u, 0x1u), nbins);

    /* 2. Explicit force_hw_binning = true keeps VSC binning active. */
    memset(words, 0, 32768u * sizeof(uint32_t));
    struct m2a_cs cs_bin = {words, words, words + 32768u, NULL};
    pass.cs = &cs_bin;
    pass.force_hw_binning = true;
    struct m2a_cmdbuf *cb_bin = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_bin) == M2A_OK);
    enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb_bin, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem && enc->gmem.hw_binning && enc->vsc_bo != NULL);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    m2a_cmdbuf_release(cb_bin);
    dw = m2a_cs_dwords(&cs_bin);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(words, dw, M2A_CP_SET_BIN_DATA5_OFFSET), nbins);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(words, dw, M2A_CP_SKIP_IB2_ENABLE_LOCAL), 2u);

    free(words);
    m2a_bo_release(res_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_w35_gmem_tile_clear_resolve_clean_and_wfi(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *res_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, false, &res_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    pd.chip = m2a_device_chip_info(dev);
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 1024u;
    pass.height = 1024u;
    pass.color_count = 1u;
    pass.colors[0].bo = res_bo;
    pass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[0].pitch = 4096u;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.chip = pd.chip;

    struct m2a_bo *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 131072ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    pass.cs = &cs;

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem && enc->vsc_bo == NULL && enc->draw_cs_bo != NULL);
    uint32_t nbins = enc->gmem.nbins;
    M2A_ASSERT(nbins > 1u);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    const uint32_t *draw_words = (const uint32_t *)m2a_bo_cpu_map(enc->draw_cs_bo);
    uint32_t draw_dw = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(draw_words, draw_dw, M2A_CP_DRAW_INDX_OFFSET, 3u << 8, 0u), 1u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    const uint32_t *ib_words = (const uint32_t *)m2a_bo_cpu_map(ib_bo);
    uint32_t ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(ib_words, ib_dw, M2A_CP_EVENT_WRITE7,
                                             M2A_CP_EVENT_WRITE7_0_EVENT__MASK,
                                             M2A_VGT_CCU_END_RESOLVE_GROUP),
                      2u * nbins);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(ib_words, ib_dw, M2A_CP_EVENT_WRITE7,
                                             M2A_CP_EVENT_WRITE7_0_EVENT__MASK,
                                             M2A_VGT_CCU_RESOLVE_CLEAN),
                      nbins + 1u);
    M2A_ASSERT(gmem_cs_count_pkt7(ib_words, ib_dw, M2A_CP_WAIT_FOR_IDLE) >= 2u * nbins);

    m2a_bo_sync_cache(ib_bo, 0ULL, (uint64_t)ib_dw * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, ib_bo, ib_dw) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);

    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib_bo);
    m2a_bo_release(res_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static bool gmem_cs_has_pkt4_val(const uint32_t *words, uint32_t count, uint32_t reg, uint32_t val) {
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (reg >= base && reg < base + n) {
                uint32_t idx = i + 1u + (reg - base);
                if (idx < count && words[idx] == val) {
                    return true;
                }
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            i += (w & 0x3fffu);
        }
    }
    return false;
}

static void test_w51_d32_float_s8_uint_separate_stencil_and_sc_cntl(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct a7xx_tex_layout color_l, ds_l;
    struct a7xx_tex_desc ctd = {
        .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
        .width = 256u, .height = 256u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&color_l, &ctd, chip) == M2A_OK);

    struct a7xx_tex_desc dtd = {
        .format = M2A_FMT_D32_FLOAT_S8_UINT, .type = A7XX_TEX_TYPE_2D,
        .width = 256u, .height = 256u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&ds_l, &dtd, chip) == M2A_OK);
    M2A_ASSERT(!ds_l.ubwc_enabled);
    M2A_ASSERT(ds_l.stencil_offset >= ds_l.layer_size);
    M2A_ASSERT_EQ_U64(ds_l.stencil_offset & 4095ULL, 0ULL);
    M2A_ASSERT(ds_l.stencil_pitch > 0u);
    M2A_ASSERT(ds_l.stencil_array_pitch > 0ULL);
    M2A_ASSERT(ds_l.total_size >= ds_l.stencil_offset + ds_l.stencil_array_pitch);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *ds_bo = NULL, *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, color_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, ds_l.total_size, M2A_BO_GPU_READ_WRITE, false, &ds_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 131072ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_fbfetch_bindless_bin, sizeof(fs_fbfetch_bindless_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_fbfetch_bindless_bin), M2A_CACHE_CLEAN);

    /* Verify GRAS_SC_CNTL encodes FLUSH_PER_OVERLAP (3 << 3) only when uses_fb_fetch is true. */
    struct a7xx_graphics_pipeline_desc pd_nofb, pd_fb;
    memset(&pd_nofb, 0, sizeof(pd_nofb));
    fill_vs_pos_col_desc(&pd_nofb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_nofb.fs, fs_bo, 0ULL);
    pd_nofb.prim_type = A7XX_PRIM_TRILIST;
    pd_nofb.mrt_count = 1u;
    pd_nofb.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
    pd_nofb.chip = chip;
    struct a7xx_graphics_pipeline pipe_nofb, pipe_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd_nofb) == M2A_OK);
    M2A_ASSERT(gmem_cs_has_pkt4_val(pipe_nofb.prog_blob, pipe_nofb.prog_dwords,
                                    M2A_REG_A7XX_GRAS_SC_CNTL, 2u));

    pd_fb = pd_nofb;
    fill_fs_fbfetch_bindless_desc(&pd_fb.fs, fs_bo, 0ULL);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb, &pd_fb) == M2A_OK);
    M2A_ASSERT(gmem_cs_has_pkt4_val(pipe_fb.prog_blob, pipe_fb.prog_dwords,
                                    M2A_REG_A7XX_GRAS_SC_CNTL, 2u | (3u << 3)));

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.has_depth = true;
    dsd.depth_test_enable = true;
    dsd.depth_write_enable = true;
    dsd.depth_compare_op = A7XX_CMP_GEQUAL;
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 256u;
    pass.height = 256u;
    pass.color_count = 1u;
    pass.colors[0].bo = rt_bo;
    pass.colors[0].layout = &color_l;
    pass.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.has_ds = true;
    pass.ds.bo = ds_bo;
    pass.ds.layout = &ds_l;
    pass.ds.format = M2A_FMT_D32_FLOAT_S8_UINT;
    pass.ds.depth_load_op = A7XX_LOAD_CLEAR;
    pass.ds.stencil_load_op = A7XX_LOAD_CLEAR;
    pass.ds.store_op = A7XX_STORE_STORE;
    pass.ds.clear_depth = 0.0f;
    pass.ds.clear_stencil = 0u;
    pass.uses_fb_fetch = true;
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.chip = chip;

    bool use_gmem = false;
    struct a7xx_gmem_config gcfg;
    M2A_ASSERT(a7xx_render_plan_gmem(&pass, chip, &use_gmem, &gcfg) == M2A_OK);
    M2A_ASSERT(use_gmem);
    M2A_ASSERT(gcfg.attach_stencil_offsets[1] > gcfg.attach_gmem_offsets[1]);
    M2A_ASSERT(gcfg.attach_gmem_offsets[0] + gcfg.attach_gmem_sizes[0] <= gcfg.attach_gmem_offsets[1]);
    M2A_ASSERT(gcfg.attach_gmem_offsets[1] + gcfg.attach_gmem_sizes[1] <= gcfg.attach_stencil_offsets[1]);
    M2A_ASSERT(gcfg.gmem_used_bytes <= gcfg.usable_gmem_bytes);

    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    pass.cs = &cs;

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    /* Consecutive fb=1 draws should not emit extra CP CACHE_INVALIDATE7 stalls in IB2. */
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    const uint32_t *dcs_words = (const uint32_t *)m2a_bo_cpu_map(enc->draw_cs_bo);
    uint32_t dcs_dw = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(dcs_words, dcs_dw, M2A_CP_EVENT_WRITE7,
                                             M2A_CP_EVENT_WRITE7_0_EVENT__MASK,
                                             M2A_VGT_CACHE_INVALIDATE7),
                      0u);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    const uint32_t *ib_words = (const uint32_t *)m2a_bo_cpu_map(ib_bo);
    uint32_t ib_dw = m2a_cs_dwords(&cs);
    /* RB_DEPTH_BUFFER_INFO = HW_DEPTH_32 (4) | TILE_3 (3 << 5). */
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_words, ib_dw, M2A_REG_A7XX_RB_DEPTH_BUFFER_INFO,
                                    4u | (3u << 5)));
    /* RB_STENCIL_INFO = separate_stencil(1) | TILE_3 (3 << 2), RB_STENCIL_BUFFER_BASE_GMEM = attach_stencil_offsets[1]. */
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_words, ib_dw, M2A_REG_A7XX_RB_STENCIL_INFO,
                                    1u | (3u << 2)));
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_words, ib_dw, M2A_REG_A7XX_RB_STENCIL_BUFFER_BASE_GMEM,
                                    gcfg.attach_stencil_offsets[1]));
    /* Both clear (2) and store (0) blits emit buffer IDs 8 (D32F) and 9 (S8) per bin. */
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_words, ib_dw, M2A_REG_A7XX_RB_BLIT_INFO,
                                    2u | (1u << 2) | (1u << 3) | (0xfu << 4) | (8u << 12)));
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_words, ib_dw, M2A_REG_A7XX_RB_BLIT_INFO,
                                    2u | (1u << 2) | (1u << 3) | (0xfu << 4) | (9u << 12)));
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_words, ib_dw, M2A_REG_A7XX_RB_BLIT_INFO,
                                    0u | (1u << 2) | (1u << 3) | (8u << 12)));
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_words, ib_dw, M2A_REG_A7XX_RB_BLIT_INFO,
                                    0u | (1u << 2) | (1u << 3) | (9u << 12)));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib_bo);
    m2a_bo_release(ds_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

void run_a7xx_gmem_tests(void) {
    M2A_RUN_TEST(test_gmem_partitioner_bounds_and_alignments);
    M2A_RUN_TEST(test_gmem_bv_br_markers_memoryless_dontcare);
    M2A_RUN_TEST(test_gmem_fbfetch_set5_and_ubwc4_msaa);
    M2A_RUN_TEST(test_gmem_multi_rp_multi_ib_vfd_vpc_reset);
    M2A_RUN_TEST(test_fake_a750_catches_vfd_vpc_hlsq_mutations);
    M2A_RUN_TEST(test_gmem_5rp_iconservices_s8_shrink_bindless);
    M2A_RUN_TEST(test_fake_a750_catches_multi_rp_lrz_s8_bindless_bugs);
    M2A_RUN_TEST(test_iconservices_0xe18007_invariants_and_pntc_linkage);
    M2A_RUN_TEST(test_gmem_mixed_aliased_mrt_components);
    M2A_RUN_TEST(test_gmem_12rp_coalesced_single_ib_and_resolve_wfi);
    M2A_RUN_TEST(test_fake_a750_catches_0xe18007_vfd_hlsq_vpc_bugs);
    M2A_RUN_TEST(test_gmem_fbfetch_barrier_and_descriptor_swap_swiz);
    M2A_RUN_TEST(test_draw_breadcrumbs);
    M2A_RUN_TEST(test_gmem_4draw_multirt_rcmp_f0);
    M2A_RUN_TEST(test_gmem_b1_b4_alias_rcmp_f0);
    M2A_RUN_TEST(test_gmem_b5_b8_state_and_cso_pingpong);
    M2A_RUN_TEST(test_ubo_stage_aligned_bounce_and_commit_refresh);
    M2A_RUN_TEST(test_w30_gmem_clear_ds_scissor_and_dynamic_state);
    M2A_RUN_TEST(test_w31_hw_binning_and_new_formats);
    M2A_RUN_TEST(test_w32_use_visibility_and_r16_formats);
    M2A_RUN_TEST(test_w33_gmem_linear_resolve_aligned_scissor_and_fake_guard);
    M2A_RUN_TEST(test_w34_default_gmem_visibility_override_unless_forced);
    M2A_RUN_TEST(test_w35_gmem_tile_clear_resolve_clean_and_wfi);
    M2A_RUN_TEST(test_w51_d32_float_s8_uint_separate_stencil_and_sc_cntl);
}
