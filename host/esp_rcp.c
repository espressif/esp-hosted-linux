// SPDX-License-Identifier: GPL-2.0-only
/*
 * Opaque IEEE 802.15.4 RCP byte-stream endpoint for ESP-Hosted.
 * Thread/Zigbee/Spinel policy deliberately stays outside the kernel driver.
 */
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>
#include <linux/kref.h>
#include <linux/rwsem.h>

#include "utils.h"
#include "esp_api.h"
#include "esp_if.h"
#include "esp_kernel_port.h"
#include "esp_rcp_api.h"

#define ESP_RCP_RX_QUEUE_LIMIT     64
#define ESP_RCP_TX_INFLIGHT_LIMIT  64
#define ESP_RCP_HOSTED_CHUNK_MAX   1400
#define ESP_RCP_SESSION_ACK_TIMEOUT_MS 2000

/* Survives misc deregistration until the last opened FD and queued TX skb
 * have completed. Never charge a new firmware session for old TX credits. */
struct esp_rcp_ref {
	struct kref refs;
	struct mutex lifecycle_lock;
	struct mutex lock;
	bool registered;
	bool opened;
	bool ever_opened;
	u32 generation;
	u64 session_acked_nonce;
	atomic_t session_active;
	/* Revokes nonce waiters without requiring the lifecycle mutex. */
	atomic_t open_cancel_epoch;
	struct sk_buff_head rx_q;
	wait_queue_head_t read_wait;
	wait_queue_head_t write_wait;
	wait_queue_head_t session_wait;
	struct mutex read_lock;
	struct mutex write_lock;
	struct miscdevice miscdev;
	char device_name[24];
	struct rw_semaphore io_sem;
	atomic_t tx_inflight;
	struct esp_adapter *adapter;
};

static void esp_rcp_ref_release(struct kref *kref)
{
	struct esp_rcp_ref *ref = container_of(kref, struct esp_rcp_ref, refs);

	skb_queue_purge(&ref->rx_q);
	kfree(ref);
}

struct esp_rcp_file_ctx {
	u32 generation;
	struct esp_rcp_ref *ref;
};

static struct esp_rcp_ref *esp_rcp_file_ref(struct file *file)
{
	struct esp_rcp_file_ctx *ctx = file ? file->private_data : NULL;

	return ctx ? ctx->ref : NULL;
}

static bool esp_rcp_session_ready(struct esp_adapter *adapter)
{
	return esp_data_session_ready(adapter) &&
		READ_ONCE(adapter->registry_attached) &&
		READ_ONCE(adapter->binding_active) &&
		(adapter->ext_capabilities & ESP_EXT_CAP_RCP_ANY);
}

/* Generation ownership is weaker than live I/O admission. */
static bool esp_rcp_open_owned_locked(struct esp_rcp_ref *ref,
				      struct esp_rcp_file_ctx *ctx)
{
	return ctx && ref->registered && ref->opened &&
		ctx->generation == ref->generation;
}

static bool esp_rcp_current_locked(struct esp_rcp_ref *ref,
				   struct esp_rcp_file_ctx *ctx)
{
	return esp_rcp_open_owned_locked(ref, ctx) &&
		atomic_read(&ref->session_active) &&
		esp_rcp_session_ready(ref->adapter);
}

static bool esp_rcp_file_is_current(struct file *file)
{
	struct esp_rcp_ref *ref = esp_rcp_file_ref(file);
	struct esp_rcp_file_ctx *ctx = file ? file->private_data : NULL;
	bool session_current;

	if (!ref)
		return false;
	mutex_lock(&ref->lock);
	session_current = esp_rcp_current_locked(ref, ctx);
	mutex_unlock(&ref->lock);
	return session_current;
}

static bool esp_rcp_file_is_current_lockless(struct file *file)
{
	struct esp_rcp_ref *ref = esp_rcp_file_ref(file);
	struct esp_rcp_file_ctx *ctx = file ? file->private_data : NULL;

	return ref && ctx && READ_ONCE(ref->registered) && READ_ONCE(ref->opened) &&
		ctx->generation == READ_ONCE(ref->generation) &&
		atomic_read(&ref->session_active);
}

static struct sk_buff *esp_rcp_dequeue_current(struct file *file,
					      bool *session_current)
{
	struct esp_rcp_ref *ref = esp_rcp_file_ref(file);
	struct esp_rcp_file_ctx *ctx = file ? file->private_data : NULL;
	struct sk_buff *skb = NULL;

	if (!session_current)
		return NULL;
	*session_current = false;
	if (!ref || !ctx)
		return NULL;

	mutex_lock(&ref->lock);
	*session_current = esp_rcp_current_locked(ref, ctx);
	if (*session_current)
		skb = skb_dequeue(&ref->rx_q);
	mutex_unlock(&ref->lock);
	return skb;
}

