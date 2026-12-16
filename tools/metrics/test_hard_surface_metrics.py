#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_hard_surface_metrics — 合成夹具上的恒等 / 单调 / 确定性 / CLI-JSON 错误路径自检。

运行:
  PYTHONUTF8=1 python -m unittest tools/metrics/test_hard_surface_metrics.py
"""

from __future__ import annotations

import copy
import json
import math
import os
import subprocess
import sys
import tempfile
import unittest

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import hard_surface_metrics as hsm  # noqa: E402

TOOL = os.path.join(HERE, "hard_surface_metrics.py")


def make_params(**overrides):
    p = copy.deepcopy(hsm.DEFAULT_PARAMS)
    p.update(overrides)
    return p


def eval_fixture(primitive, fixture_kw=None, eval_kw=None):
    fixture_kw = dict(fixture_kw or {})
    v, f, meta = hsm.make_fixture(primitive, **fixture_kw)
    core = hsm.MeshCore(v, f)
    return hsm.evaluate_report(core, primitive=primitive, params=make_params(**(eval_kw or {})))


def run_cli(args):
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    env["PYTHONIOENCODING"] = "utf-8"
    proc = subprocess.run(
        [sys.executable, TOOL] + list(args),
        cwd=ROOT,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        env=env,
        timeout=120,
    )
    return proc.returncode, proc.stdout, proc.stderr


def all_numbers_finite(obj):
    if isinstance(obj, dict):
        return all(all_numbers_finite(v) for v in obj.values())
    if isinstance(obj, (list, tuple)):
        return all(all_numbers_finite(v) for v in obj)
    if isinstance(obj, bool) or obj is None or isinstance(obj, str):
        return True
    if isinstance(obj, (int, float)):
        return math.isfinite(float(obj))
    return False


def extract_plane_series(report):
    m = report["metrics"]
    pn = m["normal_fluctuation"]["planar"]
    return {
        "p2v": m["planarity"]["peak_to_valley"]["max"],
        "ratio": m["planarity"]["ratio_p2v"]["max"],
        "face": pn["face_normal_deviation_deg"]["p95"],
        "vertex": pn["vertex_normal_deviation_deg"]["p95"],
        "ripple": pn["specular_ripple_proxy"]["p95"],
    }


class HardSurfaceMetricsTests(unittest.TestCase):
    # ---------------- geometry helpers ----------------
    def test_geometry_helpers_known_answers(self):
        tri = np.array([[[0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [0.0, 1.0, 0.0]]])
        pts = np.array([[0.2, 0.2, 1.0], [-1.0, 0.0, 0.0], [0.5, 0.5, 0.0], [2.0, 0.0, 0.0]], dtype=float)
        d, idx = hsm.nearest_triangle_points(pts, tri)
        np.testing.assert_allclose(d, [1.0, 1.0, 0.0, 1.0], atol=1e-12)
        self.assertTrue(np.all(idx == 0))
        A = np.array([[0.0, 0.0, 0.0], [0.0, 0.0, 0.0]])
        B = np.array([[1.0, 0.0, 0.0], [0.0, 1.0, 0.0]])
        P = np.array([[0.5, 0.0, 0.0], [2.0, 0.0, 0.0]], dtype=float)
        np.testing.assert_allclose(hsm.min_point_to_segments(P, A, B), [0.0, 1.0], atol=1e-12)
        s1a = np.array([[0.0, 0.0, 0.0]])
        s1b = np.array([[1.0, 0.0, 0.0]])
        s2a = np.array([[0.5, -1.0, 1.0]])
        s2b = np.array([[0.5, 1.0, 1.0]])
        np.testing.assert_allclose(hsm.min_segment_to_segments(s1a, s1b, s2a, s2b), [1.0], atol=1e-12)
        s3a = np.array([[0.0, 0.0, 0.0]])
        s3b = np.array([[1.0, 0.0, 0.0]])
        s4a = np.array([[0.5, 0.0, 0.0]])
        s4b = np.array([[0.5, 1.0, 0.0]])
        np.testing.assert_allclose(hsm.min_segment_to_segments(s3a, s3b, s4a, s4b), [0.0], atol=1e-12)

    def test_arclength_crease_cli_crossing_spur_and_tessellation(self):
        def add_hinge(verts, faces, segments, axis=0, offset=0.0):
            start = len(verts)
            for coordinate in np.linspace(-1.0 if axis == 0 else -2.0, 1.0 if axis == 0 else 2.0, segments + 1):
                for p in ((coordinate, 0, offset), (coordinate, -1, offset), (coordinate, 0, 1 + offset)):
                    verts.append(p if axis == 0 else (p[1], p[0], p[2]))
            for i in range(segments):
                a = start + 3 * i
                quads = [[a, a + 1, a + 4, a + 3], [a, a + 3, a + 5, a + 2]]
                faces.extend(quads if axis == 0 else [q[::-1] for q in quads])

        with tempfile.TemporaryDirectory() as tmp:
            ref = os.path.join(tmp, "ref.obj")
            mesh = os.path.join(tmp, "mesh.obj")
            verts, faces = [], []
            add_hinge(verts, faces, 1)
            hsm.write_obj(ref, verts, faces)
            flags = ["evaluate", "--mesh", mesh, "--reference", ref, "--samples-per-segment", "128"]

            def read_alignment(extra=()):
                rc, out, err = run_cli(flags + list(extra))
                self.assertEqual(rc, 0, err)
                return json.loads(out)["metrics"]["crease_alignment"]

            for segments in (1, 23):
                verts, faces = [], []
                add_hinge(verts, faces, 1)
                add_hinge(verts, faces, segments, axis=1)
                hsm.write_obj(mesh, verts, faces)
                legacy = read_alignment()
                full = read_alignment(["--crease-arclength"])
                arc = full.pop("arclength_sampled")
                self.assertEqual(full, legacy)
                self.assertTrue(arc["applicable"])
                self.assertAlmostEqual(arc["source_arclength"], 2.0)
                self.assertAlmostEqual(arc["output_arclength"], 6.0)
                self.assertEqual(arc["normalization"], {"bbox_diagonal": math.sqrt(6), "source": "reference_mesh"})
                self.assertAlmostEqual(legacy["P_to_E"]["distance"]["p95"], 0.0)
                self.assertAlmostEqual(arc["P_to_E"]["distance"]["p95"], 0.0)
                distance = arc["E_to_P"]["distance"]
                self.assertAlmostEqual(distance["mean"], 2.0 / 3.0, places=5)
                self.assertAlmostEqual(distance["p50"], 0.5, delta=0.017)
                self.assertAlmostEqual(distance["p95"], 1.85, delta=0.017)
                if segments == 1:
                    self.assertAlmostEqual(legacy["E_to_P"]["distance"]["p95"], 0.0)
                else:
                    self.assertGreater(legacy["E_to_P"]["distance"]["p95"], 1.5)

            verts, faces = [], []
            add_hinge(verts, faces, 5, offset=0.2)
            hsm.write_obj(mesh, verts, faces)
            arc = read_alignment(["--crease-arclength"])["arclength_sampled"]
            for direction in ("E_to_P", "P_to_E"):
                self.assertAlmostEqual(arc[direction]["distance"]["p95"], 0.2)

    def test_arclength_crease_missing_geometry_normalization_and_budget(self):
        a = np.array([[0.0, 0.0, 0.0]])
        b = np.array([[1.0, 0.0, 0.0]])
        offset = np.array([0.0, 0.0, 0.2])
        for src_b, out_b, reason in ((a, b, "no_source_creases"), (b, a, "no_output_sharp_edges")):
            r = hsm.evaluate_crease_arclength(a, src_b, a, out_b, 8, 1.0, "reference_mesh")
            self.assertFalse(r["applicable"])
            self.assertEqual(r["reason"], reason)
            self.assertIsNone(r["E_to_P"])
            self.assertIsNone(r["P_to_E"])
        r = hsm.evaluate_crease_arclength(a, b, a + offset, b + offset, 8, 0.0, "reference_mesh")
        self.assertTrue(r["applicable"])
        self.assertIsNone(r["normalization"]["bbox_diagonal"])
        self.assertAlmostEqual(r["E_to_P"]["distance"]["p95"], 0.2)
        self.assertIsNone(r["E_to_P"]["pct_diag"])
        many_a = np.repeat(a, 1000, axis=0)
        many_b = np.repeat(b, 1000, axis=0)
        large = (
            (many_a, many_b, 16),  # point/segment pairs, but below the sample cap
            (a, b, hsm.MAX_ARCLENGTH_SAMPLES // 2 + 1),  # samples, but below the pair cap
        )
        for start, end, count in large:
            r = hsm.evaluate_crease_arclength(start, end, start, end, count, 1.0, "reference_mesh")
            self.assertFalse(r["applicable"])
            self.assertEqual(r["reason"], "sampling_budget_exceeded")
            self.assertIsNone(r["E_to_P"])

    # ---------------- identity closure ----------------
    def test_plane_fixture_identity(self):
        r = eval_fixture("plane", {"resolution": 8})
        m = r["metrics"]
        self.assertTrue(r["ok"])
        self.assertEqual(m["planarity"]["block_count"], 1)
        self.assertTrue(m["planarity"]["applicable"])
        self.assertLess(m["planarity"]["peak_to_valley"]["max"], 1e-12)
        self.assertLess(m["planarity"]["ratio_p2v"]["max"], 1e-12)
        pn = m["normal_fluctuation"]["planar"]
        self.assertLess(pn["face_normal_deviation_deg"]["max"], 1e-9)
        self.assertLess(pn["vertex_normal_deviation_deg"]["max"], 1e-9)
        self.assertLess(pn["specular_ripple_proxy"]["max"], 1e-12)
        self.assertFalse(m["normal_fluctuation"]["cylinder"]["applicable"])
        self.assertFalse(m["crease_alignment"]["applicable"])
        self.assertEqual(m["crease_alignment"]["reason"], "no_source_creases")
        self.assertFalse(m["crease_band"]["applicable"])
        self.assertEqual(m["junctions"]["junction_count"], 0)
        self.assertFalse(m["junctions"]["applicable"])

    def test_cylinder_fixture_identity(self):
        r = eval_fixture("cylinder", {"resolution": 16})
        m = r["metrics"]
        self.assertFalse(m["planarity"]["applicable"])
        c = m["normal_fluctuation"]["cylinder"]
        self.assertTrue(c["applicable"])
        self.assertLess(c["radial_deviation_abs"]["max"], 1e-12)
        self.assertLess(c["radial_deviation_abs_pct_diag"]["max"], 1e-12)
        self.assertLess(c["face_normal_deviation_deg"]["max"], 1e-3)
        self.assertLess(c["vertex_normal_deviation_deg"]["max"], 1e-3)
        self.assertLess(c["specular_ripple_proxy"]["max"], 1e-12)
        self.assertEqual(m["crease_alignment"]["output_sharp_edge_count"], 0)
        self.assertFalse(m["crease_alignment"]["applicable"])

    def test_crease_fixture_identity(self):
        r = eval_fixture("crease", {"resolution": 8, "fold_deg": 60.0})
        m = r["metrics"]
        self.assertEqual(m["planarity"]["block_count"], 2)
        self.assertTrue(m["planarity"]["applicable"])
        self.assertLess(m["planarity"]["ratio_p2v"]["max"], 1e-12)
        pn = m["normal_fluctuation"]["planar"]
        self.assertLess(pn["face_normal_deviation_deg"]["max"], 1e-9)
        self.assertLess(pn["vertex_normal_deviation_deg"]["max"], 1e-9)
        self.assertLess(pn["specular_ripple_proxy"]["max"], 1e-12)
        ca = m["crease_alignment"]
        self.assertTrue(ca["applicable"])
        self.assertEqual(ca["source_segment_count"], 1)
        self.assertGreater(ca["output_sharp_edge_count"], 0)
        self.assertLess(ca["E_to_P"]["distance"]["max"], 1e-12)
        self.assertLess(ca["P_to_E"]["distance"]["max"], 1e-12)
        cb = m["crease_band"]
        self.assertTrue(cb["applicable"])
        self.assertAlmostEqual(cb["band_width"]["p50"], 2.0 / 8.0, places=12)
        self.assertAlmostEqual(cb["side_width_ratio"]["p50"], 1.0, places=12)
        self.assertAlmostEqual(cb["side_width_ratio"]["min"], 1.0, places=12)
        self.assertEqual(m["junctions"]["junction_count"], 0)

    def test_corner_fixture_identity(self):
        r = eval_fixture("corner", {"resolution": 4})
        m = r["metrics"]
        self.assertEqual(m["planarity"]["block_count"], 3)
        self.assertEqual(m["planarity"]["evaluated_block_count"], 3)
        self.assertLess(m["planarity"]["ratio_p2v"]["max"], 1e-12)
        pn = m["normal_fluctuation"]["planar"]
        self.assertLess(pn["face_normal_deviation_deg"]["max"], 1e-9)
        self.assertLess(pn["specular_ripple_proxy"]["max"], 1e-12)
        ca = m["crease_alignment"]
        self.assertTrue(ca["applicable"])
        self.assertEqual(ca["source_segment_count"], 3)
        self.assertLess(ca["E_to_P"]["distance"]["max"], 1e-12)
        self.assertLess(ca["P_to_E"]["distance"]["max"], 1e-12)
        cb = m["crease_band"]
        self.assertTrue(cb["applicable"])
        self.assertAlmostEqual(cb["side_width_ratio"]["p50"], 1.0, places=12)
        j = m["junctions"]
        self.assertTrue(j["applicable"])
        self.assertEqual(j["junction_count"], 1)
        item = j["junctions"][0]
        self.assertEqual(item["plane_count"], 3)
        self.assertEqual(item["qef_rank"], 3)
        self.assertLess(item["corner_error"], 1e-12)
        self.assertLess(item["qef_residual"], 1e-12)
        self.assertLess(item["qef_min_residual"], 1e-12)

    # ---------------- monotonic injections ----------------
    def _assert_strict_increasing(self, arr, label):
        for i in range(len(arr) - 1):
            self.assertLess(arr[i], arr[i + 1], "%s not strictly increasing at %d: %r" % (label, i, arr))

    def test_plane_ripple_monotonic(self):
        amps = [0.0, 0.02, 0.05, 0.1]
        reports = [eval_fixture("plane", {"resolution": 12, "ripple": a, "ripple_cycles": 2}) for a in amps]
        series = [extract_plane_series(r) for r in reports]
        for key in ("p2v", "ratio", "face", "vertex", "ripple"):
            vals = [s[key] for s in series]
            self.assertLess(vals[0], 1e-9, "identity baseline %s" % key)
            self._assert_strict_increasing(vals, "plane_ripple." + key)

    def test_plane_bend_monotonic(self):
        bends = [0.0, 0.05, 0.1, 0.2]
        reports = [eval_fixture("plane", {"resolution": 12, "bend": b}) for b in bends]
        series = [extract_plane_series(r) for r in reports]
        for key in ("p2v", "ratio", "face", "vertex", "ripple"):
            vals = [s[key] for s in series]
            self.assertLess(vals[0], 1e-9, "identity baseline %s" % key)
            self._assert_strict_increasing(vals, "plane_bend." + key)
            self.assertAlmostEqual(vals[-1], 2.0 * vals[2], delta=abs(vals[2] - vals[1]) * 0.2 + 1e-9)

    def test_cylinder_ripple_monotonic(self):
        amps = [0.0, 0.01, 0.03, 0.06]
        reports = [eval_fixture("cylinder", {"resolution": 16, "ripple": a}) for a in amps]
        keys = [
            ("radial_max", lambda r: r["metrics"]["normal_fluctuation"]["cylinder"]["radial_deviation_abs"]["max"]),
            ("radial_p95", lambda r: r["metrics"]["normal_fluctuation"]["cylinder"]["radial_deviation_abs"]["p95"]),
            ("face_p95", lambda r: r["metrics"]["normal_fluctuation"]["cylinder"]["face_normal_deviation_deg"]["p95"]),
            ("vertex_p95", lambda r: r["metrics"]["normal_fluctuation"]["cylinder"]["vertex_normal_deviation_deg"]["p95"]),
            ("ripple_p95", lambda r: r["metrics"]["normal_fluctuation"]["cylinder"]["specular_ripple_proxy"]["p95"]),
        ]
        for name, fn in keys:
            vals = [fn(r) for r in reports]
            self.assertLess(vals[0], 1e-9 if name != "face_p95" and name != "vertex_p95" else 1e-3, name)
            self._assert_strict_increasing(vals, "cylinder_ripple." + name)
        self.assertAlmostEqual(keys[0][1](reports[-1]), 0.06 * math.sin(math.pi * 0.5), delta=0.01)

    def test_crease_offset_monotonic(self):
        offsets = [0.0, 0.015, 0.03, 0.05]
        reports = [eval_fixture("crease", {"resolution": 8, "crease_offset": d}) for d in offsets]
        hy = 2.0 / 8.0
        e2p50 = []
        e2p95 = []
        p2e50 = []
        p2e95 = []
        sym = []
        w50 = []
        for d, r in zip(offsets, reports):
            m = r["metrics"]
            ca = m["crease_alignment"]
            cb = m["crease_band"]
            diag = r["mesh"]["bbox_diag"]
            e50 = ca["E_to_P"]["distance"]["p50"]
            e95 = ca["E_to_P"]["distance"]["p95"]
            p50 = ca["P_to_E"]["distance"]["p50"]
            p95 = ca["P_to_E"]["distance"]["p95"]
            self.assertAlmostEqual(e50, d, places=9)
            self.assertAlmostEqual(e95, d, places=9)
            self.assertAlmostEqual(p50, d, places=9)
            self.assertAlmostEqual(p95, d, places=9)
            self.assertAlmostEqual(ca["E_to_P"]["p50_pct_diag"], 100.0 * d / diag, places=9)
            self.assertAlmostEqual(cb["side_width_ratio"]["p50"], 1.0 - d / hy, places=9)
            self.assertAlmostEqual(cb["band_width"]["p50"], hy - 0.5 * d, places=9)
            e2p50.append(e50)
            e2p95.append(e95)
            p2e50.append(p50)
            p2e95.append(p95)
            sym.append(cb["side_width_ratio"]["p50"])
            w50.append(cb["band_width"]["p50"])
        self._assert_strict_increasing(e2p50, "E2P p50")
        self._assert_strict_increasing(e2p95, "E2P p95")
        self._assert_strict_increasing(p2e50, "P2E p50")
        self._assert_strict_increasing(p2e95, "P2E p95")
        for i in range(len(sym) - 1):
            self.assertGreater(sym[i], sym[i + 1])
        self.assertGreater(w50[3], 0.0)

    def test_corner_junction_offset_monotonic(self):
        ts = [0.0, 0.1, 0.25, 0.5]
        reports = [eval_fixture("corner", {"resolution": 4, "junction_offset": t}) for t in ts]
        cell = 1.0 / 4.0
        corner_vals = []
        qef_vals = []
        plan_vals = []
        for t, r in zip(ts, reports):
            j = r["metrics"]["junctions"]
            self.assertEqual(j["junction_count"], 1)
            expected = t * cell
            self.assertAlmostEqual(j["corner_error"]["max"], expected, places=9)
            self.assertAlmostEqual(j["qef_residual"]["max"], expected, places=9)
            self.assertLess(j["qef_min_residual"]["max"], 1e-12)
            corner_vals.append(j["corner_error"]["max"])
            qef_vals.append(j["qef_residual"]["max"])
            plan_vals.append(r["metrics"]["planarity"]["ratio_p2v"]["max"])
        self._assert_strict_increasing(corner_vals, "corner_error")
        self._assert_strict_increasing(qef_vals, "qef_residual")
        self._assert_strict_increasing(plan_vals, "planarity ratio")

    # ---------------- reference mode ----------------
    def test_reference_mode_identity_plane_crease_corner(self):
        for prim, kw, expected_blocks in (("plane", {"resolution": 8}, 1), ("crease", {"resolution": 8}, 2), ("corner", {"resolution": 4}, 3)):
            v, f, meta = hsm.make_fixture(prim, **kw)
            core = hsm.MeshCore(v, f)
            r = hsm.evaluate_report(core, reference_core=core, params=make_params())
            m = r["metrics"]
            self.assertEqual(r["mode"], "reference")
            self.assertEqual(m["planarity"]["block_count"], expected_blocks)
            self.assertLess(m["planarity"]["ratio_p2v"]["max"], 1e-12)
            self.assertLess(m["normal_fluctuation"]["planar"]["face_normal_deviation_deg"]["max"], 1e-9)
            if prim == "plane":
                self.assertFalse(m["crease_alignment"]["applicable"])
            else:
                self.assertTrue(m["crease_alignment"]["applicable"])
                self.assertLess(m["crease_alignment"]["E_to_P"]["distance"]["max"], 1e-12)
                self.assertLess(m["crease_alignment"]["P_to_E"]["distance"]["max"], 1e-12)
            if prim == "corner":
                self.assertEqual(m["junctions"]["junction_count"], 1)
                self.assertLess(m["junctions"]["corner_error"]["max"], 1e-12)
                self.assertLess(m["junctions"]["qef_min_residual"]["max"], 1e-12)
            else:
                self.assertEqual(m["junctions"]["junction_count"], 0)
            self.assertTrue(all_numbers_finite(r))

    def test_reference_mode_injected_monotonic(self):
        # plane reference + rippled output
        v, f, _ = hsm.make_fixture("plane", resolution=8)
        ref_plane = hsm.MeshCore(v, f)
        vals = []
        for a in (0.0, 0.02, 0.05, 0.1):
            v2, f2, _ = hsm.make_fixture("plane", resolution=8, ripple=a, ripple_cycles=2)
            r = hsm.evaluate_report(hsm.MeshCore(v2, f2), reference_core=ref_plane, params=make_params())
            vals.append(r["metrics"]["planarity"]["ratio_p2v"]["max"])
        self.assertLess(vals[0], 1e-12)
        self._assert_strict_increasing(vals, "ref plane planarity")
        # crease reference + offset output
        v, f, _ = hsm.make_fixture("crease", resolution=8)
        ref_crease = hsm.MeshCore(v, f)
        e2p = []
        p2e = []
        sym = []
        for d in (0.0, 0.015, 0.03, 0.05):
            v2, f2, _ = hsm.make_fixture("crease", resolution=8, crease_offset=d)
            r = hsm.evaluate_report(hsm.MeshCore(v2, f2), reference_core=ref_crease, params=make_params())
            ca = r["metrics"]["crease_alignment"]
            cb = r["metrics"]["crease_band"]
            self.assertAlmostEqual(ca["E_to_P"]["distance"]["p50"], d, places=9)
            self.assertAlmostEqual(ca["P_to_E"]["distance"]["p50"], d, places=9)
            e2p.append(ca["E_to_P"]["distance"]["p50"])
            p2e.append(ca["P_to_E"]["distance"]["p50"])
            sym.append(cb["side_width_ratio"]["p50"])
        self._assert_strict_increasing(e2p, "ref crease E2P")
        self._assert_strict_increasing(p2e, "ref crease P2E")
        for i in range(len(sym) - 1):
            self.assertGreater(sym[i], sym[i + 1])
        # corner reference + junction offset output
        v, f, _ = hsm.make_fixture("corner", resolution=4)
        ref_corner = hsm.MeshCore(v, f)
        corner = []
        qef = []
        for t in (0.0, 0.1, 0.25, 0.5):
            v2, f2, _ = hsm.make_fixture("corner", resolution=4, junction_offset=t)
            r = hsm.evaluate_report(hsm.MeshCore(v2, f2), reference_core=ref_corner, params=make_params())
            j = r["metrics"]["junctions"]
            self.assertEqual(j["junction_count"], 1)
            self.assertAlmostEqual(j["corner_error"]["max"], t * 0.25, places=9)
            self.assertAlmostEqual(j["qef_residual"]["max"], t * 0.25, places=9)
            self.assertLess(j["qef_min_residual"]["max"], 1e-12)
            corner.append(j["corner_error"]["max"])
            qef.append(j["qef_residual"]["max"])
        self._assert_strict_increasing(corner, "ref corner error")
        self._assert_strict_increasing(qef, "ref qef residual")

    def test_reference_cluster_modes(self):
        n = 8
        verts = []
        faces = []
        for j in range(n + 1):
            th = math.radians(10.0 * j)
            for i in range(2):
                verts.append((math.cos(th), 0.0 if i == 0 else 1.0, math.sin(th)))
        for j in range(n):
            faces.append([j * 2, j * 2 + 1, (j + 1) * 2 + 1, (j + 1) * 2])
        ref = hsm.MeshCore(verts, faces)
        loose = hsm.derive_reference_blocks(ref, 15.0, "loose", 1, 0.0)
        plane = hsm.derive_reference_blocks(ref, 15.0, "plane", 1, 0.0)
        self.assertEqual(len(loose), 1)
        self.assertEqual(len(loose[0]), 8)
        self.assertEqual(len(plane), 4)
        self.assertEqual(sorted(len(b) for b in plane), [2, 2, 2, 2])

    # ---------------- determinism / JSON ----------------
    def test_determinism_api(self):
        r1 = eval_fixture("crease", {"resolution": 8, "crease_offset": 0.02})
        r2 = eval_fixture("crease", {"resolution": 8, "crease_offset": 0.02})
        s1 = json.dumps(r1, sort_keys=True, allow_nan=False)
        s2 = json.dumps(r2, sort_keys=True, allow_nan=False)
        self.assertEqual(s1, s2)
        r3 = eval_fixture("corner", {"resolution": 4, "junction_offset": 0.25})
        r4 = eval_fixture("corner", {"resolution": 4, "junction_offset": 0.25})
        self.assertEqual(json.dumps(r3, sort_keys=True, allow_nan=False), json.dumps(r4, sort_keys=True, allow_nan=False))

    def test_determinism_cli_bytes(self):
        with tempfile.TemporaryDirectory(prefix="hsm_det_") as td:
            o1 = os.path.join(td, "f1.obj")
            o2 = os.path.join(td, "f2.obj")
            rc1, out1, err1 = run_cli(["fixture", "--primitive", "plane", "--resolution", "8", "--ripple", "0.04", "--ripple-cycles", "2", "--write-obj", o1])
            rc2, out2, err2 = run_cli(["fixture", "--primitive", "plane", "--resolution", "8", "--ripple", "0.04", "--ripple-cycles", "2", "--write-obj", o2])
            self.assertEqual(rc1, 0, err1)
            self.assertEqual(rc2, 0, err2)
            self.assertEqual(out1, out2)
            with open(o1, "rb") as f1, open(o2, "rb") as f2:
                self.assertEqual(f1.read(), f2.read())
            rc3, out3, err3 = run_cli(["evaluate", "--mesh", o1, "--primitive", "plane"])
            rc4, out4, err4 = run_cli(["evaluate", "--mesh", o1, "--primitive", "plane"])
            self.assertEqual(rc3, 0, err3)
            self.assertEqual(rc4, 0, err4)
            self.assertEqual(out3, out4)
            self.assertEqual(json.loads(out3), json.loads(out4))

    def test_cli_fixture_evaluate_roundtrip(self):
        with tempfile.TemporaryDirectory(prefix="hsm_cli_") as td:
            obj = os.path.join(td, "plane.obj")
            fj = os.path.join(td, "fixture.json")
            rc, out, err = run_cli([
                "fixture", "--primitive", "plane", "--resolution", "8", "--ripple", "0.04", "--ripple-cycles", "2",
                "--write-obj", obj, "--json", fj,
            ])
            self.assertEqual(rc, 0, err)
            fobj = json.loads(out)
            self.assertTrue(fobj["ok"])
            self.assertEqual(fobj["command"], "fixture")
            self.assertEqual(fobj["fixture"]["vertex_count"], 81)
            self.assertEqual(fobj["fixture"]["face_count"], 64)
            with open(fj, "r", encoding="utf-8") as fh:
                self.assertEqual(json.load(fh), fobj)
            self.assertTrue(os.path.isfile(obj))
            with open(obj, "r", encoding="utf-8") as fh:
                text = fh.read()
            self.assertEqual(sum(1 for ln in text.splitlines() if ln.startswith("v ")), 81)
            self.assertEqual(sum(1 for ln in text.splitlines() if ln.startswith("f ")), 64)
            rj = os.path.join(td, "report.json")
            rc2, out2, err2 = run_cli(["evaluate", "--mesh", obj, "--primitive", "plane", "--json", rj])
            self.assertEqual(rc2, 0, err2)
            rep = json.loads(out2)
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["mode"], "primitive")
            self.assertEqual(rep["primitive"], "plane")
            self.assertEqual(rep["metrics"]["planarity"]["block_count"], 1)
            self.assertGreater(rep["metrics"]["planarity"]["blocks"][0]["peak_to_valley"], 0.0)
            self.assertIn("planarity_peak_to_valley", rep["definitions"])
            with open(rj, "r", encoding="utf-8") as fh:
                fh_text = fh.read()
            self.assertEqual(fh_text.replace("\r\n", "\n"), out2.replace("\r\n", "\n"))
            self.assertTrue(all_numbers_finite(rep))

    def test_cli_reference_roundtrip(self):
        with tempfile.TemporaryDirectory(prefix="hsm_ref_") as td:
            obj = os.path.join(td, "crease.obj")
            rc, out, err = run_cli(["fixture", "--primitive", "crease", "--resolution", "8", "--write-obj", obj])
            self.assertEqual(rc, 0, err)
            rc2, out2, err2 = run_cli(["evaluate", "--mesh", obj, "--reference", obj])
            self.assertEqual(rc2, 0, err2)
            rep = json.loads(out2)
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["mode"], "reference")
            self.assertEqual(rep["metrics"]["planarity"]["block_count"], 2)
            self.assertTrue(rep["metrics"]["crease_alignment"]["applicable"])
            self.assertLess(rep["metrics"]["crease_alignment"]["E_to_P"]["distance"]["max"], 1e-9)
            self.assertLess(rep["metrics"]["crease_alignment"]["P_to_E"]["distance"]["max"], 1e-9)
            self.assertFalse(rep["metrics"]["normal_fluctuation"]["cylinder"]["applicable"])
            self.assertTrue(all_numbers_finite(rep))

    def test_json_finite_and_schema(self):
        reports = [
            eval_fixture("corner", {"resolution": 4, "junction_offset": 0.25}),
            eval_fixture("cylinder", {"resolution": 16, "ripple": 0.03}),
            eval_fixture("crease", {"resolution": 8, "crease_offset": 0.02}),
        ]
        for rep in reports:
            self.assertTrue(all_numbers_finite(rep))
            self.assertEqual(rep["tool"], "hard_surface_metrics")
            self.assertEqual(rep["schema_version"], "1.0")
            self.assertIn("metrics", rep)
            for key in ("planarity", "normal_fluctuation", "crease_alignment", "crease_band", "junctions"):
                self.assertIn(key, rep["metrics"])
            for key in ("planarity_peak_to_valley", "crease_E_to_P", "crease_P_to_E", "crease_band_width", "junction_qef", "specular_ripple_proxy"):
                self.assertIn(key, rep["definitions"])
            # baseline model check against default reference
            v, f, _ = hsm.make_fixture("corner", resolution=4)
            core = hsm.MeshCore(v, f)
            entries = hsm.derive_reference_blocks(core, 5.0, "plane", 2, 0.0)
            self.assertEqual(len(entries), 3)

    # ---------------- OBJ parsing / weld ----------------
    def test_obj_loading_forms_and_weld(self):
        with tempfile.TemporaryDirectory(prefix="hsm_obj_") as td:
            p1 = os.path.join(td, "forms.obj")
            with open(p1, "w", encoding="utf-8") as fh:
                fh.write("# comment\nvt 0 0\nvn 0 0 1\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf 1/1/1 2/1/1 3/1/1 4/1/1\n")
            core, dropped = hsm.load_obj(p1)
            self.assertEqual(dropped, 0)
            self.assertEqual(core.nv, 4)
            self.assertEqual(core.nf, 1)
            self.assertAlmostEqual(float(np.sum(core.face_area)), 1.0, places=12)
            p2 = os.path.join(td, "neg.obj")
            with open(p2, "w", encoding="utf-8") as fh:
                fh.write("v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf -4 -3 -2 -1\n")
            core2, _ = hsm.load_obj(p2)
            self.assertEqual(core2.nv, 4)
            self.assertEqual(core2.nf, 1)
            p3 = os.path.join(td, "dup.obj")
            eps = 1e-7
            with open(p3, "w", encoding="utf-8") as fh:
                fh.write("v 0 0 0\nv 1 0 0\nv 1 1 0\nv %.12g 0 0\nv %.12g %.12g 0\nv 0 1 0\n" % (eps, 1.0 + eps, 1.0 + eps))
                fh.write("f 1 2 3\nf 4 5 6\n")
            c_none, _ = hsm.load_obj(p3, weld="none")
            c_exact, _ = hsm.load_obj(p3, weld="exact")
            c_q, _ = hsm.load_obj(p3, weld="1e-6")
            self.assertEqual(c_none.nv, 6)
            self.assertEqual(c_none.U, 6)
            self.assertEqual(c_exact.nv, 6)
            self.assertEqual(c_q.nv, 4)
            self.assertEqual(c_q.nf, 2)
            self.assertEqual(int(np.sum(c_q.e_counts == 1)), 4)
            self.assertEqual(int(np.sum(c_q.e_counts == 2)), 1)
            # exactly duplicated vertices merge with exact
            p4 = os.path.join(td, "dup_exact.obj")
            with open(p4, "w", encoding="utf-8") as fh:
                fh.write("v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 0 0\nv 1 1 0\nv 0 1 0\nf 1 2 3\nf 4 5 6\n")
            ce, _ = hsm.load_obj(p4, weld="exact")
            self.assertEqual(ce.nv, 4)
            self.assertEqual(ce.nf, 2)
            self.assertEqual(int(np.sum(ce.e_counts == 1)), 4)
            # degenerate face dropped with warning count
            p5 = os.path.join(td, "deg.obj")
            with open(p5, "w", encoding="utf-8") as fh:
                fh.write("v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf 1 2 3\nf 1 1 1 1\n")
            cd, dropped_d = hsm.load_obj(p5)
            self.assertEqual(cd.nf, 1)
            self.assertEqual(dropped_d, 1)

    # ---------------- error paths ----------------
    def test_api_error_paths(self):
        v, f, _ = hsm.make_fixture("plane", resolution=4)
        core = hsm.MeshCore(v, f)
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.evaluate_report(core)
        self.assertEqual(cm.exception.code, "missing_target")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.evaluate_report(core, primitive="plane", reference_core=core)
        self.assertEqual(cm.exception.code, "conflicting_target")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.evaluate_report(core, primitive="plane", params={"samples_per_segment": 0})
        self.assertEqual(cm.exception.code, "invalid_param")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.evaluate_report(core, primitive="plane", params={"bogus_key": 1})
        self.assertEqual(cm.exception.code, "invalid_param")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.evaluate_report(core, primitive="cylinder", params={"radius": 0.0})
        self.assertEqual(cm.exception.code, "invalid_param")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.evaluate_report(core, primitive="plane", params={"cluster_mode": "bad"})
        self.assertEqual(cm.exception.code, "invalid_param")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.make_fixture("crease", resolution=7)
        self.assertEqual(cm.exception.code, "invalid_param")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.make_fixture("crease", resolution=8, crease_offset=1.0)
        self.assertEqual(cm.exception.code, "invalid_param")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.make_fixture("cylinder", resolution=16, radius=0.1, ripple=0.2)
        self.assertEqual(cm.exception.code, "invalid_param")
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.load_obj(os.path.join(tempfile.gettempdir(), "definitely_missing_hsm.obj"))
        self.assertEqual(cm.exception.code, "missing_input")
        # degenerate mesh: zero bbox diagonal
        deg = hsm.MeshCore(np.zeros((3, 3)), [[0, 1, 2]])
        with self.assertRaises(hsm.HSMError) as cm:
            hsm.evaluate_report(deg, primitive="plane", params=make_params())
        self.assertEqual(cm.exception.code, "degenerate_mesh")

    def test_cli_error_paths(self):
        with tempfile.TemporaryDirectory(prefix="hsm_err_") as td:
            valid = os.path.join(td, "valid.obj")
            rc, out, err = run_cli(["fixture", "--primitive", "plane", "--resolution", "4", "--write-obj", valid])
            self.assertEqual(rc, 0, err)
            missing = os.path.join(td, "missing.obj")
            bad_idx = os.path.join(td, "bad_idx.obj")
            with open(bad_idx, "w", encoding="utf-8") as fh:
                fh.write("v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 9\n")
            bad_tok = os.path.join(td, "bad_tok.obj")
            with open(bad_tok, "w", encoding="utf-8") as fh:
                fh.write("v x 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n")
            empty = os.path.join(td, "empty.obj")
            open(empty, "w", encoding="utf-8").close()
            no_face = os.path.join(td, "noface.obj")
            with open(no_face, "w", encoding="utf-8") as fh:
                fh.write("v 0 0 0\nv 1 0 0\nv 0 1 0\n")
            error_cases = [
                (["evaluate", "--mesh", missing, "--primitive", "plane"], "missing_input"),
                (["evaluate", "--mesh", bad_idx, "--primitive", "plane"], "invalid_obj"),
                (["evaluate", "--mesh", bad_tok, "--primitive", "plane"], "invalid_obj"),
                (["evaluate", "--mesh", empty, "--primitive", "plane"], "invalid_obj"),
                (["evaluate", "--mesh", no_face, "--primitive", "plane"], "invalid_obj"),
                (["evaluate", "--mesh", valid], "missing_target"),
                (["evaluate", "--mesh", valid, "--primitive", "plane", "--reference", valid], "conflicting_target"),
                (["evaluate", "--mesh", valid, "--primitive", "plane", "--samples-per-segment", "0"], "invalid_param"),
                (["evaluate", "--mesh", valid, "--primitive", "cylinder", "--radius", "0"], "invalid_param"),
                (["evaluate", "--mesh", valid, "--primitive", "plane", "--center", "0", "0", "x"], "ARG"),
                (["evaluate", "--mesh", valid, "--primitive", "bogus"], "ARG"),
                (["fixture", "--primitive", "crease", "--resolution", "7", "--write-obj", os.path.join(td, "x.obj")], "invalid_param"),
                (["fixture", "--primitive", "plane", "--resolution", "0", "--write-obj", os.path.join(td, "x.obj")], "invalid_param"),
                (["fixture", "--primitive", "crease", "--resolution", "8", "--crease-offset", "1.0", "--write-obj", os.path.join(td, "x.obj")], "invalid_param"),
                (["fixture", "--primitive", "plane", "--resolution", "8", "--ripple", "-0.1", "--write-obj", os.path.join(td, "x.obj")], "invalid_param"),
                (["fixture", "--primitive", "corner", "--resolution", "4", "--junction-offset", "-1", "--write-obj", os.path.join(td, "x.obj")], "invalid_param"),
                (["fixture", "--primitive", "plane", "--resolution", "8", "--write-obj", os.path.join(td, "no_such_dir", "out.obj")], "io_error"),
            ]
            for args, code in error_cases:
                rc, out, err = run_cli(args)
                self.assertEqual(rc, 2, "case %r rc=%r stderr=%s" % (args, rc, err))
                if code == "ARG":
                    self.assertEqual(out.strip(), "", "argparse case should not emit JSON: %r" % args)
                    self.assertTrue(len(err) > 0)
                    continue
                payload = json.loads(out)
                self.assertFalse(payload["ok"], "case %r" % (args,))
                self.assertEqual(payload["error"]["code"], code, "case %r payload=%r" % (args, payload))
            # --json error path also writes the error payload to the JSON file
            ej = os.path.join(td, "err.json")
            rc, out, err = run_cli(["evaluate", "--mesh", valid, "--json", ej])
            self.assertEqual(rc, 2)
            with open(ej, "r", encoding="utf-8") as fh:
                ejp = json.load(fh)
            self.assertEqual(ejp, json.loads(out))
            self.assertEqual(ejp["error"]["code"], "missing_target")


if __name__ == "__main__":
    unittest.main(verbosity=2)
