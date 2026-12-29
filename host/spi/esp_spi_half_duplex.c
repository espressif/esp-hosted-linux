// SPDX-License-Identifier: GPL-2.0-only
/*
 * The half duplex SPI protocol: the one of the SPI slave hardware in ESP chips. A
 * command, an address and a dummy byte, and then data in one direction, on one, two
 * or four lines. The chip has a small shared buffer, with registers in it, and DMA
 * for the frames. Commands and registers are in esp_spi_hd_wire.h.
 *
 * One line is used until the firmware runs, and always for registers and for small
 * frames. Data Ready says that the chip has something to read, and a register how
 * many buffers for frames it has free.
 */
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "utils.h"
#include "esp_api.h"
#include "esp_host_wire_bounds.h"
#include "esp_kernel_port.h"
#include "esp_spi_common.h"
#include "esp_spi_controller.h"
#include "esp_spi_hd_wire.h"
#include "esp_utils.h"

#define SPI_HD_TX_BATCH_MAX		3200U
#define SPI_HD_TX_SEGMENT_MIN		4U
#define SPI_HD_INITIAL_CLK_MHZ		10U
#define SPI_HD_MAX_CLK_MHZ		80U
#define SPIHD_READY_TIMEOUT_MS		5000U
#define SPIHD_READY_POLL_MS		100U
#define SPIHD_CREDIT_TIMEOUT_MS		200U
#define SPIHD_RESET_SETTLE_MS		300U
/* The most in one turn of the thread, so that neither direction waits for long */
#define SPIHD_RX_WORK_QUOTA		3U
#define SPIHD_TX_WORK_QUOTA		2U

/* ---- bus ---- */

struct esp_hd_bus {
	struct spi_device *spi;
	u8 *tx;
	u8 *rx;
	u32 max_bytes;		/* of data in one command */
	u32 one_line_hz;	/* also for all commands without data */
	u32 many_lines_hz;
	u32 real_hz[2];		/* what the controller made of these two */
	bool full_duplex;	/* The controller can send while it receives. */
	bool words;		/* It can send 32 bits at a time. */
};

#define ESP_HD_HEAD_BYTES	3U	/* command, address and dummy */
/* Where data starts in the buffer if it does not follow the head on the same
 * lines. It has a cache line of its own then. */
#define ESP_HD_DATA_OFFSET	128U
/* Setting up several transfers takes longer than so much data on one line. */
#define ESP_HD_ONE_LINE_BYTES	256U

/* Some controllers make the clocks of the dummy byte themselves. */
static void esp_hd_set_dummy(struct spi_transfer *xfer)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
	xfer->dummy_data = 1;
#endif
}

/* End the frame after this transfer. Without a delay of zero ns, the SPI core
 * waits for 10 us. */
static void esp_hd_end_frame(struct spi_transfer *xfer)
{
	xfer->cs_change = 1;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 5, 0)
	xfer->cs_change_delay.unit = SPI_DELAY_UNIT_NSECS;
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0)
	xfer->cs_change_delay_unit = SPI_DELAY_UNIT_NSECS;
#endif
}

/* Say it if a board gets another clock than it asks for. */
static void esp_hd_show_clock(struct esp_hd_bus *bus,
			      const struct spi_transfer *xfer, bool many)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0)
	if (xfer->effective_speed_hz == bus->real_hz[many])
		return;
	bus->real_hz[many] = xfer->effective_speed_hz;
	dev_info(&bus->spi->dev, "clock with %s: %u Hz, asked for %u Hz\n",
		 many ? "several lines" : "one line", xfer->effective_speed_hz,
		 xfer->speed_hz);
#endif
}

static int esp_hd_transfer(struct esp_hd_bus *bus, struct spi_transfer *xfer,
			   unsigned int count)
{
	struct spi_message msg;
	int ret;

	spi_message_init_with_transfers(&msg, xfer, count);
	ret = spi_sync(bus->spi, &msg);
	if (!ret && msg.actual_length != msg.frame_length)
		ret = -EIO;
	return ret;
}

static void esp_hd_put_head(u8 *head, u8 command, u8 address)
{
	head[0] = command;
	head[1] = address;
	head[2] = 0;
}

/* Everything on one line is a single transfer if the controller can do that, so
 * that nothing happens to the bus between the head and the data. */
static int esp_hd_one_line(struct esp_hd_bus *bus, u8 command, u8 address,
			   const void *to_chip, void *from_chip, u32 bytes)
{
	struct spi_transfer xfer[2] = {
		{ .tx_buf = bus->tx, .len = ESP_HD_HEAD_BYTES + bytes,
		  .speed_hz = bus->one_line_hz },
	};
	const bool split = from_chip && !bus->full_duplex;
	const u8 *reply = split ? bus->rx : bus->rx + ESP_HD_HEAD_BYTES;
	int ret;

	esp_hd_put_head(bus->tx, command, address);
	if (to_chip) {
		memcpy(bus->tx + ESP_HD_HEAD_BYTES, to_chip, bytes);
	} else if (split) {
		xfer[0].len = ESP_HD_HEAD_BYTES;
		xfer[1].rx_buf = bus->rx;
		xfer[1].len = bytes;
		xfer[1].speed_hz = bus->one_line_hz;
	} else if (from_chip) {
		memset(bus->tx + ESP_HD_HEAD_BYTES, 0, bytes);
		xfer[0].rx_buf = bus->rx;
	}
	ret = esp_hd_transfer(bus, xfer, split ? 2 : 1);
	if (ret)
		return ret;
	if (from_chip)
		memcpy(from_chip, reply, bytes);
	esp_hd_show_clock(bus, xfer, false);
	return 0;
}

/* A controller sends each word from its highest bit on. */
static void esp_hd_swap_words(void *data, u32 bytes)
{
	u32 *words = data, i;

	for (i = 0; i < bytes / sizeof(*words); i++)
		cpu_to_be32s(&words[i]);
}

/* The address of a read command is on all lines, that of a write command on one.
 * Each part is a transfer of its own, because a controller may have to know the
 * parts. With "last", the command which ends the buffer follows at once. */
