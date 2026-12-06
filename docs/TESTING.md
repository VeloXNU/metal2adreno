# 三级隔离测试体系（Offline → macOS vs Android → iOS 27+）

> **核心原则**：**离线优先，严格分层，物理隔离**。  
> 绝不用分钟级 iOS 整机重启去调试宿主机或 Android 侧秒级可定位的问题。三类测试在源码目录、CMake 目标与执行节拍上彻底分离，仅通过 `tests/common/` 共享**测试用例清单、预编译测试 `.metallib`、纯 C11 场景执行器与像素 Diff 引擎**。

---

## 1. 物理隔离与构建目标总览

```text
tests/
├── common/                         # [共享测试标准库与预编译测试资产 · 纯 C11]
│   ├── scenarios.json              # 12 类标准测试场景唯一清单（输入/着色器/宽高/格式/阈值）
│   ├── golden_sha256.json          # 各场景金标准 SHA256 校验清单（入库，用以检测 Golden 是否漂移）
│   ├── shaders/*.metallib          # macOS 预编译并显式例外入库的 C01-C12 测试着色器（供 Linux/Android 直接消费）
│   ├── m2a_scenario_runner.{h,c}   # 纯 C11 场景执行器（直接驱动 m2a.h，Android/Host 零 ObjC 跑 C01-C12）
│   └── m2a_pixel_diff.{h,c}        # 逐像素比对、ULP/LSB 误差、PSNR/SSIM、SHA256 校验库
├── tier1_offline/                  # [1级测试] 宿主机单元测试、仿真、Diff、Sweep 与 Fuzz
│   ├── CMakeLists.txt              # 分离 Target: test-tier1-fast (<2s) & test-tier1-full (夜间/合入前)
│   ├── fixtures/*.air              # 显式例外入库的精选离线 AIR 测试夹具
│   ├── unit/                       # Arena / VMA / Epoch 向量 / qslot 复用 / Global Heap / UBWC / GMEM
│   ├── sim/                        # FakeA750Transport 精准逻辑字节越界与 BV/BR 仿真 + Mutation Twins
│   ├── diff/                       # Turnip 参考 cffdump 逐寄存器流比对回归
│   ├── compiler/                   # Gate 0.1 air_sweep + 固定片段编译器校验
│   └── fuzz/                       # libFuzzer: fuzz_metallib / fuzz_air_bitcode / fuzz_shader_cache
├── tier2_render/                   # [2级测试] 跨平台渲染对比（macOS 金标准 vs Android 真机）
│   ├── macos_golden/               # Target: m2a_macos_golden (Apple Silicon macOS Metal.framework)
│   │   ├── CMakeLists.txt
│   │   └── goldens/                # 本地生成并放入共享缓存目录（已在 .gitignore 忽略，不入 Git）
│   └── android_kgsl/               # Target: m2a_kgsl_runner (Android NDK /dev/kgsl-3d0 + m2a_scenario_runner)
│       ├── CMakeLists.txt
│       └── run_tier2_android.sh    # adb push -> 真机执行 -> 自动 Diff macOS Golden + 对比 Turnip 耗时
└── tier3_ios/                      # [3级测试] iOS 27+ 系统集成与对比测试
    ├── probe/                      # Target: m2a-probe (单次启动批跑 C01-C12 + --bisect)
    └── system_ab/                  # 下游系统集成测试与安全非破坏性启动验证夹具
```

| 级别 | 子目标 | 依赖硬件 | 单轮耗时 | 运行策略 |
| :---: | :--- | :--- | :---: | :--- |
| **Tier 1** | **`test-tier1-fast`** | 零真机（Host） | **`< 2 秒`** | 每次改代码本地必跑（Unit + `FakeA750` + Mutation + 精选 AIR fixture） |
| **Tier 1** | **`test-tier1-full`** | 零真机（Host） | 数十秒–分钟 | 合入前 / 每日 CI（TSan 压测 + 全系统 `.metallib` `air_sweep` + Turnip `cffdump` Diff + 限时 `libFuzzer`） |
| **Tier 2** | **`test-tier2-macos`** / **`android`** | macOS + Android KGSL | **`1–5 秒`** | 纯 C11 驱动真 Adreno 7xx 出图，对比 macOS 金标准及 Android Turnip 耗时 |
| **Tier 3** | **`test-tier3-probe`** | iOS 27+ 真机 | 分钟级 | 仅在 Tier 1 + Tier 2 全绿后批跑 |

