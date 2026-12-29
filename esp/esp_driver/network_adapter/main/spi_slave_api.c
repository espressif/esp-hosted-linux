// SPDX-License-Identifier: Apache-2.0
// Copyright 2015-2021 Espressif Systems (Shanghai) PTE LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "sdkconfig.h"
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <rom/rtc.h>
#include "esp.h"
#include "esp_log.h"
#include "interface.h"
#include "hosted_transport_backend.h"
#include "hosted_boot_event.h"
#include "hosted_spi_common.h"
#include "driver/spi_slave.h"
#include "driver/gpio.h"
#include "endian.h"
#include "freertos/task.h"
#include "stats.h"
#include "soc/gpio_reg.h"
#include "esp_fw_version.h"
#ifdef CONFIG_ESP_HOSTED_RCP
#include "esp_rcp.h"
#endif

// de-assert HS signal on CS, instead of at end of transaction
#if defined(CONFIG_ESP_SPI_DEASSERT_HS_ON_CS)
#define HS_DEASSERT_ON_CS (1)
#else
#define HS_DEASSERT_ON_CS (0)
#endif

static const char TAG[] = "FW_SPI";
#define SPI_BITS_PER_WORD           8
#define SPI_MODE_0              0
#define SPI_MODE_1              1
#define SPI_MODE_2              2
#define SPI_MODE_3              3

#if CONFIG_ESP_SPI_MODE < SPI_MODE_0 || CONFIG_ESP_SPI_MODE > SPI_MODE_3
#error "CONFIG_ESP_SPI_MODE must be in range 0..3"
#endif

#define SPI_DMA_ALIGNMENT_BYTES 4
#define SPI_DMA_ALIGNMENT_MASK  (SPI_DMA_ALIGNMENT_BYTES-1)
#define IS_SPI_DMA_ALIGNED(VAL) (!(((uintptr_t)(VAL)) & SPI_DMA_ALIGNMENT_MASK))
#define MAKE_SPI_DMA_ALIGNED(VAL)  (VAL += SPI_DMA_ALIGNMENT_BYTES - \
                ((VAL)& SPI_DMA_ALIGNMENT_MASK))

#define GPIO_MOSI CONFIG_ESP_HOSTED_SPI_GPIO_MOSI
#define GPIO_MISO CONFIG_ESP_HOSTED_SPI_GPIO_MISO
#define GPIO_SCLK CONFIG_ESP_HOSTED_SPI_GPIO_SCLK
#define GPIO_CS   CONFIG_ESP_HOSTED_SPI_GPIO_CS

/* Chipset specific configurations */
#ifdef CONFIG_IDF_TARGET_ESP32

#if (CONFIG_ESP_SPI_CONTROLLER == 3)
#define ESP_SPI_CONTROLLER  2
#elif (CONFIG_ESP_SPI_CONTROLLER == 2)
#define ESP_SPI_CONTROLLER  1
#else
#error "Please choose correct SPI controller"
#endif

#define DMA_CHAN            ESP_SPI_CONTROLLER


#elif defined CONFIG_IDF_TARGET_ESP32S2

#define ESP_SPI_CONTROLLER      1
#define DMA_CHAN            ESP_SPI_CONTROLLER


#elif defined CONFIG_IDF_TARGET_ESP32C3

#define ESP_SPI_CONTROLLER      1
#define DMA_CHAN            SPI_DMA_CH_AUTO


#elif defined CONFIG_IDF_TARGET_ESP32S3

#define ESP_SPI_CONTROLLER      1
#define DMA_CHAN            SPI_DMA_CH_AUTO


#elif defined CONFIG_IDF_TARGET_ESP32C2

#define ESP_SPI_CONTROLLER      1
#define DMA_CHAN            SPI_DMA_CH_AUTO


#elif defined CONFIG_IDF_TARGET_ESP32C5

#define ESP_SPI_CONTROLLER     1
#define DMA_CHAN               SPI_DMA_CH_AUTO


#elif defined CONFIG_IDF_TARGET_ESP32C6

#define ESP_SPI_CONTROLLER      1
#define DMA_CHAN            SPI_DMA_CH_AUTO


#elif defined CONFIG_IDF_TARGET_ESP32C61

#define ESP_SPI_CONTROLLER      1
#define DMA_CHAN            SPI_DMA_CH_AUTO


#elif defined CONFIG_IDF_TARGET_ESP32S31

#define ESP_SPI_CONTROLLER      1
#define DMA_CHAN            SPI_DMA_CH_AUTO


#endif
/* Max SPI slave CLK in IO_MUX tested in IDF:
 * ESP32: 10MHz
 * ESP32-C2/C3/S2/S3: 40MHz
 * ESP32-C6: 26MHz
 */

#define SPI_QUEUE_SIZE          3

#define SPI_TX_QUEUE_SIZE       CONFIG_ESP_SPI_TX_Q_SIZE
#define SPI_RX_QUEUE_SIZE       CONFIG_ESP_SPI_RX_Q_SIZE

static interface_context_t context;
static interface_handle_t if_handle_g;
static uint8_t gpio_handshake;
static uint8_t gpio_data_ready;
static QueueHandle_t spi_rx_queue[MAX_PRIORITY_QUEUES] = {NULL};
static QueueHandle_t spi_tx_queue[MAX_PRIORITY_QUEUES] = {NULL};

/* One transaction armed, one completed and being processed. */
#define SPI_SLOT_NUM            2
#define SPI_RX_POOL_SIZE        (SPI_SLOT_NUM + SPI_RX_QUEUE_SIZE + 2)

typedef struct {
    spi_slave_transaction_t trans;
    uint8_t *dma_tx;
    bool in_use;
    bool has_tx;
    bool is_raw_tp;
    bool reboot_ack;
    bool packed;            /* frames were appended to the first one */
    size_t tx_wire_len;
    uint32_t raw_tp_run_id;
    uint16_t raw_tp_frames;
} spi_slot_t;

static spi_slot_t s_slots[SPI_SLOT_NUM];

/*
 * Frame packing (ESP_EXT_CAP_SPI_PACK, struct esp_spi_pack_config): 0 while
 * off, else the most bytes one transaction may carry, the smaller of
 * RX_BUF_SIZE and the host's transaction size. Set from the host's config
 * frame, cleared with every boot event, read when arming a transaction.
 */
static volatile uint32_t s_pack_limit;

/*
 * The most bytes the next slot may carry, as announced with the slot armed
 * last (struct esp_spi_pack_end): the host clocks no more unless it has more to
 * send. 0 if nothing was announced, which leaves s_pack_limit.
 */
static size_t s_next_limit;

/*
 * How many more slots announce the full size. A slot that took several frames
 * or left some waiting sets it: a stream has gaps, and a limit of one frame
 * after each of them would cost it a transaction.
 */
#define SPI_FULL_SIZE_SLOTS     16
static uint8_t s_full_size_slots;

static inline bool spi_pack_frame_type(uint8_t if_type)
{
    return if_type == ESP_STA_IF || if_type == ESP_AP_IF ||
           if_type == ESP_TEST_IF;
}

static inline size_t spi_pack_align(size_t pos)
{
    return (pos + 3) & ~(size_t)3;
}

/* The host's transaction size while packing is off (its SPI_BUF_SIZE). */
#define SPI_UNPACKED_XFER_LEN   1600

_Static_assert(RX_BUF_SIZE % 4 == 0 && RX_BUF_SIZE >= SPI_UNPACKED_XFER_LEN,
               "CONFIG_ESP_SPI_BUF_SIZE must be a multiple of 4, at least 1600");

