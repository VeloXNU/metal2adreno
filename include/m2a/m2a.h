#ifndef M2A_H
#define M2A_H

#include "m2a/m2a_types.h"
#include "m2a/m2a_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations */
struct m2a_device;
struct m2a_queue;
struct m2a_cmdbuf;
struct m2a_residency_set;
struct m2a_desc_heap;
struct m2a_vma;
struct m2a_cs;
struct m2a_render_pass;
struct m2a_compute_dispatch;
struct m2a_blit_op;

/* --------------------------------------------------------------------------
 * Hardware Generation & Chip Info
 * -------------------------------------------------------------------------- */

enum m2a_hw_gen {
    M2A_GEN_7XX = 7,
    M2A_GEN_8XX = 8,
};

struct m2a_chip_info {
    uint32_t         chip_id;
    uint32_t         gpu_id;
    enum m2a_hw_gen  gen;
    uint32_t         gmem_bytes;
    uint64_t         gmem_base;
    uint64_t         uche_trap_base;
    uint64_t         va_start;
    uint64_t         va_size;
    uint32_t         highest_bank_bit;
    uint32_t         ubwc_swizzle;
    uint32_t         macrotile_mode;
    uint32_t         ubwc_version;
    bool             has_bv_br;
    bool             has_hw_binning;
    bool             load_consts_preamble;
    bool             needs_rtu_wa;
    bool             kernel_protected_regs;
};

/* --------------------------------------------------------------------------
 * Per-CB Linear Arena (with Freelist & ASan Poison/Unpoison)
 * -------------------------------------------------------------------------- */

struct m2a_arena_block {
    struct m2a_arena_block *next;
    size_t                  capacity;
    size_t                  used;
    /* Payload follows immediately, 16-byte aligned */
};

struct m2a_arena {
    struct m2a_arena_block *head;
    struct m2a_arena_block *tail;
    size_t                  default_block_size;
    size_t                  total_used;
    size_t                  total_capacity;
};

struct m2a_arena_freelist;

struct m2a_arena_freelist *m2a_arena_freelist_create(size_t default_block_size, uint32_t max_cached);
void                       m2a_arena_freelist_destroy(struct m2a_arena_freelist *fl);

void  m2a_arena_init(struct m2a_arena *arena, size_t default_block_size);
void  m2a_arena_acquire(struct m2a_arena *arena, struct m2a_arena_freelist *fl);
void  m2a_arena_release(struct m2a_arena *arena, struct m2a_arena_freelist *fl);
void  m2a_arena_destroy(struct m2a_arena *arena);
void  m2a_arena_reset(struct m2a_arena *arena);
void *m2a_arena_alloc(struct m2a_arena *arena, size_t size, size_t align);
void *m2a_arena_alloc_zero(struct m2a_arena *arena, size_t size, size_t align);
size_t m2a_arena_used(const struct m2a_arena *arena);

/* --------------------------------------------------------------------------
 * Out-of-Band TLSF O(1) GPU VMA Allocator
 * -------------------------------------------------------------------------- */

struct m2a_vma_stats {
    uint64_t total_bytes;
    uint64_t allocated_bytes;
    uint64_t reserved_window_bytes;
    uint64_t free_bytes;
    uint32_t active_allocs;
    uint32_t free_blocks;
    uint32_t slab_capacity;
    uint32_t slab_used;
    uint64_t guard_page_bytes;
};

struct m2a_vma *m2a_vma_create(uint64_t va_start, uint64_t va_size, uint32_t host_page_size);
void            m2a_vma_destroy(struct m2a_vma *vma);

/* Allocates GPU VA aligned to MAX(M2A_GPU_PAGE_SIZE, host_page_size), plus guard page if requested. */
m2a_status_t m2a_vma_alloc(struct m2a_vma *vma, uint64_t bytes, uint64_t align,
                           bool with_guard_page, uint64_t *out_iova, uint64_t *out_guard_bytes);
void         m2a_vma_free(struct m2a_vma *vma, uint64_t iova);

