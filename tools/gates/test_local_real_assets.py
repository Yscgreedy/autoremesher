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


class MatchedSeverityFixtures(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name) / "before.json"

    @staticmethod
    def _row(depth=None):
        si = dict.fromkeys(gate.SI_COUNTS, 0)
        if depth is not None:
            si.update(face_pairs=1, faces=2, penetrating_pairs=1, same_shell_pairs=1, same_shell_faces=2)
        si.update(status="ok", source="cli:morph", max_penetration_depth_pct_diag=depth)
        provenance = {"input_sha256": "a" * 64, "threads": 1, "preset": "organic", "run_env": {},
                      "solver": {"name": "eigen", "threads": 1, "minSize": 0, "pcgThreshold": 1250000}}
        return {"category": "clean", "name": "one", "target_quads": 2000, "measurement_complete": True,
                "rc": 0, "ok": True, "si_severity": si, "provenance": provenance,
                **{metric: 0 for metric, _, _ in gate.PARETO_RULES}}

    def _compare(self, before, after, check=True):
        self.base.write_text(json.dumps({"cases": before}), encoding="utf-8")
        self.output = StringIO()
        with redirect_stdout(self.output), redirect_stderr(self.output):
            return gate.compare_reports(str(self.base), after, check_si=check)

    def test_depth_and_first_penetration_only_gate_on_request(self):
        zero, shallow, deep = self._row(), self._row(0.01), self._row(0.02)
        self.assertEqual(self._compare([zero], [zero]), 0)
        self.assertEqual(self._compare([zero], [shallow]), 1)
        self.assertIn("si.penetrating_pairs", self.output.getvalue())
        self.assertEqual(self._compare([shallow], [zero]), 0)
        self.assertIsNone(zero["si_severity"][gate.SI_DEPTH])
        self.assertEqual(self._compare([shallow], [deep], check=False), 0)
        self.assertEqual(self._compare([shallow], [deep]), 1)
        self.assertIn("si.max_penetration_depth_pct_diag", self.output.getvalue())
        deep["self_intersections"] = 1
        self.assertEqual(self._compare([shallow], [deep], check=False), 1)

    def test_shell_mix_regresses_even_if_depth_falls_contacts_do_not(self):
        before, after = self._row(0.02), self._row(0.01)
        after["si_severity"].update(contact_pairs=3)
        after["provenance"].update(build={"describe": "new candidate"})
        self.assertEqual(self._compare([before], [after]), 0)
        after["si_severity"].update(same_shell_pairs=0, same_shell_faces=0, cross_shell_pairs=1, cross_shell_faces=2)
        self.assertEqual(self._compare([before], [after]), 1)
        self.assertIn("si.cross_shell_pairs", self.output.getvalue())

    def test_only_complete_and_matched_pairs_compare(self):
        row = self._row()
        for cases in ([], [row, row], [dict(row, target_quads=1000)], [dict(row, measurement_complete=False)],
                      [dict(row, self_intersections=None)], [dict(row, si_severity={"status": "unavailable"})],
                      [dict(row, ok=False)], [dict(row, provenance=None)]):
            with self.subTest(cases=cases):
                self.assertEqual(self._compare(cases, [row]), 1)
                self.assertEqual(self._compare([row], cases), 1)
        for key in (gate.SI_DEPTH, "same_shell_pairs"):
            broken = self._row()
            del broken["si_severity"][key]
            self.assertEqual(self._compare([broken], [row]), 1)
        for key, value in (("input_sha256", "f" * 64), ("threads", 2), ("preset", "hard"),
                           ("solver", {"name": "other"}), ("run_env", {"AR_LEGACY_EXTRACT": "1"})):
            wrong = self._row()
            wrong["provenance"][key] = value
            self.assertEqual(self._compare([wrong], [row]), 1)
            self.assertIn(key, self.output.getvalue())

    def test_each_side_requires_zero_integer_cli_exit_status(self):
        valid = self._row()
        missing = self._row()
        del missing["rc"]
        invalid = [missing, *(dict(valid, rc=rc) for rc in (1, -1, False, True, 0.0, "0"))]
        for row in invalid:
            with self.subTest(rc=row.get("rc")):
                for before, after in ((row, valid), (valid, row)):
                    self.assertEqual(self._compare([before], [after]), 1)
                    self.assertIn("expected integer rc=0", self.output.getvalue())

    def test_legacy_baseline_and_reports_remain_usable_without_opt_in(self):
        row = self._row()
        bare = {key: value for key, value in row.items()
                if key not in ("measurement_complete", "rc", "ok", "provenance", "si_severity")}
        self.assertEqual(self._compare([bare], [row], check=False), 0)
        self.assertEqual(self._compare([bare], [row]), 1)
        self.assertEqual(self._compare([dict(row, si_severity={"status": "unavailable"})], [row], check=False), 0)

    def test_no_silent_bypass_or_overwritten_reference(self):
        self.base.write_text("original", encoding="utf-8")
        args = ["gate", "--suite", "clean", "--case", "one@2000", "--threads", "1",
                "--check-si-severity", "--check-baseline", str(self.base)]
        for extra in (["--report-only"], ["--no-baseline"], ["--out", str(self.base)], ["--suite", "all"]):
            with (self.subTest(extra=extra), patch.object(sys, "argv", args + extra),
                  redirect_stderr(StringIO()), self.assertRaises(SystemExit) as caught):
                gate.main()
            self.assertEqual(caught.exception.code, 2)
        self.assertEqual(self.base.read_text(encoding="utf-8"), "original")



