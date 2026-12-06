# Adreno A7xx+ 硬件后端与 Gen7 架构规范

> **适用范围**：Qualcomm Adreno Gen7 / A7xx 家族及可扩展后续世代后端。  
> **首期参考硬件**：Adreno 750（`chip_id = 0x43051401`，`gpu_id = 750`）；register/FDL 基线固定至 **Mesa `25.0.7`**。

---

## 1. 多代芯片抽象：`m2a_chip_info` + `m2a_hw_ops`

为避免条件编译宏污染代码库，所有世代差异收敛至设备描述符与粗粒度操作表中：

```c
enum m2a_hw_gen {
    M2A_GEN_7XX = 7,
    M2A_GEN_8XX = 8,
};

struct m2a_chip_info {
    uint32_t         chip_id;          /* 必须以运行时 query_caps() 为准；A750 参考: 0x43051401 */
    uint32_t         gpu_id;           /* A750 参考: 750 */
    enum m2a_hw_gen  gen;
    uint32_t         gmem_bytes;       /* 来自 query_caps()；A750 参考: 0x300000 (3 MiB) */
    uint64_t         gmem_base;        /* 来自 query_caps()（KGSL 与 iOS 内核不同，绝不写死） */
    uint64_t         uche_trap_base;   /* 来自 query_caps()，落入实际设备物理/SMMU 寻址范围 */
    uint64_t         va_start;         /* 来自 query_caps()（36/39-bit 动态窗口，绝不与 trap 冲突） */
    uint64_t         va_size;          /* 来自 query_caps() */
    uint32_t         highest_bank_bit;
    uint32_t         ubwc_swizzle;
    uint32_t         macrotile_mode;
    uint32_t         ubwc_version;
    bool             has_bv_br;
    bool             has_hw_binning;
    bool             load_consts_preamble;
    bool             needs_rtu_wa;
};

struct m2a_hw_ops {
    void (*emit_init_hw)(struct m2a_cs *cs, const struct m2a_chip_info *chip);
    void (*emit_render_pass)(struct m2a_cmdbuf *cb, const struct m2a_render_pass *pass);
    void (*emit_compute)(struct m2a_cmdbuf *cb, const struct m2a_compute_dispatch *disp);
    void (*emit_blit)(struct m2a_cmdbuf *cb, const struct m2a_blit_op *op);
    void (*emit_flush)(struct m2a_cs *cs, struct m2a_flush_state *st, uint32_t need_mask);
};
```

> **编码原则与参数来源红线**：
> 1. 单 Draw 内的 PM4 状态发射写在 `src/hw/a7xx/a7xx_draw.h` 中的 `static inline` 函数中，直接推动 `m2a_cs->cur`，不经由函数指针。
> 2. **绝不硬编码地址常量**：`va_start`、`va_size`、`gmem_base` 与 `uche_trap_base` 一律在运行时完全采信 `tr_ops->query_caps()` 返回值（`KGSL` 与 iOS 内核的 `gmem_base` 并不相同）。`FakeA750Transport` 在宿主机仿真期使用一套完全自洽的 36-bit/39-bit 默认地址窗口（例如 36-bit SMMU 下 `va_start = 0x0010000000`, `va_size = 0x0e00000000`, `uche_trap_base = 0x0f00000000`, `gmem_base = 0x01000000`），避免出现超出设备 IAS 位宽的自相矛盾数值。

---

## 2. 零手写寄存器：基于 Mesa `25.0.7` XML 生成

1. **单一真源（`tools/gen_regs.py`）**：从固定版本 Mesa `25.0.7` 导出的 `third_party/mesa-headers/a6xx.xml` 与 `adreno_pm4.xml` 自动生成 `src/hw/a7xx/a7xx_regs.gen.h`。
2. **静态门禁（`tools/check_a7xx.py`）**：严禁手写十六进制寄存器偏移；严禁在 Gen7 路径出现 A6xx 废弃定义（如 `HLSQ_*`、旧版 `CP_EVENT_WRITE`、非 Bindless `SP_*_TEX_CONST` / `SP_IBO` / `SB6_*`）。

---

## 3. Gen7 核心硬件机制设计

### 3.1 `CP_THREAD_CONTROL`（`BV`/`BR` 并发双管线）
Binning GMEM Pass 严格遵循：
1. `CP_THREAD_CONTROL(THREAD_BV)` → VSC 可见性状态与 Binning 几何流（IB2）；
2. `CP_THREAD_CONTROL(THREAD_BR)` → GMEM Clear/Load + 渲染像素流 + Tile Store/Resolve；
3. 跨线程消费、切入 Compute/Sysmem 或多批 IB 切分点，必须执行 `CP_THREAD_CONTROL(THREAD_BOTH | SYNC_THREADS)`。

