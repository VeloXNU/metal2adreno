#ifndef M2A_TEST_SUITES_H
#define M2A_TEST_SUITES_H

void run_types_and_handles_tests(void);
void run_arena_asan_tests(void);
void run_vma_tlsf_tests(void);
void run_epoch_qslot_and_retire_tests(void);
void run_desc_heap_and_flush_tests(void);
void run_a7xx_compute_and_diff_tests(void);
void run_a7xx_sysmem_render_tests(void);
void run_a7xx_gmem_tests(void);
void run_ios_adreno_tests(void);
void run_plugin_e2e_tests(void);
void run_cb_trace_tests(void);
#ifdef M2A_ENABLE_COMPILER
void run_compiler_and_cache_tests(void);
#endif

#endif /* M2A_TEST_SUITES_H */
