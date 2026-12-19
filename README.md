# metal2adreno

<p>
  <img alt="GPU Stack" src="https://img.shields.io/badge/GPU%20Stack-100%25%20Complete-059669?style=flat-square">
  <img alt="GPUs" src="https://img.shields.io/badge/Adreno-750%20(SM8650)%20%2B%20840%20(SM8850)-6366F1?style=flat-square">
  <img alt="Target OS" src="https://img.shields.io/badge/OS-iOS%20%2F%20iPadOS%2018.6.2%20%26%2027.2.1-0284C7?style=flat-square">
  <img alt="Peak / Steady" src="https://img.shields.io/badge/120Hz-120.0%20FPS%20(18)%20%C2%B7%20119.9%20FPS%20(27)-2563EB?style=flat-square">
  <img alt="GMU Preemption" src="https://img.shields.io/badge/GMU%204--RB%20HW%20Preempt-99.2%25%E2%80%93100%25-6366F1?style=flat-square">
  <img alt="ABI" src="https://img.shields.io/badge/ABI-11%20%C2%B7%20Pure%20C11-1E293B?style=flat-square">
  <img alt="License" src="https://img.shields.io/badge/License-MIT-0EA5E9?style=flat-square">
</p>

> **面向 iOS / iPadOS 18.6.2 (`22G100`) 与 27.2.1 (`24B156`) 的通用、性能优先、纯 C11 原生 Metal → Adreno GPU 驱动（Adreno 750 100% 闭环 + Adreno 840 Gen8 / SM8850 后端落地）**

`metal2adreno` 是一个从零干净构建的原生用户态 Metal GPU 驱动（Clean-room 核心），直接将 Apple `Metal.framework` 的渲染、计算与传输语义编码为 Qualcomm Adreno A7xx/A8xx GPU 原生 PM4 命令流与 `ir3` 机器码，**单路线全自研 A7xx/A8xx Direct PM4 硬件后端、无 Metal → Vulkan 运行时翻译层**。

---

## 核心性能突破与 100% 硬件特性闭环（Adreno 750 · iPadOS 27.2.1）

1. **DPU 9.2 UBWC 4.0 直扫 + 跨进程零拷贝共享 (`0x7104` / `0x7103`)**
   - 合成器与跨进程桌面纹理全程运行在硬件压缩 **`UBWC 4.0 + TILE_3`** 格式，DPU 9.2 直接扫描压缩帧缓冲，单轮交互压测跨进程 UBWC 缓存命中 **`20,000+` 次**（`imp=26`）；并通过独立无锁连接 (`0x4148`) 支持 `2 ms` 级按需截图线性同步。
2. **GMU 4-RB FINEGRAIN 硬件抢占 (`HFI_FEATURE_PREEMPTION`, 99.2% 胜率)**
   - 配合内核启用 GMU `HFI_FEATURE_PREEMPTION`（4 个独立 Ringbuffer + per-RB `HOST2GMU` 门铃 `1<<(2+rbIdx)`）及 `FINEGRAIN` 抢占调度，高负载后台渲染下合成器实时抢占 **`120 / 121` 次胜出（`99.2%`，其中 `NOTIF_DRAG` `107/108`、`BOOT_UNLOCK` `10/10`、`APP_OPEN_3` `3/3`）**。
3. **A750 描述符预取 (`ABI 11`) + `TILE_3 + UBWC` + 完整特性覆盖**
   - 修复 `ir3` Preamble 预取屏障并重新启用 A750 Descriptor Prefetch（`ABI 11`），大尺寸 `PixelFormatView` 与 Shared 2D 纹理全面启用 `TILE_3 + UBWC`；补齐 **ASTC** 纹理、**Stitched Libraries**、AIR ptr-struct 返回以及 Compute per-dispatch `ir3_driver_params_cs`，达成 Adreno 750 桌面与系统渲染 100% 特性闭环。
4. **原生支持 iPadOS 27.2.1 (`24B156`)**
   - 完整适配 `iPadOS 27.2.1 (24B156)` QuartzCore / `backboardd` 特性档案（`M2A_BB_QUIRK prof=24B156`）与全屏 GPU 合成链路。

