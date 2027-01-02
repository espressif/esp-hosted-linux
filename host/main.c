// SPDX-License-Identifier: GPL-2.0-only
/*
 * Espressif Systems Wireless LAN device driver
 *
 * SPDX-FileCopyrightText: 2015-2023 Espressif Systems (Shanghai) CO LTD
 *
 */
#include "utils.h"
#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/stddef.h>
#include <linux/igmp.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/idr.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/limits.h>
#include <linux/device.h>
#include <linux/if_ether.h>
#include <linux/capability.h>
#include <linux/wait.h>

#include "esp.h"
#include "esp_if.h"
#include "esp_bt_api.h"
#include "esp_rcp_api.h"
#include "esp_api.h"
#include "esp_cmd.h"
#include "esp_kernel_port.h"
#include "esp_fw_version.h"
#include "esp_boot.h"

#include "esp_cfg80211.h"
#include "esp_stats.h"
#include "esp_frame_csum.h"

#define CONFIG_ALLOW_MULTICAST_WAKEUP 1
/* Per physical adapter: internal BOOT/control work must not grow without bound. */
#define ESP_INTERNAL_EVENT_QUEUE_MAX 128U

#define STRINGIFY_HELPER(x) #x
#define STRINGIFY(x) STRINGIFY_HELPER(x)

#define RELEASE_VERSION PROJECT_NAME "-" STRINGIFY(PROJECT_VERSION_MAJOR_1) "." STRINGIFY(PROJECT_VERSION_MAJOR_2) "." STRINGIFY(PROJECT_VERSION_MINOR) "." STRINGIFY(PROJECT_REVISION_PATCH_1) "." STRINGIFY(PROJECT_REVISION_PATCH_2)

static u32 clockspeed = 0;
static u32 raw_tp_mode = 0;
static unsigned int raw_tp_frames;
module_param(raw_tp_frames, uint, 0444);
MODULE_PARM_DESC(raw_tp_frames, "Finite raw frame count per direction, 0 continuous");
int log_level = ESP_INFO;

static struct esp_adapter *esp_alloc_adapter(void);
static void esp_free_adapter(struct esp_adapter *adapter);
static int esp_add_card(struct esp_adapter *adapter);
static int esp_radio_service_set_adapter(struct esp_adapter *adapter, const char *value);
static int esp_raw_tp_mode_set_adapter(struct esp_adapter *adapter, unsigned int mode);
static int esp_queue_adapter_ota(struct esp_adapter *adapter, const char *path);
static void esp_request_firmware_restart_pinned(struct esp_adapter *adapter, u32 generation);
static int esp_admit_manual_reset(struct esp_adapter *adapter, u32 *generation);
/* Only probe admission and short-lived re-enumeration records are global. */
static DEFINE_MUTEX(esp_binding_lock);
static bool esp_module_started;

#define ESP_REPROBE_GRACE_MS 60000U

/* No adapter, endpoint or transport pointer survives physical removal.
 * Only an outstanding counted reset can transfer to the same bus slot.
 * A matching device identity also permits replay of the requested radio policy
 * and of an OTA image path queued for that reset (USB re-enumerates on reset).
 */
struct esp_reprobe_state {
	struct list_head node;
	unsigned long deadline;
	unsigned long expires;
	unsigned long flags;
	unsigned int attempts;
	unsigned int backoff_ms;
	u32 attempt_id;
	u8 transport_type;
	bool identity_known;
	u8 radio_service_desired;
	u64 radio_service_request_generation;
	u64 boot_nonce_history[4];
	u8 boot_nonce_next;
	char *ota_path;
	char key[];
};
static LIST_HEAD(esp_reprobe_states);
#define ESP_REPROBE_FLAGS (BIT(ESP_FW_RECOVERY_PENDING) | \
			   BIT(ESP_FW_RESET_EXPECTED) | BIT(ESP_FW_RESTART_NEEDED))

/* Reject probe admission once module teardown starts, across all buses. */
static bool esp_binding_shutdown;
static atomic_t esp_binding_probe_inflight = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(esp_binding_probe_waitq);
/* This lock serializes all 0/1/N device policy decisions. Registry lookup
 * is management-only; TX and RX never touch these data structures. */
static DEFINE_MUTEX(esp_management_lock);
static LIST_HEAD(esp_adapter_registry);
static DEFINE_IDA(esp_adapter_ids);
/* Count live bindings under esp_management_lock, not allocations in progress. */
static unsigned int esp_bound_count;

/* The registry mutex pins membership; targeted controls additionally
 * require the physical probe to have completed.
 */
static bool esp_management_bound_locked(const struct esp_adapter *adapter)
{
	return adapter && adapter->registry_attached && adapter->binding_active &&
		!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);
}

static bool esp_management_ready_locked(const struct esp_adapter *adapter)
{
	return esp_management_bound_locked(adapter) &&
		READ_ONCE(adapter->management_ready);
}

static bool esp_base_mac_ranges_overlap(const u8 a[MAC_ADDR_LEN], u8 a_count,
					const u8 b[MAC_ADDR_LEN], u8 b_count)
{
	u8 a_first, b_first;

	if (!a_count || !b_count || memcmp(a, b, MAC_ADDR_LEN - 1))
		return false;
	/* Ranges are derived by 8-bit addition and may wrap past 0xff.
	 * Two ranges overlap when either start lies inside the other range,
	 * measured modulo 256. */
	a_first = a[MAC_ADDR_LEN - 1];
	b_first = b[MAC_ADDR_LEN - 1];
	return (u8)(b_first - a_first) < a_count ||
	       (u8)(a_first - b_first) < b_count;
}

static struct esp_adapter *esp_sole_bound_adapter_locked(void)
{
	struct esp_adapter *entry;

	if (esp_bound_count != 1)
		return NULL;
	list_for_each_entry(entry, &esp_adapter_registry, registry_node) {
		if (entry->binding_active)
			return entry;
	}
	return NULL;
}

static u8 radio_service_desired = ESP_RADIO_SERVICE_NONE;
/* Adapter registry, binding policy and compatibility controls serialize here. */
static u64 radio_service_policy_generation = 1;

bool esp_snapshot_base_mac(struct esp_adapter *adapter, u8 mac[MAC_ADDR_LEN],
			   u8 *count)
{
	unsigned long flags;
	bool present;

	if (!adapter || !mac)
		return false;
	spin_lock_irqsave(&adapter->identity_lock, flags);
	present = adapter->base_mac_present;
	if (present) {
		ether_addr_copy(mac, adapter->base_mac);
		if (count)
			*count = adapter->base_mac_count;
	}
	spin_unlock_irqrestore(&adapter->identity_lock, flags);
	return present;
}

static int esp_publish_base_mac_identity(struct esp_adapter *adapter,
					 const u8 base_mac[MAC_ADDR_LEN],
					 u8 base_mac_count, bool present)
{
	struct esp_adapter *entry;
	unsigned long identity_flags;
	u8 peer[MAC_ADDR_LEN];
	u8 peer_count;
	int ret = 0;

	/*
	 * Check and publish under one registry critical section. Otherwise two
	 * simultaneous BOOT handlers could both observe "no conflict" before
	 * either made its identity visible. The previous accepted identity stays
	 * reserved until this replacement BOOT has passed every metadata and
	 * transport-reinitialization check.
	 */
	mutex_lock(&esp_management_lock);
	if (present) {
		list_for_each_entry(entry, &esp_adapter_registry, registry_node) {
			if (entry == adapter || !entry->registry_attached ||
			    !entry->binding_active)
				continue;
			if (!esp_snapshot_base_mac(entry, peer, &peer_count) ||
			    !esp_base_mac_ranges_overlap(base_mac, base_mac_count,
						 peer, peer_count))
				continue;
			esp_adapter_err(adapter,
				"Base MAC range %pM+%u conflicts with esp%d transport=%u range %pM+%u; refusing overlapping physical identity\n",
				base_mac, base_mac_count, entry->instance_id,
				READ_ONCE(entry->if_type), peer, peer_count);
			ret = -EEXIST;
			goto out;
		}
	}

	spin_lock_irqsave(&adapter->identity_lock, identity_flags);
	if (present) {
		ether_addr_copy(adapter->base_mac, base_mac);
		adapter->base_mac_count = base_mac_count;
		adapter->base_mac_present = true;
	} else {
		eth_zero_addr(adapter->base_mac);
		adapter->base_mac_count = 0;
		adapter->base_mac_present = false;
	}
	spin_unlock_irqrestore(&adapter->identity_lock, identity_flags);
out:
	mutex_unlock(&esp_management_lock);
	return ret;
}

static int esp_registry_add(struct esp_adapter *adapter)
{
	int id;

	if (!adapter)
		return -EINVAL;
	id = esp_ida_alloc(&esp_adapter_ids, GFP_KERNEL);
	if (id < 0)
		return id;

	mutex_lock(&esp_management_lock);
	INIT_LIST_HEAD(&adapter->registry_node);
	adapter->instance_id = id;
	adapter->radio_service_desired = radio_service_desired;
	adapter->radio_service_request_generation = radio_service_policy_generation;
	adapter->raw_tp_mode = raw_tp_mode;
	adapter->raw_tp_frames = raw_tp_frames;
	adapter->registry_attached = true;
	adapter->binding_active = false;
	list_add_tail(&adapter->registry_node, &esp_adapter_registry);
	mutex_unlock(&esp_management_lock);
	return 0;
}

/*
 * Each physical bus exposes the same udev-readable identity without relying
 * on backend-specific drvdata. The registry lock pins an adapter while the
 * value is copied into the sysfs response. Device removal unregisters these
 * files before freeing the adapter or releasing an IDA identifier.
 */
static void esp_snapshot_firmware_version(struct esp_adapter *adapter,
					 char *buf, size_t size)
{
	unsigned long flags;
	size_t len = min_t(size_t, size - 1, sizeof(adapter->firmware_version));

	spin_lock_irqsave(&adapter->firmware_version_lock, flags);
	memcpy(buf, adapter->firmware_version, len);
	spin_unlock_irqrestore(&adapter->firmware_version_lock, flags);
	buf[len] = '\0';
}

int esp_get_single_adapter_firmware_version(char *buf, size_t size)
{
	struct esp_adapter *adapter;
	int ret = 0;

	if (!buf || !size)
		return -EINVAL;
	mutex_lock(&esp_management_lock);
	if (!esp_bound_count) {
		ret = -ENODEV;
		goto out;
	}
	if (esp_bound_count > 1) {
		ret = -EBUSY;
		goto out;
	}
	adapter = esp_sole_bound_adapter_locked();
	if (!adapter || !adapter->registry_attached || !adapter->binding_active) {
		ret = -ENODEV;
		goto out;
	}
	esp_snapshot_firmware_version(adapter, buf, size);
out:
	mutex_unlock(&esp_management_lock);
	return ret;
}

/* Sysfs group removal drains active callbacks before adapter release. */
static struct esp_adapter *esp_hosted_sysfs_adapter(struct device *dev)
{
	struct esp_adapter *entry, *found = NULL;

	mutex_lock(&esp_management_lock);
	list_for_each_entry(entry, &esp_adapter_registry, registry_node) {
		if (entry->sysfs_identity_dev != dev)
			continue;
		if (esp_management_bound_locked(entry))
			found = entry;
		break;
	}
	mutex_unlock(&esp_management_lock);
	return found;
}

static ssize_t esp_hosted_instance_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);

	return adapter ? scnprintf(buf, PAGE_SIZE, "%d\n", adapter->instance_id) : -ENODEV;
}
static DEVICE_ATTR_RO(esp_hosted_instance);

static ssize_t esp_hosted_transport_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);

	if (!adapter || !adapter->if_ops)
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%s\n", adapter->if_ops->name);
}
static DEVICE_ATTR_RO(esp_hosted_transport);

static ssize_t esp_hosted_bus_path_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	return esp_hosted_sysfs_adapter(dev) ?
		scnprintf(buf, PAGE_SIZE, "%s\n", dev_name(dev)) : -ENODEV;
}
static DEVICE_ATTR_RO(esp_hosted_bus_path);

static ssize_t esp_hosted_radio_service_show(struct device *dev,
					     struct device_attribute *attr,
					     char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);

	(void)attr;
	if (!adapter)
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			esp_radio_service_name(READ_ONCE(adapter->radio_service_desired)));
}

static ssize_t esp_hosted_radio_service_store(struct device *dev,
					      struct device_attribute *attr,
					      const char *buf, size_t count)
{
	struct esp_adapter *adapter;
	char value[32];
	int ret;

	(void)attr;
	if (!capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!count || count >= sizeof(value))
		return -EINVAL;
	memcpy(value, buf, count);
	value[count] = '\0';
	adapter = esp_hosted_sysfs_adapter(dev);
	if (!adapter)
		return -ENODEV;
	ret = esp_radio_service_set_adapter(adapter, value);
	return ret ? ret : count;
}
static DEVICE_ATTR(esp_hosted_radio_service, 0600,
		   esp_hosted_radio_service_show, esp_hosted_radio_service_store);

static ssize_t esp_hosted_radio_service_active_show(struct device *dev,
						    struct device_attribute *attr,
						    char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);
	const char *state;

	(void)attr;
	if (!adapter)
		return -ENODEV;
	state = esp_radio_service_name(READ_ONCE(adapter->radio_service_active));
	return scnprintf(buf, PAGE_SIZE, "%s\n", state);
}
static DEVICE_ATTR_RO(esp_hosted_radio_service_active);

static ssize_t esp_hosted_raw_tp_mode_show(struct device *dev,
					   struct device_attribute *attr, char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);

	(void)attr;
	if (!adapter)
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(adapter->raw_tp_mode));
}

static ssize_t esp_hosted_raw_tp_mode_store(struct device *dev,
					    struct device_attribute *attr,
					    const char *buf, size_t count)
{
	struct esp_adapter *adapter;
	char value[16];
	unsigned int mode;
	int ret;

	(void)attr;
	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;
	if (!count || count >= sizeof(value))
		return -EINVAL;
	memcpy(value, buf, count);
	value[count] = '\0';
	ret = kstrtouint(value, 0, &mode);
	if (ret)
		return ret;
	adapter = esp_hosted_sysfs_adapter(dev);
	if (!adapter)
		return -ENODEV;
	ret = esp_raw_tp_mode_set_adapter(adapter, mode);
	return ret ? ret : count;
}
static DEVICE_ATTR(esp_hosted_raw_tp_mode, 0600,
		   esp_hosted_raw_tp_mode_show, esp_hosted_raw_tp_mode_store);

/* OTA is intentionally write-only: do not leak firmware image paths into
 * nonprivileged device inventory or through a globally shared module knob. */
static ssize_t esp_hosted_ota_path_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct esp_adapter *adapter;
	char *value, *path;
	int ret;

	(void)attr;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count >= PATH_MAX)
		return -EINVAL;
	value = kmemdup_nul(buf, count, GFP_KERNEL);
	if (!value)
		return -ENOMEM;
	if (memchr(value, '\0', count)) {
		kfree(value);
		return -EINVAL;
	}
	path = strim(value);
	adapter = esp_hosted_sysfs_adapter(dev);
	ret = adapter ? esp_queue_adapter_ota(adapter, path) : -ENODEV;
	kfree(value);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(esp_hosted_ota_path);

static int esp_reset_adapter(struct esp_adapter *adapter)
{
	u32 generation = 0;
	int ret = 0;

	if (!adapter)
		return -ENODEV;

	/*
	 * A manual reset is a physical transport operation. Pin the exact binding
	 * from validation through reset_target() so hot-unplug cannot destroy the
	 * backend after the admission checks but before the reset is queued.
	 */
	down_read(&adapter->binding_sem);

	mutex_lock(&esp_management_lock);
	if (!esp_management_ready_locked(adapter))
		ret = -ENODEV;
	else
		ret = esp_admit_manual_reset(adapter, &generation);
	mutex_unlock(&esp_management_lock);
	if (ret)
		goto out_unlock_binding;

	esp_request_firmware_restart_pinned(adapter, generation);

out_unlock_binding:
	up_read(&adapter->binding_sem);
	return ret;
}


static ssize_t esp_hosted_reset_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct esp_adapter *adapter;
	bool request;
	int ret;

	(void)attr;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	ret = kstrtobool(buf, &request);
	if (ret)
		return ret;
	if (!request)
		return -EINVAL;
	adapter = esp_hosted_sysfs_adapter(dev);
	if (!adapter)
		return -ENODEV;
	ret = esp_reset_adapter(adapter);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(esp_hosted_reset);

static ssize_t esp_hosted_firmware_version_show(struct device *dev,
						  struct device_attribute *attr,
						  char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);
	char version[ESP_VERSION_BUFFER_SIZE + 1];

	(void)attr;
	if (!adapter)
		return -ENODEV;
	esp_snapshot_firmware_version(adapter, version, sizeof(version));
	return scnprintf(buf, PAGE_SIZE, "%s\n",
			 version[0] ? version : "unknown");
}
static DEVICE_ATTR_RO(esp_hosted_firmware_version);

static ssize_t esp_hosted_capabilities_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);

	(void)attr;
	if (!adapter)
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "0x%08x 0x%08x\n",
			 READ_ONCE(adapter->capabilities),
			 READ_ONCE(adapter->ext_capabilities));
}
static DEVICE_ATTR_RO(esp_hosted_capabilities);

static ssize_t esp_hosted_state_show(struct device *dev,
				     struct device_attribute *attr,
				     char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);
	const char *state;

	(void)attr;
	if (!adapter)
		return -ENODEV;
	if (test_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags))
		state = "failed";
	else if (test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) ||
		 test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))
		state = "recovering";
	else if (atomic_read(&adapter->state) >= ESP_CONTEXT_READY &&
		 test_bit(ESP_INIT_DONE, &adapter->state_flags))
		state = "ready";
	else
		state = "initializing";
	return scnprintf(buf, PAGE_SIZE, "%s\n", state);
}
static DEVICE_ATTR_RO(esp_hosted_state);

static ssize_t esp_hosted_radio_service_status_show(struct device *dev,
						      struct device_attribute *attr,
						      char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);
	const char *status;
	u64 requested, applied, canceled, failed;
	u8 desired, active;
	int error;

	(void)attr;
	if (!adapter)
		return -ENODEV;
	mutex_lock(&esp_management_lock);
	requested = adapter->radio_service_request_generation;
	applied = adapter->radio_service_applied_generation;
	canceled = adapter->radio_service_canceled_generation;
	failed = adapter->radio_service_failed_generation;
	error = adapter->radio_service_last_error;
	desired = adapter->radio_service_desired;
	active = adapter->radio_service_active;
	if (!adapter->binding_active)
		status = "canceled";
	else if (test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		 !(READ_ONCE(adapter->ext_capabilities) &
		   ESP_EXT_CAP_RADIO_SERVICE_CTRL))
		status = "firmware-fixed";
	else if (requested == applied)
		status = desired == active ? "applied" : "partial";
	else if (requested == failed)
		status = "failed";
	else if (requested == canceled)
		status = "canceled";
	else
		status = "pending";
	mutex_unlock(&esp_management_lock);
	return scnprintf(buf, PAGE_SIZE,
			 "status=%s requested=%llu applied=%llu canceled=%llu failed=%llu error=%d desired=%s active=%s\n",
			 status, (unsigned long long)requested,
			 (unsigned long long)applied,
			 (unsigned long long)canceled,
			 (unsigned long long)failed, error,
			 esp_radio_service_name(desired),
			 esp_radio_service_name(active));
}
static DEVICE_ATTR_RO(esp_hosted_radio_service_status);

/* The log override belongs to the binding, not the module default. */
static int esp_adapter_log_level_set(struct esp_adapter *adapter, int level)
{
	int ret = 0;

	if (!adapter || (level != -1 &&
	    (level < ESP_ERR || level > ESP_VERBOSE)))
		return -EINVAL;
	mutex_lock(&esp_management_lock);
	if (!esp_management_ready_locked(adapter))
		ret = -ENODEV;
	else
		WRITE_ONCE(adapter->log_level_override, level);
	mutex_unlock(&esp_management_lock);
	return ret;
}

static ssize_t esp_hosted_log_level_show(struct device *dev,
					  struct device_attribute *attr, char *buf)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(dev);

	(void)attr;
	if (!adapter)
		return -ENODEV;
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			 READ_ONCE(adapter->log_level_override));
}

static ssize_t esp_hosted_log_level_store(struct device *dev,
					   struct device_attribute *attr,
					   const char *buf, size_t count)
{
	struct esp_adapter *adapter;
	char value[16];
	int level;
	int ret;

	(void)attr;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!count || count >= sizeof(value))
		return -EINVAL;
	memcpy(value, buf, count);
	value[count] = '\0';
	ret = kstrtoint(value, 0, &level);
	if (ret)
		return ret;
	if (level != -1 && (level < ESP_ERR || level > ESP_VERBOSE))
		return -EINVAL;
	adapter = esp_hosted_sysfs_adapter(dev);
	if (!adapter)
		return -ENODEV;
	ret = esp_adapter_log_level_set(adapter, level);
	return ret ? ret : count;
}
/* -1 restores inheritance from the historic module-wide log_level default. */
static DEVICE_ATTR(esp_hosted_log_level, 0600,
		   esp_hosted_log_level_show, esp_hosted_log_level_store);

