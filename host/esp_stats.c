// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */

#include "utils.h"
#include "esp_stats.h"
#include "esp_kernel_port.h"
#include "esp_if.h"

#if TEST_RAW_TP

#include "esp_api.h"
#include <linux/timer.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/random.h>

/* Linux 6.15 removed the legacy del_timer_sync() spelling. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
#define esp_del_timer_sync timer_delete_sync
#else
#define esp_del_timer_sync del_timer_sync
#endif

/* All synthetic-throughput state is session-owned. */
struct esp_raw_tp_state {
	struct esp_adapter *adapter;
	struct task_struct *raw_tp_tx_thread;
	struct timer_list log_raw_tp_stats_timer;
	u8 log_raw_tp_stats_timer_running;
	atomic_long_t test_raw_tp_len;
	u32 raw_tp_timer_count;
	u64 raw_tp_last_stats_ns;
	atomic_t raw_tp_tx_seq;
	u32 raw_tp_tx_seq_local;
	spinlock_t raw_tp_rx_stats_lock;
	u32 raw_tp_rx_expected_seq;
	u64 raw_tp_rx_window;
	u32 host_raw_tp_run_id;
	unsigned long raw_tp_rx_total;
	unsigned long raw_tp_rx_lost;
	unsigned long raw_tp_rx_dup;
	unsigned long raw_tp_rx_reorder;
	u32 raw_tp_rx_error_logs;
	unsigned long raw_tp_rx_bad_payload;
	atomic_long_t raw_tp_tx_failed_frames;
	atomic_long_t raw_tp_tx_enqueue_failed;
	struct completion traffic_open;
	atomic_t raw_tp_queue_paused;
	spinlock_t pause_lock;
	bool stopping;
};

/* Raw benchmark v2: changing bytes expose insertion/repetition in DMA. */
static u32 raw_tp_pattern_next(u32 state)
{
	state ^= state << 13;
	state ^= state >> 17;
	return state ^ (state << 5);
}

static void raw_tp_pattern_fill(u8 *data, size_t len, u32 seq, u32 run_id)
{
	u32 state = seq ^ (run_id * 0x9e3779b9U) ^ 0x6d2b79f5U;
	size_t i;

	for (i = sizeof(struct raw_tp_packet); i < len; i++) {
		if (!(i & 3))
			state = raw_tp_pattern_next(state);
		data[i] = state >> ((i & 3) * 8);
	}
}

static bool raw_tp_pattern_valid(const u8 *data, size_t len, u32 seq, u32 run_id)
{
	u32 state = seq ^ (run_id * 0x9e3779b9U) ^ 0x6d2b79f5U;
	size_t i;

	if (len < sizeof(struct raw_tp_packet))
		return false;
	for (i = sizeof(struct raw_tp_packet); i < len; i++) {
		if (!(i & 3))
			state = raw_tp_pattern_next(state);
		if (data[i] != (u8)(state >> ((i & 3) * 8)))
			return false;
	}
	return true;
}

static void raw_tp_reset_stats(struct esp_raw_tp_state *tp)
{
	spin_lock_bh(&tp->raw_tp_rx_stats_lock);
	atomic_long_set(&tp->test_raw_tp_len, 0);
	tp->raw_tp_timer_count = 0;
	atomic_set(&tp->raw_tp_tx_seq, 0);
	tp->raw_tp_tx_seq_local = 0;
	tp->raw_tp_rx_expected_seq = 0;
	tp->raw_tp_rx_window = 0;
	tp->raw_tp_rx_total = 0;
	tp->raw_tp_rx_lost = 0;
	tp->raw_tp_rx_dup = 0;
	tp->raw_tp_rx_reorder = 0;
	tp->raw_tp_rx_error_logs = 0;
	tp->raw_tp_rx_bad_payload = 0;
	atomic_long_set(&tp->raw_tp_tx_failed_frames, 0);
	atomic_long_set(&tp->raw_tp_tx_enqueue_failed, 0);
	spin_unlock_bh(&tp->raw_tp_rx_stats_lock);
}

