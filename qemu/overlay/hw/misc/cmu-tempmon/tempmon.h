/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original i.MX6 TEMPMON model. See tempmon.md for virtual timing/policy. */
#ifndef CMU_TEMPMON_H
#define CMU_TEMPMON_H
#include <stdbool.h>
#include <stdint.h>

#define TEMPMON_POWER_DOWN UINT32_C(1)
#define TEMPMON_MEASURE UINT32_C(2)
#define TEMPMON_FINISHED UINT32_C(4)
#define TEMPMON_COUNT_MASK UINT32_C(0x000fff00)
#define TEMPMON_ALARM_MASK UINT32_C(0xfff00000)
#define TEMPMON_IRQ UINT32_C(0x20000000)
#define TEMPMON_CONVERSION_NS UINT64_C(20000)
#define TEMPMON_RTC_HZ UINT64_C(32768)

enum TempmonPhase { TEMPMON_IDLE, TEMPMON_CONVERT, TEMPMON_REPEAT };
typedef struct Tempmon {
    uint32_t control, frequency;
    uint16_t input_count, sampled_count;
    bool gates_ready, alarm;
    enum TempmonPhase phase;
    uint64_t now, due, completed;
} Tempmon;

/* Caller owns and serializes state. Times are virtual ns, monotonic and at most
 * INT64_MAX - 2 seconds. False leaves state/output unchanged. No allocations,
 * callbacks, guest memory or implicit read-side time advancement. */
bool tempmon_init(Tempmon *s, uint16_t raw_count, uint64_t now);
bool tempmon_reset(Tempmon *s, uint64_t now);
bool tempmon_set_input(Tempmon *s, uint16_t raw_count);
bool tempmon_set_gates(Tempmon *s, bool ready, uint64_t now);
bool tempmon_advance(Tempmon *s, uint64_t now);
/* Offsets relative to ANATOP: 0x180..19c, aligned four-byte registers only. */
bool tempmon_read(const Tempmon *s, uint32_t offset, uint32_t *value);
bool tempmon_write(Tempmon *s, uint32_t offset, uint32_t value, uint64_t now);
void tempmon_ack_alarm(Tempmon *s);
/* Explicit virtual calibration utility, no fuse/OCOTP side effects. Inverse
 * linear curve, nearest count, ties away from zero; out-of-range is refused. */
bool tempmon_count_from_mc(uint16_t room_count, uint16_t hot_count,
                           int32_t hot_mc, int32_t temperature_mc,
                           uint16_t *count);
#endif
