/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "ui/console.h"
#include "migration/vmstate.h"
#include "functional_fb_console.qemu.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

typedef struct CmuFfbConsole {
    DeviceState parent_obj;
    QemuConsole *con;
    DisplaySurface *front; /* Borrowed from con; never freed here. */
    Object *callback_pin; /* Owned by producer's immutable strong link. */
    FfbConsoleSnapshot view;
    bool locked, busy, reset_pending;
    unsigned witnesses;
} CmuFfbConsole;
#define CMU_FFB_CONSOLE(o) OBJECT_CHECK(CmuFfbConsole, (o), FFB_CONSOLE_QOM_TYPE)
#define FFB_CONSOLE_LINK "cmu-completed-frame-console"

static void console_witness(CmuFfbConsole *s, const char *event)
{
    if (s->witnesses >= 32) { return; }
    ++s->witnesses;
    error_report("CMU_FFB_CONSOLE %s copies=%" PRIu64 " updates=%" PRIu64
                 " epoch=%" PRIu64 " frame=%" PRIu64 " source=%08x slot=%u"
                 " raw_hash=%016" PRIx64 " error=%u valid=%u",
                 event, s->view.copies, s->view.update_requests,
                 s->view.frame.epoch, s->view.frame.completed,
                 s->view.frame.source, s->view.frame.slot,
                 s->view.raw_hash, s->view.error, s->view.valid);
}
static void console_fail(CmuFfbConsole *s, FfbConsoleError error)
{
    if (!s->view.error) { s->view.error = error; console_witness(s, "failed"); }
    s->view.valid = false;
}
/* Called only outside a publish/refresh callback. Clear the association before
 * invoking listener callbacks, so recursive close cannot close it twice. */