static int esp_hd_many_lines(struct esp_hd_bus *bus, u8 lines, u8 command,
			     const void *to_chip, void *from_chip, u32 bytes, bool last)
{
	const u32 hz = bus->many_lines_hz;
	u8 *data = from_chip ? from_chip : bus->tx + ESP_HD_DATA_OFFSET;
	struct spi_transfer xfer[5] = {
		{ .tx_buf = bus->tx, .len = 1, .speed_hz = hz },
		{ .tx_buf = bus->tx + 1, .len = 1, .speed_hz = hz,
		  .tx_nbits = from_chip ? lines : 1 },
		{ .tx_buf = bus->tx + 2, .len = 1, .speed_hz = hz },
		{ .len = bytes, .speed_hz = hz, .bits_per_word = bus->words ? 32 : 8 },
		{ .tx_buf = bus->tx + ESP_HD_HEAD_BYTES, .len = ESP_HD_HEAD_BYTES,
		  .speed_hz = bus->one_line_hz },
	};
	int ret;

	if (from_chip)
		command |= lines == 4 ? SPIHD_QIO_MASK : SPIHD_DIO_MASK;
	else
		command |= lines == 4 ? SPIHD_QIO_DATA_ONLY_MASK :
					SPIHD_DIO_DATA_ONLY_MASK;
	esp_hd_put_head(bus->tx, command, 0);
	esp_hd_set_dummy(&xfer[2]);
	if (from_chip) {
		xfer[3].rx_buf = data;
		xfer[3].rx_nbits = lines;
	} else {
		memcpy(data, to_chip, bytes);
		if (bus->words)
			esp_hd_swap_words(data, bytes);
		xfer[3].tx_buf = data;
		xfer[3].tx_nbits = lines;
	}
	if (last) {
		esp_hd_put_head(bus->tx + ESP_HD_HEAD_BYTES,
				from_chip ? SPIHD_CMD_INT0 : SPIHD_CMD_WR_END, 0);
		esp_hd_end_frame(&xfer[3]);
	}
	ret = esp_hd_transfer(bus, xfer, last ? 5 : 4);
	if (ret)
		return ret;
	if (from_chip && bus->words)
		esp_hd_swap_words(data, bytes);
	esp_hd_show_clock(bus, &xfer[3], true);
	return 0;
}

static int esp_hd_command(struct esp_hd_bus *bus, u8 command)
{
	return esp_hd_one_line(bus, command, 0, NULL, NULL, 0);
}

/* The shared buffer, always with one line */
static int esp_hd_read(struct esp_hd_bus *bus, u8 address, void *data, u32 bytes)
{
	if (bytes > bus->max_bytes)
		return -EMSGSIZE;
	return esp_hd_one_line(bus, SPIHD_CMD_RDBUF, address, NULL, data, bytes);
}

static int esp_hd_write(struct esp_hd_bus *bus, u8 address, const void *data, u32 bytes)
{
	if (bytes > bus->max_bytes)
		return -EMSGSIZE;
	return esp_hd_one_line(bus, SPIHD_CMD_WRBUF, address, data, NULL, bytes);
}

/* How many lines, up to "max", the controller has for the data to or from the chip */
static u8 esp_hd_lines(const struct spi_device *spi, bool to_chip, u8 max)
{
	/* With several lines a read command has its address on them too. */
	const u32 four = SPI_TX_QUAD | (to_chip ? 0 : SPI_RX_QUAD);
	const u32 two = SPI_TX_DUAL | (to_chip ? 0 : SPI_RX_DUAL);

	if (max >= 4 && (spi->mode & four) == four)
		return 4;
	return max >= 2 && (spi->mode & two) == two ? 2 : 1;
}

static int esp_hd_dma(struct esp_hd_bus *bus, u8 max_lines,
		      const void *to_chip, void *from_chip, u32 bytes, bool last)
{
	const u8 command = from_chip ? SPIHD_CMD_RDDMA : SPIHD_CMD_WRDMA;
	const u8 lines = bytes <= ESP_HD_ONE_LINE_BYTES || bytes % sizeof(u32) ? 1 :
			 esp_hd_lines(bus->spi, !from_chip, max_lines);
	int ret;

	if (bytes > bus->max_bytes)
		return -EMSGSIZE;
	if (lines > 1)
		return esp_hd_many_lines(bus, lines, command, to_chip, from_chip, bytes, last);
	ret = esp_hd_one_line(bus, command, 0, to_chip, from_chip, bytes);
	if (ret || !last)
		return ret;
	return esp_hd_command(bus, from_chip ? SPIHD_CMD_INT0 :
			      SPIHD_CMD_WR_END);
}

/* One DMA buffer of the chip. Little data uses one line, however many are allowed.
 * "last" ends the buffer. The data from the chip must go to memory for DMA. */
static int esp_hd_send(struct esp_hd_bus *bus, u8 max_lines,
		       const void *data, u32 bytes, bool last)
{
	return esp_hd_dma(bus, max_lines, data, NULL, bytes, last);
}

static int esp_hd_receive(struct esp_hd_bus *bus, u8 max_lines,
			  void *data, u32 bytes, bool last)
{
	return esp_hd_dma(bus, max_lines, NULL, data, bytes, last);
}

static void esp_hd_exit(struct esp_hd_bus *bus)
{
	kfree(bus->tx);
	kfree(bus->rx);
	bus->tx = NULL;
	bus->rx = NULL;
}

