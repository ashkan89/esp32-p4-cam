#include "driver/sdmmc_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sd_protocol_defs.h"
#include "soc/sdmmc_periph.h"

// ESP-IDF 5.5's legacy SDMMC driver sends an automatic CMD12 for CMD25.
// On this board that can leave the card in Receive Data state after a write.
// Follow Wireless-Tag's explicit-stop sequence while holding both slots idle.
esp_err_t __real_sdmmc_host_do_transaction(int slot, sdmmc_command_t *cmd);
esp_err_t __real_sdmmc_host_start_command(int slot, sdmmc_hw_cmd_t cmd, uint32_t arg);
esp_err_t __wrap_sdmmc_host_do_transaction(int slot, sdmmc_command_t *cmd);
esp_err_t __wrap_sdmmc_host_start_command(int slot, sdmmc_hw_cmd_t cmd, uint32_t arg);

static StaticSemaphore_t transaction_lock_storage;
static SemaphoreHandle_t transaction_lock;
static portMUX_TYPE lock_init = portMUX_INITIALIZER_UNLOCKED;
static _Thread_local bool explicit_stop;
static _Thread_local bool write_started;

esp_err_t __wrap_sdmmc_host_start_command(int slot, sdmmc_hw_cmd_t cmd, uint32_t arg)
{
    if (explicit_stop && slot == SDMMC_HOST_SLOT_0 && cmd.cmd_index == MMC_WRITE_BLOCK_MULTIPLE) {
        cmd.send_auto_stop = 0;
        esp_err_t err = __real_sdmmc_host_start_command(slot, cmd, arg);
        write_started = err == ESP_OK;
        return err;
    }
    return __real_sdmmc_host_start_command(slot, cmd, arg);
}

esp_err_t __wrap_sdmmc_host_do_transaction(int slot, sdmmc_command_t *cmd)
{
    portENTER_CRITICAL(&lock_init);
    if (transaction_lock == NULL) {
        transaction_lock = xSemaphoreCreateMutexStatic(&transaction_lock_storage);
    }
    SemaphoreHandle_t lock = transaction_lock;
    portEXIT_CRITICAL(&lock_init);
    if (lock == NULL || xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }

    explicit_stop = slot == SDMMC_HOST_SLOT_0 && cmd->opcode == MMC_WRITE_BLOCK_MULTIPLE;
    write_started = false;
    esp_err_t err = __real_sdmmc_host_do_transaction(slot, cmd);
    explicit_stop = false;
    if (write_started) {
        sdmmc_command_t stop = {
            .opcode = MMC_STOP_TRANSMISSION,
            .flags = SCF_CMD_AC | SCF_RSP_R1B | SCF_WAIT_BUSY,
            .timeout_ms = cmd->timeout_ms,
        };
        esp_err_t stop_err = __real_sdmmc_host_do_transaction(slot, &stop);
        if (err == ESP_OK && cmd->error == ESP_OK) {
            err = stop_err == ESP_OK ? stop.error : stop_err;
        }
    }
    xSemaphoreGive(lock);
    return err;
}
