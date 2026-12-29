// SPDX-License-Identifier: GPL-2.0-only
/* Native tests of extracted production definitions, not kernel concurrency. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stddef.h>
#include "adapter.h"

typedef uint8_t u8;
typedef uint16_t u16, __le16;
typedef uint32_t u32, __le32;
typedef uint64_t u64, __le64;

#define BIT(n) (1UL << (n))
#define READ_ONCE(x) (x)
#define smp_load_acquire(p) (*(p))
#define atomic_read(p) (*(p))
#define __aligned(n) __attribute__((aligned(n)))
#define esp_adapter_err(...) ((void)0)
#define esp_adapter_warn(...) ((void)0)

static bool test_bit(unsigned int bit, const unsigned long *flags)
{
    return (*flags & BIT(bit)) != 0;
}

static u64 decode_le(const void *value, size_t len)
{
    const u8 *p = value;
    u64 result = 0;

    for (size_t i = 0; i < len; i++)
        result |= (u64)p[i] << (8 * i);
    return result;
}
#define le16_to_cpu(v) ((u16)decode_le(&(v), sizeof(v)))
#define le32_to_cpu(v) ((u32)decode_le(&(v), sizeof(v)))
#define le64_to_cpu(v) decode_le(&(v), sizeof(v))

static bool is_valid_ether_addr(const u8 *mac)
{
    static const u8 zero[MAC_ADDR_LEN];
    /* Linux Ethernet helpers require at least 16-bit alignment. */
    assert((uintptr_t)mac % 2 == 0);
    return !(mac[0] & 1) && memcmp(mac, zero, sizeof(zero)) != 0;
}

struct esp_if_ops {
    const char *name;
    u32 wlan_cap, tx_aggregate_max, tx_aggregate_align;
};
struct esp_cmd_pool { bool orphaned; };
struct command_node { struct esp_cmd_pool *pool; u32 generation; };
struct esp_adapter {
    struct esp_cmd_pool *cmd_pool;
    int cmd_incarnation;
    void *if_context;
    const struct esp_if_ops *if_ops;
    u8 if_type;
    int state, fw_publication;
    unsigned long state_flags;
};

/* Simulate bus-device identities for the actual SPI driver.
 * These callbacks are test doubles; real hardware/IRQ lifetime is not modeled. */
typedef uintptr_t kernel_ulong_t;
struct device { const char *compatible; };
struct spi_device_id { const char *name; kernel_ulong_t driver_data; };
struct of_device_id { const char *compatible; const void *data; };
struct spi_device {
    struct device dev;
    const struct spi_device_id *id;
    unsigned int engine, probes, removes;
    bool fail_probe;
};
static const struct of_device_id *of_match_device(
    const struct of_device_id *ids, const struct device *dev)
{
    if (!dev->compatible)
        return NULL;
    for (; ids->compatible; ids++)
        if (!strcmp(ids->compatible, dev->compatible))
            return ids;
    return NULL;
}
static const struct spi_device_id *spi_get_device_id(struct spi_device *spi)
{
    return spi->id;
}
static int probe_engine(struct spi_device *spi, unsigned int engine)
{
    assert(!spi->engine);
    if (spi->fail_probe)
        return -ENOMEM;
    spi->engine = engine;
    spi->probes++;
    return 0;
}
static void remove_engine(struct spi_device *spi, unsigned int engine)
{
    assert(spi->engine == engine);
    spi->engine = 0;
    spi->removes++;
}
struct esp_spi_protocol { unsigned int engine; };
static const struct esp_spi_protocol esp_spi_duplex_protocol = {1};
static const struct esp_spi_protocol esp_spi_half_duplex_protocol = {2};
static unsigned int requested_mhz;
static int esp_spi_common_probe(struct spi_device *spi,
                                const struct esp_spi_protocol *protocol, unsigned int mhz)
{
    requested_mhz = mhz;
    return probe_engine(spi, protocol->engine);
}
static void esp_spi_common_remove(struct spi_device *spi)
{
    assert(spi->engine == 1 || spi->engine == 2);
    remove_engine(spi, spi->engine);
}
static int esp_spi_card_probe(struct spi_device *spi) { return probe_engine(spi, 3); }
static void esp_spi_card_remove(struct spi_device *spi) { remove_engine(spi, 3); }
#define module_param(...)
#define MODULE_PARM_DESC(...)
#define MODULE_DEVICE_TABLE(...)

#include "multi_adapter_extracted.h"

