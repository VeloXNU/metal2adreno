#include "m2a/m2a_compiler.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "util/blake3/blake3.h"

#define M2A_CACHE_MAGIC           0x3241434Du /* "M2AC" */
#define M2A_CACHE_FORMAT_VER      7u
#define M2A_CACHE_MAX_ENTRY_BYTES (16u * 1024u * 1024u)

struct m2a_cache_hdr {
    uint32_t magic;
    uint32_t format_ver;
    uint32_t abi_version;
    uint32_t gpu_id;
    uint32_t chip_id;
    uint32_t stage;

    uint32_t code_bytes;
    uint32_t code_dwords;
    uint32_t instrlen;
    uint32_t constlen;
    uint32_t pvtmem_bytes;
    uint32_t shared_bytes;
    uint32_t branchstack;

    uint32_t full_regs;
    uint32_t half_regs;
    uint32_t flags;
    uint32_t fbfetch_mrt_mask;
    uint32_t local_size[3];

    uint32_t num_ubos;
    uint32_t num_ssbos;
    uint32_t num_images;
    uint32_t num_textures;
    uint32_t num_samplers;

    uint32_t inputs_count;
    uint32_t outputs_count;
    uint32_t num_ubo_ranges;
    int32_t  consts_ubo_idx;
    uint32_t constant_data_offset;
    uint32_t constant_data_size;
    uint32_t has_extra_cdata;
    int32_t  driver_params_ubo_idx;
    uint32_t driver_params_ubo_size;
    uint32_t num_driver_params;
    uint32_t driver_params_dst_vec4;
    uint32_t immediates_dst_vec4;
    uint32_t immediate_dwords;
    uint32_t immediates[M2A_MAX_IMMEDIATES];
    uint32_t prefetch_count;
    struct m2a_shader_prefetch prefetches[M2A_MAX_SAMPLER_PREFETCH];
    int32_t  null_texture_index;
    uint32_t inline_sampler_count;
    struct m2a_inline_sampler inline_samplers[M2A_MAX_INLINE_SAMPLERS];
    uint64_t payload_bytes;

    uint8_t  blake3_256[32];
};

enum {
    M2A_CACHE_FLAG_EARLY_PREAMBLE       = 1u << 0,
    M2A_CACHE_FLAG_USES_FBFETCH         = 1u << 1,
    M2A_CACHE_FLAG_DUAL_SRC_BLEND       = 1u << 2,
    M2A_CACHE_FLAG_WRITES_POS           = 1u << 3,
    M2A_CACHE_FLAG_WRITES_SMASK         = 1u << 4,
    M2A_CACHE_FLAG_WRITES_PSIZE         = 1u << 5,
    M2A_CACHE_FLAG_FRAG_FACE            = 1u << 6,
    M2A_CACHE_FLAG_PVTMEM_PER_WAVE      = 1u << 7,
    M2A_CACHE_FLAG_NEED_FULL_QUAD       = 1u << 16,
    M2A_CACHE_FLAG_NEED_PIXLOD          = 1u << 17,
    M2A_CACHE_FLAG_PREFETCH_END_OF_QUAD = 1u << 18,
    M2A_CACHE_FLAG_BINDLESS_TEX         = 1u << 19,
    M2A_CACHE_FLAG_BINDLESS_SAMP        = 1u << 20,
    M2A_CACHE_FLAG_BINDLESS_IBO         = 1u << 21,
    M2A_CACHE_FLAG_BINDLESS_UBO         = 1u << 22,
    M2A_CACHE_FLAG_DOUBLE_THREADSIZE    = 1u << 23,
    M2A_CACHE_FLAG_FORCE_LINEAR_DISP    = 1u << 24,
    M2A_CACHE_FLAG_PER_SAMP             = 1u << 25,
    M2A_CACHE_FLAG_HAS_KILL             = 1u << 26,
    M2A_CACHE_FLAG_NO_EARLYZ            = 1u << 27,
    M2A_CACHE_FLAG_EARLY_FRAG_TESTS     = 1u << 28,
    M2A_CACHE_FLAG_WRITES_STENCILREF    = 1u << 29,
};

static uint32_t
pack_flags(const struct m2a_shader_bin *bin)
{
    uint32_t f = ((uint32_t)bin->fragcoord_compmask & 0xffu) << 8;
    if (bin->early_preamble)        { f |= M2A_CACHE_FLAG_EARLY_PREAMBLE; }
    if (bin->uses_fbfetch)          { f |= M2A_CACHE_FLAG_USES_FBFETCH; }
    if (bin->dual_src_blend)        { f |= M2A_CACHE_FLAG_DUAL_SRC_BLEND; }
    if (bin->writes_pos)            { f |= M2A_CACHE_FLAG_WRITES_POS; }
    if (bin->writes_smask)          { f |= M2A_CACHE_FLAG_WRITES_SMASK; }
    if (bin->writes_psize)          { f |= M2A_CACHE_FLAG_WRITES_PSIZE; }
    if (bin->frag_face)             { f |= M2A_CACHE_FLAG_FRAG_FACE; }
    if (bin->pvtmem_per_wave)       { f |= M2A_CACHE_FLAG_PVTMEM_PER_WAVE; }
    if (bin->need_full_quad)        { f |= M2A_CACHE_FLAG_NEED_FULL_QUAD; }
    if (bin->need_pixlod)           { f |= M2A_CACHE_FLAG_NEED_PIXLOD; }
    if (bin->prefetch_end_of_quad)  { f |= M2A_CACHE_FLAG_PREFETCH_END_OF_QUAD; }
    if (bin->bindless_tex)          { f |= M2A_CACHE_FLAG_BINDLESS_TEX; }
    if (bin->bindless_samp)         { f |= M2A_CACHE_FLAG_BINDLESS_SAMP; }
    if (bin->bindless_ibo)          { f |= M2A_CACHE_FLAG_BINDLESS_IBO; }
    if (bin->bindless_ubo)          { f |= M2A_CACHE_FLAG_BINDLESS_UBO; }
    if (bin->double_threadsize)     { f |= M2A_CACHE_FLAG_DOUBLE_THREADSIZE; }
    if (bin->force_linear_dispatch) { f |= M2A_CACHE_FLAG_FORCE_LINEAR_DISP; }
    if (bin->per_samp)              { f |= M2A_CACHE_FLAG_PER_SAMP; }
    if (bin->has_kill)              { f |= M2A_CACHE_FLAG_HAS_KILL; }
    if (bin->no_earlyz)             { f |= M2A_CACHE_FLAG_NO_EARLYZ; }
    if (bin->early_fragment_tests)  { f |= M2A_CACHE_FLAG_EARLY_FRAG_TESTS; }
    if (bin->writes_stencilref)     { f |= M2A_CACHE_FLAG_WRITES_STENCILREF; }
    return f;
}