/* Bytes the host clocks per transaction, as far as this side knows. */
static inline size_t spi_wire_len(size_t pack_limit)
{
    size_t n = pack_limit ? pack_limit : SPI_UNPACKED_XFER_LEN;

    return n < RX_BUF_SIZE ? n : RX_BUF_SIZE;
}
static QueueHandle_t s_rx_buf_pool = NULL;
static uint8_t *s_emergency_rx_buf = NULL;
static bool s_emergency_rx_in_use = false;
static TaskHandle_t s_spi_post_process_task_hdl = NULL;

#if HS_DEASSERT_ON_CS
static SemaphoreHandle_t wait_cs_deassert_sem;
#endif

static interface_handle_t * esp_spi_init(void);
static int32_t esp_spi_write(interface_handle_t *handle,
                             interface_buffer_handle_t *buf_handle);
static int esp_spi_read(interface_handle_t *if_handle, interface_buffer_handle_t * buf_handle);
static esp_err_t esp_spi_reset(interface_handle_t *handle);
static void esp_spi_deinit(interface_handle_t *handle);
static void esp_spi_read_done(void *handle);
static void queue_next_transaction(void);

static esp_err_t spi_validate_output_gpio(int gpio, const char *name)
{
    if (gpio < 0 || gpio >= GPIO_NUM_MAX ||
#if !defined(GPIO_OUT1_W1TS_REG) || !defined(GPIO_OUT1_W1TC_REG)
        gpio >= 32 ||
#else
        gpio >= 64 ||
#endif
        !GPIO_IS_VALID_OUTPUT_GPIO(gpio)) {
        ESP_LOGE(TAG, "Invalid SPI %s GPIO %d for output", name, gpio);
        return ESP_ERR_INVALID_ARG;
    }
    if (gpio == GPIO_MOSI || gpio == GPIO_MISO ||
        gpio == GPIO_SCLK || gpio == GPIO_CS) {
        ESP_LOGE(TAG, "SPI %s GPIO %d collides with SPI bus pin", name, gpio);
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

/* Caller must validate gpio via spi_validate_output_gpio() before calling. */
static inline void IRAM_ATTR spi_gpio_set_high(uint8_t gpio)
{
#ifdef GPIO_OUT1_W1TS_REG
    if (gpio >= 32) {
        WRITE_PERI_REG(GPIO_OUT1_W1TS_REG, (1U << (gpio - 32)));
        return;
    }
#endif
    WRITE_PERI_REG(GPIO_OUT_W1TS_REG, (1U << gpio));
}

/* Caller must validate gpio via spi_validate_output_gpio() before calling. */
static inline void IRAM_ATTR spi_gpio_set_low(uint8_t gpio)
{
#ifdef GPIO_OUT1_W1TC_REG
    if (gpio >= 32) {
        WRITE_PERI_REG(GPIO_OUT1_W1TC_REG, (1U << (gpio - 32)));
        return;
    }
#endif
    WRITE_PERI_REG(GPIO_OUT_W1TC_REG, (1U << gpio));
}

if_ops_t if_ops = {
    .init = esp_spi_init,
    .write = esp_spi_write,
    .read = esp_spi_read,
    .reset = esp_spi_reset,
    .deinit = esp_spi_deinit,
};

interface_context_t *hosted_spi_insert(int (*event_handler)(uint8_t val))
{
    ESP_LOGI(TAG, "Using SPI interface");
    memset(&context, 0, sizeof(context));

    context.type = SPI;
    context.if_ops = &if_ops;
    context.event_handler = event_handler;

    return &context;
}

int hosted_spi_remove(void)
{
    memset(&context, 0, sizeof(context));
    return 0;
}

#if HS_DEASSERT_ON_CS
static void IRAM_ATTR gpio_disable_hs_isr_handler(void* arg)
{
    int level = gpio_get_level(GPIO_CS);
    if (level == 0) {
        /* CS is asserted, disable HS */
        spi_gpio_set_low(gpio_handshake);
    } else {
        /* Last transaction complete, populate next one */
        if (wait_cs_deassert_sem)
            xSemaphoreGive(wait_cs_deassert_sem);
    }
}

static void register_hs_disable_pin(uint32_t gpio_num)
{
    if (gpio_num != -1) {
        gpio_reset_pin(gpio_num);

        gpio_config_t slave_disable_hs_pin_conf={
            .intr_type=GPIO_INTR_DISABLE,
            .mode=GPIO_MODE_INPUT,
            .pin_bit_mask=(1ULL<<gpio_num)
        };
        slave_disable_hs_pin_conf.pull_up_en = 1;
        gpio_config(&slave_disable_hs_pin_conf);
        gpio_set_intr_type(gpio_num, GPIO_INTR_ANYEDGE);
        gpio_install_isr_service(0);
        gpio_isr_handler_add(gpio_num, gpio_disable_hs_isr_handler, NULL);
    }
}
#endif

uint32_t hosted_spi_rx_buf_size(void)
{
    return RX_BUF_SIZE;
}

esp_err_t hosted_spi_boot_event(uint32_t cap, uint32_t ext_cap)
{
    struct esp_payload_header *header __attribute__((unused));
    interface_buffer_handle_t buf_handle = {0};
    uint16_t frame_len;
    esp_err_t ret;

    /* A new session starts unpacked until the host configures packing. */
    s_pack_limit = 0;
    /* 1600 bytes have no room behind a full-size frame. */
    if (RX_BUF_SIZE > SPI_UNPACKED_XFER_LEN)
        ext_cap |= ESP_EXT_CAP_SPI_PACK;

    memset(&buf_handle, 0, sizeof(buf_handle));

    buf_handle.payload = heap_caps_calloc(1, ESP_BOOTUP_EVENT_BUF_SIZE, MALLOC_CAP_DMA);
    if (!buf_handle.payload) {
        ESP_LOGE(TAG,
                 "Boot-event DMA allocation failed bytes=%u free_dma=%u largest_dma=%u",
                 ESP_BOOTUP_EVENT_BUF_SIZE,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
        return ESP_ERR_NO_MEM;
    }

    buf_handle.priv_buffer_handle = buf_handle.payload;
    buf_handle.free_buf_handle = heap_caps_free;

    ret = esp_hosted_build_boot_event(buf_handle.payload, ESP_BOOTUP_EVENT_BUF_SIZE,
                                      cap, ext_cap, SPI, CONFIG_ESP_HOSTED_SPI_SLAVE_MAX_CLK_MHZ,
                                      RX_BUF_SIZE, &frame_len);
    if (ret != ESP_OK) {
        heap_caps_free(buf_handle.payload);
        return ret;
    }
    buf_handle.payload_len = frame_len;
    header = (struct esp_payload_header *)buf_handle.payload;

#if CONFIG_ESP_SPI_CHECKSUM
    header->checksum = htole16(compute_checksum(buf_handle.payload, buf_handle.payload_len));
#endif

    xQueueSend(spi_tx_queue[PRIO_Q_HIGH], &buf_handle, portMAX_DELAY);

    /* Arm the initial SPI slot; because no prior dummy slot is mounted at
     * startup, spi_post_setup_cb() asserts both data_ready and handshake
     * once the boot frame's DMA descriptor is loaded. */
    queue_next_transaction();

    return ESP_OK;
}

/*
 * Two-stage SPI E2H readiness contract:
 * 1. Slot setup (spi_post_setup_cb):
 *    - HANDSHAKE is asserted only after spi_intr() has loaded the active
 *      slot's DMA descriptors and armed the slave peripheral. The host
 *      never clocks a transfer unless HANDSHAKE is high.
 *    - When the armed slot itself carries an E2H payload (slot->has_tx,
 *      including the initial boot-up event in slot 0), DATA_READY is raised
 *      here together with HANDSHAKE so the host cannot observe
 *      (HANDSHAKE && DATA_READY) before the TX DMA descriptor is armed.
 * 2. Runtime wake-up behind an armed idle dummy slot (esp_spi_write):
 *    - When the slave is idle (spi_tx_queue[] empty), queue_next_transaction()
 *      arms a dummy slot (0xF header, slot->has_tx == false) with HANDSHAKE
 *      high and DATA_READY low so the host may still initiate H2E transfers.
 *    - ESP-IDF's spi_slave driver cannot replace an already-armed dummy DMA
 *      descriptor in place without a master clock cycle. When esp_spi_write()
 *      enqueues an E2H frame while an idle dummy slot is armed, it raises
 *      DATA_READY ("E2H TX pending") to wake the host. The host clocks out
 *      and discards the armed dummy slot (spi_is_dummy_rx()), whose completion
 *      triggers queue_next_transaction() to arm the queued E2H frame in the
 *      next slot.
 */
static bool spi_tx_queues_pending(void)
{
    return uxQueueMessagesWaiting(spi_tx_queue[PRIO_Q_HIGH]) ||
           uxQueueMessagesWaiting(spi_tx_queue[PRIO_Q_MID]) ||
           uxQueueMessagesWaiting(spi_tx_queue[PRIO_Q_LOW]);
}

/*
 * Synchronize DATA_READY when arming an idle dummy slot (slot->has_tx == false).
 *
 * Clear DATA_READY first, issue a full barrier, and recheck spi_tx_queue[].
 * Because esp_spi_write() enqueues into spi_tx_queue[] before asserting
 * DATA_READY, this store-before-load ordering guarantees that a concurrent
 * producer cannot have its DATA_READY wakeup clobbered while an idle dummy
 * slot is being prepared.
 */
static bool spi_sync_dummy_slot_data_ready(void)
{
    spi_gpio_set_low(gpio_data_ready);
    __sync_synchronize();
    if (spi_tx_queues_pending()) {
        spi_gpio_set_high(gpio_data_ready);
        return true;
    }
    return false;
}

/* Invoked only after ESP-IDF has armed the active SPI DMA descriptor. */
static void IRAM_ATTR spi_post_setup_cb(spi_slave_transaction_t *trans)
{
    const spi_slot_t *slot = trans ? (const spi_slot_t *)trans->user : NULL;

    if (slot && slot->has_tx)
        spi_gpio_set_high(gpio_data_ready);
    spi_gpio_set_high(gpio_handshake);
}

/* Invoked after transaction is sent/received.
 * Use this to set the handshake line low */
static void IRAM_ATTR spi_post_trans_cb(spi_slave_transaction_t *trans)
{
    /*
     * Completion is authoritative: the descriptor just consumed by the
     * master is no longer available for another transfer.  Always drop
     * handshake here, even when the CS-edge fence is enabled.  The CS-low
     * ISR remains the earlier guard while a transaction is active, but it
     * must not be the only mechanism that retires READY; a delayed/missed
     * GPIO edge could otherwise let the host clock the completed descriptor
     * again before queue_next_transaction() arms its replacement.
     */
    spi_gpio_set_low(gpio_handshake);
}

static bool get_next_tx_buffer(interface_buffer_handle_t *buf_handle)
{
    esp_err_t ret = ESP_OK;

    if (!buf_handle) {
        return false;
    }

    while (1) {
        memset(buf_handle, 0, sizeof(*buf_handle));

        ret = esp_hosted_spi_queue_receive(spi_tx_queue, buf_handle);

        if (ret == pdTRUE && buf_handle->payload) {
            if (buf_handle->if_type == ESP_TEST_IF &&
                !debug_raw_tp_is_run_active(buf_handle->raw_tp_run_id)) {
                if (buf_handle->free_buf_handle && buf_handle->priv_buffer_handle) {
                    buf_handle->free_buf_handle(buf_handle->priv_buffer_handle);
                    buf_handle->priv_buffer_handle = NULL;
                }
                continue;
            }
            return true;
        }
        break;
    }

    return false;
}

/*
 * Linux clocks a full fixed-size SPI transaction to receive an advertised
 * E2H frame even when it has no H2E payload to send. In that case it sends
 * zeroes. This is transport idle, not a truncated RCP frame. No frame starts
 * with an all-zero header; with RCP, accept only the exact all-zero
 * transaction so any nonzero malformed bytes remain fail-closed once an RCP
 * session is active.
 */
static bool spi_is_host_idle_transaction(const uint8_t *buf, size_t received)
{
#ifdef CONFIG_ESP_HOSTED_RCP
    size_t n = received;
#else
    size_t n = sizeof(struct esp_payload_header);
    (void)received;
#endif

    while (n && !buf[n - 1])
        n--;
    return !n;
}

static void spi_fail_rcp_rx(const struct esp_payload_header *header,
                            const char *reason)
{
#ifdef CONFIG_ESP_HOSTED_RCP
    if (esp_hosted_rcp_fail_closed_required()) {
        ESP_LOGE(TAG, "RCP SPI H2E stream may be truncated: %s if=%u type=%u",
                 reason, header ? header->if_type : 0xff,
                 header ? header->packet_type : 0xff);
        esp_hosted_rcp_fatal_restart(reason);
    }
#else
    (void)header;
    (void)reason;
#endif
}

/* The host's struct esp_spi_pack_config: switch frame packing on or off. */
static void spi_pack_configure(const uint8_t *payload, uint16_t len)
{
    struct esp_spi_pack_config cfg;
    uint32_t xfer_len;

    if (len < sizeof(cfg)) {
        ESP_LOGW(TAG, "Short SPI pack config (%u bytes) ignored", len);
        return;
    }
    memcpy(&cfg, payload, sizeof(cfg));
    xfer_len = le32toh(cfg.xfer_len);
    if (cfg.version != ESP_SPI_PACK_VERSION ||
        !(cfg.flags & ESP_SPI_PACK_F_ENABLE) || xfer_len < 1600) {
        s_pack_limit = 0;
        ESP_LOGI(TAG, "SPI frame packing off");
        return;
    }
    s_pack_limit = xfer_len < RX_BUF_SIZE ? xfer_len : RX_BUF_SIZE;
    ESP_LOGI(TAG, "SPI frame packing on: up to %u bytes per transaction",
             (unsigned)s_pack_limit);
}

/*
 * Bytes of a packed H2E transaction: the first frame (first_len bytes, already
 * validated) and every data frame after it, each 4-byte aligned, up to an
 * all-zero header or the clocked length. A malformed follower ends the walk;
 * the frames before it are still delivered.
 */
static uint32_t spi_pack_rx_span(uint8_t *buf, uint32_t first_len, size_t received)
{
    static const struct esp_payload_header zero_header;
    uint32_t end = first_len;
    size_t pos = spi_pack_align(first_len);

    while (pos + sizeof(struct esp_payload_header) <= received) {
        struct esp_payload_header *h = (struct esp_payload_header *)(buf + pos);
        uint16_t len = le16toh(h->len), offset = le16toh(h->offset);
#if CONFIG_ESP_SPI_CHECKSUM
        uint16_t rx_checksum;
#endif

        if (!memcmp(h, &zero_header, sizeof(*h)))
            break;
        if (!spi_pack_frame_type(h->if_type) || !len ||
            !ESP_OFFSET_VALID(offset) || offset > received - pos ||
            len > received - pos - offset) {
            ESP_LOGE(TAG, "Bad packed H2E frame at %u: if=%u len=%u offset=%u",
                     (unsigned)pos, h->if_type, len, offset);
            break;
        }
#if CONFIG_ESP_SPI_CHECKSUM
        rx_checksum = le16toh(h->checksum);
        h->checksum = 0;
        if (compute_checksum((uint8_t *)h, len + offset) != rx_checksum) {
            ESP_LOGE(TAG, "Packed H2E frame at %u: checksum mismatch",
                     (unsigned)pos);
            break;
        }
#endif
        end = pos + offset + len;
        pos = spi_pack_align(end);
    }
    return end;
}

static int process_spi_rx(interface_buffer_handle_t *buf_handle, size_t received)
{
    int ret = 0;
    struct esp_payload_header *header = NULL;
    uint16_t len = 0, offset = 0;
#if CONFIG_ESP_SPI_CHECKSUM
    uint16_t rx_checksum = 0, checksum = 0;
#endif

    /* Validate received buffer. Drop invalid buffer. */

    if (!buf_handle || !buf_handle->payload || received < sizeof(*header) ||
        received > RX_BUF_SIZE) {
        ESP_LOGE(TAG, "%s: Invalid params or short SPI header", __func__);
        return -1;
    }

    header = (struct esp_payload_header *) buf_handle->payload;
    if (header->if_type >= ESP_MAX_IF) {
        spi_fail_rcp_rx(header, "invalid SPI H2E interface type");
        return -1;
    }
    len = le16toh(header->len);
    offset = le16toh(header->offset);

    if (len == 0) {
        if (spi_is_host_idle_transaction(buf_handle->payload, received))
            return -1;
        spi_fail_rcp_rx(header, "zero SPI H2E payload");
        return -1;
    }
    if (!ESP_OFFSET_VALID(offset) || offset > received ||
        len > received - offset) {
        ESP_LOGE(TAG, "Drop invalid pkt: len=%d offset=%d", len, offset);
        spi_fail_rcp_rx(header, "invalid SPI H2E length/offset");
        return -1;
    }

#if CONFIG_ESP_SPI_CHECKSUM
    rx_checksum = le16toh(header->checksum);
    header->checksum = 0;

    if (len + offset > RX_BUF_SIZE) {
        ESP_LOGD(TAG, "total len too large: %d", len + offset);
        spi_fail_rcp_rx(header, "SPI H2E frame too large");
        return -1;
    }
    checksum = compute_checksum(buf_handle->payload, len + offset);

    if (checksum != rx_checksum) {
        ESP_LOGD(TAG, "checksum mismatch");
        spi_fail_rcp_rx(header, "SPI H2E checksum mismatch");
        return -1;
    }
#endif

    if (header->if_type == ESP_INTERNAL_IF &&
        header->packet_type == PACKET_TYPE_TRANSPORT_CONFIG) {
        spi_pack_configure(buf_handle->payload + offset, len);
        return 1;
    }

    /* Buffer is valid */
    buf_handle->if_type = header->if_type;
    buf_handle->if_num = header->if_num;
    buf_handle->free_buf_handle = esp_spi_read_done;
    buf_handle->payload_len = len + offset;
    if (s_pack_limit && spi_pack_frame_type(header->if_type))
        buf_handle->payload_len = spi_pack_rx_span(buf_handle->payload,
                                                   buf_handle->payload_len,
                                                   received);
    buf_handle->priv_buffer_handle = buf_handle->payload;

    ret = xQueueSend(spi_rx_queue[esp_hosted_spi_queue_priority(header->if_type)],
                     buf_handle, header->if_type == ESP_RCP_IF ?
                     pdMS_TO_TICKS(ESP_HOSTED_RCP_TX_TIMEOUT_MS) : portMAX_DELAY);

    if (ret != pdTRUE) {
        spi_fail_rcp_rx(header, "SPI H2E RX queue stalled");
        return -1;
    }

    return 0;
}

static inline void recycle_spi_rx_buf(uint8_t *rx_buf)
{
    if (!rx_buf) {
        return;
    }
    if (rx_buf == s_emergency_rx_buf) {
        s_emergency_rx_in_use = false;
    } else if (!s_rx_buf_pool || xQueueSend(s_rx_buf_pool, &rx_buf, 0) != pdTRUE) {
        free(rx_buf);
    }
}

/*
 * Append queued data frames to a slot whose first frame (pos bytes) is a data
 * frame, each 4-byte aligned, while they fit in limit bytes. Only this task
 * takes frames off the queues, so a peeked frame is the one received next.
 * Returns the end of the last frame; the caller marks it.
 */
static size_t spi_pack_tx(spi_slot_t *slot, size_t pos, size_t limit)
{
    QueueHandle_t q = spi_tx_queue[PRIO_Q_LOW];
    interface_buffer_handle_t next;

    for (;;) {
        size_t at = spi_pack_align(pos);

        if (at + sizeof(struct esp_payload_header) > limit ||
            xQueuePeek(q, &next, 0) != pdTRUE || !next.payload)
            break;
        if (next.if_type == ESP_TEST_IF &&
            !debug_raw_tp_is_run_active(next.raw_tp_run_id)) {
            /* A frame of a finished run: drop it as get_next_tx_buffer() does. */
            if (xQueueReceive(q, &next, 0) == pdTRUE &&
                next.free_buf_handle && next.priv_buffer_handle)
                next.free_buf_handle(next.priv_buffer_handle);
            continue;
        }
        if (!spi_pack_frame_type(next.if_type) || at + next.payload_len > limit)
            break;
        if (next.if_type == ESP_TEST_IF && slot->raw_tp_frames &&
            next.raw_tp_run_id != slot->raw_tp_run_id)
            break;
        if (xQueueReceive(q, &next, 0) != pdTRUE)
            break;

        memset(slot->dma_tx + pos, 0, at - pos);
        memcpy(slot->dma_tx + at, next.payload, next.payload_len);
        pos = at + next.payload_len;
        slot->packed = true;
        if (next.if_type == ESP_TEST_IF) {
            if (!slot->raw_tp_frames)
                slot->raw_tp_run_id = next.raw_tp_run_id;
            slot->raw_tp_frames++;
            slot->is_raw_tp = true;
        }
        if (next.free_buf_handle && next.priv_buffer_handle)
            next.free_buf_handle(next.priv_buffer_handle);
    }
    return pos;
}

/*
 * End what a slot carries (end bytes) with the limit for the next one: the full
 * size while frames come in numbers, else a single frame. Returns the limit, or
 * 0 if packing is off or there is no room to announce it.
 */
static size_t spi_pack_end(spi_slot_t *slot, size_t end, size_t pack_limit)
{
    struct esp_spi_pack_end mark = { .magic = ESP_SPI_PACK_END_MAGIC };
    size_t at = spi_pack_align(end);
    size_t next = SPI_UNPACKED_XFER_LEN;

    if (slot->packed || spi_tx_queues_pending())
        s_full_size_slots = SPI_FULL_SIZE_SLOTS;
    if (s_full_size_slots) {
        s_full_size_slots--;
        next = pack_limit;
    }
    if (at + sizeof(mark) > pack_limit)
        return 0;
    mark.next_len = htole16((uint16_t)next);
    mark.next_len_inv = htole16((uint16_t)~next);
    memset(slot->dma_tx + end, 0, at - end);
    memcpy(slot->dma_tx + at, &mark, sizeof(mark));
    return next;
}

static void queue_next_transaction(void)
{
    size_t pack_limit = s_pack_limit;
    size_t limit = pack_limit;
    esp_err_t ret = ESP_OK;
    spi_slot_t *slot = NULL;
    interface_buffer_handle_t buf_handle = {0};
    uint8_t *rx_buf = NULL;
    bool has_tx = false;
    int i = 0;

    /* 1. Find an idle slot */
    for (i = 0; i < SPI_SLOT_NUM; i++) {
        if (!s_slots[i].in_use) {
            slot = &s_slots[i];
            break;
        }
    }
    if (!slot) {
        ESP_LOGE(TAG, "FATAL: No free SPI transaction slot, restarting\n");
        esp_restart();
        return;
    }

    /* 2. Acquire RX buffer: pool -> emergency buffer -> the next one the
     * receive task gives back to the pool. The host waits so long. */
    if (s_rx_buf_pool && xQueueReceive(s_rx_buf_pool, &rx_buf, 0) == pdTRUE && rx_buf) {
        /* acquired from pool */
    } else if (!s_emergency_rx_in_use && s_emergency_rx_buf) {
        rx_buf = s_emergency_rx_buf;
        s_emergency_rx_in_use = true;
    } else {
        /* The receive task may itself wait until this task has sent a frame:
         * try one more buffer every 100 ms. No command takes 30 s. */
        for (i = 0; !rx_buf && i < 300; i++) {
            if (xQueueReceive(s_rx_buf_pool, &rx_buf, pdMS_TO_TICKS(100)) != pdTRUE) {
                rx_buf = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_DMA);
            }
        }
        if (!rx_buf) {
            ESP_LOGE(TAG, "FATAL: No RX buffer available for SPI transaction, restarting\n");
            esp_restart();
            return;
        }
    }

    /* 3. Mark slot in use BEFORE dequeuing TX buffer, guaranteeing resources are held */
    slot->in_use = true;
    slot->has_tx = false;
    slot->is_raw_tp = false;
    slot->reboot_ack = false;
    slot->packed = false;
    slot->tx_wire_len = 0;
    slot->raw_tp_run_id = 0;
    slot->raw_tp_frames = 0;

    if (s_next_limit && s_next_limit < limit)
        limit = s_next_limit;

    /* 4. Dequeue next TX buffer if available */
    has_tx = get_next_tx_buffer(&buf_handle);
    slot->has_tx = has_tx;
    if (has_tx) {
        slot->is_raw_tp = (buf_handle.if_type == ESP_TEST_IF);
        slot->tx_wire_len = buf_handle.payload_len;
        slot->raw_tp_run_id = buf_handle.raw_tp_run_id;
        slot->raw_tp_frames = slot->is_raw_tp ? 1 : 0;
        if (buf_handle.if_type == ESP_INTERNAL_IF &&
            buf_handle.payload_len >=
                sizeof(struct esp_payload_header) + sizeof(struct command_header)) {
            /* esp_spi_write() already placed the real wire header in
             * this queued payload; buf_handle.pkt_type is not populated
             * in the transport queue item. */
            const struct esp_payload_header *wire =
                (const struct esp_payload_header *)buf_handle.payload;
            uint16_t offset = le16toh(wire->offset);
            if (wire->if_type == ESP_INTERNAL_IF &&
                wire->packet_type == PACKET_TYPE_COMMAND_RESPONSE &&
                ESP_OFFSET_VALID(offset) &&
                offset <= buf_handle.payload_len &&
                sizeof(struct command_header) <=
                    buf_handle.payload_len - offset) {
                const struct command_header *cmd =
                    (const struct command_header *)(buf_handle.payload + offset);
                slot->reboot_ack = cmd->cmd_code == CMD_HOST_REBOOT &&
                                   cmd->cmd_status == CMD_RESPONSE_SUCCESS;
            }
        }

        memcpy(slot->dma_tx, buf_handle.payload, buf_handle.payload_len);
        if (buf_handle.free_buf_handle) {
            buf_handle.free_buf_handle(buf_handle.priv_buffer_handle);
            buf_handle.free_buf_handle = NULL;
        }
        if (pack_limit && spi_pack_frame_type(buf_handle.if_type))
            slot->tx_wire_len = spi_pack_tx(slot, slot->tx_wire_len, limit);
        s_next_limit = spi_pack_end(slot, slot->tx_wire_len, pack_limit);
        if (!s_next_limit) {
            /*
             * Zero the rest of what the host clocks. Past that, a zero
             * header after the last frame ends the frames even for a host
             * that has just switched to packing and clocks more than
             * expected.
             */
            size_t wire = spi_wire_len(pack_limit);
            size_t end = spi_pack_align(slot->tx_wire_len) + sizeof(struct esp_payload_header);
            if (end < wire)
                end = wire;
            if (end > RX_BUF_SIZE)
                end = RX_BUF_SIZE;
            if (slot->tx_wire_len < end)
                memset(slot->dma_tx + slot->tx_wire_len, 0, end - slot->tx_wire_len);
        }
    } else {
        /* No pending frame: prepare dummy header */
        memset(slot->dma_tx, 0, spi_wire_len(pack_limit));
        struct esp_payload_header *dummy_hdr = (struct esp_payload_header *)slot->dma_tx;
        dummy_hdr->if_type = 0xF;
        dummy_hdr->if_num  = 0xF;
        dummy_hdr->len     = 0;
        s_next_limit = spi_pack_end(slot, sizeof(*dummy_hdr), pack_limit);

        /* Clear data_ready before rechecking TX queues so a concurrent
         * esp_spi_write() producer cannot lose its wakeup. */
        (void)spi_sync_dummy_slot_data_ready();
    }

    /* 5. Set up transaction */
    memset(&slot->trans, 0, sizeof(spi_slave_transaction_t));
    /* Only the clocked bytes are read (process_spi_rx() takes their count). */
    memset(rx_buf, 0, sizeof(struct esp_payload_header));
    slot->trans.rx_buffer = rx_buf;
    slot->trans.tx_buffer = slot->dma_tx;
    slot->trans.user = slot;
    slot->trans.length = RX_BUF_SIZE * SPI_BITS_PER_WORD;

    ret = spi_slave_queue_trans(ESP_SPI_CONTROLLER, &slot->trans, portMAX_DELAY);
    if (ret != ESP_OK) {
        /* Invariant: Once a real E2H state/control frame is dequeued, either that exact frame
         * becomes an armed SPI transaction or the firmware incarnation is invalidated.
         */
        ESP_LOGE(TAG, "FATAL: Failed to queue next SPI transfer (0x%x), restarting\n", ret);
        esp_restart();
        return;
    }
}

static void spi_transaction_post_process_task(void* pvParameters)
{
    esp_err_t ret = ESP_OK;
    spi_slave_transaction_t *spi_trans = NULL;
    spi_slot_t *slot = NULL;
    interface_buffer_handle_t rx_buf_handle = {0};
    TickType_t last_idle_window = xTaskGetTickCount();

    for (;;) {
        bool reboot_after_ack = false;

        /* Previous descriptor was retired or safely re-armed. */
        esp_hosted_spi_idle_window(&last_idle_window);

        memset(&rx_buf_handle, 0, sizeof(rx_buf_handle));

        /* Await transmission result, after any kind of transmission a new packet
         * (dummy or real) must normally be placed in SPI slave.
         */
        spi_trans = NULL;
        slot = NULL;
        ret = spi_slave_get_trans_result(ESP_SPI_CONTROLLER, &spi_trans,
                                         portMAX_DELAY);

#if HS_DEASSERT_ON_CS
        /*
         * Never arm the replacement descriptor while CS is still asserted.
         * The edge ISR uses a binary semaphore only as a wake-up hint: an
         * unrelated/stale CS-high edge can leave a token behind, so consuming
         * one token is not proof that the current transaction's CS boundary
         * has completed.  Re-check the physical level after every wake and
         * drain any token left from the already-observed high level before the
         * next descriptor is queued.
         */
        if (wait_cs_deassert_sem) {
            while (gpio_get_level(GPIO_CS) == 0)
                xSemaphoreTake(wait_cs_deassert_sem, portMAX_DELAY);
            xSemaphoreTake(wait_cs_deassert_sem, 0);
        }
#endif

        if (spi_trans && spi_trans->user) {
            slot = (spi_slot_t *)spi_trans->user;
            reboot_after_ack = slot->reboot_ack;
        } else {
            slot = NULL;
        }

        /*
         * A packing host clocks every frame of a packed slot. A shorter
         * transaction means it no longer packs (a new host session, which
         * starts by rebooting this side): stop packing and drop the slot's
         * data frames rather than replay them, so its H2E side, such as
         * the reboot command, is still taken.
         */
        if (ret == ESP_OK && spi_trans && slot && slot->has_tx && slot->packed &&
            spi_trans->trans_len < slot->tx_wire_len * SPI_BITS_PER_WORD) {
            s_pack_limit = 0;
            ESP_LOGW(TAG, "Host stopped packing; dropped a packed E2H transaction");
        }

        /* Replay only an E2H frame whose real bytes were not clocked.
         * A short padded tail is not a reason to duplicate a complete frame.
         * Keep the exact descriptor (and reboot ACK ownership) until it
         * completes; do not consume the truncated H2E side.
         */
        if (ret == ESP_OK && spi_trans && slot && slot->has_tx && !slot->packed &&
            spi_trans->trans_len < slot->tx_wire_len * SPI_BITS_PER_WORD) {
            ESP_LOGW(TAG, "Short SPI E2H frame; re-arming descriptor");
            if (spi_trans->rx_buffer)
                memset(spi_trans->rx_buffer, 0, RX_BUF_SIZE);
            spi_trans->trans_len = 0;
            spi_gpio_set_high(gpio_data_ready);
            ret = spi_slave_queue_trans(ESP_SPI_CONTROLLER, spi_trans, portMAX_DELAY);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Failed to re-arm SPI descriptor (0x%x), restarting", ret);
                esp_restart();
            }
            continue;
        }

        if (ret != ESP_OK || !reboot_after_ack)
            queue_next_transaction();

        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "spi transmit error, ret : 0x%x\r\n", ret);
            if (slot) {
                if (slot->is_raw_tp) {
                    debug_raw_tp_tx_failed(slot->raw_tp_run_id, slot->raw_tp_frames);
                }
                if (spi_trans->rx_buffer) {
                    recycle_spi_rx_buf((uint8_t *)spi_trans->rx_buffer);
                }
                slot->reboot_ack = false;
                slot->in_use = false;
            }
            continue;
        }

        if (!spi_trans) {
            ESP_LOGW(TAG, "spi_trans fetched NULL\n");
            continue;
        }

        if (slot && slot->is_raw_tp) {
            debug_raw_tp_tx_complete(slot->raw_tp_run_id, slot->raw_tp_frames);
        }

        if (reboot_after_ack) {
            /* Ignore the host MOSI side of the ACK-clocking transaction. It
             * belongs to the old incarnation and must not cause new side effects
             * while a full firmware restart is already committed. */
            if (spi_trans->rx_buffer)
                recycle_spi_rx_buf((uint8_t *)spi_trans->rx_buffer);
            if (slot) {
                slot->reboot_ack = false;
                slot->in_use = false;
            }
            ESP_LOGW(TAG, "HOST_REBOOT ACK delivered over SPI; restarting firmware");
            vTaskDelay(pdMS_TO_TICKS(50));
            esp_restart();
            continue;
        }

        if (spi_trans->rx_buffer) {
            rx_buf_handle.payload = spi_trans->rx_buffer;
            /* Bound parsing by real clocked bytes, not the padded DMA allocation. */
            ret = process_spi_rx(&rx_buf_handle,
                                 spi_trans->trans_len / SPI_BITS_PER_WORD);

            /* free rx_buffer if process_spi_rx returns an error or dummy.
             * In success case it will be freed later via esp_spi_read_done */
            if (ret != ESP_OK) {
                recycle_spi_rx_buf((uint8_t *)spi_trans->rx_buffer);
            }
        }

        if (slot) {
            slot->reboot_ack = false;
            slot->in_use = false;
        }
    }
}

