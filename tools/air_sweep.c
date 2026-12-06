/*
 * Offline AIR -> NIR -> A7xx bindless lower -> ir3 corpus sweeper (pure C11).
 * Forks per metallib function for crash/timeout isolation while testing the
 * real m2a_compiler pipeline (gpu_id=750, chip_id=0x43051401).
 */

#include "m2a/m2a_compiler.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "air_module.h"
#include "compiler/nir/nir.h"
#include "nir_air.h"
#include "util/ralloc.h"

#include <time.h>

static uint32_t
rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t
rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd64le(const uint8_t *p)
{
    uint64_t v = 0u;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | (uint64_t)p[i];
    }
    return v;
}

static void *
map_file(const char *path, size_t *size)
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
    *size = (size_t)st.st_size;
    void *p = mmap(NULL, *size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}

static void
print_escaped(const char *s, FILE *fp)
{
    if (!s) {
        return;
    }
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\t' || c == '\n' || c == '\r') {
            fputc(' ', fp);
        } else if (c >= 0x20u && c < 0x7fu) {
            fputc((int)c, fp);
        }
    }
}

static const char *
stage_str(int stage)
{
    switch (stage) {
    case MESA_SHADER_VERTEX:   return "vertex";
    case MESA_SHADER_FRAGMENT: return "fragment";
    case MESA_SHADER_COMPUTE:  return "kernel";
    case MESA_SHADER_NONE:     return "visible";
    default:                   return "unknown";
    }
}

struct slice_ref {
    const uint8_t *data;
    size_t         size;
    const char    *kind;
};

static int
find_macho_metallib(const uint8_t *buf, size_t size, struct slice_ref *out, int max_out)
{
    if (size < 32u || rd32le(buf) != 0xfeedfacfu) {
        return 0;
    }
    uint32_t ncmds = rd32le(buf + 16);
    uint32_t sizeofcmds = rd32le(buf + 20);
    if (32u + (uint64_t)sizeofcmds > size) {
        return 0;
    }
    size_t off = 32u;
    int n = 0;
    for (uint32_t c = 0u; c < ncmds && off + 8u <= 32u + sizeofcmds && n < max_out; c++) {
        uint32_t cmd = rd32le(buf + off);
        uint32_t cmdsize = rd32le(buf + off + 4);
        if (cmdsize < 8u || off + cmdsize > 32u + sizeofcmds) {
            break;
        }
        if (cmd == 0x19u && cmdsize >= 72u) { /* LC_SEGMENT_64 */
            uint32_t nsects = rd32le(buf + off + 64);
            size_t soff = off + 72u;
            for (uint32_t s = 0u; s < nsects && soff + 80u <= off + cmdsize && n < max_out; s++) {
                if (strncmp((const char *)(buf + soff), "__metallib", 16) == 0 &&
                    strncmp((const char *)(buf + soff + 16), "__TEXT", 16) == 0) {
                    uint64_t sect_sz = rd64le(buf + soff + 40);
                    uint32_t sect_off = rd32le(buf + soff + 48);
                    if ((uint64_t)sect_off + sect_sz <= size && sect_sz >= 4u &&
                        memcmp(buf + sect_off, "MTLB", 4) == 0) {
                        out[n++] = (struct slice_ref){
                            buf + sect_off, (size_t)sect_sz, "macho_metallib"
                        };
                    }
                }
                soff += 80u;
            }
        }
        off += cmdsize;
    }
    return n;
}

static int
find_air_slices(const uint8_t *buf, size_t size, struct slice_ref *out, int max_out)
{
    if (max_out <= 0) {
        return 0;
    }
    if (size >= 4u && memcmp(buf, "MTLB", 4) == 0) {
        out[0] = (struct slice_ref){ buf, size, "thin_mtlb" };
        return 1;
    }
    if (size >= 32u && rd32le(buf) == 0xfeedfacfu) {
        return find_macho_metallib(buf, size, out, max_out);
    }
    if (size >= 8u && rd32be(buf) == 0xcafebabeu) {
        uint32_t nfat = rd32be(buf + 4);
        if (nfat > 64u || 8u + (size_t)nfat * 20u > size) {
            return 0;
        }
        int n = 0;
        for (uint32_t i = 0u; i < nfat && n < max_out; i++) {
            const uint8_t *e = buf + 8u + i * 20u;
            uint32_t off = rd32be(e + 8);
            uint32_t sz = rd32be(e + 12);
            if ((uint64_t)off + sz <= size && sz >= 4u) {
                if (memcmp(buf + off, "MTLB", 4) == 0) {
                    out[n++] = (struct slice_ref){ buf + off, sz, "fat_air64" };
                } else if (sz >= 32u && rd32le(buf + off) == 0xfeedfacfu) {
                    n += find_macho_metallib(buf + off, sz, out + n, max_out - n);
                }
            }
        }
        return n;
    }
    return 0;
}

static void
mark_stage(int status_fd, char ch)
{
    ssize_t r = write(status_fd, &ch, 1u);
    (void)r;
}

enum fc_val_kind {
    FC_KIND_INT = 0,
    FC_KIND_FLOAT,
    FC_KIND_HALF,
    FC_KIND_BOOL,
};

struct fc_meta {
    unsigned index;
    enum fc_val_kind kind;
    unsigned comps;
    unsigned bits;
};

static const struct air_named_md *
find_named_md(const struct air_module *m, const char *name)
{
    for (unsigned i = 0u; i < m->num_named_md; i++) {
        if (m->named_md[i].name && strcmp(m->named_md[i].name, name) == 0) {
            return &m->named_md[i];
        }
    }
    return NULL;
}

