/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What full duplex and half duplex SPI have in common: the queues, the GPIO lines,
 * the thread which runs the transfers, binding and recovery. A protocol is only what
 * the chip sees on the bus, and the session behind it.
 */
#ifndef ESP_SPI_COMMON_H
#define ESP_SPI_COMMON_H

#include <linux/gpio/consumer.h>
#include <linux/kthread.h>
#include <linux/mutex.h>
#include <linux/skbuff.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#include "esp.h"
#include "esp_if.h"

/* The largest frame with its header */
#define ESP_SPI_FRAME_BYTES	1600U

struct esp_spi;

enum esp_spi_state {
	ESP_SPI_STOPPED,	/* for good, only a new probe helps */
	ESP_SPI_STARTING,
	ESP_SPI_BOOT,		/* open, but only to hear that the firmware has started */
	ESP_SPI_RUNNING,
	ESP_SPI_QUIESCED,
	ESP_SPI_RECOVERING,
};

struct esp_spi_protocol {
	struct esp_if_ops if_ops;
	size_t context_bytes;	/* of the protocol's struct, which begins with a struct esp_spi */
	u8 max_mhz;
	u8 default_mhz;		/* if the firmware does not say what it can */
	u16 max_frame;
	/* transfer() copies frames with esp_tx_copy_frame(), so they need not be linear. */
	bool copies_frames;
	bool needs_handshake;
	bool chip_batches;	/* It collects frames itself, so the thread runs at once. */
	u8 tx_queue_len;	/* of data frames */
	u16 boot_timeout_ms;	/* after probe, before the chip is restarted */

	/* All of these may sleep, and nothing else uses the bus meanwhile. */
	int (*init)(struct esp_spi *esp);
	void (*exit)(struct esp_spi *esp);	/* only after init() has worked */
	/* Get ready to receive the boot event. The chip has no session with us. */
	int (*open)(struct esp_spi *esp, bool first);
	/* After an error. Is it still the same session of the chip, with nothing lost?
	 * 1: yes, 0: the chip has restarted, -EUCLEAN: it has to. */
	int (*resume)(struct esp_spi *esp);
	/* Restart the chip. It may have sent its boot event already: then 1 and "boot". */
	int (*restart)(struct esp_spi *esp, struct sk_buff **boot);
	/* The firmware runs, and esp->mhz is the clock for it. */
	int (*set_clock)(struct esp_spi *esp);
	/* Optional, before the driver goes away */
	int (*shutdown)(struct esp_spi *esp);
	/* One turn of the thread, if there is anything to do */
	void (*transfer)(struct esp_spi *esp);

	/* With a Handshake line only, in atomic context */
	void (*handshake)(struct esp_spi *esp);
	bool (*chip_ready)(struct esp_spi *esp);
};

struct esp_spi {
	const struct esp_spi_protocol *protocol;
	struct esp_adapter *adapter;
	struct spi_device *spi;
	u32 max_hz;		/* what board, controller and protocol allow */
	u32 requested_mhz;	/* by the user, or 0 */
	u32 mhz;

	struct gpio_desc *reset;
	struct gpio_desc *handshake;
	struct gpio_desc *data_ready;
	int handshake_irq;
	int data_ready_irq;
	bool reset_driven;

	struct sk_buff_head tx_q[MAX_PRIORITY_QUEUES];
	struct sk_buff_head rx_q[MAX_PRIORITY_QUEUES];
	atomic_t tx_pending;
	bool tx_from_task;

	spinlock_t lock;	/* of the next three, and of what goes into tx_q */
	enum esp_spi_state state;
	u32 reset_attempt;
	bool tx_paused;

	struct mutex recovery_lock;	/* one change of the state at a time */
	struct mutex transfer_lock;	/* one user of the bus at a time */
	unsigned long boot_deadline;

	struct kthread_worker *worker;
	struct kthread_work work;
	struct kthread_work reset_work;
	struct workqueue_struct *tx_workqueue;
	struct work_struct tx_work;

	/* The SPI device before probe */
	u32 original_hz;
	u32 original_mode;
	u8 original_bits;
	bool setup_attempted;
	bool initialized;	/* by the protocol */
};

