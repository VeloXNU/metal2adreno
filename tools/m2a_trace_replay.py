#!/usr/bin/env python3
"""Pure-stdlib M2AT trace builder, usb-kernel.log reconstructor, and dual-target replayer.

Capabilities:
  1. Unwrap universal 0xCAFEBABE Fat metallibs (including 21-slice Apple archives)
     and 0xFEEDFACF Mach-O containers to raw MTLB AIR slices.
  2. Compile shader functions via `m2a_compile_cli` and pack declarative multi-RP
     JSON specs or built-in repro presets (`springboard_rp0_rp1`, `iconservices_rp1_rp2`)
     into self-contained `.m2at` binary traces.
  3. Parse `M2A_GPU_TRACE_BEGIN` / `M2A_GPU_TRACE_CHUNK` / `M2A_GPU_TRACE_END` blocks
     from `usb-kernel.log` (`--from-log`), verify CRC32, resolve shaders against
     `.cache/gate0/air/` metallibs, and reconstruct full replayable `.m2at` files.
  4. Replay `.m2at` via `--offline` (`m2a_cb_replay_offline`), `--android`
     (`m2a_cb_replay_kgsl` via adb), or `--both` (side-by-side comparison).

Pure Python 3 standard library only.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from typing import Any, Dict, List, Optional, Sequence, Tuple

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(TOOLS_DIR)

# ---------------------------------------------------------------------------
# Binary ABI constants & structs (must match include/m2a/m2a_cb_trace.h)
# ---------------------------------------------------------------------------

M2A_CB_TRACE_MAGIC = 0x5441324D  # 'M2AT'
M2A_CB_TRACE_META_MAGIC = 0x4D32414D  # 'M2AM'
M2A_CB_TRACE_VERSION = 1

M2A_PACK_STAGE_VERTEX = 1
M2A_PACK_STAGE_FRAGMENT = 2
M2A_PACK_STAGE_COMPUTE = 3

M2A_CBLOB_MAGIC = 0x4D324342  # 'M2CB'

M2A_TRACE_OP_DRAW = 0
M2A_TRACE_OP_DISPATCH = 1

M2A_TRACE_STAGE_VB = 0
M2A_TRACE_STAGE_VS = 1
M2A_TRACE_STAGE_FS = 2
M2A_TRACE_STAGE_CS = 3

# enum m2a_trace_shader_flags
M2A_TSF_EARLY_PREAMBLE = 1 << 0
M2A_TSF_USES_FBFETCH = 1 << 1
M2A_TSF_DUAL_SRC_BLEND = 1 << 2
M2A_TSF_WRITES_POS = 1 << 3
M2A_TSF_WRITES_SMASK = 1 << 4
M2A_TSF_WRITES_PSIZE = 1 << 5
M2A_TSF_FRAG_FACE = 1 << 6
M2A_TSF_NEED_FULL_QUAD = 1 << 7
M2A_TSF_NEED_PIXLOD = 1 << 8
M2A_TSF_PREFETCH_EOQ = 1 << 9
M2A_TSF_MERGED_REGS = 1 << 10
M2A_TSF_DOUBLE_THREADSIZE = 1 << 11
M2A_TSF_FORCE_LINEAR_DISPATCH = 1 << 12
M2A_TSF_SLOTS_A7XX = 1 << 13
M2A_TSF_PVTMEM_PER_WAVE = 1 << 14
M2A_TSF_BINDLESS_TEX = 1 << 15
M2A_TSF_BINDLESS_SAMP = 1 << 16
M2A_TSF_BINDLESS_IBO = 1 << 17
M2A_TSF_BINDLESS_UBO = 1 << 18

# enum a7xx_pixel_format
FMT_MAP: Dict[str, int] = {
    "NONE": 0,
    "R8_UNORM": 1,
    "R8_SNORM": 2,
    "R8_UINT": 3,
    "RG8_UNORM": 4,
    "RGBA8_UNORM": 5,
    "RGBA8Unorm": 5,
    "RGBA8_SRGB": 6,
    "BGRA8_UNORM": 7,
    "BGRA8Unorm": 7,
    "BGRA8_SRGB": 8,
    "RGB10A2_UNORM": 9,
    "RGBA16_FLOAT": 10,
    "RGBA16F": 10,
    "R32_FLOAT": 11,
    "RG32_FLOAT": 12,
    "RGB32_FLOAT": 13,
    "RGBA32_FLOAT": 14,
    "R32_UINT": 15,
    "RGBA32_UINT": 16,
    "D16_UNORM": 17,
    "D32_FLOAT": 18,
    "D24_UNORM_S8_UINT": 19,
    "D24S8": 19,
    "S8_UINT": 20,
    "S8Uint": 20,
}

# enum a7xx_load_op
LOAD_LOAD = 0
LOAD_CLEAR = 1
LOAD_DONT_CARE = 2

# enum a7xx_store_op
STORE_STORE = 0
STORE_DONT_CARE = 1

# enum a7xx_prim_type
PRIM_POINTLIST = 9
PRIM_LINELIST = 2
PRIM_LINESTRIP = 3
PRIM_TRILIST = 4
PRIM_TRIFAN = 5
PRIM_TRISTRIP = 6

# enum a7xx_index_size
INDEX_8 = 0
INDEX_16 = 1
INDEX_32 = 2

TRACE_HDR_STRUCT = struct.Struct("<4I32s10I13Q")           # 192 B
TRACE_SHADER_IO_STRUCT = struct.Struct("<8B")              # 8 B
TRACE_PREFETCH_STRUCT = struct.Struct("<8B2H")             # 12 B
TRACE_UBO_RANGE_STRUCT = struct.Struct("<4IH2B")           # 20 B
TRACE_SHADER_STRUCT = struct.Struct(
    "<2I64s256s19I24B8B6I512s512s48s1280s3I64IiIi3I2Q"
)                                                          # 3120 B
TRACE_COLOR_ATTACH_STRUCT = struct.Struct("<3I4f4B7I")     # 60 B
TRACE_RP_STRUCT = struct.Struct("<6I480s4B5If12I")         # 580 B
TRACE_BLEND_ATTACH_STRUCT = struct.Struct("<8B")           # 8 B
TRACE_STENCIL_FACE_STRUCT = struct.Struct("<8B")           # 8 B
TRACE_VTX_BINDING_STRUCT = struct.Struct("<2IB3x")         # 12 B
TRACE_VTX_ATTRIB_STRUCT = struct.Struct("<4I")             # 16 B
TRACE_VIEWPORT_STRUCT = struct.Struct("<6f")               # 24 B
TRACE_SCISSOR_STRUCT = struct.Struct("<4I")                # 16 B
TRACE_OP_STRUCT = struct.Struct(
    "<8I8I2I4f4B64s12B2f8s8s2I8B4f2I192s256s7Ii2IIB3x96s64s10I2Q6I"
)                                                          # 968 B
TRACE_BUF_BIND_STRUCT = struct.Struct("<6I")               # 24 B
TRACE_TEX_BIND_STRUCT = struct.Struct("<3I")               # 12 B
TRACE_SAMP_BIND_STRUCT = struct.Struct("<3I")              # 12 B
TRACE_BUFFER_SNAP_STRUCT = struct.Struct("<2IQ")           # 16 B
TRACE_TEXTURE_DESC_STRUCT = struct.Struct("<10IB3xIQ")     # 56 B
TRACE_SAMPLER_DESC_STRUCT = struct.Struct("<12BI3fI")      # 32 B

# M2CB structs (from tools/m2a_compile_cli.c / m2a_pack_builder.py)
CBLOB_HDR_STRUCT = struct.Struct("<4I")                    # 16 B
PACK_SHADER_STRUCT = struct.Struct(
    "<64s19I24B3I512s512sI48si2Ii3I2I64IQ"
)                                                          # 1552 B

# M2AM compact metadata wire structs
M2AM_HDR_STRUCT = struct.Struct("<IHHI6HB")                # 25 B
M2AM_SHADER_STRUCT = struct.Struct("<4B4H6B")              # 18 B
M2AM_TEX_STRUCT = struct.Struct("<4I2H4B")                 # 24 B
M2AM_SAMP_STRUCT = struct.Struct("<12B")                   # 12 B
M2AM_RP_STRUCT = struct.Struct("<2I8B7H8Bf")               # 42 B
M2AM_RP_COLOR_STRUCT = struct.Struct("<2H8B4f")            # 28 B
M2AM_OP_STRUCT = struct.Struct("<4H8B8H12B7Ii6f4H")        # 108 B
M2AM_OP_BUF_STRUCT = struct.Struct("<2BH2I")               # 12 B
M2AM_OP_TEX_STRUCT = struct.Struct("<2BH")                 # 4 B
M2AM_OP_SAMP_STRUCT = struct.Struct("<2BH")                # 4 B

U32_MAX = 0xFFFFFFFF

_LOG_BEGIN_RE = re.compile(
    r"(?:NT01_TU_PROF\[(\d+)\]:\s*)?M2A_GPU_TRACE_BEGIN\s+cb=(\d+)\s+p=([^\s]+)\s+n=(\d+)\s+c=([0-9a-fA-F]+)"
)
_LOG_CHUNK_RE = re.compile(
    r"(?:NT01_TU_PROF\[(\d+)\]:\s*)?M2A_GPU_TRACE_CHUNK\s+(\d+)\s+(\d+)\s+([A-Za-z0-9+/=]+)"
)
_LOG_END_RE = re.compile(
    r"(?:NT01_TU_PROF\[(\d+)\]:\s*)?M2A_GPU_TRACE_END\s+cb=(\d+)"
)


def _cstr(text: str, size: int) -> bytes:
    raw = text.encode("utf-8", errors="replace")[: size - 1]
    return raw.ljust(size, b"\x00")


def _align_up(val: int, align: int) -> int:
    if align <= 1:
        return val
    return (val + align - 1) & ~(align - 1)


def _fmt_id(v: Any, default: int = 7) -> int:
    if isinstance(v, int):
        return v
    if isinstance(v, str) and v in FMT_MAP:
        return FMT_MAP[v]
    return default


# ---------------------------------------------------------------------------
# Fat 0xCAFEBABE / Mach-O 0xFEEDFACF Metallib Unpacker
# ---------------------------------------------------------------------------

def _find_macho_metallib_slices(buf: bytes) -> List[bytes]:
    if len(buf) < 32 or struct.unpack_from("<I", buf, 0)[0] != 0xFEEDFACF:
        return []
    ncmds, sizeofcmds = struct.unpack_from("<2I", buf, 16)
    if 32 + sizeofcmds > len(buf):
        return []
    out: List[bytes] = []
    off = 32
    end = 32 + sizeofcmds
    for _ in range(ncmds):
        if off + 8 > end:
            break
        cmd, cmdsize = struct.unpack_from("<2I", buf, off)
        if cmdsize < 8 or off + cmdsize > end:
            break
        if cmd == 0x19 and cmdsize >= 72:  # LC_SEGMENT_64
            nsects = struct.unpack_from("<I", buf, off + 64)[0]
            soff = off + 72
            for _ in range(nsects):
                if soff + 80 > off + cmdsize:
                    break
                sectname = buf[soff : soff + 16].split(b"\x00", 1)[0]
                segname = buf[soff + 16 : soff + 32].split(b"\x00", 1)[0]
                if sectname == b"__metallib" and segname == b"__TEXT":
                    ssz = struct.unpack_from("<Q", buf, soff + 40)[0]
                    soff32 = struct.unpack_from("<I", buf, soff + 48)[0]
                    if soff32 + ssz <= len(buf) and ssz >= 4 and buf[soff32 : soff32 + 4] == b"MTLB":
                        out.append(buf[soff32 : soff32 + ssz])
                soff += 80
        off += cmdsize
    return out


def unwrap_metallib_bytes(buf: bytes) -> Optional[bytes]:
    """Unwrap raw MTLB, Mach-O 0xFEEDFACF, or N-slice Fat 0xCAFEBABE archive to MTLB bytes."""
    if len(buf) >= 4 and buf[:4] == b"MTLB":
        return buf
    if len(buf) >= 32 and struct.unpack_from("<I", buf, 0)[0] == 0xFEEDFACF:
        slices = _find_macho_metallib_slices(buf)
        return slices[0] if slices else None
    if len(buf) >= 8 and struct.unpack_from(">I", buf, 0)[0] == 0xCAFEBABE:
        nfat = struct.unpack_from(">I", buf, 4)[0]
        if nfat > 64 or 8 + nfat * 20 > len(buf):
            return None
        for i in range(nfat):
            off, sz = struct.unpack_from(">2I", buf, 8 + i * 20 + 8)
            if off + sz > len(buf) or sz < 4:
                continue
            sub = buf[off : off + sz]
            if sub[:4] == b"MTLB":
                return sub
            if len(sub) >= 32 and struct.unpack_from("<I", sub, 0)[0] == 0xFEEDFACF:
                slices = _find_macho_metallib_slices(sub)
                if slices:
                    return slices[0]
    return None


# ---------------------------------------------------------------------------
# Tool & Corpus Discovery
# ---------------------------------------------------------------------------

def find_air_dir(explicit: Optional[str] = None) -> Optional[str]:
    if explicit and os.path.isdir(explicit):
        return explicit
    env_dir = os.environ.get("M2A_AIR_DIR")
    if env_dir and os.path.isdir(env_dir):
        return env_dir
    cur = REPO_ROOT
    for _ in range(5):
        cand = os.path.join(cur, ".cache", "gate0", "air")
        if os.path.isdir(cand):
            return cand
        parent = os.path.dirname(cur)
        if parent == cur:
            break
        cur = parent
    return None


def find_binary(name: str, explicit: Optional[str] = None, build_dir: Optional[str] = None) -> Optional[str]:
    if explicit and os.path.isfile(explicit):
        return explicit
    candidates: List[str] = []
    if build_dir:
        candidates.extend([
            os.path.join(build_dir, name),
            os.path.join(build_dir, "tests", "tier2_render", "android_kgsl", name),
        ])
    cur = REPO_ROOT
    for _ in range(5):
        for sub in (
            ".cache/build-rel",
            ".cache/build-asan",
            ".cache/build-tsan",
            ".cache/build-android",
            ".cache/build-main-rel",
            ".cache/build-main-asan",
            ".cache/build-main-android",
            "build",
        ):
            candidates.extend([
                os.path.join(cur, sub, name),
                os.path.join(cur, sub, "tests", "tier2_render", "android_kgsl", name),
            ])
        parent = os.path.dirname(cur)
        if parent == cur:
            break
        cur = parent
    for c in candidates:
        if os.path.isfile(c):
            return c
    return shutil.which(name)


def find_adb(explicit: Optional[str] = None) -> Optional[str]:
    if explicit and os.path.isfile(explicit):
        return explicit
    env_adb = os.environ.get("ADB")
    if env_adb and os.path.isfile(env_adb):
        return env_adb
    which_adb = shutil.which("adb")
    if which_adb:
        return which_adb
    local_adb = os.path.expanduser("~/.local/bin/adb")
    if os.path.isfile(local_adb):
        return local_adb
    return None


def resolve_metallib_path(path_hint: str, air_dir: Optional[str]) -> Optional[str]:
    if path_hint and os.path.isfile(path_hint):
        return path_hint
    if not air_dir:
        return None
    if path_hint:
        rel = os.path.join(air_dir, path_hint)
        if os.path.isfile(rel):
            return rel
        # Try matching framework/metallib basename under air_dir/corpus
        base = os.path.basename(path_hint)
        parent = os.path.basename(os.path.dirname(path_hint))
        for root, _, files in os.walk(air_dir):
            if base in files:
                full = os.path.join(root, base)
                if not parent or os.path.basename(root) == parent:
                    return full
        return None
    # Fallback default RenderBox metallib only when path_hint is empty
    rb = os.path.join(
        air_dir,
        "corpus/OS/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib",
    )
    if os.path.isfile(rb):
        return rb
    return None


def search_metallib_for_fn(fn_name: str, air_dir: str, compile_cli: str) -> Optional[str]:
    """Find a metallib in air_dir containing `fn_name`."""
    preferred = [
        os.path.join(air_dir, "corpus/OS/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib"),
        os.path.join(air_dir, "quartzcore_air64.metallib"),
        os.path.join(air_dir, "corpus/OS/System/Library/Frameworks/QuartzCore.framework/default.metallib"),
        os.path.join(air_dir, "corpus/OS/System/Library/PrivateFrameworks/VectorKit.framework/default.metallib"),
    ]
    seen = set()
    ordered: List[str] = []
    for p in preferred:
        if os.path.isfile(p) and p not in seen:
            seen.add(p)
            ordered.append(p)
    for root, _, files in os.walk(air_dir):
        for fn in sorted(files):
            if fn.endswith(".metallib"):
                p = os.path.join(root, fn)
                if p not in seen:
                    seen.add(p)
                    ordered.append(p)
    for p in ordered:
        with open(p, "rb") as fp:
            raw = fp.read()
        mtlb = unwrap_metallib_bytes(raw)
        if not mtlb:
            continue
        if mtlb is raw or raw[:4] == b"MTLB":
            r = subprocess.run([compile_cli, "--inspect", p], capture_output=True, text=True)
        else:
            with tempfile.NamedTemporaryFile(suffix=".metallib") as tf:
                tf.write(mtlb)
                tf.flush()
                r = subprocess.run([compile_cli, "--inspect", tf.name], capture_output=True, text=True)
        if r.returncode != 0:
            continue
        try:
            meta = json.loads(r.stdout)
        except json.JSONDecodeError:
            continue
        for fn in meta.get("functions", []):
            if fn.get("name") == fn_name:
                return p
    return None


# ---------------------------------------------------------------------------
# Shader Compilation via m2a_compile_cli
# ---------------------------------------------------------------------------

def compile_shaders_via_cli(
    compile_cli: str,
    shader_specs: Sequence[Dict[str, Any]],
    air_dir: Optional[str],
) -> List[Tuple[bytes, bytes, Dict[str, Any]]]:
    """Compile shader specs using m2a_compile_cli, returning [(m2cb_shader_bytes, isa_bytes, spec)]."""
    if not shader_specs:
        return []
    with tempfile.TemporaryDirectory(prefix="m2at_compile_") as td:
        unwrapped_cache: Dict[str, str] = {}
        manifest_items: List[Dict[str, Any]] = []
        for idx, sp in enumerate(shader_specs):
            raw_lib = sp.get("metallib", "")
            lib_path = resolve_metallib_path(raw_lib, air_dir)
            if not lib_path and air_dir and sp.get("fn"):
                lib_path = search_metallib_for_fn(sp["fn"], air_dir, compile_cli)
            if not lib_path or not os.path.isfile(lib_path):
                raise FileNotFoundError(f"Cannot resolve metallib for shader {sp!r}")
            if lib_path not in unwrapped_cache:
                with open(lib_path, "rb") as fp:
                    raw_bytes = fp.read()
                mtlb = unwrap_metallib_bytes(raw_bytes)
                if mtlb is not None and mtlb is not raw_bytes and raw_bytes[:4] != b"MTLB":
                    up = os.path.join(td, f"unwrap_{len(unwrapped_cache)}.metallib")
                    with open(up, "wb") as outp:
                        outp.write(mtlb)
                    unwrapped_cache[lib_path] = up
                else:
                    unwrapped_cache[lib_path] = lib_path
            item: Dict[str, Any] = {
                "metallib": unwrapped_cache[lib_path],
                "fn": sp["fn"],
                "label": sp.get("label", sp["fn"]),
            }
            fcs = list(sp.get("fcs") or [])
            if sp.get("auto_fcs"):
                insp = subprocess.run(
                    [compile_cli, "--inspect", unwrapped_cache[lib_path]],
                    capture_output=True,
                    text=True,
                )
                if insp.returncode == 0:
                    have_idx = {fc.get("index") for fc in fcs}
                    for fn_info in json.loads(insp.stdout).get("functions", []):
                        if fn_info.get("name") == sp["fn"]:
                            for fc in fn_info.get("fcs", []):
                                fc_idx = fc.get("index")
                                if fc_idx is not None and fc_idx not in have_idx:
                                    fcs.append({"index": fc_idx, "bits_lo": 0, "bits_hi": 0, "supplied": True})
                                    have_idx.add(fc_idx)
                            break
            if fcs:
                item["fcs"] = fcs
            manifest_items.append(item)

        mpath = os.path.join(td, "manifest.json")
        bpath = os.path.join(td, "shaders.m2cb")
        metapath = os.path.join(td, "meta.json")
        with open(mpath, "w", encoding="utf-8") as fp:
            json.dump({"shaders": manifest_items}, fp)

        res = subprocess.run(
            [compile_cli, "--compile-manifest", mpath, "--out", bpath, "--meta-out", metapath],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"m2a_compile_cli failed (rc={res.returncode}): {res.stderr.strip()}"
            )

        with open(bpath, "rb") as fp:
            blob = fp.read()
        magic, ver, count, pl_off = CBLOB_HDR_STRUCT.unpack_from(blob, 0)
        if magic != M2A_CBLOB_MAGIC or ver != 1 or count != len(shader_specs):
            raise RuntimeError("Invalid M2CB output from m2a_compile_cli")

        results: List[Tuple[bytes, bytes, Dict[str, Any]]] = []
        for i in range(count):
            off = CBLOB_HDR_STRUCT.size + i * PACK_SHADER_STRUCT.size
            sh_bytes = blob[off : off + PACK_SHADER_STRUCT.size]
            fields = PACK_SHADER_STRUCT.unpack_from(sh_bytes, 0)
            code_bytes = fields[2]
            code_off = fields[-1]
            isa = blob[pl_off + code_off : pl_off + code_off + code_bytes]
            results.append((sh_bytes, isa, dict(shader_specs[i])))
        return results


def pack_trace_shader_from_m2cb(
    sh_bytes: bytes,
    spec: Dict[str, Any],
    code_payload_off: int,
) -> bytes:
    """Convert M2CB PACK_SHADER_STRUCT into M2AT TRACE_SHADER_STRUCT (2968 B)."""
    f = PACK_SHADER_STRUCT.unpack_from(sh_bytes, 0)
    # Field map of PACK_SHADER_STRUCT:
    # 0:name, 1:stage, 2:code_bytes, 3:code_dwords, 4:instrlen, 5:constlen, 6:pvtmem,
    # 7:shared, 8:branchstack, 9:full_regs, 10:half_regs, 11..13:local_size[3],
    # 14:num_ubos, 15:num_ssbos, 16:num_images, 17:num_textures, 18:num_samplers, 19:flags,
    # 20..43:24B regids, 44:total_in, 45:inputs_count, 46:outputs_count,
    # 47:inputs[512], 48:outputs[512], 49:num_prefetch, 50:prefetches[48],
    # 51:consts_ubo_idx, 52:const_data_off, 53:const_data_sz, 54:dp_ubo_idx,
    # 55:dp_ubo_sz, 56:num_dp, 57:dp_dst_vec4, 58:imm_dst_vec4, 59:imm_dwords,
    # 60..123:imms[64], 124:code_payload_off
    name = spec.get("fn") or f[0].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
    metallib_path = spec.get("metallib", "")
    stage = f[1]
    pack_flags = f[19]

    trace_flags = M2A_TSF_MERGED_REGS | M2A_TSF_SLOTS_A7XX
    flag_bits = (
        (1 << 0, M2A_TSF_EARLY_PREAMBLE),
        (1 << 1, M2A_TSF_USES_FBFETCH),
        (1 << 2, M2A_TSF_DUAL_SRC_BLEND),
        (1 << 3, M2A_TSF_WRITES_POS),
        (1 << 4, M2A_TSF_WRITES_SMASK),
        (1 << 5, M2A_TSF_WRITES_PSIZE),
        (1 << 6, M2A_TSF_FRAG_FACE),
        (1 << 7, M2A_TSF_DOUBLE_THREADSIZE),
        (1 << 8, M2A_TSF_FORCE_LINEAR_DISPATCH),
        (1 << 9, M2A_TSF_PVTMEM_PER_WAVE),
        (1 << 10, M2A_TSF_PREFETCH_EOQ),
        (1 << 11, M2A_TSF_BINDLESS_TEX | M2A_TSF_BINDLESS_SAMP | M2A_TSF_BINDLESS_IBO | M2A_TSF_BINDLESS_UBO),
        (1 << 12, M2A_TSF_NEED_FULL_QUAD),
        (1 << 13, M2A_TSF_NEED_PIXLOD),
    )
    for src_bit, dst_bit in flag_bits:
        if pack_flags & src_bit:
            trace_flags |= dst_bit
    if spec.get("uses_fb_fetch"):
        trace_flags |= M2A_TSF_USES_FBFETCH

    mrt_regid = [0xFC] * 8
    outputs_raw = f[48]
    outputs_count = min(f[46], 64)
    aliased = 0
    for i in range(outputs_count):
        slot, regid, _, _, _, _, _, bary = TRACE_SHADER_IO_STRUCT.unpack_from(outputs_raw, i * 8)
        if slot < 8:
            mrt_regid[slot] = regid
            if bary:
                aliased |= (bary & 0xF) << (slot * 4)

    imm_dwords = min(f[59], 64)
    imms = list(f[60 : 60 + 64])
    if len(imms) < 64:
        imms.extend([0] * (64 - len(imms)))

    return TRACE_SHADER_STRUCT.pack(
        stage,
        trace_flags,
        _cstr(name, 64),
        _cstr(metallib_path, 256),
        750,
        0x43051401,
        f[2],  # code_bytes
        f[3],  # code_dwords
        f[4],  # instrlen
        f[5],  # constlen
        f[6],  # pvtmem_bytes
        f[7],  # shared_bytes
        f[8],  # branchstack
        f[9],  # full_regs
        f[10], # half_regs
        f[11], f[12], f[13],  # local_size[3]
        f[14], f[15], f[16], f[17], f[18],  # num_ubos..num_samplers
        *f[20:44],  # 24B regids + ij_regid[7] + pad1
        *mrt_regid,
        f[44],      # total_in
        aliased,
        f[45],      # inputs_count
        f[46],      # outputs_count
        f[49],      # prefetch_count
        0,          # num_ubo_ranges
        f[47],      # inputs[64] (512 B)
        f[48],      # outputs[64] (512 B)
        f[50],      # prefetches[4] (48 B)
        b"\x00" * 1280,  # ubo_ranges[64]
        0,          # constant_data_bytes (embedded in code blob when consts_ubo_idx >= 0)
        f[58],      # imm_dst_vec4
        imm_dwords,
        *imms,
        f[51],      # consts_ubo_idx
        f[52],      # constant_data_offset
        f[54],      # driver_params_ubo_idx
        f[55],      # driver_params_ubo_size
        f[56],      # num_driver_params
        f[57],      # driver_params_dst_vec4
        code_payload_off,
        0,          # const_payload_off
    )


# ---------------------------------------------------------------------------
# M2AT Binary Trace Builder from Declarative JSON Spec
# ---------------------------------------------------------------------------

def build_m2at_from_spec(
    spec: Dict[str, Any],
    compile_cli: str,
    air_dir: Optional[str],
) -> bytes:
    proc_name = str(spec.get("proc_name", "m2a_preset"))
    cb_seq = int(spec.get("cb_seq", 0))
    shader_specs = spec.get("shaders", [])

    compiled = compile_shaders_via_cli(compile_cli, shader_specs, air_dir)

    payload = bytearray()

    def append_payload(data: bytes, align: int = 16) -> int:
        nonlocal payload
        off = _align_up(len(payload), align)
        if off > len(payload):
            payload.extend(b"\x00" * (off - len(payload)))
        payload.extend(data)
        return off

    shaders_bin = bytearray()
    for sh_bytes, isa, sp in compiled:
        off = append_payload(isa, 128) if isa else 0
        shaders_bin.extend(pack_trace_shader_from_m2cb(sh_bytes, sp, off))

    # Buffers
    buf_specs = spec.get("buffers", [])
    buffers_bin = bytearray()
    for bsp in buf_specs:
        raw_hex = bsp.get("hex", "")
        raw = bytes.fromhex(raw_hex) if raw_hex else bytes(bsp.get("bytes", []))
        orig_sz = int(bsp.get("orig_size", len(raw) or 256))
        snap_sz = min(len(raw), 65536)
        off = append_payload(raw[:snap_sz], 16) if snap_sz > 0 else 0
        buffers_bin.extend(TRACE_BUFFER_SNAP_STRUCT.pack(orig_sz, snap_sz, off))

    # Textures
    tex_specs = spec.get("textures", [])
    textures_bin = bytearray()
    for tsp in tex_specs:
        raw_hex = tsp.get("hex", "")
        raw = bytes.fromhex(raw_hex) if raw_hex else b""
        snap_sz = min(len(raw), 65536)
        off = append_payload(raw[:snap_sz], 16) if snap_sz > 0 else 0
        textures_bin.extend(
            TRACE_TEXTURE_DESC_STRUCT.pack(
                int(tsp.get("width", 64)),
                int(tsp.get("height", 64)),
                int(tsp.get("depth", 1)),
                _fmt_id(tsp.get("format", "BGRA8Unorm")),
                int(tsp.get("mip_levels", 1)),
                int(tsp.get("sample_count", 1)),
                int(tsp.get("usage", 5)),
                int(tsp.get("tex_type", 1)),
                int(tsp.get("array_layers", 1)),
                int(tsp.get("pitch", 0)),
                1 if tsp.get("ubwc", False) else 0,
                snap_sz,
                off,
            )
        )

    # Samplers
    samp_specs = spec.get("samplers", [])
    samplers_bin = bytearray()
    for ssp in samp_specs:
        samplers_bin.extend(
            TRACE_SAMPLER_DESC_STRUCT.pack(
                int(ssp.get("mag_filter", 1)),
                int(ssp.get("min_filter", 1)),
                int(ssp.get("mip_filter", 0)),
                int(ssp.get("wrap_s", 1)),
                int(ssp.get("wrap_t", 1)),
                int(ssp.get("wrap_r", 1)),
                1 if ssp.get("compare_enable", False) else 0,
                int(ssp.get("compare_func", 7)),
                1 if ssp.get("unnormalized_coords", False) else 0,
                0, 0, 0,
                int(ssp.get("max_aniso", 1)),
                float(ssp.get("min_lod", 0.0)),
                float(ssp.get("max_lod", 0.0)),
                float(ssp.get("mip_lod_bias", 0.0)),
                0,
            )
        )

    rps_bin = bytearray()
    ops_bin = bytearray()
    buf_binds_bin = bytearray()
    tex_binds_bin = bytearray()
    samp_binds_bin = bytearray()

    op_cursor = 0
    bb_cursor = 0
    tb_cursor = 0
    sb_cursor = 0

    for rp_idx, rp in enumerate(spec.get("rps", [])):
        w = int(rp.get("width", 64))
        h = int(rp.get("height", 64))
        colors = rp.get("colors", [])
        cc = min(len(colors), 8)
        colors_blob = bytearray()
        for ci in range(8):
            if ci < cc:
                ca = colors[ci]
                clr = ca.get("clear_color", [0.0, 0.0, 0.0, 1.0])
                colors_blob.extend(
                    TRACE_COLOR_ATTACH_STRUCT.pack(
                        _fmt_id(ca.get("format", "BGRA8Unorm")),
                        int(ca.get("load_action", LOAD_CLEAR)),
                        int(ca.get("store_action", STORE_STORE)),
                        float(clr[0]), float(clr[1]), float(clr[2]), float(clr[3]),
                        1 if ca.get("ubwc", False) else 0,
                        1 if ca.get("memoryless", False) else 0,
                        1 if ca.get("has_resolve", False) else 0,
                        0,
                        int(ca.get("mip_levels", 1)),
                        int(ca.get("mip_level", 0)),
                        int(ca.get("array_layer", 0)),
                        int(ca.get("samples", rp.get("sample_count", 1))),
                        _fmt_id(ca.get("resolve_format", 0), 0),
                        int(ca.get("resolve_mip_level", 0)),
                        int(ca.get("resolve_array_layer", 0)),
                    )
                )
            else:
                colors_blob.extend(b"\x00" * TRACE_COLOR_ATTACH_STRUCT.size)

        ds = rp.get("ds")
        has_ds = 1 if ds else 0
        draws = rp.get("draws", [])
        op_start = op_cursor
        op_count = len(draws)

        rps_bin.extend(
            TRACE_RP_STRUCT.pack(
                w,
                h,
                int(rp.get("sample_count", 1)),
                1 if rp.get("use_gmem", True) else 0,
                int(rp.get("mode_pref", 2 if rp.get("use_gmem", True) else 0)),
                cc,
                bytes(colors_blob),
                has_ds,
                1 if (ds and ds.get("ubwc", False)) else 0,
                1 if (ds and ds.get("memoryless", False)) else 0,
                1 if rp.get("fb_fetch", False) else 0,
                _fmt_id(ds.get("format", "S8Uint"), 20) if ds else 0,
                int(ds.get("depth_load", LOAD_DONT_CARE)) if ds else 0,
                int(ds.get("depth_store", STORE_DONT_CARE)) if ds else 0,
                int(ds.get("stencil_load", LOAD_CLEAR)) if ds else 0,
                int(ds.get("stencil_store", STORE_DONT_CARE)) if ds else 0,
                float(ds.get("clear_depth", 1.0)) if ds else 1.0,
                int(ds.get("clear_stencil", 0)) if ds else 0,
                int(ds.get("samples", rp.get("sample_count", 1))) if ds else 1,
                int(rp.get("bin_w", 0)),
                int(rp.get("bin_h", 0)),
                int(rp.get("nbins_x", 0)),
                int(rp.get("nbins_y", 0)),
                int(rp.get("gmem_used_bytes", 0)),
                int(rp.get("ccu_color_offset", 0)),
                int(rp.get("vpc_attr_base", 0)),
                1 if rp.get("hw_binning", False) else 0,
                op_start,
                op_count,
            )
        )

        for dr in draws:
            mrt_fmts = [_fmt_id(ca.get("format", "BGRA8Unorm")) for ca in colors[:8]]
            mrt_fmts.extend([0] * (8 - len(mrt_fmts)))

            blend_blob = bytearray()
            for bi in range(8):
                if bi == 0 and dr.get("blend_enable", False):
                    blend_blob.extend(TRACE_BLEND_ATTACH_STRUCT.pack(1, 1, 7, 0, 1, 7, 0, 0xF))
                else:
                    blend_blob.extend(TRACE_BLEND_ATTACH_STRUCT.pack(0, 1, 0, 0, 1, 0, 0, 0xF))

            ds_face_zero = TRACE_STENCIL_FACE_STRUCT.pack(7, 0, 0, 0, 0xFF, 0xFF, 0, 0)

            vi_bindings = dr.get("vi_bindings", [])
            vi_attribs = dr.get("vi_attribs", [])
            vi_b_blob = bytearray()
            for i in range(16):
                if i < len(vi_bindings):
                    vb = vi_bindings[i]
                    vi_b_blob.extend(
                        TRACE_VTX_BINDING_STRUCT.pack(
                            int(vb.get("stride", 0)),
                            int(vb.get("step_rate", 1)),
                            1 if vb.get("instanced", False) else 0,
                        )
                    )
                else:
                    vi_b_blob.extend(b"\x00" * TRACE_VTX_BINDING_STRUCT.size)
            vi_a_blob = bytearray()
            for i in range(16):
                if i < len(vi_attribs):
                    va = vi_attribs[i]
                    vi_a_blob.extend(
                        TRACE_VTX_ATTRIB_STRUCT.pack(
                            int(va.get("location", i)),
                            int(va.get("binding", 0)),
                            _fmt_id(va.get("format", "RGBA32_FLOAT"), 14),
                            int(va.get("offset", 0)),
                        )
                    )
                else:
                    vi_a_blob.extend(b"\x00" * TRACE_VTX_ATTRIB_STRUCT.size)

            vp_blob = bytearray()
            sc_blob = bytearray()
            vp_blob.extend(TRACE_VIEWPORT_STRUCT.pack(0.0, 0.0, float(w), float(h), 0.0, 1.0))
            vp_blob.extend(b"\x00" * (TRACE_VIEWPORT_STRUCT.size * 3))
            sc_blob.extend(TRACE_SCISSOR_STRUCT.pack(0, 0, w, h))
            sc_blob.extend(b"\x00" * (TRACE_SCISSOR_STRUCT.size * 3))

            buf_binds = dr.get("buf_binds", [])
            tex_binds = dr.get("tex_binds", [])
            samp_binds = dr.get("samp_binds", [])

            bb_start = bb_cursor
            for bb in buf_binds:
                buf_binds_bin.extend(
                    TRACE_BUF_BIND_STRUCT.pack(
                        int(bb.get("stage", M2A_TRACE_STAGE_FS)),
                        int(bb.get("slot", 0)),
                        int(bb.get("size", 256)),
                        int(bb.get("stride", 0)),
                        int(bb.get("offset", 0)),
                        int(bb.get("buf_idx", U32_MAX)),
                    )
                )
                bb_cursor += 1

            tb_start = tb_cursor
            for tb in tex_binds:
                tex_binds_bin.extend(
                    TRACE_TEX_BIND_STRUCT.pack(
                        int(tb.get("stage", M2A_TRACE_STAGE_FS)),
                        int(tb.get("slot", 0)),
                        int(tb.get("tex_idx", 0)),
                    )
                )
                tb_cursor += 1

            sb_start = sb_cursor
            for sb in samp_binds:
                samp_binds_bin.extend(
                    TRACE_SAMP_BIND_STRUCT.pack(
                        int(sb.get("stage", M2A_TRACE_STAGE_FS)),
                        int(sb.get("slot", 0)),
                        int(sb.get("samp_idx", 0)),
                    )
                )
                sb_cursor += 1

            ops_bin.extend(
                TRACE_OP_STRUCT.pack(
                    rp_idx,
                    M2A_TRACE_OP_DRAW,
                    int(dr.get("vs_idx", 0)),
                    int(dr.get("fs_idx", 1)),
                    U32_MAX,
                    int(dr.get("prim_type", PRIM_TRILIST)),
                    int(rp.get("sample_count", 1)),
                    cc,
                    *mrt_fmts,
                    max(cc, 1),
                    0xFFFF,
                    0.0, 0.0, 0.0, 0.0,
                    0, 0, 0, 0,
                    bytes(blend_blob),
                    has_ds, has_ds,
                    1 if dr.get("depth_test", False) else 0,
                    1 if dr.get("depth_write", False) else 0,
                    int(dr.get("depth_compare_op", 7)),
                    0,
                    1 if dr.get("stencil_test", False) else 0,
                    0, 0, 0, 0, 0,
                    0.0, 1.0,
                    ds_face_zero,
                    ds_face_zero,
                    int(dr.get("stencil_ref", 0)),
                    int(dr.get("stencil_ref", 0)),
                    int(dr.get("cull_mode", 0)),
                    0, 1, 0, 0, 0, 0, 0,
                    1.0, 0.0, 0.0, 0.0,
                    len(vi_bindings),
                    len(vi_attribs),
                    bytes(vi_b_blob),
                    bytes(vi_a_blob),
                    1 if dr.get("is_indexed", False) else 0,
                    int(dr.get("index_type", INDEX_16)),
                    int(dr.get("index_count", 0)),
                    int(dr.get("instance_count", 1)),
                    int(dr.get("vertex_count", 3)),
                    int(dr.get("vertex_start", 0)),
                    int(dr.get("index_offset", 0)),
                    int(dr.get("base_vertex", 0)),
                    int(dr.get("base_instance", 0)),
                    int(dr.get("index_buf_idx", U32_MAX)),
                    1,
                    0,
                    bytes(vp_blob),
                    bytes(sc_blob),
                    bb_start, len(buf_binds),
                    tb_start, len(tex_binds),
                    sb_start, len(samp_binds),
                    0, 0, 0, 0,
                    0, 0,
                    0, 0, 0, 0, 0, 0,
                )
            )
            op_cursor += 1

    # Assemble sections
    sections = [
        shaders_bin,
        rps_bin,
        ops_bin,
        buf_binds_bin,
        tex_binds_bin,
        samp_binds_bin,
        buffers_bin,
        textures_bin,
        samplers_bin,
    ]
    cur = TRACE_HDR_STRUCT.size
    offsets: List[int] = []
    sec_pads: List[int] = []
    for sec in sections:
        aligned = _align_up(cur, 8)
        sec_pads.append(aligned - cur)
        cur = aligned
        offsets.append(cur)
        cur += len(sec)
    payload_offset = _align_up(cur, 128)
    pad_len = payload_offset - cur
    total_bytes = payload_offset + len(payload)

    hdr = TRACE_HDR_STRUCT.pack(
        M2A_CB_TRACE_MAGIC,
        M2A_CB_TRACE_VERSION,
        0,
        cb_seq,
        _cstr(proc_name, 32),
        len(compiled),
        len(spec.get("rps", [])),
        op_cursor,
        bb_cursor,
        tb_cursor,
        sb_cursor,
        len(buf_specs),
        len(tex_specs),
        len(samp_specs),
        0,
        *offsets,
        payload_offset,
        len(payload),
        total_bytes,
        0,
    )

    out = bytearray(hdr)
    for sec, sp in zip(sections, sec_pads):
        if sp:
            out.extend(b"\x00" * sp)
        out.extend(sec)
    out.extend(b"\x00" * pad_len)
    out.extend(payload)
    return bytes(out)


# ---------------------------------------------------------------------------
# Built-in Repro Presets (matching 0x6bab51c7 telemetry)
# ---------------------------------------------------------------------------

def make_preset_spec(name: str) -> Dict[str, Any]:
    rb_lib = "corpus/OS/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib"
    fc0 = [{"index": 0, "bits_lo": 0, "bits_hi": 0, "supplied": True}]
    # Index buffer for 4-vertex triangle strip [0, 1, 2, 3]
    idx_hex = struct.pack("<4H", 0, 1, 2, 3).hex()
    # 256-byte zeroed/identity globals UBO
    ubo_hex = (b"\x00" * 256).hex()

    if name == "springboard_rp0_rp1":
        return {
            "proc_name": "SpringBoard",
            "cb_seq": 1,
            "shaders": [
                {"metallib": rb_lib, "fn": "plane__vertex"},
                {"metallib": rb_lib, "fn": "plane_color_fragment", "fcs": fc0},
                {"metallib": rb_lib, "fn": "accumulator_color_fragment", "fcs": fc0, "uses_fb_fetch": True},
                {"metallib": rb_lib, "fn": "filter_distance_fragment", "fcs": fc0},
                {"metallib": rb_lib, "fn": "filter_blur_fragment", "fcs": fc0},
            ],
            "buffers": [
                {"hex": ubo_hex, "orig_size": 256},
                {"hex": idx_hex, "orig_size": 8},
            ],
            "textures": [
                {"width": 706, "height": 272, "format": "BGRA8Unorm", "ubwc": True},
                {"width": 706, "height": 272, "format": "RGBA16F", "ubwc": True},
            ],
            "samplers": [
                {"mag_filter": 0, "min_filter": 0, "wrap_s": 1, "wrap_t": 1, "unnormalized_coords": True},
                {"mag_filter": 1, "min_filter": 1, "wrap_s": 1, "wrap_t": 1, "unnormalized_coords": False},
            ],
            "rps": [
                {
                    "width": 706,
                    "height": 272,
                    "sample_count": 1,
                    "use_gmem": True,
                    "fb_fetch": True,
                    "colors": [
                        {"format": "RGBA16F", "load_action": LOAD_DONT_CARE, "store_action": STORE_STORE, "ubwc": True},
                        {"format": "BGRA8Unorm", "load_action": LOAD_CLEAR, "store_action": STORE_DONT_CARE, "ubwc": True, "clear_color": [0.0, 0.0, 0.0, 0.0]},
                        {"format": "RGBA16F", "load_action": LOAD_LOAD, "store_action": STORE_DONT_CARE, "ubwc": True},
                    ],
                    "ds": {"format": "S8Uint", "depth_load": LOAD_DONT_CARE, "depth_store": STORE_DONT_CARE, "stencil_load": LOAD_CLEAR, "stencil_store": STORE_DONT_CARE, "ubwc": True},
                    "draws": [
                        {
                            "vs_idx": 0,
                            "fs_idx": 1,
                            "prim_type": PRIM_TRISTRIP,
                            "is_indexed": True,
                            "index_type": INDEX_16,
                            "index_count": 4,
                            "index_buf_idx": 1,
                            "buf_binds": [
                                {"stage": M2A_TRACE_STAGE_VS, "slot": 0, "size": 256, "buf_idx": 0},
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "size": 256, "buf_idx": 0},
                            ],
                        },
                        {
                            "vs_idx": 0,
                            "fs_idx": 2,
                            "prim_type": PRIM_TRISTRIP,
                            "is_indexed": True,
                            "index_type": INDEX_16,
                            "index_count": 4,
                            "index_buf_idx": 1,
                            "buf_binds": [
                                {"stage": M2A_TRACE_STAGE_VS, "slot": 0, "size": 256, "buf_idx": 0},
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "size": 256, "buf_idx": 0},
                            ],
                        },
                        {
                            "vs_idx": 0,
                            "fs_idx": 3,
                            "prim_type": PRIM_TRISTRIP,
                            "is_indexed": True,
                            "index_type": INDEX_16,
                            "index_count": 4,
                            "index_buf_idx": 1,
                            "buf_binds": [
                                {"stage": M2A_TRACE_STAGE_VS, "slot": 0, "size": 256, "buf_idx": 0},
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "size": 256, "buf_idx": 0},
                            ],
                            "tex_binds": [
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "tex_idx": 0},
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 1, "tex_idx": 1},
                            ],
                            "samp_binds": [
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "samp_idx": 0},
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 1, "samp_idx": 1},
                            ],
                        },
                    ],
                },
                {
                    "width": 706,
                    "height": 272,
                    "sample_count": 1,
                    "use_gmem": True,
                    "colors": [
                        {"format": "RGBA8Unorm", "load_action": LOAD_DONT_CARE, "store_action": STORE_STORE, "ubwc": True},
                        {"format": "BGRA8Unorm", "load_action": LOAD_LOAD, "store_action": STORE_DONT_CARE, "ubwc": True},
                        {"format": "RGBA16F", "load_action": LOAD_LOAD, "store_action": STORE_DONT_CARE, "ubwc": True},
                    ],
                    "ds": {"format": "S8Uint", "depth_load": LOAD_DONT_CARE, "depth_store": STORE_DONT_CARE, "stencil_load": LOAD_CLEAR, "stencil_store": STORE_DONT_CARE, "ubwc": True},
                    "draws": [
                        {
                            "vs_idx": 0,
                            "fs_idx": 4,
                            "prim_type": PRIM_TRISTRIP,
                            "is_indexed": True,
                            "index_type": INDEX_16,
                            "index_count": 4,
                            "index_buf_idx": 1,
                            "buf_binds": [
                                {"stage": M2A_TRACE_STAGE_VS, "slot": 0, "size": 256, "buf_idx": 0},
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "size": 256, "buf_idx": 0},
                            ],
                            "tex_binds": [
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "tex_idx": 0},
                            ],
                            "samp_binds": [
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "samp_idx": 1},
                            ],
                        },
                    ],
                },
            ],
        }

    if name == "iconservices_rp1_rp2":
        return {
            "proc_name": "iconservicesagen",
            "cb_seq": 2,
            "shaders": [
                {"metallib": rb_lib, "fn": "plane__vertex"},
                {"metallib": rb_lib, "fn": "plane_color_fragment", "fcs": fc0},
                {"metallib": rb_lib, "fn": "filter_blur_fragment", "fcs": fc0},
            ],
            "buffers": [
                {"hex": ubo_hex, "orig_size": 256},
                {"hex": idx_hex, "orig_size": 8},
            ],
            "textures": [
                {"width": 55, "height": 56, "format": "BGRA8Unorm", "ubwc": True},
            ],
            "samplers": [
                {"mag_filter": 1, "min_filter": 1, "wrap_s": 1, "wrap_t": 1},
            ],
            "rps": [
                {
                    "width": 55,
                    "height": 56,
                    "sample_count": 1,
                    "use_gmem": True,
                    "colors": [
                        {"format": "RGBA8Unorm", "load_action": LOAD_DONT_CARE, "store_action": STORE_STORE, "ubwc": True},
                        {"format": "BGRA8Unorm", "load_action": LOAD_LOAD, "store_action": STORE_DONT_CARE, "ubwc": True},
                        {"format": "RGBA16F", "load_action": LOAD_LOAD, "store_action": STORE_DONT_CARE, "ubwc": True},
                    ],
                    "draws": [
                        {
                            "vs_idx": 0,
                            "fs_idx": 1,
                            "prim_type": PRIM_TRISTRIP,
                            "is_indexed": True,
                            "index_type": INDEX_16,
                            "index_count": 4,
                            "index_buf_idx": 1,
                            "buf_binds": [
                                {"stage": M2A_TRACE_STAGE_VS, "slot": 0, "size": 256, "buf_idx": 0},
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "size": 256, "buf_idx": 0},
                            ],
                        },
                    ],
                },
                {
                    "width": 127,
                    "height": 128,
                    "sample_count": 1,
                    "use_gmem": True,
                    "colors": [
                        {"format": "BGRA8Unorm", "load_action": LOAD_DONT_CARE, "store_action": STORE_STORE, "ubwc": True},
                        {"format": "BGRA8Unorm", "load_action": LOAD_LOAD, "store_action": STORE_DONT_CARE, "ubwc": True},
                        {"format": "RGBA16F", "load_action": LOAD_LOAD, "store_action": STORE_DONT_CARE, "ubwc": True},
                    ],
                    "draws": [
                        {
                            "vs_idx": 0,
                            "fs_idx": 2,
                            "prim_type": PRIM_TRISTRIP,
                            "is_indexed": True,
                            "index_type": INDEX_16,
                            "index_count": 4,
                            "index_buf_idx": 1,
                            "buf_binds": [
                                {"stage": M2A_TRACE_STAGE_VS, "slot": 0, "size": 256, "buf_idx": 0},
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "size": 256, "buf_idx": 0},
                            ],
                            "tex_binds": [
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "tex_idx": 0},
                            ],
                            "samp_binds": [
                                {"stage": M2A_TRACE_STAGE_FS, "slot": 0, "samp_idx": 0},
                            ],
                        },
                    ],
                },
            ],
        }

    raise ValueError(f"Unknown preset: {name!r}")


# ---------------------------------------------------------------------------
# Log-Chunk Parser (--from-log) & M2AM Decoder
# ---------------------------------------------------------------------------

def parse_trace_blocks_from_log(
    log_text: str,
    strict: bool = False,
) -> List[Dict[str, Any]]:
    """Parse interleaved/out-of-order M2A_GPU_TRACE_* blocks keyed by (proc, cb_seq) and verify CRC32.

    When strict is False (default), blocks with missing chunks, invalid base64,
    length mismatches, or CRC32 mismatches from noisy serial logs are skipped
    with a summary warning on stderr instead of aborting the whole log.
    """
    # Split concatenated kernel/serial log lines where a second NT01_TU_PROF[...] record
    # begins mid-line after base64/text from a truncated previous line.
    normalized = re.sub(
        r"(?<=[^:\s])(?=(?:\[\s*\d+(?:\.\d+)?\]:\s*)?NT01_TU_PROF\[)",
        "\n",
        log_text,
    )
    blocks: Dict[Tuple[str, int], Dict[str, Any]] = {}
    active_by_tag_cb: Dict[Tuple[Optional[str], int], Tuple[str, int]] = {}
    active_by_cb: Dict[int, Tuple[str, int]] = {}

    for raw_line in normalized.splitlines():
        mb = _LOG_BEGIN_RE.search(raw_line)
        if mb:
            tag = mb.group(1)
            cb_seq = int(mb.group(2))
            proc = mb.group(3)
            key = (proc, cb_seq)
            blocks[key] = {
                "cb_seq": cb_seq,
                "proc": proc,
                "tag": tag,
                "expected_bytes": int(mb.group(4)),
                "expected_crc": int(mb.group(5), 16),
                "chunks": {},
                "ended": False,
            }
            active_by_tag_cb[(tag, cb_seq)] = key
            active_by_cb[cb_seq] = key
            continue
        mc = _LOG_CHUNK_RE.search(raw_line)
        if mc:
            tag = mc.group(1)
            cb_seq = int(mc.group(2))
            idx = int(mc.group(3))
            key = active_by_tag_cb.get((tag, cb_seq))
            if key is None and tag is None:
                key = active_by_cb.get(cb_seq)
            if key is not None and not blocks[key]["ended"]:
                blocks[key]["chunks"][idx] = mc.group(4)
            continue
        me = _LOG_END_RE.search(raw_line)
        if me:
            tag = me.group(1)
            cb_seq = int(me.group(2))
            key = active_by_tag_cb.pop((tag, cb_seq), None)
            if key is None and tag is None:
                key = active_by_cb.pop(cb_seq, None)
            elif active_by_cb.get(cb_seq) == key:
                active_by_cb.pop(cb_seq, None)
            if key is not None:
                blocks[key]["ended"] = True

    decoded: List[Dict[str, Any]] = []
    skipped: List[str] = []
    for key in sorted(blocks.keys(), key=lambda k: (k[0], k[1])):
        proc, cb_seq = key
        b = blocks[key]
        if not b["ended"] or not b["chunks"]:
            skipped.append(f"{proc} cb={cb_seq}: incomplete")
            continue
        indices = sorted(b["chunks"].keys())
        err: Optional[str] = None
        payload = b""
        if indices != list(range(len(indices))):
            err = f"Missing chunk indices for {proc} cb={cb_seq}: {indices}"
        else:
            try:
                raw_parts = [base64.b64decode(b["chunks"][i], validate=True) for i in indices]
            except ValueError as exc:
                err = f"Invalid base64 chunk for {proc} cb={cb_seq}: {exc}"
            else:
                payload = b"".join(raw_parts)
                if len(payload) != b["expected_bytes"]:
                    err = (
                        f"{proc} cb={cb_seq} byte length mismatch: "
                        f"got {len(payload)} != {b['expected_bytes']}"
                    )
                else:
                    got_crc = zlib.crc32(payload) & 0xFFFFFFFF
                    if got_crc != b["expected_crc"]:
                        err = (
                            f"{proc} cb={cb_seq} CRC32 mismatch: "
                            f"got 0x{got_crc:08x} != 0x{b['expected_crc']:08x}"
                        )
        if err is not None:
            if strict:
                raise ValueError(err)
            skipped.append(err)
            continue
        decoded.append({"cb_seq": cb_seq, "proc": proc, "meta_bytes": payload})
    if skipped:
        preview = "; ".join(skipped[:3])
        suffix = f" (+{len(skipped) - 3} more)" if len(skipped) > 3 else ""
        print(
            f"WARN: skipped {len(skipped)} incomplete/corrupt trace block(s): {preview}{suffix}",
            file=sys.stderr,
        )
    return decoded


def decode_m2am_to_spec(meta: bytes) -> Dict[str, Any]:
    """Decode compact M2AM binary metadata into a declarative spec dict."""
    off = 0
    (
        magic,
        ver,
        _flags,
        cb_seq,
        shader_cnt,
        rp_cnt,
        op_cnt,
        tex_cnt,
        samp_cnt,
        _res,
        proc_len,
    ) = M2AM_HDR_STRUCT.unpack_from(meta, off)
    off += M2AM_HDR_STRUCT.size
    if magic != M2A_CB_TRACE_META_MAGIC or ver != 1:
        raise ValueError(f"Invalid M2AM header magic=0x{magic:08x} ver={ver}")
    proc_name = meta[off : off + proc_len].decode("utf-8", errors="replace")
    off += proc_len

    shaders: List[Dict[str, Any]] = []
    for _ in range(shader_cnt):
        (
            stage,
            _fregs,
            _hregs,
            uses_fbf,
            sh_flags,
            _cl,
            _il,
            _bs,
            _nu,
            _ns,
            _nt,
            _nsa,
            nlen,
            plen,
        ) = M2AM_SHADER_STRUCT.unpack_from(meta, off)
        off += M2AM_SHADER_STRUCT.size
        fn_name = meta[off : off + nlen].decode("utf-8", errors="replace")
        off += nlen
        lib_path = meta[off : off + plen].decode("utf-8", errors="replace")
        off += plen
        sh_sp: Dict[str, Any] = {
            "metallib": lib_path,
            "fn": fn_name,
            "stage": stage,
            "uses_fb_fetch": bool(uses_fbf or (sh_flags & M2A_TSF_USES_FBFETCH)),
        }
        # Supply default FC=0 for shaders requiring function constants when reconstructing
        sh_sp["fcs"] = [{"index": 0, "bits_lo": 0, "bits_hi": 0, "supplied": True}]
        sh_sp["auto_fcs"] = True
        shaders.append(sh_sp)

    textures: List[Dict[str, Any]] = []
    for _ in range(tex_cnt):
        w, h, usage, pitch, depth, fmt, mips, ubwc, samples, ttype = M2AM_TEX_STRUCT.unpack_from(meta, off)
        off += M2AM_TEX_STRUCT.size
        textures.append({
            "width": w,
            "height": h,
            "depth": depth,
            "format": fmt,
            "mip_levels": mips,
            "ubwc": bool(ubwc),
            "sample_count": samples,
            "usage": usage,
            "pitch": pitch,
            "tex_type": ttype,
        })

    samplers: List[Dict[str, Any]] = []
    for _ in range(samp_cnt):
        mag, mn, mip, ws, wt, wr, ce, cf, unnorm, aniso, _, _ = M2AM_SAMP_STRUCT.unpack_from(meta, off)
        off += M2AM_SAMP_STRUCT.size
        samplers.append({
            "mag_filter": mag,
            "min_filter": mn,
            "mip_filter": mip,
            "wrap_s": ws,
            "wrap_t": wt,
            "wrap_r": wr,
            "compare_enable": bool(ce),
            "compare_func": cf,
            "unnormalized_coords": bool(unnorm),
            "max_aniso": aniso,
        })

    rps: List[Dict[str, Any]] = []
    for _ in range(rp_cnt):
        (
            w, h,
            samples, use_gmem, mode_pref, cc, has_ds, ds_ubwc, ds_memless, fb_fetch,
            ds_fmt, bin_w, bin_h, nbx, nby, op_start, op_cnt_rp,
            d_ld, d_st, s_ld, s_st, ds_samp, hw_bin, clr_s, _pad,
            clr_d,
        ) = M2AM_RP_STRUCT.unpack_from(meta, off)
        off += M2AM_RP_STRUCT.size
        colors: List[Dict[str, Any]] = []
        for _ in range(cc):
            cfmt, rfmt, ld, st, cubwc, cmem, hres, mips, mip, csamp, r, g, b, a = (
                M2AM_RP_COLOR_STRUCT.unpack_from(meta, off)
            )
            off += M2AM_RP_COLOR_STRUCT.size
            colors.append({
                "format": cfmt,
                "resolve_format": rfmt,
                "load_action": ld,
                "store_action": st,
                "ubwc": bool(cubwc),
                "memoryless": bool(cmem),
                "has_resolve": bool(hres),
                "mip_levels": mips,
                "mip_level": mip,
                "samples": csamp,
                "clear_color": [r, g, b, a],
            })
        rp_dict: Dict[str, Any] = {
            "width": w,
            "height": h,
            "sample_count": samples,
            "use_gmem": bool(use_gmem),
            "mode_pref": mode_pref,
            "fb_fetch": bool(fb_fetch),
            "bin_w": bin_w,
            "bin_h": bin_h,
            "nbins_x": nbx,
            "nbins_y": nby,
            "hw_binning": bool(hw_bin),
            "colors": colors,
            "draws": [],
            "_op_start": op_start,
            "_op_count": op_cnt_rp,
        }
        if has_ds:
            rp_dict["ds"] = {
                "format": ds_fmt,
                "depth_load": d_ld,
                "depth_store": d_st,
                "stencil_load": s_ld,
                "stencil_store": s_st,
                "ubwc": bool(ds_ubwc),
                "memoryless": bool(ds_memless),
                "samples": ds_samp,
                "clear_depth": clr_d,
                "clear_stencil": clr_s,
            }
        rps.append(rp_dict)

    buf_pool: List[Dict[str, Any]] = []
    for _ in range(op_cnt):
        (
            rp_idx, vs_idx, fs_idx, _cs_idx,
            _okind, prim, _psamp, _mrt_cnt, is_idx, idx_ty, cull, _fcw,
            *rest,
        ) = M2AM_OP_STRUCT.unpack_from(meta, off)
        off += M2AM_OP_STRUCT.size
        # rest: 8 mrt_formats, 12B flags/counts, 7I, 1i, 6f, 4H
        bmask = rest[8]
        dtest = rest[9]
        dwrite = rest[10]
        dcmp = rest[11]
        stest = rest[12]
        bb_cnt = rest[15]
        tb_cnt = rest[16]
        sb_cnt = rest[17]
        idx_cnt, inst_cnt, vtx_cnt, vtx_start, idx_off, base_inst, sref, base_vtx = rest[20:28]

        buf_binds: List[Dict[str, Any]] = []
        for _ in range(bb_cnt):
            st_b, sl_b, str_b, sz_b, off_b = M2AM_OP_BUF_STRUCT.unpack_from(meta, off)
            off += M2AM_OP_BUF_STRUCT.size
            bidx = len(buf_pool)
            buf_pool.append({"bytes": [0] * min(max(sz_b, 64), 4096), "orig_size": max(sz_b, 64)})
            buf_binds.append({
                "stage": st_b,
                "slot": sl_b,
                "stride": str_b,
                "size": sz_b,
                "offset": off_b,
                "buf_idx": bidx,
            })
        tex_binds: List[Dict[str, Any]] = []
        for _ in range(tb_cnt):
            st_t, sl_t, tidx = M2AM_OP_TEX_STRUCT.unpack_from(meta, off)
            off += M2AM_OP_TEX_STRUCT.size
            tex_binds.append({"stage": st_t, "slot": sl_t, "tex_idx": tidx})
        samp_binds: List[Dict[str, Any]] = []
        for _ in range(sb_cnt):
            st_s, sl_s, sidx = M2AM_OP_SAMP_STRUCT.unpack_from(meta, off)
            off += M2AM_OP_SAMP_STRUCT.size
            samp_binds.append({"stage": st_s, "slot": sl_s, "samp_idx": sidx})

        idx_buf_idx = U32_MAX
        if is_idx:
            idx_buf_idx = len(buf_pool)
            ic_bytes = max(idx_cnt * (4 if idx_ty == 2 else 2), 64)
            ib_data = bytearray()
            for ii in range(idx_cnt):
                ib_data.extend(struct.pack("<H", ii & 0xFFFF))
            buf_pool.append({"hex": ib_data.hex(), "orig_size": ic_bytes})

        draw_dict = {
            "vs_idx": vs_idx,
            "fs_idx": fs_idx,
            "prim_type": prim,
            "cull_mode": cull,
            "blend_enable": bool(bmask & 1),
            "depth_test": bool(dtest),
            "depth_write": bool(dwrite),
            "depth_compare_op": dcmp,
            "stencil_test": bool(stest),
            "stencil_ref": sref,
            "is_indexed": bool(is_idx),
            "index_type": idx_ty,
            "index_count": idx_cnt,
            "instance_count": inst_cnt,
            "vertex_count": vtx_cnt,
            "vertex_start": vtx_start,
            "index_offset": idx_off,
            "base_vertex": base_vtx,
            "base_instance": base_inst,
            "index_buf_idx": idx_buf_idx,
            "buf_binds": buf_binds,
            "tex_binds": tex_binds,
            "samp_binds": samp_binds,
        }
        if rp_idx < len(rps):
            rps[rp_idx]["draws"].append(draw_dict)

    return {
        "proc_name": proc_name,
        "cb_seq": cb_seq,
        "shaders": shaders,
        "buffers": buf_pool,
        "textures": textures,
        "samplers": samplers,
        "rps": rps,
    }


# ---------------------------------------------------------------------------
# Replayer Execution (Offline & Android KGSL)
# ---------------------------------------------------------------------------

def run_offline_replay(
    offline_bin: str,
    m2at_path: str,
    want_crc: bool = False,
    verbose: bool = False,
) -> subprocess.CompletedProcess:
    cmd = [offline_bin, m2at_path]
    if want_crc:
        cmd.append("--crc")
    if verbose:
        cmd.append("--verbose")
    return subprocess.run(cmd, capture_output=True, text=True)


def run_android_replay(
    adb_bin: str,
    serial: str,
    kgsl_bin: str,
    m2at_path: str,
    want_crc: bool = False,
    verbose: bool = False,
) -> subprocess.CompletedProcess:
    remote_bin = "/data/local/tmp/m2a_cb_replay_kgsl"
    remote_trace = f"/data/local/tmp/{os.path.basename(m2at_path)}"
    subprocess.run(
        [adb_bin, "-s", serial, "push", kgsl_bin, remote_bin],
        capture_output=True,
        text=True,
        check=True,
    )
    subprocess.run(
        [adb_bin, "-s", serial, "push", m2at_path, remote_trace],
        capture_output=True,
        text=True,
        check=True,
    )
    subprocess.run(
        [adb_bin, "-s", serial, "shell", f"chmod 755 {remote_bin}"],
        capture_output=True,
        text=True,
        check=True,
    )
    flags = []
    if want_crc:
        flags.append("--crc")
    if verbose:
        flags.append("--verbose")
    cmd_str = f"{remote_bin} {remote_trace} {' '.join(flags)}".strip()
    return subprocess.run(
        [adb_bin, "-s", serial, "shell", cmd_str],
        capture_output=True,
        text=True,
    )


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="M2AT Multi-RP Trace Builder & Dual-Target Replayer")
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--preset", choices=["springboard_rp0_rp1", "iconservices_rp1_rp2"],
                     help="Built-in SpringBoard / iconservices repro preset")
    src.add_argument("--spec", help="Declarative JSON multi-RP trace spec")
    src.add_argument("--trace", help="Existing .m2at binary trace file")
    src.add_argument("--from-log", help="usb-kernel.log containing M2A_GPU_TRACE_* blocks")
    src.add_argument("--benchmark-overhead", action="store_true",
                     help="Benchmark disabled M2A_TRACE_ENABLED() check overhead")

    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--offline", action="store_true", help="Replay on host fake A750 simulator")
    mode.add_argument("--android", action="store_true", help="Replay on Android Adreno 750 via KGSL")
    mode.add_argument("--both", action="store_true", help="Replay on both offline and Android Adreno 750")

    ap.add_argument("--out", help="Output .m2at path (optional; defaults to temp or .cache)")
    ap.add_argument("--crc", action="store_true", help="Read back final RP color0 CRC32")
    ap.add_argument("--verbose", "-v", action="store_true", help="Verbose per-RP replay output")
    ap.add_argument("--cb-seq", type=int, default=None, help="Select specific cb=<seq> when using --from-log")
    ap.add_argument("--proc", default=None, help="Case-insensitive process name substring filter for --from-log")
    ap.add_argument("--list", action="store_true", help="List decoded CBs from --from-log and exit")
    ap.add_argument("--air-dir", help="Override .cache/gate0/air directory")
    ap.add_argument("--compile-cli", help="Path to m2a_compile_cli")
    ap.add_argument("--offline-bin", help="Path to m2a_cb_replay_offline")
    ap.add_argument("--kgsl-bin", help="Path to Android m2a_cb_replay_kgsl")
    ap.add_argument("--adb", help="Path to adb binary")
    ap.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL", ""),
                    help="ADB device serial (or set ANDROID_SERIAL)")
    args = ap.parse_args(argv)

    if args.benchmark_overhead:
        offline_bin = find_binary("m2a_cb_replay_offline", args.offline_bin)
        if not offline_bin:
            print("ERROR: m2a_cb_replay_offline binary not found", file=sys.stderr)
            return 1
        r = subprocess.run([offline_bin, "--benchmark-overhead"], check=False)
        return r.returncode

    if args.list:
        if not args.from_log:
            print("ERROR: --list requires --from-log", file=sys.stderr)
            return 1
        with open(args.from_log, "r", encoding="utf-8", errors="replace") as fp:
            blocks = parse_trace_blocks_from_log(fp.read())
        if args.proc:
            needle = args.proc.lower()
            blocks = [b for b in blocks if needle in b["proc"].lower()]
        if args.cb_seq is not None:
            blocks = [b for b in blocks if b["cb_seq"] == args.cb_seq]
        for b in blocks:
            sp = decode_m2am_to_spec(b["meta_bytes"])
            rp_desc = ", ".join(
                f"RP{ri}({rp['width']}x{rp['height']} d={len(rp['draws'])} gmem={int(rp['use_gmem'])})"
                for ri, rp in enumerate(sp["rps"])
            )
            print(
                f"proc={b['proc']:22s} cb={b['cb_seq']:2d} bytes={len(b['meta_bytes']):5d} "
                f"rps={len(sp['rps'])} shaders={len(sp['shaders'])} [{rp_desc}]"
            )
        return 0

    if not (args.offline or args.android or args.both):
        args.offline = True

    air_dir = find_air_dir(args.air_dir)
    compile_cli = find_binary("m2a_compile_cli", args.compile_cli)

    tmp_dir_ctx: Optional[tempfile.TemporaryDirectory] = None
    try:
        if args.trace:
            m2at_path = args.trace
        else:
            if not compile_cli:
                print("ERROR: m2a_compile_cli binary not found (build with M2A_ENABLE_COMPILER=ON)", file=sys.stderr)
                return 1
            if args.preset:
                spec = make_preset_spec(args.preset)
                default_name = f"{args.preset}.m2at"
            elif args.spec:
                with open(args.spec, "r", encoding="utf-8") as fp:
                    spec = json.load(fp)
                default_name = "spec.m2at"
            else:
                with open(args.from_log, "r", encoding="utf-8", errors="replace") as fp:
                    blocks = parse_trace_blocks_from_log(fp.read())
                if args.proc:
                    needle = args.proc.lower()
                    blocks = [b for b in blocks if needle in b["proc"].lower()]
                if not blocks:
                    print(f"ERROR: no complete M2A_GPU_TRACE_* blocks found in {args.from_log}", file=sys.stderr)
                    return 1
                chosen = blocks[0]
                if args.cb_seq is not None:
                    matches = [b for b in blocks if b["cb_seq"] == args.cb_seq]
                    if not matches:
                        print(f"ERROR: cb={args.cb_seq} not found in {args.from_log}", file=sys.stderr)
                        return 1
                    chosen = matches[0]
                spec = decode_m2am_to_spec(chosen["meta_bytes"])
                default_name = f"log_{chosen['proc']}_cb{chosen['cb_seq']}.m2at"

            m2at_bytes = build_m2at_from_spec(spec, compile_cli, air_dir)
            if args.out:
                m2at_path = args.out
                os.makedirs(os.path.dirname(os.path.abspath(m2at_path)), exist_ok=True)
            else:
                tmp_dir_ctx = tempfile.TemporaryDirectory(prefix="m2at_run_")
                m2at_path = os.path.join(tmp_dir_ctx.name, default_name)
            with open(m2at_path, "wb") as fp:
                fp.write(m2at_bytes)
            print(f"BUILT {m2at_path} ({len(m2at_bytes)} bytes)")

        rc = 0
        off_out = ""
        kgsl_out = ""

        if args.offline or args.both:
            offline_bin = find_binary("m2a_cb_replay_offline", args.offline_bin)
            if not offline_bin:
                print("ERROR: m2a_cb_replay_offline not found", file=sys.stderr)
                return 1
            r = run_offline_replay(offline_bin, m2at_path, want_crc=args.crc, verbose=args.verbose)
            off_out = r.stdout + r.stderr
            print("=== OFFLINE A750 SIMULATOR ===")
            print(off_out.rstrip())
            if r.returncode != 0:
                rc = r.returncode

        if args.android or args.both:
            adb_bin = find_adb(args.adb)
            kgsl_bin = find_binary("m2a_cb_replay_kgsl", args.kgsl_bin,
                                   os.path.join(REPO_ROOT, ".cache", "build-android"))
            if not adb_bin or not kgsl_bin:
                print(f"ERROR: adb={adb_bin} or m2a_cb_replay_kgsl={kgsl_bin} not found", file=sys.stderr)
                return 1
            r = run_android_replay(adb_bin, args.serial, kgsl_bin, m2at_path,
                                   want_crc=args.crc, verbose=args.verbose)
            kgsl_out = r.stdout + r.stderr
            print(f"=== ANDROID ADRENO 750 KGSL ({args.serial}) ===")
            print(kgsl_out.rstrip())
            if r.returncode != 0:
                rc = r.returncode

        if args.both:
            off_ok = "REPLAY_OFFLINE status=0 (OK)" in off_out
            kgsl_ok = "REPLAY_KGSL status=0 (OK)" in kgsl_out
            print(f"COMPARE offline={'PASS' if off_ok else 'FAIL'} android_kgsl={'PASS' if kgsl_ok else 'FAIL'}")

        return rc
    finally:
        if tmp_dir_ctx is not None:
            tmp_dir_ctx.cleanup()


if __name__ == "__main__":
    raise SystemExit(main())
