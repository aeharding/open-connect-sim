/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original literal public-encoding fixtures; no OEM bytes or model encoder. */
#include "vivante_packet.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); \
} } while (0)
#define PROFILE VIV_PROFILE_BASE32_EXACT_V1

static void put32(uint8_t *p, uint32_t word)
{
    unsigned i;
    for (i = 0; i < 4; ++i) p[i] = (uint8_t)(word >> (i * 8));
}

static void refused(VivProfile profile, const uint8_t *bytes, size_t size,
                    VivResult expected)
{
    VivPacket out, saved;
    size_t required = 8765;
    memset(&out, 0xa5, sizeof(out)); saved = out;
    CHECK(vivante_packet_decode(profile, bytes, size, &out, &required) == expected);
    CHECK(memcmp(&out, &saved, sizeof(out)) == 0);
    CHECK(required == 8765);
}

static void literals(void)
{
    static const uint8_t fixtures[][8] = {
        {0x23,0x01,0x01,0x0c, 0x44,0x33,0x22,0x11}, /* LOAD1 FIXP */
        {0x1f,0x01,0x00,0x10, 0xde,0xad,0xbe,0xef}, /* END31 */
        {0x00,0x00,0x00,0x18, 0xff,0x00,0x55,0xaa}, /* NOP */
        {0x34,0x12,0x00,0x38, 0x01,0x02,0x03,0x04}, /* WAIT */
        {0x09,0x00,0x00,0x40, 0x78,0x56,0x34,0x12}, /* LINK */
        {0x00,0x00,0x00,0x48, 0x1f,0x12,0x00,0x00}  /* STALL */
    };
    static const uint32_t op[] = {1,2,3,7,8,9};
    unsigned i;
    for (i = 0; i < 6; ++i) {
        uint8_t guarded[10], saved[10];
        VivPacket out;
        size_t required = 0;
        memset(guarded, 0xb6, sizeof(guarded));
        memcpy(guarded + 1, fixtures[i], 8); memcpy(saved, guarded, 10);
        CHECK(vivante_packet_decode(PROFILE, guarded + 1, 8, &out, &required) == VIV_OK);
        CHECK(out.opcode == op[i] && out.consumed_bytes == 8 && required == 8);
        CHECK(out.meaningful_bytes == (i == 0 || i >= 4 ? 8U : 4U));
        CHECK(memcmp(guarded, saved, 10) == 0);
        if (i == 0) {
            CHECK(out.raw_count == 1 && out.payload_words == 1);
            CHECK(out.state_offset == 0x48c && out.fixp == 1);
            CHECK(out.argument == 0 && out.event_id == 0 && out.prefetch == 0);
        } else if (i == 1) {
            CHECK(out.event_enable == 1 && out.event_id == 31 && out.argument == 0);
        } else if (i == 3) CHECK(out.delay == 0x1234);
        else if (i == 4) {
            CHECK(out.link_address == 0x12345678 && out.argument == 0x12345678);
            CHECK(out.prefetch == 9);
        } else if (i == 5) CHECK(out.stall_from == 31 && out.stall_to == 18);
        /* Every short prefix, including missing padding, is NEED_MORE only. */
        for (size_t n = 0; n < 8; ++n) {
            VivPacket before;
            memset(&out, 0xcc, sizeof(out)); before = out; required = 987;
            CHECK(vivante_packet_decode(PROFILE, guarded + 1, n, &out, &required) == VIV_NEED_MORE);
            CHECK(required == (n < 4 ? 4U : 8U));
            CHECK(memcmp(&before, &out, sizeof(out)) == 0);
        }
    }
}

