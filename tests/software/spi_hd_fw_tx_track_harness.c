/* Firmware spi_hd_slave_api.c E2H TX tracking and Data Ready gating,
 * extracted by .gitlab/ci/software/run_spi_hd_logic.py and run against a
 * simulated host. The GPIO and SPI-HD register accessors are stubs; no
 * FreeRTOS, ISR dispatch or DMA timing is exercised.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GPIO_CS 1
#define GPIO_DATA_READY 2
#define SPI_HD_HW NULL
#define SPI_LL_INTR_RDDMA 8
#define IRAM_ATTR
#define BIT(n) (1UL << (n))

typedef struct {
    int unused;
} gpio_dev_t;

static gpio_dev_t GPIO;

static struct {
    bool cs_high;
    bool rddma_bit;
    bool dr_pin;
    bool intr_enabled;
    bool in_isr;
    unsigned int dr_rises_cs_low;
    unsigned int enables_in_isr;
    unsigned int isr_calls;
} sim;

static void dr_set(int pin, int level)
{
    assert(pin == GPIO_DATA_READY);
    if (level && !sim.dr_pin && !sim.cs_high)
        sim.dr_rises_cs_low++;
    sim.dr_pin = level != 0;
}

/* GPIO driver calls are in flash: the CS interrupt path must not make them
 * (it runs during flash writes). Only tasks do.
 */
static void gpio_set_level(int pin, int level)
{
    assert(!sim.in_isr);
    dr_set(pin, level);
}

static void gpio_intr_enable(int pin)
{
    assert(pin == GPIO_CS);
    if (sim.in_isr)
        sim.enables_in_isr++;
    sim.intr_enabled = true;
}

/* The inline GPIO LL, which the CS interrupt path uses. */
static int gpio_ll_get_level(gpio_dev_t *hw, int pin)
{
    assert(hw == &GPIO && pin == GPIO_CS);
    return sim.cs_high;
}

static void gpio_ll_set_level(gpio_dev_t *hw, int pin, int level)
{
    assert(hw == &GPIO);
    dr_set(pin, level);
}

static void gpio_ll_intr_disable(gpio_dev_t *hw, int pin)
{
    assert(hw == &GPIO && pin == GPIO_CS);
    sim.intr_enabled = false;
}

static void gpio_ll_clear_intr_status(gpio_dev_t *hw, unsigned long mask)
{
    assert(hw == &GPIO && mask == BIT(GPIO_CS));
}

static bool spi_ll_get_intr(void *hw, int intr)
{
    (void)hw;
    assert(intr == SPI_LL_INTR_RDDMA);
    return sim.rddma_bit;
}

/* GENERATED_SPIHD_FW_TYPES */

static spi_hd_tx_track_t s_tx_track;
static bool s_data_ready_level;
static bool s_cs_watch;
static bool s_data_ready_gated;
static bool s_data_ready_stopped;

/* GENERATED_SPIHD_FW_FUNCTIONS */

/* Firmware-side steps, mirroring the production callers. */
static void fw_reset(void)
{
    memset(&sim, 0, sizeof(sim));
    sim.cs_high = true;
    s_tx_track = (spi_hd_tx_track_t){ 0 };
    s_data_ready_level = false;
    s_cs_watch = false;
    s_data_ready_gated = true;
    s_data_ready_stopped = false;
}

static void fw_begin(void)
{
    sim.rddma_bit = false;
    spi_hd_tx_track_start(&s_tx_track);
    spi_hd_data_ready_apply_locked();
}

static void fw_publish(void)
{
    s_tx_track.published = true;
    spi_hd_data_ready_apply_locked();
}

static void fw_eof(void)
{
    s_tx_track.dma_done = true;
}

static bool fw_poll(void)
{
    spi_hd_tx_poll_locked();
    return spi_hd_tx_track_done(&s_tx_track);
}

static void fw_release(void)
{
    assert(spi_hd_tx_track_done(&s_tx_track));
    s_tx_track.active = false;
}

static void fw_stop(void)
{
    s_data_ready_stopped = true;
    s_tx_track.active = false;
    gpio_set_level(GPIO_DATA_READY, 0);
    s_data_ready_level = false;
    spi_hd_data_ready_apply_locked();
}

static void isr(void)
{
    sim.isr_calls++;
    sim.in_isr = true;
    spi_hd_tx_poll_locked();
    sim.in_isr = false;
}

/* Host-side transactions. The RDDMA-done bit is set either when the
 * command arrives or when the transfer ends; both must work.
 */
