"""Run production BOOT decoding, session admission and context identity in C.

The generated translation unit contains the actual driver definitions. The
small harness supplies kernel primitives only; it does not model bus workers,
locking, DMA, or lifetime ownership.
"""
import os
import re
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def definition(source, start):
    match = re.search(start + r"[^;{}]*\{.*?^\}", source, re.M | re.S)
    if not match:
        raise ValueError("missing production definition: " + start)
    return match.group()


class MultiAdapterLogicTests(unittest.TestCase):
    def test_production_admission_and_boot_decoder(self):
        host = ROOT / "host"
        adapter = (host / "include/esp.h").read_text()
        interface = (host / "include/esp_if.h").read_text()
        boot_header = (host / "include/esp_boot.h").read_text()
        boot = (host / "esp_boot.c").read_text()
        cmd = (host / "esp_cmd.c").read_text()
        main = (host / "main.c").read_text()
        spi_frontend = (host / "spi/esp_spi_driver.c").read_text()
        spi_hd = (host / "spi_hd/esp_spi_hd.c").read_text()
        definitions = [
            definition(adapter, r"^enum context_state"),
            definition(adapter, r"^enum esp_boot_publication"),
            definition(adapter, r"^enum adapter_flags_e"),
            definition(boot_header, r"^struct esp_boot_metadata"),
        ]
        generated = ";\n".join(definitions) + ";\n"
        for name in ("esp_boot_reconstructing", "esp_data_session_ready",
                     "esp_tx_session_allowed"):
            generated += definition(adapter, r"^static inline bool " + name + r"\(") + "\n"
        generated += definition(interface, r"^static inline void \*esp_transport_context\(") + "\n"
        generated += definition(interface, r"^static inline bool esp_transport_recovery_bound\(") + "\n"
        generated += definition(cmd, r"^static bool esp_cmd_node_current\(") + "\n"
        generated += definition(main, r"^static bool esp_base_mac_ranges_overlap\(") + "\n"
        generated += "\n".join(line for line in boot.splitlines()
                               if not line.startswith("#include")) + "\n"
        # Include actual immutable match tables and dispatch functions.
        start = spi_frontend.index("struct esp_spi_engine {")
        end = spi_frontend.index("static const struct esp_spi_engine *esp_spi_match_engine")
        generated += "\n".join(
            line for line in spi_frontend[start:end].splitlines()
            if not line.startswith("MODULE_DEVICE_TABLE")) + "\n"
        for signature in (
            r"^static const struct esp_spi_engine \*esp_spi_match_engine\(",
            r"^static int esp_spi_frontend_probe\(",
            r"^static void esp_spi_frontend_remove_common\(",
        ):
            generated += definition(spi_frontend, signature) + "\n"
        generated += definition(spi_hd, r"^static u8 spihd_select_data_lines\(") + "\n"
        compiler = shlex.split(os.environ.get("CC", "gcc"))
        with tempfile.TemporaryDirectory() as tmp:
            temp = Path(tmp)
            (temp / "multi_adapter_extracted.h").write_text(generated)
            binary = temp / "multi_adapter_logic"
            build = subprocess.run(compiler + [
                "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=undefined", "-fno-sanitize-recover=all",
                "-I", str(temp), "-I", str(host / "include"),
                str(ROOT / "tests/software/multi_adapter_harness.c"),
                "-o", str(binary)
            ], capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True,
                                    text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("multi-adapter production logic: PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