static struct attribute *esp_hosted_device_attrs[] = {
	&dev_attr_esp_hosted_instance.attr,
	&dev_attr_esp_hosted_transport.attr,
	&dev_attr_esp_hosted_bus_path.attr,
	&dev_attr_esp_hosted_radio_service.attr,
	&dev_attr_esp_hosted_radio_service_active.attr,
	&dev_attr_esp_hosted_raw_tp_mode.attr,
	&dev_attr_esp_hosted_ota_path.attr,
	&dev_attr_esp_hosted_reset.attr,
	&dev_attr_esp_hosted_firmware_version.attr,
	&dev_attr_esp_hosted_capabilities.attr,
	&dev_attr_esp_hosted_state.attr,
	&dev_attr_esp_hosted_radio_service_status.attr,
	&dev_attr_esp_hosted_log_level.attr,
	NULL,
};

#if TEST_RAW_TP
/* Linux 6.16 constified the binary sysfs callback and attribute list. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define EH_BIN_ATTR_CONST const
#else
#define EH_BIN_ATTR_CONST
#endif
static ssize_t esp_hosted_raw_tp_history_read(struct file *file, struct kobject *kobj,
		EH_BIN_ATTR_CONST struct bin_attribute *attr, char *buf, loff_t off, size_t count)
{
	struct esp_adapter *adapter = esp_hosted_sysfs_adapter(kobj_to_dev(kobj));

	(void)file;
	(void)attr;
	return adapter ? esp_raw_tp_history_read(adapter, buf, off, count) : -ENODEV;
}
static EH_BIN_ATTR_CONST struct bin_attribute esp_hosted_raw_tp_history = {
	.attr = { .name = "esp_hosted_raw_tp_history", .mode = 0400 },
	.read = esp_hosted_raw_tp_history_read,
};
static EH_BIN_ATTR_CONST struct bin_attribute *esp_hosted_bin_attrs[] = {
	&esp_hosted_raw_tp_history,
	NULL,
};
#endif

static const struct attribute_group esp_hosted_device_group = {
	.attrs = esp_hosted_device_attrs,
#if TEST_RAW_TP
	.bin_attrs = esp_hosted_bin_attrs,
#endif
};

int esp_register_device_identity(struct esp_adapter *adapter)
{
	struct device *dev;
	int ret;

	if (!adapter || !adapter->registry_attached)
		return -ENODEV;
	dev = READ_ONCE(adapter->dev);
	if (!dev)
		return -ENODEV;
	if (adapter->sysfs_identity_registered)
		return 0;

	/* Publish the lookup before creating files; roll it back on failure. */
	mutex_lock(&esp_management_lock);
	adapter->sysfs_identity_dev = get_device(dev);
	mutex_unlock(&esp_management_lock);
	ret = sysfs_create_group(&dev->kobj, &esp_hosted_device_group);
	if (ret) {
		mutex_lock(&esp_management_lock);
		adapter->sysfs_identity_dev = NULL;
		mutex_unlock(&esp_management_lock);
		put_device(dev);
		return ret;
	}
	adapter->sysfs_identity_registered = true;
	return 0;
}

static void esp_unregister_device_identity(struct esp_adapter *adapter)
{
	struct device *dev;

	if (!adapter || !adapter->sysfs_identity_registered)
		return;
	dev = adapter->sysfs_identity_dev;
	sysfs_remove_group(&dev->kobj, &esp_hosted_device_group);
	mutex_lock(&esp_management_lock);
	adapter->sysfs_identity_dev = NULL;
	adapter->sysfs_identity_registered = false;
	mutex_unlock(&esp_management_lock);
	put_device(dev);
}

/* Caller owns esp_management_lock. Retire the binding exactly once. */
static void esp_binding_deactivate_locked(struct esp_adapter *adapter)
{
	if (!adapter->binding_active)
		return;

	if (adapter->radio_service_request_generation != adapter->radio_service_applied_generation)
		adapter->radio_service_canceled_generation = adapter->radio_service_request_generation;
	WRITE_ONCE(adapter->log_level_override, -1);
	adapter->binding_active = false;
	if (!WARN_ON_ONCE(!esp_bound_count))
		esp_bound_count--;
}

static void esp_registry_remove(struct esp_adapter *adapter)
{
	if (!adapter)
		return;
	mutex_lock(&esp_management_lock);
	if (adapter->registry_attached) {
		adapter->registry_attached = false;
		list_del_init(&adapter->registry_node);
		esp_binding_deactivate_locked(adapter);
		esp_ida_free(&esp_adapter_ids, adapter->instance_id);
	}
	mutex_unlock(&esp_management_lock);
}


const char *esp_radio_service_name(u8 service)
{
	switch (service) {
	case ESP_RADIO_SERVICE_NONE:
		return "none";
	case ESP_RADIO_SERVICE_BT:
		return "bt";
	case ESP_RADIO_SERVICE_IEEE802154:
		return "154";
	case ESP_RADIO_SERVICE_ALL:
		return "bt+154";
	default:
		return "invalid";
	}
}

static int esp_radio_service_parse(const char *val, u8 *requested)
{
	if (!val || !requested)
		return -EINVAL;
	if (sysfs_streq(val, "none"))
		*requested = ESP_RADIO_SERVICE_NONE;
	else if (sysfs_streq(val, "bt") || sysfs_streq(val, "bluetooth"))
		*requested = ESP_RADIO_SERVICE_BT;
	else if (sysfs_streq(val, "154") || sysfs_streq(val, "802154") ||
		 sysfs_streq(val, "ieee802154") || sysfs_streq(val, "rcp"))
		*requested = ESP_RADIO_SERVICE_IEEE802154;
	else if (sysfs_streq(val, "both") || sysfs_streq(val, "all") ||
		 sysfs_streq(val, "bt+154") || sysfs_streq(val, "154+bt") ||
		 sysfs_streq(val, "bt,154") || sysfs_streq(val, "154,bt"))
		*requested = ESP_RADIO_SERVICE_ALL;
	else
		return -EINVAL;

	if ((*requested & ESP_RADIO_SERVICE_BT) && !IS_REACHABLE(CONFIG_BT)) {
		esp_err("radio_service=%s rejected: this kernel has no Bluetooth support (CONFIG_BT)\n",
			esp_radio_service_name(*requested));
		return -EOPNOTSUPP;
	}
	return 0;
}

/* A targeted device operation remains valid even when the compatibility global
 * module parameter is ambiguous because multiple adapters are attached. */
/* Serialize control-work enqueue with removal and recovery admission. */
static void esp_queue_control_work_locked(struct esp_adapter *adapter,
					  struct work_struct *work)
{
	if (esp_data_session_ready(adapter) &&
	    (work != &adapter->radio_service_work ||
	     adapter->fw_publication != ESP_BOOT_WLAN))
		schedule_work(work);
}

void esp_queue_control_work(struct esp_adapter *adapter,
				   struct work_struct *work)
{
	unsigned long flags;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	esp_queue_control_work_locked(adapter, work);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
}

/* The caller selects the target and owns esp_management_lock. */
static int esp_radio_service_set_locked(struct esp_adapter *adapter, u8 requested)
{
	if (test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
	    !(READ_ONCE(adapter->ext_capabilities) & ESP_EXT_CAP_RADIO_SERVICE_CTRL))
		return -EOPNOTSUPP;

	adapter->radio_service_desired = requested;
	adapter->radio_service_request_generation = ++radio_service_policy_generation;
	adapter->radio_service_failed_generation = 0;
	adapter->radio_service_last_error = 0;
	esp_queue_control_work(adapter, &adapter->radio_service_work);
	return 0;
}

static int esp_radio_service_set_adapter(struct esp_adapter *adapter, const char *val)
{
	u8 requested;
	int ret;

	ret = esp_radio_service_parse(val, &requested);
	if (ret)
		return ret;
	mutex_lock(&esp_management_lock);
	ret = esp_management_ready_locked(adapter) ?
		esp_radio_service_set_locked(adapter, requested) : -ENODEV;
	mutex_unlock(&esp_management_lock);
	return ret;
}

static int radio_service_param_set(const char *val,
				   const struct kernel_param *kp)
{
	struct esp_adapter *sole;
	u8 requested;
	int ret;

	(void)kp;
	ret = esp_radio_service_parse(val, &requested);
	if (ret)
		return ret;

	mutex_lock(&esp_management_lock);
	if (esp_bound_count > 1) {
		ret = -EBUSY;
		goto unlock;
	}
	sole = esp_sole_bound_adapter_locked();
	if (sole)
		ret = esp_radio_service_set_locked(sole, requested);
	else
		++radio_service_policy_generation;
	if (!ret)
		radio_service_desired = requested;
unlock:
	mutex_unlock(&esp_management_lock);
	return ret;
}

static int radio_service_param_get(char *buf, const struct kernel_param *kp)
{
	u8 desired;

	(void)kp;
	mutex_lock(&esp_management_lock);
	desired = radio_service_desired;
	mutex_unlock(&esp_management_lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n", esp_radio_service_name(desired));
}

static const struct kernel_param_ops radio_service_param_ops = {
	.set = radio_service_param_set,
	.get = radio_service_param_get,
};

static int radio_service_active_param_get(char *buf,
					  const struct kernel_param *kp)
{
	struct esp_adapter *sole;
	const char *name = "none";

	(void)kp;
	mutex_lock(&esp_management_lock);
	if (esp_bound_count > 1) {
		name = "multiple";
	} else if (esp_bound_count == 1) {
		sole = esp_sole_bound_adapter_locked();
		if (sole)
			name = esp_radio_service_name(READ_ONCE(sole->radio_service_active));
	}
	mutex_unlock(&esp_management_lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n", name);
}

static const struct kernel_param_ops radio_service_active_param_ops = {
	.get = radio_service_active_param_get,
};


module_param(clockspeed, uint, S_IRUSR | S_IRGRP | S_IROTH);
MODULE_PARM_DESC(clockspeed, "Host clock speed in MHz");

/* The compatibility module parameter is unambiguous for zero/one adapter.
 * With multiple slaves, a global write must not change an arbitrary device. */
static bool esp_raw_tp_mode_valid(unsigned int mode)
{
	const unsigned int mask = ESP_TEST_RAW_TP_HOST_TO_ESP |
				  ESP_TEST_RAW_TP_ESP_TO_HOST;

	return !(mode & ~mask);
}

/* Select the synthetic-throughput test for a specific firmware session.
 * The bitmask accepts H2E, E2H or both. The value is latched by the next
 * BOOT reconstruction. Changing an active nonzero test would corrupt
 * in-flight producer/statistics accounting. */
static int esp_raw_tp_mode_set_locked(struct esp_adapter *adapter, unsigned int mode)
{
	unsigned int current_mode = READ_ONCE(adapter->raw_tp_mode);
	unsigned long flags;
	int ret = 0;

	/*
	 * A reconstruction reads the mode several times (firmware start command,
	 * E2H/H2E producers). Latch it for the whole BOOT publication: checking
	 * and writing under fw_recovery_lock orders this against BOOT admission.
	 */
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (adapter->fw_publication != ESP_BOOT_IDLE ||
	    (test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
	     current_mode && current_mode != mode))
		ret = -EBUSY;
	else
		WRITE_ONCE(adapter->raw_tp_mode, mode);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return ret;
}

static int esp_raw_tp_mode_set_adapter(struct esp_adapter *adapter, unsigned int mode)
{
	int ret;

	if (!esp_raw_tp_mode_valid(mode))
		return -EINVAL;
	mutex_lock(&esp_management_lock);
	ret = esp_management_ready_locked(adapter) ?
		esp_raw_tp_mode_set_locked(adapter, mode) : -ENODEV;
	mutex_unlock(&esp_management_lock);
	return ret;
}

/* Exchange ownership of the one-shot image with a BOOT consumer.
 * The caller frees the displaced path outside the management lock.
 */
static int esp_queue_ota_locked(struct esp_adapter *adapter, char **path)
{
	if (!esp_management_bound_locked(adapter) ||
	    test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) ||
	    test_bit(ESP_OTA_IN_PROGRESS, &adapter->state_flags))
		return -ENODEV;

	*path = xchg(&adapter->ota_path, *path);
	return 0;
}

static int esp_queue_adapter_ota(struct esp_adapter *adapter, const char *path)
{
	char *new_path;
	size_t len;
	int ret;

	if (!adapter || !path || path[0] != '/')
		return -EINVAL;
	len = strnlen(path, PATH_MAX);
	if (!len || len >= PATH_MAX)
		return -ENAMETOOLONG;
	new_path = kstrdup(path, GFP_KERNEL);
	if (!new_path)
		return -ENOMEM;

	mutex_lock(&esp_management_lock);
	ret = esp_management_ready_locked(adapter) ?
		esp_queue_ota_locked(adapter, &new_path) : -ENODEV;
	mutex_unlock(&esp_management_lock);
	kfree(new_path);
	return ret;
}

static int raw_tp_mode_param_set(const char *val, const struct kernel_param *kp)
{
	struct esp_adapter *sole;
	unsigned int mode;
	int ret;

	(void)kp;
	ret = kstrtouint(val, 0, &mode);
	if (ret)
		return ret;
	if (!esp_raw_tp_mode_valid(mode))
		return -EINVAL;

	mutex_lock(&esp_management_lock);
	if (esp_bound_count > 1) {
		ret = -EBUSY;
	} else if (esp_bound_count == 1) {
		sole = esp_sole_bound_adapter_locked();
		ret = sole ? esp_raw_tp_mode_set_locked(sole, mode) : -ENODEV;
	}
	if (!ret)
		WRITE_ONCE(raw_tp_mode, mode);
	mutex_unlock(&esp_management_lock);
	return ret;
}

static int raw_tp_mode_param_get(char *buf, const struct kernel_param *kp)
{
	unsigned int mode;

	(void)kp;
	mutex_lock(&esp_management_lock);
	mode = raw_tp_mode;
	mutex_unlock(&esp_management_lock);
	return scnprintf(buf, PAGE_SIZE, "%u\n", mode);
}

static const struct kernel_param_ops raw_tp_mode_param_ops = {
	.set = raw_tp_mode_param_set,
	.get = raw_tp_mode_param_get,
};

module_param_cb(raw_tp_mode, &raw_tp_mode_param_ops, NULL,
		S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
MODULE_PARM_DESC(raw_tp_mode, "Mode chosen to test raw throughput");

/* A standalone module can also bind multiple devices. Insertion-time OTA
 * cannot identify the target; allow a runtime compatibility write only
 * for exactly one ready binding, or use the explicit per-device attribute.
 */
static int ota_file_param_set(const char *val, const struct kernel_param *kp)
{
	struct esp_adapter *sole;
	char *new_path;
	size_t len;
	int ret = 0;

	(void)kp;
	if (!val || val[0] != '/')
		return -EINVAL;
	new_path = kstrdup(val, GFP_KERNEL);
	if (!new_path)
		return -ENOMEM;
	strim(new_path);
	len = strnlen(new_path, PATH_MAX);
	if (!len || len >= PATH_MAX) {
		kfree(new_path);
		return -ENAMETOOLONG;
	}

	if (!READ_ONCE(esp_module_started)) {
		kfree(new_path);
		pr_err("ota_file= at insertion is ambiguous; use the device's esp_hosted_ota_path sysfs attribute\n");
		return -EINVAL;
	}
	if (!capable(CAP_SYS_ADMIN)) {
		kfree(new_path);
		return -EPERM;
	}

	mutex_lock(&esp_management_lock);
	if (!esp_bound_count) {
		ret = -ENODEV;
	} else if (esp_bound_count > 1) {
		ret = -EBUSY;
	} else {
		sole = esp_sole_bound_adapter_locked();
		ret = esp_management_ready_locked(sole) ?
			esp_queue_ota_locked(sole, &new_path) : -ENODEV;
	}
	mutex_unlock(&esp_management_lock);
	kfree(new_path);
	return ret;
}

static int ota_file_param_get(char *buf, const struct kernel_param *kp)
{
	(void)kp;
	/* Do not expose a host filesystem firmware path through a global ABI. */
	return scnprintf(buf, PAGE_SIZE, "write-only\n");
}

static const struct kernel_param_ops ota_file_param_ops = {
	.set = ota_file_param_set,
	.get = ota_file_param_get,
};

module_param_cb(ota_file, &ota_file_param_ops, NULL, S_IWUSR);
MODULE_PARM_DESC(ota_file,
		 "Runtime OTA path; requires exactly one ready binding; use per-device sysfs for multiple adapters");

module_param_string(fw_version, version_str, sizeof(version_str), 0444);
MODULE_PARM_DESC(fw_version, "Firmware release reported by the ESP at boot-up");

module_param_cb(radio_service, &radio_service_param_ops, NULL, 0644);
MODULE_PARM_DESC(radio_service,
		 "Secondary radio services: none, bt, 154, or bt+154 (runtime selectable)");

module_param_cb(radio_service_active, &radio_service_active_param_ops, NULL, 0444);
MODULE_PARM_DESC(radio_service_active,
		 "Currently active secondary-radio service bitmask");

static int esp_publish_network_ifaces(struct esp_adapter *adapter);
static bool esp_finish_reconstruction(struct esp_adapter *adapter,
				      u32 generation, enum esp_boot_publication phase);


/* Removal stops new RX reads as well as interrupt-driven work admission.
 * Module exit may temporarily admit the last firmware deinit response.
 */
static bool esp_rx_work_allowed(struct esp_adapter *adapter)
{
	return !test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
		(!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
		 test_bit(ESP_ALLOW_DEINIT, &adapter->state_flags));
}

void esp_process_new_packet_intr(struct esp_adapter *adapter)
{
	if (!adapter || !adapter->if_rx_workqueue || !esp_rx_work_allowed(adapter))
		return;

	queue_work(adapter->if_rx_workqueue, &adapter->if_rx_work);
}

/* Recovery admission is distinct from normal data admission and manual
 * retry of an exhausted episode. Call under fw_recovery_lock.
 */
static bool esp_recovery_bound(struct esp_adapter *adapter)
{
	return READ_ONCE(adapter->if_context) &&
		!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);
}

static bool esp_recovery_allowed(struct esp_adapter *adapter)
{
	return esp_recovery_bound(adapter) &&
		!test_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags);
}

static bool esp_boot_generation_current_locked(struct esp_adapter *adapter,
					      u32 generation)
{
	return esp_recovery_allowed(adapter) &&
		generation == atomic_read(&adapter->fw_recovery_gen);
}

/* Reset intent is distinct from a transport resync. A queued BOOT may
 * adopt the current transport generation, but never cross a firmware reset. */
static bool esp_boot_reset_epoch_current_locked(struct esp_adapter *adapter,
                                                u32 epoch)
{
	return esp_recovery_allowed(adapter) && epoch == adapter->boot_reset_epoch;
}

static void esp_boot_remember_nonce_locked(struct esp_adapter *adapter, u64 nonce)
{
	if (nonce && !esp_boot_nonce_seen(adapter->boot_nonce_history,
					ARRAY_SIZE(adapter->boot_nonce_history), nonce)) {
		adapter->boot_nonce_history[adapter->boot_nonce_next] = nonce;
		adapter->boot_nonce_next = (adapter->boot_nonce_next + 1) %
			ARRAY_SIZE(adapter->boot_nonce_history);
	}
}

/* Pending candidates become stale on a new reset, even before the worker
 * has admitted them. A transport-only resync never retires them. */
static void esp_boot_advance_reset_epoch_locked(struct esp_adapter *adapter)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(adapter->boot_pending_nonce); i++) {
		esp_boot_remember_nonce_locked(adapter, adapter->boot_pending_nonce[i]);
		adapter->boot_pending_nonce[i] = 0;
	}
	WRITE_ONCE(adapter->boot_reset_epoch, adapter->boot_reset_epoch + 1);
}

static bool esp_boot_reserve_nonce_locked(struct esp_adapter *adapter, u64 nonce)
{
	unsigned int i;

	if (!nonce)
		return true;
	for (i = 0; i < ARRAY_SIZE(adapter->boot_pending_nonce); i++) {
		if (!adapter->boot_pending_nonce[i]) {
			adapter->boot_pending_nonce[i] = nonce;
			return true;
		}
	}
	return false;
}

static void esp_boot_release_nonce_locked(struct esp_adapter *adapter, u64 nonce)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(adapter->boot_pending_nonce); i++)
		if (adapter->boot_pending_nonce[i] == nonce)
			adapter->boot_pending_nonce[i] = 0;
}

/* Only a deliberate live-transport recovery may reconstruct the current
 * firmware incarnation. The allowance is generation-scoped and consumed
 * at BOOT admission, never a substitute for a firmware reset receipt. */
static bool esp_boot_live_replay_allowed_locked(struct esp_adapter *adapter)
{
	return test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags) &&
		!test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) &&
		(adapter->fw_publication == ESP_BOOT_IDLE ||
		 adapter->fw_publication == ESP_BOOT_RADIO);
}

