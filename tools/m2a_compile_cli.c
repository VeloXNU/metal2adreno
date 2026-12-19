/*
 * Thin C11 compiler & inspection CLI for metal2adreno pack building.
 * Replaces the monolithic pack/diff C tool: all pack orchestration lives in Python.
 */

#include "m2a_diff_pack_fmt.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef M2A_ENABLE_COMPILER
#include "m2a/m2a_compiler.h"
#include "air_module.h"
#include "nir_air.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "freedreno/ir3/ir3.h"
#include "freedreno/ir3/ir3_compiler.h"
#include "freedreno/ir3/ir3_shader.h"
#include "util/ralloc.h"
#endif

#define M2A_CBLOB_MAGIC   0x4D324342u /* "M2CB" */
#define M2A_CBLOB_VERSION 1u

static void *
map_file_ro(const char *path, size_t *out_size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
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

static int
cmd_dump_pack(const char *path)
{
    size_t sz = 0u;
    void *map = map_file_ro(path, &sz);
    if (!map || sz < 16u) {
        fprintf(stderr, "m2a_compile_cli: cannot read pack %s\n", path);
        if (map) munmap(map, sz);
        return 1;
    }
    const uint8_t *b = (const uint8_t *)map;
    uint32_t magic = 0u, ver = 0u;
    memcpy(&magic, b, 4u);
    memcpy(&ver, b + 4u, 4u);

    if (magic == M2A_PACK_MAGIC && sz >= sizeof(struct m2a_pack_hdr)) {
        struct m2a_pack_hdr h;
        memcpy(&h, b, sizeof(h));
        printf("PACK M2AP v%u shaders=%u textures=%u buffers=%u cases=%u bytes=%" PRIu64 "\n",
               ver, h.num_shaders, h.num_textures, h.num_buffers, h.num_cases, h.total_bytes);
        if (h.cases_offset + (uint64_t)h.num_cases * sizeof(struct m2a_pack_case) <= sz) {
            const struct m2a_pack_case *cs = (const struct m2a_pack_case *)(b + h.cases_offset);
            for (uint32_t i = 0u; i < h.num_cases; i++) {
                printf("  case[%u] id=%.64s kind=%u fmt=%u %ux%u out=%u\n",
                       i, cs[i].id, cs[i].kind, cs[i].out_format,
                       cs[i].out_width, cs[i].out_height, cs[i].out_bytes);
            }
        }
    } else if (magic == M2A_OUT_MAGIC && sz >= sizeof(struct m2a_out_hdr)) {
        struct m2a_out_hdr h;
        memcpy(&h, b, sizeof(h));
        printf("PACK M2AO v%u entries=%u bytes=%" PRIu64 "\n", ver, h.num_entries, h.total_bytes);
        if (h.entries_offset + (uint64_t)h.num_entries * sizeof(struct m2a_out_entry) <= sz) {
            const struct m2a_out_entry *es = (const struct m2a_out_entry *)(b + h.entries_offset);
            for (uint32_t i = 0u; i < h.num_entries; i++) {
                printf("  entry[%u] id=%.64s fmt=%u %ux%u bytes=%u status=%u\n",
                       i, es[i].id, es[i].out_format, es[i].width,
                       es[i].height, es[i].bytes, es[i].status);
            }
        }
    } else if (magic == M2A_MSPEC_MAGIC && sz >= sizeof(struct m2a_mspec_hdr)) {
        struct m2a_mspec_hdr h;
        memcpy(&h, b, sizeof(h));
        printf("PACK M2AS v%u textures=%u buffers=%u cases=%u bytes=%" PRIu64 "\n",
               ver, h.num_textures, h.num_buffers, h.num_cases, h.total_bytes);
    } else {
        fprintf(stderr, "m2a_compile_cli: unknown pack magic 0x%08x in %s\n", magic, path);
        munmap(map, sz);
        return 1;
    }
    munmap(map, sz);
    return 0;
}

#ifdef M2A_ENABLE_COMPILER

static uint32_t rd32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64le(const uint8_t *p) {
    uint64_t v = 0ULL;
    for (int i = 7; i >= 0; i--) v = (v << 8) | (uint64_t)p[i];
    return v;
}

struct slice_ref { const uint8_t *data; size_t size; };

static int
find_macho_metallib(const uint8_t *buf, size_t size, struct slice_ref *out, int max_out)
{
    if (size < 32u || rd32le(buf) != 0xfeedfacfu) return 0;
    uint32_t ncmds = rd32le(buf + 16), sizeofcmds = rd32le(buf + 20);
    if (32u + (uint64_t)sizeofcmds > size) return 0;
    size_t off = 32u;
    int n = 0;
    for (uint32_t c = 0u; c < ncmds && off + 8u <= 32u + sizeofcmds && n < max_out; c++) {
        uint32_t cmd = rd32le(buf + off), cmdsize = rd32le(buf + off + 4);
        if (cmdsize < 8u || off + cmdsize > 32u + sizeofcmds) break;
        if (cmd == 0x19u && cmdsize >= 72u) {
            uint32_t nsects = rd32le(buf + off + 64);
            size_t soff = off + 72u;
            for (uint32_t s = 0u; s < nsects && soff + 80u <= off + cmdsize && n < max_out; s++) {
                if (strncmp((const char *)(buf + soff), "__metallib", 16) == 0 &&
                    strncmp((const char *)(buf + soff + 16), "__TEXT", 16) == 0) {
                    uint64_t ssz = rd64le(buf + soff + 40);
                    uint32_t soff32 = rd32le(buf + soff + 48);
                    if ((uint64_t)soff32 + ssz <= size && ssz >= 4u &&
                        memcmp(buf + soff32, "MTLB", 4) == 0) {
                        out[n++] = (struct slice_ref){ buf + soff32, (size_t)ssz };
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
    if (max_out <= 0) return 0;
    if (size >= 4u && memcmp(buf, "MTLB", 4) == 0) {
        out[0] = (struct slice_ref){ buf, size };
        return 1;
    }
    if (size >= 32u && rd32le(buf) == 0xfeedfacfu)
        return find_macho_metallib(buf, size, out, max_out);
    if (size >= 8u && rd32be(buf) == 0xcafebabeu) {
        uint32_t nfat = rd32be(buf + 4);
        if (nfat > 64u || 8u + (size_t)nfat * 20u > size) return 0;
        int n = 0;
        for (uint32_t i = 0u; i < nfat && n < max_out; i++) {
            const uint8_t *e = buf + 8u + i * 20u;
            uint32_t off = rd32be(e + 8), sz = rd32be(e + 12);
            if ((uint64_t)off + sz <= size && sz >= 4u) {
                if (memcmp(buf + off, "MTLB", 4) == 0)
                    out[n++] = (struct slice_ref){ buf + off, sz };
                else if (sz >= 32u && rd32le(buf + off) == 0xfeedfacfu)
                    n += find_macho_metallib(buf + off, sz, out + n, max_out - n);
            }
        }
        return n;
    }
    return 0;
}

struct loaded_lib {
    char *path;
    void *map;
    size_t map_size;
    void *mem_ctx;
    struct air_metallib lib;
};

static bool
open_metallib_file(const char *path, struct loaded_lib *out)
{
    memset(out, 0, sizeof(*out));
    out->map = map_file_ro(path, &out->map_size);
    if (!out->map) return false;
    struct slice_ref slices[8];
    if (find_air_slices((const uint8_t *)out->map, out->map_size, slices, 8) <= 0) {
        munmap(out->map, out->map_size);
        out->map = NULL;
        return false;
    }
    out->mem_ctx = ralloc_context(NULL);
    const char *err = NULL;
    if (!air_metallib_parse(out->mem_ctx, slices[0].data, slices[0].size, &out->lib, &err)) {
        ralloc_free(out->mem_ctx);
        munmap(out->map, out->map_size);
        memset(out, 0, sizeof(*out));
        return false;
    }
    out->path = strdup(path);
    return true;
}

static void
close_metallib_file(struct loaded_lib *l)
{
    free(l->path);
    if (l->mem_ctx) ralloc_free(l->mem_ctx);
    if (l->map) munmap(l->map, l->map_size);
    memset(l, 0, sizeof(*l));
}

static void
print_json_str(FILE *fp, const char *s)
{
    if (!s) { fputs("null", fp); return; }
    fputc('"', fp);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') { fputc('\\', fp); fputc(*p, fp); }
        else if (*p == '\n') fputs("\\n", fp);
        else if (*p == '\r') fputs("\\r", fp);
        else if (*p == '\t') fputs("\\t", fp);
        else if (*p < 0x20u) fprintf(fp, "\\u%04x", *p);
        else fputc(*p, fp);
    }
    fputc('"', fp);
}

static const char *
stage_name(int st)
{
    switch (st) {
    case MESA_SHADER_VERTEX:   return "vertex";
    case MESA_SHADER_FRAGMENT: return "fragment";
    case MESA_SHADER_COMPUTE:
    case MESA_SHADER_KERNEL:   return "compute";
    case MESA_SHADER_NONE:     return "visible";
    default:                   return "unknown";
    }
}

static const char *
res_kind_name(enum air_resource_kind k)
{
    switch (k) {
    case AIR_RESOURCE_CONSTANT_BUFFER:    return "constant_buffer";
    case AIR_RESOURCE_DEVICE_BUFFER:      return "device_buffer";
    case AIR_RESOURCE_THREADGROUP_BUFFER: return "threadgroup_buffer";
    case AIR_RESOURCE_TEXTURE:            return "texture";
    case AIR_RESOURCE_IMAGE:              return "image";
    case AIR_RESOURCE_SAMPLER:            return "sampler";
    default:                              return "unknown";
    }
}

struct nir_refl {
    bool has_global, has_loop, has_rt0, has_rt1, has_uint_rt;
    uint32_t rt0_comps, rt1_comps, num_ssbos, num_vars;
    uint8_t ssbo_elem_bytes[32];
    struct {
        char name[64];
        uint8_t comps, is_half, is_nopersp, is_flat;
    } vars[16];
};

static void
record_ssbo_access(struct nir_refl *r, const nir_src *slot_src, unsigned bit_size)
{
    if (!nir_src_is_const(*slot_src)) return;
    uint32_t slot = (uint32_t)nir_src_as_uint(*slot_src);
    if (slot >= 32u || bit_size == 0u || bit_size > 32u) return;
    uint8_t eb = (uint8_t)(bit_size / 8u);
    if (eb != 1u && eb != 2u && eb != 4u) return;
    if (r->ssbo_elem_bytes[slot] == 0u || eb < r->ssbo_elem_bytes[slot]) {
        r->ssbo_elem_bytes[slot] = eb;
    }
}

static void
scan_nir_cf(struct exec_list *cf_list, struct nir_refl *r)
{
    foreach_list_typed(nir_cf_node, node, node, cf_list) {
        if (node->type == nir_cf_node_block) {
            nir_foreach_instr(instr, nir_cf_node_as_block(node)) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                switch (intr->intrinsic) {
                case nir_intrinsic_load_global:
                case nir_intrinsic_load_global_constant:
                case nir_intrinsic_store_global:
                case nir_intrinsic_global_atomic:
                case nir_intrinsic_global_atomic_swap:
                    r->has_global = true;
                    break;
                case nir_intrinsic_load_ssbo:
                    record_ssbo_access(r, &intr->src[0], intr->def.bit_size);
                    break;
                case nir_intrinsic_store_ssbo:
                    record_ssbo_access(r, &intr->src[1], intr->src[0].ssa->bit_size);
                    break;
                case nir_intrinsic_ssbo_atomic:
                case nir_intrinsic_ssbo_atomic_swap:
                    record_ssbo_access(r, &intr->src[0], intr->def.bit_size);
                    break;
                default: break;
                }
            }
        } else if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            scan_nir_cf(&nif->then_list, r);
            scan_nir_cf(&nif->else_list, r);
        } else if (node->type == nir_cf_node_loop) {
            r->has_loop = true;
            scan_nir_cf(&nir_cf_node_as_loop(node)->body, r);
        }
    }
}

static void
collect_nir_refl(const nir_shader *nir, struct nir_refl *r)
{
    memset(r, 0, sizeof(*r));
    r->rt0_comps = 4u;
    r->rt1_comps = 4u;
    r->num_ssbos = nir->info.num_ssbos;
    nir_function_impl *impl = nir_shader_get_entrypoint((nir_shader *)nir);
    if (impl) scan_nir_cf(&impl->body, r);

    nir_foreach_variable_with_modes(var, nir, nir_var_shader_in) {
        if (var->data.location < VARYING_SLOT_VAR0 || r->num_vars >= 16u) continue;
        uint32_t idx = r->num_vars++;
        snprintf(r->vars[idx].name, sizeof(r->vars[idx].name), "%s", var->name ? var->name : "v");
        uint32_t c = glsl_get_vector_elements(var->type);
        r->vars[idx].comps = (uint8_t)(c ? c : 1u);
        r->vars[idx].is_half = glsl_type_is_16bit(var->type) ? 1u : 0u;
        r->vars[idx].is_nopersp = (var->data.interpolation == INTERP_MODE_NOPERSPECTIVE) ? 1u : 0u;
        r->vars[idx].is_flat = (var->data.interpolation == INTERP_MODE_FLAT) ? 1u : 0u;
    }
    nir_foreach_variable_with_modes(var, nir, nir_var_shader_out) {
        const struct glsl_type *ot = glsl_without_array(var->type);
        uint32_t c = glsl_get_vector_elements(ot);
        if (c == 0u) c = 1u;
        if (var->data.location == FRAG_RESULT_DATA0) { r->has_rt0 = true; r->rt0_comps = c; }
        if (var->data.location == FRAG_RESULT_DATA1) { r->has_rt1 = true; r->rt1_comps = c; }
        if (glsl_type_is_integer(ot)) r->has_uint_rt = true;
    }
}

static void
print_air_nir_json(FILE *fp, const struct air_shader_info *info, const struct nir_refl *nr)
{
    fprintf(fp, "\"num_render_targets\":%u,\"fbfetch_targets\":%u,"
            "\"has_threadgroup_arg\":%s,\"threadgroup_bytes\":%u,"
            "\"num_ssbos\":%u,\"has_global\":%s,\"has_loop\":%s,"
            "\"has_rt0\":%s,\"has_rt1\":%s,\"rt0_comps\":%u,\"rt1_comps\":%u,\"has_uint_rt\":%s",
            info->num_render_targets, info->fbfetch_targets,
            info->has_threadgroup_arg ? "true" : "false", info->threadgroup_bytes,
            nr->num_ssbos, nr->has_global ? "true" : "false", nr->has_loop ? "true" : "false",
            nr->has_rt0 ? "true" : "false", nr->has_rt1 ? "true" : "false",
            nr->rt0_comps, nr->rt1_comps, nr->has_uint_rt ? "true" : "false");

    fputs(",\"varyings\":[", fp);
    for (uint32_t i = 0u; i < nr->num_vars; i++) {
        if (i) fputc(',', fp);
        fputs("{\"name\":", fp);
        print_json_str(fp, nr->vars[i].name);
        fprintf(fp, ",\"comps\":%u,\"is_half\":%s,\"is_nopersp\":%s,\"is_flat\":%s}",
                nr->vars[i].comps, nr->vars[i].is_half ? "true" : "false",
                nr->vars[i].is_nopersp ? "true" : "false", nr->vars[i].is_flat ? "true" : "false");
    }
    fputs("],\"resources\":[", fp);
    for (unsigned r = 0u; r < info->num_resources; r++) {
        const struct air_resource *ar = &info->resources[r];
        if (r) fputc(',', fp);
        fputs("{\"kind\":", fp);
        print_json_str(fp, res_kind_name(ar->kind));
        fprintf(fp, ",\"index\":%u,\"size\":%u,\"read\":%s,\"write\":%s,\"ir_write\":%s,"
                "\"inline_sampler\":%s,\"null_texture\":%s,\"argbuf_set\":%u,\"argbuf_id\":%u",
                ar->index, ar->size, ar->read ? "true" : "false", ar->write ? "true" : "false",
                ar->ir_write ? "true" : "false", ar->inline_sampler ? "true" : "false",
                ar->null_texture ? "true" : "false", ar->argbuf_set, ar->argbuf_id);
        if (ar->kind == AIR_RESOURCE_DEVICE_BUFFER) {
            uint8_t eb = (ar->index < 32u && nr->ssbo_elem_bytes[ar->index] != 0u)
                             ? nr->ssbo_elem_bytes[ar->index]
                             : 4u;
            fprintf(fp, ",\"elem_bytes\":%u", (unsigned)eb);
        }
        if (ar->inline_sampler) {
            fprintf(fp, ",\"sampler\":{\"mag\":%u,\"min\":%u,\"mip\":%u,\"addr_s\":%u,\"addr_t\":%u,\"pixel_coord\":%s}",
                    (unsigned)ar->sampler.mag_filter, (unsigned)ar->sampler.min_filter,
                    (unsigned)ar->sampler.mip_filter, (unsigned)ar->sampler.address[0],
                    (unsigned)ar->sampler.address[1], ar->sampler.pixel_coord ? "true" : "false");
        }
        fputs(",\"name\":", fp); print_json_str(fp, ar->name);
        fputs(",\"type_name\":", fp); print_json_str(fp, ar->type_name);
        fputc('}', fp);
    }
    fputc(']', fp);
}

static unsigned
fc_kind_of(const struct air_module *mod, unsigned idx, unsigned *bits, unsigned *comps)
{
    *bits = 32u;
    *comps = 1u;
    if (!mod) return M2A_MFC_UINT;
    for (unsigned i = 0u; i < mod->num_named_md; i++) {
        if (!mod->named_md[i].name || strcmp(mod->named_md[i].name, "air.function_constants") != 0)
            continue;
        for (unsigned j = 0u; j < mod->named_md[i].num_ops; j++) {
            const struct air_md *node = mod->named_md[i].ops[j];
            if (!node || node->kind != AIR_MD_NODE) continue;
            const char *tstr = NULL;
            for (unsigned k = 0u; k < node->num_ops; k++) {
                if (node->ops[k] && node->ops[k]->kind == AIR_MD_STRING) {
                    if (!tstr) tstr = air_md_string(node->ops[k]);
                } else if (node->ops[k] && node->ops[k]->kind == AIR_MD_VALUE) {
                    uint64_t val = 0ULL;
                    if (air_const_uint(node->ops[k]->value, &val) && (unsigned)val == idx) {
                        if (tstr) {
                            size_t tl = strlen(tstr);
                            *comps = (tl && tstr[tl - 1u] >= '2' && tstr[tl - 1u] <= '4')
                                         ? (unsigned)(tstr[tl - 1u] - '0') : 1u;
                            if (strstr(tstr, "bool"))   { *bits = 8u;  return M2A_MFC_BOOL; }
                            if (strstr(tstr, "half"))   { *bits = 16u; return M2A_MFC_HALF; }
                            if (strstr(tstr, "float"))  {
                                *bits = 32u;
                                return (*comps == 4u) ? M2A_MFC_FLOAT4 :
                                       (*comps == 2u) ? M2A_MFC_FLOAT2 : M2A_MFC_FLOAT;
                            }
                            if (strstr(tstr, "uint") && *comps == 4u) return M2A_MFC_UINT4;
                            if (strstr(tstr, "ushort")) { *bits = 16u; return M2A_MFC_USHORT; }
                            if (strstr(tstr, "uchar"))  { *bits = 8u;  return M2A_MFC_UCHAR; }
                        }
                        return M2A_MFC_UINT;
                    }
                }
            }
        }
    }
    return M2A_MFC_UINT;
}

static void
resolve_compile_target(uint32_t *out_gpu_id, uint32_t *out_chip_id)
{
    uint32_t gpu_id = M2A_DEFAULT_GPU_ID;
    uint32_t chip_id = M2A_DEFAULT_CHIP_ID;
    const char *env_gpu = getenv("M2A_COMPILE_GPU_ID");
    if (env_gpu && env_gpu[0]) {
        uint32_t v = (uint32_t)strtoul(env_gpu, NULL, 0);
        if (v > 0u) {
            gpu_id = v;
            if (v >= 840u)      chip_id = 0x44050a31u;
            else if (v >= 800u) chip_id = 0x44050000u;
        }
    }
    const char *env_chip = getenv("M2A_COMPILE_CHIP_ID");
    if (env_chip && env_chip[0]) {
        uint32_t c = (uint32_t)strtoul(env_chip, NULL, 0);
        if (c > 0u) chip_id = c;
    }
    *out_gpu_id = gpu_id;
    *out_chip_id = chip_id;
}

static int
cmd_inspect(const char *lib_path, const char *out_path)
{
    uint32_t gpu_id = M2A_DEFAULT_GPU_ID, chip_id = M2A_DEFAULT_CHIP_ID;
    resolve_compile_target(&gpu_id, &chip_id);
    struct m2a_compiler_ctx *cc = NULL;
    if (m2a_compiler_create(gpu_id, chip_id, NULL, &cc) != M2A_OK)
        return 1;
    struct loaded_lib lib;
    if (!open_metallib_file(lib_path, &lib)) {
        fprintf(stderr, "m2a_compile_cli: failed to open metallib %s\n", lib_path);
        m2a_compiler_destroy(cc);
        return 1;
    }
    FILE *fp = out_path ? fopen(out_path, "w") : stdout;
    if (!fp) {
        fprintf(stderr, "m2a_compile_cli: cannot open %s: %s\n", out_path, strerror(errno));
        close_metallib_file(&lib);
        m2a_compiler_destroy(cc);
        return 1;
    }

    fputs("{\"path\":", fp); print_json_str(fp, lib_path);
    fprintf(fp, ",\"version_major\":%u,\"version_minor\":%u,\"num_functions\":%u,\"functions\":[",
            lib.lib.version_major, lib.lib.version_minor, lib.lib.num_functions);

    for (unsigned i = 0u; i < lib.lib.num_functions; i++) {
        const struct air_metallib_function *fn = &lib.lib.functions[i];
        void *ctx = ralloc_context(NULL);
        const char *err = NULL;
        int st = air_module_stage(ctx, fn->bitcode, fn->bitcode_size, NULL, &err);
        struct air_constant_value *fc = NULL;
        unsigned nfc = air_module_function_constants(ctx, fn->bitcode, fn->bitcode_size, &fc);
        struct air_module *mod = nfc ? air_module_read(ctx, fn->bitcode, fn->bitcode_size, &err) : NULL;

        if (i) fputc(',', fp);
        fprintf(fp, "{\"index\":%u,\"name\":", i);
        print_json_str(fp, fn->name);
        fprintf(fp, ",\"type\":%d,\"type_name\":", fn->type);
        print_json_str(fp, air_metallib_type_name(fn->type));
        fputs(",\"stage\":", fp);
        print_json_str(fp, stage_name(st));
        fputs(",\"fcs\":[", fp);
        for (unsigned k = 0u; k < nfc; k++) {
            unsigned bits = 32u, comps = 1u;
            unsigned mt = fc_kind_of(mod, fc[k].index, &bits, &comps);
            if (k) fputc(',', fp);
            fprintf(fp, "{\"index\":%u,\"mfc_type\":%u,\"bits\":%u,\"comps\":%u}",
                    fc[k].index, mt, bits, comps);
            fc[k].supplied = true;
            fc[k].bits = 0ULL;
        }
        fputc(']', fp);

        if (st != MESA_SHADER_NONE && st != -1) {
            struct air_to_nir_options opts = { .constants = fc, .num_constants = nfc };
            struct air_shader_info info;
            memset(&info, 0, sizeof(info));
            const char *aerr = NULL;
            nir_shader *nir = air_to_nir(ctx, fn->bitcode, fn->bitcode_size, NULL, &opts,
                                         m2a_compiler_get_nir_options(cc), &info, &aerr);
            if (nir) {
                struct nir_refl nr;
                collect_nir_refl(nir, &nr);
                fputs(",\"air_ok\":true,\"air_error\":null,", fp);
                print_air_nir_json(fp, &info, &nr);
            } else {
                fputs(",\"air_ok\":false,\"air_error\":", fp);
                print_json_str(fp, aerr ? aerr : "air_to_nir failed");
            }
        } else {
            fputs(",\"air_ok\":false,\"air_error\":null", fp);
        }
        fputc('}', fp);
        ralloc_free(ctx);
    }
    fputs("]}\n", fp);
    if (out_path) fclose(fp);
    close_metallib_file(&lib);
    m2a_compiler_destroy(cc);
    return 0;
}

static uint8_t
mesa_var_to_a7xx(unsigned slot)
{
    if (slot == VARYING_SLOT_POS) return 0u;
    if (slot == VARYING_SLOT_PSIZ) return 1u;
    if (slot == VARYING_SLOT_LAYER) return 22u;
    if (slot >= VARYING_SLOT_VAR0) return (uint8_t)(2u + (slot - VARYING_SLOT_VAR0));
    if (slot == VARYING_SLOT_PNTC) return 17u;
    return (uint8_t)(2u + (slot & 0xfu));
}

static uint8_t
var_sysval_u8(const struct ir3_shader_variant *v, unsigned slot)
{
    uint32_t r = ir3_find_sysval_regid(v, slot);
    return VALIDREG(r) ? (uint8_t)(r & 0xffu) : 0xfcu;
}

static void
fill_pack_shader(struct m2a_pack_shader *sh, const struct ir3_shader_variant *v,
                 const nir_shader *nir, const char *label, uint32_t aligned_sz, uint64_t code_off)
{
    memset(sh, 0, sizeof(*sh));
    snprintf(sh->name, sizeof(sh->name), "%s", label);
    sh->stage = (nir->info.stage == MESA_SHADER_VERTEX) ? M2A_PACK_STAGE_VERTEX :
                (nir->info.stage == MESA_SHADER_FRAGMENT) ? M2A_PACK_STAGE_FRAGMENT :
                                                            M2A_PACK_STAGE_COMPUTE;
    sh->code_bytes = aligned_sz;
    sh->code_dwords = v->info.sizedwords;
    sh->instrlen = v->instrlen;
    sh->constlen = v->constlen;
    sh->pvtmem_bytes = v->pvtmem_size;
    sh->shared_bytes = v->shared_size;
    sh->branchstack = ir3_shader_branchstack_hw(v);
    sh->full_regs = v->info.max_reg >= 0 ? (uint32_t)(v->info.max_reg + 1) : 0u;
    sh->half_regs = v->info.max_half_reg >= 0 ? (uint32_t)(v->info.max_half_reg + 1) : 0u;
    for (unsigned i = 0u; i < 3u; i++) sh->local_size[i] = v->local_size[i];
    sh->num_ubos = nir->info.num_ubos;
    sh->num_ssbos = nir->info.num_ssbos;
    sh->num_images = nir->info.num_images;
    sh->num_textures = nir->info.num_textures;
    sh->num_samplers = v->num_samp >= 0 ? (uint32_t)v->num_samp : 0u;

    if (v->early_preamble)           sh->flags |= M2A_PSF_EARLY_PREAMBLE;
    if (v->fs.uses_fbfetch_output)   sh->flags |= M2A_PSF_USES_FBFETCH;
    if (v->dual_src_blend)           sh->flags |= M2A_PSF_DUAL_SRC_BLEND;
    if (v->writes_pos)               sh->flags |= M2A_PSF_WRITES_POS;
    if (v->writes_smask)             sh->flags |= M2A_PSF_WRITES_SMASK;
    if (v->writes_psize)             sh->flags |= M2A_PSF_WRITES_PSIZE;
    if (v->frag_face)                sh->flags |= M2A_PSF_FRAG_FACE;
    if (v->info.double_threadsize)   sh->flags |= M2A_PSF_DOUBLE_THREADSIZE;
    if (v->cs.force_linear_dispatch) sh->flags |= M2A_PSF_FORCE_LINEAR_DISPATCH;
    if (v->per_samp)                 sh->flags |= M2A_PSF_PER_SAMP;
    if (v->prefetch_end_of_quad)     sh->flags |= M2A_PSF_PREFETCH_EOQ;
    if (v->pvtmem_per_wave)          sh->flags |= M2A_PSF_PVTMEM_PER_WAVE;
    if (v->need_full_quad)           sh->flags |= M2A_PSF_NEED_FULL_QUAD;
    if (v->need_pixlod)              sh->flags |= M2A_PSF_NEED_PIXLOD;

    sh->fragcoord_compmask = v->fragcoord_compmask;
    sh->vertexid_regid = var_sysval_u8(v, SYSTEM_VALUE_VERTEX_ID);
    if (sh->vertexid_regid == 0xfcu)
        sh->vertexid_regid = var_sysval_u8(v, SYSTEM_VALUE_VERTEX_ID_ZERO_BASE);
    sh->instanceid_regid = var_sysval_u8(v, SYSTEM_VALUE_INSTANCE_ID);
    sh->local_id_regid = var_sysval_u8(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
    sh->linear_local_id_regid = 0xfcu;
    sh->workgroup_id_regid = var_sysval_u8(v, SYSTEM_VALUE_WORKGROUP_ID);
    sh->workgroup_size_regid = 0xfcu;
    sh->workgroup_offset_regid = 0xfcu;
    sh->coord_regid = var_sysval_u8(v, SYSTEM_VALUE_FRAG_COORD);
    sh->zwcoord_regid = (sh->coord_regid != 0xfcu) ? (uint8_t)(sh->coord_regid + 2u) : 0xfcu;
    sh->face_regid = var_sysval_u8(v, SYSTEM_VALUE_FRONT_FACE);
    sh->samp_id_regid = var_sysval_u8(v, SYSTEM_VALUE_SAMPLE_ID);
    sh->smask_in_regid = var_sysval_u8(v, SYSTEM_VALUE_SAMPLE_MASK_IN);
    uint32_t pz = ir3_find_output_regid(v, FRAG_RESULT_DEPTH);
    sh->posz_regid = VALIDREG(pz) ? (uint8_t)(pz & 0xffu) : 0xfcu;
    /* Match a7xx_fs_desc.ij_regid order: persp_pix, persp_cent, persp_samp,
     * linear_pix, linear_cent, linear_samp, center_rhw. */
    static const gl_system_value ij_sysvals[7] = {
        SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL,
        SYSTEM_VALUE_BARYCENTRIC_PERSP_CENTROID,
        SYSTEM_VALUE_BARYCENTRIC_PERSP_SAMPLE,
        SYSTEM_VALUE_BARYCENTRIC_LINEAR_PIXEL,
        SYSTEM_VALUE_BARYCENTRIC_LINEAR_CENTROID,
        SYSTEM_VALUE_BARYCENTRIC_LINEAR_SAMPLE,
        SYSTEM_VALUE_BARYCENTRIC_PERSP_CENTER_RHW,
    };
    for (unsigned i = 0u; i < 7u; i++)
        sh->ij_regid[i] = var_sysval_u8(v, ij_sysvals[i]);
    for (unsigned m = 0u; m < 8u; m++) {
        int oi = ir3_find_output(v, (gl_varying_slot)(FRAG_RESULT_DATA0 + m));
        if (oi >= 0 && v->outputs[oi].half) sh->mrt_half_mask |= (uint8_t)(1u << m);
    }

    sh->total_in = v->total_in;
    uint32_t in_n = v->inputs_count < M2A_PACK_MAX_IO ? v->inputs_count : M2A_PACK_MAX_IO;
    sh->inputs_count = in_n;
    for (uint32_t i = 0u; i < in_n; i++) {
        uint8_t slot_val = (uint8_t)v->inputs[i].slot;
        if (sh->stage == M2A_PACK_STAGE_VERTEX && !v->inputs[i].sysval)
            slot_val = (uint8_t)(v->inputs[i].slot >= VERT_ATTRIB_GENERIC0
                                     ? v->inputs[i].slot - VERT_ATTRIB_GENERIC0 : v->inputs[i].slot);
        else if (sh->stage == M2A_PACK_STAGE_FRAGMENT && !v->inputs[i].sysval)
            slot_val = mesa_var_to_a7xx(v->inputs[i].slot);
        sh->inputs[i] = (struct m2a_pack_io){
            .slot = slot_val, .regid = v->inputs[i].regid, .inloc = v->inputs[i].inloc,
            .compmask = v->inputs[i].compmask, .half = v->inputs[i].half ? 1u : 0u,
            .flat = v->inputs[i].flat ? 1u : 0u, .sysval = v->inputs[i].sysval ? 1u : 0u,
            .bary = v->inputs[i].bary ? 1u : 0u,
        };
    }

    uint32_t out_n = v->outputs_count < M2A_PACK_MAX_IO ? v->outputs_count : M2A_PACK_MAX_IO;
    sh->outputs_count = out_n;
    for (uint32_t i = 0u; i < out_n; i++) {
        uint8_t slot_val = 0xffu;
        if (sh->stage == M2A_PACK_STAGE_VERTEX)
            slot_val = mesa_var_to_a7xx(v->outputs[i].slot);
        else if (sh->stage == M2A_PACK_STAGE_FRAGMENT &&
                 v->outputs[i].slot >= FRAG_RESULT_DATA0 &&
                 v->outputs[i].slot < FRAG_RESULT_DATA0 + 8u)
            slot_val = (uint8_t)(v->outputs[i].slot - FRAG_RESULT_DATA0);
        sh->outputs[i] = (struct m2a_pack_io){
            .slot = slot_val, .regid = v->outputs[i].regid,
            .compmask = (uint8_t)(v->outputs[i].aliased_components ? v->outputs[i].aliased_components : 0xfu),
            .half = v->outputs[i].half ? 1u : 0u, .bary = (uint8_t)v->outputs[i].aliased_components,
        };
    }

    uint32_t pn = v->num_sampler_prefetch < M2A_PACK_MAX_PREFETCH ? v->num_sampler_prefetch : M2A_PACK_MAX_PREFETCH;
    sh->num_sampler_prefetch = pn;
    for (uint32_t i = 0u; i < pn; i++) {
        const struct ir3_sampler_prefetch *pf = &v->sampler_prefetch[i];
        sh->prefetches[i] = (struct m2a_pack_prefetch){
            .src = pf->src, .samp_id = pf->samp_id, .tex_id = pf->tex_id, .dst = pf->dst,
            .wrmask = pf->wrmask, .half_precision = pf->half_precision ? 1u : 0u,
            .bindless = pf->bindless ? 1u : 0u, .samp_bindless_id = (uint16_t)pf->samp_bindless_id,
            .tex_bindless_id = (uint16_t)pf->tex_bindless_id,
        };
    }

    sh->consts_ubo_idx = v->const_state->consts_ubo.idx;
    sh->constant_data_offset = v->info.constant_data_offset;
    sh->constant_data_size = v->constant_data_size;
    sh->driver_params_ubo_idx = v->const_state->driver_params_ubo.idx;
    sh->driver_params_ubo_size = v->const_state->driver_params_ubo.size;
    sh->num_driver_params = v->const_state->num_driver_params;
    sh->driver_params_dst_vec4 = v->const_state->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
    sh->imm_dst_vec4 = v->const_state->allocs.max_const_offset_vec4;
    if (!v->compiler->load_shader_consts_via_preamble && v->const_state->immediates_count > 0u) {
        uint32_t ic = v->const_state->immediates_count < M2A_PACK_MAX_IMMS
                          ? v->const_state->immediates_count : M2A_PACK_MAX_IMMS;
        sh->imm_dwords = ic;
        memcpy(sh->immediates, v->const_state->immediates, ic * sizeof(uint32_t));
    }
    sh->code_payload_off = code_off;
}

/* Minimal JSON cursor for compile manifest parsing */
struct jcur { const char *p, *end; };
static void j_ws(struct jcur *j) {
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}
static bool j_ch(struct jcur *j, char ch) {
    j_ws(j);
    if (j->p < j->end && *j->p == ch) { j->p++; return true; }
    return false;
}
static bool j_str(struct jcur *j, char *out, size_t cap) {
    j_ws(j);
    if (j->p >= j->end || *j->p != '"') return false;
    j->p++;
    size_t n = 0u;
    while (j->p < j->end && *j->p != '"') {
        char c = *j->p++;
        if (c == '\\' && j->p < j->end) {
            char e = *j->p++;
            c = (e == 'n') ? '\n' : (e == 'r') ? '\r' : (e == 't') ? '\t' : e;
        }
        if (out && n + 1u < cap) out[n++] = c;
    }
    if (j->p >= j->end || *j->p != '"') return false;
    j->p++;
    if (out && cap) out[n] = '\0';
    return true;
}
static bool j_u64(struct jcur *j, uint64_t *out) {
    j_ws(j);
    if (j->p >= j->end || (!isdigit((unsigned char)*j->p) && *j->p != '-')) return false;
    char *ep = NULL;
    *out = (*j->p == '-') ? (uint64_t)strtoll(j->p, &ep, 10) : strtoull(j->p, &ep, 10);
    if (ep == j->p) return false;
    j->p = ep;
    return true;
}
static bool j_bool(struct jcur *j, bool *out) {
    j_ws(j);
    if (j->p + 4 <= j->end && memcmp(j->p, "true", 4) == 0) { j->p += 4; *out = true; return true; }
    if (j->p + 5 <= j->end && memcmp(j->p, "false", 5) == 0) { j->p += 5; *out = false; return true; }
    return false;
}
static bool j_skip(struct jcur *j) {
    j_ws(j);
    if (j->p >= j->end) return false;
    if (*j->p == '"') return j_str(j, NULL, 0u);
    if (*j->p == '{' || *j->p == '[') {
        char close_c = (*j->p == '{') ? '}' : ']';
        j->p++;
        if (j_ch(j, close_c)) return true;
        for (;;) {
            if (close_c == '}') {
                if (!j_str(j, NULL, 0u) || !j_ch(j, ':')) return false;
            }
            if (!j_skip(j)) return false;
            if (j_ch(j, close_c)) return true;
            if (!j_ch(j, ',')) return false;
        }
    }
    while (j->p < j->end && !strchr(",}] \t\r\n", *j->p)) j->p++;
    return true;
}

struct manifest_item {
    char metallib[512];
    char fn[128];
    char label[128];
    bool optional;
    uint32_t num_fcs;
    struct air_constant_value fcs[M2A_PACK_MAX_FCS];
};

static bool
parse_manifest(const char *buf, size_t len, struct manifest_item **out_items, uint32_t *out_n)
{
    struct jcur j = { buf, buf + len };
    if (!j_ch(&j, '{')) return false;
    struct manifest_item *items = NULL;
    uint32_t n = 0u, cap = 0u;
    while (!j_ch(&j, '}')) {
        char key[64];
        if (!j_str(&j, key, sizeof(key)) || !j_ch(&j, ':')) { free(items); return false; }
        if (strcmp(key, "shaders") == 0) {
            if (!j_ch(&j, '[')) { free(items); return false; }
            if (!j_ch(&j, ']')) {
                for (;;) {
                    if (!j_ch(&j, '{')) { free(items); return false; }
                    if (n == cap) {
                        cap = cap ? cap * 2u : 64u;
                        items = realloc(items, (size_t)cap * sizeof(*items));
                    }
                    struct manifest_item *it = &items[n++];
                    memset(it, 0, sizeof(*it));
                    while (!j_ch(&j, '}')) {
                        char sk[64];
                        if (!j_str(&j, sk, sizeof(sk)) || !j_ch(&j, ':')) { free(items); return false; }
                        if (strcmp(sk, "metallib") == 0) { if (!j_str(&j, it->metallib, sizeof(it->metallib))) { free(items); return false; } }
                        else if (strcmp(sk, "fn") == 0) { if (!j_str(&j, it->fn, sizeof(it->fn))) { free(items); return false; } }
                        else if (strcmp(sk, "label") == 0) { if (!j_str(&j, it->label, sizeof(it->label))) { free(items); return false; } }
                        else if (strcmp(sk, "optional") == 0) { if (!j_bool(&j, &it->optional)) { free(items); return false; } }
                        else if (strcmp(sk, "fcs") == 0) {
                            if (!j_ch(&j, '[')) { free(items); return false; }
                            if (!j_ch(&j, ']')) {
                                for (;;) {
                                    if (!j_ch(&j, '{')) { free(items); return false; }
                                    struct air_constant_value fc = {0};
                                    fc.supplied = true;
                                    while (!j_ch(&j, '}')) {
                                        char fk[32];
                                        if (!j_str(&j, fk, sizeof(fk)) || !j_ch(&j, ':')) { free(items); return false; }
                                        uint64_t uv = 0ULL; bool bv = true;
                                        if (strcmp(fk, "index") == 0 && j_u64(&j, &uv)) fc.index = (unsigned)uv;
                                        else if ((strcmp(fk, "bits_lo") == 0 || strcmp(fk, "bits") == 0) && j_u64(&j, &uv)) fc.bits = uv;
                                        else if (strcmp(fk, "bits_hi") == 0 && j_u64(&j, &uv)) fc.bits_hi = uv;
                                        else if (strcmp(fk, "supplied") == 0 && j_bool(&j, &bv)) fc.supplied = bv;
                                        else if (!j_skip(&j)) { free(items); return false; }
                                        j_ch(&j, ',');
                                    }
                                    if (it->num_fcs < M2A_PACK_MAX_FCS) it->fcs[it->num_fcs++] = fc;
                                    if (j_ch(&j, ']')) break;
                                    if (!j_ch(&j, ',')) { free(items); return false; }
                                }
                            }
                        } else if (!j_skip(&j)) { free(items); return false; }
                        j_ch(&j, ',');
                    }
                    if (!it->label[0]) snprintf(it->label, sizeof(it->label), "%s", it->fn);
                    if (j_ch(&j, ']')) break;
                    if (!j_ch(&j, ',')) { free(items); return false; }
                }
            }
        } else if (!j_skip(&j)) { free(items); return false; }
        j_ch(&j, ',');
    }
    *out_items = items;
    *out_n = n;
    return true;
}

static int
cmd_compile_manifest(const char *manifest_path, const char *out_bin_path, const char *meta_path)
{
    size_t msz = 0u;
    void *mmap_ptr = map_file_ro(manifest_path, &msz);
    if (!mmap_ptr) {
        fprintf(stderr, "m2a_compile_cli: cannot read manifest %s\n", manifest_path);
        return 1;
    }
    struct manifest_item *items = NULL;
    uint32_t num_items = 0u;
    bool pok = parse_manifest((const char *)mmap_ptr, msz, &items, &num_items);
    munmap(mmap_ptr, msz);
    if (!pok) {
        fprintf(stderr, "m2a_compile_cli: invalid JSON manifest %s\n", manifest_path);
        return 1;
    }

    uint32_t gpu_id = M2A_DEFAULT_GPU_ID, chip_id = M2A_DEFAULT_CHIP_ID;
    resolve_compile_target(&gpu_id, &chip_id);
    struct m2a_compiler_ctx *cc = NULL;
    if (m2a_compiler_create(gpu_id, chip_id, NULL, &cc) != M2A_OK) {
        free(items);
        return 1;
    }

    FILE *mfp = meta_path ? fopen(meta_path, "w") : stdout;
    if (!mfp) {
        fprintf(stderr, "m2a_compile_cli: cannot open %s: %s\n", meta_path, strerror(errno));
        m2a_compiler_destroy(cc);
        free(items);
        return 1;
    }

    struct m2a_pack_shader *shaders = calloc(num_items ? num_items : 1u, sizeof(*shaders));
    uint8_t *payload = NULL;
    uint64_t payload_sz = 0ULL, payload_cap = 0ULL;
    struct loaded_lib cache[8];
    memset(cache, 0, sizeof(cache));
    uint32_t cache_cnt = 0u;
    int rc = 0;

    fputs("{\"shaders\":[", mfp);
    for (uint32_t idx = 0u; idx < num_items; idx++) {
        const struct manifest_item *it = &items[idx];
        struct loaded_lib *lib = NULL;
        for (uint32_t c = 0u; c < cache_cnt; c++) {
            if (strcmp(cache[c].path, it->metallib) == 0) { lib = &cache[c]; break; }
        }
        if (!lib) {
            uint32_t slot = (cache_cnt < 8u) ? cache_cnt++ : (idx & 7u);
            if (cache[slot].path) close_metallib_file(&cache[slot]);
            if (!open_metallib_file(it->metallib, &cache[slot])) {
                fprintf(stderr, "m2a_compile_cli: cannot open metallib %s\n", it->metallib);
                rc = 1;
                break;
            }
            lib = &cache[slot];
        }

        const struct air_metallib_function *fn = NULL;
        for (unsigned fi = 0u; fi < lib->lib.num_functions; fi++) {
            if (strcmp(lib->lib.functions[fi].name, it->fn) == 0) {
                fn = &lib->lib.functions[fi];
                break;
            }
        }

        if (idx) fputc(',', mfp);
        fprintf(mfp, "{\"index\":%u,\"label\":", idx);
        print_json_str(mfp, it->label);

        if (!fn) {
            if (!it->optional) { rc = 1; fprintf(stderr, "m2a_compile_cli: fn %s missing\n", it->fn); break; }
            fputs(",\"ok\":false,\"error\":\"function not found\"}", mfp);
            continue;
        }

        void *ctx = ralloc_context(NULL);
        const char *air_err = NULL;
        struct air_to_nir_options aopts = { .constants = it->fcs, .num_constants = it->num_fcs };
        struct air_shader_info info;
        memset(&info, 0, sizeof(info));
        nir_shader *nir = air_to_nir(ctx, fn->bitcode, fn->bitcode_size, NULL, &aopts,
                                     m2a_compiler_get_nir_options(cc), &info, &air_err);
        if (!nir) {
            if (!it->optional) {
                fprintf(stderr, "m2a_compile_cli: air_to_nir failed for %s: %s\n",
                        it->label, air_err ? air_err : "unknown");
                ralloc_free(ctx); rc = 1; break;
            }
            fputs(",\"ok\":false,\"error\":", mfp);
            print_json_str(mfp, air_err ? air_err : "air_to_nir failed");
            fputc('}', mfp);
            ralloc_free(ctx);
            continue;
        }

        struct nir_refl nr;
        collect_nir_refl(nir, &nr);
        fputs(",\"ok\":true,\"stage\":", mfp);
        print_json_str(mfp, stage_name((int)nir->info.stage));
        fputc(',', mfp);
        print_air_nir_json(mfp, &info, &nr);

        char cerr[256] = {0};
        struct ir3_shader_variant *v = NULL;
        if (m2a_ir3_compile_variant(cc, ctx, nir, it->label, &v, cerr, sizeof(cerr)) != M2A_OK) {
            if (!it->optional) {
                fprintf(stderr, "m2a_compile_cli: compile failed for %s: %s\n", it->label, cerr);
                ralloc_free(ctx); rc = 1; break;
            }
            fputs(",\"compiled\":false,\"error\":", mfp);
            print_json_str(mfp, cerr);
            fputc('}', mfp);
            ralloc_free(ctx);
            continue;
        }

        uint32_t aligned_sz = (uint32_t)(((uint64_t)v->info.size + 127ULL) & ~127ULL);
        uint64_t code_off = (payload_sz + 127ULL) & ~127ULL;
        uint64_t need = code_off + (uint64_t)aligned_sz;
        if (need > payload_cap) {
            uint64_t ncap = payload_cap ? payload_cap * 2ULL : (256ULL * 1024ULL);
            while (ncap < need) ncap *= 2ULL;
            payload = realloc(payload, (size_t)ncap);
            payload_cap = ncap;
        }
        if (code_off > payload_sz) memset(payload + payload_sz, 0, (size_t)(code_off - payload_sz));
        memset(payload + code_off, 0, aligned_sz);
        memcpy(payload + code_off, v->bin, v->info.size);
        payload_sz = need;

        fill_pack_shader(&shaders[idx], v, nir, it->label, aligned_sz, code_off);
        fprintf(mfp, ",\"compiled\":true,\"code_offset\":%" PRIu64 ",\"code_bytes\":%u}",
                code_off, aligned_sz);
        ralloc_free(ctx);
    }
    fputs("]}\n", mfp);
    if (meta_path) fclose(mfp);

    if (rc == 0) {
        uint64_t hdr_sz = 16ULL;
        uint64_t tbl_sz = (uint64_t)num_items * sizeof(struct m2a_pack_shader);
        uint64_t pl_off = (hdr_sz + tbl_sz + 127ULL) & ~127ULL;
        uint32_t hdr[4] = { M2A_CBLOB_MAGIC, M2A_CBLOB_VERSION, num_items, (uint32_t)pl_off };
        FILE *ofp = fopen(out_bin_path, "wb");
        if (!ofp) {
            fprintf(stderr, "m2a_compile_cli: cannot write %s: %s\n", out_bin_path, strerror(errno));
            rc = 1;
        } else {
            fwrite(hdr, sizeof(hdr), 1u, ofp);
            if (tbl_sz) fwrite(shaders, sizeof(*shaders), num_items, ofp);
            if (pl_off > hdr_sz + tbl_sz) {
                uint8_t zeros[128] = {0};
                fwrite(zeros, 1u, (size_t)(pl_off - (hdr_sz + tbl_sz)), ofp);
            }
            if (payload_sz) fwrite(payload, 1u, (size_t)payload_sz, ofp);
            fclose(ofp);
        }
    }

    for (uint32_t c = 0u; c < cache_cnt; c++) close_metallib_file(&cache[c]);
    free(payload);
    free(shaders);
    m2a_compiler_destroy(cc);
    free(items);
    return rc;
}

#endif /* M2A_ENABLE_COMPILER */

static void
print_usage(void)
{
    fprintf(stderr,
            "usage: m2a_compile_cli --inspect <metallib> [--out <json>]\n"
            "       m2a_compile_cli --compile-manifest <manifest.json> --out <out.bin> [--meta-out <json>]\n"
            "       m2a_compile_cli --dump <pack>\n");
}

int
main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_usage();
        return (argc >= 2) ? 0 : 2;
    }
    if (strcmp(argv[1], "--dump") == 0 && argc >= 3) {
        return cmd_dump_pack(argv[2]);
    }
#ifdef M2A_ENABLE_COMPILER
    if (strcmp(argv[1], "--inspect") == 0 && argc >= 3) {
        const char *out_p = NULL;
        for (int i = 3; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--out") == 0) out_p = argv[++i];
        }
        return cmd_inspect(argv[2], out_p);
    }
    if (strcmp(argv[1], "--compile-manifest") == 0 && argc >= 3) {
        const char *out_p = NULL, *meta_p = NULL;
        for (int i = 3; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--out") == 0) out_p = argv[++i];
            else if (strcmp(argv[i], "--meta-out") == 0) meta_p = argv[++i];
        }
        if (!out_p) {
            fprintf(stderr, "m2a_compile_cli: --compile-manifest requires --out <out.bin>\n");
            return 2;
        }
        return cmd_compile_manifest(argv[2], out_p, meta_p);
    }
#else
    if (strcmp(argv[1], "--inspect") == 0 || strcmp(argv[1], "--compile-manifest") == 0) {
        fprintf(stderr, "m2a_compile_cli: built without M2A_ENABLE_COMPILER\n");
        return 2;
    }
#endif
    print_usage();
    return 2;
}
