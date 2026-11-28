/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Guest ARMv7 libGLESv2.so.2 binary command-stream encoder for cmu-host-gl-v1.
 *
 * Batches void GLES2 commands into a 2 MiB guest buffer and submits them to the
 * host WebGL2 / GLES2 renderer with a single MMIO write per swap/query.
 * Automatically shadows client-side vertex/index pointers into scratch VBO/EBOs
 * for 100% WebGL2 compatibility.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "cmu_hostgl_proto.h"

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef signed char GLbyte;
typedef short GLshort;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef unsigned short GLushort;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef float GLclampf;
typedef intptr_t GLintptr;
typedef ssize_t GLsizeiptr;
typedef char GLchar;

#define GL_FALSE 0
#define GL_TRUE  1
#define GL_NO_ERROR 0

#define GL_BYTE           0x1400
#define GL_UNSIGNED_BYTE  0x1401
#define GL_SHORT          0x1402
#define GL_UNSIGNED_SHORT 0x1403
#define GL_INT            0x1404
#define GL_UNSIGNED_INT   0x1405
#define GL_FLOAT          0x1406
#define GL_UNSIGNED_SHORT_4_4_4_4 0x8033
#define GL_UNSIGNED_SHORT_5_5_5_1 0x8034
#define GL_UNSIGNED_SHORT_5_6_5   0x8363

#define GL_ALPHA           0x1906
#define GL_RGB             0x1907
#define GL_RGBA            0x1908
#define GL_LUMINANCE       0x1909
#define GL_LUMINANCE_ALPHA 0x190A
#define GL_BGRA_EXT        0x80E1

#define GL_ARRAY_BUFFER         0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_STREAM_DRAW          0x88E0

#define GL_VENDOR                   0x1F00
#define GL_RENDERER                 0x1F01
#define GL_VERSION                  0x1F02
#define GL_EXTENSIONS               0x1F03
#define GL_SHADING_LANGUAGE_VERSION 0x8B8C

#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_PACK_ALIGNMENT   0x0D05

#define GL_VIEWPORT                     0x0BA2
#define GL_SCISSOR_BOX                  0x0C10
#define GL_MAX_TEXTURE_SIZE             0x0D33
#define GL_MAX_VIEWPORT_DIMS            0x0D3A
#define GL_SUBPIXEL_BITS                0x0D50
#define GL_RED_BITS                     0x0D52
#define GL_GREEN_BITS                   0x0D53
#define GL_BLUE_BITS                    0x0D54
#define GL_ALPHA_BITS                   0x0D55
#define GL_DEPTH_BITS                   0x0D56
#define GL_STENCIL_BITS                 0x0D57
#define GL_MAX_VERTEX_ATTRIBS           0x8869
#define GL_MAX_TEXTURE_IMAGE_UNITS      0x8872
#define GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS 0x8B4C
#define GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS 0x8B4D
#define GL_MAX_CUBE_MAP_TEXTURE_SIZE    0x851C
#define GL_MAX_RENDERBUFFER_SIZE        0x84E8
#define GL_MAX_VERTEX_UNIFORM_VECTORS   0x8DFB
#define GL_MAX_VARYING_VECTORS          0x8DFC
#define GL_MAX_FRAGMENT_UNIFORM_VECTORS 0x8DFD
#define GL_NUM_COMPRESSED_TEXTURE_FORMATS 0x86A2
#define GL_NUM_SHADER_BINARY_FORMATS    0x8DF9
#define GL_SHADER_COMPILER              0x8DFA
#define GL_IMPLEMENTATION_COLOR_READ_TYPE 0x8B9A
#define GL_IMPLEMENTATION_COLOR_READ_FORMAT 0x8B9B
#define GL_FRAMEBUFFER_BINDING          0x8CA6
#define GL_RENDERBUFFER_BINDING         0x8CA7
#define GL_CURRENT_PROGRAM              0x8B8D
#define GL_ACTIVE_TEXTURE               0x84E0
#define GL_TEXTURE_BINDING_2D           0x8069
#define GL_ARRAY_BUFFER_BINDING         0x8894
#define GL_ELEMENT_ARRAY_BUFFER_BINDING 0x8895
#define GL_ALIASED_POINT_SIZE_RANGE     0x846D
#define GL_ALIASED_LINE_WIDTH_RANGE     0x846E
#define GL_DEPTH_RANGE                  0x0B70
#define GL_COLOR_CLEAR_VALUE            0x0C22
#define GL_BLEND_COLOR                  0x8005
#define GL_DEPTH_CLEAR_VALUE            0x0B73

#define HGL_CMD_BUF_CAP  (2u * 1024u * 1024u)
#define HGL_RESP_BUF_CAP (2u * 1024u * 1024u)
#define HGL_MAX_ATTRIBS  16u
/* Reserved internal client-side array scratch buffer IDs (never handed to guest) */
#define HGL_SCRATCH_EBO_ID  0x7FFFFF00u
#define HGL_SCRATCH_VBO_BASE 0x7FFFFF01u

typedef struct {
    int enabled;
    GLuint vbo;
    GLint size;
    GLenum type;
    GLboolean normalized;
    GLsizei stride;
    const void *ptr;
} AttribState;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t *g_mmio = NULL;
static int g_sock_fd = -1;
static uint32_t g_caps = 0;
static uint8_t *g_cmd_buf = NULL;
static size_t g_cmd_pos = 0;
static uint8_t *g_resp_buf = NULL;

static uint32_t g_next_id = 1;
static GLint g_unpack_align = 4;
static GLint g_pack_align = 4;
static GLint g_viewport[4] = {0, 0, 800, 480};
static GLint g_scissor[4] = {0, 0, 800, 480};
static GLfloat g_clear_color[4] = {0.f, 0.f, 0.f, 0.f};
static GLfloat g_blend_color[4] = {0.f, 0.f, 0.f, 0.f};
static GLfloat g_depth_range[2] = {0.f, 1.f};
static GLfloat g_clear_depth = 1.f;
static GLuint g_array_buf = 0;
static GLuint g_elem_buf = 0;
static GLuint g_cur_prog = 0;
static GLuint g_cur_fb = 0;
static GLuint g_cur_rb = 0;
static GLenum g_active_tex = 0x84C0;
static GLuint g_tex_2d[16];
static AttribState g_attribs[HGL_MAX_ATTRIBS];
static int g_scratch_inited = 0;

static inline size_t align4(size_t n) { return (n + 3u) & ~3u; }

static int sock_write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int sock_read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int init_mmio_locked(void)
{
    if (g_sock_fd >= 0 || g_mmio) {
        return (g_caps & CMU_HGL_CAP_PRESENT) != 0;
    }
    /* Prefer Unix domain socket transport (native user-mode host renderer) if present */
    const char *sock_path = getenv("CMU_HOSTGL_SOCK");
    if (!sock_path || !sock_path[0]) sock_path = "/tmp/cmu-hostgl.sock";
    if (strlen(sock_path) < sizeof(((struct sockaddr_un *)0)->sun_path)) {
        int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sfd >= 0) {
            struct sockaddr_un sa;
            memset(&sa, 0, sizeof(sa));
            sa.sun_family = AF_UNIX;
            strcpy(sa.sun_path, sock_path);
            if (connect(sfd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
                g_sock_fd = sfd;
                g_caps = CMU_HGL_CAP_PRESENT | CMU_HGL_CAP_DIRECT_CANVAS;
                g_cmd_buf = malloc(HGL_CMD_BUF_CAP);
                g_resp_buf = malloc(HGL_RESP_BUF_CAP);
                return (g_cmd_buf != NULL && g_resp_buf != NULL);
            }
            close(sfd);
        }
    }
    int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd >= 0) {
        void *m = mmap(NULL, CMU_HGL_MMIO_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd, CMU_HGL_PHYS_ADDR);
        close(fd);
        if (m != MAP_FAILED) {
            volatile uint32_t *r = (volatile uint32_t *)m;
            if (r[CMU_HGL_REG_MAGIC] == CMU_HGL_MAGIC) {
                uint32_t caps = r[CMU_HGL_REG_CAPS];
                if (caps & CMU_HGL_CAP_PRESENT) {
                    g_mmio = r;
                    g_caps = caps;
                    g_cmd_buf = malloc(HGL_CMD_BUF_CAP);
                    g_resp_buf = malloc(HGL_RESP_BUF_CAP);
                    /* Fault in all response & command pages so QEMU cpu_memory_rw_debug never sees unmapped PTEs */
                    if (g_cmd_buf) {
                        for (size_t i = 0; i < HGL_CMD_BUF_CAP; i += 4096u) g_cmd_buf[i] = 0;
                    }
                    if (g_resp_buf) {
                        for (size_t i = 0; i < HGL_RESP_BUF_CAP; i += 4096u) g_resp_buf[i] = 0;
                    }
                } else {
                    munmap(m, CMU_HGL_MMIO_SIZE);
                }
            } else {
                munmap(m, CMU_HGL_MMIO_SIZE);
            }
        }
    }
    return ((g_sock_fd >= 0 || g_mmio != NULL) && g_cmd_buf != NULL && g_resp_buf != NULL);
}

