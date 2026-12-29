// SPDX-License-Identifier: GPL-2.0-only
/*
 * The card SPI protocol: SDIO over the wires of SPI. ESP32, ESP32-C5, C6 and C61 can
 * do that with the firmware for SDIO. CMD is MOSI, DAT0 is MISO, DAT3 is the chip
 * select and DAT1 the interrupt. Handshake and Data Ready are not needed.
 *
 * This file is only about what is on the bus: commands, their answers, and blocks of
 * data with checksums. esp_spi_card_host.c gives it to the MMC core.
 */
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mmc/core.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/sdio.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>

#include "esp_spi_card.h"
#include "esp_spi_controller.h"

#define CARD_FRAME_BYTES	6U
#define CARD_CRC_BYTES		2U
/* A card answers within 8 bytes, and the longest answer has 5 */
#define CARD_ANSWER_BYTES	14U
/* Between two blocks which are written, for the answer of the card */
#define CARD_WRITE_GAP		8U
#define CARD_COMMAND_BYTES	32U	/* a command, its answer, and to align the length */
#define CARD_BLOCK_EXTRA_BYTES	(1U + CARD_CRC_BYTES + CARD_WRITE_GAP)
#define CARD_BUFFER_BYTES	(CARD_COMMAND_BYTES + 256U + \
				 ESP_SPI_CARD_BLOCKS * (ESP_SPI_CARD_BLOCK_BYTES + CARD_BLOCK_EXTRA_BYTES))
#define CARD_POWER_ON_BYTES	16U	/* at least 74 clocks */
#define CARD_TIMEOUT_MS		500U

#define CARD_TOKEN		0xfeU	/* before every block, but ... */
#define CARD_TOKEN_WRITE_BLOCKS	0xfcU	/* ... this one if the write has block mode */
#define CARD_ACCEPTED		0x05U
#define CARD_ACCEPT_MASK	0x1fU

static u8 card_crc7(const u8 *data, size_t bytes)
{
	u8 crc = 0;
	int bit;

	while (bytes--) {
		crc ^= *data++;
		for (bit = 0; bit < 8; bit++)
			crc = crc << 1 ^ (crc & 0x80 ? 0x12 : 0);
	}
	return crc | 1;
}

static void card_crc16_init(u16 *table)
{
	unsigned int i, bit;

	for (i = 0; i < 256; i++) {
		u16 crc = i << 8;

		for (bit = 0; bit < 8; bit++)
			crc = crc << 1 ^ (crc & 0x8000 ? 0x1021 : 0);
		table[i] = crc;
	}
}

static u16 card_crc16(const u16 *table, const u8 *data, size_t bytes)
{
	u16 crc = 0;

	while (bytes--)
		crc = crc << 8 ^ table[(crc >> 8 ^ *data++) & 0xff];
	return crc;
}

/* Send what is in tx from "end" on. The card stays selected afterwards. */
static int card_transfer(struct esp_spi_card *card, size_t bytes, bool keep)
{
	struct spi_transfer xfer = {
		.tx_buf = card->tx + card->end,
		.rx_buf = card->rx + card->end,
		.len = bytes,
		.speed_hz = card->hz,
		.cs_change = keep,
	};
	struct spi_message message;
	int ret;

	spi_message_init_with_transfers(&message, &xfer, 1);
	ret = spi_sync_locked(card->spi, &message);
	if (!ret)
		card->end += bytes;
	return ret;
}

/* The next bytes from the card, which may have to be fetched first */
static u8 *card_take(struct esp_spi_card *card, size_t bytes)
{
	size_t have = card->end - card->at, more;
	u8 *data;

	if (have < bytes) {
		more = ALIGN(max_t(size_t, bytes - have, 16), 4);
		if (card->end + more > CARD_BUFFER_BYTES) {
			memmove(card->rx, card->rx + card->at, have);
			card->at = 0;
			card->end = ALIGN(have, 4);
			if (card->end != have) {
				memmove(card->rx + card->end - have, card->rx, have);
				card->at = card->end - have;
			}
		}
		memset(card->tx + card->end, 0xff, more);
		if (card_transfer(card, more, true))
			return NULL;
	}
	data = card->rx + card->at;
	card->at += bytes;
	return data;
}