static interface_handle_t * esp_spi_init(void)
{
    esp_err_t ret = ESP_OK;

    /* Configuration for the SPI bus */
    spi_bus_config_t buscfg = {
        .mosi_io_num = GPIO_MOSI,
        .miso_io_num = GPIO_MISO,
        .sclk_io_num = GPIO_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = RX_BUF_SIZE,
#if 0
        /*
         * Moving ESP32 SPI slave interrupts in flash, Keeping it in IRAM gives crash,
         * While performing flash erase operation.
         */
        .intr_flags = ESP_INTR_FLAG_IRAM
#endif
    };

    ESP_LOGI(TAG, "Using SPI MODE %d", CONFIG_ESP_SPI_MODE);
    /* Configuration for the SPI slave interface */
    spi_slave_interface_config_t slvcfg = {
        .mode = CONFIG_ESP_SPI_MODE,
        .spics_io_num = GPIO_CS,
        .queue_size = SPI_QUEUE_SIZE,
        .flags = 0,
        .post_setup_cb = spi_post_setup_cb,
        .post_trans_cb = spi_post_trans_cb
    };

    ESP_ERROR_CHECK(spi_validate_output_gpio(CONFIG_ESP_SPI_GPIO_HANDSHAKE, "handshake"));
    ESP_ERROR_CHECK(spi_validate_output_gpio(CONFIG_ESP_SPI_GPIO_DATA_READY, "data_ready"));
    if (CONFIG_ESP_SPI_GPIO_HANDSHAKE == CONFIG_ESP_SPI_GPIO_DATA_READY) {
        ESP_LOGE(TAG, "SPI handshake and data_ready cannot share GPIO %d",
                 CONFIG_ESP_SPI_GPIO_HANDSHAKE);
        ESP_ERROR_CHECK(ESP_ERR_INVALID_ARG);
    }
    gpio_handshake = (uint8_t)CONFIG_ESP_SPI_GPIO_HANDSHAKE;
    gpio_data_ready = (uint8_t)CONFIG_ESP_SPI_GPIO_DATA_READY;

    /* Configuration for the handshake line */
    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << gpio_handshake)
    };

    /* Configuration for data_ready line */
    gpio_config_t io_data_ready_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << gpio_data_ready)
    };

    /* Configure handshake and data_ready lines as output, initially low */
    spi_gpio_set_low(gpio_handshake);
    spi_gpio_set_low(gpio_data_ready);
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    ESP_ERROR_CHECK(gpio_config(&io_data_ready_conf));
    spi_gpio_set_low(gpio_handshake);
    spi_gpio_set_low(gpio_data_ready);

    /* Enable pull-ups on SPI lines
     * so that no rogue pulses when no master is connected
     */
    ESP_ERROR_CHECK(gpio_set_pull_mode(GPIO_MOSI, GPIO_PULLUP_ONLY));
    ESP_ERROR_CHECK(gpio_set_pull_mode(GPIO_SCLK, GPIO_PULLUP_ONLY));
    ESP_ERROR_CHECK(gpio_set_pull_mode(GPIO_CS, GPIO_PULLUP_ONLY));

    ESP_LOGI(TAG, "SPI Ctrl:%u mode: %u, GPIOs: MOSI: %u, MISO: %u, CS: %u, CLK: %u HS: %u DR: %u\n",
        ESP_SPI_CONTROLLER, slvcfg.mode,
        GPIO_MOSI, GPIO_MISO, GPIO_CS, GPIO_SCLK, gpio_handshake, gpio_data_ready);
    ESP_LOGI(TAG, "Hosted SPI queue size: Tx:%u Rx:%u", SPI_TX_QUEUE_SIZE, SPI_RX_QUEUE_SIZE);

