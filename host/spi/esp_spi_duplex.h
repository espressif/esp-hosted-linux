// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */

#ifndef _ESP_SPI_DUPLEX_H_
#define _ESP_SPI_DUPLEX_H_

#include "esp.h"
#include <linux/mutex.h>
#include <linux/kthread.h>
#include <linux/atomic.h>
#include <linux/list.h>

#define SPI_BUF_SIZE            1600
/* Largest transaction once frame packing is negotiated. */
#define SPI_MAX_BUF_SIZE        8192

/* Frame packing (ESP_EXT_CAP_SPI_PACK), negotiated once per firmware boot. */
enum esp_spi_pack_state {
	ESP_SPI_PACK_OFF,	/* one frame per SPI_BUF_SIZE transaction */
	ESP_SPI_PACK_WANT,	/* firmware can pack: send it the config frame */
	ESP_SPI_PACK_ON,	/* both sides pack data frames into xfer_len */
};

struct gpio_desc;

enum spi_flags_e {
	ESP_SPI_GPIO_HS_IRQ_DONE,
	ESP_SPI_GPIO_DR_IRQ_DONE,
	ESP_SPI_BOOT_RESCUE,
};

struct esp_spi_context {
	struct list_head             binding_node;
	struct spi_device           *binding_spi;
	bool                         binding_claimed;
	struct esp_adapter          *adapter;
	/* Datapath and controller CS policy belong to this SPI binding. */
	u8                           data_path;
	bool                         cs_change;
	/* Restore the controller's pre-bind settings on physical unbind. */
	u32                          original_speed_hz;
	u32                          original_mode;
	u8                           original_bits_per_word;
	bool                         spi_setup_attempted;
	atomic_t                     tx_pending;
	atomic_t                     handshake_generation;
	u32                          consumed_handshake_generation;
	/*
	 * The handshake_generation whose HANDSHAKE edge found DATA_READY low:
	 * the firmware armed that slot with nothing to send.
	 */
	u32                          idle_slot_generation;
	struct mutex                 reset_lock;
	atomic_t                     reboot_cmd_seq;
	struct spi_device           *esp_spi_dev;
	struct sk_buff_head         tx_q[MAX_PRIORITY_QUEUES];
	struct sk_buff_head         rx_q[MAX_PRIORITY_QUEUES];
	struct kthread_worker       *spi_worker;
	struct kthread_work         spi_work;
	/*
	 * Runs the same transactions as spi_work, at normal priority; see
	 * esp_spi_wake(). xfer_lock makes them take turns.
	 */
	struct workqueue_struct     *tx_workqueue;
	struct work_struct          tx_work;
	struct mutex                xfer_lock;
	bool                        tx_from_task;
	struct kthread_work         reset_work;
	u32                         reset_attempt_id;
	struct workqueue_struct     *nw_cmd_reinit_workqueue;
	struct work_struct          nw_cmd_reinit_work;
	struct gpio_desc            *reset_gpio;
	struct gpio_desc            *handshake_gpio;
	struct gpio_desc            *data_ready_gpio;
	bool                        reset_gpio_driven;
	int                         handshake_irq;
	int                         data_ready_irq;
	u32                         spi_max_hz;
	u32                         logged_request_hz;
	u32                         logged_effective_hz;
	/* Rate last programmed with spi_setup(); see esp_spi_sync_clock(). */
	u32                         setup_hz;
	uint8_t                     requested_clk_mhz;
	uint8_t                     spi_clk_mhz;
	uint8_t                     reserved;
	unsigned long               spi_flags;
	/*
	 * Transfer buffers owned by the holder of xfer_lock, reused for every
	 * transfer: the outgoing frame is copied into tx_buf, an idle transfer
	 * sends tx_idle (all zero, never written), and a transfer with no
	 * advertised RX lands in rx_idle so no skb is allocated for it.
	 */
	u8                          *tx_buf;
	u8                          *tx_idle;
	u8                          *rx_idle;
	/*
	 * Frame packing. The buffers above hold SPI_MAX_BUF_SIZE bytes. Once
	 * pack_state is ON a transaction carries up to xfer_len bytes, received
	 * frames are copied out of rx_idle, and pack_len is the firmware's
	 * announced transaction size to switch to. rx_len is the most the next
	 * transaction carries to us (struct esp_spi_pack_end); xfer_lock
	 * protects it.
	 */
	atomic_t                    pack_state;
	u32                         xfer_len;
	u32                         pack_len;
	u32                         rx_len;
};

enum {
	CLOSE_DATAPATH,
	OPEN_DATAPATH,
};


#endif
