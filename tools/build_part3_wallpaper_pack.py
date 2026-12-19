#!/usr/bin/env python3
"""Build Suite 3 offline differential pack targeting iOS 27.3 Honor Win defects:
- MercuryPosterExtension (celosia::fragmentShader, Vitra::Glare::*, fluidity::sdfFragmentShader)
- WeatherUI (weather_material_match_fragment, droplets_fragment, frost_fragment, aegir_*, compute_*)
- RenderBox primitive_*_fragment with valid non-zero _shader_state FC0 values.

Reuses M2AP/M2AS binary serialization and compilation helpers from m2a_pack_builder.py.
"""

from __future__ import annotations

import argparse
import os
import struct
import sys
import time
from typing import Any, Dict, List, Optional, Sequence, Tuple

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import m2a_pack_builder as mpb


TARGET_SPECS: List[Tuple[str, str, str, List[Dict[str, Any]]]] = [
    # (tag, metallib_alias_for_mac, fn_name, custom_variants)
    # MercuryPosterExtension
    ("merc", "MercuryPosterExtension.metallib", "celosia::fragmentShader", []),
    ("merc", "MercuryPosterExtension.metallib", "fluidity::sdfFragmentShader", []),
    ("merc", "MercuryPosterExtension.metallib", "Vitra::Glare::downsample", []),
    ("merc", "MercuryPosterExtension.metallib", "Vitra::Glare::upsample", []),
    ("merc", "MercuryPosterExtension.metallib", "Vitra::Glare::tint_threshold", []),
    ("merc", "MercuryPosterExtension.metallib", "Vitra::Glare::composite", []),
    # WeatherUI
    ("wx", "WeatherUI.metallib", "weather_material_match_fragment", []),
    ("wx", "WeatherUI.metallib", "droplets_fragment", []),
    ("wx", "WeatherUI.metallib", "frost_fragment", []),
    ("wx", "WeatherUI.metallib", "aegir_threshold_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_post_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_display_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_starfield_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_luna_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_gaseous_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_saturn_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_sprite_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_sprite_sun_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_star_fsh", []),
    ("wx", "WeatherUI.metallib", "aegir_locdot_fsh", []),
    ("wx", "WeatherUI.metallib", "compute_apl", []),
    ("wx", "WeatherUI.metallib", "compute_convert_xrsrgb_to_p3", []),
    ("wx", "WeatherUI.metallib", "compute_apply_dimming", []),
    # RenderBox valid-FC primitive_* (fc0 is uint4 passed as bits_lo, bits_hi)
    # bits_lo lower 32 = w0; bits_lo upper 32 = w1; bits_hi lower 32 = w2; bits_hi upper 32 = w3
    # w0: shape_type = (w0 >> 6) & 15; shape=1 (direct), shape=2 (SDF + fwidth)
    # w3: bit 0 = custom/blend flag
    ("rb", "RenderBox.metallib", "primitive_coverage_fragment", [
        {"suffix": "s1", "fc0_lo": (1 << 6), "fc0_hi": 0},
        {"suffix": "s2", "fc0_lo": (2 << 6), "fc0_hi": 0},
    ]),
    ("rb", "RenderBox.metallib", "primitive_color_fragment", [
        {"suffix": "s1", "fc0_lo": (1 << 6), "fc0_hi": 0},
        {"suffix": "s2", "fc0_lo": (2 << 6), "fc0_hi": 0},
        {"suffix": "s2b", "fc0_lo": (2 << 6) | (1 << 48), "fc0_hi": 1 << 32},
    ]),
    ("rb", "RenderBox.metallib", "primitive_gradient_fragment", [
        {"suffix": "s1", "fc0_lo": (1 << 6), "fc0_hi": 0},
        {"suffix": "s2", "fc0_lo": (2 << 6), "fc0_hi": 0},
    ]),
    ("rb", "RenderBox.metallib", "primitive_image_fragment", [
        {"suffix": "s1", "fc0_lo": (1 << 6), "fc0_hi": 0},
        {"suffix": "s2", "fc0_lo": (2 << 6), "fc0_hi": 0},
    ]),
    ("rb", "RenderBox.metallib", "primitive_image_fragment_depth", [
        {"suffix": "s1", "fc0_lo": (1 << 6), "fc0_hi": 0},
        {"suffix": "s2", "fc0_lo": (2 << 6), "fc0_hi": 0},
    ]),
]


