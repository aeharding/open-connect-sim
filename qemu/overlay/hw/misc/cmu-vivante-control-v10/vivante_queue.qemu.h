/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_VIVANTE_QUEUE_QEMU_H
#define CMU_VIVANTE_QUEUE_QEMU_H
#include "hw/core/sysbus.h"
#include "vivante_queue.h"
#include "vivante_control.h"
#define VIV_QUEUE_QOM_TYPE "cmu-vivante-queue-v1"
/* BQL, owned correct-type device. RAM selection is mandatory, immutable after
 * first realization attempt; no alias, MMIO or translation fallback is allowed. */
bool cmu_vivante_queue_configure_ram(DeviceState *, uint32_t base, uint64_t length);
bool cmu_vivante_queue_set_inputs(DeviceState *, const VivControlInputs *);
bool cmu_vivante_queue_snapshot(DeviceState *, VivQueueSnapshot *);
#endif
