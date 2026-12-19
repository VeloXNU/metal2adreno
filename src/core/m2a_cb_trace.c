#include "m2a/m2a_cb_trace.h"
#include "m2a/m2a_compiler.h"
#include "hw/adreno/adreno_gmem.h"
#include "hw/adreno/adreno_pipeline.h"
#include "hw/adreno/adreno_render.h"
#include "hw/adreno/adreno_texture.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <time.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
extern const char *getprogname(void);
#endif

/* Compile-time ABI layout checks matching tools/m2a_trace_replay.py */
_Static_assert(sizeof(struct m2a_trace_hdr) == 192u, "m2a_trace_hdr size");
_Static_assert(sizeof(struct m2a_trace_shader_io) == 8u, "m2a_trace_shader_io size");
_Static_assert(sizeof(struct m2a_trace_prefetch) == 12u, "m2a_trace_prefetch size");
_Static_assert(sizeof(struct m2a_trace_ubo_range) == 20u, "m2a_trace_ubo_range size");
_Static_assert(sizeof(struct m2a_trace_shader) == 3120u, "m2a_trace_shader size");
_Static_assert(sizeof(struct m2a_trace_color_attach) == 60u, "m2a_trace_color_attach size");
_Static_assert(sizeof(struct m2a_trace_rp) == 580u, "m2a_trace_rp size");
_Static_assert(sizeof(struct m2a_trace_blend_attach) == 8u, "m2a_trace_blend_attach size");
_Static_assert(sizeof(struct m2a_trace_stencil_face) == 8u, "m2a_trace_stencil_face size");
_Static_assert(sizeof(struct m2a_trace_vtx_binding) == 12u, "m2a_trace_vtx_binding size");
_Static_assert(sizeof(struct m2a_trace_vtx_attrib) == 16u, "m2a_trace_vtx_attrib size");
_Static_assert(sizeof(struct m2a_trace_viewport) == 24u, "m2a_trace_viewport size");
_Static_assert(sizeof(struct m2a_trace_scissor) == 16u, "m2a_trace_scissor size");
_Static_assert(sizeof(struct m2a_trace_op) == 968u, "m2a_trace_op size");
_Static_assert(sizeof(struct m2a_trace_buf_bind) == 24u, "m2a_trace_buf_bind size");
_Static_assert(sizeof(struct m2a_trace_tex_bind) == 12u, "m2a_trace_tex_bind size");
_Static_assert(sizeof(struct m2a_trace_samp_bind) == 12u, "m2a_trace_samp_bind size");
_Static_assert(sizeof(struct m2a_trace_buffer_snap) == 16u, "m2a_trace_buffer_snap size");
_Static_assert(sizeof(struct m2a_trace_texture_desc) == 56u, "m2a_trace_texture_desc size");
_Static_assert(sizeof(struct m2a_trace_sampler_desc) == 32u, "m2a_trace_sampler_desc size");

#if defined(M2A_ENABLE_CB_TRACE) && M2A_ENABLE_CB_TRACE

atomic_int g_m2a_trace_state = 0;

static pthread_once_t g_trace_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_trace_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static enum m2a_trace_out_mode g_trace_mode = M2A_TRACE_OUT_OFF;
static atomic_int g_trace_mode_atomic = M2A_TRACE_OUT_OFF;
static char g_trace_dir[1024];
static char g_trace_proc[M2A_CB_TRACE_PROC_LEN];
static uint32_t g_trace_max_cbs = 256u;
static atomic_uint_fast32_t g_trace_cb_seq = 0;
static atomic_uint_fast32_t g_trace_flush_count = 0;

static void detect_proc_name(char out_name[M2A_CB_TRACE_PROC_LEN]) {
    memset(out_name, 0, M2A_CB_TRACE_PROC_LEN);
    const char *raw = NULL;
    char buf[128];
    memset(buf, 0, sizeof(buf));

#ifdef __APPLE__
    raw = getprogname();
#else
    int fd = open("/proc/self/comm", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof(buf) - 1u);
        close(fd);
        if (n > 0) {
            buf[(size_t)n] = '\0';
            char *nl = strchr(buf, '\n');
            if (nl) {
                *nl = '\0';
            }
            raw = buf;
        }
    }
#endif
    if (!raw || !raw[0]) {
        raw = "m2a_proc";
    }
    const char *slash = strrchr(raw, '/');
    if (slash && slash[1]) {
        raw = slash + 1;
    }
    size_t i = 0u;
    for (; i + 1u < M2A_CB_TRACE_PROC_LEN && raw[i] != '\0'; i++) {
        char c = raw[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            out_name[i] = c;
        } else {
            out_name[i] = '_';
        }
    }
    out_name[i] = '\0';
}

static void trace_init_locked(void) {
    memset(g_trace_dir, 0, sizeof(g_trace_dir));
    detect_proc_name(g_trace_proc);
    g_trace_max_cbs = 256u;
    g_trace_mode = M2A_TRACE_OUT_OFF;

    const char *out_env = getenv("M2A_TRACE_OUT");
    const char *dir = getenv("M2A_TRACE_DIR");
    enum m2a_trace_out_mode mode = M2A_TRACE_OUT_OFF;

    if (out_env && out_env[0] != '\0') {
        if (strcmp(out_env, "off") == 0) {
            mode = M2A_TRACE_OUT_OFF;
        } else if (strcmp(out_env, "log_on_err") == 0) {
            mode = M2A_TRACE_OUT_LOG_ON_ERR;
        } else if (strcmp(out_env, "log_all") == 0) {
            mode = M2A_TRACE_OUT_LOG_ALL;
        } else if (strcmp(out_env, "file") == 0) {
            mode = (dir && dir[0] != '\0') ? M2A_TRACE_OUT_FILE : M2A_TRACE_OUT_OFF;
        }
    } else if (dir && dir[0] != '\0') {
        mode = M2A_TRACE_OUT_FILE;
    }

    if (mode == M2A_TRACE_OUT_OFF) {
        atomic_store_explicit(&g_trace_mode_atomic, M2A_TRACE_OUT_OFF, memory_order_release);
        atomic_store_explicit(&g_m2a_trace_state, 1, memory_order_release);
        return;
    }

    const char *proc_filter = getenv("M2A_TRACE_PROC");
    if (proc_filter && proc_filter[0] != '\0') {
        if (!strstr(g_trace_proc, proc_filter)) {
            atomic_store_explicit(&g_trace_mode_atomic, M2A_TRACE_OUT_OFF, memory_order_release);
            atomic_store_explicit(&g_m2a_trace_state, 1, memory_order_release);
            return;
        }
    }
    const char *max_env = getenv("M2A_TRACE_MAX_CBS");
    if (max_env && max_env[0] != '\0') {
        char *endp = NULL;
        unsigned long v = strtoul(max_env, &endp, 10);
        if (endp != max_env) {
            g_trace_max_cbs = (v > UINT32_MAX) ? UINT32_MAX : (uint32_t)v;
        }
    }
    if (mode == M2A_TRACE_OUT_FILE && dir) {
        snprintf(g_trace_dir, sizeof(g_trace_dir), "%s", dir);
    }
    g_trace_mode = mode;
    atomic_store_explicit(&g_trace_mode_atomic, (int)mode, memory_order_release);
    atomic_store_explicit(&g_m2a_trace_state, 2, memory_order_release);
}

static void trace_once_cb(void) {
    pthread_mutex_lock(&g_trace_cfg_lock);
    trace_init_locked();
    pthread_mutex_unlock(&g_trace_cfg_lock);
}

void m2a_trace_init_once(void) {
    (void)pthread_once(&g_trace_once, trace_once_cb);
}

void m2a_trace_reinit_for_test(void) {
    pthread_mutex_lock(&g_trace_cfg_lock);
    atomic_store_explicit(&g_trace_cb_seq, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_trace_flush_count, 0u, memory_order_relaxed);
    trace_init_locked();
    pthread_mutex_unlock(&g_trace_cfg_lock);
}

enum m2a_trace_out_mode m2a_trace_get_mode(void) {
    if (!m2a_trace_is_enabled()) {
        return M2A_TRACE_OUT_OFF;
    }
    return (enum m2a_trace_out_mode)atomic_load_explicit(&g_trace_mode_atomic, memory_order_acquire);
}

/* --------------------------------------------------------------------------
 * Recorder Implementation
 * -------------------------------------------------------------------------- */

struct trace_buf_key {
    const void *ptr;
    uint64_t    off;
    uint32_t    snap_bytes;
};

struct m2a_cb_recorder {
    uint32_t cb_seq;
    bool     metadata_only;
    char     proc_name[M2A_CB_TRACE_PROC_LEN];

    struct m2a_trace_shader      *shaders;
    uint32_t                      shader_count;
    uint32_t                      shader_cap;

    struct m2a_trace_rp          *rps;
    uint32_t                      rp_count;
    uint32_t                      rp_cap;

    struct m2a_trace_op          *ops;
    uint32_t                      op_count;
    uint32_t                      op_cap;

    struct m2a_trace_buf_bind    *buf_binds;
    uint32_t                      buf_bind_count;
    uint32_t                      buf_bind_cap;

    struct m2a_trace_tex_bind    *tex_binds;
    uint32_t                      tex_bind_count;
    uint32_t                      tex_bind_cap;

    struct m2a_trace_samp_bind   *samp_binds;
    uint32_t                      samp_bind_count;
    uint32_t                      samp_bind_cap;

    struct m2a_trace_buffer_snap *buffers;
    struct trace_buf_key         *buf_keys;
    uint32_t                      buffer_count;
    uint32_t                      buffer_cap;

    struct m2a_trace_texture_desc *textures;
    const void                   **tex_keys;
    uint32_t                       texture_count;
    uint32_t                       texture_cap;

    struct m2a_trace_sampler_desc *samplers;
    uint32_t                       sampler_count;
    uint32_t                       sampler_cap;

    uint8_t *payload;
    uint64_t payload_size;
    uint64_t payload_cap;
};

