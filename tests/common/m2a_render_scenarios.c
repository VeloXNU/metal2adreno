#include "m2a_scenario_runner.h"
#include "m2a_a750_shaders.h"
#include "m2a_pixel_diff.h"
#include "hw/adreno/adreno_render.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define M2A_RT_W 128u
#define M2A_RT_H 128u

struct cpu_vtx {
    float x, y, z, w;
    float a[4];
    float b[4];
    float c[4];
};

struct render_env {
    struct m2a_device *dev;
    struct m2a_queue  *q;
    struct m2a_bo     *shader_bo;
    struct m2a_bo     *ts_bo;
    uint64_t          *ts_map;
    uint32_t           shader_cursor;
};

static uint8_t f32_to_u8(float v) {
    if (v <= 0.0f) {
        return 0u;
    }
    if (v >= 1.0f) {
        return 255u;
    }
    return (uint8_t)lroundf(v * 255.0f);
}

static float srgb_u8_to_linear(uint8_t u) {
    float c = (float)u / 255.0f;
    return (c <= 0.04045f) ? (c / 12.92f) : powf((c + 0.055f) / 1.055f, 2.4f);
}

static uint8_t linear_to_srgb_u8(float c) {
    if (c <= 0.0f) {
        return 0u;
    }
    if (c >= 1.0f) {
        return 255u;
    }
    float s = (c < 0.0031308f) ? (12.92f * c) : (1.055f * powf(c, 1.0f / 2.4f) - 0.055f);
    return f32_to_u8(s);
}

static void poison_bo(struct m2a_bo *bo, uint64_t bytes) {
    uint32_t *p = (uint32_t *)m2a_bo_cpu_map(bo);
    if (!p) {
        return;
    }
    uint64_t words = bytes / 4ULL;
    for (uint64_t i = 0ULL; i < words; i++) {
        p[i] = 0xDEADBEEFu;
    }
    m2a_bo_sync_cache(bo, 0ULL, bytes, M2A_CACHE_CLEAN);
}

static uint32_t count_poison_remaining(const uint32_t *actual, const uint32_t *expected,
                                       uint32_t num_pixels) {
    uint32_t rem = 0u;
    for (uint32_t i = 0u; i < num_pixels; i++) {
        if (actual[i] == 0xDEADBEEFu && expected[i] != 0xDEADBEEFu) {
            rem++;
        }
    }
    return rem;
}

static m2a_status_t env_init(struct render_env *env, struct m2a_device *dev) {
    memset(env, 0, sizeof(*env));
    env->dev = dev;
    m2a_status_t st = m2a_queue_create(dev, 0u, &env->q);
    if (st != M2A_OK) {
        return st;
    }
    st = m2a_bo_alloc(dev, 16384ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED, false, &env->shader_bo);
    if (st != M2A_OK) {
        m2a_queue_destroy(env->q);
        return st;
    }
    st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &env->ts_bo);
    if (st != M2A_OK) {
        m2a_bo_release(env->shader_bo);
        m2a_queue_destroy(env->q);
        return st;
    }
    env->ts_map = (uint64_t *)m2a_bo_cpu_map(env->ts_bo);
    memset(env->ts_map, 0, 64u);
    m2a_bo_sync_cache(env->ts_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

    /* Emit static HW init once on the render queue (dispatch Gen7 vs Gen8 via chip). */
    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    struct m2a_bo *init_bo = NULL;
    struct m2a_cmdbuf *init_cb = NULL;
    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &init_bo) == M2A_OK) {
        struct m2a_cs ics;
        if (m2a_cs_init(&ics, init_bo) == M2A_OK && m2a_cmdbuf_begin(env->q, &init_cb) == M2A_OK) {
            m2a_hw_ops_for_chip(chip)->emit_init_hw(&ics, chip);
            m2a_bo_sync_cache(init_bo, 0ULL, (uint64_t)m2a_cs_dwords(&ics) * 4ULL, M2A_CACHE_CLEAN);
            (void)m2a_cmdbuf_add_ib(init_cb, init_bo, m2a_cs_dwords(&ics));
            uint64_t ep = 0ULL;
            if (m2a_cmdbuf_commit(init_cb, &ep) == M2A_OK) {
                (void)m2a_cmdbuf_wait_completed(init_cb, UINT64_MAX);
            }
            m2a_cmdbuf_release(init_cb);
        }
        m2a_bo_release(init_bo);
    }
    return M2A_OK;
}

static void env_destroy(struct render_env *env) {
    if (env->ts_bo) {
        m2a_bo_release(env->ts_bo);
    }
    if (env->shader_bo) {
        m2a_bo_release(env->shader_bo);
    }
    if (env->q) {
        m2a_queue_destroy(env->q);
    }
}

static uint64_t upload_shader_words(struct render_env *env, const uint32_t *words, uint32_t count) {
    uint64_t off = (uint64_t)env->shader_cursor;
    uint8_t *dst = (uint8_t *)m2a_bo_cpu_map(env->shader_bo) + off;
    uint32_t bytes = count * 4u;
    memcpy(dst, words, bytes);
    m2a_bo_sync_cache(env->shader_bo, off, bytes, M2A_CACHE_CLEAN);
    env->shader_cursor += (bytes + 127u) & ~127u;
    return off;
}

static m2a_status_t upload_new_bo(struct m2a_device *dev, uint64_t bytes, uint32_t flags,
                                  const void *data, struct m2a_bo **out_bo) {
    m2a_status_t st = m2a_bo_alloc(dev, bytes < 4096ULL ? 4096ULL : bytes, flags, false, out_bo);
    if (st != M2A_OK) {
        return st;
    }
    if (data && bytes > 0ULL) {
        memcpy(m2a_bo_cpu_map(*out_bo), data, (size_t)bytes);
        m2a_bo_sync_cache(*out_bo, 0ULL, bytes, M2A_CACHE_CLEAN);
    }
    return M2A_OK;
}

static void init_default_cso_set(uint32_t w, uint32_t h,
                                 struct a7xx_rasterizer_cso *rast,
                                 struct a7xx_blend_cso *blend,
                                 struct a7xx_depth_stencil_cso *ds,
                                 struct a7xx_viewport_scissor_cso *vp) {
    struct a7xx_rasterizer_desc rd;
    memset(&rd, 0, sizeof(rd));
    rd.cull_mode = A7XX_CULL_NONE;
    rd.depth_clip_enable = true;
    rd.polygon_mode = A7XX_POLY_FILL;
    rd.line_width = 1.0f;
    (void)a7xx_rasterizer_cso_bake(rast, &rd);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u;
    bd.attachments[0].write_mask = 0xfu;
    bd.sample_mask = 0xffffu;
    (void)a7xx_blend_cso_bake(blend, &bd);

    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.depth_compare_op = A7XX_CMP_ALWAYS;
    (void)a7xx_depth_stencil_cso_bake(ds, &dsd);

    struct a7xx_viewport_scissor_desc vpd;
    memset(&vpd, 0, sizeof(vpd));
    vpd.viewport_count = 1u;
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, w, h};
    (void)a7xx_viewport_scissor_cso_bake(vp, &vpd);
}

static void init_vi_pos_a(struct a7xx_vertex_input_cso *vi) {
    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    vid.binding_count = 1u;
    vid.bindings[0].stride = sizeof(struct cpu_vtx);
    vid.attrib_count = 2u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 0u, M2A_FMT_RGBA32_FLOAT, 16u};
    (void)a7xx_vertex_input_cso_bake(vi, &vid);
}

static m2a_status_t submit_and_wait(struct render_env *env, struct m2a_cmdbuf *cb,
                                    struct m2a_scenario_result *res) {
    uint64_t epoch = 0ULL;
    m2a_status_t st = m2a_cmdbuf_commit(cb, &epoch);
    if (st != M2A_OK) {
        return st;
    }
    st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    if (st != M2A_OK) {
        return st;
    }
    m2a_bo_sync_cache(env->ts_bo, 0ULL, 64ULL, M2A_CACHE_INVALIDATE);
    uint64_t ts0 = env->ts_map[0];
    uint64_t ts1 = env->ts_map[1];
    res->gpu_ticks = (ts1 >= ts0) ? (ts1 - ts0) : 0ULL;
    res->gpu_time_us = ((double)res->gpu_ticks * 1000000.0) / 19200000.0;
    return M2A_OK;
}

/* --------------------------------------------------------------------------
 * CPU Software Golden Reference Helpers
 * -------------------------------------------------------------------------- */

static void cpu_clear_rgba8(uint8_t *img, uint32_t w, uint32_t h, const float col[4], bool srgb) {
    uint8_t px[4];
    px[0] = srgb ? linear_to_srgb_u8(col[0]) : f32_to_u8(col[0]);
    px[1] = srgb ? linear_to_srgb_u8(col[1]) : f32_to_u8(col[1]);
    px[2] = srgb ? linear_to_srgb_u8(col[2]) : f32_to_u8(col[2]);
    px[3] = f32_to_u8(col[3]);
    for (uint32_t i = 0u; i < w * h; i++) {
        memcpy(img + ((size_t)i * 4u), px, 4u);
    }
}

static double edge_fn(double ax, double ay, double bx, double by, double cx, double cy) {
    return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
}

static bool is_top_left(float ax, float ay, float bx, float by) {
    float dx = bx - ax;
    float dy = by - ay;
    return (dy < 0.0f) || (dy == 0.0f && dx > 0.0f);
}

typedef void (*cpu_fs_fn)(const float a[4], const float b[4], const float c[4],
                          const void *ctx, float out_col[4]);

struct cpu_rast_params {
    uint32_t w, h;
    struct a7xx_viewport vp;
    struct a7xx_scissor sc;
    bool blend_enable;
    bool premul_blend;
    bool depth_test;
    bool depth_write;
    bool stencil_test;
    bool stencil_write;
    uint8_t stencil_ref;
    bool srgb_rt;
};

static void cpu_draw_tri(uint8_t *rt, float *dbuf, uint8_t *sbuf,
                         const struct cpu_rast_params *p,
                         const struct cpu_vtx *v0_in, const struct cpu_vtx *v1_in,
                         const struct cpu_vtx *v2_in, cpu_fs_fn fs, const void *fs_ctx) {
    const struct cpu_vtx *v0 = v0_in, *v1 = v1_in, *v2 = v2_in;
    float sx0 = p->vp.x + (v0->x + 1.0f) * 0.5f * p->vp.width;
    float sy0 = p->vp.y + (v0->y + 1.0f) * 0.5f * p->vp.height;
    float sx1 = p->vp.x + (v1->x + 1.0f) * 0.5f * p->vp.width;
    float sy1 = p->vp.y + (v1->y + 1.0f) * 0.5f * p->vp.height;
    float sx2 = p->vp.x + (v2->x + 1.0f) * 0.5f * p->vp.width;
    float sy2 = p->vp.y + (v2->y + 1.0f) * 0.5f * p->vp.height;

    double area = edge_fn(sx0, sy0, sx1, sy1, sx2, sy2);
    if (fabs(area) < 1e-6) {
        return;
    }
    if (area < 0.0) {
        const struct cpu_vtx *tmp = v1;
        v1 = v2;
        v2 = tmp;
        float tx = sx1, ty = sy1;
        sx1 = sx2; sy1 = sy2;
        sx2 = tx;  sy2 = ty;
        area = -area;
    }

    uint32_t x_min = p->sc.x;
    uint32_t y_min = p->sc.y;
    uint32_t x_max = p->sc.x + p->sc.width;
    uint32_t y_max = p->sc.y + p->sc.height;
    if (x_max > p->w) x_max = p->w;
    if (y_max > p->h) y_max = p->h;

    for (uint32_t py = y_min; py < y_max; py++) {
        float cy = (float)py + 0.5f;
        for (uint32_t px = x_min; px < x_max; px++) {
            float cx = (float)px + 0.5f;
            double e0 = edge_fn(sx1, sy1, sx2, sy2, cx, cy);
            double e1 = edge_fn(sx2, sy2, sx0, sy0, cx, cy);
            double e2 = edge_fn(sx0, sy0, sx1, sy1, cx, cy);
            if (e0 < 0.0 || (e0 == 0.0 && !is_top_left(sx1, sy1, sx2, sy2))) continue;
            if (e1 < 0.0 || (e1 == 0.0 && !is_top_left(sx2, sy2, sx0, sy0))) continue;
            if (e2 < 0.0 || (e2 == 0.0 && !is_top_left(sx0, sy0, sx1, sy1))) continue;

            float w0 = (float)(e0 / area), w1 = (float)(e1 / area), w2 = (float)(e2 / area);
            size_t pidx = (size_t)py * p->w + px;

            if (p->stencil_test && sbuf) {
                if (!p->stencil_write && sbuf[pidx] != p->stencil_ref) {
                    continue;
                }
                if (p->stencil_write) {
                    sbuf[pidx] = p->stencil_ref;
                }
            }
            if (p->depth_test && dbuf) {
                float z = w0 * v0->z + w1 * v1->z + w2 * v2->z;
                if (!(z < dbuf[pidx])) {
                    continue;
                }
                if (p->depth_write) {
                    dbuf[pidx] = z;
                }
            }

            float va[4], vb[4], vc[4];
            for (int k = 0; k < 4; k++) {
                va[k] = w0 * v0->a[k] + w1 * v1->a[k] + w2 * v2->a[k];
                vb[k] = v0->b[k];
                vc[k] = v0->c[k];
            }
            float src[4];
            fs(va, vb, vc, fs_ctx, src);

            uint8_t *dst_px = rt + pidx * 4u;
            if (p->blend_enable) {
                float d[4] = {
                    (float)dst_px[0] / 255.0f, (float)dst_px[1] / 255.0f,
                    (float)dst_px[2] / 255.0f, (float)dst_px[3] / 255.0f
                };
                float sf_rgb = p->premul_blend ? 1.0f : src[3];
                float df_rgb = 1.0f - src[3];
                float sf_a   = p->premul_blend ? 1.0f : src[3];
                float df_a   = 1.0f - src[3];
                for (int k = 0; k < 3; k++) {
                    src[k] = src[k] * sf_rgb + d[k] * df_rgb;
                }
                src[3] = src[3] * sf_a + d[3] * df_a;
            }
            dst_px[0] = p->srgb_rt ? linear_to_srgb_u8(src[0]) : f32_to_u8(src[0]);
            dst_px[1] = p->srgb_rt ? linear_to_srgb_u8(src[1]) : f32_to_u8(src[1]);
            dst_px[2] = p->srgb_rt ? linear_to_srgb_u8(src[2]) : f32_to_u8(src[2]);
            dst_px[3] = f32_to_u8(src[3]);
        }
    }
}

