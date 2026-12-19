set(app_sources "main.c" "camera.c")
if(CONFIG_CAMERA_WIFI)
    list(APPEND app_sources "network.c" "web.c")
    set(web_resources EMBED_TXTFILES "dashboard.html")
endif()
if(CONFIG_CAMERA_BOARD_P4C61)
    list(APPEND app_sources "usb_mode.c" "usb_camera.c" "storage.c" "storage_sdmmc.c" "storage_usb.c")
endif()
idf_component_register(SRCS ${app_sources} INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_gpio esp_driver_jpeg esp_timer esp_wifi esp_event
                  esp_http_server esp_netif nvs_flash fatfs sdmmc esp_driver_sdmmc esp_hw_support
                  usb espressif__tinyusb
    ${web_resources})

if(CONFIG_CAMERA_BOARD_P4C61)
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=sdmmc_host_do_transaction"
        "-Wl,--wrap=sdmmc_host_start_command")
endif()
