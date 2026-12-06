# `metal2adreno` 总体架构设计（Pure C11 Core · Performance First）

> **设计目标**：为 iOS 27+ / iPadOS 27+ 与 Qualcomm Adreno 7xx+ 构建一个**单路线自研、零翻译冗余、零热路径堆分配、全平台可离线验证**的原生用户态 Metal GPU 驱动。  
> **首期参考硬件**：Adreno 750（`chip_id = 0x43051401`，Gen7 / 3 MiB GMEM / UBWC 4.0），运行参数（VA 窗口、`gmem_base`、`uche_trap_base`）完全以运行时 `query_caps()` 为准。  
> 相关文档：[MEMORY-SAFETY.md](MEMORY-SAFETY.md) · [DECISIONS.md](DECISIONS.md) · [GLOSSARY.md](GLOSSARY.md)

---

## 1. 语言定位与 Mesa `25.0.7` 底座构建边界（ADR-001 / ADR-002）

为把窗口合成与重负载 Metal 的 CPU 命令编码耗时压至下限，本驱动明确采用**单路线自研 A7xx Direct PM4 驱动 + 复用 Mesa `25.0.7` 共享底座（Turnip C++ Vulkan 仅作外部 `cffdump` 参考与 Android 测速对照，绝不进入运行时或退路）**：

| 层次 | 源码归属 | 编译形态与运行时依赖 | 复用方式 |
| :--- | :--- | :--- | :--- |
| 着色器中间表示 | Mesa `src/compiler/nir` | **纯 C**（Gate 0.1 实证：0 个 `.cpp` 运行时文件，替换 `u_qsort.cpp` 后**终产物零 `libc++` 依赖**） | **直接静态链接**（`libnir.a`） |
| Adreno ISA 编译器 | Mesa `src/freedreno/ir3` | 纯 C | **直接静态链接**（`libir3.a`） |
| 纹理布局 / UBWC | Mesa `src/freedreno/fdl` | 纯 C（`fdl6_layout`） | **直接静态链接** |
| 设备参数与芯片表 | Mesa `src/freedreno/common` | 纯 C（`fd_dev_info`） | **直接静态链接** |
| 寄存器 XML & 解码 | Mesa `src/freedreno/registers`, `decode` | XML + 纯 C | **生成头文件 + 离线 `cffdump` Diff** |
| Metal 前端 & AIR | `metal2adreno` `src/plugin/` & `src/air/` | 非 ARC ObjC（`.m`）+ 纯 C11 | **自研** |
| **Gen7+ PM4 后端** | **`metal2adreno` `src/hw/a7xx/`** | **纯 C11** | **全量自研 Direct PM4** |

### 自研工程约束
1. **所有自研核心代码 100% 纯 C11（`-std=c11 -Wall -Wextra -Werror`）**；唯一 Objective-C 仅限 `src/plugin/` 极薄 **非 ARC（`-fno-objc-arc`）** 外壳。
2. **热路径零堆分配**：Encoder 编码期禁止 `malloc`/`calloc`/`realloc`/`free`；一切瞬态数据结构从 CommandBuffer 独占的线性 `m2a_arena` 切出；单 Draw PM4 构包全部写成 `static inline` 直写 `m2a_cs`；虚表仅在 Device/Pass/Submit 粗粒度边界使用。

---

## 2. 分层架构图

