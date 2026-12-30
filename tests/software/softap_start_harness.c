// SPDX-License-Identifier: GPL-2.0-only
/* The firmware's AP_CONFIG on a model of the Wi-Fi library: one radio channel,
 * which a station link decides; a configured SoftAP goes on air a little later,
 * and only a SoftAP on air can switch its channel. */
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adapter.h"

typedef int esp_err_t;
typedef void (*wifi_rxcb_t)(void);
typedef enum { WIFI_IF_STA, WIFI_IF_AP } wifi_interface_t;
typedef enum { WIFI_MODE_NULL, WIFI_MODE_STA, WIFI_MODE_AP, WIFI_MODE_APSTA } wifi_mode_t;
typedef enum { WIFI_SECOND_CHAN_NONE } wifi_second_chan_t;
enum { ESP_OK, ESP_FAIL = -1, ESP_ERR_INVALID_ARG = 0x102, ESP_ERR_WIFI_STATE = 0x3006,
       ESP_ERR_WIFI_STOP_STATE = 0x3014 };
enum { WIFI_AUTH_WPA2_PSK = 3, ESP_WIFI_MAX_CONN_NUM = 4, WIFI_TXCB_MGMT_ID = 1 };

typedef union {
    struct {
        uint8_t ssid[32], password[64], ssid_len, channel, authmode, ssid_hidden;
        uint8_t max_connection, csa_count, dtim_period, pairwise_cipher;
        uint16_t beacon_interval;
    } ap;
} wifi_config_t;

#define ESP_LOGI(tag, ...) ((void)0)
#define ESP_LOGW(tag, ...) ((void)0)
#define ESP_LOGD(tag, ...) ((void)0)
#define ESP_LOGE(tag, ...) ((void)0)
#define ESP_GOTO_ON_ERROR(x, label, tag, ...) do { ret = (x); if (ret) goto label; } while (0)
#define le16toh(x) (x)

/* The library */
static wifi_mode_t mode;
static wifi_config_t config;
static uint8_t home, switches;
static bool on_air;

/* The firmware: softap_started follows an event, so it can be behind. */
static uint8_t softap_started, station_connected, association_ongoing;
static bool s_wifi_started, s_softap_active, s_mgmt_cb_owned;
static int response;

static void library_task(void)
{
    on_air = s_wifi_started && mode >= WIFI_MODE_AP && config.ap.ssid_len;
    if (on_air && !station_connected)
        home = config.ap.channel;
}

static esp_err_t esp_wifi_get_mode(wifi_mode_t *m) { *m = mode; return ESP_OK; }
static esp_err_t esp_wifi_set_mode(wifi_mode_t m) { mode = m; return ESP_OK; }
static esp_err_t esp_wifi_get_config(wifi_interface_t i, wifi_config_t *c) { (void)i; *c = config; return ESP_OK; }
static esp_err_t esp_wifi_set_config(wifi_interface_t i, wifi_config_t *c)
{
    assert(i == WIFI_IF_AP);
    config = *c;
    return ESP_OK;
}
static esp_err_t esp_wifi_get_home_channel(uint8_t *p, wifi_second_chan_t *s) { (void)s; *p = home; return ESP_OK; }
static esp_err_t esp_wifi_softap_csa_start(uint8_t channel, uint8_t count)
{
    (void)count;
    if (!on_air || station_connected)
        return ESP_ERR_WIFI_STATE;
    config.ap.channel = channel;
    switches++;
    return ESP_OK;
}
static esp_err_t hosted_wifi_start(void) { s_wifi_started = true; return ESP_OK; }
static esp_err_t hosted_wifi_stop(void) { s_wifi_started = false; return ESP_OK; }
static esp_err_t esp_wifi_get_inactive_time(wifi_interface_t i, uint16_t *t) { (void)i; *t = 300; return ESP_OK; }
static esp_err_t esp_wifi_set_inactive_time(wifi_interface_t i, uint16_t t) { (void)i; (void)t; return ESP_OK; }
static esp_err_t esp_wifi_internal_reg_rxcb(wifi_interface_t i, wifi_rxcb_t cb) { (void)i; (void)cb; return ESP_OK; }
static void wlan_ap_rx_callback(void) { }
static bool esp_hosted_monitor_is_enabled(void) { return false; }
static bool esp_hosted_monitor_channel_allowed(uint8_t channel, bool ap) { (void)channel; return ap; }
static esp_err_t mgmt_tx_ensure_cb(void) { return ESP_OK; }
static void hosted_mgmt_fail_pending(void) { }
static void pp_unregister_tx_cb(int id) { (void)id; }
static void esp_restart(void) { abort(); }

static int send_command_resp(uint8_t if_type, uint8_t cmd, uint16_t status, uint8_t *data, uint32_t len)
{
    (void)if_type; (void)data; (void)len;
    assert(cmd == CMD_AP_CONFIG);
    response = status;
    return ESP_OK;
}

#include "softap_start_extracted.h"

static int ap_config(const char *ssid, uint8_t channel)
{
    struct cmd_ap_config cmd = {0};

    cmd.ap_config.ssid_len = strlen(ssid);
    memcpy(cmd.ap_config.ssid, ssid, strlen(ssid));
    cmd.ap_config.channel = channel;
    process_set_ap_config(ESP_AP_IF, (uint8_t *)&cmd, sizeof(cmd));
    library_task();
    return response;
}

/* The host has made the interface an AP; no SoftAP is configured yet. */
static void new_ap(uint8_t channel, uint8_t started)
{
    memset(&config, 0, sizeof(config));
    mode = WIFI_MODE_APSTA;
    s_wifi_started = true;
    s_softap_active = on_air = false;
    home = channel;
    softap_started = started;
    station_connected = association_ongoing = switches = 0;
}

int main(void)
{
    /* A start on any channel, whatever the last channel and event were. */
    for (uint8_t started = 0; started < 2; started++) {
        for (uint8_t last = 1; last <= 13; last++) {
            for (uint8_t next = 1; next <= 13; next++) {
                new_ap(last, started);
                assert(ap_config("ap", next) == CMD_RESPONSE_SUCCESS);
                assert(on_air && home == next && s_softap_active && !switches);
            }
        }
    }

    /* Next to a station: only on its channel, and a refusal changes nothing. */
    new_ap(6, 1);
    station_connected = 1;
    assert(ap_config("ap", 11) == CMD_RESPONSE_BUSY);
    assert(!on_air && home == 6 && !s_softap_active && mode == WIFI_MODE_APSTA);
    assert(ap_config("ap", 6) == CMD_RESPONSE_SUCCESS && on_air);
    new_ap(6, 1);
    association_ongoing = 1;
    assert(ap_config("ap", 11) == CMD_RESPONSE_BUSY && !on_air);

    /* The host's channel switch (no SSID) of a running SoftAP. */
    new_ap(1, 1);
    assert(ap_config("ap", 1) == CMD_RESPONSE_SUCCESS);
    assert(ap_config("", 11) == CMD_RESPONSE_SUCCESS && home == 11 && switches == 1);
    assert(ap_config("", 11) == CMD_RESPONSE_INVALID && switches == 1);
    station_connected = 1;
    assert(ap_config("", 6) == CMD_RESPONSE_BUSY && home == 11);
    softap_started = 0;
    assert(ap_config("", 6) == CMD_RESPONSE_FAIL);

    puts("softap start: PASS");
    return 0;
}
