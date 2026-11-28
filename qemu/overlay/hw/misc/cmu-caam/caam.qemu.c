/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original shared adapter. This profile never reads/writes guest DMA memory. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "caam.qemu.h"
#include "caam.h"

typedef struct CmuCaamState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq[CAAM_RINGS];
    QEMUTimer *timer;
    Caam core;
    unsigned diagnostics;
    bool closing;
} CmuCaamState;
#define CMU_CAAM(obj) OBJECT_CHECK(CmuCaamState, (obj), CAAM_QOM_TYPE)

static uint64_t caam_now(void)
{ return (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL); }

static void caam_checked(CaamResult rc)
{
    if (rc != CAAM_OK) {
        error_report("CMU CAAM invalid virtual clock/lifecycle operation: %u", (unsigned)rc);
        abort();
    }
}
static void caam_schedule(CmuCaamState *s)
{
    uint64_t deadline;
    for (unsigned n = 0; n < CAAM_RINGS; ++n) {
        qemu_set_irq(s->irq[n], caam_irq(&s->core, n));
    }
    if (!s->timer) { return; }
    if (!s->closing && caam_deadline(&s->core, &deadline)) {
        timer_mod_ns(s->timer, (int64_t)deadline);
    } else { timer_del(s->timer); }
}
static void caam_timer(void *opaque)
{
    CmuCaamState *s = opaque;
    if (s->closing || !s->timer) { return; }
    caam_checked(caam_advance(&s->core, caam_now()));
    caam_schedule(s);
}
static MemTxResult caam_diagnostic(CmuCaamState *s, bool write, hwaddr off,
                                    uint64_t value, unsigned size, CaamResult rc)
{
    /* Lifetime bound, including guest resets. No unbounded log on polling. */
    if (s->diagnostics < 16) {
        ++s->diagnostics;
        qemu_log_mask(LOG_UNIMP | LOG_GUEST_ERROR,
                      "CMU_CAAM_CAPABILITY write=%u offset=%" HWADDR_PRIx
                      " value=%" PRIx64 " size=%u reason=%u profile=" CAAM_PROFILE "\n",
                      (unsigned)write, off, value, size, (unsigned)rc);
    }
    return MEMTX_ERROR;
}
static MemTxResult caam_mmio_read(void *opaque, hwaddr off, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    CmuCaamState *s = opaque;
    uint32_t data = 0;
    CaamResult rc;
    (void)attrs;
    *value = 0;
    if (s->closing) { rc = CAAM_CLOSED; }
    else if (size != 4 || off >= CAAM_BYTES) { rc = CAAM_ACCESS; }
    else { rc = caam_read(&s->core, (uint32_t)off, &data); }
    if (rc != CAAM_OK) { return caam_diagnostic(s, false, off, 0, size, rc); }
    *value = data;
    return MEMTX_OK;
}
static MemTxResult caam_mmio_write(void *opaque, hwaddr off, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    CmuCaamState *s = opaque;
    CaamResult rc;
    (void)attrs;
    if (s->closing) { rc = CAAM_CLOSED; }
    else if (size != 4 || off >= CAAM_BYTES) { rc = CAAM_ACCESS; }
    else { rc = caam_write(&s->core, (uint32_t)off, (uint32_t)value, caam_now()); }
    if (rc != CAAM_OK) { return caam_diagnostic(s, true, off, value, size, rc); }
    caam_schedule(s);
    return MEMTX_OK;
}
static const MemoryRegionOps caam_mmio_ops = {
    .read_with_attrs = caam_mmio_read, .write_with_attrs = caam_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4, .unaligned = false },
    .impl = { .min_access_size = 4, .max_access_size = 4 }
};
bool cmu_caam_set_clock(DeviceState *dev, bool enabled)
{
    CmuCaamState *s;
    if (!dev || !object_dynamic_cast(OBJECT(dev), CAAM_QOM_TYPE) || !dev->realized) {
        return false;
    }
    s = CMU_CAAM(dev);
    if (s->closing || !s->timer ||
        caam_set_clock(&s->core, enabled, caam_now()) != CAAM_OK) { return false; }
    caam_schedule(s);
    return true;
}
static void caam_device_reset(DeviceState *dev)
{
    CmuCaamState *s = CMU_CAAM(dev);
    if (s->closing || !s->timer) { return; }
    timer_del(s->timer);
    caam_checked(caam_reset(&s->core, caam_now()));
    caam_schedule(s);
}
static void caam_realize(DeviceState *dev, Error **errp)
{
    CmuCaamState *s = CMU_CAAM(dev);
    (void)errp;
    if (!caam_init(&s->core, caam_now())) {
        error_report("CMU CAAM invalid initial virtual time"); abort();
    }
    s->closing = false;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, caam_timer, s);
    caam_schedule(s);
}
static void caam_unrealize(DeviceState *dev)
{
    CmuCaamState *s = CMU_CAAM(dev);
    s->closing = true;
    if (s->timer) { timer_del(s->timer); }
    caam_close(&s->core);
    caam_schedule(s);
    if (s->timer) { timer_free(s->timer); s->timer = NULL; }
}
static void caam_instance_init(Object *obj)
{
    CmuCaamState *s = CMU_CAAM(obj);
    for (unsigned n = 0; n < CAAM_RINGS; ++n) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[n]);
    }
    memory_region_init_io(&s->mmio, obj, &caam_mmio_ops, s, CAAM_QOM_TYPE, CAAM_BYTES);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}
static int caam_post_load(void *opaque, int version_id)
{
    CmuCaamState *s = opaque;
    (void)version_id;
    caam_schedule(s);
    return 0;
}
static const VMStateDescription caam_migration = {
    .name = CAAM_QOM_TYPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = caam_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, CmuCaamState),
        VMSTATE_BUFFER_UNSAFE(core, CmuCaamState, 1, sizeof(Caam)),
        VMSTATE_END_OF_LIST()
    },
};
static void caam_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    (void)data;
    dc->realize = caam_realize;
    dc->unrealize = caam_unrealize;
    device_class_set_legacy_reset(dc, caam_device_reset);
    dc->vmsd = &caam_migration;
    dc->desc = "Virtual CAAM job-ring control; no crypto/RNG/DMA engines";
}
static const TypeInfo caam_type = {
    .name = CAAM_QOM_TYPE, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CmuCaamState), .instance_init = caam_instance_init,
    .class_init = caam_class_init
};
static void caam_register_type(void) { type_register_static(&caam_type); }
type_init(caam_register_type)