/* The controller may lower "max_bytes". */
static int esp_hd_init(struct esp_hd_bus *bus, struct spi_device *spi, u32 max_bytes)
{
	const struct spi_controller *controller = esp_spi_controller(spi);
	const u32 word_sizes = controller->bits_per_word_mask;
	size_t limit = esp_spi_transfer_limit(spi);
	int ret;

	ret = esp_spi_check_controller(spi, false);
	if (ret)
		return ret;
	if (word_sizes && !(word_sizes & SPI_BPW_MASK(8))) {
		dev_err(&spi->dev, "this SPI controller cannot send single bytes\n");
		return -EOPNOTSUPP;
	}
	/* Flags which change the order of the bits, or what the lines are for */
	if (spi->mode & (SPI_LSB_FIRST | SPI_3WIRE | SPI_LOOP | SPI_NO_CS)) {
		dev_err(&spi->dev, "half duplex does not work with SPI mode 0x%x\n",
			(unsigned int)spi->mode);
		return -EINVAL;
	}
	/* The data has a command before it and maybe one after it. */
	if (limit <= 2 * ESP_HD_HEAD_BYTES + sizeof(u32))
		return -EMSGSIZE;
	limit = (limit - 2 * ESP_HD_HEAD_BYTES) & ~(sizeof(u32) - 1);

	bus->spi = spi;
	bus->max_bytes = min_t(size_t, max_bytes, limit);
	bus->one_line_hz = spi->max_speed_hz;
	bus->many_lines_hz = spi->max_speed_hz;
	bus->full_duplex = !(controller->flags & SPI_CONTROLLER_HALF_DUPLEX);
	bus->words = word_sizes & SPI_BPW_MASK(32);
	bus->tx = kmalloc(ESP_HD_DATA_OFFSET + bus->max_bytes, GFP_KERNEL);
	bus->rx = kmalloc(ESP_HD_HEAD_BYTES + bus->max_bytes, GFP_KERNEL);
	if (bus->tx && bus->rx)
		return 0;
	esp_hd_exit(bus);
	return -ENOMEM;
}

/* ---- registers ---- */

struct esp_spi_half_duplex {
	struct esp_spi esp;		/* first */
	struct esp_hd_bus bus;
	u8 *tx_batch;

	/* Clocks. Registers and commands have a limit of their own. */
	u32 board_control_max_hz;
	u32 control_max_hz;
	u32 payload_max_hz;
	u8 data_lines;

	/* What the firmware can do and take */
	bool append_dma;
	bool tx_len_mirror;
	u32 rx_limit;
	u32 tx_segment_max;
	u32 rx_credit_window;

	/* The session. The counters are cumulative, on both sides. */
	u32 session_lo;
	u32 session_hi;
	u32 rx_byte_count;
	u32 tx_segment_count;
	u32 rx_credit_limit;		/* as published by the chip */
	u8 rx_retries;
	/* A buffer may have reached the wire without the command which ends it. */
	bool tx_inflight;
	bool rx_inflight;
};

static struct esp_spi_half_duplex *to_hd(struct esp_spi *esp)
{
	return container_of(esp, struct esp_spi_half_duplex, esp);
}

/* The lowest clock which the user, the board and the firmware allow */
static void spihd_update_clock(struct esp_spi_half_duplex *ctx)
{
	u32 hz = min(ctx->esp.mhz * NUMBER_1M, ctx->esp.max_hz);

	if (ctx->payload_max_hz)
		hz = min(hz, ctx->payload_max_hz);
	ctx->bus.many_lines_hz = hz;
	ctx->bus.one_line_hz = min(hz, ctx->control_max_hz);
}

static u32 spihd_get_le32(const u8 *buf)
{
	return (u32)buf[0] |
	       ((u32)buf[1] << 8) |
	       ((u32)buf[2] << 16) |
	       ((u32)buf[3] << 24);
}

static void spihd_put_le32(u8 *buf, u32 value)
{
	buf[0] = value;
	buf[1] = value >> 8;
	buf[2] = value >> 16;
	buf[3] = value >> 24;
}

static int spihd_read_reg_stable(struct esp_spi_half_duplex *ctx, u8 addr, u32 *value)
{
	u8 a[4], b[4];
	int ret;
	int i;

	if (!value)
		return -EINVAL;

	ret = esp_hd_read(&ctx->bus, addr, a, sizeof(a));
	if (ret)
		return ret;

	for (i = 0; i < 3; i++) {
		ret = esp_hd_read(&ctx->bus, addr, b, sizeof(b));
		if (ret)
			return ret;
		if (!memcmp(a, b, sizeof(a))) {
			*value = spihd_get_le32(b);
			return 0;
		}
		memcpy(a, b, sizeof(a));
	}

	/* Changing/torn cumulative words must not masquerade as a stable
	 * snapshot: the caller may use this value to retire a DMA descriptor.
	 */
	return -EAGAIN;
}

/* How much the chip has made ready to read. Most firmware has two copies of this
 * number next to each other. It writes the one behind first and tags every change,
 * and as only one buffer is waiting, equal copies are a good number. */
static int spihd_read_tx_len(struct esp_spi_half_duplex *ctx, u32 *value)
{
	u8 copies[2 * sizeof(u32)];
	int ret;

	if (ctx->append_dma && ctx->tx_len_mirror) {
		ret = esp_hd_read(&ctx->bus, SPIHD_REG_TX_LEN_MIRROR, copies, sizeof(copies));
		if (ret)
			return ret;
		if (!memcmp(copies, copies + sizeof(u32), sizeof(u32))) {
			*value = spihd_get_le32(copies);
			return 0;
		}
	}
	return spihd_read_reg_stable(ctx, SPIHD_REG_TX_BUF_LEN, value);
}

static int spihd_write_reg(struct esp_spi_half_duplex *ctx, u8 addr, u32 value)
{
	u8 buf[4];

	spihd_put_le32(buf, value);
	return esp_hd_write(&ctx->bus, addr, buf, sizeof(buf));
}

/* ---- frames from the chip ---- */

static bool spihd_rx_ack_required(struct esp_spi_half_duplex *ctx, u32 status, u32 pending)
{
	return !(ctx->append_dma && !status && pending &&
		 pending <= ctx->rx_limit);
}

/* Validate all frame boundaries and padding before publishing any frame. */
static int spihd_validate_rx_batch(const u8 *data, size_t total, u32 *frames)
{
	size_t pos = 0;
	u32 count = 0;

	if (!data || !total || !frames)
		return -EINVAL;
	while (pos < total) {
		const struct esp_payload_header *header;
		size_t frame_len, span, i;
		u16 offset, len;

		if (total - pos < sizeof(*header))
			return -EPROTO;
		header = (const struct esp_payload_header *)(data + pos);
		offset = esp_wire_le16_to_cpu(header->offset);
		len = esp_wire_le16_to_cpu(header->len);
		frame_len = (size_t)offset + len;
		if (header->if_type >= ESP_MAX_IF ||
		    !esp_host_wire_span_valid(len, offset, ESP_SPI_FRAME_BYTES, NULL) ||
		    !esp_host_wire_span_valid(len, offset, total - pos, NULL))
			return -EPROTO;
		span = SPIHD_WIRE_SPAN(frame_len);
		if (span > total - pos)
			return -EPROTO;
		for (i = frame_len; i < span; i++)
			if (data[pos + i])
				return -EPROTO;
		pos += span;
		count++;
	}
	*frames = count;
	return 0;
}