int cmu_hgl_init_mmio(void)
{
    pthread_mutex_lock(&g_mu);
    int ok = init_mmio_locked();
    pthread_mutex_unlock(&g_mu);
    return ok;
}

uint32_t cmu_hgl_get_caps(void)
{
    return g_caps;
}

static uint32_t submit_locked(uint32_t flags, void *resp_out, uint32_t resp_cap)
{
    if ((g_sock_fd < 0 && !g_mmio) || g_cmd_pos == 0) {
        g_cmd_pos = 0;
        return 0;
    }
    if (g_sock_fd >= 0) {
        uint32_t hdr[3] = { (uint32_t)g_cmd_pos, resp_cap, flags };
        if (sock_write_all(g_sock_fd, hdr, sizeof(hdr)) != 0 ||
            sock_write_all(g_sock_fd, g_cmd_buf, g_cmd_pos) != 0) {
            g_cmd_pos = 0;
            return 0;
        }
        g_cmd_pos = 0;
        uint32_t resp_len = 0;
        if (sock_read_all(g_sock_fd, &resp_len, 4) != 0) {
            return 0;
        }
        if (resp_len > 0) {
            if (resp_out && resp_len <= resp_cap) {
                if (sock_read_all(g_sock_fd, resp_out, resp_len) != 0) return 0;
            } else {
                /* Drain unexpected excess bytes */
                uint8_t sink[256];
                uint32_t rem = resp_len;
                while (rem > 0) {
                    uint32_t chunk = rem > sizeof(sink) ? (uint32_t)sizeof(sink) : rem;
                    if (sock_read_all(g_sock_fd, sink, chunk) != 0) return 0;
                    rem -= chunk;
                }
                return 0;
            }
        }
        return resp_len;
    }
    CmuHostGlSubmit sub;
    memset(&sub, 0, sizeof(sub));
    sub.cmd_va = (uint32_t)(uintptr_t)g_cmd_buf;
    sub.cmd_len = (uint32_t)g_cmd_pos;
    sub.resp_va = resp_out ? (uint32_t)(uintptr_t)resp_out : 0u;
    sub.resp_cap = resp_cap;
    sub.flags = flags;
    __sync_synchronize();
    g_mmio[CMU_HGL_REG_SUBMIT] = (uint32_t)(uintptr_t)&sub;
    __sync_synchronize();
    g_cmd_pos = 0;
    return sub.status ? sub.resp_len : 0u;
}

static uint8_t *cmd_reserve(uint32_t opcode, size_t payload_bytes)
{
    size_t total = align4(8u + payload_bytes);
    if (!g_cmd_buf) {
        if (!init_mmio_locked()) return NULL;
    }
    if (total > HGL_CMD_BUF_CAP) {
        /* Grow buffer dynamically if a huge texture exceeds 2 MiB */
        submit_locked(0, NULL, 0);
        uint8_t *nb = realloc(g_cmd_buf, total + 65536u);
        if (!nb) return NULL;
        g_cmd_buf = nb;
    } else if (g_cmd_pos + total > HGL_CMD_BUF_CAP) {
        submit_locked(0, NULL, 0);
    }
    uint8_t *p = g_cmd_buf + g_cmd_pos;
    g_cmd_pos += total;
    /* Zero padding tail */
    if (total >= 4) {
        memset(p + total - 4, 0, 4);
    }
    uint32_t hdr[2] = { opcode, (uint32_t)total };
    memcpy(p, hdr, 8);
    return p + 8;
}

static inline void put_u32(uint8_t *p, size_t off, uint32_t v) { memcpy(p + off, &v, 4); }
static inline void put_i32(uint8_t *p, size_t off, int32_t v)  { memcpy(p + off, &v, 4); }
static inline void put_f32(uint8_t *p, size_t off, float v)    { memcpy(p + off, &v, 4); }

void cmu_hgl_egl_init_surface(int width, int height)
{
    pthread_mutex_lock(&g_mu);
    g_viewport[0] = 0; g_viewport[1] = 0;
    g_viewport[2] = width; g_viewport[3] = height;
    g_scissor[0] = 0; g_scissor[1] = 0;
    g_scissor[2] = width; g_scissor[3] = height;
    uint8_t *p = cmd_reserve(HGL_CMD_EGL_INIT, 8);
    if (p) {
        put_i32(p, 0, width);
        put_i32(p, 4, height);
        submit_locked(0, NULL, 0);
    }
    pthread_mutex_unlock(&g_mu);
}

void cmu_hgl_egl_swap(void)
{
    pthread_mutex_lock(&g_mu);
    cmd_reserve(HGL_CMD_EGL_SWAP, 0);
    submit_locked(1u, NULL, 0);
    pthread_mutex_unlock(&g_mu);
}

void cmu_hgl_flush_batch(uint32_t flags)
{
    pthread_mutex_lock(&g_mu);
    submit_locked(flags, NULL, 0);
    pthread_mutex_unlock(&g_mu);
}

static size_t gl_type_size(GLenum type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:  return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT: return 2;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT:          return 4;
    default:                return 4;
    }
}

static size_t gl_pixel_bytes(GLsizei w, GLsizei h, GLenum format, GLenum type, GLint align)
{
    if (w <= 0 || h <= 0) return 0;
    size_t bpp = 4;
    if (type == GL_UNSIGNED_SHORT_5_6_5 ||
        type == GL_UNSIGNED_SHORT_4_4_4_4 ||
        type == GL_UNSIGNED_SHORT_5_5_5_1) {
        bpp = 2;
    } else {
        size_t comps = 4;
        switch (format) {
        case GL_ALPHA:
        case GL_LUMINANCE:       comps = 1; break;
        case GL_LUMINANCE_ALPHA: comps = 2; break;
        case GL_RGB:             comps = 3; break;
        case GL_RGBA:
        case GL_BGRA_EXT:
        default:                 comps = 4; break;
        }
        bpp = comps * gl_type_size(type);
    }
    size_t a = (align > 0) ? (size_t)align : 4u;
    size_t row = ((size_t)w * bpp + a - 1u) & ~(a - 1u);
    return row * (size_t)h;
}

static void ensure_scratch_buffers_locked(void)
{
    if (g_scratch_inited) return;
    g_scratch_inited = 1;
    uint32_t count = 1 + HGL_MAX_ATTRIBS;
    uint8_t *p = cmd_reserve(HGL_CMD_GEN_BUFFERS, 4 + count * 4);
    if (!p) return;
    put_u32(p, 0, count);
    put_u32(p, 4, HGL_SCRATCH_EBO_ID);
    for (uint32_t i = 0; i < HGL_MAX_ATTRIBS; i++) {
        put_u32(p, 8 + i * 4, HGL_SCRATCH_VBO_BASE + i);
    }
}

