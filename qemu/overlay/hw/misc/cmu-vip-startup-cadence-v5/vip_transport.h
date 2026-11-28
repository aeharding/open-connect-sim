/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original bounded synthetic peer; no OEM payloads. See vip_transport.md. */
#ifndef CMU_VIP_TRANSPORT_H
#define CMU_VIP_TRANSPORT_H

#include <stdint.h>

#define VIP_TRANSPORT_PROFILE "vip-iuc20-strict-synthetic-v1"
#define VIP_LINE_PROFILE "cmu150-na324-input-strict-synthetic-v1"
#define VIP_FRAME_BYTES 20u
#define VIP_PAYLOAD_BYTES 16u
#define VIP_QUEUE_CAPACITY 8u
#define VIP_FRAME_TICKS UINT64_C(100000)
#define VIP_ACK_TICKS UINT64_C(100000)
#define VIP_REARM_TICKS UINT64_C(1)

typedef struct VipToken { uint64_t generation, serial; } VipToken;

enum VipResult {
    VIP_OK, VIP_BAD_ARGUMENT, VIP_STALE, VIP_HELD_RESET, VIP_BUSY,
    VIP_QUEUE_FULL, VIP_TIME_RANGE, VIP_TOKEN_EXHAUSTED, VIP_UNSUPPORTED,
    VIP_FAILED
};
enum VipFrameKind { VIP_IDLE, VIP_DATA, VIP_ACK, VIP_NCK };
enum VipRxStatus {
    VIP_RX_IDLE, VIP_RX_DATA, VIP_RX_ACK, VIP_RX_NCK,
    VIP_RX_BAD_LENGTH, VIP_RX_BAD_CHECKSUM, VIP_RX_BAD_CONTROL,
    VIP_RX_SHORT, VIP_RX_LONG, VIP_RX_ABORTED
};
enum VipFailure { VIP_FAILURE_NONE, VIP_FAILURE_NCK, VIP_FAILURE_ACK_TIMEOUT };
enum VipDeadlineKind { VIP_DEADLINE_NONE, VIP_DEADLINE_ACK, VIP_DEADLINE_REARM };

typedef struct VipData {
    uint16_t id;
    uint8_t length, payload[VIP_PAYLOAD_BYTES];
} VipData;
typedef struct VipQueueEntry {
    VipToken identity;
    uint8_t bytes[VIP_FRAME_BYTES];
} VipQueueEntry;
typedef struct VipCompletion {
    enum VipRxStatus status;
    VipToken transaction, delivered;
    VipData data; /* Defined only for VIP_RX_DATA. No semantic admission. */
    uint8_t shifted_kind;
} VipCompletion;

/* Caller-owned storage; members are read-only observations after init, not a
 * serialization ABI. Only these API calls may mutate a live instance.
 * Serialized calls only. No copying/re-init of a live instance with tokens.
 * Valid input/output objects must not overlap this instance or each other. */
typedef struct VipTransport {
    uint64_t now, generation, serial;
    VipQueueEntry queue[VIP_QUEUE_CAPACITY];
    uint8_t head, count, attempts, awaiting;
    uint8_t rx[VIP_FRAME_BYTES], tx[VIP_FRAME_BYTES];
    uint8_t position, overflow, active, aborted, tx_kind;
    uint8_t reset_low, notify_high, control_kind, decision;
    VipToken transaction, selected, prior_awaiting, control, decision_token;
    uint64_t frame_deadline, peer_deadline;
    uint8_t frame_armed;
    enum VipDeadlineKind peer_kind;
    enum VipFailure failure;
    VipToken failed_identity;
} VipTransport;

/* Init starts released, notification high, no readiness/capabilities. Reset
 * preserves virtual time and serial history, advances generation, clears work.
 * reset_line uses the named synthetic active-low assumption only. */
enum VipResult vip_transport_init(VipTransport *s);
enum VipResult vip_transport_reset_line(VipTransport *s, uint64_t generation,
                                        uint8_t high);

/* through=0 expires deadlines strictly before tick, permitting external events
 * at tick; through=1 also expires deadlines at tick. At most three deadlines
 * fire per call. No implicit wall time or callback. Errors preserve all state. */
enum VipResult vip_transport_advance(VipTransport *s, uint64_t generation,
                                     uint64_t tick, uint8_t through);

/* Explicit harness data only, never an automatic startup responder. Reserved
 * control/empty IDs refuse; all other 16 ID bits survive. Output is local only. */
enum VipResult vip_transport_queue_synthetic(VipTransport *s, uint64_t generation,
                                             const VipData *data, VipToken *out);
enum VipResult vip_transport_cs_assert(VipTransport *s, uint64_t generation,
                                       VipToken *out);
enum VipResult vip_transport_shift(VipTransport *s, VipToken transaction,
                                   uint8_t mosi, uint8_t *miso);
enum VipResult vip_transport_cs_deassert(VipTransport *s, VipToken transaction,
                                         VipCompletion *out);

/* Explicit synthetic admission/corruption decision, not an OEM responder.
 * ACK only for completed valid ordinary data; NCK for valid data or bad data
 * length/checksum. IDLE consumes the decision with no reply. Decision expires
 * on next CS assertion/reset. One control slot; conflict refuses atomically. */
enum VipResult vip_transport_reply_synthetic(VipTransport *s, VipToken received,
                                             enum VipFrameKind kind);

/* Failure stays latched with its queue head, blocking data until reset or this
 * explicit failed-work discard. Discard is not successful delivery. */
enum VipResult vip_transport_discard_failed(VipTransport *s, VipToken identity);

#endif