static void cpu_draw_quad(uint8_t *rt, float *dbuf, uint8_t *sbuf,
                          const struct cpu_rast_params *p,
                          const struct cpu_vtx q[4], cpu_fs_fn fs, const void *fs_ctx) {
    cpu_draw_tri(rt, dbuf, sbuf, p, &q[0], &q[1], &q[2], fs, fs_ctx);
    cpu_draw_tri(rt, dbuf, sbuf, p, &q[0], &q[2], &q[3], fs, fs_ctx);
}

static void cpu_fs_passthrough(const float a[4], const float b[4], const float c[4],
                               const void *ctx, float out_col[4]) {
    (void)b; (void)c; (void)ctx;
    memcpy(out_col, a, sizeof(float) * 4u);
}

static void cpu_fs_mrt1(const float a[4], const float b[4], const float c[4],
                        const void *ctx, float out_col[4]) {
    (void)b; (void)c; (void)ctx;
    out_col[0] = 1.0f - a[0];
    out_col[1] = a[2];
    out_col[2] = a[1];
    out_col[3] = a[3];
}

struct cpu_tex_ctx {
    const uint8_t *rgba;
    uint32_t       w, h;
    bool           bilinear;
    bool           repeat;
    bool           srgb;
};

static void sample_texel(const struct cpu_tex_ctx *tc, int32_t x, int32_t y, float out[4]) {
    if (tc->repeat) {
        x = ((x % (int32_t)tc->w) + (int32_t)tc->w) % (int32_t)tc->w;
        y = ((y % (int32_t)tc->h) + (int32_t)tc->h) % (int32_t)tc->h;
    } else {
        if (x < 0) x = 0;
        if (x >= (int32_t)tc->w) x = (int32_t)tc->w - 1;
        if (y < 0) y = 0;
        if (y >= (int32_t)tc->h) y = (int32_t)tc->h - 1;
    }
    const uint8_t *p = tc->rgba + ((size_t)y * tc->w + (size_t)x) * 4u;
    out[0] = tc->srgb ? srgb_u8_to_linear(p[0]) : (float)p[0] / 255.0f;
    out[1] = tc->srgb ? srgb_u8_to_linear(p[1]) : (float)p[1] / 255.0f;
    out[2] = tc->srgb ? srgb_u8_to_linear(p[2]) : (float)p[2] / 255.0f;
    out[3] = (float)p[3] / 255.0f;
}

static void cpu_fs_tex(const float a[4], const float b[4], const float c[4],
                       const void *ctx, float out_col[4]) {
    (void)b; (void)c;
    const struct cpu_tex_ctx *tc = (const struct cpu_tex_ctx *)ctx;
    float u = a[0], v = a[1];
    if (!tc->bilinear) {
        int32_t ix = (int32_t)floorf(u * (float)tc->w);
        int32_t iy = (int32_t)floorf(v * (float)tc->h);
        sample_texel(tc, ix, iy, out_col);
        return;
    }
    float fu = u * (float)tc->w - 0.5f;
    float fv = v * (float)tc->h - 0.5f;
    int32_t x0 = (int32_t)floorf(fu);
    int32_t y0 = (int32_t)floorf(fv);
    float tx = fu - (float)x0;
    float ty = fv - (float)y0;
    float c00[4], c10[4], c01[4], c11[4];
    sample_texel(tc, x0, y0, c00);
    sample_texel(tc, x0 + 1, y0, c10);
    sample_texel(tc, x0, y0 + 1, c01);
    sample_texel(tc, x0 + 1, y0 + 1, c11);
    for (int k = 0; k < 4; k++) {
        float top = c00[k] * (1.0f - tx) + c10[k] * tx;
        float bot = c01[k] * (1.0f - tx) + c11[k] * tx;
        out_col[k] = top * (1.0f - ty) + bot * ty;
    }
}

static void cpu_fs_sdf(const float a[4], const float b[4], const float c[4],
                       const void *ctx, float out_col[4]) {
    (void)ctx;
    float half_w = b[0], half_h = b[1], rad = b[2], aa_w = b[3];
    float px = (a[0] - 0.5f) * 2.0f * half_w;
    float py = (a[1] - 0.5f) * 2.0f * half_h;
    float qx = fabsf(px) - (half_w - rad);
    float qy = fabsf(py) - (half_h - rad);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float maxq = qx > qy ? qx : qy;
    float sdf = sqrtf(ox * ox + oy * oy) + (maxq < 0.0f ? maxq : 0.0f) - rad;
    float cov = 0.5f - sdf / aa_w;
    if (cov < 0.0f) cov = 0.0f;
    if (cov > 1.0f) cov = 1.0f;
    float alpha = c[3] * cov;
    out_col[0] = c[0] * alpha;
    out_col[1] = c[1] * alpha;
    out_col[2] = c[2] * alpha;
    out_col[3] = alpha;
}

static void eval_render_result(const uint8_t *actual, const uint8_t *expected,
                               uint32_t w, uint32_t h, uint32_t stride,
                               struct m2a_scenario_result *res) {
    uint32_t *act_compact = (uint32_t *)malloc((size_t)w * h * 4u);
    uint32_t *exp_compact = (uint32_t *)malloc((size_t)w * h * 4u);
    for (uint32_t y = 0u; y < h; y++) {
        memcpy(act_compact + (size_t)y * w, actual + (size_t)y * stride, (size_t)w * 4u);
        memcpy(exp_compact + (size_t)y * w, expected + (size_t)y * w * 4u, (size_t)w * 4u);
    }
    res->poison_remaining += count_poison_remaining(act_compact, exp_compact, w * h);
    free(act_compact);
    free(exp_compact);

    /* Compare tightly packed rows against packed golden. */
    uint8_t *packed_act = (uint8_t *)malloc((size_t)w * h * 4u);
    for (uint32_t y = 0u; y < h; y++) {
        memcpy(packed_act + (size_t)y * w * 4u, actual + (size_t)y * stride, (size_t)w * 4u);
    }
    struct m2a_image_diff_stats ds;
    m2a_diff_rgba8(packed_act, expected, w, h, w * 4u, &ds);
    free(packed_act);

    res->int_max_abs_diff = ds.max_abs_u8;
    res->psnr_db = ds.psnr_db;
    res->ssim = ds.ssim;
    res->passed = (res->poison_remaining == 0u) &&
                  (ds.psnr_db >= 45.0) && (ds.ssim >= 0.995);
    res->status = res->passed ? M2A_OK : M2A_ERR_IO;
}

static m2a_status_t make_linear_rt(struct m2a_device *dev, enum a7xx_pixel_format fmt,
                                   uint32_t w, uint32_t h, uint32_t mips,
                                   struct a7xx_tex_layout *out_l, struct m2a_bo **out_bo) {
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = fmt;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = w;
    td.height = h;
    td.mip_levels = mips ? mips : 1u;
    td.array_layers = 1u;
    td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_LINEAR;
    m2a_status_t st = a7xx_tex_layout_init(out_l, &td, m2a_device_chip_info(dev));
    if (st != M2A_OK) {
        return st;
    }
    uint64_t sz = out_l->total_size < 4096ULL ? 4096ULL : out_l->total_size;
    st = m2a_bo_alloc(dev, sz, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, out_bo);
    if (st == M2A_OK) {
        poison_bo(*out_bo, out_l->total_size);
    }
    return st;
}

/* --------------------------------------------------------------------------
 * C02: Clear + RGB Interpolated Triangle
 * -------------------------------------------------------------------------- */