```mermaid
flowchart TB
    APP["iOS 27+ 客户进程 (Metal 3 / Metal 4: WindowServer / CoreAnimation / UIKit / Apps)"]
    PLUGIN["src/plugin/ — 极薄非 ARC ObjC (.m)\nM2ADevice / Queue / CB / Encoders / MTLResidencySet / Heap / SharedEvent\n私有 dispatch_queue_t (@autoreleasepool 内执行 completedHandlers)"]

    subgraph CORE["纯 C11 自研核心 (Zero libc++ / Zero OS Kernel Assumptions)"]
        CAPI["include/m2a/ & src/core/\nm2a_device (单调 64-bit Epoch) / m2a_queue / m2a_retire_worker (单设备多路复用)\nm2a_cmdbuf / m2a_arena / m2a_vma / m2a_bo_pool / m2a_residency_set / m2a_desc_heap"]
        AIR["src/air/ — AIR Bitcode -> NIR (iOS 27+ Opaque Ptr + Liquid Glass)"]
    end

    subgraph COMP["编译与防注入缓存 (Mesa 25.0.7 纯 C 零 libc++ 静态库)"]
        IR3["src/compiler/\nNIR Bindless + Global Heap 重写 + ir3 + UID 隔离 BLAKE3 校验缓存"]
    end

    subgraph HW["src/hw/ — 自研 Adreno 硬件后端 (m2a_hw_ops)"]
        A7XX["src/hw/a7xx/\nXML 寄存器 / PM4 / BV-BR / Global Descriptor Heaps / 3 MiB GMEM / UBWC 4.0"]
    end

    subgraph TR["src/transport/ — 跨平台传输后端 (m2a_transport_ops)"]
        T1["fake_a7xx\n[Tier 1 宿主机 + GPU ASan]"]
        T2["android_kgsl\n[Tier 2 /dev/kgsl-3d0 内核分配 IOVA]"]
        T3["ios_adreno\n[Tier 3 Client IOVA + Cache Sync]"]
    end

    APP -->|Metal 3/4 API & SPI| PLUGIN
    PLUGIN -->|64-bit 世代句柄 + C11 直调| CAPI
    CAPI -->|完成通知派发| PLUGIN
    PLUGIN -->|.metallib / bitcode| AIR
    AIR -->|Mesa NIR| IR3
    CAPI --> A7XX
    IR3 -->|m2a_shader_bin| A7XX
    A7XX -->|m2a_ib[] + Sync Points| T1
    A7XX -->|m2a_ib[] + Sync Points| T2
    A7XX -->|m2a_ib[] + Sync Points| T3
```

---

## 3. 核心 C11 契约：`m2a_gpu_caps`、`m2a_transport_ops` 与多队列 Epoch

为同时干净兼容 **支持用户态选址的 iOS / 仿真后端（`M2A_CAP_CLIENT_IOVA`）** 与 **内核自主分配 `gpuaddr` 的 Android `/dev/kgsl-3d0`（不接受 `fixed_iova`）**，传输契约严格区分分配、VA 映射与 CPU 缓存同步（ADR-004 / P0-3 修复）：

