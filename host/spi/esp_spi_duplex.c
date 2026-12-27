// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#include "utils.h"
#include <linux/spi/spi.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <linux/property.h>
#include "esp_spi_duplex.h"
#include "esp_if.h"
#include "esp_transport_tx.h"
#include "esp_frame_csum.h"
#include "esp_transport_backend.h"
#include "esp_api.h"
#include "esp_bt_api.h"
#include "esp_rcp_api.h"
#include "esp_kernel_port.h"
#include "esp_host_wire_bounds.h"
#include "esp_spi_common.h"
#include "../../common/hosted_spi_clock_policy.h"
#include "esp_stats.h"
#include "esp_utils.h"
#include "esp_cfg80211.h"
#include "esp_cmd.h"

#define SPI_INITIAL_CLK_MHZ     10
/* The first boot/ready event precedes firmware clock negotiation. */
#define SPI_BOOTSTRAP_CLK_MHZ      1
#define SPI_REBOOT_ACK_TIMEOUT_MS 2000
#define SPI_RESET_SETTLE_MS       500
#define SPI_REMOVE_RESET_SETTLE_MS 200
#define SPI_MAX_CLK_MHZ         60U
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
#define ESP_FD_CONTROLLER(spi) ((spi)->master)
#else
#define ESP_FD_CONTROLLER(spi) ((spi)->controller)
#endif
#define TX_MAX_PENDING_COUNT    100
#define TX_RESUME_THRESHOLD     (TX_MAX_PENDING_COUNT/5)

static struct sk_buff *read_packet(struct esp_adapter *adapter);
static int write_packet(struct esp_adapter *adapter, struct sk_buff *skb);
static void adjust_spi_clock(struct esp_spi_context *context,
			      u8 spi_clk_mhz);
static void open_data_path(struct esp_spi_context *context);
static bool spi_accepting_work(struct esp_spi_context *context);
static void esp_spi_pause_for_transport_recovery(struct esp_adapter *adapter);
static int process_rx_buf(struct esp_spi_context *context,
				struct sk_buff *skb, bool rx_pending);
static void esp_spi_purge_queues(struct esp_spi_context *context);

/* One physical SPI device per independently allocated Hosted session. */
static u8 spi_default_clk_mhz;
static DEFINE_MUTEX(spi_binding_lock);
static LIST_HEAD(spi_bindings);
static int esp_spi_adjust_clock(struct esp_adapter *adapter, u8 mhz);

static const struct esp_if_ops if_ops;

static struct esp_spi_context *esp_spi_adapter_context(struct esp_adapter *adapter)
{
	struct esp_spi_context *context =
		esp_transport_context(adapter, ESP_IF_TYPE_SPI, &if_ops);

	return context && READ_ONCE(context->adapter) == adapter ? context : NULL;
}


/* spi_cs_change is a compatibility default. Never apply a module-global
 * transfer-policy update to multiple independent SPI sessions. */
static bool spi_cs_change;

static int esp_spi_cs_change_param_set(const char *val,
				     const struct kernel_param *kp)
{
	struct esp_spi_context *ctx, *only = NULL;
	bool requested;
	unsigned int count = 0;
	int ret;

	(void)kp;
	ret = kstrtobool(val, &requested);
	if (ret)
		return ret;
	mutex_lock(&spi_binding_lock);
	list_for_each_entry(ctx, &spi_bindings, binding_node) {
		only = ctx;
		count++;
	}
	if (count > 1 && requested != READ_ONCE(spi_cs_change)) {
		ret = -EBUSY;
	} else {
		WRITE_ONCE(spi_cs_change, requested);
		if (count == 1)
			WRITE_ONCE(only->cs_change, requested);
		ret = 0;
	}
	mutex_unlock(&spi_binding_lock);
	return ret;
}

static int esp_spi_cs_change_param_get(char *buf,
				     const struct kernel_param *kp)
{
	(void)kp;
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(spi_cs_change));
}

static const struct kernel_param_ops esp_spi_cs_change_ops = {
	.set = esp_spi_cs_change_param_set,
	.get = esp_spi_cs_change_param_get,
};

module_param_cb(spi_cs_change, &esp_spi_cs_change_ops, NULL, 0644);
MODULE_PARM_DESC(spi_cs_change,
		 "Compatibility SPI cs_change default (runtime updates require <=1 SPI session)");

/* Read at each firmware boot; a change applies from the next boot on. */
static bool spi_pack = true;
module_param(spi_pack, bool, 0644);
MODULE_PARM_DESC(spi_pack,
		 "Pack several data frames into one SPI transaction when the firmware can");

/*
 * At nice -5 the SPI worker gets about three times the CPU share of an
 * ordinary task, yet does not take a frame at a time: on a busy CPU the
 * firmware packs what arrives meanwhile, and the tasks that read the data
 * still get to run.
 */
static int spi_worker_nice = -5;
module_param(spi_worker_nice, int, 0644);
MODULE_PARM_DESC(spi_worker_nice,
		 "Nice value of the SPI worker thread, -20..19 (applies from the next probe)");

static void esp_spi_boot_committed(struct esp_adapter *adapter);

/* Only data frames are packed; everything else keeps a transaction to itself. */
static inline bool esp_spi_pack_type(u8 if_type)
{
	return if_type == ESP_STA_IF || if_type == ESP_AP_IF ||
	       if_type == ESP_TEST_IF;
}

/* Back to one frame per SPI_BUF_SIZE transaction until the next negotiation. */
static void esp_spi_pack_reset(struct esp_spi_context *context)
{
	atomic_set(&context->pack_state, ESP_SPI_PACK_OFF);
	WRITE_ONCE(context->xfer_len, SPI_BUF_SIZE);
}

static void esp_spi_unclaim_binding(struct esp_spi_context *ctx)
{
	if (!ctx || !ctx->binding_claimed)
		return;
	mutex_lock(&spi_binding_lock);
	list_del_init(&ctx->binding_node);
	ctx->binding_claimed = false;
	mutex_unlock(&spi_binding_lock);
}

static int esp_spi_claim_binding(struct esp_spi_context *ctx)
{
	ctx->adapter = esp_alloc_binding_adapter(ESP_IF_TYPE_SPI, NULL, NULL);
	if (!ctx->adapter)
		return -ENOMEM;

	/* The SPI core owns physical-device exclusion. Track only the
	 * compatibility cs_change parameter's live SPI sessions.
	 */
	mutex_lock(&spi_binding_lock);
	ctx->cs_change = READ_ONCE(spi_cs_change);
	ctx->binding_claimed = true;
	list_add_tail(&ctx->binding_node, &spi_bindings);
	mutex_unlock(&spi_binding_lock);
	return 0;
}

static void esp_spi_release_irqs(struct esp_spi_context *context, struct spi_device *spi)
{
	if (test_bit(ESP_SPI_GPIO_HS_IRQ_DONE, &context->spi_flags)) {
		devm_free_irq(&spi->dev, context->handshake_irq, spi);
		clear_bit(ESP_SPI_GPIO_HS_IRQ_DONE, &context->spi_flags);
	}
	if (test_bit(ESP_SPI_GPIO_DR_IRQ_DONE, &context->spi_flags)) {
		devm_free_irq(&spi->dev, context->data_ready_irq, spi);
		clear_bit(ESP_SPI_GPIO_DR_IRQ_DONE, &context->spi_flags);
	}
}

static void esp_spi_release_context(struct esp_spi_context *ctx)
{
	struct esp_adapter *adapter;

	if (!ctx)
		return;
	adapter = ctx->adapter;
	/* First: its work queues on spi_worker. */
	if (ctx->tx_workqueue) {
		destroy_workqueue(ctx->tx_workqueue);
		ctx->tx_workqueue = NULL;
	}
	if (ctx->spi_worker) {
		esp_spi_purge_queues(ctx);
		kthread_destroy_worker(ctx->spi_worker);
		ctx->spi_worker = NULL;
	}
	esp_free_binding_adapter(adapter);
	esp_spi_unclaim_binding(ctx);
	kfree(ctx->tx_buf);
	kfree(ctx->tx_idle);
	kfree(ctx->rx_idle);
	kfree(ctx);
}

static u32 esp_spi_raw_tp_mode(struct esp_spi_context *context)
{
	struct esp_adapter *adapter = context ? READ_ONCE(context->adapter) : NULL;

	return adapter ? READ_ONCE(adapter->raw_tp_mode) : 0;
}
/* Distinct reboot generations reject ACKs retained from prior attempts. */

static struct sk_buff *esp_spi_alloc_skb(u32 len)
{
	return esp_spi_alloc_aligned_skb(len, SPI_BUF_SIZE);
}

static void esp_spi_purge_queues(struct esp_spi_context *context)
{
	esp_purge_priority_queues(context->adapter, context->tx_q, context->rx_q,
				  &context->tx_pending, NULL);
	atomic_set(&context->tx_pending, 0);
	esp_tx_resume_all(context->adapter);
#if TEST_RAW_TP
	if (esp_spi_raw_tp_mode(context) & ESP_TEST_RAW_TP_HOST_TO_ESP)
		esp_raw_tp_queue_resume(context->adapter);
#endif
}

static int esp_spi_gpio_asserted(struct gpio_desc *gpio, const char *name,
		bool *asserted)
{
	int value;

	if (!gpio || !asserted)
		return -EINVAL;

	value = gpiod_get_value_cansleep(gpio);
	if (value < 0) {
		esp_err("Failed to read SPI %s GPIO: %d\n", name, value);
		return value;
	}

	*asserted = value != 0;
	return 0;
}


static void esp_spi_kick(struct esp_spi_context *context)
{
	if (spi_accepting_work(context) && context->spi_worker)
		kthread_queue_work(context->spi_worker, &context->spi_work);
}

/* Nothing to send but data frames, the last of them queued by a task. */
static bool esp_spi_task_tx_only(struct esp_spi_context *context)
{
	return READ_ONCE(context->tx_from_task) &&
	       atomic_read(&context->pack_state) != ESP_SPI_PACK_WANT &&
	       skb_queue_empty(&context->tx_q[PRIO_Q_HIGH]) &&
	       skb_queue_empty(&context->tx_q[PRIO_Q_MID]);
}

/*
 * Run a transaction. The worker has high priority, so a program that sends in
 * a loop would be switched out after every frame, and each frame would take a
 * transaction of its own. Transactions that only send what a task queued
 * therefore run at normal priority: on a busy CPU the task runs on and fills
 * the next one, on an idle CPU it starts at once. Everything else (receive,
 * commands, HCI, and frames the network stack sends from softirq, mostly TCP
 * in bursts) goes to the worker.
 */
static void esp_spi_wake(struct esp_spi_context *context, bool rx_pending)
{
	if (!spi_accepting_work(context))
		return;
	if (!rx_pending && context->tx_workqueue && esp_spi_task_tx_only(context))
		queue_work(context->tx_workqueue, &context->tx_work);
	else if (context->spi_worker)
		kthread_queue_work(context->spi_worker, &context->spi_work);
}

/* Wait for the running transaction and drop a queued one. */
static void esp_spi_cancel_work(struct esp_spi_context *context)
{
	if (context->tx_workqueue)
		cancel_work_sync(&context->tx_work);
	if (context->spi_worker)
		kthread_cancel_work_sync(&context->spi_work);
}

/* A frame was queued; data: for a network interface. */
static void esp_spi_kick_tx(struct esp_spi_context *context, bool data)
{
	WRITE_ONCE(context->tx_from_task, data && !in_serving_softirq());
	/*
	 * A transaction can do nothing until the slave arms the next slot, and
	 * the HANDSHAKE edge that announces it finds this frame. Pairs with
	 * spi_interrupt_handler().
	 */
	smp_mb();
	if ((u32)atomic_read(&context->handshake_generation) ==
	    READ_ONCE(context->consumed_handshake_generation))
		return;
	esp_spi_wake(context, false);
}

static bool esp_spi_next_slot_ready(bool handshake,
				    u32 handshake_generation_before,
				    u32 handshake_generation_now)
{
	return handshake &&
	       handshake_generation_now != handshake_generation_before;
}

