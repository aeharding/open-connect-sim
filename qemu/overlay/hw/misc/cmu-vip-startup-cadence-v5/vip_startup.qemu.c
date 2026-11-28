/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Versioned limited internal VIP startup lab peer. No external vehicle model. */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "hw/gpio/imx_gpio.h"
#include "hw/arm/fsl-imx6.h"
#include "hw/ssi/imx_spi.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "vip_startup.qemu.h"

#define VIP_NS_PER_TICK UINT64_C(1000)
#define VIP_QEMU_MAX_TICK ((uint64_t)INT64_MAX / VIP_NS_PER_TICK)
#define VIP_WALK_LIMIT 16u

typedef struct CmuVipStartup {
    SSIPeripheral parent_obj;
    VipTransport core;
    VipStartup startup;
    uint64_t witnesses, suppressed_witnesses;
    unsigned ordinary_witnesses, critical_witnesses;
    uint16_t milestone_bits;
    char *profile;
    bool raw_reset_active_low; /* pre-realize, defaultfalse preserves v1/v2 */
    bool fixed_20_byte_records, continuation;
    bool idle_poll_250ms; /* pre-realize fixed lab option; false retains 1s */
    uint64_t continuation_generation;
    QEMUTimer timer;
    Error *migration_blocker;
    qemu_irq notify;
    DeviceState *gpio2, *gpio4, *soc;
    VipToken transaction;
    VipCompletion last_completion;
    uint64_t epoch, armed_epoch, armed_generation, armed_due;
    uint64_t shifted_bytes, completions, late_timers;
    CmuVipStartupFault fault;
    enum VipResult last_result;
    int pending_reset;
    bool initialized, timer_live, pinned, released;
    bool connected, busy, in_reset, closing, closed;
    bool active, completion_valid, reset_high, notify_high, timer_armed;
    bool machine_assert_pending, machine_release_pending;
} CmuVipStartup;

#define CMU_VIP_STARTUP(obj) OBJECT_CHECK(CmuVipStartup, (obj), TYPE_CMU_VIP_STARTUP)

static CmuVipStartup *lookup(DeviceState *dev)
{
    if (!dev || strcmp(object_get_typename(OBJECT(dev)), TYPE_CMU_VIP_STARTUP)) {
        return NULL;
    }
    return CMU_VIP_STARTUP(dev);
}

static void fault(CmuVipStartup *s, CmuVipStartupFault reason)
{
    s->continuation = false;
    if (s->fault == CMU_VIP_STARTUP_FAULT_NONE) {
        s->fault = reason;
    }
    s->timer_armed = false;
    if (s->timer_live) {
        timer_del(&s->timer);
    }
}

static bool increment(CmuVipStartup *s, uint64_t *value)
{
    if (*value == UINT64_MAX) {
        fault(s, CMU_VIP_STARTUP_FAULT_COUNTER);
        return false;
    }
    ++*value;
    return true;
}

/* <=32 ordinary +16 reset/fault +16 distinct reserved milestones. Each
 * encoded body <=639B; 64 records <41KiB (fixed QEMU prefix still <64KiB).
 * Ordinary polling cannot consume the first semantic progression witnesses. */
