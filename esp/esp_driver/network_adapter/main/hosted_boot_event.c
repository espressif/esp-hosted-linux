// SPDX-License-Identifier: Apache-2.0
#include "sdkconfig.h"
#include "hosted_boot_event.h"
#include <string.h>
#include <rom/rtc.h>
#include "esp_random.h"
#include "endian.h"
#include "esp.h"
#include "esp_fw_version.h"

/* Random boot identity, not a security token or an RCP session nonce. */
static uint8_t boot_nonce[8];
static bool boot_nonce_initialized;

void esp_hosted_boot_nonce_init(void)
{
    if (boot_nonce_initialized)
        return;
    esp_fill_random(boot_nonce, sizeof(boot_nonce));
    boot_nonce_initialized = true;
}

static void boot_tlv(uint8_t **pos, uint16_t *len, uint8_t tag,
                     const void *value, uint8_t size)
{
    *(*pos)++ = tag;
    *(*pos)++ = size;
    memcpy(*pos, value, size);
    *pos += size;
    *len += 2 + size;
}

static void boot_u8(uint8_t **pos, uint16_t *len, uint8_t tag, uint8_t value)
{
    boot_tlv(pos, len, tag, &value, sizeof(value));
}

static void boot_u32(uint8_t **pos, uint16_t *len, uint8_t tag, uint32_t value)
{
    uint32_t le = htole32(value);
    boot_tlv(pos, len, tag, &le, sizeof(le));
}

esp_err_t esp_hosted_build_boot_event(uint8_t *frame, size_t capacity,
                                     uint32_t cap, uint32_t ext_cap,
                                     transport_layer bus, uint8_t clock_mhz,
                                     uint32_t rx_bytes, uint16_t *frame_len)
{
    struct esp_payload_header *header;
    struct esp_internal_bootup_event *event;
    struct fw_data fw = {0};
    uint8_t *pos;
    uint16_t len = 0;
    const bool spi = bus == SPI || bus == SPI_HD;
    const bool include_mac = bus != SPI_HD;
    const size_t prefix = bus == USB ? 0 : sizeof(*header);
    static const uint8_t zero_nonce[sizeof(boot_nonce)];
    const bool have_nonce = memcmp(boot_nonce, zero_nonce, sizeof(boot_nonce)) != 0;
    /* Preflight the maximum size, including the optional MAC and nonce. */
    const size_t max_tlv = 3 + (spi ? 3 : 0) + 6 + 6 +
                           (include_mac ? MAC_ADDR_LEN + 3 : 0) +
                           6 + 2 + sizeof(fw) + (have_nonce ? 2 + sizeof(boot_nonce) : 0);

    if (!frame || !frame_len || (!spi && bus != SDIO && bus != USB))
        return ESP_ERR_INVALID_ARG;
    if (max_tlv > UINT8_MAX || capacity < prefix + sizeof(*event) + max_tlv)
        return ESP_ERR_INVALID_SIZE;

    header = prefix ? (struct esp_payload_header *)frame : NULL;
    if (header) {
        header->if_type = ESP_INTERNAL_IF;
        header->if_num = 0;
        header->packet_type = PACKET_TYPE_EVENT;
        header->offset = htole16(prefix);
    }
    event = (struct esp_internal_bootup_event *)(frame + prefix);
    event->header.event_code = ESP_INTERNAL_BOOTUP_EVENT;
    event->header.status = 0;
    pos = event->data;

    boot_u8(&pos, &len, ESP_BOOTUP_FIRMWARE_CHIP_ID, CONFIG_IDF_FIRMWARE_CHIP_ID);
    if (spi)
        boot_u8(&pos, &len, ESP_BOOTUP_SPI_CLK_MHZ, clock_mhz);
    boot_u32(&pos, &len, ESP_BOOTUP_CAPABILITY, cap);
    ext_cap &= ~ESP_EXT_CAP_BOOT_NONCE;
    if (have_nonce)
        ext_cap |= ESP_EXT_CAP_BOOT_NONCE;
    if (ext_cap)
        boot_u32(&pos, &len, ESP_BOOTUP_EXT_CAPABILITY, ext_cap);
    /* RCP session nonce remains activation-specific. */
    if (include_mac)
        esp_hosted_add_boot_mac_tlv(&pos, &len);
    boot_u32(&pos, &len, ESP_BOOTUP_RX_BUF_SIZE, rx_bytes);

    fw.last_reset_reason = htole32(rtc_get_reset_reason(0));
    strlcpy(fw.version.project_name, PROJECT_NAME, sizeof(fw.version.project_name));
    fw.version.major1 = PROJECT_VERSION_MAJOR_1;
    fw.version.major2 = PROJECT_VERSION_MAJOR_2;
    fw.version.minor = PROJECT_VERSION_MINOR;
    fw.version.revision_patch_1 = PROJECT_REVISION_PATCH_1;
    fw.version.revision_patch_2 = PROJECT_REVISION_PATCH_2;
    boot_tlv(&pos, &len, ESP_BOOTUP_FW_DATA, &fw, sizeof(fw));
    if (have_nonce)
        boot_tlv(&pos, &len, ESP_BOOTUP_BOOT_NONCE, boot_nonce, sizeof(boot_nonce));

    event->len = len;
    event->header.len = htole16(len + 1);
    if (header)
        header->len = htole16(len + sizeof(*event));
    *frame_len = prefix + len + sizeof(*event);
    return ESP_OK;
}
