#!/usr/bin/env python3
"""Pure-Python M2AP / M2AS binary pack builder for metal2adreno.

Replaces the legacy monolithic C pack builder. Delegates only AIR -> NIR -> ir3
shader reflection & compilation to the thin C11 CLI `m2a_compile_cli`. All binary
pack layout strictly matches `tests/tier2_render/diff_pack/m2a_diff_pack_fmt.h`.

Pure Python 3 standard library only.
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import tempfile
import time
from typing import Any, Dict, List, Optional, Sequence, Tuple

# ---------------------------------------------------------------------------
# Binary ABI constants & structs (tests/tier2_render/diff_pack/m2a_diff_pack_fmt.h)
# ---------------------------------------------------------------------------

M2A_PACK_MAGIC = 0x4D324150   # "M2AP"
M2A_PACK_VERSION = 1
M2A_OUT_MAGIC = 0x4D32414F    # "M2AO"
M2A_OUT_VERSION = 1
M2A_MSPEC_MAGIC = 0x4D324153  # "M2AS"
M2A_MSPEC_VERSION = 1
M2A_CBLOB_MAGIC = 0x4D324342  # "M2CB"
M2A_CBLOB_VERSION = 1

M2A_PACK_MAX_IO = 64
M2A_PACK_MAX_CS_BINDS = 32
M2A_PACK_MAX_FS_BINDS = 32
M2A_PACK_MAX_PASSES = 2
M2A_PACK_MAX_DRAWS = 4
M2A_PACK_MAX_VBS = 2
M2A_PACK_MAX_ATTRS = 4
M2A_PACK_MAX_PREFETCH = 4
M2A_PACK_MAX_IMMS = 64
M2A_PACK_MAX_FCS = 64

M2A_PACK_STAGE_VERTEX = 1
M2A_PACK_STAGE_FRAGMENT = 2
M2A_PACK_STAGE_COMPUTE = 3

M2A_PACK_CASE_COMPUTE = 1
M2A_PACK_CASE_RENDER = 2

M2A_PACK_OUT_RGBA8 = 1
M2A_PACK_OUT_U32_F32 = 2
M2A_PACK_OUT_RAW_BYTES = 3

M2A_PACK_BIND_UBO = 0
M2A_PACK_BIND_IBO_RO = 1
M2A_PACK_BIND_IBO_RW = 2
M2A_PACK_BIND_TEX_2D = 3
M2A_PACK_BIND_TEX_2D_MS = 4
M2A_PACK_BIND_IMAGE_RW = 5
M2A_PACK_BIND_SAMPLER = 6

M2A_BINDLESS_SET_STAGE_BUF = 0
M2A_BINDLESS_SET_STAGE_TEX = 1
M2A_BINDLESS_SET_STAGE_SAMP = 2
M2A_BINDLESS_SET_STAGE_BUF_FS = 6
M2A_STAGE_BUF_UBO_BASE = 0
M2A_STAGE_BUF_IBO_BASE = 32
M2A_STAGE_BUF_IMG_BASE = 64
M2A_STAGE_TEX_BASE_FS = 32
M2A_STAGE_SAMP_BASE_FS = 32

M2A_PACK_BLEND_OPAQUE = 0
M2A_PACK_BLEND_STRAIGHT = 1
M2A_PACK_BLEND_PREMUL = 2

M2A_PACK_DS_NONE = 0
M2A_PACK_DS_LESS_ST_WRITE = 1
M2A_PACK_DS_LESS_ST_TEST = 2

M2A_PACK_ROUT_RT0 = 0
M2A_PACK_ROUT_RT1 = 1
M2A_PACK_ROUT_PASS0_RESOLVE = 2
M2A_PACK_ROUT_SRGB_RAW = 3

M2A_FMT_RG8_UNORM = 12
M2A_FMT_RGBA8_UNORM = 30
M2A_FMT_RGBA8_SRGB = 31
M2A_FMT_D24_UNORM_S8_UINT = 59

M2A_MFC_BOOL = 1
M2A_MFC_UINT = 2
M2A_MFC_INT = 3
M2A_MFC_FLOAT = 4
M2A_MFC_HALF = 5
M2A_MFC_UCHAR = 6
M2A_MFC_USHORT = 7
M2A_MFC_FLOAT2 = 8
M2A_MFC_FLOAT4 = 9
M2A_MFC_UINT4 = 10

U32_MAX = 0xFFFFFFFF

PACK_IO_STRUCT = struct.Struct("<8B")                  # 8 B
PACK_PREFETCH_STRUCT = struct.Struct("<8B2H")          # 12 B
PACK_SHADER_STRUCT = struct.Struct(
    "<64s19I24B3I512s512sI48si2Ii3I2I64IQ"
)                                                      # 1552 B
PACK_SAMPLER_STRUCT = struct.Struct("<6B2xf")          # 12 B
PACK_TEX_STRUCT = struct.Struct("<17I4xQQ")            # 88 B
PACK_BUF_STRUCT = struct.Struct("<QQ")                 # 16 B
PACK_BIND_STRUCT = struct.Struct("<6I12s")             # 36 B
PACK_DRAW_STRUCT = struct.Struct("<6I4f33I1152s2I")    # 1332 B
PACK_PASS_STRUCT = struct.Struct("<13I8fI5328s")       # 5416 B
PACK_CASE_STRUCT = struct.Struct("<64s14I1152sI10832s")# 12108 B
PACK_HDR_STRUCT = struct.Struct("<6I6Q")               # 72 B

MSPEC_FC_STRUCT = struct.Struct("<2I2QB7x")            # 32 B
MSPEC_CASE_STRUCT = struct.Struct(
    "<64s64s96s64s96s12I2048sI1152s13I4f"
)                                                      # 3704 B
MSPEC_HDR_STRUCT = struct.Struct("<6I5Q")              # 64 B

CBLOB_HDR_STRUCT = struct.Struct("<4I")                # 16 B


def _align_up(val: int, align: int) -> int:
    if align <= 1:
        return val
    return (val + align - 1) & ~(align - 1)


def _cstr(text: str, size: int) -> bytes:
    raw = text.encode("utf-8")[: size - 1]
    return raw.ljust(size, b"\x00")


def _f32(val: float) -> float:
    return struct.unpack("<f", struct.pack("<f", float(val)))[0]


def _f32_bits(val: float) -> int:
    return struct.unpack("<I", struct.pack("<f", float(val)))[0]


def pack_sampler(
    mag_linear: int = 0,
    min_linear: int = 0,
    mip_filter: int = 0,
    wrap_s: int = 0,
    wrap_t: int = 0,
    max_lod: float = 0.0,
    pixel_coord: int = 0,
) -> bytes:
    return PACK_SAMPLER_STRUCT.pack(
        mag_linear & 0xFF,
        min_linear & 0xFF,
        mip_filter & 0xFF,
        wrap_s & 0xFF,
        wrap_t & 0xFF,
        pixel_coord & 0xFF,
        float(max_lod),
    )


def pack_bind(
    kind: int,
    set_idx: int,
    slot: int,
    res_idx: int = 0,
    elem_bytes: int = 0,
    is_output: int = 0,
    sampler: Optional[bytes] = None,
) -> bytes:
    smp = sampler if sampler is not None else pack_sampler()
    return PACK_BIND_STRUCT.pack(
        kind & U32_MAX,
        set_idx & U32_MAX,
        slot & U32_MAX,
        res_idx & U32_MAX,
        elem_bytes & U32_MAX,
        is_output & U32_MAX,
        smp,
    )


def pack_draw(
    vs_shader_idx: int,
    fs_shader_idx: int,
    width: int,
    height: int,
    *,
    cull_mode: int = 0,
    blend_mode: int = 0,
    ds_mode: int = 0,
    stencil_ref: int = 0,
    vp: Optional[Tuple[float, float, float, float]] = None,
    sc: Optional[Tuple[int, int, int, int]] = None,
    vbs: Sequence[Tuple[int, int, int]] = (),
    attrs: Sequence[Tuple[int, int, int, int]] = (),
    ib_buf_idx: int = U32_MAX,
    vertex_or_index_count: int = 0,
    first_vertex_or_index: int = 0,
    instance_count: int = 1,
    fs_binds: Sequence[bytes] = (),
    temp_tex_bind_slot: int = U32_MAX,
    temp_tex_pass_idx: int = 0,
) -> bytes:
    vpx, vpy, vpw, vph = vp if vp is not None else (0.0, float(height), float(width), -float(height))
    scx, scy, scw, sch = sc if sc is not None else (0, 0, width, height)

    vb_buf_idx = [0, 0]
    vb_stride = [0, 0]
    vb_step = [0, 0]
    for i, (b_idx, stride, step) in enumerate(vbs[:M2A_PACK_MAX_VBS]):
        vb_buf_idx[i] = b_idx
        vb_stride[i] = stride
        vb_step[i] = step

    attr_loc = [0] * M2A_PACK_MAX_ATTRS
    attr_binding = [0] * M2A_PACK_MAX_ATTRS
    attr_offset = [0] * M2A_PACK_MAX_ATTRS
    attr_format = [0] * M2A_PACK_MAX_ATTRS
    for i, (loc, bnd, off, fmt) in enumerate(attrs[:M2A_PACK_MAX_ATTRS]):
        attr_loc[i] = loc
        attr_binding[i] = bnd
        attr_offset[i] = off
        attr_format[i] = fmt

    if len(fs_binds) > M2A_PACK_MAX_FS_BINDS:
        raise ValueError(f"too many fs_binds ({len(fs_binds)} > {M2A_PACK_MAX_FS_BINDS})")
    binds_blob = b"".join(fs_binds).ljust(M2A_PACK_MAX_FS_BINDS * PACK_BIND_STRUCT.size, b"\x00")

    return PACK_DRAW_STRUCT.pack(
        vs_shader_idx,
        fs_shader_idx,
        cull_mode,
        blend_mode,
        ds_mode,
        stencil_ref,
        float(vpx),
        float(vpy),
        float(vpw),
        float(vph),
        scx,
        scy,
        scw,
        sch,
        len(vbs),
        *vb_buf_idx,
        *vb_stride,
        *vb_step,
        len(attrs),
        *attr_loc,
        *attr_binding,
        *attr_offset,
        *attr_format,
        ib_buf_idx,
        vertex_or_index_count,
        first_vertex_or_index,
        instance_count,
        len(fs_binds),
        binds_blob,
        temp_tex_bind_slot,
        temp_tex_pass_idx,
    )


def pack_pass(
    width: int,
    height: int,
    color_fmt0: int,
    clear0: Tuple[float, float, float, float] = (0.0, 0.0, 0.0, 1.0),
    *,
    samples: int = 1,
    color_count: int = 1,
    color_fmt1: int = 0,
    has_ds: int = 0,
    ds_fmt: int = 0,
    load_op: int = 1,
    store_op: int = 0,
    mode_pref: int = 0,
    uses_fb_fetch: int = 0,
    msaa_resolve: int = 0,
    clear1: Tuple[float, float, float, float] = (0.0, 0.0, 0.0, 0.0),
    draws: Sequence[bytes] = (),
) -> bytes:
    if len(draws) > M2A_PACK_MAX_DRAWS:
        raise ValueError(f"too many draws ({len(draws)} > {M2A_PACK_MAX_DRAWS})")
    draws_blob = b"".join(draws).ljust(M2A_PACK_MAX_DRAWS * PACK_DRAW_STRUCT.size, b"\x00")
    return PACK_PASS_STRUCT.pack(
        width,
        height,
        samples,
        color_count,
        color_fmt0,
        color_fmt1,
        has_ds,
        ds_fmt,
        load_op,
        store_op,
        mode_pref,
        uses_fb_fetch,
        msaa_resolve,
        *clear0,
        *clear1,
        len(draws),
        draws_blob,
    )


def pack_compute_case(
    case_id: str,
    out_format: int,
    out_width: int,
    out_height: int,
    out_bytes: int,
    cs_shader_idx: int,
    local_size: Tuple[int, int, int],
    workgroups: Tuple[int, int, int],
    cs_binds: Sequence[bytes],
) -> bytes:
    if len(cs_binds) > M2A_PACK_MAX_CS_BINDS:
        raise ValueError(f"too many cs_binds ({len(cs_binds)} > {M2A_PACK_MAX_CS_BINDS})")
    binds_blob = b"".join(cs_binds).ljust(M2A_PACK_MAX_CS_BINDS * PACK_BIND_STRUCT.size, b"\x00")
    passes_blob = b"\x00" * (M2A_PACK_MAX_PASSES * PACK_PASS_STRUCT.size)
    return PACK_CASE_STRUCT.pack(
        _cstr(case_id, 64),
        M2A_PACK_CASE_COMPUTE,
        out_format,
        out_width,
        out_height,
        out_bytes,
        0,
        cs_shader_idx,
        *local_size,
        *workgroups,
        len(cs_binds),
        binds_blob,
        0,
        passes_blob,
    )


def pack_render_case(
    case_id: str,
    out_width: int,
    out_height: int,
    passes: Sequence[bytes],
    *,
    out_format: int = M2A_PACK_OUT_RGBA8,
    render_out_kind: int = M2A_PACK_ROUT_RT0,
    out_bytes: Optional[int] = None,
) -> bytes:
    if len(passes) > M2A_PACK_MAX_PASSES:
        raise ValueError(f"too many passes ({len(passes)} > {M2A_PACK_MAX_PASSES})")
    ob = out_bytes if out_bytes is not None else out_width * out_height * 4
    empty_binds = b"\x00" * (M2A_PACK_MAX_CS_BINDS * PACK_BIND_STRUCT.size)
    passes_blob = b"".join(passes).ljust(M2A_PACK_MAX_PASSES * PACK_PASS_STRUCT.size, b"\x00")
    return PACK_CASE_STRUCT.pack(
        _cstr(case_id, 64),
        M2A_PACK_CASE_RENDER,
        out_format,
        out_width,
        out_height,
        ob,
        render_out_kind,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        empty_binds,
        len(passes),
        passes_blob,
    )


def make_synthetic_shader_struct(name: str, stage: int, code_bytes: int, code_payload_off: int = 0) -> bytes:
    """Create a minimal valid m2a_pack_shader record (1552 bytes) for tests."""
    buf = bytearray(PACK_SHADER_STRUCT.size)
    buf[0:64] = _cstr(name, 64)
    struct.pack_into("<III", buf, 64, stage, code_bytes, code_bytes // 4)
    struct.pack_into("<Q", buf, PACK_SHADER_STRUCT.size - 8, code_payload_off)
    return bytes(buf)


class PackBuilder:
    """In-memory M2AP v1 binary pack assembler."""

    def __init__(self) -> None:
        self.shaders: List[bytes] = []
        self.textures: List[bytes] = []
        self.buffers: List[bytes] = []
        self.cases: List[bytes] = []
        self.payload = bytearray()

    def append_payload(self, data: bytes, align: int = 16) -> int:
        off = _align_up(len(self.payload), align)
        if off > len(self.payload):
            self.payload.extend(b"\x00" * (off - len(self.payload)))
        self.payload.extend(data)
        return off

    def add_buffer(self, data: bytes) -> int:
        idx = len(self.buffers)
        off = self.append_payload(data, 16)
        self.buffers.append(PACK_BUF_STRUCT.pack(off, len(data)))
        return idx

    def add_tex2d(
        self,
        width: int,
        height: int,
        mip_levels: int,
        fmt: int,
        data: bytes,
        mip_offsets: Optional[Sequence[int]] = None,
    ) -> int:
        idx = len(self.textures)
        moffs = [0] * 12
        if mip_offsets:
            for i, v in enumerate(mip_offsets[:12]):
                moffs[i] = int(v)
        off = self.append_payload(data, 16)
        self.textures.append(
            PACK_TEX_STRUCT.pack(
                width,
                height,
                mip_levels,
                1,
                fmt,
                *moffs,
                off,
                len(data),
            )
        )
        return idx

    def add_shader_raw(self, shader_struct_bytes: bytes, code_blob: bytes) -> int:
        if len(shader_struct_bytes) != PACK_SHADER_STRUCT.size:
            raise ValueError(f"bad shader struct size {len(shader_struct_bytes)}")
        idx = len(self.shaders)
        off = self.append_payload(code_blob, 128)
        mutable = bytearray(shader_struct_bytes)
        struct.pack_into("<Q", mutable, PACK_SHADER_STRUCT.size - 8, off)
        self.shaders.append(bytes(mutable))
        return idx

    def add_case(self, case_bytes: bytes) -> int:
        if len(case_bytes) != PACK_CASE_STRUCT.size:
            raise ValueError(f"bad case struct size {len(case_bytes)}")
        idx = len(self.cases)
        self.cases.append(case_bytes)
        return idx

    def write(self, path: str) -> int:
        hdr_sz = PACK_HDR_STRUCT.size
        sh_sz = len(self.shaders) * PACK_SHADER_STRUCT.size
        tx_sz = len(self.textures) * PACK_TEX_STRUCT.size
        bf_sz = len(self.buffers) * PACK_BUF_STRUCT.size
        cs_sz = len(self.cases) * PACK_CASE_STRUCT.size

        off_sh = _align_up(hdr_sz, 16)
        off_tx = _align_up(off_sh + sh_sz, 16)
        off_bf = _align_up(off_tx + tx_sz, 16)
        off_cs = _align_up(off_bf + bf_sz, 16)
        off_pl = _align_up(off_cs + cs_sz, 128)
        total = off_pl + len(self.payload)

        hdr = PACK_HDR_STRUCT.pack(
            M2A_PACK_MAGIC,
            M2A_PACK_VERSION,
            len(self.shaders),
            len(self.textures),
            len(self.buffers),
            len(self.cases),
            off_sh,
            off_tx,
            off_bf,
            off_cs,
            off_pl,
            total,
        )

        parent = os.path.dirname(os.path.abspath(path))
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(path, "wb") as fp:
            pos = 0
            fp.write(hdr)
            pos += len(hdr)
            for off, items in (
                (off_sh, self.shaders),
                (off_tx, self.textures),
                (off_bf, self.buffers),
                (off_cs, self.cases),
            ):
                if off > pos:
                    fp.write(b"\x00" * (off - pos))
                    pos = off
                for item in items:
                    fp.write(item)
                    pos += len(item)
            if off_pl > pos:
                fp.write(b"\x00" * (off_pl - pos))
                pos = off_pl
            if self.payload:
                fp.write(self.payload)
                pos += len(self.payload)
        return total


class MspecBuilder:
    """In-memory M2AS v1 Mac reflection-driven spec pack assembler."""

    def __init__(self) -> None:
        self.cases: List[bytes] = []

    def add_case(
        self,
        case_id: str,
        metallib_name: str,
        fn_name: str,
        kind: int,
        out_format: int,
        out_width: int,
        out_height: int,
        out_bytes: int,
        *,
        vs_metallib_name: str = "",
        vs_fn_name: str = "",
        workgroups: Tuple[int, int, int] = (0, 0, 0),
        local_size: Tuple[int, int, int] = (0, 0, 0),
        fcs: Sequence[Tuple[int, int, int, int, int]] = (),
        binds: Sequence[bytes] = (),
        vb_buf_idx: int = U32_MAX,
        vb_stride: int = 0,
        attrs: Sequence[Tuple[int, int]] = (),
        vertex_count: int = 0,
        uses_fb_fetch: int = 0,
        clear_color: Tuple[float, float, float, float] = (0.0, 0.0, 0.0, 0.0),
    ) -> int:
        if len(fcs) > M2A_PACK_MAX_FCS:
            raise ValueError(f"too many mspec fcs ({len(fcs)})")
        if len(binds) > M2A_PACK_MAX_FS_BINDS:
            raise ValueError(f"too many mspec binds ({len(binds)})")

        fcs_blob = b"".join(
            MSPEC_FC_STRUCT.pack(idx, mtype, blo, bhi, sup) for idx, mtype, blo, bhi, sup in fcs
        ).ljust(M2A_PACK_MAX_FCS * MSPEC_FC_STRUCT.size, b"\x00")
        binds_blob = b"".join(binds).ljust(M2A_PACK_MAX_FS_BINDS * PACK_BIND_STRUCT.size, b"\x00")

        attr_loc = [0] * M2A_PACK_MAX_ATTRS
        attr_off = [0] * M2A_PACK_MAX_ATTRS
        for i, (loc, off) in enumerate(attrs[:M2A_PACK_MAX_ATTRS]):
            attr_loc[i] = loc
            attr_off[i] = off

        rec = MSPEC_CASE_STRUCT.pack(
            _cstr(case_id, 64),
            _cstr(metallib_name, 64),
            _cstr(fn_name, 96),
            _cstr(vs_metallib_name, 64),
            _cstr(vs_fn_name, 96),
            kind,
            out_format,
            out_width,
            out_height,
            out_bytes,
            *workgroups,
            *local_size,
            len(fcs),
            fcs_blob,
            len(binds),
            binds_blob,
            vb_buf_idx,
            vb_stride,
            len(attrs),
            *attr_loc,
            *attr_off,
            vertex_count,
            uses_fb_fetch,
            *clear_color,
        )
        idx = len(self.cases)
        self.cases.append(rec)
        return idx

    def write(self, pb: PackBuilder, path: str, payload_limit: Optional[int] = None) -> int:
        pl_bytes = pb.payload[:payload_limit] if payload_limit is not None else pb.payload
        hdr_sz = MSPEC_HDR_STRUCT.size
        tx_sz = len(pb.textures) * PACK_TEX_STRUCT.size
        bf_sz = len(pb.buffers) * PACK_BUF_STRUCT.size
        cs_sz = len(self.cases) * MSPEC_CASE_STRUCT.size

        off_tx = _align_up(hdr_sz, 16)
        off_bf = _align_up(off_tx + tx_sz, 16)
        off_cs = _align_up(off_bf + bf_sz, 16)
        off_pl = _align_up(off_cs + cs_sz, 128)
        total = off_pl + len(pl_bytes)

        hdr = MSPEC_HDR_STRUCT.pack(
            M2A_MSPEC_MAGIC,
            M2A_MSPEC_VERSION,
            len(pb.textures),
            len(pb.buffers),
            len(self.cases),
            0,
            off_tx,
            off_bf,
            off_cs,
            off_pl,
            total,
        )

        parent = os.path.dirname(os.path.abspath(path))
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(path, "wb") as fp:
            pos = 0
            fp.write(hdr)
            pos += len(hdr)
            for off, items in ((off_tx, pb.textures), (off_bf, pb.buffers), (off_cs, self.cases)):
                if off > pos:
                    fp.write(b"\x00" * (off - pos))
                    pos = off
                for item in items:
                    fp.write(item)
                    pos += len(item)
            if off_pl > pos:
                fp.write(b"\x00" * (off_pl - pos))
            if pl_bytes:
                fp.write(pl_bytes)
        return total


# ---------------------------------------------------------------------------
# Thin Compiler CLI Wrappers
# ---------------------------------------------------------------------------


def find_compile_cli(build_dir: str) -> str:
    """Locate m2a_compile_cli inside a CMake build directory."""
    candidates = [
        os.path.join(build_dir, "m2a_compile_cli"),
        os.path.join(build_dir, "tools", "m2a_compile_cli"),
    ]
    for cand in candidates:
        if os.path.isfile(cand):
            return cand
    raise FileNotFoundError(
        f"m2a_compile_cli not found in {build_dir} (checked {', '.join(candidates)})"
    )


def inspect_metallib(compile_cli: str, metallib_path: str) -> Dict[str, Any]:
    """Run `m2a_compile_cli --inspect <metallib>` and return parsed JSON."""
    proc = subprocess.run(
        [compile_cli, "--inspect", metallib_path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"m2a_compile_cli --inspect failed ({proc.returncode}) on {metallib_path}: {proc.stderr.strip()}"
        )
    return json.loads(proc.stdout)


def compile_manifest(
    compile_cli: str,
    shaders: Sequence[Dict[str, Any]],
) -> Tuple[List[Tuple[bytes, bytes]], List[Dict[str, Any]]]:
    """Compile a batch of shader entries via `m2a_compile_cli --compile-manifest`.

    Returns (compiled_blobs, meta_entries) aligned 1:1 with `shaders`, where
    `compiled_blobs[i]` is `(m2a_pack_shader_bytes, code_bytes)` (empty if optional & failed).
    """
    with tempfile.TemporaryDirectory() as tmp:
        manifest_path = os.path.join(tmp, "manifest.json")
        out_bin = os.path.join(tmp, "compiled.bin")
        meta_json = os.path.join(tmp, "meta.json")
        with open(manifest_path, "w", encoding="utf-8") as fp:
            json.dump({"shaders": list(shaders)}, fp)

        proc = subprocess.run(
            [compile_cli, "--compile-manifest", manifest_path, "--out", out_bin, "--meta-out", meta_json],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if proc.returncode != 0:
            raise RuntimeError(
                f"m2a_compile_cli --compile-manifest failed ({proc.returncode}): {proc.stderr.strip()}"
            )

        with open(meta_json, "r", encoding="utf-8") as fp:
            meta = json.load(fp).get("shaders", [])
        with open(out_bin, "rb") as fp:
            blob = fp.read()

    magic, ver, count, pl_off = CBLOB_HDR_STRUCT.unpack_from(blob, 0)
    if magic != M2A_CBLOB_MAGIC or ver != M2A_CBLOB_VERSION:
        raise RuntimeError(f"invalid compiled blob header: magic=0x{magic:08x} ver={ver}")
    if count != len(shaders):
        raise RuntimeError(f"compiled shader count mismatch: {count} != {len(shaders)}")

    results: List[Tuple[bytes, bytes]] = []
    sh_sz = PACK_SHADER_STRUCT.size
    tbl_off = CBLOB_HDR_STRUCT.size
    for i in range(count):
        s_bytes = blob[tbl_off + i * sh_sz : tbl_off + (i + 1) * sh_sz]
        code_bytes = struct.unpack_from("<I", s_bytes, 68)[0]
        code_off = struct.unpack_from("<Q", s_bytes, sh_sz - 8)[0]
        if code_bytes > 0:
            c_blob = blob[pl_off + code_off : pl_off + code_off + code_bytes]
        else:
            c_blob = b""
        results.append((s_bytes, c_blob))
    return results, meta


# ---------------------------------------------------------------------------
# Part 1 Builder (C01..C12 + fc10_super)
# ---------------------------------------------------------------------------


def _pack_cpu_vtx(
    pos: Tuple[float, float, float, float],
    a: Tuple[float, float, float, float] = (0.0, 0.0, 0.0, 0.0),
    b: Tuple[float, float, float, float] = (0.0, 0.0, 0.0, 0.0),
    c: Tuple[float, float, float, float] = (0.0, 0.0, 0.0, 0.0),
    *,
    flip_y: bool = False,
) -> bytes:
    x, y, z, w = pos
    if flip_y:
        y = -y
    return struct.pack("<16f", x, y, z, w, *a, *b, *c)


def _quad_tris(q: Sequence[Tuple[Any, ...]]) -> List[Tuple[Any, ...]]:
    return [q[0], q[1], q[2], q[0], q[2], q[3]]


def _xorshift32(state: int) -> int:
    x = state & U32_MAX
    x ^= (x << 13) & U32_MAX
    x ^= (x >> 17) & U32_MAX
    x ^= (x << 5) & U32_MAX
    return x & U32_MAX


def _fc10_combo_values(combo_idx: int) -> List[Dict[str, Any]]:
    """Generate the exact deterministic xorshift32 FC list for fc10_super variant `combo_idx`."""
    rng = 0x5EED2026
    fcs: List[Dict[str, Any]] = []
    f025 = _f32(0.25)
    f001 = _f32(0.01)
    for c in range(combo_idx + 1):
        rng = _xorshift32(rng)
        b0 = 1 if (rng & 1) else 0
        rng = _xorshift32(rng)
        b1 = 1 if (rng & 1) else 0
        rng = _xorshift32(rng)
        b2 = 1 if (rng & 1) else 0
        def_b3 = (c % 4) != 0
        rng = _xorshift32(rng)
        b3 = 1 if (rng & 1) else 0
        rng = _xorshift32(rng)
        u0 = rng & 0xFF
        rng = _xorshift32(rng)
        u1 = 1 + (rng % 4)
        rng = _xorshift32(rng)
        u2 = rng
        rng = _xorshift32(rng)
        f0 = _f32(f025 + _f32(float(rng % 16) * f025))
        rng = _xorshift32(rng)
        f1 = _f32(-2.0 + _f32(float(rng % 17) * f025))
        rng = _xorshift32(rng)
        f2 = _f32(float(rng % 101) * f001)

        if c == combo_idx:
            fcs = [
                {"index": 0, "bits_lo": b0, "supplied": True},
                {"index": 1, "bits_lo": b1, "supplied": True},
                {"index": 2, "bits_lo": b2, "supplied": True},
                {"index": 3, "bits_lo": b3 if def_b3 else 0, "supplied": def_b3},
                {"index": 4, "bits_lo": u0, "supplied": True},
                {"index": 5, "bits_lo": u1, "supplied": True},
                {"index": 6, "bits_lo": u2, "supplied": True},
                {"index": 7, "bits_lo": _f32_bits(f0), "supplied": True},
                {"index": 8, "bits_lo": _f32_bits(f1), "supplied": True},
                {"index": 9, "bits_lo": _f32_bits(f2), "supplied": True},
            ]
    return fcs


def _apply_fc_overrides(fcs: List[Dict[str, Any]], fc_overrides: Optional[Dict[int, Any]]) -> List[Dict[str, Any]]:
    if not fc_overrides:
        return fcs
    by_idx = {int(item["index"]): dict(item) for item in fcs}
    for idx, val in sorted(fc_overrides.items()):
        if isinstance(val, bool):
            bits = 1 if val else 0
        elif isinstance(val, float):
            bits = _f32_bits(val)
        else:
            bits = int(val) & 0xFFFFFFFFFFFFFFFF
        by_idx[int(idx)] = {"index": int(idx), "bits_lo": bits, "supplied": True}
    return [by_idx[k] for k in sorted(by_idx)]


def _pos_a_attrs(nattrs: int) -> List[Tuple[int, int, int, int]]:
    return [(i, 0, i * 16, 0) for i in range(nattrs)]


def build_part1_pack(
    compile_cli: str,
    lib_dir: str,
    out_pack: str,
    *,
    fc10_count: int = 256,
    case_id_filter: Optional[str] = None,
    func_override: Optional[str] = None,
    fc_overrides: Optional[Dict[int, Any]] = None,
) -> Dict[str, Any]:
    """Build Part 1 shaders.pack (C01..C12 + fc10_super) via m2a_compile_cli."""
    t0 = time.monotonic()

    lib_paths = {
        "c01": os.path.join(lib_dir, "c01_compute.metallib"),
        "core": os.path.join(lib_dir, "c02_c08_c10_core.metallib"),
        "c09": os.path.join(lib_dir, "c09_blur.metallib"),
        "c11": os.path.join(lib_dir, "c11_msaa.metallib"),
        "c12": os.path.join(lib_dir, "c12_fbfetch_bindless.metallib"),
        "fc10": os.path.join(lib_dir, "fc10_super.metallib"),
    }

    base_shader_specs: List[Tuple[str, str, str]] = [
        ("c01_compute", "c01", "c01_compute"),
        ("vs_pos_col", "core", "vs_pos_col"),
        ("fs_col", "core", "fs_col"),
        ("vs_pos_uv", "core", "vs_pos_uv"),
        ("fs_tex", "core", "fs_tex"),
        ("fs_mrt2", "core", "fs_mrt2"),
        ("vs_instanced", "core", "vs_instanced"),
        ("fs_tex_lod", "core", "fs_tex_lod"),
        ("vs_fullscreen_tri", "c09", "vs_fullscreen_tri"),
        ("fs_separable_blur9", "c09", "fs_separable_blur9"),
        ("vs_ui_quad", "core", "vs_ui_quad"),
        ("fs_sdf_rounded_rect", "core", "fs_sdf_rounded_rect"),
        ("vs_msaa", "c11", "vs_msaa"),
        ("fs_msaa", "c11", "fs_msaa"),
        ("vs_msaa_resolve", "c11", "vs_msaa_resolve"),
        ("fs_msaa_resolve", "c11", "fs_msaa_resolve"),
        ("vs_c12", "c12", "vs_c12"),
        ("fs_c12_bindless", "c12", "fs_c12_bindless"),
        ("fs_c12_fbfetch", "c12", "fs_c12_fbfetch"),
        ("vs_fc10_quad", "fc10", "vs_fc10_quad"),
    ]

    # Determine which cases to emit
    base_case_ids = {
        "C01", "C02", "C03", "C04", "C05", "C06_RT0", "C06_RT1",
        "C07", "C08", "C09", "C10", "C11", "C11_SHADER_RESOLVE", "C12",
    }

    fc10_indices: List[int] = list(range(fc10_count))
    emit_compute_fc10 = True
    emit_frag_fc10 = True
    emit_base_ids = set(base_case_ids)

    if case_id_filter:
        if case_id_filter in base_case_ids:
            emit_base_ids = {case_id_filter}
            emit_compute_fc10 = False
            emit_frag_fc10 = False
            fc10_indices = []
        elif case_id_filter.startswith("fc10_compute_"):
            emit_base_ids = set()
            emit_frag_fc10 = False
            idx = int(case_id_filter.split("_")[-1])
            fc10_indices = [idx]
        elif case_id_filter.startswith("fc10_frag_"):
            emit_base_ids = set()
            emit_compute_fc10 = False
            idx = int(case_id_filter.split("_")[-1])
            fc10_indices = [idx]

    needed_base_shaders = {lbl for lbl, _, _ in base_shader_specs} if emit_base_ids else set()
    if emit_frag_fc10 and fc10_indices:
        needed_base_shaders.add("vs_fc10_quad")

    manifest: List[Dict[str, Any]] = []
    manifest_map: Dict[str, int] = {}

    def _add_manifest(label: str, lib_key: str, fn_name: str, fcs: Sequence[Dict[str, Any]]) -> None:
        manifest_map[label] = len(manifest)
        manifest.append(
            {
                "label": label,
                "metallib": lib_paths[lib_key],
                "fn": fn_name,
                "fcs": list(fcs),
            }
        )

    for label, lib_key, fn_name in base_shader_specs:
        if label in needed_base_shaders:
            _add_manifest(label, lib_key, fn_name, [])

    fc10_fcs_by_idx: Dict[int, List[Dict[str, Any]]] = {}
    for c in fc10_indices:
        fcs = _apply_fc_overrides(_fc10_combo_values(c), fc_overrides)
        fc10_fcs_by_idx[c] = fcs
        if emit_compute_fc10:
            _add_manifest(f"fc10_compute_{c:02d}", "fc10", "fc10_compute", fcs)
        if emit_frag_fc10:
            _add_manifest(f"fc10_frag_{c:02d}", "fc10", "fs_fc10_frag", fcs)

    # Custom fixed --func without matching standard case_id
    custom_fixed = (
        case_id_filter is not None
        and case_id_filter not in base_case_ids
        and not case_id_filter.startswith("fc10_compute_")
        and not case_id_filter.startswith("fc10_frag_")
    ) or (case_id_filter is None and func_override is not None)

    if custom_fixed and func_override:
        # Locate func in any Part 1 metallib
        target_lib = None
        for lk, lp in lib_paths.items():
            info = inspect_metallib(compile_cli, lp)
            if any(f["name"] == func_override for f in info["functions"]):
                target_lib = lk
                break
        if target_lib is None:
            raise FileNotFoundError(f"function {func_override!r} not found in {lib_dir}")
        custom_fcs = _apply_fc_overrides([], fc_overrides)
        emit_base_ids = set()
        fc10_indices = []
        manifest.clear()
        manifest_map.clear()
        _add_manifest(case_id_filter or func_override, target_lib, func_override, custom_fcs)
        if func_override == "fs_fc10_frag":
            _add_manifest("vs_fc10_quad", "fc10", "vs_fc10_quad", [])

    compiled, meta = compile_manifest(compile_cli, manifest)
    pb = PackBuilder()
    sh_idx: Dict[str, int] = {}
    for item, (s_bytes, c_blob) in zip(manifest, compiled):
        sh_idx[item["label"]] = pb.add_shader_raw(s_bytes, c_blob)

    if custom_fixed and func_override:
        cid = case_id_filter or func_override
        st = meta[0]["stage"]
        if st == "compute":
            n_elems = 256
            inp = bytearray()
            for i in range(n_elems):
                uv = (0x24681357 ^ ((i * 0x9E3779B1) & U32_MAX)) & U32_MAX
                fv = ((i % 64) - 32) * 0.375
                inp.extend(struct.pack("<If", uv, fv))
            b_src = pb.add_buffer(bytes(inp))
            b_dst = pb.add_buffer(b"\xEE" * len(inp))
            pb.add_case(
                pack_compute_case(
                    cid, M2A_PACK_OUT_U32_F32, n_elems, 1, len(inp), sh_idx[cid],
                    (64, 1, 1), (n_elems // 64, 1, 1),
                    [
                        pack_bind(M2A_PACK_BIND_IBO_RO, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_IBO_BASE + 0, b_src, 4, 0),
                        pack_bind(M2A_PACK_BIND_IBO_RW, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_IBO_BASE + 1, b_dst, 4, 1),
                    ],
                )
            )
        else:
            vs_id = sh_idx.get("vs_fc10_quad", sh_idx[cid])
            p0 = pack_pass(
                64, 64, M2A_FMT_RGBA8_UNORM, (0.0, 0.0, 0.0, 1.0),
                draws=[pack_draw(vs_id, sh_idx[cid], 64, 64, vertex_or_index_count=3)],
            )
            pb.add_case(pack_render_case(cid, 64, 64, [p0]))

    # --- Base cases C01..C12 ---
    if "C01" in emit_base_ids:
        n = 4096
        inp = bytearray()
        for i in range(n):
            u_val = (0x10203000 + i * 7) & U32_MAX
            f_val = float((i % 1024) - 512) * 0.25
            inp.extend(struct.pack("<If", u_val, f_val))
        b_src = pb.add_buffer(bytes(inp))
        b_dst = pb.add_buffer(b"\xEE" * len(inp))
        b_prm = pb.add_buffer(struct.pack("<IIff", 0x00010003, 0x13572468, 1.75, -3.25))
        pb.add_case(
            pack_compute_case(
                "C01", M2A_PACK_OUT_U32_F32, n, 1, len(inp), sh_idx["c01_compute"],
                (64, 1, 1), (n // 64, 1, 1),
                [
                    pack_bind(M2A_PACK_BIND_IBO_RO, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_IBO_BASE + 0, b_src, 4, 0),
                    pack_bind(M2A_PACK_BIND_IBO_RW, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_IBO_BASE + 1, b_dst, 4, 1),
                    pack_bind(M2A_PACK_BIND_UBO, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_UBO_BASE + 2, b_prm, 0, 0),
                ],
            )
        )

    if "C02" in emit_base_ids:
        verts = b"".join([
            _pack_cpu_vtx((-0.75, 0.75, 0.5, 1.0), (1, 0, 0, 1), flip_y=True),
            _pack_cpu_vtx((0.75, 0.75, 0.5, 1.0), (0, 1, 0, 1), flip_y=True),
            _pack_cpu_vtx((0.00, -0.75, 0.5, 1.0), (0, 0, 1, 1), flip_y=True),
        ])
        vb = pb.add_buffer(verts)
        d0 = pack_draw(
            sh_idx["vs_pos_col"], sh_idx["fs_col"], 128, 128,
            vbs=[(vb, 64, 0)], attrs=_pos_a_attrs(2), vertex_or_index_count=3,
        )
        p0 = pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0.1, 0.2, 0.4, 1.0), draws=[d0])
        pb.add_case(pack_render_case("C02", 128, 128, [p0]))

    if "C03" in emit_base_ids:
        px = bytearray(32 * 32 * 4)
        for y in range(32):
            for x in range(32):
                off = (y * 32 + x) * 4
                blk = (((x // 8) + (y // 8)) & 1) != 0
                px[off : off + 4] = bytes((x * 8, y * 8, 220 if blk else 40, 255))
        tex = pb.add_tex2d(32, 32, 1, M2A_FMT_RGBA8_UNORM, bytes(px))
        q0 = [
            ((-1.0, -1.0, 0.5, 1.0), (0.0, 0.0, 0.0, 1.0)),
            ((0.0, -1.0, 0.5, 1.0), (2.0, 0.0, 0.0, 1.0)),
            ((0.0, 1.0, 0.5, 1.0), (2.0, 2.0, 0.0, 1.0)),
            ((-1.0, 1.0, 0.5, 1.0), (0.0, 2.0, 0.0, 1.0)),
        ]
        q1 = [
            ((0.0, -1.0, 0.5, 1.0), (-0.2, -0.2, 0.0, 1.0)),
            ((1.0, -1.0, 0.5, 1.0), (1.2, -0.2, 0.0, 1.0)),
            ((1.0, 1.0, 0.5, 1.0), (1.2, 1.2, 0.0, 1.0)),
            ((0.0, 1.0, 0.5, 1.0), (-0.2, 1.2, 0.0, 1.0)),
        ]
        all_v = b"".join(_pack_cpu_vtx(p, a, flip_y=True) for p, a in _quad_tris(q0) + _quad_tris(q1))
        vb = pb.add_buffer(all_v)
        draws = []
        for d in range(2):
            smp = pack_sampler(0, 0, 0, 0, 0, 0.0) if d == 0 else pack_sampler(1, 1, 0, 1, 1, 0.0)
            draws.append(
                pack_draw(
                    sh_idx["vs_pos_uv"], sh_idx["fs_tex"], 128, 128,
                    vbs=[(vb, 64, 0)], attrs=_pos_a_attrs(2),
                    first_vertex_or_index=d * 6, vertex_or_index_count=6,
                    fs_binds=[
                        pack_bind(M2A_PACK_BIND_TEX_2D, M2A_BINDLESS_SET_STAGE_TEX, M2A_STAGE_TEX_BASE_FS + 0, tex),
                        pack_bind(M2A_PACK_BIND_SAMPLER, M2A_BINDLESS_SET_STAGE_SAMP, M2A_STAGE_SAMP_BASE_FS + 0, 0, sampler=smp),
                    ],
                )
            )
        pb.add_case(pack_render_case("C03", 128, 128, [pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0, 0, 0, 1), draws=draws)]))

    if "C04" in emit_base_ids:
        cols = [(0.0, 0.9, 0.1, 1.0), (1.0, 0.4, 0.0, 0.5), (0.0, 0.3, 0.45, 0.5)]
        all_v = b"".join(
            _pack_cpu_vtx(pos, col, flip_y=True)
            for col in cols
            for pos in _quad_tris([(-1, -1, 0.5, 1), (1, -1, 0.5, 1), (1, 1, 0.5, 1), (-1, 1, 0.5, 1)])
        )
        vb = pb.add_buffer(all_v)
        scs = [(16, 16, 96, 96), (24, 24, 80, 60), (40, 40, 64, 64)]
        bms = [M2A_PACK_BLEND_OPAQUE, M2A_PACK_BLEND_STRAIGHT, M2A_PACK_BLEND_PREMUL]
        draws = [
            pack_draw(
                sh_idx["vs_pos_col"], sh_idx["fs_col"], 128, 128,
                blend_mode=bms[d], vp=(8.0, 120.0, 112.0, -112.0), sc=scs[d],
                vbs=[(vb, 64, 0)], attrs=_pos_a_attrs(2),
                first_vertex_or_index=d * 6, vertex_or_index_count=6,
            )
            for d in range(3)
        ]
        pb.add_case(pack_render_case("C04", 128, 128, [pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0.1, 0.1, 0.25, 1.0), draws=draws)]))

    if "C05" in emit_base_ids:
        specs = [
            (0.625, 0.50, (0, 1, 0, 1)),
            (1.000, 0.25, (1, 0, 0, 1)),
            (0.375, 0.75, (0, 0, 1, 1)),
        ]
        all_v = b"".join(
            _pack_cpu_vtx(pos, col, flip_y=True)
            for e, z, col in specs
            for pos in _quad_tris([(-e, -e, z, 1), (e, -e, z, 1), (e, e, z, 1), (-e, e, z, 1)])
        )
        vb = pb.add_buffer(all_v)
        draws = [
            pack_draw(
                sh_idx["vs_pos_col"], sh_idx["fs_col"], 128, 128,
                ds_mode=M2A_PACK_DS_LESS_ST_WRITE if d == 0 else M2A_PACK_DS_LESS_ST_TEST,
                stencil_ref=1, vbs=[(vb, 64, 0)], attrs=_pos_a_attrs(2),
                first_vertex_or_index=d * 6, vertex_or_index_count=6,
            )
            for d in range(3)
        ]
        p0 = pack_pass(
            128, 128, M2A_FMT_RGBA8_UNORM, (0.1, 0.1, 0.15, 1.0),
            has_ds=1, ds_fmt=M2A_FMT_D24_UNORM_S8_UINT, draws=draws,
        )
        pb.add_case(pack_render_case("C05", 128, 128, [p0]))

    if "C06_RT0" in emit_base_ids or "C06_RT1" in emit_base_ids:
        verts = b"".join([
            _pack_cpu_vtx((-0.80, 0.80, 0.5, 1.0), (1, 0, 0, 1), flip_y=True),
            _pack_cpu_vtx((0.80, 0.80, 0.5, 1.0), (0, 1, 0, 1), flip_y=True),
            _pack_cpu_vtx((0.00, -0.80, 0.5, 1.0), (0, 0, 1, 1), flip_y=True),
        ])
        vb = pb.add_buffer(verts)
        for rt in (0, 1):
            cid = f"C06_RT{rt}"
            if cid not in emit_base_ids:
                continue
            d0 = pack_draw(
                sh_idx["vs_pos_col"], sh_idx["fs_mrt2"], 128, 128,
                vbs=[(vb, 64, 0)], attrs=_pos_a_attrs(2), vertex_or_index_count=3,
            )
            p0 = pack_pass(
                128, 128, M2A_FMT_RGBA8_UNORM, (0.05, 0.05, 0.05, 1.0),
                color_count=2, color_fmt1=M2A_FMT_RGBA8_UNORM,
                clear1=(0.20, 0.10, 0.05, 1.0), draws=[d0],
            )
            pb.add_case(
                pack_render_case(
                    cid, 128, 128, [p0],
                    render_out_kind=M2A_PACK_ROUT_RT0 if rt == 0 else M2A_PACK_ROUT_RT1,
                )
            )

    if "C07" in emit_base_ids:
        v_pos = struct.pack(
            "<16f",
            -0.22, 0.22, 0.5, 1.0,
            0.22, 0.22, 0.5, 1.0,
            0.22, -0.22, 0.5, 1.0,
            -0.22, -0.22, 0.5, 1.0,
        )
        indices = struct.pack("<6H", 0, 1, 2, 0, 2, 3)
        insts = struct.pack(
            "<32f",
            -0.5, 0.5, 0, 0, 1.0, 0.1, 0.1, 1.0,
            0.5, 0.5, 0, 0, 0.1, 1.0, 0.1, 1.0,
            -0.5, -0.5, 0, 0, 0.1, 0.2, 1.0, 1.0,
            0.5, -0.5, 0, 0, 1.0, 0.9, 0.1, 1.0,
        )
        vb0 = pb.add_buffer(v_pos)
        vb1 = pb.add_buffer(insts)
        ibo = pb.add_buffer(indices)
        d0 = pack_draw(
            sh_idx["vs_instanced"], sh_idx["fs_col"], 128, 128,
            vbs=[(vb0, 16, 0), (vb1, 32, 1)],
            attrs=[(0, 0, 0, 0), (1, 1, 0, 0), (2, 1, 16, 0)],
            ib_buf_idx=ibo, vertex_or_index_count=6, instance_count=4,
        )
        pb.add_case(pack_render_case("C07", 128, 128, [pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0.08, 0.08, 0.12, 1.0), draws=[d0])]))

    if "C08" in emit_base_ids:
        mip_cols = [(240, 80, 40, 255), (40, 220, 140, 255), (50, 100, 240, 255)]
        moffs = [0, 64 * 64 * 4, (64 * 64 + 32 * 32) * 4]
        sp = bytearray()
        for m, col in enumerate(mip_cols):
            mw = 64 >> m
            sp.extend(bytes(col) * (mw * mw))
        tex = pb.add_tex2d(64, 64, 3, M2A_FMT_RGBA8_SRGB, bytes(sp), moffs)
        strips = [(-1.00, -0.33, 0.0), (-0.33, 0.33, 1.0), (0.33, 1.00, 2.0)]
        all_v = b"".join(
            _pack_cpu_vtx(pos, (0.5, 0.5, lod, 1.0), flip_y=True)
            for x0, x1, lod in strips
            for pos in _quad_tris([(x0, -1, 0.5, 1), (x1, -1, 0.5, 1), (x1, 1, 0.5, 1), (x0, 1, 0.5, 1)])
        )
        vb = pb.add_buffer(all_v)
        d0 = pack_draw(
            sh_idx["vs_pos_uv"], sh_idx["fs_tex_lod"], 128, 128,
            vbs=[(vb, 64, 0)], attrs=_pos_a_attrs(2), vertex_or_index_count=18,
            fs_binds=[
                pack_bind(M2A_PACK_BIND_TEX_2D, M2A_BINDLESS_SET_STAGE_TEX, M2A_STAGE_TEX_BASE_FS + 0, tex),
                pack_bind(M2A_PACK_BIND_SAMPLER, M2A_BINDLESS_SET_STAGE_SAMP, M2A_STAGE_SAMP_BASE_FS + 0, 0, sampler=pack_sampler(0, 0, 1, 1, 1, 3.0)),
            ],
        )
        pb.add_case(
            pack_render_case(
                "C08", 128, 128, [pack_pass(128, 128, M2A_FMT_RGBA8_SRGB, (0, 0, 0, 1), draws=[d0])],
                render_out_kind=M2A_PACK_ROUT_SRGB_RAW,
            )
        )

    if "C09" in emit_base_ids:
        px = bytearray(128 * 128 * 4)
        for y in range(128):
            for x in range(128):
                off = (y * 128 + x) * 4
                if 20 <= x < 60 and 24 <= y < 64:
                    rgba = (245, 60, 40, 255)
                elif 68 <= x < 108 and 64 <= y < 104:
                    rgba = (40, 230, 170, 255)
                elif (((x // 16) + (y // 16)) & 1) != 0:
                    rgba = (210, 210, 235, 255)
                else:
                    rgba = (30, 35, 55, 255)
                px[off : off + 4] = bytes(rgba)
        tex = pb.add_tex2d(128, 128, 1, M2A_FMT_RGBA8_UNORM, bytes(px))
        b_h = pb.add_buffer(struct.pack("<2f", 1.0 / 128.0, 0.0))
        b_v = pb.add_buffer(struct.pack("<2f", 0.0, 1.0 / 128.0))
        passes = []
        for pi in range(2):
            dr = pack_draw(
                sh_idx["vs_fullscreen_tri"], sh_idx["fs_separable_blur9"], 128, 128,
                vertex_or_index_count=3,
                fs_binds=[
                    pack_bind(M2A_PACK_BIND_TEX_2D, M2A_BINDLESS_SET_STAGE_TEX, M2A_STAGE_TEX_BASE_FS + 0, tex if pi == 0 else 0),
                    pack_bind(M2A_PACK_BIND_SAMPLER, M2A_BINDLESS_SET_STAGE_SAMP, M2A_STAGE_SAMP_BASE_FS + 0, 0, sampler=pack_sampler(1, 1, 0, 1, 1, 0.0)),
                    pack_bind(M2A_PACK_BIND_UBO, M2A_BINDLESS_SET_STAGE_BUF_FS, M2A_STAGE_BUF_UBO_BASE + 0, b_h if pi == 0 else b_v),
                ],
                temp_tex_bind_slot=(M2A_STAGE_TEX_BASE_FS + 0) if pi == 1 else U32_MAX,
                temp_tex_pass_idx=0,
            )
            passes.append(pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0, 0, 0, 1), load_op=2, draws=[dr]))
        pb.add_case(pack_render_case("C09", 128, 128, passes))

    if "C10" in emit_base_ids:
        q0 = [
            ((-0.8125, -0.75, 0.5, 1), (0, 0, 0, 0), (52.0, 48.0, 18.0, 1.2), (0.15, 0.35, 0.75, 0.95)),
            ((0.8125, -0.75, 0.5, 1), (1, 0, 0, 0), (52.0, 48.0, 18.0, 1.2), (0.15, 0.35, 0.75, 0.95)),
            ((0.8125, 0.75, 0.5, 1), (1, 1, 0, 0), (52.0, 48.0, 18.0, 1.2), (0.15, 0.35, 0.75, 0.95)),
            ((-0.8125, 0.75, 0.5, 1), (0, 1, 0, 0), (52.0, 48.0, 18.0, 1.2), (0.15, 0.35, 0.75, 0.95)),
        ]
        q1 = [
            ((-0.5625, -0.3125, 0.5, 1), (0, 0, 0, 0), (36.0, 20.0, 20.0, 1.0), (0.98, 0.45, 0.18, 0.85)),
            ((0.5625, -0.3125, 0.5, 1), (1, 0, 0, 0), (36.0, 20.0, 20.0, 1.0), (0.98, 0.45, 0.18, 0.85)),
            ((0.5625, 0.3125, 0.5, 1), (1, 1, 0, 0), (36.0, 20.0, 20.0, 1.0), (0.98, 0.45, 0.18, 0.85)),
            ((-0.5625, 0.3125, 0.5, 1), (0, 1, 0, 0), (36.0, 20.0, 20.0, 1.0), (0.98, 0.45, 0.18, 0.85)),
        ]
        all_v = b"".join(_pack_cpu_vtx(p, a, b, c, flip_y=True) for p, a, b, c in _quad_tris(q0) + _quad_tris(q1))
        vb = pb.add_buffer(all_v)
        d0 = pack_draw(
            sh_idx["vs_ui_quad"], sh_idx["fs_sdf_rounded_rect"], 128, 128,
            blend_mode=M2A_PACK_BLEND_PREMUL, vbs=[(vb, 64, 0)], attrs=_pos_a_attrs(4),
            vertex_or_index_count=12,
        )
        pb.add_case(pack_render_case("C10", 128, 128, [pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0.85, 0.88, 0.92, 1.0), draws=[d0])]))

    if "C11" in emit_base_ids or "C11_SHADER_RESOLVE" in emit_base_ids:
        verts = b"".join([
            struct.pack("<8f", -0.85, -0.70, 0.5, 1, 1.0, 0.25, 0.15, 1),
            struct.pack("<8f", 0.82, -0.35, 0.5, 1, 0.95, 0.85, 0.15, 1),
            struct.pack("<8f", -0.15, 0.88, 0.5, 1, 0.15, 0.70, 1.0, 1),
            struct.pack("<8f", -0.75, 0.65, 0.5, 1, 0.20, 0.95, 0.45, 1),
            struct.pack("<8f", 0.78, 0.72, 0.5, 1, 0.90, 0.20, 0.85, 1),
            struct.pack("<8f", 0.10, -0.82, 0.5, 1, 0.20, 0.85, 0.95, 1),
        ])
        vb = pb.add_buffer(verts)
        if "C11" in emit_base_ids:
            d0 = pack_draw(
                sh_idx["vs_msaa"], sh_idx["fs_msaa"], 128, 128,
                vbs=[(vb, 32, 0)], attrs=_pos_a_attrs(2), vertex_or_index_count=6,
            )
            p0 = pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0.10, 0.12, 0.16, 1.0), samples=4, msaa_resolve=1, draws=[d0])
            pb.add_case(pack_render_case("C11", 128, 128, [p0]))
        if "C11_SHADER_RESOLVE" in emit_base_ids:
            d0 = pack_draw(
                sh_idx["vs_msaa"], sh_idx["fs_msaa"], 128, 128,
                vbs=[(vb, 32, 0)], attrs=_pos_a_attrs(2), vertex_or_index_count=6,
            )
            p0 = pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0.10, 0.12, 0.16, 1.0), samples=4, msaa_resolve=0, draws=[d0])
            d1 = pack_draw(
                sh_idx["vs_msaa_resolve"], sh_idx["fs_msaa_resolve"], 128, 128,
                vertex_or_index_count=3,
                fs_binds=[pack_bind(M2A_PACK_BIND_TEX_2D_MS, M2A_BINDLESS_SET_STAGE_TEX, M2A_STAGE_TEX_BASE_FS + 0, 0)],
                temp_tex_bind_slot=M2A_STAGE_TEX_BASE_FS + 0, temp_tex_pass_idx=0,
            )
            p1 = pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0, 0, 0, 1), load_op=2, draws=[d1])
            pb.add_case(pack_render_case("C11_SHADER_RESOLVE", 128, 128, [p0, p1]))

    if "C12" in emit_base_ids:
        px0 = bytearray(32 * 32 * 4)
        px1 = bytearray(32 * 32 * 4)
        for y in range(32):
            for x in range(32):
                off = (y * 32 + x) * 4
                px0[off : off + 4] = bytes((x * 8, y * 8, 180, 255))
                chk = (((x // 4) + (y // 4)) & 1) != 0
                px1[off : off + 4] = bytes((240, 120, 40, 255) if chk else (30, 200, 230, 255))
        t0_id = pb.add_tex2d(32, 32, 1, M2A_FMT_RGBA8_UNORM, bytes(px0))
        t1_id = pb.add_tex2d(32, 32, 1, M2A_FMT_RGBA8_UNORM, bytes(px1))
        b_tint = pb.add_buffer(struct.pack("<4f", 1.0, 0.95, 0.90, 1.0))
        quad = b"".join([
            struct.pack("<8f", -1, -1, 0.5, 1, 0, 1, 0, 0),
            struct.pack("<8f", 1, -1, 0.5, 1, 1, 1, 0, 0),
            struct.pack("<8f", 1, 1, 0.5, 1, 1, 0, 0, 0),
            struct.pack("<8f", -1, -1, 0.5, 1, 0, 1, 0, 0),
            struct.pack("<8f", 1, 1, 0.5, 1, 1, 0, 0, 0),
            struct.pack("<8f", -1, 1, 0.5, 1, 0, 0, 0, 0),
        ])
        vb = pb.add_buffer(quad)
        d0 = pack_draw(
            sh_idx["vs_c12"], sh_idx["fs_c12_bindless"], 128, 128,
            vbs=[(vb, 32, 0)], attrs=_pos_a_attrs(2), vertex_or_index_count=6,
            fs_binds=[
                pack_bind(M2A_PACK_BIND_TEX_2D, M2A_BINDLESS_SET_STAGE_TEX, M2A_STAGE_TEX_BASE_FS + 0, t0_id),
                pack_bind(M2A_PACK_BIND_TEX_2D, M2A_BINDLESS_SET_STAGE_TEX, M2A_STAGE_TEX_BASE_FS + 1, t1_id),
                pack_bind(M2A_PACK_BIND_SAMPLER, M2A_BINDLESS_SET_STAGE_SAMP, M2A_STAGE_SAMP_BASE_FS + 0, 0, sampler=pack_sampler(1, 1, 0, 0, 0, 0.0)),
                pack_bind(M2A_PACK_BIND_UBO, M2A_BINDLESS_SET_STAGE_BUF_FS, M2A_STAGE_BUF_UBO_BASE + 0, b_tint),
            ],
        )
        d1 = pack_draw(
            sh_idx["vs_c12"], sh_idx["fs_c12_fbfetch"], 128, 128,
            vbs=[(vb, 32, 0)], attrs=_pos_a_attrs(2), vertex_or_index_count=6,
        )
        p0 = pack_pass(128, 128, M2A_FMT_RGBA8_UNORM, (0, 0, 0, 1), mode_pref=2, uses_fb_fetch=1, draws=[d0, d1])
        pb.add_case(pack_render_case("C12", 128, 128, [p0]))

    # --- fc10_super variants ---
    if fc10_indices:
        n_elems = 256
        inp = bytearray()
        for i in range(n_elems):
            u_val = (0x24681357 ^ ((i * 0x9E3779B1) & U32_MAX)) & U32_MAX
            f_val = float((i % 64) - 32) * 0.375
            inp.extend(struct.pack("<If", u_val, f_val))
        b_src = pb.add_buffer(bytes(inp))
        b_dst = pb.add_buffer(b"\xEE" * len(inp))
        cs_binds = [
            pack_bind(M2A_PACK_BIND_IBO_RO, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_IBO_BASE + 0, b_src, 4, 0),
            pack_bind(M2A_PACK_BIND_IBO_RW, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_IBO_BASE + 1, b_dst, 4, 1),
        ]
        for c in fc10_indices:
            if emit_compute_fc10:
                cid = f"fc10_compute_{c:02d}"
                pb.add_case(
                    pack_compute_case(
                        cid, M2A_PACK_OUT_U32_F32, n_elems, 1, len(inp),
                        sh_idx[cid], (64, 1, 1), (n_elems // 64, 1, 1), cs_binds,
                    )
                )
            if emit_frag_fc10:
                cid = f"fc10_frag_{c:02d}"
                d0 = pack_draw(sh_idx["vs_fc10_quad"], sh_idx[cid], 64, 64, vertex_or_index_count=3)
                p0 = pack_pass(64, 64, M2A_FMT_RGBA8_UNORM, (0, 0, 0, 1), draws=[d0])
                pb.add_case(pack_render_case(cid, 64, 64, [p0]))

    total_bytes = pb.write(out_pack)
    dt_ms = (time.monotonic() - t0) * 1000.0
    print(
        f"WROTE_SHADERS_PACK {out_pack} shaders={len(pb.shaders)} textures={len(pb.textures)} "
        f"buffers={len(pb.buffers)} cases={len(pb.cases)} bytes={total_bytes}"
    )
    print(f"PART1_COMPILE_MS={dt_ms:.2f} cases={len(pb.cases)} shaders={len(pb.shaders)}")
    return {
        "pack_path": out_pack,
        "shaders": len(pb.shaders),
        "textures": len(pb.textures),
        "buffers": len(pb.buffers),
        "cases": len(pb.cases),
        "bytes": total_bytes,
        "elapsed_ms": round(dt_ms, 2),
    }


# ---------------------------------------------------------------------------
# Part 2 Reflection, Passthru VS Generator & Pack/Mspec Builder
# ---------------------------------------------------------------------------


def p2_skip_reason(fn_info: Dict[str, Any]) -> Optional[str]:
    stage = fn_info.get("stage", "unknown")
    if stage not in ("compute", "fragment"):
        return "vertex" if stage == "vertex" else stage
    if not fn_info.get("air_ok"):
        err = fn_info.get("air_error") or ""
        return "tile" if "imageblock" in err else "other"
    if fn_info.get("has_global"):
        return "raw_pointer"
    resources = fn_info.get("resources", [])
    for ar in resources:
        kind = ar.get("kind")
        tname = ar.get("type_name") or ""
        if kind == "texture" and any(k in tname for k in ("uint", "<int", "3d", "cube", "array")):
            return "special_tex"
        if kind == "image" and stage == "fragment":
            return "fs_rw_image"
        if ar.get("argbuf_set", U32_MAX) != U32_MAX:
            return "argbuf"
    if stage == "fragment":
        if fn_info.get("has_uint_rt"):
            return "special_tex"
        n_rt = fn_info.get("num_render_targets", 0)
        if n_rt == 0 or n_rt > 2:
            return "mrt_or_no_rt"
        if fn_info.get("fbfetch_targets", 0) > 1:
            return "fbfetch_mrt"
        if not fn_info.get("has_rt0") and not fn_info.get("has_rt1"):
            return "mrt_or_no_rt"
    if len(resources) > M2A_PACK_MAX_FS_BINDS:
        return "too_many_binds"
    return None


def _var_sig_key(fn_info: Dict[str, Any]) -> Tuple[Tuple[str, int, bool, bool, bool], ...]:
    return tuple(
        (
            str(v["name"]),
            int(v["comps"]),
            bool(v["is_half"]),
            bool(v["is_nopersp"]),
            bool(v["is_flat"]),
        )
        for v in fn_info.get("varyings", [])
    )


def collect_part2_sigs(inspections: Sequence[Dict[str, Any]]) -> List[Tuple[Tuple[str, int, bool, bool, bool], ...]]:
    sigs: List[Tuple[Tuple[str, int, bool, bool, bool], ...]] = []
    seen = set()
    for insp in inspections:
        for fn in insp.get("functions", []):
            if fn.get("stage") != "fragment" or p2_skip_reason(fn) is not None:
                continue
            sig = _var_sig_key(fn)
            if sig not in seen:
                seen.add(sig)
                sigs.append(sig)
    return sigs


def emit_part2_vs_source(sigs: Sequence[Tuple[Tuple[str, int, bool, bool, bool], ...]]) -> str:
    lines = [
        "#include <metal_stdlib>",
        "using namespace metal;",
        "",
        "static inline float4 p2_tri_pos(uint vid) {",
        "    float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);",
        "    return float4(p, 0.0f, 1.0f);",
        "}",
        "static inline float2 p2_tri_uv(uint vid) {",
        "    float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);",
        "    return float2((p.x + 1.0f) * 0.5f, 1.0f - (p.y + 1.0f) * 0.5f);",
        "}",
        "",
    ]
    scalar_exprs = {
        "mask_size": "32.0f",
        "mask_offset": "0.0f",
        "mask_position": "uv.x * 16.0f",
        "bpr": "64.0f",
        "x_max": "63.0f",
        "y_max": "63.0f",
        "offset": "0.0f",
    }
    for s_idx, sig in enumerate(sigs):
        lines.append(f"struct P2Out_{s_idx:02d} {{")
        lines.append("    float4 pos [[position]];")
        for name, comps, is_half, is_nopersp, is_flat in sig:
            base = "half" if is_half else "float"
            tname = base if comps <= 1 else f"{base}{comps}"
            attr = " [[flat]]" if is_flat else (" [[center_no_perspective]]" if is_nopersp else "")
            lines.append(f"    {tname} {name}{attr};")
        lines.append("};")
        lines.append("")
        lines.append(f"vertex P2Out_{s_idx:02d} vs_p2_{s_idx:02d}(uint vid [[vertex_id]]) {{")
        if sig:
            lines.append("    float2 uv = p2_tri_uv(vid);")
        lines.append(f"    P2Out_{s_idx:02d} o;")
        lines.append("    o.pos = p2_tri_pos(vid);")
        for name, comps, is_half, _is_nopersp, _is_flat in sig:
            cast = "half" if is_half else "float"
            if comps == 4:
                lines.append(f"    o.{name} = {cast}4(0.25f + 0.5f * uv.x, 0.25f + 0.5f * uv.y, 0.60f, 0.90f);")
            elif comps == 3:
                lines.append(f"    o.{name} = {cast}3(uv.x, uv.y, 0.5f);")
            elif comps == 2:
                lines.append(f"    o.{name} = {cast}2(uv.x, uv.y);")
            else:
                expr = scalar_exprs.get(name, "0.5f")
                lines.append(f"    o.{name} = {cast}({expr});")
        lines.append("    return o;")
        lines.append("}")
        lines.append("")
    return "\n".join(lines)


def emit_part2_vs(compile_cli: str, qc_path: str, rb_path: str, out_metal_path: str) -> int:
    qc_insp = inspect_metallib(compile_cli, qc_path)
    rb_insp = inspect_metallib(compile_cli, rb_path)
    sigs = collect_part2_sigs([qc_insp, rb_insp])
    src = emit_part2_vs_source(sigs)
    parent = os.path.dirname(os.path.abspath(out_metal_path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(out_metal_path, "w", encoding="utf-8") as fp:
        fp.write(src)
    print(f"EMITTED_PART2_VS {out_metal_path} sigs={len(sigs)}")
    return len(sigs)


def _air_sampler_to_pack(smp: Dict[str, Any]) -> bytes:
    mag = 1 if smp.get("mag", 0) == 1 else 0
    minf = 1 if smp.get("min", 0) == 1 else 0
    mip = int(smp.get("mip", 0))
    addr_lut = {0: 3, 1: 1, 2: 0, 3: 2, 4: 3}  # AIR_SAMPLER_* -> wrap
    ws = addr_lut.get(int(smp.get("addr_s", 1)), 1)
    wt = addr_lut.get(int(smp.get("addr_t", 1)), 1)
    pc = 1 if smp.get("pixel_coord") else 0
    return pack_sampler(mag, minf, mip, ws, wt, 16.0, pc)


def build_part2_pack(
    compile_cli: str,
    qc_path: str,
    rb_path: str,
    pvs_path: str,
    out_shaders_pack: str,
    out_mspec_pack: str,
) -> Dict[str, Any]:
    """Build Part 2 shaders.pack (M2AP) and mspec.pack (M2AS) from QC/RB + passthru VS."""
    t0 = time.monotonic()
    qc_insp = inspect_metallib(compile_cli, qc_path)
    rb_insp = inspect_metallib(compile_cli, rb_path)
    sigs = collect_part2_sigs([qc_insp, rb_insp])
    sig_to_vs_idx = {sig: i for i, sig in enumerate(sigs)}

    manifest: List[Dict[str, Any]] = []
    for s_idx in range(len(sigs)):
        manifest.append(
            {
                "label": f"vs_p2_{s_idx:02d}",
                "metallib": pvs_path,
                "fn": f"vs_p2_{s_idx:02d}",
                "fcs": [],
            }
        )

    counts = {
        "total": 0, "tile": 0, "visible": 0, "vertex": 0,
        "other": 0, "ptr": 0, "tex": 0, "mrt": 0, "run_funcs": 0, "cases": 0,
    }
    pending_cases: List[Dict[str, Any]] = []

    libs = [
        ("qc", "QuartzCore.metallib", qc_path, qc_insp),
        ("rb", "RenderBox.metallib", rb_path, rb_insp),
    ]
    for tag, lib_file, lib_path, insp in libs:
        for fi, fn in enumerate(insp.get("functions", [])):
            counts["total"] += 1
            stage = fn.get("stage", "unknown")
            if stage == "visible":
                counts["visible"] += 1
                continue
            if stage == "vertex":
                counts["vertex"] += 1
                continue
            skip = p2_skip_reason(fn)
            if skip is not None:
                if skip == "tile":
                    counts["tile"] += 1
                elif skip == "raw_pointer":
                    counts["ptr"] += 1
                elif skip in ("special_tex", "fs_rw_image"):
                    counts["tex"] += 1
                elif skip in ("mrt_or_no_rt", "fbfetch_mrt"):
                    counts["mrt"] += 1
                else:
                    counts["other"] += 1
                continue

            vs_idx = -1
            if stage == "fragment":
                vs_idx = sig_to_vs_idx.get(_var_sig_key(fn), -1)
                if vs_idx < 0:
                    counts["other"] += 1
                    continue

            fcs_decl = fn.get("fcs", [])
            nvar = 2 if (0 < len(fcs_decl) <= 4) else 1
            counts["run_funcs"] += 1

            for vi in range(nvar):
                mfcs: List[Tuple[int, int, int, int, int]] = []
                cfcs: List[Dict[str, Any]] = []
                for fdecl in fcs_decl:
                    idx = int(fdecl["index"])
                    mtype = int(fdecl.get("mfc_type", M2A_MFC_UINT)) or M2A_MFC_BOOL
                    if mtype == M2A_MFC_FLOAT:
                        bits = _f32_bits(0.5 if vi == 0 else 1.0)
                    elif mtype == M2A_MFC_HALF:
                        bits = 0x3800 if vi == 0 else 0x3C00
                    else:
                        bits = vi & 1
                    cfcs.append({"index": idx, "bits_lo": bits, "supplied": True})
                    if len(mfcs) < M2A_PACK_MAX_FCS:
                        mfcs.append((idx, mtype, bits, 0, 1))

                cid = (
                    f"p2_{tag}_{fi:03d}_fc{vi}_{fn['name']}"
                    if nvar > 1
                    else f"p2_{tag}_{fi:03d}_{fn['name']}"
                )[:63]
                m_idx = len(manifest)
                manifest.append(
                    {
                        "label": cid,
                        "metallib": lib_path,
                        "fn": fn["name"],
                        "fcs": cfcs,
                        "optional": True,
                    }
                )
                pending_cases.append(
                    {
                        "case_id": cid,
                        "lib_file": lib_file,
                        "fn_name": fn["name"],
                        "vs_idx": vs_idx,
                        "mfcs": mfcs,
                        "m_idx": m_idx,
                    }
                )

    compiled, meta = compile_manifest(compile_cli, manifest)

    pb = PackBuilder()
    mb = MspecBuilder()

    # Shared deterministic textures & buffers (added before shader code so mspec payload is compact)
    grad_px = bytearray(64 * 64 * 4)
    for y in range(64):
        for x in range(64):
            off = (y * 64 + x) * 4
            chk = (((x // 8) + (y // 8)) & 1) != 0
            grad_px[off : off + 4] = bytes((24 + x * 3, 24 + y * 3, 200 if chk else 70, 255))
    tex_grad = pb.add_tex2d(64, 64, 1, M2A_FMT_RGBA8_UNORM, bytes(grad_px))
    buf_zero = pb.add_buffer(b"\x00" * 65536)
    norm_vals = [0x3E803400, 0x3F003800, 0x3EC03600, 0x3F403A00]
    buf_norm = pb.add_buffer(struct.pack("<1024I", *(norm_vals[i & 3] for i in range(1024))))
    buf_lut = pb.add_buffer(struct.pack("<32768f", *(float(i & 1023) / 1023.0 for i in range(32768))))
    res_payload_end = len(pb.payload)

    vs_sh_idxs: List[int] = []
    for s_idx in range(len(sigs)):
        s_bytes, c_blob = compiled[s_idx]
        vs_sh_idxs.append(pb.add_shader_raw(s_bytes, c_blob))

    for pc in pending_cases:
        mi = pc["m_idx"]
        minfo = meta[mi]
        if not minfo.get("ok") or not minfo.get("compiled"):
            continue

        s_bytes, c_blob = compiled[mi]
        sh_idx = pb.add_shader_raw(s_bytes, c_blob)
        safe_norm = (not minfo.get("has_loop")) and (minfo.get("num_ssbos", 0) == 0)
        def_buf = buf_norm if safe_norm else buf_zero
        stage = minfo["stage"]
        resources = minfo.get("resources", [])

        if stage == "compute":
            is_decimate = pc["fn_name"] == "dynamic_system_ootf_decimate"
            is_420f = pc["fn_name"] == "rgb_to_420f"
            ow, oh = (8, 8) if is_decimate else (64, 64)
            wg0, wg1 = (1, 1) if is_decimate else ((4, 4) if is_420f else (8, 8))
            has_out_img = any(r.get("kind") == "image" for r in resources)
            out_fmt = M2A_PACK_OUT_RGBA8 if has_out_img else M2A_PACK_OUT_RAW_BYTES
            out_bytes = (ow * oh * 4) if has_out_img else 256

            cs_binds: List[bytes] = []
            mc_binds: List[bytes] = []
            marked_out = False
            for ar in resources:
                kind = ar.get("kind")
                if kind == "threadgroup_buffer":
                    continue
                slot = int(ar["index"])
                b_id = buf_lut if int(ar.get("size", 0)) == 131072 else def_buf
                if kind == "constant_buffer":
                    b = pack_bind(M2A_PACK_BIND_UBO, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_UBO_BASE + slot, b_id)
                    mb_b = pack_bind(M2A_PACK_BIND_UBO, 0, slot, b_id)
                elif kind == "device_buffer":
                    ir_w = bool(ar.get("ir_write"))
                    is_out = (ar.get("name") == "destination") or (ir_w and not marked_out)
                    is_out_flag = 1 if (not has_out_img and is_out and not marked_out) else 0
                    if is_out_flag:
                        marked_out = True
                    eb = int(ar.get("elem_bytes", 4))
                    b = pack_bind(M2A_PACK_BIND_IBO_RW if ir_w else M2A_PACK_BIND_IBO_RO, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_IBO_BASE + slot, b_id, eb, is_out_flag)
                    mb_b = pack_bind(M2A_PACK_BIND_IBO_RW if ir_w else M2A_PACK_BIND_IBO_RO, 0, slot, b_id, eb, is_out_flag)
                elif kind == "texture":
                    b = pack_bind(M2A_PACK_BIND_TEX_2D, M2A_BINDLESS_SET_STAGE_TEX, slot, tex_grad)
                    mb_b = b
                elif kind == "image":
                    is_out_flag = 1 if not marked_out else 0
                    if is_out_flag:
                        marked_out = True
                    b = pack_bind(M2A_PACK_BIND_IMAGE_RW, M2A_BINDLESS_SET_STAGE_BUF, M2A_STAGE_BUF_IMG_BASE + slot, U32_MAX if is_decimate else tex_grad, 0, is_out_flag)
                    mb_b = pack_bind(M2A_PACK_BIND_IMAGE_RW, 0, slot, U32_MAX if is_decimate else tex_grad, 0, is_out_flag)
                elif kind == "sampler":
                    smp = _air_sampler_to_pack(ar["sampler"]) if ar.get("inline_sampler") else pack_sampler(1, 1, 1, 1, 0, 0.0)
                    b = pack_bind(M2A_PACK_BIND_SAMPLER, M2A_BINDLESS_SET_STAGE_SAMP, slot, 0, sampler=smp)
                    mb_b = b
                else:
                    continue
                if len(cs_binds) < M2A_PACK_MAX_CS_BINDS:
                    cs_binds.append(b)
                if not (kind == "sampler" and ar.get("inline_sampler")) and len(mc_binds) < M2A_PACK_MAX_FS_BINDS:
                    mc_binds.append(mb_b)

            pb.add_case(
                pack_compute_case(
                    pc["case_id"], out_fmt, ow, oh, out_bytes, sh_idx, (8, 8, 1), (wg0, wg1, 1), cs_binds
                )
            )
            mb.add_case(
                pc["case_id"], pc["lib_file"], pc["fn_name"], M2A_PACK_CASE_COMPUTE,
                out_fmt, ow, oh, out_bytes, workgroups=(wg0, wg1, 1), local_size=(8, 8, 1),
                fcs=pc["mfcs"], binds=mc_binds,
                clear_color=(2048.0 if minfo.get("has_threadgroup_arg") else 0.0, 0.0, 0.0, 0.0),
            )
        else:
            vrt0 = bool(minfo.get("has_rt0"))
            vrt1 = bool(minfo.get("has_rt1"))
            rt_cnt = 2 if int(minfo.get("num_render_targets", 1)) >= 2 else 1
            read_rt = 1 if (not vrt0 and vrt1) else 0
            if read_rt == 1 and rt_cnt < 2:
                rt_cnt = 2
            rt0_invalid = (not vrt0 and vrt1)
            rt1_rg8 = (vrt1 and int(minfo.get("rt1_comps", 4)) == 2)
            fbf = int(minfo.get("fbfetch_targets", 0))

            fs_binds: List[bytes] = []
            mc_binds = []
            for ar in resources:
                kind = ar.get("kind")
                slot = int(ar["index"])
                b_id = buf_lut if int(ar.get("size", 0)) == 131072 else def_buf
                if kind == "constant_buffer":
                    b = pack_bind(M2A_PACK_BIND_UBO, M2A_BINDLESS_SET_STAGE_BUF_FS, M2A_STAGE_BUF_UBO_BASE + slot, b_id)
                    mb_b = pack_bind(M2A_PACK_BIND_UBO, 0, slot, b_id)
                elif kind == "device_buffer":
                    eb = int(ar.get("elem_bytes", 4))
                    b = pack_bind(M2A_PACK_BIND_IBO_RO, M2A_BINDLESS_SET_STAGE_BUF_FS, M2A_STAGE_BUF_IBO_BASE + slot, b_id, eb)
                    mb_b = pack_bind(M2A_PACK_BIND_IBO_RO, 0, slot, b_id, eb)
                elif kind == "texture":
                    b = pack_bind(M2A_PACK_BIND_TEX_2D, M2A_BINDLESS_SET_STAGE_TEX, M2A_STAGE_TEX_BASE_FS + slot, tex_grad)
                    mb_b = pack_bind(M2A_PACK_BIND_TEX_2D, 0, slot, tex_grad)
                elif kind == "sampler":
                    smp = _air_sampler_to_pack(ar["sampler"]) if ar.get("inline_sampler") else pack_sampler(1, 1, 1, 1, 0, 0.0)
                    b = pack_bind(M2A_PACK_BIND_SAMPLER, M2A_BINDLESS_SET_STAGE_SAMP, M2A_STAGE_SAMP_BASE_FS + slot, 0, sampler=smp)
                    mb_b = pack_bind(M2A_PACK_BIND_SAMPLER, 0, slot, 0, sampler=smp)
                else:
                    continue
                if len(fs_binds) < M2A_PACK_MAX_FS_BINDS:
                    fs_binds.append(b)
                if not (kind == "sampler" and ar.get("inline_sampler")) and len(mc_binds) < M2A_PACK_MAX_FS_BINDS:
                    mc_binds.append(mb_b)

            vs_idx = pc["vs_idx"]
            clr = (0.1, 0.15, 0.2, 1.0)
            dr = pack_draw(
                vs_sh_idxs[vs_idx], sh_idx, 64, 64, vertex_or_index_count=3, fs_binds=fs_binds,
            )
            p0 = pack_pass(
                64, 64, M2A_FMT_RGBA8_UNORM, clr, color_count=rt_cnt,
                color_fmt1=M2A_FMT_RG8_UNORM if rt1_rg8 else M2A_FMT_RGBA8_UNORM,
                mode_pref=2 if fbf else 0, uses_fb_fetch=1 if fbf else 0,
                clear1=clr, draws=[dr],
            )
            pb.add_case(
                pack_render_case(
                    pc["case_id"], 64, 64, [p0],
                    render_out_kind=M2A_PACK_ROUT_RT1 if read_rt == 1 else M2A_PACK_ROUT_RT0,
                )
            )
            uses_fbf_word = (
                (1 if fbf else 0)
                | (rt_cnt << 4)
                | (read_rt << 6)
                | (0x100 if rt0_invalid else 0)
                | (0x200 if rt1_rg8 else 0)
            )
            mb.add_case(
                pc["case_id"], pc["lib_file"], pc["fn_name"], M2A_PACK_CASE_RENDER,
                M2A_PACK_OUT_RGBA8, 64, 64, 64 * 64 * 4,
                vs_metallib_name="passthru_vs.metallib", vs_fn_name=f"vs_p2_{vs_idx:02d}",
                fcs=pc["mfcs"], binds=mc_binds, vertex_count=3,
                uses_fb_fetch=uses_fbf_word, clear_color=clr,
            )

        counts["cases"] += 1

    pb.write(out_shaders_pack)
    mspec_bytes = mb.write(pb, out_mspec_pack, payload_limit=res_payload_end)
    dt_ms = (time.monotonic() - t0) * 1000.0
    print(
        f"PART2_BUILD total={counts['total']} run_funcs={counts['run_funcs']} cases={counts['cases']} "
        f"skip_tile={counts['tile']} skip_visible={counts['visible']} skip_vertex={counts['vertex']} "
        f"skip_ptr={counts['ptr']} skip_tex_img={counts['tex']} skip_mrt_fbf={counts['mrt']} "
        f"skip_other={counts['other']} elapsed_ms={dt_ms:.2f}"
    )
    return {"counts": counts, "mspec_bytes": mspec_bytes, "elapsed_ms": round(dt_ms, 2)}


# ---------------------------------------------------------------------------
# Binary Pack Dumper (M2AP / M2AO / M2AS)
# ---------------------------------------------------------------------------


def dump_pack_summary(path: str) -> Dict[str, Any]:
    """Read header & entry summary of an M2AP, M2AO, or M2AS binary pack."""
    with open(path, "rb") as fp:
        raw = fp.read()
    if len(raw) < 16:
        raise ValueError(f"{path}: file too small ({len(raw)} bytes)")
    magic, ver = struct.unpack_from("<II", raw, 0)
    if magic == M2A_PACK_MAGIC:
        _, _, nsh, ntx, nbf, ncs, o_sh, o_tx, o_bf, o_cs, o_pl, tot = PACK_HDR_STRUCT.unpack_from(raw, 0)
        cases = []
        for i in range(ncs):
            off = o_cs + i * PACK_CASE_STRUCT.size
            cid = raw[off : off + 64].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
            kind, ofmt, ow, oh, ob = struct.unpack_from("<5I", raw, off + 64)
            cases.append({"id": cid, "kind": kind, "out_format": ofmt, "width": ow, "height": oh, "bytes": ob})
        return {"kind": "M2AP", "version": ver, "num_shaders": nsh, "num_textures": ntx, "num_buffers": nbf, "num_cases": ncs, "total_bytes": tot, "cases": cases}
    if magic == M2A_MSPEC_MAGIC:
        _, _, ntx, nbf, ncs, _, o_tx, o_bf, o_cs, o_pl, tot = MSPEC_HDR_STRUCT.unpack_from(raw, 0)
        return {"kind": "M2AS", "version": ver, "num_textures": ntx, "num_buffers": nbf, "num_cases": ncs, "total_bytes": tot}
    if magic == M2A_OUT_MAGIC:
        hdr_s = struct.Struct("<IIIIQQQ")
        _, _, nent, _, o_ent, o_pl, tot = hdr_s.unpack_from(raw, 0)
        return {"kind": "M2AO", "version": ver, "num_entries": nent, "total_bytes": tot}
    raise ValueError(f"{path}: unknown pack magic 0x{magic:08x}")


def main(argv: Optional[Sequence[str]] = None) -> int:
    p = argparse.ArgumentParser(description="Pure-Python M2AP/M2AS pack builder")
    sub = p.add_subparsers(dest="cmd", required=True)

    p1 = sub.add_parser("part1", help="Build Part 1 shaders.pack")
    p1.add_argument("--build-dir", required=True)
    p1.add_argument("--metallib-dir", required=True)
    p1.add_argument("--out", required=True)
    p1.add_argument("--fc10-count", type=int, default=256)
    p1.add_argument("--case-id", default=None)
    p1.add_argument("--func", default=None)

    p_vs = sub.add_parser("emit-part2-vs", help="Emit passthru_vs.metal from QC/RB inspection")
    p_vs.add_argument("--build-dir", required=True)
    p_vs.add_argument("--qc", required=True)
    p_vs.add_argument("--rb", required=True)
    p_vs.add_argument("--out", required=True)

    p2 = sub.add_parser("part2", help="Build Part 2 shaders.pack + mspec.pack")
    p2.add_argument("--build-dir", required=True)
    p2.add_argument("--qc", required=True)
    p2.add_argument("--rb", required=True)
    p2.add_argument("--pvs", required=True)
    p2.add_argument("--out-shaders", required=True)
    p2.add_argument("--out-mspec", required=True)

    pd = sub.add_parser("dump", help="Inspect M2AP/M2AS/M2AO pack header & entries")
    pd.add_argument("pack")

    args = p.parse_args(argv)
    if args.cmd == "dump":
        print(json.dumps(dump_pack_summary(args.pack), indent=2))
        return 0
    cli = find_compile_cli(args.build_dir)
    if args.cmd == "part1":
        build_part1_pack(
            cli, args.metallib_dir, args.out,
            fc10_count=args.fc10_count, case_id_filter=args.case_id, func_override=args.func,
        )
        return 0
    if args.cmd == "emit-part2-vs":
        emit_part2_vs(cli, args.qc, args.rb, args.out)
        return 0
    if args.cmd == "part2":
        build_part2_pack(cli, args.qc, args.rb, args.pvs, args.out_shaders, args.out_mspec)
        return 0
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
