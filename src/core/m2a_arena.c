#include "m2a/m2a.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifdef M2A_HAS_ASAN
#include <sanitizer/asan_interface.h>
#define M2A_ASAN_POISON(addr, sz)   ASAN_POISON_MEMORY_REGION((addr), (sz))
#define M2A_ASAN_UNPOISON(addr, sz) ASAN_UNPOISON_MEMORY_REGION((addr), (sz))
#else
#define M2A_ASAN_POISON(addr, sz)   ((void)(addr), (void)(sz))
#define M2A_ASAN_UNPOISON(addr, sz) ((void)(addr), (void)(sz))
#endif

#define M2A_ARENA_MIN_BLOCK  4096u
#define M2A_ARENA_HEADER_PAD 16u

struct m2a_arena_freelist {
    pthread_mutex_t         lock;
    struct m2a_arena_block *free_blocks;
    size_t                  default_block_size;
    uint32_t                cached_count;
    uint32_t                max_cached;
};

static size_t align_up_size(size_t val, size_t align) {
    size_t mask = align - 1u;
    if (val > SIZE_MAX - mask) {
        return 0u;
    }
    return (val + mask) & ~mask;
}

static uint8_t *block_payload(struct m2a_arena_block *blk) {
    return (uint8_t *)blk + align_up_size(sizeof(*blk), M2A_ARENA_HEADER_PAD);
}

static struct m2a_arena_block *alloc_arena_block(size_t payload_cap) {
    size_t hdr_sz = align_up_size(sizeof(struct m2a_arena_block), M2A_ARENA_HEADER_PAD);
    if (payload_cap > SIZE_MAX - hdr_sz) {
        return NULL;
    }
    struct m2a_arena_block *blk = (struct m2a_arena_block *)malloc(hdr_sz + payload_cap);
    if (!blk) {
        return NULL;
    }
    blk->next = NULL;
    blk->capacity = payload_cap;
    blk->used = 0u;
    M2A_ASAN_POISON(block_payload(blk), blk->capacity);
    return blk;
}

struct m2a_arena_freelist *m2a_arena_freelist_create(size_t default_block_size, uint32_t max_cached) {
    struct m2a_arena_freelist *fl = (struct m2a_arena_freelist *)calloc(1u, sizeof(*fl));
    if (!fl) {
        return NULL;
    }
    if (pthread_mutex_init(&fl->lock, NULL) != 0) {
        M2A_FREE_NULL(fl);
        return NULL;
    }
    fl->default_block_size = default_block_size >= M2A_ARENA_MIN_BLOCK
                                 ? default_block_size
                                 : M2A_ARENA_MIN_BLOCK;
    fl->max_cached = max_cached;
    return fl;
}

void m2a_arena_freelist_destroy(struct m2a_arena_freelist *fl) {
    if (!fl) {
        return;
    }
    pthread_mutex_lock(&fl->lock);
    struct m2a_arena_block *blk = fl->free_blocks;
    fl->free_blocks = NULL;
    fl->cached_count = 0u;
    pthread_mutex_unlock(&fl->lock);

    while (blk) {
        struct m2a_arena_block *next = blk->next;
        M2A_ASAN_UNPOISON(block_payload(blk), blk->capacity);
        M2A_FREE_NULL(blk);
        blk = next;
    }
    pthread_mutex_destroy(&fl->lock);
    M2A_FREE_NULL(fl);
}

void m2a_arena_init(struct m2a_arena *arena, size_t default_block_size) {
    if (!arena) {
        return;
    }
    memset(arena, 0, sizeof(*arena));
    arena->default_block_size = default_block_size >= M2A_ARENA_MIN_BLOCK
                                    ? default_block_size
                                    : M2A_ARENA_MIN_BLOCK;
}

void m2a_arena_acquire(struct m2a_arena *arena, struct m2a_arena_freelist *fl) {
    if (!arena) {
        return;
    }
    m2a_arena_init(arena, fl ? fl->default_block_size : M2A_ARENA_MIN_BLOCK);
    if (!fl) {
        return;
    }
    pthread_mutex_lock(&fl->lock);
    struct m2a_arena_block *blk = fl->free_blocks;
    if (blk) {
        fl->free_blocks = blk->next;
        fl->cached_count--;
    }
    pthread_mutex_unlock(&fl->lock);

    if (blk) {
        blk->next = NULL;
        blk->used = 0u;
        M2A_ASAN_POISON(block_payload(blk), blk->capacity);
        arena->head = blk;
        arena->tail = blk;
        arena->total_capacity = blk->capacity;
    }
}