### 3.2 `CP_EVENT_WRITE7` 与脏位刷新机（`a7xx_flush.c`）
Gen7 统一发射 **`CP_EVENT_WRITE7`**。`m2a_flush_state` 精确追踪 `CCU_COLOR_DIRTY` / `CCU_DEPTH_DIRTY` / `UCHE_DIRTY` / `CCHE_DIRTY` / `LRZ_DIRTY` / `TB_FLUSH` 掩码，按需发射最小冲洗序列，禁止每 Draw 无条件 `CP_WAIT_FOR_IDLE`。

### 3.3 全 Bindless 资源模型与 **Global Descriptor Heaps**（ADR-003）

#### Gen7 Hardware Bindless Set 上限（OQ-04 已确认）
- A6xx 仅提供 5 组 `SP_*_BINDLESS_BASE[0..4]`，而 **Gen7（含 Adreno 750）硬件已扩展至 8 组 `SP_*_BINDLESS_BASE[0..7]`**，因此下表 **6 组（`Set 0..5`）在 Gen7 硬件上完全合法**。（若未来需极致省寄存器或兼容 5-Set 假设，亦可将 `Set 5` Input Attachment 折叠至 `Set 1`/`Set 3` 的预留保留槽位。）

#### 为什么不能切换 `Set 3/4` 基址、以及如何真正实现可扩容全局堆
Adreno 硬件 `SP_*_BINDLESS_BASE[3/4]` 寻址的是**单段平坦连续 GPU 虚拟数组**（`IOVA = base + slot_idx * stride`），不支持多段离散页表链。若扩容时分配不连续 BO 并切换基址，所有先发出 `slot_idx` 的纹理都会指飞。因此严格采用以下两种**基址永不搬移（Never-Moving Base）**方案：

1. **支持用户态 IOVA（`M2A_CAP_CLIENT_IOVA`，如 iOS 内核 / `FakeA750`）**：
   - 设备初始化时向 `m2a_vma_alloc` **一次性预留整段连续保留 GPU VMA 窗口**（例如纹理堆 `64 MiB VMA` ≈ `104 万` 槽，采样器堆 `1 MiB VMA` ≈ `6.5 万` 槽），将 `SP_*_BINDLESS_BASE[3/4]` 永远指向该 VMA 起点；
   - 运行时随活跃槽位增长，仅分配新物理 backing chunk BO 并通过 **`bo_vma_map()` 按递增连续虚拟偏移映射进该 VMA 窗口紧邻的后续区间**，无需拷贝旧描述符，基址永不改变。
2. **不支持用户态固定 VA 的后端（内核分配 IOVA，如 `android_kgsl`）**：
   - 初始化时向内核**一次性预分配固定上限连续 BO**（例如 `8 MiB` 纹理堆 = `131,072` 槽；`512 KiB` 采样器堆 = `32,768` 槽），基址从创建到销毁永不搬移。

#### `gpuResourceID` 与 `gen_tag` 语义说明（诚实边界）
```text
gpuResourceID (uint64_t):  [ gen_tag (32 bit, 仅 CPU 侧校验用) | global_slot_idx (32 bit) ]
```
- **GPU 着色器侧仅截取低 32 位 `slot_idx` 索引 `Set 3`/`Set 4`**，硬件着色器指令本身不对高 32 位 `gen_tag` 做校验；
- 防止“槽位被过早复用导致悬空 Argument Buffer 句柄读错纹理”依靠 **ADR-004 多队列 Epoch 延迟槽位回收**：唯有引用该资源的全局队列 Epoch 全部退休后，`slot_idx` 才归还空闲列表；`gen_tag` 专用于 CPU 侧 API/反射层防御性句柄校验。

#### 全部 6 组硬件 Bindless Set 与 `Set 0` Copy-on-Write Ring 策略

| Bindless Set | `SP_*_BINDLESS_BASE[set]` 绑定对象 | **固定 `DESC_SIZE`** | 说明与并发保护 |
| :---: | :--- | :---: | :--- |
| **`Set 0`** | Stage Buffers（`setVertexBuffer:` / `setFragmentBuffer:` / `setBytes:` / Writable `device T*` SSBO & Image） | **统一 `64 B`**（`BINDLESS_DESCRIPTOR_64B`） | **严禁 `16 B / 64 B` 混装**：UBO（`ldc`）仅 2 dwords，而在 Adreno Gen7 上 SSBO（`ldib`/`stib`/`atomic.b`）与可写纹理（`image_store`）使用 `16 dwords = 64 B` 的 `A6XX_IBO_0..15` 描述符；统一 `64 B` 后 `ldc` 自动读取每槽前 2 dwords，与 64 B IBO 互不踩踏（31 槽 × 64 B ≈ 2 KiB）。每次同一 Pass 内调用 `setVertexBufferOffset:` / `setBytes:` / `setBuffer:` 修改绑定时，**Copy-on-Write 从 `cb->desc_cs` Ring BO 切出一份新表块**，绝不覆写前序 Draw 的表项！ |
| **`Set 1`** | Direct Stage Textures（`setTexture:` 快速路径） | `64 B` (`TEX_CONST`) | 高频直绑纹理描述符表（同样遵循 Pass 内变更 Ring CoW） |
| **`Set 2`** | Direct Stage Samplers（`setSamplerState:` 快速路径） | `16 B` (`TEX_SAMP`) | 采样器描述符表 |
| **`Set 3`** | **Global Texture Descriptor Heap** | `64 B` / slot | 常驻 `READ_ONLY` BO，支撑 Argument Buffer / Metal 4 无上限纹理表 |
| **`Set 4`** | **Global Sampler Descriptor Heap** | `16 B` / slot | 常驻 `READ_ONLY` BO，支撑 Argument Buffer 内嵌采样器 ID |
| **`Set 5`** | 驱动内部表（Framebuffer Fetch / Input Attachment） | `64 B` | Render Pass 动态当前 RT 视图 |