> **为什么入库 `shaders/*.metallib` 与 `fixtures/*.air`**：Linux 宿主机和 Android NDK 环境没有苹果 `metal` 编译器，因此由 `.gitignore` 显式放行 `tests/common/shaders/*.metallib` 与 `tests/tier1_offline/fixtures/*.air`（全局仍忽略其余临时/语料 `.metallib`/`.air`）。

---

## 2. 一级测试（Tier 1）：快速本地闭环 vs 完整回归（`tests/tier1_offline/`）

### 2.1 `test-tier1-fast`（`< 2 秒`，ASan + UBSan + `-ftrivial-auto-var-init=pattern`）
- **Core 单测**：`m2a_arena` 对齐与 ASan 投毒、64 位世代句柄、溢出检查宏、**多队列单调 Epoch 向量 + `queue_destroy` `O(1)` 槽位复用安全（验证 `queue_create` 不清零 `retired_epoch`）**、Global Descriptor Heaps（`Set 3`/`Set 4` + 缓存失效）、`Set 0` 64 B CoW Ring、`m2a_retire_worker` 先回收后派发、`fdl6` UBWC 4.0 参数及 `ShaderWrite` 降级、3 MiB GMEM Tile 切分。
- **`FakeA750Transport`（自洽动态地址窗口）+ Mutation Twins**：使用与真实硬件 IAS 位宽完全自洽的模拟 caps（例如 36-bit/39-bit `va_start`/`va_size`、`uche_trap_base`、`gmem_base`），按 **BO 逻辑字节大小 `logical_size`** 严格抓取 sub-page 1 字节越界、`CP_THREAD_CONTROL`（`BV`/`BR`/`BOTH`）状态机、禁止 A6xx 废弃包/寄存器、`Set 0..5` 越界与 128 B 着色器对齐。
- **轻量编译器回归**：直接读取 `tests/tier1_offline/fixtures/*.air` 运行 `air_to_nir + nir_validate + ir3`，确保核心编译路径毫秒级反馈。

### 2.2 `test-tier1-full`（合入前与夜间守护）
- **ThreadSanitizer（`-fsanitize=thread`）**：高压并发提交与单工复用 `m2a_retire_worker`/Global Heap/Cache/BO 池竞争回归；
- **全语料 `air_sweep`**：多进程扫完提取的 iOS 27+ 全量 `.metallib`；
- **Turnip 参考 `cffdump` Diff**：同一批最小绘制用例对比参考 Turnip `.rd` 解码输出；
- **限时 `libFuzzer`**：对 `.metallib` / AIR 解码器与**磁盘缓存文件解析器**跑指定时长 Fuzz（零崩溃、零 OOB）。

---

## 3. 二级测试（Tier 2）：macOS Metal 金标准 vs Android KGSL 真机对比（`tests/tier2_render/`）

1. **Apple Silicon macOS 离屏金标准（`macos_golden/`）**：由一台 Apple Silicon macOS 机器运行原生 `Metal.framework` 对 C01–C12 离线渲染生成 `goldens/*.raw` 与 `meta.json`，通过本地/共享缓存目录同步给 Android 对比端；**`.raw` 不入 Git（已写入 `.gitignore`），Git 仅入库 `scenarios.json` 与 `golden_sha256.json`** 用于检测 Golden 漂移。
2. **Android `/dev/kgsl-3d0` 纯 C11 真机执行端（`android_kgsl/`）**：`m2a_kgsl_runner` 链接 `tests/common/m2a_scenario_runner.c`（零 Objective-C 依赖），读取预编译 `tests/common/shaders/*.metallib` 直接驱动 `m2a.h` + `AndroidKgslTransport` 在真 Adreno 7xx GPU 上跑完 C01–C12，读回像素与 macOS 金标准自动 Diff，并对比同硬件 Android Vulkan (Turnip) GPU 耗时（单轮 1–2 秒）。

### 3.1 跨厂商精度与像素对比阈值

