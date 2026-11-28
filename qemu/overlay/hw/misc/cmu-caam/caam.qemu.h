/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_CAAM_QEMU_H
#define CMU_CAAM_QEMU_H
#include "hw/core/qdev.h"
#define CAAM_QOM_TYPE "cmu-caam-control-v1"
/* Serialized BQL/main-context board call. Defaults OFF after realization.
 * The board must supply the actual selected CCM clock-gate conjunction.
 * No DMA engine, external clock ownership or automatic board attach is implied. */
bool cmu_caam_set_clock(DeviceState *dev, bool enabled);
#endif
