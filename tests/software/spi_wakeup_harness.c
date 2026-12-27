/* When the host SPI driver wakes its worker: the production functions,
 * inserted from host/spi/esp_spi_duplex.c, against stub queues, GPIOs and work. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef struct { int v; } atomic_t;
typedef int irqreturn_t;
#define IRQ_HANDLED 1
#define READ_ONCE(v) (v)
#define WRITE_ONCE(v, x) ((v) = (x))
#define smp_mb() do { } while (0)
#define smp_mb__after_atomic() do { } while (0)
#define atomic_read(a) ((a)->v)
#define atomic_inc(a) ((a)->v = (int)((unsigned int)(a)->v + 1U))
#define atomic_inc_return(a) atomic_inc(a)

enum { PRIO_Q_HIGH, PRIO_Q_MID, PRIO_Q_LOW, MAX_PRIORITY_QUEUES };
enum { ESP_SPI_PACK_OFF, ESP_SPI_PACK_WANT, ESP_SPI_PACK_ON };

struct sk_buff_head { unsigned int len; };
struct gpio_desc { int value; bool cansleep; };
struct work_struct { unsigned int queued; };
struct workqueue_struct { int unused; };
struct kthread_work { unsigned int queued; };
struct kthread_worker { int unused; };
struct spi_device { void *drvdata; };
struct esp_spi_context {
    atomic_t handshake_generation;
    u32 consumed_handshake_generation;
    atomic_t pack_state;
    struct sk_buff_head tx_q[MAX_PRIORITY_QUEUES];
    struct gpio_desc *data_ready_gpio;
    struct kthread_worker *spi_worker;
    struct workqueue_struct *tx_workqueue;
    struct kthread_work spi_work;
    struct work_struct tx_work;
    bool tx_from_task;
    u32 idle_slot_generation;
};

static bool softirq, accepting;
static bool in_serving_softirq(void) { return softirq; }
static bool skb_queue_empty(const struct sk_buff_head *q) { return !q->len; }
static int gpiod_get_value(const struct gpio_desc *g)
{
    assert(!g->cansleep);
    return g->value;
}
static bool gpiod_cansleep(const struct gpio_desc *g) { return g->cansleep; }
static void *spi_get_drvdata(struct spi_device *spi) { return spi->drvdata; }
static bool spi_accepting_work(struct esp_spi_context *c) { return c && accepting; }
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
static struct esp_spi_context ctx;
static struct spi_device spi = { .drvdata = &ctx };

/* An idle link: the slave's slot is armed unless consumed. */
static void reset(bool slot_free)
{
    memset(&ctx, 0, sizeof(ctx));
    dr = (struct gpio_desc){ 0 };
    ctx.data_ready_gpio = &dr;
    ctx.spi_worker = &worker;
    ctx.idle_slot_generation = 7;
    ctx.tx_workqueue = &tx_wq;
    ctx.handshake_generation.v = -1; /* wraps on the next edge */
    ctx.consumed_handshake_generation = slot_free ? UINT32_MAX - 1 : UINT32_MAX;
    softirq = false;
    accepting = true;
}

static void test_handshake_edge(void)
{
    int q;

    reset(false);
    assert(spi_interrupt_handler(0, &spi) == IRQ_HANDLED);
    assert(ctx.handshake_generation.v == 0 && !ctx.spi_work.queued);

    reset(false); dr.value = 1; spi_interrupt_handler(0, &spi);
    assert(ctx.spi_work.queued == 1);
    reset(false); dr.value = -5; spi_interrupt_handler(0, &spi); /* worker reports it */
    assert(ctx.spi_work.queued == 1);
    reset(false); dr.cansleep = true; spi_interrupt_handler(0, &spi);
    assert(ctx.spi_work.queued == 1);
    reset(false); ctx.pack_state.v = ESP_SPI_PACK_WANT; spi_interrupt_handler(0, &spi);
    assert(ctx.spi_work.queued == 1);
    reset(false); ctx.pack_state.v = ESP_SPI_PACK_ON; spi_interrupt_handler(0, &spi);
    assert(!ctx.spi_work.queued);
    for (q = 0; q < MAX_PRIORITY_QUEUES; q++) {
        reset(false); ctx.tx_q[q].len = 1; spi_interrupt_handler(0, &spi);
        assert(ctx.spi_work.queued == 1);
    }
    reset(false); accepting = false; dr.value = 1; spi_interrupt_handler(0, &spi);
    assert(ctx.handshake_generation.v == 0 && !ctx.spi_work.queued);
    spi.drvdata = NULL; spi_interrupt_handler(0, &spi); spi.drvdata = &ctx;

    /* DATA_READY low at the edge: that slot is idle. */
    reset(false); spi_interrupt_handler(0, &spi);
    assert(ctx.idle_slot_generation == 0);
    spi_interrupt_handler(0, &spi);
    assert(ctx.idle_slot_generation == 1);
    /* Any other slot clears the mark, so an old one cannot match after a
     * wrap. */
    dr.value = 1; spi_interrupt_handler(0, &spi);
    assert(ctx.handshake_generation.v == 2 && ctx.idle_slot_generation != 2);
    reset(false); dr.value = 1; spi_interrupt_handler(0, &spi);
    assert(ctx.idle_slot_generation == UINT32_MAX);
    reset(false); dr.value = -5; spi_interrupt_handler(0, &spi);
    assert(ctx.idle_slot_generation == UINT32_MAX);
    reset(false); dr.cansleep = true; spi_interrupt_handler(0, &spi);
    assert(ctx.idle_slot_generation == UINT32_MAX);
    reset(false); accepting = false; spi_interrupt_handler(0, &spi);
    assert(ctx.idle_slot_generation == 7);
}

