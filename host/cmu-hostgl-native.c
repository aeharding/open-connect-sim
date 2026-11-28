/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * cmu-hostgl-native: close-to-the-metal native Linux GLES2/GL host renderer
 * and interactive window for open-connect-sim.
 *
 * Speaks the cmu-host-gl-v1 binary command-stream protocol over a Unix domain
 * socket directly to native Linux GPU drivers (Wayland/SDL2 -> EGL/GLES2, with
 * X11/GLX and headless EGL/GLX fallbacks) — zero browser, zero WebGL overhead.
 *
 * Also serves virtual touchscreen (/tmp/cmu-in-touch.sock) and Commander Knob
 * keyboard (/tmp/cmu-in-kbd.sock) ARM32 evdev streams directly to the guest
 * Wayland compositor, plus an optional control socket for headless screenshots
 * and automated test injection.
 *
 * Build (zero dev-header deps beyond libc + zlib):
 *   gcc -O2 -Wall -Wextra -o cmu-hostgl-native host/cmu-hostgl-native.c -ldl -lz -lpthread
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "../guest/hostgl/cmu_hostgl_proto.h"

/* -------------------------------------------------------------------------
 * Minimal GL / GLES2 / EGL / SDL2 / X11 / GLX ABI definitions (dlopen-safe)
 * ------------------------------------------------------------------------- */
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
typedef double GLclampd;
typedef intptr_t GLintptr;
typedef ptrdiff_t GLsizeiptr;
typedef char GLchar;

#define GL_FALSE 0
#define GL_TRUE  1
#define GL_NO_ERROR 0
#define GL_UNSIGNED_BYTE  0x1401
#define GL_UNSIGNED_SHORT 0x1403
#define GL_FLOAT          0x1406
#define GL_TRIANGLES      0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_TEXTURE_2D     0x0DE1
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_LINEAR         0x2601
#define GL_CLAMP_TO_EDGE  0x812F
#define GL_RGBA           0x1908
#define GL_RGB            0x1907
#define GL_RGBA8          0x8058
#define GL_RGB8           0x8051
#define GL_BGRA_EXT       0x80E1
#define GL_RGB565         0x8D62
#define GL_RGBA4          0x8056
#define GL_RGB5_A1        0x8057
#define GL_DEPTH_COMPONENT16 0x81A5
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_DEPTH24_STENCIL8  0x88F0
#define GL_STENCIL_INDEX8    0x8D48
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT  0x8D00
#define GL_STENCIL_ATTACHMENT 0x8D20
#define GL_FRAMEBUFFER    0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_RENDERBUFFER   0x8D41
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_ARRAY_BUFFER   0x8892
#define GL_STATIC_DRAW    0x88E4
#define GL_TEXTURE0       0x84C0
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER  0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS    0x8B82
#define GL_INFO_LOG_LENGTH 0x8B84
#define GL_VENDOR         0x1F00
#define GL_RENDERER       0x1F01
#define GL_VERSION        0x1F02
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_SCISSOR_TEST   0x0C11
#define GL_DEPTH_TEST     0x0B71
#define GL_STENCIL_TEST   0x0B90
#define GL_BLEND          0x0BE2
#define GL_CULL_FACE      0x0B44
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_ARRAY_BUFFER_BINDING 0x8894
#define GL_ACTIVE_TEXTURE 0x84E0
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_VIEWPORT       0x0BA2
#define GL_COLOR_WRITEMASK 0x0C23
#define GL_VERTEX_ATTRIB_ARRAY_ENABLED 0x8622
#define GL_VERTEX_ATTRIB_ARRAY_SIZE 0x8623
#define GL_VERTEX_ATTRIB_ARRAY_STRIDE 0x8624
#define GL_VERTEX_ATTRIB_ARRAY_TYPE 0x8625
#define GL_VERTEX_ATTRIB_ARRAY_NORMALIZED 0x886A
#define GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING 0x889F
#define GL_VERTEX_ATTRIB_ARRAY_POINTER 0x8645

/* GL function table */
typedef struct {
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
    void (*Scissor)(GLint, GLint, GLsizei, GLsizei);
    void (*Enable)(GLenum);
    void (*Disable)(GLenum);
    GLboolean (*IsEnabled)(GLenum);
    void (*ClearColor)(GLclampf, GLclampf, GLclampf, GLclampf);
    void (*ClearDepthf)(GLclampf);
    void (*ClearDepth)(GLclampd);
    void (*ClearStencil)(GLint);
    void (*Clear)(GLbitfield);
    void (*ColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
    void (*DepthMask)(GLboolean);
    void (*DepthFunc)(GLenum);
    void (*DepthRangef)(GLclampf, GLclampf);
    void (*DepthRange)(GLclampd, GLclampd);
    void (*CullFace)(GLenum);
    void (*FrontFace)(GLenum);
    void (*PolygonOffset)(GLfloat, GLfloat);
    void (*BlendColor)(GLclampf, GLclampf, GLclampf, GLclampf);
    void (*BlendEquationSeparate)(GLenum, GLenum);
    void (*BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
    void (*StencilFuncSeparate)(GLenum, GLenum, GLint, GLuint);
    void (*StencilOpSeparate)(GLenum, GLenum, GLenum, GLenum);
    void (*StencilMaskSeparate)(GLenum, GLuint);
    void (*Hint)(GLenum, GLenum);
    void (*PixelStorei)(GLenum, GLint);
    void (*GenBuffers)(GLsizei, GLuint *);
    void (*DeleteBuffers)(GLsizei, const GLuint *);
    void (*BindBuffer)(GLenum, GLuint);
    void (*BufferData)(GLenum, GLsizeiptr, const void *, GLenum);
    void (*BufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *);
    void (*GenTextures)(GLsizei, GLuint *);
    void (*DeleteTextures)(GLsizei, const GLuint *);
    void (*ActiveTexture)(GLenum);
    void (*BindTexture)(GLenum, GLuint);
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
    void (*CopyTexSubImage2D)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*TexParameterf)(GLenum, GLenum, GLfloat);
    void (*GenerateMipmap)(GLenum);
    void (*GenFramebuffers)(GLsizei, GLuint *);
    void (*DeleteFramebuffers)(GLsizei, const GLuint *);
    void (*BindFramebuffer)(GLenum, GLuint);
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    void (*FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
    void (*GenRenderbuffers)(GLsizei, GLuint *);
    void (*DeleteRenderbuffers)(GLsizei, const GLuint *);
    void (*BindRenderbuffer)(GLenum, GLuint);
    void (*RenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
    GLuint (*CreateShader)(GLenum);
    void (*DeleteShader)(GLuint);
    void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void (*CompileShader)(GLuint);
    GLuint (*CreateProgram)(void);
    void (*DeleteProgram)(GLuint);
    void (*AttachShader)(GLuint, GLuint);
    void (*DetachShader)(GLuint, GLuint);
    void (*BindAttribLocation)(GLuint, GLuint, const GLchar *);
    void (*LinkProgram)(GLuint);
    void (*ValidateProgram)(GLuint);
    void (*UseProgram)(GLuint);
    void (*EnableVertexAttribArray)(GLuint);
    void (*DisableVertexAttribArray)(GLuint);
    void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
    void (*VertexAttrib4f)(GLuint, GLfloat, GLfloat, GLfloat, GLfloat);
    void (*Uniform1fv)(GLint, GLsizei, const GLfloat *);
    void (*Uniform2fv)(GLint, GLsizei, const GLfloat *);
    void (*Uniform3fv)(GLint, GLsizei, const GLfloat *);
    void (*Uniform4fv)(GLint, GLsizei, const GLfloat *);
    void (*Uniform1iv)(GLint, GLsizei, const GLint *);
    void (*Uniform2iv)(GLint, GLsizei, const GLint *);
    void (*Uniform3iv)(GLint, GLsizei, const GLint *);
    void (*Uniform4iv)(GLint, GLsizei, const GLint *);
    void (*UniformMatrix2fv)(GLint, GLsizei, GLboolean, const GLfloat *);
    void (*UniformMatrix3fv)(GLint, GLsizei, GLboolean, const GLfloat *);
    void (*UniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat *);
    void (*DrawArrays)(GLenum, GLint, GLsizei);
    void (*DrawElements)(GLenum, GLsizei, GLenum, const void *);
    void (*Flush)(void);
    void (*Finish)(void);
    GLenum (*GetError)(void);
    void (*GetBooleanv)(GLenum, GLboolean *);
    void (*GetIntegerv)(GLenum, GLint *);
    void (*GetFloatv)(GLenum, GLfloat *);
    void (*GetVertexAttribiv)(GLuint, GLenum, GLint *);
    void (*GetVertexAttribPointerv)(GLuint, GLenum, void **);
    const GLubyte *(*GetString)(GLenum);
    void (*GetShaderiv)(GLuint, GLenum, GLint *);
    void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void (*GetProgramiv)(GLuint, GLenum, GLint *);
    void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    GLint (*GetAttribLocation)(GLuint, const GLchar *);
    GLint (*GetUniformLocation)(GLuint, const GLchar *);
    void (*GetActiveAttrib)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *);
    void (*GetActiveUniform)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *);
    GLenum (*CheckFramebufferStatus)(GLenum);
    void (*GetRenderbufferParameteriv)(GLenum, GLenum, GLint *);
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
    void (*GetUniformfv)(GLuint, GLint, GLfloat *);
    void (*GetUniformiv)(GLuint, GLint, GLint *);
    void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
} GlProcs;

static GlProcs G;
static int g_is_desktop_gl = 0;
static volatile sig_atomic_t g_quit = 0;

static void on_signal(int sig) { (void)sig; g_quit = 1; }

/* -------------------------------------------------------------------------
 * Guest->Host object ID maps (dynamic hash tables for arbitrary 32-bit IDs)
 * ------------------------------------------------------------------------- */
typedef struct {
    uint32_t key;
    GLuint val;
    uint32_t extra; /* e.g. shader type */
    uint8_t used;
} IdEntry;

typedef struct {
    IdEntry *entries;
    size_t cap;
    size_t count;
} IdMap;

static void idmap_grow(IdMap *m)
{
    size_t ncap = m->cap ? m->cap * 2 : 256;
    IdEntry *ne = calloc(ncap, sizeof(IdEntry));
    if (!ne) return;
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->entries[i].used) continue;
        size_t idx = (m->entries[i].key * 2654435761u) & (ncap - 1);
        while (ne[idx].used) idx = (idx + 1) & (ncap - 1);
        ne[idx] = m->entries[i];
    }
    free(m->entries);
    m->entries = ne;
    m->cap = ncap;
}

static void idmap_put(IdMap *m, uint32_t key, GLuint val, uint32_t extra)
{
    if (!m->cap || (m->count + 1) * 2 >= m->cap) idmap_grow(m);
    if (!m->cap) return;
    size_t idx = (key * 2654435761u) & (m->cap - 1);
    while (m->entries[idx].used && m->entries[idx].key != key) {
        idx = (idx + 1) & (m->cap - 1);
    }
    if (!m->entries[idx].used) m->count++;
    m->entries[idx].key = key;
    m->entries[idx].val = val;
    m->entries[idx].extra = extra;
    m->entries[idx].used = 1;
}

static IdEntry *idmap_find(IdMap *m, uint32_t key)
{
    if (!m->cap || key == 0) return NULL;
    size_t idx = (key * 2654435761u) & (m->cap - 1);
    while (m->entries[idx].used) {
        if (m->entries[idx].key == key) return &m->entries[idx];
        idx = (idx + 1) & (m->cap - 1);
    }
    return NULL;
}

static GLuint idmap_get(IdMap *m, uint32_t key)
{
    IdEntry *e = idmap_find(m, key);
    return e ? e->val : 0;
}

static GLuint idmap_del(IdMap *m, uint32_t key)
{
    IdEntry *e = idmap_find(m, key);
    if (!e) return 0;
    GLuint val = e->val;
    size_t idx = (size_t)(e - m->entries);
    m->entries[idx].used = 0;
    m->count--;
    /* Rehash subsequent cluster entries */
    size_t next = (idx + 1) & (m->cap - 1);
    while (m->entries[next].used) {
        IdEntry tmp = m->entries[next];
        m->entries[next].used = 0;
        m->count--;
        idmap_put(m, tmp.key, tmp.val, tmp.extra);
        next = (next + 1) & (m->cap - 1);
    }
    return val;
}

static IdMap g_buffers, g_textures, g_fbos, g_rbos, g_shaders, g_programs;

/* -------------------------------------------------------------------------
 * Display surface (800x480 FBO) & presentation state
 * ------------------------------------------------------------------------- */
static int g_fb_w = 800;
static int g_fb_h = 480;
static int g_win_w = 800;
static int g_win_h = 480;
static int g_headless = 0;
static GLuint g_target_fbo = 0;
static GLuint g_target_tex = 0;
static GLuint g_target_ds = 0;
static GLuint g_guest_bound_fbo = 0; /* 0 means guest default framebuffer -> g_target_fbo */
static uint64_t g_swap_count = 0;
static uint64_t g_submit_count = 0;
static char g_screenshot_dir[256] = ".";
static int g_screenshot_seq = 0;

/* Blit quad program for presenting g_target_tex -> window framebuffer 0 */
static GLuint g_blit_prog = 0;
static GLuint g_blit_vbo = 0;
static GLint g_blit_pos_loc = -1;
static GLint g_blit_tex_loc = -1;

/* -------------------------------------------------------------------------
 * Virtual evdev input sockets (/tmp/cmu-in-touch.sock, /tmp/cmu-in-kbd.sock)
 * ARM32 struct input_event = { int32 tv_sec, int32 tv_usec, uint16 type, uint16 code, int32 value }
 * ------------------------------------------------------------------------- */
typedef struct {
    int32_t tv_sec;
    int32_t tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
} Arm32InputEvent;

#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_ABS 0x03
#define SYN_REPORT 0
#define ABS_X 0x00
#define ABS_Y 0x01
#define ABS_MT_SLOT 0x2f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MT_TRACKING_ID 0x39
#define BTN_TOUCH 0x14a

