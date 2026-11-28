/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original functional i.MX6 APBH model. No QEMU or host runtime dependencies. */
#ifndef CMU_APBH_H
#define CMU_APBH_H
#include <stdint.h>

#define APBH_CHANNELS 16u
#define APBH_CONNECTED 4u
#define APBH_VERSION UINT32_C(0x03010000)
#define APBH_QOM_TYPE "cmu-imx6-apbh"

enum ApbhResult { APBH_OK, APBH_BAD_ACCESS, APBH_CAPABILITY };
enum ApbhCapability {
    APBH_CAP_NONE, APBH_CAP_SENSE, APBH_CAP_FLAGS, APBH_CAP_PEER,
    APBH_CAP_SEMA_OVERFLOW, APBH_CAP_ZERO_CHAIN, APBH_CAP_NULL_CHAIN,
    APBH_CAP_PEER_PROTOCOL
};
enum ApbhEvent { APBH_PIO, APBH_FROM_PEER, APBH_TO_PEER, APBH_READY, APBH_END };
#define APBH_EVENT(e) (UINT32_C(1) << (e))
#define APBH_PEER_TERMINATE (-1)
#define APBH_PEER_UNSUPPORTED (-2)

/* range/read/write return 1 only on a complete valid bus operation. Peer data
 * returns bytes transferred (0 = would block), READY/END return 1 or 0. Negative
 * results distinguish a real peripheral termination from unsupported behavior.
 * Calls must be serialized by the adapter; callbacks must not reenter the core.
 * Peer wakeups must be delivered after the current callback returns.
 * Defer MUST enqueue work, never call apbh_run inline. All callbacks are external
 * operations; the controller never opens files or owns a guest address space. */
typedef struct ApbhOps {
    int32_t (*range)(void *, uint32_t, uint32_t, uint32_t);
    int32_t (*read)(void *, uint32_t, uint8_t *, uint32_t);
    int32_t (*write)(void *, uint32_t, const uint8_t *, uint32_t);
    void (*irq)(void *, uint32_t);
    void (*defer)(void *);
    void (*diagnostic)(void *, uint32_t, enum ApbhCapability);
} ApbhOps;
typedef int32_t (*ApbhPeerFn)(void *, uint32_t, enum ApbhEvent,
                             uint8_t *, uint32_t, uint64_t);
typedef struct ApbhPeer {
    ApbhPeerFn fn;
    void *opaque;
    uint32_t events;
} ApbhPeer;

typedef struct ApbhChannel {
    uint32_t current, next, command, bar, phore;
    uint32_t loaded_next, loaded_bar, count, moved, pio_count, pio_index;
    uint32_t pio[15];
    uint32_t phase, active, waiting, barrier;
    uint64_t generation;
} ApbhChannel;
typedef struct Apbh {
    uint32_t ctrl0, ctrl1, ctrl2, channel_ctrl, burst, debug;
    uint32_t queued, cursor, irq_level;
    int32_t lock_owner;
    uint64_t generation;
    ApbhChannel ch[APBH_CHANNELS];
    ApbhPeer peer[APBH_CHANNELS];
    ApbhOps ops;
    void *opaque;
} Apbh;

void apbh_init(Apbh *, const ApbhOps *, void *);
void apbh_reset(Apbh *);
enum ApbhResult apbh_read(Apbh *, uint32_t, uint32_t *);
enum ApbhResult apbh_write(Apbh *, uint32_t, uint32_t);
void apbh_set_peer(Apbh *, uint32_t, const ApbhPeer *);
void apbh_wake(Apbh *, uint32_t, uint64_t);
void apbh_run(Apbh *, uint32_t);
#endif
