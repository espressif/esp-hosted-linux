// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#ifndef _esp_api__h_
#define _esp_api__h_

#include "esp.h"
#include "esp_utils.h"

#define RET_ON_FAIL(x)                                                \
	do {                                                          \
		int ret = (x);                                        \
		if (!!(ret)) {                                        \
		    esp_err("%s failure, ret: %d\n", #x, ret);        \
		    return ret;                                       \
		}                                                     \
	} while (0);                                                  \

void esp_stop_binding_admission(void);
void esp_mark_all_adapters_unloading(void);
void esp_binding_probe_complete(struct esp_adapter *adapter);
/* Close recovery admission before a transport cancels its last work. */
void esp_mark_transport_removing(struct esp_adapter *adapter);
void esp_prepare_adapter_for_remove(struct esp_adapter *adapter);
void esp_stop_adapter_control_work(struct esp_adapter *adapter);
void esp_queue_control_work(struct esp_adapter *adapter, struct work_struct *work);
void esp_drain_adapter_work(struct esp_adapter *adapter);
void esp_arm_fw_recovery_work(struct esp_adapter *adapter,
		unsigned int delay_ms, bool restart_timer);
struct esp_adapter *esp_alloc_binding_adapter(u8 transport_type, const char *reprobe_key,
					      const char *identity);
void esp_free_binding_adapter(struct esp_adapter *adapter);
void esp_adapter_get(struct esp_adapter *adapter);
void esp_adapter_put(struct esp_adapter *adapter);
int esp_register_device_identity(struct esp_adapter *adapter);
int esp_remove_card(struct esp_adapter *adapter, bool notify_fw);
void esp_process_new_packet_intr(struct esp_adapter *adapter);
struct esp_wifi_device *get_priv_from_payload_header(struct esp_adapter *adapter,
						      struct esp_payload_header *header);
int esp_send_packet(struct esp_adapter *adapter, struct sk_buff *skb);
u8 esp_is_bt_supported_over_sdio(u32 cap);
void esp_tx_pause(struct esp_wifi_device *priv);
void esp_tx_resume(struct esp_wifi_device *priv);
void esp_tx_resume_all(struct esp_adapter *adapter);
void esp_tx_pause_all(struct esp_adapter *adapter);
void esp_init_priv(struct net_device *ndev);
void esp_port_open(struct esp_wifi_device *priv);
void esp_port_close(struct esp_wifi_device *priv);
int esp_validate_chipset(struct esp_adapter *adapter, u8 chipset);
int esp_adjust_transport_clock(struct esp_adapter *adapter, u8 clock_mhz);
int process_test_capabilities(struct esp_adapter *adapter, u32 raw_tp_mode);
const char *esp_radio_service_name(u8 service);
bool esp_snapshot_base_mac(struct esp_adapter *adapter, u8 mac[MAC_ADDR_LEN],
			   u8 *count);
int esp_get_single_adapter_firmware_version(char *buf, size_t size);
int esp_transport_shutdown(struct esp_adapter *adapter);
int esp_start_ota(struct esp_adapter *adapter, const char *path);
void esp_schedule_transport_recovery(struct esp_adapter *adapter);
bool esp_expect_boot_replay(struct esp_adapter *adapter, u32 generation);
void esp_schedule_fw_reset_recovery(struct esp_adapter *adapter);
void esp_request_firmware_restart(struct esp_adapter *adapter);
void esp_restart_firmware(struct esp_adapter *adapter);
void esp_restart_firmware_generation(struct esp_adapter *adapter, u32 expected);
bool esp_restart_firmware_transport_generation(struct esp_adapter *adapter,
		u32 expected);
bool esp_complete_reset_attempt(struct esp_adapter *adapter, u32 attempt_id, int ret);


#endif
