#include "web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "camera.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "led_strip.h"
#include "network.h"
#include "nvs.h"
#include "sdkconfig.h"
#ifdef CONFIG_CAMERA_BOARD_P4C61
#include <dirent.h>
#include <errno.h>
#include "storage.h"
#include "usb_mode.h"
#endif

extern const char dashboard_html_start[] asm("_binary_dashboard_html_start");

static const char *TAG = "dashboard";
#define FLASH_ENABLED (1U << 24)
#define FLASH_COLOR_MASK 0xffffffU
#define LIGHT_SETTLE_US 300000
#define VIDEO_FRAME_GAP_US 70000
#define RECORD_LIMIT_US 60000000

enum {LIGHT_PHOTO = 1, LIGHT_RECORDING = 2};
static led_strip_handle_t led;
static SemaphoreHandle_t light_lock;
static uint32_t flash_settings = FLASH_COLOR_MASK;
static unsigned light_users;
static uint32_t light_color;
static int64_t light_ready_at;
static uint8_t *snapshot_buffer;
static uint8_t *stream_buffer;

// The control and video servers run in separate tasks and share one LED.
static esp_err_t update_light(void)
{
    uint32_t color = light_users && (flash_settings & FLASH_ENABLED) ?
                     flash_settings & FLASH_COLOR_MASK : 0;
    if (!led || color == light_color) {
        return ESP_OK;
    }
    esp_err_t err = led_strip_set_pixel(led, 0, color >> 16, (color >> 8) & 255, color & 255);
    if (err == ESP_OK) {
        err = led_strip_refresh(led);
    }
    if (err == ESP_OK) {
        light_color = color;
        light_ready_at = color ? esp_timer_get_time() + LIGHT_SETTLE_US : 0;
    } else {
        ESP_LOGW(TAG, "Camera light update failed: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t capture_light(unsigned user, bool active, int64_t *after)
{
    xSemaphoreTake(light_lock, portMAX_DELAY);
    if (active) {
        light_users |= user;
    } else {
        light_users &= ~user;
    }
    esp_err_t err = update_light();
    if (err != ESP_OK && active) {
        light_users &= ~user;
        update_light();
    }
    if (after && light_ready_at > *after) {
        *after = light_ready_at;
    }
    xSemaphoreGive(light_lock);
    return err;
}

static esp_err_t error_reply(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, message);
}

static cJSON *read_json(httpd_req_t *req)
{
    char header[8];
    if (httpd_req_get_hdr_value_str(req, "X-Camera-Request", header, sizeof(header)) != ESP_OK ||
        strcmp(header, "1") != 0 || req->content_len == 0 || req->content_len > 512) {
        return NULL;
    }
    char body[513];
    size_t offset = 0;
    while (offset < req->content_len) {
        int received = httpd_req_recv(req, body + offset, req->content_len - offset);
        if (received <= 0) {
            return NULL;
        }
        offset += received;
    }
    body[offset] = 0;
    return cJSON_ParseWithLengthOpts(body, offset + 1, NULL, true);
}

static esp_err_t dashboard(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, dashboard_html_start);
}

static esp_err_t status_get(httpd_req_t *req)
{
    network_status_t wifi;
    network_status(&wifi);
    unsigned width = 0, height = 0;
    bool has_frame = camera_dimensions(&width, &height);
    xSemaphoreTake(light_lock, portMAX_DELAY);
    uint32_t flash = flash_settings;
    xSemaphoreGive(light_lock);
    char board_status[248] = "";
#ifdef CONFIG_CAMERA_BOARD_P4C61
    sdmmc_card_t *card = storage_card();
    unsigned capacity_mib = card ? ((uint64_t)card->csd.capacity * card->csd.sector_size) >> 20 : 0;
    snprintf(board_status, sizeof(board_status),
             ",\"usb\":\"%s\",\"usbReady\":%s,\"sdCard\":%s,\"sdLocal\":%s,"
             "\"sdBusy\":%s,\"sdEjected\":%s,\"sdMiB\":%u",
             usb_mode_name(), usb_mode_ready() ? "true" : "false", card ? "true" : "false",
             storage_local_ready() ? "true" : "false", storage_usb_busy() ? "true" : "false",
             storage_usb_ejected() ? "true" : "false", capacity_mib);
#endif
    char body[556];
    snprintf(body, sizeof(body),
        "{\"camera\":%s,\"width\":%u,\"height\":%u,\"led\":%s,\"flash\":%s,\"color\":\"#%06lx\","
        "\"connected\":%s,\"setup\":%s,\"ip\":\"%s\",\"message\":\"%s\"%s}",
        has_frame ? "true" : "false", width, height, led ? "true" : "false",
        (flash & FLASH_ENABLED) ? "true" : "false",
        (unsigned long)(flash & FLASH_COLOR_MASK), wifi.connected ? "true" : "false",
        wifi.setup ? "true" : "false", wifi.ip, wifi.message, board_status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t join_network(httpd_req_t *req)
{
    cJSON *body = read_json(req);
    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "ssid"));
    const char *password = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "password"));
    size_t ssid_len = ssid ? strlen(ssid) : 0;
    size_t password_len = password ? strlen(password) : 0;
    wifi_config_t config = {0};
    bool valid_password = password && (password_len == 0 ||
        (password_len >= 8 && password_len <= 63) ||
        (password_len == 64 && strspn(password, "0123456789abcdefABCDEF") == 64));
    if (!ssid_len || ssid_len > sizeof(config.sta.ssid) || !valid_password) {
        cJSON_Delete(body);
        return error_reply(req, "400 Bad Request", "Enter a valid SSID and Wi-Fi password.");
    }
    memcpy(config.sta.ssid, ssid, ssid_len);
    memcpy(config.sta.password, password, password_len);
    config.sta.threshold.authmode = password_len ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    cJSON_Delete(body);
    if (!network_join(&config)) {
        return error_reply(req, "503 Service Unavailable", "Wi-Fi is busy. Try again shortly.");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, "Connecting to Wi-Fi.");
}

