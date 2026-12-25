# SPDX-License-Identifier: Apache-2.0
#
# Stop the build if the sdkconfig was made for other pins than the current
# pin layout.
#
# Kconfig drops saved pins unless "Custom GPIOs" is selected, and older
# releases had some pins fixed in the source. A rebuild with such an sdkconfig
# would move the pins without a message. Firmware on the wrong pins has no link
# to the host, and OTA cannot repair that.
#
# esp_hosted_check_pins() runs before project(), which rewrites the sdkconfig.
# It does not change the file, so the build stops until the file is removed.
# esp_hosted_update_old_sdkconfig() lets an old sdkconfig with the current pins
# build. esp_hosted_warn_custom_pins() runs after project().
#
# Script mode for tests:
#   cmake -DESP_HOSTED_SDKCONFIG=<path> -P legacy_pin_config.cmake

cmake_policy(VERSION 3.16)

set(_EH_SPI_NAMES CS CLK MOSI MISO Handshake "Data Ready")
set(_EH_SPI_SYMBOLS ESP_HOSTED_SPI_GPIO_CS ESP_HOSTED_SPI_GPIO_SCLK
    ESP_HOSTED_SPI_GPIO_MOSI ESP_HOSTED_SPI_GPIO_MISO
    ESP_SPI_GPIO_HANDSHAKE ESP_SPI_GPIO_DATA_READY)
set(_EH_SPI_NEW_esp32    13 14 15 2 21 22)
set(_EH_SPI_NEW_esp32c2  10 6 7 2 3 1)
set(_EH_SPI_NEW_esp32c3  10 6 7 2 8 3)
set(_EH_SPI_NEW_esp32c5  13 9 10 8 23 24)
set(_EH_SPI_NEW_esp32c6  23 19 18 20 7 6)
set(_EH_SPI_NEW_esp32c61 23 26 25 27 6 5)
set(_EH_SPI_NEW_esp32s2  10 12 11 13 2 4)
set(_EH_SPI_NEW_esp32s3  10 12 11 13 2 4)
set(_EH_SPI_NEW_esp32s31 23 20 21 22 3 18)

# Bus pins were fixed in spi_slave_api.c, the other two are old defaults.
set(_EH_SPI_OLD_esp32_2  15 14 13 12 2 4)
set(_EH_SPI_OLD_esp32_3  5 18 23 19 2 4)
set(_EH_SPI_OLD_esp32c2  10 6 7 2 3 4)
set(_EH_SPI_OLD_esp32c3  10 6 7 2 3 4)
set(_EH_SPI_OLD_esp32c5  10 6 7 2 3 4)
set(_EH_SPI_OLD_esp32c6  10 6 7 2 3 4)
set(_EH_SPI_OLD_esp32c61 8 6 7 2 3 4)
set(_EH_SPI_OLD_esp32s2  10 12 11 13 2 4)
set(_EH_SPI_OLD_esp32s3  10 12 11 13 2 4)
set(_EH_SPI_OLD_esp32s31 23 20 21 22 3 4)

# These were always Kconfig symbols, with the same defaults.
set(_EH_SPI_HD_NAMES CS CLK D0 D1 D2 D3 "Data Ready")
set(_EH_SPI_HD_SYMBOLS ESP_SPI_HD_GPIO_CS ESP_SPI_HD_GPIO_CLK
    ESP_SPI_HD_GPIO_D0 ESP_SPI_HD_GPIO_D1 ESP_SPI_HD_GPIO_D2
    ESP_SPI_HD_GPIO_D3 ESP_SPI_HD_GPIO_DATA_READY)
set(_EH_SPI_HD_NEW_esp32c2  10 6 7 2 5 4 1)
set(_EH_SPI_HD_NEW_esp32c3  10 6 7 2 5 4 3)
set(_EH_SPI_HD_NEW_esp32c5  13 9 10 8 7 14 24)
set(_EH_SPI_HD_NEW_esp32c6  23 19 18 20 21 22 6)
set(_EH_SPI_HD_NEW_esp32c61 23 26 25 27 28 22 5)
set(_EH_SPI_HD_NEW_esp32s2  10 12 11 13 14 9 4)
set(_EH_SPI_HD_NEW_esp32s3  10 12 11 13 14 9 4)
set(_EH_SPI_HD_NEW_esp32s31 23 20 21 22 25 24 18)

# Fixed in slave_bt.h before. The other chips use the symbols of ESP-IDF.
set(_EH_BT_NAMES "Bluetooth TX" "Bluetooth RX" "Bluetooth RTS" "Bluetooth CTS")
set(_EH_BT_SYMBOLS ESP_HOSTED_BT_HCI_UART_TX_PIN ESP_HOSTED_BT_HCI_UART_RX_PIN
    ESP_HOSTED_BT_HCI_UART_RTS_PIN ESP_HOSTED_BT_HCI_UART_CTS_PIN)
