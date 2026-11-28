/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_CAAM_H
#define CMU_CAAM_H
#include <stdbool.h>
#include <stdint.h>

#define CAAM_PROFILE "cmu-caam-control-only-v1"
#define CAAM_BYTES UINT32_C(0x10000)
#define CAAM_RINGS 2
#define CAAM_DELAY_NS UINT64_C(1000) /* Explicit virtual delay, not silicon timing. */

typedef enum CaamResult {
    CAAM_OK, CAAM_ACCESS, CAAM_UNSUPPORTED, CAAM_BUSY, CAAM_TIME,
    CAAM_CLOSED
} CaamResult;
typedef enum CaamPhase {
    CAAM_RUNNING, CAAM_FLUSHING, CAAM_HALTED, CAAM_RESETTING
} CaamPhase;
typedef struct CaamRing {
    uint32_t input_base, output_base, input_size, output_size, config;
    uint64_t due, remaining;
    CaamPhase phase;
} CaamRing;
typedef struct Caam {
    CaamRing ring[CAAM_RINGS];
    uint64_t now;
    uint32_t mcfgr;
    bool clock_enabled, closed;
} Caam;

/* Serialized caller. Reads never advance time. No DMA/job callback exists. */
bool caam_init(Caam *s, uint64_t now);
CaamResult caam_reset(Caam *s, uint64_t now); /* Retains external clock input. */
void caam_close(Caam *s);
CaamResult caam_set_clock(Caam *s, bool enabled, uint64_t now);
CaamResult caam_advance(Caam *s, uint64_t now);
bool caam_deadline(const Caam *s, uint64_t *deadline);
CaamResult caam_read(const Caam *s, uint32_t offset, uint32_t *value);
CaamResult caam_write(Caam *s, uint32_t offset, uint32_t value, uint64_t now);
bool caam_irq(const Caam *s, unsigned ring);
#endif
