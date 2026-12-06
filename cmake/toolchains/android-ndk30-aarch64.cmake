# Android NDK API 30+ (aarch64-linux-android) Pure-C11 Cross-Toolchain for metal2adreno
#
# Usage:
#   ANDROID_NDK_HOME=/path/to/ndk cmake -B build-android -G Ninja \
#       -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/android-ndk30-aarch64.cmake \
#       -DM2A_PROFILE=release
#   or pass -DANDROID_NDK_HOME=/path/to/ndk on the cmake command line.

if(DEFINED ANDROID_NDK_HOME AND NOT ANDROID_NDK_HOME STREQUAL "")
    set(_m2a_ndk_root "${ANDROID_NDK_HOME}")
elseif(DEFINED ENV{ANDROID_NDK_HOME} AND NOT "$ENV{ANDROID_NDK_HOME}" STREQUAL "")
    set(_m2a_ndk_root "$ENV{ANDROID_NDK_HOME}")
elseif(DEFINED ENV{ANDROID_NDK_ROOT} AND NOT "$ENV{ANDROID_NDK_ROOT}" STREQUAL "")
    set(_m2a_ndk_root "$ENV{ANDROID_NDK_ROOT}")
elseif(DEFINED ENV{NDK_HOME} AND NOT "$ENV{NDK_HOME}" STREQUAL "")
    set(_m2a_ndk_root "$ENV{NDK_HOME}")
else()
    message(FATAL_ERROR
        "Android NDK root not specified. Set ANDROID_NDK_HOME (CMake cache or environment) "
        "or ANDROID_NDK_ROOT / NDK_HOME pointing to NDK r30+.")
endif()

file(TO_CMAKE_PATH "${_m2a_ndk_root}" _m2a_ndk_root)
set(_m2a_ndk_toolchain "${_m2a_ndk_root}/build/cmake/android.toolchain.cmake")
if(NOT EXISTS "${_m2a_ndk_toolchain}")
    message(FATAL_ERROR "NDK toolchain not found at: ${_m2a_ndk_toolchain}")
endif()

set(ANDROID_NDK_HOME "${_m2a_ndk_root}" CACHE PATH "Path to Android NDK" FORCE)

if(NOT DEFINED ANDROID_ABI OR ANDROID_ABI STREQUAL "")
    set(ANDROID_ABI "arm64-v8a" CACHE STRING "Android ABI" FORCE)
endif()

if(NOT DEFINED ANDROID_PLATFORM OR ANDROID_PLATFORM STREQUAL "")
    set(ANDROID_PLATFORM "android-30" CACHE STRING "Android API level" FORCE)
endif()

# Pure C11 build: no C++ STL required
if(NOT DEFINED ANDROID_STL OR ANDROID_STL STREQUAL "")
    set(ANDROID_STL "none" CACHE STRING "Android STL" FORCE)
endif()

set(CMAKE_C_STANDARD 11 CACHE STRING "C standard" FORCE)
set(CMAKE_C_STANDARD_REQUIRED ON CACHE BOOL "Require C11" FORCE)
set(CMAKE_C_EXTENSIONS OFF CACHE BOOL "Disable compiler extensions" FORCE)

include("${_m2a_ndk_toolchain}")
