"""Exercise the production registry using real public headers and fake backends.

This is native control-flow coverage, not ESP-IDF or peripheral validation.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MAIN = ROOT / "esp/esp_driver/network_adapter/main"

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "interface.h"
#include "esp.h"
#include "hosted_transport_backend.h"

#if CONFIG_ESP_SPI_HOST_INTERFACE
#define TYPE SPI
#define INSERT hosted_spi_insert
#define REMOVE hosted_spi_remove
#define BOOT hosted_spi_boot_event
#define RX_SIZE hosted_spi_rx_buf_size
#define NAME "SPI"
#define WLAN_CAP ESP_WLAN_SPI_SUPPORT
#define BT_CAP ESP_BT_SPI_SUPPORT
#define EXT_CAP ESP_EXT_CAP_TRANSPORT_SPI
#define SIZE 1600
#define CAN_REMOVE 0
#elif CONFIG_ESP_SPI_HD_HOST_INTERFACE
#define TYPE SPI_HD
#define INSERT hosted_spi_hd_insert
#define REMOVE hosted_spi_hd_remove
#define BOOT hosted_spi_hd_boot_event
#define RX_SIZE hosted_spi_hd_rx_buf_size
#define NAME "SPI half-duplex/QIO"
#define WLAN_CAP ESP_WLAN_SPI_SUPPORT
#define BT_CAP ESP_BT_SPI_SUPPORT
#define EXT_CAP ESP_EXT_CAP_TRANSPORT_SPI
#define SIZE 1600
#define CAN_REMOVE 1
#elif CONFIG_ESP_SDIO_HOST_INTERFACE
#define TYPE SDIO
#define INSERT hosted_sdio_insert
#define REMOVE hosted_sdio_remove
#define BOOT hosted_sdio_boot_event
#define RX_SIZE hosted_sdio_rx_buf_size
#define NAME "SDIO"
#define WLAN_CAP ESP_WLAN_SDIO_SUPPORT
#define BT_CAP ESP_BT_SDIO_SUPPORT
#define EXT_CAP ESP_EXT_CAP_TRANSPORT_SDIO
#define SIZE 3584
#define CAN_REMOVE 0
#elif CONFIG_ESP_USB_HOST_INTERFACE
#define TYPE USB
#define INSERT hosted_usb_insert
#define REMOVE hosted_usb_remove
#define BOOT hosted_usb_boot_event
#define RX_SIZE hosted_usb_rx_buf_size
#define NAME "USB"
#define WLAN_CAP ESP_WLAN_USB_SUPPORT
#define BT_CAP ESP_BT_USB_SUPPORT
#define EXT_CAP ESP_EXT_CAP_TRANSPORT_USB
#define SIZE 16384
#define CAN_REMOVE 1
#endif

static int inserts, inits, removes, deinits, boots;
static bool fail_init, fail_insert;
static bool active;
static interface_handle_t handle;

static int callback(uint8_t val) { return val; }
static interface_handle_t *init(void)
{
    ++inits;
    assert(interface_initialize_driver() == NULL);
    assert(send_bootup_event_to_host(1, 2) == ESP_ERR_INVALID_STATE);
    assert(esp_hosted_transport_rx_buf_size() == 0);
    if (fail_init)
        return NULL;
    active = true;
    return &handle;
}
static void deinit(interface_handle_t *h)
{
    assert(h == &handle);
    assert(active);
    active = false;
    ++deinits;
}
static if_ops_t ops = { .init = init, .deinit = deinit };
static interface_context_t context = { .type = TYPE, .if_ops = &ops };
interface_context_t *INSERT(int (*cb)(uint8_t))
{
    ++inserts;
    assert(cb == callback);
    return fail_insert ? NULL : &context;
}
int REMOVE(void)
{
    ++removes;
    /* Backend remove only releases registration; registry owns deinit. */
    assert(!active);
    return ESP_OK;
}
uint32_t RX_SIZE(void)
{
    return SIZE;
}
esp_err_t BOOT(uint32_t cap, uint32_t ext_cap)
{
    ++boots;
    assert(active);
    assert(cap == 0x12345678 && ext_cap == 0x87654321);
    return ESP_FAIL; /* Verify backend status propagates unmodified. */
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    int scenario = atoi(argv[1]);
    transport_layer other = TYPE == SPI ? USB : SPI;

    assert(interface_selected_transport() == HOSTED_TRANSPORT_UNSELECTED);
    assert(strcmp(interface_transport_name(), "none") == 0);
    assert(interface_transport_wlan_capability() == 0);
    assert(interface_transport_bt_capability() == 0);
    assert(interface_transport_ext_capability() == 0);
    assert(esp_hosted_transport_rx_buf_size() == 0);
    assert(interface_initialize_driver() == NULL);
    assert(interface_remove_driver() == ESP_OK);
    assert(interface_select_transport(other) == ESP_ERR_NOT_SUPPORTED);
    assert(interface_select_transport((transport_layer)254) == ESP_ERR_NOT_SUPPORTED);
    assert(interface_insert_driver_for_transport(other, callback) == NULL);
    assert(interface_insert_driver(NULL) == NULL);
    assert(inserts == 0);
    assert(interface_select_default_transport() == ESP_OK);
    assert(interface_select_transport(TYPE) == ESP_OK);
    assert(interface_selected_transport() == TYPE);
    assert(strcmp(interface_transport_name(), NAME) == 0);
    assert(interface_select_transport(other) == ESP_ERR_INVALID_STATE);
    assert(interface_transport_wlan_capability() == WLAN_CAP);
    assert(interface_transport_bt_capability() == BT_CAP);
    assert(interface_transport_ext_capability() == EXT_CAP);
    assert(send_bootup_event_to_host(1, 2) == ESP_ERR_INVALID_STATE);

    if (scenario == 3) {
        fail_insert = true;
        assert(interface_insert_driver(callback) == NULL);
        assert(interface_insert_driver(callback) == NULL);
        assert(inserts == 1 && inits == 0 && removes == 0);
        assert(interface_select_transport(TYPE) == ESP_ERR_INVALID_STATE);
        assert(interface_transport_wlan_capability() == 0);
        assert(interface_transport_bt_capability() == 0);
        assert(interface_transport_ext_capability() == 0);
        assert(interface_selected_transport() == TYPE);
        return 0;
    }
    assert(interface_insert_driver(callback) == &context);
    assert(interface_insert_driver(callback) == NULL);
    assert(inserts == 1);
    if (scenario == 2) {
        assert(interface_remove_driver() == ESP_OK);
        assert(inits == 0 && removes == 1 && deinits == 0);
        assert(interface_insert_driver(callback) == NULL);
        assert(interface_select_transport(TYPE) == ESP_ERR_INVALID_STATE);
        assert(interface_transport_ext_capability() == 0);
        return 0;
    }

    fail_init = scenario == 1;
    assert(interface_initialize_driver() == (fail_init ? NULL : &handle));
    assert(interface_initialize_driver() == NULL);
    assert(interface_insert_driver(callback) == NULL);
    assert(inits == 1 && inserts == 1);
    if (fail_init) {
        assert(interface_select_transport(TYPE) == ESP_ERR_INVALID_STATE);
        assert(interface_transport_wlan_capability() == 0);
        assert(interface_transport_bt_capability() == 0);
        assert(interface_transport_ext_capability() == 0);
        assert(esp_hosted_transport_rx_buf_size() == 0);
        assert(send_bootup_event_to_host(1, 2) == ESP_ERR_INVALID_STATE);
        assert(interface_remove_driver() == ESP_OK);
        assert(boots == 0 && deinits == 0 && removes == 1);
    } else {
        assert(esp_hosted_transport_rx_buf_size() == SIZE);
        assert(interface_select_transport(TYPE) == ESP_OK);
        assert(interface_transport_wlan_capability() == WLAN_CAP);
        assert(send_bootup_event_to_host(0x12345678, 0x87654321) == ESP_FAIL);
        assert(send_bootup_event_to_host(0x12345678, 0x87654321) == ESP_FAIL);
        assert(boots == 2);
        assert(interface_remove_driver() == (CAN_REMOVE ? ESP_OK : ESP_ERR_NOT_SUPPORTED));
        assert(deinits == CAN_REMOVE && removes == CAN_REMOVE);
        assert(esp_hosted_transport_rx_buf_size() == (CAN_REMOVE ? 0 : SIZE));
        assert(interface_select_transport(TYPE) ==
               (CAN_REMOVE ? ESP_ERR_INVALID_STATE : ESP_OK));
        assert(interface_transport_bt_capability() == (CAN_REMOVE ? 0 : BT_CAP));
    }
    assert(interface_selected_transport() == TYPE);
    assert(strcmp(interface_transport_name(), NAME) == 0);
    assert(interface_select_transport(other) == ESP_ERR_INVALID_STATE);
    assert(interface_insert_driver(callback) == NULL);
    if (!active) {
        assert(interface_remove_driver() == ESP_OK);
        assert(removes == 1);
        assert(send_bootup_event_to_host(1, 2) == ESP_ERR_INVALID_STATE);
    }
    return 0;
}
"""

