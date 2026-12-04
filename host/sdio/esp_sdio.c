// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#include "utils.h"
#include <linux/mutex.h>
#include <linux/mmc/sdio.h>
#include <linux/mmc/sdio_func.h>
#include <linux/mmc/sdio_ids.h>
#include <linux/mmc/card.h>
#include <linux/mmc/host.h>
#include <linux/module.h>
#include <linux/err.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/workqueue.h>
#include "esp_if.h"
#include "esp_transport_tx.h"
#include "esp_transport_backend.h"
#include "esp_sdio_api.h"
#include "esp_bt_api.h"
#include "esp_rcp_api.h"
#include "esp_cmd.h"
#include "esp_api.h"
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/math64.h>
#include "esp_stats.h"
#include "esp_utils.h"
#include "esp_kernel_port.h"
#include "esp_host_wire_bounds.h"
#include "esp_transport_buf.h"

#define MAX_WRITE_RETRIES       2000
#define TX_MAX_PENDING_COUNT    1000
#define TX_RESUME_THRESHOLD     (TX_MAX_PENDING_COUNT/5)
#define ESP_SDIO_ALIGN_4(len)   (((len) + 3) & ~3)
#define ESP_SDIO_TX_STALL_WARN_MS 5000
/* Firmware must not leave one device's TX worker credit-starved forever. */
#define ESP_SDIO_TX_STALL_RECOVERY_MS 30000
#define ESP_SDIO_PKT_LEN_ZERO_RETRIES 20
#define ESP_SDIO_PKT_LEN_RETRY_MIN_US  20
#define ESP_SDIO_PKT_LEN_RETRY_MAX_US  50
#define ESP_SDIO_PKT_LEN_DELAYED_RETRIES 32
#define ESP_SDIO_PROBE_IO_RETRIES         3
#define ESP_SDIO_MAX_CLK_MHZ             50U
#define ESP_SDIO_REBOOT_SETTLE_MS          250U
#define ESP_SDIO_REBOOT_READY_RETRY_MS      50U
#define ESP_SDIO_REBOOT_ENABLE_ATTEMPT_MS  500U
#define ESP_SDIO_REBOOT_READY_TIMEOUT_MS   3000U
#define ESP_SDIO_FULL_CHIP_RESET_PROP "espressif,full-chip-reset"

#define CHECK_SDIO_RW_ERROR(ret) do {                                     \
	if (ret)                                                            \
		esp_err("ESP_SDIO_CMD53_ERROR: ret=%d line=%d\n",          \
			(ret), __LINE__);                                      \
} while (0);

/* Bulk CMD53 buffers are ordinary page-backed kernel memory. The MMC host
 * owns DMA mapping and must apply its DMA mask/IOMMU/SWIOTLB/cache rules.
 * Keep the buffers page-aligned and private to this transport, but do not
 * impose an architecture DMA zone globally; host-specific low-memory quirks
 * belong behind evidence-based controller/platform quirks. */
#define ESP_SDIO_BULK_GFP GFP_KERNEL

static inline unsigned int esp_sdio_reg_addr(u32 reg)
{
	return reg & ESP_ADDRESS_MASK;
}

/* Per-function physical state, initially admitted one at a time. */
static u32 sdio_default_clk_mhz;

/* Recovery helpers are referenced by queue/IRQ callbacks above their body. */
static bool esp_sdio_recovery_binding_active(struct esp_sdio_context *context);

static const struct esp_if_ops if_ops;

static struct esp_sdio_context *esp_sdio_adapter_context(struct esp_adapter *adapter)
{
	struct esp_sdio_context *context =
		esp_transport_context(adapter, ESP_IF_TYPE_SDIO, &if_ops);

	return context && READ_ONCE(context->adapter) == adapter ? context : NULL;
}


static u32 esp_sdio_raw_tp_mode(struct esp_sdio_context *context)
{
	struct esp_adapter *adapter = context ? READ_ONCE(context->adapter) : NULL;

	return adapter ? READ_ONCE(adapter->raw_tp_mode) : 0;
}
/* A binding is the physical card, not its function number. */
static DEFINE_MUTEX(sdio_binding_lock);
static LIST_HEAD(sdio_bindings);

static void esp_sdio_unclaim_binding(struct esp_sdio_context *context)
{
	if (!context || !context->binding_claimed)
		return;
	mutex_lock(&sdio_binding_lock);
	list_del_init(&context->binding_node);
	context->binding_claimed = false;
	mutex_unlock(&sdio_binding_lock);
}

static int esp_sdio_claim_binding(struct esp_sdio_context *context,
				 struct sdio_func *func)
{
	struct esp_sdio_context *existing;
	struct esp_adapter *adapter;

	mutex_lock(&sdio_binding_lock);
	list_for_each_entry(existing, &sdio_bindings, binding_node) {
		if (existing->binding_card == func->card) {
			mutex_unlock(&sdio_binding_lock);
			return -EBUSY;
		}
	}
	context->binding_claimed = true;
	list_add_tail(&context->binding_node, &sdio_bindings);
	mutex_unlock(&sdio_binding_lock);

	adapter = esp_alloc_binding_adapter(ESP_IF_TYPE_SDIO,
					    mmc_hostname(func->card->host), NULL);
	if (!adapter) {
		esp_sdio_unclaim_binding(context);
		return -ENOMEM;
	}
	context->adapter = adapter;
	return 0;
}

/*
 * Do not overwrite an MMC host clock that the core or another user has
 * changed since our probe. These callbacks run in sleepable probe/remove
 * context, and the claim serializes host clock ownership with SDIO I/O.
 */
static void esp_sdio_restore_host_clock(struct esp_sdio_context *context)
{
	struct mmc_host *host;

	if (!context || !context->host_clock_overridden ||
	    !context->func || !context->binding_card ||
	    context->func->card != context->binding_card ||
	    !context->binding_card->host)
		return;

	host = context->binding_card->host;
	/* mmc_claim_host() is internal on supported public kernel headers.
	 * The SDIO function API performs the identical MMC-host claim and
	 * is exported for an external Hosted driver. */
	sdio_claim_host(context->func);
	if (host->ios.clock == context->applied_host_clock_hz) {
		host->ios.clock = context->original_host_clock_hz;
		host->ops->set_ios(host, &host->ios);
	} else {
		esp_dbg("MMC host clock changed since SDIO probe (%u -> %u); not restoring stale value\n",
			context->applied_host_clock_hz, host->ios.clock);
	}
	sdio_release_host(context->func);
	context->host_clock_overridden = false;
}

static int esp_sdio_fail_probe(struct esp_sdio_context *context, int error)
{
	struct esp_adapter *adapter = context->adapter;
	int q;

	/* An IRQ can run after claim_irq() and before probe completes.
	 * Error callers have already released that IRQ and the RX retry work.
	 * Drain any adapter-side work which the IRQ published before freeing
	 * its physical context. */
	if (adapter && adapter->if_context == context) {
		esp_mark_transport_removing(adapter);
		esp_stop_adapter_control_work(adapter);
		esp_drain_adapter_work(adapter);
		esp_remove_card(adapter, false);
	}
	/* A failed probe must not leave its controller clock in the modified
	 * state, even if the SDIO function was already disabled above. */
	esp_sdio_restore_host_clock(context);
	/* Both queue families exist before IRQ admission, even if initialization
	 * fails partway through; discard any early transport-owned packets. */
	for (q = 0; q < MAX_PRIORITY_QUEUES; q++)
		skb_queue_purge(&context->tx_q[q]);
	skb_queue_purge(&context->rx_q);
	esp_free_binding_adapter(adapter);
	esp_sdio_unclaim_binding(context);
	kfree(context);
	return error;
}

enum esp_sdio_reset_claim {
	ESP_SDIO_RESET_NONE,
	ESP_SDIO_RESET_STALE,
	ESP_SDIO_RESET_HARD,
	ESP_SDIO_RESET_SOFT,
};

/* The common attempt owns the budget. SDIO only records which physical
 * mechanism has been claimed, permitting one hard reset and one ACKed
 * software fallback per attempt.
 */
static bool esp_sdio_arm_soft_reset(struct esp_sdio_context *context, u32 attempt_id)
{
	struct esp_adapter *adapter = context->adapter;
	unsigned long flags;
	bool armed = false;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (esp_sdio_recovery_binding_active(context) &&
	    esp_reset_attempt_current_locked(adapter, attempt_id) &&
	    context->reset_request != ESP_SDIO_RESET_HARD &&
	    context->soft_reset_attempt_id != attempt_id) {
		context->reset_request_attempt = attempt_id;
		context->reset_request = ESP_SDIO_RESET_SOFT;
		armed = true;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return armed;
}

/* Claim under the common lock before performing any sleeping MMC operation.
 * A completed boot clears the deadline; a newer attempt changes the token.
 */
static enum esp_sdio_reset_claim
esp_sdio_claim_reset_request(struct esp_sdio_context *context, u32 *attempt_id)
{
	struct esp_adapter *adapter = context->adapter;
	unsigned long flags;
	enum esp_sdio_reset_claim claim;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	claim = context->reset_request;
	context->reset_request = ESP_SDIO_RESET_NONE;
	if (claim == ESP_SDIO_RESET_NONE)
		goto out;
	if (!esp_sdio_recovery_binding_active(context) ||
	    !esp_reset_attempt_current_locked(adapter, context->reset_request_attempt)) {
		claim = ESP_SDIO_RESET_STALE;
		goto out;
	}
	if (claim == ESP_SDIO_RESET_SOFT) {
		if (context->soft_reset_attempt_id == adapter->fw_boot_attempt_id) {
			claim = ESP_SDIO_RESET_STALE;
			goto out;
		}
		context->soft_reset_attempt_id = adapter->fw_boot_attempt_id;
	}
	*attempt_id = context->reset_request_attempt;
	set_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags);
	atomic_inc(&adapter->fw_recovery_gen);
out:
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return claim;
}


static int tx_process(void *data);
static int get_firmware_data(struct esp_sdio_context *context, bool rebase_rx);
static int init_context(struct esp_sdio_context *context);
static struct sk_buff *read_packet(struct esp_adapter *adapter);
static int write_packet(struct esp_adapter *adapter, struct sk_buff *skb);
static void sdio_purge_tx_queues(struct esp_sdio_context *context);


static void esp_sdio_request_transport_recovery(struct esp_sdio_context *context);
static void esp_sdio_request_fw_reset_recovery(struct esp_sdio_context *context);
static void esp_sdio_request_slave_reset(struct esp_sdio_context *context);
static void esp_sdio_note_fw_reset(struct esp_adapter *adapter);

static void esp_sdio_free_dma_bufs(struct esp_sdio_context *context)
{
	if (!context)
		return;
	if (context->tx_aggr_buf)
		free_pages((unsigned long)context->tx_aggr_buf,
			   get_order(ESP_TX_AGGR_SIZE_MAX));
	if (context->rx_bounce_buf)
		free_pages((unsigned long)context->rx_bounce_buf,
			   get_order(ESP_HOST_RX_AGGR_SIZE));
	context->tx_aggr_buf = NULL;
	context->rx_bounce_buf = NULL;
}

#ifdef ESP_DEBUG_STATS
#define H2E_HOST_STATS_INC(counter) atomic_inc(&(counter))
#define H2E_HOST_STATS_ADD(counter, value) atomic_add((value), &(counter))
#define H2E_HOST_STATS_TIME_ADD(counter, start_time) \
	do { \
		(counter) += ktime_to_us(ktime_sub(ktime_get(), start_time)); \
	} while (0)

static void print_h2e_host_stats(struct esp_sdio_context *context)
{
	unsigned long now = jiffies;
	int queued;
	int sent;
	int sent_delta;
	u64 avg_write;
	u64 avg_credit;
	u64 avg_aggr;

	if (time_before(now, context->h2e_host_stats_jiffies + 5 * HZ))
		return;

	context->h2e_host_stats_jiffies = now;
	queued = atomic_read(&context->h2e_host_tx_queued);
	sent = atomic_read(&context->h2e_host_tx_sent);
	sent_delta = sent - context->h2e_host_last_sent;
	context->h2e_host_last_sent = sent;
	if (queued ||
	    sent ||
	    atomic_read(&context->h2e_host_drop_queue_full) ||
	    atomic_read(&context->h2e_host_drop_invalid) ||
	    atomic_read(&context->h2e_host_drop_truncated) ||
	    atomic_read(&context->h2e_host_no_credit_waits) ||
	    atomic_read(&context->h2e_host_write_fail)) {
		avg_write = sent_delta ? div_u64(context->h2e_host_time_write_us,
				sent_delta) : 0;
		avg_credit = sent_delta ? div_u64(context->h2e_host_time_credit_us,
				sent_delta) : 0;
		avg_aggr = sent_delta ? div_u64(context->h2e_host_time_aggr_us,
				sent_delta) : 0;
		context->h2e_host_time_write_us = 0;
		context->h2e_host_time_credit_us = 0;
		context->h2e_host_time_aggr_us = 0;
		esp_info("H2E host stats cumulative: queued_frames=%d sent_frames=%d "
			 "uncommitted=%d tx_pending=%d qfull=%d invalid=%d "
			 "truncated=%d no_credit=%d write_fail_aggr=%d "
			 "avg_us_per_frame(write/credit/aggr)=%llu/%llu/%llu\n",
			 queued, sent, queued - sent, atomic_read(&context->tx_pending),
			 atomic_read(&context->h2e_host_drop_queue_full),
			 atomic_read(&context->h2e_host_drop_invalid),
			 atomic_read(&context->h2e_host_drop_truncated),
			 atomic_read(&context->h2e_host_no_credit_waits),
			 atomic_read(&context->h2e_host_write_fail),
			 avg_write, avg_credit, avg_aggr);
	}
}
#else
#define H2E_HOST_STATS_INC(counter) do { } while (0)
#define H2E_HOST_STATS_ADD(counter, value) do { } while (0)
#define H2E_HOST_STATS_TIME_ADD(counter, start_time) do { } while (0)
static inline void print_h2e_host_stats(struct esp_sdio_context *context) { }
#endif

static const struct sdio_device_id esp_devices[] = {
	{ SDIO_DEVICE(ESP_VENDOR_ID_1, ESP_DEVICE_ID_ESP32_1) },
	{ SDIO_DEVICE(ESP_VENDOR_ID_2, ESP_DEVICE_ID_C5_C6_C61_1) },
	{}
};

static void esp_process_interrupt(struct esp_sdio_context *context)
{
	if (!context || !context->adapter)
		return;

	/* A function IRQ is itself sufficient reason to sample authoritative
	 * PACKET_LEN once. rx_pending separately controls publication retries. */
	esp_process_new_packet_intr(context->adapter);
}

