"""Check that the build stops if the sdkconfig was made for other pins."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "esp/esp_driver/network_adapter"
SCRIPT = APP / "cmake/legacy_pin_config.cmake"
KCONFIG = APP / "main/Kconfig.projbuild"
CMAKE = shutil.which("cmake")
SPI = "CONFIG_ESP_SPI_HOST_INTERFACE=y"
SPI_HD = "CONFIG_ESP_SPI_HD_HOST_INTERFACE=y"
SDIO = "CONFIG_ESP_SDIO_HOST_INTERFACE=y"
CURRENT = "CONFIG_ESP_HOSTED_WIFI_ENABLED=y"
DEFAULT_PINS = "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT=y"


@unittest.skipUnless(CMAKE, "cmake not available")
class LegacyPinConfigTest(unittest.TestCase):
    def run_script(self, target, *lines, stops=False):
        """Return the messages; self.before and self.after are the sdkconfig."""
        with tempfile.TemporaryDirectory() as tmp:
            sdkconfig = Path(tmp) / "sdkconfig"
            self.before = "\n".join((f'CONFIG_IDF_TARGET="{target}"',) + lines) + "\n"
            sdkconfig.write_text(self.before)
            run = subprocess.run([CMAKE, f"-DESP_HOSTED_SDKCONFIG={sdkconfig}", "-P", str(SCRIPT)],
                                 capture_output=True, text=True)
            self.after = sdkconfig.read_text()
        text = " ".join(run.stderr.split())
        self.assertEqual(run.returncode != 0, stops, text)
        self.assertEqual("THE PIN LAYOUT HAS CHANGED" in text, stops)
        if stops:
            self.assertEqual(self.after, self.before)
            self.assertIn(f"idf.py set-target {target}", text)
        return text

    def assert_moves(self, text, *moves):
        """Exactly these pins are listed, as (name, before, now)."""
        found = re.findall(r"(\w[\w ]*?): GPIO(\d+) before, GPIO(\d+) in the current layout", text)
        names = [name.removeprefix("match it ").strip() for name, _, _ in found]
        self.assertEqual([(n, int(b), int(a)) for n, (_, b, a) in zip(names, found)], list(moves))

    def test_missing_sdkconfig(self):
        run = subprocess.run([CMAKE, "-DESP_HOSTED_SDKCONFIG=/nonexistent/sdkconfig",
                              "-P", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual((run.returncode, run.stderr), (0, ""))

    def test_old_spi_pins_stop_the_build(self):
        text = self.run_script("esp32c6", SPI, "CONFIG_ESP_SPI_GPIO_HANDSHAKE=11",
                               "CONFIG_ESP_SPI_GPIO_DATA_READY=6", stops=True)
        self.assert_moves(text, ("CS", 10, 23), ("CLK", 6, 19), ("MOSI", 7, 18), ("MISO", 2, 20),
                          ("Handshake", 11, 7))

    def test_old_spi_defaults_stop_the_build(self):
        text = self.run_script("esp32c2", SPI, stops=True)
        self.assert_moves(text, ("Data Ready", 4, 1))

    def test_old_esp32_spi_controllers(self):
        text = self.run_script("esp32", SPI, stops=True)
        self.assertIn("CS: GPIO15 before, GPIO13", text)
        text = self.run_script("esp32", SPI, "CONFIG_ESP_SPI_CONTROLLER=3", stops=True)
        self.assertIn("CS: GPIO5 before, GPIO13", text)

    def test_old_spi_with_the_current_pins_builds(self):
        text = self.run_script("esp32s3", SPI, "CONFIG_ESP_SPI_GPIO_HANDSHAKE=2",
                               "CONFIG_ESP_SPI_GPIO_DATA_READY=4")
        self.assertIn("had the SPI bus pins in its source", text)
        self.run_script("esp32s3", SPI, "CONFIG_ESP_SPI_GPIO_HANDSHAKE=5", stops=True)

    def test_old_spi_hd(self):
        text = self.run_script("esp32c5", SPI_HD, "CONFIG_ESP_SPI_HD_GPIO_CS=10",
                               "CONFIG_ESP_SPI_HD_GPIO_CLK=9", stops=True)
        self.assert_moves(text, ("CS", 10, 13))
        self.assertEqual(self.run_script("esp32c5", SPI_HD, "CONFIG_ESP_SPI_HD_GPIO_CS=13"), "")

    def test_old_bluetooth_uart_pins_stop_the_build(self):
        for target, mode, pins in (
                ("esp32", "BTDM", ((5, 18), (18, 19), (19, 23), (23, 25))),
                ("esp32c3", "BT", ((5, 0), (18, 1), (19, 18), (8, 19))),
                ("esp32s3", "BT", (None, (18, 21), (19, 18), (20, 38)))):
            with self.subTest(target=target):
                text = self.run_script(target, SDIO, f"CONFIG_{mode}_CTRL_HCI_MODE_UART_H4=y",
                                       "CONFIG_BTDM_CTRL_HCI_UART_FLOW_CTRL_EN=y", stops=True)
                self.assert_moves(text, *((f"Bluetooth {name}", *pin) for name, pin in
                                          zip(("TX", "RX", "RTS", "CTS"), pins) if pin))

    def test_old_bluetooth_uart_without_flow_control(self):
        text = self.run_script("esp32", SDIO, "CONFIG_BTDM_CTRL_HCI_MODE_UART_H4=y", stops=True)
        self.assertNotIn("Bluetooth RTS", text)

    def test_edited_pins_without_custom_profile_stop_the_build(self):
        text = self.run_script("esp32c6", CURRENT, SPI, DEFAULT_PINS, "CONFIG_ESP_SPI_GPIO_HANDSHAKE=3",
                               "CONFIG_ESP_SPI_GPIO_DATA_READY=6", stops=True)
        self.assert_moves(text, ("Handshake", 3, 7))

    def test_custom_pins_build_with_a_warning(self):
        text = self.run_script("esp32c6", CURRENT, SPI, "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_CUSTOM=y",
                               "CONFIG_ESP_SPI_GPIO_HANDSHAKE=3", "CONFIG_ESP_SPI_GPIO_DATA_READY=6")
        self.assertIn("differ from the default pins of esp32c6: Handshake: GPIO3 (default GPIO7) The", text)
        self.assertEqual(self.after, self.before)

    def test_current_sdkconfig_is_left_alone(self):
        for target, lines in (
                ("esp32c6", (SPI, DEFAULT_PINS, "CONFIG_ESP_SPI_GPIO_HANDSHAKE=7")),
                ("esp32c5", (SDIO, "CONFIG_USJ_ENABLE_USB_SERIAL_JTAG=y")),
                ("esp32", (SDIO, "CONFIG_ESP_WIFI_IRAM_OPT=y")),
                ("esp32", ("CONFIG_BTDM_CTRL_HCI_MODE_UART_H4=y", "CONFIG_ESP_HOSTED_BT_HCI_UART_TX_PIN=18"))):
            with self.subTest(target=target, lines=lines):
                text = self.run_script(target, CURRENT, *lines)
                self.assertEqual((self.after, text), (self.before, ""))

    def test_old_esp32_is_made_to_fit(self):
        text = self.run_script("esp32", SDIO, "CONFIG_ESP_WIFI_IRAM_OPT=y",
                               "CONFIG_COMPILER_OPTIMIZATION_DEBUG=y", "CONFIG_ESP32_WIFI_IRAM_OPT=y")
        self.assertIn("Optimized for size", text)
        self.assertEqual(self.after.split("\n", 2)[2].split(), (
            "# CONFIG_ESP_WIFI_IRAM_OPT is not set CONFIG_COMPILER_OPTIMIZATION_SIZE=y").split())

    def test_usb_console_gives_way_to_pins_in_use(self):
        usb = ("CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y", "CONFIG_USJ_ENABLE_USB_SERIAL_JTAG=y")
        for target, lines, off in (
                ("esp32c5", (SDIO,), True),
                ("esp32c6", (SDIO,), False),
                ("esp32c6", (SDIO, "CONFIG_BT_LE_HCI_UART_RX_PIN=12"), True)):
            with self.subTest(target=target, lines=lines):
                text = self.run_script(target, *usb, *lines)
                self.assertEqual("USB console off" in text, off)
                self.assertEqual("# CONFIG_USJ_ENABLE_USB_SERIAL_JTAG is not set" in self.after, off)
                self.assertEqual(usb[0] in self.after, not off)

    def test_defaults_match_kconfig(self):
        kconfig = KCONFIG.read_text()
        script = SCRIPT.read_text()
        for group in ("SPI", "SPI_HD", "BT"):
            symbols = re.search(rf"set\(_EH_{group}_SYMBOLS([^)]*)\)", script)[1].split()
            for target, pins in re.findall(rf"set\(_EH_{group}_NEW_(\w+)\s+([^)]*)\)", script):
                for symbol, gpio in zip(symbols, pins.split(), strict=True):
                    block = re.search(rf"\n    config {symbol}\n(.*?)\n\n", kconfig, re.S)[1]
                    defaults = [value for value, condition in
                                re.findall(r"default (\d+) if (.*)", block)
                                if f"IDF_TARGET_{target.upper()}" in re.findall(r"\w+", condition)]
                    self.assertEqual(defaults[:1], [gpio], f"{symbol} on {target}")


if __name__ == "__main__":
    unittest.main()
