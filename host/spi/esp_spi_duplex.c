// SPDX-License-Identifier: GPL-2.0-only
/*
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 * The full duplex SPI protocol. The chip arms one transaction at a time, a slot,
 * and announces it with an edge on Handshake. Data Ready says that there is a
 * frame in it. The host clocks 1600 bytes in both directions, or, if the firmware
 * can pack, as many as the frames on both sides need.
 */
#include <linux/delay.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "utils.h"
#include "esp_api.h"
#include "esp_cfg80211.h"
#include "esp_frame_csum.h"
#include "esp_host_wire_bounds.h"
#include "esp_kernel_port.h"
#include "esp_rcp_api.h"
#include "esp_spi_common.h"
#include "esp_spi_controller.h"
#include "esp_utils.h"

#define SPI_BUF_SIZE			ESP_SPI_FRAME_BYTES
/* Largest transaction once frame packing is negotiated. */
#define SPI_MAX_BUF_SIZE		8192
/* The first boot/ready event precedes firmware clock negotiation. */
#define SPI_BOOTSTRAP_CLK_MHZ		1
#define SPI_REBOOT_ACK_TIMEOUT_MS	2000
#define SPI_RESET_SETTLE_MS		500

/* Frame packing (ESP_EXT_CAP_SPI_PACK), negotiated once per firmware boot. */
enum esp_spi_pack_state {
	ESP_SPI_PACK_OFF,	/* one frame per SPI_BUF_SIZE transaction */
	ESP_SPI_PACK_WANT,	/* firmware can pack: send it the config frame */
	ESP_SPI_PACK_ON,	/* both sides pack data frames into xfer_len */
};

struct esp_spi_duplex {
	struct esp_spi esp;		/* first */
	struct list_head node;
	bool cs_change;

	atomic_t handshake_generation;
	u32 consumed_handshake_generation;
	/*
	 * The handshake_generation whose HANDSHAKE edge found DATA_READY low:
	 * the firmware armed that slot with nothing to send.
	 */
	u32 idle_slot_generation;

	/*
	 * Reused for every transfer: the outgoing frames are copied into tx_buf,
	 * an idle transfer sends tx_idle (all zero, never written), and a transfer
	 * with no advertised RX lands in rx_idle so no skb is allocated for it.
	 */
	u8 *tx_buf;
	u8 *tx_idle;
	u8 *rx_idle;

	/*
	 * Once pack_state is ON a transaction carries up to xfer_len bytes, received
	 * frames are copied out of rx_idle, and pack_len is the firmware's announced
	 * transaction size to switch to. rx_len is the most the next transaction
	 * carries to us (struct esp_spi_pack_end).
	 */
	atomic_t pack_state;
	u32 xfer_len;
	u32 pack_len;
	u32 rx_len;

	u32 hz;				/* of the controller now */
	u32 real_hz;			/* what it made of that */
	u16 reboot_seq;
	bool boot_rescue;		/* nothing heard from the chip yet */
};

static struct esp_spi_duplex *to_duplex(struct esp_spi *esp)
{
	return container_of(esp, struct esp_spi_duplex, esp);
}

static DEFINE_MUTEX(spi_binding_lock);
static LIST_HEAD(spi_bindings);

/* spi_cs_change is a compatibility default. Never apply a module-global
 * transfer-policy update to multiple independent SPI sessions. */
static bool spi_cs_change;