bool esp_expect_boot_replay(struct esp_adapter *adapter, u32 generation)
{
	unsigned long flags;
	bool generation_current;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	generation_current = esp_boot_generation_current_locked(adapter, generation);
	if (generation_current && esp_boot_live_replay_allowed_locked(adapter)) {
		adapter->boot_replay_expected = true;
		adapter->boot_replay_generation = generation;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return generation_current;
}

static void esp_recovery_drop_tx_locked(struct esp_adapter *adapter)
{
	/* Only clamp READY → RX_READY. Never raise DISABLED: reconstruct fail
	 * quiesces to DISABLED, and a later schedule_recovery must not revive
	 * the ISR on a card that may already be gone. */
	if (atomic_read(&adapter->state) > ESP_CONTEXT_RX_READY)
		atomic_set(&adapter->state, ESP_CONTEXT_RX_READY);
}

/* All delayed recovery enqueue paths share removal serialization. */
static void esp_queue_recovery_locked(struct esp_adapter *adapter,
				      unsigned int delay_ms, bool restart_timer)
{
	if (restart_timer)
		mod_delayed_work(system_wq, &adapter->fw_recovery_work,
				 msecs_to_jiffies(delay_ms));
	else
		schedule_delayed_work(&adapter->fw_recovery_work,
				      msecs_to_jiffies(delay_ms));
}

/* Caller holds fw_recovery_lock and has checked removal admission. */
static void esp_schedule_recovery_locked(struct esp_adapter *adapter,
		unsigned int delay_ms, bool restart_timer, bool fw_reset)
{
	if (fw_reset) {
		esp_boot_advance_reset_epoch_locked(adapter);
		adapter->fw_live_recovery_deadline = 0;
		set_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
		/* Firmware state is being discarded: fence in-flight commands. */
		atomic_inc(&adapter->cmd_incarnation);
		if (adapter->if_ops && adapter->if_ops->note_fw_reset)
			adapter->if_ops->note_fw_reset(adapter);
	}

	adapter->boot_replay_expected = false;
	set_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags);
	atomic_inc(&adapter->fw_recovery_gen);

	/* Reconstruction owns READY. Remember the request via PENDING/gen, but
	 * do not drop Host→ESP TX here: the worker returns without recovering
	 * until commit. */
	if (!esp_boot_reconstructing(adapter))
		esp_recovery_drop_tx_locked(adapter);

	/* The queue operation is non-sleeping and must stay under the same
	 * admission lock as the removal flag. Without this, remove can set
	 * REMOVING and finish cancel_delayed_work_sync() in the gap between
	 * our test and our delayed-work enqueue, leaving a use-after-free. */
	esp_queue_recovery_locked(adapter, delay_ms, restart_timer);
}

static void esp_schedule_recovery(struct esp_adapter *adapter, bool fw_reset)
{
	unsigned long flags;

	if (!adapter)
		return;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (esp_recovery_allowed(adapter))
		esp_schedule_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS,
					     false, fw_reset);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
}

void esp_mark_transport_removing(struct esp_adapter *adapter)
{
	unsigned long flags;

	if (!adapter)
		return;
	WRITE_ONCE(adapter->management_ready, false);
	/* Removal closes recovery admission under exactly the same lock as
	 * queueing. The caller can now cancel_delayed_work_sync() without a
	 * late rearm. */
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	set_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);
	set_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
	clear_bit(ESP_INIT_DONE, &adapter->state_flags);
	WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);
	atomic_set(&adapter->state, ESP_CONTEXT_DISABLED);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	esp_cmd_abort_waiters(adapter);

	/*
	 * Low-rate reset/configuration controls pin binding_sem while touching
	 * backend state. Publish REMOVING first so new readers fail admission,
	 * then drain every operation that was already admitted before any bus
	 * resource, workqueue or transport context is destroyed.
	 */
	down_write(&adapter->binding_sem);
	up_write(&adapter->binding_sem);
}

/* Endpoint controls can be joined during either BOOT reconstruction or
 * physical teardown; the BOOT and recovery workers have separate owners. */
static void esp_cancel_endpoint_control_work(struct esp_adapter *adapter)
{
	esp_regulatory_cancel(adapter);
	cancel_work_sync(&adapter->radio_service_work);
	cancel_work_sync(&adapter->mac_filter_work);
}

/* Physical removal/probe rollback only, never from the BOOT worker itself. */
void esp_stop_adapter_control_work(struct esp_adapter *adapter)
{
	if (!adapter)
		return;
	cancel_delayed_work_sync(&adapter->fw_recovery_work);
	if (adapter->events_wq)
		cancel_work_sync(&adapter->events_work);
	esp_cancel_endpoint_control_work(adapter);
}

/* Call after the bus has stopped all producers (IRQ, URB, worker/thread).
 * RX is drained before BOOT events because RX can publish an event. */
void esp_drain_adapter_work(struct esp_adapter *adapter)
{
	if (!adapter)
		return;
	esp_cmd_abort_waiters(adapter);
	cancel_delayed_work_sync(&adapter->fw_recovery_work);
	if (adapter->if_rx_workqueue)
		cancel_work_sync(&adapter->if_rx_work);
	if (adapter->events_wq)
		cancel_work_sync(&adapter->events_work);
	skb_queue_purge(&adapter->events_skb_q);
	test_raw_tp_cleanup(adapter);
}

/* Standalone watchdog/recovery re-arms share teardown admission. They do not
 * request a new reset generation and therefore must not call
 * esp_schedule_recovery(), which does increment fw_recovery_gen. */
void esp_arm_fw_recovery_work(struct esp_adapter *adapter,
			     unsigned int delay_ms, bool restart_timer)
{
	unsigned long flags;

	if (!adapter)
		return;
	if (!delay_ms)
		delay_ms = ESP_FW_RECOVERY_QUIET_MS;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (esp_recovery_allowed(adapter))
		esp_queue_recovery_locked(adapter, delay_ms, restart_timer);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
}

/* Complete only the attempt that the asynchronous reset worker executed.
 * A stale completion must not clear newer intent or move its watchdog.
 */
bool esp_complete_reset_attempt(struct esp_adapter *adapter, u32 attempt_id, int ret)
{
	unsigned long flags;
	bool admitted;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	admitted = esp_reset_attempt_current_locked(adapter, attempt_id);
	if (admitted) {
		if (ret >= 0)
			clear_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags);
		esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, true);
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return admitted;
}

void esp_schedule_transport_recovery(struct esp_adapter *adapter)
{
	esp_schedule_recovery(adapter, false);
}

void esp_schedule_fw_reset_recovery(struct esp_adapter *adapter)
{
	esp_schedule_recovery(adapter, true);
}

/* Clear a completed or abandoned request, not the independent boot budget. */
static void esp_clear_recovery_request_locked(struct esp_adapter *adapter)
{
	adapter->fw_live_recovery_deadline = 0;
	clear_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags);
	clear_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
	clear_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags);
}

/* Caller holds fw_recovery_lock; manual reset starts a fresh episode. */
static void esp_reset_boot_recovery_locked(struct esp_adapter *adapter)
{
	WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);
	adapter->fw_boot_reset_attempts = 0;
	adapter->fw_boot_deadline = 0;
	adapter->fw_recovery_backoff_ms = ESP_FW_RECOVERY_QUIET_MS;
	clear_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags);
	esp_clear_recovery_request_locked(adapter);
	clear_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
}

/* Restart intent without a deadline means dispatch is still pending.
 * Do not revive an already acknowledged attempt on a duplicate request.
 */
static bool esp_restart_pending_locked(struct esp_adapter *adapter)
{
	return !adapter->fw_boot_deadline &&
		test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
		test_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags);
}

static u32 esp_mark_restart_locked(struct esp_adapter *adapter)
{
	if (!adapter->fw_boot_deadline)
		set_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags);
	return atomic_read(&adapter->fw_recovery_gen);
}

/* Reserve a fresh episode atomically with the busy check. In particular,
 * concurrent operator requests must not clear each other's reset budget.
 * Exhaustion is terminal for automatic recovery, but an operator may retry
 * once cleanup/reconstruction has finished. Duplicate-identity quarantine
 * remains inaccessible through the removal admission check.
 */
static int esp_admit_manual_reset(struct esp_adapter *adapter, u32 *generation)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_recovery_bound(adapter)) {
		ret = -ENODEV;
	} else if (test_bit(ESP_OTA_IN_PROGRESS, &adapter->state_flags) ||
		   test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) ||
		   adapter->fw_publication != ESP_BOOT_IDLE ||
		   (!test_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags) &&
		    (test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) ||
		     test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) ||
		     adapter->fw_boot_deadline))) {
		ret = -EBUSY;
	} else {
		esp_reset_boot_recovery_locked(adapter);
		esp_schedule_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS,
					     false, true);
		*generation = esp_mark_restart_locked(adapter);
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return ret;
}

static void esp_request_firmware_restart_pinned(struct esp_adapter *adapter, u32 generation)
{
	unsigned long flags;
	int ret;
	unsigned int attempt;
	u32 attempt_id;

	/* A reset already queued/ACKed keeps its deadline armed until commit
	 * or the watchdog explicitly expires it. A late dispatcher must not
	 * charge a recovered session that has retired its reset intent.
	 */
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_boot_generation_current_locked(adapter, generation) ||
	    !esp_restart_pending_locked(adapter)) {
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return;
	}
	/* Only fully published firmware reconstruction replenishes the budget,
	 * never the transport ACK or duplicate caller. */
	if (adapter->fw_boot_reset_attempts >= ESP_FW_BOOT_MAX_ATTEMPTS) {
		set_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags);
		adapter->fw_boot_deadline = 0;
		/* A committed session failing in radio publication has no worker
		 * left to retire the phase. Retire it here so manual reset (which
		 * requires IDLE) remains available after exhaustion. Earlier
		 * phases are retired by their aborting reconstruction worker. */
		if (adapter->fw_publication == ESP_BOOT_RADIO)
			WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		esp_adapter_err(adapter, "Firmware recovery exhausted %u resets; terminal failure\n",
			ESP_FW_BOOT_MAX_ATTEMPTS);
		return;
	}
	attempt = ++adapter->fw_boot_reset_attempts;
	if (!++adapter->fw_boot_attempt_id)
		++adapter->fw_boot_attempt_id;
	attempt_id = adapter->fw_boot_attempt_id;
	adapter->fw_boot_deadline =
		jiffies + msecs_to_jiffies(ESP_FW_BOOT_ACK_TIMEOUT_MS);
	esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_WATCHDOG_MS, false);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	esp_adapter_info(adapter, "Firmware reboot attempt %u/%u; new boot deadline %u ms\n",
		 attempt, ESP_FW_BOOT_MAX_ATTEMPTS, ESP_FW_BOOT_ACK_TIMEOUT_MS);

	/* The backend owns the reset mechanism and acknowledgement. A new
	 * validated BOOT, not transport acceptance, completes the attempt. */
	ret = adapter->if_ops && adapter->if_ops->reset_target ?
		adapter->if_ops->reset_target(adapter, attempt_id) : -EOPNOTSUPP;
	if (ret)
		esp_adapter_warn(adapter, "Transport reset request rejected: %d\n", ret);
}

/* Never block behind removal while a backend worker owns other resources. */
static void esp_dispatch_restart(struct esp_adapter *adapter, u32 generation)
{
	unsigned long flags;

	if (!down_read_trylock(&adapter->binding_sem)) {
		spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
		if (esp_recovery_allowed(adapter) &&
		    esp_restart_pending_locked(adapter))
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false);
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return;
	}
	if (READ_ONCE(adapter->binding_active))
		esp_request_firmware_restart_pinned(adapter, generation);
	up_read(&adapter->binding_sem);
}

static void esp_restart_request(struct esp_adapter *adapter, bool quarantine)
{
	unsigned long flags;
	u32 generation;

	if (!adapter)
		return;
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_recovery_allowed(adapter) ||
	    (!quarantine && !test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))) {
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return;
	}
	if (quarantine)
		esp_schedule_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false, true);
	generation = esp_mark_restart_locked(adapter);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	esp_dispatch_restart(adapter, generation);
}

/* Dispatch only after a caller's intermediate cleanup. */
void esp_request_firmware_restart(struct esp_adapter *adapter)
{
	esp_restart_request(adapter, false);
}

/* Normal fault path: quarantine and publish restart intent together. */
void esp_restart_firmware(struct esp_adapter *adapter)
{
	esp_restart_request(adapter, true);
}

/* A timeout from an older firmware incarnation must not reset a newer one.
 * Transport-only recovery keeps the incarnation, so an ambiguous command that
 * timed out across it still forces the restart. */
static bool esp_restart_firmware_generation_inner(struct esp_adapter *adapter,
		u32 expected, bool transport_fault)
{
	unsigned long flags;
	u32 generation;
	bool reconstructing;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	reconstructing = esp_boot_reconstructing(adapter);
	if (!esp_recovery_allowed(adapter) ||
	    (!transport_fault &&
	     (expected != (u32)atomic_read(&adapter->cmd_incarnation) || reconstructing)) ||
	    (!reconstructing &&
	     test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))) {
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return false;
	}
	/* The SDIO TX worker is joined before BOOT rebases credits. A
	 * physical fault from that worker cannot be dismissed as a stale
	 * command timeout merely because BOOT admission advanced incarnation.
	 * A physically uncertain CMD53 invalidates bootstrap credits too.
	 * Fence TX and the publication generation before waking its command
	 * waiter. Let the reconstruction owner retire the failed publication;
	 * do not dispatch a second reset concurrently with that owner. */
	if (reconstructing)
		esp_recovery_drop_tx_locked(adapter);
	esp_schedule_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false, true);
	generation = esp_mark_restart_locked(adapter);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	if (!reconstructing)
		esp_dispatch_restart(adapter, generation);
	return true;
}

void esp_restart_firmware_generation(struct esp_adapter *adapter, u32 expected)
{
	esp_restart_firmware_generation_inner(adapter, expected, false);
}

bool esp_restart_firmware_transport_generation(struct esp_adapter *adapter,
		u32 expected)
{
	return esp_restart_firmware_generation_inner(adapter, expected, true);
}

/* Publish reset quarantine before issuing a physical restart. */
static void esp_retry_boot_locked(struct esp_adapter *adapter)
{
	esp_schedule_recovery_locked(adapter, ESP_FW_RECOVERY_WATCHDOG_MS, true, true);
}


static void esp_fw_recovery_work(struct work_struct *work)
{
	struct esp_adapter *adapter = container_of(to_delayed_work(work),
			struct esp_adapter, fw_recovery_work);
	unsigned long flags;
	bool fw_reset, publishing;
	u32 gen;
	int ret;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_recovery_allowed(adapter))
		goto unlock;

	fw_reset = test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
	if (!esp_boot_reconstructing(adapter) &&
	    esp_restart_pending_locked(adapter)) {
		esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false);
		goto restart;
	}

	publishing = adapter->fw_publication != ESP_BOOT_IDLE;
	if (!publishing && test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
	    !test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) && !fw_reset)
		goto unlock;

	/* The deadline also covers cleanup and secondary-radio publication. */
	if (adapter->fw_boot_deadline &&
	    time_after_eq(jiffies, adapter->fw_boot_deadline)) {
		adapter->fw_boot_deadline = 0;
		esp_retry_boot_locked(adapter);
		goto restart;
	}

	if (test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) ||
	    adapter->fw_publication == ESP_BOOT_PREPARE ||
	    adapter->fw_publication == ESP_BOOT_RECONSTRUCT ||
	    adapter->fw_publication == ESP_BOOT_WLAN ||
	    (publishing && esp_data_session_ready(adapter))) {
		if (!esp_data_session_ready(adapter) || adapter->fw_boot_deadline)
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_WATCHDOG_MS, true);
		goto unlock;
	}

	/* Before the first committed BOOT, transport-only recovery cannot
	 * restore a session. A reset observation may already have marked
	 * PENDING/RESET_EXPECTED without charging a restart (e.g. stale SDIO
	 * counters after rebind). Do not loop on OPEN with no boot deadline.
	 * An outstanding counted attempt keeps its existing deadline. */
	if (!test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
	    !adapter->fw_boot_deadline) {
		esp_retry_boot_locked(adapter);
		goto restart;
	}
	/* A live USB READY request is asynchronous. A missing BOOT (including
	 * a wedged RX path) must eventually consume the normal counted reset
	 * budget. Repeated transport faults must not extend this deadline. */
	if (adapter->if_type == ESP_IF_TYPE_USB && !fw_reset &&
	    test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
	    !adapter->fw_boot_deadline) {
		if (!adapter->fw_live_recovery_deadline)
			adapter->fw_live_recovery_deadline =
				jiffies + msecs_to_jiffies(ESP_FW_BOOT_ACK_TIMEOUT_MS);
		else if (time_after_eq(jiffies, adapter->fw_live_recovery_deadline)) {
			esp_retry_boot_locked(adapter);
			goto restart;
		}
	}
	gen = atomic_read(&adapter->fw_recovery_gen);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);

	if (!adapter->if_ops || !adapter->if_ops->recover_transport) {
		esp_adapter_err(adapter, "Transport recovery: backend has no recover_transport\n");
		return;
	}

	ret = adapter->if_ops->recover_transport(adapter);
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	/* A superseded backend result must not change the new episode's
	 * backoff, pending state or watchdog deadline.
	 */
	if (!esp_boot_generation_current_locked(adapter, gen)) {
		/* A backend may claim a physical reset and advance the generation
		 * itself (SDIO). Preserve the new episode's watchdog without
		 * applying this result or postponing an already queued request.
		 */
		if (esp_recovery_allowed(adapter))
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false);
		goto unlock;
	}

	if (ret < 0) {
		unsigned int delay = adapter->fw_recovery_backoff_ms ?:
				     ESP_FW_RECOVERY_QUIET_MS;

		adapter->fw_recovery_backoff_ms =
			min(delay * 2, (unsigned int)ESP_FW_RECOVERY_BACKOFF_MAX_MS);
		esp_queue_recovery_locked(adapter, delay, true);
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		esp_adapter_err(adapter, "Transport recovery: recover failed %d, retry in %u ms\n",
				ret, delay);
		return;
	}
	adapter->fw_recovery_backoff_ms = ESP_FW_RECOVERY_QUIET_MS;

	if (!ret) {
		/* A missing or rejected asynchronous READY must not strand recovery. */
		if (test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) ||
		    test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) ||
		    !test_bit(ESP_INIT_DONE, &adapter->state_flags))
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_WATCHDOG_MS, true);
		goto unlock;
	}
	if (test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags)) {
		esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, true);
		goto unlock;
	}

	adapter->fw_live_recovery_deadline = 0;
	clear_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags);
	if (adapter->fw_publication == ESP_BOOT_RADIO) {
		adapter->fw_reconstruct_gen = gen;
		esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_WATCHDOG_MS, true);
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);

	/* Resume bus traffic before replaying pending radio policy. */
	if (adapter->if_ops && adapter->if_ops->resume_after_live_recovery)
		adapter->if_ops->resume_after_live_recovery(adapter);
	mutex_lock(&esp_management_lock);
	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (esp_boot_generation_current_locked(adapter, gen) &&
	    (adapter->fw_publication == ESP_BOOT_RADIO ||
	     (adapter->radio_service_request_generation != adapter->radio_service_applied_generation &&
	      adapter->radio_service_request_generation != adapter->radio_service_failed_generation)))
		esp_queue_control_work_locked(adapter, &adapter->radio_service_work);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	mutex_unlock(&esp_management_lock);
	esp_regulatory_replay(adapter);
	esp_adapter_info(adapter, "Transport recovery: existing session restored\n");
	return;

restart:
	gen = esp_mark_restart_locked(adapter);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	esp_dispatch_restart(adapter, gen);
	return;
unlock:
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
}

/*
 * Wi-Fi TX credits. Frames in transit to the firmware plus frames its Wi-Fi
 * driver still holds are kept below the window the firmware reports, by
 * stopping the network queues. When the radio stalls the backlog then waits
 * in the qdisc, not in the firmware where it would block the transport.
 */
static void esp_fc_set_queues(struct esp_adapter *adapter, bool stop)
{
	int i;

	/* Runs in the data paths, under fc_lock: priv[] is unpublished
	 * before a netdev is freed. */
	rcu_read_lock();
	for (i = 0; i < ESP_MAX_INTERFACE; i++) {
		struct esp_wifi_device *priv = rcu_dereference(adapter->priv[i]);

		if (!priv || !priv->ndev)
			continue;
		if (stop)
			netif_stop_queue(priv->ndev);
		else
			netif_wake_queue(priv->ndev);
	}
	rcu_read_unlock();
}

static inline u8 esp_fc_outstanding(struct esp_adapter *adapter)
{
	return (u8)(adapter->fc_tx_seq - adapter->fc_fw_seq) + adapter->fc_fw_out;
}

static void esp_fc_reset(struct esp_adapter *adapter)
{
	unsigned long flags;

	spin_lock_irqsave(&adapter->fc_lock, flags);
	adapter->fc_window = 0;
	adapter->fc_tx_seq = 0;
	adapter->fc_fw_seq = 0;
	adapter->fc_fw_out = 0;
	if (adapter->fc_blocked) {
		adapter->fc_blocked = false;
		esp_fc_set_queues(adapter, false);
	}
	spin_unlock_irqrestore(&adapter->fc_lock, flags);
}

static u8 esp_fc_next_seq(struct esp_adapter *adapter)
{
	unsigned long flags;
	u8 seq;

	spin_lock_irqsave(&adapter->fc_lock, flags);
	seq = ++adapter->fc_tx_seq;
	spin_unlock_irqrestore(&adapter->fc_lock, flags);
	return seq;
}

/* A numbered frame was queued to the transport. */
static void esp_fc_sent(struct esp_adapter *adapter)
{
	unsigned long flags;

	spin_lock_irqsave(&adapter->fc_lock, flags);
	if (adapter->fc_window && !adapter->fc_blocked &&
	    esp_fc_outstanding(adapter) >= adapter->fc_window) {
		adapter->fc_blocked = true;
		adapter->fc_block_count++;
		esp_fc_set_queues(adapter, true);
	}
	spin_unlock_irqrestore(&adapter->fc_lock, flags);
}

