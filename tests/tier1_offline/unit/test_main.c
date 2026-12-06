#include "m2a_test_harness.h"
#include "test_suites.h"

int main(void) {
    printf("=== m2a Tier 1 Offline Unit Suite ===\n");
    run_types_and_handles_tests();
    run_arena_asan_tests();
    run_vma_tlsf_tests();
    run_epoch_qslot_and_retire_tests();
    run_desc_heap_and_flush_tests();
    run_a7xx_compute_and_diff_tests();
    run_a7xx_sysmem_render_tests();
    run_a7xx_gmem_tests();
    run_ios_adreno_tests();
    run_plugin_e2e_tests();
    run_cb_trace_tests();
#ifdef M2A_ENABLE_COMPILER
    run_compiler_and_cache_tests();
#endif

    if (g_m2a_test_failures != 0) {
        fprintf(stderr, "TOTAL FAILURES: %d\n", g_m2a_test_failures);
        return 1;
    }
    printf("ALL TIER 1 UNIT TESTS PASSED\n");
    return 0;
}
