/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_GPMI_H
#define CMU_GPMI_H
#include "apbh.h"
#include "nand.h"
#include "bch.h"
#define GPMI_VERSION UINT32_C(0x05010000)
#define GPMI_QOM_TYPE "cmu-imx6-gpmi"
enum GpmiResult { GPMI_OK, GPMI_BAD_ACCESS, GPMI_CAPABILITY };
enum GpmiCapability {
    GPMI_CAP_NONE, GPMI_CAP_MODE, GPMI_CAP_CHIP, GPMI_CAP_ECC,
    GPMI_CAP_SEQUENCE, GPMI_CAP_NAND, GPMI_CAP_TOKEN, GPMI_CAP_IO, GPMI_CAP_STALE
};
typedef struct GpmiOps {
    void (*defer)(void *);
    void (*diagnostic)(void *, enum GpmiCapability);
} GpmiOps;
typedef struct Gpmi {
    uint32_t reg[20], active, remaining, transferred, mode, address, increment;
    uint32_t barrier, queued, waiting, pio_index, pio_count;
    uint32_t abandoned, fenced;
    uint32_t staged[6], snapshot[15], descriptor, command;
    uint64_t token, pio_generation, wait_generation, fence_generation;
    Apbh *dma;
    Nand *chip;
    Bch *bch;
    GpmiOps ops;
    void *opaque;
} Gpmi;
void gpmi_init(Gpmi *, Nand *, Bch *, const GpmiOps *, void *);
void gpmi_reset(Gpmi *); /* controller only: never resets NAND or BCH */
void gpmi_attach_apbh(Gpmi *, Apbh *);
enum GpmiResult gpmi_read(Gpmi *, uint32_t, uint32_t *);
enum GpmiResult gpmi_write(Gpmi *, uint32_t, uint32_t);
int32_t gpmi_apbh_peer(void *, uint32_t, enum ApbhEvent, uint8_t *, uint32_t, uint64_t);
void gpmi_run(Gpmi *); /* one bounded backend poll; wake is deferred */
uint32_t gpmi_quiescent(const Gpmi *);
#endif