static bool esp_rcp_requeue_current(struct file *file, struct sk_buff *skb)
{
	struct esp_rcp_ref *ref = esp_rcp_file_ref(file);
	struct esp_rcp_file_ctx *ctx = file ? file->private_data : NULL;
	bool requeued = false;

	if (!ref || !ctx || !skb)
		return false;
	mutex_lock(&ref->lock);
	if (esp_rcp_current_locked(ref, ctx)) {
		skb_queue_head(&ref->rx_q, skb);
		requeued = true;
	}
	mutex_unlock(&ref->lock);
	return requeued;
}

static void esp_rcp_release_tx_slot(struct esp_rcp_ref *ref)
{
	atomic_dec(&ref->tx_inflight);
	wake_up_interruptible(&ref->write_wait);
	kref_put(&ref->refs, esp_rcp_ref_release);
}

static void esp_rcp_tx_destructor(struct sk_buff *skb)
{
	struct esp_rcp_ref *ref;

	memcpy(&ref, skb->cb, sizeof(ref));
	if (ref)
		esp_rcp_release_tx_slot(ref);
}

static int esp_rcp_reserve_tx_slot(struct file *file)
{
	struct esp_rcp_ref *ref = esp_rcp_file_ref(file);
	int ret;

	if (!ref)
		return -ENODEV;

	for (;;) {
		if (!esp_rcp_file_is_current_lockless(file))
			return -ENODEV;

		if (atomic_read(&ref->tx_inflight) < ESP_RCP_TX_INFLIGHT_LIMIT) {
			if (atomic_inc_return(&ref->tx_inflight) <= ESP_RCP_TX_INFLIGHT_LIMIT) {
				kref_get(&ref->refs);
				return 0;
			}
			atomic_dec(&ref->tx_inflight);
		}

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(ref->write_wait,
				atomic_read(&ref->tx_inflight) < ESP_RCP_TX_INFLIGHT_LIMIT ||
				!esp_rcp_file_is_current_lockless(file));
		if (ret)
			return ret;
	}
}

static int esp_rcp_send_session_start(struct esp_adapter *adapter);

static int esp_rcp_open(struct inode *inode, struct file *file)
{
	struct esp_rcp_ref *owner = container_of(file->private_data,
					struct esp_rcp_ref, miscdev);
	struct esp_rcp_file_ctx *ctx;
	struct esp_adapter *adapter = NULL;
	long ack_wait = 0;
	int open_epoch = 0;
	bool recover = false, cancelled;
	int ret = 0;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	/* misc_open() invokes us under the misc core mutex. Never wait for
	 * lifecycle_lock here: deinit holds it across misc_deregister().
	 * A competing open can retry once the endpoint transition finishes.
	 * RX confirmation only takes owner->lock.
	 */
	if (!mutex_trylock(&owner->lifecycle_lock)) {
		kfree(ctx);
		return -EBUSY;
	}
	mutex_lock(&owner->lock);
	if (!owner->registered || !atomic_read(&owner->session_active) ||
	    !esp_rcp_session_ready(owner->adapter) ||
	    owner->adapter->rcp_ref != owner)
		ret = -ENODEV;
	else if (owner->opened)
		ret = -EBUSY;
	else {
		adapter = owner->adapter;
		ctx->generation = owner->generation;
		open_epoch = atomic_read(&owner->open_cancel_epoch);
		ctx->ref = owner;
		kref_get(&owner->refs);
		file->private_data = ctx;

		/*
		 * Every userspace open is a fresh stream boundary even though the
		 * firmware boot nonce is intentionally stable for the incarnation.
		 * DATA from a previous close must never survive into this opener.
		 *
		 * Only the first open is allowed to quarantine pre-ACK DATA: that is
		 * the one-time OpenThread RESET/status which firmware deliberately
		 * releases immediately before its first nonce ACK.
		 */
		skb_queue_purge(&owner->rx_q);
		if (owner->ever_opened)
			skb_queue_purge(&adapter->rcp_boot.early_q);
		owner->opened = true;
		owner->session_acked_nonce = 0;

		/*
		 * Publish the current firmware nonce on every open. The matching ACK
		 * is the ordering boundary for all reopen DATA.
		 */
		ret = esp_rcp_send_session_start(adapter);
		if (ret) {
			owner->opened = false;
			file->private_data = NULL;
		}
	}
	mutex_unlock(&owner->lock);

	if (!ret && adapter) {
		ack_wait = wait_event_timeout(
			owner->session_wait,
			READ_ONCE(owner->session_acked_nonce) ==
				READ_ONCE(adapter->rcp_session_nonce) ||
			atomic_read(&owner->open_cancel_epoch) != open_epoch,
			msecs_to_jiffies(ESP_RCP_SESSION_ACK_TIMEOUT_MS));

		mutex_lock(&owner->lock);
		cancelled = atomic_read(&owner->open_cancel_epoch) != open_epoch ||
			owner->adapter != adapter || !esp_rcp_current_locked(owner, ctx);
		if (cancelled || !ack_wait ||
		    owner->session_acked_nonce != adapter->rcp_session_nonce) {
			if (esp_rcp_open_owned_locked(owner, ctx) &&
			    owner->adapter == adapter) {
				owner->opened = false;
				skb_queue_purge(&owner->rx_q);
				skb_queue_purge(&adapter->rcp_boot.early_q);
				file->private_data = NULL;
			}
			/* Only a live nonce timeout owns another reset. */
			if (cancelled) {
				ret = -ENODEV;
			} else {
				ret = -ETIMEDOUT;
				recover = true;
			}
		}
		mutex_unlock(&owner->lock);

		if (recover) {
			esp_adapter_err(adapter, "RCP session confirmation timeout nonce=%016llx\n",
				(unsigned long long)adapter->rcp_session_nonce);
			esp_if_flush_traffic(adapter, ESP_RCP_IF);
			esp_restart_firmware(adapter);
		}
	}

	mutex_unlock(&owner->lifecycle_lock);

	if (ret) {
		/* A failed open never hands ctx to ->release(). In particular,
		 * teardown may have cleared registered/opened while the ACK
		 * waiter slept, bypassing the conditional private_data reset. */
		if (file->private_data == ctx)
			file->private_data = NULL;
		if (ctx->ref)
			kref_put(&ctx->ref->refs, esp_rcp_ref_release);
		kfree(ctx);
	}
	return ret;
}