TRANSPORTS = ("SPI", "SPI_HD", "SDIO", "USB")


class TransportRegistryTests(unittest.TestCase):
    def compile_and_run(self, selected, valid=True):
        with tempfile.TemporaryDirectory() as tmp:
            stub = Path(tmp)
            (stub / "freertos").mkdir()
            (stub / "driver").mkdir()
            (stub / "freertos/FreeRTOS.h").write_text(
                "#include <stdint.h>\ntypedef uint32_t TickType_t;\n")
            (stub / "driver/sdio_slave.h").write_text(
                "typedef void *sdio_slave_buf_handle_t;\n")
            (stub / "esp_err.h").write_text(
                "typedef int esp_err_t;\n#define ESP_OK 0\n"
                "#define ESP_FAIL -1\n#define ESP_ERR_INVALID_STATE 0x103\n"
                "#define ESP_ERR_NOT_SUPPORTED 0x106\n")
            (stub / "sdkconfig.h").write_text(
                "\n".join(f"#define CONFIG_ESP_{bus}_HOST_INTERFACE 1"
                          for bus in selected) +
                "\n#define CONFIG_SOC_SDIO_SLAVE_SUPPORTED 1\n")
            harness = stub / "harness.c"
            harness.write_text(HARNESS)
            binary = stub / "registry"
            proc = subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                 "-I", str(stub), "-I", str(MAIN / "include"),
                 str(MAIN / "hosted_transport_registry.c"), str(harness),
                 "-o", str(binary)], capture_output=True, text=True, check=False)
            if not valid:
                self.assertNotEqual(proc.returncode, 0)
                self.assertIn("Exactly one Hosted transport", proc.stderr)
                return
            self.assertEqual(proc.returncode, 0, proc.stderr)
            for scenario in range(4):
                subprocess.run([str(binary), str(scenario)], check=True, timeout=5)

    def test_single_transport_matrix(self):
        for transport in TRANSPORTS:
            with self.subTest(transport=transport):
                self.compile_and_run((transport,))

    def test_invalid_build_selection(self):
        self.compile_and_run((), valid=False)
        self.compile_and_run(("SPI", "SDIO"), valid=False)
