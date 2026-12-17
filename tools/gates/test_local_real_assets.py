"""Unit fixtures for explicit local-real-assets coverage and self-intersection reporting."""

from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import local_real_assets as gate


class LocalAssetFixtures(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        (self.directory / "one.obj").write_bytes(b"v 0 0 0\n")
        self.asset = {"id": "one", "category": "clean", "path": "one.obj", "targets": [2000, 6000]}

    def test_exact_asset_and_target(self):
        rows, problems = gate.select_cases([self.asset], str(self.directory), ["one@6000"])
        self.assertFalse(problems)
        self.assertEqual([row[2] for row in rows], [6000])
        self.assertEqual(gate.input_provenance(*rows[0][:2], threads=1)["input_bytes"], 8)

    def test_missing_or_ambiguous_case_never_runs_partial_selection(self):
        empty = {"id": "empty", "category": "clean", "path": "empty.obj"}
        missing = {"id": "missing", "category": "clean", "path": "missing.obj"}
        (self.directory / "empty.obj").touch()
        for assets, key, expected in (
                ([self.asset], "one@3200", "not in selected"),
                ([self.asset, self.asset], "one@2000", "ambiguous"),
                ([self.asset, empty], "empty@2000", "empty file"),
                ([self.asset, missing], "missing@2000", "missing file")):
            with self.subTest(key=key):
                rows, errors = gate.select_cases(assets, str(self.directory), ["one@6000", key])
                self.assertFalse(rows)
                self.assertIn(expected, errors[-1][1])
        rows, errors = gate.select_cases([self.asset], str(self.directory), ["one@6000", "one@6000"])
        self.assertFalse(rows)
        self.assertIn("more than once", errors[0][1])

    def test_partial_report_only_fails_without_running(self):
        (self.directory / "manifest.json").write_text(json.dumps({"assets": [self.asset]}), encoding="utf-8")
        args = ["local_real_assets.py", "--assets-dir", str(self.directory), "--suite", "clean",
                "--case", "one@6000", "--case", "missing@2000", "--report-only"]
        stderr = StringIO()
        with patch.object(sys, "argv", args), patch.object(gate, "run_obj_case") as run, redirect_stderr(stderr):
            self.assertEqual(gate.main(), 2)
        run.assert_not_called()
        self.assertIn("required selection incomplete; no cases were run", stderr.getvalue())

    def test_unfiltered_partial_clean_run_reports_missing_public_subset(self):
        (self.directory / "manifest.json").write_text(json.dumps({"assets": [self.asset]}), encoding="utf-8")
        args = ["local_real_assets.py", "--assets-dir", str(self.directory), "--suite", "clean", "--report-only"]
        stderr = StringIO()
        completed = {"category": "clean", "name": "one", "target_quads": 2000, "ok": True, "seconds": 0,
                     "measurement_complete": True}
        with (patch.object(sys, "argv", args), patch.object(gate, "run_obj_case", return_value=completed),
              redirect_stderr(stderr), redirect_stdout(StringIO())):
            self.assertEqual(gate.main(), 0)
        self.assertIn("public #215 Tier A subset incomplete", stderr.getvalue())
        self.assertTrue(all(key in stderr.getvalue() for key in gate.PUBLIC_SI_CASES))

    def test_empty_delivery_cannot_pass_required_report_only(self):
        (self.directory / "manifest.json").write_text(json.dumps({"assets": [self.asset]}), encoding="utf-8")
        report = self.directory / "report.json"
        args = ["local_real_assets.py", "--assets-dir", str(self.directory), "--suite", "clean",
                "--case", "one@6000", "--report-only", "--out", str(report)]
        fake_result = json.dumps({"type": "result", "quads": 1})
        with (patch.object(sys, "argv", args), patch.object(subprocess, "run") as run,
              redirect_stderr(StringIO()), redirect_stdout(StringIO())):
            run.return_value = subprocess.CompletedProcess([], 0, fake_result, "")
            self.assertEqual(gate.main(), 1)
        result = json.loads(report.read_text(encoding="utf-8"))
        self.assertEqual(result["measurement"]["incomplete_cases"], ["one@6000"])
        self.assertEqual(result["cases"][0]["note"], "exit=0 missing_or_empty_output")


class SeverityFixtures(unittest.TestCase):
    def test_true_zero_and_unavailable_are_distinct(self):
        zero = dict.fromkeys(gate.SI_COUNTS.values(), 0)
        self.assertEqual(gate.si_severity_summary(zero)["status"], "unavailable")
        zero["siMaxPenetrationDepthPct"] = None
        report = gate.si_severity_summary(zero)
        self.assertEqual(report["status"], "ok")
        self.assertFalse(report["gating"])
        self.assertEqual(report["face_pairs"], 0)
        self.assertIsNone(report["max_penetration_depth_pct_diag"])

    def test_shell_breakdown_depth_and_malformed_values(self):
        source = {**dict.fromkeys(gate.SI_COUNTS.values(), 0), "siFacePairCount": 3, "siFaceCount": 5,
                  "siPenetratingFacePairCount": 2, "siCoplanarOverlapFacePairCount": 1,
                  "siContactFacePairCount": 4, "siSameShellFacePairCount": 2,
                  "siCrossShellFacePairCount": 1, "siSameShellFaceCount": 4, "siCrossShellFaceCount": 2,
                  "siMaxPenetrationDepthPct": 0.03}
        report = gate.si_severity_summary(source)
        self.assertEqual(report["status"], "ok")
        self.assertEqual((report["same_shell_pairs"], report["cross_shell_pairs"]), (2, 1))
        self.assertEqual(report["max_penetration_depth_pct_diag"], 0.03)
        for invalid in (None, 0.0, float("inf"), "0.03", True):
            self.assertEqual(gate.si_severity_summary(
                {**source, "siMaxPenetrationDepthPct": invalid})["status"], "unavailable")
        self.assertEqual(gate.si_severity_summary(
            {**source, "siCrossShellFacePairCount": 2})["status"], "unavailable")


if __name__ == "__main__":
    unittest.main()
