#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

MAC_HOST="${M2A_MAC_HOST:-}"
PROFILE="${M2A_PROFILE:-release}"
BUILD_DIR="${REPO_ROOT}/.cache/build-ios-arm64e"
REMOTE_DIR="/tmp/m2a-mac/ios-build"
CLEAN=0
KEEP_REMOTE=0
C_ONLY=0
ENABLE_COMPILER=0
MESA_DIR=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]
  --host <ssh-target>    Build remotely on macOS host (default: \$M2A_MAC_HOST)
  --profile <profile>    M2A_PROFILE value (default: release)
  --build-dir <dir>      Local build directory on Darwin (default: .cache/build-ios-arm64e)
  --remote-dir <dir>     Remote staging directory when using --host (default: /tmp/m2a-mac/ios-build)
  --enable-compiler      Build with M2A_ENABLE_COMPILER=ON using pure-C Mesa archives
  --mesa-dir <dir>       Path to pure-C Mesa output tree on Darwin (implies --enable-compiler)
  --c-only               Build only C targets (m2a_core, m2a_hw_a7xx, m2a_transport_ios, m2a_probe)
  --clean                Remove build directory before configuring
  --keep-remote          Do not remove remote staging directory after build
  -h, --help             Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --host)
            MAC_HOST="$2"
            shift 2
            ;;
        --profile)
            PROFILE="$2"
            shift 2
            ;;
        --build-dir)
            BUILD_DIR="$2"
            shift 2
            ;;
        --remote-dir)
            REMOTE_DIR="$2"
            shift 2
            ;;
        --enable-compiler)
            ENABLE_COMPILER=1
            shift
            ;;
        --mesa-dir)
            ENABLE_COMPILER=1
            MESA_DIR="$2"
            shift 2
            ;;
        --c-only)
            C_ONLY=1
            shift
            ;;
        --clean)
            CLEAN=1
            shift
            ;;
        --keep-remote)
            KEEP_REMOTE=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