| 编号 | 场景类别 | 覆盖重点 | 对比 macOS 金标准精确容差 |
| :---: | :--- | :--- | :--- |
| **C01** | **Compute 计算** | • 整数/位运算/Atomic 归约/Barrier<br>• 浮点计算与 SIMD Shuffle | • 整数/位拷贝路径：**`max_abs_diff == 0`**（比特精确）<br>• 浮点路径：**`<= 1 ULP`**（允许跨厂商 FMA/舍入差异） |
| **C02** | **Clear & Blit** | BGRA8/RGBA16F/R8 清屏、纹理与缓冲拷贝 | **`max_abs_diff == 0`** |
| **C03** | **基础几何 Draw** | Indexed/Non-indexed、Top-left 规则、Negative Y-Scale | 内部像素 `== 0`，斜边次像素边界容差 ≤ `0.05%` 像素 `diff <= 1` |
| **C04** | **Alpha & sRGB Blend** | Premultiplied Alpha、BGRA8_sRGB、BlendColor | **`max_abs_diff <= 1 LSB`**，`PSNR >= 52 dB` |
| **C05** | **Depth & Stencil** | D32F、D24S8/S8 模板遮罩、Early-Z、Depth Bias | Stencil 掩码 **`== 0`**，颜色 **`<= 1 LSB`** |
| **C06** | **MRT 多渲染目标** | 4 路异构附件 + 混合 `Store` 与 `DontCare` | **`<= 1 LSB`**，`DontCare` 附件零越界污染 |
| **C07** | **Framebuffer Fetch** | `[[color(0)]]` 读取前序写入（Liquid Glass 核心） | **`<= 1 LSB`**，验证 CCU/Tex Cache 屏障 |
| **C08** | **MSAA 4x Memoryless** | 4x MSAA Memoryless RT + 硬件 Resolve | 边缘覆盖 `SSIM >= 0.995` / `PSNR >= 48 dB` |
| **C09** | **高分辨率高斯模糊链** | `2880×1800` 等平板分辨率降采样 + H/V 模糊 + 合成 | `BGRA8 <= 1 LSB`，`RGBA16F <= 2e-3`（≤ 2 ULP），零 NaN |
| **C10** | **NV12 / YCbCr** | 双平面 `R8 + RG8` 采样转 RGB | **`<= 1 LSB`**，`PSNR >= 50 dB` |
| **C11** | **纹理与采样器矩阵** | Linear/Nearest、Clamp/Repeat/Mirror、Mipmap、Cube/Array | texel 中心 `== 0`，双线性四分点 **`<= 1 LSB`** |
| **C12** | **Function Constants & Argument Buffer** | 4 分量常量特化 + `8 B` `MTLResourceID` Global Heap 索引 | **`max_abs_diff == 0`**（或按材质匹配 C04/C11） |

---

## 4. 三级测试（Tier 3）：iOS 27+ 系统集成与硬件安全纪律（`tests/tier3_ios/`）

### 4.1 批量探针与系统级 A/B
1. **`m2a-probe --all`（单次启动批跑）**：一次启动跑完 iOS IOKit 传输（含 `bo_sync_cache`）、`IOSurface`、`MTLSharedEvent` 跨队列同步及真实 `Metal.framework` C01–C12 全集，内置 `--bisect` 二分隔离异常开关。
2. **`system_ab/`（下游集成 A/B 对照）**：通过下游测试夹具切换目标进程，与原驱动做同机渲染精度、CPU 编码微秒数、GPU 耗时与内存占用对照。

### 4.2 Tier 3 硬件与工作区操作安全纪律
- 所有 Tier 3 上机测试必须且仅能通过下游安全测试队列与**临启引导（volatile RAM boot / non-destructive test runner）**执行；
- **严禁任何分区的永久刷写或擦除（如 `flash` / `erase`）**；
- **严禁放松、关闭或破坏设备端硬件看门狗保护及自动恢复机制**。

---

## 5. 主动探坑与加速验证三层流水线（Proactive Sweep & Differential Workflow）

> **目的**：消除“只靠人工/AI 肉眼排查代码、遇到真机卡死才被动修一个点”的分钟级慢循环，把编译器语义缺口、Adreno 硬件寄存器规则冲突与运行时静默降级**尽量提前在宿主机秒级批扫与结构化检查中集中暴露**。

### Layer 1：全量 iOS 27 `.metallib` 静态语料离线扫雷（Compiler & Feature Discovery）

1. **适用时机**：每次解锁新 iOS 子系统（Lock Screen / SpringBoard / UIKit / SceneKit / WebKit / MetalPerformanceShaders）前，以及修改 `src/air/` 后合入前。
2. **标准命令**：在 ASan 构建下对提取的 iOS 27 `.metallib` 全量语料（`.cache/gate0/air/corpus/`）执行并发扫雷：
   ```bash
   ./.cache/build-main-asan/m2a_air_sweep --jobs 10 --timeout 10 .cache/gate0/air/corpus/
   ```
