#ifndef M2A_PIXEL_DIFF_H
#define M2A_PIXEL_DIFF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct m2a_int_diff_stats {
    size_t   count;
    size_t   mismatch_count;
    uint64_t max_abs_diff;
    size_t   first_mismatch_idx;
    uint32_t expected_at_first;
    uint32_t actual_at_first;
};

struct m2a_float_diff_stats {
    size_t   count;
    size_t   mismatch_count;
    uint32_t max_ulp_diff;
    double   max_abs_diff;
    size_t   first_mismatch_idx;
    float    expected_at_first;
    float    actual_at_first;
};

struct m2a_image_diff_stats {
    uint32_t width;
    uint32_t height;
    uint8_t  max_abs_u8;
    double   mean_abs_err;
    double   rmse;
    double   psnr_db;
    double   ssim;
};

/* Exact uint32 comparison; returns true when max_abs_diff == 0. */
bool m2a_diff_u32_exact(const uint32_t *actual, const uint32_t *expected,
                        size_t count, struct m2a_int_diff_stats *out);

/* Sign-magnitude IEEE-754 float32 ULP distance comparison; returns true when max_ulp <= max_allowed_ulp. */
bool m2a_diff_f32_ulp(const float *actual, const float *expected, size_t count,
                      uint32_t max_allowed_ulp, struct m2a_float_diff_stats *out);

/* RGBA8 image comparison computing max_abs_err, RMSE, PSNR, and global luminance SSIM. */
bool m2a_diff_rgba8(const uint8_t *actual, const uint8_t *expected,
                    uint32_t width, uint32_t height, uint32_t stride_bytes,
                    struct m2a_image_diff_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* M2A_PIXEL_DIFF_H */
