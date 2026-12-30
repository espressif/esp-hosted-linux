"""A netdev keeps its MAC address when its type changes between station and AP."""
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


class InterfaceAddressTests(unittest.TestCase):
    def setUp(self):
        self.cfg = (ROOT / "host/esp_cfg80211.c").read_text()
        self.fw = (ROOT / "esp/esp_driver/network_adapter/main/cmd.c").read_text()

    def test_type_change_leaves_the_netdev_address_alone(self):
        change = definition(self.cfg, r"^static int esp_cfg80211_change_iface\(")
        self.assertIn("esp_convert_fw_role(", change)
        for name in ("cmd_get_mac", "ETH_HW_ADDR_SET", "dev_addr"):
            self.assertNotIn(name, change)

    def test_new_role_takes_the_address_over(self):
        code = definition(self.fw, r"^static esp_err_t swap_sta_ap_mac\(")
        code += "static " + definition(self.fw, r"^int process_set_mac\(")
        code += definition(self.cfg, r"^static int8_t esp_get_mode_from_iface_type\(")
        code += definition(self.cfg, r"^static int esp_convert_fw_role\(")
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "interface_address_extracted.h").write_text(code)
            binary = Path(tmp) / "interface_address"
            build = subprocess.run(shlex.split(os.environ.get("CC", "gcc")) + [
                "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-fsanitize=undefined", "-fno-sanitize-recover=all",
                "-I", tmp, "-I", str(ROOT / "host/include"),
                str(ROOT / "tests/software/interface_address_harness.c"), "-o", str(binary),
            ], capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("interface address: PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
