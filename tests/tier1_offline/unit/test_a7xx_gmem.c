#include "m2a_test_harness.h"
#include "test_suites.h"

#include "hw/adreno/adreno_bindless.h"
#include "hw/adreno/adreno_blit.h"
#include "hw/adreno/adreno_gmem.h"
#include "hw/adreno/adreno_render.h"
#include "hw/a8xx/a8xx_regs.h"
#include "m2a/m2a.h"
#include "m2a/m2a_compiler.h"
#include "m2a_a750_shaders.h"

#include <pthread.h>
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

    /* 5. force_multi_bin must not split an already multi-bin layout (1404x2238 -> 1x14 = 14 bins). */
    struct a7xx_gmem_attach_req reqs_4_8[2] = {
        {.cpp = 4u, .samples = 1u},
        {.cpp = 8u, .samples = 1u},
    };
    M2A_ASSERT(a7xx_gmem_partition(&chip, 1404u, 2238u, 1u, 2u, reqs_4_8, true, &cfg) == M2A_OK);
    M2A_ASSERT_EQ_U64(cfg.nbins, 14ULL);
    M2A_ASSERT_EQ_U64(cfg.nbins_x, 1ULL);
    M2A_ASSERT_EQ_U64(cfg.nbins_y, 14ULL);
    M2A_ASSERT_EQ_U64(cfg.bin_w, 1440ULL);
    M2A_ASSERT_EQ_U64(cfg.bin_h, 160ULL);
    M2A_ASSERT(cfg.hw_binning);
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
    struct m2a_cs inspect_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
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
    M2A_ASSERT(gmem_cs_has_pkt4_val(rast.pm4_blob, rast.pm4_dwords,
                                    M2A_REG_A7XX_RB_RENDER_CNTL, 0u));
    M2A_ASSERT(gmem_cs_has_pkt4(ib_words, dw, M2A_REG_A7XX_RB_CCU_CNTL2));
    M2A_ASSERT(!gmem_cs_has_pkt4(ib_words, dw, M2A_REG_A7XX_RB_CCU_CNTL));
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
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_VISIBILITY_OVERRIDE, 0xffffffffu, 0u) == 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0x1fu,
                                      M2A_A7XX_RM_BIN_END_OF_DRAWS | M2A_A7XX_RM_USES_GMEM) == nbins);
    M2A_ASSERT(gmem_cs_count_vgt_blit(ib_words, dw, 2u) == 2u * nbins); /* CLEAR */
    M2A_ASSERT(gmem_cs_count_vgt_blit(ib_words, dw, 3u) == 0u);          /* LOAD */
    M2A_ASSERT(gmem_cs_count_vgt_blit(ib_words, dw, 0u) == 1u * nbins);  /* STORE (resolve only) */
    uint32_t pre_resolve_wfis = 0u;
    uint32_t post_resolve_wfis = 0u;
    bool seen_draw_ib = false;
    bool seen_wfi_since_ib = false;
    bool seen_resolve = false;
    bool seen_wfi_since_resolve = false;
    for (uint32_t i = 0u; i < dw; i++) {
        uint32_t w = ib_words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (w & 0x7fu);
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == M2A_CP_INDIRECT_BUFFER) {
                seen_draw_ib = true;
                seen_wfi_since_ib = false;
            } else if (op == M2A_CP_WAIT_FOR_IDLE) {
                if (seen_draw_ib) {
                    seen_wfi_since_ib = true;
                }
                if (seen_resolve) {
                    seen_wfi_since_resolve = true;
                }
            } else if (op == M2A_CP_SET_MARKER && n > 0u && i + 1u < dw) {
                uint32_t mrk = ib_words[i + 1u] & 0x1fu;
                if (mrk == (M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM)) {
                    if (seen_draw_ib && seen_wfi_since_ib) {
                        pre_resolve_wfis++;
                    }
                    seen_draw_ib = false;
                    seen_wfi_since_ib = false;
                    seen_resolve = true;
                    seen_wfi_since_resolve = false;
                } else if (mrk == M2A_A7XX_RM_BIN_RENDER_END) {
                    if (seen_resolve && seen_wfi_since_resolve) {
                        post_resolve_wfis++;
                    }
                    seen_resolve = false;
                    seen_wfi_since_resolve = false;
                }
            }
            i += n;
        }
    }
    M2A_ASSERT_EQ_U64(pre_resolve_wfis, 0ULL);
    M2A_ASSERT_EQ_U64(post_resolve_wfis, 0ULL);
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
    pass.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    pass.chip = m2a_device_chip_info(dev);

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    M2A_ASSERT(enc->fb_desc_bo != NULL);
    M2A_ASSERT((enc->gfx.set_mask & (1u << 5)) != 0u);
    M2A_ASSERT(enc->gfx.set_iova[5] == enc->fb_desc_bo->iova + enc->fb_desc_off);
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

    /* Check FD750 magic_raw (0x930a=0, 0x960a=1) and static RB_CCU_CNTL (0x68) in a7xx_hw_emit_init_hw. */
    struct m2a_bo *init_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &init_bo) == M2A_OK);
    struct m2a_cs init_cs;
    M2A_ASSERT(m2a_cs_init(&init_cs, init_bo) == M2A_OK);
    a7xx_hw_emit_init_hw(&init_cs, chip);
    uint32_t r930a = 99u, r960a = 99u, ccu_cntl = 99u;
    M2A_ASSERT(gmem_find_pkt4_last((const uint32_t *)m2a_bo_cpu_map(init_bo),
                                   m2a_cs_dwords(&init_cs), 0x930au, &r930a));
    M2A_ASSERT(gmem_find_pkt4_last((const uint32_t *)m2a_bo_cpu_map(init_bo),
                                   m2a_cs_dwords(&init_cs), 0x960au, &r960a));
    M2A_ASSERT(gmem_find_pkt4_last((const uint32_t *)m2a_bo_cpu_map(init_bo),
                                   m2a_cs_dwords(&init_cs), M2A_REG_A7XX_RB_CCU_CNTL, &ccu_cntl));
    M2A_ASSERT_EQ_U64(r930a, 0u);
    M2A_ASSERT_EQ_U64(r960a, 1u);
    M2A_ASSERT_EQ_U64(ccu_cntl, (2u << 2) | (3u << 5));
    m2a_bo_sync_cache(init_bo, 0ULL, (uint64_t)m2a_cs_dwords(&init_cs) * 4ULL, M2A_CACHE_CLEAN);
    uint64_t init_qid = 0ULL;
    uint32_t init_qslot = 0u;
    M2A_ASSERT(real_tops->queue_create(fctx, 0u, &init_qslot, &init_qid) == M2A_OK);
    struct m2a_ib init_ib = { .iova = init_bo->iova, .dwords = m2a_cs_dwords(&init_cs), .flags = 0u };
    M2A_ASSERT(real_tops->submit(fctx, init_qid, &init_ib, 1u, NULL, 0u, NULL, 0u, NULL) == M2A_OK);
    real_tops->queue_destroy(fctx, init_qslot, init_qid);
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
    M2A_ASSERT(!m2a_cmdbuf_did_coalesce(cb));
    M2A_ASSERT_EQ_U64(m2a_fake_a750_submit_count(fctx), 1ULL);
    M2A_ASSERT_EQ_U64(m2a_fake_a750_last_submit_ib_count(fctx), 2ULL);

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

static bool cs_has_set_draw_state_gid(const uint32_t *words, uint32_t count,
                                      uint32_t gid, uint32_t enable_mask);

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
    const uint32_t *fb_descs =
        (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->fb_desc_bo) + enc->fb_desc_off);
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
    /* Draw 0 (non-FB-fetch) and Draw 1 (non-FB-fetch): run NO_FLUSH (0 gid=10 emissions);
     * Draw 2 (FB-fetch) sets FLUSH_PER_OVERLAP in Group 0 so 0 SW CCU/UCHE barriers. */
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc, &pipe_fb);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);

    const uint32_t *dcs_words = (const uint32_t *)enc->draw_cs.start;
    uint32_t dcs_dw = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_words, dcs_dw, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_words, dcs_dw, M2A_CP_WAIT_MEM_WRITES), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CCU_RESOLVE_CLEAN), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_words, dcs_dw, M2A_VGT_CACHE_CLEAN), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_words, dcs_dw, M2A_CP_CCHE_INVALIDATE), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_words, dcs_dw, M2A_CP_WAIT_FOR_ME), 0ULL);
    M2A_ASSERT(!cs_has_set_draw_state_gid(dcs_words, dcs_dw, 10u, M2A_A7XX_DS_GMEM));
    M2A_ASSERT(!cs_has_set_draw_state_gid(dcs_words, dcs_dw, 10u, M2A_A7XX_DS_ALL));
    M2A_ASSERT(enc->gmem_overlap_state_iova == 0ULL);

    struct a7xx_rp_end_stats fb_st;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &fb_st) == M2A_OK);
    M2A_ASSERT_EQ_U64(fb_st.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(fb_st.fb_war_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(fb_st.gmem_nf_draws, 2ULL);
    M2A_ASSERT_EQ_U64(fb_st.gmem_ov_draws, 0ULL);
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
    M2A_ASSERT(!m2a_cmdbuf_did_coalesce(cb));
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
    M2A_ASSERT(!m2a_cmdbuf_did_coalesce(cb));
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
    pthread_mutex_t                lock;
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
    if (st == M2A_OK) {
        pthread_mutex_lock(&g_ubo_spy->lock);
        if (g_ubo_spy->mapped_count < 32u) {
            g_ubo_spy->mapped_bos[g_ubo_spy->mapped_count++] = out;
        }
        pthread_mutex_unlock(&g_ubo_spy->lock);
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
    pthread_mutex_lock(&g_ubo_spy->lock);
    for (uint32_t i = 0u; i < g_ubo_spy->mapped_count; i++) {
        if (g_ubo_spy->mapped_bos[i] == bo) {
            g_ubo_spy->mapped_bos[i] = NULL;
        }
    }
    pthread_mutex_unlock(&g_ubo_spy->lock);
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

static const uint8_t *spy_ptr_for_iova(struct ubo_stage_spy_ctx *spy, uint64_t iova,
                                       uint64_t bytes) {
    const uint8_t *res = NULL;
    pthread_mutex_lock(&spy->lock);
    for (uint32_t i = 0u; i < spy->mapped_count; i++) {
        struct m2a_bo *bo = spy->mapped_bos[i];
        if (!bo) {
            continue;
        }
        if (iova >= bo->iova && iova + bytes <= bo->iova + bo->logical_size) {
            const uint8_t *p = (const uint8_t *)m2a_bo_cpu_map(bo);
            res = p ? p + (iova - bo->iova) : NULL;
            break;
        }
    }
    pthread_mutex_unlock(&spy->lock);
    return res;
}

static void test_ubo_stage_aligned_bounce_and_commit_refresh(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *inner_ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &inner_ops, &fctx) == M2A_OK);

    struct ubo_stage_spy_ctx spy;
    memset(&spy, 0, sizeof(spy));
    pthread_mutex_init(&spy.lock, NULL);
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

    /* Whole-tail phase-coalesced chunk reuse on 128 KiB buffer + pre-commit refresh. */
    struct m2a_bo *big_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 131072ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &big_bo) == M2A_OK);
    uint8_t *big = (uint8_t *)m2a_bo_cpu_map(big_bo);
    M2A_ASSERT(big != NULL);
    for (uint32_t i = 0u; i < 131072u; i++) {
        big[i] = (uint8_t)((i * 13u + 5u) & 0xffu);
    }

    struct m2a_cmdbuf *cb2 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb2) == M2A_OK);

    uint64_t iova16 = 0ULL, span16 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb2, big_bo, 16ULL, 131072ULL - 16ULL, &iova16, &span16) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova16 & 0x3fULL, 0ULL);
    M2A_ASSERT_EQ_U64(span16, M2A_A7XX_UBO_MAX_STAGE_BYTES);

    uint64_t iova80 = 0ULL, span80 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb2, big_bo, 80ULL, 131072ULL - 80ULL, &iova80, &span80) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova80, iova16 + 64ULL);
    M2A_ASSERT_EQ_U64(span80, M2A_A7XX_UBO_MAX_STAGE_BYTES);

    uint64_t iova144 = 0ULL, span144 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb2, big_bo, 144ULL, 131072ULL - 144ULL, &iova144, &span144) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova144, iova16 + 128ULL);

    uint64_t iova32720 = 0ULL, span32720 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb2, big_bo, 32720ULL, 131072ULL - 32720ULL, &iova32720, &span32720) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova32720, iova16 + 32704ULL);

    uint64_t iova32 = 0ULL, span32 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_stage_aligned_ubo(cb2, big_bo, 32ULL, 131072ULL - 32ULL, &iova32, &span32) == M2A_OK);
    M2A_ASSERT_EQ_U64(iova32 & 0x3fULL, 0ULL);
    M2A_ASSERT(iova32 != iova16 && iova32 != iova16 + 16ULL);

    uint8_t big_upd[64];
    for (uint32_t i = 0u; i < 64u; i++) {
        big_upd[i] = (uint8_t)(0x55u ^ i);
    }
    memcpy(big + 80u, big_upd, sizeof(big_upd));

    struct m2a_bo *ib_bo2 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 256ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &ib_bo2) == M2A_OK);
    struct m2a_cs ib_cs2;
    M2A_ASSERT(m2a_cs_init(&ib_cs2, ib_bo2) == M2A_OK);
    a7xx_emit_nop(&ib_cs2, 0u);
    m2a_bo_sync_cache(ib_bo2, 0ULL, 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb2, ib_bo2, m2a_cs_dwords(&ib_cs2)) == M2A_OK);
    m2a_bo_release(ib_bo2);

    M2A_ASSERT(m2a_cmdbuf_commit(cb2, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb2, UINT64_MAX) == M2A_OK);

    const uint8_t *staged80 = spy_ptr_for_iova(&spy, iova80, 64ULL);
    M2A_ASSERT(staged80 != NULL);
    M2A_ASSERT(memcmp(staged80, big_upd, sizeof(big_upd)) == 0);

    m2a_cmdbuf_release(cb2);
    m2a_bo_release(big_bo);

    m2a_cmdbuf_release(cb);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
    pthread_mutex_destroy(&spy.lock);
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
    struct m2a_cs rp_cs = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs f16_cs = {f16_words, f16_words, f16_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs a8_cs = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs srgb_cs = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs dyn_cs = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs p5551_cs = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs rg16_cs = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs bcs = {bin_words, bin_words, bin_words + 32768u, NULL, NULL, NULL};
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
    /* 0 per-tile WFIs on non-fb-fetch + 2 RP-level WFIs (Turnip single-WFI begin_flush + binning; end WFI deferred). */
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(bin_words, bdw, M2A_CP_WAIT_FOR_IDLE), 2u);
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
    struct m2a_cs c16 = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs s16 = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs dcs = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs bcs = {rp_words, rp_words, rp_words + 4096u, NULL, NULL, NULL};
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
    struct m2a_cs cs_def = {words, words, words + 32768u, NULL, NULL, NULL};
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
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(words, dw, M2A_CP_SET_VISIBILITY_OVERRIDE, 0x1u, 0x1u), 1u);

    /* 2. Explicit force_hw_binning = true keeps VSC binning active. */
    memset(words, 0, 32768u * sizeof(uint32_t));
    struct m2a_cs cs_bin = {words, words, words + 32768u, NULL, NULL, NULL};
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
                      1u);
    M2A_ASSERT(gmem_cs_count_pkt7(ib_words, ib_dw, M2A_CP_WAIT_FOR_IDLE) >= 1u);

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
    /* Consecutive GMEM fb=1 draws rely on HW FLUSH_PER_OVERLAP -> 0 SW CCU/UCHE barriers. */
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    const uint32_t *dcs_words = (const uint32_t *)m2a_bo_cpu_map(enc->draw_cs_bo);
    uint32_t dcs_dw = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(dcs_words, dcs_dw, M2A_CP_EVENT_WRITE7,
                                             M2A_CP_EVENT_WRITE7_0_EVENT__MASK,
                                             M2A_VGT_CACHE_INVALIDATE7),
                      0u);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(dcs_words, dcs_dw, M2A_CP_EVENT_WRITE7,
                                             M2A_CP_EVENT_WRITE7_0_EVENT__MASK,
                                             M2A_VGT_CCU_CLEAN_COLOR),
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