```c
#define M2A_MAX_QUEUES      32u
#define M2A_GPU_PAGE_SIZE   4096u  /* Adreno GPU SMMU 页固定为 4 KiB，与 host_page_size 严格解耦 */

enum m2a_caps_flags {
    M2A_CAP_CLIENT_IOVA      = 1u << 0, /* true: 支持 bo_vma_map 指定 IOVA; false: 内核定址 (KGSL) */
    M2A_CAP_HOST_IMPORT      = 1u << 1, /* 支持导入宿主内存/IOSurface */
    M2A_CAP_IO_COHERENT      = 1u << 2, /* 硬件支持 IO-Coherent，无需手动 bo_sync_cache */
    M2A_CAP_POST_SUBMIT_NOTE = 1u << 3, /* 支持提交后通知 */
};

enum m2a_cache_sync_dir {
    M2A_CACHE_CLEAN      = 1u, /* CPU -> GPU 提交前刷出 CPU 脏缓存行 */
    M2A_CACHE_INVALIDATE = 2u, /* GPU -> CPU 读取前失效 CPU 缓存行 */
};

struct m2a_gpu_caps {
    uint32_t chip_id;
    uint32_t gpu_id;
    uint32_t gmem_bytes;
    uint64_t gmem_base;        /* 完全由后端上报，KGSL 与 iOS 内核各有不同 */
    uint64_t uche_trap_base;   /* 完全由后端上报，必落入硬件实际 IAS 位宽内 */
    uint64_t va_start;         /* 运行时真实 GPU VA 窗口起点 */
    uint64_t va_size;          /* 运行时真实 GPU VA 窗口大小（36-bit 或 39-bit） */
    uint32_t host_page_size;   /* 运行时由 sysconf(_SC_PAGESIZE) 获取：Darwin arm64e 16K, Linux 4K/16K */
    uint32_t highest_bank_bit;
    uint32_t ubwc_swizzle;
    uint32_t macrotile_mode;
    uint32_t ubwc_version;
    uint32_t cap_flags;
};

struct m2a_sync_point {
    uint64_t sync_id;
    uint64_t value;
};

struct m2a_bo {
    uint64_t             handle;
    uint64_t             iova;        /* 映射后的 GPU VA */
    uint64_t             logical_size;/* API 请求逻辑字节数（Fake GPU 用于抓 1B 越界） */
    uint64_t             alloc_size;  /* align_up(logical_size, host_page_size) */
    void                *cpu_ptr;
    uint32_t             cpu_token;
    uint32_t             flags;
    bool                 cpu_mapped;
    bool                 vma_mapped;
    atomic_uint_fast32_t refcnt;
    uint64_t             last_epoch[M2A_MAX_QUEUES]; /* 设备级单调递增软件提交纪元，杜绝 qslot 复用冲突 */
};

struct m2a_transport_ops {
    m2a_status_t (*query_caps)(void *ctx, struct m2a_gpu_caps *out);

    /* 物理 BO 分配（不含 fixed_iova，KGSL 直接在此返回内核选定的 bo->iova） */
    m2a_status_t (*bo_alloc)(void *ctx, uint64_t bytes, uint32_t flags, struct m2a_bo *out);
    /* 仅 M2A_CAP_CLIENT_IOVA 后端调用：将 BO 全部或局部物理块映射至连续 VMA 子区间 */
    m2a_status_t (*bo_vma_map)(void *ctx, struct m2a_bo *bo, uint64_t bo_off,
                               uint64_t iova, uint64_t map_bytes, uint32_t prot_flags);
    void         (*bo_vma_unmap)(void *ctx, struct m2a_bo *bo, uint64_t iova, uint64_t map_bytes);

    m2a_status_t (*bo_import_host)(void *ctx, void *host_addr, uint64_t bytes,
                                   uint32_t flags, struct m2a_bo *out);
    void *       (*bo_cpu_map)(void *ctx, struct m2a_bo *bo);
    void         (*bo_cpu_unmap)(void *ctx, struct m2a_bo *bo);
    /* CPU Cached <-> GPU Non-Coherent 同步（IOSurface 提交前 Clean、读回前 Invalidate） */
    void         (*bo_sync_cache)(void *ctx, struct m2a_bo *bo,
                                  uint64_t offset, uint64_t bytes, uint32_t dir);
    void         (*bo_free)(void *ctx, struct m2a_bo *bo);

    m2a_status_t (*queue_create)(void *ctx, uint32_t priority, uint32_t *out_qslot, uint64_t *out_qid);
    void         (*queue_destroy)(void *ctx, uint32_t qslot, uint64_t qid);
    m2a_status_t (*submit)(void *ctx, uint64_t qid,
                           const struct m2a_ib *ibs, uint32_t ib_count,
                           const struct m2a_sync_point *waits, uint32_t wait_count,
                           const struct m2a_sync_point *signals, uint32_t signal_count,
                           uint64_t *out_fence);
    m2a_status_t (*wait_fence)(void *ctx, uint64_t qid, uint64_t fence, uint64_t timeout_ns);
    uint64_t     (*read_timestamp)(void *ctx);
    void         (*set_priority)(void *ctx, uint32_t fg, uint32_t bg);
    void         (*send_note)(void *ctx, uint32_t kind, const uint32_t *words, uint32_t count);
};
```

