// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#ifndef _esp_kernel_port__h_
#define _esp_kernel_port__h_

#include "esp.h"
#include <net/cfg80211.h>
#include <linux/version.h>
#include <linux/fs.h>
#include <linux/timer.h>
#include <linux/mutex.h>
#include <linux/idr.h>
#include <linux/debugfs.h>

/*
 * adapter.h is shared with ESP firmware, so on-wire fields use portable
 * uint16_t/uint32_t/uint64_t types rather than Linux __le16/__le32/__le64.
 * Perform endian conversion at the Linux boundary with explicit type
 * annotations to avoid mixing host and wire byte order.
 */
static inline u16 esp_wire_cpu_to_le16(u16 value)
{
	return (__force u16)cpu_to_le16(value);
}

static inline u16 esp_wire_le16_to_cpu(u16 value)
{
	return le16_to_cpu((__force __le16)value);
}

static inline u32 esp_wire_cpu_to_le32(u32 value)
{
	return (__force u32)cpu_to_le32(value);
}

static inline u32 esp_wire_le32_to_cpu(u32 value)
{
	return le32_to_cpu((__force __le32)value);
}

static inline u64 esp_wire_cpu_to_le64(u64 value)
{
	return (__force u64)cpu_to_le64(value);
}

static inline u64 esp_wire_le64_to_cpu(u64 value)
{
	return le64_to_cpu((__force __le64)value);
}

#if (LINUX_VERSION_CODE < KERNEL_VERSION(3, 13, 0))
    #define ESP_BT_SEND_FRAME_PROTOTYPE() \
	int esp_bt_send_frame(struct sk_buff *skb)
#else
    #define ESP_BT_SEND_FRAME_PROTOTYPE() \
	int esp_bt_send_frame(struct hci_dev *hdev, struct sk_buff *skb)
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 14, 0)
static inline void ether_addr_copy(u8 *dst, const u8 *src)
{
	u16 *a = (u16 *)dst;
	const u16 *b = (const u16 *)src;

	a[0] = b[0];
	a[1] = b[1];
	a[2] = b[2];
}
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 17, 0)
  #define ALLOC_NETDEV(size, name, type, setup) \
    alloc_netdev(size, name, setup)
#else
  #define ALLOC_NETDEV(size, name, type, setup) \
    alloc_netdev(size, name, type, setup)
#endif


#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 18, 0)
  #define CFG80211_INFORM_BSS(wiphy, chan, type, bssid, tsf, \
	  cap, beacon_interval, ie, ielen, sig, gfp) \
  cfg80211_inform_bss(wiphy, chan, bssid, tsf, \
	  cap, beacon_interval, ie, ielen, sig, gfp)
#else
  #define CFG80211_INFORM_BSS(wiphy, chan, type, bssid, tsf, \
	  cap, beacon_interval, ie, ielen, signal, gfp) \
  cfg80211_inform_bss(wiphy, chan, type, bssid, tsf, \
	  cap, beacon_interval, ie, ielen, signal, gfp)
#endif


#if LINUX_VERSION_CODE < KERNEL_VERSION(3, 18, 0)
enum ieee80211_bss_type {
	IEEE80211_BSS_TYPE_ESS,
	IEEE80211_BSS_TYPE_PBSS,
	IEEE80211_BSS_TYPE_IBSS,
	IEEE80211_BSS_TYPE_MBSS,
	IEEE80211_BSS_TYPE_ANY
};

enum ieee80211_privacy {
	IEEE80211_PRIVACY_ON,
	IEEE80211_PRIVACY_OFF,
	IEEE80211_PRIVACY_ANY
};
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 2, 0)
  #define CFG80211_DISCONNECTED(dev, reason, ie, ie_len, locally_generated, gfp) \
    cfg80211_disconnected(dev, reason, ie, ie_len, gfp)

#else
  #define CFG80211_DISCONNECTED(dev, reason, ie, ie_len, locally_generated, gfp) \
      cfg80211_disconnected(dev, reason, ie, ie_len, locally_generated, gfp)
#endif

#if (LINUX_VERSION_CODE < KERNEL_VERSION(4, 5, 0))
    #if (LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 34))
        #define hci_skb_pkt_type(skb) bt_cb((skb))->pkt_type
    #else
	#error "ESP-Hosted solution doesn't supported below kernel version < 2.6.34"
    #endif
#endif