static void
classify_fc_type_str(const char *tstr, enum fc_val_kind *kind, unsigned *comps, unsigned *bits)
{
    *kind = FC_KIND_INT;
    *comps = 1u;
    *bits = 32u;
    if (!tstr) {
        return;
    }
    if (strstr(tstr, "bool")) {
        *kind = FC_KIND_BOOL;
        *bits = 8u;
    } else if (strstr(tstr, "half")) {
        *kind = FC_KIND_HALF;
        *bits = 16u;
    } else if (strstr(tstr, "float")) {
        *kind = FC_KIND_FLOAT;
        *bits = 32u;
    } else if (strstr(tstr, "short") || strstr(tstr, "ushort")) {
        *kind = FC_KIND_INT;
        *bits = 16u;
    } else if (strstr(tstr, "char") || strstr(tstr, "uchar")) {
        *kind = FC_KIND_INT;
        *bits = 8u;
    }
    size_t len = strlen(tstr);
    if (len > 0u) {
        char last = tstr[len - 1u];
        if (last >= '2' && last <= '4') {
            *comps = (unsigned)(last - '0');
        }
    }
}

static unsigned
collect_fc_metas(const struct air_module *m,
                 const struct air_constant_value *fc_base,
                 unsigned num_fc,
                 struct fc_meta *out_meta)
{
    const struct air_named_md *n = find_named_md(m, "air.function_constants");
    for (unsigned i = 0u; i < num_fc; i++) {
        out_meta[i].index = fc_base[i].index;
        out_meta[i].kind = FC_KIND_INT;
        out_meta[i].comps = 1u;
        out_meta[i].bits = 32u;
        if (!n) {
            continue;
        }
        for (unsigned j = 0u; j < n->num_ops; j++) {
            const struct air_md *node = n->ops[j];
            if (!node || node->kind != AIR_MD_NODE) {
                continue;
            }
            const char *type_str = NULL;
            for (unsigned k = 0u; k < node->num_ops; k++) {
                if (node->ops[k] && node->ops[k]->kind == AIR_MD_STRING) {
                    if (!type_str) {
                        type_str = node->ops[k]->str;
                    }
                    continue;
                }
                if (node->ops[k] && node->ops[k]->kind == AIR_MD_VALUE &&
                    node->ops[k]->value && node->ops[k]->value->kind == AIR_VALUE_CONSTANT) {
                    const struct air_constant *kc = (const struct air_constant *)node->ops[k]->value;
                    if (kc->ckind == AIR_CONST_INT && (unsigned)kc->u == fc_base[i].index) {
                        classify_fc_type_str(type_str, &out_meta[i].kind,
                                             &out_meta[i].comps, &out_meta[i].bits);
                        break;
                    }
                }
            }
        }
    }
    return num_fc;
}

static uint32_t
fc_xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static uint32_t
fnv1a_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; s && *s; s++) {
        h ^= (uint8_t)*s;
        h *= 16777619u;
    }
    return h;
}

static void
fill_fc_active_val(const struct fc_meta *meta, uint32_t seed_step, struct air_constant_value *out)
{
    static const uint32_t f32_vals[4] = { 0x3f800000u, 0x3f000000u, 0xbf000000u, 0x40000000u };
    static const uint16_t f16_vals[4] = { 0x3c00u, 0x3800u, 0xb800u, 0x4000u };
    out->bits = 0ULL;
    out->bits_hi = 0ULL;
    out->supplied = true;
    unsigned comps = meta->comps > 4u ? 4u : (meta->comps ? meta->comps : 1u);
    unsigned bits = meta->bits ? meta->bits : 32u;
    for (unsigned c = 0u; c < comps; c++) {
        uint64_t lane = 1ULL;
        if (meta->kind == FC_KIND_BOOL) {
            lane = 1ULL;
        } else if (meta->kind == FC_KIND_FLOAT) {
            lane = (uint64_t)f32_vals[(seed_step + c) & 3u];
        } else if (meta->kind == FC_KIND_HALF) {
            lane = (uint64_t)f16_vals[(seed_step + c) & 3u];
        } else {
            uint64_t mask = (bits >= 64u) ? ~0ULL : ((1ULL << bits) - 1ULL);
            lane = (uint64_t)(1u + ((seed_step + c) & 3u)) & mask;
        }
        unsigned bit_off = c * bits;
        if (bit_off < 64u) {
            out->bits |= (lane << bit_off);
        } else if (bit_off < 128u) {
            out->bits_hi |= (lane << (bit_off - 64u));
        }
    }
}

static bool
compile_one_variant(struct m2a_compiler_ctx *compiler,
                    const struct air_metallib_function *fn,
                    bool library_wrapper,
                    const struct air_constant_value *fc,
                    unsigned num_fc,
                    bool *out_non_self,
                    char *err_out,
                    size_t err_cap)
{
    void *ctx = ralloc_context(NULL);
    const char *err = NULL;
    struct air_to_nir_options options = {
        .constants       = fc,
        .num_constants   = num_fc,
        .library_wrapper = library_wrapper,
    };
    struct air_shader_info info;
    memset(&info, 0, sizeof(info));
    nir_shader *nir = air_to_nir(ctx, fn->bitcode, fn->bitcode_size, NULL, &options,
                                 m2a_compiler_get_nir_options(compiler), &info, &err);
    if (!nir) {
        if (out_non_self && err &&
            (strstr(err, "imageblock") != NULL ||
             strstr(err, "MTL_VISIBLE_FN_REF") != NULL ||
             strstr(err, "air.visible") != NULL)) {
            *out_non_self = true;
        }
        snprintf(err_out, err_cap, "a2n:%s", err ? err : "fail");
        ralloc_free(ctx);
        return false;
    }
    nir_validate_shader(nir, "air_sweep_fc");

    char ir3_err[256] = {0};
    struct m2a_shader_bin *bin = NULL;
    m2a_status_t st = m2a_ir3_compile_nir(compiler, nir, &bin, ir3_err, sizeof(ir3_err));
    if (st != M2A_OK || !bin) {
        snprintf(err_out, err_cap, "ir3:%s", ir3_err[0] ? ir3_err : "fail");
        ralloc_free(ctx);
        return false;
    }
    m2a_shader_bin_free(bin);
    ralloc_free(ctx);
    return true;
}

