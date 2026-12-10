// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#ifndef __esp__h_
#define __esp__h_

#include <linux/version.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/interrupt.h>
#include <linux/netdevice.h>
#include <linux/inetdevice.h>
#include <linux/etherdevice.h>
#include <linux/spinlock.h>
#include <linux/rwsem.h>
#include <linux/kref.h>
#include <net/cfg80211.h>
#include <net/gro_cells.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>
#include "adapter.h"
#include "utils.h"

#define ESP_IF_TYPE_SDIO        1
#define ESP_IF_TYPE_SPI         2
#define ESP_IF_TYPE_USB         3

/* Network link status */
#define ESP_LINK_DOWN           0
#define ESP_LINK_UP             1

#define ESP_MAX_INTERFACE       2

enum context_state {
	ESP_CONTEXT_DISABLED = 0,
	ESP_CONTEXT_RX_READY,
	ESP_CONTEXT_READY
};

/* ESP in sdkconfig has CONFIG_IDF_FIRMWARE_CHIP_ID entry.
 * supported values of CONFIG_IDF_FIRMWARE_CHIP_ID are - */
enum chipset_type_e {
	ESP_FIRMWARE_CHIP_UNRECOGNIZED = 0xff,
	ESP_FIRMWARE_CHIP_ESP32 = 0x0,
	ESP_FIRMWARE_CHIP_ESP32S2 = 0x2,
	ESP_FIRMWARE_CHIP_ESP32C3 = 0x5,
	ESP_FIRMWARE_CHIP_ESP32S3 = 0x9,
	ESP_FIRMWARE_CHIP_ESP32C2 = 0x0C,
	ESP_FIRMWARE_CHIP_ESP32C6 = 0x0D,
	ESP_FIRMWARE_CHIP_ESP32C61 = 0x14,
	ESP_FIRMWARE_CHIP_ESP32C5 = 0x17,
	ESP_FIRMWARE_CHIP_ESP32S31 = 0x20,
};

#define ESP_PAYLOAD_HEADER      8
struct esp_private;
struct esp_adapter;
struct esp_monitor_device;

#define ACQUIRE_LOCK            1
#define LOCK_ALREADY_ACQUIRED   0

#define SKB_DATA_ADDR_ALIGNMENT 4
#define INTERFACE_HEADER_PADDING (SKB_DATA_ADDR_ALIGNMENT*3)

#define MAX_COUNTRY_LEN 3
#define ESP_TX_AGGR_SIZE_MAX       15872U
#define ESP_USB_TX_AGGR_SIZE_MAX   16384U
#define ESP_TX_AGGR_SIZE_ALIGN       512U

enum esp_boot_publication {
	ESP_BOOT_IDLE,
	ESP_BOOT_PREPARE,
	ESP_BOOT_RECONSTRUCT,
	ESP_BOOT_WLAN,
	ESP_BOOT_RADIO,
};

enum adapter_flags_e {
	ESP_CLEANUP_IN_PROGRESS,    /* Driver unloading or ESP reset */
	ESP_CMD_INIT_DONE,          /* Cmd component is initialized with esp_commands_setup() */
	ESP_DRIVER_ACTIVE,          /* Adapter command transport is active */
	ESP_INIT_DONE,              /* Driver init done */
	ESP_OTA_IN_PROGRESS,        /* Firmware OTA in progress */
	ESP_DRIVER_UNLOADING,       /* module exit owns teardown; reject boot/reprobe */
	ESP_ALLOW_DEINIT,           /* admit only the final module-exit deinit cmd */
	ESP_FW_RECOVERY_PENDING,    /* quarantine current incarnation while recovery owns it */
	ESP_FW_RESET_EXPECTED,      /* known or observed firmware reincarnation */
	ESP_TRANSPORT_REMOVING,     /* physical transport removal: reject new work/recovery */
	ESP_SKIP_FW_DEINIT,         /* scoped local-only netdev teardown */
	ESP_FW_RESTART_NEEDED,      /* pending dispatch or reset not yet acknowledged */
	ESP_FW_RECOVERY_EXHAUSTED,  /* terminal: no more automatic reboot after retry cap */
	ESP_DUPLICATE_IDENTITY,     /* losing physical binding must not reset peer */
	ESP_IFACES_REMOVING,        /* WLAN netdev teardown owns priv[]: cfg80211 add/del/change_iface refuse */
};

