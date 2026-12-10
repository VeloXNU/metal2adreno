#ifndef M2A_IOS_ABI_H
#define M2A_IOS_ABI_H

#include "m2a/m2a.h"
#include "m2a/m2a_transport.h"
#include "m2a/m2a_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M2A_IOS_ABI_VERSION          1u
#define M2A_IOS_ABI_VERSION_V2       2u
#define M2A_IOS_ENV_SERVICE          "M2A_IOS_SERVICE"
#define M2A_IOS_ENV_OPEN_TYPE        "M2A_IOS_OPEN_TYPE"
#define M2A_IOS_ENV_ABI_VERSION      "M2A_IOS_ABI_VERSION"
#define M2A_IOS_ENV_ABI              "M2A_IOS_ABI"
#define M2A_IOS_ENV_TUNNEL_MAGIC     "M2A_IOS_TUNNEL_MAGIC"
#define M2A_IOS_ENV_TUNNEL_CARRIER   "M2A_IOS_TUNNEL_CARRIER"

#ifndef M2A_IOS_DEFAULT_SERVICE
#define M2A_IOS_DEFAULT_SERVICE      "AdrenoAccelerator"
#endif
#ifndef M2A_IOS_DEFAULT_OPEN_TYPE
#define M2A_IOS_DEFAULT_OPEN_TYPE    0u
#endif
#ifndef M2A_IOS_DEFAULT_ABI
#define M2A_IOS_DEFAULT_ABI          M2A_IOS_ABI_AUTO
#endif
#ifndef M2A_IOS_DEFAULT_TUNNEL_MAGIC
#define M2A_IOS_DEFAULT_TUNNEL_MAGIC 0u
#endif

#define M2A_IOS_MAX_NOTE_WORDS       16u
#define M2A_IOS_V2_MAX_NOTE_WORDS    30u
#define M2A_IOS_V2_MAX_SUBMIT_BUFS   128u
#define M2A_IOS_MAX_SUBMIT_ITEMS     (1u << 20)

enum m2a_ios_abi_mode {
    M2A_IOS_ABI_AUTO = 0u,
    M2A_IOS_ABI_V1   = 1u,
    M2A_IOS_ABI_V2   = 2u,
};

/* Default IOKit user-client method selectors (overridable via m2a_ios_selector_table). */
enum m2a_ios_selector {
    M2A_IOS_SEL_QUERY_CAPS          = 0u,
    M2A_IOS_SEL_BO_ALLOC            = 1u,
    M2A_IOS_SEL_BO_FREE             = 2u,
    M2A_IOS_SEL_BO_VMA_MAP          = 3u,
    M2A_IOS_SEL_BO_VMA_UNMAP        = 4u,
    M2A_IOS_SEL_BO_IMPORT_IOSURFACE = 5u,
    M2A_IOS_SEL_BO_SYNC_CACHE       = 6u,
    M2A_IOS_SEL_QUEUE_CREATE        = 7u,
    M2A_IOS_SEL_QUEUE_DESTROY       = 8u,
    M2A_IOS_SEL_SUBMIT              = 9u,
    M2A_IOS_SEL_WAIT_FENCE          = 10u,
    M2A_IOS_SEL_READ_TIMESTAMP      = 11u,
    M2A_IOS_SEL_SET_PRIORITY        = 12u,
    M2A_IOS_SEL_SEND_NOTE           = 13u,
};

struct m2a_ios_selector_table {
    uint32_t query_caps;
    uint32_t bo_alloc;
    uint32_t bo_free;
    uint32_t bo_vma_map;
    uint32_t bo_vma_unmap;
    uint32_t bo_import_iosurface;
    uint32_t bo_sync_cache;
    uint32_t queue_create;
    uint32_t queue_destroy;
    uint32_t submit;
    uint32_t wait_fence;
    uint32_t read_timestamp;
    uint32_t set_priority;
    uint32_t send_note;
};

/*
 * Fixed-width ABI structures exchanged across IOConnectCallMethod.
 * All structures have explicit padding and natural 8-byte alignment.
 */
struct m2a_ios_abi_caps_out {
    uint32_t abi_version;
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
_Static_assert(sizeof(struct m2a_ios_abi_caps_out) == 72u, "caps_out ABI size");

struct m2a_ios_abi_bo_alloc_in {
    uint64_t bytes;
    uint32_t flags;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_bo_alloc_in) == 16u, "bo_alloc_in ABI size");

