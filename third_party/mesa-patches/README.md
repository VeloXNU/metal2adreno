# Mesa 25.0.7 Pure-C Static Build & Patches

This directory holds the minimal patch set applied on top of upstream Mesa `25.0.7` to produce **100% pure-C static archives** with **zero `.cpp` runtime files** and **zero `libc++` / `libstdc++` dependencies**:

- `libnir.a` (`src/compiler/nir/`)
- `libfreedreno_ir3.a` (`src/freedreno/ir3/`)
- `libfreedreno_layout.a` (`src/freedreno/fdl/`)
- `libmesa_util.a` (`src/util/`, plus `libmesa_util_c11.a`, `libblake3.a`, `libcompiler.a`, `libfreedreno_common.a`, `libir3encode.a`, `libisaspec.a`)

## Patch Inventory

1. **`0001-c11-glibc-243-call-once-guard.patch`**
   - Guards `once_flag`, `ONCE_FLAG_INIT`, and `call_once()` in `src/c11/threads.h` and `src/c11/impl/threads_posix.c` when `glibc >= 2.43` exposes C23 `call_once` (`__GLIBC_USE(ISOC23)`).
2. **`0002-util-pure-c11-qsort-and-drop-cpp.patch`**
   - Replaces `src/util/u_qsort.cpp` (`util_qsort_adapter` / `util_tls_qsort_r`) with pure C11 `src/util/u_qsort.c` (`_Thread_local`, standard C casts).
   - Removes unused C++ sources (`texcompress_astc_luts*.cpp` from `src/util/meson.build` and `fd6_tiled_memcpy.cc` from `src/freedreno/fdl/meson.build`) so the linked compiler/layout archives contain 0 `.cpp`/`.cc` object files.
3. **`0003-ir3-air-compiler-fixes.patch`**
   - `ir3_nir.c`: widens 8-bit/16-bit SSBO accesses when `storage_8bit`/`storage_16bit` are disabled and enables unaligned-store-to-atomic lowering.
   - `ir3_shader.h`: reserves safe constant space for other stages when `max_const_frag == max_const_pipeline`.
   - `ir3_nir_lower_io_offsets.c`: prevents incorrect shift distribution across negative or non-aligned `iadd` offsets (`shift_splits_over_iadd`).
   - `ir3_compiler_nir.c`: sets `ROUND_EVEN` as default float rounding mode for `cov` instructions.

## Mandatory `ir3_shader_variant` Initialization Helper

When creating an `ir3_shader_variant` for `ir3_compile_shader_nir()`, callers **must** initialize all driver UBO indices in `v->const_state` to `-1` (leaving them `0` triggers an assertion failure in `ir3_get_shared_driver_ubo`):

```c
void m2a_ir3_init_variant_const_state(struct ir3_shader_variant *v,
                                      struct ir3_const_state *cs) {
    memset(cs, 0, sizeof(*cs));
    cs->consts_ubo.idx          = -1;
    cs->driver_params_ubo.idx   = -1;
    cs->primitive_map_ubo.idx   = -1;
    cs->primitive_param_ubo.idx = -1;
    v->const_state              = cs;
}
```

This helper is provided by `src/compiler/m2a_ir3_compile.c` (`m2a_ir3_init_variant_const_state`).

## Reproducible Build

Run `tools/build_mesa_purec.sh` to extract, patch, configure, and build the pure-C Mesa `25.0.7` archives into `.cache/mesa-purec/`.