#define ESP_FW_RECOVERY_QUIET_MS        500
#define ESP_FW_RECOVERY_WATCHDOG_MS     3000
#define ESP_FW_BOOT_ACK_TIMEOUT_MS      9000
#define ESP_FW_BOOT_MAX_ATTEMPTS       3
#define ESP_FW_RECOVERY_BACKOFF_MAX_MS  5000
#define ESP_OTA_RECOVERY_DELAY_MS       2000

enum priv_flags_e {
	ESP_NETWORK_UP,
	ESP_INTERFACE_INITIALIZED,
};

struct esp_cmd_pool;

struct command_node {
	struct list_head list;
	/* Owning pool; pins it (and the adapter) while in_use. */
	struct esp_cmd_pool *pool;
	u32 generation;
	uint8_t cmd_code;
	uint16_t cmd_seq;
	struct sk_buff *cmd_skb;
	struct sk_buff *resp_skb;
	/* True only while list is linked in adapter->cmd_pending_queue. */
	bool in_pending_queue;
	/* True from removal from cmd_free_queue until recycle_cmd_node(). */
	bool in_use;
	bool completed;
	int result;
	unsigned long queued_at;
	unsigned long sent_at;
	u64 cookie;
	u8 *mgmt_frame;
	u32 mgmt_frame_len;
	bool mgmt_dont_wait_for_ack;
};

struct esp_raw_tp_state;
struct esp_rcp_ref;
struct dentry;

/* Startup bytes may not cross firmware-session boundaries. */
struct esp_rcp_boot_state {
	struct sk_buff_head early_q;
	bool pending;
	bool overflow;
};

struct esp_adapter {
	/* Module registry protects membership and the ephemeral Linux ID. */
	struct list_head        registry_node;
	int                     instance_id;
	bool                    registry_attached;
	bool                    binding_active;
	bool                    binding_probe_inflight;
	bool                    management_ready;
	struct esp_reprobe_state *reprobe;
	bool                    sysfs_identity_registered;
	struct device           *sysfs_identity_dev;
	/* Serializes physical-binding lifetime across transport controls and management FDs. */
	struct rw_semaphore      binding_sem;
	struct device           *dev;
	struct wiphy            *wiphy;
	/* BOOT identity from this physical chip, never shared with a peer. */
	spinlock_t              identity_lock;
	u8                      base_mac[MAC_ADDR_LEN];
	u8                      base_mac_count;
	bool                    base_mac_present;
	/* Snapshot of the firmware version for this session. */
	spinlock_t              firmware_version_lock;
	char                    firmware_version[ESP_VERSION_BUFFER_SIZE];