static void witness(CmuVipStartup *s, const char *event, unsigned category)
{
    char line[640];
    int n;
    unsigned *used = category == 1 ? &s->critical_witnesses : &s->ordinary_witnesses;
    unsigned limit = category == 1 ? 16 : 32;
    if (category != 2 && *used >= limit) {
        if (s->suppressed_witnesses != UINT64_MAX) { ++s->suppressed_witnesses; }
        return;
    }
    if (category != 2) { ++*used; }
    ++s->witnesses;
    n = snprintf(line, sizeof(line),
        "CMU_VIP_STARTUP event=%s epoch=%" PRIu64 " gen=%" PRIu64
        " tick=%" PRIu64 " notify=%u resetReleased=%u active=%u"
        " shifted=%" PRIu64 " complete=%" PRIu64 " rx=%u id=%04x len=%u"
        " p0=%02x tx=%u delivered=%" PRIu64 " accepted=%" PRIu64
        " unsupported=%" PRIu64 " queued=%u awaiting=%u attempts=%u"
        " idlePoll=%" PRIu64 " ackPoll=%" PRIu64 " failure=%u fault=%u",
        event, s->epoch, s->core.generation, s->core.now,
        s->notify_high, s->reset_high, s->active, s->shifted_bytes, s->completions,
        s->last_completion.status, s->last_completion.data.id,
        s->last_completion.data.length, s->last_completion.data.payload[0],
        s->last_completion.shifted_kind, s->last_completion.delivered.serial,
        s->startup.accepted, s->startup.unsupported, s->core.count,
        s->core.awaiting, s->core.attempts, s->startup.polls,
        s->startup.ack_polls, s->core.failure, s->fault);
    if (n < 0 || (size_t)n >= sizeof(line)) {
        fault(s, CMU_VIP_STARTUP_FAULT_COUNTER);
        error_report("CMU_VIP_STARTUP witness-format-fault");
        return;
    }
    error_report("%s", line);
}
static void milestone(CmuVipStartup *s, unsigned bit, const char *event)
{
    assert(bit < 16);
    if (!(s->milestone_bits & (1u << bit))) {
        s->milestone_bits |= (uint16_t)(1u << bit);
        witness(s, event, 2);
    }
}
static bool token_same(VipToken a, VipToken b)
{ return a.serial && a.serial == b.serial && a.generation == b.generation; }

static void publish(CmuVipStartup *s, bool force)
{
    bool high = vip_startup_notify_high(&s->startup, &s->core) != 0;
    if (!s->in_reset && s->connected && (force || high != s->notify_high)) {
        s->notify_high = high;
        qemu_set_irq(s->notify, high);
        witness(s, "notify", 0);
    }
}

static bool next_core_deadline(CmuVipStartup *s, uint64_t *due)
{
    bool frame = s->core.frame_armed != 0;
    bool peer = s->core.peer_kind != VIP_DEADLINE_NONE;
    if (!frame && !peer) {
        return false;
    }
    *due = frame ? s->core.frame_deadline : s->core.peer_deadline;
    if (peer && s->core.peer_deadline < *due) {
        *due = s->core.peer_deadline;
    }
    return true;
}

static bool next_deadline(CmuVipStartup *s, uint64_t *due)
{
    uint64_t semantic;
    bool core = next_core_deadline(s, due);
    if (vip_startup_deadline(&s->startup, &s->core, &semantic)) {
        if (!core || semantic < *due) { *due = semantic; }
        return true;
    }
    return core;
}

static bool now_tick(CmuVipStartup *s, uint64_t *tick)
{
    int64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (ns < 0 || (uint64_t)ns / VIP_NS_PER_TICK < s->core.now) {
        fault(s, CMU_VIP_STARTUP_FAULT_TIME);
        return false;
    }
    *tick = (uint64_t)ns / VIP_NS_PER_TICK;
    return true;
}

/* Walk earliest deadlines so a high/rearm/low sequence reaches actual GPIO. */
static bool advance(CmuVipStartup *s, uint64_t tick, bool through)
{
    unsigned steps = 0;
    uint64_t due;
    while (next_core_deadline(s, &due) &&
           (due < tick || (through && due == tick))) {
        if (++steps > VIP_WALK_LIMIT || due < s->core.now) {
            fault(s, CMU_VIP_STARTUP_FAULT_TIME);
            return false;
        }
        /* Expired semantic LOW must not hide a later core HIGH/rearm/LOW.
         * Deliver expiry before the first core boundary covering its end.
         * Late callbacks preserve ordered GPIO edges, not elapsed wall dwell. */
        if (s->startup.pulse && s->startup.pulse_end <= due) {
            vip_startup_selected(&s->startup);
            publish(s, false);
        }
        s->last_result = vip_transport_advance(&s->core, s->core.generation,
                                               due, 1);
        if (s->last_result != VIP_OK) {
            fault(s, CMU_VIP_STARTUP_FAULT_CORE);
            return false;
        }
        publish(s, false);
    }
    s->last_result = vip_transport_advance(&s->core, s->core.generation,
                                           tick, through);
    if (s->last_result != VIP_OK) {
        fault(s, CMU_VIP_STARTUP_FAULT_CORE);
        return false;
    }
    VipToken ready_before = s->startup.ready_token;
    VipToken hb_before = s->startup.hb_token;
    s->last_result = vip_startup_service(&s->startup, &s->core);
    if (s->last_result != VIP_OK) {
        fault(s, CMU_VIP_STARTUP_FAULT_CORE);
        milestone(s, 13, "semantic-fault");
        return false;
    }
    if (s->core.failure != VIP_FAILURE_NONE) { milestone(s, 14, "delivery-failed"); }
    if (!ready_before.serial && s->startup.ready_token.serial) { milestone(s, 1, "ready-queued"); }
    if (!hb_before.serial && s->startup.hb_token.serial) { milestone(s, 5, "heartbeat-queued"); }
    publish(s, false);
    return true;
}

