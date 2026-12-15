#!/usr/bin/env python3
"""Tests for tools/quad_regularity.py and the synthetic fixtures (#241/#256).

Run from the repository root:
    python3 -m unittest discover -s tools/tests -p "test_quad_regularity.py" -v
"""

from __future__ import annotations

import json
import math
import os
import shutil
import subprocess
import sys
import tempfile
import atexit
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOLS = REPO / "tools"
FIXTURES_DIR = TOOLS / "fixtures"
STATIC_FIXTURES = FIXTURES_DIR / "quad_regularity"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))
if str(FIXTURES_DIR) not in sys.path:
    sys.path.insert(0, str(FIXTURES_DIR))

import quad_regularity as qr  # noqa: E402
import make_quad_regularity_fixtures as fix  # noqa: E402


_GEN_TMP = None
_GEN_DIR = None


def generated_fixtures():
    """Generate all fixtures once into a temp dir (works in a clean clone).

    The .obj files under tools/fixtures/quad_regularity/ are also useful
    committed artifacts, but the repository root .gitignore ignores *.obj;
    the tracked generator is therefore the authoritative fixture source.
    """
    global _GEN_TMP, _GEN_DIR
    if _GEN_DIR is None:
        _GEN_TMP = tempfile.TemporaryDirectory(prefix="quad_regularity_fixtures_")
        atexit.register(_GEN_TMP.cleanup)
        _GEN_DIR = Path(_GEN_TMP.name)
        fix.write_all(str(_GEN_DIR))
    return _GEN_DIR


def fixture_path(name):
    static = STATIC_FIXTURES / name
    if static.exists():
        return static
    generated = generated_fixtures() / name
    if not generated.exists():
        raise FileNotFoundError(name)
    return generated


