/* SPDX-License-Identifier: GPL-2.0-only */
/* Questions to the SPI core about the controller of a device */
#ifndef ESP_SPI_CONTROLLER_H
#define ESP_SPI_CONTROLLER_H

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/spi/spi.h>
#include <linux/version.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
#define spi_controller			spi_master
#define SPI_CONTROLLER_HALF_DUPLEX	SPI_MASTER_HALF_DUPLEX
#define SPI_CONTROLLER_NO_RX		SPI_MASTER_NO_RX
#define SPI_CONTROLLER_NO_TX		SPI_MASTER_NO_TX
#endif

static inline struct spi_controller *esp_spi_controller(const struct spi_device *spi)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
	return spi->master;
#else
	return spi->controller;
#endif
}

/* Say it at once if a controller cannot work, and not with an error of the first
 * transfer. */
static inline int esp_spi_check_controller(struct spi_device *spi, bool full_duplex)
{
	const struct spi_controller *controller = esp_spi_controller(spi);
	const char *reason;

	if (!controller->transfer && !controller->transfer_one &&
	    !controller->transfer_one_message)
		reason = "is only for memory chips";
	else if (controller->flags & (SPI_CONTROLLER_NO_RX | SPI_CONTROLLER_NO_TX))
		reason = "has only one direction";
	else if (full_duplex && controller->flags & SPI_CONTROLLER_HALF_DUPLEX)
		reason = "cannot send and receive at the same time";
	else
		return 0;
	dev_err(&spi->dev, "this SPI controller %s\n", reason);
	return -EOPNOTSUPP;
}

/* The most bytes in one transfer. The SPI core splits longer ones since 6.1 only. */
static inline size_t esp_spi_transfer_limit(struct spi_device *spi)
{
	return min(spi_max_transfer_size(spi), spi_max_message_size(spi));
}

#endif