static void esp_fc_report(struct esp_adapter *adapter, u8 seq, u8 out, u8 window)
{
	unsigned long flags;

	spin_lock_irqsave(&adapter->fc_lock, flags);
	/* Never ahead of what was sent, never backwards. */
	if ((u8)(seq - adapter->fc_fw_seq) <= (u8)(adapter->fc_tx_seq - adapter->fc_fw_seq)) {
		adapter->fc_fw_seq = seq;
		adapter->fc_fw_out = out;
	}
	if (window && adapter->fc_window != window) {
		adapter->fc_window = window;
		esp_adapter_info(adapter, "Wi-Fi TX credit window: %u frames\n", window);
	}
	if (adapter->fc_blocked &&
	    esp_fc_outstanding(adapter) + max_t(u8, adapter->fc_window / 8, 1) <=
	    adapter->fc_window) {
		adapter->fc_blocked = false;
		esp_fc_set_queues(adapter, false);
	}
	spin_unlock_irqrestore(&adapter->fc_lock, flags);
}

static int process_tx_packet(struct sk_buff *skb)
{
	struct esp_wifi_device *priv = NULL;
	struct esp_skb_cb *cb = NULL;
	struct esp_payload_header *payload_header = NULL;
	struct sk_buff *new_skb = NULL;
	int ret = 0;
	u8 pad_len = 0, realloc_skb = 0;
	u16 len = 0;
	u16 total_len = 0;
	u8 *pos = NULL;
	bool is_eapol;
	bool inplace_unaligned;
	bool copy_csum;
	bool fc;

	/* Get the priv */
	cb = (struct esp_skb_cb *) skb->cb;
	priv = cb->priv;

	if (!priv) {
		dev_kfree_skb(skb);
		esp_info("No priv\n");
		return NETDEV_TX_OK;
	}
	if (!esp_data_session_ready(priv->adapter)) {
		priv->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (netif_queue_stopped((const struct net_device *) priv->ndev)) {
		esp_info("Netif queue stopped\n");
		return NETDEV_TX_BUSY;
	}

	if (READ_ONCE(priv->adapter->host_sleep)) {
		return NETDEV_TX_BUSY;
	}

	/*
	 * A backend with ESP_IF_TX_CAP_COPY_CSUM takes the paged
	 * CHECKSUM_PARTIAL skbs its netdev features let through, and fills the
	 * transport checksum while copying. Should the netdev outlive such a
	 * backend, finish the skb here as the stack would have.
	 */
	copy_csum = READ_ONCE(priv->adapter->tx_caps) & ESP_IF_TX_CAP_COPY_CSUM;
	if (unlikely(!copy_csum) &&
	    ((skb->ip_summed == CHECKSUM_PARTIAL && skb_checksum_help(skb)) ||
	     skb_linearize(skb))) {
		priv->stats.tx_errors++;
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}
	len = skb->len;
	is_eapol = (skb->protocol == htons(ETH_P_PAE));

	/* Create space for payload header */
	pad_len = sizeof(struct esp_payload_header);

	total_len = len + pad_len;

	/* Align buffer length */
	pad_len += (SKB_DATA_ADDR_ALIGNMENT - (total_len % SKB_DATA_ADDR_ALIGNMENT)) %
		SKB_DATA_ADDR_ALIGNMENT;

	if (skb_headroom(skb) < pad_len) {
		/* Headroom is not sufficient */
		realloc_skb = 1;
	}

	/*
	 * SDIO and USB DMA straight from skb->data, so it must be aligned.
	 * A backend that copies the frame (ESP_IF_TX_CAP_INPLACE_UNALIGNED)
	 * takes the header pushed in place at any alignment: only a nonlinear
	 * skb, or a head skb_cow_head() cannot make private and large enough,
	 * needs the copy. TCP clones pass without one (their header is nohdr).
	 */
	inplace_unaligned = READ_ONCE(priv->adapter->tx_caps) &
			    ESP_IF_TX_CAP_INPLACE_UNALIGNED;
	if (realloc_skb ||
	    (inplace_unaligned ?
	     ((skb_is_nonlinear(skb) && !copy_csum) ||
	      skb_cow_head(skb, pad_len)) :
	     !IS_ALIGNED((unsigned long) skb->data, SKB_DATA_ADDR_ALIGNMENT))) {
		/* Realloc SKB; the copy below drops the offload state. */
		if ((skb->ip_summed == CHECKSUM_PARTIAL &&
		     skb_checksum_help(skb)) || skb_linearize(skb)) {
			priv->stats.tx_errors++;
			dev_kfree_skb(skb);
			esp_err("Failed to linearize SKB");
			return NETDEV_TX_OK;
		}

		new_skb = esp_if_alloc_skb(priv->adapter, skb->len + pad_len);

		if (!new_skb) {
			esp_err("Failed to allocate SKB");
			priv->stats.tx_errors++;
			dev_kfree_skb(skb);
			return NETDEV_TX_OK;
		}

		pos = new_skb->data;
		pos += pad_len;

		/* Populate new SKB */
		skb_copy_from_linear_data(skb, pos, skb->len);
		skb_put(new_skb, skb->len + pad_len);
		new_skb->protocol = skb->protocol;
		((struct esp_skb_cb *)new_skb->cb)->priv = priv;

		/* Replace old SKB */
		dev_kfree_skb_any(skb);
		skb = new_skb;
	} else {
		/* Realloc is not needed, Make space for interface header */
		skb_push(skb, pad_len);
	}

	/* Set payload header */
	payload_header = (struct esp_payload_header *) skb->data;
	memset(payload_header, 0, pad_len);

	payload_header->if_type = priv->if_type;
	payload_header->if_num = priv->if_num;
	payload_header->len = esp_wire_cpu_to_le16(len);
	payload_header->offset = esp_wire_cpu_to_le16(pad_len);
	if (is_eapol)
		payload_header->packet_type = PACKET_TYPE_EAPOL;
	else
		payload_header->packet_type = PACKET_TYPE_DATA;

	fc = READ_ONCE(priv->adapter->ext_capabilities) & ESP_EXT_CAP_TX_CREDIT;
	if (fc && !priv->stop_data && (priv->port_open || is_eapol)) {
		payload_header->flags |= ESP_H2E_FLAG_TX_SEQ;
		payload_header->reserved1 = esp_fc_next_seq(priv->adapter);
	}

	/* A copying backend sums the frame while it copies it. */
	if ((priv->adapter->capabilities & ESP_CHECKSUM_ENABLED) && !copy_csum)
		payload_header->checksum = esp_wire_cpu_to_le16(compute_checksum(skb->data,
									   len + pad_len));

	if (!priv->stop_data && (priv->port_open || is_eapol)) {
		/* esp_send_packet() consumes skb on every return path. */
		ret = esp_send_packet(priv->adapter, skb);

		if (ret) {
			esp_verbose("Failed to send SKB");
			priv->stats.tx_errors++;
		} else {
			priv->stats.tx_packets++;
			priv->stats.tx_bytes += len;
		}
		if (fc)
			esp_fc_sent(priv->adapter);
	} else {
		dev_kfree_skb_any(skb);
		priv->stats.tx_dropped++;
	}

	return 0;
}

void esp_port_open(struct esp_wifi_device *priv)
{
	if (!priv)
		return;

	priv->port_open = 1;
	priv->stop_data = 0;
}

void esp_port_close(struct esp_wifi_device *priv)
{
	if (!priv)
		return;

	priv->port_open = 0;
}

static void print_capabilities(struct esp_adapter *adapter, u32 cap)
{
	esp_adapter_info(adapter, "Capabilities: 0x%x. Features supported are:\n", cap);
	if (cap & ESP_WLAN_SDIO_SUPPORT)
		esp_adapter_info(adapter, "\t * WLAN on SDIO\n");
	else if (cap & ESP_WLAN_SPI_SUPPORT)
		esp_adapter_info(adapter, "\t * WLAN on SPI\n");
	else if (cap & ESP_WLAN_USB_SUPPORT)
		esp_adapter_info(adapter, "\t * WLAN on USB\n");

	if (cap & ESP_WLAN_GCMP_SUPPORT)
		esp_adapter_info(adapter, "\t * GCMP\n");

	if ((cap & ESP_BT_UART_SUPPORT) ||
		    (cap & ESP_BT_SDIO_SUPPORT) ||
		    (cap & ESP_BT_SPI_SUPPORT) ||
		    (cap & ESP_BT_USB_SUPPORT)) {
		esp_adapter_info(adapter, "\t * BT/BLE\n");
		if (cap & ESP_BT_UART_SUPPORT)
			esp_adapter_info(adapter, "\t   - HCI over UART\n");
		if (cap & ESP_BT_SDIO_SUPPORT)
			esp_adapter_info(adapter, "\t   - HCI over SDIO\n");
		if (cap & ESP_BT_SPI_SUPPORT)
			esp_adapter_info(adapter, "\t   - HCI over SPI\n");
		if (cap & ESP_BT_USB_SUPPORT)
			esp_adapter_info(adapter, "\t   - HCI over USB\n");

		if ((cap & ESP_BLE_ONLY_SUPPORT) && (cap & ESP_BR_EDR_ONLY_SUPPORT))
			esp_adapter_info(adapter, "\t   - BT/BLE dual mode\n");
		else if (cap & ESP_BLE_ONLY_SUPPORT)
			esp_adapter_info(adapter, "\t   - BLE only\n");
		else if (cap & ESP_BR_EDR_ONLY_SUPPORT)
			esp_adapter_info(adapter, "\t   - BR EDR only\n");
		if (!IS_REACHABLE(CONFIG_BT))
			esp_adapter_info(adapter, "\t   - unused: this kernel has no Bluetooth support\n");
	}
}

static void print_ext_capabilities(struct esp_adapter *adapter, u32 cap)
{
	if (!cap)
		return;

	esp_adapter_info(adapter, "Extended capabilities: 0x%x. Features supported are:\n", cap);
	if (cap & ESP_EXT_CAP_RADIO_SERVICE_CTRL)
		esp_adapter_info(adapter, "\t * Runtime secondary-radio selection\n");
	if (cap & ESP_EXT_CAP_RCP)
		esp_adapter_info(adapter, "\t   - fixed-at-BOOT IEEE 802.15.4 RCP active\n");
	if (cap & ESP_EXT_CAP_RCP_AVAILABLE)
		esp_adapter_info(adapter, "\t   - IEEE 802.15.4 RCP available for runtime activation\n");
	if (cap & ESP_EXT_CAP_SCAN_IE)
		esp_adapter_info(adapter, "\t * Probe-request IEs for host scans\n");
}

static bool esp_bt_service_supported(struct esp_adapter *adapter)
{
	u32 capabilities;

	if (!IS_REACHABLE(CONFIG_BT) || !adapter)
		return false;

	capabilities = READ_ONCE(adapter->capabilities);
	switch (READ_ONCE(adapter->if_type)) {
	case ESP_IF_TYPE_SPI:
		return !!(capabilities & ESP_BT_SPI_SUPPORT);
	case ESP_IF_TYPE_SDIO:
		return !!(capabilities & ESP_BT_SDIO_SUPPORT);
	case ESP_IF_TYPE_USB:
		return !!(capabilities & ESP_BT_USB_SUPPORT);
	default:
		return false;
	}
}

static int init_bt(struct esp_adapter *adapter)
{
	if (esp_bt_service_supported(adapter)) {
		msleep(200);
		esp_adapter_info(adapter, "ESP Bluetooth init\n");
		return esp_init_bt(adapter);
	}
	return 0;
}

/* Reject only unsupported members of the requested service mask. */
static u8 esp_resolve_radio_services(struct esp_adapter *adapter, u8 desired)
{
	u8 supported = ESP_RADIO_SERVICE_NONE;
	u8 effective;

	if (esp_bt_service_supported(adapter))
		supported |= ESP_RADIO_SERVICE_BT;
	if (adapter->ext_capabilities & ESP_EXT_CAP_RCP_AVAILABLE)
		supported |= ESP_RADIO_SERVICE_IEEE802154;
	effective = desired & supported;

	if ((desired & ESP_RADIO_SERVICE_BT) &&
	    !(effective & ESP_RADIO_SERVICE_BT))
		esp_adapter_err(adapter, "Bluetooth requested but firmware has no HCI; continuing without BT\n");
	if ((desired & ESP_RADIO_SERVICE_IEEE802154) &&
	    !(effective & ESP_RADIO_SERVICE_IEEE802154))
		esp_adapter_err(adapter, "802.15.4 requested but firmware has no RCP; continuing without 802.15.4\n");
	if (effective != desired)
		esp_adapter_info(adapter, "Radio request %s reduced to supported subset %s\n",
			 esp_radio_service_name(desired),
			 esp_radio_service_name(effective));

	return effective;
}

static int esp_reconcile_radio_endpoints(struct esp_adapter *adapter, u8 active)
{
	int ret;

	if (active & ESP_RADIO_SERVICE_BT) {
		if (!adapter->hcidev) {
			ret = init_bt(adapter);
			if (ret) {
				esp_adapter_err(adapter, "Bluetooth host endpoint init failed: %d\n", ret);
				return ret;
			}
		}
	} else if (adapter->hcidev) {
		esp_deinit_bt(adapter);
	}

	if (active & ESP_RADIO_SERVICE_IEEE802154) {
		if (!adapter->rcp_session_nonce) {
			esp_adapter_err(adapter, "802.15.4 activation completed without an RCP session nonce\n");
			return -EPROTO;
		}
		ret = esp_init_rcp(adapter);
		if (ret) {
			esp_adapter_err(adapter, "RCP endpoint init failed: %d\n", ret);
			return ret;
		}
	} else {
		esp_deinit_rcp(adapter);
		adapter->rcp_session_nonce = 0;
	}
	return 0;
}

static void esp_radio_service_work(struct work_struct *work)
{
	struct esp_adapter *adapter =
		container_of(work, struct esp_adapter, radio_service_work);
	u8 desired;
	u8 effective;
	u8 latest;
	u64 request_generation;
	u32 generation;
	int ret;
	bool published;

again:
	published = false;
	generation = atomic_read(&adapter->fw_recovery_gen);
	if (!esp_data_session_ready(adapter) ||
	    READ_ONCE(adapter->fw_publication) == ESP_BOOT_WLAN)
		return;

	mutex_lock(&esp_management_lock);
	desired = adapter->radio_service_desired;
	request_generation = adapter->radio_service_request_generation;
	mutex_unlock(&esp_management_lock);

	if (!(adapter->ext_capabilities & ESP_EXT_CAP_RADIO_SERVICE_CTRL)) {
		if (desired != ESP_RADIO_SERVICE_NONE)
			esp_adapter_err(adapter, "Firmware does not support runtime radio-service selection\n");
		return;
	}

	effective = esp_resolve_radio_services(adapter, desired);
	ret = cmd_set_radio_service(adapter, effective);
	if (generation != atomic_read(&adapter->fw_recovery_gen) ||
	    !esp_data_session_ready(adapter))
		return;
	if (ret) {
		mutex_lock(&esp_management_lock);
		if (adapter->radio_service_request_generation == request_generation) {
			adapter->radio_service_failed_generation = request_generation;
			adapter->radio_service_last_error = ret;
		}
		mutex_unlock(&esp_management_lock);
		esp_adapter_err(adapter, "Failed to select radio services %s: %d\n",
			esp_radio_service_name(effective), ret);
		/* Initial radio publication belongs to this boot's recovery.
		 * Bound retries for service command failure rather than silently
		 * terminating a still-pending boot publication. */
		if (READ_ONCE(adapter->fw_publication) == ESP_BOOT_RADIO) {
			esp_restart_firmware(adapter);
			return;
		}
		goto check_latest;
	}

	if (adapter->radio_service_flags &
	    ESP_RADIO_SERVICE_F_RESTART_REQUIRED) {
		esp_adapter_info(adapter, "Radio service change %s -> %s requires firmware reincarnation\n",
			esp_radio_service_name(adapter->radio_service_active),
			esp_radio_service_name(effective));

		/*
		 * A requested removal crossed a backend lifetime boundary. Publish
		 * quarantine first, drain RX ownership, unpublish both stateful host
		 * endpoints, then restart and reapply the desired service mask.
		 */
		esp_schedule_fw_reset_recovery(adapter);
		if (adapter->if_rx_workqueue)
			flush_workqueue(adapter->if_rx_workqueue);
		esp_deinit_rcp(adapter);
		if (adapter->hcidev)
			esp_deinit_bt(adapter);
		esp_request_firmware_restart(adapter);
		return;
	}

	ret = esp_reconcile_radio_endpoints(adapter, READ_ONCE(adapter->radio_service_active));
	if (ret) {
		esp_restart_firmware(adapter);
		return;
	}
	/* Radio command succeeded and both requested host endpoints now
	 * exist (or have been intentionally removed). No reboot is pending. */
	published = true;

check_latest:
	/*
	 * schedule_work() coalesces writes while this work item is executing.
	 * Re-read the desired mask before returning so rapid userspace writes
	 * converge on the newest request instead of losing the last transition.
	 */
	mutex_lock(&esp_management_lock);
	latest = adapter->radio_service_desired;
	/* Coalesced same-mask writes still advance the requested generation. */
	if (latest != desired ||
	    adapter->radio_service_request_generation != request_generation) {
		mutex_unlock(&esp_management_lock);
		goto again;
	}
	if (published) {
		adapter->radio_service_applied_generation = request_generation;
		adapter->radio_service_failed_generation = 0;
		adapter->radio_service_last_error = 0;
	}
	mutex_unlock(&esp_management_lock);
	/* A boot-time radio outcome is settled either by successful secondary
	 * publication or by explicit rejection of an unsupported optional
	 * service. Both keep the already-published WLAN usable and may release
	 * its reset budget. Actual service command/endpoint failures and
	 * restart-required transitions do not reach this point. */
	if (published)
		esp_finish_reconstruction(adapter, generation, ESP_BOOT_RADIO);
}

static int check_esp_version(struct esp_adapter *adapter, const struct fw_version *ver,
			     bool publish)
{
	char version[ESP_VERSION_BUFFER_SIZE] = { 0 };
	unsigned long flags;

	snprintf(version, sizeof(version), "%.*s-%u.%u.%u.%u.%u",
		 (int)sizeof(ver->project_name), ver->project_name,
		 ver->major1, ver->major2, ver->minor,
		 ver->revision_patch_1, ver->revision_patch_2);

	/* Observed version is diagnostic only; an incompatible image must
	 * never publish capabilities or endpoints. */
	if (publish) {
		spin_lock_irqsave(&adapter->firmware_version_lock, flags);
		memcpy(adapter->firmware_version, version, sizeof(version));
		spin_unlock_irqrestore(&adapter->firmware_version_lock, flags);
	}

	/* Host and firmware must come from the same release, as on master. */
	if (strcmp(RELEASE_VERSION, version) != 0) {
		esp_adapter_err(adapter, "Firmware version: %s, Host version: %s\n",
			version, RELEASE_VERSION);
		esp_adapter_err(adapter, "Incompatible ESP Host-firmware release detected, Please use correct ESP-Hosted branch/compatible release\n");
		return -1;
	}
	if (!publish)
		return 0;
	esp_adapter_info(adapter, "ESP-Hosted Version: %s\n", version);
	return 0;
}

static void print_reset_reason(struct esp_adapter *adapter, uint32_t reason)
{
	switch (reason)
	{
		case 1: esp_adapter_info(adapter, "POWERON_RESET\n"); break;
		case 3: esp_adapter_info(adapter, "SW_RESET\n"); break;
		case 4: esp_adapter_info(adapter, "OWDT_RESET\n"); break;
		case 5: esp_adapter_info(adapter, "DEEPSLEEP_RESET\n"); break;
		case 6: esp_adapter_info(adapter, "SDIO_RESET\n"); break;
		case 7: esp_adapter_info(adapter, "TG0WDT_SYS_RESET\n"); break;
		case 8: esp_adapter_info(adapter, "TG1WDT_SYS_RESET\n"); break;
		case 9: esp_adapter_info(adapter, "RTCWDT_SYS_RESET\n"); break;
		case 10: esp_adapter_info(adapter, "INTRUSION_RESET\n"); break;
		case 11: esp_adapter_info(adapter, "TGWDT_CPU_RESET\n"); break;
		case 12: esp_adapter_info(adapter, "SW_CPU_RESET\n"); break;
		case 13: esp_adapter_info(adapter, "RTCWDT_CPU_RESET\n"); break;
		case 14: esp_adapter_info(adapter, "EXT_CPU_RESET\n"); break;
		case 15: esp_adapter_info(adapter, "RTCWDT_BROWN_OUT_RESET\n"); break;
		case 16: esp_adapter_info(adapter, "RTCWDT_RTC_RESET\n"); break;
		default: esp_adapter_info(adapter, "Unknown[%u]\n", reason); break;
	}
}

static int process_fw_data(struct esp_adapter *adapter, struct fw_data *fw_p)
{
	esp_adapter_info(adapter, "ESP chipset's last reset cause:\n");
	print_reset_reason(adapter, esp_wire_le32_to_cpu(fw_p->last_reset_reason));

	return check_esp_version(adapter, &fw_p->version, true);
}

/* Validate immutable transport policy and release before invalidating a
 * healthy session. esp_validate_chipset() publishes the ID only later. */
static int esp_validate_boot_candidate(struct esp_adapter *adapter,
				       const struct esp_boot_metadata *meta)
{
	if (!adapter->if_ops || meta->boot_chipset >= 64 ||
	    !(adapter->if_ops->chipset_mask & BIT_ULL(meta->boot_chipset))) {
		esp_adapter_err(adapter, "Unsupported BOOT chipset %u\n", meta->boot_chipset);
		return -EPROTO;
	}
	return check_esp_version(adapter, &meta->fw_data.version, false);
}

/* Nonce history survives failed publication: that incarnation cannot
 * subsequently satisfy a reset. It is scoped to this physical binding. */
static bool esp_boot_duplicate_locked(struct esp_adapter *adapter, u64 nonce)
{
	bool allow_current = adapter->boot_replay_expected &&
		adapter->boot_replay_generation == atomic_read(&adapter->fw_recovery_gen) &&
		esp_boot_live_replay_allowed_locked(adapter);

	return esp_boot_nonce_duplicate(adapter->boot_nonce_history,
					ARRAY_SIZE(adapter->boot_nonce_history), nonce,
					adapter->boot_current_nonce, allow_current);
}

/* A stale BOOT must not clear the restart intent of a newer recovery. */
static bool esp_admit_boot(struct esp_adapter *adapter, u32 epoch, u32 *generation,
			   const struct esp_boot_metadata *meta, bool *reinitializing)
{
	unsigned long flags;
	bool admitted;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	admitted = esp_boot_reset_epoch_current_locked(adapter, epoch) &&
		   !esp_boot_duplicate_locked(adapter, meta->boot_nonce);
	if (admitted) {
		*generation = atomic_read(&adapter->fw_recovery_gen);
		adapter->boot_replay_expected = false;
		adapter->fw_live_recovery_deadline = 0;
		adapter->boot_current_nonce = meta->boot_nonce;
		adapter->boot_current_epoch = epoch;
		esp_boot_release_nonce_locked(adapter, meta->boot_nonce);
		esp_boot_remember_nonce_locked(adapter, meta->boot_nonce);
		*reinitializing = test_bit(ESP_INIT_DONE, &adapter->state_flags) ||
			test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) ||
			test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags);
		if (*reinitializing) {
			set_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags);
			set_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
		}
		clear_bit(ESP_INIT_DONE, &adapter->state_flags);
		clear_bit(ESP_FW_RESTART_NEEDED, &adapter->state_flags);
		/* Fence old host commands on reconstruction, including an explicitly
		 * requested replay of the current firmware incarnation. */
		atomic_inc(&adapter->cmd_incarnation);
		WRITE_ONCE(adapter->fw_publication, ESP_BOOT_PREPARE);
		esp_recovery_drop_tx_locked(adapter);
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return admitted;
}

