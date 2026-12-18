#include "camera.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "driver/jpeg_encode.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_caps.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "esp_video_ioctl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "linux/videodev2.h"
#include "usb_device_uvc.h"

#define CAPTURE_BUFFERS 3
#ifdef ESP_VIDEO_JPEG_DEVICE_YUV420
// Feed the ISP's YUV directly to JPEG on P4 rev 3.x to reduce PSRAM traffic.
#define CAPTURE_FORMAT V4L2_PIX_FMT_YUV420
#define JPEG_INPUT JPEG_ENCODE_IN_FORMAT_YUV420
#define JPEG_SUBSAMPLING JPEG_DOWN_SAMPLING_YUV420
#define RAW_SIZE (FRAME_WIDTH * FRAME_HEIGHT * 3 / 2)
#else
#define CAPTURE_FORMAT V4L2_PIX_FMT_RGB565
#define JPEG_INPUT JPEG_ENCODE_IN_FORMAT_RGB565
#define JPEG_SUBSAMPLING JPEG_DOWN_SAMPLING_YUV422
#define RAW_SIZE (FRAME_WIDTH * FRAME_HEIGHT * 2)
#endif

#define CSI_WARMUP_US 300000
#define WEBCAM_FRAME_MS (1000 / CONFIG_UVC_CAM1_FRAMERATE)

_Static_assert(CONFIG_UVC_CAM1_FRAMESIZE_WIDTH == FRAME_WIDTH &&
               CONFIG_UVC_CAM1_FRAMESIZE_HEIGT == FRAME_HEIGHT,
               "UVC dimensions must match the camera output");

static const char *TAG = "camera";
static SemaphoreHandle_t frame_lock;
static jpeg_encoder_handle_t jpeg;
static uint8_t *latest, *encoded;
static size_t encoded_capacity, latest_size;
static int64_t latest_time;
static unsigned latest_width, latest_height;
static int capture_fd = -1;
static void *raw[CAPTURE_BUFFERS];