/* Reserve a fixed, never-moving contiguous VMA window (e.g., Global Descriptor Heaps). */
m2a_status_t m2a_vma_reserve_window(struct m2a_vma *vma, uint64_t bytes, uint64_t align,
                                    uint64_t *out_base);
void         m2a_vma_release_window(struct m2a_vma *vma, uint64_t base);
void         m2a_vma_get_stats(struct m2a_vma *vma, struct m2a_vma_stats *out);

/* --------------------------------------------------------------------------
 * 2-Level Lockless-Read 64-bit Generational Handle Table
 * -------------------------------------------------------------------------- */

#define M2A_HANDLE_L2_SHIFT 10u
#define M2A_HANDLE_L2_SIZE  (1u << M2A_HANDLE_L2_SHIFT) /* 1024 slots per chunk */
#define M2A_HANDLE_L1_SIZE  64u                         /* Max 65536 handles */

struct m2a_handle_slot {
    atomic_uint_fast32_t gen;
    _Atomic(void *)      ptr;
};

struct m2a_handle_table {
    _Atomic(struct m2a_handle_slot *) l1[M2A_HANDLE_L1_SIZE];
    uint32_t                         *free_stack;
    uint32_t                          free_top;
    uint32_t                          free_cap;
    uint32_t                          next_idx;
    void                             *lock; /* opaque mutex */
};

m2a_status_t      m2a_handle_table_init(struct m2a_handle_table *tbl);
void              m2a_handle_table_destroy(struct m2a_handle_table *tbl);
struct m2a_handle m2a_handle_alloc(struct m2a_handle_table *tbl, void *obj);
void             *m2a_handle_lookup(const struct m2a_handle_table *tbl, struct m2a_handle h);
bool              m2a_handle_free(struct m2a_handle_table *tbl, struct m2a_handle h);

/* --------------------------------------------------------------------------
 * Per-CB Local Flush & Hazard State (NEVER stored on shared m2a_bo)
 * -------------------------------------------------------------------------- */

enum m2a_flush_bits {
    M2A_FLUSH_NONE          = 0u,
    M2A_FLUSH_CCU_COLOR     = 1u << 0,
    M2A_FLUSH_CCU_DEPTH     = 1u << 1,
    M2A_INVAL_CCU_COLOR     = 1u << 2,
    M2A_INVAL_CCU_DEPTH     = 1u << 3,
    M2A_FLUSH_UCHE          = 1u << 4,
    M2A_INVAL_UCHE          = 1u << 5,
    M2A_INVAL_CCHE          = 1u << 6,
    M2A_FLUSH_LRZ           = 1u << 7,
    M2A_INVAL_TPL1_DESC     = 1u << 8,
    M2A_SYNC_THREADS        = 1u << 9,
    M2A_WAIT_MEM_WRITES     = 1u << 10,
    M2A_WAIT_FOR_ME         = 1u << 11,
    M2A_WAIT_FOR_IDLE       = 1u << 12,
    M2A_FLUSH_BLIT_CACHE    = 1u << 13,
};

struct m2a_hazard_entry {
    uint64_t                 bo_handle;
    uint32_t                 pending_write_bits; /* e.g. M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH | M2A_FLUSH_UCHE */
    struct m2a_hazard_entry *next;
};

struct m2a_flush_state {
    uint32_t                 pending_flush_bits;
    uint32_t                 emitted_flush_count;
    struct m2a_hazard_entry *hazards;
    struct m2a_arena        *arena; /* Points to owning CB's exclusive arena */
};

void m2a_flush_state_init(struct m2a_flush_state *st, struct m2a_arena *arena);
void m2a_flush_record_write(struct m2a_flush_state *st, const struct m2a_bo *bo, uint32_t write_bits);
uint32_t m2a_flush_consume_read(struct m2a_flush_state *st, const struct m2a_bo *bo, uint32_t inval_bits);
uint32_t m2a_flush_collect_cb_end(struct m2a_flush_state *st);