/* Upload any enabled client-side vertex arrays (vbo==0) to scratch VBOs before draw */
static void upload_client_attribs_locked(uint32_t max_vertex_count)
{
    if (max_vertex_count == 0) return;
    int restored_vbo = 0;
    for (uint32_t i = 0; i < HGL_MAX_ATTRIBS; i++) {
        AttribState *a = &g_attribs[i];
        if (!a->enabled || a->vbo != 0 || !a->ptr) continue;
        ensure_scratch_buffers_locked();
        size_t elem_sz = (size_t)a->size * gl_type_size(a->type);
        size_t stride = a->stride ? (size_t)a->stride : elem_sz;
        size_t bytes = (size_t)(max_vertex_count - 1u) * stride + elem_sz;
        uint32_t sid = HGL_SCRATCH_VBO_BASE + i;

        uint8_t *b = cmd_reserve(HGL_CMD_BIND_BUFFER, 8);
        if (b) { put_u32(b, 0, GL_ARRAY_BUFFER); put_u32(b, 4, sid); }

        uint8_t *d = cmd_reserve(HGL_CMD_BUFFER_DATA, 16 + bytes);
        if (d) {
            put_u32(d, 0, GL_ARRAY_BUFFER);
            put_u32(d, 4, (uint32_t)bytes);
            put_u32(d, 8, GL_STREAM_DRAW);
            put_u32(d, 12, 1u);
            memcpy(d + 16, a->ptr, bytes);
        }

        uint8_t *vp = cmd_reserve(HGL_CMD_VERTEX_ATTRIB_POINTER, 24);
        if (vp) {
            put_u32(vp, 0, i);
            put_i32(vp, 4, a->size);
            put_u32(vp, 8, a->type);
            put_u32(vp, 12, a->normalized ? 1u : 0u);
            put_i32(vp, 16, a->stride);
            put_u32(vp, 20, 0u);
        }
        restored_vbo = 1;
    }
    if (restored_vbo) {
        uint8_t *b = cmd_reserve(HGL_CMD_BIND_BUFFER, 8);
        if (b) { put_u32(b, 0, GL_ARRAY_BUFFER); put_u32(b, 4, g_array_buf); }
    }
}

/* ==================== State Commands ==================== */

void glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
    pthread_mutex_lock(&g_mu);
    g_viewport[0] = x; g_viewport[1] = y; g_viewport[2] = w; g_viewport[3] = h;
    uint8_t *p = cmd_reserve(HGL_CMD_VIEWPORT, 16);
    if (p) { put_i32(p, 0, x); put_i32(p, 4, y); put_i32(p, 8, w); put_i32(p, 12, h); }
    pthread_mutex_unlock(&g_mu);
}

void glScissor(GLint x, GLint y, GLsizei w, GLsizei h)
{
    pthread_mutex_lock(&g_mu);
    g_scissor[0] = x; g_scissor[1] = y; g_scissor[2] = w; g_scissor[3] = h;
    uint8_t *p = cmd_reserve(HGL_CMD_SCISSOR, 16);
    if (p) { put_i32(p, 0, x); put_i32(p, 4, y); put_i32(p, 8, w); put_i32(p, 12, h); }
    pthread_mutex_unlock(&g_mu);
}

void glEnable(GLenum cap)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_ENABLE, 4);
    if (p) put_u32(p, 0, cap);
    pthread_mutex_unlock(&g_mu);
}

void glDisable(GLenum cap)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_DISABLE, 4);
    if (p) put_u32(p, 0, cap);
    pthread_mutex_unlock(&g_mu);
}

void glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
    pthread_mutex_lock(&g_mu);
    g_clear_color[0] = r; g_clear_color[1] = g; g_clear_color[2] = b; g_clear_color[3] = a;
    uint8_t *p = cmd_reserve(HGL_CMD_CLEAR_COLOR, 16);
    if (p) { put_f32(p, 0, r); put_f32(p, 4, g); put_f32(p, 8, b); put_f32(p, 12, a); }
    pthread_mutex_unlock(&g_mu);
}

void glClearDepthf(GLclampf d)
{
    pthread_mutex_lock(&g_mu);
    g_clear_depth = d;
    uint8_t *p = cmd_reserve(HGL_CMD_CLEAR_DEPTHF, 4);
    if (p) put_f32(p, 0, d);
    pthread_mutex_unlock(&g_mu);
}

void glClearStencil(GLint s)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_CLEAR_STENCIL, 4);
    if (p) put_i32(p, 0, s);
    pthread_mutex_unlock(&g_mu);
}

void glClear(GLbitfield mask)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_CLEAR, 4);
    if (p) put_u32(p, 0, mask);
    pthread_mutex_unlock(&g_mu);
}

void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_COLOR_MASK, 16);
    if (p) { put_u32(p, 0, r); put_u32(p, 4, g); put_u32(p, 8, b); put_u32(p, 12, a); }
    pthread_mutex_unlock(&g_mu);
}

void glDepthMask(GLboolean flag)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_DEPTH_MASK, 4);
    if (p) put_u32(p, 0, flag);
    pthread_mutex_unlock(&g_mu);
}

void glDepthFunc(GLenum func)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_DEPTH_FUNC, 4);
    if (p) put_u32(p, 0, func);
    pthread_mutex_unlock(&g_mu);
}

void glDepthRangef(GLclampf n, GLclampf f)
{
    pthread_mutex_lock(&g_mu);
    g_depth_range[0] = n; g_depth_range[1] = f;
    uint8_t *p = cmd_reserve(HGL_CMD_DEPTH_RANGEF, 8);
    if (p) { put_f32(p, 0, n); put_f32(p, 4, f); }
    pthread_mutex_unlock(&g_mu);
}

void glCullFace(GLenum mode)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_CULL_FACE, 4);
    if (p) put_u32(p, 0, mode);
    pthread_mutex_unlock(&g_mu);
}

void glFrontFace(GLenum mode)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_FRONT_FACE, 4);
    if (p) put_u32(p, 0, mode);
    pthread_mutex_unlock(&g_mu);
}

void glPolygonOffset(GLfloat factor, GLfloat units)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_POLYGON_OFFSET, 8);
    if (p) { put_f32(p, 0, factor); put_f32(p, 4, units); }
    pthread_mutex_unlock(&g_mu);
}

void glBlendColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
    pthread_mutex_lock(&g_mu);
    g_blend_color[0] = r; g_blend_color[1] = g; g_blend_color[2] = b; g_blend_color[3] = a;
    uint8_t *p = cmd_reserve(HGL_CMD_BLEND_COLOR, 16);
    if (p) { put_f32(p, 0, r); put_f32(p, 4, g); put_f32(p, 8, b); put_f32(p, 12, a); }
    pthread_mutex_unlock(&g_mu);
}

void glBlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_BLEND_EQUATION_SEP, 8);
    if (p) { put_u32(p, 0, modeRGB); put_u32(p, 4, modeAlpha); }
    pthread_mutex_unlock(&g_mu);
}

void glBlendEquation(GLenum mode)
{
    glBlendEquationSeparate(mode, mode);
}

void glBlendFuncSeparate(GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_BLEND_FUNC_SEP, 16);
    if (p) {
        put_u32(p, 0, srcRGB); put_u32(p, 4, dstRGB);
        put_u32(p, 8, srcAlpha); put_u32(p, 12, dstAlpha);
    }
    pthread_mutex_unlock(&g_mu);
}

void glBlendFunc(GLenum sfactor, GLenum dfactor)
{
    glBlendFuncSeparate(sfactor, dfactor, sfactor, dfactor);
}

void glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_STENCIL_FUNC_SEP, 16);
    if (p) { put_u32(p, 0, face); put_u32(p, 4, func); put_i32(p, 8, ref); put_u32(p, 12, mask); }
    pthread_mutex_unlock(&g_mu);
}