static bool grow_array(void **ptr, uint32_t *cap, uint32_t elem_size, uint32_t min_cap) {
    uint32_t ncap = (*cap == 0u) ? min_cap : (*cap * 2u);
    if (ncap < *cap) {
        return false;
    }
    void *np = realloc(*ptr, (size_t)ncap * (size_t)elem_size);
    if (!np) {
        return false;
    }
    *ptr = np;
    *cap = ncap;
    return true;
}

static uint64_t append_payload(struct m2a_cb_recorder *rec, const void *data,
                               uint64_t size, uint64_t align) {
    if (!rec) {
        return UINT64_MAX;
    }
    uint64_t off = rec->payload_size;
    if (align > 1u) {
        if (!m2a_align_up_u64(off, align, &off)) {
            return UINT64_MAX;
        }
    }
    uint64_t need = 0u;
    if (!m2a_checked_add_u64(off, size, &need)) {
        return UINT64_MAX;
    }
    if (need > rec->payload_cap) {
        uint64_t ncap = (rec->payload_cap == 0u) ? 4096ULL : rec->payload_cap;
        while (ncap < need) {
            if (ncap > (UINT64_MAX / 2ULL)) {
                ncap = need;
                break;
            }
            ncap *= 2ULL;
        }
        uint8_t *np = (uint8_t *)realloc(rec->payload, (size_t)ncap);
        if (!np) {
            return UINT64_MAX;
        }
        rec->payload = np;
        rec->payload_cap = ncap;
    }
    if (off > rec->payload_size) {
        memset(rec->payload + rec->payload_size, 0, (size_t)(off - rec->payload_size));
    }
    if (size > 0u) {
        if (data) {
            memcpy(rec->payload + off, data, (size_t)size);
        } else {
            memset(rec->payload + off, 0, (size_t)size);
        }
    }
    rec->payload_size = need;
    return off;
}

struct m2a_cb_recorder *m2a_cb_recorder_create(void) {
    if (!m2a_trace_is_enabled()) {
        return NULL;
    }
    uint32_t seq = (uint32_t)atomic_fetch_add_explicit(&g_trace_cb_seq, 1u, memory_order_relaxed);
    pthread_mutex_lock(&g_trace_cfg_lock);
    uint32_t max_cbs = g_trace_max_cbs;
    enum m2a_trace_out_mode mode = g_trace_mode;
    char proc_copy[M2A_CB_TRACE_PROC_LEN];
    memcpy(proc_copy, g_trace_proc, sizeof(proc_copy));
    pthread_mutex_unlock(&g_trace_cfg_lock);

    if (mode != M2A_TRACE_OUT_LOG_ON_ERR && max_cbs > 0u && seq >= max_cbs) {
        atomic_store_explicit(&g_m2a_trace_state, 1, memory_order_release);
        return NULL;
    }

    struct m2a_cb_recorder *rec = (struct m2a_cb_recorder *)calloc(1u, sizeof(*rec));
    if (!rec) {
        return NULL;
    }
    rec->cb_seq = seq;
    rec->metadata_only = (mode == M2A_TRACE_OUT_LOG_ON_ERR || mode == M2A_TRACE_OUT_LOG_ALL);
    memcpy(rec->proc_name, proc_copy, sizeof(rec->proc_name));
    return rec;
}

void m2a_cb_recorder_destroy(struct m2a_cb_recorder *rec) {
    if (!rec) {
        return;
    }
    free(rec->shaders);
    free(rec->rps);
    free(rec->ops);
    free(rec->buf_binds);
    free(rec->tex_binds);
    free(rec->samp_binds);
    free(rec->buffers);
    free(rec->buf_keys);
    free(rec->textures);
    free(rec->tex_keys);
    free(rec->samplers);
    free(rec->payload);
    free(rec);
}

uint32_t m2a_cb_recorder_add_shader_raw(struct m2a_cb_recorder *rec,
                                        const struct m2a_trace_shader *sh,
                                        const void *code_bytes,
                                        const void *const_bytes) {
    if (!rec || !sh) {
        return UINT32_MAX;
    }

    for (uint32_t i = 0u; i < rec->shader_count; i++) {
        const struct m2a_trace_shader *cur = &rec->shaders[i];
        if (cur->stage != sh->stage ||
            cur->code_bytes != sh->code_bytes ||
            cur->constant_data_bytes != sh->constant_data_bytes ||
            strncmp(cur->name, sh->name, M2A_CB_TRACE_NAME_LEN) != 0) {
            continue;
        }
        bool code_eq = true;
        if (sh->code_bytes > 0u && code_bytes && rec->payload) {
            code_eq = (memcmp(rec->payload + cur->code_payload_off, code_bytes, sh->code_bytes) == 0);
        }
        bool const_eq = true;
        if (sh->constant_data_bytes > 0u && const_bytes && rec->payload) {
            const_eq = (memcmp(rec->payload + cur->const_payload_off,
                               const_bytes, sh->constant_data_bytes) == 0);
        }
        if (code_eq && const_eq) {
            return i;
        }
    }

    if (rec->shader_count == rec->shader_cap &&
        !grow_array((void **)&rec->shaders, &rec->shader_cap,
                    (uint32_t)sizeof(*rec->shaders), 8u)) {
        return UINT32_MAX;
    }

    struct m2a_trace_shader entry = *sh;
    entry.code_payload_off = 0ULL;
    entry.const_payload_off = 0ULL;
    if (!rec->metadata_only) {
        if (entry.code_bytes > 0u) {
            uint64_t off = append_payload(rec, code_bytes, entry.code_bytes, M2A_SHADER_ALIGN);
            if (off == UINT64_MAX) {
                return UINT32_MAX;
            }
            entry.code_payload_off = off;
        }
        if (entry.constant_data_bytes > 0u) {
            uint64_t off = append_payload(rec, const_bytes, entry.constant_data_bytes, 16u);
            if (off == UINT64_MAX) {
                return UINT32_MAX;
            }
            entry.const_payload_off = off;
        }
    } else {
        entry.code_bytes = 0u;
        entry.constant_data_bytes = 0u;
    }

    uint32_t idx = rec->shader_count++;
    rec->shaders[idx] = entry;
    return idx;
}

