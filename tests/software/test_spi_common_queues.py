"""Native execution of the production SPI software queue helpers.

FreeRTOS is represented by a deterministic, nonblocking FIFO model. This
does not qualify task scheduling, transport shutdown, DMA or physical buses.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
FW = ROOT / "esp/esp_driver/network_adapter/main"
sys.path.insert(0, str(ROOT / ".gitlab/ci/software"))
from run_usb_parser import extract_typed_function  # noqa: E402

STUBS = {
    "sdkconfig.h": "",
    "esp_err.h": """
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NO_MEM 257
""",
    "freertos/FreeRTOS.h": """
#pragma once
#include <stdint.h>
typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdMS_TO_TICKS(ms) (ms)
""",
    "freertos/queue.h": """
#pragma once
#include "FreeRTOS.h"
typedef struct fake_queue *QueueHandle_t;
QueueHandle_t xQueueCreate(UBaseType_t depth, UBaseType_t item_size);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks);
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks);
void vQueueDelete(QueueHandle_t q);
""",
    "freertos/task.h": """
#pragma once
#include "FreeRTOS.h"
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);
""",
}

HARNESS = r"""
/* The checks below call the code under test inside assert(). */
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "hosted_spi_common.h"

struct fake_queue {
    unsigned int depth, count, head;
    interface_buffer_handle_t items[];
};

static int fail_create = -1;
static unsigned int live;
static unsigned int released[8];

QueueHandle_t xQueueCreate(UBaseType_t depth, UBaseType_t item_size)
{
    assert(item_size == sizeof(interface_buffer_handle_t));
    if (fail_create == 0)
        return NULL;
    if (fail_create > 0)
        --fail_create;
    QueueHandle_t q = calloc(1, sizeof(*q) + depth * item_size);
    assert(q);
    q->depth = depth;
    ++live;
    return q;
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks)
{
    assert(q && ticks == 0);
    if (q->count == q->depth)
        return pdFALSE;
    memcpy(&q->items[(q->head + q->count) % q->depth], item,
           sizeof(q->items[0]));
    ++q->count;
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks)
{
    assert(q && ticks == 0);
    if (!q->count)
        return pdFALSE;
    memcpy(item, &q->items[q->head], sizeof(q->items[0]));
    q->head = (q->head + 1) % q->depth;
    --q->count;
    return pdTRUE;
}

void vQueueDelete(QueueHandle_t q)
{
    assert(q && q->count == 0 && live);
    --live;
    free(q);
}

static void release(void *p)
{
    unsigned int *n = p;
    assert(*n == 0);
    ++*n;
}

static interface_buffer_handle_t make_frame(unsigned int id, uint8_t type)
{
    interface_buffer_handle_t frame = {0};
    frame.if_type = type;
    frame.priv_buffer_handle = &released[id];
    frame.free_buf_handle = release;
    return frame;
}

static BaseType_t enqueue(QueueHandle_t *queues,
                          interface_buffer_handle_t *frame)
{
    return xQueueSend(queues[esp_hosted_spi_queue_priority(frame->if_type)],
                      frame, 0);
}

