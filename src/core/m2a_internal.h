#ifndef M2A_INTERNAL_H
#define M2A_INTERNAL_H

#include <pthread.h>
#include "m2a/m2a.h"

#define M2A_BO_POOL_BUCKETS 32u

struct m2a_bo_pool {
    pthread_mutex_t lock;
    struct m2a_bo  *heads[M2A_BO_POOL_BUCKETS];
    struct m2a_bo  *tails[M2A_BO_POOL_BUCKETS];
    struct m2a_bo  *deferred_head;
    struct m2a_bo  *deferred_tail;
    uint64_t        max_bytes;
    uint64_t        pooled_bytes;
    uint32_t        pooled_count;
    uint64_t        deferred_bytes;
    uint32_t        deferred_count;
    uint64_t        hit_count;
    uint64_t        miss_count;
    uint64_t        evict_count;
    uint64_t        lru_clock;
};

struct m2a_device {
    const struct m2a_transport_ops *tr_ops;
    void                           *tr_ctx;
    struct m2a_gpu_caps             caps;
    struct m2a_chip_info            chip_info;
    struct m2a_vma                 *vma;
    struct m2a_arena_freelist      *arena_fl;
    struct m2a_bo_pool              bo_pool;
    pthread_mutex_t                 cpu_map_lock;
    atomic_uint_fast32_t            total_in_flight;
    atomic_uint_fast64_t            last_submit_ns;

    /* Global monotonic 64-bit software epoch vector.
     * retired_epoch[] is initialized to 0 ONLY ONCE in m2a_device_create(). */
    atomic_uint_fast64_t            next_epoch;
    atomic_uint_fast64_t            retired_epoch[M2A_MAX_QUEUES];

    /* Queue slot allocation & tracking */
    pthread_mutex_t                 queue_lock;
    uint32_t                        qslot_used_mask;
    struct m2a_queue               *queues[M2A_MAX_QUEUES];

    /* Single multiplexed m2a_retire_worker */
    pthread_mutex_t                 retire_lock;
    pthread_cond_t                  retire_cond;
    pthread_cond_t                  retire_idle_cond;
    pthread_t                       retire_thread;
    bool                            retire_running;
    bool                            retire_stop;
    struct m2a_cmdbuf              *retire_head;
    struct m2a_cmdbuf              *retire_tail;
    atomic_uint_fast64_t            commit_seq_gen;
    _Atomic(struct m2a_bo *)        border_color_bo;
    _Atomic(const struct a7xx_sysmem_clear3d *) clear3d;
};

struct m2a_queue {
    struct m2a_device   *dev;
    uint32_t             qslot;
    uint64_t             qid;
    uint32_t             priority;
    pthread_mutex_t      submit_lock;
    pthread_mutex_t      vsc_lock;
    struct m2a_bo       *vsc_bo;
    atomic_uint_fast64_t last_submitted_epoch;
    atomic_uint_fast32_t in_flight_count;
};

/* Internal residency snapshot helper for cmdbuf commit */
m2a_status_t m2a_residency_set_snapshot_bos(struct m2a_residency_set *rs,
                                            struct m2a_bo ***out_bos,
                                            uint32_t *out_count);

/* Internal BO pool helpers */
void m2a_bo_pool_init(struct m2a_bo_pool *pool, uint64_t max_bytes);
void m2a_bo_pool_destroy(struct m2a_device *dev);
bool m2a_bo_is_retired(const struct m2a_device *dev, const struct m2a_bo *bo);

/* Internal retire worker entrypoints */
m2a_status_t m2a_retire_worker_start(struct m2a_device *dev);
void         m2a_retire_worker_stop(struct m2a_device *dev);
void         m2a_retire_enqueue(struct m2a_device *dev, struct m2a_cmdbuf *cb);

#endif /* M2A_INTERNAL_H */