set(_EH_BT_NEW_esp32   18 19 23 25)
set(_EH_BT_NEW_esp32c3 0 1 18 19)
set(_EH_BT_NEW_esp32s3 17 21 18 38)
set(_EH_BT_OLD_esp32   5 18 19 23)
set(_EH_BT_OLD_esp32c3 5 18 19 8)
set(_EH_BT_OLD_esp32s3 17 18 19 20)

# D- and D+ of the USB console
set(_EH_USB_esp32c3  18 19)
set(_EH_USB_esp32s3  19 20)
set(_EH_USB_esp32c5  13 14)
set(_EH_USB_esp32c6  12 13)
set(_EH_USB_esp32c61 12 13)

function(_eh_read sdkconfig out)
    set(lines "")
    if(EXISTS "${sdkconfig}")
        file(STRINGS "${sdkconfig}" lines REGEX "CONFIG_")
    endif()
    set(${out} "${lines}" PARENT_SCOPE)
endfunction()

function(_eh_value lines name default out)
    set(value "${default}")
    foreach(line IN LISTS lines)
        if(line MATCHES "^CONFIG_${name}=\"?([^\"]*)\"?$")
            set(value "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    set(${out} "${value}" PARENT_SCOPE)
endfunction()

# A symbol which is "not set" is known, too.
function(_eh_known lines name out)
    set(found FALSE)
    foreach(line IN LISTS lines)
        if(line MATCHES "CONFIG_${name}[= ]")
            set(found TRUE)
            break()
        endif()
    endforeach()
    set(${out} ${found} PARENT_SCOPE)
endfunction()

# Lists the pins of a group which are not the current ones. "missing" has the
# pins to compare for symbols which are not in the sdkconfig; "" skips them.
function(_eh_compare lines group target missing format out)
    set(names ${_EH_${group}_NAMES})
    set(new ${_EH_${group}_NEW_${target}})
    set(report "")
    foreach(symbol IN LISTS _EH_${group}_SYMBOLS)
        list(POP_FRONT names name)
        list(POP_FRONT new now)
        set(pin "")
        if(missing)
            list(POP_FRONT missing pin)
        endif()
        _eh_value("${lines}" ${symbol} "${pin}" pin)
        if(NOT pin STREQUAL "" AND NOT pin EQUAL now)
            string(CONFIGURE "${format}" line @ONLY)
            string(APPEND report "\n    ${line}")
        endif()
    endforeach()
    set(${out} "${report}" PARENT_SCOPE)
endfunction()

function(esp_hosted_check_pins sdkconfig)
    _eh_read("${sdkconfig}" lines)
    _eh_value("${lines}" IDF_TARGET "" target)
    set(format "@name@: GPIO@pin@ before, GPIO@now@ in the current layout")
    set(report "")

    # Custom pins stay. All others are set to the default pins by Kconfig.
    foreach(group SPI SPI_HD)
        _eh_value("${lines}" ESP_${group}_HOST_INTERFACE n used)
        _eh_value("${lines}" ESP_HOSTED_${group}_PIN_PROFILE_CUSTOM n custom)
        if(NOT used OR custom OR NOT DEFINED _EH_${group}_NEW_${target})
            continue()
        endif()
        set(missing "")
        _eh_known("${lines}" "ESP_HOSTED_${group}_PIN_PROFILE_[A-Z_]+" chosen)
        if(group STREQUAL "SPI" AND NOT chosen)
            set(missing ${_EH_SPI_OLD_${target}})
            if(target STREQUAL "esp32")
                _eh_value("${lines}" ESP_SPI_CONTROLLER 2 controller)
                set(missing ${_EH_SPI_OLD_esp32_${controller}})
            endif()
            set(source_pins TRUE)
        endif()
        _eh_compare("${lines}" ${group} ${target} "${missing}" "${format}" differ)
        string(APPEND report "${differ}")
    endforeach()

    # Bluetooth on its own UART
    _eh_value("${lines}" BTDM_CTRL_HCI_MODE_UART_H4 n bt)
    if(NOT target STREQUAL "esp32")
        _eh_value("${lines}" BT_CTRL_HCI_MODE_UART_H4 n bt)
    endif()
    _eh_known("${lines}" ESP_HOSTED_BT_HCI_UART_TX_PIN chosen)
    if(bt AND NOT chosen AND DEFINED _EH_BT_OLD_${target})
        set(missing ${_EH_BT_OLD_${target}})
        _eh_value("${lines}" BTDM_CTRL_HCI_UART_FLOW_CTRL_EN n flow)
        if(target STREQUAL "esp32" AND NOT flow)
            list(SUBLIST missing 0 2 missing)
        endif()
        _eh_compare("${lines}" BT ${target} "${missing}" "${format}" differ)
        string(APPEND report "${differ}")
    endif()

    if(NOT report STREQUAL "")
        message(FATAL_ERROR "ESP-Hosted: THE PIN LAYOUT HAS CHANGED. "
            "The pins of ${sdkconfig} do not match it:${report}\n"
            "Firmware with other pins than the board has no link to the host, "
            "and an OTA update cannot repair that.\n"
            "The build stops until this sdkconfig is removed. Make a copy of "
            "it, then remove the sdkconfig and the build directory:\n"
            "    ${sdkconfig}\n"
            "    ${CMAKE_BINARY_DIR}\n"
            "and make a new sdkconfig:\n"
            "    idf.py set-target ${target}\n"
            "Then select the transport and your other options again in "
            "idf.py menuconfig. If the board keeps its wiring, also select "
            "Custom GPIOs there and enter its pins. "
            "See docs/guides/ota.md.")
    endif()
    if(source_pins)
        message(WARNING "ESP-Hosted: ${sdkconfig} is from an older release, "
            "which had the SPI bus pins in its source. If you changed them "
            "there, select Custom GPIOs in idf.py menuconfig and enter them.")
    endif()
endfunction()

# An old sdkconfig with the current pins can still have two settings with
# which this release does not build.
function(esp_hosted_update_old_sdkconfig sdkconfig)
    _eh_read("${sdkconfig}" lines)
    # Every current sdkconfig has this symbol.
    _eh_known("${lines}" ESP_HOSTED_WIFI_ENABLED current)
    if(NOT lines OR current)
        return()
    endif()
    _eh_value("${lines}" IDF_TARGET "" target)
    set(add "")
    set(drop "")
    set(notes "")

    _eh_value("${lines}" ESP_WIFI_IRAM_OPT n iram)
    if(target STREQUAL "esp32" AND iram)
        list(APPEND drop "ESP(32)?_WIFI_IRAM_OPT" "(COMPILER_)?OPTIMIZATION_[A-Z_]*(DEBUG|DEFAULT|SIZE|RELEASE|PERF|NONE)")
        string(APPEND add "# CONFIG_ESP_WIFI_IRAM_OPT is not set\n"
                          "CONFIG_COMPILER_OPTIMIZATION_SIZE=y\n")
        string(APPEND notes "\n    Optimized for size, Wi-Fi code no longer in IRAM: the firmware does not fit otherwise.")
    endif()

    _eh_value("${lines}" USJ_ENABLE_USB_SERIAL_JTAG n usb)
    if(usb AND DEFINED _EH_USB_${target})
        set(pins "")
        _eh_value("${lines}" ESP_SDIO_HOST_INTERFACE n sdio)
        if(target STREQUAL "esp32c5" AND sdio)
            set(pins 13 14)
        endif()
        foreach(line IN LISTS lines)
            if(line MATCHES "^CONFIG_(ESP_|HOST_WAKEUP_|SDIO_CD_|BT_)[A-Z0-9_]*(GPIO|PIN)[A-Z0-9_]*=([0-9]+)$")
                list(APPEND pins ${CMAKE_MATCH_3})
            endif()
        endforeach()
        foreach(pin IN LISTS _EH_USB_${target})
            if(pin IN_LIST pins)
                list(APPEND drop "(ESP_)?CONSOLE_SECONDARY_[A-Z_]+" "ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED" "USJ_ENABLE_USB_SERIAL_JTAG")
                string(APPEND add "CONFIG_ESP_CONSOLE_SECONDARY_NONE=y\n"
                                  "# CONFIG_USJ_ENABLE_USB_SERIAL_JTAG is not set\n")
                string(APPEND notes "\n    USB console off: GPIO${pin} is in use on this board.")
                break()
            endif()
        endforeach()
    endif()

    if(add STREQUAL "")
        return()
    endif()
    file(READ "${sdkconfig}" text)
    foreach(symbol IN LISTS drop)
        string(REGEX REPLACE "\n(# )?CONFIG_${symbol}(=[^\n]*| is not set)" "" text "${text}")
    endforeach()
    file(WRITE "${sdkconfig}" "${text}\n${add}")
    message(WARNING "ESP-Hosted: ${sdkconfig} is from an older release. Changed in it:${notes}")
endfunction()

function(esp_hosted_warn_custom_pins sdkconfig)
    _eh_read("${sdkconfig}" lines)
    _eh_value("${lines}" IDF_TARGET "" target)
    set(report "")
    foreach(group SPI SPI_HD BT)
        if(DEFINED _EH_${group}_NEW_${target})
            _eh_compare("${lines}" ${group} ${target} "" "@name@: GPIO@pin@ (default GPIO@now@)" differ)
            string(APPEND report "${differ}")
        endif()
    endforeach()
    if(NOT report STREQUAL "")
        message(WARNING "ESP-Hosted: these pins differ from the default pins of ${target}:${report}\n"
            "The build uses the pins of the sdkconfig. They must match the board and the host.")
    endif()
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    esp_hosted_check_pins("${ESP_HOSTED_SDKCONFIG}")
    esp_hosted_update_old_sdkconfig("${ESP_HOSTED_SDKCONFIG}")
    esp_hosted_warn_custom_pins("${ESP_HOSTED_SDKCONFIG}")
endif()