static int esp_spi_cs_change_param_set(const char *val,
				     const struct kernel_param *kp)
{
	struct esp_spi_duplex *ctx, *only = NULL;
	bool requested;
	unsigned int count = 0;
	int ret;

	(void)kp;
	ret = kstrtobool(val, &requested);
	if (ret)
		return ret;
	mutex_lock(&spi_binding_lock);
	list_for_each_entry(ctx, &spi_bindings, node) {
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

/* Only data frames are packed; everything else keeps a transaction to itself. */
static inline bool esp_spi_pack_type(u8 if_type)
{
	return if_type == ESP_STA_IF || if_type == ESP_AP_IF ||
	       if_type == ESP_TEST_IF;
}

/* Back to one frame per SPI_BUF_SIZE transaction until the next negotiation. */
static void esp_spi_pack_reset(struct esp_spi_duplex *context)
{
	atomic_set(&context->pack_state, ESP_SPI_PACK_OFF);
	WRITE_ONCE(context->xfer_len, SPI_BUF_SIZE);
}

/* ---- clock ---- */

/*
 * Some controllers set SCLK only in their ->setup() callback and ignore
 * spi_transfer.speed_hz; the SigmaStar SSD20x mspi driver is one. So every change
 * goes through spi_setup(), and never while a transfer runs.
 */
static int esp_spi_set_hz(struct esp_spi_duplex *context, u32 hz)
{
	struct spi_device *spi = context->esp.spi;
	int ret;

	spi->max_speed_hz = hz;
	ret = spi_setup(spi);
	if (ret) {
		esp_adapter_err(context->esp.adapter,
				"no SPI clock of %u Hz: %d; staying at %u Hz\n",
				hz, ret, context->hz);
		spi->max_speed_hz = context->hz;
		ret = spi_setup(spi);
	}
	/* The core or the controller may adjust the rate it was given. */
	context->hz = spi->max_speed_hz;
	return ret;
}

static int esp_spi_duplex_set_clock(struct esp_spi *esp)
{
	return esp_spi_set_hz(to_duplex(esp), min(esp->mhz * NUMBER_1M, esp->max_hz));
}

/* ---- the slots of the chip ---- */

/* A stale high HANDSHAKE may still belong to the consumed DMA slot. */
static bool esp_spi_next_slot_ready(bool handshake,
				    u32 handshake_generation_before,
				    u32 handshake_generation_now)
{
	return handshake &&
	       handshake_generation_now != handshake_generation_before;
}

static bool esp_spi_duplex_chip_ready(struct esp_spi *esp)
{
	struct esp_spi_duplex *context = to_duplex(esp);

	return (u32)atomic_read(&context->handshake_generation) !=
		READ_ONCE(context->consumed_handshake_generation);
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
static bool esp_spi_rx_wanted(struct esp_spi_duplex *context, u32 generation)
{
	int value = 1;

	if (!gpiod_cansleep(context->esp.data_ready))
		value = gpiod_get_value(context->esp.data_ready);
	WRITE_ONCE(context->idle_slot_generation,
		   value ? generation - 1 : generation);
	return value != 0;
}

static bool esp_spi_tx_wanted(struct esp_spi_duplex *context)
{
	return atomic_read(&context->pack_state) == ESP_SPI_PACK_WANT ||
	       esp_spi_tx_waiting(&context->esp);
}

static void esp_spi_duplex_handshake(struct esp_spi *esp)
{
	struct esp_spi_duplex *context = to_duplex(esp);
	/* Fully ordered; pairs with the barrier of the one who queues a frame. */
	u32 generation = (u32)atomic_inc_return(&context->handshake_generation);
	bool rx;

	/*
	 * A transaction with nothing to receive or send returns at once, so
	 * starting one then only costs two context switches. No wakeup is lost:
	 * a frame queued, a config frame wanted or a DATA_READY edge after this
	 * check starts one by itself.
	 */
	if (!esp_spi_active(esp))
		return;
	rx = esp_spi_rx_wanted(context, generation);
	if (rx || esp_spi_tx_wanted(context))
		esp_spi_wake(esp, rx);
}

/* The next slot may be there already, with its edge before the end of the last one. */
static void esp_spi_wake_for_next(struct esp_spi_duplex *context, u32 generation)
{
	struct esp_spi *esp = &context->esp;
	int handshake = esp_spi_line(esp, esp->handshake);
	int data_ready = esp_spi_line(esp, esp->data_ready);

	if (handshake < 0 || data_ready < 0) {
		esp_schedule_transport_recovery(esp->adapter);
		return;
	}
	if (!esp_spi_next_slot_ready(handshake, generation,
				     (u32)atomic_read(&context->handshake_generation)))
		return;
	if (data_ready || (esp_spi_can_send(esp) && esp_spi_tx_wanted(context)))
		esp_spi_wake(esp, data_ready);
}

/* ---- frames from the chip ---- */

/* RCP is a stream, so it cannot go on after an error. */
static void esp_spi_fail_rcp_rx(struct esp_spi_duplex *context, const char *reason)
{
	struct esp_adapter *adapter = context->esp.adapter;

	if (!esp_rcp_fail_closed_required(adapter))
		return;
	esp_err("RCP SPI RX stream may be truncated: %s; resetting session\n",
		reason);
	esp_restart_firmware(adapter);
}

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

/* Takes the skb only if it returns 0. */
static int process_rx_buf(struct esp_spi_duplex *context, struct sk_buff *skb,
			  bool rx_pending)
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
			if (!esp_spi_bootstrap_frame_valid(context->esp.adapter,
						   skb->data, true, &frame_len)) {
				esp_spi_fail_rcp_rx(context, "invalid boot frame");
				return -EINVAL;
			}
			context->boot_rescue = false;
			/* A new firmware session starts unpacked. */
			if (is_boot_evt)
				esp_spi_pack_reset(context);
		} else if (header->packet_type != PACKET_TYPE_COMMAND_RESPONSE ||
			   !esp_spi_bootstrap_frame_valid(context->esp.adapter,
						   skb->data, false, &frame_len)) {
			esp_spi_fail_rcp_rx(context, "invalid internal frame");
			return -EINVAL;
		}
	}

	skb_trim(skb, len + offset);
	esp_spi_received(&context->esp, skb);
	return 0;
}

