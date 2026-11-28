/*
 * cmu-viv2d-fast: clean-room LD_PRELOAD fast-path for Vivante 2D software blits
 * inside wayland-viv-compositor under QEMU ARM TCG emulation.
 *
 * Replaces libGAL's multi-second per-frame CPU software blitter with direct
 * memcpy (for opaque 32-bit BGRA/BGRX surfaces) and a tight pure-integer
 * SRC_OVER alpha-blend loop, falling back cleanly to libGAL via dlsym(RTLD_NEXT)
 * for any unsupported format, rotation, scaling, overlap, or blend mode.
 *
 * Implements only the standard public Vivante/NXP gc_hal_raster 2D C API.
 * Strictly targeting CMU armel glibc 2.11 ABI.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} gcsRECT;

/* Public Vivante gceSURF_FORMAT values (32-bit 8888 formats) */
#define GCV_SURF_X8R8G8B8 209
#define GCV_SURF_A8R8G8B8 212
#define GCV_SURF_X8B8G8R8 213
#define GCV_SURF_A8B8G8R8 216

/* Public Vivante gceSURF_GLOBAL_ALPHA_MODE & gceSURF_BLEND_FACTOR_MODE */
#define GCV_GLOBAL_ALPHA_OFF   0
#define GCV_GLOBAL_ALPHA_ON    1
#define GCV_GLOBAL_ALPHA_SCALE 2

#define GCV_BLEND_ZERO     0
#define GCV_BLEND_ONE      1
#define GCV_BLEND_STRAIGHT 2
#define GCV_BLEND_INVERSED 3

#define GCV_COLOR_MULT_SRC_ALPHA 1

#define CMU_DIV255(x) (((x) + 128u + (((x) + 128u) >> 8)) >> 8)

typedef struct {
    uint32_t dst_addr;
    uint32_t dst_stride;
    uint32_t dst_width;
    int dst_rot;

    uint32_t src_addr;
    uint32_t src_stride;
    uint32_t src_width;
    int src_fmt;
    int src_rot;
    int src_rel;
    int src_transp;

    gcsRECT src_rect;
    int has_src_rect;

    gcsRECT clip_rect;
    int has_clip;

    int blend_enable;
    int src_alpha_mode;
    int src_global_alpha_mode;
    int src_factor_mode;
    int dst_factor_mode;
    uint32_t global_alpha;
    int premul_src_in_shader;
} Viv2dState;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static Viv2dState g_st = { .global_alpha = 255u };

static int (*real_SetTarget)(void *, uint32_t, uint32_t, int, uint32_t) = NULL;
static int (*real_SetColorSource)(void *, uint32_t, uint32_t, int, int, uint32_t, int, int, uint32_t) = NULL;
static int (*real_SetSource)(void *, const gcsRECT *) = NULL;
static int (*real_SetClipping)(void *, const gcsRECT *) = NULL;
static int (*real_DisableAlphaBlend)(void *) = NULL;
static int (*real_EnableAlphaBlendAdvanced)(void *, int, int, int, int, int, int) = NULL;
static int (*real_SetSourceGlobalColorAdvanced)(void *, uint32_t) = NULL;
static int (*real_SetPixelMultiplyModeAdvanced)(void *, int, int, int, int) = NULL;
static int (*real_Blit)(void *, uint32_t, const gcsRECT *, uint8_t, uint8_t, int) = NULL;

static int g_debug = 0;
static int g_disabled = 0;
static unsigned g_dbg_calls = 0;
static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static volatile uint32_t *g_hb_mmio = NULL;

typedef struct {
    uint32_t status, op, flags;
    uint32_t dst_va, dst_stride, src_va, src_stride;
    int32_t dst_x0, dst_y0, w, h;
    int32_t p0, p1, p2, p3, p4;
    uint32_t p5, p6;
} CmuHbCmd;

static void hb_touch_pages(const uint8_t *base, size_t len, int is_write) {
    if (!len) return;
    volatile uint8_t *p = (volatile uint8_t *)base;
    for (size_t off = 0; off < len; off += 4096u) {
        uint8_t v = p[off];
        if (is_write) p[off] = v;
    }
    uint8_t last = p[len - 1u];
    if (is_write) p[len - 1u] = last;
}