uint32_t m2a_cb_recorder_add_shader_bin(struct m2a_cb_recorder *rec,
                                        const struct m2a_shader_bin *bin,
                                        const char *name,
                                        const char *metallib_path) {
    if (!rec || !bin) {
        return UINT32_MAX;
    }
    struct m2a_trace_shader sh;
    memset(&sh, 0, sizeof(sh));
    sh.stage = (uint32_t)bin->stage;
    if (bin->early_preamble) {
        sh.flags |= M2A_TSF_EARLY_PREAMBLE;
    }
    if (bin->uses_fbfetch) {
        sh.flags |= M2A_TSF_USES_FBFETCH;
    }
    if (bin->dual_src_blend) {
        sh.flags |= M2A_TSF_DUAL_SRC_BLEND;
    }
    if (bin->writes_pos) {
        sh.flags |= M2A_TSF_WRITES_POS;
    }
    if (bin->writes_smask) {
        sh.flags |= M2A_TSF_WRITES_SMASK;
    }
    if (bin->writes_psize) {
        sh.flags |= M2A_TSF_WRITES_PSIZE;
    }
    if (bin->frag_face) {
        sh.flags |= M2A_TSF_FRAG_FACE;
    }
    if (bin->need_full_quad) {
        sh.flags |= M2A_TSF_NEED_FULL_QUAD;
    }
    if (bin->need_pixlod) {
        sh.flags |= M2A_TSF_NEED_PIXLOD;
    }
    if (bin->prefetch_end_of_quad) {
        sh.flags |= M2A_TSF_PREFETCH_EOQ;
    }
    if (bin->double_threadsize) {
        sh.flags |= M2A_TSF_DOUBLE_THREADSIZE;
    }
    if (bin->force_linear_dispatch) {
        sh.flags |= M2A_TSF_FORCE_LINEAR_DISPATCH;
    }
    if (bin->pvtmem_per_wave) {
        sh.flags |= M2A_TSF_PVTMEM_PER_WAVE;
    }
    if (bin->bindless_tex) {
        sh.flags |= M2A_TSF_BINDLESS_TEX;
    }
    if (bin->bindless_samp) {
        sh.flags |= M2A_TSF_BINDLESS_SAMP;
    }
    if (bin->bindless_ibo) {
        sh.flags |= M2A_TSF_BINDLESS_IBO;
    }
    if (bin->bindless_ubo) {
        sh.flags |= M2A_TSF_BINDLESS_UBO;
    }
    sh.flags |= M2A_TSF_MERGED_REGS;

    if (name && name[0]) {
        snprintf(sh.name, sizeof(sh.name), "%s", name);
    } else {
        snprintf(sh.name, sizeof(sh.name), "shader_st%u", sh.stage);
    }
    if (metallib_path && metallib_path[0]) {
        snprintf(sh.metallib_path, sizeof(sh.metallib_path), "%s", metallib_path);
    }

    sh.gpu_id = bin->gpu_id;
    sh.chip_id = bin->chip_id;
    sh.code_bytes = bin->code_bytes;
    sh.code_dwords = bin->code_dwords;
    sh.instrlen = bin->instrlen;
    sh.constlen = bin->constlen;
    sh.pvtmem_bytes = bin->pvtmem_bytes;
    sh.shared_bytes = bin->shared_bytes;
    sh.branchstack = bin->branchstack;
    sh.full_regs = bin->full_regs;
    sh.half_regs = bin->half_regs;
    for (uint32_t i = 0u; i < 3u; i++) {
        sh.local_size[i] = bin->local_size[i];
    }
    sh.num_ubos = bin->num_ubos;
    sh.num_ssbos = bin->num_ssbos;
    sh.num_images = bin->num_images;
    sh.num_textures = bin->num_textures;
    sh.num_samplers = bin->num_samplers;

    sh.fragcoord_compmask = bin->fragcoord_compmask;
    sh.vertexid_regid = M2A_A7XX_REG_INVALID;
    sh.instanceid_regid = M2A_A7XX_REG_INVALID;
    sh.local_id_regid = M2A_A7XX_REG_INVALID;
    sh.linear_local_id_regid = M2A_A7XX_REG_INVALID;
    sh.workgroup_id_regid = M2A_A7XX_REG_INVALID;
    sh.workgroup_size_regid = M2A_A7XX_REG_INVALID;
    sh.workgroup_offset_regid = M2A_A7XX_REG_INVALID;
    sh.coord_regid = M2A_A7XX_REG_INVALID;
    sh.zwcoord_regid = M2A_A7XX_REG_INVALID;
    sh.face_regid = M2A_A7XX_REG_INVALID;
    sh.samp_id_regid = M2A_A7XX_REG_INVALID;
    sh.smask_in_regid = M2A_A7XX_REG_INVALID;
    sh.posz_regid = M2A_A7XX_REG_INVALID;
    memset(sh.ij_regid, M2A_A7XX_REG_INVALID, sizeof(sh.ij_regid));
    memset(sh.mrt_regid, M2A_A7XX_REG_INVALID, sizeof(sh.mrt_regid));

    uint32_t in_n = bin->inputs_count;
    if (in_n > M2A_CB_TRACE_MAX_IO) {
        in_n = M2A_CB_TRACE_MAX_IO;
    }
    sh.inputs_count = in_n;
    for (uint32_t i = 0u; i < in_n; i++) {
        sh.inputs[i].slot = bin->inputs[i].slot;
        sh.inputs[i].regid = bin->inputs[i].regid;
        sh.inputs[i].inloc = bin->inputs[i].inloc;
        sh.inputs[i].compmask = bin->inputs[i].compmask;
        sh.inputs[i].half = bin->inputs[i].half;
        sh.inputs[i].flat = bin->inputs[i].flat;
        sh.inputs[i].sysval = bin->inputs[i].sysval;
        sh.inputs[i].bary = bin->inputs[i].bary;
    }

    uint32_t out_n = bin->outputs_count;
    if (out_n > M2A_CB_TRACE_MAX_IO) {
        out_n = M2A_CB_TRACE_MAX_IO;
    }
    sh.outputs_count = out_n;
    for (uint32_t i = 0u; i < out_n; i++) {
        sh.outputs[i].slot = bin->outputs[i].slot;
        sh.outputs[i].regid = bin->outputs[i].regid;
        sh.outputs[i].inloc = bin->outputs[i].inloc;
        sh.outputs[i].compmask = bin->outputs[i].compmask;
        sh.outputs[i].half = bin->outputs[i].half;
        sh.outputs[i].flat = bin->outputs[i].flat;
        sh.outputs[i].sysval = bin->outputs[i].sysval;
        sh.outputs[i].bary = bin->outputs[i].bary;
    }

    uint32_t pf_n = bin->prefetch_count;
    if (pf_n > M2A_CB_TRACE_MAX_PREFETCH) {
        pf_n = M2A_CB_TRACE_MAX_PREFETCH;
    }
    sh.prefetch_count = pf_n;
    for (uint32_t i = 0u; i < pf_n; i++) {
        sh.prefetches[i].src = bin->prefetches[i].src;
        sh.prefetches[i].samp_id = bin->prefetches[i].samp_id;
        sh.prefetches[i].tex_id = bin->prefetches[i].tex_id;
        sh.prefetches[i].dst = bin->prefetches[i].dst;
        sh.prefetches[i].wrmask = bin->prefetches[i].wrmask;
        sh.prefetches[i].half_precision = bin->prefetches[i].half_precision;
        sh.prefetches[i].bindless = bin->prefetches[i].bindless;
        sh.prefetches[i].samp_bindless_id = bin->prefetches[i].samp_bindless_id;
        sh.prefetches[i].tex_bindless_id = bin->prefetches[i].tex_bindless_id;
    }

    uint32_t ubo_n = bin->num_ubo_ranges;
    if (ubo_n > M2A_CB_TRACE_MAX_UBO_RANGES) {
        ubo_n = M2A_CB_TRACE_MAX_UBO_RANGES;
    }
    sh.num_ubo_ranges = ubo_n;
    for (uint32_t i = 0u; i < ubo_n; i++) {
        sh.ubo_ranges[i].block = bin->ubo_ranges[i].block;
        sh.ubo_ranges[i].dst_offset_bytes = bin->ubo_ranges[i].dst_offset_bytes;
        sh.ubo_ranges[i].src_start_bytes = bin->ubo_ranges[i].src_start_bytes;
        sh.ubo_ranges[i].src_end_bytes = bin->ubo_ranges[i].src_end_bytes;
        sh.ubo_ranges[i].bindless_base = bin->ubo_ranges[i].bindless_base;
        sh.ubo_ranges[i].bindless = bin->ubo_ranges[i].bindless;
    }

    sh.constant_data_bytes = bin->constant_data_size;
    sh.consts_ubo_idx = bin->consts_ubo_idx;
    sh.constant_data_offset = bin->constant_data_offset;
    sh.driver_params_ubo_idx = bin->driver_params_ubo_idx;
    sh.driver_params_ubo_size = bin->driver_params_ubo_size;
    sh.num_driver_params = bin->num_driver_params;
    sh.driver_params_dst_vec4 = bin->driver_params_dst_vec4;
    sh.imm_dst_vec4 = bin->immediates_dst_vec4;
    sh.imm_dwords = bin->immediate_dwords > M2A_CB_TRACE_MAX_IMMS
                        ? M2A_CB_TRACE_MAX_IMMS
                        : bin->immediate_dwords;
    if (sh.imm_dwords > 0u) {
        memcpy(sh.immediates, bin->immediates, (size_t)sh.imm_dwords * sizeof(uint32_t));
    }
    return m2a_cb_recorder_add_shader_raw(rec, &sh, bin->code, bin->constant_data);
}

uint32_t m2a_cb_recorder_add_buffer_snap(struct m2a_cb_recorder *rec,
                                         const void *key_ptr,
                                         uint64_t key_off,
                                         const void *data,
                                         uint32_t orig_size,
                                         uint32_t snap_bytes) {
    if (!rec) {
        return UINT32_MAX;
    }
    if (snap_bytes > M2A_CB_TRACE_MAX_BUF_SNAP) {
        snap_bytes = M2A_CB_TRACE_MAX_BUF_SNAP;
    }
    if (snap_bytes > orig_size && orig_size > 0u) {
        snap_bytes = orig_size;
    }
    if (!data) {
        snap_bytes = 0u;
    }
    if (key_ptr) {
        for (uint32_t i = 0u; i < rec->buffer_count; i++) {
            if (rec->buf_keys[i].ptr == key_ptr &&
                rec->buf_keys[i].off == key_off &&
                rec->buf_keys[i].snap_bytes == snap_bytes) {
                return i;
            }
        }
    }
    if (rec->buffer_count == rec->buffer_cap) {
        uint32_t old_cap = rec->buffer_cap;
        uint32_t ncap = old_cap ? old_cap * 2u : 16u;
        struct m2a_trace_buffer_snap *nb = (struct m2a_trace_buffer_snap *)realloc(
            rec->buffers, (size_t)ncap * sizeof(*nb));
        struct trace_buf_key *nk = (struct trace_buf_key *)realloc(
            rec->buf_keys, (size_t)ncap * sizeof(*nk));
        if (!nb || !nk) {
            if (nb) {
                rec->buffers = nb;
            }
            if (nk) {
                rec->buf_keys = nk;
            }
            return UINT32_MAX;
        }
        rec->buffers = nb;
        rec->buf_keys = nk;
        rec->buffer_cap = ncap;
    }

    uint64_t off = 0ULL;
    if (rec->metadata_only) {
        snap_bytes = 0u;
    } else if (snap_bytes > 0u) {
        off = append_payload(rec, data, snap_bytes, 16u);
        if (off == UINT64_MAX) {
            return UINT32_MAX;
        }
    }
    uint32_t idx = rec->buffer_count++;
    rec->buffers[idx].orig_size = orig_size;
    rec->buffers[idx].snap_bytes = snap_bytes;
    rec->buffers[idx].payload_off = off;
    rec->buf_keys[idx].ptr = key_ptr;
    rec->buf_keys[idx].off = key_off;
    rec->buf_keys[idx].snap_bytes = snap_bytes;
    return idx;
}

uint32_t m2a_cb_recorder_add_texture(struct m2a_cb_recorder *rec,
                                     const void *key_ptr,
                                     const struct m2a_trace_texture_desc *desc,
                                     const void *pixel_data) {
    if (!rec || !desc) {
        return UINT32_MAX;
    }
    if (key_ptr) {
        for (uint32_t i = 0u; i < rec->texture_count; i++) {
            if (rec->tex_keys[i] == key_ptr) {
                return i;
            }
        }
    }
    if (rec->texture_count == rec->texture_cap) {
        uint32_t ncap = rec->texture_cap ? rec->texture_cap * 2u : 16u;
        struct m2a_trace_texture_desc *nt = (struct m2a_trace_texture_desc *)realloc(
            rec->textures, (size_t)ncap * sizeof(*nt));
        const void **nk = (const void **)realloc(rec->tex_keys, (size_t)ncap * sizeof(*nk));
        if (!nt || !nk) {
            if (nt) {
                rec->textures = nt;
            }
            if (nk) {
                rec->tex_keys = nk;
            }
            return UINT32_MAX;
        }
        rec->textures = nt;
        rec->tex_keys = nk;
        rec->texture_cap = ncap;
    }

    struct m2a_trace_texture_desc d = *desc;
    d.payload_off = 0ULL;
    if (!rec->metadata_only && d.payload_bytes > 0u && pixel_data) {
        uint32_t cap_bytes = d.payload_bytes;
        if (cap_bytes > M2A_CB_TRACE_MAX_BUF_SNAP) {
            cap_bytes = M2A_CB_TRACE_MAX_BUF_SNAP;
        }
        uint64_t off = append_payload(rec, pixel_data, cap_bytes, 16u);
        if (off == UINT64_MAX) {
            return UINT32_MAX;
        }
        d.payload_bytes = cap_bytes;
        d.payload_off = off;
    } else {
        d.payload_bytes = 0u;
    }

    uint32_t idx = rec->texture_count++;
    rec->textures[idx] = d;
    rec->tex_keys[idx] = key_ptr;
    return idx;
}

