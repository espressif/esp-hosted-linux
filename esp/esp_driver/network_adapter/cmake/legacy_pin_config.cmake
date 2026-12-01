# SPDX-License-Identifier: Apache-2.0
#
# Refuse to build an SPI/SPI-HD project from an sdkconfig written before the
# pin assignment choice existed, until that choice is made explicitly.
#
# The pin symbols are promptless unless "Custom GPIOs" is selected, and
# Kconfig discards saved values of promptless symbols. Without this check an
# old sdkconfig with board-specific pins would be silently rewritten to the
# defaults. Old SPI bus pins lived in source, so a matching sdkconfig does
# not prove the board uses the defaults. Must run before project(), which
# regenerates sdkconfig.
#
# Usable in script mode for tests:
#   cmake -DESP_HOSTED_SDKCONFIG=<path> -P legacy_pin_config.cmake

# CS CLK MOSI MISO Handshake DataReady
set(_EH_SPI_NEW_esp32    13 14 15 2 21 22)
set(_EH_SPI_NEW_esp32c2  10 6 7 2 3 1)
set(_EH_SPI_NEW_esp32c3  10 6 7 2 8 3)
set(_EH_SPI_NEW_esp32c5  13 9 10 8 23 24)
set(_EH_SPI_NEW_esp32c6  23 19 18 20 7 6)
set(_EH_SPI_NEW_esp32c61 23 26 25 27 6 5)
set(_EH_SPI_NEW_esp32s2  10 12 11 13 2 4)
set(_EH_SPI_NEW_esp32s3  10 12 11 13 2 4)
set(_EH_SPI_NEW_esp32s31 23 20 21 22 3 18)

# CS CLK MOSI MISO hard-coded in spi_slave_api.c before the pin choice existed
set(_EH_SPI_OLD_BUS_esp32_2  15 14 13 12)
set(_EH_SPI_OLD_BUS_esp32_3  5 18 23 19)
set(_EH_SPI_OLD_BUS_esp32c2  10 6 7 2)
set(_EH_SPI_OLD_BUS_esp32c3  10 6 7 2)
set(_EH_SPI_OLD_BUS_esp32c5  10 6 7 2)
set(_EH_SPI_OLD_BUS_esp32c6  10 6 7 2)
set(_EH_SPI_OLD_BUS_esp32c61 8 6 7 2)
set(_EH_SPI_OLD_BUS_esp32s2  10 12 11 13)
set(_EH_SPI_OLD_BUS_esp32s3  10 12 11 13)
set(_EH_SPI_OLD_BUS_esp32s31 23 20 21 22)

# CS CLK D0 D1 D2 D3 DataReady (unchanged from the previous defaults)
set(_EH_SPI_HD_NEW_esp32c2  10 6 7 2 5 4 1)
set(_EH_SPI_HD_NEW_esp32c3  10 6 7 2 5 4 3)
set(_EH_SPI_HD_NEW_esp32c5  13 9 10 8 7 14 24)
set(_EH_SPI_HD_NEW_esp32c6  23 19 18 20 21 22 6)
set(_EH_SPI_HD_NEW_esp32c61 23 26 25 27 28 22 5)
set(_EH_SPI_HD_NEW_esp32s2  10 12 11 13 14 9 4)
set(_EH_SPI_HD_NEW_esp32s3  10 12 11 13 14 9 4)
set(_EH_SPI_HD_NEW_esp32s31 23 20 21 22 25 24 18)

function(_eh_sdkconfig_value lines name default out)
    set(value "${default}")
    foreach(line IN LISTS lines)
        if(line MATCHES "^CONFIG_${name}=(.*)$")
            set(value "${CMAKE_MATCH_1}")
            string(REGEX REPLACE "^\"(.*)\"$" "\\1" value "${value}")
        endif()
    endforeach()
    set(${out} "${value}" PARENT_SCOPE)
endfunction()

function(_eh_has_line lines regex out)
    set(found FALSE)
    foreach(line IN LISTS lines)
        if(line MATCHES "${regex}")
            set(found TRUE)
            break()
        endif()
    endforeach()
    set(${out} ${found} PARENT_SCOPE)
endfunction()

# Appends "name: old -> new" for each differing position.
function(_eh_compare names old new report_var)
    set(report "${${report_var}}")
    list(LENGTH names count)
    math(EXPR last "${count} - 1")
    foreach(i RANGE ${last})
        list(GET names ${i} name)
        list(GET old ${i} o)
        list(GET new ${i} n)
        if(NOT o STREQUAL n)
            string(APPEND report "\n      ${name}: GPIO${o} -> GPIO${n}")
        endif()
    endforeach()
    set(${report_var} "${report}" PARENT_SCOPE)