static void test_p2_multi_ib_native_and_overflow_coalesce(void) {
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

    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_BGRA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = 128u;
    td.height = 128u;
    td.mip_levels = 1u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, chip) == M2A_OK);
    struct m2a_bo *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, true, &rt_bo) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    for (uint32_t i = 0u; i < 8u; i++) {
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 128u;
        rp.height = 128u;
        rp.color_count = 1u;
        rp.colors[0].bo = rt_bo;
        rp.colors[0].layout = &rt_l;
        rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR;
        rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.colors[0].samples = 1u;
        rp.chip = chip;
        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        M2A_ASSERT(enc->use_gmem);
        M2A_ASSERT(enc->vsc_bo == NULL);
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    }
    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb), 8ULL);
    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    M2A_ASSERT(!m2a_cmdbuf_did_coalesce(cb));
    M2A_ASSERT_EQ_U64(m2a_fake_a750_last_submit_ib_count(fctx), 1ULL);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_cmdbuf_release(cb);

    /* Overflow (> M2A_MAX_NATIVE_IBS = 128) still falls back to coalescing safely. */
    struct m2a_bo *nop_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &nop_bo) == M2A_OK);
    struct m2a_cs ncs;
    M2A_ASSERT(m2a_cs_init(&ncs, nop_bo) == M2A_OK);
    a7xx_emit_thread_control_ex(&ncs, M2A_CP_SET_THREAD_BR, false, true);
    a7xx_emit_wait_for_idle(&ncs);
    m2a_bo_sync_cache(nop_bo, 0ULL, (uint64_t)m2a_cs_dwords(&ncs) * 4ULL, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb_over = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_over) == M2A_OK);
    uint32_t over_cnt = M2A_MAX_NATIVE_IBS + 2u;
    for (uint32_t i = 0u; i < over_cnt; i++) {
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb_over, nop_bo, m2a_cs_dwords(&ncs)) == M2A_OK);
    }
    M2A_ASSERT_EQ_U64(m2a_cmdbuf_ib_count(cb_over), over_cnt);
    M2A_ASSERT(m2a_cmdbuf_commit(cb_over, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb_over, UINT64_MAX) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_did_coalesce(cb_over));
    M2A_ASSERT_EQ_U64(m2a_fake_a750_last_submit_ib_count(fctx), 1ULL);
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb_over);
    m2a_bo_release(nop_bo);
    m2a_bo_release(rt_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p2_gmem_direct_small_load_and_ds_dontcare(void) {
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

    /* 1. <512x512 tiled target with LoadActionLoad routes to GMEM Direct (no binning). */
    struct a7xx_tex_desc ctd;
    memset(&ctd, 0, sizeof(ctd));
    ctd.format = M2A_FMT_BGRA8_UNORM;
    ctd.type = A7XX_TEX_TYPE_2D;
    ctd.width = 256u;
    ctd.height = 256u;
    ctd.mip_levels = 1u;
    ctd.array_layers = 1u;
    ctd.samples = 1u;
    ctd.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout c_l;
    M2A_ASSERT(a7xx_tex_layout_init(&c_l, &ctd, chip) == M2A_OK);
    M2A_ASSERT(c_l.tile_mode != A7XX_TILE_LINEAR);

    struct a7xx_tex_desc dtd = ctd;
    dtd.format = M2A_FMT_D32_FLOAT_S8_UINT;
    dtd.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout ds_l;
    M2A_ASSERT(a7xx_tex_layout_init(&ds_l, &dtd, chip) == M2A_OK);

    struct m2a_bo *c_bo = NULL;
    struct m2a_bo *ds_bo = NULL;
    struct m2a_bo *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, c_l.total_size, M2A_BO_GPU_READ_WRITE, false, &c_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, ds_l.total_size, M2A_BO_GPU_READ_WRITE, false, &ds_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 262144ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 256u;
    pass.height = 256u;
    pass.color_count = 1u;
    pass.colors[0].bo = c_bo;
    pass.colors[0].layout = &c_l;
    pass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[0].load_op = A7XX_LOAD_LOAD;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.colors[0].samples = 1u;
    pass.has_ds = true;
    pass.ds.bo = ds_bo;
    pass.ds.layout = &ds_l;
    pass.ds.format = M2A_FMT_D32_FLOAT_S8_UINT;
    pass.ds.depth_load_op = A7XX_LOAD_CLEAR;
    pass.ds.stencil_load_op = A7XX_LOAD_CLEAR;
    pass.ds.store_op = A7XX_STORE_STORE;
    pass.ds.separate_ds_store_ops = true;
    pass.ds.depth_store_op = A7XX_STORE_STORE;
    pass.ds.stencil_store_op = A7XX_STORE_DONT_CARE;
    pass.ds.clear_depth = 1.0f;
    pass.ds.samples = 1u;
    pass.mode_pref = A7XX_RP_MODE_AUTO;
    pass.chip = chip;

    bool use_gmem = false;
    struct a7xx_gmem_config gcfg;
    M2A_ASSERT(a7xx_render_plan_gmem(&pass, chip, &use_gmem, &gcfg) == M2A_OK);
    M2A_ASSERT(use_gmem);

    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    pass.cs = &cs;
    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &pass, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    M2A_ASSERT(enc->vsc_bo == NULL);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    const uint32_t *ib_w = (const uint32_t *)m2a_bo_cpu_map(ib_bo);
    uint32_t ib_dw = m2a_cs_dwords(&cs);
    /* Color (buf 0) and Depth (buf 8) resolved; Stencil (buf 9, STORE_DONT_CARE) skipped! */
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_w, ib_dw, M2A_REG_A7XX_RB_BLIT_INFO, 0u));
    M2A_ASSERT(gmem_cs_has_pkt4_val(ib_w, ib_dw, M2A_REG_A7XX_RB_BLIT_INFO,
                                    0u | (1u << 2) | (1u << 3) | (8u << 12)));
    M2A_ASSERT(!gmem_cs_has_pkt4_val(ib_w, ib_dw, M2A_REG_A7XX_RB_BLIT_INFO,
                                     0u | (1u << 2) | (1u << 3) | (9u << 12)));

    /* 2. Linear target whose alloc_size only covers height=85 (not aligned 88) falls back to SYSMEM. */
    struct a7xx_tex_desc oob_td = {
        .format = M2A_FMT_BGRA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 96u, .height = 85u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_LINEAR | M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout oob_l;
    M2A_ASSERT(a7xx_tex_layout_init(&oob_l, &oob_td, chip) == M2A_OK);
    struct m2a_bo *oob_bo = NULL;
    /* 96 * 4 = 384 B/row; 85 rows = 32,640 B <= 32,768 B, whereas aligned 88 rows = 33,792 B > 32,768 B. */
    M2A_ASSERT(m2a_bo_alloc(dev, 32768ULL, M2A_BO_GPU_READ_WRITE, false, &oob_bo) == M2A_OK);
    struct m2a_render_pass oob_pass;
    memset(&oob_pass, 0, sizeof(oob_pass));
    oob_pass.width = 96u;
    oob_pass.height = 85u;
    oob_pass.color_count = 1u;
    oob_pass.colors[0].bo = oob_bo;
    oob_pass.colors[0].layout = &oob_l;
    oob_pass.colors[0].format = M2A_FMT_BGRA8_UNORM;
    oob_pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    oob_pass.colors[0].store_op = A7XX_STORE_STORE;
    oob_pass.colors[0].samples = 1u;
    oob_pass.mode_pref = A7XX_RP_MODE_AUTO;
    oob_pass.chip = chip;
    bool oob_gmem = true;
    M2A_ASSERT(a7xx_render_plan_gmem(&oob_pass, chip, &oob_gmem, &gcfg) == M2A_OK);
    M2A_ASSERT(!oob_gmem);

    m2a_bo_release(oob_bo);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib_bo);
    m2a_bo_release(ds_bo);
    m2a_bo_release(c_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p3_bo_pool_lru_and_large_best_fit(void) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);

    struct m2a_device_config dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    dcfg.bo_pool_max_bytes = 32ULL * 1024ULL * 1024ULL;
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);

    /* 1. Fill pool with older 8 MiB BO + 20 MiB BO, then release 12 MiB BO pushing over 32 MiB.
     * Global LRU must evict the older 8 MiB BO first instead of the hot 20 MiB BO. */
    struct m2a_bo *b8 = NULL;
    struct m2a_bo *b20 = NULL;
    struct m2a_bo *b12 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 8ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, true, &b8) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 20ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, true, &b20) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 12ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, true, &b12) == M2A_OK);
    m2a_bo_release(b8);
    m2a_bo_release(b20);
    m2a_bo_release(b12);

    struct m2a_bo_pool_stats ps;
    memset(&ps, 0, sizeof(ps));
    m2a_bo_pool_get_stats(dev, &ps);
    M2A_ASSERT_EQ_U64(ps.evict_count, 1ULL);
    M2A_ASSERT_EQ_U64(ps.pooled_bytes, 32ULL * 1024ULL * 1024ULL);

    /* Re-allocating 20 MiB must be a pool hit (was not evicted!). */
    uint64_t hits_before = ps.hit_count;
    struct m2a_bo *b20_reuse = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 20ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, true, &b20_reuse) == M2A_OK);
    m2a_bo_pool_get_stats(dev, &ps);
    M2A_ASSERT_EQ_U64(ps.hit_count, hits_before + 1ULL);
    m2a_bo_release(b20_reuse);

    /* 2. >4 MiB best-fit reuse: 18 MiB request reuses pooled 20 MiB BO (<=25% slack). */
    struct m2a_bo *b18 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 18ULL * 1024ULL * 1024ULL, M2A_BO_GPU_READ_WRITE, true, &b18) == M2A_OK);
    M2A_ASSERT(b18->alloc_size >= 18ULL * 1024ULL * 1024ULL);
    m2a_bo_pool_get_stats(dev, &ps);
    M2A_ASSERT_EQ_U64(ps.hit_count, hits_before + 2ULL);
    m2a_bo_release(b18);

    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p3_deferred_sysmem_demotion_and_oob(void) {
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

    struct a7xx_tex_desc ctd;
    memset(&ctd, 0, sizeof(ctd));
    ctd.format = M2A_FMT_BGRA8_UNORM;
    ctd.type = A7XX_TEX_TYPE_2D;
    ctd.width = 512u;
    ctd.height = 512u;
    ctd.mip_levels = 1u;
    ctd.array_layers = 1u;
    ctd.samples = 1u;
    ctd.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout c_l;
    M2A_ASSERT(a7xx_tex_layout_init(&c_l, &ctd, chip) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL, *ib_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, c_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 262144ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, false, &ib_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_fbfetch_bindless_bin, sizeof(fs_fbfetch_bindless_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_fbfetch_bindless_bin), M2A_CACHE_CLEAN);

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
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);

    /* Case 1: 1-draw AUTO tiled DONT_CARE + STORE no-DS pass demotes to Direct SYSMEM! */
    struct m2a_cs cs;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 512u;
    rp.height = 512u;
    rp.color_count = 1u;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].layout = &c_l;
    rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_DONT_CARE;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[0].samples = 1u;
    rp.mode_pref = A7XX_RP_MODE_AUTO;
    rp.chip = chip;
    rp.cs = &cs;

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_can_demote_sysmem(enc));
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

    const uint32_t *ib_w = (const uint32_t *)m2a_bo_cpu_map(ib_bo);
    uint32_t ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_DIRECT_RENDER) == 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM) == 0u);

    /* Case 2: Small (<1.5M px) 6-draw AUTO tiled pass demotes; large (>=1.5M px) <=2 demotes, >2 stays GMEM. */
    rp.width = 256u;
    rp.height = 256u;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    for (uint32_t d = 0u; d < 6u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_OK);
    M2A_ASSERT(a7xx_render_can_demote_sysmem(enc));
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_DIRECT_RENDER) == 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM) == 0u);

    struct a7xx_tex_desc ltd;
    memset(&ltd, 0, sizeof(ltd));
    ltd.format = M2A_FMT_BGRA8_UNORM;
    ltd.type = A7XX_TEX_TYPE_2D;
    ltd.width = 1600u;
    ltd.height = 1000u;
    ltd.mip_levels = 1u;
    ltd.array_layers = 1u;
    ltd.samples = 1u;
    ltd.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout large_l;
    M2A_ASSERT(a7xx_tex_layout_init(&large_l, &ltd, chip) == M2A_OK);
    struct m2a_bo *large_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, large_l.total_size, M2A_BO_GPU_READ_WRITE, false, &large_bo) == M2A_OK);
    rp.width = 1600u;
    rp.height = 1000u;
    rp.colors[0].bo = large_bo;
    rp.colors[0].layout = &large_l;

    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_OK);
    M2A_ASSERT(a7xx_render_can_demote_sysmem(enc));
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_DIRECT_RENDER) == 1u);

    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    for (uint32_t d = 0u; d < 2u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_DRAWS);
    M2A_ASSERT(!a7xx_render_can_demote_sysmem(enc));
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_DIRECT_RENDER) == 0u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM) >= 1u);
    m2a_bo_release(large_bo);
    rp.width = 512u;
    rp.height = 512u;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].layout = &c_l;

    /* Case 3: LoadActionLoad demotes cleanly; FORCE_GMEM/has_ds/fb_fetch report expected reasons. */
    rp.colors[0].load_op = A7XX_LOAD_LOAD;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_OK);
    M2A_ASSERT(a7xx_render_can_demote_sysmem(enc));
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_DIRECT_RENDER) == 1u);

    rp.uses_fb_fetch = true;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    for (uint32_t d = 0u; d < 97u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_FB_FETCH);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    rp.uses_fb_fetch = false;

    rp.has_ds = true;
    rp.ds.bo = rt_bo;
    rp.ds.layout = &c_l;
    rp.ds.format = M2A_FMT_D32_FLOAT;
    rp.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
    rp.ds.depth_store_op = A7XX_STORE_DONT_CARE;
    rp.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    rp.ds.stencil_store_op = A7XX_STORE_DONT_CARE;
    rp.ds.separate_ds_store_ops = true;
    rp.ds.samples = 1u;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_HAS_DS);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    rp.has_ds = false;

    /* Case 5: 0-draw LOAD_CLEAR + STORE_STORE tiled pass demotes to Direct SYSMEM (2D clear). */
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT(enc->use_gmem);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_OK);
    M2A_ASSERT(a7xx_render_can_demote_sysmem(enc));
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_DIRECT_RENDER) == 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM) == 0u);

    /* Case 6: Memoryless attachment reports A7XX_DEMOTE_MSAA_MEMLESS. */
    rp.colors[0].bo = NULL;
    rp.colors[0].memoryless = true;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_MSAA_MEMLESS);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    rp.colors[0].memoryless = false;
    rp.colors[0].bo = rt_bo;

    /* Case A: Dead memoryless attachment (MRT1 unwritten, STORE_DONT_CARE) allows SYSMEM demotion. */
    rp.color_count = 2u;
    rp.colors[0].load_op = A7XX_LOAD_DONT_CARE;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[1].bo = NULL;
    rp.colors[1].layout = NULL;
    rp.colors[1].format = M2A_FMT_RGBA16_FLOAT;
    rp.colors[1].load_op = A7XX_LOAD_DONT_CARE;
    rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp.colors[1].samples = 1u;
    rp.colors[1].memoryless = true;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_OK);
    struct a7xx_rp_end_stats rp_stats;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &rp_stats) == M2A_OK);
    M2A_ASSERT(!rp_stats.used_gmem);
    ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_DIRECT_RENDER) == 1u);

    /* Case B: 0-draw memoryless-only discard pass is completely elided (0 PM4 dwords). */
    rp.color_count = 1u;
    rp.colors[0].bo = NULL;
    rp.colors[0].memoryless = true;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_DONT_CARE;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &rp_stats) == M2A_OK);
    M2A_ASSERT(rp_stats.noop_skipped);
    M2A_ASSERT(!rp_stats.used_gmem);
    M2A_ASSERT_EQ_U64(m2a_cs_dwords(&cs), 0u);

    /* Case C: 1800x2880 fb_fetch with 2 dead memoryless attachments shrinks 35 -> 8 tiles & repacks fb_desc. */
    struct a7xx_tex_desc fb_td;
    memset(&fb_td, 0, sizeof(fb_td));
    fb_td.format = M2A_FMT_BGRA8_UNORM;
    fb_td.type = A7XX_TEX_TYPE_2D;
    fb_td.width = 1800u;
    fb_td.height = 2880u;
    fb_td.mip_levels = 1u;
    fb_td.array_layers = 1u;
    fb_td.samples = 1u;
    fb_td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    struct a7xx_tex_layout fb_l;
    M2A_ASSERT(a7xx_tex_layout_init(&fb_l, &fb_td, chip) == M2A_OK);
    struct m2a_bo *fb_rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, fb_l.total_size, M2A_BO_GPU_READ_WRITE, false, &fb_rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc fb_pd = pd;
    fb_pd.mrt_count = 3u;
    fb_pd.mrt_formats[0] = M2A_FMT_BGRA8_UNORM;
    fb_pd.mrt_formats[1] = M2A_FMT_RGBA16_FLOAT;
    fb_pd.mrt_formats[2] = M2A_FMT_R32_FLOAT;
    fb_pd.fs.uses_fb_fetch = true;
    fb_pd.fs.fbfetch_mrt_mask = 0x1u;
    struct a7xx_graphics_pipeline fb_pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&fb_pipe, &fb_pd) == M2A_OK);
    M2A_ASSERT_EQ_U64(fb_pipe.written_mrt_mask, 0x1u);

    struct m2a_render_pass fb_rp;
    memset(&fb_rp, 0, sizeof(fb_rp));
    fb_rp.width = 1800u;
    fb_rp.height = 2880u;
    fb_rp.color_count = 3u;
    fb_rp.colors[0].bo = fb_rt_bo;
    fb_rp.colors[0].layout = &fb_l;
    fb_rp.colors[0].format = M2A_FMT_BGRA8_UNORM;
    fb_rp.colors[0].load_op = A7XX_LOAD_DONT_CARE;
    fb_rp.colors[0].store_op = A7XX_STORE_STORE;
    fb_rp.colors[0].samples = 1u;
    fb_rp.colors[1].format = M2A_FMT_RGBA16_FLOAT;
    fb_rp.colors[1].load_op = A7XX_LOAD_DONT_CARE;
    fb_rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    fb_rp.colors[1].samples = 1u;
    fb_rp.colors[1].memoryless = true;
    fb_rp.colors[2].format = M2A_FMT_R32_FLOAT;
    fb_rp.colors[2].load_op = A7XX_LOAD_DONT_CARE;
    fb_rp.colors[2].store_op = A7XX_STORE_DONT_CARE;
    fb_rp.colors[2].samples = 1u;
    fb_rp.colors[2].memoryless = true;
    fb_rp.uses_fb_fetch = true;
    fb_rp.mode_pref = A7XX_RP_MODE_AUTO;
    fb_rp.chip = chip;
    fb_rp.cs = &cs;

    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &fb_rp, &enc) == M2A_OK);
    M2A_ASSERT_EQ_U64(enc->gmem.nbins, 35u);
    a7xx_render_bind_pipeline(enc, &fb_pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    for (uint32_t d = 0u; d < 25u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    M2A_ASSERT(enc->fb_desc_bo != NULL);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_FB_FETCH);
    const uint32_t *fb_desc_w =
        (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->fb_desc_bo) + enc->fb_desc_off);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &rp_stats) == M2A_OK);
    M2A_ASSERT(rp_stats.used_gmem);
    M2A_ASSERT_EQ_U64(rp_stats.orig_nbins, 35u);
    M2A_ASSERT_EQ_U64(rp_stats.final_nbins, 8u);
    M2A_ASSERT_EQ_U64(rp_stats.pruned_memless_count, 2u);
    M2A_ASSERT_EQ_U64(((fb_desc_w[2] >> 7) & 0x3fffffu), 480u * 4u);
    M2A_ASSERT_EQ_U64(fb_desc_w[16 + 4], 0u);
    M2A_ASSERT_EQ_U64(fb_desc_w[32 + 4], 0u);

    /* Case D: Small (<1.5M px) single-live-MRT AUTO fb_fetch (<=96 draws, <=8 fb_fetch draws) demotes to SYSMEM,
     * repacks SYSMEM fb_desc, and uses FLUSH_PER_OVERLAP (gid=10 M2A_A7XX_DS_ALL) with 0 SW barriers;
     * >=1.5M px (1800x2880), 2 live MRTs, or >8 fb_fetch draws stay in GMEM (A7XX_DEMOTE_FB_FETCH). */
    struct a7xx_tex_desc fb_sm_td = fb_td;
    fb_sm_td.width = 512u;
    fb_sm_td.height = 512u;
    struct a7xx_tex_layout fb_sm_l;
    M2A_ASSERT(a7xx_tex_layout_init(&fb_sm_l, &fb_sm_td, chip) == M2A_OK);
    struct m2a_render_pass fb_sm_rp = fb_rp;
    fb_sm_rp.width = 512u;
    fb_sm_rp.height = 512u;
    fb_sm_rp.colors[0].layout = &fb_sm_l;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &fb_sm_rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &fb_pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_OK);
    M2A_ASSERT(enc->fb_desc_bo != NULL);
    const uint32_t *dcs_d_w = (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->draw_cs_bo) + enc->draw_cs_off);
    uint32_t dcs_d_dw = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_d_w, dcs_d_dw, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_d_w, dcs_d_dw, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_d_w, dcs_d_dw, M2A_VGT_CACHE_FLUSH7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_d_w, dcs_d_dw, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_d_w, dcs_d_dw, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    fb_desc_w =
        (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->fb_desc_bo) + enc->fb_desc_off);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &rp_stats) == M2A_OK);
    M2A_ASSERT(!rp_stats.used_gmem);
    M2A_ASSERT_EQ_U64(rp_stats.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(rp_stats.fb_war_barriers, 0ULL);
    M2A_ASSERT((fb_desc_w[0] & 0x3u) != A7XX_TILE_2);
    ib_dw = m2a_cs_dwords(&cs);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_DIRECT_RENDER) == 1u);
    M2A_ASSERT(gmem_cs_count_pkt7_val(ib_w, ib_dw, M2A_CP_SET_MARKER, 0xffu,
                                      M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM) == 0u);

    /* Sub-check (GPU v2): 1800x2880 single-live-MRT AUTO fb_fetch with 28 draws (2 fb_fetch draws)
     * now ALSO stays in GMEM (A7XX_DEMOTE_FB_FETCH) alongside 58 draws (3 fb_fetch). */
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &fb_rp, &enc) == M2A_OK);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_pipeline(enc, &pipe);
    for (uint32_t d = 0u; d < 26u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    a7xx_render_bind_pipeline(enc, &fb_pipe);
    for (uint32_t d = 0u; d < 2u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_FB_FETCH);
    M2A_ASSERT(!enc->fbfetch_demote_possible);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &rp_stats) == M2A_OK);
    M2A_ASSERT(rp_stats.used_gmem);

    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &fb_rp, &enc) == M2A_OK);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_pipeline(enc, &pipe);
    for (uint32_t d = 0u; d < 55u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    a7xx_render_bind_pipeline(enc, &fb_pipe);
    for (uint32_t d = 0u; d < 3u; d++) {
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    }
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_FB_FETCH);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &rp_stats) == M2A_OK);
    M2A_ASSERT(rp_stats.used_gmem);

    fb_rp.color_count = 2u;
    fb_rp.colors[1].memoryless = false;
    fb_rp.colors[1].bo = fb_rt_bo;
    fb_rp.colors[1].layout = &fb_l;
    fb_rp.colors[1].format = M2A_FMT_BGRA8_UNORM;
    fb_rp.colors[1].store_op = A7XX_STORE_STORE;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &fb_rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &fb_pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    const uint32_t *dcs_2_w = (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->draw_cs_bo) + enc->draw_cs_off);
    uint32_t dcs_2_dw = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_2_w, dcs_2_dw, M2A_VGT_CACHE_FLUSH7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_2_w, dcs_2_dw, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_FB_FETCH);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &rp_stats) == M2A_OK);
    M2A_ASSERT(rp_stats.used_gmem);

    /* Sub-check: 1 backed + 1 live memoryless (w=3, r=3) clears fbfetch_demote_possible on draw 0
     * and emits 0 M2A_VGT_CACHE_FLUSH7 across back-to-back draws. */
    struct a7xx_graphics_pipeline_desc fb2_pd = fb_pd;
    fb2_pd.mrt_count = 2u;
    fb2_pd.fs.mrt_regid[1] = fb2_pd.fs.mrt_regid[0];
    fb2_pd.fs.fbfetch_mrt_mask = 0x3u;
    struct a7xx_graphics_pipeline fb2_pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&fb2_pipe, &fb2_pd) == M2A_OK);
    M2A_ASSERT_EQ_U64(fb2_pipe.written_mrt_mask, 0x3u);
    struct a7xx_blend_desc fb2_bd = bd;
    fb2_bd.mrt_count = 2u;
    fb2_bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso fb2_blend;
    M2A_ASSERT(a7xx_blend_cso_bake(&fb2_blend, &fb2_bd) == M2A_OK);
    fb_rp.colors[1].memoryless = true;
    fb_rp.colors[1].bo = NULL;
    fb_rp.colors[1].layout = NULL;
    fb_rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    M2A_ASSERT(m2a_cs_init(&cs, ib_bo) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_begin(cb, &fb_rp, &enc) == M2A_OK);
    M2A_ASSERT(enc->fbfetch_demote_possible);
    a7xx_render_bind_pipeline(enc, &fb2_pipe);
    a7xx_render_bind_blend(enc, &fb2_blend);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    M2A_ASSERT(!enc->fbfetch_demote_possible);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    const uint32_t *dcs_m_w = (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->draw_cs_bo) + enc->draw_cs_off);
    uint32_t dcs_m_dw = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_m_w, dcs_m_dw, M2A_VGT_CACHE_FLUSH7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_m_w, dcs_m_dw, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT(a7xx_render_demote_reason(enc) == A7XX_DEMOTE_MSAA_MEMLESS);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &rp_stats) == M2A_OK);
    M2A_ASSERT(rp_stats.used_gmem);
    m2a_bo_release(fb_rt_bo);

    memset(&rp.colors[1], 0, sizeof(rp.colors[1]));
    rp.color_count = 1u;
    rp.colors[0].memoryless = false;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].store_op = A7XX_STORE_STORE;

    /* Case 4: Linear resolve_bo OOB falls back to SYSMEM + raw linear blit OOB rejected. */
    struct m2a_bo *small_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE, false, &small_bo) == M2A_OK);
    struct m2a_blit_op oob_blit;
    memset(&oob_blit, 0, sizeof(oob_blit));
    oob_blit.kind = A7XX_BLIT_CLEAR_COLOR;
    oob_blit.chip = chip;
    oob_blit.dst_bo = small_bo;
    oob_blit.dst_offset = 0ULL;
    oob_blit.dst_format = M2A_FMT_BGRA8_UNORM;
    oob_blit.dst_pitch = 1024u;
    oob_blit.width = 256u;
    oob_blit.height = 5u; /* 4*1024 + 256*4 = 5120 > 4096 */
    M2A_ASSERT(a7xx_blit_emit_cs(&cs, NULL, &oob_blit) == M2A_ERR_INVALID_ARG);

    m2a_bo_release(small_bo);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(ib_bo);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void check_p5vis3_war_barrier_and_rgb10a2_2d_ifmt(bool gen8) {
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    M2A_ASSERT((gen8 ? m2a_fake_a840_create : m2a_fake_a750_create)(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg = {0};
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, &dcfg, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    struct m2a_bo *rt_bo = NULL, *lin_src = NULL, *lin_dst = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_layout rt_l;
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 110592ULL, M2A_BO_GPU_READ_WRITE, false, &lin_src) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 110592ULL, M2A_BO_GPU_READ_WRITE, false, &lin_dst) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRISTRIP;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
    pd.chip = chip;

    struct a7xx_graphics_pipeline pipe_nofb, pipe_fb;
    pd.fs.uses_fb_fetch = false;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_nofb, &pd) == M2A_OK);
    pd.fs.uses_fb_fetch = true;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb, &pd) == M2A_OK);

    struct a7xx_rasterizer_cso rast_cso;
    struct a7xx_blend_cso blend_cso;
    struct a7xx_depth_stencil_cso ds_cso;
    struct a7xx_viewport_scissor_cso vp_cso;
    struct a7xx_vertex_input_cso vi_cso;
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
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast_cso, &rd) == M2A_OK);
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u;
    rp.height = 64u;
    rp.color_count = 1u;
    rp.colors[0].bo = rt_bo;
    rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.uses_fb_fetch = true;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.chip = chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_rasterizer(enc, &rast_cso);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp_cso);

    /* Draw 0 (fb=0) -> Draw 1 (fb=1) -> Draw 2 (fb=0 WAR write): pure GMEM emits 0 RAW/WAR WFIs,
     * keeping Draw 0 at NO_FLUSH and emitting gid=10 FLUSH_PER_OVERLAP on WAR Draw 2. */
    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 4u, 1u, 0u, 0u);

    a7xx_render_bind_pipeline(enc, &pipe_fb);
    a7xx_render_draw(enc, 4u, 1u, 0u, 0u);
    uint32_t dw_after_d1 = m2a_cs_dwords(&enc->draw_cs);

    a7xx_render_bind_pipeline(enc, &pipe_nofb);
    a7xx_render_draw(enc, 4u, 1u, 0u, 0u);
    const uint32_t *dcs_w = (const uint32_t *)m2a_bo_cpu_map(enc->draw_cs_bo);
    uint32_t dw_after_d2 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w, dw_after_d2, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w, dw_after_d2, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w, dw_after_d2, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w, dw_after_d2, M2A_CP_WAIT_MEM_WRITES), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w, dw_after_d1, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w, dw_after_d2, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT(cs_has_set_draw_state_gid(dcs_w + dw_after_d1, dw_after_d2 - dw_after_d1, 10u, M2A_A7XX_DS_GMEM));
    const struct adreno_gen_ops *exp_gen = gen8 ? m2a_a8xx_gen_ops() : m2a_a7xx_gen_ops();
    M2A_ASSERT(enc->state_cs.gen == exp_gen && enc->draw_cs.gen == exp_gen);
    {
        uint64_t state_base = enc->state_cs_bo->iova + enc->state_cs_off;
        uint64_t ov = enc->gmem_overlap_state_iova;
        M2A_ASSERT(ov >= state_base && !(ov & 3u));
        uint64_t off = (ov - state_base) / 4u;
        M2A_ASSERT(off + 2u <= m2a_cs_dwords(&enc->state_cs));
        uint32_t sc_reg = gen8 ? M2A_A8XX_XML_GRAS_SC_CNTL : M2A_REG_A7XX_GRAS_SC_CNTL;
        uint32_t sc = 0;
        M2A_ASSERT(gmem_cs_find_pkt4(enc->state_cs.start + off, 2u, sc_reg, &sc));
        M2A_ASSERT_EQ_U64(sc, (3u << 3) | (gen8 ? 0u : 2u));
    }
    if (gen8) {
        M2A_ASSERT(enc->fb_desc_bo != NULL);
        const uint8_t *base = m2a_bo_cpu_map(enc->fb_desc_bo);
        M2A_ASSERT(base != NULL);
        const uint32_t *fb = (const uint32_t *)(base + enc->fb_desc_off);
        M2A_ASSERT_EQ_U64(fb[0] | ((uint64_t)(fb[1] & 0x1ffffu) << 32),
                          enc->gmem.attach_gmem_offsets[0]);
        M2A_ASSERT_EQ_U64((fb[1] >> 17) & 7u, A7XX_TEX_TYPE_2D);
        M2A_ASSERT_EQ_U64(fb[3] & 0xffu, 0x62u);
        M2A_ASSERT_EQ_U64(fb[4] & 3u, A7XX_TILE_2);
        M2A_ASSERT_EQ_U64(fb[6] & 0xffffffu, enc->gmem.bin_w * 8u * 8u);
    }
    struct a7xx_rp_end_stats end_st_5366;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &end_st_5366) == M2A_OK);
    M2A_ASSERT_EQ_U64(end_st_5366.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(end_st_5366.fb_war_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(end_st_5366.gmem_nf_draws, 1ULL);
    M2A_ASSERT_EQ_U64(end_st_5366.gmem_ov_draws, 1ULL);

    /* RGB10A2_UNORM linear->linear 2D blit: RB_2D_BLIT_CNTL.ifmt=3 (FLOAT16), SP_2D_DST_FORMAT=98. */
    struct m2a_bo *blit_cs_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED,
                            true, &blit_cs_bo) == M2A_OK);
    struct m2a_cs bcs;
    M2A_ASSERT(m2a_cs_init(&bcs, blit_cs_bo) == M2A_OK);
    struct m2a_blit_op bop;
    memset(&bop, 0, sizeof(bop));
    bop.kind = A7XX_BLIT_COPY_TEX;
    bop.chip = chip;
    bop.cs = &bcs;
    bop.src_bo = lin_src;
    bop.src_format = M2A_FMT_RGB10A2_UNORM;
    bop.src_pitch = 768u;
    bop.dst_bo = lin_dst;
    bop.dst_format = M2A_FMT_RGB10A2_UNORM;
    bop.dst_pitch = 768u;
    bop.width = 138u;
    bop.height = 138u;
    bop.flush_after = true;
    a7xx_hw_emit_blit(cb, &bop);

    const uint32_t *bw = (const uint32_t *)m2a_bo_cpu_map(blit_cs_bo);
    uint32_t bdw = m2a_cs_dwords(&bcs);
    uint32_t rb_blit_cntl = 0u, sp_dst_fmt = 0u;
    M2A_ASSERT(gmem_cs_find_pkt4(bw, bdw, M2A_REG_A7XX_RB_2D_BLIT_CNTL, &rb_blit_cntl));
    M2A_ASSERT_EQ_U64((rb_blit_cntl >> 24) & 0x1fu, 3ULL);
    M2A_ASSERT(gmem_cs_find_pkt4(bw, bdw, M2A_REG_A7XX_SP_2D_DST_FORMAT, &sp_dst_fmt));
    M2A_ASSERT_EQ_U64((sp_dst_fmt >> 3) & 0xffu, 98ULL);
    m2a_bo_sync_cache(blit_cs_bo, 0ULL, (uint64_t)bdw * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, blit_cs_bo, bdw) == M2A_OK);

    M2A_ASSERT(m2a_cmdbuf_commit(cb, NULL) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_bo_release(blit_cs_bo);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(lin_dst);
    m2a_bo_release(lin_src);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p5vis3_war_barrier_and_rgb10a2_2d_ifmt(void) {
    check_p5vis3_war_barrier_and_rgb10a2_2d_ifmt(false);
}

static void test_a840_gmem_fbfetch_overlap(void) {
    check_p5vis3_war_barrier_and_rgb10a2_2d_ifmt(true);
}

static void test_linear_rgba16f_pitch_wrap_forces_sysmem(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    struct m2a_bo rt_bo;
    memset(&rt_bo, 0, sizeof(rt_bo));
    rt_bo.iova = 0x18000000ULL;
    rt_bo.alloc_size = 151552ULL; /* 136 rows * 1088 B = 147968 B aligned to 4K, NO BO tail OOB! */

    /* 1. Linear 136x136 RGBA16F with explicit_pitch=1088 (< align_up(136,16)*8 = 1152):
     * MUST reject GMEM in AUTO mode because RB_BLIT store writes 16-pixel-aligned rows and wraps. */
    struct a7xx_tex_desc td_wrap;
    memset(&td_wrap, 0, sizeof(td_wrap));
    td_wrap.format = M2A_FMT_RGBA16_FLOAT;
    td_wrap.type = A7XX_TEX_TYPE_2D;
    td_wrap.width = 136u;
    td_wrap.height = 136u;
    td_wrap.depth = 1u;
    td_wrap.mip_levels = 1u;
    td_wrap.array_layers = 1u;
    td_wrap.samples = 1u;
    td_wrap.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_LINEAR;
    td_wrap.explicit_pitch = 1088u;
    struct a7xx_tex_layout l_wrap;
    M2A_ASSERT(a7xx_tex_layout_init(&l_wrap, &td_wrap, &chip) == M2A_OK);

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 136u;
    pass.height = 136u;
    pass.color_count = 1u;
    pass.colors[0].bo = &rt_bo;
    pass.colors[0].layout = &l_wrap;
    pass.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    pass.colors[0].pitch = 1088u;
    pass.colors[0].load_op = A7XX_LOAD_CLEAR;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.colors[0].samples = 1u;
    pass.chip = &chip;
    pass.mode_pref = A7XX_RP_MODE_AUTO;
    pass.uses_fb_fetch = false; /* linear_gmem_store_oob still rejects GMEM even with WANT_GMEM */
    pass.force_hw_binning = true;

    bool use_gmem = true;
    struct a7xx_gmem_config cfg;
    M2A_ASSERT(a7xx_render_plan_gmem(&pass, &chip, &use_gmem, &cfg) == M2A_OK);
    M2A_ASSERT(!use_gmem);

    /* 2. With pitch=1152 (>= 144*8) and sufficient alloc_size, GMEM is permitted. */
    struct a7xx_tex_desc td_ok = td_wrap;
    td_ok.explicit_pitch = 1152u;
    struct a7xx_tex_layout l_ok;
    M2A_ASSERT(a7xx_tex_layout_init(&l_ok, &td_ok, &chip) == M2A_OK);
    rt_bo.alloc_size = 159744ULL; /* 136 * 1152 = 156672 -> page aligned */
    pass.colors[0].layout = &l_ok;
    pass.colors[0].pitch = 1152u;
    use_gmem = false;
    M2A_ASSERT(a7xx_render_plan_gmem(&pass, &chip, &use_gmem, &cfg) == M2A_OK);
    M2A_ASSERT(use_gmem);

    /* 3. Linear LOAD_LOAD with ay-aligned end_bytes > alloc_size MUST reject GMEM even with STORE_DONT_CARE. */
    struct a7xx_tex_desc td_load = td_ok;
    td_load.height = 133u; /* ay = align_up(133, 4) = 136 */
    struct a7xx_tex_layout l_load;
    M2A_ASSERT(a7xx_tex_layout_init(&l_load, &td_load, &chip) == M2A_OK);
    rt_bo.alloc_size = (uint64_t)133u * 1152ULL; /* < (136 - 1)*1152 + 1152 */
    pass.height = 133u;
    pass.colors[0].layout = &l_load;
    pass.colors[0].load_op = A7XX_LOAD_LOAD;
    pass.colors[0].store_op = A7XX_STORE_DONT_CARE;
    use_gmem = true;
    M2A_ASSERT(a7xx_render_plan_gmem(&pass, &chip, &use_gmem, &cfg) == M2A_OK);
    M2A_ASSERT(!use_gmem);
}

static bool cs_has_set_draw_state_gid(const uint32_t *words, uint32_t count,
                                      uint32_t gid, uint32_t enable_mask) {
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t pkt = words[i];
        if ((pkt & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            i += (pkt & 0x7fu);
        } else if ((pkt & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = pkt & 0x3fffu;
            uint32_t op = (pkt >> 16) & 0x7fu;
            if (op == M2A_CP_SET_DRAW_STATE) {
                for (uint32_t j = 1u; j + 2u <= n && i + j < count; j += 3u) {
                    uint32_t hdr = words[i + j];
                    uint32_t g = (hdr >> 24) & 0x1fu;
                    uint32_t mask = (hdr >> 20) & 0x7u;
                    if (g == gid && mask == enable_mask) {
                        return true;
                    }
                }
            }
            i += n;
        }
    }
    return false;
}

static void test_p5e_fbfetch_mrt_mask_per_mrt_barriers(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt0_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td, &chip) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd_w1, pd_fb0, pd_w0;
    memset(&pd_w1, 0, sizeof(pd_w1));
    fill_vs_pos_col_desc(&pd_w1.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_w1.fs, fs_bo, 0ULL);
    pd_w1.fs.mrt_regid[0] = M2A_A7XX_REG_INVALID;
    pd_w1.fs.mrt_regid[1] = 0u;
    pd_w1.prim_type = A7XX_PRIM_TRILIST;
    pd_w1.mrt_count = 2u;
    pd_w1.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd_w1.mrt_formats[1] = M2A_FMT_RGBA16_FLOAT;
    pd_w1.chip = &chip;

    pd_fb0 = pd_w1;
    pd_fb0.fs.mrt_regid[0] = 0u;
    pd_fb0.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd_fb0.fs.uses_fb_fetch = true;
    pd_fb0.fs.fbfetch_mrt_mask = 0x1u;

    pd_w0 = pd_w1;
    pd_w0.fs.mrt_regid[0] = 0u;
    pd_w0.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd_w0.fs.uses_fb_fetch = false;

    struct a7xx_graphics_pipeline pipe_w1, pipe_fb0, pipe_w0;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w1, &pd_w1) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb0, &pd_fb0) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w0, &pd_w0) == M2A_OK);
    M2A_ASSERT_EQ_U64(pipe_w1.written_mrt_mask, 0x2u);
    M2A_ASSERT_EQ_U64(pipe_fb0.fbfetch_mrt_mask, 0x1u);

    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u; rp.height = 64u; rp.color_count = 2u;
    rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[1].format = M2A_FMT_RGBA16_FLOAT;
    rp.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp.colors[1].memoryless = true;
    rp.uses_fb_fetch = true;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.chip = &chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);

    /* Pure GMEM (FORCE_GMEM, b39 surgical gid=10 WAR): 0 RAW/WAR WFIs,
     * Draw 2 (w1) non-conflicting stays NO_FLUSH, Draw 3 (w0) emits gid=10, Draw 4 (fb0) disables gid=10. */
    a7xx_render_bind_pipeline(enc, &pipe_w1);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc, &pipe_fb0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc, &pipe_w1);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_after_w1 = m2a_cs_dwords(&enc->draw_cs);
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_after_w0 = m2a_cs_dwords(&enc->draw_cs);
    a7xx_render_bind_pipeline(enc, &pipe_fb0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    const uint32_t *dcs_w = (const uint32_t *)m2a_bo_cpu_map(enc->draw_cs_bo);
    uint32_t dw_after_d5 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w, dw_after_d5, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w, dw_after_d5, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w, dw_after_d5, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT(!cs_has_set_draw_state_gid(dcs_w, dw_after_w1, 10u, M2A_A7XX_DS_GMEM));
    M2A_ASSERT(cs_has_set_draw_state_gid(dcs_w + dw_after_w1, dw_after_w0 - dw_after_w1, 10u, M2A_A7XX_DS_GMEM));

    struct a7xx_rp_end_stats st;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT_EQ_U64(st.fbfetch_mrt_mask, 0x1ULL);
    M2A_ASSERT_EQ_U64(st.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st.fb_war_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st.gmem_nf_draws, 2ULL);
    M2A_ASSERT_EQ_U64(st.gmem_ov_draws, 1ULL);
    m2a_cmdbuf_release(cb);

    /* Sub-check (r65 speculative GMEM DS_GMEM + r57 SYSMEM fallback): demotable AUTO emits
     * gid=10 with DS_GMEM only (ignored in SYSMEM, never DS_ALL), keeps 1 SYSMEM RAW barrier
     * for w0 -> fb0, elides RAW/WAR for consecutive fb0 -> fb0, and keeps 1 WAR WFI for fb0 -> w0. */
    struct m2a_cmdbuf *cb2 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb2) == M2A_OK);
    struct m2a_render_pass rp2 = rp;
    rp2.color_count = 1u;
    rp2.mode_pref = A7XX_RP_MODE_AUTO;
    rp2.uses_fb_fetch = true;
    rp2.chip = &chip;
    M2A_ASSERT(a7xx_render_pass_begin(cb2, &rp2, &enc) == M2A_OK);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    a7xx_render_bind_pipeline(enc, &pipe_fb0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_fb1 = m2a_cs_dwords(&enc->draw_cs);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_fb2 = m2a_cs_dwords(&enc->draw_cs);
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    const uint32_t *dcs_auto_w = (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->draw_cs_bo) + enc->draw_cs_off);
    uint32_t dw_auto_all = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT(cs_has_set_draw_state_gid(dcs_auto_w, dw_auto_all, 10u, M2A_A7XX_DS_GMEM));
    M2A_ASSERT(!cs_has_set_draw_state_gid(dcs_auto_w, dw_auto_all, 10u, M2A_A7XX_DS_ALL));
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_auto_w, dw_fb1, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_auto_w, dw_fb1, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_auto_w, dw_fb1, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_auto_w, dw_fb1, M2A_VGT_CACHE_FLUSH7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_auto_w + dw_fb1, dw_fb2 - dw_fb1, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_auto_w + dw_fb1, dw_fb2 - dw_fb1, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_auto_w + dw_fb1, dw_fb2 - dw_fb1, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(!st.used_gmem);
    M2A_ASSERT_EQ_U64(st.fb_raw_barriers, 1ULL);
    M2A_ASSERT_EQ_U64(st.fb_war_barriers, 1ULL);

    /* Sub-check B: lazy fb_fetch (pass->uses_fb_fetch=false) emits 1 catch-up SYSMEM RAW barrier
     * on w0 -> fb0, 0 on fb0 -> fb0, and 1 WAR WFI on fb0 -> w0. */
    rp2.uses_fb_fetch = false;
    M2A_ASSERT(a7xx_render_pass_begin(cb2, &rp2, &enc) == M2A_OK);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_l0 = m2a_cs_dwords(&enc->draw_cs);
    a7xx_render_bind_pipeline(enc, &pipe_fb0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_l1 = m2a_cs_dwords(&enc->draw_cs);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_l2 = m2a_cs_dwords(&enc->draw_cs);
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw_l3 = m2a_cs_dwords(&enc->draw_cs);
    const uint32_t *dcs_lazy_w = (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->draw_cs_bo) + enc->draw_cs_off);
    M2A_ASSERT(!cs_has_set_draw_state_gid(dcs_lazy_w, dw_l3, 10u, M2A_A7XX_DS_GMEM));
    M2A_ASSERT(!cs_has_set_draw_state_gid(dcs_lazy_w, dw_l3, 10u, M2A_A7XX_DS_ALL));
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_lazy_w + dw_l0, dw_l1 - dw_l0, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_lazy_w + dw_l0, dw_l1 - dw_l0, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_lazy_w + dw_l0, dw_l1 - dw_l0, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_lazy_w + dw_l0, dw_l1 - dw_l0, M2A_VGT_CACHE_FLUSH7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_lazy_w + dw_l1, dw_l2 - dw_l1, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_lazy_w + dw_l2, dw_l3 - dw_l2, M2A_CP_WAIT_FOR_IDLE), 1ULL);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(!st.used_gmem);
    M2A_ASSERT_EQ_U64(st.fb_raw_barriers, 1ULL);
    M2A_ASSERT_EQ_U64(st.fb_war_barriers, 1ULL);

    m2a_cmdbuf_release(cb2);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p5g_auto_hw_binning_with_dead_memless_pruning_and_cached_vsc(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    m2a_bo_sync_cache(vs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 1800u, .height = 2880u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout rt0_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.fs.mrt_regid[0] = 0u;
    pd.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 2u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.mrt_formats[1] = M2A_FMT_RGBA16_FLOAT;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    /* Case 1 & 2: 2 back-to-back 16-draw passes reuse same cached q->vsc_bo and prune dead memless MRT1. */
    struct m2a_bo *vsc0 = NULL, *vsc1 = NULL;
    uint32_t *ib_words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(ib_words != NULL);
    for (uint32_t iter = 0u; iter < 2u; iter++) {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 2u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.colors[1].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
        rp.colors[1].memoryless = true;
        rp.auto_hw_binning = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        if (iter == 0u) {
            rp.cs = &ext_cs;
        }

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        for (uint32_t d = 0u; d < 16u; d++) {
            a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        }
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.used_hw_binning);
        M2A_ASSERT(st.pruned_memless_count == 1u);
        M2A_ASSERT(st.final_nbins < st.orig_nbins && st.final_nbins >= 8u);
        if (iter == 0u) {
            uint32_t dw = m2a_cs_dwords(&ext_cs);
            M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_words, dw, M2A_CP_SET_BIN_DATA5_OFFSET),
                              st.final_nbins);
            M2A_ASSERT(gmem_cs_has_pkt4(ib_words, dw, M2A_REG_A7XX_VSC_BIN_SIZE));
        }

        struct m2a_bo *cur_vsc = NULL;
        M2A_ASSERT(m2a_queue_acquire_vsc_bo(q, 4096ULL, &cur_vsc) == M2A_OK && cur_vsc != NULL);
        if (iter == 0u) {
            vsc0 = cur_vsc;
        } else {
            vsc1 = cur_vsc;
        }
        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }
    M2A_ASSERT(vsc0 != NULL && vsc0 == vsc1);
    m2a_bo_release(vsc0);
    m2a_bo_release(vsc1);

    /* Case 3: 1-draw pass with auto_hw_binning skips VSC HW binning. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 1u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.auto_hw_binning = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;
        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && !st.used_hw_binning);
        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_words, dw, M2A_CP_SET_BIN_DATA5_OFFSET), 0u);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_VISIBILITY_OVERRIDE, 0x1u, 0x1u),
                          1u);
        m2a_cmdbuf_release(cb);
    }
    free(ib_words);

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_vsc_empty_bin_cond_load_store(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    m2a_bo_sync_cache(vs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 1800u, .height = 2880u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout rt0_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.fs.mrt_regid[0] = 0u;
    pd.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 2u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.mrt_formats[1] = M2A_FMT_RGBA16_FLOAT;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    uint32_t *ib_words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(ib_words != NULL);

    /* Case A: 1800x2880 auto_hw_binning, MRT0=LOAD_LOAD+STORE_STORE, MRT1=memless LOAD_CLEAR+DONT_CARE,
     * 1 draw -> activates VSC + emits CP_REG_TEST(VSC_STATE) and 1 * nbins CP_COND_REG_EXEC(PRED_TEST)
     * wrapping each entire tile body (including CP_INDIRECT_BUFFER). */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 2u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_LOAD; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.colors[1].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[1].load_op = A7XX_LOAD_CLEAR; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
        rp.colors[1].memoryless = true;
        rp.auto_hw_binning = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.used_hw_binning);
        M2A_ASSERT(st.final_nbins >= 4u);

        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_words, dw, M2A_CP_REG_TEST), st.final_nbins);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_words, dw, M2A_CP_COND_REG_EXEC), 1u * st.final_nbins);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_COND_REG_EXEC,
                                                 0xf0000000u, (1u << 28)),
                          1u * st.final_nbins);
        /* Verify each CP_COND_REG_EXEC skip range encloses a CP_INDIRECT_BUFFER draw block. */
        uint32_t wrapped_ib2 = 0u;
        for (uint32_t i = 0u; i < dw; i++) {
            uint32_t w = ib_words[i];
            if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
                i += (w & 0x7fu);
            } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
                uint32_t n = w & 0x3fffu;
                uint32_t op = (w >> 16) & 0x7fu;
                if (op == M2A_CP_COND_REG_EXEC && n >= 2u && i + 2u < dw) {
                    uint32_t skip_dw = ib_words[i + 2u] & 0xffffffu;
                    uint32_t body_start = i + 1u + n;
                    uint32_t body_end = body_start + skip_dw;
                    M2A_ASSERT(body_end <= dw);
                    if (gmem_cs_count_pkt7(ib_words + body_start, skip_dw,
                                           M2A_CP_INDIRECT_BUFFER) == 1u) {
                        wrapped_ib2++;
                    }
                }
                i += n;
            }
        }
        M2A_ASSERT_EQ_U64(wrapped_ib2, st.final_nbins);

        struct m2a_bo *exec_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw * 4ULL,
                                M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec_bo) == M2A_OK);
        memcpy(m2a_bo_cpu_map(exec_bo), ib_words, (size_t)dw * 4u);
        m2a_bo_sync_cache(exec_bo, 0ULL, (uint64_t)dw * 4ULL, M2A_CACHE_CLEAN);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec_bo) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec_bo, dw) == M2A_OK);
        m2a_bo_release(exec_bo);

        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }

    /* Case B: force_hw_binning with non-memoryless LOAD_CLEAR + STORE_STORE disables empty-bin skip. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 1u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.force_hw_binning = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.used_hw_binning);

        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_words, dw, M2A_CP_REG_TEST), 0u);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_words, dw, M2A_CP_COND_REG_EXEC), 0u);

        struct m2a_bo *exec_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw * 4ULL,
                                M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec_bo) == M2A_OK);
        memcpy(m2a_bo_cpu_map(exec_bo), ib_words, (size_t)dw * 4u);
        m2a_bo_sync_cache(exec_bo, 0ULL, (uint64_t)dw * 4ULL, M2A_CACHE_CLEAN);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec_bo) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec_bo, dw) == M2A_OK);
        m2a_bo_release(exec_bo);

        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }

    free(ib_words);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_prebaked_pso_state_bo_skip_state_cs(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL, *pso_slab = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 65536ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED | M2A_BO_EXPLICIT_SYNC,
                            true, &pso_slab) == M2A_OK);
    m2a_bo_sync_cache(vs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 256u, .height = 256u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt0_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.fs.mrt_regid[0] = 0u;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);

    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);

    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast_cso;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast_cso, &rd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 256u, 256u};
    struct a7xx_viewport_scissor_cso vp_cso;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);

    uint8_t *slab_ptr = (uint8_t *)m2a_bo_cpu_map(pso_slab);
    M2A_ASSERT(slab_ptr != NULL);
    uint64_t off = 0ULL;
    memcpy(slab_ptr + off, pipe.prog_blob, (size_t)pipe.prog_dwords * 4u);
    pipe.state_bo = pso_slab;
    pipe.state_iova = pso_slab->iova + off;
    off = (off + (uint64_t)pipe.prog_dwords * 4ULL + 63ULL) & ~63ULL;

    memcpy(slab_ptr + off, blend_cso.pm4_blob, (size_t)blend_cso.pm4_dwords * 4u);
    blend_cso.state_bo = pso_slab;
    blend_cso.state_iova = pso_slab->iova + off;
    off = (off + (uint64_t)blend_cso.pm4_dwords * 4ULL + 63ULL) & ~63ULL;

    memcpy(slab_ptr + off, vi_cso.pm4_blob, (size_t)vi_cso.pm4_dwords * 4u);
    vi_cso.state_bo = pso_slab;
    vi_cso.state_iova = pso_slab->iova + off;
    off = (off + (uint64_t)vi_cso.pm4_dwords * 4ULL + 63ULL) & ~63ULL;

    memcpy(slab_ptr + off, rast_cso.pm4_blob, (size_t)rast_cso.pm4_dwords * 4u);
    rast_cso.state_bo = pso_slab;
    rast_cso.state_iova = pso_slab->iova + off;
    off = (off + (uint64_t)rast_cso.pm4_dwords * 4ULL + 63ULL) & ~63ULL;

    memcpy(slab_ptr + off, ds_cso.pm4_blob, (size_t)ds_cso.pm4_dwords * 4u);
    ds_cso.state_bo = pso_slab;
    ds_cso.state_iova = pso_slab->iova + off;
    off = (off + (uint64_t)ds_cso.pm4_dwords * 4ULL + 63ULL) & ~63ULL;
    m2a_bo_sync_cache(pso_slab, 0ULL, off, M2A_CACHE_CLEAN);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 256u; rp.height = 256u; rp.color_count = 1u;
    rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.chip = &chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp_cso);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    uint64_t dcs_base_before = enc->state_cs_bo ? (uint64_t)m2a_cs_dwords(&enc->state_cs) : 0ULL;
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint64_t state_dw_added = enc->state_cs_bo ? ((uint64_t)m2a_cs_dwords(&enc->state_cs) - dcs_base_before) : 0ULL;
    /* Pipeline (prog_dwords) + Blend + VI are not copied into state_cs_bo. */
    M2A_ASSERT(state_dw_added < pipe.prog_dwords);

    /* Verify CP_SET_DRAW_STATE in draw_cs points directly to prebaked state_iova for groups 0, 1, 2, 3, 5. */
    const uint32_t *dw = (const uint32_t *)m2a_bo_cpu_map(enc->draw_cs_bo) + (enc->draw_cs_off / 4ULL);
    uint32_t ndw = m2a_cs_dwords(&enc->draw_cs);
    bool seen0 = false, seen1 = false, seen2 = false, seen3 = false, seen5 = false;
    for (uint32_t p = 0u; p < ndw;) {
        uint32_t hdr = dw[p];
        if ((hdr & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t cnt = hdr & 0x3fffu;
            uint32_t op = (hdr >> 16) & 0x7fu;
            if (op == M2A_CP_SET_DRAW_STATE) {
                for (uint32_t k = 0u; k + 2u < cnt; k += 3u) {
                    uint32_t e0 = dw[p + 1u + k];
                    uint32_t gid = (e0 >> 24) & 0x1fu;
                    uint64_t iova = (uint64_t)dw[p + 2u + k] | ((uint64_t)dw[p + 3u + k] << 32);
                    if (gid == 0u && iova == pipe.state_iova) seen0 = true;
                    if (gid == 1u && iova == rast_cso.state_iova) seen1 = true;
                    if (gid == 2u && iova == blend_cso.state_iova) seen2 = true;
                    if (gid == 3u && iova == ds_cso.state_iova) seen3 = true;
                    if (gid == 5u && iova == vi_cso.state_iova) seen5 = true;
                }
            }
            p += 1u + cnt;
        } else {
            p += 1u + (hdr & 0x7fu);
        }
    }
    M2A_ASSERT(seen0 && seen1 && seen2 && seen3 && seen5);
    M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
    a7xx_cb_ensure_end_flush(cb);

    uint64_t ep = 0ULL;
    m2a_status_t crc = m2a_cmdbuf_commit(cb, &ep);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    M2A_ASSERT(crc == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    m2a_bo_release(pso_slab);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_scissor_union_tile_cull(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    m2a_bo_sync_cache(vs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 1800u, .height = 2880u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_ALLOW_UBWC,
    };
    struct a7xx_tex_layout rt0_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.fs.mrt_regid[0] = 0u;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 1800.0f, 2880.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_viewport_scissor_cso vp_cso;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);
    M2A_ASSERT(vp_cso.scissor_valid && vp_cso.scissor_max_x == 64u && vp_cso.scissor_max_y == 64u);

    uint32_t *ib_words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(ib_words != NULL);

    /* Case 1: LOAD_LOAD + STORE_STORE with tiny scissor (0,0,64,64) culls to 1 tile and skips VSC. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 1u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_LOAD; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.auto_hw_binning = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        for (uint32_t d = 0u; d < 4u; d++) {
            a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        }
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && !st.used_hw_binning);
        M2A_ASSERT(st.final_nbins >= 4u);

        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0xfu,
                                                 M2A_A7XX_RM_BIN_RENDER_START),
                          1u);

        struct m2a_bo *exec_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw * 4ULL,
                                M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec_bo) == M2A_OK);
        memcpy(m2a_bo_cpu_map(exec_bo), ib_words, (size_t)dw * 4u);
        m2a_bo_sync_cache(exec_bo, 0ULL, (uint64_t)dw * 4ULL, M2A_CACHE_CLEAN);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec_bo) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec_bo, dw) == M2A_OK);
        m2a_bo_release(exec_bo);

        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }

    /* Case 2: LOAD_CLEAR + STORE_STORE with tiny scissor does NOT cull tiles (all bins cleared/stored). */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 1u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.auto_hw_binning = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        for (uint32_t d = 0u; d < 4u; d++) {
            a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        }
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem);

        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(ib_words, dw, M2A_CP_SET_MARKER, 0xfu,
                                                 M2A_A7XX_RM_BIN_RENDER_START),
                          st.final_nbins);

        struct m2a_bo *exec_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw * 4ULL,
                                M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec_bo) == M2A_OK);
        memcpy(m2a_bo_cpu_map(exec_bo), ib_words, (size_t)dw * 4u);
        m2a_bo_sync_cache(exec_bo, 0ULL, (uint64_t)dw * 4ULL, M2A_CACHE_CLEAN);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec_bo) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec_bo, dw) == M2A_OK);
        m2a_bo_release(exec_bo);

        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }

    free(ib_words);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_gmem_p5s_fbfetch_init_sync_and_vsc_threshold(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL, *rt1_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td0 = {
        .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
        .width = 1800u, .height = 2880u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt0_l, rt1_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td0, &chip) == M2A_OK);
    struct a7xx_tex_desc td1 = td0;
    td1.width = 1024u;
    td1.height = 1024u;
    M2A_ASSERT(a7xx_tex_layout_init(&rt1_l, &td1, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt1_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt1_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.fs.mrt_regid[0] = 0u;
    pd.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 2u;
    pd.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
    pd.mrt_formats[1] = M2A_FMT_RGBA16_FLOAT;
    pd.chip = &chip;

    struct a7xx_graphics_pipeline_desc pd_fb0 = pd;
    pd_fb0.fs.uses_fb_fetch = true;
    pd_fb0.fs.fbfetch_mrt_mask = 0x1u;

    struct a7xx_graphics_pipeline_desc pd_fb1 = pd;
    pd_fb1.fs.mrt_regid[0] = M2A_A7XX_REG_INVALID;
    pd_fb1.fs.mrt_regid[1] = 0u;
    pd_fb1.fs.uses_fb_fetch = true;
    pd_fb1.fs.fbfetch_mrt_mask = 0x2u;

    struct a7xx_graphics_pipeline pipe_w0, pipe_fb0, pipe_fb1;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w0, &pd) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb0, &pd_fb0) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb1, &pd_fb1) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    uint32_t *ib_words = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(ib_words != NULL);

    /* Case 1 & 5: LOAD_CLEAR MRT0, draw0 non-fbfetch writes MRT0 -> draw1 fbfetch reads MRT0.
     * In FORCE_GMEM with FLUSH_PER_OVERLAP, draw_cs emits 0 CCU_CLEAN_COLOR/CACHE_INVALIDATE7/WFI;
     * tile-start emits CCU_RESOLVE_CLEAN per tile for initial clear; color-only emits 0 LRZ_FLUSH. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1024u; rp.height = 1024u; rp.color_count = 1u;
        rp.colors[0].bo = rt1_bo; rp.colors[0].layout = &rt1_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.uses_fb_fetch = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        M2A_ASSERT(enc->use_gmem && enc->gmem.nbins > 1u);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        a7xx_render_bind_pipeline(enc, &pipe_fb0);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        const uint32_t *dcs_w = (const uint32_t *)m2a_bo_cpu_map(enc->draw_cs_bo);
        uint32_t dcs_dw = m2a_cs_dwords(&enc->draw_cs);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w, dcs_dw, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w, dcs_dw, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
        M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w, dcs_dw, M2A_CP_WAIT_FOR_IDLE), 0ULL);

        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.final_nbins > 1u);
        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_words, dw, M2A_VGT_CCU_RESOLVE_CLEAN),
                          st.final_nbins + 1u);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_words, dw, M2A_VGT_LRZ_FLUSH), 0ULL);

        struct m2a_bo *exec_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw * 4ULL,
                                M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec_bo) == M2A_OK);
        memcpy(m2a_bo_cpu_map(exec_bo), ib_words, (size_t)dw * 4u);
        m2a_bo_sync_cache(exec_bo, 0ULL, (uint64_t)dw * 4ULL, M2A_CACHE_CLEAN);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec_bo) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec_bo, dw) == M2A_OK);
        m2a_bo_release(exec_bo);
        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }

    /* Case 2: LOAD_CLEAR MRT0, draw0 directly fb_fetches MRT0 -> tile-start emits CCU_RESOLVE_CLEAN per tile. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1024u; rp.height = 1024u; rp.color_count = 1u;
        rp.colors[0].bo = rt1_bo; rp.colors[0].layout = &rt1_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.uses_fb_fetch = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_pipeline(enc, &pipe_fb0);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.final_nbins > 1u);
        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_words, dw, M2A_VGT_CCU_RESOLVE_CLEAN),
                          st.final_nbins + 1u);
        m2a_cmdbuf_release(cb);
    }

    /* Case 3: LOAD_CLEAR MRT0+MRT1, draw0 non-fbfetch writes MRT0 only, draw1 fb_fetches MRT1 ->
     * no barrier before draw1, so tile-start emits CCU_RESOLVE_CLEAN per tile for MRT1. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1024u; rp.height = 1024u; rp.color_count = 2u;
        rp.colors[0].bo = rt1_bo; rp.colors[0].layout = &rt1_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.colors[1].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[1].load_op = A7XX_LOAD_CLEAR; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
        rp.colors[1].memoryless = true;
        rp.uses_fb_fetch = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        a7xx_render_bind_pipeline(enc, &pipe_fb1);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        const uint32_t *dcs_w = (const uint32_t *)m2a_bo_cpu_map(enc->draw_cs_bo);
        uint32_t dcs_dw = m2a_cs_dwords(&enc->draw_cs);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w, dcs_dw, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);

        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.final_nbins > 1u);
        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_words, dw, M2A_VGT_CCU_RESOLVE_CLEAN),
                          st.final_nbins + 1u);
        m2a_cmdbuf_release(cb);
    }

    /* Case 4: auto_hw_binning with !can_skip (LOAD_CLEAR + STORE_STORE, 1800x2880 RGBA16F nbins>=16):
     * 2 draws -> !used_hw_binning; 20 draws -> used_hw_binning. */
    for (uint32_t pass_idx = 0u; pass_idx < 2u; pass_idx++) {
        uint32_t ndraws = (pass_idx == 0u) ? 2u : 20u;
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 1u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.auto_hw_binning = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        for (uint32_t d = 0u; d < ndraws; d++) {
            a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        }
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.final_nbins >= 16u);
        if (pass_idx == 0u) {
            M2A_ASSERT(!st.used_hw_binning);
        } else {
            M2A_ASSERT(st.used_hw_binning);
        }
        m2a_cmdbuf_release(cb);
    }

    /* Case 5 (r54): auto_hw_binning with can_skip (LOAD_DONT_CARE + STORE_STORE, 1800x2880 RGBA16F
     * nbins>=16) activates HW binning with 2 draws. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 1u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.auto_hw_binning = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        memset(ib_words, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        for (uint32_t d = 0u; d < 2u; d++) {
            a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        }
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.final_nbins >= 16u);
        M2A_ASSERT(st.used_hw_binning);
        m2a_cmdbuf_release(cb);
    }

    /* Case 6 (r59): auto_hw_binning with !can_skip on >=32 bins (2584x4056 RGBA16F -> 48 bins):
     * 5 draws -> !used_hw_binning; 8 draws -> used_hw_binning. */
    {
        struct a7xx_tex_desc td2 = {
            .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
            .width = 2584u, .height = 4056u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
            .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
        };
        struct a7xx_tex_layout rt2_l;
        M2A_ASSERT(a7xx_tex_layout_init(&rt2_l, &td2, &chip) == M2A_OK);
        struct m2a_bo *rt2_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, rt2_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt2_bo) == M2A_OK);

        struct a7xx_graphics_pipeline_desc pd8 = pd;
        pd8.mrt_count = 1u;
        pd8.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
        struct a7xx_graphics_pipeline pipe8;
        M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe8, &pd8) == M2A_OK);

        for (uint32_t pass_idx = 0u; pass_idx < 2u; pass_idx++) {
            uint32_t ndraws = (pass_idx == 0u) ? 2u : 6u;
            struct m2a_cmdbuf *cb = NULL;
            M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
            struct m2a_render_pass rp;
            memset(&rp, 0, sizeof(rp));
            rp.width = 2584u; rp.height = 4056u; rp.color_count = 1u;
            rp.colors[0].bo = rt2_bo; rp.colors[0].layout = &rt2_l;
            rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
            rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
            rp.auto_hw_binning = true;
            rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
            rp.chip = &chip;
            memset(ib_words, 0, 32768u * sizeof(uint32_t));
            struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 32768u, NULL, NULL, NULL};
            rp.cs = &ext_cs;

            struct a7xx_render_encoder *enc = NULL;
            M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
            a7xx_render_bind_pipeline(enc, &pipe8);
            a7xx_render_bind_blend(enc, &blend_cso);
            a7xx_render_bind_depth_stencil(enc, &ds_cso);
            a7xx_render_bind_vertex_input(enc, &vi_cso);
            for (uint32_t d = 0u; d < ndraws; d++) {
                a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
            }
            struct a7xx_rp_end_stats st;
            M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
            M2A_ASSERT(st.used_gmem && st.final_nbins >= 32u);
            if (pass_idx == 0u) {
                M2A_ASSERT(!st.used_hw_binning);
            } else {
                M2A_ASSERT(st.used_hw_binning);
            }
            m2a_cmdbuf_release(cb);
        }
        m2a_bo_release(rt2_bo);
    }

    free(ib_words);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_bo_release(rt1_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static uint32_t gmem_cs_count_pkt4_reg(const uint32_t *words, uint32_t count, uint32_t reg) {
    uint32_t hits = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (reg >= base && reg < base + n) {
                hits++;
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            i += (w & 0x3fffu);
        }
    }
    return hits;
}

