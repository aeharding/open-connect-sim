/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * cmu-host-blit-v1: native host-CPU 2D/quad accelerator device for
 * open-connect-sim. Offloads pixel-heavy 2D blits, solid fills, and Softpipe
 * 2D/glyph quads out of ARMv7 TCG directly onto host RAM.
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/cpu.h"
#include "hw/core/sysbus.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "host_blit.qemu.h"

#define CMU_HB_MAX_PAGES 2048u /* 8 MiB per surface */
#define CMU_HB_DIV255(x) (((x) + 128u + (((x) + 128u) >> 8)) >> 8)

typedef struct HbPage {
    uint8_t *host;
    MemoryRegion *mr;
    hwaddr xlat;
} HbPage;

typedef struct HbSurface {
    HbPage pages[CMU_HB_MAX_PAGES];
    uint32_t base_va_page;
    uint32_t npages;
    uint32_t start_off; /* byte offset of va_start within base_va_page */
    uint32_t total_len;
} HbSurface;

typedef struct CmuHostBlitState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t ops_count;
    /* Heap-resident scratch tables (avoids ~96 KiB stack frames on WASM pthreads). */
    HbSurface dst_surf;
    HbSurface src_surf;
} CmuHostBlitState;

#define CMU_HOST_BLIT(o) OBJECT_CHECK(CmuHostBlitState, (o), TYPE_CMU_HOST_BLIT)

static bool hb_map_surface(CPUState *cs, uint32_t va_start, uint32_t total_len,
                           bool is_write, HbSurface *surf)
{
    if (total_len == 0 || va_start < 0x1000u) {
        return false;
    }
    uint64_t va_end = (uint64_t)va_start + (uint64_t)total_len;
    if (va_end > 0x100000000ULL) {
        return false;
    }
    uint32_t first_page = va_start & ~0xFFFu;
    uint32_t last_page = (uint32_t)((va_end - 1u) & ~0xFFFULL);
    uint32_t npages = ((last_page - first_page) >> 12) + 1u;
    if (npages == 0 || npages > CMU_HB_MAX_PAGES) {
        return false;
    }
    surf->base_va_page = first_page;
    surf->npages = npages;
    surf->start_off = va_start - first_page;
    surf->total_len = total_len;

    for (uint32_t i = 0; i < npages; i++) {
        MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
        vaddr pg_va = (vaddr)first_page + ((vaddr)i << 12);
        hwaddr pa = cpu_get_phys_page_attrs_debug(cs, pg_va, &attrs);
        if (pa == (hwaddr)-1) {
            return false;
        }
        hwaddr xlat = 0;
        hwaddr plen = 4096;
        MemoryRegion *mr = address_space_translate(cs->as, pa, &xlat, &plen,
                                                   is_write, attrs);
        if (!mr || plen < 4096 || !memory_region_is_ram(mr) ||
            memory_region_is_romd(mr) || (is_write && memory_region_is_rom(mr))) {
            return false;
        }
        void *ptr = qemu_map_ram_ptr(mr->ram_block, xlat);
        if (!ptr) {
            return false;
        }
        surf->pages[i].host = (uint8_t *)ptr;
        surf->pages[i].mr = mr;
        surf->pages[i].xlat = xlat;
    }
    return true;
}

static void hb_mark_dirty(const HbSurface *surf)
{
    for (uint32_t i = 0; i < surf->npages; i++) {
        memory_region_set_dirty(surf->pages[i].mr, surf->pages[i].xlat, 4096);
    }
}

