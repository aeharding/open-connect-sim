/* SPDX-License-Identifier: MIT
 * Included by the exact pinned dev-hub.c. Virtual empty-hub compatibility;
 * not recovered SMSC firmware, a TT, or a general USB2 hub implementation.
 */
static const USBDescStrings cmu_empty_hub_strings = {
    [STR_MANUFACTURER] = "CMU virtual compatibility",
    [STR_PRODUCT] = "CMU empty HS hub v1",
    [STR_SERIALNUMBER] = "cmu-empty-hs-v1",
};

static const USBDescIface cmu_empty_hub_iface = {
    .bInterfaceNumber = 0,
    .bNumEndpoints = 1,
    .bInterfaceClass = USB_CLASS_HUB,
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | 1,
            .bmAttributes = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize = 1, /* hub + three port-change bits */
            .bInterval = 12, /* legal HS interval: 256 ms; virtual policy */
        },
    },
};

static const USBDescDevice cmu_empty_hub_device = {
    .bcdUSB = 0x0200,
    .bDeviceClass = USB_CLASS_HUB,
    .bDeviceProtocol = 1, /* USB2 single-TT descriptor encoding; empty only */
    .bMaxPacketSize0 = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces = 1,
            .bConfigurationValue = 1,
            .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER |
                            USB_CFG_ATT_WAKEUP,
            .nif = 1,
            .ifs = &cmu_empty_hub_iface,
        },
    },
};

static const USBDesc cmu_empty_hub_desc = {
    .id = {
        .idVendor = 0x0424,
        .idProduct = 0x2640,
        .bcdDevice = 0x0100, /* declared virtual model revision */
        .iManufacturer = STR_MANUFACTURER,
        .iProduct = STR_PRODUCT,
        .iSerialNumber = STR_SERIALNUMBER,
    },
    .high = &cmu_empty_hub_device,
    .str = cmu_empty_hub_strings,
};

static bool cmu_empty_hub_admit(USBHubState *s, Error **errp)
{
    if (s->num_ports != 3 || !s->port_power || !s->dev.port ||
        !(s->dev.port->speedmask & USB_SPEED_MASK_HIGH)) {
        error_setg(errp, "cmu-empty-hs-v1 requires ports=3, port-power=true "
                   "and an HS upstream port");
        return false;
    }
    s->dev.usb_desc = &cmu_empty_hub_desc;
    return true;
}

static bool cmu_empty_hub_control_allowed(int request, int value, int index)
{
    if (request == (DeviceRequest | USB_REQ_GET_DESCRIPTOR)) {
        /* No LPM/BOS, alternate-speed path, or superspeed capability. */
        switch ((unsigned)value >> 8) {
        case USB_DT_BOS:
        case USB_DT_DEVICE_QUALIFIER:
        case USB_DT_OTHER_SPEED_CONFIG:
            return false;
        }
    }
    if (request == (DeviceOutRequest | USB_REQ_SET_CONFIGURATION)) {
        return value == 0 || value == 1;
    }
    if (request == (EndpointOutRequest | USB_REQ_CLEAR_FEATURE)) {
        return value == 0 && index == 0x81;
    }
    return true; /* existing descriptor/class handlers decide; not an ACK */
}
