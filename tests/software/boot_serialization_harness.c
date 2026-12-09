// SPDX-License-Identifier: Apache-2.0
/* Native execution of the production serializer with deterministic IDF doubles. */
#define _DEFAULT_SOURCE
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <endian.h>
#include "adapter.h"
#include "esp_fw_version.h"

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_SIZE 2
#define CONFIG_IDF_FIRMWARE_CHIP_ID 5
#define CONFIG_ESP_MAC_UNIVERSAL_MAC_ADDRESSES 4
#define ESP_MAC_WIFI_STA 0

static unsigned int random_calls;
static bool zero_random, mac_valid = true;
static const uint8_t fixture_mac[] = {2, 1, 2, 3, 4, 5};
static const uint8_t fixture_nonce[] = {1, 2, 3, 4, 5, 6, 7, 8};

static void esp_fill_random(void *out, size_t len)
{
    assert(len == sizeof(fixture_nonce));
    random_calls++;
    if (zero_random)
        memset(out, 0, len);
    else
        memcpy(out, fixture_nonce, len);
}

static unsigned int rtc_get_reset_reason(int core)
{
    assert(core == 0);
    return 0x12345678;
}

static int esp_read_mac(uint8_t *out, int type)
{
    assert(type == ESP_MAC_WIFI_STA);
    if (!mac_valid)
        return -1;
    memcpy(out, fixture_mac, sizeof(fixture_mac));
    return ESP_OK;
}

static size_t test_strlcpy(char *dest, const char *src, size_t len)
{
    size_t size = strlen(src);
    if (len) {
        size_t copy = size < len - 1 ? size : len - 1;
        memcpy(dest, src, copy);
        dest[copy] = 0;
    }
    return size;
}
#define strlcpy test_strlcpy
#include "boot_serialization_extracted.h"

static void put_le(uint8_t **pos, uint32_t value, unsigned int size)
{
    while (size--) {
        *(*pos)++ = (uint8_t)value;
        value >>= 8;
    }
}

/* Independent byte-level reference for the four pre-refactor BOOT layouts.
 * Literal tag/header values pin the deployed wire ABI. The only new bytes
 * are the capability bit and nonce TLV, with the corresponding lengths. */
static void check_frame(transport_layer bus, uint32_t cap, uint32_t ext,
                        uint32_t rx, bool nonce)
{
    uint8_t actual[256] = {0}, expected[256] = {0};
    const unsigned int prefix = bus == USB ? 0 : 12;
    uint8_t *event = expected + prefix, *p = event + 8;
    uint16_t actual_len = 0;
    const uint8_t clock = bus == SPI ? 36 : bus == SPI_HD ? 50 : 0;
    uint32_t wire_ext = ext & ~(1u << 24);
    if (nonce)
        wire_ext |= 1u << 24;

    *p++ = 3; *p++ = 1; *p++ = CONFIG_IDF_FIRMWARE_CHIP_ID;
    if (bus == SPI || bus == SPI_HD) {
        *p++ = 2; *p++ = 1; *p++ = clock;
    }
    *p++ = 0; *p++ = 4; put_le(&p, cap, 4);
    if (wire_ext) {
        *p++ = 6; *p++ = 4; put_le(&p, wire_ext, 4);
    }
    if (mac_valid && bus != SPI_HD) {
        *p++ = 8; *p++ = 7;
        memcpy(p, fixture_mac, sizeof(fixture_mac));
        p += sizeof(fixture_mac);
        *p++ = 4;
    }
    *p++ = 5; *p++ = 4; put_le(&p, rx, 4);
    *p++ = 1; *p++ = 12;
    memcpy(p, PROJECT_NAME, sizeof(PROJECT_NAME));
    p += 3;
    *p++ = PROJECT_VERSION_MAJOR_1;
    *p++ = PROJECT_VERSION_MAJOR_2;
    *p++ = PROJECT_VERSION_MINOR;
    *p++ = PROJECT_REVISION_PATCH_1;
    *p++ = PROJECT_REVISION_PATCH_2;
    put_le(&p, 0x12345678, 4);
    if (nonce) {
        *p++ = 12; *p++ = 8;
        memcpy(p, fixture_nonce, sizeof(fixture_nonce));
        p += sizeof(fixture_nonce);
    }
    size_t tlv_len = (size_t)(p - event - 8);
    size_t total = (size_t)(p - expected);
    event[0] = 1;
    event[2] = (uint8_t)(tlv_len + 1);
    event[4] = (uint8_t)tlv_len;
    if (prefix) {
        expected[0] = 3;
        expected[2] = 3;
        expected[4] = (uint8_t)(total - prefix);
        expected[6] = (uint8_t)prefix;
    }

    assert(esp_hosted_build_boot_event(actual, sizeof(actual), cap, ext,
                                      bus, clock, rx, &actual_len) == ESP_OK);
    assert(actual_len == total);
    assert(memcmp(actual, expected, sizeof(actual)) == 0);
    /* Too-small buffers must not be modified, even by optional helpers. */
    memset(actual, 0xa5, sizeof(actual));
    actual_len = 0xbeef;
    assert(esp_hosted_build_boot_event(actual, total - 1, cap, ext,
                                      bus, clock, rx, &actual_len) == ESP_ERR_INVALID_SIZE);
    assert(actual_len == 0xbeef);
    for (size_t i = 0; i < sizeof(actual); i++)
        assert(actual[i] == 0xa5);
}

static void check_all(bool nonce)
{
    check_frame(SPI, 0x20 | 0x80, 1u << 18, 1600, nonce);
    check_frame(SPI_HD, 0x20, 1u << 18, 1600, nonce);
    check_frame(SDIO, 1 | 0x80, 1u << 17, 4096, nonce);
    check_frame(USB, 1u << 9, 1u << 19, 16384, nonce);
    /* No optional legacy extended capability or base MAC. */
    mac_valid = false;
    check_frame(SPI, 0x20, 0, 1600, nonce);
    check_frame(USB, 1u << 9, 0, 16384, nonce);
    mac_valid = true;
}

int main(int argc, char **argv)
{
    (void)argv;
    zero_random = argc > 1;
    check_all(false);
    assert(random_calls == 0);
    esp_hosted_boot_nonce_init();
    check_all(!zero_random);
    esp_hosted_boot_nonce_init();
    check_all(!zero_random);
    assert(random_calls == 1);
    puts("BOOT serializer native wire fixtures: PASS");
    return 0;
}
