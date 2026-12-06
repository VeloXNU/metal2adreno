#ifndef M2A_KGSL_UAPI_H
#define M2A_KGSL_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>
#include <stddef.h>

#define M2A_KGSL_IOC_TYPE 0x09u

/* Context creation flags */
#define M2A_KGSL_CONTEXT_SAVE_GMEM          0x00000001u
#define M2A_KGSL_CONTEXT_NO_GMEM_ALLOC      0x00000002u
#define M2A_KGSL_CONTEXT_PREAMBLE           0x00000010u
#define M2A_KGSL_CONTEXT_PER_CONTEXT_TS     0x00000040u
#define M2A_KGSL_CONTEXT_NO_FAULT_TOLERANCE 0x00000200u
#define M2A_KGSL_CONTEXT_PRIORITY_SHIFT     12u
#define M2A_KGSL_CONTEXT_PRIORITY_MASK      0x0000f000u
#define M2A_KGSL_CONTEXT_TYPE_SHIFT         20u
#define M2A_KGSL_CONTEXT_TYPE_CL            2u
#define M2A_KGSL_CONTEXT_TYPE_VK            5u

/* Command batch flags */
#define M2A_KGSL_CMDBATCH_SUBMIT_IB_LIST    0x00000004u
#define M2A_KGSL_CMDBATCH_PROFILING         0x00000010u
#define M2A_KGSL_CMDBATCH_SYNC              0x00000400u

/* GPU command object flags */
#define M2A_KGSL_CMDLIST_IB                 0x00000001u
#define M2A_KGSL_OBJLIST_MEMOBJ             0x00000008u
#define M2A_KGSL_OBJLIST_PROFILE            0x00000010u

/* Syncpoint types */
#define M2A_KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP 0u
#define M2A_KGSL_CMD_SYNCPOINT_TYPE_FENCE     1u

/* Memory allocation flags */
#define M2A_KGSL_MEMFLAGS_GPUREADONLY       (1ULL << 24)
#define M2A_KGSL_MEMFLAGS_GPUWRITEONLY      (1ULL << 25)
#define M2A_KGSL_CACHEMODE_SHIFT            26u
#define M2A_KGSL_CACHEMODE_WRITECOMBINE     0ULL
#define M2A_KGSL_CACHEMODE_UNCACHED         1ULL
#define M2A_KGSL_CACHEMODE_WRITETHROUGH     2ULL
#define M2A_KGSL_CACHEMODE_WRITEBACK        3ULL
#define M2A_KGSL_MEMFLAGS_USE_CPU_MAP       (1ULL << 28)
#define M2A_KGSL_MEMFLAGS_IOCOHERENT        (1ULL << 31)
#define M2A_KGSL_MEMFLAGS_GUARD_PAGE        (1ULL << 33)

/* Cache sync ops */
#define M2A_KGSL_GPUMEM_CACHE_CLEAN         (1u << 0)
#define M2A_KGSL_GPUMEM_CACHE_INV           (1u << 1)

/* Property IDs */
#define M2A_KGSL_PROP_DEVICE_INFO           0x1u
#define M2A_KGSL_PROP_GPU_RESET_STAT        0x9u
#define M2A_KGSL_PROP_UCHE_GMEM_VADDR       0x13u
#define M2A_KGSL_PROP_HIGHEST_BANK_BIT      0x17u
#define M2A_KGSL_PROP_DEVICE_BITNESS        0x18u
#define M2A_KGSL_PROP_UBWC_MODE             0x1Bu
#define M2A_KGSL_PROP_GPU_VA64_SIZE         0x2Cu
#define M2A_KGSL_PROP_IS_RAYTRACING_ENABLED 0x2Du
#define M2A_KGSL_PROP_UCHE_TRAP_BASE        0x2Fu

/* UBWC modes */
#define M2A_KGSL_UBWC_NONE                  0u
#define M2A_KGSL_UBWC_1_0                   1u
#define M2A_KGSL_UBWC_2_0                   2u
#define M2A_KGSL_UBWC_3_0                   3u
#define M2A_KGSL_UBWC_4_0                   4u

/* Perfcounter group */
#define M2A_KGSL_PERFCOUNTER_GROUP_ALWAYSON 0x1Bu

struct m2a_kgsl_devinfo {
    unsigned int device_id;
    unsigned int chip_id;
    unsigned int mmu_enabled;
    unsigned long gmem_gpubaseaddr;
    unsigned int gpu_id;
    size_t gmem_sizebytes;
};

struct m2a_kgsl_device_getproperty {
    unsigned int type;
    void *value;
    size_t sizebytes;
};