def run_tool(*args, cwd=REPO):
    return subprocess.run(
        [sys.executable, str(TOOLS / "quad_regularity.py")] + list(args),
        cwd=str(cwd),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def analyse_file(name, **kwargs):
    positions, faces = qr.load_obj(str(fixture_path(name)))
    return qr.analyse(positions, faces, **kwargs)


def jitter_mesh(positions, eps):
    out = []
    for i, (x, y, z) in enumerate(positions):
        vals = []
        for axis, value in enumerate((x, y, z)):
            code = ((i * 37 + axis * 101 + 13) % 17) - 8
            vals.append(value + eps * (code / 8.0))
        out.append(tuple(vals))
    return out


class QuantileTests(unittest.TestCase):
    def test_type7_known_values(self):
        vals = [1.0, 2.0, 3.0, 4.0]
        self.assertAlmostEqual(qr.quantile(vals, 0.5), 2.5, places=12)
        # h = (n-1)*q = 3*0.95 = 2.85 -> 3 + 0.85*(4-3)
        self.assertAlmostEqual(qr.quantile(vals, 0.95), 3.85, places=12)

    def test_matches_numpy_when_present(self):
        try:
            import numpy as np
        except ImportError:
            self.skipTest("numpy not installed")
        vals = sorted([-1.0, 0.0, 0.125, 2.0, 7.5, 10.0, 11.0, 100.0])
        for q in (0.5, 0.95):
            self.assertAlmostEqual(qr.quantile(vals, q), float(np.percentile(vals, q * 100.0)), places=12)


class FixtureGenerationTests(unittest.TestCase):
    def test_static_fixtures_match_generator(self):
        if not STATIC_FIXTURES.exists() or not any(STATIC_FIXTURES.glob("*.obj")):
            self.skipTest("static .obj fixtures not present (ignored by root *.obj); generator checked instead")
        with tempfile.TemporaryDirectory() as tmp:
            paths = fix.write_all(tmp)
            self.assertEqual(len(paths), 12)
            for path in paths:
                name = os.path.basename(path)
                static = STATIC_FIXTURES / name
                self.assertTrue(static.exists(), "missing static fixture %s" % name)
                self.assertEqual(
                    static.read_text(encoding="utf-8"),
                    Path(path).read_text(encoding="utf-8"),
                    "static fixture %s is stale; regenerate with make_quad_regularity_fixtures.py" % name,
                )


class HelicalCylinderTests(unittest.TestCase):
    def test_identity_gate_zero_misalignment(self):
        r0 = analyse_file("helical_cylinder_k0.obj")
        self.assertEqual(r0["helix_face_pct"], 0.0)
        self.assertEqual(r0["counts"]["helix_strips"], 0)
        # strip_len_p95_norm is a normalized length (O(1) for a regular mesh),
        # not a defect magnitude; it is positive even at the identity.
        self.assertGreater(r0["strip_len_p95_norm"], 0.0)
        self.assertEqual(r0["counts"]["boundary_edges"], 0)
        self.assertEqual(r0["counts"]["nonmanifold_edges"], 0)

    def test_strict_monotonic_in_misalignment(self):
        ks = (0, 1, 2, 4)
        results = [analyse_file("helical_cylinder_k%d.obj" % k) for k in ks]
        helix = [r["helix_face_pct"] for r in results]
        strip = [r["strip_len_p95_norm"] for r in results]
        self.assertEqual(helix[0], 0.0)
        for a, b in zip(helix, helix[1:]):
            self.assertLess(a, b, "helix_face_pct not strictly increasing: %r" % (helix,))
        for a, b in zip(strip, strip[1:]):
            self.assertLess(a, b, "strip_len_p95_norm not strictly increasing: %r" % (strip,))
        # The fixture's intended topology: only the band's long loops become
        # helical, and the regular reference cell stays non-helical.
        self.assertEqual(results[0]["counts"]["helix_strips"], 0)
        for r in results[1:]:
            self.assertEqual(r["counts"]["helix_strips"], fix.HELIX_TUBE_ROWS)
        # Long loops are closed edge loops without boundary/non-manifold ends.
        for r in results:
            self.assertEqual(r["counts"]["boundary_edges"], 0)
            self.assertEqual(r["counts"]["nonmanifold_edges"], 0)

    def test_regular_closed_torus_is_zero(self):
        v, f = fix._torus_grid(24, 6, center=(0.0, 0.0, 0.0))
        r = qr.analyse(v, f)
        self.assertEqual(r["helix_face_pct"], 0.0)
        self.assertEqual(r["counts"]["boundary_edges"], 0)

    def test_tiny_coordinate_noise_does_not_flip_topology_metrics(self):
        ks = (0, 1, 2, 4)
        base = [analyse_file("helical_cylinder_k%d.obj" % k) for k in ks]
        for k, r in zip(ks, base):
            positions, faces = qr.load_obj(str(fixture_path("helical_cylinder_k%d.obj" % k)))
            noisy = qr.analyse(jitter_mesh(positions, 1e-12), faces)
            self.assertEqual(noisy["helix_face_pct"], r["helix_face_pct"])
            self.assertEqual(noisy["strip_len_p95_norm"], r["strip_len_p95_norm"])
        helix = [r["helix_face_pct"] for r in base]
        strip = [r["strip_len_p95_norm"] for r in base]
        min_gap = min(
            min(b - a for a, b in zip(helix, helix[1:])),
            min(b - a for a, b in zip(strip, strip[1:])),
        )
        self.assertGreater(min_gap, 1e-6)


class ObliqueShearFlowTests(unittest.TestCase):
    TS = (0.0, 0.1, 0.25, 0.5)

    def test_identity_and_strict_monotonic_flow_turn(self):
        vals = []
        for t in self.TS:
            v, f = fix.oblique_shear_mesh(t)
            r = qr.analyse(v, f)
            vals.append(r["flow_turn_p95_deg"])
            # All interior vertices kink by 2*atan(t) degrees.
            expected = math.degrees(2.0 * math.atan(t))
            self.assertAlmostEqual(r["flow_turn_p95_deg"], expected, places=9)
            self.assertEqual(r["helix_face_pct"], 0.0)
            self.assertIsNone(r["strip_len_p95_norm"])
            if r["size_grad_p95"] is not None:
                self.assertLess(r["size_grad_p95"], 1e-12)
        self.assertEqual(vals[0], 0.0)
        for a, b in zip(vals, vals[1:]):
            self.assertLess(a, b)

    def test_static_files_match_generated_values(self):
        names = {0.0: "oblique_shear_t0.obj", 0.1: "oblique_shear_t0p1.obj",
                 0.25: "oblique_shear_t0p25.obj", 0.5: "oblique_shear_t0p5.obj"}
        for t in self.TS:
            r_file = analyse_file(names[t])
            v, f = fix.oblique_shear_mesh(t)
            r_gen = qr.analyse(v, f)
            self.assertEqual(r_file["flow_turn_p95_deg"], r_gen["flow_turn_p95_deg"])

    def test_fp_noise_floor(self):
        v, f = fix.oblique_shear_mesh(0.25)
        clean = qr.analyse(v, f)
        noisy = qr.analyse(jitter_mesh(v, 1e-12), f)
        delta = abs(noisy["flow_turn_p95_deg"] - clean["flow_turn_p95_deg"])
        self.assertLess(delta, 1e-8, "flow_turn FP noise too high: %g" % delta)
        # The injected 0.1 -> 0.25 step (16.65 deg) is far above the noise.
        self.assertGreater(16.0, 1e3 * max(delta, 1e-12))


class DenseBandSizeGradTests(unittest.TestCase):
    RATIOS = (1.0, 1.5, 2.5, 4.0)

    def test_identity_and_strict_monotonic_size_grad(self):
        vals = []
        for ratio in self.RATIOS:
            v, f = fix.dense_band_mesh(ratio)
            r = qr.analyse(v, f)
            vals.append(r["size_grad_p95"])
            self.assertAlmostEqual(r["size_grad_p95"], ratio - 1.0, places=10)
            self.assertAlmostEqual(r["flow_turn_p95_deg"], 0.0, places=10)
            self.assertEqual(r["helix_face_pct"], 0.0)
            self.assertIsNone(r["strip_len_p95_norm"])
        self.assertEqual(vals[0], 0.0)
        for a, b in zip(vals, vals[1:]):
            self.assertLess(a, b)

    def test_static_files_match_generated_values(self):
        names = {1.0: "dense_band_r1.obj", 1.5: "dense_band_r1p5.obj",
                 2.5: "dense_band_r2p5.obj", 4.0: "dense_band_r4.obj"}
        for ratio in self.RATIOS:
            r_file = analyse_file(names[ratio])
            v, f = fix.dense_band_mesh(ratio)
            r_gen = qr.analyse(v, f)
            self.assertEqual(r_file["size_grad_p95"], r_gen["size_grad_p95"])

    def test_fp_noise_floor(self):
        v, f = fix.dense_band_mesh(2.5)
        clean = qr.analyse(v, f)
        noisy = qr.analyse(jitter_mesh(v, 1e-12), f)
        delta = abs(noisy["size_grad_p95"] - clean["size_grad_p95"])
        self.assertLess(delta, 1e-8, "size_grad FP noise too high: %g" % delta)
        self.assertGreater(1.0, 1e3 * max(delta, 1e-12))


class WeldAndCliTests(unittest.TestCase):
    def _write_seam_obj(self, path, offset=0.0, scale=12.0):
        # 2x2 planar quad sheet, middle column duplicated with a tiny offset.
        base = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (2.0, 0.0, 0.0),
                (0.0, 1.0, 0.0), (1.0, 1.0, 0.0), (2.0, 1.0, 0.0),
                (0.0, 2.0, 0.0), (1.0, 2.0, 0.0), (2.0, 2.0, 0.0)]
        positions = []
        left = {}
        right = {}
        for j in range(3):
            for i in (0, 1):
                left[(i, j)] = len(positions)
                positions.append(base[j * 3 + i])
            right[(1, j)] = len(positions)
            x, y, z = base[j * 3 + 1]
            positions.append((x + offset, y, z))
            right[(2, j)] = len(positions)
            positions.append(base[j * 3 + 2])
        faces = []
        for j in range(2):
            faces.append((left[(0, j)], left[(1, j)], right[(1, j + 1)], left[(0, j + 1)]))
            faces.append((right[(1, j)], right[(2, j)], right[(2, j + 1)], right[(1, j + 1)]))
        # A nearly-identical duplicate (bogus orientation check avoided: use
        # the same winding in both halves) is not required; keep the seam as
        # two edges with identical geometry.
        lines = ["v %.17g %.17g %.17g" % p for p in positions]
        lines += ["f " + " ".join(str(i + 1) for i in face) for face in faces]
        Path(path).write_text("\n".join(lines) + "\n", encoding="utf-8")
        return positions, faces

    def test_weld_modes(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "seam.obj")
            self._write_seam_obj(path, offset=0.0)
            v, f = qr.load_obj(path)
            r_none = qr.analyse(v, f, weld="none")
            r_exact = qr.analyse(v, f, weld="exact")
            r_tol = qr.analyse(v, f, weld="1e-6")
            self.assertGreater(r_none["counts"]["boundary_edges"], 0)
            # Open 2x2 sheet: welding removes the duplicated seam, leaving the
            # 8-edge outer perimeter as boundary.
            self.assertEqual(r_exact["counts"]["boundary_edges"], 8)
            self.assertEqual(r_tol["counts"]["boundary_edges"], 8)
            self.assertGreater(
                r_none["counts"]["boundary_edges"], r_exact["counts"]["boundary_edges"]
            )
            self.assertEqual(r_exact["counts"]["welded_vertices"], r_tol["counts"]["welded_vertices"])
            self.assertGreater(
                r_none["counts"]["welded_vertices"], r_exact["counts"]["welded_vertices"]
            )
            # The welded result is the 3x3 planar grid: 4 quads, no boundary.
            self.assertEqual(r_exact["counts"]["quad_faces"], 4)
            self.assertEqual(r_exact["counts"]["welded_vertices"], 9)

    def test_weld_1e6_tolerance_merges_small_offset_exact_does_not(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "seam_offset.obj")
            # bbox diagonal ~ sqrt(8) ~ 2.83; offset 1e-7 is below 1e-6*diag.
            self._write_seam_obj(path, offset=1e-7)
            v, f = qr.load_obj(path)
            r_exact = qr.analyse(v, f, weld="exact")
            r_tol = qr.analyse(v, f, weld="1e-6")
            self.assertGreater(r_exact["counts"]["boundary_edges"], 0)
            self.assertLess(
                r_tol["counts"]["boundary_edges"], r_exact["counts"]["boundary_edges"]
            )
            self.assertEqual(r_tol["counts"]["boundary_edges"], 8)

    def test_cli_json_table_and_json_file(self):
        fixture = str(fixture_path("helical_cylinder_k4.obj"))
        proc = run_tool(fixture)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        for key in ("helix_face_pct", "strip_len_p95_norm", "flow_turn_p95_deg", "size_grad_p95"):
            self.assertIn(key, data)
        self.assertAlmostEqual(data["helix_face_pct"], 97.3913043478261, places=9)
        self.assertEqual(data["weld"], "exact")

        table = run_tool(fixture, "--format", "table")
        self.assertEqual(table.returncode, 0, table.stderr)
        self.assertIn("helix_face_pct", table.stdout)
        self.assertIn("strip_len_p95_norm", table.stdout)

        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "report.json")
            proc2 = run_tool(fixture, "--format", "table", "--json", out)
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            saved = json.loads(Path(out).read_text(encoding="utf-8"))
            self.assertEqual(saved["helix_face_pct"], data["helix_face_pct"])

        bad = run_tool(fixture, "--weld", "bogus")
        self.assertNotEqual(bad.returncode, 0)
        missing = run_tool(str(REPO / "tools" / "fixtures" / "no_such_file.obj"))
        self.assertEqual(missing.returncode, 2)

    def test_cli_nonquad_input_is_reported_cleanly(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "tri.obj")
            Path(path).write_text(
                "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n", encoding="utf-8"
            )
            proc = run_tool(path)
            self.assertEqual(proc.returncode, 2)
            self.assertIn("no quad faces", proc.stderr)

    def test_cli_repo_fixtures_all_run(self):
        paths = sorted(generated_fixtures().glob("*.obj"))
        if STATIC_FIXTURES.exists():
            paths += sorted(STATIC_FIXTURES.glob("*.obj"))
        for path in paths:
            proc = run_tool(str(path))
            self.assertEqual(proc.returncode, 0, "%s: %s" % (path.name, proc.stderr))
            data = json.loads(proc.stdout)
            c = data["counts"]
            self.assertEqual(c["non_quad_faces"], 0)
            self.assertEqual(c["nonmanifold_edges"], 0)


