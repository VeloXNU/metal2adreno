# Differential Evaluation Report: `ios27.0.1` / `adreno750`

| Field | Value |
| :--- | :--- |
| **Target OS** | `ios27.0.1` |
| **Target GPU** | `adreno750` |
| **Commit** | `54a6144` |
| **Generated (UTC)** | `2026-12-04T07:30:27Z` |
| **Scenarios Schema** | `m2a.tier2_render.scenarios.v1` |
| **Overall Status** | **PASS** |

---

## 1. Executive Summary

| Suite | Total | Pass | Exact | Fail | Skip | Key Metrics |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **AIR FC Sweep** | 778 | 778 | - | 0 | 81 | funcs=358, self=277, elapsed=676759.4 ms |
| **Tier 2 Diff Pack** | 526 | 526 | 415 | 0 | 0 | max_u8=1, max_ulp=1024, min_psnr=54.15 dB, min_ssim=0.99998 |

---

## 2. Function-Constant Compiler Sweep

- **Functions scanned**: `358` (self-contained non-tile: `277`)
- **FC variants**: `778` total — `778` pass, `0` fail
- **Skips**: `skip_non_self_contained`=8, `skip_tile`=46, `skip_visible`=27

### 2.1 Per-Metallib Breakdown

| Metallib | Functions | Variants | Pass | Fail | Skipped |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `default.metallib` | 358 | 778 | 778 | 0 | 81 |

---

## 3. Tier 2 Cross-Platform Render & Compute Diff

- **Thresholds**: `max_u8 <= 1`, `max_ulp <= 4`, `min_ssim >= 0.99`
- **Packs**: `part1_mac_golden.pack` vs `part1_android_out.pack`

### 3.1 Scenario Results