static int esp_rcp_release(struct inode *inode, struct file *file)
{
	struct esp_rcp_file_ctx *ctx = file->private_data;
	struct esp_rcp_ref *ref = ctx ? ctx->ref : NULL;
	struct esp_adapter *adapter = NULL;

	/* Successful misc open pins ref. Keep release robust even if an
	 * alternate failure path leaves file->private_data unset. */
	if (!ref) {
		file->private_data = NULL;
		kfree(ctx);
		return 0;
	}

	mutex_lock(&ref->lifecycle_lock);
	mutex_lock(&ref->lock);
	if (esp_rcp_open_owned_locked(ref, ctx) && ref->adapter) {
		ref->opened = false;
		ref->session_acked_nonce = 0;
		adapter = ref->adapter;
		skb_queue_purge(&ref->rx_q);
		skb_queue_purge(&adapter->rcp_boot.early_q);
	}
	file->private_data = NULL;
	mutex_unlock(&ref->lock);

	if (adapter)
		esp_if_flush_traffic(adapter, ESP_RCP_IF);

	/*
	 * ESP-IDF v6.1 has no safe hot-reset/fence for a running native-radio NCP.
	 * A transport flush can order Host->ESP ownership, but it cannot prove that
	 * OpenThread has finished every asynchronous effect of bytes already
	 * consumed from the custom transport. Reincarnate the complete firmware
	 * after a live userspace RCP session closes so the next open necessarily
	 * binds to a fresh boot nonce and a fresh OpenThread backend.
	 *
	 * This also defines the SPI/SDIO/USB close linearization point: queued and
	 * worker-owned stateful traffic is flushed/waited first, then the old
	 * firmware incarnation is destroyed. A subsequent open is rejected while
	 * recovery is pending by esp_rcp_session_ready().
	 */
	if (adapter &&
	    !test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) &&
	    !test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags)) {
		esp_adapter_info(adapter, "RCP userspace session closed; reincarnating firmware to fence backend state\n");
		esp_restart_firmware(adapter);
	}
	mutex_unlock(&ref->lifecycle_lock);

	if (adapter) {
		wake_up_interruptible(&ref->read_wait);
		wake_up_interruptible(&ref->write_wait);
	}
	kref_put(&ref->refs, esp_rcp_ref_release);
	kfree(ctx);
	return 0;
}

