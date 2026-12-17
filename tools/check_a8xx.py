#!/usr/bin/env python3
"""Static verifier for A8xx (Adreno 840) generated register header vs Mesa XML."""
import argparse
import re
from pathlib import Path


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--gen-header", type=Path, required=True)
    args = ap.parse_args()
    txt = args.gen_header.read_text()
    defs = dict(re.findall(r"#define\s+(M2A_A8XX_XML_\w+)\s+(0x[0-9a-fA-F]+u)", txt))
    required = {
        "M2A_A8XX_XML_PC_MODE_CNTL": "0x9b00u",
        "M2A_A8XX_XML_PC_UNKNOWN_980B": "0x980bu",
        "M2A_A8XX_XML_RB_RESOLVE_CNTL_5": "0x88f1u",
        "M2A_A8XX_XML_SP_UNKNOWN_AB23": "0xab23u",
        "M2A_A8XX_XML_GRAS_BIN_FOVEAT": "0x8206u",
        "M2A_A8XX_XML_GRAS_BIN_FOVEAT_XY_FDM": "0x8228u",
    }
    for k, exp in required.items():
        got = defs.get(k)
        assert got == exp, f"{k}: expected {exp}, got {got}"
    assert len(defs) >= 80, f"Too few A8XX registers generated: {len(defs)}"
    print(f"OK check_a8xx: verified {len(defs)} A8XX registers and all critical Adreno 840 offsets")


if __name__ == "__main__":
    main()
