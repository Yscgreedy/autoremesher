"""Exercise the matrix checker with fixtures through its actual CLI."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VerifyEvidence(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()

    def check(self, evidence, *, head=None, falsifier="", expect=0):
        cell = {"fr": "FR1", "dp": "DP1", "evidence": evidence, "falsifier": falsifier}
        doc = {"repo_head": head or self.head, "cells": [cell]}
        (self.folder / "fixture.json").write_text(json.dumps(doc), encoding="utf-8")
        result = subprocess.run(
            [sys.executable, "audit/triangulate.py", "--check", "--verify-dir", str(self.folder)],
            cwd=ROOT, capture_output=True, encoding="utf-8")
        self.assertEqual(result.returncode, expect, result.stdout + result.stderr)
        return result.stdout

    def test_line_lists_and_unique_suffix(self):
        self.check(["audit/triangulate.py:1-2,3/4", "triangulate.py:1:2", "triangulate.py"],
                   falsifier="Change triangulate.py:1-2/:3, then run the check.")

    def test_all_line_numbers_are_checked(self):
        for spec in ("2:99999", "99999:2", "1/99999", "1-99999", "0,2"):
            with self.subTest(spec=spec):
                self.assertIn("outside 1..", self.check(["triangulate.py:" + spec], expect=1))

    def test_nonexistent_directory_is_not_discarded(self):
        for reference in ("removed/path/triangulate.py:2", "removed/path/triangulate.py"):
            self.assertIn("file not found", self.check([reference], expect=1))

    def test_bad_falsifier_reference(self):
        result = self.check(["triangulate.py"], falsifier="triangulate.py:2/99999.", expect=1)
        self.assertIn("falsifier", result)
        self.assertIn("outside 1..", result)

    def test_untracked_copies_are_not_evidence(self):
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            duplicate = Path(tmp) / "triangulate.py"
            duplicate.write_text("untracked copy", encoding="utf-8")
            self.check(["triangulate.py:2"])
            self.assertIn("file not found", self.check([duplicate.relative_to(ROOT).as_posix() + ":1"], expect=1))

    def test_malformed_references(self):
        for reference in ("triangulate.py:3-1", "triangulate.py:2//4", "triangulate.py:"):
            with self.subTest(reference=reference):
                self.check([reference], expect=1)

    def test_missing_evidence_and_moving_refs_fail(self):
        self.assertIn("nonempty list", self.check([], expect=1))
        self.assertIn("commit SHA", self.check(["triangulate.py"], head="HEAD", expect=1))


if __name__ == "__main__":
    unittest.main()
