# Imported pure-C11 Mesa 25.0.7 static archives (libnir, libir3, libfdl, libmesa_util)
# Built reproducibly via tools/build_mesa_purec.sh with zero .cpp/.cc objects.

set(M2A_MESA_PUREC_DIR "${CMAKE_SOURCE_DIR}/.cache/mesa-purec" CACHE PATH
    "Path to pure-C11 Mesa 25.0.7 output tree (.cache/mesa-purec)")

if(NOT EXISTS "${M2A_MESA_PUREC_DIR}/lib/libnir.a" OR
   NOT EXISTS "${M2A_MESA_PUREC_DIR}/lib/libir3.a" OR
   NOT EXISTS "${M2A_MESA_PUREC_DIR}/lib/libfdl.a" OR
   NOT EXISTS "${M2A_MESA_PUREC_DIR}/lib/libmesa_util.a")
    message(STATUS "Pure-C11 Mesa archives missing in ${M2A_MESA_PUREC_DIR}; running tools/build_mesa_purec.sh...")
    execute_process(
        COMMAND "${CMAKE_SOURCE_DIR}/tools/build_mesa_purec.sh"
                --cc "${CMAKE_C_COMPILER}"
                --out "${M2A_MESA_PUREC_DIR}"
        RESULT_VARIABLE _mesa_rc
    )
    if(NOT _mesa_rc EQUAL 0)
        message(FATAL_ERROR "tools/build_mesa_purec.sh failed with exit code ${_mesa_rc}")
    endif()
endif()

add_library(m2a_mesa_purec INTERFACE)

target_compile_definitions(m2a_mesa_purec INTERFACE
    HAVE_PTHREAD
    HAVE_STRTOD_L
    HAVE_STRTOF
    HAVE_STRTOK_R
    HAVE_STRUCT_TIMESPEC
    HAVE_ZLIB
    HAVE_FUNC_ATTRIBUTE_CONST
    HAVE_FUNC_ATTRIBUTE_FLATTEN
    HAVE_FUNC_ATTRIBUTE_FORMAT
    HAVE_FUNC_ATTRIBUTE_MALLOC
    HAVE_FUNC_ATTRIBUTE_NORETURN
    HAVE_FUNC_ATTRIBUTE_PACKED
    HAVE_FUNC_ATTRIBUTE_PURE
    HAVE_FUNC_ATTRIBUTE_RETURNS_NONNULL
    HAVE_FUNC_ATTRIBUTE_UNUSED
    HAVE_FUNC_ATTRIBUTE_VISIBILITY
    HAVE_FUNC_ATTRIBUTE_WARN_UNUSED_RESULT
    HAVE_FUNC_ATTRIBUTE_WEAK
    HAVE___BUILTIN_BSWAP32
    HAVE___BUILTIN_BSWAP64
    HAVE___BUILTIN_CLZ
    HAVE___BUILTIN_CLZLL
    HAVE___BUILTIN_CTZ
    HAVE___BUILTIN_EXPECT
    HAVE___BUILTIN_FFS
    HAVE___BUILTIN_FFSLL
    HAVE___BUILTIN_POPCOUNT
    HAVE___BUILTIN_POPCOUNTLL
    HAVE___BUILTIN_TYPES_COMPATIBLE_P
    HAVE___BUILTIN_UNREACHABLE
    UTIL_ARCH_LITTLE_ENDIAN=1
    UTIL_ARCH_BIG_ENDIAN=0
    __STDC_CONSTANT_MACROS
    __STDC_FORMAT_MACROS
    __STDC_LIMIT_MACROS
)

if(APPLE)
    target_compile_definitions(m2a_mesa_purec INTERFACE
        HAVE_BSD_QSORT_R
    )
else()
    target_compile_definitions(m2a_mesa_purec INTERFACE
        _GNU_SOURCE
        HAVE_ENDIAN_H
        HAVE_REALLOCARRAY
        HAVE_SECURE_GETENV
        HAVE_TIMESPEC_GET
        HAVE_GNU_QSORT_R
        HAVE_FUNC_ATTRIBUTE_ALIAS
    )
endif()

target_include_directories(m2a_mesa_purec SYSTEM INTERFACE
    "${M2A_MESA_PUREC_DIR}/src/include"
    "${M2A_MESA_PUREC_DIR}/src/src"
    "${M2A_MESA_PUREC_DIR}/src/src/compiler"
    "${M2A_MESA_PUREC_DIR}/src/src/compiler/nir"
    "${M2A_MESA_PUREC_DIR}/src/src/freedreno"
    "${M2A_MESA_PUREC_DIR}/src/src/freedreno/common"
    "${M2A_MESA_PUREC_DIR}/src/src/freedreno/ir3"
    "${M2A_MESA_PUREC_DIR}/src/src/util"
    "${M2A_MESA_PUREC_DIR}/build/src"
    "${M2A_MESA_PUREC_DIR}/build/src/compiler"
    "${M2A_MESA_PUREC_DIR}/build/src/compiler/nir"
    "${M2A_MESA_PUREC_DIR}/build/src/freedreno/registers"
    "${M2A_MESA_PUREC_DIR}/build/src/freedreno/ir3"
    "${M2A_MESA_PUREC_DIR}/build/src/util"
)

set(_m2a_mesa_libs
    "${M2A_MESA_PUREC_DIR}/lib/libir3.a"
    "${M2A_MESA_PUREC_DIR}/lib/libnir.a"
    "${M2A_MESA_PUREC_DIR}/lib/libcompiler.a"
    "${M2A_MESA_PUREC_DIR}/lib/libfdl.a"
    "${M2A_MESA_PUREC_DIR}/lib/libfreedreno_common.a"
    "${M2A_MESA_PUREC_DIR}/lib/libir3encode.a"
    "${M2A_MESA_PUREC_DIR}/lib/libisaspec.a"
    "${M2A_MESA_PUREC_DIR}/lib/libmesa_util.a"
    "${M2A_MESA_PUREC_DIR}/lib/libmesa_util_c11.a"
    "${M2A_MESA_PUREC_DIR}/lib/libblake3.a"
)

if(EXISTS "${M2A_MESA_PUREC_DIR}/lib/libmesa_util_sse41.a")
    list(APPEND _m2a_mesa_libs "${M2A_MESA_PUREC_DIR}/lib/libmesa_util_sse41.a")
endif()

if(UNIX AND NOT APPLE)
    target_link_libraries(m2a_mesa_purec INTERFACE
        "-Wl,--start-group"
        ${_m2a_mesa_libs}
        "-Wl,--end-group"
        Threads::Threads
        z
        m
        ${CMAKE_DL_LIBS}
    )
else()
    target_link_libraries(m2a_mesa_purec INTERFACE
        ${_m2a_mesa_libs}
        Threads::Threads
        z
        m
        ${CMAKE_DL_LIBS}
    )
endif()
