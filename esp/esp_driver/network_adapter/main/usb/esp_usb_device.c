// SPDX-License-Identifier: Apache-2.0
/*
 * Full/High-Speed USB device transport for ESP-Hosted.
 */

#include "sdkconfig.h"
#ifdef CONFIG_ESP_HOSTED_RCP
#include "esp_rcp.h"
#endif

#if !defined(CONFIG_IDF_TARGET_ESP32S31) && !defined(CONFIG_IDF_TARGET_ESP32S3)
#error "ESP USB host interface requires ESP32-S3 or ESP32-S31"
#endif

#include <assert.h>
#include <stdio.h>
#include "esp_attr.h"
#include <stdlib.h>
#include <string.h>
#include <rom/rtc.h>
#include "endian.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_fw_version.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "interface.h"
#include "hosted_transport_backend.h"
#include "stats.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tusb.h"

#if !defined(CONFIG_TINYUSB_VENDOR_COUNT) || (CONFIG_TINYUSB_VENDOR_COUNT < 1)
#error "Hosted USB transport requires CONFIG_TINYUSB_VENDOR_COUNT >= 1"
#endif


#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_TINYUSB_VENDOR_EPSIZE >= 8192
#if !CFG_TUD_VENDOR_RX_NEED_ZLP
#error "S31 large endpoint profile requires multi-packet OUT termination"
#endif
_Static_assert(CFG_TUD_VENDOR_RX_EPSIZE >= 8192 &&
               CFG_TUD_VENDOR_TX_EPSIZE >= 8192,
               "S31 large endpoint profile requires 8 KiB transfer buffers");
_Static_assert(CFG_TUD_VENDOR_RX_BUFSIZE >= CFG_TUD_VENDOR_RX_EPSIZE &&
               CFG_TUD_VENDOR_TX_BUFSIZE >= CFG_TUD_VENDOR_TX_EPSIZE,
               "Vendor FIFO must accommodate an endpoint transfer");
#endif

#define ESP_USB_VENDOR_ITF              0
#define ESP_USB_VENDOR_STR_IDX          4
#define ESP_USB_EP_OUT                  0x02
#define ESP_USB_EP_IN                   0x82
#define ESP_USB_CFG_DESC_LEN            (TUD_CONFIG_DESC_LEN + TUD_VENDOR_DESC_LEN)
#define ESP_USB_FS_MPS                  64
#define ESP_USB_HS_MPS                  512
#define ESP_USB_MAX_XFER                (16 * 1024)
/* Reads are bounded by free stream space; a valid frame fits MAX_XFER. */
#define ESP_USB_RX_STREAM_CAP           ESP_USB_MAX_XFER
#if CONFIG_IDF_TARGET_ESP32S3
/* Full-Speed profile: smaller reads and a shallower RX queue. */
#define ESP_USB_RX_READ_SIZE            (4 * 1024)
#define ESP_USB_RX_QUEUE_DEPTH          8
#else
#define ESP_USB_RX_READ_SIZE            ESP_USB_MAX_XFER
#define ESP_USB_RX_QUEUE_DEPTH          32
#endif
_Static_assert(ESP_USB_RX_STREAM_CAP >= ESP_USB_MAX_XFER,
               "USB RX stream must hold one maximum-size frame");
#define ESP_USB_RX_TASK_STACK           4096
#define ESP_USB_RX_TASK_PRIO            20
#define ESP_USB_TINYUSB_TASK_PRIO       21
#define ESP_USB_RX_WAIT_MS              20
#define ESP_USB_RX_DRAIN_BURST          16
#define ESP_USB_TX_TIMEOUT_MS           1000
#define ESP_USB_SERIAL_STRING_MAX       24

#define ESP_USB_VENDOR_REQ_READY_REPLAY 0xA0
/* READY_REPLAY wValue bit: a new host binding with no bulk OUT in flight.
 * Older hosts send wValue 0; older firmware ignores wValue. */
#define ESP_USB_READY_REPLAY_RESYNC_RX  0x0001
#define ESP_USB_VENDOR_REQ_SOFT_RESET   0xA1
#define ESP_USB_VENDOR_STATUS_OK        0
#define ESP_USB_VENDOR_STATUS_NOT_READY 1
#define ESP_USB_VENDOR_STATUS_UNSUPPORTED 2

static const char *TAG = "FW_USB";

typedef struct {
    bool installed;
    volatile bool running;
    interface_handle_t if_handle;
    QueueHandle_t rx_queue;
    SemaphoreHandle_t rx_sem;
    SemaphoreHandle_t rx_done;
    TaskHandle_t rx_task;
    uint8_t *rx_stream;
    size_t rx_stream_len;
    uint32_t boot_cap;
    uint32_t boot_ext_cap;
    bool boot_cap_valid;
    volatile bool ready_replay_pending;
    volatile bool soft_reset_pending;
    volatile bool detached_pending;
    volatile bool rx_discarding;
    volatile bool rx_resync_pending;
} esp_usb_device_ctx_t;

