#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""topology_invariants 自检：合成夹具上的已知答案（numpy-only，无 pytest 依赖）。

运行:  python tools/metrics/test_topology_invariants.py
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
TOOLS_DIR = os.path.dirname(HERE)
for path in (HERE, TOOLS_DIR):
    if path not in sys.path:
        sys.path.insert(0, path)

import topology_invariants as ti  # noqa: E402
import boundary_fidelity as bf  # noqa: E402
import mesh_metrics as mm  # noqa: E402

TOOL_PATH = os.path.join(HERE, "topology_invariants.py")


def write_obj(path, verts, faces):
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("# topology_invariants test fixture\n")
        for v in verts:
            fh.write("v %.17g %.17g %.17g\n" % (v[0], v[1], v[2]))
        for f in faces:
            fh.write("f " + " ".join(str(i + 1) for i in f) + "\n")


def cube_mesh():
    verts = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0),
             (0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1)]
    faces = [[0, 3, 2, 1], [4, 5, 6, 7], [0, 1, 5, 4],
             [1, 2, 6, 5], [2, 3, 7, 6], [3, 0, 4, 7]]
    return verts, faces


def grid_mesh(nx=2, ny=2):
    verts = []
    for y in range(ny + 1):
        for x in range(nx + 1):
            verts.append((float(x), float(y), 0.0))
    faces = []
    for y in range(ny):
        for x in range(nx):
            a = y * (nx + 1) + x
            b = a + 1
            c = a + (nx + 1) + 1
            d = a + (nx + 1)
            faces.append([a, b, c, d])
    return verts, faces


def annulus_mesh():
    verts, faces = grid_mesh(3, 3)
    del faces[1 * 3 + 1]
    return verts, faces


def stacked_seam_mesh(offset=0.0):
    verts = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0),
             (1.0 + offset, 0, 0), (2, 0, 0), (2, 1, 0), (1.0 + offset, 1, 0)]
    faces = [[0, 1, 2, 3], [4, 5, 6, 7]]
    return verts, faces


def bowtie_boundary_mesh():
    verts = [(0, 0, 0), (1, 0, 0), (0, 0.5, 0), (-1, 0, 0), (0, -0.5, 0)]
    faces = [[0, 1, 2], [0, 3, 4]]
    return verts, faces


def bowtie_interior_mesh():
    verts = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1),
             (-1, 0, 0), (0, -1, 0), (0, 0, -1)]
    faces = [[0, 1, 2], [0, 3, 1], [0, 2, 3], [1, 3, 2],
             [0, 4, 5], [0, 6, 4], [0, 5, 6], [4, 6, 5]]
    return verts, faces


def triple_edge_mesh():
    verts = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, -1, 0), (0.5, 0, 1)]
    faces = [[0, 1, 2], [0, 1, 3], [0, 1, 4]]
    return verts, faces


def tetra_mesh():
    verts = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1)]
    faces = [[0, 2, 1], [0, 1, 3], [1, 2, 3], [2, 0, 3]]
    return verts, faces


def wheel_mesh(n=3):
    verts = [(0.0, 0.0, 0.0)]
    for k in range(n):
        ang = 2.0 * math.pi * k / n
        verts.append((math.cos(ang), math.sin(ang), 0.0))
    faces = []
    for k in range(n):
        faces.append([0, 1 + k, 1 + (k + 1) % n])
    return verts, faces


class TopologyInvariantTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = self._tmp.name

    def tearDown(self):
        self._tmp.cleanup()

    def mesh_file(self, name, verts, faces):
        path = os.path.join(self.tmp, name)
        write_obj(path, verts, faces)
        return path

    # ---- closed quad cube / open grid / annulus ---------------------------
    def test_cube_closed_quad_mesh(self):
        verts, faces = cube_mesh()
        rep = ti.analyze_mesh(verts, faces)
        self.assertEqual(rep["weld"]["merged_vertices"], 0)
        self.assertEqual(rep["mesh"]["vertices"], 8)
        self.assertEqual(rep["mesh"]["faces"], 6)
        self.assertEqual(rep["edges"]["unique"], 12)
        self.assertEqual(rep["edges"]["boundary"], 0)
        self.assertEqual(rep["edges"]["interior"], 12)
        self.assertEqual(rep["edges"]["non_manifold"], 0)
        self.assertEqual(rep["boundary"]["vertices"], 0)
        self.assertEqual(rep["boundary"]["walks"], 0)
        self.assertEqual(rep["boundary"]["components"], 0)
        self.assertEqual(rep["non_manifold"]["vertices"], 0)
        self.assertEqual(rep["degenerate_faces"]["count"], 0)
        self.assertEqual(rep["components"]["count"], 1)
        self.assertEqual(rep["components"]["largest_face_ratio"], 1.0)
        poles = rep["poles"]
        self.assertEqual(poles["interior_vertices"], 8)
        self.assertEqual(poles["count"], 8)
        self.assertEqual(poles["interior_valence_ne_4"], 8)
        self.assertEqual(poles["per_1000_faces"], 8 * 1000.0 / 6)
        self.assertEqual(poles["adjacent_pairs"], 12)
        self.assertEqual(poles["poles_with_adjacent_pole"], 8)
        self.assertEqual(poles["adjacent_ratio"], 1.0)
        self.assertEqual(poles["touching_boundary"], 0)
        self.assertEqual(poles["feature_edges"], 12)
        self.assertEqual(poles["on_feature_line"], 8)
        self.assertEqual(poles["on_feature_line_ratio"], 1.0)
        self.assertEqual(poles["on_feature_or_touching_boundary_ratio"], 1.0)
        spacing = poles["spacing"]
        self.assertFalse(spacing["sampled"])
        self.assertEqual(spacing["referenced_poles"], 8)
        self.assertAlmostEqual(spacing["nearest_p50_edges"], 1.0, places=9)
        self.assertAlmostEqual(spacing["nearest_p95_edges"], 1.0, places=9)
        json.dumps(rep)

    def test_grid_open_quad_mesh(self):
        verts, faces = grid_mesh(2, 2)
        rep = ti.analyze_mesh(verts, faces)
        self.assertEqual(rep["mesh"]["faces"], 4)
        self.assertEqual(rep["edges"]["unique"], 12)
        self.assertEqual(rep["edges"]["boundary"], 8)
        self.assertEqual(rep["edges"]["interior"], 4)
        self.assertEqual(rep["edges"]["non_manifold"], 0)
        self.assertEqual(rep["boundary"]["vertices"], 8)
        self.assertEqual(rep["boundary"]["vertices_degree_ne_2"], 0)
        self.assertEqual(rep["boundary"]["degree_histogram"], {"2": 8})
        self.assertEqual(rep["boundary"]["walks"], 1)
        self.assertEqual(rep["boundary"]["components"], 1)
        self.assertEqual(rep["boundary"]["pinch_vertices"], 0)
        self.assertEqual(rep["boundary"]["bowtie_vertices"], 0)
        self.assertEqual(rep["components"]["count"], 1)
        self.assertEqual(rep["non_manifold"]["vertices"], 0)
        self.assertEqual(rep["poles"]["interior_vertices"], 1)
        self.assertEqual(rep["poles"]["interior_valence_ne_4"], 0)
        self.assertEqual(rep["poles"]["count"], 0)
        self.assertEqual(rep["edges"]["feature"], 0)
        self.assertIsNone(rep["poles"]["spacing"]["nearest_p50"])
        self.assertIsNone(rep["poles"]["spacing"]["nearest_p50_edges"])

        path = self.mesh_file("grid.obj", verts, faces)
        mrep = mm.compute_metrics(mm.load_obj(path, quiet=True), quiet=True)
        self.assertEqual(rep["edges"]["unique"], mrep["edges_unique"])
        self.assertEqual(rep["edges"]["boundary"], mrep["edges_boundary"])
        self.assertEqual(rep["edges"]["non_manifold"], mrep["edges_non_manifold"])
        self.assertEqual(rep["boundary"]["components"], mrep["boundary_loops"])
        self.assertEqual(rep["components"]["count"], mrep["components"])
        self.assertEqual(rep["degenerate_faces"]["count"], mrep["degenerate_faces"])
        self.assertEqual(rep["poles"]["count"], mrep["pole_count"])

    def test_annulus_walks_and_components(self):
        verts, faces = annulus_mesh()
        rep = ti.analyze_mesh(verts, faces)
        self.assertEqual(rep["components"]["count"], 1)
        self.assertEqual(rep["boundary"]["components"], 2)
        self.assertEqual(rep["boundary"]["walks"], 2)
        self.assertEqual(rep["boundary"]["walks_minus_components"], 0)
        self.assertEqual(rep["boundary"]["edges"], 16)
        self.assertEqual(rep["boundary"]["vertices"], 16)
        self.assertEqual(rep["boundary"]["vertices_degree_ne_2"], 0)
        self.assertEqual(rep["boundary"]["degree_histogram"], {"2": 16})
        self.assertEqual(rep["poles"]["interior_vertices"], 0)
        self.assertEqual(rep["poles"]["count"], 0)

        path = self.mesh_file("annulus.obj", verts, faces)
        mrep = mm.compute_metrics(mm.load_obj(path, quiet=True), quiet=True)
        self.assertEqual(rep["boundary"]["components"], mrep["boundary_loops"])
        self.assertEqual(rep["components"]["count"], mrep["components"])

    # ---- welding / duplicate positions / zero length / degenerate ---------
    def test_stacked_vertices_weld_modes(self):
        verts, faces = stacked_seam_mesh()
        rep_none = ti.analyze_mesh(verts, faces, weld_mode="none")
        self.assertEqual(rep_none["weld"]["merged_vertices"], 0)
        self.assertEqual(rep_none["mesh"]["vertices"], 8)
        self.assertEqual(rep_none["duplicate_positions"]["groups"], 2)
        self.assertEqual(rep_none["duplicate_positions"]["duplicate_vertices"], 4)
        self.assertEqual(rep_none["duplicate_positions"]["excess_vertices"], 2)
        self.assertEqual(rep_none["duplicate_positions"]["max_stack"], 2)
        self.assertEqual(rep_none["duplicate_positions"]["input_excess_vertices"], 2)
        self.assertEqual(rep_none["edges"]["boundary"], 8)
        self.assertEqual(rep_none["edges"]["zero_length"], 0)
        self.assertEqual(rep_none["boundary"]["components"], 2)
        self.assertEqual(rep_none["boundary"]["walks"], 2)
        self.assertEqual(rep_none["components"]["count"], 2)
        self.assertEqual(rep_none["components"]["isolated_shells"], 1)
        self.assertEqual(rep_none["components"]["isolated_shell_face_total"], 1)
        self.assertEqual(rep_none["components"]["isolated_shell_face_ratio"], 0.5)
        self.assertEqual(rep_none["components"]["isolated_shell_small_count"], 1)

        rep_exact = ti.analyze_mesh(verts, faces, weld_mode="exact")
        self.assertEqual(rep_exact["weld"]["merged_vertices"], 2)
        self.assertEqual(rep_exact["mesh"]["vertices"], 6)
        self.assertEqual(rep_exact["mesh"]["faces"], 2)
        self.assertEqual(rep_exact["mesh"]["unreferenced_vertices"], 0)
        self.assertEqual(rep_exact["duplicate_positions"]["groups"], 0)
        self.assertEqual(rep_exact["duplicate_positions"]["excess_vertices"], 0)
        self.assertEqual(rep_exact["duplicate_positions"]["input_excess_vertices"], 2)
        self.assertEqual(rep_exact["edges"]["unique"], 7)
        self.assertEqual(rep_exact["edges"]["boundary"], 6)
        self.assertEqual(rep_exact["edges"]["interior"], 1)
        self.assertEqual(rep_exact["boundary"]["vertices"], 6)
        self.assertEqual(rep_exact["boundary"]["components"], 1)
        self.assertEqual(rep_exact["boundary"]["walks"], 1)
        self.assertEqual(rep_exact["components"]["count"], 1)
        self.assertEqual(rep_exact["components"]["isolated_shells"], 0)

        wv, wf, merged, dropped = bf.weld(verts, faces, "exact")
        self.assertEqual(rep_exact["weld"]["vertices"], len(wv))
        self.assertEqual(rep_exact["weld"]["faces"], len(wf))
        self.assertEqual(rep_exact["weld"]["merged_vertices"], merged)
        self.assertEqual(rep_exact["weld"]["dropped_faces"], dropped)

    def test_relative_weld_1e6_merges_offset_seam(self):
        verts, faces = stacked_seam_mesh(offset=1e-9)
        rep_exact = ti.analyze_mesh(verts, faces, weld_mode="exact")
        self.assertEqual(rep_exact["components"]["count"], 2)
        self.assertEqual(rep_exact["boundary"]["components"], 2)
        self.assertEqual(rep_exact["weld"]["merged_vertices"], 0)

        rep_q = ti.analyze_mesh(verts, faces, weld_mode="1e-6")
        self.assertEqual(rep_q["weld"]["merged_vertices"], 2)
        self.assertGreater(rep_q["weld"]["quantum"], 0.0)
        self.assertEqual(rep_q["components"]["count"], 1)
        self.assertEqual(rep_q["boundary"]["components"], 1)
        self.assertEqual(rep_q["boundary"]["walks"], 1)
        self.assertEqual(rep_q["duplicate_positions"]["excess_vertices"], 0)

    def test_zero_length_edge_and_degenerate_face(self):
        verts = [(0, 0, 0), (0, 0, 0), (1, 0, 0)]
        faces = [[0, 1, 2]]
        rep = ti.analyze_mesh(verts, faces, weld_mode="none")
        self.assertEqual(rep["mesh"]["vertices"], 3)
        self.assertEqual(rep["duplicate_positions"]["groups"], 1)
        self.assertEqual(rep["duplicate_positions"]["duplicate_vertices"], 2)
        self.assertEqual(rep["duplicate_positions"]["excess_vertices"], 1)
        self.assertEqual(rep["edges"]["unique"], 3)
        self.assertEqual(rep["edges"]["zero_length"], 1)
        self.assertEqual(rep["edges"]["boundary"], 3)
        self.assertEqual(rep["degenerate_faces"]["count"], 1)
        self.assertEqual(rep["degenerate_faces"]["area_only"], 1)
        self.assertEqual(rep["degenerate_faces"]["repeated_index"], 0)
        self.assertEqual(rep["boundary"]["vertices"], 3)
        self.assertEqual(rep["boundary"]["walks"], 1)
        self.assertEqual(rep["boundary"]["components"], 1)
        self.assertEqual(rep["poles"]["interior_vertices"], 0)

        rep_exact = ti.analyze_mesh(verts, faces, weld_mode="exact")
        self.assertEqual(rep_exact["weld"]["merged_vertices"], 1)
        self.assertEqual(rep_exact["weld"]["dropped_faces"], 1)
        self.assertEqual(rep_exact["mesh"]["faces"], 0)
        self.assertEqual(rep_exact["edges"]["zero_length"], 0)
        self.assertEqual(rep_exact["degenerate_faces"]["count"], 0)
        self.assertEqual(rep_exact["poles"]["interior_vertices"], 0)
        self.assertEqual(rep_exact["boundary"]["walks"], 0)

    def test_zero_length_tolerance_parameter(self):
        verts = [(0, 0, 0), (0.5, 0, 0), (0, 1, 0)]
        faces = [[0, 1, 2]]
        rep_default = ti.analyze_mesh(verts, faces)
        self.assertEqual(rep_default["edges"]["zero_length"], 0)
        rep_tol = ti.analyze_mesh(verts, faces, zero_length_tol=0.5)
        self.assertEqual(rep_tol["edges"]["zero_length"], 1)
        self.assertEqual(rep_tol["edges"]["zero_length_tolerance"], 0.5)

    def test_collinear_quad_is_area_degenerate(self):
        verts = [(0, 0, 0), (1, 0, 0), (2, 0, 0), (3, 0, 0)]
        faces = [[0, 1, 2, 3]]
        rep = ti.analyze_mesh(verts, faces)
        self.assertEqual(rep["degenerate_faces"]["count"], 1)
        self.assertEqual(rep["degenerate_faces"]["area_only"], 1)
        self.assertEqual(rep["degenerate_faces"]["repeated_index"], 0)
        self.assertEqual(rep["degenerate_faces"]["zero_area"], 1)
        self.assertEqual(rep["degenerate_faces"]["examples"][0]["reason"], "area")
        self.assertEqual(rep["edges"]["zero_length"], 0)
        self.assertEqual(rep["boundary"]["walks"], 1)
        self.assertEqual(rep["boundary"]["components"], 1)

    def test_repeated_index_face_and_self_loop(self):
        verts = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
        faces = [[0, 1, 1, 2]]
        rep_none = ti.analyze_mesh(verts, faces, weld_mode="none")
        self.assertEqual(rep_none["degenerate_faces"]["count"], 1)
        self.assertEqual(rep_none["degenerate_faces"]["repeated_only"], 1)
        self.assertEqual(rep_none["edges"]["self_loop_edge_uses"], 1)
        self.assertEqual(rep_none["edges"]["unique"], 3)
        self.assertEqual(rep_none["edges"]["boundary"], 3)
        self.assertEqual(rep_none["degenerate_faces"]["examples"][0]["reason"], "repeated_index")

        rep_exact = ti.analyze_mesh(verts, faces, weld_mode="exact")
        self.assertEqual(rep_exact["weld"]["dropped_faces"], 0)
        self.assertEqual(rep_exact["mesh"]["faces"], 1)
        self.assertEqual(rep_exact["edges"]["self_loop_edge_uses"], 0)
        self.assertEqual(rep_exact["degenerate_faces"]["count"], 0)

    # ---- boundary bowtie / pinch / non-manifold ---------------------------
    def test_boundary_bowtie_walks_vs_components(self):
        verts, faces = bowtie_boundary_mesh()
        rep = ti.analyze_mesh(verts, faces)
        b = rep["boundary"]
        self.assertEqual(rep["mesh"]["faces"], 2)
        self.assertEqual(rep["edges"]["unique"], 6)
        self.assertEqual(rep["edges"]["boundary"], 6)
        self.assertEqual(rep["edges"]["non_manifold"], 0)
        self.assertEqual(b["vertices"], 5)
        self.assertEqual(b["degree_histogram"], {"2": 4, "4": 1})
        self.assertEqual(b["vertices_degree_ne_2"], 1)
        self.assertEqual(b["branch_vertices"], 1)
        self.assertEqual(b["pinch_vertices"], 1)
        self.assertEqual(b["bowtie_vertices"], 1)
        self.assertEqual(b["non_manifold_vertices"], 1)
        self.assertEqual(b["walks"], 2)
        self.assertEqual(b["components"], 1)
        self.assertEqual(b["walks_minus_components"], 1)
        self.assertEqual(b["degree_ne_2_examples"], [{"vertex": 0, "boundary_degree": 4}])
        self.assertEqual(b["pinch_examples"][0]["vertex"], 0)
        self.assertTrue(b["pinch_examples"][0]["link_disconnected"])

        nm = rep["non_manifold"]
        self.assertEqual(nm["edges"], 0)
        self.assertEqual(nm["vertices"], 1)
        self.assertEqual(nm["link_disconnected_vertices"], 1)
        self.assertEqual(nm["link_branch_vertices"], 0)
        self.assertEqual(nm["vertex_examples"][0]["vertex"], 0)
        self.assertEqual(nm["vertex_examples"][0]["link_components"], 2)

        comp = rep["components"]
        self.assertEqual(comp["count"], 2)
        self.assertEqual(comp["largest_face_ratio"], 0.5)
        self.assertEqual(comp["isolated_shells"], 1)
        self.assertEqual(comp["isolated_shell_face_total"], 1)
        self.assertEqual(comp["isolated_shell_face_ratio"], 0.5)
        self.assertEqual(comp["small_shells_le_3_faces"], 2)
        self.assertEqual(rep["poles"]["interior_vertices"], 0)
        self.assertEqual(rep["poles"]["count"], 0)

        edges = [(0, 1), (1, 2), (2, 0), (0, 3), (3, 4), (4, 0)]
        self.assertEqual(b["walks"], len(bf.loops_of(edges)))
        self.assertEqual(b["components"], bf.component_count(edges))

    def test_interior_bowtie_two_shells_touching_at_vertex(self):
        verts, faces = bowtie_interior_mesh()
        rep = ti.analyze_mesh(verts, faces)
        self.assertEqual(rep["mesh"]["faces"], 8)
        self.assertEqual(rep["edges"]["unique"], 12)
        self.assertEqual(rep["edges"]["interior"], 12)
        self.assertEqual(rep["edges"]["non_manifold"], 0)
        self.assertEqual(rep["edges"]["boundary"], 0)
        self.assertEqual(rep["non_manifold"]["edges"], 0)
        self.assertEqual(rep["non_manifold"]["vertices"], 1)
        self.assertEqual(rep["non_manifold"]["link_disconnected_vertices"], 1)
        self.assertEqual(rep["non_manifold"]["link_branch_vertices"], 0)
        self.assertEqual(rep["non_manifold"]["incident_to_non_manifold_edge_vertices"], 0)
        self.assertEqual(rep["components"]["count"], 2)
        self.assertEqual(rep["components"]["isolated_shells"], 1)
        self.assertEqual(rep["components"]["isolated_shell_face_total"], 4)
        self.assertEqual(rep["poles"]["interior_vertices"], 7)
        self.assertEqual(rep["poles"]["count"], 7)
        self.assertEqual(rep["poles"]["adjacent_pairs"], 12)
        self.assertEqual(rep["poles"]["poles_with_adjacent_pole"], 7)
        self.assertEqual(rep["poles"]["adjacent_ratio"], 1.0)
        self.assertAlmostEqual(rep["poles"]["spacing"]["nearest_p50"], 1.0, places=9)
        self.assertAlmostEqual(rep["poles"]["spacing"]["nearest_p50_edges"],
                               2.0 / (1.0 + math.sqrt(2.0)), places=9)

    def test_non_manifold_edge_triple_fan(self):
        verts, faces = triple_edge_mesh()
        rep = ti.analyze_mesh(verts, faces)
        self.assertEqual(rep["edges"]["unique"], 7)
        self.assertEqual(rep["edges"]["non_manifold"], 1)
        self.assertEqual(rep["edges"]["boundary"], 6)
        self.assertEqual(rep["edges"]["interior"], 0)
        self.assertEqual(rep["edges"]["multiplicity_max"], 3)
        self.assertEqual(rep["edges"]["multiplicity_histogram"], {"1": 6, "3": 1})
        self.assertIn([0, 1], rep["non_manifold"]["edge_examples"])
        nm = rep["non_manifold"]
        self.assertEqual(nm["edges"], 1)
        self.assertEqual(nm["vertices"], 2)
        self.assertEqual(nm["link_branch_vertices"], 2)
        self.assertEqual(nm["link_disconnected_vertices"], 0)
        self.assertEqual(nm["incident_to_non_manifold_edge_vertices"], 2)
        self.assertEqual(sorted(e["vertex"] for e in nm["vertex_examples"]), [0, 1])
        self.assertTrue(all(e["incident_to_non_manifold_edge"] for e in nm["vertex_examples"]))
        b = rep["boundary"]
        self.assertEqual(b["vertices"], 5)
        self.assertEqual(b["vertices_degree_ne_2"], 2)
        self.assertEqual(b["branch_vertices"], 2)
        self.assertEqual(b["pinch_vertices"], 0)
        self.assertEqual(b["bowtie_vertices"], 0)
        self.assertEqual(b["non_manifold_vertices"], 2)
        self.assertEqual(b["walks"], len(bf.loops_of([(0, 2), (1, 2), (0, 3), (1, 3), (0, 4), (1, 4)])))
        self.assertEqual(b["components"], 1)
        self.assertEqual(rep["components"]["count"], 1)
        self.assertEqual(rep["poles"]["interior_vertices"], 0)

    # ---- poles: adjacent ratio, spacing, feature/boundary ratios ----------
    def test_tetra_poles_adjacent_spacing_feature_angle(self):
        verts, faces = tetra_mesh()
        rep = ti.analyze_mesh(verts, faces, feature_angle_deg=30.0)
        self.assertEqual(rep["mesh"]["faces"], 4)
        self.assertEqual(rep["edges"]["unique"], 6)
        self.assertEqual(rep["edges"]["interior"], 6)
        self.assertEqual(rep["boundary"]["vertices"], 0)
        self.assertEqual(rep["non_manifold"]["vertices"], 0)
        self.assertEqual(rep["components"]["count"], 1)
        p = rep["poles"]
        self.assertEqual(p["interior_vertices"], 4)
        self.assertEqual(p["interior_valence_histogram"], {"3": 4})
        self.assertEqual(p["interior_valence_ne_4"], 4)
        self.assertEqual(p["count"], 4)
        self.assertEqual(p["lower_valence_than_expected"], 4)
        self.assertEqual(p["higher_valence_than_expected"], 0)
        self.assertEqual(p["adjacent_pairs"], 6)
        self.assertEqual(p["poles_with_adjacent_pole"], 4)
        self.assertEqual(p["adjacent_ratio"], 1.0)
        self.assertEqual(p["touching_boundary"], 0)
        self.assertEqual(p["feature_edges"], 6)
        self.assertEqual(p["on_feature_line"], 4)
        self.assertEqual(p["on_feature_line_ratio"], 1.0)
        self.assertEqual(p["on_feature_or_touching_boundary_ratio"], 1.0)
        sp = p["spacing"]
        self.assertEqual(sp["used_samples"], 4)
        self.assertFalse(sp["sampled"])
        expected_unit = 2.0 / (1.0 + math.sqrt(2.0))  # nearest=1, median edge=(1+sqrt2)/2
        self.assertAlmostEqual(sp["nearest_p50"], 1.0, places=9)
        self.assertAlmostEqual(sp["nearest_p50_edges"], expected_unit, places=9)
        self.assertAlmostEqual(sp["nearest_p95_edges"], expected_unit, places=9)

        rep_100 = ti.analyze_mesh(verts, faces, feature_angle_deg=100.0)
        self.assertEqual(rep_100["poles"]["feature_edges"], 3)
        self.assertEqual(rep_100["poles"]["on_feature_line"], 3)
        self.assertEqual(rep_100["poles"]["on_feature_line_ratio"], 0.75)
        self.assertEqual(rep_100["poles"]["on_feature_or_touching_boundary"], 3)

        rep_140 = ti.analyze_mesh(verts, faces, feature_angle_deg=140.0)
        self.assertEqual(rep_140["poles"]["feature_edges"], 0)
        self.assertEqual(rep_140["poles"]["on_feature_line"], 0)
        self.assertEqual(rep_140["poles"]["on_feature_line_ratio"], 0.0)
        self.assertEqual(rep_140["poles"]["on_feature_or_touching_boundary"], 0)

    def test_wheel_center_pole_touches_boundary_and_valence_modes(self):
        verts, faces = wheel_mesh(3)
        rep = ti.analyze_mesh(verts, faces)
        self.assertEqual(rep["edges"]["unique"], 6)
        self.assertEqual(rep["edges"]["interior"], 3)
        self.assertEqual(rep["edges"]["boundary"], 3)
        self.assertEqual(rep["boundary"]["vertices"], 3)
        self.assertEqual(rep["boundary"]["walks"], 1)
        self.assertEqual(rep["boundary"]["components"], 1)
        p = rep["poles"]
        self.assertEqual(p["interior_vertices"], 1)
        self.assertEqual(p["interior_valence_histogram"], {"3": 1})
        self.assertEqual(p["interior_valence_ne_4"], 1)
        self.assertEqual(p["count"], 1)
        self.assertEqual(p["touching_boundary"], 1)
        self.assertEqual(p["touching_boundary_ratio"], 1.0)
        self.assertEqual(p["adjacent_pairs"], 0)
        self.assertEqual(p["poles_with_adjacent_pole"], 0)
        self.assertEqual(p["adjacent_ratio"], 0.0)
        self.assertEqual(p["feature_edges"], 0)
        self.assertEqual(p["on_feature_line"], 0)
        self.assertEqual(p["on_feature_or_touching_boundary"], 1)
        self.assertEqual(p["on_feature_or_touching_boundary_ratio"], 1.0)
        self.assertEqual(p["spacing"]["used_samples"], 0)
        self.assertEqual(p["spacing"]["referenced_poles"], 1)
        self.assertIsNone(p["spacing"]["nearest_p50"])
        self.assertIsNone(p["spacing"]["nearest_p50_edges"])

        verts6, faces6 = wheel_mesh(6)
        rep4 = ti.analyze_mesh(verts6, faces6, expected_valence="4")
        self.assertEqual(rep4["poles"]["interior_valence_ne_4"], 1)
        self.assertEqual(rep4["poles"]["count"], 1)
        self.assertEqual(rep4["poles"]["expected_valence"], 4)
        rep6 = ti.analyze_mesh(verts6, faces6, expected_valence="6")
        self.assertEqual(rep6["poles"]["interior_valence_ne_4"], 1)
        self.assertEqual(rep6["poles"]["count"], 0)
        self.assertEqual(rep6["poles"]["expected_valence"], 6)
        rep_auto = ti.analyze_mesh(verts6, faces6, expected_valence="auto")
        self.assertEqual(rep_auto["poles"]["expected_valence"], 6)
        self.assertEqual(rep_auto["poles"]["count"], 0)

        path = self.mesh_file("wheel6.obj", verts6, faces6)
        mrep = mm.compute_metrics(mm.load_obj(path, quiet=True), quiet=True)
        self.assertEqual(mrep["pole_expected_valence"], 6)
        self.assertEqual(rep_auto["poles"]["count"], mrep["pole_count"])

    def test_parameter_validation(self):
        verts, faces = cube_mesh()
        with self.assertRaises(ValueError):
            ti.analyze_mesh(verts, faces, weld_mode="bogus")
        with self.assertRaises(ValueError):
            ti.analyze_mesh(verts, faces, expected_valence="5")
        with self.assertRaises(ValueError):
            ti.analyze_mesh(verts, faces, feature_angle_deg=200.0)
        with self.assertRaises(ValueError):
            ti.analyze_mesh(verts, faces, degenerate_area_rel=-1.0)
        with self.assertRaises(ValueError):
            ti.analyze_mesh(verts, faces, zero_length_tol=-0.1)
        with self.assertRaises(ValueError):
            ti.analyze_mesh(verts, [[0, 1, 99]])
        with self.assertRaises(ValueError):
            ti.analyze_mesh(verts, faces, max_examples=-1)

    def test_closing_duplicate_vertex_is_normalized(self):
        verts, faces = cube_mesh()
        rep_plain = ti.analyze_mesh(verts, faces)
        rep_closed = ti.analyze_mesh(verts, [f + [f[0]] for f in faces])
        self.assertEqual(rep_closed["mesh"]["closing_duplicate_faces_normalized"], 6)
        self.assertEqual(rep_closed["edges"]["unique"], rep_plain["edges"]["unique"])
        self.assertEqual(rep_closed["edges"]["zero_length"], 0)
        self.assertEqual(rep_closed["edges"]["self_loop_edge_uses"], 0)
        self.assertEqual(rep_closed["degenerate_faces"]["count"], 0)

    # ---- CLI / JSON / temp-file fixtures ----------------------------------
    def test_cli_json_output_and_modes(self):
        verts, faces = stacked_seam_mesh()
        path = self.mesh_file("stacked.obj", verts, faces)
        out = os.path.join(self.tmp, "stacked.json")
        env = dict(os.environ)
        env["PYTHONUTF8"] = "1"
        proc = subprocess.run(
            [sys.executable, TOOL_PATH, path, "--weld", "none", "--json", out],
            capture_output=True, text=True, encoding="utf-8", env=env, cwd=os.path.dirname(TOOLS_DIR))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stderr, "")
        rep_stdout = json.loads(proc.stdout)
        with open(out, "r", encoding="utf-8") as fh:
            rep_file = json.load(fh)
        self.assertEqual(rep_stdout["tool"], "topology_invariants")
        self.assertEqual(rep_file["tool"], "topology_invariants")
        self.assertEqual(rep_file["file"], os.path.abspath(path))
        self.assertEqual(rep_file["parameters"]["weld"], "none")
        self.assertEqual(rep_stdout["duplicate_positions"]["excess_vertices"], 2)
        self.assertEqual(rep_file["boundary"]["components"], 2)
        self.assertEqual(rep_file["components"]["count"], 2)

        out_exact = os.path.join(self.tmp, "stacked_exact.json")
        proc2 = subprocess.run(
            [sys.executable, TOOL_PATH, path, "--weld", "exact", "--json", out_exact, "--quiet"],
            capture_output=True, text=True, encoding="utf-8", env=env, cwd=os.path.dirname(TOOLS_DIR))
        self.assertEqual(proc2.returncode, 0, proc2.stderr)
        self.assertEqual(proc2.stdout, "")
        with open(out_exact, "r", encoding="utf-8") as fh:
            rep_exact = json.load(fh)
        self.assertEqual(rep_exact["parameters"]["weld"], "exact")
        self.assertEqual(rep_exact["boundary"]["components"], 1)
        self.assertEqual(rep_exact["components"]["count"], 1)
        self.assertEqual(rep_exact["weld"]["merged_vertices"], 2)

        proc3 = subprocess.run(
            [sys.executable, TOOL_PATH, os.path.join(self.tmp, "does_not_exist.obj")],
            capture_output=True, text=True, encoding="utf-8", env=env, cwd=os.path.dirname(TOOLS_DIR))
        self.assertEqual(proc3.returncode, 2)
        proc4 = subprocess.run(
            [sys.executable, TOOL_PATH, path, "--expected-valence", "5"],
            capture_output=True, text=True, encoding="utf-8", env=env, cwd=os.path.dirname(TOOLS_DIR))
        self.assertEqual(proc4.returncode, 2)

    def test_measure_reads_obj_from_temp_dir(self):
        verts, faces = tetra_mesh()
        path = self.mesh_file("tetra.obj", verts, faces)
        rep = ti.measure(path, weld_mode="exact", feature_angle_deg=100.0)
        self.assertEqual(rep["file"], os.path.abspath(path))
        self.assertEqual(rep["bytes"], os.path.getsize(path))
        self.assertEqual(rep["poles"]["on_feature_line"], 3)
        rep2 = ti.measure(path, weld_mode="exact", feature_angle_deg=100.0)
        rep.pop("seconds")
        rep2.pop("seconds")
        self.assertEqual(json.dumps(rep, sort_keys=True), json.dumps(rep2, sort_keys=True))


if __name__ == "__main__":
    unittest.main(verbosity=2)
