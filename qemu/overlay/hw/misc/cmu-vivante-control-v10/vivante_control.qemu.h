/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_VIVANTE_CONTROL_QEMU_H
#define CMU_VIVANTE_CONTROL_QEMU_H
#include "hw/core/qdev.h"
#include "vivante_control.h"
#define VIV_CONTROL_QOM_TYPE "cmu-vivante-reset-control-v1"
/* BQL, correctly typed device, before its first realize entry only. Zero/default
 * preserves the original reset-only behavior. The closed selector locks before
 * fallible realize work and never unlocks on failure, reset or unrealize.
 * Wrong/null type, unknown target, or later selection returns false unchanged.
 * No arbitrary model/revision property or runtime identity mutation exists. */
bool cmu_vivante_control_select_target(DeviceState *dev, VivControlTarget target);
/* BQL-serialized owner call on a realized device. Initial power/clock are OFF
 * and quiescence unknown. Keep the device alive while a board clock binding
 * can call it; disconnect that binding before unparenting. No reverse binding
 * or inherited CCM/rail assertion is created here. False is a caller failure. */
bool cmu_vivante_control_set_inputs(DeviceState *dev, const VivControlInputs *pins);
#endif
