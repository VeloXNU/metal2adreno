# 性能优化算法与实现指南（Performance Playbook）

> **核心原则**：在直连硬件的纯 C11 GPU 驱动中，算法选择的标准是 **“低代码复杂度 + 高确定性收益 + 真机时间戳可验证”**。先靠简单可靠的数据结构把 CPU 热路径做薄，再在 M1b 靠 Android `/dev/kgsl-3d0` `read_timestamp()` 实测驱动 GPU 侧与带宽优化，**严禁过早复杂化或重复造 Mesa 已有的轮子**。

---

## 1. 明确采纳的核心优化（按阶段落位）

### 1.1 M0：**Out-of-Band（带外元数据）TLSF** `O(1)` GPU 地址分配器
- **位置**：`src/core/m2a_vma.c`（GPU VMA 管理）与 `MTLHeap` 子分配器。
- **算法设计（必须采用 Out-of-Band 元数据）**：GPU 虚拟地址空间 `[va_start, va_start + va_size)` 包含大量未映射空洞和仅 GPU 可见区间，CPU 侧不可直接解引用，绝不能像普通 CPU `malloc` 那样把块头（In-Band `block_header`）写入地址内部。必须采用 **Out-of-Band TLSF**：将空闲块链表与物理相邻节点结构集中存放在设备级 CPU 固定对象池（Slab Pool）中，配合两级位图（第一级按 `2^k` 对数分桶，第二级线性细分 `2^5 = 32` 子桶）和 ARM64 单周期 `__builtin_clzll` / `__builtin_ctzll` 直接定位最小非空匹配桶并相邻合并。
- **真实收益与预期校准**：纯 C11 实现约 300 行、零堆分配、最坏情况严格 `O(1)`；主要**消除大量碎片场景下的 VMA 尾延迟尖刺**（日常热路径大部分 BO 会直接命中 `m2a_bo_pool`）。

### 1.2 M1a：CSO 静态 PM4 预烘焙 + `__builtin_ctz` 脏位扫描 + 绑定影子去重
- **位置**：`src/hw/a7xx/` 状态发射热路径。
- **三项高性价比技巧**：
  1. **CSO 静态 PM4 预烘焙（Pre-baked Command Blobs）**：在创建 `MTLRenderPipelineState` / `MTLDepthStencilState` 时，直接将几十个静态不变寄存器预编码为对齐的只读 `uint32_t pm4_blob[]`；Draw 切管线时直接整块 `memcpy` 推进 `m2a_cs->cur`，零逐字段位域拼装。
  2. **`__builtin_ctz` 稀疏脏位扫描**：用 `while (dirty) { int idx = __builtin_ctz(dirty); dirty &= dirty - 1; ... }` 仅跳转真正发生变化的硬件状态块。
  3. **`Set 0` / `Set 1` 影子绑定去重**：对当前绑定的 `(bo_iova, offset, size)` 记录轻量影子指纹，同一 Pass 内重复绑定相同偏移时 **零 CoW 描述符切块、零重复 PM4 发射**。

### 1.3 M1a / M1b（编译器）：标量 `uniform` 注解借力 `ir3` Early Preamble + 忠实保留 Native FP16
- **位置**：`src/air/` 与 `src/compiler/m2a_nir_lower_a7xx.c`。
- **借力 Mesa `25.0.7` `ir3` 内置优化（不重写轮子）**：
  - Mesa `25.0.7` 已内置成熟的 **`nir_divergence_analysis` + `ir3_nir_opt_preamble`**；`m2a_nir_lower_a7xx.c` 只需将来自 UBO / Push Constant / Global Descriptor Heap 基址偏移的线程组一致加载准确标注为标量/`uniform`，即可直接触发 Adreno Gen7 硬件 **Early Preamble**，让整次 Draw 的常量地址计算与前导算术仅由标量单元算 1 次而非每个像素重复执行。
- **原生 `f16`（`half`）零升宽保留**：
  - `src/air/` 严格保留苹果系统库原有的 16-bit 半精度（`half`/`f16`）算术与采样通路，不误升宽为 FP32（保留 Adreno FP16 双倍 ALU 吞吐及一半寄存器压力优势）。

