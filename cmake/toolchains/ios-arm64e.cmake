# iOS 27+ (arm64e-apple-ios27.0) Pure-C11 + Non-ARC ObjC Cross-Toolchain for metal2adreno
#
# Usage:
#   IOS_SDK_PATH=/path/to/iPhoneOS27.0.sdk cmake -B build-ios -G Ninja \
#       -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/ios-arm64e.cmake \
#       -DM2A_PROFILE=release

set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_SYSTEM_PROCESSOR arm64e)

if(DEFINED IOS_SDK_PATH AND NOT IOS_SDK_PATH STREQUAL "")
    set(_m2a_ios_sdk "${IOS_SDK_PATH}")
elseif(DEFINED ENV{IOS_SDK_PATH} AND NOT "$ENV{IOS_SDK_PATH}" STREQUAL "")
    set(_m2a_ios_sdk "$ENV{IOS_SDK_PATH}")
elseif(DEFINED CMAKE_OSX_SYSROOT AND NOT CMAKE_OSX_SYSROOT STREQUAL "")
    set(_m2a_ios_sdk "${CMAKE_OSX_SYSROOT}")
elseif(APPLE)
    execute_process(
        COMMAND xcrun --sdk iphoneos --show-sdk-path
        OUTPUT_VARIABLE _m2a_ios_sdk
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
endif()

if(NOT DEFINED _m2a_ios_sdk OR _m2a_ios_sdk STREQUAL "")
    message(FATAL_ERROR
        "iOS SDK path not specified. Set IOS_SDK_PATH (CMake cache or environment) "
        "or CMAKE_OSX_SYSROOT pointing to iPhoneOS27.0.sdk.")
endif()

file(TO_CMAKE_PATH "${_m2a_ios_sdk}" _m2a_ios_sdk)
set(CMAKE_OSX_SYSROOT "${_m2a_ios_sdk}" CACHE PATH "iOS SDK sysroot" FORCE)
set(CMAKE_OSX_ARCHITECTURES "arm64e" CACHE STRING "iOS target architecture" FORCE)
set(CMAKE_OSX_DEPLOYMENT_TARGET "27.0" CACHE STRING "Minimum iOS deployment version" FORCE)

if(NOT DEFINED CMAKE_C_COMPILER)
    set(CMAKE_C_COMPILER clang)
endif()
if(NOT DEFINED CMAKE_OBJC_COMPILER)
    set(CMAKE_OBJC_COMPILER clang)
endif()

set(CMAKE_C_STANDARD 11 CACHE STRING "C standard" FORCE)
set(CMAKE_C_STANDARD_REQUIRED ON CACHE BOOL "Require C11" FORCE)
set(CMAKE_C_EXTENSIONS OFF CACHE BOOL "Disable C compiler extensions" FORCE)

# Strictly non-ARC Objective-C (-fno-objc-arc) and 4 KiB page alignment for target Mach-O
set(_m2a_ios_target_flags "-target arm64e-apple-ios27.0 -isysroot ${_m2a_ios_sdk}")
set(CMAKE_C_FLAGS_INIT "${_m2a_ios_target_flags} -D_DARWIN_C_SOURCE -std=c11 -Wall -Wextra -Werror")
set(CMAKE_OBJC_FLAGS_INIT "${_m2a_ios_target_flags} -D_DARWIN_C_SOURCE -fno-objc-arc -fblocks -Wall -Wextra -Werror")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_m2a_ios_target_flags} -Wl,-segalign,0x1000")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_m2a_ios_target_flags} -Wl,-segalign,0x1000")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_m2a_ios_target_flags} -Wl,-segalign,0x1000")

set(CMAKE_FIND_ROOT_PATH "${_m2a_ios_sdk}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