static size_t spihd_frame_bytes(const void *frame)
{
	const struct esp_payload_header *header = frame;

	return esp_wire_le16_to_cpu(header->offset) + esp_wire_le16_to_cpu(header->len);
}

/* Takes the skb. */
static int spihd_process_rx_batch(struct esp_spi_half_duplex *ctx, struct sk_buff *skb)
{
	struct sk_buff_head packets;
	struct sk_buff *packet;
	size_t pos = 0, len;
	u32 frames;
	int ret;

	ret = spihd_validate_rx_batch(skb->data, skb->len, &frames);
	if (ret) {
		esp_err("SPI-HD malformed RX batch: bytes=%u consumed=0x%06x limit=%u append=%u\n",
			skb->len, ctx->rx_byte_count, ctx->rx_limit, ctx->append_dma);
		goto free_skb;
	}
	if (frames == 1) {
		skb_trim(skb, spihd_frame_bytes(skb->data));
		esp_spi_received(&ctx->esp, skb);
		return 0;
	}
	/* Allocate every output before any is visible to the receive worker. */
	__skb_queue_head_init(&packets);
	for (; pos < skb->len; pos += SPIHD_WIRE_SPAN(len)) {
		len = spihd_frame_bytes(skb->data + pos);
		packet = esp_spi_alloc_skb(len);
		if (!packet) {
			__skb_queue_purge(&packets);
			ret = -ENOMEM;
			goto free_skb;
		}
		skb_put_data(packet, skb->data + pos, len);
		__skb_queue_tail(&packets, packet);
	}
	while ((packet = __skb_dequeue(&packets)))
		esp_spi_received(&ctx->esp, packet);
free_skb:
	dev_kfree_skb(skb);
	return ret;
}

/* A failed message may have clocked a part of the buffer. */
static int spihd_receive_dma(struct esp_spi_half_duplex *ctx, void *buf, size_t len)
{
	int ret;

	ctx->rx_inflight = true;
	ret = esp_hd_receive(&ctx->bus, ctx->data_lines, buf, len, !ctx->append_dma);
	if (!ret)
		ctx->rx_inflight = false;
	return ret;
}

/* -EAGAIN: there was nothing */
static int spihd_receive_one(struct esp_spi_half_duplex *ctx)
{
	struct sk_buff *skb;
	u32 status_word;
	u32 pending;
	u32 status;
	int ret;

	ret = spihd_read_tx_len(ctx, &status_word);
	if (ret)
		return ret;

	status = status_word & SPIHD_INT_MASK;
	status_word &= SPIHD_TX_BUF_LEN_MASK;
	pending = (status_word - ctx->rx_byte_count) & SPIHD_TX_BUF_LEN_MASK;
	if (pending > ctx->rx_limit || (pending & (SPIHD_FRAME_ALIGNMENT - 1))) {
		esp_err("SPI-HD RX length %u exceeds %u\n",
			pending, ctx->rx_limit);
		return -EMSGSIZE;
	}
	/* Append DMA completion clears DataReady; status and idle still ACK. */
	if (spihd_rx_ack_required(ctx, status, pending)) {
		ret = esp_hd_command(&ctx->bus, SPIHD_CMD_INT1);
		if (ret) {
			ctx->rx_inflight = true;
			return ret;
		}
		/* The ACK may have removed the only notification of pending data. */
		if (pending)
			ctx->rx_inflight = true;
	}
	if (!pending)
		return status ? 0 : -EAGAIN;

	skb = esp_spi_alloc_skb(pending);
	if (!skb)
		return -ENOMEM;

	skb_put(skb, pending);
	ret = spihd_receive_dma(ctx, skb->data, pending);
	if (ret) {
		dev_kfree_skb(skb);
		return ret;
	}

	ctx->rx_byte_count =
		(ctx->rx_byte_count + pending) & SPIHD_TX_BUF_LEN_MASK;

	ret = spihd_process_rx_batch(ctx, skb);
	if (ret)
		ctx->rx_inflight = true;
	return ret;
}

/* Returns whether there was anything, or an error. */
static int spihd_receive(struct esp_spi_half_duplex *ctx)
{
	struct esp_spi *esp = &ctx->esp;
	unsigned int count;
	int ret, ready;

	for (count = 0; count < SPIHD_RX_WORK_QUOTA; count++) {
		if (!esp_spi_active(esp))
			break;
		ready = esp_spi_line(esp, esp->data_ready);
		if (ready < 0)
			return ready;
		if (!ready) {
			ctx->rx_retries = 0;
			break;
		}
		ret = spihd_receive_one(ctx);
		if (ret == -EAGAIN && !ctx->rx_inflight) {
			ready = esp_spi_line(esp, esp->data_ready);
			if (ready < 0)
				return ready;
			if (!ready) {
				ctx->rx_retries = 0;
				break;
			}
			/* An asserted level may not produce a new edge. */
			if (++ctx->rx_retries <= 3) {
				usleep_range(100, 200);
				continue;
			}
		}
		if (ret)
			return ret;
		ctx->rx_retries = 0;
	}
	return count > 0;
}

/* ---- frames to the chip ---- */

/* The outstanding window is smaller than one byte. On a live session,
 * a torn cumulative read spanning a carry is either a valid older credit
 * or outside the window. Retain all 32 bits to reject stale high-byte
 * aliases after a restart; the recovery path verifies session identity. */
static u32 spihd_credit_delta(u32 published, u32 consumed, u32 window)
{
	u32 delta = published - consumed;

	return delta && delta <= window ? delta : 0;
}