static esp_err_t save_flash(httpd_req_t *req)
{
    if (!led) {
        return error_reply(req, "503 Service Unavailable", "RGB LED unavailable.");
    }
    cJSON *body = read_json(req);
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(body, "enabled");
    const char *color = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "color"));
    if (!cJSON_IsBool(enabled) || !color || strlen(color) != 7 || color[0] != '#' ||
        strspn(color + 1, "0123456789abcdefABCDEF") != 6) {
        cJSON_Delete(body);
        return error_reply(req, "400 Bad Request", "Expected enabled and an RGB color.");
    }
    uint32_t setting = strtoul(color + 1, NULL, 16) | (cJSON_IsTrue(enabled) ? FLASH_ENABLED : 0);
    cJSON_Delete(body);
    xSemaphoreTake(light_lock, portMAX_DELAY);
    uint32_t previous = flash_settings;
    flash_settings = setting;
    esp_err_t light_err = update_light();
    if (light_err != ESP_OK) {
        flash_settings = previous;
        update_light();
    }
    xSemaphoreGive(light_lock);
    if (light_err != ESP_OK) {
        return error_reply(req, "500 Internal Server Error", "Could not update the camera light.");
    }
    nvs_handle_t settings;
    esp_err_t err = nvs_open("camera", NVS_READWRITE, &settings);
    if (err == ESP_OK) {
        err = nvs_set_u32(settings, "flash", setting);
        if (err == ESP_OK) {
            err = nvs_commit(settings);
        }
        nvs_close(settings);
    }
    return httpd_resp_sendstr(req, err == ESP_OK ? "Flash settings saved." :
                                                  "Flash settings applied for this session.");
}

static esp_err_t snapshot(httpd_req_t *req)
{
    cJSON *body = read_json(req);
    const bool valid = cJSON_IsObject(body);
    const bool save = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "save"));
    cJSON_Delete(body);
    if (!valid) {
        return error_reply(req, "400 Bad Request", "Invalid capture request.");
    }
    if (!camera_ready()) {
        return error_reply(req, "503 Service Unavailable", "No camera frame available.");
    }
    if (save) {
#ifdef CONFIG_CAMERA_BOARD_P4C61
        if (!storage_local_ready()) {
            return error_reply(req, "409 Conflict", "The microSD card is unavailable to the dashboard.");
        }
#else
        return error_reply(req, "400 Bad Request", "SD capture is unavailable on this board.");
#endif
    }

    int64_t after = esp_timer_get_time();
    bool use_light = true;