/* The first byte which is not "idle" */
static int card_wait(struct esp_spi_card *card, u8 idle)
{
	unsigned long end = jiffies + msecs_to_jiffies(CARD_TIMEOUT_MS);
	unsigned int count = 0;
	u8 *data;

	for (;; count++) {
		data = card_take(card, 1);
		if (!data)
			return -EIO;
		if (*data != idle)
			return *data;
		if (!(count & 63) && time_after(jiffies, end))
			return -ETIMEDOUT;
	}
}

/* The core expects the answer in this form, and the errors as those of an SD host. */
static int card_answer(struct esp_spi_card *card, struct mmc_command *cmd)
{
	unsigned int tries;
	u8 *data, r1;

	for (tries = 0; ; tries++) {
		data = card_take(card, 1);
		if (!data)
			return -EIO;
		if (!(*data & 0x80))
			break;
		if (tries == 8)
			return -ETIMEDOUT;
	}
	r1 = *data;
	cmd->resp[0] = r1;
	switch (mmc_spi_resp_type(cmd)) {
	case MMC_RSP_SPI_R2:		/* also R5 */
		data = card_take(card, 1);
		if (!data)
			return -EIO;
		cmd->resp[0] |= *data << 8;
		break;
	case MMC_RSP_SPI_R3:		/* also R4 and R7 */
		data = card_take(card, 4);
		if (!data)
			return -EIO;
		cmd->resp[1] = (u32)data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3];
		break;
	default:
		break;
	}
	if (r1 & (R1_SPI_PARAMETER | R1_SPI_ADDRESS))
		return -ERANGE;
	if (r1 & R1_SPI_ILLEGAL_COMMAND)
		return -EINVAL;
	if (r1 & R1_SPI_COM_CRC)
		return -EILSEQ;
	return 0;
}

static void card_frame(struct esp_spi_card *card, const struct mmc_command *cmd)
{
	u8 *tx = card->tx;

	tx[0] = 0x40 | cmd->opcode;
	tx[1] = cmd->arg >> 24;
	tx[2] = cmd->arg >> 16;
	tx[3] = cmd->arg >> 8;
	tx[4] = cmd->arg;
	tx[5] = card_crc7(tx, 5);
	card->end = 0;
	card->at = CARD_FRAME_BYTES;
}

static int card_read_blocks(struct esp_spi_card *card, struct mmc_data *data)
{
	unsigned int block;
	int token;
	u8 *from;

	for (block = 0; block < data->blocks; block++) {
		token = card_wait(card, 0xff);
		if (token < 0)
			return token;
		if (token != CARD_TOKEN)
			return -EIO;
		from = card_take(card, data->blksz + CARD_CRC_BYTES);
		if (!from)
			return -EIO;
		/* Data and checksum add up to zero */
		if (card_crc16(card->crc_table, from, data->blksz + CARD_CRC_BYTES))
			return -EILSEQ;
		if (sg_pcopy_from_buffer(data->sg, data->sg_len, from, data->blksz,
					 block * data->blksz) != data->blksz)
			return -EIO;
		data->bytes_xfered += data->blksz;
	}
	return 0;
}

/* Has the card taken the block, and is it ready for the next one? */
static int card_block_taken(struct esp_spi_card *card, struct mmc_data *data)
{
	int answer = card_wait(card, 0xff);

	if (answer < 0)
		return answer;
	if ((answer & CARD_ACCEPT_MASK) != CARD_ACCEPTED)
		return -EILSEQ;
	answer = card_wait(card, 0x00);
	if (answer < 0)
		return answer;
	data->bytes_xfered += data->blksz;
	return 0;
}

static size_t card_put_block(struct esp_spi_card *card, struct mmc_data *data,
			     bool block_mode, unsigned int block, size_t to)
{
	u8 *tx = card->tx + to;
	u16 crc;

	*tx++ = block_mode ? CARD_TOKEN_WRITE_BLOCKS : CARD_TOKEN;
	sg_pcopy_to_buffer(data->sg, data->sg_len, tx, data->blksz, block * data->blksz);
	crc = card_crc16(card->crc_table, tx, data->blksz);
	tx[data->blksz] = crc >> 8;
	tx[data->blksz + 1] = crc;
	return 1 + data->blksz + CARD_CRC_BYTES;
}

