// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 * What full duplex and half duplex SPI have in common, see esp_spi_common.h. The
 * protocols are in esp_spi_duplex.c and esp_spi_half_duplex.c.
 */
#include "utils.h"
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include "esp_api.h"
#include "esp_cfg80211.h"
#include "esp_cmd.h"
#include "esp_kernel_port.h"
#include "esp_spi_common.h"
#include "esp_spi_controller.h"
#include "esp_stats.h"
#include "esp_transport_buf.h"
#include "esp_transport_tx.h"
#include "esp_utils.h"
#include "../../common/hosted_spi_clock_policy.h"

#define ESP_SPI_BOOT_TIMEOUT_MS		8000
#define ESP_SPI_REMOVE_SETTLE_MS	200

/*
 * For full duplex. At nice -5 the worker gets about three times the CPU share
 * of an ordinary task, yet does not take a frame at a time: on a busy CPU the
 * firmware packs what arrives meanwhile, and the tasks that read the data
 * still get to run.
 */
static int spi_worker_nice = -5;
module_param(spi_worker_nice, int, 0644);
MODULE_PARM_DESC(spi_worker_nice,
		 "Nice value of the worker thread for full duplex, -20..19 (applies from the next probe)");

struct esp_spi *esp_spi_from_adapter(struct esp_adapter *adapter)
{
	const struct esp_if_ops *ops = adapter ? READ_ONCE(adapter->if_ops) : NULL;
	struct esp_spi *esp = esp_transport_context(adapter, ESP_IF_TYPE_SPI, ops);

	return esp && esp->adapter == adapter && &esp->protocol->if_ops == ops ? esp : NULL;
}

/* ---- state ---- */

/* While the core waits for the same session to go on, the chip keeps its data. */
static bool esp_spi_live_recovery(const struct esp_adapter *adapter)
{
	return atomic_read(&adapter->state) < ESP_CONTEXT_READY &&
		test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
}

bool esp_spi_active(struct esp_spi *esp)
{
	const enum esp_spi_state state = READ_ONCE(esp->state);

	return (state == ESP_SPI_BOOT || state == ESP_SPI_RUNNING) &&
		!READ_ONCE(esp->reset_attempt) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &esp->adapter->state_flags) &&
		!esp_spi_live_recovery(esp->adapter);
}

bool esp_spi_can_send(struct esp_spi *esp)
{
	const struct esp_adapter *adapter = esp->adapter;

	return READ_ONCE(esp->state) == ESP_SPI_RUNNING &&
		!READ_ONCE(esp->reset_attempt) &&
		atomic_read(&adapter->state) >= ESP_CONTEXT_READY &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
		(!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
		 test_bit(ESP_ALLOW_DEINIT, &adapter->state_flags));
}

static int esp_spi_set_state(struct esp_spi *esp, enum esp_spi_state state)
{
	const bool open = state == ESP_SPI_BOOT || state == ESP_SPI_RUNNING;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&esp->lock, flags);
	if (state != ESP_SPI_STOPPED &&
	    (esp->state == ESP_SPI_STOPPED ||
	     (open && (esp->reset_attempt ||
		       test_bit(ESP_TRANSPORT_REMOVING, &esp->adapter->state_flags)))))
		ret = -ESHUTDOWN;
	else
		WRITE_ONCE(esp->state, state);
	spin_unlock_irqrestore(&esp->lock, flags);
	return ret;
}

static void esp_spi_cancel_work(struct esp_spi *esp)
{
	cancel_work_sync(&esp->tx_work);
	kthread_cancel_work_sync(&esp->work);
}

static void esp_spi_quiesce(struct esp_spi *esp, enum esp_spi_state state)
{
	esp_spi_set_state(esp, state);
	esp_spi_cancel_work(esp);
}

/* ---- the thread ---- */

/* Nothing to send but data frames, the last of them queued by a task */
static bool esp_spi_task_tx_only(struct esp_spi *esp)
{
	return READ_ONCE(esp->tx_from_task) &&
		skb_queue_empty(&esp->tx_q[PRIO_Q_HIGH]) &&
		skb_queue_empty(&esp->tx_q[PRIO_Q_MID]);
}

/*
 * The worker has high priority, so a program that sends in a loop would be
 * switched out after every frame, and each frame would take a transaction of
 * its own. Transactions that only send what a task queued therefore run at
 * normal priority: on a busy CPU the task runs on and fills the next one, on an
 * idle CPU it starts at once. Everything else (receive, commands, HCI, and
 * frames the network stack sends from softirq, mostly TCP in bursts) goes to
 * the worker.
 */