static void esp_sdio_rx_len_retry_work(struct work_struct *work)
{
	struct esp_sdio_context *context = container_of(work,
			struct esp_sdio_context, rx_len_retry_work.work);
	struct esp_adapter *adapter = context->adapter;

	if (!adapter ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) ||
	    (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
	     !test_bit(ESP_ALLOW_DEINIT, &adapter->state_flags)) ||
	    atomic_read(&adapter->state) < ESP_CONTEXT_RX_READY)
		return;

	esp_process_new_packet_intr(adapter);
}

static void esp_handle_isr(struct sdio_func *func)
{
	struct esp_sdio_context *context = NULL;
	u32 int_status = 0;
	int ret;

	if (!func) {
		return;
	}

	context = sdio_get_drvdata(func);
	if (!context || !context->adapter ||
	    READ_ONCE(context->adapter->host_sleep))
		return;

	if (!(context) ||
	    !(context->adapter) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &context->adapter->state_flags) ||
	    (test_bit(ESP_DRIVER_UNLOADING, &context->adapter->state_flags) &&
	     !test_bit(ESP_ALLOW_DEINIT, &context->adapter->state_flags)) ||
	    (atomic_read(&context->adapter->state) < ESP_CONTEXT_RX_READY)) {
		return;
	}

	/* sdio_claim_irq() invokes this with the host already claimed. Nested
	 * sdio_claim_host() here can start a second CMD53 while Host→ESP DMA is
	 * being programmed and Oops in bcm2835_mmc_transfer_dma. Use the MMC
	 * core's per-function DMA-able scratch buffer via sdio_readl/writel. */
	int_status = sdio_readl(func, esp_sdio_reg_addr(ESP_SLAVE_INT_ST_REG),
			       &ret);
	if (ret) {
		CHECK_SDIO_RW_ERROR(ret);
		esp_sdio_request_transport_recovery(context);
		return;
	}

	if (int_status & ESP_SLAVE_RX_NEW_PACKET_INT)
		atomic_set(&context->rx_pending, 1);

	sdio_writel(func, int_status, esp_sdio_reg_addr(ESP_SLAVE_INT_CLR_REG),
		    &ret);
	CHECK_SDIO_RW_ERROR(ret);

	esp_process_interrupt(context);
}

static int esp_sdio_generate_slave_intr(void *if_context, u8 data)
{
	struct esp_sdio_context *context = if_context;
	u8 *val;
	int ret = 0;

	if (!context || !context->func)
		return -EINVAL;

	val = kmalloc(sizeof(u8), GFP_KERNEL);

	if (!val) {
		return -ENOMEM;
	}

	*val = data;

	ret = esp_write_reg(context, ESP_SLAVE_SCRATCH_REG_7, val,
			sizeof(*val), ACQUIRE_LOCK);

	kfree(val);

	return ret;
}

static void deinit_sdio_func(struct esp_sdio_context *context)
{
	struct sdio_func *func;

	if (!context || !context->func)
		return;

	func = context->func;
	sdio_set_drvdata(func, NULL);
	sdio_claim_host(func);
	if (context->irq_claimed) {
		sdio_release_irq(func);
		context->irq_claimed = false;
	}
	sdio_disable_func(func);
	sdio_release_host(func);
}

static int esp_sdio_read_u32(struct esp_sdio_context *context, u32 reg,
			     u32 *out, u8 is_lock_needed)
{
	int ret = 0;

	if (!context || !context->func || !out)
		return -EINVAL;

	if (is_lock_needed)
		sdio_claim_host(context->func);

	*out = sdio_readl(context->func, esp_sdio_reg_addr(reg), &ret);

	if (is_lock_needed)
		sdio_release_host(context->func);

	return ret;
}

/* Establish the Host→ESP consumer for a new firmware incarnation. Live
 * transport recovery must not call this: it would invent ESP_MAX_BUF_CNT
 * free buffers while firmware still holds some of them. */
static int esp_sdio_baseline_tx_credits(struct esp_sdio_context *context)
{
	u32 raw;
	int ret;

	ret = esp_sdio_read_u32(context, ESP_SLAVE_TOKEN_RDATA,
				&raw, ACQUIRE_LOCK);
	if (ret)
		return ret;

	raw = (raw >> 16) & ESP_TX_BUFFER_MASK;
	if (raw >= ESP_MAX_BUF_CNT)
		context->tx_buffer_count = raw - ESP_MAX_BUF_CNT;
	else
		context->tx_buffer_count = 0;
	context->buf_available = 0;
	return 0;
}

static int esp_slave_get_tx_buffer_num(struct esp_sdio_context *context, u32 *tx_num, u8 is_lock_needed)
{
	u32 raw;
	int ret = 0;

	if (!context || !context->func)
		return -ENODEV;

	ret = esp_sdio_read_u32(context, ESP_SLAVE_TOKEN_RDATA,
				&raw, is_lock_needed);
	if (ret)
		return ret;

	raw = (raw >> 16) & ESP_TX_BUFFER_MASK;
	raw = (raw + ESP_TX_BUFFER_MAX - context->tx_buffer_count) % ESP_TX_BUFFER_MAX;
	if (raw > ESP_MAX_BUF_CNT)
		raw = ESP_MAX_BUF_CNT;

	*tx_num = raw;

	return ret;
}

static u32 esp_sdio_rx_len_delta(u32 raw_len, u32 rx_byte_count)
{
	if (raw_len >= rx_byte_count)
		return (raw_len + ESP_RX_BYTE_MAX - rx_byte_count) % ESP_RX_BYTE_MAX;
	return ESP_RX_BYTE_MAX - rx_byte_count + raw_len;
}

static int esp_get_len_from_slave(struct esp_sdio_context *context, u32 *rx_size, u8 is_lock_needed)
{
	u32 raw_len = 0;
	u32 rx_byte_count;
	u32 delta = 0;
	u32 retry_count = 0;
	int ret = 0;
	bool notified;

	rx_byte_count = context->rx_byte_count;
	notified = atomic_xchg(&context->rx_pending, 0);

	/* Read PACKET_LEN in worker. If notification-driven and delta is zero,
	 * retry to allow slave publication to settle. */
	for (;;) {
		ret = esp_sdio_read_u32(context, ESP_SLAVE_PACKET_LEN_REG,
					&raw_len, is_lock_needed);
		if (!ret) {
			raw_len &= ESP_SLAVE_LEN_MASK;
			delta = esp_sdio_rx_len_delta(raw_len, rx_byte_count);
		}

		if (!ret && delta <= ESP_HOST_RX_AGGR_SIZE &&
		    (delta || !notified))
			break;

		if (retry_count >= ESP_SDIO_PKT_LEN_ZERO_RETRIES || (!notified && !ret && !delta))
			break;

		retry_count++;
		usleep_range(ESP_SDIO_PKT_LEN_RETRY_MIN_US,
			      ESP_SDIO_PKT_LEN_RETRY_MAX_US);
	}

	if (ret) {
		if (!test_bit(ESP_FW_RECOVERY_PENDING,
			      &context->adapter->state_flags))
			esp_err("ESP_SDIO_RX_ERROR: PACKET_LEN read failed ret=%d "
				"notified=%u retries=%u rx_byte_count=%u\n",
				ret, notified, retry_count, rx_byte_count);
		esp_sdio_request_transport_recovery(context);
		return ret;
	}

	if (delta > ESP_HOST_RX_AGGR_SIZE) {
		if (!test_bit(ESP_FW_RECOVERY_PENDING,
			      &context->adapter->state_flags))
			esp_err("ESP_SDIO_RX_RESET: PACKET_LEN wrap/reset "
				"raw_len=%u rx_byte_count=%u delta=%u max=%u "
				"retries=%u state=%d; firmware reset observed\n",
				raw_len, rx_byte_count, delta, ESP_HOST_RX_AGGR_SIZE,
				retry_count, atomic_read(&context->adapter->state));
		esp_sdio_request_fw_reset_recovery(context);
		return -EOVERFLOW;
	}

	*rx_size = delta;
	if (notified && !delta) {
		/* ISR already ACKed NEW_PACKET. If PACKET_LEN has still not
		 * advanced, firmware may not raise another interrupt for this
		 * packet. Re-arm and sample again after releasing the SDIO host. */
		if (test_bit(ESP_TRANSPORT_REMOVING, &context->adapter->state_flags) ||
		    (test_bit(ESP_DRIVER_UNLOADING, &context->adapter->state_flags) &&
		     !test_bit(ESP_ALLOW_DEINIT, &context->adapter->state_flags))) {
			context->rx_len_retry_count = 0;
		} else if (context->rx_len_retry_count < ESP_SDIO_PKT_LEN_DELAYED_RETRIES) {
			context->rx_len_retry_count++;
			atomic_set(&context->rx_pending, 1);
			schedule_delayed_work(&context->rx_len_retry_work,
					      msecs_to_jiffies(1));
		} else {
			context->rx_len_retry_count = 0;
			esp_err("SDIO RX: NEW_PACKET with PACKET_LEN still 0 after settle; requesting recovery\n");
			esp_sdio_request_transport_recovery(context);
		}
	} else if (delta) {
		context->rx_len_retry_count = 0;
	}
	return 0;
}

/* The initialized function owns live IRQ and retry work. Both late probe
 * failure and remove must retire these before releasing DMA or the adapter.
 * Only an orderly removal of an established, identified session may send CLOSE.
 */
static void esp_sdio_release_context(struct esp_sdio_context *context, bool orderly)
{
	struct esp_adapter *adapter = context->adapter;
	u8 mac[MAC_ADDR_LEN] __aligned(2);
	bool close_session = orderly && READ_ONCE(adapter->management_ready) &&
		test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
		esp_snapshot_base_mac(adapter, mac, NULL);

	esp_mark_transport_removing(adapter);
	esp_stop_adapter_control_work(adapter);
	wake_up(&context->tx_waitq);
	test_raw_tp_cleanup(adapter);
	if (!IS_ERR_OR_NULL(context->tx_thread))
		kthread_stop(context->tx_thread);
	context->tx_thread = NULL;

	/* The IRQ and retry worker can publish adapter RX work. A running RX
	 * worker may in turn schedule a final retry, so join both directions
	 * before releasing the function or its DMA buffers.
	 */
	sdio_claim_host(context->func);
	if (context->irq_claimed) {
		sdio_release_irq(context->func);
		context->irq_claimed = false;
	}
	sdio_release_host(context->func);
	cancel_delayed_work_sync(&context->rx_len_retry_work);
	esp_drain_adapter_work(adapter);
	cancel_delayed_work_sync(&context->rx_len_retry_work);

	/* Do not deliberately restart a failed probe or an unidentified
	 * binding. Recheck duplicate quarantine after all BOOT readers drain.
	 * A disappeared function may reject this best-effort write. */
	if (close_session && context->func &&
	    !test_bit(ESP_DUPLICATE_IDENTITY, &adapter->state_flags))
		esp_sdio_generate_slave_intr(context, BIT(ESP_CLOSE_DATA_PATH));

	sdio_purge_tx_queues(context);
	skb_queue_purge(&context->rx_q);
	esp_remove_card(adapter, false);
	esp_sdio_restore_host_clock(context);
	deinit_sdio_func(context);
	esp_sdio_free_dma_bufs(context);
	esp_free_binding_adapter(adapter);
	esp_sdio_unclaim_binding(context);
	kfree(context);
}

static void esp_remove(struct sdio_func *func)
{
	struct esp_sdio_context *context;

	if (func->num != 1)
		return;
	context = sdio_get_drvdata(func);
	if (context)
		esp_sdio_release_context(context, true);
}

static struct sk_buff * esp_sdio_alloc_skb(u32 len)
{
	return esp_transport_alloc_skb(len, len, SKB_DATA_ADDR_ALIGNMENT);
}

static void sdio_purge_tx_queues(struct esp_sdio_context *context)
{
	if (!context)
		return;
	esp_purge_priority_queues(context->adapter, context->tx_q, NULL,
				  &context->tx_pending, context->queue_items);

#if TEST_RAW_TP
	if (esp_sdio_raw_tp_mode(context) & ESP_TEST_RAW_TP_HOST_TO_ESP)
		esp_raw_tp_queue_resume(context->adapter);
#endif
}

static int esp_sdio_quiesce_for_fw_reset(struct esp_adapter *adapter)
{
	struct esp_sdio_context *context;
	bool terminal_quarantine;

	if (!adapter || READ_ONCE(adapter->if_type) != ESP_IF_TYPE_SDIO)
		return -ENODEV;
	terminal_quarantine =
		test_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags);
	context = esp_sdio_adapter_context(adapter);
	if (!context ||
	    test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    (test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
	     !terminal_quarantine))
		return -ENODEV;

	WRITE_ONCE(adapter->host_sleep, 0);
	smp_mb();
	atomic_set(&adapter->state, ESP_CONTEXT_DISABLED);

	if (context->tx_thread && !IS_ERR(context->tx_thread)) {
		kthread_stop(context->tx_thread);
		context->tx_thread = NULL;
	} else if (IS_ERR(context->tx_thread)) {
		context->tx_thread = NULL;
	}

	sdio_purge_tx_queues(context);
	skb_queue_purge(&context->rx_q);
	atomic_set(&context->tx_pending, 0);
	context->buf_available = 0;
	cancel_delayed_work_sync(&context->rx_len_retry_work);
	if (adapter->if_rx_workqueue)
		cancel_work_sync(&adapter->if_rx_work);
	return 0;
}

static int esp_sdio_reinit_after_fw_reset(struct esp_adapter *adapter)
{
	struct esp_sdio_context *context;
	int ret;

	context = esp_sdio_adapter_context(adapter);
	if (!esp_sdio_recovery_binding_active(context))
		return -ENODEV;

	/* The RX worker has already consumed the BOOT from the new FIFO.
	 * PACKET_LEN is the producer, not the host consumer. Advancing the
	 * consumer here skips unread bytes and can strand the slave's buffers.
	 * Preserve the real RX cursor; only refresh the TX baseline. */
	atomic_set(&context->rx_pending, 0);
	context->rx_len_retry_count = 0;
	ret = get_firmware_data(context, false);
	if (ret)
		return ret;

	context->tx_thread = kthread_run(tx_process, adapter, "esp_TX%d",
					 context->adapter->instance_id);
	if (IS_ERR(context->tx_thread)) {
		ret = PTR_ERR(context->tx_thread);
		esp_err("Failed to recreate esp_sdio TX thread: %d\n", ret);
		context->tx_thread = NULL;
		return ret;
	}

	return 0;
}

static void esp_sdio_note_fw_reset(struct esp_adapter *adapter)
{
	struct esp_sdio_context *context;

	context = esp_sdio_adapter_context(adapter);
	if (!esp_sdio_recovery_binding_active(context))
		return;
	atomic_set(&context->need_counter_rebase, 1);
	if (context->func)
		wake_up(&context->tx_waitq);
}

