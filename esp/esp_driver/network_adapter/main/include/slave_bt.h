// SPDX-License-Identifier: Apache-2.0
// Copyright 2015-2021 Espressif Systems (Shanghai) PTE LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at

//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
//
#ifndef __SLAVE_BT_H__
#define __SLAVE_BT_H__

#include "esp_idf_version.h"

#ifdef CONFIG_BT_ENABLED

#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 0, 0)
#include "driver/periph_ctrl.h"
#define DISABLE_INTR_ON_GPIO GPIO_PIN_INTR_DISABLE
#else
#include "esp_private/periph_ctrl.h"
#define DISABLE_INTR_ON_GPIO GPIO_INTR_DISABLE
#endif

#if CONFIG_IDF_TARGET_ESP32

#if defined(CONFIG_BTDM_CTRL_MODE_BLE_ONLY) || defined(CONFIG_BTDM_CONTROLLER_MODE_BLE_ONLY)
#define BLUETOOTH_BLE    1
#elif defined(CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY) || defined(CONFIG_BTDM_CONTROLLER_MODE_BR_EDR_ONLY)
#define BLUETOOTH_BT     2
#elif defined(CONFIG_BTDM_CTRL_MODE_BTDM) || defined(CONFIG_BTDM_CONTROLLER_MODE_BTDM)
#define BLUETOOTH_BT_BLE 3
#endif

#if defined(CONFIG_BTDM_CTRL_HCI_MODE_VHCI) || defined(CONFIG_BTDM_CONTROLLER_HCI_MODE_VHCI)
#define BLUETOOTH_HCI    4
#elif defined(CONFIG_BTDM_CTRL_HCI_UART_NO)
#define BLUETOOTH_UART   CONFIG_BTDM_CTRL_HCI_UART_NO
#elif defined(CONFIG_BT_HCI_UART_NO)
#define BLUETOOTH_UART   CONFIG_BT_HCI_UART_NO
#endif

#elif (defined(CONFIG_IDF_TARGET_ESP32C2) || defined(CONFIG_IDF_TARGET_ESP32C6) || defined(CONFIG_IDF_TARGET_ESP32C5) || defined(CONFIG_IDF_TARGET_ESP32C61))

#define BLUETOOTH_BLE      1

#if defined(CONFIG_BT_LE_HCI_INTERFACE_USE_RAM)
#define BLUETOOTH_HCI    4
#elif defined(CONFIG_BT_LE_HCI_INTERFACE_USE_UART)
#define BLUETOOTH_UART   CONFIG_BT_LE_HCI_UART_PORT
#endif

#elif defined(CONFIG_IDF_TARGET_ESP32S31)

#if defined(CONFIG_BTDM_CTRL_MODE_BLE_ONLY)
#define BLUETOOTH_BLE      1
#elif defined(CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY)
#define BLUETOOTH_BT       2
#elif defined(CONFIG_BTDM_CTRL_MODE_BTDM)
#define BLUETOOTH_BT_BLE   3
#endif

#if defined(CONFIG_BT_CTRL_HCI_INTERFACE_USE_RAM)
#define BLUETOOTH_HCI      4
#elif defined(CONFIG_BT_CTRL_HCI_INTERFACE_USE_UART)
#define BLUETOOTH_UART     CONFIG_BT_CTRL_HCI_UART_PORT
#endif

#elif defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32S3)

/* only BLE for chipsets other than ESP32 */
#define BLUETOOTH_BLE      1

#if defined(CONFIG_BT_CTRL_HCI_MODE_VHCI)
#define BLUETOOTH_HCI    4
#elif CONFIG_BT_CTRL_HCI_MODE_UART_H4
#define BLUETOOTH_UART   1
#endif

#endif

#if defined(BLUETOOTH_HCI) == defined(BLUETOOTH_UART)
#error "Bluetooth requires exactly one Hosted HCI or dedicated UART backend"
#endif

#ifdef BLUETOOTH_UART
#include "driver/uart.h"