/* Linux input-event-codes.h keycodes expected by Mazda Connect */
#define LKEY_ESC       1
#define LKEY_BACKSPACE 14
#define LKEY_ENTER     28
#define LKEY_N         49
#define LKEY_M         50
#define LKEY_HOME      102
#define LKEY_UP        103
#define LKEY_LEFT      105
#define LKEY_RIGHT     106
#define LKEY_DOWN      108

#define MAX_IN_CLIENTS 4
static int g_touch_srv = -1;
static int g_kbd_srv = -1;
static int g_touch_cli[MAX_IN_CLIENTS];
static int g_kbd_cli[MAX_IN_CLIENTS];
static int g_touch_down = 0;

static void init_in_clients(void)
{
    for (int i = 0; i < MAX_IN_CLIENTS; i++) {
        g_touch_cli[i] = -1;
        g_kbd_cli[i] = -1;
    }
}

static void send_ev_array(int *clients, const Arm32InputEvent *evs, size_t n)
{
    size_t bytes = n * sizeof(Arm32InputEvent);
    for (int i = 0; i < MAX_IN_CLIENTS; i++) {
        if (clients[i] < 0) continue;
        ssize_t r = send(clients[i], evs, bytes, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (r <= 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            close(clients[i]);
            clients[i] = -1;
        }
    }
}

static Arm32InputEvent mk_ev(uint16_t type, uint16_t code, int32_t value)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    Arm32InputEvent e;
    e.tv_sec = (int32_t)tv.tv_sec;
    e.tv_usec = (int32_t)tv.tv_usec;
    e.type = type;
    e.code = code;
    e.value = value;
    return e;
}

static int clamp_int(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static void inject_touch_down(int x, int y)
{
    x = clamp_int(x, 0, g_fb_w - 1);
    y = clamp_int(y, 0, g_fb_h - 1);
    g_touch_down = 1;
    Arm32InputEvent evs[4] = {
        mk_ev(EV_ABS, ABS_X, x),
        mk_ev(EV_ABS, ABS_Y, y),
        mk_ev(EV_KEY, BTN_TOUCH, 1),
        mk_ev(EV_SYN, SYN_REPORT, 0),
    };
    send_ev_array(g_touch_cli, evs, 4);
}

static void inject_touch_move(int x, int y)
{
    if (!g_touch_down) return;
    x = clamp_int(x, 0, g_fb_w - 1);
    y = clamp_int(y, 0, g_fb_h - 1);
    Arm32InputEvent evs[3] = {
        mk_ev(EV_ABS, ABS_X, x),
        mk_ev(EV_ABS, ABS_Y, y),
        mk_ev(EV_SYN, SYN_REPORT, 0),
    };
    send_ev_array(g_touch_cli, evs, 3);
}

static void inject_touch_up(void)
{
    if (!g_touch_down) return;
    g_touch_down = 0;
    Arm32InputEvent evs[2] = {
        mk_ev(EV_KEY, BTN_TOUCH, 0),
        mk_ev(EV_SYN, SYN_REPORT, 0),
    };
    send_ev_array(g_touch_cli, evs, 2);
}

static void inject_key(int keycode, int pressed)
{
    if (keycode <= 0) return;
    Arm32InputEvent evs[2] = {
        mk_ev(EV_KEY, (uint16_t)keycode, pressed ? 1 : 0),
        mk_ev(EV_SYN, SYN_REPORT, 0),
    };
    send_ev_array(g_kbd_cli, evs, 2);
}

static void inject_key_tap(int keycode)
{
    inject_key(keycode, 1);
    usleep(30000);
    inject_key(keycode, 0);
}

static int parse_key_name(const char *s)
{
    if (!s) return -1;
    if (strcmp(s, "enter") == 0 || strcmp(s, "select") == 0) return LKEY_ENTER;
    if (strcmp(s, "up") == 0) return LKEY_UP;
    if (strcmp(s, "down") == 0) return LKEY_DOWN;
    if (strcmp(s, "left") == 0) return LKEY_LEFT;
    if (strcmp(s, "right") == 0) return LKEY_RIGHT;
    if (strcmp(s, "back") == 0 || strcmp(s, "backspace") == 0) return LKEY_BACKSPACE;
    if (strcmp(s, "cw") == 0 || strcmp(s, "m") == 0) return LKEY_M;
    if (strcmp(s, "ccw") == 0 || strcmp(s, "n") == 0) return LKEY_N;
    if (strcmp(s, "esc") == 0) return LKEY_ESC;
    if (strcmp(s, "home") == 0) return LKEY_HOME;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end && *end == '\0' && v > 0 && v < 248) return (int)v;
    return -1;
}

/* Compute letterboxed destination viewport inside current window */
static void compute_letterbox(int *vx, int *vy, int *vw, int *vh)
{
    int ww = g_win_w > 0 ? g_win_w : g_fb_w;
    int wh = g_win_h > 0 ? g_win_h : g_fb_h;
    double sx = (double)ww / (double)g_fb_w;
    double sy = (double)wh / (double)g_fb_h;
    double s = sx < sy ? sx : sy;
    int dw = (int)(g_fb_w * s + 0.5);
    int dh = (int)(g_fb_h * s + 0.5);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    *vx = (ww - dw) / 2;
    *vy = (wh - dh) / 2;
    *vw = dw;
    *vh = dh;
}

static int window_to_fb_coords(int mx, int my, int *fx, int *fy)
{
    int vx, vy, vw, vh;
    compute_letterbox(&vx, &vy, &vw, &vh);
    if (mx < vx || mx >= vx + vw || my < vy || my >= vy + vh) return 0;
    *fx = clamp_int((int)(((double)(mx - vx) * g_fb_w) / (double)vw), 0, g_fb_w - 1);
    *fy = clamp_int((int)(((double)(my - vy) * g_fb_h) / (double)vh), 0, g_fb_h - 1);
    return 1;
}

/* -------------------------------------------------------------------------
 * Minimal zlib PNG writer (RGBA8 -> top-down PNG)
 * ------------------------------------------------------------------------- */
static void png_write_chunk(FILE *f, const char type[4], const uint8_t *data, uint32_t len)
{
    uint32_t be_len = htonl(len);
    fwrite(&be_len, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (len > 0 && data) fwrite(data, 1, len, f);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, (const Bytef *)type, 4);
    if (len > 0 && data) crc = crc32(crc, data, len);
    uint32_t be_crc = htonl((uint32_t)crc);
    fwrite(&be_crc, 1, 4, f);
}

static int save_fbo_png(const char *path)
{
    if (!g_target_fbo || g_fb_w <= 0 || g_fb_h <= 0) return -1;
    size_t row_bytes = (size_t)g_fb_w * 4u;
    size_t img_bytes = row_bytes * (size_t)g_fb_h;
    uint8_t *pix = malloc(img_bytes);
    uint8_t *raw = malloc((row_bytes + 1u) * (size_t)g_fb_h);
    if (!pix || !raw) { free(pix); free(raw); return -1; }

    GLint prev_fbo = 0, prev_pack = 4;
    G.GetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    G.GetIntegerv(GL_PACK_ALIGNMENT, &prev_pack);
    G.BindFramebuffer(GL_FRAMEBUFFER, g_target_fbo);
    G.PixelStorei(GL_PACK_ALIGNMENT, 1);
    G.ReadPixels(0, 0, g_fb_w, g_fb_h, GL_RGBA, GL_UNSIGNED_BYTE, pix);
    G.PixelStorei(GL_PACK_ALIGNMENT, prev_pack);
    G.BindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fbo);

    /* GL framebuffer origin is bottom-left; flip vertically for PNG + force opaque alpha */
    for (int y = 0; y < g_fb_h; y++) {
        uint8_t *dst = raw + (size_t)y * (row_bytes + 1u);
        const uint8_t *src = pix + (size_t)(g_fb_h - 1 - y) * row_bytes;
        dst[0] = 0; /* filter type None */
        memcpy(dst + 1, src, row_bytes);
        for (int x = 0; x < g_fb_w; x++) {
            dst[1 + x * 4 + 3] = 255;
        }
    }
    free(pix);

    uLong raw_len = (uLong)((row_bytes + 1u) * (size_t)g_fb_h);
    uLong zcap = compressBound(raw_len);
    uint8_t *zbuf = malloc(zcap);
    if (!zbuf) { free(raw); return -1; }
    int zrc = compress2(zbuf, &zcap, raw, raw_len, 6);
    free(raw);
    if (zrc != Z_OK) { free(zbuf); return -1; }

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", path, (int)getpid());
    FILE *f = fopen(tmp_path, "wb");
    if (!f) { free(zbuf); return -1; }
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13];
    uint32_t bw = htonl((uint32_t)g_fb_w);
    uint32_t bh = htonl((uint32_t)g_fb_h);
    memcpy(ihdr + 0, &bw, 4);
    memcpy(ihdr + 4, &bh, 4);
    ihdr[8] = 8;  /* bit depth */
    ihdr[9] = 6;  /* RGBA */
    ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    png_write_chunk(f, "IHDR", ihdr, 13);
    png_write_chunk(f, "IDAT", zbuf, (uint32_t)zcap);
    png_write_chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(zbuf);
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Offscreen 800x480 target FBO + textured quad presenter
 * ------------------------------------------------------------------------- */
static void setup_target_fbo(int w, int h)
{
    if (w <= 0) w = 800;
    if (h <= 0) h = 480;
    if (g_target_fbo && g_fb_w == w && g_fb_h == h) return;

    g_fb_w = w;
    g_fb_h = h;
    if (!g_target_fbo) G.GenFramebuffers(1, &g_target_fbo);
    if (!g_target_tex) G.GenTextures(1, &g_target_tex);
    if (!g_target_ds)  G.GenRenderbuffers(1, &g_target_ds);

    GLint prev_tex = 0, prev_fbo = 0, prev_rbo = 0;
    G.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    G.GetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);

    G.BindTexture(GL_TEXTURE_2D, g_target_tex);
    G.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    G.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    G.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    G.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    G.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    G.BindRenderbuffer(GL_RENDERBUFFER, g_target_ds);
    G.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);

    G.BindFramebuffer(GL_FRAMEBUFFER, g_target_fbo);
    G.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_target_tex, 0);
    G.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_target_ds);
    G.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_target_ds);
    GLenum st = G.CheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        /* Fallback for pure GLES2 without packed depth24_stencil8 */
        G.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
        G.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
        G.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_target_ds);
        st = G.CheckFramebufferStatus(GL_FRAMEBUFFER);
    }
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[HostGL] warning: target FBO status=0x%x\n", st);
    }
    G.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    G.Clear(GL_COLOR_BUFFER_BIT);

    G.BindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    G.BindRenderbuffer(GL_RENDERBUFFER, (GLuint)prev_rbo);
    G.BindFramebuffer(GL_FRAMEBUFFER, prev_fbo ? (GLuint)prev_fbo : g_target_fbo);
}

static void init_blit_quad(void)
{
    const char *vs_src =
        "attribute vec2 a_pos;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "  v_uv = a_pos * 0.5 + 0.5;\n"
        "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "}\n";
    const char *fs_src = g_is_desktop_gl
        ? "uniform sampler2D u_tex;\n"
          "varying vec2 v_uv;\n"
          "void main() {\n"
          "  gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);\n"
          "}\n"
        : "precision mediump float;\n"
          "uniform sampler2D u_tex;\n"
          "varying vec2 v_uv;\n"
          "void main() {\n"
          "  gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);\n"
          "}\n";

    GLuint vs = G.CreateShader(GL_VERTEX_SHADER);
    G.ShaderSource(vs, 1, &vs_src, NULL);
    G.CompileShader(vs);
    GLuint fs = G.CreateShader(GL_FRAGMENT_SHADER);
    G.ShaderSource(fs, 1, &fs_src, NULL);
    G.CompileShader(fs);
    g_blit_prog = G.CreateProgram();
    G.AttachShader(g_blit_prog, vs);
    G.AttachShader(g_blit_prog, fs);
    G.BindAttribLocation(g_blit_prog, 0, "a_pos");
    G.LinkProgram(g_blit_prog);
    G.DeleteShader(vs);
    G.DeleteShader(fs);
    g_blit_pos_loc = G.GetAttribLocation(g_blit_prog, "a_pos");
    g_blit_tex_loc = G.GetUniformLocation(g_blit_prog, "u_tex");

    static const float quad[8] = { -1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f };
    G.GenBuffers(1, &g_blit_vbo);
    G.BindBuffer(GL_ARRAY_BUFFER, g_blit_vbo);
    G.BufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    G.BindBuffer(GL_ARRAY_BUFFER, 0);
}

static void (*g_swap_window_fn)(void) = NULL;
static void (*g_sync_window_size_fn)(void) = NULL;