static void schedule(CmuVipStartup *s)
{
    uint64_t due;
    s->timer_armed = false;
    timer_del(&s->timer);
    if (s->fault != CMU_VIP_STARTUP_FAULT_NONE || s->closing || s->in_reset ||
        !s->connected || !next_deadline(s, &due)) {
        return;
    }
    if (due > VIP_QEMU_MAX_TICK) {
        fault(s, CMU_VIP_STARTUP_FAULT_SCHEDULE);
        return;
    }
    s->armed_epoch = s->epoch;
    s->armed_generation = s->core.generation;
    s->armed_due = due;
    s->timer_armed = true;
    timer_mod_ns(&s->timer, (int64_t)(due * VIP_NS_PER_TICK));
}

static void apply_reset(CmuVipStartup *s, bool high)
{
    /* Independent peer reset deliberately never changes parent_obj.cs. */
    if (!high) { s->continuation = false; }
    if (!high && s->reset_high) {
        if (!increment(s, &s->epoch)) {
            return;
        }
        s->active = false;
        s->completion_valid = false;
        s->timer_armed = false;
        timer_del(&s->timer);
    }
    s->last_result = vip_transport_reset_line(&s->core, s->core.generation, high);
    if (s->last_result != VIP_OK) {
        fault(s, CMU_VIP_STARTUP_FAULT_CORE);
        return;
    }
    if (s->reset_high != high || s->startup.generation != s->core.generation) {
        s->last_result = vip_startup_reset(&s->startup, &s->core);
        if (s->last_result != VIP_OK) { fault(s, CMU_VIP_STARTUP_FAULT_CORE); }
    }
    s->reset_high = high;
    witness(s, "reset", 1);
    publish(s, false);
}

static bool enter(CmuVipStartup *s, bool horizon)
{
    uint64_t tick;
    assert(bql_locked());
    if (s->busy) {
        fault(s, CMU_VIP_STARTUP_FAULT_REENTRY);
        return false;
    }
    if (s->closing || s->in_reset || !s->connected ||
        s->fault != CMU_VIP_STARTUP_FAULT_NONE || s->released) {
        return false;
    }
    s->busy = true;
    if (!now_tick(s, &tick) || !advance(s, tick, false)) {
        s->busy = false;
        return false;
    }
    /* Every VIP timer-producing operation fits ACK/frame plus rearm. */
    if (horizon && tick > VIP_QEMU_MAX_TICK - VIP_STARTUP_POLL_TICKS - VIP_ACK_TICKS) {
        fault(s, CMU_VIP_STARTUP_FAULT_SCHEDULE);
        s->busy = false;
        return false;
    }
    return true;
}

static void deferred_reset(CmuVipStartup *s)
{
    if (s->machine_assert_pending) {
        s->machine_assert_pending = false;
        apply_reset(s, false);
    }
    if (s->machine_release_pending) {
        s->machine_release_pending = false;
        /* Only Resettable whole-machine release may rebase cached CS. */
        s->parent_obj.cs = true;
        s->in_reset = false;
        if (!s->closing) {
            apply_reset(s, true);
            publish(s, true);
        }
    }
    if (s->pending_reset >= 0) {
        int high = s->pending_reset;
        s->pending_reset = -1;
        if (!s->closing && !s->in_reset) {
            apply_reset(s, high != 0);
        }
    }
}

