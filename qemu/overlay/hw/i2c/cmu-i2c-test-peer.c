/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original, inert public I2C regression fixture; not a CMU peripheral model.
 *
 * Only cmu150-i2c-test attaches this type, to I2C2 at seven-bit address 0x52.
 * It never impersonates the absent camera at 0x20. Both synchronous address
 * directions ACK. The first data byte 0x10 ACKs; 0xee, unknown bytes and extra
 * bytes NACK. Each read START independently yields 0x3c, 0xc3, then 0xff.
 * FINISH/reset clears transient state. No register selector survives FINISH:
 * the pinned i.MX controller emits FINISH for its repeated-START path too.
 *
 * No storage, timers, firmware, external I/O or migration. The pinned i.MX
 * controller does not deliver TXAK as an I2C_NACK event; that path is not
 * qualified by this fixture. Event handling below merely terminates the stream
 * if another controller actually sends I2C_NACK.
 */

#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/module.h"

#define TYPE_CMU_I2C_TEST_PEER "cmu-i2c-test-peer"
OBJECT_DECLARE_SIMPLE_TYPE(CmuI2CTestPeer, CMU_I2C_TEST_PEER)

struct CmuI2CTestPeer {
    I2CSlave parent_obj;
    bool wrote_byte;
    uint8_t read_index;
};

static void cmu_i2c_test_reset(DeviceState *dev)
{
    CmuI2CTestPeer *s = CMU_I2C_TEST_PEER(dev);

    s->wrote_byte = false;
    s->read_index = 0;
}

static int cmu_i2c_test_event(I2CSlave *dev, enum i2c_event event)
{
    CmuI2CTestPeer *s = CMU_I2C_TEST_PEER(dev);

    switch (event) {
    case I2C_START_SEND:
        s->wrote_byte = false;
        s->read_index = 0;
        return 0;
    case I2C_START_RECV:
        s->read_index = 0;
        return 0;
    case I2C_START_SEND_ASYNC:
        return -1;
    case I2C_FINISH:
        cmu_i2c_test_reset(DEVICE(dev));
        return 0;
    case I2C_NACK:
        s->read_index = 2;
        return 0;
    }
    return -1;
}

static int cmu_i2c_test_send(I2CSlave *dev, uint8_t value)
{
    CmuI2CTestPeer *s = CMU_I2C_TEST_PEER(dev);
    bool ack = !s->wrote_byte && value == 0x10;

    s->wrote_byte = true;
    return ack ? 0 : -1;
}

static uint8_t cmu_i2c_test_recv(I2CSlave *dev)
{
    CmuI2CTestPeer *s = CMU_I2C_TEST_PEER(dev);
    static const uint8_t bytes[] = { 0x3c, 0xc3 };

    if (s->read_index < sizeof(bytes)) {
        return bytes[s->read_index++];
    }
    return 0xff;
}

static const VMStateDescription cmu_i2c_test_vmstate = {
    .name = TYPE_CMU_I2C_TEST_PEER,
    .unmigratable = true,
};

static void cmu_i2c_test_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->desc = "Inert public I2C test peer (test machine only)";
    dc->user_creatable = false;
    dc->vmsd = &cmu_i2c_test_vmstate;
    device_class_set_legacy_reset(dc, cmu_i2c_test_reset);
    sc->event = cmu_i2c_test_event;
    sc->send = cmu_i2c_test_send;
    sc->recv = cmu_i2c_test_recv;
}

static const TypeInfo cmu_i2c_test_type = {
    .name = TYPE_CMU_I2C_TEST_PEER,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(CmuI2CTestPeer),
    .class_init = cmu_i2c_test_class_init,
};

static void cmu_i2c_test_register_types(void)
{
    type_register_static(&cmu_i2c_test_type);
}

type_init(cmu_i2c_test_register_types)
