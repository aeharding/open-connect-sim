/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_FUNCTIONAL_FB_CONSOLE_QEMU_H
#define CMU_FUNCTIONAL_FB_CONSOLE_QEMU_H
#include "functional_fb.qemu.h"
#define FFB_CONSOLE_QOM_TYPE "cmu-functional-fb-console-v1"
typedef enum FfbConsoleError {
    FFB_CONSOLE_OK, FFB_CONSOLE_VIEW, FFB_CONSOLE_SEQUENCE,
    FFB_CONSOLE_SURFACE, FFB_CONSOLE_EXHAUSTED, FFB_CONSOLE_REENTRANT
} FfbConsoleError;
typedef struct FfbConsoleSnapshot {
    FfbView frame;
    uint64_t copies, update_requests, raw_hash;
    uint32_t error;
    bool bound, valid, closing;
} FfbConsoleSnapshot;
/* All calls require BQL. Realize sink, then bind BEFORE framebuffer realize.
 * The producer owns an immutable strong link to the callback context until
 * producer destruction. Do not delete that internal link. No reverse pin.
 * Close is idempotent and affects presentation only. Normal teardown stops
 * framebuffer first, closes/unparents sink, then releases producer ownership.
 * An early close remains safe; a still-running producer simply has no output.
 * Source destruction releases the callback pin even after failed setup.
 * A sink is single-use, not re-realizable or re-bindable. */
bool cmu_functional_fb_console_bind(DeviceState *sink, DeviceState *framebuffer,
                                    Error **errp);
void cmu_functional_fb_console_close(DeviceState *sink);
bool cmu_functional_fb_console_snapshot(DeviceState *, FfbConsoleSnapshot *);
/* Snapshot copies/update_requests are not visible-window/canvas delivery.
 * No guest RAM, timers, IRQs or guest input are accessed by this sink. */
#endif
