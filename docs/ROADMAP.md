# 性能预算、分期里程碑与当前验证状态

> 本文档为 **`metal2adreno` 单路线全自研 Adreno 7xx+ Direct PM4 驱动**制定驱动级性能预算、分期里程碑、当前已验证进展与单路线技术风险对策（配套算法落实细节见 [PERFORMANCE.md](PERFORMANCE.md)）。  
> 底层仅复用 **Mesa `25.0.7` 纯 C 编译器/布局/寄存器定义底座**，硬件后端全量自研 Direct PM4（无 Turnip 运行时，见 [DECISIONS.md](DECISIONS.md) ADR-002）。

---

## 1. 驱动级核心性能与质量预算

| 指标维度 | 目标预算 | 测量方式 |
| :--- | :--- | :--- |
| **单 CB 200 Draw CPU 编码延迟** | **`< 1.5 ms`** | Tier 1/2/3 高精度 CPU 剖析 |
| **高分辨率多 Pass 模糊 CPU 编码** | `2880×1800` 等复杂合成帧 **`< 2.0 ms`** | Tier 2 / Tier 3 端到端计时 |
| **热路径动态堆分配次数** | **`0 次`**（`malloc`/`calloc`/`realloc`/`free`/ObjC alloc） | 线性 Arena + 预烘焙 CSO 校验 |
| **Memoryless 与 DontCare 零冗余** | `MTLStorageModeMemoryless` **`0 B`** BO；`DontCare` **`0 次`** Store | `FakeA750Transport` + `m2a_probe --gmem-smoke` |
| **GPU 硬件执行耗时（对比同硅片 Turnip）** | `C09` 高分辨率多 Pass 模糊链与合成 Pass **持平或优于同芯片 Turnip** | Tier 2 Android KGSL 同频对照 |
| **安全与稳定性** | `test-tier1-fast` (ASan+TSan) 0 告警；0 GPU Hang / 0 SMMU Fault / 0 泄漏 | Tier 1 + 2 + 3 全量回归 |

---

## 2. 分期里程碑与当前实际状态

```text
  Gate 0 (离线摸底 · 已完成)
     └─ AIR 语料普查 (air_sweep) + _MTLDevice 动态子类化 / 0 新增 ivar SPI 策略定型
     ▼
  M0 (C11 骨架 + Mesa 25.0.7 纯 C + 离线仿真器 · 已完成)
     └─ 三端 CMake + Mesa 纯 C 零 C++ 静态库 + XML 寄存器生成 + tier1-asan/tsan + FakeA750
     ▼
  M1a (Sysmem 核心图形 + AIR->NIR->ir3 编译器 + C01..C06, C10..C12 · 已完成编码与 Tier 1/2 覆盖)
     └─ Global Descriptor Heaps (Set 3/4) + Set 0 + 端到端着色器缓存与渲染场景
     ▼
  M1b (3 MiB GMEM / BV-BR / UBWC 4.0 / MSAA 4x / FB Fetch · 已完成编码与插件接线)
     └─ a7xx_gmem_partition + Memoryless 0B + DontCare 跳过 Store + Set 5 FB Fetch + 插件端到端接入
     ▼
  M2 (iOS 27.0 arm64e 编译链 + m2a_probe --all · 工具链/Mach-O 校验已完成，待真机实测)
     └─ Metal2Adreno.bundle + m2a_probe.app (iPhoneOS27.0.sdk arm64e 零 libc++) 与 --gmem-smoke
     ▼
  M3 (WindowServer / CoreAnimation / 应用全面上线 · 后续阶段)
     └─ 系统级真机渲染压测、Metal 4 与长尾特性补齐
```

### 各阶段交付与验证详情

#### Gate 0：双维度离线普查（已完成）
- **AIR 普查与 `m2a_air_sweep`**：完成 iOS 着色器语料特征定位（`[2 x i64]` 内联采样器、Opaque Pointers、`4-vec` function constant、framebuffer fetch 等），并保留 `tools/air_sweep.c` 作为持续回归工具。
- **插件 SPI / ivar 策略**：确定 `_MTLDevice` 动态注册子类 **0 新增 ivar** + 旁表状态、`[super init]` 经 `objc_msgSendSuper` 调用以及动态探查 `_limits` 的安全方案。

#### M0：C11 骨架、Mesa `25.0.7` 纯 C 底座与 Tier 1 仿真（已完成）
- **纯 C11 Mesa 移植（`tools/build_mesa_purec.sh` + `cmake/M2AMesaPureC.cmake`）**：将 Mesa `25.0.7` `nir` / `ir3` / `fdl` / `freedreno_common` / `util` 编译为纯 C 静态库，**零 `.cpp`/`.cc`、零 `libc++`**。
- **XML 门禁与核心安全**：`tools/gen_regs.py` 与 `tools/check_a7xx.py` 校验 `src/hw/a7xx/a7xx_regs.gen.h` 与 Mesa XML 零漂移；`test-tier1-fast` 在 `tier1-asan`（ASan + UBSan + `-ftrivial-auto-var-init=pattern`）和 `tier1-tsan`（TSan）下均 **5/5 全绿**。

#### M1a：Sysmem 核心图形与端到端编译器（已完成）
- **编译器与缓存（`src/air/`、`src/compiler/`）**：打通 `.metallib` / LLVM bitcode → NIR → `ir3` ISA 与无密钥 BLAKE3-256 磁盘缓存（`0700` UID 隔离与防 TOCTOU）。
- **Sysmem 渲染与场景覆盖**：打通 Global Descriptor Heaps（`Set 3`/`Set 4`）、`Set 0` 阶段缓冲、Blend/Depth/Stencil/VertexInput CSO，以及 `tests/common/m2a_render_scenarios.c` + macOS 金标准 `tests/tier2_render/macos_golden/`（C01–C12）。