void glStencilFunc(GLenum func, GLint ref, GLuint mask)
{
    glStencilFuncSeparate(0x0408 /* GL_FRONT_AND_BACK */, func, ref, mask);
}

void glStencilOpSeparate(GLenum face, GLenum sfail, GLenum dpfail, GLenum dppass)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_STENCIL_OP_SEP, 16);
    if (p) { put_u32(p, 0, face); put_u32(p, 4, sfail); put_u32(p, 8, dpfail); put_u32(p, 12, dppass); }
    pthread_mutex_unlock(&g_mu);
}

void glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass)
{
    glStencilOpSeparate(0x0408, sfail, dpfail, dppass);
}

void glStencilMaskSeparate(GLenum face, GLuint mask)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_STENCIL_MASK_SEP, 8);
    if (p) { put_u32(p, 0, face); put_u32(p, 4, mask); }
    pthread_mutex_unlock(&g_mu);
}

void glStencilMask(GLuint mask)
{
    glStencilMaskSeparate(0x0408, mask);
}

void glHint(GLenum target, GLenum mode)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_HINT, 8);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, mode); }
    pthread_mutex_unlock(&g_mu);
}

void glPixelStorei(GLenum pname, GLint param)
{
    pthread_mutex_lock(&g_mu);
    if (pname == GL_UNPACK_ALIGNMENT) g_unpack_align = param;
    else if (pname == GL_PACK_ALIGNMENT) g_pack_align = param;
    uint8_t *p = cmd_reserve(HGL_CMD_PIXEL_STOREI, 8);
    if (p) { put_u32(p, 0, pname); put_i32(p, 4, param); }
    pthread_mutex_unlock(&g_mu);
}

/* ==================== Buffers ==================== */

static void gen_ids_cmd(uint32_t op, GLsizei n, GLuint *ids)
{
    if (n <= 0 || !ids) return;
    pthread_mutex_lock(&g_mu);
    for (GLsizei i = 0; i < n; i++) ids[i] = g_next_id++;
    uint8_t *p = cmd_reserve(op, 4 + (size_t)n * 4);
    if (p) {
        put_u32(p, 0, (uint32_t)n);
        memcpy(p + 4, ids, (size_t)n * 4);
    }
    pthread_mutex_unlock(&g_mu);
}

static void del_ids_cmd(uint32_t op, GLsizei n, const GLuint *ids)
{
    if (n <= 0 || !ids) return;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(op, 4 + (size_t)n * 4);
    if (p) {
        put_u32(p, 0, (uint32_t)n);
        memcpy(p + 4, ids, (size_t)n * 4);
    }
    pthread_mutex_unlock(&g_mu);
}

void glGenBuffers(GLsizei n, GLuint *b) { gen_ids_cmd(HGL_CMD_GEN_BUFFERS, n, b); }
void glDeleteBuffers(GLsizei n, const GLuint *b) { del_ids_cmd(HGL_CMD_DELETE_BUFFERS, n, b); }

void glBindBuffer(GLenum target, GLuint buffer)
{
    pthread_mutex_lock(&g_mu);
    if (target == GL_ARRAY_BUFFER) g_array_buf = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) g_elem_buf = buffer;
    uint8_t *p = cmd_reserve(HGL_CMD_BIND_BUFFER, 8);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, buffer); }
    pthread_mutex_unlock(&g_mu);
}

void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    if (size < 0) return;
    pthread_mutex_lock(&g_mu);
    size_t pay = data ? (size_t)size : 0u;
    uint8_t *p = cmd_reserve(HGL_CMD_BUFFER_DATA, 16 + pay);
    if (p) {
        put_u32(p, 0, target);
        put_u32(p, 4, (uint32_t)size);
        put_u32(p, 8, usage);
        put_u32(p, 12, data ? 1u : 0u);
        if (pay) memcpy(p + 16, data, pay);
    }
    pthread_mutex_unlock(&g_mu);
}

void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
    if (size <= 0 || !data) return;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_BUFFER_SUB_DATA, 12 + (size_t)size);
    if (p) {
        put_u32(p, 0, target);
        put_u32(p, 4, (uint32_t)offset);
        put_u32(p, 8, (uint32_t)size);
        memcpy(p + 12, data, (size_t)size);
    }
    pthread_mutex_unlock(&g_mu);
}

/* ==================== Textures ==================== */

void glGenTextures(GLsizei n, GLuint *t) { gen_ids_cmd(HGL_CMD_GEN_TEXTURES, n, t); }
void glDeleteTextures(GLsizei n, const GLuint *t) { del_ids_cmd(HGL_CMD_DELETE_TEXTURES, n, t); }

void glActiveTexture(GLenum texture)
{
    pthread_mutex_lock(&g_mu);
    g_active_tex = texture;
    uint8_t *p = cmd_reserve(HGL_CMD_ACTIVE_TEXTURE, 4);
    if (p) put_u32(p, 0, texture);
    pthread_mutex_unlock(&g_mu);
}

void glBindTexture(GLenum target, GLuint texture)
{
    pthread_mutex_lock(&g_mu);
    if (target == 0x0DE1 /* GL_TEXTURE_2D */ && g_active_tex >= 0x84C0 && g_active_tex < 0x84D0) {
        g_tex_2d[g_active_tex - 0x84C0] = texture;
    }
    uint8_t *p = cmd_reserve(HGL_CMD_BIND_TEXTURE, 8);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, texture); }
    pthread_mutex_unlock(&g_mu);
}

void glTexImage2D(GLenum target, GLint level, GLint internalformat,
                  GLsizei width, GLsizei height, GLint border,
                  GLenum format, GLenum type, const void *pixels)
{
    pthread_mutex_lock(&g_mu);
    size_t bytes = pixels ? gl_pixel_bytes(width, height, format, type, g_unpack_align) : 0u;
    uint8_t *p = cmd_reserve(HGL_CMD_TEX_IMAGE_2D, 40 + bytes);
    if (p) {
        put_u32(p, 0, target);
        put_i32(p, 4, level);
        put_i32(p, 8, internalformat);
        put_i32(p, 12, width);
        put_i32(p, 16, height);
        put_i32(p, 20, border);
        put_u32(p, 24, format);
        put_u32(p, 28, type);
        put_u32(p, 32, pixels ? 1u : 0u);
        put_u32(p, 36, (uint32_t)bytes);
        if (bytes) memcpy(p + 40, pixels, bytes);
    }
    pthread_mutex_unlock(&g_mu);
}

void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                     GLsizei width, GLsizei height, GLenum format, GLenum type,
                     const void *pixels)
{
    if (!pixels) return;
    pthread_mutex_lock(&g_mu);
    size_t bytes = gl_pixel_bytes(width, height, format, type, g_unpack_align);
    uint8_t *p = cmd_reserve(HGL_CMD_TEX_SUB_IMAGE_2D, 36 + bytes);
    if (p) {
        put_u32(p, 0, target);
        put_i32(p, 4, level);
        put_i32(p, 8, xoffset);
        put_i32(p, 12, yoffset);
        put_i32(p, 16, width);
        put_i32(p, 20, height);
        put_u32(p, 24, format);
        put_u32(p, 28, type);
        put_u32(p, 32, (uint32_t)bytes);
        if (bytes) memcpy(p + 36, pixels, bytes);
    }
    pthread_mutex_unlock(&g_mu);
}

void glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                         GLint x, GLint y, GLsizei width, GLsizei height)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_COPY_TEX_SUB_IMAGE_2D, 32);
    if (p) {
        put_u32(p, 0, target); put_i32(p, 4, level);
        put_i32(p, 8, xoffset); put_i32(p, 12, yoffset);
        put_i32(p, 16, x); put_i32(p, 20, y);
        put_i32(p, 24, width); put_i32(p, 28, height);
    }
    pthread_mutex_unlock(&g_mu);
}

