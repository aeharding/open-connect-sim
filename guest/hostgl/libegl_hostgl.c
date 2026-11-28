/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Minimal Wayland EGL 1.4 frontend for cmu-host-gl-v1.
 * Maps a single dummy 800x480 wl_shm buffer onto the wl_surface so
 * wayland-viv-compositor + ivi-shell deliver touch & Commander Knob focus
 * seamlessly while all GLES2 rendering happens directly on the host GPU.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "cmu_hostgl_proto.h"

typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef int32_t EGLint;
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLSurface;
typedef void *EGLContext;
typedef void *EGLNativeDisplayType;
typedef void *EGLNativeWindowType;
typedef void (*__eglMustCastToProperFunctionPointerType)(void);

#define EGL_FALSE 0
#define EGL_TRUE 1
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_DEFAULT_DISPLAY ((EGLNativeDisplayType)0)

#define EGL_SUCCESS 0x3000
#define EGL_NOT_INITIALIZED 0x3001
#define EGL_BAD_ATTRIBUTE 0x3004
#define EGL_BAD_CONFIG 0x3005
#define EGL_BAD_DISPLAY 0x3008
#define EGL_BAD_SURFACE 0x300D
#define EGL_BAD_PARAMETER 0x300C

#define EGL_BUFFER_SIZE 0x3020
#define EGL_ALPHA_SIZE 0x3021
#define EGL_BLUE_SIZE 0x3022
#define EGL_GREEN_SIZE 0x3023
#define EGL_RED_SIZE 0x3024
#define EGL_DEPTH_SIZE 0x3025
#define EGL_STENCIL_SIZE 0x3026
#define EGL_CONFIG_CAVEAT 0x3027
#define EGL_CONFIG_ID 0x3028
#define EGL_LEVEL 0x3029
#define EGL_MAX_PBUFFER_HEIGHT 0x302A
#define EGL_MAX_PBUFFER_PIXELS 0x302B
#define EGL_MAX_PBUFFER_WIDTH 0x302C
#define EGL_NATIVE_RENDERABLE 0x302D
#define EGL_NATIVE_VISUAL_ID 0x302E
#define EGL_NATIVE_VISUAL_TYPE 0x302F
#define EGL_SAMPLES 0x3031
#define EGL_SAMPLE_BUFFERS 0x3032
#define EGL_SURFACE_TYPE 0x3033
#define EGL_TRANSPARENT_TYPE 0x3034
#define EGL_NONE 0x3038
#define EGL_BIND_TO_TEXTURE_RGB 0x3039
#define EGL_BIND_TO_TEXTURE_RGBA 0x303A
#define EGL_MIN_SWAP_INTERVAL 0x303B
#define EGL_MAX_SWAP_INTERVAL 0x303C
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_CONFORMANT 0x3042
#define EGL_WINDOW_BIT 0x0004
#define EGL_PBUFFER_BIT 0x0001
#define EGL_PIXMAP_BIT 0x0002
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_OPENGL_ES_API 0x30A0

#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_EXTENSIONS 0x3055
#define EGL_CLIENT_APIS 0x308D
#define EGL_HEIGHT 0x3056
#define EGL_WIDTH 0x3057
#define EGL_RENDER_BUFFER 0x3086
#define EGL_BACK_BUFFER 0x3084
#define EGL_SWAP_BEHAVIOR 0x3093
#define EGL_BUFFER_PRESERVED 0x3094

struct wl_egl_window {
    struct wl_surface *surface;
    int width;
    int height;
    int dx;
    int dy;
    int attached_width;
    int attached_height;
};

typedef struct {
    struct wl_display *wl_dpy;
    struct wl_shm *wl_shm;
    int initialized;
} HglDisplay;

typedef struct {
    HglDisplay *dpy;
    struct wl_egl_window *win;
    struct wl_buffer *dummy_buf;
    int width;
    int height;
    int mapped;
} HglSurface;

typedef struct {
    HglDisplay *dpy;
    int dummy;
} HglContext;

