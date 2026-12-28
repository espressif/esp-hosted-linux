/* SPDX-License-Identifier: GPL-2.0-only */
/* The card protocol of the SPI driver against an imitated SDIO card. The card reads
 * the bus byte by byte, checks all that it gets, and is as slow as a card may be. */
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

#define BIT(n) (1U << (n))
#define ALIGN(v, a) (((v) + (a) - 1) / (a) * (a))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(t, a, b) min((t)(a), (t)(b))
#define GFP_KERNEL 0
#define kfree free
#define dev_err(dev, ...) ((void)(dev), (void)snprintf(NULL, 0, __VA_ARGS__))
static bool no_memory;
static void *kmalloc(size_t bytes, int flags)
{
    static unsigned int calls;

    (void)flags;
    return no_memory && calls++ & 1 ? NULL : malloc(bytes);
}

struct device { int unused; };
#include "spi_shim.h"
static size_t transfer_max = SIZE_MAX, message_max = SIZE_MAX;
static size_t spi_max_transfer_size(struct spi_device *spi) { (void)spi; return transfer_max; }
static size_t spi_max_message_size(struct spi_device *spi) { (void)spi; return message_max; }

static unsigned long jiffies;
#define msecs_to_jiffies(ms) (ms)
#define time_after(a, b) ((long)((b) - (a)) < 0)

/* From linux/mmc/{core,mmc,sdio}.h */
#define MMC_RSP_SPI_S1 (1 << 7)
#define MMC_RSP_SPI_S2 (1 << 8)
#define MMC_RSP_SPI_B4 (1 << 9)
#define MMC_RSP_SPI_R1 (MMC_RSP_SPI_S1)
#define MMC_RSP_SPI_R2 (MMC_RSP_SPI_S1 | MMC_RSP_SPI_S2)
#define MMC_RSP_SPI_R3 (MMC_RSP_SPI_S1 | MMC_RSP_SPI_B4)
#define MMC_RSP_SPI_R4 MMC_RSP_SPI_R3
#define MMC_RSP_SPI_R5 MMC_RSP_SPI_R2
#define mmc_spi_resp_type(cmd) ((cmd)->flags & (MMC_RSP_SPI_S1 | MMC_RSP_SPI_S2 | MMC_RSP_SPI_B4))
#define R1_SPI_IDLE (1 << 0)
#define R1_SPI_ILLEGAL_COMMAND (1 << 2)
#define R1_SPI_COM_CRC (1 << 3)
#define R1_SPI_ADDRESS (1 << 5)
#define R1_SPI_PARAMETER (1 << 6)
#define MMC_DATA_WRITE BIT(8)
#define MMC_DATA_READ BIT(9)

struct scatterlist { u8 *data; size_t bytes; };
struct mmc_data {
    unsigned int blksz, blocks, flags, sg_len, bytes_xfered;
    int error;
    struct scatterlist *sg;
};
struct mmc_command {
    u32 opcode, arg, resp[4];
    unsigned int flags;
    int error;
    struct mmc_data *data;
};
static size_t sg_pcopy_from_buffer(struct scatterlist *sg, unsigned int count,
                                   const void *from, size_t bytes, size_t skip)
{
    assert(count == 1 && skip + bytes <= sg->bytes);
    memcpy(sg->data + skip, from, bytes);
    return bytes;
}
static size_t sg_pcopy_to_buffer(struct scatterlist *sg, unsigned int count,
                                 void *to, size_t bytes, size_t skip)
{
    assert(count == 1 && skip + bytes <= sg->bytes);
    memcpy(to, sg->data + skip, bytes);
    return bytes;
}
static int spi_sync_locked(struct spi_device *spi, struct spi_message *msg);

/* host/spi/esp_spi_card.c with its headers */
#include "card.h"

/* ---- the card ---- */

