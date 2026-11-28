/*
 * cmu-fastmem: clean-room LD_PRELOAD accelerator offloading large memcpy,
 * memmove (non-overlapping), and memset (>= 2 KiB) to QEMU's stateless
 * cmu-host-blit-v1 MMIO accelerator at 0x02290000.
 *
 * Cuts texture upload, offscreen buffer copy, and framebuffer clear time from
 * ~15 MB/s inside ARMv7 TCG to native host RAM bandwidth (~20 GB/s), with
 * transparent fallback to glibc for small copies, overlaps, or older QEMU.
 *
 * Strictly targeting CMU armel glibc 2.11 ABI.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define FASTMEM_THRESHOLD 32768u
#define FASTMEM_MAX_LEN   (4u * 1024u * 1024u)

typedef struct {
    uint32_t status, op, flags;
    uint32_t dst_va, dst_stride, src_va, src_stride;
    int32_t dst_x0, dst_y0, w, h;
    int32_t p0, p1, p2, p3, p4;
    uint32_t p5, p6;
} CmuFmCmd;

static volatile uint32_t *g_mmio = NULL;
static void *(*real_memcpy)(void *, const void *, size_t) = NULL;
static void *(*real_memmove)(void *, const void *, size_t) = NULL;
static void *(*real_memset)(void *, int, size_t) = NULL;

static void touch_pages(const uint8_t *base, size_t len, int is_write) {
    volatile uint8_t *p = (volatile uint8_t *)base;
    for (size_t off = 0; off < len; off += 4096u) {
        uint8_t v = p[off];
        if (is_write) p[off] = v;
    }
    uint8_t last = p[len - 1u];
    if (is_write) p[len - 1u] = last;
}

static void *fallback_memcpy(void *dst, const void *src, size_t n) {
    if (real_memcpy) return real_memcpy(dst, src, n);
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

static void *fallback_memmove(void *dst, const void *src, size_t n) {
    if (real_memmove) return real_memmove(dst, src, n);
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const volatile uint8_t *s = (const volatile uint8_t *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dst;
}

static void *fallback_memset(void *dst, int c, size_t n) {
    if (real_memset) return real_memset(dst, c, n);
    volatile uint8_t *d = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)c;
    return dst;
}

__attribute__((constructor))
static void cmu_fastmem_init(void) {
    real_memcpy = dlsym(RTLD_NEXT, "memcpy");
    real_memmove = dlsym(RTLD_NEXT, "memmove");
    real_memset = dlsym(RTLD_NEXT, "memset");
    if (getenv("CMU_HOST_BLIT_DISABLE") != NULL || getenv("CMU_FASTMEM_DISABLE") != NULL) {
        return;
    }
    int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) return;
    void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x02290000);
    close(fd);
    if (m != MAP_FAILED) {
        volatile uint32_t *r = (volatile uint32_t *)m;
        if (r[0] == 0x434D5542u) {
            g_mmio = r;
        } else {
            munmap(m, 4096);
        }
    }
}

static int try_host_memcpy(void *dst, const void *src, size_t n) {
    if (!g_mmio || n < FASTMEM_THRESHOLD || n > FASTMEM_MAX_LEN) return 0;
    uintptr_t d0 = (uintptr_t)dst;
    uintptr_t s0 = (uintptr_t)src;
    if (d0 < s0 + n && s0 < d0 + n) return 0;
    touch_pages((const uint8_t *)dst, n, 1);
    touch_pages((const uint8_t *)src, n, 0);
    CmuFmCmd cmd;
    cmd.status = 0u;
    cmd.op = 4u; /* CMU_HB_OP_MEMCPY */
    cmd.flags = 0u;
    cmd.dst_va = (uint32_t)d0;
    cmd.dst_stride = 0u;
    cmd.src_va = (uint32_t)s0;
    cmd.src_stride = 0u;
    cmd.dst_x0 = 0;
    cmd.dst_y0 = 0;
    cmd.w = (int32_t)n;
    cmd.h = 1;
    cmd.p0 = 0; cmd.p1 = 0; cmd.p2 = 0; cmd.p3 = 0; cmd.p4 = 0;
    cmd.p5 = 0u; cmd.p6 = 0u;
    __sync_synchronize();
    g_mmio[1] = (uint32_t)(uintptr_t)&cmd;
    __sync_synchronize();
    return cmd.status == 1u;
}

void *memcpy(void *dst, const void *src, size_t n) {
    if (try_host_memcpy(dst, src, n)) return dst;
    return fallback_memcpy(dst, src, n);
}

void *memmove(void *dst, const void *src, size_t n) {
    if (try_host_memcpy(dst, src, n)) return dst;
    return fallback_memmove(dst, src, n);
}

void *memset(void *dst, int c, size_t n) {
    if (g_mmio && n >= FASTMEM_THRESHOLD && n <= FASTMEM_MAX_LEN) {
        touch_pages((const uint8_t *)dst, n, 1);
        CmuFmCmd cmd;
        cmd.status = 0u;
        cmd.op = 5u; /* CMU_HB_OP_MEMSET */
        cmd.flags = 0u;
        cmd.dst_va = (uint32_t)(uintptr_t)dst;
        cmd.dst_stride = 0u;
        cmd.src_va = 0u;
        cmd.src_stride = 0u;
        cmd.dst_x0 = 0;
        cmd.dst_y0 = 0;
        cmd.w = (int32_t)n;
        cmd.h = 1;
        cmd.p0 = c & 0xFF;
        cmd.p1 = 0; cmd.p2 = 0; cmd.p3 = 0; cmd.p4 = 0;
        cmd.p5 = 0u; cmd.p6 = 0u;
        __sync_synchronize();
        g_mmio[1] = (uint32_t)(uintptr_t)&cmd;
        __sync_synchronize();
        if (cmd.status == 1u) return dst;
    }
    return fallback_memset(dst, c, n);
}
