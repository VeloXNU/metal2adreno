# Differential Evaluation Reports

This directory stores per-version, leak-free differential evaluation reports comparing Apple Silicon `Metal.framework` golden outputs (`mac_golden.pack`) against Qualcomm Adreno KGSL (`android_out.pack`), together with offline `m2a_air_sweep --fc-sweep` function-constant coverage.

## Per-Version Layout

Each OS + GPU target writes to an isolated file named:

- `docs/reports/<os-label>-<gpu-label>.md` (for example, `ios27.0.1-adreno750.md`, `ios27.1-adreno750.md`)

Because each OS/GPU baseline owns a separate report file, future OS updates (`ios27.1`, `ios27.2`, etc.) never create merge conflicts in git. Only the summary row in the index table below is updated per target.

## Generation Workflow

1. **Run the 4-stop differential evaluation** via [m2a_diff_eval.py](../../tools/m2a_diff_eval.py):

```bash
export M2A_MAC_HOST="<mac-ssh-target>"
export M2A_ADB_SERIAL="<android-adb-serial>"

python3 -B tools/m2a_diff_eval.py \
  --stage all \
  --corpus /path/to/metallib/corpus \
  --out-dir .cache/diff_eval/ios27.0.1-adreno750 \
  --os-label ios27.0.1 \
  --gpu-label adreno750 \
  --mode auto --max-combos 256 --seed 324478056 \
  --json-out .cache/diff_eval/ios27.0.1-adreno750/diff_summary.json
```

2. **Compare existing packs offline** (Stage `compare` only):

```bash
python3 -B tools/m2a_diff_eval.py \
  --stage compare \
  --mac-pack .cache/diff_eval/mac_golden.pack \
  --android-pack .cache/diff_eval/android_out.pack \
  --os-label ios27.0.1 \
  --gpu-label adreno750 \
  --json-out .cache/diff_eval/diff_summary.json
```

3. **Generate per-version Markdown report & update index** via [m2a_report_gen.py](../../tools/m2a_report_gen.py):

```bash
python3 -B tools/m2a_report_gen.py \
  --sweep-tsv .cache/diff_eval/ios27.0.1-adreno750/sweep.tsv \
  --diff-json .cache/diff_eval/ios27.0.1-adreno750/diff_summary.json \
  --scenarios tests/tier2_render/scenarios.json \
  --os-label ios27.0.1 \
  --gpu-label adreno750
```

4. **Single-case fixed reproduction** (printed automatically by `m2a_diff_eval.py` on failure):

```bash
python3 -B tools/m2a_diff_eval.py \
  --stage all --mode fixed --case-id fc10_frag_07 \
  --func fs_fc10_frag --fc '0=0,1=1,2=0,3=1,4=200' \
  --os-label ios27.0.1 --gpu-label adreno750
```

## Hygiene Rules

Committed reports and index tables MUST NOT contain:
- Host IP addresses, SSH hostnames, or local user home paths
- Physical device serial numbers or hardware codenames
- External URLs or personal identifiers

See [TESTING.md](../TESTING.md) and [scenarios.json](../../tests/tier2_render/scenarios.json) for scenario tolerance definitions.

## Report Index

<!-- REPORT_INDEX_START -->
| OS | GPU | Commit | Sweep (Pass/Total) | Diff (Pass/Total) | Worst Metrics | Status | Report |
| :--- | :--- | :---: | :---: | :---: | :--- | :---: | :--- |
| `ios27.0.1` | `adreno750` | `54a6144` | 778/778 | 526/526 | u8=1, ulp=1024, PSNR=54.15 dB, SSIM=0.99998 | **PASS** | [ios27.0.1-adreno750.md](ios27.0.1-adreno750.md) |
<!-- REPORT_INDEX_END -->

## Native Hardware Bring-Up Reports

- [`ios27.0.1-adreno750-native-bringup.md`](ios27.0.1-adreno750-native-bringup.md): End-to-end iOS 27 / Adreno 750 native `Metal2Adreno.bundle` compositor bring-up, lossless desktop visual parity verification, and `54.7 FPS` (`+2.0 FPS` / `-1,577 MiB` vs Vulkan/Turnip) 2-minute interactive gesture benchmark report (`aaa3fac`).
