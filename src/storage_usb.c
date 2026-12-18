#include "storage.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_private/usb_phy.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tusb.h"

#define SECTOR_SIZE 512
#define SCSI_SYNC_CACHE_10 0x35
#define SCSI_SYNC_CACHE_16 0x91

typedef enum {
    MEDIA_AVAILABLE,
    MEDIA_IN_USE,
    MEDIA_EJECTED,
    MEDIA_RESTARTING,
} media_state_t;

static atomic_int media_state;
static int restart_previous_state;
static usb_phy_handle_t phy;
static sdmmc_card_t *exported_card;

bool storage_usb_busy(void)
{
    return atomic_load(&media_state) == MEDIA_IN_USE;
}

bool storage_usb_ejected(void)
{
    return atomic_load(&media_state) == MEDIA_EJECTED;
}

bool storage_usb_claim_restart(void)
{
    int previous = atomic_load(&media_state);
    while (previous == MEDIA_AVAILABLE || previous == MEDIA_EJECTED) {
        if (atomic_compare_exchange_weak(&media_state, &previous, MEDIA_RESTARTING)) {
            restart_previous_state = previous;
            return true;
        }
    }
    return false;
}

void storage_usb_cancel_restart(void)
{
    atomic_store(&media_state, restart_previous_state);
}

static bool media_ready(uint8_t lun)
{
    if (lun == 0 && exported_card) {
        int available = MEDIA_AVAILABLE;
        if (atomic_compare_exchange_strong(&media_state, &available, MEDIA_IN_USE) ||
            available == MEDIA_IN_USE) {
            return true;
        }
    }
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3a, 0);
    return false;
}

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor[8], uint8_t product[16], uint8_t rev[4])
{
    memcpy(vendor, "WTAG    ", 8);
    memcpy(product, "P4 microSD      ", 16);
    memcpy(rev, "1.00", 4);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
    return media_ready(lun);
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *blocks, uint16_t *block_size)
{
    *blocks = media_ready(lun) ? exported_card->csd.capacity : 0;
    *block_size = SECTOR_SIZE;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power, bool start, bool eject)
{
    if (lun != 0 || !eject) {
        return true;
    }
    if (start) {
        int ejected = MEDIA_EJECTED;
        atomic_compare_exchange_strong(&media_state, &ejected, MEDIA_AVAILABLE);
        return media_ready(lun);
    }
    int state = atomic_load(&media_state);
    while (state != MEDIA_RESTARTING &&
           !atomic_compare_exchange_weak(&media_state, &state, MEDIA_EJECTED)) {
    }
    return true;
}

static bool check_range(uint8_t lun, uint32_t lba, uint32_t offset, uint32_t size)
{
    if (!media_ready(lun)) {
        return false;
    }
    // The TinyUSB buffer is a multiple of the card's logical block size.
    if (offset % SECTOR_SIZE || !size || size % SECTOR_SIZE ||
        (uint64_t)lba + offset / SECTOR_SIZE + size / SECTOR_SIZE > exported_card->csd.capacity) {
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0);
        return false;
    }
    return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t size)
{
    if (!check_range(lun, lba, offset, size)) {
        return -1;
    }
    if (sdmmc_read_sectors(exported_card, buffer, lba + offset / SECTOR_SIZE,
                           size / SECTOR_SIZE) == ESP_OK) {
        return size;
    }
    tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x11, 0);
    return -1;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t size)
{
    if (!check_range(lun, lba, offset, size)) {
        return -1;
    }
    if (sdmmc_write_sectors(exported_card, buffer, lba + offset / SECTOR_SIZE,
                            size / SECTOR_SIZE) == ESP_OK) {
        return size;
    }
    tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x0c, 0);
    return -1;
}

int32_t tud_msc_scsi_cb(uint8_t lun, const uint8_t command[16], void *buffer, uint16_t size)
{
    if (command[0] == SCSI_SYNC_CACHE_10 || command[0] == SCSI_SYNC_CACHE_16) {
        // The block writes finish before acknowledging WRITE(10).
        return 0;
    }
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0);
    return -1;
}

static void storage_device_task(void *arg)
{
    for (;;) {
        tud_task();
    }
}

esp_err_t storage_usb_start(sdmmc_card_t *card)
{
    exported_card = card;
    const usb_phy_config_t config = {
        .controller = USB_PHY_CTRL_OTG,
        .otg_mode = USB_OTG_MODE_DEVICE,
        .otg_speed = USB_PHY_SPEED_HIGH,
        .target = USB_PHY_TARGET_INT,
    };
    esp_err_t err = usb_new_phy(&config, &phy);
    if (err != ESP_OK) {
        return err;
    }
    if (!tusb_init()) {
        usb_del_phy(phy);
        return ESP_FAIL;
    }
    if (xTaskCreate(storage_device_task, "usb-storage", 6144, NULL, 5, NULL) != pdPASS) {
        tusb_deinit(1);
        usb_del_phy(phy);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