	uint8_t                 if_type;
	/* Per-firmware-session suspend state, not a transport-global flag. */
	bool                    host_sleep;
	struct esp_raw_tp_state *raw_tp_state;
	struct esp_rcp_boot_state rcp_boot;
	struct esp_rcp_ref *rcp_ref;
	u32                     raw_tp_mode;
	u32                     raw_tp_frames;
	/* One-shot OTA request owned by this firmware session. */
	char                    *ota_path;
	atomic_t                state;
	uint32_t                capabilities;
	uint32_t                ext_capabilities;
	/* Wi-Fi TX credits (ESP_EXT_CAP_TX_CREDIT), protected by fc_lock. */
	spinlock_t              fc_lock;
	u8                      fc_window;	/* 0 until firmware reports it */
	u8                      fc_tx_seq;	/* last sequence number sent */
	u8                      fc_fw_seq;	/* last one firmware took */
	u8                      fc_fw_out;	/* frames firmware holds for Wi-Fi TX */
	bool                    fc_blocked;
	u32                     fc_block_count;
	u64                     rcp_session_nonce;
	u8                      radio_service_active;
	u8                      radio_service_desired;
	/* Protected by esp_management_lock. */
	u64                     radio_service_request_generation;
	u64                     radio_service_applied_generation;
	u64                     radio_service_canceled_generation;
	u64                     radio_service_failed_generation;
	int                     radio_service_last_error;
	/* -1 inherits the compatibility module default; otherwise adapter-local. */
	int                     log_level_override;
	u8                      radio_service_flags;

	/* Transport-private context for the active physical binding. */
	void                    *if_context;

	const struct esp_if_ops *if_ops;
	/* ESP_IF_TX_CAP_* of the bound endpoint, written by the backend. */
	u32                     tx_caps;

	/* Private for each interface. Writers hold RTNL (and, from 5.12, the
	 * wiphy lock), or run in card removal with ESP_IFACES_REMOVING set.
	 * They publish with rcu_assign_pointer() and unpublish before freeing
	 * the netdev. Read with one of three accessors, see their comment:
	 * rcu_dereference() under rcu_read_lock(), esp_priv_slot_locked(), or
	 * esp_priv_slot_worker(). */
	struct esp_wifi_device __rcu *priv[ESP_MAX_INTERFACE];
	/* WLAN netdevs present when a firmware restart removed them, so the
	 * restart can recreate the same set. Written and read by the restart
	 * path only (esp_remove_card() and esp_add_card()). */
	struct {
		bool	used;
		u8	if_type;
		char	name[IFNAMSIZ];
	} saved_ifaces[ESP_MAX_INTERFACE];
	struct hci_dev          *hcidev;
	struct esp_monitor_device *monitor;
	bool                    monitor_present;
	bool                    monitor_up;
	uint8_t                 monitor_channel;	/* selected channel, not RX observation */
	uint8_t                 monitor_rx_channel;	/* most recent captured frame */
	char                    monitor_name[IFNAMSIZ];
	u64                     monitor_rx_packets;	/* accepted by network stack */
	u64                     monitor_rx_bytes;
	u64                     monitor_rx_submitted;	/* submitted to netif_rx */
	u64                     monitor_rx_stack_drops;
	u64                     monitor_rx_drops;
	u64                     monitor_rx_malformed;

	struct workqueue_struct *if_rx_workqueue;
	struct work_struct      if_rx_work;

	wait_queue_head_t       wait_for_cmd_resp;
	uint8_t                 cmd_resp;
	uint16_t                cmd_resp_seq;
	uint16_t                next_cmd_seq;

	/* wpa supplicant commands structures */
	struct esp_cmd_pool     *cmd_pool;
	atomic_t                cmd_nodes_in_use;
	/* Binding ownership plus one reference per in-use command node, so a
	 * late command holder never touches freed adapter memory. */
	struct kref             refs;
	struct list_head        cmd_free_queue;
	spinlock_t              cmd_free_queue_lock;
	struct list_head        cmd_pending_queue;
	spinlock_t              cmd_pending_queue_lock;

	struct command_node     *cur_cmd;
	spinlock_t              cmd_lock;

	struct work_struct      mac_filter_work;
	struct work_struct      radio_service_work;

	struct workqueue_struct *cmd_wq;
	struct work_struct      cmd_work;

	struct sk_buff_head     events_skb_q;
	struct workqueue_struct *events_wq;
	struct work_struct      events_work;