struct m2a_ios_abi_bo_alloc_out {
    uint64_t bo_handle;
    uint64_t alloc_size;
    uint32_t cpu_token;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_bo_alloc_out) == 24u, "bo_alloc_out ABI size");

struct m2a_ios_abi_bo_free_in {
    uint64_t bo_handle;
};
_Static_assert(sizeof(struct m2a_ios_abi_bo_free_in) == 8u, "bo_free_in ABI size");

struct m2a_ios_abi_vma_map_in {
    uint64_t bo_handle;
    uint64_t bo_offset;
    uint64_t iova;
    uint64_t map_bytes;
    uint32_t prot_flags;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_vma_map_in) == 40u, "vma_map_in ABI size");

struct m2a_ios_abi_vma_unmap_in {
    uint64_t bo_handle;
    uint64_t iova;
    uint64_t map_bytes;
};
_Static_assert(sizeof(struct m2a_ios_abi_vma_unmap_in) == 24u, "vma_unmap_in ABI size");

struct m2a_ios_abi_import_in {
    uint64_t host_addr;
    uint64_t bytes;
    uint32_t surface_id;
    uint32_t plane;
    uint32_t flags;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_import_in) == 32u, "import_in ABI size");

struct m2a_ios_abi_import_out {
    uint64_t bo_handle;
    uint64_t alloc_size;
    uint32_t cpu_token;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_import_out) == 24u, "import_out ABI size");

struct m2a_ios_abi_cache_sync_in {
    uint64_t bo_handle;
    uint64_t offset;
    uint64_t bytes;
    uint32_t dir;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_cache_sync_in) == 32u, "cache_sync_in ABI size");

struct m2a_ios_abi_queue_create_in {
    uint32_t priority;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_queue_create_in) == 8u, "queue_create_in ABI size");

struct m2a_ios_abi_queue_create_out {
    uint64_t qid;
    uint32_t qslot;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_queue_create_out) == 16u, "queue_create_out ABI size");

struct m2a_ios_abi_queue_destroy_in {
    uint64_t qid;
    uint32_t qslot;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_queue_destroy_in) == 16u, "queue_destroy_in ABI size");

struct m2a_ios_abi_ib_desc {
    uint64_t iova;
    uint32_t dwords;
    uint32_t flags;
};
_Static_assert(sizeof(struct m2a_ios_abi_ib_desc) == 16u, "ib_desc ABI size");

struct m2a_ios_abi_sync_desc {
    uint64_t sync_id;
    uint64_t value;
};
_Static_assert(sizeof(struct m2a_ios_abi_sync_desc) == 16u, "sync_desc ABI size");

struct m2a_ios_abi_submit_hdr {
    uint64_t qid;
    uint32_t ib_count;
    uint32_t wait_count;
    uint32_t signal_count;
    uint32_t flags;
};
_Static_assert(sizeof(struct m2a_ios_abi_submit_hdr) == 24u, "submit_hdr ABI size");

struct m2a_ios_abi_submit_out {
    uint64_t fence;
    int32_t  status;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_abi_submit_out) == 16u, "submit_out ABI size");

struct m2a_ios_abi_wait_fence_in {
    uint64_t qid;
    uint64_t fence;
    uint64_t timeout_ns;
};
_Static_assert(sizeof(struct m2a_ios_abi_wait_fence_in) == 24u, "wait_fence_in ABI size");

struct m2a_ios_abi_priority_in {
    uint32_t fg;
    uint32_t bg;
};
_Static_assert(sizeof(struct m2a_ios_abi_priority_in) == 8u, "priority_in ABI size");

struct m2a_ios_abi_note_in {
    uint32_t kind;
    uint32_t count;
    uint32_t words[M2A_IOS_MAX_NOTE_WORDS];
};
_Static_assert(sizeof(struct m2a_ios_abi_note_in) == 72u, "note_in ABI size");

/* --------------------------------------------------------------------------
 * iOS IOUserClient ABI v2 Selectors and Fixed-Width Wire Structures
 * -------------------------------------------------------------------------- */