run_darwin_build() {
    local src_dir="$1"
    local out_dir="$2"
    local profile="$3"
    local clean="$4"
    local c_only="$5"
    local enable_compiler="$6"
    local mesa_dir="$7"

    export PATH="/opt/homebrew/bin:/usr/local/bin:/Applications/CLion.app/Contents/bin/cmake/mac/aarch64/bin:/Applications/CLion.app/Contents/bin/ninja/mac/aarch64:${PATH}"

    local cmake_bin
    cmake_bin="$(command -v cmake || true)"
    if [[ -z "${cmake_bin}" ]]; then
        echo "ERROR: cmake not found in PATH" >&2
        exit 1
    fi

    local gen_args=()
    if command -v ninja >/dev/null 2>&1; then
        gen_args=(-G Ninja)
    fi

    local sdk_path
    sdk_path="$(xcrun --sdk iphoneos --show-sdk-path)"
    echo "iPhoneOS SDK: ${sdk_path}"
    echo "CMake: $("${cmake_bin}" --version | head -n1)"

    if [[ "${clean}" -eq 1 ]]; then
        rm -rf "${out_dir}"
    fi
    mkdir -p "${out_dir}"

    local compiler_args=(-DM2A_ENABLE_COMPILER=OFF)
    if [[ "${enable_compiler}" -eq 1 ]]; then
        compiler_args=(-DM2A_ENABLE_COMPILER=ON)
        if [[ -n "${mesa_dir}" ]]; then
            compiler_args+=(-DM2A_MESA_PUREC_DIR="${mesa_dir}")
        fi
    fi

    IOS_SDK_PATH="${sdk_path}" "${cmake_bin}" -S "${src_dir}" -B "${out_dir}" "${gen_args[@]}" \
        -DCMAKE_TOOLCHAIN_FILE="${src_dir}/cmake/toolchains/ios-arm64e.cmake" \
        -DM2A_PROFILE="${profile}" \
        "${compiler_args[@]}"

    local build_targets=(m2a_core m2a_hw_a7xx m2a_transport_ios m2a_probe)
    if [[ "${enable_compiler}" -eq 1 ]]; then
        build_targets+=(m2a_air m2a_compiler)
    fi
    if [[ "${c_only}" -eq 0 ]]; then
        build_targets+=(Metal2Adreno)
    fi

    "${cmake_bin}" --build "${out_dir}" --target "${build_targets[@]}" -j8

    echo "=== Mach-O Artifact Inspection ==="
    local probe_bin="${out_dir}/tools/m2a_probe/m2a_probe.app/m2a_probe"
    if [[ ! -e "${probe_bin}" ]]; then
        probe_bin="${out_dir}/tools/m2a_probe/m2a_probe"
    fi
    local targets=(
        "${out_dir}/libm2a_core.a"
        "${out_dir}/libm2a_hw_a7xx.a"
        "${out_dir}/libm2a_transport_ios.a"
        "${probe_bin}"
    )
    if [[ "${enable_compiler}" -eq 1 ]]; then
        targets+=("${out_dir}/libm2a_air.a" "${out_dir}/libm2a_compiler.a")
    fi
    if [[ "${c_only}" -eq 0 ]]; then
        targets+=("${out_dir}/src/plugin/Metal2Adreno.bundle/Metal2Adreno")
    fi

    local fail_cpp=0
    for t in "${targets[@]}"; do
        if [[ ! -e "${t}" ]]; then
            echo "MISSING: ${t}" >&2
            continue
        fi
        echo "--- ${t} ---"
        file "${t}"
        if [[ "${t}" == *.a ]]; then
            lipo -info "${t}" || true
        else
            if ! file "${t}" | grep -q "arm64e"; then
                echo "ERROR: expected arm64e Mach-O for ${t}" >&2
                fail_cpp=1
            fi
            otool -L "${t}"
            if otool -L "${t}" | grep -q "libc++"; then
                echo "ERROR: forbidden libc++ dependency found in ${t}" >&2
                fail_cpp=1
            fi
            if nm -u "${t}" 2>/dev/null | grep -qE "libc\+\+|__gxx_personality|__cxa_|^[[:space:]]*_?_Z"; then
                echo "ERROR: forbidden C++ runtime symbol found in ${t}" >&2
                fail_cpp=1
            fi
            echo "nm -u C++ symbol check: 0 C++ symbols (total undefined: $(nm -u "${t}" 2>/dev/null | wc -l | tr -d ' '))"
            otool -l "${t}" | grep -A 4 "LC_BUILD_VERSION" || true
            if ! otool -l "${t}" | grep -q "minos 27.0"; then
                echo "ERROR: expected minos 27.0 in ${t}" >&2
                fail_cpp=1
            fi
            otool -l "${t}" | grep -E "cmd LC_SEGMENT_64|segname|align" | head -n 16 || true
            codesign -dv "${t}" 2>&1 || true
        fi
    done
    if [[ "${fail_cpp}" -ne 0 ]]; then
        exit 1
    fi
}

if [[ "$(uname -s)" == "Darwin" && -z "${MAC_HOST}" ]]; then
    run_darwin_build "${REPO_ROOT}" "${BUILD_DIR}" "${PROFILE}" "${CLEAN}" "${C_ONLY}" "${ENABLE_COMPILER}" "${MESA_DIR}"
    exit 0
fi

if [[ -z "${MAC_HOST}" ]]; then
    echo "ERROR: Not running on Darwin and neither --host nor M2A_MAC_HOST was provided." >&2
    exit 2
fi

echo "Syncing repository to ${MAC_HOST}:${REMOTE_DIR}/src ..."
ssh "${MAC_HOST}" "rm -rf '${REMOTE_DIR}/src' && mkdir -p '${REMOTE_DIR}/src' '${REMOTE_DIR}/build'"
tar -C "${REPO_ROOT}" \
    --exclude='.git' \
    --exclude='.cache' \
    --exclude='build' \
    --exclude='build-*' \
    --exclude='*.metallib' \
    --exclude='*.o' \
    -cf - . | ssh "${MAC_HOST}" "tar -C '${REMOTE_DIR}/src' -xf -"

REMOTE_SCRIPT="$(declare -f run_darwin_build)
set -euo pipefail
run_darwin_build '${REMOTE_DIR}/src' '${REMOTE_DIR}/build' '${PROFILE}' '${CLEAN}' '${C_ONLY}' '${ENABLE_COMPILER}' '${MESA_DIR}'
"

set +e
ssh "${MAC_HOST}" "bash -s" <<< "${REMOTE_SCRIPT}"
RC=$?
set -e

if [[ "${KEEP_REMOTE}" -eq 0 ]]; then
    ssh "${MAC_HOST}" "rm -rf '${REMOTE_DIR}'" || true
fi

exit "${RC}"
