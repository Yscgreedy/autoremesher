#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""face_budget 自检：合成网格上的恒等 / 分区 / 分辨率单调性 / 密度注入（numpy-only）。

运行:  python tools/metrics/test_face_budget.py
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import face_budget as fb  # noqa: E402
import mesh_metrics as mm  # noqa: E402

_FAILED = []
_PASSED = []


def check(name, cond, detail=""):
    if cond:
        _PASSED.append(name)
        print("PASS  %s" % name)
    else:
        _FAILED.append(name)
        print("FAIL  %s  %s" % (name, detail))


def approx(a, b, tol=1e-7):
    if a is None or b is None:
        return False
    return abs(float(a) - float(b)) <= tol


def write_obj(path, verts, faces, quads_only=True):
    del quads_only
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("# face_budget test mesh\n")
        for v in verts:
            fh.write("v %.17g %.17g %.17g\n" % (v[0], v[1], v[2]))
        for f in faces:
            fh.write("f " + " ".join(str(i) for i in f) + "\n")


def plane_obj(path, n, size=1.0):
    verts = []
    for j in range(n + 1):
        for i in range(n + 1):
            verts.append((size * i / n, size * j / n, 0.0))
    faces = []
    for j in range(n):
        for i in range(n):
            a = j * (n + 1) + i + 1
            b = a + 1
            c = b + (n + 1)
            d = a + (n + 1)
            faces.append([a, b, c, d])
    write_obj(path, verts, faces)
    return len(faces)


def subdivided_cube_obj(path, n, project_sphere=False):
    """[0,1]^3 立方体每面 n x n 网格，顶点焊接，朝外绕序；可选投影到单位球。"""
    verts = []
    vmap = {}

    def vid(p):
        if project_sphere:
            c = np.asarray(p, dtype=np.float64) * 2.0 - 1.0
            c = c / np.linalg.norm(c)
            key = (round(float(c[0]), 12), round(float(c[1]), 12), round(float(c[2]), 12))
        else:
            key = (round(float(p[0]), 12), round(float(p[1]), 12), round(float(p[2]), 12))
        if key not in vmap:
            vmap[key] = len(verts) + 1
            verts.append(c if project_sphere else p)
        return vmap[key]

    faces = []
    sides = [
        ((1, 0, 0), (0, 1, 0), (0, 0, 1)),   # +x
        ((0, 0, 0), (0, 0, 1), (0, 1, 0)),   # -x
        ((0, 1, 0), (0, 0, 1), (1, 0, 0)),   # +y
        ((0, 0, 0), (1, 0, 0), (0, 0, 1)),   # -y
        ((0, 0, 1), (1, 0, 0), (0, 1, 0)),   # +z
        ((0, 0, 0), (0, 1, 0), (1, 0, 0)),   # -z
    ]
    for origin, du, dv in sides:
        o = np.asarray(origin, dtype=np.float64)
        u = np.asarray(du, dtype=np.float64)
        v = np.asarray(dv, dtype=np.float64)
        grid = [[vid(o + u * (i / n) + v * (j / n)) for i in range(n + 1)]
                for j in range(n + 1)]
        for j in range(n):
            for i in range(n):
                faces.append([grid[j][i], grid[j][i + 1],
                              grid[j + 1][i + 1], grid[j + 1][i]])
    write_obj(path, verts, faces)
    return len(faces)


def cylinder_obj(path, n_seg, rows, radius=1.0, height=1.0):
    """开口圆柱：沿 z 方向 rows 层，n_seg 段，周向焊接。"""
    verts = []
    for j in range(rows + 1):
        z = height * j / rows
        for i in range(n_seg):
            th = 2.0 * np.pi * i / n_seg
            verts.append((radius * np.cos(th), radius * np.sin(th), z))
    faces = []
    for j in range(rows):
        for i in range(n_seg):
            i2 = (i + 1) % n_seg
            a = j * n_seg + i + 1
            b = j * n_seg + i2 + 1
            c = (j + 1) * n_seg + i2 + 1
            d = (j + 1) * n_seg + i + 1
            faces.append([a, b, c, d])
    write_obj(path, verts, faces)
    return len(faces)


