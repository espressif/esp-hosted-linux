// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "interface.h"

/* Initialize once in app_main, before any transport worker starts. */
void esp_hosted_boot_nonce_init(void);

/* Caller supplies a zeroed buffer. USB adds the payload header on TX.
 * SPI-HD retains its historical omission of the optional base MAC TLV.
 * Transport owners still handle checksum, alignment, queueing and DMA. */
esp_err_t esp_hosted_build_boot_event(uint8_t *frame, size_t capacity,
                                     uint32_t cap, uint32_t ext_cap,
                                     transport_layer bus, uint8_t clock_mhz,
                                     uint32_t rx_bytes, uint16_t *frame_len);