#ifdef CONFIG_CAMERA_BOARD_P4C61
    use_light = usb_mode_current() != USB_MODE_HOST;
#endif
    if (use_light && capture_light(LIGHT_PHOTO, true, &after) != ESP_OK) {
        return error_reply(req, "500 Internal Server Error", "Could not turn on the flash.");
    }
    int64_t timestamp;
    size_t size = camera_frame(snapshot_buffer, after, 1200, &timestamp);
    if (use_light) {
        capture_light(LIGHT_PHOTO, false, NULL);
    }
    if (!size) {
        return error_reply(req, "503 Service Unavailable", "Timed out waiting for a new camera frame.");
    }
#ifdef CONFIG_CAMERA_BOARD_P4C61
    if (save) {
        char name[PHOTO_NAME_SIZE];
        if (storage_save_photo(snapshot_buffer, size, name) != ESP_OK) {
            return error_reply(req, "500 Internal Server Error", "Couldn't save the photo to microSD.");
        }
        return httpd_resp_sendstr(req, name);
    }
#endif
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"p4-photo.jpg\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)snapshot_buffer, size);
}

#ifdef CONFIG_CAMERA_BOARD_P4C61
static esp_err_t change_usb_mode(httpd_req_t *req)
{
    cJSON *body = read_json(req);
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "mode"));
    usb_mode_t mode = USB_MODE_COUNT;
    if (name && strcmp(name, "webcam") == 0) {
        mode = USB_MODE_WEBCAM;
    } else if (name && strcmp(name, "host") == 0) {
        mode = USB_MODE_HOST;
    } else if (name && strcmp(name, "storage") == 0) {
        mode = USB_MODE_STORAGE;
    }
    cJSON_Delete(body);
    if (mode == USB_MODE_COUNT) {
        return error_reply(req, "400 Bad Request", "Select a USB mode.");
    }
    esp_err_t err = usb_mode_schedule(mode);
    if (err == ESP_ERR_INVALID_STATE) {
        return error_reply(req, "409 Conflict", storage_usb_busy() ?
                           "Eject the microSD drive on your computer first." : "A restart is already pending.");
    }
    if (err != ESP_OK) {
        return error_reply(req, "500 Internal Server Error", "Couldn't schedule the USB mode change.");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, "Restarting the board.");
}

static esp_err_t mount_card(httpd_req_t *req)
{
    cJSON *body = read_json(req);
    const bool valid = cJSON_IsObject(body);
    cJSON_Delete(body);
    if (!valid) {
        return error_reply(req, "400 Bad Request", "Invalid mount request.");
    }
    if (usb_mode_current() == USB_MODE_STORAGE) {
        return error_reply(req, "409 Conflict", "Restart in SD storage mode to detect the card.");
    }
    if (!storage_local_ready() && storage_mount(false) != ESP_OK) {
        return error_reply(req, "503 Service Unavailable", "Couldn't mount the card. Insert a FAT-formatted microSD.");
    }
    return httpd_resp_sendstr(req, "Card mounted.");
}