static bool
ct_digest_eq(const uint8_t a[32], const uint8_t b[32])
{
    volatile uint8_t diff = 0u;
    for (size_t i = 0u; i < 32u; i++) {
        diff = (uint8_t)(diff | (uint8_t)(a[i] ^ b[i]));
    }
    return diff == 0u;
}

static void
compute_entry_blake3(const struct m2a_cache_hdr *hdr,
                     const uint8_t *payload,
                     size_t payload_len,
                     uint8_t out_digest[32])
{
    struct m2a_cache_hdr zeroed = *hdr;
    memset(zeroed.blake3_256, 0, sizeof(zeroed.blake3_256));

    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, &zeroed, sizeof(zeroed));
    if (payload && payload_len > 0u) {
        blake3_hasher_update(&hasher, payload, payload_len);
    }
    blake3_hasher_finalize(&hasher, out_digest, 32u);
}

static bool
is_sandbox_deny_errno(int err)
{
    return err == EACCES || err == EPERM || err == EROFS;
}

static m2a_status_t
open_secure_cache_dir(const char *cache_dir, int *out_dir_fd)
{
    if (!cache_dir || cache_dir[0] == '\0' || !out_dir_fd) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_dir_fd = -1;

    int fd = open(cache_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return is_sandbox_deny_errno(errno) ? M2A_ERR_UNSUPPORTED : M2A_ERR_IO;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return M2A_ERR_IO;
    }
    if (!S_ISDIR(st.st_mode)) {
        close(fd);
        return M2A_ERR_BAD_HANDLE;
    }

    /* ADR-005: strict owner == uid/euid and mode exactly 0700 (no group/other perms). */
    uid_t uid = getuid();
    uid_t euid = geteuid();
    if (st.st_uid != uid || st.st_uid != euid || (st.st_mode & 07777u) != 0700u) {
        close(fd);
        return M2A_ERR_BAD_HANDLE;
    }

    *out_dir_fd = fd;
    return M2A_OK;
}

static void
format_digest_hex(const uint8_t digest[32], char out_hex[65])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; i++) {
        out_hex[i * 2u]       = hex[(digest[i] >> 4u) & 0xfu];
        out_hex[i * 2u + 1u]  = hex[digest[i] & 0xfu];
    }
    out_hex[64] = '\0';
}

static m2a_status_t
write_all_fd(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return M2A_ERR_IO;
        }
        if (n == 0) {
            return M2A_ERR_IO;
        }
        off += (size_t)n;
    }
    return M2A_OK;
}

m2a_status_t
m2a_shader_cache_compute_digest(const void *air_bytes,
                                size_t air_len,
                                const void *fc_bytes,
                                size_t fc_len,
                                uint32_t gpu_id,
                                uint32_t chip_id,
                                uint32_t abi_version,
                                uint8_t out_digest[32])
{
    if (!air_bytes || air_len == 0u || !out_digest) {
        return M2A_ERR_INVALID_ARG;
    }

    static const char domain[] = "m2a.shader_cache.v1";
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, domain, sizeof(domain));
    blake3_hasher_update(&hasher, &abi_version, sizeof(abi_version));
    blake3_hasher_update(&hasher, &gpu_id, sizeof(gpu_id));
    blake3_hasher_update(&hasher, &chip_id, sizeof(chip_id));
    uint64_t len64 = (uint64_t)air_len;
    blake3_hasher_update(&hasher, &len64, sizeof(len64));
    blake3_hasher_update(&hasher, air_bytes, air_len);
    uint64_t fc_len64 = (uint64_t)fc_len;
    blake3_hasher_update(&hasher, &fc_len64, sizeof(fc_len64));
    if (fc_bytes && fc_len > 0u) {
        blake3_hasher_update(&hasher, fc_bytes, fc_len);
    }
    blake3_hasher_finalize(&hasher, out_digest, 32u);
    return M2A_OK;
}