static void esp_spi_requeue_if_pending(struct esp_spi_context *context,
				       u32 handshake_generation_before)
{
	bool handshake = false;
	bool data_ready = false;
	bool has_tx = false;

	if (!spi_accepting_work(context) || !context->spi_worker)
		return;

	if (esp_spi_gpio_asserted(context->handshake_gpio,
				 "handshake", &handshake) ||
	    esp_spi_gpio_asserted(context->data_ready_gpio,
				 "data-ready", &data_ready)) {
		esp_spi_pause_for_transport_recovery(context->adapter);
		return;
	}

	/* A stale high HANDSHAKE may still belong to the consumed DMA slot. */
	if (!esp_spi_next_slot_ready(handshake, handshake_generation_before,
			(u32)atomic_read(&context->handshake_generation)))
		return;

	if (atomic_read(&context->adapter->state) >= ESP_CONTEXT_READY)
		has_tx = !skb_queue_empty(&context->tx_q[PRIO_Q_HIGH]) ||
			 !skb_queue_empty(&context->tx_q[PRIO_Q_MID]) ||
			 !skb_queue_empty(&context->tx_q[PRIO_Q_LOW]);

	if (data_ready || has_tx)
		esp_spi_wake(context, data_ready);
}

/*
 * Recovery work belongs to the exact physical SPI context. BOOT
 * reconstruction runs with CLEANUP_IN_PROGRESS set and still sends commands
 * over this bus (see spi_accepting_work()), so a lost transfer there must
 * still fail its waiter and request recovery.
 */
static bool esp_spi_binding_active(struct esp_spi_context *context)
{
	struct esp_adapter *adapter = context ? context->adapter : NULL;

	return esp_transport_recovery_bound(adapter, context, ESP_IF_TYPE_SPI, &if_ops) &&
		(!test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) ||
		 esp_boot_reconstructing(adapter));
}

static void esp_spi_pause_for_transport_recovery(struct esp_adapter *adapter)
{
	struct esp_spi_context *context;

	/* Validate the backend before interpreting its context. */
	context = esp_spi_adapter_context(adapter);
	if (!esp_spi_binding_active(context))
		return;

	/*
	 * Stop IRQ/work re-entry immediately. Existing TX queues remain intact
	 * and are resumed if recover_transport() proves the same firmware session
	 * is still usable.
	 */
	WRITE_ONCE(context->data_path, CLOSE_DATAPATH);
	esp_schedule_transport_recovery(adapter);
}

static int esp_spi_quiesce_for_fw_reset(struct esp_adapter *adapter)
{
	struct esp_spi_context *context =
		esp_spi_adapter_context(adapter);
	bool terminal_quarantine;

	terminal_quarantine = adapter &&
		test_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags);
	/* Firmware reconstruction may set CLEANUP_IN_PROGRESS. A duplicate
	 * physical binding is different: common code publishes REMOVING first
	 * to drain controls, then deliberately calls this hook one final time
	 * with RECOVERY_EXHAUSTED set to stop the losing host transport. */
	if (!context ||
	    test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    (test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
	     !terminal_quarantine))
		return -ENODEV;
	/*
	 * A normal reconstruction must not race ordered reset_work. Terminal
	 * duplicate quarantine instead joins that work before closing datapath,
	 * so it cannot reopen SPI after the quarantine boundary.
	 */
	if (READ_ONCE(context->reset_attempt_id)) {
		if (!terminal_quarantine)
			return -EAGAIN;
		if (context->spi_worker)
			kthread_cancel_work_sync(&context->reset_work);
		WRITE_ONCE(context->reset_attempt_id, 0);
	}
	WRITE_ONCE(context->data_path, CLOSE_DATAPATH);
	atomic_set(&adapter->state, ESP_CONTEXT_DISABLED);
	esp_spi_cancel_work(context);
	esp_spi_pack_reset(context);
	esp_spi_purge_queues(context);
	if (adapter->if_rx_workqueue)
		cancel_work_sync(&adapter->if_rx_work);
	return 0;
}

static int esp_spi_reinit_after_fw_reset(struct esp_adapter *adapter)
{
	struct esp_spi_context *context =
		esp_spi_adapter_context(adapter);

	/* Firmware reconstruction may set CLEANUP_IN_PROGRESS, but no
	 * callback may follow a physically detached or cross-bus binding. */
	if (!context ||
	    test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ENODEV;
	atomic_set(&adapter->state, ESP_CONTEXT_READY);
	open_data_path(context);
	/* A parsed boot TLV is insufficient to refill the retry budget.
	 * WLAN/HCI/RCP publication still has to succeed. */
	return 0;
}

static int esp_spi_recover_transport(struct esp_adapter *adapter)
{
	struct esp_spi_context *context;

	context = esp_spi_adapter_context(adapter);
	if (!context)
		return -ENODEV;
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;
	/* A failed physical restart is retried by the common boot deadline,
	 * not by an uncounted second reset from transport recovery.
	 */
	if (READ_ONCE(context->reset_attempt_id) ||
	    test_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags))
		return -EAGAIN;

	atomic_set(&adapter->state, ESP_CONTEXT_RX_READY);
	esp_spi_cancel_work(context);

	if (test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags)) {
		esp_spi_purge_queues(context);
		open_data_path(context);
		esp_spi_kick(context);
		esp_process_new_packet_intr(adapter);
		return 0;
	}

	if (test_bit(ESP_INIT_DONE, &adapter->state_flags)) {
		WRITE_ONCE(context->data_path, OPEN_DATAPATH);
		atomic_set(&adapter->state, ESP_CONTEXT_READY);
		esp_spi_kick(context);
		esp_process_new_packet_intr(adapter);
		return 1;
	}

	open_data_path(context);
	esp_spi_kick(context);
	esp_process_new_packet_intr(adapter);
	return 0;
}

static void esp_spi_flush_if_traffic(struct esp_adapter *adapter, u8 if_type)
{
	struct esp_spi_context *context;
	struct sk_buff_head free_q;
	u8 q;
	bool has_work;
	bool data_ready = false;

	/* Flush is valid during physical removal. */
	context = esp_spi_adapter_context(adapter);
	if (!context)
		return;

	skb_queue_head_init(&free_q);
	for (q = 0; q < MAX_PRIORITY_QUEUES; q++)
		esp_queue_extract_if(&context->tx_q[q], &free_q, if_type,
				     &context->tx_pending, NULL);
	if (atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
		esp_tx_resume_all(adapter);

	esp_spi_cancel_work(context);

	for (q = 0; q < MAX_PRIORITY_QUEUES; q++)
		esp_queue_extract_if(&context->rx_q[q], &free_q, if_type,
				     NULL, NULL);

	skb_queue_purge(&free_q);

	if (spi_accepting_work(context)) {
		if (esp_spi_gpio_asserted(context->data_ready_gpio,
					 "data-ready", &data_ready)) {
			esp_spi_pause_for_transport_recovery(adapter);
			return;
		}
		has_work = data_ready ||
			   !skb_queue_empty(&context->tx_q[PRIO_Q_HIGH]) ||
			   !skb_queue_empty(&context->tx_q[PRIO_Q_MID]) ||
			   !skb_queue_empty(&context->tx_q[PRIO_Q_LOW]);
		if (has_work)
			esp_spi_kick(context);
	}
}

static void esp_spi_restore_startup_clock(struct esp_spi_context *context)
{
	u32 max_mhz;

	/* The firmware always starts in its default SPI mode. The first
	 * boot event must be received at the safe bootstrap speed rather
	 * than at the last incarnation's negotiated throughput clock. */
	context->spi_clk_mhz = SPI_BOOTSTRAP_CLK_MHZ;
	max_mhz = context->spi_max_hz / NUMBER_1M;
	if (max_mhz && context->spi_clk_mhz > max_mhz)
		context->spi_clk_mhz = min_t(u32, max_mhz, 255U);
	if (context->esp_spi_dev)
		context->esp_spi_dev->max_speed_hz =
			(u32)context->spi_clk_mhz * NUMBER_1M;
}

/*
 * Program the controller through spi_setup() when spi->max_speed_hz changed
 * since the last call.
 *
 * Some controllers set SCLK only in their ->setup() callback and ignore
 * spi_transfer.speed_hz; the SigmaStar SSD20x mspi driver is one. On those,
 * writing a new rate to max_speed_hz alone leaves the wire at the rate of
 * the last spi_setup(), the 1 MHz bootstrap clock from probe. Other
 * controllers already follow speed_hz and only see one extra spi_setup()
 * per clock change.
 *
 * spi_setup() must not run while a transfer for this device is in flight.
 * Call this only right before this driver's own transfers: under xfer_lock,
 * or from reset_work while normal traffic is gated.
 */
static void esp_spi_sync_clock(struct esp_spi_context *context)
{
	struct spi_device *spi = context->esp_spi_dev;
	u32 hz = READ_ONCE(spi->max_speed_hz);
	int ret;

	if (!hz || hz == context->setup_hz)
		return;
	ret = spi_setup(spi);
	if (ret) {
		esp_adapter_err(context->adapter,
			"spi_setup() at %u Hz failed: %d; staying at %u Hz\n",
			hz, ret, context->setup_hz);
		WRITE_ONCE(spi->max_speed_hz, context->setup_hz);
		WRITE_ONCE(context->spi_clk_mhz,
			   min_t(u32, context->setup_hz / NUMBER_1M, 255U));
		if (spi_setup(spi))
			esp_adapter_err(context->adapter,
				"spi_setup() back at %u Hz failed\n",
				context->setup_hz);
		return;
	}
	/* The core or the controller may adjust the rate it was given. */
	context->setup_hz = READ_ONCE(spi->max_speed_hz);
	esp_adapter_info(context->adapter,
		"SPI clock set through spi_setup(): %u Hz\n", context->setup_hz);
}

static int esp_spi_pulse_reset_gpio_locked(struct esp_spi_context *context,
					   unsigned int settle_ms,
					   const char *reason)
{
	if (!context || !context->reset_gpio)
		return -ENODEV;
	esp_info("Resetting ESP SPI target (%s) via reset-gpios\n", reason);
	return esp_spi_pulse_reset_gpio(context->reset_gpio,
					&context->reset_gpio_driven,
					200, 500, settle_ms);
}

static int esp_spi_hw_reset(struct esp_adapter *adapter)
{
	struct esp_spi_context *context = esp_spi_adapter_context(adapter);
	int ret = 0;

	if (!context)
		return -EINVAL;
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;

	mutex_lock(&context->reset_lock);
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags)) {
		ret = -ESHUTDOWN;
		goto out;
	}
	ret = esp_spi_pulse_reset_gpio_locked(context, SPI_RESET_SETTLE_MS,
					      "recovery");
	if (ret)
		goto out;
	/*
	 * Firmware restart returns the peripheral to its startup SPI timing.
	 * Do not try to receive the new boot event at a clock negotiated by the
	 * previous incarnation.
	 */
	esp_spi_restore_startup_clock(context);
out:
	mutex_unlock(&context->reset_lock);
	return ret;
}

/* Bootstrap reboot does not depend on a Wi-Fi device, the normal
 * command queue, or a negotiated SPI clock. It runs exclusively inside the
 * ordered SPI workqueue while reset_attempt_id gates all normal traffic.
 *
 * A firmware ACK is meaningful only after a complete SPI transaction:
 * firmware's post-transaction worker delays esp_restart() until the master
 * has clocked the response off the wire. Unsupported old firmware times out
 * safely; absence of an ACK must never be reported as success.
 *
 * Return: 0 = acknowledged reboot, 1 = valid pending boot event (no reboot),
 * <0 = transport error / no explicit command response.
 */
/* Validate a complete bootstrap wire frame before classifying it as a
 * boot event or accepting an ACK. Header ID alone is never sufficient. */
