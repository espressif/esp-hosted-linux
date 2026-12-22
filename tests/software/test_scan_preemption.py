"""Exercise the firmware scan/STA authentication handoff with a mock event loop."""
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


class ScanPreemptionTests(unittest.TestCase):
    def test_preemption(self):
        src = (ROOT / "esp/esp_driver/network_adapter/main/cmd.c").read_text()
        functions = "\n".join(extract_typed_function(src, name, result) for name, result in (
            ("hosted_scan_fence_handler", "void"),
            ("handle_scan_event", "void"),
            ("hosted_scan_abort", "int"),
            ("hosted_post_scan_fence", "esp_err_t"),
            ("hosted_auth_fence_ready", "bool"),
            ("hosted_preempt_scan_for_auth", "bool"),
        ))
        done = src.split("    case WIFI_EVENT_SCAN_DONE:", 1)[1].split(
            "    case WIFI_EVENT_AP_START:", 1)[0]
        functions += "\nstatic void complete_scan(void) { switch (1) { case 1:\n" + done + "} }\n"
        harness = Path(__file__).with_name("scan_preemption_harness.c").read_text()
        with tempfile.TemporaryDirectory() as tmp:
            c = Path(tmp) / "scan.c"
            exe = Path(tmp) / "scan"
            c.write_text(harness.replace("/* PRODUCTION_FUNCTIONS */", functions))
            subprocess.run(shlex.split(os.environ.get("CC", "cc")) + [
                "-std=c11", "-D_DEFAULT_SOURCE", "-Wall", "-Werror", "-fsanitize=undefined",
                "-I", str(ROOT / "host/include"), str(c), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], timeout=10, check=True)