static int spihd_wait_tx_credit(struct esp_spi_half_duplex *ctx, bool *cancelled)
{
	u8 raw[sizeof(u32)];
	u32 published = 0, free_slots = 0;
	unsigned long deadline;
	int ret, rx_ret, ready;

	if (!esp_spi_can_send(&ctx->esp)) {
		*cancelled = true;
		return -ESHUTDOWN;
	}
	if (spihd_credit_delta(ctx->rx_credit_limit, ctx->tx_segment_count,
			       ctx->rx_credit_window))
		return 0;
	deadline = jiffies + msecs_to_jiffies(SPIHD_CREDIT_TIMEOUT_MS);
	do {
		if (!esp_spi_can_send(&ctx->esp)) {
			*cancelled = true;
			return -ESHUTDOWN;
		}
		ret = esp_hd_read(&ctx->bus, SPIHD_REG_RX_BUF_LEN, raw, sizeof(raw));
		if (!ret) {
			published = spihd_get_le32(raw);
			free_slots = spihd_credit_delta(published,
					ctx->tx_segment_count, ctx->rx_credit_window);
			if (free_slots) {
				ctx->rx_credit_limit = ctx->tx_segment_count + free_slots;
				return 0;
			}
		}
		if (!esp_spi_can_send(&ctx->esp)) {
			*cancelled = true;
			return -ESHUTDOWN;
		}
		/* The same worker owns both directions. Drain at most one RX
		 * descriptor between credit reads so a stalled TX cannot block
		 * the peer's traffic. Keep the original TX recovery deadline. */
		ready = esp_spi_line(&ctx->esp, ctx->esp.data_ready);
		if (ready < 0)
			return ready;
		if (ready) {
			rx_ret = spihd_receive_one(ctx);
			if (rx_ret && (rx_ret != -EAGAIN || ctx->rx_inflight))
				return rx_ret;
		}
		cond_resched();
	} while (time_before(jiffies, deadline));

	esp_err("SPI-HD TX credit timeout: read_ret=%d RX_BUF_LEN=0x%08x tx_segments=%u free=%u\n",
		ret, published, ctx->tx_segment_count, free_slots);
	return -ETIMEDOUT;
}

/* In as many buffers as the chip needs for it */
static int spihd_send_bytes(struct esp_spi_half_duplex *ctx, const u8 *data, size_t bytes,
			    u8 lines, bool *cancelled)
{
	size_t offset, chunk;
	int ret;

	for (offset = 0; offset < bytes; offset += chunk) {
		chunk = min_t(size_t, ctx->tx_segment_max, bytes - offset);
		ret = spihd_wait_tx_credit(ctx, cancelled);
		if (!ret && !esp_spi_can_send(&ctx->esp)) {
			*cancelled = true;
			ret = -ESHUTDOWN;
		}
		if (ret) {
			if (offset)
				ctx->tx_inflight = true;
			return ret;
		}
		/* A failed message may have clocked a part of the buffer. */
		ctx->tx_inflight = true;
		ret = esp_hd_send(&ctx->bus, lines, data + offset, chunk, true);
		if (ret)
			return ret;
		ctx->tx_inflight = false;
		ctx->tx_segment_count++;
	}
	return 0;
}

/* The chip wants the frames aligned. The padding is not in their header. */
static size_t spihd_batch_add(struct esp_spi_half_duplex *ctx, size_t at, const struct sk_buff *skb)
{
	const size_t span = SPIHD_WIRE_SPAN(skb->len);

	memcpy(ctx->tx_batch + at, skb->data, skb->len);
	memset(ctx->tx_batch + at + skb->len, 0, span - skb->len);
	return at + span;
}

/* A second frame goes along if the chip has buffers for both. */
static int spihd_send_frame(struct esp_spi_half_duplex *ctx, struct sk_buff *first,
			    struct esp_spi_tx *tx, bool *cancelled)
{
	const struct esp_payload_header *header = (const void *)first->data;
	const u8 lines = header->packet_type == PACKET_TYPE_DATA ? ctx->data_lines : 1;
	size_t bytes = SPIHD_WIRE_SPAN(first->len);
	struct sk_buff *second = NULL;
	const u8 *data = first->data;
	int ret;

	if (ctx->tx_segment_max >= SPI_HD_TX_BATCH_MAX)
		second = esp_spi_tx_more(&ctx->esp, tx, SPI_HD_TX_BATCH_MAX - bytes);
	if (second || bytes != first->len) {
		data = ctx->tx_batch;
		bytes = spihd_batch_add(ctx, 0, first);
	}
	if (second)
		bytes = spihd_batch_add(ctx, bytes, second);
	ret = spihd_send_bytes(ctx, data, bytes, lines, cancelled);
	dev_kfree_skb(second);
	return ret;
}

/* A reset or the end of the driver takes care of the session then. After an error
 * of the SPI controller, and with a part of a frame on the wire, nobody does. */
static bool spihd_cancel_is_expected(struct esp_spi_half_duplex *ctx, bool cancelled)
{
	const struct esp_spi *esp = &ctx->esp;
	const unsigned long *flags = &esp->adapter->state_flags;

	return cancelled &&
	       (READ_ONCE(esp->reset_attempt) ||
		READ_ONCE(esp->state) == ESP_SPI_STOPPED ||
		test_bit(ESP_FW_RESET_EXPECTED, flags) ||
		test_bit(ESP_TRANSPORT_REMOVING, flags) ||
		(test_bit(ESP_DRIVER_UNLOADING, flags) &&
		 !ctx->tx_inflight && !ctx->rx_inflight));
}

/* Returns whether there was anything, or an error if the session needs recovery. */
static int spihd_send(struct esp_spi_half_duplex *ctx)
{
	struct esp_spi *esp = &ctx->esp;
	struct esp_spi_tx tx;
	struct sk_buff *skb;
	unsigned int count;
	bool cancelled = false;
	int ret;

	for (count = 0; count < SPIHD_TX_WORK_QUOTA; count++) {
		skb = esp_spi_tx_first(esp, &tx);
		if (!skb)
			break;
		ret = spihd_send_frame(ctx, skb, &tx, &cancelled);
		dev_kfree_skb(skb);
		if (!ret) {
			esp_spi_tx_done(esp, &tx);
			continue;
		}
		if (spihd_cancel_is_expected(ctx, cancelled)) {
			esp_spi_tx_failed(esp, &tx, ret, false);
			return 0;
		}
		/* HCI and RCP cannot go on without a frame. */
		esp_spi_tx_failed(esp, &tx, ret, tx.stateful);
		return ret;
	}
	return count > 0;
}

