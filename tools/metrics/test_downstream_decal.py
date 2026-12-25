#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""downstream_decal 自检（纯标准库 + numpy，无 pytest 依赖）。

运行（仓库根目录）::

    python tools/metrics/test_downstream_decal.py

覆盖：最近点/解析基元已知答案、理想网格恒等（平面/圆柱/折痕）、平移已知答案、
折痕共享脊顶点的法线锥行为、注入波纹/扭曲/抖动的误差单调增加、夹具确定性、
CLI evaluate/fixture 的 JSON 输出与确定性、OBJ 写出/回读一致性、错误退出码。
"""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
import tempfile
import traceback

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import downstream_decal as dd  # noqa: E402

SCRIPT = os.path.join(HERE, "downstream_decal.py")

_PASSED = []
_FAILED = []


def check(name, cond, detail=""):
    if cond:
        _PASSED.append(name)
        print("PASS  %s" % name)
    else:
        _FAILED.append(name)
        print("FAIL  %s  %s" % (name, detail))


def approx(a, b, tol=1e-9):
    if a is None or b is None:
        return False
    return abs(float(a) - float(b)) <= tol


def fmt(x):
    try:
        return "%.12g" % float(x)
    except (TypeError, ValueError):
        return str(x)


def make_report(kind, resolution=24, **fixture_kw):
    prim = dd.build_primitive(kind)
    mesh = dd.build_fixture_mesh(prim, resolution=resolution, **fixture_kw)
    return prim, mesh, dd.evaluate_mesh(prim, mesh, {"kind": "fixture", "parameters": {}})


def run_cli(args):
    return subprocess.run(
        [sys.executable, SCRIPT] + list(args),
        cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace",
    )


# ---------------------------------------------------------------------------


def test_closest_and_primitives():
    # one-triangle mesh with known nearest points
    m = dd.mesh_from_polygons([(0, 0, 0), (1, 0, 0), (0, 1, 0)], [[0, 1, 2]])
    q = dd.MeshQuery(m)
    hit = q.query([0.2, 0.3, 1.0])
    check("closest: interior projection", np.allclose(hit.q, [0.2, 0.3, 0.0], atol=1e-12),
          str(hit.q))
    check("closest: interior distance", approx(hit.distance, 1.0, 1e-12), fmt(hit.distance))
    check("closest: smooth normal", np.allclose(hit.smooth_normal, [0, 0, 1], atol=1e-12),
          str(hit.smooth_normal))
    check("closest: barycentric sums to 1", approx(float(hit.bary.sum()), 1.0, 1e-12),
          str(hit.bary))
    hit = q.query([2.0, 0.0, 0.0])
    check("closest: vertex region", np.allclose(hit.q, [1.0, 0.0, 0.0], atol=1e-12) and approx(hit.distance, 1.0, 1e-12),
          "%s %s" % (hit.q, hit.distance))
    hit = q.query([0.5, 0.5, 0.0])
    check("closest: hypotenuse edge", np.allclose(hit.q, [0.5, 0.5, 0.0], atol=1e-12) and approx(hit.distance, 0.0, 1e-12),
          "%s %s" % (hit.q, hit.distance))
    hit = q.query([-1.0, -1.0, 0.0])
    check("closest: outside corner", np.allclose(hit.q, [0.0, 0.0, 0.0], atol=1e-12) and approx(hit.distance, math.sqrt(2.0), 1e-12),
          "%s %s" % (hit.q, hit.distance))
    # an unreferenced vertex must not poison exact AABB pruning
    m2 = dd.mesh_from_polygons([(0, 0, 0), (1, 0, 0), (0, 1, 0), (0.2, 0.3, 1.0)], [[0, 1, 2]])
    q2 = dd.MeshQuery(m2)
    hit2 = q2.query([0.2, 0.3, 1.0])
    check("closest: unreferenced vertex ignored by pruning",
          np.allclose(hit2.q, [0.2, 0.3, 0.0], atol=1e-12) and approx(hit2.distance, 1.0, 1e-12),
          "%s %s" % (hit2.q, hit2.distance))

    # plane
    prim = dd.build_primitive("plane", plane_width=2.0, plane_height=2.0)
    ch = prim.charts[0]
    check("plane: point(0,0)", np.allclose(ch.point(0.0, 0.0), [-1.0, -1.0, 0.0], atol=1e-12))
    eu, ev, n = ch.frame(0.5, 0.5)
    check("plane: frame", np.allclose(eu, [1, 0, 0]) and np.allclose(ev, [0, 1, 0]) and np.allclose(n, [0, 0, 1]))
    qp, npn, d2p = ch.closest([[5.0, 5.0, 2.0]])
    check("plane: closest clamps rectangle and keeps normal",
          np.allclose(qp, [[1.0, 1.0, 0.0]], atol=1e-12) and np.allclose(npn, [[0, 0, 1]]) and
          approx(math.sqrt(d2p[0]), math.sqrt(4.0 + 16.0 + 16.0), 1e-12), str(qp))
    check("plane: scale_length", approx(prim.scale_length, math.sqrt(8.0), 1e-12), fmt(prim.scale_length))

    # cylinder
    prim = dd.build_primitive("cylinder", radius=1.0, arc_deg=180.0, cylinder_height=2.0)
    ch = prim.charts[0]
    P = ch.point(0.5 * ch.u_span, 1.0)
    check("cylinder: mid-arc point", np.allclose(P, [1.0, 0.0, 0.0], atol=1e-12), str(P))
    eu, ev, n = ch.frame(0.5 * ch.u_span, 1.0)
    check("cylinder: mid-arc frame", np.allclose(eu, [0, 1, 0]) and np.allclose(ev, [0, 0, 1]) and np.allclose(n, [1, 0, 0]),
          "%s %s %s" % (eu, ev, n))
    qp, npn, d2p = ch.closest([[2.0, 0.0, 0.5]])
    check("cylinder: radial closest point", np.allclose(qp, [[1.0, 0.0, 0.5]], atol=1e-12) and
          np.allclose(npn, [[1, 0, 0]]) and approx(math.sqrt(d2p[0]), 1.0, 1e-12), str(qp))
    qp, npn, d2p = ch.closest([[-1.0, 0.0, 0.0]])
    check("cylinder: arc clamp to rim", np.allclose(qp, [[0.0, 1.0, 0.0]], atol=1e-12) and
          np.allclose(npn, [[0, 1, 0]]), str(qp))

    # crease (90 deg dihedral -> 45 deg wing slope)
    prim = dd.build_primitive("crease", crease_width=1.5, crease_length=2.0, crease_angle_deg=90.0)
    c, s = math.cos(math.radians(45)), math.sin(math.radians(45))
    right, left = prim.charts
    P = right.point(0.5, 1.0)
    check("crease: right wing point", np.allclose(P, [0.5 * c, 0.0, -0.5 * c], atol=1e-12), str(P))
    check("crease: wing normals", np.allclose(right.frame(0.0, 0.0)[2], [s, 0, c]) and
          np.allclose(left.frame(0.0, 0.0)[2], [-s, 0, c]))
    ang = prim.normal_error_deg([[0.0, 0.0, 0.0]], [[s, 0, c]])
    check("crease: ridge accepts right normal", approx(float(ang[0]), 0.0, 1e-9), fmt(ang[0]))
    ang = prim.normal_error_deg([[0.0, 0.0, 0.0]], [[-s, 0, c]])
    check("crease: ridge accepts left normal", approx(float(ang[0]), 0.0, 1e-9), fmt(ang[0]))
    ang = prim.normal_error_deg([[0.0, 0.0, 0.0]], [[0.0, 0.0, 1.0]])
    check("crease: smooth ridge normal reports half-angle", approx(float(ang[0]), 45.0, 1e-6), fmt(ang[0]))
    ang = prim.normal_error_deg([P], [[-s, 0, c]])
    check("crease: off-ridge only accepts nearest wing", approx(float(ang[0]), 90.0, 1e-6), fmt(ang[0]))


def test_ideal_identity():
    # plane: everything exactly zero
    prim, mesh, rep = make_report("plane", resolution=24)
    s = rep["summary"]
    for key in ("decal_displacement_rms_rel", "decal_tangential_rotation_rms_deg",
                "decal_scale_max_dev_rms", "decal_normal_drift_rms_deg",
                "face_normal_rms_deg", "vertex_normal_rms_deg",
                "adjacent_normal_excess_rms_deg",
                "line_position_second_diff_rel_rms", "line_normal_second_diff_rel_rms"):
        check("ideal plane: %s == 0" % key, s[key] is not None and s[key] < 1e-9, fmt(s[key]))
    check("ideal plane: decal anchor count", rep["decal_drift"]["anchor_count"] == 25,
          str(rep["decal_drift"]["anchor_count"]))
    check("ideal plane: 2 quad charts? single chart", rep["primitive"]["charts"] == ["plane"],
          str(rep["primitive"]["charts"]))

    # cylinder: faceted chord mesh -> tiny discretization residual, exact normals
    prim, mesh, rep = make_report("cylinder", resolution=24)
    s = rep["summary"]
    check("ideal cylinder: decal displacement small", s["decal_displacement_rms_rel"] < 2e-3,
          fmt(s["decal_displacement_rms_rel"]))
    check("ideal cylinder: decal tangential small", s["decal_tangential_displacement_rms_rel"] < 1e-4,
          fmt(s["decal_tangential_displacement_rms_rel"]))
    check("ideal cylinder: decal rotation zero", s["decal_tangential_rotation_rms_deg"] < 1e-9,
          fmt(s["decal_tangential_rotation_rms_deg"]))
    check("ideal cylinder: decal scale small", s["decal_scale_max_dev_rms"] < 1e-2,
          fmt(s["decal_scale_max_dev_rms"]))
    check("ideal cylinder: decal normal drift small", s["decal_normal_drift_rms_deg"] < 0.02,
          fmt(s["decal_normal_drift_rms_deg"]))
    check("ideal cylinder: face normal deviation", s["face_normal_rms_deg"] < 1e-5,
          fmt(s["face_normal_rms_deg"]))
    check("ideal cylinder: interior vertex normals zero", s["vertex_normal_rms_deg"] < 1e-9 and
          s["vertex_normal_p95_deg"] < 1e-9,
          "%s %s" % (fmt(s["vertex_normal_rms_deg"]), fmt(s["vertex_normal_p95_deg"])))
    check("ideal cylinder: boundary one-sided normals reported separately",
          rep["normal_fluctuation"]["counts"]["boundary_vertices"] > 0 and
          rep["normal_fluctuation"]["vertex_normal_deviation_deg"]["rms"] > 0.1,
          str(rep["normal_fluctuation"]["counts"]))
    check("ideal cylinder: adjacent dihedral excess zero", s["adjacent_normal_excess_rms_deg"] < 1e-9,
          fmt(s["adjacent_normal_excess_rms_deg"]))
    check("ideal cylinder: line position faceting residual small", s["line_position_second_diff_rel_rms"] < 0.1,
          fmt(s["line_position_second_diff_rel_rms"]))
    check("ideal cylinder: line normal residual tiny", s["line_normal_second_diff_rel_rms"] < 0.02,
          fmt(s["line_normal_second_diff_rel_rms"]))
    lc = rep["normal_fluctuation"]["line_second_diff"]["by_chart"]["cylinder"]
    arc_d2 = lc["u"]["analytic_position_d2"]["rms"]
    check("ideal cylinder: u-lines are curved arcs (analytic D2 ~ 1/R)",
          arc_d2 is not None and 0.9 < arc_d2 <= 1.0 + 1e-9,
          fmt(arc_d2))
    check("ideal cylinder: v-lines are straight generatrices (analytic D2 == 0)",
          lc["v"]["analytic_position_d2"]["rms"] < 1e-12,
          fmt(lc["v"]["analytic_position_d2"]["rms"]))

    # crease: two flat wings, split ridge -> exact zeros
    prim, mesh, rep = make_report("crease", resolution=24)
    s = rep["summary"]
    for key in ("decal_displacement_rms_rel", "decal_tangential_rotation_rms_deg",
                "decal_normal_drift_rms_deg", "face_normal_rms_deg",
                "vertex_normal_rms_deg", "adjacent_normal_excess_rms_deg",
                "line_position_second_diff_rel_rms", "line_normal_second_diff_rel_rms"):
        check("ideal crease: %s ~ 0" % key, s[key] is not None and s[key] < 1e-9, fmt(s[key]))
    check("ideal crease: scale dev tiny", s["decal_scale_max_dev_rms"] < 1e-10,
          fmt(s["decal_scale_max_dev_rms"]))
    check("ideal crease: two wing charts", rep["primitive"]["charts"] == ["wing_right", "wing_left"],
          str(rep["primitive"]["charts"]))
    check("ideal crease: per-chart decal present",
          "by_chart" in rep["decal_drift"] and len(rep["decal_drift"]["by_chart"]) == 2)


def test_known_plane_offset():
    prim = dd.build_primitive("plane")
    mesh = dd.build_fixture_mesh(prim, resolution=16)
    mesh.verts[:, 2] += 0.125
    rep = dd.evaluate_mesh(prim, mesh, {"kind": "mesh", "file": "offset.obj"})
    dd_block = rep["decal_drift"]
    scale = prim.scale_length
    check("offset: signed normal displacement == h",
          approx(dd_block["displacement"]["normal_signed_mean"], 0.125, 1e-12),
          fmt(dd_block["displacement"]["normal_signed_mean"]))
    check("offset: total displacement rms == h",
          approx(dd_block["displacement"]["total"]["rms"], 0.125, 1e-12),
          fmt(dd_block["displacement"]["total"]["rms"]))
    check("offset: relative displacement == h / diag",
          approx(dd_block["displacement"]["total_rel"]["rms"], 0.125 / scale, 1e-12),
          "%s vs %s" % (fmt(dd_block["displacement"]["total_rel"]["rms"]), fmt(0.125 / scale)))
    check("offset: tangential displacement zero",
          dd_block["displacement"]["tangential"]["rms"] < 1e-12,
          fmt(dd_block["displacement"]["tangential"]["rms"]))
    check("offset: decal frame unchanged",
          approx(dd_block["tangential_rotation_deg"]["signed_mean"], 0.0, 1e-9) and
          dd_block["scale"]["max_dev"]["rms"] < 1e-9)
    check("offset: normals unchanged by parallel translation",
          rep["summary"]["face_normal_rms_deg"] < 1e-9 and
          rep["summary"]["vertex_normal_rms_deg"] < 1e-9 and
          rep["summary"]["decal_normal_drift_rms_deg"] < 1e-9)
    check("offset: line second differences unchanged",
          rep["summary"]["line_position_second_diff_rel_rms"] < 1e-9 and
          rep["summary"]["line_normal_second_diff_rel_rms"] < 1e-9)


def test_welded_crease_ridge():
    prim = dd.build_primitive("crease")
    m = dd.build_fixture_mesh(prim, resolution=16)
    key_to_new = {}
    remap = np.empty(m.n_verts, dtype=np.int64)
    new_verts = []
    for i, v in enumerate(m.verts):
        key = (round(float(v[0]), 9), round(float(v[1]), 9), round(float(v[2]), 9))
        if key not in key_to_new:
            key_to_new[key] = len(new_verts)
            new_verts.append(v)
        remap[i] = key_to_new[key]
    new_faces = []
    for f in range(m.n_faces):
        a, b = int(m.face_starts[f]), int(m.face_starts[f + 1])
        new_faces.append([int(remap[i]) for i in m.face_idx[a:b]])
    mw = dd.mesh_from_polygons(np.asarray(new_verts), new_faces)
    rep = dd.evaluate_mesh(prim, mw, {"kind": "mesh", "file": "welded.obj"})
    nf = rep["normal_fluctuation"]
    check("welded crease: face normals still exact",
          nf["face_normal_deviation_deg"]["rms"] < 1e-6, fmt(nf["face_normal_deviation_deg"]["rms"]))
    check("welded crease: adjacent dihedral excess still zero",
          nf["adjacent_normal"]["excess_deg"]["rms"] < 1e-6,
          fmt(nf["adjacent_normal"]["excess_deg"]["rms"]))
    check("welded crease: smooth shared ridge vertex normals report ~45 deg",
          approx(nf["vertex_normal_interior_deviation_deg"]["max"], 45.0, 1e-3),
          fmt(nf["vertex_normal_interior_deviation_deg"]["max"]))
    check("welded crease: decal surface remains zero",
          rep["summary"]["decal_displacement_rms_rel"] < 1e-9 and
          rep["summary"]["decal_normal_drift_rms_deg"] < 1e-9)


def _series(kind, resolution=32, values=(), **fixture_kw):
    prim = dd.build_primitive(kind)
    out = []
    for v in values:
        kw = dict(fixture_kw)
        kw.update(v)
        mesh = dd.build_fixture_mesh(prim, resolution=resolution, **kw)
        rep = dd.evaluate_mesh(prim, mesh, {"kind": "fixture", "parameters": {}})
        out.append(rep["summary"])
    return out


def _check_strictly_increasing(label, rows, keys):
    for key in keys:
        vals = [r[key] for r in rows]
        ok = all(v is not None and math.isfinite(float(v)) for v in vals)
        for i in range(1, len(vals)):
            if vals[i] is None or vals[i - 1] is None or not (vals[i] > vals[i - 1]):
                ok = False
                break
        check("%s: %s strictly increases" % (label, key), ok, " -> ".join(fmt(v) for v in vals))


def test_monotonic_ripple():
    keys_plane = [
        "decal_displacement_rms_rel", "decal_tangential_rotation_rms_deg",
        "decal_scale_max_dev_rms", "decal_normal_drift_rms_deg",
        "face_normal_rms_deg", "face_normal_p95_deg",
        "vertex_normal_rms_deg", "vertex_normal_p95_deg",
        "adjacent_normal_excess_rms_deg", "adjacent_normal_excess_p95_deg",
        "line_position_second_diff_rel_rms", "line_normal_second_diff_rel_rms",
    ]
    plane_rows = _series("plane", 32, [{"ripple": a} for a in (0.01, 0.02, 0.04)])
    _check_strictly_increasing("ripple plane", plane_rows, keys_plane)

    keys_common = [
        "decal_displacement_rms_rel", "decal_tangential_rotation_rms_deg",
        "decal_scale_max_dev_rms", "decal_normal_drift_rms_deg",
        "face_normal_rms_deg", "vertex_normal_rms_deg",
        "adjacent_normal_excess_rms_deg",
        "line_position_second_diff_rel_rms", "line_normal_second_diff_rel_rms",
    ]
    rows = _series("cylinder", 32, [{"ripple": a} for a in (0.01, 0.02, 0.04)])
    _check_strictly_increasing("ripple cylinder", rows, keys_common)

    rows = _series("crease", 32, [{"ripple": a} for a in (0.01, 0.02, 0.04)])
    _check_strictly_increasing("ripple crease", rows, keys_common)

    # ripple must be above the ideal floor and not just noise
    ideal = _series("plane", 32, [{"ripple": 0.0}])[0]
    check("ripple plane: perturbed metrics above ideal",
          plane_rows[-1]["face_normal_rms_deg"] > 1.0 and ideal["face_normal_rms_deg"] == 0.0)


def test_monotonic_twist():
    keys = [
        "decal_displacement_rms_rel", "decal_tangential_rotation_rms_deg",
        "decal_scale_max_dev_rms", "decal_normal_drift_rms_deg",
        "face_normal_rms_deg", "vertex_normal_rms_deg",
        "adjacent_normal_excess_rms_deg",
        "line_position_second_diff_rel_rms", "line_normal_second_diff_rel_rms",
    ]
    rows = _series("plane", 32, [{"twist": t} for t in (0.1, 0.2, 0.4)])
    _check_strictly_increasing("twist plane", rows, keys)


def test_monotonic_jitter():
    keys = [
        "decal_displacement_rms_rel", "decal_tangential_rotation_rms_deg",
        "decal_scale_max_dev_rms", "decal_normal_drift_rms_deg",
        "face_normal_rms_deg", "vertex_normal_rms_deg",
        "adjacent_normal_excess_rms_deg",
        "line_position_second_diff_rel_rms", "line_normal_second_diff_rel_rms",
    ]
    rows = _series("plane", 32, [{"jitter": j, "seed": 0} for j in (0.0025, 0.005, 0.01, 0.02)])
    _check_strictly_increasing("jitter plane", rows, keys)

    prim = dd.build_primitive("plane")
    a = dd.build_fixture_mesh(prim, resolution=16, jitter=0.01, seed=7)
    b = dd.build_fixture_mesh(prim, resolution=16, jitter=0.01, seed=7)
    c = dd.build_fixture_mesh(prim, resolution=16, jitter=0.01, seed=8)
    check("jitter: same seed bit-identical",
          np.array_equal(a.verts, b.verts) and np.array_equal(a.face_idx, b.face_idx))
    check("jitter: different seed differs", not np.array_equal(a.verts, c.verts))
    d = dd.build_fixture_mesh(prim, resolution=16, jitter=0.0, seed=0)
    e = dd.build_fixture_mesh(prim, resolution=16, jitter=0.0, seed=9)
    check("jitter: zero amplitude ignores seed", np.array_equal(d.verts, e.verts))


def test_report_schema_and_determinism():
    prim = dd.build_primitive("plane")
    mesh = dd.build_fixture_mesh(prim, resolution=16, ripple=0.01, twist=0.05, jitter=0.002, seed=3)
    src = {"kind": "fixture", "parameters": {"resolution": 16}}
    r1 = dd.evaluate_mesh(prim, mesh, src, details=True)
    r2 = dd.evaluate_mesh(prim, mesh, src, details=True)
    t1 = json.dumps(r1, sort_keys=True, allow_nan=False)
    t2 = json.dumps(r2, sort_keys=True, allow_nan=False)
    check("determinism: in-process JSON identical", t1 == t2)
    for key in ("tool", "version", "input", "primitive", "mesh", "decal_drift",
                "normal_fluctuation", "summary", "definitions", "limitations"):
        check("schema: top-level key %s" % key, key in r1)
    check("schema: tool/version", r1["tool"] == "downstream_decal" and r1["version"] == 1)
    check("schema: details anchors", len(r1["decal_drift"]["anchors"]) == 25 and
          all("tangent_rotation_deg" in row for row in r1["decal_drift"]["anchors"]))
    nf = r1["normal_fluctuation"]
    check("schema: normal blocks",
          "face_normal_deviation_deg" in nf and "vertex_normal_deviation_deg" in nf and
          "vertex_normal_interior_deviation_deg" in nf and "adjacent_normal" in nf and
          "line_second_diff" in nf)
    check("schema: line summary directions",
          set(nf["line_second_diff"]["summary"].keys()) == {"u", "v", "all"})
    # all summary entries are finite floats or None
    ok = True
    for k, v in r1["summary"].items():
        if v is not None and not (isinstance(v, float) and math.isfinite(v)):
            ok = False
    check("schema: summary values finite", ok)
    # details should not change summary values
    r3 = dd.evaluate_mesh(prim, mesh, src, details=False)
    check("schema: details does not change metrics", r3["summary"] == r1["summary"])


def test_cli_and_roundtrip(tmp):
    # fixture CLI twice -> byte-identical deterministic JSON
    p1 = os.path.join(tmp, "det1.json")
    p2 = os.path.join(tmp, "det2.json")
    args = ["fixture", "--primitive", "plane", "--resolution", "16",
            "--ripple", "0.02", "--twist", "0.1", "--jitter", "0.005", "--seed", "5",
            "--quiet"]
    r1 = run_cli(args + ["--json", p1])
    r2 = run_cli(args + ["--json", p2])
    check("cli: fixture run1 exit 0", r1.returncode == 0, r1.stderr)
    check("cli: fixture run2 exit 0", r2.returncode == 0, r2.stderr)
    with open(p1, "rb") as fh:
        b1 = fh.read()
    with open(p2, "rb") as fh:
        b2 = fh.read()
    check("cli: repeated fixture JSON byte-identical", b1 == b2)
    rep = json.loads(b1.decode("utf-8"))
    check("cli: JSON tool/kind", rep["tool"] == "downstream_decal" and rep["input"]["kind"] == "fixture")
    check("cli: quiet suppresses stdout", r1.stdout.strip() == "", repr(r1.stdout[:80]))

    # --json - prints pure JSON to stdout
    r = run_cli(["fixture", "--primitive", "plane", "--resolution", "12", "--json", "-", "--quiet"])
    check("cli: --json - exit 0", r.returncode == 0, r.stderr)
    try:
        rep_stdout = json.loads(r.stdout)
        ok = rep_stdout["tool"] == "downstream_decal"
    except Exception as exc:  # noqa: BLE001
        ok = False
        rep_stdout = None
    check("cli: --json - pure JSON stdout", ok)

    # fixture -> write OBJ -> evaluate CLI gives same metrics
    for kind in ("plane", "cylinder", "crease"):
        obj = os.path.join(tmp, "%s.obj" % kind)
        fx = os.path.join(tmp, "%s_fx.json" % kind)
        ev = os.path.join(tmp, "%s_ev.json" % kind)
        base = ["--primitive", kind, "--resolution", "16",
                "--ripple", "0.01", "--twist", "0.05", "--jitter", "0.002", "--seed", "2"]
        rf = run_cli(["fixture"] + base + ["--write-obj", obj, "--json", fx, "--quiet"])
        re_ = run_cli(["evaluate", "--primitive", kind, "--mesh", obj, "--json", ev, "--quiet"])
        check("cli: %s fixture+write exit 0" % kind, rf.returncode == 0, rf.stderr)
        check("cli: %s evaluate exit 0" % kind, re_.returncode == 0, re_.stderr)
        a = json.load(open(fx, encoding="utf-8"))
        b = json.load(open(ev, encoding="utf-8"))
        same = True
        for k, va in a["summary"].items():
            vb = b["summary"].get(k)
            if va is None or vb is None:
                if va is not vb:
                    same = False
                    break
            elif not approx(va, vb, 1e-9):
                same = False
                break
        check("cli: %s OBJ roundtrip summary matches" % kind, same)
        check("cli: %s OBJ mesh counts match" % kind,
              a["mesh"]["vertices"] == b["mesh"]["vertices"] and
              a["mesh"]["faces"] == b["mesh"]["faces"])
        check("cli: %s evaluate input kind" % kind, b["input"]["kind"] == "mesh" and
              b["input"]["file"] == os.path.basename(obj))

    # evaluate CLI determinism
    obj = os.path.join(tmp, "plane.obj")
    e1 = os.path.join(tmp, "ev1.json")
    e2 = os.path.join(tmp, "ev2.json")
    r1 = run_cli(["evaluate", "--primitive", "plane", "--mesh", obj, "--json", e1, "--quiet"])
    r2 = run_cli(["evaluate", "--primitive", "plane", "--mesh", obj, "--json", e2, "--quiet"])
    with open(e1, "rb") as fh:
        eb1 = fh.read()
    with open(e2, "rb") as fh:
        eb2 = fh.read()
    check("cli: repeated evaluate exit 0 + byte-identical",
          r1.returncode == 0 and r2.returncode == 0 and eb1 == eb2, r1.stderr + r2.stderr)

    # error paths
    r = run_cli(["evaluate", "--primitive", "plane", "--mesh", os.path.join(tmp, "missing.obj")])
    check("cli: missing mesh exit 2", r.returncode == 2 and r.stderr.strip() != "", r.stderr)
    r = run_cli(["fixture", "--primitive", "cylinder", "--radius", "-1", "--quiet"])
    check("cli: invalid radius exit 2", r.returncode == 2 and r.stderr.strip() != "", r.stderr)
    r = run_cli(["fixture", "--primitive", "crease", "--crease-angle-deg", "180", "--quiet"])
    check("cli: invalid crease angle exit 2", r.returncode == 2, r.stderr)
    empty = os.path.join(tmp, "empty.obj")
    with open(empty, "w", encoding="utf-8") as fh:
        fh.write("# empty\n")
    r = run_cli(["evaluate", "--primitive", "plane", "--mesh", empty, "--quiet"])
    check("cli: empty mesh exit 2", r.returncode == 2, r.stderr)
    r = run_cli(["evaluate", "--primitive", "plane", "--mesh", obj, "--line-samples", "4"])
    check("cli: invalid line-sample option exit 2", r.returncode == 2, r.stderr)
    r = run_cli([])
    check("cli: no subcommand exit 2", r.returncode == 2, r.stderr)
    # text summary mode (no --json, no --quiet) still exits 0
    r = run_cli(["fixture", "--primitive", "plane", "--resolution", "10"])
    check("cli: text summary exit 0", r.returncode == 0 and "decal drift" in r.stdout, r.stderr)



def _write_edge_band_plane(path, *, u_start=0.0, lift=False, shear=False):
    cols, rows = 41, 11
    u, v = np.meshgrid(np.linspace(u_start, 1.0, cols), np.linspace(0.0, 1.0, rows))
    x, y = 2.0 * u - 1.0, 2.0 * v - 1.0
    if shear:
        x += 0.08 * np.sin(np.pi * u) * np.sin(2.0 * np.pi * v)
    z = np.where(u < 0.12, 0.022 * np.sin(np.pi * u / 0.12) ** 2, 0.0) if lift else np.zeros_like(u)
    verts = np.stack((x, y, z), axis=-1).reshape(-1, 3)
    faces = [(i, i + 1, i + cols + 1, i + cols)
             for i in range(cols * (rows - 1)) if i % cols < cols - 1]
    dd.write_obj(path, dd.mesh_from_polygons(verts, faces))


def test_edge_band_cli(tmp):
    def run(name, **shape):
        obj = os.path.join(tmp, name + ".obj")
        _write_edge_band_plane(obj, **shape)
        args = ["evaluate", "--primitive", "plane", "--mesh", obj, "--json", "-"]
        result = run_cli(args + ["--edge-band-max-distance-rel", "0.012"])
        check("edge bands: evaluate " + name, result.returncode == 0, result.stderr)
        return args, result.stdout, json.loads(result.stdout)

    _, _, flat = run("flat")
    _, _, shear = run("shear", shear=True)
    args, lifted_json, lifted = run("lift", lift=True)
    _, _, partial = run("partial", u_start=0.075)
    _, _, missing = run("missing", u_start=0.125)
    check("edge bands: analytic chart provenance",
          lifted["decal_edge_bands"]["basis"] == "analytic_chart_rectangle")

    def bands(report):
        return {row["edge"]: row for row in report["decal_edge_bands"]["bands"]}

    expected_edges = {"u_min", "u_max", "v_min", "v_max"}
    check("edge bands: four disjoint sampled strips", set(bands(flat)) == expected_edges)
    for name, report in (("flat", flat), ("shear", shear)):
        check("edge bands: " + name + " is fully matched with zero normal drift",
              all(b["sample_count"] == b["matched_count"] == 36 and b["matched_fraction"] == 1.0
                  and b["matched_normal_drift_deg"]["rms"] < 1e-9 for b in bands(report).values()))

    check("edge bands: legacy centre misses edge-only lift",
          lifted["summary"]["decal_normal_drift_rms_deg"] < 1e-9)
    check("edge bands: lift detected only near u_min",
          bands(lifted)["u_min"]["matched_count"] == 36
          and bands(lifted)["u_min"]["matched_normal_drift_deg"]["rms"] > 1.0
          and all(bands(lifted)[e]["matched_normal_drift_deg"]["rms"] < 1e-9
                  for e in expected_edges - {"u_min"}))
    check("edge bands: half missing despite nearest hits for every sample",
          bands(partial)["u_min"]["matched_count"] == 18
          and bands(partial)["u_min"]["matched_fraction"] == 0.5
          and bands(partial)["u_min"]["nearest_distance_rel"]["count"] == 36
          and bands(partial)["u_min"]["matched_normal_drift_deg"]["count"] == 18)
    check("edge bands: unmatched band has no normal result (not zero)",
          bands(missing)["u_min"]["sample_count"] == 36
          and bands(missing)["u_min"]["matched_count"] == 0
          and bands(missing)["u_min"]["matched_fraction"] == 0.0
          and bands(missing)["u_min"]["matched_normal_drift_deg"]["rms"] is None
          and all(bands(missing)[e]["matched_count"] == 36 for e in expected_edges - {"u_min"}))

    repeat = run_cli(args + ["--edge-band-max-distance-rel", "0.012"])
    check("edge bands: repeated opt-in JSON byte-identical",
          repeat.returncode == 0 and repeat.stdout == lifted_json)
    legacy = run_cli(args)
    canonical = json.loads(lifted_json)
    canonical.pop("decal_edge_bands")
    canonical["parameters"].pop("edge_band_max_distance_rel")
    check("edge bands: opt-in leaves every legacy field unchanged",
          legacy.returncode == 0 and json.loads(legacy.stdout) == canonical)

    crease = run_cli(["fixture", "--primitive", "crease", "--resolution", "10",
                      "--edge-band-max-distance-rel", "0.012", "--json", "-"])
    edge_rows = json.loads(crease.stdout)["decal_edge_bands"]["bands"]
    check("edge bands: fixture emits distinct sides on both crease charts",
          crease.returncode == 0 and len(edge_rows) == 8
          and len({(r["chart"], r["edge"]) for r in edge_rows}) == 8)
    for invalid in ("0", "-1", "nan", "inf"):
        invalid_obj = os.path.join(tmp, "must-not-write.obj")
        rejected = run_cli(["fixture", "--primitive", "plane", "--write-obj", invalid_obj,
                            "--edge-band-max-distance-rel", invalid, "--json", "-"])
        check("edge bands: rejects invalid distance " + invalid,
              rejected.returncode == 2 and not json.loads(rejected.stdout)["ok"]
              and not os.path.exists(invalid_obj))



def main():
    tests = [
        ("closest_and_primitives", test_closest_and_primitives, False),
        ("ideal_identity", test_ideal_identity, False),
        ("known_plane_offset", test_known_plane_offset, False),
        ("welded_crease_ridge", test_welded_crease_ridge, False),
        ("monotonic_ripple", test_monotonic_ripple, False),
        ("monotonic_twist", test_monotonic_twist, False),
        ("monotonic_jitter", test_monotonic_jitter, False),
        ("report_schema_and_determinism", test_report_schema_and_determinism, False),
        ("cli_and_roundtrip", test_cli_and_roundtrip, True),
        ("edge_band_cli", test_edge_band_cli, True),
    ]
    with tempfile.TemporaryDirectory(prefix="downstream_decal_test_") as tmp:
        for name, fn, needs_tmp in tests:
            try:
                if needs_tmp:
                    fn(tmp)
                else:
                    fn()
            except Exception as exc:  # noqa: BLE001
                _FAILED.append(name)
                print("FAIL  %s  raised %s: %s" % (name, type(exc).__name__, exc))
                traceback.print_exc()
    print("passed %d / %d" % (len(_PASSED), len(_PASSED) + len(_FAILED)))
    return 1 if _FAILED else 0


if __name__ == "__main__":
    sys.exit(main())
