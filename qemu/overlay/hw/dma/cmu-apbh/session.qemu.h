/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_STORAGE_SESSION_QEMU_H
#define CMU_STORAGE_SESSION_QEMU_H

#include "hw/core/boards.h"
#include "qapi/error.h"

typedef struct CmuStorageSession CmuStorageSession;

/* Internal shared-board contract, never an unchecked browser/CLI request.
 * The board explicitly delegates fresh devices only after successful attach.
 * These flags do not follow merely from taking a QOM reference. Paths select
 * bounded public sidecars; their actual bytes are independently verified. */
typedef struct CmuStorageSessionOptions {
    const char *role;
    const char *profile_filename;
    const char *parameters_filename;
    bool delegate_apbh_lifecycle;
    bool delegate_gpmi_lifecycle;
} CmuStorageSessionOptions;

/* All operations require BQL/main AioContext, outside a coroutine. Only one
 * session is supported. new pins borrowed device/machine handles without
 * acquiring teardown authority or changing a device. No medium path is opened:
 * attach_named admits only the reserved preopened raw/file graph.
 *
 * On attach failure the caller MUST close/free the returned session before
 * propagating a fatal error or closing the graph. close may refuse pending/
 * reentrant/foreign ownership; false never means clean. Board-owned unadopted
 * new devices remain the board's unwind responsibility. No helper may call
 * cmu_gpmi_core() as a foreign-state inspector.
 * Use a separate NULL-initialized cleanup Error; retain the original failure.
 *
 * close is terminal/idempotent: no I/O/reattach after device lease release.
 * free requires successful close. close_active is the process-cleanup hook
 * after vm_shutdown and BEFORE global outer drain/graph close. On success it
 * also frees the registered session, invalidating all caller handles. With no
 * session it does nothing to any device/node. A killed worker/process does not
 * establish that this graceful path ran. */
CmuStorageSession *cmu_storage_session_new(MachineState *, DeviceState *apbh,
                                          DeviceState *gpmi, Error **);
bool cmu_storage_session_attach_named(CmuStorageSession *,
                                     const CmuStorageSessionOptions *, Error **);
bool cmu_storage_session_close(CmuStorageSession *, Error **);
bool cmu_storage_session_free(CmuStorageSession *, Error **);
bool cmu_storage_session_close_active(Error **);

#endif