def _load_inspections(
    compile_cli: str, merc_path: str, wx_path: str, rb_path: str
) -> Tuple[Dict[str, Dict[str, Any]], Dict[Tuple[str, str], Dict[str, Any]]]:
    lib_paths = {
        "MercuryPosterExtension.metallib": merc_path,
        "WeatherUI.metallib": wx_path,
        "RenderBox.metallib": rb_path,
    }
    insp_by_alias: Dict[str, Dict[str, Any]] = {}
    fn_lookup: Dict[Tuple[str, str], Dict[str, Any]] = {}
    for alias, path in lib_paths.items():
        insp = mpb.inspect_metallib(compile_cli, path)
        insp_by_alias[alias] = insp
        for fn in insp.get("functions", []):
            fn_lookup[(alias, fn["name"])] = fn
    return insp_by_alias, fn_lookup


def _collect_suite3_sigs(fn_lookup: Dict[Tuple[str, str], Dict[str, Any]]) -> List[Tuple[Tuple[str, int, bool, bool, bool], ...]]:
    sigs: List[Tuple[Tuple[str, int, bool, bool, bool], ...]] = []
    seen = set()
    for _tag, alias, fn_name, _vars in TARGET_SPECS:
        fn = fn_lookup.get((alias, fn_name))
        if not fn or fn.get("stage") != "fragment":
            continue
        if mpb.p2_skip_reason(fn) is not None:
            continue
        sig = mpb._var_sig_key(fn)
        if sig not in seen:
            seen.add(sig)
            sigs.append(sig)
    return sigs


def cmd_emit_vs(compile_cli: str, merc: str, wx: str, rb: str, out_metal: str) -> int:
    _, fn_lookup = _load_inspections(compile_cli, merc, wx, rb)
    sigs = _collect_suite3_sigs(fn_lookup)
    src = mpb.emit_part2_vs_source(sigs)
    os.makedirs(os.path.dirname(os.path.abspath(out_metal)), exist_ok=True)
    with open(out_metal, "w", encoding="utf-8") as fp:
        fp.write(src)
    print(f"EMITTED_PART3_VS {out_metal} sigs={len(sigs)}")
    return 0


def _sanitize_id(text: str) -> str:
    return text.replace("::", "_")