static void spihd_transfer(struct esp_spi *esp)
{
	struct esp_spi_half_duplex *ctx = to_hd(esp);
	int received, sent = 0;

	received = spihd_receive(ctx);
	if (received >= 0)
		sent = spihd_send(ctx);
	if (received < 0 || sent < 0) {
		esp_adapter_err(esp->adapter, "SPI-HD %s failed: %d\n",
				received < 0 ? "receive" : "transmit",
				received < 0 ? received : sent);
		esp_schedule_transport_recovery(esp->adapter);
	} else if (received || sent) {
		esp_spi_wake(esp, received);
	}
}

/* ---- sessions ---- */

static int spihd_wait_slave_ready(struct esp_spi_half_duplex *ctx)
{
	unsigned int waited = 0;
	u32 value = 0;
	u32 last_value = 0;
	int last_ret = -ETIMEDOUT;
	int ret;

	while (waited < SPIHD_READY_TIMEOUT_MS) {
		if (test_bit(ESP_TRANSPORT_REMOVING, &ctx->esp.adapter->state_flags))
			return -ESHUTDOWN;
		ret = spihd_read_reg_stable(ctx, SPIHD_REG_SLAVE_READY, &value);
		last_ret = ret;
		if (!ret) {
			last_value = value;
			if ((value & 0xff) == SPIHD_STATE_SLAVE_READY) {
				if (!(value & SPIHD_CAP_PROTOCOL_V3)) {
					esp_err("SPI-HD firmware protocol version unsupported\n");
					return -EPROTONOSUPPORT;
				}
				ctx->tx_len_mirror = !!(value & SPIHD_CAP_TX_LEN_MIRROR);
				ctx->append_dma = !!(value & SPIHD_CAP_DMA_APPEND);
				return 0;
			}
		}
		msleep(SPIHD_READY_POLL_MS);
		waited += SPIHD_READY_POLL_MS;
	}

	esp_err("SPI-HD slave did not become ready within %u ms: read_ret=%d last=0x%08x\n",
		SPIHD_READY_TIMEOUT_MS, last_ret, last_value);
	return -ETIMEDOUT;
}

static int spihd_read_session(struct esp_spi_half_duplex *ctx, u32 *lo, u32 *hi)
{
	u32 ready;
	int ret;

	ret = spihd_read_reg_stable(ctx, SPIHD_REG_SESSION_LO, lo);
	if (ret)
		return ret;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_SESSION_HI, hi);
	if (ret)
		return ret;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_SLAVE_READY, &ready);
	if (ret)
		return ret;
	if ((ready & (0xff | SPIHD_CAP_PROTOCOL_V3)) !=
	    (SPIHD_STATE_SLAVE_READY | SPIHD_CAP_PROTOCOL_V3) || !(*lo | *hi))
		return -EAGAIN;
	return 0;
}

static int spihd_read_peer_control(struct esp_spi_half_duplex *ctx,
				   u32 *lo, u32 *hi, u32 *ctrl)
{
	u32 check_lo, check_hi;
	int ret;

	ret = spihd_read_session(ctx, lo, hi);
	if (ret)
		return ret;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_SLAVE_CTRL, ctrl);
	if (ret)
		return ret;
	ret = spihd_read_session(ctx, &check_lo, &check_hi);
	if (ret)
		return ret;
	return (*lo == check_lo && *hi == check_hi) ? 0 : -EAGAIN;
}

/* A register write is not a reset acknowledgement. A fresh, unopened
 * firmware session is the only proof that DMA counters can be rebased. */
static int spihd_request_peer_restart(struct esp_spi_half_duplex *ctx)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(SPIHD_READY_TIMEOUT_MS);
	u32 lo, hi, new_lo, new_hi, ready, ctrl;
	int ret, write_ret = 0;

	ret = spihd_read_peer_control(ctx, &lo, &hi, &ctrl);
	if (ret)
		return ret;
	/* A bound peer may already have restarted independently. */
	if ((ctx->session_lo || ctx->session_hi) &&
	    (lo != ctx->session_lo || hi != ctx->session_hi))
		return ctrl ? -EBUSY : 0;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_SLAVE_READY, &ready);
	if (ret)
		return ret;
	if (!(ready & SPIHD_CAP_PEER_RESTART))
		return -EOPNOTSUPP;

	if (!(ctrl & SPIHD_CTRL_RESTART))
		write_ret = spihd_write_reg(ctx, SPIHD_REG_SLAVE_CTRL,
					    (ctrl & SPIHD_CTRL_DATAPATH_ON) |
					    SPIHD_CTRL_RESTART);
	do {
		if (test_bit(ESP_TRANSPORT_REMOVING, &ctx->esp.adapter->state_flags))
			return -ESHUTDOWN;
		msleep(SPIHD_READY_POLL_MS);
		ret = spihd_read_peer_control(ctx, &new_lo, &new_hi, &ctrl);
		if (!ret && !ctrl && (lo != new_lo || hi != new_hi))
			return 0;
	} while (time_before(jiffies, deadline));
	return write_ret ?: -ETIMEDOUT;
}