enum m2a_bindless_buf_kind {
    M2A_BINDLESS_BUF_UBO     = 0, /* 64-byte UBO slot (size in vec4s) */
    M2A_BINDLESS_BUF_IBO_RO  = 1, /* 64-byte read-only buffer IBO descriptor */
    M2A_BINDLESS_BUF_IBO_RW  = 2, /* 64-byte read-write storage buffer IBO descriptor */
    M2A_BINDLESS_BUF_RAW_64B = 3, /* Pre-packed 64-byte storage image descriptor */
};

struct m2a_compute_buf_binding {
    uint32_t                    set;          /* Bindless set 0..5 */
    uint32_t                    slot;         /* Slot index within set */
    enum m2a_bindless_buf_kind  kind;
    struct m2a_bo              *bo;
    uint64_t                    offset;       /* Byte offset inside bo */
    uint64_t                    size_bytes;   /* Logical span (0 => remaining bo size) */
    uint32_t                    elem_bytes;   /* Element stride for IBO (0 => 4 bytes) */
    uint32_t                    raw_desc[16]; /* Pre-packed 64B descriptor (RAW_64B) */
};

struct m2a_compute_dispatch {
    /* Optional chip metadata override when cb is NULL (unit tests) */
    const struct m2a_chip_info *chip;

    /* Compute shader binary (shader_bo->iova + shader_offset must be 128B aligned) */
    struct m2a_bo              *shader_bo;
    uint64_t                    shader_offset;
    uint32_t                    shader_bytes;

    /* Compiled shader register & resource footprint */
    uint32_t                    full_regs;
    uint32_t                    half_regs;
    uint32_t                    branchstack;
    uint32_t                    constlen_vec4;
    uint32_t                    shared_bytes;
    bool                        merged_regs;
    bool                        early_preamble;
    bool                        double_threadsize;     /* false => 64, true => 128 */
    bool                        force_linear_dispatch;

    /* Sysval register IDs (0xfc when unused) */
    uint8_t                     local_id_regid;
    uint8_t                     linear_local_id_regid;
    uint8_t                     workgroup_id_regid;
    uint8_t                     workgroup_size_regid;
    uint8_t                     workgroup_offset_regid;

    bool                        uses_bindless_ubo;
    bool                        uses_bindless_ibo;
    bool                        uses_bindless_tex;
    bool                        uses_bindless_samp;
    uint32_t                    num_samp;
    uint32_t                    num_ibo;

    /* Workgroup dimensions and dispatch grid */
    uint32_t                    local_size[3];
    uint32_t                    workgroups[3];

    /* Optional immediate constants uploaded to CS constant RAM */
    const uint32_t             *const_dwords;
    uint32_t                    const_dword_count;
    uint32_t                    const_dst_vec4;

    /* Optional embedded shader $consts UBO, driver params UBO, and pvtmem */
    bool                        has_consts_ubo;
    uint32_t                    consts_ubo_slot;
    uint32_t                    constant_data_offset;
    uint32_t                    constant_data_size;
    bool                        has_driver_params_ubo;
    uint32_t                    driver_params_ubo_slot;
    uint32_t                    driver_params_ubo_size;
    struct m2a_bo              *driver_params_bo;
    uint32_t                    pvtmem_bytes;
    bool                        pvtmem_per_wave;
    struct m2a_bo              *pvtmem_bo;
    uint32_t                    pvtmem_per_fiber;
    uint32_t                    pvtmem_per_sp;

    /* Buffer descriptors bound to Set 0..5 */
    const struct m2a_compute_buf_binding *bindings;
    uint32_t                    binding_count;

    /* Optional external global heaps (Set 3 / Set 4) or explicit set table IOVAs */
    struct m2a_desc_heap       *texture_heap;
    struct m2a_desc_heap       *sampler_heap;
    uint64_t                    set_iova_override[6];

    /* Optional GPU hardware ALWAYSON counter capture: uint64_t start (+0), end (+8) */
    struct m2a_bo              *timestamp_bo;
    uint64_t                    timestamp_offset;

    /* Optional caller-supplied CS (if NULL, emit_compute allocates IB BO on cb) */
    struct m2a_cs              *cs;
};

