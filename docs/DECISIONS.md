# 架构决策记录与待决问题（ADR & Open Questions）

本文档记录 `metal2adreno` 的关键架构取舍及由 Gate 0 / M0 数据驱动决策的开放问题。

---

## 架构决策记录（ADRs）

### ADR-001：纯 C11 自研核心 + 非 ARC ObjC 外壳 + Mesa `25.0.7` 100% 纯 C 静态底座
- **决策**：全部 `metal2adreno` 自研核心模块采用标准 `-std=c11`，仅 `src/plugin/` 使用非 ARC Objective-C（`-fno-objc-arc`）；复用的 Mesa `25.0.7`（`libnir` / `libir3` / `libfdl` / `libmesa_util`）实测 `nir` 与 `ir3` 本身无 `.cpp` 运行时，只需将 `src/util/u_qsort.cpp`（Darwin `u_qsort_adapter`）替换为纯 C11 并排除非 Gallium 必需的 `u_qsort.cpp` / `texcompress_astc_luts*.cpp`，即可在 Linux/Android/Darwin 三端实现 **100% 纯 C 静态链接（0 `libc++` / `libstdc++`）**。
- **原因**：既保持与 Mesa `ir3`/`fdl`/`fd_dev_info` 的 1:1 C ABI 互通和极低系统注入体积，又彻底省去任何 C++ 桩或 `libc++` 依赖。

### ADR-002：单路线全自研 A7xx Direct PM4 驱动（复用 Mesa C 底座，无 Turnip 退路）
- **决策**：`src/hw/a7xx/` **全量自研**，复用 Mesa `25.0.7` 共享编译器/布局/寄存器定义底座（`nir`/`ir3`/`fdl`/`fd_dev_info`/`registers XML`）；Turnip（`src/freedreno/vulkan`，C++）**仅作离线 `cffdump` 参考与 Android 测速对照**，不保留 Turnip 运行时或热切换退路。
- **原因**：追求极致性能没有任何折中余地；Turnip 对外为 C++ Vulkan 接口，强行保留退路会重新引入本驱动旨在彻底消除的翻译层与 C++ 运行时包袱。风险通过分阶段工程节奏（M1a 先通 Sysmem → M1b 再攻 GMEM/UBWC 4.0）和三级测试稳扎消化。

### ADR-003：基址永不搬移的 Global Descriptor Heaps + 统一 64 B `Set 0` CoW 环
- **决策**：
  1. `Set 3`（纹理堆 `64 B/slot`）与 `Set 4`（采样器堆 `16 B/slot`）使用**基址永不搬移的连续分配**：`M2A_CAP_CLIENT_IOVA` 下先预留整段连续 GPU VMA（按需映射物理块进紧邻子区间），KGSL 下一次性分配固定上限连续 BO；增量填充新槽位后须伴随描述缓存失效刷新。
  2. `gpuResourceID` 高 32 位 `gen_tag` 仅用于 CPU 侧验证，GPU 索引依赖 Epoch 延迟槽位回收防悬空。
  3. `Set 0` 强制统一 **`64 B`（`BINDLESS_DESCRIPTOR_64B`）**（UBO `ldc` 自动只读前 2 dwords，与 64 B SSBO/Image `A6XX_IBO_0..15` 描述符共存不踩踏），并在 Pass 内绑定变更时采用 Copy-on-Write 从 `cb->desc_cs` Ring 分配新表。
- **原因**：Adreno 硬件 `SP_*_BINDLESS_BASE` 仅支持单段平坦连续虚拟数组，且单一寄存器的 `DESC_SIZE` 不能混装；App 往 Argument Buffer 写入的是 8 B ID 而非 64 B 描述符。

### ADR-004：全局单调 64-bit Epoch 向量 + `m2a_residency_set` + 单一多路复用 `m2a_retire_worker`
- **决策**：
  1. 设备全局维护单调递增 64-bit 软件提交纪元 `next_epoch` 与每 BO 向量 `last_epoch[M2A_MAX_QUEUES]`；`retired_epoch[]` 仅在设备创建时初始化为 0（**`queue_create()` 切勿清零**），`queue_destroy()` 只需 `wait_idle()` 追平即可 `O(1)` 复用 `qslot`。
  2. 传输层区分 `bo_alloc()`（支持内核定址如 KGSL）与 `bo_vma_map()`（`M2A_CAP_CLIENT_IOVA`），并增加 `bo_sync_cache()` 负责非 IO-Coherent 缓存同步。
  3. 每设备仅设 **1 条多路复用 `m2a_retire_worker`**：硬件退休后 **先** 推进 Epoch 与回收 Arena/BO，**再** 唤醒 `waitUntilCompleted`，**最后** 投递给 `src/plugin/` 的 `dispatch_queue_t` 在 `@autoreleasepool` 内执行 ObjC `completedHandlers`。