void esp_spi_wake(struct esp_spi *esp, bool rx)
{
	if (!esp_spi_active(esp))
		return;
	if (!rx && esp_spi_task_tx_only(esp))
		queue_work(esp->tx_workqueue, &esp->tx_work);
	else
		kthread_queue_work(esp->worker, &esp->work);
}

static void esp_spi_wake_tx(struct esp_spi *esp, bool from_stack)
{
	WRITE_ONCE(esp->tx_from_task, from_stack && !in_serving_softirq());
	/* The chip may not be ready for a transfer. The Handshake interrupt which says
	 * that it is finds this frame then: this pairs with its atomic_inc_return(). */
	smp_mb();
	if (!esp->protocol->chip_ready || esp->protocol->chip_ready(esp))
		esp_spi_wake(esp, false);
}

static void esp_spi_transfer(struct esp_spi *esp)
{
	mutex_lock(&esp->transfer_lock);
	if (esp_spi_active(esp))
		esp->protocol->transfer(esp);
	mutex_unlock(&esp->transfer_lock);
}

static void esp_spi_work(struct kthread_work *work)
{
	esp_spi_transfer(container_of(work, struct esp_spi, work));
}

static void esp_spi_tx_work(struct work_struct *work)
{
	esp_spi_transfer(container_of(work, struct esp_spi, tx_work));
}

static struct kthread_worker *esp_spi_create_worker(int id, bool urgent)
{
	struct kthread_worker *worker = kthread_create_worker(0, "esp_spi%d", id);

	if (IS_ERR(worker))
		return NULL;
	set_user_nice(worker->task, urgent ? MIN_NICE :
		      clamp(READ_ONCE(spi_worker_nice), MIN_NICE, MAX_NICE));
	/* Newer kernels create the worker asleep. */
	wake_up_process(worker->task);
	return worker;
}

/* ---- lines ---- */

int esp_spi_line(struct esp_spi *esp, struct gpio_desc *line)
{
	int value = gpiod_get_value_cansleep(line);

	if (value < 0)
		esp_adapter_err(esp->adapter, "cannot read the %s line: %d\n",
				line == esp->handshake ? "Handshake" : "Data Ready", value);
	return value;
}

static irqreturn_t esp_spi_data_ready_irq(int irq, void *data)
{
	esp_spi_wake(data, true);
	return IRQ_HANDLED;
}

static irqreturn_t esp_spi_handshake_irq(int irq, void *data)
{
	struct esp_spi *esp = data;

	esp->protocol->handshake(esp);
	return IRQ_HANDLED;
}

static int esp_spi_get_line(struct esp_spi *esp, const char *name, bool needed,
			    struct gpio_desc **line)
{
	struct device *dev = &esp->spi->dev;
	struct gpio_desc *gpio = needed ? devm_gpiod_get(dev, name, GPIOD_IN) :
					  devm_gpiod_get_optional(dev, name, GPIOD_IN);

	if (IS_ERR(gpio)) {
		if (PTR_ERR(gpio) != -EPROBE_DEFER)
			dev_err(dev, "no %s GPIO: %ld\n", name, PTR_ERR(gpio));
		return PTR_ERR(gpio);
	}
	*line = gpio;
	return 0;
}

static int esp_spi_get_irq(struct esp_spi *esp, struct gpio_desc *line, const char *name,
			   irq_handler_t handler, int *irq)
{
	struct device *dev = &esp->spi->dev;
	int number = gpiod_to_irq(line);
	int ret = number < 0 ? number :
		devm_request_irq(dev, number, handler, gpiod_is_active_low(line) ?
				 IRQF_TRIGGER_FALLING : IRQF_TRIGGER_RISING, name, esp);

	if (ret)
		dev_err(dev, "no interrupt for %s: %d\n", name, ret);
	else
		*irq = number;
	return ret;
}