#if HS_DEASSERT_ON_CS
    register_hs_disable_pin(GPIO_CS);
#endif

    /* Initialize SPI slave interface */
    ret = spi_slave_initialize(ESP_SPI_CONTROLLER, &buscfg, &slvcfg, DMA_CHAN);
    assert(ret == ESP_OK);

#if defined(CONFIG_ESP_SPI_MISO_PULLDOWN) && \
    (CONFIG_ESP_SPI_MODE == SPI_MODE_1 || CONFIG_ESP_SPI_MODE == SPI_MODE_3)
    /* In CPHA=1 modes (Mode 1 and Mode 3), the ESP SPI slave keeps MISO
     * tri-stated from CS assertion until the first driving SCLK edge. Apply
     * the internal pull-down after spi_slave_initialize() so MISO does not
     * float or latch high before bit 7 is driven. */
    ESP_ERROR_CHECK(gpio_set_pull_mode(GPIO_MISO, GPIO_PULLDOWN_ONLY));
#endif

    memset(&if_handle_g, 0, sizeof(if_handle_g));
    if_handle_g.state = INIT;

#if HS_DEASSERT_ON_CS
    wait_cs_deassert_sem = xSemaphoreCreateBinary();
    assert(wait_cs_deassert_sem!= NULL);
    /* Clear the semaphore */
    xSemaphoreTake(wait_cs_deassert_sem, 0);