static inline uint32_t hb_read_u32(const HbSurface *s, uint32_t off)
{
    const uint8_t *p = s->pages[off >> 12].host + (off & 0xFFFu);
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint8_t hb_read_u8(const HbSurface *s, uint32_t off)
{
    return s->pages[off >> 12].host[off & 0xFFFu];
}

static bool hb_exec_fill(CmuHostBlitState *s, CPUState *cs, const CmuHostBlitCmd *cmd)
{
    if (cmd->dst_x0 < 0 || cmd->dst_y0 < 0 || cmd->w <= 0 || cmd->h <= 0 ||
        cmd->w > 4096 || cmd->h > 4096 ||
        (cmd->dst_va & 3u) != 0 || (cmd->dst_stride & 3u) != 0 ||
        (uint64_t)(cmd->dst_x0 + cmd->w) * 4u > cmd->dst_stride) {
        return false;
    }
    uint64_t start_off = (uint64_t)cmd->dst_y0 * cmd->dst_stride + (uint64_t)cmd->dst_x0 * 4u;
    uint64_t span = (uint64_t)(cmd->h - 1) * cmd->dst_stride + (uint64_t)cmd->w * 4u;
    if (start_off + span > 0x80000000ULL) {
        return false;
    }
    HbSurface *dst = &s->dst_surf;
    if (!hb_map_surface(cs, cmd->dst_va + (uint32_t)start_off, (uint32_t)span, true, dst)) {
        return false;
    }
    const uint32_t pix = (uint32_t)cmd->p0;
    const uint32_t row_bytes = (uint32_t)cmd->w * 4u;
    for (int32_t y = 0; y < cmd->h; y++) {
        uint32_t off = dst->start_off + (uint32_t)y * cmd->dst_stride;
        uint32_t rem = row_bytes;
        while (rem > 0) {
            uint32_t pg = off >> 12;
            uint32_t po = off & 0xFFFu;
            uint32_t chunk = 4096u - po;
            if (chunk > rem) chunk = rem;
            uint8_t *p = dst->pages[pg].host + po;
            if (pix == 0u) {
                memset(p, 0, chunk);
            } else {
                uint32_t *p32 = (uint32_t *)p;
                uint32_t n = chunk >> 2;
                for (uint32_t i = 0; i < n; i++) p32[i] = pix;
            }
            off += chunk;
            rem -= chunk;
        }
    }
    hb_mark_dirty(dst);
    return true;
}

static bool hb_exec_blit_2d(CmuHostBlitState *s, CPUState *cs, const CmuHostBlitCmd *cmd)
{
    const int32_t sx0 = cmd->p0;
    const int32_t sy0 = cmd->p1;
    const uint32_t ga = (uint32_t)cmd->p2 & 0xFFu;
    const uint32_t ga_mode = (uint32_t)cmd->p3;

    if (cmd->dst_x0 < 0 || cmd->dst_y0 < 0 || sx0 < 0 || sy0 < 0 ||
        cmd->w <= 0 || cmd->h <= 0 || cmd->w > 4096 || cmd->h > 4096 ||
        (cmd->dst_va & 3u) != 0 || (cmd->src_va & 3u) != 0 ||
        (cmd->dst_stride & 3u) != 0 || (cmd->src_stride & 3u) != 0 ||
        cmd->dst_va == cmd->src_va ||
        (uint64_t)(cmd->dst_x0 + cmd->w) * 4u > cmd->dst_stride ||
        (uint64_t)(sx0 + cmd->w) * 4u > cmd->src_stride) {
        return false;
    }

    const uint64_t d_start = (uint64_t)cmd->dst_y0 * cmd->dst_stride + (uint64_t)cmd->dst_x0 * 4u;
    const uint64_t d_span  = (uint64_t)(cmd->h - 1) * cmd->dst_stride + (uint64_t)cmd->w * 4u;
    const uint64_t s_start = (uint64_t)sy0 * cmd->src_stride + (uint64_t)sx0 * 4u;
    const uint64_t s_span  = (uint64_t)(cmd->h - 1) * cmd->src_stride + (uint64_t)cmd->w * 4u;

    HbSurface *dst = &s->dst_surf;
    HbSurface *src = &s->src_surf;
    if (!hb_map_surface(cs, cmd->dst_va + (uint32_t)d_start, (uint32_t)d_span, true, dst) ||
        !hb_map_surface(cs, cmd->src_va + (uint32_t)s_start, (uint32_t)s_span, false, src)) {
        return false;
    }

    const bool s_alpha = (cmd->flags & CMU_HB_BLIT_S_ALPHA) != 0;
    const bool d_alpha = (cmd->flags & CMU_HB_BLIT_D_ALPHA) != 0;
    const bool blend   = (cmd->flags & CMU_HB_BLIT_BLEND) != 0;
    const bool is_straight = (cmd->flags & CMU_HB_BLIT_STRAIGHT) != 0;
    const bool opaque_copy = (!blend) || ((!s_alpha || ga_mode == 1u) && ga == 255u);

    if (opaque_copy) {
        const uint32_t row_bytes = (uint32_t)cmd->w * 4u;
        for (int32_t y = 0; y < cmd->h; y++) {
            uint32_t doff = dst->start_off + (uint32_t)y * cmd->dst_stride;
            uint32_t soff = src->start_off + (uint32_t)y * cmd->src_stride;
            uint32_t rem = row_bytes;
            while (rem > 0) {
                uint32_t dpo = doff & 0xFFFu;
                uint32_t spo = soff & 0xFFFu;
                uint32_t chunk = rem;
                if (4096u - dpo < chunk) chunk = 4096u - dpo;
                if (4096u - spo < chunk) chunk = 4096u - spo;
                uint8_t *dp = dst->pages[doff >> 12].host + dpo;
                const uint8_t *sp = src->pages[soff >> 12].host + spo;
                if (s_alpha && d_alpha) {
                    memcpy(dp, sp, chunk);
                } else {
                    uint32_t *d32 = (uint32_t *)dp;
                    const uint32_t *s32 = (const uint32_t *)sp;
                    uint32_t n = chunk >> 2;
                    for (uint32_t i = 0; i < n; i++) {
                        d32[i] = s32[i] | 0xFF000000u;
                    }
                }
                doff += chunk;
                soff += chunk;
                rem -= chunk;
            }
        }
        hb_mark_dirty(dst);
        return true;
    }

    if (ga == 0u) {
        return true;
    }

    for (int32_t y = 0; y < cmd->h; y++) {
        uint32_t doff = dst->start_off + (uint32_t)y * cmd->dst_stride;
        uint32_t soff = src->start_off + (uint32_t)y * cmd->src_stride;
        uint32_t rem = (uint32_t)cmd->w;
        while (rem > 0) {
            uint32_t dpo = doff & 0xFFFu;
            uint32_t spo = soff & 0xFFFu;
            uint32_t n = rem;
            uint32_t dn = (4096u - dpo) >> 2;
            uint32_t sn = (4096u - spo) >> 2;
            if (dn < n) n = dn;
            if (sn < n) n = sn;
            uint32_t *drow = (uint32_t *)(dst->pages[doff >> 12].host + dpo);
            const uint32_t *srow = (const uint32_t *)(src->pages[soff >> 12].host + spo);
            for (uint32_t x = 0; x < n; x++) {
                uint32_t sp = srow[x];
                uint32_t sa;
                if (ga_mode == 1u) {
                    sa = ga;
                } else {
                    sa = s_alpha ? ((sp >> 24) & 0xFFu) : 255u;
                    if (ga_mode == 2u && ga < 255u) {
                        sa = CMU_HB_DIV255(sa * ga);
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
                if (is_straight) {
                    sr = CMU_HB_DIV255(sr * sa);
                    sg = CMU_HB_DIV255(sg * sa);
                    sb = CMU_HB_DIV255(sb * sa);
                } else if (ga < 255u) {
                    sr = CMU_HB_DIV255(sr * ga);
                    sg = CMU_HB_DIV255(sg * ga);
                    sb = CMU_HB_DIV255(sb * ga);
                }
                uint32_t dp = drow[x];
                uint32_t inv_a = 255u - sa;
                uint32_t ob = sb + CMU_HB_DIV255((dp & 0xFFu) * inv_a);
                uint32_t og = sg + CMU_HB_DIV255(((dp >> 8) & 0xFFu) * inv_a);
                uint32_t or_ = sr + CMU_HB_DIV255(((dp >> 16) & 0xFFu) * inv_a);
                uint32_t oa = d_alpha ? (sa + CMU_HB_DIV255(((dp >> 24) & 0xFFu) * inv_a)) : 255u;
                if (ob > 255u) ob = 255u;
                if (og > 255u) og = 255u;
                if (or_ > 255u) or_ = 255u;
                if (oa > 255u) oa = 255u;
                drow[x] = ob | (og << 8) | (or_ << 16) | (oa << 24);
            }
            doff += n * 4u;
            soff += n * 4u;
            rem -= n;
        }
    }
    hb_mark_dirty(dst);
    return true;
}

static bool hb_exec_quad_2d(CmuHostBlitState *s, CPUState *cs, const CmuHostBlitCmd *cmd)
{
    const int32_t tex_w = (int32_t)((uint32_t)cmd->p0 & 0xFFFFu);
    const int32_t tex_h = (int32_t)(((uint32_t)cmd->p0 >> 16) & 0xFFFFu);
    const int32_t u0_fp = cmd->p1;
    const int32_t v0_fp = cmd->p2;
    const int32_t u_step = cmd->p3;
    const int32_t v_step = cmd->p4;
    const uint32_t cr   = cmd->p5 & 0xFFu;
    const uint32_t cg   = (cmd->p5 >> 8) & 0xFFu;
    const uint32_t cb_c = (cmd->p5 >> 16) & 0xFFu;
    const uint32_t ca   = (cmd->p5 >> 24) & 0xFFu;

    const bool dp4_mode   = (cmd->flags & CMU_HB_QUAD_MODE_DP4) != 0;
    const bool src_bgra   = (cmd->flags & CMU_HB_QUAD_SRC_BGRA) != 0;
    const bool dst_bgra   = (cmd->flags & CMU_HB_QUAD_DST_BGRA) != 0;
    const bool src_opaque = (cmd->flags & CMU_HB_QUAD_SRC_OPAQUE) != 0;
    const bool dst_opaque = (cmd->flags & CMU_HB_QUAD_DST_OPAQUE) != 0;
    const bool src_1byte  = (cmd->flags & CMU_HB_QUAD_SRC_1BYTE) != 0;
    const bool unit_color = (cmd->flags & CMU_HB_QUAD_UNIT_COLOR) != 0;
    const uint32_t blend_mode = (cmd->flags & CMU_HB_QUAD_BLEND_MASK) >> CMU_HB_QUAD_BLEND_SHIFT;
    const uint32_t src_bpp = src_1byte ? 1u : 4u;

    if (cmd->dst_x0 < 0 || cmd->dst_y0 < 0 || cmd->w <= 0 || cmd->h <= 0 ||
        cmd->w > 4096 || cmd->h > 4096 || tex_w <= 0 || tex_h <= 0 ||
        (cmd->dst_va & 3u) != 0 || (cmd->dst_stride & 3u) != 0 ||
        (!src_1byte && ((cmd->src_va & 3u) != 0 || (cmd->src_stride & 3u) != 0)) ||
        (uint64_t)(cmd->dst_x0 + cmd->w) * 4u > cmd->dst_stride ||
        (uint64_t)tex_w * src_bpp > cmd->src_stride) {
        return false;
    }

    const uint64_t d_start = (uint64_t)cmd->dst_y0 * cmd->dst_stride + (uint64_t)cmd->dst_x0 * 4u;
    const uint64_t d_span  = (uint64_t)(cmd->h - 1) * cmd->dst_stride + (uint64_t)cmd->w * 4u;
    const uint64_t s_span  = (uint64_t)(tex_h - 1) * cmd->src_stride + (uint64_t)tex_w * src_bpp;

    HbSurface *dst = &s->dst_surf;
    HbSurface *src = &s->src_surf;
    if (!hb_map_surface(cs, cmd->dst_va + (uint32_t)d_start, (uint32_t)d_span, true, dst) ||
        !hb_map_surface(cs, cmd->src_va, (uint32_t)s_span, false, src)) {
        return false;
    }

    const uint32_t dp_w0 = cmd->p6 & 0xFFu;
    const uint32_t dp_w1 = (cmd->p6 >> 8) & 0xFFu;
    const uint32_t dp_w2 = (cmd->p6 >> 16) & 0xFFu;
    const uint32_t dp_w3 = (cmd->p6 >> 24) & 0xFFu;
    const uint32_t byte_w = dp_w0;
    const uint32_t byte_bias = dp_w1;

    int32_t v_fp = v0_fp;
    for (int32_t y = 0; y < cmd->h; y++, v_fp += v_step) {
        int32_t sy = v_fp >> 16;
        if (sy < 0) sy = 0;
        else if (sy >= tex_h) sy = tex_h - 1;
        const uint32_t srow_off = src->start_off + (uint32_t)sy * cmd->src_stride;
        uint32_t doff = dst->start_off + (uint32_t)y * cmd->dst_stride;
        int32_t u_fp = u0_fp;
        uint32_t rem = (uint32_t)cmd->w;

        while (rem > 0) {
            uint32_t dpo = doff & 0xFFFu;
            uint32_t n = (4096u - dpo) >> 2;
            if (n > rem) n = rem;
            uint32_t *drow = (uint32_t *)(dst->pages[doff >> 12].host + dpo);

            for (uint32_t x = 0; x < n; x++, u_fp += u_step) {
                int32_t sx = u_fp >> 16;
                if (sx < 0) sx = 0;
                else if (sx >= tex_w) sx = tex_w - 1;

                uint32_t sr, sg, sb, sa;
                if (dp4_mode) {
                    uint32_t mask;
                    if (src_1byte) {
                        uint32_t bv = hb_read_u8(src, srow_off + (uint32_t)sx);
                        mask = CMU_HB_DIV255(bv * byte_w + byte_bias * 255u);
                    } else {
                        uint32_t spix = hb_read_u32(src, srow_off + (uint32_t)sx * 4u);
                        uint32_t tr = src_bgra ? ((spix >> 16) & 0xFFu) : (spix & 0xFFu);
                        uint32_t tg = (spix >> 8) & 0xFFu;
                        uint32_t tb = src_bgra ? (spix & 0xFFu) : ((spix >> 16) & 0xFFu);
                        uint32_t ta = src_opaque ? 255u : ((spix >> 24) & 0xFFu);
                        mask = CMU_HB_DIV255(tr * dp_w0 + tg * dp_w1 + tb * dp_w2 + ta * dp_w3);
                    }
                    if (mask > 255u) mask = 255u;
                    if (mask == 0u && blend_mode != 0u) continue;
                    sr = CMU_HB_DIV255(cr * mask);
                    sg = CMU_HB_DIV255(cg * mask);
                    sb = CMU_HB_DIV255(cb_c * mask);
                    sa = CMU_HB_DIV255(ca * mask);
                } else {
                    uint32_t spix = hb_read_u32(src, srow_off + (uint32_t)sx * 4u);
                    sr = src_bgra ? ((spix >> 16) & 0xFFu) : (spix & 0xFFu);
                    sg = (spix >> 8) & 0xFFu;
                    sb = src_bgra ? (spix & 0xFFu) : ((spix >> 16) & 0xFFu);
                    sa = src_opaque ? 255u : ((spix >> 24) & 0xFFu);
                    if (!unit_color) {
                        sr = CMU_HB_DIV255(sr * cr);
                        sg = CMU_HB_DIV255(sg * cg);
                        sb = CMU_HB_DIV255(sb * cb_c);
                        sa = CMU_HB_DIV255(sa * ca);
                    }
                }

                if (blend_mode != 0u) {
                    if (sa == 0u && blend_mode >= 2u) continue;
                    if (sa == 0u && blend_mode == 1u && sr == 0u && sg == 0u && sb == 0u) continue;
                    if (sa < 255u) {
                        uint32_t dpix = drow[x];
                        uint32_t dr = dst_bgra ? ((dpix >> 16) & 0xFFu) : (dpix & 0xFFu);
                        uint32_t dg = (dpix >> 8) & 0xFFu;
                        uint32_t db = dst_bgra ? (dpix & 0xFFu) : ((dpix >> 16) & 0xFFu);
                        uint32_t da = dst_opaque ? 255u : ((dpix >> 24) & 0xFFu);
                        uint32_t inv_a = 255u - sa;
                        if (blend_mode == 1u) {
                            sr += CMU_HB_DIV255(dr * inv_a); if (sr > 255u) sr = 255u;
                            sg += CMU_HB_DIV255(dg * inv_a); if (sg > 255u) sg = 255u;
                            sb += CMU_HB_DIV255(db * inv_a); if (sb > 255u) sb = 255u;
                            sa += CMU_HB_DIV255(da * inv_a); if (sa > 255u) sa = 255u;
                        } else {
                            sr = CMU_HB_DIV255(sr * sa + dr * inv_a);
                            sg = CMU_HB_DIV255(sg * sa + dg * inv_a);
                            sb = CMU_HB_DIV255(sb * sa + db * inv_a);
                            sa = (blend_mode == 3u)
                                ? CMU_HB_DIV255(sa * sa + da * inv_a)
                                : (sa + CMU_HB_DIV255(da * inv_a));
                            if (sa > 255u) sa = 255u;
                        }
                    }
                }
                if (dst_opaque) sa = 255u;
                drow[x] = dst_bgra
                    ? (sb | (sg << 8) | (sr << 16) | (sa << 24))
                    : (sr | (sg << 8) | (sb << 16) | (sa << 24));
            }
            doff += n * 4u;
            rem -= n;
        }
    }
    hb_mark_dirty(dst);
    return true;
}

static bool hb_exec_memcpy(CmuHostBlitState *s, CPUState *cs, const CmuHostBlitCmd *cmd)
{
    const uint32_t n = (uint32_t)cmd->w;
    if (n == 0 || n > (CMU_HB_MAX_PAGES - 1u) * 4096u) {
        return false;
    }
    /* Reject overlapping ranges (guest falls back to memmove). */
    uint64_t d0 = cmd->dst_va, d1 = d0 + n;
    uint64_t s0 = cmd->src_va, s1 = s0 + n;
    if (d0 < s1 && s0 < d1) {
        return false;
    }
    HbSurface *dst = &s->dst_surf;
    HbSurface *src = &s->src_surf;
    if (!hb_map_surface(cs, cmd->dst_va, n, true, dst) ||
        !hb_map_surface(cs, cmd->src_va, n, false, src)) {
        return false;
    }
    uint32_t doff = dst->start_off;
    uint32_t soff = src->start_off;
    uint32_t rem = n;
    while (rem > 0) {
        uint32_t dpo = doff & 0xFFFu;
        uint32_t spo = soff & 0xFFFu;
        uint32_t chunk = rem;
        if (4096u - dpo < chunk) chunk = 4096u - dpo;
        if (4096u - spo < chunk) chunk = 4096u - spo;
        memcpy(dst->pages[doff >> 12].host + dpo,
               src->pages[soff >> 12].host + spo,
               chunk);
        doff += chunk;
        soff += chunk;
        rem -= chunk;
    }
    hb_mark_dirty(dst);
    return true;
}

static bool hb_exec_memset(CmuHostBlitState *s, CPUState *cs, const CmuHostBlitCmd *cmd)
{
    const uint32_t n = (uint32_t)cmd->w;
    if (n == 0 || n > (CMU_HB_MAX_PAGES - 1u) * 4096u) {
        return false;
    }
    HbSurface *dst = &s->dst_surf;
    if (!hb_map_surface(cs, cmd->dst_va, n, true, dst)) {
        return false;
    }
    const int byte_val = cmd->p0 & 0xFF;
    uint32_t doff = dst->start_off;
    uint32_t rem = n;
    while (rem > 0) {
        uint32_t dpo = doff & 0xFFFu;
        uint32_t chunk = rem;
        if (4096u - dpo < chunk) chunk = 4096u - dpo;
        memset(dst->pages[doff >> 12].host + dpo, byte_val, chunk);
        doff += chunk;
        rem -= chunk;
    }
    hb_mark_dirty(dst);
    return true;
}

static uint64_t host_blit_read(void *opaque, hwaddr offset, unsigned size)
{
    CmuHostBlitState *s = opaque;
    if (size != 4) return 0;
    if (offset == CMU_HB_REG_MAGIC) return CMU_HB_MAGIC;
    if (offset == CMU_HB_REG_COUNT) return s->ops_count;
    return 0;
}

static void host_blit_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    CmuHostBlitState *s = opaque;
    if (size != 4 || offset != CMU_HB_REG_SUBMIT) {
        return;
    }
    CPUState *cs = current_cpu;
    if (!cs) {
        return;
    }
    vaddr cmd_va = (vaddr)(uint32_t)value;
    CmuHostBlitCmd cmd;
    if (cpu_memory_rw_debug(cs, cmd_va, &cmd, sizeof(cmd), false) != 0) {
        return;
    }
    bool ok = false;
    switch (cmd.op) {
    case CMU_HB_OP_FILL:
        ok = hb_exec_fill(s, cs, &cmd);
        break;
    case CMU_HB_OP_BLIT_2D:
        ok = hb_exec_blit_2d(s, cs, &cmd);
        break;
    case CMU_HB_OP_QUAD_2D:
        ok = hb_exec_quad_2d(s, cs, &cmd);
        break;
    case CMU_HB_OP_MEMCPY:
        ok = hb_exec_memcpy(s, cs, &cmd);
        break;
    case CMU_HB_OP_MEMSET:
        ok = hb_exec_memset(s, cs, &cmd);
        break;
    default:
        break;
    }
    if (ok) {
        s->ops_count++;
        uint32_t done = 1u;
        cpu_memory_rw_debug(cs, cmd_va, &done, sizeof(done), true);
    }
}

static const MemoryRegionOps host_blit_ops = {
    .read = host_blit_read,
    .write = host_blit_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void host_blit_realize(DeviceState *dev, Error **errp)
{
    CmuHostBlitState *s = CMU_HOST_BLIT(dev);
    (void)errp;
    memory_region_init_io(&s->mmio, OBJECT(dev), &host_blit_ops, s,
                          TYPE_CMU_HOST_BLIT, CMU_HOST_BLIT_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
}

static void host_blit_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    (void)data;
    dc->realize = host_blit_realize;
    dc->desc = "CMU host-native 2D/quad rasterizer offload v1";
}

static const TypeInfo host_blit_type = {
    .name = TYPE_CMU_HOST_BLIT,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CmuHostBlitState),
    .class_init = host_blit_class_init,
};

static void host_blit_register(void)
{
    type_register_static(&host_blit_type);
}
type_init(host_blit_register)
