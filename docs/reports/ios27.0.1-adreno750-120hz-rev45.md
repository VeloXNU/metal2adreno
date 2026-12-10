# iOS 27 / Adreno 750 120Hz Compositor Optimization Report (`desktop-common rev 45`)

| Field | Value |
| :--- | :--- |
| **Target OS** | `iPadOS 27.0.1` (`24A446`, `arm64e`) |
| **Target GPU** | Qualcomm `Adreno 750` (`chip_id = 0x43051401`, Gen7 A7xx) |
| **Commit Window** | `2f337b8` .. `f954ae7` (`+40` commits on `main`) |
| **Paired Kernel Baseline** | `UniXNU-qvanise` `desktop-common` `revision 45` (verification run `0x6ba7519e`) |
| **Interactive Gesture Result** | **`109.9 FPS` active** · **`112.7 FPS` peak (`NOTIF_DRAG`)** · **`90.7 FPS` overall avg** (`4,399` swaps, `0` errors) |
| **Baseline Comparison** | Initial native bring-up (`0x6ba70c07`): **`54.7 FPS` avg** → `rev 45` (`0x6ba7519e`): **`109.9 FPS` active / `90.7 FPS` avg** |
| **Fault Counters** | `err_total = 0`, `to_total = 0`, `drop_vs_submit = 0`, `fsr_fault_beats = 0` (`fsr_final = 0x400`) |

---

## 1. Key Optimizations Across `2f337b8..f954ae7`

1. **Backboardd Swapchain 12-Slot LRU UBWC Shadow & Dirty-Rect Blit**:
   - Expanded the UBWC shadow table to 12 LRU-managed entries and disabled large-surface SYSMEM demotion on compositor swapchains (`f954ae7`).
   - Added dirty-rect resolve blits and an encoder fast path tailored for interactive compositor surfaces (`5487204`), plus `ca-triple-buffer=1` (`76f8f4c`).
2. **A7xx GMEM / CCU / WFI Barrier Elimination (Turnip Parity)**:
   - Restricted `FLUSH_PER_OVERLAP` to genuine `fb_fetch` hazards and restored `memless_color_mask` GMEM overlap, eliminating thousands of redundant WFI stalls (`c72d0c4`, `4c6e1b4`, `637f47e`, `ef76365`).
   - Added idle wait across `GMEM <-> SYSMEM` CCU transitions to eliminate `VPC 0x1E0000` resolve races (`4c0373b`) and elided redundant Turnip GMEM-end WFIs (`f6dfacd`, `150fc7e`).
   - Kept large `>=1.5M px` `fb_fetch` passes with active hazards in GMEM (`0753dd2`, `3949a3d`).
3. **Host Overhead & Shader Disk Cache**:
   - Added persistent negative shader disk cache (`M2A_CERR_CACHED`, `3ce0072`) and widened the persistent shader cache lookup path (`0753dd2`).
   - Skipped redundant `dcache` cleans on immutable/readonly/COW `noCopy` BOs (`50e94e9`, `464cad2`, `f6dfacd`).
   - Shrank `M2ARenderCommandEncoder` (`<= 6144 B`), isolated non-`backboardd` compile QoS (`16b2260`), and added `MTLArgumentEncoder` + bindless image Set 3 support (`ea3000d`).

---

## 2. Verified 120Hz Interactive Benchmark (`0x6ba7519e`, `rev 45`)

Paired with `SM8650` hardware DPU VSYNC IRQ (`INTID 115`, `18,316` IRQs, `storm = 0`), interrupt-driven GMU MSGQ fence wakeups, and `nt01-gpu-owbwa=1` LLCC mapping:

| Phase | FPS | Active FPS | `p50` Frame (µs) | `p95` Frame (µs) | `p99` Frame (µs) | Swaps (`ret/sub`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **`BOOT_UNLOCK`** | `100.1` | `100.3` | `8,336` | — | `49,847` | `180 / 180` |
| **`NOTIF_DRAG`** | **`112.7`** | `112.5` | `8,328` | `8,613` | `21,628` | `370 / 371` |
| **`APP_LIB`** | `107.2` | **`112.9`** | `8,333` | `8,428` | `13,731` | `421 / 421` |
| **`CC_DRAG`** | `108.7` | `108.9` | `8,333` | `8,408` | `29,874` | `323 / 324` |

- **Overall Run Summary (`NT01_BENCH_DONE`)**: `90.7 FPS` across `20.41 s` total window (`active_fps = 109.9 FPS`, `min_frame_us = 7,869 µs`, `avg_frame_us = 9,257 µs`, `total_swaps = 4,399`).
- **Stability**: `0` compositor hangs, `0` GPU errors (`err_total = 0`), `0` timeouts (`to_total = 0`), and `0` SMMU fault beats (`fsr_final = 0x400`).