uint32_t m2a_cb_recorder_add_sampler(struct m2a_cb_recorder *rec,
                                     const struct a7xx_sampler_desc *samp) {
    if (!rec || !samp) {
        return UINT32_MAX;
    }
    struct m2a_trace_sampler_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.mag_filter = (uint8_t)samp->mag_filter;
    sd.min_filter = (uint8_t)samp->min_filter;
    sd.mip_filter = (uint8_t)samp->mip_filter;
    sd.wrap_s = (uint8_t)samp->wrap_s;
    sd.wrap_t = (uint8_t)samp->wrap_t;
    sd.wrap_r = (uint8_t)samp->wrap_r;
    sd.compare_enable = samp->compare_enable ? 1u : 0u;
    sd.compare_func = (uint8_t)samp->compare_op;
    sd.unnormalized_coords = samp->unnormalized_coords ? 1u : 0u;
    sd.max_aniso = samp->max_aniso;
    sd.min_lod = samp->min_lod;
    sd.max_lod = samp->max_lod;
    sd.mip_lod_bias = samp->mip_lod_bias;
    sd.border_color_idx = samp->border_color_idx;

    for (uint32_t i = 0u; i < rec->sampler_count; i++) {
        if (memcmp(&rec->samplers[i], &sd, sizeof(sd)) == 0) {
            return i;
        }
    }
    if (rec->sampler_count == rec->sampler_cap &&
        !grow_array((void **)&rec->samplers, &rec->sampler_cap,
                    (uint32_t)sizeof(*rec->samplers), 8u)) {
        return UINT32_MAX;
    }
    uint32_t idx = rec->sampler_count++;
    rec->samplers[idx] = sd;
    return idx;
}

static void fill_rp_gmem_fields(struct m2a_trace_rp *rp,
                                const struct a7xx_gmem_config *gmem_cfg,
                                bool use_gmem) {
    rp->use_gmem = use_gmem ? 1u : 0u;
    if (use_gmem && gmem_cfg) {
        rp->bin_w = gmem_cfg->bin_w;
        rp->bin_h = gmem_cfg->bin_h;
        rp->nbins_x = gmem_cfg->nbins_x;
        rp->nbins_y = gmem_cfg->nbins_y;
        rp->gmem_used_bytes = gmem_cfg->gmem_used_bytes;
        rp->ccu_color_offset = gmem_cfg->ccu_color_offset;
        rp->vpc_attr_base = gmem_cfg->vpc_attr_base;
        rp->hw_binning = gmem_cfg->hw_binning ? 1u : 0u;
    }
}

uint32_t m2a_cb_recorder_begin_rp(struct m2a_cb_recorder *rec,
                                  const struct m2a_render_pass *pass,
                                  const uint32_t color_mip_levels[M2A_CB_TRACE_MAX_MRTS],
                                  const uint8_t color_ubwc[M2A_CB_TRACE_MAX_MRTS],
                                  bool ds_ubwc,
                                  const struct a7xx_gmem_config *gmem_cfg,
                                  bool use_gmem) {
    if (!rec || !pass) {
        return UINT32_MAX;
    }
    if (rec->rp_count == rec->rp_cap &&
        !grow_array((void **)&rec->rps, &rec->rp_cap,
                    (uint32_t)sizeof(*rec->rps), 4u)) {
        return UINT32_MAX;
    }

    uint32_t rp_idx = rec->rp_count++;
    struct m2a_trace_rp *rp = &rec->rps[rp_idx];
    memset(rp, 0, sizeof(*rp));
    rp->width = pass->width;
    rp->height = pass->height;
    rp->mode_pref = (uint32_t)pass->mode_pref;
    rp->fb_fetch = pass->uses_fb_fetch ? 1u : 0u;

    uint32_t max_samples = 1u;
    uint32_t cc = pass->color_count;
    if (cc > M2A_CB_TRACE_MAX_MRTS) {
        cc = M2A_CB_TRACE_MAX_MRTS;
    }
    rp->color_count = cc;
    for (uint32_t i = 0u; i < cc; i++) {
        const struct a7xx_color_attachment *ca = &pass->colors[i];
        struct m2a_trace_color_attach *dst = &rp->colors[i];
        dst->format = (uint32_t)ca->format;
        dst->load_action = (uint32_t)ca->load_op;
        dst->store_action = (uint32_t)ca->store_op;
        memcpy(dst->clear_color, ca->clear_color, sizeof(dst->clear_color));
        if (color_ubwc) {
            dst->ubwc = color_ubwc[i];
        } else if (ca->layout) {
            dst->ubwc = ca->layout->ubwc_enabled ? 1u : 0u;
        }
        dst->memoryless = ca->memoryless ? 1u : 0u;
        dst->has_resolve = (ca->resolve_bo != NULL) ? 1u : 0u;
        if (color_mip_levels && color_mip_levels[i] > 0u) {
            dst->mip_levels = color_mip_levels[i];
        } else if (ca->layout && ca->layout->mip_levels > 0u) {
            dst->mip_levels = ca->layout->mip_levels;
        } else {
            dst->mip_levels = 1u;
        }
        dst->mip_level = ca->mip_level;
        dst->array_layer = ca->array_layer;
        dst->samples = ca->samples ? ca->samples : 1u;
        if (dst->samples > max_samples) {
            max_samples = dst->samples;
        }
        dst->resolve_format = (uint32_t)ca->resolve_format;
        dst->resolve_mip_level = ca->resolve_mip_level;
        dst->resolve_array_layer = ca->resolve_array_layer;
    }

    if (pass->has_ds) {
        rp->has_ds = 1u;
        rp->ds_ubwc = ds_ubwc ? 1u : ((pass->ds.layout && pass->ds.layout->ubwc_enabled) ? 1u : 0u);
        rp->ds_memoryless = pass->ds.memoryless ? 1u : 0u;
        rp->ds_format = (uint32_t)pass->ds.format;
        rp->depth_load = (uint32_t)pass->ds.depth_load_op;
        rp->depth_store = (uint32_t)pass->ds.store_op;
        rp->stencil_load = (uint32_t)pass->ds.stencil_load_op;
        rp->stencil_store = (uint32_t)pass->ds.store_op;
        rp->clear_depth = pass->ds.clear_depth;
        rp->clear_stencil = (uint32_t)pass->ds.clear_stencil;
        rp->ds_samples = pass->ds.samples ? pass->ds.samples : 1u;
        if (rp->ds_samples > max_samples) {
            max_samples = rp->ds_samples;
        }
    }

    rp->sample_count = max_samples;
    rp->op_start = rec->op_count;
    rp->op_count = 0u;
    fill_rp_gmem_fields(rp, gmem_cfg, use_gmem);
    return rp_idx;
}

void m2a_cb_recorder_end_rp(struct m2a_cb_recorder *rec,
                            uint32_t rp_idx,
                            const struct a7xx_gmem_config *gmem_cfg,
                            bool use_gmem,
                            bool uses_fb_fetch) {
    if (!rec || rp_idx >= rec->rp_count) {
        return;
    }
    struct m2a_trace_rp *rp = &rec->rps[rp_idx];
    fill_rp_gmem_fields(rp, gmem_cfg, use_gmem);
    if (uses_fb_fetch) {
        rp->fb_fetch = 1u;
    }
}