static void test_tx_kick(void)
{
    /* Data from a task: at normal priority. */
    reset(true); ctx.tx_q[PRIO_Q_LOW].len = 1; esp_spi_kick_tx(&ctx, true);
    assert(ctx.tx_work.queued == 1 && !ctx.spi_work.queued);
    /* Until packing is set up, or with a command or HCI waiting: directly. */
    reset(true); ctx.pack_state.v = ESP_SPI_PACK_WANT; esp_spi_kick_tx(&ctx, true);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
    reset(true); ctx.tx_q[PRIO_Q_HIGH].len = 1; esp_spi_kick_tx(&ctx, true);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
    reset(true); ctx.tx_q[PRIO_Q_MID].len = 1; esp_spi_kick_tx(&ctx, true);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
    /* From softirq, or a command: directly. */
    reset(true); softirq = true; esp_spi_kick_tx(&ctx, true);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
    reset(true); esp_spi_kick_tx(&ctx, false);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
    /* No slot armed: the next HANDSHAKE edge starts the transaction. */
    reset(false); esp_spi_kick_tx(&ctx, true); esp_spi_kick_tx(&ctx, false);
    assert(!ctx.tx_work.queued && !ctx.spi_work.queued);
    reset(true); accepting = false; esp_spi_kick_tx(&ctx, true); esp_spi_kick_tx(&ctx, false);
    assert(!ctx.tx_work.queued && !ctx.spi_work.queued);
}

/* The next slot goes to the priority that its transaction needs. */
static void test_slot_priority(void)
{
    /* A task's data only: normal. */
    reset(false); ctx.tx_q[PRIO_Q_LOW].len = 1; esp_spi_kick_tx(&ctx, true);
    spi_interrupt_handler(0, &spi);
    assert(ctx.tx_work.queued == 1 && !ctx.spi_work.queued);
    /* Softirq was the last sender. */
    reset(false); ctx.tx_q[PRIO_Q_LOW].len = 2; esp_spi_kick_tx(&ctx, true);
    softirq = true; esp_spi_kick_tx(&ctx, true);
    spi_interrupt_handler(0, &spi);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
    /* Receive, or a line that has to be read by sleeping. */
    reset(false); ctx.tx_q[PRIO_Q_LOW].len = 1; esp_spi_kick_tx(&ctx, true);
    dr.value = 1; spi_interrupt_handler(0, &spi);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
    reset(false); ctx.tx_q[PRIO_Q_LOW].len = 1; esp_spi_kick_tx(&ctx, true);
    dr.cansleep = true; spi_interrupt_handler(0, &spi);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
    /* Without the second queue everything goes to the worker. */
    reset(false); ctx.tx_workqueue = NULL; ctx.tx_q[PRIO_Q_LOW].len = 1;
    esp_spi_kick_tx(&ctx, true); spi_interrupt_handler(0, &spi);
    assert(!ctx.tx_work.queued && ctx.spi_work.queued == 1);
}

/* A frame queued around a HANDSHAKE edge always wakes the worker. */
static void test_no_lost_wakeup(void)
{
    int order, data;

    for (order = 0; order < 3; order++) {
        for (data = 0; data < 2; data++) {
            reset(false);
            if (order == 0)
                spi_interrupt_handler(0, &spi);
            ctx.tx_q[PRIO_Q_LOW].len = 1;
            if (order == 1)
                spi_interrupt_handler(0, &spi);
            esp_spi_kick_tx(&ctx, data);
            if (order == 2)
                spi_interrupt_handler(0, &spi);
            assert(ctx.spi_work.queued + ctx.tx_work.queued >= 1);
        }
    }
}

int main(void)
{
    test_handshake_edge();
    test_tx_kick();
    test_slot_priority();
    test_no_lost_wakeup();
    puts("SPI worker wakeups: PASS");
    return 0;
}