static void leave(CmuVipStartup *s)
{
    deferred_reset(s);
    if (s->closing) {
        s->timer_armed = false;
        timer_del(&s->timer);
    } else if (s->fault == CMU_VIP_STARTUP_FAULT_NONE) {
        advance(s, s->core.now, true);
        schedule(s);
    }
    s->busy = false;
}

static void timer_fired(void *opaque)
{
    CmuVipStartup *s = opaque;
    uint64_t tick, due;
    assert(bql_locked());
    if (!s->timer_armed || s->busy || s->closing || s->in_reset ||
        s->fault != CMU_VIP_STARTUP_FAULT_NONE || s->armed_epoch != s->epoch ||
        s->armed_generation != s->core.generation ||
        !next_deadline(s, &due) || due != s->armed_due) {
        return;
    }
    s->timer_armed = false;
    s->busy = true;
    if (now_tick(s, &tick)) {
        if (tick > due) {
            increment(s, &s->late_timers);
        }
        if (s->fault == CMU_VIP_STARTUP_FAULT_NONE) {
            advance(s, tick, true);
        }
    }
    leave(s);
}

static void complete_record(CmuVipStartup *s, const char *boundary)
{
    s->last_result = vip_transport_cs_deassert(&s->core, s->transaction,
                                              &s->last_completion);
    s->active = false;
    if (s->last_result == VIP_OK) {
        s->completion_valid = true;
        increment(s, &s->completions);
        if (s->fault == CMU_VIP_STARTUP_FAULT_NONE) {
            VipToken ready = s->startup.ready_token, hb = s->startup.hb_token;
            uint64_t accepted = s->startup.accepted;
            s->last_result = vip_startup_complete(&s->startup, &s->core,
                                                  &s->last_completion);
            if (s->last_result != VIP_OK) {
                fault(s, CMU_VIP_STARTUP_FAULT_CORE); milestone(s, 13, "completion-fault");
            }
            if (s->last_completion.shifted_kind == VIP_DATA) {
                if (token_same(s->core.selected, ready)) { milestone(s, 2, "ready-shifted"); }
                if (token_same(s->core.selected, hb)) { milestone(s, 6, "heartbeat-shifted"); }
            }
            if (token_same(s->last_completion.delivered, ready)) { milestone(s, 3, "ready-ap-ack"); }
            if (token_same(s->last_completion.delivered, hb)) { milestone(s, 7, "heartbeat-ap-ack"); }
            if (s->startup.accepted > accepted) {
                switch (s->last_completion.data.id) {
                case 0x144: milestone(s, 0, "ready-request"); break;
                case 0x30: milestone(s, 4, "heartbeat-request"); break;
                case 2: milestone(s, 8, "hello-ack-only"); break;
                case 0x4a: milestone(s, 9, "gpio2-report-ack-only"); break;
                case 0x4b: milestone(s, 10, "gpio3-report-ack-only"); break;
                case 0x5b: milestone(s, 11, "nav-report-ack-only"); break;
                }
            } else if (s->last_completion.status == VIP_RX_DATA) {
                milestone(s, 12, "unsupported-or-busy");
            }
        }
        witness(s, boundary, 0);
    } else {
        fault(s, CMU_VIP_STARTUP_FAULT_CORE);
    }
}

static int cs_changed(SSIPeripheral *dev, bool high)
{
    CmuVipStartup *s = CMU_VIP_STARTUP(dev);
    /* SSI has not yet stored this raw level in dev->cs. */
    if (!enter(s, true)) {
        return 0;
    }
    /* A real CS boundary cancels byte-stream continuation ownership. */
    s->continuation = false;
    if (!high) {
        s->completion_valid = false;
        if (s->reset_high) {
            s->last_result = vip_transport_cs_assert(&s->core,
                                        s->core.generation, &s->transaction);
            s->active = s->last_result == VIP_OK;
            if (s->active) { vip_startup_selected(&s->startup); }
        }
    } else if (s->active) {
        complete_record(s, "complete");
    }
    publish(s, false);
    leave(s);
    return 0;
}

