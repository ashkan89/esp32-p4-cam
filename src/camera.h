#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define FRAME_WIDTH 1280
#define FRAME_HEIGHT 960
#define FRAME_CAPACITY (768 * 1024)

esp_err_t camera_start(void);
esp_err_t camera_prepare(void);
void camera_publish(const uint8_t *data, size_t size, unsigned width, unsigned height);
void camera_clear(void);
bool camera_dimensions(unsigned *width, unsigned *height);
size_t camera_frame(uint8_t *out, int64_t after_us, int timeout_ms, int64_t *timestamp);
bool camera_ready(void);
esp_err_t webcam_start(void);