uint32_t m2a_cb_recorder_begin_draw(struct m2a_cb_recorder *rec,
                                    uint32_t rp_idx,
                                    const struct m2a_trace_draw_rec *draw) {
    if (!rec || !draw || rp_idx >= rec->rp_count) {
        return UINT32_MAX;
    }
    if (rec->op_count == rec->op_cap &&
        !grow_array((void **)&rec->ops, &rec->op_cap,
                    (uint32_t)sizeof(*rec->ops), 16u)) {
        return UINT32_MAX;
    }

    uint32_t op_idx = rec->op_count++;
    struct m2a_trace_op *op = &rec->ops[op_idx];
    memset(op, 0, sizeof(*op));
    op->rp_idx = rp_idx;
    op->op_kind = M2A_TRACE_OP_DRAW;
    op->vs_idx = draw->vs_idx;
    op->fs_idx = draw->fs_idx;
    op->cs_idx = UINT32_MAX;
    op->prim_type = draw->prim_type;
    op->pipeline_samples = draw->pipeline_samples ? draw->pipeline_samples : 1u;
    op->mrt_count = draw->mrt_count > M2A_CB_TRACE_MAX_MRTS ? M2A_CB_TRACE_MAX_MRTS : draw->mrt_count;
    for (uint32_t i = 0u; i < op->mrt_count; i++) {
        op->mrt_formats[i] = draw->mrt_formats[i];
    }

    if (draw->blend) {
        const struct a7xx_blend_desc *b = draw->blend;
        op->blend_mrt_count = b->mrt_count > M2A_CB_TRACE_MAX_MRTS ? M2A_CB_TRACE_MAX_MRTS : b->mrt_count;
        op->blend_sample_mask = b->sample_mask ? b->sample_mask : 0xffffu;
        memcpy(op->blend_constants, b->blend_constants, sizeof(op->blend_constants));
        op->alpha_to_coverage = b->alpha_to_coverage ? 1u : 0u;
        op->alpha_to_one = b->alpha_to_one ? 1u : 0u;
        for (uint32_t i = 0u; i < op->blend_mrt_count; i++) {
            op->blend_attachments[i].blend_enable = b->attachments[i].blend_enable ? 1u : 0u;
            op->blend_attachments[i].src_color = (uint8_t)b->attachments[i].src_color;
            op->blend_attachments[i].dst_color = (uint8_t)b->attachments[i].dst_color;
            op->blend_attachments[i].color_op = (uint8_t)b->attachments[i].color_op;
            op->blend_attachments[i].src_alpha = (uint8_t)b->attachments[i].src_alpha;
            op->blend_attachments[i].dst_alpha = (uint8_t)b->attachments[i].dst_alpha;
            op->blend_attachments[i].alpha_op = (uint8_t)b->attachments[i].alpha_op;
            op->blend_attachments[i].write_mask = b->attachments[i].write_mask;
        }
    } else {
        op->blend_mrt_count = 1u;
        op->blend_sample_mask = 0xffffu;
        op->blend_attachments[0].write_mask = 0xfu;
    }

    if (draw->ds) {
        const struct a7xx_depth_stencil_desc *d = draw->ds;
        op->ds_has_depth = d->has_depth ? 1u : 0u;
        op->ds_has_stencil = d->has_stencil ? 1u : 0u;
        op->ds_depth_test = d->depth_test_enable ? 1u : 0u;
        op->ds_depth_write = d->depth_write_enable ? 1u : 0u;
        op->ds_depth_compare_op = (uint8_t)d->depth_compare_op;
        op->ds_depth_clamp = d->depth_clamp_enable ? 1u : 0u;
        op->ds_depth_bounds = d->depth_bounds_enable ? 1u : 0u;
        op->ds_stencil_test = d->stencil_test_enable ? 1u : 0u;
        op->ds_late_z = d->late_z ? 1u : 0u;
        op->ds_bounds_min = d->depth_bounds_min;
        op->ds_bounds_max = d->depth_bounds_max;

        op->ds_front.compare_op = (uint8_t)d->front.compare_op;
        op->ds_front.fail_op = (uint8_t)d->front.fail_op;
        op->ds_front.pass_op = (uint8_t)d->front.pass_op;
        op->ds_front.depth_fail_op = (uint8_t)d->front.depth_fail_op;
        op->ds_front.compare_mask = d->front.compare_mask;
        op->ds_front.write_mask = d->front.write_mask;
        op->ds_front.reference = d->front.reference;

        op->ds_back.compare_op = (uint8_t)d->back.compare_op;
        op->ds_back.fail_op = (uint8_t)d->back.fail_op;
        op->ds_back.pass_op = (uint8_t)d->back.pass_op;
        op->ds_back.depth_fail_op = (uint8_t)d->back.depth_fail_op;
        op->ds_back.compare_mask = d->back.compare_mask;
        op->ds_back.write_mask = d->back.write_mask;
        op->ds_back.reference = d->back.reference;
    } else {
        op->ds_depth_compare_op = (uint8_t)A7XX_CMP_ALWAYS;
    }
    op->stencil_ref_front = draw->stencil_ref_front;
    op->stencil_ref_back = draw->stencil_ref_back;

    if (draw->rast) {
        const struct a7xx_rasterizer_desc *r = draw->rast;
        op->rast_cull_mode = (uint8_t)r->cull_mode;
        op->rast_front_cw = r->front_cw ? 1u : 0u;
        op->rast_depth_clip = r->depth_clip_enable ? 1u : 0u;
        op->rast_depth_clamp = r->depth_clamp_enable ? 1u : 0u;
        op->rast_depth_bias_enable = r->depth_bias_enable ? 1u : 0u;
        op->rast_discard = r->raster_discard ? 1u : 0u;
        op->rast_polygon_mode = (uint8_t)r->polygon_mode;
        op->rast_line_width = r->line_width;
    } else {
        op->rast_depth_clip = 1u;
        op->rast_line_width = 1.0f;
    }
    op->rast_depth_bias = draw->depth_bias;
    op->rast_depth_bias_slope = draw->depth_bias_slope;
    op->rast_depth_bias_clamp = draw->depth_bias_clamp;

    if (draw->vi) {
        const struct a7xx_vertex_input_desc *vi = draw->vi;
        op->vi_binding_count = vi->binding_count > M2A_CB_TRACE_MAX_ATTRS ? M2A_CB_TRACE_MAX_ATTRS : vi->binding_count;
        op->vi_attrib_count = vi->attrib_count > M2A_CB_TRACE_MAX_ATTRS ? M2A_CB_TRACE_MAX_ATTRS : vi->attrib_count;
        for (uint32_t i = 0u; i < op->vi_binding_count; i++) {
            op->vi_bindings[i].stride = vi->bindings[i].stride;
            op->vi_bindings[i].step_rate = vi->bindings[i].step_rate;
            op->vi_bindings[i].instanced = vi->bindings[i].instanced ? 1u : 0u;
        }
        for (uint32_t i = 0u; i < op->vi_attrib_count; i++) {
            op->vi_attribs[i].location = vi->attribs[i].location;
            op->vi_attribs[i].binding = vi->attribs[i].binding;
            op->vi_attribs[i].format = (uint32_t)vi->attribs[i].format;
            op->vi_attribs[i].offset = vi->attribs[i].offset;
        }
    }

    op->is_indexed = draw->is_indexed ? 1u : 0u;
    op->index_type = draw->index_type;
    op->index_count = draw->index_count;
    op->instance_count = draw->instance_count;
    op->vertex_count = draw->vertex_count;
    op->vertex_start = draw->vertex_start;
    op->index_offset = draw->index_offset;
    op->base_vertex = draw->base_vertex;
    op->base_instance = draw->base_instance;
    op->index_buf_idx = draw->index_buf_idx;

    if (draw->vp) {
        const struct a7xx_viewport_scissor_desc *vp = draw->vp;
        op->viewport_count = vp->viewport_count > M2A_CB_TRACE_MAX_VIEWPORTS
                                 ? M2A_CB_TRACE_MAX_VIEWPORTS
                                 : vp->viewport_count;
        op->negative_one_to_one_z = vp->negative_one_to_one_z ? 1u : 0u;
        for (uint32_t i = 0u; i < op->viewport_count; i++) {
            op->viewports[i].x = vp->viewports[i].x;
            op->viewports[i].y = vp->viewports[i].y;
            op->viewports[i].width = vp->viewports[i].width;
            op->viewports[i].height = vp->viewports[i].height;
            op->viewports[i].min_depth = vp->viewports[i].min_depth;
            op->viewports[i].max_depth = vp->viewports[i].max_depth;

            op->scissors[i].x = vp->scissors[i].x;
            op->scissors[i].y = vp->scissors[i].y;
            op->scissors[i].width = vp->scissors[i].width;
            op->scissors[i].height = vp->scissors[i].height;
        }
    }

    op->buf_bind_start = rec->buf_bind_count;
    op->tex_bind_start = rec->tex_bind_count;
    op->samp_bind_start = rec->samp_bind_count;

    rec->rps[rp_idx].op_count++;
    return op_idx;
}

void m2a_cb_recorder_draw_bind_buf(struct m2a_cb_recorder *rec,
                                   uint32_t op_idx,
                                   uint32_t stage,
                                   uint32_t slot,
                                   uint32_t size,
                                   uint32_t stride,
                                   uint32_t offset,
                                   uint32_t inline_data_idx) {
    if (!rec || op_idx >= rec->op_count) {
        return;
    }
    if (rec->buf_bind_count == rec->buf_bind_cap &&
        !grow_array((void **)&rec->buf_binds, &rec->buf_bind_cap,
                    (uint32_t)sizeof(*rec->buf_binds), 32u)) {
        return;
    }
    uint32_t idx = rec->buf_bind_count++;
    rec->buf_binds[idx].stage = stage;
    rec->buf_binds[idx].slot = slot;
    rec->buf_binds[idx].size = size;
    rec->buf_binds[idx].stride = stride;
    rec->buf_binds[idx].offset = offset;
    rec->buf_binds[idx].inline_data_idx = inline_data_idx;
    rec->ops[op_idx].buf_bind_count++;
}

void m2a_cb_recorder_draw_bind_tex(struct m2a_cb_recorder *rec,
                                   uint32_t op_idx,
                                   uint32_t stage,
                                   uint32_t slot,
                                   uint32_t tex_idx) {
    if (!rec || op_idx >= rec->op_count) {
        return;
    }
    if (rec->tex_bind_count == rec->tex_bind_cap &&
        !grow_array((void **)&rec->tex_binds, &rec->tex_bind_cap,
                    (uint32_t)sizeof(*rec->tex_binds), 16u)) {
        return;
    }
    uint32_t idx = rec->tex_bind_count++;
    rec->tex_binds[idx].stage = stage;
    rec->tex_binds[idx].slot = slot;
    rec->tex_binds[idx].tex_idx = tex_idx;
    rec->ops[op_idx].tex_bind_count++;
}

void m2a_cb_recorder_draw_bind_samp(struct m2a_cb_recorder *rec,
                                    uint32_t op_idx,
                                    uint32_t stage,
                                    uint32_t slot,
                                    uint32_t samp_idx) {
    if (!rec || op_idx >= rec->op_count) {
        return;
    }
    if (rec->samp_bind_count == rec->samp_bind_cap &&
        !grow_array((void **)&rec->samp_binds, &rec->samp_bind_cap,
                    (uint32_t)sizeof(*rec->samp_binds), 16u)) {
        return;
    }
    uint32_t idx = rec->samp_bind_count++;
    rec->samp_binds[idx].stage = stage;
    rec->samp_binds[idx].slot = slot;
    rec->samp_binds[idx].samp_idx = samp_idx;
    rec->ops[op_idx].samp_bind_count++;
}

static m2a_status_t write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0u;
    while (done < len) {
        ssize_t w = write(fd, p + done, len - done);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return M2A_ERR_IO;
        }
        done += (size_t)w;
    }
    return M2A_OK;
}

static bool write_pad(int fd, size_t bytes) {
    if (bytes == 0u) {
        return true;
    }
    static const uint8_t zeros[128] = {0};
    while (bytes > 0u) {
        size_t chunk = bytes > sizeof(zeros) ? sizeof(zeros) : bytes;
        if (write_all(fd, zeros, chunk) != M2A_OK) {
            return false;
        }
        bytes -= chunk;
    }
    return true;
}