enum m2a_ios_v2_selector {
    M2A_IOS_V2_SEL_QUERY         = 1u,
    M2A_IOS_V2_SEL_BO_ALLOC      = 2u,
    M2A_IOS_V2_SEL_BO_MAP        = 3u,
    M2A_IOS_V2_SEL_BO_FREE       = 4u,
    M2A_IOS_V2_SEL_SUBMIT        = 5u,
    M2A_IOS_V2_SEL_WAIT_FENCE    = 6u,
    M2A_IOS_V2_SEL_GET_TIMESTAMP = 7u,
    M2A_IOS_V2_SEL_GET_STATUS    = 8u,
    M2A_IOS_V2_SEL_CREATE_QUEUE  = 11u,
    M2A_IOS_V2_SEL_CLOSE_QUEUE   = 12u,
    M2A_IOS_V2_SEL_BO_CPU_MAP    = 13u,
    M2A_IOS_V2_SEL_BO_CPU_UNMAP  = 14u,
    M2A_IOS_V2_SEL_GET_DEV_INFO  = 15u,
    M2A_IOS_V2_SEL_BO_IMPORT     = 16u,
    M2A_IOS_V2_SEL_SET_PRIORITY  = 17u,
    M2A_IOS_V2_SEL_NOTE          = 18u,
};

struct m2a_ios_v2_tunnel_hdr {
    uint32_t magic;
    uint32_t method;
};
_Static_assert(sizeof(struct m2a_ios_v2_tunnel_hdr) == 8u, "v2 tunnel_hdr ABI size");

struct m2a_ios_v2_abi_params {
    uint64_t gpu_va_base;
    uint64_t gpu_va_size;
    uint64_t max_bo_bytes;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_params) == 24u, "v2 params ABI size");

struct m2a_ios_v2_abi_device_info {
    uint32_t chip_id;
    uint32_t gmem_bytes;
    uint64_t gmem_base;
    uint64_t uche_trap_base;
    uint64_t va_start;
    uint64_t va_size;
    uint32_t highest_bank_bit;
    uint32_t ubwc_swizzle;
    uint32_t macrotile_mode;
    uint32_t ubwc_version;
    uint32_t flags;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_device_info) == 64u, "v2 device_info ABI size");

struct m2a_ios_v2_abi_bo_alloc_in {
    uint64_t bytes;
    uint32_t align_log2;
    uint32_t contiguous;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_alloc_in) == 16u, "v2 bo_alloc_in ABI size");

struct m2a_ios_v2_abi_bo_alloc_out {
    uint64_t handle;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_alloc_out) == 8u, "v2 bo_alloc_out ABI size");

struct m2a_ios_v2_abi_bo_import_in {
    uint64_t address;
    uint64_t bytes;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_import_in) == 16u, "v2 bo_import_in ABI size");

struct m2a_ios_v2_abi_bo_map_in {
    uint64_t handle;
    uint64_t iova;
    uint32_t permissions;
    uint32_t writeback;
    uint32_t shareability;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_map_in) == 32u, "v2 bo_map_in ABI size");

struct m2a_ios_v2_abi_bo_map_out {
    uint64_t iova;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_map_out) == 8u, "v2 bo_map_out ABI size");

struct m2a_ios_v2_abi_bo_free_in {
    uint64_t handle;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_free_in) == 8u, "v2 bo_free_in ABI size");

struct m2a_ios_v2_abi_bo_cpu_map_in {
    uint64_t handle;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_cpu_map_in) == 8u, "v2 bo_cpu_map_in ABI size");

struct m2a_ios_v2_abi_bo_cpu_map_out {
    uint32_t token;
    uint32_t reserved;
    uint64_t bytes;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_cpu_map_out) == 16u, "v2 bo_cpu_map_out ABI size");

struct m2a_ios_v2_abi_bo_cpu_unmap_in {
    uint64_t handle;
    uint32_t token;
    uint32_t reserved;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_bo_cpu_unmap_in) == 16u, "v2 bo_cpu_unmap_in ABI size");

struct m2a_ios_v2_abi_submit_buffer {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_submit_buffer) == 24u, "v2 submit_buffer ABI size");

struct m2a_ios_v2_abi_submit_in {
    uint32_t                             buffer_count;
    uint32_t                             reserved;
    uint64_t                             queue;
    uint64_t                             wait_fence;
    uint64_t                             wait_timeout_ns;
    struct m2a_ios_v2_abi_submit_buffer  buffers[M2A_IOS_V2_MAX_SUBMIT_BUFS];
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_submit_in) == 3104u, "v2 submit_in ABI size");