#if defined(CONFIG_IDF_TARGET_ESP32)
#define BT_TX_PIN       CONFIG_ESP_HOSTED_BT_HCI_UART_TX_PIN
#define BT_RX_PIN       CONFIG_ESP_HOSTED_BT_HCI_UART_RX_PIN
#if CONFIG_BTDM_CTRL_HCI_UART_FLOW_CTRL_EN
#define BT_UART_FLOWCTRL 1
#define BT_RTS_PIN      CONFIG_ESP_HOSTED_BT_HCI_UART_RTS_PIN
#define BT_CTS_PIN      CONFIG_ESP_HOSTED_BT_HCI_UART_CTS_PIN
#else
#define BT_UART_FLOWCTRL 0
#endif
#elif defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32S3)
#define BT_TX_PIN       CONFIG_ESP_HOSTED_BT_HCI_UART_TX_PIN
#define BT_RX_PIN       CONFIG_ESP_HOSTED_BT_HCI_UART_RX_PIN
#if CONFIG_ESP_HOSTED_BT_HCI_UART_FLOWCTRL
#define BT_UART_FLOWCTRL 1
#define BT_RTS_PIN      CONFIG_ESP_HOSTED_BT_HCI_UART_RTS_PIN
#define BT_CTS_PIN      CONFIG_ESP_HOSTED_BT_HCI_UART_CTS_PIN
#else
#define BT_UART_FLOWCTRL 0
#endif
#elif defined(CONFIG_IDF_TARGET_ESP32C2) || defined(CONFIG_IDF_TARGET_ESP32C6) || defined(CONFIG_IDF_TARGET_ESP32C5) || defined(CONFIG_IDF_TARGET_ESP32C61)
#define BT_TX_PIN       CONFIG_BT_LE_HCI_UART_TX_PIN
#define BT_RX_PIN       CONFIG_BT_LE_HCI_UART_RX_PIN
#if CONFIG_BT_LE_HCI_UART_FLOWCTRL
#define BT_UART_FLOWCTRL 1
#define BT_RTS_PIN      CONFIG_BT_LE_HCI_UART_RTS_PIN
#define BT_CTS_PIN      CONFIG_BT_LE_HCI_UART_CTS_PIN
#else
#define BT_UART_FLOWCTRL 0
#endif
#elif defined(CONFIG_IDF_TARGET_ESP32S31)
#define BT_TX_PIN       CONFIG_BT_CTRL_HCI_UART_TX_PIN
#define BT_RX_PIN       CONFIG_BT_CTRL_HCI_UART_RX_PIN
#if CONFIG_BT_CTRL_HCI_UART_FLOWCTRL
#define BT_UART_FLOWCTRL 1
#define BT_RTS_PIN      CONFIG_BT_CTRL_HCI_UART_RTS_PIN
#define BT_CTS_PIN      CONFIG_BT_CTRL_HCI_UART_CTS_PIN
#else
#define BT_UART_FLOWCTRL 0
#endif
#endif

#if BT_UART_FLOWCTRL
#define BT_UART_RTS_ARG BT_RTS_PIN
#define BT_UART_CTS_ARG BT_CTS_PIN
#else
#define BT_UART_RTS_ARG UART_PIN_NO_CHANGE
#define BT_UART_CTS_ARG UART_PIN_NO_CHANGE
#endif

#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32S3)
#define UART_RX_THRS (120)
#if BT_UART_FLOWCTRL
#define GPIO_OUTPUT_PIN_SEL ((1ULL << BT_TX_PIN) | (1ULL << BT_RTS_PIN))
#define GPIO_INPUT_PIN_SEL  ((1ULL << BT_RX_PIN) | (1ULL << BT_CTS_PIN))
#else
#define GPIO_OUTPUT_PIN_SEL (1ULL << BT_TX_PIN)
#define GPIO_INPUT_PIN_SEL  (1ULL << BT_RX_PIN)
#endif
#endif
#elif BLUETOOTH_HCI
void process_hci_rx_pkt(uint8_t *payload, uint16_t payload_len);
#endif

void deinitialize_bluetooth(void);
esp_err_t initialise_bluetooth(void);
uint32_t get_bluetooth_capabilities(void);

#endif /* CONFIG_BT_ENABLED */

#endif /* __SLAVE_BT_H__ */