m2a_status_t
m2a_shader_cache_serialize(const struct m2a_shader_bin *bin,
                           uint32_t abi_version,
                           uint8_t **out_buf,
                           size_t *out_len)
{
    if (!bin || !bin->code || bin->code_bytes == 0u ||
        (bin->code_bytes % M2A_SHADER_ALIGN) != 0u ||
        bin->inputs_count > M2A_MAX_SHADER_IO ||
        bin->outputs_count > M2A_MAX_SHADER_IO ||
        bin->num_ubo_ranges > M2A_MAX_UBO_PUSH_RANGES ||
        bin->prefetch_count > M2A_MAX_SAMPLER_PREFETCH ||
        bin->inline_sampler_count > M2A_MAX_INLINE_SAMPLERS ||
        bin->immediate_dwords > M2A_MAX_IMMEDIATES ||
        !out_buf || !out_len) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    *out_len = 0u;

    uint64_t in_bytes    = (uint64_t)bin->inputs_count * sizeof(struct m2a_shader_io);
    uint64_t out_bytes   = (uint64_t)bin->outputs_count * sizeof(struct m2a_shader_io);
    uint64_t ubo_bytes   = (uint64_t)bin->num_ubo_ranges * sizeof(struct m2a_ubo_push_range);
    uint64_t extra_cdata = (bin->constant_data && bin->constant_data_size > 0u)
                               ? (uint64_t)bin->constant_data_size : 0ULL;

    uint64_t payload_bytes = 0u;
    if (!m2a_checked_add_u64(bin->code_bytes, in_bytes, &payload_bytes) ||
        !m2a_checked_add_u64(payload_bytes, out_bytes, &payload_bytes) ||
        !m2a_checked_add_u64(payload_bytes, ubo_bytes, &payload_bytes) ||
        !m2a_checked_add_u64(payload_bytes, extra_cdata, &payload_bytes)) {
        return M2A_ERR_OVERFLOW;
    }

    uint64_t total = 0u;
    if (!m2a_checked_add_u64(sizeof(struct m2a_cache_hdr), payload_bytes, &total) ||
        total > M2A_CACHE_MAX_ENTRY_BYTES) {
        return M2A_ERR_BOUNDS;
    }

    uint8_t *buf = calloc(1u, (size_t)total);
    if (!buf) {
        return M2A_ERR_NO_MEM;
    }

    struct m2a_cache_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic              = M2A_CACHE_MAGIC;
    hdr.format_ver         = (bin->gpu_id >= 800u) ? (M2A_CACHE_FORMAT_VER + 110u) : M2A_CACHE_FORMAT_VER;
    hdr.abi_version        = abi_version;
    hdr.gpu_id             = bin->gpu_id;
    hdr.chip_id            = bin->chip_id;
    hdr.stage              = (uint32_t)bin->stage;
    hdr.code_bytes         = bin->code_bytes;
    hdr.code_dwords        = bin->code_dwords;
    hdr.instrlen           = bin->instrlen;
    hdr.constlen           = bin->constlen;
    hdr.pvtmem_bytes       = bin->pvtmem_bytes;
    hdr.shared_bytes       = bin->shared_bytes;
    hdr.branchstack        = bin->branchstack;
    hdr.full_regs          = bin->full_regs;
    hdr.half_regs          = bin->half_regs;
    hdr.flags              = pack_flags(bin);
    hdr.fbfetch_mrt_mask   = bin->fbfetch_mrt_mask;
    hdr.local_size[0]      = bin->local_size[0];
    hdr.local_size[1]      = bin->local_size[1];
    hdr.local_size[2]      = bin->local_size[2];
    hdr.num_ubos           = bin->num_ubos;
    hdr.num_ssbos          = bin->num_ssbos;
    hdr.num_images         = bin->num_images;
    hdr.num_textures       = bin->num_textures;
    hdr.num_samplers       = bin->num_samplers;
    hdr.inputs_count          = bin->inputs_count;
    hdr.outputs_count         = bin->outputs_count;
    hdr.num_ubo_ranges        = bin->num_ubo_ranges;
    hdr.consts_ubo_idx        = bin->consts_ubo_idx;
    hdr.constant_data_offset  = bin->constant_data_offset;
    hdr.constant_data_size    = bin->constant_data_size;
    hdr.has_extra_cdata       = extra_cdata > 0ULL ? 1u : 0u;
    hdr.driver_params_ubo_idx = bin->driver_params_ubo_idx;
    hdr.driver_params_ubo_size = bin->driver_params_ubo_size;
    hdr.num_driver_params     = bin->num_driver_params;
    hdr.driver_params_dst_vec4 = bin->driver_params_dst_vec4;
    hdr.immediates_dst_vec4   = bin->immediates_dst_vec4;
    hdr.immediate_dwords      = bin->immediate_dwords;
    for (uint32_t i = 0u; i < hdr.immediate_dwords; i++) {
        hdr.immediates[i] = bin->immediates[i];
    }
    hdr.prefetch_count        = bin->prefetch_count;
    for (uint32_t i = 0u; i < hdr.prefetch_count; i++) {
        hdr.prefetches[i] = bin->prefetches[i];
    }
    hdr.null_texture_index    = bin->null_texture_index;
    hdr.inline_sampler_count  = bin->inline_sampler_count;
    for (uint32_t i = 0u; i < hdr.inline_sampler_count; i++) {
        hdr.inline_samplers[i] = bin->inline_samplers[i];
    }
    hdr.payload_bytes         = payload_bytes;

    uint8_t *payload = buf + sizeof(hdr);
    size_t off = 0u;
    memcpy(payload + off, bin->code, bin->code_bytes);
    off += bin->code_bytes;
    if (in_bytes > 0u) {
        memcpy(payload + off, bin->inputs, (size_t)in_bytes);
        off += (size_t)in_bytes;
    }
    if (out_bytes > 0u) {
        memcpy(payload + off, bin->outputs, (size_t)out_bytes);
        off += (size_t)out_bytes;
    }
    if (ubo_bytes > 0u) {
        memcpy(payload + off, bin->ubo_ranges, (size_t)ubo_bytes);
        off += (size_t)ubo_bytes;
    }
    if (extra_cdata > 0ULL) {
        memcpy(payload + off, bin->constant_data, (size_t)extra_cdata);
        off += (size_t)extra_cdata;
    }

    compute_entry_blake3(&hdr, payload, off, hdr.blake3_256);
    memcpy(buf, &hdr, sizeof(hdr));

    *out_buf = buf;
    *out_len = (size_t)total;
    return M2A_OK;
}

m2a_status_t
m2a_shader_cache_deserialize(const void *buf,
                             size_t len,
                             uint32_t expected_gpu_id,
                             uint32_t expected_chip_id,
                             uint32_t expected_abi_version,
                             const struct m2a_hw_limits *hw_limits,
                             struct m2a_shader_bin **out_bin)
{
    if (!buf || !hw_limits || !out_bin) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_bin = NULL;

    if (len < sizeof(struct m2a_cache_hdr) || len > M2A_CACHE_MAX_ENTRY_BYTES) {
        return M2A_ERR_BOUNDS;
    }

    struct m2a_cache_hdr hdr;
    memcpy(&hdr, buf, sizeof(hdr));

    const uint32_t expected_fmt_ver =
        (expected_gpu_id >= 800u) ? (M2A_CACHE_FORMAT_VER + 110u) : M2A_CACHE_FORMAT_VER;
    if (hdr.magic != M2A_CACHE_MAGIC ||
        hdr.format_ver != expected_fmt_ver ||
        hdr.abi_version != expected_abi_version ||
        hdr.gpu_id != expected_gpu_id ||
        hdr.chip_id != expected_chip_id) {
        return M2A_ERR_BAD_HANDLE;
    }

    if (hdr.stage != M2A_SHADER_STAGE_VERTEX &&
        hdr.stage != M2A_SHADER_STAGE_FRAGMENT &&
        hdr.stage != M2A_SHADER_STAGE_COMPUTE) {
        return M2A_ERR_BOUNDS;
    }

    if (hdr.inputs_count > M2A_MAX_SHADER_IO ||
        hdr.outputs_count > M2A_MAX_SHADER_IO ||
        hdr.num_ubo_ranges > M2A_MAX_UBO_PUSH_RANGES ||
        hdr.prefetch_count > M2A_MAX_SAMPLER_PREFETCH ||
        (hdr.gpu_id >= 800u && hdr.prefetch_count > 0u) ||
        hdr.inline_sampler_count > M2A_MAX_INLINE_SAMPLERS ||
        hdr.immediate_dwords > M2A_MAX_IMMEDIATES) {
        return M2A_ERR_BOUNDS;
    }

    /* Strict alignment & hardware limits check */
    if (hdr.code_bytes == 0u ||
        (hdr.code_bytes % M2A_SHADER_ALIGN) != 0u ||
        hdr.code_bytes > hw_limits->max_code_bytes ||
        (uint64_t)hdr.code_dwords * 4u > hdr.code_bytes ||
        hdr.instrlen > hw_limits->max_instrlen ||
        hdr.constlen > hw_limits->max_constlen ||
        hdr.pvtmem_bytes > hw_limits->max_pvtmem_bytes ||
        hdr.shared_bytes > hw_limits->max_shared_bytes) {
        return M2A_ERR_BOUNDS;
    }