enum fault {
    NONE, SILENT, DEAD_READ, DEAD_WRITE, BAD_TOKEN, BAD_READ_CRC, REFUSED_BLOCK, SLOW_BLOCK,
    BAD_COMMAND_CRC, ILLEGAL, BAD_ADDRESS, BUS_ERROR,
};
static struct {
    enum fault fault;
    u8 memory[65536];
    unsigned int answer_delay, data_delay, busy;
    /* of the selection */
    u8 frame[6], out[80000], block[600];
    size_t in, out_at, out_end, written;
    unsigned int frames, blocks_left, block_bytes, block_at;
    bool block_mode, finished;         /* finished: it takes no notice of more bytes */
    unsigned int transfers, idle_clocks;
} card;

/* Not the driver's own checksums: the polynomials bit by bit */
static u8 crc7(const u8 *data, size_t bytes)
{
    u8 crc = 0;
    size_t i;
    int bit;

    for (i = 0; i < bytes; i++)
        for (bit = 7; bit >= 0; bit--) {
            bool top = (crc >> 6 & 1) != (data[i] >> bit & 1);

            crc = (crc << 1 & 0x7f) ^ (top ? 0x09 : 0);
        }
    return crc;
}

static u16 crc16(const u8 *data, size_t bytes)
{
    u16 crc = 0;
    size_t i;
    int bit;

    for (i = 0; i < bytes; i++)
        for (bit = 7; bit >= 0; bit--) {
            bool top = (crc >> 15) != (data[i] >> bit & 1);

            crc = (u16)(crc << 1) ^ (top ? 0x1021 : 0);
        }
    return crc;
}

static void out(u8 byte)
{
    assert(card.out_end < sizeof(card.out));
    card.out[card.out_end++] = byte;
}

static void out_idle(unsigned int bytes)
{
    while (bytes--)
        out(0xff);
}

static unsigned int up_to(unsigned int max)
{
    return max ? (unsigned int)rand() % (max + 1) : 0;
}

static void command(void)
{
    const u8 *f = card.frame;
    const u32 arg = (u32)f[1] << 24 | f[2] << 16 | f[3] << 8 | f[4];
    const unsigned int opcode = f[0] & 0x3f;
    unsigned int i, blocks, bytes;
    u8 r1 = 0;

    assert((f[0] & 0xc0) == 0x40 && f[5] == (crc7(f, 5) << 1 | 1));
    card.frames++;
    /* The host does not wait for the answer before it sends the blocks. */
    if (card.fault == SILENT) {
        card.finished = true;
        return;
    }
    if (card.fault == BAD_COMMAND_CRC)
        r1 = R1_SPI_COM_CRC;
    else if (card.fault == ILLEGAL)
        r1 = R1_SPI_ILLEGAL_COMMAND;
    else if (card.fault == BAD_ADDRESS)
        r1 = R1_SPI_PARAMETER;
    out_idle(up_to(card.answer_delay));
    out(r1);
    switch (opcode) {
    case 0:                            /* no more than R1 */
        assert(!arg);
        break;
    case 5:                            /* R4 */
        out(0x90); out(0xff); out(0x80); out(0x00);
        break;
    case 52:                           /* R5 */
        out(card.memory[arg >> 9 & 0xffff]);
        if (arg & BIT(31))
            card.memory[arg >> 9 & 0xffff] = arg;
        break;
    case 53:
        out(0);
        if (r1) {
            card.finished = true;
            break;
        }
        card.block_mode = arg & BIT(27);
        blocks = card.block_mode ? arg & 0x1ff : 1;
        bytes = card.block_mode ? 512 : (arg & 0x1ff ? arg & 0x1ff : 512);
        if (arg & BIT(31)) {
            card.blocks_left = blocks;
            card.block_bytes = bytes;
            card.block_at = 0;
            break;
        }
        for (i = 0; i < blocks; i++) {
            const u8 *data = card.memory + i * bytes;
            u16 crc = crc16(data, bytes);
            unsigned int n;

            if (card.fault == DEAD_READ && i == blocks - 1)
                return;
            out_idle(up_to(card.data_delay));
            if (card.fault == BAD_TOKEN && i == blocks - 1) {
                out(0x08);
                return;
            }
            out(0xfe);
            for (n = 0; n < bytes; n++)
                out(data[n]);
            if (card.fault == BAD_READ_CRC && i == blocks - 1)
                crc ^= BIT(rand() % 16);
            out(crc >> 8);
            out(crc);
        }
        break;
    default:
        assert(!"unknown command");
    }
}