static void present_to_window(void)
{
    if (g_headless || !g_swap_window_fn || !g_target_fbo) return;
    if (g_sync_window_size_fn) g_sync_window_size_fn();

    GLint prev_fbo = 0, prev_prog = 0, prev_vbo = 0, prev_act = GL_TEXTURE0, prev_tex = 0;
    GLint prev_vp[4] = {0, 0, g_fb_w, g_fb_h};
    GLfloat prev_cc[4] = {0.f, 0.f, 0.f, 0.f};
    GLboolean prev_cm[4] = {1, 1, 1, 1};
    if (G.GetFloatv) G.GetFloatv(0x0C22 /* GL_COLOR_CLEAR_VALUE */, prev_cc);
    if (G.GetBooleanv) G.GetBooleanv(GL_COLOR_WRITEMASK, prev_cm);
    G.GetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    G.GetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    G.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    G.GetIntegerv(GL_ACTIVE_TEXTURE, &prev_act);
    G.ActiveTexture(GL_TEXTURE0);
    G.GetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    G.GetIntegerv(GL_VIEWPORT, prev_vp);

    GLboolean had_scissor = G.IsEnabled(GL_SCISSOR_TEST);
    GLboolean had_depth   = G.IsEnabled(GL_DEPTH_TEST);
    GLboolean had_stencil = G.IsEnabled(GL_STENCIL_TEST);
    GLboolean had_blend   = G.IsEnabled(GL_BLEND);
    GLboolean had_cull    = G.IsEnabled(GL_CULL_FACE);

    G.BindFramebuffer(GL_FRAMEBUFFER, 0);
    if (G.ColorMask) G.ColorMask(1, 1, 1, 1);
    if (had_scissor) G.Disable(GL_SCISSOR_TEST);
    if (had_depth)   G.Disable(GL_DEPTH_TEST);
    if (had_stencil) G.Disable(GL_STENCIL_TEST);
    if (had_blend)   G.Disable(GL_BLEND);
    if (had_cull)    G.Disable(GL_CULL_FACE);

    G.Viewport(0, 0, g_win_w, g_win_h);
    G.ClearColor(0.03f, 0.03f, 0.04f, 1.0f);
    G.Clear(GL_COLOR_BUFFER_BIT);

    int vx, vy, vw, vh;
    compute_letterbox(&vx, &vy, &vw, &vh);
    if (g_blit_prog && g_blit_pos_loc >= 0) {
        GLuint loc = (GLuint)g_blit_pos_loc;
        GLint prev_va_en = 0, prev_va_size = 4, prev_va_type = GL_FLOAT;
        GLint prev_va_norm = 0, prev_va_stride = 0, prev_va_buf = 0;
        void *prev_va_ptr = NULL;
        if (G.GetVertexAttribiv) {
            G.GetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_va_en);
            G.GetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_SIZE, &prev_va_size);
            G.GetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_TYPE, &prev_va_type);
            G.GetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &prev_va_norm);
            G.GetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &prev_va_stride);
            G.GetVertexAttribiv(loc, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &prev_va_buf);
        }
        if (G.GetVertexAttribPointerv) {
            G.GetVertexAttribPointerv(loc, GL_VERTEX_ATTRIB_ARRAY_POINTER, &prev_va_ptr);
        }

        G.Viewport(vx, vy, vw, vh);
        G.UseProgram(g_blit_prog);
        G.BindTexture(GL_TEXTURE_2D, g_target_tex);
        G.Uniform1iv(g_blit_tex_loc, 1, &(GLint){0});
        G.BindBuffer(GL_ARRAY_BUFFER, g_blit_vbo);
        G.EnableVertexAttribArray(loc);
        G.VertexAttribPointer(loc, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
        G.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        G.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_va_buf);
        if (prev_va_size >= 1 && prev_va_size <= 4 && prev_va_type != 0) {
            G.VertexAttribPointer(loc, prev_va_size, (GLenum)prev_va_type,
                                  prev_va_norm ? GL_TRUE : GL_FALSE, prev_va_stride, prev_va_ptr);
        }
        if (!prev_va_en && G.DisableVertexAttribArray) {
            G.DisableVertexAttribArray(loc);
        }
    } else if (G.BlitFramebuffer) {
        G.BindFramebuffer(GL_READ_FRAMEBUFFER, g_target_fbo);
        G.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        G.BlitFramebuffer(0, 0, g_fb_w, g_fb_h, vx, vy, vx + vw, vy + vh,
                          GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }

    g_swap_window_fn();

    /* Restore exact guest GL state */
    G.ClearColor(prev_cc[0], prev_cc[1], prev_cc[2], prev_cc[3]);
    if (G.ColorMask) G.ColorMask(prev_cm[0], prev_cm[1], prev_cm[2], prev_cm[3]);
    G.BindFramebuffer(GL_FRAMEBUFFER, prev_fbo ? (GLuint)prev_fbo : g_target_fbo);
    G.Viewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (had_scissor) G.Enable(GL_SCISSOR_TEST);
    if (had_depth)   G.Enable(GL_DEPTH_TEST);
    if (had_stencil) G.Enable(GL_STENCIL_TEST);
    if (had_blend)   G.Enable(GL_BLEND);
    if (had_cull)    G.Enable(GL_CULL_FACE);
    G.BindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    G.ActiveTexture((GLenum)prev_act);
    G.BindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
    G.UseProgram((GLuint)prev_prog);
}

/* -------------------------------------------------------------------------
 * Shader source normalizer (GLES 1.00 <-> Desktop GL 2.1/3.0 compatibility)
 * ------------------------------------------------------------------------- */
static char *prepare_shader_source(GLenum type, const uint8_t *src, uint32_t slen)
{
    if (!g_is_desktop_gl) {
        /* Real native GLES2: add precision mediump float if missing in fragment shader */
        char *buf = malloc((size_t)slen + 64u);
        if (!buf) return NULL;
        int need_prec = (type == GL_FRAGMENT_SHADER &&
                         memmem(src, slen, "precision ", 10) == NULL &&
                         (slen < 8 || memcmp(src, "#version", 8) != 0));
        size_t off = 0;
        if (need_prec) {
            const char *hdr = "precision mediump float;\n";
            size_t hl = strlen(hdr);
            memcpy(buf, hdr, hl);
            off = hl;
        }
        memcpy(buf + off, src, slen);
        buf[off + slen] = '\0';
        return buf;
    }

    /* Desktop GL fallback: strip `precision ...;` lines and define precision qualifiers empty */
    const char *defs = "#define lowp\n#define mediump\n#define highp\n";
    size_t dlen = strlen(defs);
    char *out = malloc((size_t)slen + dlen + 64u);
    if (!out) return NULL;
    size_t w = 0;
    const char *p = (const char *)src;
    const char *end = p + slen;

    /* Preserve leading #version line if present */
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    if ((size_t)(end - p) >= 8 && memcmp(p, "#version", 8) == 0) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p + 1) : (size_t)(end - p);
        memcpy(out + w, p, llen);
        w += llen;
        p += llen;
    }
    memcpy(out + w, defs, dlen);
    w += dlen;

    while (p < end) {
        /* Strip `precision <qual> <type>;` statements cleanly without eating code after `;` */
        if ((size_t)(end - p) >= 10 && memcmp(p, "precision ", 10) == 0 &&
            (p == (const char *)src || p[-1] == '\n' || p[-1] == '\r' || p[-1] == ' ' || p[-1] == '\t' || p[-1] == ';')) {
            const char *semi = memchr(p, ';', (size_t)(end - p));
            if (semi && (size_t)(semi - p) < 40) {
                p = semi + 1;
                continue;
            }
        }
        out[w++] = *p++;
    }
    out[w] = '\0';
    return out;
}

/* -------------------------------------------------------------------------
 * Binary command-stream decoder (exact match to guest/hostgl/cmu_hostgl_proto.h)
 * ------------------------------------------------------------------------- */
static inline uint32_t rd_u32(const uint8_t *p, size_t o) { uint32_t v; memcpy(&v, p + o, 4); return v; }
static inline int32_t  rd_i32(const uint8_t *p, size_t o) { int32_t v;  memcpy(&v, p + o, 4); return v; }
static inline float    rd_f32(const uint8_t *p, size_t o) { float v;    memcpy(&v, p + o, 4); return v; }
static inline void     wr_u32(uint8_t *p, size_t o, uint32_t v) { memcpy(p + o, &v, 4); }
static inline void     wr_i32(uint8_t *p, size_t o, int32_t v)  { memcpy(p + o, &v, 4); }

static uint8_t *swizzle_bgra_to_rgba(const uint8_t *src, size_t n)
{
    uint8_t *out = malloc(n ? n : 1);
    if (!out) return NULL;
    for (size_t i = 0; i + 3 < n; i += 4) {
        out[i + 0] = src[i + 2];
        out[i + 1] = src[i + 1];
        out[i + 2] = src[i + 0];
        out[i + 3] = src[i + 3];
    }
    return out;
}

