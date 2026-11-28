/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original Mazda Connect Lab component; public encoding references in .md. */
#ifndef CMU_VIVANTE_PACKET_H
#define CMU_VIVANTE_PACKET_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    VIV_PROFILE_BASE32_EXACT_V1 = 1
} VivProfile;

typedef enum {
    VIV_OK = 0,
    VIV_BAD_ARGUMENT,
    VIV_NEED_MORE,
    VIV_UNSUPPORTED,
    VIV_RANGE,
    VIV_UNDEFINED,
    VIV_NUMERIC
} VivResult;

typedef struct {
    uint32_t header, argument, opcode;
    uint32_t raw_count, payload_words, state_offset, fixp;
    uint32_t meaningful_bytes, consumed_bytes;
    uint32_t delay, prefetch, link_address;
    uint32_t event_id, event_enable, stall_from, stall_to;
} VivPacket;

/* Caller buffers must not overlap. Input may be unaligned. No retained pointers.
 * NEED_MORE changes only required. OK changes both outputs; other errors neither.
 * consumed_bytes includes required, ignored 8-byte alignment padding.
 * This parses packets; it executes no register writes, timing, DMA or events. */
VivResult vivante_packet_decode(VivProfile profile, const uint8_t *bytes,
                               size_t available, VivPacket *out,
                               size_t *required);
#endif
