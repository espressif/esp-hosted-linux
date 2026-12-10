// Copyright 2015-2024 Espressif Systems (Shanghai) PTE LTD
/* SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0 */

#ifndef __ESP_NETWORK_ADAPTER__H
#define __ESP_NETWORK_ADAPTER__H

#ifndef __packed
#define __packed        __attribute__((__packed__))
#endif

#define PRIO_Q_HIGH                     0
#define PRIO_Q_MID                      1
#define PRIO_Q_LOW                      2
#define MAX_PRIORITY_QUEUES             3
#define MAC_ADDR_LEN                    6
#define MAX_KEY_LEN                     32
#define MAX_SEQ_LEN                     10
#define ESP_MAX_KEY_INDEX               0

/* ESP Payload Header Flags */
#define MORE_FRAGMENT                   (1 << 0)
/* H2E data frame: reserved1 carries the host TX sequence number (see
 * ESP_EXT_CAP_TX_CREDIT). */
#define ESP_H2E_FLAG_TX_SEQ             (1 << 1)
#define MAX_SSID_LEN                    32
#define ESP_SCAN_IE_MAX_LEN             512
#define OTA_CHUNK_SIZE                  1016

#define MAX_MULTICAST_ADDR_COUNT        8

struct esp_payload_header {
	uint8_t          if_type:4;
	uint8_t          if_num:4;
	uint8_t          flags;
	uint8_t          packet_type;
	uint8_t          reserved1;
	uint16_t         len;
	uint16_t         offset;
	uint16_t         checksum;
	uint8_t          reserved2;
	/* Position of union field has to always be last,
	 * this is required for hci_pkt_type */
	union {
		uint8_t      reserved3;
		uint8_t      hci_pkt_type;    /* Packet type for HCI interface */
		uint8_t      priv_pkt_type;   /* Packet type for priv interface */
	};
	/* Do no add anything here */
} __packed;

/* Maximum alignment padding required for DMA */
#define ESP_MAX_ALIGN_PADDING           4

/* Maximum offset = header size (12) + max DMA alignment padding (4) */
#define ESP_MAX_OFFSET_SIZE             (sizeof(struct esp_payload_header) + ESP_MAX_ALIGN_PADDING)

/* Validate offset: must be >= header size and <= ESP_MAX_OFFSET_SIZE */
#define ESP_OFFSET_VALID(offset) \
	((offset) >= sizeof(struct esp_payload_header) && (offset) <= ESP_MAX_OFFSET_SIZE)

struct ieee_mgmt_header {
	uint16_t   frame_control;
	uint16_t   dur;
	uint8_t    da[MAC_ADDR_LEN];
	uint8_t    sa[MAC_ADDR_LEN];
	uint8_t    bssid[MAC_ADDR_LEN];
	uint16_t   seq_ctrl;
} __packed;

#ifndef IEEE_HEADER_SIZE
#define IEEE_HEADER_SIZE                24
#endif

enum ESP_INTERFACE_TYPE {
	ESP_STA_IF,
	ESP_AP_IF,
	ESP_HCI_IF,
	ESP_INTERNAL_IF,
	ESP_TEST_IF,
	/* Stack-agnostic 802.15.4 RCP byte stream (Spinel/HDLC). */
	ESP_RCP_IF,
	ESP_MONITOR_IF,
	ESP_MAX_IF,
};

enum ESP_IE_TYPE{
	IE_BEACON,
	IE_PROBE_RESP,
	IE_ASSOC_RESP,
	IE_RSN,
	IE_BEACON_PROBE_HEAD,
	IE_BEACON_PROBE_TAIL,
};

enum ESP_PACKET_TYPE {
	PACKET_TYPE_DATA,
	PACKET_TYPE_COMMAND_REQUEST,
	PACKET_TYPE_COMMAND_RESPONSE,
	PACKET_TYPE_EVENT,
	PACKET_TYPE_EAPOL,
	PACKET_TYPE_RCP_SESSION,
	PACKET_TYPE_MONITOR,
	/* TX credit report, see ESP_EXT_CAP_TX_CREDIT. */
	PACKET_TYPE_TX_CREDIT = 7,
	/* Transport-local H2E configuration, consumed by the transport. */
	PACKET_TYPE_TRANSPORT_CONFIG = 8,
};

