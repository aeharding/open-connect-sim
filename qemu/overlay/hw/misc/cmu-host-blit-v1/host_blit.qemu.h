/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * cmu-host-blit-v1: stateless synchronous host-native 2D/quad rasterizer MMIO
 * accelerator for open-connect-sim.
 *
 * Guest userspace fills a stack-allocated CmuHostBlitCmd descriptor and writes
 * its guest virtual address to REG_SUBMIT (offset 0x04). QEMU translates the
 * touched guest pages once, runs the pixel operation on the native host CPU,
 * marks destination RAM dirty for live migration, and writes status=1 back to
 * cmd.status. If any page is unmapped or parameters are unsupported, status
 * remains 0 so the guest cleanly falls back to its ARM C loop.
 */
#ifndef CMU_HOST_BLIT_QEMU_H
#define CMU_HOST_BLIT_QEMU_H

#include <stdint.h>

#define TYPE_CMU_HOST_BLIT "cmu-host-blit-v1"
#define CMU_HOST_BLIT_ADDR 0x02290000u
#define CMU_HOST_BLIT_SIZE 0x1000u

#define CMU_HB_MAGIC       0x434D5542u /* "CMUB" */
#define CMU_HB_REG_MAGIC   0x00u
#define CMU_HB_REG_SUBMIT  0x04u
#define CMU_HB_REG_COUNT   0x08u

#define CMU_HB_OP_FILL     1u
#define CMU_HB_OP_BLIT_2D  2u
#define CMU_HB_OP_QUAD_2D  3u
#define CMU_HB_OP_MEMCPY   4u
#define CMU_HB_OP_MEMSET   5u

/* Shared 64-byte command descriptor (little-endian ARMv7 <-> x86_64/arm64). */
typedef struct CmuHostBlitCmd {
    uint32_t status;      /* out: 1 = executed on host, 0 = guest fallback */
    uint32_t op;          /* CMU_HB_OP_* */
    uint32_t flags;       /* op-specific bitflags */
    uint32_t dst_va;      /* base guest VA of destination surface */
    uint32_t dst_stride;  /* destination row stride in bytes */
    uint32_t src_va;      /* base guest VA of source surface (unused for FILL) */
    uint32_t src_stride;  /* source row stride in bytes */
    int32_t  dst_x0;      /* destination X start (pixels) */
    int32_t  dst_y0;      /* destination Y start (pixels) */
    int32_t  w;           /* width in pixels */
    int32_t  h;           /* height in pixels */
    /* Op-specific parameters (5 x 32-bit = 20 bytes -> total 64 bytes):
     *   FILL:    p0 = pixel32
     *   BLIT_2D: p0 = sx0, p1 = sy0, p2 = ga (0..255), p3 = ga_mode (0..2)
     *   QUAD_2D: p0 = (tex_w | (tex_h << 16)), p1 = u0_fp, p2 = v0_fp,
     *            p3 = u_step, p4 = v_step, p5 = color_rgba, p6 = dp_or_1byte
     */
    int32_t  p0;
    int32_t  p1;
    int32_t  p2;
    int32_t  p3;
    int32_t  p4;
    uint32_t p5;
    uint32_t p6;
} CmuHostBlitCmd;

/* BLIT_2D flags */
#define CMU_HB_BLIT_S_ALPHA    (1u << 0)
#define CMU_HB_BLIT_D_ALPHA    (1u << 1)
#define CMU_HB_BLIT_BLEND      (1u << 2)
#define CMU_HB_BLIT_STRAIGHT   (1u << 3)

/* QUAD_2D flags */
#define CMU_HB_QUAD_MODE_DP4   (1u << 0) /* shader_mode == 1 */
#define CMU_HB_QUAD_SRC_BGRA   (1u << 1)
#define CMU_HB_QUAD_DST_BGRA   (1u << 2)
#define CMU_HB_QUAD_SRC_OPAQUE (1u << 3)
#define CMU_HB_QUAD_DST_OPAQUE (1u << 4)
#define CMU_HB_QUAD_SRC_1BYTE  (1u << 5)
#define CMU_HB_QUAD_UNIT_COLOR (1u << 6)
#define CMU_HB_QUAD_BLEND_SHIFT 8u       /* 2 bits: 0=opaque, 1=premul, 2=straight(ONE), 3=straight(SA) */
#define CMU_HB_QUAD_BLEND_MASK  (3u << CMU_HB_QUAD_BLEND_SHIFT)

#endif /* CMU_HOST_BLIT_QEMU_H */