	/* Latest regulatory request survives firmware recovery; no borrowed
	 * cfg80211 pointers are retained. This work must drain before wiphy free. */
	spinlock_t              reg_lock;
	struct work_struct      reg_apply_work;
	char                    reg_alpha2[2];
	u32                     reg_policy_generation;
	u32                     reg_applied_generation;
	bool                    reg_policy_valid;
	bool                    reg_replay_required;

	/* In-place reopen after firmware flash/reset while the driver stays bound. */
	struct delayed_work     fw_recovery_work;
	spinlock_t              fw_recovery_lock;
	/* Under fw_recovery_lock: recently admitted firmware incarnations and
	 * queued validated RX candidates. Fresh host bindings start empty. */
	u64                     boot_nonce_history[4];
	u8                      boot_nonce_next;
	u64                     boot_current_nonce;
	bool                    boot_replay_expected;
	u32                     boot_replay_generation;
	u64                     boot_pending_nonce[4];
	u32                     boot_reset_epoch;
	u32                     boot_current_epoch;
	unsigned long           fw_live_recovery_deadline;
	unsigned int            fw_recovery_backoff_ms;
	atomic_t                fw_recovery_gen;
	/* Firmware incarnation for command fencing. Unlike fw_recovery_gen it
	 * does not change on transport-only recovery, which keeps the session. */
	atomic_t                cmd_incarnation;
	u32                     fw_reconstruct_gen;
	u8                      fw_publication; /* enum esp_boot_publication, under recovery lock */
	/* Under fw_recovery_lock: requested reset -> fresh committed boot. */
	unsigned int            fw_boot_reset_attempts;
	unsigned long           fw_boot_deadline;
	/* Monotonic attempt identity, retained across same-slot rebind. */
	u32                     fw_boot_attempt_id;

	unsigned long           state_flags;
	int                     chipset;
	u32                     tx_aggr_size;
};

/* True while nothing can change adapter->priv[] under the caller: RTNL is
 * held, or the wiphy lock is (cfg80211 calls add/del/change_iface with both,
 * and esp_publish_network_ifaces() takes both), or the card is being
 * removed (ESP_IFACES_REMOVING fences the cfg80211 writers off). */
static inline bool esp_priv_slots_stable(struct esp_adapter *adapter)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
	if (adapter->wiphy && lockdep_is_held(&adapter->wiphy->mtx))
		return true;
#endif
	return lockdep_rtnl_is_held() ||
	       test_bit(ESP_IFACES_REMOVING, &adapter->state_flags);
}

/* Readers of one priv[] slot. Pick by the caller's context:
 *  - rcu_dereference() inside rcu_read_lock(): code that may run while an
 *    interface is deleted and cannot sleep (TX wake). The deleter waits with
 *    synchronize_rcu().
 *  - esp_priv_slot_locked(): the caller holds RTNL or the wiphy lock, or is
 *    card removal. Checked by PROVE_RCU through esp_priv_slots_stable().
 *  - esp_priv_slot_worker(): the RX worker, event worker and control
 *    workers. They hold no lock and can sleep, so neither of the above
 *    applies. The deleter unpublishes the slot and then waits for them
 *    (flush_workqueue() for RX, flush_work() for the reg and multicast
 *    workers, cancel on removal). A worker that fetches the pointer before
 *    the unpublish is therefore finished before the netdev is freed. Not
 *    checked by PROVE_RCU, so use it nowhere else. */
#define esp_priv_slot_locked(adapter, i)				\
	rcu_dereference_protected((adapter)->priv[i],			\
				  esp_priv_slots_stable(adapter))
#define esp_priv_slot_worker(adapter, i)				\
	rcu_dereference_raw((adapter)->priv[i])

/* Call with fw_recovery_lock held; a reset callback must not adopt a
 * newer attempt simply because it ran late.
 */
static inline bool esp_reset_attempt_current_locked(const struct esp_adapter *adapter,
						    u32 attempt_id)
{
	return adapter->fw_boot_deadline &&
		adapter->fw_boot_attempt_id == attempt_id &&
		test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
		test_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags) &&
		!test_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
		!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags);
}