#if (LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0))
    #if (LINUX_VERSION_CODE >= KERNEL_VERSION(2, 6, 34))
        #define HCI_PRIMARY HCI_BREDR
    #else
	#error "ESP-Hosted solution doesn't supported below kernel version < 2.6.34"
    #endif
#endif


static inline void esp_complete_scan_req(struct cfg80211_scan_request *req,
					 bool abort)
{
#if (LINUX_VERSION_CODE < KERNEL_VERSION(4, 8, 0))
	cfg80211_scan_done(req, abort);
#else
	struct cfg80211_scan_info info = {
		.aborted = abort,
	};

	cfg80211_scan_done(req, &info);
#endif
}

static inline struct cfg80211_scan_request *
esp_mark_scan_done(struct esp_wifi_device *priv, bool abort)
{
	struct cfg80211_scan_request *req;

	if (!priv)
		return NULL;

	/* Drop a watchdog armed for this scan, including one left pending
	 * after an earlier completion. Safe from the timeout handler itself. */
	cancel_delayed_work(&priv->scan_timeout_work);
	req = xchg(&priv->request, NULL);
	priv->scan_in_progress = false;
	if (req)
		esp_complete_scan_req(req, abort);
	return req;
}

/* Finish the scan on @priv only if cfg80211 filed it under @wdev. */
static inline void esp_mark_scan_done_for_wdev(struct esp_wifi_device *priv,
					       struct wireless_dev *wdev,
					       bool abort)
{
	struct cfg80211_scan_request *req;

	if (!priv || !wdev)
		return;

	req = READ_ONCE(priv->request);
	if (!req || req->wdev != wdev)
		return;
	/* Lose the race against the scan-done event, never complete twice. */
	if (cmpxchg(&priv->request, req, NULL) != req)
		return;

	cancel_delayed_work(&priv->scan_timeout_work);
	priv->scan_in_progress = false;
	esp_complete_scan_req(req, abort);
}

#define ESP_MARK_SCAN_DONE(PrIv, abort) esp_mark_scan_done(PrIv, abort)

/* Abort a scan that is still pending, otherwise just disarm its timeout. */
static inline void esp_scan_abort_or_disarm(struct esp_wifi_device *priv)
{
	if (priv->scan_in_progress || priv->request)
		ESP_MARK_SCAN_DONE(priv, true);
	else
		cancel_delayed_work(&priv->scan_timeout_work);
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 13, 0)
static inline void *skb_put_data(struct sk_buff *skb, const void *data,
				 unsigned int len)
{
	void *tmp = skb_put(skb, len);

	memcpy(tmp, data, len);

	return tmp;
}

static inline void *skb_put_zero(struct sk_buff *skb,
				 unsigned int len)
{
	void *tmp = skb_put(skb, len);

	memset(tmp, 0, len);

	return tmp;
}
#endif

/* kernel_read() argument order changed in 4.14: offset moved last and became in/out. */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
static inline ssize_t esp_kernel_read(struct file *file, void *buf,
				      size_t count, loff_t *pos)
{
	ssize_t nread;

	nread = kernel_read(file, *pos, buf, count);
	if (nread > 0)
		*pos += nread;
	return nread;
}
#else
static inline ssize_t esp_kernel_read(struct file *file, void *buf,
				      size_t count, loff_t *pos)
{
	ssize_t nread = kernel_read(file, buf, count, pos);

	return nread;
}
#endif

/* Linux 4.19 replaced the legacy ida_simple_* API with ida_alloc()/ida_free(). */
static inline int esp_ida_alloc(struct ida *ida, gfp_t gfp)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 19, 0)
	return ida_alloc(ida, gfp);
#else
	return ida_simple_get(ida, 0, 0, gfp);
#endif
}

static inline void esp_ida_free(struct ida *ida, unsigned int id)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 19, 0)
	ida_free(ida, id);
#else
	ida_simple_remove(ida, id);
#endif
}

