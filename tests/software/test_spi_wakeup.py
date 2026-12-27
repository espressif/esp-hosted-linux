"""When the host SPI driver wakes its worker (production functions)."""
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


class SpiWakeupTests(unittest.TestCase):
    def test_worker_wakeups(self):
        source = (ROOT / "host/spi/esp_spi_duplex.c").read_text()
        functions = [extract_typed_function(source, name, kind) for name, kind in (
            ("esp_spi_task_tx_only", "bool"),
            ("esp_spi_wake", "void"),
            ("esp_spi_kick_tx", "void"),
            ("esp_spi_rx_wanted", "bool"),
            ("esp_spi_tx_wanted", "bool"),
            ("spi_interrupt_handler", "irqreturn_t"),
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
                 "-Wno-unused-parameter", "-fsanitize=undefined",
                 "-fno-sanitize-recover=all", str(code), "-o", str(binary)],
                capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True,
                                    text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("SPI worker wakeups: PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