static void init_reals_impl(void) {
    g_debug = (getenv("CMU_VIV2D_DEBUG") != NULL);
    g_disabled = (getenv("CMU_VIV2D_DISABLE") != NULL);
    if (!g_disabled && getenv("CMU_HOST_BLIT_DISABLE") == NULL) {
        int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
        if (fd >= 0) {
            void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x02290000);
            close(fd);
            if (m != MAP_FAILED) {
                volatile uint32_t *r = (volatile uint32_t *)m;
                if (r[0] == 0x434D5542u) {
                    g_hb_mmio = r;
                } else {
                    munmap(m, 4096);
                }
            }
        }
    }
    real_SetTarget = dlsym(RTLD_NEXT, "gco2D_SetTarget");
    real_SetColorSource = dlsym(RTLD_NEXT, "gco2D_SetColorSource");
    real_SetSource = dlsym(RTLD_NEXT, "gco2D_SetSource");
    real_SetClipping = dlsym(RTLD_NEXT, "gco2D_SetClipping");
    real_DisableAlphaBlend = dlsym(RTLD_NEXT, "gco2D_DisableAlphaBlend");
    real_EnableAlphaBlendAdvanced = dlsym(RTLD_NEXT, "gco2D_EnableAlphaBlendAdvanced");
    real_SetSourceGlobalColorAdvanced = dlsym(RTLD_NEXT, "gco2D_SetSourceGlobalColorAdvanced");
    real_SetPixelMultiplyModeAdvanced = dlsym(RTLD_NEXT, "gco2D_SetPixelMultiplyModeAdvanced");
    real_Blit = dlsym(RTLD_NEXT, "gco2D_Blit");
}

__attribute__((constructor))
static void resolve_reals(void) {
    pthread_once(&g_init_once, init_reals_impl);
}

static int fmt_is_32bpp(int fmt, int *is_bgra, int *has_alpha) {
    switch (fmt) {
    case GCV_SURF_X8R8G8B8: *is_bgra = 1; *has_alpha = 0; return 1;
    case GCV_SURF_A8R8G8B8: *is_bgra = 1; *has_alpha = 1; return 1;
    case GCV_SURF_X8B8G8R8: *is_bgra = 0; *has_alpha = 0; return 1;
    case GCV_SURF_A8B8G8R8: *is_bgra = 0; *has_alpha = 1; return 1;
    default: return 0;
    }
}

int gco2D_SetTarget(void *engine, uint32_t addr, uint32_t stride, int rot, uint32_t width) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    g_st.dst_addr = addr;
    g_st.dst_stride = stride;
    g_st.dst_width = width;
    g_st.dst_rot = rot;
    pthread_mutex_unlock(&g_mu);
    return real_SetTarget ? real_SetTarget(engine, addr, stride, rot, width) : 0;
}

int gco2D_SetColorSource(void *engine, uint32_t addr, uint32_t stride, int fmt, int rot,
                         uint32_t width, int rel, int transp, uint32_t transp_color) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    g_st.src_addr = addr;
    g_st.src_stride = stride;
    g_st.src_width = width;
    g_st.src_fmt = fmt;
    g_st.src_rot = rot;
    g_st.src_rel = rel;
    g_st.src_transp = transp;
    pthread_mutex_unlock(&g_mu);
    return real_SetColorSource
        ? real_SetColorSource(engine, addr, stride, fmt, rot, width, rel, transp, transp_color)
        : 0;
}

int gco2D_SetSource(void *engine, const gcsRECT *rect) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    if (rect) {
        g_st.src_rect = *rect;
        g_st.has_src_rect = 1;
    } else {
        g_st.has_src_rect = 0;
    }
    pthread_mutex_unlock(&g_mu);
    return real_SetSource ? real_SetSource(engine, rect) : 0;
}

int gco2D_SetClipping(void *engine, const gcsRECT *rect) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    if (rect) {
        g_st.clip_rect = *rect;
        g_st.has_clip = 1;
    } else {
        g_st.has_clip = 0;
    }
    pthread_mutex_unlock(&g_mu);
    return real_SetClipping ? real_SetClipping(engine, rect) : 0;
}

int gco2D_DisableAlphaBlend(void *engine) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    g_st.blend_enable = 0;
    g_st.global_alpha = 255u;
    g_st.premul_src_in_shader = 0;
    pthread_mutex_unlock(&g_mu);
    return real_DisableAlphaBlend ? real_DisableAlphaBlend(engine) : 0;
}

