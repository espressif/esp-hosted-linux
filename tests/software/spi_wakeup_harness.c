/* When the host SPI driver wakes its worker, and when it takes a frame: the
 * production functions, inserted from host/spi/esp_spi_common.c and
 * esp_spi_duplex.c, against stub queues, GPIOs and work. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "adapter.h"

typedef uint8_t u8;
typedef uint32_t u32;
typedef struct { int v; } atomic_t;
typedef int spinlock_t;
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v, x) ((v) = (x))
#define smp_mb() do { } while (0)
#define atomic_read(a) ((a)->v)
#define atomic_inc(a) ((a)->v = (int)((unsigned int)(a)->v + 1U))
#define atomic_inc_return(a) atomic_inc(a)
#define spin_lock_irqsave(l, f) (assert(!*(l)), *(l) = 1, (f) = 1)
#define spin_unlock_irqrestore(l, f) (assert(*(l) && (f)), *(l) = 0)

enum { ESP_SPI_PACK_OFF, ESP_SPI_PACK_WANT, ESP_SPI_PACK_ON };
enum { ESP_CONTEXT_INIT, ESP_CONTEXT_READY };
enum { ESP_SPI_STOPPED, ESP_SPI_BOOT, ESP_SPI_RUNNING };

struct sk_buff { u8 *data; bool freed; };
struct sk_buff_head { unsigned int len; };
struct gpio_desc { int value; bool cansleep; };
struct work_struct { unsigned int queued; };
struct workqueue_struct { int unused; };
struct kthread_work { unsigned int queued; };
struct kthread_worker { int unused; };
struct esp_adapter { atomic_t state; bool netdev_paused, raw_paused, session; };
struct esp_spi;
struct esp_spi_protocol {
    unsigned int max_frame;
    bool copies_frames;
    int tx_queue_len;
    bool (*chip_ready)(struct esp_spi *esp);
};
struct esp_spi {
    const struct esp_spi_protocol *protocol;
    struct esp_adapter *adapter;
    struct gpio_desc *data_ready;
    struct sk_buff_head tx_q[MAX_PRIORITY_QUEUES];
    atomic_t tx_pending;
    bool tx_from_task, tx_paused;
    spinlock_t lock;
    int state;
    u32 reset_attempt;
    struct kthread_worker *worker;
    struct kthread_work work;
    struct workqueue_struct *tx_workqueue;
    struct work_struct tx_work;
};
struct esp_spi_duplex {
    struct esp_spi esp;
    atomic_t handshake_generation;
    u32 consumed_handshake_generation;
    atomic_t pack_state;
    u32 idle_slot_generation;
};

static bool softirq, accepting;
static struct esp_spi_duplex ctx;
static struct esp_spi_duplex *to_duplex(struct esp_spi *esp) { return (void *)esp; }
static struct esp_spi *esp_spi_from_adapter(struct esp_adapter *adapter)
{
    return adapter ? &ctx.esp : NULL;
}
static bool esp_spi_active(struct esp_spi *esp) { (void)esp; return accepting; }
static bool esp_spi_can_send(struct esp_spi *esp) { return accepting && esp->state == ESP_SPI_RUNNING; }
static bool in_serving_softirq(void) { return softirq; }
static bool skb_queue_empty(const struct sk_buff_head *q) { return !q->len; }
static void skb_queue_tail(struct sk_buff_head *q, struct sk_buff *skb) { (void)skb; q->len++; }
static void dev_kfree_skb_any(struct sk_buff *skb) { skb->freed = true; }
static int esp_tx_prepare(struct sk_buff *skb, unsigned int max) { (void)skb; (void)max; return 0; }
#define esp_tx_prepare_paged esp_tx_prepare
static bool esp_tx_session_allowed(struct esp_adapter *adapter) { return adapter->session; }
static u8 esp_tx_priority(u8 if_type)
{
    return if_type == ESP_INTERNAL_IF ? PRIO_Q_HIGH : if_type == ESP_HCI_IF ? PRIO_Q_MID : PRIO_Q_LOW;
}
static void esp_tx_pause_all(struct esp_adapter *adapter) { adapter->netdev_paused = true; }
static void esp_tx_resume_all(struct esp_adapter *adapter) { adapter->netdev_paused = false; }
static void esp_raw_tp_queue_pause(struct esp_adapter *adapter) { adapter->raw_paused = true; }
static void esp_raw_tp_queue_resume(struct esp_adapter *adapter) { adapter->raw_paused = false; }
static int gpiod_get_value(const struct gpio_desc *g)
{
    assert(!g->cansleep);
    return g->value;
}
static bool gpiod_cansleep(const struct gpio_desc *g) { return g->cansleep; }
static bool queue_work(struct workqueue_struct *wq, struct work_struct *work)
{
    assert(wq);
    work->queued++;
    return true;
}
static bool kthread_queue_work(struct kthread_worker *worker, struct kthread_work *work)
{
    assert(worker);
    work->queued++;
    return true;
}

/* @PRODUCTION@ */

