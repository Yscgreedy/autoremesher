#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""downstream_decal x hard_surface_metrics (#235) 交叉校验（纯标准库 + numpy）。

运行（仓库根目录）::

    PYTHONUTF8=1 python tools/metrics/test_downstream_crosscheck.py

目的
----
在同一套解析夹具（plane / cylinder / crease）的理想网格与扰动网格上，同时调用
`tools/metrics/downstream_decal.py` 与 `tools/metrics/hard_surface_metrics.py`，
验证两者的读数口径在重叠范围内一致：

* 理想网格：两者的法线误差 / 平面度指标为 0 或解析值；
      - plane / crease: 面法线与块平面度均为 0；
      - cylinder: 面法线偏差为 0、径向偏差为 0；HSM 的
        vertex_normal_deviation_deg 把闭合接缝上的边界顶点算进来，其解析值
        是半个中心角 180 / resolution (deg)，downstream_decal 的 summary 则
        排除边界顶点（另外报告 vertex_normal_all_rms_deg）。交叉校验同时锁住
        这两个行为，避免把“边界口径差异”误判成 bug。
* 扰动幅值（解析法向 sin*sin 波纹）单调增大时，两者的读数一致增大；
* 平面与折痕上的指标响应方向一致；
* 结果中记录两工具的版本字段（downstream_decal 的 tool/version，
  hard_surface_metrics 的 tool/schema_version），并在测试末尾把可复算的
  `[cross_check]` JSON（含全部夹具参数、版本与读数序列）打到 stdout。

共享夹具与坐标系
----------------
夹具统一由 downstream_decal.build_fixture_mesh 生成，扰动为沿解析曲面法向的
正弦波纹（ripple_cycles=2，固定 resolution=16，确定性、无随机）：

* plane: 2x2、z=0 平面；两边坐标/参数完全一致
  （downstream: plane_width=2, plane_height=2；HSM: primitive="plane"）。
* cylinder: 半径 1、高 2、弧长 360 度、轴向 z、中心原点；两边坐标一致
  （downstream: radius=1, arc_deg=360, cylinder_height=2；HSM: radius=1,
  axis="z", center=[0,0,0]）。
* crease: downstream_decal 的折痕是“脊线沿 y 轴、两翼对称下倾的 V 形”，
  HSM 的折痕是“脊线沿 x 轴、一翼水平另一翼折下 fold_deg”的解析定义。
  因此对 crease 把同一份网格做刚体旋转（交换 x/y 后绕 x 轴旋转 +angle/2）
  得到 HSM 坐标系下的同一几何体：downstream 用原网格 + 原解析基元，HSM 用
  旋转后的同一网格 + primitive="crease"。刚体旋转不改变距离/角度/平面度，
  所以比较的仍是同一扰动夹具。交叉校验使用双翼在脊线处顶点分离的网格，
  HSM 的 crease_alignment/crease_band 因没有共享锐边而不适用（这不在重叠
  范围内）；法线波动与平面度仍可比较。

两者定义差异与重叠边界（也见 downstream_decal.py 模块 docstring）
------------------------------------------------------------------
* 重叠：plane/cylinder/crease 上相对解析曲面的面法线角偏差（度），以及
  波纹幅值增大时的单调响应；理想网格上均为 0（cylinder 边界顶点除外，见上）。
* 参考面不同：downstream_decal 始终相对**固定解析基元**的法线与曲面测量
  （因此平移/偏移会产生 decal 位移）；HSM 的平面度用每个输出块的**最佳拟合
  平面**（PCA/SVD），对平移与倾斜不变，输出峰谷值 peak_to_valley 与
  无量纲 ratio_p2v。两者只在“表面偏离平面/圆柱”的重叠部分方向一致。
* 聚合不同：downstream_decal.summary 的 face_normal_rms_deg 是全体面相对
  解析法线的 RMS；HSM 的 face_normal_deviation_deg 是相对块最佳拟合平面
  （符号对齐后）的 count/min/p50/p95/max/mean，不是 RMS。节点法线还受各自
  边界处理影响（见 cylinder 的 seam 顶点）。