- **整体对比一览（同一套纯 C11 `metal2adreno` ABI 11 跨代直驱双系统）**：

| OS 基线 | 总交互 FPS / Active FPS | `CC_DRAG` 成绩 | 硬件抢占胜率 | 专项报告 |
| :--- | :---: | :---: | :---: | :--- |
| **`iPadOS 18.6.2 (22G100)`** (`0x6bac40c1` / `0x6ba18009`) | `105.4` / **`116.0 FPS`** (`7,081` swaps) · 64G DSU Zero-Drop (`0x6ba18009`) | **`120.0 FPS`（`0` warm drops，`max=8.348 ms`）** | **`100.0%` (`896/896`)** | [ipados18.6.2-adreno750-120hz.md](docs/reports/ipados18.6.2-adreno750-120hz.md) |
| **`iPadOS 27.2.1 (24B156)`** (`0x6ba66d91` · `rev 52` `0x6bab6677`) | `88.5` / **`110.5 FPS`** (`11,139` swaps) · `rev 52` `112.8 FPS` active | **`119.9 FPS` 稳态（`0` 暖帧丢帧）** | **`99.2%` (`120/121`)** | [ios27.2.1-adreno750-100pct-rev46.md](docs/reports/ios27.2.1-adreno750-100pct-rev46.md) |

---

## Adreno 840 (Gen8 / SM8850) 后端扩展与统一调度 (`9043128` → `afb4cc4`)

在保持 Adreno 750 零回归的同时，`metal2adreno` 已引入 **Adreno 840 (`SM8850` / `a8xx`)** 原生后端及统一的 **`src/hw/adreno/`** `a7xx`/`a8xx` 分发层：
- **统一 `adreno` 后端分发 (`afb4cc4`)**：新增 `src/hw/adreno/` 统一抽象 `a7xx`/`a8xx` 调度，同步更新插件外壳（`M2ADevice.m` / `M2ACommandQueue.m` / `M2AResources.m`）、`0004-ir3-gen8-a840-reconvergence-salu.patch` 以及 tiled KGSL 测试（`m2a_kgsl_tiled_test.c`）。
- **18 MiB GMEM 分块与共享渲染规划**：`src/hw/a8xx/a8xx_gmem.{c,h}`、`a8xx_hw.c`、`a8xx_init_hw.c`，与 `a7xx_gmem.c` 协同适配 `SM8850` 高容量片上内存。
- **619 寄存器 XML 自动生成与静态门禁**：`tools/gen_a8xx_regs.py` 从 Mesa XML 自动生成 `src/hw/a8xx/a8xx_regs.gen.h`，并由 `tools/check_a8xx.py` 执行一致性门禁校验。
- **`fake_a840` Tier 1 离线单测**：`src/transport/fake_a7xx.c` 新增 `fake_a840` 仿真设备，配套 `tests/tier1_offline/unit/test_a8xx_hw.c` 通过 CTest/ASan 回归。

### 实机 120Hz 交互基准成绩（`iPadOS 27.2.1 · desktop-common rev 46 · Run 0x6ba66d91`）

7 场景连续交互基准总计 `42.91 s`、`11,139` 次交换：`110.5 FPS` active / `88.5 FPS` overall，**`0` GPU 错误、`0` 超时、`0` SMMU 故障节拍 (`fsr_final = 0x400`)**。详见专题报告：[**`docs/reports/ios27.2.1-adreno750-100pct-rev46.md`**](docs/reports/ios27.2.1-adreno750-100pct-rev46.md)。