static int spihd_negotiate_limits(struct esp_spi_half_duplex *ctx)
{
	u32 tx_max, rx_max, segment, window, lo, hi, check_lo, check_hi;
	u32 control_hz, payload_hz, ctrl, receive_max;
	int ret;

	ret = spihd_read_session(ctx, &lo, &hi);
	if (ret)
		return ret;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_SLAVE_CTRL, &ctrl);
	if (ret)
		return ret;
	/* A fresh incarnation has not accepted a host. Never reset cumulative
	 * counters and reopen an already active slave without a real reset. */
	if (ctrl)
		return -EBUSY;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_RX_CREDIT_WINDOW, &window);
	if (ret)
		return ret;
	if (!window || window > SPIHD_MAX_RX_CREDIT_WINDOW)
		return -EPROTO;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_CONTROL_MAX_HZ, &control_hz);
	if (ret)
		return ret;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_PAYLOAD_MAX_HZ, &payload_hz);
	if (ret)
		return ret;
	if (!control_hz || !payload_hz || control_hz > payload_hz ||
	    payload_hz > SPI_HD_MAX_CLK_MHZ * NUMBER_1M)
		return -EPROTO;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_MAX_TX_BUF_LEN, &tx_max);
	if (ret)
		return ret;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_MAX_RX_BUF_LEN, &rx_max);
	if (ret)
		return ret;
	if (tx_max < ESP_SPI_FRAME_BYTES || tx_max > SPI_HD_TX_BATCH_MAX ||
	    rx_max < SPI_HD_TX_SEGMENT_MIN || rx_max > SPI_HD_TX_BATCH_MAX)
		return -EPROTO;

	receive_max = round_down(min(tx_max, ctx->bus.max_bytes), SPIHD_FRAME_ALIGNMENT);
	if (receive_max < ESP_SPI_FRAME_BYTES)
		return -EMSGSIZE;
	segment = round_down(min(rx_max, ctx->bus.max_bytes), SPIHD_FRAME_ALIGNMENT);
	ret = spihd_read_session(ctx, &check_lo, &check_hi);
	if (ret)
		return ret;
	if (lo != check_lo || hi != check_hi)
		return -EAGAIN;
	ctx->control_max_hz = min(control_hz, ctx->board_control_max_hz);
	ctx->payload_max_hz = payload_hz;
	spihd_update_clock(ctx);
	ctx->session_lo = lo;
	ctx->session_hi = hi;
	ctx->rx_credit_window = window;
	ctx->rx_limit = receive_max;
	ctx->tx_segment_max = segment;
	esp_info("SPI-HD negotiated: slave-tx=%u host-rx=%u host-segment=%u credits=%u append=%u mirror=%u\n",
		 tx_max, receive_max, segment, window, ctx->append_dma, ctx->tx_len_mirror);
	return 0;
}

static int spihd_open_slave_datapath(struct esp_spi_half_duplex *ctx)
{
	u32 lo, hi, ctrl, capacity;
	int ret, open_ret;

	/* Publish capacity before the open marker. Verify it before admitting
	 * the peer to the datapath, including a write with ambiguous status. */
	ret = spihd_write_reg(ctx, SPIHD_REG_HOST_RX_MAX, ctx->rx_limit);
	if (ret)
		return ret;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_HOST_RX_MAX, &capacity);
	if (ret)
		return ret;
	if (capacity != ctx->rx_limit)
		return -EIO;
	open_ret = spihd_write_reg(ctx, SPIHD_REG_SLAVE_CTRL, SPIHD_CTRL_DATAPATH_ON);
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_SLAVE_CTRL, &ctrl);
	if (ret)
		return ret;
	ret = spihd_read_session(ctx, &lo, &hi);
	if (ret)
		return ret;
	if (lo != ctx->session_lo || hi != ctx->session_hi)
		return -EAGAIN;
	if (!(ctrl & SPIHD_CTRL_DATAPATH_ON))
		return open_ret ?: -EIO;
	return 0;
}

/* A new session starts with one line, and with the clock for that. */
static void spihd_init_session_state(struct esp_spi_half_duplex *ctx)
{
	struct esp_spi *esp = &ctx->esp;

	ctx->rx_retries = 0;
	ctx->rx_byte_count = 0;
	ctx->tx_segment_count = 0;
	ctx->rx_credit_limit = 0;
	ctx->tx_inflight = false;
	ctx->rx_inflight = false;
	ctx->data_lines = 1;
	ctx->control_max_hz = min(SPI_HD_INITIAL_CLK_MHZ * (u32)NUMBER_1M,
				  ctx->board_control_max_hz);
	ctx->payload_max_hz = 0;
	esp->mhz = esp->requested_mhz ? esp->requested_mhz : esp->protocol->default_mhz;
	spihd_update_clock(ctx);
}

static int spihd_restart(struct esp_spi *esp, struct sk_buff **boot)
{
	struct esp_spi_half_duplex *ctx = to_hd(esp);
	int ret;

	spihd_init_session_state(ctx);
	if (!esp->reset)
		return spihd_request_peer_restart(ctx);
	/*
	 * Invalidate the previous incarnation's ready byte before asserting EN.
	 * The Slave-HD shared buffer can otherwise remain readable long enough
	 * after reset to accept a stale 0xEE and publish DATAPATH_ON before the
	 * rebooting firmware clears its registers.  A fresh firmware incarnation
	 * rewrites SLAVE_READY=0xEE at the end of SPI-HD init.
	 */
	ret = spihd_write_reg(ctx, SPIHD_REG_SLAVE_READY, 0);
	if (ret)
		esp_adapter_warn(esp->adapter, "cannot mark the old SPI-HD session: %d\n", ret);
	return esp_spi_pulse_reset(esp, SPIHD_RESET_SETTLE_MS);
}

static int spihd_connect(struct esp_spi_half_duplex *ctx)
{
	int ret = spihd_wait_slave_ready(ctx);

	return ret ? ret : spihd_negotiate_limits(ctx);
}

/* The firmware starts with single-line transfers, whatever it did before, so this
 * always begins with one line and with new counters. */
static int spihd_open(struct esp_spi *esp, bool first)
{
	struct esp_spi_half_duplex *ctx = to_hd(esp);
	int ret = 0;

	if (first && esp->reset)
		ret = spihd_restart(esp, NULL);
	else
		spihd_init_session_state(ctx);
	if (!ret)
		ret = spihd_connect(ctx);
	/* The firmware still has a session with a driver before this one. */
	if (ret == -EBUSY && first && !esp->reset) {
		ret = spihd_request_peer_restart(ctx);
		if (!ret)
			ret = spihd_connect(ctx);
	}
	return ret ? ret : spihd_open_slave_datapath(ctx);
}

/*
 * Resume only a provably clean live session: no ambiguous DMA transaction,
 * coherent cumulative counters, and an unchanged firmware generation.
 */
