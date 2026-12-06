#ifndef M2A_TYPES_H
#define M2A_TYPES_H

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

#define M2A_GPU_PAGE_SIZE            4096u
#define M2A_MAX_QUEUES               32u
#define M2A_SHADER_ALIGN             128u
#define M2A_BINDLESS_BUF_DESC_SIZE   64u
#define M2A_BINDLESS_TEX_DESC_SIZE   64u
#define M2A_BINDLESS_SAMP_DESC_SIZE  16u

#define M2A_ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))

#define M2A_FREE_NULL(ptr) \
    do {                   \
        free((ptr));       \
        (ptr) = NULL;      \
    } while (0)

typedef enum m2a_status {
    M2A_OK = 0,
    M2A_ERR_INVALID_ARG = -1,
    M2A_ERR_NO_MEM = -2,
    M2A_ERR_OUT_OF_VA = -3,
    M2A_ERR_OVERFLOW = -4,
    M2A_ERR_BAD_HANDLE = -5,
    M2A_ERR_BUSY = -6,
    M2A_ERR_TIMEOUT = -7,
    M2A_ERR_IO = -8,
    M2A_ERR_UNSUPPORTED = -9,
    M2A_ERR_GPU_FAULT = -10,
    M2A_ERR_BOUNDS = -11,
} m2a_status_t;

struct m2a_handle {
    uint32_t idx;
    uint32_t gen;
};

#define M2A_HANDLE_NULL ((struct m2a_handle){ 0u, 0u })

static inline bool m2a_handle_is_null(struct m2a_handle h) {
    return h.idx == 0u && h.gen == 0u;
}

static inline bool m2a_handle_eq(struct m2a_handle a, struct m2a_handle b) {
    return a.idx == b.idx && a.gen == b.gen;
}

static inline uint64_t m2a_handle_to_u64(struct m2a_handle h) {
    return ((uint64_t)h.gen << 32) | (uint64_t)h.idx;
}

static inline struct m2a_handle m2a_handle_from_u64(uint64_t raw) {
    struct m2a_handle h;
    h.idx = (uint32_t)(raw & 0xffffffffu);
    h.gen = (uint32_t)(raw >> 32);
    return h;
}

static inline bool m2a_checked_add_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (!out) {
        return false;
    }
    return !__builtin_add_overflow(a, b, out);
}

static inline bool m2a_checked_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (!out) {
        return false;
    }
    return !__builtin_mul_overflow(a, b, out);
}

static inline bool m2a_is_pow2_u64(uint64_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static inline bool m2a_align_up_u64(uint64_t val, uint64_t align, uint64_t *out) {
    uint64_t sum = 0u;
    if (!out || !m2a_is_pow2_u64(align)) {
        return false;
    }
    if (!m2a_checked_add_u64(val, align - 1u, &sum)) {
        return false;
    }
    *out = sum & ~(align - 1u);
    return true;
}

static inline bool m2a_range_in_bounds(uint64_t base, uint64_t size,
                                       uint64_t offset, uint64_t len) {
    uint64_t base_end = 0u;
    uint64_t off_end = 0u;
    if (!m2a_checked_add_u64(base, size, &base_end)) {
        return false;
    }
    if (!m2a_checked_add_u64(offset, len, &off_end)) {
        return false;
    }
    return off_end <= size;
}

static inline bool m2a_addr_range_in_bounds(uint64_t win_base, uint64_t win_size,
                                            uint64_t addr, uint64_t len) {
    uint64_t win_end = 0u;
    uint64_t addr_end = 0u;
    if (!m2a_checked_add_u64(win_base, win_size, &win_end)) {
        return false;
    }
    if (!m2a_checked_add_u64(addr, len, &addr_end)) {
        return false;
    }
    return addr >= win_base && addr_end <= win_end;
}

static inline uint64_t m2a_max_u64(uint64_t a, uint64_t b) {
    return a > b ? a : b;
}

static inline uint32_t m2a_max_u32(uint32_t a, uint32_t b) {
    return a > b ? a : b;
}

#ifdef __cplusplus
}
#endif

#endif /* M2A_TYPES_H */