static int esp_spi_get_lines(struct esp_spi *esp)
{
	int ret;

	ret = esp_spi_get_line(esp, "reset", false, &esp->reset);
	if (ret)
		return ret;
	ret = esp_spi_get_line(esp, "data-ready", true, &esp->data_ready);
	if (ret)
		return ret;
	if (esp->protocol->needs_handshake) {
		ret = esp_spi_get_line(esp, "handshake", true, &esp->handshake);
		if (ret)
			return ret;
		ret = esp_spi_get_irq(esp, esp->handshake, "ESP_SPI_HANDSHAKE",
				      esp_spi_handshake_irq, &esp->handshake_irq);
		if (ret)
			return ret;
	}
	return esp_spi_get_irq(esp, esp->data_ready, "ESP_SPI_DATA_READY",
			       esp_spi_data_ready_irq, &esp->data_ready_irq);
}

int esp_spi_pulse_reset(struct esp_spi *esp, unsigned int settle_ms)
{
	int ret;

	if (!esp->reset)
		return -ENODEV;
	ret = gpiod_direction_output(esp->reset, 0);
	if (ret)
		return ret;
	esp->reset_driven = true;
	gpiod_set_value_cansleep(esp->reset, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(esp->reset, 0);
	ret = gpiod_direction_input(esp->reset);
	if (ret)
		return ret;
	esp->reset_driven = false;
	msleep(settle_ms);
	return 0;
}

/* ---- frames to the chip ---- */

/* The lock is held. */
static void esp_spi_resume_tx_locked(struct esp_spi *esp)
{
	if (!esp->tx_paused || !esp_spi_can_send(esp) ||
	    atomic_read(&esp->tx_pending) >= esp->protocol->tx_queue_len / 5)
		return;
	WRITE_ONCE(esp->tx_paused, false);
	esp_tx_resume_all(esp->adapter);
	esp_raw_tp_queue_resume(esp->adapter);
}

static void esp_spi_resume_tx(struct esp_spi *esp)
{
	unsigned long flags;

	if (!READ_ONCE(esp->tx_paused) ||
	    atomic_read(&esp->tx_pending) >= esp->protocol->tx_queue_len / 5)
		return;
	spin_lock_irqsave(&esp->lock, flags);
	esp_spi_resume_tx_locked(esp);
	spin_unlock_irqrestore(&esp->lock, flags);
}

static void esp_spi_purge(struct esp_spi *esp)
{
	unsigned long flags;

	esp_purge_priority_queues(esp->adapter, esp->tx_q, esp->rx_q, &esp->tx_pending, NULL);
	spin_lock_irqsave(&esp->lock, flags);
	WRITE_ONCE(esp->tx_paused, false);
	spin_unlock_irqrestore(&esp->lock, flags);
	esp_tx_resume_all(esp->adapter);
	esp_raw_tp_queue_resume(esp->adapter);
}

struct sk_buff *esp_spi_alloc_skb(u32 len)
{
	return esp_transport_alloc_skb(len, ESP_SPI_FRAME_BYTES, esp_transport_dma_alignment());
}

int esp_spi_write(struct esp_adapter *adapter, struct sk_buff *skb)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);
	const struct esp_payload_header *header;
	unsigned long flags;
	bool data, raw;
	u8 queue;
	int ret = -ENODEV;

	if (!esp)
		goto drop;
	ret = esp->protocol->copies_frames ?
		esp_tx_prepare_paged(skb, esp->protocol->max_frame) :
		esp_tx_prepare(skb, esp->protocol->max_frame);
	if (ret)
		goto drop;
	header = (const void *)skb->data;
	queue = esp_tx_priority(header->if_type);
	raw = header->if_type == ESP_TEST_IF;
	data = queue == PRIO_Q_LOW && header->packet_type != PACKET_TYPE_COMMAND_REQUEST;

	spin_lock_irqsave(&esp->lock, flags);
	if (esp->state != ESP_SPI_RUNNING || esp->reset_attempt ||
	    atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
	    !esp_tx_session_allowed(adapter)) {
		ret = -ESHUTDOWN;
	} else if (data && atomic_read(&esp->tx_pending) >= esp->protocol->tx_queue_len) {
		ret = -EBUSY;
	} else {
		atomic_inc(&esp->tx_pending);
		skb_queue_tail(&esp->tx_q[queue], skb);
	}
	/* Only data has a limit. Commands, HCI and RCP cannot be repeated by the ones who
	 * send them, and these never have many on the way. */
	if (data && ret != -ESHUTDOWN &&
	    atomic_read(&esp->tx_pending) >= esp->protocol->tx_queue_len) {
		WRITE_ONCE(esp->tx_paused, true);
		esp_tx_pause_all(adapter);
		esp_raw_tp_queue_pause(adapter);
		/* The worker may have been faster than this. */
		esp_spi_resume_tx_locked(esp);
	}
	spin_unlock_irqrestore(&esp->lock, flags);
	if (ret)
		goto drop;
	esp_spi_wake_tx(esp, data && !raw);
	return 0;

