/* How long a packed SPI transaction is. The production code of both ends,
 * inserted from the firmware's spi_slave_api.c and the host's esp_spi_duplex.c, runs
 * against each other with random traffic: whatever the firmware put in a slot
 * must lie within the bytes the host clocks, and arrive once and in order. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adapter.h"
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error This harness requires a little-endian machine
#endif
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

/* ---- firmware ---- */
#undef htole16
#undef le16toh
#define htole16(v) ((uint16_t)(v))
#define le16toh(v) (v)
#define SPI_SLOT_NUM 2
#define SPI_UNPACKED_XFER_LEN 1600
#define SPI_BITS_PER_WORD 8
#define RX_BUF_SIZE 8192
#define MALLOC_CAP_DMA 0
#define ESP_SPI_CONTROLLER 0
#define ESP_OK 0
#define pdTRUE 1
#define portMAX_DELAY 0
#define ESP_LOGE(...) abort()
#define esp_restart() abort()
#define heap_caps_malloc(n, caps) malloc(n)
typedef int esp_err_t;
typedef struct queue *QueueHandle_t;
typedef struct { const void *tx_buffer; void *rx_buffer, *user; size_t length; } spi_slave_transaction_t;
typedef struct {
    spi_slave_transaction_t trans;
    uint8_t *dma_tx;
    bool in_use, has_tx, is_raw_tp, reboot_ack, packed;
    size_t tx_wire_len;
    uint32_t raw_tp_run_id;
    uint16_t raw_tp_frames;
} spi_slot_t;
typedef struct {
    uint8_t if_type;
    uint8_t *payload;
    uint16_t payload_len;
    void *priv_buffer_handle;
    void (*free_buf_handle)(void *);
    uint32_t raw_tp_run_id;
} interface_buffer_handle_t;

#define DEPTH 10
struct queue { interface_buffer_handle_t f[DEPTH]; unsigned int head, n; };
static struct queue queues[MAX_PRIORITY_QUEUES];
static QueueHandle_t spi_tx_queue[MAX_PRIORITY_QUEUES] = { &queues[0], &queues[1], &queues[2] };
static QueueHandle_t s_rx_buf_pool;
static uint8_t emergency[RX_BUF_SIZE], *s_emergency_rx_buf = emergency;
static bool s_emergency_rx_in_use, data_ready;
static uint8_t tx_mem[SPI_SLOT_NUM][RX_BUF_SIZE];
static spi_slot_t s_slots[SPI_SLOT_NUM] = { { .dma_tx = tx_mem[0] }, { .dma_tx = tx_mem[1] } };
static volatile uint32_t s_pack_limit;
static size_t s_next_limit;
#define SPI_FULL_SIZE_SLOTS 16
static uint8_t s_full_size_slots;
static spi_slot_t *armed;

static int xQueuePeek(QueueHandle_t q, interface_buffer_handle_t *out, int wait)
{
    (void)wait;
    if (!q->n)
        return 0;
    *out = q->f[q->head];
    return pdTRUE;
}
static int queue_take(QueueHandle_t q, interface_buffer_handle_t *out)
{
    if (!xQueuePeek(q, out, 0))
        return 0;
    q->head = (q->head + 1) % DEPTH;
    q->n--;
    return pdTRUE;
}
#define xQueueReceive(q, out, wait) queue_take(q, (void *)(out))
static bool debug_raw_tp_is_run_active(uint32_t run) { (void)run; return true; }
static bool spi_tx_queues_pending(void) { return queues[0].n || queues[1].n || queues[2].n; }
static bool spi_sync_dummy_slot_data_ready(void) { return data_ready = spi_tx_queues_pending(); }
static bool get_next_tx_buffer(interface_buffer_handle_t *out)
{
    return queue_take(&queues[0], out) || queue_take(&queues[1], out) ||
           queue_take(&queues[2], out);
}
static esp_err_t spi_slave_queue_trans(int host, spi_slave_transaction_t *t, int wait)
{
    (void)host; (void)wait;
    armed = t->user;
    if (armed->has_tx)
        data_ready = true;
    return ESP_OK;
}

/* @FIRMWARE@ */

/* ---- host ---- */
#define SPI_BUF_SIZE 1600
#define SPI_MAX_BUF_SIZE 8192
#define esp_wire_le16_to_cpu(v) (v)
#define ALIGN(v, a) (((v) + (a) - 1) & ~((a) - 1))
#define BUILD_BUG_ON(c) _Static_assert(!(c), #c)
#define esp_err(...) abort()
struct sk_buff { u8 *data; u32 len; };
struct esp_spi_duplex { struct { void *adapter; } esp; u8 *rx_idle; u32 xfer_len, rx_len; };
static bool dma = true; /* the controller gets a buffer for a send-only transfer */
static u8 wire[SPI_MAX_BUF_SIZE], rx_data[SPI_MAX_BUF_SIZE];
static struct esp_spi_duplex ctx = { .rx_idle = wire };
static struct sk_buff the_skb = { .data = rx_data };
static u32 got, sent;

