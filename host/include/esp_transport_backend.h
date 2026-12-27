// SPDX-License-Identifier: GPL-2.0-only
#ifndef ESP_TRANSPORT_BACKEND_H
#define ESP_TRANSPORT_BACKEND_H

#include "esp.h"

#ifdef ESP_BUILD_SPI
int esp_spi_init_interface_layer(u32 speed);
void esp_spi_deinit_interface_layer(void);
struct spi_device;
void esp_spi_duplex_set_default_clock(u32 speed);
void esp_spi_hd_set_default_clock(u32 speed);
int esp_spi_duplex_probe(struct spi_device *spi);
void esp_spi_duplex_remove(struct spi_device *spi);
int esp_spi_hd_probe(struct spi_device *spi);
void esp_spi_hd_remove(struct spi_device *spi);
#endif
#ifdef ESP_BUILD_SDIO
int esp_sdio_init_interface_layer(u32 speed);
void esp_sdio_deinit_interface_layer(void);
#endif
#ifdef ESP_BUILD_USB
int esp_usb_init_interface_layer(u32 speed);
void esp_usb_deinit_interface_layer(void);
#endif

#endif