m2a_status_t m2a_cb_recorder_write_to_path(struct m2a_cb_recorder *rec, const char *path) {
    if (!rec || !path || !path[0]) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_trace_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = M2A_CB_TRACE_MAGIC;
    hdr.version = M2A_CB_TRACE_VERSION;
    hdr.cb_seq = rec->cb_seq;
    memcpy(hdr.proc_name, rec->proc_name, sizeof(hdr.proc_name));
    hdr.shader_count = rec->shader_count;
    hdr.rp_count = rec->rp_count;
    hdr.op_count = rec->op_count;
    hdr.buf_bind_count = rec->buf_bind_count;
    hdr.tex_bind_count = rec->tex_bind_count;
    hdr.samp_bind_count = rec->samp_bind_count;
    hdr.buffer_count = rec->buffer_count;
    hdr.texture_count = rec->texture_count;
    hdr.sampler_count = rec->sampler_count;

    struct {
        uint64_t *off_out;
        const void *data;
        uint64_t bytes;
        uint64_t pad_before;
    } secs[9] = {
        { &hdr.shaders_offset,    rec->shaders,    (uint64_t)rec->shader_count * sizeof(*rec->shaders), 0u },
        { &hdr.rps_offset,        rec->rps,        (uint64_t)rec->rp_count * sizeof(*rec->rps), 0u },
        { &hdr.ops_offset,        rec->ops,        (uint64_t)rec->op_count * sizeof(*rec->ops), 0u },
        { &hdr.buf_binds_offset,  rec->buf_binds,  (uint64_t)rec->buf_bind_count * sizeof(*rec->buf_binds), 0u },
        { &hdr.tex_binds_offset,  rec->tex_binds,  (uint64_t)rec->tex_bind_count * sizeof(*rec->tex_binds), 0u },
        { &hdr.samp_binds_offset, rec->samp_binds, (uint64_t)rec->samp_bind_count * sizeof(*rec->samp_binds), 0u },
        { &hdr.buffers_offset,    rec->buffers,    (uint64_t)rec->buffer_count * sizeof(*rec->buffers), 0u },
        { &hdr.textures_offset,   rec->textures,   (uint64_t)rec->texture_count * sizeof(*rec->textures), 0u },
        { &hdr.samplers_offset,   rec->samplers,   (uint64_t)rec->sampler_count * sizeof(*rec->samplers), 0u },
    };

    uint64_t cur = sizeof(hdr);
    for (size_t i = 0u; i < 9u; i++) {
        uint64_t aligned = (cur + 7ULL) & ~7ULL;
        secs[i].pad_before = aligned - cur;
        cur = aligned;
        *secs[i].off_out = cur;
        cur += secs[i].bytes;
    }

    uint64_t payload_off = (cur + 127ULL) & ~127ULL;
    uint64_t pad_bytes = payload_off - cur;
    hdr.payload_offset = payload_off;
    hdr.payload_bytes = rec->payload_size;
    hdr.total_bytes = payload_off + rec->payload_size;

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        if (errno == EACCES || errno == EPERM || errno == EROFS) {
            atomic_store_explicit(&g_m2a_trace_state, 1, memory_order_release);
        }
        return M2A_ERR_IO;
    }

    m2a_status_t st = M2A_OK;
    if (write_all(fd, &hdr, sizeof(hdr)) != M2A_OK) st = M2A_ERR_IO;
    for (size_t i = 0u; i < 9u && st == M2A_OK; i++) {
        if (secs[i].pad_before > 0u && !write_pad(fd, (size_t)secs[i].pad_before)) {
            st = M2A_ERR_IO;
            break;
        }
        if (secs[i].bytes > 0u && write_all(fd, secs[i].data, (size_t)secs[i].bytes) != M2A_OK) {
            st = M2A_ERR_IO;
            break;
        }
    }
    if (st == M2A_OK && !write_pad(fd, (size_t)pad_bytes)) st = M2A_ERR_IO;
    if (st == M2A_OK && rec->payload_size > 0u &&
        write_all(fd, rec->payload, (size_t)rec->payload_size) != M2A_OK) st = M2A_ERR_IO;

    if (st != M2A_OK && (errno == EACCES || errno == EPERM || errno == EROFS)) {
        atomic_store_explicit(&g_m2a_trace_state, 1, memory_order_release);
    }
    close(fd);
    return st;
}

m2a_status_t m2a_cb_recorder_write_and_destroy(struct m2a_cb_recorder *rec) {
    if (!rec) {
        return M2A_OK;
    }
    if (!m2a_trace_is_enabled()) {
        m2a_cb_recorder_destroy(rec);
        return M2A_OK;
    }

    char dir_copy[1024];
    pthread_mutex_lock(&g_trace_cfg_lock);
    snprintf(dir_copy, sizeof(dir_copy), "%s", g_trace_dir);
    pthread_mutex_unlock(&g_trace_cfg_lock);

    if (!dir_copy[0]) {
        m2a_cb_recorder_destroy(rec);
        return M2A_OK;
    }

    char path[1152];
    snprintf(path, sizeof(path), "%s/%s_cb%u.m2at",
             dir_copy, rec->proc_name[0] ? rec->proc_name : "m2a", rec->cb_seq);
    m2a_status_t st = m2a_cb_recorder_write_to_path(rec, path);
    m2a_cb_recorder_destroy(rec);
    return st;
}

struct meta_buf {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    bool     oom;
};

static void meta_append(struct meta_buf *mb, const void *src, size_t n) {
    if (mb->oom || n == 0u) {
        return;
    }
    if (mb->len + n > mb->cap) {
        size_t ncap = mb->cap ? mb->cap * 2u : 1024u;
        while (ncap < mb->len + n) {
            ncap *= 2u;
        }
        uint8_t *np = (uint8_t *)realloc(mb->data, ncap);
        if (!np) {
            mb->oom = true;
            return;
        }
        mb->data = np;
        mb->cap = ncap;
    }
    memcpy(mb->data + mb->len, src, n);
    mb->len += n;
}

static void meta_u8(struct meta_buf *mb, uint8_t v) { meta_append(mb, &v, 1u); }
static void meta_u16(struct meta_buf *mb, uint16_t v) { meta_append(mb, &v, 2u); }
static void meta_u32(struct meta_buf *mb, uint32_t v) { meta_append(mb, &v, 4u); }
static void meta_i32(struct meta_buf *mb, int32_t v) { meta_append(mb, &v, 4u); }
static void meta_f32(struct meta_buf *mb, float v) { meta_append(mb, &v, 4u); }

static uint16_t clamp_u16(uint32_t v) {
    return (v == UINT32_MAX) ? 0xffffu : ((v > 0xfffeu) ? 0xfffeu : (uint16_t)v);
}

static uint8_t clamp_u8(uint32_t v) {
    return (v > 0xffu) ? 0xffu : (uint8_t)v;
}