    uint64_t in_bytes    = (uint64_t)hdr.inputs_count * sizeof(struct m2a_shader_io);
    uint64_t out_bytes   = (uint64_t)hdr.outputs_count * sizeof(struct m2a_shader_io);
    uint64_t ubo_bytes   = (uint64_t)hdr.num_ubo_ranges * sizeof(struct m2a_ubo_push_range);
    uint64_t extra_cdata = hdr.has_extra_cdata ? (uint64_t)hdr.constant_data_size : 0ULL;

    uint64_t expected_payload = 0u;
    if (!m2a_checked_add_u64(hdr.code_bytes, in_bytes, &expected_payload) ||
        !m2a_checked_add_u64(expected_payload, out_bytes, &expected_payload) ||
        !m2a_checked_add_u64(expected_payload, ubo_bytes, &expected_payload) ||
        !m2a_checked_add_u64(expected_payload, extra_cdata, &expected_payload)) {
        return M2A_ERR_OVERFLOW;
    }

    uint64_t expected_total = 0u;
    if (expected_payload != hdr.payload_bytes ||
        !m2a_checked_add_u64(sizeof(hdr), expected_payload, &expected_total) ||
        expected_total != (uint64_t)len) {
        return M2A_ERR_BOUNDS;
    }

    const uint8_t *payload = (const uint8_t *)buf + sizeof(hdr);
    uint8_t digest[32];
    compute_entry_blake3(&hdr, payload, (size_t)expected_payload, digest);
    if (!ct_digest_eq(digest, hdr.blake3_256)) {
        return M2A_ERR_BAD_HANDLE;
    }

    struct m2a_shader_bin *bin = calloc(1u, sizeof(*bin));
    if (!bin) {
        return M2A_ERR_NO_MEM;
    }

    bin->stage              = (enum m2a_shader_stage)hdr.stage;
    bin->gpu_id             = hdr.gpu_id;
    bin->chip_id            = hdr.chip_id;
    bin->code_bytes         = hdr.code_bytes;
    bin->code_dwords        = hdr.code_dwords;
    bin->instrlen           = hdr.instrlen;
    bin->constlen           = hdr.constlen;
    bin->pvtmem_bytes       = hdr.pvtmem_bytes;
    bin->shared_bytes       = hdr.shared_bytes;
    bin->branchstack        = hdr.branchstack;
    bin->full_regs          = hdr.full_regs;
    bin->half_regs          = hdr.half_regs;
    bin->local_size[0]      = hdr.local_size[0];
    bin->local_size[1]      = hdr.local_size[1];
    bin->local_size[2]      = hdr.local_size[2];
    bin->num_ubos           = hdr.num_ubos;
    bin->num_ssbos          = hdr.num_ssbos;
    bin->num_images         = hdr.num_images;
    bin->num_textures       = hdr.num_textures;
    bin->num_samplers       = hdr.num_samplers;
    bin->early_preamble       = (hdr.flags & M2A_CACHE_FLAG_EARLY_PREAMBLE) != 0u;
    bin->uses_fbfetch         = (hdr.flags & M2A_CACHE_FLAG_USES_FBFETCH) != 0u;
    bin->fbfetch_mrt_mask     = (uint8_t)(hdr.fbfetch_mrt_mask & 0xffu);
    if (bin->uses_fbfetch && bin->fbfetch_mrt_mask == 0u) {
        bin->fbfetch_mrt_mask = 0xffu;
    }
    bin->dual_src_blend       = (hdr.flags & M2A_CACHE_FLAG_DUAL_SRC_BLEND) != 0u;
    bin->writes_pos           = (hdr.flags & M2A_CACHE_FLAG_WRITES_POS) != 0u;
    bin->writes_smask         = (hdr.flags & M2A_CACHE_FLAG_WRITES_SMASK) != 0u;
    bin->writes_psize         = (hdr.flags & M2A_CACHE_FLAG_WRITES_PSIZE) != 0u;
    bin->frag_face            = (hdr.flags & M2A_CACHE_FLAG_FRAG_FACE) != 0u;
    bin->need_full_quad       = (hdr.flags & M2A_CACHE_FLAG_NEED_FULL_QUAD) != 0u;
    bin->need_pixlod          = (hdr.flags & M2A_CACHE_FLAG_NEED_PIXLOD) != 0u;
    bin->prefetch_end_of_quad = (hdr.flags & M2A_CACHE_FLAG_PREFETCH_END_OF_QUAD) != 0u;
    bin->bindless_tex         = (hdr.flags & M2A_CACHE_FLAG_BINDLESS_TEX) != 0u;
    bin->bindless_samp        = (hdr.flags & M2A_CACHE_FLAG_BINDLESS_SAMP) != 0u;
    bin->bindless_ibo         = (hdr.flags & M2A_CACHE_FLAG_BINDLESS_IBO) != 0u;
    bin->bindless_ubo         = (hdr.flags & M2A_CACHE_FLAG_BINDLESS_UBO) != 0u;
    bin->double_threadsize    = (hdr.flags & M2A_CACHE_FLAG_DOUBLE_THREADSIZE) != 0u;
    bin->force_linear_dispatch = (hdr.flags & M2A_CACHE_FLAG_FORCE_LINEAR_DISP) != 0u;
    bin->pvtmem_per_wave      = (hdr.flags & M2A_CACHE_FLAG_PVTMEM_PER_WAVE) != 0u;
    bin->per_samp             = (hdr.flags & M2A_CACHE_FLAG_PER_SAMP) != 0u;
    bin->has_kill             = (hdr.flags & M2A_CACHE_FLAG_HAS_KILL) != 0u;
    bin->no_earlyz            = (hdr.flags & M2A_CACHE_FLAG_NO_EARLYZ) != 0u;
    bin->early_fragment_tests = (hdr.flags & M2A_CACHE_FLAG_EARLY_FRAG_TESTS) != 0u;
    bin->writes_stencilref    = (hdr.flags & M2A_CACHE_FLAG_WRITES_STENCILREF) != 0u;
    bin->fragcoord_compmask   = (uint8_t)((hdr.flags >> 8u) & 0xffu);
    bin->null_texture_index   = hdr.null_texture_index;
    bin->inline_sampler_count = hdr.inline_sampler_count;
    for (uint32_t i = 0u; i < bin->inline_sampler_count; i++) {
        bin->inline_samplers[i] = hdr.inline_samplers[i];
    }
    bin->prefetch_count       = hdr.prefetch_count;
    for (uint32_t i = 0u; i < bin->prefetch_count; i++) {
        bin->prefetches[i] = hdr.prefetches[i];
    }
    bin->inputs_count           = hdr.inputs_count;
    bin->outputs_count          = hdr.outputs_count;
    bin->num_ubo_ranges         = hdr.num_ubo_ranges;
    bin->consts_ubo_idx         = hdr.consts_ubo_idx;
    bin->constant_data_offset   = hdr.constant_data_offset;
    bin->constant_data_size     = hdr.constant_data_size;
    bin->driver_params_ubo_idx  = hdr.driver_params_ubo_idx;
    bin->driver_params_ubo_size = hdr.driver_params_ubo_size;
    bin->num_driver_params      = hdr.num_driver_params;
    bin->driver_params_dst_vec4 = hdr.driver_params_dst_vec4;
    bin->immediates_dst_vec4    = hdr.immediates_dst_vec4;
    bin->immediate_dwords       = hdr.immediate_dwords;
    for (uint32_t i = 0u; i < bin->immediate_dwords; i++) {
        bin->immediates[i] = hdr.immediates[i];
    }