struct m2a_hw_ops {
    void (*emit_init_hw)(struct m2a_cs *cs, const struct m2a_chip_info *chip);
    void (*emit_render_pass)(struct m2a_cmdbuf *cb, const struct m2a_render_pass *pass);
    void (*emit_compute)(struct m2a_cmdbuf *cb, const struct m2a_compute_dispatch *disp);
    void (*emit_blit)(struct m2a_cmdbuf *cb, const struct m2a_blit_op *op);
    void (*emit_flush)(struct m2a_cs *cs, struct m2a_flush_state *st, uint32_t need_mask);
};

const struct m2a_hw_ops *m2a_a7xx_hw_ops(void);

/* --------------------------------------------------------------------------
 * Device & BO Pool
 * -------------------------------------------------------------------------- */

struct m2a_bo_pool_stats {
    uint64_t pooled_bytes;
    uint32_t pooled_count;
    uint64_t hit_count;
    uint64_t miss_count;
    uint64_t evict_count;
};

struct m2a_device_config {
    uint64_t bo_pool_max_bytes; /* 0 => default 64 MiB */
};

m2a_status_t m2a_device_create(const struct m2a_transport_ops *tr_ops, void *tr_ctx,
                               const struct m2a_device_config *cfg,
                               struct m2a_device **out_dev);
void         m2a_device_destroy(struct m2a_device *dev);

const struct m2a_gpu_caps  *m2a_device_caps(const struct m2a_device *dev);
const struct m2a_chip_info *m2a_device_chip_info(const struct m2a_device *dev);
struct m2a_vma             *m2a_device_vma(struct m2a_device *dev);

uint64_t     m2a_device_next_epoch(const struct m2a_device *dev);
uint64_t     m2a_device_retired_epoch(const struct m2a_device *dev, uint32_t qslot);
m2a_status_t m2a_device_wait_idle(struct m2a_device *dev);
void         m2a_device_send_log_note(struct m2a_device *dev, const char *line);

/* BO allocation, import, pool recycling, mapping & cache sync */
m2a_status_t m2a_bo_alloc(struct m2a_device *dev, uint64_t logical_bytes, uint32_t flags,
                          bool use_pool, struct m2a_bo **out_bo);
m2a_status_t m2a_bo_import_host(struct m2a_device *dev, void *host_addr, uint64_t logical_bytes,
                                uint32_t flags, struct m2a_bo **out_bo);
struct m2a_bo *m2a_bo_retain(struct m2a_bo *bo);
void           m2a_bo_release(struct m2a_bo *bo);
void          *m2a_bo_cpu_map(struct m2a_bo *bo);
void           m2a_bo_cpu_unmap(struct m2a_bo *bo);
void           m2a_bo_sync_cache(struct m2a_bo *bo, uint64_t offset, uint64_t bytes, uint32_t dir);
uint32_t       m2a_bo_pool_evict(struct m2a_device *dev, uint64_t target_free_bytes);
uint32_t       m2a_bo_pool_drain_deferred(struct m2a_device *dev, bool force);
void           m2a_bo_pool_get_stats(struct m2a_device *dev, struct m2a_bo_pool_stats *out);

/* --------------------------------------------------------------------------
 * Residency Set (MTLResidencySet)
 * -------------------------------------------------------------------------- */

struct m2a_residency_set *m2a_residency_set_create(struct m2a_device *dev);
struct m2a_residency_set *m2a_residency_set_retain(struct m2a_residency_set *rs);
void                      m2a_residency_set_release(struct m2a_residency_set *rs);
m2a_status_t              m2a_residency_set_add_bo(struct m2a_residency_set *rs, struct m2a_bo *bo);
bool                      m2a_residency_set_remove_bo(struct m2a_residency_set *rs, const struct m2a_bo *bo);
uint64_t                  m2a_residency_set_commit(struct m2a_residency_set *rs);
uint64_t                  m2a_residency_set_generation(const struct m2a_residency_set *rs);
uint32_t                  m2a_residency_set_count(const struct m2a_residency_set *rs);

