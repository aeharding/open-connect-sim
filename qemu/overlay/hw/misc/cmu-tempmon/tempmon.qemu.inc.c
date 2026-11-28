/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Included once by the pinned imx6_ccm.c. CMU-only enable; no standalone build. */
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "migration/blocker.h"

static uint64_t cmu_tempmon_now(void)
{
    return (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void cmu_tempmon_checked(bool ok)
{
    if (!ok) {
        /* Impossible virtual clock/configuration failure must not become ready. */
        error_report("CMU TEMPMON invalid virtual time or model operation");
        abort();
    }
}

static bool cmu_tempmon_gates(IMX6CCMState *s)
{
    uint32_t bg = s->analog[CCM_ANALOG_MISC0];
    uint32_t pll = s->analog[CCM_ANALOG_PLL_USB1];
    return (bg & 0x81) == 0x80 &&
           (pll & UINT32_C(0x80003000)) == UINT32_C(0x80003000);
}

static void cmu_tempmon_schedule(IMX6CCMState *s)
{
    if (!s->tempmon_enabled) {
        return;
    }
    s->analog[PMU_MISC1] = (s->analog[PMU_MISC1] & ~TEMPMON_IRQ)
                          | (s->tempmon.alarm ? TEMPMON_IRQ : 0);
    qemu_set_irq(s->tempmon_irq, s->tempmon.alarm);
    if (s->tempmon.phase == TEMPMON_IDLE) {
        timer_del(s->tempmon_timer);
    } else {
        timer_mod_ns(s->tempmon_timer, s->tempmon.due);
    }
}

static void cmu_tempmon_timer(void *opaque)
{
    IMX6CCMState *s = opaque;
    if (!s->tempmon_enabled) {
        return;
    }
    cmu_tempmon_checked(tempmon_set_gates(&s->tempmon, cmu_tempmon_gates(s),
                                         cmu_tempmon_now()));
    cmu_tempmon_checked(tempmon_advance(&s->tempmon, cmu_tempmon_now()));
    cmu_tempmon_schedule(s);
}

static void cmu_tempmon_reset(IMX6CCMState *s)
{
    if (s->tempmon_enabled) {
        timer_del(s->tempmon_timer);
        cmu_tempmon_checked(tempmon_reset(&s->tempmon, cmu_tempmon_now()));
        cmu_tempmon_checked(tempmon_set_gates(&s->tempmon, cmu_tempmon_gates(s),
                                             cmu_tempmon_now()));
        cmu_tempmon_schedule(s);
    }
}

/* Called by CMU board initialization after SoC realization, before execution.
 * Count is an explicit virtual sensor input, never a copied/calculated fuse. */
bool cmu_imx6_tempmon_enable(IMX6CCMState *s, uint16_t count,
                             qemu_irq irq, Error **errp)
{
    if (s->tempmon_enabled || !DEVICE(s)->realized || !irq || count > 4095) {
        error_setg(errp, "CMU TEMPMON requires a realized unconfigured CCM and raw sensor input");
        return false;
    }
    s->tempmon_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cmu_tempmon_timer, s);
    s->tempmon_irq = irq;
    cmu_tempmon_checked(tempmon_init(&s->tempmon, count, cmu_tempmon_now()));
    s->tempmon_enabled = true;
    cmu_tempmon_reset(s);
    return true;
}

void cmu_imx6_tempmon_disable(IMX6CCMState *s)
{
    if (s->tempmon_enabled) {
        s->tempmon_enabled = false;
        timer_del(s->tempmon_timer);
        timer_free(s->tempmon_timer);
        s->tempmon_timer = NULL;
        qemu_set_irq(s->tempmon_irq, 0);
        s->tempmon_irq = NULL;
    }
}

static void cmu_tempmon_unrealize(DeviceState *dev)
{
    cmu_imx6_tempmon_disable(IMX6_CCM(dev));
}

static bool cmu_tempmon_read(IMX6CCMState *s, hwaddr offset, uint32_t *value)
{
    return s->tempmon_enabled && offset >= 0x180 && offset <= 0x19c &&
           tempmon_read(&s->tempmon, offset, value);
}

static bool cmu_tempmon_write(IMX6CCMState *s, hwaddr offset, uint64_t value)
{
    if (!s->tempmon_enabled || offset < 0x180 || offset > 0x19c) {
        return false;
    }
    cmu_tempmon_checked(tempmon_set_gates(&s->tempmon, cmu_tempmon_gates(s),
                                         cmu_tempmon_now()));
    cmu_tempmon_checked(tempmon_write(&s->tempmon, offset, value, cmu_tempmon_now()));
    cmu_tempmon_schedule(s);
    return true;
}

static void cmu_tempmon_other_write(IMX6CCMState *s)
{
    if (s->tempmon_enabled) {
        cmu_tempmon_checked(tempmon_set_gates(&s->tempmon, cmu_tempmon_gates(s),
                                             cmu_tempmon_now()));
        cmu_tempmon_schedule(s);
    }
}

static uint64_t cmu_tempmon_misc_write(IMX6CCMState *s, hwaddr offset, uint64_t value)
{
    if (s->tempmon_enabled && offset >= 0x160 && offset <= 0x16c) {
        /* W1C in the base and aliases: never allow software to assert the alarm.
         * Preserve every other input bit for the existing CCM handler. */
        if (value & TEMPMON_IRQ) {
            tempmon_ack_alarm(&s->tempmon);
        }
        return value & ~((uint64_t)TEMPMON_IRQ);
    }
    return value;
}
