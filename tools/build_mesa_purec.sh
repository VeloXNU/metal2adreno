#!/usr/bin/env bash
set -euo pipefail

# Reproducible pure-C11 static build of Mesa 25.0.7:
# produces libnir.a, libfreedreno_ir3.a (libir3.a), libfreedreno_layout.a (libfdl.a),
# and libmesa_util.a (plus support archives) with 0 .cpp/.cc runtime objects.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

MESA_TARBALL=""
MESA_SRC_IN=""
OUT_DIR="${REPO_ROOT}/.cache/mesa-purec"
CC_BIN="${CC:-cc}"
PYTHON_BIN="${PYTHON3:-}"
CROSS_FILE=""
IOS_SDK=""
IOS_TARGET=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --tarball)    MESA_TARBALL="$2"; shift 2 ;;
        --src)        MESA_SRC_IN="$2"; shift 2 ;;
        --out)        OUT_DIR="$2"; shift 2 ;;
        --cc)         CC_BIN="$2"; shift 2 ;;
        --python)     PYTHON_BIN="$2"; shift 2 ;;
        --cross-file) CROSS_FILE="$2"; shift 2 ;;
        --ios)        IOS_TARGET=1; shift ;;
        --ios-sdk)    IOS_TARGET=1; IOS_SDK="$2"; shift 2 ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

# Auto-detect local cached Mesa tarball if neither --tarball nor --src was given
if [[ -z "${MESA_TARBALL}" && -z "${MESA_SRC_IN}" ]]; then
    for cand in \
        "${REPO_ROOT}/../../.cache/gate0/air/mesa-25.0.7.tar.xz" \
        "${REPO_ROOT}/../../../.cache/gate0/air/mesa-25.0.7.tar.xz" \
        "${REPO_ROOT}/.cache/mesa-25.0.7.tar.xz"; do
        if [[ -f "${cand}" ]]; then
            MESA_TARBALL="${cand}"
            break
        fi
    done
fi

# Prefer a Python interpreter that has mako + yaml installed
if [[ -z "${PYTHON_BIN}" ]]; then
    for py in \
        "$(command -v python3)" \
        "${REPO_ROOT}/../../.cache/gate0/air/venv/bin/python3" \
        "${REPO_ROOT}/../../../.cache/gate0/air/venv/bin/python3"; do
        if [[ -x "${py}" ]] && "${py}" -c 'import mako, yaml' 2>/dev/null; then
            PYTHON_BIN="${py}"
            break
        fi
    done
fi

if [[ -z "${PYTHON_BIN}" ]]; then
    echo "error: python3 with mako and pyyaml is required" >&2
    exit 1
fi

SRC_DIR="${OUT_DIR}/src"
BUILD_DIR="${OUT_DIR}/build"
PATCH_DIR="${REPO_ROOT}/third_party/mesa-patches"

mkdir -p "${OUT_DIR}"

