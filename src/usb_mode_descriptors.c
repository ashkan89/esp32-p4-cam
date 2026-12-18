// Reuse the UVC component's descriptors and expose MSC on a separate PID.
#define tud_descriptor_device_cb uvc_descriptor_device
#define tud_descriptor_configuration_cb uvc_descriptor_configuration
#define tud_descriptor_string_cb uvc_descriptor_string
#include "usb_descriptors.c"
#undef tud_descriptor_device_cb
#undef tud_descriptor_configuration_cb
#undef tud_descriptor_string_cb

#include "usb_mode.h"

#define MSC_CONFIG_LENGTH (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)

static const tusb_desc_device_t msc_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = CONFIG_TUSB_VID,
    .idProduct = CONFIG_TUSB_PID + 1,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .bNumConfigurations = 1,
};

static const tusb_desc_device_qualifier_t msc_qualifier = {
    .bLength = sizeof(tusb_desc_device_qualifier_t),
    .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB = 0x0200,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .bNumConfigurations = 1,
};

static const uint8_t msc_high_speed[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, MSC_CONFIG_LENGTH, 0, 500),
    TUD_MSC_DESCRIPTOR(0, 0, 0x01, 0x81, 512),
};

static const uint8_t msc_full_speed[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, MSC_CONFIG_LENGTH, 0, 500),
    TUD_MSC_DESCRIPTOR(0, 0, 0x01, 0x81, 64),
};

uint8_t const *tud_descriptor_device_cb(void)
{
    return usb_mode_current() == USB_MODE_STORAGE
        ? (const uint8_t *)&msc_device : uvc_descriptor_device();
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index)
{
    if (usb_mode_current() != USB_MODE_STORAGE) {
        return uvc_descriptor_configuration(index);
    }
    return tud_speed_get() == TUSB_SPEED_HIGH ? msc_high_speed : msc_full_speed;
}

uint8_t const *tud_descriptor_device_qualifier_cb(void)
{
    return usb_mode_current() == USB_MODE_STORAGE ? (const uint8_t *)&msc_qualifier : NULL;
}

uint8_t const *tud_descriptor_other_speed_configuration_cb(uint8_t index)
{
    if (usb_mode_current() != USB_MODE_STORAGE || index != 0) {
        return NULL;
    }
    static uint8_t other_speed[MSC_CONFIG_LENGTH];
    memcpy(other_speed, tud_speed_get() == TUSB_SPEED_HIGH ? msc_full_speed : msc_high_speed,
           sizeof(other_speed));
    other_speed[1] = TUSB_DESC_OTHER_SPEED_CONFIG;
    return other_speed;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    if (usb_mode_current() != USB_MODE_STORAGE || index != 2) {
        return uvc_descriptor_string(index, langid);
    }
    static const uint16_t product[] = {
        (TUSB_DESC_STRING << 8) | 28, 'P', '4', ' ', 'S', 'D', ' ', 'S', 't', 'o', 'r', 'a', 'g', 'e',
    };
    return product;
}