static esp_usb_device_ctx_t s_usb;

#if CONFIG_IDF_TARGET_ESP32S31
/*
 * A fixed DMA-capable pool for ordinary network/control frames. The
 * consumer owns its slot until its free callback; never recycle on USB
 * completion, queue dequeue, detach or interface reinitialization.
 * Static lifetime permits late consumers to return slots after deinit.
 * Larger records fall back to heap allocation. The pool saves allocator
 * work only; frames are still copied out of the TinyUSB FIFO.
 */
#define USB_RX_POOL_SLOTS 16u
#define USB_RX_POOL_BYTES 1536u
#define USB_RX_POOL_MASK ((1u << USB_RX_POOL_SLOTS) - 1u)
static DMA_ATTR uint8_t usb_rx_pool[USB_RX_POOL_SLOTS][USB_RX_POOL_BYTES]
    __attribute__((aligned(64)));
static uint32_t usb_rx_pool_used;

static uint8_t *usb_rx_pool_take(void)
{
    uint32_t used = __atomic_load_n(&usb_rx_pool_used, __ATOMIC_RELAXED);

    for (;;) {
        uint32_t available = USB_RX_POOL_MASK & ~used;
        uint32_t bit;
        unsigned int slot;

        if (!available)
            return NULL;
        slot = (unsigned int)__builtin_ctz(available);
        bit = 1u << slot;
        if (__atomic_compare_exchange_n(&usb_rx_pool_used, &used, used | bit,
                                        false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED))
            return usb_rx_pool[slot];
    }
}

static void usb_rx_pool_release(void *arg)
{
    uintptr_t offset = (uintptr_t)arg - (uintptr_t)&usb_rx_pool[0][0];
    uint32_t bit, old;

    if (offset >= sizeof(usb_rx_pool) || offset % USB_RX_POOL_BYTES) {
        assert(false);
        return;
    }
    bit = 1u << (offset / USB_RX_POOL_BYTES);
    old = __atomic_fetch_and(&usb_rx_pool_used, ~bit, __ATOMIC_RELEASE);
    assert(old & bit);
    (void)old;
}
#endif
static interface_context_t s_context;
static uint32_t s_usb_ctrl_status;
static char s_usb_serial_string[ESP_USB_SERIAL_STRING_MAX] = "ESPHOSTED-UNKNOWN";

static interface_handle_t *esp_usb_init(void);
static int32_t esp_usb_write(interface_handle_t *handle,
                             interface_buffer_handle_t *buf_handle);
static int esp_usb_read(interface_handle_t *handle,
                        interface_buffer_handle_t *buf_handle);
static esp_err_t esp_usb_reset(interface_handle_t *handle);
static void esp_usb_deinit(interface_handle_t *handle);

static if_ops_t s_if_ops = {
    .init = esp_usb_init,
    .write = esp_usb_write,
    .read = esp_usb_read,
    .reset = esp_usb_reset,
    .deinit = esp_usb_deinit,
};

static const uint8_t s_usb_fs_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, ESP_USB_CFG_DESC_LEN, 0x00, 250),
    TUD_VENDOR_DESCRIPTOR(ESP_USB_VENDOR_ITF, ESP_USB_VENDOR_STR_IDX,
                          ESP_USB_EP_OUT, ESP_USB_EP_IN, ESP_USB_FS_MPS),
};

#if TUD_OPT_HIGH_SPEED
static const uint8_t s_usb_hs_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, ESP_USB_CFG_DESC_LEN, 0x00, 250),
    TUD_VENDOR_DESCRIPTOR(ESP_USB_VENDOR_ITF, ESP_USB_VENDOR_STR_IDX,
                          ESP_USB_EP_OUT, ESP_USB_EP_IN, ESP_USB_HS_MPS),
};

static const tusb_desc_device_qualifier_t s_usb_device_qualifier = {
    .bLength = sizeof(tusb_desc_device_qualifier_t),
    .bDescriptorType = TUSB_DESC_DEVICE_QUALIFIER,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_VENDOR_SPECIFIC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .bNumConfigurations = 0x01,
    .bReserved = 0,
};
#endif

static const tusb_desc_device_t s_usb_device_desc = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_VENDOR_SPECIFIC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x303a,
    .idProduct = 0x4002,
    .bcdDevice = 0x0100,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};

static const char *s_usb_strings[] = {
    (const char[]){ 0x09, 0x04 },
    "Espressif",
    "ESP-Hosted Wi-Fi Transport",
    s_usb_serial_string,
    "ESP-Hosted Vendor Bulk",
};

