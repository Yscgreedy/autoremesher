#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""downstream_subd 自检（numpy-only，unittest；无外部资产）。

运行:
    python3 -m unittest tools/metrics/test_downstream_subd.py
"""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
import tempfile
import unittest

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import downstream_subd as ds  # noqa: E402

TOOL = os.path.join(HERE, "downstream_subd.py")


def write_obj(path, verts, faces):
    with open(path, "w", encoding="utf-8") as handle:
        for v in verts:
            handle.write("v %.17g %.17g %.17g\n" % (float(v[0]), float(v[1]), float(v[2])))
        for face in faces:
            handle.write("f " + " ".join(str(int(i) + 1) for i in face) + "\n")


def plane_grid(path, n=4, size=1.0, eps=0.0):
    verts = []
    for j in range(n + 1):
        for i in range(n + 1):
            x = size * i / n
            y = size * j / n
            z = eps * size * math.sin(math.pi * i / n) * math.cos(math.pi * j / n)
            verts.append((x, y, z))
    faces = []
    for j in range(n):
        for i in range(n):
            a = j * (n + 1) + i
            faces.append((a, a + 1, a + n + 2, a + n + 1))
    write_obj(path, verts, faces)
    return verts, faces


def box_grid_data(K=2, size=(1.0, 1.0, 1.0), sphere_radius=None, radial_eps=0.0):
    """闭合全四边立方体网格（每面 KxK）；可选投影到球并加径向粗糙度注入。"""
    keymap = {}
    verts = []
    faces = []

    def vid(key):
        if key not in keymap:
            keymap[key] = len(verts)
            verts.append(key)
        return keymap[key]

    defs = [
        ((K, -K, -K), (0, 2, 0), (0, 0, 2)),
        ((-K, K, -K), (0, -2, 0), (0, 0, 2)),
        ((-K, K, -K), (0, 0, 2), (2, 0, 0)),
        ((-K, -K, -K), (2, 0, 0), (0, 0, 2)),
        ((-K, -K, K), (2, 0, 0), (0, 2, 0)),
        ((-K, -K, -K), (0, 2, 0), (2, 0, 0)),
    ]
    for base, du, dv in defs:
        grid = [
            [vid(tuple(base[d] + i * du[d] + j * dv[d] for d in range(3))) for j in range(K + 1)]
            for i in range(K + 1)
        ]
        for i in range(K):
            for j in range(K):
                faces.append((grid[i][j], grid[i + 1][j], grid[i + 1][j + 1], grid[i][j + 1]))
    arr = np.asarray(verts, dtype=np.float64)
    arr[:, 0] *= 0.5 * size[0] / K
    arr[:, 1] *= 0.5 * size[1] / K
    arr[:, 2] *= 0.5 * size[2] / K
    if sphere_radius is not None:
        norm = np.linalg.norm(arr, axis=1)
        arr = arr / norm[:, None] * sphere_radius
        if radial_eps:
            dirs = arr / np.linalg.norm(arr, axis=1)[:, None]
            x, y, z = dirs[:, 0], dirs[:, 1], dirs[:, 2]
            pattern = np.sin(7.0 * x + 1.3) * np.cos(5.0 * y + 0.7) * np.sin(6.0 * z + 0.2)
            arr = arr * (1.0 + radial_eps * pattern)[:, None]
    return arr, faces


def cylinder_data(S=12, Hseg=2, radius=1.0, height=1.0):
    verts = []
    faces = []
    for i in range(Hseg + 1):
        z = -0.5 * height + height * i / Hseg
        for j in range(S):
            theta = 2.0 * math.pi * j / S
            verts.append((radius * math.cos(theta), radius * math.sin(theta), z))
    for i in range(Hseg):
        for j in range(S):
            a = i * S + j
            b = i * S + (j + 1) % S
            c = (i + 1) * S + (j + 1) % S
            d = (i + 1) * S + j
            faces.append((a, b, c, d))
    return np.asarray(verts, dtype=np.float64), faces


def write_mesh(path, verts, faces):
    write_obj(path, verts, faces)
    return path


def run_cli(args, timeout=60):
    proc = subprocess.run(
        [sys.executable, TOOL] + list(args),
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=timeout,
    )
    return proc


class DownstreamSubdTests(unittest.TestCase):
    def assertClose(self, a, b, tol=1e-10, msg=None):
        self.assertIsNotNone(a, msg)
        self.assertIsNotNone(b, msg)
        self.assertLessEqual(abs(float(a) - float(b)), tol, msg or "%r vs %r" % (a, b))

    # -- 1. 细分拓扑与确定性 ------------------------------------------------

    def test_subdivision_topology_and_crease_propagation(self):
        work = tempfile.mkdtemp(prefix="subd-topo-")
        path = os.path.join(work, "cube.obj")
        verts, faces = box_grid_data(K=1)
        write_mesh(path, verts, faces)
        V, F, meta, warnings, inc = ds.prepare_control(*ds.load_obj(path), "error")
        self.assertEqual(V.shape[0], 8)
        self.assertEqual(F.shape[0], 6)
        crease, targets = ds.crease_edges_from_control(V, F, inc, 30.0)
        self.assertEqual(len(crease), 12)
        self.assertEqual(len(targets), 12)
        self.assertTrue(all(abs(t - 90.0) < 1e-9 for t in targets.values()))

        V1, F1, c1, t1 = ds.subdivide(V, F, set(crease), dict(targets))
        self.assertEqual((V1.shape[0], F1.shape[0]), (26, 24))
        edges1 = ds._edge_incidence(F1)
        self.assertEqual(len(edges1), 48)  # V - E + F = 2
        self.assertEqual(len(c1), 24)
        self.assertEqual(len(t1), 24)
        self.assertEqual(len(set(map(tuple, np.sort(F1, axis=1).tolist()))), 24)
        # 确定性：同输入同输出
        V1b, F1b, c1b, t1b = ds.subdivide(V, F, set(crease), dict(targets))
        self.assertTrue(np.array_equal(V1, V1b))
        self.assertTrue(np.array_equal(F1, F1b))
        self.assertEqual(c1, c1b)
        self.assertEqual(t1, t1b)

        V2, F2, c2, t2 = ds.subdivide(V1, F1, set(c1), dict(t1))
        self.assertEqual((V2.shape[0], F2.shape[0]), (98, 96))
        edges2 = ds._edge_incidence(F2)
        self.assertEqual(len(edges2), 192)
        self.assertEqual(len(c2), 48)
        self.assertEqual(len(t2), 48)

    # -- 2. 恒等关 ----------------------------------------------------------

    def test_identity_plane_analytic(self):
        with tempfile.TemporaryDirectory() as work:
            path = os.path.join(work, "plane.obj")
            plane_grid(path, n=4, size=1.0, eps=0.0)
            report = ds.analyze_files(
                path, analytic="plane", max_level=2, crease_angle_deg=60.0, samples_per_level=1024
            )
            self.assertEqual(report["schema"], ds.SCHEMA)
            self.assertTrue(report["ok"])
            self.assertEqual(report["settings"]["levels"], [1, 2])
            self.assertEqual(len(report["levels"]), 2)
            diag = report["normalization"]["diagonal"]
            self.assertClose(diag, math.sqrt(2.0), 1e-9)
            self.assertTrue(report["control"]["is_closed"] is False)
            self.assertGreater(report["control"]["boundary_edges"], 0)
            for level in report["levels"]:
                self.assertFalse(level["is_closed"])
                self.assertGreater(level["boundary_edges"], 0)
                dev = level["deviation"]
                for key in ("mean", "rms", "p95", "max", "mean_norm", "rms_norm", "p95_norm", "max_norm"):
                    self.assertLess(abs(dev[key]), 1e-12, key)
                self.assertEqual(dev["unresolved"], 0)
                self.assertLess(level["normal"]["deviation"]["max_deg"], 1e-9)
                self.assertLess(level["normal"]["smooth_continuity"]["max_deg"], 1e-9)
                self.assertFalse(level["volume"]["applicable"])
                # 开边界按折痕规则处理并在 JSON 中显式记录
                self.assertTrue(level["crease"]["applicable"])
                self.assertGreater(level["crease"]["boundary_crease_edges"], 0)

    def test_identity_plane_obj_reference_and_offset(self):
        with tempfile.TemporaryDirectory() as work:
            path = os.path.join(work, "plane.obj")
            verts, faces = plane_grid(path, n=3, size=1.0, eps=0.0)
            report = ds.analyze_files(
                path, reference_path=path, max_level=2, crease_angle_deg=0.0, samples_per_level=512
            )
            self.assertEqual(report["reference"]["kind"], "obj")
            self.assertEqual(report["reference"]["triangles"], 2 * 3 * 3)
            for level in report["levels"]:
                dev = level["deviation"]
                self.assertEqual(dev["unresolved"], 0)
                for key in ("mean", "rms", "p95", "max", "mean_norm", "rms_norm", "p95_norm", "max_norm"):
                    self.assertLess(abs(dev[key]), 1e-10, key)
                self.assertLess(level["normal"]["deviation"]["max_deg"], 1e-9)
            # 偏移 0.05 的平行参考平面：距离应精确为 0.05（验证点到三角形距离）
            shifted = os.path.join(work, "shifted.obj")
            write_obj(shifted, [(x, y, z + 0.05) for x, y, z in verts], faces)
            rep2 = ds.analyze_files(
                path, reference_path=shifted, max_level=1, crease_angle_deg=0.0, samples_per_level=128
            )
            dev2 = rep2["levels"][0]["deviation"]
            self.assertEqual(dev2["unresolved"], 0)
            self.assertAlmostEqual(dev2["mean"], 0.05, places=10)
            self.assertAlmostEqual(dev2["max"], 0.05, places=10)
            self.assertAlmostEqual(dev2["mean_norm"], 0.05 / rep2["normalization"]["diagonal"], places=10)

    def test_identity_creased_box_and_crease_metrics(self):
        with tempfile.TemporaryDirectory() as work:
            path = os.path.join(work, "box.obj")
            verts, faces = box_grid_data(K=2, size=(1.0, 1.0, 1.0))
            write_mesh(path, verts, faces)
            report = ds.analyze_files(
                path, analytic="box", analytic_params={"size": [1.0, 1.0, 1.0]},
                max_level=2, crease_angle_deg=30.0, samples_per_level=2048,
            )
            self.assertTrue(report["control"]["is_closed"])
            self.assertAlmostEqual(report["control"]["signed_volume"], 1.0, places=10)
            self.assertGreater(report["control"]["sharp_crease_edges"], 0)
            for level in report["levels"]:
                self.assertTrue(level["is_closed"])
                self.assertEqual(level["boundary_edges"], 0)
                dev = level["deviation"]
                self.assertEqual(dev["unresolved"], 0)
                self.assertLess(dev["max_norm"], 1e-10)
                self.assertLess(abs(dev["max"]), 1e-9)
                self.assertLess(level["normal"]["deviation"]["max_deg"], 1e-8)
                self.assertLess(level["normal"]["smooth_continuity"]["max_deg"], 1e-8)
                vol = level["volume"]
                self.assertTrue(vol["applicable"])
                self.assertAlmostEqual(vol["signed"], 1.0, places=10)
                self.assertLess(vol["rel_drift"], 1e-10)
                self.assertLess(vol["drift_norm"], 1e-10)
                crease = level["crease"]
                self.assertTrue(crease["applicable"])
                self.assertGreater(crease["sharp_crease_edges"], 0)
                off = crease["offset"]
                self.assertLess(off["max_norm"], 1e-10)
                self.assertLess(off["energy"], 1e-20)
                drift = crease["dihedral_drift_deg"]
                self.assertGreater(drift["edges"], 0)
                self.assertLess(drift["max_deg"], 1e-8)
            # 关闭角度检测（光滑规则）后角点会收缩：偏差、体积漂移、连续性角均出现
            smooth = ds.analyze_files(
                path, analytic="box", analytic_params={"size": [1.0, 1.0, 1.0]},
                max_level=2, crease_angle_deg=0.0, samples_per_level=1024,
            )
            for level in smooth["levels"]:
                self.assertGreater(level["deviation"]["rms"], 0.0)
                self.assertGreater(level["volume"]["rel_drift"], 0.0)
                self.assertGreater(level["normal"]["smooth_continuity"]["max_deg"], 0.0)
                self.assertFalse(level["crease"]["applicable"])
            self.assertGreater(
                smooth["levels"][1]["volume"]["rel_drift"],
                report["levels"][1]["volume"]["rel_drift"],
            )

    # -- 3. 解析夹具：球与圆柱 ----------------------------------------------

    def test_sphere_fixture_metrics(self):
        with tempfile.TemporaryDirectory() as work:
            path = os.path.join(work, "sphere.obj")
            verts, faces = box_grid_data(K=3, sphere_radius=1.0)
            write_mesh(path, verts, faces)
            report = ds.analyze_files(
                path, analytic="sphere", analytic_params={"radius": 1.0},
                max_level=2, crease_angle_deg=0.0, samples_per_level=512,
            )
            self.assertTrue(report["control"]["is_closed"])
            diag = report["normalization"]["diagonal"]
            self.assertGreater(diag, 1.0)
            l1, l2 = report["levels"]
            self.assertGreater(l1["deviation"]["rms"], 0.0)
            self.assertGreater(l2["deviation"]["rms"], 0.0)
            self.assertClose(l1["deviation"]["rms_norm"], l1["deviation"]["rms"] / diag, 1e-12)
            self.assertClose(l2["deviation"]["p95_norm"], l2["deviation"]["p95"] / diag, 1e-12)
            self.assertEqual(l1["deviation"]["samples"], 512)
            self.assertGreater(l1["deviation"]["available"], l1["deviation"]["samples"])
            self.assertGreater(l1["normal"]["deviation"]["mean_deg"], 0.0)
            # 网格加密后光滑边二面角应收敛减小
            self.assertLess(
                l2["normal"]["smooth_continuity"]["max_deg"],
                l1["normal"]["smooth_continuity"]["max_deg"],
            )
            for level in (l1, l2):
                vol = level["volume"]
                self.assertTrue(vol["applicable"])
                self.assertGreater(vol["signed"], 0.0)
                self.assertGreater(vol["rel_drift"], 0.0)
                self.assertAlmostEqual(vol["abs_drift"], abs(vol["signed"] - vol["control_signed"]), places=12)
                self.assertAlmostEqual(vol["drift_norm"], vol["abs_drift"] / diag ** 3, places=12)
                self.assertFalse(level["crease"]["applicable"])

    def test_cylinder_boundary_fixture(self):
        with tempfile.TemporaryDirectory() as work:
            path = os.path.join(work, "cyl.obj")
            verts, faces = cylinder_data(S=12, Hseg=2, radius=1.0, height=1.0)
            write_mesh(path, verts, faces)
            report = ds.analyze_files(
                path, analytic="cylinder", analytic_params={"radius": 1.0, "height": 4.0},
                max_level=2, crease_angle_deg=0.0, samples_per_level=2048,
            )
            control = report["control"]
            self.assertFalse(control["is_closed"])
            self.assertEqual(control["boundary_edges"], 24)
            l1, l2 = report["levels"]
            self.assertFalse(l1["is_closed"])
            self.assertFalse(l2["is_closed"])
            self.assertEqual(l1["boundary_edges"], 48)
            self.assertEqual(l2["boundary_edges"], 96)
            for level in (l1, l2):
                self.assertGreater(level["deviation"]["rms"], 0.0)
                self.assertFalse(level["volume"]["applicable"])
                crease = level["crease"]
                self.assertTrue(crease["applicable"])
                self.assertEqual(crease["boundary_crease_edges"], level["boundary_edges"])
                self.assertEqual(crease["dihedral_drift_deg"]["edges"], 0)
                self.assertGreater(crease["offset"]["max_norm"], 0.0)
                self.assertGreater(crease["offset"]["energy"], 0.0)
                self.assertAlmostEqual(
                    crease["offset"]["energy"], crease["offset"]["rms_norm"] ** 2, places=12
                )
            # 法线偏离随细分加密而降低（圆柱侧面的法线应向径向收敛）
            self.assertLess(l2["normal"]["deviation"]["mean_deg"], l1["normal"]["deviation"]["mean_deg"])

    # -- 4. 单调注入关 ------------------------------------------------------

    def test_monotonic_injection_plane_perturbation(self):
        with tempfile.TemporaryDirectory() as work:
            eps_values = [0.0, 0.01, 0.02, 0.05]
            per_level = {1: [], 2: []}
            for eps in eps_values:
                path = os.path.join(work, "plane_%g.obj" % eps)
                plane_grid(path, n=4, size=1.0, eps=eps)
                report = ds.analyze_files(
                    path, analytic="plane", max_level=2, crease_angle_deg=0.0,
                    samples_per_level=1024,
                )
                for level in report["levels"]:
                    per_level[level["level"]].append(level["deviation"]["rms"])
            for level_no in (1, 2):
                rms = per_level[level_no]
                self.assertLess(abs(rms[0]), 1e-12)
                for a, b in zip(rms, rms[1:]):
                    self.assertGreater(b, a)
                # 线性算子 + 平面距离 => RMS 关于扰动幅度严格线性
                base = rms[1] / eps_values[1]
                for eps, value in zip(eps_values[1:], rms[1:]):
                    self.assertClose(value / eps, base, 1e-9)

    def test_monotonic_injection_sphere_roughness(self):
        with tempfile.TemporaryDirectory() as work:
            eps_values = [0.0, 0.02, 0.05, 0.1]
            per_level = {1: [], 2: []}
            for eps in eps_values:
                path = os.path.join(work, "sphere_%g.obj" % eps)
                verts, faces = box_grid_data(K=3, sphere_radius=1.0, radial_eps=eps)
                write_mesh(path, verts, faces)
                report = ds.analyze_files(
                    path, analytic="sphere", analytic_params={"radius": 1.0},
                    max_level=2, crease_angle_deg=0.0, samples_per_level=1024,
                )
                for level in report["levels"]:
                    per_level[level["level"]].append(level["deviation"]["rms"])
            for level_no in (1, 2):
                rms = per_level[level_no]
                for a, b in zip(rms, rms[1:]):
                    self.assertGreater(b, a, "level %d RMS not monotonic: %r" % (level_no, rms))

    def test_scale_invariance_of_normalized_deviation(self):
        with tempfile.TemporaryDirectory() as work:
            path_a = os.path.join(work, "plane_a.obj")
            path_b = os.path.join(work, "plane_b.obj")
            plane_grid(path_a, n=4, size=1.0, eps=0.02)
            plane_grid(path_b, n=4, size=10.0, eps=0.02)
            report_a = ds.analyze_files(path_a, analytic="plane", max_level=2, crease_angle_deg=0.0)
            report_b = ds.analyze_files(path_b, analytic="plane", max_level=2, crease_angle_deg=0.0)
            self.assertAlmostEqual(
                report_b["normalization"]["diagonal"],
                10.0 * report_a["normalization"]["diagonal"], places=9
            )
            for la, lb in zip(report_a["levels"], report_b["levels"]):
                self.assertAlmostEqual(la["deviation"]["rms_norm"], lb["deviation"]["rms_norm"], places=10)
                self.assertAlmostEqual(la["deviation"]["max_norm"], lb["deviation"]["max_norm"], places=10)
                self.assertAlmostEqual(lb["deviation"]["rms"], 10.0 * la["deviation"]["rms"], places=10)

    # -- 5. 非四边/边界/非法输入策略 ----------------------------------------

    def test_non_quad_error_and_skip_policy(self):
        with tempfile.TemporaryDirectory() as work:
            mixed = os.path.join(work, "mixed.obj")
            verts = [
                (0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0),
                (2, 0, 0), (3, 0, 0), (2, 1, 0),
            ]
            faces = [[0, 1, 2, 3], [4, 5, 6]]
            write_obj(mixed, verts, faces)

            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(mixed, analytic="plane")
            self.assertEqual(ctx.exception.code, "non_quad_face")

            skipped = ds.analyze_files(mixed, analytic="plane", non_quad_policy="skip", max_level=2)
            self.assertTrue(skipped["ok"])
            self.assertEqual(skipped["control"]["input_faces"], 2)
            self.assertEqual(skipped["control"]["non_quad_faces"], 1)
            self.assertEqual(skipped["control"]["skipped_non_quads"], 1)
            self.assertEqual(skipped["control"]["faces"], 1)
            self.assertEqual(skipped["levels"][0]["faces"], 4)
            self.assertEqual(skipped["levels"][1]["faces"], 16)
            self.assertTrue(any("skipped" in w for w in skipped["warnings"]))

            all_tri = os.path.join(work, "tri.obj")
            write_obj(all_tri, verts[3:], [[0, 1, 2]])
            with self.assertRaises(ds.SubdError) as ctx2:
                ds.analyze_files(all_tri, analytic="plane", non_quad_policy="skip")
            self.assertEqual(ctx2.exception.code, "no_quad_faces")

            json_path = os.path.join(work, "err.json")
            proc = run_cli([mixed, "--analytic", "plane", "--json", json_path])
            self.assertEqual(proc.returncode, 2)
            payload = json.loads(proc.stdout)
            self.assertFalse(payload["ok"])
            self.assertEqual(payload["error"]["code"], "non_quad_face")
            self.assertIn("non-quad", proc.stderr)
            with open(json_path, "r", encoding="utf-8") as handle:
                file_payload = json.load(handle)
            self.assertEqual(file_payload["error"]["code"], "non_quad_face")

    def test_validation_errors(self):
        with tempfile.TemporaryDirectory() as work:
            plane = os.path.join(work, "plane.obj")
            plane_grid(plane, n=2)
            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(os.path.join(work, "missing.obj"), analytic="plane")
            self.assertEqual(ctx.exception.code, "input_not_found")

            bad_idx = os.path.join(work, "badidx.obj")
            with open(bad_idx, "w", encoding="utf-8") as handle:
                handle.write("v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf 1 2 3 9\n")
            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(bad_idx, analytic="plane")
            self.assertEqual(ctx.exception.code, "invalid_obj")

            non_manifold = os.path.join(work, "nm.obj")
            vs = [
                (0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1),
                (0, -1, 0), (1, 1, 0),
            ]
            fs = [[0, 1, 2, 3], [0, 1, 4, 5], [0, 1, 5, 3]]
            write_obj(non_manifold, vs, fs)
            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(non_manifold, analytic="plane")
            self.assertEqual(ctx.exception.code, "non_manifold_edge")

            flat = os.path.join(work, "flat.obj")
            write_obj(flat, [(0, 0, 0)] * 4, [[0, 1, 2, 3]])
            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(flat, analytic="plane")
            self.assertEqual(ctx.exception.code, "degenerate_control")

            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(plane, analytic="sphere", analytic_params={"radius": 0.0})
            self.assertEqual(ctx.exception.code, "invalid_analytic_param")

            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(plane, reference_path=plane, analytic="plane")
            self.assertEqual(ctx.exception.code, "reference_conflict")

            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(plane, analytic="plane", max_level=0)
            self.assertEqual(ctx.exception.code, "invalid_arguments")

    def test_boundary_open_mesh_is_supported_and_reported(self):
        with tempfile.TemporaryDirectory() as work:
            path = os.path.join(work, "plane.obj")
            plane_grid(path, n=3)
            report = ds.analyze_files(path, analytic="plane", max_level=2, crease_angle_deg=60.0)
            self.assertFalse(report["control"]["is_closed"])
            self.assertEqual(report["control"]["boundary_edges"], 12)
            for level in report["levels"]:
                self.assertFalse(level["is_closed"])
                self.assertFalse(level["volume"]["applicable"])
                self.assertIn("boundary_edges", level["volume"]["reason"])
                self.assertEqual(level["non_manifold_edges"], 0)

    # -- 6. CLI 与 JSON 契约 ------------------------------------------------

    def test_cli_json_deterministic_and_file_output(self):
        with tempfile.TemporaryDirectory() as work:
            path = os.path.join(work, "plane.obj")
            plane_grid(path, n=3)
            out_path = os.path.join(work, "report.json")
            proc1 = run_cli([
                path, "--analytic", "plane", "--max-level", "2",
                "--crease-angle", "0", "--samples", "256", "--json", out_path,
            ])
            self.assertEqual(proc1.returncode, 0, proc1.stderr)
            payload = json.loads(proc1.stdout)
            self.assertTrue(payload["ok"])
            self.assertEqual(payload["schema"], ds.SCHEMA)
            self.assertEqual([l["level"] for l in payload["levels"]], [1, 2])
            with open(out_path, "r", encoding="utf-8") as handle:
                on_disk = json.load(handle)
            self.assertEqual(payload, on_disk)
            proc2 = run_cli([
                "--control", path, "--analytic", "plane", "--max-level", "2",
                "--crease-angle", "0", "--samples", "256",
            ])
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            self.assertEqual(proc1.stdout, proc2.stdout)
            # OBJ 参考路径经 CLI 也能跑通
            proc3 = run_cli([path, "--reference", path, "--max-level", "1", "--crease-angle", "0"])
            self.assertEqual(proc3.returncode, 0, proc3.stderr)
            ref_payload = json.loads(proc3.stdout)
            self.assertEqual(ref_payload["reference"]["kind"], "obj")
            self.assertEqual(len(ref_payload["levels"]), 1)
            self.assertLess(ref_payload["levels"][0]["deviation"]["max"], 1e-10)


if __name__ == "__main__":
    unittest.main(verbosity=2)
