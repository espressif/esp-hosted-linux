# SPDX-License-Identifier: Apache-2.0
"""Keep the peripheral transport independent of host-controller internals."""
from pathlib import Path
import re
import importlib.util
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class SpiHdControllerNeutralTests(unittest.TestCase):
    def test_peripheral_driver_has_no_controller_identity_workarounds(self):
        paths = (
            ROOT / "host/spi_hd/esp_spi_hd.c",
            ROOT / "host/spi_hd/esp_spi_hd.h",
            ROOT / "host/include/esp_spi_common.h",
        )
        for path in paths:
            text = path.read_text()
            # Check executable code and strings, not explanatory comments.
            code = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)
            with self.subTest(path=path):
                self.assertNotRegex(code, r"(?i)\b(?:rp1|rpi5|raspberrypi|bcm2712|designware|dw_spi\w*)\b")
                self.assertNotRegex(code, r"\b(?:spi_controller_get_devdata|spi_master_get_devdata)\s*\(")
                self.assertNotRegex(code, r"\b(?:readl|writel|ioremap|devm_ioremap)\s*\(")
        source = paths[0].read_text()
        self.assertIn("spi_sync(spi, &msg)", source)
        self.assertIn("spi_message_init_with_transfers(", source)
        self.assertIn("msg.actual_length != total", source)
        self.assertIn("spi_max_transfer_size(", source)
        self.assertIn("spi_max_message_size(", source)

    def test_kernel_source_context_and_release_checks(self):
        path = ROOT / "host/rpi5_spi_hd/prepare-rp1-quad-source.py"
        spec = importlib.util.spec_from_file_location("rp1_source", path)
        source = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(source)
        makefile = "VERSION = 6\nPATCHLEVEL = 12\nSUBLEVEL = 42\n"
        source.check_release(makefile, "6.12.42+rpt-rpi-2712")
        with self.assertRaises(RuntimeError):
            source.check_release(makefile, "6.12.43+rpt-rpi-2712")
        source.check_release(makefile, "6.12.43+rpt-rpi-2712", allow_backport=True)
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp) / "stage"
            stage.mkdir()
            target = stage / "example"
            patch = Path(tmp) / "example.patch"
            patch.write_text("diff --git a/example b/example\n"
                             "--- a/example\n+++ b/example\n"
                             "@@ -1,3 +1,3 @@\n before\n-old\n+new\n after\n")
            target.write_text("before\nold\nafter\n")
            self.assertEqual(source.apply_patch(stage, patch), "applied")
            self.assertEqual(target.read_text(), "before\nnew\nafter\n")
            self.assertEqual(source.apply_patch(stage, patch), "present")
            target.write_text("changed\nold\nafter\n")
            with self.assertRaises(RuntimeError):
                source.apply_patch(stage, patch)
            self.assertEqual(target.read_text(), "changed\nold\nafter\n")

    def test_rp1_controller_has_one_three_patch_series(self):
        helper = ROOT / "host/rpi5_spi_hd"
        patches = sorted(p.relative_to(helper).as_posix()
                         for p in helper.rglob("*.patch"))
        self.assertEqual(patches, [
            "kernel-patches-mainline/0001-mainline-enhanced-spi-dma.patch",
            "kernel-patches-mainline/0002-spi-dw-share-enhanced-dma-engine.patch",
            "kernel-patches-mainline/0003-spi-dw-rp1-generic-enhanced-dma.patch",
        ])
        self.assertFalse((helper / "kernel-patches").exists())
        source = (helper / "prepare-rp1-quad-source.py").read_text()
        self.assertNotRegex(source, r'["\'][0-9a-f]{40}["\']')
        self.assertIn("def apply_patch(", source)
        self.assertIn("SPI_DW_SOURCE_DIR", source)


if __name__ == "__main__":
    unittest.main()