/* --------------------------------------------------------------------------
 * Global Descriptor Heaps (Set 3 Texture 64B / Set 4 Sampler 16B)
 * Never-moving base + Epoch-delayed slot reclamation
 * -------------------------------------------------------------------------- */

enum m2a_desc_heap_kind {
    M2A_DESC_HEAP_TEXTURE = 0, /* Set 3, 64 B/slot */
    M2A_DESC_HEAP_SAMPLER = 1, /* Set 4, 16 B/slot */
};

struct m2a_desc_heap_config {
    enum m2a_desc_heap_kind kind;
    uint32_t                max_slots;      /* VMA reserved slots (CLIENT_IOVA) or fixed BO cap */
    uint32_t                chunk_slots;    /* Backing chunk growth granularity on CLIENT_IOVA */
};

m2a_status_t m2a_desc_heap_create(struct m2a_device *dev, const struct m2a_desc_heap_config *cfg,
                                  struct m2a_desc_heap **out_heap);
void         m2a_desc_heap_destroy(struct m2a_desc_heap *heap);

uint64_t     m2a_desc_heap_base_iova(const struct m2a_desc_heap *heap);
uint32_t     m2a_desc_heap_slot_stride(const struct m2a_desc_heap *heap);
uint32_t     m2a_desc_heap_capacity_slots(const struct m2a_desc_heap *heap);
uint32_t     m2a_desc_heap_mapped_slots(const struct m2a_desc_heap *heap);

/* Allocates a descriptor slot, growing demand-mapped backing chunks if CLIENT_IOVA.
 * Returns gpu_resource_id = [ gen_tag (32) | slot_idx (32) ]. */
m2a_status_t m2a_desc_heap_alloc_slot(struct m2a_desc_heap *heap, uint64_t *out_resource_id);
m2a_status_t m2a_desc_heap_write_slot(struct m2a_desc_heap *heap, uint64_t resource_id,
                                      const void *desc_bytes, size_t size);
bool         m2a_desc_heap_validate_id(const struct m2a_desc_heap *heap, uint64_t resource_id);

/* Queues slot for delayed reclamation once all queues pass retire_epoch. */
m2a_status_t m2a_desc_heap_free_slot_at_epoch(struct m2a_desc_heap *heap, uint64_t resource_id,
                                              uint64_t retire_epoch);
uint32_t     m2a_desc_heap_reclaim_retired(struct m2a_desc_heap *heap);

/* Consumes pending TPL1/UCHE descriptor invalidation flag caused by newly populated slots. */
bool         m2a_desc_heap_consume_inval_dirty(struct m2a_desc_heap *heap);

/* Clean BO sync before GPU reads updated descriptor slots */
void         m2a_desc_heap_sync_for_gpu(struct m2a_desc_heap *heap);

/* --------------------------------------------------------------------------
 * Queue, Command Buffer & Single Multiplexed m2a_retire_worker
 * -------------------------------------------------------------------------- */

struct m2a_completion_event {
    uint64_t     commit_seq;
    uint64_t     epoch;
    uint32_t     qslot;
    m2a_status_t status;
    void        *user_ctx;
};

typedef void (*m2a_completion_fn)(const struct m2a_completion_event *ev);
typedef m2a_status_t (*m2a_cb_pre_commit_fn)(struct m2a_cmdbuf *cb, void *user_ctx);

m2a_status_t m2a_queue_create(struct m2a_device *dev, uint32_t priority, struct m2a_queue **out_q);
void         m2a_queue_destroy(struct m2a_queue *q);
uint32_t     m2a_queue_slot(const struct m2a_queue *q);
uint64_t     m2a_queue_id(const struct m2a_queue *q);
m2a_status_t m2a_queue_wait_idle(struct m2a_queue *q);