int main(void)
{
    QueueHandle_t queues[MAX_PRIORITY_QUEUES] = {0};
    interface_buffer_handle_t out = {0};

    /* Expected queues, written out from the removed FD/HD branches. A new
     * interface type must be given an explicit queue here. */
    static const struct {
        uint8_t type;
        unsigned int prio;
    } classes[] = {
        {ESP_STA_IF, PRIO_Q_LOW}, {ESP_AP_IF, PRIO_Q_LOW},
        {ESP_HCI_IF, PRIO_Q_MID}, {ESP_INTERNAL_IF, PRIO_Q_HIGH},
        {ESP_TEST_IF, PRIO_Q_LOW}, {ESP_RCP_IF, PRIO_Q_MID},
        {ESP_MONITOR_IF, PRIO_Q_LOW},
    };
    _Static_assert(sizeof(classes) / sizeof(classes[0]) == ESP_MAX_IF,
                   "every interface type needs an expected queue");
    for (unsigned int i = 0; i < ESP_MAX_IF; ++i)
        assert(esp_hosted_spi_queue_priority(classes[i].type) == classes[i].prio);
    /* Unknown wire values keep the old default: low priority. */
    for (unsigned int type = ESP_MAX_IF; type <= UINT8_MAX; ++type)
        assert(esp_hosted_spi_queue_priority(type) == PRIO_Q_LOW);

    for (int i = 0; i < MAX_PRIORITY_QUEUES; ++i) {
        fail_create = i;
        assert(esp_hosted_spi_queues_create(queues, 2) == ESP_ERR_NO_MEM);
        assert(live == 0);
        for (unsigned int q = 0; q < MAX_PRIORITY_QUEUES; ++q)
            assert(queues[q] == NULL);
    }
    fail_create = -1;

    for (unsigned int cycle = 0; cycle < 3; ++cycle) {
        memset(released, 0, sizeof(released));
        assert(esp_hosted_spi_queues_create(queues, 2) == ESP_OK);
        assert(esp_hosted_spi_queue_receive(queues, &out) == pdFALSE);
        interface_buffer_handle_t frames[] = {
            make_frame(0, ESP_STA_IF), make_frame(1, ESP_HCI_IF),
            make_frame(2, ESP_INTERNAL_IF), make_frame(3, ESP_RCP_IF),
            make_frame(4, ESP_AP_IF), make_frame(5, ESP_TEST_IF),
            make_frame(6, ESP_INTERNAL_IF),
        };
        for (unsigned int i = 0; i < 5; ++i)
            assert(enqueue(queues, &frames[i]) == pdTRUE);
        /* Low queue full: ownership remains with the failed sender. */
        assert(enqueue(queues, &frames[5]) == pdFALSE);
        assert(released[5] == 0);
        esp_hosted_spi_release_owned(&frames[5]);
        assert(enqueue(queues, &frames[6]) == pdTRUE);

        const unsigned int expected[] = {2, 6, 1, 3, 0};
        for (unsigned int i = 0; i < sizeof(expected)/sizeof(expected[0]); ++i) {
            assert(esp_hosted_spi_queue_receive(queues, &out) == pdTRUE);
            assert(out.priv_buffer_handle == &released[expected[i]]);
            if (i < 4)
                esp_hosted_spi_release_owned(&out);
        }
        /* out is loaned to the consumer. Destroy drains only queued items. */
        esp_hosted_spi_queues_destroy(queues);
        assert(live == 0 && released[0] == 0);
        assert(released[4] == 1);
        esp_hosted_spi_release_owned(&out);
        for (unsigned int i = 0; i < 7; ++i)
            assert(released[i] == 1);
        esp_hosted_spi_queues_destroy(queues);
        assert(live == 0);

        interface_buffer_handle_t no_callback = {0};
        no_callback.priv_buffer_handle = &released[7];
        esp_hosted_spi_release_owned(&no_callback);
        no_callback.priv_buffer_handle = NULL;
        no_callback.free_buf_handle = release;
        esp_hosted_spi_release_owned(&no_callback);
        assert(released[7] == 0);
    }
    return 0;
}
"""


class SpiCommonQueuesTest(unittest.TestCase):
    def test_production_queue_helpers(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            for name, content in STUBS.items():
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)
            source = tmp / "queue_test.c"
            source.write_text(HARNESS)
            exe = tmp / "queue_test"
            cc = shlex.split(os.environ.get("CC", "gcc"))
            flags = ["-std=c11", "-Wall", "-Wextra", "-Werror"]
            sanitizer = os.environ.get("SOFTWARE_SANITIZERS", "undefined")
            if sanitizer != "none":
                flags += ["-fsanitize=" + sanitizer, "-fno-sanitize-recover=all"]
            subprocess.run(cc + flags + ["-I", str(tmp), "-I", str(FW / "include"),
                           str(source), str(FW / "hosted_spi_common.c"),
                           "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_send_sites_use_shared_classification_and_own_wait(self):
        """The native harness cannot run the FD/HD send sites, so pin their
        source: shared queue selection, and the FD RCP-only bounded wait."""
        def body(path, name, return_type):
            text = extract_typed_function((FW / path).read_text(), name,
                                          return_type)
            return re.sub(r"\s+", " ", text)

        fd_wait = ("header->if_type == ESP_RCP_IF ? "
                   "pdMS_TO_TICKS(ESP_HOSTED_RCP_TX_TIMEOUT_MS) : portMAX_DELAY")
        for name, return_type in (("process_spi_rx", "int"),
                                  ("esp_spi_write", "int32_t")):
            with self.subTest(name=name):
                fn = body("spi_slave_api.c", name, return_type)
                self.assertEqual(fn.count("xQueueSend("), 1)
                self.assertIn("[esp_hosted_spi_queue_priority(header->if_type)]", fn)
                self.assertIn(fd_wait, fn)
                self.assertNotIn("PRIO_Q_", fn)

        hd = body("spi_hd_slave_api.c", "spi_hd_queue_rx_frame", "int")
        self.assertIn("spi_hd_rx_queue[esp_hosted_spi_queue_priority(frame->if_type)]", hd)
        self.assertIn("spi_hd_wait_queue_send(queue, frame)", hd)
        self.assertNotIn("PRIO_Q_", hd)


if __name__ == "__main__":
    unittest.main()
