#include "network.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

#ifdef CONFIG_CAMERA_BOARD_P4C61
#include "esp_hosted.h"
#endif

#define GOT_IP BIT0
#define LOST_LINK BIT1
static const char *TAG = "wifi-manager";
static QueueHandle_t requests;
static EventGroupHandle_t events;
static esp_netif_t *sta;
static SemaphoreHandle_t status_lock;
static network_status_t status = {.message = "Starting Wi-Fi"};
static wifi_config_t ap_config;

static void update_status(bool connected, bool setup, const char *ip, const char *message)
{
    xSemaphoreTake(status_lock, portMAX_DELAY);
    status.connected = connected;
    status.setup = setup;
    snprintf(status.ip, sizeof(status.ip), "%s", ip);
    snprintf(status.message, sizeof(status.message), "%s", message);
    xSemaphoreGive(status_lock);
}

void network_status(network_status_t *out)
{
    if (!status_lock) {
        *out = (network_status_t){.message = "Starting Wi-Fi"};
        return;
    }
    xSemaphoreTake(status_lock, portMAX_DELAY);
    *out = status;
    xSemaphoreGive(status_lock);
}

bool network_join(const wifi_config_t *config)
{
    return requests && xQueueSend(requests, config, 0) == pdTRUE;
}

static void handle_network_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupClearBits(events, LOST_LINK);
        xEventGroupSetBits(events, GOT_IP);
    } else {
        xEventGroupClearBits(events, GOT_IP);
        xEventGroupSetBits(events, LOST_LINK);
    }
}

static esp_err_t show_setup(void)
{
    return esp_wifi_set_mode(WIFI_MODE_APSTA);
}

static bool connect_station(const wifi_config_t *config, char ip[16])
{
    esp_wifi_disconnect();
    xEventGroupClearBits(events, GOT_IP | LOST_LINK);
    if (esp_wifi_set_config(WIFI_IF_STA, (wifi_config_t *)config) != ESP_OK ||
        esp_wifi_connect() != ESP_OK) {
        return false;
    }
    if (!(xEventGroupWaitBits(events, GOT_IP, pdFALSE, pdFALSE, pdMS_TO_TICKS(16000)) & GOT_IP)) {
        esp_wifi_disconnect();
        return false;
    }
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(sta, &info) != ESP_OK || !info.ip.addr) {
        return false;
    }
    snprintf(ip, 16, IPSTR, IP2STR(&info.ip));
    return true;
}

static void wifi_task(void *arg)
{
    wifi_config_t saved = {0};
    nvs_handle_t settings;
    const bool has_storage = nvs_open("wifi-manager", NVS_READWRITE, &settings) == ESP_OK;
    if (has_storage) {
        size_t size = sizeof(saved.sta);
        if (nvs_get_blob(settings, "station", &saved.sta, &size) != ESP_OK ||
            size != sizeof(saved.sta)) {
            memset(&saved, 0, sizeof(saved));
        }
    }
    bool connected = false;
    bool setup = true;
    bool pending = saved.sta.ssid[0] != 0;
    update_status(false, true, "", "Join the setup network and enter your Wi-Fi details.");
    wifi_config_t config = saved;
    char ip[16];

    for (;;) {
        if (pending) {
            update_status(false, setup, "", "Connecting to Wi-Fi");
            connected = connect_station(&config, ip);
            pending = false;
            if (connected) {
                const char *message = "Connected";
                if (memcmp(&saved.sta, &config.sta, sizeof(saved.sta)) != 0) {
                    const bool stored = has_storage &&
                        nvs_set_blob(settings, "station", &config.sta, sizeof(config.sta)) == ESP_OK &&
                        nvs_commit(settings) == ESP_OK;
                    message = stored ? "Connected. Credentials saved." : "Connected. Credentials could not be saved.";
                    saved = config;
                }
                update_status(true, setup, ip, message);
                ESP_LOGI(TAG, "Camera dashboard at http://%s/", ip);
                if (setup) {
                    // Keep the setup network up briefly so the browser can show the new IP.
                    vTaskDelay(pdMS_TO_TICKS(15000));
                    setup = esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK;
                    update_status(true, setup, ip, message);
                }
            } else {
                setup = show_setup() == ESP_OK;
                update_status(false, setup, "", "Connection failed. Check the SSID and password.");
            }
        } else if (!connected && !setup) {
            setup = show_setup() == ESP_OK;
            update_status(false, setup, "", "Join the setup network and enter your Wi-Fi details.");
        }

        if (xQueueReceive(requests, &config, pdMS_TO_TICKS(500)) == pdTRUE) {
            pending = true;
        } else if (connected && (xEventGroupGetBits(events) & LOST_LINK)) {
            connected = false;
            setup = show_setup() == ESP_OK;
            config = saved;
            pending = saved.sta.ssid[0] != 0;
        } else if (!connected && saved.sta.ssid[0]) {
            // Give new setup input priority over retrying the last known working network.
            if (xQueueReceive(requests, &config, pdMS_TO_TICKS(20000)) != pdTRUE) {
                config = saved;
            }
            pending = true;
        }
    }
}

