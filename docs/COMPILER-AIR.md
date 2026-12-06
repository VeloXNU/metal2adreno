# Shader 编译管线：iOS 27+ AIR → NIR → `ir3`

> **核心目标**：用纯 C11 接入 **Mesa `25.0.7`（受控无 `libc++` 构建的 `libnir.a` + 纯 C `libir3.a`）**，在进程内将 `.metallib` / AIR Bitcode 直接编译为 Adreno 7xx+ 机器码；在动底层代码前先跑完 **Gate 0（2–3 天全离线普查）**，并用足够工期在 M0/M1a 打通编译器核心阻塞项，同时对磁盘缓存落实按 UID 隔离与无密钥完整性校验（ADR-005）。

---

## 1. 端到端编译流水线

```text
  .metallib / AIR Bitcode (含 Mach-O __DATA 内嵌库)
         │
         ▼  [src/air/ — 纯 C11]
  1. m2a_metallib_open()          解析 Thin / Universal (AIR64 slice)
  2. m2a_air_specialize()         注入 MTLFunctionConstantValues 与 stitching 信息
  3. m2a_air_to_nir()             Bitcode 解码 + Opaque Ptr + [2 x i64] Sampler + Intrinsics -> Mesa NIR
         │
         ▼  [src/compiler/ — C11 + 静态 Mesa 25.0.7 libnir / libir3]
  4. m2a_nir_lower_a7xx()         Direct (Set 0..2) + Global Heap 重写 (Set 3..4) + FB Fetch (Set 5)
  5. ir3_compile_shader_nir()     传真实 chip_id / gpu_id 编译 + ir3_shader_assemble()
         │
         ▼
  m2a_shader_bin (128B 对齐机器码 + 严格硬件边界元数据)
         │
         ▼  [UID 隔离 + 无密钥 BLAKE3-256 校验分级缓存]
  进程内并发 LRU  ◀──▶  仅同 UID 沙盒 0700 目录 / 系统只读预热镜像
```

---

## 2. 面向 iOS 27+ 的 `src/air/` 与 `m2a_nir_lower` 核心攻关项

1. **`[2 x i64]` 双字聚合内联 `constexpr sampler` 与相关采样器缺口（实测高频头号阻塞项）**
   - 苹果系统库中大量 `constexpr sampler` 以 **`[2 x i64]` 常量聚合体**（而非单字状态）编码并通过 `air.get_read_sampler` 等内建指令传递，必须优先完善聚合初始化器拆包、状态解码及在编译期分配静态不可变采样描述符。
2. **LLVM 17+ / AIR 2.6–2.7 Opaque Pointers（`ptr`）**
   - 解析 `TYPE_CODE_OPAQUE_POINTER` 与地址空间；`GEP` 强制使用源元素类型；`load`/`store`/原子指令从指令自带类型记录与使用点类型传播恢复位宽。
3. **4 分量向量 `function_constant` 与 Stitching**
   - 补齐 `4`-component vector `function_constant` 常量折叠与 `supplied` 位精确区分；支持 `air.stitching_info` 内联 `air.visible` 子函数。
4. **Liquid Glass / CoreAnimation Intrinsics**
   - Framebuffer Fetch（`air.read_color` / `[[color(n)]]` → `Set 5` 或保留槽）、FP16/`bfloat16`、`air.simd_*`、纹理 `lod`/`bias`/`gradient`/`offset`/`gather`、双平面 NV12/YCbCr；同步跟踪并评估 `air.imageblock` / Tile Shader（详见 [DECISIONS.md](DECISIONS.md) OQ-05）。
5. **Argument Buffer `8 B MTLResourceID` 重写（ADR-003）**
   - 着色器从用户 Argument Buffer 读出的 8 字节 `uint64_t` 纹理/采样器句柄仅取低 32 位 `slot_idx = (uint32_t)res_id`（加容量掩码边界检查），生成 `nir_intrinsic_bindless_resource_ir3(set = 3/4, slot_idx)` 索引 **Global Descriptor Heaps**；Buffer 指针直降 64-bit 全局加载/存储。

---

## 3. Mesa `25.0.7` 强制构建与移植补丁清单（Gate 0.1 实证修正）

将 Mesa `25.0.7` 编译进 Linux 宿主机、Android 与 iOS `arm64e`，经 Gate 0.1 实测确认以下精确规则：

1. **100% 纯 C 构建（消除 `src/util/*.cpp` 依赖，无需 C++ 桩）**
   - Gate 0.1 实测证实 Mesa `25.0.7` 的 `src/compiler/nir` 与 `src/freedreno/ir3` **本身无任何 `.cpp` 运行时文件**（Linux 下链接 `libnir.a` + `libir3.a` + `libfdl.a` 经 `ldd` 实证 **0 `libstdc++`/`libc++`**）；
   - 链路中唯一 C++ 源文件位于 `src/util/`（`u_qsort.cpp`、`texcompress_astc_luts*.cpp`）。在 Darwin `arm64e`（`HAVE_BSD_QSORT_R`）构建中，只需把 `util_qsort_adapter` 移入纯 C11 并从非 Gallium 列表剔除那 3 个 `.cpp` 文件，即可全平台真正做到 **100% 纯 C 链接**。