void m2a_arena_release(struct m2a_arena *arena, struct m2a_arena_freelist *fl) {
    if (!arena) {
        return;
    }
    m2a_arena_reset(arena);

    if (!fl) {
        m2a_arena_destroy(arena);
        return;
    }

    struct m2a_arena_block *blk = arena->head;
    arena->head = NULL;
    arena->tail = NULL;
    arena->total_used = 0u;
    arena->total_capacity = 0u;

    while (blk) {
        struct m2a_arena_block *next = blk->next;
        bool pushed = false;
        if (blk->capacity <= fl->default_block_size * 4u) {
            pthread_mutex_lock(&fl->lock);
            if (fl->cached_count < fl->max_cached) {
                blk->next = fl->free_blocks;
                fl->free_blocks = blk;
                fl->cached_count++;
                pushed = true;
            }
            pthread_mutex_unlock(&fl->lock);
        }
        if (!pushed) {
            M2A_ASAN_UNPOISON(block_payload(blk), blk->capacity);
            M2A_FREE_NULL(blk);
        }
        blk = next;
    }
}

void m2a_arena_destroy(struct m2a_arena *arena) {
    if (!arena) {
        return;
    }
    struct m2a_arena_block *blk = arena->head;
    while (blk) {
        struct m2a_arena_block *next = blk->next;
        M2A_ASAN_UNPOISON(block_payload(blk), blk->capacity);
        M2A_FREE_NULL(blk);
        blk = next;
    }
    arena->head = NULL;
    arena->tail = NULL;
    arena->total_used = 0u;
    arena->total_capacity = 0u;
}

void m2a_arena_reset(struct m2a_arena *arena) {
    if (!arena) {
        return;
    }
    for (struct m2a_arena_block *blk = arena->head; blk; blk = blk->next) {
#if defined(M2A_CONFIG_DEBUG) && !defined(M2A_HAS_ASAN)
        if (blk->used > 0u) {
            memset(block_payload(blk), 0xAA, blk->used);
        }
#endif
        blk->used = 0u;
        M2A_ASAN_POISON(block_payload(blk), blk->capacity);
    }
    arena->tail = arena->head;
    arena->total_used = 0u;
}

void *m2a_arena_alloc(struct m2a_arena *arena, size_t size, size_t align) {
    if (!arena || size == 0u) {
        return NULL;
    }
    if (align == 0u) {
        align = sizeof(void *);
    }
    if ((align & (align - 1u)) != 0u || align > M2A_ARENA_HEADER_PAD) {
        if ((align & (align - 1u)) != 0u) {
            return NULL;
        }
    }

    struct m2a_arena_block *blk = arena->tail;
    while (blk) {
        uint8_t *base = block_payload(blk);
        uintptr_t cur_addr = (uintptr_t)(base + blk->used);
        uintptr_t aligned_addr = (cur_addr + (align - 1u)) & ~(uintptr_t)(align - 1u);
        size_t pad = (size_t)(aligned_addr - cur_addr);
        if (pad <= blk->capacity - blk->used && size <= blk->capacity - blk->used - pad) {
            blk->used += pad + size;
            arena->total_used += pad + size;
            void *ptr = (void *)aligned_addr;
            M2A_ASAN_UNPOISON(ptr, size);
            return ptr;
        }
        if (blk->next && blk->next->used == 0u) {
            blk = blk->next;
            arena->tail = blk;
        } else {
            break;
        }
    }

    size_t req = size + align;
    size_t new_cap = arena->default_block_size;
    if (req > new_cap) {
        new_cap = align_up_size(req, 4096u);
        if (new_cap == 0u) {
            return NULL;
        }
    }

    struct m2a_arena_block *nblk = alloc_arena_block(new_cap);
    if (!nblk) {
        return NULL;
    }
    if (!arena->head) {
        arena->head = nblk;
        arena->tail = nblk;
    } else {
        struct m2a_arena_block *end = arena->tail ? arena->tail : arena->head;
        while (end->next) {
            end = end->next;
        }
        end->next = nblk;
        arena->tail = nblk;
    }
    arena->total_capacity += nblk->capacity;

    uint8_t *base = block_payload(nblk);
    uintptr_t cur_addr = (uintptr_t)base;
    uintptr_t aligned_addr = (cur_addr + (align - 1u)) & ~(uintptr_t)(align - 1u);
    size_t pad = (size_t)(aligned_addr - cur_addr);
    if (pad + size > nblk->capacity) {
        return NULL;
    }
    nblk->used = pad + size;
    arena->total_used += pad + size;
    void *ptr = (void *)aligned_addr;
    M2A_ASAN_UNPOISON(ptr, size);
    return ptr;
}

void *m2a_arena_alloc_zero(struct m2a_arena *arena, size_t size, size_t align) {
    void *ptr = m2a_arena_alloc(arena, size, align);
    if (ptr) {
        memset(ptr, 0, size);
    }
    return ptr;
}

size_t m2a_arena_used(const struct m2a_arena *arena) {
    return arena ? arena->total_used : 0u;
}
