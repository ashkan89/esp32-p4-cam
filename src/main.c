#include "sdkconfig.h"
#include "camera.h"
#include "esp_log.h"
#include "nvs_flash.h"
#ifdef CONFIG_CAMERA_BOARD_P4C61
#include "usb_mode.h"
#endif
#ifdef CONFIG_CAMERA_WIFI
#include "network.h"
#include "web.h"
#endif

static const char *TAG = "p4-camera";

void app_main(void)
{
    esp_err_t nvs = nvs_flash_init();
    if (nvs != ESP_OK) {
        ESP_LOGW(TAG, "Settings storage unavailable: %s", esp_err_to_name(nvs));
    }
#ifdef CONFIG_CAMERA_BOARD_P4C61
    esp_err_t usb = usb_mode_start();
    if (usb != ESP_OK) {
        ESP_LOGE(TAG, "USB mode startup: %s", esp_err_to_name(usb));
    }
#else
    esp_err_t camera = camera_start();
    if (camera == ESP_OK) {
        esp_err_t usb = webcam_start();
        if (usb != ESP_OK) {
            ESP_LOGE(TAG, "USB webcam could not start: %s", esp_err_to_name(usb));
        }
    } else {
        ESP_LOGE(TAG, "OV5647 could not start: %s", esp_err_to_name(camera));
    }
#endif
#ifdef CONFIG_CAMERA_WIFI
    esp_err_t web = network_start();
    if (web == ESP_OK) {
        web = web_start();
    }
    if (web != ESP_OK) {
        ESP_LOGE(TAG, "Dashboard networking could not start: %s", esp_err_to_name(web));
    }
#endif
}
