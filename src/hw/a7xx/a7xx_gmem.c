#include "hw/a7xx/a7xx_gmem.h"

#include <string.h>

static uint32_t gmem_align_up(uint32_t val, uint32_t align) {
    return ((val + align - 1u) / align) * align;
}

static uint32_t gmem_align_down(uint32_t val, uint32_t align) {
    return (val / align) * align;
}

static uint32_t gmem_div_ceil(uint32_t num, uint32_t den) {
    return (num + den - 1u) / den;
}

static uint32_t gmem_abs_diff(uint32_t a, uint32_t b) {
    return a >= b ? (a - b) : (b - a);
}

static uint32_t gmem_ctz(uint32_t v) {
    uint32_t c = 0u;
    if (v == 0u) {
        return 32u;
    }
    while ((v & 1u) == 0u) {
        v >>= 1u;
        c++;
    }
    return c;
}

static void gmem_compute_vsc_pipes(struct a7xx_gmem_config *cfg) {
    cfg->pipe_w = 1u;
    cfg->pipe_h = 1u;
    cfg->npipes_x = cfg->nbins_x;
    cfg->npipes_y = cfg->nbins_y;

    while (cfg->npipes_x * cfg->npipes_y > M2A_A750_NUM_VSC_PIPES) {
        if (cfg->pipe_w < cfg->pipe_h) {
            cfg->pipe_w += 1u;
            cfg->npipes_x = gmem_div_ceil(cfg->nbins_x, cfg->pipe_w);
        } else {
            cfg->pipe_h += 1u;
            cfg->npipes_y = gmem_div_ceil(cfg->nbins_y, cfg->pipe_h);
        }
    }

    uint32_t used = cfg->npipes_x * cfg->npipes_y;
    cfg->used_pipes = used;

    uint32_t last_w = (cfg->nbins_x - 1u) % cfg->pipe_w + 1u;
    uint32_t last_h = (cfg->nbins_y - 1u) % cfg->pipe_h + 1u;

    for (uint32_t py = 0u; py < cfg->npipes_y; py++) {
        for (uint32_t px = 0u; px < cfg->npipes_x; px++) {
            uint32_t bx = cfg->pipe_w * px;
            uint32_t by = cfg->pipe_h * py;
            uint32_t bw = (px == cfg->npipes_x - 1u) ? last_w : cfg->pipe_w;
            uint32_t bh = (py == cfg->npipes_y - 1u) ? last_h : cfg->pipe_h;
            uint32_t n = cfg->npipes_x * py + px;

            cfg->pipe_config[n] = (bx & 0x3ffu) |
                                  ((by & 0x3ffu) << 10) |
                                  ((bw & 0x3fu) << 20) |
                                  ((bh & 0x3fu) << 26);
            cfg->pipe_sizes[n] = ((bw * bh) & 0x3fu) << 16;
        }
    }
    if (used < M2A_A750_NUM_VSC_PIPES) {
        memset(&cfg->pipe_config[used], 0,
               (size_t)(M2A_A750_NUM_VSC_PIPES - used) * sizeof(uint32_t));
        memset(&cfg->pipe_sizes[used], 0,
               (size_t)(M2A_A750_NUM_VSC_PIPES - used) * sizeof(uint32_t));
    }

    /* Hardware limits VSC pipe coverage to <= 32 tiles per pipe. */
    cfg->hw_binning_possible = (cfg->pipe_w * cfg->pipe_h) <= 32u;
    cfg->hw_binning = cfg->hw_binning_possible && (cfg->nbins > 2u);
}