static void usb_init_serial_string(void)
{
    uint8_t mac[6];

    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK)
        return;

    snprintf(s_usb_serial_string, sizeof(s_usb_serial_string),
             "ESPHOSTED-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static bool usb_header_valid(const struct esp_payload_header *hdr,
                             size_t *frame_len)
{
    uint16_t offset;
    uint16_t payload_len;

    if (!hdr || hdr->if_type >= ESP_MAX_IF)
        return false;

    offset = le16toh(hdr->offset);
    payload_len = le16toh(hdr->len);
    if (!payload_len || !ESP_OFFSET_VALID(offset))
        return false;

    *frame_len = (size_t)offset + payload_len;
    return *frame_len <= ESP_USB_MAX_XFER;
}

static void usb_free_frame(void *arg)
{
    if (arg)
        heap_caps_free(arg);
}

static bool usb_stateful_rcp_loss(const char *reason)
{
#ifdef CONFIG_ESP_HOSTED_RCP
    if (esp_hosted_rcp_fail_closed_required()) {
        ESP_LOGE(TAG, "USB stateful RCP loss: %s", reason);
        esp_hosted_rcp_fatal_restart(reason);
        return true;
    }
#else
    (void)reason;
#endif
    return false;
}

static bool usb_queue_frame(const uint8_t *frame, size_t frame_len)
{
    interface_buffer_handle_t buf_handle = {0};
    struct esp_payload_header *hdr;
    uint8_t *buf;
    void (*release)(void *) = usb_free_frame;

    /* The parser is the sole producer; do not allocate for a full queue. */
    if (!uxQueueSpacesAvailable(s_usb.rx_queue))
        return false;

#if CONFIG_IDF_TARGET_ESP32S31
    if (frame_len <= USB_RX_POOL_BYTES) {
        buf = usb_rx_pool_take();
        release = usb_rx_pool_release;
    } else
#endif
    {
        buf = heap_caps_malloc(frame_len, MALLOC_CAP_8BIT);
    }
    /* Exhausted pool is ordinary lossless backpressure, not a reason to
     * allocate an unbounded second pool or discard the retained head. */
    if (!buf)
        return false;

    memcpy(buf, frame, frame_len);
    hdr = (struct esp_payload_header *)buf;

    buf_handle.if_type = hdr->if_type;
    buf_handle.if_num = hdr->if_num;
    buf_handle.pkt_type = hdr->packet_type;
    buf_handle.flag = hdr->flags;
    buf_handle.payload = buf;
    buf_handle.payload_len = frame_len;
    buf_handle.priv_buffer_handle = buf;
    buf_handle.free_buf_handle = release;

    if (xQueueSend(s_usb.rx_queue, &buf_handle, 0) != pdTRUE) {
        release(buf);
        return false;
    }

    return true;
}

static esp_err_t usb_parse_stream(void)
{
    struct esp_payload_header hdr;
    size_t consumed = 0;
    size_t frame_len;
    esp_err_t ret = ESP_OK;

    /* Retire complete frames in order, retaining a blocked frame and
     * its entire suffix. Coalesced headers may be unaligned. */
    while (s_usb.rx_stream_len - consumed >= sizeof(hdr)) {
        const uint8_t *frame = s_usb.rx_stream + consumed;

        memcpy(&hdr, frame, sizeof(hdr));
        if (!usb_header_valid(&hdr, &frame_len)) {
            /* Never scan arbitrary payload bytes for a plausible header.
             * A corrupt USB byte stream must start a fresh incarnation. */
            if (!usb_stateful_rcp_loss("USB RX framing corruption"))
                s_usb.soft_reset_pending = true;
            s_usb.rx_stream_len = 0;
            return ESP_FAIL;
        }

        if (s_usb.rx_stream_len - consumed < frame_len)
            break;

        if (!usb_queue_frame(frame, frame_len)) {
            ret = ESP_ERR_NO_MEM;
            break;
        }
        consumed += frame_len;
    }

    s_usb.rx_stream_len -= consumed;
    if (consumed && s_usb.rx_stream_len)
        memmove(s_usb.rx_stream, s_usb.rx_stream + consumed,
                s_usb.rx_stream_len);
    return ret;
}

static esp_err_t usb_read_available_once(void)
{
    uint32_t read_len;
    size_t free_bytes;
    esp_err_t ret;

    /* Retry the blocked head before consuming more OUT FIFO data.
     * TinyUSB applies bus backpressure when the FIFO cannot drain. */
    ret = usb_parse_stream();
    if (ret != ESP_OK)
        return ret;

    free_bytes = ESP_USB_RX_STREAM_CAP - s_usb.rx_stream_len;
    if (!free_bytes)
        return ESP_FAIL;

    read_len = tud_vendor_n_available(0);
    if (read_len > free_bytes)
        read_len = free_bytes;
    if (read_len > ESP_USB_RX_READ_SIZE)
        read_len = ESP_USB_RX_READ_SIZE;
    if (!read_len)
        return ESP_ERR_TIMEOUT;

    read_len = tud_vendor_n_read(0, s_usb.rx_stream + s_usb.rx_stream_len,
                                 read_len);
    if (!read_len)
        return ESP_ERR_TIMEOUT;

    s_usb.rx_stream_len += read_len;
    return usb_parse_stream();
}

