# metal2adreno

> **面向 iOS 27+ / iPadOS 27+ 的通用、性能优先、纯 C11 原生 Metal → Adreno GPU 驱动**

`metal2adreno` 是一个从零干净构建的原生用户态 Metal GPU 驱动（Clean-room 核心），直接将 Apple `Metal.framework` 的渲染、计算与传输语义编码为 Qualcomm Adreno A7xx+ GPU 原生 PM4 命令流与 `ir3` 机器码，**单路线全自研 A7xx+ Direct PM4 硬件后端、无 Metal → Vulkan 运行时翻译层**。

项目在编译器与布局底层复用 **Mesa `25.0.7` 纯 C 共享底座（`nir` / `ir3` / `fdl` / `freedreno_common` / `util` / `registers XML` —— 通过 `tools/build_mesa_purec.sh` 以零 `.cpp`/`.cc`、零 `libc++` 方式构建静态库）**，并在工程方法上配合离线仿真、XML 寄存器校验、`m2a_air_sweep` 与多级测试矩阵（见 [docs/DECISIONS.md](docs/DECISIONS.md)）。

---

## 核心架构与已实现能力

1. **纯 C11 自研核心 + 非 ARC Objective-C 插件外壳**
   - 核心运行时与硬件编码模块 100% 标准 **C11**（`src/core/`、`src/hw/`、`src/air/`、`src/compiler/`、`src/transport/`），严格启用 `-std=c11 -Wall -Wextra -Werror -Wshadow -Wconversion -Wstrict-prototypes`。
   - 仅 `src/plugin/` 保留极薄 **非 ARC Objective-C（`.m`，`-fno-objc-arc`）** 外壳，通过动态子类化 `_MTLDevice`（0 新增 ivar + 旁表状态）与 `NSObject` 基类实现 `MTLDevice`、`MTLCommandQueue`、`MTLCommandBuffer`、`MTLRenderCommandEncoder`、`MTLComputeCommandEncoder`、`MTLBlitCommandEncoder`、`MTLTexture`（含 `IOSurfaceRef` 与 `MTLStorageModeMemoryless`）、`MTLResidencySet`、`MTLSharedEvent` 等核心协议。
2. **Adreno 7xx+ (Gen7) Direct PM4 渲染与计算引擎**
   - **Sysmem + M1b 3 MiB GMEM Tile 渲染**：`a7xx_gmem_partition()` 与 `a7xx_render_plan_gmem()` 自动评估 GMEM 分块（超出 GMEM 约束时自动回落 Sysmem），支持 `BV`/`BR` 双线程分桶（`CP_THREAD_CONTROL` + VSC 32 管网）、`MTLStorageModeMemoryless`（`0 B` BO）、`MTLStoreActionDontCare`（跳过 GMEM Store）、MSAA 4x Resolve、`isFramebufferReadSupported` / `Set 5` Framebuffer Fetch 与 `fdl6` UBWC 4.0（`ShaderWrite` 自动降级）。
   - **Bindless 与描述符堆**：基址永不搬移的 Global Descriptor Heaps（`Set 3` 64 B 纹理 / `Set 4` 16 B 采样器）+ 阶段缓冲区 `Set 0` + `Set 5` 内部 FB Fetch 槽位，配合单调 64-bit 提交 Epoch 向量与 `m2a_flush_state` 延迟屏障。
3. **纯 C11 AIR → NIR → `ir3` 编译器与磁盘着色器缓存**
   - `src/air/` 解析 Apple Metal `.metallib` / LLVM bitcode 并降阶为 NIR；`src/compiler/` 执行 A7xx Bindless 降阶、`ir3` 机器码生成（`128 B` 对齐）与无密钥 BLAKE3-256（`0700` UID 隔离、防 TOCTOU）磁盘缓存。
4. **跨平台传输后端与五层内存安全**
   - `FakeA750Transport`（`src/transport/fake_a7xx.c`）：离线精确字节越界、PM4/A7xx 合法性与 BV/BR 状态机仿真。
   - `AndroidKgslTransport`（`src/transport/android_kgsl.c`）：面向 Android `/dev/kgsl-3d0` 的纯 C11 执行传输。
   - `IosAdrenoTransport`（`src/transport/ios_adreno.c`）：面向 iOS 的 `IOConnectCall*` / `IOSurface` / `CLIENT_IOVA` / `bo_sync_cache` 传输层（Linux 宿主机支持完整 Mock 回归）。

---

## 目录结构

```text
metal2adreno/
├── README.md                          # 项目总览与构建验证指南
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
│   ├── hw/{common,a7xx}/              # CS 构造、XML 生成寄存器、Compute / Blit / Texture / Pipeline / GMEM / Render
│   ├── air/                           # Apple AIR / metallib 解析与 NIR 前端
│   ├── compiler/                      # A7xx NIR 降阶、ir3 编译与 BLAKE3 磁盘缓存
│   ├── transport/                     # fake_a7xx.c / android_kgsl.c / ios_adreno.c
│   └── plugin/                        # 非 ARC ObjC Metal2Adreno.bundle 外壳与 Linux 语法检查垫片
├── tools/
│   ├── gen_regs.py                    # 从 Mesa XML 生成 src/hw/a7xx/a7xx_regs.gen.h
│   ├── check_a7xx.py                  # A7xx XML 一致性与禁用 A6xx/手写寄存器静态门禁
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

### 4. iOS 27.0 (`arm64e`, `minos 27.0`) 构建与零 C++ 产物验证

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
| **Tier 1 ASan/UBSan (`test-tier1-fast`)** | `tier1_fast_unit`、`tier1_fast_sim`、`tier1_fast_fuzz_air`、`tier1_check_a7xx`、`tier1_probe_fake` | 已在宿主机全量通过（5/5） |
| **Tier 1 TSan (`test-tier1-fast`)** | 多队列 Epoch、Retire Worker、DescHeap、Compiler/Cache 并发回归 | 已在宿主机全量通过（5/5） |
| **`m2a_probe --all --json`** | `--caps`、`--c01`、`--render-smoke`、`--gmem-smoke`、`--iosurface-roundtrip`、`--compile-smoke` | `--fake` 与 `ios_adreno` Mock 均全绿 |
| **Linux ObjC 非 ARC 检查** | `src/plugin/*.m`（含与不含 `-DM2A_ENABLE_COMPILER=1`） | `-Werror -Wshadow` 0 告警通过 |
| **Android NDK r30 交叉构建** | `m2a_probe`、`m2a_kgsl_runner`（`android-30`、`arm64-v8a`、纯 C11） | 构建全通（37/37 目标） |
| **iOS 27.0 `arm64e` 交叉构建** | `Metal2Adreno.bundle/Metal2Adreno`、`m2a_probe.app/m2a_probe`（含 Mesa 纯 C 编译器） | 已通过 `iPhoneOS27.0.sdk` `-Werror` 构建与 `otool`/`nm` 零 C++ 校验 |

---

## 设计文档索引

| 文档 | 内容摘要 |
| :--- | :--- |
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
