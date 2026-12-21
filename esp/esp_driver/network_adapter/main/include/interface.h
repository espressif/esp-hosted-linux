// SPDX-License-Identifier: Apache-2.0
// Copyright 2015-2021 Espressif Systems (Shanghai) PTE LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at

//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

#ifndef __TRANSPORT_LAYER_INTERFACE_H
#define __TRANSPORT_LAYER_INTERFACE_H

#define ESP_HOSTED_RCP_CHUNK_MAX     1400
#define ESP_HOSTED_RCP_TX_HEADROOM   ESP_MAX_OFFSET_SIZE
#define ESP_HOSTED_RCP_TX_TIMEOUT_MS 1000
#define ESP_BOOTUP_EVENT_BUF_SIZE    256

#include "esp_err.h"
#include <stddef.h>

#include "adapter.h"

/*
 * Ensure payload header + alignment padding fits within 16 bytes.
 */
_Static_assert(ESP_MAX_OFFSET_SIZE <= 16,
    "Payload header + alignment padding must fit within 16 bytes.");

#ifdef CONFIG_SOC_WIFI_SUPPORTED
#include "esp_private/wifi.h"

/*
 * Ensure ESP_MAX_OFFSET_SIZE fits within wifi_pkt_rx_ctrl_t headroom.
 */
_Static_assert((ESP_MAX_OFFSET_SIZE) <= sizeof(wifi_pkt_rx_ctrl_t),
    "Max hosted header size exceeds wifi_pkt_rx_ctrl_t size. "
    "Please contact https://github.com/espressif/esp-hosted/issues");
#endif

#ifdef CONFIG_ESP_SDIO_HOST_INTERFACE

#if CONFIG_SOC_SDIO_SLAVE_SUPPORTED
#include "driver/sdio_slave.h"
#else
#error "SDIO is not supported"
#endif

#endif

#define IS_WIFI_DATA_PACKET(buf) \
    ((buf)->pkt_type == PACKET_TYPE_DATA && \
    ((buf)->if_type == ESP_STA_IF || (buf)->if_type == ESP_AP_IF))

typedef enum {
    LENGTH_1_BYTE  = 1,
    LENGTH_2_BYTE  = 2,
    LENGTH_3_BYTE  = 3,
    LENGTH_4_BYTE  = 4,
} byte_length;

typedef void *wlan_buf_handle_t;

typedef enum {
    SDIO = 0,
    SPI = 1,
    USB = 2,
    SPI_HD = 3,
    HOSTED_TRANSPORT_UNSELECTED = 255,
} transport_layer;

typedef enum {
    DEINIT,
    INIT,
    ACTIVE,
    DEACTIVE,
} INTERFACE_STATE;

typedef struct {
    union {
#ifdef CONFIG_ESP_SDIO_HOST_INTERFACE
        sdio_slave_buf_handle_t sdio_buf_handle;
#endif
        wlan_buf_handle_t   wlan_buf_handle;
        void *priv_buffer_handle;
    };
    uint8_t if_type;
    uint8_t if_num;
    uint8_t *payload;
    uint8_t flag;
    uint16_t payload_len;
    uint16_t seq_num;
    /* Test-only sequence copied into the ESP_TEST_IF transport header. */
    uint32_t raw_tp_seq;
    uint32_t raw_tp_run_id;
    uint8_t  pkt_type;

    void (*free_buf_handle)(void *buf_handle);
} interface_buffer_handle_t;

typedef struct {
    /*
    union {
    } phy_context;
    */
    INTERFACE_STATE state;
} interface_handle_t;

typedef struct {
    interface_handle_t * (*init)(void);
    int32_t (*write)(interface_handle_t *handle, interface_buffer_handle_t *buf_handle);
    int (*read)(interface_handle_t *handle, interface_buffer_handle_t *buf_handle);
    esp_err_t (*reset)(interface_handle_t *handle);
    void (*deinit)(interface_handle_t *handle);
} if_ops_t;

typedef struct {
    transport_layer type;
    void *priv;
    if_ops_t *if_ops;
    int (*event_handler)(uint8_t bitmap);
} interface_context_t;

/* Lifecycle operations are owned by the boot task, not by transport
 * callbacks. Selection is immutable until firmware restart. Removal requires
 * all external users of the transport to be quiesced first. */
esp_err_t interface_select_default_transport(void);
esp_err_t interface_select_transport(transport_layer type);
transport_layer interface_selected_transport(void);
/* Human-readable name of the selected transport, for logs. */
const char *interface_transport_name(void);
interface_context_t *interface_insert_driver_for_transport(
    transport_layer type, int (*callback)(uint8_t val));
interface_context_t *interface_insert_driver(int (*callback)(uint8_t val));
interface_handle_t *interface_initialize_driver(void);
int interface_remove_driver(void);

/* Existing wire capability bits, independent of whether WLAN/HCI is enabled.
 * Zero before selection and once the transport has failed or been removed. */
uint32_t interface_transport_wlan_capability(void);
uint32_t interface_transport_bt_capability(void);
uint32_t interface_transport_ext_capability(void);
/* RX buffer size advertised in the BOOT event; zero unless initialized. */
uint32_t esp_hosted_transport_rx_buf_size(void);
/*void generate_startup_event(uint8_t cap);*/
#ifdef CONFIG_ESP_SDIO_HOST_INTERFACE
/* Sole send_task owns this synchronous aggregate storage. */
void sdio_share_tx_scratch(uint8_t *buffer, size_t size);
int32_t sdio_write_aggr(interface_handle_t *handle, uint8_t *payload,
                        uint16_t payload_len);
#endif
esp_err_t send_to_host(uint8_t prio_q_idx, interface_buffer_handle_t *buf_handle);
/* Fill the Wi-Fi TX credit report into an E2H header about to go on the wire. */
void hosted_fc_stamp(struct esp_payload_header *header);
esp_err_t send_to_host_timeout(uint8_t prio_q_idx, interface_buffer_handle_t *buf_handle, TickType_t wait_ticks);
esp_err_t send_bootup_event_to_host(uint32_t cap, uint32_t ext_cap);
void esp_hosted_add_boot_mac_tlv(uint8_t **pos, uint16_t *len);
esp_err_t esp_radio_service_apply(uint8_t requested, uint8_t *active,
                                  uint8_t *flags, uint64_t *rcp_nonce);
void esp_radio_service_snapshot(uint8_t *active, uint64_t *rcp_nonce);
#endif
