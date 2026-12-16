"""The fused copy-and-checksum helper of the host data path."""
import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class CopySumTests(unittest.TestCase):
    def test_copy_sum_matches_references(self):
        compiler = shlex.split(os.environ.get("CC", "gcc"))
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "copy_sum"
            build = subprocess.run(compiler + [
                "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=undefined", "-fno-sanitize-recover=all",
                "-I", str(ROOT / "host/include"),
                str(ROOT / "tests/software/copy_sum_harness.c"),
                "-o", str(binary)
            ], capture_output=True, text=True, timeout=80)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(binary)], capture_output=True,
                                    text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("copy/sum production helper: PASS", result.stdout)

    def test_tx_copy_frame_matches_references(self):
        """Linear and paged skbs, with and without the page fragment walk."""
        compiler = shlex.split(os.environ.get("CC", "gcc"))
        header = (ROOT / "host/include/esp_frame_csum.h").read_text()
        body = "".join(line for line in header.splitlines(keepends=True)
                       if not line.startswith("#include"))
        for version in ("5, 10, 0", "5, 11, 0"):
            with self.subTest(kernel=version), \
                    tempfile.TemporaryDirectory() as tmp:
                (Path(tmp) / "esp_frame_csum_body.h").write_text(body)
                binary = Path(tmp) / "tx_copy_frame"
                build = subprocess.run(compiler + [
                    "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function",
                    "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    f"-DLINUX_VERSION_CODE=KERNEL_VERSION({version})",
                    "-I", tmp, "-I", str(ROOT / "host/include"),
                    str(ROOT / "tests/software/tx_copy_frame_harness.c"),
                    "-o", str(binary)
                ], capture_output=True, text=True, timeout=80)
                self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                result = subprocess.run([str(binary)], capture_output=True,
                                        text=True, timeout=60)
                self.assertEqual(result.returncode, 0,
                                 result.stdout + result.stderr)
                self.assertIn("PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