static void console_settle(CmuFfbConsole *s)
{
    if (s->busy || !s->con) { return; }
    if (s->view.closing) {
        QemuConsole *con = s->con;
        s->con = NULL; s->front = NULL;
        graphic_console_close(con);
    } else if (s->reset_pending) {
        s->reset_pending = false; s->front = NULL;
        s->busy = true;
        dpy_gfx_replace_surface(s->con, NULL);
        s->busy = false;
        if (s->view.closing) { console_settle(s); }
    }
}
static bool console_surface_ok(DisplaySurface *surface, const uint8_t *raw)
{
    if (!surface || surface_width(surface) != FFB_WIDTH ||
        surface_height(surface) != FFB_HEIGHT ||
        surface_stride(surface) != FFB_STRIDE ||
        surface_format(surface) != PIXMAN_x8r8g8b8 || !surface_data(surface)) {
        return false;
    }
    uintptr_t dst = (uintptr_t)surface_data(surface), src = (uintptr_t)raw;
    return dst <= UINTPTR_MAX - FFB_FRAME_BYTES &&
           src <= UINTPTR_MAX - FFB_FRAME_BYTES &&
           (dst + FFB_FRAME_BYTES <= src || src + FFB_FRAME_BYTES <= dst);
}
static void console_observe(void *opaque, const FfbView *v,
                            const uint8_t *raw, uint32_t bytes)
{
    CmuFfbConsole *s = opaque;
    assert(bql_locked());
    if (s->view.closing || s->view.error || !s->con) { return; }
    object_ref(OBJECT(s));
    if (s->busy) { console_fail(s, FFB_CONSOLE_REENTRANT); goto out; }
    /* Accepted includes legal cancelled partial frames; completion does not. */
    if (!s->view.bound || !v || !raw || bytes != FFB_FRAME_BYTES ||
        !v->epoch || !v->token || !v->completed || v->completed > v->accepted ||
        v->active || v->closed || v->fault || !v->front_valid ||
        v->row != FFB_HEIGHT || v->slot > 2 || (v->source & 7) ||
        (uint64_t)v->source + FFB_FRAME_BYTES > UINT64_C(0x100000000)) {
        console_fail(s, FFB_CONSOLE_VIEW); goto out;
    }
    if (s->view.copies && (v->epoch < s->view.frame.epoch ||
        (v->epoch == s->view.frame.epoch &&
         (v->accepted <= s->view.frame.accepted ||
         v->completed <= s->view.frame.completed || v->token <= s->view.frame.token)))) {
        console_fail(s, FFB_CONSOLE_SEQUENCE); goto out;
    }
    if (s->view.copies == UINT64_MAX || s->view.update_requests == UINT64_MAX) {
        console_fail(s, FFB_CONSOLE_EXHAUSTED); goto out;
    }
    /* Allocate only for the first completed frame or after a reset. Populate
     * BEFORE switch notification. Normal frames reuse the console-owned front.
     * QEMU's allocator retains its normal fatal-OOM behavior. */
    DisplaySurface *surface = s->front;
    bool install = !surface;
    if (install) {
        surface = qemu_create_displaysurface(FFB_WIDTH, FFB_HEIGHT);
    } else if (qemu_console_surface(s->con) != surface) {
        console_fail(s, FFB_CONSOLE_SURFACE); goto out;
    }
    if (!console_surface_ok(surface, raw)) {
        if (install) { qemu_free_displaysurface(surface); }
        console_fail(s, FFB_CONSOLE_SURFACE); goto out;
    }
    uint32_t *dest32 = (uint32_t *)surface_data(surface);
    const uint32_t *src32 = (const uint32_t *)raw;
    const uint32_t npixels = FFB_FRAME_BYTES / 4;
    bool changed = install;
    for (uint32_t k = 0; k < npixels; ++k) {
        uint32_t px = src32[k] | UINT32_C(0xff000000);
        if (dest32[k] != px) {
            dest32[k] = px;
            changed = true;
        }
    }
    uint64_t prev_hash = s->view.raw_hash;
    uint64_t hash = prev_hash;
    if (changed || s->view.copies < 2) {
        hash = UINT64_C(14695981039346656037);
        for (uint32_t i = 0; i < FFB_FRAME_BYTES; ++i) {
            hash = (hash ^ raw[i]) * UINT64_C(1099511628211);
        }
    }
    s->view.frame = *v; s->view.raw_hash = hash;
    ++s->view.copies; s->view.valid = true;
    if (install || changed) {
        s->busy = true;
        if (install) {
            s->front = surface; /* Ownership transferred exactly once below. */
            dpy_gfx_replace_surface(s->con, surface);
        }
        if (!s->view.closing && !s->view.error && !s->reset_pending) {
            ++s->view.update_requests;
            dpy_gfx_update(s->con, 0, 0, FFB_WIDTH, FFB_HEIGHT);
#ifdef __EMSCRIPTEN__
            /* Push RGBA frame directly to browser JS canvas worker (zero VNC overhead). */
            static uint8_t wasm_rgba[FFB_FRAME_BYTES];
            for (uint32_t k = 0; k < npixels; ++k) {
                uint32_t px = src32[k];
                uint32_t off = k * 4u;
                wasm_rgba[off + 0] = (uint8_t)((px >> 16) & 0xffu); /* R */
                wasm_rgba[off + 1] = (uint8_t)((px >> 8) & 0xffu);  /* G */
                wasm_rgba[off + 2] = (uint8_t)(px & 0xffu);         /* B */
                wasm_rgba[off + 3] = 0xffu;                         /* A */
            }
            MAIN_THREAD_EM_ASM({
                if (typeof Module !== 'undefined' && typeof Module.onCmuFrame === 'function') {
                    Module.onCmuFrame(Number($0), $1, $2);
                }
            }, (uintptr_t)wasm_rgba, (int)FFB_WIDTH, (int)FFB_HEIGHT);
#endif
        }
        s->busy = false;
    }
    if (s->view.copies <= 2 || hash != prev_hash) { console_witness(s, hash != prev_hash && s->view.copies > 2 ? "frame-changed" : "copied"); }
out:
    console_settle(s);
    object_unref(OBJECT(s));
}
static void console_refresh(void *opaque)
{
    CmuFfbConsole *s = opaque;
    assert(bql_locked());
    if (s->busy || s->view.closing || s->view.error || !s->view.valid || !s->con) { return; }
    object_ref(OBJECT(s));
    if (s->view.update_requests == UINT64_MAX) {
        console_fail(s, FFB_CONSOLE_EXHAUSTED);
    } else if (qemu_console_surface(s->con) != s->front) {
        console_fail(s, FFB_CONSOLE_SURFACE);
    } else {
        s->busy = true; ++s->view.update_requests;
        dpy_gfx_update(s->con, 0, 0, FFB_WIDTH, FFB_HEIGHT);
        s->busy = false;
    }
    console_settle(s); object_unref(OBJECT(s));
}
static const GraphicHwOps console_ops = {
    .gfx_update = console_refresh, .invalidate = console_refresh,
};
bool cmu_functional_fb_console_bind(DeviceState *sink, DeviceState *producer,
                                    Error **errp)
{
    assert(bql_locked());
    if (!sink || !producer || !object_dynamic_cast(OBJECT(sink), FFB_CONSOLE_QOM_TYPE) ||
        !object_dynamic_cast(OBJECT(producer), FFB_QOM_TYPE)) {
        error_setg(errp, "Expected functional framebuffer and console devices"); return false;
    }
    CmuFfbConsole *s = CMU_FFB_CONSOLE(sink);
    if (!sink->realized || producer->realized || !s->con || s->view.bound ||
        s->view.closing || s->view.error || object_property_find(OBJECT(producer), FFB_CONSOLE_LINK)) {
        error_setg(errp, "Console bind is once, after sink and before producer realize"); return false;
    }
    /* No callback runs synchronously in set_observer. Reserve its lifetime
     * before registering; a failed registration leaves neither link nor pin. */
    s->callback_pin = object_ref(OBJECT(s));
    if (!cmu_functional_fb_set_observer(producer, console_observe, s)) {
        s->callback_pin = NULL; object_unref(OBJECT(s));
        error_setg(errp, "Framebuffer observer unavailable"); return false;
    }
    object_property_add_link(OBJECT(producer), FFB_CONSOLE_LINK, FFB_CONSOLE_QOM_TYPE,
                             &s->callback_pin, NULL, OBJ_PROP_LINK_STRONG);
    s->view.bound = true; return true;
}
void cmu_functional_fb_console_close(DeviceState *d)
{
    assert(bql_locked());
    if (!d || !object_dynamic_cast(OBJECT(d), FFB_CONSOLE_QOM_TYPE)) { return; }
    CmuFfbConsole *s = CMU_FFB_CONSOLE(d);
    object_ref(OBJECT(s));
    s->view.closing = true; s->view.valid = false;
    console_settle(s); object_unref(OBJECT(s));
}
bool cmu_functional_fb_console_snapshot(DeviceState *d, FfbConsoleSnapshot *out)
{
    assert(bql_locked());
    if (!d || !out || !object_dynamic_cast(OBJECT(d), FFB_CONSOLE_QOM_TYPE)) { return false; }
    *out = CMU_FFB_CONSOLE(d)->view; return true;
}
static void console_reset(DeviceState *d)
{
    CmuFfbConsole *s = CMU_FFB_CONSOLE(d); assert(bql_locked());
    if (s->view.closing) { return; }
    object_ref(OBJECT(s));
    s->view.valid = false; s->reset_pending = true;
    console_settle(s); object_unref(OBJECT(s));
}
static void console_realize(DeviceState *d, Error **errp)
{
    CmuFfbConsole *s = CMU_FFB_CONSOLE(d); assert(bql_locked());
    if (s->locked || s->view.closing) { error_setg(errp, "Console realization is single-use"); return; }
    s->locked = true;
    s->con = graphic_console_init(d, 0, &console_ops, s);
    /* Reusing an existing console can synchronously notify its listener
     * before graphic_console_init returns. Honor close/reset only after the
     * returned association is owned; never leave callbacks linked after close. */
    console_settle(s);
    if (s->view.closing) { error_setg(errp, "Console closed during realization"); }
}
static void console_finalize(Object *o)
{
    CmuFfbConsole *s = CMU_FFB_CONSOLE(o);
    /* Handles failed setup without borrowing producer teardown. */
    s->view.closing = true; s->view.valid = false; console_settle(s);
}
static int console_post_load(void *opaque, int version_id)
{
    CmuFfbConsole *s = opaque;
    (void)version_id;
    /* Force immediate redraw on the next completed framebuffer refresh after restore. */
    s->view.valid = false;
    s->view.raw_hash = 0;
    return 0;
}
static const VMStateDescription console_vmstate = {
    .name = FFB_CONSOLE_QOM_TYPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = console_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(view.copies, CmuFfbConsole),
        VMSTATE_UINT64(view.update_requests, CmuFfbConsole),
        VMSTATE_END_OF_LIST()
    },
};
static void console_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass); (void)data;
    dc->realize = console_realize; dc->unrealize = cmu_functional_fb_console_close;
    device_class_set_legacy_reset(dc, console_reset); dc->vmsd = &console_vmstate;
    dc->desc = "Optional completed-RAM-frame console sink; no guest renderer";
}
static const TypeInfo console_type = {
    .name = FFB_CONSOLE_QOM_TYPE, .parent = TYPE_DEVICE,
    .instance_size = sizeof(CmuFfbConsole), .class_init = console_class_init,
    .instance_finalize = console_finalize,
};
static void console_register_types(void) { type_register_static(&console_type); }
type_init(console_register_types)
