add_executable(m2a_tier1_unit
    unit/test_main.c
    unit/test_types_and_handles.c
    unit/test_arena_asan.c
    unit/test_vma_tlsf.c
    unit/test_epoch_qslot_and_retire.c
    unit/test_desc_heap_and_flush.c
    unit/test_a7xx_compute_and_diff.c
    unit/test_a7xx_sysmem_render.c
    unit/test_a7xx_gmem.c
    unit/test_ios_adreno.c
    unit/test_plugin_e2e.c
    unit/test_cb_trace.c
)
target_include_directories(m2a_tier1_unit
    PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/tests/common"
)
target_link_libraries(m2a_tier1_unit
    PRIVATE
        m2a_core
        m2a_hw_common
        m2a_hw_a7xx
        m2a_transport_fake
        m2a_transport_ios
        m2a_test_common
        Threads::Threads
)
m2a_apply_c11_flags(m2a_tier1_unit)

if(M2A_ENABLE_COMPILER)
    target_sources(m2a_tier1_unit PRIVATE unit/test_compiler_and_cache.c)
    target_include_directories(m2a_tier1_unit PRIVATE "${CMAKE_SOURCE_DIR}/src/air")
    target_link_libraries(m2a_tier1_unit PRIVATE m2a_compiler m2a_air)
    target_compile_definitions(m2a_tier1_unit PRIVATE M2A_ENABLE_COMPILER=1)

    add_executable(fuzz_air
        fuzz/fuzz_air.c
    )
    target_include_directories(fuzz_air
        PRIVATE
            "${CMAKE_SOURCE_DIR}/include"
            "${CMAKE_SOURCE_DIR}/src"
            "${CMAKE_SOURCE_DIR}/src/air"
    )
    target_link_libraries(fuzz_air
        PRIVATE
            m2a_core
            m2a_compiler
            m2a_air
            Threads::Threads
    )
    m2a_apply_c11_flags(fuzz_air)
endif()

add_executable(m2a_tier1_sim
    sim/test_fake_a750_sim.c
)
target_include_directories(m2a_tier1_sim
    PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/tests/common"
)
target_link_libraries(m2a_tier1_sim
    PRIVATE
        m2a_core
        m2a_hw_common
        m2a_hw_a7xx
        m2a_transport_fake
        m2a_test_common
        Threads::Threads
)
m2a_apply_c11_flags(m2a_tier1_sim)

add_executable(m2a_tier1_a8xx
    unit/test_a8xx_hw.c
)
target_include_directories(m2a_tier1_a8xx
    PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/tests/common"
)
target_link_libraries(m2a_tier1_a8xx
    PRIVATE
        m2a_core
        m2a_hw_common
        m2a_hw_a7xx
        m2a_hw_a8xx
        m2a_transport_fake
        m2a_test_common
        Threads::Threads
)
m2a_apply_c11_flags(m2a_tier1_a8xx)

add_test(NAME tier1_fast_a8xx COMMAND m2a_tier1_a8xx)
set_tests_properties(tier1_fast_a8xx PROPERTIES LABELS "tier1-fast")

add_test(NAME tier1_check_a8xx
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/check_a8xx.py"
            --gen-header "${CMAKE_SOURCE_DIR}/src/hw/a8xx/a8xx_regs.gen.h"
)
set_tests_properties(tier1_check_a8xx PROPERTIES LABELS "tier1-fast")

add_test(NAME tier1_fast_unit COMMAND m2a_tier1_unit)
set_tests_properties(tier1_fast_unit PROPERTIES LABELS "tier1-fast")

add_test(NAME tier1_fast_sim COMMAND m2a_tier1_sim)
set_tests_properties(tier1_fast_sim PROPERTIES LABELS "tier1-fast")

if(M2A_ENABLE_COMPILER)
    add_test(NAME tier1_fast_fuzz_air COMMAND fuzz_air)
    set_tests_properties(tier1_fast_fuzz_air PROPERTIES LABELS "tier1-fast")
    set(_m2a_tier1_extra_deps fuzz_air)
else()
    set(_m2a_tier1_extra_deps)
endif()

add_test(NAME tier1_check_a7xx
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/check_a7xx.py"
            --xml-dir "${CMAKE_SOURCE_DIR}/third_party/mesa-headers"
            --gen-header "${CMAKE_SOURCE_DIR}/src/hw/a7xx/a7xx_regs.gen.h"
            --repo-root "${CMAKE_SOURCE_DIR}"
)
set_tests_properties(tier1_check_a7xx PROPERTIES LABELS "tier1-fast")

add_test(NAME tier1_probe_fake
    COMMAND m2a_probe --fake --caps --c01 --render-smoke --iosurface-roundtrip --json
)
set_tests_properties(tier1_probe_fake PROPERTIES LABELS "tier1-fast")

add_custom_target(test-tier1-fast
    COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure -L tier1-fast
    DEPENDS m2a_tier1_unit m2a_tier1_sim m2a_probe m2a_compile_cli m2a_cb_replay_offline m2a_gen_regs ${_m2a_tier1_extra_deps}
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    COMMENT "Running Tier 1 fast offline test suite (<2s)"
)
