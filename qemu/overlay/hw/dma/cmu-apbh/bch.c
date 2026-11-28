/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Register/layout boundary only: no codec, DMA, media effects or success IRQ. */
#include "bch.h"
#include <string.h>
static uint32_t alias(uint32_t old,uint32_t value,uint32_t off)
{
    switch(off&12u) { case 4:return old|value;case 8:return old&~value;
    case 12:return old^value;default:return value; }
}
void bch_reset(Bch *s)
{
    uint32_t i;
    memset(s,0,sizeof(*s));s->ctrl=0xc0000000u;s->select=0xe4e4e4e4u;
    for(i=0;i<8;i+=2) { s->layout[i]=0x070a4080;s->layout[i+1]=0x10da4080; }
}
enum BchResult bch_read(const Bch *s,uint32_t off,uint32_t *v)
{
    if(off&3u)return BCH_BAD_ACCESS;
    switch(off&~15u) {
    case 0:*v=s->ctrl;break;
    case 0x10:*v=0x10;break; /* documented reset status, never a result */
    case 0x20:*v=s->mode;break;
    case 0x30:*v=s->encode;break;
    case 0x40:*v=s->data;break;
    case 0x50:*v=s->meta;break;
    case 0x70:*v=s->select;break;
    case 0x160:*v=BCH_VERSION;break;
    default:
        if(off>=0x80 && off<0x100)*v=s->layout[(off-0x80)/16];
        else return BCH_BAD_ACCESS;
    }
    return BCH_OK;
}
enum BchResult bch_write(Bch *s,uint32_t off,uint32_t value)
{
    uint32_t *reg, mask=UINT32_MAX,v;
    if(off&3u)return BCH_BAD_ACCESS;
    switch(off&~15u) {
    case 0:
        v=alias(s->ctrl,value,off)&0xc04f0500u;
        if(v&0x80000000u) { bch_reset(s);return BCH_OK; }
        s->ctrl=v;
        if(v&0x00410000u) { s->barrier=BCH_CAP_MODE;return BCH_CAPABILITY; }
        return BCH_OK;
    case 0x10:case 0x160:return BCH_OK; /* hardware-owned/RO */
    case 0x20:reg=&s->mode;mask=255;break;
    case 0x30:reg=&s->encode;mask=~3u;break;
    case 0x40:reg=&s->data;mask=~3u;break;
    case 0x50:reg=&s->meta;mask=~3u;break;
    case 0x70:reg=&s->select;break;
    default:
        if(off>=0x80 && off<0x100)reg=&s->layout[(off-0x80)/16];
        else return BCH_BAD_ACCESS;
    }
    *reg=alias(*reg,value,off)&mask;return BCH_OK;
}
int bch_layout_valid(const Bch *s,uint32_t cs)
{
    uint32_t a,b,n,meta,d0,dn,t0,tn,m0,mn,page;uint64_t bits;
    if(cs>=4)return 0;
    n=((s->select>>(cs*2))&3u)*2;a=s->layout[n];b=s->layout[n+1];
    n=a>>24;meta=(a>>16)&255u;d0=(a&1023u)*4;dn=(b&1023u)*4;
    t0=((a>>11)&31u)*2;tn=((b>>11)&31u)*2;
    m0=(a&1024u)?14:13;mn=(b&1024u)?14:13;page=b>>16;
    if(!page || t0>40 || tn>40 || (!d0 && !meta) || (n && !dn))return 0;
    if((t0 && (uint64_t)(d0+meta)*8+t0*m0>((1u<<m0)-1u)) ||
       (n && tn && (uint64_t)dn*8+tn*mn>((1u<<mn)-1u)))return 0;
    bits=(uint64_t)(d0+meta)*8+t0*m0+(uint64_t)n*(dn*8+tn*mn);
    return bits<=(uint64_t)page*8;
}
enum BchResult bch_request(Bch *s,uint32_t cs)
{
    s->barrier=bch_layout_valid(s,cs)?BCH_CAP_CODEC:BCH_CAP_LAYOUT;
    return BCH_CAPABILITY;
}
