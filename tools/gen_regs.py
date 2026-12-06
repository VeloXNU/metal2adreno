#!/usr/bin/env python3
"""Generate Gen7 (A7xx) C11 register & PM4 header from Mesa 25.0.7 XMLs.

Single source of truth:
  - adreno_pm4.xml
  - adreno_common.xml
  - a6xx.xml

Legacy A6xx-only definitions (HLSQ_*, CP_EVENT_WRITE, non-bindless
SP_*_TEX_CONST / SP_IBO / SB6_*, A6xx-only PC_CCU_* events) are strictly excluded.
"""

import argparse
import os
import re
import sys
import xml.etree.ElementTree as ET
from typing import Dict, List, Optional, Tuple


BANNED_PREFIXES = (
    "HLSQ_",
    "SB6_",
    "SP_VS_TEX_CONST",
    "SP_HS_TEX_CONST",
    "SP_DS_TEX_CONST",
    "SP_GS_TEX_CONST",
    "SP_FS_TEX_CONST",
    "SP_CS_TEX_CONST",
    "SP_IBO",
)

BANNED_EXACT = {
    "CP_EVENT_WRITE",
    "PC_CCU_FLUSH_COLOR_TS",
    "PC_CCU_FLUSH_DEPTH_TS",
    "PC_CCU_INVALIDATE_COLOR",
    "PC_CCU_INVALIDATE_DEPTH",
    "PC_CCU_RESOLVE_TS",
}


def strip_ns(tag: str) -> str:
    return tag.split("}", 1)[-1]


def variant_matches_a7xx(variants: Optional[str]) -> Tuple[bool, int]:
    """Return (matches_a7xx, specificity_rank).

    Higher rank overrides lower rank when the same name appears multiple times:
      0 = generic (no variants attr)
      1 = range ending with '-' covering A7XX (e.g. A3XX-, A5XX-, A6XX-)
      2 = explicit A7XX or A7XX-
    """
    if not variants:
        return True, 0

    parts = [p.strip() for p in variants.split(",") if p.strip()]
    best = -1
    for p in parts:
        if p in ("A7XX", "A7XX-"):
            best = max(best, 2)
        elif p.endswith("-") and p.startswith("A") and len(p) >= 5 and p[1].isdigit():
            gen = int(p[1])
            if gen <= 7:
                best = max(best, 1)
    if best >= 0:
        return True, best
    return False, -1


def is_banned_name(name: str, rank: int = 0) -> bool:
    if name in BANNED_EXACT:
        return True
    for pref in BANNED_PREFIXES:
        if name.startswith(pref):
            if pref == "HLSQ_" and rank >= 2:
                return False
            return True
    return False


def sanitize_ident(name: str) -> str:
    out = re.sub(r"[^A-Za-z0-9_]", "_", name)
    if out and out[0].isdigit():
        out = "_" + out
    return out


def parse_int(val: str) -> int:
    return int(val, 0)


