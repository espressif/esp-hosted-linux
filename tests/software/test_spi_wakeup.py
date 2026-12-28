"""When the host SPI driver wakes its worker, and when it takes a frame (production functions)."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / ".gitlab/ci/software"))
from run_usb_parser import extract_typed_function


class SpiWakeupTests(unittest.TestCase):
    def test_worker_wakeups(self):
        common = (ROOT / "host/spi/esp_spi_common.c").read_text()
        # The extraction is for static functions.
        common = re.sub(r"(?m)^(bool|int|void) (esp_spi_\w+\()", r"static \1 \2", common)
        duplex = (ROOT / "host/spi/esp_spi_duplex.c").read_text()
        functions = [extract_typed_function(source, name, kind) for source, name, kind in (
            (common, "esp_spi_tx_waiting", "bool"),
            (common, "esp_spi_task_tx_only", "bool"),
            (common, "esp_spi_wake", "void"),
            (common, "esp_spi_wake_tx", "void"),
            (common, "esp_spi_resume_tx_locked", "void"),
            (common, "esp_spi_resume_tx", "void"),
            (common, "esp_spi_write", "int"),
            (duplex, "esp_spi_duplex_chip_ready", "bool"),
            (duplex, "esp_spi_rx_wanted", "bool"),
            (duplex, "esp_spi_tx_wanted", "bool"),
            (duplex, "esp_spi_duplex_handshake", "void"),
        )]
        harness = (ROOT / "tests/software/spi_wakeup_harness.c").read_text()
        self.assertEqual(harness.count("/* @PRODUCTION@ */"), 1)
        with tempfile.TemporaryDirectory() as tmp:
            code = Path(tmp) / "spi_wakeup.c"
            binary = Path(tmp) / "spi_wakeup"
            code.write_text(harness.replace("/* @PRODUCTION@ */",
                                            "\n\n".join(functions)))
            build = subprocess.run(
                shlex.split(os.environ.get("CC", "gcc")) +
                ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-Wno-unused-parameter", "-I", str(ROOT / "host/include"),
                 "-fsanitize=undefined",
                 "-fno-sanitize-recover=all", str(code), "-o", str(binary)],
                capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True,
                                    text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("SPI worker wakeups: PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
