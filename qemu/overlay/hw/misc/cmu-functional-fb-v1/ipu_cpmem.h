/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original IPUv3H CPMEM byte-geometry helper. See ipu_cpmem.md. */
#ifndef CMU_IPU_CPMEM_H
#define CMU_IPU_CPMEM_H

#include <stdint.h>

#define IPU_CPMEM_SLOT_BYTES 64u

enum IpuCpmemResult {
    IPU_CPMEM_OK,
    IPU_CPMEM_BAD_ARGUMENT,
    IPU_CPMEM_UNSUPPORTED,
    IPU_CPMEM_RANGE
};

/* Local C data, not a serialized guest or host ABI. raw_word excludes padding.
 * All widths below are decoded sizes; component_offset_raw remains hardware
 * packing metadata. PFS=7 does not by itself identify RGB versus YUV444. */
typedef struct IpuCpmem {
    uint32_t raw_word[2][5];
    uint32_t width, height, stride_bytes, bits_per_pixel;
    uint32_t buffer_base[2];
    uint32_t component_width_bits[4];
    uint32_t component_offset_raw[4];
} IpuCpmem;

typedef struct IpuCpmemRow {
    uint32_t address;
    uint32_t length;
    uint64_t frame_end; /* End-exclusive touched envelope; may equal 2^32. */
} IpuCpmemRow;

/* Exactly 64 readable bytes; slot need not be aligned. Caller storage must be
 * valid and input/output must not overlap. Errors never modify outputs.
 * No allocation, DMA, register, color-conversion or channel-state behavior. */
enum IpuCpmemResult ipu_cpmem_decode(const uint8_t *slot, uint32_t slot_size,
                                    IpuCpmem *out);

/* Use a decoded record without changing field consistency. Geometry domains
 * are checked again; only the selected buffer's envelope is validated. A later
 * adapter must check guest mappings before performing any memory operation. */
enum IpuCpmemResult ipu_cpmem_row(const IpuCpmem *descriptor, uint32_t buffer,
                                uint32_t row, IpuCpmemRow *out);

#endif