/*
 * A transfer without advertised RX lands in rx_idle. Hand on only a frame
 * that is neither the firmware's idle sentinel nor an unadvertised all-zero
 * transfer, which process_rx_buf() would drop anyway; anything else is
 * copied to an skb and checked by process_rx_buf() like any other frame.
 */
static struct sk_buff *esp_spi_idle_rx_skb(struct esp_spi_duplex *context)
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
		esp_restart_firmware(context->esp.adapter);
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
	struct esp_spi *esp = esp_spi_from_adapter(adapter);
	struct esp_spi_duplex *context;
	u32 size;

	if (!esp)
		return;
	context = to_duplex(esp);
	if (!READ_ONCE(spi_pack) ||
	    !(READ_ONCE(adapter->ext_capabilities) & ESP_EXT_CAP_SPI_PACK)) {
		esp_spi_pack_reset(context);
		return;
	}
	/* The firmware's receive buffer is the transaction size it can take. */
	size = READ_ONCE(adapter->tx_aggr_size);
	if (size < SPI_BUF_SIZE || size > SPI_MAX_BUF_SIZE || size % 4)
		size = SPI_BUF_SIZE;
	WRITE_ONCE(context->xfer_len, SPI_BUF_SIZE);
	WRITE_ONCE(context->pack_len, size);
	atomic_set(&context->pack_state, ESP_SPI_PACK_WANT);
	esp_spi_wake(esp, true);
}

static void esp_spi_pack_config_frame(struct esp_spi_duplex *context)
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
	if (context->esp.adapter->capabilities & ESP_CHECKSUM_ENABLED)
		hdr->checksum = esp_wire_cpu_to_le16(compute_checksum(context->tx_buf, len));
}

/* The config frame was clocked: both sides pack from the next transaction. */
static void esp_spi_pack_started(struct esp_spi_duplex *context)
{
	WRITE_ONCE(context->xfer_len, READ_ONCE(context->pack_len));
	if (atomic_cmpxchg(&context->pack_state, ESP_SPI_PACK_WANT,
			   ESP_SPI_PACK_ON) == ESP_SPI_PACK_WANT)
		esp_adapter_info(context->esp.adapter,
				 "SPI frame packing on: up to %u bytes per transaction\n",
				 context->xfer_len);
	else
		WRITE_ONCE(context->xfer_len, SPI_BUF_SIZE);
}

