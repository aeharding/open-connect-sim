/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original i.MX6 APBH functional controller; see apbh.md for source/limits. */
#include "apbh.h"
#include <string.h>

#define RESET UINT32_C(0x80000000)
#define GATE UINT32_C(0x40000000)
#define CHAIN UINT32_C(4)
#define IRQ UINT32_C(8)
#define LOCK UINT32_C(16)
#define READY UINT32_C(32)
#define DEC UINT32_C(64)
#define END UINT32_C(128)
#define HALT UINT32_C(256)
enum { FETCH, WAIT_READY, PIO, DATA, WAIT_END, RETIRE };

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static void put32(uint8_t *p, uint32_t n)
{
    p[0]=(uint8_t)n; p[1]=(uint8_t)(n>>8); p[2]=(uint8_t)(n>>16); p[3]=(uint8_t)(n>>24);
}
static void irq_update(Apbh *s)
{
    uint32_t level=((((s->ctrl1 & (s->ctrl1>>16)) | s->ctrl2) & 15u)!=0u);
    if (level!=s->irq_level) {
        s->irq_level=level;
        if (s->ops.irq) s->ops.irq(s->opaque,level);
    }
}
static void schedule(Apbh *s)
{
    if (!s->queued) {
        s->queued=1;
        if (s->ops.defer) s->ops.defer(s->opaque);
    }
}
static enum ApbhResult capability(Apbh *s, uint32_t n, enum ApbhCapability why)
{
    if (s->ch[n].barrier!=(uint32_t)why) {
        s->ch[n].barrier=(uint32_t)why;
        if (s->ops.diagnostic) s->ops.diagnostic(s->opaque,n,why);
    }
    return APBH_CAPABILITY;
}
static int32_t range(Apbh *s, uint32_t a, uint32_t size, uint32_t write)
{
    return (uint64_t)a+size<=UINT64_C(0x100000000) && s->ops.range &&
           s->ops.range(s->opaque,a,size,write)==1;
}
static void bus_error(Apbh *s, uint32_t n)
{
    s->ctrl2|=(UINT32_C(1)<<n)|(UINT32_C(1)<<(n+16));
    s->ch[n].active=0;
    s->ch[n].waiting=0;
    if (s->lock_owner==(int32_t)n) s->lock_owner=-1;
    irq_update(s);
}
static int32_t runnable(Apbh *s, uint32_t n)
{
    return !(s->ctrl0&(RESET|GATE|(UINT32_C(1)<<n))) &&
           !(s->channel_ctrl&(UINT32_C(1)<<n)) &&
           s->ch[n].active && !s->ch[n].waiting && !s->ch[n].barrier &&
           (s->lock_owner<0 || s->lock_owner==(int32_t)n);
}
void apbh_reset(Apbh *s)
{
    uint32_t n;
    ++s->generation;
    s->ctrl0=UINT32_C(0xe0000000); s->ctrl1=0; s->ctrl2=0;
    s->channel_ctrl=0; s->burst=UINT32_C(0x00555555); s->debug=0;
    s->queued=0; s->cursor=0; s->lock_owner=-1;
    memset(s->ch,0,sizeof(s->ch));
    for (n=0;n<APBH_CHANNELS;n++) s->ch[n].generation=s->generation;
    irq_update(s);
}
void apbh_init(Apbh *s, const ApbhOps *ops, void *opaque)
{
    memset(s,0,sizeof(*s)); s->ops=*ops; s->opaque=opaque; apbh_reset(s);
}
void apbh_set_peer(Apbh *s, uint32_t n, const ApbhPeer *peer)
{
    if (n>=APBH_CONNECTED) return;
    if (peer) s->peer[n]=*peer; else memset(&s->peer[n],0,sizeof(s->peer[n]));
    s->ch[n].generation=++s->generation;
    if (s->ch[n].barrier==APBH_CAP_PEER) s->ch[n].barrier=0;
    s->ch[n].waiting=0; schedule(s);
}
void apbh_wake(Apbh *s, uint32_t n, uint64_t generation)
{
    if (n>=APBH_CONNECTED || generation!=s->ch[n].generation) return;
    s->ch[n].waiting=0; schedule(s);
}
static uint32_t alias(uint32_t old, uint32_t value, uint32_t offset)
{
    switch (offset&12u) {
    case 4: return old|value;
    case 8: return old&~value;
    case 12: return old^value;
    default: return value;
    }
}
static int32_t channel_offset(uint32_t off, uint32_t *n, uint32_t *r)
{
    if (off<0x100u || off>=0x800u) return 0;
    *n=(off-0x100u)/0x70u; *r=(off-0x100u)%0x70u;
    return *n<APBH_CHANNELS && !(*r&15u);
}
enum ApbhResult apbh_read(Apbh *s, uint32_t off, uint32_t *value)
{
    uint32_t n,r;
    if (off&3u) return APBH_BAD_ACCESS;
    if (off<0x40u) {
        switch (off&~15u) {
        case 0: *value=s->ctrl0; break;
        case 0x10: *value=s->ctrl1; break;
        case 0x20: *value=s->ctrl2; break;
        default: *value=s->channel_ctrl; break;
        }
    } else if (off==0x40u) *value=0;
    else if (off==0x50u) *value=s->burst;
    else if (off==0x60u) *value=s->debug;
    else if (off==0x800u) *value=APBH_VERSION;
    else if (channel_offset(off,&n,&r)) {
        ApbhChannel *c=&s->ch[n];
        switch (r) {
        case 0: *value=c->current; break;
        case 0x10: *value=c->next; break;
        case 0x20: *value=c->command; break;
        case 0x30: *value=c->bar; break;
        case 0x40: *value=c->phore<<16; break;
        case 0x50: *value=UINT32_C(0x00a00000); break;
        default: {
            uint32_t left=c->count-c->moved;
            *value=((left&65535u)<<16)|(left&65535u); break;
        }
        }
    } else return APBH_BAD_ACCESS;
    return APBH_OK;
}
enum ApbhResult apbh_write(Apbh *s, uint32_t off, uint32_t value)
{
    uint32_t n,r,v;
    if (off&3u) return APBH_BAD_ACCESS;
    if (off<0x10u) {
        v=alias(s->ctrl0,value,off)&UINT32_C(0xf000ffff);
        if (v&RESET) apbh_reset(s); else s->ctrl0=v;
        schedule(s);
    } else if (off<0x20u) {
        s->ctrl1=alias(s->ctrl1,value,off); irq_update(s);
    } else if (off<0x30u) {
        /* Error kind is hardware status; only pending bits are software RW. */
        v=alias(s->ctrl2,value,off);
        s->ctrl2=(s->ctrl2&UINT32_C(0xffff0000))|(v&65535u); irq_update(s);
    } else if (off<0x40u) {
        v=alias(s->channel_ctrl,value,off);
        s->channel_ctrl=v&65535u;
        for (n=0;n<APBH_CHANNELS;n++) if (v&(UINT32_C(1)<<(n+16))) {
            memset(&s->ch[n],0,sizeof(s->ch[n]));
            s->ch[n].generation=++s->generation;
            s->ctrl1&=~(UINT32_C(1)<<n);
            s->ctrl2&=~((UINT32_C(1)<<n)|(UINT32_C(1)<<(n+16)));
            if (s->lock_owner==(int32_t)n) s->lock_owner=-1;
        }
        irq_update(s); schedule(s);
    } else if (off==0x40u || off==0x800u) { /* Reserved/RO writes ignored. */ }
    else if (off==0x50u) {
        /* Only SSP burst field is writable; GPMI fields must remain burst4.
         * Preserve the RM's reset-pattern reserved bits rather than inventing
         * zeroes for contradictory generic register-table padding. */
        s->burst=(s->burst&~UINT32_C(0x30000))|(value&UINT32_C(0x30000));
    } else if (off==0x60u) s->debug=value&1u;
    else if (channel_offset(off,&n,&r)) {
        ApbhChannel *c=&s->ch[n];
        if (r==0x10u) c->next=value;
        else if (r==0x40u) {
            uint32_t inc=value&255u;
            if (c->phore+inc>255u) return capability(s,n,APBH_CAP_SEMA_OVERFLOW);
            c->phore+=inc;
            if (inc && !c->active) { c->active=1; c->phase=FETCH; }
            schedule(s);
        } else if (r==0 || r==0x20u || r==0x30u || r==0x50u || r==0x60u) {
            /* DMA-owned current command/status fields. */
        } else return APBH_BAD_ACCESS;
    } else return APBH_BAD_ACCESS;
    return APBH_OK;
}
static int32_t fetch(Apbh *s, uint32_t n)
{
    ApbhChannel *c=&s->ch[n]; uint8_t raw[72];
    uint32_t next,cmd,bar,pio,count,events=0,i;
    if (!range(s,c->next,12,0) || !s->ops.read ||
        s->ops.read(s->opaque,c->next,raw,12)!=1) { bus_error(s,n); return 1; }
    next=le32(raw); cmd=le32(raw+4); bar=le32(raw+8);
    pio=(cmd>>12)&15u;
    count=((cmd&3u)==1u || (cmd&3u)==2u) ? (cmd>>16 ? cmd>>16 : 65536u) : 0;
    /* Every unsupported condition is checked BEFORE peripheral/data effects. */
    if ((cmd&3u)==3u) { capability(s,n,APBH_CAP_SENSE); return 0; }
    if (cmd&UINT32_C(0xe00)) { capability(s,n,APBH_CAP_FLAGS); return 0; }
    if ((cmd&CHAIN) && !next) { capability(s,n,APBH_CAP_NULL_CHAIN); return 0; }
    if (!c->phore || ((cmd&(DEC|CHAIN))==(DEC|CHAIN) && c->phore==1u)) {
        capability(s,n,APBH_CAP_ZERO_CHAIN); return 0;
    }
    if (pio) events|=APBH_EVENT(APBH_PIO);
    if (count) events|=APBH_EVENT((cmd&3u)==1u ? APBH_FROM_PEER : APBH_TO_PEER);
    if (cmd&READY) events|=APBH_EVENT(APBH_READY);
    if (cmd&END) events|=APBH_EVENT(APBH_END);
    if (n>=APBH_CONNECTED || (events && (!s->peer[n].fn ||
        (s->peer[n].events&events)!=events))) {
        capability(s,n,APBH_CAP_PEER); return 0;
    }
    if (!range(s,c->next,12u+pio*4u,0) ||
        (count && !range(s,bar,count,(cmd&3u)==1u))) { bus_error(s,n); return 1; }
    if (pio && s->ops.read(s->opaque,c->next,raw,12u+pio*4u)!=1) {
        bus_error(s,n); return 1;
    }
    /* Header must not change between the two checked reads. */
    if (le32(raw)!=next || le32(raw+4)!=cmd || le32(raw+8)!=bar) {
        capability(s,n,APBH_CAP_PEER_PROTOCOL); return 0;
    }
    c->current=c->next; c->loaded_next=next; c->command=cmd;
    c->bar=bar; c->loaded_bar=bar; c->count=count; c->moved=0;
    c->pio_count=pio; c->pio_index=0;
    for (i=0;i<pio;i++) c->pio[i]=le32(raw+12u+4u*i);
    if (cmd&LOCK) s->lock_owner=(int32_t)n;
    c->phase=(cmd&READY) ? WAIT_READY : PIO;
    return 1;
}
static int32_t peer_call(Apbh *s, uint32_t n, enum ApbhEvent event,
                         uint8_t *buf, uint32_t len)
{
    uint64_t generation=s->ch[n].generation;
    int32_t result=s->peer[n].fn(s->peer[n].opaque,n,event,buf,len,generation);
    if (s->ch[n].generation!=generation) return APBH_PEER_UNSUPPORTED;
    if (result==APBH_PEER_UNSUPPORTED) capability(s,n,APBH_CAP_PEER);
    else if (result==0) s->ch[n].waiting=1;
    else if (result==APBH_PEER_TERMINATE) {
        s->ctrl2=(s->ctrl2&~(UINT32_C(1)<<(n+16)))|(UINT32_C(1)<<n);
        if (s->ch[n].command&HALT) {
            s->ch[n].active=0;
            if (s->lock_owner==(int32_t)n) s->lock_owner=-1;
        } else {
            s->ch[n].moved=s->ch[n].count;
            s->ch[n].phase=(s->ch[n].command&END) ? WAIT_END : RETIRE;
            /* A termination indication is not an END acknowledgement. If the
             * endpoint reports it while already waiting for END, wait for a
             * subsequent wake rather than repeatedly polling termination. */
            if (event==APBH_END) s->ch[n].waiting=1;
        }
        irq_update(s);
    } else if (result<APBH_PEER_UNSUPPORTED ||
               (event<=APBH_TO_PEER && (uint32_t)result>len) ||
               (event>APBH_TO_PEER && result>1)) {
        capability(s,n,APBH_CAP_PEER_PROTOCOL); return APBH_PEER_UNSUPPORTED;
    }
    return result;
}
static int32_t step(Apbh *s, uint32_t n)
{
    ApbhChannel *c=&s->ch[n]; uint8_t buf[1024]; int32_t result;
    uint32_t amount;
    switch (c->phase) {
    case FETCH: return fetch(s,n);
    case WAIT_READY:
        result=peer_call(s,n,APBH_READY,0,0);
        if (result==1) c->phase=PIO;
        return result>0 || result==APBH_PEER_TERMINATE;
    case PIO:
        if (c->pio_index==c->pio_count) { c->phase=DATA; return 1; }
        put32(buf,c->pio[c->pio_index]);
        result=peer_call(s,n,APBH_PIO,buf,4);
        if (result>0 && result!=4) { capability(s,n,APBH_CAP_PEER_PROTOCOL); return 0; }
        if (result==4) ++c->pio_index;
        return result>0 || result==APBH_PEER_TERMINATE;
    case DATA:
        if (c->moved==c->count) { c->phase=(c->command&END) ? WAIT_END : RETIRE; return 1; }
        amount=c->count-c->moved;
        if (amount>sizeof(buf)) amount=(uint32_t)sizeof(buf);
        if ((c->command&3u)==2u) {
            if (!s->ops.read || s->ops.read(s->opaque,c->loaded_bar+c->moved,buf,amount)!=1) {
                bus_error(s,n); return 1;
            }
            result=peer_call(s,n,APBH_TO_PEER,buf,amount);
        } else {
            result=peer_call(s,n,APBH_FROM_PEER,buf,amount);
            if (result>0 && (!s->ops.write ||
                s->ops.write(s->opaque,c->loaded_bar+c->moved,buf,(uint32_t)result)!=1)) {
                bus_error(s,n); return 1;
            }
        }
        if (result>0) { c->moved+=(uint32_t)result; c->bar=c->loaded_bar+c->moved; }
        return result>0 || result==APBH_PEER_TERMINATE;
    case WAIT_END:
        result=peer_call(s,n,APBH_END,0,0);
        if (result==1) c->phase=RETIRE;
        return result>0 || result==APBH_PEER_TERMINATE;
    default:
        if (c->command&DEC) --c->phore;
        if (c->command&IRQ) s->ctrl1|=UINT32_C(1)<<n;
        if (!(c->command&LOCK) && s->lock_owner==(int32_t)n) s->lock_owner=-1;
        if (c->command&CHAIN) { c->next=c->loaded_next; c->phase=FETCH; }
        else { c->active=0; c->phase=FETCH; }
        irq_update(s); return 1;
    }
}
void apbh_run(Apbh *s, uint32_t budget)
{
    uint32_t i,progress=0;
    s->queued=0;
    while (budget--) {
        uint32_t found=0;
        for (i=0;i<APBH_CHANNELS;i++) {
            uint32_t n=s->cursor++%APBH_CHANNELS;
            if (runnable(s,n)) { progress|=(uint32_t)step(s,n); found=1; break; }
        }
        if (!found) break;
    }
    if (progress) for (i=0;i<APBH_CHANNELS;i++) if (runnable(s,i)) { schedule(s); break; }
}
