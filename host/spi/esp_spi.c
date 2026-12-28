// SPDX-License-Identifier: GPL-2.0-only
/*
 * The SPI driver. The Device Tree selects the protocol on the bus:
 *
 *   "espressif,esp32-spi"       full duplex, the default of the overlays
 *   "espressif,esp32-spi-hd"    half duplex, with one, two or four data lines
 *   "espressif,esp32-spi-card"  SDIO over the SPI wires, for the firmware for SDIO
 */
#include <linux/module.h>
#include <linux/of_device.h>
#include <linux/spi/spi.h>
#include <linux/version.h>
#ifdef ESP_BUILD_SPI
#include "esp_spi_common.h"
#endif
#ifdef ESP_BUILD_SPI_CARD
#include "esp_spi_card.h"
#endif
#include "esp_transport_backend.h"

struct esp_spi_kind {
	int (*probe)(struct spi_device *spi);
	void (*remove)(struct spi_device *spi);
};

#ifdef ESP_BUILD_SPI
static unsigned int default_clockspeed;

static unsigned int spi_clockspeed;
module_param(spi_clockspeed, uint, 0444);
MODULE_PARM_DESC(spi_clockspeed, "Full-duplex SPI initial clock in MHz (0: use clockspeed)");

static unsigned int spi_hd_clockspeed;
module_param(spi_hd_clockspeed, uint, 0444);
MODULE_PARM_DESC(spi_hd_clockspeed, "SPI-HD/QSPI initial clock in MHz (0: use clockspeed)");

static int esp_spi_duplex_probe(struct spi_device *spi)
{
	return esp_spi_common_probe(spi, &esp_spi_duplex_protocol,
				    spi_clockspeed ? spi_clockspeed : default_clockspeed);
}

static int esp_spi_half_duplex_probe(struct spi_device *spi)
{
	return esp_spi_common_probe(spi, &esp_spi_half_duplex_protocol,
				    spi_hd_clockspeed ? spi_hd_clockspeed :
							default_clockspeed);
}

static const struct esp_spi_kind esp_spi_duplex = {
	.probe = esp_spi_duplex_probe,
	.remove = esp_spi_common_remove,
};

static const struct esp_spi_kind esp_spi_half_duplex = {
	.probe = esp_spi_half_duplex_probe,
	.remove = esp_spi_common_remove,
};
#endif

#ifdef ESP_BUILD_SPI_CARD
static const struct esp_spi_kind esp_spi_card = {
	.probe = esp_spi_card_probe,
	.remove = esp_spi_card_remove,
};
#endif

static const struct of_device_id esp_spi_of_match[] = {
#ifdef ESP_BUILD_SPI
	{ .compatible = "espressif,esp32-spi", .data = &esp_spi_duplex },
	{ .compatible = "espressif,esp32-spi-hd", .data = &esp_spi_half_duplex },
#endif
#ifdef ESP_BUILD_SPI_CARD
	{ .compatible = "espressif,esp32-spi-card", .data = &esp_spi_card },
#endif
	{}
};
MODULE_DEVICE_TABLE(of, esp_spi_of_match);

static const struct spi_device_id esp_spi_ids[] = {
#ifdef ESP_BUILD_SPI
	{ "esp32-spi", (kernel_ulong_t)&esp_spi_duplex },
	{ "esp32-spi-hd", (kernel_ulong_t)&esp_spi_half_duplex },
#endif
#ifdef ESP_BUILD_SPI_CARD
	{ "esp32-spi-card", (kernel_ulong_t)&esp_spi_card },
#endif
	{}
};
MODULE_DEVICE_TABLE(spi, esp_spi_ids);

static const struct esp_spi_kind *esp_spi_get_kind(struct spi_device *spi)
{
	const struct of_device_id *match = of_match_device(esp_spi_of_match, &spi->dev);
	const struct spi_device_id *id;

	if (match)
		return match->data;
	id = spi_get_device_id(spi);
	return id ? (const struct esp_spi_kind *)id->driver_data : NULL;
}

static int esp_spi_probe(struct spi_device *spi)
{
	const struct esp_spi_kind *kind = esp_spi_get_kind(spi);

	return kind ? kind->probe(spi) : -ENODEV;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 18, 0)
static int esp_spi_remove(struct spi_device *spi)
{
	esp_spi_get_kind(spi)->remove(spi);
	return 0;
}
#else
static void esp_spi_remove(struct spi_device *spi)
{
	esp_spi_get_kind(spi)->remove(spi);
}
#endif

static struct spi_driver esp_spi_driver = {
	.driver = {
#ifdef ESP_BUILD_SPI
		.name = "esp_spi",
#else
		/* The module for SDIO only, which may be next to the one for SPI */
		.name = "esp_spi_card",
#endif
		.of_match_table = esp_spi_of_match,
	},
	.probe = esp_spi_probe,
	.remove = esp_spi_remove,
	.id_table = esp_spi_ids,
};

int esp_spi_init_interface_layer(u32 speed)
{
#ifdef ESP_BUILD_SPI
	default_clockspeed = speed;
#endif
	return spi_register_driver(&esp_spi_driver);
}

void esp_spi_deinit_interface_layer(void)
{
	spi_unregister_driver(&esp_spi_driver);
}
