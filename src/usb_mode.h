#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    USB_MODE_WEBCAM,
    USB_MODE_HOST,
    USB_MODE_STORAGE,
    USB_MODE_COUNT,
} usb_mode_t;

esp_err_t usb_mode_start(void);
usb_mode_t usb_mode_current(void);
const char *usb_mode_name(void);
bool usb_mode_ready(void);
esp_err_t usb_mode_schedule(usb_mode_t mode);
esp_err_t usb_camera_start(void);
