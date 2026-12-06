#!/usr/bin/env python3
"""Per-version leak-free Markdown report generator for metal2adreno differential evaluation.

Consumes:
  1. Function-constant compiler sweep TSV (from `m2a_air_sweep --fc-sweep`)
  2. Differential binary pack JSON summary (from `tools/m2a_diff_eval.py`)
  3. Scenario metadata (`tests/tier2_render/scenarios.json`)
  4. Git commit SHA

Emits:
  - `docs/reports/<os>-<gpu>.md` (one isolated file per OS + GPU target)
  - Cleanly updates the index table in `docs/reports/README.md`

Pure Python 3 standard library only.
"""

from __future__ import annotations

import argparse
from collections import defaultdict
from datetime import datetime, timezone
import json
import os
import re
import subprocess
import sys
from typing import Any, Dict, List, Optional, Sequence, Tuple


INDEX_START_MARKER = "<!-- REPORT_INDEX_START -->"
INDEX_END_MARKER = "<!-- REPORT_INDEX_END -->"

_SAFE_SLUG_RE = re.compile(r"[^A-Za-z0-9._-]+")
_IPV4_RE = re.compile(r"\b(?:25[0-5]|2[0-4]\d|1?\d?\d)(?:\.(?:25[0-5]|2[0-4]\d|1?\d?\d)){3}\b")
_URL_SCHEME_RE = re.compile(r"\b[a-zA-Z][a-zA-Z0-9+.-]*://[^\s)>\"]+")
_USER_HOME_RE = re.compile(r"(?:^|[\s'\"(=:])/(?:home|Users)/[^\s'\"<>]+")


def sanitize_slug(value: str) -> str:
    """Convert an OS or GPU label into a safe filename slug."""
    cleaned = _SAFE_SLUG_RE.sub("-", value.strip()).strip(".-_")
    if not cleaned:
        raise ValueError(f"label {value!r} produced empty filename slug")
    return cleaned


def sanitize_path_value(raw_path: str) -> str:
    """Strip directory prefixes from paths so host directories never leak into reports."""
    norm = raw_path.replace("\\", "/").strip()
    if not norm:
        return "-"
    return os.path.basename(norm) or norm


def sanitize_text(text: str) -> str:
    """Redact potential host paths, URLs, or IPv4 addresses from free-form diagnostic strings."""
    out = _URL_SCHEME_RE.sub("<redacted-url>", text)
    out = _USER_HOME_RE.sub(
        lambda m: (m.group(0)[0] if m.group(0)[0] != "/" else "") + os.path.basename(m.group(0)),
        out,
    )
    out = _IPV4_RE.sub("<redacted-ip>", out)
    return out.replace("|", "\\|").replace("\n", " ").strip()


def find_hygiene_violations(text: str) -> List[str]:
    """Return any generic leak patterns (IPv4, URL scheme, user home path) found in text."""
    hits: List[str] = []
    for label, pat in (
        ("ipv4", _IPV4_RE),
        ("url", _URL_SCHEME_RE),
        ("user_home_path", _USER_HOME_RE),
    ):
        for m in pat.finditer(text):
            hits.append(f"{label}:{m.group(0).strip()}")
    return hits


def resolve_commit_sha(repo_root: str, explicit_commit: Optional[str]) -> str:
    """Return explicit commit or resolve short HEAD SHA via git."""
    if explicit_commit:
        return sanitize_slug(explicit_commit)
    try:
        out = subprocess.check_output(
            ["git", "-C", repo_root, "rev-parse", "--short", "HEAD"],
            stderr=subprocess.DEVNULL,
            text=True,
        ).strip()
        return out or "unknown"
    except Exception:
        return "unknown"


def _parse_kv_fields(fields: Sequence[str]) -> Dict[str, str]:
    kv: Dict[str, str] = {}
    for field in fields:
        if "=" in field:
            k, v = field.split("=", 1)
            kv[k.strip()] = v.strip()
    return kv