static HglDisplay g_dpy;
static HglContext *g_cur_ctx = NULL;
static HglSurface *g_cur_surf = NULL;
static EGLint g_egl_err = EGL_SUCCESS;
static EGLenum g_bound_api = EGL_OPENGL_ES_API;

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
    HglDisplay *d = (HglDisplay *)data;
    (void)version;
    if (strcmp(iface, "wl_shm") == 0 && !d->wl_shm) {
        d->wl_shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
        if (d->wl_shm) {
            /* Detach wl_shm from the temporary registry event queue before destroying it */
            wl_proxy_set_queue((struct wl_proxy *)d->wl_shm, NULL);
        }
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener g_reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

static void dummy_buf_release(void *data, struct wl_buffer *buf)
{
    (void)data; (void)buf;
}

static const struct wl_buffer_listener g_buf_listener = {
    .release = dummy_buf_release,
};

static void ensure_wl_shm(HglDisplay *d)
{
    if (!d || !d->wl_dpy || d->wl_shm) {
        return;
    }
    struct wl_event_queue *q = wl_display_create_queue(d->wl_dpy);
    if (!q) {
        return;
    }
    struct wl_registry *reg = wl_display_get_registry(d->wl_dpy);
    if (reg) {
        wl_proxy_set_queue((struct wl_proxy *)reg, q);
        wl_registry_add_listener(reg, &g_reg_listener, d);
        wl_display_roundtrip_queue(d->wl_dpy, q);
        wl_registry_destroy(reg);
    }
    wl_event_queue_destroy(q);
}

static void attach_dummy_wl_buffer(HglSurface *s)
{
    if (!s || s->mapped || !s->win || !s->win->surface || !s->dpy || !s->dpy->wl_dpy) {
        return;
    }
    ensure_wl_shm(s->dpy);
    if (!s->dpy->wl_shm) {
        return;
    }
    int w = s->width > 0 ? s->width : 800;
    int h = s->height > 0 ? s->height : 480;
    int stride = w * 4;
    size_t sz = (size_t)stride * (size_t)h;
    char tmpl[] = "/tmp/cmu-hgl-shm-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) {
        return;
    }
    unlink(tmpl);
    if (ftruncate(fd, (off_t)sz) == 0) {
        void *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem != MAP_FAILED) {
            memset(mem, 0xff, sz);
            munmap(mem, sz);
        }
        struct wl_shm_pool *pool = wl_shm_create_pool(s->dpy->wl_shm, fd, (int32_t)sz);
        if (pool) {
            s->dummy_buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_XRGB8888);
            wl_shm_pool_destroy(pool);
        }
    }
    close(fd);
    if (s->dummy_buf) {
        wl_buffer_add_listener(s->dummy_buf, &g_buf_listener, s);
        wl_surface_attach(s->win->surface, s->dummy_buf, 0, 0);
        wl_surface_damage(s->win->surface, 0, 0, w, h);
        wl_surface_commit(s->win->surface);
        wl_display_flush(s->dpy->wl_dpy);
        s->win->attached_width = w;
        s->win->attached_height = h;
        s->mapped = 1;
    }
}