/*
 * SPI frame packing. Firmware that can pack advertises ESP_EXT_CAP_SPI_PACK
 * in its boot event. The host then sends this payload once, as an
 * ESP_INTERNAL_IF frame of PACKET_TYPE_TRANSPORT_CONFIG, and from the next
 * transaction on both sides may pack data frames: STA, AP and test frames
 * back to back, each starting 4-byte aligned, ended by an all-zero header or
 * by the end of the transaction. Other frames still travel one per
 * transaction. The firmware drops the setting with every boot event.
 *
 * The firmware raises DATA_READY before it arms a transaction that carries
 * anything to the host, and keeps it high until then. If DATA_READY is low
 * once HANDSHAKE is high, the host may therefore clock only the bytes it
 * sends, rounded up to 4.
 *
 * Otherwise it clocks what it sends or what the firmware may have for it,
 * whichever is longer. The firmware limits the next transaction when it arms
 * the current one, and says so in an esp_spi_pack_end after the last frame,
 * 4-byte aligned, or after the header of an idle transaction. If the host did
 * not get an announcement, it clocks xfer_len.
 */
#define ESP_SPI_PACK_VERSION            1
#define ESP_SPI_PACK_F_ENABLE           (1u << 0)

struct esp_spi_pack_config {
	uint8_t    version;
	uint8_t    flags;
	uint16_t   reserved;
	/* Most bytes per transaction from now on, little-endian. */
	uint32_t   xfer_len;
} __packed;

/* As long as a payload header, and no valid one: its if_type is 0xF. */
#define ESP_SPI_PACK_END_MAGIC          0xFF

struct esp_spi_pack_end {
	uint8_t    magic;
	uint8_t    reserved[7];
	/* Most bytes the next transaction carries to the host, and their
	 * complement, little-endian. */
	uint16_t   next_len;
	uint16_t   next_len_inv;
} __packed;

#define ESP_RCP_SESSION_VERSION         1

struct esp_rcp_session_marker {
	uint8_t  version;
	uint8_t  reserved[3];
	uint64_t nonce;
} __packed;

enum ESP_RADIO_SERVICE {
	ESP_RADIO_SERVICE_NONE = 0,
	ESP_RADIO_SERVICE_BT = (1u << 0),
	ESP_RADIO_SERVICE_IEEE802154 = (1u << 1),
	ESP_RADIO_SERVICE_ALL = ESP_RADIO_SERVICE_BT |
		ESP_RADIO_SERVICE_IEEE802154,
	ESP_RADIO_SERVICE_MAX = ESP_RADIO_SERVICE_ALL + 1,
};

#define ESP_RADIO_SERVICE_MASK ESP_RADIO_SERVICE_ALL
#define ESP_RADIO_SERVICE_F_RESTART_REQUIRED (1u << 0)

enum ESP_HOST_INTERRUPT {
	ESP_OPEN_DATA_PATH,
	ESP_CLOSE_DATA_PATH,
	ESP_RESET,
	ESP_POWER_SAVE_ON,
	ESP_POWER_SAVE_OFF,
};

enum ESP_CAPABILITIES {
	ESP_WLAN_SDIO_SUPPORT = (1 << 0),
	ESP_BT_UART_SUPPORT = (1 << 1),
	ESP_BT_SDIO_SUPPORT = (1 << 2),
	ESP_BLE_ONLY_SUPPORT = (1 << 3),
	ESP_BR_EDR_ONLY_SUPPORT = (1 << 4),
	ESP_WLAN_SPI_SUPPORT = (1 << 5),
	ESP_BT_SPI_SUPPORT = (1 << 6),
	ESP_CHECKSUM_ENABLED = (1 << 7),
	ESP_WLAN_GCMP_SUPPORT = (1 << 8),
	ESP_WLAN_USB_SUPPORT = (1 << 9),
	ESP_BT_USB_SUPPORT = (1 << 10),
	ESP_WLAN_MONITOR_SUPPORT = (1 << 11),
};