static bool esp_spi_bootstrap_frame_valid(struct esp_adapter *adapter,
					u8 *frame, bool boot, u16 *payload_len)
{
	struct esp_payload_header *hdr = (void *)frame;
	struct esp_internal_bootup_event *evt;
	u16 off = esp_wire_le16_to_cpu(hdr->offset);
	u16 len = esp_wire_le16_to_cpu(hdr->len);
	u16 rx_sum = esp_wire_le16_to_cpu(hdr->checksum);
	/* CMD35 exists only in new firmware, which always checksums SPI
	 * responses, even before boot capability negotiation. Do not accept an
	 * unchecked all-zero checksum on the privileged reboot ACK path. */
	bool needs_sum = !boot || rx_sum;
	bool cap = false, chip = false, fw = false, clk = false;
	bool ext_seen = false, wlan_spi = false;
	u32 bus = 0;
	u16 calc;
	const u8 *pos;
	int left;

	(void)adapter;
	if (hdr->if_type != ESP_INTERNAL_IF || hdr->if_num != 0 ||
	    hdr->flags != 0 || hdr->reserved1 != 0 ||
	    hdr->reserved2 != 0 || hdr->reserved3 != 0 ||
	    !ESP_OFFSET_VALID(off) ||
	    off > SPI_BUF_SIZE || !len || len > SPI_BUF_SIZE - off)
		return false;
	if (boot) {
		if (off != sizeof(*hdr) ||
		    (hdr->packet_type != PACKET_TYPE_EVENT &&
		     hdr->packet_type != PACKET_TYPE_DATA) ||
		    len < offsetof(struct esp_internal_bootup_event, data))
			return false;
		evt = (void *)(frame + off);
		if (evt->header.event_code != ESP_INTERNAL_BOOTUP_EVENT ||
		    evt->header.status ||
		    len != offsetof(struct esp_internal_bootup_event, data) +
		           evt->len ||
		    esp_wire_le16_to_cpu(evt->header.len) != (u16)evt->len + 1)
			return false;
		pos = evt->data;
		left = evt->len;
		while (left) {
			u8 n, tag;

			if (left < 2)
				return false;
			tag = pos[0];
			n = pos[1];
			if (n > left - 2)
				return false;
			switch (tag) {
			case ESP_BOOTUP_CAPABILITY:
				if (cap || (n != 1 && n != 2 && n != 4))
					return false;
				{
					u32 capability = 0;

					if (n == 1) {
						capability = pos[2];
					} else if (n == 2) {
						__le16 cap16;

						memcpy(&cap16, pos + 2, sizeof(cap16));
						capability = le16_to_cpu(cap16);
					} else {
						__le32 cap32;

						memcpy(&cap32, pos + 2, sizeof(cap32));
						capability = le32_to_cpu(cap32);
					}
					wlan_spi = !!(capability & ESP_WLAN_SPI_SUPPORT);
					if (capability & ESP_CHECKSUM_ENABLED)
						needs_sum = true;
				}
				cap = true;
				break;
			case ESP_BOOTUP_FIRMWARE_CHIP_ID:
				if (chip || n != 1 ||
				    pos[2] == ESP_FIRMWARE_CHIP_UNRECOGNIZED)
					return false;
				chip = true;
				break;
			case ESP_BOOTUP_FW_DATA:
				if (fw || n != sizeof(struct fw_data))
					return false;
				fw = true;
				break;
			case ESP_BOOTUP_SPI_CLK_MHZ:
				if (clk || n != 1 || !pos[2])
					return false;
				clk = true;
				break;
			case ESP_BOOTUP_EXT_CAPABILITY: {
				__le32 value;

				if (ext_seen || n != sizeof(value))
					return false;
				ext_seen = true;
				memcpy(&value, pos + 2, sizeof(value));
				bus = le32_to_cpu(value) & ESP_EXT_CAP_TRANSPORT_MASK;
				break;
			}
			case ESP_BOOTUP_RX_BUF_SIZE:
				if (n != sizeof(u32))
					return false;
				break;
			case ESP_BOOTUP_RCP_SESSION_NONCE:
				if (n != sizeof(u64))
					return false;
				break;
			default:
				break;
			}
			pos += 2 + n;
			left -= 2 + n;
		}
		if (!cap || !chip || !fw ||
		    (bus ? bus != ESP_EXT_CAP_TRANSPORT_SPI : !wlan_spi))
			return false;
	} else if (hdr->packet_type != PACKET_TYPE_COMMAND_RESPONSE ||
		   len < sizeof(struct command_header)) {
		return false;
	}
	if (needs_sum) {
		hdr->checksum = 0;
		calc = compute_checksum(frame, off + len);
		hdr->checksum = esp_wire_cpu_to_le16(rx_sum);
		if (calc != rx_sum)
			return false;
	}
	*payload_len = len;
	return true;
}

static int esp_spi_bootstrap_check_boot(struct esp_adapter *adapter,
					struct sk_buff **pending_boot,
					bool allow_firmware_reboot)
{
	struct esp_spi_context *context = esp_spi_adapter_context(adapter);
	struct spi_transfer trans = {};
	struct esp_payload_header *wire;
	struct command_header *cmd;
	struct sk_buff *boot_skb = NULL;
	u8 *tx, *rx;
	unsigned long deadline;
	bool sent = false;
	bool ready, data_ready;
	u16 reboot_seq = 0;
	u16 frame_len = 0;
	int ret = -ETIMEDOUT;
	int n = 0;
	u32 generation;

	if (!context || !context->esp_spi_dev || !pending_boot)
		return -ENODEV;
	*pending_boot = NULL;
	if (allow_firmware_reboot) {
		/* Never reuse the same ACK sequence on consecutive attempts.
		 * An old already-clocked response must not authorize a new reboot. */
		reboot_seq = (u16)atomic_inc_return(&context->reboot_cmd_seq);
		if (!reboot_seq)
			reboot_seq = (u16)atomic_inc_return(&context->reboot_cmd_seq);
	}
	tx = kzalloc(SPI_BUF_SIZE, GFP_KERNEL);
	rx = kzalloc(SPI_BUF_SIZE, GFP_KERNEL);
	if (!tx || !rx) {
		ret = -ENOMEM;
		goto out;
	}
	/* A slow bootstrap clock is required: there is no way to obtain
	 * data over SPI without the Linux master supplying SCLK. */
	context->spi_clk_mhz = SPI_BOOTSTRAP_CLK_MHZ;
	context->esp_spi_dev->max_speed_hz =
		SPI_BOOTSTRAP_CLK_MHZ * NUMBER_1M;
	/* Also on controllers that ignore speed_hz below. */
	esp_spi_sync_clock(context);
	deadline = jiffies + msecs_to_jiffies(allow_firmware_reboot ?
				 SPI_REBOOT_ACK_TIMEOUT_MS : 400);
	while (time_before(jiffies, deadline)) {
		generation = (u32)atomic_read(&context->handshake_generation);
		ret = esp_spi_gpio_asserted(context->handshake_gpio,
					      "handshake", &ready);
		if (ret)
			goto out;
		ret = esp_spi_gpio_asserted(context->data_ready_gpio,
					      "data-ready", &data_ready);
		if (ret)
			goto out;
		if (!esp_spi_next_slot_ready(ready, context->consumed_handshake_generation,
					     generation)) {
			msleep(10);
			continue;
		}

		if (!allow_firmware_reboot && !data_ready)
			break;

		memset(tx, 0, SPI_BUF_SIZE);
		memset(rx, 0, SPI_BUF_SIZE);
		/* Inspect any already-advertised event before injecting a reboot.
		 * The firmware may have queued BOOT before Linux bound its IRQ. */
		if (allow_firmware_reboot && !sent && (!data_ready || n++ >= 8)) {
			wire = (struct esp_payload_header *)tx;
			wire->if_type = ESP_INTERNAL_IF;
			wire->packet_type = PACKET_TYPE_COMMAND_REQUEST;
			wire->offset = esp_wire_cpu_to_le16(sizeof(*wire));
			wire->len = esp_wire_cpu_to_le16(sizeof(*cmd));
			cmd = (struct command_header *)(tx + sizeof(*wire));
			cmd->cmd_code = CMD_HOST_REBOOT;
			cmd->seq_num = esp_wire_cpu_to_le16(reboot_seq);
			wire->checksum = esp_wire_cpu_to_le16(
				compute_checksum(tx, sizeof(*wire) + sizeof(*cmd)));
			sent = true;
			esp_info("SPI software reboot requested at %u MHz seq=%u; awaiting wire ACK\n",
				 SPI_BOOTSTRAP_CLK_MHZ, reboot_seq);
		}
		trans.tx_buf = tx;
		trans.rx_buf = rx;
		trans.len = SPI_BUF_SIZE;
		trans.speed_hz = SPI_BOOTSTRAP_CLK_MHZ * NUMBER_1M;
		/* Consume even an ambiguous wire transfer. */
		WRITE_ONCE(context->consumed_handshake_generation, generation);
		ret = spi_sync_transfer(context->esp_spi_dev, &trans, 1);
		if (ret)
			goto out;

		wire = (struct esp_payload_header *)rx;
		if (!sent && wire->if_type == ESP_INTERNAL_IF &&
		    (wire->packet_type == PACKET_TYPE_EVENT ||
		     wire->packet_type == PACKET_TYPE_DATA) &&
		    esp_spi_bootstrap_frame_valid(adapter, rx, true,
							  &frame_len)) {
			/* Preserve the published event and let the common boot event
			 * worker validate TLVs and reconstruct interfaces. */
			boot_skb = esp_spi_alloc_skb(SPI_BUF_SIZE);
			if (!boot_skb) {
				ret = -ENOMEM;
				goto out;
			}
			skb_put_data(boot_skb, rx, SPI_BUF_SIZE);
			*pending_boot = boot_skb;
			ret = 1;
			goto out;
		}
		if (sent && wire->if_type == ESP_INTERNAL_IF &&
		    wire->packet_type == PACKET_TYPE_COMMAND_RESPONSE &&
		    esp_spi_bootstrap_frame_valid(adapter, rx, false,
							  &frame_len)) {
			cmd = (struct command_header *)(rx +
					esp_wire_le16_to_cpu(wire->offset));
			if (frame_len == sizeof(*cmd) &&
			    esp_wire_le16_to_cpu(cmd->len) == 0 &&
			    cmd->reserved1 == 0 && cmd->reserved2 == 0 &&
			    cmd->cmd_code == CMD_HOST_REBOOT &&
			    esp_wire_le16_to_cpu(cmd->seq_num) == reboot_seq) {
				ret = cmd->cmd_status == CMD_RESPONSE_SUCCESS ? 0 : -EIO;
				goto out;
			}
		}
		msleep(5);
	}
	ret = allow_firmware_reboot ? -ETIMEDOUT : -ENODATA;
out:
	kfree(rx);
	kfree(tx);
	return ret;
}