static ssize_t esp_rcp_read(struct file *file, char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct esp_rcp_ref *ref = esp_rcp_file_ref(file);
	struct sk_buff *skb;
	ssize_t result;
	size_t n;
	int ret;

	if (!ref)
		return -ENODEV;
	if (!count)
		return 0;

	ret = mutex_lock_interruptible(&ref->read_lock);
	if (ret)
		return ret;

	for (;;) {
		bool session_current;

		skb = esp_rcp_dequeue_current(file, &session_current);
		if (!session_current) {
			result = -ENODEV;
			goto out_unlock;
		}
		if (skb)
			break;
		if (file->f_flags & O_NONBLOCK) {
			result = -EAGAIN;
			goto out_unlock;
		}
		ret = wait_event_interruptible(ref->read_wait,
				!skb_queue_empty(&ref->rx_q) ||
				!esp_rcp_file_is_current_lockless(file));
		if (ret) {
			result = ret;
			goto out_unlock;
		}
	}

	n = min_t(size_t, count, skb->len);
	if (copy_to_user(buf, skb->data, n)) {
		if (!esp_rcp_requeue_current(file, skb))
			dev_kfree_skb_any(skb);
		result = -EFAULT;
		goto out_unlock;
	}

	/* The user copy may sleep (including userfaultfd faults) while a BOOT,
	 * firmware reset or physical unplug revokes the owning generation.
	 * Do not report stale Spinel bytes as a successful read after revoke.
	 * This does not retract bytes copied to userspace, but the syscall
	 * returns ENODEV and neither requeues nor advances the old stream. */
	if (!esp_rcp_file_is_current(file)) {
		dev_kfree_skb_any(skb);
		result = -ENODEV;
		goto out_unlock;
	}

	skb_pull(skb, n);
	if (skb->len) {
		if (!esp_rcp_requeue_current(file, skb)) {
			/* Requeue is the second session-generation commit point
			 * for a partial read. A concurrent reset can revoke the
			 * FD after the post-copy check but before this operation. */
			dev_kfree_skb_any(skb);
			result = -ENODEV;
			goto out_unlock;
		}
	} else {
		dev_kfree_skb_any(skb);
	}
	result = n;

out_unlock:
	mutex_unlock(&ref->read_lock);
	return result;
}

static int esp_rcp_send_chunk(struct file *file,
			      const u8 *data, size_t len)
{
	struct esp_rcp_file_ctx *ctx = file ? file->private_data : NULL;
	struct esp_rcp_ref *ref = ctx ? ctx->ref : NULL;
	struct esp_adapter *adapter;
	struct esp_payload_header *hdr;
	struct sk_buff *skb;
	size_t total_len;
	u8 pad_len;
	int ret;

	ret = esp_rcp_reserve_tx_slot(file);
	if (ret)
		return ret;

	/* Reserve first: credit waits must not block unbind's exclusive guard. */
	down_read(&ref->io_sem);
	adapter = READ_ONCE(ref->adapter);
	if (!adapter) {
		esp_rcp_release_tx_slot(ref);
		up_read(&ref->io_sem);
		return -ENODEV;
	}

	pad_len = sizeof(*hdr);
	total_len = len + sizeof(*hdr);
	pad_len += (SKB_DATA_ADDR_ALIGNMENT - (total_len % SKB_DATA_ADDR_ALIGNMENT)) %
		   SKB_DATA_ADDR_ALIGNMENT;

	skb = esp_if_alloc_skb(adapter, len + pad_len);
	if (!skb) {
		esp_rcp_release_tx_slot(ref);
		up_read(&ref->io_sem);
		return -ENOMEM;
	}
	/* skb->cb has sufficient space for one RCP lifetime pointer. */
	memcpy(skb->cb, &ctx->ref, sizeof(ctx->ref));
	skb->destructor = esp_rcp_tx_destructor;

	skb_put(skb, len + pad_len);
	memset(skb->data, 0, pad_len);
	/* No user-address access while the adapter lifetime is pinned:
	 * a userfaultfd/page fault must never stall unplug's write lock. */
	memcpy(skb->data + pad_len, data, len);

	hdr = (struct esp_payload_header *)skb->data;
	hdr->if_type = ESP_RCP_IF;
	hdr->if_num = 0;
	hdr->len = esp_wire_cpu_to_le16(len);
	hdr->offset = esp_wire_cpu_to_le16(pad_len);
	hdr->packet_type = PACKET_TYPE_DATA;
	if (adapter->capabilities & ESP_CHECKSUM_ENABLED)
		hdr->checksum = esp_wire_cpu_to_le16(
				compute_checksum(skb->data, len + pad_len));

	/*
	 * Serialize final publication with generation changes. User copying and
	 * allocation happen above without ref->lock, so reset teardown is never
	 * held up by a userspace page fault.
	 */
	mutex_lock(&ref->lock);
	if (ref->adapter != adapter || !esp_rcp_current_locked(ref, ctx)) {
		mutex_unlock(&ref->lock);
		dev_kfree_skb_any(skb);
		up_read(&ref->io_sem);
		return -ENODEV;
	}
	ret = esp_send_packet(adapter, skb);
	mutex_unlock(&ref->lock);
	up_read(&ref->io_sem);
	return ret;
}