---

## 4. 内存与页面解耦模型：VMA、`ResidencySet`、Cache Sync 与 Global Heaps

1. **GPU 4 KiB 页 vs 宿主 `host_page_size`（P2-10 修复）**
   - Adreno GPU SMMU 页恒为 **`M2A_GPU_PAGE_SIZE = 4096`**，而 iOS/macOS `arm64e` 宿主内核页为 **`16384`**（Android/Linux 可为 `4096` 或 `16384`）。
   - 所有 CPU `mmap`、`bo_import_host` 钉页区间与物理 BO 向上对齐均采用运行时 `caps.host_page_size`；GPU 虚拟区间切分、Guard Page 最小对齐则保证为 `MAX(M2A_GPU_PAGE_SIZE, caps.host_page_size)`（SMMU 映射下统一保留至少 `host_page_size` 作为未映射 Guard，避免宿主与 GPU 页对齐冲突）。
2. **动态 VMA 窗口与永不搬移的 Global Descriptor Heaps**
   - 在 `M2A_CAP_CLIENT_IOVA` 下，`m2a_vma_alloc` 在 `[caps.va_start, caps.va_start + caps.va_size)` 内切分 Low/Instruction Zone、Standard Zone、High-VA/Read-Only Zone 及 **连续大段保留给 Global Descriptor Heaps 的固定 VMA 窗口**（扩容只追加 `bo_vma_map()`，基址永不动）。
   - 在 KGSL（无 `M2A_CAP_CLIENT_IOVA`）下，由内核直接定址 BO 并以固定上限连续 BO 初始化 Global Heaps。
3. **显式 `m2a_residency_set` + 多队列 64-bit Epoch**
   - 适配 Metal 4/3.2 `MTLResidencySet`：通过版本号增量同步所有常驻 BO 与 Global Heaps；提交时按设备级 **单调递增 64-bit 软件提交纪元 `epoch = ++device->next_epoch`** 写入 `bo->last_epoch[qslot]`。
   - **彻底杜绝 `qslot` 复用期 UAF / 永久泄漏（`O(1)` 复用）**：`device->retired_epoch[0..M2A_MAX_QUEUES-1]` 仅在 `m2a_device_create()` 时**唯一一次初始化为 0**，**严禁在 `queue_create()` 里重新清零 `retired_epoch[qslot]`**！由于 `next_epoch` 全设备严格单调递增，销毁队列执行 `queue_destroy()` 时只需先等待该队列在途任务全部退休（`wait_idle` 使 `retired_epoch[qslot]` 追平该队列最后一次提交的 `epoch`），后续复用该 `qslot` 的新队列拿到更大的 `epoch`，池中残留 BO 的旧 `last_epoch[qslot]` 天然 `<= retired_epoch[qslot]`——**无需遍历清零全量 BO，即达 `O(1)` 绝对安全复用**。
4. **`MTLStorageModeMemoryless`、`IOSurface` 与 `bo_sync_cache`**
   - `Memoryless` 附件无物理 BO（`bo == NULL`），强制 GMEM。
   - `bo_import_host` 导入 `IOSurface` 后，若未设置 `M2A_CAP_IO_COHERENT`，提交流程自动在提交前对涉及的导入表面执行 `bo_sync_cache(M2A_CACHE_CLEAN)`，CPU `getBytes:`/锁表面读回前执行 `bo_sync_cache(M2A_CACHE_INVALIDATE)`。

---

## 5. 多路复用 `m2a_retire_worker` 与零死锁回调时序（P1-5 / P1-6 修复）

**每设备仅启动 1 条多路复用的提交工作线程 + 1 条多路复用的 `m2a_retire_worker`**（彻底消除 32 队列 × 2 线程 = 64 线程的调度与栈膨胀）。