void glTexParameteri(GLenum target, GLenum pname, GLint param)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_TEX_PARAMETERI, 12);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, pname); put_i32(p, 8, param); }
    pthread_mutex_unlock(&g_mu);
}

void glTexParameterf(GLenum target, GLenum pname, GLfloat param)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_TEX_PARAMETERF, 12);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, pname); put_f32(p, 8, param); }
    pthread_mutex_unlock(&g_mu);
}

void glGenerateMipmap(GLenum target)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GENERATE_MIPMAP, 4);
    if (p) put_u32(p, 0, target);
    pthread_mutex_unlock(&g_mu);
}

/* ==================== Framebuffers & Renderbuffers ==================== */

void glGenFramebuffers(GLsizei n, GLuint *f) { gen_ids_cmd(HGL_CMD_GEN_FRAMEBUFFERS, n, f); }
void glDeleteFramebuffers(GLsizei n, const GLuint *f) { del_ids_cmd(HGL_CMD_DELETE_FRAMEBUFFERS, n, f); }

void glBindFramebuffer(GLenum target, GLuint fb)
{
    pthread_mutex_lock(&g_mu);
    g_cur_fb = fb;
    uint8_t *p = cmd_reserve(HGL_CMD_BIND_FRAMEBUFFER, 8);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, fb); }
    pthread_mutex_unlock(&g_mu);
}

void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_FRAMEBUFFER_TEXTURE_2D, 20);
    if (p) {
        put_u32(p, 0, target); put_u32(p, 4, attachment);
        put_u32(p, 8, textarget); put_u32(p, 12, texture); put_i32(p, 16, level);
    }
    pthread_mutex_unlock(&g_mu);
}

void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_FRAMEBUFFER_RENDERBUFFER, 16);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, attachment); put_u32(p, 8, rbtarget); put_u32(p, 12, rb); }
    pthread_mutex_unlock(&g_mu);
}

void glGenRenderbuffers(GLsizei n, GLuint *r) { gen_ids_cmd(HGL_CMD_GEN_RENDERBUFFERS, n, r); }
void glDeleteRenderbuffers(GLsizei n, const GLuint *r) { del_ids_cmd(HGL_CMD_DELETE_RENDERBUFFERS, n, r); }

void glBindRenderbuffer(GLenum target, GLuint rb)
{
    pthread_mutex_lock(&g_mu);
    g_cur_rb = rb;
    uint8_t *p = cmd_reserve(HGL_CMD_BIND_RENDERBUFFER, 8);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, rb); }
    pthread_mutex_unlock(&g_mu);
}

void glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_RENDERBUFFER_STORAGE, 16);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, internalformat); put_i32(p, 8, width); put_i32(p, 12, height); }
    pthread_mutex_unlock(&g_mu);
}

/* ==================== Shaders & Programs ==================== */

GLuint glCreateShader(GLenum type)
{
    pthread_mutex_lock(&g_mu);
    GLuint id = g_next_id++;
    uint8_t *p = cmd_reserve(HGL_CMD_CREATE_SHADER, 8);
    if (p) { put_u32(p, 0, id); put_u32(p, 4, type); }
    pthread_mutex_unlock(&g_mu);
    return id;
}

void glDeleteShader(GLuint shader)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_DELETE_SHADER, 4);
    if (p) put_u32(p, 0, shader);
    pthread_mutex_unlock(&g_mu);
}

void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length)
{
    if (count <= 0 || !string) return;
    size_t total = 0;
    for (GLsizei i = 0; i < count; i++) {
        if (!string[i]) continue;
        total += (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
    }
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_SHADER_SOURCE, 8 + total);
    if (p) {
        put_u32(p, 0, shader);
        put_u32(p, 4, (uint32_t)total);
        size_t pos = 0;
        for (GLsizei i = 0; i < count; i++) {
            if (!string[i]) continue;
            size_t len = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
            memcpy(p + 8 + pos, string[i], len);
            pos += len;
        }
    }
    pthread_mutex_unlock(&g_mu);
}

void glCompileShader(GLuint shader)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_COMPILE_SHADER, 4);
    if (p) put_u32(p, 0, shader);
    pthread_mutex_unlock(&g_mu);
}

GLuint glCreateProgram(void)
{
    pthread_mutex_lock(&g_mu);
    GLuint id = g_next_id++;
    uint8_t *p = cmd_reserve(HGL_CMD_CREATE_PROGRAM, 4);
    if (p) put_u32(p, 0, id);
    pthread_mutex_unlock(&g_mu);
    return id;
}

void glDeleteProgram(GLuint prog)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_DELETE_PROGRAM, 4);
    if (p) put_u32(p, 0, prog);
    pthread_mutex_unlock(&g_mu);
}

void glAttachShader(GLuint prog, GLuint shader)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_ATTACH_SHADER, 8);
    if (p) { put_u32(p, 0, prog); put_u32(p, 4, shader); }
    pthread_mutex_unlock(&g_mu);
}

void glDetachShader(GLuint prog, GLuint shader)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_DETACH_SHADER, 8);
    if (p) { put_u32(p, 0, prog); put_u32(p, 4, shader); }
    pthread_mutex_unlock(&g_mu);
}

void glBindAttribLocation(GLuint prog, GLuint index, const GLchar *name)
{
    if (!name) return;
    size_t len = strlen(name);
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_BIND_ATTRIB_LOCATION, 12 + len);
    if (p) {
        put_u32(p, 0, prog); put_u32(p, 4, index); put_u32(p, 8, (uint32_t)len);
        memcpy(p + 12, name, len);
    }
    pthread_mutex_unlock(&g_mu);
}

void glLinkProgram(GLuint prog)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_LINK_PROGRAM, 4);
    if (p) put_u32(p, 0, prog);
    pthread_mutex_unlock(&g_mu);
}

void glValidateProgram(GLuint prog)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_VALIDATE_PROGRAM, 4);
    if (p) put_u32(p, 0, prog);
    pthread_mutex_unlock(&g_mu);
}

void glUseProgram(GLuint prog)
{
    pthread_mutex_lock(&g_mu);
    g_cur_prog = prog;
    uint8_t *p = cmd_reserve(HGL_CMD_USE_PROGRAM, 4);
    if (p) put_u32(p, 0, prog);
    pthread_mutex_unlock(&g_mu);
}

/* ==================== Vertex Attribs & Uniforms ==================== */

void glEnableVertexAttribArray(GLuint index)
{
    pthread_mutex_lock(&g_mu);
    if (index < HGL_MAX_ATTRIBS) g_attribs[index].enabled = 1;
    uint8_t *p = cmd_reserve(HGL_CMD_ENABLE_VERTEX_ATTRIB_ARRAY, 4);
    if (p) put_u32(p, 0, index);
    pthread_mutex_unlock(&g_mu);
}

void glDisableVertexAttribArray(GLuint index)
{
    pthread_mutex_lock(&g_mu);
    if (index < HGL_MAX_ATTRIBS) g_attribs[index].enabled = 0;
    uint8_t *p = cmd_reserve(HGL_CMD_DISABLE_VERTEX_ATTRIB_ARRAY, 4);
    if (p) put_u32(p, 0, index);
    pthread_mutex_unlock(&g_mu);
}

void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                           GLsizei stride, const void *pointer)
{
    pthread_mutex_lock(&g_mu);
    if (index < HGL_MAX_ATTRIBS) {
        g_attribs[index].vbo = g_array_buf;
        g_attribs[index].size = size;
        g_attribs[index].type = type;
        g_attribs[index].normalized = normalized;
        g_attribs[index].stride = stride;
        g_attribs[index].ptr = pointer;
    }
    if (g_array_buf != 0) {
        uint8_t *p = cmd_reserve(HGL_CMD_VERTEX_ATTRIB_POINTER, 24);
        if (p) {
            put_u32(p, 0, index);
            put_i32(p, 4, size);
            put_u32(p, 8, type);
            put_u32(p, 12, normalized ? 1u : 0u);
            put_i32(p, 16, stride);
            put_u32(p, 20, (uint32_t)(uintptr_t)pointer);
        }
    }
    pthread_mutex_unlock(&g_mu);
}

