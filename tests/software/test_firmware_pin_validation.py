"""Compile the firmware pin validator with representative GPIO configurations.

Stub headers use the GPIO and UART capabilities from the pinned ESP-IDF.
These tests cover configuration checks, not firmware or board operation.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
INCLUDE = ROOT / "esp/esp_driver/network_adapter/main/include"
CC = shutil.which("cc")

SPI = {
    "CONFIG_IDF_TARGET_ESP32C5": 1,
    "CONFIG_ESP_SPI_HOST_INTERFACE": 1,
    "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT": 1,
    "CONFIG_ESP_HOSTED_SPI_GPIO_CS": 13,
    "CONFIG_ESP_HOSTED_SPI_GPIO_SCLK": 9,
    "CONFIG_ESP_HOSTED_SPI_GPIO_MOSI": 10,
    "CONFIG_ESP_HOSTED_SPI_GPIO_MISO": 8,
    "CONFIG_ESP_SPI_GPIO_HANDSHAKE": 23,
    "CONFIG_ESP_SPI_GPIO_DATA_READY": 24,
}
HCI = {"BLUETOOTH_UART": 1, "BT_TX_PIN": 0, "BT_RX_PIN": 1,
       "BT_UART_FLOWCTRL": 0}


# CS, CLK, MOSI, MISO, Handshake, Data Ready
SPI_PINS = {
    "ESP32": (13, 14, 15, 2, 21, 22),
    "ESP32C2": (10, 6, 7, 2, 3, 1),
    "ESP32C3": (10, 6, 7, 2, 8, 3),
    "ESP32C5": (13, 9, 10, 8, 23, 24),
    "ESP32C6": (23, 19, 18, 20, 7, 6),
    "ESP32C61": (23, 26, 25, 27, 6, 5),
    "ESP32S2": (10, 12, 11, 13, 2, 4),
    "ESP32S3": (10, 12, 11, 13, 2, 4),
    "ESP32S31": (23, 20, 21, 22, 3, 18),
}
# CS, CLK, D0-D3, Data Ready
QSPI_PINS = {
    "ESP32C2": (10, 6, 7, 2, 5, 4, 1),
    "ESP32C3": (10, 6, 7, 2, 5, 4, 3),
    "ESP32C5": (13, 9, 10, 8, 7, 14, 24),
    "ESP32C6": (23, 19, 18, 20, 21, 22, 6),
    "ESP32C61": (23, 26, 25, 27, 28, 22, 5),
    "ESP32S2": (10, 12, 11, 13, 14, 9, 4),
    "ESP32S3": (10, 12, 11, 13, 14, 9, 4),
    "ESP32S31": (23, 20, 21, 22, 25, 24, 18),
}
# CLK, CMD, DAT0-DAT3, Host Wake, Card Detect
SDIO_PINS = {
    "ESP32": (14, 15, 2, 4, 12, 13, 22, 21),
    "ESP32C5": (9, 10, 8, 7, 14, 13, 6, 4),
    "ESP32C6": (19, 18, 20, 21, 22, 23, 6, 7),
    "ESP32C61": (26, 25, 27, 28, 22, 23, 5, 6),
}
UART0_PINS = {
    "ESP32": (1, 3), "ESP32C2": (20, 19), "ESP32C3": (21, 20),
    "ESP32C5": (11, 12), "ESP32C6": (16, 17), "ESP32C61": (11, 10),
    "ESP32S2": (43, 44), "ESP32S3": (43, 44), "ESP32S31": (58, 59),
}


# Pinned ESP-IDF v6.1 soc_caps.h: GPIO count, unavailable pins,
# input-only pins, high-performance UART count. No module-specific claims.
SOC_CAPS = {
    "ESP32": (40, (24, 28, 29, 30, 31), (34, 35, 36, 37, 38, 39), 3),
    "ESP32C2": (21, (), (), 2),
    "ESP32C3": (22, (), (), 2),
    "ESP32C5": (29, (), (), 2),
    "ESP32C6": (31, (), (), 2),
    "ESP32C61": (30, (), (), 3),
    "ESP32S2": (47, (22, 23, 24, 25), (46,), 2),
    "ESP32S3": (49, (22, 23, 24, 25), (), 3),
    "ESP32S31": (62, (29, 41), (), 4),
}


def transport_configs():
    for target, pins in SPI_PINS.items():
        keys = ("ESP_HOSTED_SPI_GPIO_CS", "ESP_HOSTED_SPI_GPIO_SCLK",
                "ESP_HOSTED_SPI_GPIO_MOSI", "ESP_HOSTED_SPI_GPIO_MISO",
                "ESP_SPI_GPIO_HANDSHAKE", "ESP_SPI_GPIO_DATA_READY")
        yield target, "SPI", {
            "CONFIG_IDF_TARGET_" + target: 1,
            "CONFIG_ESP_SPI_HOST_INTERFACE": 1,
            "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT": 1,
            **{"CONFIG_" + k: v for k, v in zip(keys, pins)},
            **({"CONFIG_ESP_SPI_CONTROLLER": 2} if target == "ESP32" else {}),
        }
    for target, pins in QSPI_PINS.items():
        keys = ("CS", "CLK", "D0", "D1", "D2", "D3", "DATA_READY")
        yield target, "QSPI", {
            "CONFIG_IDF_TARGET_" + target: 1,
            "CONFIG_ESP_SPI_HD_HOST_INTERFACE": 1,
            "CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_BOOT_COMPAT": 1,
            **{"CONFIG_ESP_SPI_HD_GPIO_" + k: v for k, v in zip(keys, pins)},
        }
    for target, pins in SDIO_PINS.items():
        yield target, "SDIO", {
            "CONFIG_IDF_TARGET_" + target: 1,
            "CONFIG_ESP_SDIO_HOST_INTERFACE": 1,
            "CONFIG_HOST_WAKEUP_GPIO": pins[6],
            "CONFIG_SDIO_CARD_DETECTION_PIN_SUPPORT": 1,
            "CONFIG_SDIO_CD_PIN_GPIO": pins[7],
        }
    yield "ESP32S3", "USB", {
        "CONFIG_IDF_TARGET_ESP32S3": 1, "CONFIG_ESP_USB_HOST_INTERFACE": 1,
    }
    yield "ESP32S31", "USB", {
        "CONFIG_IDF_TARGET_ESP32S31": 1, "CONFIG_ESP_USB_HOST_INTERFACE": 1,
    }


def hci_pins(target, mode):
    return {
        "ESP32": (18, 19, 23, 25),
        "ESP32C2": (0, 18),
        "ESP32C3": (0, 1, 18, 19),
        "ESP32C5": (0, 1, *{"SPI": (4, 6), "SDIO": (23, 24),
                           "QSPI": (4, 6)}.get(mode, (4, 6))),
        "ESP32C6": (0, 1, 2, 3),
        "ESP32C61": (0, 1, 24, 29),
        "ESP32S3": (17, 21, 18, 38),
        "ESP32S31": (13, 12, 14, 15),
    }.get(target, ())


def hci_config(target, pins=None, flow=False):
    config = {"CONFIG_BT_ENABLED": 1}
    if target == "ESP32":
        hosted, uart = "BTDM_CTRL_HCI_MODE_VHCI", "BTDM_CTRL_HCI_MODE_UART_H4"
        prefix = "ESP_HOSTED_BT_HCI_UART_"
        port = "BTDM_CTRL_HCI_UART_NO"
        flow_key = "BTDM_CTRL_HCI_UART_FLOW_CTRL_EN"
    elif target in ("ESP32C3", "ESP32S3"):
        hosted, uart = "BT_CTRL_HCI_MODE_VHCI", "BT_CTRL_HCI_MODE_UART_H4"
        prefix = "ESP_HOSTED_BT_HCI_UART_"
        port = None
        flow_key = prefix + "FLOWCTRL"
    elif target == "ESP32S31":
        hosted, uart = "BT_CTRL_HCI_INTERFACE_USE_RAM", "BT_CTRL_HCI_INTERFACE_USE_UART"
        prefix = "BT_CTRL_HCI_UART_"
        port = prefix + "PORT"
        flow_key = prefix + "FLOWCTRL"
    else:
        hosted, uart = "BT_LE_HCI_INTERFACE_USE_RAM", "BT_LE_HCI_INTERFACE_USE_UART"
        prefix = "BT_LE_HCI_UART_"
        port = prefix + "PORT"
        flow_key = prefix + "FLOWCTRL"
    if pins is None:
        config["CONFIG_" + hosted] = 1
        return config
    config["CONFIG_" + uart] = 1
    if port:
        config["CONFIG_" + port] = 1
    if flow:
        config["CONFIG_" + flow_key] = 1
    for name, pin in zip(("TX", "RX", "RTS", "CTS"), pins):
        config["CONFIG_" + prefix + name + "_PIN"] = pin
    return config


@unittest.skipUnless(CC, "C compiler required")
class PinValidationTests(unittest.TestCase):
    def compile(self, config, error=None, *, hci_check=None):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = next(k.removeprefix("CONFIG_IDF_TARGET_") for k in config
                          if k.startswith("CONFIG_IDF_TARGET_"))
            tx, rx = UART0_PINS[target]
            count, unavailable, input_only, uart_count = SOC_CAPS[target]
            gpio_mask = ((1 << count) - 1) & ~sum(1 << p for p in unavailable)
            output_mask = gpio_mask & ~sum(1 << p for p in input_only)
            (root / "driver").mkdir()
            (root / "soc").mkdir()
            (root / "esp_private").mkdir()
            (root / "esp_private/periph_ctrl.h").touch()
            (root / "driver/uart.h").write_text("#define UART_PIN_NO_CHANGE (-1)\n")
            (root / "esp_idf_version.h").write_text(
                "#define ESP_IDF_VERSION 60100\n"
                "#define ESP_IDF_VERSION_VAL(a,b,c) ((a)*10000+(b)*100+(c))\n"
            )
            (root / "sdkconfig.h").write_text(
                "\n".join(f"#define {k} {v}" for k, v in config.items()) + "\n"
            )
            (root / "driver/gpio.h").write_text(
                f"#define GPIO_IS_VALID_GPIO(p) ((p) >= 0 && (p) < {count} "
                f"&& ((0x{gpio_mask:x}ULL >> ((p) & 63)) & 1))\n"
                f"#define GPIO_IS_VALID_OUTPUT_GPIO(p) (GPIO_IS_VALID_GPIO(p) "
                f"&& ((0x{output_mask:x}ULL >> ((p) & 63)) & 1))\n"
            )
            (root / "soc/uart_pins.h").write_text(
                f"#define U0TXD_GPIO_NUM {tx}\n#define U0RXD_GPIO_NUM {rx}\n"
            )
            lp_uart = target in ("ESP32C5", "ESP32C6")
            if lp_uart:
                with (root / "soc/uart_pins.h").open("a") as pins:
                    pins.write("#define LP_U0TXD_GPIO_NUM 5\n#define LP_U0RXD_GPIO_NUM 4\n")
            (root / "soc/soc_caps.h").write_text(
                f"#define SOC_UART_HP_NUM {uart_count}\n"
                f"#define SOC_UART_NUM {uart_count + int(lp_uart)}\n"
            )
            slot = 1 if target == "ESP32" else 0
            (root / "soc/sdio_slave_pins.h").write_text(
                "\n".join(
                    f"#define SDIO_SLAVE_SLOT{slot}_IOMUX_PIN_NUM_{signal} {pin}"
                    for signal, pin in zip(
                        ("CLK", "CMD", "D0", "D1", "D2", "D3"),
                        SDIO_PINS.get(target, (0,) * 8)[:6],
                    )
                ) + "\n"
            )
            source = root / "check.c"
            if hci_check is None:
                # Isolate the pin-ownership checks from the HCI selector.
                source.write_text(
                    '#define __SLAVE_BT_H__\n#include "esp_hosted_pin_validate.h"\n'
                )
            else:
                source.write_text(
                    '#include <stdint.h>\ntypedef int esp_err_t;\n'
                    '#include "esp_hosted_pin_validate.h"\n' + hci_check
                )
            proc = subprocess.run(
                [CC, "-std=c11", "-fsyntax-only", "-I", str(root),
                 "-I", str(INCLUDE), str(source)],
                text=True, capture_output=True, check=False,
            )
            if error:
                self.assertNotEqual(proc.returncode, 0, proc.stderr)
                self.assertIn(error, proc.stderr)
            else:
                self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_transport_selection(self):
        self.compile({"CONFIG_IDF_TARGET_ESP32C5": 1},
                     "Select exactly one Hosted transport")
        self.compile(SPI | {"CONFIG_ESP_SDIO_HOST_INTERFACE": 1},
                     "Select exactly one Hosted transport")

    def test_pin_profile_selection(self):
        self.compile(SPI | {"CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_CUSTOM": 1},
                     "Select exactly one SPI pin assignment")
        self.compile(SPI | {"CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT": 0},
                     "Select exactly one SPI pin assignment")
        qspi = next(c for t, m, c in transport_configs()
                    if t == "ESP32C5" and m == "QSPI")
        self.compile(qspi | {"CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_CUSTOM": 1},
                     "Select exactly one SPI-HD pin assignment")
        self.compile(qspi | {"CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_BOOT_COMPAT": 0},
                     "Select exactly one SPI-HD pin assignment")

    def test_esp32_spi_controller(self):
        spi = next(c for t, m, c in transport_configs()
                   if t == "ESP32" and m == "SPI")
        self.compile(spi | {"CONFIG_ESP_SPI_CONTROLLER": 3},
                     "ESP32 default SPI pin assignment requires SPI2")
        custom = spi | {"CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT": 0,
                        "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_CUSTOM": 1}
        self.compile(custom | {"CONFIG_ESP_SPI_CONTROLLER": 3})
        self.compile(custom | {"CONFIG_ESP_SPI_CONTROLLER": 1},
                     "ESP32 SPI controller must be SPI2 or SPI3")

    def test_gpio_and_uart_capabilities(self):
        self.compile(SPI | HCI | {"BT_TX_PIN": 29},
                     "Bluetooth HCI UART TX must be a valid output GPIO")
        self.compile(SPI | HCI | {"BLUETOOTH_UART": 2},
                     "Bluetooth HCI requires an available UART other than UART0")
        esp32 = next(c for t, m, c in transport_configs()
                     if t == "ESP32" and m == "SPI")
        custom = esp32 | {"CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT": 0,
                          "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_CUSTOM": 1}
        self.compile(custom | {"CONFIG_ESP_SPI_GPIO_DATA_READY": 34},
                     "SPI Data Ready must be a valid output GPIO")
        self.compile(custom | {"CONFIG_ESP_HOSTED_SPI_GPIO_MOSI": 24},
                     "SPI MOSI must be a valid input GPIO")

    def test_hci_uart_zero(self):
        self.compile(SPI | HCI | {"BLUETOOTH_UART": 0},
                     "Bluetooth HCI requires an available UART other than UART0")

    def test_shared_spi_qspi_wiring(self):
        for target, qspi in QSPI_PINS.items():
            with self.subTest(target=target):
                spi = SPI_PINS[target]
                self.assertEqual(spi[:4], qspi[:4])
                self.assertEqual(spi[5], qspi[6])
                self.assertNotIn(spi[4], qspi)
                self.assertEqual(len(set(qspi + (spi[4],))), 8)
                if hci_pins(target, "SPI"):
                    self.assertEqual(hci_pins(target, "SPI"),
                                     hci_pins(target, "QSPI"))
                    self.assertTrue(set(hci_pins(target, "SPI")).isdisjoint(
                        qspi + (spi[4],)))

    def test_all_default_transports(self):
        for target, mode, config in transport_configs():
            with self.subTest(target=target, transport=mode):
                self.compile(config | {"CONFIG_ESP_CONSOLE_UART": 1,
                                       "CONFIG_ESP_CONSOLE_UART_NUM": 0})

    def test_all_hci_uart_defaults(self):
        for target, mode, config in transport_configs():
            pins = hci_pins(target, mode)
            if not pins:
                continue
            for flow in (False, True) if len(pins) == 4 else (False,):
                with self.subTest(target=target, transport=mode, flow=flow):
                    check = (
                        '#if defined(BLUETOOTH_HCI) || !defined(BLUETOOTH_UART)\n'
                        '#error "Expected dedicated HCI UART"\n#endif\n'
                        '_Static_assert(BLUETOOTH_UART == 1, "UART port");\n'
                        f'_Static_assert(BT_TX_PIN == {pins[0]}, "TX");\n'
                        f'_Static_assert(BT_RX_PIN == {pins[1]}, "RX");\n'
                        f'_Static_assert(BT_UART_FLOWCTRL == {int(flow)}, "flow");\n'
                        f'_Static_assert(BT_UART_RTS_ARG == {pins[2] if flow else -1}, "RTS");\n'
                        f'_Static_assert(BT_UART_CTS_ARG == {pins[3] if flow else -1}, "CTS");\n'
                    )
                    self.compile(config | hci_config(target, pins, flow),
                                 hci_check=check)

    def test_bluetooth_requires_hci_backend(self):
        self.compile(SPI | {"CONFIG_BT_ENABLED": 1},
                     "Bluetooth requires exactly one Hosted HCI or dedicated UART backend",
                     hci_check="")

    def test_all_hosted_hci_defaults(self):
        for target, mode, config in transport_configs():
            if not hci_pins(target, mode):
                continue
            with self.subTest(target=target, transport=mode):
                self.compile(config | hci_config(target), hci_check=(
                    '#if !defined(BLUETOOTH_HCI) || defined(BLUETOOTH_UART)\n'
                    '#error "Expected Hosted HCI"\n#endif\n'
                ))

    def test_duplicate_qspi_pin(self):
        config = next(c for t, m, c in transport_configs()
                      if t == "ESP32C5" and m == "QSPI")
        self.compile(config | {"CONFIG_ESP_SPI_HD_GPIO_D3": 7},
                     "SPI-HD bus and Data Ready GPIOs must be unique")

    def test_custom_pin_assignment(self):
        config = SPI | {"CONFIG_ESP_SPI_GPIO_DATA_READY": 25}
        self.compile(config, "boot-compatible SPI profile")
        self.compile(config | {"CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT": 0,
                               "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_CUSTOM": 1})

    def test_console_on_download_strap(self):
        self.compile(SPI | {
            "CONFIG_ESP_CONSOLE_UART": 1, "CONFIG_ESP_CONSOLE_UART_NUM": 0,
            "CONFIG_ESP_CONSOLE_UART_CUSTOM": 1,
            "CONFIG_ESP_CONSOLE_UART_TX_GPIO": 26,
            "CONFIG_ESP_CONSOLE_UART_RX_GPIO": 12,
        })

    def test_sdio_wake_on_download_strap(self):
        config = next(c for t, m, c in transport_configs()
                      if t == "ESP32C5" and m == "SDIO")
        self.compile(config | {"CONFIG_HOST_WAKEUP_GPIO": 26,
                               "CONFIG_SDIO_CD_PIN_GPIO": 27})

    def test_usb_otg_console_conflict(self):
        self.compile({
            "CONFIG_IDF_TARGET_ESP32S31": 1,
            "CONFIG_ESP_USB_HOST_INTERFACE": 1,
            "CONFIG_ESP_CONSOLE_USB_CDC": 1,
        }, "Hosted USB requires exclusive use of the USB OTG peripheral")

    def test_s3_usb_phy_ownership(self):
        config = {"CONFIG_IDF_TARGET_ESP32S3": 1,
                  "CONFIG_ESP_USB_HOST_INTERFACE": 1}
        self.compile(config)
        for key in ("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG",
                    "CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG",
                    "CONFIG_USJ_ENABLE_USB_SERIAL_JTAG"):
            with self.subTest(key=key):
                self.compile(config | {key: 1},
                             "Hosted USB requires exclusive use of the S3 internal USB PHY")
        self.compile(config | {"CONFIG_ESP_CONSOLE_USB_CDC": 1},
                     "Hosted USB requires exclusive use of the USB OTG peripheral")
        self.compile(config | HCI | {"BT_RX_PIN": 19},
                     "Bluetooth HCI UART pin conflicts with USB OTG D-")
        self.compile(config | HCI | {"BT_UART_FLOWCTRL": 1,
                                     "BT_RTS_PIN": 18, "BT_CTS_PIN": 20},
                     "Bluetooth HCI UART flow-control pin conflicts with USB OTG D+")

    def test_hci_flow_control_overlap(self):
        self.compile(SPI | HCI | {
            "BT_UART_FLOWCTRL": 1, "BT_RTS_PIN": 24, "BT_CTS_PIN": 6,
        }, "Bluetooth HCI UART flow-control pin conflicts with SPI Data Ready")

    def test_canonical_spi_and_hci(self):
        self.compile(SPI | HCI)

    def test_missing_bus_gpio(self):
        config = SPI.copy()
        del config["CONFIG_ESP_HOSTED_SPI_GPIO_CS"]
        self.compile(config, "CONFIG_ESP_HOSTED_SPI_GPIO_CS")

    def test_duplicate_spi_sideband(self):
        self.compile(SPI | {"CONFIG_ESP_SPI_GPIO_DATA_READY": 23},
                     "SPI bus, Handshake and Data Ready GPIOs must be unique")

    def test_reuse_rom_only_lanes(self):
        self.compile(SPI | HCI | {"BT_TX_PIN": 7, "BT_RX_PIN": 14})
        for target, mode, config in transport_configs():
            if target == "ESP32C5" and mode in ("SDIO", "QSPI"):
                self.compile(config | HCI | {"BT_RX_PIN": 14},
                             "Bluetooth HCI UART pin conflicts with")

    def test_hci_on_download_strap(self):
        self.compile(SPI | HCI | {"BT_RX_PIN": 26})

    def test_custom_spi_sideband_handoff(self):
        custom = SPI | {"CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT": 0,
                        "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_CUSTOM": 1}
        self.compile(custom | {"CONFIG_ESP_SPI_GPIO_HANDSHAKE": 25,
                               "CONFIG_ESP_SPI_GPIO_DATA_READY": 26})
        self.compile(custom | {"CONFIG_ESP_SPI_GPIO_HANDSHAKE": 7,
                               "CONFIG_ESP_SPI_GPIO_DATA_READY": 14})
        self.compile(custom | {"CONFIG_ESP_SPI_GPIO_DATA_READY": 8},
                     "SPI bus, Handshake and Data Ready GPIOs must be unique")

    def test_lp_thread_uart(self):
        for target in ("ESP32C5", "ESP32C6"):
            for mode in ("SPI", "QSPI", "SDIO"):
                config = next(c for t, m, c in transport_configs()
                              if t == target and m == mode)
                # Card detect is optional; C5 GPIO4 is the LP UART RX.
                config = config | {"CONFIG_SDIO_CARD_DETECTION_PIN_SUPPORT": 0}
                thread = {
                    "CONFIG_ESP_THREAD_RCP_UART": 1,
                    "CONFIG_ESP_THREAD_RCP_UART_PORT": 2,
                    "CONFIG_ESP_THREAD_RCP_UART_TX_PIN": 5,
                    "CONFIG_ESP_THREAD_RCP_UART_RX_PIN": 4,
                }
                with self.subTest(target=target, mode=mode):
                    self.compile(config | thread)
                    self.compile(config | thread | hci_config(target, hci_pins(target, mode)), hci_check="")
                    self.compile(config | thread | {"CONFIG_ESP_THREAD_RCP_UART_TX_PIN": 4},
                                 "Thread RCP UART TX and RX must use different GPIOs")
                    self.compile(config | thread | {"CONFIG_ESP_THREAD_RCP_UART_RX_PIN": 3},
                                 "Thread RCP LP UART must use its fixed TX/RX GPIOs")
                    self.compile(config | thread | {"CONFIG_ESP_THREAD_RCP_UART_PORT": 3},
                                 "Thread RCP UART port is not available")
                    self.compile(config | thread | hci_config(target, hci_pins(target, mode)) |
                                 {"CONFIG_ESP_THREAD_RCP_UART_PORT": 1},
                                 "Bluetooth HCI UART and Thread RCP UART must use different UART controllers", hci_check="")
                    if target == "ESP32C5" and mode != "SDIO":
                        self.compile(config | thread | hci_config(target, hci_pins(target, mode), True),
                                     "Bluetooth HCI UART flow-control pin conflicts", hci_check="")
                    else:
                        self.compile(config | thread | hci_config(target, hci_pins(target, mode), True), hci_check="")

    def test_thread_on_download_strap(self):
        config = next(c for t, m, c in transport_configs()
                      if t == "ESP32S31" and m == "USB")
        self.compile(config | {"CONFIG_ESP_THREAD_RCP_UART": 1,
                               "CONFIG_ESP_THREAD_RCP_UART_PORT": 2,
                               "CONFIG_ESP_THREAD_RCP_UART_TX_PIN": 60,
                               "CONFIG_ESP_THREAD_RCP_UART_RX_PIN": 61})

    def test_external_crystal_conflict(self):
        self.compile(SPI | HCI | {"CONFIG_RTC_CLK_SRC_EXT_CRYS": 1},
                     "active external 32 kHz RTC crystal pins")

    def test_usb_serial_jtag_conflict(self):
        self.compile(SPI | {"CONFIG_USJ_ENABLE_USB_SERIAL_JTAG": 1},
                     "active USB console")

    def test_console_uart_conflict(self):
        self.compile(SPI | HCI | {"CONFIG_ESP_CONSOLE_UART": 1,
                                  "CONFIG_ESP_CONSOLE_UART_NUM": 1},
                     "cannot use the console UART controller")

    def test_missing_thread_pins(self):
        self.compile({"CONFIG_IDF_TARGET_ESP32S31": 1,
                      "CONFIG_ESP_USB_HOST_INTERFACE": 1,
                      "CONFIG_ESP_THREAD_RCP_UART": 1,
                      "CONFIG_ESP_THREAD_RCP_UART_PORT": 2,
                      "CONFIG_ESP_THREAD_RCP_UART_TX_PIN": -1,
                      "CONFIG_ESP_THREAD_RCP_UART_RX_PIN": -1},
                     "Thread RCP UART requires explicit TX and RX GPIOs")

    def test_thread_hci_controller_conflict(self):
        config = {
            "CONFIG_IDF_TARGET_ESP32S31": 1,
            "CONFIG_ESP_USB_HOST_INTERFACE": 1,
            "CONFIG_ESP_THREAD_RCP_UART": 1,
            "CONFIG_ESP_THREAD_RCP_UART_PORT": 1,
            "CONFIG_ESP_THREAD_RCP_UART_TX_PIN": 16,
            "CONFIG_ESP_THREAD_RCP_UART_RX_PIN": 17,
            "BLUETOOTH_UART": 1,
            "BT_TX_PIN": 13,
            "BT_RX_PIN": 12,
            "BT_UART_FLOWCTRL": 0,
        }
        self.compile(config,
                     "Bluetooth HCI UART and Thread RCP UART must use different UART controllers")
        self.compile(config | {"CONFIG_ESP_THREAD_RCP_UART_PORT": 2})

    def test_sdio_optional_gpio_conflict(self):
        config = {"CONFIG_IDF_TARGET_ESP32C5": 1,
                  "CONFIG_ESP_SDIO_HOST_INTERFACE": 1,
                  "CONFIG_HOST_WAKEUP_GPIO": 6,
                  "CONFIG_SDIO_CARD_DETECTION_PIN_SUPPORT": 1,
                  "CONFIG_SDIO_CD_PIN_GPIO": 4}
        self.compile(config)
        self.compile(config | {"CONFIG_SDIO_CD_PIN_GPIO": 6},
                     "SDIO Card Detect conflicts with SDIO bus or Host Wake")


if __name__ == "__main__":
    unittest.main()