int gco2D_EnableAlphaBlendAdvanced(void *engine, int src_alpha_mode, int dst_alpha_mode,
                                   int src_global_alpha_mode, int dst_global_alpha_mode,
                                   int src_factor_mode, int dst_factor_mode) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    g_st.blend_enable = 1;
    g_st.src_alpha_mode = src_alpha_mode;
    g_st.src_global_alpha_mode = src_global_alpha_mode;
    g_st.src_factor_mode = src_factor_mode;
    g_st.dst_factor_mode = dst_factor_mode;
    pthread_mutex_unlock(&g_mu);
    return real_EnableAlphaBlendAdvanced
        ? real_EnableAlphaBlendAdvanced(engine, src_alpha_mode, dst_alpha_mode,
                                        src_global_alpha_mode, dst_global_alpha_mode,
                                        src_factor_mode, dst_factor_mode)
        : 0;
}

int gco2D_SetSourceGlobalColorAdvanced(void *engine, uint32_t color32) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    g_st.global_alpha = (color32 >> 24) & 0xFFu;
    pthread_mutex_unlock(&g_mu);
    /* Always forward so real_Blit fallback stays synchronized; suppress NOT_SUPPORTED spam. */
    int rc = real_SetSourceGlobalColorAdvanced ? real_SetSourceGlobalColorAdvanced(engine, color32) : 0;
    return g_disabled ? rc : 0;
}

int gco2D_SetPixelMultiplyModeAdvanced(void *engine, int src_premul, int dst_premul,
                                       int global_mode, int dst_demul) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    g_st.premul_src_in_shader = (src_premul == GCV_COLOR_MULT_SRC_ALPHA);
    pthread_mutex_unlock(&g_mu);
    int rc = real_SetPixelMultiplyModeAdvanced
        ? real_SetPixelMultiplyModeAdvanced(engine, src_premul, dst_premul, global_mode, dst_demul)
        : 0;
    return g_disabled ? rc : 0;
}

