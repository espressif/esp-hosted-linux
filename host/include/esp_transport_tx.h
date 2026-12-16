// SPDX-License-Identifier: GPL-2.0-only
#ifndef ESP_TRANSPORT_TX_H
#define ESP_TRANSPORT_TX_H

#include "esp.h"
#include "esp_cmd.h"
#include "esp_stats.h"
#include "esp_host_wire_bounds.h"
#include "esp_kernel_port.h"
#include "esp_frame_csum.h"

/* Callers have checked the linear header before inspecting its fields. */
static inline bool esp_tx_frame_valid(const struct esp_payload_header *hdr,
				      size_t available)
{
	u16 len = esp_wire_le16_to_cpu(hdr->len);
	u16 offset = esp_wire_le16_to_cpu(hdr->offset);

	return esp_host_wire_span_valid(len, offset, available, NULL) &&
	       (hdr->packet_type != PACKET_TYPE_COMMAND_REQUEST ||
		len >= sizeof(struct command_header));
}

/* Validate and linearize before any backend accesses the wire header. */
static inline int esp_tx_prepare(struct sk_buff *skb, size_t max_len)
{
	if (!skb || skb->len < sizeof(struct esp_payload_header))
		return -EINVAL;
	if (skb->len > max_len)
		return -EMSGSIZE;
	if (skb_is_nonlinear(skb) && skb_linearize(skb))
		return -ENOMEM;
	if (!esp_tx_frame_valid((const void *)skb->data, skb->len))
		return -EINVAL;
	return 0;
}

/*
 * As esp_tx_prepare(), for a backend that copies with esp_tx_copy_frame()
 * (ESP_IF_TX_CAP_COPY_CSUM): only the wire header needs to be linear.
 */
static inline int esp_tx_prepare_paged(struct sk_buff *skb, size_t max_len)
{
	if (!skb || skb->len < sizeof(struct esp_payload_header))
		return -EINVAL;
	if (skb->len > max_len)
		return -EMSGSIZE;
	if ((skb_has_frag_list(skb) ||
	     skb_headlen(skb) < sizeof(struct esp_payload_header) ||
	     (!ESP_TX_COPY_FRAGS && skb_is_nonlinear(skb))) &&
	    skb_linearize(skb))
		return -ENOMEM;
	if (!esp_tx_frame_valid((const void *)skb->data, skb->len))
		return -EINVAL;
	return 0;
}

/* Transport padding is not part of the declared command payload. */
static inline bool esp_tx_get_cmd_info(const struct sk_buff *skb,
				       u8 *cmd_code, u16 *cmd_seq)
{
	const struct esp_payload_header *hdr;
	const struct command_header *cmd;
	u16 offset;

	if (!skb || skb_headlen(skb) < sizeof(*hdr))
		return false;
	hdr = (const void *)skb->data;
	if (hdr->packet_type != PACKET_TYPE_COMMAND_REQUEST ||
	    !esp_tx_frame_valid(hdr, skb->len))
		return false;
	offset = esp_wire_le16_to_cpu(hdr->offset);
	if (offset + sizeof(*cmd) > skb_headlen(skb))
		return false;
	cmd = (const void *)(skb->data + offset);
	if (cmd_code)
		*cmd_code = cmd->cmd_code;
	if (cmd_seq)
		*cmd_seq = esp_wire_le16_to_cpu(cmd->seq_num);
	return true;
}

static inline bool esp_tx_is_stateful_packet(const struct sk_buff *skb)
{
	const struct esp_payload_header *hdr;

	if (!skb || skb_headlen(skb) < sizeof(*hdr))
		return false;
	hdr = (const void *)skb->data;
	return hdr->if_type == ESP_HCI_IF || hdr->if_type == ESP_RCP_IF;
}

/* Move matching frames to a private discard list. Keep queue accounting
 * under the same lock as unlink; free skbs only after dropping bus locks.
 * The caller serializes worker-owned or already submitted frames separately.
 */
static inline void esp_queue_extract_if(struct sk_buff_head *queue,
					struct sk_buff_head *discard,
					u8 if_type, atomic_t *pending,
					atomic_t *items)
{
	struct sk_buff *skb, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&queue->lock, flags);
	skb_queue_walk_safe(queue, skb, tmp) {
		const struct esp_payload_header *header;

		if (skb_headlen(skb) < sizeof(*header))
			continue;
		header = (const void *)skb->data;
		if (header->if_type != if_type)
			continue;

		__skb_unlink(skb, queue);
		if (pending)
			atomic_dec_if_positive(pending);
		if (items)
			atomic_dec(items);
		__skb_queue_tail(discard, skb);
	}
	spin_unlock_irqrestore(&queue->lock, flags);
}

/* Recovery owns producer admission. Detach under the queue lock before
 * notifying command waiters or releasing skb-owned endpoint references.
 */
static inline void esp_purge_tx_queue(struct esp_adapter *adapter,
				      struct sk_buff_head *queue,
				      atomic_t *pending, atomic_t *items)
{
	struct sk_buff_head discard;
	struct sk_buff *skb;
	unsigned long flags;
	u8 cmd_code;
	u16 cmd_seq;

	__skb_queue_head_init(&discard);
	spin_lock_irqsave(&queue->lock, flags);
	while ((skb = __skb_dequeue(queue)) != NULL) {
		if (pending)
			atomic_dec_if_positive(pending);
		__skb_queue_tail(&discard, skb);
	}
	if (items)
		atomic_set(items, 0);
	spin_unlock_irqrestore(&queue->lock, flags);

	while ((skb = __skb_dequeue(&discard)) != NULL) {
		if (adapter && esp_tx_get_cmd_info(skb, &cmd_code, &cmd_seq))
			esp_cmd_transport_failed(adapter, cmd_code, cmd_seq, -EIO);
#if TEST_RAW_TP
		if (adapter && skb_headlen(skb) >= sizeof(struct esp_payload_header)) {
			const struct esp_payload_header *header = (const void *)skb->data;

			if (header->if_type == ESP_TEST_IF)
				esp_raw_tp_tx_failed_run(adapter, esp_raw_tp_skb_run_id(skb), 1);
		}
#endif
		dev_kfree_skb_any(skb);
	}
}

/* Detach queued frames; the caller handles any worker-owned frames. */
static inline void esp_purge_priority_queues(struct esp_adapter *adapter,
					    struct sk_buff_head *tx,
					    struct sk_buff_head *rx,
					    atomic_t *pending, atomic_t *items)
{
	u8 q;

	for (q = 0; q < MAX_PRIORITY_QUEUES; q++) {
		esp_purge_tx_queue(adapter, &tx[q], pending, items ? &items[q] : NULL);
		if (rx)
			skb_queue_purge(&rx[q]);
	}
}

static inline struct sk_buff *esp_priority_dequeue(struct sk_buff_head *queues)
{
	struct sk_buff *skb;
	u8 q;

	for (q = 0; q < MAX_PRIORITY_QUEUES; q++) {
		skb = skb_dequeue(&queues[q]);
		if (skb)
			return skb;
	}
	return NULL;
}

#endif /* ESP_TRANSPORT_TX_H */