static void test_arbitrary_mixed_bindings(void)
{
    /* 16 devices per class, 96 simultaneous logical bindings.
     * This is a stress sample, not an implementation limit. */
    enum { CLASSES = 6, COPIES = 16, TOTAL = CLASSES * COPIES };
    const struct esp_if_ops ops[] = {
        {.name = "fd"}, {.name = "hd"}, {.name = "sdio"}, {.name = "usb"}
    };
    const unsigned int op_index[] = {0, 1, 1, 1, 2, 3};
    const u8 type[] = {2, 2, 2, 2, 1, 3};
    struct esp_adapter adapters[TOTAL] = {0};
    struct spi_device devices[TOTAL] = {0};
    unsigned int contexts[TOTAL] = {0};
    bool alive[TOTAL] = {0};

    /* Interleave classes instead of registering them in transport blocks. */
    for (unsigned int i = 0; i < TOTAL; i++) {
        unsigned int c = i % CLASSES;
        adapters[i].if_context = &contexts[i];
        adapters[i].if_ops = &ops[op_index[c]];
        adapters[i].if_type = type[c];
        adapters[i].state = ESP_CONTEXT_READY;
        adapters[i].state_flags = BIT(ESP_INIT_DONE);
        alive[i] = true;
        if (c < 4) {
            struct spi_device *spi = &devices[i];
            /* Alternate DT match and SPI ID fallback for each class. */
            spi->id = &esp_spi_ids[c % 3];
            if ((i / CLASSES) % 2 == 0)
                spi->dev.compatible = esp_spi_of_match[c % 3].compatible;
            assert(esp_spi_probe(spi) == 0);
            assert(spi->engine == c % 3 + 1);
        }
    }
    /* A failed extra probe must not affect already bound peers. */
    struct spi_device bad = {.id = &esp_spi_ids[1], .fail_probe = true};
    assert(esp_spi_probe(&bad) == -ENOMEM);
    struct spi_device unknown = {0};
    assert(esp_spi_probe(&unknown) == -ENODEV);

    for (unsigned int i = 0; i < TOTAL; i++) {
        for (unsigned int j = 0; j < TOTAL; j++)
            assert(esp_transport_recovery_bound(&adapters[i], &contexts[j],
                adapters[j].if_type, adapters[j].if_ops) == (i == j));
        assert(esp_data_session_ready(&adapters[i]));
    }

    /* Remove/reprobe one adapter at a time in a different order.
     * All surviving bindings must remain independently admissible. */
    for (unsigned int i = 0; i < TOTAL; i += 5) {
        unsigned int c = i % CLASSES;
        adapters[i].state_flags |= BIT(ESP_TRANSPORT_REMOVING);
        if (c < 4)
            esp_spi_remove(&devices[i]);
        adapters[i].if_context = NULL;
        alive[i] = false;
        for (unsigned int j = 0; j < TOTAL; j++) {
            assert(esp_transport_recovery_bound(&adapters[j], &contexts[j],
                adapters[j].if_type, adapters[j].if_ops) == alive[j]);
            if (alive[j] && j % CLASSES < 4)
                assert(devices[j].engine == j % CLASSES % 3 + 1);
        }
    }
    for (unsigned int i = 0; i < TOTAL; i += 5) {
        adapters[i].if_context = &contexts[i];
        adapters[i].state_flags = BIT(ESP_INIT_DONE);
        if (i % CLASSES < 4)
            assert(esp_spi_probe(&devices[i]) == 0);
        alive[i] = true;
    }
    for (unsigned int i = 0; i < TOTAL; i++) {
        assert(esp_transport_recovery_bound(&adapters[i], &contexts[i],
            adapters[i].if_type, adapters[i].if_ops));
        if (i % CLASSES < 4) {
            esp_spi_remove(&devices[i]);
            assert(devices[i].probes == devices[i].removes);
        }
    }
}

/* The bus's own clock parameter goes before the one for all of them. */
static void test_spi_clock_parameters(void)
{
    struct spi_device duplex = {.id = &esp_spi_ids[0]}, half = {.id = &esp_spi_ids[1]};

    default_clockspeed = 12;
    assert(!esp_spi_probe(&duplex) && requested_mhz == 12);
    assert(!esp_spi_probe(&half) && requested_mhz == 12);
    esp_spi_remove(&duplex);
    esp_spi_remove(&half);
    spi_clockspeed = 30;
    spi_hd_clockspeed = 40;
    assert(!esp_spi_probe(&duplex) && requested_mhz == 30);
    assert(!esp_spi_probe(&half) && requested_mhz == 40);
    esp_spi_remove(&duplex);
    esp_spi_remove(&half);
}