def collect_pm4_data(pm4_root: ET.Element) -> dict:
    pkt_types: Dict[str, Tuple[int, int]] = {}
    opcodes: Dict[str, Tuple[int, int]] = {}
    vgt_events: Dict[str, Tuple[int, int]] = {}
    cp_threads: Dict[str, Tuple[int, int]] = {}
    ev7_src: Dict[str, Tuple[int, int]] = {}
    ev7_dst: Dict[str, Tuple[int, int]] = {}
    bitfields: Dict[str, Tuple[int, int, str, int]] = {}

    for el in pm4_root:
        tag = strip_ns(el.tag)
        if tag == "enum":
            ename = el.attrib.get("name", "")
            for val in el:
                if strip_ns(val.tag) != "value":
                    continue
                vname = val.attrib.get("name", "")
                vstr = val.attrib.get("value")
                if not vname or vstr is None or is_banned_name(vname):
                    continue
                ok, rank = variant_matches_a7xx(val.attrib.get("variants"))
                if not ok:
                    continue
                vnum = parse_int(vstr)
                target = None
                if ename == "adreno_pm4_packet_type":
                    target = pkt_types
                elif ename == "adreno_pm4_type3_packets":
                    target = opcodes
                elif ename == "vgt_event_type":
                    target = vgt_events
                if target is not None:
                    prev = target.get(vname)
                    if prev is None or rank >= prev[1]:
                        target[vname] = (vnum, rank)
        elif tag == "domain":
            dname = el.attrib.get("name", "")
            if dname == "CP_THREAD_CONTROL":
                for sub in el:
                    stag = strip_ns(sub.tag)
                    if stag == "enum" and sub.attrib.get("name") == "cp_thread":
                        for v in sub:
                            if strip_ns(v.tag) == "value" and "value" in v.attrib:
                                cp_threads[v.attrib["name"]] = (parse_int(v.attrib["value"]), 2)
                    elif stag == "reg32" and sub.attrib.get("offset") == "0":
                        for bf in sub:
                            if strip_ns(bf.tag) == "bitfield":
                                bname = bf.attrib["name"]
                                if "pos" in bf.attrib:
                                    lo = hi = parse_int(bf.attrib["pos"])
                                else:
                                    lo = parse_int(bf.attrib["low"])
                                    hi = parse_int(bf.attrib["high"])
                                bitfields[f"CP_THREAD_CONTROL_0_{bname}"] = (
                                    lo, hi, bf.attrib.get("type", "uint"), 2
                                )
            elif dname == "CP_EVENT_WRITE7":
                for sub in el:
                    stag = strip_ns(sub.tag)
                    if stag == "enum":
                        sname = sub.attrib.get("name", "")
                        for v in sub:
                            if strip_ns(v.tag) == "value" and "value" in v.attrib:
                                if sname == "event_write_src":
                                    ev7_src[v.attrib["name"]] = (parse_int(v.attrib["value"]), 2)
                                elif sname == "event_write_dst":
                                    ev7_dst[v.attrib["name"]] = (parse_int(v.attrib["value"]), 2)
                    elif stag == "reg32" and sub.attrib.get("offset") == "0":
                        for bf in sub:
                            if strip_ns(bf.tag) == "bitfield":
                                bname = bf.attrib["name"]
                                if "pos" in bf.attrib:
                                    lo = hi = parse_int(bf.attrib["pos"])
                                else:
                                    lo = parse_int(bf.attrib["low"])
                                    hi = parse_int(bf.attrib["high"])
                                bitfields[f"CP_EVENT_WRITE7_0_{bname}"] = (
                                    lo, hi, bf.attrib.get("type", "uint"), 2
                                )

    return {
        "pkt_types": pkt_types,
        "opcodes": opcodes,
        "vgt_events": vgt_events,
        "cp_threads": cp_threads,
        "ev7_src": ev7_src,
        "ev7_dst": ev7_dst,
        "bitfields": bitfields,
    }


def collect_a6xx_data(a6_root: ET.Element) -> dict:
    regs32: Dict[str, Tuple[int, int]] = {}
    regs64: Dict[str, Tuple[int, int]] = {}
    arrays: Dict[str, Tuple[int, int, int, int]] = {}
    enums: Dict[str, Dict[str, Tuple[int, int]]] = {}
    bindless_desc_sizes: Dict[str, Tuple[int, int]] = {}

    for el in a6_root:
        tag = strip_ns(el.tag)
        if tag == "domain" and el.attrib.get("name") == "A6XX":
            for child in el:
                ctag = strip_ns(child.tag)
                cname = child.attrib.get("name", "")
                if not cname:
                    continue
                ok, rank = variant_matches_a7xx(child.attrib.get("variants"))
                if not ok or is_banned_name(cname, rank):
                    continue
                if ctag == "reg32" and "offset" in child.attrib:
                    off = parse_int(child.attrib["offset"])
                    prev = regs32.get(cname)
                    if prev is None or rank >= prev[1]:
                        regs32[cname] = (off, rank)
                elif ctag == "reg64" and "offset" in child.attrib:
                    off = parse_int(child.attrib["offset"])
                    prev = regs64.get(cname)
                    if prev is None or rank >= prev[1]:
                        regs64[cname] = (off, rank)
                elif ctag == "array" and "offset" in child.attrib:
                    off = parse_int(child.attrib["offset"])
                    stride = parse_int(child.attrib.get("stride", "1"))
                    length = parse_int(child.attrib.get("length", "1"))
                    prev = arrays.get(cname)
                    if prev is None or rank >= prev[3]:
                        arrays[cname] = (off, stride, length, rank)
                elif ctag == "enum":
                    emap = enums.setdefault(cname, {})
                    for v in child:
                        if strip_ns(v.tag) == "value" and "value" in v.attrib:
                            vok, vrank = variant_matches_a7xx(v.attrib.get("variants"))
                            if vok:
                                vname = v.attrib["name"]
                                if not is_banned_name(vname):
                                    prev = emap.get(vname)
                                    if prev is None or vrank >= prev[1]:
                                        emap[vname] = (parse_int(v.attrib["value"]), vrank)
                                    if cname == "a6xx_bindless_descriptor_size":
                                        bprev = bindless_desc_sizes.get(vname)
                                        if bprev is None or vrank >= bprev[1]:
                                            bindless_desc_sizes[vname] = (parse_int(v.attrib["value"]), vrank)

    return {
        "regs32": regs32,
        "regs64": regs64,
        "arrays": arrays,
        "enums": enums,
        "bindless_desc_sizes": bindless_desc_sizes,
    }


