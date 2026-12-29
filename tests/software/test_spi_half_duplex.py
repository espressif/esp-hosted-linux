# SPDX-License-Identifier: GPL-2.0-only
"""The half duplex protocol of the SPI driver, as the chip sees it on the lines."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
HOST = HERE.parents[1] / "host"
SHIMS = ("errno", "kernel", "spi/spi", "version")


class SpiHalfDuplexTests(unittest.TestCase):
    def run_harness(self, kernel):
        source = (HOST / "spi/esp_spi_half_duplex.c").read_text()
        bus = source.split("/* ---- bus ---- */\n", 1)[1].split("/* ---- registers ---- */\n", 1)[0]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "bus.h").write_text(bus)
            for shim in SHIMS:
                (Path(tmp) / f"linux/{shim}.h").parent.mkdir(parents=True, exist_ok=True)
                (Path(tmp) / f"linux/{shim}.h").touch()
            # The errno.h of the C library on Linux needs the real one.
            (Path(tmp) / "linux/errno.h").write_text(
                "#if __has_include_next(<linux/errno.h>)\n#include_next <linux/errno.h>\n#endif\n")
            binary = Path(tmp) / "harness"
            build = subprocess.run(
                shlex.split(os.environ.get("CC", "gcc")) +
                ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                 f"-DLINUX_VERSION_CODE=KERNEL_VERSION({kernel})",
                 "-I", tmp, "-I", str(HOST / "include"), "-I", str(HOST / "spi"),
                 "-fsanitize=undefined", "-fno-sanitize-recover=all",
                 str(HERE / "spi_half_duplex_harness.c"), "-o", str(binary)],
                capture_output=True, text=True, check=False)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    check=False, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("SPI_HALF_DUPLEX_PASS", result.stdout)

    def test_protocol(self):
        for kernel in ("6, 12, 0", "5, 4, 0", "4, 9, 0"):
            with self.subTest(kernel=kernel):
                self.run_harness(kernel)


if __name__ == "__main__":
    unittest.main()