static void test_context(void)
{
    struct esp_if_ops spi = {0}, qspi = {0};
    int first, second;
    struct esp_adapter a = {.if_context = &first, .if_ops = &spi, .if_type = 2};
    struct esp_adapter b = {.if_context = &second, .if_ops = &qspi, .if_type = 2};

    assert(esp_transport_context(NULL, 2, &spi) == NULL);
    assert(esp_transport_context(&a, 2, &spi) == &first);
    assert(esp_transport_context(&b, 2, &qspi) == &second);
    assert(esp_transport_context(&a, 2, &qspi) == NULL);
    assert(esp_transport_context(&b, 2, &spi) == NULL);
    assert(esp_transport_context(&a, 1, &spi) == NULL);
    assert(!esp_transport_recovery_bound(NULL, &first, 2, &spi));
    assert(!esp_transport_recovery_bound(&a, NULL, 2, &spi));
    assert(!esp_transport_recovery_bound(&a, &second, 2, &spi));
    assert(!esp_transport_recovery_bound(&a, &first, 2, &qspi));
    assert(!esp_transport_recovery_bound(&a, &first, 1, &spi));
    assert(esp_transport_recovery_bound(&a, &first, 2, &spi));
    assert(esp_transport_recovery_bound(&b, &second, 2, &qspi));
    for (unsigned flags = 0; flags < 8; flags++) {
        a.state_flags = (flags & 1 ? BIT(ESP_DRIVER_UNLOADING) : 0) |
                        (flags & 2 ? BIT(ESP_TRANSPORT_REMOVING) : 0) |
                        (flags & 4 ? BIT(ESP_CLEANUP_IN_PROGRESS) : 0);
        assert(esp_transport_recovery_bound(&a, &first, 2, &spi) ==
               !(flags & 3));
    }
    a.state_flags = 0;
    a.if_context = NULL;
    assert(esp_transport_context(&a, 2, &spi) == NULL);
    assert(!esp_transport_recovery_bound(&a, &first, 2, &spi));
}

static void test_admission(void)
{
    const unsigned int bits[] = {
        ESP_INIT_DONE, ESP_CLEANUP_IN_PROGRESS, ESP_FW_RECOVERY_PENDING,
        ESP_FW_RESET_EXPECTED, ESP_TRANSPORT_REMOVING, ESP_DRIVER_UNLOADING,
        ESP_ALLOW_DEINIT
    };
    struct esp_adapter a = {0};
    for (unsigned mask = 0; mask < (1U << 7); mask++) {
        a.state_flags = 0;
        for (unsigned i = 0; i < 7; i++)
            if (mask & (1U << i))
                a.state_flags |= BIT(bits[i]);
        for (a.state = ESP_CONTEXT_DISABLED; a.state <= ESP_CONTEXT_READY; a.state++) {
            for (a.fw_publication = ESP_BOOT_IDLE; a.fw_publication <= ESP_BOOT_RADIO;
                 a.fw_publication++) {
                bool removing = mask & 16, unloading = mask & 32;
                bool deinit = mask & 64, blocked = mask & (2 | 4 | 8);
                bool ready = a.state == ESP_CONTEXT_READY;
                bool reconstruct = a.fw_publication == ESP_BOOT_RECONSTRUCT;
                bool tx = !removing && (!unloading || deinit) &&
                          (deinit || reconstruct || (ready && !blocked));
                bool data = ready && (mask & 1) && !blocked &&
                            !removing && !unloading && !reconstruct;
                assert(esp_tx_session_allowed(&a) == tx);
                assert(esp_data_session_ready(&a) == data);
            }
        }
    }
    assert(!esp_data_session_ready(NULL));
}

static size_t append(u8 *buf, size_t len, u8 tag, const void *value, u8 size)
{
    assert(len + 2 + size <= 255);
    buf[len++] = tag;
    buf[len++] = size;
    memcpy(buf + len, value, size);
    return len + size;
}

static int parse(struct esp_adapter *a, const u8 *buf, size_t len,
                 struct esp_boot_metadata *meta)
{
    memset(meta, 0, sizeof(*meta));
    return esp_parse_boot_metadata(a, buf, (u8)len, meta);
}

