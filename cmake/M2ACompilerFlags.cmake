# Strict C11 compiler flags and sanitizer profile configuration for metal2adreno

set(M2A_PROFILE "tier1-asan" CACHE STRING "Build profile: tier1-asan, tier1-tsan, debug, release")
set_property(CACHE M2A_PROFILE PROPERTY STRINGS tier1-asan tier1-tsan debug release)

function(m2a_apply_c11_flags target_name)
    set_target_properties(${target_name} PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )

    target_compile_definitions(${target_name} PRIVATE _POSIX_C_SOURCE=200809L)

    target_compile_options(${target_name} PRIVATE
        -Wall
        -Wextra
        -Werror
        -Wshadow
        -Wconversion
        -Wstrict-prototypes
        -Wmissing-prototypes
        -Wformat=2
    )

    if(M2A_PROFILE STREQUAL "tier1-asan")
        target_compile_definitions(${target_name} PRIVATE M2A_CONFIG_DEBUG=1 M2A_HAS_ASAN=1)
        target_compile_options(${target_name} PRIVATE
            -O1 -g -fno-omit-frame-pointer
            -fsanitize=address,undefined
            -fno-sanitize-recover=all
        )
        if(CMAKE_C_COMPILER_ID MATCHES "Clang" OR CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL "12.0")
            target_compile_options(${target_name} PRIVATE -ftrivial-auto-var-init=pattern)
        endif()
        target_link_options(${target_name} INTERFACE -fsanitize=address,undefined -fno-sanitize-recover=all)
    elseif(M2A_PROFILE STREQUAL "tier1-tsan")
        target_compile_definitions(${target_name} PRIVATE M2A_CONFIG_DEBUG=1 M2A_HAS_TSAN=1)
        target_compile_options(${target_name} PRIVATE
            -O1 -g -fno-omit-frame-pointer
            -fsanitize=thread
        )
        if(CMAKE_C_COMPILER_ID MATCHES "Clang" OR CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL "12.0")
            target_compile_options(${target_name} PRIVATE -ftrivial-auto-var-init=pattern)
        endif()
        target_link_options(${target_name} INTERFACE -fsanitize=thread)
    elseif(M2A_PROFILE STREQUAL "debug")
        target_compile_definitions(${target_name} PRIVATE M2A_CONFIG_DEBUG=1)
        target_compile_options(${target_name} PRIVATE -O0 -g -fno-omit-frame-pointer)
        if(CMAKE_C_COMPILER_ID MATCHES "Clang" OR CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL "12.0")
            target_compile_options(${target_name} PRIVATE -ftrivial-auto-var-init=pattern)
        endif()
    elseif(M2A_PROFILE STREQUAL "release")
        target_compile_options(${target_name} PRIVATE -O2)
        if(CMAKE_C_COMPILER_ID MATCHES "Clang" OR CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL "12.0")
            target_compile_options(${target_name} PRIVATE -ftrivial-auto-var-init=zero)
        endif()
    else()
        message(FATAL_ERROR "Unknown M2A_PROFILE: ${M2A_PROFILE}")
    endif()
endfunction()
