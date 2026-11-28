/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_VIP_STARTUP_H
#define CMU_VIP_STARTUP_H
#include "vip_transport.h"
#include <stdbool.h>
/* Explicit lab timings in microsecond virtual ticks; not measured VIP timing. */
#define VIP_STARTUP_POLL_TICKS UINT64_C(1000000)
#define VIP_STARTUP_FAST_POLL_TICKS UINT64_C(250000)
#define VIP_STARTUP_ACK_POLL_TICKS UINT64_C(10000)
#define VIP_STARTUP_PULSE_TICKS UINT64_C(1000)
#define VIP_STARTUP_HB_TICKS UINT64_C(1000000)
typedef struct VipStartup {
    uint64_t generation, idle_due, ack_due, pulse_end, hb_next;
    uint64_t accepted, unsupported, busy, queued, delivered, polls, ack_polls;
    uint64_t heartbeats, resets;
    VipToken ready_token, hb_token;
    uint8_t ready_pending, hb_pending, pulse, enabled, failed;
    bool idle_poll_250ms; /* fixed initialization policy, preserved by reset */
} VipStartup;
void vip_startup_init(VipStartup *s);
/* Select only before first reset/use; default init remains exactly the 1s policy. */
void vip_startup_init_policy(VipStartup *s, bool idle_poll_250ms);
/* Called after each transport reset/release. Retains cumulative counters. */
enum VipResult vip_startup_reset(VipStartup *s, const VipTransport *t);
/* Completed transport frames only. No direct application callback or IRQ. */
enum VipResult vip_startup_complete(VipStartup *s, VipTransport *t,
                                     const VipCompletion *c);
/* Cancel poll pulse at actual CS assertion, never manufacture a transaction. */
void vip_startup_selected(VipStartup *s);
/* Transport time must already have advanced. Late periodic work coalesces. */
enum VipResult vip_startup_service(VipStartup *s, VipTransport *t);
int vip_startup_deadline(const VipStartup *s, const VipTransport *t, uint64_t *due);
int vip_startup_notify_high(const VipStartup *s, const VipTransport *t);
#endif
