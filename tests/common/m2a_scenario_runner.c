#include "m2a_scenario_runner.h"
#include "m2a_pixel_diff.h"

#include <stdlib.h>
#include <string.h>

/*
 * A750 (chip_id=0x43051401) compute kernel compiled with Mesa 25.0.7 ir3:
 *   local_size = (64, 1, 1)
 *   global_id  = workgroup_id.x * 64 + local_invocation_id.x
 *   Set 0, slot 0 (IBO): input pair  { uint32 u_in, float f_in } at byte offset gid * 8
 *   Set 0, slot 1 (IBO): output pair { uint32 u_out, float f_out } at byte offset gid * 8
 *   c0.xyzw: { uint32 u_mul, uint32 u_add, float f_scale, float f_bias }
 *   Output:
 *     u_out = (u_in * u_mul) ^ (u_add + gid)
 *     f_out = fma(f_in, f_scale, f_bias)
 *
 * Variant metadata:
 *   full_regs=3, half_regs=0, branchstack=1, constlen_vec4=4,
 *   merged_regs=true, early_preamble=true, double_threadsize=false,
 *   local_id_regid=0x00 (r0.x), workgroup_id_regid=0xc0 (r48.x).
 */
static const uint32_t g_c01_shader_words[64] = {
    0x00000005u, 0x03820000u, 0x00000004u, 0x02820000u,
    0x0063c100u, 0xc02600fcu, 0x0063c100u, 0xc02602fcu,
    0x00000000u, 0x14021000u, 0x200600c0u, 0x4ed000c0u,
    0x00000000u, 0x20244003u, 0x000000c0u, 0x42181000u,
    0x20010000u, 0x46d00004u, 0x00001001u, 0x42180800u,
    0x00000000u, 0x00000000u, 0x04619100u, 0xc0260005u,
    0x10000005u, 0x56500007u, 0x10031002u, 0x63830009u,
    0x00070005u, 0x61818803u, 0x00039000u, 0x61828005u,
    0x00000005u, 0x43f80808u, 0x00000000u, 0x00000100u,
    0x04675100u, 0xc0260208u, 0x00000000u, 0xfbc21000u,
    0x00000000u, 0xe3ca0000u, 0x00000000u, 0x03000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};

