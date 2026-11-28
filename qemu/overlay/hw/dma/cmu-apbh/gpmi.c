/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original i.MX6 raw GPMI peer. Serialized with APBH; no host dependencies. */
#include "gpmi.h"
#include <string.h>
#define RESET UINT32_C(0x80000000)
#define GATE UINT32_C(0x40000000)
#define RUN UINT32_C(0x20000000)
static uint32_t le32(const uint8_t *p)
{ return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
static uint32_t alias(uint32_t old,uint32_t value,uint32_t off)
{
    switch(off&12u) { case 4:return old|value;case 8:return old&~value;
    case 12:return old^value;default:return value; }
}
static uint32_t writable(uint32_t index,uint32_t v)
{
    if(index==2)return v&0xffff71ffu;
    if(index==3)return v&65535u;
    if(index==4 || index==5)return v&~3u;
    if(index==6)return v&~0x200600u;
    if(index==7)return v&0x00ffffffu;
    if(index==8)return v&0xffff0000u;
    return v;
}
static void schedule(Gpmi *s)
{
    if(!s->queued) { s->queued=1;if(s->ops.defer)s->ops.defer(s->opaque); }
}
static int32_t cap(Gpmi *s,enum GpmiCapability why)
{
    if(!s->barrier) {
        s->barrier=(uint32_t)why;
        if(s->ops.diagnostic)s->ops.diagnostic(s->opaque,why);
    }
    return APBH_PEER_UNSUPPORTED;
}
static void finish(Gpmi *s) { s->active=0;s->reg[0]&=~RUN;schedule(s); }
static int32_t validate(Gpmi *s,const uint32_t *r)
{
    uint32_t mode=(r[0]>>24)&3u,addr=(r[0]>>17)&7u;
    if(!s->chip)return cap(s,GPMI_CAP_CHIP);
    if(s->chip->barrier)return cap(s,GPMI_CAP_NAND);
    if(r[2]&0x1000u) {
        if(s->bch)(void)bch_request(s->bch,0);
        return cap(s,GPMI_CAP_ECC);
    }
    if((r[0]&0x14700000u) || !(r[0]&0x00800000u) ||
       mode==2 || addr>2 || (mode==1 && addr) ||
       ((r[0]&0x10000u) && addr!=1) ||
       (r[6]&0xfb180883u) || !(r[6]&0x40000u))
        return cap(s,GPMI_CAP_MODE);
    return 1;
}
static int32_t start(Gpmi *s,const uint32_t *r)
{
    if(validate(s,r)<0)return APBH_PEER_UNSUPPORTED;
    if(s->token==UINT64_MAX)return cap(s,GPMI_CAP_TOKEN);
    memcpy(s->reg,r,6*sizeof(uint32_t));s->token++;
    s->reg[0]|=RUN;s->active=1;s->transferred=0;s->abandoned=0;
    s->mode=(r[0]>>24)&3u;s->address=(r[0]>>17)&7u;s->increment=!!(r[0]&0x10000u);
    s->remaining=r[0]&65535u;if(!s->remaining)s->remaining=65536;
    if(s->mode==3) {
        s->remaining=0;
        if(nand_ready(s->chip)==!!(s->reg[6]&4u))finish(s);
    }
    schedule(s);return 1;
}
void gpmi_reset(Gpmi *s)
{
    if(s->active || s->pio_index)s->abandoned=1;
    if(s->dma && s->dma->ch[0].active) {
        s->fenced=1;s->fence_generation=s->dma->ch[0].generation;
    }
    memset(s->reg,0,sizeof(s->reg));s->reg[0]=RESET|GATE;
    s->reg[6]=0x40004;s->reg[7]=0x10203;s->reg[9]=0x03023336;
    s->reg[14]=0xf100;s->reg[16]=0x38;s->reg[17]=0x38;
    s->active=0;s->remaining=0;s->transferred=0;s->barrier=0;
    s->pio_index=0;s->pio_count=0;
    if(s->chip)nand_write_protect(s->chip,1); /* CTRL1 DEV_RESET=0 asserts WPN. */
    /* Issued NAND continues; controller reset cannot recycle its buffer. */
    schedule(s);
}
void gpmi_init(Gpmi *s,Nand *chip,Bch *bch,const GpmiOps *ops,void *opaque)
{
    memset(s,0,sizeof(*s));s->chip=chip;s->bch=bch;s->ops=*ops;s->opaque=opaque;
    gpmi_reset(s);
}
void gpmi_attach_apbh(Gpmi *s,Apbh *dma)
{
    const ApbhPeer peer={gpmi_apbh_peer,s,APBH_EVENT(APBH_PIO)|APBH_EVENT(APBH_FROM_PEER)|
        APBH_EVENT(APBH_TO_PEER)|APBH_EVENT(APBH_READY)|APBH_EVENT(APBH_END)};
    s->dma=dma;apbh_set_peer(dma,0,&peer);
}
static int32_t stalled(Gpmi *s,uint64_t generation)
{ s->waiting=1;s->wait_generation=generation;return 0; }
static int32_t pio(Gpmi *s,ApbhChannel *c,uint8_t *buf,uint32_t length,uint64_t generation)
{
    uint32_t index=c->pio_index,count=c->pio_count,r[20],i;
    if(length!=4 || !count || count>6 || index>=count || le32(buf)!=c->pio[index])
        return cap(s,GPMI_CAP_SEQUENCE);
    if(!index && !s->pio_index) {
        s->pio_count=count;s->descriptor=c->current;s->command=c->command;
        s->pio_generation=generation;memcpy(s->snapshot,c->pio,sizeof(s->snapshot));
    }
    if(index!=s->pio_index || count!=s->pio_count || c->current!=s->descriptor ||
       c->command!=s->command || generation!=s->pio_generation ||
       memcmp(s->snapshot,c->pio,count*4))return cap(s,GPMI_CAP_SEQUENCE);
    if(index+1<count) { s->staged[index]=le32(buf);s->pio_index++;return 4; }
    /* Last word is not accepted until start can occur; retry is side-effect free. */
    if((s->reg[0]&(RESET|GATE)) || s->active)return stalled(s,generation);
    memcpy(r,s->reg,sizeof(r));
    if(index)memcpy(r,s->staged,index*4);
    r[index]=le32(buf);
    for(i=0;i<count;i++)r[i]=writable(i,r[i]);
    if(r[0]&(RESET|GATE))return cap(s,GPMI_CAP_MODE);
    if(start(s,r)<0)return APBH_PEER_UNSUPPORTED;
    s->pio_index=0;s->pio_count=0;return 4;
}
int32_t gpmi_apbh_peer(void *opaque,uint32_t channel,enum ApbhEvent event,
                       uint8_t *buf,uint32_t length,uint64_t generation)
{
    Gpmi *s=opaque;uint32_t n,i;enum NandResult result;
    if(s->barrier)return APBH_PEER_UNSUPPORTED;
    if(!s->dma || channel!=0 || generation!=s->dma->ch[channel].generation)
        return cap(s,GPMI_CAP_SEQUENCE);
    if(s->fenced) {
        if(generation==s->fence_generation)return cap(s,GPMI_CAP_STALE);
        s->fenced=0;
    }
    if(event==APBH_PIO)return pio(s,&s->dma->ch[channel],buf,length,generation);
    if(!s->chip)return cap(s,GPMI_CAP_CHIP);
    if(s->chip->barrier)return cap(s,GPMI_CAP_NAND);
    if(s->reg[0]&(RESET|GATE))return stalled(s,generation);
    if(event==APBH_READY)
        return nand_ready(s->chip)==!!(s->reg[6]&4u)?1:stalled(s,generation);
    if(event==APBH_END) {
        if(s->abandoned)return cap(s,GPMI_CAP_STALE);
        if(s->active && s->mode!=3)return cap(s,GPMI_CAP_SEQUENCE);
        return s->active?stalled(s,generation):1;
    }
    if(!s->active || s->mode==3 || !length || !buf)return cap(s,GPMI_CAP_SEQUENCE);
    n=length<s->remaining?length:s->remaining;
    if(!n)return cap(s,GPMI_CAP_SEQUENCE);
    if(event==APBH_FROM_PEER) {
        if(s->mode!=1)return cap(s,GPMI_CAP_SEQUENCE);
        result=nand_read_data(s->chip,buf,n);
        if(result==NAND_WAIT)return stalled(s,generation);
        if(result!=NAND_OK)return cap(s,GPMI_CAP_NAND);
    } else if(event==APBH_TO_PEER) {
        if(s->mode!=0)return cap(s,GPMI_CAP_SEQUENCE);
        if(!s->address) {
            result=nand_write_data(s->chip,buf,n);
            if(result==NAND_WAIT)return stalled(s,generation);
            if(result!=NAND_OK)return cap(s,GPMI_CAP_NAND);
        } else for(i=0;i<n;i++) {
            uint32_t a=(s->increment && s->transferred+i)?2:s->address;
            result=a==1?nand_command(s->chip,buf[i]):nand_address(s->chip,buf[i]);
            if(result!=NAND_OK)return cap(s,GPMI_CAP_NAND);
        }
    } else return cap(s,GPMI_CAP_SEQUENCE);
    s->transferred+=n;s->remaining-=n;
    if(!s->remaining)finish(s);
    schedule(s);return (int32_t)n;
}
void gpmi_run(Gpmi *s)
{
    enum NandResult result=NAND_OK;s->queued=0;
    if(s->chip && s->chip->pending)result=nand_poll(s->chip);
    if(result==NAND_IO_ERROR && s->chip->request.kind==NAND_READ)cap(s,GPMI_CAP_IO);
    else if(result==NAND_CAPABILITY)cap(s,GPMI_CAP_NAND);
    if(s->active && s->mode==3 && s->chip &&
       !(s->reg[0]&(RESET|GATE)) &&
       nand_ready(s->chip)==!!(s->reg[6]&4u))finish(s);
    if(s->waiting && s->dma) {
        uint64_t generation=s->wait_generation;s->waiting=0;
        apbh_wake(s->dma,0,generation);
    }
    if(s->chip && s->chip->pending)schedule(s);
}
uint32_t gpmi_quiescent(const Gpmi *s)
{ return !s->active && !s->pio_index && (!s->chip || nand_quiescent(s->chip)); }
enum GpmiResult gpmi_read(Gpmi *s,uint32_t off,uint32_t *value)
{
    uint32_t index=off/16;
    if(off&3u || index>=20)return GPMI_BAD_ACCESS;
    if((off&12u) && index!=0 && index!=2 && index!=6)return GPMI_BAD_ACCESS;
    if(index==11)*value=5u|((s->chip && nand_ready(s->chip))?0x01000000u:0u);
    else if(index==13)*value=GPMI_VERSION;
    else if(index==10)return GPMI_BAD_ACCESS; /* direct CPU FIFO not implemented */
    else if(index==12 || index==15 || index>=18)*value=0;
    else *value=s->reg[index];
    return GPMI_OK;
}
enum GpmiResult gpmi_write(Gpmi *s,uint32_t off,uint32_t value)
{
    uint32_t index=off/16,v,r[20];
    if(off&3u || index>=20)return GPMI_BAD_ACCESS;
    if((off&12u) && index!=0 && index!=2 && index!=6)return GPMI_BAD_ACCESS;
    if(index==10)return GPMI_BAD_ACCESS;
    if(index==11 || index==12 || index==13 || index==15 || index>=18)return GPMI_OK;
    v=alias(s->reg[index],value,off);
    if(index==0) {
        if(v&RESET) { gpmi_reset(s);return GPMI_OK; }
        if(s->active && ((v^s->reg[0])&~GATE)) {
            cap(s,GPMI_CAP_SEQUENCE);return GPMI_CAPABILITY;
        }
        if((v&RUN) && !s->active) {
            memcpy(r,s->reg,sizeof(r));r[0]=v;
            if(v&GATE) { cap(s,GPMI_CAP_MODE);return GPMI_CAPABILITY; }
            if(start(s,r)<0)return GPMI_CAPABILITY;
        } else s->reg[0]=v;
    } else if(s->active && index<=6) {
        cap(s,GPMI_CAP_SEQUENCE);return GPMI_CAPABILITY;
    } else {
        v=writable(index,v);
        s->reg[index]=v;
        if(index==6 && s->chip)nand_write_protect(s->chip,!(v&8u));
    }
    schedule(s);return GPMI_OK;
}