/*
 * timer_setup() replaced setup_timer() in 4.15. Some 4.9/4.14 LTS kernels
 * backported it with from_timer(); 6.16+ dropped from_timer and made
 * timer_setup() a macro. Only provide a shim when none of that exists.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 15, 0) && \
	!defined(from_timer) && !defined(timer_setup)
#define from_timer(var, callback_timer, timer_fieldname) \
	container_of(callback_timer, typeof(*var), timer_fieldname)

static inline void timer_setup(struct timer_list *timer,
			       void (*callback)(struct timer_list *),
			       unsigned int flags)
{
	setup_timer(timer, (void (*)(unsigned long))callback,
		    (unsigned long)timer);
	(void)flags;
}
#endif

/* cfg80211 renamed sae_data to auth_data in 4.10. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 10, 0)
#define ESP_CFG80211_AUTH_DATA(req)		((req)->auth_data)
#define ESP_CFG80211_AUTH_DATA_LEN(req)		((req)->auth_data_len)
#else
#define ESP_CFG80211_AUTH_DATA(req)		((req)->sae_data)
#define ESP_CFG80211_AUTH_DATA_LEN(req)		((req)->sae_data_len)
#endif

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 17, 0))
#define do_exit(code)	kthread_complete_and_exit(NULL, code)
#endif

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0))
#define NETIF_RX_NI(skb)	netif_rx(skb)
#else
#define NETIF_RX_NI(skb)	netif_rx_ni(skb)
#endif

/* wireless_dev.mtx was removed in Linux 6.7. Use the wiphy mutex
 * for cfg80211 MLME notifications from 6.7 onward. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 7, 0)
static inline void esp_wdev_lock(struct wireless_dev *wdev)
{
	wiphy_lock(wdev->wiphy);
}

static inline void esp_wdev_unlock(struct wireless_dev *wdev)
{
	wiphy_unlock(wdev->wiphy);
}

/* A macro so that sparse sees the lock taken when the trylock succeeds
 * (a function would leave the later unlock looking unbalanced). */
#ifdef __cond_lock
#define esp_wdev_trylock(wdev) \
	__cond_lock(&(wdev)->wiphy->mtx, mutex_trylock(&(wdev)->wiphy->mtx))
#else	/* newer kernels dropped the sparse helper */
#define esp_wdev_trylock(wdev)	mutex_trylock(&(wdev)->wiphy->mtx)
#endif
#else
static inline void esp_wdev_lock(struct wireless_dev *wdev)
{
	mutex_lock(&wdev->mtx);
}

static inline void esp_wdev_unlock(struct wireless_dev *wdev)
{
	mutex_unlock(&wdev->mtx);
}

#ifdef __cond_lock
#define esp_wdev_trylock(wdev) \
	__cond_lock(&(wdev)->mtx, mutex_trylock(&(wdev)->mtx))
#else
#define esp_wdev_trylock(wdev)	mutex_trylock(&(wdev)->mtx)
#endif
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
static inline bool esp_wiphy_trylock(struct wiphy *wiphy)
{
	return mutex_trylock(&wiphy->mtx);
}

/* For sparse, after a successful trylock: wiphy_unlock() is annotated as a
 * release, mutex_trylock() is not annotated. */
#define esp_wiphy_trylock_acquired(wiphy)	__acquire(&(wiphy)->mtx)

static inline void esp_wiphy_lock(struct wiphy *wiphy)
{
	wiphy_lock(wiphy);
}

static inline void esp_wiphy_unlock(struct wiphy *wiphy)
{
	wiphy_unlock(wiphy);
}
#else
#define esp_wiphy_trylock_acquired(wiphy)	do { } while (0)

static inline bool esp_wiphy_trylock(struct wiphy *wiphy)
{
	return rtnl_trylock();
}

static inline void esp_wiphy_lock(struct wiphy *wiphy)
{
	rtnl_lock();
}

static inline void esp_wiphy_unlock(struct wiphy *wiphy)
{
	rtnl_unlock();
}
#endif

#ifdef ESP_CSA_WIPHY_WORK
/* The CSA work runs under the wiphy lock, so nothing here can race it. */
static inline void esp_csa_work_init(struct esp_wifi_device *priv)
{
	wiphy_work_init(&priv->csa_work, esp_csa_work_handler);
}

/* Any context. */
static inline void esp_csa_work_queue(struct esp_wifi_device *priv)
{
	wiphy_work_queue(priv->wdev.wiphy, &priv->csa_work);
}

/* Anywhere: a stray run finds an empty event queue. */
static inline void esp_csa_work_stop(struct esp_wifi_device *priv)
{
}

/* Before the netdev is freed. Caller holds the wiphy lock. */
static inline void esp_csa_work_cancel_locked(struct esp_wifi_device *priv)
{
	wiphy_work_cancel(priv->wdev.wiphy, &priv->csa_work);
}