static void usb_wake_rx_task(void)
{
    if (s_usb.rx_sem)
        xSemaphoreGive(s_usb.rx_sem);
}

#if CFG_TUD_VENDOR_TX_BUFSIZE > 0
/* Buffered TinyUSB writes copy into the vendor FIFO. The caller retains
 * neither header nor payload ownership after this function returns.
 * *committed records whether any byte of this record reached the FIFO:
 * only then is a failure an ambiguous, partially published record. */
static esp_err_t usb_write_segment(const uint8_t *data, size_t len,
                                   TickType_t start, bool *committed)
{
    size_t sent = 0;
    const TickType_t timeout = pdMS_TO_TICKS(ESP_USB_TX_TIMEOUT_MS);

    while (sent < len) {
        uint32_t available, chunk, written;

        if (!tud_vendor_n_mounted(0))
            return ESP_ERR_INVALID_STATE;
        if ((TickType_t)(xTaskGetTickCount() - start) >= timeout)
            return ESP_ERR_TIMEOUT;

        available = tud_vendor_n_write_available(0);
        chunk = len - sent;
        if (chunk > available)
            chunk = available;

        written = chunk ? tud_vendor_n_write(0, data + sent, chunk) : 0;
        sent += written;
        if (written) {
            *committed = true;
            continue;
        }

        tud_vendor_n_write_flush(0);
        if ((TickType_t)(xTaskGetTickCount() - start) >= timeout)
            return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }

    return ESP_OK;
}

/* Wait until the FIFO can take an entire record, so a host that stops
 * reading (consumer backpressure, bus suspend) costs one dropped frame
 * rather than a partially published record and a firmware restart. */