drop:
	dev_kfree_skb_any(skb);
	return ret;
}

bool esp_spi_tx_waiting(struct esp_spi *esp)
{
	return !skb_queue_empty(&esp->tx_q[PRIO_Q_HIGH]) ||
		!skb_queue_empty(&esp->tx_q[PRIO_Q_MID]) ||
		!skb_queue_empty(&esp->tx_q[PRIO_Q_LOW]);
}

static bool esp_spi_is_raw(const struct sk_buff *skb)
{
	return ((const struct esp_payload_header *)skb->data)->if_type == ESP_TEST_IF;
}

/* Can the frame have others next to it in a transfer? */
static bool esp_spi_is_data(const struct sk_buff *skb)
{
	const struct esp_payload_header *header = (const void *)skb->data;

	return (header->if_type == ESP_STA_IF || header->if_type == ESP_AP_IF ||
		header->if_type == ESP_TEST_IF) &&
		header->packet_type != PACKET_TYPE_COMMAND_REQUEST &&
		esp_wire_le16_to_cpu(header->offset) + esp_wire_le16_to_cpu(header->len) ==
			skb->len;
}

static void esp_spi_tx_add(struct esp_spi *esp, struct esp_spi_tx *tx,
			   const struct sk_buff *skb)
{
	if (esp_spi_is_raw(skb)) {
		tx->raw_run = esp_raw_tp_skb_run_id(skb);
		tx->raw_frames++;
	}
	atomic_dec(&esp->tx_pending);
	esp_spi_resume_tx(esp);
}

struct sk_buff *esp_spi_tx_first(struct esp_spi *esp, struct esp_spi_tx *tx)
{
	struct sk_buff *skb = esp_spi_can_send(esp) ? esp_priority_dequeue(esp->tx_q) : NULL;

	memset(tx, 0, sizeof(*tx));
	if (!skb)
		return NULL;
	tx->command = esp_tx_get_cmd_info(skb, &tx->cmd_code, &tx->cmd_seq);
	tx->stateful = esp_tx_is_stateful_packet(skb);
	tx->data = esp_spi_is_data(skb);
	esp_spi_tx_add(esp, tx, skb);
	return skb;
}

struct sk_buff *esp_spi_tx_more(struct esp_spi *esp, struct esp_spi_tx *tx, u32 room)
{
	struct sk_buff_head *queue = &esp->tx_q[PRIO_Q_LOW];
	struct sk_buff *skb;
	unsigned long flags;

	if (!tx->data)
		return NULL;
	spin_lock_irqsave(&queue->lock, flags);
	skb = skb_peek(queue);
	/* A transfer belongs to one raw throughput test at most. */
	if (skb && (skb->len > room || !esp_spi_is_data(skb) ||
		    (tx->raw_frames && esp_spi_is_raw(skb) &&
		     esp_raw_tp_skb_run_id(skb) != tx->raw_run)))
		skb = NULL;
	if (skb)
		__skb_unlink(skb, queue);
	spin_unlock_irqrestore(&queue->lock, flags);
	if (skb)
		esp_spi_tx_add(esp, tx, skb);
	return skb;
}

void esp_spi_tx_done(struct esp_spi *esp, const struct esp_spi_tx *tx)
{
	if (tx->raw_frames)
		esp_raw_tp_tx_complete(esp->adapter, tx->raw_run, tx->raw_frames);
}

void esp_spi_tx_failed(struct esp_spi *esp, const struct esp_spi_tx *tx, int error,
		       bool restart)
{
	/* The one who waits for a command has to see that everything starts again. */
	if (restart)
		esp_schedule_fw_reset_recovery(esp->adapter);
	if (tx->raw_frames)
		esp_raw_tp_tx_failed_run(esp->adapter, tx->raw_run, tx->raw_frames);
	if (tx->command)
		esp_cmd_transport_failed(esp->adapter, tx->cmd_code, tx->cmd_seq, error);
	if (restart)
		esp_request_firmware_restart(esp->adapter);
}

/* ---- frames from the chip ---- */