static uint32_t execute_batch(const uint8_t *cmd, size_t cmd_len, uint8_t *resp, uint32_t resp_cap)
{
    uint32_t resp_len = 0;
    size_t pos = 0;
    g_submit_count++;

    while (pos + 8u <= cmd_len) {
        uint32_t op = rd_u32(cmd, pos);
        uint32_t total = rd_u32(cmd, pos + 4);
        if (total < 8u || pos + total > cmd_len) break;
        const uint8_t *p = cmd + pos + 8u;
        size_t plen = total - 8u;

        switch (op) {
        case HGL_CMD_EGL_INIT: {
            int w = rd_i32(p, 0), h = rd_i32(p, 4);
            setup_target_fbo(w, h);
            G.BindFramebuffer(GL_FRAMEBUFFER, g_target_fbo);
            g_guest_bound_fbo = 0;
            G.Viewport(0, 0, g_fb_w, g_fb_h);
            break;
        }
        case HGL_CMD_EGL_SWAP: {
            G.Flush();
            g_swap_count++;
            present_to_window();
            break;
        }
        case HGL_CMD_VIEWPORT:
            G.Viewport(rd_i32(p, 0), rd_i32(p, 4), rd_i32(p, 8), rd_i32(p, 12));
            break;
        case HGL_CMD_SCISSOR:
            G.Scissor(rd_i32(p, 0), rd_i32(p, 4), rd_i32(p, 8), rd_i32(p, 12));
            break;
        case HGL_CMD_ENABLE:
            G.Enable(rd_u32(p, 0));
            break;
        case HGL_CMD_DISABLE:
            G.Disable(rd_u32(p, 0));
            break;
        case HGL_CMD_CLEAR_COLOR:
            G.ClearColor(rd_f32(p, 0), rd_f32(p, 4), rd_f32(p, 8), rd_f32(p, 12));
            break;
        case HGL_CMD_CLEAR_DEPTHF:
            if (G.ClearDepthf) G.ClearDepthf(rd_f32(p, 0));
            else if (G.ClearDepth) G.ClearDepth((double)rd_f32(p, 0));
            break;
        case HGL_CMD_CLEAR_STENCIL:
            G.ClearStencil(rd_i32(p, 0));
            break;
        case HGL_CMD_CLEAR:
            G.Clear(rd_u32(p, 0));
            break;
        case HGL_CMD_COLOR_MASK:
            G.ColorMask(rd_u32(p, 0) != 0, rd_u32(p, 4) != 0, rd_u32(p, 8) != 0, rd_u32(p, 12) != 0);
            break;
        case HGL_CMD_DEPTH_MASK:
            G.DepthMask(rd_u32(p, 0) != 0);
            break;
        case HGL_CMD_DEPTH_FUNC:
            G.DepthFunc(rd_u32(p, 0));
            break;
        case HGL_CMD_DEPTH_RANGEF:
            if (G.DepthRangef) G.DepthRangef(rd_f32(p, 0), rd_f32(p, 4));
            else if (G.DepthRange) G.DepthRange((double)rd_f32(p, 0), (double)rd_f32(p, 4));
            break;
        case HGL_CMD_CULL_FACE:
            G.CullFace(rd_u32(p, 0));
            break;
        case HGL_CMD_FRONT_FACE:
            G.FrontFace(rd_u32(p, 0));
            break;
        case HGL_CMD_POLYGON_OFFSET:
            G.PolygonOffset(rd_f32(p, 0), rd_f32(p, 4));
            break;
        case HGL_CMD_BLEND_COLOR:
            G.BlendColor(rd_f32(p, 0), rd_f32(p, 4), rd_f32(p, 8), rd_f32(p, 12));
            break;
        case HGL_CMD_BLEND_EQUATION_SEP:
            G.BlendEquationSeparate(rd_u32(p, 0), rd_u32(p, 4));
            break;
        case HGL_CMD_BLEND_FUNC_SEP:
            G.BlendFuncSeparate(rd_u32(p, 0), rd_u32(p, 4), rd_u32(p, 8), rd_u32(p, 12));
            break;
        case HGL_CMD_STENCIL_FUNC_SEP:
            G.StencilFuncSeparate(rd_u32(p, 0), rd_u32(p, 4), rd_i32(p, 8), rd_u32(p, 12));
            break;
        case HGL_CMD_STENCIL_OP_SEP:
            G.StencilOpSeparate(rd_u32(p, 0), rd_u32(p, 4), rd_u32(p, 8), rd_u32(p, 12));
            break;
        case HGL_CMD_STENCIL_MASK_SEP:
            G.StencilMaskSeparate(rd_u32(p, 0), rd_u32(p, 4));
            break;
        case HGL_CMD_HINT:
            G.Hint(rd_u32(p, 0), rd_u32(p, 4));
            break;
        case HGL_CMD_PIXEL_STOREI:
            G.PixelStorei(rd_u32(p, 0), rd_i32(p, 4));
            break;

        case HGL_CMD_GEN_BUFFERS: {
            uint32_t n = rd_u32(p, 0);
            for (uint32_t i = 0; i < n && (4u + (i + 1u) * 4u) <= plen; i++) {
                GLuint h = 0; G.GenBuffers(1, &h);
                idmap_put(&g_buffers, rd_u32(p, 4 + i * 4), h, 0);
            }
            break;
        }
        case HGL_CMD_DELETE_BUFFERS: {
            uint32_t n = rd_u32(p, 0);
            for (uint32_t i = 0; i < n && (4u + (i + 1u) * 4u) <= plen; i++) {
                GLuint h = idmap_del(&g_buffers, rd_u32(p, 4 + i * 4));
                if (h) G.DeleteBuffers(1, &h);
            }
            break;
        }
        case HGL_CMD_BIND_BUFFER: {
            uint32_t id = rd_u32(p, 4);
            G.BindBuffer(rd_u32(p, 0), id ? idmap_get(&g_buffers, id) : 0);
            break;
        }
        case HGL_CMD_BUFFER_DATA: {
            GLenum tgt = rd_u32(p, 0);
            uint32_t sz = rd_u32(p, 4);
            GLenum usage = rd_u32(p, 8);
            uint32_t has = rd_u32(p, 12);
            G.BufferData(tgt, (GLsizeiptr)sz, (has && 16u + sz <= plen) ? (p + 16) : NULL, usage);
            break;
        }
        case HGL_CMD_BUFFER_SUB_DATA: {
            GLenum tgt = rd_u32(p, 0);
            uint32_t off = rd_u32(p, 4);
            uint32_t sz = rd_u32(p, 8);
            if (12u + sz <= plen) G.BufferSubData(tgt, (GLintptr)off, (GLsizeiptr)sz, p + 12);
            break;
        }

        case HGL_CMD_GEN_TEXTURES: {
            uint32_t n = rd_u32(p, 0);
            for (uint32_t i = 0; i < n && (4u + (i + 1u) * 4u) <= plen; i++) {
                GLuint h = 0; G.GenTextures(1, &h);
                idmap_put(&g_textures, rd_u32(p, 4 + i * 4), h, 0);
            }
            break;
        }
        case HGL_CMD_DELETE_TEXTURES: {
            uint32_t n = rd_u32(p, 0);
            for (uint32_t i = 0; i < n && (4u + (i + 1u) * 4u) <= plen; i++) {
                GLuint h = idmap_del(&g_textures, rd_u32(p, 4 + i * 4));
                if (h) G.DeleteTextures(1, &h);
            }
            break;
        }
        case HGL_CMD_ACTIVE_TEXTURE:
            G.ActiveTexture(rd_u32(p, 0));
            break;
        case HGL_CMD_BIND_TEXTURE: {
            uint32_t id = rd_u32(p, 4);
            G.BindTexture(rd_u32(p, 0), id ? idmap_get(&g_textures, id) : 0);
            break;
        }
        case HGL_CMD_TEX_IMAGE_2D: {
            GLenum tgt = rd_u32(p, 0);
            GLint lvl = rd_i32(p, 4);
            GLint ifmt = rd_i32(p, 8);
            GLsizei w = rd_i32(p, 12), h = rd_i32(p, 16);
            GLint border = rd_i32(p, 20);
            GLenum fmt = rd_u32(p, 24), type = rd_u32(p, 28);
            uint32_t has = rd_u32(p, 32), blen = rd_u32(p, 36);
            uint8_t *swiz = NULL;
            const void *data = NULL;
            if (has && 40u + blen <= plen) {
                if (fmt == GL_BGRA_EXT) {
                    swiz = swizzle_bgra_to_rgba(p + 40, blen);
                    data = swiz;
                    fmt = GL_RGBA;
                } else {
                    data = p + 40;
                }
            } else {
                if (fmt == GL_BGRA_EXT) fmt = GL_RGBA;
                if (w > 0 && h > 0 && w <= 4096 && h <= 4096) {
                    /* Zero-init fresh offscreen FBO textures so drivers like llvmpipe don't expose uninitialized pixels */
                    swiz = calloc(1, (size_t)w * (size_t)h * 4u);
                    data = swiz;
                }
            }
            if (ifmt == (GLint)GL_BGRA_EXT) ifmt = GL_RGBA;
            G.TexImage2D(tgt, lvl, ifmt, w, h, border, fmt, type, data);
            free(swiz);
            break;
        }
        case HGL_CMD_TEX_SUB_IMAGE_2D: {
            GLenum tgt = rd_u32(p, 0);
            GLint lvl = rd_i32(p, 4), xo = rd_i32(p, 8), yo = rd_i32(p, 12);
            GLsizei w = rd_i32(p, 16), h = rd_i32(p, 20);
            GLenum fmt = rd_u32(p, 24), type = rd_u32(p, 28);
            uint32_t blen = rd_u32(p, 32);
            if (36u + blen <= plen) {
                uint8_t *swiz = NULL;
                const void *data = p + 36;
                if (fmt == GL_BGRA_EXT) {
                    swiz = swizzle_bgra_to_rgba(p + 36, blen);
                    data = swiz;
                    fmt = GL_RGBA;
                }
                G.TexSubImage2D(tgt, lvl, xo, yo, w, h, fmt, type, data);
                free(swiz);
            }
            break;
        }
        case HGL_CMD_COPY_TEX_SUB_IMAGE_2D:
            G.CopyTexSubImage2D(rd_u32(p, 0), rd_i32(p, 4), rd_i32(p, 8), rd_i32(p, 12),
                                rd_i32(p, 16), rd_i32(p, 20), rd_i32(p, 24), rd_i32(p, 28));
            break;
        case HGL_CMD_TEX_PARAMETERI:
            G.TexParameteri(rd_u32(p, 0), rd_u32(p, 4), rd_i32(p, 8));
            break;
        case HGL_CMD_TEX_PARAMETERF:
            G.TexParameterf(rd_u32(p, 0), rd_u32(p, 4), rd_f32(p, 8));
            break;
        case HGL_CMD_GENERATE_MIPMAP:
            G.GenerateMipmap(rd_u32(p, 0));
            break;

        case HGL_CMD_GEN_FRAMEBUFFERS: {
            uint32_t n = rd_u32(p, 0);
            for (uint32_t i = 0; i < n && (4u + (i + 1u) * 4u) <= plen; i++) {
                GLuint h = 0; G.GenFramebuffers(1, &h);
                idmap_put(&g_fbos, rd_u32(p, 4 + i * 4), h, 0);
            }
            break;
        }
        case HGL_CMD_DELETE_FRAMEBUFFERS: {
            uint32_t n = rd_u32(p, 0);
            for (uint32_t i = 0; i < n && (4u + (i + 1u) * 4u) <= plen; i++) {
                GLuint h = idmap_del(&g_fbos, rd_u32(p, 4 + i * 4));
                if (h) G.DeleteFramebuffers(1, &h);
            }
            break;
        }
        case HGL_CMD_BIND_FRAMEBUFFER: {
            GLenum tgt = rd_u32(p, 0);
            uint32_t id = rd_u32(p, 4);
            g_guest_bound_fbo = id;
            GLuint h = id ? idmap_get(&g_fbos, id) : g_target_fbo;
            G.BindFramebuffer(tgt, h);
            break;
        }
        case HGL_CMD_FRAMEBUFFER_TEXTURE_2D: {
            uint32_t tid = rd_u32(p, 12);
            G.FramebufferTexture2D(rd_u32(p, 0), rd_u32(p, 4), rd_u32(p, 8),
                                   tid ? idmap_get(&g_textures, tid) : 0, rd_i32(p, 16));
            break;
        }
        case HGL_CMD_FRAMEBUFFER_RENDERBUFFER: {
            uint32_t rbid = rd_u32(p, 12);
            G.FramebufferRenderbuffer(rd_u32(p, 0), rd_u32(p, 4), rd_u32(p, 8),
                                      rbid ? idmap_get(&g_rbos, rbid) : 0);
            break;
        }
        case HGL_CMD_GEN_RENDERBUFFERS: {
            uint32_t n = rd_u32(p, 0);
            for (uint32_t i = 0; i < n && (4u + (i + 1u) * 4u) <= plen; i++) {
                GLuint h = 0; G.GenRenderbuffers(1, &h);
                idmap_put(&g_rbos, rd_u32(p, 4 + i * 4), h, 0);
            }
            break;
        }
        case HGL_CMD_DELETE_RENDERBUFFERS: {
            uint32_t n = rd_u32(p, 0);
            for (uint32_t i = 0; i < n && (4u + (i + 1u) * 4u) <= plen; i++) {
                GLuint h = idmap_del(&g_rbos, rd_u32(p, 4 + i * 4));
                if (h) G.DeleteRenderbuffers(1, &h);
            }
            break;
        }
        case HGL_CMD_BIND_RENDERBUFFER: {
            uint32_t id = rd_u32(p, 4);
            G.BindRenderbuffer(rd_u32(p, 0), id ? idmap_get(&g_rbos, id) : 0);
            break;
        }
        case HGL_CMD_RENDERBUFFER_STORAGE: {
            GLenum tgt = rd_u32(p, 0), ifmt = rd_u32(p, 4);
            if (ifmt == GL_RGBA || (g_is_desktop_gl && (ifmt == GL_RGBA4 || ifmt == GL_RGB5_A1))) ifmt = GL_RGBA8;
            else if (ifmt == GL_RGB || (g_is_desktop_gl && ifmt == GL_RGB565)) ifmt = GL_RGB8;
            else if (g_is_desktop_gl && ifmt == GL_DEPTH_COMPONENT16) ifmt = GL_DEPTH_COMPONENT24;
            G.RenderbufferStorage(tgt, ifmt, rd_i32(p, 8), rd_i32(p, 12));
            break;
        }

        case HGL_CMD_CREATE_SHADER: {
            uint32_t id = rd_u32(p, 0);
            GLenum stype = rd_u32(p, 4);
            GLuint h = G.CreateShader(stype);
            idmap_put(&g_shaders, id, h, stype);
            break;
        }
        case HGL_CMD_DELETE_SHADER: {
            GLuint h = idmap_del(&g_shaders, rd_u32(p, 0));
            if (h) G.DeleteShader(h);
            break;
        }
        case HGL_CMD_SHADER_SOURCE: {
            uint32_t id = rd_u32(p, 0), slen = rd_u32(p, 4);
            IdEntry *e = idmap_find(&g_shaders, id);
            if (e && 8u + slen <= plen) {
                char *src = prepare_shader_source(e->extra, p + 8, slen);
                if (src) {
                    const GLchar *arr[1] = { src };
                    G.ShaderSource(e->val, 1, arr, NULL);
                    free(src);
                }
            }
            break;
        }
        case HGL_CMD_COMPILE_SHADER: {
            GLuint h = idmap_get(&g_shaders, rd_u32(p, 0));
            if (h) {
                G.CompileShader(h);
                GLint ok = 0;
                G.GetShaderiv(h, GL_COMPILE_STATUS, &ok);
                if (!ok) {
                    char log[512]; GLsizei n = 0;
                    G.GetShaderInfoLog(h, sizeof(log) - 1, &n, log);
                    log[n] = '\0';
                    fprintf(stderr, "[HostGL] shader compile error: %s\n", log);
                }
            }
            break;
        }
        case HGL_CMD_CREATE_PROGRAM: {
            idmap_put(&g_programs, rd_u32(p, 0), G.CreateProgram(), 0);
            break;
        }
        case HGL_CMD_DELETE_PROGRAM: {
            GLuint h = idmap_del(&g_programs, rd_u32(p, 0));
            if (h) G.DeleteProgram(h);
            break;
        }
        case HGL_CMD_ATTACH_SHADER: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            GLuint sh = idmap_get(&g_shaders, rd_u32(p, 4));
            if (pr && sh) G.AttachShader(pr, sh);
            break;
        }
        case HGL_CMD_DETACH_SHADER: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            GLuint sh = idmap_get(&g_shaders, rd_u32(p, 4));
            if (pr && sh) G.DetachShader(pr, sh);
            break;
        }
        case HGL_CMD_BIND_ATTRIB_LOCATION: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            GLuint idx = rd_u32(p, 4);
            uint32_t nlen = rd_u32(p, 8);
            if (pr && 12u + nlen <= plen) {
                char nm[256];
                size_t c = nlen < sizeof(nm) - 1 ? nlen : sizeof(nm) - 1;
                memcpy(nm, p + 12, c); nm[c] = '\0';
                G.BindAttribLocation(pr, idx, nm);
            }
            break;
        }
        case HGL_CMD_LINK_PROGRAM: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            if (pr) {
                G.LinkProgram(pr);
                GLint ok = 0;
                G.GetProgramiv(pr, GL_LINK_STATUS, &ok);
                if (!ok) {
                    char log[512]; GLsizei n = 0;
                    G.GetProgramInfoLog(pr, sizeof(log) - 1, &n, log);
                    log[n] = '\0';
                    fprintf(stderr, "[HostGL] program link error: %s\n", log);
                }
            }
            break;
        }
        case HGL_CMD_VALIDATE_PROGRAM: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            if (pr) G.ValidateProgram(pr);
            break;
        }
        case HGL_CMD_USE_PROGRAM: {
            uint32_t id = rd_u32(p, 0);
            G.UseProgram(id ? idmap_get(&g_programs, id) : 0);
            break;
        }

        case HGL_CMD_ENABLE_VERTEX_ATTRIB_ARRAY:
            G.EnableVertexAttribArray(rd_u32(p, 0));
            break;
        case HGL_CMD_DISABLE_VERTEX_ATTRIB_ARRAY:
            G.DisableVertexAttribArray(rd_u32(p, 0));
            break;
        case HGL_CMD_VERTEX_ATTRIB_POINTER:
            G.VertexAttribPointer(rd_u32(p, 0), rd_i32(p, 4), rd_u32(p, 8),
                                  rd_u32(p, 12) != 0, rd_i32(p, 16),
                                  (const void *)(uintptr_t)rd_u32(p, 20));
            break;
        case HGL_CMD_VERTEX_ATTRIB_4F:
            G.VertexAttrib4f(rd_u32(p, 0), rd_f32(p, 4), rd_f32(p, 8), rd_f32(p, 12), rd_f32(p, 16));
            break;
        case HGL_CMD_UNIFORM_FV: {
            GLint loc = rd_i32(p, 0);
            uint32_t comps = rd_u32(p, 4), cnt = rd_u32(p, 8);
            if (loc >= 0 && 12u + (size_t)cnt * comps * 4u <= plen) {
                const GLfloat *fv = (const GLfloat *)(p + 12);
                if (comps == 1) G.Uniform1fv(loc, (GLsizei)cnt, fv);
                else if (comps == 2) G.Uniform2fv(loc, (GLsizei)cnt, fv);
                else if (comps == 3) G.Uniform3fv(loc, (GLsizei)cnt, fv);
                else if (comps == 4) G.Uniform4fv(loc, (GLsizei)cnt, fv);
            }
            break;
        }
        case HGL_CMD_UNIFORM_IV: {
            GLint loc = rd_i32(p, 0);
            uint32_t comps = rd_u32(p, 4), cnt = rd_u32(p, 8);
            if (loc >= 0 && 12u + (size_t)cnt * comps * 4u <= plen) {
                const GLint *iv = (const GLint *)(p + 12);
                if (comps == 1) G.Uniform1iv(loc, (GLsizei)cnt, iv);
                else if (comps == 2) G.Uniform2iv(loc, (GLsizei)cnt, iv);
                else if (comps == 3) G.Uniform3iv(loc, (GLsizei)cnt, iv);
                else if (comps == 4) G.Uniform4iv(loc, (GLsizei)cnt, iv);
            }
            break;
        }
        case HGL_CMD_UNIFORM_MATRIX_FV: {
            GLint loc = rd_i32(p, 0);
            uint32_t dim = rd_u32(p, 4), cnt = rd_u32(p, 8);
            GLboolean tr = rd_u32(p, 12) != 0;
            if (loc >= 0 && 16u + (size_t)cnt * dim * dim * 4u <= plen) {
                const GLfloat *fv = (const GLfloat *)(p + 16);
                if (dim == 2) G.UniformMatrix2fv(loc, (GLsizei)cnt, tr, fv);
                else if (dim == 3) G.UniformMatrix3fv(loc, (GLsizei)cnt, tr, fv);
                else if (dim == 4) G.UniformMatrix4fv(loc, (GLsizei)cnt, tr, fv);
            }
            break;
        }

        case HGL_CMD_DRAW_ARRAYS:
            G.DrawArrays(rd_u32(p, 0), rd_i32(p, 4), rd_i32(p, 8));
            break;
        case HGL_CMD_DRAW_ELEMENTS:
            G.DrawElements(rd_u32(p, 0), rd_i32(p, 4), rd_u32(p, 8),
                           (const void *)(uintptr_t)rd_u32(p, 12));
            break;
        case HGL_CMD_FLUSH:
            G.Flush();
            break;
        case HGL_CMD_FINISH:
            G.Finish();
            break;

        /* Synchronous queries */
        case HGL_CMD_GET_ERROR:
            if (resp && resp_cap >= 4) { wr_u32(resp, 0, G.GetError()); resp_len = 4; }
            break;
        case HGL_CMD_GET_SHADERIV: {
            GLuint h = idmap_get(&g_shaders, rd_u32(p, 0));
            GLint v = 0;
            if (h) G.GetShaderiv(h, rd_u32(p, 4), &v);
            if (resp && resp_cap >= 4) { wr_i32(resp, 0, v); resp_len = 4; }
            break;
        }
        case HGL_CMD_GET_SHADER_INFO_LOG: {
            GLuint h = idmap_get(&g_shaders, rd_u32(p, 0));
            if (resp && resp_cap >= 4) {
                GLsizei len = 0;
                if (h && resp_cap > 4) G.GetShaderInfoLog(h, (GLsizei)(resp_cap - 4), &len, (GLchar *)(resp + 4));
                wr_u32(resp, 0, (uint32_t)len);
                resp_len = 4u + (uint32_t)len;
            }
            break;
        }
        case HGL_CMD_GET_PROGRAMIV: {
            GLuint h = idmap_get(&g_programs, rd_u32(p, 0));
            GLint v = 0;
            if (h) G.GetProgramiv(h, rd_u32(p, 4), &v);
            if (resp && resp_cap >= 4) { wr_i32(resp, 0, v); resp_len = 4; }
            break;
        }
        case HGL_CMD_GET_PROGRAM_INFO_LOG: {
            GLuint h = idmap_get(&g_programs, rd_u32(p, 0));
            if (resp && resp_cap >= 4) {
                GLsizei len = 0;
                if (h && resp_cap > 4) G.GetProgramInfoLog(h, (GLsizei)(resp_cap - 4), &len, (GLchar *)(resp + 4));
                wr_u32(resp, 0, (uint32_t)len);
                resp_len = 4u + (uint32_t)len;
            }
            break;
        }
        case HGL_CMD_GET_ATTRIB_LOCATION: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            uint32_t nlen = rd_u32(p, 4);
            GLint loc = -1;
            if (pr && 8u + nlen <= plen) {
                char nm[256];
                size_t c = nlen < sizeof(nm) - 1 ? nlen : sizeof(nm) - 1;
                memcpy(nm, p + 8, c); nm[c] = '\0';
                loc = G.GetAttribLocation(pr, nm);
            }
            if (resp && resp_cap >= 4) { wr_i32(resp, 0, loc); resp_len = 4; }
            break;
        }
        case HGL_CMD_GET_UNIFORM_LOCATION: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            uint32_t nlen = rd_u32(p, 4);
            GLint loc = -1;
            if (pr && 8u + nlen <= plen) {
                char nm[256];
                size_t c = nlen < sizeof(nm) - 1 ? nlen : sizeof(nm) - 1;
                memcpy(nm, p + 8, c); nm[c] = '\0';
                loc = G.GetUniformLocation(pr, nm);
            }
            if (resp && resp_cap >= 4) { wr_i32(resp, 0, loc); resp_len = 4; }
            break;
        }
        case HGL_CMD_GET_ACTIVE_ATTRIB:
        case HGL_CMD_GET_ACTIVE_UNIFORM: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            GLuint idx = rd_u32(p, 4);
            GLsizei nlen = 0; GLint sz = 0; GLenum tp = 0;
            char nm[256] = {0};
            if (pr) {
                if (op == HGL_CMD_GET_ACTIVE_ATTRIB)
                    G.GetActiveAttrib(pr, idx, sizeof(nm) - 1, &nlen, &sz, &tp, nm);
                else
                    G.GetActiveUniform(pr, idx, sizeof(nm) - 1, &nlen, &sz, &tp, nm);
            }
            if (resp && resp_cap >= 12) {
                uint32_t copy = (uint32_t)nlen;
                if (12u + copy > resp_cap) copy = resp_cap - 12u;
                wr_i32(resp, 0, sz);
                wr_u32(resp, 4, tp);
                wr_u32(resp, 8, copy);
                if (copy > 0) memcpy(resp + 12, nm, copy);
                resp_len = 12u + copy;
            }
            break;
        }
        case HGL_CMD_CHECK_FRAMEBUFFER_STATUS: {
            GLenum st = G.CheckFramebufferStatus(rd_u32(p, 0));
            if (resp && resp_cap >= 4) { wr_u32(resp, 0, st); resp_len = 4; }
            break;
        }
        case HGL_CMD_GET_RENDERBUFFER_PARAMIV: {
            GLint v = 0;
            G.GetRenderbufferParameteriv(rd_u32(p, 0), rd_u32(p, 4), &v);
            if (resp && resp_cap >= 4) { wr_i32(resp, 0, v); resp_len = 4; }
            break;
        }
        case HGL_CMD_READ_PIXELS: {
            GLint x = rd_i32(p, 0), y = rd_i32(p, 4);
            GLsizei w = rd_i32(p, 8), h = rd_i32(p, 12);
            GLenum fmt = rd_u32(p, 16), type = rd_u32(p, 20);
            if (resp && resp_cap >= 4) {
                uint64_t need = (w > 0 && h > 0) ? (uint64_t)w * (uint64_t)h * 4u : 0u;
                if (need > 0 && 4u + need <= resp_cap) {
                    G.ReadPixels(x, y, w, h, fmt, type, resp + 4);
                    wr_u32(resp, 0, (uint32_t)need);
                    resp_len = 4u + (uint32_t)need;
                } else {
                    wr_u32(resp, 0, 0);
                    resp_len = 4;
                }
            }
            break;
        }
        case HGL_CMD_GET_UNIFORM_FV:
        case HGL_CMD_GET_UNIFORM_IV: {
            GLuint pr = idmap_get(&g_programs, rd_u32(p, 0));
            GLint loc = rd_i32(p, 4);
            if (resp && resp_cap >= 20) {
                if (pr && loc >= 0) {
                    wr_u32(resp, 0, 4);
                    if (op == HGL_CMD_GET_UNIFORM_FV) {
                        GLfloat vals[4] = {0}; G.GetUniformfv(pr, loc, vals);
                        memcpy(resp + 4, vals, 16);
                    } else {
                        GLint vals[4] = {0}; G.GetUniformiv(pr, loc, vals);
                        memcpy(resp + 4, vals, 16);
                    }
                    resp_len = 20;
                } else {
                    wr_u32(resp, 0, 0);
                    resp_len = 4;
                }
            }
            break;
        }
        default:
            break;
        }
        pos += total;
    }
    return resp_len;
}