/* Before the netdev is freed, wiphy lock not held. */
static inline void esp_csa_work_cancel_unlocked(struct esp_wifi_device *priv,
						struct wiphy *wiphy)
{
	wiphy_lock(wiphy);
	wiphy_work_cancel(wiphy, &priv->csa_work);
	wiphy_unlock(wiphy);
}
#else
/*
 * Below 6.7 the cfg80211_ch_switch_*notify() calls assert wdev->mtx as well.
 * Lock order as in cfg80211 (wiphy, then wdev), trylock only: stop_ap and
 * del_iface hold the wiphy lock across cancel_delayed_work_sync().
 */
static inline bool esp_wiphy_wdev_trylock(struct wireless_dev *wdev)
{
	if (!esp_wiphy_trylock(wdev->wiphy))
		return false;
	if (!mutex_trylock(&wdev->mtx)) {
		esp_wiphy_unlock(wdev->wiphy);
		return false;
	}
	return true;
}

static inline void esp_wiphy_wdev_unlock(struct wireless_dev *wdev)
{
	mutex_unlock(&wdev->mtx);
	esp_wiphy_unlock(wdev->wiphy);
}

static inline void esp_csa_work_init(struct esp_wifi_device *priv)
{
	INIT_DELAYED_WORK(&priv->csa_work, esp_csa_work_handler);
}

static inline void esp_csa_work_queue(struct esp_wifi_device *priv)
{
	mod_delayed_work(system_wq, &priv->csa_work, 0);
}

/* The worker only trylocks, so this sync cancel cannot deadlock with a
 * caller that holds the wiphy lock. */
static inline void esp_csa_work_stop(struct esp_wifi_device *priv)
{
	cancel_delayed_work_sync(&priv->csa_work);
}

static inline void esp_csa_work_cancel_locked(struct esp_wifi_device *priv)
{
	cancel_delayed_work_sync(&priv->csa_work);
}

static inline void esp_csa_work_cancel_unlocked(struct esp_wifi_device *priv,
						struct wiphy *wiphy)
{
	cancel_delayed_work_sync(&priv->csa_work);
}
#endif

/* Give cfg80211 back the BSS it held for an association request that will get
 * no response (consumes the caller's reference). Without this the hold stays
 * and the BSS warns when the wiphy is freed. */
static inline
void CFG80211_ASSOC_ABANDON(struct net_device *dev, struct cfg80211_bss *bss)
{
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 0, 0))
	struct cfg80211_assoc_failure data = {0};

	data.bss[0] = bss;
	data.timeout = false;
	cfg80211_assoc_failure(dev, &data);
#else
	cfg80211_assoc_timeout(dev, bss);
#endif
}

static inline
void CFG80211_RX_ASSOC_RESP(struct net_device *dev,
			    struct cfg80211_bss *bss,
			    const u8 *buf, size_t len,
			    int uapsd_queues,
			    const u8 *req_ies, size_t req_ies_len)
{
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 0, 0))

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 7, 0))
	struct cfg80211_rx_assoc_resp_data resp = {0};
#else
	struct cfg80211_rx_assoc_resp resp = {0};
#endif

	resp.links[0].bss = bss;
	resp.buf = (u8 *)buf;
	resp.len =  len;
	resp.req_ies = req_ies;
	resp.uapsd_queues = uapsd_queues;
	resp.req_ies_len = req_ies_len;

	cfg80211_rx_assoc_resp(dev, &resp);
#else
	#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 0, 21))
	cfg80211_rx_assoc_resp(dev, bss, buf, len, uapsd_queues, req_ies, req_ies_len);
	#else
	cfg80211_rx_assoc_resp(dev, bss, buf, len, uapsd_queues);
	#endif
#endif
}


/* The CSA notify calls changed with MLO (link_id; the completion in stable
 * 5.19.2, the start in 6.1). punct_bitmap existed from 6.3 to 6.8. */
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(3, 16, 0))
static inline void esp_ch_switch_notify(struct net_device *dev,
					const struct cfg80211_chan_def *chandef_in)
{
	/* cfg80211 takes a non-const chandef although it only reads it. */
	struct cfg80211_chan_def *chandef = (struct cfg80211_chan_def *)chandef_in;

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0))
	cfg80211_ch_switch_notify(dev, chandef, 0);
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0))
	cfg80211_ch_switch_notify(dev, chandef, 0, 0);
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 19, 2))
	cfg80211_ch_switch_notify(dev, chandef, 0);
