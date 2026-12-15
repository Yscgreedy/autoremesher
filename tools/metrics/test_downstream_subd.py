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


def find_cli_binary():
    env = os.environ.get("AUTOREMESHER_BIN")
    candidates = [env] if env else []
    root = os.path.dirname(os.path.dirname(HERE))
    for name in ("autoremesher.exe", "autoremesher"):
        candidates.append(os.path.join(root, "build", "cli", "dist", name))
    for candidate in candidates:
        if candidate and os.path.isfile(candidate):
            return candidate
    return None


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

    # -- 7. 极限曲面层 ------------------------------------------------------

    def test_limit_identity_plane_box_sphere_cylinder(self):
        with tempfile.TemporaryDirectory() as work:
            plane = os.path.join(work, "plane.obj")
            plane_grid(plane, n=4, size=1.0, eps=0.0)
            report = ds.analyze_files(
                plane, analytic="plane", max_level=2, crease_angle_deg=0.0,
                samples_per_level=1024, limit_depth=2,
            )
            lim = report["limit"]
            self.assertEqual(report["settings"]["limit_depth"], 2)
            self.assertEqual(report["settings"]["limit_refinement_depth"], 2)
            self.assertEqual(lim["refinement_depth"], 2)
            self.assertEqual(lim["requested_depth"], 2)
            self.assertEqual(lim["faces"], 16 * 16)
            self.assertEqual(lim["vertices"], 289)
            self.assertFalse(lim["is_closed"])
            self.assertEqual(lim["boundary_edges"], 64)
            self.assertEqual(lim["non_manifold_edges"], 0)
            dev = lim["deviation"]
            for key in ("mean", "rms", "p95", "max", "mean_norm", "rms_norm", "p95_norm", "max_norm"):
                self.assertLess(abs(dev[key]), 1e-12, key)
            self.assertEqual(dev["unresolved"], 0)
            self.assertLess(lim["normal"]["deviation"]["max_deg"], 1e-9)
            self.assertLess(lim["normal"]["smooth_continuity"]["max_deg"], 1e-9)
            self.assertFalse(lim["volume"]["applicable"])
            self.assertIn("boundary_edges", lim["volume"]["reason"])
            crease = lim["crease"]
            self.assertTrue(crease["applicable"])
            self.assertEqual(crease["boundary_crease_edges"], lim["boundary_edges"])
            # 开放边界角点按边界/折痕平滑规则向面内收缩，offset 口径与 levels 相同
            self.assertGreater(crease["offset"]["max_norm"], 0.0)
            self.assertAlmostEqual(
                crease["offset"]["energy"], crease["offset"]["rms_norm"] ** 2, places=12
            )

            box = os.path.join(work, "box.obj")
            verts, faces = box_grid_data(K=2, size=(1.0, 1.0, 1.0))
            write_mesh(box, verts, faces)
            creased = ds.analyze_files(
                box, analytic="box", analytic_params={"size": [1.0, 1.0, 1.0]},
                max_level=2, crease_angle_deg=30.0, samples_per_level=1024, limit_depth=2,
            )
            lim = creased["limit"]
            self.assertEqual(lim["faces"], 24 * 16)
            self.assertTrue(lim["is_closed"])
            self.assertEqual(lim["boundary_edges"], 0)
            self.assertLess(abs(lim["deviation"]["max"]), 1e-9)
            self.assertLess(lim["deviation"]["max_norm"], 1e-10)
            self.assertLess(lim["normal"]["deviation"]["max_deg"], 1e-8)
            self.assertLess(lim["normal"]["smooth_continuity"]["max_deg"], 1e-8)
            vol = lim["volume"]
            self.assertTrue(vol["applicable"])
            self.assertAlmostEqual(vol["signed"], 1.0, places=10)
            self.assertLess(vol["rel_drift"], 1e-10)
            self.assertLess(vol["drift_norm"], 1e-10)
            crease = lim["crease"]
            self.assertTrue(crease["applicable"])
            self.assertEqual(
                crease["sharp_crease_edges"], creased["control"]["sharp_crease_edges"] * 4
            )
            self.assertLess(crease["offset"]["max_norm"], 1e-10)
            self.assertLess(crease["offset"]["energy"], 1e-20)
            self.assertGreater(crease["dihedral_drift_deg"]["edges"], 0)
            self.assertLess(crease["dihedral_drift_deg"]["max_deg"], 1e-8)

            smooth = ds.analyze_files(
                box, analytic="box", analytic_params={"size": [1.0, 1.0, 1.0]},
                max_level=2, crease_angle_deg=0.0, samples_per_level=1024, limit_depth=2,
            )
            slim = smooth["limit"]
            self.assertTrue(slim["volume"]["applicable"])
            self.assertGreater(slim["volume"]["rel_drift"], 0.0)
            self.assertLess(slim["volume"]["signed"], slim["volume"]["control_signed"])
            self.assertGreater(
                slim["volume"]["rel_drift"], smooth["levels"][1]["volume"]["rel_drift"]
            )
            self.assertGreater(slim["deviation"]["rms"], 0.0)
            self.assertGreater(slim["normal"]["smooth_continuity"]["max_deg"], 0.0)
            self.assertFalse(slim["crease"]["applicable"])

            sphere = os.path.join(work, "sphere.obj")
            verts, faces = box_grid_data(K=3, sphere_radius=1.0)
            write_mesh(sphere, verts, faces)
            report_s = ds.analyze_files(
                sphere, analytic="sphere", analytic_params={"radius": 1.0},
                max_level=2, crease_angle_deg=0.0, samples_per_level=512, limit_depth=2,
            )
            lim = report_s["limit"]
            diag = report_s["normalization"]["diagonal"]
            self.assertTrue(lim["is_closed"])
            self.assertEqual(lim["faces"], 54 * 16)
            self.assertGreater(lim["deviation"]["rms"], 0.0)
            self.assertAlmostEqual(lim["deviation"]["rms_norm"], lim["deviation"]["rms"] / diag, places=12)
            self.assertGreater(lim["normal"]["deviation"]["mean_deg"], 0.0)
            self.assertTrue(lim["volume"]["applicable"])
            self.assertGreater(lim["volume"]["signed"], 0.0)
            self.assertGreater(lim["volume"]["rel_drift"], 0.0)
            self.assertAlmostEqual(
                lim["volume"]["abs_drift"], abs(lim["volume"]["signed"] - lim["volume"]["control_signed"]),
                places=12,
            )
            self.assertFalse(lim["crease"]["applicable"])
            deeper = ds.analyze_files(
                sphere, analytic="sphere", analytic_params={"radius": 1.0},
                max_level=2, crease_angle_deg=0.0, samples_per_level=512, limit_depth=3,
            )
            self.assertEqual(deeper["limit"]["faces"], 54 * 64)
            self.assertLess(
                deeper["limit"]["normal"]["smooth_continuity"]["max_deg"],
                0.75 * lim["normal"]["smooth_continuity"]["max_deg"],
            )

            cyl = os.path.join(work, "cyl.obj")
            verts, faces = cylinder_data(S=12, Hseg=2, radius=1.0, height=1.0)
            write_mesh(cyl, verts, faces)
            report_c = ds.analyze_files(
                cyl, analytic="cylinder", analytic_params={"radius": 1.0, "height": 4.0},
                max_level=2, crease_angle_deg=0.0, samples_per_level=512, limit_depth=2,
            )
            lim = report_c["limit"]
            self.assertFalse(lim["is_closed"])
            self.assertEqual(lim["faces"], 24 * 16)
            self.assertEqual(lim["boundary_edges"], 24 * 4)
            self.assertGreater(lim["deviation"]["rms"], 0.0)
            self.assertFalse(lim["volume"]["applicable"])
            crease = lim["crease"]
            self.assertTrue(crease["applicable"])
            self.assertEqual(crease["boundary_crease_edges"], lim["boundary_edges"])
            self.assertEqual(crease["dihedral_drift_deg"]["edges"], 0)
            self.assertGreater(crease["offset"]["max_norm"], 0.0)
            self.assertGreater(crease["offset"]["energy"], 0.0)

    def test_limit_obj_reference_offset_and_nonquad_policy(self):
        with tempfile.TemporaryDirectory() as work:
            control = os.path.join(work, "plane.obj")
            verts, faces = plane_grid(control, n=3, size=1.0, eps=0.0)
            shifted = os.path.join(work, "shifted.obj")
            write_obj(shifted, [(x, y, z + 0.05) for x, y, z in verts], faces)
            report = ds.analyze_files(
                control, reference_path=shifted, max_level=1, crease_angle_deg=0.0,
                samples_per_level=256, limit_depth=1,
            )
            lim = report["limit"]
            self.assertEqual(report["reference"]["kind"], "obj")
            self.assertEqual(lim["deviation"]["unresolved"], 0)
            self.assertAlmostEqual(lim["deviation"]["mean"], 0.05, places=10)
            self.assertAlmostEqual(lim["deviation"]["max"], 0.05, places=10)
            self.assertAlmostEqual(
                lim["deviation"]["mean_norm"],
                0.05 / report["normalization"]["diagonal"],
                places=10,
            )
            align = report["cli_alignment"]
            self.assertTrue(align["applicable"])
            self.assertEqual(align["conclusion"], "supplement")
            self.assertTrue(align["comparison"]["normalization_denominator_matches"])
            self.assertFalse(align["comparison"]["sample_sets_match"])
            self.assertAlmostEqual(align["rms"], 0.05, places=10)
            self.assertAlmostEqual(
                align["rms_pct_diag"], 5.0 / align["diag"], places=10
            )

            mixed = os.path.join(work, "mixed.obj")
            write_obj(
                mixed,
                [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0), (2, 0, 0), (3, 0, 0), (2, 1, 0)],
                [[0, 1, 2, 3], [4, 5, 6]],
            )
            skipped = ds.analyze_files(
                mixed, analytic="plane", non_quad_policy="skip", max_level=2, limit_depth=2
            )
            self.assertEqual(skipped["limit"]["faces"], 16)
            self.assertEqual(skipped["limit"]["refinement_depth"], 2)
            with self.assertRaises(ds.SubdError) as ctx:
                ds.analyze_files(mixed, analytic="plane", limit_depth=0)
            self.assertEqual(ctx.exception.code, "invalid_arguments")

            old_budget = ds.LIMIT_FACE_BUDGET
            ds.LIMIT_FACE_BUDGET = 8
            try:
                small = os.path.join(work, "small.obj")
                plane_grid(small, n=2, size=1.0, eps=0.0)
                budgeted = ds.analyze_files(
                    small, analytic="plane", max_level=1, samples_per_level=64, limit_depth=2
                )
            finally:
                ds.LIMIT_FACE_BUDGET = old_budget
            self.assertEqual(budgeted["limit"]["requested_depth"], 2)
            self.assertEqual(budgeted["limit"]["refinement_depth"], 1)
            self.assertEqual(budgeted["limit"]["faces"], 16)
            self.assertEqual(budgeted["settings"]["limit_face_budget"], 8)
            self.assertTrue(any("refinement depth reduced" in w for w in budgeted["warnings"]))

    def test_limit_monotonic_injection_and_scale_invariance(self):
        with tempfile.TemporaryDirectory() as work:
            eps_values = [0.0, 0.01, 0.02, 0.05]
            rms = []
            for eps in eps_values:
                path = os.path.join(work, "plane_%g.obj" % eps)
                plane_grid(path, n=4, size=1.0, eps=eps)
                report = ds.analyze_files(
                    path, analytic="plane", max_level=2, crease_angle_deg=0.0,
                    samples_per_level=1024, limit_depth=2,
                )
                rms.append(report["limit"]["deviation"]["rms"])
            self.assertLess(abs(rms[0]), 1e-12)
            for a, b in zip(rms, rms[1:]):
                self.assertGreater(b, a)
            base = rms[1] / eps_values[1]
            for eps, value in zip(eps_values[1:], rms[1:]):
                self.assertClose(value / eps, base, 1e-9)

            large = os.path.join(work, "plane_large.obj")
            plane_grid(large, n=4, size=10.0, eps=0.02)
            small = os.path.join(work, "plane_small.obj")
            plane_grid(small, n=4, size=1.0, eps=0.02)
            rep_small = ds.analyze_files(
                small, analytic="plane", max_level=1, crease_angle_deg=0.0, limit_depth=2
            )
            rep_large = ds.analyze_files(
                large, analytic="plane", max_level=1, crease_angle_deg=0.0, limit_depth=2
            )
            self.assertAlmostEqual(
                rep_small["limit"]["deviation"]["rms_norm"],
                rep_large["limit"]["deviation"]["rms_norm"],
                places=10,
            )
            self.assertAlmostEqual(
                rep_large["limit"]["deviation"]["rms"],
                10.0 * rep_small["limit"]["deviation"]["rms"],
                places=10,
            )

            eps_values = [0.0, 0.02, 0.05, 0.1]
            rough = []
            for eps in eps_values:
                path = os.path.join(work, "sphere_%g.obj" % eps)
                verts, faces = box_grid_data(K=3, sphere_radius=1.0, radial_eps=eps)
                write_mesh(path, verts, faces)
                report = ds.analyze_files(
                    path, analytic="sphere", analytic_params={"radius": 1.0},
                    max_level=2, crease_angle_deg=0.0, samples_per_level=512, limit_depth=2,
                )
                rough.append(report["limit"]["deviation"]["rms"])
            for a, b in zip(rough, rough[1:]):
                self.assertGreater(b, a)

    def test_limit_determinism_and_cli_json_contract(self):
        with tempfile.TemporaryDirectory() as work:
            control = os.path.join(work, "plane.obj")
            plane_grid(control, n=3, size=1.0, eps=0.02)
            reference = os.path.join(work, "ref.obj")
            plane_grid(reference, n=2, size=1.0, eps=0.0)
            out_a = os.path.join(work, "a.json")
            out_b = os.path.join(work, "b.json")
            args = [
                control, "--reference", reference, "--max-level", "2",
                "--crease-angle", "0", "--samples", "128", "--limit-depth", "2",
                "--json",
            ]
            proc_a = run_cli(args + [out_a])
            proc_b = run_cli(args + [out_b])
            self.assertEqual(proc_a.returncode, 0, proc_a.stderr)
            self.assertEqual(proc_b.returncode, 0, proc_b.stderr)
            self.assertEqual(proc_a.stdout, proc_b.stdout)
            with open(out_a, "rb") as handle:
                bytes_a = handle.read()
            with open(out_b, "rb") as handle:
                bytes_b = handle.read()
            self.assertEqual(bytes_a, bytes_b)
            self.assertEqual(bytes_a, proc_a.stdout.encode("utf-8"))
            payload = json.loads(proc_a.stdout)
            self.assertTrue(payload["ok"])
            self.assertEqual(payload["limit"]["deviation"]["samples"], 128)
            self.assertEqual(payload["limit"]["refinement_depth"], 2)
            self.assertTrue(payload["cli_alignment"]["applicable"])
            self.assertEqual(payload["cli_alignment"]["conclusion"], "supplement")
            self.assertIn("difference_notes", payload["cli_alignment"])
            self.assertIn("limit_depth", payload["settings"])
            self.assertIn("limit", payload)
            # 同一输入在进程内重复分析也完全确定
            rep_a = ds.analyze_files(
                control, reference_path=reference, max_level=2, crease_angle_deg=0.0,
                samples_per_level=128, limit_depth=2,
            )
            rep_b = ds.analyze_files(
                control, reference_path=reference, max_level=2, crease_angle_deg=0.0,
                samples_per_level=128, limit_depth=2,
            )
            self.assertEqual(json.dumps(rep_a, ensure_ascii=False), json.dumps(rep_b, ensure_ascii=False))
            self.assertEqual(rep_a["limit"], rep_b["limit"])
            self.assertEqual(rep_a["limit"], payload["limit"])

            bad = run_cli([control, "--analytic", "plane", "--limit-depth", "0"])
            self.assertEqual(bad.returncode, 2)
            bad_payload = json.loads(bad.stdout)
            self.assertFalse(bad_payload["ok"])
            self.assertEqual(bad_payload["error"]["code"], "invalid_arguments")
            analytic = ds.analyze_files(control, analytic="plane", max_level=1, limit_depth=1)
            self.assertFalse(analytic["cli_alignment"]["applicable"])
            self.assertEqual(analytic["cli_alignment"]["conclusion"], "supplement")

    # -- 8. CLI subd1RmsPctDiag 对齐 ----------------------------------------

    def test_cli_subd1_point_cloud_and_denominator_alignment(self):
        with tempfile.TemporaryDirectory() as work:
            control = os.path.join(work, "plane.obj")
            verts, faces = plane_grid(control, n=2, size=1.0, eps=0.0)
            V = np.asarray(verts, dtype=np.float64)
            ref_path = os.path.join(work, "large_shifted.obj")
            write_obj(
                ref_path,
                [(-0.5, -0.5, 0.05), (1.5, -0.5, 0.05), (1.5, 1.5, 0.05), (-0.5, 1.5, 0.05)],
                [[0, 1, 2, 3]],
            )
            ref = ds.ReferenceSurface.from_obj(ref_path, [], keep_degenerate_triangles=True)
            stats = ds.cli_subd1_stats(V, faces, ref)
            self.assertEqual(stats["point_counts"], {"face_points": 4, "edge_points": 12, "vertex_points": 9})
            self.assertEqual(stats["total_points"], 25)
            self.assertEqual(stats["samples"], 25)
            self.assertEqual(stats["unresolved"], 0)
            self.assertAlmostEqual(stats["rms"], 0.05, places=12)
            self.assertAlmostEqual(stats["max"], 0.05, places=12)
            self.assertAlmostEqual(stats["diag"], math.sqrt(8.0), places=12)
            self.assertAlmostEqual(stats["rms_pct_diag"], 5.0 / math.sqrt(8.0), places=12)
            self.assertAlmostEqual(stats["max_pct_diag"], 5.0 / math.sqrt(8.0), places=12)
            self.assertEqual(stats["diag_source"], "reference_bbox_diagonal")

            report = ds.analyze_files(
                control, reference_path=ref_path, max_level=1, crease_angle_deg=0.0,
                samples_per_level=128, limit_depth=1,
            )
            self.assertAlmostEqual(report["normalization"]["diagonal"], math.sqrt(2.0), places=12)
            self.assertAlmostEqual(report["cli_alignment"]["diag"], math.sqrt(8.0), places=12)
            self.assertFalse(report["cli_alignment"]["comparison"]["normalization_denominator_matches"])
            self.assertAlmostEqual(
                report["levels"][0]["deviation"]["rms_norm"], 0.05 / math.sqrt(2.0), places=10
            )
            self.assertAlmostEqual(
                report["cli_alignment"]["rms_pct_diag"], 5.0 / math.sqrt(8.0), places=10
            )

            # 闭合四边网格且无折痕时，CLI 点集与 subdivide 的一层顶点一致
            cube_v, cube_f = box_grid_data(K=1)
            cube_v = np.asarray(cube_v, dtype=np.float64)
            pts, counts = ds.cli_subd1_points(cube_v, cube_f)
            self.assertEqual(counts, {"face_points": 6, "edge_points": 12, "vertex_points": 8})
            Vq, Fq, meta, warnings, inc = ds.prepare_control(
                cube_v, [list(f) for f in cube_f], "error"
            )
            V1, F1, c1, t1 = ds.subdivide(Vq, Fq, set(), {})
            self.assertEqual(pts.shape, V1.shape)
            order_a = np.lexsort((pts[:, 2], pts[:, 1], pts[:, 0]))
            order_b = np.lexsort((V1[:, 2], V1[:, 1], V1[:, 0]))
            self.assertTrue(np.allclose(pts[order_a], V1[order_b], atol=1e-12))

            # 非四边面：CLI 规则按任意多边形面工作且不报错
            tri_pts, tri_counts = ds.cli_subd1_points(
                np.array([(0, 0, 0), (1, 0, 0), (0, 1, 0)], dtype=np.float64), [[0, 1, 2]]
            )
            self.assertEqual(tri_counts, {"face_points": 1, "edge_points": 3, "vertex_points": 3})
            self.assertEqual(tri_pts.shape, (7, 3))
            self.assertTrue(np.all(np.isfinite(tri_pts)))

            # 光滑内部顶点的极限模板在平面上是恒等映射（线性坐标再生）
            plane_v, plane_f = plane_grid(
                os.path.join(work, "bigplane.obj"), n=4, size=1.0, eps=0.0
            )
            plane_v = np.asarray(plane_v, dtype=np.float64)
            Vp, Fp, pmeta, pwarn, pinc = ds.prepare_control(
                plane_v, [list(f) for f in plane_f], "error"
            )
            pcrease, ptargets = ds.crease_edges_from_control(Vp, Fp, pinc, 0.0)
            limit_v = ds.catmull_clark_limit_positions(Vp, Fp, pcrease)
            center = 2 * 5 + 2  # 5x5 grid 的中心顶点
            self.assertTrue(np.allclose(limit_v[center], Vp[center], atol=1e-12))
            edge_mid = 5 + 2
            self.assertTrue(np.allclose(limit_v[edge_mid], Vp[edge_mid], atol=1e-12))

    def test_cli_alignment_with_real_cli_binary(self):
        binary = find_cli_binary()
        if binary is None:
            self.skipTest("autoremesher CLI binary not built")
        with tempfile.TemporaryDirectory() as work:
            input_path = os.path.join(work, "cube.obj")
            verts, faces = box_grid_data(K=2, size=(1.0, 1.0, 1.0))
            write_mesh(input_path, verts, faces)
            remeshed = os.path.join(work, "remeshed.obj")
            proc = subprocess.run(
                [
                    binary, "--input", input_path, "--output", remeshed,
                    "--target-quads", "48", "--deviation", "--json",
                    "--log-level", "quiet", "--threads", "1",
                ],
                capture_output=True, text=True, encoding="utf-8", timeout=120,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            result = None
            for line in proc.stdout.splitlines():
                line = line.strip()
                if not line.startswith("{"):
                    continue
                event = json.loads(line)
                if event.get("type") == "result":
                    result = event
            self.assertIsNotNone(result)
            dev = result["deviation"]
            for key in ("samples", "unresolved", "diag", "subd1Rms", "subd1RmsPctDiag",
                        "subd1Max", "subd1MaxPctDiag"):
                self.assertIn(key, dev)
            self.assertGreater(dev["samples"], 0)
            self.assertEqual(dev["unresolved"], 0)
            self.assertGreater(dev["diag"], 0.0)
            self.assertGreater(dev["subd1Rms"], 0.0)
            self.assertGreater(dev["subd1RmsPctDiag"], 0.0)

            tool = run_cli([
                remeshed, "--reference", input_path, "--max-level", "1",
                "--crease-angle", "0", "--samples", "256", "--limit-depth", "2",
            ], timeout=120)
            self.assertEqual(tool.returncode, 0, tool.stderr)
            report = json.loads(tool.stdout)
            align = report["cli_alignment"]
            self.assertTrue(align["applicable"])
            self.assertEqual(align["conclusion"], "supplement")
            self.assertGreater(dev["samples"], 0)
            self.assertEqual(align["samples"], sum(align["point_counts"].values()))
            self.assertAlmostEqual(align["diag"], dev["diag"], delta=2e-6)
            self.assertAlmostEqual(align["rms"], dev["subd1Rms"], delta=2e-6)
            self.assertAlmostEqual(align["rms_pct_diag"], dev["subd1RmsPctDiag"], delta=2e-4)
            self.assertAlmostEqual(align["max"], dev["subd1Max"], delta=2e-6)
            self.assertAlmostEqual(align["max_pct_diag"], dev["subd1MaxPctDiag"], delta=2e-4)
            self.assertEqual(align["diag_source"], "reference_bbox_diagonal")
            self.assertEqual(align["point_counts"]["face_points"], result["quads"])
            self.assertEqual(align["point_counts"]["vertex_points"], result["vertices"])
            self.assertNotEqual(align["samples"], report["levels"][0]["deviation"]["samples"])
            self.assertIn("limit", report)
            self.assertGreater(report["limit"]["deviation"]["rms"], 0.0)


    # -- 9. TriGrid 精确最近点（BVH 兜底）与参考缓存 -------------------------

    def test_trigrid_exact_nearest_far_and_multi_ring_vs_bruteforce(self):
        rng = np.random.default_rng(20261215)
        verts = rng.uniform(-1.0, 1.0, (120, 3))
        tris = np.asarray(
            [[i % 120, (i + 13) % 120, (i + 47) % 120] for i in range(240)], dtype=np.int64
        )
        grid = ds.TriGrid(verts, tris)
        pts = rng.uniform(-8.0, 8.0, (300, 3))
        far = np.array([[1.0e4, -2.0e4, 3.0e4], [-500.0, -700.0, 900.0], [250.0, 0.0, 0.0]])
        on_mesh = np.vstack([
            verts[:10],
            0.5 * (verts[:5] + verts[13:18]),
            0.5 * (verts[:5] + verts[47:52]),
        ])
        pts = np.vstack([pts, far, on_mesh])
        dist, tri = grid.nearest(pts)
        bd, bt = grid._bruteforce(pts)
        self.assertTrue(np.all(np.isfinite(dist)))
        self.assertEqual(int((~np.isfinite(dist)).sum()), 0)
        np.testing.assert_allclose(dist, bd, rtol=0.0, atol=1e-12)
        np.testing.assert_array_equal(tri, bt)
        # 确定性：重复查询逐位一致
        dist2, tri2 = grid.nearest(pts)
        self.assertTrue(np.array_equal(dist, dist2))
        self.assertTrue(np.array_equal(tri, tri2))
        # 更小的网格环数也只是提前交给 BVH，结果仍与暴力一致
        for mr in (0, 1, 4):
            dm, tm = grid.nearest(pts, max_ring=mr)
            np.testing.assert_allclose(dm, bd, rtol=0.0, atol=1e-12)
            np.testing.assert_array_equal(tm, bt)

    def test_trigrid_over_2048_unresolved_stress_exact(self):
        n = 32
        verts = []
        for j in range(n + 1):
            for i in range(n + 1):
                verts.append((i / n, j / n, 0.0))
        tris = []
        for j in range(n):
            for i in range(n):
                a = j * (n + 1) + i
                b = a + 1
                c = a + n + 1
                d = c + 1
                tris.append((a, b, d))
                tris.append((a, d, c))
        grid = ds.TriGrid(np.asarray(verts, dtype=np.float64), np.asarray(tris, dtype=np.int64))
        rng = np.random.default_rng(99)
        count = 2600  # > 旧实现的 2048 暴力回退上限
        pts = np.column_stack([
            rng.uniform(-2.0, 3.0, count),
            rng.uniform(-2.0, 3.0, count),
            rng.uniform(2.0, 6.0, count),
        ])
        # 所有点到 z=0 网格的最近距离都远超 8 个网格单元，旧逻辑必然 unresolved
        self.assertGreater(8.0 * grid.cell, 0.0)
        self.assertTrue(np.all(pts[:, 2] > 8.0 * grid.cell))
        dist, tri = grid.nearest(pts)
        self.assertTrue(np.all(np.isfinite(dist)))
        self.assertTrue(np.all(dist > 1.0))
        self.assertTrue(np.all(tri >= 0))
        # 抽样对比精确暴力（T=2048，小样本暴力成本可控）
        sel = np.linspace(0, count - 1, 24, dtype=np.int64)
        bd, bt = grid._bruteforce(pts[sel])
        np.testing.assert_allclose(dist[sel], bd, rtol=0.0, atol=1e-12)
        np.testing.assert_array_equal(tri[sel], bt)
        # 确定性
        dist2, tri2 = grid.nearest(pts)
        self.assertTrue(np.array_equal(dist, dist2))
        self.assertTrue(np.array_equal(tri, tri2))

    def test_reference_cache_hit_miss_corrupt_version_and_different_file(self):
        with tempfile.TemporaryDirectory() as work:
            ref1 = os.path.join(work, "ref_a.obj")
            write_obj(
                ref1,
                [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (1.0, 1.0, 0.0)],
                [[0, 1, 3], [0, 3, 2]],
            )
            ref2 = os.path.join(work, "sub", "ref_b.obj")
            os.makedirs(os.path.dirname(ref2))
            write_obj(
                ref2,
                [(0.0, 0.0, 0.5), (2.0, 0.0, 0.5), (0.0, 2.0, 0.5), (2.0, 2.0, 0.5)],
                [[0, 1, 3], [0, 3, 2]],
            )
            cache_dir = os.path.join(work, "cache")
            os.makedirs(cache_dir)
            probe = np.array([[0.2, 0.2, 0.3], [5.0, -2.0, 4.0], [0.7, 0.7, 0.0]])

            # 默认不启用缓存：不写任何文件
            base1 = ds.ReferenceSurface.from_obj(ref1, [])
            self.assertEqual(os.listdir(cache_dir), [])
            base1_d, base1_n, _ = base1.evaluate(probe, want_normals=True)

            # 未命中：重建并落盘
            warnings = []
            miss = ds.ReferenceSurface.from_obj(ref1, warnings, cache_dir=cache_dir)
            self.assertEqual(warnings, [])
            cache_path1 = ds.reference_cache_path(cache_dir, ref1)
            self.assertTrue(os.path.isfile(cache_path1))
            self.assertEqual(miss.meta(), base1.meta())
            self.assertTrue(np.array_equal(miss.tri_normals, base1.tri_normals))
            self.assertTrue(np.array_equal(miss.grid.a, base1.grid.a))
            self.assertTrue(np.array_equal(miss.grid.keys, base1.grid.keys))

            # 命中：绕过 OBJ 解析与索引重建，结果与未缓存一致
            original_load_obj = ds.load_obj

            def fail_load_obj(*_args, **_kwargs):
                raise AssertionError("cache hit must not reparse the reference OBJ")

            ds.load_obj = fail_load_obj
            try:
                warnings = []
                hit = ds.ReferenceSurface.from_obj(ref1, warnings, cache_dir=cache_dir)
            finally:
                ds.load_obj = original_load_obj
            self.assertEqual(warnings, [])
            hit_d, hit_n, hit_u = hit.evaluate(probe, want_normals=True)
            self.assertEqual(hit_u, 0)
            np.testing.assert_array_equal(hit_d, base1_d)
            np.testing.assert_array_equal(hit_n, base1_n)
            # 命中后 BVH 惰性重建也能工作（检查缓存只保存网格索引，不误用缺失的 BVH）
            self.assertEqual(int((~np.isfinite(hit_d)).sum()), 0)

            # 损坏缓存：回退重建并写 warning，不静默错用；重建后覆盖为有效缓存
            with open(cache_path1, "wb") as handle:
                handle.write(b"not-a-valid-npz-cache")
            warnings = []
            rebuilt = ds.ReferenceSurface.from_obj(ref1, warnings, cache_dir=cache_dir)
            self.assertTrue(any("reference cache ignored" in w for w in warnings), warnings)
            rebuilt_d, rebuilt_n, _ = rebuilt.evaluate(probe, want_normals=True)
            np.testing.assert_array_equal(rebuilt_d, base1_d)
            warnings = []
            good_again = ds.ReferenceSurface.from_obj(ref1, warnings, cache_dir=cache_dir)
            self.assertEqual(warnings, [])
            np.testing.assert_array_equal(good_again.evaluate(probe)[0], base1_d)

            # 版本不符：回退重建并写 warning
            np.savez(
                cache_path1,
                cache_version=np.int64(ds.REFERENCE_CACHE_VERSION + 7),
                sha256=np.asarray(ds._file_sha256(ref1)),
                keep_degenerate_triangles=np.int64(0),
            )
            warnings = []
            restored = ds.ReferenceSurface.from_obj(ref1, warnings, cache_dir=cache_dir)
            self.assertTrue(any("version mismatch" in w for w in warnings), warnings)
            np.testing.assert_array_equal(restored.evaluate(probe)[0], base1_d)

            # 不同参考文件：sha256 不同、缓存路径不同、不复用
            self.assertNotEqual(
                ds.reference_cache_path(cache_dir, ref1),
                ds.reference_cache_path(cache_dir, ref2),
            )
            base2 = ds.ReferenceSurface.from_obj(ref2, [])
            warnings = []
            cached2 = ds.ReferenceSurface.from_obj(ref2, warnings, cache_dir=cache_dir)
            self.assertEqual(warnings, [])
            self.assertTrue(np.array_equal(cached2.tri_normals, base2.tri_normals))
            probe2 = np.array([[0.5, 0.5, 0.9]])
            np.testing.assert_array_equal(cached2.evaluate(probe2)[0], base2.evaluate(probe2)[0])
            self.assertNotEqual(float(cached2.evaluate(probe)[0][0]), float(base1_d[0]))
            # 退化三角形保留策略也分桶，不串用
            self.assertNotEqual(
                ds.reference_cache_path(cache_dir, ref1, keep_degenerate_triangles=True),
                cache_path1,
            )

            # 行内 API 与 CLI 接线：启用缓存时报告结构/数值与不启用一致
            control = os.path.join(work, "control.obj")
            plane_grid(control, n=2, size=1.0, eps=0.0)
            plain = ds.analyze_files(
                control, reference_path=ref1, max_level=1, crease_angle_deg=0.0,
                samples_per_level=32, limit_depth=1,
            )
            cached_rep = ds.analyze_files(
                control, reference_path=ref1, max_level=1, crease_angle_deg=0.0,
                samples_per_level=32, limit_depth=1, reference_cache_dir=cache_dir,
            )
            self.assertEqual(
                json.dumps(plain, ensure_ascii=False), json.dumps(cached_rep, ensure_ascii=False)
            )
            proc = run_cli([
                control, "--reference", ref1, "--max-level", "1", "--crease-angle", "0",
                "--samples", "32", "--limit-depth", "1", "--reference-cache-dir", cache_dir,
            ])
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(
                json.dumps(json.loads(proc.stdout), ensure_ascii=False),
                json.dumps(plain, ensure_ascii=False),
            )


    def test_point_tri_dist_mixed_degenerate_triangles(self):
        # 同一批里混合退化（共线）与非退化三角形，ok 掩码非全 True；
        # 退化三角形应按三条边段距离处理，且不会因 inside 长度=ok.sum() 发生索引错误。
        p = np.array([
            [1.0, 1.0, 0.0],
            [3.0, 0.0, 0.0],
            [0.5, 0.5, 0.0],
            [0.5, 0.5, 0.0],
        ], dtype=np.float64)
        a = np.array([[0.0, 0.0, 0.0], [0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [0.0, 1.0, 0.0]])
        b = np.array([[2.0, 0.0, 0.0], [1.0, 0.0, 0.0], [2.0, 0.0, 0.0], [0.0, 2.0, 0.0]])
        c = np.array([[1.0, 0.0, 0.0], [2.0, 0.0, 0.0], [1.0, 0.0, 0.0], [1.0, 1.0, 0.0]])
        d = ds._point_tri_dist(p, a, b, c)
        self.assertEqual(d.shape, (4,))
        expected = np.array([1.0, 1.0, math.sqrt(0.5), 0.5], dtype=np.float64)
        np.testing.assert_allclose(d, expected, rtol=0.0, atol=1e-12)
        # 全退化批次（ok 全 False）同样可用
        d_all = ds._point_tri_dist(
            p[:2], a[:2], b[:2], c[:2]
        )
        np.testing.assert_allclose(d_all, np.array([1.0, 1.0]), rtol=0.0, atol=1e-12)

    def test_cli_alignment_reference_with_degenerate_triangles(self):
        with tempfile.TemporaryDirectory() as work:
            control = os.path.join(work, "control.obj")
            plane_grid(control, n=2, size=1.0, eps=0.0)
            ref_clean = os.path.join(work, "ref_clean.obj")
            write_obj(
                ref_clean,
                [(0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0)],
                [[0, 1, 3], [0, 3, 2]],
            )
            # 在正常三角形之间混入零面积共线三角形（0,4,3），并保留一个共线点
            ref_deg = os.path.join(work, "ref_deg.obj")
            write_obj(
                ref_deg,
                [(0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0), (0.5, 0.5, 0)],
                [[0, 1, 3], [0, 4, 3], [0, 3, 2]],
            )
            warnings = []
            main_ref = ds.ReferenceSurface.from_obj(ref_deg, warnings)
            self.assertEqual(main_ref.triangles, 2)
            self.assertEqual(main_ref.degenerate_triangles_skipped, 1)
            self.assertTrue(any("degenerate" in w for w in warnings))
            # keep_degenerate_triangles=True 保留退化三角形（cli_alignment 路径）
            align_ref = ds.ReferenceSurface.from_obj(ref_deg, [], keep_degenerate_triangles=True)
            self.assertEqual(align_ref.triangles, 3)
            self.assertEqual(align_ref.degenerate_triangles_skipped, 0)
            clean_ref = ds.ReferenceSurface.from_obj(ref_clean, [])
            probe = np.array([
                [0.2, 0.3, 0.0],
                [0.7, 0.4, 0.05],
                [0.5, 0.5, 0.2],
                [2.0, -1.0, 1.5],
            ])
            d_deg, n_deg, u_deg = align_ref.evaluate(probe, want_normals=True)
            d_clean, _, u_clean = clean_ref.evaluate(probe, want_normals=True)
            self.assertEqual(u_deg, 0)
            self.assertEqual(u_clean, 0)
            np.testing.assert_allclose(d_deg, d_clean, rtol=0.0, atol=1e-12)
            self.assertTrue(np.all(np.isfinite(n_deg)))

            # 命令行分析完整走 cli_alignment（会以 keep_degenerate_triangles=True 重载参考）
            report_deg = ds.analyze_files(
                control, reference_path=ref_deg, max_level=1, crease_angle_deg=0.0,
                samples_per_level=32, limit_depth=1,
            )
            report_clean = ds.analyze_files(
                control, reference_path=ref_clean, max_level=1, crease_angle_deg=0.0,
                samples_per_level=32, limit_depth=1,
            )
            self.assertTrue(report_deg["ok"])
            self.assertTrue(report_deg["cli_alignment"]["applicable"])
            self.assertEqual(report_deg["cli_alignment"]["unresolved"], 0)
            self.assertGreater(report_deg["cli_alignment"]["samples"], 0)
            self.assertEqual(
                report_deg["cli_alignment"]["samples"], report_clean["cli_alignment"]["samples"]
            )
            self.assertAlmostEqual(
                report_deg["cli_alignment"]["rms"], report_clean["cli_alignment"]["rms"], places=12
            )

            # TriGrid（细网格 + BVH 两条路径）在混合退化三角形下结果与精确暴力一致
            verts = np.asarray(
                [(0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0), (0.5, 0.5, 0)], dtype=np.float64
            )
            tris = np.asarray([[0, 1, 3], [0, 4, 3], [0, 3, 2]], dtype=np.int64)
            grid = ds.TriGrid(verts, tris)
            far_pts = np.vstack([
                probe,
                np.array([[10.0, -20.0, 30.0], [-5.0, 7.0, 9.0]]),
            ])
            dist, tri = grid.nearest(far_pts)
            bd, bt = grid._bruteforce(far_pts)
            self.assertTrue(np.all(np.isfinite(dist)))
            np.testing.assert_allclose(dist, bd, rtol=0.0, atol=1e-12)
            np.testing.assert_array_equal(tri, bt)


if __name__ == "__main__":
    unittest.main(verbosity=2)