#define ESP_SDIO_STATEFUL_HCI BIT(0)
#define ESP_SDIO_STATEFUL_RCP BIT(1)

static bool esp_sdio_aggr_has_stateful(const u8 *data, u16 size)
{
	u32 pos = 0;

	while (data && pos + sizeof(struct esp_payload_header) <= size) {
		const struct esp_payload_header *header =
			(const struct esp_payload_header *)(data + pos);
		u16 len = esp_wire_le16_to_cpu(header->len);
		u16 offset = esp_wire_le16_to_cpu(header->offset);
		u32 frame_len;

		if (!len)
			break;
		if (!ESP_OFFSET_VALID(offset))
			return true;
		frame_len = (u32)offset + len;
		if (frame_len > size - pos)
			return true;
		if (header->if_type == ESP_HCI_IF || header->if_type == ESP_RCP_IF)
			return true;
		pos += ALIGN(frame_len, 4);
	}
	return false;
}

static int esp_sdio_write_block_guard(struct esp_sdio_context *context, u32 reg,
		u8 *data, u16 size, u8 lock)
{
	bool stateful = esp_sdio_aggr_has_stateful(data, size);
	int ret = esp_write_block(context, reg, data, size, lock);

	if (ret && stateful)
		atomic_set(&context->stateful_write_ambiguous, 1);
	return ret;
}

static bool esp_sdio_recovery_binding_active(struct esp_sdio_context *context)
{
	struct esp_adapter *adapter = context ? context->adapter : NULL;

	/* The caller owns the context through its transport callback. Recheck
	 * the exact binding before touching reset flags: a stale callback must
	 * not schedule recovery against a different SDIO card after rebind. */
	return esp_transport_recovery_bound(adapter, context, ESP_IF_TYPE_SDIO, &if_ops);
}

static void esp_sdio_schedule_transport_guard(struct esp_sdio_context *context)
{
	struct esp_adapter *adapter;

	if (!esp_sdio_recovery_binding_active(context))
		return;
	adapter = context->adapter;
	if (atomic_xchg(&context->stateful_write_ambiguous, 0)) {
		esp_restart_firmware(adapter);
		return;
	}
	esp_schedule_transport_recovery(adapter);
}

static void esp_sdio_schedule_fw_guard(struct esp_sdio_context *context)
{
	if (!esp_sdio_recovery_binding_active(context))
		return;
	atomic_set(&context->stateful_write_ambiguous, 0);
	esp_schedule_fw_reset_recovery(context->adapter);
}

static void esp_sdio_request_transport_recovery(struct esp_sdio_context *context)
{
	if (!esp_sdio_recovery_binding_active(context))
		return;

	if (context->func)
		wake_up(&context->tx_waitq);
	esp_sdio_schedule_transport_guard(context);
}

static void esp_sdio_request_fw_reset_recovery(struct esp_sdio_context *context)
{
	if (!esp_sdio_recovery_binding_active(context))
		return;

	atomic_set(&context->need_counter_rebase, 1);
	if (context->func)
		wake_up(&context->tx_waitq);
	esp_sdio_schedule_fw_guard(context);
}

static void esp_sdio_request_slave_reset(struct esp_sdio_context *context)
{
	if (!esp_sdio_recovery_binding_active(context))
		return;

	atomic_set(&context->need_slave_reset, 1);
	if (context->func)
		wake_up(&context->tx_waitq);
	esp_sdio_schedule_transport_guard(context);
}

static void esp_sdio_epoch_barrier(struct esp_sdio_context *context)
{
	if (!context || !context->func)
		return;

	/* Own the MMC host before invalidating TX aggregates. An in-flight
	 * CMD53 must finish and commit tx_buffer_count first; bumping the
	 * epoch earlier makes a successful write look unaccounted. */
	sdio_claim_host(context->func);
	atomic_inc(&context->tx_epoch);
	sdio_release_host(context->func);
}

static int esp_sdio_write_scratch8(struct esp_sdio_context *context, u32 reg, u8 val)
{
	return esp_write_reg(context, reg, &val, 1, ACQUIRE_LOCK);
}

static int esp_sdio_wait_slave_reset_done(struct esp_sdio_context *context, u8 gen)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(500);
	u8 done = 0;
	int ret;

	do {
		ret = esp_read_reg(context, ESP_SDIO_RESET_DONE_REG, &done, 1,
				   ACQUIRE_LOCK);
		if (!ret && done == gen)
			return 0;
		msleep(5);
	} while (time_before(jiffies, deadline));

	esp_err("SDIO recover: RESET_DONE timeout gen=%u last=%u ret=%d\n",
		gen, done, ret);
	return -ETIMEDOUT;
}

static int esp_sdio_handshake_slave_reset(struct esp_sdio_context *context, u8 irq_bit)
{
	u8 gen;
	int ret;

	gen = ++context->reset_gen;
	if (!gen)
		gen = ++context->reset_gen;
	context->reset_gen = gen;

	ret = esp_sdio_write_scratch8(context, ESP_SDIO_RESET_DONE_REG, 0);
	if (!ret)
		ret = esp_sdio_write_scratch8(context, ESP_SDIO_RESET_GEN_REG, gen);
	if (!ret)
		ret = esp_sdio_generate_slave_intr(context, BIT(irq_bit));
	if (!ret)
		ret = esp_sdio_wait_slave_reset_done(context, gen);
	return ret;
}

static int esp_sdio_reenable_func_timeout(struct esp_sdio_context *context,
		unsigned int enable_timeout_ms)
{
	struct sdio_func *func;
	unsigned int old_timeout;
	int ret;

	func = context->func;
	if (!func)
		return -ENODEV;

	sdio_claim_host(func);
	if (test_bit(ESP_DRIVER_UNLOADING, &context->adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &context->adapter->state_flags)) {
		sdio_release_host(func);
		return -ESHUTDOWN;
	}
	old_timeout = func->enable_timeout;
	if (enable_timeout_ms)
		func->enable_timeout = enable_timeout_ms;
	else if (old_timeout < 5000)
		func->enable_timeout = 5000;
	ret = sdio_enable_func(func);
	if (!ret)
		ret = sdio_set_block_size(func, ESP_BLOCK_SIZE);
	func->enable_timeout = old_timeout;
	if (ret) {
		sdio_release_host(func);
		return ret;
	}

	/* Probe claimed the function IRQ (CCCR IEN) with the host held.
	 * sdio_claim_irq()/sdio_release_irq() do CCCR IENx accesses and
	 * WARN_ON(!host->claimed) in the IRQ get/put path. After
	 * esp_restart() the slave may have dropped those bits; re-arm
	 * them before dropping the host. */
	if (context->irq_claimed) {
		sdio_release_irq(func);
		context->irq_claimed = false;
	}
	ret = sdio_claim_irq(func, esp_handle_isr);
	if (!ret)
		context->irq_claimed = true;
	sdio_release_host(func);
	if (ret)
		esp_err("SDIO recover: re-claim IRQ failed %d\n", ret);
	return ret;
}

static int esp_sdio_reenable_func(struct esp_sdio_context *context)
{
	return esp_sdio_reenable_func_timeout(context, 0);
}

/* RESET_DONE is published before firmware waits 150 ms and calls esp_restart().
 * Do not fire OPEN at a fixed offset into that reboot. Wait until the new SDIO
 * function is actually alive and its IRQ has been re-armed; OPEN can then be
 * safely latched even while app_main() is still in its one-second startup
 * delay before waiting on init_sem. */
static int esp_sdio_wait_reenable_after_reboot(struct esp_sdio_context *context)
{
	unsigned long deadline =
		jiffies + msecs_to_jiffies(ESP_SDIO_REBOOT_READY_TIMEOUT_MS);
	unsigned int remaining_ms;
	unsigned int attempt_ms;
	unsigned int sleep_ms;
	int ret = -ETIMEDOUT;

	msleep(ESP_SDIO_REBOOT_SETTLE_MS);
	while (time_before(jiffies, deadline)) {
		remaining_ms = jiffies_to_msecs(deadline - jiffies);
		if (!remaining_ms)
			remaining_ms = 1;
		attempt_ms = remaining_ms;
		if (attempt_ms > ESP_SDIO_REBOOT_ENABLE_ATTEMPT_MS)
			attempt_ms = ESP_SDIO_REBOOT_ENABLE_ATTEMPT_MS;

		ret = esp_sdio_reenable_func_timeout(context, attempt_ms);
		if (!ret)
			return 0;
		if (ret == -ESHUTDOWN || ret == -ENODEV)
			return ret;
		if (time_after_eq(jiffies, deadline))
			break;

		remaining_ms = jiffies_to_msecs(deadline - jiffies);
		sleep_ms = remaining_ms;
		if (sleep_ms > ESP_SDIO_REBOOT_READY_RETRY_MS)
			sleep_ms = ESP_SDIO_REBOOT_READY_RETRY_MS;
		if (sleep_ms)
			msleep(sleep_ms);
	}

	esp_err("SDIO recover: restarted function did not become ready within %u ms: %d\n",
		ESP_SDIO_REBOOT_READY_TIMEOUT_MS, ret);
	return ret ? ret : -ETIMEDOUT;
}

static int esp_sdio_rebase_incarnation(struct esp_sdio_context *context)
{
	sdio_purge_tx_queues(context);
	skb_queue_purge(&context->rx_q);
	context->buf_available = 0;
	return get_firmware_data(context, true);
}

static int esp_sdio_open_and_poll(struct esp_adapter *adapter,
		struct esp_sdio_context *context)
{
	int ret;

	ret = esp_sdio_generate_slave_intr(context, BIT(ESP_OPEN_DATA_PATH));
	if (ret)
		return ret;

	esp_info("SDIO recover: OPEN_DATA_PATH, waiting for boot event\n");
	msleep(20);
	esp_process_new_packet_intr(adapter);
	return 0;
}

static int esp_sdio_mmc_hw_reset(struct sdio_func *func)
{
	if (!func || !func->card)
		return -ENODEV;
	/* mmc_hw_reset() without pwrseq may only reinitialize the SDIO bus,
	 * leaving the running ESP firmware untouched. Never count that as an
	 * out-of-band firmware restart. */
	if (!func->card->host->pwrseq)
		return -EOPNOTSUPP;

	/*
	 * mmc_hw_reset() took struct mmc_host * through Linux 5.17 and
	 * struct mmc_card * from Linux 5.18 onward.
	 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0)
	return mmc_hw_reset(func->card);
#else
	return mmc_hw_reset(func->card->host);
#endif
}

/* A generic MMC pwrseq is not sufficient evidence that mmc_hw_reset() resets
 * the ESP CPU. mmc-pwrseq-simple may legally have no reset-gpios at all, or it
 * may sequence some unrelated board rail. Require the board DT to opt into the
 * full-incarnation contract explicitly on the MMC host node. */
static bool esp_sdio_has_full_chip_reset(struct esp_sdio_context *context)
{
	struct mmc_host *host;

	if (!context || !context->func || !context->func->card)
		return false;

	host = context->func->card->host;
	return host && host->pwrseq && host->parent &&
		device_property_read_bool(host->parent,
					  ESP_SDIO_FULL_CHIP_RESET_PROP);
}

/* Request a real EN reset only when Device Tree explicitly declares that the
 * bound MMC pwrseq resets the complete ESP incarnation. Otherwise fall back to
 * the generation-ACKed in-band firmware reboot. */
static int esp_sdio_reset_target(struct esp_adapter *adapter, u32 attempt_id)
{
	struct esp_sdio_context *context;
	unsigned long flags;

	context = esp_sdio_adapter_context(adapter);
	if (!esp_sdio_recovery_binding_active(context) ||
	    !context->func || !context->func->card)
		return -ENODEV;
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_sdio_recovery_binding_active(context) ||
	    !esp_reset_attempt_current_locked(adapter, attempt_id)) {
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return -EAGAIN;
	}
	context->reset_request_attempt = attempt_id;
	context->reset_request = !atomic_read(&context->hard_reset_unavailable) &&
		esp_sdio_has_full_chip_reset(context) ?
		ESP_SDIO_RESET_HARD : ESP_SDIO_RESET_SOFT;
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	esp_arm_fw_recovery_work(adapter, ESP_FW_RECOVERY_QUIET_MS, false);
	return 0;
}

static int esp_sdio_hard_reset_and_reopen(struct esp_adapter *adapter,
		struct esp_sdio_context *context, const char *reason)
{
	struct sdio_func *func;
	unsigned long flags;
	u32 attempt_id;
	bool active_attempt, reset_needed, issue_hard_reset = false;
	bool full_chip_reset;
	int ret;

	if (!adapter || !context || !context->func || !context->func->card)
		return -ENODEV;
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;