- **原因**：彻底解决 `qslot` 复用 UAF/泄漏、64 线程膨胀、回调自死锁、C 线程漏 `@autoreleasepool` 及 Android KGSL 兼容性问题。

### ADR-005：按 UID 隔离的防 TOCTOU 无密钥 BLAKE3-256 着色器缓存安全模型
- **决策**：废弃“特权独占跨进程秘密密钥”方案；普通进程严格限定 UID `0700` + `owner == geteuid()` + `O_NOFOLLOW` 目录，特权 WindowServer 严禁读取用户可写缓存；加载时先拷入私有内存再校对全字段 **无密钥 `BLAKE3-256`** 并执行硬件元数据硬边界复检。
- **原因**：避免特权密钥与普通应用沙盒权限矛盾，同时完整防堵跨进程注入、TOCTOU 与损坏数据。

---

## 待决问题（Open Questions）

| ID | 问题 | 验证路径 | 当前状态 / 决策点 |
| :---: | :--- | :--- | :--- |
| **OQ-01** | iOS 27+ 系统框架是否已广泛使用 **Metal 4（`MTL4CommandAllocator` / `MTLResidencySet` / `MTL4ArgumentTable`）**，以及加载第三方插件所需的 `_MTLDevice`/`IOGPUMetal*` `arm64e` 私有 SPI 与 ivar 契约全貌？ | **Gate 0.2**（已审计 27.0 实机桌面与插件二进制） | **已定案**：iOS 27 实机 WindowServer 100% 走 **Metal 3**（20 项 Metal 4 方法实现为 `0/20` 且零缺失选择器告警）；M2/M3 主攻 Metal 3 + 6 个 `ResidencySet` no-op + `forwardInvocation:` 零返回兜底；`_MTLDevice` 动态零增量 ivar 继承（不写死基类字节偏移），核心私有 SPI 清单已锁定 |
| **OQ-02** | iOS 27+ 系统 `.metallib` 中 `[2 x i64]` 内联采样器、`air.get_read_sampler`、`4-vec function_constant`、Opaque Pointer 与 Liquid Glass Intrinsics 各自占比？ | **Gate 0.1**（`292` `.metallib` / `44,247` 函数全语料 `air_sweep`） | **已量化（GO）**：`29,722` 入口原始直出 `ir3` 即达 **63.6%**（`QuartzCore` 非 Tile **90.1%**）；Top-4 P0 优先级锁定为 `air.get_read_sampler` (1,594)、`RenderBox` `4-vec FC`/`render_target` (64/82)、指针 `icmp`/`cast`/`fast_sincos` (1,943) 与 `llvm.{smin,smax,umin}`/`simd` (~2,800+) |
| **OQ-03** | **Android KGSL vs iOS 内核传输等价性与同步原语边界**：地址分配模型（`bo_alloc` 内核定址 vs `CLIENT_IOVA`）、Preamble 初始化、缓存同步及跨进程 `MTLEvent`/`MTLSharedEvent` 差异有多大？ | **M0/M2 传输对比核查 + M2 前置设计审查** | M0 标定 Tier 2→3 差异边界；M1b→M2 定案 Sync 原语 |
| **OQ-04** | **Adreno 750 硬件 `SP_*_BINDLESS_BASE` 实际槽位数量**（5 个 vs 6+ 个）？ | **静态核查 Mesa 硬件定义** | **已解决**：A6xx 为 5 个（`0..4`），**A7xx/A750 已扩至 8 个（`0..7`）**，因此 `Set 0..5` 合法；可选将 `Set 5` 折入保留槽以省寄存器 |
| **OQ-05** | **Apple TBDR 专属特性处理策略（Tile Shader / Imageblock / Raster Order Group）**：CoreAnimation 是否依赖它们？决定采用 GMEM 模拟、Compiler 降级还是明确拒绝。 | **Gate 0.1 + Gate 0.2** | **已定案**：实机全日志 `tile pipelines = 0, tile dispatches = 0`；只要声明 `supportsTileShaders=NO`、`supportsImageBlocks=NO` 并对 `RenderBox` 隐藏 `Apple3+`，CA 自动走常规 Pass；强制实现 **Framebuffer Fetch**（`isFramebufferReadSupported=YES`），拒绝 Tile/Imageblock 编码器 |