### 1.4 M1b：Per-CB 局部脏位延迟屏障合并（Lazy Barrier Coalescing）
- **位置**：`src/hw/a7xx/a7xx_flush.c` 与 **`m2a_cmdbuf` 局部 Arena 追踪表（`cb->flush_state`）**。
- **设计原理（严禁挂在共享 `m2a_bo`，且 CB 结尾必兜底落盘 DRAM）**：
  1. **线程安全局部追踪（零 TSan 竞态）**：不同 CPU 线程允许并行录制访问同一 `MTLTexture` 的多条 `MTLCommandBuffer`（且录制序不一定等于 `commit` 序），因此 `pending_flush_bits` **绝对不能写在全局共享的 `struct m2a_bo` 上**，必须挂在每条 `m2a_cmdbuf` 独占的 `cb->arena` 局部冒险追踪表（及 `cb->flush_state`）内。
  2. **同 CB 内按需合并屏障**：Render Pass 写完离屏表面时仅在本 CB 局部表累计脏位而不立即排空；随后多个互不依赖的离屏写入在第 N 个合成 Pass 前被同批消费时，一次性收集合并并仅发射 **1 次** `CCU Flush + UCHE/CCHE Invalidate`，砍掉 Pass 间冗余 CP 停顿气泡。
  3. **CB 结尾无条件兜底 Flush**：每条 `m2a_cmdbuf` 封包结束时，必须将本 CB 内所有尚未被同 CB 消费的剩余写入脏位（`CCU_COLOR_DIRTY | CCU_DEPTH_DIRTY`）**无条件 Flush 回系统 DRAM**，防止留给下一条 CB、跨队列 `MTLEvent` 或屏幕扫描输出（`IOSurface`）的像素仍滞留在片上 CCU 缓存里未落盘。

### 1.5 M1b：3 MiB GMEM 最优切块精确枚举
- **位置**：`src/hw/a7xx/a7xx_gmem.c`。
- **设计原理（20 行循环代替复杂求解器）**：
  - 给定 `3 MiB` 片上容量、MRT 字节总和、VSC 约束及 Macrotile（如 `32×16` / `64×32`）对齐粒度，合法的 `(tile_w, tile_h)` 候选组合通常只有十几个；
  - 直接用 **20 行纯 C 穷举枚举**（`< 1 us`）选出：**总 Tile 数量 `ceil(W/tile_w) * ceil(H/tile_h)` 最少**，且在最小 Tile 数内 **长宽比最接近正方形（周长面积比最小）** 的全局最优解，最大化降低多 Pass 高斯模糊跨 Tile 边界采样造成的 L2 缓存重复加载。

---

## 2. Profile 驱动的延后优化（M1b 后期 / M3，实测有效才留）

下列优化依赖严格的边界前提或真机微秒计时对比；在功能未 100% 通过 Tier 2 之前绝不盲目提前引入：

1. **全屏覆盖自动消除 Load（Covered-Load Elimination）**
   - 当某 Pass 声明 `MTLLoadActionLoad`，但首个 Draw 经静态验证满足**全部**安全前置条件（覆盖全 Viewport 且无缩小 Scissor、无 Alpha Blend、RGBA 全写掩码、Fragment 无 `discard`、无 Depth/Stencil 测试且与清除范围一致），则自动将该附件降级为 `DontCare`，省去整屏从 DRAM Load 进 3 MiB GMEM 的带宽；必须配合 Tier 2 像素 Diff 护航开启。
2. **ARM64 NEON 16 路并行哈希表（SwissTable）**
   - M0/M1a 先使用结构最简单的开放寻址哈希表（< 60 行纯 C11）；仅当实际 Profiling 证实进程内 Pipeline/State 查找占总 CPU 编码耗时 **> 2%** 时，再引入带 1 字节 H2 指纹 + ARM64 NEON 向量比对的优化实现。
3. **Tile 遍历局部性微调（蛇形序 / Morton 序）**
   - Adreno Gen7 硬件分块受 VSC Pipe 分组寄存器制约，须在 M1b 后期依据 Android `/dev/kgsl-3d0` `read_timestamp()` 在 `C09` 模糊链上的真实微秒对比数据决定是否在硬件约束内重排遍历顺序。

---

## 3. 明确不采纳的反模式（Explicit Non-Goals）

1. **禁止重写分歧分析去复制 `ir3` Preamble 优化器**：全部基于 Mesa `25.0.7` 现成 `nir_divergence_analysis` + `ir3_nir_opt_preamble` 协作。
2. **禁止自动把用户显式声明的 `float`（FP32）反向降级为 `half`（FP16）**：系统着色器中可安全用 `half` 处原代码已写 `half`，刻意用 `float` 往往涉及大屏幕 UV 坐标或高精度累加；盲目降精度极易诱发色带与坐标抖动导致 Tier 2 Diff 失败。
3. **禁止在 M1a/M1b 首轮功能打通前引入重型图优化框架或内联汇编微调**：先保证 Tier 1/2 100% 绿灯与底层计时准确，再让数字说话。