/* A block which is written comes after its token. */
static void write_byte(u8 byte)
{
    if (!card.block_at) {
        if (byte == 0xff)
            return;
        assert(byte == (card.block_mode ? 0xfc : 0xfe));
        /* The card is still busy, so it does not see this block. */
        if (card.out_at < card.out_end) {
            assert(card.fault == SLOW_BLOCK);
            card.blocks_left = 0;
            card.finished = true;
            return;
        }
        card.block_at = 1;
        return;
    }
    card.block[card.block_at++ - 1] = byte;
    if (card.block_at - 1 < card.block_bytes + 2)
        return;
    assert(!crc16(card.block, card.block_bytes + 2));
    card.block_at = 0;
    card.blocks_left--;
    if (card.fault == DEAD_WRITE && !card.blocks_left)
        return;
    if (card.fault == REFUSED_BLOCK && !card.blocks_left) {
        out(0xeb);
        return;
    }
    memcpy(card.memory + card.written, card.block, card.block_bytes);
    card.written += card.block_bytes;
    out(0xe5);
    for (unsigned int n = card.fault == SLOW_BLOCK ? 40 : up_to(card.busy); n; n--)
        out(0x00);
}

static struct esp_spi_card host;
static struct spi_device spi;

static u8 clock_byte(u8 in)
{
    u8 result = card.out_at < card.out_end ? card.out[card.out_at++] : 0xff;

    if (card.finished)
        return result;
    if (card.in < 6) {
        /* A frame starts with a 0 bit. */
        if (card.in || in != 0xff)
            card.frame[card.in++] = in;
        if (card.in == 6)
            command();
    } else if (card.blocks_left) {
        write_byte(in);
    } else {
        assert(in == 0xff);
    }
    return result;
}

static int spi_sync_locked(struct spi_device *device, struct spi_message *msg)
{
    const struct spi_transfer *xfer = msg->transfers;
    const u8 *tx = xfer->tx_buf;
    u8 *rx = xfer->rx_buf;
    unsigned int i;

    jiffies++;
    /* What controllers with DMA want */
    assert(msg->count == 1 && xfer->len && !(xfer->len & 3));
    assert(!((uintptr_t)tx & 3) && !((uintptr_t)rx & 3) && xfer->speed_hz == 20000000);
    assert(tx >= host.tx && tx + xfer->len <= host.tx + CARD_BUFFER_BYTES);
    assert(rx - host.rx == tx - host.tx);
    if (device->mode & SPI_NO_CS) {
        /* The card only counts clocks, and CMD is high. */
        assert(!xfer->cs_change && !card.in);
        for (i = 0; i < xfer->len; i++)
            assert(tx[i] == 0xff);
        card.idle_clocks += xfer->len * 8;
        return 0;
    }
    if (card.fault == BUS_ERROR && card.transfers++ == 1)
        return -EIO;
    for (i = 0; i < xfer->len; i++)
        rx[i] = clock_byte(tx[i]);
    if (!xfer->cs_change) {
        /* It is not selected any more. */
        assert(card.fault || !card.blocks_left);
        card.in = card.out_at = card.out_end = card.written = 0;
        card.blocks_left = card.block_at = 0;
        card.finished = false;
    }
    return 0;
}

/* ---- the cases ---- */