static m2a_status_t run_c02(struct render_env *env, struct m2a_scenario_result *res) {
    struct a7xx_tex_layout rt_l;
    struct m2a_bo *rt_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &rt_l, &rt_bo);
    if (st != M2A_OK) return st;

    struct cpu_vtx verts[3] = {
        {-0.75f,  0.75f, 0.5f, 1.0f, {1, 0, 0, 1}, {0}, {0}},
        { 0.75f,  0.75f, 0.5f, 1.0f, {0, 1, 0, 1}, {0}, {0}},
        { 0.00f, -0.75f, 0.5f, 1.0f, {0, 0, 1, 1}, {0}, {0}},
    };
    struct m2a_bo *vb = NULL;
    st = upload_new_bo(env->dev, sizeof(verts), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, verts, &vb);
    if (st != M2A_OK) { m2a_bo_release(rt_bo); return st; }

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_pos_col_bin, 32u));
    fill_fs_col_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_col_bin, 32u));
    pd.prim_type = A7XX_PRIM_TRILIST;
    pd.mrt_count = 1u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(M2A_RT_W, M2A_RT_H, &rast, &blend, &ds, &vp);
    init_vi_pos_a(&vi);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend; draw.ds = &ds;
    draw.vp = &vp; draw.vi = &vi;
    draw.vb_count = 1u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(verts), sizeof(struct cpu_vtx)};
    draw.vertex_or_index_count = 3u;
    draw.instance_count = 1u;

    const float clear_col[4] = {0.1f, 0.2f, 0.4f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = M2A_RT_W; rp.height = M2A_RT_H; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.draws = &draw; rp.draw_count = 1u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *gold = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        cpu_clear_rgba8(gold, M2A_RT_W, M2A_RT_H, clear_col, false);
        struct cpu_rast_params cp = {M2A_RT_W, M2A_RT_H, {0, 0, M2A_RT_W, M2A_RT_H, 0, 1},
                                     {0, 0, M2A_RT_W, M2A_RT_H}, false, false, false, false, false, false, 0, false};
        cpu_draw_tri(gold, NULL, NULL, &cp, &verts[0], &verts[1], &verts[2], cpu_fs_passthrough, NULL);
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt_bo), gold, M2A_RT_W, M2A_RT_H, rt_l.pitch0, res);
        free(gold);
    }
    m2a_bo_release(vb);
    m2a_bo_release(rt_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C03: Textured Quad (Nearest+Repeat & Bilinear+ClampToEdge)
 * -------------------------------------------------------------------------- */

static m2a_status_t run_c03(struct render_env *env, struct m2a_scenario_result *res) {
    struct a7xx_tex_layout rt_l, src_l;
    struct m2a_bo *rt_bo = NULL, *src_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &rt_l, &rt_bo);
    if (st != M2A_OK) return st;

    const uint32_t TW = 32u, TH = 32u;
    st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, TW, TH, 1u, &src_l, &src_bo);
    if (st != M2A_OK) { m2a_bo_release(rt_bo); return st; }

    uint8_t *gold_src = (uint8_t *)malloc((size_t)TW * TH * 4u);
    uint8_t *src_map = (uint8_t *)m2a_bo_cpu_map(src_bo);
    for (uint32_t y = 0u; y < TH; y++) {
        for (uint32_t x = 0u; x < TW; x++) {
            uint8_t *gp = gold_src + ((size_t)y * TW + x) * 4u;
            bool blk = (((x / 8u) + (y / 8u)) & 1u) != 0u;
            gp[0] = (uint8_t)(x * 8u);
            gp[1] = (uint8_t)(y * 8u);
            gp[2] = blk ? 220u : 40u;
            gp[3] = 255u;
            memcpy(src_map + (size_t)y * src_l.pitch0 + (size_t)x * 4u, gp, 4u);
        }
    }
    m2a_bo_sync_cache(src_bo, 0ULL, src_l.total_size, M2A_CACHE_CLEAN);

    /* Pack two Set 1 (64B texture) & Set 2 (16B sampler) BOs cleanly at slot 0 each. */
    uint32_t tconst[16], samp0[4], samp1[4];
    struct a7xx_tex_view_desc tv = {.layout = &src_l, .base_iova = src_bo->iova, .mip_count = 1u, .layer_count = 1u};
    (void)a7xx_pack_tex_const64(tconst, &tv);

    const struct m2a_chip_info *chip = m2a_device_chip_info(env->dev);
    const struct adreno_gen_ops *gen = adreno_gen_ops_for_chip(chip);
    struct a7xx_sampler_desc sd0 = {.mag_filter = A7XX_TEX_FILTER_NEAREST, .min_filter = A7XX_TEX_FILTER_NEAREST,
                                    .mip_filter = A7XX_MIPFILTER_NONE, .wrap_s = A7XX_TEX_WRAP_REPEAT,
                                    .wrap_t = A7XX_TEX_WRAP_REPEAT, .wrap_r = A7XX_TEX_WRAP_REPEAT,
                                    .gen = gen};
    struct a7xx_sampler_desc sd1 = {.mag_filter = A7XX_TEX_FILTER_LINEAR, .min_filter = A7XX_TEX_FILTER_LINEAR,
                                    .mip_filter = A7XX_MIPFILTER_NONE, .wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE,
                                    .wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE, .wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE,
                                    .gen = gen};
    a7xx_pack_tex_samp16(samp0, &sd0);
    a7xx_pack_tex_samp16(samp1, &sd1);

    struct m2a_bo *td_bo = NULL, *sd_bo0 = NULL, *sd_bo1 = NULL, *vb = NULL;
    upload_new_bo(env->dev, sizeof(tconst), M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, tconst, &td_bo);
    upload_new_bo(env->dev, sizeof(samp0), M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, samp0, &sd_bo0);
    upload_new_bo(env->dev, sizeof(samp1), M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, samp1, &sd_bo1);

    struct cpu_vtx q0[4] = {
        {-1.0f, -1.0f, 0.5f, 1.0f, {0.0f, 0.0f, 0, 1}, {0}, {0}},
        { 0.0f, -1.0f, 0.5f, 1.0f, {2.0f, 0.0f, 0, 1}, {0}, {0}},
        { 0.0f,  1.0f, 0.5f, 1.0f, {2.0f, 2.0f, 0, 1}, {0}, {0}},
        {-1.0f,  1.0f, 0.5f, 1.0f, {0.0f, 2.0f, 0, 1}, {0}, {0}},
    };
    struct cpu_vtx q1[4] = {
        { 0.0f, -1.0f, 0.5f, 1.0f, {-0.2f, -0.2f, 0, 1}, {0}, {0}},
        { 1.0f, -1.0f, 0.5f, 1.0f, { 1.2f, -0.2f, 0, 1}, {0}, {0}},
        { 1.0f,  1.0f, 0.5f, 1.0f, { 1.2f,  1.2f, 0, 1}, {0}, {0}},
        { 0.0f,  1.0f, 0.5f, 1.0f, {-0.2f,  1.2f, 0, 1}, {0}, {0}},
    };
    struct cpu_vtx all_v[12] = {q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
                                q1[0], q1[1], q1[2], q1[0], q1[2], q1[3]};
    upload_new_bo(env->dev, sizeof(all_v), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, all_v, &vb);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_uv_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_pos_uv_bin, 32u));
    fill_fs_tex_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_tex_bin, 32u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(M2A_RT_W, M2A_RT_H, &rast, &blend, &ds, &vp);
    init_vi_pos_a(&vi);

    struct a7xx_render_draw_cmd draws[2];
    memset(draws, 0, sizeof(draws));
    for (int i = 0; i < 2; i++) {
        draws[i].pipeline = &pipe; draws[i].rast = &rast; draws[i].blend = &blend;
        draws[i].ds = &ds; draws[i].vp = &vp; draws[i].vi = &vi;
        draws[i].vb_count = 1u;
        draws[i].vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(all_v), sizeof(struct cpu_vtx)};
        draws[i].bindless_mask = (1u << 1) | (1u << 2);
        draws[i].bindless[1] = (struct a7xx_bindless_ref){td_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
        draws[i].bindless[2] = (struct a7xx_bindless_ref){i == 0 ? sd_bo0 : sd_bo1, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};
        draws[i].vertex_or_index_count = 6u;
        draws[i].first_vertex_or_index = (uint32_t)i * 6u;
        draws[i].instance_count = 1u;
    }

    const float clear_col[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = M2A_RT_W; rp.height = M2A_RT_H; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.draws = draws; rp.draw_count = 2u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *gold = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        cpu_clear_rgba8(gold, M2A_RT_W, M2A_RT_H, clear_col, false);
        struct cpu_rast_params cp = {M2A_RT_W, M2A_RT_H, {0, 0, M2A_RT_W, M2A_RT_H, 0, 1},
                                     {0, 0, M2A_RT_W, M2A_RT_H}, false, false, false, false, false, false, 0, false};
        struct cpu_tex_ctx tc0 = {gold_src, TW, TH, false, true, false};
        struct cpu_tex_ctx tc1 = {gold_src, TW, TH, true, false, false};
        cpu_draw_quad(gold, NULL, NULL, &cp, q0, cpu_fs_tex, &tc0);
        cpu_draw_quad(gold, NULL, NULL, &cp, q1, cpu_fs_tex, &tc1);
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt_bo), gold, M2A_RT_W, M2A_RT_H, rt_l.pitch0, res);
        free(gold);
    }
    free(gold_src);
    m2a_bo_release(vb); m2a_bo_release(td_bo); m2a_bo_release(sd_bo0); m2a_bo_release(sd_bo1);
    m2a_bo_release(src_bo); m2a_bo_release(rt_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C04: Alpha Blending (SrcAlpha + Premul) + Scissor + Viewport
 * -------------------------------------------------------------------------- */

static m2a_status_t run_c04(struct render_env *env, struct m2a_scenario_result *res) {
    struct a7xx_tex_layout rt_l;
    struct m2a_bo *rt_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &rt_l, &rt_bo);
    if (st != M2A_OK) return st;

    struct cpu_vtx q_bg[4] = {
        {-1, -1, 0.5f, 1, {0.0f, 0.9f, 0.1f, 1.0f}, {0}, {0}},
        { 1, -1, 0.5f, 1, {0.0f, 0.9f, 0.1f, 1.0f}, {0}, {0}},
        { 1,  1, 0.5f, 1, {0.0f, 0.9f, 0.1f, 1.0f}, {0}, {0}},
        {-1,  1, 0.5f, 1, {0.0f, 0.9f, 0.1f, 1.0f}, {0}, {0}},
    };
    struct cpu_vtx q_straight[4] = {
        {-1, -1, 0.5f, 1, {1.0f, 0.4f, 0.0f, 0.5f}, {0}, {0}},
        { 1, -1, 0.5f, 1, {1.0f, 0.4f, 0.0f, 0.5f}, {0}, {0}},
        { 1,  1, 0.5f, 1, {1.0f, 0.4f, 0.0f, 0.5f}, {0}, {0}},
        {-1,  1, 0.5f, 1, {1.0f, 0.4f, 0.0f, 0.5f}, {0}, {0}},
    };
    struct cpu_vtx q_premul[4] = {
        {-1, -1, 0.5f, 1, {0.0f, 0.3f, 0.45f, 0.5f}, {0}, {0}},
        { 1, -1, 0.5f, 1, {0.0f, 0.3f, 0.45f, 0.5f}, {0}, {0}},
        { 1,  1, 0.5f, 1, {0.0f, 0.3f, 0.45f, 0.5f}, {0}, {0}},
        {-1,  1, 0.5f, 1, {0.0f, 0.3f, 0.45f, 0.5f}, {0}, {0}},
    };
    struct cpu_vtx all_v[18] = {
        q_bg[0], q_bg[1], q_bg[2], q_bg[0], q_bg[2], q_bg[3],
        q_straight[0], q_straight[1], q_straight[2], q_straight[0], q_straight[2], q_straight[3],
        q_premul[0], q_premul[1], q_premul[2], q_premul[0], q_premul[2], q_premul[3],
    };
    struct m2a_bo *vb = NULL;
    upload_new_bo(env->dev, sizeof(all_v), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, all_v, &vb);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_pos_col_bin, 32u));
    fill_fs_col_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_col_bin, 32u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend_opaque, blend_straight, blend_premul;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp0, vp1, vp2;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(M2A_RT_W, M2A_RT_H, &rast, &blend_opaque, &ds, &vp0);
    init_vi_pos_a(&vi);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u; bd.sample_mask = 0xffffu;
    bd.attachments[0] = (struct a7xx_blend_attachment_desc){
        true, A7XX_FACTOR_SRC_ALPHA, A7XX_FACTOR_ONE_MINUS_SRC_ALPHA, A7XX_BLEND_ADD,
        A7XX_FACTOR_SRC_ALPHA, A7XX_FACTOR_ONE_MINUS_SRC_ALPHA, A7XX_BLEND_ADD, 0xfu, false
    };
    (void)a7xx_blend_cso_bake(&blend_straight, &bd);
    bd.attachments[0].src_color = A7XX_FACTOR_ONE;
    bd.attachments[0].src_alpha = A7XX_FACTOR_ONE;
    (void)a7xx_blend_cso_bake(&blend_premul, &bd);

    struct a7xx_viewport_scissor_desc vpd;
    memset(&vpd, 0, sizeof(vpd));
    vpd.viewport_count = 1u;
    vpd.viewports[0] = (struct a7xx_viewport){8, 8, 112, 112, 0, 1};
    vpd.scissors[0] = (struct a7xx_scissor){16, 16, 96, 96};
    (void)a7xx_viewport_scissor_cso_bake(&vp0, &vpd);
    vpd.scissors[0] = (struct a7xx_scissor){24, 24, 80, 60};
    (void)a7xx_viewport_scissor_cso_bake(&vp1, &vpd);
    vpd.scissors[0] = (struct a7xx_scissor){40, 40, 64, 64};
    (void)a7xx_viewport_scissor_cso_bake(&vp2, &vpd);

    struct a7xx_render_draw_cmd draws[3];
    memset(draws, 0, sizeof(draws));
    const struct a7xx_blend_cso *blends[3] = {&blend_opaque, &blend_straight, &blend_premul};
    const struct a7xx_viewport_scissor_cso *vps[3] = {&vp0, &vp1, &vp2};
    for (int i = 0; i < 3; i++) {
        draws[i].pipeline = &pipe; draws[i].rast = &rast; draws[i].blend = blends[i];
        draws[i].ds = &ds; draws[i].vp = vps[i]; draws[i].vi = &vi;
        draws[i].vb_count = 1u;
        draws[i].vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(all_v), sizeof(struct cpu_vtx)};
        draws[i].vertex_or_index_count = 6u;
        draws[i].first_vertex_or_index = (uint32_t)i * 6u;
        draws[i].instance_count = 1u;
    }

    const float clear_col[4] = {0.1f, 0.1f, 0.25f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = M2A_RT_W; rp.height = M2A_RT_H; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.draws = draws; rp.draw_count = 3u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *gold = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        cpu_clear_rgba8(gold, M2A_RT_W, M2A_RT_H, clear_col, false);
        struct cpu_rast_params cp0 = {M2A_RT_W, M2A_RT_H, {8, 8, 112, 112, 0, 1}, {16, 16, 96, 96},
                                      false, false, false, false, false, false, 0, false};
        struct cpu_rast_params cp1 = {M2A_RT_W, M2A_RT_H, {8, 8, 112, 112, 0, 1}, {24, 24, 80, 60},
                                      true, false, false, false, false, false, 0, false};
        struct cpu_rast_params cp2 = {M2A_RT_W, M2A_RT_H, {8, 8, 112, 112, 0, 1}, {40, 40, 64, 64},
                                      true, true, false, false, false, false, 0, false};
        cpu_draw_quad(gold, NULL, NULL, &cp0, q_bg, cpu_fs_passthrough, NULL);
        cpu_draw_quad(gold, NULL, NULL, &cp1, q_straight, cpu_fs_passthrough, NULL);
        cpu_draw_quad(gold, NULL, NULL, &cp2, q_premul, cpu_fs_passthrough, NULL);
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt_bo), gold, M2A_RT_W, M2A_RT_H, rt_l.pitch0, res);
        free(gold);
    }
    m2a_bo_release(vb); m2a_bo_release(rt_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C05: Depth Test/Write (LESS) + Stencil Mask
 * -------------------------------------------------------------------------- */

static m2a_status_t run_c05(struct render_env *env, struct m2a_scenario_result *res) {
    struct a7xx_tex_layout rt_l, ds_l;
    struct m2a_bo *rt_bo = NULL, *ds_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &rt_l, &rt_bo);
    if (st != M2A_OK) return st;

    struct a7xx_tex_desc dtd;
    memset(&dtd, 0, sizeof(dtd));
    dtd.format = M2A_FMT_D24_UNORM_S8_UINT; dtd.type = A7XX_TEX_TYPE_2D;
    dtd.width = M2A_RT_W; dtd.height = M2A_RT_H; dtd.mip_levels = 1u; dtd.array_layers = 1u;
    dtd.samples = 1u; dtd.usage_flags = M2A_TEX_USAGE_RENDER_TARGET;
    (void)a7xx_tex_layout_init(&ds_l, &dtd, m2a_device_chip_info(env->dev));
    st = m2a_bo_alloc(env->dev, ds_l.total_size, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &ds_bo);
    if (st != M2A_OK) { m2a_bo_release(rt_bo); return st; }
    poison_bo(ds_bo, ds_l.total_size);

    /* Draw 0: Green box [-0.625..0.625]^2 @ z=0.5 (sets depth=0.5, stencil=1).
     * Draw 1: Fullscreen Red @ z=0.25 with stencil EQUAL 1 + depth LESS (replaces inside box!).
     * Draw 2: Blue inner box [-0.375..0.375]^2 @ z=0.75 with depth LESS + stencil EQUAL 1 (rejected by depth!). */
    struct cpu_vtx q0[4] = {
        {-0.625f, -0.625f, 0.50f, 1, {0, 1, 0, 1}, {0}, {0}},
        { 0.625f, -0.625f, 0.50f, 1, {0, 1, 0, 1}, {0}, {0}},
        { 0.625f,  0.625f, 0.50f, 1, {0, 1, 0, 1}, {0}, {0}},
        {-0.625f,  0.625f, 0.50f, 1, {0, 1, 0, 1}, {0}, {0}},
    };
    struct cpu_vtx q1[4] = {
        {-1.0f, -1.0f, 0.25f, 1, {1, 0, 0, 1}, {0}, {0}},
        { 1.0f, -1.0f, 0.25f, 1, {1, 0, 0, 1}, {0}, {0}},
        { 1.0f,  1.0f, 0.25f, 1, {1, 0, 0, 1}, {0}, {0}},
        {-1.0f,  1.0f, 0.25f, 1, {1, 0, 0, 1}, {0}, {0}},
    };
    struct cpu_vtx q2[4] = {
        {-0.375f, -0.375f, 0.75f, 1, {0, 0, 1, 1}, {0}, {0}},
        { 0.375f, -0.375f, 0.75f, 1, {0, 0, 1, 1}, {0}, {0}},
        { 0.375f,  0.375f, 0.75f, 1, {0, 0, 1, 1}, {0}, {0}},
        {-0.375f,  0.375f, 0.75f, 1, {0, 0, 1, 1}, {0}, {0}},
    };
    struct cpu_vtx all_v[18] = {
        q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
        q1[0], q1[1], q1[2], q1[0], q1[2], q1[3],
        q2[0], q2[1], q2[2], q2[0], q2[2], q2[3],
    };
    struct m2a_bo *vb = NULL;
    upload_new_bo(env->dev, sizeof(all_v), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, all_v, &vb);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_pos_col_bin, 32u));
    fill_fs_col_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_col_bin, 32u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds_write, ds_test, ds_dummy;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(M2A_RT_W, M2A_RT_H, &rast, &blend, &ds_dummy, &vp);
    init_vi_pos_a(&vi);

    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.has_depth = true; dsd.has_stencil = true;
    dsd.depth_test_enable = true; dsd.depth_write_enable = true;
    dsd.depth_compare_op = A7XX_CMP_LESS;
    dsd.stencil_test_enable = true;
    dsd.front = (struct a7xx_stencil_face_desc){A7XX_CMP_ALWAYS, A7XX_STENCIL_KEEP,
                                                A7XX_STENCIL_REPLACE, A7XX_STENCIL_KEEP, 0xffu, 0xffu, 1u};
    dsd.back = dsd.front;
    (void)a7xx_depth_stencil_cso_bake(&ds_write, &dsd);

    dsd.front = (struct a7xx_stencil_face_desc){A7XX_CMP_EQUAL, A7XX_STENCIL_KEEP,
                                                A7XX_STENCIL_KEEP, A7XX_STENCIL_KEEP, 0xffu, 0x00u, 1u};
    dsd.back = dsd.front;
    (void)a7xx_depth_stencil_cso_bake(&ds_test, &dsd);

    struct a7xx_render_draw_cmd draws[3];
    memset(draws, 0, sizeof(draws));
    const struct a7xx_depth_stencil_cso *dss[3] = {&ds_write, &ds_test, &ds_test};
    for (int i = 0; i < 3; i++) {
        draws[i].pipeline = &pipe; draws[i].rast = &rast; draws[i].blend = &blend;
        draws[i].ds = dss[i]; draws[i].vp = &vp; draws[i].vi = &vi;
        draws[i].vb_count = 1u;
        draws[i].vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(all_v), sizeof(struct cpu_vtx)};
        draws[i].vertex_or_index_count = 6u;
        draws[i].first_vertex_or_index = (uint32_t)i * 6u;
        draws[i].instance_count = 1u;
    }

    const float clear_col[4] = {0.1f, 0.1f, 0.15f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = M2A_RT_W; rp.height = M2A_RT_H; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.has_ds = true;
    rp.ds.bo = ds_bo; rp.ds.layout = &ds_l; rp.ds.format = M2A_FMT_D24_UNORM_S8_UINT;
    rp.ds.depth_load_op = A7XX_LOAD_CLEAR; rp.ds.stencil_load_op = A7XX_LOAD_CLEAR;
    rp.ds.store_op = A7XX_STORE_STORE; rp.ds.clear_depth = 1.0f; rp.ds.clear_stencil = 0u;
    rp.draws = draws; rp.draw_count = 3u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *gold = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        float *dbuf = (float *)malloc((size_t)M2A_RT_W * M2A_RT_H * sizeof(float));
        uint8_t *sbuf = (uint8_t *)calloc((size_t)M2A_RT_W * M2A_RT_H, 1u);
        for (uint32_t i = 0u; i < M2A_RT_W * M2A_RT_H; i++) dbuf[i] = 1.0f;
        cpu_clear_rgba8(gold, M2A_RT_W, M2A_RT_H, clear_col, false);
        struct cpu_rast_params cpw = {M2A_RT_W, M2A_RT_H, {0, 0, M2A_RT_W, M2A_RT_H, 0, 1},
                                      {0, 0, M2A_RT_W, M2A_RT_H}, false, false, true, true, true, true, 1u, false};
        struct cpu_rast_params cpt = cpw;
        cpt.stencil_write = false;
        cpu_draw_quad(gold, dbuf, sbuf, &cpw, q0, cpu_fs_passthrough, NULL);
        cpu_draw_quad(gold, dbuf, sbuf, &cpt, q1, cpu_fs_passthrough, NULL);
        cpu_draw_quad(gold, dbuf, sbuf, &cpt, q2, cpu_fs_passthrough, NULL);
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt_bo), gold, M2A_RT_W, M2A_RT_H, rt_l.pitch0, res);
        free(sbuf); free(dbuf); free(gold);
    }
    m2a_bo_release(vb); m2a_bo_release(ds_bo); m2a_bo_release(rt_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C06: MRT (2 Simultaneous Color Attachments)
 * -------------------------------------------------------------------------- */

static m2a_status_t run_c06(struct render_env *env, struct m2a_scenario_result *res) {
    struct a7xx_tex_layout rt0_l, rt1_l;
    struct m2a_bo *rt0_bo = NULL, *rt1_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &rt0_l, &rt0_bo);
    if (st != M2A_OK) return st;
    st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &rt1_l, &rt1_bo);
    if (st != M2A_OK) { m2a_bo_release(rt0_bo); return st; }

    struct cpu_vtx verts[3] = {
        {-0.80f,  0.80f, 0.5f, 1.0f, {1, 0, 0, 1}, {0}, {0}},
        { 0.80f,  0.80f, 0.5f, 1.0f, {0, 1, 0, 1}, {0}, {0}},
        { 0.00f, -0.80f, 0.5f, 1.0f, {0, 0, 1, 1}, {0}, {0}},
    };
    struct m2a_bo *vb = NULL;
    upload_new_bo(env->dev, sizeof(verts), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, verts, &vb);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_pos_col_bin, 32u));
    fill_fs_mrt2_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_mrt2_bin, 32u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 2u;
    pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM; pd.mrt_formats[1] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(M2A_RT_W, M2A_RT_H, &rast, &blend, &ds, &vp);
    init_vi_pos_a(&vi);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 2u; bd.sample_mask = 0xffffu;
    bd.attachments[0].write_mask = 0xfu; bd.attachments[1].write_mask = 0xfu;
    (void)a7xx_blend_cso_bake(&blend, &bd);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend; draw.ds = &ds;
    draw.vp = &vp; draw.vi = &vi; draw.vb_count = 1u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(verts), sizeof(struct cpu_vtx)};
    draw.vertex_or_index_count = 3u; draw.instance_count = 1u;

    const float cl0[4] = {0.05f, 0.05f, 0.05f, 1.0f};
    const float cl1[4] = {0.20f, 0.10f, 0.05f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = M2A_RT_W; rp.height = M2A_RT_H; rp.color_count = 2u;
    rp.colors[0].bo = rt0_bo; rp.colors[0].layout = &rt0_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, cl0, sizeof(cl0));
    rp.colors[1].bo = rt1_bo; rp.colors[1].layout = &rt1_l; rp.colors[1].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[1].load_op = A7XX_LOAD_CLEAR; rp.colors[1].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[1].clear_color, cl1, sizeof(cl1));
    rp.draws = &draw; rp.draw_count = 1u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(rt0_bo, 0ULL, rt0_l.total_size, M2A_CACHE_INVALIDATE);
        m2a_bo_sync_cache(rt1_bo, 0ULL, rt1_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *g0 = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        uint8_t *g1 = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        cpu_clear_rgba8(g0, M2A_RT_W, M2A_RT_H, cl0, false);
        cpu_clear_rgba8(g1, M2A_RT_W, M2A_RT_H, cl1, false);
        struct cpu_rast_params cp = {M2A_RT_W, M2A_RT_H, {0, 0, M2A_RT_W, M2A_RT_H, 0, 1},
                                     {0, 0, M2A_RT_W, M2A_RT_H}, false, false, false, false, false, false, 0, false};
        cpu_draw_tri(g0, NULL, NULL, &cp, &verts[0], &verts[1], &verts[2], cpu_fs_passthrough, NULL);
        cpu_draw_tri(g1, NULL, NULL, &cp, &verts[0], &verts[1], &verts[2], cpu_fs_mrt1, NULL);

        struct m2a_scenario_result r0 = *res, r1 = *res;
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt0_bo), g0, M2A_RT_W, M2A_RT_H, rt0_l.pitch0, &r0);
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt1_bo), g1, M2A_RT_W, M2A_RT_H, rt1_l.pitch0, &r1);
        res->poison_remaining = r0.poison_remaining + r1.poison_remaining;
        res->int_max_abs_diff = r0.int_max_abs_diff > r1.int_max_abs_diff ? r0.int_max_abs_diff : r1.int_max_abs_diff;
        res->psnr_db = r0.psnr_db < r1.psnr_db ? r0.psnr_db : r1.psnr_db;
        res->ssim = r0.ssim < r1.ssim ? r0.ssim : r1.ssim;
        res->passed = r0.passed && r1.passed;
        res->status = res->passed ? M2A_OK : M2A_ERR_IO;
        free(g1); free(g0);
    }
    m2a_bo_release(vb); m2a_bo_release(rt1_bo); m2a_bo_release(rt0_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C07: Indexed + Instanced Draw
 * -------------------------------------------------------------------------- */

struct inst_vtx { float ox, oy, oz, ow; float r, g, b, a; };

static m2a_status_t run_c07(struct render_env *env, struct m2a_scenario_result *res) {
    struct a7xx_tex_layout rt_l;
    struct m2a_bo *rt_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &rt_l, &rt_bo);
    if (st != M2A_OK) return st;

    float v_pos[4][4] = {
        {-0.22f, -0.22f, 0.5f, 1.0f}, {0.22f, -0.22f, 0.5f, 1.0f},
        { 0.22f,  0.22f, 0.5f, 1.0f}, {-0.22f, 0.22f, 0.5f, 1.0f},
    };
    uint16_t indices[6] = {0u, 1u, 2u, 0u, 2u, 3u};
    struct inst_vtx insts[4] = {
        {-0.5f, -0.5f, 0, 0, 1.0f, 0.1f, 0.1f, 1.0f},
        { 0.5f, -0.5f, 0, 0, 0.1f, 1.0f, 0.1f, 1.0f},
        {-0.5f,  0.5f, 0, 0, 0.1f, 0.2f, 1.0f, 1.0f},
        { 0.5f,  0.5f, 0, 0, 1.0f, 0.9f, 0.1f, 1.0f},
    };
    struct m2a_bo *vb0 = NULL, *vb1 = NULL, *ibo = NULL;
    upload_new_bo(env->dev, sizeof(v_pos), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, v_pos, &vb0);
    upload_new_bo(env->dev, sizeof(insts), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, insts, &vb1);
    upload_new_bo(env->dev, sizeof(indices), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, indices, &ibo);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_instanced_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_instanced_bin, 32u));
    fill_fs_col_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_col_bin, 32u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(M2A_RT_W, M2A_RT_H, &rast, &blend, &ds, &vp);

    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    vid.binding_count = 2u;
    vid.bindings[0] = (struct a7xx_vertex_binding_desc){16u, false, 0u};
    vid.bindings[1] = (struct a7xx_vertex_binding_desc){sizeof(struct inst_vtx), true, 1u};
    vid.attrib_count = 3u;
    vid.attribs[0] = (struct a7xx_vertex_attrib_desc){0u, 0u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[1] = (struct a7xx_vertex_attrib_desc){1u, 1u, M2A_FMT_RGBA32_FLOAT, 0u};
    vid.attribs[2] = (struct a7xx_vertex_attrib_desc){2u, 1u, M2A_FMT_RGBA32_FLOAT, 16u};
    (void)a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend; draw.ds = &ds;
    draw.vp = &vp; draw.vi = &vi; draw.vb_count = 2u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb0, 0ULL, sizeof(v_pos), 16u};
    draw.vbs[1] = (struct a7xx_vertex_buffer_ref){vb1, 0ULL, sizeof(insts), sizeof(struct inst_vtx)};
    draw.indexed = true; draw.index_bo = ibo; draw.index_size = A7XX_INDEX_16;
    draw.max_index_count = 6u; draw.vertex_or_index_count = 6u; draw.instance_count = 4u;

    const float clear_col[4] = {0.08f, 0.08f, 0.12f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = M2A_RT_W; rp.height = M2A_RT_H; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.draws = &draw; rp.draw_count = 1u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *gold = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        cpu_clear_rgba8(gold, M2A_RT_W, M2A_RT_H, clear_col, false);
        struct cpu_rast_params cp = {M2A_RT_W, M2A_RT_H, {0, 0, M2A_RT_W, M2A_RT_H, 0, 1},
                                     {0, 0, M2A_RT_W, M2A_RT_H}, false, false, false, false, false, false, 0, false};
        for (int inst = 0; inst < 4; inst++) {
            struct cpu_vtx q[4];
            for (int v = 0; v < 4; v++) {
                memset(&q[v], 0, sizeof(q[v]));
                q[v].x = v_pos[v][0] + insts[inst].ox;
                q[v].y = v_pos[v][1] + insts[inst].oy;
                q[v].z = v_pos[v][2]; q[v].w = 1.0f;
                q[v].a[0] = insts[inst].r; q[v].a[1] = insts[inst].g;
                q[v].a[2] = insts[inst].b; q[v].a[3] = insts[inst].a;
            }
            cpu_draw_quad(gold, NULL, NULL, &cp, q, cpu_fs_passthrough, NULL);
        }
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt_bo), gold, M2A_RT_W, M2A_RT_H, rt_l.pitch0, res);
        free(gold);
    }
    m2a_bo_release(ibo); m2a_bo_release(vb1); m2a_bo_release(vb0); m2a_bo_release(rt_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C08: a7xx_blit (Buf->Tex Mips + Tex->Tex Copy) + sRGB/Mipmap Verify
 * -------------------------------------------------------------------------- */

static m2a_status_t run_c08(struct render_env *env, struct m2a_scenario_result *res) {
    const uint32_t SRC_W = 64u, SRC_H = 64u;
    struct a7xx_tex_layout src_l, rt_l, out_l;
    struct m2a_bo *src_bo = NULL, *rt_bo = NULL, *out_bo = NULL, *stg_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_SRGB, SRC_W, SRC_H, 3u, &src_l, &src_bo);
    if (st != M2A_OK) return st;
    st = make_linear_rt(env->dev, M2A_FMT_RGBA8_SRGB, M2A_RT_W, M2A_RT_H, 1u, &rt_l, &rt_bo);
    if (st != M2A_OK) { m2a_bo_release(src_bo); return st; }
    st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &out_l, &out_bo);
    if (st != M2A_OK) { m2a_bo_release(rt_bo); m2a_bo_release(src_bo); return st; }

    /* Prepare staging buffer with 3 distinct solid sRGB mip colors (coral, mint, royal blue). */
    const uint8_t mip_cols[3][4] = {
        {240u, 80u, 40u, 255u}, {40u, 220u, 140u, 255u}, {50u, 100u, 240u, 255u},
    };
    uint32_t stg_stride = SRC_W * 4u;
    uint32_t stg_off[3] = {0u, 64u * 64u * 4u, (64u * 64u + 32u * 32u) * 4u};
    uint64_t stg_bytes = (64ULL * 64ULL + 32ULL * 32ULL + 16ULL * 16ULL) * 4ULL;
    m2a_bo_alloc(env->dev, stg_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, false, &stg_bo);
    uint8_t *sp = (uint8_t *)m2a_bo_cpu_map(stg_bo);
    for (uint32_t m = 0u; m < 3u; m++) {
        uint32_t mw = SRC_W >> m;
        for (uint32_t p = 0u; p < mw * mw; p++) {
            memcpy(sp + stg_off[m] + (size_t)p * 4u, mip_cols[m], 4u);
        }
    }
    m2a_bo_sync_cache(stg_bo, 0ULL, stg_bytes, M2A_CACHE_CLEAN);

    /* Pack Set 1 mipmapped sRGB texture & Set 2 linear-mip sampler. */
    uint32_t tconst[16], samp[4];
    struct a7xx_tex_view_desc tv = {.layout = &src_l, .base_iova = src_bo->iova, .mip_count = 3u, .layer_count = 1u};
    (void)a7xx_pack_tex_const64(tconst, &tv);
    const struct m2a_chip_info *chip = m2a_device_chip_info(env->dev);
    struct a7xx_sampler_desc sd = {.mag_filter = A7XX_TEX_FILTER_NEAREST, .min_filter = A7XX_TEX_FILTER_NEAREST,
                                   .mip_filter = A7XX_MIPFILTER_NEAREST, .wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE,
                                   .wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE, .wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE,
                                   .max_lod = 3.0f,
                                   .gen = adreno_gen_ops_for_chip(chip)};
    a7xx_pack_tex_samp16(samp, &sd);

    struct m2a_bo *td_bo = NULL, *sd_bo = NULL, *vb = NULL;
    upload_new_bo(env->dev, sizeof(tconst), M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, tconst, &td_bo);
    upload_new_bo(env->dev, sizeof(samp), M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, samp, &sd_bo);

    /* 3 side-by-side quads sampling explicit LOD = 0, 1, 2 (passed in uv.z). */
    struct cpu_vtx q0[4] = {
        {-1.00f, -1, 0.5f, 1, {0.5f, 0.5f, 0.0f, 1}, {0}, {0}},
        {-0.33f, -1, 0.5f, 1, {0.5f, 0.5f, 0.0f, 1}, {0}, {0}},
        {-0.33f,  1, 0.5f, 1, {0.5f, 0.5f, 0.0f, 1}, {0}, {0}},
        {-1.00f,  1, 0.5f, 1, {0.5f, 0.5f, 0.0f, 1}, {0}, {0}},
    };
    struct cpu_vtx q1[4] = {
        {-0.33f, -1, 0.5f, 1, {0.5f, 0.5f, 1.0f, 1}, {0}, {0}},
        { 0.33f, -1, 0.5f, 1, {0.5f, 0.5f, 1.0f, 1}, {0}, {0}},
        { 0.33f,  1, 0.5f, 1, {0.5f, 0.5f, 1.0f, 1}, {0}, {0}},
        {-0.33f,  1, 0.5f, 1, {0.5f, 0.5f, 1.0f, 1}, {0}, {0}},
    };
    struct cpu_vtx q2[4] = {
        { 0.33f, -1, 0.5f, 1, {0.5f, 0.5f, 2.0f, 1}, {0}, {0}},
        { 1.00f, -1, 0.5f, 1, {0.5f, 0.5f, 2.0f, 1}, {0}, {0}},
        { 1.00f,  1, 0.5f, 1, {0.5f, 0.5f, 2.0f, 1}, {0}, {0}},
        { 0.33f,  1, 0.5f, 1, {0.5f, 0.5f, 2.0f, 1}, {0}, {0}},
    };
    struct cpu_vtx all_v[18] = {
        q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
        q1[0], q1[1], q1[2], q1[0], q1[2], q1[3],
        q2[0], q2[1], q2[2], q2[0], q2[2], q2[3],
    };
    upload_new_bo(env->dev, sizeof(all_v), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, all_v, &vb);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_uv_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_pos_uv_bin, 32u));
    fill_fs_tex_lod_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_tex_lod_bin, 32u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_SRGB;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(M2A_RT_W, M2A_RT_H, &rast, &blend, &ds, &vp);
    init_vi_pos_a(&vi);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend; draw.ds = &ds;
    draw.vp = &vp; draw.vi = &vi; draw.vb_count = 1u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(all_v), sizeof(struct cpu_vtx)};
    draw.bindless_mask = (1u << 1) | (1u << 2);
    draw.bindless[1] = (struct a7xx_bindless_ref){td_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draw.bindless[2] = (struct a7xx_bindless_ref){sd_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};
    draw.vertex_or_index_count = 18u; draw.instance_count = 1u;

    const float clear_col[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = M2A_RT_W; rp.height = M2A_RT_H; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_SRGB;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.draws = &draw; rp.draw_count = 1u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        /* 1) Copy buffer->texture for mip 0, 1, 2 via a7xx_blit. */
        for (uint32_t m = 0u; m < 3u; m++) {
            struct m2a_blit_op bop;
            memset(&bop, 0, sizeof(bop));
            bop.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
            bop.src_bo = stg_bo; bop.src_offset = stg_off[m];
            bop.src_format = M2A_FMT_RGBA8_UNORM; bop.src_pitch = (stg_stride >> m);
            bop.dst_bo = src_bo; bop.dst_layout = &src_l;
            bop.dst_format = M2A_FMT_RGBA8_UNORM; bop.dst_mip = m;
            bop.width = SRC_W >> m; bop.height = SRC_H >> m;
            bop.flush_after = (m == 2u);
            m2a_a7xx_hw_ops()->emit_blit(cb, &bop);
        }
        /* 2) Render 3 quads sampling mip 0, 1, 2 (sRGB->linear->sRGB roundtrip). */
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        /* 3) Copy texture->texture via a7xx_blit into final out_bo (verifies copy + flush). */
        struct m2a_blit_op copy_out;
        memset(&copy_out, 0, sizeof(copy_out));
        copy_out.kind = A7XX_BLIT_COPY_TEX;
        copy_out.src_bo = rt_bo; copy_out.src_layout = &rt_l; copy_out.src_format = M2A_FMT_RGBA8_UNORM;
        copy_out.dst_bo = out_bo; copy_out.dst_layout = &out_l; copy_out.dst_format = M2A_FMT_RGBA8_UNORM;
        copy_out.width = M2A_RT_W; copy_out.height = M2A_RT_H;
        m2a_a7xx_hw_ops()->emit_blit(cb, &copy_out);

        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(out_bo, 0ULL, out_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *gold = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        cpu_clear_rgba8(gold, M2A_RT_W, M2A_RT_H, clear_col, true);
        struct cpu_rast_params cp = {M2A_RT_W, M2A_RT_H, {0, 0, M2A_RT_W, M2A_RT_H, 0, 1},
                                     {0, 0, M2A_RT_W, M2A_RT_H}, false, false, false, false, false, false, 0, true};
        for (uint32_t m = 0u; m < 3u; m++) {
            const struct cpu_vtx *qs[3] = {q0, q1, q2};
            struct cpu_tex_ctx tc = {mip_cols[m], 1u, 1u, false, false, true};
            cpu_draw_quad(gold, NULL, NULL, &cp, qs[m], cpu_fs_tex, &tc);
        }
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(out_bo), gold, M2A_RT_W, M2A_RT_H, out_l.pitch0, res);
        free(gold);
    }
    m2a_bo_release(vb); m2a_bo_release(sd_bo); m2a_bo_release(td_bo);
    m2a_bo_release(stg_bo); m2a_bo_release(out_bo); m2a_bo_release(rt_bo); m2a_bo_release(src_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C10: UI Rounded-Rect / SDF Clip Shader (CoreAnimation / RenderBox Style)
 * -------------------------------------------------------------------------- */

static m2a_status_t run_c10(struct render_env *env, struct m2a_scenario_result *res) {
    struct a7xx_tex_layout rt_l;
    struct m2a_bo *rt_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, M2A_RT_W, M2A_RT_H, 1u, &rt_l, &rt_bo);
    if (st != M2A_OK) return st;

    struct cpu_vtx q0[4] = {
        {-0.8125f, -0.75f, 0.5f, 1, {0, 0, 0, 0}, {52.0f, 48.0f, 18.0f, 1.2f}, {0.15f, 0.35f, 0.75f, 0.95f}},
        { 0.8125f, -0.75f, 0.5f, 1, {1, 0, 0, 0}, {52.0f, 48.0f, 18.0f, 1.2f}, {0.15f, 0.35f, 0.75f, 0.95f}},
        { 0.8125f,  0.75f, 0.5f, 1, {1, 1, 0, 0}, {52.0f, 48.0f, 18.0f, 1.2f}, {0.15f, 0.35f, 0.75f, 0.95f}},
        {-0.8125f,  0.75f, 0.5f, 1, {0, 1, 0, 0}, {52.0f, 48.0f, 18.0f, 1.2f}, {0.15f, 0.35f, 0.75f, 0.95f}},
    };
    struct cpu_vtx q1[4] = {
        {-0.5625f, -0.3125f, 0.5f, 1, {0, 0, 0, 0}, {36.0f, 20.0f, 20.0f, 1.0f}, {0.98f, 0.45f, 0.18f, 0.85f}},
        { 0.5625f, -0.3125f, 0.5f, 1, {1, 0, 0, 0}, {36.0f, 20.0f, 20.0f, 1.0f}, {0.98f, 0.45f, 0.18f, 0.85f}},
        { 0.5625f,  0.3125f, 0.5f, 1, {1, 1, 0, 0}, {36.0f, 20.0f, 20.0f, 1.0f}, {0.98f, 0.45f, 0.18f, 0.85f}},
        {-0.5625f,  0.3125f, 0.5f, 1, {0, 1, 0, 0}, {36.0f, 20.0f, 20.0f, 1.0f}, {0.98f, 0.45f, 0.18f, 0.85f}},
    };
    struct cpu_vtx all_v[12] = {q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
                                q1[0], q1[1], q1[2], q1[0], q1[2], q1[3]};
    struct m2a_bo *vb = NULL;
    upload_new_bo(env->dev, sizeof(all_v), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, all_v, &vb);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_ui_quad_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_ui_quad_bin, 32u));
    fill_fs_sdf_rounded_rect_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_sdf_rounded_rect_bin, 96u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend_dummy, blend_premul;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(M2A_RT_W, M2A_RT_H, &rast, &blend_dummy, &ds, &vp);

    struct a7xx_blend_desc bd;
    memset(&bd, 0, sizeof(bd));
    bd.mrt_count = 1u; bd.sample_mask = 0xffffu;
    bd.attachments[0] = (struct a7xx_blend_attachment_desc){
        true, A7XX_FACTOR_ONE, A7XX_FACTOR_ONE_MINUS_SRC_ALPHA, A7XX_BLEND_ADD,
        A7XX_FACTOR_ONE, A7XX_FACTOR_ONE_MINUS_SRC_ALPHA, A7XX_BLEND_ADD, 0xfu, false
    };
    (void)a7xx_blend_cso_bake(&blend_premul, &bd);

    struct a7xx_vertex_input_desc vid;
    memset(&vid, 0, sizeof(vid));
    vid.binding_count = 1u; vid.bindings[0].stride = sizeof(struct cpu_vtx);
    vid.attrib_count = 4u;
    for (uint32_t a = 0u; a < 4u; a++) {
        vid.attribs[a] = (struct a7xx_vertex_attrib_desc){a, 0u, M2A_FMT_RGBA32_FLOAT, a * 16u};
    }
    (void)a7xx_vertex_input_cso_bake(&vi, &vid);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend_premul; draw.ds = &ds;
    draw.vp = &vp; draw.vi = &vi; draw.vb_count = 1u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(all_v), sizeof(struct cpu_vtx)};
    draw.vertex_or_index_count = 12u; draw.instance_count = 1u;

    const float clear_col[4] = {0.85f, 0.88f, 0.92f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = M2A_RT_W; rp.height = M2A_RT_H; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.draws = &draw; rp.draw_count = 1u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *gold = (uint8_t *)malloc((size_t)M2A_RT_W * M2A_RT_H * 4u);
        cpu_clear_rgba8(gold, M2A_RT_W, M2A_RT_H, clear_col, false);
        struct cpu_rast_params cp = {M2A_RT_W, M2A_RT_H, {0, 0, M2A_RT_W, M2A_RT_H, 0, 1},
                                     {0, 0, M2A_RT_W, M2A_RT_H}, true, true, false, false, false, false, 0, false};
        cpu_draw_quad(gold, NULL, NULL, &cp, q0, cpu_fs_sdf, NULL);
        cpu_draw_quad(gold, NULL, NULL, &cp, q1, cpu_fs_sdf, NULL);
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt_bo), gold, M2A_RT_W, M2A_RT_H, rt_l.pitch0, res);
        free(gold);
    }
    m2a_bo_release(vb); m2a_bo_release(rt_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C09: Multi-Pass Separable Gaussian Blur (1440x900 & 2880x1800, GMEM vs Sysmem)
 * -------------------------------------------------------------------------- */

static void cpu_blur_1d_rgba8(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h,
                              int32_t dx, int32_t dy) {
    static const float weights[5] = {
        0.2270270270f, 0.1945945946f, 0.1216216216f, 0.0540540541f, 0.0162162162f
    };
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            float acc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (int32_t k = -4; k <= 4; k++) {
                int32_t sx = (int32_t)x + k * dx;
                int32_t sy = (int32_t)y + k * dy;
                if (sx < 0) sx = 0;
                if (sx >= (int32_t)w) sx = (int32_t)w - 1;
                if (sy < 0) sy = 0;
                if (sy >= (int32_t)h) sy = (int32_t)h - 1;
                const uint8_t *sp = src + ((size_t)sy * w + (size_t)sx) * 4u;
                float wk = weights[k < 0 ? -k : k];
                for (int c = 0; c < 4; c++) {
                    acc[c] += ((float)sp[c] / 255.0f) * wk;
                }
            }
            uint8_t *dp = dst + ((size_t)y * w + x) * 4u;
            for (int c = 0; c < 4; c++) {
                dp[c] = f32_to_u8(acc[c]);
            }
        }
    }
}

