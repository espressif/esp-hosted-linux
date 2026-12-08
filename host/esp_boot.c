// SPDX-License-Identifier: GPL-2.0-only
#include "esp_boot.h"
#include "esp_if.h"
#include "esp_utils.h"

/* Zero means no runtime nonce (legacy firmware). Caller serializes access. */
bool esp_boot_nonce_seen(const u64 *history, unsigned int count, u64 nonce)
{
	unsigned int i;

	if (!nonce)
		return false;
	for (i = 0; i < count; i++)
		if (history[i] == nonce)
			return true;
	return false;
}

bool esp_boot_nonce_duplicate(const u64 *history, unsigned int count, u64 nonce,
			      u64 current_nonce, bool allow_current)
{
	if (allow_current && nonce && nonce == current_nonce)
		return false;
	return esp_boot_nonce_seen(history, count, nonce);
}

const u8 *esp_boot_tlv_next(const u8 **cursor, int *remaining)
{
	const u8 *tlv = *cursor;
	unsigned int size;

	if (*remaining < 2)
		return NULL;
	size = tlv[1] + 2;
	if (size > (unsigned int)*remaining)
		return NULL;

	*cursor += size;
	*remaining -= size;
	return tlv;
}

/* Parse into a local snapshot. No session metadata is committed here. */
int esp_parse_boot_metadata(struct esp_adapter *adapter,
				   const u8 *evt_buf, u8 len,
				   struct esp_boot_metadata *meta)
{
	int len_left = len, tag_len;
	const u8 *pos = NULL, *cursor = evt_buf;

	while (len_left) {
		pos = esp_boot_tlv_next(&cursor, &len_left);
		if (!pos)
			goto malformed;
		tag_len = pos[1];

		/* Known singleton tags occupy a compact, contiguous wire range. */
		if ((*pos <= ESP_BOOTUP_BASE_MAC_INFO && *pos != ESP_BOOTUP_TEST_RAW_TP) ||
		    *pos == ESP_BOOTUP_BOOT_NONCE) {
			if (meta->seen & BIT(*pos))
				goto malformed;
			meta->seen |= BIT(*pos);
		}

		switch (*pos) {
		case ESP_BOOTUP_CAPABILITY:
			if (tag_len == 1) {
				meta->capabilities = pos[2];
			} else if (tag_len == 2) {
				__le16 cap_le;

				memcpy(&cap_le, pos + 2, sizeof(cap_le));
				meta->capabilities = le16_to_cpu(cap_le);
			} else if (tag_len == 4) {
				__le32 cap_le;

				memcpy(&cap_le, pos + 2, sizeof(cap_le));
				meta->capabilities = le32_to_cpu(cap_le);
			} else {
				goto malformed;
			}
			break;
		case ESP_BOOTUP_EXT_CAPABILITY: {
			__le32 ext_cap_le;

			if (tag_len != sizeof(ext_cap_le))
				goto malformed;
			memcpy(&ext_cap_le, pos + 2, sizeof(ext_cap_le));
			meta->ext_capabilities = le32_to_cpu(ext_cap_le);
			break;
		}
		case ESP_BOOTUP_BASE_MAC_INFO:
			/* ESP-IDF derives the extra universal MACs by 8-bit
			 * addition to the last octet, so a range may wrap
			 * (e.g. ..:FE with count 4). That is a valid identity. */
			if (tag_len != MAC_ADDR_LEN + 1 ||
			    (pos[2 + MAC_ADDR_LEN] != 1 &&
			     pos[2 + MAC_ADDR_LEN] != 2 &&
			     pos[2 + MAC_ADDR_LEN] != 4))
				goto malformed;
			/* TLVs can begin at odd addresses. Validate an aligned copy. */
			memcpy(meta->parsed_base_mac, pos + 2, MAC_ADDR_LEN);
			if (!is_valid_ether_addr(meta->parsed_base_mac))
				goto malformed;
			meta->parsed_base_mac_count = pos[2 + MAC_ADDR_LEN];
			break;
		case ESP_BOOTUP_BOOT_NONCE: {
			__le64 nonce_le;

			if (tag_len != sizeof(nonce_le))
				goto malformed;
			memcpy(&nonce_le, pos + 2, sizeof(nonce_le));
			meta->boot_nonce = le64_to_cpu(nonce_le);
			if (!meta->boot_nonce)
				goto malformed;
			break;
		}
		case ESP_BOOTUP_RCP_SESSION_NONCE: {
			__le64 nonce_le;

			if (tag_len != sizeof(nonce_le))
				goto malformed;
			memcpy(&nonce_le, pos + 2, sizeof(nonce_le));
			meta->rcp_nonce = le64_to_cpu(nonce_le);
			break;
		}
		case ESP_BOOTUP_RX_BUF_SIZE: {
			__le32 rx_buf_size_le;

			if (tag_len != sizeof(rx_buf_size_le))
				goto malformed;
			memcpy(&rx_buf_size_le, pos + 2, sizeof(rx_buf_size_le));
			meta->tx_aggr_size = le32_to_cpu(rx_buf_size_le);
			if (!adapter->if_ops || !meta->tx_aggr_size ||
			    meta->tx_aggr_size > adapter->if_ops->tx_aggregate_max ||
			    !adapter->if_ops->tx_aggregate_align ||
			    meta->tx_aggr_size % adapter->if_ops->tx_aggregate_align)
				goto malformed;
			break;
		}
		case ESP_BOOTUP_FIRMWARE_CHIP_ID:
			if (tag_len != 1)
				goto malformed;
			meta->boot_chipset = pos[2];
			break;
		case ESP_BOOTUP_FW_DATA:
			if (tag_len != sizeof(meta->fw_data))
				goto malformed;
			memcpy(&meta->fw_data, pos + 2, sizeof(meta->fw_data));
			break;
		case ESP_BOOTUP_SPI_CLK_MHZ:
			if (tag_len != 1 || !pos[2])
				goto malformed;
			meta->boot_spi_clk = pos[2];
			break;
		default:
			esp_adapter_warn(adapter, "Unsupported tag=%x in boot-up event\n", *pos);
		}
	}

	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;