void esp_raw_tp_set_seq(struct esp_payload_header *header, u32 seq)
{
	if (!header)
		return;

	header->flags = seq & 0xff;
	header->reserved1 = (seq >> 8) & 0xff;
	header->reserved2 = (seq >> 16) & 0xff;
	header->reserved3 = (seq >> 24) & 0xff;
}

u32 esp_raw_tp_tx_seq_get(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp = adapter->raw_tp_state;

	return (u32)atomic_read(&tp->raw_tp_tx_seq);
}

void esp_raw_tp_tx_failed(struct esp_adapter *adapter, u32 frame_count)
{
	struct esp_raw_tp_state *tp = adapter->raw_tp_state;

	atomic_long_add(frame_count, &tp->raw_tp_tx_failed_frames);
}

u32 esp_raw_tp_alloc_run_id(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp = adapter->raw_tp_state;
	u32 run_id;

	/* A firmware FIFO can outlive module removal or a host binding.
	 * Do not reuse a deterministic per-allocation run ID (notably 1).
	 * Fence stale packets before their sequence seeds the new tracker. */
	do {
		get_random_bytes(&run_id, sizeof(run_id));
	} while (!run_id || run_id == tp->host_raw_tp_run_id);
	tp->host_raw_tp_run_id = run_id;
	return run_id;
}

u32 esp_raw_tp_get_run_id(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp = adapter->raw_tp_state;
	if (!tp->host_raw_tp_run_id)
		tp->host_raw_tp_run_id = 1;
	return tp->host_raw_tp_run_id;
}

static u32 raw_tp_get_seq(const struct esp_payload_header *header)
{
	if (!header)
		return 0;

	return (u32)header->flags |
		((u32)header->reserved1 << 8) |
		((u32)header->reserved2 << 16) |
		((u32)header->reserved3 << 24);
}

