#include "m2a_pixel_diff.h"

#include <math.h>
#include <string.h>

static uint32_t f32_to_ordered_int(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    if ((u & 0x80000000u) != 0u) {
        return 0x80000000u - (u & 0x7fffffffu);
    }
    return u + 0x80000000u;
}

static bool f32_is_nan(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return ((u & 0x7f800000u) == 0x7f800000u) && ((u & 0x007fffffu) != 0u);
}

bool m2a_diff_u32_exact(const uint32_t *actual, const uint32_t *expected,
                        size_t count, struct m2a_int_diff_stats *out) {
    struct m2a_int_diff_stats st;
    memset(&st, 0, sizeof(st));
    st.count = count;

    if (!actual || !expected) {
        if (out) {
            *out = st;
        }
        return false;
    }

    for (size_t i = 0u; i < count; i++) {
        uint32_t a = actual[i];
        uint32_t e = expected[i];
        if (a != e) {
            uint64_t diff = (a > e) ? (uint64_t)(a - e) : (uint64_t)(e - a);
            if (st.mismatch_count == 0u) {
                st.first_mismatch_idx = i;
                st.expected_at_first = e;
                st.actual_at_first = a;
            }
            if (diff > st.max_abs_diff) {
                st.max_abs_diff = diff;
            }
            st.mismatch_count++;
        }
    }

    if (out) {
        *out = st;
    }
    return st.mismatch_count == 0u;
}

bool m2a_diff_f32_ulp(const float *actual, const float *expected, size_t count,
                      uint32_t max_allowed_ulp, struct m2a_float_diff_stats *out) {
    struct m2a_float_diff_stats st;
    memset(&st, 0, sizeof(st));
    st.count = count;

    if (!actual || !expected) {
        if (out) {
            *out = st;
        }
        return false;
    }

    for (size_t i = 0u; i < count; i++) {
        float a = actual[i];
        float e = expected[i];
        if (f32_is_nan(a) || f32_is_nan(e)) {
            if (st.mismatch_count == 0u) {
                st.first_mismatch_idx = i;
                st.expected_at_first = e;
                st.actual_at_first = a;
            }
            st.max_ulp_diff = UINT32_MAX;
            st.mismatch_count++;
            continue;
        }

        uint32_t oa = f32_to_ordered_int(a);
        uint32_t oe = f32_to_ordered_int(e);
        uint32_t ulp = (oa > oe) ? (oa - oe) : (oe - oa);
        double abs_diff = fabs((double)a - (double)e);
        if (abs_diff > st.max_abs_diff) {
            st.max_abs_diff = abs_diff;
        }
        if (ulp > st.max_ulp_diff) {
            st.max_ulp_diff = ulp;
        }
        if (ulp > max_allowed_ulp) {
            if (st.mismatch_count == 0u) {
                st.first_mismatch_idx = i;
                st.expected_at_first = e;
                st.actual_at_first = a;
            }
            st.mismatch_count++;
        }
    }

    if (out) {
        *out = st;
    }
    return st.mismatch_count == 0u;
}

bool m2a_diff_rgba8(const uint8_t *actual, const uint8_t *expected,
                    uint32_t width, uint32_t height, uint32_t stride_bytes,
                    struct m2a_image_diff_stats *out) {
    struct m2a_image_diff_stats st;
    memset(&st, 0, sizeof(st));
    st.width = width;
    st.height = height;

    if (!actual || !expected || width == 0u || height == 0u) {
        if (out) {
            *out = st;
        }
        return false;
    }

    uint32_t min_stride = width * 4u;
    uint32_t stride = (stride_bytes >= min_stride) ? stride_bytes : min_stride;

    double sum_abs = 0.0;
    double sum_sq = 0.0;
    double sum_x = 0.0;
    double sum_y = 0.0;
    double sum_x2 = 0.0;
    double sum_y2 = 0.0;
    double sum_xy = 0.0;
    size_t n_samples = (size_t)width * (size_t)height * 4u;

    for (uint32_t y = 0u; y < height; y++) {
        const uint8_t *row_a = actual + ((size_t)y * stride);
        const uint8_t *row_e = expected + ((size_t)y * stride);
        for (uint32_t x = 0u; x < min_stride; x++) {
            uint8_t va = row_a[x];
            uint8_t ve = row_e[x];
            uint8_t d = (va > ve) ? (uint8_t)(va - ve) : (uint8_t)(ve - va);
            if (d > st.max_abs_u8) {
                st.max_abs_u8 = d;
            }
            sum_abs += (double)d;
            sum_sq += (double)d * (double)d;

            double fa = (double)va;
            double fe = (double)ve;
            sum_x += fa;
            sum_y += fe;
            sum_x2 += fa * fa;
            sum_y2 += fe * fe;
            sum_xy += fa * fe;
        }
    }

    double dn = (double)n_samples;
    st.mean_abs_err = sum_abs / dn;
    double mse = sum_sq / dn;
    st.rmse = sqrt(mse);
    if (mse <= 0.0) {
        st.psnr_db = 99.0;
    } else {
        st.psnr_db = 10.0 * log10((255.0 * 255.0) / mse);
    }

    double mu_x = sum_x / dn;
    double mu_y = sum_y / dn;
    double var_x = (sum_x2 / dn) - (mu_x * mu_x);
    double var_y = (sum_y2 / dn) - (mu_y * mu_y);
    double cov_xy = (sum_xy / dn) - (mu_x * mu_y);
    if (var_x < 0.0) {
        var_x = 0.0;
    }
    if (var_y < 0.0) {
        var_y = 0.0;
    }
    const double c1 = (0.01 * 255.0) * (0.01 * 255.0);
    const double c2 = (0.03 * 255.0) * (0.03 * 255.0);
    double num = (2.0 * mu_x * mu_y + c1) * (2.0 * cov_xy + c2);
    double den = (mu_x * mu_x + mu_y * mu_y + c1) * (var_x + var_y + c2);
    st.ssim = (den > 0.0) ? (num / den) : 1.0;

    if (out) {
        *out = st;
    }
    return true;
}