/* tx_buf is reused: end the frames with a zero header where one fits. */
static void esp_spi_pack_end(struct esp_spi_duplex *context, u32 end, u32 limit)
{
	u32 stop = min_t(u32, ALIGN(end, 4) + sizeof(struct esp_payload_header), limit);

	if (stop > end)
		memset(context->tx_buf + end, 0, stop - end);
}

/*
 * Copy the next frame into tx_buf, and with packing the data frames after it which
 * fit. They stay on "frames" until the transfer is over: the skb destructor of RCP
 * must not return the TX credit of its user before. Returns the number of bytes.
 */
static u32 esp_spi_fill_tx(struct esp_spi_duplex *context, struct esp_spi_tx *tx,
			   struct sk_buff_head *frames, u32 limit, bool pack)
{
	struct sk_buff *skb = esp_spi_tx_first(&context->esp, tx);
	u32 at = 0, end = 0;

	while (skb) {
		memset(context->tx_buf + end, 0, at - end);
		esp_tx_copy_frame(context->esp.adapter, context->tx_buf + at, skb);
		__skb_queue_tail(frames, skb);
		end = at + skb->len;
		at = ALIGN(end, 4);
		skb = pack && at < limit ?
			esp_spi_tx_more(&context->esp, tx, limit - at) : NULL;
	}
	if (pack && end)
		esp_spi_pack_end(context, end, limit);
	return end;
}

/* The firmware's mark after its last frame; takes over the limit it sets. */
static bool esp_spi_rx_end(struct esp_spi_duplex *context, const void *at)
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
static bool esp_spi_rx_idle(struct esp_spi_duplex *context, u32 xfer_len)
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
static void esp_spi_idle_slot_wrong(struct esp_spi_duplex *context)
{
	esp_adapter_warn(context->esp.adapter,
			 "SPI slot announced idle carried a frame; renegotiating packing\n");
	WRITE_ONCE(context->xfer_len, SPI_BUF_SIZE);
	atomic_set(&context->pack_state, ESP_SPI_PACK_WANT);
	esp_spi_wake(&context->esp, true);
}

/*
 * A packed transaction landed in rx_idle: copy each frame into its own skb
 * and pass it to process_rx_buf(), which validates it as before. A header
 * whose span does not fit goes over whole so process_rx_buf() rejects it,
 * unless whole: then the transaction was clocked as an idle slot, which cut
 * the frame short, and it stops there.
 */
static void esp_spi_rx_packed(struct esp_spi_duplex *context, u32 xfer_len,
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
			esp_restart_firmware(context->esp.adapter);
			return;
		}
		/* One pass: copy, and sum a Wi-Fi data frame for the checks
		 * process_rx_packet() and the stack would otherwise repeat. */
		esp_rx_copy_frame(context->esp.adapter, skb, hdr, span);
		if (process_rx_buf(context, skb, true)) {
			dev_kfree_skb(skb);
			break;
		}
		pos = ALIGN(pos + span, 4);
	}
}

/* ---- transactions ---- */

/*
 * A transfer in one direction needs no buffer for the other one. Lend one to
 * a controller with DMA, which moves it for free: some end a send-only
 * transfer by polling. Without DMA the CPU would copy it for nothing.
 */
static bool esp_spi_lend_idle_buf(struct esp_spi_duplex *context)
{
	return esp_spi_controller(context->esp.spi)->can_dma;
}