```mermaid
sequenceDiagram
    participant APP as "Client Thread (Metal 3/4)"
    participant Q as "m2a_queue (Shared Submit Worker)"
    participant K as "GPU Kernel Transport"
    participant R as "m2a_retire_worker (Single Multiplexed C Thread)"
    participant CBQ as "src/plugin/ dispatch_queue_t (@autoreleasepool)"

    APP->>APP: "Encoder 录制 (Arena + CoW Desc Ring + CS 直写)"
    APP->>Q: "commit() -> 分配单调 epoch_E，连同 waits/signals/residency 快照入队"
    Q->>K: "bo_sync_cache(CLEAN) -> submit(ibs, waits[], signals[]) -> 获取 hw_fence"
    opt "若支持 M2A_CAP_POST_SUBMIT_NOTE"
        Q->>K: "send_note(POST_SUBMIT_ENCODE_DONE, epoch_E)"
    end
    Q->>R: "按队列序挂入 in_flight_ring (epoch_E, hw_fence)"
    R->>K: "多路等待各队头 hw_fence 完成"
    K-->>R: "Fence 硬件退休"
    Note over R: "严格顺序: 先回收、后唤醒、最后异步触发 ObjC 回调！"
    R->>R: "1) 推进 device->retired_epoch[qslot] = epoch_E"
    R->>R: "2) 释放 cb->bo_refs / Global Heap 延迟槽 / residency 引用并归还 BO Pool"
    R->>R: "3) 复位/投毒并归还 cb->arena 与 cb->cs BO"
    R-->>APP: "4) 唤醒阻塞在 waitUntilCompleted 的调用线程"
    R->>CBQ: "5) 投递轻量 C 完成回调事件（含 commit 序号）"
    CBQ->>CBQ: "@autoreleasepool { 调用 ObjC completedHandlers }"
```

**为什么必须按这个顺序**：
1. **消灭回调自死锁**：先推进 `retired_epoch[qslot]`、回收 BO Pool 与 Arena，用户回调里即便立刻申请新大纹理触发池淘汰也绝不会卡死 `m2a_retire_worker` 本身；
2. **严守 C/ObjC 线程边界与零 autorelease 泄漏**：C 工作线程永远不触摸 Objective-C `id` 或运行用户 Block；所有 `completedHandlers` 在 `src/plugin/` 的 `dispatch_queue_t` 内被 **`@autoreleasepool`** 严格包裹按提交序执行。

---

## 6. 传输层与目标 iOS 内核解耦

`src/transport/ios_adreno.c` 通过适配结构 `struct m2a_ios_transport_cfg` 从下游集成工程接收具体内核服务名、Open Type、选择器编号及能力标志；核心仓库不硬编码任何特定测试平台的私有选择器或启动参数。

---

## 7. 三平台构建体系（CMake + Ninja）

| 构建目标 | 工具链与编译开关 | 产出 | 用途 |
| :--- | :--- | :--- | :--- |
| **`host`** | `clang` / `gcc`, `-std=c11 -Wall -Wextra -Werror`（Mesa 25.0.7 纯 C 构建，零 `libc++`） | `libm2a_core.a`, `libm2a_hw_a7xx.a`, `m2a_tier1_tests`, `m2a_air_sweep`, `fuzz_*` | Tier 1 `fast`/`full`、Sweep 与 Fuzz |
| **`android-arm64`** | `${ANDROID_NDK_HOME}`（NDK API 30+） | `m2a_kgsl_runner`（纯 C11 场景执行器） | Tier 2 Android `/dev/kgsl-3d0` 真机比对 |
| **`ios-arm64e`** | `clang -target arm64e-apple-ios27.0`, `-std=c11 -O2 -flto`, ObjC `-fno-objc-arc`, `4K codesign` | `Metal2Adreno.bundle`, `m2a-probe` | Tier 3 iOS 27+ 批量探针与系统集成 |