    bin->code = aligned_alloc(M2A_SHADER_ALIGN, bin->code_bytes);
    if (!bin->code) {
        m2a_shader_bin_free(bin);
        return M2A_ERR_NO_MEM;
    }

    size_t off = 0u;
    memcpy(bin->code, payload + off, bin->code_bytes);
    off += bin->code_bytes;
    if (in_bytes > 0u) {
        memcpy(bin->inputs, payload + off, (size_t)in_bytes);
        off += (size_t)in_bytes;
    }
    if (out_bytes > 0u) {
        memcpy(bin->outputs, payload + off, (size_t)out_bytes);
        off += (size_t)out_bytes;
    }
    if (ubo_bytes > 0u) {
        memcpy(bin->ubo_ranges, payload + off, (size_t)ubo_bytes);
        off += (size_t)ubo_bytes;
    }
    if (extra_cdata > 0ULL) {
        bin->constant_data = malloc((size_t)extra_cdata);
        if (!bin->constant_data) {
            m2a_shader_bin_free(bin);
            return M2A_ERR_NO_MEM;
        }
        memcpy(bin->constant_data, payload + off, (size_t)extra_cdata);
    }

    *out_bin = bin;
    return M2A_OK;
}

static m2a_status_t
read_secure_cache_file(const char *cache_dir,
                       const char *filename,
                       size_t min_bytes,
                       size_t max_bytes,
                       uint8_t **out_buf,
                       size_t *out_len)
{
    if (!cache_dir || !filename || !out_buf || !out_len || min_bytes > max_bytes) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    *out_len = 0u;

    int dir_fd = -1;
    m2a_status_t st = open_secure_cache_dir(cache_dir, &dir_fd);
    if (st != M2A_OK) {
        return st;
    }

    int fd = openat(dir_fd, filename, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(dir_fd);
    if (fd < 0) {
        return is_sandbox_deny_errno(errno) ? M2A_ERR_UNSUPPORTED : M2A_ERR_IO;
    }

    struct stat fst;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
        close(fd);
        return M2A_ERR_BAD_HANDLE;
    }

    uid_t euid = geteuid();
    if (fst.st_uid != euid || (fst.st_mode & 0022u) != 0u) {
        close(fd);
        return M2A_ERR_BAD_HANDLE;
    }

    if (fst.st_size < 0 ||
        (uint64_t)fst.st_size < (uint64_t)min_bytes ||
        (uint64_t)fst.st_size > (uint64_t)max_bytes) {
        close(fd);
        return M2A_ERR_BOUNDS;
    }

    size_t file_len = (size_t)fst.st_size;
    void *mapped = mmap(NULL, file_len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        return M2A_ERR_IO;
    }

    /* Anti-TOCTOU: copy into an isolated private buffer and unmap before verifying. */
    uint8_t *priv = malloc(file_len);
    if (!priv) {
        (void)munmap(mapped, file_len);
        return M2A_ERR_NO_MEM;
    }
    memcpy(priv, mapped, file_len);
    (void)munmap(mapped, file_len);

    *out_buf = priv;
    *out_len = file_len;
    return M2A_OK;
}

static m2a_status_t
atomic_write_cache_file(const char *cache_dir,
                       const char *final_name,
                       const char *tmp_name,
                       const void *blob,
                       size_t blob_len)
{
    if (!cache_dir || !final_name || !tmp_name || !blob || blob_len == 0u) {
        return M2A_ERR_INVALID_ARG;
    }

    int dir_fd = -1;
    m2a_status_t st = open_secure_cache_dir(cache_dir, &dir_fd);
    if (st != M2A_OK) {
        return (st == M2A_ERR_UNSUPPORTED) ? M2A_OK : st;
    }

    (void)unlinkat(dir_fd, tmp_name, 0);
    int fd = openat(dir_fd, tmp_name,
                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                    0600);
    if (fd < 0) {
        int err = errno;
        close(dir_fd);
        return is_sandbox_deny_errno(err) ? M2A_OK : M2A_ERR_IO;
    }

    st = write_all_fd(fd, blob, blob_len);
    if (close(fd) != 0 && st == M2A_OK) {
        st = M2A_ERR_IO;
    }
    if (st != M2A_OK) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        close(dir_fd);
        return st;
    }

    if (renameat(dir_fd, tmp_name, dir_fd, final_name) != 0) {
        int err = errno;
        (void)unlinkat(dir_fd, tmp_name, 0);
        close(dir_fd);
        return is_sandbox_deny_errno(err) ? M2A_OK : M2A_ERR_IO;
    }
    close(dir_fd);
    return M2A_OK;
}

m2a_status_t
m2a_shader_cache_lookup(const char *cache_dir,
                        const uint8_t key_digest[32],
                        uint32_t expected_gpu_id,
                        uint32_t expected_chip_id,
                        uint32_t expected_abi_version,
                        const struct m2a_hw_limits *hw_limits,
                        struct m2a_shader_bin **out_bin)
{
    if (!cache_dir || !key_digest || !hw_limits || !out_bin) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_bin = NULL;

    char hex[65];
    char filename[80];
    format_digest_hex(key_digest, hex);
    (void)snprintf(filename, sizeof(filename), "%s.m2ac", hex);

    uint8_t *priv = NULL;
    size_t file_len = 0u;
    m2a_status_t st = read_secure_cache_file(cache_dir, filename,
                                             sizeof(struct m2a_cache_hdr),
                                             M2A_CACHE_MAX_ENTRY_BYTES,
                                             &priv, &file_len);
    if (st != M2A_OK) {
        return st;
    }