m2a_status_t m2a_cb_recorder_serialize_meta(const struct m2a_cb_recorder *rec,
                                            uint8_t **out_buf,
                                            size_t *out_len) {
    if (!rec || !out_buf || !out_len) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    *out_len = 0u;

    struct meta_buf mb;
    memset(&mb, 0, sizeof(mb));

    size_t proc_len = strnlen(rec->proc_name, M2A_CB_TRACE_PROC_LEN);
    if (proc_len > 31u) {
        proc_len = 31u;
    }

    meta_u32(&mb, M2A_CB_TRACE_META_MAGIC);
    meta_u16(&mb, M2A_CB_TRACE_VERSION);
    meta_u16(&mb, 0u);
    meta_u32(&mb, rec->cb_seq);
    meta_u16(&mb, clamp_u16(rec->shader_count));
    meta_u16(&mb, clamp_u16(rec->rp_count));
    meta_u16(&mb, clamp_u16(rec->op_count));
    meta_u16(&mb, clamp_u16(rec->texture_count));
    meta_u16(&mb, clamp_u16(rec->sampler_count));
    meta_u16(&mb, 0u);
    meta_u8(&mb, (uint8_t)proc_len);
    meta_append(&mb, rec->proc_name, proc_len);

    for (uint32_t i = 0u; i < rec->shader_count; i++) {
        const struct m2a_trace_shader *sh = &rec->shaders[i];
        size_t nlen = strnlen(sh->name, M2A_CB_TRACE_NAME_LEN);
        size_t plen = strnlen(sh->metallib_path, M2A_CB_TRACE_PATH_LEN);
        if (nlen > 255u) nlen = 255u;
        if (plen > 255u) plen = 255u;

        meta_u8(&mb, clamp_u8(sh->stage));
        meta_u8(&mb, clamp_u8(sh->full_regs));
        meta_u8(&mb, clamp_u8(sh->half_regs));
        meta_u8(&mb, (sh->flags & M2A_TSF_USES_FBFETCH) ? 1u : 0u);
        meta_u16(&mb, (uint16_t)(sh->flags & 0xffffu));
        meta_u16(&mb, clamp_u16(sh->constlen));
        meta_u16(&mb, clamp_u16(sh->instrlen));
        meta_u16(&mb, clamp_u16(sh->branchstack));
        meta_u8(&mb, clamp_u8(sh->num_ubos));
        meta_u8(&mb, clamp_u8(sh->num_ssbos));
        meta_u8(&mb, clamp_u8(sh->num_textures));
        meta_u8(&mb, clamp_u8(sh->num_samplers));
        meta_u8(&mb, (uint8_t)nlen);
        meta_u8(&mb, (uint8_t)plen);
        meta_append(&mb, sh->name, nlen);
        meta_append(&mb, sh->metallib_path, plen);
    }

    for (uint32_t i = 0u; i < rec->texture_count; i++) {
        const struct m2a_trace_texture_desc *t = &rec->textures[i];
        meta_u32(&mb, t->width);
        meta_u32(&mb, t->height);
        meta_u32(&mb, t->usage);
        meta_u32(&mb, t->pitch);
        meta_u16(&mb, clamp_u16(t->depth));
        meta_u16(&mb, clamp_u16(t->format));
        meta_u8(&mb, clamp_u8(t->mip_levels));
        meta_u8(&mb, t->ubwc);
        meta_u8(&mb, clamp_u8(t->sample_count));
        meta_u8(&mb, clamp_u8(t->tex_type));
    }

    for (uint32_t i = 0u; i < rec->sampler_count; i++) {
        const struct m2a_trace_sampler_desc *s = &rec->samplers[i];
        meta_u8(&mb, s->mag_filter);
        meta_u8(&mb, s->min_filter);
        meta_u8(&mb, s->mip_filter);
        meta_u8(&mb, s->wrap_s);
        meta_u8(&mb, s->wrap_t);
        meta_u8(&mb, s->wrap_r);
        meta_u8(&mb, s->compare_enable);
        meta_u8(&mb, s->compare_func);
        meta_u8(&mb, s->unnormalized_coords);
        meta_u8(&mb, clamp_u8(s->max_aniso));
        meta_u8(&mb, 0u);
        meta_u8(&mb, 0u);
    }

    for (uint32_t i = 0u; i < rec->rp_count; i++) {
        const struct m2a_trace_rp *rp = &rec->rps[i];
        uint8_t cc = clamp_u8(rp->color_count);
        if (cc > M2A_CB_TRACE_MAX_MRTS) {
            cc = M2A_CB_TRACE_MAX_MRTS;
        }
        meta_u32(&mb, rp->width);
        meta_u32(&mb, rp->height);
        meta_u8(&mb, clamp_u8(rp->sample_count));
        meta_u8(&mb, clamp_u8(rp->use_gmem));
        meta_u8(&mb, clamp_u8(rp->mode_pref));
        meta_u8(&mb, cc);
        meta_u8(&mb, rp->has_ds);
        meta_u8(&mb, rp->ds_ubwc);
        meta_u8(&mb, rp->ds_memoryless);
        meta_u8(&mb, rp->fb_fetch);
        meta_u16(&mb, clamp_u16(rp->ds_format));
        meta_u16(&mb, clamp_u16(rp->bin_w));
        meta_u16(&mb, clamp_u16(rp->bin_h));
        meta_u16(&mb, clamp_u16(rp->nbins_x));
        meta_u16(&mb, clamp_u16(rp->nbins_y));
        meta_u16(&mb, clamp_u16(rp->op_start));
        meta_u16(&mb, clamp_u16(rp->op_count));
        meta_u8(&mb, clamp_u8(rp->depth_load));
        meta_u8(&mb, clamp_u8(rp->depth_store));
        meta_u8(&mb, clamp_u8(rp->stencil_load));
        meta_u8(&mb, clamp_u8(rp->stencil_store));
        meta_u8(&mb, clamp_u8(rp->ds_samples));
        meta_u8(&mb, clamp_u8(rp->hw_binning));
        meta_u8(&mb, clamp_u8(rp->clear_stencil));
        meta_u8(&mb, 0u);
        meta_f32(&mb, rp->clear_depth);

        for (uint8_t c = 0u; c < cc; c++) {
            const struct m2a_trace_color_attach *ca = &rp->colors[c];
            meta_u16(&mb, clamp_u16(ca->format));
            meta_u16(&mb, clamp_u16(ca->resolve_format));
            meta_u8(&mb, clamp_u8(ca->load_action));
            meta_u8(&mb, clamp_u8(ca->store_action));
            meta_u8(&mb, ca->ubwc);
            meta_u8(&mb, ca->memoryless);
            meta_u8(&mb, ca->has_resolve);
            meta_u8(&mb, clamp_u8(ca->mip_levels));
            meta_u8(&mb, clamp_u8(ca->mip_level));
            meta_u8(&mb, clamp_u8(ca->samples));
            for (uint32_t k = 0u; k < 4u; k++) {
                meta_f32(&mb, ca->clear_color[k]);
            }
        }
    }

    for (uint32_t i = 0u; i < rec->op_count; i++) {
        const struct m2a_trace_op *op = &rec->ops[i];
        uint8_t bmask = 0u;
        for (uint32_t m = 0u; m < M2A_CB_TRACE_MAX_MRTS; m++) {
            if (op->blend_attachments[m].blend_enable) {
                bmask |= (uint8_t)(1u << m);
            }
        }
        uint8_t bb_cnt = clamp_u8(op->buf_bind_count);
        uint8_t tb_cnt = clamp_u8(op->tex_bind_count);
        uint8_t sb_cnt = clamp_u8(op->samp_bind_count);

        meta_u16(&mb, clamp_u16(op->rp_idx));
        meta_u16(&mb, clamp_u16(op->vs_idx));
        meta_u16(&mb, clamp_u16(op->fs_idx));
        meta_u16(&mb, clamp_u16(op->cs_idx));
        meta_u8(&mb, clamp_u8(op->op_kind));
        meta_u8(&mb, clamp_u8(op->prim_type));
        meta_u8(&mb, clamp_u8(op->pipeline_samples));
        meta_u8(&mb, clamp_u8(op->mrt_count));
        meta_u8(&mb, clamp_u8(op->is_indexed));
        meta_u8(&mb, clamp_u8(op->index_type));
        meta_u8(&mb, op->rast_cull_mode);
        meta_u8(&mb, op->rast_front_cw);
        for (uint32_t m = 0u; m < M2A_CB_TRACE_MAX_MRTS; m++) {
            meta_u16(&mb, clamp_u16(op->mrt_formats[m]));
        }
        meta_u8(&mb, bmask);
        meta_u8(&mb, op->ds_depth_test);
        meta_u8(&mb, op->ds_depth_write);
        meta_u8(&mb, op->ds_depth_compare_op);
        meta_u8(&mb, op->ds_stencil_test);
        meta_u8(&mb, clamp_u8(op->vi_binding_count));
        meta_u8(&mb, clamp_u8(op->vi_attrib_count));
        meta_u8(&mb, bb_cnt);
        meta_u8(&mb, tb_cnt);
        meta_u8(&mb, sb_cnt);
        meta_u8(&mb, clamp_u8(op->viewport_count));
        meta_u8(&mb, 0u);
        meta_u32(&mb, op->index_count);
        meta_u32(&mb, op->instance_count);
        meta_u32(&mb, op->vertex_count);
        meta_u32(&mb, op->vertex_start);
        meta_u32(&mb, op->index_offset);
        meta_u32(&mb, op->base_instance);
        meta_u32(&mb, op->stencil_ref_front);
        meta_i32(&mb, op->base_vertex);
        meta_f32(&mb, op->viewports[0].x);
        meta_f32(&mb, op->viewports[0].y);
        meta_f32(&mb, op->viewports[0].width);
        meta_f32(&mb, op->viewports[0].height);
        meta_f32(&mb, op->viewports[0].min_depth);
        meta_f32(&mb, op->viewports[0].max_depth);
        meta_u16(&mb, clamp_u16(op->scissors[0].x));
        meta_u16(&mb, clamp_u16(op->scissors[0].y));
        meta_u16(&mb, clamp_u16(op->scissors[0].width));
        meta_u16(&mb, clamp_u16(op->scissors[0].height));

        for (uint32_t b = 0u; b < bb_cnt; b++) {
            const struct m2a_trace_buf_bind *bb = &rec->buf_binds[op->buf_bind_start + b];
            meta_u8(&mb, clamp_u8(bb->stage));
            meta_u8(&mb, clamp_u8(bb->slot));
            meta_u16(&mb, clamp_u16(bb->stride));
            meta_u32(&mb, bb->size);
            meta_u32(&mb, bb->offset);
        }
        for (uint32_t t = 0u; t < tb_cnt; t++) {
            const struct m2a_trace_tex_bind *tb = &rec->tex_binds[op->tex_bind_start + t];
            meta_u8(&mb, clamp_u8(tb->stage));
            meta_u8(&mb, clamp_u8(tb->slot));
            meta_u16(&mb, clamp_u16(tb->tex_idx));
        }
        for (uint32_t s = 0u; s < sb_cnt; s++) {
            const struct m2a_trace_samp_bind *sb = &rec->samp_binds[op->samp_bind_start + s];
            meta_u8(&mb, clamp_u8(sb->stage));
            meta_u8(&mb, clamp_u8(sb->slot));
            meta_u16(&mb, clamp_u16(sb->samp_idx));
        }
    }

    if (mb.oom) {
        free(mb.data);
        return M2A_ERR_NO_MEM;
    }
    *out_buf = mb.data;
    *out_len = mb.len;
    return M2A_OK;
}

static size_t b64_encode_chunk(const uint8_t *in, size_t len, char *out) {
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t j = 0u;
    for (size_t i = 0u; i < len; i += 3u) {
        uint32_t a = in[i];
        uint32_t b = (i + 1u < len) ? in[i + 1u] : 0u;
        uint32_t c = (i + 2u < len) ? in[i + 2u] : 0u;
        uint32_t v = (a << 16) | (b << 8) | c;
        out[j++] = k_b64[(v >> 18) & 0x3fu];
        out[j++] = k_b64[(v >> 12) & 0x3fu];
        out[j++] = (i + 1u < len) ? k_b64[(v >> 6) & 0x3fu] : '=';
        out[j++] = (i + 2u < len) ? k_b64[v & 0x3fu] : '=';
    }
    out[j] = '\0';
    return j;
}