static uint32_t f32_bits(float v) {
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static float u32_as_f32(uint32_t u) {
    float v = 0.0f;
    memcpy(&v, &u, sizeof(v));
    return v;
}

void m2a_c01_reference_shader(const uint32_t **out_words, uint32_t *out_word_count) {
    if (out_words) {
        *out_words = g_c01_shader_words;
    }
    if (out_word_count) {
        *out_word_count = (uint32_t)(sizeof(g_c01_shader_words) / sizeof(g_c01_shader_words[0]));
    }
}

m2a_status_t m2a_run_c01_compute(struct m2a_device *dev, uint32_t num_elements,
                                 struct m2a_scenario_result *out) {
    struct m2a_scenario_result res;
    memset(&res, 0, sizeof(res));
    res.name = "C01_Compute_SSBO_Int_FP32";
    res.elements = num_elements;

    if (!dev || num_elements == 0u) {
        res.status = M2A_ERR_INVALID_ARG;
        if (out) {
            *out = res;
        }
        return M2A_ERR_INVALID_ARG;
    }

    uint32_t n_elems = (num_elements + 63u) & ~63u;
    res.elements = n_elems;
    uint64_t buf_bytes = (uint64_t)n_elems * 8ULL;

    struct m2a_bo *shader_bo = NULL;
    struct m2a_bo *src_bo = NULL;
    struct m2a_bo *dst_bo = NULL;
    struct m2a_bo *ts_bo = NULL;
    struct m2a_queue *q = NULL;
    struct m2a_cmdbuf *cb = NULL;
    uint32_t *exp_u = NULL;
    uint32_t *act_u = NULL;
    float *exp_f = NULL;
    float *act_f = NULL;

    m2a_status_t st = m2a_bo_alloc(dev, 4096ULL, M2A_BO_SHADER | M2A_BO_CPU_CACHED,
                                   false, &shader_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, buf_bytes, M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,
                      false, &src_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, buf_bytes, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                      false, &dst_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_bo_alloc(dev, 64ULL, M2A_BO_GPU_READ_WRITE | M2A_BO_CPU_CACHED,
                      false, &ts_bo);
    if (st != M2A_OK) {
        goto cleanup;
    }

    void *sh_map = m2a_bo_cpu_map(shader_bo);
    uint32_t *src_map = (uint32_t *)m2a_bo_cpu_map(src_bo);
    uint32_t *dst_map = (uint32_t *)m2a_bo_cpu_map(dst_bo);
    uint64_t *ts_map = (uint64_t *)m2a_bo_cpu_map(ts_bo);
    if (!sh_map || !src_map || !dst_map || !ts_map) {
        st = M2A_ERR_IO;
        goto cleanup;
    }

    memcpy(sh_map, g_c01_shader_words, sizeof(g_c01_shader_words));
    memset(ts_map, 0, 64u);

    const uint32_t u_mul = 0x00010003u;
    const uint32_t u_add = 0x13572468u;
    const float f_scale = 1.75f;
    const float f_bias = -3.25f;

    exp_u = (uint32_t *)malloc((size_t)n_elems * sizeof(uint32_t));
    act_u = (uint32_t *)malloc((size_t)n_elems * sizeof(uint32_t));
    exp_f = (float *)malloc((size_t)n_elems * sizeof(float));
    act_f = (float *)malloc((size_t)n_elems * sizeof(float));
    if (!exp_u || !act_u || !exp_f || !act_f) {
        st = M2A_ERR_NO_MEM;
        goto cleanup;
    }

    for (uint32_t i = 0u; i < n_elems; i++) {
        uint32_t a = 0x10203000u + (i * 7u);
        float b = (float)((int32_t)(i % 1024u) - 512) * 0.25f;

        src_map[(size_t)i * 2u + 0u] = a;
        src_map[(size_t)i * 2u + 1u] = f32_bits(b);

        /* Poison destination buffer beforehand to prove GPU shader execution overwrites it. */
        dst_map[(size_t)i * 2u + 0u] = 0xDEADBEEFu;
        dst_map[(size_t)i * 2u + 1u] = 0xDEADBEEFu;

        exp_u[i] = (a * u_mul) ^ (u_add + i);
        exp_f[i] = (b * f_scale) + f_bias;
    }

    m2a_bo_sync_cache(shader_bo, 0ULL, sizeof(g_c01_shader_words), M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(src_bo, 0ULL, buf_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(dst_bo, 0ULL, buf_bytes, M2A_CACHE_CLEAN);
    m2a_bo_sync_cache(ts_bo, 0ULL, 64ULL, M2A_CACHE_CLEAN);

    st = m2a_queue_create(dev, 0u, &q);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_begin(q, &cb);
    if (st != M2A_OK) {
        goto cleanup;
    }

    const uint32_t consts[4] = {
        u_mul,
        u_add,
        f32_bits(f_scale),
        f32_bits(f_bias),
    };
    const struct m2a_compute_buf_binding bindings[2] = {
        {
            .set = 0u,
            .slot = 0u,
            .kind = M2A_BINDLESS_BUF_IBO_RO,
            .bo = src_bo,
            .offset = 0ULL,
            .size_bytes = buf_bytes,
            .elem_bytes = 4u,
        },
        {
            .set = 0u,
            .slot = 1u,
            .kind = M2A_BINDLESS_BUF_IBO_RW,
            .bo = dst_bo,
            .offset = 0ULL,
            .size_bytes = buf_bytes,
            .elem_bytes = 4u,
        },
    };

    struct m2a_compute_dispatch disp;
    memset(&disp, 0, sizeof(disp));
    disp.shader_bo = shader_bo;
    disp.shader_offset = 0ULL;
    disp.shader_bytes = (uint32_t)sizeof(g_c01_shader_words);
    disp.full_regs = 3u;
    disp.half_regs = 0u;
    disp.branchstack = 1u;
    disp.constlen_vec4 = 4u;
    disp.shared_bytes = 0u;
    disp.merged_regs = true;
    disp.early_preamble = true;
    disp.double_threadsize = false;
    disp.force_linear_dispatch = false;
    disp.local_id_regid = 0x00u;
    disp.linear_local_id_regid = 0xfcu;
    disp.workgroup_id_regid = 0xc0u;
    disp.workgroup_size_regid = 0xfcu;
    disp.workgroup_offset_regid = 0xfcu;
    disp.uses_bindless_ibo = true;
    disp.uses_bindless_ubo = false;
    disp.num_ibo = 2u;
    disp.local_size[0] = 64u;
    disp.local_size[1] = 1u;
    disp.local_size[2] = 1u;
    disp.workgroups[0] = n_elems / 64u;
    disp.workgroups[1] = 1u;
    disp.workgroups[2] = 1u;
    disp.const_dwords = consts;
    disp.const_dword_count = 4u;
    disp.const_dst_vec4 = 0u;
    disp.bindings = bindings;
    disp.binding_count = 2u;
    disp.timestamp_bo = ts_bo;
    disp.timestamp_offset = 0ULL;

    m2a_a7xx_hw_ops()->emit_compute(cb, &disp);

    uint64_t epoch = 0ULL;
    st = m2a_cmdbuf_commit(cb, &epoch);
    if (st != M2A_OK) {
        goto cleanup;
    }
    st = m2a_cmdbuf_wait_completed(cb, UINT64_MAX);
    if (st != M2A_OK) {
        goto cleanup;
    }

    m2a_bo_sync_cache(dst_bo, 0ULL, buf_bytes, M2A_CACHE_INVALIDATE);
    m2a_bo_sync_cache(ts_bo, 0ULL, 64ULL, M2A_CACHE_INVALIDATE);

    for (uint32_t i = 0u; i < n_elems; i++) {
        uint32_t u_val = dst_map[(size_t)i * 2u + 0u];
        uint32_t f_u = dst_map[(size_t)i * 2u + 1u];
        if (u_val == 0xDEADBEEFu && exp_u[i] != 0xDEADBEEFu) {
            res.poison_remaining++;
        }
        if (f_u == 0xDEADBEEFu && f32_bits(exp_f[i]) != 0xDEADBEEFu) {
            res.poison_remaining++;
        }
        act_u[i] = u_val;
        act_f[i] = u32_as_f32(f_u);
    }

    struct m2a_int_diff_stats int_diff;
    struct m2a_float_diff_stats flt_diff;
    bool ok_u = m2a_diff_u32_exact(act_u, exp_u, n_elems, &int_diff);
    bool ok_f = m2a_diff_f32_ulp(act_f, exp_f, n_elems, 1u, &flt_diff);

    res.int_max_abs_diff = int_diff.max_abs_diff;
    res.float_max_ulp = flt_diff.max_ulp_diff;

    uint64_t ts0 = ts_map[0];
    uint64_t ts1 = ts_map[1];
    res.gpu_ticks = (ts1 >= ts0) ? (ts1 - ts0) : 0ULL;
    /* Adreno CP_ALWAYS_ON_COUNTER ticks at 19.2 MHz. */
    res.gpu_time_us = ((double)res.gpu_ticks * 1000000.0) / 19200000.0;
    res.passed = (res.poison_remaining == 0u) && ok_u && ok_f && (int_diff.max_abs_diff == 0ULL);
    res.status = res.passed ? M2A_OK : M2A_ERR_IO;
    st = res.status;

cleanup:
    res.status = st;
    if (out) {
        *out = res;
    }
    free(exp_u);
    free(act_u);
    free(exp_f);
    free(act_f);
    if (cb) {
        m2a_cmdbuf_release(cb);
    }
    if (q) {
        m2a_queue_destroy(q);
    }
    if (ts_bo) {
        m2a_bo_release(ts_bo);
    }
    if (dst_bo) {
        m2a_bo_release(dst_bo);
    }
    if (src_bo) {
        m2a_bo_release(src_bo);
    }
    if (shader_bo) {
        m2a_bo_release(shader_bo);
    }
    return st;
}