static bool memchr_inv(const void *p, int c, size_t n)
{
    const u8 *b = p;

    while (n--)
        if (*b++ != (u8)c)
            return true;
    return false;
}
static struct sk_buff *esp_spi_alloc_skb(u32 len) { the_skb.len = len; return &the_skb; }
static void dev_kfree_skb(struct sk_buff *skb) { (void)skb; abort(); }
static void esp_restart_firmware(void *adapter) { (void)adapter; abort(); }
static void esp_rx_copy_frame(void *adapter, struct sk_buff *skb, const void *src, u32 span)
{
    (void)adapter;
    memcpy(skb->data, src, span);
}
/* Each frame holds its number, counted per priority. */
static u32 next_rx[MAX_PRIORITY_QUEUES], next_tx[MAX_PRIORITY_QUEUES];
static int prio_of(int if_type)
{
    return if_type == ESP_INTERNAL_IF ? 0 : if_type == ESP_HCI_IF ? 1 : 2;
}
static int process_rx_buf(struct esp_spi_duplex *c, struct sk_buff *skb, bool rx_pending)
{
    const struct esp_payload_header *h = (const void *)skb->data;
    u32 seq;

    (void)c; (void)rx_pending;
    assert(h->if_type < ESP_MAX_IF && h->len && (u32)h->len + h->offset == skb->len);
    memcpy(&seq, skb->data + h->offset, sizeof(seq));
    assert(seq == next_rx[prio_of(h->if_type)]++);
    got++;
    return 0;
}

/* @HOST@ */

/* ---- the link ---- */
static void firmware_write(int if_type, u32 len)
{
    struct queue *q = &queues[prio_of(if_type)];
    interface_buffer_handle_t *f = &q->f[(q->head + q->n) % DEPTH];
    struct esp_payload_header *h = calloc(1, len);
    u32 seq;

    assert(h && len >= sizeof(*h) + 4 && len <= SPI_UNPACKED_XFER_LEN);
    if (q->n == DEPTH) {
        free(h);
        return;
    }
    h->if_type = if_type;
    h->len = len - sizeof(*h);
    h->offset = sizeof(*h);
    memset(h + 1, 0xFF, h->len);
    seq = next_tx[prio_of(if_type)]++;
    memcpy(h + 1, &seq, sizeof(seq));
    *f = (interface_buffer_handle_t){ .if_type = if_type, .payload = (void *)h,
        .payload_len = len, .priv_buffer_handle = h, .free_buf_handle = free };
    q->n++;
    data_ready = true;
    sent++;
}

/* One transaction as esp_spi_transact() sizes it; error: the host gets nothing. */
static u32 host_clock(u32 own, bool error)
{
    spi_slot_t *slot = armed;
    bool tx_only = !data_ready;
    u32 want = tx_only ? 0 : ctx.rx_len;
    u32 n = ALIGN(own, 4) > want ? ALIGN(own, 4) : want;

    if (n > ctx.xfer_len)
        n = ctx.xfer_len;
    assert(n);
    assert(!slot->has_tx || (!tx_only && slot->tx_wire_len <= n));
    ctx.rx_len = SPI_MAX_BUF_SIZE;
    if (error) {
        /* Its frames are lost; the next ones must still get through. */
        u32 pos = 0;

        while (slot->has_tx && pos < slot->tx_wire_len) {
            const struct esp_payload_header *h = (const void *)(slot->dma_tx + pos);

            next_rx[prio_of(h->if_type)]++;
            got++;
            pos = ALIGN(pos + h->len + h->offset, 4);
        }
    } else if (!tx_only || dma) {
        memset(wire, 0xA5, sizeof(wire));
        memcpy(wire, slot->dma_tx, n);
        if (tx_only)
            assert(esp_spi_rx_idle(&ctx, n));
        else
            esp_spi_rx_packed(&ctx, n, false);
    }
    slot->in_use = false;
    s_emergency_rx_in_use = false;
    queue_next_transaction();
    return n;
}

static void start(u32 size)
{
    s_pack_limit = 0;
    memset(s_slots[0].dma_tx, 0xA5, RX_BUF_SIZE);
    memset(s_slots[1].dma_tx, 0xA5, RX_BUF_SIZE);
    queue_next_transaction();  /* armed before the host's config frame */
    s_pack_limit = size;
    ctx.xfer_len = size;
    ctx.rx_len = SPI_MAX_BUF_SIZE;
}

static void stop(void)
{
    while (data_ready)
        host_clock(0, false);
    assert(got == sent);
    armed->in_use = false;
    s_emergency_rx_in_use = false;
}