static uint32_t transfer(SSIPeripheral *dev, uint32_t mosi)
{
    CmuVipStartup *s = CMU_VIP_STARTUP(dev);
    uint8_t miso = 0xff;
    if (!enter(s, s->fixed_20_byte_records && !s->active)) {
        return miso;
    }
    /* Only a complete prior record in THIS generation grants continuation.
     * Reset/partial expiry never bootstraps a frame under held CS. SSI's real
     * selection/cache is untouched; no fabricated CS edge or ioctl return. */
    if (s->fixed_20_byte_records && !s->active && s->continuation &&
        s->continuation_generation == s->core.generation &&
        s->reset_high && !dev->cs) {
        s->continuation = false;
        s->completion_valid = false;
        s->last_result = vip_transport_cs_assert(&s->core, s->core.generation,
                                                 &s->transaction);
        s->active = s->last_result == VIP_OK;
        if (s->active) { vip_startup_selected(&s->startup); }
        else { fault(s, CMU_VIP_STARTUP_FAULT_CORE); }
    }
    if (s->reset_high && s->active && increment(s, &s->shifted_bytes)) {
        s->last_result = vip_transport_shift(&s->core, s->transaction,
                                             (uint8_t)mosi, &miso);
        if (s->last_result != VIP_OK) {
            fault(s, CMU_VIP_STARTUP_FAULT_CORE);
            miso = 0xff;
        } else if (s->fixed_20_byte_records &&
                   s->core.position == VIP_FRAME_BYTES &&
                   !s->core.aborted && !s->core.overflow) {
            /* The twentieth actual MISO byte is already saved above from the
             * immutable snapshot. Admission affects ONLY a future record. */
            complete_record(s, "record20");
            if (s->fault == CMU_VIP_STARTUP_FAULT_NONE) {
                s->continuation = true;
                s->continuation_generation = s->core.generation;
            }
        }
    }
    leave(s);
    return miso;
}

enum VipResult cmu_vip_startup_peer_reset(DeviceState *dev, bool high)
{
    CmuVipStartup *s = lookup(dev);
    uint64_t tick;
    assert(bql_locked());
    if (!s || !s->initialized || s->released || s->closing) {
        return VIP_BAD_ARGUMENT;
    }
    if (s->busy || s->in_reset) {
        if (s->pending_reset >= 0 && s->pending_reset != (int)high) {
            s->pending_reset = 0;
            fault(s, CMU_VIP_STARTUP_FAULT_REENTRY);
        } else {
            s->pending_reset = high;
        }
        return VIP_BUSY;
    }
    s->busy = true;
    if (now_tick(s, &tick) && s->fault == CMU_VIP_STARTUP_FAULT_NONE) {
        advance(s, tick, false);
    }
    apply_reset(s, high);
    leave(s);
    return s->last_result;
}

static void reset_pin(void *opaque, int n, int level)
{
    CmuVipStartup *s = opaque;
    (void)n;
    /* Both are explicit lab mappings; no claim about OEM sysfs active_low.
     * Default retains rawHIGH assertion. Selected rawLOW assertion follows
     * the observed OUTPUT HIGH rest state, not inferred physical polarity. */
    cmu_vip_startup_peer_reset(DEVICE(s),
                              s->raw_reset_active_low ? level != 0 : level == 0);
}

static bool mapped_gpio(DeviceState *dev, hwaddr addr)
{
    return dev && object_dynamic_cast(OBJECT(dev), TYPE_IMX_GPIO) &&
           qdev_is_realized(dev) && sysbus_has_mmio(SYS_BUS_DEVICE(dev), 0) &&
           SYS_BUS_DEVICE(dev)->mmio[0].addr == addr;
}