def parse_sweep_tsv(path: Optional[str]) -> Dict[str, Any]:
    """Parse `m2a_air_sweep --fc-sweep` TSV output into structured summary + tables."""
    summary: Dict[str, Any] = {
        "present": False,
        "funcs": 0,
        "non_tile_self": 0,
        "variants": 0,
        "pass": 0,
        "fail": 0,
        "elapsed_ms": 0.0,
        "skip_counts": {},
        "by_file": [],
        "failures": [],
        "func_rows": [],
    }
    if not path or not os.path.isfile(path):
        return summary

    summary["present"] = True
    skip_counts: Dict[str, int] = defaultdict(int)
    file_stats: Dict[str, Dict[str, int]] = defaultdict(
        lambda: {"funcs": 0, "variants": 0, "pass": 0, "fail": 0, "skipped": 0}
    )
    func_rows: List[Dict[str, Any]] = []
    fail_rows: List[Dict[str, Any]] = []
    fc_total_seen = False

    with open(path, "r", encoding="utf-8", errors="replace") as fp:
        for raw_line in fp:
            line = raw_line.rstrip("\r\n")
            if not line:
                continue
            parts = line.split("\t")
            tag = parts[0]
            kv = _parse_kv_fields(parts[1:])

            if tag == "FC_FUNC":
                name = kv.get("name", "unknown")
                status = kv.get("status", "unknown")
                fname = sanitize_path_value(kv.get("file", "unknown"))
                variants = int(kv.get("variants", "0") or 0)
                passed = int(kv.get("pass", "0") or 0)
                failed = int(kv.get("fail", "0") or 0)
                nfc = int(kv.get("nfc", "0") or 0)
                mode = kv.get("mode", "-")
                container = kv.get("container", "-")

                row = {
                    "name": name,
                    "container": container,
                    "status": status,
                    "nfc": nfc,
                    "mode": mode,
                    "variants": variants,
                    "pass": passed,
                    "fail": failed,
                    "file": fname,
                }
                func_rows.append(row)

                fs = file_stats[fname]
                fs["funcs"] += 1
                fs["variants"] += variants
                fs["pass"] += passed
                fs["fail"] += failed
                if status.startswith("skip_"):
                    skip_counts[status] += 1
                    fs["skipped"] += 1
                elif status == "reader_fail":
                    skip_counts["reader_fail"] += 1

            elif tag == "FC_FAIL":
                fail_rows.append(
                    {
                        "name": kv.get("name", "unknown"),
                        "variant": kv.get("variant", "0"),
                        "error": sanitize_text(kv.get("error", "")),
                    }
                )

            elif tag == "FC_TOTAL":
                fc_total_seen = True
                summary["funcs"] = int(kv.get("funcs", "0") or 0)
                summary["non_tile_self"] = int(kv.get("non_tile_self", "0") or 0)
                summary["variants"] = int(kv.get("variants", "0") or 0)
                summary["pass"] = int(kv.get("pass", "0") or 0)
                summary["fail"] = int(kv.get("fail", "0") or 0)
                summary["elapsed_ms"] = float(kv.get("elapsed_ms", "0") or 0.0)

            elif tag == "FUNC":
                # Also support standard non-FC sweep lines gracefully
                fname = sanitize_path_value(kv.get("file", "unknown"))
                ir3_ok = kv.get("ir3", "skip") == "ok"
                fs = file_stats[fname]
                fs["funcs"] += 1
                fs["variants"] += 1
                if ir3_ok:
                    fs["pass"] += 1
                else:
                    fs["fail"] += 1
                    fail_rows.append(
                        {
                            "name": kv.get("name", "unknown"),
                            "variant": "0",
                            "error": sanitize_text(kv.get("error", kv.get("ir3", "fail"))),
                        }
                    )

    if not fc_total_seen:
        summary["funcs"] = sum(f["funcs"] for f in file_stats.values())
        summary["variants"] = sum(f["variants"] for f in file_stats.values())
        summary["pass"] = sum(f["pass"] for f in file_stats.values())
        summary["fail"] = sum(f["fail"] for f in file_stats.values())
        summary["non_tile_self"] = sum(
            1 for r in func_rows if not str(r["status"]).startswith("skip_") and r["status"] != "reader_fail"
        )

    summary["skip_counts"] = dict(sorted(skip_counts.items()))
    summary["by_file"] = [
        {"file": fn, **vals} for fn, vals in sorted(file_stats.items(), key=lambda kv: kv[0])
    ]
    summary["failures"] = fail_rows
    summary["func_rows"] = func_rows
    return summary


def load_diff_json(path: Optional[str]) -> Dict[str, Any]:
    """Load diff summary JSON generated by m2a_diff_eval.py."""
    if not path or not os.path.isfile(path):
        return {
            "present": False,
            "summary": {
                "total": 0,
                "pass": 0,
                "exact": 0,
                "fail": 0,
                "skip": 0,
                "int_max_abs_diff": 0,
                "float_max_ulp": 0,
                "max_abs_u8": 0,
                "min_psnr_db": 99.0,
                "min_ssim": 1.0,
                "elapsed_ms": 0.0,
            },
            "thresholds": {},
            "cases": [],
            "failures": [],
        }
    with open(path, "r", encoding="utf-8") as fp:
        data = json.load(fp)
    data["present"] = True
    return data


