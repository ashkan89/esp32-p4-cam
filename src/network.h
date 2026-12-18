#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "esp_wifi.h"

typedef struct {
    bool connected;
    bool setup;
    char ip[16];
    char message[96];
} network_status_t;

esp_err_t network_start(void);
bool network_join(const wifi_config_t *config);
void network_status(network_status_t *out);