static int card_write_blocks(struct esp_spi_card *card, struct mmc_command *cmd,
			     struct mmc_data *data)
{
	const bool block_mode = cmd->arg & BIT(27);
	const size_t step = data->blksz + CARD_BLOCK_EXTRA_BYTES;
	size_t first = CARD_FRAME_BYTES + CARD_ANSWER_BYTES, to = first;
	unsigned int block;
	int ret;

	/* All blocks at once. Between them is enough time for the answer. */
	memset(card->tx + CARD_FRAME_BYTES, 0xff, CARD_ANSWER_BYTES);
	for (block = 0; block < data->blocks; block++, to += step)
		memset(card->tx + to + card_put_block(card, data, block_mode, block, to),
		       0xff, CARD_WRITE_GAP);
	/* An old byte here would be the start of a command for the card. */
	memset(card->tx + to, 0xff, ALIGN(to, 4) - to);
	ret = card_transfer(card, ALIGN(to, 4), true);
	if (ret)
		return ret;
	ret = card_answer(card, cmd);
	if (ret) {
		cmd->error = ret;
		return 0;
	}
	for (block = 0; block < data->blocks; block++) {
		card->at = first + block * step + step - CARD_WRITE_GAP;
		ret = card_block_taken(card, data);
		if (ret)
			return ret;
		/* It was still busy when the next block came. */
		if (block + 1 < data->blocks && card->at > first + (block + 1) * step)
			return -EILSEQ;
	}
	return 0;
}

void esp_spi_card_command(struct esp_spi_card *card, struct mmc_command *cmd)
{
	struct mmc_data *data = cmd->data;
	size_t bytes = CARD_FRAME_BYTES + CARD_ANSWER_BYTES;
	int ret;

	cmd->error = 0;
	card_frame(card, cmd);
	if (data && data->flags & MMC_DATA_WRITE) {
		data->error = card_write_blocks(card, cmd, data);
	} else {
		if (data)
			bytes += data->blocks * (data->blksz + CARD_BLOCK_EXTRA_BYTES);
		bytes = ALIGN(bytes, 4);
		memset(card->tx + CARD_FRAME_BYTES, 0xff, bytes - CARD_FRAME_BYTES);
		ret = card_transfer(card, bytes, true);
		cmd->error = ret ? ret : card_answer(card, cmd);
		if (data && !cmd->error)
			data->error = card_read_blocks(card, data);
	}
	/* A card needs some clocks after a command. The last one ends the selection. */
	card->end = 0;
	memset(card->tx, 0xff, 4);
	ret = card_transfer(card, 4, false);
	if (ret && !cmd->error)
		cmd->error = ret;
}

/* A card needs some clocks without the chip select before its first command. Without
 * them it can miss a bit of that command, and it may never answer. */
int esp_spi_card_power_on(struct esp_spi_card *card)
{
	int ret;

	card->end = 0;
	memset(card->tx, 0xff, CARD_POWER_ON_BYTES);
	card->spi->mode |= SPI_NO_CS;
	ret = card_transfer(card, CARD_POWER_ON_BYTES, false);
	card->spi->mode &= ~SPI_NO_CS;
	return ret;
}

/* A command and its data are one transfer. */
unsigned int esp_spi_card_max_blocks(struct spi_device *spi)
{
	size_t limit = min_t(size_t, esp_spi_transfer_limit(spi), CARD_BUFFER_BYTES);

	if (limit < CARD_COMMAND_BYTES)
		return 0;
	return min_t(size_t, ESP_SPI_CARD_BLOCKS, (limit - CARD_COMMAND_BYTES) /
		     (ESP_SPI_CARD_BLOCK_BYTES + CARD_BLOCK_EXTRA_BYTES));
}

int esp_spi_card_init(struct esp_spi_card *card, struct spi_device *spi)
{
	card->spi = spi;
	card->hz = spi->max_speed_hz;
	card_crc16_init(card->crc_table);
	card->tx = kmalloc(CARD_BUFFER_BYTES, GFP_KERNEL);
	card->rx = kmalloc(CARD_BUFFER_BYTES, GFP_KERNEL);
	if (card->tx && card->rx)
		return 0;
	esp_spi_card_exit(card);
	return -ENOMEM;
}

void esp_spi_card_exit(struct esp_spi_card *card)
{
	kfree(card->tx);
	kfree(card->rx);
	card->tx = NULL;
	card->rx = NULL;
}