#endif

    ESP_ERROR_CHECK(esp_hosted_spi_queues_create(spi_rx_queue, SPI_RX_QUEUE_SIZE));
    ESP_ERROR_CHECK(esp_hosted_spi_queues_create(spi_tx_queue, SPI_TX_QUEUE_SIZE));

    for (int i = 0; i < SPI_SLOT_NUM; i++) {
        s_slots[i].dma_tx = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_DMA);
        assert(s_slots[i].dma_tx != NULL);
        s_slots[i].in_use = false;
        s_slots[i].has_tx = false;
        s_slots[i].is_raw_tp = false;
        s_slots[i].raw_tp_run_id = 0;
        s_slots[i].raw_tp_frames = 0;
        s_slots[i].packed = false;
    }

    s_emergency_rx_buf = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_DMA);
    assert(s_emergency_rx_buf != NULL);
    s_emergency_rx_in_use = false;

    s_rx_buf_pool = xQueueCreate(SPI_RX_POOL_SIZE, sizeof(uint8_t *));
    assert(s_rx_buf_pool != NULL);

    for (int i = 0; i < SPI_RX_POOL_SIZE; i++) {
        uint8_t *rx_buf = heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_DMA);
        assert(rx_buf != NULL);
        BaseType_t qret = xQueueSend(s_rx_buf_pool, &rx_buf, 0);
        assert(qret == pdTRUE);
    }

    assert(xTaskCreate(spi_transaction_post_process_task, "spi_post_process_task",
                       TASK_DEFAULT_STACK_SIZE, NULL, TASK_DEFAULT_PRIO,
                       &s_spi_post_process_task_hdl) == pdTRUE);

    usleep(500);

    return &if_handle_g;
}

