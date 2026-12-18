cmake_minimum_required(VERSION 3.22)
if(NOT DEFINED IDF_TARGET)
    set(IDF_TARGET esp32p4)
endif()
if(SDKCONFIG_DEFAULTS)
    string(REPLACE "|" ";" SDKCONFIG_DEFAULTS "${SDKCONFIG_DEFAULTS}")
else()
    set(SDKCONFIG_DEFAULTS sdkconfig.defaults sdkconfig.p4)
endif()
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/src")
list(REMOVE_DUPLICATES EXTRA_COMPONENT_DIRS)
set(COMPONENTS src)
# PlatformIO uses its generated component to discover compiler flags.
if(EXISTS "$ENV{IDF_PATH}/components/__pio_env/CMakeLists.txt")
    list(APPEND COMPONENTS __pio_env)
    # Reuse intact registry components across PlatformIO configure passes.
    set(ENV{IDF_COMPONENT_OVERWRITE_MANAGED_COMPONENTS} 0)
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(wt9932p4_camera)

if(CONFIG_CAMERA_BOARD_P4C61 OR TARGET __idf___pio_env)
    # SCons uses one object path per source. Keep the UVC descriptors in
    # TinyUSB itself and prevent the PUBLIC source from reaching consumers.
    idf_component_get_property(tinyusb espressif__tinyusb COMPONENT_LIB)
    idf_component_get_property(uvc_dir espressif__usb_device_uvc COMPONENT_DIR)
    get_target_property(tinyusb_sources ${tinyusb} INTERFACE_SOURCES)
    list(REMOVE_ITEM tinyusb_sources "${uvc_dir}/tusb/usb_descriptors.c")
    set_property(TARGET ${tinyusb} PROPERTY INTERFACE_SOURCES "${tinyusb_sources}")
endif()

if(CONFIG_CAMERA_BOARD_P4C61)
    # Use one TinyUSB stack and select its descriptors before the port starts.
    get_target_property(tinyusb_sources ${tinyusb} SOURCES)
    list(REMOVE_ITEM tinyusb_sources "${uvc_dir}/tusb/usb_descriptors.c")
    set_property(TARGET ${tinyusb} PROPERTY SOURCES "${tinyusb_sources}")
    target_sources(${tinyusb} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/src/usb_mode_descriptors.c")
    target_include_directories(${tinyusb} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/src")
    target_compile_definitions(${tinyusb} PUBLIC CFG_TUD_MSC=1 CFG_TUD_MSC_EP_BUFSIZE=4096)

    # ESP-Hosted 3.1.0 selects the C61 in Kconfig but omits this alias from
    # its host configuration header. The SDIO register header expects it.
    target_compile_definitions(eh_host_mcu_transport PRIVATE EH_HOST_CP_TARGET_ESP32C61=1)
    target_compile_definitions(eh_host_port_idf PRIVATE EH_HOST_CP_TARGET_ESP32C61=1)
endif()

if(TARGET __idf___pio_env)
    if(TARGET eh_host_config)
        # PlatformIO can carry library flags into its separate bootloader build.
        idf_component_get_property(hosted_dir espressif__esp_hosted COMPONENT_DIR)
        set(hosted_header "${hosted_dir}/host/eh_host_config/include/eh_host_port_master_config.h")
        set(hosted_wrapper "${CMAKE_CURRENT_BINARY_DIR}/pio_hosted_config.h")
        file(CONFIGURE OUTPUT "${hosted_wrapper}" CONTENT [=[
#include "sdkconfig.h"
#if defined(CONFIG_ESP_HOSTED_HOST) && !defined(BOOTLOADER_BUILD)
#include "@hosted_header@"
#endif
]=] @ONLY)
        set_property(TARGET eh_host_config PROPERTY INTERFACE_COMPILE_OPTIONS
                     "-include${hosted_wrapper}")
    endif()
endif()
