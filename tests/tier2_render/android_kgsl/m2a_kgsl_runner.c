#include "m2a/m2a.h"
#include "m2a/m2a_transport.h"
#include "m2a_kgsl_pack.h"
#include "m2a_scenario_runner.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_result(const struct m2a_scenario_result *res, uint64_t kgsl_prof_ns) {
    if (res->is_render) {
        printf("SCENARIO %s: status=%d passed=%s pixels=%u "
               "max_abs_u8=%" PRIu64 " psnr_db=%.2f ssim=%.5f poison_remaining=%u "
               "gpu_ticks=%" PRIu64 " gpu_time_us=%.3f kgsl_prof_us=%.3f\n",
               res->name, (int)res->status, res->passed ? "PASS" : "FAIL",
               res->elements, res->int_max_abs_diff, res->psnr_db, res->ssim,
               res->poison_remaining, res->gpu_ticks, res->gpu_time_us,
               (double)kgsl_prof_ns / 1000.0);
    } else {
        printf("SCENARIO %s: status=%d passed=%s elements=%u "
               "int_max_abs_diff=%" PRIu64 " float_max_ulp=%u poison_remaining=%u "
               "gpu_ticks=%" PRIu64 " gpu_time_us=%.3f kgsl_prof_us=%.3f\n",
               res->name ? res->name : "C01", (int)res->status,
               res->passed ? "PASS" : "FAIL", res->elements,
               res->int_max_abs_diff, res->float_max_ulp, res->poison_remaining,
               res->gpu_ticks, res->gpu_time_us, (double)kgsl_prof_ns / 1000.0);
    }
}

int main(int argc, char **argv) {
    uint32_t elements = 4096u;
    const char *device_path = "/dev/kgsl-3d0";
    const char *scenario = "all";
    const char *pack_path = NULL;
    const char *out_path = NULL;
    int self_test_tiled = 0;
    int verbose = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--elements") == 0 && (i + 1) < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 0);
            if (v > 0ul && v <= 1048576ul) {
                elements = (uint32_t)v;
            }
        } else if (strcmp(argv[i], "--device") == 0 && (i + 1) < argc) {
            device_path = argv[++i];
        } else if (strcmp(argv[i], "--scenario") == 0 && (i + 1) < argc) {
            scenario = argv[++i];
        } else if (strcmp(argv[i], "--pack") == 0 && (i + 1) < argc) {
            pack_path = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && (i + 1) < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "--self-test-tiled") == 0) {
            self_test_tiled = 1;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = 1;
        }
    }

    struct m2a_android_kgsl_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.device_path = device_path;
    cfg.enable_profiling = true;

    const struct m2a_transport_ops *ops = NULL;
    void *kgsl = NULL;
    m2a_status_t st = m2a_android_kgsl_create(&cfg, &ops, &kgsl);
    if (st != M2A_OK) {
        fprintf(stderr, "m2a_android_kgsl_create(%s) failed: %d\n", device_path, (int)st);
        return 1;
    }

    struct m2a_device_config dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    struct m2a_device *dev = NULL;
    st = m2a_device_create(ops, kgsl, &dcfg, &dev);
    if (st != M2A_OK) {
        fprintf(stderr, "m2a_device_create failed: %d\n", (int)st);
        m2a_android_kgsl_destroy(kgsl);
        return 1;
    }

    const struct m2a_chip_info *chip = m2a_device_chip_info(dev);
    printf("M2A KGSL Device: chip_id=0x%08x gpu_id=%u gen=%d gmem=%u bytes "
           "hbb=%u ubwc=v%u va=[0x%" PRIx64 ", +0x%" PRIx64 ") prot=%d\n",
           chip->chip_id, chip->gpu_id, (int)chip->gen, chip->gmem_bytes,
           chip->highest_bank_bit, chip->ubwc_version,
           chip->va_start, chip->va_size, chip->kernel_protected_regs ? 1 : 0);

    if (self_test_tiled) {
        int rc = m2a_kgsl_run_tiled_self_test(dev);
        m2a_device_destroy(dev);
        m2a_android_kgsl_destroy(kgsl);
        return rc;
    }

    if (pack_path) {
        int rc = m2a_kgsl_run_pack(dev, kgsl, pack_path,
                                   out_path ? out_path : "android_out.pack", verbose);
        m2a_device_destroy(dev);
        m2a_android_kgsl_destroy(kgsl);
        return rc;
    }

    static const char *const all_ids[] = {
        "C01", "C02", "C03", "C04", "C05", "C06", "C07", "C08", "C09", "C10", "C11", "C12"
    };

    bool all_pass = true;
    if (strcmp(scenario, "all") == 0) {
        for (size_t i = 0u; i < sizeof(all_ids) / sizeof(all_ids[0]); i++) {
            struct m2a_scenario_result res;
            if (strcmp(all_ids[i], "C01") == 0) {
                (void)m2a_run_c01_compute(dev, elements, &res);
            } else {
                (void)m2a_run_render_scenario(dev, all_ids[i], &res);
            }
            uint64_t kgsl_ns = m2a_android_kgsl_last_gpu_time_ns(kgsl);
            print_result(&res, kgsl_ns);
            if (!res.passed) {
                all_pass = false;
            }
        }
    } else {
        struct m2a_scenario_result res;
        if (strcmp(scenario, "C01") == 0) {
            (void)m2a_run_c01_compute(dev, elements, &res);
        } else {
            (void)m2a_run_render_scenario(dev, scenario, &res);
        }
        uint64_t kgsl_ns = m2a_android_kgsl_last_gpu_time_ns(kgsl);
        print_result(&res, kgsl_ns);
        all_pass = res.passed;
    }

    m2a_device_destroy(dev);
    m2a_android_kgsl_destroy(kgsl);
    return all_pass ? 0 : 2;
}