static ssize_t esp_rcp_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	struct esp_rcp_ref *ref = esp_rcp_file_ref(file);
	u8 *staging;
	ssize_t result;
	size_t done = 0;
	int ret;

	if (!ref)
		return -ENODEV;

	if (!count)
		return 0;

	ret = mutex_lock_interruptible(&ref->write_lock);
	if (ret)
		return ret;

	staging = kmalloc(ESP_RCP_HOSTED_CHUNK_MAX, GFP_KERNEL);
	if (!staging) {
		mutex_unlock(&ref->write_lock);
		return -ENOMEM;
	}

	while (done < count) {
		size_t chunk = min_t(size_t, count - done, ESP_RCP_HOSTED_CHUNK_MAX);

		if (!esp_rcp_file_is_current(file)) {
			result = done ? done : -ENODEV;
			goto out_unlock;
		}

		/* Validate/copy the user buffer before the TX slot wait and
		 * adapter io_sem. Reuse one staging allocation for all chunks. */
		if (copy_from_user(staging, buf + done, chunk)) {
			result = done ? done : -EFAULT;
			goto out_unlock;
		}
		ret = esp_rcp_send_chunk(file, staging, chunk);
		if (ret) {
			/*
			 * Once any bytes have been published, return the partial count
			 * so userspace never retries already-sent Spinel bytes.
			 */
			result = done ? done : ret;
			goto out_unlock;
		}
		done += chunk;
	}
	result = done;

out_unlock:
	kfree(staging);
	mutex_unlock(&ref->write_lock);
	return result;
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(4, 16, 0))
#define ESP_RCP_POLL_TYPE __poll_t
#define ESP_RCP_POLL_EVENT(event) EPOLL##event
#else
#define ESP_RCP_POLL_TYPE unsigned int
#define ESP_RCP_POLL_EVENT(event) POLL##event
#endif

static ESP_RCP_POLL_TYPE esp_rcp_poll(struct file *file, poll_table *wait)
{
	struct esp_rcp_ref *ref = esp_rcp_file_ref(file);
	ESP_RCP_POLL_TYPE mask = 0;

	if (!ref)
		return ESP_RCP_POLL_EVENT(ERR) | ESP_RCP_POLL_EVENT(HUP);
	poll_wait(file, &ref->read_wait, wait);
	poll_wait(file, &ref->write_wait, wait);
	if (!esp_rcp_file_is_current(file))
		return ESP_RCP_POLL_EVENT(ERR) | ESP_RCP_POLL_EVENT(HUP);
	if (!skb_queue_empty(&ref->rx_q))
		mask |= ESP_RCP_POLL_EVENT(IN) | ESP_RCP_POLL_EVENT(RDNORM);
	if (atomic_read(&ref->tx_inflight) < ESP_RCP_TX_INFLIGHT_LIMIT)
		mask |= ESP_RCP_POLL_EVENT(OUT) | ESP_RCP_POLL_EVENT(WRNORM);
	return mask;
}

#undef ESP_RCP_POLL_EVENT
#undef ESP_RCP_POLL_TYPE

static const struct file_operations esp_rcp_fops = {
	.owner = THIS_MODULE,
	.open = esp_rcp_open,
	.release = esp_rcp_release,
	.read = esp_rcp_read,
	.write = esp_rcp_write,
	.poll = esp_rcp_poll,
};

void esp_rcp_note_boot_event(struct esp_adapter *adapter, bool active_on_boot)
{
	struct esp_rcp_ref *ref = adapter ? adapter->rcp_ref : NULL;
	bool invalidate_old_session = false;

	if (!adapter || !ref)
		return;

	/*
	 * A validated boot event is the generation boundary. Invalidate the old
	 * userspace generation synchronously, before any later RCP frame from the
	 * new firmware incarnation can be processed by the RX worker.
	 */
	/* BOOT supersedes a concurrent nonce open. The opener holds
	 * lifecycle_lock across its bounded ACK wait, so cancel/wake it BEFORE
	 * waiting for that mutex. The lock below still serializes endpoint
	 * generation and queued-byte publication. */
	atomic_inc(&ref->open_cancel_epoch);
	wake_up_all(&ref->session_wait);
	mutex_lock(&ref->lifecycle_lock);
	mutex_lock(&ref->lock);
	skb_queue_purge(&adapter->rcp_boot.early_q);
	/*
	 * New runtime-control firmware advertises RCP support while inactive;
	 * fixed-at-BOOT RCP firmware starts the backend before its boot event and may
	 * emit Spinel immediately. Preserve early-byte quarantine only for the
	 * latter while invalidating any old userspace generation in both cases.
	 */
	adapter->rcp_boot.pending = active_on_boot;
	adapter->rcp_boot.overflow = false;

	/* Only this binding's BOOT may invalidate its RCP session. */
	if (ref->adapter == adapter) {
		ref->ever_opened = false;
		ref->session_acked_nonce = 0;
		if (ref->registered && atomic_read(&ref->session_active)) {
			atomic_set(&ref->session_active, 0);
			ref->opened = false;
			skb_queue_purge(&ref->rx_q);
			invalidate_old_session = true;
		}
	}
	mutex_unlock(&ref->lock);

	/*
	 * Purge Host->ESP bytes from the previous Spinel generation while
	 * lifecycle serialization prevents close/reopen from racing the purge.
	 * In-flight stateful ownership is handled by the transport-specific flush.
	 */
	if (invalidate_old_session)
		esp_if_flush_traffic(adapter, ESP_RCP_IF);

	mutex_unlock(&ref->lifecycle_lock);

	if (invalidate_old_session) {
		wake_up_interruptible(&ref->read_wait);
		wake_up_interruptible(&ref->write_wait);
	}
}