static int spihd_resume(struct esp_spi *esp)
{
	struct esp_spi_half_duplex *ctx = to_hd(esp);
	u32 ready = 0, rx_credits = 0, tx_bytes = 0, lo, hi, check_lo, check_hi;
	s32 credit_delta;
	u32 pending;
	int ret;

	ret = spihd_read_reg_stable(ctx, SPIHD_REG_SLAVE_READY, &ready);
	if (ret)
		return ret;
	if ((ready & 0xff) != SPIHD_STATE_SLAVE_READY)
		return 0;
	ret = spihd_read_session(ctx, &lo, &hi);
	if (ret)
		return ret;
	if (lo != ctx->session_lo || hi != ctx->session_hi)
		return 0;

	/* The SPI core can report an error after transmitting any prefix.
	 * Without an on-wire transaction/sequence ACK, neither WR_END nor INT0
	 * can safely complete an in-flight WRDMA/RDDMA. Treat both directions
	 * as uncertain and force a new firmware incarnation instead.
	 */
	if (ctx->tx_inflight || ctx->rx_inflight)
		return -EUCLEAN;

	ret = spihd_read_reg_stable(ctx, SPIHD_REG_RX_BUF_LEN, &rx_credits);
	if (ret)
		return ret;
	ret = spihd_read_reg_stable(ctx, SPIHD_REG_TX_BUF_LEN, &tx_bytes);
	if (ret)
		return ret;

	ret = spihd_read_session(ctx, &check_lo, &check_hi);
	if (ret)
		return ret;
	if (lo != check_lo || hi != check_hi)
		return -EAGAIN;

	tx_bytes &= SPIHD_TX_BUF_LEN_MASK;
	credit_delta = (s32)(rx_credits - ctx->tx_segment_count);
	pending = (tx_bytes - ctx->rx_byte_count) & SPIHD_TX_BUF_LEN_MASK;
	if (credit_delta < 0 || (u32)credit_delta > ctx->rx_credit_window ||
	    pending > ctx->rx_limit) {
		esp_warn("SPI-HD live resync rejected: rx_credits=%u sent=%u tx_bytes=0x%06x read=0x%06x\n",
			 rx_credits, ctx->tx_segment_count, tx_bytes,
			 ctx->rx_byte_count);
		/* SLAVE_READY is still asserted: these are NOT new-generation
		 * counters. Reopening this instance with host counts reset to
		 * zero will loop forever and may duplicate or corrupt traffic.
		 */
		return -EUCLEAN;
	}

	/* A zero sentinel is not safe after the cumulative count wraps. */
	ctx->rx_credit_limit = ctx->tx_segment_count;
	ctx->rx_retries = 0;
	esp_dbg("SPI-HD resync: lines=%u rx_credits=%u sent=%u e2h_pending=%u\n",
		ctx->data_lines, rx_credits, ctx->tx_segment_count, pending);
	return 1;
}

static int spihd_set_clock(struct esp_spi *esp)
{
	struct esp_spi_half_duplex *ctx = to_hd(esp);

	ctx->data_lines = esp_hd_lines(esp->spi, true, 4);
	spihd_update_clock(ctx);
	esp_adapter_info(esp->adapter, "SPI-HD: %u data line(s) at %u Hz, control at %u Hz\n",
			 ctx->data_lines, ctx->bus.many_lines_hz, ctx->bus.one_line_hz);
	return 0;
}

/* The next driver would find an open session otherwise. */
static int spihd_shutdown(struct esp_spi *esp)
{
	return spihd_request_peer_restart(to_hd(esp));
}

static int spihd_init(struct esp_spi *esp)
{
	static const char property[] = "espressif,spi-hd-control-max-frequency";
	struct esp_spi_half_duplex *ctx = to_hd(esp);
	struct device *dev = &esp->spi->dev;
	u32 hz = 20 * NUMBER_1M;
	int ret;

	if (device_property_present(dev, property)) {
		ret = device_property_read_u32(dev, property, &hz);
		if (ret || !hz) {
			dev_err(dev, "%s is wrong\n", property);
			return -EINVAL;
		}
	}
	ctx->board_control_max_hz = min(hz, esp->max_hz);
	ctx->rx_limit = ESP_SPI_FRAME_BYTES;
	ret = esp_hd_init(&ctx->bus, esp->spi, SPI_HD_TX_BATCH_MAX);
	if (ret)
		return ret;
	ctx->tx_batch = kmalloc(SPI_HD_TX_BATCH_MAX, GFP_KERNEL);
	if (!ctx->tx_batch) {
		esp_hd_exit(&ctx->bus);
		return -ENOMEM;
	}
	dev_info(dev, "SPI-HD: mode 0x%x, lines to/from the chip %u/%u, up to %u bytes, full duplex %u, 32-bit words %u\n",
		 (unsigned int)esp->spi->mode, esp_hd_lines(esp->spi, true, 4),
		 esp_hd_lines(esp->spi, false, 4), ctx->bus.max_bytes,
		 ctx->bus.full_duplex, ctx->bus.words);
	return 0;
}

static void spihd_exit(struct esp_spi *esp)
{
	struct esp_spi_half_duplex *ctx = to_hd(esp);

	esp_hd_exit(&ctx->bus);
	kfree(ctx->tx_batch);
}

const struct esp_spi_protocol esp_spi_half_duplex_protocol = {
	.if_ops = {
		ESP_SPI_IF_OPS,
		.name = "spi_hd",
		.chipset_mask = ESP_SPI_CHIPSETS,
	},
	.context_bytes = sizeof(struct esp_spi_half_duplex),
	.max_mhz = SPI_HD_MAX_CLK_MHZ,
	.default_mhz = SPI_HD_INITIAL_CLK_MHZ,
	.max_frame = ESP_SPI_FRAME_BYTES,
	.chip_batches = true,
	.tx_queue_len = 128,
	.boot_timeout_ms = 8000,
	.init = spihd_init,
	.exit = spihd_exit,
	.open = spihd_open,
	.resume = spihd_resume,
	.restart = spihd_restart,
	.set_clock = spihd_set_clock,
	.shutdown = spihd_shutdown,
	.transfer = spihd_transfer,
};