def load_scenarios(path: Optional[str]) -> Dict[str, Any]:
    """Load tests/tier2_render/scenarios.json metadata."""
    if not path or not os.path.isfile(path):
        return {"schema": "unknown", "scenarios": [], "by_id": {}}
    with open(path, "r", encoding="utf-8") as fp:
        data = json.load(fp)
    by_id = {
        s["id"]: s for s in data.get("scenarios", []) if isinstance(s, dict) and "id" in s
    }
    return {
        "schema": data.get("schema", "unknown"),
        "gpu_device": data.get("gpu_device", "Apple Silicon"),
        "metal_std": data.get("metal_std", "-"),
        "scenarios": data.get("scenarios", []),
        "by_id": by_id,
    }


def _overall_status(sweep: Dict[str, Any], diff: Dict[str, Any]) -> str:
    sweep_fail = sweep["present"] and sweep["fail"] > 0
    ds = diff.get("summary", {})
    diff_fail = diff["present"] and (ds.get("fail", 0) > 0 or ds.get("skip", 0) > 0)
    if not sweep["present"] and not diff["present"]:
        return "NO_DATA"
    if sweep_fail or diff_fail:
        return "FAIL"
    return "PASS"


def _format_case_metric(case: Dict[str, Any]) -> str:
    fmt = case.get("out_format", "")
    if case.get("exact"):
        return "exact (0 diff)"
    if fmt == "RGBA8":
        return (
            f"u8={case.get('max_abs_u8', 0)}, "
            f"PSNR={case.get('psnr_db', 0.0):.2f} dB, "
            f"SSIM={case.get('ssim', 1.0):.5f}"
        )
    if fmt == "U32_F32":
        return (
            f"int_max={case.get('int_max_abs_diff', 0)}, "
            f"ulp={case.get('float_max_ulp', 0)}"
        )
    return f"raw_u8={case.get('max_abs_u8', 0)}"


