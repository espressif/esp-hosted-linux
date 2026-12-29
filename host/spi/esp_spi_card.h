/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ESP_SPI_CARD_H
#define ESP_SPI_CARD_H

#include <linux/types.h>

struct mmc_command;
struct spi_device;

#define ESP_SPI_CARD_BLOCK_BYTES	512U
#define ESP_SPI_CARD_BLOCKS		32U	/* at most in one command */

struct esp_spi_card {
	struct spi_device *spi;
	u32 hz;
	/* What the card has sent is in rx[at..end). tx has idle bytes from "end" on. */
	u8 *tx, *rx;
	size_t at, end;
	u16 crc_table[256];
};

int esp_spi_card_init(struct esp_spi_card *card, struct spi_device *spi);
void esp_spi_card_exit(struct esp_spi_card *card);
/* How many blocks fit into a transfer of this controller, or 0 */
unsigned int esp_spi_card_max_blocks(struct spi_device *spi);

/* For these two the caller has locked the bus. */
int esp_spi_card_power_on(struct esp_spi_card *card);
/* The result is in cmd->error, cmd->resp and cmd->data, as the MMC core wants it. */
void esp_spi_card_command(struct esp_spi_card *card, struct mmc_command *cmd);

/* The MMC host, in esp_spi_card_host.c */
int esp_spi_card_probe(struct spi_device *spi);
void esp_spi_card_remove(struct spi_device *spi);

#endif