def report_of(path, **kw):
    kw.setdefault("quiet", True)
    return fb.analyze(mm.load_obj(path, quiet=True), **kw)


def check_identity(tag, rep, n_faces):
    """分区恒等：面数/占比/面积/边数自洽。"""
    regs = rep["regions"]
    fsum = sum(regs[r]["face_count"] for r in fb.REGIONS)
    check("%s: face partition identity" % tag, fsum == n_faces,
          "sum %d vs %d" % (fsum, n_faces))
    rsum = sum(regs[r]["face_ratio"] or 0.0 for r in fb.REGIONS)
    check("%s: face ratio sums to 1" % tag, approx(rsum, 1.0, 1e-9), str(rsum))
    asum = sum(regs[r]["area_total"] for r in fb.REGIONS)
    check("%s: area partition identity" % tag,
          approx(asum, rep["global"]["total_area"], 1e-9 * max(1.0, asum)),
          "%r vs %r" % (asum, rep["global"]["total_area"]))
    check("%s: global face count" % tag,
          rep["input"]["faces"] == n_faces, str(rep["input"]["faces"]))
    check("%s: region counts match totals" % tag,
          sum(rep["global"]["regions"]["face_counts"].values()) == n_faces)
    for r in fb.REGIONS:
        stats = regs[r]["face_areas"]
        if stats["count"] > 0:
            ok = (stats["min"] <= stats["p50"] <= stats["p95"] <= stats["max"] + 1e-15)
            check("%s/%s: area stats ordered" % (tag, r), ok, str(stats))
        es = regs[r]["edge_lengths"]
        if es["count"] > 0:
            ok = (es["min"] <= es["p50"] <= es["p95"] <= es["max"] + 1e-15)
            check("%s/%s: edge stats ordered" % (tag, r), ok, str(es))
    # JSON round-trip (no NaN / inf)
    json.loads(json.dumps(rep, allow_nan=False))