/* -------------------------------------------------------------------------
 * GL proc loading helper
 * ------------------------------------------------------------------------- */
typedef void *(*GetProcFn)(const char *);

static int load_gl_procs(GetProcFn get_proc, void *lib_fallback)
{
    #define LOAD_GL(field, name) do { \
        void *fn = get_proc ? get_proc(name) : NULL; \
        if (!fn && lib_fallback) fn = dlsym(lib_fallback, name); \
        *(void **)(&G.field) = fn; \
    } while (0)

    LOAD_GL(Viewport, "glViewport");
    LOAD_GL(Scissor, "glScissor");
    LOAD_GL(Enable, "glEnable");
    LOAD_GL(Disable, "glDisable");
    LOAD_GL(IsEnabled, "glIsEnabled");
    LOAD_GL(ClearColor, "glClearColor");
    LOAD_GL(ClearDepthf, "glClearDepthf");
    LOAD_GL(ClearDepth, "glClearDepth");
    LOAD_GL(ClearStencil, "glClearStencil");
    LOAD_GL(Clear, "glClear");
    LOAD_GL(ColorMask, "glColorMask");
    LOAD_GL(DepthMask, "glDepthMask");
    LOAD_GL(DepthFunc, "glDepthFunc");
    LOAD_GL(DepthRangef, "glDepthRangef");
    LOAD_GL(DepthRange, "glDepthRange");
    LOAD_GL(CullFace, "glCullFace");
    LOAD_GL(FrontFace, "glFrontFace");
    LOAD_GL(PolygonOffset, "glPolygonOffset");
    LOAD_GL(BlendColor, "glBlendColor");
    LOAD_GL(BlendEquationSeparate, "glBlendEquationSeparate");
    LOAD_GL(BlendFuncSeparate, "glBlendFuncSeparate");
    LOAD_GL(StencilFuncSeparate, "glStencilFuncSeparate");
    LOAD_GL(StencilOpSeparate, "glStencilOpSeparate");
    LOAD_GL(StencilMaskSeparate, "glStencilMaskSeparate");
    LOAD_GL(Hint, "glHint");
    LOAD_GL(PixelStorei, "glPixelStorei");
    LOAD_GL(GenBuffers, "glGenBuffers");
    LOAD_GL(DeleteBuffers, "glDeleteBuffers");
    LOAD_GL(BindBuffer, "glBindBuffer");
    LOAD_GL(BufferData, "glBufferData");
    LOAD_GL(BufferSubData, "glBufferSubData");
    LOAD_GL(GenTextures, "glGenTextures");
    LOAD_GL(DeleteTextures, "glDeleteTextures");
    LOAD_GL(ActiveTexture, "glActiveTexture");
    LOAD_GL(BindTexture, "glBindTexture");
    LOAD_GL(TexImage2D, "glTexImage2D");
    LOAD_GL(TexSubImage2D, "glTexSubImage2D");
    LOAD_GL(CopyTexSubImage2D, "glCopyTexSubImage2D");
    LOAD_GL(TexParameteri, "glTexParameteri");
    LOAD_GL(TexParameterf, "glTexParameterf");
    LOAD_GL(GenerateMipmap, "glGenerateMipmap");
    LOAD_GL(GenFramebuffers, "glGenFramebuffers");
    LOAD_GL(DeleteFramebuffers, "glDeleteFramebuffers");
    LOAD_GL(BindFramebuffer, "glBindFramebuffer");
    LOAD_GL(FramebufferTexture2D, "glFramebufferTexture2D");
    LOAD_GL(FramebufferRenderbuffer, "glFramebufferRenderbuffer");
    LOAD_GL(GenRenderbuffers, "glGenRenderbuffers");
    LOAD_GL(DeleteRenderbuffers, "glDeleteRenderbuffers");
    LOAD_GL(BindRenderbuffer, "glBindRenderbuffer");
    LOAD_GL(RenderbufferStorage, "glRenderbufferStorage");
    LOAD_GL(CreateShader, "glCreateShader");
    LOAD_GL(DeleteShader, "glDeleteShader");
    LOAD_GL(ShaderSource, "glShaderSource");
    LOAD_GL(CompileShader, "glCompileShader");
    LOAD_GL(CreateProgram, "glCreateProgram");
    LOAD_GL(DeleteProgram, "glDeleteProgram");
    LOAD_GL(AttachShader, "glAttachShader");
    LOAD_GL(DetachShader, "glDetachShader");
    LOAD_GL(BindAttribLocation, "glBindAttribLocation");
    LOAD_GL(LinkProgram, "glLinkProgram");
    LOAD_GL(ValidateProgram, "glValidateProgram");
    LOAD_GL(UseProgram, "glUseProgram");
    LOAD_GL(EnableVertexAttribArray, "glEnableVertexAttribArray");
    LOAD_GL(DisableVertexAttribArray, "glDisableVertexAttribArray");
    LOAD_GL(VertexAttribPointer, "glVertexAttribPointer");
    LOAD_GL(VertexAttrib4f, "glVertexAttrib4f");
    LOAD_GL(Uniform1fv, "glUniform1fv");
    LOAD_GL(Uniform2fv, "glUniform2fv");
    LOAD_GL(Uniform3fv, "glUniform3fv");
    LOAD_GL(Uniform4fv, "glUniform4fv");
    LOAD_GL(Uniform1iv, "glUniform1iv");
    LOAD_GL(Uniform2iv, "glUniform2iv");
    LOAD_GL(Uniform3iv, "glUniform3iv");
    LOAD_GL(Uniform4iv, "glUniform4iv");
    LOAD_GL(UniformMatrix2fv, "glUniformMatrix2fv");
    LOAD_GL(UniformMatrix3fv, "glUniformMatrix3fv");
    LOAD_GL(UniformMatrix4fv, "glUniformMatrix4fv");
    LOAD_GL(DrawArrays, "glDrawArrays");
    LOAD_GL(DrawElements, "glDrawElements");
    LOAD_GL(Flush, "glFlush");
    LOAD_GL(Finish, "glFinish");
    LOAD_GL(GetError, "glGetError");
    LOAD_GL(GetBooleanv, "glGetBooleanv");
    LOAD_GL(GetIntegerv, "glGetIntegerv");
    LOAD_GL(GetFloatv, "glGetFloatv");
    LOAD_GL(GetVertexAttribiv, "glGetVertexAttribiv");
    LOAD_GL(GetVertexAttribPointerv, "glGetVertexAttribPointerv");
    LOAD_GL(GetString, "glGetString");
    LOAD_GL(GetShaderiv, "glGetShaderiv");
    LOAD_GL(GetShaderInfoLog, "glGetShaderInfoLog");
    LOAD_GL(GetProgramiv, "glGetProgramiv");
    LOAD_GL(GetProgramInfoLog, "glGetProgramInfoLog");
    LOAD_GL(GetAttribLocation, "glGetAttribLocation");
    LOAD_GL(GetUniformLocation, "glGetUniformLocation");
    LOAD_GL(GetActiveAttrib, "glGetActiveAttrib");
    LOAD_GL(GetActiveUniform, "glGetActiveUniform");
    LOAD_GL(CheckFramebufferStatus, "glCheckFramebufferStatus");
    LOAD_GL(GetRenderbufferParameteriv, "glGetRenderbufferParameteriv");
    LOAD_GL(ReadPixels, "glReadPixels");
    LOAD_GL(GetUniformfv, "glGetUniformfv");
    LOAD_GL(GetUniformiv, "glGetUniformiv");
    LOAD_GL(BlitFramebuffer, "glBlitFramebuffer");
    #undef LOAD_GL

    if (!G.Viewport || !G.GenFramebuffers || !G.CreateShader || !G.DrawArrays) {
        return -1;
    }
    const char *ver = G.GetString ? (const char *)G.GetString(GL_VERSION) : "";
    const char *ren = G.GetString ? (const char *)G.GetString(GL_RENDERER) : "";
    g_is_desktop_gl = (ver && strstr(ver, "OpenGL ES") == NULL) ? 1 : 0;
    fprintf(stderr, "[HostGL] GL ready: version='%s' renderer='%s' mode=%s\n",
            ver ? ver : "?", ren ? ren : "?", g_is_desktop_gl ? "DesktopGL" : "NativeGLES2");
    return 0;
}

