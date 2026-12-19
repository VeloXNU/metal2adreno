cmake_minimum_required(VERSION 3.20)
project(metal2adreno VERSION 0.1.0 LANGUAGES C)

enable_testing()

include(cmake/M2ACompilerFlags.cmake)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)

option(M2A_ENABLE_FAKE_TRANSPORT "Build offline fake A750 simulator transport" ON)
option(M2A_ENABLE_CB_TRACE "Enable runtime CommandBuffer trace recording (0 overhead when disabled)" ON)
if(CMAKE_CROSSCOMPILING)
    option(M2A_ENABLE_COMPILER "Build AIR->NIR->ir3 compiler (Mesa 25.0.7 pure-C)" OFF)
else()
    option(M2A_ENABLE_COMPILER "Build AIR->NIR->ir3 compiler (Mesa 25.0.7 pure-C)" ON)
endif()

if(M2A_ENABLE_COMPILER)
    include(cmake/M2AMesaPureC.cmake)
endif()

set(M2A_MESA_XML_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mesa-headers")
set(M2A_GEN_REGS_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/src/hw/a7xx/a7xx_regs.gen.h")

add_custom_command(
    OUTPUT "${M2A_GEN_REGS_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_regs.py"
            --xml-dir "${M2A_MESA_XML_DIR}"
            --out "${M2A_GEN_REGS_HEADER}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_regs.py"
        "${M2A_MESA_XML_DIR}/a6xx.xml"
        "${M2A_MESA_XML_DIR}/adreno_pm4.xml"
        "${M2A_MESA_XML_DIR}/adreno_common.xml"
    COMMENT "Generating A7xx registers header from Mesa 25.0.7 XML"
    VERBATIM
)

add_custom_target(m2a_gen_regs DEPENDS "${M2A_GEN_REGS_HEADER}")

add_library(m2a_core STATIC
    src/core/m2a_arena.c
    src/core/m2a_cb_trace.c
    src/core/m2a_vma.c
    src/core/m2a_handle.c
    src/core/m2a_device.c
    src/core/m2a_bo_pool.c
    src/core/m2a_residency.c
    src/core/m2a_desc_heap.c
    src/core/m2a_flush.c
    src/core/m2a_queue.c
)
target_include_directories(m2a_core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
if(M2A_ENABLE_CB_TRACE)
    target_compile_definitions(m2a_core PUBLIC M2A_ENABLE_CB_TRACE=1)
else()
    target_compile_definitions(m2a_core PUBLIC M2A_ENABLE_CB_TRACE=0)
endif()
target_link_libraries(m2a_core PUBLIC Threads::Threads)
m2a_apply_c11_flags(m2a_core)

add_library(m2a_hw_gen STATIC
    src/hw/a7xx/a7xx_gen.c
    src/hw/a8xx/a8xx_gen.c
    src/hw/adreno/adreno_gen_dispatch.c
)
target_include_directories(m2a_hw_gen
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
add_dependencies(m2a_hw_gen m2a_gen_regs)
target_link_libraries(m2a_hw_gen PUBLIC m2a_core)
m2a_apply_c11_flags(m2a_hw_gen)

add_library(m2a_hw_common STATIC
    src/hw/common/m2a_cs.c
)
target_include_directories(m2a_hw_common
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
add_dependencies(m2a_hw_common m2a_gen_regs)
target_link_libraries(m2a_hw_common PUBLIC m2a_core m2a_hw_gen)
m2a_apply_c11_flags(m2a_hw_common)

add_library(m2a_hw_adreno STATIC
    src/hw/adreno/adreno_ccu.c
    src/hw/adreno/adreno_bindless.c
    src/hw/adreno/adreno_compute.c
    src/hw/adreno/adreno_flush.c
    src/hw/adreno/adreno_texture.c
    src/hw/adreno/adreno_blit.c
    src/hw/adreno/adreno_pipeline.c
    src/hw/adreno/adreno_gmem.c
    src/hw/adreno/adreno_render.c
)
target_include_directories(m2a_hw_adreno
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
add_dependencies(m2a_hw_adreno m2a_gen_regs)
target_link_libraries(m2a_hw_adreno PUBLIC m2a_core m2a_hw_common)
m2a_apply_c11_flags(m2a_hw_adreno)

add_library(m2a_hw_a7xx STATIC
    src/hw/a7xx/a7xx_hw.c
    src/hw/a7xx/a7xx_init_hw.c
)
target_include_directories(m2a_hw_a7xx
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
add_dependencies(m2a_hw_a7xx m2a_gen_regs)
target_link_libraries(m2a_hw_a7xx PUBLIC m2a_hw_adreno)
m2a_apply_c11_flags(m2a_hw_a7xx)

add_library(m2a_hw_a8xx STATIC
    src/hw/a8xx/a8xx_hw.c
    src/hw/a8xx/a8xx_init_hw.c
    src/hw/a8xx/a8xx_gmem.c
)
target_include_directories(m2a_hw_a8xx
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
add_dependencies(m2a_hw_a8xx m2a_gen_regs)
target_link_libraries(m2a_hw_a8xx PUBLIC m2a_hw_adreno)
m2a_apply_c11_flags(m2a_hw_a8xx)

add_library(m2a_hw_dispatch STATIC
    src/hw/adreno/adreno_dispatch.c
)
target_include_directories(m2a_hw_dispatch
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(m2a_hw_dispatch PUBLIC m2a_hw_a7xx m2a_hw_a8xx)
m2a_apply_c11_flags(m2a_hw_dispatch)

if(M2A_ENABLE_FAKE_TRANSPORT)
    add_library(m2a_transport_fake STATIC
        src/transport/fake_a7xx.c
    )
    target_include_directories(m2a_transport_fake
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    add_dependencies(m2a_transport_fake m2a_gen_regs)
    target_link_libraries(m2a_transport_fake PUBLIC m2a_core m2a_hw_common Threads::Threads)
    m2a_apply_c11_flags(m2a_transport_fake)
endif()

add_library(m2a_transport_ios STATIC
    src/transport/ios_adreno.c
)
target_include_directories(m2a_transport_ios
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(m2a_transport_ios PUBLIC m2a_core Threads::Threads)
m2a_apply_c11_flags(m2a_transport_ios)
if(CMAKE_SYSTEM_NAME MATCHES "Darwin|iOS")
    target_compile_definitions(m2a_transport_ios PRIVATE M2A_IOS_LOG_NOTE_MAGIC=0x4e545052u)
    target_link_libraries(m2a_transport_ios PUBLIC
        "-framework IOKit"
        "-framework IOSurface"
        "-framework CoreFoundation"
    )
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    add_library(m2a_transport_kgsl STATIC
        src/transport/android_kgsl.c
    )
    target_include_directories(m2a_transport_kgsl
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(m2a_transport_kgsl PUBLIC m2a_core Threads::Threads)
    m2a_apply_c11_flags(m2a_transport_kgsl)
endif()

if(M2A_ENABLE_COMPILER)
    add_library(m2a_air STATIC
        src/air/air_bitcode.c
        src/air/air_intrinsics.c
        src/air/air_layout.c
        src/air/air_metallib.c
        src/air/air_module.c
        src/air/air_print.c
        src/air/air_stitch.c
        src/air/air_to_nir.c
    )
    target_include_directories(m2a_air
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/air"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(m2a_air PUBLIC m2a_mesa_purec)
    m2a_apply_c11_flags(m2a_air)

    add_library(m2a_compiler STATIC
        src/compiler/m2a_nir_lower_a7xx.c
        src/compiler/m2a_ir3_compile.c
        src/compiler/m2a_shader_cache.c
    )
    target_include_directories(m2a_compiler
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(m2a_compiler PUBLIC m2a_core m2a_air m2a_mesa_purec)
    m2a_apply_c11_flags(m2a_compiler)

    add_executable(m2a_air_sweep
        tools/air_sweep.c
    )
    target_include_directories(m2a_air_sweep
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/src/air"
    )
    target_link_libraries(m2a_air_sweep PRIVATE m2a_compiler m2a_air m2a_core m2a_mesa_purec)
    m2a_apply_c11_flags(m2a_air_sweep)
endif()

add_executable(m2a_compile_cli
    tools/m2a_compile_cli.c
)
target_include_directories(m2a_compile_cli
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/tier2_render/diff_pack"
)
m2a_apply_c11_flags(m2a_compile_cli)
target_link_libraries(m2a_compile_cli PRIVATE m2a_core)
if(M2A_ENABLE_COMPILER)
    target_compile_definitions(m2a_compile_cli PRIVATE M2A_ENABLE_COMPILER=1)
    target_include_directories(m2a_compile_cli PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/air")
    target_link_libraries(m2a_compile_cli PRIVATE m2a_compiler m2a_air m2a_mesa_purec Threads::Threads)
endif()
add_test(NAME tier1_compile_cli_help COMMAND m2a_compile_cli --help)
set_tests_properties(tier1_compile_cli_help PROPERTIES LABELS "tier1-fast")

add_subdirectory(tests/common)
add_subdirectory(tools/m2a_probe)
if(M2A_ENABLE_FAKE_TRANSPORT)
    add_executable(m2a_cb_replay_offline
        tools/m2a_cb_replay.c
    )
    target_include_directories(m2a_cb_replay_offline
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_compile_definitions(m2a_cb_replay_offline PRIVATE M2A_REPLAY_OFFLINE=1)
    target_link_libraries(m2a_cb_replay_offline
        PRIVATE
            m2a_core
            m2a_hw_common
            m2a_hw_dispatch
            m2a_transport_fake
            Threads::Threads
            m
    )
    m2a_apply_c11_flags(m2a_cb_replay_offline)
    add_test(NAME tier1_cb_replay_help COMMAND m2a_cb_replay_offline --help)
    set_tests_properties(tier1_cb_replay_help PROPERTIES LABELS "tier1-fast")

    add_subdirectory(tests/tier1_offline)
endif()
if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    add_subdirectory(tests/tier2_render/android_kgsl)
endif()
if(CMAKE_SYSTEM_NAME MATCHES "Darwin|iOS")
    add_subdirectory(src/plugin)
endif()
