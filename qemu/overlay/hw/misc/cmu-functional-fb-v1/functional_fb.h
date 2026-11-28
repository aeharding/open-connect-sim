/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_FUNCTIONAL_FB_H
#define CMU_FUNCTIONAL_FB_H
#include <stdbool.h>
#include <stdint.h>
#define FFB_WIDTH 800u
#define FFB_HEIGHT 480u
#define FFB_STRIDE 3200u
#define FFB_FRAME_BYTES (FFB_STRIDE * FFB_HEIGHT)
#define FFB_BASE UINT32_C(0x16400000)
#define FFB_ALLOCATION (2u * FFB_FRAME_BYTES)
#define FFB_PERIOD_NS UINT64_C(33333333)
#define FFB_BG UINT32_C(0x00800000)
#define FFB_MMIO_SIZE UINT32_C(0x200000)
/* A functional compatibility profile, not a physical IPU/panel timing model.
 * Owner serializes calls. No external callbacks, allocation, host I/O or DMA. */
typedef enum FfbFault { FFB_OK, FFB_GEOMETRY, FFB_ADDRESS, FFB_DMA,
    FFB_COMMAND, FFB_EXHAUSTED } FfbFault;
typedef struct FfbView {
    uint64_t epoch, token, accepted, completed, reads, eof_acks, nf_acks;
    uint32_t source, slot, row, fault, last_offset, last_value;
    uint32_t eof_pending, nf_pending, sync_irq, error_irq;
    bool active, front_valid, closed;
} FfbView;
typedef struct Ffb {
    uint32_t cm[192], idmac[128], config[1792], templates[512];
    uint8_t cpmem[80][64];
    uint16_t defined[80];
    uint32_t ready[3], current, front_slot, front_source;
    uint64_t serial;
    /* Optional immutable RAM admission, independent of any fb allocation owner. */
    uint32_t ram_base;
    uint64_t ram_length;
    bool ram_frames;
    FfbView view;
} Ffb;
typedef struct FfbRow { uint64_t token; uint32_t address, row, length; } FfbRow;
void ffb_init(Ffb *s);
/* Once before first frame/reset; adapter admits this only before realize. */
bool ffb_configure_ram_frames(Ffb *s,uint32_t base,uint64_t length);
void ffb_reset(Ffb *s);
void ffb_close(Ffb *s);
bool ffb_accepts(uint32_t offset, unsigned size);
bool ffb_read(const Ffb *, uint32_t offset, uint32_t *value);
bool ffb_write(Ffb *, uint32_t offset, uint32_t value);
/* begin is called only at a virtual frame boundary. NFACK is acceptance;
 * EOF is latched only after all 480 actual row transfers report success.
 * No ready buffer / no prior front => no initial synthesized event. */
bool ffb_enabled(const Ffb *);
bool ffb_begin(Ffb *);
bool ffb_request(const Ffb *, FfbRow *);
bool ffb_complete_row(Ffb *, const FfbRow *, bool read_ok);
#endif