static void test_boot(void)
{
    struct esp_if_ops ops = {.name = "test", .wlan_cap = 1,
                             .tx_aggregate_max = 4096, .tx_aggregate_align = 512};
    struct esp_adapter a = {.if_ops = &ops};
    struct esp_boot_metadata meta;
    struct fw_data fw = {0};
    u8 storage[256] __aligned(2);
    u8 *buf = storage + 1; /* deliberately unaligned wire data */
    u8 cap = 1, chip = 5, mac[] = {2, 1, 2, 3, 4, 8, 4};
    u8 ext[] = {ESP_EXT_CAP_RCP & 255, 0, 0, 0};
    u8 nonce[] = {1, 2, 3, 4, 5, 6, 7, 8};
    u8 agg[] = {0, 8, 0, 0};
    size_t len = 0, base, pos;

    len = append(buf, len, ESP_BOOTUP_CAPABILITY, &cap, 1);
    len = append(buf, len, ESP_BOOTUP_FW_DATA, &fw, sizeof(fw));
    len = append(buf, len, ESP_BOOTUP_FIRMWARE_CHIP_ID, &chip, 1);
    base = len;
    assert(parse(&a, buf, len, &meta) == 0);
    assert(meta.capabilities == 1 && meta.boot_chipset == chip);
    for (size_t n = 0; n < base; n++)
        assert(parse(&a, buf, n, &meta) == -EPROTO);

    pos = append(buf, base, ESP_BOOTUP_CAPABILITY, &cap, 1);
    assert(parse(&a, buf, pos, &meta) == -EPROTO);
    buf[2] = 2;
    assert(parse(&a, buf, base, &meta) == -EPROTO);
    buf[2] = cap;
    a.state_flags = BIT(ESP_TRANSPORT_REMOVING);
    assert(parse(&a, buf, base, &meta) == -ESHUTDOWN);
    a.state_flags = 0;

    pos = append(buf, base, ESP_BOOTUP_BASE_MAC_INFO, mac, sizeof(mac));
    assert(parse(&a, buf, pos, &meta) == 0);
    assert(meta.parsed_base_mac_count == 4);
    assert(!memcmp(meta.parsed_base_mac, mac, MAC_ADDR_LEN));
    buf[base + 2] = 1;
    assert(parse(&a, buf, pos, &meta) == -EPROTO);
    buf[base + 2] = 2;
    /* IDF derives universal MACs by 8-bit wrap: ..:FE+4 is valid. */
    buf[base + 2 + MAC_ADDR_LEN - 1] = 0xfe;
    assert(parse(&a, buf, pos, &meta) == 0);
    assert(meta.parsed_base_mac_count == 4);
    assert(meta.parsed_base_mac[MAC_ADDR_LEN - 1] == 0xfe);
    buf[base + 2 + MAC_ADDR_LEN - 1] = 8;
    buf[base + 2 + MAC_ADDR_LEN] = 3;
    assert(parse(&a, buf, pos, &meta) == -EPROTO);

    pos = append(buf, base, ESP_BOOTUP_RX_BUF_SIZE, agg, sizeof(agg));
    assert(parse(&a, buf, pos, &meta) == 0 && meta.tx_aggr_size == 2048);
    buf[base + 2] = 1;
    assert(parse(&a, buf, pos, &meta) == -EPROTO);
    buf[base + 2] = 0;
    buf[base + 3] = 32;
    assert(parse(&a, buf, pos, &meta) == -EPROTO);
    pos = append(buf, base, ESP_BOOTUP_EXT_CAPABILITY, ext, sizeof(ext));
    assert(parse(&a, buf, pos, &meta) == -EPROTO);
    pos = append(buf, pos, ESP_BOOTUP_RCP_SESSION_NONCE, nonce, sizeof(nonce));
    assert(parse(&a, buf, pos, &meta) == 0);
    assert(meta.rcp_nonce == UINT64_C(0x0807060504030201));
    assert(parse(&a, buf, pos - 1, &meta) == -EPROTO);
    memset(buf + pos - sizeof(nonce), 0, sizeof(nonce));
    assert(parse(&a, buf, pos, &meta) == -EPROTO);
    pos = append(buf, base, ESP_BOOTUP_RCP_SESSION_NONCE, nonce, sizeof(nonce));
    assert(parse(&a, buf, pos, &meta) == -EPROTO);

    /* Runtime nonce is independent of legacy RCP and optional. */
    u8 boot_ext[] = {0, 0, 0, ESP_EXT_CAP_BOOT_NONCE >> 24};
    pos = append(buf, base, ESP_BOOTUP_EXT_CAPABILITY, boot_ext, sizeof(boot_ext));
    assert(parse(&a, buf, pos, &meta) == -EPROTO);
    size_t full = append(buf, pos, ESP_BOOTUP_BOOT_NONCE, nonce, sizeof(nonce));
    assert(parse(&a, buf, full, &meta) == 0);
    assert(meta.boot_nonce == UINT64_C(0x0807060504030201) && !meta.rcp_nonce);
    assert(parse(&a, buf, full - 1, &meta) == -EPROTO);
    size_t dup = append(buf, full, ESP_BOOTUP_BOOT_NONCE, nonce, sizeof(nonce));
    assert(parse(&a, buf, dup, &meta) == -EPROTO);
    memset(buf + pos + 2, 0, sizeof(nonce));
    assert(parse(&a, buf, full, &meta) == -EPROTO);
    full = append(buf, pos, ESP_BOOTUP_BOOT_NONCE, nonce, sizeof(nonce) - 1);
    assert(parse(&a, buf, full, &meta) == -EPROTO);
    u8 oversized_nonce[9] = {1};
    full = append(buf, pos, ESP_BOOTUP_BOOT_NONCE, oversized_nonce, sizeof(oversized_nonce));
    assert(parse(&a, buf, full, &meta) == -EPROTO);
    full = append(buf, base, ESP_BOOTUP_BOOT_NONCE, nonce, sizeof(nonce));
    assert(parse(&a, buf, full, &meta) == -EPROTO);
    assert(parse(&a, buf, base, &meta) == 0 && !meta.boot_nonce);

    u64 history[4] = {1, 2, 0, 0}, other[4] = {0};
    assert(esp_boot_nonce_seen(history, 4, 1));
    assert(esp_boot_nonce_seen(history, 4, 2));
    assert(!esp_boot_nonce_seen(history, 4, 3));
    assert(!esp_boot_nonce_seen(history, 4, 0));
    assert(!esp_boot_nonce_seen(other, 4, 1));
    /* An authorized transport replay can rebuild only the current session. */
    assert(esp_boot_nonce_duplicate(history, 4, 2, 2, false));
    assert(!esp_boot_nonce_duplicate(history, 4, 2, 2, true));
    assert(esp_boot_nonce_duplicate(history, 4, 1, 2, true));
    assert(!esp_boot_nonce_duplicate(history, 4, 3, 2, false));
    assert(!esp_boot_nonce_duplicate(history, 4, 0, 2, false));
    assert(!esp_boot_nonce_duplicate(other, 4, 2, 0, false));
    assert(esp_boot_nonce_duplicate(other, 4, 2, 2, false));
    assert(!esp_boot_nonce_duplicate(other, 4, 2, 2, true));
}