int gco2D_Blit(void *engine, uint32_t rect_count, const gcsRECT *dst_rects,
               uint8_t fg_rop, uint8_t bg_rop, int dst_fmt) {
    resolve_reals();
    pthread_mutex_lock(&g_mu);
    Viv2dState st = g_st;
    unsigned dbg_n = 0;
    if (g_debug && g_dbg_calls < 20) dbg_n = ++g_dbg_calls;
    pthread_mutex_unlock(&g_mu);

    if (dbg_n > 0) {
        const gcsRECT r = (dst_rects && rect_count > 0) ? dst_rects[0] : (gcsRECT){0, 0, 0, 0};
        fprintf(stderr,
                "CMU_VIV2D_BLIT #%u rc=%u rop=%02x/%02x sfmt=%d dfmt=%d blend=%d sf=%d df=%d gam=%d ga=%u premul=%d "
                "saddr=%08x sstr=%u daddr=%08x dstr=%u srect=(%d,%d,%d,%d) drect=(%d,%d,%d,%d) clip=(%d,%d,%d,%d)\n",
                dbg_n, rect_count, fg_rop, bg_rop, st.src_fmt, dst_fmt,
                st.blend_enable, st.src_factor_mode, st.dst_factor_mode, st.src_global_alpha_mode,
                st.global_alpha, st.premul_src_in_shader,
                st.src_addr, st.src_stride, st.dst_addr, st.dst_stride,
                st.src_rect.left, st.src_rect.top, st.src_rect.right, st.src_rect.bottom,
                r.left, r.top, r.right, r.bottom,
                st.clip_rect.left, st.clip_rect.top, st.clip_rect.right, st.clip_rect.bottom);
    }

    int s_bgra = 0, s_alpha = 0, d_bgra = 0, d_alpha = 0;
    int blend_supported = 1;
    if (st.blend_enable) {
        if (st.src_global_alpha_mode != GCV_GLOBAL_ALPHA_OFF &&
            st.src_global_alpha_mode != GCV_GLOBAL_ALPHA_ON &&
            st.src_global_alpha_mode != GCV_GLOBAL_ALPHA_SCALE) {
            blend_supported = 0;
        }
        if ((st.src_factor_mode != GCV_BLEND_ONE && st.src_factor_mode != GCV_BLEND_STRAIGHT) ||
            st.dst_factor_mode != GCV_BLEND_INVERSED) {
            blend_supported = 0;
        }
    }

    if (g_disabled || !dst_rects || rect_count == 0 ||
        fg_rop != 0xCC || bg_rop != 0xCC ||
        st.src_rot != 0 || st.dst_rot != 0 ||
        st.src_rel != 0 || st.src_transp != 0 ||
        st.src_addr < 0x10000000u || st.dst_addr < 0x10000000u ||
        st.src_addr == st.dst_addr ||
        st.src_stride == 0 || st.dst_stride == 0 ||
        (st.src_stride & 3u) != 0 || (st.dst_stride & 3u) != 0 ||
        !fmt_is_32bpp(st.src_fmt, &s_bgra, &s_alpha) ||
        !fmt_is_32bpp(dst_fmt, &d_bgra, &d_alpha) ||
        s_bgra != d_bgra ||
        !blend_supported) {
        return real_Blit ? real_Blit(engine, rect_count, dst_rects, fg_rop, bg_rop, dst_fmt) : 0;
    }

    const uint8_t *src_base = (const uint8_t *)(uintptr_t)st.src_addr;
    uint8_t *dst_base = (uint8_t *)(uintptr_t)st.dst_addr;
    const int dst_max_x = (int)(st.dst_stride / 4u);
    const int src_max_x = (int)(st.src_stride / 4u);
    const int sx_origin = st.has_src_rect ? st.src_rect.left : 0;
    const int sy_origin = st.has_src_rect ? st.src_rect.top : 0;
    const int ga_mode = st.blend_enable ? st.src_global_alpha_mode : GCV_GLOBAL_ALPHA_OFF;
    const uint32_t ga = (ga_mode != GCV_GLOBAL_ALPHA_OFF) ? st.global_alpha : 255u;

    for (uint32_t i = 0; i < rect_count; i++) {
        int dx0 = dst_rects[i].left;
        int dy0 = dst_rects[i].top;
        int dx1 = dst_rects[i].right;
        int dy1 = dst_rects[i].bottom;
        int sx0 = sx_origin;
        int sy0 = sy_origin;

        if (st.has_clip) {
            if (dx0 < st.clip_rect.left) {
                sx0 += (st.clip_rect.left - dx0);
                dx0 = st.clip_rect.left;
            }
            if (dy0 < st.clip_rect.top) {
                sy0 += (st.clip_rect.top - dy0);
                dy0 = st.clip_rect.top;
            }
            if (dx1 > st.clip_rect.right) dx1 = st.clip_rect.right;
            if (dy1 > st.clip_rect.bottom) dy1 = st.clip_rect.bottom;
        }
        if (dx0 < 0) { sx0 -= dx0; dx0 = 0; }
        if (dy0 < 0) { sy0 -= dy0; dy0 = 0; }
        if (sx0 < 0) { dx0 -= sx0; sx0 = 0; }
        if (sy0 < 0) { dy0 -= sy0; sy0 = 0; }
        if (dx1 > dst_max_x) dx1 = dst_max_x;

        int w = dx1 - dx0;
        if (sx0 + w > src_max_x) w = src_max_x - sx0;
        int h = dy1 - dy0;
        if (w <= 0 || h <= 0) continue;

        /* Native host-CPU blit offload via cmu-host-blit-v1 MMIO doorbell */
        if (g_hb_mmio && ((uintptr_t)dst_base & 3u) == 0 && ((uintptr_t)src_base & 3u) == 0) {
            size_t d_start = (size_t)dy0 * st.dst_stride + (size_t)dx0 * 4u;
            size_t d_span  = (size_t)(h - 1) * st.dst_stride + (size_t)w * 4u;
            size_t s_start = (size_t)sy0 * st.src_stride + (size_t)sx0 * 4u;
            size_t s_span  = (size_t)(h - 1) * st.src_stride + (size_t)w * 4u;
            hb_touch_pages(dst_base + d_start, d_span, 1);
            hb_touch_pages(src_base + s_start, s_span, 0);
            CmuHbCmd cmd;
            memset(&cmd, 0, sizeof(cmd));
            cmd.op = 2u; /* CMU_HB_OP_BLIT_2D */
            cmd.flags = (s_alpha ? 1u : 0u) |
                        (d_alpha ? 2u : 0u) |
                        (st.blend_enable ? 4u : 0u) |
                        (((st.src_factor_mode == GCV_BLEND_STRAIGHT) || st.premul_src_in_shader) ? 8u : 0u);
            cmd.dst_va = st.dst_addr;
            cmd.dst_stride = st.dst_stride;
            cmd.src_va = st.src_addr;
            cmd.src_stride = st.src_stride;
            cmd.dst_x0 = dx0;
            cmd.dst_y0 = dy0;
            cmd.w = w;
            cmd.h = h;
            cmd.p0 = sx0;
            cmd.p1 = sy0;
            cmd.p2 = (int32_t)ga;
            cmd.p3 = (int32_t)ga_mode;
            __sync_synchronize();
            g_hb_mmio[1] = (uint32_t)(uintptr_t)&cmd;
            __sync_synchronize();
            if (cmd.status == 1u) continue;
        }

        /* Fast opaque copy when blend disabled or opaque source with full global alpha */
        int opaque_copy = (!st.blend_enable) ||
                          ((!s_alpha || ga_mode == GCV_GLOBAL_ALPHA_ON) && ga == 255u);

        if (opaque_copy) {
            if (s_alpha && d_alpha) {
                for (int y = 0; y < h; y++) {
                    uint8_t *drow = dst_base + (size_t)(dy0 + y) * st.dst_stride + (size_t)dx0 * 4u;
                    const uint8_t *srow = src_base + (size_t)(sy0 + y) * st.src_stride + (size_t)sx0 * 4u;
                    memcpy(drow, srow, (size_t)w * 4u);
                }
            } else {
                for (int y = 0; y < h; y++) {
                    uint32_t *drow = (uint32_t *)(dst_base + (size_t)(dy0 + y) * st.dst_stride) + dx0;
                    const uint32_t *srow = (const uint32_t *)(src_base + (size_t)(sy0 + y) * st.src_stride) + sx0;
                    for (int x = 0; x < w; x++) drow[x] = srow[x] | 0xFF000000u;
                }
            }
            continue;
        }

        if (ga == 0u) continue;

        /* Pure-integer SRC_OVER alpha blend (handles premul/straight alpha + ON/SCALE global alpha) */
        const int is_straight_src = (st.src_factor_mode == GCV_BLEND_STRAIGHT) || st.premul_src_in_shader;
        for (int y = 0; y < h; y++) {
            uint32_t *drow = (uint32_t *)(dst_base + (size_t)(dy0 + y) * st.dst_stride) + dx0;
            const uint32_t *srow = (const uint32_t *)(src_base + (size_t)(sy0 + y) * st.src_stride) + sx0;
            for (int x = 0; x < w; x++) {
                uint32_t sp = srow[x];
                uint32_t sa;
                if (ga_mode == GCV_GLOBAL_ALPHA_ON) {
                    sa = ga;
                } else {
                    sa = s_alpha ? ((sp >> 24) & 0xFFu) : 255u;
                    if (ga_mode == GCV_GLOBAL_ALPHA_SCALE && ga < 255u) {
                        sa = CMU_DIV255(sa * ga);
                    }
                }
                if (sa == 0u) continue;
                if (sa == 255u && ga == 255u) {
                    drow[x] = (s_alpha && d_alpha) ? sp : (sp | 0xFF000000u);
                    continue;
                }
                uint32_t sb = sp & 0xFFu;
                uint32_t sg = (sp >> 8) & 0xFFu;
                uint32_t sr = (sp >> 16) & 0xFFu;
                if (is_straight_src) {
                    sr = CMU_DIV255(sr * sa);
                    sg = CMU_DIV255(sg * sa);
                    sb = CMU_DIV255(sb * sa);
                } else if (ga < 255u) {
                    sr = CMU_DIV255(sr * ga);
                    sg = CMU_DIV255(sg * ga);
                    sb = CMU_DIV255(sb * ga);
                }
                uint32_t dp = drow[x];
                uint32_t inv_a = 255u - sa;
                uint32_t ob = sb + CMU_DIV255((dp & 0xFFu) * inv_a);
                uint32_t og = sg + CMU_DIV255(((dp >> 8) & 0xFFu) * inv_a);
                uint32_t or_ = sr + CMU_DIV255(((dp >> 16) & 0xFFu) * inv_a);
                uint32_t oa = d_alpha ? (sa + CMU_DIV255(((dp >> 24) & 0xFFu) * inv_a)) : 255u;
                if (ob > 255u) ob = 255u;
                if (og > 255u) og = 255u;
                if (or_ > 255u) or_ = 255u;
                if (oa > 255u) oa = 255u;
                drow[x] = ob | (og << 8) | (or_ << 16) | (oa << 24);
            }
        }
    }
    return 0;
}
