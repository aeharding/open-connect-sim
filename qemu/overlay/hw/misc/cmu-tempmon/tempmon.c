/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "tempmon.h"
#include <limits.h>
#include <string.h>

static bool time_ok(const Tempmon *s, uint64_t now)
{
    return now >= s->now && now <= (uint64_t)INT64_MAX - UINT64_C(2000000000);
}

static uint64_t interval(const Tempmon *s)
{
    return ((uint64_t)s->frequency * UINT64_C(1000000000) + TEMPMON_RTC_HZ - 1)
           / TEMPMON_RTC_HZ;
}

static bool enabled(const Tempmon *s)
{
    return s->gates_ready && !(s->control & TEMPMON_POWER_DOWN)
           && (s->control & TEMPMON_MEASURE);
}

static void start(Tempmon *s)
{
    s->control &= ~TEMPMON_FINISHED;
    s->sampled_count = s->input_count;
    s->phase = TEMPMON_CONVERT;
    s->due = s->now + TEMPMON_CONVERSION_NS;
}

static void cancel(Tempmon *s)
{
    if (s->phase == TEMPMON_CONVERT) {
        s->control &= ~TEMPMON_FINISHED;
    }
    s->phase = TEMPMON_IDLE;
    s->due = 0;
    /* Previously latched alarm/count are not completion of cancelled work. */
}

bool tempmon_init(Tempmon *s, uint16_t raw_count, uint64_t now)
{
    if (!s || raw_count > 4095 || now > (uint64_t)INT64_MAX - UINT64_C(2000000000)) {
        return false;
    }
    memset(s, 0, sizeof(*s));
    s->input_count = raw_count;
    s->now = now;
    s->control = TEMPMON_POWER_DOWN;
    s->frequency = 1;
    return true;
}

bool tempmon_reset(Tempmon *s, uint64_t now)
{
    if (!s || !time_ok(s, now)) {
        return false;
    }
    return tempmon_init(s, s->input_count, now);
}

bool tempmon_set_input(Tempmon *s, uint16_t raw_count)
{
    if (!s || raw_count > 4095) {
        return false;
    }
    s->input_count = raw_count;
    return true;
}

bool tempmon_advance(Tempmon *s, uint64_t now)
{
    if (!s || !time_ok(s, now)) {
        return false;
    }
    s->now = now;
    if (s->phase == TEMPMON_IDLE || now < s->due) {
        return true;
    }
    if (s->phase == TEMPMON_REPEAT) {
        start(s);
    } else {
        s->control = (s->control & ~TEMPMON_COUNT_MASK)
                     | ((uint32_t)s->sampled_count << 8) | TEMPMON_FINISHED;
        if (s->sampled_count < (s->control >> 20)) {
            s->alarm = true;
        }
        if (s->completed != UINT64_MAX) {
            ++s->completed; /* Diagnostic saturation, not an operation identity. */
        }
        if (s->frequency) {
            s->phase = TEMPMON_REPEAT;
            s->due = now + interval(s);
        } else {
            s->phase = TEMPMON_IDLE;
            s->due = 0;
        }
    }
    return true; /* At most ONE transition; late callbacks never catch up. */
}

bool tempmon_set_gates(Tempmon *s, bool ready, uint64_t now)
{
    bool was;
    if (!s || !time_ok(s, now)) {
        return false;
    }
    /* Losing a prerequisite cancels even a delayed, not-yet-delivered event.
     * No count/IRQ may be published by a later callback for that conversion. */
    was = enabled(s);
    s->now = now;
    s->gates_ready = ready;
    if (!enabled(s)) {
        cancel(s);
    } else if (!was) {
        start(s);
    }
    return true;
}

static bool offset_ok(uint32_t offset)
{
    return offset >= 0x180 && offset <= 0x19c && !(offset & 3);
}

bool tempmon_read(const Tempmon *s, uint32_t offset, uint32_t *value)
{
    if (!s || !value || !offset_ok(offset)) {
        return false;
    }
    *value = offset < 0x190 ? s->control : s->frequency;
    return true;
}

bool tempmon_write(Tempmon *s, uint32_t offset, uint32_t value, uint64_t now)
{
    uint32_t old, next, mask, alias;
    bool was;
    if (!s || !offset_ok(offset) || !time_ok(s, now)) {
        return false;
    }
    /* Do not manufacture overdue completions during a guest cancellation. */
    s->now = now;
    was = enabled(s);
    old = offset < 0x190 ? s->control : s->frequency;
    mask = offset < 0x190 ? TEMPMON_ALARM_MASK | TEMPMON_MEASURE | TEMPMON_POWER_DOWN
                          : UINT32_C(0xffff);
    value &= mask;
    alias = offset & 15;
    next = alias == 4 ? old | value : alias == 8 ? old & ~value
           : alias == 12 ? old ^ value : (old & ~mask) | value;
    if (offset < 0x190) {
        s->control = next;
        if (!enabled(s)) {
            cancel(s);
        } else if (!was) {
            start(s);
        }
    } else {
        s->frequency = next;
        if (s->phase == TEMPMON_REPEAT && next != old) {
            if (next) {
                s->due = now + interval(s);
            } else {
                s->phase = TEMPMON_IDLE;
                s->due = 0;
            }
        }
    }
    return true;
}

void tempmon_ack_alarm(Tempmon *s)
{
    if (s) {
        s->alarm = false;
    }
}

bool tempmon_count_from_mc(uint16_t room_count, uint16_t hot_count,
                           int32_t hot_mc, int32_t temperature_mc,
                           uint16_t *count)
{
    int64_t numerator, denominator, result;
    if (!count || room_count > 4095 || hot_count >= room_count || hot_mc <= 25000) {
        return false;
    }
    denominator = (int64_t)hot_mc - 25000;
    numerator = (int64_t)room_count * denominator
                - ((int64_t)temperature_mc - 25000) * (room_count - hot_count);
    if (numerator < 0 || numerator > 4095 * denominator) {
        return false;
    }
    /* Round the final nonnegative count, not its signed delta from room. */
    result = (numerator + denominator / 2) / denominator;
    *count = (uint16_t)result;
    return true;
}