/* Only the command-reconstruction phase admits bootstrap commands. */
static inline bool esp_boot_reconstructing(const struct esp_adapter *adapter)
{
	return READ_ONCE(adapter->fw_publication) == ESP_BOOT_RECONSTRUCT;
}

/* Reconstruction and transport-only RX have separate admission rules. */
static inline bool esp_data_session_ready(const struct esp_adapter *adapter)
{
	return adapter &&
		test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		atomic_read(&adapter->state) >= ESP_CONTEXT_READY &&
		!esp_boot_reconstructing(adapter) &&
		!test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
		!test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
		!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags);
}

/* Recheck under the backend queue/state lock before publishing a packet. */
static inline bool esp_tx_session_allowed(const struct esp_adapter *adapter)
{
	bool deinit = test_bit(ESP_ALLOW_DEINIT, &adapter->state_flags);
	bool reconstructing = esp_boot_reconstructing(adapter);

	if (test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) ||
	    (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) && !deinit))
		return false;
	if (deinit || reconstructing)
		return true;
	return atomic_read(&adapter->state) >= ESP_CONTEXT_READY &&
		!test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) &&
		!test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
}

struct esp_device {
	struct device           *dev;
	struct wiphy            *wiphy;
	struct esp_adapter      *adapter;
	/* cfg80211 mutates channel state: never share these with another wiphy. */
	struct ieee80211_supported_band band_2ghz;
	struct ieee80211_supported_band band_5ghz;
	struct ieee80211_channel *channels_2ghz;
	struct ieee80211_channel *channels_5ghz;
	struct ieee80211_rate *rates;
};

struct esp_monitor_device {
	struct wireless_dev     wdev;
	struct net_device       *ndev;
	struct esp_adapter      *adapter;
};

/* CSA events are delivered from a wiphy_work, which runs with the wiphy lock
 * held. Below 6.7 the cfg80211 notifiers also need wdev->mtx, so the older
 * kernels keep a delayed work that trylocks both. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 7, 0)
#define ESP_CSA_WIPHY_WORK
#endif

struct esp_wifi_device {
	struct wireless_dev     wdev;
	struct net_device       *ndev;
	struct esp_device       *esp_dev;
	struct esp_adapter      *adapter;

	struct net_device_stats stats;
	/* Data RX GRO; set up only for ESP_IF_F_RX_GRO backends. */
	struct gro_cells        gro;
	uint8_t                 mac_address[MAC_ADDR_LEN];
	uint8_t                 if_type;
	uint8_t                 if_num;

	uint32_t                ssid_len;
	uint8_t                 ssid[32];

	/* This is needed to notify scan completion*/
	struct cfg80211_scan_request *request;
	struct cfg80211_bss     *bss;
	spinlock_t              bss_lock;
	uint8_t                 *assoc_req_ie;
	size_t                  assoc_req_ie_len;

	uint8_t                 scan_in_progress;
	uint8_t                 waiting_for_scan_done;

	uint8_t                 link_state;

	volatile uint8_t        stop_data;
	volatile uint8_t        port_open;

	char                    country_code[MAX_COUNTRY_LEN];

	wait_queue_head_t       wait_for_scan_completion;
	unsigned long           priv_flags;
	struct notifier_block   nb;
	uint8_t                 tx_pwr_type;
	uint8_t                 tx_pwr;
	int8_t                  rssi;
	bool                    local_disconnect_req;
	bool                    assoc_cmd_pending;
	u8                      assoc_bssid[MAC_ADDR_LEN];
	u16                     assoc_cmd_seq;
	bool                    assoc_control_port;
	u8                      auth_bssid[MAC_ADDR_LEN];
	u16                     auth_cmd_seq;
	u8                      disconnect_bssid[MAC_ADDR_LEN];
	u16                     disconnect_cmd_seq;
	u16                     conn_generation;
	u64                     mgmt_tx_cookie;
	u64                     mgmt_tx_id;
	u64                     pending_mgmt_id;
	u64                     pending_mgmt_cookie;
	bool                    pending_mgmt_active;
	unsigned long           pending_mgmt_sent_at;

	/* cfg80211 MLME ops hold the wdev lock (wdev->mtx, or the wiphy
	 * mutex from 6.12) across wait_and_decode_cmd_resp(). Stage
	 * AUTH/ASSOC/DISCONNECT events until that wait returns, then
	 * notify under the same lock. Late events run on mlme_work. */
	struct work_struct      mlme_work;
	struct delayed_work     mlme_timeout_work;
	struct delayed_work     scan_timeout_work;
	struct sk_buff_head     staged_auth_q;
	struct sk_buff          *staged_assoc_skb;
	struct sk_buff          *staged_disconnect_skb;
	u16                     staged_assoc_seq;
	u8                      *ap_ie_buf[5];
	u16                     ap_ie_len[5];
	bool                    mlme_wdev_held;
	bool                    auth_cmd_pending;
	bool                    disconnect_cmd_pending;
	bool                    assoc_awaiting_mlme;
	bool                    auth_awaiting_mlme;
	bool                    disconnect_awaiting_mlme;
	bool                    assoc_mlme_notified;
	/* cfg80211 holds priv->bss for an accepted .assoc until the response
	 * is reported; set while that hold is outstanding. */
	bool			assoc_bss_held;
	u8                      channel;
	u8                      fw_home_channel;	/* last CMD_GET_HOME_CHANNEL reply */