void esp_spi_received(struct esp_spi *esp, struct sk_buff *skb)
{
	const struct esp_payload_header *header = (const void *)skb->data;

	skb_queue_tail(&esp->rx_q[esp_tx_priority(header->if_type)], skb);
	esp_process_new_packet_intr(esp->adapter);
}

struct sk_buff *esp_spi_read(struct esp_adapter *adapter)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);

	return esp ? esp_priority_dequeue(esp->rx_q) : NULL;
}

void esp_spi_flush_if_traffic(struct esp_adapter *adapter, u8 if_type)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);
	struct sk_buff_head discard;
	u8 q;

	if (!esp)
		return;
	skb_queue_head_init(&discard);
	for (q = 0; q < MAX_PRIORITY_QUEUES; q++)
		esp_queue_extract_if(&esp->tx_q[q], &discard, if_type, &esp->tx_pending, NULL);
	/* A frame which the worker already has cannot be taken back. */
	esp_spi_cancel_work(esp);
	for (q = 0; q < MAX_PRIORITY_QUEUES; q++)
		esp_queue_extract_if(&esp->rx_q[q], &discard, if_type, NULL, NULL);
	skb_queue_purge(&discard);
	esp_spi_resume_tx(esp);
	esp_spi_wake(esp, true);
}

/* ---- sessions ---- */

static int esp_spi_open(struct esp_spi *esp, bool first)
{
	int ret;

	mutex_lock(&esp->transfer_lock);
	ret = esp->protocol->open(esp, first);
	mutex_unlock(&esp->transfer_lock);
	if (ret)
		return ret;
	esp->boot_deadline = jiffies + msecs_to_jiffies(ESP_SPI_BOOT_TIMEOUT_MS);
	ret = esp_spi_set_state(esp, ESP_SPI_BOOT);
	/* The chip may have something already, so without a new interrupt. */
	esp_spi_wake(esp, true);
	return ret;
}

/* The firmware has said what it can. */
int esp_spi_adjust_clock(struct esp_adapter *adapter, u8 mhz)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);
	int ret;

	if (!esp)
		return -ENODEV;
	mutex_lock(&esp->recovery_lock);
	esp_spi_quiesce(esp, ESP_SPI_QUIESCED);
	esp->mhz = min_t(u32, esp->protocol->max_mhz,
			 eh_spi_runtime_clock(esp->requested_mhz, mhz,
					      esp->protocol->default_mhz));
	mutex_lock(&esp->transfer_lock);
	ret = esp->protocol->set_clock(esp);
	mutex_unlock(&esp->transfer_lock);
	if (!ret)
		ret = esp_spi_set_state(esp, ESP_SPI_RUNNING);
	esp_spi_wake(esp, true);
	mutex_unlock(&esp->recovery_lock);
	return ret;
}

int esp_spi_quiesce_for_fw_reset(struct esp_adapter *adapter)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);

	if (!esp)
		return -ENODEV;
	/* If two devices have the same chip, this one is not used again. */
	if (test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags)) {
		esp_spi_quiesce(esp, ESP_SPI_STOPPED);
		kthread_cancel_work_sync(&esp->reset_work);
	} else {
		esp_spi_quiesce(esp, ESP_SPI_QUIESCED);
	}
	esp_spi_purge(esp);
	if (adapter->if_rx_workqueue)
		cancel_work_sync(&adapter->if_rx_work);
	return 0;
}

/* adjust_clock() has opened the transport, unless there was a reset since then. */
int esp_spi_reinit_after_fw_reset(struct esp_adapter *adapter)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);
	unsigned long flags;
	int ret = -ESHUTDOWN;

	if (!esp)
		return -ENODEV;
	spin_lock_irqsave(&esp->lock, flags);
	if (esp->state == ESP_SPI_RUNNING && !esp->reset_attempt &&
	    !test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags)) {
		atomic_set(&adapter->state, ESP_CONTEXT_READY);
		ret = 0;
	}
	spin_unlock_irqrestore(&esp->lock, flags);
	esp_spi_wake(esp, true);
	return ret;
}

/* The session goes on, unless something else has happened meanwhile. */
static int esp_spi_continue(struct esp_spi *esp, u32 generation)
{
	struct esp_adapter *adapter = esp->adapter;
	unsigned long flags;
	int ret = -EAGAIN;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	spin_lock(&esp->lock);
	if (atomic_read(&adapter->fw_recovery_gen) == generation &&
	    esp->state == ESP_SPI_RECOVERING && !esp->reset_attempt &&
	    !test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
	    !test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
	    !test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags)) {
		WRITE_ONCE(esp->state, ESP_SPI_RUNNING);
		atomic_set(&adapter->state, ESP_CONTEXT_READY);
		ret = 1;
	}
	spin_unlock(&esp->lock);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return ret;
}