def build_suite3(
    compile_cli: str,
    merc: str,
    wx: str,
    rb: str,
    pvs_path: str,
    out_shaders: str,
    out_mspec: str,
) -> None:
    t0 = time.monotonic()
    lib_paths = {
        "MercuryPosterExtension.metallib": merc,
        "WeatherUI.metallib": wx,
        "RenderBox.metallib": rb,
    }
    _, fn_lookup = _load_inspections(compile_cli, merc, wx, rb)
    sigs = _collect_suite3_sigs(fn_lookup)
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

    pending: List[Dict[str, Any]] = []
    for tag, alias, fn_name, custom_vars in TARGET_SPECS:
        fn = fn_lookup.get((alias, fn_name))
        if not fn:
            raise RuntimeError(f"missing function {fn_name} in {alias}")
        skip = mpb.p2_skip_reason(fn)
        if skip is not None:
            raise RuntimeError(f"unexpected skip ({skip}) for {fn_name}")
        stage = fn["stage"]
        vs_idx = sig_to_vs_idx[mpb._var_sig_key(fn)] if stage == "fragment" else -1
        fcs_decl = fn.get("fcs", [])

        variants: List[Dict[str, Any]] = []
        if custom_vars:
            for cv in custom_vars:
                fc0 = fcs_decl[0]
                idx = int(fc0["index"])
                cfcs = [{"index": idx, "bits_lo": int(cv["fc0_lo"]), "bits_hi": int(cv["fc0_hi"]), "supplied": True}]
                mfcs = [(idx, int(fc0["mfc_type"]), int(cv["fc0_lo"]), int(cv["fc0_hi"]), 1)]
                variants.append({"suffix": cv["suffix"], "cfcs": cfcs, "mfcs": mfcs, "mode_prefs": [0]})
        elif fn_name == "celosia::fragmentShader":
            # Exhaustively cover all 4 boolean FC combinations and both SYSMEM (1) and GMEM (2) modes.
            for b0 in (0, 1):
                for b1 in (0, 1):
                    cfcs = [
                        {"index": 0, "bits_lo": b0, "supplied": True},
                        {"index": 1, "bits_lo": b1, "supplied": True},
                    ]
                    mfcs = [
                        (0, mpb.M2A_MFC_BOOL, b0, 0, 1),
                        (1, mpb.M2A_MFC_BOOL, b1, 0, 1),
                    ]
                    modes = [1, 2] if (b0, b1) in ((0, 0), (1, 1)) else [0]
                    variants.append({"suffix": f"fc{b0}{b1}", "cfcs": cfcs, "mfcs": mfcs, "mode_prefs": modes})
        else:
            nvar = 2 if (0 < len(fcs_decl) <= 4) else 1
            for vi in range(nvar):
                mfcs: List[Tuple[int, int, int, int, int]] = []
                cfcs: List[Dict[str, Any]] = []
                for fdecl in fcs_decl:
                    idx = int(fdecl["index"])
                    mtype = int(fdecl.get("mfc_type", mpb.M2A_MFC_UINT)) or mpb.M2A_MFC_BOOL
                    if mtype == mpb.M2A_MFC_FLOAT:
                        bits = mpb._f32_bits(0.5 if vi == 0 else 1.0)
                    elif mtype == mpb.M2A_MFC_HALF:
                        bits = 0x3800 if vi == 0 else 0x3C00
                    else:
                        bits = vi & 1
                    cfcs.append({"index": idx, "bits_lo": bits, "supplied": True})
                    mfcs.append((idx, mtype, bits, 0, 1))
                suf = f"fc{vi}" if nvar > 1 else ""
                variants.append({"suffix": suf, "cfcs": cfcs, "mfcs": mfcs, "mode_prefs": [0]})

        for v in variants:
            # Compile shader once per FC variant; mode_prefs reuse the compiled shader.
            base_name = _sanitize_id(fn_name)
            label = f"p3_{tag}_{base_name}" + (f"_{v['suffix']}" if v["suffix"] else "")
            m_idx = len(manifest)
            manifest.append(
                {
                    "label": label[:63],
                    "metallib": lib_paths[alias],
                    "fn": fn_name,
                    "fcs": v["cfcs"],
                    "optional": False,
                }
            )
            for mode_pref in v["mode_prefs"]:
                mode_tag = "" if mode_pref == 0 else ("_sys" if mode_pref == 1 else "_gmem")
                cid = (label + mode_tag)[:63]
                pending.append(
                    {
                        "case_id": cid,
                        "lib_file": alias,
                        "fn_name": fn_name,
                        "vs_idx": vs_idx,
                        "mfcs": v["mfcs"],
                        "m_idx": m_idx,
                        "mode_pref": mode_pref,
                    }
                )

    compiled, meta = mpb.compile_manifest(compile_cli, manifest)

    pb = mpb.PackBuilder()
    mb = mpb.MspecBuilder()

    # Deterministic gradient + checkerboard texture (64x64 RGBA8_UNORM)
    grad_px = bytearray(64 * 64 * 4)
    for y in range(64):
        for x in range(64):
            off = (y * 64 + x) * 4
            chk = (((x // 8) + (y // 8)) & 1) != 0
            grad_px[off : off + 4] = bytes((24 + x * 3, 24 + y * 3, 200 if chk else 70, 255))
    tex_grad = pb.add_tex2d(64, 64, 1, mpb.M2A_FMT_RGBA8_UNORM, bytes(grad_px))
    buf_zero = pb.add_buffer(b"\x00" * 65536)
    norm_vals = [0x3E803400, 0x3F003800, 0x3EC03600, 0x3F403A00]
    buf_norm = pb.add_buffer(struct.pack("<1024I", *(norm_vals[i & 3] for i in range(1024))))
    res_payload_end = len(pb.payload)

    vs_sh_idxs: List[int] = []
    for s_idx in range(len(sigs)):
        s_bytes, c_blob = compiled[s_idx]
        vs_sh_idxs.append(pb.add_shader_raw(s_bytes, c_blob))

    compiled_sh_cache: Dict[int, int] = {}
    for pc in pending:
        mi = pc["m_idx"]
        minfo = meta[mi]
        if not minfo.get("ok") or not minfo.get("compiled"):
            raise RuntimeError(f"compile failed for {pc['case_id']}: {minfo}")
        if mi not in compiled_sh_cache:
            s_bytes, c_blob = compiled[mi]
            compiled_sh_cache[mi] = pb.add_shader_raw(s_bytes, c_blob)
        sh_idx = compiled_sh_cache[mi]

        safe_norm = (not minfo.get("has_loop")) and (minfo.get("num_ssbos", 0) == 0)
        def_buf = buf_norm if safe_norm else buf_zero
        stage = minfo["stage"]
        resources = minfo.get("resources", [])

        if stage == "compute":
            ow, oh = 64, 64
            wg0, wg1 = 8, 8
            has_out_img = any(r.get("kind") == "image" for r in resources)
            out_fmt = mpb.M2A_PACK_OUT_RGBA8 if has_out_img else mpb.M2A_PACK_OUT_RAW_BYTES
            out_bytes = (ow * oh * 4) if has_out_img else 256
            cs_binds: List[bytes] = []
            mc_binds: List[bytes] = []
            marked_out = False
            for ar in resources:
                kind = ar.get("kind")
                if kind == "threadgroup_buffer":
                    continue
                slot = int(ar["index"])
                if kind == "constant_buffer":
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_UBO, mpb.M2A_BINDLESS_SET_STAGE_BUF, mpb.M2A_STAGE_BUF_UBO_BASE + slot, def_buf)
                    mb_b = mpb.pack_bind(mpb.M2A_PACK_BIND_UBO, 0, slot, def_buf)
                elif kind == "device_buffer":
                    ir_w = bool(ar.get("ir_write"))
                    is_out = ir_w and not marked_out
                    is_out_flag = 1 if (not has_out_img and is_out and not marked_out) else 0
                    if is_out_flag:
                        marked_out = True
                    eb = int(ar.get("elem_bytes", 4))
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_IBO_RW if ir_w else mpb.M2A_PACK_BIND_IBO_RO, mpb.M2A_BINDLESS_SET_STAGE_BUF, mpb.M2A_STAGE_BUF_IBO_BASE + slot, def_buf, eb, is_out_flag)
                    mb_b = mpb.pack_bind(mpb.M2A_PACK_BIND_IBO_RW if ir_w else mpb.M2A_PACK_BIND_IBO_RO, 0, slot, def_buf, eb, is_out_flag)
                elif kind == "texture":
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_TEX_2D, mpb.M2A_BINDLESS_SET_STAGE_TEX, slot, tex_grad)
                    mb_b = b
                elif kind == "image":
                    is_out_flag = 1 if not marked_out else 0
                    if is_out_flag:
                        marked_out = True
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_IMAGE_RW, mpb.M2A_BINDLESS_SET_STAGE_BUF, mpb.M2A_STAGE_BUF_IMG_BASE + slot, tex_grad, 0, is_out_flag)
                    mb_b = mpb.pack_bind(mpb.M2A_PACK_BIND_IMAGE_RW, 0, slot, tex_grad, 0, is_out_flag)
                elif kind == "sampler":
                    smp = mpb._air_sampler_to_pack(ar["sampler"]) if ar.get("inline_sampler") else mpb.pack_sampler(1, 1, 1, 1, 0, 0.0)
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_SAMPLER, mpb.M2A_BINDLESS_SET_STAGE_SAMP, slot, 0, sampler=smp)
                    mb_b = b
                else:
                    continue
                if len(cs_binds) < mpb.M2A_PACK_MAX_CS_BINDS:
                    cs_binds.append(b)
                if not (kind == "sampler" and ar.get("inline_sampler")) and len(mc_binds) < mpb.M2A_PACK_MAX_FS_BINDS:
                    mc_binds.append(mb_b)
            pb.add_case(
                mpb.pack_compute_case(pc["case_id"], out_fmt, ow, oh, out_bytes, sh_idx, (8, 8, 1), (wg0, wg1, 1), cs_binds)
            )
            mb.add_case(
                pc["case_id"], pc["lib_file"], pc["fn_name"], mpb.M2A_PACK_CASE_COMPUTE,
                out_fmt, ow, oh, out_bytes, workgroups=(wg0, wg1, 1), local_size=(8, 8, 1),
                fcs=pc["mfcs"], binds=mc_binds,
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

            fs_binds: List[bytes] = []
            mc_binds = []
            for ar in resources:
                kind = ar.get("kind")
                slot = int(ar["index"])
                if kind == "constant_buffer":
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_UBO, mpb.M2A_BINDLESS_SET_STAGE_BUF_FS, mpb.M2A_STAGE_BUF_UBO_BASE + slot, def_buf)
                    mb_b = mpb.pack_bind(mpb.M2A_PACK_BIND_UBO, 0, slot, def_buf)
                elif kind == "device_buffer":
                    eb = int(ar.get("elem_bytes", 4))
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_IBO_RO, mpb.M2A_BINDLESS_SET_STAGE_BUF_FS, mpb.M2A_STAGE_BUF_IBO_BASE + slot, def_buf, eb)
                    mb_b = mpb.pack_bind(mpb.M2A_PACK_BIND_IBO_RO, 0, slot, def_buf, eb)
                elif kind == "texture":
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_TEX_2D, mpb.M2A_BINDLESS_SET_STAGE_TEX, mpb.M2A_STAGE_TEX_BASE_FS + slot, tex_grad)
                    mb_b = mpb.pack_bind(mpb.M2A_PACK_BIND_TEX_2D, 0, slot, tex_grad)
                elif kind == "sampler":
                    smp = mpb._air_sampler_to_pack(ar["sampler"]) if ar.get("inline_sampler") else mpb.pack_sampler(1, 1, 1, 1, 0, 0.0)
                    b = mpb.pack_bind(mpb.M2A_PACK_BIND_SAMPLER, mpb.M2A_BINDLESS_SET_STAGE_SAMP, mpb.M2A_STAGE_SAMP_BASE_FS + slot, 0, sampler=smp)
                    mb_b = mpb.pack_bind(mpb.M2A_PACK_BIND_SAMPLER, 0, slot, 0, sampler=smp)
                else:
                    continue
                if len(fs_binds) < mpb.M2A_PACK_MAX_FS_BINDS:
                    fs_binds.append(b)
                if not (kind == "sampler" and ar.get("inline_sampler")) and len(mc_binds) < mpb.M2A_PACK_MAX_FS_BINDS:
                    mc_binds.append(mb_b)

            vs_idx = pc["vs_idx"]
            clr = (0.1, 0.15, 0.2, 1.0)
            dr = mpb.pack_draw(vs_sh_idxs[vs_idx], sh_idx, 64, 64, vertex_or_index_count=3, fs_binds=fs_binds)
            p0 = mpb.pack_pass(
                64, 64, mpb.M2A_FMT_RGBA8_UNORM, clr, color_count=rt_cnt,
                color_fmt1=mpb.M2A_FMT_RG8_UNORM if rt1_rg8 else mpb.M2A_FMT_RGBA8_UNORM,
                mode_pref=pc["mode_pref"], uses_fb_fetch=0, clear1=clr, draws=[dr],
            )
            pb.add_case(
                mpb.pack_render_case(
                    pc["case_id"], 64, 64, [p0],
                    render_out_kind=mpb.M2A_PACK_ROUT_RT1 if read_rt == 1 else mpb.M2A_PACK_ROUT_RT0,
                )
            )
            uses_fbf_word = (
                (rt_cnt << 4)
                | (read_rt << 6)
                | (0x100 if rt0_invalid else 0)
                | (0x200 if rt1_rg8 else 0)
            )
            mb.add_case(
                pc["case_id"], pc["lib_file"], pc["fn_name"], mpb.M2A_PACK_CASE_RENDER,
                mpb.M2A_PACK_OUT_RGBA8, 64, 64, 64 * 64 * 4,
                vs_metallib_name="part3_passthru_vs.metallib", vs_fn_name=f"vs_p2_{vs_idx:02d}",
                fcs=pc["mfcs"], binds=mc_binds, vertex_count=3,
                uses_fb_fetch=uses_fbf_word, clear_color=clr,
            )

    pb.write(out_shaders)
    mspec_bytes = mb.write(pb, out_mspec, payload_limit=res_payload_end)
    dt_ms = (time.monotonic() - t0) * 1000.0
    print(f"PART3_BUILD cases={len(pending)} sigs={len(sigs)} mspec_bytes={mspec_bytes} elapsed_ms={dt_ms:.2f}")


