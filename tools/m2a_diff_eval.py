#!/usr/bin/env python3
"""Parameterized 4-stop differential evaluation orchestrator & binary .pack comparator.

Orchestrates the 4-stop differential evaluation pipeline:
  1. sweep   - Offline AIR -> NIR -> ir3 function-constant sweep (m2a_air_sweep)
  2. pack    - Build test shader/mspec packs (m2a_pack_builder.py + m2a_compile_cli)
  3. mac     - Execute Apple Silicon Metal golden reference (remote or local Mac)
  4. android - Execute Adreno KGSL runner on Android via adb
  5. compare - Fast 2-stage binary .pack comparator (mac_golden.pack vs android_out.pack)

Binary layout strictly matches tests/tier2_render/diff_pack/m2a_diff_pack_fmt.h.
Pure Python 3 standard library only.
"""

from __future__ import annotations

import argparse
import concurrent.futures
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
import json
import math
import mmap
import os
import random
import shlex
import subprocess
import sys
import struct
import time
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple


# ---------------------------------------------------------------------------
# Binary .pack schema constants (tests/tier2_render/diff_pack/m2a_diff_pack_fmt.h)
# ---------------------------------------------------------------------------

M2A_PACK_MAGIC = 0x4D324150   # "M2AP"
M2A_PACK_VERSION = 1
M2A_OUT_MAGIC = 0x4D32414F    # "M2AO"
M2A_OUT_VERSION = 1
M2A_MSPEC_MAGIC = 0x4D324153  # "M2AS"
M2A_MSPEC_VERSION = 1

M2A_PACK_OUT_RGBA8 = 1
M2A_PACK_OUT_U32_F32 = 2
M2A_PACK_OUT_RAW_BYTES = 3

OUT_FORMAT_NAMES = {
    M2A_PACK_OUT_RGBA8: "RGBA8",
    M2A_PACK_OUT_U32_F32: "U32_F32",
    M2A_PACK_OUT_RAW_BYTES: "RAW_BYTES",
}

# struct m2a_out_hdr (40 bytes):
#   uint32 magic, version, num_entries, pad0
#   uint64 entries_offset, payload_offset, total_bytes
OUT_HDR_STRUCT = struct.Struct("<IIIIQQQ")

# struct m2a_out_entry (104 bytes):
#   char id[64]
#   uint32 out_format, width, height, bytes, status, pad0
#   uint64 gpu_time_ns, payload_off
OUT_ENTRY_STRUCT = struct.Struct("<64sIIIIIIQQ")

# struct m2a_pack_hdr (72 bytes)
PACK_HDR_STRUCT = struct.Struct("<6I6Q")

# struct m2a_mspec_hdr (64 bytes)
MSPEC_HDR_STRUCT = struct.Struct("<6I5Q")

_RGBA_CHANNELS = ("R", "G", "B", "A")
_F32_NAN_EXP = 0x7F800000
_F32_FRAC_MASK = 0x007FFFFF
_F32_SIGN_MASK = 0x80000000
_U32_MAX = 0xFFFFFFFF


@dataclass(frozen=True)
class OutEntry:
    """Single output entry inside an M2AO binary pack."""

    entry_id: str
    out_format: int
    width: int
    height: int
    byte_len: int
    status: int
    gpu_time_ns: int
    payload_off: int


@dataclass
class CaseDiffResult:
    """Comparison outcome for a single test case."""

    case_id: str
    status: str  # EXACT | PASS | FAIL | SKIP
    passed: bool
    exact: bool
    out_format: str
    width: int
    height: int
    byte_len: int
    mac_status: int
    android_status: int
    mac_gpu_time_ns: int
    android_gpu_time_ns: int
    max_abs_u8: int = 0
    psnr_db: float = 99.0
    ssim: float = 1.0
    int_max_abs_diff: int = 0
    float_max_ulp: int = 0
    float_max_abs_diff: float = 0.0
    mismatch_count: int = 0
    first_mismatch: Optional[Dict[str, Any]] = None
    worst_mismatch: Optional[Dict[str, Any]] = None
    replay_cmd: Optional[str] = None
    detail: str = ""


class PackFormatError(ValueError):
    """Raised when an M2AO/M2AP/M2AS binary pack fails header or bounds checks."""


class OutPackReader:
    """Zero-copy memory-mapped reader for M2AO output pack files."""

    def __init__(self, path: str) -> None:
        self.path = path
        self._fp = None
        self._mm: Optional[mmap.mmap] = None
        self._mv: Optional[memoryview] = None
        self.file_size = 0
        self.version = 0
        self.num_entries = 0
        self.entries_offset = 0
        self.payload_offset = 0
        self.total_bytes = 0
        self.entries: List[OutEntry] = []
        self.by_id: Dict[str, int] = {}

    def __enter__(self) -> "OutPackReader":
        self.open()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def open(self) -> None:
        self._fp = open(self.path, "rb")
        self.file_size = os.fstat(self._fp.fileno()).st_size
        if self.file_size < OUT_HDR_STRUCT.size:
            self.close()
            raise PackFormatError(
                f"{self.path}: file too small ({self.file_size} < {OUT_HDR_STRUCT.size})"
            )
        self._mm = mmap.mmap(self._fp.fileno(), 0, access=mmap.ACCESS_READ)
        self._mv = memoryview(self._mm)

        magic, version, num_entries, _pad0, entries_off, payload_off, total_bytes = (
            OUT_HDR_STRUCT.unpack_from(self._mv, 0)
        )
        if magic != M2A_OUT_MAGIC:
            self.close()
            raise PackFormatError(
                f"{self.path}: bad magic 0x{magic:08x} (expected 0x{M2A_OUT_MAGIC:08x})"
            )
        if version != M2A_OUT_VERSION:
            self.close()
            raise PackFormatError(
                f"{self.path}: unsupported version {version} (expected {M2A_OUT_VERSION})"
            )
        if total_bytes > self.file_size:
            self.close()
            raise PackFormatError(
                f"{self.path}: truncated pack total_bytes={total_bytes} > size={self.file_size}"
            )
        entries_bytes = num_entries * OUT_ENTRY_STRUCT.size
        if entries_off + entries_bytes > total_bytes or payload_off > total_bytes:
            self.close()
            raise PackFormatError(f"{self.path}: header offsets out of bounds")

        self.version = version
        self.num_entries = num_entries
        self.entries_offset = entries_off
        self.payload_offset = payload_off
        self.total_bytes = total_bytes

        payload_cap = total_bytes - payload_off
        entries: List[OutEntry] = []
        by_id: Dict[str, int] = {}

        with self._mv[entries_off : entries_off + entries_bytes] as entries_slice:
            for idx, tup in enumerate(OUT_ENTRY_STRUCT.iter_unpack(entries_slice)):
                raw_id, out_fmt, width, height, byte_len, status, _ep0, gpu_ns, p_off = tup
                if p_off + byte_len > payload_cap:
                    entries_slice.release()
                    self.close()
                    raise PackFormatError(
                        f"{self.path}: entry[{idx}] payload out of bounds ({p_off}+{byte_len} > {payload_cap})"
                    )
                entry_id = raw_id.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
                entries.append(
                    OutEntry(
                        entry_id=entry_id,
                        out_format=out_fmt,
                        width=width,
                        height=height,
                        byte_len=byte_len,
                        status=status,
                        gpu_time_ns=gpu_ns,
                        payload_off=p_off,
                    )
                )
                if entry_id not in by_id:
                    by_id[entry_id] = idx

        self.entries = entries
        self.by_id = by_id

    def close(self) -> None:
        if self._mv is not None:
            self._mv.release()
            self._mv = None
        if self._mm is not None:
            self._mm.close()
            self._mm = None
        if self._fp is not None:
            self._fp.close()
            self._fp = None

    def payload_view(self, entry: OutEntry) -> memoryview:
        """Return a zero-copy memoryview slice for an entry's payload."""
        if self._mv is None:
            raise RuntimeError("OutPackReader is not open")
        start = self.payload_offset + entry.payload_off
        return self._mv[start : start + entry.byte_len]