static int esp_spi_recover(struct esp_spi *esp)
{
	struct esp_adapter *adapter = esp->adapter;
	const u32 generation = atomic_read(&adapter->fw_recovery_gen);
	const bool booting = READ_ONCE(esp->state) == ESP_SPI_BOOT;
	const bool live = test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
	int ret;

	if (READ_ONCE(esp->state) == ESP_SPI_STOPPED ||
	    !esp_transport_recovery_bound(adapter, esp, ESP_IF_TYPE_SPI, &esp->protocol->if_ops))
		return -ESHUTDOWN;
	if (READ_ONCE(esp->reset_attempt))
		return -EAGAIN;

	if (booting || live) {
		if (!booting)
			esp_spi_quiesce(esp, ESP_SPI_RECOVERING);
		mutex_lock(&esp->transfer_lock);
		ret = esp->protocol->resume(esp);
		mutex_unlock(&esp->transfer_lock);
		if (ret == 1 && !booting)
			return esp_spi_continue(esp, generation);
		if (ret == 1 && time_before(jiffies, esp->boot_deadline)) {
			esp_spi_wake(esp, true);
			return 0;
		}
		if (ret == 1 || ret == -EUCLEAN) {
			esp_restart_firmware(adapter);
			return ret == 1 ? -ETIMEDOUT : -EAGAIN;
		}
		if (ret)
			return ret;
		/* The chip has started again by itself. */
		if (live)
			esp_schedule_fw_reset_recovery(adapter);
	}

	esp_spi_quiesce(esp, ESP_SPI_RECOVERING);
	esp_spi_purge(esp);
	ret = esp_spi_open(esp, false);
	if (ret == -EBUSY || ret == -ETIMEDOUT || ret == -EIO)
		esp_restart_firmware(adapter);
	return ret;
}

int esp_spi_recover_transport(struct esp_adapter *adapter)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);
	int ret;

	if (!esp)
		return -ENODEV;
	mutex_lock(&esp->recovery_lock);
	ret = esp_spi_recover(esp);
	mutex_unlock(&esp->recovery_lock);
	return ret;
}

void esp_spi_resume_after_live_recovery(struct esp_adapter *adapter)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);

	if (!esp)
		return;
	esp_spi_resume_tx(esp);
	esp_spi_wake(esp, true);
}

/* The worker does it, because the one who asks for it can be the worker. */
int esp_spi_reset_target(struct esp_adapter *adapter, u32 attempt_id)
{
	struct esp_spi *esp = esp_spi_from_adapter(adapter);
	unsigned long flags;
	int ret = 0;

	if (!esp)
		return -ENODEV;
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	spin_lock(&esp->lock);
	if (esp->state == ESP_SPI_STOPPED) {
		ret = -ESHUTDOWN;
	} else if (!esp_reset_attempt_current_locked(adapter, attempt_id) || esp->reset_attempt) {
		ret = -EAGAIN;
	} else if (!kthread_queue_work(esp->worker, &esp->reset_work)) {
		ret = -EBUSY;
	} else {
		WRITE_ONCE(esp->reset_attempt, attempt_id);
		WRITE_ONCE(esp->state, ESP_SPI_QUIESCED);
	}
	spin_unlock(&esp->lock);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return ret;
}

