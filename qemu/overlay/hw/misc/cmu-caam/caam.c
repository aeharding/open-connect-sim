/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original control-only virtual CAAM model; contract/evidence in caam.md. */
#include "caam.h"
#include <limits.h>
#include <stddef.h>
#include <string.h>

#define MCFGR_MASK UINT32_C(0x4000fff9)
#define JRCFG_MASK UINT32_C(0xffffff07)

static bool pending(const CaamRing *r)
{ return r->phase == CAAM_FLUSHING || r->phase == CAAM_RESETTING; }
static CaamResult time_ok(const Caam *s, uint64_t now)
{
    if (s->closed) { return CAAM_CLOSED; }
    return now < s->now || now > INT64_MAX ? CAAM_TIME : CAAM_OK;
}
static bool room(uint64_t now, uint64_t delay)
{ return delay <= (uint64_t)INT64_MAX - now; }
static bool size_ok(uint32_t n)
{ return n == 0 || (n <= 512 && !(n & (n - 1))); }
static bool address_ok(uint32_t o)
{ return o < CAAM_BYTES && !(o & 3u); }

bool caam_init(Caam *s, uint64_t now)
{
    if (!s || now > INT64_MAX) { return false; }
    memset(s, 0, sizeof(*s)); s->now = now; return true;
}
CaamResult caam_reset(Caam *s, uint64_t now)
{
    CaamResult rc = time_ok(s, now);
    bool clock = s->clock_enabled;
    if (rc != CAAM_OK) { return rc; }
    (void)caam_init(s, now); s->clock_enabled = clock; return CAAM_OK;
}
void caam_close(Caam *s)
{
    s->closed = true; s->clock_enabled = false;
    for (unsigned i = 0; i < CAAM_RINGS; ++i) {
        s->ring[i].phase = CAAM_RUNNING;
        s->ring[i].due = s->ring[i].remaining = 0;
    }
}
CaamResult caam_set_clock(Caam *s, bool enabled, uint64_t now)
{
    CaamResult rc = time_ok(s, now);
    if (rc != CAAM_OK) { return rc; }
    if (enabled && !s->clock_enabled) {
        for (unsigned i = 0; i < CAAM_RINGS; ++i) {
            if (pending(&s->ring[i]) && !room(now, s->ring[i].remaining)) {
                return CAAM_TIME;
            }
        }
    }
    if (enabled != s->clock_enabled) {
        for (unsigned i = 0; i < CAAM_RINGS; ++i) {
            CaamRing *r = &s->ring[i];
            if (!pending(r)) { continue; }
            if (enabled) { r->due = now + r->remaining; }
            else {
                r->remaining = r->due > now ? r->due - now : 0;
                r->due = 0;
            }
        }
    }
    s->clock_enabled = enabled; s->now = now; return CAAM_OK;
}
CaamResult caam_advance(Caam *s, uint64_t now)
{
    CaamResult rc = time_ok(s, now);
    if (rc != CAAM_OK) { return rc; }
    s->now = now;
    if (!s->clock_enabled) { return CAAM_OK; }
    for (unsigned i = 0; i < CAAM_RINGS; ++i) {
        CaamRing *r = &s->ring[i];
        if (!pending(r) || now < r->due) { continue; }
        r->phase = r->phase == CAAM_FLUSHING ? CAAM_HALTED : CAAM_RUNNING;
        r->due = r->remaining = 0;
        /* No jobs exist: base/size/config survive, indices/occupancy stay zero. */
    }
    return CAAM_OK;
}
bool caam_deadline(const Caam *s, uint64_t *deadline)
{
    bool found = false;
    if (s->closed || !s->clock_enabled || !deadline) { return false; }
    for (unsigned i = 0; i < CAAM_RINGS; ++i) {
        const CaamRing *r = &s->ring[i];
        if (pending(r) && (!found || r->due < *deadline)) {
            *deadline = r->due; found = true;
        }
    }
    return found;
}
bool caam_irq(const Caam *s, unsigned ring)
{
    /* No accepted jobs/error events in this profile. Never manufacture an IRQ. */
    (void)s; (void)ring; return false;
}
CaamResult caam_read(const Caam *s, uint32_t o, uint32_t *value)
{
    unsigned bank = o / 0x1000;
    if (!value) { return CAAM_ACCESS; }
    *value = 0;
    if (s->closed) { return CAAM_CLOSED; }
    if (!address_ok(o)) { return CAAM_ACCESS; }
    if (o == 0) { return CAAM_OK; }
    if (o == 4) { *value = s->mcfgr; return CAAM_OK; }
    if (o >= 0xf00 && o < 0x1000) {
        /* Two control interfaces; zero engines, QI, keys or hardware revision. */
        if (o == 0xff0) { *value = UINT32_C(0x20000000); }
        return CAAM_OK;
    }
    if (bank < 1 || bank > CAAM_RINGS) { return CAAM_UNSUPPORTED; }
    const CaamRing *r = &s->ring[bank - 1];
    switch (o & 0xfff) {
    case 0: case 0x20: case 0x50: /* High halves, 32-bit addressing. */
    case 0x1c: case 0x34: /* Write-only doorbells read zero. */
    case 0x3c: case 0x44: case 0x5c: case 0x64: /* Empty output/status/indices. */
        return CAAM_OK;
    case 4: *value = r->input_base; break;
    case 0xc: *value = r->input_size; break;
    case 0x14:
        if (r->phase == CAAM_RUNNING && r->input_base && r->output_base &&
            r->input_size && r->output_size) { *value = r->input_size; }
        break;
    case 0x24: *value = r->output_base; break;
    case 0x2c: *value = r->output_size; break;
    case 0x4c:
        *value = r->phase == CAAM_FLUSHING ? 4u :
                 (r->phase == CAAM_HALTED || r->phase == CAAM_RESETTING) ? 8u : 0u;
        break;
    case 0x54: *value = r->config; break;
    case 0x6c: *value = pending(r) ? 1u : 0u; break;
    default: return CAAM_UNSUPPORTED;
    }
    return CAAM_OK;
}
CaamResult caam_write(Caam *s, uint32_t o, uint32_t value, uint64_t now)
{
    CaamResult rc = time_ok(s, now);
    unsigned bank = o / 0x1000;
    if (rc != CAAM_OK) { return rc; }
    if (!address_ok(o)) { return CAAM_ACCESS; }
    if (o == 0) {
        if (value) { return CAAM_UNSUPPORTED; }
    } else if (o == 4) {
        if (value & ~MCFGR_MASK) { return CAAM_UNSUPPORTED; }
        s->mcfgr = value;
    } else if (bank >= 1 && bank <= CAAM_RINGS) {
        CaamRing *r = &s->ring[bank - 1];
        uint32_t reg = o & 0xfff;
        if (reg == 0x6c) {
            if (value & ~1u) { return CAAM_UNSUPPORTED; }
            if (value) {
                if (pending(r)) { return CAAM_BUSY; }
                if (s->clock_enabled && !room(now, CAAM_DELAY_NS)) { return CAAM_TIME; }
                r->phase = r->phase == CAAM_HALTED ? CAAM_RESETTING : CAAM_FLUSHING;
                r->remaining = CAAM_DELAY_NS;
                r->due = s->clock_enabled ? now + CAAM_DELAY_NS : 0;
            }
        } else if (reg == 0x54) {
            if (value & ~JRCFG_MASK) { return CAAM_UNSUPPORTED; }
            r->config = value;
        } else if (reg == 0x50 || reg == 0x4c || reg == 0x1c || reg == 0x34) {
            /* No writable cause bits or output entries exist. Zero is harmless. */
            if (value) { return CAAM_UNSUPPORTED; }
        } else if (reg == 0 || reg == 0x20 || reg == 4 || reg == 0x24 ||
                   reg == 0xc || reg == 0x2c) {
            if (pending(r)) { return CAAM_BUSY; }
            if (reg == 0 || reg == 0x20) {
                /* High half stages zero; any >32-bit address is refused. */
                if (value) { return CAAM_UNSUPPORTED; }
            } else if (reg == 4 || reg == 0x24) {
                if (value & 7u) { return CAAM_ACCESS; }
                if (reg == 4) { r->input_base = value; }
                else { r->output_base = value; }
            } else {
                if (!size_ok(value)) { return CAAM_ACCESS; }
                if (reg == 0xc) { r->input_size = value; }
                else { r->output_size = value; }
            }
        } else { return CAAM_UNSUPPORTED; }
    } else { return CAAM_UNSUPPORTED; }
    s->now = now; return CAAM_OK;
}