endfunction()

function(esp_hosted_check_legacy_pin_config sdkconfig)
    if(NOT EXISTS "${sdkconfig}")
        return()
    endif()
    file(STRINGS "${sdkconfig}" lines REGEX "CONFIG_")
    _eh_sdkconfig_value("${lines}" IDF_TARGET "" target)

    _eh_has_line("${lines}" "^CONFIG_ESP_SPI_HOST_INTERFACE=y$" spi)
    _eh_has_line("${lines}" "^CONFIG_ESP_SPI_HD_HOST_INTERFACE=y$" spi_hd)
    set(report "")
    set(profile "")
    set(keep "")

    if(spi AND DEFINED _EH_SPI_NEW_${target})
        _eh_has_line("${lines}" "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_" chosen)
        if(NOT chosen)
            set(profile ESP_HOSTED_SPI_PIN_PROFILE)
            if(target STREQUAL "esp32")
                _eh_sdkconfig_value("${lines}" ESP_SPI_CONTROLLER 2 ctrl)
                set(old_bus ${_EH_SPI_OLD_BUS_esp32_${ctrl}})
                if(NOT ctrl STREQUAL "2")
                    string(APPEND report "\n      SPI controller: SPI${ctrl} -> SPI2")
                endif()
                set(hs_default 2)
            else()
                set(old_bus ${_EH_SPI_OLD_BUS_${target}})
                if(target MATCHES "^esp32(s2|s3)$")
                    set(hs_default 2)
                else()
                    set(hs_default 3)
                endif()
            endif()
            _eh_sdkconfig_value("${lines}" ESP_SPI_GPIO_HANDSHAKE ${hs_default} hs)
            _eh_sdkconfig_value("${lines}" ESP_SPI_GPIO_DATA_READY 4 dr)
            _eh_compare("CS;CLK;MOSI;MISO;Handshake;Data Ready"
                        "${old_bus};${hs};${dr}" "${_EH_SPI_NEW_${target}}" report)
            # Bus GPIOs were not Kconfig symbols before; spell them out.
            set(i 0)
            foreach(sym CS SCLK MOSI MISO)
                list(GET old_bus ${i} v)
                string(APPEND keep "\n    CONFIG_ESP_HOSTED_SPI_GPIO_${sym}=${v}")
                math(EXPR i "${i} + 1")
            endforeach()
        endif()
    elseif(spi_hd AND DEFINED _EH_SPI_HD_NEW_${target})
        _eh_has_line("${lines}" "CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_" chosen)
        if(NOT chosen)
            set(profile ESP_HOSTED_SPI_HD_PIN_PROFILE)
            set(new ${_EH_SPI_HD_NEW_${target}})
            set(old "")
            set(i 0)
            foreach(sym CS CLK D0 D1 D2 D3 DATA_READY)
                list(GET new ${i} fallback)
                _eh_sdkconfig_value("${lines}" ESP_SPI_HD_GPIO_${sym} ${fallback} v)
                list(APPEND old ${v})
                math(EXPR i "${i} + 1")
            endforeach()
            _eh_compare("CS;CLK;D0;D1;D2;D3;Data Ready" "${old}" "${new}" report)
        endif()
    endif()

    if(profile STREQUAL "")
        return()
    endif()

    if(report STREQUAL "")
        string(CONCAT summary "The pins recorded for ${target} match the new "
                              "defaults, but a board using its own pins must "
                              "still be confirmed.")
    else()
        set(summary "Its ${target} pins differ from the new defaults:${report}")
    endif()
    if(profile STREQUAL "ESP_HOSTED_SPI_PIN_PROFILE")
        string(APPEND summary
            "\nSPI bus GPIOs were previously fixed in spi_slave_api.c; the "
            "values below are the stock ones. If that file was modified, use "
            "the board's actual GPIOs instead.")
    endif()

    message(FATAL_ERROR
        "ESP-Hosted: ${sdkconfig} predates the ${profile} choice. "
        "${summary}\n"
        "Building now could silently switch the firmware to the default pins. "
        "Before rebuilding, edit that sdkconfig and choose one:\n"
        "  - Keep the board's existing pins: add\n"
        "    CONFIG_${profile}_CUSTOM=y${keep}\n"
        "  - Rewire the board to the new defaults: add\n"
        "    CONFIG_${profile}_BOOT_COMPAT=y\n"
        "See docs/getting-started/hardware-setup.md.")
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    esp_hosted_check_legacy_pin_config("${ESP_HOSTED_SDKCONFIG}")
endif()
