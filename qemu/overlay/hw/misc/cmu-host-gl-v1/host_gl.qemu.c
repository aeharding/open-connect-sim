/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * cmu-host-gl-v1: host GLES2 command-stream passthrough MMIO device.
 *
 * Under Emscripten/WASM, forwards guest GLES2 command buffers synchronously to
 * Module.onCmuGlSubmit(...) backed by a WebGL2 OffscreenCanvas in the worker
 * thread (zero software rasterization, direct 60 FPS GPU presentation).
 *
 * When no host GL backend is attached (e.g. headless native builds), REG_CAPS
 * returns 0 and guest wrappers automatically fall back to Mesa Softpipe.
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "hw/core/cpu.h"
#include "hw/core/sysbus.h"
#include "system/memory.h"
#include "host_gl.qemu.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

typedef struct CmuHostGlState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t caps;
    uint32_t submits;
    uint8_t *cmd_buf;
    size_t cmd_cap;
    uint8_t *resp_buf;
    size_t resp_cap;
} CmuHostGlState;

#define CMU_HOST_GL(o) OBJECT_CHECK(CmuHostGlState, (o), TYPE_CMU_HOST_GL)

static uint32_t host_gl_query_caps(void)
{
#ifdef __EMSCRIPTEN__
    int caps = MAIN_THREAD_EM_ASM_INT({
        if (typeof Module !== 'undefined' && typeof Module.getCmuHostGlCaps === 'function') {
            return Module.getCmuHostGlCaps() | 0;
        }
        return 0;
    });
    return (uint32_t)caps;
#else
    if (getenv("CMU_HOSTGL_DRYRUN") != NULL) {
        return CMU_HGL_CAP_PRESENT | CMU_HGL_CAP_DIRECT_CANVAS;
    }
    return 0u;
#endif
}

static bool host_gl_ensure_buf(uint8_t **buf, size_t *cap, size_t need)
{
    if (need <= *cap) {
        return true;
    }
    size_t next = *cap ? *cap : (256u * 1024u);
    while (next < need) {
        next *= 2u;
    }
    uint8_t *p = g_try_realloc(*buf, next);
    if (!p) {
        return false;
    }
    *buf = p;
    *cap = next;
    return true;
}

static uint64_t host_gl_read(void *opaque, hwaddr offset, unsigned size)
{
    CmuHostGlState *s = opaque;
    if (size != 4) {
        return 0;
    }
    switch (offset) {
    case CMU_HGL_REG_MAGIC:
        return CMU_HGL_MAGIC;
    case CMU_HGL_REG_CAPS:
        return s->caps;
    case CMU_HGL_REG_COUNT:
        return s->submits;
    default:
        return 0;
    }
}

static void host_gl_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    CmuHostGlState *s = opaque;
    if (size != 4 || offset != CMU_HGL_REG_SUBMIT) {
        return;
    }
    CPUState *cs = current_cpu;
    if (!cs) {
        return;
    }
    vaddr sub_va = (vaddr)(uint32_t)value;
    CmuHostGlSubmit sub;
    if (cpu_memory_rw_debug(cs, sub_va, &sub, sizeof(sub), false) != 0) {
        return;
    }
    if (sub.cmd_len == 0 || sub.cmd_len > CMU_HGL_MAX_CMD_BYTES ||
        sub.resp_cap > CMU_HGL_MAX_RESP_BYTES ||
        sub.cmd_va < 0x1000u) {
        return;
    }
    if (!host_gl_ensure_buf(&s->cmd_buf, &s->cmd_cap, sub.cmd_len)) {
        return;
    }
    if (sub.resp_cap > 0 &&
        !host_gl_ensure_buf(&s->resp_buf, &s->resp_cap, sub.resp_cap)) {
        return;
    }
    if (cpu_memory_rw_debug(cs, (vaddr)sub.cmd_va, s->cmd_buf, sub.cmd_len, false) != 0) {
        return;
    }

    int32_t resp_len = -1;
#ifdef __EMSCRIPTEN__
    /* Under -sPROXY_TO_PTHREAD=1, the Emscripten main runtime thread never
     * acquires QEMU BQL, so calling MAIN_THREAD_EM_ASM_INT directly while BQL
     * is held is deadlock-free and keeps TCG MMIO exit state intact. */
    resp_len = MAIN_THREAD_EM_ASM_INT({
        if (typeof Module !== 'undefined' && typeof Module.onCmuGlSubmit === 'function') {
            return Module.onCmuGlSubmit(Number($0), Number($1), Number($2), Number($3), Number($4)) | 0;
        }
        return -1;
    }, (uintptr_t)s->cmd_buf, (uint32_t)sub.cmd_len,
       (uintptr_t)(sub.resp_cap ? s->resp_buf : NULL),
       (uint32_t)sub.resp_cap, (uint32_t)sub.flags);