	/*
	 * Every operation that can create a new firmware incarnation must belong
	 * to the common bounded reboot policy. Transport-only recovery reaches
	 * this helper without a boot deadline; promote it to a counted firmware
	 * restart and let the next recovery pass claim the transport reset.
	 *
	 * A counted attempt may retry function re-enable/OPEN several times. Claim
	 * the physical reset exactly once for that attempt by keying it to the
	 * common attempt ID. This bounds actual EN power-cycles as tightly as
	 * the common reboot budget instead of power-cycling on every retry.
	 */
	full_chip_reset = !atomic_read(&context->hard_reset_unavailable) &&
		esp_sdio_has_full_chip_reset(context);
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	attempt_id = adapter->fw_boot_attempt_id;
	active_attempt = adapter->fw_boot_deadline &&
		test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
	reset_needed = esp_reset_attempt_current_locked(adapter, attempt_id);
	if (reset_needed && full_chip_reset &&
	    context->hard_reset_attempt_id != attempt_id) {
		context->hard_reset_attempt_id = attempt_id;
		issue_hard_reset = true;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	if (!active_attempt) {
		esp_info("SDIO recover: escalating %s to counted firmware reboot attempt\n",
			 reason ? reason : "transport failure");
		esp_restart_firmware(adapter);
		return -EAGAIN;
	}

	/* Acknowledged reset: retry only host-side recovery, never rebase again. */
	if (!reset_needed)
		goto reenable_func;
	if (!issue_hard_reset) {
		esp_sdio_arm_soft_reset(context, attempt_id);
		return -EAGAIN;
	}

	func = context->func;

	/*
	 * Publish the new-incarnation expectation before resetting the card.
	 * mmc_hw_reset() executes the SDIO bus hard-reset operation. For a
	 * single-function SDIO card Linux power-cycles the MMC host/card and
	 * reinitializes the same card. If the MMC host has an
	 * mmc-pwrseq-simple provider, its reset-gpios line is asserted during
	 * that power cycle, giving us an out-of-band ESP EN reset.
	 */
	atomic_set(&context->need_counter_rebase, 1);
	atomic_set(&context->need_slave_reset, 0);
	sdio_purge_tx_queues(context);
	skb_queue_purge(&context->rx_q);
	context->buf_available = 0;

	esp_info("SDIO recover: MMC full-chip reset (%s)\n",
		 reason ? reason : "transport failure");
	sdio_claim_host(func);
	ret = esp_sdio_mmc_hw_reset(func);
	sdio_release_host(func);

	/*
	 * SDIO cards with more than one probed function may schedule an
	 * asynchronous remove/rescan and return 1. ESP-Hosted normally uses
	 * one function, but do not touch the old function object in that case.
	 */
	if (ret > 0) {
		esp_complete_reset_attempt(adapter, attempt_id, ret);
		esp_info("SDIO recover: MMC hard reset scheduled asynchronously\n");
		return -EAGAIN;
	}
	if (ret < 0) {
		/* Only cache a structural lack of hardware-reset support. Controller
		 * I/O/timeouts are transient: the next recovery episode should be able
		 * to try the DT EN reset again instead of permanently degrading to
		 * software reboot for the lifetime of this binding. */
		if (ret == -EOPNOTSUPP || ret == -ENOSYS)
			atomic_set(&context->hard_reset_unavailable, 1);
		esp_err("SDIO recover: MMC hard reset failed %d; falling back to acknowledged firmware restart\n",
			ret);

		esp_sdio_arm_soft_reset(context, attempt_id);
		return -EAGAIN;
	}

	if (!esp_complete_reset_attempt(adapter, attempt_id, ret))
		return -EAGAIN;

	/*
	 * MMC hardware reset restarts the slave's cumulative PACKET_LEN and
	 * TOKEN counters at zero. Keep the host RX consumer at zero until
	 * the new boot TLV has been read; get_firmware_data() here would
	 * instead advance it past that very boot event, losing the only
	 * publication of the fresh firmware session.
	 *
	 * Recovery owns the TX epoch barrier and has purged stale queues.
	 * Reset pending hints too: IRQ publication from the old incarnation
	 * must not be treated as a new packet.
	 */
	esp_info("SDIO recover: MMC reset host counters rx=%u -> 0 tx=%u -> 0\n",
		 context->rx_byte_count, context->tx_buffer_count);
	context->rx_byte_count = 0;
	context->tx_buffer_count = 0;
	atomic_set(&context->rx_pending, 0);
	context->rx_len_retry_count = 0;

reenable_func:
	/* Re-enable the function/IRQ without repeating an accepted reset. */
	ret = esp_sdio_reenable_func(context);
	if (ret) {
		esp_err("SDIO recover: re-enable after MMC hard reset failed %d\n",
			ret);
		return ret;
	}

	return esp_sdio_open_and_poll(adapter, context);
}

static int esp_sdio_recover_transport_inner(struct esp_adapter *adapter)
{
	struct esp_sdio_context *context;
	enum esp_sdio_reset_claim reset_claim;
	u32 raw_len, delta, attempt_id = 0;
	int ret;
	bool fw_reset;

	context = esp_sdio_adapter_context(adapter);
	if (!context)
		return -ENODEV;
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;

	if (!context->func)
		return -ENODEV;

	WRITE_ONCE(adapter->host_sleep, 0);
	smp_mb();

	cancel_delayed_work_sync(&context->rx_len_retry_work);

	/* Claim before quiescing TX or taking the potentially slow MMC epoch
	 * barrier. A late completed boot or new reset request cannot interleave
	 * between the attempt-token test and consuming the reset intent. */
	reset_claim = esp_sdio_claim_reset_request(context, &attempt_id);
	if (reset_claim == ESP_SDIO_RESET_STALE &&
	    test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
	    !test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
	    !test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))
		return 1;

	/* Block new TX commits first. Do not bump the epoch until this
	 * thread owns the MMC host: a CMD53 already in mmc_wait_for_req
	 * must still be allowed to update tx_buffer_count. */
	atomic_set(&adapter->state, ESP_CONTEXT_RX_READY);
	wake_up(&context->tx_waitq);
	esp_sdio_epoch_barrier(context);

	/* Validation and claim were performed under the common recovery lock.
	 * Only now, after dropping it, can the worker touch MMC. */
	if (reset_claim == ESP_SDIO_RESET_STALE) {
		if (test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		    !test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
		    !test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags)) {
			atomic_set(&adapter->state, ESP_CONTEXT_READY);
			return 1;
		}
	}

	if (reset_claim == ESP_SDIO_RESET_HARD)
		return esp_sdio_hard_reset_and_reopen(adapter, context,
					"DT power-sequence reset requested");

	if (reset_claim == ESP_SDIO_RESET_SOFT) {
		/*
		 * Without DT pwrseq use a numbered CLOSE_DATA_PATH handshake
		 * instead of treating CMD52 interrupt submission as an ACK.
		 * The firmware publishes RESET_DONE before calling esp_restart().
		 * Never reopen until reboot has had time to start; success
		 * still requires a new boot TLV in the common recovery path.
		 */
		ret = esp_sdio_reenable_func(context);
		if (ret)
			return ret;
		ret = esp_sdio_handshake_slave_reset(context, ESP_CLOSE_DATA_PATH);
		if (ret) {
			/* Failed requests still consume a retry opportunity. */
			esp_err("SDIO software reboot was not acknowledged: %d\n", ret);
			return ret;
		}
		/* ACK means firmware accepted the request, not that a new
		 * incarnation or all endpoints were published. Keep this attempt
		 * consumed until full committed reconstruction. */
		if (!esp_complete_reset_attempt(adapter, attempt_id, ret))
			return -EAGAIN;
		/* esp_restart() also clears slave PACKET_LEN and TOKEN. The old
		 * host RX cursor must not skip the new boot TLV, exactly as for
		 * a physical EN reset. */
		sdio_purge_tx_queues(context);
		skb_queue_purge(&context->rx_q);
		context->rx_byte_count = 0;
		context->tx_buffer_count = 0;
		context->buf_available = 0;
		atomic_set(&context->rx_pending, 0);
		context->rx_len_retry_count = 0;
		atomic_set(&context->need_counter_rebase, 1);
		ret = esp_sdio_wait_reenable_after_reboot(context);
		if (ret) {
			esp_err("SDIO recover: new firmware function not ready after ACKed reboot: %d\n",
				ret);
			return ret;
		}
		return esp_sdio_open_and_poll(adapter, context);
	}

	ret = esp_sdio_reenable_func(context);
	if (ret) {
		if (test_bit(ESP_FW_RESET_EXPECTED, &context->adapter->state_flags) ||
		    atomic_read(&context->need_counter_rebase))
			atomic_set(&context->need_counter_rebase, 1);
		esp_err("SDIO recover: re-enable function failed %d; trying MMC hard reset\n", ret);
		return esp_sdio_hard_reset_and_reopen(adapter, context,
				"function re-enable failed");
	}

	fw_reset = test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);

	if (test_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags)) {
		/* Queue at most one software fallback for this counted attempt.
		 * If already consumed, the common deadline owns the next retry.
		 */
		esp_sdio_arm_soft_reset(context, READ_ONCE(adapter->fw_boot_attempt_id));
		return -EAGAIN;
	}

	if (fw_reset)
		atomic_set(&context->need_slave_reset, 0);
	else if (atomic_xchg(&context->need_slave_reset, 0)) {
		/* Data-phase CMD53 is commit-ambiguous. Reset the SDIO slave
		 * FIFO/PKT_LEN/TOKEN without restarting firmware, then baseline
		 * only after RESET_DONE matches this generation. */
		ret = esp_sdio_handshake_slave_reset(context, ESP_RESET);
		if (ret) {
			esp_err("SDIO recover: ESP_RESET handshake failed %d; trying MMC hard reset\n", ret);
			return esp_sdio_hard_reset_and_reopen(adapter, context,
					"in-band ESP_RESET failed");
		}
		ret = esp_sdio_rebase_incarnation(context);
		if (ret) {
			atomic_set(&context->need_slave_reset, 1);
			esp_err("SDIO recover: post-ESP_RESET rebase failed %d; trying MMC hard reset\n", ret);
			return esp_sdio_hard_reset_and_reopen(adapter, context,
					"post-ESP_RESET rebase failed");
		}
		if (test_bit(ESP_INIT_DONE, &adapter->state_flags)) {
			context->buf_available = 0;
			atomic_set(&adapter->state, ESP_CONTEXT_READY);
			esp_process_new_packet_intr(adapter);
			return 1;
		}
		ret = esp_sdio_open_and_poll(adapter, context);
		if (ret)
			return ret;
		return 0;
	}

	if (atomic_xchg(&context->need_counter_rebase, 0)) {
		if (!fw_reset) {
			ret = esp_sdio_rebase_incarnation(context);
			if (ret) {
				atomic_set(&context->need_counter_rebase, 1);
				esp_err("SDIO recover: rebase counters failed %d; trying MMC hard reset\n", ret);
				return esp_sdio_hard_reset_and_reopen(adapter, context,
						"counter rebase failed");
			}
		}
		fw_reset = true;
		set_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
	}

	if (fw_reset) {
		ret = esp_sdio_open_and_poll(adapter, context);
		if (ret) {
			/* OPEN may have reached firmware even if the host saw
			 * an error. Rebasing again would skip a published boot
			 * TLV that firmware will not resend. Retry OPEN only. */
			esp_err("SDIO recover: OPEN_DATA_PATH failed %d\n", ret);
			return ret;
		}
		return 0;
	}

	ret = esp_sdio_read_u32(context, ESP_SLAVE_PACKET_LEN_REG,
				&raw_len, ACQUIRE_LOCK);
	if (ret) {
		esp_err("SDIO recover: PACKET_LEN resync failed %d; trying MMC hard reset\n", ret);
		return esp_sdio_hard_reset_and_reopen(adapter, context,
				"PACKET_LEN resync failed");
	}

	raw_len &= ESP_SLAVE_LEN_MASK;
	delta = esp_sdio_rx_len_delta(raw_len, context->rx_byte_count);

	if (delta > ESP_HOST_RX_AGGR_SIZE) {
		esp_err("SDIO recover: PACKET_LEN wrap during resync "
			"raw_len=%u rx_byte_count=%u delta=%u; treating as firmware reset\n",
			raw_len, context->rx_byte_count, delta);
		set_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
		ret = esp_sdio_open_and_poll(adapter, context);
		if (ret) {
			esp_err("SDIO recover: OPEN_DATA_PATH failed %d\n", ret);
			return ret;
		}
		return 0;
	}

	if (test_bit(ESP_INIT_DONE, &adapter->state_flags)) {
		/* OPEN is a probe, not a reincarnation declaration. Live
		 * firmware keeps datapath active; a slave waiting on init_sem
		 * emits a boot TLV that the boot handler will reconstruct. */
		ret = esp_sdio_generate_slave_intr(context, BIT(ESP_OPEN_DATA_PATH));
		if (ret) {
			esp_err("SDIO recover: OPEN probe failed %d; trying MMC hard reset\n", ret);
			return esp_sdio_hard_reset_and_reopen(adapter, context,
					"OPEN probe failed");
		}
		/* Keep the live consumer pointer. Only drop the cached
		 * availability so the next TX re-reads TOKEN. */
		context->buf_available = 0;
		atomic_set(&adapter->state, ESP_CONTEXT_READY);
		esp_process_new_packet_intr(adapter);
		return 1;
	}

	/* First boot never completed. Re-OPEN without rebasing. */
	ret = esp_sdio_open_and_poll(adapter, context);
	if (ret)
		return ret;
	return 0;
}

static int esp_sdio_recover_transport(struct esp_adapter *adapter)
{
	struct esp_sdio_context *context;
	int ret;

	context = esp_sdio_adapter_context(adapter);
	/* Teardown drains fw_recovery_work before releasing this context. */
	if (!esp_sdio_recovery_binding_active(context))
		return -ENODEV;

	/* The generation handshake remains serialized with other reset paths.
	 * Recheck after sleeping for the mutex: teardown may have started
	 * before this callback acquired it. */
	mutex_lock(&context->handshake_mutex);
	if (!esp_sdio_recovery_binding_active(context)) {
		mutex_unlock(&context->handshake_mutex);
		return -ESHUTDOWN;
	}
	ret = esp_sdio_recover_transport_inner(adapter);
	mutex_unlock(&context->handshake_mutex);
	return ret;
}

static void esp_sdio_flush_if_traffic(struct esp_adapter *adapter, u8 if_type)
{
	struct esp_sdio_context *context;
	struct sk_buff_head free_q;
	int prio;

	/* Permit host-only queue draining during unbind. */
	context = esp_sdio_adapter_context(adapter);
	if (!context)
		return;

	skb_queue_head_init(&free_q);
	for (prio = 0; prio < MAX_PRIORITY_QUEUES; prio++)
		esp_queue_extract_if(&context->tx_q[prio], &free_q, if_type,
				     &context->tx_pending,
				     &context->queue_items[prio]);

	{
		u32 stateful_bit = if_type == ESP_HCI_IF ? ESP_SDIO_STATEFUL_HCI :
				   if_type == ESP_RCP_IF ? ESP_SDIO_STATEFUL_RCP : 0;

		if (stateful_bit &&
		    (atomic_read(&context->tx_aggr_stateful_mask) & stateful_bit)) {
			wait_event_timeout(context->tx_aggr_stateful_waitq,
				!(atomic_read(&context->tx_aggr_stateful_mask) &
				  stateful_bit),
				msecs_to_jiffies(100));
			if (atomic_read(&context->tx_aggr_stateful_mask) &
			    stateful_bit) {
				esp_restart_firmware(adapter);
			}
		}
	}

	esp_queue_extract_if(&context->rx_q, &free_q, if_type, NULL, NULL);
	skb_queue_purge(&free_q);
}

static const struct esp_if_ops if_ops = {
	.name = "sdio",
	.chipset_mask = BIT_ULL(ESP_FIRMWARE_CHIP_ESP32) | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C6) |
		BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C61) | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32C5),
	.wlan_cap = ESP_WLAN_SDIO_SUPPORT,
	.tx_aggregate_max = ESP_TX_AGGR_SIZE_MAX,
	.tx_aggregate_align = ESP_TX_AGGR_SIZE_ALIGN,
	.read		= read_packet,
	.write		= write_packet,
	.alloc_skb	= esp_sdio_alloc_skb,
	.quiesce_for_fw_reset = esp_sdio_quiesce_for_fw_reset,
	.reinit_after_fw_reset = esp_sdio_reinit_after_fw_reset,
	.reset_target = esp_sdio_reset_target,
	.recover_transport = esp_sdio_recover_transport,
	.note_fw_reset	= esp_sdio_note_fw_reset,
	.flush_if_traffic = esp_sdio_flush_if_traffic,
};