/* -------------------------------------------------------------------------
 * Backend 1: SDL2 native Wayland / X11 + EGL/GLES2 (preferred on Pop!_OS COSMIC)
 * ------------------------------------------------------------------------- */
#define SDL_INIT_VIDEO 0x00000020u
#define SDL_WINDOW_FULLSCREEN    0x00000001u
#define SDL_WINDOW_OPENGL        0x00000002u
#define SDL_WINDOW_RESIZABLE     0x00000020u
#define SDL_WINDOW_MAXIMIZED     0x00000080u
#define SDL_WINDOW_ALLOW_HIGHDPI 0x00002000u
#define SDL_WINDOWPOS_CENTERED   0x2FFF0000
#define SDL_GL_RED_SIZE 0
#define SDL_GL_GREEN_SIZE 1
#define SDL_GL_BLUE_SIZE 2
#define SDL_GL_ALPHA_SIZE 3
#define SDL_GL_DOUBLEBUFFER 5
#define SDL_GL_DEPTH_SIZE 6
#define SDL_GL_STENCIL_SIZE 7
#define SDL_GL_CONTEXT_MAJOR_VERSION 17
#define SDL_GL_CONTEXT_MINOR_VERSION 18
#define SDL_GL_CONTEXT_PROFILE_MASK 21
#define SDL_GL_CONTEXT_PROFILE_ES 0x0004
#define SDL_QUIT 0x100
#define SDL_WINDOWEVENT 0x200
#define SDL_WINDOWEVENT_EXPOSED 3
#define SDL_WINDOWEVENT_RESIZED 5
#define SDL_WINDOWEVENT_SIZE_CHANGED 6
#define SDL_KEYDOWN 0x300
#define SDL_KEYUP 0x301
#define SDL_MOUSEMOTION 0x400
#define SDL_MOUSEBUTTONDOWN 0x401
#define SDL_MOUSEBUTTONUP 0x402
#define SDL_MOUSEWHEEL 0x403

/* Minimal SDL_Event layout (SDL2 ABI: 56-byte union) */
typedef union {
    uint32_t type;
    struct { uint32_t type, timestamp, windowID; uint8_t event, p1, p2, p3; int32_t data1, data2; } window;
    struct { uint32_t type, timestamp, windowID; uint8_t state, repeat, p2, p3; int32_t scancode, sym; uint16_t mod; } key;
    struct { uint32_t type, timestamp, windowID, which; uint32_t state; int32_t x, y, xrel, yrel; } motion;
    struct { uint32_t type, timestamp, windowID, which; uint8_t button, state, clicks, p1; int32_t x, y; } button;
    struct { uint32_t type, timestamp, windowID, which; int32_t x, y; uint32_t direction; } wheel;
    uint8_t pad[64];
} MinSdlEvent;

static void *g_sdl_lib = NULL;
static void *g_sdl_win = NULL;
static void *g_sdl_ctx = NULL;
static int (*pSDL_Init)(uint32_t);
static void (*pSDL_Quit)(void);
static int (*pSDL_SetHint)(const char *, const char *);
static int (*pSDL_GL_SetAttribute)(int, int);
static void *(*pSDL_CreateWindow)(const char *, int, int, int, int, uint32_t);
static void *(*pSDL_GL_CreateContext)(void *);
static int (*pSDL_GL_SetSwapInterval)(int);
static void (*pSDL_GL_SwapWindow)(void *);
static void (*pSDL_GL_GetDrawableSize)(void *, int *, int *);
static void (*pSDL_GetWindowSize)(void *, int *, int *);
static void (*pSDL_SetWindowSize)(void *, int, int);
static uint32_t (*pSDL_GetWindowFlags)(void *);
static void *(*pSDL_GL_GetProcAddress)(const char *);
static int (*pSDL_PollEvent)(MinSdlEvent *);

static int g_init_win_w = 800;
static int g_init_win_h = 480;
static int g_sdl_init_size_fixed = 0;
static int g_sdl_last_w = 800;
static int g_sdl_last_h = 480;
static int g_sdl_snap_pending = 0;
static int g_sdl_rejected_w = 0;
static int g_sdl_rejected_h = 0;

static void sdl_sync_size(void)
{
    if (g_sdl_win && pSDL_GL_GetDrawableSize) {
        pSDL_GL_GetDrawableSize(g_sdl_win, &g_win_w, &g_win_h);
    }
}

static void sdl_swap(void)
{
    if (g_sdl_win && pSDL_GL_SwapWindow) {
        pSDL_GL_SwapWindow(g_sdl_win);
    }
}

static int sdl_sym_to_linux_key(int32_t sym)
{
    switch (sym) {
    case 13: /* SDLK_RETURN */
    case 32: /* SDLK_SPACE */     return LKEY_ENTER;
    case 8:  /* SDLK_BACKSPACE */ return LKEY_BACKSPACE;
    case 27: /* SDLK_ESCAPE */    return LKEY_ESC;
    case 'm': case 'M': case ']': return LKEY_M;
    case 'n': case 'N': case '[': return LKEY_N;
    case 'h': case 'H':           return LKEY_HOME;
    case (1 << 30) | 74: /* SDLK_HOME */  return LKEY_HOME;
    case (1 << 30) | 79: /* SDLK_RIGHT */ return LKEY_RIGHT;
    case (1 << 30) | 80: /* SDLK_LEFT */  return LKEY_LEFT;
    case (1 << 30) | 81: /* SDLK_DOWN */  return LKEY_DOWN;
    case (1 << 30) | 82: /* SDLK_UP */    return LKEY_UP;
    default: return -1;
    }
}

static void save_hotkey_screenshot(void)
{
    char out[320];
    snprintf(out, sizeof(out), "%s/cmu-frame-%04d.png", g_screenshot_dir, ++g_screenshot_seq);
    if (save_fbo_png(out) == 0) {
        fprintf(stderr, "[HostGL] saved screenshot: %s\n", out);
    }
}

static void sdl_pump_events(void)
{
    if (!pSDL_PollEvent) return;
    MinSdlEvent ev;
    while (pSDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            g_quit = 1;
        } else if (ev.type == SDL_WINDOWEVENT &&
                   (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                    ev.window.event == SDL_WINDOWEVENT_RESIZED ||
                    ev.window.event == SDL_WINDOWEVENT_EXPOSED)) {
            if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && pSDL_SetWindowSize) {
                int nw = ev.window.data1;
                int nh = ev.window.data2;
                /* On Wayland/COSMIC, initial configure can subtract the titlebar
                 * height (~36px) from the requested client height, producing
                 * pillarbox black bars (e.g. 800x444). Restore the requested
                 * 5:3 client area once on startup. */
                if (!g_sdl_init_size_fixed && nw == g_init_win_w &&
                    nh > 0 && nh < g_init_win_h && (g_init_win_h - nh) <= 96) {
                    g_sdl_init_size_fixed = 1;
                    g_sdl_snap_pending = 1;
                    g_sdl_rejected_w = nw;
                    g_sdl_rejected_h = nh;
                    g_sdl_last_w = g_init_win_w;
                    g_sdl_last_h = g_init_win_h;
                    pSDL_SetWindowSize(g_sdl_win, g_init_win_w, g_init_win_h);
                } else if (nw > 0 && nh > 0) {
                    g_sdl_init_size_fixed = 1;
                    uint32_t wf = pSDL_GetWindowFlags ? pSDL_GetWindowFlags(g_sdl_win) : 0;
                    long long diff = (long long)nw * g_fb_h - (long long)nh * g_fb_w;
                    if (diff < 0) diff = -diff;
                    if (!(wf & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)) && diff > g_fb_w) {
                        if (g_sdl_snap_pending && nw == g_sdl_rejected_w && nh == g_sdl_rejected_h) {
                            /* Compositor forced this size (e.g. tiled); stop snapping. */
                            g_sdl_snap_pending = 0;
                            g_sdl_last_w = nw;
                            g_sdl_last_h = nh;
                        } else {
                            int dw = nw - g_sdl_last_w; if (dw < 0) dw = -dw;
                            int dh = nh - g_sdl_last_h; if (dh < 0) dh = -dh;
                            int tw, th;
                            if (dw >= dh) {
                                tw = nw < 200 ? 200 : nw;
                                th = (int)(((double)tw * g_fb_h) / (double)g_fb_w + 0.5);
                            } else {
                                th = nh < 120 ? 120 : nh;
                                tw = (int)(((double)th * g_fb_w) / (double)g_fb_h + 0.5);
                            }
                            g_sdl_snap_pending = 1;
                            g_sdl_rejected_w = nw;
                            g_sdl_rejected_h = nh;
                            g_sdl_last_w = tw;
                            g_sdl_last_h = th;
                            pSDL_SetWindowSize(g_sdl_win, tw, th);
                        }
                    } else {
                        g_sdl_snap_pending = 0;
                        g_sdl_last_w = nw;
                        g_sdl_last_h = nh;
                    }
                }
            }
            sdl_sync_size();
            present_to_window();
        } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == 1) {
            int sw = g_win_w, sh = g_win_h;
            if (pSDL_GetWindowSize) pSDL_GetWindowSize(g_sdl_win, &sw, &sh);
            int mx = sw > 0 ? (ev.button.x * g_win_w) / sw : ev.button.x;
            int my = sh > 0 ? (ev.button.y * g_win_h) / sh : ev.button.y;
            int fx, fy;
            if (window_to_fb_coords(mx, my, &fx, &fy)) inject_touch_down(fx, fy);
        } else if (ev.type == SDL_MOUSEMOTION && g_touch_down) {
            int sw = g_win_w, sh = g_win_h;
            if (pSDL_GetWindowSize) pSDL_GetWindowSize(g_sdl_win, &sw, &sh);
            int mx = sw > 0 ? (ev.motion.x * g_win_w) / sw : ev.motion.x;
            int my = sh > 0 ? (ev.motion.y * g_win_h) / sh : ev.motion.y;
            int fx, fy;
            if (window_to_fb_coords(mx, my, &fx, &fy)) inject_touch_move(fx, fy);
        } else if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == 1) {
            inject_touch_up();
        } else if (ev.type == SDL_MOUSEWHEEL) {
            if (ev.wheel.y > 0) inject_key_tap(LKEY_N);
            else if (ev.wheel.y < 0) inject_key_tap(LKEY_M);
        } else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
            if (ev.type == SDL_KEYDOWN && !ev.key.repeat && ev.key.sym == ((1 << 30) | 69)) { /* F12 */
                save_hotkey_screenshot();
            } else {
                int lk = sdl_sym_to_linux_key(ev.key.sym);
                if (lk > 0) inject_key(lk, ev.type == SDL_KEYDOWN);
            }
        }
    }
}