#else
    /* Optional dry-run command-stream validator for native CI/debugging. */
    if (s->caps & CMU_HGL_CAP_PRESENT) {
        resp_len = 0;
        size_t pos = 0;
        uint32_t last_op = 0;
        uint32_t last_p1 = 0;
        while (pos + 8 <= sub.cmd_len) {
            uint32_t op, total;
            memcpy(&op, s->cmd_buf + pos, 4);
            memcpy(&total, s->cmd_buf + pos + 4, 4);
            if (total < 8 || pos + total > sub.cmd_len) break;
            last_op = op;
            if (total >= 16) {
                memcpy(&last_p1, s->cmd_buf + pos + 12, 4);
            }
            pos += total;
        }
        if (sub.resp_cap >= 4 && s->resp_buf) {
            uint32_t v = 0;
            if (last_op == 110) { v = 0; resp_len = 4; }            /* GET_ERROR */
            else if (last_op == 111 || last_op == 113) {
                /* COMPILE_STATUS (0x8B81), LINK_STATUS (0x8B82), VALIDATE_STATUS (0x8B83) -> 1; counts/logs -> 0 */
                v = (last_p1 == 0x8B81u || last_p1 == 0x8B82u || last_p1 == 0x8B83u) ? 1u : 0u;
                resp_len = 4;
            }
            else if (last_op == 115 || last_op == 116) { v = 0; resp_len = 4; } /* ATTRIB / UNIFORM LOC */
            else if (last_op == 119) { v = 0x8CD5u; resp_len = 4; } /* FRAMEBUFFER_COMPLETE */
            else if (last_op == 121) { /* READ_PIXELS -> return requested RGBA bytes zeroed */
                resp_len = (int32_t)sub.resp_cap;
                memset(s->resp_buf, 0, (size_t)resp_len);
                uint32_t blen = sub.resp_cap > 4 ? sub.resp_cap - 4 : 0;
                memcpy(s->resp_buf, &blen, 4);
            }
            else if (last_op == 112 || last_op == 114 || last_op == 120 || last_op == 122 || last_op == 123) {
                v = 0; resp_len = 4;
            } else if ((last_op == 117 || last_op == 118) && sub.resp_cap >= 12) {
                memset(s->resp_buf, 0, 12);
                resp_len = 12;
            }
            if (resp_len == 4) {
                memcpy(s->resp_buf, &v, 4);
            }
        }
        if ((sub.flags & 1u) || (s->submits % 100 == 0)) {
            fprintf(stderr, "CMU_HOSTGL_DRYRUN submit=%u len=%u last_op=%u flags=%u resp=%d\n",
                    s->submits, sub.cmd_len, last_op, sub.flags, resp_len);
        }
    }
#endif
    if (resp_len < 0 || (uint32_t)resp_len > sub.resp_cap) {
        return;
    }
    if (resp_len > 0 && sub.resp_va >= 0x1000u) {
        if (cpu_memory_rw_debug(cs, (vaddr)sub.resp_va, s->resp_buf, (uint32_t)resp_len, true) != 0) {
            return;
        }
    }
    sub.status = 1u;
    sub.resp_len = (uint32_t)resp_len;
    s->submits++;
    cpu_memory_rw_debug(cs, sub_va, &sub, sizeof(sub), true);
}

static const MemoryRegionOps host_gl_ops = {
    .read = host_gl_read,
    .write = host_gl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void host_gl_realize(DeviceState *dev, Error **errp)
{
    CmuHostGlState *s = CMU_HOST_GL(dev);
    (void)errp;
    s->caps = host_gl_query_caps();
    memory_region_init_io(&s->mmio, OBJECT(dev), &host_gl_ops, s,
                          TYPE_CMU_HOST_GL, CMU_HOST_GL_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
}

static void host_gl_finalize(Object *obj)
{
    CmuHostGlState *s = CMU_HOST_GL(obj);
    g_free(s->cmd_buf);
    g_free(s->resp_buf);
    s->cmd_buf = NULL;
    s->resp_buf = NULL;
}

static void host_gl_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    (void)data;
    dc->realize = host_gl_realize;
    dc->desc = "CMU host GLES2 command-stream passthrough v1";
}

static const TypeInfo host_gl_type = {
    .name = TYPE_CMU_HOST_GL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CmuHostGlState),
    .instance_finalize = host_gl_finalize,
    .class_init = host_gl_class_init,
};

static void host_gl_register(void)
{
    type_register_static(&host_gl_type);
}
type_init(host_gl_register)
