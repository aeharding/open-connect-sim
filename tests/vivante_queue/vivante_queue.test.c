/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Independently encoded virtual queue fixtures, never proprietary payloads. */
#include "vivante_queue.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { fprintf(stderr,"%u: %s\n",__LINE__,#c);exit(1); } } while (0)
#define BASE 0x1000u
static uint8_t ram[8192];
static uint64_t next_cookie=1;
static void put(unsigned at,uint32_t v)
{ for (unsigned i=0;i<4;i++) { ram[at+i]=(uint8_t)(v>>(i*8)); } }
static void fixture(void)
{
    memset(ram,0,sizeof ram);
    put(0,0x40000006);put(4,BASE+16);
    put(16,0x08010e01);put(20,0x40);
    put(24,0x08050100);
    put(48,0x380000c8);put(56,0x40000002);put(60,BASE+48);
}
static void init(VivQueue *q)
{
    VivQueueConfig c={.cookie=next_cookie++,.span_count=1,.spans={{BASE,sizeof ram}}};
    memset(q,0,sizeof *q);CHECK(viv_queue_init(q,&c)==VQ_OK);
    CHECK(viv_queue_start(q,BASE,2)==VQ_OK);
}
static VivQueueSnapshot snap(VivQueue *q)
{ VivQueueSnapshot v;CHECK(viv_queue_snapshot(q,&v)==VQ_OK);return v; }
static bool service(VivQueue *q,unsigned budget)
{
    VivQueueResult rc=viv_queue_run(q,budget);
    if (rc!=VQ_OK) { return false; }
    VivQueueRequest r;
    if (viv_queue_request(q,&r)==VQ_OK) {
        CHECK(r.length==8 && (r.address&4095)<=4088 && r.address>=BASE && r.address+8<=BASE+sizeof ram);
        CHECK(viv_queue_claim(q,r.token)==VQ_OK);
        CHECK(viv_queue_complete(q,r.token,VQ_READ_OK,ram+r.address-BASE,8)==VQ_OK);
    }
    return q->view.phase!=VQ_PARKED && q->view.phase!=VQ_FAULT;
}
static void finish(VivQueue *q,unsigned budget)
{
    unsigned bound=100000;
    while (bound-- && service(q,budget)) { }
    CHECK(bound>0);
}
static void captured_and_poll(void)
{
    VivQueue a,b;fixture();init(&a);init(&b);
    CHECK(viv_queue_enable(&a,1)==VQ_OK);
    while (a.view.phase!=VQ_PARKED) {
        CHECK(!a.view.irq && !a.view.pending);
        bool more=service(&a,1);
        if (!more) { break; }
    }
    VivQueueSnapshot v=snap(&a);
    CHECK(v.phase==VQ_PARKED && v.pc==BASE+48 && v.retired==5 && v.barrier_epoch==1);
    CHECK(v.pending==1 && v.irq && v.boundaries==1 && !v.borrowed && v.staged==0);
    finish(&b,64);
    CHECK(b.view.retired==v.retired && b.view.settled_reads==v.settled_reads && b.view.pending==1 && !b.view.irq);
    uint32_t ack=99;CHECK(viv_queue_ack(&a,&ack)==VQ_OK && ack==1 && !a.view.irq);
    CHECK(viv_queue_ack(&a,&ack)==VQ_OK && ack==0 && a.view.irq_acks==1);
    for (unsigned i=0;i<6000;i++) {
        CHECK(viv_queue_wake(&a)==VQ_OK);finish(&a,i%2?1:64);
        CHECK(a.view.phase==VQ_PARKED && a.view.retired==v.retired && !a.view.pending);
    }
    CHECK(a.view.active_packets==0 && a.view.active_read_bytes==0 && a.view.idle_polls==6000);
    /* Address-first publication alone remains a WAIT; the padding is ignored. */
    put(52,BASE+128);CHECK(viv_queue_wake(&a)==VQ_OK);finish(&a,1);
    CHECK(a.view.phase==VQ_PARKED && a.view.retired==5);
    /* Publish header last: new independently encoded event+tail+WAIT chain. */
    put(128,0x08010e01);put(132,0x40);put(136,0x08050100);
    put(160,0x380000c8);put(168,0x40000002);put(172,BASE+160);
    put(48,0x40000006);
    CHECK(viv_queue_wake(&a)==VQ_OK);finish(&a,64);
    CHECK(a.view.phase==VQ_PARKED && a.view.pc==BASE+160 && a.view.pending==1 && a.view.barrier_epoch==2);
    /* Same slot coalesces at another genuine drained boundary. */
    put(256,0x08010e01);put(260,0x40);put(264,0x08050100);
    put(288,0x380000c8);put(296,0x40000002);put(300,BASE+288);
    put(164,BASE+256);put(160,0x40000006);
    CHECK(viv_queue_wake(&a)==VQ_OK);finish(&a,1);
    CHECK(a.view.pending==1 && a.view.boundaries==3);
    CHECK(viv_queue_enable(&a,0)==VQ_OK && !a.view.irq);
    CHECK(viv_queue_enable(&a,1)==VQ_OK && a.view.irq);
}
static void rejects(void)
{
    const unsigned offsets[]={0,16,24,28,56};
    const uint32_t values[]={0xf8000000,0x08010e06,0x08040100,1,0x40000000};
    for (unsigned i=0;i<5;i++) {
        VivQueue q;fixture();put(offsets[i],values[i]);init(&q);finish(&q,64);
        CHECK(q.view.phase==VQ_FAULT && !q.view.pending && !q.view.irq && !q.view.staged);
        if (i==1) { CHECK(q.view.fault_hdr==0x08010e06 && q.view.fault_pc==BASE+16); }
        if (i==3) { CHECK(q.view.barrier_epoch==0 && q.view.fault_pc==BASE+24); }
    }
    VivQueue q;fixture();put(16,0x08010e01);put(20,0x60);init(&q);finish(&q,1);
    CHECK(q.view.phase==VQ_FAULT && q.view.fault_pc==BASE+16 && q.view.fault_hdr==0x08010e01 && q.view.fault_arg==0x60);
    fixture();put(24,0x380000c8);put(32,0x40000002);put(36,BASE+24);init(&q);finish(&q,1);
    CHECK(q.view.phase==VQ_FAULT && !q.view.pending); /* pixel event without tail */
    fixture();put(0,0x40000002);put(4,BASE);init(&q);finish(&q,64);
    CHECK(q.view.phase==VQ_FAULT && q.view.fault==VQ_EXHAUSTED && !q.view.pending);
    /* Verify galcore sync/flush/FE-event packets retire cleanly without faulting. */
    memset(ram,0,sizeof ram);
    put(0,0x4000000a);put(4,BASE+16); /* LINK 10x8=80B */
    put(16,0x08010e04);put(20,0x1f);  /* LOAD_STATE 0x3810 AQFlush */
    put(24,0x08010e00);put(28,0x01);  /* LOAD_STATE 0x3800 PipeSelect */
    put(32,0x08010e02);put(36,0x701); /* LOAD_STATE 0x3808 Semaphore */
    put(40,0x48000000);put(44,0x701); /* STALL */
    put(48,0x18000000);put(52,0);     /* NOP */
    put(56,0x38000004);put(60,0);     /* inline WAIT delay=4 */
    put(64,0x08010e01);put(68,0x25);  /* FE event id=5 (0x20|5), no 5-zero tail */
    put(72,0x380000c8);put(80,0x40000002);put(84,BASE+72); /* park WAIT+LINK */
    init(&q);finish(&q,64);
    CHECK(q.view.phase==VQ_PARKED && q.view.pc==BASE+72 && q.view.pending==(1u<<5) && q.view.fault==0);
}
static void lifecycle(void)
{
    VivQueue q,other;fixture();init(&q);init(&other);
    CHECK(viv_queue_run(&q,1)==VQ_OK);VivQueueRequest r;
    CHECK(viv_queue_request(&q,&r)==VQ_OK);CHECK(viv_queue_claim(&other,r.token)==VQ_STALE);
    CHECK(viv_queue_complete(&q,r.token,VQ_READ_OK,ram,8)==VQ_BUSY);
    CHECK(viv_queue_claim(&q,r.token)==VQ_OK);
    CHECK(viv_queue_claim(&q,r.token)==VQ_BUSY);
    CHECK(viv_queue_complete(&q,r.token,VQ_READ_OK,ram,7)==VQ_ARGUMENT && q.view.borrowed);
    CHECK(viv_queue_complete(&q,r.token,VQ_READ_OK,q.packet,8)==VQ_ARGUMENT && q.view.borrowed);
    CHECK(viv_queue_reset(&q)==VQ_OK && q.view.phase==VQ_RESET_DRAIN);
    CHECK(viv_queue_start(&q,BASE,2)==VQ_BUSY);
    VivQueueToken bad=r.token;++bad.epoch;
    CHECK(viv_queue_complete(&q,bad,VQ_READ_OK,ram,8)==VQ_STALE && q.view.borrowed);
    CHECK(viv_queue_close(&q)==VQ_OK && q.view.phase==VQ_CLOSE_DRAIN);
    CHECK(viv_queue_complete(&q,r.token,VQ_READ_OK,ram,8)==VQ_DROPPED && !q.view.borrowed && q.view.phase==VQ_CLOSED);
    CHECK(viv_queue_complete(&q,r.token,VQ_READ_OK,ram,8)==VQ_BUSY);
    CHECK(viv_queue_close(&q)==VQ_OK);
    CHECK(viv_queue_snapshot(&q,(VivQueueSnapshot *)&q)==VQ_ARGUMENT);
    init(&q);CHECK(viv_queue_run(&q,1)==VQ_OK);CHECK(viv_queue_request(&q,&r)==VQ_OK);
    CHECK(viv_queue_claim(&q,r.token)==VQ_OK);
    CHECK(viv_queue_complete(&q,r.token,VQ_READ_FAULT,NULL,0)==VQ_IO);
    CHECK(q.view.phase==VQ_FAULT && !q.view.pending);
    CHECK(other.view.phase==VQ_FETCH && other.view.retired==0);
}
static void span_and_publication(void)
{
    VivQueue q={0};VivQueueConfig c={.cookie=next_cookie++,.span_count=2,
        .spans={{BASE,8},{BASE+9,sizeof ram-9}}};
    CHECK(viv_queue_init(&q,&c)==VQ_OK);CHECK(viv_queue_start(&q,BASE,2)==VQ_RANGE);
    memset(&q,0,sizeof q);c.spans[1].base=BASE+8;c.spans[1].length=sizeof ram-8;
    CHECK(viv_queue_init(&q,&c)==VQ_OK);CHECK(viv_queue_start(&q,BASE,2)==VQ_OK);
    fixture();finish(&q,1);CHECK(q.view.phase==VQ_PARKED);
    /* Recheck catches a header published after the backlink read. */
    CHECK(viv_queue_wake(&q)==VQ_OK);
    while (!(q.read_kind==2 && q.view.phase==VQ_FETCH)) { CHECK(service(&q,1)); }
    put(48,0xf8000000);finish(&q,1);
    CHECK(q.view.phase==VQ_FAULT && q.view.fault_pc==BASE+48);
    /* Preserve old legitimately pending event; no new boundary was earned. */
    CHECK(q.view.boundaries==1);
    fixture();init(&q);finish(&q,1);uint64_t retired=q.view.retired;
    CHECK(viv_queue_wake(&q)==VQ_OK);
    while (!(q.read_kind==2 && q.view.phase==VQ_FETCH)) { CHECK(service(&q,1)); }
    put(52,BASE+128);finish(&q,1); /* address-only publication mid-observation */
    CHECK(q.view.phase==VQ_PARKED && q.view.retired==retired && q.view.boundaries==1);
    fixture();init(&q);put(0,0x40000006);put(4,BASE+4080);
    put(4080,0x08010e01);put(4084,0x40);put(4088,0x08050100);
    put(4112,0x380000c8);put(4120,0x40000002);put(4124,BASE+4112);
    finish(&q,64);CHECK(q.view.phase==VQ_PARKED && q.view.pending==1);
}
static void admission(void)
{
    VivQueue q={0};VivQueueConfig c={.cookie=7,.span_count=1,.spans={{BASE,sizeof ram}}};
    CHECK(viv_queue_init(&q,&c)==VQ_OK);
    CHECK(viv_queue_init(&q,&c)==VQ_BUSY);
    CHECK(viv_queue_start(&q,BASE+1,2)==VQ_RANGE);
    CHECK(viv_queue_start(&q,BASE,0)==VQ_RANGE);
    CHECK(viv_queue_run(&q,0)==VQ_ARGUMENT && viv_queue_run(&q,65)==VQ_ARGUMENT);
    CHECK(viv_queue_close(&q)==VQ_OK);
    CHECK(viv_queue_init(&q,&c)==VQ_BUSY);
    c.cookie=8;CHECK(viv_queue_init(&q,&c)==VQ_OK);
    CHECK(viv_queue_close(&q)==VQ_OK);c.cookie=9;c.spans[0].length=UINT64_MAX;
    CHECK(viv_queue_init(&q,&c)==VQ_RANGE && q.view.phase==VQ_CLOSED);
    c.spans[0].length=8;c.span_count=2;c.spans[1]=(VivQueueSpan){BASE+7,8};
    CHECK(viv_queue_init(&q,&c)==VQ_RANGE);
}
int main(void)
{
    captured_and_poll();rejects();lifecycle();span_and_publication();admission();
    printf("vivante_queue core: %u checks PASS\n",checks);return 0;
}
