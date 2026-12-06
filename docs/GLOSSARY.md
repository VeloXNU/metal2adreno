# 术语表（Glossary）

| 术语 | 全称 / 含义 | 在 `metal2adreno` 中的上下文 |
| :--- | :--- | :--- |
| **AIR** | Apple Intermediate Representation | Apple `Metal.framework` `.metallib` 中的 LLVM Bitcode 衍生格式，经 `src/air/` 降级为 NIR |
| **Argument Buffer** | Metal 参数缓冲 | 由客户 App 写入 `8 B` `MTLResourceID` 与 `64-bit` Buffer GPU 地址的内存块；经全局描述符堆寻址 |
| **Bindless** | 无绑定资源模型 | Adreno Gen7 唯一的纹理/采样/Buffer 寻址模型，通过 `SP_*_BINDLESS_BASE[set]` 访问片外描述符堆 |
| **BO** | Buffer Object | GPU 可访问的一段虚拟/物理内存对象 |
| **BV / BR** | Binning/Visibility & Render | Adreno Gen7 CP 的双并发执行线程，由 `CP_THREAD_CONTROL` 协同同步 |
| **CCU / UCHE / CCHE** | Color/Depth Cache Unit, Unified L2, Constant Cache | Adreno 分层片上缓存，须按依赖发射最小刷新/失效屏障 |
| **FDL** | Freedreno Layout | Mesa `fdl6_layout` 纯 C 图像/Tile/UBWC 布局计算库 |
| **GMEM** | Graphics Memory | Adreno 片上高速 Tile SRAM（A750 上为 `3 MiB`），用于分块渲染和 Memoryless 零 DRAM 访问 |
| **Global Descriptor Heap** | 全局描述符堆 | 设备级常驻纹理（`64 B`）/采样器（`16 B`）描述符数组，用以支撑 Metal `MTLResourceID` 与 Argument Buffer |
| **Guard Page** | 保护页 | VMA 在页对齐 BO 尾部额外保留的 `MAX(4 KiB, host_page_size)` 未映射页，用以捕获越出页边界的 GPU 访存 |
| **`ir3`** | Adreno Shader Compiler | Mesa Freedreno 的纯 C 着色器后端，输出 Adreno 7xx+ 机器码 |
| **IB1 / IB2** | Indirect Buffer Level 1 / 2 | 提交给 CP 的一级/二级 PM4 命令缓冲 |
| **NIR** | New Intermediate Representation | Mesa 通用着色器 IR，作为 `src/air/` 与 `ir3` 的桥梁 |
| **PM4** | Packet Manager Type-4 / Type-7 | Qualcomm Adreno 命令处理器（CP）的二进制硬件命令包格式 |
| **Residency Set** | 资源驻留集（`MTLResidencySet`） | Metal 3.2+ / Metal 4 显式声明一组 GPU 资源在队列/命令缓冲执行期间必须保持驻留与 Fence 保护的对象 |
| **Sysmem** | System Memory (Direct Rendering) | 跳过片上 GMEM 分块，直接渲染到系统 DRAM（配合 UBWC 4.0 降低带宽） |
| **Timeline Sync** | 时间线同步（`MTLEvent` / `MTLSharedEvent`） | 基于单调 `uint64_t` 值跨队列/跨进程 wait/signal 的同步原语 |
| **UBWC 4.0** | Universal Bandwidth Compression v4 | Adreno 第 4 代硬件无损压缩格式，降低高分辨率多 Pass 内存带宽 |
