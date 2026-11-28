/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original QEMU adapter shared unchanged by native and Wasm builds. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "apbh.qemu.h"

typedef struct CmuApbhState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUBH *bh;
    Apbh core;
} CmuApbhState;
#define CMU_APBH(obj) OBJECT_CHECK(CmuApbhState, (obj), APBH_QOM_TYPE)

static int32_t bus_range(void *opaque, uint32_t addr, uint32_t len, uint32_t write)
{
    (void)opaque;
    return address_space_access_valid(&address_space_memory,addr,len,write!=0,
                                      MEMTXATTRS_UNSPECIFIED);
}
static int32_t bus_read(void *opaque, uint32_t addr, uint8_t *data, uint32_t len)
{
    (void)opaque;
    return address_space_read(&address_space_memory,addr,MEMTXATTRS_UNSPECIFIED,
                              data,len)==MEMTX_OK;
}
static int32_t bus_write(void *opaque, uint32_t addr, const uint8_t *data, uint32_t len)
{
    (void)opaque;
    return address_space_write(&address_space_memory,addr,MEMTXATTRS_UNSPECIFIED,
                               data,len)==MEMTX_OK;
}
static void irq_set(void *opaque, uint32_t level)
{
    qemu_set_irq(((CmuApbhState *)opaque)->irq,level);
}
static void defer(void *opaque)
{
    qemu_bh_schedule(((CmuApbhState *)opaque)->bh);
}
static void diagnostic(void *opaque, uint32_t n, enum ApbhCapability why)
{
    CmuApbhState *s=opaque;
    qemu_log_mask(LOG_UNIMP|LOG_GUEST_ERROR,
                  "CMU_APBH_CAPABILITY channel=%u reason=%u current=%08x next=%08x\n",
                  n,(unsigned)why,s->core.ch[n].current,s->core.ch[n].next);
}
static void run(void *opaque)
{
    apbh_run(&((CmuApbhState *)opaque)->core,64);
}
static MemTxResult mmio_read(void *opaque, hwaddr off, uint64_t *value,
                              unsigned size, MemTxAttrs attrs)
{
    CmuApbhState *s=opaque;
    uint32_t data=0;
    (void)attrs;
    if (size!=4 || apbh_read(&s->core,(uint32_t)off,&data)!=APBH_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,"CMU_APBH unsupported read offset=%"HWADDR_PRIx" size=%u\n",off,size);
        return MEMTX_ERROR;
    }
    *value=data; return MEMTX_OK;
}
static MemTxResult mmio_write(void *opaque, hwaddr off, uint64_t value,
                               unsigned size, MemTxAttrs attrs)
{
    enum ApbhResult result;
    (void)attrs;
    if (size!=4) return MEMTX_ERROR;
    result=apbh_write(&((CmuApbhState *)opaque)->core,(uint32_t)off,(uint32_t)value);
    if (result==APBH_BAD_ACCESS) {
        qemu_log_mask(LOG_GUEST_ERROR,"CMU_APBH unsupported write offset=%"HWADDR_PRIx"\n",off);
        return MEMTX_ERROR;
    }
    /* A missing model capability is NOT a fabricated bus/controller error. */
    return MEMTX_OK;
}
static const MemoryRegionOps mmio_ops={
    .read_with_attrs=mmio_read,.write_with_attrs=mmio_write,
    .endianness=DEVICE_LITTLE_ENDIAN,
    .valid={.min_access_size=4,.max_access_size=4},
    .impl={.min_access_size=4,.max_access_size=4}
};
static void reset(DeviceState *dev)
{
    CmuApbhState *s=CMU_APBH(dev);
    qemu_bh_cancel(s->bh); apbh_reset(&s->core);
}
static void realize(DeviceState *dev, Error **errp)
{
    static const ApbhOps ops={bus_range,bus_read,bus_write,irq_set,defer,diagnostic};
    CmuApbhState *s=CMU_APBH(dev);
    (void)errp;
    sysbus_init_irq(SYS_BUS_DEVICE(dev),&s->irq);
    s->bh=qemu_bh_new(run,s);
    apbh_init(&s->core,&ops,s);
    memory_region_init_io(&s->mmio,OBJECT(dev),&mmio_ops,s,APBH_QOM_TYPE,0x2000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev),&s->mmio);
}
static void unrealize(DeviceState *dev)
{
    CmuApbhState *s=CMU_APBH(dev);
    qemu_bh_cancel(s->bh); qemu_bh_delete(s->bh);
}
Apbh *cmu_apbh_core(DeviceState *dev)
{
    return &CMU_APBH(dev)->core;
}
static const VMStateDescription migration = {
    .name = APBH_QOM_TYPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(core.ctrl0, CmuApbhState),
        VMSTATE_UINT32(core.ctrl1, CmuApbhState),
        VMSTATE_UINT32(core.ctrl2, CmuApbhState),
        VMSTATE_UINT32(core.channel_ctrl, CmuApbhState),
        VMSTATE_UINT32(core.burst, CmuApbhState),
        VMSTATE_UINT32(core.debug, CmuApbhState),
        VMSTATE_UINT32(core.queued, CmuApbhState),
        VMSTATE_UINT32(core.cursor, CmuApbhState),
        VMSTATE_UINT32(core.irq_level, CmuApbhState),
        VMSTATE_INT32(core.lock_owner, CmuApbhState),
        VMSTATE_UINT64(core.generation, CmuApbhState),
        VMSTATE_BUFFER_UNSAFE(core.ch, CmuApbhState, 1, sizeof(ApbhChannel) * APBH_CHANNELS),
        VMSTATE_END_OF_LIST()
    },
};
static void class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc=DEVICE_CLASS(klass);
    (void)data;
    dc->realize=realize;dc->unrealize=unrealize;
    device_class_set_legacy_reset(dc,reset);
    dc->vmsd=&migration;dc->desc="Experimental functional i.MX6 APBH; no NAND peer";
}
static const TypeInfo info={.name=APBH_QOM_TYPE,.parent=TYPE_SYS_BUS_DEVICE,
    .instance_size=sizeof(CmuApbhState),.class_init=class_init};
static void register_type(void) { type_register_static(&info); }
type_init(register_type)