void glVertexAttrib4f(GLuint idx, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_VERTEX_ATTRIB_4F, 20);
    if (p) { put_u32(p, 0, idx); put_f32(p, 4, x); put_f32(p, 8, y); put_f32(p, 12, z); put_f32(p, 16, w); }
    pthread_mutex_unlock(&g_mu);
}

void glVertexAttrib1f(GLuint idx, GLfloat x) { glVertexAttrib4f(idx, x, 0.f, 0.f, 1.f); }
void glVertexAttrib2f(GLuint idx, GLfloat x, GLfloat y) { glVertexAttrib4f(idx, x, y, 0.f, 1.f); }
void glVertexAttrib3f(GLuint idx, GLfloat x, GLfloat y, GLfloat z) { glVertexAttrib4f(idx, x, y, z, 1.f); }

static void emit_uniform_fv(GLint loc, uint32_t comps, GLsizei count, const GLfloat *v)
{
    if (loc < 0 || count <= 0 || !v) return;
    size_t bytes = (size_t)count * comps * 4u;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_UNIFORM_FV, 12 + bytes);
    if (p) {
        put_i32(p, 0, loc); put_u32(p, 4, comps); put_u32(p, 8, (uint32_t)count);
        memcpy(p + 12, v, bytes);
    }
    pthread_mutex_unlock(&g_mu);
}

static void emit_uniform_iv(GLint loc, uint32_t comps, GLsizei count, const GLint *v)
{
    if (loc < 0 || count <= 0 || !v) return;
    size_t bytes = (size_t)count * comps * 4u;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_UNIFORM_IV, 12 + bytes);
    if (p) {
        put_i32(p, 0, loc); put_u32(p, 4, comps); put_u32(p, 8, (uint32_t)count);
        memcpy(p + 12, v, bytes);
    }
    pthread_mutex_unlock(&g_mu);
}

static void emit_uniform_mat_fv(GLint loc, uint32_t dim, GLsizei count, GLboolean transpose, const GLfloat *v)
{
    if (loc < 0 || count <= 0 || !v) return;
    size_t bytes = (size_t)count * dim * dim * 4u;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_UNIFORM_MATRIX_FV, 16 + bytes);
    if (p) {
        put_i32(p, 0, loc); put_u32(p, 4, dim); put_u32(p, 8, (uint32_t)count);
        put_u32(p, 12, transpose ? 1u : 0u);
        memcpy(p + 16, v, bytes);
    }
    pthread_mutex_unlock(&g_mu);
}

void glUniform1f(GLint l, GLfloat x) { emit_uniform_fv(l, 1, 1, &x); }
void glUniform2f(GLint l, GLfloat x, GLfloat y) { GLfloat v[2] = {x, y}; emit_uniform_fv(l, 2, 1, v); }
void glUniform3f(GLint l, GLfloat x, GLfloat y, GLfloat z) { GLfloat v[3] = {x, y, z}; emit_uniform_fv(l, 3, 1, v); }
void glUniform4f(GLint l, GLfloat x, GLfloat y, GLfloat z, GLfloat w) { GLfloat v[4] = {x, y, z, w}; emit_uniform_fv(l, 4, 1, v); }
void glUniform1fv(GLint l, GLsizei c, const GLfloat *v) { emit_uniform_fv(l, 1, c, v); }
void glUniform2fv(GLint l, GLsizei c, const GLfloat *v) { emit_uniform_fv(l, 2, c, v); }
void glUniform3fv(GLint l, GLsizei c, const GLfloat *v) { emit_uniform_fv(l, 3, c, v); }
void glUniform4fv(GLint l, GLsizei c, const GLfloat *v) { emit_uniform_fv(l, 4, c, v); }

void glUniform1i(GLint l, GLint x) { emit_uniform_iv(l, 1, 1, &x); }
void glUniform2i(GLint l, GLint x, GLint y) { GLint v[2] = {x, y}; emit_uniform_iv(l, 2, 1, v); }
void glUniform3i(GLint l, GLint x, GLint y, GLint z) { GLint v[3] = {x, y, z}; emit_uniform_iv(l, 3, 1, v); }
void glUniform4i(GLint l, GLint x, GLint y, GLint z, GLint w) { GLint v[4] = {x, y, z, w}; emit_uniform_iv(l, 4, 1, v); }
void glUniform1iv(GLint l, GLsizei c, const GLint *v) { emit_uniform_iv(l, 1, c, v); }
void glUniform2iv(GLint l, GLsizei c, const GLint *v) { emit_uniform_iv(l, 2, c, v); }
void glUniform3iv(GLint l, GLsizei c, const GLint *v) { emit_uniform_iv(l, 3, c, v); }
void glUniform4iv(GLint l, GLsizei c, const GLint *v) { emit_uniform_iv(l, 4, c, v); }

void glUniformMatrix2fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) { emit_uniform_mat_fv(l, 2, c, t, v); }
void glUniformMatrix3fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) { emit_uniform_mat_fv(l, 3, c, t, v); }
void glUniformMatrix4fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) { emit_uniform_mat_fv(l, 4, c, t, v); }

/* ==================== Draw ==================== */

void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    if (count <= 0) return;
    pthread_mutex_lock(&g_mu);
    upload_client_attribs_locked((uint32_t)(first + count));
    uint8_t *p = cmd_reserve(HGL_CMD_DRAW_ARRAYS, 12);
    if (p) { put_u32(p, 0, mode); put_i32(p, 4, first); put_i32(p, 8, count); }
    pthread_mutex_unlock(&g_mu);
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    if (count <= 0) return;
    pthread_mutex_lock(&g_mu);
    uint32_t idx_off = (uint32_t)(uintptr_t)indices;
    int used_scratch_ebo = 0;

    /* Check if any enabled vertex attrib uses client-side pointer */
    int has_client_vbo = 0;
    for (uint32_t i = 0; i < HGL_MAX_ATTRIBS; i++) {
        if (g_attribs[i].enabled && g_attribs[i].vbo == 0 && g_attribs[i].ptr) {
            has_client_vbo = 1;
            break;
        }
    }

    if (g_elem_buf == 0 && indices != NULL) {
        ensure_scratch_buffers_locked();
        size_t isz = gl_type_size(type);
        size_t bytes = (size_t)count * isz;
        uint32_t max_idx = 0;
        if (has_client_vbo) {
            for (GLsizei i = 0; i < count; i++) {
                uint32_t v = 0;
                if (isz == 1) v = ((const uint8_t *)indices)[i];
                else if (isz == 2) v = ((const uint16_t *)indices)[i];
                else v = ((const uint32_t *)indices)[i];
                if (v > max_idx) max_idx = v;
            }
            upload_client_attribs_locked(max_idx + 1u);
        }
        uint8_t *b = cmd_reserve(HGL_CMD_BIND_BUFFER, 8);
        if (b) { put_u32(b, 0, GL_ELEMENT_ARRAY_BUFFER); put_u32(b, 4, HGL_SCRATCH_EBO_ID); }
        uint8_t *d = cmd_reserve(HGL_CMD_BUFFER_DATA, 16 + bytes);
        if (d) {
            put_u32(d, 0, GL_ELEMENT_ARRAY_BUFFER);
            put_u32(d, 4, (uint32_t)bytes);
            put_u32(d, 8, GL_STREAM_DRAW);
            put_u32(d, 12, 1u);
            memcpy(d + 16, indices, bytes);
        }
        idx_off = 0;
        used_scratch_ebo = 1;
    } else if (has_client_vbo) {
        /* Fallback bound if client VBO is mixed with server EBO */
        upload_client_attribs_locked((uint32_t)count);
    }

    uint8_t *p = cmd_reserve(HGL_CMD_DRAW_ELEMENTS, 16);
    if (p) { put_u32(p, 0, mode); put_i32(p, 4, count); put_u32(p, 8, type); put_u32(p, 12, idx_off); }

    if (used_scratch_ebo) {
        uint8_t *b = cmd_reserve(HGL_CMD_BIND_BUFFER, 8);
        if (b) { put_u32(b, 0, GL_ELEMENT_ARRAY_BUFFER); put_u32(b, 4, g_elem_buf); }
    }
    pthread_mutex_unlock(&g_mu);
}