static m2a_status_t run_c09_resolution(struct render_env *env, uint32_t W, uint32_t H,
                                       enum a7xx_render_mode_pref mode_pref,
                                       const struct a7xx_graphics_pipeline *pipe,
                                       const struct a7xx_rasterizer_cso *rast,
                                       const struct a7xx_blend_cso *blend,
                                       const struct a7xx_depth_stencil_cso *ds,
                                       const struct a7xx_vertex_input_cso *vi,
                                       struct m2a_bo *vb, struct m2a_bo *sd_bo,
                                       struct m2a_bo *src_bo, const struct a7xx_tex_layout *src_l,
                                       struct m2a_bo **out_readback_bo,
                                       struct a7xx_tex_layout *out_readback_l,
                                       double *out_gpu_us) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(env->dev);
    struct a7xx_tex_layout tmp_l, dst_l, lin_l;
    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RGBA8_UNORM;
    td.type = A7XX_TEX_TYPE_2D;
    td.width = W; td.height = H;
    td.mip_levels = 1u; td.array_layers = 1u; td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_RENDER_TARGET | M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC;

    m2a_status_t st = a7xx_tex_layout_init(&tmp_l, &td, chip);
    if (st != M2A_OK) return st;
    st = a7xx_tex_layout_init(&dst_l, &td, chip);
    if (st != M2A_OK) return st;

    struct m2a_bo *tmp_bo = NULL, *dst_bo = NULL, *lin_bo = NULL;
    st = m2a_bo_alloc(env->dev, tmp_l.total_size, M2A_BO_GPU_READ_WRITE, false, &tmp_bo);
    if (st != M2A_OK) return st;
    st = m2a_bo_alloc(env->dev, dst_l.total_size, M2A_BO_GPU_READ_WRITE, false, &dst_bo);
    if (st != M2A_OK) { m2a_bo_release(tmp_bo); return st; }
    st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, W, H, 1u, &lin_l, &lin_bo);
    if (st != M2A_OK) { m2a_bo_release(dst_bo); m2a_bo_release(tmp_bo); return st; }

    float ubo_h_data[4] = {1.0f / (float)W, 0.0f, 0.0f, 0.0f};
    float ubo_v_data[4] = {0.0f, 1.0f / (float)H, 0.0f, 0.0f};
    struct m2a_bo *ubo_h = NULL, *ubo_v = NULL;
    upload_new_bo(env->dev, 64u, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, ubo_h_data, &ubo_h);
    upload_new_bo(env->dev, 64u, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, ubo_v_data, &ubo_v);

    uint32_t d0[16];
    struct m2a_bo *s0_h = NULL, *s0_v = NULL, *s1_src = NULL, *s1_tmp = NULL;
    a7xx_pack_ubo_desc64(d0, ubo_h->iova, 16ULL);
    upload_new_bo(env->dev, 64u, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, d0, &s0_h);
    a7xx_pack_ubo_desc64(d0, ubo_v->iova, 16ULL);
    upload_new_bo(env->dev, 64u, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, d0, &s0_v);

    struct a7xx_tex_view_desc tv = {0};
    tv.layout = src_l; tv.base_iova = src_bo->iova; tv.mip_count = 1u; tv.layer_count = 1u;
    (void)a7xx_pack_tex_const64(d0, &tv);
    upload_new_bo(env->dev, 64u, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, d0, &s1_src);

    tv.layout = &tmp_l; tv.base_iova = tmp_bo->iova;
    (void)a7xx_pack_tex_const64(d0, &tv);
    upload_new_bo(env->dev, 64u, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, d0, &s1_tmp);

    struct a7xx_viewport_scissor_desc vpd;
    memset(&vpd, 0, sizeof(vpd));
    vpd.viewport_count = 1u;
    vpd.viewports[0] = (struct a7xx_viewport){0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f};
    vpd.scissors[0] = (struct a7xx_scissor){0u, 0u, W, H};
    struct a7xx_viewport_scissor_cso vp;
    (void)a7xx_viewport_scissor_cso_bake(&vp, &vpd);

    struct a7xx_render_draw_cmd draw_h, draw_v;
    memset(&draw_h, 0, sizeof(draw_h));
    draw_h.pipeline = pipe; draw_h.rast = rast; draw_h.blend = blend;
    draw_h.ds = ds; draw_h.vp = &vp; draw_h.vi = vi; draw_h.vb_count = 1u;
    draw_h.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, 6u * sizeof(struct cpu_vtx), sizeof(struct cpu_vtx)};
    draw_h.bindless_mask = (1u << 0) | (1u << 1) | (1u << 2);
    draw_h.bindless[0] = (struct a7xx_bindless_ref){s0_h, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draw_h.bindless[1] = (struct a7xx_bindless_ref){s1_src, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draw_h.bindless[2] = (struct a7xx_bindless_ref){sd_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};
    draw_h.vertex_or_index_count = 6u; draw_h.instance_count = 1u;

    draw_v = draw_h;
    draw_v.bindless[0] = (struct a7xx_bindless_ref){s0_v, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draw_v.bindless[1] = (struct a7xx_bindless_ref){s1_tmp, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};

    struct m2a_render_pass rp_h, rp_v;
    memset(&rp_h, 0, sizeof(rp_h));
    rp_h.width = W; rp_h.height = H; rp_h.color_count = 1u;
    rp_h.colors[0].bo = tmp_bo; rp_h.colors[0].layout = &tmp_l; rp_h.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp_h.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp_h.colors[0].store_op = A7XX_STORE_STORE;
    rp_h.draws = &draw_h; rp_h.draw_count = 1u;
    rp_h.timestamp_bo = env->ts_bo; rp_h.timestamp_offset = 0ULL;
    rp_h.chip = chip; rp_h.mode_pref = mode_pref;

    memset(&rp_v, 0, sizeof(rp_v));
    rp_v.width = W; rp_v.height = H; rp_v.color_count = 1u;
    rp_v.colors[0].bo = dst_bo; rp_v.colors[0].layout = &dst_l; rp_v.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp_v.colors[0].load_op = A7XX_LOAD_DONT_CARE; rp_v.colors[0].store_op = A7XX_STORE_STORE;
    rp_v.draws = &draw_v; rp_v.draw_count = 1u;
    rp_v.timestamp_bo = env->ts_bo; rp_v.timestamp_offset = 16ULL;
    rp_v.chip = chip; rp_v.mode_pref = mode_pref;

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp_h);
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp_v);

        struct m2a_blit_op copy_out;
        memset(&copy_out, 0, sizeof(copy_out));
        copy_out.kind = A7XX_BLIT_COPY_TEX;
        copy_out.chip = chip;
        copy_out.src_bo = dst_bo; copy_out.src_layout = &dst_l; copy_out.src_format = M2A_FMT_RGBA8_UNORM;
        copy_out.dst_bo = lin_bo; copy_out.dst_layout = &lin_l; copy_out.dst_format = M2A_FMT_RGBA8_UNORM;
        copy_out.width = W; copy_out.height = H;
        m2a_a7xx_hw_ops()->emit_blit(cb, &copy_out);

        struct m2a_scenario_result dummy;
        memset(&dummy, 0, sizeof(dummy));
        st = submit_and_wait(env, cb, &dummy);
        m2a_cmdbuf_release(cb);
    }

    if (st == M2A_OK) {
        m2a_bo_sync_cache(env->ts_bo, 0ULL, 64ULL, M2A_CACHE_INVALIDATE);
        uint64_t ticks_h = (env->ts_map[1] >= env->ts_map[0]) ? (env->ts_map[1] - env->ts_map[0]) : 0ULL;
        uint64_t ticks_v = (env->ts_map[3] >= env->ts_map[2]) ? (env->ts_map[3] - env->ts_map[2]) : 0ULL;
        *out_gpu_us = ((double)(ticks_h + ticks_v) * 1000000.0) / 19200000.0;
        m2a_bo_sync_cache(lin_bo, 0ULL, lin_l.total_size, M2A_CACHE_INVALIDATE);
        *out_readback_bo = lin_bo;
        *out_readback_l = lin_l;
    } else {
        m2a_bo_release(lin_bo);
    }

    m2a_bo_release(s1_tmp); m2a_bo_release(s1_src);
    m2a_bo_release(s0_v); m2a_bo_release(s0_h);
    m2a_bo_release(ubo_v); m2a_bo_release(ubo_h);
    m2a_bo_release(dst_bo); m2a_bo_release(tmp_bo);
    return st;
}

