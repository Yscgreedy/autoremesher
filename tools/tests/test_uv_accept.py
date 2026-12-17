import contextlib
import io
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import uv_accept  # noqa: E402


class UvAcceptTests(unittest.TestCase):
    def run_gate(self, **stats):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            executable = root / "cli"
            executable.touch()
            report = root / "report.json"
            help_args = []
            bake_args = []

            def fake_help(command, **_options):
                help_args.append(command[1])
                text = "--no-uv-split-self-overlap" if command[1] == "--help-all" else ""
                return subprocess.CompletedProcess(command, 0, stdout=text)

            def fake_run(_binary, args):
                bake_args.append(args)
                Path(args[args.index("-o") + 1]).write_text("v 0 0 0\nf 1 1 1\n")
                event = {"type": "result", "uvStats": {
                    "requiredRes16Texel": 275, "suggestedTexelRes16": 1024, **stats,
                }}
                return subprocess.CompletedProcess(args, 0, stdout=json.dumps(event)), 0.0

            args = [str(executable), "--binary", str(executable), "--asset", "case=unused",
                    "--out", folder, "--json", str(report)]
            with patch.object(sys, "argv", args), patch.object(uv_accept, "run", side_effect=fake_run):
                with patch.object(uv_accept.subprocess, "run", side_effect=fake_help):
                    with contextlib.redirect_stdout(io.StringIO()):
                        rc = uv_accept.main()
            return rc, json.loads(report.read_text()), help_args, bake_args

    def test_zero_is_measured_and_expert_switch_is_used(self):
        rc, report, help_args, bake_args = self.run_gate(overlapPct=0.0, seamsPer1kFaces=0.0)
        self.assertEqual(rc, 0)
        self.assertEqual(report["failures"], [])
        self.assertEqual(help_args, ["--help-all"])
        self.assertNotIn("--no-uv-split-self-overlap", bake_args[0])
        self.assertIn("--no-uv-split-self-overlap", bake_args[1])
        self.assertTrue(report["rows"][0]["meshIdentical"])

    def test_missing_is_a_clean_failure(self):
        rc, report, _help_args, _bake_args = self.run_gate()
        self.assertEqual(rc, 1)
        self.assertEqual(report["failures"], ["case carries no overlapPct", "case carries no seamsPer1kFaces"])

    def test_invalid_values_do_not_count_as_measurements(self):
        rc, report, _help_args, _bake_args = self.run_gate(overlapPct=float("nan"), seamsPer1kFaces=-1)
        self.assertEqual(rc, 1)
        self.assertEqual(len(report["failures"]), 2)

    def test_limits_remain_hard(self):
        rc, report, _help_args, _bake_args = self.run_gate(overlapPct=1.01, seamsPer1kFaces=800.01)
        self.assertEqual(rc, 1)
        self.assertEqual(len(report["failures"]), 2)


if __name__ == "__main__":
    unittest.main()