static void esp_spi_reset_work(struct kthread_work *work)
{
	struct esp_spi_context *context =
		container_of(work, struct esp_spi_context, reset_work);
	struct esp_adapter *adapter = context->adapter;
	struct sk_buff *pending_boot = NULL;
	u32 attempt_id = READ_ONCE(context->reset_attempt_id);
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_reset_attempt_current_locked(adapter, attempt_id)) {
		WRITE_ONCE(context->reset_attempt_id, 0);
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);

	/*
	 * The worker orders this behind spi_work. tx_work has a queue of its
	 * own: wait for it here. None of its transactions starts while
	 * reset_attempt_id is set.
	 */
	cancel_work_sync(&context->tx_work);

	if (context->reset_gpio) {
		/* Boot-first rescue applies only while the initial probe has never
		 * committed an incarnation. Once Linux explicitly decides a running
		 * incarnation must die, a queued/replayed BOOT frame cannot cancel
		 * the requested physical reset. */
		if (test_and_clear_bit(ESP_SPI_BOOT_RESCUE, &context->spi_flags))
			ret = esp_spi_bootstrap_check_boot(adapter, &pending_boot, false);
		else
			ret = -ENODATA;
		if (ret != 1)
			ret = esp_spi_hw_reset(adapter);
	} else {
		ret = esp_spi_bootstrap_check_boot(adapter, &pending_boot, true);
	}
	/* Retire the transport gate before delivering a rescued BOOT. */
	if (ret < 0 && ret != -ESHUTDOWN)
		esp_err("SPI target reset failed: %d\n", ret);
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_reset_attempt_current_locked(adapter, attempt_id)) {
		WRITE_ONCE(context->reset_attempt_id, 0);
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		dev_kfree_skb_any(pending_boot);
		return;
	}
	WRITE_ONCE(context->reset_attempt_id, 0);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	if (ret == 1 && pending_boot) {
		/* Boot-event-first has already checked complete wire bounds,
		 * checksum and required boot TLVs. Enqueue can still fail. */
		WRITE_ONCE(context->data_path, OPEN_DATAPATH);
		if (process_rx_buf(context, pending_boot, true)) {
			dev_kfree_skb(pending_boot);
			ret = -EIO;
			esp_err("SPI pending boot enqueue failed; preserving reset intent\n");
		}
	} else if (ret == 0 && !context->reset_gpio) {
		/* The ACK only proves that firmware accepted CMD35. Its post-transfer
		 * task deliberately restarts a little later. Keep the ordinary datapath
		 * closed during that interval so old-incarnation HCI/RCP/internal frames
		 * cannot cross the reincarnation boundary. recover_transport() reopens
		 * SPI when it is time to wait for the fresh BOOT TLV. */
		esp_info("SPI CMD_HOST_REBOOT wire ACK accepted; holding datapath closed for new boot TLV\n");
		WRITE_ONCE(context->data_path, CLOSE_DATAPATH);
	}

	/*
	 * The reset work is ordered behind all SPI transactions. Restart the
	 * recovery quiet window only after EN has been released, so recovery can
	 * never reopen the data path while the physical reset is still active.
	 */
	esp_complete_reset_attempt(adapter, attempt_id, ret);
}

static int esp_spi_reset_target(struct esp_adapter *adapter, u32 attempt_id)
{
	struct esp_spi_context *context;
	unsigned long flags;
	int ret = 0;

	context = esp_spi_adapter_context(adapter);
	if (!context)
		return -ENODEV;
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;
	if (!context->spi_worker)
		return -ENODEV;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_reset_attempt_current_locked(adapter, attempt_id)) {
		ret = -EAGAIN;
		goto out;
	}
	if (READ_ONCE(context->reset_attempt_id)) {
		ret = -EAGAIN;
		goto out;
	}
	WRITE_ONCE(context->reset_attempt_id, attempt_id);

	WRITE_ONCE(context->data_path, CLOSE_DATAPATH);
	if (atomic_read(&adapter->state) > ESP_CONTEXT_RX_READY)
		atomic_set(&adapter->state, ESP_CONTEXT_RX_READY);

	if (!kthread_queue_work(context->spi_worker, &context->reset_work)) {
		WRITE_ONCE(context->reset_attempt_id, 0);
		ret = -EBUSY;
	}
out:
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return ret;
}

static const struct esp_if_ops if_ops = {
	.name = "spi",
	.chipset_mask = ESP_SPI_HD_CHIPSET_MASK | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32),
	.wlan_cap = ESP_WLAN_SPI_SUPPORT,
	.tx_aggregate_max = ESP_TX_AGGR_SIZE_MAX,
	.tx_aggregate_align = 1,
	.adjust_clock = esp_spi_adjust_clock,
	.boot_committed = esp_spi_boot_committed,
	/* read() runs only from the common RX worker. */
	.features	= ESP_IF_F_RX_GRO | ESP_IF_F_RX_CSUM,
	.read		= read_packet,
	.write		= write_packet,
	.alloc_skb	= esp_spi_alloc_skb,
	.quiesce_for_fw_reset = esp_spi_quiesce_for_fw_reset,
	.reinit_after_fw_reset = esp_spi_reinit_after_fw_reset,
	.reset_target = esp_spi_reset_target,
	.recover_transport = esp_spi_recover_transport,
	.flush_if_traffic = esp_spi_flush_if_traffic,
};

static void open_data_path(struct esp_spi_context *context)
{
	atomic_set(&context->tx_pending, 0);
	msleep(200);
	WRITE_ONCE(context->data_path, OPEN_DATAPATH);
	esp_spi_kick(context);
}

static bool spi_accepting_work(struct esp_spi_context *context)
{
	struct esp_adapter *adapter = context ? READ_ONCE(context->adapter) : NULL;

	return adapter && READ_ONCE(context->data_path) &&
		!READ_ONCE(context->reset_attempt_id) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
		(!test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) ||
		 esp_boot_reconstructing(adapter));
}

static irqreturn_t spi_data_ready_interrupt_handler(int irq, void *dev)
{
	struct esp_spi_context *context = spi_get_drvdata((struct spi_device *)dev);

	if (context && spi_accepting_work(context) && context->spi_worker)
		kthread_queue_work(context->spi_worker, &context->spi_work);
	return IRQ_HANDLED;
}

/*
 * Is there anything to receive in the slot HANDSHAKE just announced? A line
 * that can only be read by sleeping cannot be read here: let the worker look.
 *
 * The firmware raises DATA_READY before HANDSHAKE when it arms a slot with a
 * frame, and lowers it only before it arms an idle one. DATA_READY low here
 * thus means an idle slot: note its generation for esp_spi_transact(), and
 * clear the note for any other slot so an old one never matches. A frame
 * queued later raises DATA_READY only to have this slot clocked out of the
 * way; the frame comes in the next one.
 */
static bool esp_spi_rx_wanted(struct esp_spi_context *context, u32 generation)
{
	int value = 1;

	if (!gpiod_cansleep(context->data_ready_gpio))
		value = gpiod_get_value(context->data_ready_gpio);
	WRITE_ONCE(context->idle_slot_generation,
		   value ? generation - 1 : generation);
	return value != 0;
}

static bool esp_spi_tx_wanted(struct esp_spi_context *context)
{
	return atomic_read(&context->pack_state) == ESP_SPI_PACK_WANT ||
	       !skb_queue_empty(&context->tx_q[PRIO_Q_HIGH]) ||
	       !skb_queue_empty(&context->tx_q[PRIO_Q_MID]) ||
	       !skb_queue_empty(&context->tx_q[PRIO_Q_LOW]);
}

static irqreturn_t spi_interrupt_handler(int irq, void *dev)
{
	struct esp_spi_context *context = spi_get_drvdata((struct spi_device *)dev);
	u32 generation;
	bool rx;

	if (!context)
		return IRQ_HANDLED;
	/* Fully ordered; pairs with esp_spi_kick_tx(). */
	generation = (u32)atomic_inc_return(&context->handshake_generation);

	/*
	 * A transaction with nothing to receive or send returns at once, so
	 * starting one then only costs two context switches. No wakeup is lost:
	 * a frame queued, a config frame wanted or a DATA_READY edge after this
	 * check starts one by itself.
	 */
	if (!spi_accepting_work(context))
		return IRQ_HANDLED;
	rx = esp_spi_rx_wanted(context, generation);
	if (rx || esp_spi_tx_wanted(context))
		esp_spi_wake(context, rx);
	return IRQ_HANDLED;
}

static struct sk_buff *read_packet(struct esp_adapter *adapter)
{
	struct esp_spi_context *context;

	context = esp_spi_adapter_context(adapter);
	if (!context) {
		esp_err("Invalid SPI RX binding\n");
		return NULL;
	}
	if (!READ_ONCE(context->data_path))
		return NULL;
	return context->esp_spi_dev ? esp_priority_dequeue(context->rx_q) : NULL;
}

