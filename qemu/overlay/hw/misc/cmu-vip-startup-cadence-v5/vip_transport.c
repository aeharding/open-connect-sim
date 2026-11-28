/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "vip_transport.h"

#include <string.h>

static int token_equal(VipToken a, VipToken b)
{
    return a.generation == b.generation && a.serial == b.serial;
}

static enum VipResult check(const VipTransport *s, uint64_t generation)
{
    if (s == NULL) { return VIP_BAD_ARGUMENT; }
    if (generation != s->generation) { return VIP_STALE; }
    return VIP_OK;
}

static enum VipResult new_token(VipTransport *s, VipToken *out)
{
    if (s->serial == UINT64_MAX) { return VIP_TOKEN_EXHAUSTED; }
    ++s->serial;
    out->generation = s->generation;
    out->serial = s->serial;
    return VIP_OK;
}

static uint8_t checksum(const uint8_t *bytes)
{
    unsigned i;
    uint8_t sum = 0;
    for (i = 0; i < VIP_FRAME_BYTES - 1u; ++i) {
        sum = (uint8_t)(sum + bytes[i]);
    }
    return sum;
}

static int work_pending(const VipTransport *s)
{
    return s->control_kind != VIP_IDLE ||
           (s->count != 0u && s->awaiting == 0u && s->failure == VIP_FAILURE_NONE);
}

static enum VipResult rearm(VipTransport *s)
{
    s->notify_high = 1;
    if (s->awaiting != 0u) { return VIP_OK; }
    s->peer_kind = VIP_DEADLINE_NONE;
    if (s->active == 0u && s->reset_low == 0u && work_pending(s)) {
        if (s->now > UINT64_MAX - VIP_REARM_TICKS) { return VIP_TIME_RANGE; }
        s->peer_kind = VIP_DEADLINE_REARM;
        s->peer_deadline = s->now + VIP_REARM_TICKS;
    }
    return VIP_OK;
}

static void fail_attempt(VipTransport *s, enum VipFailure reason)
{
    s->awaiting = 0;
    s->peer_kind = VIP_DEADLINE_NONE;
    s->notify_high = 1;
    if (s->attempts >= 2u) {
        s->failure = reason;
        s->failed_identity = s->queue[s->head].identity;
    }
}

static void pop_head(VipTransport *s)
{
    memset(&s->queue[s->head], 0, sizeof(s->queue[s->head]));
    s->head = (uint8_t)((s->head + 1u) % VIP_QUEUE_CAPACITY);
    --s->count;
    s->attempts = 0;
    s->awaiting = 0;
    s->peer_kind = VIP_DEADLINE_NONE;
}

enum VipResult vip_transport_init(VipTransport *s)
{
    if (s == NULL) { return VIP_BAD_ARGUMENT; }
    memset(s, 0, sizeof(*s));
    s->generation = 1;
    s->notify_high = 1;
    return VIP_OK;
}

enum VipResult vip_transport_reset_line(VipTransport *s, uint64_t generation,
                                        uint8_t high)
{
    enum VipResult r = check(s, generation);
    uint64_t now, serial;
    if (r != VIP_OK) { return r; }
    if (high > 1u) { return VIP_BAD_ARGUMENT; }
    if (high != 0u) { s->reset_low = 0; return VIP_OK; }
    if (s->reset_low != 0u) { return VIP_OK; }
    if (s->generation == UINT64_MAX) { return VIP_TOKEN_EXHAUSTED; }
    now = s->now;
    serial = s->serial;
    memset(s, 0, sizeof(*s));
    s->now = now;
    s->serial = serial;
    s->generation = generation + 1u;
    s->reset_low = 1;
    s->notify_high = 1;
    return VIP_OK;
}

enum VipResult vip_transport_advance(VipTransport *s, uint64_t generation,
                                     uint64_t tick, uint8_t through)
{
    enum VipResult r = check(s, generation);
    VipTransport next;
    unsigned budget;
    if (r != VIP_OK) { return r; }
    if (through > 1u) { return VIP_BAD_ARGUMENT; }
    if (tick < s->now) { return VIP_TIME_RANGE; }
    next = *s;
    /* No autonomous transactions: frame expiry plus ACK expiry plus rearm. */
    for (budget = 0; budget < 3u; ++budget) {
        uint64_t due;
        int frame;
        if (next.frame_armed == 0u && next.peer_kind == VIP_DEADLINE_NONE) { break; }
        frame = next.frame_armed != 0u &&
                (next.peer_kind == VIP_DEADLINE_NONE ||
                 next.frame_deadline <= next.peer_deadline);
        due = frame ? next.frame_deadline : next.peer_deadline;
        if (due > tick || (due == tick && through == 0u)) { break; }
        next.now = due;
        if (frame) {
            next.frame_armed = 0;
            next.aborted = 1;
        } else if (next.peer_kind == VIP_DEADLINE_ACK) {
            fail_attempt(&next, VIP_FAILURE_ACK_TIMEOUT);
            r = rearm(&next);
            if (r != VIP_OK) { return r; }
        } else {
            next.peer_kind = VIP_DEADLINE_NONE;
            if (next.active == 0u && next.reset_low == 0u && work_pending(&next)) {
                next.notify_high = 0;
            }
        }
    }
    next.now = tick;
    *s = next;
    return VIP_OK;
}

