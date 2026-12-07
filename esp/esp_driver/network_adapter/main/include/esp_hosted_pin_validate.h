// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "soc/uart_pins.h"
#include "soc/soc_caps.h"
#include "slave_bt.h"
#include "esp_hosted_transport_pins.h"

#if (CONFIG_ESP_SDIO_HOST_INTERFACE + CONFIG_ESP_SPI_HOST_INTERFACE + \
     CONFIG_ESP_SPI_HD_HOST_INTERFACE + CONFIG_ESP_USB_HOST_INTERFACE) != 1
#error "Select exactly one Hosted transport"
#endif

#if CONFIG_ESP_SPI_HOST_INTERFACE
#if (CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT + \
     CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_CUSTOM) != 1
#error "Select exactly one SPI pin assignment"
#endif
#if CONFIG_IDF_TARGET_ESP32
_Static_assert(CONFIG_ESP_SPI_CONTROLLER == 2 || CONFIG_ESP_SPI_CONTROLLER == 3,
               "ESP32 SPI controller must be SPI2 or SPI3");
#if CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT
_Static_assert(CONFIG_ESP_SPI_CONTROLLER == 2,
               "ESP32 default SPI pin assignment requires SPI2");
#endif
#endif
#endif

#if CONFIG_ESP_SPI_HD_HOST_INTERFACE
#if (CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_BOOT_COMPAT + \
     CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_CUSTOM) != 1
#error "Select exactly one SPI-HD pin assignment"
#endif
#endif

#if defined(CONFIG_RTC_CLK_SRC_EXT_CRYS) && CONFIG_RTC_CLK_SRC_EXT_CRYS
#define EH_RTC32K_FREE(pin, owner) \
    _Static_assert((pin) != EH_RTC32K_P_GPIO && (pin) != EH_RTC32K_N_GPIO, \
                   owner " conflicts with active external 32 kHz RTC crystal pins")
#elif defined(CONFIG_RTC_CLK_SRC_EXT_OSC) && CONFIG_RTC_CLK_SRC_EXT_OSC
#if defined(CONFIG_IDF_TARGET_ESP32) || defined(CONFIG_IDF_TARGET_ESP32S2)
/*
 * Pinned IDF routes both X32 pads into the external-oscillator block on
 * ESP32/S2. The clock is applied on X32N, while X32P is also unavailable
 * to GPIO (and is part of the documented external-clock circuit).
 */
#define EH_RTC32K_FREE(pin, owner) \
    _Static_assert((pin) != EH_RTC32K_P_GPIO && (pin) != EH_RTC32K_N_GPIO, \
                   owner " conflicts with active external 32 kHz RTC oscillator pins")
#else
#define EH_RTC32K_FREE(pin, owner) \
    _Static_assert((pin) != EH_RTC32K_OSC_GPIO, \
                   owner " conflicts with active external 32 kHz RTC oscillator pin")
#endif
#else
#define EH_RTC32K_FREE(pin, owner)
#endif

#if CONFIG_ESP_SPI_HOST_INTERFACE
_Static_assert(GPIO_IS_VALID_GPIO(ESP_HOSTED_SPI_GPIO_MOSI),
               "SPI MOSI must be a valid input GPIO");
_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(ESP_HOSTED_SPI_GPIO_MISO),
               "SPI MISO must be a valid output GPIO");
_Static_assert(GPIO_IS_VALID_GPIO(ESP_HOSTED_SPI_GPIO_SCLK),
               "SPI SCLK must be a valid input GPIO");
_Static_assert(GPIO_IS_VALID_GPIO(ESP_HOSTED_SPI_GPIO_CS),
               "SPI CS must be a valid input GPIO");
_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_ESP_SPI_GPIO_HANDSHAKE),
               "SPI Handshake must be a valid output GPIO");
_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_ESP_SPI_GPIO_DATA_READY),
               "SPI Data Ready must be a valid output GPIO");