- **Argument Buffer 中的 `Buffer` 指针**：用户在 Argument Buffer 内填入的 `64-bit GPU IOVA` 由 `a7xx_nir_lower` 直接降级为 A7xx 64-bit 全局访存（`ldg`/`stg`/`ldc`）。

### 3.4 `a7xx_init_hw`、UBWC 4.0（FDL）与 3 MiB GMEM 智能路由
- **`a7xx_init_hw`**：每队列激活时发射 Gen7 静态初始状态（`SP_NC_MODE_CNTL`、`GRAS_NC_MODE_CNTL`、`TPL1_NC_MODE_CNTL`、`RB_CCU_CNTL`、`UCHE_CACHE_WAYS`、`UCHE_TRAP_BASE`、Bindless 步长等），与 Tier 1 Turnip `cffdump` 基准逐项校准。
- **UBWC 4.0（Mesa `25.0.7` `fdl6_layout`）与 `ShaderWrite` 降级红线**：
  - `MTLStorageModePrivate` 目标仅当同时满足格式/尺寸要求 **且不包含不受支持的随机 UAV 写用法**时才启用 UBWC 4.0；
  - **强制降级规则**：若 `MTLStorageModePrivate` 纹理带有 `MTLTextureUsageShaderWrite`（Compute Shader 随机 `image_store` 写），且该格式/管线不具备安全的 UBWC UAV 压缩写路径，**自动禁用 UBWC 并降级为普通 Macrotile 或 Linear**，防止 Compute 写入后 Fragment 采样因元数据未更新而花屏。
  - 外部导入 `IOSurface` 严格匹配表面自身声明布局。
- **Sysmem（M1a）→ 3 MiB GMEM 智能路由（M1b）**：
  - M1a 先行跑通纯净 Sysmem Direct Render 路径；
  - M1b 再合入 3 MiB GMEM + `BV`/`BR`：`MTLStorageModeMemoryless`、`sampleCount > 1`（MSAA Resolve）、Framebuffer Fetch 与高 Overdraw 走 GMEM；单样本全屏模糊等低 Draw Pass 留守 Sysmem + UBWC 4.0；`StoreActionDontCare` 跳过 Tile Store。

---

## 4. Gen7 必须固化的硬件约束与 Errata

| # | 硬件约束 | `metal2adreno` 默认规则 |
| :---: | :--- | :--- |
| **1** | **无 DS 的 Sysmem Pass 跳过 `LRZ_FLUSH` 与 `CLEAR_RENDER_RESOURCE`** | 纯 2D / 模糊 Sysmem Pass 跳过多余 LRZ 清理与 `CLEAR_RENDER_RESOURCE` Drain |
| **2** | **Gen7 RTU Workaround 按需门控** | 仅当着色器使用 Ray Tracing 时启用 RTU WA，常规 UI/渲染关闭 |
| **3** | **严格过滤 0 字节 IB** | 提交前剔除空 IB，避免驱动/固件错误 |
| **4** | **`fd_dev_id` 必传 `gpu_id` + `chip_id`** | 初始化 `ir3` / `fdl` 时完整填写两字段 |
| **5** | **UCHE / CCHE / CCU 依赖严格闭合** | Render → Sample/Compute 与同 Pass FB-Fetch 自动注入最小刷新与失效屏障 |
| **6** | **Global Heap 索引范围防护** | `a7xx_nir_lower` 对 Argument Buffer 读出的 `slot_idx` 做容量上限掩码/边界截断 |
| **7** | **Global Heap 新槽位写入后的描述符缓存失效** | 当邻近槽位（如同处 64B/128B 缓存行的槽 0 与槽 1）先前把零槽位拉入 UCHE / TPL1 描述符缓存后，CPU 增补填入新槽位时，提交前除对非 Coherent 堆调 `bo_sync_cache(CLEAN)` 外，必须在 `m2a_flush_state` 置位描述符缓存失效标记以刷新 UCHE/TPL1，避免新纹理首帧采到旧零值 |
