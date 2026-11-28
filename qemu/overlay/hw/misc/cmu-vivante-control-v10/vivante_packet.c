/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original implementation, not vendor code. See vivante_packet.md. */
#include "vivante_packet.h"
#include <string.h>

static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

VivResult vivante_packet_decode(VivProfile profile, const uint8_t *bytes,
                               size_t available, VivPacket *out,
                               size_t *required)
{
    VivPacket packet;
    uint32_t allowed = UINT32_C(0xf8000000);
    uint32_t count;

    if (bytes == NULL || out == NULL || required == NULL) {
        return VIV_BAD_ARGUMENT;
    }
    if (profile != VIV_PROFILE_BASE32_EXACT_V1) {
        return VIV_UNSUPPORTED;
    }
    if (available < 4) {
        *required = 4;
        return VIV_NEED_MORE;
    }
    memset(&packet, 0, sizeof(packet));
    packet.header = load_le32(bytes);
    packet.opcode = packet.header >> 27;
    packet.meaningful_bytes = 4;
    switch (packet.opcode) {
    case 1:
        allowed = UINT32_MAX;
        packet.raw_count = (packet.header >> 16) & 1023;
        count = packet.raw_count == 0 ? 1024 : packet.raw_count;
        packet.payload_words = count;
        packet.state_offset = (packet.header & 65535) * 4;
        packet.fixp = (packet.header >> 26) & 1;
        if (packet.state_offset > UINT32_C(0x40000) - count * 4) {
            return VIV_RANGE;
        }
        packet.meaningful_bytes += count * 4;
        break;
    case 2:
        allowed |= UINT32_C(0x11f);
        packet.event_id = packet.header & 31;
        packet.event_enable = (packet.header >> 8) & 1;
        break;
    case 3:
        break;
    case 7:
        allowed |= UINT32_C(0xffff);
        packet.delay = packet.header & 65535;
        break;
    case 8:
        allowed |= UINT32_C(0xffff);
        packet.prefetch = packet.header & 65535;
        packet.meaningful_bytes = 8;
        break;
    case 9:
        packet.meaningful_bytes = 8;
        break;
    default:
        return VIV_UNSUPPORTED;
    }
    if ((packet.header & ~allowed) != 0) {
        return VIV_UNSUPPORTED;
    }
    /* Maximum is 4100 meaningful / 4104 aligned bytes; no size_t arithmetic. */
    packet.consumed_bytes = (packet.meaningful_bytes + 7) & ~UINT32_C(7);
    if (available < packet.consumed_bytes) {
        *required = packet.consumed_bytes;
        return VIV_NEED_MORE;
    }
    if (packet.opcode == 8 || packet.opcode == 9) {
        packet.argument = load_le32(bytes + 4);
        if (packet.opcode == 8) {
            if ((packet.argument & 7) != 0) {
                return VIV_RANGE;
            }
            packet.link_address = packet.argument;
        } else {
            if ((packet.argument & ~UINT32_C(0x1f1f)) != 0) {
                return VIV_UNSUPPORTED;
            }
            packet.stall_from = packet.argument & 31;
            packet.stall_to = (packet.argument >> 8) & 31;
        }
    }
    memcpy(out, &packet, sizeof(packet));
    *required = packet.consumed_bytes;
    return VIV_OK;
}
