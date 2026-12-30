// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#ifndef __esp_cmd_h_
#define __esp_cmd_h_

#include "esp.h"

#define ESP_NUM_OF_CMD_NODES 20
#define ESP_SIZE_OF_CMD_NODE 2048

#define ESP_CMD_HIGH_PRIO    1
#define ESP_CMD_DFLT_PRIO    0

struct multicast_list {
	struct esp_wifi_device *priv;
	u8 addr_count;
	u8 mcast_addr[MAX_MULTICAST_ADDR_COUNT][MAC_ADDR_LEN];
};


int esp_commands_setup(struct esp_adapter *adapter);
int esp_commands_teardown(struct esp_adapter *adapter);
void esp_cmd_abort_waiters(struct esp_adapter *adapter);
void esp_mlme_init(struct esp_wifi_device *priv);
void esp_mlme_cancel(struct esp_wifi_device *priv);
void esp_mlme_timeout_clear_waits(struct esp_wifi_device *priv);
void esp_mlme_timeout_disarm_if_idle(struct esp_wifi_device *priv);
void esp_cancel_csa(struct esp_wifi_device *priv);
void esp_csa_events_flush(struct esp_wifi_device *priv);
struct esp_csa_event *esp_csa_event_pop(struct esp_wifi_device *priv);
void esp_deliver_disconnect_from_skb(struct esp_wifi_device *priv,
				    struct sk_buff *skb);
int esp_cfg_cleanup(struct esp_adapter *adapter);
int cmd_init_interface(struct esp_wifi_device *priv);
int cmd_deinit_interface(struct esp_wifi_device *priv);
int cmd_init_interface_role(struct esp_wifi_device *priv, u8 if_type);
int cmd_deinit_interface_role(struct esp_wifi_device *priv, u8 if_type);
int cmd_set_mac_role(struct esp_wifi_device *priv, u8 if_type, const u8 *mac_addr);
int cmd_monitor_config(struct esp_adapter *adapter, bool enable, u8 channel);
int process_cmd_resp(struct esp_adapter *adapter, struct sk_buff *skb);
void esp_cmd_transport_failed(struct esp_adapter *adapter, uint8_t cmd_code,
		uint16_t cmd_seq, int error);
void esp_cmd_transport_failed_generation(struct esp_adapter *adapter,
		u8 cmd_code, u16 cmd_seq, int error, u32 generation);
void esp_wifi_put_bss(struct esp_wifi_device *priv);
void esp_wifi_clear_auth_pending(struct esp_wifi_device *priv);
void esp_wifi_clear_assoc_pending(struct esp_wifi_device *priv);
int cmd_scan_request(struct esp_wifi_device *priv,
		struct cfg80211_scan_request *request);
int cmd_get_mac(struct esp_wifi_device *priv);
int cmd_set_mac(struct esp_wifi_device *priv, uint8_t *mac_addr);
int cmd_get_rssi(struct esp_wifi_device *priv);
int process_cmd_event(struct esp_wifi_device *priv, struct sk_buff *skb);
int cmd_connect_request(struct esp_wifi_device *priv,
		struct cfg80211_connect_params *params);
int cmd_auth_request(struct esp_wifi_device *priv,
		struct cfg80211_auth_request *req);
int cmd_assoc_request(struct esp_wifi_device *priv,
		struct cfg80211_assoc_request *req);
int cmd_sta_set_authorized(struct esp_wifi_device *priv, const u8 *bssid,
		bool authorized);
int cmd_disconnect_request(struct esp_wifi_device *priv, u16 reason_code, const uint8_t *mac, u8 subtype);
int cmd_add_station(struct esp_wifi_device *priv, const uint8_t *mac,
		    struct station_parameters *sta, bool is_changed);
int cmd_add_key(struct esp_wifi_device *priv, u8 key_index, bool pairwise,
		const u8 *mac_addr, struct key_params *params);
int cmd_del_key(struct esp_wifi_device *priv, u8 key_index, bool pairwise,
		const u8 *mac_addr);
int cmd_set_default_key(struct esp_wifi_device *priv, u8 key_index);
int cmd_set_ip_address(struct esp_wifi_device *priv, __be32 ip);
int cmd_set_mcast_mac_list(struct esp_wifi_device *priv, struct multicast_list *list);
int cmd_set_tx_power(struct esp_wifi_device *priv, int power);
int cmd_set_power_save(struct esp_wifi_device *priv, bool enabled);
int cmd_set_wow_config(struct esp_wifi_device *priv, struct cfg80211_wowlan *wowlan);
int cmd_get_tx_power(struct esp_wifi_device *priv);
int cmd_set_reg_domain(struct esp_wifi_device *priv, const char *country_code);
int cmd_get_reg_domain(struct esp_wifi_device *priv);
int cmd_init_raw_tp_task_timer(struct esp_adapter *adapter);
int cmd_set_mac(struct esp_wifi_device *priv, uint8_t *mac_addr);
int cmd_set_mode(struct esp_wifi_device *priv, uint8_t mode);
int cmd_set_ie(struct esp_wifi_device *priv, enum ESP_IE_TYPE type, const uint8_t *ie, size_t ie_len);
int cmd_set_ap_config(struct esp_wifi_device *priv, struct esp_ap_config *ap_config);
int cmd_stop_ap(struct esp_wifi_device *priv);
int cmd_mgmt_request(struct esp_wifi_device *priv,
		     struct cfg80211_mgmt_tx_params *req, u64 *cookie);
int cmd_sta_change(struct esp_wifi_device *priv,
		     struct station_parameters *sta_info);
int cmd_update_fw_time(struct esp_wifi_device *priv);
int cmd_process_ota_start(struct esp_adapter *adapter);
int cmd_process_ota_write(struct esp_adapter *adapter, char *ota_chunk, ssize_t nread);
int cmd_process_ota_end(struct esp_adapter *adapter);
int esp_ota_finish_or_recover(struct esp_adapter *adapter, int ret);

int cmd_set_radio_service(struct esp_adapter *adapter, u8 service);
int cmd_get_radio_service(struct esp_adapter *adapter);
#endif