static esp_err_t usb_wait_write_space(size_t need, TickType_t start)
{
    const TickType_t timeout = pdMS_TO_TICKS(ESP_USB_TX_TIMEOUT_MS);

    for (;;) {
        if (!tud_vendor_n_mounted(0))
            return ESP_ERR_INVALID_STATE;
        if (tud_vendor_n_write_available(0) >= need)
            return ESP_OK;
        tud_vendor_n_write_flush(0);
        if ((TickType_t)(xTaskGetTickCount() - start) >= timeout)
            return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
}

static esp_err_t usb_write_frame(const struct esp_payload_header *hdr,
                                 const uint8_t *payload, size_t payload_len,
                                 bool *committed)
{
    const TickType_t start = xTaskGetTickCount();
    const size_t len = sizeof(*hdr) + payload_len;
    const size_t ep_mps = tud_speed_get() == TUSB_SPEED_HIGH ?
                          ESP_USB_HS_MPS : ESP_USB_FS_MPS;
    const bool pad_needed = (len % ep_mps) == 0 && len < ESP_USB_MAX_XFER;
    const size_t need = len + (pad_needed ? 1 : 0);
    esp_err_t ret;

    /* esp_usb_write() has a single caller (the Hosted send task), so
     * space observed here is still available for the writes below.
     * A record larger than the FIFO (S3 FS profile) must stream; a
     * timeout before its first byte is still a clean drop. */
    if (need <= CFG_TUD_VENDOR_TX_BUFSIZE) {
        ret = usb_wait_write_space(need, start);
        if (ret != ESP_OK)
            return ret;
    }

    ret = usb_write_segment((const uint8_t *)hdr, sizeof(*hdr), start,
                            committed);
    if (ret != ESP_OK)
        return ret;
    ret = usb_write_segment(payload, payload_len, start, committed);
    if (ret != ESP_OK)
        return ret;

    /* Flush every frame and pad exact-MPS lengths with one byte.
     * Do not hold small/control frames waiting for a later aggregate. */
    tud_vendor_n_write_flush(0);
    if (pad_needed) {
        const uint8_t pad = 0;

        ret = usb_write_segment(&pad, 1, start, committed);
        if (ret != ESP_OK)
            return ret;
        tud_vendor_n_write_flush(0);
    }
    return ESP_OK;
}
#else
/* Unbuffered vendor mode has no FIFO space query. The same bounded
 * retry handles the frame and optional pad without a second code path.
 * *committed is set once any transfer of this record was accepted. */
static esp_err_t usb_write_unbuffered_segment(const uint8_t *data, size_t len,
                                              TickType_t start,
                                              bool *committed)
{
    size_t sent = 0;
    const TickType_t timeout = pdMS_TO_TICKS(ESP_USB_TX_TIMEOUT_MS);

    while (sent < len) {
        uint32_t written;

        if (!tud_vendor_n_mounted(0))
            return ESP_ERR_INVALID_STATE;
        if ((TickType_t)(xTaskGetTickCount() - start) >= timeout)
            return ESP_ERR_TIMEOUT;
        written = tud_vendor_n_write(0, data + sent, len - sent);
        tud_vendor_n_write_flush(0);
        if (written) {
            *committed = true;
            sent += written;
            continue;
        }
        if ((TickType_t)(xTaskGetTickCount() - start) >= timeout)
            return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
    return ESP_OK;
}

static esp_err_t usb_write_all(const uint8_t *data, size_t len,
                               bool *committed)
{
    const TickType_t start = xTaskGetTickCount();
    const size_t ep_mps = tud_speed_get() == TUSB_SPEED_HIGH ?
                          ESP_USB_HS_MPS : ESP_USB_FS_MPS;
    esp_err_t ret;

    if (!data || !len)
        return ESP_ERR_INVALID_ARG;
    ret = usb_write_unbuffered_segment(data, len, start, committed);
    if (ret != ESP_OK)
        return ret;

    /* Keep the identical wire padding contract at either bus speed. */
    if ((len % ep_mps) == 0 && len < ESP_USB_MAX_XFER) {
        const uint8_t pad = 0;
        return usb_write_unbuffered_segment(&pad, 1, start, committed);
    }
    return ESP_OK;
}

#endif

static void usb_purge_rx_queue(void)
{
    interface_buffer_handle_t pending;

    while (xQueueReceive(s_usb.rx_queue, &pending, 0) == pdTRUE) {
        if (pending.free_buf_handle && pending.priv_buffer_handle)
            pending.free_buf_handle(pending.priv_buffer_handle);
    }
}

static void usb_service_control_requests(void)
{
    if (s_usb.detached_pending) {
        s_usb.rx_discarding = true;
        s_usb.detached_pending = false;
        s_usb.rx_stream_len = 0;
        /* Old physical-session data is never replayed after detach. */
        usb_purge_rx_queue();
        s_usb.rx_discarding = false;
    }

    if (s_usb.soft_reset_pending) {
        /* Keep writes fenced during the control-response grace period. */
        ESP_LOGW(TAG, "USB runtime recovery reset requested");
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_restart();
        return;
    }

    if (s_usb.rx_resync_pending) {
        /* A previous host binding can stop mid-record (rmmod or quiesce
         * killing a bulk-OUT URB) without a USB detach. The new binding
         * sends nothing until our READY event, so every byte held now is
         * from the old binding: drop the possibly truncated tail rather
         * than parse the next session's frames into it and reset. Complete
         * frames already queued to the consumer are kept. */
        size_t stale = s_usb.rx_stream_len + tud_vendor_n_available(0);

        s_usb.rx_resync_pending = false;
        if (stale)
            ESP_LOGI(TAG, "USB RX resync: dropping %u stale byte(s)",
                     (unsigned)stale);
        s_usb.rx_stream_len = 0;
        tud_vendor_n_read_flush(0);
    }

    if (s_usb.ready_replay_pending && s_usb.boot_cap_valid) {
        esp_err_t ret = send_bootup_event_to_host(s_usb.boot_cap, s_usb.boot_ext_cap);

        if (ret != ESP_OK)
            ESP_LOGW(TAG, "READY replay enqueue failed: %s",
                     esp_err_to_name(ret));
    }

}

static void usb_rx_task(void *arg)
{
    (void)arg;

    while (s_usb.running) {
        unsigned int drained = 0;
        esp_err_t ret = ESP_OK;

        usb_service_control_requests();

        if (!tud_vendor_n_mounted(0)) {
            xSemaphoreTake(s_usb.rx_sem, pdMS_TO_TICKS(ESP_USB_RX_WAIT_MS));
            continue;
        }

        while (s_usb.running && !s_usb.detached_pending &&
               !s_usb.soft_reset_pending && !s_usb.rx_resync_pending &&
               drained < ESP_USB_RX_DRAIN_BURST &&
               (ret = usb_read_available_once()) == ESP_OK)
            drained++;

        if (ret == ESP_ERR_NO_MEM)
            vTaskDelay(1); /* Allow the lower-priority consumer to drain. */
        else if (!drained)
            xSemaphoreTake(s_usb.rx_sem, pdMS_TO_TICKS(ESP_USB_RX_WAIT_MS));
        else
            taskYIELD();
    }

    /* Deinit waits for the task's last access to all RX storage. */
    xSemaphoreGive(s_usb.rx_done);
    vTaskDelete(NULL);
}

void tud_vendor_rx_cb(uint8_t itf, uint8_t const *buffer,
                      uint16_t bufsize)
{
    (void)itf;
    (void)buffer;
    (void)bufsize;
    usb_wake_rx_task();
}

bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage,
                                tusb_control_request_t const *request)
{
    if (stage != CONTROL_STAGE_SETUP)
        return true;

    if (!request ||
        request->bmRequestType_bit.type != TUSB_REQ_TYPE_VENDOR ||
        request->bmRequestType_bit.recipient != TUSB_REQ_RCPT_INTERFACE ||
        request->bmRequestType_bit.direction != TUSB_DIR_IN)
        return false;

    if ((request->wIndex & 0xff) != ESP_USB_VENDOR_ITF ||
        request->wLength < sizeof(s_usb_ctrl_status))
        return false;

    switch (request->bRequest) {
    case ESP_USB_VENDOR_REQ_READY_REPLAY:
        if (request->wValue & ESP_USB_READY_REPLAY_RESYNC_RX)
            s_usb.rx_resync_pending = true;
        s_usb.ready_replay_pending = true;
        s_usb_ctrl_status = htole32(ESP_USB_VENDOR_STATUS_OK);
        usb_wake_rx_task();
        break;
    case ESP_USB_VENDOR_REQ_SOFT_RESET:
        s_usb.soft_reset_pending = true;
        s_usb_ctrl_status = htole32(ESP_USB_VENDOR_STATUS_OK);
        usb_wake_rx_task();
        break;
    default:
        s_usb_ctrl_status = htole32(ESP_USB_VENDOR_STATUS_UNSUPPORTED);
        break;
    }

    return tud_control_xfer(rhport, request, &s_usb_ctrl_status,
                            sizeof(s_usb_ctrl_status));
}

static void usb_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;

    if (!event)
        return;

    if (event->id == TINYUSB_EVENT_ATTACHED) {
        ESP_LOGI(TAG, "USB attached");
    } else if (event->id == TINYUSB_EVENT_DETACHED) {
        ESP_LOGW(TAG, "USB detached");
        s_usb.detached_pending = true;
        usb_wake_rx_task();
    }
}