	if (!(meta->seen & BIT(ESP_BOOTUP_CAPABILITY)) ||
	    !(meta->seen & BIT(ESP_BOOTUP_FIRMWARE_CHIP_ID)) ||
	    !(meta->seen & BIT(ESP_BOOTUP_FW_DATA))) {
		esp_adapter_err(adapter, "Firmware BOOT missing required TLV(s), seen=%lx\n", meta->seen);
		return -EPROTO;
	}

	if (!adapter->if_ops) {
		esp_adapter_err(adapter, "BOOT has no transport operations\n");
		return -EPROTO;
	}
	/* A new image explicitly identifies its physical bus. Old images
	 * still require the matching WLAN capability. Never let an explicit
	 * contradictory bus receipt pass through the legacy path. */
	if (meta->ext_capabilities & ESP_EXT_CAP_TRANSPORT_MASK) {
		u32 expected;

		switch (adapter->if_ops->wlan_cap) {
		case ESP_WLAN_SPI_SUPPORT:
			expected = ESP_EXT_CAP_TRANSPORT_SPI;
			break;
		case ESP_WLAN_SDIO_SUPPORT:
			expected = ESP_EXT_CAP_TRANSPORT_SDIO;
			break;
		case ESP_WLAN_USB_SUPPORT:
			expected = ESP_EXT_CAP_TRANSPORT_USB;
			break;
		default:
			esp_adapter_err(adapter, "BOOT unknown host transport capability 0x%x\n",
					adapter->if_ops->wlan_cap);
			return -EPROTO;
		}
		if ((meta->ext_capabilities & ESP_EXT_CAP_TRANSPORT_MASK) != expected) {
			esp_adapter_err(adapter, "BOOT transport mismatch for %s: expected 0x%x reported 0x%x\n",
					adapter->if_ops->name, expected,
					meta->ext_capabilities & ESP_EXT_CAP_TRANSPORT_MASK);
			return -EPROTO;
		}
	} else if (!(meta->capabilities & adapter->if_ops->wlan_cap)) {
		esp_adapter_err(adapter, "Firmware lacks transport capability for %s (0x%x)\n",
				adapter->if_ops->name, meta->capabilities);
		return -EPROTO;
	}

	if (!!(meta->ext_capabilities & ESP_EXT_CAP_BOOT_NONCE) !=
	    !!(meta->seen & BIT(ESP_BOOTUP_BOOT_NONCE)))
		goto malformed;

	if ((meta->seen & BIT(ESP_BOOTUP_RCP_SESSION_NONCE)) &&
	    (!(meta->ext_capabilities & ESP_EXT_CAP_RCP) || !meta->rcp_nonce)) {
		esp_adapter_err(adapter, "Invalid RCP session nonce in BOOT\n");
		return -EPROTO;
	}
	if ((meta->ext_capabilities & ESP_EXT_CAP_RCP) &&
	    !(meta->ext_capabilities & ESP_EXT_CAP_RADIO_SERVICE_CTRL) && !meta->rcp_nonce) {
		esp_adapter_err(adapter, "Fixed-at-BOOT RCP firmware missing session nonce\n");
		return -EPROTO;
	}

	return 0;

malformed:
	esp_adapter_err(adapter, "Malformed or duplicate BOOT TLV, tag=%d\n", pos ? *pos : -1);
	return -EPROTO;
}