| 交互场景 | Warm 稳态 FPS | Warm 最大帧 (µs) | 暖帧丢帧 | 均帧 FPS (`active`) | `low1_fps` | 硬件抢占胜率 (`win/opp`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **`CC_DRAG`** | **`119.9`** | `8,356` | **`0`** | `113.4` (`113.8`) | `17.9` | — |
| **`APPLIB_SEARCH`** | **`119.3`** | `16,677` | `1` | `92.9` (`116.7`) | `12.6` | — |
| **`NOTIF_DRAG`** | **`116.8`** | `33,341` | `7` | `112.8` (`115.2`) | `32.7` | **`107 / 108`** |
| **`BOOT_UNLOCK`** | **`116.5`** | `33,340` | `6` | `113.4` (`117.0`) | **`39.9`** | **`10 / 10`** |
| **`SPOTLIGHT_PULL`** | `112.9` | `58,368` | `18` | `106.9` (`107.1`) | `28.2` | — |
| **`APP_LIB`** | `111.2` | `108,340` | `28` | `109.4` (`111.8`) | `17.7` | — |
| **`APP_OPEN_3`** | `105.8` | `83,348` | `85` | `96.1` (`104.4`) | `10.9` | **`3 / 3`** |

---

项目在编译器与布局底层复用 **Mesa `25.0.7` 纯 C 共享底座（`nir` / `ir3` / `fdl` / `freedreno_common` / `util` / `registers XML` —— 通过 `tools/build_mesa_purec.sh` 以零 `.cpp`/`.cc`、零 `libc++` 方式构建静态库）**，并在工程方法上配合离线仿真、XML 寄存器校验、`m2a_air_sweep` 与多级测试矩阵（见 [docs/DECISIONS.md](docs/DECISIONS.md)）。

---

## 核心架构与已实现能力

1. **纯 C11 自研核心 + 非 ARC Objective-C 插件外壳**
   - 核心运行时与硬件编码模块 100% 标准 **C11**（`src/core/`、`src/hw/`、`src/air/`、`src/compiler/`、`src/transport/`），严格启用 `-std=c11 -Wall -Wextra -Werror -Wshadow -Wconversion -Wstrict-prototypes`。
   - 仅 `src/plugin/` 保留极薄 **非 ARC Objective-C（`.m`，`-fno-objc-arc`）** 外壳，通过动态子类化 `_MTLDevice`（0 新增 ivar + 旁表状态）与 `NSObject` 基类实现 `MTLDevice`、`MTLCommandQueue`、`MTLCommandBuffer`、`MTLRenderCommandEncoder`、`MTLComputeCommandEncoder`、`MTLBlitCommandEncoder`、`MTLTexture`（含 `IOSurfaceRef` 与 `MTLStorageModeMemoryless`）、`MTLResidencySet`、`MTLSharedEvent` 等核心协议。
2. **Adreno 7xx+ (Gen7) Direct PM4 渲染与计算引擎**
   - **Sysmem + M1b 3 MiB GMEM Tile 渲染**：`a7xx_gmem_partition()` 与 `a7xx_render_plan_gmem()` 自动评估 GMEM 分块（超出 GMEM 约束时自动回落 Sysmem），支持 `BV`/`BR` 双线程分桶（`CP_THREAD_CONTROL` + VSC 32 管网）、`MTLStorageModeMemoryless`（`0 B` BO）、`MTLStoreActionDontCare`（跳过 GMEM Store）、MSAA 4x Resolve、`isFramebufferReadSupported` / `Set 5` Framebuffer Fetch 与 `fdl6` UBWC 4.0（`TILE_3 + UBWC` 直扫与跨进程 `0x7104` 共享）。
   - **Bindless 与描述符堆**：基址永不搬移的 Global Descriptor Heaps（`Set 3` 64 B 纹理 / `Set 4` 16 B 采样器）+ 阶段缓冲区 `Set 0` + `Set 5` 内部 FB Fetch 槽位，配合 A750 Descriptor Prefetch、单调 64-bit 提交 Epoch 向量与 `m2a_flush_state` 延迟屏障。
3. **纯 C11 AIR → NIR → `ir3` 编译器与磁盘着色器缓存**
   - `src/air/` 解析 Apple Metal `.metallib` / LLVM bitcode 并降阶为 NIR；`src/compiler/` 执行 A7xx Bindless 降阶、`ir3` 机器码生成（`128 B` 对齐）与无密钥 BLAKE3-256（`0700` UID 隔离、防 TOCTOU）磁盘缓存（`ABI 11`）。
4. **跨平台传输后端与五层内存安全**
   - `FakeA750Transport`（`src/transport/fake_a7xx.c`）：离线精确字节越界、PM4/A7xx 合法性与 BV/BR 状态机仿真。
   - `AndroidKgslTransport`（`src/transport/android_kgsl.c`）：面向 Android `/dev/kgsl-3d0` 的纯 C11 执行传输。
   - `IosAdrenoTransport`（`src/transport/ios_adreno.c`）：面向 iOS 的 `IOConnectCall*` / `IOSurface` / `CLIENT_IOVA` / `bo_sync_cache` 传输层（Linux 宿主机支持完整 Mock 回归）。

---

## 目录结构

```text
metal2adreno/
├── README.md                          # 项目总览、100% 性能实证与构建验证指南
├── LICENSE                            # MIT License
├── THIRD_PARTY_NOTICES.md             # Mesa 25.0.7 共享底座与第三方声明
├── CMakeLists.txt                     # 顶层 CMake 构建入口
├── cmake/
│   ├── M2ACompilerFlags.cmake         # C11 严格告警与 tier1-asan / tier1-tsan / debug / release 配置
│   ├── M2AMesaPureC.cmake             # Mesa 25.0.7 纯 C 静态库导入与自动构建
│   └── toolchains/
│       ├── android-ndk30-aarch64.cmake # Android NDK API 30+ (arm64-v8a) 交叉工具链
│       └── ios-arm64e.cmake           # iOS 27+ (arm64e, minos 27.0) 交叉工具链
├── include/m2a/                       # 纯 C11 公共契约头（types / core / compiler / transport / ios_abi）
├── src/
│   ├── core/                          # Arena / TLSF VMA / Epoch 队列 / BO 池 / ResidencySet / DescHeap / Flush
│   ├── hw/{common,adreno,a7xx,a8xx}/  # CS 构造、统一 Adreno 分发、XML 寄存器 (A7xx & A840)、Compute / Blit / GMEM / Render
│   ├── air/                           # Apple AIR / metallib 解析与 NIR 前端
│   ├── compiler/                      # A7xx NIR 降阶、ir3 编译与 BLAKE3 磁盘缓存
│   ├── transport/                     # fake_a7xx.c (+ fake_a840) / android_kgsl.c / ios_adreno.c
│   └── plugin/                        # 非 ARC ObjC Metal2Adreno.bundle 外壳与 Linux 语法检查垫片
├── tools/
│   ├── gen_regs.py                    # 从 Mesa XML 生成 src/hw/a7xx/a7xx_regs.gen.h
│   ├── gen_a8xx_regs.py               # 从 Mesa XML 生成 src/hw/a8xx/a8xx_regs.gen.h (619 regs)
│   ├── check_a7xx.py                  # A7xx XML 一致性与禁用 A6xx/手写寄存器静态门禁
│   ├── check_a8xx.py                  # A8xx (Adreno 840) XML 与寄存器静态门禁
│   ├── build_mesa_purec.sh            # Mesa 25.0.7 纯 C11（零 C++）静态库构建脚本
│   ├── mac_build_ios.sh               # macOS 远端/本地 iOS 27.0 arm64e 构建与 Mach-O 检查脚本
│   ├── air_sweep.c                    # 离线 .metallib 语料编译覆盖扫描工具
│   └── m2a_probe/                     # 独立探针可执行程序（C01 / Render / GMEM / IOSurface / Compile）
├── tests/
│   ├── common/                        # 纯 C11 场景执行器、像素 Diff（ULP/LSB/PSNR/SSIM）与 C01-C12 场景集
│   ├── tier1_offline/                 # 宿主机单测、FakeA750 仿真器测试与 fuzz_air
│   └── tier2_render/                  # macOS Metal 金标准（macos_golden）与 Android KGSL 执行器（android_kgsl）
└── docs/                              # 架构、内存安全、A7xx 硬件、编译器、测试、性能与路线图文档
```

---

## 构建与验证命令

### 1. 宿主机 Tier 1 快速回归（`tier1-asan` / `tier1-tsan`，Clang + Mesa 纯 C）

```bash
# 1a. ASan + UBSan (tier1-asan) 构建与 test-tier1-fast
CC=clang cmake -B .cache/build-asan -G Ninja \
  -DM2A_PROFILE=tier1-asan \
  -DM2A_ENABLE_COMPILER=ON
cmake --build .cache/build-asan --target test-tier1-fast -j8

# 1b. ThreadSanitizer (tier1-tsan) 并发回归
CC=clang cmake -B .cache/build-tsan -G Ninja \
  -DM2A_PROFILE=tier1-tsan \
  -DM2A_ENABLE_COMPILER=ON
cmake --build .cache/build-tsan --target test-tier1-fast -j8

# 1c. A7xx XML 寄存器静态检查
python3 -B tools/check_a7xx.py

# 1d. 探针全量自检（FakeA750 与 iOS Mock 传输）
.cache/build-asan/tools/m2a_probe/m2a_probe --fake --all --json
.cache/build-asan/tools/m2a_probe/m2a_probe --all --json
```

> **提示**：如已在共享目录备好纯 C Mesa 产物树，可追加 `-DM2A_MESA_PUREC_DIR=/path/to/mesa-purec` 跳过首次自动构建。

### 2. Linux 宿主机 Objective-C 非 ARC 语法检查

```bash
for f in src/plugin/*.m; do
  clang -x objective-c -fno-objc-arc -fblocks -Wall -Wextra -Werror -Wshadow -Wformat=2 \
    -fsyntax-only -Iinclude -Isrc -Isrc/plugin "$f"
  clang -x objective-c -fno-objc-arc -fblocks -Wall -Wextra -Werror -Wshadow -Wformat=2 \
    -fsyntax-only -DM2A_ENABLE_COMPILER=1 -Iinclude -Isrc -Isrc/plugin "$f"
done
```

### 3. Android NDK r30 (`arm64-v8a`, `android-30`) 纯 C11 交叉构建

```bash
ANDROID_NDK_HOME=/path/to/android-ndk-r30 cmake -B .cache/build-android -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/android-ndk30-aarch64.cmake \
  -DM2A_PROFILE=release \
  -DM2A_ENABLE_FAKE_TRANSPORT=OFF \
  -DM2A_ENABLE_COMPILER=OFF
cmake --build .cache/build-android -j8
# 生成产物：.cache/build-android/tools/m2a_probe/m2a_probe 与
#           .cache/build-android/tests/tier2_render/android_kgsl/m2a_kgsl_runner
```

### 4. iOS 27+ `arm64e` 构建与零 C++ 产物验证

通过 `tools/mac_build_ios.sh` 在 macOS 构建端使用 `iPhoneOS27.0.sdk` 交叉编译 `m2a_probe.app/m2a_probe` 与 `Metal2Adreno.bundle/Metal2Adreno`，并自动运行 `file`、`lipo -info`、`otool -L`、`otool -l` 与 `nm -u`（强制校验 `arm64e`、`minos 27.0`、**0 `libc++` 依赖**、**0 C++ 运行时符号**）：

```bash
M2A_MAC_HOST=<mac-host> tools/mac_build_ios.sh \
  --enable-compiler \
  --mesa-dir /path/to/mesa-purec-ios-arm64e \
  --clean
```

---

## 当前已验证状态

| 验证维度 | 覆盖范围 | 当前状态 |
| :--- | :--- | :--- |
| **真机 iPadOS 27.2.1 (`0x6ba66d91`)** | 7 场景交互、UBWC 4.0、GMU 4-RB 抢占、Descriptor Prefetch (`ABI 11`) | **`119.9 FPS` 稳态 (`CC_DRAG`) · `99.2%` HW 抢占 · `0` 故障 (`fsr=0x400`)** |
| **Tier 1 ASan/UBSan (`test-tier1-fast`)** | `tier1_fast_unit`、`tier1_fast_sim`、`tier1_fast_fuzz_air`、`tier1_check_a7xx`、`tier1_probe_fake` | 已在宿主机全量通过（5/5） |
| **Tier 1 TSan (`test-tier1-fast`)** | 多队列 Epoch、Retire Worker、DescHeap、Compiler/Cache 并发回归 | 已在宿主机全量通过（5/5） |
| **`m2a_probe --all --json`** | `--caps`、`--c01`、`--render-smoke`、`--gmem-smoke`、`--iosurface-roundtrip`、`--compile-smoke` | `--fake` 与 `ios_adreno` Mock 均全绿 |
| **Linux ObjC 非 ARC 检查** | `src/plugin/*.m`（含与不含 `-DM2A_ENABLE_COMPILER=1`） | `-Werror -Wshadow` 0 告警通过 |
| **Android NDK r30 交叉构建** | `m2a_probe`、`m2a_kgsl_runner`（`android-30`、`arm64-v8a`、纯 C11） | 构建全通（37/37 目标） |
| **iOS 27+ `arm64e` 交叉构建** | `Metal2Adreno.bundle/Metal2Adreno`、`m2a_probe.app/m2a_probe`（含 Mesa 纯 C 编译器） | 已通过 SDK `-Werror` 构建与 `otool`/`nm` 零 C++ 校验 |

---

## 设计文档索引

| 文档 | 内容摘要 |
| :--- | :--- |
| [docs/reports/ios27.2.1-adreno750-100pct-rev46.md](docs/reports/ios27.2.1-adreno750-100pct-rev46.md) | **iPadOS 27.2.1 (`24B156`) GPU 100% 闭环与高性能报告**（`0x6ba66d91`：UBWC 4.0、4-RB HW 抢占、Descriptor Prefetch） |
| [docs/reports/ipados18.6.2-adreno750-120hz.md](docs/reports/ipados18.6.2-adreno750-120hz.md) | **iPadOS 18.6.2 (`22G100`) 120Hz 跨代实测报告**（`0x6bac40c1`：`120.0 FPS` `CC_DRAG`、`116.0 FPS` active、`896/896` HW 抢占） |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | 纯 C11 核心与 Mesa `25.0.7` 边界、`m2a_gpu_caps`/`bo_sync_cache`/`M2A_CAP_CLIENT_IOVA`、单调 Epoch 与单一 `m2a_retire_worker` |
| [docs/DECISIONS.md](docs/DECISIONS.md) | 架构决策记录（ADR-001..005）与待决问题 |
| [docs/MEMORY-SAFETY.md](docs/MEMORY-SAFETY.md) | 五层内存安全：Arena（ASan 投毒）、qslot 排空复用、先回收后 `@autoreleasepool`、4K/16K 页解耦与 Debug `pattern` |
| [docs/HW-A7XX.md](docs/HW-A7XX.md) | 8 Bindless Bases、永不搬移 `Set 3/4` Global Heaps、`Set 0` 环、缓存失效与 `ShaderWrite` UBWC 降级 |
| [docs/COMPILER-AIR.md](docs/COMPILER-AIR.md) | AIR → NIR → `ir3`、`[2 x i64]` 采样器、Mesa 纯 C 移植、UID 隔离缓存与 `air_sweep` |
| [docs/TESTING.md](docs/TESTING.md) | Tier 1（`fast`/`full`）/ Tier 2（预编译着色器 + 纯 C11 Runner vs macOS Golden）/ Tier 3 安全集成 |
| [docs/PERFORMANCE.md](docs/PERFORMANCE.md) | 性能算法（TLSF / PM4 预烘焙 / `ir3` Preamble / 延迟屏障 / GMEM 枚举）与反模式 |
| [docs/ROADMAP.md](docs/ROADMAP.md) | 性能预算、M0–M3 里程碑、当前已验证进度与单路线风险对策 |
| [docs/GLOSSARY.md](docs/GLOSSARY.md) | 核心图形与驱动术语速查表 |
| [docs/reports/README.md](docs/reports/README.md) | 分版本离线差分对比与真机验收报告索引（首版：[ios27.0.1-adreno750.md](docs/reports/ios27.0.1-adreno750.md)） |
