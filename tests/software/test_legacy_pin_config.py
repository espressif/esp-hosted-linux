"""Check the pre-project() guard against sdkconfigs that predate pin profiles.

Kconfig drops saved values of promptless symbols, so any old SPI/SPI-HD
sdkconfig must stop the build until the pin assignment is chosen explicitly,
even when its recorded pins match the defaults (boards may use custom pins).
"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "esp/esp_driver/network_adapter/cmake/legacy_pin_config.cmake"
CMAKE = shutil.which("cmake")


@unittest.skipUnless(CMAKE, "cmake not available")
class LegacyPinConfigTest(unittest.TestCase):
    def run_check(self, *lines, path=None):
        with tempfile.TemporaryDirectory() as tmp:
            sdkconfig = Path(path) if path else Path(tmp) / "sdkconfig"
            if path is None:
                sdkconfig.write_text("\n".join(lines) + "\n")
            return subprocess.run(
                [CMAKE, f"-DESP_HOSTED_SDKCONFIG={sdkconfig}", "-P", str(SCRIPT)],
                capture_output=True, text=True)

    def assert_passes(self, *lines, **kw):
        result = self.run_check(*lines, **kw)
        self.assertEqual(result.returncode, 0, result.stderr)

    def assert_fails(self, *lines, expect=()):
        result = self.run_check(*lines)
        self.assertNotEqual(result.returncode, 0)
        # CMake wraps diagnostic prose according to the path and terminal width.
        diagnostic = " ".join(result.stderr.split())
        for text in expect:
            self.assertIn(text, diagnostic)
        return result.stderr

    def test_missing_sdkconfig_passes(self):
        self.assert_passes(path="/nonexistent/sdkconfig")

    def test_old_custom_spi_hd_pins_fail(self):
        self.assert_fails(
            'CONFIG_IDF_TARGET="esp32c5"',
            "CONFIG_ESP_SPI_HD_HOST_INTERFACE=y",
            "CONFIG_ESP_SPI_HD_GPIO_CS=10",
            "CONFIG_ESP_SPI_HD_GPIO_CLK=6",
            "CONFIG_ESP_SPI_HD_GPIO_D0=7",
            "CONFIG_ESP_SPI_HD_GPIO_D1=2",
            "CONFIG_ESP_SPI_HD_GPIO_D2=5",
            "CONFIG_ESP_SPI_HD_GPIO_D3=4",
            "CONFIG_ESP_SPI_HD_GPIO_DATA_READY=23",
            expect=("CS: GPIO10 -> GPIO13", "Data Ready: GPIO23 -> GPIO24",
                    "CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_CUSTOM=y",
                    "CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_BOOT_COMPAT=y"))

    def test_old_default_spi_hd_pins_still_fail(self):
        self.assert_fails(
            'CONFIG_IDF_TARGET="esp32c6"',
            "CONFIG_ESP_SPI_HD_HOST_INTERFACE=y",
            "CONFIG_ESP_SPI_HD_GPIO_CS=23",
            "CONFIG_ESP_SPI_HD_GPIO_CLK=19",
            "CONFIG_ESP_SPI_HD_GPIO_D0=18",
            "CONFIG_ESP_SPI_HD_GPIO_D1=20",
            "CONFIG_ESP_SPI_HD_GPIO_D2=21",
            "CONFIG_ESP_SPI_HD_GPIO_D3=22",
            "CONFIG_ESP_SPI_HD_GPIO_DATA_READY=6",
            expect=("match the new defaults",
                    "CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_CUSTOM=y"))

    def test_old_spi_with_moved_bus_fails_and_lists_bus_pins(self):
        self.assert_fails(
            'CONFIG_IDF_TARGET="esp32c6"',
            "CONFIG_ESP_SPI_HOST_INTERFACE=y",
            "CONFIG_ESP_SPI_GPIO_HANDSHAKE=3",
            "CONFIG_ESP_SPI_GPIO_DATA_READY=4",
            expect=("MOSI: GPIO7 -> GPIO18", "Handshake: GPIO3 -> GPIO7",
                    "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_CUSTOM=y",
                    "CONFIG_ESP_HOSTED_SPI_GPIO_CS=10",
                    "CONFIG_ESP_HOSTED_SPI_GPIO_MISO=2"))

    def test_old_c3_spi_sidebands_moved_fail(self):
        self.assert_fails(
            'CONFIG_IDF_TARGET="esp32c3"',
            "CONFIG_ESP_SPI_HOST_INTERFACE=y",
            "CONFIG_ESP_SPI_GPIO_HANDSHAKE=3",
            "CONFIG_ESP_SPI_GPIO_DATA_READY=4",
            expect=("Handshake: GPIO3 -> GPIO8", "Data Ready: GPIO4 -> GPIO3"))

    def test_old_s3_spi_defaults_unchanged_still_fail(self):
        # Bus pins were set in spi_slave_api.c, which customers may have edited.
        self.assert_fails(
            'CONFIG_IDF_TARGET="esp32s3"',
            "CONFIG_ESP_SPI_HOST_INTERFACE=y",
            "CONFIG_ESP_SPI_GPIO_HANDSHAKE=2",
            "CONFIG_ESP_SPI_GPIO_DATA_READY=4",
            expect=("match the new defaults", "spi_slave_api.c",
                    "CONFIG_ESP_HOSTED_SPI_GPIO_CS=10",
                    "CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_BOOT_COMPAT=y"))

    def test_old_s3_custom_handshake_fails(self):
        self.assert_fails(
            'CONFIG_IDF_TARGET="esp32s3"',
            "CONFIG_ESP_SPI_HOST_INTERFACE=y",
            "CONFIG_ESP_SPI_GPIO_HANDSHAKE=5",
            "CONFIG_ESP_SPI_GPIO_DATA_READY=4",
            expect=("Handshake: GPIO5 -> GPIO2",))

    def test_old_esp32_vspi_fails(self):
        self.assert_fails(
            'CONFIG_IDF_TARGET="esp32"',
            "CONFIG_ESP_SPI_HOST_INTERFACE=y",
            "CONFIG_ESP_SPI_CONTROLLER=3",
            "CONFIG_ESP_SPI_GPIO_HANDSHAKE=2",
            "CONFIG_ESP_SPI_GPIO_DATA_READY=4",
            expect=("SPI controller: SPI3 -> SPI2", "CS: GPIO5 -> GPIO13",
                    "CONFIG_ESP_HOSTED_SPI_GPIO_SCLK=18"))

    def test_profile_choice_present_passes(self):
        for profile in ("CUSTOM", "BOOT_COMPAT"):
            self.assert_passes(
                'CONFIG_IDF_TARGET="esp32c6"',
                "CONFIG_ESP_SPI_HOST_INTERFACE=y",
                f"CONFIG_ESP_HOSTED_SPI_PIN_PROFILE_{profile}=y",
                "CONFIG_ESP_SPI_GPIO_HANDSHAKE=3",
                "CONFIG_ESP_SPI_GPIO_DATA_READY=4")

    def test_not_set_profile_line_counts_as_chosen(self):
        self.assert_passes(
            'CONFIG_IDF_TARGET="esp32c5"',
            "CONFIG_ESP_SPI_HD_HOST_INTERFACE=y",
            "# CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_BOOT_COMPAT is not set",
            "CONFIG_ESP_HOSTED_SPI_HD_PIN_PROFILE_CUSTOM=y",
            "CONFIG_ESP_SPI_HD_GPIO_CS=10")

    def test_sdio_ignored(self):
        self.assert_passes(
            'CONFIG_IDF_TARGET="esp32c6"',
            "CONFIG_ESP_SDIO_HOST_INTERFACE=y",
            "CONFIG_ESP_SPI_GPIO_HANDSHAKE=3")


if __name__ == "__main__":
    unittest.main()
