/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "migration/vmstate.h"
#include "functional_fb.qemu.h"

typedef struct CmuFunctionalFb {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq sync_irq,error_irq;
    QEMUTimer *timer;
    Ffb core;
    uint8_t *pixels;
    uint32_t ram_base;
    uint64_t ram_length,last_time,next_frame,arm_frame;
    FfbObserver observer;void *observer_opaque;
    FfbSnapshot snapshot;
    unsigned witnesses,capture_witnesses;
    bool configured,locked,closing,failed,borrowed,programmed_ram;
} CmuFunctionalFb;
#define CMU_FFB(o) OBJECT_CHECK(CmuFunctionalFb,(o),FFB_QOM_TYPE)
static void fb_witness(CmuFunctionalFb *s,const char *event)
{
    if (!strncmp(event,"capture-",8)) {
        if (s->capture_witnesses>=2) { return; } ++s->capture_witnesses;
    } else { if (s->witnesses>=48) { return; } ++s->witnesses; }
    const FfbView *v=&s->core.view;
    error_report("CMU_FUNCTIONAL_FB %s epoch=%" PRIu64 " accepted=%" PRIu64
        " complete=%" PRIu64 " slot=%u source=%08x row=%u nfack=%08x eof=%08x"
        " nf_ack=%" PRIu64 " eof_ack=%" PRIu64 " fault=%u capture=%u"
        " capture_epoch=%" PRIu64 " capture_frame=%" PRIu64 " capture_source=%08x"
        " capture_slot=%u capture_hash=%016" PRIx64 " capture_error=%u",
        event,v->epoch,v->accepted,v->completed,v->slot,v->source,v->row,
        v->nf_pending,v->eof_pending,v->nf_acks,v->eof_acks,v->fault,
        s->snapshot.capture,s->snapshot.capture_epoch,s->snapshot.capture_frame,
        s->snapshot.capture_source,s->snapshot.capture_slot,s->snapshot.capture_hash,
        s->snapshot.capture_error);
}
static void fb_irq(CmuFunctionalFb *s)
{
    qemu_set_irq(s->sync_irq,!s->closing && s->core.view.sync_irq);
    qemu_set_irq(s->error_irq,!s->closing && s->core.view.error_irq);
}
static bool fb_now(CmuFunctionalFb *s,uint64_t *now)
{
    int64_t n=qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (n<0 || (uint64_t)n<s->last_time) { s->failed=true;fb_witness(s,"invalid-clock");return false; }
    s->last_time=(uint64_t)n;*now=(uint64_t)n;return true;
}
static void fb_schedule(CmuFunctionalFb *s,uint64_t now)
{
    fb_irq(s);
    if (!s->timer) { return; }
    if (s->closing || s->failed || !ffb_enabled(&s->core)) { timer_del(s->timer);return; }
    uint64_t due;
    if (s->core.view.active) {
        if (now>=(uint64_t)INT64_MAX) { s->failed=true;timer_del(s->timer);return; }
        due=now+1;
    } else {
        /* Only initial arming establishes a boundary. An MMIO write at/after
         * that boundary must leave it due, never buy another frame period.
         * Keep the original anchor; dispatch overdue work immediately. */
        if (!s->next_frame) {
            if (now>(uint64_t)INT64_MAX-FFB_PERIOD_NS) { s->failed=true;timer_del(s->timer);return; }
            s->next_frame=now+FFB_PERIOD_NS;
        }
        due=s->next_frame<now?now:s->next_frame;
    }
    if (due>(uint64_t)INT64_MAX) { s->failed=true;timer_del(s->timer);return; }
    timer_mod_ns(s->timer,(int64_t)due);
}
static bool fb_ram_contiguous(CmuFunctionalFb *s,uint32_t base_addr,uint32_t total_len,uint8_t *out)
{
    hwaddr xlat=0,len=total_len;bool ok=false;
    if (base_addr<s->ram_base ||
        (uint64_t)base_addr+total_len>(uint64_t)s->ram_base+s->ram_length) { return false; }
    RCU_READ_LOCK_GUARD();
    MemoryRegionSection section=memory_region_find(address_space_memory.root,base_addr,total_len);
    MemoryRegion *mr=section.mr;
    if (!mr) { return false; }
    if (memory_region_is_ram(mr) && !memory_region_is_rom(mr) && !memory_region_is_romd(mr) &&
        !memory_region_is_ram_device(mr) && !memory_region_is_iommu(mr)) {
        MemoryRegion *translated=address_space_translate(&address_space_memory,base_addr,&xlat,&len,
                                                          false,MEMTXATTRS_UNSPECIFIED);
        if (translated==mr && len>=total_len && xlat<=memory_region_size(mr) &&
            memory_region_size(mr)-xlat>=total_len) {
            memcpy(out,(uint8_t *)memory_region_get_ram_ptr(mr)+xlat,total_len);ok=true;
        }
    }
    memory_region_unref(mr);return ok;
}
static bool fb_ram(CmuFunctionalFb *s,const FfbRow *r,uint8_t *out)
{
    hwaddr xlat=0,len=r->length;bool ok=false;
    if (r->length!=FFB_STRIDE || r->address<s->ram_base ||
        (uint64_t)r->address+r->length>(uint64_t)s->ram_base+s->ram_length) { return false; }
    RCU_READ_LOCK_GUARD();
    MemoryRegionSection section=memory_region_find(address_space_memory.root,r->address,r->length);
    MemoryRegion *mr=section.mr;
    if (!mr) { return false; }
    /* Reject callbacks/IOMMU/ROM before translation, with a retained section
     * reference through the synchronous read. No MMIO or slow-path fallback. */
    if (memory_region_is_ram(mr) && !memory_region_is_rom(mr) && !memory_region_is_romd(mr) &&
        !memory_region_is_ram_device(mr) && !memory_region_is_iommu(mr)) {
        MemoryRegion *translated=address_space_translate(&address_space_memory,r->address,&xlat,&len,
                                                          false,MEMTXATTRS_UNSPECIFIED);
        if (translated==mr && len>=r->length && xlat<=memory_region_size(mr) &&
            memory_region_size(mr)-xlat>=r->length) {
            memcpy(out,(uint8_t *)memory_region_get_ram_ptr(mr)+xlat,r->length);ok=true;
        }
    }
    memory_region_unref(mr);return ok;
}
static bool fb_write_exact(int fd,const void *p,size_t n)
{
    /* Short/error/EINTR is terminal for this one capture, never an unbounded
     * retry. The temporary file can remain as failed evidence. */
    ssize_t written=write(fd,p,n);return written>=0 && (size_t)written==n;
}
static void fb_capture(CmuFunctionalFb *s,const FfbView *v)
{
    if (s->snapshot.capture!=FFB_CAPTURE_ARMED || v->accepted<=s->arm_frame) { return; }
    s->snapshot.capture=FFB_CAPTURE_FAILED; /* One attempt, including failure. */
    s->snapshot.capture_epoch=v->epoch;s->snapshot.capture_frame=v->completed;
    s->snapshot.capture_source=v->source;s->snapshot.capture_slot=v->slot;
    uint64_t hash=UINT64_C(14695981039346656037);
    for (unsigned i=0;i<FFB_FRAME_BYTES;i++) { hash=(hash^s->pixels[i])*UINT64_C(1099511628211); }
    s->snapshot.capture_hash=hash;
    int dir=-1,fd=-1;bool ok=false;uint32_t stage=1;struct stat st;
    dir=open("/display",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (dir<0) { goto done; }
    stage=2;fd=openat(dir,".first-frame.ppm.tmp",O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) { goto done; }
    stage=3;if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_nlink!=1 || st.st_size!=0) { goto done; }
    static const char header[]="P6\n800 480\n255\n";
    stage=4;if (!fb_write_exact(fd,header,sizeof header-1)) { goto done; }
    uint8_t rgb[FFB_WIDTH*3];
    for (unsigned y=0;y<FFB_HEIGHT;y++) {
        const uint8_t *p=s->pixels+y*FFB_STRIDE;
        for (unsigned x=0;x<FFB_WIDTH;x++) { rgb[x*3]=p[x*4+2];rgb[x*3+1]=p[x*4+1];rgb[x*3+2]=p[x*4]; }
        stage=5;if (!fb_write_exact(fd,rgb,sizeof rgb)) { goto done; }
    }
    stage=6;if (fsync(fd)) { goto done; }
    stage=7;{ int owned=fd;fd=-1;if (close(owned)) { goto done; } }
    /* Atomic no-replace publication in the retained directory. Existing
     * output never overwritten. A failed later sync remains failed capture. */
    stage=8;if (linkat(dir,".first-frame.ppm.tmp",dir,"first-frame.ppm",0)) { goto done; }
    stage=9;if (unlinkat(dir,".first-frame.ppm.tmp",0)) { goto done; }
    stage=10;if (fsync(dir)) { goto done; }
    ok=true;
done:
    if (fd>=0) { int owned=fd;fd=-1;if (close(owned)) { ok=false;stage|=0x100; } }
    if (dir>=0) { int owned=dir;dir=-1;if (close(owned)) { ok=false;stage|=0x200; } }
    s->snapshot.capture_error=ok?0:stage;
    if (ok) { s->snapshot.capture=FFB_CAPTURE_PUBLISHED; }
    fb_witness(s,ok?"capture-published":"capture-failed");
}
static void fb_tick(void *opaque)
{
    CmuFunctionalFb *s=opaque;uint64_t now;
    assert(bql_locked());
    if (s->closing || s->failed || !s->timer || !fb_now(s,&now)) { if(s->timer){timer_del(s->timer);}return; }
    if (!s->core.view.active) {
        if (now>(uint64_t)INT64_MAX-FFB_PERIOD_NS) { s->failed=true;timer_del(s->timer);return; }
        s->next_frame=now+FFB_PERIOD_NS;
        if (ffb_begin(&s->core)) { fb_irq(s);if(s->core.view.accepted<=4){fb_witness(s,"accepted");} }
    }
    uint64_t epoch=s->core.view.epoch,completed=s->core.view.completed;
    /* Fast path: read the entire contiguous 800x480 framebuffer in one RCU/MR lookup instead of 30x1ns BQL wakes. */
    FfbRow first;
    if (ffb_request(&s->core,&first)) {
        if (first.row==0 && first.length==FFB_STRIDE &&
            fb_ram_contiguous(s,first.address,FFB_FRAME_BYTES,s->pixels)) {
            if (!s->closing && s->core.view.epoch==epoch && ffb_complete_row(&s->core,&first,true)) {
                for (unsigned n=1;n<FFB_HEIGHT;n++) {
                    FfbRow r;if (!ffb_request(&s->core,&r)) { break; }
                    if (s->closing || s->core.view.epoch!=epoch || !ffb_complete_row(&s->core,&r,true)) { break; }
                }
            }
        } else {
            bool ok=fb_ram(s,&first,s->pixels+first.row*FFB_STRIDE);
            if (!s->closing && s->core.view.epoch==epoch && ffb_complete_row(&s->core,&first,ok)) {
                for (unsigned n=1;n<FFB_HEIGHT;n++) {
                    FfbRow r;if (!ffb_request(&s->core,&r)) { break; }
                    bool rok=fb_ram(s,&r,s->pixels+r.row*FFB_STRIDE);
                    if (s->closing || s->core.view.epoch!=epoch || !ffb_complete_row(&s->core,&r,rok)) { break; }
                }
            }
        }
    }
    fb_irq(s);
    if (!s->closing && s->core.view.epoch==epoch && s->core.view.completed!=completed) {
        FfbView v=s->core.view;
        if (v.completed<=4) { fb_witness(s,"complete"); }
        fb_capture(s,&v);
        if (s->observer) {
            object_ref(OBJECT(s));s->borrowed=true;
            s->observer(s->observer_opaque,&v,s->pixels,FFB_FRAME_BYTES);
            s->borrowed=false;
            if (s->closing) { g_free(s->pixels);s->pixels=NULL; }
            if (!fb_now(s,&now)) { s->failed=true; }
            fb_schedule(s,now);object_unref(OBJECT(s));return;
        }
    }
    if (s->core.view.fault) { fb_witness(s,"fault"); }
    fb_schedule(s,now);
}
static bool fb_accepts(void *opaque,hwaddr a,unsigned size,bool write,MemTxAttrs attrs)
{ (void)opaque;(void)write;(void)attrs;return a<FFB_MMIO_SIZE && ffb_accepts((uint32_t)a,size); }
static MemTxResult fb_read(void *opaque,hwaddr a,uint64_t *v,unsigned size,MemTxAttrs attrs)
{
    CmuFunctionalFb *s=opaque;uint32_t value=0;assert(bql_locked());*v=0;
    if (!fb_accepts(s,a,size,false,attrs)) { return MEMTX_DECODE_ERROR; }
    if (s->closing || s->failed || !ffb_read(&s->core,(uint32_t)a,&value)) { return MEMTX_ERROR; }
    *v=value;return MEMTX_OK;
}
static MemTxResult fb_write(void *opaque,hwaddr a,uint64_t v,unsigned size,MemTxAttrs attrs)
{
    CmuFunctionalFb *s=opaque;uint64_t now;assert(bql_locked());
    if (!fb_accepts(s,a,size,true,attrs)) { return MEMTX_DECODE_ERROR; }
    if (s->closing || s->failed || v>UINT32_MAX || !fb_now(s,&now)) { return MEMTX_ERROR; }
    uint64_t acks=s->core.view.eof_acks+s->core.view.nf_acks;
    bool ok=ffb_write(&s->core,(uint32_t)a,(uint32_t)v);
    if (acks!=s->core.view.eof_acks+s->core.view.nf_acks) { fb_witness(s,"irq-w1c"); }
    if (!ok) { fb_witness(s,"refused-write"); }
    fb_schedule(s,now);return ok?MEMTX_OK:MEMTX_ERROR;
}
static const MemoryRegionOps fb_ops={.read_with_attrs=fb_read,.write_with_attrs=fb_write,
    .endianness=DEVICE_LITTLE_ENDIAN,
    .valid={.min_access_size=4,.max_access_size=4,.unaligned=false,.accepts=fb_accepts},
    .impl={.min_access_size=4,.max_access_size=4}};
