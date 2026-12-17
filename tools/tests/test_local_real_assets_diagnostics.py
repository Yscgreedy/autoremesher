#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Self-check for the read-only #261/#262/#263 diagnostics in local_real_assets.py."""

from __future__ import annotations

import json
import os
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
GATES_DIR = os.path.join(os.path.dirname(HERE), "gates")
if GATES_DIR not in sys.path:
    sys.path.insert(0, GATES_DIR)

import local_real_assets as lra  # noqa: E402


def write_grid_obj(path):
    n = 2
    verts = []
    for j in range(n + 1):
        for i in range(n + 1):
            verts.append((float(i) / n, float(j) / n, 0.0))
    faces = []
    for j in range(n):
        for i in range(n):
            a = j * (n + 1) + i
            b = a + 1
            c = b + (n + 1)
            d = a + (n + 1)
            faces.append((a, b, c, d))
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("# read-only diagnostics fixture\n")
        for x, y, z in verts:
            fh.write("v %.17g %.17g %.17g\n" % (x, y, z))
        for j in range(n + 1):
            for i in range(n + 1):
                fh.write("vt %.17g %.17g\n" % (float(i) / n, float(j) / n))
        for f in faces:
            corners = " ".join("%d/%d" % (idx + 1, idx + 1) for idx in f)
            fh.write("f " + corners + "\n")


class ReadonlyDiagnosticsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="lra_diag_test_")
        self.mesh = os.path.join(self.tmp.name, "grid.obj")
        write_grid_obj(self.mesh)

    def tearDown(self):
        self.tmp.cleanup()

    def test_summary_is_compact_readonly_and_ok(self):
        diag = lra.readonly_diagnostics_summary(self.mesh, self.mesh)
        self.assertIs(diag["gating"], False)
        for key in ("topology_invariants", "face_budget", "downstream_proxies"):
            self.assertIn(key, diag)
            self.assertIs(diag[key]["gating"], False)
            self.assertEqual(diag[key]["status"], "ok", (key, diag[key]))
        topo = diag["topology_invariants"]
        self.assertEqual(topo["non_manifold_edges"], 0)
        self.assertEqual(topo["boundary_walks"], 1)
        budget = diag["face_budget"]
        self.assertIn("planar_core", budget["region_face_ratios"])
        proxy = diag["downstream_proxies"]
        for key in ("subd", "deform", "uvbake"):
            self.assertIs(proxy[key]["gating"], False)
            self.assertEqual(proxy[key]["status"], "ok", (key, proxy[key]))
        self.assertEqual(proxy["subd"]["settings"], {"max_level": 1, "samples": 512, "limit_depth": 1})
        self.assertEqual(proxy["deform"]["pose"], {"mode": "bend", "angle_deg": 30.0})
        self.assertEqual(proxy["uvbake"]["resolution"], 256)

    def test_missing_or_non_obj_outputs_skip_without_raising(self):
        missing = os.path.join(self.tmp.name, "missing.obj")
        diag = lra.readonly_diagnostics_summary(missing, self.mesh)
        self.assertIs(diag["gating"], False)
        self.assertEqual(diag["topology_invariants"]["status"], "skipped")
        self.assertEqual(diag["face_budget"]["status"], "skipped")
        self.assertEqual(diag["downstream_proxies"]["status"], "skipped")
        glb = os.path.join(self.tmp.name, "out.glb")
        with open(glb, "wb") as fh:
            fh.write(b"not a real glb")
        diag_glb = lra.readonly_diagnostics_summary(glb, self.mesh)
        self.assertIs(diag_glb["gating"], False)
        self.assertEqual(diag_glb["topology_invariants"]["status"], "error")
        self.assertEqual(diag_glb["face_budget"]["status"], "skipped")
        self.assertEqual(diag_glb["downstream_proxies"]["status"], "skipped")

    def test_case_ok_and_verdict_are_not_gated_by_diagnostics(self):
        events = '{"type":"result","quads":4,"morph":{"quads":4,"quadRatioPct":100.0,"budgetErrPct":0.0,"scaledJacobianMin":1.0,"scaledJacobianNegativePct":0.0,"quadAngleWithin60To120Pct":100.0,"selfIntersectingFaces":0,"valenceMax":4,"valenceMaxInterior":4,"valenceMaxBoundary":4,"valenceAboveSix":0,"irregularVertexPct":0.0},"topology":{"exported":{"nonManifoldEdges":0,"boundaryEdges":16}},"deviation":{"symmetricRmsPctDiag":0.0,"hausdorffPctDiag":0.0},"flow":{}}\n'

        def fake_run(cmd, capture_output=True, text=True, check=False):
            out = cmd[cmd.index("--output") + 1]
            write_grid_obj(out)
            return mock.Mock(returncode=0, stdout=events, stderr="")

        asset = {"id": "grid", "category": "clean", "preset": "organic"}
        with mock.patch.object(lra.subprocess, "run", side_effect=fake_run):
            row = lra.run_obj_case("fake-binary", asset, self.mesh, 4, self.tmp.name, 45.0,
                                   diagnostics=True)
        self.assertTrue(row["ok"], row.get("note"))
        self.assertEqual(row["self_intersections"], 0)
        self.assertIn("readonly_diagnostics", row)
        self.assertIs(row["readonly_diagnostics"]["gating"], False)
        self.assertEqual(row["readonly_diagnostics"]["topology_invariants"]["status"], "ok")
        with mock.patch.object(lra.subprocess, "run", side_effect=fake_run):
            row_off = lra.run_obj_case("fake-binary", asset, self.mesh, 4, self.tmp.name, 45.0,
                                       diagnostics=False)
        self.assertTrue(row_off["ok"])
        self.assertNotIn("readonly_diagnostics", row_off)

    def test_baseline_update_excludes_readonly_diagnostics(self):
        assets_dir = os.path.join(self.tmp.name, "assets")
        os.makedirs(assets_dir, exist_ok=True)
        with open(os.path.join(assets_dir, "manifest.json"), "w", encoding="utf-8") as fh:
            json.dump({"assets": [{"id": "grid", "category": "clean", "path": "grid.obj",
                                    "targets": [4], "preset": "organic"}]}, fh)
        baseline = os.path.join(self.tmp.name, "baseline.json")
        row = {"name": "grid", "category": "clean", "target_quads": 4, "ok": True,
               "seconds": 0.1, "rc": 0, "note": "ok",
               "measurement_complete": True,
               "boundary_conservation": {
                   "gating": False, "status": "green", "input_boundary_edges": 16,
                   "output_boundary_edges": 16, "input_loop_walk_count": 1,
                   "output_loop_walk_count": 1, "input_boundary_component_count": 1,
                   "output_boundary_component_count": 1, "missing_rims": 0, "new_loops": 0,
                   "fragmented_rims": 0, "merged_rims": 0},
               "readonly_diagnostics": {"gating": False},
               "sym_rms_pct_diag": 0.0, "hausdorff_pct_diag": 0.0, "subd1_rms_pct_diag": 0.0,
               "sj_neg_pct": 0.0, "self_intersections": 0, "non_manifold_edges": 0,
               "angle_60_120_pct": 100.0, "valence_max": 4}
        argv = ["local_real_assets.py", "--bin", "fake", "--assets-dir", assets_dir,
                "--suite", "clean", "--update-baseline", baseline]
        with mock.patch.object(lra, "run_obj_case", return_value=row), \
                mock.patch.object(sys, "argv", argv):
            rc = lra.main()
        self.assertEqual(rc, 0)
        with open(baseline, encoding="utf-8") as fh:
            saved = json.load(fh)
        self.assertNotIn("readonly_diagnostics", saved["cases"][0])
        self.assertNotIn("measurement_complete", saved["cases"][0])
        self.assertNotIn("boundary_conservation", saved["cases"][0])


if __name__ == "__main__":
    unittest.main(verbosity=2)