static void test_gmem_p5t_stall_elision_and_hoisted_tile_loop(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL, *rt1_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
        .width = 1024u, .height = 1024u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt0_l, rt1_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&rt1_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt1_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt1_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    uint32_t *ib_w1 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    uint32_t *ib_w2 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(ib_w1 != NULL && ib_w2 != NULL);

    /* Case 1 & 2: Two back-to-back GMEM passes (pass1 HW-binned, pass2 same config):
     * pass1 writes pipelined RB_CCU_CNTL2 (no RB_CCU_CNTL), 3 WFIs;
     * pass2 skips emit_gmem_ccu_cntl (RB_CCU_CNTL2=0, RB_CCU_CNTL=0, WFI-1);
     * pass1 HW-bin has WAIT_FOR_ME==1, VISIBILITY_OVERRIDE(0)==1, RB_BLIT_SCISSOR_TL==1. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

        struct m2a_cs cs1 = {ib_w1, ib_w1, ib_w1 + 32768u, NULL, NULL, NULL};
        struct m2a_render_pass rp1;
        memset(&rp1, 0, sizeof(rp1));
        rp1.width = 1024u; rp1.height = 1024u; rp1.color_count = 1u;
        rp1.colors[0].bo = rt0_bo; rp1.colors[0].layout = &rt0_l;
        rp1.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp1.colors[0].load_op = A7XX_LOAD_CLEAR; rp1.colors[0].store_op = A7XX_STORE_STORE;
        rp1.force_hw_binning = true;
        rp1.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp1.chip = &chip;
        rp1.cs = &cs1;

        struct a7xx_render_encoder *enc1 = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp1, &enc1) == M2A_OK);
        a7xx_render_bind_pipeline(enc1, &pipe);
        a7xx_render_bind_blend(enc1, &blend_cso);
        a7xx_render_bind_depth_stencil(enc1, &ds_cso);
        a7xx_render_bind_vertex_input(enc1, &vi_cso);
        a7xx_render_draw(enc1, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st1;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc1, &st1) == M2A_OK);
        M2A_ASSERT(st1.used_gmem && st1.used_hw_binning && st1.final_nbins > 1u);

        uint32_t dw1 = m2a_cs_dwords(&cs1);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w1, dw1, M2A_REG_A7XX_RB_CCU_CNTL), 0ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w1, dw1, M2A_REG_A7XX_RB_CCU_CNTL2), 1ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_w1, dw1, M2A_CP_WAIT_FOR_IDLE), 2ULL);
        M2A_ASSERT_EQ_U64(count_pkt7_op(ib_w1, dw1, M2A_CP_WAIT_FOR_ME), 1ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(ib_w1, dw1, M2A_CP_SET_VISIBILITY_OVERRIDE, 0xffffffffu, 0u), 1ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w1, dw1, M2A_REG_A7XX_RB_BLIT_SCISSOR_TL), 1ULL);

        struct m2a_cs cs2 = {ib_w2, ib_w2, ib_w2 + 32768u, NULL, NULL, NULL};
        struct m2a_render_pass rp2 = rp1;
        rp2.colors[0].bo = rt1_bo; rp2.colors[0].layout = &rt1_l;
        rp2.cs = &cs2;

        struct a7xx_render_encoder *enc2 = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp2, &enc2) == M2A_OK);
        a7xx_render_bind_pipeline(enc2, &pipe);
        a7xx_render_bind_blend(enc2, &blend_cso);
        a7xx_render_bind_depth_stencil(enc2, &ds_cso);
        a7xx_render_bind_vertex_input(enc2, &vi_cso);
        a7xx_render_draw(enc2, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st2;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc2, &st2) == M2A_OK);
        M2A_ASSERT(st2.used_gmem && st2.used_hw_binning && st2.final_nbins > 1u);

        uint32_t dw2 = m2a_cs_dwords(&cs2);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w2, dw2, M2A_REG_A7XX_RB_CCU_CNTL), 0ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w2, dw2, M2A_REG_A7XX_RB_CCU_CNTL2), 0ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_w2, dw2, M2A_CP_WAIT_FOR_IDLE), 2ULL);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w2, dw2, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w2, dw2, M2A_VGT_CCU_INVALIDATE_COLOR), 1ULL);
        M2A_ASSERT_EQ_U64(count_pkt7_op(ib_w2, dw2, M2A_CP_WAIT_FOR_ME), 1ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w2, dw2, M2A_REG_A7XX_RB_BLIT_SCISSOR_TL), 1ULL);

        /* Case 2b: GMEM -> GMEM with different CCU layout emits RB_CCU_CNTL2 without CCU_CLEAN or begin WFI. */
        uint32_t *ib_w3 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
        M2A_ASSERT(ib_w3 != NULL);
        struct m2a_chip_info chip_half = chip;
        chip_half.gmem_bytes = 0x200000u;
        struct m2a_cs cs3 = {ib_w3, ib_w3, ib_w3 + 32768u, NULL, NULL, NULL};
        struct m2a_render_pass rp3 = rp1;
        rp3.colors[0].bo = rt0_bo; rp3.colors[0].layout = &rt0_l;
        rp3.chip = &chip_half;
        rp3.cs = &cs3;

        struct a7xx_render_encoder *enc3 = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp3, &enc3) == M2A_OK);
        a7xx_render_bind_pipeline(enc3, &pipe);
        a7xx_render_bind_blend(enc3, &blend_cso);
        a7xx_render_bind_depth_stencil(enc3, &ds_cso);
        a7xx_render_bind_vertex_input(enc3, &vi_cso);
        a7xx_render_draw(enc3, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st3;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc3, &st3) == M2A_OK);
        M2A_ASSERT(st3.used_gmem && st3.used_hw_binning && st3.final_nbins > 1u);

        uint32_t dw3 = m2a_cs_dwords(&cs3);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w3, dw3, M2A_REG_A7XX_RB_CCU_CNTL), 0ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w3, dw3, M2A_REG_A7XX_RB_CCU_CNTL2), 1ULL);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w3, dw3, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w3, dw3, M2A_VGT_CCU_INVALIDATE_COLOR), 1ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_w3, dw3, M2A_CP_WAIT_FOR_IDLE), 2ULL);

        struct m2a_bo *exec1 = NULL, *exec2 = NULL, *exec3 = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw1 * 4ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec1) == M2A_OK);
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw2 * 4ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec2) == M2A_OK);
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw3 * 4ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec3) == M2A_OK);
        memcpy(m2a_bo_cpu_map(exec1), ib_w1, (size_t)dw1 * 4u);
        memcpy(m2a_bo_cpu_map(exec2), ib_w2, (size_t)dw2 * 4u);
        memcpy(m2a_bo_cpu_map(exec3), ib_w3, (size_t)dw3 * 4u);
        m2a_bo_sync_cache(exec1, 0ULL, (uint64_t)dw1 * 4ULL, M2A_CACHE_CLEAN);
        m2a_bo_sync_cache(exec2, 0ULL, (uint64_t)dw2 * 4ULL, M2A_CACHE_CLEAN);
        m2a_bo_sync_cache(exec3, 0ULL, (uint64_t)dw3 * 4ULL, M2A_CACHE_CLEAN);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec1) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec2) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec3) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec1, dw1) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec2, dw2) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec3, dw3) == M2A_OK);
        m2a_bo_release(exec1);
        m2a_bo_release(exec2);
        m2a_bo_release(exec3);
        free(ib_w3);

        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }

    /* Case 3: GMEM Direct multi-tile pass has VISIBILITY_OVERRIDE(1)==1, RB_BLIT_SCISSOR_TL==1. */
    {
        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        memset(ib_w1, 0, 32768u * sizeof(uint32_t));
        struct m2a_cs cs1 = {ib_w1, ib_w1, ib_w1 + 32768u, NULL, NULL, NULL};
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1024u; rp.height = 1024u; rp.color_count = 1u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;
        rp.cs = &cs1;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && !st.used_hw_binning && st.final_nbins > 1u);

        uint32_t dw = m2a_cs_dwords(&cs1);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7_val(ib_w1, dw, M2A_CP_SET_VISIBILITY_OVERRIDE, 0xffffffffu, 1u), 1ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w1, dw, M2A_REG_A7XX_RB_BLIT_SCISSOR_TL), 1ULL);

        struct m2a_bo *exec = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw * 4ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec) == M2A_OK);
        memcpy(m2a_bo_cpu_map(exec), ib_w1, (size_t)dw * 4u);
        m2a_bo_sync_cache(exec, 0ULL, (uint64_t)dw * 4ULL, M2A_CACHE_CLEAN);
        M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec, dw) == M2A_OK);
        m2a_bo_release(exec);

        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
        m2a_cmdbuf_release(cb);
    }

    free(ib_w1);
    free(ib_w2);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_bo_release(rt1_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p6e_sysmem_to_gmem_zero_begin_wfi_and_gmem_reuse(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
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

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_a = NULL, *rt_b = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
        .width = 1024u, .height = 1024u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt_a_l, rt_b_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_a_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&rt_b_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_a_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_a) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_b_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_b) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    uint32_t *ib_w1 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    uint32_t *ib_w2 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    uint32_t *ib_w3 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(ib_w1 != NULL && ib_w2 != NULL && ib_w3 != NULL);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    /* Pass 1: SYSMEM pass writing rt_a -> sets ccu_mode = 1u. */
    struct m2a_cs cs1 = {ib_w1, ib_w1, ib_w1 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp1;
    memset(&rp1, 0, sizeof(rp1));
    rp1.width = 1024u; rp1.height = 1024u; rp1.color_count = 1u;
    rp1.colors[0].bo = rt_a; rp1.colors[0].layout = &rt_a_l;
    rp1.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    rp1.colors[0].load_op = A7XX_LOAD_LOAD; rp1.colors[0].store_op = A7XX_STORE_STORE;
    rp1.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp1.tracked_read_hazards = true;
    rp1.chip = &chip;
    rp1.cs = &cs1;
    struct a7xx_render_encoder *enc1 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp1, &enc1) == M2A_OK);
    a7xx_render_bind_pipeline(enc1, &pipe);
    a7xx_render_bind_blend(enc1, &blend_cso);
    a7xx_render_bind_depth_stencil(enc1, &ds_cso);
    a7xx_render_bind_vertex_input(enc1, &vi_cso);
    a7xx_render_draw(enc1, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st1;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc1, &st1) == M2A_OK);
    M2A_ASSERT(!st1.used_gmem);

    /* Pass 2: GMEM non-binned pass writing rt_b (SYSMEM -> GMEM pipelined transition). */
    struct m2a_cs cs2 = {ib_w2, ib_w2, ib_w2 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp2;
    memset(&rp2, 0, sizeof(rp2));
    rp2.width = 1024u; rp2.height = 1024u; rp2.color_count = 1u;
    rp2.colors[0].bo = rt_b; rp2.colors[0].layout = &rt_b_l;
    rp2.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    rp2.colors[0].load_op = A7XX_LOAD_CLEAR; rp2.colors[0].store_op = A7XX_STORE_STORE;
    rp2.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp2.tracked_read_hazards = true;
    rp2.chip = &chip;
    rp2.cs = &cs2;
    struct a7xx_render_encoder *enc2 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp2, &enc2) == M2A_OK);
    a7xx_render_bind_pipeline(enc2, &pipe);
    a7xx_render_bind_blend(enc2, &blend_cso);
    a7xx_render_bind_depth_stencil(enc2, &ds_cso);
    a7xx_render_bind_vertex_input(enc2, &vi_cso);
    a7xx_render_draw(enc2, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st2;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc2, &st2) == M2A_OK);
    M2A_ASSERT(st2.used_gmem && !st2.used_hw_binning);

    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w2, dw2, M2A_VGT_CCU_CLEAN_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w2, dw2, M2A_VGT_CCU_INVALIDATE_COLOR), 1ULL);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w2, dw2, M2A_REG_A7XX_RB_CCU_CNTL2), 1ULL);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt4_reg(ib_w2, dw2, M2A_REG_A7XX_RB_CCU_CNTL), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w2, dw2, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(ib_w2, dw2, M2A_CP_SKIP_IB2_ENABLE_GLOBAL), 0ULL);
    /* SYSMEM->GMEM drains prior VPC @ 0x1E0000 before relocating VPC_ATTR_BUF_BASE_GMEM -> 0x2B8000. */
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_w2, dw2, M2A_CP_WAIT_FOR_IDLE), 1ULL);

    /* Pass 3: GMEM non-binned pass reusing rt_b (which Pass 2 wrote) -> 1 begin WFI, 0 end WFI. */
    struct m2a_cs cs3 = {ib_w3, ib_w3, ib_w3 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp3 = rp2;
    rp3.colors[0].load_op = A7XX_LOAD_LOAD;
    rp3.cs = &cs3;
    struct a7xx_render_encoder *enc3 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp3, &enc3) == M2A_OK);
    a7xx_render_bind_pipeline(enc3, &pipe);
    a7xx_render_bind_blend(enc3, &blend_cso);
    a7xx_render_bind_depth_stencil(enc3, &ds_cso);
    a7xx_render_bind_vertex_input(enc3, &vi_cso);
    a7xx_render_draw(enc3, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st3;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc3, &st3) == M2A_OK);
    M2A_ASSERT(st3.used_gmem && !st3.used_hw_binning);

    uint32_t dw3 = m2a_cs_dwords(&cs3);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w3, dw3, M2A_VGT_CACHE_FLUSH7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_w3, dw3, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(ib_w3, dw3, M2A_CP_WAIT_FOR_IDLE), 1ULL);

    uint32_t dw1 = m2a_cs_dwords(&cs1);
    struct m2a_bo *exec1 = NULL, *exec2 = NULL, *exec3 = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw1 * 4ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec1) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw2 * 4ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec2) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, (uint64_t)dw3 * 4ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &exec3) == M2A_OK);
    memcpy(m2a_bo_cpu_map(exec1), ib_w1, (size_t)dw1 * 4u);
    memcpy(m2a_bo_cpu_map(exec2), ib_w2, (size_t)dw2 * 4u);
    memcpy(m2a_bo_cpu_map(exec3), ib_w3, (size_t)dw3 * 4u);
    m2a_bo_sync_cache(exec1, 0ULL, (uint64_t)dw1 * 4ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(exec2, 0ULL, (uint64_t)dw2 * 4ULL, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(exec3, 0ULL, (uint64_t)dw3 * 4ULL, M2A_CACHE_CLEAN);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec1) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec2) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_attach_bo(cb, exec3) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec1, dw1) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec2, dw2) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_add_ib(cb, exec3, dw3) == M2A_OK);
    m2a_bo_release(exec1);
    m2a_bo_release(exec2);
    m2a_bo_release(exec3);
    free(ib_w1);
    free(ib_w2);
    free(ib_w3);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    m2a_cmdbuf_release(cb);

    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_bo_release(rt_b);
    m2a_bo_release(rt_a);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p6g_demoted_sysmem_inlines_draw_cs_no_ib2(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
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

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 512u, .height = 512u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);

    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 512u; rp.height = 512u; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR;
    rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.mode_pref = A7XX_RP_MODE_AUTO;
    rp.tracked_read_hazards = true;
    rp.chip = &chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats stats;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &stats) == M2A_OK);
    M2A_ASSERT(!stats.used_gmem);

    /* Small demoted SYSMEM RP must not advance M2A_CS_SLOT_DRAW and must inline draw into primary CS. */
    struct m2a_bo *draw_bo = NULL;
    uint64_t draw_off = 1ULL, draw_cap = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_cs_acquire(cb, M2A_CS_SLOT_DRAW, 4096ULL,
                                     &draw_bo, &draw_off, &draw_cap) == M2A_OK);
    M2A_ASSERT_EQ_U64(draw_off, 0ULL);
    if (draw_bo) m2a_bo_release(draw_bo);

    struct m2a_bo *pri_bo = NULL;
    uint64_t pri_off = 0ULL, pri_cap = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_cs_acquire(cb, M2A_CS_SLOT_PRIMARY, 4ULL,
                                     &pri_bo, &pri_off, &pri_cap) == M2A_OK);
    M2A_ASSERT(pri_bo != NULL && pri_off > 0ULL);
    const uint32_t *words = (const uint32_t *)m2a_bo_cpu_map(pri_bo);
    uint32_t dw = (uint32_t)(pri_off / 4ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(words, dw, M2A_CP_INDIRECT_BUFFER), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(words, dw, M2A_CP_DRAW_INDX_OFFSET), 1ULL);
    m2a_bo_release(pri_bo);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(rt_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p6h_deferred_gmem_plan_demote_and_prune(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 256u, .height = 256u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt0_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd1;
    memset(&pd1, 0, sizeof(pd1));
    fill_vs_pos_col_desc(&pd1.vs, vs_bo, 0ULL);
    pd1.vs.input_count = 0u;
    pd1.vs.output_count = 1u;
    fill_fs_col_desc(&pd1.fs, fs_bo, 0ULL);
    pd1.prim_type = A7XX_PRIM_TRILIST;
    pd1.mrt_count = 1u;
    pd1.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd1.chip = &chip;
    struct a7xx_graphics_pipeline pipe1;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe1, &pd1) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd3 = pd1;
    pd3.mrt_count = 3u;
    pd3.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd3.mrt_formats[1] = M2A_FMT_RGBA8_UNORM;
    pd3.mrt_formats[2] = M2A_FMT_RGBA16_FLOAT;
    pd3.fs.mrt_regid[0] = 0u;
    pd3.fs.mrt_regid[1] = 4u;
    pd3.fs.mrt_regid[2] = M2A_A7XX_REG_INVALID;
    struct a7xx_graphics_pipeline pipe3;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe3, &pd3) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 3u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    bd.attachments[2].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    /* Case 1: AUTO tiled 1-color pass defers GMEM planning and demotes cleanly to SYSMEM. */
    struct m2a_cmdbuf *cb1 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb1) == M2A_OK);
    struct m2a_render_pass rp1;
    memset(&rp1, 0, sizeof(rp1));
    rp1.width = 256u; rp1.height = 256u; rp1.color_count = 1u;
    rp1.colors[0].bo = rt0_bo; rp1.colors[0].layout = &rt0_l;
    rp1.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp1.colors[0].load_op = A7XX_LOAD_CLEAR; rp1.colors[0].store_op = A7XX_STORE_STORE;
    rp1.mode_pref = A7XX_RP_MODE_AUTO;
    rp1.chip = &chip;

    struct a7xx_render_encoder *enc1 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb1, &rp1, &enc1) == M2A_OK);
    M2A_ASSERT(enc1->use_gmem && !enc1->gmem_planned);
    M2A_ASSERT_EQ_U64(enc1->gmem.nbins, 0ULL);
    a7xx_render_bind_pipeline(enc1, &pipe1);
    a7xx_render_bind_blend(enc1, &blend_cso);
    a7xx_render_bind_depth_stencil(enc1, &ds_cso);
    a7xx_render_bind_vertex_input(enc1, &vi_cso);
    a7xx_render_draw(enc1, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st1;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc1, &st1) == M2A_OK);
    M2A_ASSERT(!st1.used_gmem);
    M2A_ASSERT_EQ_U64(st1.final_nbins, 0ULL);

    uint64_t ep1 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb1, &ep1) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb1, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_cmdbuf_release(cb1);

    /* Case 2: AUTO pass with 1 live + 2 memoryless (1 live, 1 dead) plans once with dead pruned. */
    struct m2a_cmdbuf *cb2 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb2) == M2A_OK);
    struct m2a_render_pass rp2;
    memset(&rp2, 0, sizeof(rp2));
    rp2.width = 256u; rp2.height = 256u; rp2.color_count = 3u;
    rp2.colors[0].bo = rt0_bo; rp2.colors[0].layout = &rt0_l;
    rp2.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp2.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp2.colors[0].store_op = A7XX_STORE_STORE;
    rp2.colors[1].format = M2A_FMT_RGBA8_UNORM;
    rp2.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp2.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp2.colors[1].memoryless = true;
    rp2.colors[2].format = M2A_FMT_RGBA16_FLOAT;
    rp2.colors[2].load_op = A7XX_LOAD_DONT_CARE; rp2.colors[2].store_op = A7XX_STORE_DONT_CARE;
    rp2.colors[2].memoryless = true;
    rp2.mode_pref = A7XX_RP_MODE_AUTO;
    rp2.chip = &chip;

    struct a7xx_render_encoder *enc2 = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb2, &rp2, &enc2) == M2A_OK);
    M2A_ASSERT(enc2->use_gmem && !enc2->gmem_planned);
    a7xx_render_bind_pipeline(enc2, &pipe3);
    a7xx_render_bind_blend(enc2, &blend_cso);
    a7xx_render_bind_depth_stencil(enc2, &ds_cso);
    a7xx_render_bind_vertex_input(enc2, &vi_cso);
    a7xx_render_draw(enc2, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st2;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc2, &st2) == M2A_OK);
    M2A_ASSERT(st2.used_gmem);
    M2A_ASSERT_EQ_U64(st2.pruned_memless_count, 1ULL);
    M2A_ASSERT(st2.final_nbins > 0u);

    uint64_t ep2 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb2, &ep2) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb2, UINT64_MAX) == M2A_OK);
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_cmdbuf_release(cb2);

    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_p6j_deferred_oob_pre_gmem_blit_and_noop(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
    const struct m2a_transport_ops *tops = NULL;
    void *fctx = NULL;
    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &tops, &fctx) == M2A_OK);
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(tops, fctx, NULL, &dev) == M2A_OK);
    struct m2a_queue *q = NULL;
    M2A_ASSERT(m2a_queue_create(dev, 0u, &q) == M2A_OK);

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *orig_bo = NULL, *bounce_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &orig_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &bounce_bo) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    pd.vs.input_count = 0u;
    pd.vs.output_count = 1u;
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {0};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    /* Case 1: Discard-only / memless-only RP is noop discard; store RP is not. */
    struct m2a_cmdbuf *cb1 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb1) == M2A_OK);
    struct m2a_render_pass rp_noop;
    memset(&rp_noop, 0, sizeof(rp_noop));
    rp_noop.width = 64u; rp_noop.height = 64u; rp_noop.color_count = 2u;
    rp_noop.colors[0].bo = orig_bo; rp_noop.colors[0].layout = &rt_l;
    rp_noop.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp_noop.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp_noop.colors[0].store_op = A7XX_STORE_DONT_CARE;
    rp_noop.colors[1].format = M2A_FMT_RGBA8_UNORM;
    rp_noop.colors[1].load_op = A7XX_LOAD_CLEAR; rp_noop.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp_noop.colors[1].memoryless = true;
    rp_noop.mode_pref = A7XX_RP_MODE_AUTO;
    rp_noop.chip = &chip;

    struct a7xx_render_encoder *enc_noop = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb1, &rp_noop, &enc_noop) == M2A_OK);
    M2A_ASSERT(a7xx_render_is_noop_discard(enc_noop));
    M2A_ASSERT(a7xx_render_pass_end(enc_noop) == M2A_OK);
    M2A_ASSERT(!a7xx_render_is_noop_discard(enc_noop));
    m2a_cmdbuf_release(cb1);

    /* Case 2: SYSMEM RP rejects pre-GMEM blit with M2A_ERR_INVALID_ARG. */
    struct m2a_cmdbuf *cb2 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb2) == M2A_OK);
    struct m2a_render_pass rp_sys;
    memset(&rp_sys, 0, sizeof(rp_sys));
    rp_sys.width = 64u; rp_sys.height = 64u; rp_sys.color_count = 1u;
    rp_sys.colors[0].bo = orig_bo; rp_sys.colors[0].layout = &rt_l;
    rp_sys.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp_sys.colors[0].load_op = A7XX_LOAD_LOAD; rp_sys.colors[0].store_op = A7XX_STORE_STORE;
    rp_sys.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp_sys.chip = &chip;

    struct a7xx_render_encoder *enc_sys = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb2, &rp_sys, &enc_sys) == M2A_OK);
    M2A_ASSERT(!a7xx_render_is_noop_discard(enc_sys));
    struct m2a_blit_op bad_op;
    memset(&bad_op, 0, sizeof(bad_op));
    bad_op.kind = A7XX_BLIT_COPY_TEX;
    bad_op.chip = &chip;
    bad_op.src_bo = orig_bo; bad_op.src_layout = &rt_l; bad_op.src_format = M2A_FMT_RGBA8_UNORM;
    bad_op.dst_bo = bounce_bo; bad_op.dst_layout = &rt_l; bad_op.dst_format = M2A_FMT_RGBA8_UNORM;
    bad_op.width = 64u; bad_op.height = 64u;
    M2A_ASSERT(a7xx_render_emit_pre_gmem_blit(NULL, &bad_op) == M2A_ERR_INVALID_ARG);
    M2A_ASSERT(a7xx_render_emit_pre_gmem_blit(enc_sys, NULL) == M2A_ERR_INVALID_ARG);
    M2A_ASSERT(a7xx_render_emit_pre_gmem_blit(enc_sys, &bad_op) == M2A_ERR_INVALID_ARG);
    M2A_ASSERT(a7xx_render_pass_end(enc_sys) == M2A_OK);
    m2a_cmdbuf_release(cb2);

    /* Case 3: Active GMEM RP emits pre-GMEM blit into enc->cs, swaps BO, passes fake_a7xx. */
    struct m2a_cmdbuf *cb3 = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb3) == M2A_OK);
    struct m2a_render_pass rp_gmem;
    memset(&rp_gmem, 0, sizeof(rp_gmem));
    rp_gmem.width = 64u; rp_gmem.height = 64u; rp_gmem.color_count = 1u;
    rp_gmem.colors[0].bo = orig_bo; rp_gmem.colors[0].layout = &rt_l;
    rp_gmem.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp_gmem.colors[0].load_op = A7XX_LOAD_LOAD; rp_gmem.colors[0].store_op = A7XX_STORE_STORE;
    rp_gmem.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp_gmem.chip = &chip;

    struct a7xx_render_encoder *enc_gmem = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb3, &rp_gmem, &enc_gmem) == M2A_OK);
    M2A_ASSERT(!a7xx_render_is_noop_discard(enc_gmem));
    a7xx_render_bind_pipeline(enc_gmem, &pipe);
    a7xx_render_bind_blend(enc_gmem, &blend_cso);
    a7xx_render_bind_depth_stencil(enc_gmem, &ds_cso);
    a7xx_render_bind_vertex_input(enc_gmem, &vi_cso);
    a7xx_render_draw(enc_gmem, 3u, 1u, 0u, 0u);

    struct m2a_blit_op pre_op = bad_op;
    M2A_ASSERT(a7xx_render_emit_pre_gmem_blit(enc_gmem, &pre_op) == M2A_OK);
    rp_gmem.colors[0].bo = bounce_bo;
    M2A_ASSERT(a7xx_render_pass_end(enc_gmem) == M2A_OK);
    M2A_ASSERT(a7xx_render_emit_pre_gmem_blit(enc_gmem, &pre_op) == M2A_ERR_INVALID_ARG);

    uint64_t ep3 = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb3, &ep3) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb3, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
    m2a_cmdbuf_release(cb3);

    m2a_bo_release(bounce_bo);
    m2a_bo_release(orig_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r41_clear3d_pipelined_and_fallbacks(void) {
    struct m2a_chip_info chip = make_gmem_test_chip();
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

    struct m2a_shader_bin vs_bin;
    memset(&vs_bin, 0, sizeof(vs_bin));
    vs_bin.stage = M2A_SHADER_STAGE_VERTEX;
    vs_bin.code = (uint32_t *)vs_pos_col_bin;
    vs_bin.code_bytes = sizeof(vs_pos_col_bin);
    vs_bin.instrlen = 1u;
    vs_bin.full_regs = 2u;
    vs_bin.writes_pos = true;
    vs_bin.inputs_count = 1u;
    vs_bin.inputs[0].slot = M2A_NIR_VERT_ATTRIB_GENERIC0;
    vs_bin.inputs[0].regid = 0u;
    vs_bin.inputs[0].compmask = 0xfu;
    vs_bin.outputs_count = 1u;
    vs_bin.outputs[0].slot = M2A_NIR_VARYING_SLOT_POS;
    vs_bin.outputs[0].regid = 0u;
    vs_bin.outputs[0].compmask = 0xfu;

    struct m2a_shader_bin fs_bin;
    memset(&fs_bin, 0, sizeof(fs_bin));
    fs_bin.stage = M2A_SHADER_STAGE_FRAGMENT;
    fs_bin.code = (uint32_t *)fs_col_bin;
    fs_bin.code_bytes = sizeof(fs_col_bin);
    fs_bin.instrlen = 1u;
    fs_bin.full_regs = 2u;
    fs_bin.constlen = 4u;
    fs_bin.driver_params_ubo_idx = -1;
    fs_bin.consts_ubo_idx = -1;
    fs_bin.outputs_count = 1u;
    fs_bin.outputs[0].slot = M2A_NIR_FRAG_RESULT_DATA0;
    fs_bin.outputs[0].regid = 0u;
    fs_bin.outputs[0].compmask = 0xfu;

    struct a7xx_sysmem_clear3d *c3 = NULL;
    M2A_ASSERT(a7xx_sysmem_clear3d_create(dev, &vs_bin, &fs_bin, 0u, &c3) == M2A_OK);
    m2a_device_set_clear3d(dev, c3);

    struct a7xx_tex_desc td_rgba = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 256u, .height = 256u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout l_rgba;
    M2A_ASSERT(a7xx_tex_layout_init(&l_rgba, &td_rgba, &chip) == M2A_OK);
    struct a7xx_tex_desc td_srgb = td_rgba;
    td_srgb.format = M2A_FMT_BGRA8_SRGB;
    struct a7xx_tex_layout l_srgb;
    M2A_ASSERT(a7xx_tex_layout_init(&l_srgb, &td_srgb, &chip) == M2A_OK);
    struct a7xx_tex_desc td_a8 = td_rgba;
    td_a8.format = M2A_FMT_A8_UNORM;
    struct a7xx_tex_layout l_a8;
    M2A_ASSERT(a7xx_tex_layout_init(&l_a8, &td_a8, &chip) == M2A_OK);
    struct a7xx_tex_desc td_u8 = td_rgba;
    td_u8.format = M2A_FMT_R8_UINT;
    struct a7xx_tex_layout l_u8;
    M2A_ASSERT(a7xx_tex_layout_init(&l_u8, &td_u8, &chip) == M2A_OK);

    struct m2a_bo *bo1 = NULL, *bo2 = NULL, *bo3 = NULL, *bo4 = NULL, *ds_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, l_rgba.total_size, M2A_BO_GPU_READ_WRITE, false, &bo1) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, l_srgb.total_size, M2A_BO_GPU_READ_WRITE, false, &bo2) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, l_a8.total_size, M2A_BO_GPU_READ_WRITE, false, &bo3) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, l_u8.total_size, M2A_BO_GPU_READ_WRITE, false, &bo4) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 512u * 1024u, M2A_BO_GPU_READ_WRITE, false, &ds_bo) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    uint32_t *rp_words = (uint32_t *)malloc(8192u * sizeof(uint32_t));
    M2A_ASSERT(rp_words != NULL);

    /* RP1 + RP2: independent SYSMEM LOAD_CLEAR passes on RGBA8 + BGRA8_sRGB -> pipelined clear3d */
    struct m2a_cs cs1 = { rp_words, rp_words, rp_words + 8192u, NULL, NULL, NULL };
    struct m2a_render_pass rp1;
    memset(&rp1, 0, sizeof(rp1));
    rp1.width = 256u; rp1.height = 256u; rp1.color_count = 1u;
    rp1.colors[0].bo = bo1; rp1.colors[0].layout = &l_rgba;
    rp1.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp1.colors[0].load_op = A7XX_LOAD_CLEAR; rp1.colors[0].store_op = A7XX_STORE_STORE;
    rp1.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM; rp1.tracked_read_hazards = true; rp1.chip = &chip;
    rp1.cs = &cs1;
    struct a7xx_render_encoder *enc = NULL;
    struct a7xx_rp_end_stats st;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp1, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.used_clear3d);

    struct m2a_cs cs2 = { rp_words, rp_words, rp_words + 8192u, NULL, NULL, NULL };
    struct m2a_render_pass rp2 = rp1;
    rp2.colors[0].bo = bo2; rp2.colors[0].layout = &l_srgb;
    rp2.colors[0].format = M2A_FMT_BGRA8_SRGB;
    rp2.cs = &cs2;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp2, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.used_clear3d);
    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT_EQ_U64(count_pkt7_op(rp_words, dw2, M2A_CP_BLIT), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(rp_words, dw2, M2A_CP_WAIT_FOR_IDLE), 0ULL); /* real cb keeps RP pipelined with 0 WFI */
    M2A_ASSERT_EQ_U64(count_pkt7_event7(rp_words, dw2, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(rp_words, dw2, M2A_VGT_CCU_INVALIDATE_COLOR), 0ULL);
    M2A_ASSERT(count_pkt7_op(rp_words, dw2, M2A_CP_LOAD_STATE6_FRAG) >= 1u);
    M2A_ASSERT_EQ_U64(count_pkt7_op(rp_words, dw2, M2A_CP_DRAW_INDX_OFFSET), 1ULL);

    /* Non-eligible fallbacks must keep 2D CP_BLIT clear */
    struct m2a_cs cs_fb = { rp_words, rp_words, rp_words + 8192u, NULL, NULL, NULL };
    struct m2a_render_pass rp_a8 = rp1;
    rp_a8.colors[0].bo = bo3; rp_a8.colors[0].layout = &l_a8;
    rp_a8.colors[0].format = M2A_FMT_A8_UNORM;
    rp_a8.cs = &cs_fb;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp_a8, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(!st.used_clear3d);
    M2A_ASSERT(count_pkt7_op(rp_words, m2a_cs_dwords(&cs_fb), M2A_CP_BLIT) >= 1u);

    cs_fb.cur = cs_fb.start;
    struct m2a_render_pass rp_u8 = rp1;
    rp_u8.colors[0].bo = bo4; rp_u8.colors[0].layout = &l_u8;
    rp_u8.colors[0].format = M2A_FMT_R8_UINT;
    rp_u8.cs = &cs_fb;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp_u8, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(!st.used_clear3d);

    cs_fb.cur = cs_fb.start;
    struct m2a_render_pass rp_ds = rp1;
    rp_ds.has_ds = true; rp_ds.ds.bo = ds_bo; rp_ds.ds.format = M2A_FMT_D32_FLOAT;
    rp_ds.ds.depth_load_op = A7XX_LOAD_DONT_CARE; rp_ds.ds.store_op = A7XX_STORE_DONT_CARE;
    rp_ds.cs = &cs_fb;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp_ds, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(!st.used_clear3d);

    cs_fb.cur = cs_fb.start;
    struct m2a_render_pass rp_fbf = rp1;
    rp_fbf.uses_fb_fetch = true;
    rp_fbf.cs = &cs_fb;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp_fbf, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(!st.used_clear3d);

    cs_fb.cur = cs_fb.start;
    struct m2a_render_pass rp_multi = rp1;
    rp_multi.color_count = 2u;
    rp_multi.colors[1] = rp1.colors[0];
    rp_multi.colors[1].bo = bo2;
    rp_multi.colors[1].layout = &l_srgb;
    rp_multi.colors[1].format = M2A_FMT_BGRA8_SRGB;
    rp_multi.cs = &cs_fb;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp_multi, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(!st.used_clear3d);

    /* Real CB multi-RP clear3d + prior 2D blit hazard test on fake_a750 */
    struct m2a_blit_op bop;
    memset(&bop, 0, sizeof(bop));
    bop.kind = A7XX_BLIT_CLEAR_COLOR;
    bop.chip = &chip;
    bop.dst_bo = bo1; bop.dst_layout = &l_rgba; bop.dst_format = M2A_FMT_RGBA8_UNORM;
    bop.width = 256u; bop.height = 256u;
    a7xx_hw_emit_blit(cb, &bop);

    struct m2a_render_pass rp_real = rp1;
    rp_real.cs = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp_real, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.used_clear3d);

    struct m2a_render_pass rp_real2 = rp2;
    rp_real2.cs = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp_real2, &enc) == M2A_OK);
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.used_clear3d);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    free(rp_words);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(ds_bo);
    m2a_bo_release(bo4);
    m2a_bo_release(bo3);
    m2a_bo_release(bo2);
    m2a_bo_release(bo1);
    m2a_device_set_clear3d(dev, NULL);
    a7xx_sysmem_clear3d_destroy(c3);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r55_gmem_overlap_midpass_demote_flip(void) {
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

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *rt0_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);
    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 64u, .height = 64u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt0_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td, &chip) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                            false, &rt0_bo) == M2A_OK);
    m2a_bo_sync_cache(rt0_bo, 0ULL, rt0_l.total_size, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd_w0, pd_w1, pd_fb0;
    memset(&pd_w0, 0, sizeof(pd_w0));
    fill_vs_pos_col_desc(&pd_w0.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_w0.fs, fs_bo, 0ULL);
    pd_w0.fs.mrt_regid[0] = 0u;
    pd_w0.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd_w0.prim_type = A7XX_PRIM_TRILIST;
    pd_w0.mrt_count = 2u;
    pd_w0.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd_w0.mrt_formats[1] = M2A_FMT_RGBA16_FLOAT;
    pd_w0.chip = &chip;

    pd_w1 = pd_w0;
    pd_w1.fs.mrt_regid[0] = M2A_A7XX_REG_INVALID;
    pd_w1.fs.mrt_regid[1] = 0u;

    pd_fb0 = pd_w0;
    pd_fb0.fs.mrt_regid[0] = 0u;
    pd_fb0.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd_fb0.fs.uses_fb_fetch = true;
    pd_fb0.fs.fbfetch_mrt_mask = 0x1u;

    struct a7xx_graphics_pipeline pipe_w0, pipe_w1, pipe_fb0;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w0, &pd_w0) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w1, &pd_w1) == M2A_OK);
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb0, &pd_fb0) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast_cso;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast_cso, &rd) == M2A_OK);
    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 64u, 64u};
    struct a7xx_viewport_scissor_cso vp_cso;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 64u; rp.height = 64u; rp.color_count = 2u;
    rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.colors[1].format = M2A_FMT_RGBA16_FLOAT;
    rp.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
    rp.colors[1].memoryless = true;
    rp.mode_pref = A7XX_RP_MODE_AUTO;
    rp.chip = &chip;

    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    M2A_ASSERT(enc->fbfetch_demote_possible);
    a7xx_render_bind_rasterizer(enc, &rast_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp_cso);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);

    /* Draw 0 (pre-fb_fetch): keeps NO_FLUSH (no speculative gid=10). */
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw0 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT(enc->fbfetch_demote_possible);
    const uint32_t *dcs_w = (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->draw_cs_bo) + enc->draw_cs_off);
    M2A_ASSERT(!cs_has_set_draw_state_gid(dcs_w, dw0, 10u, M2A_A7XX_DS_GMEM));
    M2A_ASSERT(!cs_has_set_draw_state_gid(dcs_w, dw0, 10u, M2A_A7XX_DS_ALL));
    M2A_ASSERT(!enc->gmem_gid10_enabled);

    /* Draw 1: touches memoryless MRT1 -> flips may_demote=false, disables gid=10 and runs NO_FLUSH. */
    a7xx_render_bind_pipeline(enc, &pipe_w1);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw1 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT(!enc->fbfetch_demote_possible);
    M2A_ASSERT(!enc->gmem_gid10_enabled);

    /* Draw 2: fb_fetch reads MRT0 written by Draw 0 -> Group 0 FLUSH_PER_OVERLAP -> 0 SW RAW barriers! */
    a7xx_render_bind_pipeline(enc, &pipe_fb0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw2 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w + dw1, dw2 - dw1, M2A_VGT_CCU_CLEAN_COLOR), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w + dw1, dw2 - dw1, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w + dw1, dw2 - dw1, M2A_CP_WAIT_FOR_IDLE), 0ULL);

    /* Draw 3: non-fb WAR write to MRT0 emits gid=10 (no WFI)! */
    a7xx_render_bind_pipeline(enc, &pipe_w0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw3 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w + dw2, dw3 - dw2, M2A_CP_WAIT_FOR_IDLE), 0ULL);
    M2A_ASSERT(cs_has_set_draw_state_gid(dcs_w + dw2, dw3 - dw2, 10u, M2A_A7XX_DS_GMEM));
    M2A_ASSERT(enc->gmem_gid10_enabled);

    /* Draw 4: fb_fetch reads MRT0 -> disables gid=10 (1u << 17) and emits 0 RAW barriers! */
    a7xx_render_bind_pipeline(enc, &pipe_fb0);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    uint32_t dw4 = m2a_cs_dwords(&enc->draw_cs);
    M2A_ASSERT(!enc->gmem_gid10_enabled);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(dcs_w + dw3, dw4 - dw3, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w + dw3, dw4 - dw3, M2A_CP_WAIT_FOR_IDLE), 0ULL);

    struct a7xx_rp_end_stats st;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
    M2A_ASSERT(st.used_gmem);
    M2A_ASSERT_EQ_U64(st.fb_raw_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st.fb_war_barriers, 0ULL);
    M2A_ASSERT_EQ_U64(st.gmem_nf_draws, 2ULL);
    M2A_ASSERT_EQ_U64(st.gmem_ov_draws, 1ULL);

    uint64_t ep = 0ULL;
    M2A_ASSERT(m2a_cmdbuf_commit(cb, &ep) == M2A_OK);
    M2A_ASSERT(m2a_cmdbuf_wait_completed(cb, UINT64_MAX) == M2A_OK);
    struct m2a_fake_fault_info fi;
    M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));

    m2a_cmdbuf_release(cb);
    m2a_bo_release(vb_bo);
    m2a_bo_release(rt0_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void r75_count_tile_clears_and_end_resolves(const uint32_t *words,
                                                     uint32_t count,
                                                     uint32_t *out_clears,
                                                     uint32_t *out_end_resolves_pre_resolve) {
    bool in_tile_pre_resolve = false;
    uint32_t clears = 0u;
    uint32_t end_resolves = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        uint32_t w = words[i];
        if ((w & 0xf0000000u) == M2A_PM4_TYPE4_HDR_TAG) {
            uint32_t n = w & 0x7fu;
            uint32_t base = (w >> 8) & 0x3ffffu;
            if (in_tile_pre_resolve) {
                for (uint32_t k = 0u; k < n && i + 1u + k < count; k++) {
                    if (base + k == M2A_REG_A7XX_RB_BLIT_INFO &&
                        (words[i + 1u + k] & 0xfu) == 2u) {
                        clears++;
                    }
                }
            }
            i += n;
        } else if ((w & 0xf0000000u) == M2A_PM4_TYPE7_HDR_TAG) {
            uint32_t n = w & 0x3fffu;
            uint32_t op = (w >> 16) & 0x7fu;
            if (op == M2A_CP_SET_MARKER && n >= 1u && i + 1u < count) {
                uint32_t mrk = words[i + 1u] & 0x1fu;
                if (mrk == (M2A_A7XX_RM_BIN_RENDER_START | M2A_A7XX_RM_USES_GMEM)) {
                    in_tile_pre_resolve = true;
                } else if (mrk == (M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM) ||
                           mrk == M2A_A7XX_RM_BIN_RENDER_END) {
                    in_tile_pre_resolve = false;
                }
            } else if (in_tile_pre_resolve && op == M2A_CP_EVENT_WRITE7 && n >= 1u && i + 1u < count) {
                uint32_t ev = words[i + 1u] & M2A_CP_EVENT_WRITE7_0_EVENT__MASK;
                if (ev == M2A_VGT_CCU_END_RESOLVE_GROUP) {
                    end_resolves++;
                }
            }
            i += n;
        }
    }
    *out_clears = clears;
    *out_end_resolves_pre_resolve = end_resolves;
}

