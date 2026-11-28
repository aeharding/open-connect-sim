/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * cmu-host-gl-v1: synchronous binary GLES2 command-stream passthrough MMIO
 * device for open-connect-sim (Browser WebGL2 & Native Host GL).
 *
 * Guest userspace (libEGL.so.1 / libGLESv2.so.2) batches GLES2 commands into
 * a guest RAM buffer and submits it by writing the guest VA of a 32-byte
 * CmuHostGlSubmit descriptor to REG_SUBMIT (offset 0x08).
 */
#ifndef CMU_HOST_GL_QEMU_H
#define CMU_HOST_GL_QEMU_H

#include <stdint.h>

#define TYPE_CMU_HOST_GL "cmu-host-gl-v1"
#define CMU_HOST_GL_ADDR 0x022A0000u
#define CMU_HOST_GL_SIZE 0x1000u

#define CMU_HGL_MAGIC      0x434D5547u /* "CMUG" */
#define CMU_HGL_REG_MAGIC  0x00u
#define CMU_HGL_REG_CAPS   0x04u
#define CMU_HGL_REG_SUBMIT 0x08u
#define CMU_HGL_REG_COUNT  0x0Cu

#define CMU_HGL_CAP_PRESENT       (1u << 0)
#define CMU_HGL_CAP_DIRECT_CANVAS (1u << 1)

#define CMU_HGL_MAX_CMD_BYTES  (16u * 1024u * 1024u)
#define CMU_HGL_MAX_RESP_BYTES (4u * 1024u * 1024u)

typedef struct CmuHostGlSubmit {
    uint32_t status;   /* out: 1 = executed on host, 0 = failed/unavailable */
    uint32_t cmd_va;   /* in: guest VA of command stream */
    uint32_t cmd_len;  /* in: byte length of command stream */
    uint32_t resp_va;  /* in: guest VA of response buffer (0 if none) */
    uint32_t resp_cap; /* in: capacity of response buffer in bytes */
    uint32_t resp_len; /* out: bytes written to response buffer */
    uint32_t flags;    /* in: bit 0 = swap/present */
    uint32_t reserved;
} CmuHostGlSubmit;

#endif /* CMU_HOST_GL_QEMU_H */