def mask_expr(lo: int, hi: int) -> str:
    width = hi - lo + 1
    if width >= 32:
        return "0xffffffffu"
    val = ((1 << width) - 1) << lo
    return f"0x{val:08x}u"


def generate_header(xml_dir: str, out_path: str) -> None:
    pm4_path = os.path.join(xml_dir, "adreno_pm4.xml")
    a6_path = os.path.join(xml_dir, "a6xx.xml")

    pm4_root = ET.parse(pm4_path).getroot()
    a6_root = ET.parse(a6_path).getroot()

    pm4 = collect_pm4_data(pm4_root)
    a7 = collect_a6xx_data(a6_root)

    lines: List[str] = []
    lines.append("/* AUTO-GENERATED FILE - DO NOT EDIT.")
    lines.append(" * Generated by tools/gen_regs.py from Mesa 25.0.7 XMLs:")
    lines.append(" *   adreno_pm4.xml, a6xx.xml (A7XX / Gen7 variant filter)")
    lines.append(" * Legacy A6xx-only symbols (HLSQ_*, CP_EVENT_WRITE, non-bindless tables) are excluded.")
    lines.append(" */")
    lines.append("#ifndef M2A_A7XX_REGS_GEN_H")
    lines.append("#define M2A_A7XX_REGS_GEN_H")
    lines.append("")
    lines.append("#include <stdint.h>")
    lines.append("")

    # PM4 packet types
    lines.append("/* PM4 Packet Type Headers */")
    for k in ("CP_TYPE4_PKT", "CP_TYPE7_PKT"):
        if k in pm4["pkt_types"]:
            lines.append(f"#define M2A_{k} 0x{pm4['pkt_types'][k][0]:08x}u")
    lines.append("")

    # Bindless descriptor sizes
    lines.append("/* Gen7 Bindless Descriptor Size Encoding (2 << N dwords) */")
    lines.append("enum m2a_a7xx_bindless_desc_size {")
    for k, (v, _) in sorted(a7["bindless_desc_sizes"].items(), key=lambda x: x[1][0]):
        lines.append(f"    M2A_{k} = {v}u,")
    lines.append("};")
    lines.append("")

    # Bindless base count directly from A7XX SP_BINDLESS_BASE array length
    sp_bl_len = a7["arrays"].get("SP_BINDLESS_BASE", (0, 0, 8, 0))[2]
    lines.append(f"#define M2A_A7XX_BINDLESS_BASE_COUNT {sp_bl_len}u")
    lines.append("")

    # PM4 Type-7 Opcodes
    lines.append("/* Gen7 PM4 Type-7 Opcodes */")
    lines.append("enum m2a_a7xx_cp_opcode {")
    for name, (val, _) in sorted(pm4["opcodes"].items(), key=lambda kv: (kv[1][0], kv[0])):
        lines.append(f"    M2A_{sanitize_ident(name)} = 0x{val:02x}u,")
    lines.append("};")
    lines.append("")

    # CP_THREAD_CONTROL enum
    lines.append("/* Gen7 CP_THREAD_CONTROL thread selection */")
    lines.append("enum m2a_a7xx_cp_thread {")
    for name, (val, _) in sorted(pm4["cp_threads"].items(), key=lambda kv: kv[1][0]):
        lines.append(f"    M2A_{sanitize_ident(name)} = {val}u,")
    lines.append("};")
    lines.append("")

    # CP_EVENT_WRITE7 src/dst enums
    lines.append("/* Gen7 CP_EVENT_WRITE7 source / destination */")
    lines.append("enum m2a_a7xx_ev_write_src {")
    for name, (val, _) in sorted(pm4["ev7_src"].items(), key=lambda kv: kv[1][0]):
        lines.append(f"    M2A_{sanitize_ident(name)} = {val}u,")
    lines.append("};")
    lines.append("")
    lines.append("enum m2a_a7xx_ev_write_dst {")
    for name, (val, _) in sorted(pm4["ev7_dst"].items(), key=lambda kv: kv[1][0]):
        lines.append(f"    M2A_{sanitize_ident(name)} = {val}u,")
    lines.append("};")
    lines.append("")

    # VGT event types
    lines.append("/* Gen7 vgt_event_type values for CP_EVENT_WRITE7 */")
    lines.append("enum m2a_a7xx_vgt_event_type {")
    for name, (val, _) in sorted(pm4["vgt_events"].items(), key=lambda kv: (kv[1][0], kv[0])):
        lines.append(f"    M2A_VGT_{sanitize_ident(name)} = {val}u,")
    lines.append("};")
    lines.append("")

    # Bitfield encoders for CP_THREAD_CONTROL_0 & CP_EVENT_WRITE7_0
    lines.append("/* PM4 Control Packet Bitfields */")
    for bname, (lo, hi, btype, _) in sorted(pm4["bitfields"].items()):
        m = mask_expr(lo, hi)
        if lo == hi and btype == "boolean":
            lines.append(f"#define M2A_{bname} {m}")
        else:
            lines.append(f"#define M2A_{bname}__SHIFT {lo}u")
            lines.append(f"#define M2A_{bname}__MASK  {m}")
            lines.append(
                f"static inline uint32_t M2A_{bname}(uint32_t val) {{"
                f" return (val << {lo}u) & {m}; }}"
            )
    lines.append("")

    # Gen7 32-bit & 64-bit register offsets
    lines.append("/* Gen7 32-bit Register Offsets */")
    for name, (off, _) in sorted(a7["regs32"].items(), key=lambda kv: (kv[1][0], kv[0])):
        lines.append(f"#define M2A_REG_A7XX_{sanitize_ident(name)} 0x{off:04x}u")
    lines.append("")

    lines.append("/* Gen7 64-bit Register Offsets (LO/HI pair) */")
    for name, (off, _) in sorted(a7["regs64"].items(), key=lambda kv: (kv[1][0], kv[0])):
        sname = sanitize_ident(name)
        lines.append(f"#define M2A_REG_A7XX_{sname} 0x{off:04x}u")
        lines.append(f"#define M2A_REG_A7XX_{sname}_LO 0x{off:04x}u")
        lines.append(f"#define M2A_REG_A7XX_{sname}_HI 0x{off + 1:04x}u")
    lines.append("")

    lines.append("/* Gen7 Register Arrays */")
    for name, (off, stride, length, _) in sorted(a7["arrays"].items(), key=lambda kv: (kv[1][0], kv[0])):
        sname = sanitize_ident(name)
        lines.append(f"#define M2A_REG_A7XX_{sname}_BASE 0x{off:04x}u")
        lines.append(f"#define M2A_REG_A7XX_{sname}_STRIDE {stride}u")
        lines.append(f"#define M2A_REG_A7XX_{sname}_LENGTH {length}u")
        lines.append(
            f"static inline uint32_t M2A_REG_A7XX_{sname}(uint32_t idx) {{"
            f" return 0x{off:04x}u + ({stride}u * idx); }}"
        )
    lines.append("")

    lines.append("#endif /* M2A_A7XX_REGS_GEN_H */")
    lines.append("")

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate Gen7 A7xx register header from Mesa XMLs.")
    parser.add_argument(
        "--xml-dir",
        default=os.path.join(os.path.dirname(__file__), "..", "third_party", "mesa-headers"),
        help="Directory containing adreno_pm4.xml and a6xx.xml",
    )
    parser.add_argument(
        "--out",
        default=os.path.join(os.path.dirname(__file__), "..", "src", "hw", "a7xx", "a7xx_regs.gen.h"),
        help="Output header path",
    )
    args = parser.parse_args()
    generate_header(args.xml_dir, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