/* The frames of one transfer, for the ones who wait for them */
struct esp_spi_tx {
	u16 cmd_seq;
	u8 cmd_code;
	bool command;
	bool stateful;		/* The receiver cannot do without any of them. */
	bool data;
	u32 raw_run;
	u32 raw_frames;
};

#define ESP_SPI_CHIPSETS (BIT_ULL(ESP_FIRMWARE_CHIP_ESP32S2) | \
	BIT_ULL(ESP_FIRMWARE_CHIP_ESP32S3) | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C2) | \
	BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C3) | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C5) | \
	BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C6) | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C61) | \
	BIT_ULL(ESP_FIRMWARE_CHIP_ESP32S31))

/* The part of struct esp_if_ops which is the same for each protocol */
#define ESP_SPI_IF_OPS \
	.wlan_cap = ESP_WLAN_SPI_SUPPORT, \
	.tx_aggregate_max = ESP_TX_AGGR_SIZE_MAX, \
	.tx_aggregate_align = 1, \
	.rx_during_live_recovery = true, \
	.adjust_clock = esp_spi_adjust_clock, \
	.shutdown = esp_spi_shutdown, \
	.read = esp_spi_read, \
	.write = esp_spi_write, \
	.alloc_skb = esp_spi_alloc_skb, \
	.quiesce_for_fw_reset = esp_spi_quiesce_for_fw_reset, \
	.reinit_after_fw_reset = esp_spi_reinit_after_fw_reset, \
	.reset_target = esp_spi_reset_target, \
	.recover_transport = esp_spi_recover_transport, \
	.resume_after_live_recovery = esp_spi_resume_after_live_recovery, \
	.flush_if_traffic = esp_spi_flush_if_traffic

int esp_spi_adjust_clock(struct esp_adapter *adapter, u8 mhz);
int esp_spi_shutdown(void *context);
struct sk_buff *esp_spi_read(struct esp_adapter *adapter);
int esp_spi_write(struct esp_adapter *adapter, struct sk_buff *skb);
struct sk_buff *esp_spi_alloc_skb(u32 len);
int esp_spi_quiesce_for_fw_reset(struct esp_adapter *adapter);
int esp_spi_reinit_after_fw_reset(struct esp_adapter *adapter);
int esp_spi_reset_target(struct esp_adapter *adapter, u32 attempt);
int esp_spi_recover_transport(struct esp_adapter *adapter);
void esp_spi_resume_after_live_recovery(struct esp_adapter *adapter);
void esp_spi_flush_if_traffic(struct esp_adapter *adapter, u8 if_type);

/* For esp_spi.c */
extern const struct esp_spi_protocol esp_spi_duplex_protocol;
extern const struct esp_spi_protocol esp_spi_half_duplex_protocol;
int esp_spi_common_probe(struct spi_device *spi, const struct esp_spi_protocol *protocol,
			 unsigned int requested_mhz);
void esp_spi_common_remove(struct spi_device *spi);

/* For the protocols */
struct esp_spi *esp_spi_from_adapter(struct esp_adapter *adapter);

/* May the thread use the bus, and may it send? */
bool esp_spi_active(struct esp_spi *esp);
bool esp_spi_can_send(struct esp_spi *esp);
bool esp_spi_tx_waiting(struct esp_spi *esp);

/* Run transfer(). "rx": there is, or may be, something to receive. */
void esp_spi_wake(struct esp_spi *esp, bool rx);

/* 1 if the line is active, or an error */
int esp_spi_line(struct esp_spi *esp, struct gpio_desc *line);

int esp_spi_pulse_reset(struct esp_spi *esp, unsigned int settle_ms);

/* The next frame to send, and then more data frames of up to "room" bytes for the same
 * transfer. The caller frees them. */
struct sk_buff *esp_spi_tx_first(struct esp_spi *esp, struct esp_spi_tx *tx);
struct sk_buff *esp_spi_tx_more(struct esp_spi *esp, struct esp_spi_tx *tx, u32 room);
void esp_spi_tx_done(struct esp_spi *esp, const struct esp_spi_tx *tx);
/* "restart": the chip has to start again. */
void esp_spi_tx_failed(struct esp_spi *esp, const struct esp_spi_tx *tx, int error,
		       bool restart);

/* Hand over a frame which has been checked and has the right length. */
void esp_spi_received(struct esp_spi *esp, struct sk_buff *skb);

#endif