void glFlush(void)
{
    pthread_mutex_lock(&g_mu);
    cmd_reserve(HGL_CMD_FLUSH, 0);
    submit_locked(0, NULL, 0);
    pthread_mutex_unlock(&g_mu);
}

void glFinish(void)
{
    pthread_mutex_lock(&g_mu);
    cmd_reserve(HGL_CMD_FINISH, 0);
    submit_locked(0, NULL, 0);
    pthread_mutex_unlock(&g_mu);
}

/* ==================== Synchronous Queries & Readback ==================== */

GLenum glGetError(void)
{
    pthread_mutex_lock(&g_mu);
    cmd_reserve(HGL_CMD_GET_ERROR, 0);
    uint32_t err = GL_NO_ERROR;
    if (submit_locked(0, g_resp_buf, 16) >= 4) {
        memcpy(&err, g_resp_buf, 4);
    }
    pthread_mutex_unlock(&g_mu);
    return err;
}

const GLubyte *glGetString(GLenum name)
{
    switch (name) {
    case GL_VENDOR:                   return (const GLubyte *)"open-connect-sim";
    case GL_RENDERER:                 return (const GLubyte *)"HostGL WebGL2";
    case GL_VERSION:                  return (const GLubyte *)"OpenGL ES 2.0 HostGL";
    case GL_SHADING_LANGUAGE_VERSION: return (const GLubyte *)"OpenGL ES GLSL ES 1.00";
    case GL_EXTENSIONS:               return (const GLubyte *)"GL_OES_rgb8_rgba8 GL_OES_depth24 GL_OES_packed_depth_stencil GL_OES_element_index_uint GL_OES_standard_derivatives";
    default:                          return (const GLubyte *)"";
    }
}

void glGetIntegerv(GLenum pname, GLint *params)
{
    if (!params) return;
    pthread_mutex_lock(&g_mu);
    switch (pname) {
    case GL_VIEWPORT:
        memcpy(params, g_viewport, 16); break;
    case GL_SCISSOR_BOX:
        memcpy(params, g_scissor, 16); break;
    case GL_MAX_TEXTURE_SIZE:
    case GL_MAX_CUBE_MAP_TEXTURE_SIZE:
    case GL_MAX_RENDERBUFFER_SIZE:
        params[0] = 4096; break;
    case GL_MAX_VIEWPORT_DIMS:
        params[0] = 4096; params[1] = 4096; break;
    case GL_SUBPIXEL_BITS:
    case GL_RED_BITS:
    case GL_GREEN_BITS:
    case GL_BLUE_BITS:
    case GL_ALPHA_BITS:
    case GL_STENCIL_BITS:
        params[0] = 8; break;
    case GL_DEPTH_BITS:
        params[0] = 24; break;
    case GL_MAX_VERTEX_ATTRIBS:
    case GL_MAX_TEXTURE_IMAGE_UNITS:
    case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS:
    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS:
        params[0] = 16; break;
    case GL_MAX_VERTEX_UNIFORM_VECTORS:
    case GL_MAX_FRAGMENT_UNIFORM_VECTORS:
        params[0] = 256; break;
    case GL_MAX_VARYING_VECTORS:
        params[0] = 16; break;
    case GL_NUM_COMPRESSED_TEXTURE_FORMATS:
    case GL_NUM_SHADER_BINARY_FORMATS:
        params[0] = 0; break;
    case GL_SHADER_COMPILER:
        params[0] = 1; break;
    case GL_UNPACK_ALIGNMENT:
        params[0] = g_unpack_align; break;
    case GL_PACK_ALIGNMENT:
        params[0] = g_pack_align; break;
    case GL_IMPLEMENTATION_COLOR_READ_FORMAT:
        params[0] = GL_RGBA; break;
    case GL_IMPLEMENTATION_COLOR_READ_TYPE:
        params[0] = GL_UNSIGNED_BYTE; break;
    case GL_FRAMEBUFFER_BINDING:
        params[0] = (GLint)g_cur_fb; break;
    case GL_RENDERBUFFER_BINDING:
        params[0] = (GLint)g_cur_rb; break;
    case GL_CURRENT_PROGRAM:
        params[0] = (GLint)g_cur_prog; break;
    case GL_ACTIVE_TEXTURE:
        params[0] = (GLint)g_active_tex; break;
    case GL_TEXTURE_BINDING_2D:
        params[0] = (g_active_tex >= 0x84C0 && g_active_tex < 0x84D0)
            ? (GLint)g_tex_2d[g_active_tex - 0x84C0] : 0;
        break;
    case GL_ARRAY_BUFFER_BINDING:
        params[0] = (GLint)g_array_buf; break;
    case GL_ELEMENT_ARRAY_BUFFER_BINDING:
        params[0] = (GLint)g_elem_buf; break;
    default:
        params[0] = 0; break;
    }
    pthread_mutex_unlock(&g_mu);
}

void glGetFloatv(GLenum pname, GLfloat *params)
{
    if (!params) return;
    pthread_mutex_lock(&g_mu);
    if (pname == GL_COLOR_CLEAR_VALUE) {
        memcpy(params, g_clear_color, 16);
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (pname == GL_BLEND_COLOR) {
        memcpy(params, g_blend_color, 16);
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (pname == GL_DEPTH_RANGE) {
        params[0] = g_depth_range[0];
        params[1] = g_depth_range[1];
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (pname == GL_DEPTH_CLEAR_VALUE) {
        params[0] = g_clear_depth;
        pthread_mutex_unlock(&g_mu);
        return;
    }
    pthread_mutex_unlock(&g_mu);
    if (pname == GL_ALIASED_POINT_SIZE_RANGE || pname == GL_ALIASED_LINE_WIDTH_RANGE) {
        params[0] = 1.0f;
        params[1] = 64.0f;
        return;
    }
    GLint iv[4] = {0, 0, 0, 0};
    glGetIntegerv(pname, iv);
    params[0] = (GLfloat)iv[0];
    if (pname == GL_VIEWPORT || pname == GL_SCISSOR_BOX) {
        params[1] = (GLfloat)iv[1];
        params[2] = (GLfloat)iv[2];
        params[3] = (GLfloat)iv[3];
    } else if (pname == GL_MAX_VIEWPORT_DIMS) {
        params[1] = (GLfloat)iv[1];
    }
}

void glGetShaderiv(GLuint shader, GLenum pname, GLint *params)
{
    if (!params) return;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_SHADERIV, 8);
    if (p) { put_u32(p, 0, shader); put_u32(p, 4, pname); }
    int32_t v = 0;
    if (submit_locked(0, g_resp_buf, 16) >= 4) memcpy(&v, g_resp_buf, 4);
    *params = v;
    pthread_mutex_unlock(&g_mu);
}

void glGetShaderInfoLog(GLuint shader, GLsizei bufsize, GLsizei *length, GLchar *infolog)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_SHADER_INFO_LOG, 4);
    if (p) put_u32(p, 0, shader);
    uint32_t rlen = submit_locked(0, g_resp_buf, 65536);
    uint32_t slen = 0;
    if (rlen >= 4) memcpy(&slen, g_resp_buf, 4);
    if (slen + 4 > rlen) slen = (rlen > 4) ? (rlen - 4) : 0;
    if (bufsize > 0 && infolog) {
        uint32_t copy = slen < (uint32_t)(bufsize - 1) ? slen : (uint32_t)(bufsize - 1);
        if (copy) memcpy(infolog, g_resp_buf + 4, copy);
        infolog[copy] = '\0';
        if (length) *length = (GLsizei)copy;
    } else if (length) {
        *length = 0;
    }
    pthread_mutex_unlock(&g_mu);
}