    st = m2a_shader_cache_deserialize(priv, file_len, expected_gpu_id,
                                      expected_chip_id, expected_abi_version,
                                      hw_limits, out_bin);
    free(priv);
    return st;
}

m2a_status_t
m2a_shader_cache_store(const char *cache_dir,
                       const uint8_t key_digest[32],
                       uint32_t abi_version,
                       const struct m2a_shader_bin *bin)
{
    if (!cache_dir || !key_digest || !bin) {
        return M2A_ERR_INVALID_ARG;
    }

    uint8_t *blob = NULL;
    size_t blob_len = 0u;
    m2a_status_t st = m2a_shader_cache_serialize(bin, abi_version, &blob, &blob_len);
    if (st != M2A_OK) {
        return st;
    }

    char hex[65];
    char final_name[80];
    char tmp_name[112];
    format_digest_hex(key_digest, hex);
    (void)snprintf(final_name, sizeof(final_name), "%s.m2ac", hex);
    (void)snprintf(tmp_name, sizeof(tmp_name), ".tmp.%s.%ld.m2ac", hex, (long)getpid());

    st = atomic_write_cache_file(cache_dir, final_name, tmp_name, blob, blob_len);
    free(blob);
    return st;
}

/* --------------------------------------------------------------------------
 * Persistent Negative Shader Compile Cache (<hex_hash>.fail)
 * -------------------------------------------------------------------------- */

#define M2A_NEG_CACHE_FORMAT_VER 3u

struct m2a_neg_cache_entry {
    uint32_t magic;
    uint32_t format_ver;
    uint32_t abi_version;
    uint32_t gpu_id;
    uint32_t chip_id;
    int32_t  fail_status;
    char     fn_name[64];
    char     err_msg[128];
    uint8_t  blake3_256[32];
};

_Static_assert(sizeof(struct m2a_neg_cache_entry) == 248u,
               "m2a_neg_cache_entry must be 248 bytes");

static void
copy_bounded_str(char *dst, size_t dst_cap, const char *src)
{
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t max_copy = dst_cap - 1u;
    size_t len = strnlen(src, max_copy);
    if (len > 0u) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static bool
is_cacheable_fail_status(int32_t fail_status)
{
    return fail_status != M2A_OK &&
           fail_status != M2A_ERR_NO_MEM &&
           fail_status != M2A_ERR_IO;
}

static void
compute_neg_entry_blake3(const struct m2a_neg_cache_entry *entry,
                         uint8_t out_digest[32])
{
    struct m2a_neg_cache_entry zeroed = *entry;
    memset(zeroed.blake3_256, 0, sizeof(zeroed.blake3_256));

    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, &zeroed, sizeof(zeroed));
    blake3_hasher_finalize(&hasher, out_digest, 32u);
}

m2a_status_t
m2a_shader_cache_store_fail(const char *cache_dir,
                            const uint8_t hash[32],
                            uint32_t gpu_id,
                            uint32_t chip_id,
                            uint32_t abi_version,
                            int32_t fail_status,
                            const char *fn_name,
                            const char *err_msg)
{
    if (!cache_dir || !hash || !is_cacheable_fail_status(fail_status)) {
        return M2A_ERR_INVALID_ARG;
    }

    struct m2a_neg_cache_entry entry;
    memset(&entry, 0, sizeof(entry));
    entry.magic       = M2A_NEG_CACHE_MAGIC;
    entry.format_ver  = M2A_NEG_CACHE_FORMAT_VER;
    entry.abi_version = abi_version;
    entry.gpu_id      = gpu_id;
    entry.chip_id     = chip_id;
    entry.fail_status = fail_status;
    copy_bounded_str(entry.fn_name, sizeof(entry.fn_name), fn_name);
    copy_bounded_str(entry.err_msg, sizeof(entry.err_msg), err_msg);
    compute_neg_entry_blake3(&entry, entry.blake3_256);

    char hex[65];
    char final_name[80];
    char tmp_name[112];
    format_digest_hex(hash, hex);
    (void)snprintf(final_name, sizeof(final_name), "%s.fail", hex);
    (void)snprintf(tmp_name, sizeof(tmp_name), ".tmp.%s.%ld.fail", hex, (long)getpid());

    return atomic_write_cache_file(cache_dir, final_name, tmp_name, &entry, sizeof(entry));
}

m2a_status_t
m2a_shader_cache_lookup_fail(const char *cache_dir,
                             const uint8_t hash[32],
                             uint32_t gpu_id,
                             uint32_t chip_id,
                             uint32_t abi_version,
                             int32_t *out_fail_status,
                             char *out_fn_name,
                             size_t fn_cap,
                             char *out_err_msg,
                             size_t err_cap)
{
    if (!cache_dir || !hash || !out_fail_status ||
        (!out_fn_name && fn_cap > 0u) ||
        (!out_err_msg && err_cap > 0u)) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_fail_status = 0;
    if (out_fn_name && fn_cap > 0u) {
        out_fn_name[0] = '\0';
    }
    if (out_err_msg && err_cap > 0u) {
        out_err_msg[0] = '\0';
    }

    char hex[65];
    char filename[80];
    format_digest_hex(hash, hex);
    (void)snprintf(filename, sizeof(filename), "%s.fail", hex);

    uint8_t *priv = NULL;
    size_t file_len = 0u;
    m2a_status_t st = read_secure_cache_file(cache_dir, filename,
                                             sizeof(struct m2a_neg_cache_entry),
                                             sizeof(struct m2a_neg_cache_entry),
                                             &priv, &file_len);
    if (st != M2A_OK) {
        return st;
    }

    struct m2a_neg_cache_entry entry;
    memcpy(&entry, priv, sizeof(entry));
    free(priv);

    if (entry.magic != M2A_NEG_CACHE_MAGIC ||
        entry.format_ver != M2A_NEG_CACHE_FORMAT_VER ||
        entry.abi_version != abi_version ||
        entry.gpu_id != gpu_id ||
        entry.chip_id != chip_id ||
        !is_cacheable_fail_status(entry.fail_status)) {
        return M2A_ERR_BAD_HANDLE;
    }

    uint8_t digest[32];
    compute_neg_entry_blake3(&entry, digest);
    if (!ct_digest_eq(digest, entry.blake3_256)) {
        return M2A_ERR_BAD_HANDLE;
    }

    if (entry.fn_name[sizeof(entry.fn_name) - 1u] != '\0' ||
        entry.err_msg[sizeof(entry.err_msg) - 1u] != '\0') {
        return M2A_ERR_BAD_HANDLE;
    }

    *out_fail_status = entry.fail_status;
    copy_bounded_str(out_fn_name, fn_cap, entry.fn_name);
    copy_bounded_str(out_err_msg, err_cap, entry.err_msg);
    return M2A_OK;
}