#else
	cfg80211_ch_switch_notify(dev, chandef);
#endif
}

static inline void esp_ch_switch_started_notify(struct net_device *dev,
						const struct cfg80211_chan_def *chandef,
						u8 count, bool quiet)
{
	/* Older cfg80211 takes a non-const chandef but does not modify it. */
	struct cfg80211_chan_def *cd = (struct cfg80211_chan_def *)chandef;

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0))
	cfg80211_ch_switch_started_notify(dev, cd, 0, count, quiet);
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0))
	cfg80211_ch_switch_started_notify(dev, cd, 0, count, quiet, 0);
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0))
	cfg80211_ch_switch_started_notify(dev, cd, 0, count, quiet);
#elif (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0))
	cfg80211_ch_switch_started_notify(dev, cd, count, quiet);
#else
	(void)quiet;
	cfg80211_ch_switch_started_notify(dev, cd, count);
#endif
}
#endif

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0))
static inline bool wireless_dev_current_bss_exists(struct wireless_dev *wdev)
{
	if (wdev->links[0].client.current_bss)
		return true;
	return false;
}
#define INT_LINK_ID int link_id,
#define ZERO_LINK_ID 0,
#else
static inline bool wireless_dev_current_bss_exists(struct wireless_dev *wdev)
{
	if (wdev->current_bss)
		return true;
	return false;
}
#define INT_LINK_ID
#define ZERO_LINK_ID
#endif

/* Interfaces are looked up by role, not by slot: after a legacy
 * `iw dev wlan0 set type __ap` the first netdev carries the AP role.
 * The plain versions are for callers holding RTNL or the wiphy lock (or
 * card removal); the _worker versions are for the RX, event and control
 * workers. See esp_priv_slot_locked() and esp_priv_slot_worker(). */
#define ESP_DEFINE_PRIV_LOOKUPS(sfx, SLOT)				\
static inline struct esp_wifi_device *					\
esp_get_priv_by_type##sfx(struct esp_adapter *adapter, u8 if_type)	\
{									\
	int i;								\
									\
	if (!adapter)							\
		return NULL;						\
	for (i = 0; i < ESP_MAX_INTERFACE; i++) {			\
		struct esp_wifi_device *p = SLOT(adapter, i);		\
									\
		if (p && p->if_type == if_type)				\
			return p;					\
	}								\
	return NULL;							\
}									\
/* Context used for adapter-wide commands (OTA, regulatory, monitor	\
 * radio lifetime ...). Roles are not tied to slots, so use any live	\
 * netdev. */								\
static inline struct esp_wifi_device *					\
esp_get_control_priv##sfx(struct esp_adapter *adapter)			\
{									\
	int i;								\
									\
	if (!adapter)							\
		return NULL;						\
	for (i = 0; i < ESP_MAX_INTERFACE; i++) {			\
		struct esp_wifi_device *p = SLOT(adapter, i);		\
									\
		if (p)							\
			return p;					\
	}								\
	return NULL;							\
}

ESP_DEFINE_PRIV_LOOKUPS(, esp_priv_slot_locked)
ESP_DEFINE_PRIV_LOOKUPS(_worker, esp_priv_slot_worker)

/* In kernel version 5.15 and later, eth_hw_addr_set() is provided by the kernel.
 * However, in LTS kernels, this function has been backported in later releases.
 * To maintain compatibility with older kernels (pre-5.15), we define a macro
 * ETH_HW_ADDR_SET that either uses ether_addr_copy function equivalent (ether_addr_copy)
 * for kernels < 5.15 or the kernel-provided eth_hw_addr_set() for 5.15 and above.
 */
#if (LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0))
/* For kernel versions < 5.15, use ether_addr_copy() to set the hardware address. */
#define ETH_HW_ADDR_SET(dev, addr) ether_addr_copy((dev)->dev_addr, (addr))
#else
/* For kernel versions >= 5.15, use the kernel-provided eth_hw_addr_set(). */
#define ETH_HW_ADDR_SET(dev, addr) eth_hw_addr_set(dev, addr)
#endif

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0))
#define spi_master			spi_controller
#define spi_master_put(_ctlr)		spi_controller_put(_ctlr)
#endif


#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
  #define del_timer timer_delete
#endif

#endif