/* RCP remains an independently negotiated feature capability. */
enum ESP_EXT_CAPABILITIES {
	/* Legacy semantic: RCP is already active and boot event carries a nonce. */
	ESP_EXT_CAP_RCP = (1u << 6), /* Align with esp-hosted-mcu ESP_EXT_CAP_OT. */
	/* New semantic: host may select a secondary-radio personality at runtime. */
	ESP_EXT_CAP_RADIO_SERVICE_CTRL = (1u << 14),
	/* RCP implementation is compiled and can be activated by the runtime selector. */
	ESP_EXT_CAP_RCP_AVAILABLE = (1u << 15),
	/* Firmware can append host-provided IEs to active-scan probe requests. */
	ESP_EXT_CAP_SCAN_IE = (1u << 16),
	/* Physical Hosted bus, independent of WLAN service availability. */
	ESP_EXT_CAP_TRANSPORT_SDIO = (1u << 17),
	ESP_EXT_CAP_TRANSPORT_SPI = (1u << 18),
	ESP_EXT_CAP_TRANSPORT_USB = (1u << 19),
	ESP_EXT_CAP_RAW_TP_FINITE = (1u << 22),
	/* Wi-Fi TX credits. The host numbers its STA/AP data frames
	 * (ESP_H2E_FLAG_TX_SEQ, reserved1). Firmware reports, in E2H STA/AP data
	 * frames and in PACKET_TYPE_TX_CREDIT frames, the last sequence number
	 * it took (reserved1) and the frames it still holds for Wi-Fi TX plus
	 * one (reserved3, zero = no report). PACKET_TYPE_TX_CREDIT payload
	 * byte 0 is the window: the host stops its netdevs while
	 * frames in transit + frames held >= window. */
	ESP_EXT_CAP_TX_CREDIT = (1u << 23),
	/* BOOT carries an independent firmware-incarnation nonce. */
	ESP_EXT_CAP_BOOT_NONCE = (1u << 24),
	/* SPI: several data frames per transaction, see struct esp_spi_pack_config. */
	ESP_EXT_CAP_SPI_PACK = (1u << 26),
};

#define ESP_EXT_CAP_TRANSPORT_MASK (ESP_EXT_CAP_TRANSPORT_SDIO | \
                                    ESP_EXT_CAP_TRANSPORT_SPI | \
                                    ESP_EXT_CAP_TRANSPORT_USB)

#define ESP_EXT_CAP_RCP_ANY (ESP_EXT_CAP_RCP | ESP_EXT_CAP_RCP_AVAILABLE)

typedef enum {
	ESP_TEST_RAW_TP_HOST_TO_ESP = (1 << 0),
	ESP_TEST_RAW_TP_ESP_TO_HOST = (1 << 1)
} ESP_RAW_TP_MEASUREMENT;

enum ESP_INTERNAL_MSG {
	ESP_INTERNAL_BOOTUP_EVENT = 1,
};

enum ESP_BOOTUP_TAG_TYPE {
	ESP_BOOTUP_CAPABILITY,
	ESP_BOOTUP_FW_DATA,
	ESP_BOOTUP_SPI_CLK_MHZ,
	ESP_BOOTUP_FIRMWARE_CHIP_ID,
	ESP_BOOTUP_TEST_RAW_TP,
	ESP_BOOTUP_RX_BUF_SIZE,
	/* u32 little-endian ESP_EXT_CAPABILITIES bitmask. */
	ESP_BOOTUP_EXT_CAPABILITY,
	/* u64 little-endian nonce used by legacy active-at-boot RCP firmware. */
	ESP_BOOTUP_RCP_SESSION_NONCE,
	/* 6-byte configured base MAC followed by one universal MAC count. */
	ESP_BOOTUP_BASE_MAC_INFO,
	/* Opaque nonzero 8-byte value, unchanged until firmware restarts. */
	ESP_BOOTUP_BOOT_NONCE = 12,
};

