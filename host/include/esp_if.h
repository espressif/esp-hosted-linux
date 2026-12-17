// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#ifndef __ESP_IF__H_
#define __ESP_IF__H_

#include "esp.h"

struct esp_if_ops {
	const char *name; /* physical backend name, not the wire transport ID */
	/* Immutable BOOT admission policy; the common core enforces it. */
	u64 chipset_mask;
	u32 wlan_cap;
	u32 tx_aggregate_max;
	u32 tx_aggregate_align;
	/* Optional common-path features (ESP_IF_F_*); 0 keeps the classic path. */
	u32 features;
	/* Optional physical clock negotiation. */
	int (*adjust_clock)(struct esp_adapter *adapter, u8 mhz);
	/* Optional: a BOOT record's metadata (capabilities, sizes) was just committed. */
	void (*boot_committed)(struct esp_adapter *adapter);
	/* Optional graceful close; physical remove must still be host-safe. */
	int (*shutdown)(void *context);
	/* read() transfers one skb to the common RX path; NULL means no packet.
	 * write() consumes skb ownership on every return path, including errors. */
	struct sk_buff *(*read)(struct esp_adapter *adapter);
	int (*write)(struct esp_adapter *adapter, struct sk_buff *skb);
	struct sk_buff *(*alloc_skb)(u32 len);
	int (*quiesce_for_fw_reset)(struct esp_adapter *adapter);
	int (*reinit_after_fw_reset)(struct esp_adapter *adapter);
	/*
	 * Request the transport-owned hardware or acknowledged firmware reset.
	 * Return 0 once the request is accepted; completion is asynchronous and
	 * is observed through the normal firmware boot/recovery path.
	 */
	int (*reset_target)(struct esp_adapter *adapter, u32 attempt_id);
	/* <0 error; 0 waiting for a new boot TLV; >0 existing session restored. */
	int (*recover_transport)(struct esp_adapter *adapter);
	/* Host caused or observed a firmware reincarnation: rebase then OPEN. */
	void (*note_fw_reset)(struct esp_adapter *adapter);
	/* Endpoint teardown owns binding lifetime; valid during removal. */
	void (*flush_if_traffic)(struct esp_adapter *adapter, u8 if_type);
	/* Keep validated RX queued during a live transport resync. */
	bool rx_during_live_recovery;
	/* Called only after generic recovery clears PENDING, to rearm missed work. */
	void (*resume_after_live_recovery)(struct esp_adapter *adapter);
};

/*
 * ESP_IF_F_RX_GRO: give each netdev gro_cells and pass STA and AP data RX to
 * GRO in batches from the RX worker instead of netif_rx() frame by frame.
 * read() must run only on if_rx_workqueue. SPI sets it; the other backends
 * keep netif_rx() until they are measured with it.
 */
#define ESP_IF_F_RX_GRO			BIT(0)

/*
 * esp_if_ops.features: take the transport and the L3 checksum of Wi-Fi data
 * in one pass and pass it up CHECKSUM_COMPLETE. read() hands over skbs whose
 * cb holds a struct esp_rx_cb, zeroed or filled by esp_rx_copy_frame(); see
 * esp_frame_csum.h.
 */
#define ESP_IF_F_RX_CSUM		BIT(1)

/*
 * esp_adapter.tx_caps: write() copies the frame, so process_tx_packet() may
 * push the payload header in place whatever the skb->data alignment.
 */
#define ESP_IF_TX_CAP_INPLACE_UNALIGNED	BIT(0)

/*
 * esp_adapter.tx_caps: write() copies every frame with esp_tx_copy_frame(),
 * so it takes paged CHECKSUM_PARTIAL skbs and fills the transport checksum of
 * Wi-Fi frames itself; see esp_frame_csum.h.
 */
#define ESP_IF_TX_CAP_COPY_CSUM		BIT(1)

/* Publish immutable bus metadata before the context can be acquired. */
static inline void esp_publish_transport(struct esp_adapter *adapter, u8 type,
					 const struct esp_if_ops *ops, void *context)
{
	WRITE_ONCE(adapter->if_type, type);
	WRITE_ONCE(adapter->if_ops, ops);
	smp_store_release(&adapter->if_context, context);
}

/* The caller must already own the binding lifetime (worker, endpoint or
 * binding_sem). This helper validates identity; it does not pin memory.
 */
static inline void *esp_transport_context(struct esp_adapter *adapter, u8 type,
					  const struct esp_if_ops *ops)
{
	void *context;

	if (!adapter)
		return NULL;
	context = smp_load_acquire(&adapter->if_context);
	if (!context || READ_ONCE(adapter->if_type) != type ||
	    READ_ONCE(adapter->if_ops) != ops)
		return NULL;
	return context;
}

/* A recovery callback already owns its context. Reject a retired binding,
 * including SPI and SPI-HD contexts sharing the same wire transport ID.
 * Backends retain their own cleanup and datapath admission rules.
 */
static inline bool esp_transport_recovery_bound(struct esp_adapter *adapter,
						 void *context, u8 type,
						 const struct esp_if_ops *ops)
{
	return context && esp_transport_context(adapter, type, ops) == context &&
		!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);
}

static inline u8 esp_tx_priority(u8 if_type)
{
	if (if_type == ESP_INTERNAL_IF)
		return PRIO_Q_HIGH;
	if (if_type == ESP_HCI_IF || if_type == ESP_RCP_IF)
		return PRIO_Q_MID;
	return PRIO_Q_LOW;
}

static inline struct sk_buff *esp_if_alloc_skb(struct esp_adapter *adapter, u32 len)
{
	if (!adapter || !adapter->if_ops || !adapter->if_ops->alloc_skb)
		return NULL;

	return adapter->if_ops->alloc_skb(len);
}

static inline void esp_if_flush_traffic(struct esp_adapter *adapter, u8 if_type)
{
	if (adapter && adapter->if_ops && adapter->if_ops->flush_if_traffic)
		adapter->if_ops->flush_if_traffic(adapter, if_type);
}

int esp_init_interface_layer(u32 speed);
void esp_deinit_interface_layer(void);

#endif