static struct gpio_desc dr;
static struct kthread_worker worker;
static struct workqueue_struct tx_wq;
static struct esp_adapter adapter;
static const struct esp_spi_protocol duplex = {
    .max_frame = 1600, .copies_frames = true, .tx_queue_len = 100,
    .chip_ready = esp_spi_duplex_chip_ready,
};
/* It asks the chip itself for room. */
static const struct esp_spi_protocol half_duplex = { .max_frame = 1600, .tx_queue_len = 128 };

/* An idle link: the slave's slot is armed unless consumed. */
static void reset(bool slot_free)
{
    memset(&ctx, 0, sizeof(ctx));
    dr = (struct gpio_desc){ 0 };
    adapter = (struct esp_adapter){ .state.v = ESP_CONTEXT_READY, .session = true };
    ctx.esp.protocol = &duplex;
    ctx.esp.adapter = &adapter;
    ctx.esp.state = ESP_SPI_RUNNING;
    ctx.esp.data_ready = &dr;
    ctx.esp.worker = &worker;
    ctx.esp.tx_workqueue = &tx_wq;
    ctx.idle_slot_generation = 7;
    ctx.handshake_generation.v = -1; /* wraps on the next edge */
    ctx.consumed_handshake_generation = slot_free ? UINT32_MAX - 1 : UINT32_MAX;
    softirq = false;
    accepting = true;
}

static void test_handshake_edge(void)
{
    int q;

    reset(false);
    esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.handshake_generation.v == 0 && !ctx.esp.work.queued);

    reset(false); dr.value = 1; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.esp.work.queued == 1);
    reset(false); dr.value = -5; esp_spi_duplex_handshake(&ctx.esp); /* worker reports it */
    assert(ctx.esp.work.queued == 1);
    reset(false); dr.cansleep = true; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.esp.work.queued == 1);
    reset(false); ctx.pack_state.v = ESP_SPI_PACK_WANT; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.esp.work.queued == 1);
    reset(false); ctx.pack_state.v = ESP_SPI_PACK_ON; esp_spi_duplex_handshake(&ctx.esp);
    assert(!ctx.esp.work.queued);
    for (q = 0; q < MAX_PRIORITY_QUEUES; q++) {
        reset(false); ctx.esp.tx_q[q].len = 1; esp_spi_duplex_handshake(&ctx.esp);
        assert(ctx.esp.work.queued == 1);
    }
    reset(false); accepting = false; dr.value = 1; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.handshake_generation.v == 0 && !ctx.esp.work.queued);

    /* DATA_READY low at the edge: that slot is idle. */
    reset(false); esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.idle_slot_generation == 0);
    esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.idle_slot_generation == 1);
    /* Any other slot clears the mark, so an old one cannot match after a
     * wrap. */
    dr.value = 1; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.handshake_generation.v == 2 && ctx.idle_slot_generation != 2);
    reset(false); dr.value = 1; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.idle_slot_generation == UINT32_MAX);
    reset(false); dr.value = -5; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.idle_slot_generation == UINT32_MAX);
    reset(false); dr.cansleep = true; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.idle_slot_generation == UINT32_MAX);
    reset(false); accepting = false; esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.idle_slot_generation == 7);
}