static bool esp_begin_reconstruction(struct esp_adapter *adapter, u32 generation)
{
	unsigned long flags;
	bool admitted = false;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (esp_boot_generation_current_locked(adapter, generation) &&
	    adapter->fw_publication == ESP_BOOT_PREPARE) {
		WRITE_ONCE(adapter->fw_publication, ESP_BOOT_RECONSTRUCT);
		adapter->fw_reconstruct_gen = generation;
		atomic_set(&adapter->state, ESP_CONTEXT_READY);
		admitted = true;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return admitted;
}

static void esp_wait_ota_boot(struct esp_adapter *adapter, u32 generation)
{
	unsigned long flags;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	/* OTA ends this reconstruction either way; an exhausted adapter must
	 * not stay in RECONSTRUCT, which admits TX and blocks manual reset. */
	WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);
	if (esp_recovery_allowed(adapter)) {
		if (esp_boot_generation_current_locked(adapter, generation))
			esp_schedule_recovery_locked(adapter, ESP_OTA_RECOVERY_DELAY_MS,
						     true, true);
		else
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false);
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
}

static bool esp_commit_reconstruction(struct esp_adapter *adapter, u32 generation)
{
	unsigned long flags;
	bool committed = false;

	if (!adapter)
		return false;

	/* Join the watchdog without holding its recovery lock. */
	cancel_delayed_work_sync(&adapter->fw_recovery_work);

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (generation != adapter->fw_reconstruct_gen ||
	    !esp_boot_generation_current_locked(adapter, generation) ||
	    adapter->fw_publication != ESP_BOOT_RECONSTRUCT) {
		WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);
		clear_bit(ESP_INIT_DONE, &adapter->state_flags);
		esp_recovery_drop_tx_locked(adapter);
		if (esp_recovery_allowed(adapter))
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, true);
	} else {
		WRITE_ONCE(adapter->fw_publication, ESP_BOOT_WLAN);
		set_bit(ESP_INIT_DONE, &adapter->state_flags);
		esp_clear_recovery_request_locked(adapter);
		atomic_set(&adapter->state, ESP_CONTEXT_READY);
		if (adapter->fw_boot_deadline)
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_WATCHDOG_MS, false);
		committed = true;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);

	if (!committed)
		esp_adapter_info(adapter,
			"Recovery request superseded reconstruction before publication\n");
	return committed;
}

static bool esp_publication_current_locked(struct esp_adapter *adapter, u32 generation)
{
	return generation == adapter->fw_reconstruct_gen &&
		esp_boot_generation_current_locked(adapter, generation) &&
		esp_data_session_ready(adapter);
}

static bool esp_reconstruction_publication_current(struct esp_adapter *adapter,
						   u32 generation)
{
	unsigned long flags;
	bool admitted;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	admitted = esp_publication_current_locked(adapter, generation);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return admitted;
}

static void esp_abort_reconstruction_publication(struct esp_adapter *adapter,
						 bool discard_card)
{
	unsigned long flags;
	u32 generation = 0;
	bool dispatch = false;
	int ret = 0;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_recovery_bound(adapter)) {
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return; /* Physical removal owns teardown. */
	}
	clear_bit(ESP_INIT_DONE, &adapter->state_flags);
	WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);
	if (discard_card)
		set_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
	esp_recovery_drop_tx_locked(adapter);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);

	if (discard_card) {
		test_raw_tp_cleanup(adapter);
		/* Drain backend references before releasing provisional endpoints. */
		if (adapter->if_ops && adapter->if_ops->quiesce_for_fw_reset)
			ret = adapter->if_ops->quiesce_for_fw_reset(adapter);
		if (!ret)
			esp_remove_card(adapter, false);
		else
			esp_adapter_warn(adapter, "BOOT abort: transport quiesce failed: %d\n", ret);
	}

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (esp_recovery_bound(adapter))
		clear_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
	if (esp_recovery_allowed(adapter)) {
		/* Without published endpoints, live resync cannot restore the
		 * previous session. Promote it to firmware recovery, but retain
		 * a newer reset episode and its active deadline.
		 */
		if (!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))
			esp_retry_boot_locked(adapter);
		else
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false);
		generation = esp_mark_restart_locked(adapter);
		dispatch = esp_restart_pending_locked(adapter);
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	if (dispatch)
		esp_dispatch_restart(adapter, generation);
}

/* Do not commit the reboot budget on a syntactically correct boot TLV:
 * wlan and secondary endpoints can still fail after INIT_DONE is set. */
static bool esp_finish_reconstruction(struct esp_adapter *adapter,
				      u32 generation, enum esp_boot_publication phase)
{
	unsigned long flags;
	bool success;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	success = esp_publication_current_locked(adapter, generation) &&
		  adapter->fw_publication == phase;
	if (success) {
		WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);
		adapter->fw_boot_reset_attempts = 0;
		adapter->fw_boot_deadline = 0;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return success;
}

/* Publish radio-init ownership and enqueue as one generation-checked step. */
static bool esp_start_initial_radio(struct esp_adapter *adapter, u32 generation)
{
	unsigned long flags;
	bool admitted;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	admitted = esp_publication_current_locked(adapter, generation) &&
		   adapter->fw_publication == ESP_BOOT_WLAN;
	if (admitted) {
		WRITE_ONCE(adapter->fw_publication, ESP_BOOT_RADIO);
		esp_queue_control_work_locked(adapter, &adapter->radio_service_work);
		esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_WATCHDOG_MS, true);
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	return admitted;
}

/* Both the early RCP classifier and full BOOT parser use the same bounds. */
static void esp_clear_boot_metadata(struct esp_adapter *adapter)
{
	WRITE_ONCE(adapter->capabilities, 0);
	WRITE_ONCE(adapter->ext_capabilities, 0);
	esp_fc_reset(adapter);
	WRITE_ONCE(adapter->rcp_session_nonce, 0);
	WRITE_ONCE(adapter->radio_service_active, ESP_RADIO_SERVICE_NONE);
	WRITE_ONCE(adapter->radio_service_flags, 0);
	WRITE_ONCE(adapter->chipset, ESP_FIRMWARE_CHIP_UNRECOGNIZED);
	WRITE_ONCE(adapter->tx_aggr_size, 0);
}

static int process_event_esp_bootup(struct esp_adapter *adapter, u8 *evt_buf, u8 len,
				    u32 epoch)
{
	struct esp_boot_metadata meta = { 0 };
	u32 generation;
	bool reinitializing = false;
	unsigned long flags;
	int ret;

	if (!adapter || !evt_buf)
		return -1;
	if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return -ESHUTDOWN;
	/* Exhaustion is an explicit terminal commit. A delayed BOOT from the
	 * exhausted incarnation must not silently revive the session. An operator
	 * reset or a fresh physical binding clears this flag before a new BOOT. */
	if (test_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags)) {
		esp_adapter_warn(adapter,
			"Discarding BOOT after terminal recovery exhaustion\n");
		return -EHOSTDOWN;
	}

	/* RX stamps reset intent, not transport resyncs. Capture the current
	 * publication generation only at admission under the recovery lock. */
	ret = esp_parse_boot_metadata(adapter, evt_buf, len, &meta);
	if (ret)
		return ret;
	ret = esp_validate_boot_candidate(adapter, &meta);
	if (ret)
		return ret;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (!esp_boot_reset_epoch_current_locked(adapter, epoch))
		ret = -EAGAIN;
	else if (esp_boot_duplicate_locked(adapter, meta.boot_nonce)) {
		esp_boot_release_nonce_locked(adapter, meta.boot_nonce);
		ret = -EALREADY;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	if (ret)
		return ret; /* Do not touch the watchdog for rejected events. */

	cancel_delayed_work_sync(&adapter->fw_recovery_work);

	if (len >= 64) {
		esp_adapter_info(adapter, "ESP init event len looks unexpected: %u (>=64)\n", len);
		esp_adapter_info(adapter, "This may indicate a transport-layer timing mismatch\n");
	}

	if (!esp_admit_boot(adapter, epoch, &generation, &meta, &reinitializing)) {
		/* Cancellation may have joined a newer recovery. Preserve its
		 * watchdog without creating recovery for a healthy session. */
		spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
		if (esp_recovery_allowed(adapter) &&
		    (test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) ||
		     test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) ||
		     adapter->fw_boot_deadline))
			esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false);
		if (epoch == adapter->boot_reset_epoch)
			esp_boot_release_nonce_locked(adapter, meta.boot_nonce);
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return -EAGAIN;
	}

	if (reinitializing) {
		esp_cmd_abort_waiters(adapter);
		/* Queued BOOTs retain their RX generation. Do not discard a later
		 * valid incarnation just because this one is reconstructing. */
		test_raw_tp_cleanup(adapter);
		if (adapter->if_ops && adapter->if_ops->quiesce_for_fw_reset) {
			ret = adapter->if_ops->quiesce_for_fw_reset(adapter);
			if (ret)
				goto fail;
		}
		ret = esp_remove_card(adapter, false);
		if (ret)
			goto fail;
		if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
		    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
			return -ESHUTDOWN;
	}

	/* Boot metadata belongs to exactly one firmware incarnation. Never let a
	 * missing/malformed TLV inherit transport/checksum/chip state from the
	 * previous boot. */
	esp_regulatory_on_boot(adapter);
	/* Keep the last accepted immutable identity reserved while this BOOT is
	 * parsed. The replacement (or absence for older firmware) is published
	 * only after the entire BOOT record passes validation. */
	esp_clear_boot_metadata(adapter);

	ret = esp_validate_chipset(adapter, meta.boot_chipset);
	if (ret)
		goto fail;
	ret = process_fw_data(adapter, &meta.fw_data);
	if (ret)
		goto fail;

	/* Commit parsed transport/session metadata only after validation. */
	esp_fc_reset(adapter);
	adapter->capabilities = meta.capabilities;
	adapter->ext_capabilities = meta.ext_capabilities;
	adapter->rcp_session_nonce = meta.rcp_nonce;
	adapter->tx_aggr_size = meta.tx_aggr_size;
	if (meta.tx_aggr_size)
		esp_adapter_info(adapter, "Slave RX Buffer Size configured dynamically: %u bytes\n",
				 meta.tx_aggr_size);
	if (adapter->if_ops && adapter->if_ops->boot_committed)
		adapter->if_ops->boot_committed(adapter);

	/* Apply optional backend clock/lane negotiation after validation. */
	ret = esp_adjust_transport_clock(adapter, meta.boot_spi_clk);
	if (ret)
		goto fail;

	if (reinitializing && adapter->if_ops &&
	    adapter->if_ops->reinit_after_fw_reset) {
		ret = adapter->if_ops->reinit_after_fw_reset(adapter);
		if (ret)
			goto fail;
	}

	ret = esp_publish_base_mac_identity(adapter, meta.parsed_base_mac,
					    meta.parsed_base_mac_count, !!(meta.seen & BIT(ESP_BOOTUP_BASE_MAC_INFO)));
	if (ret == -EEXIST) {
		unsigned long flags;

		/*
		 * Two Linux bindings that advertise overlapping immutable MAC ranges
		 * represent the same physical ESP session. The second binding must
		 * fail closed on the host only: resetting it would reset the shared
		 * chip underneath the already-valid owner.
		 */
		esp_adapter_err(adapter,
			"Duplicate physical ESP identity; quarantining this binding without firmware reset\n");
		spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
		set_bit(ESP_DUPLICATE_IDENTITY, &adapter->state_flags);
		set_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);
		atomic_inc(&adapter->fw_recovery_gen);
		atomic_inc(&adapter->cmd_incarnation);
		set_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags);
		set_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
		clear_bit(ESP_INIT_DONE, &adapter->state_flags);
		esp_clear_recovery_request_locked(adapter);
		WRITE_ONCE(adapter->fw_publication, ESP_BOOT_IDLE);
		adapter->fw_boot_deadline = 0;
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		WRITE_ONCE(adapter->management_ready, false);
		atomic_set(&adapter->state, ESP_CONTEXT_DISABLED);

		/*
		 * Make this terminal binding unreachable before touching physical
		 * transport state. mark_transport_removing() also drains a reset or
		 * other low-rate backend operation that was admitted just before the
		 * duplicate identity became visible.
		 */
		esp_mark_transport_removing(adapter);
		cancel_delayed_work_sync(&adapter->fw_recovery_work);
		if (adapter->if_ops && adapter->if_ops->quiesce_for_fw_reset) {
			int quiesce_ret =
				adapter->if_ops->quiesce_for_fw_reset(adapter);

			if (quiesce_ret)
				esp_adapter_warn(adapter,
					"Duplicate binding transport quiesce failed: %d\n",
					quiesce_ret);
		}
		/*
		 * A quarantined binding is not a usable device. Retire it from the
		 * live count so compatibility controls neither report EBUSY for
		 * the sole real owner nor target this dead binding once the owner
		 * goes away. Registry membership remains until physical removal.
		 */
		mutex_lock(&esp_management_lock);
		esp_binding_deactivate_locked(adapter);
		mutex_unlock(&esp_management_lock);
		return ret;
	}
	if (ret)
		goto fail;

	if (!esp_begin_reconstruction(adapter, generation)) {
		ret = -EAGAIN;
		goto fail;
	}
	/* Quiesce may have masked an IRQ while BOOT reconstruction owned RX.
	 * Poll after opening command transport so already-published data can
	 * drain without requiring a new edge from a full device FIFO. */
	if (reinitializing && adapter->if_type == ESP_IF_TYPE_SDIO)
		esp_process_new_packet_intr(adapter);

	/*
	 * All WLAN netdevs have been removed during reconstruction. Replace
	 * the registered wiphy if firmware changed its advertised capabilities
	 * or identity; otherwise preserve the existing monitor fast path.
	 */
	if (adapter->wiphy && !esp_cfg80211_wiphy_matches(adapter)) {
		esp_adapter_warn(adapter, "Firmware wiphy-visible identity/capabilities changed; recreating wiphy\n");
		ret = esp_remove_wiphy(adapter);
		if (ret)
			goto fail;
	}

	ret = esp_add_card(adapter);
	if (ret) {
		esp_adapter_err(adapter, "network interface init failed\n");
		goto fail;
	}

	{
		/* A privileged per-device write may race BOOT; atomically transfer
		 * the queued image path to exactly one reconstruction callback. */
		char *path = xchg(&adapter->ota_path, NULL);

		if (path) {
			esp_adapter_info(adapter, "OTA update requested: bin(%s)\n", path);
			ret = esp_start_ota(adapter, path);
			kfree(path);
			if (ret) {
				esp_adapter_err(adapter, "OTA update failed: %d\n", ret);
				/* A submitted OTA timeout publishes reset quarantine.
				 * Do not commit this same firmware incarnation. */
				if (test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))
					goto fail_after_commit;
			} else {
				esp_wait_ota_boot(adapter, generation);
				return 0;
			}
		}
	}

	if (READ_ONCE(adapter->raw_tp_mode) != 0) {
#if TEST_RAW_TP
		/* Firmware setup is a constituent of reconstruction. The host
		 * producer/timer is published only after reconstruction succeeds. */
		ret = cmd_init_raw_tp_task_timer(adapter);
		if (ret)
			goto fail_after_commit;
#else
		esp_adapter_err(adapter, "RAW TP mode selected but not enabled\n");
		ret = -1;
		goto fail_after_commit;
#endif
	}

	if (!esp_commit_reconstruction(adapter, generation)) {
		/*
		 * A newer recovery request won the generation race. Tear down only
		 * host-side provisional state from this reconstruction; do not send
		 * DEINIT to firmware and do not request another reset. The already
		 * pending newer recovery episode owns the next attempt.
		 */
		esp_abort_reconstruction_publication(adapter, true);
		return -EAGAIN;
	}
	/* Publish WLAN first, then converge secondary-radio policy. */
	if (!esp_reconstruction_publication_current(adapter, generation)) {
		esp_adapter_info(adapter,
			"Recovery request superseded reconstruction before network publication\n");
		esp_abort_reconstruction_publication(adapter, true);
		return -EAGAIN;
	}
	ret = esp_publish_network_ifaces(adapter);
	if (ret) {
		esp_adapter_err(adapter, "network interface publish failed\n");
		goto fail_after_commit;
	}
	/* register_netdevice() may overlap a fresh recovery request. Do not leave
	 * this generation visible if it lost ownership while registration slept. */
	if (!esp_reconstruction_publication_current(adapter, generation)) {
		esp_adapter_info(adapter,
			"Recovery request superseded reconstruction during network publication\n");
		esp_abort_reconstruction_publication(adapter, true);
		return -EAGAIN;
	}
	/* A notifier during wiphy_register() was stored, not discarded. */
	esp_regulatory_replay(adapter);

	/* Reapply capture policy only after per-adapter WLAN publication. */
	ret = esp_cfg80211_restore_monitor(adapter);
	if (ret) {
		esp_adapter_err(adapter, "monitor interface restore failed: %d\n", ret);
		goto fail_after_commit;
	}

#if TEST_RAW_TP
	{
		u32 mode = READ_ONCE(adapter->raw_tp_mode);

		/* E2H was armed before the firmware start command. H2E-only
		 * starts here; combined mode only adds the H2E producer so the
		 * E2H receiver's first-packet accounting is preserved. */
		if (mode == ESP_TEST_RAW_TP_HOST_TO_ESP) {
			ret = process_test_capabilities(adapter, mode);
			if (ret)
				goto fail_after_commit;
		} else if (mode == (ESP_TEST_RAW_TP_HOST_TO_ESP |
				    ESP_TEST_RAW_TP_ESP_TO_HOST)) {
			ret = esp_raw_tp_enable_h2e_tx(adapter);
			if (ret) {
				esp_adapter_err(adapter, "Failed to start bidirectional H2E producer: %d\n", ret);
				goto fail_after_commit;
			}
		}
	}
#endif
	print_capabilities(adapter, adapter->capabilities);
	print_ext_capabilities(adapter, adapter->ext_capabilities);

	if (adapter->ext_capabilities & ESP_EXT_CAP_RADIO_SERVICE_CTRL) {
		/* Network publish alone is not the end of reconstruction. Hold the
		 * reset budget until radio_service_work actually instantiates the
		 * configured BT/RCP endpoints, with no pending service reboot. */
		if (!esp_start_initial_radio(adapter, generation)) {
			esp_abort_reconstruction_publication(adapter, true);
			return -EAGAIN;
		}
	} else {
		u8 fixed_active = ESP_RADIO_SERVICE_NONE;

		/* Firmware without runtime service selection has a fixed-at-BOOT
		 * secondary-radio set. Publish the services that are actually active
		 * instead of exposing an ambiguous "legacy" state to userspace. */
		if (adapter->ext_capabilities & ESP_EXT_CAP_RCP) {
			ret = esp_init_rcp(adapter);
			if (ret) {
				esp_adapter_err(adapter, "Fixed-at-BOOT RCP endpoint init failed: %d\n", ret);
				goto fail_after_commit;
			}
			fixed_active |= ESP_RADIO_SERVICE_IEEE802154;
		}
		ret = init_bt(adapter);
		if (ret) {
			esp_adapter_err(adapter, "Fixed-at-BOOT Bluetooth init failed: %d\n", ret);
			goto fail_after_commit;
		}
		if (adapter->hcidev)
			fixed_active |= ESP_RADIO_SERVICE_BT;
		WRITE_ONCE(adapter->radio_service_active, fixed_active);
		if (READ_ONCE(adapter->radio_service_desired) != ESP_RADIO_SERVICE_NONE)
			esp_adapter_info(adapter,
				"Runtime radio-service policy is unsupported; firmware-fixed active services=%s\n",
				esp_radio_service_name(fixed_active));
		if (!esp_finish_reconstruction(adapter, generation, ESP_BOOT_WLAN)) {
			esp_abort_reconstruction_publication(adapter, true);
			return -EAGAIN;
		}
	}
	return 0;