_Static_assert(ESP_HOSTED_SPI_GPIO_MOSI != ESP_HOSTED_SPI_GPIO_MISO &&
               ESP_HOSTED_SPI_GPIO_MOSI != ESP_HOSTED_SPI_GPIO_SCLK &&
               ESP_HOSTED_SPI_GPIO_MOSI != ESP_HOSTED_SPI_GPIO_CS &&
               ESP_HOSTED_SPI_GPIO_MOSI != CONFIG_ESP_SPI_GPIO_HANDSHAKE &&
               ESP_HOSTED_SPI_GPIO_MOSI != CONFIG_ESP_SPI_GPIO_DATA_READY &&
               ESP_HOSTED_SPI_GPIO_MISO != ESP_HOSTED_SPI_GPIO_SCLK &&
               ESP_HOSTED_SPI_GPIO_MISO != ESP_HOSTED_SPI_GPIO_CS &&
               ESP_HOSTED_SPI_GPIO_MISO != CONFIG_ESP_SPI_GPIO_HANDSHAKE &&
               ESP_HOSTED_SPI_GPIO_MISO != CONFIG_ESP_SPI_GPIO_DATA_READY &&
               ESP_HOSTED_SPI_GPIO_SCLK != ESP_HOSTED_SPI_GPIO_CS &&
               ESP_HOSTED_SPI_GPIO_SCLK != CONFIG_ESP_SPI_GPIO_HANDSHAKE &&
               ESP_HOSTED_SPI_GPIO_SCLK != CONFIG_ESP_SPI_GPIO_DATA_READY &&
               ESP_HOSTED_SPI_GPIO_CS != CONFIG_ESP_SPI_GPIO_HANDSHAKE &&
               ESP_HOSTED_SPI_GPIO_CS != CONFIG_ESP_SPI_GPIO_DATA_READY &&
               CONFIG_ESP_SPI_GPIO_HANDSHAKE != CONFIG_ESP_SPI_GPIO_DATA_READY,
               "SPI bus, Handshake and Data Ready GPIOs must be unique");
#define EH_DEFAULT_SPI(cs, clk, mosi, miso, hs, dr, message) \
    _Static_assert(ESP_HOSTED_SPI_GPIO_CS == (cs) && \
                   ESP_HOSTED_SPI_GPIO_SCLK == (clk) && \
                   ESP_HOSTED_SPI_GPIO_MOSI == (mosi) && \
                   ESP_HOSTED_SPI_GPIO_MISO == (miso) && \
                   CONFIG_ESP_SPI_GPIO_HANDSHAKE == (hs) && \
                   CONFIG_ESP_SPI_GPIO_DATA_READY == (dr), message)
