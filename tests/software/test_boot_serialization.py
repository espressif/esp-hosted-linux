"""Execute the shared production BOOT serializer against legacy wire fixtures."""
import os
import re
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FW = ROOT / "esp/esp_driver/network_adapter/main"


class BootSerializationTests(unittest.TestCase):
    def test_legacy_layout_and_nonce_extension(self):
        interface = (FW / "include/interface.h").read_text()
        app = (FW / "app_main.c").read_text()
        serializer = (FW / "hosted_boot_event.c").read_text()
        transport = re.search(
            r"typedef enum \{[^{}]*\} transport_layer;", interface
        ).group()
        mac = re.search(
            r"^void esp_hosted_add_boot_mac_tlv\([^;{}]*\{.*?^\}",
            app, re.M | re.S
        ).group()
        extracted = transport + "\n" + mac + "\n" + "\n".join(
            line for line in serializer.splitlines() if not line.startswith("#include")
        )
        with tempfile.TemporaryDirectory() as tmp:
            temp = Path(tmp)
            (temp / "boot_serialization_extracted.h").write_text(extracted)
            binary = temp / "boot_serialization"
            compiler = shlex.split(os.environ.get("CC", "gcc"))
            build = subprocess.run(compiler + [
                "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=undefined", "-fno-sanitize-recover=all",
                "-I", str(temp), "-I", str(FW / "include"),
                str(ROOT / "tests/software/boot_serialization_harness.c"),
                "-o", str(binary),
            ], capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            for args in ([], ["zero"]):
                with self.subTest(args=args):
                    result = subprocess.run([str(binary)] + args,
                                            capture_output=True, text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("BOOT serializer native wire fixtures: PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
