#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""downstream_deform 自检：合成夹具 + 临时 OBJ/.skin（numpy-only，无 pytest 依赖）。

运行（仓库根目录）:
    python tools/metrics/test_downstream_deform.py
"""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import downstream_deform as dd  # noqa: E402
import rigged_fixture as rf  # noqa: E402

SCRIPT = os.path.join(HERE, "downstream_deform.py")
REPO_ROOT = os.path.dirname(os.path.dirname(HERE))
_FAILED = []
_PASSED = []
_SKIPPED = []


def check(name, cond, detail=""):
    if cond:
        _PASSED.append(name)
        print("PASS  %s" % name)
    else:
        _FAILED.append(name)
        print("FAIL  %s  %s" % (name, detail))


def close(a, b, tol=1e-9):
    if a is None or b is None:
        return False
    return abs(float(a) - float(b)) <= tol


def strict_loads(text):
    def bad(x):
        raise ValueError("non-finite JSON token: %s" % x)
    return json.loads(text, parse_constant=bad)


def strict_finite(obj):
    if obj is None or isinstance(obj, (bool, str)):
        return True
    if isinstance(obj, (int, float)):
        return math.isfinite(float(obj))
    if isinstance(obj, list):
        return all(strict_finite(v) for v in obj)
    if isinstance(obj, dict):
        return all(strict_finite(v) for v in obj.values())
    return False


def run_cli(args):
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    p = subprocess.run([sys.executable, SCRIPT] + list(args),
                       capture_output=True, text=True, encoding="utf-8",
                       errors="replace", env=env)
    return p.returncode, p.stdout, p.stderr


def report(args):
    parser = dd.build_parser()
    return dd.build_report(parser.parse_args(list(args)))


def metric(reps, group, key):
    return [r["metrics"][group][key] for r in reps]


def strictly_inc(vals, name, eps=1e-12):
    ok = all(vals[i + 1] > vals[i] + eps for i in range(len(vals) - 1))
    check(name, ok, str(vals))
    return ok


def strictly_dec(vals, name, eps=1e-12):
    ok = all(vals[i + 1] < vals[i] - eps for i in range(len(vals) - 1))
    check(name, ok, str(vals))
    return ok


def write_skin(path, axes, weights, tol=0.0):
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("# test skin\n")
        for j, b in enumerate(axes):
            fh.write("b %d %.17g %.17g %.17g\n" % (int(j), float(b[0]), float(b[1]), float(b[2])))
        for v in range(weights.shape[0]):
            pairs = []
            for j in range(weights.shape[1]):
                w = float(weights[v, j])
                if w > tol:
                    pairs.append("%d %.17g" % (int(j), w))
            fh.write("w %d" % v + ((" " + " ".join(pairs)) if pairs else "") + "\n")


def export_fixture(tmp, name="beam", **kw):
    mesh = dd.fixture_beam(**kw)
    path = os.path.join(tmp, name + ".obj")
    dd.write_obj(path, mesh["verts"], mesh["sizes"], mesh["starts"], mesh["idx"])
    return path, mesh


def main():
    tmp = tempfile.mkdtemp(prefix="test_deform_")
    parser = dd.build_parser()

    # ------------------------------------------------------------------ #
    # 1. 合成夹具几何 / 闭合性
    # ------------------------------------------------------------------ #
    mesh = dd.fixture_beam(segments=16, length=4.0, half_width=0.25, closed=True)
    rep0 = report(["--mode", "twist", "--angle-deg", "0"])
    m0 = rep0["metrics"]
    info0 = rep0["mesh"]
    check("fixture closed mesh counts",
          info0["vertices"] == 68 and info0["faces"] == 66 and info0["quads"] == 66
          and info0["unique_edges"] == 132 and info0["closed"] is True
          and info0["boundary_edges"] == 0 and info0["nonmanifold_edges"] == 0,
          str(info0))
    check("fixture rest volume = 1.0", close(m0["volume"]["rest"], 1.0, 1e-12),
          str(m0["volume"]["rest"]))
    check("fixture rest area = 8.5", close(m0["area"]["rest"], 8.5, 1e-12),
          str(m0["area"]["rest"]))
    check("fixture rest planar quads warp = 0",
          close(m0["quad_distortion"]["warp_rest_p95_deg"], 0.0, 1e-12))
    check("direct signed volume consistent",
          close(abs(dd.signed_volume(mesh["verts"], mesh["sizes"], mesh["starts"],
                                     mesh["idx"])), 1.0, 1e-12))

    # ------------------------------------------------------------------ #
    # 2. 零姿态恒等（所有模式 + none；直接 LBS API 也逐位恒等）
    # ------------------------------------------------------------------ #
    for mode in ("twist", "bend", "joint"):
        rep = report(["--mode", mode, "--angle-deg", "0"])
        m = rep["metrics"]
        ident = (
            close(m["volume"]["ratio"], 1.0, 0.0)
            and close(m["volume"]["change_pct"], 0.0, 0.0)
            and close(m["area"]["ratio"], 1.0, 0.0)
            and close(m["edge_stretch"]["p95"], 1.0, 0.0)
            and close(m["edge_stretch"]["p95_abs_dev"], 0.0, 0.0)
            and close(m["edge_stretch"]["max_abs_dev"], 0.0, 0.0)
            and close(m["quad_distortion"]["distortion_p95_deg"], 0.0, 0.0)
            and close(m["joint_collapse"]["collapse"], 0.0, 0.0)
        )
        check("zero-pose identity (%s)" % mode, ident,
              json.dumps({"vol": m["volume"], "edge": m["edge_stretch"],
                          "quad": m["quad_distortion"], "joint": m["joint_collapse"]}))
        check("zero-pose blend region present (%s)" % mode,
              m["joint_collapse"]["applicable"] is True
              and m["joint_collapse"]["blend_vertices"] > 0
              and m["joint_collapse"]["blend_quads"] > 0)
    rep_none = report(["--mode", "none"])
    mn = rep_none["metrics"]
    check("zero-pose identity (none mode)",
          close(mn["volume"]["ratio"], 1.0, 0.0)
          and close(mn["area"]["ratio"], 1.0, 0.0)
          and close(mn["edge_stretch"]["p95"], 1.0, 0.0)
          and close(mn["quad_distortion"]["distortion_p95_deg"], 0.0, 0.0))

    axes, weights, _ = dd.synthetic_skin(mesh["verts"], "twist")
    pivots = dd.compute_pivots(mesh["verts"], weights)
    posed, _ = dd.deform_vertices(mesh["verts"], weights, axes, pivots, np.zeros(2))
    check("direct LBS zero-angle bit-identical", np.array_equal(posed, mesh["verts"]))
    R0 = dd._rotation_matrix(np.array([0.0, 0.0, 1.0]), 0.0)
    check("zero-angle Rodrigues matrix is exact identity",
          np.array_equal(R0, np.eye(3)))

    # ------------------------------------------------------------------ #
    # 3. 角度单调性（扭转 / 弯曲 / 关节）
    # ------------------------------------------------------------------ #
    tw_angles = [0, 10, 20, 40, 60, 80]
    tw = [report(["--mode", "twist", "--angle-deg", str(a)]) for a in tw_angles]
    strictly_dec(metric(tw, "volume", "ratio"), "twist volume ratio decreases with angle")
    strictly_dec(metric(tw, "area", "ratio"), "twist area ratio decreases with angle")
    strictly_inc(metric(tw, "edge_stretch", "p95"), "twist edge stretch p95 increases")
    strictly_inc(metric(tw, "edge_stretch", "p95_abs_dev"), "twist edge stretch p95 dev increases")
    strictly_inc(metric(tw, "quad_distortion", "distortion_p95_deg"), "twist quad distortion increases")
    strictly_inc(metric(tw, "joint_collapse", "collapse"), "twist joint collapse increases")

    bd_angles = [0, 15, 30, 45, 60, 90]
    bd = [report(["--mode", "bend", "--angle-deg", str(a)]) for a in bd_angles]
    strictly_dec(metric(bd, "volume", "ratio"), "bend volume ratio decreases with angle")
    strictly_dec(metric(bd, "area", "ratio"), "bend area ratio decreases with angle")
    strictly_inc(metric(bd, "edge_stretch", "p95"), "bend edge stretch p95 increases")
    strictly_inc(metric(bd, "edge_stretch", "p95_abs_dev"), "bend edge stretch p95 dev increases")
    strictly_inc(metric(bd, "quad_distortion", "distortion_p95_deg"), "bend quad distortion increases")
    strictly_inc(metric(bd, "joint_collapse", "collapse"), "bend joint collapse increases")

    jt_angles = [0, 10, 20, 30, 45, 60]
    jt = [report(["--mode", "joint", "--angle-deg", str(a)]) for a in jt_angles]
    strictly_dec(metric(jt, "volume", "ratio"), "joint volume ratio decreases with angle")
    strictly_dec(metric(jt, "area", "ratio"), "joint area ratio decreases with angle")
    strictly_inc(metric(jt, "edge_stretch", "p95"), "joint edge stretch p95 increases")
    strictly_inc(metric(jt, "quad_distortion", "distortion_p95_deg"), "joint quad distortion increases")
    strictly_inc(metric(jt, "joint_collapse", "collapse"), "joint collapse increases")

    # 大角度：畸变继续增大（关节 collapse 在折叠后不再单调，仅验证畸变口径）
    jt_big = report(["--mode", "joint", "--angle-deg", "90"])
    check("joint distortion keeps growing to 90deg",
          jt_big["metrics"]["quad_distortion"]["distortion_p95_deg"]
          > jt[-1]["metrics"]["quad_distortion"]["distortion_p95_deg"])

    # ------------------------------------------------------------------ #
    # 4. 权重注入单调性（--weight-gain 0..0.5；0 = 恒等）
    # ------------------------------------------------------------------ #
    gains = [0.0, 0.1, 0.25, 0.5]
    for mode in ("twist", "bend", "joint"):
        gs = [report(["--mode", mode, "--angle-deg", "60", "--weight-gain", str(g)])
              for g in gains]
        g0 = gs[0]["metrics"]
        check("weight-gain=0 identity (%s)" % mode,
              close(g0["volume"]["ratio"], 1.0, 0.0)
              and close(g0["area"]["ratio"], 1.0, 0.0)
              and close(g0["edge_stretch"]["p95"], 1.0, 0.0)
              and close(g0["quad_distortion"]["distortion_p95_deg"], 0.0, 0.0)
              and g0["joint_collapse"]["applicable"] is False
              and g0["joint_collapse"]["collapse"] is None,
              json.dumps({"vol": g0["volume"]["ratio"], "joint": g0["joint_collapse"]}))
        pos = gs[1:]
        strictly_dec([x["metrics"]["volume"]["ratio"] for x in pos],
                     "weight-gain volume ratio decreases (%s)" % mode)
        strictly_dec([x["metrics"]["area"]["ratio"] for x in pos],
                     "weight-gain area ratio decreases (%s)" % mode)
        strictly_inc([x["metrics"]["edge_stretch"]["p95_abs_dev"] for x in pos],
                     "weight-gain edge stretch p95 dev increases (%s)" % mode)
        strictly_inc([x["metrics"]["quad_distortion"]["distortion_p95_deg"] for x in pos],
                     "weight-gain quad distortion increases (%s)" % mode)
        col = [x["metrics"]["joint_collapse"]["collapse"] for x in pos]
        check("weight-gain collapse present (%s)" % mode, all(c is not None for c in col), str(col))
        strictly_inc([c if c is not None else -1.0 for c in col],
                     "weight-gain joint collapse increases (%s)" % mode)

    # weight-gain 在零角度 / 全关节旋转时无效并给出警告
    w0 = report(["--mode", "twist", "--angle-deg", "0", "--weight-gain", "0.5"])
    check("weight-gain zero-angle warning",
          any("weight-gain" in w for w in w0["input"]["warnings"]), str(w0["input"]["warnings"]))
    check("weight-gain zero-angle identity",
          close(w0["metrics"]["volume"]["ratio"], 1.0, 0.0)
          and close(w0["metrics"]["area"]["ratio"], 1.0, 0.0))
    wall1 = report(["--mode", "twist", "--joint-rot", "0:10", "--joint-rot", "1:30"])
    wall2 = report(["--mode", "twist", "--joint-rot", "0:10", "--joint-rot", "1:30",
                    "--weight-gain", "0.5"])
    check("weight-gain no static joint warning",
          any("all joints rotate" in w for w in wall2["input"]["warnings"]),
          str(wall2["input"]["warnings"]))
    check("weight-gain no static joint metrics unchanged",
          wall1["metrics"] == wall2["metrics"])

    # ------------------------------------------------------------------ #
    # 5. 关节旋转注入 / pivot / bend-axis
    # ------------------------------------------------------------------ #
    rot_equiv = report(["--mode", "twist", "--joint-rot", "1:30"])
    ang_equiv = report(["--mode", "twist", "--angle-deg", "30"])
    check("--joint-rot equals --angle-deg on default joint",
          rot_equiv["metrics"] == ang_equiv["metrics"])
    multi = report(["--mode", "twist", "--joint-rot", "0:15", "--joint-rot", "1:30"])
    check("multi-joint rotation angles recorded",
          close(multi["pose"]["joints"][0]["angle_deg"], 15.0, 0.0)
          and close(multi["pose"]["joints"][1]["angle_deg"], 30.0, 0.0))
    check("multi-joint rotation changes metrics",
          multi["metrics"]["volume"]["ratio"] < 1.0
          and multi["metrics"]["quad_distortion"]["distortion_p95_deg"] > 0.0)

    piv_def = report(["--mode", "bend", "--angle-deg", "30"])
    piv_ovr = report(["--mode", "bend", "--angle-deg", "30", "--joint-pivot", "1:0,0,3.0"])
    check("joint pivot override recorded",
          piv_ovr["pose"]["joints"][1]["pivot"] == [0.0, 0.0, 3.0],
          str(piv_ovr["pose"]["joints"][1]["pivot"]))
    check("joint pivot override changes deformation",
          piv_ovr["metrics"]["quad_distortion"]["distortion_p95_deg"]
          > piv_def["metrics"]["quad_distortion"]["distortion_p95_deg"])
    axis_ovr = report(["--mode", "bend", "--angle-deg", "30", "--bend-axis", "1,0,0"])
    check("bend-axis override recorded",
          axis_ovr["pose"]["joints"][0]["rotation_axis"] == [1.0, 0.0, 0.0]
          and axis_ovr["pose"]["joints"][1]["rotation_axis"] == [1.0, 0.0, 0.0])
    ax_fix, w_fix, _ = dd.synthetic_skin(mesh["verts"], "bend")
    piv_fix = dd.compute_pivots(mesh["verts"], w_fix)
    ang_fix = np.array([0.0, 30.0])
    ax_y = dd.rotation_axes_for_mode(ax_fix, "bend", None)
    ax_x = dd.rotation_axes_for_mode(ax_fix, "bend", dd.parse_bend_axis("1,0,0"))
    posed_y, _ = dd.deform_vertices(mesh["verts"], w_fix, ax_y, piv_fix, ang_fix)
    posed_x, _ = dd.deform_vertices(mesh["verts"], w_fix, ax_x, piv_fix, ang_fix)
    check("bend-axis override changes deformed vertices",
          not np.allclose(posed_x, posed_y, atol=1e-9))

    # ------------------------------------------------------------------ #
    # 6. 确定性与 JSON 合法性
    # ------------------------------------------------------------------ #
    rc1, out1, err1 = run_cli(["--mode", "twist", "--angle-deg", "45"])
    rc2, out2, err2 = run_cli(["--mode", "twist", "--angle-deg", "45"])
    check("fixture CLI exit 0", rc1 == 0 and rc2 == 0, err1 + err2)
    check("fixture CLI deterministic stdout", out1 == out2)
    strict = strict_loads(out1)
    check("fixture CLI JSON strict-parse (no NaN/Inf)",
          isinstance(strict, dict) and strict["tool"] == "downstream_deform")
    check("report top-level keys present",
          all(k in strict for k in ("tool", "version", "input", "pose", "mesh", "metrics")))
    check("metrics groups present",
          all(k in strict["metrics"] for k in
              ("volume", "area", "edge_stretch", "quad_distortion", "joint_collapse")))

    jpath1 = os.path.join(tmp, "out1.json")
    jpath2 = os.path.join(tmp, "out2.json")
    rc_a, so_a, se_a = run_cli(["--mode", "bend", "--angle-deg", "60",
                                "--json", jpath1, "--quiet"])
    rc_b, so_b, se_b = run_cli(["--mode", "bend", "--angle-deg", "60",
                                "--json", jpath2, "--quiet"])
    check("--json --quiet writes file and stdouts nothing",
          rc_a == 0 and rc_b == 0 and so_a == "" and so_b == "", se_a + se_b)
    with open(jpath1, "rb") as fa, open(jpath2, "rb") as fb:
        ba, bb = fa.read(), fb.read()
    check("--json output byte-identical across runs", ba == bb and len(ba) > 0)
    strict_loads(ba.decode("utf-8"))

    p1 = dd.build_report(parser.parse_args(["--mode", "joint", "--angle-deg", "40"]))
    p2 = dd.build_report(parser.parse_args(["--mode", "joint", "--angle-deg", "40"]))
    check("direct build_report deterministic",
          json.dumps(p1, sort_keys=True) == json.dumps(p2, sort_keys=True))

    # ------------------------------------------------------------------ #
    # 7. 开/闭网格体积处理
    # ------------------------------------------------------------------ #
    open_rep = report(["--open", "--mode", "bend", "--angle-deg", "45"])
    check("open fixture detected (8 boundary edges, not closed)",
          open_rep["mesh"]["closed"] is False
          and open_rep["mesh"]["boundary_edges"] == 8
          and open_rep["mesh"]["nonmanifold_edges"] == 0, str(open_rep["mesh"]))
    check("open mesh volume not applicable and null",
          open_rep["metrics"]["volume"]["applicable"] is False
          and open_rep["metrics"]["volume"]["reason"] == "open_or_nonmanifold_mesh"
          and open_rep["metrics"]["volume"]["rest"] is None
          and open_rep["metrics"]["volume"]["posed"] is None
          and open_rep["metrics"]["volume"]["ratio"] is None
          and open_rep["metrics"]["volume"]["change_pct"] is None,
          str(open_rep["metrics"]["volume"]))
    check("open mesh still reports area/edge/quad distortion",
          open_rep["metrics"]["area"]["ratio"] is not None
          and open_rep["metrics"]["edge_stretch"]["p95"] is not None
          and open_rep["metrics"]["quad_distortion"]["applicable"] is True
          and open_rep["metrics"]["quad_distortion"]["distortion_p95_deg"] > 0.0)
    check("open mesh rest area = 8.0", close(open_rep["metrics"]["area"]["rest"], 8.0, 1e-12))

    # 非流形：重复一个端盖面 -> 相关边重数 3
    dup_sizes = np.concatenate([mesh["sizes"], [4]])
    dup_idx = np.concatenate([mesh["idx"], mesh["idx"][-4:]])
    dup_sizes, dup_starts, dup_idx = dd.make_csr(dup_sizes, dup_idx)
    d_info, d_metrics = dd.evaluate(mesh["verts"], mesh["verts"], dup_sizes,
                                    dup_starts, dup_idx, weights)
    check("duplicate face makes mesh non-closed/nonmanifold",
          d_info["closed"] is False and d_info["nonmanifold_edges"] > 0,
          str(d_info))
    check("nonmanifold mesh volume null",
          d_metrics["volume"]["applicable"] is False
          and d_metrics["volume"]["ratio"] is None)

    # 单三角形网格：quads=0 -> 四边形畸变/关节塌陷不适用
    tri_verts = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0]], dtype=float)
    ts = np.array([3], dtype=np.int64)
    ti = np.array([0, 1, 2], dtype=np.int64)
    ts, tst, ti = dd.make_csr(ts, ti)
    t_info, t_metrics = dd.evaluate(tri_verts, tri_verts, ts, tst, ti, None)
    check("triangle-only mesh: no quads -> quad/joint no-applicable",
          t_info["quads"] == 0 and t_info["triangles"] == 1
          and t_metrics["quad_distortion"]["applicable"] is False
          and t_metrics["quad_distortion"]["distortion_p95_deg"] is None
          and t_metrics["joint_collapse"]["applicable"] is False
          and t_metrics["volume"]["applicable"] is False
          and close(t_metrics["area"]["rest"], 0.5, 1e-12),
          json.dumps({"info": t_info, "quad": t_metrics["quad_distortion"]}))

    # 混合三角+四边面回归（#264 review）：quad 面积与 joint blend 必须按 quad 数组索引。
    mixed_verts = np.array([
        [0.0, 0.0, 0.0], [1.0, 0.0, 0.0], [1.0, 1.0, 0.0], [0.0, 1.0, 0.0],
        [2.0, 0.0, 0.0], [3.0, 0.0, 0.0], [2.0, 1.0, 0.0],
    ], dtype=float)
    mixed_posed = mixed_verts.copy()
    mixed_posed[2, 2] = 0.2
    ms = np.array([4, 3], dtype=np.int64)
    mi = np.array([0, 1, 2, 3, 4, 5, 6], dtype=np.int64)
    ms, mst, mi = dd.make_csr(ms, mi)
    mixed_w = np.full((mixed_verts.shape[0], 2), 0.5, dtype=float)
    m_info, m_metrics = dd.evaluate(mixed_verts, mixed_posed, ms, mst, mi, mixed_w)
    check("mixed tri+quad mesh: quad distortion and joint collapse index safely",
          m_info["quads"] == 1 and m_info["triangles"] == 1
          and m_metrics["quad_distortion"]["applicable"] is True
          and m_metrics["quad_distortion"]["quads"] == 1
          and m_metrics["quad_distortion"]["area_ratio_p95"] is not None
          and m_metrics["joint_collapse"]["applicable"] is True
          and m_metrics["joint_collapse"]["blend_quads"] == 1
          and m_metrics["joint_collapse"]["collapse"] is not None,
          json.dumps({"info": m_info, "quad": m_metrics["quad_distortion"],
                      "joint": m_metrics["joint_collapse"]}))

    # ------------------------------------------------------------------ #
    # 8. .skin 解析与 OBJ + .skin 变形
    # ------------------------------------------------------------------ #
    obj_path, _ = export_fixture(tmp, "beam_twist")
    z = mesh["verts"][:, 2]
    tz = z / 4.0
    ax_tw = np.zeros((2, 3)); ax_tw[:, 2] = 1.0
    w_tw = np.stack([1.0 - tz, tz], axis=1)
    skin_tw = os.path.join(tmp, "beam_twist.skin")
    write_skin(skin_tw, ax_tw, w_tw)

    # 权重重归一化：1/3 与 0.25/0.75 等价
    skin_a = os.path.join(tmp, "norm_a.skin")
    skin_b = os.path.join(tmp, "norm_b.skin")
    with open(skin_a, "w", encoding="utf-8") as fh:
        fh.write("b 0 0 0 1\nb 1 0 0 1\nw 0 0 1 1 3\n")
    with open(skin_b, "w", encoding="utf-8") as fh:
        fh.write("b 0 0 0 1\nb 1 0 0 1\nw 0 0 0.25 1 0.75\n")
    _, wa, ia, _ = dd.parse_skin_text(skin_a, 1)
    _, wb, ib, _ = dd.parse_skin_text(skin_b, 1)
    check("skin weights renormalized", np.allclose(wa, wb, atol=0, rtol=0)
          and close(wa[0, 0], 0.25, 0.0) and close(wa[0, 1], 0.75, 0.0),
          str(wa))

    # 4 影响上限：第 5 对被截断；重复关节合并；非正权重丢弃
    skin_cap = os.path.join(tmp, "cap.skin")
    with open(skin_cap, "w", encoding="utf-8") as fh:
        fh.write("# cap\nb 0 0 0 1\nw 0 0 0.1 1 0.1 2 0.1 3 0.1 4 0.9\n")
    axes_cap, w_cap, info_cap, warn_cap = dd.parse_skin_text(skin_cap, 1)
    check("skin 4-influence cap truncates 5th pair",
          axes_cap.shape[0] == 4 and w_cap.shape == (1, 4)
          and bool(np.allclose(w_cap, 0.25)), str(w_cap))
    check("skin parser reports 4 joints/1 row", info_cap["joints"] == 4
          and info_cap["weight_rows"] == 1)

    skin_dup = os.path.join(tmp, "dup.skin")
    with open(skin_dup, "w", encoding="utf-8") as fh:
        fh.write("b 0 0 0 1\nb 1 0 0 1\nw 0 0 0.5 0 0.25 1 0.5 1 -0.25\n")
    _, w_dup, _, warn_dup = dd.parse_skin_text(skin_dup, 1)
    check("skin duplicate joint merged, non-positive dropped",
          close(w_dup[0, 0], 0.6, 1e-12) and close(w_dup[0, 1], 0.4, 1e-12)
          and any("non-positive" in w for w in warn_dup)
          and any("duplicate" in w for w in warn_dup),
          str(w_dup) + str(warn_dup))

    # 缺失权重的顶点保持不动
    skin_missing = os.path.join(tmp, "missing.skin")
    with open(skin_missing, "w", encoding="utf-8") as fh:
        fh.write("b 0 0 0 1\nb 1 0 0 1\n")
        for i in range(len(z)):
            if z[i] <= 1.0:
                ti = tz[i]
                fh.write("w %d 0 %.17g 1 %.17g\n" % (i, 1.0 - ti, ti))
    axes_m, w_m, info_m, warn_m = dd.parse_skin_text(skin_missing, len(z))
    check("skin missing weights counted",
          info_m["missing_vertices"] > 0 and any("no weight entry" in w for w in warn_m),
          str(info_m))
    piv_m = dd.compute_pivots(mesh["verts"], w_m)
    posed_m, _ = dd.deform_vertices(mesh["verts"], w_m, axes_m, piv_m, np.array([0.0, 30.0]))
    top_mask = z > 1.0
    check("unweighted vertices remain undeformed exactly",
          bool(np.array_equal(posed_m[top_mask], mesh["verts"][top_mask])))

    # OBJ + .skin 扭转 45 与夹具扭转 45 完全一致
    fix_tw = report(["--mode", "twist", "--angle-deg", "45"])
    skin_tw_rep = report(["--obj", obj_path, "--skin", skin_tw,
                          "--mode", "twist", "--angle-deg", "45"])
    keys_tw = [("volume", "ratio"), ("area", "ratio"), ("edge_stretch", "p95"),
               ("edge_stretch", "p95_abs_dev"), ("quad_distortion", "distortion_p95_deg"),
               ("joint_collapse", "collapse")]
    ok_tw = all(close(fix_tw["metrics"][g][k], skin_tw_rep["metrics"][g][k], 1e-9)
                for g, k in keys_tw)
    check("OBJ+.skin twist matches synthetic fixture", ok_tw,
          json.dumps({g + "." + k: [fix_tw["metrics"][g][k], skin_tw_rep["metrics"][g][k]]
                      for g, k in keys_tw}))
    check("skin source recorded as file",
          skin_tw_rep["input"]["skin"] == "file:" + skin_tw)
    check("OBJ+.skin mesh counts equal fixture",
          skin_tw_rep["mesh"]["vertices"] == info0["vertices"]
          and skin_tw_rep["mesh"]["faces"] == info0["faces"])

    # OBJ + .skin bend（用 synthetic_skin 的 smoothstep 权重写出）
    obj_b, _ = export_fixture(tmp, "beam_bend")
    ax_b, w_b, _ = dd.synthetic_skin(mesh["verts"], "bend")
    skin_b = os.path.join(tmp, "beam_bend.skin")
    write_skin(skin_b, ax_b, w_b)
    fix_bd = report(["--mode", "bend", "--angle-deg", "45"])
    skin_b_rep = report(["--obj", obj_b, "--skin", skin_b,
                         "--mode", "bend", "--angle-deg", "45"])
    keys_bd = [("volume", "ratio"), ("area", "ratio"), ("edge_stretch", "p95"),
               ("quad_distortion", "warp_p95_deg"), ("quad_distortion", "distortion_p95_deg"),
               ("joint_collapse", "collapse")]
    ok_bd = all(close(fix_bd["metrics"][g][k], skin_b_rep["metrics"][g][k], 1e-9)
                for g, k in keys_bd)
    check("OBJ+.skin bend (smoothstep weights) matches fixture", ok_bd,
          json.dumps({g + "." + k: [fix_bd["metrics"][g][k], skin_b_rep["metrics"][g][k]]
                      for g, k in keys_bd}))
    check("OBJ+.skin bend rotation axis is hinge y",
          skin_b_rep["pose"]["joints"][1]["rotation_axis"] == [0.0, 1.0, 0.0])

    # OBJ + .skin 确定性（同样输入两次字节一致）
    rc_s1, out_s1, err_s1 = run_cli(["--obj", obj_path, "--skin", skin_tw,
                                     "--mode", "twist", "--angle-deg", "45"])
    rc_s2, out_s2, err_s2 = run_cli(["--obj", obj_path, "--skin", skin_tw,
                                     "--mode", "twist", "--angle-deg", "45"])
    check("OBJ+.skin CLI deterministic", rc_s1 == 0 and rc_s2 == 0 and out_s1 == out_s2,
          err_s1 + err_s2)

    # OBJ (无 .skin) 自动合成权重
    auto_rep = report(["--obj", obj_b, "--mode", "twist", "--angle-deg", "45"])
    check("OBJ without skin uses synthetic geometry weights",
          auto_rep["input"]["skin"] == "synthetic:geometry"
          and close(auto_rep["metrics"]["volume"]["ratio"],
                    fix_tw["metrics"]["volume"]["ratio"], 1e-9),
          str(auto_rep["input"]["skin"]))
    open_obj, _ = export_fixture(tmp, "beam_open", closed=False)
    open_skin_rep = report(["--obj", open_obj, "--mode", "twist", "--angle-deg", "45"])
    check("open OBJ volume N/A through CLI path",
          open_skin_rep["mesh"]["closed"] is False
          and open_skin_rep["metrics"]["volume"]["applicable"] is False
          and open_skin_rep["metrics"]["volume"]["ratio"] is None)

    # ------------------------------------------------------------------ #
    # 9. 错误输入（返回码 2）
    # ------------------------------------------------------------------ #
    bad_skin = os.path.join(tmp, "bad.skin")
    with open(bad_skin, "w", encoding="utf-8") as fh:
        fh.write("b 0 0 0 1\nw 99 0 1.0\n")
    cases = [
        ("missing obj", ["--obj", os.path.join(tmp, "nope.obj")]),
        ("skin without obj", ["--skin", skin_tw]),
        ("obj and fixture", ["--obj", obj_path, "--fixture", "beam"]),
        ("weight-gain out of range", ["--weight-gain", "1.5"]),
        ("negative weight-gain", ["--weight-gain", "-0.1"]),
        ("mode none with angle", ["--mode", "none", "--angle-deg", "10"]),
        ("bad joint-rot format", ["--mode", "twist", "--joint-rot", "1-30"]),
        ("joint out of range", ["--mode", "twist", "--angle-deg", "10", "--joint", "5"]),
        ("joint-rot out of range", ["--mode", "twist", "--joint-rot", "9:10"]),
        ("bad bend axis", ["--mode", "bend", "--angle-deg", "10", "--bend-axis", "0,0,0"]),
        ("bad joint pivot", ["--mode", "bend", "--angle-deg", "10", "--joint-pivot", "1:0,0"]),
        ("skin vertex out of range", ["--obj", obj_path, "--skin", bad_skin]),
        ("band out of range", ["--mode", "bend", "--angle-deg", "10", "--band", "0.9"]),
        ("json dir missing", ["--mode", "twist", "--angle-deg", "10",
                              "--json", os.path.join(tmp, "no_dir", "out.json")]),
    ]
    for name, args in cases:
        rc, so, se = run_cli(args)
        check("error rc=2: %s" % name, rc == 2 and "error:" in se,
              "rc=%s stderr=%s" % (rc, se.strip()[:160]))

    for content, label in [
        ("w 0 0 1.0\n", "skin missing bone line"),
        ("b 0 0 0 1\n", "skin missing weight line"),
        ("b 0 0 0 1\nw 0 0 1.0\nx nonsense\n", "skin unknown record"),
        ("b 0 0 0\nw 0 0 1.0\n", "skin malformed bone line"),
    ]:
        p = os.path.join(tmp, "bad_%s.skin" % label.replace(" ", "_"))
        with open(p, "w", encoding="utf-8") as fh:
            fh.write(content)
        rc, so, se = run_cli(["--obj", obj_path, "--skin", p, "--mode", "twist",
                              "--angle-deg", "10"])
        check("error rc=2: %s" % label, rc == 2 and "error:" in se,
              "rc=%s stderr=%s" % (rc, se.strip()[:160]))

    glb = os.path.join(tmp, "fake.skin")
    with open(glb, "wb") as fh:
        fh.write(b"glTF" + b"\x00" * 12)
    rc, so, se = run_cli(["--obj", obj_path, "--skin", glb, "--mode", "twist",
                          "--angle-deg", "10"])
    check("error rc=2: binary glb skin unsupported", rc == 2 and "glb" in se.lower(),
          "rc=%s stderr=%s" % (rc, se.strip()[:160]))

    # ------------------------------------------------------------------ #
    # 10. CLI --export-skin 侧车桥接（无 b 行 -> 默认骨轴；8 影响侧车）
    # ------------------------------------------------------------------ #
    sidecar_ok = os.path.join(tmp, "cli_sidecar.skin")
    with open(sidecar_ok, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("# AutoRemesher output skin: 2 vertices, up to four influences each\n")
        fh.write("# this sidecar describes the remeshed mesh; it is not a --skin-map input\n")
        fh.write("# w <vertex> <joint> <weight> ...\n")
        fh.write("w 0 0 0.5 1 0.5\n")
        fh.write("w 1 1 1\n")
    axes_sc, w_sc, info_sc, warn_sc = dd.parse_skin_text(sidecar_ok, 2)
    check("CLI sidecar without b rows parses with default (0,1,0) axes",
          axes_sc.shape == (2, 3)
          and bool(np.array_equal(axes_sc, np.tile([0.0, 1.0, 0.0], (2, 1))))
          and bool(np.allclose(w_sc, [[0.5, 0.5], [0.0, 1.0]])),
          str(axes_sc) + str(w_sc))
    check("CLI sidecar info records sidecar/default axes and warning",
          info_sc.get("sidecar") is True and info_sc.get("default_bone_axes") == 2
          and info_sc["joints"] == 2 and info_sc["max_influences"] == 4
          and any("sidecar" in w and "(0, 1, 0)" in w for w in warn_sc),
          str(info_sc) + str(warn_sc))
    sidecar_explicit = os.path.join(tmp, "sidecar_explicit.skin")
    with open(sidecar_explicit, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("b 0 0 1 0\nb 1 0 1 0\nw 0 0 0.5 1 0.5\nw 1 1 1\n")
    axes_ex, w_ex, info_ex, _ = dd.parse_skin_text(sidecar_explicit, 2)
    check("sidecar default axes equal explicit b (0,1,0)",
          bool(np.array_equal(axes_sc, axes_ex))
          and bool(np.allclose(w_sc, w_ex, atol=0.0, rtol=0.0))
          and "sidecar" not in info_ex, str(info_ex))
    sidecar8 = os.path.join(tmp, "cli_sidecar8.skin")
    with open(sidecar8, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("# AutoRemesher output skin: 1 vertices, up to eight influences each\n")
        fh.write("# this sidecar describes the remeshed mesh; it is not a --skin-map input\n")
        fh.write("w 0 0 0.125 1 0.125 2 0.125 3 0.125 4 0.125 5 0.125 6 0.125 7 0.125\n")
    _, w8, info8, _ = dd.parse_skin_text(sidecar8, 1)
    check("sidecar eight influences read up to 8 joints",
          w8.shape == (1, 8) and info8["max_influences"] == 8
          and info8["joints"] == 8 and info8.get("sidecar") is True
          and close(float(w8.sum()), 1.0, 1e-12), str(info8) + str(w8))
    plain5 = os.path.join(tmp, "plain5.skin")
    with open(plain5, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("b 0 0 0 1\nw 0 0 0.1 1 0.1 2 0.1 3 0.1 4 0.9\n")
    _, w_p5, info_p5, _ = dd.parse_skin_text(plain5, 1)
    check("plain skin keeps 4-influence cap",
          w_p5.shape == (1, 4) and info_p5["max_influences"] == 4
          and "sidecar" not in info_p5, str(info_p5))
    plain_no_b = os.path.join(tmp, "plain_no_b.skin")
    with open(plain_no_b, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("w 0 0 1\n")
    raised = False
    try:
        dd.parse_skin_text(plain_no_b, 1)
    except ValueError:
        raised = True
    check("plain text skin without b rows still rejected", raised)

    # ------------------------------------------------------------------ #
    # 11. rigged_fixture 查找/生成顺序（fake root，确定性）
    # ------------------------------------------------------------------ #
    fake_root = os.path.join(tmp, "fake_root")
    os.makedirs(os.path.join(fake_root, "build", "local-assets", "rigged"))
    os.makedirs(os.path.join(fake_root, "audit", "fixtures"))
    magic_glb = b"glTF" + b"\x00" * 20
    def fake_glb(rel):
        path = os.path.join(fake_root, *rel.split("/"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as fh:
            fh.write(magic_glb)
        return path
    fake_fox = fake_glb("build/local-assets/rigged/Fox.glb")
    fake_cesium = fake_glb("build/local-assets/rigged/CesiumMan.glb")
    fake_tracked = fake_glb("audit/fixtures/skinned_multi_material.glb")
    fake_work = os.path.join(tmp, "fake_work")
    r1 = rf.resolve_fixture(root=fake_root, workdir=fake_work)
    check("fixture order prefers local Fox", r1["lookup"] == "local-assets:Fox.glb"
          and r1["input"] == "build/local-assets/rigged/Fox.glb", str(r1))
    os.remove(fake_fox)
    r2 = rf.resolve_fixture(root=fake_root, workdir=fake_work)
    check("fixture order falls back to CesiumMan", r2["lookup"] == "local-assets:CesiumMan.glb"
          and r2["input"] == "build/local-assets/rigged/CesiumMan.glb", str(r2))
    os.remove(fake_cesium)
    r3 = rf.resolve_fixture(root=fake_root, workdir=fake_work)
    check("fixture order falls back to tracked rigged GLB",
          r3["lookup"] == "tracked:skinned_multi_material.glb"
          and r3["input"] == "audit/fixtures/skinned_multi_material.glb", str(r3))
    fake_explicit = fake_glb("explicit.glb")
    r4 = rf.resolve_fixture(explicit=fake_explicit, root=fake_root, workdir=fake_work)
    check("explicit fixture input wins", r4["lookup"] == "explicit"
          and r4["input"] == "explicit.glb", str(r4))
    fake_bad = fake_glb("bad.glb")
    with open(fake_bad, "wb") as fh:
        fh.write(b"not a glb")
    bad_raised = False
    try:
        rf.resolve_fixture(explicit=fake_bad, root=fake_root)
    except ValueError:
        bad_raised = True
    check("non-glTF rigged fixture rejected", bad_raised)
    os.remove(fake_tracked)
    real_gen = os.path.join(REPO_ROOT, "tools", "fixtures", "make_glb_fixture.py")
    gen_work = os.path.join(tmp, "fake_generated")
    r5 = rf.resolve_fixture(root=fake_root, workdir=gen_work, generator=real_gen)
    real_tracked = os.path.join(REPO_ROOT, "audit", "fixtures", "skinned_multi_material.glb")
    check("missing rigged assets rebuild from tracked generator",
          r5["lookup"] == "generated:tools/fixtures/make_glb_fixture.py"
          and r5["input"] == "generated:skinned_multi_material.glb"
          and os.path.isfile(r5["path"])
          and (not os.path.isfile(real_tracked)
               or rf.sha256_file(r5["path"]) == rf.sha256_file(real_tracked)),
          str(r5))

    # ------------------------------------------------------------------ #
    # 12. 真实 CLI rigged-deform -> OBJ+.skin -> downstream_deform 链路
    # ------------------------------------------------------------------ #
    rigged_glb_rel = "audit/fixtures/skinned_multi_material.glb"
    rigged_glb = os.path.join(REPO_ROOT, *rigged_glb_rel.split("/"))
    cli_bin = rf.find_cli_bin(root=REPO_ROOT)
    runner_script = os.path.join(HERE, "rigged_fixture.py")
    env_u8 = dict(os.environ)
    env_u8["PYTHONUTF8"] = "1"
    if not os.path.isfile(rigged_glb):
        check("tracked rigged fixture exists", False, rigged_glb)
    elif cli_bin is None:
        print("SKIP  CLI rigged-deform chain (no autoremesher binary found)")
        _SKIPPED.append("CLI rigged-deform chain")
    else:
        run_a = os.path.join(tmp, "rigged_a")
        run_b = os.path.join(tmp, "rigged_b")
        out_a = os.path.join(tmp, "rigged_a.json")
        out_b = os.path.join(tmp, "rigged_b.json")
        base_args = [sys.executable, runner_script, "--input", rigged_glb_rel,
                     "--bin", cli_bin, "--target-quads", "16",
                     "--modes", "twist,bend,joint", "--angles", "0,15,30,45"]
        pa = subprocess.run(base_args + ["--workdir", run_a, "--json", out_a, "--quiet"],
                            cwd=REPO_ROOT, capture_output=True, text=True, encoding="utf-8",
                            errors="replace", env=env_u8)
        pb = subprocess.run(base_args + ["--workdir", run_b, "--json", out_b, "--quiet"],
                            cwd=REPO_ROOT, capture_output=True, text=True, encoding="utf-8",
                            errors="replace", env=env_u8)
        check("rigged fixture runner exits 0 twice",
              pa.returncode == 0 and pb.returncode == 0,
              (pa.stderr + pb.stderr).strip()[:300])
        raw_a = raw_b = b""
        if os.path.isfile(out_a):
            with open(out_a, "rb") as fa:
                raw_a = fa.read()
        if os.path.isfile(out_b):
            with open(out_b, "rb") as fb:
                raw_b = fb.read()
        check("rigged chain JSON byte-identical across workdirs",
              len(raw_a) > 0 and raw_a == raw_b)
        data = strict_loads(raw_a.decode("utf-8")) if raw_a else {}
        check("rigged chain JSON strict-parse and top-level keys",
              all(k in data for k in ("tool", "version", "fixture", "remesh",
                                      "downstream_options", "poses", "summary"))
              and data.get("tool") == "rigged_fixture" and data.get("version") == 1)
        check("rigged original fixture provenance recorded",
              data.get("fixture", {}).get("input") == rigged_glb_rel
              and data.get("fixture", {}).get("lookup") == "explicit"
              and data.get("fixture", {}).get("sha256") == rf.sha256_file(rigged_glb)
              and data.get("remesh", {}).get("intent") == "rigged-deform"
              and data.get("remesh", {}).get("target_quads") == 16
              and data.get("remesh", {}).get("threads") == 1
              and "--intent" in data.get("remesh", {}).get("cli_args", [])
              and "rigged-deform" in data.get("remesh", {}).get("cli_args", [])
              and "--export-skin" in data.get("remesh", {}).get("cli_args", []),
              json.dumps(data.get("fixture")) + json.dumps(data.get("remesh"))[:300])
        obj_a = os.path.join(run_a, "remeshed.obj")
        skin_a = os.path.join(run_a, "remeshed.skin")
        check("CLI remesh outputs hashed in runner JSON",
              os.path.isfile(obj_a) and os.path.isfile(skin_a)
              and data.get("remesh", {}).get("obj", {}).get("sha256") == rf.sha256_file(obj_a)
              and data.get("remesh", {}).get("skin", {}).get("sha256") == rf.sha256_file(skin_a))
        skin_text = ""
        if os.path.isfile(skin_a):
            with open(skin_a, "r", encoding="utf-8") as fh:
                skin_text = fh.read()
        skin_rows = [ln.strip() for ln in skin_text.splitlines()
                     if ln.strip() and not ln.strip().startswith("#")]
        check("CLI-exported sidecar has w rows only (no b rows)",
              skin_text.startswith("# AutoRemesher output skin")
              and len(skin_rows) > 0
              and all(ln.startswith("w ") for ln in skin_rows)
              and data.get("remesh", {}).get("skin", {}).get("has_bone_axes") is False)
        poses = data.get("poses", [])
        check("rigged chain covers 3 modes x 4 angles",
              len(poses) == 12 and len(data.get("summary", [])) == 12
              and sorted({p["mode"] for p in poses}) == ["bend", "joint", "twist"]
              and sorted({p["angle_deg"] for p in poses}) == [0.0, 15.0, 30.0, 45.0])
        def pose_report(mode, angle):
            for p in poses:
                if p["mode"] == mode and close(p["angle_deg"], angle, 0.0):
                    return p["report"]
            return None
        rep_t0 = pose_report("twist", 0.0)
        check("rigged report top-level and metric fields present",
              rep_t0 is not None
              and all(k in rep_t0 for k in ("tool", "version", "input", "pose", "mesh", "metrics"))
              and all(k in rep_t0["metrics"] for k in
                      ("volume", "area", "edge_stretch", "quad_distortion", "joint_collapse"))
              and rep_t0["tool"] == "downstream_deform"
              and rep_t0["input"]["mesh"] == "obj:remeshed.obj"
              and rep_t0["input"]["skin"] == "file:remeshed.skin"
              and rep_t0["input"]["skin_info"].get("sidecar") is True
              and rep_t0["input"]["skin_info"].get("default_bone_axes")
                  == rep_t0["input"]["skin_info"]["joints"],
              json.dumps(rep_t0["input"])[:300] if rep_t0 is not None else "none")
        check("rigged chain JSON contains only finite numbers or null",
              bool(poses) and all(strict_finite(p["report"]) for p in poses)
              and strict_finite(data.get("summary")))
        zero_ok = True
        zero_detail = ""
        for mode in ("twist", "bend", "joint"):
            rep = pose_report(mode, 0.0)
            if rep is None:
                zero_ok = False
                zero_detail = "missing " + mode
                continue
            m = rep["metrics"]
            ok = (close(m["area"]["ratio"], 1.0, 0.0)
                  and close(m["area"]["change_pct"], 0.0, 0.0)
                  and close(m["edge_stretch"]["p95"], 1.0, 0.0)
                  and close(m["edge_stretch"]["p95_abs_dev"], 0.0, 0.0)
                  and close(m["edge_stretch"]["max_abs_dev"], 0.0, 0.0)
                  and m["quad_distortion"]["applicable"] is True
                  and close(m["quad_distortion"]["warp_p95_deg"],
                            m["quad_distortion"]["warp_rest_p95_deg"], 0.0)
                  and close(m["quad_distortion"]["corner_angle_dev_p95_deg"], 0.0, 0.0)
                  and close(m["quad_distortion"]["distortion_p95_deg"],
                            m["quad_distortion"]["warp_rest_p95_deg"], 0.0)
                  and m["joint_collapse"]["applicable"] is True
                  and close(m["joint_collapse"]["collapse"], 0.0, 0.0)
                  and m["volume"]["applicable"] is False
                  and m["volume"]["ratio"] is None)
            if not ok:
                zero_ok = False
                zero_detail = mode + " " + json.dumps(m)
        check("rigged chain zero-pose identity in all modes", zero_ok, zero_detail[:300])
        def definite_ok(mode, angle):
            rep = pose_report(mode, angle)
            if rep is None:
                return False
            m = rep["metrics"]
            return (m["area"]["ratio"] is not None
                    and m["edge_stretch"]["p95"] is not None
                    and m["edge_stretch"]["p95_abs_dev"] is not None
                    and m["quad_distortion"]["distortion_p95_deg"] is not None
                    and m["joint_collapse"]["collapse"] is not None
                    and m["quad_distortion"]["applicable"] is True
                    and m["joint_collapse"]["applicable"] is True)
        check("rigged definite poses have finite applicable metrics",
              all(definite_ok(mode, angle) for mode in ("twist", "bend", "joint")
                  for angle in (15.0, 30.0, 45.0)))
        def series(mode, getter):
            return [getter(pose_report(mode, a)["metrics"])
                    for a in (0.0, 15.0, 30.0, 45.0)]
        check("rigged twist metrics monotone with angle",
              strictly_inc(series("twist", lambda m: m["edge_stretch"]["p95"]),
                           "rigged twist edge p95 increases")
              and strictly_inc(series("twist", lambda m: m["edge_stretch"]["p95_abs_dev"]),
                               "rigged twist edge p95 dev increases")
              and strictly_inc(series("twist", lambda m: m["quad_distortion"]["distortion_p95_deg"]),
                               "rigged twist distortion increases")
              and strictly_inc(series("twist", lambda m: m["joint_collapse"]["collapse"]),
                               "rigged twist collapse increases")
              and strictly_inc(series("twist", lambda m: m["area"]["ratio"]),
                               "rigged twist area ratio increases"))
        for mode in ("bend", "joint"):
            check("rigged %s metrics monotone with angle" % mode,
                  strictly_dec(series(mode, lambda m: m["area"]["ratio"]),
                               "rigged %s area ratio decreases" % mode)
                  and strictly_inc(series(mode, lambda m: m["edge_stretch"]["p95"]),
                                   "rigged %s edge p95 increases" % mode)
                  and strictly_inc(series(mode, lambda m: m["edge_stretch"]["p95_abs_dev"]),
                                   "rigged %s edge p95 dev increases" % mode)
                  and strictly_inc(series(mode, lambda m: m["quad_distortion"]["distortion_p95_deg"]),
                                   "rigged %s distortion increases" % mode)
                  and strictly_inc(series(mode, lambda m: m["joint_collapse"]["collapse"]),
                                   "rigged %s collapse increases" % mode))
        summary_ok = len(poses) == len(data.get("summary", [])) and len(poses) > 0
        if summary_ok:
            for pose, row in zip(poses, data["summary"]):
                m = pose["report"]["metrics"]
                if not (row["mode"] == pose["mode"]
                        and close(row["angle_deg"], pose["angle_deg"], 0.0)
                        and row["volume_ratio"] == m["volume"]["ratio"]
                        and row["area_ratio"] == m["area"]["ratio"]
                        and row["edge_stretch_p95"] == m["edge_stretch"]["p95"]
                        and row["edge_stretch_p95_abs_dev"] == m["edge_stretch"]["p95_abs_dev"]
                        and row["distortion_p95_deg"] == m["quad_distortion"]["distortion_p95_deg"]
                        and row["collapse"] == m["joint_collapse"]["collapse"]):
                    summary_ok = False
        check("rigged summary rows mirror full reports", summary_ok)
        if os.path.isdir(run_a):
            pd = subprocess.run([sys.executable, SCRIPT, "--obj", "remeshed.obj",
                                 "--skin", "remeshed.skin", "--mode", "bend",
                                 "--angle-deg", "30", "--quiet",
                                 "--json", "direct_bend30.json"],
                                cwd=run_a, capture_output=True, text=True, encoding="utf-8",
                                errors="replace", env=env_u8)
            ok_direct = pd.returncode == 0 and os.path.isfile(os.path.join(run_a, "direct_bend30.json"))
            if ok_direct:
                with open(os.path.join(run_a, "direct_bend30.json"), "r", encoding="utf-8") as fh:
                    direct = strict_loads(fh.read())
                ok_direct = (direct["metrics"] == pose_report("bend", 30.0)["metrics"]
                             and direct["input"]["skin_info"].get("sidecar") is True
                             and direct["input"]["skin_info"].get("max_influences") == 4)
            check("downstream_deform reads CLI sidecar directly and matches runner pose",
                  ok_direct, "rc=%s stderr=%s" % (pd.returncode, pd.stderr.strip()[:200]))
            pg = subprocess.run([sys.executable, SCRIPT, "--obj", "remeshed.obj",
                                 "--skin", "input.glb", "--mode", "twist",
                                 "--angle-deg", "10"],
                                cwd=run_a, capture_output=True, text=True, encoding="utf-8",
                                errors="replace", env=env_u8)
            check("real rigged .glb rejected as --skin input",
                  pg.returncode == 2 and "glb" in pg.stderr.lower(),
                  "rc=%s stderr=%s" % (pg.returncode, pg.stderr.strip()[:160]))
        else:
            check("rigged runner kept workdir artifacts", False, run_a)
        ps = subprocess.run([sys.executable, runner_script, "--input", rigged_glb_rel,
                             "--bin", cli_bin, "--target-quads", "16",
                             "--modes", "twist", "--angles", "0"],
                            cwd=REPO_ROOT, capture_output=True, text=True, encoding="utf-8",
                            errors="replace", env=env_u8)
        stdout_data = None
        if ps.returncode == 0:
            try:
                stdout_data = strict_loads(ps.stdout)
            except ValueError:
                stdout_data = None
        check("rigged runner stdout is strict JSON (single pose, temp cleanup)",
              ps.returncode == 0 and ps.stderr == ""
              and isinstance(stdout_data, dict) and len(stdout_data.get("poses", [])) == 1
              and stdout_data["poses"][0]["angle_deg"] == 0.0,
              "rc=%s stderr=%s" % (ps.returncode, ps.stderr.strip()[:200]))
        bad_cases = [
            ("missing input", ["--input", os.path.join(tmp, "nope.glb"), "--bin", cli_bin]),
            ("missing bin", ["--input", rigged_glb_rel, "--bin", os.path.join(tmp, "nope.exe")]),
            ("bad mode", ["--input", rigged_glb_rel, "--bin", cli_bin, "--modes", "spin"]),
            ("bad target quads", ["--input", rigged_glb_rel, "--bin", cli_bin, "--target-quads", "0"]),
            ("bad angles", ["--input", rigged_glb_rel, "--bin", cli_bin, "--angles", "15,nan"]),
            ("bad json dir", ["--input", rigged_glb_rel, "--bin", cli_bin, "--modes", "twist",
                              "--angles", "0", "--json", os.path.join(tmp, "no_dir", "x.json")]),
        ]
        for name, extra in bad_cases:
            pe = subprocess.run([sys.executable, runner_script] + extra, cwd=REPO_ROOT,
                                capture_output=True, text=True, encoding="utf-8",
                                errors="replace", env=env_u8)
            check("rigged runner error rc=2: %s" % name,
                  pe.returncode == 2 and "error:" in pe.stderr,
                  "rc=%s stderr=%s" % (pe.returncode, pe.stderr.strip()[:160]))

    # ------------------------------------------------------------------ #
    # 汇总
    # ------------------------------------------------------------------ #
    total = len(_PASSED) + len(_FAILED)
    print("\npassed %d / %d" % (len(_PASSED), total))
    if _SKIPPED:
        print("skipped %d: %s" % (len(_SKIPPED), ", ".join(_SKIPPED)))
    if _FAILED:
        print("FAILED: " + ", ".join(_FAILED))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
