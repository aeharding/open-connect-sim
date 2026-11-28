/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_VIP_STARTUP_QEMU_H
#define CMU_VIP_STARTUP_QEMU_H

#include "hw/core/qdev.h"
#include "qapi/error.h"
#include "vip_startup.h"

#define TYPE_CMU_VIP_STARTUP "cmu-vip-startup-lab-v1"
#define CMU_VIP_STARTUP_PROFILE "cmu-vip-startup-lab-v1"
#define CMU_VIP_STARTUP_GPIO_PROFILE "cmu-input-gpio-hold-last-synthetic-v1"
#define CMU_VIP_STARTUP_RESET_INPUT "peer-reset"
#define CMU_VIP_STARTUP_NOTIFY_OUTPUT "notify"

typedef enum CmuVipStartupFault {
    CMU_VIP_STARTUP_FAULT_NONE, CMU_VIP_STARTUP_FAULT_TIME, CMU_VIP_STARTUP_FAULT_SCHEDULE,
    CMU_VIP_STARTUP_FAULT_CORE, CMU_VIP_STARTUP_FAULT_REENTRY, CMU_VIP_STARTUP_FAULT_COUNTER,
    CMU_VIP_STARTUP_FAULT_OWNER
} CmuVipStartupFault;

typedef struct CmuVipStartupObservation {
    CmuVipStartupFault fault;
    enum VipResult last_result;
    enum VipFailure delivery_failure;
    uint64_t generation, now, shifted_bytes, completions, late_timers;
    VipStartup startup; /* bounded semantic counters/state, not guest acceptance */
    uint64_t witnesses, suppressed_witnesses;
    VipToken failed_identity;
    VipCompletion last_completion;
    bool completion_valid, connected, closing, closed, lifetime_released;
    bool cs_high, reset_high, notify_high, transaction_active;
    uint8_t queued, attempts, awaiting;
} CmuVipStartupObservation;

/* Default absent; instantiate only in the selected startup lab machine.
 * Default raw GPIO4_7 HIGH asserts/LOW releases (unchanged v1/v2).
 * Optional pre-realize bool "raw-reset-active-low"=true reverses raw mapping:
 * HIGH releases/LOW asserts. Both are explicit virtual lab policies.
 * Optional pre-realize bool "fixed-20-byte-records"=true admits each20 real
 * byte callbacks as a lab record while actual CS may stayLOW. Defaultfalse
 * retains strict real-CS-rising commit. No physical VIP framing claim.
 * Optional pre-realize bool "idle-poll-250ms" selects only idle/bootstrap
 * opportunities at250ms; defaultfalse retains1s. Heartbeat stays1s, ACKpoll10ms,
 * pulse1ms, and transport deadlines/attempts stay unchanged. This fixed lab
 * cadence is not measured physical timing or a proven startup-latency remedy.
 * No physical polarity, vehicle data, application callback or READY guarantee.
 * Shared QEMU source only; no board registration/build is supplied here.
 * Caller creates this exact QOM type, sets "startup-profile" to the exact
 * CMU_VIP_STARTUP_PROFILE, and realizes it on the mapped ECSPI2 SSI bus, CS index0.
 * Then bind only the real mapped GPIO2/GPIO4 controllers. This function checks
 * addresses and vacant outputs, connects GPIO2_26 CS, GPIO4_7 reset, and notify
 * to GPIO2_10. It never connects a GIC line or ECSPI hardware-CS output.
 * GPIO2_10 input exclusivity is a board admission responsibility.
 *
 * All APIs: BQL/main-loop serialized; no coroutine, polling or yield in a call.
 * Caller retains its own DeviceState reference until explicit close/release.
 * Realize additionally pins the owner until release_lifetime; abandoning close
 * leaks safely instead of freeing storage behind connected GPIO/SSI callbacks.
 */
bool cmu_vip_startup_bind_gpio(DeviceState *dev, DeviceState *gpio2,
                            DeviceState *gpio4, Error **errp);
/* Internal release-level action (high=released); raw mapping is a separate property.
 * Explicit pin action; preserves SSI CS cache. A reset request during
 * a guarded callback is deferred. Conflicting deferred levels fault/hold reset.
 * No implicit transaction after reset release while CS stays low. */
enum VipResult cmu_vip_startup_peer_reset(DeviceState *dev, bool high);
bool cmu_vip_startup_observe(DeviceState *dev, CmuVipStartupObservation *out);
/* Terminal close must be retried by the owner outside ALL callbacks if it
 * returns false for an active callback. Only matching owned GPIO connections
 * are removed. False preserves resources needed for safe retry/inspection.
 * Close never unrealizes a controller. Released lifetime cannot be reopened. */
bool cmu_vip_startup_close(DeviceState *dev, Error **errp);
/* Final release transfers the retained containing-SoC reference to the board;
 * *controller_pin must initially be NULL. Keep that reference until all of the
 * controller/clock lifetimes are safely ended; this adapter destroys none. */
bool cmu_vip_startup_release_lifetime(DeviceState *dev, DeviceState **controller_pin,
                                  Error **errp);
#endif
