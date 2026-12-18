#include "usb_mode.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "camera.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/uvc_host.h"

typedef struct {
    uint8_t address;
    uint8_t index;
    size_t frame_count;
} camera_connection_t;

static const char *TAG = "usb-camera";
static QueueHandle_t connections;
static atomic_bool disconnected;

static void host_events(void *arg)
{
    for (;;) {
        usb_host_lib_handle_events(portMAX_DELAY, NULL);
    }
}

static void driver_event(const uvc_host_driver_event_data_t *event, void *arg)
{
    if (event->type == UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED) {
        const camera_connection_t connection = {
            .address = event->device_connected.dev_addr,
            .index = event->device_connected.uvc_stream_index,
            .frame_count = event->device_connected.frame_info_num,
        };
        xQueueSend(connections, &connection, 0);
    }
}

static void stream_event(const uvc_host_stream_event_data_t *event, void *arg)
{
    if (event->type == UVC_HOST_DEVICE_DISCONNECTED) {
        atomic_store(&disconnected, true);
    }
}

static bool publish_frame(const uvc_host_frame_t *frame, void *arg)
{
    if (frame->data_len >= 4 && frame->data[0] == 0xff && frame->data[1] == 0xd8) {
        camera_publish(frame->data, frame->data_len, frame->vs_format.h_res, frame->vs_format.v_res);
    }
    return true;
}

static uvc_host_stream_hdl_t open_stream(const camera_connection_t *connection)
{
    size_t count = connection->frame_count;
    if (!count || count > 128) {
        return NULL;
    }
    uvc_host_frame_info_t *formats = calloc(count, sizeof(*formats));
    if (!formats) {
        return NULL;
    }
    uvc_host_stream_hdl_t stream = NULL;
    if (uvc_host_get_frame_list(connection->address, connection->index,
                                (uvc_host_frame_info_t (*)[])formats, &count) != ESP_OK) {
        free(formats);
        return NULL;
    }
    // Try the largest supported mode first. Fall back if the USB bandwidth
    // or the camera's advertised default interval prevents opening it.
    for (;;) {
        uvc_host_frame_info_t *best = NULL;
        unsigned pixels = 0;
        for (size_t i = 0; i < count; i++) {
            uvc_host_frame_info_t *format = &formats[i];
            unsigned area = format->h_res * format->v_res;
            if (format->format == UVC_VS_FORMAT_MJPEG && format->h_res <= 1280 &&
                format->v_res <= 960 && area > pixels) {
                best = format;
                pixels = area;
            }
        }
        if (!best || atomic_load(&disconnected)) {
            break;
        }
        const uvc_host_stream_config_t config = {
            .event_cb = stream_event,
            .frame_cb = publish_frame,
            .usb = {.dev_addr = connection->address, .uvc_stream_index = connection->index},
            .vs_format = {.h_res = best->h_res, .v_res = best->v_res, .format = UVC_VS_FORMAT_MJPEG},
            .advanced = {
                .number_of_frame_buffers = 2,
                .frame_size = FRAME_CAPACITY,
                .frame_heap_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                .number_of_urbs = 3,
            },
        };
        best->format = UVC_VS_FORMAT_DEFAULT;
        if (uvc_host_stream_open(&config, pdMS_TO_TICKS(1500), &stream) == ESP_OK) {
            if (uvc_host_stream_start(stream) == ESP_OK) {
                break;
            }
            uvc_host_stream_close(stream);
        }
        stream = NULL;
    }
    free(formats);
    return stream;
}

static void camera_connections(void *arg)
{
    camera_connection_t connection;
    for (;;) {
        if (xQueueReceive(connections, &connection, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        atomic_store(&disconnected, false);
        uvc_host_stream_hdl_t stream = open_stream(&connection);
        if (!stream) {
            ESP_LOGW(TAG, "No usable MJPEG mode up to 1280x960 on this camera");
            continue;
        }
        while (!atomic_load(&disconnected)) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        uvc_host_stream_close(stream);
        camera_clear();
    }
}

esp_err_t usb_camera_start(void)
{
    ESP_RETURN_ON_ERROR(camera_prepare(), TAG, "Frame buffer");
    connections = xQueueCreate(8, sizeof(camera_connection_t));
    if (!connections) {
        return ESP_ERR_NO_MEM;
    }
    const usb_host_config_t host = {.intr_flags = ESP_INTR_FLAG_LEVEL1};
    esp_err_t err = usb_host_install(&host);
    if (err == ESP_OK) {
        const uvc_host_driver_config_t driver = {
            .driver_task_stack_size = 4096,
            .driver_task_priority = 5,
            .xCoreID = tskNO_AFFINITY,
            .create_background_task = true,
            .event_cb = driver_event,
        };
        err = uvc_host_install(&driver);
        if (err == ESP_OK) {
            TaskHandle_t worker;
            if (xTaskCreate(camera_connections, "usb-camera", 5120, NULL, 5, &worker) == pdPASS) {
                if (xTaskCreate(host_events, "usb-host", 4096, NULL, 6, NULL) == pdPASS) {
                    return ESP_OK;
                }
                vTaskDelete(worker);
            }
            err = ESP_ERR_NO_MEM;
            uvc_host_uninstall();
        }
        usb_host_uninstall();
    }
    vQueueDelete(connections);
    return err;
}