struct m2a_ios_v2_abi_submit_out {
    uint64_t fence;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_submit_out) == 8u, "v2 submit_out ABI size");

struct m2a_ios_v2_abi_wait_fence_in {
    uint64_t fence;
    uint64_t timeout_ns;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_wait_fence_in) == 16u, "v2 wait_fence_in ABI size");

struct m2a_ios_v2_abi_timestamp_out {
    uint64_t ticks;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_timestamp_out) == 8u, "v2 timestamp_out ABI size");

struct m2a_ios_v2_abi_queue_in {
    uint64_t queue;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_queue_in) == 8u, "v2 queue_in ABI size");

struct m2a_ios_v2_abi_queue_out {
    uint64_t queue;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_queue_out) == 8u, "v2 queue_out ABI size");

struct m2a_ios_v2_abi_priority_in {
    uint32_t foreground;
    uint32_t background;
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_priority_in) == 8u, "v2 priority_in ABI size");

struct m2a_ios_v2_abi_note_in {
    uint32_t kind;
    uint32_t count;
    uint32_t words[M2A_IOS_V2_MAX_NOTE_WORDS];
};
_Static_assert(sizeof(struct m2a_ios_v2_abi_note_in) == 128u, "v2 note_in ABI size");

/* Descriptor passed to m2a_bo_import_host when flags includes M2A_BO_IOSURFACE */
struct m2a_ios_surface_import_desc {
    uint32_t surface_id;
    uint32_t plane;
    void    *iosurface_ref;
    uint64_t bytes;
};

/*
 * Injectable IOKit + IOSurface vtable.
 * On Darwin/iOS this defaults to real IOKit.framework / IOSurface.framework calls.
 * On non-Apple hosts (or when overridden for unit tests) it routes through the
 * deterministic in-process mock ABI simulator or test spy.
 */
struct m2a_ios_iokit_vtable {
    int32_t (*service_matching_open)(void *uctx, const char *service_name,
                                     uint32_t open_type, uint64_t *out_conn);
    int32_t (*service_close)(void *uctx, uint64_t conn);
    int32_t (*call_method)(void *uctx, uint64_t conn, uint32_t selector,
                           const uint64_t *in_scalars, uint32_t in_scalar_cnt,
                           const void *in_struct, size_t in_struct_sz,
                           uint64_t *out_scalars, uint32_t *io_out_scalar_cnt,
                           void *out_struct, size_t *io_out_struct_sz);
    int32_t (*map_memory64)(void *uctx, uint64_t conn, uint32_t mem_type,
                            uint64_t *io_addr, uint64_t *io_size, uint32_t options);
    int32_t (*unmap_memory64)(void *uctx, uint64_t conn, uint32_t mem_type, uint64_t addr);
    int32_t (*iosurface_lookup)(void *uctx, uint32_t surface_id, void *surface_ref,
                                uint32_t plane, uint64_t *out_bytes,
                                void **out_base_addr, uint32_t *out_surface_id,
                                void **out_retained_ref);
    void    (*iosurface_release)(void *uctx, void *retained_ref);
    uint32_t (*iosurface_get_seed)(void *uctx, void *retained_ref);
    uint32_t (*host_range_vm_flags)(void *uctx, const void *addr, uint64_t bytes);
};

#define M2A_IOS_VM_FLAG_READONLY     (1u << 0)
#define M2A_IOS_VM_FLAG_MAX_READONLY (1u << 1)
#define M2A_IOS_VM_FLAG_SHARED       (1u << 2)
#define M2A_IOS_VM_FLAG_FILE_BACKED  (1u << 3)
#define M2A_IOS_VM_FLAG_COW_OR_PRIV  (1u << 4)

struct m2a_ios_transport_cfg {
    const char                        *service_name;          /* NULL => M2A_IOS_SERVICE env or default */
    uint32_t                           open_type;             /* Overridable by M2A_IOS_OPEN_TYPE env */
    bool                               use_custom_selectors;
    struct m2a_ios_selector_table      selectors;
    uint32_t                           cap_flags_mask;        /* 0 => keep all kernel-reported cap_flags */
    bool                               force_mock_backend;    /* Force built-in ABI simulator */
    const struct m2a_ios_iokit_vtable *iokit_vtable;          /* NULL => platform default */
    void                              *iokit_user_ctx;
    enum m2a_ios_abi_mode              abi_mode;              /* AUTO/V1/V2; overridable by M2A_IOS_ABI* env */
    uint32_t                           tunnel_magic;          /* 0 => direct selectors only; non-zero enables tunnel fallback */
    uint32_t                           tunnel_carrier_sel;    /* Carrier selector for tunnel mode (0..18) */
    bool                               tunnel_carrier_fixed;  /* true => skip carrier scan and use tunnel_carrier_sel */
};