void esp_raw_tp_tx_complete(struct esp_adapter *adapter, u32 run_id, u32 frame_count)
{
	struct esp_raw_tp_state *tp = adapter->raw_tp_state;
	if (run_id && run_id != tp->host_raw_tp_run_id)
		return;
	atomic_add(frame_count, &tp->raw_tp_tx_seq);
	atomic_long_add((long)frame_count * TEST_RAW_TP__BUF_SIZE, &tp->test_raw_tp_len);
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(4, 15, 0))
static void log_raw_tp_stats_timer_cb(struct timer_list *timer)
{
	struct esp_raw_tp_state *tp = container_of(timer, struct esp_raw_tp_state,
							   log_raw_tp_stats_timer);
#else
static void log_raw_tp_stats_timer_cb(unsigned long data)
{
	struct esp_raw_tp_state *tp = (struct esp_raw_tp_state *)data;
#endif
	unsigned long actual_bandwidth = 0;
	unsigned long tx_failed;
	unsigned long enqueue_failed;
	unsigned long rx_total;
	unsigned long rx_lost;
	unsigned long rx_dup;
	unsigned long rx_reorder;
	unsigned long rx_bad_payload;
	long bytes_completed = 0;
	u32 tx_completed;
	u32 interval;
	u64 now_ns, elapsed_ns;

	if (!tp || !READ_ONCE(tp->log_raw_tp_stats_timer_running))
		return;

	mod_timer(&tp->log_raw_tp_stats_timer, jiffies + msecs_to_jiffies(1000));
	now_ns = ktime_get_ns();
	elapsed_ns = now_ns - tp->raw_tp_last_stats_ns;
	tp->raw_tp_last_stats_ns = now_ns;
	bytes_completed = atomic_long_xchg(&tp->test_raw_tp_len, 0);
	tx_completed = (u32)atomic_read(&tp->raw_tp_tx_seq);
	tx_failed = (unsigned long)atomic_long_read(&tp->raw_tp_tx_failed_frames);
	enqueue_failed =
		(unsigned long)atomic_long_read(&tp->raw_tp_tx_enqueue_failed);
	spin_lock_bh(&tp->raw_tp_rx_stats_lock);
	interval = tp->raw_tp_timer_count++;
	rx_total = tp->raw_tp_rx_total;
	rx_lost = tp->raw_tp_rx_lost;
	rx_dup = tp->raw_tp_rx_dup;
	rx_reorder = tp->raw_tp_rx_reorder;
	rx_bad_payload = tp->raw_tp_rx_bad_payload;
	spin_unlock_bh(&tp->raw_tp_rx_stats_lock);
	if (bytes_completed > 0 && elapsed_ns)
		actual_bandwidth = div64_u64((u64)bytes_completed * 8 * 1000000ULL,
					    elapsed_ns);
	esp_adapter_info(tp->adapter,
		"RAW_TP %u-%u sec %lu kbits/sec tx_completed=%u tx_failed=%lu "
		"enqueue_failed=%lu seq_total=%lu lost=%lu dup=%lu reorder=%lu bad_payload=%lu\n\r",
		interval, interval + 1,
		actual_bandwidth, tx_completed, tx_failed,
		enqueue_failed, rx_total, rx_lost,
		rx_dup, rx_reorder, rx_bad_payload);
}

static int raw_tp_tx_process(void *data)
{
	int ret = 0;
	struct sk_buff *tx_skb = NULL;
	struct esp_payload_header *payload_header = NULL;
	struct esp_adapter *adapter = data;
	struct esp_raw_tp_state *tp = adapter->raw_tp_state;
	struct esp_skb_cb *cb = NULL;
	u8 pad_len = 0;
	u16 total_len = 0;

	pad_len = sizeof(struct esp_payload_header);
	total_len = TEST_RAW_TP__BUF_SIZE + pad_len;
	pad_len += (SKB_DATA_ADDR_ALIGNMENT -
		(total_len % SKB_DATA_ADDR_ALIGNMENT)) % SKB_DATA_ADDR_ALIGNMENT;
	total_len = TEST_RAW_TP__BUF_SIZE + pad_len;

	msleep(2000);

	while (!kthread_should_stop() && !READ_ONCE(tp->stopping)) {
		if (atomic_read(&tp->raw_tp_queue_paused)) {
			wait_for_completion_interruptible(&tp->traffic_open);
			continue;
		}
		/* The producer receives its bound adapter and is joined before
		 * the adapter can be released. Never look up the legacy singleton. */

		/* Synthetic host->ESP traffic does not require an associated WLAN
		 * carrier.  The netdev queue is normally stopped until association,
		 * so gating this test on its state would measure enqueue rejection
		 * rather than the transport. */

		tx_skb = esp_if_alloc_skb(adapter, total_len);
		if (!tx_skb) {
			esp_info("%u adapter->if_ops->alloc_skb failed\n", __LINE__);
			msleep(10);
			continue;
		}
		skb_put(tx_skb, total_len);
		memset(tx_skb->data, 0, total_len);
		cb = (struct esp_skb_cb *) tx_skb->cb;
		memset(cb, 0, sizeof(*cb));

		payload_header = (struct esp_payload_header *) tx_skb->data;

		payload_header->if_type = ESP_TEST_IF;
		payload_header->if_num = 0;
		payload_header->len = esp_wire_cpu_to_le16(TEST_RAW_TP__BUF_SIZE);
		payload_header->offset = esp_wire_cpu_to_le16(pad_len);
		payload_header->packet_type = PACKET_TYPE_DATA;
		{
			struct raw_tp_packet *tp_pkt = (struct raw_tp_packet *)(tx_skb->data + pad_len);
			u32 cur_seq = tp->raw_tp_tx_seq_local;
			tp_pkt->seq = esp_wire_cpu_to_le32(cur_seq);
			tp_pkt->run_id = esp_wire_cpu_to_le32(tp->host_raw_tp_run_id);
			raw_tp_pattern_fill((u8 *)tp_pkt, TEST_RAW_TP__BUF_SIZE,
					    cur_seq, tp->host_raw_tp_run_id);
			esp_raw_tp_set_seq(payload_header, cur_seq);
		}
		if (adapter->capabilities & ESP_CHECKSUM_ENABLED) {
			payload_header->checksum =
				esp_wire_cpu_to_le16(compute_checksum(tx_skb->data,
							(TEST_RAW_TP__BUF_SIZE + pad_len)));
		}
		if (!adapter->if_ops || !adapter->if_ops->write) {
			dev_kfree_skb_any(tx_skb);
			msleep(10);
			continue;
		}
		ret = esp_send_packet(adapter, tx_skb);
		if (!ret)
			tp->raw_tp_tx_seq_local++;
		if (ret) {
			atomic_long_inc(&tp->raw_tp_tx_enqueue_failed);
			/* Do not busy-spin when the transport queue is full or
			 * unavailable.  This test must not starve the host it is
			 * measuring. */
			msleep(1);
		}

	}
	esp_info("raw tp tx thrd stopped\n");
	return 0;
}

/* Start H2E after reconstruction; do not reset an armed E2H receiver. */
int esp_raw_tp_enable_h2e_tx(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp = adapter ? adapter->raw_tp_state : NULL;
	int ret;

	if (!tp || !READ_ONCE(tp->log_raw_tp_stats_timer_running))
		return -EINVAL;
	if (tp->raw_tp_tx_thread)
		return -EBUSY;

	tp->raw_tp_tx_thread = kthread_run(raw_tp_tx_process, adapter,
					     "esp-raw-tp-%d", adapter->instance_id);
	if (IS_ERR(tp->raw_tp_tx_thread)) {
		ret = PTR_ERR(tp->raw_tp_tx_thread);
		tp->raw_tp_tx_thread = NULL;
		return ret;
	}
	return 0;
}

void esp_raw_tp_queue_pause(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp = adapter ? adapter->raw_tp_state : NULL;
	unsigned long flags;

	if (!tp)
		return;
	spin_lock_irqsave(&tp->pause_lock, flags);
	if (!tp->stopping && !atomic_read(&tp->raw_tp_queue_paused)) {
		/* Initialize the waiter BEFORE publishing paused. A racing
		 * consumer resume may not complete a previous generation. */
		reinit_completion(&tp->traffic_open);
		atomic_set(&tp->raw_tp_queue_paused, 1);
	}
	spin_unlock_irqrestore(&tp->pause_lock, flags);
}

void esp_raw_tp_queue_resume(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp = adapter ? adapter->raw_tp_state : NULL;
	unsigned long flags;

	if (!tp)
		return;
	spin_lock_irqsave(&tp->pause_lock, flags);
	if (atomic_read(&tp->raw_tp_queue_paused)) {
		atomic_set(&tp->raw_tp_queue_paused, 0);
		complete_all(&tp->traffic_open);
	}
	spin_unlock_irqrestore(&tp->pause_lock, flags);
}

void test_raw_tp_cleanup(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp = adapter ? adapter->raw_tp_state : NULL;
	int ret = 0;

	if (!tp)
		return;
	{
		unsigned long flags;

		spin_lock_irqsave(&tp->pause_lock, flags);
		WRITE_ONCE(tp->stopping, true);
		atomic_set(&tp->raw_tp_queue_paused, 0);
		complete_all(&tp->traffic_open);
		spin_unlock_irqrestore(&tp->pause_lock, flags);
	}
	if (tp->log_raw_tp_stats_timer_running) {
		WRITE_ONCE(tp->log_raw_tp_stats_timer_running, 0);
		esp_del_timer_sync(&tp->log_raw_tp_stats_timer);
	}

	/* Any waiting producer was awakened before joining it. */
	if (tp->raw_tp_tx_thread) {
		/* kthread_stop() already waits for the task to exit. Calling it
		 * twice with the same task pointer can dereference freed memory. */
		ret = kthread_stop(tp->raw_tp_tx_thread);
		if (ret)
			esp_warn("raw TP task exited with status %d\n", ret);

		tp->raw_tp_tx_thread = NULL;
	}
	/* Do not reset counters during teardown. An RX worker that passed the
	 * active check just before the timer was stopped may still finish here;
	 * resetting expected_seq underneath it creates a false huge sequence gap.
	 * process_test_capabilities() resets all counters before the next test. */
}

void update_test_raw_tp_rx_stats(struct esp_adapter *adapter,
				 const struct esp_payload_header *header, u16 len)
{
	struct esp_raw_tp_state *tp = adapter ? adapter->raw_tp_state : NULL;
	u32 seq;
	u32 run_id = 0;
	s32 diff;
	bool payload_valid;
	u16 offset;
	const struct raw_tp_packet *tp_pkt;

	if (!tp || !header ||
	    !READ_ONCE(tp->log_raw_tp_stats_timer_running) ||
	    !(READ_ONCE(adapter->raw_tp_mode) & ESP_TEST_RAW_TP_ESP_TO_HOST))
		return;

	offset = esp_wire_le16_to_cpu(header->offset);
	if (len >= sizeof(struct raw_tp_packet)) {
		tp_pkt = (const struct raw_tp_packet *)((const u8 *)header + offset);
		seq = esp_wire_le32_to_cpu(tp_pkt->seq);
		run_id = esp_wire_le32_to_cpu(tp_pkt->run_id);
	} else {
		seq = raw_tp_get_seq(header);
		run_id = tp->host_raw_tp_run_id;
	}

	if (run_id != tp->host_raw_tp_run_id)
		return;

	payload_valid = len == TEST_RAW_TP__BUF_SIZE &&
		raw_tp_pattern_valid((const u8 *)header + offset, len, seq, run_id);

	spin_lock_bh(&tp->raw_tp_rx_stats_lock);
	if (!READ_ONCE(tp->log_raw_tp_stats_timer_running) ||
	    run_id != tp->host_raw_tp_run_id)
		goto out;
	if (!payload_valid) {
		tp->raw_tp_rx_bad_payload++;
		goto out;
	}

	/* The firmware may start E2H before host publication. Synchronize once
	 * to the first valid accepted packet; every later gap remains counted. */
	if (!tp->raw_tp_rx_total) {
		tp->raw_tp_rx_expected_seq = seq;
		esp_adapter_info(adapter,
			"RAW_TP_RX_FIRST_ACCEPTED_SEQ seq=%u run_id=%u\n",
			seq, run_id);
	}

	diff = (s32)(seq - tp->raw_tp_rx_expected_seq);
	tp->raw_tp_rx_total++;
	atomic_long_add(len, &tp->test_raw_tp_len);

	if (!diff) {
		tp->raw_tp_rx_expected_seq++;
		while (tp->raw_tp_rx_window & 1ULL) {
			tp->raw_tp_rx_expected_seq++;
			tp->raw_tp_rx_window >>= 1;
		}
		tp->raw_tp_rx_window >>= 1;
	} else if (diff > 0) {
		if (diff > 128) {
			u32 i;
			u32 skip;

			tp->raw_tp_rx_lost++;
			tp->raw_tp_rx_expected_seq++;
			for (i = 0; i < 63; i++) {
				if (!(tp->raw_tp_rx_window & 1ULL))
					tp->raw_tp_rx_lost++;
				tp->raw_tp_rx_expected_seq++;
				tp->raw_tp_rx_window >>= 1;
			}
			tp->raw_tp_rx_window = 0;
			skip = (seq - tp->raw_tp_rx_expected_seq) - 63;
			if (skip > 0) {
				tp->raw_tp_rx_lost += skip;
				tp->raw_tp_rx_expected_seq += skip;
			}
		}
		while ((s32)(seq - tp->raw_tp_rx_expected_seq) >= 64) {
			tp->raw_tp_rx_lost++;
			tp->raw_tp_rx_expected_seq++;
			while (tp->raw_tp_rx_window & 1ULL) {
				tp->raw_tp_rx_expected_seq++;
				tp->raw_tp_rx_window >>= 1;
			}
			tp->raw_tp_rx_window >>= 1;
		}
		diff = (s32)(seq - tp->raw_tp_rx_expected_seq);
		if (!diff) {
			tp->raw_tp_rx_expected_seq++;
			while (tp->raw_tp_rx_window & 1ULL) {
				tp->raw_tp_rx_expected_seq++;
				tp->raw_tp_rx_window >>= 1;
			}
			tp->raw_tp_rx_window >>= 1;
		} else if (tp->raw_tp_rx_window & (1ULL << (diff - 1))) {
			tp->raw_tp_rx_dup++;
		} else {
			tp->raw_tp_rx_window |= (1ULL << (diff - 1));
			tp->raw_tp_rx_reorder++;
		}
	} else {
		tp->raw_tp_rx_dup++;
	}
out:
	spin_unlock_bh(&tp->raw_tp_rx_stats_lock);
}
#endif

int process_test_capabilities(struct esp_adapter *adapter, u32 raw_tp_mode)
{
#if TEST_RAW_TP
	struct esp_raw_tp_state *tp = adapter ? adapter->raw_tp_state : NULL;
	unsigned long flags;

	if (!tp || (raw_tp_mode != ESP_TEST_RAW_TP_ESP_TO_HOST &&
		    raw_tp_mode != ESP_TEST_RAW_TP_HOST_TO_ESP))
		return -EINVAL;

	test_raw_tp_cleanup(adapter);
	if (!tp->host_raw_tp_run_id)
		tp->host_raw_tp_run_id = 1;
	raw_tp_reset_stats(tp);
	spin_lock_irqsave(&tp->pause_lock, flags);
	atomic_set(&tp->raw_tp_queue_paused, 0);
	WRITE_ONCE(tp->stopping, false);
	spin_unlock_irqrestore(&tp->pause_lock, flags);

	tp->raw_tp_last_stats_ns = ktime_get_ns();
	WRITE_ONCE(tp->log_raw_tp_stats_timer_running, 1);
	mod_timer(&tp->log_raw_tp_stats_timer, jiffies + msecs_to_jiffies(1000));
	if (raw_tp_mode == ESP_TEST_RAW_TP_HOST_TO_ESP) {
		int ret = esp_raw_tp_enable_h2e_tx(adapter);

		if (ret) {
			test_raw_tp_cleanup(adapter);
			return ret;
		}
	}
	esp_adapter_info(adapter, "start testing of %s raw throughput\n",
		raw_tp_mode == ESP_TEST_RAW_TP_HOST_TO_ESP ? "Host->ESP" : "ESP->Host");
	return 0;
#else
	return -EOPNOTSUPP;
#endif
}

#if TEST_RAW_TP
int esp_raw_tp_state_init(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp;

	if (!adapter)
		return -EINVAL;
	tp = kzalloc(sizeof(*tp), GFP_KERNEL);
	if (!tp)
		return -ENOMEM;
	tp->adapter = adapter;
	atomic_long_set(&tp->test_raw_tp_len, 0);
	atomic_set(&tp->raw_tp_tx_seq, 0);
	atomic_long_set(&tp->raw_tp_tx_failed_frames, 0);
	atomic_long_set(&tp->raw_tp_tx_enqueue_failed, 0);
	atomic_set(&tp->raw_tp_queue_paused, 0);
	spin_lock_init(&tp->pause_lock);
	spin_lock_init(&tp->raw_tp_rx_stats_lock);
	init_completion(&tp->traffic_open);
	tp->stopping = true;
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(4, 15, 0))
	timer_setup(&tp->log_raw_tp_stats_timer, log_raw_tp_stats_timer_cb, 0);
#else
	setup_timer(&tp->log_raw_tp_stats_timer, log_raw_tp_stats_timer_cb,
		    (unsigned long)tp);
#endif
	adapter->raw_tp_state = tp;
	return 0;
}

void esp_raw_tp_state_destroy(struct esp_adapter *adapter)
{
	struct esp_raw_tp_state *tp;

	if (!adapter || !adapter->raw_tp_state)
		return;
	tp = adapter->raw_tp_state;
	test_raw_tp_cleanup(adapter);
	adapter->raw_tp_state = NULL;
	kfree(tp);
}
#else
int esp_raw_tp_state_init(struct esp_adapter *adapter) { return 0; }
void esp_raw_tp_state_destroy(struct esp_adapter *adapter) { }
#endif