static esp_err_t photos_get(httpd_req_t *req)
{
    if (!storage_local_ready()) {
        return error_reply(req, "409 Conflict", "The microSD card is unavailable to the dashboard.");
    }
    DIR *dir = opendir(PHOTO_DIR);
    if (!dir && errno != ENOENT) {
        return error_reply(req, "503 Service Unavailable", "Couldn't read the photo folder.");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(result, "photos");
    size_t count = 0;
    struct dirent *entry;
    bool more = false;
    while (items && dir && (entry = readdir(dir))) {
        char path[sizeof(PHOTO_DIR) + PHOTO_NAME_SIZE];
        if (!storage_photo_path(entry->d_name, path)) {
            continue;
        }
        if (count++ == 100) {
            more = true;
            break;
        }
        cJSON *item = cJSON_CreateString(entry->d_name);
        if (!item || !cJSON_AddItemToArray(items, item)) {
            cJSON_Delete(item);
            break;
        }
    }
    if (dir) {
        closedir(dir);
    }
    cJSON_AddBoolToObject(result, "more", more);
    char *json = items ? cJSON_PrintUnformatted(result) : NULL;
    cJSON_Delete(result);
    if (!json) {
        return error_reply(req, "500 Internal Server Error", "Couldn't build the photo list.");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return err;
}

static esp_err_t photo_download(httpd_req_t *req)
{
    if (!storage_local_ready()) {
        return error_reply(req, "409 Conflict", "The microSD card is unavailable to the dashboard.");
    }
    char query[32], name[PHOTO_NAME_SIZE], path[sizeof(PHOTO_DIR) + PHOTO_NAME_SIZE];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK ||
        !storage_photo_path(name, path)) {
        return error_reply(req, "400 Bad Request", "Invalid photo name.");
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        return error_reply(req, "404 Not Found", "This photo couldn't be opened.");
    }
    char disposition[48];
    snprintf(disposition, sizeof(disposition), "attachment; filename=\"%s\"", name);
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", disposition);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = ESP_OK;
    size_t length;
    // Snapshot and downloads share the control server's single request task.
    while (err == ESP_OK && (length = fread(snapshot_buffer, 1, 4096, file))) {
        err = httpd_resp_send_chunk(req, (const char *)snapshot_buffer, length);
    }
    bool failed = ferror(file);
    fclose(file);
    return err == ESP_OK && !failed ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
}
#endif

static esp_err_t stream(httpd_req_t *req)
{
    if (!camera_ready()) {
        return error_reply(req, "503 Service Unavailable", "No camera frame available.");
    }

    httpd_resp_set_type(req, "multipart/x-mixed-replace; boundary=frame");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    int64_t time = 0;
    while (true) {
        size_t size = camera_frame(stream_buffer, time ? time + VIDEO_FRAME_GAP_US : 0, 1500, &time);
        if (!size) {
            break;
        }
        char part[96];
        int len = snprintf(part, sizeof(part), "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n", size);
        if (httpd_resp_send_chunk(req, part, len) != ESP_OK ||
            httpd_resp_send_chunk(req, (const char *)stream_buffer, size) != ESP_OK ||
            httpd_resp_send_chunk(req, "\r\n", 2) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req, "--frame--\r\n"), TAG, "Close stream");
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t record(httpd_req_t *req)
{
    // Port 81 is a different browser origin. Accept recording requests from the dashboard on port 80.
    char host[128], origin[132], dashboard_origin[132];
    if (req->content_len != 0 ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK) {
        return error_reply(req, "403 Forbidden", "Open the dashboard to record video.");
    }
    size_t host_len = strlen(host);
    if (host_len <= 3 || strcmp(host + host_len - 3, ":81") != 0) {
        return error_reply(req, "403 Forbidden", "Open the dashboard to record video.");
    }
    host[host_len - 3] = '\0';
    snprintf(dashboard_origin, sizeof(dashboard_origin), "http://%s", host);
    if (strcmp(origin, dashboard_origin) != 0) {
        return error_reply(req, "403 Forbidden", "Open the dashboard to record video.");
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", dashboard_origin);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
#ifdef CONFIG_CAMERA_BOARD_P4C61
    if (usb_mode_current() == USB_MODE_HOST) {
        return error_reply(req, "409 Conflict", "Switch to the CSI camera to record video.");
    }
#endif
    if (!camera_ready()) {
        return error_reply(req, "503 Service Unavailable", "No camera frame available.");
    }

    int64_t after = esp_timer_get_time();
    if (capture_light(LIGHT_RECORDING, true, &after) != ESP_OK) {
        return error_reply(req, "500 Internal Server Error", "Could not turn on the recording light.");
    }
    httpd_resp_set_type(req, "application/octet-stream");

    // Each JPEG is prefixed with its byte count and elapsed milliseconds, both little-endian.
    esp_err_t err = ESP_OK;
    int64_t first = 0, time;
    while (!first || esp_timer_get_time() - first < RECORD_LIMIT_US) {
        size_t size = camera_frame(stream_buffer, after, 1500, &time);
        if (!size) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        if (!first) {
            first = time;
        }
        if (time - first >= RECORD_LIMIT_US) {
            break;
        }
        uint32_t frame_header[] = {(uint32_t)size, (uint32_t)((time - first) / 1000)};
        err = httpd_resp_send_chunk(req, (const char *)frame_header, sizeof(frame_header));
        if (err == ESP_OK) {
            err = httpd_resp_send_chunk(req, (const char *)stream_buffer, size);
        }
        if (err != ESP_OK) {
            break;
        }
        after = time + VIDEO_FRAME_GAP_US;
    }
    capture_light(LIGHT_RECORDING, false, NULL);
    if (err == ESP_ERR_TIMEOUT && !first) {
        return error_reply(req, "503 Service Unavailable", "Timed out waiting for a camera frame.");
    }
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : err;
}

esp_err_t web_start(void)
{
    snapshot_buffer = heap_caps_malloc(FRAME_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    stream_buffer = heap_caps_malloc(FRAME_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    light_lock = xSemaphoreCreateMutex();
    if (!snapshot_buffer || !stream_buffer || !light_lock) {
        free(snapshot_buffer);
        free(stream_buffer);
        if (light_lock) {
            vSemaphoreDelete(light_lock);
        }
        return ESP_ERR_NO_MEM;
    }
    const led_strip_config_t led_config = {
        .strip_gpio_num = 51,  // Wireless-Tag onboard addressable RGB LED.
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    const led_strip_rmt_config_t led_rmt = {.resolution_hz = 10000000};
    esp_err_t light_err = led_strip_new_rmt_device(&led_config, &led_rmt, &led);
    if (light_err == ESP_OK) {
        light_err = led_strip_clear(led);
    }
    if (light_err != ESP_OK) {
        ESP_LOGW(TAG, "Onboard RGB LED initialization failed: %s", esp_err_to_name(light_err));
        if (led) {
            led_strip_del(led);
            led = NULL;
        }
    }
    nvs_handle_t settings;
    if (nvs_open("camera", NVS_READONLY, &settings) == ESP_OK) {
        nvs_get_u32(settings, "flash", &flash_settings);
        nvs_close(settings);
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_open_sockets = 4;
    config.send_wait_timeout = 4;
    config.recv_wait_timeout = 4;
    config.lru_purge_enable = true;
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = dashboard},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = join_network},
        {.uri = "/api/flash", .method = HTTP_POST, .handler = save_flash},
        {.uri = "/api/photo", .method = HTTP_POST, .handler = snapshot},
#ifdef CONFIG_CAMERA_BOARD_P4C61
        {.uri = "/api/usb", .method = HTTP_POST, .handler = change_usb_mode},
        {.uri = "/api/sd/mount", .method = HTTP_POST, .handler = mount_card},
        {.uri = "/api/sd/photos", .method = HTTP_GET, .handler = photos_get},
        {.uri = "/api/sd/photo", .method = HTTP_GET, .handler = photo_download},
#endif
    };
    config.max_uri_handlers = sizeof(routes) / sizeof(routes[0]);
    httpd_handle_t dashboard_server = NULL, stream_server = NULL;
    esp_err_t err = httpd_start(&dashboard_server, &config);
    for (size_t i = 0; err == ESP_OK && i < sizeof(routes) / sizeof(routes[0]); i++) {
        err = httpd_register_uri_handler(dashboard_server, &routes[i]);
    }
    if (err == ESP_OK) {
        config.server_port = 81;
        config.ctrl_port++;
        config.max_open_sockets = 2;
        err = httpd_start(&stream_server, &config);
    }
    if (err == ESP_OK) {
        const httpd_uri_t video = {.uri = "/stream", .method = HTTP_GET, .handler = stream};
        err = httpd_register_uri_handler(stream_server, &video);
    }
    if (err == ESP_OK) {
        const httpd_uri_t video = {.uri = "/record", .method = HTTP_POST, .handler = record};
        err = httpd_register_uri_handler(stream_server, &video);
    }
    if (err != ESP_OK) {
        if (stream_server) {
            httpd_stop(stream_server);
        }
        if (dashboard_server) {
            httpd_stop(dashboard_server);
        }
        free(snapshot_buffer);
        free(stream_buffer);
        if (led) {
            led_strip_del(led);
            led = NULL;
        }
        vSemaphoreDelete(light_lock);
    }
    return err;
}