enum { BIT_AT_START, BIT_AT_END };

static void host_cs_low(void)
{
    sim.cs_high = false;
}

static void host_cs_high(bool deliver_irq)
{
    sim.cs_high = true;
    if (deliver_irq && sim.intr_enabled)
        isr();
}

static void host_rddma(int bit_when, bool deliver_irq)
{
    host_cs_low();
    if (bit_when == BIT_AT_START)
        sim.rddma_bit = true;
    /* The firmware may look while the read is still running. */
    assert(!fw_poll());
    if (bit_when == BIT_AT_END)
        sim.rddma_bit = true;
    host_cs_high(deliver_irq);
}

static void host_other(bool deliver_irq)
{
    host_cs_low();
    host_cs_high(deliver_irq);
}

static void check_invariants(void)
{
    bool want = s_data_ready_gated && !s_data_ready_stopped &&
                spi_hd_tx_track_unread(&s_tx_track);

    assert(sim.dr_rises_cs_low == 0);
    assert(sim.enables_in_isr == 0);
    assert(s_cs_watch == want);
    assert(sim.intr_enabled == s_cs_watch);
    assert(sim.dr_pin == s_data_ready_level);
    if (!want)
        assert(!sim.dr_pin);
    if (spi_hd_tx_track_done(&s_tx_track))
        assert(!sim.dr_pin);
}

static void test_pure_predicates(void)
{
    spi_hd_tx_track_t t = { 0 };

    assert(!spi_hd_data_ready_next(false, true, true));
    assert(!spi_hd_data_ready_next(true, false, false));
    assert(spi_hd_data_ready_next(true, false, true));
    assert(spi_hd_data_ready_next(true, true, false));

    spi_hd_tx_track_start(&t);
    /* A set bit before publication is not a read of this descriptor. */
    assert(!spi_hd_tx_track_sample(&t, true, true));
    assert(!spi_hd_tx_track_unread(&t));
    t.published = true;
    assert(spi_hd_tx_track_unread(&t));
    /* CS low: the RDDMA that set the bit may still be running. */
    assert(!spi_hd_tx_track_sample(&t, true, false));
    assert(!spi_hd_tx_track_sample(&t, false, true));
    assert(spi_hd_tx_track_sample(&t, true, true));
    assert(!spi_hd_tx_track_unread(&t));
    /* Read but DMA not yet complete: the slot is not free. */
    assert(!spi_hd_tx_track_done(&t));
    t.dma_done = true;
    assert(spi_hd_tx_track_done(&t));
    t.active = false;
    assert(!spi_hd_tx_track_done(&t));
}

/* A 16-byte event: its EOF arrives before publication and before any read. */
static void test_early_eof_short_event(int bit_when)
{
    fw_reset();
    fw_begin();
    fw_eof();
    assert(!fw_poll());
    assert(!sim.dr_pin);            /* nothing published: do not announce */
    check_invariants();
    fw_publish();
    assert(sim.dr_pin);
    check_invariants();
    assert(!fw_poll());             /* stale wakeups do not release */
    host_rddma(bit_when, true);
    check_invariants();
    assert(fw_poll());
    assert(!sim.dr_pin && !sim.intr_enabled);
    fw_release();
    check_invariants();
}

/* Published while the host holds CS low for a WRDMA: raise only at CS high. */
static void test_publish_during_host_transaction(void)
{
    fw_reset();
    fw_begin();
    host_cs_low();
    fw_publish();
    assert(!sim.dr_pin && sim.intr_enabled);
    host_cs_high(true);
    assert(sim.dr_pin);
    check_invariants();
    host_other(true);               /* H2E traffic is not a read */
    assert(sim.dr_pin);
    assert(!fw_poll());
    host_rddma(BIT_AT_START, true);
    fw_eof();
    assert(fw_poll());
    fw_release();
    check_invariants();
}

/* The CS interrupt is lost: the poll timeout still completes the wait. */
static void test_missed_interrupts(void)
{
    fw_reset();
    fw_begin();
    host_cs_low();
    fw_publish();
    host_cs_high(false);            /* deferred raise lost */
    assert(!sim.dr_pin);
    assert(!fw_poll());             /* poll completes the raise */
    assert(sim.dr_pin);
    host_rddma(BIT_AT_END, false);  /* read-end interrupt lost */
    fw_eof();
    assert(sim.dr_pin);
    assert(fw_poll());
    assert(!sim.dr_pin);
    fw_release();
    check_invariants();
}