static void esp_spi_reset_work(struct kthread_work *work)
{
	struct esp_spi *esp = container_of(work, struct esp_spi, reset_work);
	struct esp_adapter *adapter = esp->adapter;
	struct sk_buff *boot = NULL;
	unsigned long flags;
	int ret = -EAGAIN;
	bool wanted;
	u32 attempt_id;

	mutex_lock(&esp->recovery_lock);
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	attempt_id = esp->reset_attempt;
	wanted = esp_reset_attempt_current_locked(adapter, attempt_id);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);

	if (wanted) {
		mutex_lock(&esp->transfer_lock);
		esp_spi_purge(esp);
		ret = esp->protocol->restart(esp, &boot);
		mutex_unlock(&esp->transfer_lock);
		if (ret < 0)
			esp_adapter_err(adapter, "cannot restart the chip: %d\n", ret);
	}

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	spin_lock(&esp->lock);
	WRITE_ONCE(esp->reset_attempt, 0);
	wanted = boot && esp->state != ESP_SPI_STOPPED &&
		esp_reset_attempt_current_locked(adapter, attempt_id);
	if (wanted) {
		esp->boot_deadline = jiffies + msecs_to_jiffies(ESP_SPI_BOOT_TIMEOUT_MS);
		WRITE_ONCE(esp->state, ESP_SPI_BOOT);
	}
	spin_unlock(&esp->lock);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	if (wanted)
		esp_spi_received(esp, boot);
	else
		dev_kfree_skb_any(boot);

	/* Without a boot event the core opens the transport again after some time. */
	esp_complete_reset_attempt(adapter, attempt_id, ret);
	mutex_unlock(&esp->recovery_lock);
}

int esp_spi_shutdown(void *context)
{
	struct esp_spi *esp = context;
	int ret;

	/* With a reset line, the next probe restarts the chip. */
	if (!esp->protocol->shutdown || esp->reset)
		return 0;
	mutex_lock(&esp->recovery_lock);
	esp_spi_quiesce(esp, ESP_SPI_QUIESCED);
	mutex_lock(&esp->transfer_lock);
	ret = esp->protocol->shutdown(esp);
	mutex_unlock(&esp->transfer_lock);
	mutex_unlock(&esp->recovery_lock);
	return ret;
}

/* ---- binding ---- */

static int esp_spi_setup(struct esp_spi *esp)
{
	struct spi_device *spi = esp->spi;
	int ret;

	esp->max_hz = eh_spi_clock_cap(spi->max_speed_hz, esp->protocol->max_mhz * NUMBER_1M,
				       esp_spi_controller(spi)->max_speed_hz);
	if (esp->max_hz < NUMBER_1M) {
		dev_err(&spi->dev, "spi-max-frequency is missing, or below 1 MHz\n");
		return -EINVAL;
	}
	/* SPI_CS_HIGH in spi->mode does not tell this: the SPI core sets it for a chip
	 * select which is a GPIO, and gpiolib inverts that. */
	if (device_property_read_bool(&spi->dev, "spi-cs-high")) {
		dev_err(&spi->dev, "the chip select of ESP chips is active low, so without spi-cs-high\n");
		return -EINVAL;
	}
	spi->max_speed_hz = esp->max_hz;
	spi->bits_per_word = 8;
	esp->setup_attempted = true;
	ret = spi_setup(spi);
	if (ret)
		dev_err(&spi->dev, "the SPI controller does not take the settings: %d\n", ret);
	return ret;
}

static void esp_spi_put_back(struct esp_spi *esp)
{
	esp->spi->max_speed_hz = esp->original_hz;
	esp->spi->mode = esp->original_mode;
	esp->spi->bits_per_word = esp->original_bits;
}

static void esp_spi_restore(struct esp_spi *esp)
{
	int ret;

	esp_spi_put_back(esp);
	if (!esp->setup_attempted)
		return;
	ret = spi_setup(esp->spi);
	if (ret)
		dev_warn(&esp->spi->dev, "cannot restore the SPI settings: %d\n", ret);
	/* spi_setup() may have changed them. */
	esp_spi_put_back(esp);
}

static int esp_spi_start(struct esp_spi *esp)
{
	struct esp_adapter *adapter = esp->adapter;
	int ret;

	adapter->dev = &esp->spi->dev;
	ret = esp_register_device_identity(adapter);
	if (ret) {
		dev_err(&esp->spi->dev, "no sysfs files: %d\n", ret);
		return ret;
	}
	atomic_set(&adapter->state, ESP_CONTEXT_RX_READY);
	ret = esp_spi_open(esp, true);
	if (ret)
		return ret;
	esp_arm_fw_recovery_work(adapter, esp->protocol->boot_timeout_ms, false);
	esp_binding_probe_complete(adapter);
	return 0;
}

static void esp_spi_free(struct esp_spi *esp)
{
	/* First: its work queues on the worker. */
	if (esp->tx_workqueue)
		destroy_workqueue(esp->tx_workqueue);
	if (esp->worker)
		kthread_destroy_worker(esp->worker);
	if (esp->initialized)
		esp->protocol->exit(esp);
	esp_free_binding_adapter(esp->adapter);
	kfree(esp);
}

