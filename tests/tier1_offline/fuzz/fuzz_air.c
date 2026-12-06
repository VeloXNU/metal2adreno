#include "m2a/m2a_compiler.h"
#include "nir_air.h"

#include "compiler/nir/nir.h"
#include "util/ralloc.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Declare LLVMFuzzerTestOneInput so strict -Wmissing-prototypes stays clean. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static void
fuzz_single_metallib_slice(const uint8_t *data,
                           size_t size,
                           const nir_shader_compiler_options *nir_opts)
{
    void *mem_ctx = ralloc_context(NULL);
    if (!mem_ctx) {
        return;
    }

    struct air_metallib lib;
    memset(&lib, 0, sizeof(lib));
    const char *err = NULL;

    if (air_metallib_parse(mem_ctx, data, size, &lib, &err)) {
        unsigned limit = lib.num_functions > 16u ? 16u : lib.num_functions;
        for (unsigned i = 0u; i < limit; i++) {
            const struct air_metallib_function *fn = &lib.functions[i];
            if (!fn->bitcode || fn->bitcode_size == 0u) {
                continue;
            }
            struct air_to_nir_options opts;
            memset(&opts, 0, sizeof(opts));
            struct air_shader_info info;
            memset(&info, 0, sizeof(info));
            const char *nir_err = NULL;
            nir_shader *nir = air_to_nir(mem_ctx, fn->bitcode, fn->bitcode_size,
                                         fn->name, &opts, nir_opts, &info, &nir_err);
            if (nir) {
                ralloc_free(nir);
            }
        }
    } else {
        /* Also exercise raw bitcode path directly (e.g. fuzzing 0x0B17C0DE / BC). */
        struct air_to_nir_options opts;
        memset(&opts, 0, sizeof(opts));
        struct air_shader_info info;
        memset(&info, 0, sizeof(info));
        const char *nir_err = NULL;
        nir_shader *nir = air_to_nir(mem_ctx, data, size, NULL, &opts, nir_opts,
                                     &info, &nir_err);
        if (nir) {
            ralloc_free(nir);
        }
    }

    ralloc_free(mem_ctx);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size == 0u || size > (16u * 1024u * 1024u)) {
        return 0;
    }

    static struct m2a_compiler_ctx *s_ctx = NULL;
    if (!s_ctx) {
        if (m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &s_ctx) != M2A_OK) {
            return 0;
        }
    }
    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(s_ctx);
    if (!nir_opts) {
        return 0;
    }

    fuzz_single_metallib_slice(data, size, nir_opts);

    /* Also fuzz the binary shader cache parser against arbitrary byte payloads. */
    struct m2a_hw_limits limits;
    if (m2a_compiler_get_hw_limits(s_ctx, &limits) == M2A_OK) {
        struct m2a_shader_bin *bin = NULL;
        if (m2a_shader_cache_deserialize(data, size, M2A_DEFAULT_GPU_ID,
                                         M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                         &limits, &bin) == M2A_OK && bin) {
            m2a_shader_bin_free(bin);
        }
    }

    return 0;
}

#if !defined(M2A_LIBFUZZER)
static int
run_file(const char *path,
         const nir_shader_compiler_options *nir_opts,
         const struct m2a_hw_limits *limits)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "fuzz_air: cannot open %s\n", path);
        return 1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 1;
    }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 1;
    }
    size_t len = (size_t)sz;
    uint8_t *buf = len > 0u ? (uint8_t *)malloc(len) : NULL;
    if (len > 0u && !buf) {
        fclose(fp);
        return 1;
    }
    if (len > 0u && fread(buf, 1u, len, fp) != len) {
        free(buf);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    if (buf && len > 0u) {
        fuzz_single_metallib_slice(buf, len, nir_opts);
        struct m2a_shader_bin *bin = NULL;
        if (m2a_shader_cache_deserialize(buf, len, M2A_DEFAULT_GPU_ID,
                                         M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                         limits, &bin) == M2A_OK && bin) {
            m2a_shader_bin_free(bin);
        }
    }
    free(buf);
    return 0;
}

int
main(int argc, char **argv)
{
    struct m2a_compiler_ctx *ctx = NULL;
    if (m2a_compiler_create(M2A_DEFAULT_GPU_ID, M2A_DEFAULT_CHIP_ID, NULL, &ctx) != M2A_OK) {
        fprintf(stderr, "fuzz_air: m2a_compiler_create failed\n");
        return 1;
    }

    const nir_shader_compiler_options *nir_opts = m2a_compiler_get_nir_options(ctx);
    struct m2a_hw_limits limits;
    if (!nir_opts || m2a_compiler_get_hw_limits(ctx, &limits) != M2A_OK) {
        m2a_compiler_destroy(ctx);
        return 1;
    }

    static const uint8_t seed_empty[4] = { 0x00u, 0x00u, 0x00u, 0x00u };
    static const uint8_t seed_mtlb_trunc[16] = {
        'M', 'T', 'L', 'B', 0x01u, 0x00u, 0x02u, 0x00u,
        0xffu, 0xffu, 0xffu, 0x7fu, 0x00u, 0x00u, 0x00u, 0x00u
    };
    static const uint8_t seed_bc_wrap[24] = {
        0xdeu, 0xc0u, 0x17u, 0x0bu, 0x00u, 0x00u, 0x00u, 0x00u,
        0x14u, 0x00u, 0x00u, 0x00u, 0x04u, 0x00u, 0x00u, 0x00u,
        'B', 'C', 0xc0u, 0xdeu, 0x21u, 0x0cu, 0x00u, 0x00u
    };
    static const uint8_t seed_cache_hdr[128] = {
        'M', '2', 'A', 'C', 0x01u, 0x00u, 0x00u, 0x00u,
        0x01u, 0x00u, 0x00u, 0x00u, 0xeeu, 0x02u, 0x00u, 0x00u
    };

    const uint8_t *seeds[] = { seed_empty, seed_mtlb_trunc, seed_bc_wrap, seed_cache_hdr };
    const size_t seed_lens[] = {
        sizeof(seed_empty), sizeof(seed_mtlb_trunc),
        sizeof(seed_bc_wrap), sizeof(seed_cache_hdr)
    };

    for (size_t s = 0u; s < sizeof(seeds) / sizeof(seeds[0]); s++) {
        fuzz_single_metallib_slice(seeds[s], seed_lens[s], nir_opts);
        struct m2a_shader_bin *bin = NULL;
        if (m2a_shader_cache_deserialize(seeds[s], seed_lens[s], M2A_DEFAULT_GPU_ID,
                                         M2A_DEFAULT_CHIP_ID, M2A_SHADER_CACHE_ABI_VER,
                                         &limits, &bin) == M2A_OK && bin) {
            m2a_shader_bin_free(bin);
        }
    }

    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (run_file(argv[i], nir_opts, &limits) != 0) {
            rc = 1;
        }
    }

    m2a_compiler_destroy(ctx);
    return rc;
}
#endif
