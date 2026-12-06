#!/usr/bin/env python3
"""Static gatekeeper for Gen7 (A7xx) register & PM4 compliance.

Checks:
  1. src/hw/a7xx/a7xx_regs.gen.h matches Mesa 25.0.7 XML definitions (adreno_pm4.xml & a6xx.xml)
     for A7XX variants, with zero drift.
  2. Zero banned legacy A6xx identifiers (HLSQ_*, legacy CP_EVENT_WRITE,
     non-bindless SP_*_TEX_CONST / SP_IBO / SB6_*, A6xx-only PC_CCU_* events)
     in src/hw/, src/transport/, and a7xx_regs.gen.h.
  3. Zero handwritten hex register offsets in src/hw/a7xx/ non-generated C/H files.
"""

import argparse
import os
import re
import sys
import xml.etree.ElementTree as ET

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_regs  # noqa: E402


BANNED_PATTERNS = [
    (re.compile(r"\bHLSQ_[A-Z0-9_]+\b"), "Legacy A6xx HLSQ_* register"),
    (re.compile(r"\bCP_EVENT_WRITE\b(?!7)"), "Legacy A6xx CP_EVENT_WRITE (must use CP_EVENT_WRITE7)"),
    (re.compile(r"\bSP_(VS|HS|DS|GS|FS|CS)_TEX_CONST\b"), "Legacy non-bindless SP_*_TEX_CONST"),
    (re.compile(r"\bSP_IBO(_COUNT)?\b"), "Legacy non-bindless SP_IBO"),
    (re.compile(r"\bSB6_[A-Z0-9_]+\b"), "Legacy A6xx SB6_* definition"),
    (re.compile(r"\bPC_CCU_(FLUSH|INVALIDATE|RESOLVE)[A-Z0-9_]*\b"), "Legacy A6xx PC_CCU_* event"),
]

HANDWRITTEN_REG_PATTERNS = [
    re.compile(r"#define\s+(?:M2A_)?REG_[A-Z0-9_]+\s+0x[0-9a-fA-F]+"),
    re.compile(r"\bm2a_cs_pkt4\s*\([^,]+,\s*0x[0-9a-fA-F]+"),
    re.compile(r"\bm2a_cs_write_reg(?:64)?\s*\([^,]+,\s*0x[0-9a-fA-F]+"),
]


def verify_generated_header(xml_dir: str, gen_header: str) -> list:
    errors = []
    if not os.path.isfile(gen_header):
        return [f"missing generated header: {gen_header}"]

    pm4 = gen_regs.collect_pm4_data(ET.parse(os.path.join(xml_dir, "adreno_pm4.xml")).getroot())
    a7 = gen_regs.collect_a6xx_data(ET.parse(os.path.join(xml_dir, "a6xx.xml")).getroot())

    with open(gen_header, "r", encoding="utf-8") as f:
        text = f.read()

    # Check banned identifiers do not appear in code tokens of generated header
    for line_no, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if stripped.startswith("/*") or stripped.startswith("*"):
            continue
        for pat, desc in BANNED_PATTERNS:
            m = pat.search(line)
            if m:
                errors.append(f"{gen_header}:{line_no}: banned token '{m.group(0)}' ({desc})")

    # Verify every M2A_REG_A7XX_ macro value matches XML
    reg_re = re.compile(r"^#define\s+M2A_REG_A7XX_([A-Z0-9_]+)\s+(0x[0-9a-fA-F]+|\d+)u?\s*$")
    enum_re = re.compile(r"^\s*M2A_([A-Z0-9_]+)\s*=\s*(0x[0-9a-fA-F]+|\d+)u?\s*,\s*$")

    checked_count = 0
    for line_no, line in enumerate(text.splitlines(), 1):
        m = reg_re.match(line)
        if m:
            name, val_str = m.group(1), m.group(2)
            val = int(val_str, 0)
            if name in a7["regs32"]:
                expected = a7["regs32"][name][0]
            elif name in a7["regs64"]:
                expected = a7["regs64"][name][0]
            elif name.endswith("_LO") and name[:-3] in a7["regs64"]:
                expected = a7["regs64"][name[:-3]][0]
            elif name.endswith("_HI") and name[:-3] in a7["regs64"]:
                expected = a7["regs64"][name[:-3]][0] + 1
            elif name.endswith("_BASE") and name[:-5] in a7["arrays"]:
                expected = a7["arrays"][name[:-5]][0]
            elif name.endswith("_STRIDE") and name[:-7] in a7["arrays"]:
                expected = a7["arrays"][name[:-7]][1]
            elif name.endswith("_LENGTH") and name[:-7] in a7["arrays"]:
                expected = a7["arrays"][name[:-7]][2]
            else:
                errors.append(f"{gen_header}:{line_no}: unknown register macro M2A_REG_A7XX_{name}")
                continue
            if val != expected:
                errors.append(
                    f"{gen_header}:{line_no}: M2A_REG_A7XX_{name}=0x{val:x} != XML 0x{expected:x}"
                )
            checked_count += 1
            continue

        m = enum_re.match(line)
        if m:
            name, val_str = m.group(1), m.group(2)
            val = int(val_str, 0)
            if name.startswith("VGT_"):
                raw = name[4:]
                if raw not in pm4["vgt_events"]:
                    errors.append(f"{gen_header}:{line_no}: unknown vgt_event_type {raw}")
                elif pm4["vgt_events"][raw][0] != val:
                    errors.append(
                        f"{gen_header}:{line_no}: {name}={val} != XML {pm4['vgt_events'][raw][0]}"
                    )
            elif name in pm4["opcodes"]:
                if pm4["opcodes"][name][0] != val:
                    errors.append(
                        f"{gen_header}:{line_no}: {name}={val} != XML {pm4['opcodes'][name][0]}"
                    )
            elif name in pm4["cp_threads"]:
                if pm4["cp_threads"][name][0] != val:
                    errors.append(
                        f"{gen_header}:{line_no}: {name}={val} != XML {pm4['cp_threads'][name][0]}"
                    )
            elif name in pm4["ev7_src"]:
                if pm4["ev7_src"][name][0] != val:
                    errors.append(
                        f"{gen_header}:{line_no}: {name}={val} != XML {pm4['ev7_src'][name][0]}"
                    )
            elif name in pm4["ev7_dst"]:
                if pm4["ev7_dst"][name][0] != val:
                    errors.append(
                        f"{gen_header}:{line_no}: {name}={val} != XML {pm4['ev7_dst'][name][0]}"
                    )
            elif name in a7["bindless_desc_sizes"]:
                if a7["bindless_desc_sizes"][name][0] != val:
                    errors.append(
                        f"{gen_header}:{line_no}: {name}={val} != XML {a7['bindless_desc_sizes'][name][0]}"
                    )
            else:
                errors.append(f"{gen_header}:{line_no}: unknown enum value M2A_{name}")
            checked_count += 1

    if checked_count < 50:
        errors.append(f"too few generated constants verified ({checked_count})")

    return errors


