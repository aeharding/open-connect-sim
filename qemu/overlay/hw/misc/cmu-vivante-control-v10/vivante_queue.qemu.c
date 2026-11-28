/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Serialized RAM-only virtual queue adapter. No DMA/MMU bypass to MMIO. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "migration/vmstate.h"
#include "vivante_queue.qemu.h"

typedef struct CmuVivQueue {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *timer;
    VivQueue queue;
    VivControl control;
    VivControlInputs pins;
    uint32_t ram_base, address, command, tables[5], extensions[5];
    uint64_t ram_length, last_time;
    unsigned witnesses;
    bool configured, locked, closing, failed;
} CmuVivQueue;
#define CMU_VIV_QUEUE(o) OBJECT_CHECK(CmuVivQueue,(o),VIV_QUEUE_QOM_TYPE)
static uint64_t queue_cookie;

static void queue_witness(CmuVivQueue *s,const char *kind)
{
    VivQueueSnapshot v;
    if ((strcmp(kind,"fault")!=0 && s->witnesses>=64) || viv_queue_snapshot(&s->queue,&v)!=VQ_OK) { return; }
    ++s->witnesses;
    error_report("CMU_VIVANTE_QUEUE %s cookie=%" PRIu64 " epoch=%" PRIu64
                 " job=%" PRIu64 " pc=%" PRIx64 " phase=%u retired=%" PRIu64
                 " barrier=%" PRIu64 " boundaries=%" PRIu64 " reads=%" PRIu64
                 " pending=%08x ack=%08x acks=%" PRIu64 " fault=%u fault_pc=%" PRIx64
                 " fault_hdr=%08x fault_arg=%08x",
                 kind,v.cookie,v.epoch,v.job,v.pc,v.phase,v.retired,v.barrier_epoch,
                 v.boundaries,v.settled_reads,v.pending,v.last_ack,v.irq_acks,v.fault,v.fault_pc,
                 v.fault_hdr,v.fault_arg);
}
static bool queue_now(CmuVivQueue *s,uint64_t *now)
{
    int64_t n=qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (n<0 || (uint64_t)n<s->last_time) {
        s->failed=true;if (s->timer) { timer_del(s->timer); }
        queue_witness(s,"invalid-clock");return false;
    }
    s->last_time=(uint64_t)n;*now=(uint64_t)n;return true;
}
static bool queue_pins(CmuVivQueue *s,uint64_t now)
{
    VivControlInputs p=s->pins;
    uint32_t phase=s->queue.view.phase;
    bool active=phase!=VQ_IDLE && phase!=VQ_PARKED && phase!=VQ_FAULT && phase!=VQ_CLOSED;
    p.busy|=active?(VIV_CONTROL_BUSY_FE|VIV_CONTROL_BUSY_2D):0;
    p.quiescent=p.quiescent && !active && !s->queue.view.borrowed;
    if (viv_control_inputs(&s->control,&p,now)!=VIV_CONTROL_OK) { s->failed=true;return false; }
    return true;
}
static bool queue_can_run(CmuVivQueue *s)
{
    return s->pins.powered && s->pins.clocked &&
           !(s->control.control&(VIV_CONTROL_RESET|VIV_CONTROL_ISOLATE|3));
}
static void queue_schedule(CmuVivQueue *s,uint64_t now)
{
    uint64_t due=UINT64_MAX,control_due;
    if (!s->timer) { return; }
    qemu_set_irq(s->irq,s->queue.view.irq && !s->closing);
    if (!s->closing && !s->failed) {
        if (viv_control_deadline(&s->control,&control_due)) { due=control_due; }
        uint32_t phase=s->queue.view.phase;
        if (queue_can_run(s) && phase!=VQ_IDLE && phase!=VQ_FAULT && phase!=VQ_CLOSED) {
            /* Poll parked ring every 5ms (200Hz) instead of 0.1ms (10kHz) to avoid thrashing QEMU BQL. */
            uint64_t delay=phase==VQ_PARKED?UINT64_C(5000000):1;
            if (now>(uint64_t)INT64_MAX-delay) { s->failed=true; }
            else if (now+delay<due) { due=now+delay; }
        }
    }
    if (s->failed || s->closing || due==UINT64_MAX) { timer_del(s->timer); }
    else { timer_mod_ns(s->timer,(int64_t)due); }
}
static bool queue_ram_read(CmuVivQueue *s,const VivQueueRequest *r,uint8_t bytes[8])
{
    hwaddr xlat=0,len=r->length;
    bool ok=false;
    if (r->length!=8 || r->address<s->ram_base ||
        (uint64_t)r->address+8>(uint64_t)s->ram_base+s->ram_length) { return false; }
    RCU_READ_LOCK_GUARD();
    /* Reject IOMMU/MMIO before translate can invoke any foreign callback. The
     * section's returned reference stays owned through mapping and read. */
    MemoryRegionSection section=memory_region_find(address_space_memory.root,r->address,8);
    MemoryRegion *mr=section.mr;
    if (!mr) { return false; }
    if (!memory_region_is_ram(mr) || memory_region_is_rom(mr) ||
        memory_region_is_romd(mr) || memory_region_is_ram_device(mr) || memory_region_is_iommu(mr)) {
        memory_region_unref(mr);return false;
    }
    MemoryRegion *translated=address_space_translate(&address_space_memory,r->address,&xlat,&len,false,
                                                    MEMTXATTRS_UNSPECIFIED);
    if (translated==mr && len>=8 && xlat<=memory_region_size(mr) &&
        memory_region_size(mr)-xlat>=8) {
        uint8_t *p=(uint8_t *)memory_region_get_ram_ptr(mr)+xlat;
        if (((uintptr_t)p&7)==0) {
            /* One aligned acquired word observes address-first/header-last
             * publication. WAIT also receives a later fresh confirmation. */
            uint64_t data=qatomic_read((uint64_t *)p);
            smp_rmb();memcpy(bytes,&data,8);ok=true;
        }
    }
    memory_region_unref(mr); /* All actual read ownership settled before complete. */
    return ok;
}
static void queue_timer(void *opaque)
{
    CmuVivQueue *s=opaque;uint64_t now;
    assert(bql_locked());
    if (s->closing || s->failed || !s->timer || !queue_now(s,&now)) { return; }
    if (!queue_pins(s,now) || viv_control_advance(&s->control,now)!=VIV_CONTROL_OK) {
        s->failed=true;queue_schedule(s,now);return;
    }
    uint64_t boundaries=s->queue.view.boundaries;
    if (queue_can_run(s)) {
        if (s->queue.view.phase==VQ_PARKED) { viv_queue_wake(&s->queue); }
        /* One callback has <=64 bounded units and <=64 eight-byte reads. */
        for (unsigned i=0;i<64;i++) {
            if (viv_queue_run(&s->queue,1)!=VQ_OK) { break; }
            VivQueueRequest r;
            if (viv_queue_request(&s->queue,&r)==VQ_OK) {
                uint8_t data[8];
                if (viv_queue_claim(&s->queue,r.token)!=VQ_OK) { s->failed=true;break; }
                bool ok=queue_ram_read(s,&r,data);
                VivQueueResult rc=viv_queue_complete(&s->queue,r.token,
                                         ok?VQ_READ_OK:VQ_READ_FAULT,ok?data:NULL,ok?8:0);
                if (rc!=VQ_OK) { break; }
            }
            if (s->queue.view.phase==VQ_PARKED || s->queue.view.phase==VQ_IDLE ||
                s->queue.view.phase==VQ_FAULT) { break; }
        }
    }
    if (s->queue.view.phase==VQ_FAULT) { queue_witness(s,"fault"); }
    else if (s->queue.view.boundaries!=boundaries) { queue_witness(s,"retired-boundary"); }
    queue_pins(s,now);queue_schedule(s,now);
}
static bool queue_register(hwaddr a,bool write)
{
    return a==0x14 || (!write && a==0x10) || a==0x34 || a==0x654 || a==0x658 ||
           (a>=0x400 && a<=0x410 && !(a&3)) || (a>=0x418 && a<=0x428 && !(a&3));
}
static bool queue_accepts(void *opaque,hwaddr a,unsigned size,bool write,MemTxAttrs attrs)
{
    (void)opaque;(void)attrs;
    return size==4 && !(a&3) && a<0x4000 &&
        (queue_register(a,write) || viv_control_accepts_target(VIV_CONTROL_VIRTUAL_GC320_RESET_CONTROL,a,size,write));
}
static MemTxResult queue_read(void *opaque,hwaddr a,uint64_t *value,unsigned size,MemTxAttrs attrs)
{
    CmuVivQueue *s=opaque;uint32_t v=0;
    assert(bql_locked());*value=0;
    if (!queue_accepts(s,a,size,false,attrs)) { return MEMTX_DECODE_ERROR; }
    if (s->closing || s->failed || !s->pins.powered) { return MEMTX_ERROR; }
    if (a==0x10) {
        if (viv_queue_ack(&s->queue,&v)!=VQ_OK) { return MEMTX_ERROR; }
        qemu_set_irq(s->irq,s->queue.view.irq);
        if (v) { queue_witness(s,"irq-read-clear"); }
    } else if (a==0x14) { v=s->queue.view.enable; }
    else if (a==0x34) { v=0; }
    else if (a==0x654) { v=s->address; }
    else if (a==0x658) { v=s->command; }
    else if (a>=0x400 && a<=0x410) { v=s->tables[(a-0x400)/4]; }
    else if (a>=0x418 && a<=0x428) { v=s->extensions[(a-0x418)/4]; }
    else if (viv_control_read(&s->control,a,size,&v)!=VIV_CONTROL_OK) { return MEMTX_ERROR; }
    *value=v;return MEMTX_OK;
}
static MemTxResult queue_write(void *opaque,hwaddr a,uint64_t value,unsigned size,MemTxAttrs attrs)
{
    CmuVivQueue *s=opaque;uint64_t now;
    assert(bql_locked());
    if (!queue_accepts(s,a,size,true,attrs)) { return MEMTX_DECODE_ERROR; }
    if (s->closing || s->failed || !s->pins.powered || value>UINT32_MAX) { return MEMTX_ERROR; }
    if (!queue_now(s,&now)) { return MEMTX_ERROR; }
    if (a==0x14) {
        if (viv_queue_enable(&s->queue,value)!=VQ_OK) { return MEMTX_ERROR; }
    } else if (a==0x34 || (a>=0x418 && a<=0x428)) {
        if (value) { return MEMTX_ERROR; } /* No extended/MMU address interpretation. */
    } else if (a>=0x400 && a<=0x410) {
        s->tables[(a-0x400)/4]=value; /* CPU config never overwritten by command shadow. */
    } else if (a==0x654) {
        if ((value&7) || s->queue.view.phase!=VQ_IDLE) { return MEMTX_ERROR; }
        s->address=value;
    } else if (a==0x658) {
        if ((value&~UINT64_C(0x1ffff)) || !(value&0x10000) || !queue_can_run(s) ||
            viv_queue_start(&s->queue,s->address,value&65535)!=VQ_OK) { return MEMTX_ERROR; }
        s->command=value;queue_witness(s,"start");
    } else {
        if (viv_control_validate_write(&s->control,a,size,value)!=VIV_CONTROL_OK) { return MEMTX_ERROR; }
        if (a==0 && (value&VIV_CONTROL_RESET) && !(s->control.control&VIV_CONTROL_RESET)) {
            timer_del(s->timer);viv_queue_reset(&s->queue);
        }
        if (!queue_pins(s,now) || viv_control_write(&s->control,a,size,value,now)!=VIV_CONTROL_OK) { return MEMTX_ERROR; }
    }
    queue_pins(s,now);queue_schedule(s,now);return s->failed?MEMTX_ERROR:MEMTX_OK;
}
static const MemoryRegionOps queue_ops={
    .read_with_attrs=queue_read,.write_with_attrs=queue_write,.endianness=DEVICE_LITTLE_ENDIAN,
    .valid={.min_access_size=4,.max_access_size=4,.unaligned=false,.accepts=queue_accepts},
    .impl={.min_access_size=4,.max_access_size=4}
};
bool cmu_vivante_queue_configure_ram(DeviceState *dev,uint32_t base,uint64_t length)
{
    assert(bql_locked());
    if (!dev || !object_dynamic_cast(OBJECT(dev),VIV_QUEUE_QOM_TYPE) || !length ||
        length>UINT64_C(0x100000000)-base) { return false; }
    CmuVivQueue *s=CMU_VIV_QUEUE(dev);
    if (dev->realized || s->locked || s->closing || s->configured) { return false; }
    s->ram_base=base;s->ram_length=length;s->configured=true;return true;
}
bool cmu_vivante_queue_set_inputs(DeviceState *dev,const VivControlInputs *pins)
{
    assert(bql_locked());
    if (!dev || !pins || !object_dynamic_cast(OBJECT(dev),VIV_QUEUE_QOM_TYPE) || !dev->realized) { return false; }
    CmuVivQueue *s=CMU_VIV_QUEUE(dev);uint64_t now;
    if (s->closing || s->failed || (pins->busy&~7u) || !queue_now(s,&now)) { return false; }
    if (s->pins.powered && !pins->powered) { timer_del(s->timer);viv_queue_reset(&s->queue); }
    s->pins=*pins;bool ok=queue_pins(s,now);queue_schedule(s,now);return ok;
}
bool cmu_vivante_queue_snapshot(DeviceState *dev,VivQueueSnapshot *v)
{
    assert(bql_locked());
    if (!dev || !object_dynamic_cast(OBJECT(dev),VIV_QUEUE_QOM_TYPE) || !dev->realized) { return false; }
    return viv_queue_snapshot(&CMU_VIV_QUEUE(dev)->queue,v)==VQ_OK;
}
static void queue_reset(DeviceState *dev)
{
    CmuVivQueue *s=CMU_VIV_QUEUE(dev);uint64_t now;
    if (s->closing || !s->timer || !queue_now(s,&now)) { return; }
    timer_del(s->timer);viv_queue_reset(&s->queue);viv_control_reset(&s->control,now);
    s->address=0;s->command=0;memset(s->tables,0,sizeof s->tables);memset(s->extensions,0,sizeof s->extensions);
    queue_pins(s,now);queue_schedule(s,now);
}
static void queue_realize(DeviceState *dev,Error **errp)
{
    CmuVivQueue *s=CMU_VIV_QUEUE(dev);uint64_t now;
    if (s->locked) { error_setg(errp,"Vivante queue realization is single-use");return; }
    s->locked=true;
    if (!s->configured || s->closing || s->timer || queue_cookie==UINT64_MAX || !queue_now(s,&now)) {
        error_setg(errp,"Vivante queue requires fresh configured RAM and valid clock");return;
    }
    VivQueueConfig c={.cookie=++queue_cookie,.span_count=1,.spans={{s->ram_base,s->ram_length}}};
    if (viv_queue_init(&s->queue,&c)!=VQ_OK ||
        !viv_control_init_target(&s->control,now,VIV_CONTROL_VIRTUAL_GC320_RESET_CONTROL)) {
        error_setg(errp,"Vivante queue initialization failed");return;
    }
    s->timer=timer_new_ns(QEMU_CLOCK_VIRTUAL,queue_timer,s);
    queue_schedule(s,now);
}
static void queue_unrealize(DeviceState *dev)
{
    CmuVivQueue *s=CMU_VIV_QUEUE(dev);
    s->closing=true;
    if (s->timer) { timer_del(s->timer); }
    viv_queue_close(&s->queue);viv_control_close(&s->control);qemu_set_irq(s->irq,0);
    /* All RAM reads are synchronous in this BQL callback; no borrow can outlive
     * it. A queued timer is canceled before freeing the callback owner. */
    assert(!s->queue.view.borrowed);
    if (s->timer) { timer_free(s->timer);s->timer=NULL; }
}
static void queue_init(Object *obj)
{
    CmuVivQueue *s=CMU_VIV_QUEUE(obj);
    memory_region_init_io(&s->mmio,obj,&queue_ops,s,VIV_QUEUE_QOM_TYPE,0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s),&s->mmio);sysbus_init_irq(SYS_BUS_DEVICE(s),&s->irq);
}
static int queue_post_load(void *opaque, int version_id)
{
    CmuVivQueue *s = opaque;
    uint64_t now;
    (void)version_id;
    if (queue_now(s, &now)) {
        queue_schedule(s, now);
    }
    return 0;
}
static const VMStateDescription queue_vmstate = {
    .name = VIV_QUEUE_QOM_TYPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = queue_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, CmuVivQueue),
        VMSTATE_BUFFER_UNSAFE(queue, CmuVivQueue, 1, sizeof(VivQueue)),
        VMSTATE_BUFFER_UNSAFE(control, CmuVivQueue, 1, sizeof(VivControl)),
        VMSTATE_BUFFER_UNSAFE(pins, CmuVivQueue, 1, sizeof(VivControlInputs)),
        VMSTATE_UINT32(address, CmuVivQueue),
        VMSTATE_UINT32(command, CmuVivQueue),
        VMSTATE_UINT32_ARRAY(tables, CmuVivQueue, 5),
        VMSTATE_UINT32_ARRAY(extensions, CmuVivQueue, 5),
        VMSTATE_UINT64(last_time, CmuVivQueue),
        VMSTATE_BOOL(failed, CmuVivQueue),
        VMSTATE_END_OF_LIST()
    },
};
static void queue_class_init(ObjectClass *klass,const void *data)
{
    DeviceClass *dc=DEVICE_CLASS(klass);(void)data;
    dc->realize=queue_realize;dc->unrealize=queue_unrealize;
    device_class_set_legacy_reset(dc,queue_reset);dc->vmsd=&queue_vmstate;
    dc->desc="Functional virtual GC320 queue/event v1 (no pixels)";
}
static const TypeInfo queue_type={.name=VIV_QUEUE_QOM_TYPE,.parent=TYPE_SYS_BUS_DEVICE,
    .instance_size=sizeof(CmuVivQueue),.instance_init=queue_init,.class_init=queue_class_init};
static void queue_register_types(void) { type_register_static(&queue_type); }
type_init(queue_register_types)