static int32_t esp_spi_write(interface_handle_t *handle, interface_buffer_handle_t *buf_handle)
{
    esp_err_t ret = ESP_OK;
    int32_t total_len = 0;
    uint16_t offset = 0;
    uint16_t wire_offset = 0;
    struct esp_payload_header *header = NULL;
    interface_buffer_handle_t tx_buf_handle = {0};

    if (!handle || !buf_handle) {
        ESP_LOGE(TAG, "Invalid arguments\n");
        return ESP_FAIL;
    }

    if (!buf_handle->payload_len || !buf_handle->payload) {
        ESP_LOGE(TAG, "Invalid arguments, len:%d\n", buf_handle->payload_len);
        return ESP_FAIL;
    }

    total_len = buf_handle->payload_len + sizeof(struct esp_payload_header);

    /* make the addresses dma aligned */
    if (!IS_SPI_DMA_ALIGNED(total_len)) {
        MAKE_SPI_DMA_ALIGNED(total_len);
    }

    /* A single frame must fit an unpacked transaction, whatever RX_BUF_SIZE. */
    if (total_len > SPI_UNPACKED_XFER_LEN) {
        ESP_LOGE(TAG, "Max frame length exceeded %ld.. drop it\n", total_len);
        if (buf_handle->if_type == ESP_TEST_IF) {
            debug_raw_tp_tx_failed(buf_handle->raw_tp_run_id, 1);
        }
        return ESP_FAIL;
    }

    memset(&tx_buf_handle, 0, sizeof(tx_buf_handle));

    tx_buf_handle.if_type = buf_handle->if_type;
    tx_buf_handle.if_num = buf_handle->if_num;
    tx_buf_handle.payload_len = total_len;
    tx_buf_handle.raw_tp_run_id = buf_handle->raw_tp_run_id;

    uint32_t align_padding = 0;
    offset = sizeof(struct esp_payload_header);
    if (buf_handle->if_type == ESP_RCP_IF) {
        if (buf_handle->payload_len > ESP_HOSTED_RCP_CHUNK_MAX ||
            ESP_HOSTED_RCP_TX_HEADROOM < sizeof(struct esp_payload_header)) {
            ESP_LOGE(TAG, "Invalid RCP TX buffer len=%u headroom=%u",
                     buf_handle->payload_len, ESP_HOSTED_RCP_TX_HEADROOM);
            return ESP_ERR_INVALID_ARG;
        }

        offset = ESP_HOSTED_RCP_TX_HEADROOM;
        /*
         * RCP payloads already reserve the complete Hosted headroom. Do not
         * add that headroom/header delta again as transport alignment padding.
         */
        align_padding = 0;
        tx_buf_handle.payload = buf_handle->payload - offset;
        if (!IS_SPI_DMA_ALIGNED(tx_buf_handle.payload)) {
            ESP_LOGE(TAG, "RCP TX pool buffer is not word-aligned");
            return ESP_ERR_INVALID_ARG;
        }

        tx_buf_handle.priv_buffer_handle = buf_handle->priv_buffer_handle;
        tx_buf_handle.free_buf_handle = buf_handle->free_buf_handle;
        buf_handle->priv_buffer_handle = NULL;
        buf_handle->free_buf_handle = NULL;
    } else if (buf_handle->if_type == ESP_TEST_IF &&
               buf_handle->priv_buffer_handle &&
               buf_handle->free_buf_handle == heap_caps_free &&
               buf_handle->payload ==
                   (uint8_t *)buf_handle->priv_buffer_handle +
                   sizeof(struct esp_payload_header) &&
               IS_SPI_DMA_ALIGNED(buf_handle->priv_buffer_handle)) {
        /*
         * Raw throughput producer reserves exactly one Hosted header of DMA
         * headroom. Transfer that allocation directly to the SPI TX queue.
         * Avoiding a second per-frame MALLOC_CAP_DMA allocation makes E2H
         * admission lossless under C2 memory pressure.
         */
        offset = sizeof(struct esp_payload_header);
        align_padding = 0;
        tx_buf_handle.payload = buf_handle->priv_buffer_handle;
        tx_buf_handle.priv_buffer_handle = buf_handle->priv_buffer_handle;
        tx_buf_handle.free_buf_handle = buf_handle->free_buf_handle;
        buf_handle->priv_buffer_handle = NULL;
        buf_handle->free_buf_handle = NULL;
    } else if (IS_WIFI_DATA_PACKET(buf_handle)) {
        /* As Wi-Fi esf-buf has headroom of rx_ctrl before Wi-Fi data pointer, we can use that space to store packet header.
         * This way we do not need to alloc and memcpy again */
        uint32_t payload_addr = (uint32_t)buf_handle->payload;
        align_padding = (SPI_DMA_ALIGNMENT_BYTES - (payload_addr % SPI_DMA_ALIGNMENT_BYTES)) % SPI_DMA_ALIGNMENT_BYTES;
        tx_buf_handle.payload = (uint8_t *)buf_handle->payload - sizeof(struct esp_payload_header) - align_padding;

        tx_buf_handle.priv_buffer_handle = buf_handle->priv_buffer_handle;
        tx_buf_handle.free_buf_handle = buf_handle->free_buf_handle;

        buf_handle->priv_buffer_handle = NULL;
        buf_handle->free_buf_handle = NULL;
    } else {
        tx_buf_handle.payload = heap_caps_malloc(buf_handle->payload_len + offset, MALLOC_CAP_DMA);
        if (!tx_buf_handle.payload) {
            if (buf_handle->if_type == ESP_TEST_IF) {
                debug_raw_tp_tx_failed(buf_handle->raw_tp_run_id, 1);
            }
            return ESP_ERR_NO_MEM;
        }

        memcpy(tx_buf_handle.payload + offset, buf_handle->payload, buf_handle->payload_len);

        tx_buf_handle.priv_buffer_handle = tx_buf_handle.payload;
        tx_buf_handle.free_buf_handle = heap_caps_free;
    }

    wire_offset = offset + align_padding;
    total_len = buf_handle->payload_len + wire_offset;
    tx_buf_handle.payload_len = total_len;
    header = (struct esp_payload_header *) tx_buf_handle.payload;

    memset(header, 0, wire_offset);

    /* Initialize header */
    header->if_type = buf_handle->if_type;
    header->if_num = buf_handle->if_num;
    header->len = htole16(buf_handle->payload_len);
    header->offset = htole16(wire_offset);
    header->flags = buf_handle->flag;
    header->packet_type = buf_handle->pkt_type;
    hosted_fc_stamp(header);
    if (header->if_type == ESP_TEST_IF) {
        debug_raw_tp_set_seq(header, buf_handle->raw_tp_seq);
    }

#if CONFIG_ESP_SPI_CHECKSUM
    header->checksum = htole16(compute_checksum(tx_buf_handle.payload,
                                                total_len));
#else
    /* The privileged CMD_HOST_REBOOT (35) ACK is always checksummed.
     * With CONFIG_ESP_SPI_CHECKSUM=n ordinary SPI frames remain unchecked,
     * but bootstrap recovery must never accept a corrupted reboot ACK.
     * The host expects this checksum even before boot negotiation. */
    if (header->if_type == ESP_INTERNAL_IF &&
        header->packet_type == PACKET_TYPE_COMMAND_RESPONSE &&
        buf_handle->payload_len >= sizeof(struct command_header)) {
        const struct command_header *cmd =
            (const struct command_header *)(tx_buf_handle.payload + wire_offset);
        if (cmd->cmd_code == CMD_HOST_REBOOT)
            header->checksum = htole16(compute_checksum(tx_buf_handle.payload,
                                                        total_len));
    }
#endif

    /* Do not let a stalled host pin the OpenThread/NCP send path
     * indefinitely in this second transport-specific queue. */
    ret = xQueueSend(spi_tx_queue[esp_hosted_spi_queue_priority(header->if_type)],
                     &tx_buf_handle, header->if_type == ESP_RCP_IF ?
                     pdMS_TO_TICKS(ESP_HOSTED_RCP_TX_TIMEOUT_MS) : portMAX_DELAY);

    if (ret != pdTRUE) {
        if (tx_buf_handle.payload) {
            esp_hosted_spi_release_owned(&tx_buf_handle);
        }
        if (buf_handle->if_type == ESP_TEST_IF) {
            debug_raw_tp_tx_failed(buf_handle->raw_tp_run_id, 1);
        }
        if (buf_handle->if_type == ESP_RCP_IF) {
            ESP_LOGE(TAG, "RCP SPI TX queue stalled for %u ms",
                     ESP_HOSTED_RCP_TX_TIMEOUT_MS);
            return ESP_ERR_TIMEOUT;
        }
        return ESP_FAIL;
    }

    /* Signal E2H TX pending on data_ready. If an idle dummy slot (0xF header,
     * slot->has_tx == false) is currently armed with HANDSHAKE high, this wakes
     * the host to clock and discard that dummy slot so queue_next_transaction()
     * can arm this queued frame in the next slot (see spi_post_setup_cb()). */
    spi_gpio_set_high(gpio_data_ready);

    return buf_handle->payload_len;
}