void glGetProgramiv(GLuint prog, GLenum pname, GLint *params)
{
    if (!params) return;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_PROGRAMIV, 8);
    if (p) { put_u32(p, 0, prog); put_u32(p, 4, pname); }
    int32_t v = 0;
    if (submit_locked(0, g_resp_buf, 16) >= 4) memcpy(&v, g_resp_buf, 4);
    *params = v;
    pthread_mutex_unlock(&g_mu);
}

void glGetProgramInfoLog(GLuint prog, GLsizei bufsize, GLsizei *length, GLchar *infolog)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_PROGRAM_INFO_LOG, 4);
    if (p) put_u32(p, 0, prog);
    uint32_t rlen = submit_locked(0, g_resp_buf, 65536);
    uint32_t slen = 0;
    if (rlen >= 4) memcpy(&slen, g_resp_buf, 4);
    if (slen + 4 > rlen) slen = (rlen > 4) ? (rlen - 4) : 0;
    if (bufsize > 0 && infolog) {
        uint32_t copy = slen < (uint32_t)(bufsize - 1) ? slen : (uint32_t)(bufsize - 1);
        if (copy) memcpy(infolog, g_resp_buf + 4, copy);
        infolog[copy] = '\0';
        if (length) *length = (GLsizei)copy;
    } else if (length) {
        *length = 0;
    }
    pthread_mutex_unlock(&g_mu);
}

GLint glGetAttribLocation(GLuint prog, const GLchar *name)
{
    if (!name) return -1;
    size_t len = strlen(name);
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_ATTRIB_LOCATION, 8 + len);
    if (p) { put_u32(p, 0, prog); put_u32(p, 4, (uint32_t)len); memcpy(p + 8, name, len); }
    int32_t loc = -1;
    if (submit_locked(0, g_resp_buf, 16) >= 4) memcpy(&loc, g_resp_buf, 4);
    pthread_mutex_unlock(&g_mu);
    return loc;
}

GLint glGetUniformLocation(GLuint prog, const GLchar *name)
{
    if (!name) return -1;
    size_t len = strlen(name);
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_UNIFORM_LOCATION, 8 + len);
    if (p) { put_u32(p, 0, prog); put_u32(p, 4, (uint32_t)len); memcpy(p + 8, name, len); }
    int32_t loc = -1;
    if (submit_locked(0, g_resp_buf, 16) >= 4) memcpy(&loc, g_resp_buf, 4);
    pthread_mutex_unlock(&g_mu);
    return loc;
}

static void query_active(uint32_t op, GLuint prog, GLuint index, GLsizei bufsize,
                         GLsizei *length, GLint *size, GLenum *type, GLchar *name)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(op, 8);
    if (p) { put_u32(p, 0, prog); put_u32(p, 4, index); }
    uint32_t rlen = submit_locked(0, g_resp_buf, 4096);
    if (rlen >= 12) {
        int32_t sz = 0; uint32_t ty = 0, nlen = 0;
        memcpy(&sz, g_resp_buf + 0, 4);
        memcpy(&ty, g_resp_buf + 4, 4);
        memcpy(&nlen, g_resp_buf + 8, 4);
        if (nlen + 12 > rlen) nlen = rlen - 12;
        if (size) *size = sz;
        if (type) *type = ty;
        if (bufsize > 0 && name) {
            uint32_t copy = nlen < (uint32_t)(bufsize - 1) ? nlen : (uint32_t)(bufsize - 1);
            if (copy) memcpy(name, g_resp_buf + 12, copy);
            name[copy] = '\0';
            if (length) *length = (GLsizei)copy;
        } else if (length) {
            *length = 0;
        }
    }
    pthread_mutex_unlock(&g_mu);
}

void glGetActiveAttrib(GLuint prog, GLuint idx, GLsizei bufsize, GLsizei *len, GLint *sz, GLenum *ty, GLchar *name)
{
    query_active(HGL_CMD_GET_ACTIVE_ATTRIB, prog, idx, bufsize, len, sz, ty, name);
}

void glGetActiveUniform(GLuint prog, GLuint idx, GLsizei bufsize, GLsizei *len, GLint *sz, GLenum *ty, GLchar *name)
{
    query_active(HGL_CMD_GET_ACTIVE_UNIFORM, prog, idx, bufsize, len, sz, ty, name);
}

void glGetUniformfv(GLuint prog, GLint loc, GLfloat *params)
{
    if (!params) return;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_UNIFORM_FV, 8);
    if (p) { put_u32(p, 0, prog); put_i32(p, 4, loc); }
    uint32_t rlen = submit_locked(0, g_resp_buf, 256);
    if (rlen >= 4) {
        uint32_t cnt = 0;
        memcpy(&cnt, g_resp_buf, 4);
        if (cnt > 16) cnt = 16;
        if (4 + cnt * 4 <= rlen) memcpy(params, g_resp_buf + 4, cnt * 4);
    }
    pthread_mutex_unlock(&g_mu);
}

void glGetUniformiv(GLuint prog, GLint loc, GLint *params)
{
    if (!params) return;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_UNIFORM_IV, 8);
    if (p) { put_u32(p, 0, prog); put_i32(p, 4, loc); }
    uint32_t rlen = submit_locked(0, g_resp_buf, 256);
    if (rlen >= 4) {
        uint32_t cnt = 0;
        memcpy(&cnt, g_resp_buf, 4);
        if (cnt > 16) cnt = 16;
        if (4 + cnt * 4 <= rlen) memcpy(params, g_resp_buf + 4, cnt * 4);
    }
    pthread_mutex_unlock(&g_mu);
}

GLenum glCheckFramebufferStatus(GLenum target)
{
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_CHECK_FRAMEBUFFER_STATUS, 4);
    if (p) put_u32(p, 0, target);
    uint32_t st = 0x8CD5; /* GL_FRAMEBUFFER_COMPLETE */
    if (submit_locked(0, g_resp_buf, 16) >= 4) memcpy(&st, g_resp_buf, 4);
    pthread_mutex_unlock(&g_mu);
    return st;
}

void glGetRenderbufferParameteriv(GLenum target, GLenum pname, GLint *params)
{
    if (!params) return;
    pthread_mutex_lock(&g_mu);
    uint8_t *p = cmd_reserve(HGL_CMD_GET_RENDERBUFFER_PARAMIV, 8);
    if (p) { put_u32(p, 0, target); put_u32(p, 4, pname); }
    int32_t v = 0;
    if (submit_locked(0, g_resp_buf, 16) >= 4) memcpy(&v, g_resp_buf, 4);
    *params = v;
    pthread_mutex_unlock(&g_mu);
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                  GLenum format, GLenum type, void *pixels)
{
    if (!pixels || width <= 0 || height <= 0) return;
    pthread_mutex_lock(&g_mu);
    size_t want = gl_pixel_bytes(width, height, format, type, g_pack_align);
    uint8_t *p = cmd_reserve(HGL_CMD_READ_PIXELS, 24);
    if (p) {
        put_i32(p, 0, x); put_i32(p, 4, y);
        put_i32(p, 8, width); put_i32(p, 12, height);
        put_u32(p, 16, format); put_u32(p, 20, type);
    }
    uint32_t cap = (uint32_t)(4 + want);
    if (cap <= HGL_RESP_BUF_CAP) {
        uint32_t rlen = submit_locked(0, g_resp_buf, cap);
        if (rlen >= 4) {
            uint32_t blen = 0;
            memcpy(&blen, g_resp_buf, 4);
            if (blen > want) blen = (uint32_t)want;
            if (4 + blen <= rlen) memcpy(pixels, g_resp_buf + 4, blen);
        }
    } else {
        submit_locked(0, NULL, 0);
    }
    pthread_mutex_unlock(&g_mu);
}
