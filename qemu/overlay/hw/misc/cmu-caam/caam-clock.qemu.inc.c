/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Included after the temperature adapter by the selected imx6_ccm.c recipe. */
#include "hw/misc/cmu-caam/caam.qemu.h"

static bool cmu_caam_run_gates(const IMX6CCMState *s)
{
    /* RM18.6.23: 01/11 enabled in RUN, 00 off, 10 reserved (fail closed).
     * CG4 secure memory is separate; no WAIT/STOP power-state simulation. */
    return (s->ccm[CCM_CCGR0] & UINT32_C(0x1400)) == UINT32_C(0x1400);
}

static void cmu_caam_clock_detach(IMX6CCMState *s)
{
    DeviceState *dev = s->cmu_caam;
    if (!dev) { return; }
    s->cmu_caam = NULL;
    /* The one strong ref prevents finalization even if the peer unrealized
     * first. Never call its closed timer/model after that transition. */
    if (qdev_is_realized(dev) && !cmu_caam_set_clock(dev, false)) {
        error_report("CMU CAAM could not settle its clock input during detach");
        abort();
    }
    object_unref(OBJECT(dev));
}

void cmu_imx6_caam_clock_disable(IMX6CCMState *s, DeviceState *expected)
{
    /* Failed board initialization cannot detach another owner's binding. */
    if (expected && s->cmu_caam == expected) { cmu_caam_clock_detach(s); }
}

static void cmu_caam_clock_sync(IMX6CCMState *s)
{
    if (!s->cmu_caam) { return; }
    if (!qdev_is_realized(s->cmu_caam)) {
        cmu_caam_clock_detach(s);
    } else if (!cmu_caam_set_clock(s->cmu_caam, cmu_caam_run_gates(s))) {
        error_report("CMU CAAM invalid realized clock binding");
        abort();
    }
}

bool cmu_imx6_caam_clock_enable(IMX6CCMState *s, DeviceState *dev, Error **errp)
{
    if (!qdev_is_realized(DEVICE(s)) || s->cmu_caam || !dev ||
        !object_dynamic_cast(OBJECT(dev), CAAM_QOM_TYPE) || !qdev_is_realized(dev)) {
        error_setg(errp, "CMU CAAM clock requires a fresh realized CCM/CAAM binding");
        return false;
    }
    object_ref(OBJECT(dev));
    if (!cmu_caam_set_clock(dev, cmu_caam_run_gates(s))) {
        object_unref(OBJECT(dev));
        error_setg(errp, "CMU CAAM rejected its initial clock input");
        return false;
    }
    s->cmu_caam = dev;
    return true;
}

static void cmu_peripherals_unrealize(DeviceState *dev)
{
    cmu_caam_clock_detach(IMX6_CCM(dev));
    cmu_tempmon_unrealize(dev);
}