#if CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT
#if defined(CONFIG_IDF_TARGET_ESP32)
EH_DEFAULT_SPI(13, 14, 15, 2, 21, 22, "ESP32 boot-compatible SPI profile must reuse ROM SDIO pins in SPI roles");
#elif defined(CONFIG_IDF_TARGET_ESP32S2) || defined(CONFIG_IDF_TARGET_ESP32S3)
EH_DEFAULT_SPI(10, 12, 11, 13, 2, 4, "S2/S3 boot-compatible SPI profile must match ROM SPI download wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32C2)
EH_DEFAULT_SPI(10, 6, 7, 2, 3, 1, "C2 boot-compatible SPI profile must match ROM SPI download wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
EH_DEFAULT_SPI(10, 6, 7, 2, 8, 3, "C3 boot-compatible SPI profile must match ROM SPI download wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32C5)
EH_DEFAULT_SPI(13, 9, 10, 8, 23, 24, "C5 boot-compatible SPI profile must reuse ROM SDIO pins in SPI roles");
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
EH_DEFAULT_SPI(23, 19, 18, 20, 7, 6, "C6 boot-compatible SPI profile must reuse ROM SDIO pins in SPI roles");
#elif defined(CONFIG_IDF_TARGET_ESP32C61)
EH_DEFAULT_SPI(23, 26, 25, 27, 6, 5, "C61 boot-compatible SPI profile must reuse ROM SDIO pins in SPI roles");
#elif defined(CONFIG_IDF_TARGET_ESP32S31)
EH_DEFAULT_SPI(23, 20, 21, 22, 3, 18, "S31 default SPI profile must use the selected SPI2 IO MUX group");
#endif
#undef EH_DEFAULT_SPI
#endif
#endif

#ifdef BLUETOOTH_UART
_Static_assert(BLUETOOTH_UART > 0 && BLUETOOTH_UART < SOC_UART_HP_NUM,
               "Bluetooth HCI requires an available UART other than UART0");
_Static_assert(BT_TX_PIN >= 0 && GPIO_IS_VALID_OUTPUT_GPIO(BT_TX_PIN), "Bluetooth HCI UART TX must be a valid output GPIO");
_Static_assert(BT_RX_PIN >= 0 && GPIO_IS_VALID_GPIO(BT_RX_PIN), "Bluetooth HCI UART RX must be a valid GPIO");
_Static_assert(BT_TX_PIN != BT_RX_PIN, "Bluetooth HCI UART TX and RX must use different GPIOs");
EH_RTC32K_FREE(BT_TX_PIN, "Bluetooth HCI UART TX");
EH_RTC32K_FREE(BT_RX_PIN, "Bluetooth HCI UART RX");
#if BT_UART_FLOWCTRL
_Static_assert(BT_RTS_PIN >= 0 && GPIO_IS_VALID_OUTPUT_GPIO(BT_RTS_PIN), "Bluetooth HCI UART RTS must be a valid output GPIO");
_Static_assert(BT_CTS_PIN >= 0 && GPIO_IS_VALID_GPIO(BT_CTS_PIN), "Bluetooth HCI UART CTS must be a valid GPIO");
_Static_assert(BT_RTS_PIN != BT_CTS_PIN && BT_RTS_PIN != BT_TX_PIN && BT_RTS_PIN != BT_RX_PIN &&
               BT_CTS_PIN != BT_TX_PIN && BT_CTS_PIN != BT_RX_PIN,
               "Bluetooth HCI UART TX/RX/RTS/CTS GPIOs must be unique");
EH_RTC32K_FREE(BT_RTS_PIN, "Bluetooth HCI UART RTS");
EH_RTC32K_FREE(BT_CTS_PIN, "Bluetooth HCI UART CTS");
#endif
#define EH_HCI_BASE_FREE(pin, owner) _Static_assert(BT_TX_PIN != (pin) && BT_RX_PIN != (pin), "Bluetooth HCI UART pin conflicts with " owner)
#if BT_UART_FLOWCTRL
#define EH_HCI_FLOW_FREE(pin, owner) _Static_assert(BT_RTS_PIN != (pin) && BT_CTS_PIN != (pin), "Bluetooth HCI UART flow-control pin conflicts with " owner)
#else
#define EH_HCI_FLOW_FREE(pin, owner)
#endif
#define EH_HCI_FREE(pin, owner) EH_HCI_BASE_FREE((pin), owner); EH_HCI_FLOW_FREE((pin), owner)
#endif

#ifdef CONFIG_ESP_THREAD_RCP_UART
_Static_assert(CONFIG_ESP_THREAD_RCP_UART_PORT >= 0 &&
               CONFIG_ESP_THREAD_RCP_UART_PORT < SOC_UART_NUM,
               "Thread RCP UART port is not available on this target");
_Static_assert(CONFIG_ESP_THREAD_RCP_UART_TX_PIN >= 0 &&
               CONFIG_ESP_THREAD_RCP_UART_RX_PIN >= 0,
               "Thread RCP UART requires explicit TX and RX GPIOs");
#if CONFIG_ESP_THREAD_RCP_UART_TX_PIN >= 0
_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_ESP_THREAD_RCP_UART_TX_PIN), "Thread RCP UART TX must be a valid output GPIO");
#endif
#if CONFIG_ESP_THREAD_RCP_UART_RX_PIN >= 0
_Static_assert(GPIO_IS_VALID_GPIO(CONFIG_ESP_THREAD_RCP_UART_RX_PIN), "Thread RCP UART RX must be a valid GPIO");
#endif
#if CONFIG_ESP_THREAD_RCP_UART_TX_PIN >= 0 && CONFIG_ESP_THREAD_RCP_UART_RX_PIN >= 0
_Static_assert(CONFIG_ESP_THREAD_RCP_UART_TX_PIN != CONFIG_ESP_THREAD_RCP_UART_RX_PIN, "Thread RCP UART TX and RX must use different GPIOs");
EH_RTC32K_FREE(CONFIG_ESP_THREAD_RCP_UART_TX_PIN, "Thread RCP UART TX");
EH_RTC32K_FREE(CONFIG_ESP_THREAD_RCP_UART_RX_PIN, "Thread RCP UART RX");
#endif
#if defined(CONFIG_IDF_TARGET_ESP32C5) || defined(CONFIG_IDF_TARGET_ESP32C6)
_Static_assert(CONFIG_ESP_THREAD_RCP_UART_PORT < SOC_UART_HP_NUM ||
               (CONFIG_ESP_THREAD_RCP_UART_PORT == SOC_UART_HP_NUM &&
                CONFIG_ESP_THREAD_RCP_UART_TX_PIN == LP_U0TXD_GPIO_NUM &&
                CONFIG_ESP_THREAD_RCP_UART_RX_PIN == LP_U0RXD_GPIO_NUM),
               "C5/C6 Thread RCP LP UART must use its fixed TX/RX GPIOs");
#endif
#define EH_THREAD_FREE(pin, owner) _Static_assert((CONFIG_ESP_THREAD_RCP_UART_TX_PIN < 0 || CONFIG_ESP_THREAD_RCP_UART_TX_PIN != (pin)) && (CONFIG_ESP_THREAD_RCP_UART_RX_PIN < 0 || CONFIG_ESP_THREAD_RCP_UART_RX_PIN != (pin)), "Thread RCP UART pin conflicts with " owner)
#endif

#if CONFIG_ESP_SPI_HD_HOST_INTERFACE
_Static_assert(GPIO_IS_VALID_GPIO(CONFIG_ESP_SPI_HD_GPIO_CS),
               "SPI-HD CS must be a valid GPIO");
_Static_assert(GPIO_IS_VALID_GPIO(CONFIG_ESP_SPI_HD_GPIO_CLK),
               "SPI-HD CLK must be a valid GPIO");
_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_ESP_SPI_HD_GPIO_D0) &&
               GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_ESP_SPI_HD_GPIO_D1) &&
               GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_ESP_SPI_HD_GPIO_D2) &&
               GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_ESP_SPI_HD_GPIO_D3),
               "SPI-HD D0-D3 must be valid input/output GPIOs");
