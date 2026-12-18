#include "usb_mode.h"

#include "camera.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "storage.h"
#include "tusb.h"

static const char *TAG = "usb-mode";
static const char *const names[] = {"webcam", "host", "storage"};
static usb_mode_t mode;
static bool ready;
static bool restart_pending;
static SemaphoreHandle_t mode_lock;
static TaskHandle_t mode_task;

usb_mode_t usb_mode_current(void)
{
    return mode;
}

const char *usb_mode_name(void)
{
    return names[mode];
}

bool usb_mode_ready(void)
{
    return ready;
}

esp_err_t usb_mode_schedule(usb_mode_t next)
{
    if ((unsigned)next >= USB_MODE_COUNT || !mode_task) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(mode_lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (!restart_pending && (mode != USB_MODE_STORAGE || storage_usb_claim_restart())) {
        nvs_handle_t nvs;
        err = nvs_open("camera", NVS_READWRITE, &nvs);
        if (err == ESP_OK) {
            err = nvs_set_u8(nvs, "usb_mode", next);
            if (err == ESP_OK) {
                err = nvs_commit(nvs);
            }
            nvs_close(nvs);
        }
        if (err == ESP_OK) {
            restart_pending = true;
            xTaskNotifyGive(mode_task);
        } else if (mode == USB_MODE_STORAGE) {
            storage_usb_cancel_restart();
        }
    }
    xSemaphoreGive(mode_lock);
    return err;
}

static void mode_control_task(void *arg)
{
    unsigned held = 0;
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100))) {
            vTaskDelay(pdMS_TO_TICKS(1500));
            if (ready && mode != USB_MODE_HOST) {
                tud_disconnect();
                vTaskDelay(pdMS_TO_TICKS(250));
            }
            esp_restart();
        }
        if (gpio_get_level(GPIO_NUM_35)) {
            if (held >= 30 && mode != USB_MODE_WEBCAM) {
                esp_err_t err = usb_mode_schedule(USB_MODE_WEBCAM);
                ESP_LOGI(TAG, "BOOT button requested webcam mode: %s", esp_err_to_name(err));
            }
            held = 0;
        } else if (held < 30) {
            held++;
        }
    }
}

esp_err_t usb_mode_start(void)
{
    nvs_handle_t nvs;
    uint8_t saved = USB_MODE_WEBCAM;
    if (nvs_open("camera", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "usb_mode", &saved);
        nvs_close(nvs);
    }
    mode = saved < USB_MODE_COUNT ? saved : USB_MODE_WEBCAM;

    esp_err_t err = storage_mount(mode == USB_MODE_STORAGE);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microSD unavailable: %s", esp_err_to_name(err));
    }
    if (mode == USB_MODE_HOST) {
        err = usb_camera_start();
        ready = err == ESP_OK;
    } else {
        esp_err_t camera = camera_start();
        if (camera != ESP_OK) {
            ESP_LOGW(TAG, "CSI camera unavailable: %s", esp_err_to_name(camera));
        }
        err = mode == USB_MODE_STORAGE ? storage_usb_start(storage_card()) : camera;
        if (mode == USB_MODE_WEBCAM && camera == ESP_OK) {
            err = webcam_start();
        }
        ready = err == ESP_OK;
    }

    // BOOT is also a runtime button. Keep it released when resetting the P4.
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << GPIO_NUM_35,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&button);
    mode_lock = xSemaphoreCreateMutex();
    if (!mode_lock || xTaskCreate(mode_control_task, "usb-mode", 4096, NULL, 4, &mode_task) != pdPASS) {
        ESP_LOGE(TAG, "USB mode switching unavailable");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "HUSB mode: %s (%s)", usb_mode_name(), esp_err_to_name(err));
    return err;
}
