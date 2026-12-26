/*
 * Copyright (C) 2026 BackDroid Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * BackDroid bare-metal multi-threaded ARM NEON HWComposer 1.2 backend for /dev/graphics/fb0:
 *  - Advertises HWC_DEVICE_API_VERSION_1_2 with full per-layer planeAlpha support so
 *    KitKat SurfaceFlinger keeps fading layers out of HWC_SKIP_LAYER / SwiftShader GLES.
 *  - Handles 2D fixed-point 16.16 scaling and FLIP_H/FLIP_V/ROT_90/180/270 transforms.
 *  - Uses ARM NEON SIMD blenders with exact alpha==0 skip and alpha==255 fast-store paths.
 *  - Composites L2-resident 32-row horizontal bands across persistent worker threads,
 *    streaming each hot band straight to fb0 to minimize L2 eviction and bandwidth.
 *  - Drives a lightweight CLOCK_MONOTONIC VSYNC thread at 60 Hz when enabled.
 */

#include <arm_neon.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <cutils/log.h>
#include <hardware/gralloc.h>
#include <hardware/hardware.h>
#include <hardware/hwcomposer.h>

#include "gralloc_priv.h"

#define BACKDROID_VSYNC_PERIOD_NS 16666666LL
#define MAX_OVERLAY_LAYERS        32
#define MAX_WORKER_THREADS        4
#define BAND_ROWS                 32
#define SCALE_CHUNK_PX            256
#define MAX_CLIP_RECTS            16

enum CompositeMode {
    MODE_OPAQUE = 0,
    MODE_UNIFORM_ALPHA = 1,
    MODE_PREMULT = 2,
    MODE_PREMULT_PA = 3,
    MODE_COVERAGE = 4,
    MODE_DIM = 5,
};

enum JobKind {
    JOB_COMPOSITE = 0,
    JOB_MEMCPY_FB = 1,
};

struct PreparedLayer {
    const private_handle_t* hnd;
    const uint8_t* src_base;
    int src_bpp;
    int src_stride_b;
    int format;
    uint32_t transform;
    uint8_t plane_alpha;
    bool swap_rb;
    bool is_unscaled_identity;
    CompositeMode mode;
    hwc_rect_t sc;
    hwc_rect_t df;
    int sw;
    int sh;
    int dw;
    int dh;
    size_t num_rects;
    const hwc_rect_t* rects;
    hwc_rect_t fallback_rect;
    int64_t step_x;
    int64_t step_y;
    int64_t step_u_from_dy;
    int64_t step_v_from_dx;
};

struct backdroid_hwc_context_t;

struct WorkerArg {
    backdroid_hwc_context_t* ctx;
    int thread_idx;
};

struct backdroid_hwc_context_t {
    hwc_composer_device_1_t device;

    gralloc_module_t const* gralloc_mod;
    private_module_t* pm;
    framebuffer_device_t* fb_dev;

    uint8_t* shadow;
    size_t shadow_bytes;
    uint32_t fb_w;
    uint32_t fb_h;
    uint32_t fb_line_length;
    uint32_t fb_bpp;
    uint32_t num_buffers;
    uint32_t fb_slot;
    size_t single_fb_bytes;
    bool fb_is_bgra;
    bool blanked;

    const hwc_procs_t* procs;

    pthread_t vsync_thread;
    pthread_mutex_t vsync_lock;
    pthread_cond_t vsync_cond;
    bool vsync_enabled;
    bool vsync_quit;
    bool vsync_started;

    /* Persistent worker pool for horizontal band compositing & parallel fb copy */
    int num_threads;
    int num_workers;
    pthread_t worker_threads[MAX_WORKER_THREADS - 1];
    WorkerArg worker_args[MAX_WORKER_THREADS - 1];
    bool worker_started[MAX_WORKER_THREADS - 1];
    pthread_mutex_t job_lock;
    pthread_cond_t work_cond;
    pthread_cond_t done_cond;
    uint64_t job_gen;
    int pending_workers;
    bool workers_quit;

    /* Active job payload (immutable while workers execute) */
    JobKind job_kind;
    PreparedLayer job_layers[MAX_OVERLAY_LAYERS];
    size_t job_layer_count;
    uint8_t* job_fb_dst;
    const uint8_t* job_fb_src;

    /* Telemetry */
    uint64_t overlay_frames;
    uint64_t alpha_frames;
    uint64_t scaled_frames;
    uint64_t dim_frames;
    uint64_t gles_frames;
    uint64_t total_comp_us;
    uint64_t total_pan_us;
    uint64_t max_comp_us;
    uint64_t max_pan_us;
    bool logged_dim_once;
};

static inline uint64_t now_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
           static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
}