class RimAcceptanceFixtures(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        self.source = self.directory / "fixture.obj"
        self.source.write_text("v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf 1 2 3 4\n", encoding="utf-8")
        self.report = self.directory / "result.json"
        self.asset = {"id": "fixture", "category": "open", "path": "fixture.obj", "targets": [1],
                      "boundary_intent": "preserve"}

    def _run(self, delta, options, **asset_override):
        manifest = self.directory / "manifest.json"
        manifest.write_text(json.dumps({"assets": [self.asset | asset_override]}), encoding="utf-8")
        args = ["local_real_assets.py", "--bin", "fake", "--assets-dir", str(self.directory),
                "--suite", asset_override.get("category", "open"), "--case", "fixture@1",
                "--no-diagnostics", "--no-baseline",
                "--out", str(self.report), *options]

        def fake_run(cmd, **kwargs):
            dest = Path(cmd[cmd.index("--output") + 1])
            vertices = f"v 0 0 {delta}\nv 1 0 {delta}\nv 1 1 {delta}\nv 0 1 {delta}\n"
            dest.write_text(vertices + "f 1 2 3 4\n", encoding="utf-8")
            result = {"type": "result", "quads": 1, "topology": {"exported": {"faces": 1}}}
            return subprocess.CompletedProcess(cmd, 0, json.dumps(result), "")

        with (patch.object(sys, "argv", args), patch.object(subprocess, "run", side_effect=fake_run),
              redirect_stdout(StringIO()), redirect_stderr(StringIO())):
            return gate.main()

    def test_local_gate_requires_geometry_only_when_acceptance_requested(self):
        self.assertEqual(self._run(0.0, ["--acceptance"]), 0)
        self.assertEqual(self._run(0.0045, []), 0)
        self.assertEqual(self._run(0.0045, ["--acceptance", "--report-only"]), 0)
        self.assertEqual(self._run(0.0045, ["--acceptance"]), 1)
        row = json.loads(self.report.read_text(encoding="utf-8"))["cases"][0]
        self.assertTrue(row["ok"])
        self.assertNotIn("readonly_diagnostics", row)
        metric = row["boundary_conservation"]["source_fidelity"]
        self.assertTrue(metric["gating"])
        self.assertEqual(metric["status"], "fail")

    def test_manifest_cannot_enable_preservation_outside_clean_and_open_assets(self):
        self.assertEqual(self._run(0.0, ["--acceptance", "--report-only"], category="clean"), 0)
        for category in ("ai_stress", "rigged", "textured", "multimesh"):
            with self.subTest(category=category):
                self.assertEqual(self._run(0.0, ["--acceptance"], category=category), 2)
                self.assertEqual(self._run(0.0, ["--acceptance", "--report-only"], category=category), 2)
        self.assertEqual(self._run(0.0, ["--acceptance"], category="ai_stress", boundary_intent="observe"), 0)

    def test_deliberate_repair_requires_declaration_and_is_not_preservation(self):
        self.assertEqual(self._run(0.01, ["--acceptance"], boundary_intent="repair"), 2)
        reason = "remove an intentionally open repair seam"
        self.assertEqual(self._run(0.01, ["--acceptance"], boundary_intent="repair", boundary_reason=reason), 0)
        metric = json.loads(self.report.read_text())["cases"][0]["boundary_conservation"]["source_fidelity"]
        self.assertFalse(metric["gating"])
        self.assertEqual(metric["intent_reason"], reason)
        self.assertEqual(metric["status"], "fail")  # Geometry still measured; policy intentionally separate.

    def test_preserve_requires_available_reciprocal_measurements(self):
        for evidence in (None, {}, {"status": "no_rims"}, {"status": "pass", "input_rims": 0},
                         {"status": "pass", "input_rims": 1, "output_rims": 1, "pairs": []},
                         {"status": None}, {"status": "ambiguous", "reasons": ["tie"]}):
            with self.subTest(evidence=evidence):
                row = {"boundary_conservation": {"source_fidelity": evidence}}
                expected = "ambiguous" if evidence and evidence.get("status") == "ambiguous" else "unmeasured"
                result = gate.annotate_rim_policy(row, "preserve", "", True)
                self.assertTrue(result["gating"])
                self.assertEqual(result["status"], expected, result)

    def test_bad_manifest_case_identifiers_are_rejected(self):
        for kwargs in ({"id": ""}, {"targets": [0]}, {"targets": ["1"]}, {"targets": [1, 1]}):
            self.assertEqual(self._run(0.0, ["--acceptance"], **kwargs), 2)


if __name__ == "__main__":
    unittest.main()
