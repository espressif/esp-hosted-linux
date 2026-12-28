/* SPDX-License-Identifier: GPL-2.0-only */
/* The half duplex protocol of the SPI driver against an imitated chip. It reads
 * the lines clock by clock, so it only understands what a real one would. The
 * controller in between has the limits of one of several kinds. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

#define GFP_KERNEL 0
#define kmalloc(bytes, flags) malloc(bytes)
#define kfree free
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(t, a, b) min((t)(a), (t)(b))
#define dev_err(dev, ...) ((void)(dev), (void)snprintf(NULL, 0, __VA_ARGS__))
#define dev_info dev_err

struct device { int unused; };
#include "spi_shim.h"

static size_t transfer_max, message_max;
static size_t spi_max_transfer_size(struct spi_device *spi) { (void)spi; return transfer_max; }
static size_t spi_max_message_size(struct spi_device *spi) { (void)spi; return message_max; }

#include "esp_spi_controller.h"
#include "esp_spi_hd_wire.h"
/* The bus part of host/spi/esp_spi_half_duplex.c */
#include "bus.h"

/* ---- the chip ---- */

#define DMA_BYTES 8192
static struct {
    u8 shared[72], dma[DMA_BYTES];
    unsigned int position, ended, commands;
    /* of the frame on the bus */
    unsigned int bytes;
    u8 command, address, dma_lines;
} chip;

static u8 base(void) { return chip.command & 0x0f; }

/* The lines for the address and the data belong to the command. */
static void expected_lines(u8 *address, u8 *data)
{
    switch (chip.command & 0xf0) {
    case 0x00: *address = 1; *data = 1; break;
    case 0x10: *address = 1; *data = 2; break;
    case 0x20: *address = 1; *data = 4; break;
    case 0x50: *address = 2; *data = 2; break;
    case 0xa0: *address = 4; *data = 4; break;
    default: assert(!"unknown command");
    }
}

/* One byte in either direction, on "lines" */
static u8 clock_byte(bool reads, u8 value, u8 lines)
{
    unsigned int at = chip.bytes++;
    u8 address_lines, data_lines;

    if (!at) {
        assert(!reads && lines == 1);
        chip.command = value;
        chip.commands++;
        return 0xee;
    }
    expected_lines(&address_lines, &data_lines);
    if (at == 1) {
        assert(!reads && lines == address_lines);
        chip.address = value;
        return 0xee;
    }
    if (at == 2) {
        assert(!reads && lines == 1 && !value); /* eight clocks */
        return 0xee;
    }
    at -= 3;
    assert(lines == data_lines);
    switch (base()) {
    case 1: assert(!reads); chip.shared[chip.address + at] = value; return 0xee;
    case 2: assert(!value); return chip.shared[chip.address + at];
    case 3: assert(!reads); chip.dma[chip.position + at] = value; break;
    case 4: assert(!value); value = chip.dma[chip.position + at]; break;
    default: assert(!"data in a command which has none");
    }
    chip.dma_lines = lines;
    return value;
}

static void end_frame(void)
{
    assert(chip.bytes >= 3);
    if (base() == 3 || base() == 4) {
        chip.position += chip.bytes - 3;
    } else if (base() == 7 || base() == 8) {
        chip.position = 0;
        chip.ended = base();
    }
    chip.bytes = 0;
}

/* ---- the controller ---- */

static struct spi_controller controller_;
static struct spi_device spi;
static unsigned int messages, fail_message;
static bool short_message;

static void run_transfer(const struct spi_transfer *xfer)
{
    const u8 *tx = xfer->tx_buf;
    u8 *rx = xfer->rx_buf;
    const u8 lines = (tx ? xfer->tx_nbits : xfer->rx_nbits) ?: 1;
    const unsigned int word = (xfer->bits_per_word ?: 8) / 8;

    assert((tx || rx) && xfer->len && xfer->len <= transfer_max && !(xfer->len % word));
    assert(word == 1 || (word == 4 && controller_.bits_per_word_mask & SPI_BPW_MASK(32) &&
                         !((uintptr_t)(tx ? tx : rx) % 4)));
    if (tx && rx)
        assert(!(controller_.flags & SPI_CONTROLLER_HALF_DUPLEX) && lines == 1);
    assert(lines == 1 || spi.mode & (lines == 4 ? (tx ? SPI_TX_QUAD : SPI_RX_QUAD) :
                                                  (tx ? SPI_TX_DUAL : SPI_RX_DUAL)));
    for (unsigned int i = 0; i < xfer->len; i += word)
        for (unsigned int j = 0; j < word; j++) {
            /* a word from its highest bit on, and this is a little-endian host */
            unsigned int at = i + word - 1 - j;
            u8 value = clock_byte(!tx, tx ? tx[at] : 0, lines);

            if (rx)
                rx[at] = value;
        }
}

