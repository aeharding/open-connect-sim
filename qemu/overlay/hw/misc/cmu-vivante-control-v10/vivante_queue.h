/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional virtual queue v1. Not a silicon/MMU/pixel implementation. */
#ifndef CMU_VIVANTE_QUEUE_H
#define CMU_VIVANTE_QUEUE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "vivante_packet.h"

#define VIV_QUEUE_PROFILE "functional-virtual-gpu-queue-v1"
#define VIV_QUEUE_MAX_PACKETS 4096u
#define VIV_QUEUE_MAX_READ_BYTES 1048576u
#define VIV_QUEUE_POLL_NS UINT64_C(100000) /* Virtual scheduling choice, not cycles. */
typedef enum VivQueueResult {
    VQ_OK, VQ_ARGUMENT, VQ_BUSY, VQ_EMPTY, VQ_STALE, VQ_RANGE,
    VQ_UNSUPPORTED, VQ_IO, VQ_EXHAUSTED, VQ_DROPPED
} VivQueueResult;
typedef enum VivQueuePhase {
    VQ_IDLE, VQ_FETCH, VQ_QUEUED, VQ_ISSUED, VQ_HAVE,
    VQ_PARKED, VQ_FAULT, VQ_RESET_DRAIN, VQ_CLOSE_DRAIN, VQ_CLOSED
} VivQueuePhase;
typedef enum VivQueueReadResult { VQ_READ_OK, VQ_READ_FAULT, VQ_READ_CANCELLED } VivQueueReadResult;
typedef struct VivQueueSpan { uint32_t base; uint64_t length; } VivQueueSpan;
typedef struct VivQueueConfig {
    uint64_t cookie;
    uint32_t span_count;
    VivQueueSpan spans[8]; /* Sorted ordinary-RAM admission; adapter rechecks mapping. */
} VivQueueConfig;
typedef struct VivQueueToken { uint64_t cookie, epoch, job, serial; } VivQueueToken;
typedef struct VivQueueRequest {
    VivQueueToken token;
    uint32_t address, length;
} VivQueueRequest;
typedef struct VivQueueSnapshot {
    uint64_t cookie, epoch, job, pc, window_end, barrier_epoch;
    uint64_t retired, boundaries, irq_acks, settled_reads, idle_polls;
    uint64_t fault_pc;
    uint32_t fault_hdr, fault_arg;
    uint32_t phase, fault, decoder_result, staged, pending, enable, active_packets;
    uint32_t active_read_bytes, last_ack, command_state[5];
    bool borrowed, irq;
} VivQueueSnapshot;
typedef struct VivQueue {
    /* Private, serialized, fixed storage. No retained caller data pointer. */
    uint32_t magic;
    VivQueueConfig config;
    VivQueueSnapshot view;
    VivQueueRequest request;
    uint64_t serial;
    uint8_t packet[24], returned[8], wait_header[8];
    uint32_t have, read_kind; /* packet=0, backlink=1, WAIT confirmation=2 */
    bool tail, polling, exhausted;
} VivQueue;

/* All arguments/outputs/data buffers must be disjoint from queue storage.
 * Init requires zero storage (or CLOSED with a different fresh cookie).
 * Every exact claim owns one read until exact terminal complete. Bad completion
 * shape/token leaves that borrow held. Complete never retires or asserts IRQ.
 * Reset/close invalidate execution but cannot fabricate borrowed settlement. */
VivQueueResult viv_queue_init(VivQueue *, const VivQueueConfig *);
VivQueueResult viv_queue_start(VivQueue *, uint32_t address, uint32_t prefetch_u64);
VivQueueResult viv_queue_run(VivQueue *, unsigned budget); /* 1..64 steps */
VivQueueResult viv_queue_request(const VivQueue *, VivQueueRequest *);
VivQueueResult viv_queue_claim(VivQueue *, VivQueueToken);
VivQueueResult viv_queue_complete(VivQueue *, VivQueueToken, VivQueueReadResult,
                                  const uint8_t *, size_t);
VivQueueResult viv_queue_wake(VivQueue *); /* A scheduled fresh WAIT poll only. */
VivQueueResult viv_queue_reset(VivQueue *);
VivQueueResult viv_queue_close(VivQueue *);
VivQueueResult viv_queue_snapshot(const VivQueue *, VivQueueSnapshot *);
VivQueueResult viv_queue_enable(VivQueue *, uint32_t mask);
VivQueueResult viv_queue_ack(VivQueue *, uint32_t *value); /* Read-clear, all bits. */
#endif
