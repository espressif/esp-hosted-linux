// SPDX-License-Identifier: GPL-2.0-only
#ifndef ESP_SPI_COMMON_H
#define ESP_SPI_COMMON_H

#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/skbuff.h>
#include <linux/spi/spi.h>
#include "esp.h"
#include "esp_transport_buf.h"

/* SPI-family chipset policy, buffers, GPIO and controller setup. */

#define ESP_SPI_HD_CHIPSET_MASK (BIT_ULL(ESP_FIRMWARE_CHIP_ESP32S2) | \
	BIT_ULL(ESP_FIRMWARE_CHIP_ESP32S3) | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C2) | \
	BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C3) | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C5) | \
	BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C6) | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C61) | \
	BIT_ULL(ESP_FIRMWARE_CHIP_ESP32S31))

static inline struct sk_buff *esp_spi_alloc_aligned_skb(u32 len,
							  u32 min_len)
{
	return esp_transport_alloc_skb(len, min_len,
				       esp_transport_dma_alignment());
}

static inline unsigned long esp_spi_gpio_irq_flags(struct gpio_desc *gpio)
{
	return gpiod_is_active_low(gpio) ?
		IRQF_TRIGGER_FALLING : IRQF_TRIGGER_RISING;
}

/* Restore software and controller state even if initial setup failed.
 * spi_setup() may normalize the software fields, so restore them again. */
static inline void esp_spi_restore_config(struct spi_device *spi,
					  u32 speed, u32 mode, u8 bits,
					  bool setup_attempted)
{
	int ret;

	spi->max_speed_hz = speed;
	spi->mode = mode;
	spi->bits_per_word = bits;
	if (!setup_attempted)
		return;

	ret = spi_setup(spi);
	if (ret)
		dev_warn(&spi->dev, "Failed to restore SPI controller settings: %d\n", ret);
	spi->max_speed_hz = speed;
	spi->mode = mode;
	spi->bits_per_word = bits;
}

/* Assert the logical reset level, deassert it and release the line.
 * Callers own reset serialization and choose the board's settling time. */
static inline int esp_spi_pulse_reset_gpio(struct gpio_desc *gpio, bool *driven,
					 unsigned int pulse_min_us,
					 unsigned int pulse_max_us,
					 unsigned int settle_ms)
{
	int ret;

	if (!gpio)
		return -ENODEV;
	ret = gpiod_direction_output(gpio, 0);
	if (ret)
		return ret;
	*driven = true;
	gpiod_set_value_cansleep(gpio, 1);
	usleep_range(pulse_min_us, pulse_max_us);
	gpiod_set_value_cansleep(gpio, 0);
	ret = gpiod_direction_input(gpio);
	if (ret)
		return ret;
	*driven = false;
	if (settle_ms)
		msleep(settle_ms);
	return 0;
}

/* Restore input only if this binding actually drove the reset line. */
static inline void esp_spi_release_reset_gpio(struct gpio_desc **gpio, bool *driven)
{
	if (!*gpio)
		return;
	if (*driven && gpiod_direction_input(*gpio))
		esp_warn("Failed to release SPI-family reset GPIO\n");
	*driven = false;
	*gpio = NULL;
}

#endif /* ESP_SPI_COMMON_H */