static interface_handle_t *esp_usb_init(void)
{
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(usb_event_cb);
    esp_err_t ret;

    if (s_usb.installed)
        return &s_usb.if_handle;

    memset(&s_usb, 0, sizeof(s_usb));
    usb_init_serial_string();

    s_usb.rx_stream = heap_caps_aligned_alloc(64, ESP_USB_RX_STREAM_CAP,
                                              MALLOC_CAP_DMA);
    if (!s_usb.rx_stream)
        goto nomem;

    s_usb.rx_queue = xQueueCreate(ESP_USB_RX_QUEUE_DEPTH,
                                  sizeof(interface_buffer_handle_t));
    if (!s_usb.rx_queue)
        goto nomem;

    s_usb.rx_sem = xSemaphoreCreateBinary();
    s_usb.rx_done = xSemaphoreCreateBinary();
    if (!s_usb.rx_sem || !s_usb.rx_done)
        goto nomem;

    tusb_cfg.descriptor.device = &s_usb_device_desc;
    tusb_cfg.descriptor.string = s_usb_strings;
    tusb_cfg.descriptor.string_count =
        sizeof(s_usb_strings) / sizeof(s_usb_strings[0]);
    tusb_cfg.descriptor.full_speed_config = s_usb_fs_config_desc;
#if TUD_OPT_HIGH_SPEED
    tusb_cfg.descriptor.qualifier = &s_usb_device_qualifier;
    tusb_cfg.descriptor.high_speed_config = s_usb_hs_config_desc;
#endif
    tusb_cfg.task.priority = ESP_USB_TINYUSB_TASK_PRIO;

    ret = tinyusb_driver_install(&tusb_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed: %s",
                 esp_err_to_name(ret));
        goto fail;
    }

    s_usb.running = true;
    if (xTaskCreate(usb_rx_task, "usb_rx", ESP_USB_RX_TASK_STACK, NULL,
                    ESP_USB_RX_TASK_PRIO, &s_usb.rx_task) != pdPASS) {
        s_usb.running = false;
        tinyusb_driver_uninstall();
        goto nomem;
    }

    s_usb.installed = true;
    s_usb.if_handle.state = INIT;
    ESP_LOGI(TAG, "Hosted USB transport ready (max=%u)", ESP_USB_MAX_XFER);
    return &s_usb.if_handle;

nomem:
    ret = ESP_ERR_NO_MEM;
fail:
    if (s_usb.rx_done)
        vSemaphoreDelete(s_usb.rx_done);
    if (s_usb.rx_sem)
        vSemaphoreDelete(s_usb.rx_sem);
    if (s_usb.rx_queue)
        vQueueDelete(s_usb.rx_queue);
    if (s_usb.rx_stream)
        heap_caps_free(s_usb.rx_stream);
    memset(&s_usb, 0, sizeof(s_usb));
    ESP_LOGE(TAG, "USB transport init failed: %s", esp_err_to_name(ret));
    return NULL;
}

