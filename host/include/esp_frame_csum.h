// SPDX-License-Identifier: GPL-2.0-only
#ifndef ESP_FRAME_CSUM_H
#define ESP_FRAME_CSUM_H

/*
 * Checksums taken while a backend copies a frame anyway.
 *
 * TX: a backend with ESP_IF_TX_CAP_COPY_CSUM copies every frame with
 * esp_tx_copy_frame(). The netdev then offers NETIF_F_HW_CSUM (and SG), and
 * process_tx_packet() leaves the transport checksum of Wi-Fi data frames to
 * the copy: one pass fills both it and the L4 checksum.
 *
 * RX: with ESP_IF_F_RX_CSUM process_rx_packet() takes the transport checksum
 * and the L3 checksum of a data frame in one pass, and the frame goes up
 * CHECKSUM_COMPLETE, so GRO/TCP do not walk it again. A backend that copies a
 * frame into its skb may sum it on the way with esp_rx_copy_frame(), which
 * leaves the result in skb->cb; then there is no pass in between at all.
 */

#include <linux/version.h>
#include <linux/bitops.h>
#include <linux/highmem.h>
#include <linux/if_ether.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <net/checksum.h>
#include "esp.h"
#include "adapter.h"
#include "esp_copy_sum.h"
#include "esp_kernel_port.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
#define ESP_TX_COPY_FRAGS	1
#define ESP_NETIF_F_COPY_SG	(NETIF_F_SG | NETIF_F_HIGHDMA)
#else
#define ESP_TX_COPY_FRAGS	0
#define ESP_NETIF_F_COPY_SG	0
#endif

/* What a netdev offers when its backend checksums on copy. */
#define ESP_NETIF_F_COPY_CSUM	(NETIF_F_HW_CSUM | ESP_NETIF_F_COPY_SG)

/* A partial taken over a block that starts at an odd offset, made relative
 * to the block (csum_shift() of newer kernels). */
static inline __wsum esp_csum_shift(__wsum sum, int offset)
{
	if (offset & 1)
		return (__force __wsum)ror32((__force u32)sum, 8);
	return sum;
}

/* The Internet checksum partial of the bytes from pre onward, given the
 * partial of the whole frame relative to its start. */
static inline __wsum esp_csum_from(const u8 *frame, u32 full, int pre)
{
	return esp_csum_shift(csum_sub((__force __wsum)full,
				       csum_partial(frame, pre, 0)), pre);
}

static inline bool esp_frame_wifi(const struct esp_payload_header *hdr)
{
	return hdr->if_type == ESP_STA_IF || hdr->if_type == ESP_AP_IF;
}

/* Wi-Fi frames whose transport checksum a TX copy fills. */
static inline bool esp_tx_frame_csum_on_copy(const struct esp_payload_header *hdr)
{
	return esp_frame_wifi(hdr) &&
	       (hdr->packet_type == PACKET_TYPE_DATA ||
		hdr->packet_type == PACKET_TYPE_EAPOL);
}

static inline void esp_tx_copy_piece(u8 *dst, const u8 *src, size_t len,
				     struct esp_copy_sum *s, bool bytes,
				     bool words)
{
	if (bytes && words)
		esp_copy_sum(dst, src, len, s);
	else if (bytes)
		esp_copy_sum_bytes(dst, src, len, s);
	else
		esp_copy_sum_words(dst, src, len, s);
}

/* Head and page fragments in one pass; false if the skb has a frag list. */
static inline bool esp_tx_copy_skb(u8 *dst, const struct sk_buff *skb,
				   struct esp_copy_sum *s, bool bytes,
				   bool words)
{
#if ESP_TX_COPY_FRAGS
	int i;
#endif

	if (skb_has_frag_list(skb))
		return false;
	esp_tx_copy_piece(dst, skb->data, skb_headlen(skb), s, bytes, words);
	dst += skb_headlen(skb);
#if ESP_TX_COPY_FRAGS
	for (i = 0; i < skb_shinfo(skb)->nr_frags; i++) {
		const skb_frag_t *f = &skb_shinfo(skb)->frags[i];
		u32 p_off, p_len, copied;
		struct page *p;

		skb_frag_foreach_page(f, skb_frag_off(f), skb_frag_size(f),
				      p, p_off, p_len, copied) {
			u8 *va = kmap_local_page(p);

			esp_tx_copy_piece(dst, va + p_off, p_len, s, bytes,
					  words);
			kunmap_local(va);
			dst += p_len;
		}
	}
	return true;
#else
	return !skb_is_nonlinear(skb);
#endif
}

/*
 * Copy a TX frame to dst, 4-byte aligned, in one pass. Fills the L4 checksum
 * of a CHECKSUM_PARTIAL skb and, when the firmware checks it, the transport
 * checksum of a Wi-Fi frame (whatever it held, so a frame summed before
 * comes out the same). The skb may be paged.
 */