static inline int clamp_i(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline bool is_supported_format(int fmt) {
    switch (fmt) {
        case HAL_PIXEL_FORMAT_RGBA_8888:
        case HAL_PIXEL_FORMAT_RGBX_8888:
        case HAL_PIXEL_FORMAT_BGRA_8888:
        case HAL_PIXEL_FORMAT_RGB_565:
            return true;
        default:
            return false;
    }
}

static inline bool format_has_alpha(int fmt) {
    return fmt == HAL_PIXEL_FORMAT_RGBA_8888 || fmt == HAL_PIXEL_FORMAT_BGRA_8888;
}

static inline bool is_layer_rb_swap(int src_fmt, bool fb_is_bgra) {
    bool src_is_bgra = (src_fmt == HAL_PIXEL_FORMAT_BGRA_8888);
    return src_is_bgra != fb_is_bgra;
}

static inline CompositeMode classify_mode(int32_t blending, int fmt, uint8_t plane_alpha) {
    const bool has_alpha = format_has_alpha(fmt);
    if (blending == HWC_BLENDING_NONE || !has_alpha) {
        return (plane_alpha == 255) ? MODE_OPAQUE : MODE_UNIFORM_ALPHA;
    }
    if (blending == HWC_BLENDING_PREMULT) {
        return (plane_alpha == 255) ? MODE_PREMULT : MODE_PREMULT_PA;
    }
    return MODE_COVERAGE;
}

static inline uint8x8_t mul_div255_u8(uint8x8_t a, uint8x8_t b) {
    uint16x8_t t = vmull_u8(a, b);
    t = vaddq_u16(t, vdupq_n_u16(128));
    t = vaddq_u16(t, vshrq_n_u16(t, 8));
    return vshrn_n_u16(t, 8);
}

static inline uint8_t mul_div255_scalar(uint8_t a, uint8_t b) {
    uint32_t t = static_cast<uint32_t>(a) * static_cast<uint32_t>(b) + 128u;
    return static_cast<uint8_t>((t + (t >> 8)) >> 8);
}

static inline uint32_t rgb565_to_u32(uint16_t px, bool fb_is_bgra) {
    uint32_t r5 = (px >> 11) & 0x1Fu;
    uint32_t g6 = (px >> 5) & 0x3Fu;
    uint32_t b5 = px & 0x1Fu;
    uint32_t r = (r5 << 3) | (r5 >> 2);
    uint32_t g = (g6 << 2) | (g6 >> 4);
    uint32_t b = (b5 << 3) | (b5 >> 2);
    if (fb_is_bgra) {
        return b | (g << 8) | (r << 16) | 0xFF000000u;
    }
    return r | (g << 8) | (b << 16) | 0xFF000000u;
}

static void convert_row_rgb565_to_32(uint8_t* dst, const uint16_t* src, int pixels, bool fb_is_bgra) {
    uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
    for (int x = 0; x < pixels; x++) {
        dst32[x] = rgb565_to_u32(src[x], fb_is_bgra);
    }
}

static void copy_row_opaque_rb_swap(uint8_t* dst, const uint8_t* src, int pixels) {
    int x = 0;
    for (; x + 8 <= pixels; x += 8) {
        uint8x8x4_t p = vld4_u8(src + x * 4);
        uint8x8_t tmp = p.val[0];
        p.val[0] = p.val[2];
        p.val[2] = tmp;
        vst4_u8(dst + x * 4, p);
    }
    for (; x < pixels; x++) {
        dst[x * 4 + 0] = src[x * 4 + 2];
        dst[x * 4 + 1] = src[x * 4 + 1];
        dst[x * 4 + 2] = src[x * 4 + 0];
        dst[x * 4 + 3] = src[x * 4 + 3];
    }
}

static void blend_row_uniform_alpha_neon(uint8_t* dst,
                                         const uint8_t* src,
                                         int pixels,
                                         bool swap_rb,
                                         uint8_t plane_alpha) {
    const uint8x8_t vpa = vdup_n_u8(plane_alpha);
    const uint8x8_t vinv = vdup_n_u8(static_cast<uint8_t>(255u - plane_alpha));
    const uint8_t inv_pa = static_cast<uint8_t>(255u - plane_alpha);

    int x = 0;
    for (; x + 8 <= pixels; x += 8) {
        uint8x8x4_t s = vld4_u8(src + x * 4);
        uint8x8x4_t d = vld4_u8(dst + x * 4);
        if (swap_rb) {
            uint8x8_t tmp = s.val[0];
            s.val[0] = s.val[2];
            s.val[2] = tmp;
        }
        d.val[0] = vqadd_u8(mul_div255_u8(s.val[0], vpa), mul_div255_u8(d.val[0], vinv));
        d.val[1] = vqadd_u8(mul_div255_u8(s.val[1], vpa), mul_div255_u8(d.val[1], vinv));
        d.val[2] = vqadd_u8(mul_div255_u8(s.val[2], vpa), mul_div255_u8(d.val[2], vinv));
        d.val[3] = vqadd_u8(vpa, mul_div255_u8(d.val[3], vinv));
        vst4_u8(dst + x * 4, d);
    }
    for (; x < pixels; x++) {
        const uint8_t sr = swap_rb ? src[x * 4 + 2] : src[x * 4 + 0];
        const uint8_t sg = src[x * 4 + 1];
        const uint8_t sb = swap_rb ? src[x * 4 + 0] : src[x * 4 + 2];

        uint32_t r = mul_div255_scalar(sr, plane_alpha) + mul_div255_scalar(dst[x * 4 + 0], inv_pa);
        uint32_t g = mul_div255_scalar(sg, plane_alpha) + mul_div255_scalar(dst[x * 4 + 1], inv_pa);
        uint32_t b = mul_div255_scalar(sb, plane_alpha) + mul_div255_scalar(dst[x * 4 + 2], inv_pa);
        uint32_t a = plane_alpha + mul_div255_scalar(dst[x * 4 + 3], inv_pa);

        dst[x * 4 + 0] = r > 255u ? 255u : static_cast<uint8_t>(r);
        dst[x * 4 + 1] = g > 255u ? 255u : static_cast<uint8_t>(g);
        dst[x * 4 + 2] = b > 255u ? 255u : static_cast<uint8_t>(b);
        dst[x * 4 + 3] = a > 255u ? 255u : static_cast<uint8_t>(a);
    }
}

static void blend_row_premult_neon(uint8_t* dst, const uint8_t* src, int pixels, bool swap_rb) {
    int x = 0;
    for (; x + 8 <= pixels; x += 8) {
        uint8x8x4_t s = vld4_u8(src + x * 4);
        /* Fast-skip fully transparent 8-pixel blocks without touching dst. */
        uint8x8_t any = vorr_u8(vorr_u8(s.val[0], s.val[1]), vorr_u8(s.val[2], s.val[3]));
        if (vget_lane_u64(vreinterpret_u64_u8(any), 0) == 0ULL) {
            continue;
        }
        if (swap_rb) {
            uint8x8_t tmp = s.val[0];
            s.val[0] = s.val[2];
            s.val[2] = tmp;
        }
        /* Fast-store fully opaque 8-pixel blocks without reading dst. */
        if (vget_lane_u64(vreinterpret_u64_u8(s.val[3]), 0) == ~0ULL) {
            vst4_u8(dst + x * 4, s);
            continue;
        }
        uint8x8x4_t d = vld4_u8(dst + x * 4);
        uint8x8_t invA = vmvn_u8(s.val[3]);
        d.val[0] = vqadd_u8(s.val[0], mul_div255_u8(d.val[0], invA));
        d.val[1] = vqadd_u8(s.val[1], mul_div255_u8(d.val[1], invA));
        d.val[2] = vqadd_u8(s.val[2], mul_div255_u8(d.val[2], invA));
        d.val[3] = vqadd_u8(s.val[3], mul_div255_u8(d.val[3], invA));
        vst4_u8(dst + x * 4, d);
    }
    for (; x < pixels; x++) {
        const uint8_t sr = swap_rb ? src[x * 4 + 2] : src[x * 4 + 0];
        const uint8_t sg = src[x * 4 + 1];
        const uint8_t sb = swap_rb ? src[x * 4 + 0] : src[x * 4 + 2];
        const uint8_t sa = src[x * 4 + 3];
        if ((sr | sg | sb | sa) == 0u) continue;
        if (sa == 255u) {
            dst[x * 4 + 0] = sr;
            dst[x * 4 + 1] = sg;
            dst[x * 4 + 2] = sb;
            dst[x * 4 + 3] = 255u;
            continue;
        }
        const uint8_t invA = static_cast<uint8_t>(255u - sa);

        uint32_t r = sr + mul_div255_scalar(dst[x * 4 + 0], invA);
        uint32_t g = sg + mul_div255_scalar(dst[x * 4 + 1], invA);
        uint32_t b = sb + mul_div255_scalar(dst[x * 4 + 2], invA);
        uint32_t a = sa + mul_div255_scalar(dst[x * 4 + 3], invA);

        dst[x * 4 + 0] = r > 255u ? 255u : static_cast<uint8_t>(r);
        dst[x * 4 + 1] = g > 255u ? 255u : static_cast<uint8_t>(g);
        dst[x * 4 + 2] = b > 255u ? 255u : static_cast<uint8_t>(b);
        dst[x * 4 + 3] = a > 255u ? 255u : static_cast<uint8_t>(a);
    }
}

static void blend_row_premult_pa_neon(uint8_t* dst,
                                      const uint8_t* src,
                                      int pixels,
                                      bool swap_rb,
                                      uint8_t plane_alpha) {
    const uint8x8_t vpa = vdup_n_u8(plane_alpha);
    int x = 0;
    for (; x + 8 <= pixels; x += 8) {
        uint8x8x4_t s = vld4_u8(src + x * 4);
        uint8x8_t any = vorr_u8(vorr_u8(s.val[0], s.val[1]), vorr_u8(s.val[2], s.val[3]));
        if (vget_lane_u64(vreinterpret_u64_u8(any), 0) == 0ULL) {
            continue;
        }
        if (swap_rb) {
            uint8x8_t tmp = s.val[0];
            s.val[0] = s.val[2];
            s.val[2] = tmp;
        }
        s.val[0] = mul_div255_u8(s.val[0], vpa);
        s.val[1] = mul_div255_u8(s.val[1], vpa);
        s.val[2] = mul_div255_u8(s.val[2], vpa);
        s.val[3] = mul_div255_u8(s.val[3], vpa);

        uint8x8x4_t d = vld4_u8(dst + x * 4);
        uint8x8_t invA = vmvn_u8(s.val[3]);
        d.val[0] = vqadd_u8(s.val[0], mul_div255_u8(d.val[0], invA));
        d.val[1] = vqadd_u8(s.val[1], mul_div255_u8(d.val[1], invA));
        d.val[2] = vqadd_u8(s.val[2], mul_div255_u8(d.val[2], invA));
        d.val[3] = vqadd_u8(s.val[3], mul_div255_u8(d.val[3], invA));
        vst4_u8(dst + x * 4, d);
    }
    for (; x < pixels; x++) {
        uint8_t sr = swap_rb ? src[x * 4 + 2] : src[x * 4 + 0];
        uint8_t sg = src[x * 4 + 1];
        uint8_t sb = swap_rb ? src[x * 4 + 0] : src[x * 4 + 2];
        uint8_t sa = src[x * 4 + 3];
        if ((sr | sg | sb | sa) == 0u) continue;

        sr = mul_div255_scalar(sr, plane_alpha);
        sg = mul_div255_scalar(sg, plane_alpha);
        sb = mul_div255_scalar(sb, plane_alpha);
        sa = mul_div255_scalar(sa, plane_alpha);
        const uint8_t invA = static_cast<uint8_t>(255u - sa);

        uint32_t r = sr + mul_div255_scalar(dst[x * 4 + 0], invA);
        uint32_t g = sg + mul_div255_scalar(dst[x * 4 + 1], invA);
        uint32_t b = sb + mul_div255_scalar(dst[x * 4 + 2], invA);
        uint32_t a = sa + mul_div255_scalar(dst[x * 4 + 3], invA);

        dst[x * 4 + 0] = r > 255u ? 255u : static_cast<uint8_t>(r);
        dst[x * 4 + 1] = g > 255u ? 255u : static_cast<uint8_t>(g);
        dst[x * 4 + 2] = b > 255u ? 255u : static_cast<uint8_t>(b);
        dst[x * 4 + 3] = a > 255u ? 255u : static_cast<uint8_t>(a);
    }
}

static void blend_row_coverage_neon(uint8_t* dst,
                                    const uint8_t* src,
                                    int pixels,
                                    bool swap_rb,
                                    uint8_t plane_alpha) {
    const uint8x8_t vpa = vdup_n_u8(plane_alpha);
    int x = 0;
    for (; x + 8 <= pixels; x += 8) {
        uint8x8x4_t s = vld4_u8(src + x * 4);
        if (vget_lane_u64(vreinterpret_u64_u8(s.val[3]), 0) == 0ULL) {
            continue;
        }
        if (swap_rb) {
            uint8x8_t tmp = s.val[0];
            s.val[0] = s.val[2];
            s.val[2] = tmp;
        }
        uint8x8_t effA = (plane_alpha == 255) ? s.val[3] : mul_div255_u8(s.val[3], vpa);
        if (vget_lane_u64(vreinterpret_u64_u8(effA), 0) == 0ULL) {
            continue;
        }
        if (vget_lane_u64(vreinterpret_u64_u8(effA), 0) == ~0ULL) {
            s.val[3] = effA;
            vst4_u8(dst + x * 4, s);
            continue;
        }
        uint8x8x4_t d = vld4_u8(dst + x * 4);
        uint8x8_t invA = vmvn_u8(effA);
        d.val[0] = vqadd_u8(mul_div255_u8(s.val[0], effA), mul_div255_u8(d.val[0], invA));
        d.val[1] = vqadd_u8(mul_div255_u8(s.val[1], effA), mul_div255_u8(d.val[1], invA));
        d.val[2] = vqadd_u8(mul_div255_u8(s.val[2], effA), mul_div255_u8(d.val[2], invA));
        d.val[3] = vqadd_u8(effA, mul_div255_u8(d.val[3], invA));
        vst4_u8(dst + x * 4, d);
    }
    for (; x < pixels; x++) {
        uint8_t sa = src[x * 4 + 3];
        if (sa == 0u) continue;
        uint8_t effA = (plane_alpha == 255) ? sa : mul_div255_scalar(sa, plane_alpha);
        if (effA == 0u) continue;
        const uint8_t sr = swap_rb ? src[x * 4 + 2] : src[x * 4 + 0];
        const uint8_t sg = src[x * 4 + 1];
        const uint8_t sb = swap_rb ? src[x * 4 + 0] : src[x * 4 + 2];
        if (effA == 255u) {
            dst[x * 4 + 0] = sr;
            dst[x * 4 + 1] = sg;
            dst[x * 4 + 2] = sb;
            dst[x * 4 + 3] = 255u;
            continue;
        }
        const uint8_t invA = static_cast<uint8_t>(255u - effA);
        dst[x * 4 + 0] = static_cast<uint8_t>(mul_div255_scalar(sr, effA) + mul_div255_scalar(dst[x * 4 + 0], invA));
        dst[x * 4 + 1] = static_cast<uint8_t>(mul_div255_scalar(sg, effA) + mul_div255_scalar(dst[x * 4 + 1], invA));
        dst[x * 4 + 2] = static_cast<uint8_t>(mul_div255_scalar(sb, effA) + mul_div255_scalar(dst[x * 4 + 2], invA));
        uint32_t a = effA + mul_div255_scalar(dst[x * 4 + 3], invA);
        dst[x * 4 + 3] = a > 255u ? 255u : static_cast<uint8_t>(a);
    }
}

static void dim_row_neon(uint8_t* dst, int pixels, uint8_t alpha) {
    if (alpha == 0 || pixels <= 0) return;
    if (alpha == 255) {
        uint32_t* dst32 = reinterpret_cast<uint32_t*>(dst);
        for (int x = 0; x < pixels; x++) {
            dst32[x] = 0xFF000000u;
        }
        return;
    }
    const uint8_t inv = static_cast<uint8_t>(255u - alpha);
    const uint8x8_t vinv = vdup_n_u8(inv);
    const uint8x8_t vfull = vdup_n_u8(255u);
    int x = 0;
    for (; x + 8 <= pixels; x += 8) {
        uint8x8x4_t d = vld4_u8(dst + x * 4);
        d.val[0] = mul_div255_u8(d.val[0], vinv);
        d.val[1] = mul_div255_u8(d.val[1], vinv);
        d.val[2] = mul_div255_u8(d.val[2], vinv);
        d.val[3] = vfull;
        vst4_u8(dst + x * 4, d);
    }
    for (; x < pixels; x++) {
        dst[x * 4 + 0] = mul_div255_scalar(dst[x * 4 + 0], inv);
        dst[x * 4 + 1] = mul_div255_scalar(dst[x * 4 + 1], inv);
        dst[x * 4 + 2] = mul_div255_scalar(dst[x * 4 + 2], inv);
        dst[x * 4 + 3] = 255u;
    }
}

static inline bool is_dim_layer(const hwc_layer_1_t* layer) {
    if (layer->compositionType == HWC_BACKGROUND) return false;
    if (layer->handle != nullptr) return false;
    if (layer->blending != HWC_BLENDING_PREMULT &&
        layer->blending != HWC_BLENDING_COVERAGE &&
        layer->blending != HWC_BLENDING_NONE) {
        return false;
    }
    int dw = layer->displayFrame.right - layer->displayFrame.left;
    int dh = layer->displayFrame.bottom - layer->displayFrame.top;
    if (dw <= 0 || dh <= 0) return false;
    return true;
}

static inline void emit_row_32bpp(uint8_t* dst,
                                  const uint8_t* src,
                                  int pixels,
                                  CompositeMode mode,
                                  bool swap_rb,
                                  uint8_t plane_alpha) {
    switch (mode) {
        case MODE_OPAQUE:
            if (swap_rb) {
                copy_row_opaque_rb_swap(dst, src, pixels);
            } else {
                memcpy(dst, src, static_cast<size_t>(pixels) * 4);
            }
            break;
        case MODE_UNIFORM_ALPHA:
            blend_row_uniform_alpha_neon(dst, src, pixels, swap_rb, plane_alpha);
            break;
        case MODE_PREMULT:
            blend_row_premult_neon(dst, src, pixels, swap_rb);
            break;
        case MODE_PREMULT_PA:
            blend_row_premult_pa_neon(dst, src, pixels, swap_rb, plane_alpha);
            break;
        case MODE_COVERAGE:
            blend_row_coverage_neon(dst, src, pixels, swap_rb, plane_alpha);
            break;
    }
}

static int pan_fb_slot(backdroid_hwc_context_t* ctx, uint32_t slot) {
    private_module_t* m = ctx->pm;
    if (!m || !m->framebuffer || ctx->fb_line_length == 0) {
        return -ENODEV;
    }
    uint32_t yoffset = slot * ctx->fb_h;
    pthread_mutex_lock(&m->lock);
    m->info.xoffset = 0;
    m->info.yoffset = yoffset;
    m->info.activate = FB_ACTIVATE_VBL;
    int err = 0;
    if (ioctl(m->framebuffer->fd, FBIOPAN_DISPLAY, &m->info) != 0) {
        int pan_err = errno;
        if (pan_err == EINVAL || pan_err == ENOTTY || pan_err == ENOSYS) {
            if (ioctl(m->framebuffer->fd, FBIOPUT_VSCREENINFO, &m->info) != 0) {
                err = -errno;
            }
        } else {
            err = -pan_err;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return err;
}

static void close_acquire_fences(hwc_display_contents_1_t* list) {
    if (!list) return;
    for (size_t i = 0; i < list->numHwLayers; i++) {
        hwc_layer_1_t* layer = &list->hwLayers[i];
        if (layer->acquireFenceFd >= 0) {
            close(layer->acquireFenceFd);
            layer->acquireFenceFd = -1;
        }
        layer->releaseFenceFd = -1;
    }
    list->retireFenceFd = -1;
}

static bool layer_qualifies_for_overlay(const hwc_layer_1_t* layer) {
    if (layer->compositionType == HWC_BACKGROUND) return false;
    if (layer->flags & HWC_SKIP_LAYER) return false;
    if (!layer->handle) return false;
    if (private_handle_t::validate(layer->handle) < 0) return false;

    const uint32_t allowed_transforms =
        HWC_TRANSFORM_FLIP_H | HWC_TRANSFORM_FLIP_V | HWC_TRANSFORM_ROT_90;
    if ((layer->transform & ~allowed_transforms) != 0) return false;

    const private_handle_t* hnd = reinterpret_cast<const private_handle_t*>(layer->handle);
    if (hnd->width <= 0 || hnd->height <= 0 || hnd->stride <= 0) return false;
    if (!is_supported_format(hnd->format)) return false;

    switch (layer->blending) {
        case HWC_BLENDING_NONE:
        case HWC_BLENDING_PREMULT:
        case HWC_BLENDING_COVERAGE:
            break;
        default:
            return false;
    }

    int sw = layer->sourceCropi.right - layer->sourceCropi.left;
    int sh = layer->sourceCropi.bottom - layer->sourceCropi.top;
    int dw = layer->displayFrame.right - layer->displayFrame.left;
    int dh = layer->displayFrame.bottom - layer->displayFrame.top;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;

    return true;
}

static void* vsync_thread_fn(void* arg) {
    backdroid_hwc_context_t* ctx = static_cast<backdroid_hwc_context_t*>(arg);
    struct timespec next_ts;
    clock_gettime(CLOCK_MONOTONIC, &next_ts);

    while (true) {
        pthread_mutex_lock(&ctx->vsync_lock);
        while (!ctx->vsync_enabled && !ctx->vsync_quit) {
            pthread_cond_wait(&ctx->vsync_cond, &ctx->vsync_lock);
        }
        if (ctx->vsync_quit) {
            pthread_mutex_unlock(&ctx->vsync_lock);
            break;
        }
        const hwc_procs_t* procs = ctx->procs;
        pthread_mutex_unlock(&ctx->vsync_lock);

        next_ts.tv_nsec += BACKDROID_VSYNC_PERIOD_NS;
        while (next_ts.tv_nsec >= 1000000000L) {
            next_ts.tv_sec += 1;
            next_ts.tv_nsec -= 1000000000L;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > next_ts.tv_sec ||
            (now.tv_sec == next_ts.tv_sec && now.tv_nsec >= next_ts.tv_nsec)) {
            next_ts = now;
            next_ts.tv_nsec += BACKDROID_VSYNC_PERIOD_NS;
            while (next_ts.tv_nsec >= 1000000000L) {
                next_ts.tv_sec += 1;
                next_ts.tv_nsec -= 1000000000L;
            }
        }

        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_ts, nullptr);

        pthread_mutex_lock(&ctx->vsync_lock);
        bool fire = ctx->vsync_enabled && !ctx->vsync_quit;
        procs = ctx->procs;
        pthread_mutex_unlock(&ctx->vsync_lock);

        if (fire && procs && procs->vsync) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int64_t ns = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
            procs->vsync(procs, HWC_DISPLAY_PRIMARY, ns);
        }
    }
    return nullptr;
}

static bool band_covered_opaque(const PreparedLayer& pl, int fb_w, int band_y0, int band_y1) {
    if (pl.mode == MODE_DIM) {
        if (pl.plane_alpha != 255) return false;
        if (pl.df.left > 0 || pl.df.top > band_y0 || pl.df.right < fb_w || pl.df.bottom < band_y1) {
            return false;
        }
        if (pl.num_rects == 0 || !pl.rects) return true;
        for (size_t r = 0; r < pl.num_rects; r++) {
            const hwc_rect_t& vr = pl.rects[r];
            if (vr.left <= 0 && vr.top <= band_y0 && vr.right >= fb_w && vr.bottom >= band_y1) {
                return true;
            }
        }
        return false;
    }
    if (pl.mode != MODE_OPAQUE || pl.transform != 0) return false;
    if (pl.df.left > 0 || pl.df.top > band_y0 || pl.df.right < fb_w || pl.df.bottom < band_y1) {
        return false;
    }
    if (pl.is_unscaled_identity) {
        int sx0 = pl.sc.left + (0 - pl.df.left);
        int sy0 = pl.sc.top + (band_y0 - pl.df.top);
        int sx1 = sx0 + fb_w;
        int sy1 = sy0 + (band_y1 - band_y0);
        if (sx0 < 0 || sy0 < 0 || sx1 > pl.hnd->width || sy1 > pl.hnd->height) {
            return false;
        }
    }
    if (pl.num_rects == 0 || !pl.rects) {
        return true;
    }
    for (size_t r = 0; r < pl.num_rects; r++) {
        const hwc_rect_t& vr = pl.rects[r];
        if (vr.left <= 0 && vr.top <= band_y0 && vr.right >= fb_w && vr.bottom >= band_y1) {
            return true;
        }
    }
    return false;
}

static void composite_layer_band(backdroid_hwc_context_t* ctx,
                                 const PreparedLayer& pl,
                                 int band_y0,
                                 int band_y1) {
    const int fb_w = static_cast<int>(ctx->fb_w);
    const int dst_stride_b = static_cast<int>(ctx->fb_line_length);
    const hwc_rect_t& df = pl.df;

    if (pl.mode == MODE_DIM) {
        const hwc_rect_t* rects = (pl.num_rects > 0 && pl.rects) ? pl.rects : &pl.fallback_rect;
        const size_t nrects = (pl.num_rects > 0 && pl.rects) ? pl.num_rects : 1;
        for (size_t r = 0; r < nrects; r++) {
            int x0 = clamp_i(rects[r].left, df.left, df.right);
            int y0 = clamp_i(rects[r].top, df.top, df.bottom);
            int x1 = clamp_i(rects[r].right, df.left, df.right);
            int y1 = clamp_i(rects[r].bottom, df.top, df.bottom);
            x0 = clamp_i(x0, 0, fb_w);
            y0 = clamp_i(y0, band_y0, band_y1);
            x1 = clamp_i(x1, 0, fb_w);
            y1 = clamp_i(y1, band_y0, band_y1);
            if (x0 >= x1 || y0 >= y1) continue;
            for (int y = y0; y < y1; y++) {
                uint8_t* dst = ctx->shadow + static_cast<size_t>(y) * dst_stride_b +
                               static_cast<size_t>(x0) * 4;
                dim_row_neon(dst, x1 - x0, pl.plane_alpha);
            }
        }
        return;
    }

    const hwc_rect_t& sc = pl.sc;
    const int max_sx = pl.hnd->width - 1;
    const int max_sy = pl.hnd->height - 1;
    const bool is_565 = (pl.format == HAL_PIXEL_FORMAT_RGB_565);

    uint32_t scratch[SCALE_CHUNK_PX];
    uint8_t* scratch_u8 = reinterpret_cast<uint8_t*>(scratch);

    const hwc_rect_t* rects = (pl.num_rects > 0 && pl.rects) ? pl.rects : &pl.fallback_rect;
    const size_t nrects = (pl.num_rects > 0 && pl.rects) ? pl.num_rects : 1;

    for (size_t r = 0; r < nrects; r++) {
        int x0 = clamp_i(rects[r].left, df.left, df.right);
        int y0 = clamp_i(rects[r].top, df.top, df.bottom);
        int x1 = clamp_i(rects[r].right, df.left, df.right);
        int y1 = clamp_i(rects[r].bottom, df.top, df.bottom);

        x0 = clamp_i(x0, 0, fb_w);
        y0 = clamp_i(y0, band_y0, band_y1);
        x1 = clamp_i(x1, 0, fb_w);
        y1 = clamp_i(y1, band_y0, band_y1);
        if (x0 >= x1 || y0 >= y1) continue;

        if (pl.is_unscaled_identity) {
            int sx0 = sc.left + (x0 - df.left);
            int sy0 = sc.top + (y0 - df.top);
            if (sx0 < 0) {
                x0 -= sx0;
                sx0 = 0;
            }
            if (sy0 < 0) {
                y0 -= sy0;
                sy0 = 0;
            }
            int rw = x1 - x0;
            int rh = y1 - y0;
            if (sx0 + rw > pl.hnd->width) rw = pl.hnd->width - sx0;
            if (sy0 + rh > pl.hnd->height) rh = pl.hnd->height - sy0;
            if (rw <= 0 || rh <= 0) continue;

            for (int row = 0; row < rh; row++) {
                uint8_t* dst = ctx->shadow + static_cast<size_t>(y0 + row) * dst_stride_b +
                               static_cast<size_t>(x0) * 4;
                const uint8_t* src = pl.src_base +
                                     static_cast<size_t>(sy0 + row) * pl.src_stride_b +
                                     static_cast<size_t>(sx0) * pl.src_bpp;
                if (is_565) {
                    const uint16_t* s16 = reinterpret_cast<const uint16_t*>(src);
                    if (pl.mode == MODE_OPAQUE) {
                        convert_row_rgb565_to_32(dst, s16, rw, ctx->fb_is_bgra);
                    } else {
                        for (int off = 0; off < rw; off += SCALE_CHUNK_PX) {
                            int n = rw - off;
                            if (n > SCALE_CHUNK_PX) n = SCALE_CHUNK_PX;
                            convert_row_rgb565_to_32(scratch_u8, s16 + off, n, ctx->fb_is_bgra);
                            blend_row_uniform_alpha_neon(dst + off * 4, scratch_u8, n,
                                                         false, pl.plane_alpha);
                        }
                    }
                } else {
                    emit_row_32bpp(dst, src, rw, pl.mode, pl.swap_rb, pl.plane_alpha);
                }
            }
            continue;
        }

        /* Scaled and/or transformed path using L1-resident 256-pixel stack chunks */
        const bool rot90 = (pl.transform & HWC_TRANSFORM_ROT_90) != 0;
        const bool x_flip = (pl.transform & HWC_TRANSFORM_FLIP_H) != 0;
        const bool y_flip = (pl.transform & HWC_TRANSFORM_FLIP_V) != 0;
        const int rw = x1 - x0;
        const int dx0 = x0 - df.left;

        for (int y = y0; y < y1; y++) {
            uint8_t* dst = ctx->shadow + static_cast<size_t>(y) * dst_stride_b +
                           static_cast<size_t>(x0) * 4;
            const int64_t dy = y - df.top;

            if (!rot90) {
                int64_t y_off = (dy * pl.step_y + (pl.step_y >> 1)) >> 16;
                int sy = !y_flip ? (sc.top + static_cast<int>(y_off))
                                 : (sc.bottom - 1 - static_cast<int>(y_off));
                sy = clamp_i(sy, 0, max_sy);
                const uint8_t* src_row = pl.src_base + static_cast<size_t>(sy) * pl.src_stride_b;
                int64_t acc = static_cast<int64_t>(dx0) * pl.step_x + (pl.step_x >> 1);

                for (int off = 0; off < rw; off += SCALE_CHUNK_PX) {
                    int n = rw - off;
                    if (n > SCALE_CHUNK_PX) n = SCALE_CHUNK_PX;

                    if (is_565) {
                        const uint16_t* s16 = reinterpret_cast<const uint16_t*>(src_row);
                        for (int i = 0; i < n; i++) {
                            int x_off = static_cast<int>(acc >> 16);
                            int sx = !x_flip ? (sc.left + x_off) : (sc.right - 1 - x_off);
                            sx = clamp_i(sx, 0, max_sx);
                            scratch[i] = rgb565_to_u32(s16[sx], ctx->fb_is_bgra);
                            acc += pl.step_x;
                        }
                        emit_row_32bpp(dst + off * 4, scratch_u8, n, pl.mode,
                                       false, pl.plane_alpha);
                    } else {
                        const uint32_t* s32 = reinterpret_cast<const uint32_t*>(src_row);
                        for (int i = 0; i < n; i++) {
                            int x_off = static_cast<int>(acc >> 16);
                            int sx = !x_flip ? (sc.left + x_off) : (sc.right - 1 - x_off);
                            sx = clamp_i(sx, 0, max_sx);
                            scratch[i] = s32[sx];
                            acc += pl.step_x;
                        }
                        emit_row_32bpp(dst + off * 4, scratch_u8, n, pl.mode,
                                       pl.swap_rb, pl.plane_alpha);
                    }
                }
            } else {
                int64_t u_off = (dy * pl.step_u_from_dy + (pl.step_u_from_dy >> 1)) >> 16;
                int sx = !x_flip ? (sc.left + static_cast<int>(u_off))
                                 : (sc.right - 1 - static_cast<int>(u_off));
                sx = clamp_i(sx, 0, max_sx);
                const uint8_t* src_col = pl.src_base + static_cast<size_t>(sx) * pl.src_bpp;
                int64_t acc = static_cast<int64_t>(dx0) * pl.step_v_from_dx + (pl.step_v_from_dx >> 1);

                for (int off = 0; off < rw; off += SCALE_CHUNK_PX) {
                    int n = rw - off;
                    if (n > SCALE_CHUNK_PX) n = SCALE_CHUNK_PX;

                    if (is_565) {
                        for (int i = 0; i < n; i++) {
                            int v_off = static_cast<int>(acc >> 16);
                            int sy = !y_flip ? (sc.bottom - 1 - v_off) : (sc.top + v_off);
                            sy = clamp_i(sy, 0, max_sy);
                            const uint16_t px = *reinterpret_cast<const uint16_t*>(
                                src_col + static_cast<size_t>(sy) * pl.src_stride_b);
                            scratch[i] = rgb565_to_u32(px, ctx->fb_is_bgra);
                            acc += pl.step_v_from_dx;
                        }
                        emit_row_32bpp(dst + off * 4, scratch_u8, n, pl.mode,
                                       false, pl.plane_alpha);
                    } else {
                        for (int i = 0; i < n; i++) {
                            int v_off = static_cast<int>(acc >> 16);
                            int sy = !y_flip ? (sc.bottom - 1 - v_off) : (sc.top + v_off);
                            sy = clamp_i(sy, 0, max_sy);
                            scratch[i] = *reinterpret_cast<const uint32_t*>(
                                src_col + static_cast<size_t>(sy) * pl.src_stride_b);
                            acc += pl.step_v_from_dx;
                        }
                        emit_row_32bpp(dst + off * 4, scratch_u8, n, pl.mode,
                                       pl.swap_rb, pl.plane_alpha);
                    }
                }
            }
        }
    }
}

static void slice_bounds(int total_rows, int num_threads, int thread_idx, int* out_y0, int* out_y1) {
    int base = (total_rows / num_threads) & ~1;
    int y0 = thread_idx * base;
    int y1 = (thread_idx == num_threads - 1) ? total_rows : (y0 + base);
    if (y0 > total_rows) y0 = total_rows;
    if (y1 > total_rows) y1 = total_rows;
    *out_y0 = y0;
    *out_y1 = y1;
}

static void run_job_slice(backdroid_hwc_context_t* ctx, int thread_idx) {
    const int fb_w = static_cast<int>(ctx->fb_w);
    const int fb_h = static_cast<int>(ctx->fb_h);
    const size_t stride_b = ctx->fb_line_length;

    int sy0 = 0;
    int sy1 = 0;
    slice_bounds(fb_h, ctx->num_threads, thread_idx, &sy0, &sy1);
    if (sy0 >= sy1) return;

    if (ctx->job_kind == JOB_MEMCPY_FB) {
        size_t off = static_cast<size_t>(sy0) * stride_b;
        size_t bytes = static_cast<size_t>(sy1 - sy0) * stride_b;
        memcpy(ctx->job_fb_dst + off, ctx->job_fb_src + off, bytes);
        return;
    }

    for (int band_y0 = sy0; band_y0 < sy1; band_y0 += BAND_ROWS) {
        int band_y1 = band_y0 + BAND_ROWS;
        if (band_y1 > sy1) band_y1 = sy1;

        size_t start_idx = 0;
        bool covered = false;
        for (size_t i = ctx->job_layer_count; i > 0; i--) {
            if (band_covered_opaque(ctx->job_layers[i - 1], fb_w, band_y0, band_y1)) {
                start_idx = i - 1;
                covered = true;
                break;
            }
        }

        const size_t band_off = static_cast<size_t>(band_y0) * stride_b;
        const size_t band_bytes = static_cast<size_t>(band_y1 - band_y0) * stride_b;
        if (!covered) {
            memset(ctx->shadow + band_off, 0, band_bytes);
        }

        for (size_t i = start_idx; i < ctx->job_layer_count; i++) {
            composite_layer_band(ctx, ctx->job_layers[i], band_y0, band_y1);
        }

        /* Immediately stream the L2-hot band into write-combine fb0. */
        memcpy(ctx->job_fb_dst + band_off, ctx->shadow + band_off, band_bytes);
    }
}

static void* worker_thread_fn(void* arg) {
    WorkerArg* warg = static_cast<WorkerArg*>(arg);
    backdroid_hwc_context_t* ctx = warg->ctx;
    const int tidx = warg->thread_idx;
    uint64_t local_gen = 0;

    while (true) {
        pthread_mutex_lock(&ctx->job_lock);
        while (ctx->job_gen == local_gen && !ctx->workers_quit) {
            pthread_cond_wait(&ctx->work_cond, &ctx->job_lock);
        }
        if (ctx->workers_quit) {
            pthread_mutex_unlock(&ctx->job_lock);
            break;
        }
        local_gen = ctx->job_gen;
        pthread_mutex_unlock(&ctx->job_lock);

        run_job_slice(ctx, tidx);

        pthread_mutex_lock(&ctx->job_lock);
        ctx->pending_workers--;
        if (ctx->pending_workers == 0) {
            pthread_cond_signal(&ctx->done_cond);
        }
        pthread_mutex_unlock(&ctx->job_lock);
    }
    return nullptr;
}

static void dispatch_parallel_job(backdroid_hwc_context_t* ctx, JobKind kind) {
    if (ctx->num_workers <= 0) {
        ctx->job_kind = kind;
        run_job_slice(ctx, 0);
        return;
    }

    pthread_mutex_lock(&ctx->job_lock);
    ctx->job_kind = kind;
    ctx->pending_workers = ctx->num_workers;
    ctx->job_gen++;
    pthread_cond_broadcast(&ctx->work_cond);
    pthread_mutex_unlock(&ctx->job_lock);

    run_job_slice(ctx, 0);

    pthread_mutex_lock(&ctx->job_lock);
    while (ctx->pending_workers > 0) {
        pthread_cond_wait(&ctx->done_cond, &ctx->job_lock);
    }
    pthread_mutex_unlock(&ctx->job_lock);
}

static int hwc_prepare(hwc_composer_device_1_t* dev,
                       size_t numDisplays,
                       hwc_display_contents_1_t** displays) {
    (void)dev;
    if (numDisplays == 0 || !displays || !displays[HWC_DISPLAY_PRIMARY]) {
        return 0;
    }

    hwc_display_contents_1_t* list = displays[HWC_DISPLAY_PRIMARY];
    size_t non_fb_layers = 0;
    bool all_overlay = true;

    for (size_t i = 0; i < list->numHwLayers; i++) {
        hwc_layer_1_t* layer = &list->hwLayers[i];
        if (layer->compositionType == HWC_FRAMEBUFFER_TARGET) {
            continue;
        }
        non_fb_layers++;
        bool ok = layer_qualifies_for_overlay(layer) || is_dim_layer(layer);
        if (non_fb_layers > MAX_OVERLAY_LAYERS || !ok) {
            all_overlay = false;
            break;
        }
    }

    int32_t target_type = (non_fb_layers > 0 && all_overlay) ? HWC_OVERLAY : HWC_FRAMEBUFFER;
    for (size_t i = 0; i < list->numHwLayers; i++) {
        hwc_layer_1_t* layer = &list->hwLayers[i];
        if (layer->compositionType == HWC_FRAMEBUFFER_TARGET) {
            continue;
        }
        if (layer->compositionType != HWC_BACKGROUND) {
            if (target_type == HWC_OVERLAY && is_dim_layer(layer)) {
                layer->flags &= ~HWC_SKIP_LAYER;
            }
            layer->compositionType = target_type;
        }
    }
    return 0;
}

static int hwc_set(hwc_composer_device_1_t* dev,
                   size_t numDisplays,
                   hwc_display_contents_1_t** displays) {
    backdroid_hwc_context_t* ctx = reinterpret_cast<backdroid_hwc_context_t*>(dev);
    if (numDisplays == 0 || !displays || !displays[HWC_DISPLAY_PRIMARY]) {
        return 0;
    }

    hwc_display_contents_1_t* list = displays[HWC_DISPLAY_PRIMARY];
    if (ctx->blanked || list->numHwLayers == 0) {
        close_acquire_fences(list);
        return 0;
    }

    bool all_overlay = true;
    size_t non_fb_layers = 0;
    const hwc_layer_1_t* fb_target = nullptr;

    for (size_t i = 0; i < list->numHwLayers; i++) {
        const hwc_layer_1_t* layer = &list->hwLayers[i];
        if (layer->compositionType == HWC_FRAMEBUFFER_TARGET) {
            fb_target = layer;
            continue;
        }
        non_fb_layers++;
        if (layer->compositionType != HWC_OVERLAY) {
            all_overlay = false;
        }
    }

    int ret = 0;
    if (non_fb_layers > 0 && all_overlay && ctx->shadow && ctx->pm && ctx->pm->framebuffer) {
        const uint64_t t0 = now_us();

        buffer_handle_t locked_handles[MAX_OVERLAY_LAYERS];
        size_t locked_count = 0;
        size_t layer_count = 0;
        bool had_alpha = false;
        bool had_scaled = false;
        bool had_dim = false;

        for (size_t i = 0; i < list->numHwLayers; i++) {
            const hwc_layer_1_t* layer = &list->hwLayers[i];
            if (layer->compositionType != HWC_OVERLAY) continue;
            if (!layer->handle) {
                had_dim = true;
                if (layer->planeAlpha == 0) {
                    had_alpha = true;
                    continue;
                }
                if (layer_count >= MAX_OVERLAY_LAYERS) break;
                PreparedLayer& pl = ctx->job_layers[layer_count++];
                pl.hnd = nullptr;
                pl.src_base = nullptr;
                pl.src_bpp = 4;
                pl.src_stride_b = 0;
                pl.format = HAL_PIXEL_FORMAT_RGBA_8888;
                pl.transform = 0;
                pl.plane_alpha = layer->planeAlpha;
                pl.swap_rb = false;
                pl.is_unscaled_identity = true;
                pl.mode = MODE_DIM;
                pl.sc = layer->sourceCropi;
                pl.df = layer->displayFrame;
                pl.sw = 0;
                pl.sh = 0;
                pl.dw = pl.df.right - pl.df.left;
                pl.dh = pl.df.bottom - pl.df.top;
                pl.fallback_rect = pl.df;
                pl.num_rects = layer->visibleRegionScreen.numRects;
                pl.rects = layer->visibleRegionScreen.rects;
                pl.step_x = 1 << 16;
                pl.step_y = 1 << 16;
                pl.step_u_from_dy = 1 << 16;
                pl.step_v_from_dx = 1 << 16;
                if (!ctx->logged_dim_once) {
                    ctx->logged_dim_once = true;
                    ALOGI("HWC 1.2 NEON DimLayer active: alpha=%u frame=[%d,%d,%d,%d]",
                          pl.plane_alpha, pl.df.left, pl.df.top, pl.df.right, pl.df.bottom);
                }
                continue;
            }
            if (layer->planeAlpha == 0) {
                had_alpha = true;
                continue;
            }
            if (layer_count >= MAX_OVERLAY_LAYERS) break;
            if (private_handle_t::validate(layer->handle) < 0) continue;
            const private_handle_t* hnd = reinterpret_cast<const private_handle_t*>(layer->handle);

            void* src_vaddr = nullptr;
            if (ctx->gralloc_mod->lock(ctx->gralloc_mod, layer->handle,
                                       GRALLOC_USAGE_SW_READ_OFTEN,
                                       0, 0, hnd->width, hnd->height,
                                       &src_vaddr) != 0 || !src_vaddr) {
                continue;
            }
            locked_handles[locked_count++] = layer->handle;

            PreparedLayer& pl = ctx->job_layers[layer_count++];
            pl.hnd = hnd;
            pl.src_base = static_cast<const uint8_t*>(src_vaddr);
            pl.src_bpp = (hnd->format == HAL_PIXEL_FORMAT_RGB_565) ? 2 : 4;
            pl.src_stride_b = hnd->stride * pl.src_bpp;
            pl.format = hnd->format;
            pl.transform = layer->transform;
            pl.plane_alpha = layer->planeAlpha;
            pl.swap_rb = is_layer_rb_swap(hnd->format, ctx->fb_is_bgra);
            pl.mode = classify_mode(layer->blending, hnd->format, layer->planeAlpha);
            pl.sc = layer->sourceCropi;
            pl.df = layer->displayFrame;
            pl.sw = pl.sc.right - pl.sc.left;
            pl.sh = pl.sc.bottom - pl.sc.top;
            pl.dw = pl.df.right - pl.df.left;
            pl.dh = pl.df.bottom - pl.df.top;
            pl.is_unscaled_identity = (pl.transform == 0 && pl.sw == pl.dw && pl.sh == pl.dh);
            pl.fallback_rect = pl.df;
            pl.num_rects = layer->visibleRegionScreen.numRects;
            pl.rects = layer->visibleRegionScreen.rects;

            if (pl.plane_alpha < 255) had_alpha = true;
            if (!pl.is_unscaled_identity) {
                had_scaled = true;
                pl.step_x = (static_cast<int64_t>(pl.sw) << 16) / pl.dw;
                pl.step_y = (static_cast<int64_t>(pl.sh) << 16) / pl.dh;
                pl.step_u_from_dy = (static_cast<int64_t>(pl.sw) << 16) / pl.dh;
                pl.step_v_from_dx = (static_cast<int64_t>(pl.sh) << 16) / pl.dw;
            } else {
                pl.step_x = 1 << 16;
                pl.step_y = 1 << 16;
                pl.step_u_from_dy = 1 << 16;
                pl.step_v_from_dx = 1 << 16;
            }
        }

        uint32_t slot = ctx->fb_slot;
        uint8_t* fb_base = reinterpret_cast<uint8_t*>(ctx->pm->framebuffer->base);
        ctx->job_layer_count = layer_count;
        ctx->job_fb_dst = fb_base + static_cast<size_t>(slot) * ctx->single_fb_bytes;
        ctx->job_fb_src = nullptr;

        dispatch_parallel_job(ctx, JOB_COMPOSITE);

        for (size_t i = 0; i < locked_count; i++) {
            ctx->gralloc_mod->unlock(ctx->gralloc_mod, locked_handles[i]);
        }

        const uint64_t t1 = now_us();
        ret = pan_fb_slot(ctx, slot);
        const uint64_t t2 = now_us();

        const uint64_t comp_us = t1 - t0;
        const uint64_t pan_us = t2 - t1;
        ctx->total_comp_us += comp_us;
        ctx->total_pan_us += pan_us;
        if (comp_us > ctx->max_comp_us) ctx->max_comp_us = comp_us;
        if (pan_us > ctx->max_pan_us) ctx->max_pan_us = pan_us;

        if (ctx->num_buffers > 1) {
            ctx->fb_slot = (slot + 1) % ctx->num_buffers;
        }
        ctx->overlay_frames++;
        if (had_alpha) ctx->alpha_frames++;
        if (had_scaled) ctx->scaled_frames++;
        if (had_dim) ctx->dim_frames++;
    } else if (fb_target && fb_target->handle && ctx->pm && ctx->pm->framebuffer) {
        const private_handle_t* hnd = reinterpret_cast<const private_handle_t*>(fb_target->handle);
        if (private_handle_t::validate(fb_target->handle) == 0 &&
            (hnd->flags & private_handle_t::PRIV_FLAGS_FRAMEBUFFER)) {
            ret = ctx->fb_dev->post(ctx->fb_dev, fb_target->handle);
        } else if (private_handle_t::validate(fb_target->handle) == 0) {
            void* src_vaddr = nullptr;
            if (ctx->gralloc_mod->lock(ctx->gralloc_mod, fb_target->handle,
                                       GRALLOC_USAGE_SW_READ_OFTEN,
                                       0, 0, hnd->width, hnd->height,
                                       &src_vaddr) == 0 && src_vaddr) {
                const uint64_t t0 = now_us();
                uint32_t slot = ctx->fb_slot;
                uint8_t* fb_dst = reinterpret_cast<uint8_t*>(ctx->pm->framebuffer->base) +
                                  static_cast<size_t>(slot) * ctx->single_fb_bytes;
                const size_t src_bytes = static_cast<size_t>(hnd->size);
                const size_t copy_bytes = ctx->single_fb_bytes < src_bytes
                                              ? ctx->single_fb_bytes
                                              : src_bytes;

                if (hnd->stride > 0 &&
                    static_cast<uint32_t>(hnd->stride) * 4u == ctx->fb_line_length &&
                    copy_bytes == ctx->single_fb_bytes) {
                    ctx->job_fb_dst = fb_dst;
                    ctx->job_fb_src = static_cast<const uint8_t*>(src_vaddr);
                    dispatch_parallel_job(ctx, JOB_MEMCPY_FB);
                } else {
                    const uint32_t src_stride_b =
                        static_cast<uint32_t>(hnd->stride > 0 ? hnd->stride : hnd->width) * 4u;
                    const size_t row_bytes = src_stride_b < ctx->fb_line_length
                                                 ? src_stride_b
                                                 : ctx->fb_line_length;
                    const int rows = (hnd->height > 0 && static_cast<uint32_t>(hnd->height) < ctx->fb_h)
                                         ? hnd->height
                                         : static_cast<int>(ctx->fb_h);
                    const uint8_t* src_p = static_cast<const uint8_t*>(src_vaddr);
                    for (int y = 0; y < rows; y++) {
                        memcpy(fb_dst + static_cast<size_t>(y) * ctx->fb_line_length,
                               src_p + static_cast<size_t>(y) * src_stride_b,
                               row_bytes);
                    }
                }
                ctx->gralloc_mod->unlock(ctx->gralloc_mod, fb_target->handle);
                const uint64_t t1 = now_us();
                ret = pan_fb_slot(ctx, slot);
                const uint64_t t2 = now_us();
                ctx->total_comp_us += (t1 - t0);
                ctx->total_pan_us += (t2 - t1);
                if (ctx->num_buffers > 1) {
                    ctx->fb_slot = (slot + 1) % ctx->num_buffers;
                }
            }
        }
        ctx->gles_frames++;
    }

    close_acquire_fences(list);
    return ret;
}

static int hwc_event_control(hwc_composer_device_1_t* dev, int disp, int event, int enabled) {
    backdroid_hwc_context_t* ctx = reinterpret_cast<backdroid_hwc_context_t*>(dev);
    if (disp != HWC_DISPLAY_PRIMARY || event != HWC_EVENT_VSYNC) {
        return -EINVAL;
    }
    pthread_mutex_lock(&ctx->vsync_lock);
    ctx->vsync_enabled = (enabled != 0);
    pthread_cond_signal(&ctx->vsync_cond);
    pthread_mutex_unlock(&ctx->vsync_lock);
    return 0;
}

static int hwc_blank(hwc_composer_device_1_t* dev, int disp, int blank) {
    backdroid_hwc_context_t* ctx = reinterpret_cast<backdroid_hwc_context_t*>(dev);
    if (disp != HWC_DISPLAY_PRIMARY) {
        return -EINVAL;
    }
    ctx->blanked = (blank != 0);
    if (ctx->pm && ctx->pm->framebuffer) {
        int arg = ctx->blanked ? FB_BLANK_POWERDOWN : FB_BLANK_UNBLANK;
        if (ioctl(ctx->pm->framebuffer->fd, FBIOBLANK, arg) != 0) {
            int err = errno;
            if (err != EINVAL && err != ENOTTY && err != ENOSYS) {
                ALOGW("FBIOBLANK(%d) returned %s", arg, strerror(err));
            }
        }
    }
    return 0;
}

static int hwc_query(hwc_composer_device_1_t* dev, int what, int* value) {
    (void)dev;
    if (!value) return -EINVAL;
    switch (what) {
        case HWC_BACKGROUND_LAYER_SUPPORTED:
            *value = 0;
            return 0;
        case HWC_VSYNC_PERIOD:
            *value = static_cast<int>(BACKDROID_VSYNC_PERIOD_NS);
            return 0;
        case HWC_DISPLAY_TYPES_SUPPORTED:
            *value = HWC_DISPLAY_PRIMARY_BIT;
            return 0;
        default:
            return -EINVAL;
    }
}

static void hwc_register_procs(hwc_composer_device_1_t* dev, hwc_procs_t const* procs) {
    backdroid_hwc_context_t* ctx = reinterpret_cast<backdroid_hwc_context_t*>(dev);
    pthread_mutex_lock(&ctx->vsync_lock);
    ctx->procs = procs;
    pthread_mutex_unlock(&ctx->vsync_lock);
}

static void hwc_dump(hwc_composer_device_1_t* dev, char* buff, int buff_len) {
    backdroid_hwc_context_t* ctx = reinterpret_cast<backdroid_hwc_context_t*>(dev);
    if (!buff || buff_len <= 0) return;
    const uint64_t total_frames = ctx->overlay_frames + ctx->gles_frames;
    const uint64_t avg_comp_us = total_frames ? (ctx->total_comp_us / total_frames) : 0;
    const uint64_t avg_pan_us = total_frames ? (ctx->total_pan_us / total_frames) : 0;
    snprintf(buff, static_cast<size_t>(buff_len),
             "BackDroid NEON HWC 1.2: %ux%u stride=%uB buffers=%u bgra=%d threads=%d "
             "overlay_frames=%llu alpha_frames=%llu scaled_frames=%llu dim_frames=%llu gles_frames=%llu "
             "avg_comp_us=%llu max_comp_us=%llu avg_pan_us=%llu max_pan_us=%llu\n",
             ctx->fb_w, ctx->fb_h, ctx->fb_line_length, ctx->num_buffers,
             ctx->fb_is_bgra ? 1 : 0, ctx->num_threads,
             static_cast<unsigned long long>(ctx->overlay_frames),
             static_cast<unsigned long long>(ctx->alpha_frames),
             static_cast<unsigned long long>(ctx->scaled_frames),
             static_cast<unsigned long long>(ctx->dim_frames),
             static_cast<unsigned long long>(ctx->gles_frames),
             static_cast<unsigned long long>(avg_comp_us),
             static_cast<unsigned long long>(ctx->max_comp_us),
             static_cast<unsigned long long>(avg_pan_us),
             static_cast<unsigned long long>(ctx->max_pan_us));
}

static int hwc_get_display_configs(hwc_composer_device_1_t* dev,
                                   int disp,
                                   uint32_t* configs,
                                   size_t* numConfigs) {
    (void)dev;
    if (disp != HWC_DISPLAY_PRIMARY) return -EINVAL;
    if (!numConfigs || *numConfigs == 0) return 0;
    if (configs) configs[0] = 0;
    *numConfigs = 1;
    return 0;
}

static int hwc_get_display_attributes(hwc_composer_device_1_t* dev,
                                      int disp,
                                      uint32_t config,
                                      const uint32_t* attributes,
                                      int32_t* values) {
    backdroid_hwc_context_t* ctx = reinterpret_cast<backdroid_hwc_context_t*>(dev);
    if (disp != HWC_DISPLAY_PRIMARY || config != 0 || !attributes || !values) {
        return -EINVAL;
    }
    for (int i = 0; attributes[i] != HWC_DISPLAY_NO_ATTRIBUTE; i++) {
        switch (attributes[i]) {
            case HWC_DISPLAY_VSYNC_PERIOD:
                values[i] = static_cast<int32_t>(BACKDROID_VSYNC_PERIOD_NS);
                break;
            case HWC_DISPLAY_WIDTH:
                values[i] = static_cast<int32_t>(ctx->fb_w);
                break;
            case HWC_DISPLAY_HEIGHT:
                values[i] = static_cast<int32_t>(ctx->fb_h);
                break;
            case HWC_DISPLAY_DPI_X:
                values[i] = static_cast<int32_t>(ctx->pm->xdpi * 1000.0f);
                break;
            case HWC_DISPLAY_DPI_Y:
                values[i] = static_cast<int32_t>(ctx->pm->ydpi * 1000.0f);
                break;
            default:
                values[i] = 0;
                break;
        }
    }
    return 0;
}

static int hwc_device_close(hw_device_t* dev) {
    backdroid_hwc_context_t* ctx = reinterpret_cast<backdroid_hwc_context_t*>(dev);
    if (!ctx) return 0;

    if (ctx->vsync_started) {
        pthread_mutex_lock(&ctx->vsync_lock);
        ctx->vsync_quit = true;
        ctx->vsync_enabled = false;
        pthread_cond_signal(&ctx->vsync_cond);
        pthread_mutex_unlock(&ctx->vsync_lock);
        pthread_join(ctx->vsync_thread, nullptr);
    }
    pthread_cond_destroy(&ctx->vsync_cond);
    pthread_mutex_destroy(&ctx->vsync_lock);

    pthread_mutex_lock(&ctx->job_lock);
    ctx->workers_quit = true;
    pthread_cond_broadcast(&ctx->work_cond);
    pthread_mutex_unlock(&ctx->job_lock);
    for (int i = 0; i < MAX_WORKER_THREADS - 1; i++) {
        if (ctx->worker_started[i]) {
            pthread_join(ctx->worker_threads[i], nullptr);
        }
    }
    pthread_cond_destroy(&ctx->done_cond);
    pthread_cond_destroy(&ctx->work_cond);
    pthread_mutex_destroy(&ctx->job_lock);

    free(ctx->shadow);
    if (ctx->fb_dev) {
        framebuffer_close(ctx->fb_dev);
    }
    free(ctx);
    return 0;
}

static int hwc_device_open(const hw_module_t* module, const char* name, hw_device_t** device) {
    if (!name || strcmp(name, HWC_HARDWARE_COMPOSER) != 0) {
        return -EINVAL;
    }

    const hw_module_t* gmod = nullptr;
    int err = hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &gmod);
    if (err != 0 || !gmod) {
        ALOGE("hw_get_module(gralloc) failed: %d", err);
        return err ? err : -ENODEV;
    }

    framebuffer_device_t* fb_dev = nullptr;
    err = framebuffer_open(gmod, &fb_dev);
    if (err != 0 || !fb_dev) {
        ALOGE("framebuffer_open failed: %d", err);
        return err ? err : -ENODEV;
    }

    private_module_t* pm = reinterpret_cast<private_module_t*>(const_cast<hw_module_t*>(gmod));
    if (!pm->framebuffer || pm->info.bits_per_pixel != 32 || pm->finfo.line_length == 0) {
        ALOGE("BackDroid HWC requires 32bpp fb0 (got bpp=%u line_length=%u)",
              pm->info.bits_per_pixel, pm->finfo.line_length);
        framebuffer_close(fb_dev);
        return -ENODEV;
    }

    backdroid_hwc_context_t* ctx =
        static_cast<backdroid_hwc_context_t*>(calloc(1, sizeof(*ctx)));
    if (!ctx) {
        framebuffer_close(fb_dev);
        return -ENOMEM;
    }

    ctx->gralloc_mod = reinterpret_cast<const gralloc_module_t*>(gmod);
    ctx->pm = pm;
    ctx->fb_dev = fb_dev;
    ctx->fb_w = pm->info.xres;
    ctx->fb_h = pm->info.yres;
    ctx->fb_line_length = pm->finfo.line_length;
    ctx->fb_bpp = pm->info.bits_per_pixel;
    ctx->num_buffers = pm->numBuffers > 0 ? pm->numBuffers : 1;
    ctx->fb_slot = 0;
    ctx->single_fb_bytes = static_cast<size_t>(ctx->fb_line_length) * ctx->fb_h;
    ctx->shadow_bytes = ctx->single_fb_bytes;
    ctx->fb_is_bgra = (pm->info.red.offset == 16 && pm->info.blue.offset == 0);

    void* shadow_ptr = nullptr;
    if (posix_memalign(&shadow_ptr, 64, ctx->shadow_bytes) != 0 || !shadow_ptr) {
        ALOGE("Failed to allocate %zuB shadow buffer", ctx->shadow_bytes);
        framebuffer_close(fb_dev);
        free(ctx);
        return -ENOMEM;
    }
    ctx->shadow = static_cast<uint8_t*>(shadow_ptr);
    memset(ctx->shadow, 0, ctx->shadow_bytes);

    pthread_mutex_init(&ctx->vsync_lock, nullptr);
    pthread_cond_init(&ctx->vsync_cond, nullptr);
    if (pthread_create(&ctx->vsync_thread, nullptr, vsync_thread_fn, ctx) == 0) {
        ctx->vsync_started = true;
    } else {
        ALOGW("Failed to create VSYNC thread: %s", strerror(errno));
    }

    pthread_mutex_init(&ctx->job_lock, nullptr);
    pthread_cond_init(&ctx->work_cond, nullptr);
    pthread_cond_init(&ctx->done_cond, nullptr);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int desired_threads = clamp_i(ncpu > 0 ? static_cast<int>(ncpu) : 1, 1, MAX_WORKER_THREADS);
    int started_workers = 0;
    for (int i = 0; i < desired_threads - 1; i++) {
        ctx->worker_args[i].ctx = ctx;
        ctx->worker_args[i].thread_idx = started_workers + 1;
        if (pthread_create(&ctx->worker_threads[i], nullptr, worker_thread_fn,
                           &ctx->worker_args[i]) == 0) {
            ctx->worker_started[i] = true;
            started_workers++;
        } else {
            ALOGW("Failed to create HWC worker %d: %s", i, strerror(errno));
        }
    }
    ctx->num_workers = started_workers;
    ctx->num_threads = started_workers + 1;

    ctx->device.common.tag = HARDWARE_DEVICE_TAG;
    ctx->device.common.version = HWC_DEVICE_API_VERSION_1_2;
    ctx->device.common.module = const_cast<hw_module_t*>(module);
    ctx->device.common.close = hwc_device_close;
    ctx->device.prepare = hwc_prepare;
    ctx->device.set = hwc_set;
    ctx->device.eventControl = hwc_event_control;
    ctx->device.blank = hwc_blank;
    ctx->device.query = hwc_query;
    ctx->device.registerProcs = hwc_register_procs;
    ctx->device.dump = hwc_dump;
    ctx->device.getDisplayConfigs = hwc_get_display_configs;
    ctx->device.getDisplayAttributes = hwc_get_display_attributes;

    ALOGI("BackDroid NEON HWC 1.2 ready: %ux%u stride=%uB buffers=%u bgra=%d threads=%d shadow=%zuB",
          ctx->fb_w, ctx->fb_h, ctx->fb_line_length, ctx->num_buffers,
          ctx->fb_is_bgra ? 1 : 0, ctx->num_threads, ctx->shadow_bytes);

    *device = &ctx->device.common;
    return 0;
}

static struct hw_module_methods_t hwc_module_methods = {
    open: hwc_device_open
};

hwc_module_t HAL_MODULE_INFO_SYM = {
    common: {
        tag: HARDWARE_MODULE_TAG,
        module_api_version: HWC_MODULE_API_VERSION_0_1,
        hal_api_version: HARDWARE_HAL_API_VERSION,
        id: HWC_HARDWARE_MODULE_ID,
        name: "BackDroid ARM NEON HWComposer 1.2",
        author: "BackDroid Contributors",
        methods: &hwc_module_methods,
        dso: nullptr,
        reserved: { 0 }
    }
};