EGLint eglGetError(void)
{
    EGLint e = g_egl_err;
    g_egl_err = EGL_SUCCESS;
    return e;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id)
{
    g_dpy.wl_dpy = (struct wl_display *)display_id;
    g_egl_err = EGL_SUCCESS;
    return (EGLDisplay)&g_dpy;
}

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
    if (!dpy) {
        g_egl_err = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    if (!cmu_hgl_init_mmio()) {
        g_egl_err = EGL_NOT_INITIALIZED;
        return EGL_FALSE;
    }
    ((HglDisplay *)dpy)->initialized = 1;
    if (major) *major = 1;
    if (minor) *minor = 4;
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglTerminate(EGLDisplay dpy)
{
    if (dpy) {
        ((HglDisplay *)dpy)->initialized = 0;
    }
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

const char *eglQueryString(EGLDisplay dpy, EGLint name)
{
    (void)dpy;
    g_egl_err = EGL_SUCCESS;
    switch (name) {
    case EGL_VENDOR:      return "open-connect-sim HostGL";
    case EGL_VERSION:     return "1.4 HostGL";
    case EGL_CLIENT_APIS: return "OpenGL_ES";
    case EGL_EXTENSIONS:  return "";
    default:              return NULL;
    }
}

EGLBoolean eglBindAPI(EGLenum api)
{
    g_bound_api = api;
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLenum eglQueryAPI(void)
{
    return g_bound_api;
}

EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
    (void)dpy;
    if (!num_config) {
        g_egl_err = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    if (configs && config_size >= 1) {
        configs[0] = (EGLConfig)(uintptr_t)1;
    }
    *num_config = 1;
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
                           EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
    (void)attrib_list;
    return eglGetConfigs(dpy, configs, config_size, num_config);
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value)
{
    (void)dpy; (void)config;
    if (!value) {
        g_egl_err = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    g_egl_err = EGL_SUCCESS;
    switch (attribute) {
    case EGL_BUFFER_SIZE:        *value = 32; break;
    case EGL_RED_SIZE:           *value = 8; break;
    case EGL_GREEN_SIZE:         *value = 8; break;
    case EGL_BLUE_SIZE:          *value = 8; break;
    case EGL_ALPHA_SIZE:         *value = 8; break;
    case EGL_DEPTH_SIZE:         *value = 24; break;
    case EGL_STENCIL_SIZE:       *value = 8; break;
    case EGL_CONFIG_CAVEAT:      *value = EGL_NONE; break;
    case EGL_CONFIG_ID:          *value = 1; break;
    case EGL_LEVEL:              *value = 0; break;
    case EGL_MAX_PBUFFER_WIDTH:  *value = 2048; break;
    case EGL_MAX_PBUFFER_HEIGHT: *value = 2048; break;
    case EGL_MAX_PBUFFER_PIXELS: *value = 2048 * 2048; break;
    case EGL_NATIVE_RENDERABLE:  *value = EGL_TRUE; break;
    case EGL_NATIVE_VISUAL_ID:   *value = 0; break;
    case EGL_NATIVE_VISUAL_TYPE: *value = EGL_NONE; break;
    case EGL_SAMPLES:            *value = 0; break;
    case EGL_SAMPLE_BUFFERS:     *value = 0; break;
    case EGL_SURFACE_TYPE:       *value = EGL_WINDOW_BIT | EGL_PBUFFER_BIT | EGL_PIXMAP_BIT; break;
    case EGL_TRANSPARENT_TYPE:   *value = EGL_NONE; break;
    case EGL_BIND_TO_TEXTURE_RGB:*value = EGL_TRUE; break;
    case EGL_BIND_TO_TEXTURE_RGBA:*value = EGL_TRUE; break;
    case EGL_MIN_SWAP_INTERVAL:  *value = 0; break;
    case EGL_MAX_SWAP_INTERVAL:  *value = 1; break;
    case EGL_RENDERABLE_TYPE:    *value = EGL_OPENGL_ES2_BIT; break;
    case EGL_CONFORMANT:         *value = EGL_OPENGL_ES2_BIT; break;
    default:                     *value = 0; break;
    }
    return EGL_TRUE;
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                  EGLNativeWindowType win, const EGLint *attrib_list)
{
    (void)config; (void)attrib_list;
    HglSurface *s = calloc(1, sizeof(*s));
    if (!s) {
        return EGL_NO_SURFACE;
    }
    s->dpy = (HglDisplay *)dpy;
    s->win = (struct wl_egl_window *)win;
    s->width = (s->win && s->win->width > 0) ? s->win->width : 800;
    s->height = (s->win && s->win->height > 0) ? s->win->height : 480;
    attach_dummy_wl_buffer(s);
    cmu_hgl_egl_init_surface(s->width, s->height);
    g_egl_err = EGL_SUCCESS;
    return (EGLSurface)s;
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface)
{
    (void)dpy;
    HglSurface *s = (HglSurface *)surface;
    if (s) {
        if (s->dummy_buf) {
            wl_buffer_destroy(s->dummy_buf);
        }
        if (g_cur_surf == s) g_cur_surf = NULL;
        free(s);
    }
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value)
{
    (void)dpy;
    HglSurface *s = (HglSurface *)surface;
    if (!s || !value) {
        g_egl_err = EGL_BAD_SURFACE;
        return EGL_FALSE;
    }
    if (s->win) {
        if (s->win->width > 0) s->width = s->win->width;
        if (s->win->height > 0) s->height = s->win->height;
    }
    switch (attribute) {
    case EGL_WIDTH:         *value = s->width; break;
    case EGL_HEIGHT:        *value = s->height; break;
    case EGL_CONFIG_ID:     *value = 1; break;
    case EGL_RENDER_BUFFER: *value = EGL_BACK_BUFFER; break;
    case EGL_SWAP_BEHAVIOR: *value = EGL_BUFFER_PRESERVED; break;
    default:                *value = 0; break;
    }
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config,
                            EGLContext share_context, const EGLint *attrib_list)
{
    (void)config; (void)share_context; (void)attrib_list;
    HglContext *c = calloc(1, sizeof(*c));
    if (!c) {
        return EGL_NO_CONTEXT;
    }
    c->dpy = (HglDisplay *)dpy;
    g_egl_err = EGL_SUCCESS;
    return (EGLContext)c;
}

EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
    (void)dpy;
    if (g_cur_ctx == (HglContext *)ctx) g_cur_ctx = NULL;
    free(ctx);
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    (void)dpy; (void)read;
    g_cur_surf = (HglSurface *)draw;
    g_cur_ctx = (HglContext *)ctx;
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface)
{
    (void)dpy;
    HglSurface *s = (HglSurface *)surface;
    if (s && !s->mapped) {
        attach_dummy_wl_buffer(s);
    }
    cmu_hgl_egl_swap();
    if (s && s->dpy && s->dpy->wl_dpy) {
        wl_display_flush(s->dpy->wl_dpy);
    }
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval)
{
    (void)dpy; (void)interval;
    g_egl_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglWaitGL(void)
{
    cmu_hgl_flush_batch(0);
    return EGL_TRUE;
}

EGLBoolean eglWaitNative(EGLint engine)
{
    (void)engine;
    return EGL_TRUE;
}

EGLDisplay eglGetCurrentDisplay(void) { return (EGLDisplay)&g_dpy; }
EGLContext eglGetCurrentContext(void) { return (EGLContext)g_cur_ctx; }
EGLSurface eglGetCurrentSurface(EGLint readdraw) { (void)readdraw; return (EGLSurface)g_cur_surf; }

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname)
{
    if (!procname) return NULL;
    void *sym = dlsym(RTLD_DEFAULT, procname);
    return (__eglMustCastToProperFunctionPointerType)sym;
}
