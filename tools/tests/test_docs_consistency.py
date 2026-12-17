"""Exercise the registered docs gate with and without a caller-supplied binary."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class DocsConsistencyTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="docs gate ")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        for name in ("tools/gates/run.py", "tools/gates/manifest.json", "tools/check_docs.py",
                     "docs/cli-help.txt", "docs/cli-help-all.txt"):
            target = self.root / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, target)
        (self.root / "README.md").touch()
        (self.root / "docs/features.md").touch()

    def gate(self, *args):
        return subprocess.run(
            [sys.executable, "tools/gates/run.py", "--gate", "docs-consistency", "--strict", *args],
            cwd=self.root, capture_output=True, encoding="utf-8", errors="replace",
        )

    def test_explicit_binary_is_compared_to_both_snapshots(self):
        result = self.gate("--bin", sys.executable)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("--help differs from docs/cli-help.txt", result.stdout)
        self.assertIn("--help-all differs from docs/cli-help-all.txt", result.stdout)

    def test_missing_explicit_binary_fails(self):
        result = self.gate("--bin", "missing binary.exe")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("missing binary.exe", result.stdout)

    def test_missing_implicit_binary_is_optional(self):
        result = self.gate()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("-- B: 2 SKIP", result.stdout)


if __name__ == "__main__":
    unittest.main()