static int spi_sync(struct spi_device *device, struct spi_message *msg)
{
    assert(device == &spi);
    if (++messages == fail_message)
        return -ETIMEDOUT;
    for (unsigned int i = 0; i < msg->count; i++) {
        struct spi_transfer *xfer = &msg->transfers[i];

        msg->frame_length += xfer->len;
        run_transfer(xfer);
        if (xfer->cs_change || i + 1 == msg->count)
            end_frame();
    }
    assert(msg->frame_length <= message_max);
    msg->actual_length = msg->frame_length - short_message;
    return 0;
}

/* ---- */

static void pattern(u8 *data, unsigned int bytes, unsigned int seed)
{
    for (unsigned int i = 0; i < bytes; i++)
        data[i] = i * 7 + (i >> 8) + seed;
}

static void test_controller(u32 flags, u32 words, u32 mode)
{
    static const unsigned int sizes[] = { 4, 7, 252, 256, 260, 262, 1600, 3200 };
    static const u8 all_lines[] = { 1, 2, 4 };
    static u8 data[3200] __attribute__((aligned(64))), back[3200] __attribute__((aligned(64)));
    struct esp_hd_bus bus;

    controller_ = (struct spi_controller){ flags, words, NULL, &spi, NULL };
    spi = (struct spi_device){ .controller = &controller_, .max_speed_hz = 40000000,
                               .mode = mode };
    memset(&chip, 0, sizeof(chip));
    assert(!esp_hd_init(&bus, &spi, 3200) && bus.max_bytes == 3200);

    pattern(data, 8, 1);
    assert(!esp_hd_write(&bus, 0x18, data, 8));
    assert(!memcmp(chip.shared + 0x18, data, 8));
    assert(!esp_hd_read(&bus, 0x1a, back, 4) && !memcmp(back, data + 2, 4));
    assert(!esp_hd_command(&bus, SPIHD_CMD_INT1) && chip.command == SPIHD_CMD_INT1);

    for (unsigned int i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        for (unsigned int j = 0; j < sizeof(all_lines); j++) {
            const unsigned int bytes = sizes[i];
            const u8 max = all_lines[j];
            u8 to = esp_hd_lines(&spi, true, max);
            u8 from = esp_hd_lines(&spi, false, max);

            assert(to <= max && from <= max);
            if (bytes <= 256 || bytes % 4)
                to = from = 1;
            pattern(data, bytes, i + j);
            /* from an odd address too */
            memmove(back + 1, data, bytes - 1);
            messages = chip.ended = 0;
            assert(!esp_hd_send(&bus, max, data, bytes, true));
            assert(!memcmp(chip.dma, data, bytes) && chip.dma_lines == to);
            assert(chip.ended == SPIHD_CMD_WR_END && messages == (to > 1 ? 1 : 2));
            if (bytes == 1600) {
                assert(!esp_hd_send(&bus, max, back + 1, bytes - 4, false));
                assert(!memcmp(chip.dma, back + 1, bytes - 4) && chip.position == bytes - 4);
                assert(!esp_hd_command(&bus, SPIHD_CMD_WR_END));
            }

            pattern(chip.dma, bytes, i + j + 1);
            memset(back, 0, sizeof(back));
            assert(!esp_hd_receive(&bus, max, back, bytes, false));
            assert(!memcmp(chip.dma, back, bytes) && chip.dma_lines == from &&
                   chip.position == bytes);
            chip.position = 0;
            assert(!esp_hd_receive(&bus, max, back, bytes, true));
            assert(!memcmp(chip.dma, back, bytes) && chip.ended == SPIHD_CMD_INT0);
        }

    /* Whatever fails, the caller has to know it. */
    for (fail_message = 1; fail_message <= 2; fail_message++) {
        messages = 0;
        assert((esp_hd_send(&bus, 1, data, 64, true) == -ETIMEDOUT));
        chip.position = 0;
    }
    fail_message = 0;
    short_message = true;
    assert(esp_hd_send(&bus, 4, data, 1600, true) == -EIO);
    assert(esp_hd_read(&bus, 0, back, 4) == -EIO);
    short_message = false;
    chip.position = 0;
    assert(esp_hd_send(&bus, 4, data, 3201, true) == -EMSGSIZE);
    assert(esp_hd_receive(&bus, 4, back, 3204, true) == -EMSGSIZE);
    esp_hd_exit(&bus);
}

static int init_with(u32 flags, u32 words, u32 mode, size_t transfer, size_t message,
                     u32 *max_bytes)
{
    struct esp_hd_bus bus;
    int ret;

    controller_ = (struct spi_controller){ flags, words, NULL, NULL, &spi };
    spi = (struct spi_device){ .controller = &controller_, .mode = mode };
    transfer_max = transfer;
    message_max = message;
    ret = esp_hd_init(&bus, &spi, 3200);
    if (!ret) {
        *max_bytes = bus.max_bytes;
        esp_hd_exit(&bus);
    }
    transfer_max = message_max = SIZE_MAX;
    return ret;
}

static void test_limits(void)
{
    u32 bytes = 0;

    assert(!init_with(0, 0, 3, 4095, SIZE_MAX, &bytes) && bytes == 3200);
    assert(!init_with(0, 0, 0, SIZE_MAX, 2050, &bytes) && bytes == 2044);
    assert(!init_with(0, SPI_BPW_MASK(8), 0, 1606, 1606, &bytes) && bytes == 1600);
    assert(init_with(0, 0, 0, 8, 8, &bytes) == -EMSGSIZE);
    assert(init_with(0, SPI_BPW_MASK(16), 0, 4096, 4096, &bytes) == -EOPNOTSUPP);
    assert(init_with(SPI_CONTROLLER_NO_RX, 0, 0, 4096, 4096, &bytes) == -EOPNOTSUPP);
    assert(init_with(0, 0, SPI_3WIRE, 4096, 4096, &bytes) == -EINVAL);
    controller_.transfer_one_message = NULL;
    assert(esp_hd_init(&(struct esp_hd_bus){ 0 }, &spi, 64) ==
           -EOPNOTSUPP);
}

static void test_lines(void)
{
    static const struct { u32 mode; u8 max, to, from; } cases[] = {
        { 0, 4, 1, 1 },
        { SPI_TX_QUAD | SPI_RX_QUAD, 4, 4, 4 },
        { SPI_TX_QUAD | SPI_RX_QUAD, 1, 1, 1 },
        { SPI_TX_QUAD, 4, 4, 1 },
        { SPI_RX_QUAD, 4, 1, 1 }, /* the address needs them too */
        { SPI_TX_DUAL | SPI_RX_DUAL, 4, 2, 2 },
        { SPI_TX_DUAL, 4, 2, 1 },
        { SPI_TX_QUAD | SPI_RX_QUAD | SPI_TX_DUAL | SPI_RX_DUAL, 2, 2, 2 },
    };

    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        spi.mode = cases[i].mode | 3;
        assert(esp_hd_lines(&spi, true, cases[i].max) == cases[i].to);
        assert(esp_hd_lines(&spi, false, cases[i].max) == cases[i].from);
    }
}

int main(void)
{
    static const u32 flags[] = { 0, SPI_CONTROLLER_HALF_DUPLEX };
    static const u32 words[] = { 0, SPI_BPW_MASK(8), SPI_BPW_MASK(8) | SPI_BPW_MASK(32) };
    static const u32 modes[] = {
        0, 3, SPI_TX_QUAD | SPI_RX_QUAD, SPI_TX_QUAD, SPI_TX_DUAL | SPI_RX_DUAL,
        3 | SPI_TX_QUAD | SPI_RX_QUAD | SPI_TX_DUAL | SPI_RX_DUAL,
    };

    test_limits();
    test_lines();
    for (unsigned int i = 0; i < 2; i++)
        for (unsigned int j = 0; j < 3; j++)
            for (unsigned int k = 0; k < sizeof(modes) / sizeof(modes[0]); k++)
                test_controller(flags[i], words[j], modes[k]);
    puts("SPI_HALF_DUPLEX_PASS");
    return 0;
}
