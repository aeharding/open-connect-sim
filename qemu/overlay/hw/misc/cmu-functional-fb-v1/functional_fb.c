/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "functional_fb.h"
#include "ipu_cpmem.h"
#include <stddef.h>
#include <string.h>
_Static_assert(sizeof(Ffb) < 16384, "bounded functional register storage");
static void levels(Ffb *s)
{
    s->view.eof_pending=s->cm[0x200/4]&FFB_BG;
    s->view.nf_pending=s->cm[0x208/4]&FFB_BG;
    s->view.sync_irq=!!((s->view.eof_pending&s->cm[0x3c/4]) |
                              (s->view.nf_pending&s->cm[0x44/4]));
    s->view.error_irq=0; /* Fault is diagnostic, never an invented hardware IRQ. */
}
static void fault(Ffb *s,FfbFault f)
{ if (!s->view.fault) { s->view.fault=f; } s->view.active=false;levels(s); }
static int config_index(uint32_t a)
{
    static const uint32_t base[]={0x18000,0x20000,0x28000,0x40000,0x48000,0x50000,0x58000,0x60000};
    static const uint32_t size[]={0x400,0x400,0x100,0x400,0x400,0x100,0x800,0x100};
    unsigned index=0;
    for (unsigned i=0;i<8;i++) {
        if (a>=base[i] && a-base[i]<size[i]) { return (int)(index+(a-base[i])/4); }
        index+=size[i]/4;
    }
    return -1;
}
bool ffb_accepts(uint32_t a,unsigned size)
{
    return size==4 && !(a&3) && (a<0x300 || (a>=0x8000 && a<0x8200) ||
        config_index(a)>=0 || (a>=0x100000 && a<0x101400) ||
        (a>=0x180000 && a<0x180800));
}
void ffb_init(Ffb *s)
{ memset(s,0,sizeof *s);s->view.epoch=1;s->idmac[0]=0x2f; }
bool ffb_configure_ram_frames(Ffb *s,uint32_t base,uint64_t length)
{
    if (!s || s->ram_frames || s->serial || s->view.epoch!=1 ||
        s->view.closed || s->view.fault || s->view.active || s->view.front_valid ||
        length<FFB_FRAME_BYTES || length>UINT64_C(0x100000000)-base) { return false; }
    s->ram_base=base;s->ram_length=length;s->ram_frames=true;return true;
}
void ffb_reset(Ffb *s)
{
    uint64_t epoch=s->view.epoch,serial=s->serial;bool closed=s->view.closed;
    uint32_t ram_base=s->ram_base;uint64_t ram_length=s->ram_length;bool ram_frames=s->ram_frames;
    ffb_init(s);s->serial=serial;s->view.closed=closed;
    s->ram_base=ram_base;s->ram_length=ram_length;s->ram_frames=ram_frames;
    if (epoch==UINT64_MAX) { fault(s,FFB_EXHAUSTED); }
    else { s->view.epoch=epoch+1; }
}
void ffb_close(Ffb *s)
{ ffb_reset(s);s->view.closed=true;s->cm[0x3c/4]=s->cm[0x44/4]=0;levels(s); }
static uint32_t le32(const uint8_t *p)
{ return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static void put32(uint8_t *p,uint32_t v)
{ for (unsigned i=0;i<4;i++) { p[i]=(uint8_t)(v>>(8*i)); } }
bool ffb_read(const Ffb *s,uint32_t a,uint32_t *v)
{
    if (!v || !ffb_accepts(a,4) || s->view.closed) { return false; }
    if (a==0x268 || a==0x270 || a==0x288) { *v=s->ready[a==0x268?0:a==0x270?1:2]; }
    else if (a==0x23c) { *v=(s->cm[a/4]&~FFB_BG)|((s->current&1)?FFB_BG:0); }
    else if (a==0x25c) { *v=(s->cm[a/4]&~0xc000u)|(s->current<<14); }
    else if (a<0x300) { *v=s->cm[a/4]; }
    else if (a==0x8100) { *v=s->view.active?FFB_BG:0; }
    else if (a>=0x8000 && a<0x8200) { *v=s->idmac[(a-0x8000)/4]; }
    else if (a>=0x100000 && a<0x101400) { *v=le32(&s->cpmem[(a-0x100000)/64][a%64]); }
    else if (a>=0x180000 && a<0x180800) { *v=s->templates[(a-0x180000)/4]; }
    else { *v=s->config[config_index(a)]; }
    return true;
}
bool ffb_write(Ffb *s,uint32_t a,uint32_t v)
{
    if (!ffb_accepts(a,4) || s->view.closed) { return false; }
    s->view.last_offset=a;s->view.last_value=v;
    if (a>=0x200 && a<=0x238) {
        if (a==0x200 && (v&s->cm[a/4]&FFB_BG)) { ++s->view.eof_acks; }
        if (a==0x208 && (v&s->cm[a/4]&FFB_BG)) { ++s->view.nf_acks; }
        s->cm[a/4]&=~v;
    } else if (a==0x268 || a==0x270 || a==0x288) {
        unsigned slot=a==0x268?0:a==0x270?1:2;
        unsigned selector=slot==0?28:slot==1?30:20;
        if (s->cm[0xe4/4]&(1u<<selector)) { s->ready[slot]&=~v; }
        else { s->ready[slot]|=v; }
    } else if (a==0x23c) {
        if (v&FFB_BG) { s->current=0;s->view.active=false;s->view.front_valid=false; }
        s->cm[a/4]&=~v;
    } else if (a==0x25c) {
        if ((v&0xc000u)!=0 && (v&0xc000u)!=0xc000u) { fault(s,FFB_COMMAND);return false; }
        if (v&0xc000u) { s->current=0;s->view.active=false;s->view.front_valid=false; }
        s->cm[a/4]&=~v;
    } else if (a==0xdc) {
        /* Explicit functional memory reset: fixed local banks clear immediately;
         * no physical IPU clear latency or unsupported memory engine claim. */
        if (v&0x80000000u) {
            if (v&4) { memset(s->cpmem,0,sizeof s->cpmem);for(unsigned i=0;i<80;i++){s->defined[i]=0x3ff;} }
            if (v&0x100000) { memset(s->templates,0,sizeof s->templates); }
            s->view.active=false;s->view.front_valid=false;
        }
        s->cm[a/4]=v&0x7fffffffu;
    } else if (a<0x300) { s->cm[a/4]=v; }
    else if (a>=0x8000 && a<0x8200) {
        if (a==0x8100 || a==0x8104) { return false; }
        s->idmac[(a-0x8000)/4]=v;
        if (a==0x8004 && !(v&FFB_BG)) { s->view.active=false;s->view.front_valid=false; }
    } else if (a>=0x100000 && a<0x101400) {
        unsigned ch=(a-0x100000)/64,lane=(a%32)/4;
        put32(&s->cpmem[ch][a%64],v);
        if (lane<5) { s->defined[ch]|=(uint16_t)(1u<<((a%64)/32*5+lane)); }
    } else if (a>=0x180000 && a<0x180800) { s->templates[(a-0x180000)/4]=v; }
    else { s->config[config_index(a)]=v; }
    levels(s);return true;
}
bool ffb_enabled(const Ffb *s)
{ return !s->view.closed && !s->view.fault && (s->idmac[1]&FFB_BG)!=0; }
static bool descriptor(Ffb *s,unsigned slot,uint32_t *base)
{
    IpuCpmem d,t;static const uint32_t raw[]={8,16,24,0};
    if (s->defined[23]!=0x3ff || ipu_cpmem_decode(s->cpmem[23],64,&d)!=IPU_CPMEM_OK ||
        d.width!=FFB_WIDTH || d.height!=FFB_HEIGHT || d.stride_bytes!=FFB_STRIDE || d.bits_per_pixel!=32) {
        fault(s,FFB_GEOMETRY);return false;
    }
    for (unsigned i=0;i<4;i++) {
        if (d.component_width_bits[i]!=8 || d.component_offset_raw[i]!=raw[i]) { fault(s,FFB_GEOMETRY);return false; }
    }
    *base=d.buffer_base[slot==1?1:0];
    if (slot==2) {
        if (s->defined[69]!=0x3ff || ipu_cpmem_decode(s->cpmem[69],64,&t)!=IPU_CPMEM_OK ||
            t.width!=d.width || t.height!=d.height || t.stride_bytes!=d.stride_bytes || t.bits_per_pixel!=32 ||
            memcmp(t.component_width_bits,d.component_width_bits,sizeof d.component_width_bits) ||
            memcmp(t.component_offset_raw,d.component_offset_raw,sizeof d.component_offset_raw)) {
            fault(s,FFB_GEOMETRY);return false;
        }
        *base=t.buffer_base[0];
    }
    if (s->ram_frames) {
        /* Widen before adding; complete frame must fit even at the 32-bit end.
         * This is RAM containment, not framebuffer/allocation ownership. */
        if (*base<s->ram_base || (uint64_t)*base+FFB_FRAME_BYTES>
            (uint64_t)s->ram_base+s->ram_length) { fault(s,FFB_ADDRESS);return false; }
    } else {
        if (*base!=FFB_BASE && *base!=FFB_BASE+FFB_FRAME_BYTES) { fault(s,FFB_ADDRESS);return false; }
    }
    return true;
}
bool ffb_begin(Ffb *s)
{
    if (!ffb_enabled(s) || s->view.active) { return false; }
    bool triple=!!(s->cm[0x178/4]&FFB_BG),dual=!!(s->cm[0x150/4]&FFB_BG);
    if (triple && dual) { fault(s,FFB_COMMAND);return false; }
    unsigned count=triple?3:dual?2:1,slot=0;bool chosen=false;
    /* Original initial software completion is not an event here. First ready
     * is selected from slot0; subsequent ready rotates after the active slot. */
    for (unsigned i=0;i<count;i++) {
        unsigned n=s->view.front_valid?(s->current+1+i)%count:i;
        if (s->ready[n]&FFB_BG) { slot=n;chosen=true;break; }
    }
    if (!chosen) {
        if (!s->view.front_valid) { return false; }
        slot=s->front_slot;
        if (slot>=count) { fault(s,FFB_COMMAND);return false; }
    }
    uint32_t base;
    if (chosen) { if (!descriptor(s,slot,&base)) { return false; } }
    else { base=s->front_source; }
    if (s->serial==UINT64_MAX || s->view.accepted==UINT64_MAX) { fault(s,FFB_EXHAUSTED);return false; }
    s->view.token=++s->serial;s->view.accepted++;s->view.row=0;
    s->view.source=base;s->view.slot=slot;s->view.active=true;s->current=slot;
    if (chosen) { s->ready[slot]&=~FFB_BG; }
    s->cm[0x208/4]|=FFB_BG;levels(s);return true;
}
bool ffb_request(const Ffb *s,FfbRow *r)
{
    if (!r || !s->view.active || s->view.closed || s->view.fault) { return false; }
    *r=(FfbRow){s->view.token,s->view.source+s->view.row*FFB_STRIDE,s->view.row,FFB_STRIDE};return true;
}
bool ffb_complete_row(Ffb *s,const FfbRow *r,bool ok)
{
    FfbRow current;
    if (!r || !ffb_request(s,&current) || r->token!=current.token || r->row!=current.row ||
        r->address!=current.address || r->length!=current.length) { return false; }
    if (!ok) { fault(s,FFB_DMA);return false; }
    ++s->view.reads;++s->view.row;
    if (s->view.row==FFB_HEIGHT) {
        s->view.active=false;s->view.front_valid=true;s->front_slot=s->view.slot;s->front_source=s->view.source;
        ++s->view.completed;s->cm[0x200/4]|=FFB_BG;levels(s);
    }
    return true;
}