static int get_firmware_data(struct esp_sdio_context *context, bool rebase_rx)
{
	u32 val;
	int ret = 0;

	if (!context || !context->func)
		return -ENODEV;

	/* A successful baseline belongs to this incarnation. Do not let a stale
	 * reset-pending flag rebase a live session later. */
	atomic_inc(&context->tx_epoch);
	atomic_set(&context->need_counter_rebase, 0);
	atomic_set(&context->need_slave_reset, 0);

	ret = esp_sdio_read_u32(context, ESP_SLAVE_PACKET_LEN_REG,
				&val, ACQUIRE_LOCK);
	if (ret)
		return ret;

	val &= ESP_SLAVE_LEN_MASK;
	if (rebase_rx)
		context->rx_byte_count = val;
	esp_info("SDIO RX baseline: consumer=%u producer=%u rebase=%u\n",
		 context->rx_byte_count, val, rebase_rx);

	ret = esp_sdio_baseline_tx_credits(context);
	if (ret)
		return ret;
	esp_info("Tx Pos ======  %d\n", context->tx_buffer_count);

	return ret;
}

static int init_context(struct esp_sdio_context *context)
{
	int ret = 0;

	if (!context || !context->adapter)
		return -ENODEV;

	/*
	 * A freshly bound host must not set its RX consumer to the currently
	 * published PACKET_LEN: that can skip the firmware's already-queued
	 * boot TLV and wrongly force a reboot. Orderly removal sends CLOSE, so
	 * firmware restarts its counters; start consuming at zero. After an
	 * unclean host restart the watchdog escalates to a fresh incarnation.
	 * Get TX credits separately. The accepted boot event later invokes
	 * get_firmware_data() to refresh TX credits without skipping unread RX.
	 */
	context->buf_available = 0;
	context->rx_byte_count = 0;
	{
		int attempt;

		for (attempt = 0; attempt < ESP_SDIO_PROBE_IO_RETRIES; attempt++) {
			ret = esp_sdio_baseline_tx_credits(context);
			if (!ret)
				break;
			esp_warn("Initial SDIO credits unavailable %d (attempt %d/%d)\n",
				 ret, attempt + 1, ESP_SDIO_PROBE_IO_RETRIES);
			if (attempt + 1 < ESP_SDIO_PROBE_IO_RETRIES)
				msleep(20);
		}
	}
	if (ret) {
		/*
		 * Keep the enumerated function bound. The recovery worker can
		 * re-enable the function and establish the first safe baseline;
		 * aborting probe here would leave no automatic retry path.
		 */
		esp_warn("Initial SDIO baseline unavailable; deferring baseline to transport recovery\n");
		atomic_set(&context->need_counter_rebase, 1);
		ret = 0;
	}

	/* RX/TX queue heads were initialized before claim_irq; an immediate
	 * IRQ must not race a second queue initialization. */
	/* Bus type was published before the physical context/IRQ above. */

	return ret;
}

static void esp_sdio_fail_rcp_rx(struct esp_adapter *adapter,
		const char *reason)
{
	if (!adapter || !esp_rcp_fail_closed_required(adapter))
		return;

	esp_err("RCP SDIO RX stream may be truncated: %s; resetting session\n",
		reason);
	esp_restart_firmware(adapter);
}

static struct sk_buff *read_packet(struct esp_adapter *adapter)
{
	u32 len_from_slave, padded_len, data_left, payload_left;
	u32 len_to_read, read_len, num_blocks;
	int ret = 0;
	struct sk_buff *skb;
	u8 *pos;
	struct esp_sdio_context *context;
	struct esp_payload_header *header;
	u16 len, offset, frame_len, aligned_len, pos_in_aggr;

	context = esp_sdio_adapter_context(adapter);
	if (!context) {
		esp_err("Invalid SDIO RX binding\n");
		return NULL;
	}
	skb = skb_dequeue(&(context->rx_q));
	if (skb)
		return skb;

	if (!context || !context->func) {
		esp_err("Invalid context/state\n");
		return NULL;
	}

	sdio_claim_host(context->func);

	data_left = payload_left = len_to_read = read_len = 0;
	len_from_slave = padded_len = num_blocks = 0;

	/* Read length */
	ret = esp_get_len_from_slave(context, &len_from_slave, LOCK_ALREADY_ACQUIRED);

	if (ret) {
		sdio_release_host(context->func);
		return NULL;
	}

	if (!len_from_slave) {
		sdio_release_host(context->func);
		return NULL;
	}

	padded_len = ESP_SDIO_ALIGN_4(len_from_slave);
	if (!context->rx_bounce_buf) {
		esp_err("ESP_SDIO_RX_ERROR: RX bounce buffer missing\n");
		sdio_release_host(context->func);
		return NULL;
	}
	if (padded_len > ESP_HOST_RX_AGGR_SIZE) {
		esp_err("ESP_SDIO_RX_ERROR: aggregate len=%u exceeds bounce %u\n",
			padded_len, ESP_HOST_RX_AGGR_SIZE);
		esp_restart_firmware(context->adapter);
		sdio_release_host(context->func);
		return NULL;
	}

	skb = esp_if_alloc_skb(context->adapter, padded_len);

	if (!skb) {
		esp_err("SKB alloc failed\n");
		atomic_set(&context->rx_pending, 1);
		schedule_delayed_work(&context->rx_len_retry_work,
				      msecs_to_jiffies(10));
		sdio_release_host(context->func);
		return NULL;
	}

	skb_put(skb, padded_len);
	pos = context->rx_bounce_buf;

	data_left = padded_len;
	payload_left = len_from_slave;

	do {
		num_blocks = payload_left/ESP_BLOCK_SIZE;

#if 0
		if (!context->rx_byte_count) {
			start_time = ktime_get_ns();
		}
#endif

		if (num_blocks) {
			len_to_read = num_blocks * ESP_BLOCK_SIZE;
			read_len = len_to_read;
			ret = esp_read_block(context,
					ESP_SLAVE_CMD53_END_ADDR - len_to_read,
					pos, read_len, LOCK_ALREADY_ACQUIRED);
		} else {
			len_to_read = payload_left;
			read_len = ESP_SDIO_ALIGN_4(len_to_read);
			ret = esp_read_block(context,
					ESP_SLAVE_CMD53_END_ADDR - len_to_read,
					pos, read_len, LOCK_ALREADY_ACQUIRED);
		}

		if (ret) {
			if (!test_bit(ESP_FW_RECOVERY_PENDING,
				      &context->adapter->state_flags))
				esp_err("ESP_SDIO_RX_ERROR: data CMD53 read failed ret=%d "
					"blocks=%u payload_len=%u read_len=%u data_left=%u "
					"rx_byte_count=%u state=%d; triggering firmware reset recovery\n",
					ret, num_blocks, len_to_read, read_len, data_left,
					context->rx_byte_count,
					atomic_read(&context->adapter->state));
			esp_restart_firmware(context->adapter);
			dev_kfree_skb(skb);
			skb = NULL;
			sdio_release_host(context->func);
			return NULL;
		}

		data_left -= read_len;
		payload_left -= len_to_read;
		pos += read_len;
		context->rx_byte_count += len_to_read;
		context->rx_byte_count = context->rx_byte_count % ESP_RX_BYTE_MAX;

	} while (data_left > 0);

	sdio_release_host(context->func);
	memcpy(skb->data, context->rx_bounce_buf, padded_len);
	skb_trim(skb, len_from_slave);

	if (len_from_slave < sizeof(*header)) {
		esp_err("ESP_SDIO_RX_ERROR: runt aggregate len=%u header=%zu\n",
			len_from_slave, sizeof(*header));
		esp_restart_firmware(context->adapter);
		dev_kfree_skb(skb);
		return NULL;
	}

	header = (struct esp_payload_header *)skb->data;
	len = esp_wire_le16_to_cpu(header->len);
	offset = esp_wire_le16_to_cpu(header->offset);

	if (len == 0) {
		esp_err("ESP_SDIO_RX_FRAME_ERROR: zero payload len aggregate=%u "
			"offset=%u if=%u pkt=%u rx_byte_count=%u\n",
			len_from_slave, offset, header->if_type,
			header->packet_type, context->rx_byte_count);
		esp_sdio_fail_rcp_rx(context->adapter, "zero payload");
		dev_kfree_skb(skb);
		return NULL;
	}
	if (len > ESP_RX_BUFFER_SIZE || !ESP_OFFSET_VALID(offset)) {
		esp_err("ESP_SDIO_RX_FRAME_ERROR: invalid first frame aggregate=%u "
			"len=%u offset=%u if=%u pkt=%u checksum=0x%04x "
			"rx_byte_count=%u\n",
			len_from_slave, len, offset, header->if_type,
			header->packet_type, esp_wire_le16_to_cpu(header->checksum),
			context->rx_byte_count);
		esp_sdio_fail_rcp_rx(context->adapter, "invalid length/offset");
		dev_kfree_skb(skb);
		return NULL;
	}
	frame_len = len + offset;
	if (!esp_host_wire_span_valid(len, offset, len_from_slave, NULL)) {
		esp_err("ESP_SDIO_RX_FRAME_ERROR: truncated first frame aggregate=%u "
			"len=%u offset=%u frame=%u if=%u pkt=%u "
			"rx_byte_count=%u\n",
			len_from_slave, len, offset, frame_len, header->if_type,
			header->packet_type, context->rx_byte_count);
		esp_sdio_fail_rcp_rx(context->adapter, "truncated frame");
		dev_kfree_skb(skb);
		return NULL;
	}
	aligned_len = (frame_len + 3) & ~3;
	if (aligned_len >= len_from_slave) {
		if (frame_len < skb->len)
			skb_trim(skb, frame_len);
		return skb;
	}

	pos_in_aggr = 0;
	while (pos_in_aggr + sizeof(*header) <= len_from_slave) {
		struct sk_buff *frame_skb = NULL;

		header = (struct esp_payload_header *)(skb->data + pos_in_aggr);
		len = esp_wire_le16_to_cpu(header->len);
		offset = esp_wire_le16_to_cpu(header->offset);
		if (!len && !memchr_inv(header, 0, sizeof(*header)))
			break;
		if (!len) {
			esp_err("ESP_SDIO_RX_FRAME_ERROR: zero payload in aggregate "
				"aggregate=%u pos=%u offset=%u if=%u pkt=%u "
				"rx_byte_count=%u\n",
				len_from_slave, pos_in_aggr, offset, header->if_type,
				header->packet_type, context->rx_byte_count);
			esp_sdio_fail_rcp_rx(context->adapter,
					     "zero payload in aggregate");
			break;
		}
		if (len > ESP_RX_BUFFER_SIZE || !ESP_OFFSET_VALID(offset)) {
			esp_err("ESP_SDIO_RX_FRAME_ERROR: invalid aggregate frame "
				"aggregate=%u pos=%u len=%u offset=%u if=%u pkt=%u "
				"checksum=0x%04x rx_byte_count=%u\n",
				len_from_slave, pos_in_aggr, len, offset,
				header->if_type, header->packet_type,
				esp_wire_le16_to_cpu(header->checksum),
				context->rx_byte_count);
			esp_sdio_fail_rcp_rx(context->adapter,
					     "invalid aggregate length/offset");
			break;
		}
		frame_len = len + offset;
		aligned_len = (frame_len + 3) & ~3;
		if (pos_in_aggr + frame_len > len_from_slave) {
			esp_err("ESP_SDIO_RX_FRAME_ERROR: truncated aggregate frame "
				"aggregate=%u pos=%u len=%u offset=%u frame=%u "
				"if=%u pkt=%u rx_byte_count=%u\n",
				len_from_slave, pos_in_aggr, len, offset, frame_len,
					header->if_type, header->packet_type,
					context->rx_byte_count);
			esp_sdio_fail_rcp_rx(context->adapter,
					     "truncated aggregate frame");
			break;
		}

		frame_skb = esp_if_alloc_skb(adapter, frame_len);
		if (!frame_skb) {
			esp_err("SKB alloc failed for aggregate frame\n");
			esp_sdio_fail_rcp_rx(context->adapter,
					     "aggregate frame allocation failure");
			break;
		}
		skb_put(frame_skb, frame_len);
		memcpy(frame_skb->data, skb->data + pos_in_aggr, frame_len);
		skb_queue_tail(&(context->rx_q), frame_skb);
		pos_in_aggr += aligned_len;
	}

	dev_kfree_skb(skb);
	return skb_dequeue(&(context->rx_q));
}

static int write_packet(struct esp_adapter *adapter, struct sk_buff *skb)
{
	struct esp_sdio_context *context;
	u32 max_pkt_size = ESP_RX_BUFFER_SIZE - sizeof(struct esp_payload_header);
	struct esp_payload_header *payload_header;
	struct esp_skb_cb *cb = NULL;
	u16 cmd_seq = 0;
	u8 cmd_code = 0;
	u32 skb_len;
	uint8_t prio = PRIO_Q_LOW;
	bool raw_tp = false;
	bool is_cmd;
	int ret;

	if (!adapter || READ_ONCE(adapter->if_type) != ESP_IF_TYPE_SDIO) {
		if (skb)
			dev_kfree_skb_any(skb);
		return -ENODEV;
	}
	context = esp_sdio_adapter_context(adapter);
	if (!context ||
	    !skb || !skb->data || !skb->len) {
		esp_err("Invalid args\n");
		if (skb)
			dev_kfree_skb(skb);
		return -EINVAL;
	}

	ret = esp_tx_prepare(skb, max_pkt_size);
	if (ret) {
		H2E_HOST_STATS_INC(context->h2e_host_drop_invalid);
		dev_kfree_skb_any(skb);
		return ret == -EMSGSIZE ? -EPERM : ret;
	}
	payload_header = (struct esp_payload_header *)skb->data;
	skb_len = skb->len;

	if (atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
	    !esp_tx_session_allowed(adapter)) {
		if (!test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
		    !test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))
			esp_err("Drop TX during shutdown: state=%d flags=0x%lx skb_len=%u if=%u pkt=%u\n",
				atomic_read(&adapter->state), adapter->state_flags,
				skb->len, payload_header->if_type,
				payload_header->packet_type);
		dev_kfree_skb(skb);
		return -ENODEV;
	}