static int esp_spi_clock_slot(struct esp_spi_duplex *context, u32 generation,
			      const void *tx, void *rx, u32 len)
{
	struct spi_transfer trans = {
		.tx_buf = tx,
		.rx_buf = rx,
		.len = len,
		.speed_hz = context->hz,
		.cs_change = READ_ONCE(context->cs_change),
	};
	int ret;

	/* It is used up even if the transfer fails. */
	WRITE_ONCE(context->consumed_handshake_generation, generation);
	/* The full size, unless this transaction tells us less. */
	context->rx_len = SPI_MAX_BUF_SIZE;
	ret = spi_sync_transfer(context->esp.spi, &trans, 1);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0)
	if (!ret && context->real_hz != trans.effective_speed_hz) {
		context->real_hz = trans.effective_speed_hz;
		esp_adapter_info(context->esp.adapter, "SPI clock: %u Hz, asked for %u Hz\n",
				 trans.effective_speed_hz, trans.speed_hz);
	}
#endif
	return ret;
}

/* One transaction, if a slot is free and there is anything to transfer. */
static void esp_spi_transact(struct esp_spi *esp)
{
	struct esp_spi_duplex *context = to_duplex(esp);
	const u32 generation = (u32)atomic_read(&context->handshake_generation);
	const int handshake = esp_spi_line(esp, esp->handshake);
	const int rx_pending = esp_spi_line(esp, esp->data_ready);
	const int pack = atomic_read(&context->pack_state);
	const bool packed = pack == ESP_SPI_PACK_ON;
	const bool send_cfg = pack == ESP_SPI_PACK_WANT && esp_spi_can_send(esp);
	u32 xfer_len = packed ? READ_ONCE(context->xfer_len) : SPI_BUF_SIZE;
	struct sk_buff_head frames;
	struct sk_buff *rx_skb = NULL;
	struct esp_spi_tx tx = {};
	const void *tx_buf = NULL;
	void *rx_buf = NULL;
	bool idle_slot, tx_only;
	u32 tx_len = 0;
	int ret;

	if (handshake < 0 || rx_pending < 0) {
		esp_schedule_transport_recovery(esp->adapter);
		return;
	}
	/* Producer and DATA_READY kicks can observe a stale asserted level. */
	if (!esp_spi_next_slot_ready(handshake, context->consumed_handshake_generation,
				     generation))
		return;

	/* Only advertised RX needs an skb up front; see esp_spi_idle_rx_skb().
	 * A packed transaction always lands in rx_idle; see esp_spi_rx_packed(). */
	if (rx_pending && !packed) {
		rx_skb = esp_spi_alloc_skb(SPI_BUF_SIZE);
		if (!rx_skb) {
			esp_err("Failed to alloc SPI RX skb; pausing for transport recovery\n");
			esp_schedule_transport_recovery(esp->adapter);
			return;
		}
	}

	__skb_queue_head_init(&frames);
	/* The config frame takes this transaction; queued frames wait. */
	if (send_cfg)
		esp_spi_pack_config_frame(context);
	else
		tx_len = esp_spi_fill_tx(context, &tx, &frames, xfer_len, packed);
	if (send_cfg || tx_len)
		tx_buf = context->tx_buf;
	else if (!rx_pending)
		return;
	else if (esp_spi_lend_idle_buf(context))
		tx_buf = context->tx_idle;

	/*
	 * With packing, clock what we send or what the firmware may have for
	 * us, whichever is longer. With DATA_READY low it has nothing; an idle
	 * slot has only its header and the size it announces for the next one.
	 * It is one if DATA_READY rose after the firmware armed it.
	 */
	tx_only = packed && !rx_pending;
	idle_slot = packed && rx_pending &&
		    READ_ONCE(context->idle_slot_generation) == generation;
	if (packed)
		xfer_len = min_t(u32, xfer_len,
				 max_t(u32, ALIGN(tx_len, 4),
				       tx_only ? 0 : idle_slot ?
				       ESP_SPI_IDLE_SLOT_LEN : context->rx_len));

	/* The controller writes all of rx_buf on success. */
	if (!tx_only || esp_spi_lend_idle_buf(context))
		rx_buf = rx_skb ? skb_put(rx_skb, SPI_BUF_SIZE) : context->rx_idle;

	/* A reset may have been asked for meanwhile. Nothing more is sent then, and HCI
	 * and RCP cannot go on without a frame which has left the queue. */
	if (!esp_spi_active(esp)) {
		esp_spi_tx_failed(esp, &tx, -ESHUTDOWN, tx.stateful);
		dev_kfree_skb(rx_skb);
		goto free_frames;
	}

	ret = esp_spi_clock_slot(context, generation, tx_buf, rx_buf, xfer_len);
	if (ret) {
		/* Nobody knows what the chip has got, or sent. */
		esp_adapter_err(esp->adapter, "SPI transaction failed: %d\n", ret);
		esp_spi_tx_failed(esp, &tx, ret, true);
		dev_kfree_skb(rx_skb);
		goto free_frames;
	}
	/* Before this transaction's RX: a boot event in it resets packing. */
	if (send_cfg)
		esp_spi_pack_started(context);
	esp_spi_tx_done(esp, &tx);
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
	} else if (packed) {
		esp_spi_rx_packed(context, xfer_len, false);
	} else {
		if (!rx_skb)
			rx_skb = esp_spi_idle_rx_skb(context);
		if (rx_skb && process_rx_buf(context, rx_skb, rx_pending))
			dev_kfree_skb(rx_skb);
	}
	esp_spi_wake_for_next(context, generation);