fail_after_commit:
	esp_abort_reconstruction_publication(adapter, true);
	return ret < 0 ? ret : -1;
fail:
	esp_abort_reconstruction_publication(adapter, false);
	return ret < 0 ? ret : -1;
}

static int esp_open(struct net_device *ndev)
{
	struct esp_wifi_device *priv = netdev_priv(ndev);

	if (!priv || !esp_data_session_ready(priv->adapter))
		return -EBUSY;

	if (!test_bit(ESP_INTERFACE_INITIALIZED, &priv->priv_flags)) {
		if (cmd_init_interface(priv) != 0)
			return -EINVAL;
		set_bit(ESP_INTERFACE_INITIALIZED, &priv->priv_flags);
	}

	/* Taking the interface down does not clear a paused queue. */
	netif_start_queue(ndev);
	return 0;
}

static int esp_stop(struct net_device *ndev)
{
	struct esp_wifi_device *priv = netdev_priv(ndev);

	if (!priv)
		return 0;

	esp_mark_scan_done_and_disconnect(priv, false);
	esp_mlme_timeout_clear_waits(priv);
	esp_cancel_csa(priv);
	esp_port_close(priv);
	priv->stop_data = 1;
	if (test_bit(ESP_INTERFACE_INITIALIZED, &priv->priv_flags)) {
		/* Firmware DEINIT removes the STA/AP role even when mon0 is active.
		 * The firmware restarts Wi-Fi in monitor-only mode and restores
		 * capture without tearing down the monitor netdev. */
		/* Do not issue stale firmware control commands after transport
		 * removal or module unload has begun. */
		if (!test_bit(ESP_SKIP_FW_DEINIT, &priv->adapter->state_flags) &&
		    !test_bit(ESP_TRANSPORT_REMOVING, &priv->adapter->state_flags) &&
		    !test_bit(ESP_DRIVER_UNLOADING, &priv->adapter->state_flags)) {
			esp_info("Deinitializing interface %s on ESP side\n", ndev->name);
			if (cmd_deinit_interface(priv) != 0) {
				esp_err("Failed to deinit interface");
				return 0;
			}
		}
		clear_bit(ESP_INTERFACE_INITIALIZED, &priv->priv_flags);
	}
	return 0;
}

static struct net_device_stats *esp_get_stats(struct net_device *ndev)
{
	struct esp_wifi_device *priv = netdev_priv(ndev);

	if (!priv)
		return NULL;

	return &priv->stats;
}

static int esp_set_mac_address(struct net_device *ndev, void *data)
{
	struct esp_wifi_device *priv = netdev_priv(ndev);
	struct sockaddr *sa = (struct sockaddr *)data;
	struct esp_wifi_device *other;
	int ret, i;

	if (!priv || !priv->adapter)
		return -EINVAL;

	/* A new MAC restarts the interface in the library: accept it only while the netdev is down. */
	if (netif_running(ndev)) {
		esp_adapter_info(priv->adapter, "MAC change refused: %s is up\n", ndev->name);
		return -EBUSY;
	}

	/* The firmware exchanges the addresses of its two roles if one asks for the
	 * other's. That is for a netdev which changes its type, not for two netdevs. */
	for (i = 0; i < ESP_MAX_INTERFACE; i++) {
		other = esp_priv_slot_locked(priv->adapter, i);
		if (other && other != priv && other->ndev &&
		    ether_addr_equal(other->ndev->dev_addr, sa->sa_data))
			return -EADDRINUSE;
	}

	esp_adapter_info(priv->adapter, "Setting MAC address to " MACSTR "\n",
			 MAC2STR(sa->sa_data));
	ret = cmd_set_mac(priv, sa->sa_data);
	if (ret == 0)
		ETH_HW_ADDR_SET(ndev, priv->mac_address);
	return ret;
}

static void esp_set_rx_mode(struct net_device *ndev)
{
	struct esp_wifi_device *priv = netdev_priv(ndev);
	struct esp_adapter *adapter = priv ? priv->adapter : NULL;

	if (adapter)
		esp_queue_control_work(adapter, &adapter->mac_filter_work);
}

static int esp_hard_start_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct esp_wifi_device *priv = NULL;
	struct esp_skb_cb *cb = NULL;
	bool is_eapol;

	if (!skb || !ndev)
		return NETDEV_TX_OK;

	priv = netdev_priv(ndev);
	if (!priv) {
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}

	is_eapol = (skb->protocol == htons(ETH_P_PAE));
	if (!priv->port_open && !is_eapol) {
		priv->stats.tx_dropped++;
		esp_verbose("Port not yet open\n");
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}

	if (!skb->len || (skb->len > ETH_FRAME_LEN)) {
		esp_err("Bad len %d\n", skb->len);
		priv->stats.tx_dropped++;
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}

	cb = (struct esp_skb_cb *) skb->cb;
	cb->priv = priv;

	return process_tx_packet(skb);
}

static bool esp_rx_gro_capable(const struct esp_adapter *adapter)
{
	const struct esp_if_ops *ops = adapter ? READ_ONCE(adapter->if_ops) : NULL;

	return IS_ENABLED(CONFIG_GRO_CELLS) && ops &&
	       (ops->features & ESP_IF_F_RX_GRO);
}

/* Registered netdevs: unregister_netdev() calls this before free_netdev(). */
static void esp_ndo_uninit(struct net_device *ndev)
{
	struct esp_wifi_device *priv = netdev_priv(ndev);

	esp_rx_gro_destroy(priv);
}

static const struct net_device_ops esp_netdev_ops = {
	.ndo_uninit = esp_ndo_uninit,
	.ndo_open = esp_open,
	.ndo_stop = esp_stop,
	.ndo_start_xmit = esp_hard_start_xmit,
	.ndo_set_mac_address = esp_set_mac_address,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_get_stats = esp_get_stats,
	.ndo_set_rx_mode = esp_set_rx_mode,
};

void esp_init_priv(struct net_device *ndev)
{
	struct esp_wifi_device *priv = netdev_priv(ndev);

	/* Before registration; gro_cells_destroy() is a no-op without cells. */
	if (esp_rx_gro_capable(priv->adapter) && !priv->gro.cells &&
	    esp_rx_gro_init(priv, ndev))
		netdev_warn(ndev, "GRO cells unavailable; using netif_rx\n");
	ndev->netdev_ops = &esp_netdev_ops;
	ndev->needed_headroom = roundup(sizeof(struct esp_payload_header) +
			INTERFACE_HEADER_PADDING, 4);
	/* The backend's copy checksums, and walks page fragments: GSO then
	 * segments by reference instead of copying and summing each segment. */
	if (READ_ONCE(priv->adapter->tx_caps) & ESP_IF_TX_CAP_COPY_CSUM) {
		ndev->hw_features |= ESP_NETIF_F_COPY_CSUM;
		ndev->features |= ESP_NETIF_F_COPY_CSUM;
	}
}

static int esp_add_network_ifaces(struct esp_adapter *adapter)
{
	struct wireless_dev *wdev = NULL;
	enum nl80211_iftype type;
	unsigned char name_type;
	const char *name;
	int restored = 0;
	int i;

	if (!adapter) {
		esp_info("adapter not yet init\n");
		return -EINVAL;
	}

	rtnl_lock();
	/* After a firmware restart, recreate the netdevs that were there (same
	 * names and roles) so hostapd can be started on the SoftAP netdev again.
	 * Otherwise only wlan0 (station role) exists by default; an AP netdev is
	 * created on demand or wlan0 is converted. One STA and one AP at a time. */
	for (i = 0; i < ESP_MAX_INTERFACE; i++) {
		if (!adapter->saved_ifaces[i].used)
			continue;
		adapter->saved_ifaces[i].used = false;
		type = adapter->saved_ifaces[i].if_type == ESP_AP_IF ?
		       NL80211_IFTYPE_AP : NL80211_IFTYPE_STATION;
		/* The netdevs are registered later, by esp_publish_network_ifaces(),
		 * where a taken name would fail the whole restart. If another
		 * netdev took the saved name meanwhile, take any free one. */
		name = adapter->saved_ifaces[i].name;
		name_type = NET_NAME_USER;
		if (__dev_get_by_name(wiphy_net(adapter->wiphy), name)) {
			name = "wlan%d";
			name_type = NET_NAME_ENUM;
		}
		wdev = esp_cfg80211_add_iface(adapter->wiphy, name, name_type, type, NULL);
		if (IS_ERR_OR_NULL(wdev)) {
			esp_warn("cannot restore %s after the firmware restart\n",
				 adapter->saved_ifaces[i].name);
			continue;
		}
		restored++;
	}
	/* Nothing saved, or nothing could be restored: the default station. */
	wdev = NULL;
	if (!restored)
		wdev = esp_cfg80211_add_iface(adapter->wiphy, "wlan%d", NET_NAME_ENUM,
					      NL80211_IFTYPE_STATION, NULL);
	rtnl_unlock();

	if (restored)
		return 0;
	if (IS_ERR(wdev))
		return PTR_ERR(wdev);
	if (!wdev)
		return -EIO;
	return 0;
}

static int esp_publish_network_ifaces(struct esp_adapter *adapter)
{
	uint8_t iface_idx;
	int ret = 0;

	if (!adapter)
		return -EINVAL;
	/* No wiphy, no WLAN interfaces to publish (radio-only image). Return
	 * here so that the wiphy lock below is taken unconditionally: sparse
	 * cannot follow a conditional lock. */
	if (!adapter->wiphy)
		return 0;

	rtnl_lock();
	/* cfg80211_register_netdevice() asserts that the wiphy lock is held;
	 * nl80211 holds it when it adds an interface, but this path does not
	 * come from nl80211. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
	wiphy_lock(adapter->wiphy);
#endif
	for (iface_idx = 0; iface_idx < ESP_MAX_INTERFACE; iface_idx++) {
		if (!esp_priv_slot_locked(adapter, iface_idx))
			continue;
		ret = esp_cfg80211_register_iface(esp_priv_slot_locked(adapter, iface_idx));
		if (ret)
			break;
	}
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
	wiphy_unlock(adapter->wiphy);
#endif
	rtnl_unlock();
	return ret;
}

static int esp_add_card(struct esp_adapter *adapter)
{
	bool reuse_wiphy;
	int ret;

	if (!adapter)
		return -EINVAL;

	ret = esp_commands_setup(adapter);
	if (ret)
		return ret;

	/* Radio-only images retain adapter command admission, but own no WLAN. */
	if (!(adapter->capabilities & adapter->if_ops->wlan_cap)) {
		if (adapter->wiphy) {
			ret = esp_remove_wiphy(adapter);
			if (ret)
				goto rollback_commands;
		}
		clear_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
		return 0;
	}

	/* A firmware-only restart may retain the wiphy and monitor interface. */
	reuse_wiphy = !!adapter->wiphy;

	if (!reuse_wiphy) {
		ret = esp_add_wiphy(adapter);
		if (ret)
			goto rollback_commands;
	}

	/* The interfaces are ours again; cfg80211 may add and delete them. */
	clear_bit(ESP_IFACES_REMOVING, &adapter->state_flags);
	ret = esp_add_network_ifaces(adapter);
	if (ret)
		goto rollback_wiphy;

	clear_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
	return 0;

rollback_wiphy:
	if (!reuse_wiphy)
		esp_remove_wiphy(adapter);
rollback_commands:
	esp_commands_teardown(adapter);
	return ret;
}

static int esp_remove_network_ifaces(struct esp_adapter *adapter)
{
	uint8_t iface_idx = 0;
	struct net_device *ndev = NULL;
	struct esp_wifi_device *priv = NULL;

	for (iface_idx = 0; iface_idx < ESP_MAX_INTERFACE; iface_idx++) {
		priv = esp_priv_slot_locked(adapter, iface_idx);
		if (!priv)
			continue;
		if (!test_bit(ESP_NETWORK_UP, &priv->priv_flags)) {
			ndev = priv->ndev;
			rcu_assign_pointer(adapter->priv[iface_idx], NULL);
			synchronize_rcu();
			esp_mlme_cancel(priv);
			esp_csa_work_cancel_unlocked(priv, adapter->wiphy);
			if (ndev) {
				esp_rx_gro_destroy(priv);
				dev_net_set(ndev, NULL);
				free_netdev(ndev);
			}
			continue;
		}

		ndev = priv->ndev;
		/* Unpublish before anything is freed or unregistered. */
		rcu_assign_pointer(adapter->priv[iface_idx], NULL);
		synchronize_rcu();
		esp_mlme_cancel(priv);
		esp_csa_work_cancel_unlocked(priv, adapter->wiphy);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 12, 0)
		if (ndev)
			ndev->needs_free_netdev = true;
		rtnl_lock();
		wiphy_lock(adapter->wiphy);
		cfg80211_unregister_wdev(&priv->wdev);
		wiphy_unlock(adapter->wiphy);
		rtnl_unlock();
#else
		if (ndev && ndev->reg_state == NETREG_REGISTERED) {
			unregister_netdev(ndev);
			free_netdev(ndev);
			ndev = NULL;
		}
#endif
	}

	return 0;
}

static int stop_network_iface(struct esp_wifi_device *priv)
{
	struct net_device *ndev;

	if (!priv)
		return 0;

	esp_mlme_timeout_clear_waits(priv);
	esp_cancel_csa(priv);

	if (!test_bit(ESP_NETWORK_UP, &priv->priv_flags)) {
		esp_scan_abort_or_disarm(priv);
		if (test_bit(ESP_INTERFACE_INITIALIZED, &priv->priv_flags) &&
		    priv->adapter &&
		    !test_bit(ESP_SKIP_FW_DEINIT, &priv->adapter->state_flags))
			cmd_deinit_interface(priv);
		return 0;
	}

	esp_mark_scan_done_and_disconnect(priv, false);
	esp_port_close(priv);
	ndev = priv->ndev;
	if (ndev) {
		netif_carrier_off(ndev);
		netif_device_detach(ndev);
		unregister_inetaddr_notifier(&(priv->nb));
	}
	return 0;
}

static int esp_stop_network_ifaces(struct esp_adapter *adapter)
{
	uint8_t iface_idx = 0;

	for (iface_idx = 0; iface_idx < ESP_MAX_INTERFACE; iface_idx++)
		stop_network_iface(esp_priv_slot_locked(adapter, iface_idx));

	rtnl_lock();
	if (adapter->wiphy)
		cfg80211_shutdown_all_interfaces(adapter->wiphy);
	rtnl_unlock();
	return 0;
}

static void esp_save_network_ifaces(struct esp_adapter *adapter)
{
	struct esp_wifi_device *priv;
	bool any = false;
	int i;

	for (i = 0; i < ESP_MAX_INTERFACE && !any; i++)
		any = !!esp_priv_slot_locked(adapter, i);
	if (!any)
		return;

	for (i = 0; i < ESP_MAX_INTERFACE; i++) {
		priv = esp_priv_slot_locked(adapter, i);
		adapter->saved_ifaces[i].used = priv && priv->ndev;
		if (!adapter->saved_ifaces[i].used)
			continue;
		adapter->saved_ifaces[i].if_type = priv->if_type;
		strscpy(adapter->saved_ifaces[i].name, priv->ndev->name, IFNAMSIZ);
	}
}

int esp_remove_card(struct esp_adapter *adapter, bool notify_fw)
{
	bool preserve_monitor_wiphy;

	if (!adapter)
		return 0;

	/* Firmware-only reboot may preserve a live monitor VIF on this binding.
	 * Physical disconnect and module unload always free the whole wiphy. */
	preserve_monitor_wiphy = !notify_fw && adapter->wiphy &&
		adapter->monitor && adapter->monitor_present &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
		!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags);

	/* The slot walks below and the netdev frees run without RTNL, but
	 * cfg80211 add/del/change_iface run with it and edit priv[]. Set the
	 * flag so they refuse from now on, then take and drop RTNL once: a
	 * call already inside has finished when that returns, and a later one
	 * sees the flag. Holding RTNL over the walks instead would block all
	 * networking while they wait for firmware replies. */
	set_bit(ESP_IFACES_REMOVING, &adapter->state_flags);
	esp_cmd_abort_waiters(adapter);
	rtnl_lock();
	rtnl_unlock();
	esp_cancel_endpoint_control_work(adapter);

	/* A firmware restart brings the netdevs back as they were. Keep an
	 * earlier snapshot if the restart already removed them and has not
	 * recreated them yet. */
	if (!notify_fw &&
	    !test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
	    !test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags))
		esp_save_network_ifaces(adapter);

	if (!notify_fw)
		set_bit(ESP_SKIP_FW_DEINIT, &adapter->state_flags);
	esp_stop_network_ifaces(adapter);
	if (!notify_fw)
		clear_bit(ESP_SKIP_FW_DEINIT, &adapter->state_flags);

	esp_cfg_cleanup(adapter);
	if (adapter->if_rx_workqueue)
		flush_workqueue(adapter->if_rx_workqueue);
	/* Stateful side channels may have been initialized after the boot event. */
	esp_deinit_rcp(adapter);
	esp_deinit_bt(adapter);
	esp_commands_teardown(adapter);
	esp_remove_network_ifaces(adapter);
	if (preserve_monitor_wiphy) {
		esp_info("MONITOR_VIF_INPLACE_PRESERVED across firmware restart\n");
	} else {
		esp_remove_wiphy(adapter);
	}
	return 0;
}

struct esp_wifi_device *get_priv_from_payload_header(struct esp_adapter *adapter,
						      struct esp_payload_header *header)
{
	struct esp_wifi_device *priv = NULL;

	if (!adapter || !header)
		return NULL;

	if (header->if_type != ESP_STA_IF && header->if_type != ESP_AP_IF)
		return NULL;

	/* Match by role: wlan0 may carry the AP role (legacy single-netdev). */
	priv = esp_get_priv_by_type_worker(adapter, header->if_type);
	return priv;
}

static bool esp_bootup_event_structurally_valid(struct sk_buff *skb)
{
	struct esp_internal_bootup_event *evt;

	if (!skb ||
	    skb->len < offsetof(struct esp_internal_bootup_event, data))
		return false;

	evt = (struct esp_internal_bootup_event *)skb->data;
	if (evt->header.status)
		return false;
	if (evt->len != skb->len - offsetof(struct esp_internal_bootup_event, data) ||
	    esp_wire_le16_to_cpu(evt->header.len) != (u16)evt->len + 1)
		return false;

	return true;
}

/* An invalid BOOT is evidence of an uncertain firmware session, not a
 * valid incarnation. Do not publish any parsed capabilities. Fail closed
 * and use the existing bounded restart worker, without resetting a known
 * duplicate or allowing malformed input to extend an active reset budget. */
static void esp_reject_invalid_boot(struct esp_adapter *adapter, u32 epoch,
				    const struct esp_boot_metadata *meta)
{
	unsigned long flags;
	bool recover = false;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	if (esp_boot_reset_epoch_current_locked(adapter, epoch) &&
	    (!meta || !esp_boot_nonce_duplicate(adapter->boot_nonce_history,
				ARRAY_SIZE(adapter->boot_nonce_history), meta->boot_nonce,
				adapter->boot_current_nonce, false))) {
		if (!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))
			esp_schedule_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS,
						     false, true);
		esp_mark_restart_locked(adapter);
		esp_queue_recovery_locked(adapter, ESP_FW_RECOVERY_QUIET_MS, false);
		recover = true;
	}
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	if (!recover)
		return;
	if (meta)
		check_esp_version(adapter, &meta->fw_data.version, true);
	if (esp_rcp_fail_closed_required(adapter))
		esp_rcp_note_boot_event(adapter, false);
}

/* Validate before the RX-side RCP generation boundary as well as before
 * reconstruction. The early note is required for legacy RCP firmware which
 * can send Spinel before the event worker publishes the endpoint. */
static bool esp_prepare_boot_rx(struct esp_adapter *adapter, struct sk_buff *skb)
{
	struct esp_internal_bootup_event *evt;
	struct esp_boot_metadata meta = { 0 };
	struct esp_skb_cb *cb = (struct esp_skb_cb *)skb->cb;
	unsigned long flags;
	u32 epoch = READ_ONCE(adapter->boot_reset_epoch);
	bool admitted, overflow = false, legacy_rcp_active;

	if (!esp_bootup_event_structurally_valid(skb)) {
		esp_reject_invalid_boot(adapter, epoch, NULL);
		return false;
	}
	evt = (struct esp_internal_bootup_event *)skb->data;
	if (esp_parse_boot_metadata(adapter, evt->data, evt->len, &meta)) {
		esp_reject_invalid_boot(adapter, epoch, NULL);
		return false;
	}
	if (esp_validate_boot_candidate(adapter, &meta)) {
		esp_reject_invalid_boot(adapter, epoch, &meta);
		return false;
	}

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	admitted = esp_boot_reset_epoch_current_locked(adapter, epoch) &&
		!esp_boot_duplicate_locked(adapter, meta.boot_nonce) &&
		!esp_boot_nonce_seen(adapter->boot_pending_nonce,
				     ARRAY_SIZE(adapter->boot_pending_nonce), meta.boot_nonce);
	if (admitted && !esp_boot_reserve_nonce_locked(adapter, meta.boot_nonce)) {
		admitted = false;
		overflow = true;
	}
	if (admitted)
		cb->boot_reset_epoch = epoch;
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	if (overflow)
		esp_reject_invalid_boot(adapter, epoch, &meta);
	if (!admitted)
		return false;

	legacy_rcp_active = (meta.ext_capabilities & ESP_EXT_CAP_RCP) &&
		!(meta.ext_capabilities & ESP_EXT_CAP_RADIO_SERVICE_CTRL);
	if (esp_rcp_fail_closed_required(adapter) || legacy_rcp_active)
		esp_rcp_note_boot_event(adapter, legacy_rcp_active);
	return true;
}

