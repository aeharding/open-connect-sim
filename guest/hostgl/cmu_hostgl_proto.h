/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Shared binary protocol between guest libEGL/libGLESv2 (ARMv7) and
 * host WebGL2 / GLES2 renderer via cmu-host-gl-v1 MMIO (0x022A0000).
 *
 * Designed to be 100% transport-agnostic (MMIO in QEMU today, /dev/cmu-gl or
 * hypercall in Stage 2 native-WASM kernel).
 */
#ifndef CMU_HOSTGL_PROTO_H
#define CMU_HOSTGL_PROTO_H

#include <stdint.h>
#include <stddef.h>

#define CMU_HGL_PHYS_ADDR  0x022A0000u
#define CMU_HGL_MMIO_SIZE  0x1000u
#define CMU_HGL_MAGIC      0x434D5547u /* "CMUG" */
#define CMU_HGL_REG_MAGIC  0u /* offset 0x00 */
#define CMU_HGL_REG_CAPS   1u /* offset 0x04 */
#define CMU_HGL_REG_SUBMIT 2u /* offset 0x08 */
#define CMU_HGL_REG_COUNT  3u /* offset 0x0C */

#define CMU_HGL_CAP_PRESENT       (1u << 0)
#define CMU_HGL_CAP_DIRECT_CANVAS (1u << 1)

typedef struct {
    uint32_t status;
    uint32_t cmd_va;
    uint32_t cmd_len;
    uint32_t resp_va;
    uint32_t resp_cap;
    uint32_t resp_len;
    uint32_t flags;
    uint32_t reserved;
} CmuHostGlSubmit;

/* Opcodes (every command starts with [u32 opcode, u32 total_bytes], 4-byte aligned) */
enum {
    HGL_CMD_EGL_INIT                   = 1,
    HGL_CMD_EGL_SWAP                   = 2,

    HGL_CMD_VIEWPORT                   = 10,
    HGL_CMD_SCISSOR                    = 11,
    HGL_CMD_ENABLE                     = 12,
    HGL_CMD_DISABLE                    = 13,
    HGL_CMD_CLEAR_COLOR                = 14,
    HGL_CMD_CLEAR_DEPTHF               = 15,
    HGL_CMD_CLEAR_STENCIL              = 16,
    HGL_CMD_CLEAR                      = 17,
    HGL_CMD_COLOR_MASK                 = 18,
    HGL_CMD_DEPTH_MASK                 = 19,
    HGL_CMD_DEPTH_FUNC                 = 20,
    HGL_CMD_DEPTH_RANGEF               = 21,
    HGL_CMD_CULL_FACE                  = 22,
    HGL_CMD_FRONT_FACE                 = 23,
    HGL_CMD_POLYGON_OFFSET             = 24,
    HGL_CMD_BLEND_COLOR                = 25,
    HGL_CMD_BLEND_EQUATION_SEP         = 26,
    HGL_CMD_BLEND_FUNC_SEP             = 27,
    HGL_CMD_STENCIL_FUNC_SEP           = 28,
    HGL_CMD_STENCIL_OP_SEP             = 29,
    HGL_CMD_STENCIL_MASK_SEP           = 30,
    HGL_CMD_HINT                       = 31,
    HGL_CMD_PIXEL_STOREI               = 32,

    HGL_CMD_GEN_BUFFERS                = 40,
    HGL_CMD_DELETE_BUFFERS             = 41,
    HGL_CMD_BIND_BUFFER                = 42,
    HGL_CMD_BUFFER_DATA                = 43,
    HGL_CMD_BUFFER_SUB_DATA            = 44,

    HGL_CMD_GEN_TEXTURES               = 50,
    HGL_CMD_DELETE_TEXTURES            = 51,
    HGL_CMD_ACTIVE_TEXTURE             = 52,
    HGL_CMD_BIND_TEXTURE               = 53,
    HGL_CMD_TEX_IMAGE_2D               = 54,
    HGL_CMD_TEX_SUB_IMAGE_2D           = 55,
    HGL_CMD_COPY_TEX_SUB_IMAGE_2D      = 56,
    HGL_CMD_TEX_PARAMETERI             = 57,
    HGL_CMD_TEX_PARAMETERF             = 58,
    HGL_CMD_GENERATE_MIPMAP            = 59,

