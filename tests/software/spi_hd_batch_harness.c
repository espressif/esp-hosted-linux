/* Actual esp_spi_half_duplex.c pure ACK/batching functions injected by generator.
 * Logical fastpath/ACK and cancellation policy; no DMA, QIO bus, IRQ or
 * concurrent recovery tested.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include "adapter.h"
#include "esp_host_wire_bounds.h"
#include "esp_spi_hd_wire.h"
typedef uint8_t u8;
typedef uint16_t u16;
#define esp_wire_le16_to_cpu(v) (v)
#define ESP_SPI_FRAME_BYTES 1600U
typedef uint32_t u32;
#define READ_ONCE(v) (v)

enum esp_spi_state {
    ESP_SPI_STOPPED, ESP_SPI_STARTING, ESP_SPI_BOOT, ESP_SPI_RUNNING,
    ESP_SPI_QUIESCED, ESP_SPI_RECOVERING,
};
/* Symbolic mock flags: no kernel lifecycle or concurrency is simulated. */
enum { ESP_FW_RESET_EXPECTED, ESP_TRANSPORT_REMOVING, ESP_DRIVER_UNLOADING };
struct mock_adapter { unsigned long state_flags; };
static bool test_bit(unsigned int bit, const unsigned long *flags)
{
    return !!(*flags & (1UL << bit));
}
struct esp_spi {
    struct mock_adapter *adapter;
    enum esp_spi_state state;
    u32 reset_attempt;
};
struct esp_spi_half_duplex {
    struct esp_spi esp;
    bool append_dma;
    u32 rx_limit;
    bool tx_inflight, rx_inflight;
};
static struct esp_spi_half_duplex spi_hd;

/* GENERATED_SPIDH_FUNCTIONS */

static void reset_config(void)
{
    spi_hd.append_dma = false;
    spi_hd.rx_limit = 1600;
}

static void test_ack_required_fail_closed(void)
{
    reset_config();
    assert(spihd_rx_ack_required(&spi_hd, 0, 1));
    spi_hd.append_dma = true;
    assert(!spihd_rx_ack_required(&spi_hd, 0, 1));
    assert(!spihd_rx_ack_required(&spi_hd, 0, spi_hd.rx_limit));
    assert(spihd_rx_ack_required(&spi_hd, 0, 0));
    assert(spihd_rx_ack_required(&spi_hd, 0, spi_hd.rx_limit + 1));
    assert(spihd_rx_ack_required(&spi_hd, 1, 1));
    spi_hd.append_dma = false;
    assert(spihd_rx_ack_required(&spi_hd, 0, 1));
}

static void test_independent_peer_limits(void)
{
    struct esp_spi_half_duplex first = { .append_dma = true, .rx_limit = 1600 };
    struct esp_spi_half_duplex second = { .append_dma = false, .rx_limit = 3200 };

    assert(!spihd_rx_ack_required(&first, 0, 1600));
    assert(spihd_rx_ack_required(&first, 0, 1601));
    assert(spihd_rx_ack_required(&second, 0, 1600));
    second.append_dma = true;
    assert(!spihd_rx_ack_required(&second, 0, 3200));
    assert(spihd_rx_ack_required(&first, 0, 3200));
}

static void test_aligned_frame_spans(void)
{
    u8 data[2 * SPIHD_WIRE_SPAN(sizeof(struct esp_payload_header) + 1)] = {0};
    struct esp_payload_header *first = (void *)data;
    size_t len = sizeof(*first) + 1;
    size_t span = SPIHD_WIRE_SPAN(len);
    struct esp_payload_header *second = (void *)(data + span);
    u32 frames = 0;
    unsigned int n;

    for (n = 1; n <= ESP_SPI_FRAME_BYTES; n++) {
        unsigned int padded = SPIHD_WIRE_SPAN(n);
        assert(padded >= n && padded - n < 4 && !(padded & 3));
    }
    first->if_type = ESP_STA_IF;
    first->offset = sizeof(*first);
    first->len = 1;
    second->if_type = ESP_STA_IF;
    second->offset = sizeof(*second);
    second->len = 1;
    assert(spihd_validate_rx_batch(data, 2 * span, &frames) == 0);
    assert(frames == 2);
    assert(spihd_validate_rx_batch(data, len, &frames) == -EPROTO);
    data[len] = 1;
    assert(spihd_validate_rx_batch(data, 2 * span, &frames) == -EPROTO);
    data[len] = 0;
    assert(spihd_validate_rx_batch(data, 2 * span - 1, &frames) == -EPROTO);
}

static void test_credit_delta(void)
{
    u32 consumed, window, delta;

    for (consumed = 0; consumed < 256; consumed++)
        for (window = 1; window <= SPIHD_MAX_RX_CREDIT_WINDOW; window++)
            for (delta = 0; delta < 256; delta++)
                assert(spihd_credit_delta(consumed + delta, consumed,
                                          window) ==
                       (delta && delta <= window ? delta : 0));
    assert(spihd_credit_delta(0, UINT32_MAX, 4) == 1);
    assert(spihd_credit_delta(0xfffffffeU, 0xffffffffU, 4) == 0);
    assert(spihd_credit_delta(0x101U, 0U, 4) == 0);
    assert(spihd_credit_delta(0U, 0x100U, 4) == 0);
    assert(spihd_credit_delta(0x100U, 0xffU, 4) == 1);
    assert(spihd_credit_delta(0x1ffU, 0xffU, 4) == 0);
    assert(spihd_credit_delta(0, 0x80000001U, 4) == 0);
    assert(spihd_credit_delta(0x80000001U, 0x80000001U, 4) == 0);
}

static void test_cancellation_policy(void)
{
    struct mock_adapter adapter = {0};
    struct esp_spi_half_duplex ctx = { .esp.adapter = &adapter };
    unsigned int cancelled, attempt, state, flags, inflight;
    for (cancelled = 0; cancelled < 2; cancelled++)
        for (attempt = 0; attempt < 2; attempt++)
            for (state = ESP_SPI_STOPPED; state <= ESP_SPI_RECOVERING; state++)
                for (flags = 0; flags < 8; flags++)
                    for (inflight = 0; inflight < 4; inflight++) {
                        bool expected = false;
                        ctx.esp.reset_attempt = attempt;
                        ctx.esp.state = state;
                        adapter.state_flags = flags;
                        ctx.tx_inflight = !!(inflight & 1);
                        ctx.rx_inflight = !!(inflight & 2);
                        if (cancelled) {
                            if (attempt || state == ESP_SPI_STOPPED || (flags & 3))
                                expected = true;
                            else if ((flags & 4) && !inflight)
                                expected = true;
                        }
                        assert(spihd_cancel_is_expected(&ctx, cancelled) == expected);
                    }
}

int main(void)
{
    test_cancellation_policy();
    test_credit_delta();
    test_aligned_frame_spans();
    test_ack_required_fail_closed();
    test_independent_peer_limits();
    puts("PASS: production SPI-HD credits, frames and ACK gating");
    return 0;
}
