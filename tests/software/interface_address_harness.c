// SPDX-License-Identifier: GPL-2.0-only
/* The host's type change and the firmware's SET_MAC, joined without a bus. The
 * library model refuses what the real one refuses: one address on both
 * interfaces, and a station address while the mode has no station. */
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "adapter.h"

typedef uint8_t u8;
typedef int esp_err_t;
typedef enum { WIFI_IF_STA, WIFI_IF_AP } wifi_interface_t;
enum { WIFI_MODE_STA = 1, WIFI_MODE_AP, WIFI_MODE_APSTA };
enum { ESP_OK, ESP_FAIL = -1 };
enum { ESP_INTERFACE_INITIALIZED };

#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define esp_info(...) ((void)0)
#define esp_err(...) ((void)0)

struct net_device { const char *name; const u8 *dev_addr; };
struct esp_adapter { bool monitor_up; };
struct esp_wifi_device {
    struct esp_adapter *adapter;
    struct net_device *ndev;
    u8 if_type;
    unsigned long priv_flags;
};

static const u8 FACTORY_STA[6] = { 2, 0, 0, 0, 0, 0xa8 };
static const u8 FACTORY_AP[6] = { 2, 0, 0, 0, 0, 0xa9 };
static u8 lib_mac[2][6], dev_mac[6], dummy_mac2[6] = { 0, 0x11, 0x22, 0x33, 0x44, 0x66 };
static int lib_mode, response, recoveries, fail_mode;
static u8 mac_at_ap_start[6];

static bool test_bit(int bit, const unsigned long *flags) { return *flags >> bit & 1; }
static bool same(const u8 *a, const u8 *b) { return !memcmp(a, b, 6); }

static int esp_wifi_get_mac(wifi_interface_t i, u8 *mac)
{
    memcpy(mac, lib_mac[i], 6);
    return ESP_OK;
}

static int esp_wifi_set_mac(wifi_interface_t i, const u8 *mac)
{
    if (i == WIFI_IF_STA && lib_mode == WIFI_MODE_AP)
        return ESP_FAIL;
    if (same(lib_mac[i], mac))
        return ESP_OK;
    if (same(lib_mac[!i], mac))
        return ESP_FAIL;
    memcpy(lib_mac[i], mac, 6);
    return ESP_OK;
}

static int send_command_resp(u8 if_type, u8 cmd, uint16_t status, u8 *data, uint32_t len)
{
    (void)if_type; (void)data;
    assert(cmd == CMD_SET_MAC && len == MAC_ADDR_LEN);
    response = status == CMD_RESPONSE_SUCCESS ? 0 : -EIO;
    return ESP_OK;
}

static int process_set_mac(uint8_t if_type, uint8_t *payload, uint16_t payload_len);

static int cmd_set_mac_role(struct esp_wifi_device *priv, u8 if_type, const u8 *mac)
{
    struct cmd_config_mac_address cmd = {0};

    (void)priv;
    memcpy(cmd.mac_addr, mac, 6);
    process_set_mac(if_type, (u8 *)&cmd, sizeof(cmd));
    return response;
}

static int cmd_set_mode(struct esp_wifi_device *priv, u8 mode)
{
    (void)priv;
    if (fail_mode && fail_mode--)
        return -EIO;
    lib_mode = mode;
    if (mode == WIFI_MODE_APSTA)
        memcpy(mac_at_ap_start, lib_mac[WIFI_IF_AP], 6);
    return 0;
}

static int cmd_init_interface_role(struct esp_wifi_device *p, u8 t) { (void)p; (void)t; return 0; }
static int cmd_deinit_interface_role(struct esp_wifi_device *p, u8 t)
{
    (void)p;
    if (t == ESP_AP_IF)
        lib_mode = WIFI_MODE_STA;
    return 0;
}
static void esp_schedule_fw_reset_recovery(struct esp_adapter *a) { (void)a; recoveries++; }
static void esp_request_firmware_restart(struct esp_adapter *a) { (void)a; }

#include "interface_address_extracted.h"

static struct esp_adapter adapter;
static struct net_device ndev = { "wlan1", FACTORY_STA };
static struct esp_wifi_device wlan = { &adapter, &ndev, ESP_STA_IF, 0 };

static void power_up(bool up)
{
    memcpy(lib_mac[WIFI_IF_STA], FACTORY_STA, 6);
    memcpy(lib_mac[WIFI_IF_AP], FACTORY_AP, 6);
    memcpy(dev_mac, FACTORY_STA, 6);
    lib_mode = WIFI_MODE_STA;
    fail_mode = recoveries = 0;
    memset(mac_at_ap_start, 0, 6);
    wlan.if_type = ESP_STA_IF;
    wlan.priv_flags = up;
}

static void change(u8 type)
{
    assert(!esp_convert_fw_role(&wlan, type));
    wlan.if_type = type;
}

static void expect(const u8 *sta, const u8 *ap)
{
    assert(same(lib_mac[WIFI_IF_STA], sta) && same(lib_mac[WIFI_IF_AP], ap));
    /* What GET_MAC gives to a station netdev which is added later. */
    assert(same(dev_mac, sta));
}

int main(void)
{
    for (int up = 0; up < 2; up++) {
        power_up(up);
        for (int i = 0; i < 3; i++) {
            change(ESP_AP_IF);
            expect(FACTORY_AP, FACTORY_STA);
            if (up)
                assert(same(mac_at_ap_start, FACTORY_STA));
            change(ESP_STA_IF);
            expect(FACTORY_STA, FACTORY_AP);
        }
    }

    /* The mode change is refused: the station has its address back. */
    power_up(true);
    fail_mode = 1;
    assert(esp_convert_fw_role(&wlan, ESP_AP_IF) == -EIO);
    expect(FACTORY_STA, FACTORY_AP);
    assert(!recoveries);

    /* An address which the user chose moves along, too. */
    static const u8 chosen[6] = { 2, 1, 1, 1, 1, 1 };
    power_up(true);
    assert(!cmd_set_mac_role(&wlan, ESP_STA_IF, chosen));
    ndev.dev_addr = chosen;
    change(ESP_AP_IF);
    expect(FACTORY_AP, chosen);

    /* The library refuses the station part: nothing has changed. */
    power_up(true);
    lib_mode = WIFI_MODE_AP;
    assert(cmd_set_mac_role(&wlan, ESP_AP_IF, FACTORY_STA) == -EIO);
    expect(FACTORY_STA, FACTORY_AP);

    puts("interface address: PASS");
    return 0;
}