#### M1b：3 MiB GMEM、`BV`/`BR`、UBWC 4.0、MSAA 4x 与 FB Fetch（已完成硬件与插件接线）
- **A7xx 硬件编码（`src/hw/a7xx/a7xx_gmem.c`、`a7xx_render.c`、`a7xx_texture.c`）**：实现 3 MiB GMEM 枚举分块、`CP_THREAD_CONTROL` `BV`/`BR` 双线程与 VSC 32 管网、UBWC 4.0（`ShaderWrite` 自动降级）、MSAA 4x Resolve、`Memoryless` 0 B BO 与 `DontCare` 零 Store、以及 `Set 5` Framebuffer Fetch。
- **ObjC 插件接线（`src/plugin/`）**：`M2ATexture` 对 `MTLStorageModeMemoryless` 保持 0 B BO（`allocatedSize == 0`）并跳过冗余纹理槽分配；`M2ARenderPipelineState` 传递 `uses_fbfetch`；`M2ARenderCommandEncoder` 在首绘制或 `endEncoding` 时自动评估 `a7xx_render_plan_gmem`（超限时自动回落 Sysmem），并完整接线 `resolveTexture`、`setColorStoreAction:` / `setDepthStoreAction:` / `setStencilStoreAction:`、`tileWidth` / `tileHeight` 与 `isFramebufferReadSupported`。

#### M2：iOS 27.0 `arm64e` 构建链与 `m2a_probe`（构建与宿主机验证已完成，待 iOS 真机实测）
- **`tools/m2a_probe/m2a_probe.c`**：覆盖 `--caps`、`--c01`、`--render-smoke`、`--gmem-smoke`（验证 `a7xx_gmem_partition`、GMEM 超限回落 Sysmem 与 Memoryless/`DontCare` 零 Store）、`--iosurface-roundtrip` 与 `--compile-smoke`（`--all` 全绿）。
- **`iPhoneOS27.0.sdk` `arm64e` 产物校验（`tools/mac_build_ios.sh`）**：已验证 `Metal2Adreno.bundle/Metal2Adreno`（Mach-O `arm64e` bundle，`minos 27.0`）与 `m2a_probe.app/m2a_probe`（Mach-O `arm64e` executable，`minos 27.0`）在 `-Werror`、`-fno-objc-arc` 与 `--enable-compiler` 下构建通过，且 **`otool -L` 0 `libc++`、`nm -u` 0 C++ 符号**。
- **Android NDK r30 构建**：`m2a_probe` 与 `m2a_kgsl_runner` 通过 `cmake/toolchains/android-ndk30-aarch64.cmake` 纯 C11 交叉编译验证。
- **待真机项**：iOS 真机端 `m2a_probe --all` 与系统集成 A/B 验证尚待接入真实设备执行。

#### M3：WindowServer / CoreAnimation / 应用上线（规划阶段）
- 按真机实测反馈补齐 Metal 4 / 长尾 SPI 及合成帧优化，开展系统级压测与稳定性验收。

---

## 3. 单路线关键技术风险与工程对策

| 风险项 | 潜在影响 | 具体工程对策 |
| :--- | :--- | :--- |
| **Gen7 `BV`/`BR` 与缓存同步 Hang** | A7xx 双流或 CCU/UCHE 顺序错误导致硬件挂死 | Tier 1 状态机预检（`FakeA750Transport`）+ `m2a_flush_state` 延迟屏障 + `m2a_probe --gmem-smoke` 离线验证 |
| **UBWC 4.0 / `ShaderWrite` / Resolve 花屏** | 元数据偏移或 Compute 随机写导致采样错色 | 复用 Mesa `25.0.7` `fdl6` 布局 + `ShaderWrite` 自动禁用 UBWC + Tier 2 像素级 ULP/LSB Diff |
| **iOS `arm64e` EL0 `SIGILL` 或私有 SPI 不匹配** | 运行时异常指令或插件无法被 `Metal.framework` 实例化 | Mesa 纯 C 绕过 `ctr_el0` + 动态探查 `_MTLDevice` `_limits` ivar + 0 新增 ivar 旁表设计 |
| **多队列 `qslot` 复用、回调自死锁或页大小混用** | UAF、进程挂死或 `bo_import_host` 越界异常 | 单调 64-bit Epoch + `queue_destroy` 排空 + 先回收后进 `@autoreleasepool` + 解耦 4K GPU 页与 16K 宿主页 |

---

## 4. 纯 C11 与非 ARC 编码规范红线

1. C 目标统一启用 `-std=c11 -Wall -Wextra -Werror -Wshadow -Wconversion -Wstrict-prototypes -Wmissing-prototypes -Wformat=2`；Tier 1/Debug 开启 `-ftrivial-auto-var-init=pattern`，Release 开启 `-ftrivial-auto-var-init=zero`。
2. ObjC 插件统一启用 `-fno-objc-arc -fblocks -Wall -Wextra -Werror -Wshadow -Wformat=2`，严禁引入 `libc++` 或任何 C++ 运行时符号。
3. 合入前必过 `test-tier1-fast`（`tier1-asan` + `tier1-tsan`）、`python3 -B tools/check_a7xx.py`、Linux ObjC 语法检查与 Android/iOS 交叉构建验证。
4. 多步骤资源申请统一 `goto cleanup;`；`bo_cpu_unmap()` / `bo_vma_unmap()` / `CFRetain` 释放路径 100% 闭合。
