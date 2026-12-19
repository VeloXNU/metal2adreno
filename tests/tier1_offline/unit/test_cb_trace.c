#include "m2a_test_harness.h"
#include "test_suites.h"

#include "hw/adreno/adreno_gmem.h"
#include "hw/adreno/adreno_pipeline.h"
#include "hw/adreno/adreno_render.h"
#include "hw/adreno/adreno_texture.h"
#include "m2a/m2a.h"
#include "m2a/m2a_cb_trace.h"
#include "m2a/m2a_compiler.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void clear_trace_env(void) {
    unsetenv("M2A_TRACE_DIR");
    unsetenv("M2A_TRACE_OUT");
    unsetenv("M2A_TRACE_PROC");
    unsetenv("M2A_TRACE_MAX_CBS");
}

static void test_disabled_zero_overhead(void) {
    clear_trace_env();
    m2a_trace_reinit_for_test();

    M2A_ASSERT(!m2a_trace_is_enabled());
    M2A_ASSERT(M2A_TRACE_ENABLED() == 0);
    M2A_ASSERT(m2a_trace_get_mode() == M2A_TRACE_OUT_OFF);
    M2A_ASSERT(m2a_cb_recorder_create() == NULL);

    setenv("M2A_TRACE_OUT", "off", 1);
    setenv("M2A_TRACE_DIR", "/tmp", 1);
    m2a_trace_reinit_for_test();
    M2A_ASSERT(!m2a_trace_is_enabled());
    M2A_ASSERT(m2a_trace_get_mode() == M2A_TRACE_OUT_OFF);

#if !M2A_ENABLE_CB_TRACE
    setenv("M2A_TRACE_OUT", "log_all", 1);
    m2a_trace_reinit_for_test();
    M2A_ASSERT(!m2a_trace_is_enabled());
    M2A_ASSERT(M2A_TRACE_ENABLED() == 0);
    M2A_ASSERT(m2a_cb_recorder_create() == NULL);
#endif

    clear_trace_env();
    m2a_trace_reinit_for_test();
}

