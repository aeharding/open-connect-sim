/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_APBH_QEMU_H
#define CMU_APBH_QEMU_H
#include "hw/core/qdev.h"
#include "apbh.h"
/* Only the wrapper/board/peripheral integration uses QEMU types. */
Apbh *cmu_apbh_core(DeviceState *dev);
#endif