static void test_cmd_generation(void)
{
    struct esp_cmd_pool old = {0}, fresh = {0};
    struct esp_adapter a = {.cmd_pool = &old, .cmd_incarnation = 7,
                            .state_flags = BIT(ESP_CMD_INIT_DONE)};
    struct command_node n = {.pool = &old, .generation = 7};

    assert(esp_cmd_node_current(&a, &n));
    a.state_flags = 0;
    assert(!esp_cmd_node_current(&a, &n));
    old.orphaned = true;
    a.cmd_pool = &fresh;
    a.cmd_incarnation++;
    a.state_flags = BIT(ESP_CMD_INIT_DONE);
    assert(!esp_cmd_node_current(&a, &n));
    n.pool = &fresh;
    assert(!esp_cmd_node_current(&a, &n));
    n.generation++;
    assert(esp_cmd_node_current(&a, &n));
    fresh.orphaned = true;
    assert(!esp_cmd_node_current(&a, &n));
}

static void test_mac_ranges(void)
{
    const u8 counts[] = {1, 2, 4};
    u8 a[MAC_ADDR_LEN] = {2}, b[MAC_ADDR_LEN] = {2};
    for (size_t c = 0; c < sizeof(counts); c++)
        for (size_t d = 0; d < sizeof(counts); d++)
            for (unsigned x = 0; x < 256; x++)
                for (unsigned y = 0; y < 256; y++) {
                    bool overlap = false;
                    a[MAC_ADDR_LEN - 1] = x;
                    b[MAC_ADDR_LEN - 1] = y;
                    for (unsigned i = 0; i < counts[c]; i++)
                        for (unsigned j = 0; j < counts[d]; j++)
                            overlap |= (u8)(x+i) == (u8)(y+j);
                    assert(esp_base_mac_ranges_overlap(a, counts[c], b, counts[d]) == overlap);
                }
    b[0] = 4;
    assert(!esp_base_mac_ranges_overlap(a, 4, b, 4));
}

int main(void)
{
    test_cmd_generation();
    test_mac_ranges();
    test_spi_clock_parameters();
    test_context();
    test_arbitrary_mixed_bindings();
    test_admission();
    test_boot();
    puts("multi-adapter production logic: PASS");
    return 0;
}