def strip_comments(text: str) -> str:
    # Remove /* ... */ and // ... comments while preserving line count
    def repl(match: re.Match) -> str:
        s = match.group(0)
        return "\n" * s.count("\n")

    text = re.sub(r"/\*.*?\*/", repl, text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def scan_source_trees(repo_root: str) -> list:
    errors = []
    scan_dirs = [
        os.path.join(repo_root, "src", "hw"),
        os.path.join(repo_root, "src", "transport"),
    ]
    for sdir in scan_dirs:
        if not os.path.isdir(sdir):
            continue
        for root, _, files in os.walk(sdir):
            for fname in sorted(files):
                if not fname.endswith((".c", ".h")):
                    continue
                if fname == "a7xx_regs.gen.h":
                    continue
                fpath = os.path.join(root, fname)
                with open(fpath, "r", encoding="utf-8", errors="replace") as f:
                    cleaned = strip_comments(f.read())
                for line_no, line in enumerate(cleaned.splitlines(), 1):
                    for pat, desc in BANNED_PATTERNS:
                        m = pat.search(line)
                        if m:
                            errors.append(f"{fpath}:{line_no}: banned '{m.group(0)}' ({desc})")
                    if os.path.join("src", "hw", "a7xx") in fpath:
                        for pat in HANDWRITTEN_REG_PATTERNS:
                            m = pat.search(line)
                            if m:
                                errors.append(
                                    f"{fpath}:{line_no}: handwritten hex register offset '{m.group(0)}'"
                                )
    return errors


def main() -> int:
    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
    parser = argparse.ArgumentParser(description="Verify Gen7 register compliance against Mesa XMLs.")
    parser.add_argument(
        "--xml-dir",
        default=os.path.join(repo_root, "third_party", "mesa-headers"),
    )
    parser.add_argument(
        "--gen-header",
        default=os.path.join(repo_root, "src", "hw", "a7xx", "a7xx_regs.gen.h"),
    )
    parser.add_argument("--repo-root", default=repo_root)
    args = parser.parse_args()

    errors = []
    errors.extend(verify_generated_header(args.xml_dir, args.gen_header))
    errors.extend(scan_source_trees(args.repo_root))

    if errors:
        for e in errors:
            print(f"check_a7xx ERROR: {e}", file=sys.stderr)
        return 1
    print("check_a7xx: PASS (Mesa 25.0.7 A7XX XML verified, zero legacy A6xx or raw hex offsets)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
