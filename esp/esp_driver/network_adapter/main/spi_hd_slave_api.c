// SPDX-License-Identifier: Apache-2.0
/*
 * ESP-Hosted SPI half-duplex/QIO firmware transport.
 *
 * The host may split a Hosted frame over several WRDMA + CMD7 transactions
 * according to negotiated transfer limits. This backend assembles
 * segments until the standard esp_payload_header describes a complete frame.
 *
 * E2H frames are queued as one SPI Slave HD TX transaction and are consumed by
 * one RDDMA + CMD8 on the host.
 */

#include "sdkconfig.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "driver/gpio.h"
#include "driver/spi_slave_hd.h"
#include "esp_attr.h"
#include "hal/gpio_ll.h"
#include "driver/spi_common.h"
#include "esp.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_fw_version.h"
#include "../../../../host/include/esp_spi_hd_wire.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/spi_types.h"
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
#include "hal/spi_ll.h"
#endif
#include "soc/soc_caps.h"
#include "interface.h"
#include "hosted_transport_backend.h"
#include "hosted_boot_event.h"
#include "hosted_spi_common.h"
#include "stats.h"
#include "endian.h"
#include <rom/rtc.h>

#define SPI_HD_HOST                    SPI2_HOST
#define SPI_HD_DMA_CHAN                SPI_DMA_CH_AUTO

/* Verify the entire shared-register ABI against the selected silicon. */
_Static_assert(SPIHD_REGISTER_BYTES <= SOC_SPI_MAXIMUM_BUFFER_SIZE,
               "SPI-HD shared register layout exceeds hardware capacity");

#define SPI_HD_FRAME_BUF_SIZE          1600U
#define SPI_HD_RX_QUEUE_SIZE           CONFIG_ESP_SPI_HD_RX_Q_SIZE
#define SPI_HD_RX_SEGMENT_SIZE         CONFIG_ESP_SPI_HD_RX_SEGMENT_SIZE
/* Two full frames per DMA segment plus an application-owned frame.
 * Bound the shared pool independently of per-priority queue depths.
 */
#if CONFIG_IDF_TARGET_ESP32C2
#define SPI_HD_RX_FRAME_POOL_SIZE      3U
#else
#define SPI_HD_RX_FRAME_POOL_SIZE      6U
#endif

_Static_assert((SPI_HD_RX_SEGMENT_SIZE % 4) == 0,
               "SPI-HD RX segment size must be a multiple of 4 for DMA");

#define GPIO_CS                        CONFIG_ESP_SPI_HD_GPIO_CS
#define GPIO_SCLK                      CONFIG_ESP_SPI_HD_GPIO_CLK
#define GPIO_D0                        CONFIG_ESP_SPI_HD_GPIO_D0
#define GPIO_D1                        CONFIG_ESP_SPI_HD_GPIO_D1
#define GPIO_D2                        CONFIG_ESP_SPI_HD_GPIO_D2
#define GPIO_D3                        CONFIG_ESP_SPI_HD_GPIO_D3
#define GPIO_DATA_READY                CONFIG_ESP_SPI_HD_GPIO_DATA_READY


static const char TAG[] = "FW_SPI_HD";
static uint32_t s_host_rx_max;

typedef struct {
    spi_slave_hd_data_t trans;
    uint8_t *buf;
} spi_hd_rx_slot_t;

typedef struct {
    spi_slave_hd_data_t trans;
    uint8_t *buf;
    bool raw_tp;
    uint32_t raw_tp_run_id;
    uint32_t raw_tp_frames;
} spi_hd_tx_desc_t;

#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
#define SPI_HD_TX_BATCH_FRAMES 2U
#define SPI_HD_TX_POOL_SIZE CONFIG_ESP_SPI_HD_TX_POOL_SIZE
#define SPI_HD_TX_BATCH_BUFFERS 1U
#define SPI_HD_TX_BATCH_SIZE (SPI_HD_FRAME_BUF_SIZE * SPI_HD_TX_BATCH_FRAMES)
/* Pinned IDF append_trans accepts one DMA descriptor, at most 4092 bytes,
 * even when bus max_transfer_sz allocates a larger descriptor ring. */
_Static_assert(SPI_HD_TX_BATCH_SIZE <= 4092U,
               "SPI-HD TX batch exceeds the append transaction limit");
typedef struct {
    uint8_t *buf;
    size_t len;
    bool raw_tp;
    uint32_t run_id;
} spi_hd_tx_slot_t;
static spi_hd_tx_slot_t s_tx_pool[SPI_HD_TX_POOL_SIZE];
static spi_hd_tx_desc_t s_tx_batch_desc[SPI_HD_TX_BATCH_BUFFERS];
static QueueHandle_t s_tx_free_slots, s_tx_pending_slots;
static TaskHandle_t s_tx_batch_task_handle;
#endif

#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
static bool spi_hd_is_batch_desc(const spi_hd_tx_desc_t *desc)
{
    for (unsigned int i = 0; i < SPI_HD_TX_BATCH_BUFFERS; i++) {
        if (desc == &s_tx_batch_desc[i])
            return true;
    }
    return false;
}
#endif

static interface_context_t context;
static interface_handle_t if_handle_g;
static QueueHandle_t spi_hd_rx_queue[MAX_PRIORITY_QUEUES];
static SemaphoreHandle_t spi_hd_rx_sem;
static SemaphoreHandle_t spi_hd_tx_sem;
static TaskHandle_t spi_hd_rx_task_handle;
static TaskHandle_t spi_hd_tx_done_task_handle;

static spi_hd_rx_slot_t s_rx_slots[SPI_HD_RX_QUEUE_SIZE];

/* DMA completions must refer only to descriptors handed to this driver.
 * Validate the pointer BEFORE reading any fields or freeing its buffers.
 */
static bool spi_hd_owned_rx_desc(const spi_slave_hd_data_t *trans)
{
    for (unsigned int i = 0; i < SPI_HD_RX_QUEUE_SIZE; i++) {
        if (trans == &s_rx_slots[i].trans)
            return true;
    }
    return false;
}

static QueueHandle_t s_rx_free_frames;
static uint8_t *s_rx_frame_pool[SPI_HD_RX_FRAME_POOL_SIZE];
static unsigned int s_rx_frame_pool_count;
static uint8_t *s_frame_buf;
static size_t s_frame_len;
static size_t s_frame_expected;

static volatile bool s_running;
static bool s_driver_initialized;
#define SPI_HD_TX_INFLIGHT_MAX 1U
static spi_hd_tx_desc_t *s_tx_inflight[SPI_HD_TX_INFLIGHT_MAX];
static portMUX_TYPE s_tx_owner_lock = portMUX_INITIALIZER_UNLOCKED;