def test_plane_identity(tmp):
    p = os.path.join(tmp, "plane5.obj")
    nf = plane_obj(p, 5)
    rep = report_of(p)
    check_identity("plane5", rep, nf)
    regs = rep["regions"]
    check("plane5: all quads", rep["input"]["quads"] == 25 and rep["input"]["non_quads"] == 0)
    check("plane5: boundary ring 1 count", regs["open_boundary"]["face_count"] == 16,
          str(regs["open_boundary"]["face_count"]))
    check("plane5: plane core count", regs["planar_core"]["face_count"] == 9,
          str(regs["planar_core"]["face_count"]))
    check("plane5: no crease/curvature",
          regs["crease_junction"]["face_count"] == 0 and regs["curvature"]["face_count"] == 0)
    check("plane5: total area 1", approx(rep["global"]["total_area"], 1.0))
    check("plane5: boundary area ratio 16/25",
          approx(regs["open_boundary"]["area_ratio"], 16.0 / 25.0))
    check("plane5: edge len 0.2", approx(regs["planar_core"]["edge_lengths"]["p50"], 0.2))
    # 开放边界是一个闭合环：4 条边 x n=5 段 = 20 条边界边、1 条链。
    check("plane5: boundary chain count 1",
          regs["open_boundary"]["effective_resolution"]["feature_chains"]["count"] == 1,
          str(regs["open_boundary"]["effective_resolution"]["feature_chains"]))
    check("plane5: boundary chain quads 20",
          approx(regs["open_boundary"]["effective_resolution"]["feature_chains"]["quads_p50"], 20.0))
    check("plane5: planar bbox resolution",
          approx(regs["planar_core"]["effective_resolution"]["quads_per_bbox_diagonal"],
                 np.sqrt(2.0) / 0.2, 1e-6))
    check("plane5: planar not_applicable sampling",
          regs["planar_core"]["sampling"]["verdict"] == "not_applicable")

    rep2 = report_of(p, boundary_rings=2)
    check("plane5 ring2: boundary 24", rep2["regions"]["open_boundary"]["face_count"] == 24,
          str(rep2["regions"]["open_boundary"]["face_count"]))
    check("plane5 ring2: core 1", rep2["regions"]["planar_core"]["face_count"] == 1)
    check_identity("plane5-ring2", rep2, nf)

    # Resolution monotonicity under density injection (same plane, finer grid).
    p10 = os.path.join(tmp, "plane10.obj")
    nf10 = plane_obj(p10, 10)
    rep10 = report_of(p10)
    check_identity("plane10", rep10, nf10)
    h5 = rep["global"]["edge_lengths"]["p50"]
    h10 = rep10["global"]["edge_lengths"]["p50"]
    r5 = rep["global"]["effective_resolution"]["quads_per_bbox_diagonal"]
    r10 = rep10["global"]["effective_resolution"]["quads_per_bbox_diagonal"]
    check("plane density: edge length halves", approx(h10, h5 / 2.0, 1e-9),
          "%r -> %r" % (h5, h10))
    check("plane density: resolution doubles", r10 > r5 and approx(r10, 2.0 * r5, 1e-6),
          "%r -> %r" % (r5, r10))

    # Optional planar target density diagnosis.
    rep_t = report_of(p, planar_target_quads=5, under_ratio=1.5, over_ratio=0.5)
    # bbox_diag=1.4142, target=5 -> h_target=0.2828; h=0.2 -> ratio 0.707 -> ok
    check("plane target: balanced at target 5",
          rep_t["regions"]["planar_core"]["sampling"]["ok_faces"] == 9,
          str(rep_t["regions"]["planar_core"]["sampling"]))
    rep_t2 = report_of(p, planar_target_quads=20, under_ratio=1.5, over_ratio=0.5)
    # h_target=0.0707; ratio=2.83 -> under
    check("plane target: under at target 20",
          rep_t2["regions"]["planar_core"]["sampling"]["under_sampled_faces"] == 9,
          str(rep_t2["regions"]["planar_core"]["sampling"]))
    rep_t3 = report_of(p, planar_target_quads=2, under_ratio=1.5, over_ratio=0.5)
    # h_target=0.707; ratio=0.283 -> over
    check("plane target: over at target 2",
          rep_t3["regions"]["planar_core"]["sampling"]["over_sampled_faces"] == 9,
          str(rep_t3["regions"]["planar_core"]["sampling"]))