free_frames:
	while ((rx_skb = __skb_dequeue(&frames)))
		dev_kfree_skb(rx_skb);
}

/* ---- sessions ---- */

static void esp_spi_reboot_frame(struct esp_spi_duplex *context, u16 seq)
{
	struct esp_payload_header *hdr = (void *)context->tx_buf;
	struct command_header *cmd = (void *)(hdr + 1);

	hdr->if_type = ESP_INTERNAL_IF;
	hdr->packet_type = PACKET_TYPE_COMMAND_REQUEST;
	hdr->offset = esp_wire_cpu_to_le16(sizeof(*hdr));
	hdr->len = esp_wire_cpu_to_le16(sizeof(*cmd));
	cmd->cmd_code = CMD_HOST_REBOOT;
	cmd->seq_num = esp_wire_cpu_to_le16(seq);
	hdr->checksum = esp_wire_cpu_to_le16(compute_checksum(context->tx_buf,
							      sizeof(*hdr) + sizeof(*cmd)));
}

/* The result of the reboot command, or -EAGAIN if this is not its answer */
static int esp_spi_reboot_answer(struct esp_spi_duplex *context, u16 seq)
{
	const struct esp_payload_header *hdr = (void *)context->rx_idle;
	const struct command_header *cmd;
	u16 len;

	if (hdr->if_type != ESP_INTERNAL_IF ||
	    hdr->packet_type != PACKET_TYPE_COMMAND_RESPONSE ||
	    !esp_spi_bootstrap_frame_valid(context->esp.adapter, context->rx_idle, false,
					   &len))
		return -EAGAIN;
	cmd = (void *)(context->rx_idle + esp_wire_le16_to_cpu(hdr->offset));
	if (len != sizeof(*cmd) || cmd->len || cmd->reserved1 || cmd->reserved2 ||
	    cmd->cmd_code != CMD_HOST_REBOOT || esp_wire_le16_to_cpu(cmd->seq_num) != seq)
		return -EAGAIN;
	return cmd->cmd_status == CMD_RESPONSE_SUCCESS ? 0 : -EIO;
}

/* Is it a boot event? 1: yes, it is in "boot" now */
static int esp_spi_take_boot(struct esp_spi_duplex *context, struct sk_buff **boot)
{
	const struct esp_payload_header *hdr = (void *)context->rx_idle;
	u16 len;

	if (hdr->if_type != ESP_INTERNAL_IF ||
	    (hdr->packet_type != PACKET_TYPE_EVENT &&
	     hdr->packet_type != PACKET_TYPE_DATA) ||
	    !esp_spi_bootstrap_frame_valid(context->esp.adapter, context->rx_idle, true,
					   &len))
		return 0;
	len += esp_wire_le16_to_cpu(hdr->offset);
	*boot = esp_spi_alloc_skb(len);
	if (!*boot)
		return -ENOMEM;
	skb_put_data(*boot, context->rx_idle, len);
	return 1;
}