struct fc_combo_list {
    struct air_constant_value *combos; /* [ncombos * num_fc] */
    unsigned num_fc;
    unsigned ncombos;
    bool exhaustive;
};

static struct fc_combo_list
build_fc_combos(void *mem_ctx, const struct air_module *m,
                const struct air_constant_value *fc_base, unsigned num_fc,
                const char *fn_name)
{
    struct fc_combo_list out = { .num_fc = num_fc };
    if (num_fc == 0u) {
        out.ncombos = 1u;
        out.exhaustive = true;
        return out;
    }

    struct fc_meta *metas = rzalloc_array(mem_ctx, struct fc_meta, num_fc);
    collect_fc_metas(m, fc_base, num_fc, metas);

    if (num_fc <= 7u) {
        unsigned total = 1u << num_fc;
        out.combos = rzalloc_array(mem_ctx, struct air_constant_value, total * num_fc);
        out.ncombos = total;
        out.exhaustive = true;
        for (unsigned mask = 0u; mask < total; mask++) {
            struct air_constant_value *row = &out.combos[mask * num_fc];
            for (unsigned k = 0u; k < num_fc; k++) {
                row[k].index = fc_base[k].index;
                if ((mask & (1u << k)) != 0u) {
                    fill_fc_active_val(&metas[k], 0u, &row[k]);
                }
            }
        }
        return out;
    }

    /* >128 combinations: baseline all-0, all-0-supplied, all-1, one-hot, pairwise 2-way, seeded random. */
    unsigned max_cap = 256u;
    out.combos = rzalloc_array(mem_ctx, struct air_constant_value, max_cap * num_fc);
    out.exhaustive = false;
    unsigned nc = 0u;

    /* 0: all-0 unsupplied */
    for (unsigned k = 0u; k < num_fc; k++) {
        out.combos[nc * num_fc + k].index = fc_base[k].index;
    }
    nc++;

    /* 1: all-0 supplied */
    for (unsigned k = 0u; k < num_fc; k++) {
        out.combos[nc * num_fc + k] = (struct air_constant_value){
            .index = fc_base[k].index, .supplied = true
        };
    }
    nc++;

    /* 2: all-1 */
    for (unsigned k = 0u; k < num_fc; k++) {
        out.combos[nc * num_fc + k].index = fc_base[k].index;
        fill_fc_active_val(&metas[k], 0u, &out.combos[nc * num_fc + k]);
    }
    nc++;

    /* 3: one-hot */
    for (unsigned h = 0u; h < num_fc && nc < max_cap; h++) {
        struct air_constant_value *row = &out.combos[nc * num_fc];
        for (unsigned k = 0u; k < num_fc; k++) {
            row[k].index = fc_base[k].index;
            if (k == h) {
                fill_fc_active_val(&metas[k], 0u, &row[k]);
            }
        }
        nc++;
    }

    /* 4: pairwise 2-way */
    unsigned total_pairs = (num_fc * (num_fc - 1u)) / 2u;
    unsigned pair_budget = 64u;
    unsigned pair_idx = 0u;
    unsigned pair_step = (total_pairs > pair_budget) ? (total_pairs / pair_budget) : 1u;
    for (unsigned a = 0u; a < num_fc && nc < max_cap; a++) {
        for (unsigned b = a + 1u; b < num_fc && nc < max_cap; b++) {
            if ((pair_idx % pair_step) == 0u) {
                struct air_constant_value *row = &out.combos[nc * num_fc];
                for (unsigned k = 0u; k < num_fc; k++) {
                    row[k].index = fc_base[k].index;
                    if (k == a || k == b) {
                        fill_fc_active_val(&metas[k], pair_idx, &row[k]);
                    }
                }
                nc++;
            }
            pair_idx++;
        }
    }

    /* 5: seeded random up to 128 total (or nc if pairwise+one-hot already >= 128) */
    uint32_t rng = 0x5EEDFC27u ^ fnv1a_hash(fn_name);
    if (rng == 0u) {
        rng = 0x5EEDFC27u;
    }
    unsigned target = nc < 128u ? 128u : nc;
    if (target > max_cap) {
        target = max_cap;
    }
    while (nc < target) {
        struct air_constant_value *row = &out.combos[nc * num_fc];
        for (unsigned k = 0u; k < num_fc; k++) {
            row[k].index = fc_base[k].index;
            uint32_t r = fc_xorshift32(&rng);
            if ((r & 1u) != 0u) {
                fill_fc_active_val(&metas[k], r >> 1, &row[k]);
            } else if ((r & 2u) != 0u) {
                row[k].supplied = true;
            }
        }
        nc++;
    }

    out.ncombos = nc;
    return out;
}

