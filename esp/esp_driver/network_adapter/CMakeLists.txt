# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

file(READ "main/include/esp_fw_version.h" HEADER_CONTENTS)
set(PROJECT_VERSION_REGEX "#define[ \t]+PROJECT_NAME[ \t]+\"([A-Z]+)\"[ \t\n]+#define[ \t]+PROJECT_VERSION_MAJOR_1[ \t]+([0-9]+)[ \t\n]+#define[ \t]+PROJECT_VERSION_MAJOR_2[ \t]+([0-9]+)[ \t\n]+#define[ \t]+PROJECT_VERSION_MINOR[ \t]+([0-9]+)[ \t\n]+#define[ \t]+PROJECT_REVISION_PATCH_1[ \t]+([0-9]+)[ \t\n]+#define[ \t]+PROJECT_REVISION_PATCH_2[ \t]+([0-9]+)")
string(REGEX MATCH "${PROJECT_VERSION_REGEX}" PROJECT_VERSION_MATCH "${HEADER_CONTENTS}")

if(PROJECT_VERSION_MATCH)
    set(PROJECT_NAME "${CMAKE_MATCH_1}")
    set(PROJECT_VERSION_MAJOR_1 "${CMAKE_MATCH_2}")
    set(PROJECT_VERSION_MAJOR_2 "${CMAKE_MATCH_3}")
    set(PROJECT_VERSION_MINOR "${CMAKE_MATCH_4}")
    set(PROJECT_REVISION_PATCH_1 "${CMAKE_MATCH_5}")
    set(PROJECT_REVISION_PATCH_2 "${CMAKE_MATCH_6}")

    # Construct project version
    set(PROJECT_VER "${PROJECT_NAME}-${PROJECT_VERSION_MAJOR_1}.${PROJECT_VERSION_MAJOR_2}.${PROJECT_VERSION_MINOR}.${PROJECT_REVISION_PATCH_1}.${PROJECT_REVISION_PATCH_2}")

    message(*************************************************************************************)
    message("                    Building ESP-Hosted Firmware version :: ${PROJECT_VER} ")
    message(*************************************************************************************)
else()
    message(FATAL_ERROR "Failed to read project version from main/include/esp_fw_version.h")
endif()

set(PROJECT_VER "${PROJECT_VER}")

# Before ESP-IDF, which rewrites the sdkconfig.
include(${CMAKE_CURRENT_LIST_DIR}/cmake/legacy_pin_config.cmake)
if(DEFINED SDKCONFIG)
    set(ESP_HOSTED_SDKCONFIG "${SDKCONFIG}")
else()
    set(ESP_HOSTED_SDKCONFIG "${CMAKE_CURRENT_LIST_DIR}/sdkconfig")
endif()
esp_hosted_check_pins("${ESP_HOSTED_SDKCONFIG}")
esp_hosted_update_old_sdkconfig("${ESP_HOSTED_SDKCONFIG}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
set(EXCLUDE_COMPONENTS wpa_supplicant)
project(network_adapter)
esp_hosted_warn_custom_pins("${ESP_HOSTED_SDKCONFIG}")
idf_build_set_property(COMPILE_OPTIONS "-fdiagnostics-color=always" APPEND)

# TinyUSB defaults to one OUT packet per transfer even with a larger DMA
# endpoint buffer. Enable short-packet/ZLP-terminated multi-packet reception
# for the S31 HS profile only. Linux Hosted OUT URBs use URB_ZERO_PACKET.
# A build-wide definition reaches the managed TinyUSB component, which
# does not see definitions local to the application component.
if(CONFIG_ESP_USB_HOST_INTERFACE AND CONFIG_IDF_TARGET_ESP32S31 AND
   CONFIG_TINYUSB_VENDOR_EPSIZE GREATER_EQUAL 8192)
    idf_build_set_property(COMPILE_DEFINITIONS "CFG_TUD_VENDOR_RX_NEED_ZLP=1" APPEND)
endif()