static void test_tx_kick(void)
{
    /* Data from a task: at normal priority. */
    reset(true); ctx.esp.tx_q[PRIO_Q_LOW].len = 1; esp_spi_wake_tx(&ctx.esp, true);
    assert(ctx.esp.tx_work.queued == 1 && !ctx.esp.work.queued);
    /* With a command or HCI waiting: directly. */
    reset(true); ctx.esp.tx_q[PRIO_Q_HIGH].len = 1; esp_spi_wake_tx(&ctx.esp, true);
    assert(!ctx.esp.tx_work.queued && ctx.esp.work.queued == 1);
    reset(true); ctx.esp.tx_q[PRIO_Q_MID].len = 1; esp_spi_wake_tx(&ctx.esp, true);
    assert(!ctx.esp.tx_work.queued && ctx.esp.work.queued == 1);
    /* From softirq, or a command: directly. */
    reset(true); softirq = true; esp_spi_wake_tx(&ctx.esp, true);
    assert(!ctx.esp.tx_work.queued && ctx.esp.work.queued == 1);
    reset(true); esp_spi_wake_tx(&ctx.esp, false);
    assert(!ctx.esp.tx_work.queued && ctx.esp.work.queued == 1);
    /* No slot armed: the next HANDSHAKE edge starts the transaction. */
    reset(false); esp_spi_wake_tx(&ctx.esp, true); esp_spi_wake_tx(&ctx.esp, false);
    assert(!ctx.esp.tx_work.queued && !ctx.esp.work.queued);
    reset(true); accepting = false; esp_spi_wake_tx(&ctx.esp, true); esp_spi_wake_tx(&ctx.esp, false);
    assert(!ctx.esp.tx_work.queued && !ctx.esp.work.queued);
}

/* The next slot goes to the priority that its transaction needs. */
static void test_slot_priority(void)
{
    /* A task's data only: normal. */
    reset(false); ctx.esp.tx_q[PRIO_Q_LOW].len = 1; esp_spi_wake_tx(&ctx.esp, true);
    esp_spi_duplex_handshake(&ctx.esp);
    assert(ctx.esp.tx_work.queued == 1 && !ctx.esp.work.queued);
    /* Softirq was the last sender. */
    reset(false); ctx.esp.tx_q[PRIO_Q_LOW].len = 2; esp_spi_wake_tx(&ctx.esp, true);
    softirq = true; esp_spi_wake_tx(&ctx.esp, true);
    esp_spi_duplex_handshake(&ctx.esp);
    assert(!ctx.esp.tx_work.queued && ctx.esp.work.queued == 1);
    /* Receive, or a line that has to be read by sleeping. */
    reset(false); ctx.esp.tx_q[PRIO_Q_LOW].len = 1; esp_spi_wake_tx(&ctx.esp, true);
    dr.value = 1; esp_spi_duplex_handshake(&ctx.esp);
    assert(!ctx.esp.tx_work.queued && ctx.esp.work.queued == 1);
    reset(false); ctx.esp.tx_q[PRIO_Q_LOW].len = 1; esp_spi_wake_tx(&ctx.esp, true);
    dr.cansleep = true; esp_spi_duplex_handshake(&ctx.esp);
    assert(!ctx.esp.tx_work.queued && ctx.esp.work.queued == 1);
    /* Half duplex does not wait for an edge. */
    reset(false); ctx.esp.protocol = &half_duplex; ctx.esp.tx_q[PRIO_Q_LOW].len = 1;
    esp_spi_wake_tx(&ctx.esp, true);
    assert(ctx.esp.tx_work.queued == 1 && !ctx.esp.work.queued);
}