static bool spi_hd_add_tx_owner(spi_hd_tx_desc_t *desc)
{
    bool added = false;

    portENTER_CRITICAL(&s_tx_owner_lock);
    for (unsigned int i = 0; i < SPI_HD_TX_INFLIGHT_MAX; i++) {
        if (!s_tx_inflight[i]) {
            s_tx_inflight[i] = desc;
            added = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_tx_owner_lock);
    return added;
}

static bool spi_hd_release_tx_owner(spi_hd_tx_desc_t *desc)
{
    bool owned = false;

    portENTER_CRITICAL(&s_tx_owner_lock);
    for (unsigned int i = 0; i < SPI_HD_TX_INFLIGHT_MAX; i++) {
        if (s_tx_inflight[i] == desc) {
            s_tx_inflight[i] = NULL;
            owned = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_tx_owner_lock);
    return owned;
}
static uint32_t s_tx_ready_bytes;
static uint32_t s_rx_ready_segments;
/* Protect API admission and task-exit publication during teardown. */
static portMUX_TYPE s_lifecycle_lock = portMUX_INITIALIZER_UNLOCKED;
static unsigned int s_api_users;
#define SPI_HD_WAIT_TICKS pdMS_TO_TICKS(100)
#define SPI_HD_STOP_TICKS pdMS_TO_TICKS(3000)

static bool spi_hd_is_running(void)
{
    bool running;
    portENTER_CRITICAL(&s_lifecycle_lock);
    running = s_running;
    portEXIT_CRITICAL(&s_lifecycle_lock);
    return running;
}

static void spi_hd_set_running(bool running)
{
    portENTER_CRITICAL(&s_lifecycle_lock);
    s_running = running;
    portEXIT_CRITICAL(&s_lifecycle_lock);
}

static bool spi_hd_api_enter(void)
{
    bool running;
    portENTER_CRITICAL(&s_lifecycle_lock);
    running = s_running;
    if (running)
        s_api_users++;
    portEXIT_CRITICAL(&s_lifecycle_lock);
    return running;
}

static void spi_hd_api_leave(void)
{
    portENTER_CRITICAL(&s_lifecycle_lock);
    s_api_users--;
    portEXIT_CRITICAL(&s_lifecycle_lock);
}

static BaseType_t spi_hd_wait_sem(SemaphoreHandle_t sem)
{
    while (spi_hd_is_running()) {
        if (xSemaphoreTake(sem, SPI_HD_WAIT_TICKS) == pdTRUE) {
            if (spi_hd_is_running())
                return pdTRUE;
            xSemaphoreGive(sem);
            break;
        }
    }
    return pdFALSE;
}

static BaseType_t spi_hd_wait_queue_send(QueueHandle_t queue, const void *item)
{
    while (spi_hd_is_running()) {
        if (xQueueSend(queue, item, SPI_HD_WAIT_TICKS) == pdTRUE)
            return pdTRUE;
    }
    return pdFALSE;
}

static BaseType_t spi_hd_wait_queue_receive(QueueHandle_t queue, void *item)
{
    while (spi_hd_is_running()) {
        if (xQueueReceive(queue, item, SPI_HD_WAIT_TICKS) == pdTRUE)
            return pdTRUE;
    }
    return pdFALSE;
}

static void spi_hd_task_exit(TaskHandle_t *handle)
{
    portENTER_CRITICAL(&s_lifecycle_lock);
    *handle = NULL;
    portEXIT_CRITICAL(&s_lifecycle_lock);
    /* No transport resource may be accessed after publishing task exit. */
    vTaskDelete(NULL);
}

static interface_handle_t *esp_spi_hd_init(void);
static int32_t esp_spi_hd_write(interface_handle_t *handle,
                                interface_buffer_handle_t *buf_handle);
static int esp_spi_hd_read(interface_handle_t *handle,
                           interface_buffer_handle_t *buf_handle);
static esp_err_t esp_spi_hd_reset(interface_handle_t *handle);
static void esp_spi_hd_deinit(interface_handle_t *handle);

static if_ops_t if_ops = {
    .init = esp_spi_hd_init,
    .write = esp_spi_hd_write,
    .read = esp_spi_hd_read,
    .reset = esp_spi_hd_reset,
    .deinit = esp_spi_hd_deinit,
};

#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
/*
 * A Data Ready rising edge can couple into the host's CS line. On an
 * ESP32-C2 / Raspberry Pi 5 QSPI link an edge raised while the host held CS
 * low deasserted CS at the slave for an instant: the slave ended the WRDMA
 * early, dropped the rest of it without an error and parsed the remaining
 * data as commands. In append mode Data Ready is therefore raised only while
 * CS is deasserted; a raise wanted during a host transaction completes from
 * the next CS rising edge. Lowering it is harmless at any time. This narrows
 * the window rather than closing it: the master can still assert CS between
 * the CS sample and the Data Ready write.
 *
 * GDMA reports an E2H TX EOF once the last byte has left memory for the SPI
 * TX FIFO, not once the host has clocked it out. A short descriptor (a
 * 16-byte Wi-Fi event) fits in the FIFO whole, so its EOF can arrive before
 * the host has read any of it. If the TX slot were freed then, the next
 * append would take ESP-IDF's idle path, which resets the GDMA channel and
 * the SPI TX FIFO. On an ESP32-C61 that discarded the unread bytes while
 * TX_BUF_LEN still counted them; the host read 16 bytes of filler and
 * rejected the batch.
 *
 * Each TX descriptor is therefore tracked until three things have happened:
 * its length is published in TX_BUF_LEN, GDMA has returned its memory (TX
 * EOF), and the host's RDDMA of it has ended. Only then is its slot reused.
 * The slave's RDDMA-done bit is cleared before each append, and the read
 * counts as ended when that bit is set and CS is high afterwards. The host
 * reads all published bytes in one RDDMA, so this marks complete
 * consumption; a host that aborts a read restarts the session instead.
 * Data Ready is asserted exactly while a published descriptor is unread,
 * subject to the CS-high rule above. One TX descriptor is in flight at a
 * time (SPI_HD_TX_INFLIGHT_MAX).
 *
 * All of this state, the Data Ready level and the CS interrupt enable
 * change together under s_data_ready_lock.
 *
 * A flash write (NVS, OTA) disables the cache for milliseconds, on an
 * ESP32-C2 up to about a second. A CS interrupt deferred that long would
 * keep Data Ready high after the host's read, with nothing pending, and the
 * host would restart the session. The CS interrupt is therefore cache-safe
 * (ESP_INTR_FLAG_IRAM): everything it reaches is in IRAM and drives GPIO
 * through the inline LL, since gpio_get_level() and similar are in flash.
 */
#define SPI_HD_HW SPI_LL_GET_HW(SPI_HD_HOST)
typedef struct {
    bool active;
    bool published;
    bool dma_done;
    bool host_read;
} spi_hd_tx_track_t;

static portMUX_TYPE s_data_ready_lock = portMUX_INITIALIZER_UNLOCKED;
static spi_hd_tx_track_t s_tx_track;
static bool s_data_ready_level;
static bool s_cs_watch;
static bool s_data_ready_gated;
static bool s_data_ready_stopped = true;
static bool s_gpio_isr_service_ours;
static TaskHandle_t s_tx_read_waiter;
/* Diagnostics: TX EOFs that arrived before the host had read the
 * descriptor, Data Ready raises deferred to a CS rising edge, and waits
 * that lasted over 1 s.
 */
static uint32_t s_tx_read_waits;
static uint32_t s_tx_read_raises;
static uint32_t s_tx_read_long;

/* The next Data Ready level: lower at once, raise only while CS is high. */
static bool IRAM_ATTR spi_hd_data_ready_next(bool want, bool level, bool cs_high)
{
    return want && (level || cs_high);
}

static void spi_hd_tx_track_start(spi_hd_tx_track_t *t)
{
    t->active = true;
    t->published = false;
    t->dma_done = false;
    t->host_read = false;
}

/* rddma_done must be sampled before cs_high: CS high afterwards means the
 * RDDMA that set the bit has ended. A read can only be of a published
 * descriptor, so an earlier set bit is ignored.
 */
static bool IRAM_ATTR spi_hd_tx_track_sample(spi_hd_tx_track_t *t,
                                             bool rddma_done, bool cs_high)
{
    if (t->active && t->published && !t->host_read && rddma_done && cs_high)
        t->host_read = true;
    return t->host_read;
}

/* The host has published bytes left to read: Data Ready should be high. */
static bool IRAM_ATTR spi_hd_tx_track_unread(const spi_hd_tx_track_t *t)
{
    return t->active && t->published && !t->host_read;
}

/* All three events have happened: the slot can be reused. */
static bool IRAM_ATTR spi_hd_tx_track_done(const spi_hd_tx_track_t *t)
{
    return t->active && t->published && t->dma_done && t->host_read;
}

static bool IRAM_ATTR spi_hd_cs_high(void)
{
    return gpio_ll_get_level(&GPIO, GPIO_CS);
}

/* gpio_intr_disable() for the CS pin, without the driver call. */
static void IRAM_ATTR spi_hd_cs_intr_disable(void)
{
    gpio_ll_intr_disable(&GPIO, GPIO_CS);
#if GPIO_CS < 32
    gpio_ll_clear_intr_status(&GPIO, BIT(GPIO_CS));
#else
    gpio_ll_clear_intr_status_high(&GPIO, BIT(GPIO_CS - 32));
#endif
}

/* Caller holds s_data_ready_lock. Bring the Data Ready level and the CS
 * interrupt in line with the tracked descriptor. CS is watched while a
 * published descriptor is unread: its rising edges complete a deferred raise
 * and end the read. Only tasks make it newly unread, so the CS interrupt is
 * never enabled from the ISR: gpio_intr_enable(), which is in flash, runs
 * only in tasks.
 */
static void IRAM_ATTR spi_hd_data_ready_apply_locked(void)
{
    for (;;) {
        bool want = s_data_ready_gated && !s_data_ready_stopped &&
                    spi_hd_tx_track_unread(&s_tx_track);
        bool level = spi_hd_data_ready_next(want, s_data_ready_level,
                                            spi_hd_cs_high());

        if (level != s_data_ready_level) {
            gpio_ll_set_level(&GPIO, GPIO_DATA_READY, level ? 1 : 0);
            s_data_ready_level = level;
        }
        if (want == s_cs_watch)
            return;
        s_cs_watch = want;
        if (!want) {
            spi_hd_cs_intr_disable();
            return;
        }
        gpio_intr_enable(GPIO_CS);
        /* CS may have risen before the interrupt was enabled: look again. */
    }
}

/* Caller holds s_data_ready_lock. */
static void IRAM_ATTR spi_hd_tx_poll_locked(void)
{
    bool rddma_done, cs_high;

    if (spi_hd_tx_track_unread(&s_tx_track)) {
        rddma_done = spi_ll_get_intr(SPI_HD_HW, SPI_LL_INTR_RDDMA);
        cs_high = spi_hd_cs_high();
        spi_hd_tx_track_sample(&s_tx_track, rddma_done, cs_high);
    }
    spi_hd_data_ready_apply_locked();
}

static void IRAM_ATTR spi_hd_data_ready_cs_isr(void *arg)
{
    BaseType_t woken = pdFALSE;
    bool was_high;

    (void)arg;
    portENTER_CRITICAL_ISR(&s_data_ready_lock);
    was_high = s_data_ready_level;
    spi_hd_tx_poll_locked();
    if (!was_high && s_data_ready_level)
        s_tx_read_raises++;
    /* A wakeup hint only: the waiter re-checks the tracked state. Sent under
     * the lock so the waiter cannot exit between the check and the send.
     */
    if (s_tx_read_waiter && spi_hd_tx_track_done(&s_tx_track))
        vTaskNotifyGiveFromISR(s_tx_read_waiter, &woken);
    portEXIT_CRITICAL_ISR(&s_data_ready_lock);
    if (woken == pdTRUE)
        portYIELD_FROM_ISR();
}

/* Before a TX append: no RDDMA can run until this descriptor is published,
 * because the host has read everything published before.
 */
static void spi_hd_tx_track_begin(void)
{
    portENTER_CRITICAL(&s_data_ready_lock);
    spi_ll_clear_intr(SPI_HD_HW, SPI_LL_INTR_RDDMA);
    spi_hd_tx_track_start(&s_tx_track);
    spi_hd_data_ready_apply_locked();
    portEXIT_CRITICAL(&s_data_ready_lock);
}

/* The append failed: nothing was handed to DMA or published. */
static void spi_hd_tx_track_abort(void)
{
    portENTER_CRITICAL(&s_data_ready_lock);
    s_tx_track.active = false;
    spi_hd_data_ready_apply_locked();
    portEXIT_CRITICAL(&s_data_ready_lock);
}

/* TX_BUF_LEN now counts the tracked descriptor. */
static void spi_hd_tx_track_published(void)
{
    portENTER_CRITICAL(&s_data_ready_lock);
    s_tx_track.published = true;
    spi_hd_data_ready_apply_locked();
    portEXIT_CRITICAL(&s_data_ready_lock);
}

/* Force Data Ready low and drop the tracked descriptor; nothing raises it
 * again until spi_hd_data_ready_gate_init(). Used at init, shutdown and
 * before a restart.
 */
static void spi_hd_data_ready_off(void)
{
    portENTER_CRITICAL_SAFE(&s_data_ready_lock);
    s_data_ready_stopped = true;
    s_tx_track.active = false;
    gpio_set_level(GPIO_DATA_READY, 0);
    s_data_ready_level = false;
    spi_hd_data_ready_apply_locked();
    portEXIT_CRITICAL_SAFE(&s_data_ready_lock);
}

static esp_err_t spi_hd_data_ready_gate_init(void)
{
    esp_err_t ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);

    if (ret == ESP_OK)
        s_gpio_isr_service_ours = true;
    else if (ret != ESP_ERR_INVALID_STATE)
        return ret;
    else if (!s_gpio_isr_service_ours)
        ESP_LOGW(TAG, "GPIO ISR service installed elsewhere: Data Ready may lag during flash writes");
    gpio_intr_disable(GPIO_CS);
    ret = gpio_set_intr_type(GPIO_CS, GPIO_INTR_POSEDGE);
    if (ret == ESP_OK)
        ret = gpio_isr_handler_add(GPIO_CS, spi_hd_data_ready_cs_isr, NULL);
    if (ret != ESP_OK) {
        gpio_set_intr_type(GPIO_CS, GPIO_INTR_DISABLE);
        return ret;
    }
    /* Adding the handler enabled the interrupt; s_cs_watch controls it. */
    gpio_intr_disable(GPIO_CS);
    portENTER_CRITICAL(&s_data_ready_lock);
    s_tx_track.active = false;
    s_tx_read_waiter = NULL;
    s_cs_watch = false;
    s_data_ready_gated = true;
    s_data_ready_stopped = false;
    portEXIT_CRITICAL(&s_data_ready_lock);
    return ESP_OK;
}

static void spi_hd_data_ready_gate_deinit(void)
{
    bool gated;

    spi_hd_data_ready_off();
    portENTER_CRITICAL(&s_data_ready_lock);
    gated = s_data_ready_gated;
    s_data_ready_gated = false;
    s_tx_read_waiter = NULL;
    portEXIT_CRITICAL(&s_data_ready_lock);
    if (!gated)
        return;
    gpio_isr_handler_remove(GPIO_CS);
    gpio_set_intr_type(GPIO_CS, GPIO_INTR_DISABLE);
}
#else
/* Called from tasks and from the CMD9 callback in the Slave HD ISR. Kept in
 * IRAM with the inline LL setter (gpio_set_level() is in flash); the pin was
 * validated by gpio_config() at init.
 */
static void IRAM_ATTR spi_hd_set_data_ready(bool active)
{
    gpio_ll_set_level(&GPIO, GPIO_DATA_READY, active ? 1 : 0);
}

static void spi_hd_data_ready_off(void)
{
    spi_hd_set_data_ready(false);
}

static esp_err_t spi_hd_data_ready_gate_init(void)
{
    return ESP_OK;
}

static void spi_hd_data_ready_gate_deinit(void)
{
}
#endif

static void spi_hd_write_reg32(uint32_t addr, uint32_t value)
{
    spi_slave_hd_write_buffer(SPI_HD_HOST, addr,
                              (uint8_t *)&value, sizeof(value));
}

/* Called only from firmware tasks, never DMA/ISR callbacks. No protocol
 * command can recover an unknown byte boundary or an orphaned descriptor:
 * invalidate the advertised incarnation and restart. The host will
 * reconstruct only after receiving a new boot event with reset counters.
 */
static void spi_hd_restart_peer(void)
{
    bool restart;

    /* Fatal RX/TX errors and a host request may arrive together. Elect
     * one task to invalidate the session and restart the firmware. */
    portENTER_CRITICAL(&s_lifecycle_lock);
    restart = s_running;
    s_running = false;
    portEXIT_CRITICAL(&s_lifecycle_lock);
    if (!restart)
        return;
    spi_hd_data_ready_off();
    if (s_driver_initialized)
        spi_hd_write_reg32(SPIHD_REG_SLAVE_READY, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_restart();
}

static void spi_hd_transport_fatal(const char *reason, esp_err_t err)
{
    ESP_LOGE(TAG, "SPI-HD transport fatal: %s (%s); restarting firmware",
             reason, esp_err_to_name(err));
    spi_hd_restart_peer();
}

/* The TX completion task checks this even when RX is blocked on a full
 * Hosted queue. No new task or DMA allocation is required. */
static void spi_hd_check_restart(void)
{
    uint32_t ctrl = 0;

    spi_slave_hd_read_buffer(SPI_HD_HOST, SPIHD_REG_SLAVE_CTRL,
                             (uint8_t *)&ctrl, sizeof(ctrl));
    if (ctrl & SPIHD_CTRL_RESTART) {
        ESP_LOGI(TAG, "SPI-HD host requested a fresh firmware session");
        spi_hd_restart_peer();
    }
}

static bool spi_hd_cb_tx_ready(void *arg, spi_slave_hd_event_t *event,
                               int *awoken)
{
    uint32_t int_mask;

    (void)arg;
    (void)awoken;

    if (!event || !event->trans)
        return false;

    int_mask = s_tx_ready_bytes & ~SPIHD_TX_BUF_LEN_MASK;
#ifdef CONFIG_ESP_SPI_HD_TX_LEN_MIRROR
    int_mask = (int_mask & 0x03000000U) |
               ((int_mask + 0x04000000U) & 0xFC000000U);
#endif
    s_tx_ready_bytes =
        ((s_tx_ready_bytes & SPIHD_TX_BUF_LEN_MASK) + event->trans->len) &
        SPIHD_TX_BUF_LEN_MASK;
    s_tx_ready_bytes |= int_mask;
#ifdef CONFIG_ESP_SPI_HD_TX_LEN_MIRROR
    spi_hd_write_reg32(SPIHD_REG_TX_BUF_LEN, s_tx_ready_bytes & 0x03FFFFFFU);
    /* The spare six bits tag each publication without another RAM counter.
     * Read low then high; publish high then low using aligned word stores.
     */
    spi_hd_write_reg32(SPIHD_REG_TX_LEN_MIRROR + 4, s_tx_ready_bytes);
    spi_hd_write_reg32(SPIHD_REG_TX_LEN_MIRROR, s_tx_ready_bytes);
#else
    spi_hd_write_reg32(SPIHD_REG_TX_BUF_LEN, s_tx_ready_bytes);
#endif
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
    spi_hd_tx_track_published();
#else
    spi_hd_set_data_ready(true);
#endif
    return true;
}

static bool spi_hd_cb_rx_ready(void *arg, spi_slave_hd_event_t *event,
                               int *awoken)
{
    (void)arg;
    (void)awoken;
    if (!event || !event->trans)
        return false;

    s_rx_ready_segments++;
    spi_hd_write_reg32(SPIHD_REG_RX_BUF_LEN, s_rx_ready_segments);
    return true;
}

#ifndef CONFIG_ESP_SPI_HD_DMA_APPEND
static bool spi_hd_cb_cmd9(void *arg, spi_slave_hd_event_t *event,
                           int *awoken)
{
    (void)arg;
    (void)event;
    (void)awoken;

    spi_hd_set_data_ready(false);
    return true;
}

#endif

static esp_err_t spi_hd_queue_dma(spi_slave_chan_t chan,
                                  spi_slave_hd_data_t *trans,
                                  TickType_t timeout)
{
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
    /* Once appended, *trans belongs to DMA and its completion owner, which
     * may reuse or free it at once: publish from a copy taken before.
     */
    spi_slave_hd_data_t published = *trans;
    esp_err_t ret;

    if (chan == SPI_SLAVE_CHAN_TX)
        spi_hd_tx_track_begin();
    ret = spi_slave_hd_append_trans(SPI_HD_HOST, chan, trans, timeout);
    if (ret != ESP_OK && chan == SPI_SLAVE_CHAN_TX)
        spi_hd_tx_track_abort();
    if (ret == ESP_OK) {
        spi_slave_hd_event_t event = { .trans = &published };
        int awoken = 0;
        /* Append mode does not invoke *_dma_ready. Publish only after the
         * descriptor has been linked; RX credits now cover the full chain.
         */
        if (chan == SPI_SLAVE_CHAN_RX)
            spi_hd_cb_rx_ready(NULL, &event, &awoken);
        else
            spi_hd_cb_tx_ready(NULL, &event, &awoken);
    }
    return ret;
#else
    return spi_slave_hd_queue_trans(SPI_HD_HOST, chan, trans, timeout);
#endif
}

static esp_err_t spi_hd_get_dma_result(spi_slave_chan_t chan,
                                       spi_slave_hd_data_t **trans,
                                       TickType_t timeout)
{
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
    return spi_slave_hd_get_append_trans_res(SPI_HD_HOST, chan, trans, timeout);
#else
    return spi_slave_hd_get_trans_res(SPI_HD_HOST, chan, trans, timeout);
#endif
}

/* The assembly worker, queued frame, and application consumer transfer
 * exclusive ownership of a pool entry; the final consumer returns it.
 * Cleanup drains queued frames and waits for application-owned entries
 * before deleting this queue or its backing storage.
 */
static void spi_hd_release_rx_frame(void *buffer)
{
    uint8_t *frame = buffer;

    if (!frame)
        return;
    if (!s_rx_free_frames ||
        xQueueSend(s_rx_free_frames, &frame, 0) != pdTRUE) {
        ESP_LOGE(TAG, "SPI-HD RX frame pool ownership violation");
        esp_restart();
    }
}

static void spi_hd_reset_assembly(void)
{
    if (s_frame_buf)
        spi_hd_release_rx_frame(s_frame_buf);
    s_frame_buf = NULL;
    s_frame_len = 0;
    s_frame_expected = 0;
}

static bool spi_hd_validate_complete_frame(uint8_t *frame, size_t frame_len,
                                           interface_buffer_handle_t *out)
{
    struct esp_payload_header *header;
    uint16_t len;
    uint16_t offset;
#if CONFIG_ESP_SPI_HD_CHECKSUM
    uint16_t wire_checksum;
    uint16_t checksum;
#endif

    if (!frame || frame_len < sizeof(struct esp_payload_header) || !out)
        return false;

    header = (struct esp_payload_header *)frame;
    if (header->if_type >= ESP_MAX_IF)
        return false;

    len = le16toh(header->len);
    offset = le16toh(header->offset);
    if (!len || !ESP_OFFSET_VALID(offset) || offset > frame_len ||
        len > frame_len - offset || (size_t)(offset + len) != frame_len)
        return false;

#if CONFIG_ESP_SPI_HD_CHECKSUM
    wire_checksum = le16toh(header->checksum);
    header->checksum = 0;
    checksum = compute_checksum(frame, frame_len);
    header->checksum = htole16(wire_checksum);
    if (checksum != wire_checksum) {
        ESP_LOGW(TAG, "drop frame: checksum mismatch wire=0x%04x calc=0x%04x",
                 wire_checksum, checksum);
        return false;
    }
#endif

    memset(out, 0, sizeof(*out));
    out->if_type = header->if_type;
    out->if_num = header->if_num;
    out->payload = frame;
    out->payload_len = frame_len;
    out->priv_buffer_handle = frame;
    out->free_buf_handle = spi_hd_release_rx_frame;
    return true;
}

static bool spi_hd_update_expected(void)
{
    struct esp_payload_header *header;
    uint16_t len;
    uint16_t offset;

    if (s_frame_expected)
        return true;
    if (s_frame_len < sizeof(struct esp_payload_header))
        return true;

    header = (struct esp_payload_header *)s_frame_buf;
    len = le16toh(header->len);
    offset = le16toh(header->offset);

    if (!len || !ESP_OFFSET_VALID(offset)) {
        ESP_LOGW(TAG, "drop segmented frame: bad header len=%u offset=%u",
                 len, offset);
        return false;
    }

    s_frame_expected = (size_t)offset + len;
    if (s_frame_expected > SPI_HD_FRAME_BUF_SIZE ||
        s_frame_expected < sizeof(struct esp_payload_header)) {
        ESP_LOGW(TAG, "drop segmented frame: expected=%u",
                 (unsigned int)s_frame_expected);
        return false;
    }
    return true;
}

static int spi_hd_queue_rx_frame(interface_buffer_handle_t *frame)
{
    QueueHandle_t queue = spi_hd_rx_queue[esp_hosted_spi_queue_priority(frame->if_type)];
    BaseType_t ret;

    ret = spi_hd_wait_queue_send(queue, frame);
    if (ret != pdTRUE)
        return ESP_FAIL;

    xSemaphoreGive(spi_hd_rx_sem);
    return ESP_OK;
}

static void spi_hd_consume_segment(const uint8_t *data, size_t len)
{
    if (len & (SPIHD_FRAME_ALIGNMENT - 1)) {
        ESP_LOGE(TAG, "SPI-HD RX DMA unaligned: actual=%u assembly=%u expected=%u credits=%" PRIu32,
                 (unsigned int)len, (unsigned int)s_frame_len,
                 (unsigned int)s_frame_expected, s_rx_ready_segments);
        spi_hd_transport_fatal("unaligned RX DMA segment", ESP_ERR_INVALID_SIZE);
        return;
    }
    while (data && len) {
        interface_buffer_handle_t frame = {0};
        size_t target, count, padding;

        if (!s_frame_buf) {
            /* The completed DMA descriptor remains owned by this worker.
             * Do not publish another RX credit until a consumer releases
             * a frame. Shutdown interrupts the bounded queue wait.
             */
            if (spi_hd_wait_queue_receive(s_rx_free_frames, &s_frame_buf) != pdTRUE)
                return;
        }
        target = s_frame_expected ? s_frame_expected : sizeof(struct esp_payload_header);
        count = target - s_frame_len;
        if (count > len)
            count = len;
        memcpy(s_frame_buf + s_frame_len, data, count);
        s_frame_len += count;
        data += count;
        len -= count;

        if (!spi_hd_update_expected()) {
            spi_hd_reset_assembly();
            spi_hd_transport_fatal("invalid segmented frame header", ESP_ERR_INVALID_SIZE);
            return;
        }
        if (!s_frame_expected || s_frame_len < s_frame_expected)
            continue;
        if (!spi_hd_validate_complete_frame(s_frame_buf, s_frame_len, &frame)) {
            spi_hd_reset_assembly();
            spi_hd_transport_fatal("frame validation or checksum failure", ESP_ERR_INVALID_CRC);
            return;
        }
        padding = SPIHD_WIRE_SPAN(s_frame_len) - s_frame_len;
        if (padding > len) {
            spi_hd_reset_assembly();
            spi_hd_transport_fatal("missing frame padding", ESP_ERR_INVALID_SIZE);
            return;
        }
        for (size_t i = 0; i < padding; i++) {
            if (data[i]) {
                spi_hd_reset_assembly();
                spi_hd_transport_fatal("nonzero frame padding", ESP_ERR_INVALID_SIZE);
                return;
            }
        }
        data += padding;
        len -= padding;
        s_frame_buf = NULL;
        s_frame_len = 0;
        s_frame_expected = 0;
        if (spi_hd_queue_rx_frame(&frame) != ESP_OK) {
            esp_hosted_spi_release_owned(&frame);
            if (spi_hd_is_running())
                spi_hd_transport_fatal("hosted RX queue ownership lost", ESP_FAIL);
            return;
        }
    }
}

static void spi_hd_rx_task(void *arg)
{
    spi_slave_hd_data_t *ret_trans = NULL;
    uint32_t ctrl = 0;
    esp_err_t ret;
    int i;
    TickType_t last_idle_window = xTaskGetTickCount();

    (void)arg;

    /*
     * SLAVE_READY covers register access only. Do not publish RX DMA credits
     * or open the common datapath until the host explicitly writes
     * SLAVE_CTRL.DATAPATH_ON, matching the current esp-hosted-mcu SPI-HD
     * handshake.
     */
    while (spi_hd_is_running()) {
        spi_slave_hd_read_buffer(SPI_HD_HOST, SPIHD_REG_SLAVE_CTRL,
                                 (uint8_t *)&ctrl, sizeof(ctrl));
        if (ctrl & SPIHD_CTRL_DATAPATH_ON)
            break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (!spi_hd_is_running())
        goto out;

    spi_slave_hd_read_buffer(SPI_HD_HOST, SPIHD_REG_HOST_RX_MAX,
                             (uint8_t *)&s_host_rx_max, sizeof(s_host_rx_max));
    if (s_host_rx_max < SPI_HD_FRAME_BUF_SIZE ||
        s_host_rx_max > SPI_HD_FRAME_BUF_SIZE * 2U) {
        spi_hd_transport_fatal("invalid host receive capacity", ESP_ERR_INVALID_SIZE);
        goto out;
    }

    for (i = 0; i < SPI_HD_RX_QUEUE_SIZE; i++) {
        ret = spi_hd_queue_dma(SPI_SLAVE_CHAN_RX,
                               &s_rx_slots[i].trans, SPI_HD_WAIT_TICKS);
        if (ret != ESP_OK) {
            if (spi_hd_is_running())
                spi_hd_transport_fatal("initial RX DMA descriptor enqueue", ret);
            goto out;
        }
    }

    /*
     * init() publishes SLAVE_READY just before returning. Give app_main a
     * scheduling window to store if_handle before the event callback touches
     * it; this mirrors the reference SPI-HD transport's post-open settle.
     */
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
    ESP_LOGI(TAG, "SPI-HD RX append preload complete: credits=%" PRIu32,
             s_rx_ready_segments);
#endif
    vTaskDelay(pdMS_TO_TICKS(100));
    if (spi_hd_is_running() && context.event_handler)
        context.event_handler(ESP_OPEN_DATA_PATH);

    while (spi_hd_is_running()) {
        ret_trans = NULL;
        ret = spi_hd_get_dma_result(SPI_SLAVE_CHAN_RX,
                                    &ret_trans, pdMS_TO_TICKS(100));
        if (ret == ESP_ERR_TIMEOUT)
            continue;
        if (ret != ESP_OK || !ret_trans) {
            if (!spi_hd_is_running())
                break;
            /* Descriptor ownership is unknown on a non-timeout result.
             * Do not continue advertising RX credits with a dead queue.
             */
            spi_hd_transport_fatal("RX DMA completion", ret != ESP_OK ? ret : ESP_FAIL);
            break;
        }
        if (!spi_hd_owned_rx_desc(ret_trans)) {
            spi_hd_transport_fatal("RX DMA returned an unknown descriptor", ESP_FAIL);
            break;
        }
        /* Descriptor identity alone is insufficient if the DMA provider
         * overwrote its data/length fields. Validate ownership and bounds
         * before accessing the buffer.
         */
        if (ret_trans->data != ((spi_hd_rx_slot_t *)ret_trans)->buf ||
            ret_trans->len != SPI_HD_RX_SEGMENT_SIZE) {
            spi_hd_transport_fatal("RX DMA buffer ownership/size mismatch", ESP_FAIL);
            break;
        }
        /* DMA completion metadata must never index beyond its buffer.
         * Reject impossible lengths before assembly.
         */
        if (ret_trans->trans_len > ret_trans->len) {
            ESP_LOGE(TAG, "SPI-HD RX DMA length overflow: actual=%u allocated=%u",
                     (unsigned int)ret_trans->trans_len,
                     (unsigned int)ret_trans->len);
            spi_hd_reset_assembly();
            spi_hd_transport_fatal("RX DMA descriptor exceeded its allocation",
                                   ESP_ERR_INVALID_SIZE);
            break;
        }

        if (!ret_trans->trans_len) {
            spi_hd_transport_fatal("empty RX DMA completion", ESP_ERR_INVALID_SIZE);
            break;
        }

        spi_hd_consume_segment(ret_trans->data, ret_trans->trans_len);
        if (!spi_hd_is_running())
            break;

        /* Reuse the descriptor only after its payload has been consumed. */
        ret_trans->trans_len = 0;
        ret = spi_hd_queue_dma(SPI_SLAVE_CHAN_RX,
                               ret_trans, SPI_HD_WAIT_TICKS);
        if (ret != ESP_OK) {
            if (spi_hd_is_running())
                spi_hd_transport_fatal("RX DMA descriptor requeue", ret);
            break;
        }
        /* RX ownership has returned to DMA. */
        esp_hosted_spi_idle_window(&last_idle_window);
    }

out:
    spi_hd_task_exit(&spi_hd_rx_task_handle);
}

#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
/* Missed CS interrupts cost at most this much: the wait polls as well. */
#define SPI_HD_TX_READ_POLL_TICKS \
    (pdMS_TO_TICKS(10) ? pdMS_TO_TICKS(10) : 1)

/* Called by the TX completion task after the TX EOF of the only in-flight
 * descriptor. Returns once the host has read it (true), or false when the
 * driver stops first. CS interrupt notifications only wake this task early:
 * every wakeup and timeout re-checks the tracked state.
 */
static bool spi_hd_wait_tx_consumed(void)
{
    TickType_t start = xTaskGetTickCount();
    TickType_t last_control_check = start;
    bool first = true, logged = false;
    bool done, active;

    for (;;) {
        portENTER_CRITICAL(&s_data_ready_lock);
        if (first) {
            s_tx_track.dma_done = true;
            s_tx_read_waiter = xTaskGetCurrentTaskHandle();
        }
        spi_hd_tx_poll_locked();
        done = spi_hd_tx_track_done(&s_tx_track);
        active = s_tx_track.active;
        if (first && !done)
            s_tx_read_waits++;
        if (done || !active) {
            s_tx_track.active = false;
            s_tx_read_waiter = NULL;
        }
        portEXIT_CRITICAL(&s_data_ready_lock);
        if (done)
            return true;
        if (!active || !spi_hd_is_running())
            break;
        first = false;
        ulTaskNotifyTake(pdTRUE, SPI_HD_TX_READ_POLL_TICKS);
        if ((TickType_t)(xTaskGetTickCount() - last_control_check) >=
            pdMS_TO_TICKS(100)) {
            last_control_check = xTaskGetTickCount();
            /* A host that never reads asks for a new session this way. */
            spi_hd_check_restart();
        }
        if (!logged &&
            (TickType_t)(xTaskGetTickCount() - start) >= pdMS_TO_TICKS(1000)) {
            logged = true;
            s_tx_read_long++;
            ESP_LOGW(TAG, "SPI-HD E2H: host has not read published data for 1 s (TX_BUF_LEN 0x%06" PRIx32 ")",
                     s_tx_ready_bytes & SPIHD_TX_BUF_LEN_MASK);
        }
    }
    portENTER_CRITICAL(&s_data_ready_lock);
    s_tx_read_waiter = NULL;
    portEXIT_CRITICAL(&s_data_ready_lock);
    return false;
}
#endif

static void spi_hd_tx_done_task(void *arg)
{
    spi_slave_hd_data_t *ret_trans = NULL;
    spi_hd_tx_desc_t *desc;
    esp_err_t ret;
    TickType_t last_control_check = xTaskGetTickCount();
    TickType_t last_idle_window = last_control_check;

    (void)arg;

    while (spi_hd_is_running()) {
        if ((TickType_t)(xTaskGetTickCount() - last_control_check) >=
            pdMS_TO_TICKS(100)) {
            last_control_check = xTaskGetTickCount();
            spi_hd_check_restart();
        }
        ret_trans = NULL;
        ret = spi_hd_get_dma_result(SPI_SLAVE_CHAN_TX,
                                    &ret_trans, pdMS_TO_TICKS(100));
        if (ret == ESP_ERR_TIMEOUT)
            continue;
        if (ret != ESP_OK || !ret_trans) {
            if (!spi_hd_is_running())
                break;
            /* This queue has only one DMA owner. Ignoring a completion
             * failure can strand the semaphore and all future E2H TX.
             */
            spi_hd_transport_fatal("TX DMA completion", ret != ESP_OK ? ret : ESP_FAIL);
            break;
        }

        desc = (spi_hd_tx_desc_t *)ret_trans;
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
        /* Even when stopping, DMA no longer reads the descriptor's memory. */
        spi_hd_wait_tx_consumed();
#endif
        if (!spi_hd_release_tx_owner(desc)) {
            spi_hd_transport_fatal("TX DMA returned an unowned descriptor", ESP_FAIL);
            break;
        }
        if (desc->raw_tp)
            debug_raw_tp_tx_complete(desc->raw_tp_run_id, desc->raw_tp_frames);
#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
        if (spi_hd_is_batch_desc(desc)) {
        } else
#endif
        {
            heap_caps_free(desc->buf);
            free(desc);
        }
        xSemaphoreGive(spi_hd_tx_sem);
        esp_hosted_spi_idle_window(&last_idle_window);
    }

    spi_hd_task_exit(&spi_hd_tx_done_task_handle);
}

/* Takes ownership of the DMA-capable frame on every return path. */
static int spi_hd_queue_frame(uint8_t *frame, size_t len,
                              bool raw_tp, uint32_t raw_tp_run_id)
{
    spi_hd_tx_desc_t *desc;
    esp_err_t ret;

    if (!spi_hd_is_running() || !frame || !len || len > SPI_HD_FRAME_BUF_SIZE) {
        heap_caps_free(frame);
        return ESP_FAIL;
    }

    if (spi_hd_wait_sem(spi_hd_tx_sem) != pdTRUE) {
        heap_caps_free(frame);
        return ESP_FAIL;
    }

    desc = calloc(1, sizeof(*desc));
    if (!desc) {
        heap_caps_free(frame);
        xSemaphoreGive(spi_hd_tx_sem);
        return ESP_ERR_NO_MEM;
    }

    desc->buf = frame;
    desc->trans.data = desc->buf;
    desc->trans.len = len;
    desc->raw_tp = raw_tp;
    desc->raw_tp_run_id = raw_tp_run_id;
    desc->raw_tp_frames = raw_tp ? 1 : 0;

    /* Track ownership before exposing the descriptor to DMA. */
    if (!spi_hd_add_tx_owner(desc)) {
        heap_caps_free(desc->buf);
        free(desc);
        xSemaphoreGive(spi_hd_tx_sem);
        return ESP_FAIL;
    }
    ret = spi_hd_queue_dma(SPI_SLAVE_CHAN_TX,
                           &desc->trans, SPI_HD_WAIT_TICKS);
    if (ret != ESP_OK) {
        spi_hd_release_tx_owner(desc);
        heap_caps_free(desc->buf);
        free(desc);
        xSemaphoreGive(spi_hd_tx_sem);
        return ret;
    }

    return ESP_OK;
}

#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
static void spi_hd_tx_batch_task(void *arg)
{
    spi_hd_tx_slot_t *slot, *next;
    unsigned int frames, logs = 0;
    TickType_t last_idle_window = xTaskGetTickCount();
    spi_hd_tx_desc_t *desc;
    esp_err_t ret;
    (void)arg;

    while (spi_hd_is_running()) {
        /* Wait for input before taking the TX semaphore: boot events must
         * still be able to transmit while this queue is empty.
         */
        if (xQueueReceive(s_tx_pending_slots, &slot, pdMS_TO_TICKS(100)) != pdTRUE)
            continue;
        desc = &s_tx_batch_desc[0];
        if (spi_hd_wait_sem(spi_hd_tx_sem) != pdTRUE)
            break;
        desc->trans.len = 0;
        desc->raw_tp = slot->raw_tp;
        desc->raw_tp_run_id = slot->run_id;
        desc->raw_tp_frames = 0;
        frames = 0;
        for (;;) {
            memcpy(desc->buf + desc->trans.len,
                   slot->buf, slot->len);
            desc->trans.len += slot->len;
            if (slot->raw_tp)
                desc->raw_tp_frames++;
            frames++;
            /* The pool buffers stay allocated until driver quiescence;
             * returning a slot does not alter the DMA aggregate.
             */
            xQueueSend(s_tx_free_slots, &slot, 0);
            if (frames >= SPI_HD_TX_BATCH_FRAMES ||
                xQueuePeek(s_tx_pending_slots, &next, 0) != pdTRUE ||
                next->len > s_host_rx_max - desc->trans.len ||
                next->raw_tp != desc->raw_tp ||
                next->run_id != desc->raw_tp_run_id)
                break;
            if (xQueueReceive(s_tx_pending_slots, &slot, 0) != pdTRUE)
                break;
        }
        desc->trans.data = desc->buf;
        if (!spi_hd_add_tx_owner(desc))
            ret = ESP_FAIL;
        else
            ret = spi_hd_queue_dma(SPI_SLAVE_CHAN_TX,
                                  &desc->trans, SPI_HD_WAIT_TICKS);
        if (ret != ESP_OK) {
            spi_hd_release_tx_owner(desc);
            if (desc->raw_tp)
                debug_raw_tp_tx_failed(desc->raw_tp_run_id, desc->raw_tp_frames);
            ESP_LOGE(TAG, "TX batch queue failed: %s", esp_err_to_name(ret));
            xSemaphoreGive(spi_hd_tx_sem);
            if (spi_hd_is_running())
                spi_hd_transport_fatal("TX batch DMA queue", ret);
            break;
        }
        if (frames > 1 && logs++ < 3)
            ESP_LOGI(TAG, "SPI-HD TX batch: frames=%u bytes=%u",
                     frames, (unsigned int)desc->trans.len);
        /* Descriptor has been handed to DMA. */
        esp_hosted_spi_idle_window(&last_idle_window);
    }
    spi_hd_task_exit(&s_tx_batch_task_handle);
}
#endif

static int32_t spi_hd_write_active(interface_handle_t *handle,
                                  interface_buffer_handle_t *buf_handle)
{
    struct esp_payload_header *header;
    uint8_t *frame;
    uint16_t offset = sizeof(struct esp_payload_header);
    size_t total_len, wire_len;
    bool raw_tp = false;
    esp_err_t ret;
#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
    spi_hd_tx_slot_t *slot;
#endif

    if (!spi_hd_is_running() || !handle || handle->state != ACTIVE || !buf_handle ||
        !buf_handle->payload || !buf_handle->payload_len)
        return ESP_FAIL;

    total_len = offset + buf_handle->payload_len;
    if (total_len > SPI_HD_FRAME_BUF_SIZE)
        return ESP_FAIL;
    wire_len = SPIHD_WIRE_SPAN(total_len);

#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
    if (spi_hd_wait_queue_receive(s_tx_free_slots, &slot) != pdTRUE)
        return ESP_FAIL;
    frame = slot->buf;
    memset(frame, 0, wire_len);
#else
    frame = heap_caps_calloc(1, wire_len, MALLOC_CAP_DMA);
    if (!frame)
        return ESP_ERR_NO_MEM;
#endif

    header = (struct esp_payload_header *)frame;
    header->if_type = buf_handle->if_type;
    header->if_num = buf_handle->if_num;
    header->len = htole16(buf_handle->payload_len);
    header->offset = htole16(offset);
    header->flags = buf_handle->flag;
    header->packet_type = buf_handle->pkt_type;
    if (header->if_type == ESP_TEST_IF) {
        debug_raw_tp_set_seq(header, buf_handle->raw_tp_seq);
        raw_tp = true;
    }

    memcpy(frame + offset, buf_handle->payload, buf_handle->payload_len);

#if CONFIG_ESP_SPI_HD_CHECKSUM
    header->checksum = htole16(compute_checksum(frame, total_len));
#endif

#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
    slot->len = wire_len;
    slot->raw_tp = raw_tp;
    slot->run_id = raw_tp ? buf_handle->raw_tp_run_id : 0;
    ret = spi_hd_wait_queue_send(s_tx_pending_slots, &slot) == pdTRUE ?
          ESP_OK : ESP_FAIL;
    if (ret != ESP_OK)
        xQueueSend(s_tx_free_slots, &slot, 0);
#else
    ret = spi_hd_queue_frame(frame, wire_len, raw_tp,
                             buf_handle->raw_tp_run_id);
#endif

    if (ret != ESP_OK && raw_tp)
        debug_raw_tp_tx_failed(buf_handle->raw_tp_run_id, 1);
    return ret == ESP_OK ? buf_handle->payload_len : ESP_FAIL;
}

static int spi_hd_read_active(interface_handle_t *handle,
                              interface_buffer_handle_t *buf_handle)
{
    BaseType_t ret = pdFALSE;

    if (!spi_hd_is_running() || !handle || handle->state != ACTIVE || !buf_handle)
        return ESP_FAIL;

    if (spi_hd_wait_sem(spi_hd_rx_sem) != pdTRUE)
        return ESP_FAIL;

    ret = esp_hosted_spi_queue_receive(spi_hd_rx_queue, buf_handle);

    return ret == pdTRUE ? buf_handle->payload_len : ESP_FAIL;
}

static int32_t esp_spi_hd_write(interface_handle_t *handle,
                                interface_buffer_handle_t *buf_handle)
{
    int32_t ret;
    if (!spi_hd_api_enter())
        return ESP_FAIL;
    ret = spi_hd_write_active(handle, buf_handle);
    spi_hd_api_leave();
    return ret;
}

static int esp_spi_hd_read(interface_handle_t *handle,
                           interface_buffer_handle_t *buf_handle)
{
    int ret;
    if (!spi_hd_api_enter())
        return ESP_FAIL;
    ret = spi_hd_read_active(handle, buf_handle);
    spi_hd_api_leave();
    return ret;
}

static void spi_hd_bus_cfg(spi_bus_config_t *bus_cfg)
{
    memset(bus_cfg, 0, sizeof(*bus_cfg));
    bus_cfg->data0_io_num = GPIO_D0;
    bus_cfg->data1_io_num = GPIO_D1;
    bus_cfg->data2_io_num = GPIO_D2;
    bus_cfg->data3_io_num = GPIO_D3;
    bus_cfg->data4_io_num = -1;
    bus_cfg->data5_io_num = -1;
    bus_cfg->data6_io_num = -1;
    bus_cfg->data7_io_num = -1;
    bus_cfg->sclk_io_num = GPIO_SCLK;
    bus_cfg->max_transfer_sz = SPI_HD_RX_SEGMENT_SIZE > SPI_HD_FRAME_BUF_SIZE ?
                               SPI_HD_RX_SEGMENT_SIZE : SPI_HD_FRAME_BUF_SIZE;
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
    /* IDF sizes the DMA descriptor pool as ceil(max_transfer_sz/4092),
     * independently of queue_size. Each queued RX segment needs one
     * descriptor, including short WRDMA transactions terminated by WR_END.
     * This capacity does not change our advertised/frame byte limit.
     */
    bus_cfg->max_transfer_sz = SPI_MAX_DMA_LEN * SPI_HD_RX_QUEUE_SIZE;
#endif
    bus_cfg->flags = SPICOMMON_BUSFLAG_QUAD;
    bus_cfg->intr_flags = 0;
}

static void spi_hd_slot_cfg(spi_slave_hd_slot_config_t *slot_cfg)
{
    memset(slot_cfg, 0, sizeof(*slot_cfg));
    slot_cfg->spics_io_num = GPIO_CS;
    slot_cfg->mode = CONFIG_ESP_SPI_HD_MODE;
    slot_cfg->command_bits = 8;
    slot_cfg->address_bits = 8;
    slot_cfg->dummy_bits = 8;
    slot_cfg->queue_size = SPI_HD_RX_QUEUE_SIZE;
    slot_cfg->dma_chan = SPI_HD_DMA_CHAN;
#ifndef CONFIG_ESP_SPI_HD_DMA_APPEND
    slot_cfg->cb_config = (spi_slave_hd_callback_config_t) {
        .cb_send_dma_ready = spi_hd_cb_tx_ready,
        .cb_recv_dma_ready = spi_hd_cb_rx_ready,
        .cb_cmd9 = spi_hd_cb_cmd9,
    };
#endif
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
    slot_cfg->flags |= SPI_SLAVE_HD_APPEND_MODE;
    ESP_LOGI(TAG, "SPI-HD append DMA enabled: preloaded RX descriptors=%u",
             (unsigned int)SPI_HD_RX_QUEUE_SIZE);
#endif
}

static void spi_hd_cleanup_resources(void)
{
    int i;

    TickType_t started = xTaskGetTickCount();
    bool busy;

    spi_hd_set_running(false);
    /* Stop admission, then allow bounded waits to finish naturally. Never
     * delete a task inside a DMA API or free resources beneath a caller. */
    do {
        portENTER_CRITICAL(&s_lifecycle_lock);
        busy = s_api_users || spi_hd_rx_task_handle || spi_hd_tx_done_task_handle;
#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
        busy = busy || s_tx_batch_task_handle;
#endif
        portEXIT_CRITICAL(&s_lifecycle_lock);
        if (!busy)
            break;
        if ((TickType_t)(xTaskGetTickCount() - started) >= SPI_HD_STOP_TICKS) {
            ESP_LOGE(TAG, "SPI-HD shutdown did not quiesce; restarting");
            esp_restart();
            return;
        }
        vTaskDelay(1);
    } while (true);

    spi_hd_data_ready_gate_deinit();
    spi_hd_data_ready_off();
    if (s_driver_initialized) {
        spi_hd_write_reg32(SPIHD_REG_SLAVE_READY, 0);
        if (spi_slave_hd_deinit(SPI_HD_HOST) != ESP_OK) {
            ESP_LOGE(TAG, "SPI-HD DMA deinit failed; restarting");
            esp_restart();
            return;
        }
        s_driver_initialized = false;
    }

    /*
     * A queued TX descriptor is owned by this transport, not by the IDF
     * driver. Once spi_slave_hd_deinit() has returned it is safe to reclaim
     * an unfinished descriptor that never reached the completion task.
     */
    for (unsigned int i = 0; i < SPI_HD_TX_INFLIGHT_MAX; i++) {
        spi_hd_tx_desc_t *desc = s_tx_inflight[i];
        if (!desc)
            continue;
        if (desc->raw_tp)
            debug_raw_tp_tx_failed(desc->raw_tp_run_id, desc->raw_tp_frames);
#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
        if (!spi_hd_is_batch_desc(desc)) {
#endif
            heap_caps_free(desc->buf);
            free(desc);
#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
        }
#endif
        s_tx_inflight[i] = NULL;
    }

    esp_hosted_spi_queues_destroy(spi_hd_rx_queue);
    spi_hd_reset_assembly();

    if (s_rx_free_frames) {
        /* esp_spi_hd_read() may have returned before process_rx_pkt()
         * relinquishes the buffer. API users alone do not fence it.
         */
        started = xTaskGetTickCount();
        while (uxQueueMessagesWaiting(s_rx_free_frames) != s_rx_frame_pool_count) {
            if ((TickType_t)(xTaskGetTickCount() - started) >= SPI_HD_STOP_TICKS) {
                ESP_LOGE(TAG, "SPI-HD RX frame consumer did not quiesce; restarting");
                esp_restart();
                return;
            }
            vTaskDelay(1);
        }
        vQueueDelete(s_rx_free_frames);
        s_rx_free_frames = NULL;
    }
    for (unsigned int n = 0; n < s_rx_frame_pool_count; n++) {
        heap_caps_free(s_rx_frame_pool[n]);
        s_rx_frame_pool[n] = NULL;
    }
    s_rx_frame_pool_count = 0;

    if (spi_hd_rx_sem) {
        vSemaphoreDelete(spi_hd_rx_sem);
        spi_hd_rx_sem = NULL;
    }
    if (spi_hd_tx_sem) {
        vSemaphoreDelete(spi_hd_tx_sem);
        spi_hd_tx_sem = NULL;
    }

    for (i = 0; i < SPI_HD_RX_QUEUE_SIZE; i++) {
        heap_caps_free(s_rx_slots[i].buf);
        s_rx_slots[i].buf = NULL;
        memset(&s_rx_slots[i].trans, 0, sizeof(s_rx_slots[i].trans));
    }

#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
    if (s_tx_free_slots) {
        vQueueDelete(s_tx_free_slots);
        s_tx_free_slots = NULL;
    }
    if (s_tx_pending_slots) {
        vQueueDelete(s_tx_pending_slots);
        s_tx_pending_slots = NULL;
    }
    for (i = 0; i < SPI_HD_TX_POOL_SIZE; i++) {
        heap_caps_free(s_tx_pool[i].buf);
        memset(&s_tx_pool[i], 0, sizeof(s_tx_pool[i]));
    }
    for (i = 0; i < SPI_HD_TX_BATCH_BUFFERS; i++) {
        heap_caps_free(s_tx_batch_desc[i].buf);
        memset(&s_tx_batch_desc[i], 0, sizeof(s_tx_batch_desc[i]));
    }
#endif
    s_tx_ready_bytes = 0;
    s_rx_ready_segments = 0;
    s_host_rx_max = 0;
    memset(&if_handle_g, 0, sizeof(if_handle_g));
}

static interface_handle_t *esp_spi_hd_init(void)
{
    spi_bus_config_t bus_cfg;
    spi_slave_hd_slot_config_t slot_cfg;
    gpio_config_t dr_cfg = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = 1ULL << GPIO_DATA_READY,
    };
    uint8_t zero_regs[SPIHD_REGISTER_BYTES] = {0};
    uint32_t value, session_lo, session_hi;
    int i;
    esp_err_t ret;

    spi_hd_set_running(false);
    s_driver_initialized = false;
    memset(s_tx_inflight, 0, sizeof(s_tx_inflight));
    spi_hd_reset_assembly();

    ESP_LOGI(TAG,
             "SPI-HD/QIO CLK=%d CS=%d D0=%d D1=%d D2=%d D3=%d DR=%d mode=%d",
             GPIO_SCLK, GPIO_CS, GPIO_D0, GPIO_D1, GPIO_D2, GPIO_D3,
             GPIO_DATA_READY, CONFIG_ESP_SPI_HD_MODE);

    ret = gpio_config(&dr_cfg);
    if (ret != ESP_OK)
        return NULL;
    spi_hd_data_ready_off();
    ret = gpio_set_pull_mode(GPIO_DATA_READY, GPIO_PULLDOWN_ONLY);
    if (ret != ESP_OK)
        return NULL;
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
    /* The host only needs an edge for its interrupt; a slow one couples
     * less into the bus (see the Data Ready comment above). Qualified in
     * append mode only.
     */
    ret = gpio_set_drive_capability(GPIO_DATA_READY, GPIO_DRIVE_CAP_0);
    if (ret != ESP_OK)
        return NULL;
#endif
    ret = gpio_set_pull_mode(GPIO_SCLK, GPIO_PULLUP_ONLY);
    if (ret != ESP_OK)
        return NULL;
    ret = gpio_set_pull_mode(GPIO_CS, GPIO_PULLUP_ONLY);
    if (ret != ESP_OK)
        return NULL;

    spi_hd_bus_cfg(&bus_cfg);
    spi_hd_slot_cfg(&slot_cfg);

    ret = spi_slave_hd_init(SPI_HD_HOST, &bus_cfg, &slot_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "spi_slave_hd_init failed: %s", esp_err_to_name(ret));
        return NULL;
    }
    s_driver_initialized = true;

    ret = spi_hd_data_ready_gate_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Data Ready CS gate init failed: %s", esp_err_to_name(ret));
        goto fail;
    }

    spi_hd_rx_sem = xSemaphoreCreateCounting(
        SPI_HD_RX_QUEUE_SIZE * MAX_PRIORITY_QUEUES, 0);
    spi_hd_tx_sem = xSemaphoreCreateCounting(SPI_HD_TX_INFLIGHT_MAX, SPI_HD_TX_INFLIGHT_MAX);
    if (!spi_hd_rx_sem || !spi_hd_tx_sem)
        goto fail;

    if (esp_hosted_spi_queues_create(spi_hd_rx_queue, SPI_HD_RX_QUEUE_SIZE) != ESP_OK)
        goto fail;

    s_rx_free_frames = xQueueCreate(SPI_HD_RX_FRAME_POOL_SIZE, sizeof(uint8_t *));
    if (!s_rx_free_frames)
        goto fail;
    for (unsigned int n = 0; n < SPI_HD_RX_FRAME_POOL_SIZE; n++) {
        uint8_t *frame = heap_caps_malloc(SPI_HD_FRAME_BUF_SIZE, MALLOC_CAP_8BIT);
        if (!frame)
            goto fail;
        if (xQueueSend(s_rx_free_frames, &frame, 0) != pdTRUE) {
            heap_caps_free(frame);
            goto fail;
        }
        s_rx_frame_pool[s_rx_frame_pool_count++] = frame;
    }
    ESP_LOGI(TAG, "SPI-HD RX frame pool: slots=%u", s_rx_frame_pool_count);

    s_tx_ready_bytes = 0;
    s_rx_ready_segments = 0;
    spi_slave_hd_write_buffer(SPI_HD_HOST, 0, zero_regs, sizeof(zero_regs));

    memset(&if_handle_g, 0, sizeof(if_handle_g));
    if_handle_g.state = INIT;

    for (i = 0; i < SPI_HD_RX_QUEUE_SIZE; i++) {
        s_rx_slots[i].buf =
            heap_caps_malloc(SPI_HD_RX_SEGMENT_SIZE, MALLOC_CAP_DMA);
        if (!s_rx_slots[i].buf)
            goto fail;
        memset(&s_rx_slots[i].trans, 0, sizeof(s_rx_slots[i].trans));
        s_rx_slots[i].trans.data = s_rx_slots[i].buf;
        s_rx_slots[i].trans.len = SPI_HD_RX_SEGMENT_SIZE;
    }

#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
    s_tx_free_slots = xQueueCreate(SPI_HD_TX_POOL_SIZE, sizeof(spi_hd_tx_slot_t *));
    s_tx_pending_slots = xQueueCreate(SPI_HD_TX_POOL_SIZE, sizeof(spi_hd_tx_slot_t *));
    if (!s_tx_free_slots || !s_tx_pending_slots)
        goto fail;
    for (i = 0; i < SPI_HD_TX_BATCH_BUFFERS; i++) {
        s_tx_batch_desc[i].buf = heap_caps_malloc(SPI_HD_TX_BATCH_SIZE, MALLOC_CAP_DMA);
        if (!s_tx_batch_desc[i].buf)
            goto fail;
    }
    ESP_LOGI(TAG, "SPI-HD TX pipeline: buffers=%u", SPI_HD_TX_BATCH_BUFFERS);
    for (i = 0; i < SPI_HD_TX_POOL_SIZE; i++) {
        spi_hd_tx_slot_t *slot = &s_tx_pool[i];
        slot->buf = heap_caps_malloc(SPI_HD_FRAME_BUF_SIZE, MALLOC_CAP_8BIT);
        if (!slot->buf)
            goto fail;
        if (xQueueSend(s_tx_free_slots, &slot, 0) != pdTRUE)
            goto fail;
    }
#endif
    spi_hd_set_running(true);
    if (xTaskCreate(spi_hd_rx_task, "spi_hd_rx",
                    TASK_DEFAULT_STACK_SIZE, NULL, TASK_DEFAULT_PRIO,
                    &spi_hd_rx_task_handle) != pdTRUE)
        goto fail_running;
    if (xTaskCreate(spi_hd_tx_done_task, "spi_hd_tx_done",
                    TASK_DEFAULT_STACK_SIZE, NULL, TASK_DEFAULT_PRIO,
                    &spi_hd_tx_done_task_handle) != pdTRUE)
        goto fail_running;

#ifdef CONFIG_ESP_SPI_HD_TX_BATCH
    if (xTaskCreate(spi_hd_tx_batch_task, "spi_hd_tx_batch",
                    TASK_DEFAULT_STACK_SIZE, NULL, TASK_DEFAULT_PRIO,
                    &s_tx_batch_task_handle) != pdTRUE)
        goto fail_running;
    value = SPI_HD_TX_BATCH_SIZE * SPI_HD_TX_INFLIGHT_MAX;
#else
    value = SPI_HD_FRAME_BUF_SIZE;
#endif
    spi_hd_write_reg32(SPIHD_REG_MAX_TX_BUF_LEN, value);

    /* RX descriptors are segment-sized; advertise the true WRDMA limit. */
    value = SPI_HD_RX_SEGMENT_SIZE;
    spi_hd_write_reg32(SPIHD_REG_MAX_RX_BUF_LEN, value);

    do {
        session_lo = esp_random();
        session_hi = esp_random();
    } while (!(session_lo | session_hi));
    spi_hd_write_reg32(SPIHD_REG_SESSION_LO, session_lo);
    spi_hd_write_reg32(SPIHD_REG_SESSION_HI, session_hi);
    spi_hd_write_reg32(SPIHD_REG_RX_CREDIT_WINDOW, SPI_HD_RX_QUEUE_SIZE);
    spi_hd_write_reg32(SPIHD_REG_CONTROL_MAX_HZ,
                       (CONFIG_ESP_SPI_HD_CONTROL_MAX_CLK_MHZ < CONFIG_ESP_SPI_HD_MAX_CLK_MHZ ?
                        CONFIG_ESP_SPI_HD_CONTROL_MAX_CLK_MHZ : CONFIG_ESP_SPI_HD_MAX_CLK_MHZ) * 1000000U);
    spi_hd_write_reg32(SPIHD_REG_PAYLOAD_MAX_HZ,
                       CONFIG_ESP_SPI_HD_MAX_CLK_MHZ * 1000000U);
    value = SPIHD_STATE_SLAVE_READY | SPIHD_CAP_PROTOCOL_V3 | SPIHD_CAP_PEER_RESTART;
#ifdef CONFIG_ESP_SPI_HD_DMA_APPEND
    value |= SPIHD_CAP_DMA_APPEND;
#endif
#ifdef CONFIG_ESP_SPI_HD_TX_LEN_MIRROR
    spi_hd_write_reg32(SPIHD_REG_TX_LEN_MIRROR + 4, 0);
    spi_hd_write_reg32(SPIHD_REG_TX_LEN_MIRROR, 0);
    value |= SPIHD_CAP_TX_LEN_MIRROR;
#endif
    spi_hd_write_reg32(SPIHD_REG_SLAVE_READY, value);

    return &if_handle_g;

fail_running:
fail:
    ESP_LOGE(TAG, "SPI-HD initialization failed");
    spi_hd_cleanup_resources();
    return NULL;
}