esp_err_t network_start(void)
{
    status_lock = xSemaphoreCreateMutex();
    events = xEventGroupCreate();
    if (!status_lock || !events) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Netif init");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Event loop");
    sta = esp_netif_create_default_wifi_sta();
    if (!sta || !esp_netif_create_default_wifi_ap()) {
        return ESP_FAIL;
    }
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                  handle_network_event, NULL), TAG, "Wi-Fi events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                  handle_network_event, NULL), TAG, "IP events");
#ifdef CONFIG_CAMERA_BOARD_P4C61
    // The startup path mounts J11 before either core can use the C61 slot.
    ESP_RETURN_ON_FALSE(esp_hosted_init() == 0, ESP_FAIL, TAG, "ESP-Hosted init");
    ESP_RETURN_ON_FALSE(esp_hosted_connect_to_slave() == 0, ESP_FAIL, TAG, "C61 SDIO connection");
#endif
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "ESP-Hosted radio init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Wi-Fi storage");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "Wi-Fi mode");
    uint8_t mac[6];
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_BASE), TAG, "Board MAC");
    snprintf((char *)ap_config.ap.ssid, sizeof(ap_config.ap.ssid), "P4-Camera-%02X%02X", mac[4], mac[5]);
    ap_config.ap.ssid_len = strlen((const char *)ap_config.ap.ssid);
    nvs_handle_t settings;
    const bool has_storage = nvs_open("wifi-manager", NVS_READWRITE, &settings) == ESP_OK;
    size_t password_size = sizeof(ap_config.ap.password);
    if (!has_storage ||
        nvs_get_str(settings, "setup_key", (char *)ap_config.ap.password, &password_size) != ESP_OK ||
        password_size != 13) {
        snprintf((char *)ap_config.ap.password, sizeof(ap_config.ap.password), "%08" PRIx32 "%04" PRIx32,
                 esp_random(), esp_random() & 0xffff);
        if (has_storage && nvs_set_str(settings, "setup_key", (const char *)ap_config.ap.password) == ESP_OK) {
            nvs_commit(settings);
        }
    }
    if (has_storage) {
        nvs_close(settings);
    }
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_config.ap.max_connection = 2;
    ap_config.ap.channel = 1;
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config), TAG, "Setup network config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Start Wi-Fi");
    ESP_LOGI(TAG, "Setup AP %s password %s at http://192.168.4.1/",
             (char *)ap_config.ap.ssid, (char *)ap_config.ap.password);
    requests = xQueueCreate(1, sizeof(wifi_config_t));
    if (!requests || xTaskCreate(wifi_task, "wifi-manager", 5120, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}


