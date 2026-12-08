// SPDX-License-Identifier: Apache-2.0
#ifndef HOSTED_TRANSPORT_BACKEND_H
#define HOSTED_TRANSPORT_BACKEND_H

#include "interface.h"

/* Only the backend selected by the existing Kconfig choice is linked. */
#if CONFIG_ESP_SPI_HOST_INTERFACE
interface_context_t *hosted_spi_insert(int (*callback)(uint8_t));
int hosted_spi_remove(void);
esp_err_t hosted_spi_boot_event(uint32_t cap, uint32_t ext_cap);
uint32_t hosted_spi_rx_buf_size(void);
#elif CONFIG_ESP_SPI_HD_HOST_INTERFACE
interface_context_t *hosted_spi_hd_insert(int (*callback)(uint8_t));
int hosted_spi_hd_remove(void);
esp_err_t hosted_spi_hd_boot_event(uint32_t cap, uint32_t ext_cap);
uint32_t hosted_spi_hd_rx_buf_size(void);
#elif CONFIG_ESP_SDIO_HOST_INTERFACE
interface_context_t *hosted_sdio_insert(int (*callback)(uint8_t));
int hosted_sdio_remove(void);
esp_err_t hosted_sdio_boot_event(uint32_t cap, uint32_t ext_cap);
uint32_t hosted_sdio_rx_buf_size(void);
#elif CONFIG_ESP_USB_HOST_INTERFACE
interface_context_t *hosted_usb_insert(int (*callback)(uint8_t));
int hosted_usb_remove(void);
esp_err_t hosted_usb_boot_event(uint32_t cap, uint32_t ext_cap);
uint32_t hosted_usb_rx_buf_size(void);
#endif

#endif