static void process_esp_bootup_event(struct esp_adapter *adapter,
		struct sk_buff *skb)
{
	struct esp_internal_bootup_event *evt;

	if (!adapter || !skb) {
		esp_adapter_err(adapter, "Invalid arguments\n");
		return;
	}
	if (!esp_bootup_event_structurally_valid(skb)) {
		esp_adapter_err(adapter, "Malformed ESP boot-up event skb_len=%u; recovering\n",
			skb->len);
		esp_reject_invalid_boot(adapter,
			((struct esp_skb_cb *)skb->cb)->boot_reset_epoch, NULL);
		return;
	}

	evt = (struct esp_internal_bootup_event *)skb->data;

	esp_adapter_info(adapter, "Received ESP boot-up event\n");
	process_event_esp_bootup(adapter, evt->data, evt->len,
				 ((struct esp_skb_cb *)skb->cb)->boot_reset_epoch);
}

static int process_internal_event(struct esp_adapter *adapter,
		struct sk_buff *skb)
{
	struct event_header *header = NULL;

	if (!skb || !adapter) {
		esp_adapter_err(adapter, "Incorrect event data!\n");
		return -1;
	}
	if (skb->len < sizeof(*header)) {
		esp_adapter_err(adapter, "Internal event truncated skb_len=%u\n", skb->len);
		return -EMSGSIZE;
	}

	header = (struct event_header *)skb->data;
	switch (header->event_code) {
	case ESP_INTERNAL_BOOTUP_EVENT:
		process_esp_bootup_event(adapter, skb);
		break;
	default:
		esp_adapter_info(adapter, "%u unhandled internal event[%u]\n", __LINE__, header->event_code);
		break;
	}
	return 0;
}

static void esp_fail_rcp_rx_if_required(struct esp_adapter *adapter,
					    const char *reason)
{
	if (!adapter || !esp_rcp_fail_closed_required(adapter))
		return;

	esp_adapter_err(adapter, "RCP RX transport corruption: %s; resetting stateful session\n",
		reason ? reason : "unspecified");
	esp_restart_firmware(adapter);
}

static bool esp_internal_checksum_required(const u8 *frame, u16 len,
					 u16 offset, u16 wire_checksum)
{
	const struct esp_internal_bootup_event *evt;
	const u8 *pos;
	int left;
	u8 tag_len;

	/*
	 * Non-boot internal events do not establish a new checksum contract.
	 * Preserve the legacy rule of validating them when firmware supplied a
	 * checksum. Zero is byte-order invariant, so testing the wire field here
	 * is safe without conversion.
	 */
	if (len < offsetof(struct esp_internal_bootup_event, data))
		return wire_checksum != 0;

	evt = (const struct esp_internal_bootup_event *)(frame + offset);
	if (evt->header.event_code != ESP_INTERNAL_BOOTUP_EVENT)
		return wire_checksum != 0;
	if (evt->len > len - offsetof(struct esp_internal_bootup_event, data))
		return wire_checksum != 0;

	pos = evt->data;
	left = evt->len;
	while (left >= 2) {
		tag_len = pos[1];
		if (tag_len > left - 2)
			break;
		if (pos[0] == ESP_BOOTUP_CAPABILITY &&
		    (tag_len == 1 || tag_len == 2 || tag_len == 4))
			return (pos[2] & ESP_CHECKSUM_ENABLED) || wire_checksum != 0;
		pos += tag_len + 2;
		left -= tag_len + 2;
	}

	/* Missing/malformed capability is rejected by the boot parser later.
	 * If a checksum is present, still verify it before handing the frame on. */
	return wire_checksum != 0;
}

/* A live resync keeps the firmware incarnation and validated queued RX.
 * SPI-HD opts in; reset, teardown and all other transports retain quarantine.
 */
static bool esp_rx_session_ready(struct esp_adapter *adapter)
{
	if (atomic_read(&adapter->state) >= ESP_CONTEXT_READY)
		return true;
	if (atomic_read(&adapter->state) != ESP_CONTEXT_RX_READY)
		return false;
	return adapter->if_ops && adapter->if_ops->rx_during_live_recovery &&
		test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
		!test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) &&
		!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
		!test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);
}

static void process_rx_packet(struct esp_adapter *adapter, struct sk_buff *skb,
			      struct sk_buff_head *gro_q)
{
	struct esp_wifi_device *priv = NULL;
	struct esp_payload_header *payload_header = NULL;
	u16 len = 0, offset = 0;
	u16 rx_checksum = 0, checksum = 0;
	bool validate_checksum = false;
	struct hci_dev *hdev = READ_ONCE(adapter->hcidev);
	const struct esp_if_ops *ops = READ_ONCE(adapter->if_ops);
	u32 rx_flags = 0;
	__wsum l3_csum = 0;

	if (!skb)
		return;
	/* What the backend's copy already summed; see esp_frame_csum.h. */
	if (ops && (ops->features & ESP_IF_F_RX_CSUM)) {
		rx_flags = esp_rx_cb(skb)->flags;
		l3_csum = esp_rx_cb(skb)->l3_csum;
	}
	if (skb->len < sizeof(*payload_header)) {
		esp_adapter_err(adapter, "RX drop: runt transport frame skb_len=%u header=%zu\n",
			skb->len, sizeof(*payload_header));
		esp_fail_rcp_rx_if_required(adapter, "runt transport frame");
		dev_kfree_skb_any(skb);
		return;
	}

	payload_header = (struct esp_payload_header *)skb->data;
	len = esp_wire_le16_to_cpu(payload_header->len);
	offset = esp_wire_le16_to_cpu(payload_header->offset);
	if (!len || !ESP_OFFSET_VALID(offset) || offset > skb->len ||
	    len > skb->len - offset) {
		esp_adapter_err(adapter, "RX drop: invalid bounds if=%u pkt=%u len=%u offset=%u skb_len=%u\n",
			payload_header->if_type, payload_header->packet_type,
			len, offset, skb->len);
		esp_fail_rcp_rx_if_required(adapter, "transport bounds corruption");
		dev_kfree_skb_any(skb);
		return;
	}

	if (payload_header->if_type != ESP_TEST_IF && payload_header->reserved2 == 0xFF)
		esp_hex_dump("Wake up packet: ", skb->data, len + offset);

	/*
	 * The boot event establishes the checksum capability for a new firmware
	 * incarnation, so it cannot be gated by the previous incarnation's
	 * capability bit. Firmware zero-initializes checksum-disabled boot
	 * frames and fills checksum when enabled. Inspect the boot capability TLV
	 * first so an enabled checksum is validated even when its valid 16-bit
	 * value happens to be 0x0000. Ordinary traffic follows the already
	 * negotiated capability.
	 */
	if (payload_header->if_type == ESP_INTERNAL_IF)
		validate_checksum = esp_internal_checksum_required(skb->data, len,
							       offset,
							       payload_header->checksum);
	else
		validate_checksum = adapter->capabilities & ESP_CHECKSUM_ENABLED;

	if (validate_checksum && !(rx_flags & ESP_RX_CB_CSUM_OK)) {
		rx_checksum = esp_wire_le16_to_cpu(payload_header->checksum);
		payload_header->checksum = 0;
		if (ops && (ops->features & ESP_IF_F_RX_CSUM) &&
		    esp_rx_frame_sum(payload_header, skb->len, skb->data)) {
			/* One pass for this checksum and the L3 one. */
			struct esp_copy_sum s = { 0 };

			esp_sum(skb->data, len + offset, &s);
			checksum = (u16)s.bytes;
			l3_csum = esp_csum_from(skb->data, esp_copy_sum_wsum(&s),
						offset + ETH_HLEN);
			rx_flags |= ESP_RX_CB_L3_CSUM;
		} else {
			checksum = compute_checksum(skb->data, len + offset);
		}
		if (checksum != rx_checksum) {
			esp_adapter_err(adapter, "ESP_RX_CHECKSUM_ERROR: if=%u pkt=%u len=%u offset=%u skb_len=%u expected=0x%04x got=0x%04x\n",
				payload_header->if_type, payload_header->packet_type,
				len, offset, skb->len, checksum, rx_checksum);
			esp_fail_rcp_rx_if_required(adapter, "transport checksum corruption");
			dev_kfree_skb_any(skb);
			return;
		}
	}

	if (payload_header->if_type != ESP_INTERNAL_IF &&
	    payload_header->if_type != ESP_RCP_IF &&
	    !esp_rx_session_ready(adapter)) {
		dev_kfree_skb_any(skb);
		return;
	}
	if (payload_header->if_type != ESP_INTERNAL_IF &&
	    payload_header->if_type != ESP_RCP_IF &&
	    test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) &&
	    !esp_boot_reconstructing(adapter)) {
		dev_kfree_skb_any(skb);
		return;
	}

	/* Wi-Fi DATA and EAPOL use Ethernet framing, not an arbitrary
	 * byte stream. eth_type_trans() reads an entire Ethernet header. */
	if ((payload_header->if_type == ESP_STA_IF ||
	     payload_header->if_type == ESP_AP_IF) &&
	    (payload_header->packet_type == PACKET_TYPE_DATA ||
	     payload_header->packet_type == PACKET_TYPE_EAPOL) &&
	    len < ETH_HLEN) {
		esp_adapter_err(adapter, "RX drop: truncated Ethernet frame len=%u if=%u\n",
			len, payload_header->if_type);
		dev_kfree_skb_any(skb);
		return;
	}
	skb_pull(skb, offset);

	if (payload_header->if_type == ESP_STA_IF || payload_header->if_type == ESP_AP_IF) {
		if (payload_header->reserved3 &&
		    (payload_header->packet_type == PACKET_TYPE_DATA ||
		     payload_header->packet_type == PACKET_TYPE_TX_CREDIT) &&
		    (adapter->ext_capabilities & ESP_EXT_CAP_TX_CREDIT))
			esp_fc_report(adapter, payload_header->reserved1,
				      payload_header->reserved3 - 1,
				      payload_header->packet_type == PACKET_TYPE_TX_CREDIT ?
				      skb->data[0] : 0);
		if (payload_header->packet_type == PACKET_TYPE_TX_CREDIT) {
			dev_kfree_skb_any(skb);
			return;
		}
		if (payload_header->packet_type == PACKET_TYPE_COMMAND_RESPONSE) {
			process_cmd_resp(adapter, skb);
			return;
		}
		priv = get_priv_from_payload_header(adapter, payload_header);
		if (!priv) {
			dev_kfree_skb_any(skb);
			return;
		}

		if (payload_header->packet_type == PACKET_TYPE_EAPOL) {
			if (!priv->ndev || !test_bit(ESP_NETWORK_UP, &priv->priv_flags) ||
			    priv->ndev->reg_state != NETREG_REGISTERED) {
				dev_kfree_skb_any(skb);
				return;
			}
			skb->dev = priv->ndev;
			skb->protocol = eth_type_trans(skb, priv->ndev);
			netif_rx(skb);
		} else if (payload_header->packet_type == PACKET_TYPE_DATA) {
			if (!priv->ndev || !test_bit(ESP_NETWORK_UP, &priv->priv_flags) ||
			    priv->ndev->reg_state != NETREG_REGISTERED) {
				dev_kfree_skb_any(skb);
				return;
			}
			skb->dev = priv->ndev;
			skb->protocol = eth_type_trans(skb, priv->ndev);
			if (rx_flags & ESP_RX_CB_L3_CSUM) {
				skb->csum = l3_csum;
				skb->ip_summed = CHECKSUM_COMPLETE;
			} else {
				skb->ip_summed = CHECKSUM_NONE;
			}
			priv->stats.rx_bytes += skb->len;
			priv->stats.rx_packets++;
			if (gro_q && priv->gro.cells)
				__skb_queue_tail(gro_q, skb);
			else
				NETIF_RX_NI(skb);
		} else if (payload_header->packet_type == PACKET_TYPE_EVENT) {
			process_cmd_event(priv, skb);
			dev_kfree_skb_any(skb);
		} else {
			dev_kfree_skb_any(skb);
		}
	} else if (payload_header->if_type == ESP_RCP_IF) {
		if (payload_header->packet_type == PACKET_TYPE_RCP_SESSION) {
			if (skb->len > len)
				skb_trim(skb, len);
			esp_rcp_session_ack(adapter, skb->data, skb->len);
			dev_kfree_skb_any(skb);
			return;
		}
		if (payload_header->packet_type != PACKET_TYPE_DATA || !len) {
			esp_adapter_err(adapter, "RCP RX invalid frame type=%u len=%u; resetting stateful session\n",
				payload_header->packet_type, len);
			dev_kfree_skb_any(skb);
			esp_restart_firmware(adapter);
			return;
		}
		if (skb->len > len)
			skb_trim(skb, len);
		esp_rcp_rx(adapter, skb);
	} else if (payload_header->if_type == ESP_MONITOR_IF) {
		if (skb->len > len)
			skb_trim(skb, len);
		if (payload_header->packet_type == PACKET_TYPE_COMMAND_RESPONSE) {
			process_cmd_resp(adapter, skb);
		} else if (payload_header->packet_type == PACKET_TYPE_MONITOR) {
			esp_cfg80211_monitor_rx(adapter, skb);
		} else {
			dev_kfree_skb_any(skb);
		}
	} else if (payload_header->if_type == ESP_HCI_IF) {
		/* Use the same incarnation admission policy as HCI TX/open.
		 * A forced firmware reset may be pending before teardown has
		 * withdrawn hcidev; any late HCI event from that generation
		 * must not be delivered into the HCI core. */
		if (!hdev || !esp_data_session_ready(adapter)) {
			/* Dropping HCI records under a transport-only recovery
			 * destroys HCI event/ACL stream ordering. Never resume
			 * that same firmware session after such a loss; upgrade
			 * the episode to a full firmware reset instead. */
			if (hdev &&
			    test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
			    !test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
			    !esp_boot_reconstructing(adapter) &&
			    !test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) &&
			    !test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) &&
			    !test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags)) {
				esp_adapter_warn(adapter, "HCI event lost during transport-only recovery; resetting firmware session\n");
				esp_restart_firmware(adapter);
			}
			dev_kfree_skb_any(skb);
			return;
		}
		if (!skb->len) {
			dev_kfree_skb_any(skb);
			return;
		}
		if (skb->len > len)
			skb_trim(skb, len);
		esp_hci_rx(hdev, skb);
	} else if (payload_header->if_type == ESP_INTERNAL_IF) {
		struct event_header *event = NULL;

		/* Strip transport padding before checking the nested BOOT length. */
		if (skb->len > len)
			skb_trim(skb, len);
		if (skb->len >= sizeof(*event)) {
			event = (struct event_header *)skb->data;
			if (event->event_code == ESP_INTERNAL_BOOTUP_EVENT &&
			    !esp_prepare_boot_rx(adapter, skb)) {
				dev_kfree_skb_any(skb);
				return;
			}
		}
		if (test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
		    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags)) {
			dev_kfree_skb_any(skb);
			return;
		}
		/* Check for an event worker BEFORE linking the skb. The old
		 * fallback freed a packet still linked into events_skb_q. */
		if (!adapter->events_wq) {
			dev_kfree_skb_any(skb);
			return;
		}
		{
			unsigned long flags;
			bool overflow;

			spin_lock_irqsave(&adapter->events_skb_q.lock, flags);
			overflow = skb_queue_len(&adapter->events_skb_q) >=
				   ESP_INTERNAL_EVENT_QUEUE_MAX;
			if (!overflow)
				__skb_queue_tail(&adapter->events_skb_q, skb);
			spin_unlock_irqrestore(&adapter->events_skb_q.lock, flags);
			if (overflow) {
				/* Losing even one BOOT event changes firmware-session
				 * ordering. Fail the owning adapter closed instead of
				 * silently advancing another event as the new boot. */
				dev_kfree_skb_any(skb);
				esp_adapter_warn(adapter, "Internal event backlog exceeded %u; recovering this firmware session\n",
					 ESP_INTERNAL_EVENT_QUEUE_MAX);
				esp_schedule_fw_reset_recovery(adapter);
				skb_queue_purge(&adapter->events_skb_q);
				esp_request_firmware_restart(adapter);
				return;
			}
		}
		queue_work(adapter->events_wq, &adapter->events_work);
	} else if (payload_header->if_type == ESP_TEST_IF) {
#if TEST_RAW_TP
		if (READ_ONCE(adapter->raw_tp_mode) != 0)
			update_test_raw_tp_rx_stats(adapter, payload_header, len);
#endif
		dev_kfree_skb_any(skb);
	} else {
		dev_kfree_skb_any(skb);
	}
}

void esp_tx_pause(struct esp_wifi_device *priv)
{
	if (!priv || !priv->ndev)
		return;
	if (!netif_queue_stopped((const struct net_device *)priv->ndev))
		netif_stop_queue(priv->ndev);
}

void esp_tx_resume(struct esp_wifi_device *priv)
{
	if (!priv || !priv->ndev)
		return;
	/* Out of Wi-Fi TX credits: the credit report wakes the queue. */
	if (priv->adapter && READ_ONCE(priv->adapter->fc_blocked))
		return;
	if (netif_queue_stopped((const struct net_device *)priv->ndev))
		netif_wake_queue(priv->ndev);
}

/* The transports count pending packets of all interfaces of one adapter together, so the
 * interface they paused may have nothing left in the queue when it drains. Called
 * from the transport hot path, and priv[] is unpublished before a netdev is freed. */
void esp_tx_resume_all(struct esp_adapter *adapter)
{
	int i;

	if (!adapter)
		return;
	rcu_read_lock();
	for (i = 0; i < ESP_MAX_INTERFACE; i++)
		esp_tx_resume(rcu_dereference(adapter->priv[i]));
	rcu_read_unlock();
}

/* Pause every interface that is up, for the transports that count one shared queue. */
void esp_tx_pause_all(struct esp_adapter *adapter)
{
	struct esp_wifi_device *priv;
	int i;

	if (!adapter)
		return;
	rcu_read_lock();
	for (i = 0; i < ESP_MAX_INTERFACE; i++) {
		priv = rcu_dereference(adapter->priv[i]);
		if (priv && priv->ndev && netif_running(priv->ndev) &&
		    netif_device_present(priv->ndev))
			esp_tx_pause(priv);
	}
	rcu_read_unlock();
}

/*
 * Hand the STA and AP data frames of one read burst to GRO under a single
 * BH-disabled section, so the gro_cells NAPI poll that runs at
 * local_bh_enable() sees them together and can merge TCP segments (fewer
 * stack traversals and fewer ACKs). The list lives only inside one
 * esp_get_packets() call and is delivered before any packet that is not
 * data. Teardown flushes if_rx_workqueue before it unregisters or frees
 * a netdev, so no queued skb outlives its netdev.
 */
#define ESP_RX_GRO_BATCH 32U

static void esp_rx_gro_flush(struct sk_buff_head *gro_q)
{
	struct sk_buff *skb;

	if (skb_queue_empty(gro_q))
		return;
	local_bh_disable();
	while ((skb = __skb_dequeue(gro_q)) != NULL) {
		struct esp_wifi_device *priv = netdev_priv(skb->dev);

		esp_rx_gro_receive(priv, skb);
	}
	local_bh_enable();
}

/* The frames process_rx_packet() may queue to the GRO list. */
static bool esp_rx_gro_candidate(const struct sk_buff *skb)
{
	const struct esp_payload_header *header = (const void *)skb->data;

	return skb_headlen(skb) >= sizeof(*header) &&
	       (header->if_type == ESP_STA_IF || header->if_type == ESP_AP_IF) &&
	       header->packet_type == PACKET_TYPE_DATA;
}

static int esp_get_packets(struct esp_adapter *adapter)
{
	struct sk_buff *skb = NULL;
	struct sk_buff_head gro_q, *gro;

	if (!adapter || !adapter->if_ops || !adapter->if_ops->read)
		return -EINVAL;
	__skb_queue_head_init(&gro_q);
	gro = esp_rx_gro_capable(adapter) ? &gro_q : NULL;
	while (esp_rx_work_allowed(adapter) &&
	       (skb = adapter->if_ops->read(adapter))) {
		/*
		 * Deliver waiting data before anything else (EAPOL, events,
		 * command responses, BOOT). RX order holds, and no event that
		 * changes an interface runs while frames for it still wait.
		 */
		if (!skb_queue_empty(&gro_q) && !esp_rx_gro_candidate(skb))
			esp_rx_gro_flush(&gro_q);
		process_rx_packet(adapter, skb, gro);
		if (skb_queue_len(&gro_q) >= ESP_RX_GRO_BATCH)
			esp_rx_gro_flush(&gro_q);
	}
	esp_rx_gro_flush(&gro_q);
	return 0;
}

int esp_send_packet(struct esp_adapter *adapter, struct sk_buff *skb)
{
	if (!skb)
		return -EINVAL;
	if (!adapter || !adapter->if_ops || !adapter->if_ops->write) {
		esp_err("%u adapter: %p\n", __LINE__, adapter);
		dev_kfree_skb_any(skb);
		return -EINVAL;
	}
	if (!esp_tx_session_allowed(adapter)) {
		dev_kfree_skb_any(skb);
		return -ESHUTDOWN;
	}
	return adapter->if_ops->write(adapter, skb);
}

static void esp_if_rx_work(struct work_struct *work)
{
	struct esp_adapter *adapter = container_of(work, struct esp_adapter,
						    if_rx_work);

	esp_get_packets(adapter);
}