static int try_init_sdl2(const char *title, double scale)
{
    g_sdl_lib = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!g_sdl_lib) return -1;
    *(void **)&pSDL_Init = dlsym(g_sdl_lib, "SDL_Init");
    *(void **)&pSDL_Quit = dlsym(g_sdl_lib, "SDL_Quit");
    *(void **)&pSDL_SetHint = dlsym(g_sdl_lib, "SDL_SetHint");
    *(void **)&pSDL_GL_SetAttribute = dlsym(g_sdl_lib, "SDL_GL_SetAttribute");
    *(void **)&pSDL_CreateWindow = dlsym(g_sdl_lib, "SDL_CreateWindow");
    *(void **)&pSDL_GL_CreateContext = dlsym(g_sdl_lib, "SDL_GL_CreateContext");
    *(void **)&pSDL_GL_SetSwapInterval = dlsym(g_sdl_lib, "SDL_GL_SetSwapInterval");
    *(void **)&pSDL_GL_SwapWindow = dlsym(g_sdl_lib, "SDL_GL_SwapWindow");
    *(void **)&pSDL_GL_GetDrawableSize = dlsym(g_sdl_lib, "SDL_GL_GetDrawableSize");
    *(void **)&pSDL_GetWindowSize = dlsym(g_sdl_lib, "SDL_GetWindowSize");
    *(void **)&pSDL_SetWindowSize = dlsym(g_sdl_lib, "SDL_SetWindowSize");
    *(void **)&pSDL_GetWindowFlags = dlsym(g_sdl_lib, "SDL_GetWindowFlags");
    *(void **)&pSDL_GL_GetProcAddress = dlsym(g_sdl_lib, "SDL_GL_GetProcAddress");
    *(void **)&pSDL_PollEvent = dlsym(g_sdl_lib, "SDL_PollEvent");
    if (!pSDL_Init || !pSDL_CreateWindow || !pSDL_GL_CreateContext || !pSDL_GL_GetProcAddress) {
        dlclose(g_sdl_lib); g_sdl_lib = NULL; return -1;
    }

    /* Prefer native Wayland on Pop!_OS COSMIC when WAYLAND_DISPLAY is active */
    if (getenv("WAYLAND_DISPLAY") && !getenv("SDL_VIDEODRIVER") && pSDL_SetHint) {
        pSDL_SetHint("SDL_VIDEODRIVER", "wayland,x11");
    }
    if (pSDL_Init(SDL_INIT_VIDEO) != 0) {
        dlclose(g_sdl_lib); g_sdl_lib = NULL; return -1;
    }

    int init_w = (int)(800.0 * scale + 0.5);
    int init_h = (int)(480.0 * scale + 0.5);
    g_init_win_w = init_w;
    g_init_win_h = init_h;
    g_sdl_last_w = init_w;
    g_sdl_last_h = init_h;
    g_sdl_init_size_fixed = 0;
    g_sdl_snap_pending = 0;
    pSDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    pSDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    pSDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    pSDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0);
    pSDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    pSDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    pSDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    pSDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    pSDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    pSDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);

    g_sdl_win = pSDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                  init_w, init_h,
                                  SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (g_sdl_win) g_sdl_ctx = pSDL_GL_CreateContext(g_sdl_win);
    if (!g_sdl_ctx) {
        /* Fallback to default desktop GL profile */
        pSDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, 0);
        pSDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        pSDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        if (!g_sdl_win) {
            g_sdl_win = pSDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                          init_w, init_h,
                                          SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        }
        if (g_sdl_win) g_sdl_ctx = pSDL_GL_CreateContext(g_sdl_win);
    }
    if (!g_sdl_ctx) {
        pSDL_Quit(); dlclose(g_sdl_lib); g_sdl_lib = NULL; return -1;
    }
    if (pSDL_GL_SetSwapInterval) pSDL_GL_SetSwapInterval(1);
    if (pSDL_GL_GetDrawableSize) pSDL_GL_GetDrawableSize(g_sdl_win, &g_win_w, &g_win_h);
    void *gles_lib = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!gles_lib) gles_lib = dlopen("libGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (load_gl_procs(pSDL_GL_GetProcAddress, gles_lib) != 0) {
        pSDL_Quit(); dlclose(g_sdl_lib); g_sdl_lib = NULL; return -1;
    }
    g_swap_window_fn = sdl_swap;
    g_sync_window_size_fn = sdl_sync_size;
    fprintf(stderr, "[HostGL] window backend: SDL2 (%dx%d)\n", g_win_w, g_win_h);
    return 0;
}

/* -------------------------------------------------------------------------
 * Backend 2: Headless EGL (EGL_PLATFORM_SURFACELESS_MESA / PBuffer + GLES2)
 * ------------------------------------------------------------------------- */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef int32_t EGLint;
typedef unsigned int EGLenum;
typedef unsigned int EGLBoolean;
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT  0x0001
#define EGL_RED_SIZE     0x3024
#define EGL_GREEN_SIZE   0x3023
#define EGL_BLUE_SIZE    0x3022
#define EGL_ALPHA_SIZE   0x3021
#define EGL_DEPTH_SIZE   0x3025
#define EGL_STENCIL_SIZE 0x3026
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_ES2_BIT  0x0004
#define EGL_NONE         0x3038
#define EGL_WIDTH        0x3057
#define EGL_HEIGHT       0x3056
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_CONTEXT_CLIENT_VERSION 0x3098

static int try_init_headless_egl(void)
{
    void *egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!egl) return -1;
    void *gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!gles) { dlclose(egl); return -1; }

    EGLDisplay (*pGetPlatformDisplay)(EGLenum, void *, const intptr_t *) = dlsym(egl, "eglGetPlatformDisplay");
    EGLDisplay (*pGetDisplay)(void *) = dlsym(egl, "eglGetDisplay");
    EGLBoolean (*pInitialize)(EGLDisplay, EGLint *, EGLint *) = dlsym(egl, "eglInitialize");
    EGLBoolean (*pBindAPI)(EGLenum) = dlsym(egl, "eglBindAPI");
    EGLBoolean (*pChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) = dlsym(egl, "eglChooseConfig");
    EGLSurface (*pCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *) = dlsym(egl, "eglCreatePbufferSurface");
    EGLContext (*pCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = dlsym(egl, "eglCreateContext");
    EGLBoolean (*pMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = dlsym(egl, "eglMakeCurrent");
    void *(*pGetProcAddress)(const char *) = dlsym(egl, "eglGetProcAddress");
    if (!pGetDisplay || !pInitialize || !pBindAPI || !pChooseConfig || !pCreateContext || !pMakeCurrent) {
        dlclose(gles); dlclose(egl); return -1;
    }

    EGLDisplay dpy = pGetPlatformDisplay ? pGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL) : EGL_NO_DISPLAY;
    if (dpy == EGL_NO_DISPLAY) dpy = pGetDisplay(NULL);
    if (dpy == EGL_NO_DISPLAY) { dlclose(gles); dlclose(egl); return -1; }
    EGLint maj = 0, min = 0;
    if (!pInitialize(dpy, &maj, &min)) { dlclose(gles); dlclose(egl); return -1; }
    pBindAPI(EGL_OPENGL_ES_API);

    static const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };
    EGLConfig cfg = NULL; EGLint ncfg = 0;
    if (!pChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg) || ncfg == 0) {
        static const EGLint cfg_min[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
        if (!pChooseConfig(dpy, cfg_min, &cfg, 1, &ncfg) || ncfg == 0) {
            dlclose(gles); dlclose(egl); return -1;
        }
    }
    static const EGLint pb_attr[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLSurface surf = pCreatePbufferSurface ? pCreatePbufferSurface(dpy, cfg, pb_attr) : EGL_NO_SURFACE;
    static const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = pCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT) { dlclose(gles); dlclose(egl); return -1; }
    if (!pMakeCurrent(dpy, surf, surf, ctx) && !pMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        dlclose(gles); dlclose(egl); return -1;
    }
    if (load_gl_procs(pGetProcAddress, gles) != 0) {
        dlclose(gles); dlclose(egl); return -1;
    }
    fprintf(stderr, "[HostGL] headless backend: EGL %d.%d + GLES2\n", maj, min);
    return 0;
}

/* -------------------------------------------------------------------------
 * Backend 3: Native X11 + GLX (zero SDL2/EGL required; works on X11, XWayland & Xvfb)
 * ------------------------------------------------------------------------- */
typedef unsigned long XID;
typedef unsigned long Atom;
typedef void Display;
typedef struct { void *visual; XID visualid; int screen; int depth; int cls; unsigned long rm, gm, bm; int cs, bpr; } MinXVisualInfo;
typedef struct {
    unsigned long background_pixmap, background_pixel, border_pixmap, border_pixel;
    int bit_gravity, win_gravity, backing_store;
    unsigned long backing_planes, backing_pixel;
    int save_under;
    long event_mask, do_not_propagate_mask;
    int override_redirect;
    XID colormap, cursor;
} MinXSetWindowAttributes;
typedef union {
    int type;
    struct { int type; unsigned long serial; int send_event; Display *dpy; XID win, root, sub; unsigned long time; int x, y, xr, yr; unsigned int state, detail; int same; } btn_or_key;
    struct { int type; unsigned long serial; int send_event; Display *dpy; XID win, root, sub; unsigned long time; int x, y, xr, yr; unsigned int state; char is_hint; int same; } motion;
    struct { int type; unsigned long serial; int send_event; Display *dpy; XID ev, win; int x, y, width, height, bw; XID above; int ov; } cfg;
    struct { int type; unsigned long serial; int send_event; Display *dpy; XID win; Atom msg_type; int format; long l[5]; } cm;
    long pad[24];
} MinXEvent;

static Display *g_x_dpy = NULL;
static XID g_x_win = 0;
static Atom g_x_wm_delete = 0;
static void (*pGLX_SwapBuffers)(Display *, XID) = NULL;
static int (*pX_Pending)(Display *) = NULL;
static int (*pX_NextEvent)(Display *, MinXEvent *) = NULL;
static unsigned long (*pX_LookupKeysym)(void *, int) = NULL;

static void x11_swap(void)
{
    if (g_x_dpy && g_x_win && pGLX_SwapBuffers) pGLX_SwapBuffers(g_x_dpy, g_x_win);
}

static int x11_keysym_to_linux_key(unsigned long ks)
{
    switch (ks) {
    case 0xFF0D: case 0x0020: return LKEY_ENTER;
    case 0xFF08: return LKEY_BACKSPACE;
    case 0xFF1B: return LKEY_ESC;
    case 0xFF50: case 'h': case 'H': return LKEY_HOME;
    case 0xFF51: return LKEY_LEFT;
    case 0xFF52: return LKEY_UP;
    case 0xFF53: return LKEY_RIGHT;
    case 0xFF54: return LKEY_DOWN;
    case 'm': case 'M': case ']': return LKEY_M;
    case 'n': case 'N': case '[': return LKEY_N;
    default: return -1;
    }
}

static void x11_pump_events(void)
{
    if (!g_x_dpy || !pX_Pending || !pX_NextEvent) return;
    while (pX_Pending(g_x_dpy) > 0) {
        MinXEvent ev;
        pX_NextEvent(g_x_dpy, &ev);
        if (ev.type == 33 /* ClientMessage */ && (Atom)ev.cm.l[0] == g_x_wm_delete) {
            g_quit = 1;
        } else if (ev.type == 22 /* ConfigureNotify */) {
            if (ev.cfg.width > 0 && ev.cfg.height > 0 && (ev.cfg.width != g_win_w || ev.cfg.height != g_win_h)) {
                g_win_w = ev.cfg.width;
                g_win_h = ev.cfg.height;
                present_to_window();
            }
        } else if (ev.type == 4 /* ButtonPress */) {
            if (ev.btn_or_key.detail == 1) {
                int fx, fy;
                if (window_to_fb_coords(ev.btn_or_key.x, ev.btn_or_key.y, &fx, &fy)) inject_touch_down(fx, fy);
            } else if (ev.btn_or_key.detail == 4) {
                inject_key_tap(LKEY_N);
            } else if (ev.btn_or_key.detail == 5) {
                inject_key_tap(LKEY_M);
            }
        } else if (ev.type == 5 /* ButtonRelease */ && ev.btn_or_key.detail == 1) {
            inject_touch_up();
        } else if (ev.type == 6 /* MotionNotify */ && g_touch_down) {
            int fx, fy;
            if (window_to_fb_coords(ev.motion.x, ev.motion.y, &fx, &fy)) inject_touch_move(fx, fy);
        } else if (ev.type == 2 /* KeyPress */ || ev.type == 3 /* KeyRelease */) {
            if (pX_LookupKeysym) {
                unsigned long ks = pX_LookupKeysym(&ev.btn_or_key, 0);
                if (ev.type == 2 && ks == 0xFFC9 /* F12 */) {
                    save_hotkey_screenshot();
                } else {
                    int lk = x11_keysym_to_linux_key(ks);
                    if (lk > 0) inject_key(lk, ev.type == 2);
                }
            }
        }
    }
}