static m2a_status_t upload_c09_source(struct render_env *env, uint32_t W, uint32_t H,
                                      uint8_t **out_cpu_src,
                                      struct a7xx_tex_layout *out_src_l,
                                      struct m2a_bo **out_src_bo) {
    const struct m2a_chip_info *chip = m2a_device_chip_info(env->dev);
    uint8_t *cpu_src = (uint8_t *)malloc((size_t)W * H * 4u);
    if (!cpu_src) return M2A_ERR_NO_MEM;

    uint32_t stg_stride = (W * 4u + 63u) & ~63u;
    struct m2a_bo *stg_bo = NULL;
    m2a_status_t st = m2a_bo_alloc(env->dev, (uint64_t)stg_stride * H,
                                   M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, false, &stg_bo);
    if (st != M2A_OK) { free(cpu_src); return st; }

    uint8_t *stg = (uint8_t *)m2a_bo_cpu_map(stg_bo);
    for (uint32_t y = 0u; y < H; y++) {
        for (uint32_t x = 0u; x < W; x++) {
            bool checker = (((x / 32u) + (y / 32u)) & 1u) != 0u;
            bool ring = ((x % 96u) < 16u || (y % 96u) < 16u);
            uint8_t *gp = cpu_src + ((size_t)y * W + x) * 4u;
            gp[0] = (uint8_t)(ring ? 240u : ((x * 255u) / W));
            gp[1] = (uint8_t)(checker ? 210u : 45u);
            gp[2] = (uint8_t)((y * 255u) / H);
            gp[3] = 255u;
        }
        memcpy(stg + (size_t)y * stg_stride, cpu_src + (size_t)y * W * 4u, (size_t)W * 4u);
    }
    m2a_bo_sync_cache(stg_bo, 0ULL, (uint64_t)stg_stride * H, M2A_CACHE_CLEAN);

    struct a7xx_tex_desc td;
    memset(&td, 0, sizeof(td));
    td.format = M2A_FMT_RGBA8_UNORM; td.type = A7XX_TEX_TYPE_2D;
    td.width = W; td.height = H; td.mip_levels = 1u; td.array_layers = 1u; td.samples = 1u;
    td.usage_flags = M2A_TEX_USAGE_SHADER_READ | M2A_TEX_USAGE_ALLOW_UBWC;
    st = a7xx_tex_layout_init(out_src_l, &td, chip);
    if (st != M2A_OK) { m2a_bo_release(stg_bo); free(cpu_src); return st; }

    st = m2a_bo_alloc(env->dev, out_src_l->total_size, M2A_BO_GPU_READ_WRITE, false, out_src_bo);
    if (st != M2A_OK) { m2a_bo_release(stg_bo); free(cpu_src); return st; }

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        struct m2a_blit_op bop;
        memset(&bop, 0, sizeof(bop));
        bop.kind = A7XX_BLIT_COPY_BUF_TO_TEX;
        bop.chip = chip;
        bop.src_bo = stg_bo; bop.src_format = M2A_FMT_RGBA8_UNORM; bop.src_pitch = stg_stride;
        bop.dst_bo = *out_src_bo; bop.dst_layout = out_src_l; bop.dst_format = M2A_FMT_RGBA8_UNORM;
        bop.width = W; bop.height = H; bop.flush_after = true;
        m2a_a7xx_hw_ops()->emit_blit(cb, &bop);
        struct m2a_scenario_result dummy;
        memset(&dummy, 0, sizeof(dummy));
        st = submit_and_wait(env, cb, &dummy);
        m2a_cmdbuf_release(cb);
    }

    m2a_bo_release(stg_bo);
    if (st != M2A_OK) {
        m2a_bo_release(*out_src_bo);
        *out_src_bo = NULL;
        free(cpu_src);
        return st;
    }
    *out_cpu_src = cpu_src;
    return M2A_OK;
}