    HGL_CMD_GEN_FRAMEBUFFERS           = 60,
    HGL_CMD_DELETE_FRAMEBUFFERS        = 61,
    HGL_CMD_BIND_FRAMEBUFFER           = 62,
    HGL_CMD_FRAMEBUFFER_TEXTURE_2D     = 63,
    HGL_CMD_FRAMEBUFFER_RENDERBUFFER   = 64,
    HGL_CMD_GEN_RENDERBUFFERS          = 65,
    HGL_CMD_DELETE_RENDERBUFFERS       = 66,
    HGL_CMD_BIND_RENDERBUFFER          = 67,
    HGL_CMD_RENDERBUFFER_STORAGE       = 68,

    HGL_CMD_CREATE_SHADER              = 70,
    HGL_CMD_DELETE_SHADER              = 71,
    HGL_CMD_SHADER_SOURCE              = 72,
    HGL_CMD_COMPILE_SHADER             = 73,
    HGL_CMD_CREATE_PROGRAM             = 74,
    HGL_CMD_DELETE_PROGRAM             = 75,
    HGL_CMD_ATTACH_SHADER              = 76,
    HGL_CMD_DETACH_SHADER              = 77,
    HGL_CMD_BIND_ATTRIB_LOCATION       = 78,
    HGL_CMD_LINK_PROGRAM               = 79,
    HGL_CMD_VALIDATE_PROGRAM           = 80,
    HGL_CMD_USE_PROGRAM                = 81,

    HGL_CMD_ENABLE_VERTEX_ATTRIB_ARRAY = 90,
    HGL_CMD_DISABLE_VERTEX_ATTRIB_ARRAY= 91,
    HGL_CMD_VERTEX_ATTRIB_POINTER      = 92,
    HGL_CMD_VERTEX_ATTRIB_4F           = 93,
    HGL_CMD_UNIFORM_FV                 = 94,
    HGL_CMD_UNIFORM_IV                 = 95,
    HGL_CMD_UNIFORM_MATRIX_FV          = 96,

    HGL_CMD_DRAW_ARRAYS                = 100,
    HGL_CMD_DRAW_ELEMENTS              = 101,
    HGL_CMD_FLUSH                      = 102,
    HGL_CMD_FINISH                     = 103,

    /* Synchronous query commands (always flushed immediately with response) */
    HGL_CMD_GET_ERROR                  = 110,
    HGL_CMD_GET_SHADERIV               = 111,
    HGL_CMD_GET_SHADER_INFO_LOG        = 112,
    HGL_CMD_GET_PROGRAMIV              = 113,
    HGL_CMD_GET_PROGRAM_INFO_LOG       = 114,
    HGL_CMD_GET_ATTRIB_LOCATION        = 115,
    HGL_CMD_GET_UNIFORM_LOCATION       = 116,
    HGL_CMD_GET_ACTIVE_ATTRIB          = 117,
    HGL_CMD_GET_ACTIVE_UNIFORM         = 118,
    HGL_CMD_CHECK_FRAMEBUFFER_STATUS   = 119,
    HGL_CMD_GET_RENDERBUFFER_PARAMIV   = 120,
    HGL_CMD_READ_PIXELS                = 121,
    HGL_CMD_GET_UNIFORM_FV             = 122,
    HGL_CMD_GET_UNIFORM_IV             = 123,
};

/* Shared internal hooks exported by libGLESv2.so.2 for libEGL.so.1 */
int cmu_hgl_init_mmio(void);
uint32_t cmu_hgl_get_caps(void);
void cmu_hgl_egl_init_surface(int width, int height);
void cmu_hgl_egl_swap(void);
void cmu_hgl_flush_batch(uint32_t flags);

#endif /* CMU_HOSTGL_PROTO_H */
