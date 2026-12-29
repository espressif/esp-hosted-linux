"""A SoftAP starts on the channel of its configuration."""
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
    return match.group() + "\n"


class SoftapStartTests(unittest.TestCase):
    def test_start_does_not_depend_on_the_last_channel(self):
        firmware = (ROOT / "esp/esp_driver/network_adapter/main/cmd.c").read_text()
        code = definition(firmware, r"^static uint8_t softap_csa_status\(")
        code += definition(firmware, r"^static uint8_t softap_home_channel\(void\)\n")
        code += "static " + definition(firmware, r"^int process_set_ap_config\(")
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "softap_start_extracted.h").write_text(code)
            binary = Path(tmp) / "softap_start"
            build = subprocess.run(shlex.split(os.environ.get("CC", "gcc")) + [
                "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=undefined", "-fno-sanitize-recover=all",
                "-I", tmp, "-I", str(ROOT / "host/include"),
                str(ROOT / "tests/software/softap_start_harness.c"), "-o", str(binary),
            ], capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("softap start: PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
