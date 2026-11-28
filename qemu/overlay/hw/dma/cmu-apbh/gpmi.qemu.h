/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_GPMI_QEMU_H
#define CMU_GPMI_QEMU_H
#include "hw/core/qdev.h"
#include "system/block-backend.h"
#include "qapi/error.h"
#include "gpmi.h"
/* Called by the shared board/session owner, under BQL/main AioContext, before
 * guest execution. Caller validates exact base/role/profile/model hashes and
 * owns graph construction. This device never opens a path or creates media.
 * Backend attach acquires exclusive device ownership (blk_attach_dev) and drain
 * callbacks; caller must supply an unattached backend, not replace callbacks.
 * The graph must remain in the main AioContext. Submission is only from this
 * adapter's main-loop BH, outside a coroutine. Block drain suspends unissued
 * frontend work; export must separately stop APBH/GPMI guest submissions and
 * drain device operations before freezing the graph and model metadata.
 * No native/browser-specific device fork. The core accessor is for serialized
 * inspection, not bypassing adapter run/drain scheduling. */
bool cmu_gpmi_connect_apbh(DeviceState *, DeviceState *, Error **);
/* Pure connection snapshot under serialized BQL/main AioContext. NULL, wrong
 * exact QOM types, unrealized/closing or mismatched connections return false.
 * No lease or teardown authority is granted. Recheck at the decision/adoption
 * point after any hashing, drain, poll or yield; retain separate lifecycle
 * delegation. This query never repairs, resets or disconnects a peer. */
bool cmu_gpmi_matches_apbh(DeviceState *, DeviceState *);
bool cmu_gpmi_attach_readonly(DeviceState *, BlockBackend *, const char *,
                              const NandConfig *, Error **);
bool cmu_gpmi_detach_readonly(DeviceState *, Error **);
bool cmu_gpmi_is_quiescent(DeviceState *);
Gpmi *cmu_gpmi_core(DeviceState *);
#endif