enum VipResult vip_transport_queue_synthetic(VipTransport *s, uint64_t generation,
                                             const VipData *data, VipToken *out)
{
    VipTransport next;
    VipQueueEntry *entry;
    VipToken identity;
    enum VipResult r = check(s, generation);
    if (r != VIP_OK) { return r; }
    if (data == NULL || out == NULL || data->length > VIP_PAYLOAD_BYTES) {
        return VIP_BAD_ARGUMENT;
    }
    if (data->id == 0u || data->id == 0x03c1u || data->id == 0x03c2u) {
        return VIP_UNSUPPORTED;
    }
    if (s->reset_low != 0u) { return VIP_HELD_RESET; }
    if (s->failure != VIP_FAILURE_NONE) { return VIP_FAILED; }
    if (s->count == VIP_QUEUE_CAPACITY) { return VIP_QUEUE_FULL; }
    next = *s;
    r = new_token(&next, &identity);
    if (r != VIP_OK) { return r; }
    entry = &next.queue[(next.head + next.count) % VIP_QUEUE_CAPACITY];
    memset(entry, 0, sizeof(*entry));
    entry->identity = identity;
    entry->bytes[0] = (uint8_t)data->id;
    entry->bytes[1] = (uint8_t)(data->id >> 8);
    entry->bytes[2] = data->length;
    memcpy(entry->bytes + 3, data->payload, data->length);
    entry->bytes[19] = checksum(entry->bytes);
    ++next.count;
    /* Additional work while low never fabricates an edge or resets a timer. */
    if (next.notify_high != 0u && next.peer_kind == VIP_DEADLINE_NONE) {
        r = rearm(&next);
        if (r != VIP_OK) { return r; }
    }
    *s = next;
    *out = identity;
    return VIP_OK;
}

enum VipResult vip_transport_cs_assert(VipTransport *s, uint64_t generation,
                                       VipToken *out)
{
    VipTransport next;
    enum VipResult r = check(s, generation);
    if (r != VIP_OK) { return r; }
    if (out == NULL) { return VIP_BAD_ARGUMENT; }
    if (s->reset_low != 0u) { return VIP_HELD_RESET; }
    if (s->active != 0u) { return VIP_BUSY; }
    if (s->now > UINT64_MAX - VIP_FRAME_TICKS) { return VIP_TIME_RANGE; }
    next = *s;
    r = new_token(&next, &next.transaction);
    if (r != VIP_OK) { return r; }
    memset(next.rx, 0, sizeof(next.rx));
    memset(next.tx, 0, sizeof(next.tx));
    memset(&next.selected, 0, sizeof(next.selected));
    memset(&next.prior_awaiting, 0, sizeof(next.prior_awaiting));
    next.decision = 0;
    next.active = 1;
    next.aborted = 0;
    next.overflow = 0;
    next.position = 0;
    next.frame_armed = 1;
    next.frame_deadline = next.now + VIP_FRAME_TICKS;
    next.tx_kind = VIP_IDLE;
    if (next.awaiting != 0u) {
        next.prior_awaiting = next.queue[next.head].identity;
    }
    if (next.control_kind != VIP_IDLE) {
        next.tx_kind = next.control_kind;
        next.selected = next.control;
        next.tx[0] = next.control_kind == VIP_ACK ? 0xc1u : 0xc2u;
        next.tx[1] = 3;
        /* Synthetic zero tail, deliberately not the ordinary data checksum. */
    } else if (next.count != 0u && next.awaiting == 0u &&
               next.failure == VIP_FAILURE_NONE) {
        next.tx_kind = VIP_DATA;
        next.selected = next.queue[next.head].identity;
        memcpy(next.tx, next.queue[next.head].bytes, VIP_FRAME_BYTES);
    }
    *s = next;
    *out = next.transaction;
    return VIP_OK;
}

enum VipResult vip_transport_shift(VipTransport *s, VipToken transaction,
                                   uint8_t mosi, uint8_t *miso)
{
    enum VipResult r = check(s, transaction.generation);
    if (r != VIP_OK) { return r; }
    if (miso == NULL) { return VIP_BAD_ARGUMENT; }
    if (s->active == 0u || !token_equal(transaction, s->transaction)) {
        return VIP_STALE;
    }
    if (s->aborted != 0u) { *miso = 0xffu; return VIP_OK; }
    if (s->position == VIP_FRAME_BYTES) {
        s->overflow = 1;
        *miso = 0xffu;
        return VIP_OK;
    }
    *miso = s->tx[s->position];
    s->rx[s->position] = mosi;
    ++s->position;
    return VIP_OK;
}