esp_err_t camera_prepare(void)
{
    if (frame_lock) {
        return ESP_OK;
    }
    latest = heap_caps_malloc(FRAME_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!latest) {
        return ESP_ERR_NO_MEM;
    }
    frame_lock = xSemaphoreCreateMutex();
    if (!frame_lock) {
        free(latest);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void camera_publish(const uint8_t *data, size_t size, unsigned width, unsigned height)
{
    if (!size || size > FRAME_CAPACITY) {
        return;
    }
    xSemaphoreTake(frame_lock, portMAX_DELAY);
    memcpy(latest, data, size);
    latest_size = size;
    latest_time = esp_timer_get_time();
    latest_width = width;
    latest_height = height;
    xSemaphoreGive(frame_lock);
}

void camera_clear(void)
{
    xSemaphoreTake(frame_lock, portMAX_DELAY);
    latest_size = 0;
    xSemaphoreGive(frame_lock);
}

static void capture_task(void *arg)
{
    const jpeg_encode_cfg_t cfg = {
        .width = FRAME_WIDTH, .height = FRAME_HEIGHT,
        .src_type = JPEG_INPUT,
        .sub_sample = JPEG_SUBSAMPLING,
        .image_quality = 82,
    };
    const int64_t ready_at = esp_timer_get_time() + CSI_WARMUP_US;
    bool encode_next = true;
    for (;;) {
        struct v4l2_buffer buf = {
            .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
            .memory = V4L2_MEMORY_MMAP,
        };
        if (ioctl(capture_fd, VIDIOC_DQBUF, &buf) < 0) {
            ESP_LOGW(TAG, "Waiting for CSI frames (errno %d)", errno);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        uint32_t length = 0;
        if (buf.index < CAPTURE_BUFFERS && buf.bytesused == RAW_SIZE &&
            !(buf.flags & V4L2_BUF_FLAG_ERROR) && esp_timer_get_time() >= ready_at) {
            // The OV5647 delivers 45 fps. Encoding every other frame gives a steady
            // cadence with headroom for the 20 fps USB endpoint.
            if (encode_next) {
                esp_err_t err = jpeg_encoder_process(jpeg, &cfg, raw[buf.index], RAW_SIZE,
                                                     encoded, encoded_capacity, &length);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "JPEG encode failed: %s", esp_err_to_name(err));
                    length = 0;
                }
            }
            encode_next = !encode_next;
        }

        if (ioctl(capture_fd, VIDIOC_QBUF, &buf) < 0) {
            ESP_LOGE(TAG, "CSI buffer requeue failed (errno %d)", errno);
            break;
        }
        if (length >= 4 && length <= encoded_capacity && encoded[0] == 0xff && encoded[1] == 0xd8 &&
            encoded[length - 2] == 0xff && encoded[length - 1] == 0xd9) {
            camera_publish(encoded, length, FRAME_WIDTH, FRAME_HEIGHT);
        } else if (length) {
            ESP_LOGW(TAG, "Discarding incomplete CSI JPEG (%" PRIu32 " bytes)", length);
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(capture_fd, VIDIOC_STREAMOFF, &type);
    close(capture_fd);
    camera_clear();
    vTaskDelete(NULL);
}

esp_err_t camera_start(void)
{
    ESP_RETURN_ON_ERROR(camera_prepare(), TAG, "Frame buffer");
    // The TINY boards enable the CSI module via IO0.
    ESP_RETURN_ON_ERROR(gpio_set_direction(GPIO_NUM_0, GPIO_MODE_OUTPUT), TAG, "CSI enable GPIO");
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_NUM_0, 1), TAG, "CSI enable level");
    vTaskDelay(pdMS_TO_TICKS(100));
    const esp_video_init_csi_config_t csi = {
        .sccb_config = {
            .init_sccb = true,
            .i2c_config = {.port = 0, .scl_pin = GPIO_NUM_8, .sda_pin = GPIO_NUM_7},
            .freq = 100000,
        },
        .reset_pin = -1,
        .pwdn_pin = -1,
    };
    const esp_video_init_config_t cfg = {.csi = &csi};
    ESP_RETURN_ON_ERROR(esp_video_init_with_flags(&cfg, ESP_VIDEO_INIT_FLAGS_MIPI_CSI |
                                               ESP_VIDEO_INIT_FLAGS_ISP), TAG, "OV5647 probe");

    capture_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (capture_fd < 0) {
        return ESP_FAIL;
    }

    esp_err_t result = ESP_FAIL;
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    bool streaming = false;
    struct timeval timeout = {.tv_sec = 1};
    struct v4l2_format format = {
        .type = type,
        .fmt.pix = {.width = FRAME_WIDTH, .height = FRAME_HEIGHT, .pixelformat = CAPTURE_FORMAT},
    };
    if (ioctl(capture_fd, VIDIOC_S_DQBUF_TIMEOUT, &timeout) < 0 ||
        ioctl(capture_fd, VIDIOC_S_FMT, &format) < 0 ||
        format.fmt.pix.width != FRAME_WIDTH || format.fmt.pix.height != FRAME_HEIGHT ||
        format.fmt.pix.pixelformat != CAPTURE_FORMAT) {
        ESP_LOGE(TAG, "CSI could not set the %dx%d JPEG input format", FRAME_WIDTH, FRAME_HEIGHT);
        goto fail;
    }

    struct v4l2_requestbuffers request = {
        .count = CAPTURE_BUFFERS, .type = type, .memory = V4L2_MEMORY_MMAP,
    };
    if (ioctl(capture_fd, VIDIOC_REQBUFS, &request) < 0 || request.count != CAPTURE_BUFFERS) {
        goto fail;
    }
    for (unsigned i = 0; i < request.count; i++) {
        struct v4l2_buffer buf = {.index = i, .type = type, .memory = request.memory};
        if (ioctl(capture_fd, VIDIOC_QUERYBUF, &buf) < 0 || buf.length < RAW_SIZE) {
            goto fail;
        }
        raw[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, capture_fd, buf.m.offset);
        if (!raw[i] || raw[i] == MAP_FAILED || ioctl(capture_fd, VIDIOC_QBUF, &buf) < 0) {
            goto fail;
        }
    }

    const jpeg_encode_engine_cfg_t engine_cfg = {.timeout_ms = 100};
    const jpeg_encode_memory_alloc_cfg_t output_cfg = {.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER};
    if (jpeg_new_encoder_engine(&engine_cfg, &jpeg) != ESP_OK) {
        goto fail;
    }
    encoded = jpeg_alloc_encoder_mem(FRAME_CAPACITY, &output_cfg, &encoded_capacity);
    if (!encoded) {
        result = ESP_ERR_NO_MEM;
        goto fail;
    }
    if (ioctl(capture_fd, VIDIOC_STREAMON, &type) < 0) {
        goto fail;
    }
    streaming = true;
    if (xTaskCreate(capture_task, "csi-jpeg", 6144, NULL, 5, NULL) != pdPASS) {
        result = ESP_ERR_NO_MEM;
        goto fail;
    }
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "Camera setup failed (errno %d)", errno);
    if (streaming) {
        ioctl(capture_fd, VIDIOC_STREAMOFF, &type);
    }
    close(capture_fd);
    esp_video_deinit();
    if (jpeg) {
        jpeg_del_encoder_engine(jpeg);
    }
    free(encoded);
    return result;
}

