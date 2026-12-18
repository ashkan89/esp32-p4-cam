#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdmmc_cmd.h"

#define PHOTO_DIR "/sdcard/PHOTOS"
#define PHOTO_NAME_SIZE 13

esp_err_t storage_mount(bool usb_export);
sdmmc_card_t *storage_card(void);
bool storage_local_ready(void);
bool storage_photo_path(const char *name, char path[sizeof(PHOTO_DIR) + PHOTO_NAME_SIZE]);
esp_err_t storage_save_photo(const uint8_t *data, size_t size, char name[PHOTO_NAME_SIZE]);

esp_err_t storage_usb_start(sdmmc_card_t *card);
bool storage_usb_claim_restart(void);
void storage_usb_cancel_restart(void);
bool storage_usb_busy(void);
bool storage_usb_ejected(void);
