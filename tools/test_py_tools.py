#!/usr/bin/env python3
"""Offline unit tests for m2a_diff_eval.py, m2a_report_gen.py, and docs/reports/README.md.

Uses synthetic binary .pack files (matching m2a_diff_pack_fmt.h), synthetic .tsv
sweep outputs, and synthetic diff JSON summaries. Never invokes ssh or adb.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import re
import struct
import sys
import tempfile
import unittest
from unittest import mock

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(TOOLS_DIR)
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

import m2a_diff_eval as de  # noqa: E402
import m2a_pack_builder as pb  # noqa: E402
import m2a_report_gen as rg  # noqa: E402
import m2a_trace_replay as tr  # noqa: E402


def _make_rgba8_pattern(width: int, height: int) -> bytearray:
    buf = bytearray(width * height * 4)
    for y in range(height):
        for x in range(width):
            off = (y * width + x) * 4
            buf[off + 0] = (x * 3 + y) & 0xFF
            buf[off + 1] = (y * 5 + 17) & 0xFF
            buf[off + 2] = ((x ^ y) * 7) & 0xFF
            buf[off + 3] = 255
    return buf


def _make_u32_f32_pattern(count: int) -> bytearray:
    buf = bytearray()
    for i in range(count):
        buf.extend(struct.pack("<If", i * 17 + 3, float(i) * 0.25 + 1.0))
    return buf


class TestBinaryPackAndComparator(unittest.TestCase):
    def test_struct_sizes_match_c_abi(self) -> None:
        self.assertEqual(de.OUT_HDR_STRUCT.size, 40)
        self.assertEqual(de.OUT_ENTRY_STRUCT.size, 104)
        self.assertEqual(de.PACK_HDR_STRUCT.size, 72)
        self.assertEqual(de.MSPEC_HDR_STRUCT.size, 64)

    def test_exact_match_and_1lsb_pass(self) -> None:
        w, h = 64, 64
        img_exact = bytes(_make_rgba8_pattern(w, h))
        img_1lsb = bytearray(_make_rgba8_pattern(w, h))
        # Modify several pixels by +1 / -1 LSB
        for px in (0, 127, 1024, w * h - 1):
            off = px * 4
            img_1lsb[off] = min(255, img_1lsb[off] + 1)

        u32f32_mac = bytes(_make_u32_f32_pattern(128))
        u32f32_and = bytearray(u32f32_mac)
        # Bump element 7 float32 by +1 ULP (exact u32 preserved)
        old_u, old_bits = struct.unpack_from("<II", u32f32_and, 7 * 8)
        struct.pack_into("<II", u32f32_and, 7 * 8, old_u, old_bits + 1)

        raw_data = bytes(range(256))

        with tempfile.TemporaryDirectory() as tmp:
            mac_pack = os.path.join(tmp, "mac_golden.pack")
            and_pack = os.path.join(tmp, "android_out.pack")

            de.write_out_pack(
                mac_pack,
                [
                    ("C02", de.M2A_PACK_OUT_RGBA8, w, h, img_exact, 0, 1000),
                    ("C04", de.M2A_PACK_OUT_RGBA8, w, h, img_exact, 0, 2000),
                    ("C01", de.M2A_PACK_OUT_U32_F32, 128, 1, u32f32_mac, 0, 1500),
                    ("RAW_EXACT", de.M2A_PACK_OUT_RAW_BYTES, 256, 1, raw_data, 0, 500),
                ],
            )
            de.write_out_pack(
                and_pack,
                [
                    ("C02", de.M2A_PACK_OUT_RGBA8, w, h, img_exact, 0, 1100),
                    ("C04", de.M2A_PACK_OUT_RGBA8, w, h, bytes(img_1lsb), 0, 2200),
                    ("C01", de.M2A_PACK_OUT_U32_F32, 128, 1, bytes(u32f32_and), 0, 1600),
                    ("RAW_EXACT", de.M2A_PACK_OUT_RAW_BYTES, 256, 1, raw_data, 0, 600),
                ],
            )

            for executor in ("thread", "process"):
                res = de.compare_packs(
                    mac_pack,
                    and_pack,
                    max_u8=1,
                    max_ulp=4,
                    jobs=2,
                    executor_kind=executor,
                )
                s = res["summary"]
                self.assertEqual(s["total"], 4)
                self.assertEqual(s["pass"], 4)
                self.assertEqual(s["exact"], 2)
                self.assertEqual(s["fail"], 0)
                self.assertEqual(s["skip"], 0)
                self.assertEqual(s["max_abs_u8"], 1)
                self.assertEqual(s["int_max_abs_diff"], 0)
                self.assertEqual(s["float_max_ulp"], 1)

                by_id = {c["case_id"]: c for c in res["cases"]}
                self.assertEqual(by_id["C02"]["status"], "EXACT")
                self.assertEqual(by_id["C04"]["status"], "PASS")
                self.assertEqual(by_id["C04"]["max_abs_u8"], 1)
                self.assertGreater(by_id["C04"]["psnr_db"], 50.0)
                self.assertGreater(by_id["C04"]["ssim"], 0.999)
                self.assertEqual(by_id["C01"]["status"], "PASS")
                self.assertEqual(by_id["C01"]["float_max_ulp"], 1)
                self.assertEqual(by_id["RAW_EXACT"]["status"], "EXACT")

    def test_stage1_fast_scan_all_record_types(self) -> None:
        a_bytes = bytes([10, 20, 30, 40])
        b_bytes = bytes([10, 20, 35, 40])
        self.assertEqual(de.stage1_fast_scan(memoryview(a_bytes), memoryview(a_bytes), "byte"), (True, 0.0))
        self.assertEqual(de.stage1_fast_scan(memoryview(a_bytes), memoryview(b_bytes), "rgba8"), (False, 5.0))

        u_a = struct.pack("<2I", 100, 200)
        u_b = struct.pack("<2I", 100, 212)
        self.assertEqual(de.stage1_fast_scan(memoryview(u_a), memoryview(u_b), "uint32"), (False, 12.0))

        f_a = struct.pack("<2f", 1.5, 2.0)
        f_b = struct.pack("<2f", 1.5, 2.25)
        exact, delta = de.stage1_fast_scan(memoryview(f_a), memoryview(f_b), "float32")
        self.assertFalse(exact)
        self.assertAlmostEqual(delta, 0.25, places=6)

    def test_deliberate_mismatch_pinpoints_xyc_and_prints_replay_cmd(self) -> None:
        w, h = 64, 64
        mac_img = bytes(_make_rgba8_pattern(w, h))
        and_img = bytearray(mac_img)
        target_x, target_y, target_c = 17, 9, 2  # Blue channel
        byte_idx = (target_y * w + target_x) * 4 + target_c
        and_img[byte_idx] = (and_img[byte_idx] + 40) % 256

        u32_mac = bytes(_make_u32_f32_pattern(32))
        u32_and = bytearray(u32_mac)
        struct.pack_into("<I", u32_and, 5 * 8, 999999)

        raw_mac = bytes([1, 2, 3, 4, 5, 6, 7, 8])
        raw_and = bytes([1, 2, 3, 50, 5, 6, 7, 8])

        scenarios_path = os.path.join(REPO_ROOT, "tests", "tier2_render", "scenarios.json")

        with tempfile.TemporaryDirectory() as tmp:
            mac_pack = os.path.join(tmp, "mac_golden.pack")
            and_pack = os.path.join(tmp, "android_out.pack")
            json_out = os.path.join(tmp, "diff_summary.json")

            de.write_out_pack(
                mac_pack,
                [
                    ("fc10_frag_07", de.M2A_PACK_OUT_RGBA8, w, h, mac_img, 0, 500),
                    ("C01", de.M2A_PACK_OUT_U32_F32, 32, 1, u32_mac, 0, 500),
                    ("RAW_MISM", de.M2A_PACK_OUT_RAW_BYTES, 8, 1, raw_mac, 0, 100),
                ],
            )
            de.write_out_pack(
                and_pack,
                [
                    ("fc10_frag_07", de.M2A_PACK_OUT_RGBA8, w, h, bytes(and_img), 0, 700),
                    ("C01", de.M2A_PACK_OUT_U32_F32, 32, 1, bytes(u32_and), 0, 700),
                    ("RAW_MISM", de.M2A_PACK_OUT_RAW_BYTES, 8, 1, raw_and, 0, 100),
                ],
            )

            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = de.main(
                    [
                        "--stage",
                        "compare",
                        "--mac-pack",
                        mac_pack,
                        "--android-pack",
                        and_pack,
                        "--scenarios",
                        scenarios_path,
                        "--json-out",
                        json_out,
                        "--os-label",
                        "ios27.0.1",
                        "--gpu-label",
                        "adreno750",
                    ]
                )
            self.assertEqual(rc, 1)
            stdout_text = buf.getvalue()
            self.assertIn("(x=17, y=9, c=2[B])", stdout_text)
            self.assertIn("REPLAY: python3 -B tools/m2a_diff_eval.py", stdout_text)
            self.assertIn("--mode fixed --case-id fc10_frag_07", stdout_text)
            self.assertIn("--func fs_fc10_frag", stdout_text)

            with open(json_out, "r", encoding="utf-8") as fp:
                summary = json.load(fp)
            self.assertEqual(summary["summary"]["fail"], 3)
            by_id = {c["case_id"]: c for c in summary["cases"]}

            fm_rgba = by_id["fc10_frag_07"]["first_mismatch"]
            self.assertEqual((fm_rgba["x"], fm_rgba["y"], fm_rgba["c"]), (17, 9, 2))
            self.assertEqual(fm_rgba["channel"], "B")
            self.assertIn("--fc ", by_id["fc10_frag_07"]["replay_cmd"])

            fm_u32 = by_id["C01"]["first_mismatch"]
            self.assertEqual(fm_u32["element_index"], 5)
            self.assertEqual(fm_u32["field"], "u32")

            fm_raw = by_id["RAW_MISM"]["first_mismatch"]
            self.assertEqual(fm_raw["element_index"], 3)

    def test_invalid_pack_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bad_pack = os.path.join(tmp, "bad.pack")
            with open(bad_pack, "wb") as fp:
                fp.write(b"BAD!" + b"\x00" * 60)
            with self.assertRaises(de.PackFormatError):
                with de.OutPackReader(bad_pack):
                    pass


class TestCliParsingAndEnumeration(unittest.TestCase):
    def test_mode_auto_and_fixed_cli_parsing(self) -> None:
        parser = de.build_arg_parser()
        args_auto = parser.parse_args(
            [
                "--stage",
                "pack",
                "--mode",
                "auto",
                "--max-combos",
                "32",
                "--seed",
                "999",
                "--os-label",
                "ios27.1",
                "--gpu-label",
                "adreno750",
            ]
        )
        de.validate_args(args_auto, parser)
        self.assertEqual(args_auto.mode, "auto")
        self.assertEqual(args_auto.max_combos, 32)
        self.assertEqual(args_auto.seed, 999)

        args_fixed = parser.parse_args(
            [
                "--stage",
                "compare",
                "--mode",
                "fixed",
                "--func",
                "fs_fc10_frag",
                "--fc",
                "0=1,1=0,2=3",
                "--case-id",
                "fc10_frag_01",
            ]
        )
        de.validate_args(args_fixed, parser)
        self.assertEqual(args_fixed.mode, "fixed")
        self.assertEqual(args_fixed.func, "fs_fc10_frag")
        self.assertEqual(de.parse_fc_overrides(args_fixed.fc), {0: 1, 1: 0, 2: 3})

        # Fixed mode without case-id, func, or fc must fail validation
        args_bad = parser.parse_args(["--mode", "fixed"])
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                de.validate_args(args_bad, parser)

    def test_env_fallback_and_dry_run_all_stages(self) -> None:
        with mock.patch.dict(
            os.environ,
            {"M2A_MAC_HOST": "mac-build-box", "M2A_ADB_SERIAL": "EMU00001"},
        ):
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = de.main(
                    [
                        "--stage",
                        "all",
                        "--dry-run",
                        "--mode",
                        "auto",
                        "--max-combos",
                        "16",
                        "--seed",
                        "42",
                        "--os-label",
                        "ios27.1",
                        "--gpu-label",
                        "adreno750",
                    ]
                )
            self.assertEqual(rc, 0)
            out = buf.getvalue()
            self.assertIn("[DRY-RUN]", out)
            self.assertIn("mac-build-box", out)
            self.assertIn("EMU00001", out)

    def test_enumerate_fc_combos_determinism(self) -> None:
        schema = [
            {"index": 0, "type": "bool", "default": False},
            {"index": 1, "type": "bool", "default": False},
            {"index": 2, "type": "uint", "default": 0, "candidates": [0, 1, 2, 3]},
            {"index": 3, "type": "float", "default": 0.5},
        ]
        c1 = de.enumerate_fc_combos(schema, max_combos=12, seed=77)
        c2 = de.enumerate_fc_combos(schema, max_combos=12, seed=77)
        c3 = de.enumerate_fc_combos(schema, max_combos=12, seed=88)
        self.assertEqual(c1, c2)
        self.assertEqual(len(c1), 12)
        self.assertEqual(c1[0], {0: False, 1: False, 2: 0, 3: 0.5})
        self.assertNotEqual(c1, c3)


class TestReportGeneratorAndHygiene(unittest.TestCase):
    def test_report_gen_index_update_links_and_hygiene(self) -> None:
        scenarios_path = os.path.join(REPO_ROOT, "tests", "tier2_render", "scenarios.json")
        with tempfile.TemporaryDirectory() as tmp:
            # Deliberately put a synthetic path prefix in TSV file= to verify basename stripping
            fake_prefix = os.path.join(os.path.sep, "tmp", "corpus_build", "shaders")
            tsv_path = os.path.join(tmp, "sweep.tsv")
            with open(tsv_path, "w", encoding="utf-8") as fp:
                fp.write(
                    f"FILE\tpath={fake_prefix}/fc10_super.metallib\tslice=0\tkind=thin_mtlb\tver=3.2\tnfuncs=2\n"
                    f"FC_FUNC\tname=fc10_compute\tcontainer=kernel\tstatus=ok\tnfc=10\tmode=adaptive\tvariants=16\tpass=16\tfail=0\tfile={fake_prefix}/fc10_super.metallib\tslice=0\n"
                    f"FC_FUNC\tname=fs_fc10_frag\tcontainer=fragment\tstatus=fail\tnfc=10\tmode=adaptive\tvariants=16\tpass=15\tfail=1\tfile={fake_prefix}/fc10_super.metallib\tslice=0\n"
                    "FC_FAIL\tname=fs_fc10_frag\tvariant=7\terror=ir3 compile failed\n"
                    f"FC_FUNC\tname=tile_helper\tcontainer=fragment\tstatus=skip_tile\tnfc=0\tvariants=0\tpass=0\tfail=0\tfile={fake_prefix}/c12.metallib\tslice=0\n"
                    "FC_TOTAL\tfuncs=3\tnon_tile_self=2\tvariants=32\tpass=31\tfail=1\telapsed_ms=123.4\n"
                )

            diff_json_path = os.path.join(tmp, "diff_summary.json")
            diff_payload = {
                "schema": "m2a.diff_eval.v1",
                "timestamp_utc": "2026-12-04T00:00:00Z",
                "os_label": "ios27.0.1",
                "gpu_label": "adreno750",
                "mac_pack": "mac_golden.pack",
                "android_pack": "android_out.pack",
                "thresholds": {"max_u8": 1, "max_ulp": 4, "min_ssim": 0.99},
                "summary": {
                    "total": 2,
                    "pass": 1,
                    "exact": 1,
                    "fail": 1,
                    "skip": 0,
                    "int_max_abs_diff": 0,
                    "float_max_ulp": 0,
                    "max_abs_u8": 15,
                    "min_psnr_db": 34.5,
                    "min_ssim": 0.96,
                    "elapsed_ms": 12.5,
                },
                "cases": [
                    {
                        "case_id": "C02",
                        "status": "EXACT",
                        "passed": True,
                        "exact": True,
                        "out_format": "RGBA8",
                        "width": 128,
                        "height": 128,
                        "max_abs_u8": 0,
                        "psnr_db": 99.0,
                        "ssim": 1.0,
                    },
                    {
                        "case_id": "fc10_frag_07",
                        "status": "FAIL",
                        "passed": False,
                        "exact": False,
                        "out_format": "RGBA8",
                        "width": 64,
                        "height": 64,
                        "max_abs_u8": 15,
                        "psnr_db": 34.5,
                        "ssim": 0.96,
                        "first_mismatch": {"x": 12, "y": 4, "c": 1, "channel": "G", "expected": 100, "actual": 115},
                        "replay_cmd": "python3 -B tools/m2a_diff_eval.py --stage all --mode fixed --case-id fc10_frag_07",
                        "detail": "max_u8=15 psnr=34.50 ssim=0.96000",
                    },
                ],
                "failures": [
                    {
                        "case_id": "fc10_frag_07",
                        "status": "FAIL",
                        "first_mismatch": {"x": 12, "y": 4, "c": 1, "channel": "G", "expected": 100, "actual": 115},
                        "replay_cmd": "python3 -B tools/m2a_diff_eval.py --stage all --mode fixed --case-id fc10_frag_07",
                        "detail": "max_u8=15 psnr=34.50 ssim=0.96000",
                    }
                ],
            }
            with open(diff_json_path, "w", encoding="utf-8") as fp:
                json.dump(diff_payload, fp)

            reports_dir = os.path.join(tmp, "reports")
            rep1, idx_path = rg.generate_report(
                sweep_tsv=tsv_path,
                diff_json=diff_json_path,
                scenarios_json=scenarios_path,
                os_label="ios27.0.1",
                gpu_label="adreno750",
                commit_sha="abc1234",
                reports_dir=reports_dir,
            )
            self.assertTrue(os.path.isfile(rep1))
            self.assertTrue(os.path.isfile(idx_path))

            # Update same OS+GPU idempotently, then add second OS version
            rg.generate_report(
                sweep_tsv=tsv_path,
                diff_json=diff_json_path,
                scenarios_json=scenarios_path,
                os_label="ios27.0.1",
                gpu_label="adreno750",
                commit_sha="def5678",
                reports_dir=reports_dir,
            )
            rep2, _ = rg.generate_report(
                sweep_tsv=tsv_path,
                diff_json=diff_json_path,
                scenarios_json=scenarios_path,
                os_label="ios27.1",
                gpu_label="adreno750",
                commit_sha="def5678",
                reports_dir=reports_dir,
            )
            self.assertTrue(os.path.isfile(rep2))

            with open(rep1, "r", encoding="utf-8") as fp:
                rep1_md = fp.read()
            self.assertNotIn("corpus_build", rep1_md)
            self.assertIn("fc10_super.metallib", rep1_md)
            self.assertIn("`def5678`", rep1_md)
            self.assertEqual(rg.find_hygiene_violations(rep1_md), [])

            with open(idx_path, "r", encoding="utf-8") as fp:
                idx_md = fp.read()
            self.assertEqual(idx_md.count("ios27.0.1-adreno750.md"), 2)  # [text](link) once per row
            self.assertEqual(idx_md.count("ios27.1-adreno750.md"), 2)
            self.assertEqual(rg.find_hygiene_violations(idx_md), [])

            # Verify all local markdown links in generated temp reports resolve
            link_re = re.compile(r"\[[^\]]+\]\(([^)]+)\)")
            for md_file in (rep1, rep2, idx_path):
                with open(md_file, "r", encoding="utf-8") as fp:
                    text = fp.read()
                for target in link_re.findall(text):
                    if target.startswith("#"):
                        continue
                    resolved = os.path.normpath(os.path.join(os.path.dirname(md_file), target))
                    self.assertTrue(os.path.exists(resolved), f"broken link {target} in {md_file}")

    def test_strict_hygiene_blocks_leaks(self) -> None:
        leaky_ip = ".".join(["10", "20", "30", "40"])
        hits = rg.find_hygiene_violations(f"host={leaky_ip}")
        self.assertTrue(any(h.startswith("ipv4:") for h in hits))

        leaky_url = "https" + "://example.invalid/test"
        hits_u = rg.find_hygiene_violations(f"url={leaky_url}")
        self.assertTrue(any(h.startswith("url:") for h in hits_u))

    def test_repo_docs_reports_readme_links_and_hygiene(self) -> None:
        readme_path = os.path.join(REPO_ROOT, "docs", "reports", "README.md")
        self.assertTrue(os.path.isfile(readme_path))
        with open(readme_path, "r", encoding="utf-8") as fp:
            text = fp.read()

        self.assertEqual(rg.find_hygiene_violations(text), [])
        self.assertIn(rg.INDEX_START_MARKER, text)
        self.assertIn(rg.INDEX_END_MARKER, text)

        link_re = re.compile(r"\[[^\]]+\]\(([^)]+)\)")
        for target in link_re.findall(text):
            if target.startswith("#"):
                continue
            resolved = os.path.normpath(os.path.join(os.path.dirname(readme_path), target))
            self.assertTrue(os.path.exists(resolved), f"broken link {target} in docs/reports/README.md")


class TestPackBuilderAndCompileCli(unittest.TestCase):
    def test_pack_and_mspec_struct_sizes_match_c_abi(self) -> None:
        self.assertEqual(pb.PACK_IO_STRUCT.size, 8)
        self.assertEqual(pb.PACK_PREFETCH_STRUCT.size, 12)
        self.assertEqual(pb.PACK_SHADER_STRUCT.size, 1552)
        self.assertEqual(pb.PACK_SAMPLER_STRUCT.size, 12)
        self.assertEqual(pb.PACK_TEX_STRUCT.size, 88)
        self.assertEqual(pb.PACK_BUF_STRUCT.size, 16)
        self.assertEqual(pb.PACK_BIND_STRUCT.size, 36)
        self.assertEqual(pb.PACK_DRAW_STRUCT.size, 1332)
        self.assertEqual(pb.PACK_PASS_STRUCT.size, 5416)
        self.assertEqual(pb.PACK_CASE_STRUCT.size, 12108)
        self.assertEqual(pb.PACK_HDR_STRUCT.size, 72)
        self.assertEqual(pb.MSPEC_FC_STRUCT.size, 32)
        self.assertEqual(pb.MSPEC_CASE_STRUCT.size, 3704)
        self.assertEqual(pb.MSPEC_HDR_STRUCT.size, 64)

    def test_pack_builder_and_mspec_builder_roundtrip(self) -> None:
        builder = pb.PackBuilder()
        tex_idx = builder.add_tex2d(4, 4, 1, pb.M2A_FMT_RGBA8_UNORM, b"\xAA" * (4 * 4 * 4))
        buf_idx = builder.add_buffer(b"\x11\x22\x33\x44" * 16)
        sh_cs = builder.add_shader_raw(
            pb.make_synthetic_shader_struct("cs_test", pb.M2A_PACK_STAGE_COMPUTE, 128),
            b"\x01" * 128,
        )
        sh_vs = builder.add_shader_raw(
            pb.make_synthetic_shader_struct("vs_test", pb.M2A_PACK_STAGE_VERTEX, 128),
            b"\x02" * 128,
        )
        sh_fs = builder.add_shader_raw(
            pb.make_synthetic_shader_struct("fs_test", pb.M2A_PACK_STAGE_FRAGMENT, 256),
            b"\x03" * 256,
        )
        builder.add_case(
            pb.pack_compute_case(
                "SYN_CS",
                pb.M2A_PACK_OUT_RAW_BYTES,
                64,
                1,
                64,
                sh_cs,
                (8, 1, 1),
                (1, 1, 1),
                [pb.pack_bind(pb.M2A_PACK_BIND_IBO_RW, 0, 0, buf_idx, 4, 1)],
            )
        )
        dr = pb.pack_draw(
            sh_vs,
            sh_fs,
            32,
            32,
            vertex_or_index_count=3,
            fs_binds=[pb.pack_bind(pb.M2A_PACK_BIND_TEX_2D, 1, 0, tex_idx)],
        )
        p0 = pb.pack_pass(32, 32, pb.M2A_FMT_RGBA8_UNORM, (0.1, 0.2, 0.3, 1.0), draws=[dr])
        builder.add_case(pb.pack_render_case("SYN_GFX", 32, 32, [p0]))

        mspec = pb.MspecBuilder()
        mspec.add_case(
            "SYN_GFX",
            "Test.metallib",
            "fs_test",
            pb.M2A_PACK_CASE_RENDER,
            pb.M2A_PACK_OUT_RGBA8,
            32,
            32,
            32 * 32 * 4,
            vs_metallib_name="passthru_vs.metallib",
            vs_fn_name="vs_p2_00",
            fcs=[(0, pb.M2A_MFC_BOOL, 1, 0, 1), (1, pb.M2A_MFC_FLOAT, 0x3F000000, 0, 1)],
            binds=[pb.pack_bind(pb.M2A_PACK_BIND_TEX_2D, 1, 0, tex_idx)],
            vertex_count=3,
            clear_color=(0.1, 0.2, 0.3, 1.0),
        )

        with tempfile.TemporaryDirectory() as tmp:
            pack_path = os.path.join(tmp, "shaders.pack")
            mspec_path = os.path.join(tmp, "mspec.pack")
            total_p = builder.write(pack_path)
            total_m = mspec.write(builder, mspec_path, payload_limit=128)

            self.assertEqual(os.path.getsize(pack_path), total_p)
            self.assertEqual(os.path.getsize(mspec_path), total_m)

            info_p = pb.dump_pack_summary(pack_path)
            self.assertEqual(info_p["kind"], "M2AP")
            self.assertEqual(info_p["num_shaders"], 3)
            self.assertEqual(info_p["num_textures"], 1)
            self.assertEqual(info_p["num_buffers"], 1)
            self.assertEqual(info_p["num_cases"], 2)
            self.assertEqual([c["id"] for c in info_p["cases"]], ["SYN_CS", "SYN_GFX"])

            info_m = pb.dump_pack_summary(mspec_path)
            self.assertEqual(info_m["kind"], "M2AS")
            self.assertEqual(info_m["num_cases"], 1)

    def test_part1_builder_and_fixed_filter_with_mock_cli(self) -> None:
        def fake_compile(_cli: str, shaders: list) -> tuple:
            blobs = []
            metas = []
            for item in shaders:
                lbl = item["label"]
                st = pb.M2A_PACK_STAGE_COMPUTE if "compute" in lbl or "c01" in lbl else (
                    pb.M2A_PACK_STAGE_VERTEX if lbl.startswith("vs_") else pb.M2A_PACK_STAGE_FRAGMENT
                )
                blobs.append((pb.make_synthetic_shader_struct(lbl, st, 128), b"\x00" * 128))
                metas.append({"label": lbl, "ok": True, "compiled": True, "stage": "compute"})
            return blobs, metas

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(
            pb, "compile_manifest", side_effect=fake_compile
        ):
            out_all = os.path.join(tmp, "p1_4.pack")
            res_all = pb.build_part1_pack("fake_cli", tmp, out_all, fc10_count=4)
            self.assertEqual(res_all["cases"], 14 + 8)
            self.assertEqual(res_all["shaders"], 20 + 8)
            self.assertEqual(res_all["textures"], 5)
            self.assertEqual(res_all["buffers"], 20)

            out_fixed_base = os.path.join(tmp, "p1_c02.pack")
            res_c02 = pb.build_part1_pack("fake_cli", tmp, out_fixed_base, case_id_filter="C02")
            self.assertEqual(res_c02["cases"], 1)
            self.assertEqual([c["id"] for c in pb.dump_pack_summary(out_fixed_base)["cases"]], ["C02"])

            out_fixed_fc = os.path.join(tmp, "p1_fc02.pack")
            res_fc = pb.build_part1_pack(
                "fake_cli",
                tmp,
                out_fixed_fc,
                case_id_filter="fc10_frag_02",
                fc_overrides={0: 1, 2: 3},
            )
            self.assertEqual(res_fc["cases"], 1)
            self.assertEqual(
                [c["id"] for c in pb.dump_pack_summary(out_fixed_fc)["cases"]],
                ["fc10_frag_02"],
            )

    def test_part2_skip_vs_emit_and_builder(self) -> None:
        self.assertEqual(pb.p2_skip_reason({"stage": "vertex"}), "vertex")
        self.assertEqual(
            pb.p2_skip_reason({"stage": "fragment", "air_ok": False, "air_error": "imageblock unsupported"}),
            "tile",
        )
        self.assertEqual(
            pb.p2_skip_reason({"stage": "compute", "air_ok": True, "has_global": True, "resources": []}),
            "raw_pointer",
        )
        self.assertEqual(
            pb.p2_skip_reason(
                {
                    "stage": "fragment",
                    "air_ok": True,
                    "has_global": False,
                    "has_uint_rt": False,
                    "num_render_targets": 1,
                    "fbfetch_targets": 0,
                    "has_rt0": True,
                    "has_rt1": False,
                    "resources": [{"kind": "image", "argbuf_set": pb.U32_MAX}],
                }
            ),
            "fs_rw_image",
        )
        self.assertIsNone(
            pb.p2_skip_reason(
                {
                    "stage": "fragment",
                    "air_ok": True,
                    "has_global": False,
                    "has_uint_rt": False,
                    "num_render_targets": 1,
                    "fbfetch_targets": 0,
                    "has_rt0": True,
                    "has_rt1": False,
                    "resources": [{"kind": "texture", "type_name": "texture2d<float>", "argbuf_set": pb.U32_MAX}],
                }
            )
        )

        qc_insp = {
            "functions": [
                {
                    "name": "fs_quad",
                    "stage": "fragment",
                    "air_ok": True,
                    "has_global": False,
                    "has_uint_rt": False,
                    "num_render_targets": 1,
                    "fbfetch_targets": 0,
                    "has_rt0": True,
                    "has_rt1": False,
                    "fcs": [{"index": 0, "mfc_type": pb.M2A_MFC_BOOL}],
                    "varyings": [
                        {"name": "uv", "comps": 2, "is_half": False, "is_nopersp": False, "is_flat": False},
                        {"name": "mask_size", "comps": 1, "is_half": True, "is_nopersp": False, "is_flat": True},
                    ],
                    "resources": [
                        {"kind": "texture", "index": 0, "size": 0, "type_name": "texture2d<float>", "argbuf_set": pb.U32_MAX},
                        {"kind": "sampler", "index": 0, "inline_sampler": True, "sampler": {"mag": 1, "min": 1, "mip": 0, "addr_s": 1, "addr_t": 1, "pixel_coord": True}, "argbuf_set": pb.U32_MAX},
                    ],
                }
            ]
        }
        rb_insp = {
            "functions": [
                {
                    "name": "cs_fill",
                    "stage": "compute",
                    "air_ok": True,
                    "has_global": False,
                    "has_loop": False,
                    "num_ssbos": 1,
                    "has_threadgroup_arg": False,
                    "fcs": [],
                    "varyings": [],
                    "resources": [
                        {"kind": "constant_buffer", "index": 0, "size": 16, "argbuf_set": pb.U32_MAX},
                        {"kind": "device_buffer", "index": 1, "size": 256, "ir_write": True, "name": "destination", "argbuf_set": pb.U32_MAX},
                    ],
                }
            ]
        }
        sigs = pb.collect_part2_sigs([qc_insp, rb_insp])
        self.assertEqual(len(sigs), 1)
        src = pb.emit_part2_vs_source(sigs)
        self.assertIn("struct P2Out_00", src)
        self.assertIn("vertex P2Out_00 vs_p2_00", src)
        self.assertIn("half mask_size [[flat]];", src)
        self.assertIn("o.mask_size = half(32.0f);", src)

        def fake_inspect(_cli: str, path: str) -> dict:
            return qc_insp if "qc" in os.path.basename(path) else rb_insp

        def fake_compile(_cli: str, shaders: list) -> tuple:
            blobs, metas = [], []
            for item in shaders:
                lbl = item["label"]
                if lbl.startswith("vs_p2_"):
                    blobs.append((pb.make_synthetic_shader_struct(lbl, pb.M2A_PACK_STAGE_VERTEX, 128), b"\x01" * 128))
                    metas.append({"label": lbl, "ok": True, "compiled": True, "stage": "vertex"})
                elif "fs_quad" in lbl:
                    blobs.append((pb.make_synthetic_shader_struct(lbl, pb.M2A_PACK_STAGE_FRAGMENT, 128), b"\x02" * 128))
                    m = dict(qc_insp["functions"][0])
                    m.update({"label": lbl, "ok": True, "compiled": True})
                    metas.append(m)
                else:
                    blobs.append((pb.make_synthetic_shader_struct(lbl, pb.M2A_PACK_STAGE_COMPUTE, 128), b"\x03" * 128))
                    m = dict(rb_insp["functions"][0])
                    m.update({"label": lbl, "ok": True, "compiled": True})
                    metas.append(m)
            return blobs, metas

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(
            pb, "inspect_metallib", side_effect=fake_inspect
        ), mock.patch.object(pb, "compile_manifest", side_effect=fake_compile):
            out_sh = os.path.join(tmp, "p2_shaders.pack")
            out_ms = os.path.join(tmp, "p2_mspec.pack")
            res = pb.build_part2_pack(
                "fake_cli",
                os.path.join(tmp, "qc.metallib"),
                os.path.join(tmp, "rb.metallib"),
                os.path.join(tmp, "passthru_vs.metallib"),
                out_sh,
                out_ms,
            )
            # 1 FC on fs_quad -> 2 variants + 1 compute case = 3 cases
            self.assertEqual(res["counts"]["cases"], 3)
            self.assertEqual(pb.dump_pack_summary(out_sh)["num_cases"], 3)
            self.assertEqual(pb.dump_pack_summary(out_ms)["num_cases"], 3)

    def test_diff_eval_stage_pack_uses_pack_builder(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            with mock.patch.object(pb, "find_compile_cli", return_value="/tmp/m2a_compile_cli"), mock.patch.object(
                pb, "build_part1_pack", return_value={"cases": 1}
            ) as mock_build:
                rc = de.main(
                    [
                        "--stage",
                        "pack",
                        "--mode",
                        "fixed",
                        "--case-id",
                        "fc10_frag_03",
                        "--fc",
                        "0=1,2=3",
                        "--out-dir",
                        tmp,
                        "--build-dir",
                        tmp,
                        "--metallib-dir",
                        tmp,
                    ]
                )
                self.assertEqual(rc, 0)
                mock_build.assert_called_once()
                _, kwargs = mock_build.call_args
                self.assertEqual(kwargs["fc10_count"], 1)
                self.assertEqual(kwargs["case_id_filter"], "fc10_frag_03")
                self.assertEqual(kwargs["fc_overrides"], {0: 1, 2: 3})
                self.assertTrue(os.path.isfile(os.path.join(tmp, "fixed_case.json")))

    def test_real_compile_cli_if_available(self) -> None:
        cli_cand = None
        for bdir in (os.path.join(REPO_ROOT, "build-asan"), os.path.join(REPO_ROOT, "build-tsan")):
            cand = os.path.join(bdir, "m2a_compile_cli")
            if os.path.isfile(cand):
                cli_cand = cand
                break
        c01_lib = os.path.join(
            os.path.dirname(os.path.dirname(REPO_ROOT)), "goldens", "metallibs", "c01_compute.metallib"
        )
        if not cli_cand or not os.path.isfile(c01_lib):
            self.skipTest("m2a_compile_cli or cached c01_compute.metallib not present")

        insp = pb.inspect_metallib(cli_cand, c01_lib)
        self.assertGreaterEqual(insp["num_functions"], 1)
        fn_names = [f["name"] for f in insp["functions"]]
        self.assertIn("c01_compute", fn_names)

        blobs, metas = pb.compile_manifest(
            cli_cand,
            [{"label": "c01_compute", "metallib": c01_lib, "fn": "c01_compute", "fcs": []}],
        )
        self.assertEqual(len(blobs), 1)
        self.assertTrue(metas[0]["ok"] and metas[0]["compiled"])
        self.assertGreater(len(blobs[0][1]), 0)


class TestTraceReplay(unittest.TestCase):
    def test_binary_struct_sizes_match_c_abi(self) -> None:
        self.assertEqual(tr.TRACE_HDR_STRUCT.size, 192)
        self.assertEqual(tr.TRACE_SHADER_STRUCT.size, 3120)
        self.assertEqual(tr.TRACE_RP_STRUCT.size, 580)
        self.assertEqual(tr.TRACE_OP_STRUCT.size, 968)
        self.assertEqual(tr.TRACE_COLOR_ATTACH_STRUCT.size, 60)
        self.assertEqual(tr.TRACE_BUF_BIND_STRUCT.size, 24)
        self.assertEqual(tr.TRACE_TEX_BIND_STRUCT.size, 12)
        self.assertEqual(tr.TRACE_SAMP_BIND_STRUCT.size, 12)
        self.assertEqual(tr.TRACE_BUFFER_SNAP_STRUCT.size, 16)
        self.assertEqual(tr.TRACE_TEXTURE_DESC_STRUCT.size, 56)
        self.assertEqual(tr.TRACE_SAMPLER_DESC_STRUCT.size, 32)
        self.assertEqual(tr.M2AM_HDR_STRUCT.size, 25)
        self.assertEqual(tr.M2AM_SHADER_STRUCT.size, 18)
        self.assertEqual(tr.M2AM_RP_STRUCT.size, 42)
        self.assertEqual(tr.M2AM_OP_STRUCT.size, 108)

    def test_unwrap_fat_21_slice_cafebabe(self) -> None:
        # Build a synthetic 21-slice Apple Fat binary with MTLB inside slice 17
        mtlb = b"MTLB\x01\x00\x02\x00" + b"\xAB" * 24
        nslices = 21
        fat_hdr_sz = 8 + nslices * 20
        slices_off = (fat_hdr_sz + 15) & ~15
        buf = bytearray(slices_off + 20 * 32 + len(mtlb))
        struct.pack_into(">II", buf, 0, 0xCAFEBABE, nslices)
        cur = slices_off
        for i in range(nslices):
            sz = len(mtlb) if i == 17 else 16
            struct.pack_into(">5I", buf, 8 + i * 20, 0x0100000C, i, cur, sz, 4)
            if i == 17:
                buf[cur : cur + sz] = mtlb
            else:
                buf[cur : cur + sz] = b"DUMY" * 4
            cur += sz
        unwrapped = tr.unwrap_metallib_bytes(bytes(buf))
        self.assertEqual(unwrapped, mtlb)
        self.assertEqual(tr.unwrap_metallib_bytes(mtlb), mtlb)
        self.assertIsNone(tr.unwrap_metallib_bytes(b"NOPE"))

    def test_parse_interleaved_gpu_trace_log_and_decode_m2am(self) -> None:
        import base64
        import zlib

        # Synthetic valid M2AM payload: 1 proc, 1 shader, 1 tex, 1 samp, 1 RP, 1 OP
        proc = b"SpringBoard"
        fn_name = b"plane__vertex"
        lib_path = b"/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib"
        meta = bytearray()
        meta += tr.M2AM_HDR_STRUCT.pack(
            tr.M2A_CB_TRACE_META_MAGIC, 1, 0, 42, 1, 1, 1, 1, 1, 0, len(proc)
        )
        meta += proc
        meta += tr.M2AM_SHADER_STRUCT.pack(
            tr.M2A_PACK_STAGE_VERTEX, 4, 0, 0, 0, 4, 16, 0, 0, 0, 0, 0, len(fn_name), len(lib_path)
        )
        meta += fn_name + lib_path
        meta += tr.M2AM_TEX_STRUCT.pack(64, 64, 1, 7, 1, 1, 1, 0, 0, 0)
        meta += tr.M2AM_SAMP_STRUCT.pack(1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0)
        meta += tr.M2AM_RP_STRUCT.pack(
            706, 272, 1, 1, 2, 1, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 1,
            0, 0, 0, 0, 1, 0, 0, 0,
            1.0,
        )
        meta += tr.M2AM_RP_COLOR_STRUCT.pack(10, 0, 2, 1, 0, 0, 0, 0, 0, 0, 0.0, 0.0, 0.0, 1.0)
        meta += tr.M2AM_OP_STRUCT.pack(
            0, 0, 0, 0,
            0, 4, 1, 1, 0, 1, 0, 0,
            10, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
            0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 0, 0,
            0, 1, 6, 0, 0, 0, 0,
            0, 0.0, 0.0, 706.0, 272.0, 0.0, 1.0,
            0, 0, 706, 272,
        )
        meta += tr.M2AM_OP_BUF_STRUCT.pack(tr.M2A_TRACE_STAGE_VS, 0, 64, 0, 0)
        meta += tr.M2AM_OP_TEX_STRUCT.pack(tr.M2A_TRACE_STAGE_FS, 0, 0)
        meta += tr.M2AM_OP_SAMP_STRUCT.pack(tr.M2A_TRACE_STAGE_FS, 0, 0)

        payload = bytes(meta)
        crc = zlib.crc32(payload) & 0xFFFFFFFF

        # Split into 48-byte chunks and interleave with another CB + kernel prefixes
        chunks = [base64.b64encode(payload[i : i + 48]).decode("ascii") for i in range(0, len(payload), 48)]
        lines = [
            f"[ 12.345] m2a: M2A_GPU_TRACE_BEGIN cb=42 p=SpringBoard n={len(payload)} c={crc:08x}",
            "[ 12.346] m2a: M2A_GPU_TRACE_BEGIN cb=99 p=Other n=4 c=12345678",
        ]
        # Emit chunks out of order
        for idx in reversed(range(len(chunks))):
            line = f"[ 12.{400 + idx}] m2a: M2A_GPU_TRACE_CHUNK 42 {idx} {chunks[idx]}"
            payload_part = f"M2A_GPU_TRACE_CHUNK 42 {idx} {chunks[idx]}"
            self.assertLessEqual(len(payload_part), 112)
            lines.append(line)
        lines.append("[ 12.900] m2a: M2A_GPU_TRACE_END cb=42")
        lines.append("[ 12.901] m2a: M2A_GPU_TRACE_END cb=99")

        parsed = tr.parse_trace_blocks_from_log("\n".join(lines))
        self.assertEqual(len(parsed), 1)
        self.assertEqual(parsed[0]["cb_seq"], 42)
        self.assertEqual(parsed[0]["meta_bytes"], payload)

        spec = tr.decode_m2am_to_spec(payload)
        self.assertEqual(spec["proc_name"], "SpringBoard")
        self.assertEqual(len(spec["shaders"]), 1)
        self.assertEqual(spec["shaders"][0]["fn"], "plane__vertex")
        self.assertEqual(len(spec["rps"]), 1)
        self.assertEqual(spec["rps"][0]["width"], 706)
        self.assertEqual(spec["rps"][0]["colors"][0]["format"], 10)
        self.assertEqual(len(spec["rps"][0]["draws"]), 1)
        self.assertEqual(spec["rps"][0]["draws"][0]["vertex_count"], 6)

        # Bad CRC raises ValueError only when strict=True; default skips noisy blocks
        bad_log = "\n".join(lines).replace(f"c={crc:08x}", "c=deadbeef")
        with self.assertRaises(ValueError):
            tr.parse_trace_blocks_from_log(bad_log, strict=True)
        self.assertEqual(tr.parse_trace_blocks_from_log(bad_log), [])

    def test_parse_skips_dropped_chunk_and_bad_crc_keeps_valid(self) -> None:
        import base64
        import zlib
        from contextlib import redirect_stderr

        def make_meta(proc_str: str, cb_seq: int, w: int) -> bytes:
            p_b = proc_str.encode("utf-8")
            m = bytearray()
            m += tr.M2AM_HDR_STRUCT.pack(
                tr.M2A_CB_TRACE_META_MAGIC, 1, 0, cb_seq,
                0, 1, 0, 0, 0, 0, len(p_b),
            )
            m += p_b
            m += tr.M2AM_RP_STRUCT.pack(
                w, 64, 1, 1, 2, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 1, 0, 0, 0, 1.0,
            )
            return bytes(m)

        good_meta = make_meta("iconservicesagen", 113, 128)
        drop_meta = make_meta("iconservicesagen", 91, 256)
        good_chunks = [base64.b64encode(good_meta[i : i + 24]).decode("ascii") for i in range(0, len(good_meta), 24)]
        drop_chunks = [base64.b64encode(drop_meta[i : i + 24]).decode("ascii") for i in range(0, len(drop_meta), 24)]

        lines = [
            f"[ 10.000]: NT01_TU_PROF[162]: M2A_GPU_TRACE_BEGIN cb=91 p=iconservicesagen n={len(drop_meta)} c={zlib.crc32(drop_meta) & 0xFFFFFFFF:08x}",
            f"[ 10.001]: NT01_TU_PROF[162]: M2A_GPU_TRACE_CHUNK 91 0 {drop_chunks[0]}",
            # chunk 1 dropped by serial
            f"[ 10.003]: NT01_TU_PROF[162]: M2A_GPU_TRACE_CHUNK 91 2 {drop_chunks[2]}",
            "[ 10.004]: NT01_TU_PROF[162]: M2A_GPU_TRACE_END cb=91",
            f"[ 10.010]: NT01_TU_PROF[162]: M2A_GPU_TRACE_BEGIN cb=113 p=iconservicesagen n={len(good_meta)} c={zlib.crc32(good_meta) & 0xFFFFFFFF:08x}",
        ]
        for idx, ch in enumerate(good_chunks):
            lines.append(f"[ 10.{11 + idx:03d}]: NT01_TU_PROF[162]: M2A_GPU_TRACE_CHUNK 113 {idx} {ch}")
        lines.append("[ 10.020]: NT01_TU_PROF[162]: M2A_GPU_TRACE_END cb=113")

        err_buf = io.StringIO()
        with redirect_stderr(err_buf):
            parsed = tr.parse_trace_blocks_from_log("\n".join(lines))
        self.assertEqual(len(parsed), 1)
        self.assertEqual(parsed[0]["cb_seq"], 113)
        self.assertEqual(parsed[0]["meta_bytes"], good_meta)
        self.assertIn("Missing chunk indices", err_buf.getvalue())
        with self.assertRaises(ValueError):
            tr.parse_trace_blocks_from_log("\n".join(lines), strict=True)

    def test_parse_multi_proc_same_cb_seq_and_cli_list(self) -> None:
        import base64
        import zlib
        from contextlib import redirect_stdout
        import io
        def make_meta(proc_str: str, cb_seq: int, w: int) -> bytes:
            p_b = proc_str.encode("utf-8")
            m = bytearray()
            m += tr.M2AM_HDR_STRUCT.pack(
                tr.M2A_CB_TRACE_META_MAGIC, 1, 0, cb_seq,
                0, 1, 0, 0, 0, 0, len(p_b),
            )
            m += p_b
            m += tr.M2AM_RP_STRUCT.pack(
                w, 64, 1, 1, 2, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 1, 0, 0, 0, 1.0,
            )
            return bytes(m)

        p1 = make_meta("backboardd", 3, 1800)
        p2 = make_meta("com.apple.MapKit", 3, 684)
        c1 = base64.b64encode(p1).decode("ascii")
        c2 = base64.b64encode(p2).decode("ascii")
        # Interleaved processes with identical cb=3 plus concatenated NT01_TU_PROF prefix
        log_text = "\n".join([
            f"[  98.100]: NT01_TU_PROF[61]: M2A_GPU_TRACE_BEGIN cb=3 p=backboardd n={len(p1)} c={zlib.crc32(p1) & 0xFFFFFFFF:08x}",
            f"[  98.101]: NT01_TU_PROF[392]: M2A_GPU_TRACE_BEGIN cb=3 p=com.apple.MapKit n={len(p2)} c={zlib.crc32(p2) & 0xFFFFFFFF:08x}",
            f"[  98.102]: NT01_TU_PROF[61]: M2A_GPU_TRACE_CHUNK 3 0 {c1}",
            f"[  98.103]: NT01_TU_PROF[392]: M2A_GPU_TRACE_CHUNK 3 0 {c2}",
            "[  98.104]: NT01_TU_PROF[61]: M2A_GPU_TRACE_END cb=3NT01_TU_PROF[392]: M2A_GPU_TRACE_END cb=3",
        ])
        parsed = tr.parse_trace_blocks_from_log(log_text)
        self.assertEqual(len(parsed), 2)
        by_proc = {b["proc"]: b for b in parsed}
        self.assertIn("backboardd", by_proc)
        self.assertIn("com.apple.MapKit", by_proc)
        self.assertEqual(tr.decode_m2am_to_spec(by_proc["backboardd"]["meta_bytes"])["rps"][0]["width"], 1800)
        self.assertEqual(tr.decode_m2am_to_spec(by_proc["com.apple.MapKit"]["meta_bytes"])["rps"][0]["width"], 684)

        with tempfile.NamedTemporaryFile("w", suffix=".log", delete=False) as tf:
            tf.write(log_text)
            log_path = tf.name
        try:
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = tr.main(["--from-log", log_path, "--list", "--proc", "mapkit"])
            self.assertEqual(rc, 0)
            out = buf.getvalue()
            self.assertIn("com.apple.MapKit", out)
            self.assertNotIn("backboardd", out)
        finally:
            os.unlink(log_path)


if __name__ == "__main__":
    unittest.main(verbosity=2)
