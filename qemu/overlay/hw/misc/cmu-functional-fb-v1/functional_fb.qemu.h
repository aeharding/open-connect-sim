/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_FUNCTIONAL_FB_QEMU_H
#define CMU_FUNCTIONAL_FB_QEMU_H
#include "hw/core/sysbus.h"
#include "functional_fb.h"
#define FFB_QOM_TYPE "cmu-functional-framebuffer-v1"
typedef enum FfbCapture { FFB_CAPTURE_DISABLED, FFB_CAPTURE_ARMED,
    FFB_CAPTURE_PUBLISHED, FFB_CAPTURE_FAILED } FfbCapture;
typedef struct FfbSnapshot {
    FfbView frame;
    uint64_t capture_epoch, capture_frame, capture_hash;
    uint32_t capture_source, capture_slot, capture, capture_error;
    bool adapter_failed;
} FfbSnapshot;
/* The observer borrows the complete raw BGRA bytes only during its callback.
 * Copy if needed; no lifetime transfer. Never treat this as a coherent guest
 * memory snapshot or an OEM compositor association without same-run evidence. */
typedef void (*FfbObserver)(void *,const FfbView *,const uint8_t *,uint32_t);
/* Optional QOM bool programmed-ram-v2 defaults false and must be set BEFORE
 * this one-time RAM configuration. True admits programmed complete frames in
 * configured RAM; it does not assert guest allocation/framebuffer ownership. */
bool cmu_functional_fb_configure_ram(DeviceState *,uint32_t base,uint64_t length);
bool cmu_functional_fb_set_observer(DeviceState *,FfbObserver,void *);
bool cmu_functional_fb_snapshot(DeviceState *,FfbSnapshot *);
#endif
