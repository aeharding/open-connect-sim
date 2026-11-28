/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original partial virtual controls; optional GC320 model, no execution engine. */
#ifndef CMU_VIVANTE_CONTROL_H
#define CMU_VIVANTE_CONTROL_H
#include <stdbool.h>
#include <stdint.h>

#define VIV_CONTROL_PROFILE "virtual-vivante-reset-control-v1"
#define VIV_CONTROL_GC320_PROFILE "virtual-gc320-reset-control-v1"
#define VIV_CONTROL_BYTES UINT32_C(0x4000)
#define VIV_CONTROL_RESET_NS UINT64_C(1000) /* Virtual scheduling policy only. */
#define VIV_CONTROL_RESET UINT32_C(0x1000)
#define VIV_CONTROL_ISOLATE UINT32_C(0x80000)
#define VIV_CONTROL_IDLE_3D UINT32_C(0x10000)
#define VIV_CONTROL_IDLE_2D UINT32_C(0x20000)
#define VIV_CONTROL_BUSY_FE UINT32_C(1)
#define VIV_CONTROL_BUSY_3D UINT32_C(2)
#define VIV_CONTROL_BUSY_2D UINT32_C(4)

typedef enum VivControlTarget {
    VIV_CONTROL_DEFAULT_RESET_ONLY = 0,
    VIV_CONTROL_VIRTUAL_GC320_RESET_CONTROL = 1
} VivControlTarget;
typedef enum VivControlResult {
    VIV_CONTROL_OK, VIV_CONTROL_BAD_ARGUMENT, VIV_CONTROL_ACCESS,
    VIV_CONTROL_UNSUPPORTED, VIV_CONTROL_OFF, VIV_CONTROL_TIME,
    VIV_CONTROL_CLOSED, VIV_CONTROL_EXHAUSTED
} VivControlResult;
typedef struct VivControlInputs {
    bool powered, clocked, quiescent;
    uint32_t busy;
} VivControlInputs;
typedef struct VivControl {
    /* Private by contract; fresh caller-owned storage, serialized entry only. */
    uint32_t magic, control, pulse_eater;
    uint64_t now, remaining, reset_serial;
    VivControlInputs inputs;
    VivControlTarget target; /* Immutable after fresh initialization. */
    bool reset_pending, reset_complete, pulse_disabled, closed;
} VivControl;

/* No allocation, callbacks, DMA, IRQ or job acceptance. Inputs must describe
 * actual owner state; quiescent means no borrowed work/callback remains. A guest
 * reset never clears those inputs or certifies their settlement. No input/output
 * argument may alias state. Time is explicit monotonic virtual ns <= INT64_MAX.
 * Error results preserve state/output. Reads never advance time. Only explicit
 * advance completes reset; writes/pin transitions charge elapsed time without
 * substituting for the owner's timer dispatch. */
bool viv_control_init(VivControl *s, uint64_t now);
/* Closed virtual target selection at fresh initialization only. Unknown enum
 * leaves storage unchanged. Legacy init/accepts always mean DEFAULT_RESET_ONLY.
 * Reset and power transitions retain target; there is no live target setter. */
bool viv_control_init_target(VivControl *s, uint64_t now, VivControlTarget target);
const char *viv_control_target_name(VivControlTarget target); /* NULL if unknown. */
VivControlResult viv_control_reset(VivControl *s, uint64_t now);
VivControlResult viv_control_inputs(VivControl *s, const VivControlInputs *pins,
                                     uint64_t now);
VivControlResult viv_control_advance(VivControl *s, uint64_t now);
void viv_control_close(VivControl *s);
bool viv_control_deadline(const VivControl *s, uint64_t *due);
bool viv_control_accepts(uint32_t offset, unsigned size, bool write);
bool viv_control_accepts_target(VivControlTarget target, uint32_t offset,
                                 unsigned size, bool write);
/* Selected GC320 adds only powered, aligned LE32 read 0x20 -> 0x320. It is pure
 * even with clock off/work busy/reset due; it does not assert other identity
 * fields or an execution capability. All writes to 0x20 remain unsupported. */
VivControlResult viv_control_validate_write(const VivControl *s, uint32_t offset,
                                             unsigned size, uint32_t value);
VivControlResult viv_control_read(const VivControl *s, uint32_t offset,
                                   unsigned size, uint32_t *value);
VivControlResult viv_control_write(VivControl *s, uint32_t offset, unsigned size,
                                    uint32_t value, uint64_t now);
#endif