/* Nothing on its way for long enough that a slot is limited to one frame. */
static void quiet(void)
{
    int i;

    for (i = 0; i < SPI_FULL_SIZE_SLOTS + 2; i++)
        assert(host_clock(60, false) == 60); /* only what is sent */
}

static void test_sizes(u32 size)
{
    int i;

    dma = true;
    start(size);
    quiet();
    firmware_write(ESP_STA_IF, 80);             /* behind an idle slot */
    assert(host_clock(0, false) == 1600);
    assert(armed->has_tx && host_clock(0, false) == 1600);

    for (i = 0; i < 3; i++)
        firmware_write(ESP_STA_IF, 1500);
    assert(host_clock(0, false) == 1600);
    assert(host_clock(0, false) == 1600);       /* limited to one frame */
    assert(armed->packed && host_clock(0, false) == size);
    for (i = 0; i < 3; i++) {                   /* a stream with gaps */
        host_clock(60, false);
        firmware_write(ESP_STA_IF, 1500);
        firmware_write(ESP_STA_IF, 1500);
        assert(host_clock(0, false) == size);
        assert(armed->packed && host_clock(0, false) == size);
    }

    quiet();
    firmware_write(ESP_STA_IF, 80);
    host_clock(0, false);
    assert(host_clock(size - 8, false) == size - 8); /* what is sent is longer */
    firmware_write(ESP_STA_IF, 80);
    assert(host_clock(0, true) == 1600);        /* a failed transfer: the limit */
    assert(host_clock(0, false) == size);       /* of the next one is unknown */

    quiet();
    dma = false;                                /* and so it is here */
    host_clock(60, false);
    firmware_write(ESP_STA_IF, 80);
    assert(host_clock(0, false) == size);
    stop();
}

static void test_random(u32 size, unsigned int load)
{
    int i, n;

    dma = load & 2;
    start(size);
    for (i = 0; i < 50000; i++) {
        for (n = rand() % (load + 1); n; n--) {
            int kind = rand() % 20;

            if (kind == 0)
                firmware_write(ESP_INTERNAL_IF, 16 + rand() % 1585);
            else if (kind == 1)
                firmware_write(ESP_HCI_IF, 16 + rand() % 1000);
            else
                firmware_write(kind & 1 ? ESP_STA_IF : ESP_TEST_IF,
                               kind < 8 ? 16 + rand() % 100 : 16 + rand() % 1585);
        }
        n = rand() % 3 ? 0 : 16 + rand() % (size - 15);
        if (n || data_ready)
            host_clock(n, !(rand() % 50));
    }
    stop();
}

static void test_mark(void)
{
    struct esp_spi_pack_end end = { .magic = ESP_SPI_PACK_END_MAGIC, .next_len = 64 };

    ctx.rx_len = SPI_MAX_BUF_SIZE;
    assert(esp_spi_rx_end(&ctx, &end) && ctx.rx_len == SPI_MAX_BUF_SIZE); /* damaged */
    end.next_len_inv = (u16)~64;
    assert(esp_spi_rx_end(&ctx, &end) && ctx.rx_len == 64);
    end.magic = 0;
    end.next_len = 128;
    assert(!esp_spi_rx_end(&ctx, &end) && ctx.rx_len == 64);
}

/* A slot clocked as idle that held frames: only the whole ones go up. */
static void test_cut(void)
{
    u32 first = next_rx[prio_of(ESP_STA_IF)], seq = first, before = got, pos;
    int i;

    memset(wire, 0, sizeof(wire));
    for (i = 0, pos = 0; i < 2; i++, pos += 112) {
        struct esp_payload_header *h = (void *)(wire + pos);

        h->if_type = ESP_STA_IF;
        h->len = 100;
        h->offset = sizeof(*h);
        memcpy(h + 1, &seq, sizeof(seq));
        seq++;
    }
    esp_spi_rx_packed(&ctx, 112 + 60, true);    /* the second is cut */
    assert(got == before + 1);
    esp_spi_rx_packed(&ctx, 60, true);          /* so is the first */
    assert(got == before + 1);
    next_rx[prio_of(ESP_STA_IF)]--;             /* the firmware sends it again */
    esp_spi_rx_packed(&ctx, 112, true);
    assert(got == before + 2);
    next_rx[prio_of(ESP_STA_IF)] = first;       /* the link tests count from here */
    got = before;
}

int main(void)
{
    static const u32 sizes[] = { 1604, 3200, 4800, 7680, 8192 };
    unsigned int i, load;

    test_mark();
    test_cut();
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        if (sizes[i] >= 3200)
            test_sizes(sizes[i]);
        for (load = 1; load <= 5; load += 2)
            test_random(sizes[i], load);
    }
    printf("SPI packed transaction sizes: PASS (%u frames)\n", got);
    return 0;
}