/* A large descriptor: EOF arrives while the host is still reading it. */
static void test_eof_during_read(void)
{
    fw_reset();
    fw_begin();
    fw_publish();
    host_cs_low();
    sim.rddma_bit = true;           /* command received, data still moving */
    fw_eof();
    assert(!fw_poll());
    assert(sim.dr_pin);             /* no deassert pulse at EOF */
    host_cs_high(true);
    assert(fw_poll());
    fw_release();
    check_invariants();
}

/* The host never reads: the slot is never freed and Data Ready stays up. */
static void test_host_never_reads(void)
{
    fw_reset();
    fw_begin();
    fw_publish();
    fw_eof();
    for (int i = 0; i < 100; i++) {
        host_other(true);
        assert(!fw_poll());
        assert(sim.dr_pin);
        check_invariants();
    }
}

/* Shutdown during a wait drops the descriptor and keeps Data Ready low. */
static void test_stop_during_wait(void)
{
    fw_reset();
    fw_begin();
    fw_publish();
    fw_eof();
    assert(sim.dr_pin);
    fw_stop();
    check_invariants();
    assert(!sim.dr_pin && !sim.intr_enabled);
    assert(!s_tx_track.active);
    host_rddma(BIT_AT_START, true);
    assert(!fw_poll());
    assert(!sim.dr_pin);
    /* A late publication cannot raise it again after stopping. */
    s_tx_track.active = true;
    fw_publish();
    assert(!sim.dr_pin && !sim.intr_enabled);
}

/* Repeated init/teardown: an ungated or stopped gate never drives high. */
static void test_reinit_cycles(void)
{
    for (int cycle = 0; cycle < 5; cycle++) {
        fw_reset();
        s_data_ready_gated = false;
        s_data_ready_stopped = true;
        fw_begin();
        fw_publish();
        assert(!sim.dr_pin && !sim.intr_enabled);
        s_data_ready_gated = true;
        s_data_ready_stopped = false;
        s_tx_track.active = false;
        spi_hd_data_ready_apply_locked();
        test_early_eof_short_event(cycle & 1 ? BIT_AT_END : BIT_AT_START);
        fw_stop();
        check_invariants();
    }
}

/* Random interleavings of host transactions, lost interrupts and firmware
 * steps. The slot is freed only after a read that started after publication
 * and ended with CS high.
 */
static void test_random_interleavings(void)
{
    srand(12345);
    for (int run = 0; run < 2000; run++) {
        bool read_after_publish = false;

        fw_reset();
        fw_begin();
        for (int step = 0; step < 60; step++) {
            int op = rand() % 7;
            bool irq = rand() % 4 != 0;

            switch (op) {
            case 0:
                if (!s_tx_track.published) {
                    if (rand() % 2)
                        host_cs_low();
                    fw_publish();
                    if (!sim.cs_high)
                        host_cs_high(irq);
                }
                break;
            case 1:
                fw_eof();
                break;
            case 2:
                /* The host reads only what TX_BUF_LEN announces. */
                if (s_tx_track.published && !s_tx_track.host_read) {
                    host_rddma(rand() % 2 ? BIT_AT_START : BIT_AT_END, irq);
                    read_after_publish = true;
                }
                break;
            case 3:
            case 4:
                host_other(irq);
                break;
            case 5:
                fw_poll();
                break;
            default:
                if (spi_hd_tx_track_done(&s_tx_track)) {
                    assert(read_after_publish);
                    fw_release();
                    fw_begin();
                    read_after_publish = false;
                }
                break;
            }
            if (spi_hd_tx_track_done(&s_tx_track))
                assert(read_after_publish && s_tx_track.dma_done);
            if (sim.cs_high)
                check_invariants();
            /* Liveness: with CS high and data unread, after a poll the host
             * sees Data Ready.
             */
            if (sim.cs_high && spi_hd_tx_track_unread(&s_tx_track)) {
                fw_poll();
                if (spi_hd_tx_track_unread(&s_tx_track))
                    assert(sim.dr_pin);
            }
        }
    }
}

int main(void)
{
    test_pure_predicates();
    test_early_eof_short_event(BIT_AT_START);
    test_early_eof_short_event(BIT_AT_END);
    test_publish_during_host_transaction();
    test_missed_interrupts();
    test_eof_during_read();
    test_host_never_reads();
    test_stop_during_wait();
    test_reinit_cycles();
    test_random_interleavings();
    printf("spi-hd firmware TX tracking: all tests passed (isr calls %u)\n",
           sim.isr_calls);
    return 0;
}