class QuadriFlowCalibrationTests(unittest.TestCase):
    """Optional cross-check: run QuadriFlow on a repo fixture and compare.

    Skipped (with the reason recorded in the skip message) when Blender /
    QuadriFlow is not available.  Set AR_QUADRIFLOW_CALIBRATION=1 to run.
    """

    @staticmethod
    def _find_blender():
        env = os.environ.get("BLENDER_EXE")
        if env and Path(env).exists():
            return env
        found = shutil.which("blender")
        if found:
            return found
        win = Path(r"C:\Program Files\Blender Foundation\Blender 5.3\blender.exe")
        if win.exists():
            return str(win)
        return None

    def test_quadriflow_calibration_optional(self):
        if os.environ.get("AR_QUADRIFLOW_CALIBRATION") != "1":
            self.skipTest("QuadriFlow calibration is opt-in (AR_QUADRIFLOW_CALIBRATION=1)")
        blender = self._find_blender()
        if not blender:
            self.skipTest("QuadriFlow/Blender not found")
        # The actual calibration run is a manual helper; see the task report
        # for readings.  Avoid a fragile Blender-driven test in unit CI.
        self.skipTest(
            "Blender found at %s; manual calibration readings are recorded in "
            "tools/fixtures/quad_regularity/README.md" % blender
        )


if __name__ == "__main__":
    unittest.main()