#ifdef ESP_CSA_WIPHY_WORK
	struct wiphy_work       csa_work;
#else
	struct delayed_work     csa_work;
#endif
	struct cfg80211_chan_def csa_chandef;
	/* Firmware CSA events in arrival order, delivered by csa_work.
	 * Protected by bss_lock. */
	struct list_head        csa_events;
	unsigned int            csa_events_len;
	/* "started" was announced to cfg80211 and no completion has arrived. */
	bool                    csa_started_notified;
};

/* More queued CSA events than this means the worker is not running. */
#define ESP_CSA_EVENTS_MAX	16

/* One CSA event from the firmware, queued for csa_work. */
struct esp_csa_event {
	struct list_head        list;
	u8                      state;	/* ESP_CSA_EVENT_* */
	u8                      count;
	/* STARTED: the target. COMPLETE: where the AP is now.
	 * CANCELLED: where the AP stayed. */
	struct cfg80211_chan_def chandef;
};

/* A kernel without CONFIG_GRO_CELLS does not have these functions. */
static inline int esp_rx_gro_init(struct esp_wifi_device *priv, struct net_device *ndev)
{
#if IS_ENABLED(CONFIG_GRO_CELLS)
	return gro_cells_init(&priv->gro, ndev);
#else
	return -EOPNOTSUPP;
#endif
}

static inline void esp_rx_gro_destroy(struct esp_wifi_device *priv)
{
#if IS_ENABLED(CONFIG_GRO_CELLS)
	gro_cells_destroy(&priv->gro);
#endif
}

static inline void esp_rx_gro_receive(struct esp_wifi_device *priv, struct sk_buff *skb)
{
#if IS_ENABLED(CONFIG_GRO_CELLS)
	gro_cells_receive(&priv->gro, skb);
#else
	dev_kfree_skb_any(skb);
#endif
}

struct esp_skb_cb {
	struct esp_wifi_device      *priv;
	u32                         cmd_generation;
	u32                         boot_reset_epoch;
};

#ifdef ESP_CSA_WIPHY_WORK
void esp_csa_work_handler(struct wiphy *wiphy, struct wiphy_work *work);
#else
void esp_csa_work_handler(struct work_struct *work);
#endif
#endif