bool camera_dimensions(unsigned *width, unsigned *height)
{
    if (!frame_lock) {
        return false;
    }
    xSemaphoreTake(frame_lock, portMAX_DELAY);
    bool ready = latest_size && esp_timer_get_time() - latest_time < 2000000;
    *width = ready ? latest_width : 0;
    *height = ready ? latest_height : 0;
    xSemaphoreGive(frame_lock);
    return ready;
}

bool camera_ready(void)
{
    unsigned width, height;
    return camera_dimensions(&width, &height);
}

size_t camera_frame(uint8_t *out, int64_t after_us, int timeout_ms, int64_t *timestamp)
{
    if (!frame_lock) {
        return 0;
    }
    const int64_t deadline = esp_timer_get_time() + timeout_ms * 1000LL;
    do {
        xSemaphoreTake(frame_lock, portMAX_DELAY);
        if (latest_size && latest_time > after_us && esp_timer_get_time() - latest_time < 2000000) {
            const size_t size = latest_size;
            memcpy(out, latest, size);
            *timestamp = latest_time;
            xSemaphoreGive(frame_lock);
            return size;
        }
        xSemaphoreGive(frame_lock);
        vTaskDelay(pdMS_TO_TICKS(10));
    } while (esp_timer_get_time() < deadline);
    return 0;
}

static uvc_fb_t usb_frame;
static int64_t usb_timestamp;

static esp_err_t webcam_open(uvc_format_t format, int width, int height, int rate, void *ctx)
{
    return format == UVC_FORMAT_JPEG && width == FRAME_WIDTH && height == FRAME_HEIGHT
        ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

static void webcam_close(void *ctx)
{
}

static uvc_fb_t *webcam_get(void *ctx)
{
    usb_frame.len = camera_frame(usb_frame.buf, usb_timestamp, WEBCAM_FRAME_MS, &usb_timestamp);
    usb_frame.timestamp.tv_sec = usb_timestamp / 1000000;
    usb_frame.timestamp.tv_usec = usb_timestamp % 1000000;
    return usb_frame.len ? &usb_frame : NULL;
}

static void webcam_return(uvc_fb_t *frame, void *ctx)
{
    // UVC consumes this private copy before requesting the next one.
}

esp_err_t webcam_start(void)
{
    usb_frame = (uvc_fb_t){
        .buf = heap_caps_malloc(FRAME_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
        .width = FRAME_WIDTH, .height = FRAME_HEIGHT, .format = UVC_FORMAT_JPEG,
    };
    uint8_t *transfer = heap_caps_malloc(FRAME_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_err_t err = ESP_ERR_NO_MEM;
    if (usb_frame.buf && transfer) {
        uvc_device_config_t config = {
            .start_cb = webcam_open, .stop_cb = webcam_close,
            .fb_get_cb = webcam_get, .fb_return_cb = webcam_return,
            .uvc_buffer = transfer, .uvc_buffer_size = FRAME_CAPACITY,
        };
        err = uvc_device_config(0, &config);
        if (err == ESP_OK) {
            err = uvc_device_init();
        }
        if (err == ESP_OK) {
            return ESP_OK;
        }
    }
    free(transfer);
    free(usb_frame.buf);
    return err;
}