bool cmu_vip_startup_bind_gpio(DeviceState *dev, DeviceState *gpio2,
                            DeviceState *gpio4, Error **errp)
{
    CmuVipStartup *s = lookup(dev);
    assert(bql_locked());
    if (!s || !qdev_is_realized(dev) || s->connected || s->busy || s->closing ||
        s->released || !s->soc ||
        gpio2 != DEVICE(&FSL_IMX6(s->soc)->gpio[1]) ||
        gpio4 != DEVICE(&FSL_IMX6(s->soc)->gpio[3]) ||
        !mapped_gpio(gpio2, 0x020a0000) ||
        !mapped_gpio(gpio4, 0x020a8000) ||
        qdev_get_gpio_out_connector(gpio2, NULL, 26) ||
        qdev_get_gpio_out_connector(gpio4, NULL, 7) ||
        qdev_get_gpio_out_connector(dev, CMU_VIP_STARTUP_NOTIFY_OUTPUT, 0)) {
        error_setg(errp, "VIP requires unoccupied GPIO2_26/GPIO4_7 and notify");
        return false;
    }
    s->gpio2 = gpio2;
    s->gpio4 = gpio4;
    object_ref(OBJECT(gpio2));
    object_ref(OBJECT(gpio4));
    qdev_connect_gpio_out(gpio2, 26, qdev_get_gpio_in_named(dev, SSI_GPIO_CS, 0));
    qdev_connect_gpio_out(gpio4, 7,
                         qdev_get_gpio_in_named(dev, CMU_VIP_STARTUP_RESET_INPUT, 0));
    qdev_connect_gpio_out_named(dev, CMU_VIP_STARTUP_NOTIFY_OUTPUT, 0,
                                qdev_get_gpio_in(gpio2, 10));
    s->connected = true;
    publish(s, true);
    schedule(s);
    return true;
}

bool cmu_vip_startup_observe(DeviceState *dev, CmuVipStartupObservation *out)
{
    CmuVipStartup *s = lookup(dev);
    assert(bql_locked());
    if (!s || !out || !s->initialized) {
        return false;
    }
    *out = (CmuVipStartupObservation) {
        .startup = s->startup, .witnesses = s->witnesses,
        .suppressed_witnesses = s->suppressed_witnesses,
        .fault = s->fault, .last_result = s->last_result,
        .delivery_failure = s->core.failure, .generation = s->core.generation,
        .now = s->core.now, .shifted_bytes = s->shifted_bytes,
        .completions = s->completions, .late_timers = s->late_timers,
        .failed_identity = s->core.failed_identity,
        .last_completion = s->last_completion,
        .completion_valid = s->completion_valid, .connected = s->connected,
        .closing = s->closing, .closed = s->closed,
        .lifetime_released = s->released, .cs_high = s->parent_obj.cs,
        .reset_high = s->reset_high, .notify_high = s->notify_high,
        .transaction_active = s->active, .queued = s->core.count,
        .attempts = s->core.attempts, .awaiting = s->core.awaiting
    };
    return true;
}

bool cmu_vip_startup_close(DeviceState *dev, Error **errp)
{
    CmuVipStartup *s = lookup(dev);
    assert(bql_locked());
    if (!s || !s->initialized) {
        error_setg(errp, "VIP close requires initialized owner");
        return false;
    }
    s->closing = true;
    if (s->busy || s->in_reset) {
        error_setg(errp, "VIP close deferred: retry outside callbacks/reset");
        return false;
    }
    if (s->closed) {
        return true;
    }
    s->timer_armed = false;
    timer_del(&s->timer);
    if (s->connected) {
        if (qdev_get_gpio_out_connector(s->gpio2, NULL, 26) !=
                qdev_get_gpio_in_named(dev, SSI_GPIO_CS, 0) ||
            qdev_get_gpio_out_connector(s->gpio4, NULL, 7) !=
                qdev_get_gpio_in_named(dev, CMU_VIP_STARTUP_RESET_INPUT, 0) ||
            qdev_get_gpio_out_connector(dev, CMU_VIP_STARTUP_NOTIFY_OUTPUT, 0) !=
                qdev_get_gpio_in(s->gpio2, 10)) {
            fault(s, CMU_VIP_STARTUP_FAULT_OWNER);
            error_setg(errp, "VIP GPIO ownership changed; retaining owner");
            return false;
        }
        qdev_connect_gpio_out(s->gpio2, 26, NULL);
        qdev_connect_gpio_out(s->gpio4, 7, NULL);
        /* Notify is disconnected, not a fabricated final interrupt edge. */
        qdev_connect_gpio_out_named(dev, CMU_VIP_STARTUP_NOTIFY_OUTPUT, 0, NULL);
        s->connected = false;
        object_unref(OBJECT(s->gpio2));
        object_unref(OBJECT(s->gpio4));
        s->gpio2 = s->gpio4 = NULL;
    }
    apply_reset(s, false);
    s->closed = true;
    return true;
}