3. **硬性门禁**：
   - **零崩溃门禁**：全量语料必须实现 **0 ASan 越界/UAF、0 SIGABRT / SIGSEGV**；前端尚不支持的特性必须通过 `air_error(...)` 结构化拒收，严禁直接 Abort 拖垮系统进程或测试批量进程。
   - **缺口排行榜**：按失败签名与框架（`QuartzCore`、`RenderBox`、`CoreImage`、`MercuryPosterExtension`、`SpringBoard`、`SceneKit` 等）统计 Top 阻塞特性与 PASS 率变化，指导离线编译器补齐优先级。

### Layer 2：Turnip FD750 硬件规则对照表 + `fake_a7xx` 离线守护 + 运行时静默降级遥测（HW & Plugin Guardrails）

不能仅靠纯静态人工/AI 读代码防漏，必须把已验证的 Adreno 750 (`0x43051401`) 硬件规则固化进 **`fake_a7xx` 离线仿真校验（`src/transport/fake_a7xx.c`）** 与 **`tools/check_a7xx.py`**，同时为运行时无法避免的未实现/降级路径保留“首次命中”告警：

1. **FD750 UBWC 规则**：
   - `has_8bpp_ubwc = false`：`cpp == 1` 格式（`R8` / `A8` / `S8`）严禁开启 UBWC（覆盖 `TEX_CONST`、`RB_MRT_BUF_INFO` 与 `RB_2D_DST_INFO`）；
   - `has_ubwc_linear_mipmap_fallback = true`：严禁强置 `tile_all = true` 覆盖线性尾端 Mip，线性 Mip 必须清除 `FLAG` bit 28 与 `TEX_CONST_7..10`；
   - 数组/立方体纹理 `TEX_CONST_9` 必须编码 `ubwc_layer_size >> 6`。
2. **寄存器与同步不变量**：
   - `RB_CCU_CNTL` 修改后必须跟随 `CP_WAIT_FOR_IDLE`；
   - `HLSQ_INVALIDATE_CMD`（`gfx_bindless` bits 17..24 / `cs_bindless` bits 9..16）必须严格发射在 `SP_*_BINDLESS_BASE` 写入之后，禁止先失效再更新基址；
   - Compute 启用 Bindless 时，`SP_CS_CONFIG` 中的 legacy `NTEX / NSAMP / NIBO` 必须清零；
   - 2D Blit 必须满足 `RB_2D_BLIT_CNTL == GRAS_2D_BLIT_CNTL`；
   - GMEM `RB_BLIT_SCISSOR` 仅可对非 `A7XX_TILE_LINEAR` 附件向上对齐 `16x4`，线性附件禁止对齐放大写越界；
   - GMEM Depth + Stencil 混合部分加载与清屏时，必须**先 Load 再 Clear**（禁止用 `else if` 跳过 Load）。
3. **Plugin 静默降级遥测（`M2A_DIAG_HIT`）**：
   - 对潜在静默吞掉语义或回退的路径（例如 `newSharedEventHandle` / `newSharedEventWithHandle:`、`encodeWaitForEvent:` 超时、未映射的 `MTLPixelFormat`、`fallback_shader_bo`、`compileFailed`、独立 depth+stencil 丢弃、超大/未对齐 Buffer Blit），通过进程级原子去重 `m2a_plugin_diag_hit` 仅在首次命中时输出一条 `M2A_DIAG_HIT` 到 `phase.log`；避免日志刷屏影响时序，同时一轮真机运行即可暴露隐性空桩。

### Layer 3：Turnip vs `metal2adreno` 行为 / 像素对照测试（Differential Oracle）

1. **宿主机与 Android 离线/真机像素对照（Tier 1 Diff + Tier 2）**：
   - 利用 `tools/m2a_diff_runner.py`、`m2a-air-diff` 与 Android `m2a_kgsl_runner`，在同一组 `Metal` 金标准 / C01–C12 用例下对比硬件出图与 Turnip 参照行为、耗时及功耗。
2. **NT01 同硬件系统级 A/B 对照（Tier 3）**：
   - 以同台 `NT01` 的 `desktop-common`（Turnip 基线，如 `bench-human-2m`）为行为与视觉参照 oracle：同等 `boot-args` 与触控剧本下，核对系统 `sw` 换帧速率、`backboardd` / `SpringBoard` 提交节拍、GPU 故障计数（要求 `tot_flt == 0`）、实拍视觉一致性（壁纸/渐变/时钟/圆角遮罩）与交互帧率。