static void IRAM_ATTR esp_spi_read_done(void *handle)
{
    if (handle) {
        recycle_spi_rx_buf((uint8_t *)handle);
    }
}

static int esp_spi_read(interface_handle_t *if_handle, interface_buffer_handle_t *buf_handle)
{
    if (!if_handle || !buf_handle) {
        ESP_LOGE(TAG, "Invalid arguments to esp_spi_read\n");
        return ESP_FAIL;
    }

    while (esp_hosted_spi_queue_receive(spi_rx_queue, buf_handle) != pdTRUE)
        vTaskDelay(1);
    return buf_handle->payload_len;
}

static esp_err_t esp_spi_reset(interface_handle_t *handle)
{
    esp_err_t ret = ESP_OK;
    ret = spi_slave_free(ESP_SPI_CONTROLLER);
    if (ESP_OK != ret) {
        ESP_LOGE(TAG, "spi slave bus free failed\n");
    }
    return ret;
}

static void esp_spi_deinit(interface_handle_t *handle)
{
    esp_err_t ret = ESP_OK;

    if (s_spi_post_process_task_hdl) {
        vTaskDelete(s_spi_post_process_task_hdl);
        s_spi_post_process_task_hdl = NULL;
    }

    ret = spi_slave_free(ESP_SPI_CONTROLLER);
    if (ESP_OK != ret) {
        ESP_LOGE(TAG, "spi slave bus free failed\n");
        return;
    }

    ret = spi_bus_free(ESP_SPI_CONTROLLER);
    if (ESP_OK != ret) {
        ESP_LOGE(TAG, "spi all bus free failed\n");
        return;
    }

    for (int i = 0; i < SPI_SLOT_NUM; i++) {
        if (s_slots[i].dma_tx) {
            free(s_slots[i].dma_tx);
            s_slots[i].dma_tx = NULL;
        }
        s_slots[i].in_use = false;
        s_slots[i].has_tx = false;
    }

    if (s_emergency_rx_buf) {
        free(s_emergency_rx_buf);
        s_emergency_rx_buf = NULL;
        s_emergency_rx_in_use = false;
    }

    if (s_rx_buf_pool) {
        uint8_t *rx_buf = NULL;
        while (xQueueReceive(s_rx_buf_pool, &rx_buf, 0) == pdTRUE) {
            if (rx_buf) {
                free(rx_buf);
            }
        }
        vQueueDelete(s_rx_buf_pool);
        s_rx_buf_pool = NULL;
    }
}