static void start(enum fault fault)
{
    size_t i;

    card.fault = fault;
    card.in = card.out_at = card.out_end = card.written = 0;
    card.transfers = 0;
    card.blocks_left = card.block_at = 0;
    card.finished = false;
    for (i = 0; i < sizeof(card.memory); i++)
        card.memory[i] = rand();
    /* Old bytes must not get on the bus. */
    memset(host.tx, 0x40, CARD_BUFFER_BYTES);
}

/* The slowest card that needs no second transfer, or one that is slower */
static void speed(unsigned int answer, unsigned int data, unsigned int busy)
{
    card.answer_delay = answer;
    card.data_delay = data;
    card.busy = busy;
}

static struct mmc_command direct(bool write, u32 address, u8 value)
{
    return (struct mmc_command){ .opcode = 52, .flags = MMC_RSP_SPI_R5,
        .arg = (write ? BIT(31) : 0) | address << 9 | value };
}

static u8 bytes[65536];

static int extended(bool write, bool block_mode, unsigned int blocks, unsigned int size,
                    struct mmc_data *data, struct mmc_command *cmd)
{
    static struct scatterlist sg;

    sg = (struct scatterlist){ .data = bytes, .bytes = (size_t)blocks * size };
    *data = (struct mmc_data){ .blksz = size, .blocks = blocks, .sg = &sg, .sg_len = 1,
        .flags = write ? MMC_DATA_WRITE : MMC_DATA_READ };
    *cmd = (struct mmc_command){ .opcode = 53, .flags = MMC_RSP_SPI_R5, .data = data,
        .arg = (write ? BIT(31) : 0) | (block_mode ? BIT(27) | blocks : size & 0x1ff) };
    esp_spi_card_command(&host, cmd);
    return cmd->error ? cmd->error : data->error;
}

static void test_commands(void)
{
    struct mmc_command cmd;
    unsigned int answer;

    for (answer = 0; answer <= 8; answer++) {
        start(NONE);
        speed(answer, 0, 0);
        cmd = (struct mmc_command){ .opcode = 0, .flags = MMC_RSP_SPI_R1 };
        esp_spi_card_command(&host, &cmd);
        assert(!cmd.error && !cmd.resp[0]);
        cmd = (struct mmc_command){ .opcode = 5, .arg = 0x300000, .flags = MMC_RSP_SPI_R4 };
        esp_spi_card_command(&host, &cmd);
        assert(!cmd.error && cmd.resp[1] == 0x90ff8000);
        cmd = direct(true, 0x1234, 0x5a);
        esp_spi_card_command(&host, &cmd);
        assert(!cmd.error && card.memory[0x1234] == 0x5a);
        cmd = direct(false, 0x1234, 0);
        esp_spi_card_command(&host, &cmd);
        assert(!cmd.error && cmd.resp[0] >> 8 == 0x5a && !(cmd.resp[0] & 0xff));
    }
}

static void test_data(unsigned int answer, unsigned int data_delay, unsigned int busy)
{
    struct mmc_command cmd;
    struct mmc_data data;
    unsigned int round, i;

    for (round = 0; round < 300; round++) {
        const bool block_mode = rand() & 1, write = rand() & 1;
        const unsigned int blocks = block_mode ? 1 + rand() % 32 : 1;
        const unsigned int size = block_mode ? 512 : 1 + rand() % 512;

        start(NONE);
        speed(answer, data_delay, busy);
        for (i = 0; i < blocks * size; i++)
            bytes[i] = rand();
        assert(!extended(write, block_mode, blocks, size, &data, &cmd));
        assert(data.bytes_xfered == blocks * size);
        assert(!memcmp(bytes, card.memory, blocks * size));
        /* And the card still understands the next command. */
        cmd = direct(false, 0, 0);
        esp_spi_card_command(&host, &cmd);
        assert(!cmd.error && cmd.resp[0] >> 8 == bytes[0]);
    }
}