bool cmu_vip_startup_release_lifetime(DeviceState *dev, DeviceState **controller_pin,
                                  Error **errp)
{
    CmuVipStartup *s = lookup(dev);
    assert(bql_locked());
    if (!s || !controller_pin || *controller_pin || !s->closed || s->busy ||
        s->in_reset || s->connected) {
        error_setg(errp, "VIP release requires completed close and empty pin output");
        return false;
    }
    if (s->released) {
        return true;
    }
    timer_del(&s->timer);
    timer_deinit(&s->timer);
    s->timer_live = false;
    *controller_pin = s->soc;
    s->soc = NULL;
    s->released = true;
    s->pinned = false;
    object_unref(OBJECT(s)); /* Lifetime pin, not caller's own reference. */
    return true;
}

static void reset_enter(Object *obj, ResetType type)
{
    CmuVipStartup *s = CMU_VIP_STARTUP(obj);
    (void)type;
    if (!s->initialized || s->released || s->closing) {
        return;
    }
    if (s->busy) {
        /* SSI's default callback stores its cached level AFTER set_cs returns.
         * A nested whole-machine reset cannot safely rebase that cache here. */
        fault(s, CMU_VIP_STARTUP_FAULT_REENTRY);
    }
    s->in_reset = true;
    s->machine_assert_pending = true;
    s->pending_reset = -1;
    s->timer_armed = false;
    timer_del(&s->timer);
    if (!s->busy) {
        deferred_reset(s);
    }
}

static void reset_exit(Object *obj, ResetType type)
{
    CmuVipStartup *s = CMU_VIP_STARTUP(obj);
    (void)type;
    if (!s->in_reset) {
        return;
    }
    s->machine_release_pending = true;
    if (!s->busy) {
        deferred_reset(s);
        if (!s->closing) {
            schedule(s);
        }
    }
}

static void realize(SSIPeripheral *dev, Error **errp)
{
    CmuVipStartup *s = CMU_VIP_STARTUP(dev);
    BusState *bus = qdev_get_parent_bus(DEVICE(dev));
    DeviceState *controller = bus ? bus->parent : NULL;
    Object *soc = controller ? OBJECT(controller)->parent : NULL;
    if (s->initialized || !s->profile || strcmp(s->profile, CMU_VIP_STARTUP_PROFILE) ||
        dev->cs_index != 0 || !controller || !soc ||
        !object_dynamic_cast(soc, TYPE_FSL_IMX6) ||
        controller != DEVICE(&FSL_IMX6(soc)->spi[1]) ||
        !object_dynamic_cast(OBJECT(controller), TYPE_IMX_SPI) ||
        !sysbus_has_mmio(SYS_BUS_DEVICE(controller), 0) ||
        SYS_BUS_DEVICE(controller)->mmio[0].addr != 0x0200c000) {
        error_setg(errp, "VIP requires exact synthetic profile and mapped ECSPI2/CS0");
        return;
    }
    vip_transport_init(&s->core);
    vip_startup_init_policy(&s->startup, s->idle_poll_250ms);
    vip_startup_reset(&s->startup, &s->core);
    s->pending_reset = -1;
    s->reset_high = true;
    s->notify_high = true;
    dev->cs = true;
    s->epoch = 1;
    timer_init_ns(&s->timer, QEMU_CLOCK_VIRTUAL, timer_fired, s);
    s->timer_live = true;
    qdev_init_gpio_in_named(DEVICE(s), reset_pin, CMU_VIP_STARTUP_RESET_INPUT, 1);
    qdev_init_gpio_out_named(DEVICE(s), &s->notify, CMU_VIP_STARTUP_NOTIFY_OUTPUT, 1);
    s->soc = DEVICE(soc);
    object_ref(soc); /* Keep embedded controller/SSI/GPIO storage alive. */
    s->initialized = true;
    s->pinned = true;
    object_ref(OBJECT(s));
}