def render_report_markdown(
    *,
    os_label: str,
    gpu_label: str,
    commit_sha: str,
    sweep: Dict[str, Any],
    diff: Dict[str, Any],
    scenarios: Dict[str, Any],
    timestamp_utc: Optional[str] = None,
) -> str:
    """Render a clean, leak-free Markdown report for `<os>-<gpu>.md`."""
    ts = timestamp_utc or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    status = _overall_status(sweep, diff)
    ds = diff.get("summary", {})

    lines: List[str] = [
        f"# Differential Evaluation Report: `{os_label}` / `{gpu_label}`",
        "",
        "| Field | Value |",
        "| :--- | :--- |",
        f"| **Target OS** | `{os_label}` |",
        f"| **Target GPU** | `{gpu_label}` |",
        f"| **Commit** | `{commit_sha}` |",
        f"| **Generated (UTC)** | `{ts}` |",
        f"| **Scenarios Schema** | `{scenarios.get('schema', 'unknown')}` |",
        f"| **Overall Status** | **{status}** |",
        "",
        "---",
        "",
        "## 1. Executive Summary",
        "",
        "| Suite | Total | Pass | Exact | Fail | Skip | Key Metrics |",
        "| :--- | :---: | :---: | :---: | :---: | :---: | :--- |",
    ]

    if sweep["present"]:
        lines.append(
            f"| **AIR FC Sweep** | {sweep['variants']} | {sweep['pass']} | - | "
            f"{sweep['fail']} | {sum(sweep['skip_counts'].values())} | "
            f"funcs={sweep['funcs']}, self={sweep['non_tile_self']}, "
            f"elapsed={sweep['elapsed_ms']:.1f} ms |"
        )
    else:
        lines.append("| **AIR FC Sweep** | - | - | - | - | - | not provided |")

    if diff["present"]:
        lines.append(
            f"| **Tier 2 Diff Pack** | {ds.get('total', 0)} | {ds.get('pass', 0)} | "
            f"{ds.get('exact', 0)} | {ds.get('fail', 0)} | {ds.get('skip', 0)} | "
            f"max_u8={ds.get('max_abs_u8', 0)}, max_ulp={ds.get('float_max_ulp', 0)}, "
            f"min_psnr={ds.get('min_psnr_db', 99.0):.2f} dB, min_ssim={ds.get('min_ssim', 1.0):.5f} |"
        )
    else:
        lines.append("| **Tier 2 Diff Pack** | - | - | - | - | - | not provided |")

    lines.extend(["", "---", "", "## 2. Function-Constant Compiler Sweep", ""])

    if not sweep["present"]:
        lines.append("_No sweep `.tsv` input provided._")
    else:
        lines.append(
            f"- **Functions scanned**: `{sweep['funcs']}` "
            f"(self-contained non-tile: `{sweep['non_tile_self']}`)"
        )
        lines.append(
            f"- **FC variants**: `{sweep['variants']}` total — "
            f"`{sweep['pass']}` pass, `{sweep['fail']}` fail"
        )
        if sweep["skip_counts"]:
            skips_str = ", ".join(f"`{k}`={v}" for k, v in sweep["skip_counts"].items())
            lines.append(f"- **Skips**: {skips_str}")
        else:
            lines.append("- **Skips**: none")

        if sweep["by_file"]:
            lines.extend(
                [
                    "",
                    "### 2.1 Per-Metallib Breakdown",
                    "",
                    "| Metallib | Functions | Variants | Pass | Fail | Skipped |",
                    "| :--- | :---: | :---: | :---: | :---: | :---: |",
                ]
            )
            for row in sweep["by_file"]:
                lines.append(
                    f"| `{row['file']}` | {row['funcs']} | {row['variants']} | "
                    f"{row['pass']} | {row['fail']} | {row['skipped']} |"
                )

        if sweep["failures"]:
            lines.extend(
                [
                    "",
                    "### 2.2 Sweep Failures",
                    "",
                    "| Function | Variant | Error |",
                    "| :--- | :---: | :--- |",
                ]
            )
            for f in sweep["failures"][:50]:
                lines.append(f"| `{f['name']}` | `{f['variant']}` | `{f['error']}` |")
            if len(sweep["failures"]) > 50:
                lines.append(f"\n_({len(sweep['failures']) - 50} additional failures omitted)_")

    lines.extend(["", "---", "", "## 3. Tier 2 Cross-Platform Render & Compute Diff", ""])

    if not diff["present"]:
        lines.append("_No diff summary `.json` input provided._")
    else:
        thresh = diff.get("thresholds", {})
        lines.append(
            f"- **Thresholds**: `max_u8 <= {thresh.get('max_u8', 1)}`, "
            f"`max_ulp <= {thresh.get('max_ulp', 4)}`, "
            f"`min_ssim >= {thresh.get('min_ssim', 0.99)}`"
        )
        lines.append(
            f"- **Packs**: `{sanitize_path_value(str(diff.get('mac_pack', 'mac_golden.pack')))}` "
            f"vs `{sanitize_path_value(str(diff.get('android_pack', 'android_out.pack')))}`"
        )

        cases: List[Dict[str, Any]] = diff.get("cases", [])
        scen_by_id: Dict[str, Any] = scenarios.get("by_id", {})
        if cases:
            # Show all non-FC10 cases, all failures/non-exact cases, and first 12 FC10 cases
            # if the pack is large, keeping the report crisp while preserving full coverage stats.
            shown: List[Dict[str, Any]] = []
            fc_shown = 0
            for c in cases:
                cid = str(c.get("case_id", ""))
                is_fc = cid.startswith("fc10_")
                if not is_fc or not c.get("passed") or not c.get("exact") or fc_shown < 12:
                    shown.append(c)
                    if is_fc and c.get("passed") and c.get("exact"):
                        fc_shown += 1

            lines.extend(
                [
                    "",
                    "### 3.1 Scenario Results",
                    "",
                    "| Case ID | Kind / Format | Size | Metallib | Status | Metrics |",
                    "| :--- | :--- | :---: | :--- | :---: | :--- |",
                ]
            )
            for c in shown:
                cid = str(c.get("case_id", ""))
                smeta = scen_by_id.get(cid, {})
                kind_str = str(smeta.get("format") or c.get("out_format") or "-")
                metallib = sanitize_path_value(str(smeta.get("metallib", "-")))
                dims = f"{c.get('width', 0)}x{c.get('height', 0)}"
                lines.append(
                    f"| `{cid}` | `{kind_str}` | {dims} | `{metallib}` | "
                    f"**{c.get('status', '-')}** | {_format_case_metric(c)} |"
                )
            omitted = len(cases) - len(shown)
            if omitted > 0:
                lines.append(
                    f"\n_({omitted} additional exact-match `fc10_*` cases omitted from table; "
                    f"all {len(cases)} cases are included in summary counts.)_"
                )

    lines.extend(["", "---", "", "## 4. Failures & Single-Case Replay Commands", ""])
    failures = diff.get("failures", [])
    if not failures:
        lines.append("All evaluated diff cases passed with 0 failures.")
    else:
        for f in failures[:50]:
            cid = f.get("case_id", "unknown")
            lines.append(f"### `{cid}` ({f.get('status', 'FAIL')})")
            lines.append(f"- **Detail**: `{sanitize_text(str(f.get('detail', '')))}`")
            if f.get("first_mismatch"):
                lines.append(f"- **First Mismatch**: `{json.dumps(f['first_mismatch'], sort_keys=True)}`")
            if f.get("replay_cmd"):
                lines.append("")
                lines.append("```bash")
                lines.append(sanitize_text(str(f["replay_cmd"])))
                lines.append("```")
            lines.append("")

    lines.extend(["", "---", "", "[Back to Reports Index](README.md)", ""])
    return "\n".join(lines)


