/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Sparse virtual controls/model. Unsupported identity/commands stay decode errors. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "vivante_control.qemu.h"

typedef struct CmuVivControl {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    QEMUTimer *timer;
    VivControl core;
    VivControlTarget target;
    unsigned diagnostics;
    bool closing, failed, target_locked;
} CmuVivControl;
#define CMU_VIV_CONTROL(obj) OBJECT_CHECK(CmuVivControl, (obj), VIV_CONTROL_QOM_TYPE)

static void viv_schedule(CmuVivControl *s)
{
    uint64_t due;
    if (!s->timer) { return; }
    if (!s->closing && !s->failed && viv_control_deadline(&s->core, &due)) {
        timer_mod_ns(s->timer, (int64_t)due);
    } else { timer_del(s->timer); }
}
static bool viv_now(CmuVivControl *s, uint64_t *now)
{
    int64_t time = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (time < 0 || (uint64_t)time < s->core.now) {
        if (!s->failed) { error_report("CMU Vivante control invalid virtual time"); }
        s->failed = true;
        viv_schedule(s);
        return false;
    }
    *now = (uint64_t)time;
    return true;
}
static bool viv_checked(CmuVivControl *s, VivControlResult rc)
{
    if (rc == VIV_CONTROL_OK) { return true; }
    if (!s->failed) {
        error_report("CMU Vivante control owner/timer failure: %u", (unsigned)rc);
    }
    s->failed = true;
    viv_schedule(s);
    return false;
}
static void viv_timer(void *opaque)
{
    CmuVivControl *s = opaque;
    uint64_t now;
    assert(bql_locked());
    if (s->closing || s->failed || !s->timer || !viv_now(s, &now)) { return; }
    if (viv_checked(s, viv_control_advance(&s->core, now))) { viv_schedule(s); }
}
static bool viv_accepts(void *opaque, hwaddr off, unsigned size,
                         bool write, MemTxAttrs attrs)
{
    CmuVivControl *s = opaque;
    (void)attrs;
    /* No state/time change: invalid dispatch remains QEMU DECODE_ERROR. */
    return off < VIV_CONTROL_BYTES &&
           viv_control_accepts_target(s->core.target, (uint32_t)off, size, write);
}
static MemTxResult viv_diagnostic(CmuVivControl *s, bool write, hwaddr off,
                                  uint64_t value, VivControlResult rc)
{
    if (s->diagnostics < 16) {
        ++s->diagnostics;
        qemu_log_mask(LOG_UNIMP | LOG_GUEST_ERROR,
                      "CMU_VIVANTE_CONTROL_UNSUPPORTED write=%u offset=%" HWADDR_PRIx
                      " value=%" PRIx64 " reason=%u profile=%s\n",
                      (unsigned)write, off, value, (unsigned)rc,
                      viv_control_target_name(s->target));
    }
    return MEMTX_ERROR;
}
static MemTxResult viv_read(void *opaque, hwaddr off, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    CmuVivControl *s = opaque;
    uint32_t data = 0;
    VivControlResult rc;
    (void)attrs;
    assert(bql_locked());
    *value = 0;
    if (!viv_accepts(s, off, size, false, attrs)) { return MEMTX_DECODE_ERROR; }
    if (s->closing || s->failed) { return MEMTX_ERROR; }
    /* Read is pure even if the timer is due but has not been dispatched. */
    rc = viv_control_read(&s->core, (uint32_t)off, size, &data);
    if (rc != VIV_CONTROL_OK) { return viv_diagnostic(s, false, off, 0, rc); }
    *value = data;
    return MEMTX_OK;
}
static MemTxResult viv_write(void *opaque, hwaddr off, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    CmuVivControl *s = opaque;
    uint64_t now;
    VivControlResult rc;
    assert(bql_locked());
    if (!viv_accepts(s, off, size, true, attrs)) { return MEMTX_DECODE_ERROR; }
    if (s->closing || s->failed) { return MEMTX_ERROR; }
    if (value > UINT32_MAX) { return viv_diagnostic(s, true, off, value, VIV_CONTROL_ACCESS); }
    rc = viv_control_validate_write(&s->core, (uint32_t)off, size, (uint32_t)value);
    if (rc != VIV_CONTROL_OK) { return viv_diagnostic(s, true, off, value, rc); }
    if (!viv_now(s, &now)) { return MEMTX_ERROR; }
    rc = viv_control_write(&s->core, (uint32_t)off, size, (uint32_t)value, now);
    if (rc != VIV_CONTROL_OK) {
        if (rc == VIV_CONTROL_TIME || rc == VIV_CONTROL_EXHAUSTED) { viv_checked(s, rc); }
        return viv_diagnostic(s, true, off, value, rc);
    }
    viv_schedule(s);
    return MEMTX_OK;
}
static const MemoryRegionOps viv_ops = {
    .read_with_attrs = viv_read, .write_with_attrs = viv_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4,
               .unaligned = false, .accepts = viv_accepts },
    .impl = { .min_access_size = 4, .max_access_size = 4 }
};
bool cmu_vivante_control_select_target(DeviceState *dev, VivControlTarget target)
{
    CmuVivControl *s;
    assert(bql_locked());
    if (!dev || !viv_control_target_name(target) ||
        !object_dynamic_cast(OBJECT(dev), VIV_CONTROL_QOM_TYPE)) { return false; }
    s = CMU_VIV_CONTROL(dev);
    if (dev->realized || s->target_locked || s->closing) { return false; }
    s->target = target;
    return true;
}
bool cmu_vivante_control_set_inputs(DeviceState *dev, const VivControlInputs *pins)
{
    CmuVivControl *s;
    uint64_t now;
    assert(bql_locked());
    if (!dev || !object_dynamic_cast(OBJECT(dev), VIV_CONTROL_QOM_TYPE) || !dev->realized) {
        return false;
    }
    s = CMU_VIV_CONTROL(dev);
    if (s->closing || s->failed || !s->timer || !viv_now(s, &now)) { return false; }
    if (!viv_checked(s, viv_control_inputs(&s->core, pins, now))) { return false; }
    viv_schedule(s);
    return true;
}
static void viv_device_reset(DeviceState *dev)
{
    CmuVivControl *s = CMU_VIV_CONTROL(dev);
    uint64_t now;
    assert(bql_locked());
    if (s->closing || s->failed || !s->timer || !viv_now(s, &now)) { return; }
    if (viv_checked(s, viv_control_reset(&s->core, now))) { viv_schedule(s); }
}
static void viv_realize(DeviceState *dev, Error **errp)
{
    CmuVivControl *s = CMU_VIV_CONTROL(dev);
    int64_t now;
    assert(bql_locked());
    s->target_locked = true; /* Lifetime lock precedes even the clock read. */
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (now < 0 || !viv_control_init_target(&s->core, (uint64_t)now, s->target)) {
        error_setg(errp, "CMU Vivante control invalid initial virtual time");
        return;
    }
    s->closing = false;
    s->failed = false;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, viv_timer, s);
    viv_schedule(s);
}
static void viv_unrealize(DeviceState *dev)
{
    CmuVivControl *s = CMU_VIV_CONTROL(dev);
    assert(bql_locked());
    s->closing = true;
    if (s->timer) { timer_del(s->timer); }
    viv_control_close(&s->core);
    if (s->timer) { timer_free(s->timer); s->timer = NULL; }
}
static void viv_instance_init(Object *obj)
{
    CmuVivControl *s = CMU_VIV_CONTROL(obj);
    s->target = VIV_CONTROL_DEFAULT_RESET_ONLY;
    memory_region_init_io(&s->mmio, obj, &viv_ops, s, VIV_CONTROL_QOM_TYPE, VIV_CONTROL_BYTES);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}
static int viv_post_load(void *opaque, int version_id)
{
    CmuVivControl *s = opaque;
    (void)version_id;
    viv_schedule(s);
    return 0;
}
static const VMStateDescription viv_migration = {
    .name = VIV_CONTROL_QOM_TYPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = viv_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, CmuVivControl),
        VMSTATE_BUFFER_UNSAFE(core, CmuVivControl, 1, sizeof(VivControl)),
        VMSTATE_BOOL(failed, CmuVivControl),
        VMSTATE_END_OF_LIST()
    },
};
static void viv_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    (void)data;
    dc->realize = viv_realize;
    dc->unrealize = viv_unrealize;
    device_class_set_legacy_reset(dc, viv_device_reset);
    dc->vmsd = &viv_migration;
    dc->desc = "Partial virtual Vivante controls/model; no jobs, DMA or rendering";
}
static const TypeInfo viv_type = {
    .name = VIV_CONTROL_QOM_TYPE, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CmuVivControl), .instance_init = viv_instance_init,
    .class_init = viv_class_init
};
static void viv_register_type(void) { type_register_static(&viv_type); }
type_init(viv_register_type)