struct m2a_kgsl_device_waittimestamp_ctxtid {
    unsigned int context_id;
    unsigned int timestamp;
    unsigned int timeout;
};

struct m2a_kgsl_drawctxt_create {
    unsigned int flags;
    unsigned int drawctxt_id;
};

struct m2a_kgsl_drawctxt_destroy {
    unsigned int drawctxt_id;
};

struct m2a_kgsl_gpuobj_alloc {
    __u64 size;
    __u64 flags;
    __u64 va_len;
    __u64 mmapsize;
    unsigned int id;
    unsigned int metadata_len;
    __u64 metadata;
};

struct m2a_kgsl_gpuobj_free {
    __u64 flags;
    __u64 priv;
    unsigned int id;
    unsigned int type;
    unsigned int len;
};

struct m2a_kgsl_gpuobj_info {
    __u64 gpuaddr;
    __u64 flags;
    __u64 size;
    __u64 va_len;
    __u64 va_addr;
    unsigned int id;
};

struct m2a_kgsl_gpuobj_sync_obj {
    __u64 offset;
    __u64 length;
    unsigned int id;
    unsigned int op;
};

struct m2a_kgsl_gpuobj_sync {
    __u64 objs;
    unsigned int obj_len;
    unsigned int count;
};

struct m2a_kgsl_command_object {
    __u64 offset;
    __u64 gpuaddr;
    __u64 size;
    unsigned int flags;
    unsigned int id;
};

struct m2a_kgsl_cmd_syncpoint_timestamp {
    unsigned int context_id;
    unsigned int timestamp;
};

struct m2a_kgsl_command_syncpoint {
    __u64 priv;
    __u64 size;
    unsigned int type;
};

struct m2a_kgsl_gpu_command {
    __u64 flags;
    __u64 cmdlist;
    unsigned int cmdsize;
    unsigned int numcmds;
    __u64 objlist;
    unsigned int objsize;
    unsigned int numobjs;
    __u64 synclist;
    unsigned int syncsize;
    unsigned int numsyncs;
    unsigned int context_id;
    unsigned int timestamp;
};

struct m2a_kgsl_cmdbatch_profiling_buffer {
    __u64 wall_clock_s;
    __u64 wall_clock_ns;
    __u64 gpu_ticks_queued;
    __u64 gpu_ticks_submitted;
    __u64 gpu_ticks_retired;
};

struct m2a_kgsl_perfcounter_read_group {
    unsigned int groupid;
    unsigned int countable;
    unsigned long long value;
};

struct m2a_kgsl_perfcounter_read {
    struct m2a_kgsl_perfcounter_read_group *reads;
    unsigned int count;
    unsigned int __pad[2];
};

#define M2A_IOCTL_KGSL_DEVICE_GETPROPERTY \
    _IOWR(M2A_KGSL_IOC_TYPE, 0x2, struct m2a_kgsl_device_getproperty)
#define M2A_IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID \
    _IOW(M2A_KGSL_IOC_TYPE, 0x7, struct m2a_kgsl_device_waittimestamp_ctxtid)
#define M2A_IOCTL_KGSL_DRAWCTXT_CREATE \
    _IOWR(M2A_KGSL_IOC_TYPE, 0x13, struct m2a_kgsl_drawctxt_create)
#define M2A_IOCTL_KGSL_DRAWCTXT_DESTROY \
    _IOW(M2A_KGSL_IOC_TYPE, 0x14, struct m2a_kgsl_drawctxt_destroy)
#define M2A_IOCTL_KGSL_PERFCOUNTER_READ \
    _IOWR(M2A_KGSL_IOC_TYPE, 0x3B, struct m2a_kgsl_perfcounter_read)
#define M2A_IOCTL_KGSL_GPUOBJ_ALLOC \
    _IOWR(M2A_KGSL_IOC_TYPE, 0x45, struct m2a_kgsl_gpuobj_alloc)
#define M2A_IOCTL_KGSL_GPUOBJ_FREE \
    _IOW(M2A_KGSL_IOC_TYPE, 0x46, struct m2a_kgsl_gpuobj_free)
#define M2A_IOCTL_KGSL_GPUOBJ_INFO \
    _IOWR(M2A_KGSL_IOC_TYPE, 0x47, struct m2a_kgsl_gpuobj_info)
#define M2A_IOCTL_KGSL_GPUOBJ_SYNC \
    _IOW(M2A_KGSL_IOC_TYPE, 0x49, struct m2a_kgsl_gpuobj_sync)
#define M2A_IOCTL_KGSL_GPU_COMMAND \
    _IOWR(M2A_KGSL_IOC_TYPE, 0x4A, struct m2a_kgsl_gpu_command)

#endif /* M2A_KGSL_UAPI_H */
