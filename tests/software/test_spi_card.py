# SPDX-License-Identifier: GPL-2.0-only
"""The card protocol of the SPI driver, as the card sees it on the bus."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
HOST = HERE.parents[1] / "host"


class SpiCardTests(unittest.TestCase):
    def test_protocol(self):
        source = "".join((HOST / "spi" / name).read_text() for name in
                         ("esp_spi_controller.h", "esp_spi_card.h", "esp_spi_card.c"))
        # The harness has what it uses of the kernel.
        source = re.sub(r"^#include .*\n", "", source, flags=re.M)
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "card.h").write_text(source)
            binary = Path(tmp) / "harness"
            build = subprocess.run(
                shlex.split(os.environ.get("CC", "gcc")) +
                ["-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp,
                 "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
                 "-fsanitize=undefined", "-fno-sanitize-recover=all",
                 str(HERE / "spi_card_harness.c"), "-o", str(binary)],
                capture_output=True, text=True, check=False)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    check=False, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("SPI_CARD_PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
