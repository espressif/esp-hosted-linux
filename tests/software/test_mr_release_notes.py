"""Run the inline mr:release-notes check against the real MR template."""
from pathlib import Path
import os
import re
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[2]
TEMPLATE = (ROOT / ".gitlab/merge_request_templates/Default.md").read_text()


def check_script():
    governance = (ROOT / ".gitlab/ci/governance.yml").read_text()
    body = governance.split("mr:release-notes:", 1)[1].split("    - |\n", 1)[1]
    lines = []
    for line in body.splitlines():
        if line and not line.startswith("      "):
            break
        lines.append(line[6:])
    return "\n".join(lines)


def run(description, truncated=False):
    env = dict(os.environ, CI_MERGE_REQUEST_DESCRIPTION=description,
               CI_MERGE_REQUEST_DESCRIPTION_IS_TRUNCATED=str(truncated).lower())
    return subprocess.run(["bash", "-eo", "pipefail", "-c", check_script()],
                          env=env, capture_output=True, text=True)


def fill(decision="", notes="", skip=""):
    text = re.sub(r"(?m)^Release notes decision:$", lambda _: f"Release notes decision: {decision}", TEMPLATE)
    text = re.sub(r"(?m)^Release notes:$", lambda _: f"Release notes:\n{notes}", text)
    return re.sub(r"(?m)^Skip reason:$", lambda _: f"Skip reason: {skip}", text)


class ReleaseNotesCheckTests(unittest.TestCase):
    def assert_result(self, result, ok, text=""):
        self.assertEqual(result.returncode == 0, ok, result.stdout + result.stderr)
        self.assertIn(text, result.stdout + result.stderr)

    def test_untouched_template_fails(self):
        self.assert_result(run(TEMPLATE), False, "invalid Release notes decision")

    def test_added_needs_notes_not_template_hints(self):
        self.assert_result(run(fill("added")), False, "'Release notes:' is empty")

    def test_added_with_notes_passes(self):
        result = run(fill("Added", notes="- SPI: fix X.\n- SDIO: fix Y."))
        self.assert_result(result, True, "- SPI: fix X.\n- SDIO: fix Y.")
        self.assertNotIn("<!--", result.stdout)

    def test_not_required_needs_skip_reason(self):
        self.assert_result(run(fill("not required")), False, "'Skip reason:' is empty")
        self.assert_result(run(fill("not required", skip="CI-only change")), True, "CI-only change")

    def test_crlf_description_passes(self):
        self.assert_result(run(fill("added", notes="Host: fix X.").replace("\n", "\r\n")), True)

    def test_duplicate_decision_fails(self):
        text = fill("added", notes="Host: fix X.") + "\nRelease notes decision: added\n"
        self.assert_result(run(text), False, "found 2")

    def test_truncation_hint_only_on_failure(self):
        self.assert_result(run(TEMPLATE[:900], truncated=True), False, "first 2700 characters")
        result = run(fill("added", notes="Host: fix X."), truncated=True)
        self.assert_result(result, True)
        self.assertNotIn("2700", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