* 折痕：downstream 的解析折痕是两片平面翼、共享脊线在几何上顶点分离；
  HSM 按 y>=0 / y<0 分成两个平面块并各自拟合平面。二者在分离脊线夹具上
  理想网格均为 0；若把脊线焊接为共享顶点，downstream 的顶点法线会取两翼
  平均（报告平滑偏差），HSM 的块内顶点法线只用该块的面（不报两翼平均），
  这属于口径差异而非缺陷，交叉校验不使用焊接脊线。
* HSM 额外提供 specular ripple Laplacian、crease alignment/band、junction QEF；
  downstream_decal 额外提供贴花锚点位移/切向旋转/尺度、参数线二阶差分等，
  这些不属于本交叉校验的公共重叠集。

注意：本测试不改动 #235 口径，也不依赖 QuadriFlow 或任何质量门。
"""

from __future__ import annotations

import copy
import json
import math
import os
import sys
import traceback

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import downstream_decal as dd  # noqa: E402
import hard_surface_metrics as hsm  # noqa: E402

RESOLUTION = 16
RIPPLE_CYCLES = 2
CREASE_ANGLE_DEG = 60.0
CREASE_WIDTH = 1.0
CREASE_LENGTH = 2.0
PLANE_WIDTH = 2.0
PLANE_HEIGHT = 2.0
CYLINDER_RADIUS = 1.0
CYLINDER_HEIGHT = 2.0
AMPLITUDES = (0.01, 0.02, 0.04)
KINDS = ("plane", "cylinder", "crease")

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


def _faces_of(mesh):
    faces = []
    for f in range(mesh.n_faces):
        a = int(mesh.face_starts[f])
        b = int(mesh.face_starts[f + 1])
        faces.append([int(i) for i in mesh.face_idx[a:b]])
    return faces


def _crease_to_hsm_verts(verts, angle_deg):
    """Rigid transform: swap x/y, then rotate about +x by angle/2.

    downstream_decal crease: ridge along y, symmetric V with half-angle
    angle/2 below horizontal. HSM crease: ridge along x, y>=0 wing horizontal
    and y<0 wing folded down by angle. The transform maps one convention to
    the other exactly (distance/angle preserving).
    """
    half = math.radians(0.5 * float(angle_deg))
    c, s = math.cos(half), math.sin(half)
    v = np.asarray(verts, dtype=np.float64)
    x = v[:, 0]
    y = v[:, 1]
    z = v[:, 2]
    out = np.empty_like(v)
    out[:, 0] = y
    out[:, 1] = x * c - z * s
    out[:, 2] = x * s + z * c
    return out


def build_shared_fixture(kind, amplitude=0.0, resolution=RESOLUTION):
    """Build one perturbed analytic fixture and return it in both tools' form.

    Returns (dd_primitive, dd_mesh, hsm_core, hsm_primitive, hsm_params).
    For plane/cylinder dd_mesh and hsm_core share identical vertices/faces.
    For crease hsm_core holds the rigidly rotated copy of the same mesh.
    """
    amp = float(amplitude)
    if kind == "plane":
        prim = dd.build_primitive("plane", plane_width=PLANE_WIDTH, plane_height=PLANE_HEIGHT)
        mesh = dd.build_fixture_mesh(prim, resolution=resolution, ripple=amp, ripple_cycles=RIPPLE_CYCLES)
        core = hsm.MeshCore(np.array(mesh.verts, copy=True), _faces_of(mesh))
        return prim, mesh, core, "plane", {"radius": 1.0}
    if kind == "cylinder":
        prim = dd.build_primitive("cylinder", radius=CYLINDER_RADIUS, arc_deg=360.0,
                                  cylinder_height=CYLINDER_HEIGHT)
        mesh = dd.build_fixture_mesh(prim, resolution=resolution, ripple=amp, ripple_cycles=RIPPLE_CYCLES)
        core = hsm.MeshCore(np.array(mesh.verts, copy=True), _faces_of(mesh))
        return prim, mesh, core, "cylinder", {
            "radius": CYLINDER_RADIUS, "axis": "z", "center": [0.0, 0.0, 0.0],
        }
    if kind == "crease":
        prim = dd.build_primitive("crease", crease_width=CREASE_WIDTH, crease_length=CREASE_LENGTH,
                                  crease_angle_deg=CREASE_ANGLE_DEG)
        mesh = dd.build_fixture_mesh(prim, resolution=resolution, ripple=amp, ripple_cycles=RIPPLE_CYCLES)
        hsm_verts = _crease_to_hsm_verts(mesh.verts, CREASE_ANGLE_DEG)
        core = hsm.MeshCore(hsm_verts, _faces_of(mesh))
        return prim, mesh, core, "crease", {}
    raise ValueError("unknown fixture kind: %s" % kind)


def evaluate_pair(kind, amplitude, resolution=RESOLUTION):
    prim, dd_mesh, hsm_core, hsm_primitive, hsm_overrides = build_shared_fixture(
        kind, amplitude=amplitude, resolution=resolution,
    )
    source = {
        "kind": "fixture",
        "file": "crosscheck_%s" % kind,
        "parameters": {
            "fixture": "shared_downstream_crosscheck",
            "amplitude": float(amplitude),
            "resolution": int(resolution),
            "ripple_cycles": RIPPLE_CYCLES,
        },
    }
    dd_report = dd.evaluate_mesh(prim, dd_mesh, source)
    params = copy.deepcopy(hsm.DEFAULT_PARAMS)
    params.update(hsm_overrides)
    hsm_report = hsm.evaluate_report(hsm_core, primitive=hsm_primitive, params=params)
    return dd_report, hsm_report


def extract_readings(kind, dd_report, hsm_report):
    ds = dd_report["summary"]
    hm = hsm_report["metrics"]
    out = {
        "downstream_decal": {
            "face_normal_rms_deg": ds["face_normal_rms_deg"],
            "vertex_normal_rms_deg": ds["vertex_normal_rms_deg"],
            "vertex_normal_all_rms_deg": ds["vertex_normal_all_rms_deg"],
            "decal_normal_drift_rms_deg": ds["decal_normal_drift_rms_deg"],
            "decal_displacement_rms_rel": ds["decal_displacement_rms_rel"],
            "line_normal_second_diff_rel_rms": ds["line_normal_second_diff_rel_rms"],
        },
        "hard_surface_metrics": {},
    }
    if kind == "cylinder":
        cyl = hm["normal_fluctuation"]["cylinder"]
        out["hard_surface_metrics"].update({
            "radial_deviation_abs_max": cyl["radial_deviation_abs"]["max"],
            "face_normal_deviation_deg_max": cyl["face_normal_deviation_deg"]["max"],
            "vertex_normal_deviation_deg_max": cyl["vertex_normal_deviation_deg"]["max"],
            "specular_ripple_proxy_max": cyl["specular_ripple_proxy"]["max"],
        })
    else:
        pl = hm["planarity"]
        pn = hm["normal_fluctuation"]["planar"]
        out["hard_surface_metrics"].update({
            "planarity_ratio_p2v_max": pl["ratio_p2v"]["max"],
            "planarity_peak_to_valley_max": pl["peak_to_valley"]["max"],
            "face_normal_deviation_deg_max": pn["face_normal_deviation_deg"]["max"],
            "vertex_normal_deviation_deg_max": pn["vertex_normal_deviation_deg"]["max"],
            "specular_ripple_proxy_max": pn["specular_ripple_proxy"]["max"],
        })
    return out


def build_crosscheck(resolution=RESOLUTION):
    data = {
        "fixture": {
            "source": "downstream_decal.build_fixture_mesh",
            "resolution": int(resolution),
            "ripple_cycles": RIPPLE_CYCLES,
            "amplitudes": [0.0] + list(AMPLITUDES),
            "plane": {"width": PLANE_WIDTH, "height": PLANE_HEIGHT},
            "cylinder": {"radius": CYLINDER_RADIUS, "height": CYLINDER_HEIGHT, "arc_deg": 360.0},
            "crease": {
                "angle_deg": CREASE_ANGLE_DEG,
                "width": CREASE_WIDTH,
                "length": CREASE_LENGTH,
                "hsm_rigid_transform": "swap x/y, rotate +angle/2 about x",
            },
        },
        "tool_versions": {},
        "series": {},
    }
    for kind in KINDS:
        rows = []
        for amp in data["fixture"]["amplitudes"]:
            dd_report, hsm_report = evaluate_pair(kind, amp, resolution=resolution)
            if not data["tool_versions"]:
                data["tool_versions"] = {
                    "downstream_decal": {
                        "tool": dd_report["tool"],
                        "version": dd_report["version"],
                    },
                    "hard_surface_metrics": {
                        "tool": hsm_report["tool"],
                        "schema_version": hsm_report["schema_version"],
                    },
                }
            rows.append({
                "amplitude": float(amp),
                "readings": extract_readings(kind, dd_report, hsm_report),
            })
        data["series"][kind] = rows
    return data


def _strictly_increasing(vals):
    if any(v is None or not math.isfinite(float(v)) for v in vals):
        return False
    return all(float(vals[i]) < float(vals[i + 1]) for i in range(len(vals) - 1))


def _order_consistent(a, b):
    """True if two equal-length finite sequences induce the same pairwise order."""
    if len(a) != len(b) or len(a) < 2:
        return False
    for i in range(len(a)):
        for j in range(i + 1, len(a)):
            da = float(a[i]) < float(a[j])
            db = float(b[i]) < float(b[j])
            if da != db:
                return False
            if float(a[i]) == float(a[j]) or float(b[i]) == float(b[j]):
                return False
    return True


def check_versions_and_schema(data):
    tv = data["tool_versions"]
    check("versions: downstream_decal tool name", tv["downstream_decal"]["tool"] == dd.TOOL_NAME == "downstream_decal")
    check("versions: downstream_decal version field",
          isinstance(tv["downstream_decal"]["version"], int) and
          tv["downstream_decal"]["version"] == dd.TOOL_VERSION,
          str(tv["downstream_decal"]))
    check("versions: hard_surface_metrics tool name",
          tv["hard_surface_metrics"]["tool"] == hsm.TOOL_NAME == "hard_surface_metrics")
    check("versions: hard_surface_metrics schema_version field",
          isinstance(tv["hard_surface_metrics"]["schema_version"], str) and
          tv["hard_surface_metrics"]["schema_version"] == hsm.SCHEMA_VERSION,
          str(tv["hard_surface_metrics"]))
    check("versions: two tool version records present",
          set(tv.keys()) == {"downstream_decal", "hard_surface_metrics"})
    # all readings finite and JSON-serializable without NaN
    try:
        text = json.dumps(data, sort_keys=True, allow_nan=False, ensure_ascii=False)
        ok = len(text) > 0
    except Exception as exc:  # noqa: BLE001
        ok = False
        text = str(exc)
    check("schema: cross_check JSON serializable (allow_nan=False)", ok, str(text)[:200])
    ok = True
    for kind in KINDS:
        check("schema: %s has ideal + perturbation rows" % kind,
              len(data["series"][kind]) == len(AMPLITUDES) + 1 and
              data["series"][kind][0]["amplitude"] == 0.0)
        for row in data["series"][kind]:
            for tool in ("downstream_decal", "hard_surface_metrics"):
                block = row["readings"][tool]
                if not block:
                    ok = False
                for key, val in block.items():
                    if val is None or not isinstance(val, (int, float)) or not math.isfinite(float(val)):
                        ok = False
    check("schema: all cross_check readings finite numbers", ok)


def check_ideal_identity(data):
    rows = {kind: data["series"][kind][0]["readings"] for kind in KINDS}
    for kind in KINDS:
        check("ideal %s: amplitude row is 0" % kind, data["series"][kind][0]["amplitude"] == 0.0)

    # plane: both tools report exactly zero normal error and zero planarity.
    d = rows["plane"]["downstream_decal"]
    h = rows["plane"]["hard_surface_metrics"]
    check("ideal plane: dd face normal RMS == 0", d["face_normal_rms_deg"] < 1e-9, fmt(d["face_normal_rms_deg"]))
    check("ideal plane: dd vertex normal RMS == 0", d["vertex_normal_rms_deg"] < 1e-9, fmt(d["vertex_normal_rms_deg"]))
    check("ideal plane: dd decal normal drift == 0",
          d["decal_normal_drift_rms_deg"] < 1e-9, fmt(d["decal_normal_drift_rms_deg"]))
    check("ideal plane: dd decal displacement == 0",
          d["decal_displacement_rms_rel"] < 1e-12, fmt(d["decal_displacement_rms_rel"]))
    check("ideal plane: hsm planarity ratio == 0",
          h["planarity_ratio_p2v_max"] < 1e-12, fmt(h["planarity_ratio_p2v_max"]))
    check("ideal plane: hsm planarity peak_to_valley == 0",
          h["planarity_peak_to_valley_max"] < 1e-12, fmt(h["planarity_peak_to_valley_max"]))
    check("ideal plane: hsm face normal deviation == 0",
          h["face_normal_deviation_deg_max"] < 1e-9, fmt(h["face_normal_deviation_deg_max"]))
    check("ideal plane: hsm vertex normal deviation == 0",
          h["vertex_normal_deviation_deg_max"] < 1e-9, fmt(h["vertex_normal_deviation_deg_max"]))
    check("ideal plane: hsm specular ripple proxy == 0",
          h["specular_ripple_proxy_max"] < 1e-12, fmt(h["specular_ripple_proxy_max"]))

    # crease: split ridge, flat wings in both tools' analytic conventions.
    d = rows["crease"]["downstream_decal"]
    h = rows["crease"]["hard_surface_metrics"]
    check("ideal crease: dd face normal RMS == 0", d["face_normal_rms_deg"] < 1e-9, fmt(d["face_normal_rms_deg"]))
    check("ideal crease: dd vertex normal RMS == 0", d["vertex_normal_rms_deg"] < 1e-9, fmt(d["vertex_normal_rms_deg"]))
    check("ideal crease: dd decal drift at nearest-map floor",
          d["decal_normal_drift_rms_deg"] < 1e-5, fmt(d["decal_normal_drift_rms_deg"]))
    check("ideal crease: dd decal displacement ~ 0",
          d["decal_displacement_rms_rel"] < 1e-12, fmt(d["decal_displacement_rms_rel"]))
    check("ideal crease: hsm planarity ratio == 0",
          h["planarity_ratio_p2v_max"] < 1e-12, fmt(h["planarity_ratio_p2v_max"]))
    check("ideal crease: hsm planarity peak_to_valley == 0",
          h["planarity_peak_to_valley_max"] < 1e-12, fmt(h["planarity_peak_to_valley_max"]))
    # A normalized dot for the analytically flat crease wings can land
    # just below 1.0 depending on the BLAS kernel. acos amplifies that
    # roundoff near 1: a one-epsilon dot error is already ~1.2e-6 degrees.
    # Allow eight float64 epsilons for the norm/transform/dot operations.
    angular_roundoff = math.degrees(math.acos(1.0 - 8.0 * np.finfo(np.float64).eps))
    check("ideal crease: hsm face normal deviation within float64 roundoff",
          0.0 <= h["face_normal_deviation_deg_max"] <= angular_roundoff, fmt(h["face_normal_deviation_deg_max"]))
    check("ideal crease: hsm vertex normal deviation within float64 roundoff",
          0.0 <= h["vertex_normal_deviation_deg_max"] <= angular_roundoff, fmt(h["vertex_normal_deviation_deg_max"]))
    check("ideal crease: hsm specular ripple proxy == 0",
          h["specular_ripple_proxy_max"] < 1e-12, fmt(h["specular_ripple_proxy_max"]))

    # cylinder: faceted chord mesh; face normals are exact, radial deviation 0.
    d = rows["cylinder"]["downstream_decal"]
    h = rows["cylinder"]["hard_surface_metrics"]
    check("ideal cylinder: dd face normal RMS == 0", d["face_normal_rms_deg"] < 1e-9, fmt(d["face_normal_rms_deg"]))
    check("ideal cylinder: dd interior vertex normal RMS == 0",
          d["vertex_normal_rms_deg"] < 1e-9, fmt(d["vertex_normal_rms_deg"]))
    check("ideal cylinder: dd boundary seam normals reported separately",
          d["vertex_normal_all_rms_deg"] > 0.1, fmt(d["vertex_normal_all_rms_deg"]))
    check("ideal cylinder: dd decal drift bounded by chord faceting",
          d["decal_normal_drift_rms_deg"] < 0.1, fmt(d["decal_normal_drift_rms_deg"]))
    check("ideal cylinder: dd decal displacement bounded by chord faceting",
          d["decal_displacement_rms_rel"] < 0.01, fmt(d["decal_displacement_rms_rel"]))
    check("ideal cylinder: hsm radial deviation == 0",
          h["radial_deviation_abs_max"] < 1e-12, fmt(h["radial_deviation_abs_max"]))
    check("ideal cylinder: hsm face normal deviation == 0 up to float noise",
          h["face_normal_deviation_deg_max"] < 1e-4, fmt(h["face_normal_deviation_deg_max"]))
    check("ideal cylinder: hsm specular ripple proxy == 0",
          h["specular_ripple_proxy_max"] < 1e-12, fmt(h["specular_ripple_proxy_max"]))
    expected_boundary_deg = 180.0 / float(RESOLUTION)
    check("ideal cylinder: hsm vertex normal deviation == half central angle (seam boundary)",
          approx(h["vertex_normal_deviation_deg_max"], expected_boundary_deg, 1e-6),
          "%s vs analytic %s" % (fmt(h["vertex_normal_deviation_deg_max"]), fmt(expected_boundary_deg)))


def check_perturbation_monotonic(data):
    for kind in KINDS:
        rows = data["series"][kind][1:]  # positive amplitudes only
        amps = [r["amplitude"] for r in rows]
        check("monotonic %s: amplitudes ascending" % kind,
              all(amps[i] < amps[i + 1] for i in range(len(amps) - 1)), str(amps))
        dd_block = [r["readings"]["downstream_decal"] for r in rows]
        hsm_block = [r["readings"]["hard_surface_metrics"] for r in rows]

        dd_keys = [
            "face_normal_rms_deg", "vertex_normal_rms_deg",
            "decal_normal_drift_rms_deg", "decal_displacement_rms_rel",
            "line_normal_second_diff_rel_rms",
        ]
        for key in dd_keys:
            vals = [b[key] for b in dd_block]
            check("monotonic %s: dd %s strictly increases" % (kind, key),
                  _strictly_increasing(vals), " -> ".join(fmt(v) for v in vals))

        if kind == "cylinder":
            hsm_keys = [
                "radial_deviation_abs_max", "face_normal_deviation_deg_max",
                "vertex_normal_deviation_deg_max", "specular_ripple_proxy_max",
            ]
        else:
            hsm_keys = [
                "planarity_ratio_p2v_max", "planarity_peak_to_valley_max",
                "face_normal_deviation_deg_max", "vertex_normal_deviation_deg_max",
                "specular_ripple_proxy_max",
            ]
        for key in hsm_keys:
            vals = [b[key] for b in hsm_block]
            check("monotonic %s: hsm %s strictly increases" % (kind, key),
                  _strictly_increasing(vals), " -> ".join(fmt(v) for v in vals))

        dd_norm = [b["face_normal_rms_deg"] for b in dd_block]
        hsm_norm = [b["face_normal_deviation_deg_max"] for b in hsm_block]
        check("monotonic %s: dd/hsm normal error orders agree" % kind,
              _order_consistent(dd_norm, hsm_norm),
              "%s vs %s" % ([fmt(v) for v in dd_norm], [fmt(v) for v in hsm_norm]))
        dd_drift = [b["decal_normal_drift_rms_deg"] for b in dd_block]
        if kind == "cylinder":
            hsm_shape = [b["radial_deviation_abs_max"] for b in hsm_block]
            label = "hsm radial deviation"
        else:
            hsm_shape = [b["planarity_ratio_p2v_max"] for b in hsm_block]
            label = "hsm planarity ratio"
        check("monotonic %s: dd normal drift / %s orders agree" % (kind, label),
              _order_consistent(dd_drift, hsm_shape),
              "%s vs %s" % ([fmt(v) for v in dd_drift], [fmt(v) for v in hsm_shape]))


def check_plane_crease_direction(data):
    # Both tools must respond in the same direction on the two planar primitives
    # and rank crease and plane the same way at every positive amplitude.
    for idx in range(1, len(data["series"]["plane"])):
        plane = data["series"]["plane"][idx]
        crease = data["series"]["crease"][idx]
        amp = plane["amplitude"]
        check("direction: plane/crease amplitude align at %s" % fmt(amp),
              approx(plane["amplitude"], crease["amplitude"], 0.0))
        pd = plane["readings"]["downstream_decal"]
        ph = plane["readings"]["hard_surface_metrics"]
        cd = crease["readings"]["downstream_decal"]
        ch = crease["readings"]["hard_surface_metrics"]
        ideal_p = data["series"]["plane"][0]["readings"]
        ideal_c = data["series"]["crease"][0]["readings"]
        for label, cur, ideal in (
            ("plane dd face", pd, ideal_p["downstream_decal"]),
            ("plane hsm face", ph, ideal_p["hard_surface_metrics"]),
            ("crease dd face", cd, ideal_c["downstream_decal"]),
            ("crease hsm face", ch, ideal_c["hard_surface_metrics"]),
        ):
            field = "face_normal_rms_deg" if "dd" in label else "face_normal_deviation_deg_max"
            check("direction: %s increases at amp %s" % (label, fmt(amp)),
                  cur[field] > ideal[field], "%s -> %s" % (fmt(ideal[field]), fmt(cur[field])))
        dd_diff = cd["face_normal_rms_deg"] - pd["face_normal_rms_deg"]
        hsm_diff = ch["face_normal_deviation_deg_max"] - ph["face_normal_deviation_deg_max"]
        check("direction: crease-vs-plane sign agrees (dd vs hsm) at amp %s" % fmt(amp),
              (dd_diff > 0 and hsm_diff > 0) or (dd_diff < 0 and hsm_diff < 0),
              "dd %.9g hsm %.9g" % (dd_diff, hsm_diff))
        check("direction: crease exceeds plane for both tools at amp %s" % fmt(amp),
              dd_diff > 0 and hsm_diff > 0,
              "dd %.9g hsm %.9g" % (dd_diff, hsm_diff))
        dd_planar_diff = cd["decal_normal_drift_rms_deg"] - pd["decal_normal_drift_rms_deg"]
        hsm_planar_diff = ch["planarity_ratio_p2v_max"] - ph["planarity_ratio_p2v_max"]
        check("direction: planarity/normal response agrees on plane vs crease at amp %s" % fmt(amp),
              dd_planar_diff > 0 and hsm_planar_diff > 0,
              "dd %.9g hsm %.9g" % (dd_planar_diff, hsm_planar_diff))


def check_repeatability(data):
    # Independent re-evaluation must reproduce the recorded readings exactly
    # (deterministic JSON, no timestamps/randomness).
    for kind in ("plane", "crease"):
        recorded = data["series"][kind][2]["readings"]  # amplitude 0.02
        dd_a, hsm_a = evaluate_pair(kind, data["series"][kind][2]["amplitude"])
        dd_b, hsm_b = evaluate_pair(kind, data["series"][kind][2]["amplitude"])
        again = extract_readings(kind, dd_a, hsm_a)
        again_b = extract_readings(kind, dd_b, hsm_b)
        check("repeatability %s: matches recorded cross_check readings" % kind,
              json.dumps(again, sort_keys=True, allow_nan=False) ==
              json.dumps(recorded, sort_keys=True, allow_nan=False))
        check("repeatability %s: repeated evaluation byte-identical" % kind,
              json.dumps(again, sort_keys=True, allow_nan=False) ==
              json.dumps(again_b, sort_keys=True, allow_nan=False))
        dd_json_a = json.dumps(dd_a, sort_keys=True, allow_nan=False)
        dd_json_b = json.dumps(dd_b, sort_keys=True, allow_nan=False)
        hsm_json_a = json.dumps(hsm_a, sort_keys=True, allow_nan=False)
        hsm_json_b = json.dumps(hsm_b, sort_keys=True, allow_nan=False)
        check("repeatability %s: dd full report JSON identical" % kind, dd_json_a == dd_json_b)
        check("repeatability %s: hsm full report JSON identical" % kind, hsm_json_a == hsm_json_b)


def main():
    try:
        data = build_crosscheck()
    except Exception as exc:  # noqa: BLE001
        print("FAIL  build_crosscheck raised %s: %s" % (type(exc).__name__, exc))
        traceback.print_exc()
        return 1
    tests = [
        ("versions_and_schema", check_versions_and_schema),
        ("ideal_identity", check_ideal_identity),
        ("perturbation_monotonic", check_perturbation_monotonic),
        ("plane_crease_direction", check_plane_crease_direction),
        ("repeatability", check_repeatability),
    ]
    for name, fn in tests:
        try:
            fn(data)
        except Exception as exc:  # noqa: BLE001
            _FAILED.append(name)
            print("FAIL  %s raised %s: %s" % (name, type(exc).__name__, exc))
            traceback.print_exc()
    print("[cross_check] " + json.dumps(data, sort_keys=True, allow_nan=False, ensure_ascii=False))
    print("passed %d / %d" % (len(_PASSED), len(_PASSED) + len(_FAILED)))
    return 1 if _FAILED else 0


if __name__ == "__main__":
    sys.exit(main())