void esp_rcp_session_ack(struct esp_adapter *adapter,
			 const uint8_t *data, size_t len)
{
	struct esp_rcp_ref *ref = adapter ? adapter->rcp_ref : NULL;
	const struct esp_rcp_session_marker *marker;
	u64 nonce_le;
	u64 nonce;
	bool accepted = false;

	if (!adapter || !ref || !data || len != sizeof(*marker))
		return;

	marker = (const struct esp_rcp_session_marker *)data;
	if (marker->version != ESP_RCP_SESSION_VERSION)
		return;

	memcpy(&nonce_le, &marker->nonce, sizeof(nonce_le));
	nonce = esp_wire_le64_to_cpu(nonce_le);

	mutex_lock(&ref->lock);
	/* A late ACK from the old firmware can race the first recovery
	 * scheduling edge before deinit revokes the misc endpoint. Do not
	 * accept that marker or release buffered Spinel bytes once the
	 * owning adapter is no longer session-ready. */
	if (ref->registered && ref->opened &&
	    ref->adapter == adapter &&
	    atomic_read(&ref->session_active) &&
	    esp_rcp_session_ready(adapter) &&
	    nonce && nonce == adapter->rcp_session_nonce &&
	    ref->session_acked_nonce != nonce) {
		struct sk_buff *skb;

		ref->session_acked_nonce = nonce;
		if (!ref->ever_opened) {
			while ((skb = skb_dequeue(&adapter->rcp_boot.early_q)) != NULL)
				skb_queue_tail(&ref->rx_q, skb);
		} else {
			/* Reopen must never inherit pre-ACK DATA. */
			skb_queue_purge(&ref->rx_q);
			skb_queue_purge(&adapter->rcp_boot.early_q);
		}
		ref->ever_opened = true;
		accepted = true;
	}
	mutex_unlock(&ref->lock);

	if (accepted) {
		wake_up(&ref->session_wait);
		wake_up_interruptible(&ref->read_wait);
	}
}

bool esp_rcp_fail_closed_required(struct esp_adapter *adapter)
{
	struct esp_rcp_ref *ref = adapter ? adapter->rcp_ref : NULL;
	bool required;

	if (!adapter || !ref)
		return false;

	mutex_lock(&ref->lock);
	required = adapter->rcp_boot.pending ||
		   (ref->registered && ref->adapter == adapter &&
		    atomic_read(&ref->session_active));
	mutex_unlock(&ref->lock);
	return required;
}

static int esp_rcp_send_session_start(struct esp_adapter *adapter)
{
	struct esp_rcp_session_marker *marker;
	struct esp_payload_header *hdr;
	struct sk_buff *skb;
	u64 nonce_le;
	u8 pad_len;
	size_t payload_len = sizeof(*marker);
	size_t total_len;
	int ret;

	if (!adapter || !adapter->rcp_session_nonce)
		return -EINVAL;

	total_len = payload_len + sizeof(*hdr);
	pad_len = sizeof(*hdr);
	pad_len += (SKB_DATA_ADDR_ALIGNMENT -
		    (total_len % SKB_DATA_ADDR_ALIGNMENT)) %
		   SKB_DATA_ADDR_ALIGNMENT;

	skb = esp_if_alloc_skb(adapter, payload_len + pad_len);
	if (!skb)
		return -ENOMEM;

	skb_put(skb, payload_len + pad_len);
	memset(skb->data, 0, payload_len + pad_len);
	hdr = (struct esp_payload_header *)skb->data;
	hdr->if_type = ESP_RCP_IF;
	hdr->if_num = 0;
	hdr->len = esp_wire_cpu_to_le16(payload_len);
	hdr->offset = esp_wire_cpu_to_le16(pad_len);
	hdr->packet_type = PACKET_TYPE_RCP_SESSION;

	marker = (struct esp_rcp_session_marker *)(skb->data + pad_len);
	marker->version = ESP_RCP_SESSION_VERSION;
	nonce_le = esp_wire_cpu_to_le64(adapter->rcp_session_nonce);
	memcpy(&marker->nonce, &nonce_le, sizeof(nonce_le));

	if (adapter->capabilities & ESP_CHECKSUM_ENABLED)
		hdr->checksum = esp_wire_cpu_to_le16(
			compute_checksum(skb->data, payload_len + pad_len));

	ret = esp_send_packet(adapter, skb);
	if (ret)
		esp_adapter_err(adapter, "Failed to publish RCP session-start marker: %d\n", ret);
	return ret;
}

