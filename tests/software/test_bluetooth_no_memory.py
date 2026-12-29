"""A Bluetooth packet of the controller waits for memory, it is not dropped at once."""
import os
import re
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
typedef struct {
    int if_type, if_num, payload_len;
    void *payload, *wlan_buf_handle;
    void (*free_buf_handle)(void *);
} interface_buffer_handle_t;
enum { ESP_OK = 0, ESP_FAIL = -1, pdTRUE = 1, ESP_HCI_IF = 2, PRIO_Q_MID = 1 };
#define ESP_LOGE(tag, ...) ((void)(tag))
static const char BT_TAG[] = "bt";

static int empty_ticks, waited, sent;
static void vTaskDelay(int ticks) { waited += ticks; empty_ticks -= ticks; }
static void *scarce_malloc(size_t len) { return empty_ticks > 0 ? NULL : malloc(len); }
static int send_to_host(int queue, interface_buffer_handle_t *packet)
{
    assert(queue == PRIO_Q_MID && !memcmp(packet->payload, "abc", packet->payload_len));
    packet->free_buf_handle(packet->payload);
    sent++;
    return pdTRUE;
}
#define malloc scarce_malloc
#include "extracted.h"

int main(void)
{
    uint8_t packet[] = "abc";

    assert(host_rcv_pkt(packet, 3) == 0 && sent == 1 && waited == 0);
    empty_ticks = 20;
    assert(host_rcv_pkt(packet, 3) == 0 && sent == 2 && waited == 20);
    empty_ticks = 1000000;
    waited = 0;
    assert(host_rcv_pkt(packet, 3) != 0 && sent == 2 && waited == 1000);
    puts("PASS");
}
"""


class BluetoothNoMemoryTests(unittest.TestCase):
    def test_packet_waits_for_memory(self):
        source = (ROOT / "esp/esp_driver/network_adapter/main/slave_bt.c").read_text()
        code = re.search(r"^static int host_rcv_pkt\(.*?^\}", source, re.M | re.S).group()
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "extracted.h").write_text(code + "\n")
            (Path(tmp) / "harness.c").write_text(HARNESS)
            build = subprocess.run(shlex.split(os.environ.get("CC", "gcc")) + [
                "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-I", tmp,
                tmp + "/harness.c", "-o", tmp + "/test",
            ], capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([tmp + "/test"], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
