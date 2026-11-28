/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "hw/char/cmu_serial_panel.h"
#include <stddef.h>
#include <string.h>
_Static_assert(sizeof(CmuSerialPanel)<256,"fixed panel peer storage");
void cmu_panel_init(CmuSerialPanel *s)
{ memset(s,0,sizeof *s);s->epoch=1; }
void cmu_panel_reset(CmuSerialPanel *s)
{
    uint64_t epoch=s->epoch;bool closed=s->closed;
    cmu_panel_init(s);s->closed=closed;
    if(epoch==UINT64_MAX){s->epoch=epoch;s->exhausted=true;s->last_result=CMU_PANEL_EXHAUSTED;}
    else{s->epoch=epoch+1;}
}
void cmu_panel_close(CmuSerialPanel *s)
{ cmu_panel_reset(s);s->closed=true; }
static CmuPanelResult refuse(CmuSerialPanel *s,CmuPanelResult r)
{
    s->used=0;s->last_result=(uint8_t)r;
    if(s->refused==UINT64_MAX){s->exhausted=true;s->last_result=CMU_PANEL_EXHAUSTED;return CMU_PANEL_EXHAUSTED;}
    ++s->refused;return r;
}
CmuPanelResult cmu_panel_tx(CmuSerialPanel *s,uint8_t byte)
{
    static const uint8_t prefix[]={0x79,0x04,0,6,1,1};
    if(s->closed){return CMU_PANEL_CLOSED;}
    if(s->exhausted){return CMU_PANEL_EXHAUSTED;}
    if(s->used<sizeof prefix && byte!=prefix[s->used]){
        CmuPanelResult r=refuse(s,CMU_PANEL_HEADER);
        /* Scan for a fresh exact framing prefix; never generic raw-register ACK. */
        if(byte==0x79 && !s->exhausted){s->request[0]=byte;s->used=1;}
        return r;
    }
    s->request[s->used++]=byte;
    if(s->used<CMU_PANEL_REQUEST){return CMU_PANEL_MORE;}
    s->used=0;
    if(s->requests==UINT64_MAX){s->exhausted=true;s->last_result=CMU_PANEL_EXHAUSTED;return CMU_PANEL_EXHAUSTED;}
    ++s->requests;
    uint8_t sum=0;for(unsigned i=0;i<10;i++){sum=(uint8_t)(sum+s->request[i]);}
    if(sum!=s->request[10]){return refuse(s,CMU_PANEL_CHECKSUM);}
    uint8_t op=s->request[6],arg=s->request[7],lo=s->request[8],hi=s->request[9];
    s->last_op=op;
    bool query=op==0 && arg==0 && lo==0 && hi==0;
    bool mode=op==1 && arg<=3 && lo==0 && hi==0;
    bool brightness=op==2 && arg==0;
    if(!query && !mode && !brightness){return refuse(s,CMU_PANEL_UNSUPPORTED);}
    /* Capacity and counter admission precede state changes/response retention. */
    if(s->queued>CMU_PANEL_QUEUE-CMU_PANEL_REPLY){return refuse(s,CMU_PANEL_BACKPRESSURE);}
    if(s->accepted==UINT64_MAX || s->enqueued>UINT64_MAX-CMU_PANEL_REPLY){s->exhausted=true;s->last_result=CMU_PANEL_EXHAUSTED;return CMU_PANEL_EXHAUSTED;}
    uint8_t next_mode=mode?arg:s->mode;
    uint16_t next_brightness=brightness?(uint16_t)(lo|(uint16_t)hi<<8):s->brightness;
    uint8_t reply[CMU_PANEL_REPLY]={0x79,2,0,12,2,op,next_mode,0,0,0,0,0,0,0,
                                  (uint8_t)next_brightness,(uint8_t)(next_brightness>>8),0};
    for(unsigned i=0;i<16;i++){reply[16]=(uint8_t)(reply[16]+reply[i]);}
    for(unsigned i=0;i<CMU_PANEL_REPLY;i++){s->reply[(s->head+s->queued+i)%CMU_PANEL_QUEUE]=reply[i];}
    s->queued+=CMU_PANEL_REPLY;s->enqueued+=CMU_PANEL_REPLY;
    s->mode=next_mode;s->brightness=next_brightness;++s->accepted;s->last_result=CMU_PANEL_ACCEPTED;
    return CMU_PANEL_ACCEPTED;
}
bool cmu_panel_peek(const CmuSerialPanel *s,CmuPanelByte *b)
{
    if(!b || s->closed || !s->queued){return false;}
    *b=(CmuPanelByte){s->epoch,s->returned,s->reply[s->head]};return true;
}
bool cmu_panel_consume(CmuSerialPanel *s,const CmuPanelByte *b)
{
    CmuPanelByte expected;
    if(!b || !cmu_panel_peek(s,&expected) || b->epoch!=expected.epoch ||
       b->ordinal!=expected.ordinal || b->value!=expected.value || s->returned==UINT64_MAX){return false;}
    s->head=(s->head+1)%CMU_PANEL_QUEUE;--s->queued;++s->returned;return true;
}
