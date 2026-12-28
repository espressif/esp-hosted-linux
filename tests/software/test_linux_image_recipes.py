"""Linux CI image recipes against the CI matrix. No Docker daemon or registry."""
from pathlib import Path
import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CI = ROOT / ".gitlab/ci"

# Answers "inspect" with the digest that linux-images.yml has for the version,
# after a digest of another registry that the script must skip.
FAKE_DOCKER = r"""#!/usr/bin/env bash
echo "$*" >> "$FAKE_LOG"
[[ "$1" == inspect ]] || exit 0
version="${*: -1}"; version="${version##*:}"; version="${version%%-*}"
series="${version%.*}"
echo "example.invalid/linux-kernel@sha256:0"
sed -n "s/^  LINUX_IMAGE_${series/./_}: \"\(.*\)\"$/\1/p" "$FAKE_MANIFEST"
"""


def table():
    rows = (CI / "kernel-sdk/kernels.tsv").read_text().splitlines()
    return [row.split("\t")[0] for row in rows if not row.startswith("#")]


class LinuxImageRecipeTests(unittest.TestCase):
    def test_table_matches_ci_matrix(self):
        jobs = re.findall(r'(?m)^    KERNEL_VERSION: "([\d.]+)"$',
                          (CI / "linux.yml").read_text())
        plan = json.loads((CI / "software/coverage-plan.json").read_text())
        self.assertEqual(table(), jobs)
        self.assertEqual(table(), plan["existing_images"]["kernel_versions"])

    def publish(self, prepared, *args):
        """Run the script on a copy; return its result, manifest and docker calls."""
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            shutil.copytree(CI, tmp / ".gitlab/ci")
            manifest = tmp / ".gitlab/ci/linux-images.yml"
            (tmp / "bin").mkdir()
            (tmp / "bin/docker").write_text(FAKE_DOCKER)
            (tmp / "bin/docker").chmod(0o755)
            (tmp / "log").touch()
            for version in prepared:
                sdk = tmp / "sdk" / version
                sdk.mkdir(parents=True)
                (sdk / "Makefile").write_text(f"kernelversion:\n\t@echo {version}\n")
                (sdk / "Module.symvers").write_text("symbols\n")
                (sdk / ".config").write_text("".join(
                    f"CONFIG_{s}=y\n" for s in ("CFG80211", "BT", "MMC", "SPI", "USB")))
            result = subprocess.run(
                ["bash", str(tmp / ".gitlab/ci/kernel-sdk/publish-linux-images.sh"), *args],
                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
                env={**os.environ, "PATH": f"{tmp / 'bin'}:{os.environ['PATH']}",
                     "SDK_ROOT": str(tmp / "sdk"), "IMAGE_REV": "test",
                     "FAKE_LOG": str(tmp / "log"),
                     "FAKE_MANIFEST": str(CI / "linux-images.yml")})
            return result, manifest.read_text(), (tmp / "log").read_text()

    def test_script_writes_the_current_manifest(self):
        current = (CI / "linux-images.yml").read_text()
        # All kernels, then one kernel without the trees of the others.
        for prepared, args, pushes in ((table(), (), len(table()) + 3),
                                       (table()[-1:], table()[-1:], 2)):
            with self.subTest(args=args):
                result, manifest, calls = self.publish(prepared, *args)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertEqual(manifest, current)
                self.assertEqual(len(re.findall(r"(?m)^push ", calls)), pushes)

    def test_missing_tree_stops_before_any_docker_call(self):
        result, _, calls = self.publish(table()[1:])
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(calls, "")


if __name__ == "__main__":
    unittest.main()