m2a_status_t m2a_cb_recorder_flush_log(struct m2a_cb_recorder *rec,
                                       m2a_trace_log_fn log_fn,
                                       void *ctx) {
    if (!rec || !log_fn) {
        return M2A_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&g_trace_cfg_lock);
    uint32_t max_cbs = g_trace_max_cbs;
    pthread_mutex_unlock(&g_trace_cfg_lock);

    uint32_t fcnt = (uint32_t)atomic_fetch_add_explicit(&g_trace_flush_count, 1u, memory_order_relaxed);
    if (max_cbs > 0u && fcnt >= max_cbs) {
        atomic_store_explicit(&g_m2a_trace_state, 1, memory_order_release);
        return M2A_OK;
    }

    uint8_t *meta = NULL;
    size_t meta_len = 0u;
    m2a_status_t st = m2a_cb_recorder_serialize_meta(rec, &meta, &meta_len);
    if (st != M2A_OK || !meta) {
        return st;
    }

    uint32_t crc = m2a_trace_crc32(meta, meta_len);
    char short_proc[17];
    memset(short_proc, 0, sizeof(short_proc));
    snprintf(short_proc, sizeof(short_proc), "%s",
             rec->proc_name[0] ? rec->proc_name : "m2a");

    char line[128];
    snprintf(line, sizeof(line), "M2A_GPU_TRACE_BEGIN cb=%u p=%s n=%zu c=%08x",
             rec->cb_seq, short_proc, meta_len, crc);
    log_fn(ctx, line);

    /* 48 raw bytes -> 64 Base64 chars, keeping every chunk line <= 112 ASCII chars. */
    const size_t k_chunk_bytes = 48u;
    uint32_t idx = 0u;
    for (size_t off = 0u; off < meta_len; off += k_chunk_bytes) {
        size_t chunk = meta_len - off;
        if (chunk > k_chunk_bytes) {
            chunk = k_chunk_bytes;
        }
        char b64[72];
        b64_encode_chunk(meta + off, chunk, b64);
        snprintf(line, sizeof(line), "M2A_GPU_TRACE_CHUNK %u %u %s",
                 rec->cb_seq, idx, b64);
        log_fn(ctx, line);
#ifndef _WIN32
        if ((idx & 15u) == 15u) {
            struct timespec req = { .tv_sec = 0, .tv_nsec = 1500000L };
            (void)nanosleep(&req, NULL);
        }
#endif
        idx++;
    }

    snprintf(line, sizeof(line), "M2A_GPU_TRACE_END cb=%u", rec->cb_seq);
    log_fn(ctx, line);

    free(meta);
    return M2A_OK;
}

#endif /* M2A_ENABLE_CB_TRACE */

/* --------------------------------------------------------------------------
 * Trace Loader & Validator (always compiled)
 * -------------------------------------------------------------------------- */

static bool check_section(size_t file_sz, uint64_t off, uint32_t count, size_t elem_sz) {
    uint64_t bytes = 0u;
    uint64_t end = 0u;
    if (!m2a_checked_mul_u64((uint64_t)count, (uint64_t)elem_sz, &bytes)) {
        return false;
    }
    if (!m2a_checked_add_u64(off, bytes, &end)) {
        return false;
    }
    return end <= (uint64_t)file_sz;
}

m2a_status_t m2a_trace_load_file(const char *path, struct m2a_trace_loaded *out) {
    if (!path || !out) {
        return M2A_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return M2A_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(struct m2a_trace_hdr)) {
        close(fd);
        return M2A_ERR_BOUNDS;
    }
    size_t fsz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(fsz);
    if (!buf) {
        close(fd);
        return M2A_ERR_NO_MEM;
    }
    size_t done = 0u;
    while (done < fsz) {
        ssize_t r = read(fd, buf + done, fsz - done);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return M2A_ERR_IO;
        }
        if (r == 0) {
            break;
        }
        done += (size_t)r;
    }
    close(fd);
    if (done != fsz) {
        free(buf);
        return M2A_ERR_IO;
    }

    const struct m2a_trace_hdr *hdr = (const struct m2a_trace_hdr *)buf;
    if (hdr->magic != M2A_CB_TRACE_MAGIC || hdr->version != M2A_CB_TRACE_VERSION ||
        hdr->total_bytes > (uint64_t)fsz) {
        free(buf);
        return M2A_ERR_INVALID_ARG;
    }

    if (!check_section(fsz, hdr->shaders_offset, hdr->shader_count, sizeof(struct m2a_trace_shader)) ||
        !check_section(fsz, hdr->rps_offset, hdr->rp_count, sizeof(struct m2a_trace_rp)) ||
        !check_section(fsz, hdr->ops_offset, hdr->op_count, sizeof(struct m2a_trace_op)) ||
        !check_section(fsz, hdr->buf_binds_offset, hdr->buf_bind_count, sizeof(struct m2a_trace_buf_bind)) ||
        !check_section(fsz, hdr->tex_binds_offset, hdr->tex_bind_count, sizeof(struct m2a_trace_tex_bind)) ||
        !check_section(fsz, hdr->samp_binds_offset, hdr->samp_bind_count, sizeof(struct m2a_trace_samp_bind)) ||
        !check_section(fsz, hdr->buffers_offset, hdr->buffer_count, sizeof(struct m2a_trace_buffer_snap)) ||
        !check_section(fsz, hdr->textures_offset, hdr->texture_count, sizeof(struct m2a_trace_texture_desc)) ||
        !check_section(fsz, hdr->samplers_offset, hdr->sampler_count, sizeof(struct m2a_trace_sampler_desc)) ||
        (hdr->shader_count && (hdr->shaders_offset & 7ULL)) ||
        (hdr->rp_count && (hdr->rps_offset & 7ULL)) ||
        (hdr->op_count && (hdr->ops_offset & 7ULL)) ||
        (hdr->buf_bind_count && (hdr->buf_binds_offset & 7ULL)) ||
        (hdr->tex_bind_count && (hdr->tex_binds_offset & 7ULL)) ||
        (hdr->samp_bind_count && (hdr->samp_binds_offset & 7ULL)) ||
        (hdr->buffer_count && (hdr->buffers_offset & 7ULL)) ||
        (hdr->texture_count && (hdr->textures_offset & 7ULL)) ||
        (hdr->sampler_count && (hdr->samplers_offset & 7ULL))) {
        free(buf);
        return M2A_ERR_BOUNDS;
    }

    uint64_t pl_end = 0u;
    if (!m2a_checked_add_u64(hdr->payload_offset, hdr->payload_bytes, &pl_end) ||
        pl_end > (uint64_t)fsz) {
        free(buf);
        return M2A_ERR_BOUNDS;
    }

    out->file_buf = buf;
    out->file_size = fsz;
    out->hdr = hdr;
    out->shaders = hdr->shader_count ? (const struct m2a_trace_shader *)(buf + hdr->shaders_offset) : NULL;
    out->rps = hdr->rp_count ? (const struct m2a_trace_rp *)(buf + hdr->rps_offset) : NULL;
    out->ops = hdr->op_count ? (const struct m2a_trace_op *)(buf + hdr->ops_offset) : NULL;
    out->buf_binds = hdr->buf_bind_count ? (const struct m2a_trace_buf_bind *)(buf + hdr->buf_binds_offset) : NULL;
    out->tex_binds = hdr->tex_bind_count ? (const struct m2a_trace_tex_bind *)(buf + hdr->tex_binds_offset) : NULL;
    out->samp_binds = hdr->samp_bind_count ? (const struct m2a_trace_samp_bind *)(buf + hdr->samp_binds_offset) : NULL;
    out->buffers = hdr->buffer_count ? (const struct m2a_trace_buffer_snap *)(buf + hdr->buffers_offset) : NULL;
    out->textures = hdr->texture_count ? (const struct m2a_trace_texture_desc *)(buf + hdr->textures_offset) : NULL;
    out->samplers = hdr->sampler_count ? (const struct m2a_trace_sampler_desc *)(buf + hdr->samplers_offset) : NULL;
    out->payload = hdr->payload_bytes ? (buf + hdr->payload_offset) : NULL;

    for (uint32_t i = 0u; i < hdr->shader_count; i++) {
        const struct m2a_trace_shader *sh = &out->shaders[i];
        if (!check_section((size_t)hdr->payload_bytes, sh->code_payload_off, sh->code_bytes, 1u) ||
            !check_section((size_t)hdr->payload_bytes, sh->const_payload_off, sh->constant_data_bytes, 1u)) {
            m2a_trace_unload(out);
            return M2A_ERR_BOUNDS;
        }
    }
    for (uint32_t i = 0u; i < hdr->buffer_count; i++) {
        if (!check_section((size_t)hdr->payload_bytes, out->buffers[i].payload_off,
                           out->buffers[i].snap_bytes, 1u)) {
            m2a_trace_unload(out);
            return M2A_ERR_BOUNDS;
        }
    }
    for (uint32_t i = 0u; i < hdr->texture_count; i++) {
        if (!check_section((size_t)hdr->payload_bytes, out->textures[i].payload_off,
                           out->textures[i].payload_bytes, 1u)) {
            m2a_trace_unload(out);
            return M2A_ERR_BOUNDS;
        }
    }
    for (uint32_t i = 0u; i < hdr->rp_count; i++) {
        if ((uint64_t)out->rps[i].op_start + (uint64_t)out->rps[i].op_count > (uint64_t)hdr->op_count) {
            m2a_trace_unload(out);
            return M2A_ERR_BOUNDS;
        }
    }
    for (uint32_t i = 0u; i < hdr->op_count; i++) {
        const struct m2a_trace_op *op = &out->ops[i];
        if ((uint64_t)op->buf_bind_start + (uint64_t)op->buf_bind_count > (uint64_t)hdr->buf_bind_count ||
            (uint64_t)op->tex_bind_start + (uint64_t)op->tex_bind_count > (uint64_t)hdr->tex_bind_count ||
            (uint64_t)op->samp_bind_start + (uint64_t)op->samp_bind_count > (uint64_t)hdr->samp_bind_count) {
            m2a_trace_unload(out);
            return M2A_ERR_BOUNDS;
        }
    }
    return M2A_OK;
}

void m2a_trace_unload(struct m2a_trace_loaded *loaded) {
    if (!loaded) {
        return;
    }
    free(loaded->file_buf);
    memset(loaded, 0, sizeof(*loaded));
}

uint32_t m2a_trace_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0u; i < len; i++) {
        crc ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; b++) {
            uint32_t mask = (crc & 1u) ? 0xedb88320u : 0u;
            crc = (crc >> 1) ^ mask;
        }
    }
    return ~crc;
}
