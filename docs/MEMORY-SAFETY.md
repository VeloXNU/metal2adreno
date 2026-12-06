# 内存安全设计（CPU C11 运行时 + GPU SMMU/IOVA 纵深防御）

> **核心理念**：纯 C11 GPU 驱动同时管控 **CPU 进程内存** 与 **GPU SMMU/IOVA 显存**。内存安全依靠 **结构隔离（Arena + 世代句柄）+ 单调 Epoch 向量回收 + 先回收后派发的单一 `m2a_retire_worker` + 页大小解耦 Guard Page + Tier 1 双重 Sanitizer/Fuzzing**，在热路径零多余开销下系统性消灭 UAF、越界与泄漏。

---

## 1. 五层纵深防御总览

| 层级 | 防御对象 | 核心机制 | 热路径开销 |
| :---: | :--- | :--- | :---: |
| **L1** | CPU 结构安全 | Per-CB 线性 `m2a_arena`、64-bit 世代句柄、`m2a_cs_reserve`、CoW 描述符环、`@autoreleasepool` 隔离 | **零 `malloc`/极小** |
| **L2** | GPU SMMU / IOVA 安全 | **64-bit 单调 Epoch 向量**、`m2a_residency_set`、`bo_sync_cache`、`BoCpuUnmap` 状态机、页对齐 Guard Page | **`O(1)` 递增与检查** |
| **L3** | 编译期与静态分析 | `-Werror`、Debug `pattern` 暴露未初始化读 vs Release `zero` 防信息泄漏、`_Static_assert`、CSA | **零或极低** |
| **L4** | Tier 1 双重 ASan + Fuzz | CPU ASan/UBSan/TSan + Arena 投毒、`FakeA750Transport` 精确逻辑字节检查、`libFuzzer` 扫 AIR 与缓存 | **仅离线测试期** |
| **L5** | Release 与缓存防注入 | 入口溢出校验、UID `0700` 隔离 + 防 TOCTOU 无密钥 BLAKE3-256 校验（[COMPILER-AIR.md](COMPILER-AIR.md#4-着色器磁盘缓存安全与防注入设计p1-7-修复adr-005)） | **纳秒级分支** |

---

## 2. 第一层：CPU 侧结构性防呆与生命周期归属

1. **Per-CB 线性 `m2a_arena`（由单一 `m2a_retire_worker` 先回收）**
   - 帧编码热路径一切瞬态结构均从 `cb->arena` 线性切出，**严禁单独 `free()`**。
   - **严格回收顺序（防死锁）**：硬件 Fence 退休后，设备唯一的 **`m2a_retire_worker`** 必须 **先** 推进 `device->retired_epoch[qslot]`、回收 `bo_refs` / Global Heap 延迟槽、调用 `m2a_arena_reset()`（Tier 1 ASan 构建下主动 `ASAN_POISON_MEMORY_REGION` 投毒）并唤醒 `waitUntilCompleted`，**最后** 才把轻量完成通知投递至 `src/plugin/` 的 `dispatch_queue_t`，在 **`@autoreleasepool`** 块内执行 Objective-C `completedHandlers`（C 工作线程绝不接触 ObjC `id` 或用户 Block）。
2. **`Set 0` / `Set 1` Copy-on-Write 描述符环**
   - 同一 Pass 内高频调用 `setVertexBufferOffset:`、`setBytes:` 等修改绑定时，从 `cb->desc_cs` Ring BO Copy-on-Write 切出新 `64 B` 描述符表块，绝不覆盖前序 Draw 的描述符表。
3. **64-bit 世代句柄与安全算术**
   - 跨边界使用 `{ idx:32, gen:32 }` 世代句柄 + 原子引用计数；所有偏移/跨距/大小计算全部使用 `__builtin_add_overflow` / `__builtin_mul_overflow`；多步资源申请统一走 `goto cleanup;`。

---

## 3. 第二层：GPU 显存安全（Epoch 向量 + 槽位复用安全 + 页大小解耦）

### 3.1 单调 64-bit 提交 Epoch 向量与 `qslot` `O(1)` 复用安全（ADR-004）
- 绝不使用会随新队列从 1 重新计数的局部 Fence 做 BO 回收基准。设备维护全局单调递增的 64-bit 软件纪元 **`device->next_epoch`**，每个 BO 记录 `bo->last_epoch[M2A_MAX_QUEUES]`；`device->retired_epoch[0..M2A_MAX_QUEUES-1]` **仅在 `m2a_device_create()` 时初始化一次为 0，切勿在 `queue_create()` 时清零**。
- 当 `queue_destroy()` 释放 `qslot` 时，只需先阻塞 `wait_idle()` 让 `device->retired_epoch[qslot]` 追平该队列最后一次提交的 `epoch`，之后即可 **`O(1)` 直接复用该槽位**（无需扫描全量 BO：池中旧 BO 的旧 `last_epoch[qslot]` 天然 `<= retired_epoch[qslot]`，新队列拿到的 `epoch` 天然更大）。
- **彻底杜绝复用到同一 `qslot` 后因旧 Fence 数值残留或误重置为 0 引起的 GPU UAF 或永久泄漏。**
- **`gpuResourceID` `gen_tag` 边界**：高 32 位 `gen_tag` 仅用于 CPU 侧句柄检验；GPU 侧防悬空句柄完全由 Epoch 门控延迟释放 `Global Heap` 槽位兜底。

### 3.2 `M2A_GPU_PAGE_SIZE (4 KiB)` vs 宿主 `host_page_size` 严格解耦
- GPU SMMU 页恒为 `4096`，而宿主 OS 页 `caps.host_page_size` 在 iOS/macOS `arm64e` 上为 `16384`、在 Linux/Android 上为 `4096` 或 `16384`。
- `bo_import_host` 钉页、`mmap` 与物理 BO 分配按 `caps.host_page_size` 向上对齐；尾部未映射 Guard Page 保留 `MAX(M2A_GPU_PAGE_SIZE, caps.host_page_size)` 大小，保证两端页边界永不打架。

### 3.3 Guard Page 精准语义 + `bo_sync_cache` + `BoCpuUnmap`
- **页边界越界拦截**：4 KiB/16 KiB 尾部未映射 Guard Page 捕获的是**超出页对齐物理页末尾的 GPU 越界读写**（Debug 可选开启逻辑尾部贴齐页末以抓微小溢出）；针对逻辑 `logical_size` 末尾 sub-page（如 1 字节）越界，由 Tier 1 `FakeA750Transport` 离线精确拦截。
- **缓存同步与映射状态机**：非 IO-Coherent 的导入表面（`IOSurface`）提交前调 `bo_sync_cache(CLEAN)`，CPU 读回前调 `bo_sync_cache(INVALIDATE)`；`m2a_bo_destroy()` 无条件先 `bo_cpu_unmap()` 再 `bo_vma_unmap()`（若 `CLIENT_IOVA`）与 `bo_free()`。
- **只读隔离**：着色器 BO 与 Global Descriptor Heaps（`Set 3`/`Set 4`）均以 `READ_ONLY` 映射进 GPU。

---

## 4. 第三层：编译期与静态分析

- 全 C11 模块强制 `-std=c11 -Wall -Wextra -Werror -Wshadow -Wconversion -Wstrict-prototypes`（第三方 Mesa `libnir` C++ 单元受控 `-fno-exceptions -fno-rtti -nostdinc++`）；
- **Tier 1 / Debug**：使用 **`-ftrivial-auto-var-init=pattern`**（配合 `clang --analyze` / MSan），暴露而非掩盖未初始化读；
- **Release**：使用 **`-ftrivial-auto-var-init=zero`**，防止栈残余信息泄漏。

---

## 5. 第四层 & 第五层：Tier 1 双重 ASan、Fuzzing 与磁盘缓存安全

- Tier 1 开启 ASan/UBSan（含 `m2a_arena` 投毒）、TSan、`FakeA750Transport` 逻辑字节边界校验，以及针对 `.metallib`/AIR 解码与磁盘缓存解析的 `libFuzzer`。
- 磁盘着色器缓存的 UID `0700` 权限隔离、特权进程禁读用户可写路径、防 TOCTOU 无密钥 `BLAKE3-256` 校验与元数据二次硬边界检查，详见 [COMPILER-AIR.md](COMPILER-AIR.md#4-着色器磁盘缓存安全与防注入设计p1-7-修复adr-005)。