_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_ESP_SPI_HD_GPIO_DATA_READY),
               "SPI-HD Data Ready must be a valid output GPIO");

_Static_assert(CONFIG_ESP_SPI_HD_GPIO_CS != CONFIG_ESP_SPI_HD_GPIO_CLK &&
               CONFIG_ESP_SPI_HD_GPIO_CS != CONFIG_ESP_SPI_HD_GPIO_D0 &&
               CONFIG_ESP_SPI_HD_GPIO_CS != CONFIG_ESP_SPI_HD_GPIO_D1 &&
               CONFIG_ESP_SPI_HD_GPIO_CS != CONFIG_ESP_SPI_HD_GPIO_D2 &&
               CONFIG_ESP_SPI_HD_GPIO_CS != CONFIG_ESP_SPI_HD_GPIO_D3 &&
               CONFIG_ESP_SPI_HD_GPIO_CS != CONFIG_ESP_SPI_HD_GPIO_DATA_READY &&
               CONFIG_ESP_SPI_HD_GPIO_CLK != CONFIG_ESP_SPI_HD_GPIO_D0 &&
               CONFIG_ESP_SPI_HD_GPIO_CLK != CONFIG_ESP_SPI_HD_GPIO_D1 &&
               CONFIG_ESP_SPI_HD_GPIO_CLK != CONFIG_ESP_SPI_HD_GPIO_D2 &&
               CONFIG_ESP_SPI_HD_GPIO_CLK != CONFIG_ESP_SPI_HD_GPIO_D3 &&
               CONFIG_ESP_SPI_HD_GPIO_CLK != CONFIG_ESP_SPI_HD_GPIO_DATA_READY &&
               CONFIG_ESP_SPI_HD_GPIO_D0 != CONFIG_ESP_SPI_HD_GPIO_D1 &&
               CONFIG_ESP_SPI_HD_GPIO_D0 != CONFIG_ESP_SPI_HD_GPIO_D2 &&
               CONFIG_ESP_SPI_HD_GPIO_D0 != CONFIG_ESP_SPI_HD_GPIO_D3 &&
               CONFIG_ESP_SPI_HD_GPIO_D0 != CONFIG_ESP_SPI_HD_GPIO_DATA_READY &&
               CONFIG_ESP_SPI_HD_GPIO_D1 != CONFIG_ESP_SPI_HD_GPIO_D2 &&
               CONFIG_ESP_SPI_HD_GPIO_D1 != CONFIG_ESP_SPI_HD_GPIO_D3 &&
               CONFIG_ESP_SPI_HD_GPIO_D1 != CONFIG_ESP_SPI_HD_GPIO_DATA_READY &&
               CONFIG_ESP_SPI_HD_GPIO_D2 != CONFIG_ESP_SPI_HD_GPIO_D3 &&
               CONFIG_ESP_SPI_HD_GPIO_D2 != CONFIG_ESP_SPI_HD_GPIO_DATA_READY &&
               CONFIG_ESP_SPI_HD_GPIO_D3 != CONFIG_ESP_SPI_HD_GPIO_DATA_READY,
               "SPI-HD bus and Data Ready GPIOs must be unique");

