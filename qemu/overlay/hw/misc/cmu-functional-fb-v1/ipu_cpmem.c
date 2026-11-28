/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original implementation from public hardware layout facts. No OEM data. */
#include "ipu_cpmem.h"

#include <stddef.h>

static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* All callsites use fixed public fields with 1 <= size <= 29, bit+size <= 160.
 * No shift by 32 or unaligned/host-endian integer loads are used. */
static uint32_t field(const uint32_t word[5], uint32_t bit, uint32_t size)
{
    uint32_t index = bit / 32u;
    uint32_t shift = bit % 32u;
    uint32_t value = word[index] >> shift;

    if (size > 32u - shift) {
        value |= word[index + 1u] << (32u - shift);
    }
    return value & ((UINT32_C(1) << size) - 1u);
}

static int unsupported_layout(const uint32_t w0[5], const uint32_t w1[5])
{
    /* Frame-origin/restart state; inactive CF and scroll controls are separate. */
    if (field(w0, 0, 10) || field(w0, 10, 9) ||
        field(w0, 19, 13) || field(w0, 32, 12) ||
        field(w0, 44, 1) || field(w0, 46, 12) || field(w0, 58, 11)) {
        return 1;
    }
    /* SCE, DIM, SO, BNDM, BM, ROT, HF, VF, THE, CAE. CAP is inactive. */
    if (field(w0, 97, 1) || field(w0, 112, 1) || field(w0, 113, 1) ||
        field(w0, 114, 3) || field(w0, 117, 2) || field(w0, 119, 1) ||
        field(w0, 120, 1) || field(w0, 121, 1) || field(w0, 122, 1) ||
        field(w0, 124, 1)) {
        return 1;
    }
    /* Separate alpha and conditional read require a larger device model. */
    return field(w1, 89, 1) != 0 || field(w1, 149, 1) != 0;
}

static enum IpuCpmemResult geometry(const IpuCpmem *d, uint32_t *row_bytes)
{
    uint64_t bytes;

    if (d->bits_per_pixel != 16u && d->bits_per_pixel != 24u &&
        d->bits_per_pixel != 32u) {
        return IPU_CPMEM_UNSUPPORTED;
    }
    if (d->width < 1u || d->width > 8192u ||
        d->height < 1u || d->height > 4096u ||
        d->stride_bytes < 1u || d->stride_bytes > 16384u) {
        return IPU_CPMEM_RANGE;
    }
    bytes = (uint64_t)d->width * (d->bits_per_pixel / 8u);
    if (bytes > d->stride_bytes) {
        return IPU_CPMEM_RANGE;
    }
    *row_bytes = (uint32_t)bytes;
    return IPU_CPMEM_OK;
}

enum IpuCpmemResult ipu_cpmem_decode(const uint8_t *slot, uint32_t slot_size,
                                    IpuCpmem *out)
{
    IpuCpmem d = {0};
    uint32_t word, lane, component, bpp_code, row_bytes;
    enum IpuCpmemResult result;

    if (slot == NULL || out == NULL || slot_size != IPU_CPMEM_SLOT_BYTES) {
        return IPU_CPMEM_BAD_ARGUMENT;
    }
    for (word = 0; word < 2u; ++word) {
        for (lane = 0; lane < 5u; ++lane) {
            d.raw_word[word][lane] = load_le32(slot + word * 32u + lane * 4u);
        }
    }
    if (field(d.raw_word[1], 85, 4) != 7u ||
        unsupported_layout(d.raw_word[0], d.raw_word[1])) {
        return IPU_CPMEM_UNSUPPORTED;
    }
    bpp_code = field(d.raw_word[0], 107, 3);
    switch (bpp_code) {
    case 0: d.bits_per_pixel = 32; break;
    case 1: d.bits_per_pixel = 24; break;
    case 3: d.bits_per_pixel = 16; break;
    default: return IPU_CPMEM_UNSUPPORTED;
    }
    d.width = field(d.raw_word[0], 125, 13) + 1u;
    d.height = field(d.raw_word[0], 138, 12) + 1u;
    d.stride_bytes = field(d.raw_word[1], 102, 14) + 1u;
    d.buffer_base[0] = field(d.raw_word[1], 0, 29) << 3;
    d.buffer_base[1] = field(d.raw_word[1], 29, 29) << 3;
    for (component = 0; component < 4u; ++component) {
        d.component_width_bits[component] =
            field(d.raw_word[1], 116u + 3u * component, 3) + 1u;
        d.component_offset_raw[component] =
            field(d.raw_word[1], 128u + 5u * component, 5);
    }
    result = geometry(&d, &row_bytes);
    if (result != IPU_CPMEM_OK) {
        return result;
    }
    *out = d;
    return IPU_CPMEM_OK;
}

enum IpuCpmemResult ipu_cpmem_row(const IpuCpmem *descriptor, uint32_t buffer,
                                uint32_t row, IpuCpmemRow *out)
{
    IpuCpmemRow answer;
    uint32_t row_bytes;
    uint64_t base, end, address;
    enum IpuCpmemResult result;

    if (descriptor == NULL || out == NULL || buffer > 1u) {
        return IPU_CPMEM_BAD_ARGUMENT;
    }
    result = geometry(descriptor, &row_bytes);
    if (result != IPU_CPMEM_OK) {
        return result;
    }
    if (row >= descriptor->height) {
        return IPU_CPMEM_RANGE;
    }
    base = descriptor->buffer_base[buffer];
    if (base % 8u != 0u) {
        return IPU_CPMEM_RANGE;
    }
    end = base + (uint64_t)(descriptor->height - 1u) *
          descriptor->stride_bytes + row_bytes;
    if (end > (UINT64_C(1) << 32)) {
        return IPU_CPMEM_RANGE;
    }
    address = base + (uint64_t)row * descriptor->stride_bytes;
    /* Frame validity and row<height imply address+row_bytes<=end<=2^32. */
    answer.address = (uint32_t)address;
    answer.length = row_bytes;
    answer.frame_end = end;
    *out = answer;
    return IPU_CPMEM_OK;
}