static int32_t esp_usb_write(interface_handle_t *handle,
                             interface_buffer_handle_t *buf_handle)
{
    struct esp_payload_header header = {0};
    struct esp_payload_header *hdr = &header;
#if CFG_TUD_VENDOR_TX_BUFSIZE == 0
    uint8_t *frame;
#endif
    size_t frame_len;
    bool committed = false;
    esp_err_t ret;

    if (!handle || !buf_handle || !buf_handle->payload ||
        !buf_handle->payload_len || !s_usb.running ||
        s_usb.soft_reset_pending || s_usb.detached_pending || s_usb.rx_discarding)
        return ESP_FAIL;

    frame_len = sizeof(*hdr) + buf_handle->payload_len;
    if (frame_len > ESP_USB_MAX_XFER) {
        ESP_LOGE(TAG, "USB frame too large: %u", (unsigned)frame_len);
        return ESP_FAIL;
    }

    hdr->if_type = buf_handle->if_type;
    hdr->if_num = buf_handle->if_num;
    hdr->flags = buf_handle->flag;
    hdr->packet_type = buf_handle->pkt_type;
    hdr->len = htole16(buf_handle->payload_len);
    hdr->offset = htole16(sizeof(*hdr));
    if (hdr->if_type == ESP_TEST_IF)
        debug_raw_tp_set_seq(hdr, buf_handle->raw_tp_seq);

#if CFG_TUD_VENDOR_TX_BUFSIZE > 0
    ret = usb_write_frame(hdr, buf_handle->payload, buf_handle->payload_len,
                          &committed);
#else
    frame = heap_caps_aligned_alloc(4, frame_len, MALLOC_CAP_DMA);
    if (!frame)
        return ESP_FAIL; /* write() returns payload bytes or a negative error */
    memcpy(frame, hdr, sizeof(*hdr));
    memcpy(frame + sizeof(*hdr), buf_handle->payload, buf_handle->payload_len);
    ret = usb_write_all(frame, frame_len, &committed);
    heap_caps_free(frame);
#endif

    /* A record that failed after its first byte was published leaves the
     * byte stream ambiguous: never append a later frame to it. A record
     * that timed out before any byte was accepted (host not reading or
     * bus suspended) is an ordinary drop. */
    if (ret != ESP_OK && committed && tud_vendor_n_mounted(0)) {
        s_usb.soft_reset_pending = true;
        usb_wake_rx_task();
    }
    return ret == ESP_OK ? (int32_t)buf_handle->payload_len : ESP_FAIL;
}

static int esp_usb_read(interface_handle_t *handle,
                        interface_buffer_handle_t *buf_handle)
{
    if (!handle || !buf_handle || !s_usb.rx_queue)
        return ESP_FAIL;

    if (!s_usb.running || s_usb.soft_reset_pending ||
        s_usb.detached_pending || s_usb.rx_discarding)
        return 0;
    if (xQueueReceive(s_usb.rx_queue, buf_handle, pdMS_TO_TICKS(10)) != pdTRUE)
        return 0;
    if (!s_usb.running || s_usb.soft_reset_pending ||
        s_usb.detached_pending || s_usb.rx_discarding) {
        if (buf_handle->free_buf_handle && buf_handle->priv_buffer_handle)
            buf_handle->free_buf_handle(buf_handle->priv_buffer_handle);
        memset(buf_handle, 0, sizeof(*buf_handle));
        return 0;
    }
    usb_wake_rx_task();
    return buf_handle->payload_len;
}

static esp_err_t esp_usb_reset(interface_handle_t *handle)
{
    if (!handle)
        return ESP_ERR_INVALID_ARG;

    s_usb.soft_reset_pending = true;
    usb_wake_rx_task();
    return ESP_OK;
}

static void esp_usb_deinit(interface_handle_t *handle)
{
    (void)handle;
    if (!s_usb.installed)
        return;

    s_usb.running = false;
    usb_wake_rx_task();
    if (xSemaphoreTake(s_usb.rx_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "USB RX task did not stop; refusing to free live storage");
        esp_restart();
        return;
    }

    tinyusb_driver_uninstall();

    if (s_usb.rx_queue) {
        usb_purge_rx_queue();
        vQueueDelete(s_usb.rx_queue);
    }
    if (s_usb.rx_done)
        vSemaphoreDelete(s_usb.rx_done);
    if (s_usb.rx_sem)
        vSemaphoreDelete(s_usb.rx_sem);
    if (s_usb.rx_stream)
        heap_caps_free(s_usb.rx_stream);

    memset(&s_usb, 0, sizeof(s_usb));
}

