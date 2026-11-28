/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Minimal ABI-exact libwayland-egl.so.0 for cmu-host-gl-v1. */
#include <stdlib.h>

struct wl_surface;

struct wl_egl_window {
    struct wl_surface *surface;
    int width;
    int height;
    int dx;
    int dy;
    int attached_width;
    int attached_height;
};

struct wl_egl_window *wl_egl_window_create(struct wl_surface *surface,
                                           int width, int height)
{
    struct wl_egl_window *w = calloc(1, sizeof(*w));
    if (!w) {
        return NULL;
    }
    w->surface = surface;
    w->width = width > 0 ? width : 800;
    w->height = height > 0 ? height : 480;
    return w;
}

void wl_egl_window_destroy(struct wl_egl_window *win)
{
    free(win);
}

void wl_egl_window_resize(struct wl_egl_window *win,
                          int width, int height, int dx, int dy)
{
    if (!win) {
        return;
    }
    if (width > 0) win->width = width;
    if (height > 0) win->height = height;
    win->dx = dx;
    win->dy = dy;
}

void wl_egl_window_get_attached_size(struct wl_egl_window *win,
                                     int *width, int *height)
{
    if (!win) {
        return;
    }
    if (width) *width = win->attached_width ? win->attached_width : win->width;
    if (height) *height = win->attached_height ? win->attached_height : win->height;
}