def _default_readme_skeleton() -> str:
    return (
        "# Differential Evaluation Reports\n\n"
        "Per-version differential evaluation reports are stored as isolated files "
        "(`docs/reports/<os>-<gpu>.md`) so independent OS/GPU baselines never conflict in git.\n\n"
        "## Index\n\n"
        f"{INDEX_START_MARKER}\n"
        "| OS | GPU | Commit | Sweep (Pass/Total) | Diff (Pass/Total) | Worst Metrics | Status | Report |\n"
        "| :--- | :--- | :---: | :---: | :---: | :--- | :---: | :--- |\n"
        f"{INDEX_END_MARKER}\n"
    )


def update_reports_index(
    index_path: str,
    *,
    os_label: str,
    gpu_label: str,
    commit_sha: str,
    sweep: Dict[str, Any],
    diff: Dict[str, Any],
    report_filename: str,
) -> str:
    """Idempotently insert or update a single OS+GPU row in docs/reports/README.md."""
    if os.path.isfile(index_path):
        with open(index_path, "r", encoding="utf-8") as fp:
            content = fp.read()
    else:
        content = _default_readme_skeleton()

    if INDEX_START_MARKER not in content or INDEX_END_MARKER not in content:
        content = content.rstrip() + "\n\n" + _default_readme_skeleton()

    pre, rest = content.split(INDEX_START_MARKER, 1)
    block, post = rest.split(INDEX_END_MARKER, 1)

    header_line = "| OS | GPU | Commit | Sweep (Pass/Total) | Diff (Pass/Total) | Worst Metrics | Status | Report |"
    sep_line = "| :--- | :--- | :---: | :---: | :---: | :--- | :---: | :--- |"

    rows_by_file: Dict[str, str] = {}
    for line in block.splitlines():
        s = line.strip()
        if not s.startswith("|"):
            continue
        cols = [c.strip() for c in s.strip("|").split("|")]
        if len(cols) < 8:
            continue
        if cols[0] in ("OS", ":---", "---") or cols[0].startswith(":--") or cols[0].startswith("---"):
            continue
        # Extract report filename from markdown link `[name](name)`
        m = re.search(r"\(([^)]+)\)", cols[7])
        key = m.group(1) if m else cols[7]
        rows_by_file[key] = s

    ds = diff.get("summary", {})
    sweep_str = f"{sweep['pass']}/{sweep['variants']}" if sweep["present"] else "-"
    diff_str = f"{ds.get('pass', 0)}/{ds.get('total', 0)}" if diff["present"] else "-"
    if diff["present"]:
        worst_str = (
            f"u8={ds.get('max_abs_u8', 0)}, ulp={ds.get('float_max_ulp', 0)}, "
            f"PSNR={ds.get('min_psnr_db', 99.0):.2f} dB, SSIM={ds.get('min_ssim', 1.0):.5f}"
        )
    else:
        worst_str = "-"
    status = _overall_status(sweep, diff)
    new_row = (
        f"| `{os_label}` | `{gpu_label}` | `{commit_sha}` | {sweep_str} | "
        f"{diff_str} | {worst_str} | **{status}** | [{report_filename}]({report_filename}) |"
    )
    rows_by_file[report_filename] = new_row

    sorted_rows = [rows_by_file[k] for k in sorted(rows_by_file.keys())]
    new_block = "\n".join([header_line, sep_line, *sorted_rows])
    updated = f"{pre}{INDEX_START_MARKER}\n{new_block}\n{INDEX_END_MARKER}{post}"

    parent = os.path.dirname(os.path.abspath(index_path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(index_path, "w", encoding="utf-8") as fp:
        fp.write(updated)
    return updated


def generate_report(
    *,
    sweep_tsv: Optional[str],
    diff_json: Optional[str],
    scenarios_json: Optional[str],
    os_label: str,
    gpu_label: str,
    commit_sha: Optional[str] = None,
    reports_dir: Optional[str] = None,
    index_path: Optional[str] = None,
    strict_hygiene: bool = True,
) -> Tuple[str, str]:
    """Generate `<os>-<gpu>.md` and update `README.md`. Returns (report_path, index_path)."""
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_dir = reports_dir or os.path.join(repo_root, "docs", "reports")
    idx_path = index_path or os.path.join(out_dir, "README.md")
    scen_path = scenarios_json or os.path.join(repo_root, "tests", "tier2_render", "scenarios.json")

    os_slug = sanitize_slug(os_label)
    gpu_slug = sanitize_slug(gpu_label)
    report_filename = f"{os_slug}-{gpu_slug}.md"
    report_path = os.path.join(out_dir, report_filename)

    sha = resolve_commit_sha(repo_root, commit_sha)
    sweep = parse_sweep_tsv(sweep_tsv)
    diff = load_diff_json(diff_json)
    scenarios = load_scenarios(scen_path)

    report_md = render_report_markdown(
        os_label=os_slug,
        gpu_label=gpu_slug,
        commit_sha=sha,
        sweep=sweep,
        diff=diff,
        scenarios=scenarios,
    )

    if strict_hygiene:
        violations = find_hygiene_violations(report_md)
        if violations:
            raise ValueError(f"hygiene violations in generated report: {violations}")

    os.makedirs(out_dir, exist_ok=True)
    with open(report_path, "w", encoding="utf-8") as fp:
        fp.write(report_md)

    updated_index = update_reports_index(
        idx_path,
        os_label=os_slug,
        gpu_label=gpu_slug,
        commit_sha=sha,
        sweep=sweep,
        diff=diff,
        report_filename=report_filename,
    )

    if strict_hygiene:
        idx_violations = find_hygiene_violations(updated_index)
        if idx_violations:
            raise ValueError(f"hygiene violations in updated index: {idx_violations}")

    return report_path, idx_path


def build_arg_parser() -> argparse.ArgumentParser:
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    p = argparse.ArgumentParser(
        description="Generate leak-free per-version Markdown differential evaluation reports"
    )
    p.add_argument("--sweep-tsv", default=None, help="Path to m2a_air_sweep --fc-sweep TSV output")
    p.add_argument("--diff-json", default=None, help="Path to m2a_diff_eval.py --json-out file")
    p.add_argument(
        "--scenarios",
        default=os.path.join(repo_root, "tests", "tier2_render", "scenarios.json"),
        help="Path to tests/tier2_render/scenarios.json",
    )
    p.add_argument("--os-label", required=True, help="OS label (e.g. ios27.0.1, ios27.1)")
    p.add_argument("--gpu-label", required=True, help="GPU label (e.g. adreno750)")
    p.add_argument("--commit", default=None, help="Git commit SHA (default: git rev-parse --short HEAD)")
    p.add_argument(
        "--reports-dir",
        default=os.path.join(repo_root, "docs", "reports"),
        help="Directory to write <os>-<gpu>.md reports",
    )
    p.add_argument(
        "--index",
        default=None,
        help="Index markdown path (default: <reports-dir>/README.md)",
    )
    p.add_argument(
        "--no-strict-hygiene",
        action="store_true",
        help="Disable leak-hygiene pre-write validation",
    )
    return p


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    if not args.sweep_tsv and not args.diff_json:
        parser.error("at least one of --sweep-tsv or --diff-json must be provided")

    report_path, idx_path = generate_report(
        sweep_tsv=args.sweep_tsv,
        diff_json=args.diff_json,
        scenarios_json=args.scenarios,
        os_label=args.os_label,
        gpu_label=args.gpu_label,
        commit_sha=args.commit,
        reports_dir=args.reports_dir,
        index_path=args.index,
        strict_hygiene=not args.no_strict_hygiene,
    )
    print(f"WROTE_REPORT {report_path}")
    print(f"UPDATED_INDEX {idx_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