static esp_err_t esp_spi_hd_reset(interface_handle_t *handle)
{
    (void)handle;
    return ESP_OK;
}

static void esp_spi_hd_deinit(interface_handle_t *handle)
{
    (void)handle;
    spi_hd_cleanup_resources();
}

interface_context_t *hosted_spi_hd_insert(int (*event_handler)(uint8_t val))
{
    ESP_LOGI(TAG, "Using SPI half-duplex/QIO interface");
    memset(&context, 0, sizeof(context));
    context.type = SPI_HD;
    context.if_ops = &if_ops;
    context.event_handler = event_handler;
    return &context;
}

uint32_t hosted_spi_hd_rx_buf_size(void)
{
    return SPI_HD_FRAME_BUF_SIZE;
}

int hosted_spi_hd_remove(void)
{
    memset(&context, 0, sizeof(context));
    return 0;
}

static esp_err_t spi_hd_send_bootup_event(uint32_t cap, uint32_t ext_cap)
{
    struct esp_payload_header *header __attribute__((unused));
    uint8_t *frame;
    uint16_t total_len;
    esp_err_t ret;

    frame = heap_caps_calloc(1, SPI_HD_FRAME_BUF_SIZE, MALLOC_CAP_DMA);
    if (!frame)
        return ESP_ERR_NO_MEM;

    ret = esp_hosted_build_boot_event(frame, SPI_HD_FRAME_BUF_SIZE,
                                      cap, ext_cap, SPI_HD, CONFIG_ESP_SPI_HD_MAX_CLK_MHZ,
                                      SPI_HD_FRAME_BUF_SIZE, &total_len);
    if (ret != ESP_OK) {
        heap_caps_free(frame);
        return ret;
    }
    header = (struct esp_payload_header *)frame;
#if CONFIG_ESP_SPI_HD_CHECKSUM
    header->checksum = htole16(compute_checksum(frame, total_len));
#endif

    ret = spi_hd_queue_frame(frame, SPIHD_WIRE_SPAN(total_len), false, 0);
    return ret;
}

esp_err_t hosted_spi_hd_boot_event(uint32_t cap, uint32_t ext_cap)
{
    esp_err_t ret;
    if (!spi_hd_api_enter())
        return ESP_ERR_INVALID_STATE;
    ret = spi_hd_send_bootup_event(cap, ext_cap);
    spi_hd_api_leave();
    return ret;
}