def test_crease_block(tmp):
    p = os.path.join(tmp, "cube_n4.obj")
    nf = subdivided_cube_obj(p, 4)
    rep = report_of(p)
    check_identity("cube4", rep, nf)
    regs = rep["regions"]
    check("cube4: face count 96", nf == 96 and rep["input"]["faces"] == 96)
    check("cube4: no open boundary", rep["global"]["topology"]["open_boundary_edges"] == 0)
    check("cube4: all quads", rep["input"]["non_quads"] == 0)
    check("cube4: crease band 72", regs["crease_junction"]["face_count"] == 72,
          str(regs["crease_junction"]["face_count"]))
    check("cube4: planar core 24", regs["planar_core"]["face_count"] == 24,
          str(regs["planar_core"]["face_count"]))
    check("cube4: no curvature", regs["curvature"]["face_count"] == 0)
    check("cube4: 12 cube edges crease",
          rep["global"]["topology"]["crease_edges"] == 12 * 4,
          str(rep["global"]["topology"]))
    check("cube4: 8 junction vertices (corners)",
          rep["global"]["topology"]["junction_vertices"] == 8,
          str(rep["global"]["topology"]["junction_vertices"]))
    chains = regs["crease_junction"]["effective_resolution"]["feature_chains"]
    check("cube4: crease chain connected", chains["count"] == 1, str(chains))
    check("cube4: crease chain quads 48", approx(chains["quads_p50"], 48.0), str(chains))
    check("cube4: crease total area ratio = 72/96",
          approx(regs["crease_junction"]["area_ratio"], 72.0 / 96.0),
          str(regs["crease_junction"]["area_ratio"]))
    check("cube4: face area 1/16",
          approx(regs["planar_core"]["face_areas"]["p50"], 1.0 / 16.0))

    # Density injection: finer subdivided cube keeps region fractions stable.
    p6 = os.path.join(tmp, "cube_n6.obj")
    nf6 = subdivided_cube_obj(p6, 6)
    rep6 = report_of(p6)
    check_identity("cube6", rep6, nf6)
    regs6 = rep6["regions"]
    check("cube6: crease band 120", regs6["crease_junction"]["face_count"] == 120,
          str(regs6["crease_junction"]["face_count"]))
    check("cube6: planar core 96", regs6["planar_core"]["face_count"] == 96,
          str(regs6["planar_core"]["face_count"]))
    check("cube6: edge halves",
          approx(rep6["global"]["edge_lengths"]["p50"],
                 rep["global"]["edge_lengths"]["p50"] / 1.5, 1e-9))
    check("cube6: bbox resolution increases",
          rep6["regions"]["planar_core"]["effective_resolution"]["quads_per_bbox_diagonal"] >
          regs["planar_core"]["effective_resolution"]["quads_per_bbox_diagonal"])
    check("cube6: crease chain quads 72",
          approx(regs6["crease_junction"]["effective_resolution"]["feature_chains"]["quads_p50"],
                 72.0))
    check("cube6: crease area ratio stable",
          approx(regs6["crease_junction"]["area_ratio"], 120.0 / 216.0))

    # --no-junction keeps the same partition here (corner faces already crease-adjacent).
    rep_nj = report_of(p, use_junction=False)
    check("cube4 no-junction: partition unchanged",
          rep_nj["global"]["regions"]["face_counts"] == rep["global"]["regions"]["face_counts"])


def _cylinder_case(tmp, n_seg, rows, name):
    p = os.path.join(tmp, name + ".obj")
    nf = cylinder_obj(p, n_seg, rows)
    rep = report_of(p, curvature_deg=2.0, crease_deg=40.0,
                    curv_angle_deg=7.5, under_ratio=1.5, over_ratio=0.5)
    check_identity(name, rep, nf)
    return rep, nf


