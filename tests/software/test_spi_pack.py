"""Length of packed SPI transactions (production functions of both ends)."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / ".gitlab/ci/software"))
from run_usb_parser import extract_typed_function


def extract(path, names):
    source = (ROOT / path).read_text()
    return "\n\n".join(extract_typed_function(source, name, kind)
                       for name, kind in names)


class SpiPackTests(unittest.TestCase):
    def test_firmware_and_host_agree_on_the_length(self):
        firmware = extract("esp/esp_driver/network_adapter/main/spi_slave_api.c", (
            ("spi_pack_frame_type", "inline bool"),
            ("spi_pack_align", "inline size_t"),
            ("spi_wire_len", "inline size_t"),
            ("spi_pack_tx", "size_t"),
            ("spi_pack_end", "size_t"),
            ("queue_next_transaction", "void"),
        ))
        host = extract("host/spi/esp_spi_duplex.c", (
            ("esp_spi_pack_type", "inline bool"),
            ("spi_is_dummy_rx", "bool"),
            ("esp_spi_rx_end", "bool"),
            ("esp_spi_rx_idle", "bool"),
            ("esp_spi_rx_packed", "void"),
        ))
        harness = (ROOT / "tests/software/spi_pack_harness.c").read_text()
        for mark, code in (("/* @FIRMWARE@ */", firmware), ("/* @HOST@ */", host)):
            self.assertEqual(harness.count(mark), 1)
            harness = harness.replace(mark, code)
        with tempfile.TemporaryDirectory() as tmp:
            code = Path(tmp) / "spi_pack.c"
            binary = Path(tmp) / "spi_pack"
            code.write_text(harness)
            build = subprocess.run(
                shlex.split(os.environ.get("CC", "gcc")) +
                ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-Wno-address-of-packed-member", "-Wno-sign-compare",
                 "-I", str(ROOT / "host/include"),
                 "-fsanitize=undefined", "-fno-sanitize-recover=all",
                 str(code), "-o", str(binary)],
                capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True,
                                    text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("SPI packed transaction sizes: PASS", result.stdout)

    def test_host_clocks_the_longer_side(self):
        source = (ROOT / "host/spi/esp_spi_duplex.c").read_text()
        work = extract_typed_function(source, "esp_spi_transact", "void")
        self.assertIn("max_t(u32, ALIGN(tx_len, 4),\n"
                      "\t\t\t\t       tx_only ? 0 : idle_slot ?\n"
                      "\t\t\t\t       ESP_SPI_IDLE_SLOT_LEN : context->rx_len));", work)
        # Only a packing host shortens a slot, and only one HANDSHAKE found idle.
        self.assertIn("const bool packed = pack == ESP_SPI_PACK_ON;", work)
        self.assertIn("idle_slot = packed && rx_pending &&\n"
                      "\t\t    READ_ONCE(context->idle_slot_generation) == generation;", work)
        # Unless the transaction says otherwise, the next limit is unknown.
        clock = extract_typed_function(source, "esp_spi_clock_slot", "int")
        self.assertLess(clock.index("context->rx_len = SPI_MAX_BUF_SIZE;"),
                        clock.index("spi_sync_transfer("))


if __name__ == "__main__":
    unittest.main()