def write_out_pack(
    path: str,
    records: Sequence[Tuple[str, int, int, int, bytes, int, int]],
) -> int:
    """Write an M2AO output pack file.

    Each record tuple is:
      (entry_id, out_format, width, height, payload_bytes, status, gpu_time_ns)
    Returns total bytes written.
    """
    num_entries = len(records)
    entries_offset = OUT_HDR_STRUCT.size
    payload_offset = entries_offset + num_entries * OUT_ENTRY_STRUCT.size

    entry_chunks: List[bytes] = []
    payload_chunks: List[bytes] = []
    cur_off = 0

    for entry_id, out_fmt, width, height, data, status, gpu_ns in records:
        id_bytes = entry_id.encode("utf-8")[:63]
        packed_entry = OUT_ENTRY_STRUCT.pack(
            id_bytes,
            int(out_fmt),
            int(width),
            int(height),
            len(data),
            int(status),
            0,
            int(gpu_ns),
            cur_off,
        )
        entry_chunks.append(packed_entry)
        payload_chunks.append(data)
        cur_off += len(data)

    total_bytes = payload_offset + cur_off
    hdr = OUT_HDR_STRUCT.pack(
        M2A_OUT_MAGIC,
        M2A_OUT_VERSION,
        num_entries,
        0,
        entries_offset,
        payload_offset,
        total_bytes,
    )

    parent = os.path.dirname(os.path.abspath(path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as fp:
        fp.write(hdr)
        for chunk in entry_chunks:
            fp.write(chunk)
        for chunk in payload_chunks:
            fp.write(chunk)
    return total_bytes


# ---------------------------------------------------------------------------
# Fast 2-Stage Comparator (Stage 1 memoryview/struct scan, Stage 2 metrics)
# ---------------------------------------------------------------------------


def _f32_bits_to_ordered_int(bits: int) -> int:
    if bits & _F32_SIGN_MASK:
        return _F32_SIGN_MASK - (bits & 0x7FFFFFFF)
    return bits + _F32_SIGN_MASK


def _f32_bits_is_nan(bits: int) -> bool:
    return ((bits & _F32_NAN_EXP) == _F32_NAN_EXP) and ((bits & _F32_FRAC_MASK) != 0)


def _bits_to_f32(bits: int) -> float:
    return struct.unpack("<f", struct.pack("<I", bits))[0]


def stage1_fast_scan(
    mac_mv: memoryview,
    and_mv: memoryview,
    record_kind: str = "byte",
) -> Tuple[bool, float]:
    """Stage 1 fast-path memoryview/struct scan across byte/uint32/rgba8/float32.

    Returns (exact_match, max_delta):
      - exact_match is True iff both views are byte-for-byte identical.
      - For exact match, max_delta is 0.0 without touching element loops.
      - When non-identical, computes max element delta for byte/uint32/rgba8/float32
        using memoryview casts or struct.iter_unpack.
    """
    if len(mac_mv) != len(and_mv):
        raise ValueError(f"buffer length mismatch: {len(mac_mv)} vs {len(and_mv)}")
    if mac_mv == and_mv:
        return True, 0.0

    nbytes = len(mac_mv)
    if record_kind in ("byte", "rgba8"):
        b_mac = mac_mv.tobytes() if not mac_mv.c_contiguous else mac_mv
        b_and = and_mv.tobytes() if not and_mv.c_contiguous else and_mv
        max_d = 0
        chunk = 4096
        for off in range(0, nbytes, chunk):
            end = min(off + chunk, nbytes)
            if b_mac[off:end] == b_and[off:end]:
                continue
            for va, ve in zip(b_and[off:end], b_mac[off:end]):
                d = va - ve if va >= ve else ve - va
                if d > max_d:
                    max_d = d
        return False, float(max_d)

    if record_kind == "uint32":
        max_u = 0
        for (va,), (ve,) in zip(
            struct.iter_unpack("<I", and_mv[: (nbytes // 4) * 4]),
            struct.iter_unpack("<I", mac_mv[: (nbytes // 4) * 4]),
        ):
            d = va - ve if va >= ve else ve - va
            if d > max_u:
                max_u = d
        return False, float(max_u)

    if record_kind == "float32":
        max_f = 0.0
        for (va,), (ve,) in zip(
            struct.iter_unpack("<f", and_mv[: (nbytes // 4) * 4]),
            struct.iter_unpack("<f", mac_mv[: (nbytes // 4) * 4]),
        ):
            if math.isnan(va) or math.isnan(ve):
                return False, math.inf
            d = abs(va - ve)
            if d > max_f:
                max_f = d
        return False, max_f

    raise ValueError(f"unsupported record_kind: {record_kind}")


def _compare_rgba8_stage2(
    mac_bytes: bytes,
    and_bytes: bytes,
    width: int,
    height: int,
    max_u8: int,
    min_ssim: float,
    min_psnr: float,
) -> Dict[str, Any]:
    """Compute exact m2a_pixel_diff.c-compatible RGBA8 metrics + (x, y, c) coords."""
    n_samples = len(mac_bytes)
    if width == 0 or height == 0 or n_samples == 0:
        return {
            "passed": False,
            "max_abs_u8": 255,
            "psnr_db": 0.0,
            "ssim": 0.0,
            "mismatch_count": n_samples,
            "first_mismatch": None,
            "worst_mismatch": None,
            "detail": "empty rgba8 payload",
        }

    row_stride = width * 4
    sum_abs = 0.0
    sum_sq = 0.0
    sum_x = 0.0
    sum_y = 0.0
    sum_x2 = 0.0
    sum_y2 = 0.0
    sum_xy = 0.0

    max_abs = 0
    mismatch_count = 0
    first_idx = -1
    first_va = 0
    first_ve = 0
    worst_idx = -1
    worst_va = 0
    worst_ve = 0

    for idx in range(n_samples):
        va = and_bytes[idx]
        ve = mac_bytes[idx]
        d = va - ve if va >= ve else ve - va
        if d != 0:
            mismatch_count += 1
            if first_idx < 0:
                first_idx = idx
                first_va = va
                first_ve = ve
            if d > max_abs:
                max_abs = d
                worst_idx = idx
                worst_va = va
                worst_ve = ve
        sum_abs += d
        sum_sq += d * d
        sum_x += va
        sum_y += ve
        sum_x2 += va * va
        sum_y2 += ve * ve
        sum_xy += va * ve

    dn = float(n_samples)
    mse = sum_sq / dn
    psnr_db = 99.0 if mse <= 0.0 else 10.0 * math.log10((255.0 * 255.0) / mse)

    mu_x = sum_x / dn
    mu_y = sum_y / dn
    var_x = max(0.0, (sum_x2 / dn) - (mu_x * mu_x))
    var_y = max(0.0, (sum_y2 / dn) - (mu_y * mu_y))
    cov_xy = (sum_xy / dn) - (mu_x * mu_y)
    c1 = (0.01 * 255.0) ** 2
    c2 = (0.03 * 255.0) ** 2
    num = (2.0 * mu_x * mu_y + c1) * (2.0 * cov_xy + c2)
    den = (mu_x * mu_x + mu_y * mu_y + c1) * (var_x + var_y + c2)
    ssim = (num / den) if den > 0.0 else 1.0

    def _coord(b_idx: int, va: int, ve: int) -> Optional[Dict[str, Any]]:
        if b_idx < 0:
            return None
        px = b_idx // 4
        c = b_idx % 4
        y = px // width if row_stride else 0
        x = px % width if row_stride else px
        return {
            "x": x,
            "y": y,
            "c": c,
            "channel": _RGBA_CHANNELS[c],
            "expected": ve,
            "actual": va,
            "abs_diff": abs(va - ve),
            "byte_offset": b_idx,
        }

    first_m = _coord(first_idx, first_va, first_ve)
    worst_m = _coord(worst_idx, worst_va, worst_ve)
    passed = (max_abs <= max_u8) and (ssim >= min_ssim) and (psnr_db >= min_psnr)

    coord_str = ""
    target = worst_m if (worst_m and not passed) else first_m
    if target is not None:
        coord_str = (
            f" at (x={target['x']}, y={target['y']}, c={target['c']}[{target['channel']}]) "
            f"exp={target['expected']} act={target['actual']}"
        )

    detail = f"max_u8={max_abs} psnr={psnr_db:.2f} ssim={ssim:.5f}{coord_str}"
    return {
        "passed": passed,
        "max_abs_u8": max_abs,
        "psnr_db": psnr_db,
        "ssim": ssim,
        "mismatch_count": mismatch_count,
        "first_mismatch": first_m,
        "worst_mismatch": worst_m,
        "detail": detail,
    }


def _compare_u32_f32_stage2(
    mac_bytes: bytes,
    and_bytes: bytes,
    max_ulp: int,
    float_abs_tol: float,
) -> Dict[str, Any]:
    """Compare interleaved (uint32, float32) output buffers."""
    ne = len(mac_bytes) // 8
    int_max_abs = 0
    int_mismatches = 0
    max_ulp_seen = 0
    max_f_abs = 0.0
    float_mismatches = 0

    first_mismatch: Optional[Dict[str, Any]] = None
    worst_mismatch: Optional[Dict[str, Any]] = None

    it_mac = struct.iter_unpack("<II", mac_bytes[: ne * 8])
    it_and = struct.iter_unpack("<II", and_bytes[: ne * 8])

    for elem_idx, ((mu, mf_bits), (au, af_bits)) in enumerate(zip(it_mac, it_and)):
        if au != mu:
            int_mismatches += 1
            idiff = au - mu if au >= mu else mu - au
            if idiff > int_max_abs:
                int_max_abs = idiff
                worst_mismatch = {
                    "element_index": elem_idx,
                    "field": "u32",
                    "expected": mu,
                    "actual": au,
                    "abs_diff": idiff,
                }
            if first_mismatch is None:
                first_mismatch = {
                    "element_index": elem_idx,
                    "field": "u32",
                    "expected": mu,
                    "actual": au,
                    "abs_diff": idiff,
                }

        if af_bits != mf_bits:
            if _f32_bits_is_nan(af_bits) or _f32_bits_is_nan(mf_bits):
                max_ulp_seen = _U32_MAX
                float_mismatches += 1
                exp_v = _bits_to_f32(mf_bits)
                act_v = _bits_to_f32(af_bits)
                rec = {
                    "element_index": elem_idx,
                    "field": "f32",
                    "expected": str(exp_v),
                    "actual": str(act_v),
                    "ulp": _U32_MAX,
                }
                if first_mismatch is None:
                    first_mismatch = rec
                worst_mismatch = rec
                continue

            oa = _f32_bits_to_ordered_int(af_bits)
            oe = _f32_bits_to_ordered_int(mf_bits)
            ulp = oa - oe if oa >= oe else oe - oa
            exp_v = _bits_to_f32(mf_bits)
            act_v = _bits_to_f32(af_bits)
            fdiff = abs(act_v - exp_v)
            if fdiff > max_f_abs:
                max_f_abs = fdiff
            if ulp > max_ulp_seen:
                max_ulp_seen = ulp
            if ulp > max_ulp:
                float_mismatches += 1
                rec = {
                    "element_index": elem_idx,
                    "field": "f32",
                    "expected": exp_v,
                    "actual": act_v,
                    "ulp": ulp,
                    "abs_diff": fdiff,
                }
                if first_mismatch is None:
                    first_mismatch = rec
                if worst_mismatch is None or (
                    worst_mismatch.get("field") == "f32"
                    and ulp >= int(worst_mismatch.get("ulp", 0))
                ):
                    worst_mismatch = rec

    int_ok = int_mismatches == 0
    float_ok = (float_mismatches == 0) or (
        max_ulp_seen != _U32_MAX and max_f_abs <= float_abs_tol
    )
    passed = int_ok and float_ok

    loc = ""
    if first_mismatch is not None:
        loc = (
            f" at idx={first_mismatch['element_index']} ({first_mismatch['field']}) "
            f"exp={first_mismatch['expected']} act={first_mismatch['actual']}"
        )
    detail = (
        f"int_max={int_max_abs} ulp={max_ulp_seen} abs={max_f_abs:.2e} "
        f"(mism i={int_mismatches} f={float_mismatches}){loc}"
    )
    return {
        "passed": passed,
        "int_max_abs_diff": int_max_abs,
        "float_max_ulp": max_ulp_seen,
        "float_max_abs_diff": max_f_abs,
        "mismatch_count": int_mismatches + float_mismatches,
        "first_mismatch": first_mismatch,
        "worst_mismatch": worst_mismatch,
        "detail": detail,
    }


def _compare_raw_bytes_stage2(
    mac_bytes: bytes,
    and_bytes: bytes,
    max_u8: int,
) -> Dict[str, Any]:
    """Compare generic raw byte buffer output."""
    max_abs = 0
    mismatches = 0
    first_m: Optional[Dict[str, Any]] = None
    worst_m: Optional[Dict[str, Any]] = None

    for idx, (va, ve) in enumerate(zip(and_bytes, mac_bytes)):
        if va != ve:
            d = va - ve if va >= ve else ve - va
            mismatches += 1
            if first_m is None:
                first_m = {
                    "element_index": idx,
                    "expected": ve,
                    "actual": va,
                    "abs_diff": d,
                }
            if d > max_abs:
                max_abs = d
                worst_m = {
                    "element_index": idx,
                    "expected": ve,
                    "actual": va,
                    "abs_diff": d,
                }

    passed = max_abs <= max_u8
    loc = ""
    if first_m is not None:
        loc = f" at byte={first_m['element_index']} exp={first_m['expected']} act={first_m['actual']}"
    return {
        "passed": passed,
        "max_abs_u8": max_abs,
        "mismatch_count": mismatches,
        "first_mismatch": first_m,
        "worst_mismatch": worst_m,
        "detail": f"raw max_u8={max_abs} mismatches={mismatches}{loc}",
    }


# ---------------------------------------------------------------------------
# Adaptive Combination Enumeration & Fixed FC Parsing
# ---------------------------------------------------------------------------


def parse_fc_overrides(fc_spec: str) -> Dict[int, Any]:
    """Parse `--fc 0=1,1=0,2=3` (or bool/float values) into {index: value}."""
    result: Dict[int, Any] = {}
    cleaned = fc_spec.strip()
    if not cleaned:
        return result
    for token in cleaned.split(","):
        part = token.strip()
        if not part:
            continue
        if "=" not in part:
            raise ValueError(f"invalid --fc token {part!r}; expected INDEX=VALUE")
        k_str, v_str = part.split("=", 1)
        k_str = k_str.strip()
        v_str = v_str.strip()
        try:
            idx = int(k_str, 0)
        except ValueError as exc:
            raise ValueError(f"invalid function-constant index {k_str!r}") from exc
        if idx < 0:
            raise ValueError(f"function-constant index must be >= 0 (got {idx})")

        low = v_str.lower()
        if low == "true":
            val: Any = True
        elif low == "false":
            val = False
        else:
            try:
                val = int(v_str, 0)
            except ValueError:
                try:
                    val = float(v_str)
                except ValueError as exc:
                    raise ValueError(f"invalid function-constant value {v_str!r}") from exc
        result[idx] = val
    return result


def format_fc_overrides(fc_map: Dict[Any, Any]) -> str:
    """Format {index: value} cleanly for CLI `--fc` replay."""
    items: List[Tuple[int, Any]] = []
    for k, v in fc_map.items():
        items.append((int(k), v))
    items.sort(key=lambda kv: kv[0])
    parts: List[str] = []
    for idx, v in items:
        if isinstance(v, bool):
            parts.append(f"{idx}={1 if v else 0}")
        elif isinstance(v, float):
            parts.append(f"{idx}={v:.6g}")
        else:
            parts.append(f"{idx}={v}")
    return ",".join(parts)


def enumerate_fc_combos(
    fc_schema: Sequence[Dict[str, Any]],
    max_combos: int = 256,
    seed: int = 0x13572468,
) -> List[Dict[int, Any]]:
    """Deterministic adaptive function-constant combination generator.

    Each element in `fc_schema` is a dict:
      {"index": int, "type": "bool"|"uint"|"int"|"float", "default": Any, "candidates": [...]}
    Always includes baseline defaults first, then single-parameter corner values,
    then seeded pseudo-random combinations up to `max_combos`.
    """
    if max_combos <= 0:
        return []
    if not fc_schema:
        return [{}]

    rng = random.Random(seed)
    ordered = sorted(fc_schema, key=lambda d: int(d["index"]))
    combos: List[Dict[int, Any]] = []
    seen: set[Tuple[Tuple[int, Any], ...]] = set()

    def _add(candidate: Dict[int, Any]) -> None:
        if len(combos) >= max_combos:
            return
        sig = tuple(sorted(candidate.items()))
        if sig not in seen:
            seen.add(sig)
            combos.append(candidate)

    def _candidates_for(spec: Dict[str, Any]) -> List[Any]:
        if "candidates" in spec and spec["candidates"]:
            return list(spec["candidates"])
        ftype = str(spec.get("type", "uint")).lower()
        default = spec.get("default")
        if ftype == "bool":
            vals = [False, True]
        elif ftype in ("int", "sint"):
            vals = [0, 1, -1, 2, 4, 16, 255]
        elif ftype in ("float", "half"):
            vals = [0.0, 0.5, 1.0, -0.5, 2.0]
        else:
            vals = [0, 1, 2, 3, 4, 16, 255]
        if default is not None and default not in vals:
            vals.insert(0, default)
        return vals

    # 1. Baseline defaults
    base: Dict[int, Any] = {}
    cand_map: Dict[int, List[Any]] = {}
    for spec in ordered:
        idx = int(spec["index"])
        cands = _candidates_for(spec)
        cand_map[idx] = cands
        base[idx] = spec.get("default", cands[0])
    _add(dict(base))

    # 2. One-at-a-time corner sweep
    for spec in ordered:
        idx = int(spec["index"])
        for val in cand_map[idx]:
            if len(combos) >= max_combos:
                break
            c = dict(base)
            c[idx] = val
            _add(c)

    # 3. Seeded adaptive random sampling
    attempts = 0
    max_attempts = max(max_combos * 16, 256)
    while len(combos) < max_combos and attempts < max_attempts:
        attempts += 1
        c = {idx: rng.choice(cand_map[idx]) for idx in cand_map}
        _add(c)

    return combos


def build_replay_cmd(
    case_id: str,
    scenario_meta: Optional[Dict[str, Any]] = None,
    os_label: str = "ios27.0.1",
    gpu_label: str = "adreno750",
    func_override: Optional[str] = None,
    fc_override: Optional[Dict[int, Any]] = None,
) -> str:
    """Build a copy-pasteable single-case fixed reproduction command (leak-free)."""
    cmd_parts = [
        "python3 -B tools/m2a_diff_eval.py",
        "--stage all",
        "--mode fixed",
        f"--case-id {shlex.quote(case_id)}",
    ]

    func_name = func_override
    fc_map: Optional[Dict[Any, Any]] = fc_override
    if scenario_meta:
        if not func_name:
            func_name = (
                scenario_meta.get("entry")
                or scenario_meta.get("fs")
                or scenario_meta.get("fs_pass2")
                or scenario_meta.get("vs")
            )
        if fc_map is None and isinstance(scenario_meta.get("function_constants"), dict):
            fc_map = scenario_meta["function_constants"]

    if func_name:
        cmd_parts.append(f"--func {shlex.quote(str(func_name))}")
    if fc_map:
        cmd_parts.append(f"--fc {shlex.quote(format_fc_overrides(fc_map))}")

    cmd_parts.append(f"--os-label {shlex.quote(os_label)}")
    cmd_parts.append(f"--gpu-label {shlex.quote(gpu_label)}")
    return " ".join(cmd_parts)


def load_scenarios_map(scenarios_path: Optional[str]) -> Dict[str, Dict[str, Any]]:
    """Load tests/tier2_render/scenarios.json indexed by scenario `id`."""
    if not scenarios_path or not os.path.isfile(scenarios_path):
        return {}
    with open(scenarios_path, "r", encoding="utf-8") as fp:
        data = json.load(fp)
    out: Dict[str, Dict[str, Any]] = {}
    for item in data.get("scenarios", []):
        sid = item.get("id")
        if isinstance(sid, str):
            out[sid] = item
    return out


# ---------------------------------------------------------------------------
# Batch Pack Comparison Driver
# ---------------------------------------------------------------------------


def _compare_one_entry(args_tuple: Tuple[Any, ...]) -> CaseDiffResult:
    (
        mac_entry,
        and_entry,
        mac_bytes,
        and_bytes,
        max_u8,
        max_ulp,
        min_ssim,
        min_psnr,
        float_abs_tol,
        scenario_meta,
        os_label,
        gpu_label,
        func_override,
        fc_override,
    ) = args_tuple

    fmt_name = OUT_FORMAT_NAMES.get(mac_entry.out_format, f"UNKNOWN({mac_entry.out_format})")

    if and_entry is None:
        replay = build_replay_cmd(
            mac_entry.entry_id, scenario_meta, os_label, gpu_label, func_override, fc_override
        )
        return CaseDiffResult(
            case_id=mac_entry.entry_id,
            status="FAIL",
            passed=False,
            exact=False,
            out_format=fmt_name,
            width=mac_entry.width,
            height=mac_entry.height,
            byte_len=mac_entry.byte_len,
            mac_status=mac_entry.status,
            android_status=99,
            mac_gpu_time_ns=mac_entry.gpu_time_ns,
            android_gpu_time_ns=0,
            replay_cmd=replay,
            detail="missing in android_out.pack",
        )

    if mac_entry.status != 0 or and_entry.status != 0:
        return CaseDiffResult(
            case_id=mac_entry.entry_id,
            status="SKIP",
            passed=False,
            exact=False,
            out_format=fmt_name,
            width=mac_entry.width,
            height=mac_entry.height,
            byte_len=mac_entry.byte_len,
            mac_status=mac_entry.status,
            android_status=and_entry.status,
            mac_gpu_time_ns=mac_entry.gpu_time_ns,
            android_gpu_time_ns=and_entry.gpu_time_ns,
            detail=f"status mac={mac_entry.status} android={and_entry.status}",
        )

    if (
        mac_entry.byte_len != and_entry.byte_len
        or mac_entry.out_format != and_entry.out_format
    ):
        replay = build_replay_cmd(
            mac_entry.entry_id, scenario_meta, os_label, gpu_label, func_override, fc_override
        )
        return CaseDiffResult(
            case_id=mac_entry.entry_id,
            status="FAIL",
            passed=False,
            exact=False,
            out_format=fmt_name,
            width=mac_entry.width,
            height=mac_entry.height,
            byte_len=mac_entry.byte_len,
            mac_status=mac_entry.status,
            android_status=and_entry.status,
            mac_gpu_time_ns=mac_entry.gpu_time_ns,
            android_gpu_time_ns=and_entry.gpu_time_ns,
            replay_cmd=replay,
            detail=(
                f"size/format mismatch mac=({mac_entry.out_format}, {mac_entry.byte_len}B) "
                f"android=({and_entry.out_format}, {and_entry.byte_len}B)"
            ),
        )

    # Stage 1: zero-copy exact check on memoryview
    if mac_bytes == and_bytes:
        return CaseDiffResult(
            case_id=mac_entry.entry_id,
            status="EXACT",
            passed=True,
            exact=True,
            out_format=fmt_name,
            width=mac_entry.width,
            height=mac_entry.height,
            byte_len=mac_entry.byte_len,
            mac_status=mac_entry.status,
            android_status=and_entry.status,
            mac_gpu_time_ns=mac_entry.gpu_time_ns,
            android_gpu_time_ns=and_entry.gpu_time_ns,
            detail="exact match",
        )

    # Stage 2: format-specific metrics & exact mismatch coordinates
    if mac_entry.out_format == M2A_PACK_OUT_RGBA8:
        st = _compare_rgba8_stage2(
            mac_bytes, and_bytes, mac_entry.width, mac_entry.height, max_u8, min_ssim, min_psnr
        )
        passed = bool(st["passed"])
        replay = (
            None
            if passed
            else build_replay_cmd(
                mac_entry.entry_id, scenario_meta, os_label, gpu_label, func_override, fc_override
            )
        )
        return CaseDiffResult(
            case_id=mac_entry.entry_id,
            status="PASS" if passed else "FAIL",
            passed=passed,
            exact=False,
            out_format=fmt_name,
            width=mac_entry.width,
            height=mac_entry.height,
            byte_len=mac_entry.byte_len,
            mac_status=mac_entry.status,
            android_status=and_entry.status,
            mac_gpu_time_ns=mac_entry.gpu_time_ns,
            android_gpu_time_ns=and_entry.gpu_time_ns,
            max_abs_u8=int(st["max_abs_u8"]),
            psnr_db=float(st["psnr_db"]),
            ssim=float(st["ssim"]),
            mismatch_count=int(st["mismatch_count"]),
            first_mismatch=st["first_mismatch"],
            worst_mismatch=st["worst_mismatch"],
            replay_cmd=replay,
            detail=str(st["detail"]),
        )

    if mac_entry.out_format == M2A_PACK_OUT_U32_F32:
        st = _compare_u32_f32_stage2(mac_bytes, and_bytes, max_ulp, float_abs_tol)
        passed = bool(st["passed"])
        replay = (
            None
            if passed
            else build_replay_cmd(
                mac_entry.entry_id, scenario_meta, os_label, gpu_label, func_override, fc_override
            )
        )
        return CaseDiffResult(
            case_id=mac_entry.entry_id,
            status="PASS" if passed else "FAIL",
            passed=passed,
            exact=False,
            out_format=fmt_name,
            width=mac_entry.width,
            height=mac_entry.height,
            byte_len=mac_entry.byte_len,
            mac_status=mac_entry.status,
            android_status=and_entry.status,
            mac_gpu_time_ns=mac_entry.gpu_time_ns,
            android_gpu_time_ns=and_entry.gpu_time_ns,
            int_max_abs_diff=int(st["int_max_abs_diff"]),
            float_max_ulp=int(st["float_max_ulp"]),
            float_max_abs_diff=float(st["float_max_abs_diff"]),
            mismatch_count=int(st["mismatch_count"]),
            first_mismatch=st["first_mismatch"],
            worst_mismatch=st["worst_mismatch"],
            replay_cmd=replay,
            detail=str(st["detail"]),
        )

    st = _compare_raw_bytes_stage2(mac_bytes, and_bytes, max_u8)
    passed = bool(st["passed"])
    replay = (
        None
        if passed
        else build_replay_cmd(
            mac_entry.entry_id, scenario_meta, os_label, gpu_label, func_override, fc_override
        )
    )
    return CaseDiffResult(
        case_id=mac_entry.entry_id,
        status="PASS" if passed else "FAIL",
        passed=passed,
        exact=False,
        out_format=fmt_name,
        width=mac_entry.width,
        height=mac_entry.height,
        byte_len=mac_entry.byte_len,
        mac_status=mac_entry.status,
        android_status=and_entry.status,
        mac_gpu_time_ns=mac_entry.gpu_time_ns,
        android_gpu_time_ns=and_entry.gpu_time_ns,
        max_abs_u8=int(st["max_abs_u8"]),
        mismatch_count=int(st["mismatch_count"]),
        first_mismatch=st["first_mismatch"],
        worst_mismatch=st["worst_mismatch"],
        replay_cmd=replay,
        detail=str(st["detail"]),
    )


def compare_packs(
    mac_pack_path: str,
    android_pack_path: str,
    *,
    max_u8: int = 1,
    max_ulp: int = 4,
    min_ssim: float = 0.99,
    min_psnr: float = 0.0,
    float_abs_tol: float = 1e-5,
    jobs: int = 1,
    executor_kind: str = "thread",
    scenarios_map: Optional[Dict[str, Dict[str, Any]]] = None,
    case_filter: Optional[str] = None,
    os_label: str = "ios27.0.1",
    gpu_label: str = "adreno750",
    mode: str = "auto",
    func_override: Optional[str] = None,
    fc_override: Optional[Dict[int, Any]] = None,
) -> Dict[str, Any]:
    """Compare mac_golden.pack vs android_out.pack and return structured summary dict."""
    t0 = time.monotonic()
    scenarios = scenarios_map or {}

    with OutPackReader(mac_pack_path) as mac_pack, OutPackReader(android_pack_path) as and_pack:
        selected_entries: List[OutEntry] = []
        for entry in mac_pack.entries:
            if case_filter and entry.entry_id != case_filter:
                continue
            selected_entries.append(entry)

        if case_filter and not selected_entries:
            raise ValueError(f"case_id {case_filter!r} not found in {mac_pack_path}")

        tasks: List[Tuple[Any, ...]] = []
        exact_fast_results: Dict[int, CaseDiffResult] = {}

        for idx, me in enumerate(selected_entries):
            ai = and_pack.by_id.get(me.entry_id)
            ae = and_pack.entries[ai] if ai is not None else None
            s_meta = scenarios.get(me.entry_id)

            # Fast-path Stage 1 check directly on mmap memoryviews before copying bytes
            if (
                ae is not None
                and me.status == 0
                and ae.status == 0
                and me.byte_len == ae.byte_len
                and me.out_format == ae.out_format
            ):
                with mac_pack.payload_view(me) as mac_mv, and_pack.payload_view(ae) as and_mv:
                    if mac_mv == and_mv:
                        fmt_name = OUT_FORMAT_NAMES.get(me.out_format, f"UNKNOWN({me.out_format})")
                        exact_fast_results[idx] = CaseDiffResult(
                            case_id=me.entry_id,
                            status="EXACT",
                            passed=True,
                            exact=True,
                            out_format=fmt_name,
                            width=me.width,
                            height=me.height,
                            byte_len=me.byte_len,
                            mac_status=me.status,
                            android_status=ae.status,
                            mac_gpu_time_ns=me.gpu_time_ns,
                            android_gpu_time_ns=ae.gpu_time_ns,
                            detail="exact match",
                        )
                        continue
                    mac_b = mac_mv.tobytes()
                    and_b = and_mv.tobytes()
            else:
                mac_b = b""
                and_b = b""

            tasks.append(
                (
                    idx,
                    (
                        me,
                        ae,
                        mac_b,
                        and_b,
                        max_u8,
                        max_ulp,
                        min_ssim,
                        min_psnr,
                        float_abs_tol,
                        s_meta,
                        os_label,
                        gpu_label,
                        func_override,
                        fc_override,
                    ),
                )
            )

        ordered_results: List[Optional[CaseDiffResult]] = [None] * len(selected_entries)
        for idx, fast_res in exact_fast_results.items():
            ordered_results[idx] = fast_res

        if tasks:
            if jobs > 1 and len(tasks) > 1:
                pool_cls = (
                    concurrent.futures.ProcessPoolExecutor
                    if executor_kind == "process"
                    else concurrent.futures.ThreadPoolExecutor
                )
                with pool_cls(max_workers=jobs) as pool:
                    fut_map = {
                        pool.submit(_compare_one_entry, payload): idx for idx, payload in tasks
                    }
                    for fut in concurrent.futures.as_completed(fut_map):
                        idx = fut_map[fut]
                        ordered_results[idx] = fut.result()
            else:
                for idx, payload in tasks:
                    ordered_results[idx] = _compare_one_entry(payload)

    final_cases: List[CaseDiffResult] = [r for r in ordered_results if r is not None]
    pass_cnt = 0
    exact_cnt = 0
    fail_cnt = 0
    skip_cnt = 0
    worst_int = 0
    worst_ulp = 0
    worst_u8 = 0
    min_psnr_seen = 99.0
    min_ssim_seen = 1.0

    failures: List[Dict[str, Any]] = []
    for res in final_cases:
        if res.status == "SKIP":
            skip_cnt += 1
        elif res.passed:
            pass_cnt += 1
            if res.exact:
                exact_cnt += 1
        else:
            fail_cnt += 1
            failures.append(asdict(res))

        if res.int_max_abs_diff > worst_int:
            worst_int = res.int_max_abs_diff
        if res.float_max_ulp > worst_ulp:
            worst_ulp = res.float_max_ulp
        if res.max_abs_u8 > worst_u8:
            worst_u8 = res.max_abs_u8
        if res.status != "SKIP" and not res.exact and res.out_format == "RGBA8":
            if res.psnr_db < min_psnr_seen:
                min_psnr_seen = res.psnr_db
            if res.ssim < min_ssim_seen:
                min_ssim_seen = res.ssim

    elapsed_ms = (time.monotonic() - t0) * 1000.0
    return {
        "schema": "m2a.diff_eval.v1",
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "os_label": os_label,
        "gpu_label": gpu_label,
        "mode": mode,
        "mac_pack": os.path.basename(mac_pack_path),
        "android_pack": os.path.basename(android_pack_path),
        "thresholds": {
            "max_u8": max_u8,
            "max_ulp": max_ulp,
            "min_ssim": min_ssim,
            "min_psnr_db": min_psnr,
            "float_abs_tol": float_abs_tol,
        },
        "summary": {
            "total": len(final_cases),
            "pass": pass_cnt,
            "exact": exact_cnt,
            "fail": fail_cnt,
            "skip": skip_cnt,
            "int_max_abs_diff": worst_int,
            "float_max_ulp": worst_ulp,
            "max_abs_u8": worst_u8,
            "min_psnr_db": round(min_psnr_seen, 4),
            "min_ssim": round(min_ssim_seen, 6),
            "elapsed_ms": round(elapsed_ms, 2),
        },
        "cases": [asdict(c) for c in final_cases],
        "failures": failures,
    }


# ---------------------------------------------------------------------------
# 4-Stop Orchestrator Helpers
# ---------------------------------------------------------------------------


def _repo_root() -> str:
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def _run_cmd(
    cmd: Sequence[str],
    *,
    dry_run: bool = False,
    capture_to: Optional[str] = None,
) -> int:
    printable = " ".join(shlex.quote(c) for c in cmd)
    if dry_run:
        suffix = f" > {shlex.quote(capture_to)}" if capture_to else ""
        print(f"[DRY-RUN] {printable}{suffix}")
        return 0

    if capture_to:
        parent = os.path.dirname(os.path.abspath(capture_to))
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(capture_to, "w", encoding="utf-8") as out_fp:
            proc = subprocess.run(cmd, stdout=out_fp, stderr=subprocess.PIPE, text=True)
        if proc.stderr:
            sys.stderr.write(proc.stderr)
        return proc.returncode

    proc = subprocess.run(cmd)
    return proc.returncode


def _find_metallibs(corpus_dir: str) -> List[str]:
    if not os.path.isdir(corpus_dir):
        return []
    found: List[str] = []
    for root, _dirs, files in os.walk(corpus_dir):
        for fn in sorted(files):
            if fn.endswith(".metallib"):
                found.append(os.path.join(root, fn))
    return sorted(found)


def _find_build_tool(build_dir: str, name: str) -> str:
    for cand in (os.path.join(build_dir, name), os.path.join(build_dir, "tools", name)):
        if os.path.isfile(cand):
            return cand
    return os.path.join(build_dir, name)


def stage_sweep(args: argparse.Namespace) -> int:
    os.makedirs(args.out_dir, exist_ok=True)
    sweep_bin = _find_build_tool(args.build_dir, "m2a_air_sweep")
    if not args.dry_run and not os.path.isfile(sweep_bin):
        raise FileNotFoundError(f"m2a_air_sweep not found at {sweep_bin}")
    metallibs = _find_metallibs(args.corpus) if os.path.isdir(args.corpus) else []
    if not args.dry_run and not metallibs:
        raise FileNotFoundError(f"no .metallib files found under corpus {args.corpus}")
    if not metallibs:
        metallibs = [os.path.join(args.corpus, "*.metallib")]
    cmd = [sweep_bin, "--fc-sweep", "--jobs", str(args.jobs), *metallibs]
    out_tsv = os.path.join(args.out_dir, "sweep.tsv")
    return _run_cmd(cmd, dry_run=args.dry_run, capture_to=out_tsv)


def stage_pack(args: argparse.Namespace) -> int:
    tools_dir = os.path.dirname(os.path.abspath(__file__))
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    import m2a_pack_builder as pb

    os.makedirs(args.out_dir, exist_ok=True)
    shaders_pack = os.path.join(args.out_dir, "shaders.pack")
    fc_map: Dict[int, Any] = {}
    if args.mode == "fixed":
        fc_map = parse_fc_overrides(args.fc) if args.fc else {}
        combos = [{"mode": "fixed", "func": args.func, "case_id": args.case_id, "fc": fc_map}]
        spec_path = os.path.join(args.out_dir, "fixed_case.json")
        if not args.dry_run:
            with open(spec_path, "w", encoding="utf-8") as fp:
                json.dump(combos[0], fp, indent=2, sort_keys=True)
        fc10_count = 1
    else:
        fc10_count = args.max_combos
        combos = enumerate_fc_combos([], max_combos=args.max_combos, seed=args.seed)
        if not args.dry_run:
            with open(os.path.join(args.out_dir, "auto_combos.json"), "w", encoding="utf-8") as fp:
                json.dump({"seed": args.seed, "max_combos": args.max_combos, "count": len(combos)}, fp, indent=2)

    if args.dry_run:
        cmd = [
            sys.executable,
            "-B",
            os.path.join(tools_dir, "m2a_pack_builder.py"),
            "part1",
            "--build-dir",
            args.build_dir,
            "--metallib-dir",
            args.metallib_dir,
            "--out",
            shaders_pack,
            "--fc10-count",
            str(fc10_count),
        ]
        if args.mode == "fixed" and args.case_id:
            cmd.extend(["--case-id", args.case_id])
        if args.mode == "fixed" and args.func:
            cmd.extend(["--func", args.func])
        return _run_cmd(cmd, dry_run=True)

    compile_cli = pb.find_compile_cli(args.build_dir)
    pb.build_part1_pack(
        compile_cli,
        args.metallib_dir,
        shaders_pack,
        fc10_count=fc10_count,
        case_id_filter=args.case_id if args.mode == "fixed" else None,
        func_override=args.func if args.mode == "fixed" else None,
        fc_overrides=fc_map if args.mode == "fixed" else None,
    )
    return 0


def stage_mac(args: argparse.Namespace) -> int:
    if not args.mac_host:
        raise ValueError("--mac-host or M2A_MAC_HOST is required for --stage mac")
    os.makedirs(args.out_dir, exist_ok=True)
    mac_pack_local = args.mac_pack or os.path.join(args.out_dir, "mac_golden.pack")
    remote_pack = f"{args.mac_dir}/mac_golden.pack"
    remote_bin = f"{args.mac_dir}/m2a_macos_golden"
    remote_libs = f"{args.mac_dir}/shaders"
    fc10_count = 1 if args.mode == "fixed" else args.max_combos

    ssh_cmd = [
        "ssh",
        args.mac_host,
        (
            f"{shlex.quote(remote_bin)} --metallib-dir {shlex.quote(remote_libs)} "
            f"--pack {shlex.quote(remote_pack)} --fc10-count {int(fc10_count)} --no-bins"
        ),
    ]
    rc = _run_cmd(ssh_cmd, dry_run=args.dry_run)
    if rc != 0:
        return rc
    scp_cmd = ["scp", f"{args.mac_host}:{remote_pack}", mac_pack_local]
    return _run_cmd(scp_cmd, dry_run=args.dry_run)


def stage_android(args: argparse.Namespace) -> int:
    if not args.adb_serial:
        raise ValueError("--adb-serial or M2A_ADB_SERIAL is required for --stage android")
    os.makedirs(args.out_dir, exist_ok=True)
    shaders_pack = os.path.join(args.out_dir, "shaders.pack")
    android_pack_local = args.android_pack or os.path.join(args.out_dir, "android_out.pack")
    dev_dir = args.android_dir.rstrip("/")
    dev_pack = f"{dev_dir}/shaders.pack"
    dev_out = f"{dev_dir}/android_out.pack"
    dev_bin = f"{dev_dir}/m2a_kgsl_runner"

    steps = [
        ["adb", "-s", args.adb_serial, "shell", f"mkdir -p {shlex.quote(dev_dir)}"],
        ["adb", "-s", args.adb_serial, "push", shaders_pack, dev_pack],
        [
            "adb",
            "-s",
            args.adb_serial,
            "shell",
            f"{shlex.quote(dev_bin)} --pack {shlex.quote(dev_pack)} --out {shlex.quote(dev_out)}",
        ],
        ["adb", "-s", args.adb_serial, "pull", dev_out, android_pack_local],
    ]
    for cmd in steps:
        rc = _run_cmd(cmd, dry_run=args.dry_run)
        if rc != 0:
            return rc
    return 0


def stage_compare(args: argparse.Namespace) -> int:
    mac_pack = args.mac_pack or os.path.join(args.out_dir, "mac_golden.pack")
    android_pack = args.android_pack or os.path.join(args.out_dir, "android_out.pack")
    json_out = args.json_out or os.path.join(args.out_dir, "diff_summary.json")

    if args.dry_run and (not os.path.isfile(mac_pack) or not os.path.isfile(android_pack)):
        print(f"[DRY-RUN] compare {mac_pack} vs {android_pack} -> {json_out}")
        return 0

    scenarios_map = load_scenarios_map(args.scenarios)
    fc_override = parse_fc_overrides(args.fc) if args.fc else None

    result = compare_packs(
        mac_pack,
        android_pack,
        max_u8=args.max_u8,
        max_ulp=args.max_ulp,
        min_ssim=args.min_ssim,
        min_psnr=args.min_psnr,
        float_abs_tol=args.float_abs_tol,
        jobs=args.jobs,
        executor_kind=args.executor,
        scenarios_map=scenarios_map,
        case_filter=args.case_id,
        os_label=args.os_label,
        gpu_label=args.gpu_label,
        mode=args.mode,
        func_override=args.func,
        fc_override=fc_override,
    )

    if json_out:
        parent = os.path.dirname(os.path.abspath(json_out))
        if parent:
            os.makedirs(parent, exist_ok=True)
        with open(json_out, "w", encoding="utf-8") as fp:
            json.dump(result, fp, indent=2, sort_keys=False)

    s = result["summary"]
    for c in result["cases"]:
        if args.verbose or not c["passed"] or c["status"] == "SKIP":
            print(f"DIFF {c['case_id']:<24s} {c['status']:<5s} {c['detail']}")
            if c.get("replay_cmd"):
                print(f"  REPLAY: {c['replay_cmd']}")

    print(
        f"DIFF_SUMMARY os={args.os_label} gpu={args.gpu_label} "
        f"total={s['total']} pass={s['pass']} exact={s['exact']} "
        f"fail={s['fail']} skip={s['skip']} "
        f"int_max_abs_diff={s['int_max_abs_diff']} float_max_ulp={s['float_max_ulp']} "
        f"max_abs_u8={s['max_abs_u8']} min_psnr={s['min_psnr_db']:.2f} "
        f"min_ssim={s['min_ssim']:.5f} elapsed_ms={s['elapsed_ms']:.2f}"
    )

    return 0 if (s["fail"] == 0 and s["skip"] == 0) else 1


def build_arg_parser() -> argparse.ArgumentParser:
    root = _repo_root()
    p = argparse.ArgumentParser(
        description="metal2adreno 4-stop differential evaluation orchestrator & .pack comparator"
    )
    p.add_argument(
        "--stage",
        default="compare",
        choices=["sweep", "pack", "mac", "android", "compare", "all"],
        help="Pipeline stage to execute (default: compare)",
    )
    p.add_argument("--corpus", default=os.path.join(root, "tests", "tier2_render"),
                   help="Corpus directory containing .metallib files")
    p.add_argument("--out-dir", default=os.path.join(root, ".cache", "diff_eval"),
                   help="Working output directory for packs, TSV, and JSON summary")
    p.add_argument("--build-dir", default=os.path.join(root, ".cache", "build-asan"),
                   help="Host CMake build directory")
    p.add_argument(
        "--metallib-dir",
        default=os.path.join(root, "tests", "tier2_render", "macos_golden", "shaders"),
        help="Directory containing compiled Part 1 .metallib shaders",
    )
    p.add_argument(
        "--scenarios",
        default=os.path.join(root, "tests", "tier2_render", "scenarios.json"),
        help="Path to scenarios.json for metadata and FC replay lookup",
    )
    p.add_argument(
        "--mac-host",
        default=os.environ.get("M2A_MAC_HOST", ""),
        help="SSH target for Apple Silicon Mac host (or set M2A_MAC_HOST)",
    )
    p.add_argument("--mac-dir", default="/tmp/m2a_diff_eval",
                   help="Remote Mac staging directory")
    p.add_argument(
        "--adb-serial",
        default=os.environ.get("M2A_ADB_SERIAL", ""),
        help="Android device serial for adb (or set M2A_ADB_SERIAL)",
    )
    p.add_argument("--android-dir", default="/data/local/tmp/m2a_diff_eval",
                   help="Remote Android staging directory")
    p.add_argument("--os-label", default="ios27.0.1",
                   help="Target OS label (e.g. ios27.0.1, ios27.1)")
    p.add_argument("--gpu-label", default="adreno750",
                   help="Target GPU label (e.g. adreno750)")

    # Mode selection: auto enumeration vs single-case fixed reproduction
    p.add_argument("--mode", default="auto", choices=["auto", "fixed"],
                   help="Combination mode: adaptive enumeration (auto) or single-case (fixed)")
    p.add_argument("--max-combos", type=int, default=256,
                   help="Maximum FC combinations in --mode auto (default: 256)")
    p.add_argument("--seed", type=int, default=0x13572468,
                   help="PRNG seed for --mode auto enumeration")
    p.add_argument("--func", default=None,
                   help="Function name for --mode fixed single-case reproduction")
    p.add_argument("--fc", default="",
                   help="Function constant overrides e.g. '0=1,1=0,2=3' for --mode fixed")
    p.add_argument("--case-id", default=None,
                   help="Specific case ID to filter/reproduce in --mode fixed")

    # Pack comparison options
    p.add_argument("--mac-pack", default=None,
                   help="Explicit path to mac_golden.pack (default: <out-dir>/mac_golden.pack)")
    p.add_argument("--android-pack", default=None,
                   help="Explicit path to android_out.pack (default: <out-dir>/android_out.pack)")
    p.add_argument("--json-out", default=None,
                   help="Path to write JSON diff summary (default: <out-dir>/diff_summary.json)")
    p.add_argument("--max-u8", type=int, default=1,
                   help="Maximum allowed uint8 pixel channel abs diff (default: 1)")
    p.add_argument("--max-ulp", type=int, default=4,
                   help="Maximum allowed float32 ULP distance (default: 4)")
    p.add_argument("--min-ssim", type=float, default=0.99,
                   help="Minimum allowed RGBA8 SSIM (default: 0.99)")
    p.add_argument("--min-psnr", type=float, default=0.0,
                   help="Minimum allowed RGBA8 PSNR dB (default: 0.0)")
    p.add_argument("--float-abs-tol", type=float, default=1e-5,
                   help="Fallback float32 absolute tolerance near zero (default: 1e-5)")
    p.add_argument("--jobs", type=int, default=max(1, min(8, os.cpu_count() or 1)),
                   help="Worker count for parallel sweep/comparison")
    p.add_argument("--executor", default="thread", choices=["thread", "process"],
                   help="Concurrent executor backend for comparison (thread or process)")
    p.add_argument("--dry-run", action="store_true",
                   help="Print orchestration commands without executing external tools")
    p.add_argument("--verbose", action="store_true",
                   help="Print per-case lines even for passing entries")
    return p


def validate_args(args: argparse.Namespace, parser: argparse.ArgumentParser) -> None:
    if args.max_combos < 1:
        parser.error("--max-combos must be >= 1")
    if args.jobs < 1:
        parser.error("--jobs must be >= 1")
    if args.fc:
        try:
            parse_fc_overrides(args.fc)
        except ValueError as exc:
            parser.error(str(exc))
    if args.mode == "fixed" and not (args.case_id or args.func or args.fc):
        parser.error("--mode fixed requires at least one of --case-id, --func, or --fc")


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    validate_args(args, parser)

    stages = (
        ["sweep", "pack", "mac", "android", "compare"]
        if args.stage == "all"
        else [args.stage]
    )

    handlers = {
        "sweep": stage_sweep,
        "pack": stage_pack,
        "mac": stage_mac,
        "android": stage_android,
        "compare": stage_compare,
    }

    for st in stages:
        rc = handlers[st](args)
        if rc != 0:
            return rc
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