def test_cylinder_monotonic(tmp):
    cases = [(24, 6, "cyl24"), (48, 12, "cyl48"), (96, 24, "cyl96")]
    reps = []
    for n_seg, rows, name in cases:
        rep, nf = _cylinder_case(tmp, n_seg, rows, name)
        reps.append(rep)
        regs = rep["regions"]
        check("%s: face count %d" % (name, nf), rep["input"]["faces"] == nf)
        check("%s: boundary band = 2*N" % name,
              regs["open_boundary"]["face_count"] == 2 * n_seg,
              str(regs["open_boundary"]["face_count"]))
        check("%s: curvature = N*(rows-2)" % name,
              regs["curvature"]["face_count"] == n_seg * (rows - 2),
              str(regs["curvature"]["face_count"]))
        check("%s: no crease (open boundary wins)" % name,
              regs["crease_junction"]["face_count"] == 0,
              str(regs["crease_junction"]["face_count"]))
        R = regs["curvature"]["curvature_radius"]["p50"]
        # 离散弦估计略小于真实半径，随 N 增大收敛到 1。
        check("%s: radius ~ 1 (within 2%%)" % name,
              R is not None and abs(R - 1.0) < 0.02, str(R))
        check("%s: boundary chain count 2" % name,
              regs["open_boundary"]["effective_resolution"]["feature_chains"]["count"] == 2)
        check("%s: boundary chain quads = N" % name,
              approx(regs["open_boundary"]["effective_resolution"]["feature_chains"]["quads_p50"],
                     float(n_seg)))

    qpr = [r["regions"]["curvature"]["effective_resolution"]["quads_per_curvature_radius_p50"]
           for r in reps]
    theta = [r["regions"]["curvature"]["effective_resolution"]["curvature_angle_deg_per_quad_p50"]
             for r in reps]
    h = [r["global"]["edge_lengths"]["p50"] for r in reps]
    check("cyl: edge length strictly decreases", h[0] > h[1] > h[2], str(h))
    check("cyl: quads per radius strictly increases", qpr[0] < qpr[1] < qpr[2], str(qpr))
    check("cyl: angle per quad strictly decreases", theta[0] > theta[1] > theta[2], str(theta))

    # Density injection monotonicity on sampling verdict: under -> balanced -> over.
    v = [r["regions"]["curvature"]["sampling"]["verdict"] for r in reps]
    check("cyl sampling: verdict under -> balanced -> over",
          v == ["under_sampled", "balanced", "over_sampled"], str(v))
    u = [r["regions"]["curvature"]["sampling"]["under_sampled_faces"] for r in reps]
    o = [r["regions"]["curvature"]["sampling"]["over_sampled_faces"] for r in reps]
    check("cyl sampling: under faces vanish with density", u[0] > 0 and u[1] == 0 and u[2] == 0,
          str(u))
    check("cyl sampling: over faces appear with density", o[0] == 0 and o[1] == 0 and o[2] > 0,
          str(o))
    check("cyl sampling: boundary band not_applicable",
          reps[0]["regions"]["open_boundary"]["sampling"]["verdict"] == "not_applicable")

    # Curvature threshold injection: raising curvature-deg above dihedral reclassifies as planar.
    p24 = os.path.join(tmp, "cyl24.obj")
    rep_hi = report_of(p24, curvature_deg=20.0, crease_deg=40.0)
    # dihedral at N=24 is 15 deg < 20 -> no curvature edges; interior faces become planar core.
    check("cyl24 threshold: curvature_deg 20 -> no curvature",
          rep_hi["regions"]["curvature"]["face_count"] == 0,
          str(rep_hi["regions"]["curvature"]["face_count"]))
    check("cyl24 threshold: faces move to planar core",
          rep_hi["regions"]["planar_core"]["face_count"] == 24 * 4,
          str(rep_hi["regions"]["planar_core"]["face_count"]))


def test_sphere(tmp):
    p = os.path.join(tmp, "sphere.obj")
    nf = subdivided_cube_obj(p, 6, project_sphere=True)
    rep = report_of(p, curvature_deg=1.0, crease_deg=40.0)
    check_identity("sphere", rep, nf)
    regs = rep["regions"]
    check("sphere: all quads", rep["input"]["non_quads"] == 0)
    check("sphere: closed (no boundary edges)",
          rep["global"]["topology"]["open_boundary_edges"] == 0)
    check("sphere: no open boundary band",
          regs["open_boundary"]["face_count"] == 0)
    # 无折痕边；立方体 8 个角点 valence=3（!=4）→ 每个角 3 个面进入 junction 带。
    check("sphere: no crease edges",
          rep["global"]["topology"]["crease_or_nonmanifold_edges"] == 0,
          str(rep["global"]["topology"]))
    check("sphere: 8 junction vertices",
          rep["global"]["topology"]["junction_vertices"] == 8,
          str(rep["global"]["topology"]["junction_vertices"]))
    check("sphere: junction band 24 faces",
          regs["crease_junction"]["face_count"] == 24,
          str(regs["crease_junction"]["face_count"]))
    check("sphere: curvature dominates",
          regs["curvature"]["face_ratio"] is not None and
          regs["curvature"]["face_ratio"] > 0.85,
          str(regs["curvature"]["face_ratio"]))
    rep_nj = report_of(p, curvature_deg=1.0, crease_deg=40.0, use_junction=False)
    check("sphere no-junction: crease band empty",
          rep_nj["regions"]["crease_junction"]["face_count"] == 0,
          str(rep_nj["regions"]["crease_junction"]["face_count"]))
    check("sphere no-junction: all faces curvature",
          rep_nj["regions"]["curvature"]["face_count"] == nf)
    area = rep["global"]["total_area"]
    check("sphere: area ~ 4*pi within 3%%", abs(area - 4.0 * np.pi) < 0.03 * 4.0 * np.pi,
          str(area))
    R = regs["curvature"]["curvature_radius"]["p50"]
    check("sphere: curvature radius p50 within 15%% of 1",
          R is not None and abs(R - 1.0) < 0.15, str(R))

    # Density injection: finer sphere increases quads per radius.
    p2 = os.path.join(tmp, "sphere_fine.obj")
    nf2 = subdivided_cube_obj(p2, 12, project_sphere=True)
    rep2 = report_of(p2, curvature_deg=1.0, crease_deg=40.0)
    check_identity("sphere-fine", rep2, nf2)
    q1 = rep["regions"]["curvature"]["effective_resolution"]["quads_per_curvature_radius_p50"]
    q2 = rep2["regions"]["curvature"]["effective_resolution"]["quads_per_curvature_radius_p50"]
    check("sphere: refinement increases quads per radius", q1 < q2, "%r -> %r" % (q1, q2))
    check("sphere: refinement doubles resolution roughly",
          q2 > 1.5 * q1, "%r -> %r" % (q1, q2))