/*
 * Look for a boot event which the chip may have sent before the driver came, and
 * otherwise, with "reboot", ask the firmware to restart. That needs no Wi-Fi device,
 * no normal command and no negotiated clock.
 *
 * The answer counts only if it is complete: the firmware restarts a little after the
 * host has clocked it. Old firmware does not know the command, and there is no answer.
 *
 * Return: 1 = boot event, 0 = the chip restarts, <0 = neither.
 */
static int esp_spi_bootstrap(struct esp_spi_duplex *context, struct sk_buff **boot,
			     bool reboot)
{
	struct esp_spi *esp = &context->esp;
	unsigned long end = jiffies +
		msecs_to_jiffies(reboot ? SPI_REBOOT_ACK_TIMEOUT_MS : 400);
	unsigned int frames = 0;
	bool sent = false;
	int ret;

	ret = esp_spi_set_hz(context, SPI_BOOTSTRAP_CLK_MHZ * NUMBER_1M);
	if (ret)
		return ret;
	/* An answer to an earlier attempt may still be waiting. */
	if (reboot && !++context->reboot_seq)
		++context->reboot_seq;
	while (time_before(jiffies, end)) {
		const u32 generation = (u32)atomic_read(&context->handshake_generation);
		const int handshake = esp_spi_line(esp, esp->handshake);
		const int data_ready = esp_spi_line(esp, esp->data_ready);

		if (handshake < 0 || data_ready < 0)
			return handshake < 0 ? handshake : data_ready;
		if (!esp_spi_next_slot_ready(handshake,
					     context->consumed_handshake_generation,
					     generation)) {
			msleep(10);
			continue;
		}
		if (!reboot && !data_ready)
			break;

		memset(context->tx_buf, 0, SPI_BUF_SIZE);
		if (reboot && !sent && (!data_ready || frames++ >= 8)) {
			esp_spi_reboot_frame(context, context->reboot_seq);
			sent = true;
		}
		ret = esp_spi_clock_slot(context, generation, context->tx_buf,
					 context->rx_idle, SPI_BUF_SIZE);
		if (ret)
			return ret;
		if (sent) {
			ret = esp_spi_reboot_answer(context, context->reboot_seq);
			if (ret != -EAGAIN)
				return ret;
		} else {
			ret = esp_spi_take_boot(context, boot);
			if (ret)
				return ret;
		}
		msleep(5);
	}
	return reboot ? -ETIMEDOUT : -ENODATA;
}

static int esp_spi_duplex_restart(struct esp_spi *esp, struct sk_buff **boot)
{
	struct esp_spi_duplex *context = to_duplex(esp);
	bool rescue = context->boot_rescue;

	if (!esp->reset)
		return esp_spi_bootstrap(context, boot, true);
	/* Only after probe: a firmware which has to go cannot save itself with a boot
	 * event it had sent before. */
	context->boot_rescue = false;
	if (rescue && esp_spi_bootstrap(context, boot, false) == 1)
		return 1;
	return esp_spi_pulse_reset(esp, SPI_RESET_SETTLE_MS);
}

/* The chip is not reset at first: it may have a boot event for us already. */
static int esp_spi_duplex_open(struct esp_spi *esp, bool first)
{
	struct esp_spi_duplex *context = to_duplex(esp);

	/* The restart has failed. The core tries it again. */
	if (test_bit(ESP_FW_RESTART_NEEDED, &esp->adapter->state_flags))
		return -EAGAIN;
	if (first)
		context->boot_rescue = true;
	esp_spi_pack_reset(context);
	msleep(200);
	return esp_spi_set_hz(context, SPI_BOOTSTRAP_CLK_MHZ * NUMBER_1M);
}