static void test_r75_gmem_unaligned_dont_care_edge_tiles_only(void) {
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

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd_fb;
    memset(&pd_fb, 0, sizeof(pd_fb));
    fill_vs_pos_col_desc(&pd_fb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_fb.fs, fs_bo, 0ULL);
    pd_fb.fs.mrt_regid[0] = 0u;
    pd_fb.fs.mrt_regid[1] = 1u;
    pd_fb.fs.uses_fb_fetch = true;
    pd_fb.fs.fbfetch_mrt_mask = 0x1u;
    pd_fb.prim_type = A7XX_PRIM_TRILIST;
    pd_fb.mrt_count = 2u;
    pd_fb.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
    pd_fb.mrt_formats[1] = M2A_FMT_RGBA8_UNORM;
    pd_fb.chip = &chip;
    struct a7xx_graphics_pipeline pipe_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_fb, &pd_fb) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast_cso;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast_cso, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    uint32_t *ib_words = (uint32_t *)calloc(65536u, sizeof(uint32_t));
    M2A_ASSERT(ib_words != NULL);

    /* Case 1: 2584x4056 (2584 & 15 != 0, 4056 & 3 == 0): only rightmost edge column clears & syncs. */
    {
        struct a7xx_tex_desc td0 = {
            .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
            .width = 2584u, .height = 4056u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
            .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
        };
        struct a7xx_tex_layout rt0_l;
        M2A_ASSERT(a7xx_tex_layout_init(&rt0_l, &td0, &chip) == M2A_OK);
        struct m2a_bo *rt0_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, rt0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt0_bo) == M2A_OK);

        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 2584u; rp.height = 4056u; rp.color_count = 2u;
        rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.colors[1].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
        rp.colors[1].memoryless = true;
        rp.uses_fb_fetch = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.auto_hw_binning = false;
        rp.chip = &chip;

        bool plan_use_gmem = false;
        struct a7xx_gmem_config cfg;
        M2A_ASSERT(a7xx_render_plan_gmem(&rp, &chip, &plan_use_gmem, &cfg) == M2A_OK);
        M2A_ASSERT(plan_use_gmem);
        M2A_ASSERT(cfg.nbins_x >= 3u && cfg.nbins_y >= 12u);

        struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
        vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 2584.0f, 4056.0f, 0.0f, 1.0f};
        vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 2584u, 4056u};
        struct a7xx_viewport_scissor_cso vp_cso;
        M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);

        /* 1a. Capture PM4 in ext_cs and assert only cfg.nbins_y edge tiles clear & invalidate. */
        struct m2a_cmdbuf *cb_pm4 = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_pm4) == M2A_OK);
        memset(ib_words, 0, 65536u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 65536u, NULL, NULL, NULL};
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb_pm4, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_fb);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem && st.final_nbins == cfg.nbins);

        uint32_t clears = 0u, end_resolves = 0u;
        r75_count_tile_clears_and_end_resolves(ib_words, m2a_cs_dwords(&ext_cs),
                                               &clears, &end_resolves);
        M2A_ASSERT_EQ_U64(clears, cfg.nbins_y);
        M2A_ASSERT_EQ_U64(end_resolves, cfg.nbins_y);
        M2A_ASSERT(clears < cfg.nbins);
        m2a_cmdbuf_release(cb_pm4);

        /* 1b. Submit normal CB via fake_a750 and verify 0 GPU faults. */
        rp.cs = NULL;
        struct m2a_cmdbuf *cb_run = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_run) == M2A_OK);
        enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb_run, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_fb);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb_run, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb_run, UINT64_MAX) == M2A_OK);
        struct m2a_fake_fault_info fi;
        M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
        m2a_cmdbuf_release(cb_run);
        m2a_bo_release(rt0_bo);
    }

    /* Case 2: 100x50 single-tile unaligned pass: edge tile still cleared & synced. */
    {
        struct a7xx_tex_desc td1 = {
            .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
            .width = 100u, .height = 50u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
            .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
        };
        struct a7xx_tex_layout rt1_l;
        M2A_ASSERT(a7xx_tex_layout_init(&rt1_l, &td1, &chip) == M2A_OK);
        struct m2a_bo *rt1_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, rt1_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt1_bo) == M2A_OK);

        struct a7xx_graphics_pipeline_desc pd1 = pd_fb;
        pd1.mrt_count = 1u;
        struct a7xx_graphics_pipeline pipe1;
        M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe1, &pd1) == M2A_OK);

        struct a7xx_viewport_scissor_desc vpd1 = {.viewport_count = 1u};
        vpd1.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 100.0f, 50.0f, 0.0f, 1.0f};
        vpd1.scissors[0] = (struct a7xx_scissor){0u, 0u, 100u, 50u};
        struct a7xx_viewport_scissor_cso vp1_cso;
        M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp1_cso, &vpd1) == M2A_OK);

        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        memset(ib_words, 0, 65536u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 65536u, NULL, NULL, NULL};
        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 100u; rp.height = 50u; rp.color_count = 1u;
        rp.colors[0].bo = rt1_bo; rp.colors[0].layout = &rt1_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.uses_fb_fetch = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.auto_hw_binning = false;
        rp.chip = &chip;
        rp.cs = &ext_cs;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe1);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp1_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT_EQ_U64(st.final_nbins, 1ULL);

        uint32_t clears = 0u, end_resolves = 0u;
        r75_count_tile_clears_and_end_resolves(ib_words, m2a_cs_dwords(&ext_cs),
                                               &clears, &end_resolves);
        M2A_ASSERT_EQ_U64(clears, 1ULL);
        M2A_ASSERT_EQ_U64(end_resolves, 1ULL);
        m2a_cmdbuf_release(cb);
        m2a_bo_release(rt1_bo);
    }

    free(ib_words);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_r77_gmem_deferred_end_wfi_and_vsc_guard(void) {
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

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd.fs, fs_bo, 0ULL);
    pd.fs.mrt_regid[0] = 0u;
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = &chip;
    struct a7xx_graphics_pipeline pipe;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe, &pd) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast_cso;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast_cso, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 1u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct a7xx_tex_desc td = {
        .format = M2A_FMT_RGBA8_UNORM, .type = A7XX_TEX_TYPE_2D,
        .width = 512u, .height = 512u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_layout rt_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_l, &td, &chip) == M2A_OK);
    struct m2a_bo *bo_a = NULL, *bo_b = NULL, *bo_c = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &bo_a) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &bo_b) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_l.total_size, M2A_BO_GPU_READ_WRITE, false, &bo_c) == M2A_OK);

    struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 512u, 512u};
    struct a7xx_viewport_scissor_cso vp_cso;
    M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);

    struct m2a_cmdbuf *cb = NULL;
    M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
    uint32_t *w1 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    uint32_t *w2 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    uint32_t *w3 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    uint32_t *w4 = (uint32_t *)calloc(32768u, sizeof(uint32_t));
    M2A_ASSERT(w1 && w2 && w3 && w4);

    /* RP1: hw_bin GMEM writing bo_a -> ends with VGT_CCU_RESOLVE_CLEAN only (0 end WFI / WAIT_MEM_WRITES). */
    struct m2a_cs cs1 = {w1, w1, w1 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = 512u; rp.height = 512u; rp.color_count = 1u;
    rp.colors[0].bo = bo_a; rp.colors[0].layout = &rt_l;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    rp.force_hw_binning = true;
    rp.tracked_read_hazards = true;
    rp.chip = &chip;
    rp.cs = &cs1;
    struct a7xx_render_encoder *enc = NULL;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp_cso);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st1;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st1) == M2A_OK);
    M2A_ASSERT(st1.used_gmem && st1.used_hw_binning);
    uint32_t dw1 = m2a_cs_dwords(&cs1);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(w1, dw1, M2A_VGT_CCU_RESOLVE_CLEAN), 1ULL);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(w1, dw1, M2A_CP_WAIT_FOR_IDLE), 2ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(w1, dw1, M2A_CP_WAIT_MEM_WRITES), 1ULL);

    /* RP2: independent hw_bin GMEM writing bo_b -> VSC guard emits 1 WFI before CP_SET_PSEUDO_REG. */
    struct m2a_cs cs2 = {w2, w2, w2 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp2 = rp;
    rp2.colors[0].bo = bo_b;
    rp2.cs = &cs2;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp2, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp_cso);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st2;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st2) == M2A_OK);
    M2A_ASSERT(st2.used_gmem && st2.used_hw_binning);
    uint32_t dw2 = m2a_cs_dwords(&cs2);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(w2, dw2, M2A_CP_WAIT_FOR_IDLE), 2ULL);

    /* RP3: independent SYSMEM writing fresh bo_c -> drains GMEM RB_BLIT resolve (1 WFI) and
     * piggybacks CACHE_INVALIDATE7 onto that mandatory WFI (0 WAIT_MEM_WRITES). */
    struct m2a_cs cs3 = {w3, w3, w3 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp3 = rp;
    rp3.colors[0].bo = bo_c;
    rp3.colors[0].load_op = A7XX_LOAD_DONT_CARE;
    rp3.force_hw_binning = false;
    rp3.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;
    rp3.cs = &cs3;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp3, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp_cso);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st3;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st3) == M2A_OK);
    M2A_ASSERT(!st3.used_gmem);
    uint32_t dw3 = m2a_cs_dwords(&cs3);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(w3, dw3, M2A_VGT_CACHE_INVALIDATE7), 1ULL);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(w3, dw3, M2A_CP_WAIT_FOR_IDLE), 1ULL);
    M2A_ASSERT_EQ_U64(count_pkt7_op(w3, dw3, M2A_CP_WAIT_MEM_WRITES), 0ULL);

    /* RP4: pipelined SYSMEM reusing bo_a (written by GMEM RP1) -> RP3 already invalidated CCU + UCHE! */
    struct m2a_cs cs4 = {w4, w4, w4 + 32768u, NULL, NULL, NULL};
    struct m2a_render_pass rp4 = rp3;
    rp4.colors[0].bo = bo_a;
    rp4.colors[0].load_op = A7XX_LOAD_LOAD;
    rp4.cs = &cs4;
    M2A_ASSERT(a7xx_render_pass_begin(cb, &rp4, &enc) == M2A_OK);
    a7xx_render_bind_pipeline(enc, &pipe);
    a7xx_render_bind_rasterizer(enc, &rast_cso);
    a7xx_render_bind_viewport_scissor(enc, &vp_cso);
    a7xx_render_bind_blend(enc, &blend_cso);
    a7xx_render_bind_depth_stencil(enc, &ds_cso);
    a7xx_render_bind_vertex_input(enc, &vi_cso);
    a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
    a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
    struct a7xx_rp_end_stats st4;
    M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st4) == M2A_OK);
    M2A_ASSERT(!st4.used_gmem);
    uint32_t dw4 = m2a_cs_dwords(&cs4);
    M2A_ASSERT_EQ_U64(count_pkt7_event7(w4, dw4, M2A_VGT_CACHE_INVALIDATE7), 0ULL);
    M2A_ASSERT_EQ_U64(gmem_cs_count_pkt7(w4, dw4, M2A_CP_WAIT_FOR_IDLE), 0ULL);

    struct m2a_bo *ex[4] = {NULL, NULL, NULL, NULL};
    const uint32_t *warr[4] = {w1, w2, w3, w4};
    const uint32_t dwarr[4] = {dw1, dw2, dw3, dw4};
    for (uint32_t i = 0u; i < 4u; i++) {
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

    free(w1); free(w2); free(w3); free(w4);
    m2a_cmdbuf_release(cb);
    m2a_bo_release(bo_a);
    m2a_bo_release(bo_b);
    m2a_bo_release(bo_c);
    m2a_bo_release(vb_bo);
    m2a_bo_release(fs_bo);
    m2a_bo_release(vs_bo);
    m2a_queue_destroy(q);
    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
}

