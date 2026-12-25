#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Contract tests for the #261 unified downstream JSON envelope and report.

Run from the repository root::

    PYTHONUTF8=1 python tools/metrics/test_downstream_contract.py
"""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import downstream_common as dc  # noqa: E402
import downstream_decal as dl  # noqa: E402
import downstream_deform as dd  # noqa: E402
import downstream_subd as ds  # noqa: E402
import downstream_uvbake as du  # noqa: E402


def run_tool(script, args):
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    return subprocess.run(
        [sys.executable, os.path.join(HERE, script)] + list(args),
        cwd=ROOT, capture_output=True, text=True, encoding="utf-8",
        errors="replace", env=env,
    )


def run_report(args, env=None):
    e = dict(os.environ)
    e["PYTHONUTF8"] = "1"
    if env:
        e.update(env)
    return subprocess.run(
        [sys.executable, os.path.join(HERE, "downstream_report.py")] + list(args),
        cwd=ROOT, capture_output=True, text=True, encoding="utf-8",
        errors="replace", env=e,
    )


def write_cube_obj(path):
    verts = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0),
             (0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1)]
    faces = [(1, 4, 3, 2), (5, 6, 7, 8), (1, 2, 6, 5),
             (4, 8, 7, 3), (1, 5, 8, 4), (2, 3, 7, 6)]
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        for v in verts:
            fh.write("v %g %g %g\n" % v)
        for face in faces:
            fh.write("f " + " ".join(str(i) for i in face) + "\n")


def write_plane_obj(path, n=2):
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        for j in range(n + 1):
            for i in range(n + 1):
                fh.write("v %.6g %.6g 0\n" % (i / float(n), j / float(n)))
        for j in range(n):
            for i in range(n):
                a = j * (n + 1) + i + 1
                fh.write("f %d %d %d %d\n" % (a, a + 1, a + n + 2, a + n + 1))


def write_uv_plane_obj(path):
    # Two quads sharing an edge but with distinct UV islands (a clean UV seam).
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("v 0 0 0\nv 1 0 0\nv 2 0 0\nv 0 1 0\nv 1 1 0\nv 2 1 0\n")
        fh.write("vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n")
        fh.write("vt 0.5 0\nvt 1 0\nvt 1 1\nvt 0.5 1\n")
        fh.write("f 1/1 2/2 5/3 4/4\n")
        fh.write("f 2/5 3/6 6/7 5/8\n")


class ContractTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = self._tmp.name
        self.cube = os.path.join(self.tmp, "cube.obj")
        self.plane = os.path.join(self.tmp, "plane.obj")
        self.uv = os.path.join(self.tmp, "uv_plane.obj")
        write_cube_obj(self.cube)
        write_plane_obj(self.plane)
        write_uv_plane_obj(self.uv)
        self.subd_report = ds.analyze_files(
            self.cube, reference_path=self.cube, max_level=1,
            crease_angle_deg=60.0, samples_per_level=128, limit_depth=1)
        parser = dd.build_parser()
        self.deform_report = dd.build_report(
            parser.parse_args(["--mode", "twist", "--angle-deg", "30"]))
        self.uv_report = du.compute_metrics(du.load_obj(self.uv), resolution=16)
        prim = dl.build_primitive("plane")
        mesh = dl.build_fixture_mesh(prim, resolution=8)
        self.decal_report = dl.evaluate_mesh(
            prim, mesh, {"kind": "fixture", "parameters": {"resolution": 8}})
        self.reports = {
            "downstream_subd": self.subd_report,
            "downstream_deform": self.deform_report,
            "downstream_uvbake": self.uv_report,
            "downstream_decal": self.decal_report,
        }

    def tearDown(self):
        self._tmp.cleanup()

    # ---- envelope / direction contract ---------------------------------

    def test_success_envelopes(self):
        tools = set()
        directions_seen = set()
        for name, rep in self.reports.items():
            self.assertEqual(dc.validate_envelope(rep), [], name)
            self.assertEqual(rep["schema"], dc.SCHEMA)
            self.assertEqual(rep["tool"], name)
            self.assertTrue(rep["ok"])
            self.assertIsInstance(rep["version"], int)
            self.assertIsInstance(rep["input"], dict)
            self.assertIsInstance(rep["parameters"], dict)
            self.assertIsInstance(rep["metrics"], dict)
            self.assertTrue(rep["metrics"], name)
            self.assertIsInstance(rep["definitions"], dict)
            self.assertTrue(rep["definitions"], name)
            self.assertIsInstance(rep["limitations"], list)
            self.assertTrue(rep["limitations"], name)
            self.assertIsInstance(rep["warnings"], list)
            self.assertTrue(rep["directions"], name)
            tools.add(rep["tool"])
            for metric_id, meta in rep["directions"].items():
                self.assertIn(meta["direction"], dc.VALID_DIRECTIONS, metric_id)
                self.assertIsInstance(meta["unit"], str, metric_id)
                self.assertTrue(meta["unit"], metric_id)
                self.assertIsInstance(meta["path"], str, metric_id)
                self.assertTrue(meta["path"], metric_id)
                self.assertIn("ideal", meta, metric_id)
                self.assertIn("group", meta, metric_id)
                self.assertTrue(meta["group"], metric_id)
                if meta["ideal"] is not None:
                    self.assertIsInstance(meta["ideal"], (int, float), metric_id)
                directions_seen.add(meta["direction"])
                # The declared path must resolve on the representative fixture.
                resolved = dc._resolve_wildcards(rep, meta["path"])
                self.assertTrue(resolved, "%s: unresolved path %s" % (name, meta["path"]))
                for idxs, raw in resolved:
                    self.assertFalse(any(i is None for i in idxs),
                                     "%s: missing list at %s" % (name, meta["path"]))
                    self.assertIsNot(raw, dc.MISSING,
                                     "%s: missing key %s" % (name, meta["path"]))
            rows = dc.extract_metric_rows(rep)
            self.assertTrue(rows, name)
            self.assertTrue(any(r["value"] is not None for r in rows), name)
            for row in rows:
                for key in ("metric", "value", "direction", "ideal", "unit"):
                    self.assertIn(key, row)
        self.assertEqual(tools, {
            "downstream_subd", "downstream_deform",
            "downstream_uvbake", "downstream_decal",
        })
        self.assertEqual(directions_seen, {"lower", "higher", "ideal"})
        # Primary metric sanity on the representative fixtures.
        subd_rows = {r["metric"]: r for r in dc.extract_metric_rows(self.subd_report)}
        self.assertAlmostEqual(subd_rows["levels[0].deviation.rms_norm"]["value"], 0.0, places=12)
        self.assertIsNotNone(subd_rows["levels[0].volume.rel_drift"]["value"])
        self.assertIsNotNone(subd_rows["limit.deviation.rms_norm"]["value"])
        self.assertIsNotNone(subd_rows["cli_alignment.rms_pct_diag"]["value"])
        uv_rows = {r["metric"]: r for r in dc.extract_metric_rows(self.uv_report)}
        self.assertIsNotNone(uv_rows["bake_proxy.normal.angle_deg.mean"]["value"])
        self.assertIsNotNone(uv_rows["bake_proxy.seam_continuity.normal_jump_deg.max"]["value"])
        self.assertIsNotNone(uv_rows["texel_density.distribution.mean"]["value"])
        deform_rows = {r["metric"]: r for r in dc.extract_metric_rows(self.deform_report)}
        self.assertIsNotNone(deform_rows["volume.ratio"]["value"])
        self.assertIsNotNone(deform_rows["joint_collapse.collapse"]["value"])
        decal_rows = {r["metric"]: r for r in dc.extract_metric_rows(self.decal_report)}
        self.assertEqual(decal_rows["summary.face_normal_rms_deg"]["value"], 0.0)
        self.assertIsNotNone(decal_rows["summary.decal_displacement_rms_rel"]["value"])

    def test_opt_in_decal_edge_bands_do_not_change_report_metrics(self):
        path = os.path.join(self.tmp, "clipped-plane.obj")
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("v -0.75 -1 0\nv 1 -1 0\nv 1 1 0\nv -0.75 1 0\nf 1 2 3 4\n")
        args = ["evaluate", "--primitive", "plane", "--mesh", path, "--json", "-"]
        legacy = run_tool("downstream_decal.py", args)
        opt_in = run_tool("downstream_decal.py", args + ["--edge-band-max-distance-rel", "0.012"])
        self.assertEqual(legacy.returncode, 0, legacy.stderr)
        self.assertEqual(opt_in.returncode, 0, opt_in.stderr)
        report = json.loads(opt_in.stdout)
        self.assertEqual(dc.validate_envelope(report), [])
        bands = {r["edge"]: r for r in report.pop("decal_edge_bands")["bands"]}
        self.assertEqual((bands["u_min"]["matched_count"], bands["u_min"]["sample_count"]), (0, 36))
        self.assertEqual(bands["u_max"]["matched_fraction"], 1.0)
        self.assertIsNone(bands["u_min"]["matched_normal_drift_deg"]["rms"])
        self.assertEqual(report["parameters"].pop("edge_band_max_distance_rel"), 0.012)
        self.assertEqual(report, json.loads(legacy.stdout))

    def test_legacy_fields_preserved(self):
        subd = self.subd_report
        for key in ("control", "reference", "settings", "normalization",
                    "levels", "limit", "cli_alignment"):
            self.assertIn(key, subd)
        self.assertEqual(subd["legacy_schema"], ds.LEGACY_SCHEMA)
        self.assertEqual(subd["levels"][0]["level"], 1)
        self.assertEqual(subd["control"]["path"], self.cube)
        deform = self.deform_report
        for key in ("input", "pose", "mesh", "metrics"):
            self.assertIn(key, deform)
        for key in ("volume", "area", "edge_stretch", "quad_distortion", "joint_collapse"):
            self.assertIn(key, deform["metrics"])
        self.assertIn("warnings", deform["input"])
        uv = self.uv_report
        for key in ("file", "parameters", "warnings", "mesh", "stretch",
                    "texel_density", "seams", "bake_proxy", "definitions", "limitations"):
            self.assertIn(key, uv)
        self.assertIn("seam_continuity", uv["bake_proxy"])
        decal = self.decal_report
        for key in ("input", "primitive", "mesh", "decal_drift",
                    "normal_fluctuation", "summary", "definitions", "limitations"):
            self.assertIn(key, decal)
        self.assertEqual(decal["metrics"], decal["summary"])

    # ---- CLI success / error envelopes ---------------------------------

    def test_cli_success_envelopes(self):
        cases = [
            ("downstream_subd.py", [self.cube, "--reference", self.cube,
                                     "--max-level", "1", "--samples", "64", "--limit-depth", "1"]),
            ("downstream_deform.py", ["--mode", "bend", "--angle-deg", "30"]),
            ("downstream_uvbake.py", [self.uv, "--resolution", "16"]),
            ("downstream_decal.py", ["fixture", "--primitive", "plane",
                                     "--resolution", "8", "--json", "-"]),
        ]
        for script, args in cases:
            proc = run_tool(script, args)
            self.assertEqual(proc.returncode, 0, script + ": " + proc.stderr[:300])
            payload = json.loads(proc.stdout)
            self.assertEqual(dc.validate_envelope(payload), [], script)
            self.assertTrue(payload["ok"], script)
            self.assertTrue(payload["directions"], script)

    def test_cli_error_envelopes(self):
        err_json = os.path.join(self.tmp, "subd_error.json")
        missing = os.path.join(self.tmp, "missing.obj")
        proc = run_tool("downstream_subd.py",
                        [missing, "--analytic", "plane", "--json", err_json])
        self.assertEqual(proc.returncode, 2)
        payload = json.loads(proc.stdout)
        self.assertEqual(dc.validate_envelope(payload), [], "subd error")
        self.assertFalse(payload["ok"])
        self.assertEqual(payload["tool"], "downstream_subd")
        self.assertEqual(payload["error"]["code"], "input_not_found")
        self.assertIn("not found", payload["error"]["message"])
        self.assertIn("downstream_subd: error", proc.stderr)
        with open(err_json, "r", encoding="utf-8") as fh:
            self.assertEqual(json.load(fh), payload)

        proc = run_tool("downstream_deform.py", ["--weight-gain", "1.5"])
        self.assertEqual(proc.returncode, 2)
        payload = json.loads(proc.stdout)
        self.assertEqual(dc.validate_envelope(payload), [], "deform error")
        self.assertFalse(payload["ok"])
        self.assertEqual(payload["tool"], "downstream_deform")
        self.assertEqual(payload["error"]["code"], "invalid_input")
        self.assertIn("weight-gain", payload["error"]["message"])
        self.assertIn("error:", proc.stderr)

        no_uv = os.path.join(self.tmp, "no_uv.obj")
        with open(no_uv, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n")
        proc = run_tool("downstream_uvbake.py", [no_uv])
        self.assertEqual(proc.returncode, 2)
        payload = json.loads(proc.stdout)
        self.assertEqual(dc.validate_envelope(payload), [], "uvbake error")
        self.assertFalse(payload["ok"])
        self.assertEqual(payload["tool"], "downstream_uvbake")
        self.assertEqual(payload["error"]["code"], "invalid_input")
        self.assertIn("UV", payload["error"]["message"])
        self.assertIn("UV", proc.stderr)

        proc = run_tool("downstream_decal.py",
                        ["evaluate", "--primitive", "plane", "--mesh", missing, "--json", "-"])
        self.assertEqual(proc.returncode, 2)
        payload = json.loads(proc.stdout)
        self.assertEqual(dc.validate_envelope(payload), [], "decal error")
        self.assertFalse(payload["ok"])
        self.assertEqual(payload["tool"], "downstream_decal")
        self.assertEqual(payload["error"]["code"], "input_not_found")
        self.assertIn("mesh not found", payload["error"]["message"])
        self.assertIn("mesh not found", proc.stderr)

    # ---- direction status semantics ------------------------------------

    def test_direction_status(self):
        lower = {"direction": "lower", "ideal": 0.0}
        higher = {"direction": "higher", "ideal": None}
        ideal = {"direction": "ideal", "ideal": 1.0}
        self.assertEqual(dc.direction_status(1.0, 2.0, lower), "improved")
        self.assertEqual(dc.direction_status(2.0, 1.0, lower), "degraded")
        self.assertEqual(dc.direction_status(1.0, 1.0, lower), "unchanged")
        self.assertEqual(dc.direction_status(2.0, 1.0, higher), "improved")
        self.assertEqual(dc.direction_status(1.0, 2.0, higher), "degraded")
        self.assertEqual(dc.direction_status(0.99, 0.95, ideal), "improved")
        self.assertEqual(dc.direction_status(0.95, 0.99, ideal), "degraded")
        self.assertEqual(dc.direction_status(0.99, 0.99, ideal), "unchanged")
        self.assertEqual(dc.direction_status(1.0, None, lower), "no_baseline")
        self.assertEqual(dc.direction_status(None, 1.0, lower), "not_applicable")
        self.assertEqual(dc.direction_status(1.000000000001, 1.0, lower), "unchanged")

    # ---- downstream_report ---------------------------------------------

    def _write_tool_jsons(self):
        paths = {}
        specs = [
            ("subd", "downstream_subd.py", [self.cube, "--reference", self.cube,
                                             "--max-level", "1", "--samples", "64", "--limit-depth", "1"]),
            ("deform", "downstream_deform.py", ["--mode", "bend", "--angle-deg", "30"]),
            ("uv", "downstream_uvbake.py", [self.uv, "--resolution", "16"]),
            ("decal", "downstream_decal.py", ["fixture", "--primitive", "plane",
                                                "--resolution", "8", "--json", "-"]),
        ]
        for key, script, args in specs:
            path = os.path.join(self.tmp, "%s.json" % key)
            proc = run_tool(script, args + (["--json", path] if script != "downstream_decal.py" else []))
            self.assertEqual(proc.returncode, 0, proc.stderr[:300])
            if script == "downstream_decal.py":
                with open(path, "w", encoding="utf-8", newline="\n") as fh:
                    fh.write(proc.stdout)
            paths[key] = path
        return paths

    def test_report_multi_tool_json_markdown_text(self):
        paths = self._write_tool_jsons()
        out_json = os.path.join(self.tmp, "report.json")
        out_md = os.path.join(self.tmp, "report.md")
        out_txt = os.path.join(self.tmp, "report.txt")
        args = []
        for label, key in (("subd", "subd"), ("deform", "deform"), ("uv", "uv"), ("decal", "decal")):
            args += ["--input", "%s=%s" % (label, paths[key])]
        args += ["--json", out_json, "--markdown", out_md, "--text", out_txt]
        proc = run_report(args)
        self.assertEqual(proc.returncode, 0, proc.stderr[:300])
        with open(out_json, "r", encoding="utf-8") as fh:
            report = json.load(fh)
        self.assertEqual(report["schema"], dc.REPORT_SCHEMA)
        self.assertTrue(report["ok"])
        self.assertEqual(report["summary"]["tools"], 4)
        self.assertEqual(report["summary"]["failed"], 0)
        self.assertGreater(report["summary"]["rows"], 0)
        self.assertEqual(report["summary"]["no_baseline"], report["summary"]["rows"])
        self.assertEqual({r["tool"] for r in report["results"]},
                         {"downstream_subd", "downstream_deform",
                          "downstream_uvbake", "downstream_decal"})
        tools_in_rows = {row["tool"] for row in report["rows"]}
        self.assertEqual(len(tools_in_rows), 4)
        for row in report["rows"]:
            self.assertIn(row["direction"], dc.VALID_DIRECTIONS)
            self.assertTrue(row["unit"])
            self.assertEqual(row["status"], "no_baseline")
            self.assertIsNone(row["baseline"])
        with open(out_md, "r", encoding="utf-8") as fh:
            md = fh.read()
        self.assertIn("# Downstream Benchmark Report", md)
        self.assertIn("| Tool | Label | Metric | Value | Direction | Ideal | Unit | Baseline | Status |", md)
        self.assertIn("downstream_subd", md)
        self.assertIn("no_baseline", md)
        with open(out_txt, "r", encoding="utf-8") as fh:
            txt = fh.read()
        self.assertIn("[downstream_report]", txt)
        self.assertIn("direction", txt)
        self.assertIn("status", txt)
        self.assertIn("downstream_subd", txt)
        # deterministic report output
        out_json2 = os.path.join(self.tmp, "report2.json")
        proc2 = run_report(args[:-6] + ["--json", out_json2, "--markdown", out_md + "2", "--text", out_txt + "2"])
        self.assertEqual(proc2.returncode, 0, proc2.stderr[:300])
        with open(out_json, "rb") as fh1, open(out_json2, "rb") as fh2:
            self.assertEqual(fh1.read(), fh2.read())

    def test_report_baseline_status_and_report_as_baseline(self):
        low = os.path.join(self.tmp, "twist15.json")
        high = os.path.join(self.tmp, "twist45.json")
        for path, angle in ((low, "15"), (high, "45")):
            proc = run_tool("downstream_deform.py",
                            ["--mode", "twist", "--angle-deg", angle, "--json", path, "--quiet"])
            self.assertEqual(proc.returncode, 0, proc.stderr[:300])
        out_json = os.path.join(self.tmp, "cmp.json")
        out_md = os.path.join(self.tmp, "cmp.md")
        out_txt = os.path.join(self.tmp, "cmp.txt")
        proc = run_report(["--input", "cand=" + high, "--baseline", low,
                           "--json", out_json, "--markdown", out_md, "--text", out_txt])
        self.assertEqual(proc.returncode, 0, proc.stderr[:300])
        with open(out_json, "r", encoding="utf-8") as fh:
            report = json.load(fh)
        self.assertEqual(report["summary"]["degraded"], report["summary"]["rows"])
        self.assertEqual(report["summary"]["improved"], 0)
        self.assertTrue(all(r["baseline"] is not None for r in report["rows"]))
        with open(out_md, "r", encoding="utf-8") as fh:
            self.assertIn("degraded", fh.read())
        with open(out_txt, "r", encoding="utf-8") as fh:
            self.assertIn("degraded", fh.read())
        # Reverse comparison -> improved.
        out_rev = os.path.join(self.tmp, "cmp_rev.json")
        proc = run_report(["--input", "cand=" + low, "--baseline", high, "--json", out_rev])
        self.assertEqual(proc.returncode, 0, proc.stderr[:300])
        with open(out_rev, "r", encoding="utf-8") as fh:
            rev = json.load(fh)
        self.assertEqual(rev["summary"]["improved"], rev["summary"]["rows"])
        # Report JSON as baseline (label-independent fallback by tool+metric).
        base_report = os.path.join(self.tmp, "base_report.json")
        proc = run_report(["--input", "base=" + low, "--json", base_report])
        self.assertEqual(proc.returncode, 0, proc.stderr[:300])
        out_json2 = os.path.join(self.tmp, "cmp_from_report.json")
        proc = run_report(["--input", "cand=" + high, "--baseline", base_report,
                           "--json", out_json2])
        self.assertEqual(proc.returncode, 0, proc.stderr[:300])
        with open(out_json2, "r", encoding="utf-8") as fh:
            report2 = json.load(fh)
        self.assertEqual(report2["summary"]["degraded"], report2["summary"]["rows"])

    def test_report_invocation_mode(self):
        out_json = os.path.join(self.tmp, "called.json")
        call1 = {"tool": "subd", "label": "subd_plane",
                 "args": [self.plane, "--analytic", "plane", "--max-level", "1",
                          "--samples", "32", "--limit-depth", "1"]}
        call2 = {"tool": "decal", "label": "decal_fx",
                 "args": ["fixture", "--primitive", "plane", "--resolution", "8"]}
        proc = run_report(["--call", json.dumps(call1), "--call", json.dumps(call2),
                           "--json", out_json])
        self.assertEqual(proc.returncode, 0, proc.stderr[:400])
        with open(out_json, "r", encoding="utf-8") as fh:
            report = json.load(fh)
        self.assertTrue(report["ok"])
        self.assertEqual(report["summary"]["tools"], 2)
        self.assertEqual({r["label"] for r in report["results"]}, {"subd_plane", "decal_fx"})
        self.assertEqual({r["tool"] for r in report["results"]},
                         {"downstream_subd", "downstream_decal"})
        self.assertGreater(report["summary"]["rows"], 0)
        # Also check --calls-file path.
        calls_file = os.path.join(self.tmp, "calls.json")
        with open(calls_file, "w", encoding="utf-8", newline="\n") as fh:
            json.dump([call2], fh)
        proc = run_report(["--calls-file", calls_file])
        self.assertEqual(proc.returncode, 0, proc.stderr[:300])
        payload = json.loads(proc.stdout)
        self.assertEqual(payload["summary"]["tools"], 1)
        self.assertEqual(payload["results"][0]["tool"], "downstream_decal")

    def test_report_with_error_envelope(self):
        proc = run_tool("downstream_deform.py", ["--mode", "none", "--angle-deg", "10"])
        self.assertEqual(proc.returncode, 2)
        err_path = os.path.join(self.tmp, "error.json")
        with open(err_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(proc.stdout)
        out_json = os.path.join(self.tmp, "err_report.json")
        rc = run_report(["--input", err_path, "--json", out_json])
        self.assertEqual(rc.returncode, 0, rc.stderr[:300])
        with open(out_json, "r", encoding="utf-8") as fh:
            report = json.load(fh)
        self.assertFalse(report["ok"])
        self.assertEqual(report["summary"]["failed"], 1)
        self.assertEqual(report["summary"]["rows"], 0)
        self.assertFalse(report["results"][0]["ok"])
        self.assertEqual(report["results"][0]["error"]["code"], "invalid_input")
        self.assertIn("identity pose", report["results"][0]["error"]["message"])
        md = run_report(["--input", err_path, "--markdown", "-"])
        self.assertIn("FAILED", md.stdout)
        txt = run_report(["--input", err_path, "--text", "-"])
        self.assertIn("FAILED", txt.stdout)

    def test_report_no_inputs_exit_2(self):
        proc = run_report([])
        self.assertEqual(proc.returncode, 2)
        self.assertIn("no inputs", proc.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