#if TEST_RAW_TP
	raw_tp = payload_header->if_type == ESP_TEST_IF;
	if (raw_tp && atomic_read(&context->tx_pending) >= TX_MAX_PENDING_COUNT) {
		esp_raw_tp_queue_pause(context->adapter);
		if (atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
			esp_raw_tp_queue_resume(context->adapter);
		H2E_HOST_STATS_INC(context->h2e_host_drop_queue_full);
		dev_kfree_skb(skb);
		return -EBUSY;
	}
#endif

	cb = (struct esp_skb_cb *)skb->cb;
	if ((payload_header->if_type == ESP_STA_IF ||
	     payload_header->if_type == ESP_AP_IF) &&
	    cb->priv && (atomic_read(&context->tx_pending) >= TX_MAX_PENDING_COUNT)) {
		esp_tx_pause(cb->priv);
		H2E_HOST_STATS_INC(context->h2e_host_drop_queue_full);
		dev_kfree_skb(skb);
		return -EBUSY;
	}

	prio = esp_tx_priority(payload_header->if_type);

	is_cmd = esp_tx_get_cmd_info(skb, &cmd_code, &cmd_seq);

	/* Serialize publication against queue purge and recheck lifecycle after
	 * quiesce has published DISABLED/CLEANUP. If purge already won, this skb
	 * is rejected; if publication won, purge waits for this lock and removes it. */
	spin_lock_bh(&context->tx_q[prio].lock);
	if (atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
	    !esp_tx_session_allowed(adapter)) {
		spin_unlock_bh(&context->tx_q[prio].lock);
		dev_kfree_skb(skb);
		return -ESHUTDOWN;
	}

	atomic_inc(&context->tx_pending);
	__skb_queue_tail(&context->tx_q[prio], skb);
	atomic_inc(&context->queue_items[prio]);
	H2E_HOST_STATS_INC(context->h2e_host_tx_queued);
	spin_unlock_bh(&context->tx_q[prio].lock);

	/* skb ownership belongs to the TX queue after publication. Use only
	 * values cached before the unlock. */
	if (is_cmd)
		esp_dbg("CMD_SDIO_QUEUE code=%u seq=%u skb_len=%u q=%d/%d/%d pending=%d\n",
			cmd_code, cmd_seq, skb_len,
			atomic_read(&context->queue_items[PRIO_Q_HIGH]),
			atomic_read(&context->queue_items[PRIO_Q_MID]),
			atomic_read(&context->queue_items[PRIO_Q_LOW]),
			atomic_read(&context->tx_pending));

#if TEST_RAW_TP
	/* Raw-TP has no netdev private pointer. Publish the pause, then recheck
	 * pending so a concurrent consumer resume that happened just before the
	 * pause cannot leave the producer asleep forever. */
	if (raw_tp && atomic_read(&context->tx_pending) >= TX_MAX_PENDING_COUNT) {
		esp_raw_tp_queue_pause(context->adapter);
		if (atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
			esp_raw_tp_queue_resume(context->adapter);
	}
#endif

	wake_up(&context->tx_waitq);
	return 0;
}

static int is_sdio_write_buffer_available(struct esp_sdio_context *context,
		u32 buf_needed, u32 *available_before_reserve)
{
#define BUFFER_AVAILABLE        1
#define BUFFER_UNAVAILABLE      0

	int ret = 0;
	int retry = MAX_WRITE_RETRIES;

	/*If buffer needed are less than buffer available
	  then only read for available buffer number from slave*/
	if (context->buf_available < buf_needed) {
		while (retry) {
			ret = esp_slave_get_tx_buffer_num(context, &context->buf_available, ACQUIRE_LOCK);
			if (ret) {
				if (available_before_reserve)
					*available_before_reserve = context->buf_available;
				return ret;
			}

			if (context->buf_available < buf_needed) {
				/* Release SDIO and retry after delay. */
				retry--;
				usleep_range(5, 10);
				continue;
			}

			break;
		}
	}

	if (available_before_reserve)
		*available_before_reserve = context->buf_available;

	if (context->buf_available >= buf_needed)
		context->buf_available -= buf_needed;

	if (!retry) {
		/* No buffer available at slave */
		return BUFFER_UNAVAILABLE;
	}

	return BUFFER_AVAILABLE;
}

static bool sdio_cmd_is_current(struct esp_adapter *adapter, u8 cmd_code,
		u16 cmd_seq)
{
	bool is_current_cmd;

	spin_lock_bh(&adapter->cmd_lock);
	is_current_cmd = adapter->cur_cmd && adapter->cur_cmd->cmd_code == cmd_code &&
		adapter->cur_cmd->cmd_seq == cmd_seq &&
		!adapter->cur_cmd->completed;
	spin_unlock_bh(&adapter->cmd_lock);
	return is_current_cmd;
}

static void sdio_fail_abandoned_cmd(struct esp_adapter *adapter, bool has_cmd,
				    u8 cmd_code, u16 cmd_seq, int error,
				    u8 stateful_mask, u32 raw_tp_frames, u32 raw_tp_run_id)
{
	if (!adapter)
		return;
#if TEST_RAW_TP
	if (raw_tp_frames)
		esp_raw_tp_tx_failed_run(adapter, raw_tp_run_id, raw_tp_frames);
#endif
	if (has_cmd && sdio_cmd_is_current(adapter, cmd_code, cmd_seq))
		esp_cmd_transport_failed(adapter, cmd_code, cmd_seq, error);
	if (stateful_mask) {
		struct esp_sdio_context *context = adapter->if_context;
		esp_restart_firmware(adapter);
		if (context) {
			atomic_set(&context->tx_aggr_stateful_mask, 0);
			wake_up(&context->tx_aggr_stateful_waitq);
		}
	}
}

static int tx_process(void *data)
{
	int ret = 0;
	u32 buf_needed = 0;
	u8 *pos = NULL;
	u32 data_left, len_to_send, pad;
	struct sk_buff *tx_skb = NULL;
	struct sk_buff *rcp_commit_skb = NULL;
	struct esp_adapter *adapter = (struct esp_adapter *) data;
	struct esp_sdio_context *context = NULL;
	struct esp_skb_cb *cb = NULL;
	struct esp_payload_header *payload_header = NULL;
	u8 *aggr_buf = NULL;
	u32 aggr_len = 0;
	u32 aggr_frames;
	u32 frame_len = 0;
	u32 credit_available = 0;
	u32 credit_warn_count = 0;
	u32 credit_wait_ms;
	u32 tx_aggr_size;
	u32 raw_tp_frames;
	u32 raw_tp_run_id = 0;
	u32 raw_tp_first_seq;
	u8 aggr_cmd_code = 0;
	u16 aggr_cmd_seq = 0;
	u32 aggr_epoch = 0;
	unsigned long credit_wait_start;
	unsigned long credit_next_warn;
	bool flush_after_pkt = false;
	bool aggr_has_cmd = false;
	u8 aggr_stateful_mask = 0;
	bool drop_stale_cmd = false;
	int prio = -1;
	unsigned long qflags;
#ifdef ESP_DEBUG_STATS
	ktime_t aggr_start, credit_start, write_start;
#endif

	context = adapter->if_context;
	if (!context || !context->tx_aggr_buf) {
		esp_err("SDIO TX aggregate buffer missing\n");
		return -ENOMEM;
	}
	aggr_buf = context->tx_aggr_buf;

	while (!kthread_should_stop()) {
		/* A previous aggregate has reached its CMD53 success/failure
		 * boundary. Only now may the RCP skb destructor return its
		 * per-session outstanding TX credit to userspace. */
		if (rcp_commit_skb) {
			dev_kfree_skb(rcp_commit_skb);
			rcp_commit_skb = NULL;
		}

		if (atomic_read(&context->adapter->state) < ESP_CONTEXT_READY) {
			msleep(10);
			esp_dbg("not ready\n");
			continue;
		}

		tx_aggr_size = adapter->tx_aggr_size ?
			adapter->tx_aggr_size : ESP_HOST_TX_AGGR_SIZE;
		if (!tx_aggr_size || tx_aggr_size > ESP_TX_AGGR_SIZE_MAX)
			tx_aggr_size = ESP_HOST_TX_AGGR_SIZE;

		if (READ_ONCE(adapter->host_sleep)) {
			/* Sleep on this card's queue instead of polling. Retain a
			 * bounded timeout to handle missed resume notifications. */
			wait_event_interruptible_timeout(context->tx_waitq,
				!READ_ONCE(adapter->host_sleep) ||
				kthread_should_stop(),
				msecs_to_jiffies(100));
			continue;
		}

#ifdef ESP_DEBUG_STATS
		aggr_start = ktime_get();
#endif
		aggr_len = 0;
		aggr_frames = 0;
		raw_tp_frames = 0;
		raw_tp_run_id = 0;
		raw_tp_first_seq = 0;
		aggr_has_cmd = false;
		aggr_stateful_mask = 0;
		aggr_cmd_code = 0;
		aggr_cmd_seq = 0;
		drop_stale_cmd = false;
		aggr_epoch = atomic_read(&context->tx_epoch);
		while (aggr_len < tx_aggr_size) {
			prio = -1;
			if (atomic_read(&context->queue_items[PRIO_Q_HIGH]) > 0)
				prio = PRIO_Q_HIGH;
			else if (atomic_read(&context->queue_items[PRIO_Q_MID]) > 0)
				prio = PRIO_Q_MID;
			else if (atomic_read(&context->queue_items[PRIO_Q_LOW]) > 0)
				prio = PRIO_Q_LOW;

			if (prio < 0)
				break;

			/* Take the queue lock for peek, header inspect, and dequeue.
			 * Recovery may sdio_purge_tx_queues() while this kthread is
			 * alive; an unlocked skb_peek() pointer would UAF. */
			spin_lock_irqsave(&context->tx_q[prio].lock, qflags);
			tx_skb = skb_peek(&(context->tx_q[prio]));
			if (!tx_skb) {
				/* Purge can empty the queue after we sampled the
				 * counter. Never extra-dec: that wraps to ~0 and
				 * livelocks wait_event. The counter is owned by
				 * this lock together with enqueue. */
				atomic_set(&context->queue_items[prio], 0);
				spin_unlock_irqrestore(&context->tx_q[prio].lock, qflags);
				esp_err("SDIO_TX_QUEUE_DESYNC prio=%d counters=%d/%d/%d pending=%d\n",
					prio,
					atomic_read(&context->queue_items[PRIO_Q_HIGH]),
					atomic_read(&context->queue_items[PRIO_Q_MID]),
					atomic_read(&context->queue_items[PRIO_Q_LOW]),
					atomic_read(&context->tx_pending));
				continue;
			}

			/* Even internally queued frames can be truncated during an
			 * error path. Do not touch the wire header until the skb
			 * covers it; keep the queue counter under the same lock. */
			if (unlikely(tx_skb->len < sizeof(struct esp_payload_header))) {
				u32 short_len = tx_skb->len;

				tx_skb = __skb_dequeue(&context->tx_q[prio]);
				if (tx_skb)
					atomic_dec(&context->queue_items[prio]);
				spin_unlock_irqrestore(&context->tx_q[prio].lock, qflags);
				esp_err("Drop short SDIO TX frame: skb_len=%u\n",
					short_len);
				H2E_HOST_STATS_INC(context->h2e_host_drop_truncated);
				if (tx_skb) {
					if (atomic_read(&context->tx_pending))
						atomic_dec(&context->tx_pending);
					dev_kfree_skb(tx_skb);
					tx_skb = NULL;
				}
				continue;
			}

			payload_header = (struct esp_payload_header *)tx_skb->data;
			if (!ESP_OFFSET_VALID(esp_wire_le16_to_cpu(payload_header->offset)) ||
			    !esp_wire_le16_to_cpu(payload_header->len)) {
				u16 drop_len = esp_wire_le16_to_cpu(payload_header->len);
				u16 drop_off = esp_wire_le16_to_cpu(payload_header->offset);

				tx_skb = __skb_dequeue(&(context->tx_q[prio]));
				if (tx_skb)
					atomic_dec(&context->queue_items[prio]);
				spin_unlock_irqrestore(&context->tx_q[prio].lock, qflags);
				esp_err("Drop invalid tx pkt: len=%d offset=%d\n",
					drop_len, drop_off);
				H2E_HOST_STATS_INC(context->h2e_host_drop_invalid);
				if (tx_skb) {
					if (atomic_read(&context->tx_pending))
						atomic_dec(&context->tx_pending);
					dev_kfree_skb(tx_skb);
					tx_skb = NULL;
				}
				continue;
			}
			frame_len = esp_wire_le16_to_cpu(payload_header->offset) +
				esp_wire_le16_to_cpu(payload_header->len);
			if (frame_len > tx_skb->len) {
				u32 drop_frame_len = frame_len;
				u32 drop_skb_len = tx_skb->len;

				tx_skb = __skb_dequeue(&(context->tx_q[prio]));
				if (tx_skb)
					atomic_dec(&context->queue_items[prio]);
				spin_unlock_irqrestore(&context->tx_q[prio].lock, qflags);
				esp_err("Drop truncated tx pkt: frame_len=%d skb_len=%d\n",
					drop_frame_len, drop_skb_len);
				H2E_HOST_STATS_INC(context->h2e_host_drop_truncated);
				if (tx_skb) {
					if (atomic_read(&context->tx_pending))
						atomic_dec(&context->tx_pending);
					dev_kfree_skb(tx_skb);
					tx_skb = NULL;
				}
				continue;
			}
			/* Never combine raw frames from different runs under one completion. */
#if TEST_RAW_TP
			if (payload_header->if_type == ESP_TEST_IF && raw_tp_frames &&
			    esp_raw_tp_skb_run_id(tx_skb) != raw_tp_run_id) {
				spin_unlock_irqrestore(&context->tx_q[prio].lock, qflags);
				break;
			}
#endif
			len_to_send = (frame_len + 3) & ~3;
			flush_after_pkt = esp_tx_get_cmd_info(tx_skb, &aggr_cmd_code,
					&aggr_cmd_seq) ||
				payload_header->if_type == ESP_RCP_IF ||
				(prio == PRIO_Q_LOW &&
				 esp_wire_le16_to_cpu(payload_header->len) <=
				 ESP_HOST_TX_LATENCY_BYPASS_SIZE);
			if (flush_after_pkt && aggr_len) {
				spin_unlock_irqrestore(&context->tx_q[prio].lock, qflags);
				break;
			}
			if (aggr_len + len_to_send > tx_aggr_size) {
				spin_unlock_irqrestore(&context->tx_q[prio].lock, qflags);
				break;
			}

			if (payload_header->if_type == ESP_HCI_IF)
				aggr_stateful_mask |= ESP_SDIO_STATEFUL_HCI;
			else if (payload_header->if_type == ESP_RCP_IF)
				aggr_stateful_mask |= ESP_SDIO_STATEFUL_RCP;
			if (aggr_stateful_mask)
				atomic_set(&context->tx_aggr_stateful_mask,
					   aggr_stateful_mask);

			tx_skb = __skb_dequeue(&(context->tx_q[prio]));
			if (tx_skb)
				atomic_dec(&context->queue_items[prio]);
			spin_unlock_irqrestore(&context->tx_q[prio].lock, qflags);
			if (!tx_skb)
				continue;

			if (atomic_read(&context->tx_pending))
				atomic_dec(&context->tx_pending);
			if (esp_tx_get_cmd_info(tx_skb, &aggr_cmd_code, &aggr_cmd_seq)) {
				if (!sdio_cmd_is_current(adapter, aggr_cmd_code,
						aggr_cmd_seq)) {
					esp_err("CMD_SDIO_DROP_STALE_BEFORE_AGGR code=%u seq=%u\n",
						aggr_cmd_code, aggr_cmd_seq);
					dev_kfree_skb(tx_skb);
					tx_skb = NULL;
					continue;
				}
				aggr_has_cmd = true;
			}

			/* Resume ordinary netdev traffic independently from the raw test
			 * producer; raw throughput packets intentionally have no priv. */
			cb = (struct esp_skb_cb *)tx_skb->cb;
			if ((payload_header->if_type == ESP_STA_IF ||
			     payload_header->if_type == ESP_AP_IF) &&
			    cb->priv &&
			    atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
				esp_tx_resume(cb->priv);
#if TEST_RAW_TP
			if ((esp_sdio_raw_tp_mode(context) & ESP_TEST_RAW_TP_HOST_TO_ESP) &&
			    atomic_read(&context->tx_pending) < TX_RESUME_THRESHOLD)
				esp_raw_tp_queue_resume(context->adapter);
#endif

			memcpy(aggr_buf + aggr_len, tx_skb->data, frame_len);
#if TEST_RAW_TP
			if (payload_header->if_type == ESP_TEST_IF &&
			    (esp_sdio_raw_tp_mode(context) & ESP_TEST_RAW_TP_HOST_TO_ESP)) {
				struct esp_payload_header *aggr_header =
					(struct esp_payload_header *)(aggr_buf + aggr_len);
				u16 offset = esp_wire_le16_to_cpu(aggr_header->offset);

				if (offset + sizeof(struct raw_tp_packet) <= frame_len) {
					struct raw_tp_packet *tp_pkt =
						(struct raw_tp_packet *)(aggr_buf + aggr_len + offset);
					raw_tp_run_id = esp_wire_le32_to_cpu(tp_pkt->run_id);
					if (!raw_tp_frames)
						raw_tp_first_seq = esp_wire_le32_to_cpu(tp_pkt->seq);
				}
				/* The producer's sequence and payload remain immutable. */
				if (adapter->capabilities & ESP_CHECKSUM_ENABLED) {
					aggr_header->checksum = 0;
					aggr_header->checksum = esp_wire_cpu_to_le16(compute_checksum(
						aggr_buf + aggr_len, frame_len));
				}
				raw_tp_frames++;
			}
#endif
			if (len_to_send > frame_len)
				memset(aggr_buf + aggr_len + frame_len, 0,
				       len_to_send - frame_len);
			aggr_len += len_to_send;
			aggr_frames++;
			if (payload_header->if_type == ESP_RCP_IF) {
				/* RCP always forces an aggregate flush, so there can
				 * be at most one RCP skb in this aggregate. Keep its
				 * refcounted destructor pending across token waits
				 * and the physical write/commit-ambiguous recovery. */
				WARN_ON_ONCE(rcp_commit_skb);
				rcp_commit_skb = tx_skb;
			} else {
				dev_kfree_skb(tx_skb);
			}
			tx_skb = NULL;
			if (flush_after_pkt)
				break;
		}

		if (!aggr_len) {
			/* No TX work pending: block waiting for an enqueue wakeup
			 * instead of polling every 10-20ms. A short timeout acts as
			 * a safety net in case a wakeup is missed. */
			wait_event_interruptible_timeout(context->tx_waitq,
				atomic_read(&context->queue_items[PRIO_Q_HIGH]) > 0 ||
				atomic_read(&context->queue_items[PRIO_Q_MID]) > 0 ||
				atomic_read(&context->queue_items[PRIO_Q_LOW]) > 0 ||
				kthread_should_stop(),
				usecs_to_jiffies(10000));
			continue;
		}
		if (aggr_has_cmd)
			esp_dbg("CMD_SDIO_AGGR_READY code=%u seq=%u len=%u frames=%u\n",
				aggr_cmd_code, aggr_cmd_seq, aggr_len, aggr_frames);
		H2E_HOST_STATS_TIME_ADD(context->h2e_host_time_aggr_us, aggr_start);

		buf_needed = (aggr_len + tx_aggr_size - 1) / tx_aggr_size;

		/* If SDIO slave buffer is available to write then only write data,
		 * else wait till buffer is available. */
#ifdef ESP_DEBUG_STATS
		credit_start = ktime_get();
#endif
		credit_wait_start = jiffies;
		credit_next_warn = credit_wait_start +
			msecs_to_jiffies(ESP_SDIO_TX_STALL_WARN_MS);
		credit_warn_count = 0;
		do {
			if (aggr_has_cmd && !sdio_cmd_is_current(adapter,
					aggr_cmd_code, aggr_cmd_seq)) {
				drop_stale_cmd = true;
				break;
			}
			if (kthread_should_stop() || READ_ONCE(adapter->host_sleep) ||
			    atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
			    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
				break;
			ret = is_sdio_write_buffer_available(context, buf_needed,
					&credit_available);
			if (ret > 0)
				break;
			if (ret < 0) {
				esp_sdio_request_transport_recovery(context);
				break;
			}
			H2E_HOST_STATS_INC(context->h2e_host_no_credit_waits);

			/* A lost firmware credit update must not permanently block
			 * this adapter's TX worker or its refcounted RCP in-flight
			 * buffers. Force the ordinary transport recovery state
			 * machine after a bounded wait; another adapter remains
			 * completely unaffected by this timeout. */
			if (time_after_eq(jiffies, credit_wait_start +
				    msecs_to_jiffies(ESP_SDIO_TX_STALL_RECOVERY_MS))) {
				esp_err("ESP_SDIO_TX_CREDIT_TIMEOUT: waited=%ums needed=%u available=%u aggr_len=%u\n",
					jiffies_to_msecs(jiffies - credit_wait_start),
					buf_needed, credit_available, aggr_len);
				ret = -ETIMEDOUT;
				esp_sdio_request_transport_recovery(context);
				break;
			}

			if (time_after_eq(jiffies, credit_next_warn)) {
				credit_warn_count++;
				credit_wait_ms = jiffies_to_msecs(jiffies -
					credit_wait_start);
				credit_next_warn = jiffies +
					msecs_to_jiffies(ESP_SDIO_TX_STALL_WARN_MS);
				esp_err("ESP_SDIO_TX_STALL: waited=%ums reason=%s "
					"token_ret=%d needed=%u available=%u "
					"aggr_len=%u tx_buffer_count=%u tx_pending=%d "
					"queues=%d/%d/%d\n",
					credit_wait_ms,
					ret < 0 ? "token-read-error" : "no-credit",
					ret, buf_needed, credit_available, aggr_len,
					context->tx_buffer_count,
					atomic_read(&context->tx_pending),
					atomic_read(&context->queue_items[PRIO_Q_HIGH]),
					atomic_read(&context->queue_items[PRIO_Q_MID]),
					atomic_read(&context->queue_items[PRIO_Q_LOW]));
			}
			usleep_range(10, 20);
		} while (!kthread_should_stop());
		H2E_HOST_STATS_TIME_ADD(context->h2e_host_time_credit_us, credit_start);
		if (kthread_should_stop()) {
			sdio_fail_abandoned_cmd(adapter, aggr_has_cmd,
					aggr_cmd_code, aggr_cmd_seq, -ESHUTDOWN,
					aggr_stateful_mask, raw_tp_frames, raw_tp_run_id);
			break;
		}
		if (drop_stale_cmd) {
			esp_err("CMD_SDIO_DROP_STALE_CREDIT_WAIT code=%u seq=%u waited_ms=%u needed=%u available=%u\n",
				aggr_cmd_code, aggr_cmd_seq,
				jiffies_to_msecs(jiffies - credit_wait_start),
				buf_needed, credit_available);
			sdio_fail_abandoned_cmd(adapter, false, 0, 0, -ETIMEDOUT,
					aggr_stateful_mask, raw_tp_frames, raw_tp_run_id);
			context->buf_available = 0;
			continue;
		}
		if (atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
		    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) ||
		    ret < 0) {
			sdio_fail_abandoned_cmd(adapter, aggr_has_cmd,
					aggr_cmd_code, aggr_cmd_seq,
					ret < 0 ? ret : -EIO,
					aggr_stateful_mask, raw_tp_frames, raw_tp_run_id);
			context->buf_available = 0;
			continue;
		}
		if (credit_warn_count) {
			credit_wait_ms = jiffies_to_msecs(jiffies -
				credit_wait_start);
			esp_warn("ESP_SDIO_TX_RECOVERED: credits available after "
				"%ums needed=%u available=%u tx_buffer_count=%u\n",
				credit_wait_ms, buf_needed,
				credit_available, context->tx_buffer_count);
		}

		pos = aggr_buf;
		data_left = len_to_send = 0;

		data_left = aggr_len;
		pad = (ESP_BLOCK_SIZE - (data_left % ESP_BLOCK_SIZE)) %
			ESP_BLOCK_SIZE;
		if (pad)
			memset(aggr_buf + aggr_len, 0, pad);
		data_left += pad;

		if (aggr_has_cmd && !sdio_cmd_is_current(adapter,
				aggr_cmd_code, aggr_cmd_seq)) {
			esp_err("CMD_SDIO_DROP_STALE_BEFORE_CMD53 code=%u seq=%u\n",
				aggr_cmd_code, aggr_cmd_seq);
			/* The credit cache was reserved above, but this aggregate is not
			 * written. Force the next TX to refresh authoritative TOKEN state. */
			sdio_fail_abandoned_cmd(adapter, false, 0, 0, -EIO,
					aggr_stateful_mask, raw_tp_frames, raw_tp_run_id);
			context->buf_available = 0;
			continue;
		}

#ifdef ESP_DEBUG_STATS
		write_start = ktime_get();
#endif
		if (kthread_should_stop() ||
		    atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
		    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) ||
		    atomic_read(&context->tx_epoch) != aggr_epoch) {
			sdio_fail_abandoned_cmd(adapter, aggr_has_cmd,
					aggr_cmd_code, aggr_cmd_seq,
					kthread_should_stop() ? -ESHUTDOWN : -EIO,
					aggr_stateful_mask, raw_tp_frames, raw_tp_run_id);
			context->buf_available = 0;
			continue;
		}

		if (!context->func) {
			sdio_fail_abandoned_cmd(adapter, aggr_has_cmd,
					aggr_cmd_code, aggr_cmd_seq, -ENODEV,
					aggr_stateful_mask, raw_tp_frames, raw_tp_run_id);
			context->buf_available = 0;
			continue;
		}

		atomic_set(&context->tx_in_flight, 1);
		smp_mb();
		sdio_claim_host(context->func);
		if (kthread_should_stop() || READ_ONCE(adapter->host_sleep) ||
		    atomic_read(&adapter->state) < ESP_CONTEXT_READY ||
		    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) ||
		    atomic_read(&context->tx_epoch) != aggr_epoch) {
			sdio_release_host(context->func);
			smp_mb();
			atomic_set(&context->tx_in_flight, 0);
			sdio_fail_abandoned_cmd(adapter, aggr_has_cmd,
					aggr_cmd_code, aggr_cmd_seq, -EAGAIN,
					aggr_stateful_mask, raw_tp_frames, raw_tp_run_id);
			context->buf_available = 0;
			continue;
		}
		do {
			len_to_send = data_left;
			ret = esp_sdio_write_block_guard(context, ESP_SLAVE_CMD53_END_ADDR - len_to_send,
					pos, (len_to_send + 3) & (~3), LOCK_ALREADY_ACQUIRED);

			if (ret) {
				esp_err("ESP_SDIO_TX_ERROR: CMD53 write failed ret=%d "
					"write_len=%u data_left=%u aggr_len=%u "
					"buf_needed=%u tx_buffer_count=%u\n",
					ret, len_to_send, data_left, aggr_len,
					buf_needed, context->tx_buffer_count);
				H2E_HOST_STATS_INC(context->h2e_host_write_fail);
				break;
			}

			data_left -= len_to_send;
			pos += len_to_send;
		} while (data_left);

		if (!ret) {
			context->tx_buffer_count += buf_needed;
			context->tx_buffer_count = context->tx_buffer_count % ESP_TX_BUFFER_MAX;
		}
		sdio_release_host(context->func);
		smp_mb();
		atomic_set(&context->tx_in_flight, 0);
		H2E_HOST_STATS_TIME_ADD(context->h2e_host_time_write_us, write_start);

		if (ret) {
			/* drop the packet */
#if TEST_RAW_TP
			if (raw_tp_frames) {
				esp_raw_tp_tx_failed_run(context->adapter, raw_tp_run_id, raw_tp_frames);
				esp_err("RAW_TP_TX_FAILED: first_seq=%u frames=%u "
					"CMD53_ret=%d\n", raw_tp_first_seq,
					raw_tp_frames, ret);
			}
#endif
			if (aggr_stateful_mask) {
				esp_restart_firmware(adapter);
				aggr_stateful_mask = 0;
				atomic_set(&context->tx_aggr_stateful_mask, 0);
				wake_up(&context->tx_aggr_stateful_waitq);
			}
			if (aggr_has_cmd) {
				esp_sdio_request_fw_reset_recovery(context);
				esp_cmd_transport_failed(adapter, aggr_cmd_code,
						aggr_cmd_seq, ret);
				esp_request_firmware_restart(adapter);
			} else {
				esp_sdio_request_slave_reset(context);
			}
			continue;
		}

		if (aggr_stateful_mask) {
			aggr_stateful_mask = 0;
			atomic_set(&context->tx_aggr_stateful_mask, 0);
			wake_up(&context->tx_aggr_stateful_waitq);
		}

#if TEST_RAW_TP
		if (raw_tp_frames)
			esp_raw_tp_tx_complete(context->adapter, raw_tp_run_id, raw_tp_frames);
#endif
		if (aggr_has_cmd)
			esp_dbg("CMD_SDIO_CMD53_OK code=%u seq=%u len=%u buffers=%u tx_count=%u\n",
				aggr_cmd_code, aggr_cmd_seq, aggr_len + pad,
				buf_needed, context->tx_buffer_count);
		H2E_HOST_STATS_ADD(context->h2e_host_tx_sent, aggr_frames);
		print_h2e_host_stats(context);
	}

	/* kthread_stop() may break out of the loop with an aggregate that
	 * was never submitted. Still release its RCP TX lifetime reference. */
	if (rcp_commit_skb)
		dev_kfree_skb(rcp_commit_skb);
	return 0;
}

