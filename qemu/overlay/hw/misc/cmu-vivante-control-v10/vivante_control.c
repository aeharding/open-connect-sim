/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "vivante_control.h"
#include <limits.h>
#include <string.h>

#define MAGIC UINT32_C(0x56435431)
#define CONTROL_WRITABLE UINT32_C(0x81fff)
#define CONTROL_IDLE (VIV_CONTROL_IDLE_3D | VIV_CONTROL_IDLE_2D)
#define PULSE_BASE UINT32_C(0x015b0880)
#define BUSY_ALL UINT32_C(7)

static bool valid(const VivControl *s) { return s && s->magic == MAGIC; }
static VivControlResult admit(const VivControl *s, uint64_t now)
{
    if (!valid(s)) { return VIV_CONTROL_BAD_ARGUMENT; }
    if (s->closed) { return VIV_CONTROL_CLOSED; }
    if (now > INT64_MAX || now < s->now) { return VIV_CONTROL_TIME; }
    return VIV_CONTROL_OK;
}
static bool advancing(const VivControl *s)
{
    return !s->closed && s->inputs.powered && s->inputs.clocked &&
           !(s->control & 3) && (s->control & VIV_CONTROL_RESET) &&
           s->inputs.quiescent && !s->inputs.busy && s->reset_pending;
}
static void elapsed(VivControl *s, uint64_t now, bool complete)
{
    uint64_t delta = now - s->now;
    if (advancing(s)) {
        if (delta >= s->remaining) {
            s->remaining = 0;
            if (complete) {
                s->reset_complete = true;
                s->reset_pending = false;
            }
        } else { s->remaining -= delta; }
    }
    s->now = now;
}
static bool visible(const VivControl *s)
{
    return s->inputs.powered && s->inputs.clocked && s->inputs.quiescent &&
           s->reset_complete && !(s->control & (VIV_CONTROL_RESET | VIV_CONTROL_ISOLATE | 3));
}
static void cold(VivControl *s)
{
    s->control = 0;
    s->pulse_eater = 0;
    s->pulse_disabled = false;
    s->remaining = 0;
    s->reset_pending = false;
    s->reset_complete = false;
}
bool viv_control_init(VivControl *s, uint64_t now)
{
    return viv_control_init_target(s, now, VIV_CONTROL_DEFAULT_RESET_ONLY);
}
const char *viv_control_target_name(VivControlTarget target)
{
    switch (target) {
    case VIV_CONTROL_DEFAULT_RESET_ONLY: return VIV_CONTROL_PROFILE;
    case VIV_CONTROL_VIRTUAL_GC320_RESET_CONTROL: return VIV_CONTROL_GC320_PROFILE;
    default: return NULL;
    }
}
bool viv_control_init_target(VivControl *s, uint64_t now, VivControlTarget target)
{
    if (!s || now > INT64_MAX || !viv_control_target_name(target)) { return false; }
    memset(s, 0, sizeof *s);
    s->magic = MAGIC;
    s->now = now;
    s->target = target;
    return true;
}
VivControlResult viv_control_reset(VivControl *s, uint64_t now)
{
    VivControlResult rc = admit(s, now);
    if (rc != VIV_CONTROL_OK) { return rc; }
    /* Framework reset retains external ownership/work and the monotonic serial. */
    cold(s);
    s->now = now;
    return VIV_CONTROL_OK;
}
VivControlResult viv_control_inputs(VivControl *s, const VivControlInputs *pins,
                                     uint64_t now)
{
    VivControlResult rc = admit(s, now);
    if (rc != VIV_CONTROL_OK) { return rc; }
    if (!pins || (pins->busy & ~BUSY_ALL)) { return VIV_CONTROL_BAD_ARGUMENT; }
    VivControl next = *s;
    elapsed(&next, now, false);
    if (next.inputs.powered && !pins->powered) { cold(&next); }
    next.inputs = *pins;
    if (advancing(&next) && next.remaining > (uint64_t)INT64_MAX - now) {
        return VIV_CONTROL_TIME;
    }
    *s = next;
    return VIV_CONTROL_OK;
}
VivControlResult viv_control_advance(VivControl *s, uint64_t now)
{
    VivControlResult rc = admit(s, now);
    if (rc != VIV_CONTROL_OK) { return rc; }
    elapsed(s, now, true);
    return VIV_CONTROL_OK;
}
void viv_control_close(VivControl *s)
{
    if (!valid(s)) { return; }
    s->closed = true;
    s->remaining = 0;
    s->reset_pending = false;
    s->reset_complete = false;
}
bool viv_control_deadline(const VivControl *s, uint64_t *due)
{
    if (!valid(s) || !due || !advancing(s) ||
        s->remaining > (uint64_t)INT64_MAX - s->now) { return false; }
    *due = s->now + s->remaining;
    return true;
}
bool viv_control_accepts(uint32_t offset, unsigned size, bool write)
{
    return viv_control_accepts_target(VIV_CONTROL_DEFAULT_RESET_ONLY, offset, size, write);
}
bool viv_control_accepts_target(VivControlTarget target, uint32_t offset,
                                 unsigned size, bool write)
{
    if (!viv_control_target_name(target) || size != 4 || (offset & 3)) { return false; }
    if (target == VIV_CONTROL_VIRTUAL_GC320_RESET_CONTROL && offset == 0x20) {
        return !write;
    }
    return offset == 0 || (!write && offset == 4) || offset == 0x104 || offset == 0x10c;
}
VivControlResult viv_control_read(const VivControl *s, uint32_t offset,
                                   unsigned size, uint32_t *value)
{
    if (!valid(s) || !value) { return VIV_CONTROL_BAD_ARGUMENT; }
    if (s->closed) { return VIV_CONTROL_CLOSED; }
    if (size != 4 || (offset & 3) || offset >= VIV_CONTROL_BYTES) { return VIV_CONTROL_ACCESS; }
    if (!viv_control_accepts_target(s->target, offset, size, false)) { return VIV_CONTROL_UNSUPPORTED; }
    if (!s->inputs.powered) { return VIV_CONTROL_OFF; }
    uint32_t data = 0;
    switch (offset) {
    case 0:
        data = s->control;
        if (visible(s)) {
            if (!(s->inputs.busy & VIV_CONTROL_BUSY_3D)) { data |= VIV_CONTROL_IDLE_3D; }
            if (!(s->inputs.busy & VIV_CONTROL_BUSY_2D)) { data |= VIV_CONTROL_IDLE_2D; }
        }
        break;
    case 4:
        if (visible(s) && !(s->inputs.busy & VIV_CONTROL_BUSY_FE)) { data = 1; }
        break;
    case 0x20: data = UINT32_C(0x320); break; /* Named virtual target only. */
    case 0x104: break; /* Only zero/automatic-gating control is implemented. */
    case 0x10c: data = s->pulse_eater; break;
    default: return VIV_CONTROL_UNSUPPORTED;
    }
    *value = data;
    return VIV_CONTROL_OK;
}
VivControlResult viv_control_validate_write(const VivControl *s, uint32_t offset,
                                             unsigned size, uint32_t value)
{
    if (!valid(s)) { return VIV_CONTROL_BAD_ARGUMENT; }
    if (s->closed) { return VIV_CONTROL_CLOSED; }
    if (size != 4 || (offset & 3) || offset >= VIV_CONTROL_BYTES) { return VIV_CONTROL_ACCESS; }
    if (!viv_control_accepts_target(s->target, offset, size, true)) { return VIV_CONTROL_UNSUPPORTED; }
    if (!s->inputs.powered) { return VIV_CONTROL_OFF; }
    if ((offset == 0 && (value & ~(CONTROL_WRITABLE | CONTROL_IDLE))) ||
        (offset == 0x104 && value != 0) ||
        (offset == 0x10c && (value & ~UINT32_C(1)) != PULSE_BASE)) {
        return VIV_CONTROL_UNSUPPORTED;
    }
    return VIV_CONTROL_OK;
}
VivControlResult viv_control_write(VivControl *s, uint32_t offset, unsigned size,
                                    uint32_t value, uint64_t now)
{
    VivControlResult rc = viv_control_validate_write(s, offset, size, value);
    if (rc != VIV_CONTROL_OK) { return rc; }
    rc = admit(s, now);
    if (rc != VIV_CONTROL_OK) { return rc; }
    VivControl next = *s;
    elapsed(&next, now, false);
    if (offset == 0) {
        uint32_t control = value & CONTROL_WRITABLE;
        if ((control & VIV_CONTROL_RESET) && !(next.control & VIV_CONTROL_RESET)) {
            if (next.reset_serial == UINT64_MAX) { return VIV_CONTROL_EXHAUSTED; }
            ++next.reset_serial;
            next.reset_pending = true;
            next.reset_complete = false;
            next.remaining = VIV_CONTROL_RESET_NS;
        } else if (!(control & VIV_CONTROL_RESET) && (next.control & VIV_CONTROL_RESET)) {
            next.remaining = 0; /* Early release cannot complete a reset. */
            next.reset_pending = false;
        }
        next.control = control;
    } else if (offset == 0x10c) {
        if (!(next.pulse_eater & 1) && (value & 1)) { next.pulse_disabled = true; }
        next.pulse_eater = value;
    }
    if (advancing(&next) && next.remaining > (uint64_t)INT64_MAX - now) {
        return VIV_CONTROL_TIME;
    }
    *s = next;
    return VIV_CONTROL_OK;
}