static void esp_rcp_clear_early_locked(struct esp_adapter *adapter)
{
	skb_queue_purge(&adapter->rcp_boot.early_q);
	adapter->rcp_boot.pending = false;
	adapter->rcp_boot.overflow = false;
}

int esp_init_rcp(struct esp_adapter *adapter)
{
	struct esp_rcp_ref *ref = adapter ? adapter->rcp_ref : NULL;
	int ret = 0;

	if (!adapter || !ref)
		return -ENODEV;

	mutex_lock(&ref->lifecycle_lock);
	mutex_lock(&ref->lock);

	if (!(adapter->ext_capabilities & ESP_EXT_CAP_RCP_ANY)) {
		esp_rcp_clear_early_locked(adapter);
		goto out;
	}
	if (!adapter->rcp_session_nonce) {
		esp_adapter_err(adapter, "RCP activation completed without a session nonce\n");
		esp_rcp_clear_early_locked(adapter);
		ret = -EPROTO;
		goto out;
	}
	if (ref->registered) {
		ret = (ref->adapter == adapter) ? 0 : -EBUSY;
		goto out;
	}

	ref->adapter = adapter;
	ref->opened = false;
	ref->ever_opened = false;
	/*
	 * Generation zero is reserved for never-opened contexts. Increment on
	 * every advertised firmware incarnation so an FD surviving misc_deregister
	 * can never become valid again after re-registration.
	 */
	ref->generation++;
	if (!ref->generation)
		ref->generation++;
	skb_queue_purge(&ref->rx_q);
	if (adapter->rcp_boot.pending &&
	    adapter->rcp_boot.overflow) {
		esp_adapter_err(adapter, "RCP early RX overflow before session publication\n");
		esp_rcp_clear_early_locked(adapter);
		ref->adapter = NULL;
		ret = -EOVERFLOW;
		goto out;
	}
	/*
	 * Keep one-time boot/startup bytes quarantined until the first open's
	 * nonce ACK. They are never copied directly into the readable queue.
	 */
	adapter->rcp_boot.pending = false;
	adapter->rcp_boot.overflow = false;

	/*
	 * Serialize misc registration with deinit. This closes the window where
	 * recovery could tear down the adapter after state publication but before
	 * /dev/esp_rcp0 became fully registered.
	 */
	ret = misc_register(&ref->miscdev);
	if (ret) {
		ref->adapter = NULL;
		goto out;
	}

	ref->registered = true;
	atomic_set(&ref->session_active, 1);
	mutex_unlock(&ref->lock);
	mutex_unlock(&ref->lifecycle_lock);
	wake_up_interruptible(&ref->read_wait);
	wake_up_interruptible(&ref->write_wait);
	esp_adapter_info(adapter, "RCP byte-stream endpoint registered as /dev/%s generation=%u\n",
		 ref->device_name, ref->generation);
	return 0;
out:
	mutex_unlock(&ref->lock);
	mutex_unlock(&ref->lifecycle_lock);
	return ret;
}

void esp_deinit_rcp(struct esp_adapter *adapter)
{
	struct esp_rcp_ref *ref = adapter ? adapter->rcp_ref : NULL;
	bool final_teardown;
	bool unregister;

	if (!adapter || !ref)
		return;
	/* open() holds lifecycle_lock across nonce confirmation. First revoke
	 * that wait generation, then wake it, BEFORE waiting for the mutex.
	 * Firmware recovery and physical unbind both need this ordering. */
	atomic_inc(&ref->open_cancel_epoch);
	wake_up_all(&ref->session_wait);
	mutex_lock(&ref->lifecycle_lock);
	mutex_lock(&ref->lock);
	final_teardown =
		test_bit(ESP_DRIVER_UNLOADING, &adapter->state_flags) ||
		test_bit(ESP_TRANSPORT_REMOVING, &adapter->state_flags);
	unregister = ref->registered &&
		     (!ref->adapter || ref->adapter == adapter);
	if (!unregister) {
		if (final_teardown) {
			esp_rcp_clear_early_locked(adapter);
		}
		mutex_unlock(&ref->lock);
		mutex_unlock(&ref->lifecycle_lock);
		return;
	}

	atomic_set(&ref->session_active, 0);
	ref->opened = false;
	ref->ever_opened = false;
	ref->session_acked_nonce = 0;
	ref->adapter = NULL;
	skb_queue_purge(&ref->rx_q);
	if (final_teardown) {
		esp_rcp_clear_early_locked(adapter);
	}

	/*
	 * Keep lifecycle serialization through misc_deregister so a recovery boot
	 * cannot race a new misc_register against the old device teardown.
	 */
	/* Wake credit waiters after invalidation, then drain any publisher
	 * holding io_sem. Do NOT hold ref->lock while waiting for readers. */
	mutex_unlock(&ref->lock);
	wake_up_interruptible(&ref->read_wait);
	wake_up_interruptible(&ref->write_wait);
	wake_up(&ref->session_wait);
	down_write(&ref->io_sem);
	misc_deregister(&ref->miscdev);
	mutex_lock(&ref->lock);
	ref->registered = false;
	mutex_unlock(&ref->lock);
	up_write(&ref->io_sem);
	mutex_unlock(&ref->lifecycle_lock);
}