static void
run_child(struct m2a_compiler_ctx *compiler,
          const struct air_metallib_function *fn,
          bool library_wrapper,
          bool dump_air,
          int status_fd)
{
    void *ctx = ralloc_context(NULL);
    const char *err = NULL;
    const char *calls = NULL;

    printf("FUNC\tname=");
    print_escaped(fn->name, stdout);
    printf("\tcontainer=%s", air_metallib_type_name(fn->type));

    struct air_module *m = air_module_read(ctx, fn->bitcode, fn->bitcode_size, &err);
    if (!m) {
        printf("\treader=fail\tair_to_nir=skip\tnir_validate=skip\tir3=skip\terror=");
        print_escaped(err ? err : "reader failed", stdout);
        printf("\n");
        ralloc_free(ctx);
        return;
    }
    if (dump_air) {
        air_module_print(m, stderr);
    }
    mark_stage(status_fd, 'R');
    printf("\treader=ok");

    int stage = air_module_stage(ctx, fn->bitcode, fn->bitcode_size, &calls, &err);
    printf("\tstage=%s\tcalls=", stage_str(stage));
    for (const char *c = calls; c && *c; c += strlen(c) + 1u) {
        printf("%s%s", c == calls ? "" : ",", c);
    }

    struct air_constant_value *fc = NULL;
    unsigned num_fc = air_module_function_constants(ctx, fn->bitcode, fn->bitcode_size, &fc);
    struct air_to_nir_options options = {
        .constants       = fc,
        .num_constants   = num_fc,
        .library_wrapper = library_wrapper,
    };
    struct air_shader_info info;
    memset(&info, 0, sizeof(info));
    nir_shader *nir = air_to_nir(ctx, fn->bitcode, fn->bitcode_size, NULL, &options,
                                 m2a_compiler_get_nir_options(compiler), &info, &err);
    if (!nir) {
        printf("\tair_to_nir=fail\tnir_validate=skip\tir3=skip\terror=");
        print_escaped(err ? err : "air_to_nir failed", stdout);
        printf("\n");
        ralloc_free(ctx);
        return;
    }
    mark_stage(status_fd, 'A');
    printf("\tair_to_nir=ok");

    nir_validate_shader(nir, "air_sweep");
    mark_stage(status_fd, 'V');
    printf("\tnir_validate=ok");

    char ir3_err[256] = {0};
    struct m2a_shader_bin *bin = NULL;
    m2a_status_t st = m2a_ir3_compile_nir(compiler, nir, &bin, ir3_err, sizeof(ir3_err));
    if (st != M2A_OK || !bin) {
        printf("\tir3=fail\terror=");
        print_escaped(ir3_err[0] ? ir3_err : "ir3 compile failed", stdout);
        printf("\n");
    } else {
        printf("\tir3=ok\tsizedwords=%u\tinstrlen=%u\tconstlen=%u\tpvtmem=%u\tearlpre=%d\n",
               bin->code_dwords, bin->instrlen, bin->constlen,
               bin->pvtmem_bytes, bin->early_preamble ? 1 : 0);
        m2a_shader_bin_free(bin);
    }
    ralloc_free(ctx);
}

static void
extract_last_line(const char *buf, size_t len, char *out, size_t out_sz)
{
    const char *best = NULL;
    size_t best_len = 0u;
    size_t i = 0u;
    while (i < len) {
        size_t j = i;
        while (j < len && buf[j] != '\n') {
            j++;
        }
        if (j > i) {
            const char *line = buf + i;
            size_t llen = j - i;
            if (!best || memmem(line, llen, "Assertion", 9) ||
                memmem(line, llen, "UNREACHABLE", 11) ||
                memmem(line, llen, "Unhandled", 9) ||
                memmem(line, llen, "failed", 6)) {
                best = line;
                best_len = llen;
            }
        }
        i = j + 1u;
    }
    if (!best) {
        out[0] = '\0';
        return;
    }
    if (best_len >= out_sz) {
        best_len = out_sz - 1u;
    }
    memcpy(out, best, best_len);
    out[best_len] = '\0';
}

struct fc_func_acc {
    const struct air_metallib_function *fn;
    const char *path;
    int slice;
    unsigned num_fc;
    bool exhaustive;
    unsigned total_variants;
    unsigned done_variants;
    unsigned pass_variants;
    unsigned fail_variants;
    bool skipped;
    char skip_status[32];
};

struct worker_slot {
    pid_t pid;
    int out_fd;
    int err_fd;
    int st_fd;
    const struct air_metallib_function *fn;
    const char *path;
    int slice;
    bool fc_mode;
    struct fc_func_acc *fc_acc;
    unsigned fc_var_idx;
};

#define MAX_SWEEP_JOBS 64