def main() -> int:
    p = argparse.ArgumentParser(description="Build Suite 3 Wallpaper/WeatherUI/RenderBox diff pack")
    sub = p.add_subparsers(dest="cmd", required=True)
    corp = os.environ.get("M2A_AIR_CORPUS_DIR", os.path.join(os.path.dirname(SCRIPT_DIR), ".cache/gate0/air/corpus/OS"))
    def_merc = f"{corp}/System/Library/ExtensionKit/Extensions/MercuryPosterExtension.appex/default.metallib"
    def_wx = f"{corp}/System/Library/PrivateFrameworks/WeatherUI.framework/default.metallib"
    def_rb = f"{corp}/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib"

    for sname in ("emit-vs", "build"):
        sp = sub.add_parser(sname)
        sp.add_argument("--compile-cli", default=os.environ.get("M2A_COMPILE_CLI", os.path.join(os.path.dirname(SCRIPT_DIR), "build/m2a_compile_cli")))
        sp.add_argument("--merc", default=def_merc)
        sp.add_argument("--wx", default=def_wx)
        sp.add_argument("--rb", default=def_rb)
        sp.add_argument("--gpu-id", type=int, default=840)
        if sname == "emit-vs":
            sp.add_argument("--out-metal", required=True)
        else:
            sp.add_argument("--pvs", required=True)
            sp.add_argument("--out-shaders", required=True)
            sp.add_argument("--out-mspec", required=True)

    args = p.parse_args()
    os.environ["M2A_COMPILE_GPU_ID"] = str(args.gpu_id)
    if args.cmd == "emit-vs":
        return cmd_emit_vs(args.compile_cli, args.merc, args.wx, args.rb, args.out_metal)
    build_suite3(args.compile_cli, args.merc, args.wx, args.rb, args.pvs, args.out_shaders, args.out_mspec)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
