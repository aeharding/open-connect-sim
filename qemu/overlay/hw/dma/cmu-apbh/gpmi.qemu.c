/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Thin shared QEMU adapter; read-only medium, no codec or writable backend. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/coroutine.h"
#include "qemu/iov.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "block/block.h"
#include "gpmi.qemu.h"
#include "apbh.qemu.h"

typedef struct CmuGpmi {
    SysBusDevice parent_obj;
    MemoryRegion gpmi_mmio,bch_mmio;
    qemu_irq gpmi_irq,bch_irq;
    QEMUBH *bh;
    Gpmi gpmi;
    Bch bch;
    Nand nand;
    DeviceState *apbh_dev;
    BlockBackend *blk;
    BlockAIOCB *aio;
    QEMUIOVector qiov;
    struct iovec iov;
    uint64_t io_token;
    int64_t io_offset;
    int io_result;
    bool io_pending,io_done,closing,drained;
} CmuGpmi;
#define CMU_GPMI(obj) OBJECT_CHECK(CmuGpmi,(obj),GPMI_QOM_TYPE)

static void schedule(void *opaque)
{
    CmuGpmi *s=opaque;
    if(!s->closing && !s->drained)qemu_bh_schedule(s->bh);
}
static bool owns_peer(CmuGpmi *s)
{
    Apbh *a=cmu_apbh_core(s->apbh_dev);
    return a->peer[0].fn==gpmi_apbh_peer && a->peer[0].opaque==&s->gpmi;
}
static void disconnect_peer(CmuGpmi *s)
{
    DeviceState *peer=s->apbh_dev;
    if(!peer)return;
    /* set_peer schedules APBH: never call it after APBH unrealize deleted its
     * BH, and never remove a replacement owner's callback. */
    if(qdev_is_realized(peer) && owns_peer(s)) {
        Apbh *a=cmu_apbh_core(peer);
        enum ApbhResult result;
        /* A loaded DATA/WAIT_END phase already validated its peer. Cancel
         * channel0 before clearing the callback: set_peer alone leaves that
         * phase active and schedules it. SET preserves every other channel.
         * No event-loop poll/yield may occur between reset and removal. */
        result=apbh_write(a,0x34u,UINT32_C(1)<<16);
        assert(result==APBH_OK);(void)result;
        apbh_set_peer(a,0,NULL);
    }
    s->apbh_dev=NULL;s->gpmi.dma=NULL;s->gpmi.waiting=0;
    gpmi_reset(&s->gpmi); /* Fence/abandon this controller, NAND still drains. */
    object_unref(OBJECT(peer));
}
static void check_peer(CmuGpmi *s)
{
    if(s->apbh_dev && (!qdev_is_realized(s->apbh_dev) || !owns_peer(s)))
        disconnect_peer(s);
}
static void diagnostic(void *opaque,enum GpmiCapability why)
{
    CmuGpmi *s=opaque;
    qemu_log_mask(LOG_UNIMP|LOG_GUEST_ERROR,
        "CMU_GPMI_CAPABILITY reason=%u token=%"PRIu64" ctrl0=%08x\n",
        (unsigned)why,s->gpmi.token,s->gpmi.reg[0]);
}
static void nand_diagnostic(void *opaque,enum NandCapability why)
{
    CmuGpmi *s=opaque;
    qemu_log_mask(LOG_UNIMP|LOG_GUEST_ERROR,
        "CMU_NAND_CAPABILITY reason=%u token=%"PRIu64"\n",
        (unsigned)why,s->nand.request.token);
}
static void io_complete(void *opaque,int result)
{
    CmuGpmi *s=opaque;
    /* Pinned blk_aio_preadv guarantees callback after submission returns.
     * No core callback/reentry: terminal result is consumed by the next BH. */
    s->aio=NULL;s->io_result=result;s->io_done=true;schedule(s);
}
static void submit_read(CmuGpmi *s)
{
    /* Only run/poll in the main-loop BH, outside a coroutine, may submit.
     * Same-context aio_co_enter reaches blk_wait_while_drained immediately,
     * before another BQL holder can begin a drain. Never enqueue behind one. */
    assert(!qemu_in_coroutine());
    if(s->closing || s->drained || blk_in_drain(s->blk))return;
    s->aio=blk_aio_preadv(s->blk,s->io_offset,&s->qiov,0,io_complete,s);
}
static enum NandIoResult begin(void *opaque,const NandRequest *q)
{
    CmuGpmi *s=opaque;
    if(q->kind!=NAND_READ)return NAND_IO_UNSUPPORTED;
    if(!s->blk || s->closing || s->io_pending ||
       q->offset>INT64_MAX || q->length>NAND_MAX_PAGE ||
       q->length>(uint64_t)INT64_MAX-q->offset)return NAND_IO_UNSUPPORTED;
    s->io_pending=true;s->io_done=false;s->io_token=q->token;
    s->io_offset=(int64_t)q->offset;
    s->iov=(struct iovec){.iov_base=q->read_data,.iov_len=(size_t)q->length};
    qemu_iovec_init_external(&s->qiov,&s->iov,1);
    submit_read(s);
    return NAND_IO_PENDING;
}
static enum NandIoResult poll(void *opaque,uint64_t token,uint32_t cancel)
{
    CmuGpmi *s=opaque;
    if(!s->io_pending || token!=s->io_token)return NAND_IO_UNSUPPORTED;
    if(!s->aio && !s->io_done) {
        if(cancel) { s->io_pending=false;return NAND_IO_CANCELED; }
        submit_read(s);
    }
    /* Already issued reads drain; their buffers remain borrowed. */
    if(!s->io_done)return NAND_IO_PENDING;
    s->io_pending=false;s->io_done=false;
    return s->io_result<0?NAND_IO_FAILED:NAND_IO_DONE;
}
static void run(void *opaque)
{
    CmuGpmi *s=opaque;
    check_peer(s);
    if(!s->closing && !s->drained)gpmi_run(&s->gpmi);
}
static void drained_begin(void *opaque)
{
    CmuGpmi *s=opaque;s->drained=true;qemu_bh_cancel(s->bh);
}
static bool drained_poll(void *opaque)
{
    /* An unissued NAND operation is stopped frontend work, not block I/O.
     * Waiting for it here would deadlock inside an outer drained section. */
    return ((CmuGpmi *)opaque)->aio!=NULL;
}
static void drained_end(void *opaque)
{
    CmuGpmi *s=opaque;s->drained=false;schedule(s);
}
static const BlockDevOps block_ops={
    .drained_begin=drained_begin,.drained_poll=drained_poll,.drained_end=drained_end
};
static MemTxResult gpmi_read_mmio(void *opaque,hwaddr off,uint64_t *value,
                                  unsigned size,MemTxAttrs attrs)
{
    uint32_t data=0;(void)attrs;
    if(size!=4 || gpmi_read(&((CmuGpmi *)opaque)->gpmi,(uint32_t)off,&data)!=GPMI_OK)
        return MEMTX_ERROR;
    *value=data;return MEMTX_OK;
}
static MemTxResult gpmi_write_mmio(void *opaque,hwaddr off,uint64_t value,
                                   unsigned size,MemTxAttrs attrs)
{
    CmuGpmi *s=opaque;(void)attrs;
    check_peer(s);
    if(size!=4 || gpmi_write(&s->gpmi,(uint32_t)off,(uint32_t)value)==GPMI_BAD_ACCESS)
        return MEMTX_ERROR;
    return MEMTX_OK; /* capability is diagnostic, not invented bus error */
}
static MemTxResult bch_read_mmio(void *opaque,hwaddr off,uint64_t *value,
                                 unsigned size,MemTxAttrs attrs)
{
    uint32_t data=0;(void)attrs;
    if(size!=4 || bch_read(&((CmuGpmi *)opaque)->bch,(uint32_t)off,&data)!=BCH_OK)
        return MEMTX_ERROR;
    *value=data;return MEMTX_OK;
}
static MemTxResult bch_write_mmio(void *opaque,hwaddr off,uint64_t value,
                                  unsigned size,MemTxAttrs attrs)
{
    CmuGpmi *s=opaque;enum BchResult result;(void)attrs;
    if(size!=4)return MEMTX_ERROR;
    result=bch_write(&s->bch,(uint32_t)off,(uint32_t)value);
    if(result==BCH_BAD_ACCESS)return MEMTX_ERROR;
    if(result==BCH_CAPABILITY)qemu_log_mask(LOG_UNIMP,
        "CMU_BCH_CAPABILITY reason=%u offset=%"HWADDR_PRIx"\n",s->bch.barrier,off);
    return MEMTX_OK;
}
static const MemoryRegionOps gpmi_ops={
    .read_with_attrs=gpmi_read_mmio,.write_with_attrs=gpmi_write_mmio,
    .endianness=DEVICE_LITTLE_ENDIAN,
    .valid={.min_access_size=4,.max_access_size=4},.impl={.min_access_size=4,.max_access_size=4}
};
static const MemoryRegionOps bch_ops={
    .read_with_attrs=bch_read_mmio,.write_with_attrs=bch_write_mmio,
    .endianness=DEVICE_LITTLE_ENDIAN,
    .valid={.min_access_size=4,.max_access_size=4},.impl={.min_access_size=4,.max_access_size=4}
};
bool cmu_gpmi_matches_apbh(DeviceState *dev,DeviceState *apbh)
{
    CmuGpmi *s;Apbh *a;
    const uint32_t events=APBH_EVENT(APBH_PIO)|APBH_EVENT(APBH_FROM_PEER)|
        APBH_EVENT(APBH_TO_PEER)|APBH_EVENT(APBH_READY)|APBH_EVENT(APBH_END);
    /* Exact known types only. Do not use check_peer or the GPMI core getter:
     * failed admission must not detach/reset somebody else's connection. */
    if(!dev || !apbh || strcmp(object_get_typename(OBJECT(dev)),GPMI_QOM_TYPE) ||
       strcmp(object_get_typename(OBJECT(apbh)),APBH_QOM_TYPE) ||
       !qdev_is_realized(dev) || !qdev_is_realized(apbh))return false;
    s=(CmuGpmi *)dev;
    if(s->closing || s->apbh_dev!=apbh)return false;
    a=cmu_apbh_core(apbh); /* Read-only accessor, after type/realization checks. */
    return s->gpmi.dma==a && a->peer[0].fn==gpmi_apbh_peer &&
        a->peer[0].opaque==&s->gpmi && a->peer[0].events==events;
}
bool cmu_gpmi_connect_apbh(DeviceState *dev,DeviceState *apbh,Error **errp)
{
    CmuGpmi *s=CMU_GPMI(dev);Apbh *a;
    check_peer(s);
    if(!qdev_is_realized(dev) || !qdev_is_realized(apbh) || s->apbh_dev ||
       s->closing || !gpmi_quiescent(&s->gpmi) ||
       !object_dynamic_cast(OBJECT(apbh),APBH_QOM_TYPE)) {
        error_setg(errp,"CMU GPMI requires one realized original APBH peer");return false;
    }
    a=cmu_apbh_core(apbh);
    if(a->peer[0].fn || a->peer[0].opaque || a->peer[0].events ||
       a->ch[0].active || a->ch[0].phore) {
        error_setg(errp,"CMU GPMI requires an unowned idle APBH channel0");return false;
    }
    s->apbh_dev=apbh;object_ref(OBJECT(apbh));gpmi_attach_apbh(&s->gpmi,a);
    return true;
}
bool cmu_gpmi_attach_readonly(DeviceState *dev,BlockBackend *blk,const char *role,
                              const NandConfig *config,Error **errp)
{
    CmuGpmi *s=CMU_GPMI(dev);Nand candidate;int64_t length;
    static const NandOps ops={begin,poll,nand_diagnostic};
    if(!qdev_is_realized(dev) || s->blk || s->closing || !blk ||
       !role || strcmp(role,"nand-raw") || !gpmi_quiescent(&s->gpmi) ||
       blk_get_aio_context(blk)!=qemu_get_aio_context() || (blk_get_flags(blk)&BDRV_O_RDWR)) {
        error_setg(errp,"CMU NAND v1 requires an explicit quiescent read-only nand-raw backend in the main AioContext");
        return false;
    }
    if(!nand_init(&candidate,config,&ops,s)) {
        error_setg(errp,"CMU NAND rejected geometry/ONFI profile");return false;
    }
    length=blk_getlength(blk);
    if(length<0 || (uint64_t)length!=candidate.bytes) {
        error_setg(errp,"CMU NAND raw length does not match exact data-plus-OOB geometry");return false;
    }
    if(blk_attach_dev(blk,dev)<0) {
        error_setg(errp,"CMU NAND backend already has a device owner");return false;
    }
    s->nand=candidate;s->gpmi.chip=&s->nand;s->blk=blk;
    blk_set_dev_ops(blk,&block_ops,s); /* Also reports an existing outer drain. */
    nand_write_protect(&s->nand,!(s->gpmi.reg[6]&8u));return true;
}
bool cmu_gpmi_is_quiescent(DeviceState *dev)
{ CmuGpmi *s=CMU_GPMI(dev);return !s->io_pending && !s->aio && gpmi_quiescent(&s->gpmi); }
bool cmu_gpmi_detach_readonly(DeviceState *dev,Error **errp)
{
    CmuGpmi *s=CMU_GPMI(dev);
    if(!cmu_gpmi_is_quiescent(dev)) {
        error_setg(errp,"CMU NAND still has controller/chip/backend work");return false;
    }
    s->gpmi.chip=NULL;
    if(s->blk) { blk_detach_dev(s->blk,dev);s->blk=NULL;s->drained=false; }
    schedule(s);
    return true;
}
Gpmi *cmu_gpmi_core(DeviceState *dev)
{ CmuGpmi *s=CMU_GPMI(dev);check_peer(s);return &s->gpmi; }
static void reset(DeviceState *dev)
{
    CmuGpmi *s=CMU_GPMI(dev);
    check_peer(s);
    if(s->blk)(void)nand_reset(&s->nand); /* system reset; MMIO reset is controller-only */
    gpmi_reset(&s->gpmi);bch_reset(&s->bch);
    qemu_set_irq(s->gpmi_irq,0);qemu_set_irq(s->bch_irq,0);
}
static void realize(DeviceState *dev,Error **errp)
{
    CmuGpmi *s=CMU_GPMI(dev);static const GpmiOps ops={schedule,diagnostic};(void)errp;
    s->closing=false;s->drained=false;
    sysbus_init_irq(SYS_BUS_DEVICE(dev),&s->gpmi_irq);sysbus_init_irq(SYS_BUS_DEVICE(dev),&s->bch_irq);
    s->bh=qemu_bh_new(run,s);bch_reset(&s->bch);gpmi_init(&s->gpmi,NULL,&s->bch,&ops,s);
    memory_region_init_io(&s->gpmi_mmio,OBJECT(dev),&gpmi_ops,s,GPMI_QOM_TYPE,0x2000);
    memory_region_init_io(&s->bch_mmio,OBJECT(dev),&bch_ops,s,"cmu-imx6-bch",0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev),&s->gpmi_mmio);sysbus_init_mmio(SYS_BUS_DEVICE(dev),&s->bch_mmio);
}
static void unrealize(DeviceState *dev)
{
    CmuGpmi *s=CMU_GPMI(dev);s->closing=true;qemu_bh_cancel(s->bh);
    disconnect_peer(s);
    if(s->blk) {
        (void)nand_reset(&s->nand);blk_drain(s->blk);
        /* No request can have queued behind an outer drain. Issued reads must
         * have called io_complete; locally unissued reads cancel in poll. */
        assert(!s->aio);
        if(s->nand.pending) {
            enum NandResult result=nand_poll(&s->nand);
            assert(result!=NAND_WAIT);
        }
        assert(!s->nand.pending && !s->io_pending);
        blk_detach_dev(s->blk,dev);s->blk=NULL;
    }
    qemu_bh_delete(s->bh);
}
static const VMStateDescription migration = {
    .name = GPMI_QOM_TYPE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(gpmi.reg, CmuGpmi, 20),
        VMSTATE_UINT32(gpmi.active, CmuGpmi),
        VMSTATE_UINT32(gpmi.remaining, CmuGpmi),
        VMSTATE_UINT32(gpmi.transferred, CmuGpmi),
        VMSTATE_UINT32(gpmi.mode, CmuGpmi),
        VMSTATE_UINT32(gpmi.address, CmuGpmi),
        VMSTATE_UINT32(gpmi.increment, CmuGpmi),
        VMSTATE_UINT32_ARRAY(gpmi.staged, CmuGpmi, 6),
        VMSTATE_UINT32_ARRAY(gpmi.snapshot, CmuGpmi, 15),
        VMSTATE_UINT32(gpmi.descriptor, CmuGpmi),
        VMSTATE_UINT32(gpmi.command, CmuGpmi),
        VMSTATE_END_OF_LIST()
    },
};
static void class_init(ObjectClass *klass,const void *data)
{
    DeviceClass *dc=DEVICE_CLASS(klass);(void)data;
    dc->realize=realize;dc->unrealize=unrealize;device_class_set_legacy_reset(dc,reset);
    dc->vmsd=&migration;dc->hotpluggable=false;
    dc->desc="Experimental i.MX6 GPMI/raw NAND; read-only medium, BCH capability shell";
}
static const TypeInfo info={.name=GPMI_QOM_TYPE,.parent=TYPE_SYS_BUS_DEVICE,
    .instance_size=sizeof(CmuGpmi),.class_init=class_init};
static void register_type(void) { type_register_static(&info); }
type_init(register_type)