enum COMMAND_CODE {
	CMD_INIT_INTERFACE = 1,
	CMD_SET_MAC = 2,
	CMD_GET_MAC = 3,
	CMD_SCAN_REQUEST = 4,
	CMD_STA_CONNECT = 5,
	CMD_DISCONNECT = 6,
	CMD_DEINIT_INTERFACE = 7,
	CMD_ADD_KEY = 8,
	CMD_DEL_KEY = 9,
	CMD_SET_DEFAULT_KEY = 10,
	CMD_STA_AUTH = 11,
	CMD_STA_ASSOC = 12,
	CMD_SET_IP_ADDR = 13,
	CMD_SET_MCAST_MAC_ADDR = 14,
	CMD_GET_TXPOWER = 15,
	CMD_SET_TXPOWER = 16,
	CMD_GET_REG_DOMAIN = 17,
	CMD_SET_REG_DOMAIN = 18,
	CMD_RAW_TP_ESP_TO_HOST = 19,
	CMD_RAW_TP_HOST_TO_ESP = 20,
	CMD_SET_WOW_CONFIG = 21,
	CMD_SET_MODE = 22,
	CMD_SET_IE = 23,
	CMD_AP_CONFIG = 24,
	CMD_MGMT_TX = 25,
	CMD_AP_STATION = 26,
	CMD_STA_RSSI = 27,
	CMD_SET_TIME = 28,
	CMD_START_OTA_UPDATE = 29,
	CMD_START_OTA_WRITE = 30,
	CMD_START_OTA_END = 31,
	CMD_STA_SET_AUTHORIZED = 32,
	CMD_SET_RADIO_SERVICE = 33,
	CMD_GET_RADIO_SERVICE = 34,
	/* Keep published master wire IDs unchanged. ID 36 is reserved. */
	CMD_HOST_REBOOT = 35,
	CMD_MONITOR_CONFIG = 37,
	/* QSPI raw-bidirectional test; new append-only ID after master commands. */
	CMD_RAW_TP_BIDIRECTIONAL = 38,
	/* Station modem-sleep. cmd_set_get_val.value is ESP_PS_OFF or ESP_PS_MIN.
	 * Not light sleep, and not WIFI_PS_MAX_MODEM. */
	CMD_SET_POWER_SAVE = 39,
	/* Append-only: the channel the radio operates on (the home channel, not
	 * where a scan has hopped to). Valid while the station is connected or
	 * the SoftAP runs. Reply payload: one little-endian u32. */
	CMD_GET_HOME_CHANNEL = 40,
	CMD_MAX,
};

/* CMD_SET_POWER_SAVE payload. nl80211 only has on/off. */
#define ESP_PS_OFF	0 /* WIFI_PS_NONE */
#define ESP_PS_MIN	1 /* WIFI_PS_MIN_MODEM */

enum EVENT_CODE {
	EVENT_SCAN_RESULT = 1,
	EVENT_STA_CONNECT,
	EVENT_STA_DISCONNECT,
	EVENT_AUTH_RX,
	EVENT_ASSOC_RX,
	EVENT_AP_MGMT_RX,
	EVENT_CHANNEL_SWITCH = 8,
};

enum COMMAND_RESPONSE_TYPE {
	CMD_RESPONSE_PENDING,
	CMD_RESPONSE_FAIL,
	CMD_RESPONSE_SUCCESS,
	CMD_RESPONSE_BUSY,
	CMD_RESPONSE_UNSUPPORTED,
	CMD_RESPONSE_INVALID,
};

struct command_header {
	uint8_t    cmd_code;
	uint8_t    cmd_status;
	uint16_t   len;
	uint16_t   seq_num;
	uint8_t    reserved1;
	uint8_t    reserved2;
} __packed;

struct cmd_radio_service {
	struct command_header header;
	uint8_t requested;
	uint8_t active;
	uint8_t flags;
	uint8_t reserved;
	uint64_t rcp_session_nonce;
} __packed;