static m2a_status_t run_c09(struct render_env *env, struct m2a_scenario_result *res) {
    const uint32_t W1 = 1440u, H1 = 900u;
    const uint32_t W2 = 2880u, H2 = 1800u;
    res->elements = W1 * H1;

    struct cpu_vtx quad[6] = {
        {-1.0f, -1.0f, 0.5f, 1.0f, {0.0f, 0.0f, 0, 0}, {0}, {0}},
        { 1.0f, -1.0f, 0.5f, 1.0f, {1.0f, 0.0f, 0, 0}, {0}, {0}},
        { 1.0f,  1.0f, 0.5f, 1.0f, {1.0f, 1.0f, 0, 0}, {0}, {0}},
        {-1.0f, -1.0f, 0.5f, 1.0f, {0.0f, 0.0f, 0, 0}, {0}, {0}},
        { 1.0f,  1.0f, 0.5f, 1.0f, {1.0f, 1.0f, 0, 0}, {0}, {0}},
        {-1.0f,  1.0f, 0.5f, 1.0f, {0.0f, 1.0f, 0, 0}, {0}, {0}},
    };
    struct m2a_bo *vb = NULL;
    upload_new_bo(env->dev, sizeof(quad), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, quad, &vb);

    const struct m2a_chip_info *chip = m2a_device_chip_info(env->dev);
    uint32_t samp_dw[4];
    struct a7xx_sampler_desc sd = {
        A7XX_TEX_FILTER_LINEAR, A7XX_TEX_FILTER_LINEAR, A7XX_MIPFILTER_NEAREST,
        A7XX_TEX_WRAP_CLAMP_TO_EDGE, A7XX_TEX_WRAP_CLAMP_TO_EDGE, A7XX_TEX_WRAP_CLAMP_TO_EDGE,
        0u, 0.0f, 0.0f, 0.0f, false, A7XX_CMP_ALWAYS, false, 0u,
        adreno_gen_ops_for_chip(chip)
    };
    a7xx_pack_tex_samp16(samp_dw, &sd);
    struct m2a_bo *sd_bo = NULL;
    upload_new_bo(env->dev, 64u, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, samp_dw, &sd_bo);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_uv_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_pos_uv_bin, 32u));
    fill_fs_gauss_blur_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_gauss_blur_bin, 192u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp_dummy;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(W1, H1, &rast, &blend, &ds, &vp_dummy);
    init_vi_pos_a(&vi);

    /* Phase 1: 1440x900 Sysmem vs GMEM benchmark + CPU golden verification */
    uint8_t *cpu_src1 = NULL;
    struct a7xx_tex_layout src1_l;
    struct m2a_bo *src1_bo = NULL;
    m2a_status_t st = upload_c09_source(env, W1, H1, &cpu_src1, &src1_l, &src1_bo);
    if (st != M2A_OK) { m2a_bo_release(sd_bo); m2a_bo_release(vb); return st; }

    struct m2a_bo *sys1_bo = NULL, *gmem1_bo = NULL;
    struct a7xx_tex_layout sys1_l, gmem1_l;
    double sys1_us = 0.0, gmem1_us = 0.0;
    st = run_c09_resolution(env, W1, H1, A7XX_RP_MODE_FORCE_SYSMEM, &pipe, &rast, &blend, &ds,
                            &vi, vb, sd_bo, src1_bo, &src1_l, &sys1_bo, &sys1_l, &sys1_us);
    if (st == M2A_OK) {
        st = run_c09_resolution(env, W1, H1, A7XX_RP_MODE_FORCE_GMEM, &pipe, &rast, &blend, &ds,
                                &vi, vb, sd_bo, src1_bo, &src1_l, &gmem1_bo, &gmem1_l, &gmem1_us);
    }

    bool ok_1440 = false;
    if (st == M2A_OK) {
        uint8_t *tmp_cpu = (uint8_t *)malloc((size_t)W1 * H1 * 4u);
        uint8_t *gold1 = (uint8_t *)malloc((size_t)W1 * H1 * 4u);
        cpu_blur_1d_rgba8(cpu_src1, tmp_cpu, W1, H1, 1, 0);
        cpu_blur_1d_rgba8(tmp_cpu, gold1, W1, H1, 0, 1);

        struct m2a_scenario_result r_sys = *res, r_gmem = *res;
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(sys1_bo), gold1, W1, H1, sys1_l.pitch0, &r_sys);
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(gmem1_bo), gold1, W1, H1, gmem1_l.pitch0, &r_gmem);

        res->poison_remaining = r_sys.poison_remaining + r_gmem.poison_remaining;
        res->int_max_abs_diff = r_sys.int_max_abs_diff > r_gmem.int_max_abs_diff
                                    ? r_sys.int_max_abs_diff : r_gmem.int_max_abs_diff;
        res->psnr_db = r_sys.psnr_db < r_gmem.psnr_db ? r_sys.psnr_db : r_gmem.psnr_db;
        res->ssim = r_sys.ssim < r_gmem.ssim ? r_sys.ssim : r_gmem.ssim;
        res->gpu_time_us = gmem1_us;
        res->gpu_ticks = (uint64_t)(gmem1_us * 19.2);
        ok_1440 = r_sys.passed && r_gmem.passed;
        free(gold1);
        free(tmp_cpu);
    }
    if (sys1_bo) m2a_bo_release(sys1_bo);
    if (gmem1_bo) m2a_bo_release(gmem1_bo);
    m2a_bo_release(src1_bo);
    free(cpu_src1);

    /* Phase 2: 2880x1800 scale test (GMEM vs Sysmem parity + GPU timing) */
    uint8_t *cpu_src2 = NULL;
    struct a7xx_tex_layout src2_l;
    struct m2a_bo *src2_bo = NULL;
    double sys2_us = 0.0, gmem2_us = 0.0;
    bool ok_2880 = false;
    if (st == M2A_OK) {
        st = upload_c09_source(env, W2, H2, &cpu_src2, &src2_l, &src2_bo);
    }
    if (st == M2A_OK) {
        struct m2a_bo *sys2_bo = NULL, *gmem2_bo = NULL;
        struct a7xx_tex_layout sys2_l, gmem2_l;
        st = run_c09_resolution(env, W2, H2, A7XX_RP_MODE_FORCE_SYSMEM, &pipe, &rast, &blend, &ds,
                                &vi, vb, sd_bo, src2_bo, &src2_l, &sys2_bo, &sys2_l, &sys2_us);
        if (st == M2A_OK) {
            st = run_c09_resolution(env, W2, H2, A7XX_RP_MODE_FORCE_GMEM, &pipe, &rast, &blend, &ds,
                                    &vi, vb, sd_bo, src2_bo, &src2_l, &gmem2_bo, &gmem2_l, &gmem2_us);
        }
        if (st == M2A_OK) {
            /* Cross-verify 2880x1800 GMEM result directly against Sysmem result */
            struct m2a_scenario_result r2;
            memset(&r2, 0, sizeof(r2));
            const uint8_t *sptr = (const uint8_t *)m2a_bo_cpu_map(sys2_bo);
            uint8_t *s_packed = (uint8_t *)malloc((size_t)W2 * H2 * 4u);
            for (uint32_t y = 0u; y < H2; y++) {
                memcpy(s_packed + (size_t)y * W2 * 4u, sptr + (size_t)y * sys2_l.pitch0, (size_t)W2 * 4u);
            }
            eval_render_result((const uint8_t *)m2a_bo_cpu_map(gmem2_bo), s_packed, W2, H2, gmem2_l.pitch0, &r2);
            res->poison_remaining += r2.poison_remaining;
            ok_2880 = r2.passed;
            free(s_packed);
        }
        if (sys2_bo) m2a_bo_release(sys2_bo);
        if (gmem2_bo) m2a_bo_release(gmem2_bo);
        m2a_bo_release(src2_bo);
        free(cpu_src2);
    }

    printf("C09_BENCH 1440x900: sysmem_us=%.3f gmem_us=%.3f | 2880x1800: sysmem_us=%.3f gmem_us=%.3f\n",
           sys1_us, gmem1_us, sys2_us, gmem2_us);

    res->passed = (st == M2A_OK) && ok_1440 && ok_2880;
    res->status = res->passed ? M2A_OK : M2A_ERR_IO;
    m2a_bo_release(sd_bo);
    m2a_bo_release(vb);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C11: MSAA 4x Resolve + Memoryless Depth + DontCare Store Verification
 * -------------------------------------------------------------------------- */

