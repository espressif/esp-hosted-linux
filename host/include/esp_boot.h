// SPDX-License-Identifier: GPL-2.0-only
#ifndef ESP_BOOT_H
#define ESP_BOOT_H

#include "esp.h"

struct esp_boot_metadata {
	struct fw_data fw_data;
	unsigned long seen;
	u32 capabilities;
	u32 ext_capabilities;
	u32 tx_aggr_size;
	u64 rcp_nonce;
	u64 boot_nonce;
	u8 boot_spi_clk;
	u8 boot_chipset;
	u8 parsed_base_mac[MAC_ADDR_LEN] __aligned(2);
	u8 parsed_base_mac_count;
};

bool esp_boot_nonce_seen(const u64 *history, unsigned int count, u64 nonce);
bool esp_boot_nonce_duplicate(const u64 *history, unsigned int count, u64 nonce,
			      u64 current_nonce, bool allow_current);
const u8 *esp_boot_tlv_next(const u8 **cursor, int *remaining);
int esp_parse_boot_metadata(struct esp_adapter *adapter, const u8 *evt_buf,
			    u8 len, struct esp_boot_metadata *meta);

#endif
