enable_language(OBJC)

add_library(Metal2Adreno MODULE
    M2ADevice.m
    M2ACommandQueue.m
    M2AResources.m
)

set_target_properties(Metal2Adreno PROPERTIES
    BUNDLE TRUE
    BUNDLE_EXTENSION "bundle"
    OUTPUT_NAME "Metal2Adreno"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
    XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC "NO"
)

target_include_directories(Metal2Adreno
    PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_compile_options(Metal2Adreno PRIVATE
    $<$<COMPILE_LANGUAGE:OBJC>:-fno-objc-arc -fblocks $<$<NOT:$<CONFIG:Debug>>:-O2> -Wall -Wextra -Werror -Wno-unguarded-availability-new -Wno-unguarded-availability -Wshadow -Wformat=2>
)

target_link_libraries(Metal2Adreno
    PRIVATE
        m2a_core
        m2a_hw_common
        m2a_hw_dispatch
        m2a_transport_ios
        "-framework Metal"
        "-framework Foundation"
        "-framework IOKit"
        "-framework IOSurface"
        "-framework CoreFoundation"
)

if(M2A_ENABLE_COMPILER)
    target_compile_definitions(Metal2Adreno PRIVATE M2A_ENABLE_COMPILER=1)
    target_link_libraries(Metal2Adreno PRIVATE m2a_compiler m2a_air)
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Darwin|iOS")
    target_link_options(Metal2Adreno PRIVATE -Wl,-segalign,0x1000)
endif()