#define ESP_MONITOR_META_VERSION 1

#define ESP_MONITOR_FLAG_FCS_PRESENT (1U << 0)
#define ESP_MONITOR_FLAG_FCS_BAD     (1U << 1)
#define ESP_MONITOR_FLAG_SHORT_GI    (1U << 2)
#define ESP_MONITOR_FLAG_HT          (1U << 3)
#define ESP_MONITOR_FLAG_CCK         (1U << 4)

struct cmd_monitor_config {
	struct command_header header;
	uint8_t enable;
	uint8_t channel;
	uint8_t secondary_channel;
	uint8_t reserved;
} __packed;

/* Versioned little-endian metadata preceding each raw 802.11 monitor frame. */
struct esp_monitor_meta_v1 {
	uint8_t version;
	uint8_t frame_type;
	uint8_t channel;
	int8_t rssi;
	uint8_t rate;
	uint8_t sig_mode;
	uint8_t mcs;
	uint8_t cwb;
	uint8_t secondary_channel;
	uint8_t antenna;
	uint8_t flags;
	uint8_t reserved;
	uint16_t frame_len;
	uint32_t timestamp_us;
} __packed;

struct cmd_ota_update_request {
	struct command_header header;
	uint16_t   ota_binary_len;
	char       ota_binary[];
} __packed;

struct scan_request {
	struct     command_header header;
	uint8_t    bssid[MAC_ADDR_LEN];
	uint16_t   duration;
	char       ssid[MAX_SSID_LEN+1];
	uint8_t    channel;
	/* Length of ie[]. Takes the two former reserved bytes. */
	uint16_t   ie_len;
	/* Channel list for a multi-channel scan (channel == 0), same layout as
	 * wifi_scan_channel_bitmap_t. Both zero: scan all channels. */
	uint16_t   chan_bitmap_2g;
	uint32_t   chan_bitmap_5g;
	/* Probe-request IEs of the host, ie_len bytes. Must stay last. */
	uint8_t    ie[];
} __packed;

struct cmd_config_mac_address {
	struct     command_header header;
	uint8_t    mac_addr[MAC_ADDR_LEN];
	uint8_t    pad[2];
} __packed;

struct cmd_config_ie {
	struct     command_header header;
	uint8_t    ie_type;
	uint8_t    pad;
	uint16_t   ie_len;
	uint8_t    ie[];
} __packed;

struct esp_ap_config {
    uint8_t ssid[32];
    uint8_t ssid_len;
    uint8_t channel;
    uint8_t authmode;
    uint8_t ssid_hidden;
    uint8_t max_connection;
    uint8_t pairwise_cipher;
    uint8_t pmf_cfg;
    uint8_t sae_pwe_h2e;
    uint16_t beacon_interval;
    uint16_t inactivity_timeout;
    uint8_t privacy;
    uint8_t csa_count;
    uint8_t dtim_period;
} __packed;

struct cmd_ap_config {
	struct command_header header;
	struct esp_ap_config ap_config;
} __packed;

#define ADD_STA 0
#define CHANGE_STA 1
#define DEL_STA 2

struct cmd_ap_sta_param {
	uint8_t mac[6];
	uint16_t cmd;
	uint32_t sta_flags_mask, sta_flags_set;
	uint32_t sta_modify_mask;
	int32_t listen_interval;
	uint16_t aid;
	uint8_t ext_capab[6];
	uint8_t supported_rates[12];
	uint8_t ht_caps[28];
	uint8_t vht_caps[14];
	uint8_t pad1[2];
	uint8_t he_caps[27];
	uint8_t pad2;
} __packed;

struct cmd_ap_add_sta_config {
	struct command_header header;
	struct cmd_ap_sta_param sta_param;
} __packed;

struct cmd_sta_auth {
	struct     command_header header;
	uint8_t    bssid[MAC_ADDR_LEN];
	uint8_t    channel;
	uint8_t    auth_type;
	char       ssid[MAX_SSID_LEN+1];
	uint8_t    key_len;
	uint8_t    key[27];
	uint8_t    auth_data_len;
	uint8_t    pad[2];
	uint8_t    auth_data[];
} __packed;