static struct esp_sdio_context *init_sdio_func(struct sdio_func *func,
		struct esp_sdio_context *context, int *sdio_ret)
{
	int ret = 0;

	if (!func || !context || !context->adapter) {
		if (sdio_ret)
			*sdio_ret = -EINVAL;
		return NULL;
	}

	context->func = func;

	/* Allocate only the bulk CMD53 buffers. Register accesses use the MMC
	 * core's per-function DMA-able scratch buffer through sdio_readl/writel. */
	context->tx_aggr_buf = (u8 *)__get_free_pages(
		ESP_SDIO_BULK_GFP | __GFP_ZERO, get_order(ESP_TX_AGGR_SIZE_MAX));
	context->rx_bounce_buf = (u8 *)__get_free_pages(
		ESP_SDIO_BULK_GFP, get_order(ESP_HOST_RX_AGGR_SIZE));
	if (!context->tx_aggr_buf || !context->rx_bounce_buf) {
		esp_err("Failed to allocate page-backed SDIO bulk buffers\n");
		if (sdio_ret)
			*sdio_ret = -ENOMEM;
		esp_sdio_free_dma_bufs(context);
		context->func = NULL;
		return NULL;
	}
	atomic_set(&context->rx_pending, 0);
	atomic_set(&context->tx_epoch, 0);
	context->rx_len_retry_count = 0;
	context->irq_claimed = false;
	INIT_DELAYED_WORK(&context->rx_len_retry_work, esp_sdio_rx_len_retry_work);
	init_waitqueue_head(&context->tx_waitq);
	atomic_set(&context->tx_aggr_stateful_mask, 0);
	init_waitqueue_head(&context->tx_aggr_stateful_waitq);