static void update_mac_filter(struct work_struct *work)
{
	struct esp_adapter *adapter = container_of(work, struct esp_adapter,
						    mac_filter_work);
	struct multicast_list mcast_list = {0};
	struct esp_wifi_device *priv;
	struct net_device *ndev;
	struct netdev_hw_addr *mac_addr;
	u32 count = 0;
	int ret = 0;
	int retry;

	if (!adapter || test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) ||
	    test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return;

	/* The multicast wake filter belongs to the station. The first occupied
	 * slot can hold the SoftAP, whose list must not be sent. */
	priv = esp_get_priv_by_type_worker(adapter, ESP_STA_IF);
	if (!priv)
		return;
	ndev = priv->ndev;
	if (!ndev)
		return;
	if (!priv->port_open) {
		esp_verbose("Port is not open yet, skipping mac filter update\n");
		return;
	}

#if CONFIG_ALLOW_MULTICAST_WAKEUP
	netdev_for_each_mc_addr(mac_addr, ndev) {
		if (count < MAX_MULTICAST_ADDR_COUNT) {
			esp_verbose("%d: "MACSTR"\n", count+1, MAC2STR(mac_addr->addr));
			memcpy(&mcast_list.mcast_addr[count++], mac_addr->addr, ETH_ALEN);
		}
	}
	mcast_list.priv = priv;
	mcast_list.addr_count = count;

	for (retry = 0; retry < 3; retry++) {
		ret = cmd_set_mcast_mac_list(mcast_list.priv, &mcast_list);
		if (!ret)
			break;
		if (test_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags) ||
		    test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) ||
		    test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags))
			break;
		msleep(20U << retry);
	}
	if (ret)
		esp_warn("Failed to update firmware multicast/WoW filter: %d\n", ret);
#else
	esp_info("Not setting FW multicast addresses\n");
#endif
}

static void esp_events_work(struct work_struct *work)
{
	struct esp_adapter *adapter = container_of(work, struct esp_adapter,
						    events_work);
	struct sk_buff *skb = NULL;

	while ((skb = skb_dequeue(&adapter->events_skb_q)) != NULL) {
		if (!test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
		    !test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags) && skb->data)
			process_internal_event(adapter, skb);
		dev_kfree_skb_any(skb);
	}
}

/* Stop new probes and wait for admitted probes to finish or roll back. */
void esp_stop_binding_admission(void)
{
	mutex_lock(&esp_binding_lock);
	esp_binding_shutdown = true;
	mutex_unlock(&esp_binding_lock);
	wait_event(esp_binding_probe_waitq,
		   atomic_read(&esp_binding_probe_inflight) == 0);
}

static void esp_binding_probe_put(void)
{
	if (atomic_dec_and_test(&esp_binding_probe_inflight))
		wake_up_all(&esp_binding_probe_waitq);
}

void esp_binding_probe_complete(struct esp_adapter *adapter)
{
	bool release = false;

	if (!adapter)
		return;
	mutex_lock(&esp_binding_lock);
	if (adapter->binding_probe_inflight) {
		adapter->binding_probe_inflight = false;
		if (!esp_binding_shutdown && READ_ONCE(adapter->binding_active) &&
		    !test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
		    !test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
			WRITE_ONCE(adapter->management_ready, true);
		release = true;
	}
	mutex_unlock(&esp_binding_lock);
	if (release)
		esp_binding_probe_put();
}

void esp_mark_all_adapters_unloading(void)
{
	struct esp_adapter *entry;
	unsigned long flags;

	/* Stop every logical session before backend unregister begins. Dynamic
	 * adapters otherwise remain capable of rearming recovery while another
	 * transport is already being removed during module exit. */
	mutex_lock(&esp_management_lock);
	list_for_each_entry(entry, &esp_adapter_registry, registry_node) {
		spin_lock_irqsave(&entry->fw_recovery_lock, flags);
		set_bit(ESP_DRIVER_UNLOADING, &entry->state_flags);
		spin_unlock_irqrestore(&entry->fw_recovery_lock, flags);
	}
	mutex_unlock(&esp_management_lock);
}

static void esp_free_reprobe_entry(struct esp_reprobe_state *entry)
{
	if (!entry)
		return;
	kfree(entry->ota_path);
	kfree(entry);
}

/* Called under esp_binding_lock and esp_management_lock. A record is consumed once by a matching
 * slot; expired records are discarded at the next probe or release.
 */
static void esp_restore_reprobe_state(struct esp_adapter *adapter)
{
	struct esp_reprobe_state *slot = adapter->reprobe;
	struct esp_reprobe_state *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &esp_reprobe_states, node) {
		if (time_after(jiffies, entry->expires)) {
			list_del(&entry->node);
			esp_free_reprobe_entry(entry);
			continue;
		}
		if (!slot || slot->transport_type != entry->transport_type ||
		    strcmp(slot->key, entry->key))
			continue;
		adapter->fw_boot_deadline = entry->deadline;
		adapter->fw_boot_reset_attempts = entry->attempts;
		adapter->fw_boot_attempt_id = entry->attempt_id;
		adapter->fw_recovery_backoff_ms = entry->backoff_ms;
		adapter->state_flags |= entry->flags;
		if (slot->identity_known && entry->identity_known) {
			/* Only a counted, outstanding reset transfers this record.
			 * Ordinary host reload/rebind starts with empty nonce history. */
			memcpy(adapter->boot_nonce_history, entry->boot_nonce_history,
			       sizeof(adapter->boot_nonce_history));
			adapter->boot_nonce_next = entry->boot_nonce_next;
			adapter->radio_service_desired = entry->radio_service_desired;
			adapter->radio_service_request_generation = entry->radio_service_request_generation;
			kfree(xchg(&adapter->ota_path, entry->ota_path));
			entry->ota_path = NULL;
		}
		list_del(&entry->node);
		esp_free_reprobe_entry(entry);
	}
}

/* Preserve only the still-stale incarnations across a counted rebind.
 * If the current incarnation answered this reset, allow it to reconstruct
 * again on the new binding. Otherwise retain it even if the ring wrapped. */
static void esp_boot_copy_reprobe_history_locked(struct esp_adapter *adapter,
						 struct esp_reprobe_state *slot)
{
	unsigned int i;

	memcpy(slot->boot_nonce_history, adapter->boot_nonce_history,
	       sizeof(slot->boot_nonce_history));
	slot->boot_nonce_next = adapter->boot_nonce_next;
	if (!adapter->boot_current_nonce)
		return;
	if (adapter->boot_current_epoch == adapter->boot_reset_epoch) {
		for (i = 0; i < ARRAY_SIZE(slot->boot_nonce_history); i++)
			if (slot->boot_nonce_history[i] == adapter->boot_current_nonce)
				slot->boot_nonce_history[i] = 0;
	} else if (!esp_boot_nonce_seen(slot->boot_nonce_history,
					ARRAY_SIZE(slot->boot_nonce_history),
					adapter->boot_current_nonce)) {
		slot->boot_nonce_history[slot->boot_nonce_next] = adapter->boot_current_nonce;
		slot->boot_nonce_next = (slot->boot_nonce_next + 1) %
			ARRAY_SIZE(slot->boot_nonce_history);
	}
}

/* Called after transport and adapter work have drained and registry removal
 * has fenced policy writes. Carry reset accounting and, only for an identified
 * device, the requested radio policy. Never carry applied state or endpoints.
 */
static void esp_save_reprobe_state(struct esp_adapter *adapter)
{
	struct esp_reprobe_state *slot = adapter->reprobe;
	struct esp_reprobe_state *entry, *tmp;
	unsigned long flags;

	if (!slot || esp_binding_shutdown)
		return;

	spin_lock_irqsave(&adapter->fw_recovery_lock, flags);
	/* WLAN publication clears RESET_EXPECTED before radio publication
	 * settles the attempt. Preserve the counted budget until that commit.
	 */
	if (!adapter->fw_boot_reset_attempts ||
	    test_bit(ESP_FW_RECOVERY_EXHAUSTED, &adapter->state_flags) ||
	    (!adapter->fw_boot_deadline &&
	     !esp_restart_pending_locked(adapter))) {
		spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
		return;
	}
	slot->deadline = adapter->fw_boot_deadline;
	/* A watchdog may have expired the old deadline just before removal,
	 * while the next counted restart is pending. Keep that retry intent.
	 */
	slot->expires = (slot->deadline ?: jiffies) +
		msecs_to_jiffies(ESP_REPROBE_GRACE_MS);
	slot->attempts = adapter->fw_boot_reset_attempts;
	slot->attempt_id = adapter->fw_boot_attempt_id;
	slot->backoff_ms = adapter->fw_recovery_backoff_ms;
	if (slot->identity_known) {
		esp_boot_copy_reprobe_history_locked(adapter, slot);
		slot->radio_service_desired = adapter->radio_service_desired;
		slot->radio_service_request_generation = adapter->radio_service_request_generation;
		/* An image queued for this reset belongs to the same chip. */
		slot->ota_path = xchg(&adapter->ota_path, NULL);
	}
	/* A new physical context has no recoverable live session. */
	slot->flags = (adapter->state_flags & ESP_REPROBE_FLAGS) |
		BIT(ESP_FW_RECOVERY_PENDING) | BIT(ESP_FW_RESET_EXPECTED);
	spin_unlock_irqrestore(&adapter->fw_recovery_lock, flags);
	list_for_each_entry_safe(entry, tmp, &esp_reprobe_states, node) {
		if (time_after(jiffies, entry->expires) ||
		    (slot->transport_type == entry->transport_type &&
		     !strcmp(slot->key, entry->key))) {
			list_del(&entry->node);
			esp_free_reprobe_entry(entry);
		}
	}
	adapter->reprobe = NULL;
	list_add_tail(&slot->node, &esp_reprobe_states);
}

static void esp_free_reprobe_states(void)
{
	struct esp_reprobe_state *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &esp_reprobe_states, node) {
		list_del(&entry->node);
		esp_free_reprobe_entry(entry);
	}
}

struct esp_adapter *esp_alloc_binding_adapter(u8 transport_type, const char *reprobe_key,
					      const char *identity)
{
	struct esp_adapter *adapter;

	if (transport_type != ESP_IF_TYPE_SPI &&
	    transport_type != ESP_IF_TYPE_SDIO &&
	    transport_type != ESP_IF_TYPE_USB)
		return NULL;
	mutex_lock(&esp_binding_lock);
	if (esp_binding_shutdown) {
		mutex_unlock(&esp_binding_lock);
		return NULL;
	}
	atomic_inc(&esp_binding_probe_inflight);
	mutex_unlock(&esp_binding_lock);

	adapter = esp_alloc_adapter();
	if (!adapter)
		goto fail_probe;
	if (reprobe_key) {
		bool identified = identity && *identity;
		size_t len = strlen(reprobe_key) + 1;

		if (identified)
			len += strlen(identity) + 1;
		adapter->reprobe = kzalloc(sizeof(*adapter->reprobe) + len, GFP_KERNEL);
		if (!adapter->reprobe)
			goto fail_adapter;
		adapter->reprobe->transport_type = transport_type;
		adapter->reprobe->identity_known = identified;
		if (identified)
			snprintf(adapter->reprobe->key, len, "%s/%s", reprobe_key, identity);
		else
			memcpy(adapter->reprobe->key, reprobe_key, len);
	}

	mutex_lock(&esp_binding_lock);
	if (esp_binding_shutdown) {
		mutex_unlock(&esp_binding_lock);
		goto fail_adapter;
	}
	/* The new object has no published context or outstanding callbacks. */
	mutex_lock(&esp_management_lock);
	adapter->radio_service_desired = radio_service_desired;
	adapter->radio_service_request_generation = radio_service_policy_generation;
	esp_restore_reprobe_state(adapter);
	adapter->binding_probe_inflight = true;
	adapter->binding_active = true;
	esp_bound_count++;
	WRITE_ONCE(adapter->raw_tp_mode, raw_tp_mode);
	mutex_unlock(&esp_management_lock);
	mutex_unlock(&esp_binding_lock);
	return adapter;

fail_adapter:
	esp_registry_remove(adapter);
	esp_free_adapter(adapter);
fail_probe:
	esp_binding_probe_put();
	return NULL;
}

void esp_free_binding_adapter(struct esp_adapter *adapter)
{
	bool probe_inflight;

	if (!adapter)
		return;
	esp_unregister_device_identity(adapter);
	mutex_lock(&esp_binding_lock);
	probe_inflight = adapter->binding_probe_inflight;
	adapter->binding_probe_inflight = false;
	WRITE_ONCE(adapter->management_ready, false);
	down_write(&adapter->binding_sem);
	esp_registry_remove(adapter);
	esp_save_reprobe_state(adapter);
	WRITE_ONCE(adapter->if_context, NULL);
	WRITE_ONCE(adapter->if_ops, NULL);
	WRITE_ONCE(adapter->dev, NULL);
	up_write(&adapter->binding_sem);
	mutex_unlock(&esp_binding_lock);
	esp_free_adapter(adapter);
	if (probe_inflight)
		esp_binding_probe_put();
}

/* All callers must retire registry membership and any published transport
 * before releasing the adapter's private resources. */
static void esp_free_adapter(struct esp_adapter *adapter)
{
	esp_cancel_endpoint_control_work(adapter);
	cancel_delayed_work_sync(&adapter->fw_recovery_work);
	/* RX/event callbacks must drain before the raw stats object is freed. */
	if (adapter->if_rx_workqueue)
		cancel_work_sync(&adapter->if_rx_work);
	if (adapter->events_wq)
		cancel_work_sync(&adapter->events_work);
	esp_raw_tp_state_destroy(adapter);
	esp_rcp_ref_destroy(adapter);
	skb_queue_purge(&adapter->events_skb_q);
	skb_queue_purge(&adapter->rcp_boot.early_q);
	if (adapter->events_wq)
		destroy_workqueue(adapter->events_wq);
	if (adapter->if_rx_workqueue)
		destroy_workqueue(adapter->if_rx_workqueue);
	kfree(xchg(&adapter->ota_path, NULL));
	esp_free_reprobe_entry(adapter->reprobe);
	adapter->reprobe = NULL;
	/* A command node orphaned by a bounded teardown may still pin it. */
	esp_adapter_put(adapter);
}

static void esp_adapter_release(struct kref *ref)
{
	kfree(container_of(ref, struct esp_adapter, refs));
}

void esp_adapter_get(struct esp_adapter *adapter)
{
	kref_get(&adapter->refs);
}

void esp_adapter_put(struct esp_adapter *adapter)
{
	kref_put(&adapter->refs, esp_adapter_release);
}

static struct esp_adapter *esp_alloc_adapter(void)
{
	struct esp_adapter *adapter;

	adapter = kzalloc(sizeof(*adapter), GFP_KERNEL);
	if (!adapter)
		return NULL;

	kref_init(&adapter->refs);
	init_rwsem(&adapter->binding_sem);
	init_waitqueue_head(&adapter->wait_for_cmd_resp);
	spin_lock_init(&adapter->cmd_lock);
	spin_lock_init(&adapter->fc_lock);
	spin_lock_init(&adapter->cmd_pending_queue_lock);
	spin_lock_init(&adapter->cmd_free_queue_lock);
	INIT_LIST_HEAD(&adapter->cmd_pending_queue);
	INIT_LIST_HEAD(&adapter->cmd_free_queue);
	esp_regulatory_init(adapter);
	INIT_WORK(&adapter->radio_service_work, esp_radio_service_work);
	skb_queue_head_init(&adapter->events_skb_q);
	skb_queue_head_init(&adapter->rcp_boot.early_q);
	INIT_DELAYED_WORK(&adapter->fw_recovery_work, esp_fw_recovery_work);
	spin_lock_init(&adapter->fw_recovery_lock);
	spin_lock_init(&adapter->identity_lock);
	spin_lock_init(&adapter->firmware_version_lock);
	WRITE_ONCE(adapter->log_level_override, -1);
	adapter->fw_recovery_backoff_ms = ESP_FW_RECOVERY_QUIET_MS;
	INIT_WORK(&adapter->if_rx_work, esp_if_rx_work);
	INIT_WORK(&adapter->events_work, esp_events_work);
	INIT_WORK(&adapter->mac_filter_work, update_mac_filter);

	/*
	 * Not WQ_HIGHPRI: on a host with one CPU, the process that sends must
	 * get its turn between two batches of received acknowledgements.
	 */
	adapter->if_rx_workqueue =
		alloc_workqueue("ESP_IF_RX_WORK_QUEUE", 0, 0);
	if (!adapter->if_rx_workqueue)
		goto fail;

	adapter->events_wq =
		alloc_workqueue("ESP_EVENTS_WORKQUEUE", WQ_HIGHPRI, 0);
	if (!adapter->events_wq)
		goto fail;

	if (esp_raw_tp_state_init(adapter))
		goto fail;

	/* Registry admission is last, after all observable works exist. */
	if (esp_registry_add(adapter))
		goto fail;
	if (esp_rcp_ref_init(adapter))
		goto fail;
	return adapter;

fail:
	esp_registry_remove(adapter);
	esp_free_adapter(adapter);
	return NULL;
}

static int __init esp_init(void)
{
	int ret;

	WRITE_ONCE(esp_module_started, true);
	if (debugfs_init())
		esp_warn("debugfs unavailable\n");

	ret = esp_init_interface_layer(clockspeed);
	if (ret) {
		esp_stop_binding_admission();
		debugfs_exit();
		esp_free_reprobe_states();
		ida_destroy(&esp_adapter_ids);
	}
	return ret;
}

void esp_prepare_adapter_for_remove(struct esp_adapter *adapter)
{
	uint8_t iface_idx;
	struct esp_wifi_device *priv;
	bool can_deinit_fw;

	if (!adapter || !READ_ONCE(adapter->binding_active) ||
	    !test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
	    test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags))
		return;

	/* Called by the physical bus remove owner before draining its datapath.
	 * A concurrent disconnect cannot tear down this binding a second time.
	 * UNLOADING is already visible; join any admitted physical controls
	 * before using the bus for the final firmware deinit.
	 */
	/* This function walks priv[] below; fence cfg80211 add/del/change_iface
	 * off exactly as esp_remove_card() does. */
	set_bit(ESP_IFACES_REMOVING, &adapter->state_flags);
	esp_cmd_abort_waiters(adapter);
	rtnl_lock();
	rtnl_unlock();
	down_write(&adapter->binding_sem);
	up_write(&adapter->binding_sem);
	esp_stop_adapter_control_work(adapter);
	skb_queue_purge(&adapter->events_skb_q);
	test_raw_tp_cleanup(adapter);

	can_deinit_fw = test_bit(ESP_INIT_DONE, &adapter->state_flags) &&
		READ_ONCE(adapter->fw_publication) == ESP_BOOT_IDLE &&
		!READ_ONCE(adapter->fw_boot_deadline) &&
		atomic_read(&adapter->state) >= ESP_CONTEXT_READY &&
		!test_bit(ESP_FW_RECOVERY_PENDING, &adapter->state_flags) &&
		!test_bit(ESP_FW_RESET_EXPECTED, &adapter->state_flags) &&
		!test_bit(ESP_OTA_IN_PROGRESS, &adapter->state_flags);

	if (can_deinit_fw)
		set_bit(ESP_ALLOW_DEINIT, &adapter->state_flags);

	for (iface_idx = 0; iface_idx < ESP_MAX_INTERFACE; iface_idx++) {
		priv = esp_priv_slot_locked(adapter, iface_idx);
		if (!priv || !test_bit(ESP_INTERFACE_INITIALIZED, &priv->priv_flags))
			continue;
		if (can_deinit_fw && cmd_deinit_interface(priv))
			esp_adapter_warn(adapter,
				"Failed to deinit interface %u on ESP side\n", iface_idx);
		clear_bit(ESP_INTERFACE_INITIALIZED, &priv->priv_flags);
	}
	if (can_deinit_fw && READ_ONCE(adapter->if_context)) {
		int ret = esp_transport_shutdown(adapter);

		if (ret && ret != -EOPNOTSUPP)
			esp_adapter_warn(adapter, "Transport close failed: %d\n", ret);
	}

	clear_bit(ESP_ALLOW_DEINIT, &adapter->state_flags);
	set_bit(ESP_SKIP_FW_DEINIT, &adapter->state_flags);
	set_bit(ESP_CLEANUP_IN_PROGRESS, &adapter->state_flags);
	clear_bit(ESP_DRIVER_ACTIVE, &adapter->state_flags);
}

static void __exit esp_exit(void)
{
	/* Prevent hotplug callbacks on any still-registered backend from
	 * claiming a new adapter while the unified-driver unwind is in flight. */
	esp_stop_binding_admission();
	/* Fence all live sessions before unregistering any transport. */
	esp_mark_all_adapters_unloading();

	/* Each bus unregister drains its own serialized remove callbacks. */
	esp_deinit_interface_layer();
	debugfs_exit();
	/* All probes and bus removals have drained. */
	esp_free_reprobe_states();
	ida_destroy(&esp_adapter_ids);
}
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Amey Inamdar <amey.inamdar@espressif.com>");
MODULE_AUTHOR("Mangesh Malusare <mangesh.malusare@espressif.com>");
MODULE_AUTHOR("Yogesh Mantri <yogesh.mantri@espressif.com>");
MODULE_AUTHOR("Kapil Gupta <kapil.gupta@espressif.com>");
MODULE_DESCRIPTION("ESP-Hosted Linux connectivity driver");
MODULE_VERSION(RELEASE_VERSION);
module_init(esp_init);
module_exit(esp_exit);
