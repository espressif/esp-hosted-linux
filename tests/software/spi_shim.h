/* SPDX-License-Identifier: GPL-2.0-only */
/* What the SPI code of the host uses of the kernel, for the harnesses which run it
 * against an imitated chip. They have the types, and spi_sync() is the bus. */
#include <arpa/inet.h>

#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))
#ifndef LINUX_VERSION_CODE
#define LINUX_VERSION_CODE KERNEL_VERSION(6, 12, 0)
#endif
#define cpu_to_be32s(p) (*(p) = htonl(*(p)))

#define SPI_LSB_FIRST 0x08
#define SPI_3WIRE 0x10
#define SPI_LOOP 0x20
#define SPI_NO_CS 0x40
#define SPI_TX_DUAL 0x100
#define SPI_TX_QUAD 0x200
#define SPI_RX_DUAL 0x400
#define SPI_RX_QUAD 0x800
#define SPI_BPW_MASK(bits) (1U << ((bits) - 1))
#define SPI_DELAY_UNIT_NSECS 1
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
#define spi_controller spi_master
#define controller master
#define SPI_CONTROLLER_HALF_DUPLEX SPI_MASTER_HALF_DUPLEX
#define SPI_CONTROLLER_NO_RX SPI_MASTER_NO_RX
#define SPI_CONTROLLER_NO_TX SPI_MASTER_NO_TX
#endif
enum { SPI_CONTROLLER_HALF_DUPLEX = 1, SPI_CONTROLLER_NO_RX = 2, SPI_CONTROLLER_NO_TX = 4 };

struct spi_controller {
    u32 flags, bits_per_word_mask;
    void *transfer, *transfer_one, *transfer_one_message;
};
struct spi_device {
    struct device dev;
    struct spi_controller *controller;
    u32 max_speed_hz, mode;
    u8 bits_per_word;
};
struct spi_transfer {
    const void *tx_buf;
    void *rx_buf;
    unsigned int len, speed_hz;
    u8 bits_per_word, tx_nbits, rx_nbits;
    bool cs_change;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
    bool dummy_data;
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 5, 0)
    struct { u16 value; u8 unit; } cs_change_delay;
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0)
    u8 cs_change_delay_unit;
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0)
    u32 effective_speed_hz;
#endif
};
struct spi_message {
    struct spi_transfer *transfers;
    unsigned int count, actual_length, frame_length;
};

static inline void spi_message_init_with_transfers(struct spi_message *msg,
                                                   struct spi_transfer *xfer,
                                                   unsigned int count)
{
    *msg = (struct spi_message){ .transfers = xfer, .count = count };
}
static int spi_sync(struct spi_device *spi, struct spi_message *msg);
static size_t spi_max_transfer_size(struct spi_device *spi);
static size_t spi_max_message_size(struct spi_device *spi);