/* Every slot stands for itself, and a failed one has restarted the chip already. */
static int esp_spi_duplex_resume(struct esp_spi *esp)
{
	return 1;
}

static void esp_spi_free_buffers(struct esp_spi_duplex *context)
{
	kfree(context->tx_buf);
	kfree(context->tx_idle);
	kfree(context->rx_idle);
}

static int esp_spi_duplex_init(struct esp_spi *esp)
{
	struct esp_spi_duplex *context = to_duplex(esp);
	int ret;

	ret = esp_spi_check_controller(esp->spi, true);
	if (ret)
		return ret;
	/*
	 * CPOL/CPHA plus core-managed SPI_CS_HIGH are the only mode bits
	 * accepted by this full-duplex single-lane protocol. This rejects
	 * 3-wire, LSB-first, loopback, dual/quad/octal and NO_TX/NO_RX
	 * semantics without maintaining a version-specific deny-list.
	 */
	if (esp->spi->mode & ~(SPI_CPHA | SPI_CPOL | SPI_CS_HIGH)) {
		dev_err(&esp->spi->dev, "full duplex does not work with SPI mode 0x%x\n",
			(unsigned int)esp->spi->mode);
		return -EINVAL;
	}
	context->hz = esp->spi->max_speed_hz;
	/* Admit one initial assertion that may precede IRQ registration. */
	context->consumed_handshake_generation = -1U;
	/* No edge seen yet: no slot is known to be idle. */
	context->idle_slot_generation = -1U;
	/* tx_buf starts zeroed, so its tail only ever holds bytes of earlier frames. */
	context->tx_buf = kzalloc(SPI_MAX_BUF_SIZE, GFP_KERNEL);
	context->tx_idle = kzalloc(SPI_MAX_BUF_SIZE, GFP_KERNEL);
	context->rx_idle = kmalloc(SPI_MAX_BUF_SIZE, GFP_KERNEL);
	if (!context->tx_buf || !context->tx_idle || !context->rx_idle) {
		esp_spi_free_buffers(context);
		return -ENOMEM;
	}
	mutex_lock(&spi_binding_lock);
	context->cs_change = READ_ONCE(spi_cs_change);
	list_add_tail(&context->node, &spi_bindings);
	mutex_unlock(&spi_binding_lock);
	return 0;
}

static void esp_spi_duplex_exit(struct esp_spi *esp)
{
	struct esp_spi_duplex *context = to_duplex(esp);

	mutex_lock(&spi_binding_lock);
	list_del(&context->node);
	mutex_unlock(&spi_binding_lock);
	esp_spi_free_buffers(context);
}

const struct esp_spi_protocol esp_spi_duplex_protocol = {
	.if_ops = {
		ESP_SPI_IF_OPS,
		.name = "spi",
		.chipset_mask = ESP_SPI_CHIPSETS | BIT_ULL(ESP_FIRMWARE_CHIP_ESP32),
		/* read() runs only from the common RX worker. */
		.features = ESP_IF_F_RX_GRO | ESP_IF_F_RX_CSUM,
		.boot_committed = esp_spi_boot_committed,
	},
	.context_bytes = sizeof(struct esp_spi_duplex),
	.max_mhz = 60,
	.default_mhz = 10,
	.max_frame = SPI_BUF_SIZE - sizeof(struct esp_payload_header),
	.copies_frames = true,
	.needs_handshake = true,
	.tx_queue_len = 100,
	.boot_timeout_ms = ESP_FW_RECOVERY_WATCHDOG_MS,
	.init = esp_spi_duplex_init,
	.exit = esp_spi_duplex_exit,
	.open = esp_spi_duplex_open,
	.resume = esp_spi_duplex_resume,
	.restart = esp_spi_duplex_restart,
	.set_clock = esp_spi_duplex_set_clock,
	.transfer = esp_spi_transact,
	.handshake = esp_spi_duplex_handshake,
	.chip_ready = esp_spi_duplex_chip_ready,
};
