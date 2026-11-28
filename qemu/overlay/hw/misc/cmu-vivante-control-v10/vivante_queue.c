/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "vivante_queue.h"
#include <string.h>
#define MAGIC UINT32_C(0x56515131)
#define END32 UINT64_C(0x100000000)
_Static_assert(sizeof(VivQueue) <= 1024, "bounded queue storage");
static bool valid(const VivQueue *q) { return q && q->magic == MAGIC; }
static bool apart(const void *a, size_t an, const void *b, size_t bn)
{
    uintptr_t x=(uintptr_t)a, y=(uintptr_t)b;
    return a && b && an<=UINTPTR_MAX-x && bn<=UINTPTR_MAX-y &&
           (x+an<=y || y+bn<=x);
}
static bool output(const VivQueue *q,const void *p,size_t n)
{ return valid(q) && apart(q,sizeof *q,p,n); }
static uint32_t word(const uint8_t *p)
{ return p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static void sat(uint64_t *n) { if (*n!=UINT64_MAX) { ++*n; } }
static bool equal(VivQueueToken a,VivQueueToken b)
{ return a.cookie==b.cookie && a.epoch==b.epoch && a.job==b.job && a.serial==b.serial; }
static bool covered(const VivQueueConfig *c,uint64_t p,uint64_t n)
{
    if (!n || p>=END32 || n>END32-p) { return false; }
    uint64_t end=p+n;
    for (uint32_t i=0;i<c->span_count;i++) {
        uint64_t lo=c->spans[i].base, hi=lo+c->spans[i].length;
        if (hi<=p) { continue; }
        if (lo>p) { return false; }
        p=hi<end?hi:end;
        if (p==end) { return true; }
    }
    return false;
}
static void irq(VivQueue *q) { q->view.irq=(q->view.pending&q->view.enable)!=0; }
static VivQueueResult fault(VivQueue *q,VivQueueResult why)
{
    q->view.phase=VQ_FAULT; q->view.fault=why; q->view.fault_pc=q->view.pc;
    q->view.fault_hdr=word(q->returned); q->view.fault_arg=word(q->returned+4);
    q->view.staged=0; q->tail=false; return why;
}
VivQueueResult viv_queue_init(VivQueue *q,const VivQueueConfig *c)
{
    if (!q || !c || !apart(q,sizeof *q,c,sizeof *c) || !c->cookie ||
        !c->span_count || c->span_count>8) { return VQ_ARGUMENT; }
    const uint8_t *raw=(const uint8_t *)q;
    bool zero=true;
    for (size_t i=0;i<sizeof *q;i++) { if (raw[i]) { zero=false;break; } }
    if (!zero && (!valid(q) || q->view.phase!=VQ_CLOSED || c->cookie==q->config.cookie)) { return VQ_BUSY; }
    uint64_t end=0;
    for (unsigned i=0;i<8;i++) {
        const VivQueueSpan *s=&c->spans[i];
        if (i>=c->span_count) { if (s->base || s->length) { return VQ_ARGUMENT; } }
        else {
            if (!s->length || s->length>END32-s->base || (i && s->base<end)) { return VQ_RANGE; }
            end=(uint64_t)s->base+s->length;
        }
    }
    memset(q,0,sizeof *q); q->magic=MAGIC; q->config=*c;
    q->view.cookie=c->cookie; q->view.epoch=1; q->view.phase=VQ_IDLE; return VQ_OK;
}
VivQueueResult viv_queue_start(VivQueue *q,uint32_t address,uint32_t count)
{
    if (!valid(q)) { return VQ_ARGUMENT; }
    if (q->view.phase!=VQ_IDLE) { return VQ_BUSY; }
    if (q->exhausted || q->view.job==UINT64_MAX) { return VQ_EXHAUSTED; }
    if ((address&7) || !count || count>65535 || !covered(&q->config,address,(uint64_t)count*8)) { return VQ_RANGE; }
    ++q->view.job; q->view.pc=address; q->view.window_end=(uint64_t)address+count*8;
    q->view.active_packets=0; q->view.active_read_bytes=0;
    q->have=0; q->read_kind=0; q->tail=false; q->polling=false; q->view.phase=VQ_FETCH;
    return VQ_OK;
}
static VivQueueResult queue_read(VivQueue *q)
{
    uint64_t at=q->view.pc+(q->read_kind==1?8:q->read_kind==2?0:q->have);
    if (q->serial==UINT64_MAX) { return fault(q,VQ_EXHAUSTED); }
    if (at+8>q->view.window_end || !covered(&q->config,at,8) || (at&7)) { return fault(q,VQ_RANGE); }
    if (!q->polling && q->view.active_read_bytes>VIV_QUEUE_MAX_READ_BYTES-8) { return fault(q,VQ_EXHAUSTED); }
    q->request=(VivQueueRequest){ .token={q->config.cookie,q->view.epoch,q->view.job,++q->serial},
                                 .address=(uint32_t)at,.length=8 };
    q->view.phase=VQ_QUEUED; return VQ_OK;
}
VivQueueResult viv_queue_request(const VivQueue *q,VivQueueRequest *r)
{
    if (!output(q,r,sizeof *r)) { return VQ_ARGUMENT; }
    if (q->view.phase!=VQ_QUEUED) { return VQ_EMPTY; }
    *r=q->request; return VQ_OK;
}
VivQueueResult viv_queue_claim(VivQueue *q,VivQueueToken t)
{
    if (!valid(q)) { return VQ_ARGUMENT; }
    if (!equal(t,q->request.token)) { return VQ_STALE; }
    if (q->view.phase!=VQ_QUEUED) { return VQ_BUSY; }
    q->view.phase=VQ_ISSUED; q->view.borrowed=true; return VQ_OK;
}
static void drained(VivQueue *q,bool closing)
{
    q->view.phase=closing?VQ_CLOSED:VQ_IDLE; q->have=0; q->read_kind=0;
    q->polling=false; q->tail=false;
}
VivQueueResult viv_queue_complete(VivQueue *q,VivQueueToken t,VivQueueReadResult result,
                                  const uint8_t *bytes,size_t n)
{
    if (!valid(q)) { return VQ_ARGUMENT; }
    if (!equal(t,q->request.token)) { return VQ_STALE; }
    if (!q->view.borrowed) { return VQ_BUSY; }
    if (result>VQ_READ_CANCELLED || result< VQ_READ_OK ||
        (result==VQ_READ_OK ? n!=8 || !apart(q,sizeof *q,bytes,n) : bytes!=NULL || n!=0)) { return VQ_ARGUMENT; }
    q->view.borrowed=false; sat(&q->view.settled_reads);
    if (q->view.phase==VQ_RESET_DRAIN || q->view.phase==VQ_CLOSE_DRAIN) {
        drained(q,q->view.phase==VQ_CLOSE_DRAIN); return VQ_DROPPED;
    }
    if (result!=VQ_READ_OK) { return fault(q,VQ_IO); }
    memcpy(q->returned,bytes,8);
    if (!q->polling) { q->view.active_read_bytes+=8; }
    q->view.phase=VQ_HAVE; return VQ_OK;
}
static bool retire(VivQueue *q,unsigned n)
{
    if (q->view.active_packets>VIV_QUEUE_MAX_PACKETS-n || q->view.retired>UINT64_MAX-n) {
        fault(q,VQ_EXHAUSTED);return false;
    }
    q->view.active_packets+=n; q->view.retired+=n; return true;
}
static VivQueueResult consume(VivQueue *q)
{
    VivPacket p={0}; size_t required=0;
    if (q->read_kind==1) {
        VivResult rc=vivante_packet_decode(VIV_PROFILE_BASE32_EXACT_V1,q->returned,8,&p,&required);
        q->view.decoder_result=rc;
        if (rc!=VIV_OK || p.opcode!=8 || p.link_address!=q->view.pc || p.prefetch!=2) { return fault(q,VQ_UNSUPPORTED); }
        q->read_kind=2; q->view.phase=VQ_FETCH;return VQ_OK;
    }
    if (q->read_kind==2) {
        if (memcmp(q->wait_header,q->returned,4)!=0) {
            /* Publication changed during observation. Decode the fresh header,
             * never replay the old WAIT or grant the staged event early. */
            q->read_kind=0; q->have=0; q->polling=false;
        } else {
            if (q->view.staged && !q->tail) { return fault(q,VQ_UNSUPPORTED); }
            if (!q->polling && !retire(q,2)) { return VQ_EXHAUSTED; }
            if (!q->polling) { sat(&q->view.boundaries); }
            q->view.pending|=q->view.staged; q->view.staged=0;irq(q);
            q->view.phase=VQ_PARKED; q->have=0;q->read_kind=0;q->tail=false;
            q->view.active_packets=0;q->view.active_read_bytes=0;
            return VQ_OK;
        }
    }
    memcpy(q->packet+q->have,q->returned,8); q->have+=8;
    VivResult rc=vivante_packet_decode(VIV_PROFILE_BASE32_EXACT_V1,q->packet,q->have,&p,&required);
    q->view.decoder_result=rc;
    if (rc==VIV_NEED_MORE) {
        if (required>sizeof q->packet || required<q->have || q->view.pc+required>q->view.window_end) { return fault(q,VQ_UNSUPPORTED); }
        q->view.phase=VQ_FETCH; return VQ_OK;
    }
    if (rc!=VIV_OK) { return fault(q,VQ_UNSUPPORTED); }
    if (p.opcode==7) {
        if (p.delay==200) {
            memcpy(q->wait_header,q->packet,8);q->read_kind=1;q->view.phase=VQ_FETCH;return VQ_OK;
        }
        /* Short inline WAIT (e.g. delay=4 in gckHARDWARE_FlushMMU). */
        if (q->polling) { q->polling=false; q->view.active_read_bytes=q->have; }
        if (!retire(q,1)) { return VQ_EXHAUSTED; }
        q->view.pc+=p.consumed_bytes;
        q->have=0;q->view.phase=VQ_FETCH;return VQ_OK;
    }
    /* Only an unchanged stable WAIT cycle is exempt from active-work limits. */
    if (q->polling) { q->polling=false; q->view.active_read_bytes=q->have; }
    if (p.opcode==8) {
        if (!p.prefetch || !covered(&q->config,p.link_address,(uint64_t)p.prefetch*8)) { return fault(q,VQ_RANGE); }
        if (!retire(q,1)) { return VQ_EXHAUSTED; }
        q->view.pc=p.link_address;q->view.window_end=(uint64_t)p.link_address+p.prefetch*8;
    } else if (p.opcode==3 || p.opcode==9) {
        /* NOP (opcode 3) or STALL (opcode 9) synchronization packet. */
        if (!retire(q,1)) { return VQ_EXHAUSTED; }
        q->view.pc+=p.consumed_bytes;
    } else if (p.opcode==1 && !p.fixp && p.state_offset==0x3804 && p.payload_words==1) {
        uint32_t data=word(q->packet+4);
        uint32_t from=data&~31u;
        if (from!=0x40 && from!=0x20) { return fault(q,VQ_UNSUPPORTED); }
        if (!retire(q,1)) { return VQ_EXHAUSTED; }
        q->view.staged|=UINT32_C(1)<<(data&31);
        q->tail=(from==0x20);
        q->view.pc+=p.consumed_bytes;
    } else if (p.opcode==1 && !p.fixp && p.payload_words==1 &&
               (p.state_offset==0x3800 || p.state_offset==0x3808 ||
                p.state_offset==0x380c || p.state_offset==0x3810 ||
                p.state_offset==0x3814 || p.state_offset==0x383c ||
                p.state_offset==0x0400)) {
        /* PipeSelect (0x3800), Semaphore (0x3808), FlushCache (0x380c/0x3810), FlushMMU (0x383c/0x0400). */
        if (!retire(q,1)) { return VQ_EXHAUSTED; }
        q->view.pc+=p.consumed_bytes;
    } else if (p.opcode==1 && !p.fixp && p.state_offset==0x400 && p.payload_words==5) {
        for (unsigned i=0;i<5;i++) { if (word(q->packet+4+i*4)) { return fault(q,VQ_UNSUPPORTED); } }
        if (q->view.barrier_epoch==UINT64_MAX) { return fault(q,VQ_EXHAUSTED); }
        if (!retire(q,1)) { return VQ_EXHAUSTED; }
        memset(q->view.command_state,0,sizeof q->view.command_state);
        ++q->view.barrier_epoch;q->tail=true;q->view.pc+=p.consumed_bytes;
    } else { return fault(q,VQ_UNSUPPORTED); }
    q->have=0;q->view.phase=VQ_FETCH;return VQ_OK;
}
VivQueueResult viv_queue_run(VivQueue *q,unsigned budget)
{
    if (!valid(q) || budget<1 || budget>64) { return VQ_ARGUMENT; }
    while (budget--) {
        VivQueueResult rc;
        if (q->view.phase==VQ_FETCH) { rc=queue_read(q); }
        else if (q->view.phase==VQ_HAVE) { rc=consume(q); }
        else { return VQ_OK; }
        if (rc!=VQ_OK) { return rc; }
    }
    return VQ_OK;
}
VivQueueResult viv_queue_wake(VivQueue *q)
{
    if (!valid(q)) { return VQ_ARGUMENT; }
    if (q->view.phase!=VQ_PARKED) { return VQ_BUSY; }
    sat(&q->view.idle_polls);q->polling=true;q->have=0;q->read_kind=0;q->view.phase=VQ_FETCH;return VQ_OK;
}
static VivQueueResult cancel(VivQueue *q,bool closing)
{
    if (!valid(q)) { return VQ_ARGUMENT; }
    if (q->view.phase==VQ_CLOSED) { return closing?VQ_OK:VQ_BUSY; }
    if (q->view.phase==VQ_CLOSE_DRAIN) { return closing?VQ_OK:VQ_BUSY; }
    if (q->view.phase==VQ_RESET_DRAIN) {
        if (closing) { q->view.phase=VQ_CLOSE_DRAIN;return VQ_OK; }
        return VQ_BUSY;
    }
    if (q->view.epoch!=UINT64_MAX) { ++q->view.epoch; } else { q->exhausted=true; }
    q->view.pending=0;q->view.enable=0;q->view.staged=0;irq(q);
    q->view.fault=0;q->view.fault_pc=0;q->tail=false;
    memset(q->view.command_state,0,sizeof q->view.command_state);
    if (q->view.borrowed) { q->view.phase=closing?VQ_CLOSE_DRAIN:VQ_RESET_DRAIN; }
    else { drained(q,closing); }
    return VQ_OK;
}
VivQueueResult viv_queue_reset(VivQueue *q) { return cancel(q,false); }
VivQueueResult viv_queue_close(VivQueue *q) { return cancel(q,true); }
VivQueueResult viv_queue_snapshot(const VivQueue *q,VivQueueSnapshot *s)
{ if (!output(q,s,sizeof *s)) { return VQ_ARGUMENT; } *s=q->view;return VQ_OK; }
VivQueueResult viv_queue_enable(VivQueue *q,uint32_t mask)
{
    if (!valid(q)) { return VQ_ARGUMENT; }
    if (q->view.phase==VQ_CLOSED || q->view.phase==VQ_CLOSE_DRAIN || q->view.phase==VQ_RESET_DRAIN) { return VQ_BUSY; }
    q->view.enable=mask;irq(q);return VQ_OK;
}
VivQueueResult viv_queue_ack(VivQueue *q,uint32_t *value)
{
    if (!output(q,value,sizeof *value)) { return VQ_ARGUMENT; }
    if (q->view.phase==VQ_CLOSED || q->view.phase==VQ_CLOSE_DRAIN || q->view.phase==VQ_RESET_DRAIN) { return VQ_BUSY; }
    *value=q->view.pending;q->view.last_ack=*value;
    if (*value) { sat(&q->view.irq_acks); }
    q->view.pending=0;irq(q);return VQ_OK;
}