/* After an error of probe, or for remove */
static void esp_spi_release(struct esp_spi *esp, bool restart_chip)
{
	struct esp_adapter *adapter = esp->adapter;
	struct spi_device *spi = esp->spi;

	esp_spi_set_state(esp, ESP_SPI_STOPPED);
	esp_mark_transport_removing(adapter);
	esp_stop_adapter_control_work(adapter);
	kthread_cancel_work_sync(&esp->reset_work);
	if (esp->handshake_irq > 0)
		devm_free_irq(&spi->dev, esp->handshake_irq, esp);
	if (esp->data_ready_irq > 0)
		devm_free_irq(&spi->dev, esp->data_ready_irq, esp);
	esp_spi_cancel_work(esp);
	esp_drain_adapter_work(adapter);
	esp_spi_purge(esp);
	esp_remove_card(adapter, false);

	/* If two devices have the same chip, it belongs to the other one. */
	if (restart_chip && esp->reset &&
	    !test_bit(ESP_DUPLICATE_IDENTITY, &adapter->state_flags))
		esp_spi_pulse_reset(esp, ESP_SPI_REMOVE_SETTLE_MS);
	if (esp->reset_driven && gpiod_direction_input(esp->reset))
		dev_warn(&spi->dev, "cannot release the reset line\n");
	esp_spi_restore(esp);
	spi_set_drvdata(spi, NULL);
	esp_spi_free(esp);
}

int esp_spi_common_probe(struct spi_device *spi, const struct esp_spi_protocol *protocol,
			 unsigned int requested_mhz)
{
	struct esp_spi *esp;
	int ret;
	u8 q;

	esp = kzalloc(protocol->context_bytes, GFP_KERNEL);
	if (!esp)
		return -ENOMEM;
	esp->protocol = protocol;
	esp->spi = spi;
	esp->requested_mhz = min_t(unsigned int, requested_mhz, protocol->max_mhz);
	esp->original_hz = spi->max_speed_hz;
	esp->original_mode = spi->mode;
	esp->original_bits = spi->bits_per_word;
	esp->state = ESP_SPI_STARTING;
	spin_lock_init(&esp->lock);
	mutex_init(&esp->recovery_lock);
	mutex_init(&esp->transfer_lock);
	atomic_set(&esp->tx_pending, 0);
	for (q = 0; q < MAX_PRIORITY_QUEUES; q++) {
		skb_queue_head_init(&esp->tx_q[q]);
		skb_queue_head_init(&esp->rx_q[q]);
	}
	kthread_init_work(&esp->work, esp_spi_work);
	kthread_init_work(&esp->reset_work, esp_spi_reset_work);
	INIT_WORK(&esp->tx_work, esp_spi_tx_work);

	esp->adapter = esp_alloc_binding_adapter(ESP_IF_TYPE_SPI, NULL, NULL);
	if (!esp->adapter) {
		kfree(esp);
		return -ENOMEM;
	}
	esp->worker = esp_spi_create_worker(esp->adapter->instance_id,
					    esp->protocol->chip_batches);
	esp->tx_workqueue = alloc_workqueue("ESP_SPI_TX_%d", WQ_MEM_RECLAIM, 0,
					    esp->adapter->instance_id);
	if (!esp->worker || !esp->tx_workqueue) {
		esp_spi_free(esp);
		return -ENOMEM;
	}
	if (protocol->copies_frames)
		WRITE_ONCE(esp->adapter->tx_caps,
			   ESP_IF_TX_CAP_INPLACE_UNALIGNED | ESP_IF_TX_CAP_COPY_CSUM);
	esp_publish_transport(esp->adapter, ESP_IF_TYPE_SPI, &protocol->if_ops, esp);
	spi_set_drvdata(spi, esp);

	ret = esp_spi_setup(esp);
	if (ret)
		goto release;
	ret = protocol->init(esp);
	if (ret)
		goto release;
	esp->initialized = true;
	ret = esp_spi_get_lines(esp);
	if (ret)
		goto release;
	ret = esp_spi_start(esp);
	if (ret)
		goto release;
	return 0;

release:
	esp_spi_release(esp, false);
	return ret;
}

void esp_spi_common_remove(struct spi_device *spi)
{
	struct esp_spi *esp = spi_get_drvdata(spi);

	if (!esp)
		return;
	esp_prepare_adapter_for_remove(esp->adapter);
	esp_spi_release(esp, true);
}