/* --------------------------------------------------------------------------
 * Read-Only mmap'd Shader Prewarm Pack (M2APACK1)
 * -------------------------------------------------------------------------- */

#define M2A_PACK_FILE_MAGIC  "M2APACK1"
#define M2A_PACK_FORMAT_VER  1u
#define M2A_PACK_MAX_BYTES   (256ULL * 1024ULL * 1024ULL)
#define M2A_PACK_MAX_ENTRIES 65536u

struct m2a_pack_file_hdr {
    char     magic[8];
    uint32_t format_ver;
    uint32_t abi_version;
    uint32_t gpu_id;
    uint32_t chip_id;
    uint32_t entry_count;
    uint32_t reserved;
    uint64_t index_offset;
    uint64_t total_bytes;
    uint8_t  reserved2[16];
};

struct m2a_pack_index_entry {
    uint8_t  digest[32];
    uint64_t offset;
    uint32_t size;
    uint32_t reserved;
};

_Static_assert(sizeof(struct m2a_pack_file_hdr) == 64u, "m2a_pack_file_hdr must be 64 bytes");
_Static_assert(sizeof(struct m2a_pack_index_entry) == 48u, "m2a_pack_index_entry must be 48 bytes");

struct m2a_shader_pack {
    uint8_t *mapped;
    size_t   mapped_len;
    uint32_t entry_count;
    uint32_t gpu_id;
    uint32_t chip_id;
    uint32_t abi_version;
    const struct m2a_pack_index_entry *index;
};

struct m2a_pack_sort_item {
    uint32_t orig_idx;
    uint8_t  digest[32];
};

static int
cmp_pack_sort_item(const void *a, const void *b)
{
    const struct m2a_pack_sort_item *ia = (const struct m2a_pack_sort_item *)a;
    const struct m2a_pack_sort_item *ib = (const struct m2a_pack_sort_item *)b;
    int r = memcmp(ia->digest, ib->digest, 32u);
    if (r != 0) {
        return r;
    }
    return (ia->orig_idx < ib->orig_idx) ? -1 : (ia->orig_idx > ib->orig_idx ? 1 : 0);
}

static uint64_t
pack_align8(uint64_t v)
{
    return (v + 7ULL) & ~7ULL;
}

m2a_status_t
m2a_shader_pack_build_mem(uint32_t gpu_id,
                          uint32_t chip_id,
                          uint32_t abi_version,
                          const struct m2a_shader_pack_input *entries,
                          uint32_t entry_count,
                          uint8_t **out_buf,
                          size_t *out_len)
{
    if (!out_buf || !out_len || entry_count > M2A_PACK_MAX_ENTRIES ||
        (entry_count > 0u && !entries)) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    *out_len = 0u;

    for (uint32_t i = 0u; i < entry_count; i++) {
        if (!entries[i].blob || entries[i].blob_len < sizeof(struct m2a_cache_hdr) ||
            entries[i].blob_len > M2A_CACHE_MAX_ENTRY_BYTES) {
            return M2A_ERR_INVALID_ARG;
        }
    }

    struct m2a_pack_sort_item *sorted = NULL;
    uint32_t unique_count = 0u;
    if (entry_count > 0u) {
        sorted = (struct m2a_pack_sort_item *)calloc(entry_count, sizeof(*sorted));
        if (!sorted) {
            return M2A_ERR_NO_MEM;
        }
        for (uint32_t i = 0u; i < entry_count; i++) {
            sorted[i].orig_idx = i;
            memcpy(sorted[i].digest, entries[i].digest, 32u);
        }
        qsort(sorted, entry_count, sizeof(*sorted), cmp_pack_sort_item);

        for (uint32_t i = 0u; i < entry_count; i++) {
            if (unique_count == 0u ||
                memcmp(sorted[unique_count - 1u].digest, sorted[i].digest, 32u) != 0) {
                sorted[unique_count++] = sorted[i];
            }
        }
    }

    uint64_t index_offset = sizeof(struct m2a_pack_file_hdr);
    uint64_t data_offset = index_offset +
                           (uint64_t)unique_count * (uint64_t)sizeof(struct m2a_pack_index_entry);
    uint64_t cursor = pack_align8(data_offset);

    for (uint32_t i = 0u; i < unique_count; i++) {
        uint64_t sz = (uint64_t)entries[sorted[i].orig_idx].blob_len;
        if (sz > M2A_PACK_MAX_BYTES || cursor > M2A_PACK_MAX_BYTES - sz) {
            free(sorted);
            return M2A_ERR_BOUNDS;
        }
        uint64_t end_off = cursor + sz;
        uint64_t next_off = pack_align8(end_off);
        if (next_off < end_off || next_off > M2A_PACK_MAX_BYTES) {
            free(sorted);
            return M2A_ERR_BOUNDS;
        }
        cursor = next_off;
    }

    if (cursor > SIZE_MAX) {
        free(sorted);
        return M2A_ERR_BOUNDS;
    }

    uint8_t *buf = (uint8_t *)calloc(1u, (size_t)cursor);
    if (!buf) {
        free(sorted);
        return M2A_ERR_NO_MEM;
    }

    struct m2a_pack_file_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, M2A_PACK_FILE_MAGIC, 8u);
    hdr.format_ver   = M2A_PACK_FORMAT_VER;
    hdr.abi_version  = abi_version;
    hdr.gpu_id       = gpu_id;
    hdr.chip_id      = chip_id;
    hdr.entry_count  = unique_count;
    hdr.index_offset = index_offset;
    hdr.total_bytes  = cursor;
    memcpy(buf, &hdr, sizeof(hdr));

    struct m2a_pack_index_entry *idx = (struct m2a_pack_index_entry *)(buf + index_offset);
    uint64_t cur_off = pack_align8(data_offset);
    for (uint32_t i = 0u; i < unique_count; i++) {
        const struct m2a_shader_pack_input *in = &entries[sorted[i].orig_idx];
        memcpy(idx[i].digest, in->digest, 32u);
        idx[i].offset   = cur_off;
        idx[i].size     = (uint32_t)in->blob_len;
        idx[i].reserved = 0u;
        memcpy(buf + cur_off, in->blob, in->blob_len);
        cur_off = pack_align8(cur_off + (uint64_t)in->blob_len);
    }

    free(sorted);
    *out_buf = buf;
    *out_len = (size_t)cursor;
    return M2A_OK;
}