bool cmu_functional_fb_configure_ram(DeviceState *d,uint32_t base,uint64_t length)
{
    assert(bql_locked());
    if (!d || !object_dynamic_cast(OBJECT(d),FFB_QOM_TYPE)) { return false; }
    CmuFunctionalFb *s=CMU_FFB(d);
    if (d->realized || s->locked || s->configured) { return false; }
    if (s->programmed_ram) {
        if (length<FFB_FRAME_BYTES || length>UINT64_C(0x100000000)-base) { return false; }
    } else {
        if (base>FFB_BASE || length>UINT64_C(0x100000000)-base ||
            (uint64_t)base+length<(uint64_t)FFB_BASE+FFB_ALLOCATION) { return false; }
    }
    s->ram_base=base;s->ram_length=length;s->configured=true;return true;
}
bool cmu_functional_fb_set_observer(DeviceState *d,FfbObserver fn,void *opaque)
{
    assert(bql_locked());
    if (!d || !object_dynamic_cast(OBJECT(d),FFB_QOM_TYPE)) { return false; }
    CmuFunctionalFb *s=CMU_FFB(d);
    if (d->realized || s->locked || s->observer || !fn) { return false; }
    s->observer=fn;s->observer_opaque=opaque;return true;
}
bool cmu_functional_fb_snapshot(DeviceState *d,FfbSnapshot *out)
{
    assert(bql_locked());
    if (!d || !out || !object_dynamic_cast(OBJECT(d),FFB_QOM_TYPE) || !d->realized) { return false; }
    CmuFunctionalFb *s=CMU_FFB(d);*out=s->snapshot;out->frame=s->core.view;out->adapter_failed=s->failed;return true;
}
static bool fb_capture_get(Object *o,Error **errp)
{ (void)errp;return CMU_FFB(o)->snapshot.capture!=FFB_CAPTURE_DISABLED; }
static bool fb_programmed_ram_get(Object *o,Error **errp)
{ (void)errp;return CMU_FFB(o)->programmed_ram; }
static void fb_programmed_ram_set(Object *o,bool value,Error **errp)
{
    CmuFunctionalFb *s=CMU_FFB(o);assert(bql_locked());
    if (DEVICE(o)->realized || s->configured || s->locked || s->closing) {
        error_setg(errp,"programmed-ram-v2 must be selected before RAM configuration/realize");return;
    }
    s->programmed_ram=value;
}
static void fb_capture_set(Object *o,bool value,Error **errp)
{
    CmuFunctionalFb *s=CMU_FFB(o);assert(bql_locked());
    if (!value && s->snapshot.capture==FFB_CAPTURE_DISABLED) { return; }
    if (!value || s->closing || s->failed || s->snapshot.capture!=FFB_CAPTURE_DISABLED) {
        error_setg(errp,"Framebuffer capture is one-shot; no rearm or reset");return;
    }
    s->arm_frame=s->core.view.accepted;s->snapshot.capture=FFB_CAPTURE_ARMED;
    fb_witness(s,"capture-armed");
}
static void fb_reset(DeviceState *d)
{
    CmuFunctionalFb *s=CMU_FFB(d);assert(bql_locked());
    if (s->closing) { return; }
    if (s->timer) { timer_del(s->timer); }
    /* Capture attempt stays consumed across resets; an armed request remains
     * armed for a new frame in the reset epoch, never a stale partial frame. */
    ffb_reset(&s->core);s->arm_frame=0;s->next_frame=0;fb_irq(s);
}
static void fb_realize(DeviceState *d,Error **errp)
{
    CmuFunctionalFb *s=CMU_FFB(d);uint64_t now;
    if (s->locked) { error_setg(errp,"Framebuffer realization is single-use");return; }
    s->locked=true;
    if (!s->configured || s->closing || !fb_now(s,&now)) { error_setg(errp,"Framebuffer requires declared RAM and clock");return; }
    if (s->programmed_ram && !ffb_configure_ram_frames(&s->core,s->ram_base,s->ram_length)) {
        error_setg(errp,"Framebuffer programmed RAM admission unavailable");return;
    }
    s->pixels=g_try_malloc0(FFB_FRAME_BYTES);
    if (!s->pixels) { error_setg(errp,"Framebuffer storage unavailable");return; }
    s->timer=timer_new_ns(QEMU_CLOCK_VIRTUAL,fb_tick,s);
}
static void fb_unrealize(DeviceState *d)
{
    CmuFunctionalFb *s=CMU_FFB(d);assert(bql_locked());s->closing=true;
    if (s->timer) { timer_del(s->timer);timer_free(s->timer);s->timer=NULL; }
    ffb_close(&s->core);fb_irq(s);
    if (!s->borrowed) { g_free(s->pixels);s->pixels=NULL; }
    s->observer=NULL;s->observer_opaque=NULL;
}
static void fb_init(Object *o)
{
    CmuFunctionalFb *s=CMU_FFB(o);ffb_init(&s->core);
    memory_region_init_io(&s->mmio,o,&fb_ops,s,FFB_QOM_TYPE,FFB_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s),&s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s),&s->sync_irq);sysbus_init_irq(SYS_BUS_DEVICE(s),&s->error_irq);
    object_property_add_bool(o,"capture-first-frame",fb_capture_get,fb_capture_set);
    object_property_add_bool(o,"programmed-ram-v2",fb_programmed_ram_get,fb_programmed_ram_set);
}
static int fb_post_load(void *opaque, int version_id)
{
    CmuFunctionalFb *s = opaque;
    uint64_t now;
    (void)version_id;
    if (fb_now(s, &now)) {
        fb_schedule(s, now);
    }
    return 0;
}
static const VMStateDescription fb_vmstate = {
    .name = FFB_QOM_TYPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = fb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, CmuFunctionalFb),
        VMSTATE_BUFFER_UNSAFE(core, CmuFunctionalFb, 1, sizeof(Ffb)),
        VMSTATE_UINT64(last_time, CmuFunctionalFb),
        VMSTATE_UINT64(next_frame, CmuFunctionalFb),
        VMSTATE_UINT64(arm_frame, CmuFunctionalFb),
        VMSTATE_BOOL(failed, CmuFunctionalFb),
        VMSTATE_END_OF_LIST()
    },
};
static void fb_class_init(ObjectClass *klass,const void *data)
{
    DeviceClass *dc=DEVICE_CLASS(klass);(void)data;dc->realize=fb_realize;dc->unrealize=fb_unrealize;
    device_class_set_legacy_reset(dc,fb_reset);dc->vmsd=&fb_vmstate;
    dc->desc="Functional BG23 framebuffer/virtual flip v1 (no panel timing fidelity)";
}
static const TypeInfo fb_type={.name=FFB_QOM_TYPE,.parent=TYPE_SYS_BUS_DEVICE,
    .instance_size=sizeof(CmuFunctionalFb),.instance_init=fb_init,.class_init=fb_class_init};
static void fb_register_types(void) { type_register_static(&fb_type); }
type_init(fb_register_types)