struct m2a_ios_transport_stats {
    uint64_t call_method_count;
    uint64_t bo_alloc_count;
    uint64_t iosurface_import_count;
    uint64_t vma_map_count;
    uint64_t cache_clean_count;
    uint64_t cache_inval_count;
    uint64_t iosurf_clean_skip_count;
    uint64_t iosurf_clean_run_count;
    uint64_t iosurf_clean_kib;
    uint64_t nocopy_clean_run_count;
    uint64_t nocopy_clean_kib;
    uint64_t nocopy_ro_skip_count;
    uint64_t nocopy_ro_skip_kib;
    uint64_t nocopy_sro_clean_count;
    uint64_t nocopy_sro_clean_kib;
    uint64_t submit_count;
    uint64_t wait_fence_count;
    uint64_t note_count;
    uint32_t last_selector;
};

void m2a_ios_default_config(struct m2a_ios_transport_cfg *out_cfg);

m2a_status_t m2a_ios_adreno_create(const struct m2a_ios_transport_cfg *cfg,
                                   const struct m2a_transport_ops **out_ops,
                                   void **out_ctx);
void         m2a_ios_adreno_destroy(void *ctx);

/* Direct transport-level IOSurface import (and device-level wrapper integrating VMA) */
m2a_status_t m2a_ios_bo_import_iosurface(void *ctx, uint32_t surface_id,
                                         void *iosurface_ref, uint32_t plane,
                                         uint64_t logical_bytes, uint32_t flags,
                                         struct m2a_bo *out);
m2a_status_t m2a_ios_import_iosurface(struct m2a_device *dev, uint32_t surface_id,
                                      void *iosurface_ref, uint32_t plane,
                                      uint64_t logical_bytes, uint32_t flags,
                                      struct m2a_bo **out_bo);

m2a_status_t m2a_ios_adreno_get_stats(void *ctx, struct m2a_ios_transport_stats *out_stats);
const char  *m2a_ios_adreno_service_name(void *ctx);
uint32_t     m2a_ios_adreno_open_type(void *ctx);
uint32_t     m2a_ios_adreno_abi_version(void *ctx);
bool         m2a_ios_adreno_tunnel_active(void *ctx, uint32_t *out_carrier_sel);

/* Mock/ABI helper registration for offline host testing */
m2a_status_t m2a_ios_mock_register_surface(void *ctx, uint32_t surface_id,
                                           void *backing, uint64_t bytes,
                                           void **out_ref);
void         m2a_ios_mock_unregister_surface(void *ctx, uint32_t surface_id);
void         m2a_ios_mock_bump_surface_seed(void *ctx, uint32_t surface_id);
void         m2a_ios_mock_set_host_vm_flags(void *ctx, uint32_t flags);
m2a_status_t m2a_ios_mock_verify_vma_mapped(void *ctx, uint64_t iova, uint64_t bytes, bool *out_mapped);

/* Pure-C ABI submit payload packing/unpacking helpers */
m2a_status_t m2a_ios_pack_submit_payload(uint64_t qid,
                                         const struct m2a_ib *ibs, uint32_t ib_count,
                                         const struct m2a_sync_point *waits, uint32_t wait_count,
                                         const struct m2a_sync_point *signals, uint32_t signal_count,
                                         void *out_buf, size_t out_cap, size_t *out_written);
m2a_status_t m2a_ios_v2_pack_submit(uint64_t qid,
                                      const struct m2a_ib *ibs, uint32_t ib_count,
                                      const uint64_t *ib_handles,
                                      const struct m2a_sync_point *waits, uint32_t wait_count,
                                      uint64_t wait_timeout_ns,
                                      struct m2a_ios_v2_abi_submit_in *out_req);

#ifdef __cplusplus
}
#endif

#endif /* M2A_IOS_ABI_H */