	sdio_claim_host(func);

	/* Enable Function */
	ret = sdio_enable_func(func);
	if (ret) {
		esp_err("sdio_enable_func ret: %d\n", ret);
		if (sdio_ret)
			*sdio_ret = ret;
		sdio_release_host(func);
		cancel_delayed_work_sync(&context->rx_len_retry_work);
		esp_sdio_free_dma_bufs(context);
		context->func = NULL;
		return NULL;
	}

	ret = sdio_set_block_size(func, ESP_BLOCK_SIZE);
	if (ret) {
		esp_err("sdio_set_block_size ret: %d\n", ret);
		sdio_disable_func(func);
		if (sdio_ret)
			*sdio_ret = ret;
		sdio_release_host(func);
		cancel_delayed_work_sync(&context->rx_len_retry_work);
		esp_sdio_free_dma_bufs(context);
		context->func = NULL;
		return NULL;
	}

	/* IRQ may arrive before claim_irq() returns; publish context first. */
	sdio_set_drvdata(func, context);
	/* Register IRQ */
	ret = sdio_claim_irq(func, esp_handle_isr);
	if (ret) {
		esp_err("sdio_claim_irq ret: %d\n", ret);
		sdio_set_drvdata(func, NULL);
		sdio_disable_func(func);

		if (sdio_ret)
			*sdio_ret = ret;
		sdio_release_host(func);
		cancel_delayed_work_sync(&context->rx_len_retry_work);
		esp_sdio_free_dma_bufs(context);
		context->func = NULL;
		return NULL;
	}
	context->irq_claimed = true;

	sdio_release_host(func);

	return context;
}

static int esp_probe(struct sdio_func *func,
			 const struct sdio_device_id *id)
{
	struct esp_sdio_context *context = NULL;
	int q;
	int ret = 0;

	if (func->num != 1)
		return -ENODEV;

	esp_info("ESP network device detected\n");

	context = kzalloc(sizeof(*context), GFP_KERNEL);
	if (!context)
		return -ENOMEM;
	/* The IRQ can run inside sdio_claim_irq() before probe returns. */
	for (q = 0; q < MAX_PRIORITY_QUEUES; q++) {
		skb_queue_head_init(&context->tx_q[q]);
		atomic_set(&context->queue_items[q], 0);
	}
	skb_queue_head_init(&context->rx_q);
	INIT_LIST_HEAD(&context->binding_node);
	context->func = func;
	context->binding_card = func->card;
	ret = esp_sdio_claim_binding(context, func);
	if (ret)
		goto fail_context;
	context->sdio_clk_mhz = READ_ONCE(sdio_default_clk_mhz);
	mutex_init(&context->handshake_mutex);
	atomic_set(&context->tx_pending, 0);
	atomic_set(&context->tx_in_flight, 0);
	/* The SDIO IRQ may arrive during sdio_claim_irq(). Ensure it sees
	 * the exact bus and operations whenever it observes a non-NULL ctx. */
	esp_publish_transport(context->adapter, ESP_IF_TYPE_SDIO, &if_ops, context);

	if (!init_sdio_func(func, context, &ret)) {
		ret = ret ? ret : -EINVAL;
		goto fail_context;
	}

	if (context->sdio_clk_mhz) {
		struct mmc_host *host = func->card->host;
		u32 hz = context->sdio_clk_mhz * NUMBER_1M;
		/* Expansion of mmc_set_clock that isn't exported */
		if (hz < host->f_min)
			hz = host->f_min;
		if (hz > host->f_max)
			hz = host->f_max;
		sdio_claim_host(func);
		context->original_host_clock_hz = host->ios.clock;
		context->applied_host_clock_hz = hz;
		context->host_clock_overridden =
			context->original_host_clock_hz != hz;
		if (context->host_clock_overridden) {
			host->ios.clock = hz;
			host->ops->set_ios(host, &host->ios);
		}
		sdio_release_host(func);
	}

	ret = init_context(context);
	if (ret)
		goto fail_initialized;

	/*
	 * Production targeting is part of a successful binding. Publish it before
	 * starting the TX thread so a late probe failure has no live thread to
	 * drain, while the existing IRQ/error unwind can still retire an early
	 * BOOT that raced registration.
	 */
	context->adapter->dev = &func->dev;
	ret = esp_register_device_identity(context->adapter);
	if (ret) {
		dev_err(&func->dev,
			"Unable to publish mandatory Hosted sysfs identity: %d\n", ret);
		goto fail_initialized;
	}

	context->tx_thread = kthread_run(tx_process, context->adapter,
					      "esp_TX%d", context->adapter->instance_id);

	if (IS_ERR(context->tx_thread)) {
		ret = PTR_ERR(context->tx_thread);
		esp_err("Failed to create esp_sdio TX thread: %d\n", ret);
		context->tx_thread = NULL;
		goto fail_initialized;
	}

	atomic_set(&context->adapter->state, ESP_CONTEXT_RX_READY);

	if (atomic_read(&context->need_counter_rebase)) {
		/*
		 * No firmware session has been accepted yet, and the initial
		 * producer/token baseline could not be read reliably. Ordinary
		 * transport resync can otherwise loop on OPEN forever against a
		 * stale live firmware session. Reincarnate firmware explicitly and
		 * start host counters from the reset baseline.
		 */
		esp_warn("Initial SDIO baseline unavailable; restarting firmware for a clean baseline\n");
		context->rx_byte_count = 0;
		context->tx_buffer_count = 0;
		context->buf_available = 0;
		esp_restart_firmware(context->adapter);
		esp_binding_probe_complete(context->adapter);
		return 0;
	}

	ret = esp_sdio_generate_slave_intr(context, BIT(ESP_OPEN_DATA_PATH));
	if (ret) {
		/*
		 * OPEN may have reached firmware even when the host observes an I/O
		 * error. Before the first accepted boot TLV there is no established
		 * session to preserve, so restart firmware rather than repeatedly
		 * probing an ambiguous/stale session.
		 */
		esp_err("Initial OPEN_DATA_PATH failed %d; restarting firmware\n",
			ret);
		context->rx_byte_count = 0;
		context->tx_buffer_count = 0;
		context->buf_available = 0;
		esp_restart_firmware(context->adapter);
		esp_binding_probe_complete(context->adapter);
		return 0;
	}

	/* Wait for the boot TLV without publishing recovery/quarantine state.
	 * If firmware is left in an old session after an unclean host restart,
	 * the watchdog escalates to CLOSE_DATA_PATH and a fresh incarnation. */
	esp_arm_fw_recovery_work(context->adapter, ESP_FW_RECOVERY_WATCHDOG_MS, false);
	esp_dbg("ESP SDIO probe completed (RX bounce %u bytes)\n",
		ESP_HOST_RX_AGGR_SIZE);
	esp_binding_probe_complete(context->adapter);

	return ret;

fail_initialized:
	esp_sdio_release_context(context, false);
	return ret;

fail_context:
	return esp_sdio_fail_probe(context, ret);
}

static int esp_suspend_inner(struct device *dev)
{
	struct sdio_func *func = NULL;
	struct esp_sdio_context *context = NULL;
	int ret;

	if (!dev) {
		esp_info("Failed to inform ESP that host is suspending\n");
		return -1;
	}

	func = dev_to_sdio_func(dev);

	esp_info("----> Host Suspend\n");

	context = sdio_get_drvdata(func);

	if (!context) {
		esp_info("Failed to inform ESP that host is suspending\n");
		return -1;
	}

	WRITE_ONCE(context->adapter->host_sleep, 1);
	smp_mb();
	{
		int wait_iter = 0;
		while (atomic_read(&context->tx_in_flight) && wait_iter < 100) {
			usleep_range(1000, 2000);
			wait_iter++;
		}
		if (atomic_read(&context->tx_in_flight))
			esp_warn("SDIO suspend: tx_in_flight active after wait\n");
	}
	msleep(1000);

	ret = esp_sdio_handshake_slave_reset(context, ESP_POWER_SAVE_ON);
	if (ret) {
		esp_err("SDIO suspend: PS_ON handshake failed %d; quarantining and recovering\n", ret);
		WRITE_ONCE(context->adapter->host_sleep, 0);
		smp_mb();
		esp_restart_firmware(context->adapter);
		return ret;
	}

	ret = sdio_set_host_pm_flags(func, MMC_PM_KEEP_POWER);
	if (ret) {
		esp_err("SDIO suspend: MMC_PM_KEEP_POWER failed %d; unwinding\n", ret);
		WRITE_ONCE(context->adapter->host_sleep, 0);
		smp_mb();
		if (esp_sdio_handshake_slave_reset(context, ESP_POWER_SAVE_OFF)) {
			esp_restart_firmware(context->adapter);
		}
		return ret;
	}
#if 0
	/* Enale OOB IRQ and host wake up */
	enable_irq(SDIO_OOB_IRQ);
	enable_irq_wake(SDIO_OOB_IRQ);
#endif
	return 0;
}

static int esp_resume_inner(struct device *dev)
{
	struct sdio_func *func = NULL;
	struct esp_sdio_context *context = NULL;
	int ret;

	if (!dev) {
		esp_info("Failed to inform ESP that host is awake\n");
		return -1;
	}

	func = dev_to_sdio_func(dev);

	esp_info("-----> Host Awake\n");
#if 0
	/* Host woke up.. Disable OOB IRQ */
	disable_irq_wake(SDIO_OOB_IRQ);
	disable_irq(SDIO_OOB_IRQ);
#endif


	context = sdio_get_drvdata(func);

	if (!context) {
		esp_info("Failed to inform ESP that host is awake\n");
		return -1;
	}

	ret = esp_sdio_handshake_slave_reset(context, ESP_POWER_SAVE_OFF);
	if (ret) {
		esp_err("SDIO resume: PS_OFF handshake failed %d; quarantining and recovering\n", ret);
		WRITE_ONCE(context->adapter->host_sleep, 0);
		smp_mb();
		esp_restart_firmware(context->adapter);
		return ret;
	}

	context->buf_available = 0;
	ret = get_firmware_data(context, true);
	if (ret) {
		esp_err("SDIO resume: counter baseline failed %d; quarantining and recovering\n", ret);
		WRITE_ONCE(context->adapter->host_sleep, 0);
		smp_mb();
		esp_restart_firmware(context->adapter);
		return ret;
	}
	WRITE_ONCE(context->adapter->host_sleep, 0);
	smp_mb();
	wake_up(&context->tx_waitq);
	return 0;
}


static int esp_suspend(struct device *dev)
{
	struct esp_sdio_context *context;
	int ret;

	if (!dev)
		return -ENODEV;
	context = sdio_get_drvdata(dev_to_sdio_func(dev));
	if (!context)
		return -ENODEV;
	/* Keep this function's PM transition private to its SDIO function. */
	mutex_lock(&context->handshake_mutex);
	ret = esp_suspend_inner(dev);
	mutex_unlock(&context->handshake_mutex);
	return ret;
}

static int esp_resume(struct device *dev)
{
	struct esp_sdio_context *context;
	int ret;

	if (!dev)
		return -ENODEV;
	context = sdio_get_drvdata(dev_to_sdio_func(dev));
	if (!context)
		return -ENODEV;
	/* PS_OFF owns this function's generation through matching DONE. */
	mutex_lock(&context->handshake_mutex);
	ret = esp_resume_inner(dev);
	mutex_unlock(&context->handshake_mutex);
	return ret;
}

static const struct dev_pm_ops esp_pm_ops = {
	.suspend = esp_suspend,
	.resume = esp_resume,
};

static const struct of_device_id esp_sdio_of_match[] = {
	{ .compatible = "espressif,esp_sdio", },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, esp_sdio_of_match);

/* SDIO driver structure to be registered with kernel */
static struct sdio_driver esp_sdio_driver = {
	.name		= KBUILD_MODNAME,
	.id_table	= esp_devices,
	.probe		= esp_probe,
	.remove		= esp_remove,
	.drv = {
		.name = KBUILD_MODNAME,
		.owner = THIS_MODULE,
		.pm = &esp_pm_ops,
		.of_match_table = esp_sdio_of_match,
	},
};

int esp_sdio_init_interface_layer(u32 speed)
{

	/* The context is now allocated by probe, not by module init. */
	if (speed > ESP_SDIO_MAX_CLK_MHZ) {
		esp_warn("Requested SDIO clock %u MHz exceeds supported maximum %u MHz; capping\n",
			 speed, ESP_SDIO_MAX_CLK_MHZ);
		speed = ESP_SDIO_MAX_CLK_MHZ;
	}
	WRITE_ONCE(sdio_default_clk_mhz, speed);

	return sdio_register_driver(&esp_sdio_driver);
}


void esp_sdio_deinit_interface_layer(void)
{
	sdio_unregister_driver(&esp_sdio_driver);
}