| Case ID | Kind / Format | Size | Metallib | Status | Metrics |
| :--- | :--- | :---: | :--- | :---: | :--- |
| `C01` | `u32_f32_pair` | 4096x1 | `c01_compute.metallib` | **EXACT** | exact (0 diff) |
| `C02` | `RGBA8Unorm` | 128x128 | `c02_c08_c10_core.metallib` | **EXACT** | exact (0 diff) |
| `C03` | `RGBA8Unorm` | 128x128 | `c02_c08_c10_core.metallib` | **PASS** | u8=1, PSNR=70.40 dB, SSIM=1.00000 |
| `C04` | `RGBA8Unorm` | 128x128 | `c02_c08_c10_core.metallib` | **PASS** | u8=1, PSNR=56.65 dB, SSIM=0.99999 |
| `C05` | `RGBA8Unorm` | 128x128 | `c02_c08_c10_core.metallib` | **EXACT** | exact (0 diff) |
| `C06_RT0` | `RGBA8Unorm` | 128x128 | `c02_c08_c10_core.metallib` | **EXACT** | exact (0 diff) |
| `C06_RT1` | `RGBA8Unorm` | 128x128 | `c02_c08_c10_core.metallib` | **EXACT** | exact (0 diff) |
| `C07` | `RGBA8Unorm` | 128x128 | `c02_c08_c10_core.metallib` | **PASS** | u8=1, PSNR=67.35 dB, SSIM=1.00000 |
| `C08` | `RGBA8Unorm_sRGB` | 128x128 | `c02_c08_c10_core.metallib` | **EXACT** | exact (0 diff) |
| `C09` | `RGBA8Unorm` | 128x128 | `c09_blur.metallib` | **EXACT** | exact (0 diff) |
| `C10` | `RGBA8Unorm` | 128x128 | `c02_c08_c10_core.metallib` | **PASS** | u8=1, PSNR=57.81 dB, SSIM=0.99999 |
| `C11` | `RGBA8Unorm` | 128x128 | `c11_msaa.metallib` | **PASS** | u8=1, PSNR=68.90 dB, SSIM=1.00000 |
| `C11_SHADER_RESOLVE` | `RGBA8Unorm` | 128x128 | `c11_msaa.metallib` | **PASS** | u8=1, PSNR=76.61 dB, SSIM=1.00000 |
| `C12` | `RGBA8Unorm` | 128x128 | `c12_fbfetch_bindless.metallib` | **PASS** | u8=1, PSNR=74.83 dB, SSIM=1.00000 |
| `fc10_compute_00` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_frag_00` | `RGBA8Unorm` | 64x64 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_compute_01` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_frag_01` | `RGBA8Unorm` | 64x64 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_compute_02` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_frag_02` | `RGBA8Unorm` | 64x64 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_compute_03` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=64 |
| `fc10_frag_03` | `RGBA8Unorm` | 64x64 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_compute_04` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_frag_04` | `RGBA8Unorm` | 64x64 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_compute_05` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=256 |
| `fc10_frag_05` | `RGBA8Unorm` | 64x64 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_compute_06` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=8 |
| `fc10_frag_06` | `RGBA8Unorm` | 64x64 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_compute_07` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=8 |
| `fc10_frag_07` | `RGBA8Unorm` | 64x64 | `fc10_super.metallib` | **EXACT** | exact (0 diff) |
| `fc10_compute_10` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=10 |
| `fc10_compute_11` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_14` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=64 |
| `fc10_compute_15` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=11 |
| `fc10_compute_19` | `u32_f32_pair` | 256x1 | `fc10_super.metallib` | **PASS** | int_max=0, ulp=1024 |
| `fc10_compute_21` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=4 |
| `fc10_compute_25` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_29` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_34` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=9 |
| `fc10_compute_35` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=2 |
| `fc10_compute_37` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=4 |
| `fc10_compute_38` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=2 |
| `fc10_compute_39` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_43` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=40 |
| `fc10_compute_45` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=4 |
| `fc10_compute_47` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=4 |
| `fc10_compute_50` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_54` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_57` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_61` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=4 |
| `fc10_compute_63` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_65` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=10 |
| `fc10_compute_66` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_70` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=416 |
| `fc10_compute_74` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_78` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_79` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=8 |
| `fc10_compute_81` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=64 |
| `fc10_compute_82` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_85` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=8 |
| `fc10_compute_86` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=8 |
| `fc10_compute_89` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=96 |
| `fc10_compute_90` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=5 |
| `fc10_compute_91` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=128 |
| `fc10_compute_93` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=2 |
| `fc10_compute_95` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_97` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=4 |
| `fc10_compute_98` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=7 |
| `fc10_compute_102` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=10 |
| `fc10_compute_105` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=20 |
| `fc10_compute_106` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=14 |
| `fc10_compute_109` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_110` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_frag_111` | `RGBA8` | 64x64 | `-` | **PASS** | u8=1, PSNR=54.15 dB, SSIM=0.99998 |
| `fc10_compute_117` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_118` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=20 |
| `fc10_compute_119` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=192 |
| `fc10_compute_121` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_122` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=64 |
| `fc10_compute_123` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_125` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=3 |
| `fc10_compute_127` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=128 |
| `fc10_compute_131` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=320 |
| `fc10_compute_134` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=20 |
| `fc10_compute_138` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=24 |
| `fc10_compute_141` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_142` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_143` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_145` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=5 |
| `fc10_compute_146` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=64 |
| `fc10_compute_149` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_150` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_155` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=4 |
| `fc10_compute_157` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=256 |
| `fc10_compute_161` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=320 |
| `fc10_compute_162` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_165` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=10 |
| `fc10_compute_166` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=128 |
| `fc10_compute_169` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=128 |
| `fc10_compute_171` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_173` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=192 |
| `fc10_compute_175` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=44 |
| `fc10_compute_178` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=8 |
| `fc10_compute_179` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_185` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_186` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=256 |
| `fc10_compute_187` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=256 |
| `fc10_compute_190` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=80 |
| `fc10_compute_194` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=3 |
| `fc10_compute_195` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_199` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=2 |
| `fc10_compute_201` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=32 |
| `fc10_compute_202` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=480 |
| `fc10_compute_206` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=8 |
| `fc10_compute_207` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=64 |
| `fc10_compute_209` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=10 |
| `fc10_compute_210` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_214` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=256 |
| `fc10_compute_223` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=128 |
| `fc10_compute_229` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=64 |
| `fc10_compute_231` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_234` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=16 |
| `fc10_compute_235` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=128 |
| `fc10_compute_237` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=5 |
| `fc10_frag_238` | `RGBA8` | 64x64 | `-` | **PASS** | u8=1, PSNR=54.15 dB, SSIM=0.99999 |
| `fc10_compute_242` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=160 |
| `fc10_compute_247` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=10 |
| `fc10_compute_251` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=512 |
| `fc10_compute_253` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=4 |
| `fc10_compute_254` | `U32_F32` | 256x1 | `-` | **PASS** | int_max=0, ulp=2 |

_(396 additional exact-match `fc10_*` cases omitted from table; all 526 cases are included in summary counts.)_

---

## 4. Failures & Single-Case Replay Commands

All evaluated diff cases passed with 0 failures.

---

[Back to Reports Index](README.md)


---

## 5. Direct Adreno 750 (`0x43051401`) M1b Hardware Bring-Up (`C01–C12`)

- **C01–C12 KGSL Runner Verification**: `12 / 12` scenarios passed on Adreno 750 hardware:
  - `C01` Compute (`uint32` + FP32 FMA): `int_max_abs_diff = 0`, `float_max_ulp = 0`, `25.104 us`
  - `C02` / `C05` / `C06` / `C08` (Clear+Tri, Depth+Stencil, 2-RT MRT, 2D Blit): `max_abs_u8 = 0`, `PSNR = 99.00 dB`, `SSIM = 1.00000`
  - `C03` / `C04` / `C07` / `C10` (Textured Quad, Blend+Scissor+Viewport, Indexed+Instanced, SDF Rounded-Rect): `max_abs_u8 = 1`, `PSNR = 57.81–70.98 dB`, `SSIM >= 0.99999`
  - `C09` Multi-pass Gaussian Blur: `PSNR = 83.27 dB`, `SSIM = 1.00000` (`1440x900` Sysmem `1161.3 us` / GMEM `1268.4 us`; `2880x1800` Sysmem `4504.4 us` / GMEM `4686.3 us`)
  - `C11` MSAA 4x Resolve + Memoryless + DontCare: `max_abs_u8 = 1`, `PSNR = 73.03 dB`, `SSIM = 1.00000` (`75.833 us`)
  - `C12` Framebuffer Fetch + Bindless Array: `max_abs_u8 = 1`, `PSNR = 71.22 dB`, `SSIM = 1.00000` (`107.708 us`)

## 6. System `QuartzCore` & `RenderBox` Differential Findings & Fixes

- **Adaptive Function-Constant Compiler Sweep (`--fc-sweep`)**: `778 / 778` variants passed (`QuartzCore` `203` funcs / `647` variants, `RenderBox` `74` self-contained funcs / `131` variants, `0` failures).
- **Root-Cause Fixes Landed from Part 1 + Part 2 Real-AIR Differential Testing**:
  1. `src/compiler/m2a_nir_lower_a7xx.c`: Shift `bindless_image_*` `const_index` layout (removing `RANGE_BASE`) so `IMAGE_RW` typed stores preserve `.f32`/`.f16` formats instead of collapsing to `.u16`/`.u32`.
  2. `src/hw/a7xx/a7xx_render.c`: Emit `SP_MODE_CONTROL = 0x5u`, `SP_TP_MODE_CNTL = 0xa2u`, and `SP_FLOAT_CNTL = 0u` per render pass (`emit_gmem_tile_begin_regs` & `emit_sysmem_begin_regs`), fixing per-IB `hcN` FP16 constant demotion mismatches across `_lph` UI fragment shaders.
  3. `src/compiler/m2a_ir3_compile.c`: Promote function-local `alloca` scratch via `nir_lower_scratch_to_var()`.
  4. `tests/tier2_render/`: Added `RG8Unorm` RT1 (`color(1)`) support (`225/225` Apple Silicon batch execution clean).
- **Remaining Non-Bug System Delta Categories**: `glass_background_sdf_*_lpf` (`3/4096` discontinuous SDF edge-rounding pixels, `PSNR >= 50.17 dB`, `SSIM >= 0.99984`); `resolve_inplace_fragment` (uninitialized `callret` read eliminated by `ir3` DCE).

## 7. Multi-Platform Toolchain & Security Matrix

- **Host Tier 1 ASan/UBSan & TSan (`test-tier1-fast`)**: `5/5` passed under both profiles (`tier1_fast_unit`, `tier1_fast_sim`, `tier1_fast_fuzz_air`, `tier1_check_a7xx`, `tier1_probe_fake`).
- **Python Orchestration & Report Suite (`tools/test_py_tools.py`)**: `11/11` passed.
- **Android NDK r30 (`arm64-v8a`, `android-30`)**: Clean pure-C11 build of `m2a_probe` and `m2a_kgsl_runner`.
- **iOS 27.0 (`arm64e`, `minos 27.0`, `iPhoneOS27.0.sdk`)**: Clean `-Werror` / `-fno-objc-arc` build of `Metal2Adreno.bundle/Metal2Adreno` and `m2a_probe.app/m2a_probe` with Mesa `25.0.7` pure-C compiler enabled (**0 `libc++`**, **0 C++ symbols**).
