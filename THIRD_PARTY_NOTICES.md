# Third-Party Notices and Pinned Baselines

`metal2adreno` is an independent clean-room implementation. Below are the external specifications, shared Mesa libraries, and architectural references relied upon by this repository.

---

## 1. Mesa 3D Graphics Library (`Freedreno` Shared Base — Pinned to Mesa `25.0.7`)

- **License**: MIT / Expat License (Mesa 3D)
- **Usage Scope (Shared Compiler, Layout & Register Definitions — No Turnip Vulkan Runtime)**:
  - `src/compiler/nir` — Pure-C shader intermediate representation (`NIR`) and lowering passes (`libnir.a`). Empirical Gate 0.1 audit of Mesa `25.0.7` confirmed zero `.cpp` runtime files in `src/compiler/nir` and `src/freedreno/ir3`; the only C++ files in the utility archive (`src/util/u_qsort.cpp`, `texcompress_astc_luts*.cpp`) are excluded/replaced (`util_qsort_adapter` rewritten in C11 for Darwin `HAVE_BSD_QSORT_R`) so all linked binaries have **zero `libc++` / `libstdc++` runtime dependency**.
  - `src/freedreno/ir3` — Pure-C Adreno ISA compiler backend (`libir3.a`, `ir3_compiler_create`).
  - `src/freedreno/fdl` — Pure-C Adreno image layout & UBWC offset calculations (`fdl6_layout`).
  - `src/freedreno/common` — Device capability definitions (`fd_dev_info`).
  - `src/freedreno/registers` & `decode` — Machine-readable XML (`a6xx.xml`, `adreno_pm4.xml`) for register header generation and offline `cffdump` verification.
- **Note on Mesa Turnip (`src/freedreno/vulkan`, C++)**:
  - Turnip is **NOT** linked, embedded, or used as a runtime backend by `metal2adreno`. It serves strictly as an external open-source reference and performance benchmark oracle for offline `.rd`/`cffdump` diffs and Tier 2 Android timing comparisons.

---

## 2. `hakios-metal` Design Methodology

- **License**: MIT License
- **Reference Scope**: Architectural inspiration for strict offline fake-GPU validation, XML-verified register generation, batch `.metallib` corpus sweeping, and hardware bisection diagnostics. No A6xx backend code is forked into `metal2adreno`.

---

## 3. Build Tooling & Optional Libraries

- Host testing and fuzzing optionally use LLVM sanitizers (`ASan`, `UBSan`, `TSan`, `libFuzzer`), Android NDK, Apple `Metal.framework` (Tier 2 golden generation), and a compact C11 `BLAKE3` implementation (CC0 / Apache-2.0 / MIT compatible). Exact third-party license texts will be vendored under `third_party/` as components are added.