def test_nonquad_and_cli(tmp):
    p = os.path.join(tmp, "mixed.obj")
    verts = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0),
             (0.5, 0.5, 0.0), (2, 0, 0), (2, 1, 0)]
    faces = [[1, 2, 5], [1, 5, 4], [2, 3, 5], [4, 5, 3], [2, 6, 7, 3]]
    write_obj(p, verts, faces)
    rep = report_of(p)
    check("mixed: non-quads counted", rep["input"]["non_quads"] == 4,
          str(rep["input"]))
    check_identity("mixed", rep, 5)

    plane = os.path.join(tmp, "cli_plane.obj")
    plane_obj(plane, 4)
    script = os.path.join(HERE, "face_budget.py")
    out = os.path.join(tmp, "out", "budget.json")
    cmd = [sys.executable, script, plane, "--json", out, "--crease-deg", "40",
           "--curvature-deg", "10", "--boundary-rings", "1", "--quiet"]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    check("cli: rc 0", proc.returncode == 0, proc.stderr)
    check("cli: json file exists", os.path.isfile(out), out)
    check("cli: quiet stdout empty", proc.stdout.strip() == "", proc.stdout[:80])
    if os.path.isfile(out):
        with open(out, "r", encoding="utf-8") as fh:
            d = json.load(fh)
        check("cli: tool name", d.get("tool") == "face_budget")
        check("cli: faces", d.get("input", {}).get("faces") == 16)
        check("cli: parameters recorded",
              approx(d.get("parameters", {}).get("crease_deg"), 40.0))
        check("cli: region keys", set(d.get("regions", {}).keys()) == set(fb.REGIONS))

    proc2 = subprocess.run([sys.executable, script, plane, "--quiet"],
                           capture_output=True, text=True)
    check("cli: stdout JSON when no --json", proc2.returncode == 0 and
          json.loads(proc2.stdout).get("tool") == "face_budget", proc2.stderr[:120])
    proc3 = subprocess.run([sys.executable, script, plane, "--curvature-deg", "50",
                            "--crease-deg", "40", "--quiet"],
                           capture_output=True, text=True)
    check("cli: invalid thresholds return 2", proc3.returncode == 2, str(proc3.returncode))
    proc4 = subprocess.run([sys.executable, script, os.path.join(tmp, "nope.obj"),
                            "--quiet"], capture_output=True, text=True)
    check("cli: missing file returns 2", proc4.returncode == 2, str(proc4.returncode))


def main():
    tmpdir = tempfile.mkdtemp(prefix="face_budget_test_")
    tests = [test_plane_identity, test_crease_block, test_cylinder_monotonic,
             test_sphere, test_nonquad_and_cli]
    for t in tests:
        try:
            t(tmpdir)
        except Exception as exc:  # noqa: BLE001
            check(t.__name__, False, "exception: %r" % (exc,))
    print("")
    print("passed %d / %d" % (len(_PASSED), len(_PASSED) + len(_FAILED)))
    if _FAILED:
        print("failed: %s" % ", ".join(_FAILED))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
