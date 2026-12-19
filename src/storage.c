#include "storage.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_ldo_regulator.h"
#include "esp_random.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MOUNT_POINT "/sdcard"
#define SD_LDO_CHANNEL 4
#define SD_POWER_SETTLE_MS 50
#define SD_POWER_OFF_MS 250

static const char *TAG = "microsd";
static sdmmc_card_t *local_card;
static sdmmc_card_t export_card;
static bool raw_open;
static const esp_vfs_fat_mount_config_t fat_config = {
    .max_files = 4,
    .format_if_mount_failed = false,
};

static esp_err_t init_raw_card(const sdmmc_host_t *host)
{
    // USB Mass Storage gives the PC exclusive access to the whole card.
    esp_err_t err = sdmmc_card_init(host, &export_card);
    if (err == ESP_OK && export_card.csd.sector_size != 512) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    raw_open = err == ESP_OK;
    return err;
}

static esp_err_t mount_sdmmc(bool usb_export, int frequency_khz, sdmmc_card_t **card)
{
    // J11 uses the slot 0 IOMUX (CLK/CMD 43/44, DAT0-3 39-42).
    // ESP-Hosted uses slot 1 for the C61.
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.flags = SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_DEINIT_ARG;
    host.max_freq_khz = frequency_khz;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    if (!usb_export) {
        return esp_vfs_fat_sdmmc_mount(MOUNT_POINT, &host, &slot, &fat_config, card);
    }

    ESP_RETURN_ON_ERROR(sdmmc_host_init(), TAG, "SDMMC host init");
    ESP_RETURN_ON_ERROR(sdmmc_host_init_slot(host.slot, &slot), TAG, "SDMMC card slot init");
    esp_err_t err = init_raw_card(&host);
    if (err != ESP_OK) {
        sdmmc_host_deinit_slot(host.slot);
    }
    return err;
}

static esp_err_t power_off_card(esp_ldo_channel_handle_t ldo)
{
    // Switch out of 3.3 V bypass before disabling the regulator, so the card
    // can leave SPI mode or recover from a transfer that survived a host reset.
    esp_err_t err = esp_ldo_channel_adjust_voltage(ldo, 1800);
    esp_err_t release = esp_ldo_release_channel(ldo);
    return err == ESP_OK ? release : err;
}

esp_err_t storage_mount(bool usb_export)
{
    if (local_card || raw_open) {
        return ESP_ERR_INVALID_STATE;
    }

    // Float the card pins while J11 and its pull-ups are unpowered.
    const gpio_config_t float_pins = {
        .pin_bit_mask = BIT64(GPIO_NUM_39) | BIT64(GPIO_NUM_40) | BIT64(GPIO_NUM_41) |
                        BIT64(GPIO_NUM_42) | BIT64(GPIO_NUM_43) | BIT64(GPIO_NUM_44),
        .mode = GPIO_MODE_INPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&float_pins), TAG, "SD pins before power cycle");
    const esp_ldo_channel_config_t power = {
        .chan_id = SD_LDO_CHANNEL,
        .voltage_mv = 1800,
        .flags.adjustable = true,
    };
    esp_ldo_channel_handle_t ldo;
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&power, &ldo), TAG, "SD power control");
    ESP_RETURN_ON_ERROR(power_off_card(ldo), TAG, "SD power off");

    const int frequencies[] = {SDMMC_FREQ_HIGHSPEED, SDMMC_FREQ_DEFAULT};
    esp_err_t err = ESP_FAIL;
    for (unsigned attempt = 0; attempt < sizeof(frequencies) / sizeof(frequencies[0]); attempt++) {
        vTaskDelay(pdMS_TO_TICKS(SD_POWER_OFF_MS));
        ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&power, &ldo), TAG, "SD power control");
        err = esp_ldo_channel_adjust_voltage(ldo, 3300);
        if (err != ESP_OK) {
            esp_ldo_release_channel(ldo);
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(SD_POWER_SETTLE_MS));

        sdmmc_card_t *mounted_card = NULL;
        err = mount_sdmmc(usb_export, frequencies[attempt], &mounted_card);
        if (err == ESP_OK) {
            // Keep the LDO acquired for as long as the card is in use.
            local_card = mounted_card;
            const sdmmc_card_t *card = storage_card();
            ESP_LOGI(TAG, "%s %s: %" PRIu32 " MiB, %u-bit SDMMC at %d kHz",
                     usb_export ? "Opened for USB" : "Mounted", card->cid.name,
                     (uint32_t)(((uint64_t)card->csd.capacity * card->csd.sector_size) >> 20),
                     1U << card->log_bus_width, card->real_freq_khz);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "SDMMC at up to %d kHz: %s", frequencies[attempt], esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(gpio_config(&float_pins), TAG, "SD pins after failed mount");
        ESP_RETURN_ON_ERROR(power_off_card(ldo), TAG, "SD power off");
        if (err == ESP_ERR_NO_MEM || err == ESP_ERR_NOT_SUPPORTED) {
            break;
        }
    }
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
