// SPDX-License-Identifier: GPL-2.0-only
/*
 * The SPI driver. The Device Tree selects the protocol on the bus: full duplex
 * with "espressif,esp32-spi", the default of the overlays, or half duplex with
 * "espressif,esp32-spi-hd".
 */
#include <linux/module.h>
#include <linux/of_device.h>
#include <linux/spi/spi.h>
#include <linux/version.h>
#include "esp_transport_backend.h"

struct esp_spi_engine {
	int (*probe)(struct spi_device *);
	void (*remove)(struct spi_device *);
};

static const struct esp_spi_engine duplex_engine = {
	.probe = esp_spi_duplex_probe,
	.remove = esp_spi_duplex_remove,
};
static const struct esp_spi_engine half_duplex_engine = {
	.probe = esp_spi_hd_probe,
	.remove = esp_spi_hd_remove,
};

static const struct of_device_id esp_spi_of_match[] = {
	{ .compatible = "espressif,esp32-spi", .data = &duplex_engine },
	{ .compatible = "espressif,esp32-spi-hd", .data = &half_duplex_engine },
	{}
};
MODULE_DEVICE_TABLE(of, esp_spi_of_match);

static const struct spi_device_id esp_spi_ids[] = {
	{ "esp32-spi", (kernel_ulong_t)&duplex_engine },
	{ "esp32-spi-hd", (kernel_ulong_t)&half_duplex_engine },
	{}
};
MODULE_DEVICE_TABLE(spi, esp_spi_ids);

static const struct esp_spi_engine *esp_spi_match_engine(struct spi_device *spi)
{
	const struct of_device_id *match;
	const struct spi_device_id *id;

	match = of_match_device(esp_spi_of_match, &spi->dev);
	if (match)
		return match->data;
	id = spi_get_device_id(spi);
	return id ? (const struct esp_spi_engine *)id->driver_data : NULL;
}

static int esp_spi_frontend_probe(struct spi_device *spi)
{
	const struct esp_spi_engine *engine = esp_spi_match_engine(spi);

	return engine ? engine->probe(spi) : -ENODEV;
}

static void esp_spi_frontend_remove_common(struct spi_device *spi)
{
	const struct esp_spi_engine *engine = esp_spi_match_engine(spi);

	if (engine)
		engine->remove(spi);
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 18, 0)
static int esp_spi_frontend_remove(struct spi_device *spi)
{
	esp_spi_frontend_remove_common(spi);
	return 0;
}
#else
static void esp_spi_frontend_remove(struct spi_device *spi)
{
	esp_spi_frontend_remove_common(spi);
}
#endif

static struct spi_driver esp_spi_driver = {
	.driver = {
		.name = "esp_spi",
		.of_match_table = esp_spi_of_match,
	},
	.probe = esp_spi_frontend_probe,
	.remove = esp_spi_frontend_remove,
	.id_table = esp_spi_ids,
};

int esp_spi_init_interface_layer(u32 speed)
{
	/* Dispatcher sets independent defaults for both before registration. */
	(void)speed;
	return spi_register_driver(&esp_spi_driver);
}

void esp_spi_deinit_interface_layer(void)
{
	spi_unregister_driver(&esp_spi_driver);
}
