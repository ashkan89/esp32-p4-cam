#include "storage.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_check.h"
#include "esp_random.h"
#include "esp_vfs_fat.h"

#define MOUNT_POINT "/sdcard"

static const char *TAG = "microsd";
static sdmmc_card_t *local_card;
static sdmmc_card_t export_card;
static bool raw_open;

esp_err_t storage_mount(bool usb_export)
{
    if (local_card || raw_open) {
        return ESP_ERR_INVALID_STATE;
    }

    // The C61 uses SDMMC slot 1. Wireless-Tag's coexistence configuration
    // connects the microSD to SPI2 using its SD clock, CMD, DAT0 and DAT3.
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    const spi_bus_config_t bus = {
        .mosi_io_num = 44,
        .miso_io_num = 39,
        .sclk_io_num = 43,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(host.slot, &bus, SPI_DMA_CH_AUTO), TAG, "SD bus");
    sdspi_device_config_t device = SDSPI_DEVICE_CONFIG_DEFAULT();
    device.host_id = host.slot;
    device.gpio_cs = 42;

    esp_err_t err;
    if (usb_export) {
        // The PC owns the raw card. Leave its filesystem entirely unmounted.
        sdspi_dev_handle_t handle;
        err = sdspi_host_init();
        if (err == ESP_OK) {
            err = sdspi_host_init_device(&device, &handle);
            if (err == ESP_OK) {
                host.slot = handle;
                err = sdmmc_card_init(&host, &export_card);
                if (err == ESP_OK && export_card.csd.sector_size == 512) {
                    raw_open = true;
                    return ESP_OK;
                }
                sdspi_host_remove_device(handle);
                if (err == ESP_OK) {
                    err = ESP_ERR_NOT_SUPPORTED;
                }
            }
            sdspi_host_deinit();
        }
    } else {
        const esp_vfs_fat_mount_config_t config = {
            .max_files = 4,
            .format_if_mount_failed = false,
        };
        err = esp_vfs_fat_sdspi_mount(MOUNT_POINT, &host, &device, &config, &local_card);
        if (err == ESP_OK) {
            return ESP_OK;
        }
    }
    spi_bus_free(device.host_id);
    return err;
}

sdmmc_card_t *storage_card(void)
{
    return raw_open ? &export_card : local_card;
}

bool storage_local_ready(void)
{
    return local_card != NULL;
}

bool storage_photo_path(const char *name, char path[sizeof(PHOTO_DIR) + PHOTO_NAME_SIZE])
{
    // Accept only the generated 8.3 JPEG names.
    if (!name || strlen(name) != PHOTO_NAME_SIZE - 1 || name[0] != 'P' ||
        strncmp(name + 8, ".JPG", 4) != 0 || strspn(name + 1, "0123456789ABCDEF") != 7) {
        return false;
    }
    snprintf(path, sizeof(PHOTO_DIR) + PHOTO_NAME_SIZE, "%s/%s", PHOTO_DIR, name);
    return true;
}

esp_err_t storage_save_photo(const uint8_t *data, size_t size, char name[PHOTO_NAME_SIZE])
{
    if (!storage_local_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (mkdir(PHOTO_DIR, 0775) != 0 && errno != EEXIST) {
        return ESP_FAIL;
    }
    for (unsigned attempt = 0; attempt < 4; attempt++) {
        char path[sizeof(PHOTO_DIR) + PHOTO_NAME_SIZE];
        snprintf(name, PHOTO_NAME_SIZE, "P%07" PRIX32 ".JPG", esp_random() & 0xfffffff);
        storage_photo_path(name, path);
        int file = open(path, O_WRONLY | O_CREAT | O_EXCL, 0664);
        if (file < 0) {
            if (errno == EEXIST) {
                continue;
            }
            return ESP_FAIL;
        }
        bool written = write(file, data, size) == (ssize_t)size && fsync(file) == 0;
        if (close(file) != 0 || !written) {
            unlink(path);
            return ESP_FAIL;
        }
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}