static void cpu_draw_tri_msaa4(float *accum_rgba, float *dbuf4,
                               uint32_t w, uint32_t h, bool depth_test, bool depth_write,
                               const struct cpu_vtx *v0_in, const struct cpu_vtx *v1_in,
                               const struct cpu_vtx *v2_in) {
    static const float offs[4][2] = {
        {-0.125f, -0.375f}, { 0.375f, -0.125f},
        {-0.375f,  0.125f}, { 0.125f,  0.375f},
    };
    const struct cpu_vtx *v0 = v0_in, *v1 = v1_in, *v2 = v2_in;
    float sx0 = (v0->x + 1.0f) * 0.5f * (float)w;
    float sy0 = (v0->y + 1.0f) * 0.5f * (float)h;
    float sx1 = (v1->x + 1.0f) * 0.5f * (float)w;
    float sy1 = (v1->y + 1.0f) * 0.5f * (float)h;
    float sx2 = (v2->x + 1.0f) * 0.5f * (float)w;
    float sy2 = (v2->y + 1.0f) * 0.5f * (float)h;

    double area = edge_fn(sx0, sy0, sx1, sy1, sx2, sy2);
    if (fabs(area) < 1e-6) return;
    if (area < 0.0) {
        const struct cpu_vtx *tmp = v1; v1 = v2; v2 = tmp;
        float tx = sx1, ty = sy1; sx1 = sx2; sy1 = sy2; sx2 = tx; sy2 = ty;
        area = -area;
    }

    for (uint32_t py = 0u; py < h; py++) {
        for (uint32_t px = 0u; px < w; px++) {
            for (uint32_t s = 0u; s < 4u; s++) {
                float cx = (float)px + 0.5f + offs[s][0];
                float cy = (float)py + 0.5f + offs[s][1];
                double e0 = edge_fn(sx1, sy1, sx2, sy2, cx, cy);
                double e1 = edge_fn(sx2, sy2, sx0, sy0, cx, cy);
                double e2 = edge_fn(sx0, sy0, sx1, sy1, cx, cy);
                if (e0 < 0.0 || (e0 == 0.0 && !is_top_left(sx1, sy1, sx2, sy2))) continue;
                if (e1 < 0.0 || (e1 == 0.0 && !is_top_left(sx2, sy2, sx0, sy0))) continue;
                if (e2 < 0.0 || (e2 == 0.0 && !is_top_left(sx0, sy0, sx1, sy1))) continue;

                float w0 = (float)(e0 / area), w1 = (float)(e1 / area), w2 = (float)(e2 / area);
                size_t sidx = ((size_t)py * w + px) * 4u + s;
                if (depth_test) {
                    float z = w0 * v0->z + w1 * v1->z + w2 * v2->z;
                    if (!(z < dbuf4[sidx])) continue;
                    if (depth_write) dbuf4[sidx] = z;
                }
                float *dst = accum_rgba + sidx * 4u;
                for (int c = 0; c < 4; c++) {
                    dst[c] = w0 * v0->a[c] + w1 * v1->a[c] + w2 * v2->a[c];
                }
            }
        }
    }
}

static m2a_status_t run_c11(struct render_env *env, struct m2a_scenario_result *res) {
    const uint32_t W = 256u, H = 256u;
    res->elements = W * H;

    struct a7xx_tex_layout res_l;
    struct m2a_bo *res_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, W, H, 1u, &res_l, &res_bo);
    if (st != M2A_OK) return st;

    struct cpu_vtx verts[6] = {
        /* Triangle 0 (farther Z=0.7, large green-cyan) */
        {-0.85f, -0.75f, 0.7f, 1.0f, {0.1f, 0.9f, 0.3f, 1.0f}, {0}, {0}},
        { 0.90f, -0.60f, 0.7f, 1.0f, {0.1f, 0.4f, 0.9f, 1.0f}, {0}, {0}},
        { 0.10f,  0.90f, 0.7f, 1.0f, {0.2f, 0.8f, 0.8f, 1.0f}, {0}, {0}},
        /* Triangle 1 (closer Z=0.3, slanted diagonal edge testing 4x MSAA + Depth) */
        {-0.65f,  0.70f, 0.3f, 1.0f, {0.95f, 0.2f, 0.1f, 1.0f}, {0}, {0}},
        { 0.75f,  0.20f, 0.3f, 1.0f, {0.95f, 0.85f, 0.1f, 1.0f}, {0}, {0}},
        {-0.20f, -0.85f, 0.3f, 1.0f, {0.85f, 0.15f, 0.75f, 1.0f}, {0}, {0}},
    };
    struct m2a_bo *vb = NULL;
    upload_new_bo(env->dev, sizeof(verts), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, verts, &vb);

    struct a7xx_graphics_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    fill_vs_pos_col_desc(&pd.vs, env->shader_bo, upload_shader_words(env, vs_pos_col_bin, 32u));
    fill_fs_col_desc(&pd.fs, env->shader_bo, upload_shader_words(env, fs_col_bin, 32u));
    pd.prim_type = A7XX_PRIM_TRILIST; pd.samples = 4u;
    pd.mrt_count = 1u; pd.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe;
    (void)a7xx_graphics_pipeline_bake(&pipe, &pd);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds_dummy, ds_less;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(W, H, &rast, &blend, &ds_dummy, &vp);
    init_vi_pos_a(&vi);

    struct a7xx_depth_stencil_desc dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.has_depth = true; dsd.depth_test_enable = true;
    dsd.depth_write_enable = true; dsd.depth_compare_op = A7XX_CMP_LESS;
    (void)a7xx_depth_stencil_cso_bake(&ds_less, &dsd);

    struct a7xx_render_draw_cmd draw;
    memset(&draw, 0, sizeof(draw));
    draw.pipeline = &pipe; draw.rast = &rast; draw.blend = &blend;
    draw.ds = &ds_less; draw.vp = &vp; draw.vi = &vi; draw.vb_count = 1u;
    draw.vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(verts), sizeof(struct cpu_vtx)};
    draw.vertex_or_index_count = 6u; draw.instance_count = 1u;

    const float clear_col[4] = {0.08f, 0.12f, 0.22f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = W; rp.height = H; rp.color_count = 1u;
    rp.colors[0].bo = NULL; rp.colors[0].memoryless = true; rp.colors[0].samples = 4u;
    rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_DONT_CARE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.colors[0].resolve_bo = res_bo; rp.colors[0].resolve_layout = &res_l;
    rp.colors[0].resolve_format = M2A_FMT_RGBA8_UNORM;
    rp.has_ds = true;
    rp.ds.bo = NULL; rp.ds.memoryless = true; rp.ds.samples = 4u;
    rp.ds.format = M2A_FMT_D24_UNORM_S8_UINT;
    rp.ds.depth_load_op = A7XX_LOAD_CLEAR; rp.ds.stencil_load_op = A7XX_LOAD_DONT_CARE;
    rp.ds.store_op = A7XX_STORE_DONT_CARE; rp.ds.clear_depth = 1.0f;
    rp.draws = &draw; rp.draw_count = 1u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(res_bo, 0ULL, res_l.total_size, M2A_CACHE_INVALIDATE);
        size_t nsamp = (size_t)W * H * 4u;
        float *accum = (float *)malloc(nsamp * 4u * sizeof(float));
        float *dbuf4 = (float *)malloc(nsamp * sizeof(float));
        for (size_t i = 0u; i < nsamp; i++) {
            dbuf4[i] = 1.0f;
            accum[i * 4u + 0u] = clear_col[0];
            accum[i * 4u + 1u] = clear_col[1];
            accum[i * 4u + 2u] = clear_col[2];
            accum[i * 4u + 3u] = clear_col[3];
        }
        cpu_draw_tri_msaa4(accum, dbuf4, W, H, true, true, &verts[0], &verts[1], &verts[2]);
        cpu_draw_tri_msaa4(accum, dbuf4, W, H, true, true, &verts[3], &verts[4], &verts[5]);

        uint8_t *gold = (uint8_t *)malloc((size_t)W * H * 4u);
        for (uint32_t i = 0u; i < W * H; i++) {
            for (uint32_t c = 0u; c < 4u; c++) {
                float avg = 0.25f * (accum[((size_t)i * 4u + 0u) * 4u + c] +
                                     accum[((size_t)i * 4u + 1u) * 4u + c] +
                                     accum[((size_t)i * 4u + 2u) * 4u + c] +
                                     accum[((size_t)i * 4u + 3u) * 4u + c]);
                gold[(size_t)i * 4u + c] = f32_to_u8(avg);
            }
        }
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(res_bo), gold, W, H, res_l.pitch0, res);
        free(gold);
        free(dbuf4);
        free(accum);
    }

    m2a_bo_release(vb);
    m2a_bo_release(res_bo);
    return res->status;
}

/* --------------------------------------------------------------------------
 * C12: Framebuffer Fetch (Set 5) + Argument Buffer Bindless Heap (Set 3 / Set 4)
 * -------------------------------------------------------------------------- */