#if M2A_ENABLE_CB_TRACE
static void test_file_trace_roundtrip_and_caps(void) {
    char tmpl[] = "/tmp/m2a_trace_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    M2A_ASSERT(dir != NULL);

    clear_trace_env();
    setenv("M2A_TRACE_DIR", dir, 1);
    setenv("M2A_TRACE_OUT", "file", 1);
    setenv("M2A_TRACE_MAX_CBS", "2", 1);
    m2a_trace_reinit_for_test();

    M2A_ASSERT(m2a_trace_is_enabled());
    M2A_ASSERT(m2a_trace_get_mode() == M2A_TRACE_OUT_FILE);

    struct m2a_cb_recorder *rec = m2a_cb_recorder_create();
    M2A_ASSERT(rec != NULL);

    uint32_t vs_code[32];
    uint32_t fs_code[32];
    memset(vs_code, 0, sizeof(vs_code));
    memset(fs_code, 0, sizeof(fs_code));
    vs_code[1] = 0x03000000u;
    fs_code[1] = 0x03000000u;

    struct m2a_shader_bin vs_bin;
    memset(&vs_bin, 0, sizeof(vs_bin));
    vs_bin.stage = M2A_SHADER_STAGE_VERTEX;
    vs_bin.gpu_id = 750u;
    vs_bin.chip_id = 0x43051401u;
    vs_bin.code = vs_code;
    vs_bin.code_bytes = sizeof(vs_code);
    vs_bin.code_dwords = 32u;
    vs_bin.instrlen = 1u;
    vs_bin.constlen = 4u;
    vs_bin.branchstack = 1u;
    vs_bin.full_regs = 2u;
    vs_bin.num_ubos = 1u;
    vs_bin.writes_pos = true;
    vs_bin.outputs_count = 1u;
    vs_bin.outputs[0].slot = M2A_NIR_VARYING_SLOT_POS;
    vs_bin.outputs[0].regid = 0u;
    vs_bin.outputs[0].compmask = 0xfu;

    struct m2a_shader_bin fs_bin;
    memset(&fs_bin, 0, sizeof(fs_bin));
    fs_bin.stage = M2A_SHADER_STAGE_FRAGMENT;
    fs_bin.gpu_id = 750u;
    fs_bin.chip_id = 0x43051401u;
    fs_bin.code = fs_code;
    fs_bin.code_bytes = sizeof(fs_code);
    fs_bin.code_dwords = 32u;
    fs_bin.instrlen = 1u;
    fs_bin.constlen = 4u;
    fs_bin.branchstack = 1u;
    fs_bin.full_regs = 2u;
    fs_bin.num_ubos = 1u;
    fs_bin.num_textures = 1u;
    fs_bin.num_samplers = 1u;
    fs_bin.uses_fbfetch = true;
    fs_bin.outputs_count = 1u;
    fs_bin.outputs[0].slot = M2A_NIR_FRAG_RESULT_DATA0;
    fs_bin.outputs[0].regid = 0u;
    fs_bin.outputs[0].compmask = 0xfu;

    uint32_t vs_idx = m2a_cb_recorder_add_shader_bin(rec, &vs_bin, "plane__vertex", "RenderBox.metallib");
    uint32_t vs_dup = m2a_cb_recorder_add_shader_bin(rec, &vs_bin, "plane__vertex", "RenderBox.metallib");
    uint32_t fs_idx = m2a_cb_recorder_add_shader_bin(rec, &fs_bin, "filter_blur_fragment", "RenderBox.metallib");
    M2A_ASSERT(vs_idx == 0u);
    M2A_ASSERT(vs_dup == vs_idx); /* deduplicated */
    M2A_ASSERT(fs_idx == 1u);

    /* Large buffer > 64 KiB must be bounded to M2A_CB_TRACE_MAX_BUF_SNAP */
    uint8_t *big_buf = (uint8_t *)malloc(80000u);
    M2A_ASSERT(big_buf != NULL);
    memset(big_buf, 0x5au, 80000u);
    uint32_t b_idx = m2a_cb_recorder_add_buffer_snap(rec, big_buf, 0ULL, big_buf, 80000u, 80000u);
    uint32_t b_dup = m2a_cb_recorder_add_buffer_snap(rec, big_buf, 0ULL, big_buf, 80000u, 80000u);
    M2A_ASSERT(b_idx == 0u);
    M2A_ASSERT(b_dup == b_idx);

    struct m2a_trace_texture_desc td;
    memset(&td, 0, sizeof(td));
    td.width = 706u;
    td.height = 272u;
    td.depth = 1u;
    td.format = M2A_FMT_BGRA8_UNORM;
    td.mip_levels = 1u;
    td.sample_count = 1u;
    td.ubwc = 1u;
    uint32_t t_idx = m2a_cb_recorder_add_texture(rec, &td, &td, NULL);
    M2A_ASSERT(t_idx == 0u);

    struct a7xx_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.mag_filter = A7XX_TEX_FILTER_LINEAR;
    sd.min_filter = A7XX_TEX_FILTER_LINEAR;
    sd.wrap_s = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_t = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.wrap_r = A7XX_TEX_WRAP_CLAMP_TO_EDGE;
    sd.max_aniso = 1u;
    uint32_t s_idx = m2a_cb_recorder_add_sampler(rec, &sd);
    uint32_t s_dup = m2a_cb_recorder_add_sampler(rec, &sd);
    M2A_ASSERT(s_idx == 0u);
    M2A_ASSERT(s_dup == s_idx);

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 706u;
    pass.height = 272u;
    pass.color_count = 3u;
    pass.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    pass.colors[0].load_op = A7XX_LOAD_DONT_CARE;
    pass.colors[0].store_op = A7XX_STORE_STORE;
    pass.colors[1].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[1].load_op = A7XX_LOAD_CLEAR;
    pass.colors[1].store_op = A7XX_STORE_DONT_CARE;
    pass.colors[2].format = M2A_FMT_RGBA16_FLOAT;
    pass.colors[2].load_op = A7XX_LOAD_LOAD;
    pass.colors[2].store_op = A7XX_STORE_DONT_CARE;
    pass.has_ds = true;
    pass.ds.format = M2A_FMT_S8_UINT;
    pass.ds.depth_load_op = A7XX_LOAD_DONT_CARE;
    pass.ds.stencil_load_op = A7XX_LOAD_CLEAR;
    pass.ds.store_op = A7XX_STORE_DONT_CARE;
    pass.uses_fb_fetch = true;

    uint32_t mips[8] = {1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
    uint8_t ubwcs[8] = {1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};
    uint32_t rp0 = m2a_cb_recorder_begin_rp(rec, &pass, mips, ubwcs, true, NULL, true);
    M2A_ASSERT(rp0 == 0u);

    struct m2a_trace_draw_rec dr;
    memset(&dr, 0, sizeof(dr));
    dr.vs_idx = vs_idx;
    dr.fs_idx = fs_idx;
    dr.prim_type = A7XX_PRIM_TRISTRIP;
    dr.pipeline_samples = 1u;
    dr.mrt_count = 3u;
    dr.mrt_formats[0] = M2A_FMT_RGBA16_FLOAT;
    dr.mrt_formats[1] = M2A_FMT_BGRA8_UNORM;
    dr.mrt_formats[2] = M2A_FMT_RGBA16_FLOAT;
    dr.is_indexed = true;
    dr.index_type = A7XX_INDEX_16;
    dr.index_count = 4u;
    dr.instance_count = 1u;
    dr.index_buf_idx = b_idx;

    uint32_t op0 = m2a_cb_recorder_begin_draw(rec, rp0, &dr);
    M2A_ASSERT(op0 == 0u);
    m2a_cb_recorder_draw_bind_buf(rec, op0, M2A_TRACE_STAGE_FS, 0u, 80000u, 0u, 0u, b_idx);
    m2a_cb_recorder_draw_bind_tex(rec, op0, M2A_TRACE_STAGE_FS, 0u, t_idx);
    m2a_cb_recorder_draw_bind_samp(rec, op0, M2A_TRACE_STAGE_FS, 0u, s_idx);

    struct a7xx_gmem_config gmem;
    memset(&gmem, 0, sizeof(gmem));
    gmem.bin_w = 256u;
    gmem.bin_h = 256u;
    gmem.nbins_x = 3u;
    gmem.nbins_y = 2u;
    m2a_cb_recorder_end_rp(rec, rp0, &gmem, true, true);

    char out_path[512];
    snprintf(out_path, sizeof(out_path), "%s/test_roundtrip.m2at", dir);
    M2A_ASSERT(m2a_cb_recorder_write_to_path(rec, out_path) == M2A_OK);
    m2a_cb_recorder_destroy(rec);
    free(big_buf);

    struct m2a_trace_loaded tr;
    M2A_ASSERT(m2a_trace_load_file(out_path, &tr) == M2A_OK);
    M2A_ASSERT(tr.hdr->magic == M2A_CB_TRACE_MAGIC);
    M2A_ASSERT(tr.hdr->version == M2A_CB_TRACE_VERSION);
    M2A_ASSERT(tr.hdr->shader_count == 2u);
    M2A_ASSERT(tr.hdr->rp_count == 1u);
    M2A_ASSERT(tr.hdr->op_count == 1u);
    M2A_ASSERT(tr.hdr->buffer_count == 1u);
    M2A_ASSERT(tr.buffers[0].orig_size == 80000u);
    M2A_ASSERT(tr.buffers[0].snap_bytes == M2A_CB_TRACE_MAX_BUF_SNAP);
    M2A_ASSERT(tr.rps[0].width == 706u && tr.rps[0].height == 272u);
    M2A_ASSERT(tr.rps[0].fb_fetch == 1u);
    M2A_ASSERT(tr.ops[0].index_count == 4u);
    m2a_trace_unload(&tr);

    /* Corrupt header / truncation check */
    FILE *fp = fopen(out_path, "r+b");
    M2A_ASSERT(fp != NULL);
    uint32_t bad_magic = 0x12345678u;
    M2A_ASSERT(fwrite(&bad_magic, sizeof(bad_magic), 1u, fp) == 1u);
    fclose(fp);
    M2A_ASSERT(m2a_trace_load_file(out_path, &tr) == M2A_ERR_INVALID_ARG);

    /* Test M2A_TRACE_MAX_CBS=2 limit (seq 0 was created above) */
    struct m2a_cb_recorder *rec1 = m2a_cb_recorder_create();
    M2A_ASSERT(rec1 != NULL);
    M2A_ASSERT(m2a_cb_recorder_write_and_destroy(rec1) == M2A_OK);
    M2A_ASSERT(m2a_cb_recorder_create() == NULL);
    M2A_ASSERT(!m2a_trace_is_enabled());

    /* Test EACCES silent disable */
    if (geteuid() != 0) {
        setenv("M2A_TRACE_MAX_CBS", "16", 1);
        m2a_trace_reinit_for_test();
        M2A_ASSERT(m2a_trace_is_enabled());
        struct m2a_cb_recorder *r_deny = m2a_cb_recorder_create();
        M2A_ASSERT(r_deny != NULL);
        M2A_ASSERT(m2a_cb_recorder_write_to_path(r_deny, "/etc/m2a_denied_cb0.m2at") == M2A_ERR_IO);
        M2A_ASSERT(!m2a_trace_is_enabled());
        m2a_cb_recorder_destroy(r_deny);
    }

    /* Cleanup temp directory */
    char rm_cmd[600];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", dir);
    (void)system(rm_cmd);
    clear_trace_env();
    m2a_trace_reinit_for_test();
}

struct log_capture {
    char     lines[256][128];
    uint32_t count;
};

static void test_log_sink(void *ctx, const char *line) {
    struct log_capture *cap = (struct log_capture *)ctx;
    M2A_ASSERT(line != NULL);
    /* Enforce hard line-length cap <= 112 ASCII chars for usb-kernel.log! */
    M2A_ASSERT(strlen(line) <= 112u);
    if (cap->count < 256u) {
        snprintf(cap->lines[cap->count++], 128u, "%s", line);
    }
}

static size_t b64_decode_all(const char *b64, uint8_t *out, size_t out_cap) {
    static int8_t dec_tbl[256];
    static bool tbl_init = false;
    if (!tbl_init) {
        memset(dec_tbl, -1, sizeof(dec_tbl));
        const char *alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; i++) {
            dec_tbl[(unsigned char)alpha[i]] = (int8_t)i;
        }
        tbl_init = true;
    }
    size_t len = strlen(b64);
    size_t out_n = 0u;
    for (size_t i = 0u; i + 3u < len; i += 4u) {
        int8_t v0 = dec_tbl[(unsigned char)b64[i]];
        int8_t v1 = dec_tbl[(unsigned char)b64[i + 1u]];
        int8_t v2 = (b64[i + 2u] == '=') ? 0 : dec_tbl[(unsigned char)b64[i + 2u]];
        int8_t v3 = (b64[i + 3u] == '=') ? 0 : dec_tbl[(unsigned char)b64[i + 3u]];
        if (v0 < 0 || v1 < 0) return 0u;
        uint32_t triple = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) |
                          ((uint32_t)v2 << 6) | (uint32_t)v3;
        if (out_n < out_cap) out[out_n++] = (uint8_t)((triple >> 16) & 0xffu);
        if (b64[i + 2u] != '=' && out_n < out_cap) out[out_n++] = (uint8_t)((triple >> 8) & 0xffu);
        if (b64[i + 3u] != '=' && out_n < out_cap) out[out_n++] = (uint8_t)(triple & 0xffu);
    }
    return out_n;
}