if [[ ! -f "${SRC_DIR}/.m2a_patched" ]]; then
    rm -rf "${SRC_DIR}"
    mkdir -p "${SRC_DIR}"
    if [[ -n "${MESA_SRC_IN}" ]]; then
        cp -a "${MESA_SRC_IN}/." "${SRC_DIR}/"
    elif [[ -n "${MESA_TARBALL}" ]]; then
        tar -xf "${MESA_TARBALL}" --strip-components=1 -C "${SRC_DIR}"
    else
        echo "error: provide --tarball PATH or --src DIR to Mesa 25.0.7" >&2
        exit 1
    fi
    for p in "${PATCH_DIR}"/*.patch; do
        echo "Applying $(basename "${p}")..."
        patch -d "${SRC_DIR}" -p1 < "${p}"
    done
    # Guard __GLIBC_USE() against non-glibc preprocessors (e.g. AppleClang on Darwin/iOS)
    "${PYTHON_BIN}" - "${SRC_DIR}" <<'PYEOF'
import os, sys
path = os.path.join(sys.argv[1], "src/c11/threads.h")
if os.path.exists(path):
    txt = open(path, "r").read()
    old = (
        "#  if defined(__GLIBC__) && __GLIBC_USE(ISOC23) && !defined(__cplusplus)\n"
        "#    define C11_LIBC_HAS_CALL_ONCE 1\n"
        "#  else\n"
        "typedef pthread_once_t  once_flag;\n"
        "#    define ONCE_FLAG_INIT PTHREAD_ONCE_INIT\n"
        "#  endif"
    )
    new = (
        "#  if defined(__GLIBC__) && defined(__GLIBC_USE) && !defined(__cplusplus)\n"
        "#    if __GLIBC_USE(ISOC23)\n"
        "#      define C11_LIBC_HAS_CALL_ONCE 1\n"
        "#    endif\n"
        "#  endif\n"
        "#  ifndef C11_LIBC_HAS_CALL_ONCE\n"
        "typedef pthread_once_t  once_flag;\n"
        "#    define ONCE_FLAG_INIT PTHREAD_ONCE_INIT\n"
        "#  endif"
    )
    if old in txt:
        open(path, "w").write(txt.replace(old, new, 1))
dc_path = os.path.join(sys.argv[1], "src/freedreno/ir3/ir3_disk_cache.c")
if os.path.exists(dc_path):
    dc_txt = open(dc_path, "r").read()
    dc_old = (
        "void\n"
        "ir3_disk_cache_init(struct ir3_compiler *compiler)\n"
        "{\n"
        "   if (ir3_shader_debug & IR3_DBG_NOCACHE)\n"
        "      return;"
    )
    dc_new = (
        "void\n"
        "ir3_disk_cache_init(struct ir3_compiler *compiler)\n"
        "{\n"
        "#ifndef HAVE_DL_ITERATE_PHDR\n"
        "   (void)compiler;\n"
        "   return;\n"
        "#else\n"
        "   if (ir3_shader_debug & IR3_DBG_NOCACHE)\n"
        "      return;"
    )
    if dc_old in dc_txt and "#ifndef HAVE_DL_ITERATE_PHDR" not in dc_txt:
        dc_txt = dc_txt.replace(dc_old, dc_new, 1)
        dc_txt = dc_txt.replace(
            "   compiler->disk_cache = disk_cache_create(renderer, timestamp, driver_flags);\n}",
            "   compiler->disk_cache = disk_cache_create(renderer, timestamp, driver_flags);\n#endif\n}",
            1,
        )
        open(dc_path, "w").write(dc_txt)
PYEOF
    touch "${SRC_DIR}/.m2a_patched"
fi

export PATH="$(dirname "${PYTHON_BIN}"):${PATH}"
if [[ "$(uname -s)" == "Darwin" ]]; then
    for keg_bin in /opt/homebrew/opt/bison/bin /opt/homebrew/opt/flex/bin /usr/local/opt/bison/bin; do
        if [[ -d "${keg_bin}" ]]; then
            export PATH="${keg_bin}:${PATH}"
        fi
    done
fi
export CC="${CC_BIN}"

MESON_CROSS_ARGS=()
if [[ "${IOS_TARGET}" -eq 1 ]]; then
    if [[ -z "${IOS_SDK}" ]]; then
        IOS_SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
    fi
    if [[ -z "${CROSS_FILE}" ]]; then
        CROSS_FILE="${OUT_DIR}/ios-arm64e.meson.cross"
        cat > "${CROSS_FILE}" <<EOF
[binaries]
c = 'clang'
cpp = 'clang++'
objc = 'clang'
ar = 'ar'
strip = 'strip'

[built-in options]
c_args = ['-target', 'arm64e-apple-ios27.0', '-isysroot', '${IOS_SDK}', '-miphoneos-version-min=27.0']
c_link_args = ['-target', 'arm64e-apple-ios27.0', '-isysroot', '${IOS_SDK}', '-miphoneos-version-min=27.0']
cpp_args = ['-target', 'arm64e-apple-ios27.0', '-isysroot', '${IOS_SDK}', '-miphoneos-version-min=27.0']
cpp_link_args = ['-target', 'arm64e-apple-ios27.0', '-isysroot', '${IOS_SDK}', '-miphoneos-version-min=27.0']
objc_args = ['-target', 'arm64e-apple-ios27.0', '-isysroot', '${IOS_SDK}', '-miphoneos-version-min=27.0']
objc_link_args = ['-target', 'arm64e-apple-ios27.0', '-isysroot', '${IOS_SDK}', '-miphoneos-version-min=27.0']

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
EOF
    fi
fi

if [[ -n "${CROSS_FILE}" ]]; then
    MESON_CROSS_ARGS+=(--cross-file "${CROSS_FILE}")
fi

MESON_DRIVER_ARGS=(-Dgallium-drivers=freedreno)
if [[ "${IOS_TARGET}" -eq 1 ]]; then
    MESON_DRIVER_ARGS=(-Dgallium-drivers= -Dtools=freedreno)
fi

if [[ ! -f "${BUILD_DIR}/build.ninja" ]]; then
    meson setup "${BUILD_DIR}" "${SRC_DIR}" \
        "${MESON_CROSS_ARGS[@]}" \
        --wrap-mode=nodownload \
        -Dbuildtype=debugoptimized \
        -Ddefault_library=static \
        -Dplatforms= \
        "${MESON_DRIVER_ARGS[@]}" \
        -Dfreedreno-kmds=msm \
        -Dvulkan-drivers= \
        -Dopengl=false \
        -Dgles1=disabled \
        -Dgles2=disabled \
        -Dglx=disabled \
        -Degl=disabled \
        -Dgbm=disabled \
        -Dglvnd=disabled \
        -Dllvm=disabled \
        -Dexpat=disabled \
        -Dzstd=disabled \
        -Dxmlconfig=disabled \
        -Dshader-cache=disabled \
        -Dlibunwind=disabled \
        -Dvalgrind=disabled \
        -Dlmsensors=disabled \
        -Dbuild-tests=false
fi

TARGETS=(
    "src/compiler/nir/libnir.a"
    "src/compiler/libcompiler.a"
    "src/compiler/isaspec/libisaspec.a"
    "src/freedreno/ir3/libfreedreno_ir3.a"
    "src/freedreno/fdl/libfreedreno_layout.a"
    "src/freedreno/common/libfreedreno_common.a"
    "src/freedreno/isa/libir3encode.a"
    "src/util/libmesa_util.a"
    "src/c11/impl/libmesa_util_c11.a"
    "src/util/blake3/libblake3.a"
)
if grep -q "src/util/libmesa_util_sse41.a" "${BUILD_DIR}/build.ninja" 2>/dev/null; then
    TARGETS+=("src/util/libmesa_util_sse41.a")
fi

ninja -C "${BUILD_DIR}" "${TARGETS[@]}"

# Flatten thin archives into standalone static archives in ${OUT_DIR}/lib/
# so downstream linkers do not depend on object file paths or C++ objects.
LIB_DIR="${OUT_DIR}/lib"
mkdir -p "${LIB_DIR}"
for t in "${TARGETS[@]}"; do
    base="$(basename "${t}")"
    case "${base}" in
        libfreedreno_ir3.a)    out_name="libir3.a" ;;
        libfreedreno_layout.a) out_name="libfdl.a" ;;
        *)                     out_name="${base}" ;;
    esac
    objs=$(ar -t "${BUILD_DIR}/${t}" | grep -v '^__.SYMDEF' || true)
    if echo "${objs}" | grep -qE '\.(cpp|cc|cxx)'; then
        echo "ERROR: C++ object found in ${t}:" >&2
        echo "${objs}" | grep -E '\.(cpp|cc|cxx)' >&2
        exit 1
    fi
    rm -f "${LIB_DIR}/${out_name}"
    if [[ "$(head -c 7 "${BUILD_DIR}/${t}" 2>/dev/null || true)" == "!<thin>" ]]; then
        (cd "${BUILD_DIR}" && ar crs "${LIB_DIR}/${out_name}" ${objs})
    else
        cp -f "${BUILD_DIR}/${t}" "${LIB_DIR}/${out_name}"
        ranlib "${LIB_DIR}/${out_name}"
    fi
done

echo "Pure-C Mesa 25.0.7 libraries built and verified (0 .cpp/.cc objects) in ${LIB_DIR}"