#define EH_DEFAULT_QSPI(cs, clk, d0, d1, d2, d3, dr, message) \
    _Static_assert(CONFIG_ESP_SPI_HD_GPIO_CS == (cs) && \
                   CONFIG_ESP_SPI_HD_GPIO_CLK == (clk) && \
                   CONFIG_ESP_SPI_HD_GPIO_D0 == (d0) && \
                   CONFIG_ESP_SPI_HD_GPIO_D1 == (d1) && \
                   CONFIG_ESP_SPI_HD_GPIO_D2 == (d2) && \
                   CONFIG_ESP_SPI_HD_GPIO_D3 == (d3) && \
                   CONFIG_ESP_SPI_HD_GPIO_DATA_READY == (dr), message)
#if CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_BOOT_COMPAT
#if defined(CONFIG_IDF_TARGET_ESP32S2) || defined(CONFIG_IDF_TARGET_ESP32S3)
EH_DEFAULT_QSPI(10, 12, 11, 13, 14, 9, 4, "S2/S3 boot-compatible SPI-HD profile must use default SPI quad-capable IO-MUX wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32C2)
EH_DEFAULT_QSPI(10, 6, 7, 2, 5, 4, 1, "C2 boot-compatible SPI-HD profile must use default SPI quad-capable IO-MUX wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
EH_DEFAULT_QSPI(10, 6, 7, 2, 5, 4, 3, "C3 boot-compatible SPI-HD profile must use default SPI quad-capable IO-MUX wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32C5)
EH_DEFAULT_QSPI(13, 9, 10, 8, 7, 14, 24, "C5 boot-compatible SPI-HD profile must reuse ROM SDIO wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
EH_DEFAULT_QSPI(23, 19, 18, 20, 21, 22, 6, "C6 boot-compatible SPI-HD profile must reuse ROM SDIO wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32C61)
EH_DEFAULT_QSPI(23, 26, 25, 27, 28, 22, 5, "C61 boot-compatible SPI-HD profile must reuse ROM SDIO wiring");
#elif defined(CONFIG_IDF_TARGET_ESP32S31)
EH_DEFAULT_QSPI(23, 20, 21, 22, 25, 24, 18, "S31 default SPI-HD profile must use the selected SPI2 IO MUX group");
#endif
#undef EH_DEFAULT_QSPI
#endif

#endif

#if CONFIG_ESP_SDIO_HOST_INTERFACE
#include "soc/sdio_slave_pins.h"
#if defined(CONFIG_IDF_TARGET_ESP32)
#define EH_SDIO_CLK SDIO_SLAVE_SLOT1_IOMUX_PIN_NUM_CLK
#define EH_SDIO_CMD SDIO_SLAVE_SLOT1_IOMUX_PIN_NUM_CMD
#define EH_SDIO_D0 SDIO_SLAVE_SLOT1_IOMUX_PIN_NUM_D0
#define EH_SDIO_D1 SDIO_SLAVE_SLOT1_IOMUX_PIN_NUM_D1
#define EH_SDIO_D2 SDIO_SLAVE_SLOT1_IOMUX_PIN_NUM_D2
#define EH_SDIO_D3 SDIO_SLAVE_SLOT1_IOMUX_PIN_NUM_D3
#else
#define EH_SDIO_CLK SDIO_SLAVE_SLOT0_IOMUX_PIN_NUM_CLK
#define EH_SDIO_CMD SDIO_SLAVE_SLOT0_IOMUX_PIN_NUM_CMD
#define EH_SDIO_D0 SDIO_SLAVE_SLOT0_IOMUX_PIN_NUM_D0
#define EH_SDIO_D1 SDIO_SLAVE_SLOT0_IOMUX_PIN_NUM_D1
#define EH_SDIO_D2 SDIO_SLAVE_SLOT0_IOMUX_PIN_NUM_D2
#define EH_SDIO_D3 SDIO_SLAVE_SLOT0_IOMUX_PIN_NUM_D3
#endif
_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_HOST_WAKEUP_GPIO) && CONFIG_HOST_WAKEUP_GPIO < 32,
               "SDIO Host Wake must be a valid output GPIO");

_Static_assert(CONFIG_HOST_WAKEUP_GPIO != EH_SDIO_CLK &&
               CONFIG_HOST_WAKEUP_GPIO != EH_SDIO_CMD &&
               CONFIG_HOST_WAKEUP_GPIO != EH_SDIO_D0 &&
               CONFIG_HOST_WAKEUP_GPIO != EH_SDIO_D1 &&
               CONFIG_HOST_WAKEUP_GPIO != EH_SDIO_D2 &&
               CONFIG_HOST_WAKEUP_GPIO != EH_SDIO_D3,
               "SDIO Host Wake conflicts with fixed SDIO bus pins");
#if defined(CONFIG_SDIO_CARD_DETECTION_PIN_SUPPORT) && CONFIG_SDIO_CARD_DETECTION_PIN_SUPPORT
_Static_assert(GPIO_IS_VALID_OUTPUT_GPIO(CONFIG_SDIO_CD_PIN_GPIO),
               "SDIO Card Detect must be a valid output GPIO");

_Static_assert(CONFIG_SDIO_CD_PIN_GPIO != EH_SDIO_CLK &&
               CONFIG_SDIO_CD_PIN_GPIO != EH_SDIO_CMD &&
               CONFIG_SDIO_CD_PIN_GPIO != EH_SDIO_D0 &&
               CONFIG_SDIO_CD_PIN_GPIO != EH_SDIO_D1 &&
               CONFIG_SDIO_CD_PIN_GPIO != EH_SDIO_D2 &&
               CONFIG_SDIO_CD_PIN_GPIO != EH_SDIO_D3 &&
               CONFIG_SDIO_CD_PIN_GPIO != CONFIG_HOST_WAKEUP_GPIO,
               "SDIO Card Detect conflicts with SDIO bus or Host Wake");
#endif

#endif

/* Check simultaneous runtime owners. ROM-only pins and boot straps can be
 * reused after reset if the board safely transfers ownership.
 */
#if CONFIG_ESP_SPI_HOST_INTERFACE
#define EH_BUS_PINS(X) \
    X(ESP_HOSTED_SPI_GPIO_MOSI, "SPI MOSI"); \
    X(ESP_HOSTED_SPI_GPIO_MISO, "SPI MISO"); \
    X(ESP_HOSTED_SPI_GPIO_SCLK, "SPI SCLK"); \
    X(ESP_HOSTED_SPI_GPIO_CS, "SPI CS"); \
    X(CONFIG_ESP_SPI_GPIO_HANDSHAKE, "SPI Handshake"); \
    X(CONFIG_ESP_SPI_GPIO_DATA_READY, "SPI Data Ready");
#elif CONFIG_ESP_SPI_HD_HOST_INTERFACE
#define EH_BUS_PINS(X) \
    X(CONFIG_ESP_SPI_HD_GPIO_CS, "SPI-HD CS"); \
    X(CONFIG_ESP_SPI_HD_GPIO_CLK, "SPI-HD CLK"); \
    X(CONFIG_ESP_SPI_HD_GPIO_D0, "SPI-HD D0"); \
    X(CONFIG_ESP_SPI_HD_GPIO_D1, "SPI-HD D1"); \
    X(CONFIG_ESP_SPI_HD_GPIO_D2, "SPI-HD D2"); \
    X(CONFIG_ESP_SPI_HD_GPIO_D3, "SPI-HD D3"); \
    X(CONFIG_ESP_SPI_HD_GPIO_DATA_READY, "SPI-HD Data Ready");
#elif CONFIG_ESP_SDIO_HOST_INTERFACE
#define EH_BUS_PINS(X) \
    X(EH_SDIO_CLK, "SDIO CLK"); \
    X(EH_SDIO_CMD, "SDIO CMD"); \
    X(EH_SDIO_D0, "SDIO DAT0"); \
    X(EH_SDIO_D1, "SDIO DAT1"); \
    X(EH_SDIO_D2, "SDIO DAT2"); \
    X(EH_SDIO_D3, "SDIO DAT3"); \
    X(CONFIG_HOST_WAKEUP_GPIO, "SDIO Host Wake");
#elif CONFIG_ESP_USB_HOST_INTERFACE && CONFIG_IDF_TARGET_ESP32S3
#define EH_BUS_PINS(X) \
    X(ESP_HOSTED_NATIVE_USB_DM_GPIO, "USB OTG D-"); \
    X(ESP_HOSTED_NATIVE_USB_DP_GPIO, "USB OTG D+");
#else
#define EH_BUS_PINS(X)
#endif

#if CONFIG_ESP_SDIO_HOST_INTERFACE && CONFIG_SDIO_CARD_DETECTION_PIN_SUPPORT
#define EH_READY_PIN(X) \
    X(CONFIG_SDIO_CD_PIN_GPIO, "SDIO Card Detect");
#else
#define EH_READY_PIN(X)
#endif

#define EH_TRANSPORT_PINS(X) EH_BUS_PINS(X) EH_READY_PIN(X)

EH_TRANSPORT_PINS(EH_RTC32K_FREE)
#ifdef BLUETOOTH_UART
EH_TRANSPORT_PINS(EH_HCI_FREE)
#endif
#ifdef CONFIG_ESP_THREAD_RCP_UART
EH_TRANSPORT_PINS(EH_THREAD_FREE)
#endif

#if defined(CONFIG_ESP_CONSOLE_UART) && CONFIG_ESP_CONSOLE_UART
#if defined(CONFIG_ESP_CONSOLE_UART_CUSTOM) && CONFIG_ESP_CONSOLE_UART_CUSTOM
#define EH_CONSOLE_TX ((CONFIG_ESP_CONSOLE_UART_TX_GPIO >= 0) ? CONFIG_ESP_CONSOLE_UART_TX_GPIO : U0TXD_GPIO_NUM)
#define EH_CONSOLE_RX ((CONFIG_ESP_CONSOLE_UART_RX_GPIO >= 0) ? CONFIG_ESP_CONSOLE_UART_RX_GPIO : U0RXD_GPIO_NUM)
#else
#define EH_CONSOLE_TX U0TXD_GPIO_NUM
#define EH_CONSOLE_RX U0RXD_GPIO_NUM
#endif
#define EH_CONSOLE_FREE(pin, owner) \
    _Static_assert((pin) != EH_CONSOLE_TX && (pin) != EH_CONSOLE_RX, \
                   owner " conflicts with active UART console")
EH_TRANSPORT_PINS(EH_CONSOLE_FREE)
#ifdef BLUETOOTH_UART
_Static_assert(BLUETOOTH_UART != CONFIG_ESP_CONSOLE_UART_NUM, "Bluetooth HCI UART cannot use the console UART controller");
EH_HCI_FREE(EH_CONSOLE_TX, "console UART TX"); EH_HCI_FREE(EH_CONSOLE_RX, "console UART RX");
#endif
#ifdef CONFIG_ESP_THREAD_RCP_UART
_Static_assert(CONFIG_ESP_THREAD_RCP_UART_PORT != CONFIG_ESP_CONSOLE_UART_NUM, "Thread RCP UART cannot use the console UART controller");
EH_THREAD_FREE(EH_CONSOLE_TX, "console UART TX"); EH_THREAD_FREE(EH_CONSOLE_RX, "console UART RX");
#endif
#undef EH_CONSOLE_FREE
#undef EH_CONSOLE_TX
#undef EH_CONSOLE_RX
#endif

#if (defined(CONFIG_USJ_ENABLE_USB_SERIAL_JTAG) && CONFIG_USJ_ENABLE_USB_SERIAL_JTAG) || \
    (defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) || \
    (defined(CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG)
#ifdef ESP_HOSTED_NATIVE_USB_DM_GPIO
#define EH_USB_CONSOLE_FREE(pin, owner) \
    _Static_assert((pin) != ESP_HOSTED_NATIVE_USB_DM_GPIO && \
                   (pin) != ESP_HOSTED_NATIVE_USB_DP_GPIO, \
                   owner " conflicts with active USB console")
EH_TRANSPORT_PINS(EH_USB_CONSOLE_FREE)
#ifdef BLUETOOTH_UART
EH_HCI_FREE(ESP_HOSTED_NATIVE_USB_DM_GPIO, "active USB Serial/JTAG console D-"); EH_HCI_FREE(ESP_HOSTED_NATIVE_USB_DP_GPIO, "active USB Serial/JTAG console D+");
#endif
#ifdef CONFIG_ESP_THREAD_RCP_UART
EH_THREAD_FREE(ESP_HOSTED_NATIVE_USB_DM_GPIO, "active USB Serial/JTAG console D-"); EH_THREAD_FREE(ESP_HOSTED_NATIVE_USB_DP_GPIO, "active USB Serial/JTAG console D+");
#endif
#undef EH_USB_CONSOLE_FREE
#endif
#endif

/*
 * USB CDC uses the USB OTG peripheral, not USB Serial/JTAG. Of the
 * Bluetooth-capable targets here, ESP32-S3 routes OTG D-/D+ through
 * GPIO19/GPIO20; ESP32-S31 uses dedicated high-speed USB pins instead.
 */
#if defined(CONFIG_ESP_CONSOLE_USB_CDC) && CONFIG_ESP_CONSOLE_USB_CDC && (defined(CONFIG_IDF_TARGET_ESP32S2) || defined(CONFIG_IDF_TARGET_ESP32S3))
#define EH_OTG_CONSOLE_FREE(pin, owner) \
    _Static_assert((pin) != ESP_HOSTED_NATIVE_USB_DM_GPIO && \
                   (pin) != ESP_HOSTED_NATIVE_USB_DP_GPIO, \
                   owner " conflicts with active USB OTG console")
EH_TRANSPORT_PINS(EH_OTG_CONSOLE_FREE)
#ifdef BLUETOOTH_UART
EH_HCI_FREE(ESP_HOSTED_NATIVE_USB_DM_GPIO, "active USB OTG console D-"); EH_HCI_FREE(ESP_HOSTED_NATIVE_USB_DP_GPIO, "active USB OTG console D+");
#endif
#ifdef CONFIG_ESP_THREAD_RCP_UART
EH_THREAD_FREE(ESP_HOSTED_NATIVE_USB_DM_GPIO, "active USB OTG console D-");
EH_THREAD_FREE(ESP_HOSTED_NATIVE_USB_DP_GPIO, "active USB OTG console D+");
#endif
#undef EH_OTG_CONSOLE_FREE
#endif

#if defined(BLUETOOTH_UART) && defined(CONFIG_ESP_THREAD_RCP_UART)
_Static_assert(BLUETOOTH_UART != CONFIG_ESP_THREAD_RCP_UART_PORT, "Bluetooth HCI UART and Thread RCP UART must use different UART controllers");
#if CONFIG_ESP_THREAD_RCP_UART_TX_PIN >= 0
EH_HCI_FREE(CONFIG_ESP_THREAD_RCP_UART_TX_PIN, "Thread RCP UART TX");
#endif
#if CONFIG_ESP_THREAD_RCP_UART_RX_PIN >= 0
EH_HCI_FREE(CONFIG_ESP_THREAD_RCP_UART_RX_PIN, "Thread RCP UART RX");
#endif
#endif

#if CONFIG_ESP_USB_HOST_INTERFACE && CONFIG_ESP_CONSOLE_USB_CDC
#error "Hosted USB requires exclusive use of the USB OTG peripheral"
#endif
#if CONFIG_ESP_USB_HOST_INTERFACE && CONFIG_IDF_TARGET_ESP32S3 && \
    (CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG || \
     CONFIG_USJ_ENABLE_USB_SERIAL_JTAG)
#error "Hosted USB requires exclusive use of the S3 internal USB PHY"
#endif

#ifdef BLUETOOTH_UART
#undef EH_HCI_BASE_FREE
#undef EH_HCI_FLOW_FREE
#undef EH_HCI_FREE
#endif
#ifdef CONFIG_ESP_THREAD_RCP_UART
#undef EH_THREAD_FREE
#endif

#undef EH_TRANSPORT_PINS
#undef EH_BUS_PINS
#undef EH_READY_PIN
#undef EH_RTC32K_FREE