m2a_status_t a7xx_gmem_partition(const struct m2a_chip_info *chip,
                                 uint32_t fb_width,
                                 uint32_t fb_height,
                                 uint32_t layers,
                                 uint32_t attach_count,
                                 const struct a7xx_gmem_attach_req *reqs,
                                 bool force_multi_bin,
                                 struct a7xx_gmem_config *out_cfg) {
    if (!out_cfg || fb_width == 0u || fb_height == 0u ||
        attach_count > M2A_A750_MAX_GMEM_ATTACH ||
        (attach_count > 0u && !reqs)) {
        return M2A_ERR_INVALID_ARG;
    }

    memset(out_cfg, 0, sizeof(*out_cfg));
    uint32_t eff_layers = layers > 0u ? layers : 1u;

    uint32_t max_gmem = (chip && chip->gen == M2A_GEN_8XX)
                            ? (18u * 1024u * 1024u)
                            : M2A_A750_GMEM_TOTAL_BYTES;
    uint32_t total_gmem = (chip && chip->gmem_bytes > 0u)
                              ? chip->gmem_bytes
                              : max_gmem;
    if (total_gmem > max_gmem) {
        total_gmem = max_gmem;
    }
    uint32_t num_ccu = M2A_A750_NUM_CCU;
    uint32_t vpc_per_ccu = M2A_A750_VPC_ATTR_SIZE_PER_CCU;
    uint32_t vpc_total = vpc_per_ccu * num_ccu;
    uint32_t color_cache = (num_ccu * 65536u) / 8u; /* CCU_CACHE_SIZE_EIGHTH */

    uint32_t vpc_base = total_gmem;
    uint32_t ccu_offset = total_gmem;
    if (total_gmem > vpc_total + color_cache + 24576u) {
        vpc_base = total_gmem - vpc_total;
        ccu_offset = vpc_base - color_cache;
    } else {
        /* Fallback for compact synthetic test budgets */
        vpc_per_ccu = 0u;
        ccu_offset = (total_gmem / 4096u) * 4096u;
    }

    out_cfg->fb_width = fb_width;
    out_cfg->fb_height = fb_height;
    out_cfg->layers = eff_layers;
    out_cfg->attach_count = attach_count;
    out_cfg->total_gmem_bytes = total_gmem;
    out_cfg->usable_gmem_bytes = ccu_offset;
    out_cfg->ccu_color_offset = ccu_offset;
    out_cfg->vpc_attr_base = vpc_base;
    out_cfg->vpc_attr_size_per_ccu = vpc_per_ccu;

    uint32_t tile_align_w = M2A_A750_TILE_ALIGN_W;
    uint32_t tile_align_h = M2A_A750_TILE_ALIGN_H;
    uint32_t block_align_shift = 3u;

    uint32_t cpp_total = 0u;
    uint32_t min_cpp = UINT32_MAX;
    for (uint32_t i = 0u; i < attach_count; i++) {
        uint32_t cpp = reqs[i].cpp;
        if (cpp == 0u) {
            return M2A_ERR_INVALID_ARG;
        }
        bool cpp1 = (cpp == 1u);
        cpp_total += cpp;
        if (cpp < min_cpp) {
            min_cpp = cpp;
        }
        if (reqs[i].has_separate_stencil) {
            uint32_t scpp = reqs[i].samples > 0u ? reqs[i].samples : 1u;
            cpp_total += scpp;
            if (scpp < min_cpp) {
                min_cpp = scpp;
            }
            cpp1 = cpp1 || (scpp == 1u);
        }
        /* TPL1 texture pitch requires 64B alignment when tile serves as input/FB-fetch. */
        if (cpp1 && (tile_align_w % 64u) != 0u) {
            tile_align_w *= 2u;
            if (block_align_shift > 0u) {
                block_align_shift -= 1u;
            }
        }
    }

    if (eff_layers > 1u && min_cpp != UINT32_MAX) {
        uint32_t min_stride = tile_align_h * tile_align_w * min_cpp;
        uint32_t mod = min_stride & 4095u;
        if (mod != 0u) {
            tile_align_h <<= (12u - gmem_ctz(min_stride));
        }
    }

    out_cfg->tile_align_w = tile_align_w;
    out_cfg->tile_align_h = tile_align_h;
    out_cfg->min_cpp = (min_cpp == UINT32_MAX) ? 0u : min_cpp;
    out_cfg->cpp_total = cpp_total;

    uint32_t gmem_pixels = 0u;
    if (cpp_total == 0u) {
        gmem_pixels = 1024u * 1024u;
    } else {
        uint32_t gmem_align = (1u << block_align_shift) * tile_align_w * tile_align_h;
        uint32_t gmem_blocks = out_cfg->usable_gmem_bytes / gmem_align;
        uint32_t offset = 0u;
        uint32_t pixels = UINT32_MAX;
        uint32_t rem_cpp = cpp_total;

        for (uint32_t i = 0u; i < attach_count; i++) {
            uint32_t cpp = reqs[i].cpp;
            uint32_t align_blk = cpp >> block_align_shift;
            if (align_blk == 0u) {
                align_blk = 1u;
            }
            uint32_t nblocks = (gmem_blocks * cpp) / rem_cpp;
            nblocks &= ~(align_blk - 1u);
            if (nblocks < align_blk) {
                nblocks = align_blk;
            }
            if (nblocks > gmem_blocks) {
                return M2A_ERR_NO_MEM;
            }

            out_cfg->attach_gmem_offsets[i] = offset;
            gmem_blocks -= nblocks;
            rem_cpp -= cpp;
            offset += nblocks * gmem_align;
            uint32_t cap_px = (nblocks * gmem_align) / cpp;
            if (cap_px < pixels) {
                pixels = cap_px;
            }

            if (reqs[i].has_separate_stencil) {
                uint32_t scpp = reqs[i].samples > 0u ? reqs[i].samples : 1u;
                uint32_t sblocks = (gmem_blocks * scpp) / rem_cpp;
                if (sblocks == 0u) {
                    sblocks = 1u;
                }
                if (sblocks > gmem_blocks) {
                    return M2A_ERR_NO_MEM;
                }
                out_cfg->attach_stencil_offsets[i] = offset;
                gmem_blocks -= sblocks;
                rem_cpp -= scpp;
                offset += sblocks * gmem_align;
                uint32_t scap = (sblocks * gmem_align) / scpp;
                if (scap < pixels) {
                    pixels = scap;
                }
            }
        }
        out_cfg->gmem_used_bytes = offset;
        gmem_pixels = pixels;
    }

    if (gmem_pixels == 0u) {
        return M2A_ERR_NO_MEM;
    }

    /* Enumerative 20-line bin partitioner minimizing bin count, then aspect ratio. */
    uint32_t max_w = gmem_align_up(fb_width, tile_align_w);
    if (max_w > M2A_A750_TILE_MAX_W) {
        max_w = M2A_A750_TILE_MAX_W;
    }
    uint32_t max_h = gmem_align_up(fb_height, tile_align_h);
    if (max_h > M2A_A750_TILE_MAX_H) {
        max_h = M2A_A750_TILE_MAX_H;
    }

    uint32_t best_bins = UINT32_MAX;
    uint32_t best_w = 0u;
    uint32_t best_h = 0u;
    uint32_t best_nx = 1u;
    uint32_t best_ny = 1u;

    for (uint32_t w = tile_align_w; w <= max_w; w += tile_align_w) {
        uint32_t h = gmem_pixels / (w * eff_layers);
        if (h > max_h) {
            h = max_h;
        }
        h = gmem_align_down(h, tile_align_h);
        if (h == 0u) {
            continue;
        }
        uint32_t nx = gmem_div_ceil(fb_width, w);
        uint32_t ny = gmem_div_ceil(fb_height, h);
        h = gmem_align_up(gmem_div_ceil(fb_height, ny), tile_align_h);
        uint32_t nbins = nx * ny;
        if (nbins < best_bins ||
            (nbins == best_bins && gmem_abs_diff(w, h) < gmem_abs_diff(best_w, best_h))) {
            best_bins = nbins;
            best_w = w;
            best_h = h;
            best_nx = nx;
            best_ny = ny;
        }
    }

    if (best_bins == UINT32_MAX) {
        return M2A_ERR_NO_MEM;
    }

    if (force_multi_bin && best_bins <= 2u) {
        if (best_nx == 1u && best_w > tile_align_w) {
            best_w = gmem_align_up(gmem_div_ceil(best_w, 2u), tile_align_w);
            best_nx = gmem_div_ceil(fb_width, best_w);
        }
        if (best_ny == 1u && best_h > tile_align_h) {
            best_h = gmem_align_up(gmem_div_ceil(best_h, 2u), tile_align_h);
            best_ny = gmem_div_ceil(fb_height, best_h);
        }
        best_bins = best_nx * best_ny;
    }

    out_cfg->possible = true;
    out_cfg->bin_w = best_w;
    out_cfg->bin_h = best_h;
    out_cfg->nbins_x = best_nx;
    out_cfg->nbins_y = best_ny;
    out_cfg->nbins = best_bins;

    uint32_t tile_px = best_w * best_h * eff_layers;
    for (uint32_t i = 0u; i < attach_count; i++) {
        out_cfg->attach_gmem_sizes[i] = tile_px * reqs[i].cpp;
    }

    gmem_compute_vsc_pipes(out_cfg);
    return M2A_OK;
}