m2a_status_t
m2a_shader_pack_write_file(const char *path,
                           uint32_t gpu_id,
                           uint32_t chip_id,
                           uint32_t abi_version,
                           const struct m2a_shader_pack_input *entries,
                           uint32_t entry_count)
{
    if (!path || path[0] == '\0') {
        return M2A_ERR_INVALID_ARG;
    }

    uint8_t *buf = NULL;
    size_t buf_len = 0u;
    m2a_status_t st = m2a_shader_pack_build_mem(gpu_id, chip_id, abi_version,
                                                entries, entry_count, &buf, &buf_len);
    if (st != M2A_OK) {
        return st;
    }

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        free(buf);
        return M2A_ERR_IO;
    }

    st = write_all_fd(fd, buf, buf_len);
    free(buf);
    if (close(fd) != 0 && st == M2A_OK) {
        st = M2A_ERR_IO;
    }
    return st;
}

m2a_status_t
m2a_shader_pack_open(const char *path,
                     uint32_t expected_gpu_id,
                     uint32_t expected_chip_id,
                     uint32_t expected_abi_version,
                     struct m2a_shader_pack **out_pack)
{
    if (!path || path[0] == '\0' || !out_pack) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_pack = NULL;

    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return is_sandbox_deny_errno(errno) ? M2A_ERR_UNSUPPORTED : M2A_ERR_IO;
    }

    struct stat fst;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
        close(fd);
        return M2A_ERR_BAD_HANDLE;
    }
    if (fst.st_size < (off_t)sizeof(struct m2a_pack_file_hdr) ||
        (uint64_t)fst.st_size > M2A_PACK_MAX_BYTES) {
        close(fd);
        return M2A_ERR_BOUNDS;
    }

    size_t file_len = (size_t)fst.st_size;
    void *mapped = mmap(NULL, file_len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        return M2A_ERR_IO;
    }

    const uint8_t *base = (const uint8_t *)mapped;
    struct m2a_pack_file_hdr hdr;
    memcpy(&hdr, base, sizeof(hdr));

    if (memcmp(hdr.magic, M2A_PACK_FILE_MAGIC, 8u) != 0 ||
        hdr.format_ver != M2A_PACK_FORMAT_VER ||
        hdr.abi_version != expected_abi_version ||
        hdr.gpu_id != expected_gpu_id ||
        hdr.chip_id != expected_chip_id) {
        (void)munmap(mapped, file_len);
        return M2A_ERR_BAD_HANDLE;
    }

    if (hdr.entry_count > M2A_PACK_MAX_ENTRIES ||
        hdr.total_bytes != (uint64_t)file_len ||
        hdr.index_offset < sizeof(struct m2a_pack_file_hdr) ||
        (hdr.index_offset & 7ULL) != 0ULL) {
        (void)munmap(mapped, file_len);
        return M2A_ERR_BOUNDS;
    }

    uint64_t index_bytes = (uint64_t)hdr.entry_count * (uint64_t)sizeof(struct m2a_pack_index_entry);
    if (hdr.index_offset > (uint64_t)file_len - index_bytes) {
        (void)munmap(mapped, file_len);
        return M2A_ERR_BOUNDS;
    }
    uint64_t index_end = hdr.index_offset + index_bytes;

    const struct m2a_pack_index_entry *idx =
        (const struct m2a_pack_index_entry *)(base + hdr.index_offset);
    for (uint32_t i = 0u; i < hdr.entry_count; i++) {
        if (i > 0u && memcmp(idx[i - 1u].digest, idx[i].digest, 32u) >= 0) {
            (void)munmap(mapped, file_len);
            return M2A_ERR_BAD_HANDLE;
        }
        if (idx[i].size < sizeof(struct m2a_cache_hdr) ||
            idx[i].size > M2A_CACHE_MAX_ENTRY_BYTES ||
            idx[i].offset < index_end ||
            idx[i].offset > (uint64_t)file_len - (uint64_t)idx[i].size) {
            (void)munmap(mapped, file_len);
            return M2A_ERR_BOUNDS;
        }
    }

    struct m2a_shader_pack *pack = (struct m2a_shader_pack *)calloc(1u, sizeof(*pack));
    if (!pack) {
        (void)munmap(mapped, file_len);
        return M2A_ERR_NO_MEM;
    }
    pack->mapped      = (uint8_t *)mapped;
    pack->mapped_len  = file_len;
    pack->entry_count = hdr.entry_count;
    pack->gpu_id      = hdr.gpu_id;
    pack->chip_id     = hdr.chip_id;
    pack->abi_version = hdr.abi_version;
    pack->index       = idx;
    *out_pack = pack;
    return M2A_OK;
}

void
m2a_shader_pack_close(struct m2a_shader_pack *pack)
{
    if (!pack) {
        return;
    }
    if (pack->mapped && pack->mapped_len > 0u) {
        (void)munmap(pack->mapped, pack->mapped_len);
    }
    free(pack);
}

uint32_t
m2a_shader_pack_count(const struct m2a_shader_pack *pack)
{
    return pack ? pack->entry_count : 0u;
}

m2a_status_t
m2a_shader_pack_lookup(const struct m2a_shader_pack *pack,
                       const uint8_t key_digest[32],
                       uint32_t expected_gpu_id,
                       uint32_t expected_chip_id,
                       uint32_t expected_abi_version,
                       const struct m2a_hw_limits *hw_limits,
                       struct m2a_shader_bin **out_bin)
{
    if (!pack || !key_digest || !hw_limits || !out_bin) {
        return M2A_ERR_INVALID_ARG;
    }
    *out_bin = NULL;
    if (pack->gpu_id != expected_gpu_id ||
        pack->chip_id != expected_chip_id ||
        pack->abi_version != expected_abi_version) {
        return M2A_ERR_BAD_HANDLE;
    }
    if (pack->entry_count == 0u || !pack->index || !pack->mapped) {
        return M2A_ERR_IO;
    }

    uint32_t lo = 0u;
    uint32_t hi = pack->entry_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        int cmp = memcmp(key_digest, pack->index[mid].digest, 32u);
        if (cmp == 0) {
            uint64_t off = pack->index[mid].offset;
            uint32_t sz = pack->index[mid].size;
            if (off > (uint64_t)pack->mapped_len ||
                (uint64_t)sz > (uint64_t)pack->mapped_len - off) {
                return M2A_ERR_BOUNDS;
            }
            return m2a_shader_cache_deserialize(pack->mapped + off, sz,
                                                expected_gpu_id, expected_chip_id,
                                                expected_abi_version, hw_limits,
                                                out_bin);
        }
        if (cmp < 0) {
            hi = mid;
        } else {
            lo = mid + 1u;
        }
    }
    return M2A_ERR_IO;
}