static void test_dev_log_sink(void *ctx, const char *line) {
    m2a_device_send_log_note((struct m2a_device *)ctx, line);
}

static void test_log_chunk_serializer_and_modes(void) {
    clear_trace_env();
    setenv("M2A_TRACE_OUT", "log_all", 1);
    setenv("M2A_TRACE_MAX_CBS", "8", 1);
    m2a_trace_reinit_for_test();

    M2A_ASSERT(m2a_trace_is_enabled());
    M2A_ASSERT(m2a_trace_get_mode() == M2A_TRACE_OUT_LOG_ALL);

    struct m2a_cb_recorder *rec = m2a_cb_recorder_create();
    M2A_ASSERT(rec != NULL);

    uint32_t vs_code[32] = {0u, 0x03000000u};
    struct m2a_shader_bin sb;
    memset(&sb, 0, sizeof(sb));
    sb.stage = M2A_SHADER_STAGE_VERTEX;
    sb.code = vs_code;
    sb.code_bytes = sizeof(vs_code);
    sb.code_dwords = 32u;
    sb.instrlen = 1u;
    sb.constlen = 4u;
    uint32_t vs_i = m2a_cb_recorder_add_shader_bin(rec, &sb, "plane__vertex", "RenderBox.metallib");
    sb.stage = M2A_SHADER_STAGE_FRAGMENT;
    sb.uses_fbfetch = true;
    uint32_t fs_i = m2a_cb_recorder_add_shader_bin(rec, &sb, "filter_blur_fragment", "RenderBox.metallib");

    struct m2a_render_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 706u;
    pass.height = 272u;
    pass.color_count = 3u;
    pass.colors[0].format = M2A_FMT_RGBA16_FLOAT;
    pass.colors[1].format = M2A_FMT_BGRA8_UNORM;
    pass.colors[2].format = M2A_FMT_RGBA16_FLOAT;
    pass.has_ds = true;
    pass.ds.format = M2A_FMT_S8_UINT;
    uint32_t rp = m2a_cb_recorder_begin_rp(rec, &pass, NULL, NULL, true, NULL, true);

    struct m2a_trace_draw_rec dr;
    memset(&dr, 0, sizeof(dr));
    dr.vs_idx = vs_i;
    dr.fs_idx = fs_i;
    dr.prim_type = A7XX_PRIM_TRISTRIP;
    dr.mrt_count = 3u;
    dr.is_indexed = true;
    dr.index_type = A7XX_INDEX_16;
    dr.index_count = 4u;
    uint32_t op = m2a_cb_recorder_begin_draw(rec, rp, &dr);
    m2a_cb_recorder_draw_bind_buf(rec, op, M2A_TRACE_STAGE_FS, 0u, 160u, 0u, 0u, UINT32_MAX);
    m2a_cb_recorder_end_rp(rec, rp, NULL, true, true);

    struct log_capture cap;
    memset(&cap, 0, sizeof(cap));
    M2A_ASSERT(m2a_cb_recorder_flush_log(rec, test_log_sink, &cap) == M2A_OK);
    m2a_cb_recorder_destroy(rec);

    M2A_ASSERT(cap.count >= 3u);
    uint32_t beg_cb = 0u, beg_bytes = 0u, beg_crc = 0u;
    char beg_proc[32] = {0};
    M2A_ASSERT(sscanf(cap.lines[0], "M2A_GPU_TRACE_BEGIN cb=%u p=%31s n=%u c=%x",
                      &beg_cb, beg_proc, &beg_bytes, &beg_crc) == 4);
    M2A_ASSERT(beg_bytes > 0u && beg_bytes <= 2048u);

    uint8_t decoded[4096];
    size_t dec_off = 0u;
    for (uint32_t i = 1u; i + 1u < cap.count; i++) {
        uint32_t c_cb = 0u, c_idx = 0u;
        char b64[128] = {0};
        M2A_ASSERT(sscanf(cap.lines[i], "M2A_GPU_TRACE_CHUNK %u %u %127s",
                          &c_cb, &c_idx, b64) == 3);
        M2A_ASSERT(c_cb == beg_cb);
        M2A_ASSERT(c_idx == i - 1u);
        dec_off += b64_decode_all(b64, decoded + dec_off, sizeof(decoded) - dec_off);
    }
    uint32_t end_cb = 0u;
    M2A_ASSERT(sscanf(cap.lines[cap.count - 1u], "M2A_GPU_TRACE_END cb=%u", &end_cb) == 1);
    M2A_ASSERT(end_cb == beg_cb);
    M2A_ASSERT(dec_off == beg_bytes);
    M2A_ASSERT(m2a_trace_crc32(decoded, dec_off) == beg_crc);

    uint32_t m2am_magic = 0u;
    memcpy(&m2am_magic, decoded, sizeof(m2am_magic));
    M2A_ASSERT(m2am_magic == M2A_CB_TRACE_META_MAGIC);

    /* Verify log_on_err vs log_all mode reporting + transport send_note routing */
    setenv("M2A_TRACE_OUT", "log_on_err", 1);
    m2a_trace_reinit_for_test();
    M2A_ASSERT(m2a_trace_is_enabled());
    M2A_ASSERT(m2a_trace_get_mode() == M2A_TRACE_OUT_LOG_ON_ERR);

    struct m2a_fake_a750_config fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.va_bits = 36u;
    fcfg.client_iova = true;
    const struct m2a_transport_ops *ops = NULL;
    void *fctx = NULL;
    M2A_ASSERT(m2a_fake_a750_create(&fcfg, &ops, &fctx) == M2A_OK);
    struct m2a_device_config dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    struct m2a_device *dev = NULL;
    M2A_ASSERT(m2a_device_create(ops, fctx, &dcfg, &dev) == M2A_OK);

    /* Healthy frame in log_on_err: 0 trace notes emitted */
    uint64_t n0 = m2a_fake_a750_note_count(fctx);
    struct m2a_cb_recorder *rec_ok = m2a_cb_recorder_create();
    M2A_ASSERT(rec_ok != NULL);
    /* Simulated healthy commit: do not flush */
    m2a_cb_recorder_destroy(rec_ok);
    M2A_ASSERT(m2a_fake_a750_note_count(fctx) == n0);

    /* Error frame in log_on_err: flushes M2A_GPU_TRACE_* lines via m2a_device_send_log_note */
    struct m2a_cb_recorder *rec_err = m2a_cb_recorder_create();
    M2A_ASSERT(rec_err != NULL);
    (void)m2a_cb_recorder_begin_rp(rec_err, &pass, NULL, NULL, false, NULL, true);
    M2A_ASSERT(m2a_cb_recorder_flush_log(rec_err, test_dev_log_sink, dev) == M2A_OK);
    m2a_cb_recorder_destroy(rec_err);
    M2A_ASSERT(m2a_fake_a750_note_count(fctx) > n0);

    m2a_device_destroy(dev);
    m2a_fake_a750_destroy(fctx);
    clear_trace_env();
    m2a_trace_reinit_for_test();
}
#endif /* M2A_ENABLE_CB_TRACE */

void run_cb_trace_tests(void) {
    printf("  [suite] cb_trace\n");
    test_disabled_zero_overhead();
#if M2A_ENABLE_CB_TRACE
    test_file_trace_roundtrip_and_caps();
    test_log_chunk_serializer_and_modes();
#endif
}