interface_context_t *hosted_usb_insert(int (*event_handler)(uint8_t val))
{
    memset(&s_context, 0, sizeof(s_context));
    s_context.type = USB;
    s_context.if_ops = &s_if_ops;
    s_context.event_handler = event_handler;
    ESP_LOGI(TAG, "Using Hosted USB interface");
    return &s_context;
}

int hosted_usb_remove(void)
{
    /* The registry deinitializes an active transport before removal. */
    memset(&s_context, 0, sizeof(s_context));
    return 0;
}

uint32_t hosted_usb_rx_buf_size(void)
{
    return ESP_USB_MAX_XFER;
}

esp_err_t hosted_usb_boot_event(uint32_t cap, uint32_t ext_cap)
{
    struct esp_internal_bootup_event *event;
    struct fw_data *fw_p;
    interface_buffer_handle_t buf_handle = {0};
    uint8_t *pos;
    uint16_t len = 0;
    uint32_t cap_le;
    uint32_t rx_buf_sz;
    BaseType_t queued;

    s_usb.boot_cap = cap;
    s_usb.boot_ext_cap = ext_cap;
    s_usb.boot_cap_valid = true;

    buf_handle.payload = heap_caps_malloc(ESP_USB_MAX_XFER, MALLOC_CAP_8BIT);
    if (!buf_handle.payload)
        return ESP_ERR_NO_MEM;
    memset(buf_handle.payload, 0, ESP_USB_MAX_XFER);

    buf_handle.priv_buffer_handle = buf_handle.payload;
    buf_handle.free_buf_handle = heap_caps_free;
    buf_handle.if_type = ESP_INTERNAL_IF;
    buf_handle.if_num = 0;
    buf_handle.pkt_type = PACKET_TYPE_EVENT;

    event = (struct esp_internal_bootup_event *)buf_handle.payload;
    event->header.event_code = ESP_INTERNAL_BOOTUP_EVENT;
    event->header.status = 0;
    pos = event->data;

    *pos++ = ESP_BOOTUP_FIRMWARE_CHIP_ID;
    *pos++ = LENGTH_1_BYTE;
    *pos++ = CONFIG_IDF_FIRMWARE_CHIP_ID;
    len += 3;

    *pos++ = ESP_BOOTUP_CAPABILITY;
    *pos++ = LENGTH_4_BYTE;
    cap_le = htole32(cap);
    memcpy(pos, &cap_le, sizeof(cap_le));
    pos += sizeof(cap_le);
    len += 2 + sizeof(cap_le);

    if (ext_cap) {
        uint32_t ext_cap_le = htole32(ext_cap);

        *pos++ = ESP_BOOTUP_EXT_CAPABILITY;
        *pos++ = sizeof(ext_cap_le);
        memcpy(pos, &ext_cap_le, sizeof(ext_cap_le));
        pos += sizeof(ext_cap_le);
        len += 2 + sizeof(ext_cap_le);
    }

/* RCP nonce is published only by CMD_SET_RADIO_SERVICE after activation. */

    esp_hosted_add_boot_mac_tlv(&pos, &len);

    *pos++ = ESP_BOOTUP_RX_BUF_SIZE;
    *pos++ = LENGTH_4_BYTE;
    rx_buf_sz = htole32(hosted_usb_rx_buf_size());
    memcpy(pos, &rx_buf_sz, sizeof(rx_buf_sz));
    pos += sizeof(rx_buf_sz);
    len += 2 + sizeof(rx_buf_sz);

    *pos++ = ESP_BOOTUP_FW_DATA;
    *pos++ = sizeof(struct fw_data);
    len += 2;
    fw_p = (struct fw_data *)pos;
    fw_p->last_reset_reason = htole32(rtc_get_reset_reason(0));
    memcpy(fw_p->version.project_name, PROJECT_NAME, strlen(PROJECT_NAME));
    fw_p->version.project_name[strlen(PROJECT_NAME)] = '\0';
    fw_p->version.major1 = PROJECT_VERSION_MAJOR_1;
    fw_p->version.major2 = PROJECT_VERSION_MAJOR_2;
    fw_p->version.minor = PROJECT_VERSION_MINOR;
    fw_p->version.revision_patch_1 = PROJECT_REVISION_PATCH_1;
    fw_p->version.revision_patch_2 = PROJECT_REVISION_PATCH_2;
    pos += sizeof(struct fw_data);
    len += sizeof(struct fw_data);

    event->len = len;
    event->header.len = htole16(len + 1);
    buf_handle.payload_len = len + sizeof(struct esp_internal_bootup_event);

    queued = send_to_host(PRIO_Q_HIGH, &buf_handle);
    if (queued != pdTRUE) {
        heap_caps_free(buf_handle.payload);
        return ESP_FAIL;
    }

    /* A successfully queued boot event also satisfies an earlier READY
     * replay request, avoiding a duplicate incarnation event. */
    s_usb.ready_replay_pending = false;
    return ESP_OK;
}