static void counts_and_padding(void)
{
    uint8_t bytes[4113], saved[4113];
    static const uint32_t counts[] = {0,1,2,3,1023};
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t count = counts[i] == 0 ? 1024 : counts[i];
        uint32_t meaningful = 4 + 4 * count, consumed = (meaningful + 7) / 8 * 8;
        VivPacket out, before;
        size_t required;
        memset(bytes, 0xbd, sizeof(bytes));
        put32(bytes + 1, UINT32_C(0x08000000) | (counts[i] << 16));
        memcpy(saved, bytes, sizeof(bytes));
        for (size_t n = 4; n < consumed; ++n) {
            memset(&out, 0xfa, sizeof(out)); before = out; required = 0;
            CHECK(vivante_packet_decode(PROFILE, bytes + 1, n, &out, &required) == VIV_NEED_MORE);
            CHECK(required == consumed && memcmp(&out, &before, sizeof(out)) == 0);
        }
        CHECK(vivante_packet_decode(PROFILE, bytes + 1, consumed + 8, &out, &required) == VIV_OK);
        CHECK(out.raw_count == counts[i] && out.payload_words == count);
        CHECK(out.meaningful_bytes == meaningful && out.consumed_bytes == consumed);
        CHECK(required == consumed && memcmp(bytes, saved, sizeof(bytes)) == 0);
    }
    /* Literal raw word offsets distinguish byte scaling and maximum envelope. */
    put32(bytes, 0x0800fc00);
    { VivPacket out; size_t need;
      CHECK(vivante_packet_decode(PROFILE, bytes, 4104, &out, &need) == VIV_OK);
      CHECK(out.state_offset == 0x3f000 && out.payload_words == 1024); }
    put32(bytes, 0x0800fc01); refused(PROFILE, bytes, 4, VIV_RANGE);
    put32(bytes, 0x0801ffff);
    { VivPacket out; size_t need;
      CHECK(vivante_packet_decode(PROFILE, bytes, 8, &out, &need) == VIV_OK);
      CHECK(out.state_offset == 0x3fffc && out.payload_words == 1); }
    put32(bytes, 0x0802ffff); refused(PROFILE, bytes, 4, VIV_RANGE);
}

static void field_refusals(void)
{
    uint8_t bytes[8] = {0};
    static const uint32_t base[] = {0x10000000,0x18000000,0x38000000,0x40000000,0x48000000};
    /* Independent explicit reserved-bit classes, not the decoder's table. */
    for (unsigned kind = 0; kind < 5; ++kind) {
        for (unsigned bit = 0; bit < 27; ++bit) {
            int permitted = kind == 0 ? (bit < 5 || bit == 8) :
                            ((kind == 2 || kind == 3) && bit < 16);
            if (permitted) continue;
            put32(bytes, base[kind] | (UINT32_C(1) << bit));
            put32(bytes + 4, 0);
            refused(PROFILE, bytes, 8, VIV_UNSUPPORTED);
        }
    }
    for (unsigned bit = 0; bit < 32; ++bit) {
        if (bit < 5 || (bit >= 8 && bit <= 12)) continue;
        put32(bytes, 0x48000000); put32(bytes + 4, UINT32_C(1) << bit);
        refused(PROFILE, bytes, 8, VIV_UNSUPPORTED);
    }
    put32(bytes, 0x40000000);
    for (unsigned tail = 1; tail < 8; ++tail) {
        put32(bytes + 4, 0xfffffff8 | tail); refused(PROFILE, bytes, 8, VIV_RANGE);
    }
    /* Unknown opcodes do not acquire a guessed length, including draw/call. */
    for (unsigned opcode = 0; opcode < 32; ++opcode) {
        if (opcode == 1 || opcode == 2 || opcode == 3 || opcode == 7 || opcode == 8 || opcode == 9) continue;
        put32(bytes, opcode << 27); refused(PROFILE, bytes, 4, VIV_UNSUPPORTED);
    }
    put32(bytes, 0x18000001); refused(PROFILE, bytes, 4, VIV_UNSUPPORTED);
    put32(bytes, 0x1000001f);
    { VivPacket out; size_t need;
      CHECK(vivante_packet_decode(PROFILE, bytes, 8, &out, &need) == VIV_OK);
      CHECK(out.event_enable == 0 && out.event_id == 31); }
}

static void bad_arguments(void)
{
    uint8_t bytes[8] = {0,0,0,0x18};
    VivPacket out, saved; size_t need = 53;
    memset(&out, 0xa5, sizeof(out)); saved = out;
    CHECK(vivante_packet_decode(PROFILE, NULL, 0, &out, &need) == VIV_BAD_ARGUMENT);
    CHECK(vivante_packet_decode(PROFILE, bytes, 8, NULL, &need) == VIV_BAD_ARGUMENT);
    CHECK(vivante_packet_decode(PROFILE, bytes, 8, &out, NULL) == VIV_BAD_ARGUMENT);
    CHECK(memcmp(&out, &saved, sizeof(out)) == 0 && need == 53);
    refused((VivProfile)0, bytes, 0, VIV_UNSUPPORTED);
    refused((VivProfile)-1, bytes, 8, VIV_UNSUPPORTED);
    { VivPacket first, second; size_t a, b;
      CHECK(vivante_packet_decode(PROFILE, bytes, 8, &first, &a) == VIV_OK);
      CHECK(vivante_packet_decode(PROFILE, bytes, SIZE_MAX, &second, &b) == VIV_OK);
      CHECK(a == b && memcmp(&first, &second, sizeof(first)) == 0); }
}

int main(void)
{
    literals(); counts_and_padding(); field_refusals(); bad_arguments();
    printf("vivante_packet: 4 groups / %u checks\n", checks);
    return 0;
}
