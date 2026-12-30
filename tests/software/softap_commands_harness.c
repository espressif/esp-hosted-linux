// SPDX-License-Identifier: GPL-2.0-only
/* Commands for a SoftAP which another program on the host has stopped. The
 * model asserts where the Wi-Fi library crashes: it looks a station up
 * without testing for a SoftAP. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adapter.h"

typedef int esp_err_t;
typedef enum { WIFI_MODE_NULL, WIFI_MODE_STA, WIFI_MODE_AP, WIFI_MODE_APSTA } wifi_mode_t;
enum { ESP_OK };

#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define le32toh(x) (x)

static wifi_mode_t mode;
static bool s_wifi_started = true;
static int response, library_calls;

static esp_err_t esp_wifi_get_mode(wifi_mode_t *m) { *m = mode; return ESP_OK; }
static bool softap(void) { return s_wifi_started && mode >= WIFI_MODE_AP; }

static int wifi_set_keys(void *args)
{
    struct cmd_key_operation *cmd = args;

    assert(cmd->header.reserved1 != ESP_AP_IF || softap());
    library_calls++;
    free(cmd);
    return ESP_OK;
}

static int add_node_ap(void *args)
{
    (void)args;
    assert(softap());
    library_calls++;
    return ESP_OK;
}

static int send_command_resp(uint8_t if_type, uint8_t cmd, uint16_t status, uint8_t *data, uint32_t len)
{
    (void)if_type; (void)cmd; (void)data; (void)len;
    response = status;
    return ESP_OK;
}

#include "softap_commands_extracted.h"

static void expect(uint8_t if_type, int key, int station, int calls)
{
    struct cmd_key_operation add_key = {0};
    struct cmd_ap_add_sta_config change = {0};

    library_calls = 0;
    process_add_key(if_type, (uint8_t *)&add_key, sizeof(add_key));
    assert(response == key);
    process_ap_station(if_type, (uint8_t *)&change, sizeof(change));
    assert(response == station && library_calls == calls);
}

int main(void)
{
    for (mode = WIFI_MODE_NULL; mode <= WIFI_MODE_APSTA; mode++) {
        int status = mode >= WIFI_MODE_AP ? CMD_RESPONSE_SUCCESS : CMD_RESPONSE_FAIL;

        expect(ESP_AP_IF, status, status, mode >= WIFI_MODE_AP ? 2 : 0);
        /* A station's keys do not need a SoftAP. */
        expect(ESP_STA_IF, CMD_RESPONSE_SUCCESS, CMD_RESPONSE_INVALID, 1);
    }
    /* The mode outlives a stop of the whole radio. */
    mode = WIFI_MODE_APSTA;
    s_wifi_started = false;
    expect(ESP_AP_IF, CMD_RESPONSE_FAIL, CMD_RESPONSE_FAIL, 0);

    puts("softap commands: PASS");
    return 0;
}