struct raw_tp_packet {
	uint32_t   seq;
	uint32_t   run_id;
} __packed;

struct cmd_raw_tp {
	struct command_header header;
	uint32_t   run_id;
} __packed;

/* Optional, capability-gated extension; legacy command stays unchanged. */
#define ESP_RAW_TP_MAX_FRAMES 1000000U
struct cmd_raw_tp_finite {
	struct cmd_raw_tp base;
	uint32_t frame_count;
} __packed;

struct cmd_mgmt_tx {
        struct     command_header header;
        uint8_t    channel;
        uint8_t    offchan;
        uint32_t   wait;
        uint8_t    no_cck;
        uint8_t    dont_wait_for_ack;
        uint64_t   mgmt_tx_id;
        uint32_t   len;
        uint8_t    buf[];
} __packed;

struct cmd_mgmt_tx_unmarked {
        struct     command_header header;
        uint8_t    channel;
        uint8_t    offchan;
        uint32_t   wait;
        uint8_t    no_cck;
        uint8_t    dont_wait_for_ack;
        uint32_t   len;
        uint8_t    buf[];
} __packed;

struct cmd_sta_assoc {
	struct     command_header header;
	uint8_t    assoc_ie_len;
	uint8_t    is_reassoc;
	uint8_t    control_port;
	uint8_t    pad[1];
	uint8_t    assoc_ie[];
} __packed;

struct cmd_sta_set_authorized {
	struct     command_header header;
	uint8_t    bssid[MAC_ADDR_LEN];
	uint8_t    authorized;
	uint8_t    pad;
} __packed;

struct cmd_sta_connect {
	struct     command_header header;
	uint8_t    bssid[MAC_ADDR_LEN];
	uint16_t   assoc_flags;
	char       ssid[MAX_SSID_LEN+1];
	uint8_t    channel;
	uint8_t    is_auth_open;
	uint8_t    assoc_ie_len;
	uint8_t    assoc_ie[];
} __packed;

#define DISCONNECT_TYPE_DEAUTH   0
#define DISCONNECT_TYPE_DISASSOC 1
#define DISCONNECT_TYPE_LOCAL    2

struct cmd_disconnect {
	struct     command_header header;
	uint16_t   reason_code;
	uint8_t    mac[MAC_ADDR_LEN];
} __packed;

struct cmd_set_ip_addr {
	struct command_header header;
	uint32_t ip;
} __packed;

struct cmd_set_mcast_mac_addr {
	struct command_header header;
	uint8_t count;
	uint8_t mcast_addr[MAX_MULTICAST_ADDR_COUNT][MAC_ADDR_LEN];
} __packed;

struct wifi_sec_key {
	uint32_t   algo;
	uint32_t   index;
	uint8_t    data[MAX_KEY_LEN];
	uint32_t   len;
	uint8_t    mac_addr[MAC_ADDR_LEN];
	uint8_t    seq[MAX_SEQ_LEN];
	uint32_t   seq_len;
	uint8_t    del;
	uint8_t    set_cur;
	uint8_t    pad[2];
} __packed;

struct cmd_set_get_val {
	struct     command_header header;
	uint32_t   value;
} __packed;

struct cmd_wow_config {
	struct command_header header;
	uint8_t any;
	uint8_t disconnect;
	uint8_t magic_pkt;
	uint8_t four_way_handshake;
	uint8_t eap_identity_req;
} __packed;

struct cmd_reg_domain {
	struct     command_header header;
	char       country_code[4];  /* 4 for padding */
} __packed;

struct cmd_key_operation {
	struct     command_header header;
	struct     wifi_sec_key key;
} __packed;

struct event_header {
	uint8_t    event_code;
	uint8_t    status;
	uint16_t   len;
} __packed;

/* esp_event_channel_switch.is_started values */
#define ESP_CSA_EVENT_COMPLETE		0	/* switch done, radio is on new_channel */
#define ESP_CSA_EVENT_STARTED		1	/* countdown started, radio still on old_channel */
#define ESP_CSA_EVENT_CANCELLED		2	/* countdown withdrawn, radio stayed on new_channel */