2. **Linux 宿主机 `glibc >= 2.43` 冲突补丁（`src/c11/threads.h` + `threads_posix.c`）**
   - 在 `threads.h` 用 `#if defined(__GLIBC__) && __GLIBC_USE(ISOC23) && !defined(__cplusplus)` 守卫 `once_flag`/`ONCE_FLAG_INIT`/`call_once`，并在 `threads_posix.c` 用 `#ifndef C11_LIBC_HAS_CALL_ONCE` 包裹 `call_once` 实现。
3. **无 EL0 `ctr_el0` `SIGILL` 风险（Mesa `25.0.7` 实证澄清）**
   - 经全仓扫描验证，Mesa `25.0.7` 中不存在 `src/util/cache_ops_aarch64.c`；全库唯一 `mrs x0, ctr_el0` 仅位于未链接的 Turnip `tu_knl.cc`，共享 C 底座无任何特权 Cache 汇编指令。
4. **`ir3` 设备配置与必备初始化约束**
   - 传完整 `fd_dev_id`（`gpu_id = chip->gpu_id`, `chip_id = chip->chip_id`）给 `fd_dev_info_raw(&id)`；开启 `bindless_fb_read_descriptor >= 0`；
   - **`ir3_shader_variant` 初始化红线**：创建 variant 时必须将 `const_state->{consts_ubo, driver_params_ubo, primitive_map_ubo, primitive_param_ubo}.idx` 显式初始化为 **`-1`**（留 0 会触发 `ir3_get_shared_driver_ubo` 断言失败）；保留 `ir3` fragment consts 空间保留、round default、shift split 与 ssbo subdword 补丁。

---

## 4. 着色器磁盘缓存安全与防注入设计（P1-7 修复，ADR-005）

> **设计原则澄清**：废弃“由特权进程独持跨进程共享秘密密钥”的矛盾方案，完全通过 **OS 权限隔离 + 防 TOCTOU 无密钥完整性校验 + 二次硬件边界校验** 达成安全闭环。

1. **严格按 UID 与目录权限隔离（防跨进程投毒）**
   - 普通用户进程（App / Mobile 沙盒）只读写各自沙盒或所属 UID 私有目录（强制检查目录权限 `0700`、`owner == geteuid()`，并使用 `O_NOFOLLOW` 禁止软链接逃逸）；
   - **WindowServer 等特权守护进程严禁读取任何非 `root` 可写路径下的缓存文件**（只读取系统只读签名镜像中的预热只读包，或 `root` 独占 `0700` 目录）。
2. **防 TOCTOU 读取 + 无密钥 BLAKE3-256 校验和（防损坏与截断）**
   - 缓存条目结构：`[header (magic, ver, chip_id, abi_ver, sizes) | blake3_256 | ir3_code | reflection_meta]`；
   - 加载时先分配私有匿名缓冲区将完整文件读入（**禁止直接对外部可写文件长期 `mmap` 后原地校验再执行**，防止 TOCTOU），随后校验全字段 `BLAKE3-256`；任何不匹配立即静默丢弃并回退在线编译。
3. **加载后元数据二次硬边界校验（纵深防御）**
   - 强制断言：`code_bytes > 0 && (code_bytes % 128 == 0)`、`instrlen` / `constlen` / `pvtmem` ≤ 当前芯片 `fd_dev_info` 硬件物理上限、`Bindless Set` 与 `prefetches` 全部在合法范围内，任一项越界立刻拒收并重编。
4. **GPU SMMU `READ_ONLY` 映射**：上传后的着色器指令 BO 永远标记为 GPU 只读，禁止着色器自改指令。

---

## 5. Gate 0 双维度离线普查与编译器排期边界（P1-8 修复）

**区分“2–3 天离线量化普查（Gate 0）”与“1–2 周编译器特性补齐（计入 M0/M1a 排期）”**：

### Gate 0.1：iOS 27+ `.metallib` 全语料 `air_sweep`
- 从目标 iOS 27+ 系统框架提取离线 `.metallib` 语料库，每函数 `fork()` 运行 `tools/air_sweep`；
- 重点审计 **`[2 x i64]` 内联采样器**、`air.get_read_sampler`、`4-vec function_constant`、Opaque Pointers、Liquid Glass Intrinsics 及 `air.imageblock` 的精确分布，产出带优先级的缺失清单（编译器补齐至 core UI ≥ 95% 的实际编码工期在 **M0–M1a 阶段预算 1–2 周**，不压缩成“两天神奇搞定”）。

### Gate 0.2：Metal 4 API & 苹果私有插件 SPI 普查
不仅扫 `MTL4*` / `MTLResidencySet` 符号，还必须审计 iOS `Metal.framework` 加载第三方 GPU 插件的完整私有 ABI/SPI 依赖面：
1. **API 模型分布**：统计 WindowServer / CoreAnimation / UIKit 对 Metal 3 vs Metal 4（`MTL4CommandQueue`、`MTL4CommandAllocator`、`MTLResidencySet`、`MTL4ArgumentTable`）的实际使用情况；
2. **`_MTLDevice` / `IOGPUMetal*` `arm64e` 基类 SPI 与 ivar 审计**：排查插件入口与运行时必需私有接口/字段布局（如 `initWithAcceleratorPort:`、`_deviceWrapper`、`CommandBuffer userDictionary`、`_MTLFunction bitCodeHash` 等），为 M2 ObjC 插件编写锁定准确内存契约。