static enum VipRxStatus classify(const uint8_t *bytes)
{
    unsigned i;
    uint16_t id = (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
    if (id == 0u) { return VIP_RX_IDLE; }
    if (id == 0x03c1u || id == 0x03c2u) {
        for (i = 2; i < VIP_FRAME_BYTES; ++i) {
            if (bytes[i] != 0u) { return VIP_RX_BAD_CONTROL; }
        }
        return id == 0x03c1u ? VIP_RX_ACK : VIP_RX_NCK;
    }
    if (bytes[2] > VIP_PAYLOAD_BYTES) { return VIP_RX_BAD_LENGTH; }
    if (checksum(bytes) != bytes[19]) { return VIP_RX_BAD_CHECKSUM; }
    return VIP_RX_DATA;
}

enum VipResult vip_transport_cs_deassert(VipTransport *s, VipToken transaction,
                                         VipCompletion *out)
{
    VipTransport next;
    VipCompletion result;
    enum VipResult r = check(s, transaction.generation);
    if (r != VIP_OK) { return r; }
    if (out == NULL) { return VIP_BAD_ARGUMENT; }
    if (s->active == 0u || !token_equal(transaction, s->transaction)) { return VIP_STALE; }
    next = *s;
    memset(&result, 0, sizeof(result));
    result.transaction = transaction;
    result.shifted_kind = next.tx_kind;
    next.active = 0;
    next.frame_armed = 0;
    if (next.aborted != 0u) { result.status = VIP_RX_ABORTED; }
    else if (next.overflow != 0u) { result.status = VIP_RX_LONG; }
    else if (next.position != VIP_FRAME_BYTES) { result.status = VIP_RX_SHORT; }
    else {
        result.status = classify(next.rx);
        /* Only a prior AND still-outstanding identity can be acknowledged. */
        if (next.prior_awaiting.serial != 0u && next.awaiting != 0u &&
            next.count != 0u &&
            token_equal(next.prior_awaiting, next.queue[next.head].identity)) {
            if (result.status == VIP_RX_ACK) {
                result.delivered = next.prior_awaiting;
                pop_head(&next);
            } else if (result.status == VIP_RX_NCK) {
                fail_attempt(&next, VIP_FAILURE_NCK);
            }
        }
        if (next.tx_kind == VIP_ACK || next.tx_kind == VIP_NCK) {
            if (token_equal(next.selected, next.control)) { next.control_kind = VIP_IDLE; }
        } else if (next.tx_kind == VIP_DATA) {
            if (next.now > UINT64_MAX - VIP_ACK_TICKS) { return VIP_TIME_RANGE; }
            ++next.attempts;
            next.awaiting = 1;
            next.peer_kind = VIP_DEADLINE_ACK;
            next.peer_deadline = next.now + VIP_ACK_TICKS;
        }
        if (result.status == VIP_RX_DATA) {
            result.data.id = (uint16_t)((uint16_t)next.rx[0] |
                                      ((uint16_t)next.rx[1] << 8));
            result.data.length = next.rx[2];
            memcpy(result.data.payload, next.rx + 3, result.data.length);
            next.decision = 1;
        } else if (result.status == VIP_RX_BAD_CHECKSUM ||
                   result.status == VIP_RX_BAD_LENGTH) {
            next.decision = 2;
        }
        next.decision_token = transaction;
    }
    r = rearm(&next);
    if (r != VIP_OK) { return r; }
    *s = next;
    *out = result;
    return VIP_OK;
}

enum VipResult vip_transport_reply_synthetic(VipTransport *s, VipToken received,
                                             enum VipFrameKind kind)
{
    VipTransport next;
    enum VipResult r = check(s, received.generation);
    if (r != VIP_OK) { return r; }
    if (kind != VIP_IDLE && kind != VIP_ACK && kind != VIP_NCK) { return VIP_BAD_ARGUMENT; }
    if (s->active != 0u || s->decision == 0u ||
        !token_equal(received, s->decision_token)) { return VIP_STALE; }
    if (kind == VIP_ACK && s->decision != 1u) { return VIP_UNSUPPORTED; }
    if (kind != VIP_IDLE && s->control_kind != VIP_IDLE) { return VIP_BUSY; }
    next = *s;
    if (kind != VIP_IDLE) {
        r = new_token(&next, &next.control);
        if (r != VIP_OK) { return r; }
        next.control_kind = (uint8_t)kind;
        if (next.notify_high != 0u && next.peer_kind == VIP_DEADLINE_NONE) {
            r = rearm(&next);
            if (r != VIP_OK) { return r; }
        }
    }
    next.decision = 0;
    *s = next;
    return VIP_OK;
}

enum VipResult vip_transport_discard_failed(VipTransport *s, VipToken identity)
{
    VipTransport next;
    enum VipResult r = check(s, identity.generation);
    if (r != VIP_OK) { return r; }
    if (s->active != 0u) { return VIP_BUSY; }
    if (s->failure == VIP_FAILURE_NONE || !token_equal(identity, s->failed_identity)) {
        return VIP_STALE;
    }
    next = *s;
    next.failure = VIP_FAILURE_NONE;
    memset(&next.failed_identity, 0, sizeof(next.failed_identity));
    pop_head(&next);
    r = rearm(&next);
    if (r != VIP_OK) { return r; }
    *s = next;
    return VIP_OK;
}