static m2a_status_t run_c12(struct render_env *env, struct m2a_scenario_result *res) {
    const uint32_t W = 256u, H = 256u;
    const uint32_t TW = 64u, TH = 64u;
    res->elements = W * H;

    struct a7xx_tex_layout rt_l, texA_l, texB_l;
    struct m2a_bo *rt_bo = NULL, *texA_bo = NULL, *texB_bo = NULL;
    m2a_status_t st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, W, H, 1u, &rt_l, &rt_bo);
    if (st != M2A_OK) return st;
    st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, TW, TH, 1u, &texA_l, &texA_bo);
    if (st != M2A_OK) { m2a_bo_release(rt_bo); return st; }
    st = make_linear_rt(env->dev, M2A_FMT_RGBA8_UNORM, TW, TH, 1u, &texB_l, &texB_bo);
    if (st != M2A_OK) { m2a_bo_release(texA_bo); m2a_bo_release(rt_bo); return st; }

    uint8_t *gold_A = (uint8_t *)malloc((size_t)TW * TH * 4u);
    uint8_t *gold_B = (uint8_t *)malloc((size_t)TW * TH * 4u);
    uint8_t *mapA = (uint8_t *)m2a_bo_cpu_map(texA_bo);
    uint8_t *mapB = (uint8_t *)m2a_bo_cpu_map(texB_bo);
    for (uint32_t y = 0u; y < TH; y++) {
        for (uint32_t x = 0u; x < TW; x++) {
            uint8_t *pa = gold_A + ((size_t)y * TW + x) * 4u;
            uint8_t *pb = gold_B + ((size_t)y * TW + x) * 4u;
            pa[0] = (uint8_t)(x * 4u); pa[1] = (uint8_t)(y * 4u); pa[2] = 60u; pa[3] = 255u;
            bool blk = (((x / 8u) + (y / 8u)) & 1u) != 0u;
            pb[0] = blk ? 220u : 30u; pb[1] = blk ? 90u : 190u; pb[2] = 200u; pb[3] = 255u;
            memcpy(mapA + (size_t)y * texA_l.pitch0 + (size_t)x * 4u, pa, 4u);
            memcpy(mapB + (size_t)y * texB_l.pitch0 + (size_t)x * 4u, pb, 4u);
        }
    }
    m2a_bo_sync_cache(texA_bo, 0ULL, texA_l.total_size, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(texB_bo, 0ULL, texB_l.total_size, M2A_CACHE_CLEAN);

    /* Populate Global Texture Heap (Set 3 @ slots 5, 9) & Sampler Heap (Set 4 @ slots 3, 7). */
    const uint32_t slot_texA = 5u, slot_texB = 9u;
    const uint32_t slot_sampA = 3u, slot_sampB = 7u;
    struct m2a_bo *heap_tex_bo = NULL, *heap_samp_bo = NULL;
    (void)m2a_bo_alloc(env->dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, true, &heap_tex_bo);
    (void)m2a_bo_alloc(env->dev, 4096ULL, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, true, &heap_samp_bo);

    uint32_t tcA[16], tcB[16], spA[4], spB[4];
    struct a7xx_tex_view_desc tv = {.layout = &texA_l, .base_iova = texA_bo->iova, .mip_count = 1u, .layer_count = 1u};
    (void)a7xx_pack_tex_const64(tcA, &tv);
    tv.layout = &texB_l; tv.base_iova = texB_bo->iova;
    (void)a7xx_pack_tex_const64(tcB, &tv);
    uint8_t *htex = (uint8_t *)m2a_bo_cpu_map(heap_tex_bo);
    memcpy(htex + (size_t)slot_texA * 64u, tcA, 64u);
    memcpy(htex + (size_t)slot_texB * 64u, tcB, 64u);
    m2a_bo_sync_cache(heap_tex_bo, 0ULL, 1024ULL, M2A_CACHE_CLEAN);

    const struct m2a_chip_info *chip = m2a_device_chip_info(env->dev);
    const struct adreno_gen_ops *gen = adreno_gen_ops_for_chip(chip);
    struct a7xx_sampler_desc sdA = {
        A7XX_TEX_FILTER_NEAREST, A7XX_TEX_FILTER_NEAREST, A7XX_MIPFILTER_NEAREST,
        A7XX_TEX_WRAP_CLAMP_TO_EDGE, A7XX_TEX_WRAP_CLAMP_TO_EDGE, A7XX_TEX_WRAP_CLAMP_TO_EDGE,
        0u, 0.0f, 0.0f, 0.0f, false, A7XX_CMP_ALWAYS, false, 0u, gen
    };
    struct a7xx_sampler_desc sdB = {
        A7XX_TEX_FILTER_LINEAR, A7XX_TEX_FILTER_LINEAR, A7XX_MIPFILTER_NEAREST,
        A7XX_TEX_WRAP_REPEAT, A7XX_TEX_WRAP_REPEAT, A7XX_TEX_WRAP_REPEAT,
        0u, 0.0f, 0.0f, 0.0f, false, A7XX_CMP_ALWAYS, false, 0u, gen
    };
    a7xx_pack_tex_samp16(spA, &sdA);
    a7xx_pack_tex_samp16(spB, &sdB);
    uint8_t *hsamp = (uint8_t *)m2a_bo_cpu_map(heap_samp_bo);
    memcpy(hsamp + (size_t)slot_sampA * 16u, spA, 16u);
    memcpy(hsamp + (size_t)slot_sampB * 16u, spB, 16u);
    m2a_bo_sync_cache(heap_samp_bo, 0ULL, 256ULL, M2A_CACHE_CLEAN);

    /* Argument Buffer BO + Set 0 descriptor */
    struct {
        uint32_t tex0, samp0, tex1, samp1;
        float    w_fb, w_tx, pad0, pad1;
    } arg_data = { slot_texA, slot_sampA, slot_texB, slot_sampB, 0.40f, 0.60f, 0.0f, 0.0f };
    struct m2a_bo *arg_bo = NULL, *set0_bo = NULL;
    upload_new_bo(env->dev, 64u, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED, &arg_data, &arg_bo);
    uint32_t ubo_desc[16];
    a7xx_pack_ubo_desc64(ubo_desc, arg_bo->iova, 64ULL);
    upload_new_bo(env->dev, 64u, M2A_BO_DESC_HEAP | M2A_BO_CPU_CACHED, ubo_desc, &set0_bo);

    struct cpu_vtx q0[4] = {
        {-0.95f, -0.95f, 0.5f, 1.0f, {0.9f, 0.2f, 0.1f, 1.0f}, {0}, {0}},
        { 0.95f, -0.95f, 0.5f, 1.0f, {0.2f, 0.9f, 0.3f, 1.0f}, {0}, {0}},
        { 0.95f,  0.95f, 0.5f, 1.0f, {0.1f, 0.3f, 0.95f, 1.0f}, {0}, {0}},
        {-0.95f,  0.95f, 0.5f, 1.0f, {0.8f, 0.8f, 0.2f, 1.0f}, {0}, {0}},
    };
    struct cpu_vtx q1[4] = {
        {-0.75f, -0.75f, 0.5f, 1.0f, {0.0f, 0.0f, 0, 0}, {0}, {0}},
        { 0.75f, -0.75f, 0.5f, 1.0f, {2.0f, 0.0f, 0, 0}, {0}, {0}},
        { 0.75f,  0.75f, 0.5f, 1.0f, {2.0f, 2.0f, 0, 0}, {0}, {0}},
        {-0.75f,  0.75f, 0.5f, 1.0f, {0.0f, 2.0f, 0, 0}, {0}, {0}},
    };
    struct cpu_vtx all_v[12] = {
        q0[0], q0[1], q0[2], q0[0], q0[2], q0[3],
        q1[0], q1[1], q1[2], q1[0], q1[2], q1[3],
    };
    struct m2a_bo *vb = NULL;
    upload_new_bo(env->dev, sizeof(all_v), M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED, all_v, &vb);

    struct a7xx_graphics_pipeline_desc pd0, pd1;
    memset(&pd0, 0, sizeof(pd0));
    fill_vs_pos_col_desc(&pd0.vs, env->shader_bo, upload_shader_words(env, vs_pos_col_bin, 32u));
    fill_fs_col_desc(&pd0.fs, env->shader_bo, upload_shader_words(env, fs_col_bin, 32u));
    pd0.prim_type = A7XX_PRIM_TRILIST; pd0.mrt_count = 1u; pd0.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd0.chip = m2a_device_chip_info(env->dev);
    struct a7xx_graphics_pipeline pipe0, pipe1;
    (void)a7xx_graphics_pipeline_bake(&pipe0, &pd0);

    memset(&pd1, 0, sizeof(pd1));
    fill_vs_pos_uv_desc(&pd1.vs, env->shader_bo, upload_shader_words(env, vs_pos_uv_bin, 32u));
    fill_fs_fbfetch_bindless_desc(&pd1.fs, env->shader_bo, upload_shader_words(env, fs_fbfetch_bindless_bin, 96u));
    pd1.prim_type = A7XX_PRIM_TRILIST; pd1.mrt_count = 1u; pd1.mrt_formats[0] = M2A_FMT_RGBA8_UNORM;
    pd1.chip = m2a_device_chip_info(env->dev);
    (void)a7xx_graphics_pipeline_bake(&pipe1, &pd1);

    struct a7xx_rasterizer_cso rast;
    struct a7xx_blend_cso blend;
    struct a7xx_depth_stencil_cso ds;
    struct a7xx_viewport_scissor_cso vp;
    struct a7xx_vertex_input_cso vi;
    init_default_cso_set(W, H, &rast, &blend, &ds, &vp);
    init_vi_pos_a(&vi);

    struct a7xx_render_draw_cmd draws[2];
    memset(draws, 0, sizeof(draws));
    draws[0].pipeline = &pipe0; draws[0].rast = &rast; draws[0].blend = &blend;
    draws[0].ds = &ds; draws[0].vp = &vp; draws[0].vi = &vi; draws[0].vb_count = 1u;
    draws[0].vbs[0] = (struct a7xx_vertex_buffer_ref){vb, 0ULL, sizeof(all_v), sizeof(struct cpu_vtx)};
    draws[0].vertex_or_index_count = 6u; draws[0].first_vertex_or_index = 0u; draws[0].instance_count = 1u;

    draws[1] = draws[0];
    draws[1].pipeline = &pipe1;
    draws[1].first_vertex_or_index = 6u;
    draws[1].bindless_mask = (1u << 0) | (1u << 3) | (1u << 4);
    draws[1].bindless[0] = (struct a7xx_bindless_ref){set0_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draws[1].bindless[3] = (struct a7xx_bindless_ref){heap_tex_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_64B};
    draws[1].bindless[4] = (struct a7xx_bindless_ref){heap_samp_bo, 0ULL, M2A_BINDLESS_DESCRIPTOR_16B};

    const float clear_col[4] = {0.05f, 0.05f, 0.10f, 1.0f};
    struct m2a_render_pass rp;
    memset(&rp, 0, sizeof(rp));
    rp.width = W; rp.height = H; rp.color_count = 1u;
    rp.colors[0].bo = rt_bo; rp.colors[0].layout = &rt_l; rp.colors[0].format = M2A_FMT_RGBA8_UNORM;
    rp.colors[0].load_op = A7XX_LOAD_CLEAR; rp.colors[0].store_op = A7XX_STORE_STORE;
    memcpy(rp.colors[0].clear_color, clear_col, sizeof(clear_col));
    rp.uses_fb_fetch = true; rp.mode_pref = A7XX_RP_MODE_FORCE_GMEM;
    rp.draws = draws; rp.draw_count = 2u;
    rp.timestamp_bo = env->ts_bo; rp.chip = m2a_device_chip_info(env->dev);

    struct m2a_cmdbuf *cb = NULL;
    st = m2a_cmdbuf_begin(env->q, &cb);
    if (st == M2A_OK) {
        m2a_a7xx_hw_ops()->emit_render_pass(cb, &rp);
        st = submit_and_wait(env, cb, res);
        m2a_cmdbuf_release(cb);
    }
    if (st != M2A_OK) {
        res->status = st;
    }
    if (st == M2A_OK) {
        m2a_bo_sync_cache(rt_bo, 0ULL, rt_l.total_size, M2A_CACHE_INVALIDATE);
        uint8_t *gold = (uint8_t *)malloc((size_t)W * H * 4u);
        cpu_clear_rgba8(gold, W, H, clear_col, false);
        struct cpu_rast_params cp = {W, H, {0, 0, W, H, 0, 1}, {0, 0, W, H},
                                     false, false, false, false, false, false, 0u, false};
        cpu_draw_quad(gold, NULL, NULL, &cp, q0, cpu_fs_passthrough, NULL);

        /* Draw 1 CPU reference: RMW FB-fetch + ArgBuf Set 3/4 dual texture blend */
        struct cpu_tex_ctx ctxA = {gold_A, TW, TH, false, false, false};
        struct cpu_tex_ctx ctxB = {gold_B, TW, TH, true, true, false};
        uint32_t x0 = (uint32_t)floorf((q1[0].x + 1.0f) * 0.5f * (float)W);
        uint32_t y0 = (uint32_t)floorf((q1[0].y + 1.0f) * 0.5f * (float)H);
        uint32_t x1 = (uint32_t)ceilf((q1[2].x + 1.0f) * 0.5f * (float)W);
        uint32_t y1 = (uint32_t)ceilf((q1[2].y + 1.0f) * 0.5f * (float)H);
        for (uint32_t py = y0; py < y1 && py < H; py++) {
            float cy = (float)py + 0.5f;
            float vy = (cy / (float)H * 2.0f - 1.0f - q1[0].y) / (q1[2].y - q1[0].y);
            for (uint32_t px = x0; px < x1 && px < W; px++) {
                float cx = (float)px + 0.5f;
                float vx = (cx / (float)W * 2.0f - 1.0f - q1[0].x) / (q1[2].x - q1[0].x);
                float uv[4] = {vx * 2.0f, vy * 2.0f, 0.0f, 0.0f};
                float sA[4], sB[4];
                cpu_fs_tex(uv, NULL, NULL, &ctxA, sA);
                cpu_fs_tex(uv, NULL, NULL, &ctxB, sB);
                uint8_t *gp = gold + ((size_t)py * W + px) * 4u;
                for (int c = 0; c < 4; c++) {
                    float prev = (float)gp[c] / 255.0f;
                    float tavg = 0.5f * (sA[c] + sB[c]);
                    gp[c] = f32_to_u8(prev * arg_data.w_fb + tavg * arg_data.w_tx);
                }
            }
        }
        eval_render_result((const uint8_t *)m2a_bo_cpu_map(rt_bo), gold, W, H, rt_l.pitch0, res);
        free(gold);
    }

    m2a_bo_release(vb); m2a_bo_release(set0_bo); m2a_bo_release(arg_bo);
    m2a_bo_release(heap_samp_bo); m2a_bo_release(heap_tex_bo);
    free(gold_B); free(gold_A);
    m2a_bo_release(texB_bo); m2a_bo_release(texA_bo); m2a_bo_release(rt_bo);
    return res->status;
}

m2a_status_t m2a_run_render_scenario(struct m2a_device *dev, const char *scenario_id,
                                     struct m2a_scenario_result *out) {
    struct m2a_scenario_result res;
    memset(&res, 0, sizeof(res));
    res.name = scenario_id ? scenario_id : "C02";
    res.is_render = true;
    res.elements = M2A_RT_W * M2A_RT_H;

    if (!dev || !scenario_id) {
        res.status = M2A_ERR_INVALID_ARG;
        if (out) *out = res;
        return res.status;
    }
    if (strcmp(scenario_id, "C01") == 0) {
        return m2a_run_c01_compute(dev, 4096u, out);
    }

    struct render_env env;
    m2a_status_t st = env_init(&env, dev);
    if (st != M2A_OK) {
        res.status = st;
        if (out) *out = res;
        return st;
    }

    if (strcmp(scenario_id, "C02") == 0) {
        st = run_c02(&env, &res);
    } else if (strcmp(scenario_id, "C03") == 0) {
        st = run_c03(&env, &res);
    } else if (strcmp(scenario_id, "C04") == 0) {
        st = run_c04(&env, &res);
    } else if (strcmp(scenario_id, "C05") == 0) {
        st = run_c05(&env, &res);
    } else if (strcmp(scenario_id, "C06") == 0) {
        st = run_c06(&env, &res);
    } else if (strcmp(scenario_id, "C07") == 0) {
        st = run_c07(&env, &res);
    } else if (strcmp(scenario_id, "C08") == 0) {
        st = run_c08(&env, &res);
    } else if (strcmp(scenario_id, "C09") == 0) {
        st = run_c09(&env, &res);
    } else if (strcmp(scenario_id, "C10") == 0) {
        st = run_c10(&env, &res);
    } else if (strcmp(scenario_id, "C11") == 0) {
        st = run_c11(&env, &res);
    } else if (strcmp(scenario_id, "C12") == 0) {
        st = run_c12(&env, &res);
    } else {
        st = M2A_ERR_INVALID_ARG;
    }
    res.status = st;

    env_destroy(&env);
    if (out) {
        *out = res;
    }
    return st;
}