/* A frame queued around a HANDSHAKE edge always wakes the worker. */
static void test_no_lost_wakeup(void)
{
    int order, data;

    for (order = 0; order < 3; order++) {
        for (data = 0; data < 2; data++) {
            reset(false);
            if (order == 0)
                esp_spi_duplex_handshake(&ctx.esp);
            ctx.esp.tx_q[PRIO_Q_LOW].len = 1;
            if (order == 1)
                esp_spi_duplex_handshake(&ctx.esp);
            esp_spi_wake_tx(&ctx.esp, data);
            if (order == 2)
                esp_spi_duplex_handshake(&ctx.esp);
            assert(ctx.esp.work.queued + ctx.esp.tx_work.queued >= 1);
        }
    }
}

static int send(int if_type, int packet_type)
{
    struct esp_payload_header header = { .if_type = if_type, .packet_type = packet_type };
    struct sk_buff skb = { .data = (u8 *)&header };
    int ret = esp_spi_write(&adapter, &skb);

    assert(skb.freed == !!ret && !ctx.esp.lock);
    return ret;
}

/* Data waits at the limit. Nothing else is refused, as nobody would send it again. */
static void test_limit(const struct esp_spi_protocol *protocol)
{
    const int limit = protocol->tx_queue_len;
    int i;

    reset(false);
    ctx.esp.protocol = protocol;
    for (i = 1; i <= limit; i++) {
        assert(!adapter.netdev_paused && !adapter.raw_paused);
        assert(!send(ESP_STA_IF, PACKET_TYPE_DATA) && ctx.esp.tx_pending.v == i);
    }
    assert(adapter.netdev_paused && adapter.raw_paused);
    assert(send(ESP_AP_IF, PACKET_TYPE_DATA) == -EBUSY);
    assert(send(ESP_TEST_IF, PACKET_TYPE_DATA) == -EBUSY);
    assert(!send(ESP_STA_IF, PACKET_TYPE_COMMAND_REQUEST));
    assert(!send(ESP_INTERNAL_IF, PACKET_TYPE_COMMAND_REQUEST));
    assert(!send(ESP_HCI_IF, PACKET_TYPE_DATA));
    assert(ctx.esp.tx_pending.v == limit + 3 && ctx.esp.tx_q[PRIO_Q_HIGH].len == 1 &&
           ctx.esp.tx_q[PRIO_Q_MID].len == 1);
    /* On again when four fifths are gone, but not while the link is down. */
    ctx.esp.tx_pending.v = limit / 5;
    esp_spi_resume_tx(&ctx.esp);
    assert(adapter.netdev_paused);
    ctx.esp.tx_pending.v = limit / 5 - 1;
    accepting = false; esp_spi_resume_tx(&ctx.esp); accepting = true;
    assert(adapter.netdev_paused);
    esp_spi_resume_tx(&ctx.esp);
    assert(!adapter.netdev_paused && !adapter.raw_paused);
}

static void test_refused(void)
{
    reset(true); ctx.esp.state = ESP_SPI_BOOT;
    assert(send(ESP_STA_IF, PACKET_TYPE_DATA) == -ESHUTDOWN);
    reset(true); ctx.esp.reset_attempt = 1;
    assert(send(ESP_INTERNAL_IF, PACKET_TYPE_COMMAND_REQUEST) == -ESHUTDOWN);
    reset(true); adapter.state.v = ESP_CONTEXT_INIT;
    assert(send(ESP_STA_IF, PACKET_TYPE_DATA) == -ESHUTDOWN);
    reset(true); adapter.session = false;
    assert(send(ESP_HCI_IF, PACKET_TYPE_DATA) == -ESHUTDOWN);
    assert(!ctx.esp.tx_pending.v && !ctx.esp.work.queued && !adapter.netdev_paused);
}

int main(void)
{
    test_limit(&duplex);
    test_limit(&half_duplex);
    test_refused();
    test_handshake_edge();
    test_tx_kick();
    test_slot_priority();
    test_no_lost_wakeup();
    puts("SPI worker wakeups: PASS");
    return 0;
}