m2a_status_t m2a_cmdbuf_begin(struct m2a_queue *q, struct m2a_cmdbuf **out_cb);
struct m2a_device      *m2a_cmdbuf_device(struct m2a_cmdbuf *cb);
struct m2a_arena       *m2a_cmdbuf_arena(struct m2a_cmdbuf *cb);
struct m2a_flush_state *m2a_cmdbuf_flush_state(struct m2a_cmdbuf *cb);
uint32_t                m2a_cmdbuf_ib_count(const struct m2a_cmdbuf *cb);
uint32_t                m2a_cmdbuf_total_dwords(const struct m2a_cmdbuf *cb);
m2a_status_t m2a_cmdbuf_add_ib(struct m2a_cmdbuf *cb, struct m2a_bo *cs_bo, uint32_t dwords);
bool         m2a_cmdbuf_try_append_last_ib(struct m2a_cmdbuf *cb,
                                           const uint32_t *dwords,
                                           uint32_t dw_count);
uint32_t     m2a_cmdbuf_ib_count(const struct m2a_cmdbuf *cb);
bool         m2a_cmdbuf_ib_info(const struct m2a_cmdbuf *cb, uint32_t idx,
                                uint64_t *out_iova, uint32_t *out_dwords);
m2a_status_t m2a_cmdbuf_attach_bo(struct m2a_cmdbuf *cb, struct m2a_bo *bo);

#define M2A_A7XX_UBO_ALIGN_BYTES     64ULL
#define M2A_A7XX_UBO_MAX_STAGE_BYTES 65536ULL

/* Resolve a 64B-aligned IOVA for A6XX_UBO descriptors; stages unaligned CPU-mappable slices
 * into a per-CB 64B-aligned slab (deduped by (src_bo, src_offset) and refreshed on commit). */
m2a_status_t m2a_cmdbuf_stage_aligned_ubo(struct m2a_cmdbuf *cb,
                                          struct m2a_bo *src_bo,
                                          uint64_t src_offset,
                                          uint64_t span_bytes,
                                          uint64_t *out_iova,
                                          uint64_t *out_span);
m2a_status_t m2a_cmdbuf_alloc_transient(struct m2a_cmdbuf *cb,
                                        uint64_t bytes,
                                        uint64_t align,
                                        uint32_t bo_flags,
                                        struct m2a_bo **out_bo,
                                        uint64_t *out_offset,
                                        void **out_cpu_ptr);

m2a_status_t m2a_cmdbuf_use_residency(struct m2a_cmdbuf *cb, struct m2a_residency_set *rs);
m2a_status_t m2a_cmdbuf_use_desc_heap(struct m2a_cmdbuf *cb, struct m2a_desc_heap *heap);
m2a_status_t m2a_cmdbuf_defer_heap_slot(struct m2a_cmdbuf *cb, struct m2a_desc_heap *heap,
                                        uint64_t resource_id);
m2a_status_t m2a_cmdbuf_add_wait(struct m2a_cmdbuf *cb, uint64_t sync_id, uint64_t value);
m2a_status_t m2a_cmdbuf_add_signal(struct m2a_cmdbuf *cb, uint64_t sync_id, uint64_t value);
m2a_status_t m2a_cmdbuf_set_completion(struct m2a_cmdbuf *cb, m2a_completion_fn fn, void *user_ctx);
m2a_status_t m2a_cmdbuf_set_pre_commit(struct m2a_cmdbuf *cb, m2a_cb_pre_commit_fn fn, void *user_ctx);

/* Submits CB to GPU; ownership transfers to retire worker on success (caller may wait/release handle). */
m2a_status_t m2a_cmdbuf_commit(struct m2a_cmdbuf *cb, uint64_t *out_epoch);
m2a_status_t m2a_cmdbuf_wait_completed(struct m2a_cmdbuf *cb, uint64_t timeout_ns);
void         m2a_cmdbuf_release(struct m2a_cmdbuf *cb);

/* Unwrap a universal 0xCAFEBABE fat archive or 0xfeedfacf Mach-O wrapper to its "MTLB" slice. */
bool         m2a_unwrap_fat_metallib_slice(const void *data,
                                           size_t size,
                                           const void **out_slice,
                                           size_t *out_size);

#ifdef __cplusplus
}
#endif

#endif /* M2A_H */
