# SPDX-License-Identifier: Apache-2.0
"""Reference wiring and non-destructive GPIO override tests (no hardware)."""
import pathlib
import subprocess
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
HELPER = ROOT / "host/rpi_init.sh"
SCRIPT = HELPER.read_text()
DEFINITIONS, MAIN = SCRIPT.split('ORIGINAL_ARGS=("$@")', 1)
MAIN = 'ORIGINAL_ARGS=("$@")' + MAIN
OVERLAYS = ROOT / "host/overlays"


class ReferenceWiringTests(unittest.TestCase):
    def shell(self, body, *args, mocks=""):
        return subprocess.run(
            ["bash", "-c", DEFINITIONS + "\n" + mocks + "\n" + body,
             str(HELPER), *args],
            text=True, capture_output=True, check=False)

    def run_config(self, *args):
        return self.shell(
            '''
parse_arguments "$@"
validate_spi_config
printf '%s %s %s\n' "$SPI_RESETGPIO" "$SPI_HANDSHAKEGPIO" "$SPI_DATAREADYGPIO"
''', *args, mocks='rpi_compatible_has() { return 0; }')

    def test_reference_defaults(self):
        for transport in ("spi", "spi_hd"):
            with self.subTest(transport=transport):
                result = self.run_config(transport)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), "6 22 12")

    def test_custom_wiring(self):
        for transport, overrides, expected in (
            ("spi", ("resetgpio=6", "handshakegpio=5", "datareadygpio=12"), "6 5 12"),
            ("spi", ("datareadygpio=27",), "6 22 27"),
            ("spi_hd", ("resetgpio=5", "datareadygpio=27"), "5 22 27"),
            ("spi", ("resetpin=5",), "5 22 12"),
        ):
            with self.subTest(transport=transport, overrides=overrides):
                result = self.run_config(transport, *overrides)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), expected)

    def test_invalid_overrides_before_any_mutation(self):
        cases = (
            ("spi", "datareadygpio=22"),
            ("spi", "datareadygpio=6"),
            ("spi", "handshakegpio=6"),
            ("spi", "handshakegpio=012"),
            ("spi", "datareadygpio=027"),
            ("spi", "datareadygpio=18446744073709551628"),
            ("spi", "datareadygpio=54"),
            ("spi", "datareadygpio=-1"),
            ("spi", "datareadygpio="),
            ("spi", "datareadygpio=8"),
            ("spi", "resetgpio=9"),
            ("spi_hd", "datareadygpio=0"),
            ("spi_hd", "resetgpio=1"),
            ("spi_hd", "datareadygpio=6"),
            ("spi_hd", "resetgpio=06"),
            ("spi", "max_frequency=0"),
            ("spi_hd", "max_frequency=40000001"),
        )
        for args in cases:
            with self.subTest(args=args):
                result = self.shell(
                    MAIN, *args, mocks='''
rpi_compatible_has() { return 0; }
run_root() { echo MUTATION; exit 99; }
wlan_init() { echo MUTATION; exit 99; }
''')
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("ERROR:", result.stderr)
                self.assertNotIn("MUTATION", result.stdout)

    def test_sdio_overlap_uses_selected_gpio(self):
        for transport, pins, args, conflict in (
            ("spi", "22 23 24 25 26 27", (), True),
            ("spi", "22 23 24 25 26 27", ("handshakegpio=5",), False),
            ("spi", "22 23 24 25 26 27", ("handshakegpio=5", "datareadygpio=27"), True),
            ("spi", "12", (), True),
            ("spi", "34 35 36 37 38 39", (), False),
            ("spi_hd", "1", (), True),
            ("spi_hd", "22 23 24 25 26 27", (), False),
        ):
            with self.subTest(transport=transport, pins=pins, args=args):
                result = self.shell(
                    '''
PINS="$1"; shift
parse_arguments "$@"
validate_spi_config
if rpi_sdio_conflicts_with_spi; then echo conflict; else echo clear; fi
''', pins, transport, *args, mocks='''
rpi_compatible_has() { return 0; }
rpi_sdio_active_pins() { printf '%s\n' "$PINS"; }
rpi_sdio_pwrseq_reset_pins() { return 1; }
''')
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), "conflict" if conflict else "clear")

    def test_overlays(self):
        for name in ("esp32-spi", "esp32-spi-rpi3b-plus", "esp32-spi-gpio",
                     "esp32-spi-hd-rpi5"):
            with self.subTest(overlay=name):
                dts = (OVERLAYS / (name + ".dts")).read_text()
                self.assertRegex(dts, r"reset-gpios\s*=\s*<&gpio 6 1>")
                self.assertRegex(dts, r"data-ready-gpios\s*=\s*<&gpio 12 0>")
                self.assertRegex(dts, r'resetgpio\s*=\s*<&\w+>,"reset-gpios:4"')
                self.assertRegex(dts, r'datareadygpio\s*=\s*<&\w+>,"data-ready-gpios:4"')
                if name == "esp32-spi-hd-rpi5":
                    self.assertNotIn("handshake-gpios", dts)
                    self.assertRegex(dts, r"brcm,pins\s*=\s*<6>")
                    self.assertRegex(dts, r"brcm,pins\s*=\s*<12>")
                    self.assertIn('<&esp_spi_hd_data_ready_pin>,"brcm,pins:0"', dts)
                    self.assertIn('<&esp_spi_hd_reset_pin>,"brcm,pins:0"', dts)
                else:
                    self.assertRegex(dts, r"handshake-gpios\s*=\s*<&gpio 22 0>")
                    self.assertRegex(dts, r'handshakegpio\s*=\s*<&\w+>,"handshake-gpios:4"')
                    if name != "esp32-spi-gpio":
                        self.assertRegex(dts, r"brcm,pins\s*=\s*<6 22 12>")
                        for offset in (0, 4, 8):
                            self.assertIn(f'<&esp_spi_pins>,"brcm,pins:{offset}"', dts)


if __name__ == "__main__":
    unittest.main()