/* The event is sent for the SoftAP (if_type AP) and, with is_started
 * ESP_CSA_EVENT_COMPLETE and count 0, for a station whose home channel
 * moved because the upstream AP switched (if_type STA). */
struct esp_event_channel_switch {
	struct     event_header header;
	/* CANCELLED: old_channel is the channel that was being announced */
	uint8_t    old_channel;
	/* CANCELLED: new_channel is the channel the SoftAP stayed on */
	uint8_t    new_channel;
	uint8_t    count;
	uint8_t    is_started; /* ESP_CSA_EVENT_* */
} __packed;

struct scan_event {
	struct     event_header header;
	uint8_t    bssid[MAC_ADDR_LEN];
	uint8_t    frame_type;
	uint8_t    channel;
	uint32_t   rssi;
	uint64_t   tsf;
	uint16_t   frame_len;
	uint8_t    pad[2];
	uint8_t    frame[0];
} __packed;

struct auth_event {
	struct     event_header header;
	uint8_t    bssid[MAC_ADDR_LEN];
	uint8_t    frame_type;
	uint8_t    channel;
	uint32_t   rssi;
	uint64_t   tsf;
	uint16_t   frame_len;
	uint16_t   auth_seq;
	uint8_t    frame[0];
} __packed;

struct assoc_event {
	struct     event_header header;
	uint8_t    bssid[MAC_ADDR_LEN];
	uint8_t    frame_type;
	uint8_t    channel;
	char       ssid[MAX_SSID_LEN+1];
	uint8_t    pad;
	uint16_t   assoc_seq;
	uint16_t   frame_len;
	uint32_t   rssi;
	uint64_t   tsf;
	uint8_t    frame[0];
} __packed;

struct mgmt_event {
        struct     event_header header;
        int32_t    nf;
        int32_t    rssi;
        int32_t    chan;
        uint32_t   frame_len;
        uint8_t    frame[0];
} __packed;

struct disconnect_event {
	struct     event_header header;
	uint8_t    bssid[MAC_ADDR_LEN];
	char       ssid[MAX_SSID_LEN+1];
	uint8_t    reason;
	uint16_t   disconnect_seq;
} __packed;

struct cmd_config_mode {
	struct     command_header header;
	uint16_t   mode;
	uint8_t    pad[2];
} __packed;

struct cmd_set_time {
	struct     command_header header;
	uint64_t   sec;
	uint64_t   usec;
} __packed;

struct esp_internal_bootup_event {
	struct     event_header header;
	uint8_t    len;
	uint8_t    pad[3];
	uint8_t    data[0];
} __packed;

struct fw_version {
	char       project_name[3];
	uint8_t    major1;
	uint8_t    major2;
	uint8_t    minor;
	uint8_t    revision_patch_1;
	uint8_t    revision_patch_2;
} __packed;

struct fw_data {
	struct     fw_version version;
	uint32_t   last_reset_reason;
} __packed;



static inline uint16_t compute_checksum(uint8_t *buf, uint16_t len)
{
	uint32_t checksum = 0;

	while (len && ((unsigned long)buf & 3)) {
		checksum += *buf++;
		len--;
	}
	while (len >= 4) {
		uint32_t pairs = 0;
		unsigned int words = len / 4;

		/* Each 16-bit lane sums at most 64 pairs, so carries stay local. */
		if (words > 64)
			words = 64;
		len -= words * 4;
		while (words--) {
			uint32_t word;

			/* The byte-wise prefix aligns buf to a 4-byte boundary. */
			__builtin_memcpy(&word, buf, sizeof(word));
			pairs += (word & 0x00ff00ffU) + ((word >> 8) & 0x00ff00ffU);
			buf += 4;
		}
		checksum += (pairs & 0xffffU) + (pairs >> 16);
	}
	while (len--)
		checksum += *buf++;

	return (uint16_t)checksum;
}

#endif