static int write_packet(struct esp_adapter *adapter, struct sk_buff *skb)
{
	u32 max_pkt_size = SPI_BUF_SIZE - sizeof(struct esp_payload_header);
	struct esp_payload_header *payload_header;
	struct esp_skb_cb *cb = NULL;
	struct esp_spi_context *context;
	struct sk_buff_head *tx_q;
	uint8_t prio;
	bool raw_tp = false;
	int ret;

	if (!adapter || READ_ONCE(adapter->if_type) != ESP_IF_TYPE_SPI ||
	    READ_ONCE(adapter->if_ops) != &if_ops) {
		if (skb)
			dev_kfree_skb_any(skb);
		return -ENODEV;
	}
	context = esp_spi_adapter_context(adapter);
	if (!context ||
	    !skb || !skb->data || !skb->len) {
		esp_err("Invalid SPI TX binding or skb\n");
		if (skb)
			dev_kfree_skb(skb);
		return -EINVAL;
	}
	ret = esp_tx_prepare_paged(skb, max_pkt_size);
	if (ret) {
		dev_kfree_skb_any(skb);
		return ret == -EMSGSIZE ? -EPERM : ret;
	}
	payload_header = (struct esp_payload_header *)skb->data;

	if (!READ_ONCE(context->data_path) || atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
	    !esp_tx_session_allowed(adapter)) {
		esp_info("%u datapath closed\n", __LINE__);
		dev_kfree_skb(skb);
		return -EPERM;
	}

#if TEST_RAW_TP
	raw_tp = payload_header->if_type == ESP_TEST_IF;
	if (raw_tp && atomic_read(&context->tx_pending) >= TX_MAX_PENDING_COUNT) {
		esp_raw_tp_queue_pause(context->adapter);
		if (atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
			esp_raw_tp_queue_resume(context->adapter);
		dev_kfree_skb(skb);
		if (spi_accepting_work(context) && context->spi_worker)
			kthread_queue_work(context->spi_worker, &context->spi_work);
		return -EBUSY;
	}
#endif

	cb = (struct esp_skb_cb *)skb->cb;
	if ((payload_header->if_type == ESP_STA_IF || payload_header->if_type == ESP_AP_IF) &&
	    cb->priv && atomic_read(&context->tx_pending) >= TX_MAX_PENDING_COUNT) {
		esp_tx_pause(cb->priv);
		/* The SPI worker may have drained the queue before the pause:
		 * nothing would wake it then. */
		smp_mb();
		if (atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
			esp_tx_resume(cb->priv);
		dev_kfree_skb(skb);
		esp_verbose("TX Pause busy");
		if (spi_accepting_work(context) && context->spi_worker)
			kthread_queue_work(context->spi_worker, &context->spi_work);
		return -EBUSY;
	}

	prio = esp_tx_priority(payload_header->if_type);
	tx_q = &context->tx_q[prio];

	spin_lock_bh(&tx_q->lock);
	if (!READ_ONCE(context->data_path) || atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
	    !esp_tx_session_allowed(adapter)) {
		spin_unlock_bh(&tx_q->lock);
		dev_kfree_skb(skb);
		return -ESHUTDOWN;
	}
	atomic_inc(&context->tx_pending);
	__skb_queue_tail(tx_q, skb);
	spin_unlock_bh(&tx_q->lock);

#if TEST_RAW_TP
	if (raw_tp && atomic_read(&context->tx_pending) >= TX_MAX_PENDING_COUNT) {
		esp_raw_tp_queue_pause(context->adapter);
		if (atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
			esp_raw_tp_queue_resume(context->adapter);
	}
#endif

	esp_spi_kick_tx(context, prio == PRIO_Q_LOW && !raw_tp);
	return 0;
}

static void spi_notify_tx_lost(struct esp_spi_context *context,
		bool is_cmd, bool is_stateful_pkt,
		u8 cmd_code, u16 cmd_seq, int err, bool recover)
{
	struct esp_adapter *adapter = context ? context->adapter : NULL;

	if (!esp_spi_binding_active(context)) {
		/* Unload still sends DEINIT; fail its waiter without recovery. */
		if (is_cmd && context && adapter &&
		    esp_transport_context(adapter, ESP_IF_TYPE_SPI, &if_ops) == context)
			esp_cmd_transport_failed(adapter, cmd_code, cmd_seq, err);
		return;
	}

	if (recover || is_stateful_pkt) {
		/* A failed full-duplex transaction cannot prove whether a control
		 * side effect committed, or whether an asynchronous firmware event
		 * was consumed on the slave side. HCI and RCP are stateful streams:
		 * silent loss would desynchronize HCI or Spinel. Quarantine the
		 * incarnation and force firmware reset recovery. */
		esp_schedule_fw_reset_recovery(adapter);
		if (is_cmd)
			esp_cmd_transport_failed(adapter, cmd_code, cmd_seq, err);
		esp_request_firmware_restart(adapter);
		return;
	}

	if (is_cmd)
		esp_cmd_transport_failed(adapter, cmd_code, cmd_seq, err);
}

static void esp_spi_fail_rcp_rx(struct esp_spi_context *context,
		const char *reason)
{
	struct esp_adapter *adapter = context ? context->adapter : NULL;

	if (!esp_spi_binding_active(context) ||
	    !esp_rcp_fail_closed_required(adapter))
		return;

	esp_err("RCP SPI RX stream may be truncated: %s; resetting session\n",
		reason);
	esp_restart_firmware(adapter);
}

static bool spi_is_dummy_rx(const struct esp_payload_header *header)
{
	/*
	 * Firmware deliberately arms this canonical frame when no E2H payload is
	 * ready. data-ready may subsequently rise for a newly queued payload while
	 * the already-armed dummy is still the transaction the host will clock.
	 * Treat only the exact firmware sentinel as no-data; any other malformed
	 * frame remains fail-closed while RCP is active.
	 */
	return header &&
		header->if_type == 0xF &&
		header->if_num == 0xF &&
		header->flags == 0 &&
		header->packet_type == 0 &&
		header->reserved1 == 0 &&
		esp_wire_le16_to_cpu(header->len) == 0 &&
		esp_wire_le16_to_cpu(header->offset) == 0 &&
		esp_wire_le16_to_cpu(header->checksum) == 0 &&
		header->reserved2 == 0 &&
		header->reserved3 == 0;
}

static bool spi_is_unadvertised_idle_rx(const struct sk_buff *skb,
		bool rx_pending)
{
	u32 i;

	/*
	 * A host-only H2E transfer can race the slave arming its next dummy
	 * transaction. When data-ready was not asserted, an entirely zero MISO
	 * transaction carries no advertised E2H ownership and is transport idle.
	 * Keep this exception narrower than the canonical dummy rule: once
	 * data-ready advertised RX, any non-canonical zero/malformed frame remains
	 * stateful-fatal.
	 */
	if (rx_pending || !skb || skb->len != SPI_BUF_SIZE)
		return false;

	for (i = 0; i < skb->len; i++) {
		if (skb->data[i] != 0)
			return false;
	}

	return true;
}

static int process_rx_buf(struct esp_spi_context *context,
				struct sk_buff *skb, bool rx_pending)
{
	struct esp_payload_header *header;
	u16 len = 0;
	u16 offset = 0;

	if (!skb || !skb->data)
		return -EINVAL;
	/* A short transport result is not a dummy transaction. Its header
	 * cannot be inspected or passed to the common RX dispatcher. */
	if (unlikely(skb->len < sizeof(*header))) {
		esp_spi_fail_rcp_rx(context, "truncated SPI RX header");
		return -EINVAL;
	}
	header = (struct esp_payload_header *)skb->data;
	if (spi_is_dummy_rx(header) ||
	    spi_is_unadvertised_idle_rx(skb, rx_pending))
		return -ENODATA;
	if (header->if_type >= ESP_MAX_IF) {
		esp_spi_fail_rcp_rx(context, "invalid interface type");
		return -EINVAL;
	}

	offset = esp_wire_le16_to_cpu(header->offset);
	len = esp_wire_le16_to_cpu(header->len);
	if (len == 0) {
		esp_err("Drop zero SPI RX payload: if=%u if_num=%u type=%u flags=0x%02x "
			"offset=%u checksum=0x%04x rx_pending=%u\n",
			header->if_type, header->if_num, header->packet_type,
			header->flags, offset,
			esp_wire_le16_to_cpu(header->checksum), rx_pending);
		esp_spi_fail_rcp_rx(context, "zero payload");
		return -EINVAL;
	}
	if (len > SPI_BUF_SIZE ||
	    !esp_host_wire_span_valid(len, offset, skb->len, NULL)) {
		esp_err("Drop invalid pkt: len=%d offset=%d skb_len=%u\n", len, offset, skb->len);
		esp_spi_fail_rcp_rx(context, "invalid length/offset");
		return -EINVAL;
	}
	if (header->if_type == ESP_INTERNAL_IF) {
		u16 frame_len = 0;
		bool is_boot_evt = len >= sizeof(struct event_header) &&
			((const struct event_header *)(skb->data + offset))->event_code ==
			ESP_INTERNAL_BOOTUP_EVENT;

		if (header->if_num != 0 || header->flags != 0 ||
		    header->reserved1 != 0 || header->reserved2 != 0 ||
		    header->reserved3 != 0) {
			esp_spi_fail_rcp_rx(context, "non-canonical internal header");
			return -EINVAL;
		}
		if (is_boot_evt ||
		    header->packet_type == PACKET_TYPE_EVENT ||
		    header->packet_type == PACKET_TYPE_DATA) {
			if (!esp_spi_bootstrap_frame_valid(context->adapter,
						   skb->data, true, &frame_len)) {
				esp_spi_fail_rcp_rx(context, "invalid boot frame");
				return -EINVAL;
			}
			clear_bit(ESP_SPI_BOOT_RESCUE, &context->spi_flags);
			/* A new firmware session starts unpacked. */
			if (is_boot_evt)
				esp_spi_pack_reset(context);
		} else if (header->packet_type != PACKET_TYPE_COMMAND_RESPONSE ||
			   !esp_spi_bootstrap_frame_valid(context->adapter,
						   skb->data, false, &frame_len)) {
			esp_spi_fail_rcp_rx(context, "invalid internal frame");
			return -EINVAL;
		}
	}

	len += offset;
	skb_trim(skb, len);
	if (!READ_ONCE(context->data_path)) {
		esp_verbose("%u datapath closed\n", __LINE__);
		return -EPERM;
	}
	if (header->if_type == ESP_INTERNAL_IF)
		skb_queue_tail(&context->rx_q[PRIO_Q_HIGH], skb);
	else if (header->if_type == ESP_HCI_IF || header->if_type == ESP_RCP_IF)
		skb_queue_tail(&context->rx_q[PRIO_Q_MID], skb);
	else
		skb_queue_tail(&context->rx_q[PRIO_Q_LOW], skb);
	esp_process_new_packet_intr(context->adapter);
	return 0;
}

/*
 * A transfer without advertised RX lands in rx_idle. Hand on only a frame
 * that is neither the firmware's idle sentinel nor an unadvertised all-zero
 * transfer, which process_rx_buf() would drop anyway; anything else is
 * copied to an skb and checked by process_rx_buf() like any other frame.
 */
static struct sk_buff *esp_spi_idle_rx_skb(struct esp_spi_context *context)
{
	const struct esp_payload_header *header = (const void *)context->rx_idle;
	struct sk_buff *skb;

	if (spi_is_dummy_rx(header) ||
	    !memchr_inv(context->rx_idle, 0, SPI_BUF_SIZE))
		return NULL;
	skb = esp_spi_alloc_skb(SPI_BUF_SIZE);
	if (!skb) {
		/*
		 * The firmware has sent this frame and will not send it again.
		 * HCI and RCP cannot lose one, so start a new session.
		 */
		esp_err("Failed to alloc SPI RX skb; frame lost, resetting firmware\n");
		esp_restart_firmware(context->adapter);
		return NULL;
	}
	skb_put_data(skb, context->rx_idle, SPI_BUF_SIZE);
	return skb;
}

/*
 * Frame packing (struct esp_spi_pack_config). After each firmware boot that
 * advertises ESP_EXT_CAP_SPI_PACK the worker sends one config frame (state
 * WANT). Once it is clocked both sides pack (state ON): a transaction carries
 * up to xfer_len bytes, data frames sit back to back 4-byte aligned, and an
 * all-zero header, the firmware's end marker or the end of the transaction
 * ends them.
 */
static void esp_spi_boot_committed(struct esp_adapter *adapter)
{
	struct esp_spi_context *context = esp_spi_adapter_context(adapter);
	u32 size = adapter ? READ_ONCE(adapter->tx_aggr_size) : 0;

	if (!context)
		return;
	if (!READ_ONCE(spi_pack) ||
	    !(READ_ONCE(adapter->ext_capabilities) & ESP_EXT_CAP_SPI_PACK)) {
		esp_spi_pack_reset(context);
		return;
	}
	/* The firmware's receive buffer is the transaction size it can take. */
	if (size < SPI_BUF_SIZE || size > SPI_MAX_BUF_SIZE || size % 4)
		size = SPI_BUF_SIZE;
	WRITE_ONCE(context->xfer_len, SPI_BUF_SIZE);
	WRITE_ONCE(context->pack_len, size);
	atomic_set(&context->pack_state, ESP_SPI_PACK_WANT);
	esp_spi_kick(context);
}

static void esp_spi_pack_config_frame(struct esp_spi_context *context)
{
	struct esp_payload_header *hdr = (void *)context->tx_buf;
	struct esp_spi_pack_config *cfg = (void *)(hdr + 1);
	u16 len = sizeof(*hdr) + sizeof(*cfg);

	memset(context->tx_buf, 0, len);
	hdr->if_type = ESP_INTERNAL_IF;
	hdr->packet_type = PACKET_TYPE_TRANSPORT_CONFIG;
	hdr->len = esp_wire_cpu_to_le16(sizeof(*cfg));
	hdr->offset = esp_wire_cpu_to_le16(sizeof(*hdr));
	cfg->version = ESP_SPI_PACK_VERSION;
	cfg->flags = ESP_SPI_PACK_F_ENABLE;
	cfg->xfer_len = esp_wire_cpu_to_le32(READ_ONCE(context->pack_len));
	if (context->adapter->capabilities & ESP_CHECKSUM_ENABLED)
		hdr->checksum = esp_wire_cpu_to_le16(compute_checksum(context->tx_buf, len));
}

/* The config frame was clocked: both sides pack from the next transaction. */
static void esp_spi_pack_started(struct esp_spi_context *context)
{
	WRITE_ONCE(context->xfer_len, READ_ONCE(context->pack_len));
	if (atomic_cmpxchg(&context->pack_state, ESP_SPI_PACK_WANT,
			   ESP_SPI_PACK_ON) == ESP_SPI_PACK_WANT)
		esp_adapter_info(context->adapter,
				 "SPI frame packing on: up to %u bytes per transaction\n",
				 context->xfer_len);
	else
		WRITE_ONCE(context->xfer_len, SPI_BUF_SIZE);
}

#if TEST_RAW_TP
/* A host-to-ESP raw throughput frame, and its run. */
static bool esp_spi_raw_tx_frame(struct esp_spi_context *context,
				 const struct sk_buff *skb, u32 *run_id)
{
	const struct esp_payload_header *hdr = (const void *)skb->data;
	u16 offset = esp_wire_le16_to_cpu(hdr->offset);

	*run_id = 0;
	if (!(esp_spi_raw_tp_mode(context) & ESP_TEST_RAW_TP_HOST_TO_ESP) ||
	    hdr->if_type != ESP_TEST_IF)
		return false;
	if (offset + sizeof(struct raw_tp_packet) <= skb->len)
		*run_id = esp_wire_le32_to_cpu(
			((const struct raw_tp_packet *)(skb->data + offset))->run_id);
	return true;
}

/* The producer owns the wire sequence; only the checksum is (re)computed. */
static void esp_spi_raw_tx_checksum(struct esp_spi_context *context,
				    struct sk_buff *skb)
{
	struct esp_payload_header *hdr = (void *)skb->data;

	if (!(context->adapter->capabilities & ESP_CHECKSUM_ENABLED))
		return;
	hdr->checksum = 0;
	hdr->checksum = esp_wire_cpu_to_le16(compute_checksum(skb->data,
			esp_wire_le16_to_cpu(hdr->len) +
			esp_wire_le16_to_cpu(hdr->offset)));
}
#endif

/* Unlink the next low-priority frame if it can follow at offset at. */
static struct sk_buff *esp_spi_pack_next(struct esp_spi_context *context,
					 u32 at, u32 limit, u32 raw_count,
					 u32 raw_run_id, bool *raw, u32 *run_id)
{
	struct sk_buff_head *q = &context->tx_q[PRIO_Q_LOW];
	struct sk_buff *skb;

	*raw = false;
	spin_lock_bh(&q->lock);
	skb = skb_peek(q);
	if (skb && (skb->len < sizeof(struct esp_payload_header) ||
		    at + skb->len > limit ||
		    !esp_spi_pack_type(((struct esp_payload_header *)skb->data)->if_type)))
		skb = NULL;
#if TEST_RAW_TP
	if (skb) {
		*raw = esp_spi_raw_tx_frame(context, skb, run_id);
		/* A frame of another run waits for the next transaction. */
		if (*raw && raw_count && *run_id != raw_run_id)
			skb = NULL;
	}
#endif
	if (skb)
		__skb_unlink(skb, q);
	spin_unlock_bh(&q->lock);
	return skb;
}

/*
 * Copy queued data frames after the first (pos bytes in tx_buf) while they
 * fit in limit bytes, keeping them on packed until the transfer is over.
 * Returns the end of the last frame.
 */
static u32 esp_spi_pack_tx(struct esp_spi_context *context,
			   struct sk_buff_head *packed, u32 pos, u32 limit,
			   u32 *raw_count, u32 *raw_run_id)
{
	struct sk_buff *skb;
	u32 at, run_id = 0;
	bool raw;

	while ((at = ALIGN(pos, 4)) + sizeof(struct esp_payload_header) <= limit &&
	       (skb = esp_spi_pack_next(context, at, limit, *raw_count,
					*raw_run_id, &raw, &run_id))) {
		struct esp_payload_header *hdr = (void *)skb->data;

		if (atomic_read(&context->tx_pending))
			atomic_dec(&context->tx_pending);
		/* The pending count is shared between the interfaces of this adapter. */
		if ((hdr->if_type == ESP_STA_IF || hdr->if_type == ESP_AP_IF) &&
		    atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
			esp_tx_resume_all(context->adapter);
#if TEST_RAW_TP
		if (raw) {
			esp_spi_raw_tx_checksum(context, skb);
			if (!(*raw_count)++)
				*raw_run_id = run_id;
		}
		if ((esp_spi_raw_tp_mode(context) & ESP_TEST_RAW_TP_HOST_TO_ESP) &&
		    atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
			esp_raw_tp_queue_resume(context->adapter);
#endif
		memset(context->tx_buf + pos, 0, at - pos);
		esp_tx_copy_frame(context->adapter, context->tx_buf + at, skb);
		pos = at + skb->len;
		__skb_queue_tail(packed, skb);
	}
	return pos;
}

/* tx_buf is reused: end the frames with a zero header where one fits. */
static void esp_spi_pack_end(struct esp_spi_context *context, u32 end, u32 limit)
{
	u32 stop = min_t(u32, ALIGN(end, 4) + sizeof(struct esp_payload_header), limit);

	if (stop > end)
		memset(context->tx_buf + end, 0, stop - end);
}

static void esp_spi_free_packed(struct sk_buff_head *packed)
{
	struct sk_buff *skb;

	while ((skb = __skb_dequeue(packed)))
		dev_kfree_skb(skb);
}

/* The firmware's mark after its last frame; takes over the limit it sets. */
static bool esp_spi_rx_end(struct esp_spi_context *context, const void *at)
{
	const struct esp_spi_pack_end *end = at;
	u16 next = esp_wire_le16_to_cpu(end->next_len);

	BUILD_BUG_ON(sizeof(*end) != sizeof(struct esp_payload_header));
	if (end->magic != ESP_SPI_PACK_END_MAGIC)
		return false;
	if (next >= sizeof(*end) &&
	    (u16)~next == esp_wire_le16_to_cpu(end->next_len_inv))
		context->rx_len = ALIGN(next, 4);
	return true;
}

/* Whether rx_idle holds an idle transaction; it has nothing but the limit. */
static bool esp_spi_rx_idle(struct esp_spi_context *context, u32 xfer_len)
{
	const struct esp_payload_header *hdr = (const void *)context->rx_idle;

	if (!spi_is_dummy_rx(hdr))
		return false;
	if (xfer_len >= sizeof(*hdr) + sizeof(struct esp_spi_pack_end))
		esp_spi_rx_end(context, hdr + 1);
	return true;
}

/* What an idle slot carries: its header, then the firmware's end marker. */
#define ESP_SPI_IDLE_SLOT_LEN \
	(sizeof(struct esp_payload_header) + sizeof(struct esp_spi_pack_end))

/*
 * The slot was not idle after all. The frames clocked whole are still taken
 * (see esp_spi_rx_packed()); one cut short the firmware drops and stops
 * packing, or sends again. Set packing up again, as after a boot, and wake
 * the worker for it: the next slot may already be armed and idle.
 */
static void esp_spi_idle_slot_wrong(struct esp_spi_context *context)
{
	esp_adapter_warn(context->adapter,
			 "SPI slot announced idle carried a frame; renegotiating packing\n");
	WRITE_ONCE(context->xfer_len, SPI_BUF_SIZE);
	atomic_set(&context->pack_state, ESP_SPI_PACK_WANT);
	esp_spi_kick(context);
}

/*
 * A packed transaction landed in rx_idle: copy each frame into its own skb
 * and pass it to process_rx_buf(), which validates it as before. A header
 * whose span does not fit goes over whole so process_rx_buf() rejects it,
 * unless whole: then the transaction was clocked as an idle slot, which cut
 * the frame short, and it stops there.
 */
static void esp_spi_rx_packed(struct esp_spi_context *context, u32 xfer_len,
			      bool whole)
{
	const u8 *buf = context->rx_idle;
	bool more = true;
	u32 pos = 0;

	if (esp_spi_rx_idle(context, xfer_len))
		return;

	while (pos + sizeof(struct esp_payload_header) <= xfer_len) {
		const struct esp_payload_header *hdr = (const void *)(buf + pos);
		u32 len = esp_wire_le16_to_cpu(hdr->len);
		u32 span = len + esp_wire_le16_to_cpu(hdr->offset);
		struct sk_buff *skb;

		if (pos && (esp_spi_rx_end(context, hdr) || !more ||
			    !memchr_inv(hdr, 0, sizeof(*hdr))))
			break;
		more = esp_spi_pack_type(hdr->if_type);
		if (!len || span > xfer_len - pos) {
			if (whole)
				break;
			span = xfer_len - pos;
		}
		skb = esp_spi_alloc_skb(span);
		if (!skb) {
			/* As in esp_spi_idle_rx_skb(), for every frame left. */
			esp_err("Failed to alloc SPI RX skb; frames lost, resetting firmware\n");
			esp_restart_firmware(context->adapter);
			return;
		}
		/* One pass: copy, and sum a Wi-Fi data frame for the checks
		 * process_rx_packet() and the stack would otherwise repeat. */
		esp_rx_copy_frame(context->adapter, skb, hdr, span);
		if (process_rx_buf(context, skb, true)) {
			dev_kfree_skb(skb);
			break;
		}
		pos = ALIGN(pos + span, 4);
	}
}

/*
 * A transfer in one direction needs no buffer for the other one. Lend one to
 * a controller with DMA, which moves it for free: some end a send-only
 * transfer by polling. Without DMA the CPU would copy it for nothing.
 */
static bool esp_spi_lend_idle_buf(struct esp_spi_context *context)
{
	return ESP_FD_CONTROLLER(context->esp_spi_dev)->can_dma;
}

/* One transaction, if a slot is free and there is anything to transfer. */
static void esp_spi_transact(struct esp_spi_context *context)
{
	struct spi_transfer trans;
	struct sk_buff *rx_skb = NULL, *src_skb = NULL;
	struct esp_payload_header *payload_header = NULL;
	struct sk_buff_head packed;
	u8 *rx_buf = NULL;
	int ret = 0;
	bool trans_ready, rx_pending;
	u32 handshake_generation_before;
	bool raw_tx = false;
	u32 raw_run_id = 0;
	u32 raw_count = 0;
	u32 copy_len = 0;
	u32 xfer_len = SPI_BUF_SIZE;
	int pack;
	bool tx_only;
	bool send_cfg = false;
	u8 cmd_code = 0;
	u16 cmd_seq = 0;
	bool is_cmd = false;
	bool is_stateful_pkt = false;
	bool has_tx = false;
	bool idle_slot;

	if (!spi_accepting_work(context))
		return;
	handshake_generation_before = (u32)atomic_read(&context->handshake_generation);
	ret = esp_spi_gpio_asserted(context->handshake_gpio,
				    "handshake", &trans_ready);
	if (ret) {
		esp_spi_pause_for_transport_recovery(context->adapter);
		return;
	}
	ret = esp_spi_gpio_asserted(context->data_ready_gpio,
				    "data-ready", &rx_pending);
	if (ret) {
		esp_spi_pause_for_transport_recovery(context->adapter);
		return;
	}
	/* Producer and DATA_READY kicks can observe a stale asserted level. */
	if (!esp_spi_next_slot_ready(trans_ready, context->consumed_handshake_generation,
				     handshake_generation_before))
		return;

	pack = atomic_read(&context->pack_state);
	if (pack == ESP_SPI_PACK_ON)
		xfer_len = READ_ONCE(context->xfer_len);
	/* DATA_READY rose after the firmware armed an idle slot. */
	idle_slot = pack == ESP_SPI_PACK_ON && rx_pending &&
		    READ_ONCE(context->idle_slot_generation) ==
		    handshake_generation_before;

	if (READ_ONCE(context->data_path) &&
	    atomic_read(&context->adapter->state) >= ESP_CONTEXT_READY) {
		send_cfg = pack == ESP_SPI_PACK_WANT;
		has_tx = send_cfg ||
			 !skb_queue_empty(&context->tx_q[PRIO_Q_HIGH]) ||
			 !skb_queue_empty(&context->tx_q[PRIO_Q_MID]) ||
			 !skb_queue_empty(&context->tx_q[PRIO_Q_LOW]);
	}

	if (!rx_pending && !has_tx)
		return;

	/* Only advertised RX needs an skb up front; see esp_spi_idle_rx_skb().
	 * A packed transaction always lands in rx_idle; see esp_spi_rx_packed(). */
	if (rx_pending && pack != ESP_SPI_PACK_ON) {
		rx_skb = esp_spi_alloc_skb(SPI_BUF_SIZE);
		if (!rx_skb) {
			esp_err("Failed to alloc SPI RX skb; pausing for transport recovery\n");
			esp_spi_pause_for_transport_recovery(context->adapter);
			return;
		}
	}

	__skb_queue_head_init(&packed);
	/* The config frame takes this transaction; queued frames wait. */
	if (!send_cfg && READ_ONCE(context->data_path) &&
	    atomic_read(&context->adapter->state) >= ESP_CONTEXT_READY) {
		src_skb = esp_priority_dequeue(context->tx_q);
		if (src_skb) {
			if (atomic_read(&context->tx_pending))
				atomic_dec(&context->tx_pending);
			/* Purge/recovery may leave a partially formed skb at the
			 * dequeue boundary. Preserve advertised RX even if the
			 * outgoing frame must be discarded. */
			if (unlikely(src_skb->len < sizeof(*payload_header))) {
				esp_err("Discard undersized queued SPI TX skb len=%u\n",
					src_skb->len);
				dev_kfree_skb(src_skb);
				src_skb = NULL;
			}
		}
		if (src_skb) {
			payload_header = (struct esp_payload_header *)src_skb->data;
			/* The pending count is shared between the interfaces of this adapter. */
			if (atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
				esp_tx_resume_all(context->adapter);
#if TEST_RAW_TP
			if ((esp_spi_raw_tp_mode(context) & ESP_TEST_RAW_TP_HOST_TO_ESP) &&
			    atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
				esp_raw_tp_queue_resume(context->adapter);
#endif
		}
	}

	if (!rx_pending && !src_skb && !send_cfg)
		return;

	memset(&trans, 0, sizeof(trans));
	esp_spi_sync_clock(context);
	trans.speed_hz = READ_ONCE(context->esp_spi_dev->max_speed_hz);

	if (send_cfg) {
		esp_spi_pack_config_frame(context);
		trans.tx_buf = context->tx_buf;
	} else if (src_skb) {
		copy_len = min_t(u32, src_skb->len, xfer_len);
		payload_header = (struct esp_payload_header *)src_skb->data;
		is_cmd = esp_tx_get_cmd_info(src_skb, &cmd_code, &cmd_seq);
		is_stateful_pkt = esp_tx_is_stateful_packet(src_skb);
#if TEST_RAW_TP
		if (esp_spi_raw_tx_frame(context, src_skb, &raw_run_id)) {
			esp_spi_raw_tx_checksum(context, src_skb);
			raw_count = 1;
		}
#endif
		/* The slave reads header len + offset bytes; the tail is not
		 * cleared, except for the zero header that ends packed frames. */
		if (likely(src_skb->len <= xfer_len))
			esp_tx_copy_frame(context->adapter, context->tx_buf, src_skb);
		else
			WARN_ON_ONCE(skb_copy_bits(src_skb, 0, context->tx_buf,
						   copy_len));
		if (pack == ESP_SPI_PACK_ON) {
			if (esp_spi_pack_type(payload_header->if_type))
				copy_len = esp_spi_pack_tx(context, &packed, copy_len,
							   xfer_len, &raw_count,
							   &raw_run_id);
			esp_spi_pack_end(context, copy_len, xfer_len);
		}
		raw_tx = raw_count;
		/* Retain source skb ownership through the synchronous transfer.
		 * In particular, the RCP skb destructor must not return its
		 * userspace TX credit before the physical SPI handoff ends. */

		trans.tx_buf = context->tx_buf;
		esp_hex_dump_verbose("tx: ", trans.tx_buf, 32);
	} else if (esp_spi_lend_idle_buf(context)) {
		trans.tx_buf = context->tx_idle;
	}

	/*
	 * With packing, clock what we send or what the firmware may have for
	 * us, whichever is longer. With DATA_READY low it has nothing; an idle
	 * slot has only its header and the size it announces for the next one.
	 */
	tx_only = pack == ESP_SPI_PACK_ON && !rx_pending;
	if (pack == ESP_SPI_PACK_ON)
		xfer_len = min_t(u32, xfer_len,
				 max_t(u32, ALIGN(copy_len, 4),
				       tx_only ? 0 : idle_slot ?
				       ESP_SPI_IDLE_SLOT_LEN : context->rx_len));

	/* The controller writes all of rx_buf on success. */
	if (!tx_only || esp_spi_lend_idle_buf(context))
		rx_buf = rx_skb ? skb_put(rx_skb, SPI_BUF_SIZE) : context->rx_idle;
	trans.rx_buf = rx_buf;
	trans.len = xfer_len;

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3, 15, 0))
	if (READ_ONCE(context->cs_change))
		trans.cs_change = 1;
#endif

	/*
	 * A reset/recovery request may arrive after this worker dequeues TX but
	 * before the controller transfer starts. Never send another packet once
	 * that gate has closed.
	 */
	if (!spi_accepting_work(context)) {
#if TEST_RAW_TP
		if (raw_tx)
			esp_raw_tp_tx_failed_run(context->adapter, raw_run_id, raw_count);
#endif
		/*
		 * The skb has already been consumed from the host queue. Commands
		 * can be failed explicitly; HCI ownership is commit-ambiguous and
		 * must quarantine the firmware incarnation rather than disappear
		 * across the reset boundary.
		 */
		spi_notify_tx_lost(context, is_cmd, is_stateful_pkt, cmd_code, cmd_seq,
				   -ESHUTDOWN, false);
		if (src_skb)
			dev_kfree_skb(src_skb);
		esp_spi_free_packed(&packed);
		dev_kfree_skb(rx_skb);
		return;
	}

	/* Only the holder of xfer_lock consumes the handshake credit. */
	WRITE_ONCE(context->consumed_handshake_generation, handshake_generation_before);
	/* The full size, unless this transaction tells us less. */
	context->rx_len = SPI_MAX_BUF_SIZE;
	ret = spi_sync_transfer(context->esp_spi_dev, &trans, 1);
	if (ret) {
#if TEST_RAW_TP
		if (raw_tx)
			esp_raw_tp_tx_failed_run(context->adapter, raw_run_id, raw_count);
#endif
		esp_err("SPI Transaction failed: %d", ret);
		spi_notify_tx_lost(context, is_cmd, is_stateful_pkt, cmd_code, cmd_seq, ret, true);
		if (src_skb)
			dev_kfree_skb(src_skb);
		esp_spi_free_packed(&packed);
		dev_kfree_skb(rx_skb);
	} else {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0)
		if (context->logged_request_hz != trans.speed_hz ||
		    context->logged_effective_hz != trans.effective_speed_hz) {
			context->logged_request_hz = trans.speed_hz;
			context->logged_effective_hz = trans.effective_speed_hz;
			esp_adapter_info(context->adapter, "SPI controller SCLK: requested=%uHz effective=%uHz\n",
				 trans.speed_hz, trans.effective_speed_hz);
		}
#endif
		/* Before this transaction's RX: a boot event in it resets packing. */
		if (send_cfg)
			esp_spi_pack_started(context);
#if TEST_RAW_TP
		if (raw_tx)
			esp_raw_tp_tx_complete(context->adapter, raw_run_id, raw_count);
#endif
		if (tx_only) {
			/* An idle slot, seen only if the controller got a buffer. */
			if (rx_buf)
				esp_spi_rx_idle(context, xfer_len);
		} else if (idle_slot) {
			if (!esp_spi_rx_idle(context, xfer_len)) {
				/* First: a boot event in it resets packing. */
				esp_spi_idle_slot_wrong(context);
				esp_spi_rx_packed(context, xfer_len, true);
			}
		} else if (pack == ESP_SPI_PACK_ON) {
			esp_spi_rx_packed(context, xfer_len, false);
		} else {
			if (!rx_skb)
				rx_skb = esp_spi_idle_rx_skb(context);
			if (rx_skb && process_rx_buf(context, rx_skb, rx_pending))
				dev_kfree_skb(rx_skb);
		}
		if (src_skb)
			dev_kfree_skb(src_skb);
		esp_spi_free_packed(&packed);
		esp_spi_requeue_if_pending(context, handshake_generation_before);
	}
}

static void esp_spi_work(struct kthread_work *work)
{
	struct esp_spi_context *context =
		container_of(work, struct esp_spi_context, spi_work);

	mutex_lock(&context->xfer_lock);
	esp_spi_transact(context);
	mutex_unlock(&context->xfer_lock);
}

static void esp_spi_tx_work(struct work_struct *work)
{
	struct esp_spi_context *context =
		container_of(work, struct esp_spi_context, tx_work);

	mutex_lock(&context->xfer_lock);
	esp_spi_transact(context);
	mutex_unlock(&context->xfer_lock);
}

/* The thread that runs spi_work and reset_work, in the order queued. */
static struct kthread_worker *esp_spi_create_worker(int id)
{
	struct kthread_worker *worker;

	worker = kthread_create_worker(0, "esp_spi%d", id);
	if (IS_ERR(worker))
		return NULL;
	set_user_nice(worker->task, clamp(READ_ONCE(spi_worker_nice),
					  MIN_NICE, MAX_NICE));
	/* Newer kernels create the worker asleep. */
	wake_up_process(worker->task);
	return worker;
}

static void spi_release_reset_gpio(void *data)
{
	struct esp_spi_context *context = data;

	if (!context)
		return;

	mutex_lock(&context->reset_lock);
	esp_spi_release_reset_gpio(&context->reset_gpio, &context->reset_gpio_driven);
	mutex_unlock(&context->reset_lock);
}

/* Probe rollback and physical removal share the published binding lifetime.
 * Only a deliberate remove requests a fresh firmware session for the next bind.
 */
static void esp_spi_release_published_context(struct esp_spi_context *context,
					      bool reset_peer)
{
	struct esp_adapter *adapter = context->adapter;
	struct spi_device *spi = context->binding_spi;

	esp_mark_transport_removing(adapter);
	esp_stop_adapter_control_work(adapter);
	WRITE_ONCE(context->data_path, CLOSE_DATAPATH);
	kthread_cancel_work_sync(&context->reset_work);
	WRITE_ONCE(context->reset_attempt_id, 0);
	esp_spi_release_irqs(context, spi);
	esp_spi_cancel_work(context);
	esp_spi_purge_queues(context);
	esp_drain_adapter_work(adapter);
	esp_remove_card(adapter, false);

	if (reset_peer) {
		mutex_lock(&context->reset_lock);
		if (context->reset_gpio && adapter &&
		    !test_bit(ESP_DUPLICATE_IDENTITY, &adapter->state_flags))
			esp_spi_pulse_reset_gpio_locked(context, SPI_REMOVE_RESET_SETTLE_MS,
						      "remove");
		mutex_unlock(&context->reset_lock);
	}
	spi_release_reset_gpio(context);
	esp_spi_restore_config(spi, context->original_speed_hz,
			       context->original_mode, context->original_bits_per_word,
			       context->spi_setup_attempted);
	context->esp_spi_dev = NULL;
	spi_set_drvdata(spi, NULL);
	esp_spi_release_context(context);
}

int esp_spi_duplex_probe(struct spi_device *spi)
{
	struct esp_spi_context *context;
	u8 q;
	u32 requested_hz;
	u32 dt_max_hz = 0;
	u32 max_mhz;
	int status;

	if (!spi)
		return -ENODEV;
	context = kzalloc(sizeof(*context), GFP_KERNEL);
	if (!context)
		return -ENOMEM;
	INIT_LIST_HEAD(&context->binding_node);
	/*
	 * kmalloc memory is DMA-safe. tx_buf starts zeroed, so its tail only
	 * ever holds bytes of earlier outgoing frames.
	 */
	context->tx_buf = kzalloc(SPI_MAX_BUF_SIZE, GFP_KERNEL);
	context->tx_idle = kzalloc(SPI_MAX_BUF_SIZE, GFP_KERNEL);
	context->rx_idle = kmalloc(SPI_MAX_BUF_SIZE, GFP_KERNEL);
	esp_spi_pack_reset(context);
	if (!context->tx_buf || !context->tx_idle || !context->rx_idle) {
		kfree(context->tx_buf);
		kfree(context->tx_idle);
		kfree(context->rx_idle);
		kfree(context);
		return -ENOMEM;
	}
	context->esp_spi_dev = spi;
	context->binding_spi = spi;
	status = esp_spi_claim_binding(context);
	if (status)
		goto fail_binding;
	context->requested_clk_mhz = READ_ONCE(spi_default_clk_mhz);
	context->spi_clk_mhz = context->requested_clk_mhz ?
		context->requested_clk_mhz : SPI_INITIAL_CLK_MHZ;
	mutex_init(&context->reset_lock);
	mutex_init(&context->xfer_lock);
	atomic_set(&context->tx_pending, 0);
	atomic_set(&context->reboot_cmd_seq, 0);
	atomic_set(&context->handshake_generation, 0);
	kthread_init_work(&context->spi_work, esp_spi_work);
	kthread_init_work(&context->reset_work, esp_spi_reset_work);
	INIT_WORK(&context->tx_work, esp_spi_tx_work);
	for (q = 0; q < MAX_PRIORITY_QUEUES; q++) {
		skb_queue_head_init(&context->tx_q[q]);
		skb_queue_head_init(&context->rx_q[q]);
	}
	context->spi_worker = esp_spi_create_worker(context->adapter->instance_id);
	context->tx_workqueue = alloc_workqueue("ESP_SPI_TX_%d",
					WQ_MEM_RECLAIM, 0,
					context->adapter->instance_id);
	if (!context->spi_worker || !context->tx_workqueue) {
		status = -ENOMEM;
		goto fail_binding;
	}
	/* Publish the complete binding before any recovery/event callback can
	 * acquire if_context. The acquire load observes both bus and if_ops. */
	/* esp_spi_transact() copies every frame into tx_buf with
	 * esp_tx_copy_frame(): no alignment copy, checksums on the way. */
	WRITE_ONCE(context->adapter->tx_caps,
		   ESP_IF_TX_CAP_INPLACE_UNALIGNED | ESP_IF_TX_CAP_COPY_CSUM);
	esp_publish_transport(context->adapter, ESP_IF_TYPE_SPI, &if_ops, context);
	spi_set_drvdata(spi, context);
	context->original_speed_hz = spi->max_speed_hz;
	context->original_mode = spi->mode;
	context->original_bits_per_word = spi->bits_per_word;

	/*
	 * A previous unbind leaves the persistent adapter quarantined. Keep that
	 * state until all DT/controller/GPIO/IRQ resources have been validated.
	 * A failed or deferred probe must never publish a half-bound transport.
	 *
	 * spi->max_speed_hz is mutable driver state: we lower it to the current
	 * transfer speed below. Never reuse that field as the firmware/DT safety
	 * cap on a later deferred-probe retry. Re-read the immutable property on
	 * every probe instead.
	 */
	status = device_property_read_u32(&spi->dev, "spi-max-frequency",
					  &dt_max_hz);
	if (status || !dt_max_hz) {
		esp_err("Device Tree must provide spi-max-frequency\n");
		status = status ? status : -EINVAL;
		goto err_clear_dev;
	}

	if (dt_max_hz > (u32)SPI_MAX_CLK_MHZ * NUMBER_1M)
		esp_warn("Device Tree SPI cap %u Hz exceeds protocol maximum %u MHz; limiting it\n",
			 dt_max_hz, SPI_MAX_CLK_MHZ);
	context->spi_max_hz = eh_spi_clock_cap(dt_max_hz,
				       (u32)SPI_MAX_CLK_MHZ * NUMBER_1M,
				       ESP_FD_CONTROLLER(spi)->max_speed_hz);
	max_mhz = context->spi_max_hz / NUMBER_1M;
	if (!max_mhz) {
		esp_err("spi-max-frequency is below 1 MHz\n");
		status = -EINVAL;
		goto err_clear_dev;
	}

	/* An explicit host clock request caps the session. Zero selects
	 * firmware negotiation, with the legacy fallback for a missing TLV.
	 * Keep DT/controller limits in Hz, without truncating board ceilings.
	 */
	requested_hz = (u32)context->requested_clk_mhz * NUMBER_1M;
	if (context->requested_clk_mhz &&
	    requested_hz > context->spi_max_hz)
		esp_warn("Requested SPI clock %u MHz exceeds board/controller cap %u Hz\n",
			 context->requested_clk_mhz, context->spi_max_hz);
	/* Clock the pending boot event at 1 MHz regardless of the requested
	 * steady-state rate. The validated boot TLV triggers negotiation. */
	context->spi_clk_mhz = SPI_BOOTSTRAP_CLK_MHZ;

	if (device_property_read_bool(&spi->dev, "spi-cs-high")) {
		/*
		 * The ESP wire protocol and shipped boards use active-low CS.
		 * Reject an explicit firmware request for active-high CS. Do not
		 * infer physical polarity from SPI_CS_HIGH itself: the SPI core may
		 * set that bit internally for GPIO-backed chip selects while
		 * gpiolib performs the electrical inversion.
		 */
		esp_err("Device Tree property spi-cs-high is not supported\n");
		status = -EINVAL;
		goto err_clear_dev;
	}

	if (spi->mode & ~(SPI_CPHA | SPI_CPOL | SPI_CS_HIGH)) {
		/*
		 * CPOL/CPHA plus core-managed SPI_CS_HIGH are the only mode bits
		 * accepted by this full-duplex single-lane protocol. This rejects
		 * 3-wire, LSB-first, loopback, dual/quad/octal and NO_TX/NO_RX
		 * semantics without maintaining a version-specific deny-list.
		 */
		esp_err("Unsupported SPI mode flags 0x%x\n", spi->mode);
		status = -EINVAL;
		goto err_clear_dev;
	}

	/*
	 * Keep SPI_CPOL/SPI_CPHA exactly as parsed by the SPI core from Device
	 * Tree. Board timing belongs in firmware description, not static C data.
	 */
	spi->max_speed_hz = (u32)context->spi_clk_mhz * NUMBER_1M;
	spi->bits_per_word = 8;

	context->spi_setup_attempted = true;
	status = spi_setup(spi);
	if (status) {
		esp_err("Failed to setup SPI device: %d\n", status);
		goto err_clear_dev;
	}
	context->setup_hz = spi->max_speed_hz;
	if (spi->mode & ~(SPI_CPHA | SPI_CPOL | SPI_CS_HIGH)) {
		esp_err("SPI controller restored unsupported mode flags 0x%x after setup\n",
			spi->mode);
		status = -EINVAL;
		goto err_clear_dev;
	}

	esp_info("Config - SPI clock[%uMHz] mode[%u] max[%uHz]\n",
		 context->spi_clk_mhz, spi->mode, context->spi_max_hz);

	/* EN is optional: an already-running ESP can publish its boot event
	 * without ever being reset. Only reset if the bounded boot probe fails. */
	context->reset_gpio =
		devm_gpiod_get_optional(&spi->dev, "reset", GPIOD_IN);
	if (IS_ERR(context->reset_gpio)) {
		status = PTR_ERR(context->reset_gpio);
		context->reset_gpio = NULL;
		esp_err("Failed to get reset GPIO: %d\n", status);
		goto err_clear_dev;
	}
	context->handshake_gpio =
		devm_gpiod_get(&spi->dev, "handshake", GPIOD_IN);
	if (IS_ERR(context->handshake_gpio)) {
		status = PTR_ERR(context->handshake_gpio);
		context->handshake_gpio = NULL;
		esp_err("Failed to get handshake GPIO: %d\n", status);
		goto err_clear_dev;
	}

	context->data_ready_gpio =
		devm_gpiod_get(&spi->dev, "data-ready", GPIOD_IN);
	if (IS_ERR(context->data_ready_gpio)) {
		status = PTR_ERR(context->data_ready_gpio);
		context->data_ready_gpio = NULL;
		esp_err("Failed to get data-ready GPIO: %d\n", status);
		goto err_clear_dev;
	}

	context->handshake_irq = gpiod_to_irq(context->handshake_gpio);
	if (context->handshake_irq < 0) {
		status = context->handshake_irq;
		esp_err("Failed to map handshake GPIO to IRQ: %d\n", status);
		goto err_clear_dev;
	}
	/* Admit one initial assertion that may precede IRQ registration. */
	context->consumed_handshake_generation =
		(u32)atomic_read(&context->handshake_generation) - 1U;
	/* No edge seen yet: no slot is known to be idle. */
	context->idle_slot_generation = context->consumed_handshake_generation;
	status = devm_request_irq(&spi->dev, context->handshake_irq,
				  spi_interrupt_handler,
				  esp_spi_gpio_irq_flags(context->handshake_gpio),
				  "ESP_SPI_HANDSHAKE", spi);
	if (status) {
		esp_err("Failed to request handshake IRQ: %d\n", status);
		goto err_clear_dev;
	}
	set_bit(ESP_SPI_GPIO_HS_IRQ_DONE, &context->spi_flags);

	context->data_ready_irq = gpiod_to_irq(context->data_ready_gpio);
	if (context->data_ready_irq < 0) {
		status = context->data_ready_irq;
		esp_err("Failed to map data-ready GPIO to IRQ: %d\n", status);
		goto err_clear_dev;
	}
	status = devm_request_irq(&spi->dev, context->data_ready_irq,
				  spi_data_ready_interrupt_handler,
				  esp_spi_gpio_irq_flags(context->data_ready_gpio),
				  "ESP_SPI_DATA_READY", spi);
	if (status) {
		esp_err("Failed to request data-ready IRQ: %d\n", status);
		goto err_clear_dev;
	}
	set_bit(ESP_SPI_GPIO_DR_IRQ_DONE, &context->spi_flags);

	/*
	 * Do not reset during probe: firmware may already have a valid boot
	 * event queued on the data-ready line. Probe it first at 1 MHz; the
	 * common watchdog requests hardware reset only if no boot event arrives.
	 * A reset GPIO, when described in DT, remains available for that path.
	 */
	clear_bit(ESP_TRANSPORT_REMOVING, &context->adapter->state_flags);
	clear_bit(ESP_CLEANUP_IN_PROGRESS, &context->adapter->state_flags);
	esp_info("SPI boot event probe at %u MHz (DT reset %s)\n",
		 SPI_BOOTSTRAP_CLK_MHZ,
		 context->reset_gpio ? "available" : "absent");

	/* Initial probe alone may rescue a queued BOOT instead of resetting. */
	set_bit(ESP_SPI_BOOT_RESCUE, &context->spi_flags);
	clear_bit(ESP_INIT_DONE, &context->adapter->state_flags);
	clear_bit(ESP_FW_RECOVERY_PENDING, &context->adapter->state_flags);
	clear_bit(ESP_FW_RESET_EXPECTED, &context->adapter->state_flags);
	clear_bit(ESP_FW_RESTART_NEEDED, &context->adapter->state_flags);
	context->adapter->dev = &spi->dev;
	status = esp_register_device_identity(context->adapter);
	if (status) {
		dev_err(&spi->dev,
			"Unable to publish mandatory Hosted sysfs identity: %d\n",
			status);
		goto err_clear_dev;
	}
	atomic_set(&context->adapter->state, ESP_CONTEXT_RX_READY);
	open_data_path(context);
	esp_spi_kick(context);
	esp_arm_fw_recovery_work(context->adapter, ESP_FW_RECOVERY_WATCHDOG_MS, false);
	esp_binding_probe_complete(context->adapter);
	return 0;

err_clear_dev:
	esp_spi_release_published_context(context, false);
	return status;

fail_binding:
	esp_spi_release_context(context);
	return status;
}

void esp_spi_duplex_remove(struct spi_device *spi)
{
	struct esp_spi_context *context = spi_get_drvdata(spi);

	if (!context)
		return;
	esp_prepare_adapter_for_remove(context->adapter);
	esp_spi_release_published_context(context, true);
}

static void adjust_spi_clock(struct esp_spi_context *context,
			      u8 spi_clk_mhz)
{
	u32 requested, effective;

	if (!spi_clk_mhz || !context->esp_spi_dev)
		return;

	requested = (u32)spi_clk_mhz * NUMBER_1M;
	effective = eh_spi_clock_cap(requested, context->spi_max_hz, 0);
	if (effective != requested)
		esp_adapter_info(context->adapter,
			"SPI runtime clock: requested=%uHz board/controller cap=%uHz\n",
			requested, effective);
	/* Store the exact Hz rate used by SPI transfers. The MHz field is
	 * only for diagnostics and the legacy boot-safe state.
	 */
	WRITE_ONCE(context->spi_clk_mhz, effective / NUMBER_1M);
	WRITE_ONCE(context->esp_spi_dev->max_speed_hz, effective);
}

static int esp_spi_adjust_clock(struct esp_adapter *adapter, u8 spi_clk_mhz)
{
	struct esp_spi_context *context;

	context = esp_spi_adapter_context(adapter);
	if (!context)
		return -ENODEV;

	/* Internal zero means the optional BOOT clock TLV was absent. Restore the
	 * historical initial host rate instead of leaving recovery/bootstrap at
	 * 1 MHz forever. A real firmware TLV of zero is rejected by main.c. */
	spi_clk_mhz = min_t(u32, SPI_MAX_CLK_MHZ,
		eh_spi_runtime_clock(context->requested_clk_mhz, spi_clk_mhz,
				     SPI_INITIAL_CLK_MHZ));
	adjust_spi_clock(context, spi_clk_mhz);
	return 0;
}

void esp_spi_duplex_set_default_clock(u32 speed)
{
	if (speed > SPI_MAX_CLK_MHZ) {
		esp_warn("Requested SPI clock %u MHz exceeds protocol maximum %u MHz; capping\n",
			 speed, SPI_MAX_CLK_MHZ);
		speed = SPI_MAX_CLK_MHZ;
	}
	WRITE_ONCE(spi_default_clk_mhz, speed);
}