static void unrealize(DeviceState *dev)
{
    CmuVipStartup *s = CMU_VIP_STARTUP(dev);
    /* No destructive disconnect from a QEMU callback. Owner must close/release.
     * The self pin keeps GPIO opaque storage alive if teardown order is wrong. */
    s->closing = true;
    s->timer_armed = false;
    if (s->timer_live) {
        timer_del(&s->timer);
    }
}

static const Property properties[] = {
    DEFINE_PROP_STRING("startup-profile", CmuVipStartup, profile),
    DEFINE_PROP_BOOL("raw-reset-active-low", CmuVipStartup, raw_reset_active_low, false),
    DEFINE_PROP_BOOL("fixed-20-byte-records", CmuVipStartup, fixed_20_byte_records, false),
    DEFINE_PROP_BOOL("idle-poll-250ms", CmuVipStartup, idle_poll_250ms, false),
};

static int vip_post_load(void *opaque, int version_id)
{
    CmuVipStartup *s = opaque;
    (void)version_id;
    if (!s->closing && !s->closed) {
        schedule(s);
    }
    return 0;
}

static const VMStateDescription vip_vmstate = {
    .name = TYPE_CMU_VIP_STARTUP,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = vip_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_SSI_PERIPHERAL(parent_obj, CmuVipStartup),
        VMSTATE_TIMER(timer, CmuVipStartup),
        VMSTATE_BUFFER_UNSAFE(core, CmuVipStartup, 1, sizeof(VipTransport)),
        VMSTATE_BUFFER_UNSAFE(startup, CmuVipStartup, 1, sizeof(VipStartup)),
        VMSTATE_BUFFER_UNSAFE(transaction, CmuVipStartup, 1, sizeof(VipToken)),
        VMSTATE_BUFFER_UNSAFE(last_completion, CmuVipStartup, 1, sizeof(VipCompletion)),
        VMSTATE_UINT64(epoch, CmuVipStartup),
        VMSTATE_UINT64(armed_epoch, CmuVipStartup),
        VMSTATE_UINT64(armed_generation, CmuVipStartup),
        VMSTATE_UINT64(armed_due, CmuVipStartup),
        VMSTATE_UINT64(shifted_bytes, CmuVipStartup),
        VMSTATE_UINT64(completions, CmuVipStartup),
        VMSTATE_UINT64(continuation_generation, CmuVipStartup),
        VMSTATE_BOOL(continuation, CmuVipStartup),
        VMSTATE_BOOL(active, CmuVipStartup),
        VMSTATE_BOOL(completion_valid, CmuVipStartup),
        VMSTATE_BOOL(reset_high, CmuVipStartup),
        VMSTATE_BOOL(notify_high, CmuVipStartup),
        VMSTATE_BOOL(timer_armed, CmuVipStartup),
        VMSTATE_END_OF_LIST()
    },
};

static void class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *sc = SSI_PERIPHERAL_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    (void)data;
    dc->user_creatable = false;
    dc->unrealize = unrealize;
    dc->vmsd = &vip_vmstate;
    device_class_set_props(dc, properties);
    sc->realize = realize;
    sc->transfer = transfer;
    sc->set_cs = cs_changed;
    sc->cs_polarity = SSI_CS_LOW;
    rc->phases.enter = reset_enter;
    rc->phases.exit = reset_exit;
}

static const TypeInfo type_info = {
    .name = TYPE_CMU_VIP_STARTUP,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(CmuVipStartup),
    .class_init = class_init,
};

static void register_types(void)
{
    type_register_static(&type_info);
}
type_init(register_types)