static double
now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static void
reap_one_worker(struct worker_slot *slots, unsigned max_jobs,
                unsigned *active_count, bool fc_verbose,
                unsigned long *fc_variants_total,
                unsigned long *fc_pass_total, unsigned long *fc_fail_total)
{
    int ws = 0;
    pid_t done = waitpid(-1, &ws, 0);
    if (done <= 0) {
        return;
    }
    for (unsigned j = 0u; j < max_jobs; j++) {
        if (slots[j].pid != done) {
            continue;
        }
        struct worker_slot *sl = &slots[j];
        char outbuf[8192], errbuf[8192], stbuf[300];
        size_t outlen = 0u, errlen = 0u, stlen = 0u;
        ssize_t r;
        while (stlen < sizeof(stbuf) - 1u &&
               (r = read(sl->st_fd, stbuf + stlen, sizeof(stbuf) - 1u - stlen)) > 0) {
            stlen += (size_t)r;
        }
        while (outlen < sizeof(outbuf) - 1u &&
               (r = read(sl->out_fd, outbuf + outlen, sizeof(outbuf) - 1u - outlen)) > 0) {
            outlen += (size_t)r;
        }
        while (errlen < sizeof(errbuf) - 1u &&
               (r = read(sl->err_fd, errbuf + errlen, sizeof(errbuf) - 1u - errlen)) > 0) {
            errlen += (size_t)r;
        }
        close(sl->st_fd);
        close(sl->out_fd);
        close(sl->err_fd);
        stbuf[stlen] = '\0';
        outbuf[outlen] = '\0';
        errbuf[errlen] = '\0';

        if (sl->fc_mode && sl->fc_acc) {
            struct fc_func_acc *acc = sl->fc_acc;
            bool ok = WIFEXITED(ws) && WEXITSTATUS(ws) == 0 && stlen >= 2u && stbuf[0] == 1;
            acc->done_variants++;
            (*fc_variants_total)++;
            if (ok) {
                acc->pass_variants++;
                (*fc_pass_total)++;
            } else {
                acc->fail_variants++;
                (*fc_fail_total)++;
                if (fc_verbose || acc->fail_variants <= 4u) {
                    char msg[512];
                    if (stlen > 2u) {
                        snprintf(msg, sizeof(msg), "%s", stbuf + 2);
                    } else {
                        extract_last_line(errbuf, errlen, msg, sizeof(msg));
                        if (!msg[0]) {
                            snprintf(msg, sizeof(msg), "crash sig=%d exit=%d",
                                     WIFSIGNALED(ws) ? WTERMSIG(ws) : 0,
                                     WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
                        }
                    }
                    printf("FC_FAIL\tname=");
                    print_escaped(acc->fn->name, stdout);
                    printf("\tvariant=%u\terror=", sl->fc_var_idx);
                    print_escaped(msg, stdout);
                    printf("\n");
                }
            }
            if (acc->done_variants == acc->total_variants) {
                printf("FC_FUNC\tname=");
                print_escaped(acc->fn->name, stdout);
                printf("\tcontainer=%s\tstatus=%s\tnfc=%u\tmode=%s\tvariants=%u\tpass=%u\tfail=%u\tfile=%s\tslice=%d\n",
                       air_metallib_type_name(acc->fn->type),
                       acc->fail_variants == 0u ? "ok" : "fail",
                       acc->num_fc,
                       acc->exhaustive ? "exhaustive" : "adaptive",
                       acc->total_variants, acc->pass_variants, acc->fail_variants,
                       acc->path, acc->slice);
            }
        } else {
            if (WIFEXITED(ws) && WEXITSTATUS(ws) == 0 && strncmp(outbuf, "FUNC\t", 5) == 0) {
                while (outlen > 0u &&
                       (outbuf[outlen - 1u] == '\n' || outbuf[outlen - 1u] == '\r')) {
                    outbuf[--outlen] = '\0';
                }
                printf("%s\tfile=%s\tslice=%d\n", outbuf, sl->path, sl->slice);
            } else {
                char msg[512];
                extract_last_line(errbuf, errlen, msg, sizeof(msg));
                bool got_r = strchr(stbuf, 'R') != NULL;
                bool got_a = strchr(stbuf, 'A') != NULL;
                bool got_v = strchr(stbuf, 'V') != NULL;
                const char *r_st = got_r ? "ok" : "crash";
                const char *a_st = got_a ? "ok" : (got_r ? "crash" : "skip");
                const char *v_st = got_v ? "ok" : (got_a ? "crash" : "skip");
                const char *i_st = got_v ? "crash" : "skip";
                printf("FUNC\tname=");
                print_escaped(sl->fn->name, stdout);
                printf("\tcontainer=%s\treader=%s\tair_to_nir=%s\tnir_validate=%s\tir3=%s"
                       "\tsig=%d\texit=%d\terror=",
                       air_metallib_type_name(sl->fn->type), r_st, a_st, v_st, i_st,
                       WIFSIGNALED(ws) ? WTERMSIG(ws) : 0,
                       WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
                print_escaped(msg[0] ? msg : "aborted without stderr", stdout);
                printf("\tfile=%s\tslice=%d\n", sl->path, sl->slice);
            }
        }
        sl->pid = 0;
        if (*active_count > 0u) {
            (*active_count)--;
        }
        break;
    }
}

static bool
probe_fc_baseline(struct m2a_compiler_ctx *compiler,
                  const struct air_metallib_function *fn,
                  bool library_wrapper,
                  const struct air_constant_value *fc_base,
                  unsigned num_fc,
                  unsigned timeout_sec,
                  const char **out_skip_status,
                  char *err_out,
                  size_t err_cap)
{
    int out_fds[2], st_fds[2];
    if (pipe(out_fds) != 0 || pipe(st_fds) != 0) {
        return false;
    }
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        struct rlimit rl = {0u, 0u};
        setrlimit(RLIMIT_CORE, &rl);
        prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
        close(out_fds[0]);
        close(st_fds[0]);
        dup2(out_fds[1], STDERR_FILENO);
        close(out_fds[1]);
        alarm(timeout_sec);
        bool non_self = false;
        char lerr[256] = {0};
        bool ok = compile_one_variant(compiler, fn, library_wrapper, fc_base, num_fc,
                                      &non_self, lerr, sizeof(lerr));
        uint8_t res[2] = { ok ? 1u : 0u, non_self ? 1u : 0u };
        ssize_t wr = write(st_fds[1], res, sizeof(res));
        (void)wr;
        if (!ok && lerr[0]) {
            wr = write(st_fds[1], lerr, strlen(lerr));
            (void)wr;
        }
        close(st_fds[1]);
        _exit(ok ? 0 : 1);
    }
    close(out_fds[1]);
    close(st_fds[1]);
    char stbuf[300], errbuf[512];
    size_t stlen = 0u, errlen = 0u;
    ssize_t r;
    while (stlen < sizeof(stbuf) - 1u &&
           (r = read(st_fds[0], stbuf + stlen, sizeof(stbuf) - 1u - stlen)) > 0) {
        stlen += (size_t)r;
    }
    while (errlen < sizeof(errbuf) - 1u &&
           (r = read(out_fds[0], errbuf + errlen, sizeof(errbuf) - 1u - errlen)) > 0) {
        errlen += (size_t)r;
    }
    close(st_fds[0]);
    close(out_fds[0]);
    stbuf[stlen] = '\0';
    errbuf[errlen] = '\0';
    int ws = 0;
    waitpid(pid, &ws, 0);
    if (WIFEXITED(ws) && WEXITSTATUS(ws) == 0 && stlen >= 2u && stbuf[0] == 1) {
        return true;
    }
    if (stlen > 2u) {
        snprintf(err_out, err_cap, "%s", stbuf + 2);
    } else {
        extract_last_line(errbuf, errlen, err_out, err_cap);
    }
    if (stlen >= 2u && stbuf[1] == 1 && out_skip_status) {
        *out_skip_status = strstr(err_out, "imageblock") ? "skip_tile" : "skip_non_self_contained";
    }
    return false;
}

int
main(int argc, char **argv)
{
    bool library_wrapper = false;
    bool no_fork = false;
    bool dump_air = false;
    bool fc_sweep = false;
    bool fc_verbose = false;
    unsigned jobs = 1u;
    long range_start = 0;
    long range_count = -1;
    unsigned timeout_sec = 30u;
    int argi = 1;

    while (argi < argc) {
        if (strcmp(argv[argi], "--library") == 0) {
            library_wrapper = true;
            argi++;
        } else if (strcmp(argv[argi], "--no-fork") == 0) {
            no_fork = true;
            argi++;
        } else if (strcmp(argv[argi], "--dump-air") == 0) {
            dump_air = true;
            argi++;
        } else if (strcmp(argv[argi], "--fc-sweep") == 0) {
            fc_sweep = true;
            argi++;
        } else if (strcmp(argv[argi], "--fc-verbose") == 0) {
            fc_verbose = true;
            argi++;
        } else if (strcmp(argv[argi], "--jobs") == 0 && argi + 1 < argc) {
            long j = strtol(argv[argi + 1], NULL, 0);
            if (j >= 1 && j <= MAX_SWEEP_JOBS) {
                jobs = (unsigned)j;
            } else if (j > MAX_SWEEP_JOBS) {
                jobs = MAX_SWEEP_JOBS;
            }
            argi += 2;
        } else if (strcmp(argv[argi], "--range") == 0 && argi + 2 < argc) {
            range_start = strtol(argv[argi + 1], NULL, 0);
            range_count = strtol(argv[argi + 2], NULL, 0);
            argi += 3;
        } else if (strcmp(argv[argi], "--timeout") == 0 && argi + 1 < argc) {
            long t = strtol(argv[argi + 1], NULL, 0);
            if (t > 0 && t <= 600) {
                timeout_sec = (unsigned)t;
            }
            argi += 2;
        } else {
            break;
        }
    }

    if (argi >= argc) {
        fprintf(stderr,
                "usage: m2a_air_sweep [--library] [--fc-sweep] [--jobs N] [--timeout SEC] [--range START COUNT] FILE.metallib...\n");
        return 2;
    }

    struct m2a_compiler_ctx *compiler = NULL;
    m2a_status_t cst = m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID,
                                           NULL, &compiler);
    if (cst != M2A_OK || !compiler) {
        fprintf(stderr, "m2a_air_sweep: m2a_compiler_create failed (%d)\n", (int)cst);
        return 1;
    }

    setvbuf(stdout, NULL, _IOLBF, 0);

    double t0 = now_ms();
    struct worker_slot slots[MAX_SWEEP_JOBS];
    memset(slots, 0, sizeof(slots));
    unsigned active_count = 0u;
    unsigned long fc_funcs_total = 0ul;
    unsigned long fc_non_tile_self = 0ul;
    unsigned long fc_variants_total = 0ul;
    unsigned long fc_pass_total = 0ul;
    unsigned long fc_fail_total = 0ul;

    for (; argi < argc; argi++) {
        const char *path = argv[argi];
        size_t size = 0u;
        const uint8_t *buf = map_file(path, &size);
        if (!buf) {
            printf("FILE\tpath=%s\tstatus=unreadable\n", path);
            continue;
        }

        struct slice_ref slices[8];
        int nslices = find_air_slices(buf, size, slices, 8);
        if (nslices == 0) {
            uint32_t m = size >= 4u ? rd32be(buf) : 0u;
            printf("FILE\tpath=%s\tstatus=non_air_container\tmagic=0x%08x\tsize=%zu\n",
                   path, m, size);
            munmap((void *)(uintptr_t)buf, size);
            continue;
        }

        for (int s = 0; s < nslices; s++) {
            void *lib_ctx = ralloc_context(NULL);
            struct air_metallib lib;
            const char *err = NULL;
            if (!air_metallib_parse(lib_ctx, slices[s].data, slices[s].size, &lib, &err)) {
                printf("FILE\tpath=%s\tslice=%d\tkind=%s\tstatus=parse_fail\terror=",
                       path, s, slices[s].kind);
                print_escaped(err, stdout);
                printf("\n");
                ralloc_free(lib_ctx);
                continue;
            }
            if (range_start == 0) {
                printf("FILE\tpath=%s\tslice=%d\tkind=%s\tver=%u.%u\tnfuncs=%u\n",
                       path, s, slices[s].kind, lib.version_major, lib.version_minor,
                       lib.num_functions);
            }

            unsigned start_i = range_start > 0 ? (unsigned)range_start : 0u;
            unsigned end_i = lib.num_functions;
            if (range_count >= 0 && start_i + (unsigned)range_count < end_i) {
                end_i = start_i + (unsigned)range_count;
            }

            struct fc_func_acc *accs = NULL;
            if (fc_sweep && end_i > start_i) {
                accs = rzalloc_array(lib_ctx, struct fc_func_acc, end_i - start_i);
            }

            for (unsigned i = start_i; i < end_i; i++) {
                const struct air_metallib_function *fn = &lib.functions[i];
                if (!fc_sweep) {
                    if (no_fork) {
                        int dummy_fd = open("/dev/null", O_WRONLY);
                        run_child(compiler, fn, library_wrapper, dump_air, dummy_fd >= 0 ? dummy_fd : STDERR_FILENO);
                        if (dummy_fd >= 0) {
                            close(dummy_fd);
                        }
                        continue;
                    }
                    while (active_count >= jobs) {
                        reap_one_worker(slots, jobs, &active_count, fc_verbose,
                                        &fc_variants_total, &fc_pass_total, &fc_fail_total);
                    }
                    int out_fds[2], err_fds[2], st_fds[2];
                    if (pipe(out_fds) != 0 || pipe(err_fds) != 0 || pipe(st_fds) != 0) {
                        continue;
                    }
                    fflush(stdout);
                    pid_t pid = fork();
                    if (pid == 0) {
                        struct rlimit rl = {0u, 0u};
                        setrlimit(RLIMIT_CORE, &rl);
                        prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
                        close(out_fds[0]);
                        close(err_fds[0]);
                        close(st_fds[0]);
                        dup2(out_fds[1], STDOUT_FILENO);
                        dup2(err_fds[1], STDERR_FILENO);
                        close(out_fds[1]);
                        close(err_fds[1]);
                        alarm(timeout_sec);
                        run_child(compiler, fn, library_wrapper, dump_air, st_fds[1]);
                        fflush(stdout);
                        fflush(stderr);
                        close(st_fds[1]);
                        _exit(0);
                    }
                    close(out_fds[1]);
                    close(err_fds[1]);
                    close(st_fds[1]);
                    for (unsigned j = 0u; j < jobs; j++) {
                        if (slots[j].pid == 0) {
                            slots[j] = (struct worker_slot){
                                .pid = pid, .out_fd = out_fds[0], .err_fd = err_fds[0],
                                .st_fd = st_fds[0], .fn = fn, .path = path, .slice = s,
                            };
                            active_count++;
                            break;
                        }
                    }
                    continue;
                }

                /* --fc-sweep mode */
                fc_funcs_total++;
                struct fc_func_acc *acc = &accs[i - start_i];
                acc->fn = fn;
                acc->path = path;
                acc->slice = s;

                void *mctx = ralloc_context(NULL);
                const char *merr = NULL;
                struct air_module *m = air_module_read(mctx, fn->bitcode, fn->bitcode_size, &merr);
                if (!m) {
                    printf("FC_FUNC\tname=");
                    print_escaped(fn->name, stdout);
                    printf("\tcontainer=%s\tstatus=reader_fail\tvariants=0\tpass=0\tfail=1\tfile=%s\tslice=%d\n",
                           air_metallib_type_name(fn->type), path, s);
                    fc_variants_total++;
                    fc_fail_total++;
                    ralloc_free(mctx);
                    continue;
                }
                int stage = air_module_stage(mctx, fn->bitcode, fn->bitcode_size, NULL, &merr);
                if (!library_wrapper && stage == MESA_SHADER_NONE) {
                    printf("FC_FUNC\tname=");
                    print_escaped(fn->name, stdout);
                    printf("\tcontainer=%s\tstatus=skip_visible\tvariants=0\tpass=0\tfail=0\tfile=%s\tslice=%d\n",
                           air_metallib_type_name(fn->type), path, s);
                    ralloc_free(mctx);
                    continue;
                }

                struct air_constant_value *fc_base = NULL;
                unsigned num_fc = air_module_function_constants(mctx, fn->bitcode, fn->bitcode_size, &fc_base);
                const char *skip_st = NULL;
                char ferr[256] = {0};
                bool base_ok = probe_fc_baseline(compiler, fn, library_wrapper, fc_base, num_fc,
                                                 timeout_sec, &skip_st, ferr, sizeof(ferr));
                if (!base_ok && skip_st) {
                    printf("FC_FUNC\tname=");
                    print_escaped(fn->name, stdout);
                    printf("\tcontainer=%s\tstatus=%s\tnfc=%u\tvariants=0\tpass=0\tfail=0\tfile=%s\tslice=%d\n",
                           air_metallib_type_name(fn->type), skip_st, num_fc, path, s);
                    ralloc_free(mctx);
                    continue;
                }

                fc_non_tile_self++;
                struct fc_combo_list cl = build_fc_combos(mctx, m, fc_base, num_fc, fn->name);
                acc->num_fc = num_fc;
                acc->exhaustive = cl.exhaustive;
                acc->total_variants = cl.ncombos;
                acc->done_variants = 1u;
                fc_variants_total++;
                if (base_ok) {
                    acc->pass_variants = 1u;
                    fc_pass_total++;
                } else {
                    acc->fail_variants = 1u;
                    fc_fail_total++;
                    printf("FC_FAIL\tname=");
                    print_escaped(fn->name, stdout);
                    printf("\tvariant=0\terror=");
                    print_escaped(ferr, stdout);
                    printf("\n");
                }

                if (cl.ncombos <= 1u) {
                    printf("FC_FUNC\tname=");
                    print_escaped(fn->name, stdout);
                    printf("\tcontainer=%s\tstatus=%s\tnfc=%u\tmode=%s\tvariants=%u\tpass=%u\tfail=%u\tfile=%s\tslice=%d\n",
                           air_metallib_type_name(fn->type),
                           acc->fail_variants == 0u ? "ok" : "fail",
                           num_fc, cl.exhaustive ? "exhaustive" : "adaptive",
                           acc->total_variants, acc->pass_variants, acc->fail_variants,
                           path, s);
                    ralloc_free(mctx);
                    continue;
                }

                for (unsigned v = 1u; v < cl.ncombos; v++) {
                    const struct air_constant_value *vfc = &cl.combos[v * num_fc];
                    if (no_fork) {
                        char lerr[256] = {0};
                        bool ok = compile_one_variant(compiler, fn, library_wrapper, vfc, num_fc,
                                                      NULL, lerr, sizeof(lerr));
                        acc->done_variants++;
                        fc_variants_total++;
                        if (ok) {
                            acc->pass_variants++;
                            fc_pass_total++;
                        } else {
                            acc->fail_variants++;
                            fc_fail_total++;
                            if (fc_verbose || acc->fail_variants <= 4u) {
                                printf("FC_FAIL\tname=");
                                print_escaped(fn->name, stdout);
                                printf("\tvariant=%u\terror=", v);
                                print_escaped(lerr, stdout);
                                printf("\n");
                            }
                        }
                        if (acc->done_variants == acc->total_variants) {
                            printf("FC_FUNC\tname=");
                            print_escaped(fn->name, stdout);
                            printf("\tcontainer=%s\tstatus=%s\tnfc=%u\tmode=%s\tvariants=%u\tpass=%u\tfail=%u\tfile=%s\tslice=%d\n",
                                   air_metallib_type_name(fn->type),
                                   acc->fail_variants == 0u ? "ok" : "fail",
                                   num_fc, cl.exhaustive ? "exhaustive" : "adaptive",
                                   acc->total_variants, acc->pass_variants, acc->fail_variants,
                                   path, s);
                        }
                        continue;
                    }

                    while (active_count >= jobs) {
                        reap_one_worker(slots, jobs, &active_count, fc_verbose,
                                        &fc_variants_total, &fc_pass_total, &fc_fail_total);
                    }
                    int out_fds[2], err_fds[2], st_fds[2];
                    if (pipe(out_fds) != 0 || pipe(err_fds) != 0 || pipe(st_fds) != 0) {
                        continue;
                    }
                    fflush(stdout);
                    pid_t pid = fork();
                    if (pid == 0) {
                        struct rlimit rl = {0u, 0u};
                        setrlimit(RLIMIT_CORE, &rl);
                        prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
                        close(out_fds[0]);
                        close(err_fds[0]);
                        close(st_fds[0]);
                        dup2(out_fds[1], STDOUT_FILENO);
                        dup2(err_fds[1], STDERR_FILENO);
                        close(out_fds[1]);
                        close(err_fds[1]);
                        alarm(timeout_sec);
                        char lerr[256] = {0};
                        bool ok = compile_one_variant(compiler, fn, library_wrapper, vfc, num_fc,
                                                      NULL, lerr, sizeof(lerr));
                        uint8_t res[2] = { ok ? 1u : 0u, 0u };
                        ssize_t wr = write(st_fds[1], res, sizeof(res));
                        (void)wr;
                        if (!ok && lerr[0]) {
                            wr = write(st_fds[1], lerr, strlen(lerr));
                            (void)wr;
                        }
                        close(st_fds[1]);
                        _exit(ok ? 0 : 1);
                    }
                    close(out_fds[1]);
                    close(err_fds[1]);
                    close(st_fds[1]);
                    for (unsigned j = 0u; j < jobs; j++) {
                        if (slots[j].pid == 0) {
                            slots[j] = (struct worker_slot){
                                .pid = pid, .out_fd = out_fds[0], .err_fd = err_fds[0],
                                .st_fd = st_fds[0], .fn = fn, .path = path, .slice = s,
                                .fc_mode = true, .fc_acc = acc, .fc_var_idx = v,
                            };
                            active_count++;
                            break;
                        }
                    }
                }
                ralloc_free(mctx);
            }
            while (active_count > 0u) {
                reap_one_worker(slots, jobs, &active_count, fc_verbose,
                                &fc_variants_total, &fc_pass_total, &fc_fail_total);
            }
            ralloc_free(lib_ctx);
        }
        munmap((void *)(uintptr_t)buf, size);
    }

    if (fc_sweep) {
        double elapsed = now_ms() - t0;
        printf("FC_TOTAL\tfuncs=%lu\tnon_tile_self=%lu\tvariants=%lu\tpass=%lu\tfail=%lu\telapsed_ms=%.1f\n",
               fc_funcs_total, fc_non_tile_self, fc_variants_total, fc_pass_total, fc_fail_total, elapsed);
    }

    m2a_compiler_destroy(compiler);
    return (fc_sweep && fc_fail_total > 0ul) ? 1 : 0;
}