static inline void esp_tx_copy_frame(const struct esp_adapter *adapter,
				     u8 *dst, const struct sk_buff *skb)
{
	const struct esp_payload_header *hdr = (const void *)skb->data;
	struct esp_payload_header *out = (void *)dst;
	bool l4 = skb->ip_summed == CHECKSUM_PARTIAL;
	bool hosted = (READ_ONCE(adapter->capabilities) & ESP_CHECKSUM_ENABLED) &&
		      esp_tx_frame_csum_on_copy(hdr);
	u32 span = esp_wire_le16_to_cpu(hdr->len) +
		   esp_wire_le16_to_cpu(hdr->offset);
	struct esp_copy_sum s = { 0 };
	u8 *cf;

	if (!l4 && !hosted) {
		if (!skb_is_nonlinear(skb))
			memcpy(dst, skb->data, skb->len);
		else
			WARN_ON_ONCE(skb_copy_bits(skb, 0, dst, skb->len));
		return;
	}
	if (!esp_tx_copy_skb(dst, skb, &s, hosted, l4)) {
		/*
		 * Not expected without NETIF_F_FRAGLIST: copy, then sum. The
		 * head may already be in s, so start again.
		 */
		memset(&s, 0, sizeof(s));
		WARN_ON_ONCE(skb_copy_bits(skb, 0, dst, skb->len));
		esp_sum(dst, skb->len, &s);
	}
	if (l4) {
		int cso = skb->csum_start - skb_headroom(skb);
		u32 at = cso + skb->csum_offset;

		if (!WARN_ON_ONCE(cso < 0 || at + sizeof(__sum16) > skb->len)) {
			__sum16 c = csum_fold(esp_csum_from(dst,
					esp_copy_sum_wsum(&s), cso)) ?:
				    CSUM_MANGLED_0;

			s.bytes -= dst[at] + dst[at + 1];
			memcpy(dst + at, &c, sizeof(c));
			s.bytes += dst[at] + dst[at + 1];
		}
	}
	if (!hosted)
		return;
	cf = (u8 *)&out->checksum;
	if (span == skb->len) {
		s.bytes -= cf[0] + cf[1];
		out->checksum = esp_wire_cpu_to_le16((u16)s.bytes);
	} else {
		out->checksum = 0;
		out->checksum = esp_wire_cpu_to_le16(compute_checksum(dst, span));
	}
}

/* RX skb->cb from a backend's copy to process_rx_packet(). */
struct esp_rx_cb {
	u32	flags;
	__wsum	l3_csum;
};

#define ESP_RX_CB_CSUM_OK	BIT(0)	/* the transport checksum matched */
#define ESP_RX_CB_L3_CSUM	BIT(1)	/* l3_csum is the CHECKSUM_COMPLETE value */

static inline struct esp_rx_cb *esp_rx_cb(struct sk_buff *skb)
{
	BUILD_BUG_ON(sizeof(struct esp_rx_cb) > sizeof(skb->cb));
	return (struct esp_rx_cb *)skb->cb;
}

/*
 * Wi-Fi data frames the RX side sums for CHECKSUM_COMPLETE. That sum must
 * cover the whole skb, so an skb with bytes after the frame does not qualify.
 */
static inline bool esp_rx_frame_sum(const struct esp_payload_header *hdr,
				    u32 skb_len, const void *at)
{
	u16 len = esp_wire_le16_to_cpu(hdr->len);

	return esp_frame_wifi(hdr) && hdr->packet_type == PACKET_TYPE_DATA &&
	       len >= ETH_HLEN &&
	       (u32)len + esp_wire_le16_to_cpu(hdr->offset) == skb_len &&
	       !((unsigned long)at & 1);
}

/* The checksums of an RX frame copied and summed into s. */
static inline void esp_rx_sum_done(struct sk_buff *skb, const u8 *frame,
				   struct esp_copy_sum *s, bool hosted)
{
	const struct esp_payload_header *hdr = (const void *)frame;
	struct esp_rx_cb *cb = esp_rx_cb(skb);
	const u8 *cf = (const u8 *)&hdr->checksum;
	u16 offset = esp_wire_le16_to_cpu(hdr->offset);

	if (hosted) {
		/* A mismatch takes the usual check and report. */
		if ((u16)(s->bytes - cf[0] - cf[1]) !=
		    esp_wire_le16_to_cpu(hdr->checksum))
			return;
		cb->flags |= ESP_RX_CB_CSUM_OK;
	}
	cb->l3_csum = esp_csum_from(frame, esp_copy_sum_wsum(s),
				    offset + ETH_HLEN);
	cb->flags |= ESP_RX_CB_L3_CSUM;
}

/*
 * Copy one RX frame (span bytes at src) into skb, summing a Wi-Fi data frame
 * on the way; see esp_rx_cb.
 */
static inline void esp_rx_copy_frame(const struct esp_adapter *adapter,
				     struct sk_buff *skb, const void *src,
				     u32 span)
{
	bool hosted = READ_ONCE(adapter->capabilities) & ESP_CHECKSUM_ENABLED;
	u8 *to = skb_put(skb, span);
	struct esp_copy_sum s = { 0 };

	if (!esp_rx_frame_sum(src, span, to)) {
		memcpy(to, src, span);
		return;
	}
	/* Without a transport checksum only the L3 sum is needed. */
	if (hosted)
		esp_copy_sum(to, src, span, &s);
	else
		esp_copy_sum_words(to, src, span, &s);
	esp_rx_sum_done(skb, to, &s, hosted);
}

#endif
