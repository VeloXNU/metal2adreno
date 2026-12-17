#ifndef M2A_TRANSPORT_H
#define M2A_TRANSPORT_H

#include "m2a/m2a_types.h"

#ifdef __cplusplus
extern "C" {
#endif

enum m2a_caps_flags {
    M2A_CAP_CLIENT_IOVA      = 1u << 0, /* Supports caller-selected IOVA via bo_vma_map */
    M2A_CAP_HOST_IMPORT      = 1u << 1, /* Supports importing host pages */
    M2A_CAP_IO_COHERENT      = 1u << 2, /* Hardware is IO-coherent (no manual bo_sync_cache) */
    M2A_CAP_POST_SUBMIT_NOTE = 1u << 3, /* Supports post-submit note notifications */
    M2A_CAP_KERNEL_PROTECTED = 1u << 4, /* Kernel CP_PROTECT guards RBBM/UCHE config regs */
};

enum m2a_cache_sync_dir {
    M2A_CACHE_CLEAN      = 1u, /* CPU -> GPU before submit */
    M2A_CACHE_INVALIDATE = 2u, /* GPU -> CPU before CPU readback */
};

enum m2a_bo_flags {
    M2A_BO_CPU_CACHED     = 1u << 0,
    M2A_BO_CPU_WC         = 1u << 1,
    M2A_BO_GPU_READ_ONLY  = 1u << 2,
    M2A_BO_GPU_READ_WRITE = 1u << 3,
    M2A_BO_HOST_IMPORTED  = 1u << 4,
    M2A_BO_SHADER         = 1u << 5,
    M2A_BO_DESC_HEAP      = 1u << 6,
    M2A_BO_CMD_STREAM     = 1u << 7,
    M2A_BO_IOSURFACE      = 1u << 8,
    M2A_BO_EXPLICIT_SYNC  = 1u << 9,
    M2A_BO_IMMUTABLE_RO   = 1u << 10,
};

enum m2a_prot_flags {
    M2A_PROT_READ  = 1u << 0,
    M2A_PROT_WRITE = 1u << 1,
    M2A_PROT_EXEC  = 1u << 2,
};

enum m2a_post_submit_note_kind {
    M2A_NOTE_POST_SUBMIT_ENCODE_DONE = 1u,
    M2A_NOTE_TRACE_LOG_LINE          = 2u,
};

struct m2a_gpu_caps {
    uint32_t chip_id;
    uint32_t gpu_id;
    uint32_t gmem_bytes;
    uint64_t gmem_base;
    uint64_t uche_trap_base;
    uint64_t va_start;
    uint64_t va_size;
    uint32_t host_page_size;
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

struct m2a_ib {
    uint64_t iova;
    uint32_t dwords;
    uint32_t flags;
};

struct m2a_bo {
    uint64_t             handle;
    uint64_t             iova;
    uint64_t             logical_size;
    uint64_t             alloc_size;
    void                *cpu_ptr;
    uint32_t             cpu_token;
    uint32_t             flags;
    bool                 cpu_mapped;
    atomic_bool          cpu_mapped_fast;
    bool                 vma_mapped;
    bool                 free_busy;
    atomic_uint_fast32_t refcnt;
    uint64_t             last_epoch[M2A_MAX_QUEUES];

    /* Core/pool internal lifecycle metadata */
    uint64_t             vma_mapped_base;
    uint64_t             vma_mapped_bytes;
    uint64_t             vma_guard_bytes;
    uint32_t             prot_flags;
    bool                 pool_owned;
    bool                 in_pool;
    uint32_t             pool_bucket;
    uint64_t             pool_lru_seq;
    struct m2a_bo       *pool_next;
    struct m2a_bo       *pool_prev;
    struct m2a_device   *owner_dev;
};

struct m2a_xproc_ubwc_info {
    uint32_t accepted;
    uint32_t gen;
    uint32_t ios_seed;
    uint32_t base_fmt;
    uint64_t handle;
    uint64_t bytes;
    uint32_t data_offset;
    uint32_t data_pitch;
    uint32_t meta_offset;
    uint32_t meta_pitch;
    uint32_t width;
    uint32_t height;
};

struct m2a_transport_ops {
    m2a_status_t (*query_caps)(void *ctx, struct m2a_gpu_caps *out);

    m2a_status_t (*bo_alloc)(void *ctx, uint64_t bytes, uint32_t flags, struct m2a_bo *out);
    m2a_status_t (*bo_vma_map)(void *ctx, struct m2a_bo *bo, uint64_t bo_off,
                               uint64_t iova, uint64_t map_bytes, uint32_t prot_flags);
    void         (*bo_vma_unmap)(void *ctx, struct m2a_bo *bo, uint64_t iova, uint64_t map_bytes);

    m2a_status_t (*bo_import_host)(void *ctx, void *host_addr, uint64_t bytes,
                                   uint32_t flags, struct m2a_bo *out);
    void *       (*bo_cpu_map)(void *ctx, struct m2a_bo *bo);
    void         (*bo_cpu_unmap)(void *ctx, struct m2a_bo *bo);
    void         (*bo_sync_cache)(void *ctx, struct m2a_bo *bo,
                                  uint64_t offset, uint64_t bytes, uint32_t dir);
    void         (*bo_free)(void *ctx, struct m2a_bo *bo);

    m2a_status_t (*queue_create)(void *ctx, uint32_t priority,
                                 uint32_t *out_qslot, uint64_t *out_qid);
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
    m2a_status_t (*register_ubwc_shadow)(void *ctx,
                                         uint64_t linear_va,
                                         uint64_t shadow_handle,
                                         uint32_t data_offset, uint32_t data_pitch,
                                         uint32_t meta_offset, uint32_t meta_pitch,
                                         uint32_t width, uint32_t height,
                                         uint32_t flags);
    m2a_status_t (*xproc_ubwc)(void *ctx,
                               uint32_t op,
                               uint64_t linear_va,
                               uint64_t shadow_handle,
                               uint32_t base_fmt,
                               uint32_t data_offset, uint32_t data_pitch,
                               uint32_t meta_offset, uint32_t meta_pitch,
                               uint32_t width, uint32_t height,
                               uint32_t ios_seed,
                               struct m2a_xproc_ubwc_info *out);
};

/* Fake A750 Transport (Tier 1 offline simulation & mutation testing) */
enum m2a_fake_fault_kind {
    M2A_FAKE_FAULT_NONE = 0,
    M2A_FAKE_FAULT_PM4_HEADER,
    M2A_FAKE_FAULT_PM4_PARITY,
    M2A_FAKE_FAULT_PM4_LENGTH,
    M2A_FAKE_FAULT_A6XX_BANNED,
    M2A_FAKE_FAULT_THREAD_STATE,
    M2A_FAKE_FAULT_OOB_SUBPAGE,
    M2A_FAKE_FAULT_UNMAPPED_IOVA,
    M2A_FAKE_FAULT_READ_ONLY_VIOLATION,
    M2A_FAKE_FAULT_SHADER_ALIGN,
    M2A_FAKE_FAULT_BINDLESS_OOB,
    M2A_FAKE_FAULT_EMPTY_IB,
    M2A_FAKE_FAULT_CACHE_SYNC,
    M2A_FAKE_FAULT_DRAW_STATE,
};

struct m2a_fake_fault_info {
    enum m2a_fake_fault_kind kind;
    uint64_t                 iova;
    uint64_t                 access_bytes;
    uint64_t                 logical_size;
    uint32_t                 opcode_or_reg;
    uint32_t                 ib_index;
    uint32_t                 dword_index;
    char                     detail[128];
};

struct m2a_fake_a750_config {
    uint32_t va_bits;         /* 36 (default) or 39 */
    uint32_t host_page_size;  /* 0 => runtime sysconf(_SC_PAGESIZE), or explicit 4096/16384 */
    bool     client_iova;     /* default true */
    bool     io_coherent;     /* default false (exercises bo_sync_cache) */
    bool     post_submit_note;/* default true */
    bool     strict_cache_sync; /* check CPU-cached imported/heap BOs were cleaned before GPU read */
};

m2a_status_t m2a_fake_a750_create(const struct m2a_fake_a750_config *cfg,
                                  const struct m2a_transport_ops **out_ops,
                                  void **out_ctx);
m2a_status_t m2a_fake_a840_create(const struct m2a_fake_a750_config *cfg,
                                  const struct m2a_transport_ops **out_ops,
                                  void **out_ctx);
void         m2a_fake_a750_destroy(void *ctx);
bool         m2a_fake_a750_last_fault(void *ctx, struct m2a_fake_fault_info *out);
void         m2a_fake_a750_clear_fault(void *ctx);
uint64_t     m2a_fake_a750_submit_count(void *ctx);
uint32_t     m2a_fake_a750_last_submit_ib_count(void *ctx);
uint64_t     m2a_fake_a750_note_count(void *ctx);
uint64_t     m2a_fake_a750_cache_clean_count(void *ctx);
uint64_t     m2a_fake_a750_cache_inval_count(void *ctx);
uint64_t     m2a_fake_a750_read_reg(void *ctx, uint32_t reg_offset);

/* Android KGSL (/dev/kgsl-3d0) Transport */
struct m2a_android_kgsl_config {
    const char *device_path;      /* NULL => "/dev/kgsl-3d0" */
    bool        enable_profiling; /* Attach KGSL_CMDBATCH_PROFILING buffer */
};

m2a_status_t m2a_android_kgsl_create(const struct m2a_android_kgsl_config *cfg,
                                     const struct m2a_transport_ops **out_ops,
                                     void **out_ctx);
void         m2a_android_kgsl_destroy(void *ctx);
uint64_t     m2a_android_kgsl_last_gpu_time_ns(void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* M2A_TRANSPORT_H */
