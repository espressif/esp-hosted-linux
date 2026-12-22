/* SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include "adapter.h"

typedef int esp_err_t;
typedef int esp_event_base_t;
typedef unsigned TickType_t;
typedef struct { uint8_t *payload; } interface_buffer_handle_t;
#define ESP_OK 0
#define ESP_ERR_WIFI_NOT_STARTED -1
#define ESP_ERR_WIFI_NOT_INIT -2
#define ESP_ERR_TIMEOUT -3
#define ESP_LOGD(...)
#define ESP_LOGW(...)
#define ESP_LOGE(...)
#define ESP_LOGI(...)
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
#define portMAX_DELAY UINT32_MAX
#define WIFI_APPIE_PROBEREQ 0
#define HOSTED_SCAN_LIFECYCLE_EVENT 1
#define HOSTED_SCAN_EVENT_FENCE 1
#define HOSTED_WIFI_FENCE_POST_WAIT_MS 200
#define HOSTED_AUTH_SCAN_ABORT_BUDGET_MS 1000
#define portENTER_CRITICAL(lock) assert(!locked++)
#define portEXIT_CRITICAL(lock) assert(locked-- == 1)

static bool s_scan_in_progress, s_scan_drain_pending, s_auth_scan_in_progress;
static bool s_auth_fence_outstanding;
static bool complete_during_stop, delay_fence, probe_ie;
static int locked, stop_error, done, aborted;
static void complete_scan(void);
static void hosted_scan_fence_handler(void *, esp_event_base_t, int32_t, void *);
static bool stop_ack, auth_ack;
#define s_wifi_stop_ack (&stop_ack)
#define s_auth_scan_ack (&auth_ack)
#define xSemaphoreGive(sem) (*(sem) = true)
static bool take_ack(bool *ack)
{
    bool value = *ack;
    *ack = false;
    return value;
}
#define xSemaphoreTake(sem, ticks) take_ack(sem)
static int esp_event_post(int base, int id, void *data, size_t len, TickType_t wait)
{
    if (!delay_fence)
        hosted_scan_fence_handler(NULL, base, id, data);
    return ESP_OK;
}
static int esp_wifi_scan_stop(void)
{
    assert(!locked && !s_scan_in_progress && s_scan_drain_pending);
    if (complete_during_stop)
        complete_scan();
    return stop_error;
}
static int esp_wifi_clear_ap_list(void) { return ESP_OK; }
static int esp_wifi_unset_appie_internal(int type)
{
    assert(!locked && type == WIFI_APPIE_PROBEREQ);
    probe_ie = false;
    return ESP_OK;
}
static int prepare_event(int iface, interface_buffer_handle_t *buf, uint16_t len)
{
    assert(len == sizeof(struct event_header));
    buf->payload = calloc(1, len);
    return ESP_OK;
}
static int send_command_event(interface_buffer_handle_t *buf)
{
    struct event_header *h = (void *)buf->payload;

    assert(!locked && !probe_ie && h->event_code == EVENT_SCAN_RESULT && !h->len);
    if (h->status == ESP_SCAN_EVENT_ABORTED)
        aborted++;
    else {
        assert(h->status == ESP_SCAN_EVENT_DONE);
        done++;
    }
    free(buf->payload);
    return pdTRUE;
}

/* PRODUCTION_FUNCTIONS */

int main(void)
{
    s_scan_in_progress = probe_ie = true;
    assert(!hosted_preempt_scan_for_auth(0));
    assert(s_scan_in_progress && probe_ie);
    assert(hosted_preempt_scan_for_auth(ESP_AUTH_CAN_ABORT_SCAN));
    assert(aborted == 1 && !done && !s_scan_drain_pending);
    complete_scan();
    assert(aborted == 1 && !done);

    /* Stop failed, so the running scan still owns its probe IEs. */
    s_scan_in_progress = probe_ie = true;
    stop_error = -1;
    assert(!hosted_preempt_scan_for_auth(ESP_AUTH_CAN_ABORT_SCAN));
    assert(s_scan_in_progress && probe_ie && !s_scan_drain_pending);
    complete_scan();
    assert(done == 1 && aborted == 1);

    /* A real completion won the race with the failed stop. */
    s_scan_in_progress = probe_ie = complete_during_stop = true;
    assert(hosted_preempt_scan_for_auth(ESP_AUTH_CAN_ABORT_SCAN));
    assert(done == 2 && aborted == 1 && !s_scan_in_progress);

    stop_error = 0;
    complete_during_stop = false;
    s_scan_in_progress = probe_ie = delay_fence = true;
    assert(!hosted_preempt_scan_for_auth(ESP_AUTH_CAN_ABORT_SCAN));
    assert(aborted == 2 && s_scan_drain_pending);
    assert(!hosted_auth_fence_ready());
    assert(!hosted_preempt_scan_for_auth(ESP_AUTH_CAN_ABORT_SCAN));
    hosted_scan_fence_handler(NULL, HOSTED_SCAN_LIFECYCLE_EVENT,
                              HOSTED_SCAN_EVENT_FENCE, &delay_fence);
    assert(!stop_ack && auth_ack && !s_scan_drain_pending);
    delay_fence = false;
    s_scan_in_progress = probe_ie = true;
    assert(hosted_preempt_scan_for_auth(ESP_AUTH_CAN_ABORT_SCAN));
    assert(aborted == 3 && done == 2 && !s_auth_fence_outstanding);
    return 0;
}