static int try_init_x11_glx(const char *title, double scale, int headless)
{
    void *xlib = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    void *gllib = dlopen("libGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!xlib || !gllib) return -1;

    Display *(*pXOpenDisplay)(const char *) = dlsym(xlib, "XOpenDisplay");
    int (*pXDefaultScreen)(Display *) = dlsym(xlib, "XDefaultScreen");
    XID (*pXRootWindow)(Display *, int) = dlsym(xlib, "XRootWindow");
    XID (*pXCreateColormap)(Display *, XID, void *, int) = dlsym(xlib, "XCreateColormap");
    XID (*pXCreateWindow)(Display *, XID, int, int, unsigned int, unsigned int, unsigned int, int, unsigned int, void *, unsigned long, MinXSetWindowAttributes *) = dlsym(xlib, "XCreateWindow");
    int (*pXStoreName)(Display *, XID, const char *) = dlsym(xlib, "XStoreName");
    Atom (*pXInternAtom)(Display *, const char *, int) = dlsym(xlib, "XInternAtom");
    int (*pXSetWMProtocols)(Display *, XID, Atom *, int) = dlsym(xlib, "XSetWMProtocols");
    int (*pXMapWindow)(Display *, XID) = dlsym(xlib, "XMapWindow");
    int (*pXFlush)(Display *) = dlsym(xlib, "XFlush");
    *(void **)&pX_Pending = dlsym(xlib, "XPending");
    *(void **)&pX_NextEvent = dlsym(xlib, "XNextEvent");
    *(void **)&pX_LookupKeysym = dlsym(xlib, "XLookupKeysym");

    MinXVisualInfo *(*pglXChooseVisual)(Display *, int, int *) = dlsym(gllib, "glXChooseVisual");
    void *(*pglXCreateContext)(Display *, MinXVisualInfo *, void *, int) = dlsym(gllib, "glXCreateContext");
    int (*pglXMakeCurrent)(Display *, XID, void *) = dlsym(gllib, "glXMakeCurrent");
    void *(*pglXGetProcAddress)(const char *) = dlsym(gllib, "glXGetProcAddressARB");
    if (!pglXGetProcAddress) pglXGetProcAddress = dlsym(gllib, "glXGetProcAddress");
    *(void **)&pGLX_SwapBuffers = dlsym(gllib, "glXSwapBuffers");

    if (!pXOpenDisplay || !pglXChooseVisual || !pglXCreateContext || !pglXMakeCurrent) return -1;
    g_x_dpy = pXOpenDisplay(NULL);
    if (!g_x_dpy) return -1;

    int scr = pXDefaultScreen(g_x_dpy);
    XID root = pXRootWindow(g_x_dpy, scr);
    int attr[] = { 4 /*GLX_RGBA*/, 5 /*GLX_DOUBLEBUFFER*/, 8 /*RED*/, 8, 9 /*GREEN*/, 8, 10 /*BLUE*/, 8, 11 /*ALPHA*/, 8, 12 /*DEPTH*/, 24, 13 /*STENCIL*/, 8, 0 };
    MinXVisualInfo *vi = pglXChooseVisual(g_x_dpy, scr, attr);
    if (!vi) {
        int attr2[] = { 4, 8, 8, 9, 8, 10, 8, 12, 16, 0 };
        vi = pglXChooseVisual(g_x_dpy, scr, attr2);
    }
    if (!vi) return -1;

    g_win_w = headless ? 16 : (int)(800.0 * scale + 0.5);
    g_win_h = headless ? 16 : (int)(480.0 * scale + 0.5);
    MinXSetWindowAttributes swa;
    memset(&swa, 0, sizeof(swa));
    swa.colormap = pXCreateColormap(g_x_dpy, root, vi->visual, 0);
    swa.event_mask = (1L << 0) | (1L << 1) | (1L << 2) | (1L << 3) | (1L << 6) | (1L << 15) | (1L << 17);
    g_x_win = pXCreateWindow(g_x_dpy, root, 0, 0, (unsigned)g_win_w, (unsigned)g_win_h, 0,
                             vi->depth, 1 /*InputOutput*/, vi->visual,
                             (1UL << 13) /*CWColormap*/ | (1UL << 11) /*CWEventMask*/, &swa);
    if (!headless) {
        if (pXStoreName) pXStoreName(g_x_dpy, g_x_win, title);
        if (pXInternAtom && pXSetWMProtocols) {
            g_x_wm_delete = pXInternAtom(g_x_dpy, "WM_DELETE_WINDOW", 0);
            pXSetWMProtocols(g_x_dpy, g_x_win, &g_x_wm_delete, 1);
        }
        if (pXMapWindow) pXMapWindow(g_x_dpy, g_x_win);
        if (pXFlush) pXFlush(g_x_dpy);
    }

    void *ctx = pglXCreateContext(g_x_dpy, vi, NULL, 1);
    if (!ctx || !pglXMakeCurrent(g_x_dpy, g_x_win, ctx)) return -1;
    if (load_gl_procs(pglXGetProcAddress, gllib) != 0) return -1;
    if (!headless) g_swap_window_fn = x11_swap;
    fprintf(stderr, "[HostGL] %s backend: X11+GLX (%dx%d)\n",
            headless ? "headless" : "window", g_win_w, g_win_h);
    return 0;
}

/* -------------------------------------------------------------------------
 * Unix domain socket helpers
 * ------------------------------------------------------------------------- */
static int make_unix_server(const char *path)
{
    if (!path || !path[0]) return -1;
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) { close(fd); return -1; }
    strcpy(sa.sun_path, path);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 8) != 0) {
        perror(path);
        close(fd);
        return -1;
    }
    chmod(path, 0666);
    return fd;
}

static int read_exact(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        ssize_t r = recv(fd, p, n, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pf = { fd, POLLIN, 0 };
                poll(&pf, 1, 50);
                continue;
            }
            return -1;
        }
        if (r == 0) return -1;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return 0;
}

static int write_exact(int fd, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pf = { fd, POLLOUT, 0 };
                poll(&pf, 1, 50);
                continue;
            }
            return -1;
        }
        if (r == 0) return -1;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return 0;
}

static void accept_into_pool(int srv_fd, int *pool, const char *label)
{
    for (;;) {
        int c = accept4(srv_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (c < 0) break;
        int placed = 0;
        for (int i = 0; i < MAX_IN_CLIENTS; i++) {
            if (pool[i] < 0) { pool[i] = c; placed = 1; break; }
        }
        if (!placed) { close(pool[0]); pool[0] = c; }
        fprintf(stderr, "[HostGL] input client connected: %s\n", label);
    }
}

static void handle_ctrl_client(int cfd)
{
    char buf[512];
    ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return;
    buf[n] = '\0';
    char *line = buf;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        size_t ll = strlen(line);
        while (ll > 0 && (line[ll - 1] == '\r' || line[ll - 1] == ' ')) line[--ll] = '\0';
        char reply[256] = "OK\n";
        if (strncmp(line, "screenshot ", 11) == 0) {
            int rc = save_fbo_png(line + 11);
            snprintf(reply, sizeof(reply), "%s\n", rc == 0 ? "OK" : "ERR");
        } else if (strncmp(line, "tap ", 4) == 0) {
            int x = 0, y = 0;
            if (sscanf(line + 4, "%d %d", &x, &y) == 2) {
                inject_touch_down(x, y);
                usleep(60000);
                inject_touch_up();
            }
        } else if (strncmp(line, "down ", 5) == 0) {
            int x = 0, y = 0;
            if (sscanf(line + 5, "%d %d", &x, &y) == 2) inject_touch_down(x, y);
        } else if (strncmp(line, "move ", 5) == 0) {
            int x = 0, y = 0;
            if (sscanf(line + 5, "%d %d", &x, &y) == 2) inject_touch_move(x, y);
        } else if (strcmp(line, "up") == 0) {
            inject_touch_up();
        } else if (strncmp(line, "key ", 4) == 0) {
            int lk = parse_key_name(line + 4);
            if (lk > 0) inject_key_tap(lk);
            else snprintf(reply, sizeof(reply), "ERR unknown key\n");
        } else if (strcmp(line, "stats") == 0) {
            snprintf(reply, sizeof(reply), "swaps=%llu submits=%llu size=%dx%d\n",
                     (unsigned long long)g_swap_count, (unsigned long long)g_submit_count, g_fb_w, g_fb_h);
        } else if (strcmp(line, "quit") == 0) {
            g_quit = 1;
        }
        (void)write_exact(cfd, reply, strlen(reply));
        if (!nl) break;
        line = nl + 1;
    }
}

int main(int argc, char **argv)
{
    const char *gl_sock = "/tmp/cmu-hostgl.sock";
    const char *touch_sock = "/tmp/cmu-in-touch.sock";
    const char *kbd_sock = "/tmp/cmu-in-kbd.sock";
    const char *ctrl_sock = NULL;
    const char *title = "Mazda Connect CMU";
    double scale = 1.0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--gl-sock") == 0 && i + 1 < argc) gl_sock = argv[++i];
        else if (strcmp(argv[i], "--touch-sock") == 0 && i + 1 < argc) touch_sock = argv[++i];
        else if (strcmp(argv[i], "--kbd-sock") == 0 && i + 1 < argc) kbd_sock = argv[++i];
        else if (strcmp(argv[i], "--ctrl-sock") == 0 && i + 1 < argc) ctrl_sock = argv[++i];
        else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) title = argv[++i];
        else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) scale = atof(argv[++i]);
        else if (strcmp(argv[i], "--screenshot-dir") == 0 && i + 1 < argc) {
            snprintf(g_screenshot_dir, sizeof(g_screenshot_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--headless") == 0) {
            g_headless = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr,
                    "Usage: cmu-hostgl-native [--gl-sock PATH] [--touch-sock PATH] [--kbd-sock PATH]\n"
                    "                         [--ctrl-sock PATH] [--headless] [--scale F] [--title STR]\n");
            return 0;
        }
    }
    if (scale < 0.5 || scale > 4.0) scale = 1.0;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    init_in_clients();

    /* Auto-fallback to headless if neither WAYLAND_DISPLAY nor DISPLAY is set */
    if (!g_headless && !getenv("WAYLAND_DISPLAY") && !getenv("DISPLAY")) {
        g_headless = 1;
    }

    int gl_ok = -1;
    if (!g_headless) {
        gl_ok = try_init_sdl2(title, scale);
        if (gl_ok != 0) gl_ok = try_init_x11_glx(title, scale, 0);
    }
    if (gl_ok != 0) {
        g_headless = 1;
        gl_ok = try_init_headless_egl();
        if (gl_ok != 0) gl_ok = try_init_x11_glx(title, scale, 1);
    }
    if (gl_ok != 0) {
        fprintf(stderr, "[HostGL] FATAL: unable to initialize SDL2/EGL/GLX OpenGL context.\n");
        return 1;
    }

    setup_target_fbo(800, 480);
    if (!g_headless) init_blit_quad();
    present_to_window();

    int gl_srv = make_unix_server(gl_sock);
    g_touch_srv = make_unix_server(touch_sock);
    g_kbd_srv = make_unix_server(kbd_sock);
    int ctrl_srv = ctrl_sock ? make_unix_server(ctrl_sock) : -1;
    if (gl_srv < 0 || g_touch_srv < 0 || g_kbd_srv < 0) {
        fprintf(stderr, "[HostGL] FATAL: failed to bind Unix sockets.\n");
        return 1;
    }
    fprintf(stderr, "[HostGL] listening gl=%s touch=%s kbd=%s%s%s\n",
            gl_sock, touch_sock, kbd_sock,
            ctrl_sock ? " ctrl=" : "", ctrl_sock ? ctrl_sock : "");

    size_t cmd_cap = 4u * 1024u * 1024u;
    size_t resp_cap_max = 4u * 1024u * 1024u;
    uint8_t *cmd_buf = malloc(cmd_cap);
    uint8_t *resp_buf = malloc(resp_cap_max);
    int gl_cli = -1;

    while (!g_quit) {
        if (!g_headless) {
            if (g_sdl_win) sdl_pump_events();
            else if (g_x_dpy) x11_pump_events();
        }

        struct pollfd pfds[5];
        int nfds = 0;
        pfds[nfds++] = (struct pollfd){ gl_srv, POLLIN, 0 };
        pfds[nfds++] = (struct pollfd){ g_touch_srv, POLLIN, 0 };
        pfds[nfds++] = (struct pollfd){ g_kbd_srv, POLLIN, 0 };
        int ctrl_idx = -1, cli_idx = -1;
        if (ctrl_srv >= 0) { ctrl_idx = nfds; pfds[nfds++] = (struct pollfd){ ctrl_srv, POLLIN, 0 }; }
        if (gl_cli >= 0)   { cli_idx = nfds;  pfds[nfds++] = (struct pollfd){ gl_cli, POLLIN, 0 }; }

        int pr = poll(pfds, (nfds_t)nfds, g_headless ? 10 : 4);
        if (pr <= 0) continue;

        if (pfds[0].revents & POLLIN) {
            int nc = accept4(gl_srv, NULL, NULL, SOCK_CLOEXEC);
            if (nc >= 0) {
                if (gl_cli >= 0) close(gl_cli);
                gl_cli = nc;
                fprintf(stderr, "[HostGL] guest GL client connected\n");
            }
        }
        if (pfds[1].revents & POLLIN) accept_into_pool(g_touch_srv, g_touch_cli, "touch");
        if (pfds[2].revents & POLLIN) accept_into_pool(g_kbd_srv, g_kbd_cli, "kbd");
        if (ctrl_idx >= 0 && (pfds[ctrl_idx].revents & POLLIN)) {
            int cc = accept4(ctrl_srv, NULL, NULL, SOCK_CLOEXEC);
            if (cc >= 0) {
                handle_ctrl_client(cc);
                close(cc);
            }
        }
        if (cli_idx >= 0 && (pfds[cli_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint32_t hdr[3];
            if (read_exact(gl_cli, hdr, sizeof(hdr)) != 0) {
                close(gl_cli);
                gl_cli = -1;
                fprintf(stderr, "[HostGL] guest GL client disconnected (swaps=%llu submits=%llu)\n",
                        (unsigned long long)g_swap_count, (unsigned long long)g_submit_count);
                continue;
            }
            uint32_t clen = hdr[0], rcap = hdr[1];
            if (clen > cmd_cap) {
                uint8_t *nb = realloc(cmd_buf, clen + 65536u);
                if (!nb) { close(gl_cli); gl_cli = -1; continue; }
                cmd_buf = nb;
                cmd_cap = clen + 65536u;
            }
            if (rcap > resp_cap_max) rcap = (uint32_t)resp_cap_max;
            if (clen > 0 && read_exact(gl_cli, cmd_buf, clen) != 0) {
                close(gl_cli);
                gl_cli = -1;
                continue;
            }
            uint32_t rlen = execute_batch(cmd_buf, clen, resp_buf, rcap);
            if (rlen > rcap) rlen = rcap;
            if (write_exact(gl_cli, &rlen, 4) != 0 ||
                (rlen > 0 && write_exact(gl_cli, resp_buf, rlen) != 0)) {
                close(gl_cli);
                gl_cli = -1;
            }
        }
    }

    if (gl_cli >= 0) close(gl_cli);
    close(gl_srv); close(g_touch_srv); close(g_kbd_srv);
    if (ctrl_srv >= 0) close(ctrl_srv);
    unlink(gl_sock); unlink(touch_sock); unlink(kbd_sock);
    if (ctrl_sock) unlink(ctrl_sock);
    free(cmd_buf); free(resp_buf);
    if (g_sdl_lib && pSDL_Quit) pSDL_Quit();
    return 0;
}