static void test_t6_2584x4056_and_1800x2880_multirt_gmem_pruning_and_hazards(void) {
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

    struct m2a_bo *vs_bo = NULL, *fs_bo = NULL, *vb_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &vs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &fs_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &vb_bo) == M2A_OK);
    memcpy(m2a_bo_cpu_map(vs_bo), vs_pos_col_bin, sizeof(vs_pos_col_bin));
    memcpy(m2a_bo_cpu_map(fs_bo), fs_col_bin, sizeof(fs_col_bin));
    m2a_bo_sync_cache(vs_bo, 0ULL, sizeof(vs_pos_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(fs_bo, 0ULL, sizeof(fs_col_bin), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(vb_bo, 0ULL, 4096ULL, M2A_CACHE_CLEAN);

    /* Pipelines: MRT0-only write (+ fb_fetch on MRT0 only) vs 2-MRT write. */
    struct a7xx_graphics_pipeline_desc pd_w0_fb;
    memset(&pd_w0_fb, 0, sizeof(pd_w0_fb));
    fill_vs_pos_col_desc(&pd_w0_fb.vs, vs_bo, 0ULL);
    fill_fs_col_desc(&pd_w0_fb.fs, fs_bo, 0ULL);
    pd_w0_fb.fs.mrt_regid[0] = 0u;
    pd_w0_fb.fs.mrt_regid[1] = M2A_A7XX_REG_INVALID;
    pd_w0_fb.fs.uses_fb_fetch = true;
    pd_w0_fb.fs.fbfetch_mrt_mask = 0x1u;
    pd_w0_fb.prim_type = A7XX_PRIM_TRILIST;
    pd_w0_fb.mrt_count = 2u;
    pd_w0_fb.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
    pd_w0_fb.mrt_formats[1] = M2A_FMT_RGBA8_UNORM;
    pd_w0_fb.chip = &chip;
    struct a7xx_graphics_pipeline pipe_w0_fb;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w0_fb, &pd_w0_fb) == M2A_OK);

    struct a7xx_graphics_pipeline_desc pd_w0 = pd_w0_fb;
    pd_w0.fs.uses_fb_fetch = false;
    pd_w0.fs.fbfetch_mrt_mask = 0u;
    struct a7xx_graphics_pipeline pipe_w0;
    M2A_ASSERT(a7xx_graphics_pipeline_bake(&pipe_w0, &pd_w0) == M2A_OK);

    struct a7xx_rasterizer_desc rd = {.cull_mode = A7XX_CULL_NONE, .polygon_mode = A7XX_POLY_FILL, .line_width = 1.0f};
    struct a7xx_rasterizer_cso rast_cso;
    M2A_ASSERT(a7xx_rasterizer_cso_bake(&rast_cso, &rd) == M2A_OK);
    struct a7xx_blend_desc bd = {.mrt_count = 2u, .sample_mask = 0xffffu};
    bd.attachments[0].write_mask = 0xfu;
    bd.attachments[1].write_mask = 0xfu;
    struct a7xx_blend_cso blend_cso;
    M2A_ASSERT(a7xx_blend_cso_bake(&blend_cso, &bd) == M2A_OK);
    struct a7xx_depth_stencil_desc dsd = {.depth_compare_op = A7XX_CMP_ALWAYS};
    struct a7xx_depth_stencil_cso ds_cso;
    M2A_ASSERT(a7xx_depth_stencil_cso_bake(&ds_cso, &dsd) == M2A_OK);
    struct a7xx_vertex_input_desc vid = {.binding_count = 1u, .attrib_count = 2u};
    vid.bindings[0].stride = 32u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    struct a7xx_vertex_input_cso vi_cso;
    M2A_ASSERT(a7xx_vertex_input_cso_bake(&vi_cso, &vid) == M2A_OK);

    struct a7xx_tex_desc td_lg0 = {
        .format = M2A_FMT_RGBA16_FLOAT, .type = A7XX_TEX_TYPE_2D,
        .width = 2584u, .height = 4056u, .mip_levels = 1u, .array_layers = 1u, .samples = 1u,
        .usage_flags = M2A_TEX_USAGE_RENDER_TARGET,
    };
    struct a7xx_tex_desc td_lg1 = td_lg0;
    td_lg1.format = M2A_FMT_RGBA8_UNORM;
    struct a7xx_tex_desc td_ds_lg = td_lg0;
    td_ds_lg.format = M2A_FMT_D32_FLOAT;
    struct a7xx_tex_layout rt_lg0_l, rt_lg1_l, ds_lg_l;
    M2A_ASSERT(a7xx_tex_layout_init(&rt_lg0_l, &td_lg0, &chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&rt_lg1_l, &td_lg1, &chip) == M2A_OK);
    M2A_ASSERT(a7xx_tex_layout_init(&ds_lg_l, &td_ds_lg, &chip) == M2A_OK);
    struct m2a_bo *rt_lg0_bo = NULL, *rt_lg1_bo = NULL, *ds_lg_bo = NULL;
    M2A_ASSERT(m2a_bo_alloc(dev, rt_lg0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_lg0_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, rt_lg1_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_lg1_bo) == M2A_OK);
    M2A_ASSERT(m2a_bo_alloc(dev, ds_lg_l.total_size, M2A_BO_GPU_READ_WRITE, false, &ds_lg_bo) == M2A_OK);

    uint32_t *ib_words = (uint32_t *)calloc(65536u, sizeof(uint32_t));
    M2A_ASSERT(ib_words != NULL);

    /* Case 1: 2584x4056 2-MRT (RGBA16F + RGBA8) plans 48 bins (3x16), and dead memoryless MRT1
     * with LOAD_CLEAR + uses_fb_fetch (fbfetch_mrt_mask=0x1) prunes 48 -> 32 bins. */
    {
        struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
        vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 2584.0f, 4056.0f, 0.0f, 1.0f};
        vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 2584u, 4056u};
        struct a7xx_viewport_scissor_cso vp_cso;
        M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);

        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 2584u; rp.height = 4056u; rp.color_count = 2u;
        rp.colors[0].bo = rt_lg0_bo; rp.colors[0].layout = &rt_lg0_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.colors[1].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[1].load_op = A7XX_LOAD_CLEAR; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
        rp.colors[1].memoryless = true;
        rp.uses_fb_fetch = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;

        bool plan_use_gmem = false;
        struct a7xx_gmem_config cfg_2mrt;
        M2A_ASSERT(a7xx_render_plan_gmem(&rp, &chip, &plan_use_gmem, &cfg_2mrt) == M2A_OK);
        M2A_ASSERT(plan_use_gmem);
        M2A_ASSERT_EQ_U64(cfg_2mrt.nbins, 48ULL);

        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        memset(ib_words, 0, 65536u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 65536u, NULL, NULL, NULL};
        rp.cs = &ext_cs;
        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_w0_fb);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem);
        M2A_ASSERT_EQ_U64(st.orig_nbins, 48ULL);
        M2A_ASSERT_EQ_U64(st.final_nbins, 32ULL);
        M2A_ASSERT_EQ_U64(st.pruned_memless_count, 1ULL);
        /* Only MRT0 tile clear (2u) & store (0u) (1 per tile = 32), dead MRT1 LOAD_CLEAR elided. */
        uint32_t dw = m2a_cs_dwords(&ext_cs);
        M2A_ASSERT_EQ_U64(gmem_cs_count_vgt_blit(ib_words, dw, 2u), 32ULL);
        M2A_ASSERT_EQ_U64(gmem_cs_count_vgt_blit(ib_words, dw, 0u), 32ULL);
        m2a_cmdbuf_release(cb);

        /* Also verify non-memoryless STORE_DONT_CARE unused MRT1 prunes 48 -> 32 with pruned_memless_count == 0. */
        struct m2a_cmdbuf *cb_nm = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb_nm) == M2A_OK);
        rp.uses_fb_fetch = false;
        rp.colors[1].memoryless = false;
        rp.colors[1].bo = rt_lg1_bo;
        rp.colors[1].layout = &rt_lg1_l;
        rp.colors[1].load_op = A7XX_LOAD_LOAD;
        rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
        rp.cs = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb_nm, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st_nm;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st_nm) == M2A_OK);
        M2A_ASSERT(st_nm.used_gmem);
        M2A_ASSERT_EQ_U64(st_nm.orig_nbins, 48ULL);
        M2A_ASSERT_EQ_U64(st_nm.final_nbins, 32ULL);
        M2A_ASSERT_EQ_U64(st_nm.pruned_memless_count, 0ULL);
        uint64_t ep = 0ULL;
        M2A_ASSERT(m2a_cmdbuf_commit(cb_nm, &ep) == M2A_OK);
        M2A_ASSERT(m2a_cmdbuf_wait_completed(cb_nm, UINT64_MAX) == M2A_OK);
        struct m2a_fake_fault_info fi;
        M2A_ASSERT(!m2a_fake_a750_last_fault(fctx, &fi));
        m2a_cmdbuf_release(cb_nm);
    }

    /* Case 2: 1800x2880 2-MRT (RGBA16F + RGBA8) plans 24 bins (4x6), and dead STORE_DONT_CARE
     * MRT1 prunes 24 -> 16 bins. */
    {
        struct a7xx_tex_desc td_md0 = td_lg0;
        td_md0.width = 1800u; td_md0.height = 2880u;
        struct a7xx_tex_desc td_md1 = td_md0;
        td_md1.format = M2A_FMT_RGBA8_UNORM;
        struct a7xx_tex_layout rt_md0_l, rt_md1_l;
        M2A_ASSERT(a7xx_tex_layout_init(&rt_md0_l, &td_md0, &chip) == M2A_OK);
        M2A_ASSERT(a7xx_tex_layout_init(&rt_md1_l, &td_md1, &chip) == M2A_OK);
        struct m2a_bo *rt_md0_bo = NULL, *rt_md1_bo = NULL;
        M2A_ASSERT(m2a_bo_alloc(dev, rt_md0_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_md0_bo) == M2A_OK);
        M2A_ASSERT(m2a_bo_alloc(dev, rt_md1_l.total_size, M2A_BO_GPU_READ_WRITE, false, &rt_md1_bo) == M2A_OK);

        struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
        vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 1800.0f, 2880.0f, 0.0f, 1.0f};
        vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 1800u, 2880u};
        struct a7xx_viewport_scissor_cso vp_cso;
        M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);

        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 1800u; rp.height = 2880u; rp.color_count = 2u;
        rp.colors[0].bo = rt_md0_bo; rp.colors[0].layout = &rt_md0_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.colors[1].bo = rt_md1_bo; rp.colors[1].layout = &rt_md1_l;
        rp.colors[1].format = M2A_FMT_RGBA8_UNORM;
        rp.colors[1].load_op = A7XX_LOAD_DONT_CARE; rp.colors[1].store_op = A7XX_STORE_DONT_CARE;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.chip = &chip;

        bool plan_use_gmem = false;
        struct a7xx_gmem_config cfg_1800;
        M2A_ASSERT(a7xx_render_plan_gmem(&rp, &chip, &plan_use_gmem, &cfg_1800) == M2A_OK);
        M2A_ASSERT(plan_use_gmem);
        M2A_ASSERT_EQ_U64(cfg_1800.nbins, 24ULL);

        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        struct a7xx_rp_end_stats st;
        M2A_ASSERT(a7xx_render_pass_end_with_stats(enc, &st) == M2A_OK);
        M2A_ASSERT(st.used_gmem);
        M2A_ASSERT_EQ_U64(st.orig_nbins, 24ULL);
        M2A_ASSERT_EQ_U64(st.final_nbins, 18ULL);
        m2a_cmdbuf_release(cb);
        m2a_bo_release(rt_md1_bo);
        m2a_bo_release(rt_md0_bo);
    }

    /* Case 3 & 4: GMEM -> GMEM LOAD_CLEAR + STORE_STORE reuse of rt_lg0_bo + ds_lg_bo emits 0
     * VGT_CACHE_INVALIDATE7 at RP2 begin, and dirty VB in GMEM defers flush out of draw_cs. */
    {
        struct a7xx_viewport_scissor_desc vpd = {.viewport_count = 1u};
        vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, 2584.0f, 4056.0f, 0.0f, 1.0f};
        vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, 2584u, 4056u};
        struct a7xx_viewport_scissor_cso vp_cso;
        M2A_ASSERT(a7xx_viewport_scissor_cso_bake(&vp_cso, &vpd) == M2A_OK);

        struct m2a_cmdbuf *cb = NULL;
        M2A_ASSERT(m2a_cmdbuf_begin(q, &cb) == M2A_OK);
        struct m2a_flush_state *fst = m2a_cmdbuf_flush_state(cb);

        struct m2a_render_pass rp;
        memset(&rp, 0, sizeof(rp));
        rp.width = 2584u; rp.height = 4056u; rp.color_count = 1u;
        rp.colors[0].bo = rt_lg0_bo; rp.colors[0].layout = &rt_lg0_l;
        rp.colors[0].format = M2A_FMT_RGBA16_FLOAT;
        rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
        rp.has_ds = true;
        rp.ds.bo = ds_lg_bo; rp.ds.layout = &ds_lg_l; rp.ds.format = M2A_FMT_D32_FLOAT;
        rp.ds.depth_load_op = A7XX_LOAD_CLEAR; rp.ds.depth_store_op = A7XX_STORE_STORE;
        rp.ds.stencil_load_op = A7XX_LOAD_DONT_CARE; rp.ds.stencil_store_op = A7XX_STORE_DONT_CARE;
        rp.ds.separate_ds_store_ops = true;
        rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
        rp.tracked_read_hazards = true;
        rp.chip = &chip;

        struct a7xx_render_encoder *enc = NULL;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);

        /* RP2: reuses rt_lg0_bo + ds_lg_bo with LOAD_CLEAR + STORE_STORE, and binds a dirty VB. */
        m2a_flush_record_write(fst, vb_bo, M2A_FLUSH_UCHE | M2A_INVAL_UCHE);
        memset(ib_words, 0, 65536u * sizeof(uint32_t));
        struct m2a_cs ext_cs = {ib_words, ib_words, ib_words + 65536u, NULL, NULL, NULL};
        rp.cs = &ext_cs;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        /* Verify dirty VB flush was deferred out of draw_cs! */
        uint32_t dcs_dw = enc->draw_cs_bo ? m2a_cs_dwords(&enc->draw_cs) : 0u;
        if (enc->draw_cs_bo && dcs_dw > 0u) {
            const uint32_t *dcs_w = (const uint32_t *)((const uint8_t *)m2a_bo_cpu_map(enc->draw_cs_bo) +
                                                       enc->draw_cs_off);
            M2A_ASSERT_EQ_U64(count_pkt7_op(dcs_w, dcs_dw, M2A_CP_WAIT_MEM_WRITES), 0ULL);
        }
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
        uint32_t dw = m2a_cs_dwords(&ext_cs);
        /* Only 1 begin flush for the dirty VB (not repeated inside draw_cs per tile). */
        M2A_ASSERT_EQ_U64(count_pkt7_op(ib_words, dw, M2A_CP_WAIT_MEM_WRITES), 1ULL);

        /* RP3: reuses rt_lg0_bo + ds_lg_bo with LOAD_CLEAR + STORE_STORE and NO dirty VB -> 0 CACHE_INVALIDATE7. */
        memset(ib_words, 0, 65536u * sizeof(uint32_t));
        struct m2a_cs ext_cs3 = {ib_words, ib_words, ib_words + 65536u, NULL, NULL, NULL};
        rp.cs = &ext_cs3;
        M2A_ASSERT(a7xx_render_pass_begin(cb, &rp, &enc) == M2A_OK);
        a7xx_render_bind_pipeline(enc, &pipe_w0);
        a7xx_render_bind_rasterizer(enc, &rast_cso);
        a7xx_render_bind_viewport_scissor(enc, &vp_cso);
        a7xx_render_bind_blend(enc, &blend_cso);
        a7xx_render_bind_depth_stencil(enc, &ds_cso);
        a7xx_render_bind_vertex_input(enc, &vi_cso);
        a7xx_render_bind_vb(enc, 0u, vb_bo, 0ULL, 4096u, 32u);
        a7xx_render_draw(enc, 3u, 1u, 0u, 0u);
        M2A_ASSERT(a7xx_render_pass_end(enc) == M2A_OK);
        uint32_t dw3 = m2a_cs_dwords(&ext_cs3);
        M2A_ASSERT_EQ_U64(count_pkt7_event7(ib_words, dw3, M2A_VGT_CACHE_INVALIDATE7), 0ULL);

        m2a_cmdbuf_release(cb);
    }

    free(ib_words);
    m2a_bo_release(ds_lg_bo);
    m2a_bo_release(rt_lg1_bo);
    m2a_bo_release(rt_lg0_bo);
    m2a_bo_release(vb_bo);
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
    M2A_RUN_TEST(test_p2_multi_ib_native_and_overflow_coalesce);
    M2A_RUN_TEST(test_p2_gmem_direct_small_load_and_ds_dontcare);
    M2A_RUN_TEST(test_p3_bo_pool_lru_and_large_best_fit);
    M2A_RUN_TEST(test_p3_deferred_sysmem_demotion_and_oob);
    M2A_RUN_TEST(test_p5vis3_war_barrier_and_rgb10a2_2d_ifmt);
    M2A_RUN_TEST(test_a840_gmem_fbfetch_overlap);
    M2A_RUN_TEST(test_linear_rgba16f_pitch_wrap_forces_sysmem);
    M2A_RUN_TEST(test_p5e_fbfetch_mrt_mask_per_mrt_barriers);
    M2A_RUN_TEST(test_p5g_auto_hw_binning_with_dead_memless_pruning_and_cached_vsc);
    M2A_RUN_TEST(test_vsc_empty_bin_cond_load_store);
    M2A_RUN_TEST(test_prebaked_pso_state_bo_skip_state_cs);
    M2A_RUN_TEST(test_gmem_scissor_union_tile_cull);
    M2A_RUN_TEST(test_gmem_p5s_fbfetch_init_sync_and_vsc_threshold);
    M2A_RUN_TEST(test_gmem_p5t_stall_elision_and_hoisted_tile_loop);
    M2A_RUN_TEST(test_p6e_sysmem_to_gmem_zero_begin_wfi_and_gmem_reuse);
    M2A_RUN_TEST(test_p6g_demoted_sysmem_inlines_draw_cs_no_ib2);
    M2A_RUN_TEST(test_p6h_deferred_gmem_plan_demote_and_prune);
    M2A_RUN_TEST(test_p6j_deferred_oob_pre_gmem_blit_and_noop);
    M2A_RUN_TEST(test_r41_clear3d_pipelined_and_fallbacks);
    M2A_RUN_TEST(test_r55_gmem_overlap_midpass_demote_flip);
    M2A_RUN_TEST(test_r75_gmem_unaligned_dont_care_edge_tiles_only);
    M2A_RUN_TEST(test_r77_gmem_deferred_end_wfi_and_vsc_guard);
    M2A_RUN_TEST(test_t6_2584x4056_and_1800x2880_multirt_gmem_pruning_and_hazards);
}
