/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "vip_startup.h"
#include <string.h>
static int same(VipToken a, VipToken b)
{ return a.serial && a.serial == b.serial && a.generation == b.generation; }
static enum VipResult fail(VipStartup *s, enum VipResult r)
{ s->failed = 1; return r; }
static int count(VipStartup *s, uint64_t *v)
{ if (*v == UINT64_MAX) { s->failed = 1; return 0; } ++*v; return 1; }
static int later(VipStartup *s, uint64_t now, uint64_t delta, uint64_t *due)
{ if (now > UINT64_MAX - delta) { s->failed = 1; return 0; } *due = now + delta; return 1; }
void vip_startup_init(VipStartup *s) { memset(s, 0, sizeof(*s)); }
void vip_startup_init_policy(VipStartup *s, bool idle_poll_250ms)
{ vip_startup_init(s); s->idle_poll_250ms = idle_poll_250ms; }
static uint64_t poll_ticks(const VipStartup *s)
{ return s->idle_poll_250ms ? VIP_STARTUP_FAST_POLL_TICKS : VIP_STARTUP_POLL_TICKS; }
enum VipResult vip_startup_reset(VipStartup *s, const VipTransport *t)
{
    s->generation = t->generation;
    s->ready_pending = s->hb_pending = s->pulse = s->enabled = 0;
    s->ready_token = s->hb_token = (VipToken){0, 0};
    s->idle_due = s->ack_due = s->pulse_end = s->hb_next = 0;
    if (!count(s, &s->resets) || s->failed) { return VIP_FAILED; }
    if (!t->reset_low) {
        if (!later(s, t->now, poll_ticks(s), &s->idle_due) ||
            !later(s, t->now, VIP_STARTUP_HB_TICKS, &s->hb_next)) {
            return VIP_TIME_RANGE;
        }
        s->enabled = 1;
    }
    return VIP_OK;
}
void vip_startup_selected(VipStartup *s)
{ s->pulse = 0; s->pulse_end = 0; }
static enum VipResult check(VipStartup *s, const VipTransport *t)
{
    if (s->failed || t->failure != VIP_FAILURE_NONE) { return VIP_FAILED; }
    if (s->generation != t->generation) { return VIP_STALE; }
    if (!s->enabled || t->reset_low) { return VIP_HELD_RESET; }
    return VIP_OK;
}
/* Strict raw IDs, not a masked-ID universal responder. */
static unsigned admission(const VipData *d)
{
    if (d->id == 0x0002 && d->length == 0) { return 1; } /* HELLO: ACK only */
    if ((d->id == 0x004a || d->id == 0x004b) && d->length == 1) { return 1; }
    if (d->id == 0x005b && d->length == 1 &&
        (d->payload[0] == 1 || d->payload[0] == 2 || d->payload[0] == 0xff)) {
        return 1; /* Report receipt only, never navigation/GPIO success. */
    }
    if (d->id == 0x0144 && d->length == 1 && d->payload[0] == 1) { return 2; }
    if (d->id == 0x0030 && d->length == 0) { return 3; }
    return 0;
}
enum VipResult vip_startup_complete(VipStartup *s, VipTransport *t,
                                     const VipCompletion *c)
{
    unsigned which;
    enum VipResult r = check(s, t);
    if (r == VIP_FAILED && t->failure && !s->failed) { return VIP_OK; }
    if (r != VIP_OK) { return r; }
    if (c->transaction.generation != t->generation ||
        c->transaction.serial != t->transaction.serial || t->active) {
        return VIP_STALE;
    }
    vip_startup_selected(s);
    if (c->delivered.serial) {
        if (same(c->delivered, s->ready_token)) { s->ready_token = (VipToken){0,0}; }
        if (same(c->delivered, s->hb_token)) { s->hb_token = (VipToken){0,0}; }
        if (!count(s, &s->delivered)) { return VIP_FAILED; }
    }
    /* Explicit ACK-drain edges strictly inside the ORIGINAL core deadline. */
    s->ack_due = 0;
    if (t->awaiting && t->peer_deadline > t->now &&
        t->peer_deadline - t->now > VIP_STARTUP_ACK_POLL_TICKS) {
        if (!later(s, t->now, VIP_STARTUP_ACK_POLL_TICKS, &s->ack_due)) {
            return VIP_TIME_RANGE;
        }
    }
    if (c->status != VIP_RX_DATA) { return VIP_OK; }
    which = admission(&c->data);
    if (!which) {
        if (!count(s, &s->unsupported)) { return VIP_FAILED; }
        return vip_transport_reply_synthetic(t, c->transaction, VIP_IDLE);
    }
    if (s->accepted == UINT64_MAX) { return fail(s, VIP_TOKEN_EXHAUSTED); }
    /* Fixed coalesced pending slots reserve the semantic obligation BEFORE ACK.
     * A duplicate READY while its identical response is outstanding is idempotent.
     * HB requests coalesce; no immediate feedback response to each request. */
    r = vip_transport_reply_synthetic(t, c->transaction, VIP_ACK);
    if (r == VIP_BUSY) { return count(s, &s->busy) ? VIP_OK : VIP_FAILED; }
    if (r != VIP_OK) { return fail(s, r); }
    ++s->accepted;
    if (which == 2 && !s->ready_token.serial) { s->ready_pending = 1; }
    if (which == 3) { s->hb_pending = 1; }
    return VIP_OK;
}
static enum VipResult enqueue(VipStartup *s, VipTransport *t, int hb)
{
    VipData d = {0}; VipToken token; enum VipResult r;
    if (s->queued == UINT64_MAX || (hb && s->heartbeats == UINT64_MAX)) {
        return fail(s, VIP_TOKEN_EXHAUSTED);
    }
    d.id = hb ? 0x0031 : 0x0144;
    d.length = hb ? 0 : 1; d.payload[0] = hb ? 0 : 1;
    r = vip_transport_queue_synthetic(t, t->generation, &d, &token);
    if (r == VIP_QUEUE_FULL) { return VIP_OK; } /* obligation retained */
    if (r != VIP_OK) { return fail(s, r); }
    ++s->queued;
    if (hb) {
        ++s->heartbeats; s->hb_pending = 0; s->hb_token = token;
    } else { s->ready_pending = 0; s->ready_token = token; }
    return VIP_OK;
}
enum VipResult vip_startup_service(VipStartup *s, VipTransport *t)
{
    enum VipResult r = check(s, t);
    int idle, ack, ended;
    if (r == VIP_HELD_RESET || (r == VIP_FAILED && t->failure && !s->failed)) { return VIP_OK; }
    if (r != VIP_OK) { return r; }
    ended = s->pulse && t->now >= s->pulse_end;
    if (ended) { vip_startup_selected(s); }
    if (!t->awaiting) { s->ack_due = 0; }
    idle = s->idle_due && t->now >= s->idle_due;
    ack = s->ack_due && t->now >= s->ack_due;
    if (ended && (idle || ack)) {
        /* A late callback must publish HIGH before another LOW. Preserve one
         * real rearm tick; never collapse an expired and new pulse to LOW. */
        if (idle && !later(s, t->now, VIP_REARM_TICKS, &s->idle_due)) {
            return VIP_TIME_RANGE;
        }
        if (ack) {
            s->ack_due = 0;
            if (t->peer_deadline > t->now &&
                t->peer_deadline - t->now > VIP_REARM_TICKS &&
                !later(s, t->now, VIP_REARM_TICKS, &s->ack_due)) {
                return VIP_TIME_RANGE;
            }
        }
        idle = ack = 0;
    }
    if (idle || ack) {
        /* Receipt-time reschedule, one opportunity only, never catch up a burst. */
        if (idle && !later(s, t->now, poll_ticks(s), &s->idle_due)) {
            return VIP_TIME_RANGE;
        }
        s->ack_due = 0;
        if (t->awaiting && t->peer_deadline > t->now &&
            t->peer_deadline - t->now > VIP_STARTUP_ACK_POLL_TICKS &&
            !later(s, t->now, VIP_STARTUP_ACK_POLL_TICKS, &s->ack_due)) {
            return VIP_TIME_RANGE;
        }
        if (!t->active && t->notify_high && !s->pulse) {
            if (!later(s, t->now, VIP_STARTUP_PULSE_TICKS, &s->pulse_end) ||
                !count(s, ack ? &s->ack_polls : &s->polls)) { return VIP_FAILED; }
            s->pulse = 1;
        }
    }
    if (t->active) { return VIP_OK; }
    if (s->ready_pending && !s->ready_token.serial) {
        r = enqueue(s, t, 0); if (r != VIP_OK) { return r; }
    }
    if (s->hb_pending && !s->hb_token.serial && t->now >= s->hb_next) {
        /* Precheck time before creating a queue obligation. */
        uint64_t next;
        if (!later(s, t->now, VIP_STARTUP_HB_TICKS, &next)) { return VIP_TIME_RANGE; }
        r = enqueue(s, t, 1); if (r != VIP_OK) { return r; }
        if (!s->hb_pending) { s->hb_next = next; }
    }
    return VIP_OK;
}
int vip_startup_deadline(const VipStartup *s, const VipTransport *t, uint64_t *due)
{
    uint64_t d;
    if (!s->enabled || s->failed || t->reset_low || t->failure) { return 0; }
    d = s->idle_due;
#define EARLIER(x) do { if ((x) && (!d || (x) < d)) { d = (x); } } while (0)
    EARLIER(s->ack_due); EARLIER(s->pulse_end);
    /* Full queue/active transaction is retried on transport progress, not a
     * past-due timer loop. */
    if (s->hb_pending && !s->hb_token.serial && !t->active &&
        t->count < VIP_QUEUE_CAPACITY && s->hb_next > t->now) { EARLIER(s->hb_next); }
#undef EARLIER
    if (!d) { return 0; } *due = d; return 1;
}
int vip_startup_notify_high(const VipStartup *s, const VipTransport *t)
{ return t->reset_low || (t->notify_high && !s->pulse); }