/* Call only with ref->lock held. Revoke the active stream at the
 * exact queue-overflow boundary, before any further RX/read/write sees
 * the endpoint. Reset/reboot is requested after releasing the mutex. */
static void esp_rcp_rx_overflow_locked(struct esp_rcp_ref *ref)
{
	atomic_set(&ref->session_active, 0);
	ref->opened = false;
	ref->session_acked_nonce = 0;
	atomic_inc(&ref->open_cancel_epoch);
}

void esp_rcp_rx(struct esp_adapter *adapter, struct sk_buff *skb)
{
	struct esp_rcp_ref *ref = adapter ? adapter->rcp_ref : NULL;
	struct sk_buff_head *queue;

	if (!skb)
		return;
	if (!ref)
		goto drop;

	mutex_lock(&ref->lock);
	if (adapter->rcp_boot.pending) {
		/* Only bytes ordered after BOOT belong to the early queue. */
		if (adapter->rcp_boot.overflow)
			goto unlock_drop;
		queue = &adapter->rcp_boot.early_q;
	} else {
		if (!ref->registered || ref->adapter != adapter ||
		    !atomic_read(&ref->session_active) || !ref->opened ||
		    !esp_rcp_session_ready(adapter))
			goto unlock_drop;

		if (ref->session_acked_nonce != adapter->rcp_session_nonce) {
			/* First open may quarantine startup bytes; reopen requires ACK. */
			if (ref->ever_opened)
				goto unlock_drop;
			queue = &adapter->rcp_boot.early_q;
		} else {
			queue = &ref->rx_q;
		}
	}

	if (skb_queue_len(queue) < ESP_RCP_RX_QUEUE_LIMIT) {
		skb_queue_tail(queue, skb);
		mutex_unlock(&ref->lock);
		if (queue == &ref->rx_q)
			wake_up_interruptible(&ref->read_wait);
		return;
	}

	if (adapter->rcp_boot.pending)
		adapter->rcp_boot.overflow = true;
	skb_queue_purge(queue);
	esp_rcp_rx_overflow_locked(ref);
	mutex_unlock(&ref->lock);
	dev_kfree_skb_any(skb);
	esp_adapter_err(adapter, "RCP RX queue overflow; resetting stateful session\n");
	esp_restart_firmware(adapter);
	wake_up_interruptible(&ref->read_wait);
	wake_up_interruptible(&ref->write_wait);
	wake_up_all(&ref->session_wait);
	return;

unlock_drop:
	mutex_unlock(&ref->lock);
drop:
	dev_kfree_skb_any(skb);
}

int esp_rcp_ref_init(struct esp_adapter *adapter)
{
	struct esp_rcp_ref *ref;

	if (!adapter || adapter->rcp_ref)
		return -EINVAL;
	ref = kzalloc(sizeof(*ref), GFP_KERNEL);
	if (!ref)
		return -ENOMEM;
	kref_init(&ref->refs);
	init_rwsem(&ref->io_sem);
	mutex_init(&ref->lifecycle_lock);
	mutex_init(&ref->lock);
	mutex_init(&ref->read_lock);
	mutex_init(&ref->write_lock);
	init_waitqueue_head(&ref->read_wait);
	init_waitqueue_head(&ref->write_wait);
	init_waitqueue_head(&ref->session_wait);
	skb_queue_head_init(&ref->rx_q);
	atomic_set(&ref->tx_inflight, 0);
	atomic_set(&ref->session_active, 0);
	atomic_set(&ref->open_cancel_epoch, 0);
	ref->adapter = adapter;
	scnprintf(ref->device_name, sizeof(ref->device_name), "esp_rcp%d", adapter->instance_id);
	ref->miscdev.minor = MISC_DYNAMIC_MINOR;
	/* Device-targeted RCP data access is privileged by default. */
	ref->miscdev.mode = 0600;
	ref->miscdev.name = ref->device_name;
	ref->miscdev.fops = &esp_rcp_fops;
	adapter->rcp_ref = ref;
	return 0;
}

void esp_rcp_ref_destroy(struct esp_adapter *adapter)
{
	struct esp_rcp_ref *ref;

	if (!adapter || !adapter->rcp_ref)
		return;
	ref = adapter->rcp_ref;
	esp_deinit_rcp(adapter);
	/* Drain adapter-using writers before revoking this binding. */
	down_write(&ref->io_sem);
	WRITE_ONCE(ref->adapter, NULL);
	up_write(&ref->io_sem);
	adapter->rcp_ref = NULL;
	kref_put(&ref->refs, esp_rcp_ref_release);
}