static void test_faults(void)
{
    static const struct { enum fault fault; int error; bool read, write; } cases[] = {
        { SILENT, -ETIMEDOUT, true, true },
        { DEAD_READ, -ETIMEDOUT, true, false },
        { DEAD_WRITE, -ETIMEDOUT, false, true },
        { BAD_TOKEN, -EIO, true, false },
        { BAD_READ_CRC, -EILSEQ, true, false },
        { REFUSED_BLOCK, -EILSEQ, false, true },
        { BAD_COMMAND_CRC, -EILSEQ, true, true },
        { ILLEGAL, -EINVAL, true, true },
        { BAD_ADDRESS, -ERANGE, true, true },
        { BUS_ERROR, -EIO, true, true },
    };
    struct mmc_command cmd;
    struct mmc_data data;
    unsigned int i, blocks;
    int ret;

    speed(8, 30, 4);
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        for (blocks = 1; blocks <= 32; blocks++) {
            if (cases[i].read) {
                start(cases[i].fault);
                ret = extended(false, true, blocks, 512, &data, &cmd);
                assert(ret == cases[i].error && data.bytes_xfered <= blocks * 512);
            }
            if (cases[i].write) {
                start(cases[i].fault);
                ret = extended(true, true, blocks, 512, &data, &cmd);
                assert(ret == cases[i].error || cases[i].fault == BUS_ERROR);
                assert(ret && data.bytes_xfered <= blocks * 512);
            }
        }
    /* It is busy for longer than the gap between two blocks. */
    for (blocks = 2; blocks <= 32; blocks++) {
        start(SLOW_BLOCK);
        assert(extended(true, true, blocks, 512, &data, &cmd) == -EILSEQ);
        assert(data.bytes_xfered == 512);
    }
    /* With one block it does not matter. */
    start(SLOW_BLOCK);
    assert(!extended(true, true, 1, 512, &data, &cmd));
    /* A card without power */
    start(SILENT);
    cmd = direct(false, 0, 0);
    esp_spi_card_command(&host, &cmd);
    assert(cmd.error == -ETIMEDOUT);
}

/* As many blocks as the controller can do, and the whole buffer is enough for them. */
static void test_limits(void)
{
    static const struct { size_t max; unsigned int blocks; } cases[] = {
        { SIZE_MAX, 32 }, { 65535, 32 }, { 17000, 32 }, { 4096, 7 }, { 4092, 7 },
        { 555, 1 }, { 554, 0 }, { 31, 0 }, { 0, 0 },
    };
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        transfer_max = cases[i].max;
        assert(esp_spi_card_max_blocks(&spi) == cases[i].blocks);
        transfer_max = SIZE_MAX;
        message_max = cases[i].max;
        assert(esp_spi_card_max_blocks(&spi) == cases[i].blocks);
        message_max = SIZE_MAX;
    }
}

int main(void)
{
    spi.max_speed_hz = 20000000;
    no_memory = true;
    assert(esp_spi_card_init(&host, &spi) == -ENOMEM && !host.tx && !host.rx);
    no_memory = false;
    assert(!esp_spi_card_init(&host, &spi) && host.hz == 20000000);
    test_limits();
    assert(!esp_spi_card_power_on(&host) && card.idle_clocks >= 74 && !spi.mode);
    /* The known example of every SD specification */
    assert(card_crc7((const u8[]){ 0x40, 0, 0, 0, 0 }, 5) == 0x95);
    memset(bytes, 0xff, 512);
    assert(card_crc16(host.crc_table, bytes, 512) == 0x7fa1);

    test_commands();
    test_data(0, 0, 0);
    test_data(1, 1, 3);
    test_data(8, 10, 5);
    /* Too slow for one transfer: the rest is fetched afterwards. */
    test_data(8, 400, 5);
    test_faults();
    esp_spi_card_exit(&host);
    puts("SPI_CARD_PASS");
    return 0;
}
