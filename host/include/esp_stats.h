// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#ifndef __ESP_STAT__H__
#define __ESP_STAT__H__

#include "esp.h"

#define TEST_RAW_TP 1

#if TEST_RAW_TP

#define TEST_RAW_TP__BUF_SIZE    1460

#define ESP_TEST_RAW_TP__RX      0
#define ESP_TEST_RAW_TP__TX      1

void esp_raw_tp_queue_resume(struct esp_adapter *adapter);
void esp_raw_tp_queue_pause(struct esp_adapter *adapter);
u32 esp_raw_tp_tx_seq_get(struct esp_adapter *adapter);
void esp_raw_tp_set_seq(struct esp_payload_header *header, u32 seq);
void esp_raw_tp_tx_complete(struct esp_adapter *adapter, u32 run_id, u32 frame_count);
void esp_raw_tp_tx_failed_run(struct esp_adapter *adapter, u32 run_id, u32 frame_count);
u32 esp_raw_tp_skb_run_id(const struct sk_buff *skb);
ssize_t esp_raw_tp_history_read(struct esp_adapter *adapter, char *buf, loff_t off, size_t count);
u32 esp_raw_tp_alloc_run_id(struct esp_adapter *adapter);
u32 esp_raw_tp_get_run_id(struct esp_adapter *adapter);
/* Start H2E after an E2H receiver has been armed for a combined run. */
int esp_raw_tp_enable_h2e_tx(struct esp_adapter *adapter);
#endif

int esp_raw_tp_state_init(struct esp_adapter *adapter);
void esp_raw_tp_state_destroy(struct esp_adapter *adapter);
void test_raw_tp_cleanup(struct esp_adapter *adapter);
void update_test_raw_tp_rx_stats(struct esp_adapter *adapter,
				 const struct esp_payload_header *header, u16 len);

#endif
