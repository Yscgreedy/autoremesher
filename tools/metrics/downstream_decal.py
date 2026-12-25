#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""下游代理基准：贴花漂移（decal drift）与法线波动/高光波纹代理。

只读评估两类下游质量代理（numpy + 标准库，无渲染器依赖）：

1. `decal_drift` —— 在解析平面 / 圆柱 / 折痕测试块上定义已知的贴花锚点
   （解析参数坐标 (u, v) 与局部正交标架），把锚点映射到输出网格表面，
   相对解析真值测量：
     * 位移：总位移 / 法向位移 / 切向位移（绝对量与相对包围盒对角线量）；
     * 切向旋转：映射微分 J 的最优 2D 旋转角（度）；
     * 尺度漂移：J 的奇异值相对 1 的偏差、面积尺度、各向异性；
     * 法线漂移：输出表面法线与解析法线的夹角（度）。
2. `normal_fluctuation` —— 高光波纹的几何代理：
     * 输出面法线 / 顶点法线相对解析几何法线的 RMS / p95 / max 夹角；
     * 相邻面法线夹角相对解析预测夹角的超额（roughness）；
     * 沿平面 / 圆柱母线（generatrix）等参数线的位置与法线二阶差分残差
       （与解析二阶差分比较，识别高频波纹）。

用法
----
评估已有网格（只读）::

    python tools/metrics/downstream_decal.py evaluate --primitive plane \
        --mesh build/out.obj --json report.json
    python tools/metrics/downstream_decal.py evaluate --primitive cylinder \
        --mesh out.obj --radius 1 --arc-deg 180 --cylinder-height 2

生成合成扰动夹具并评估（可选写出 OBJ 到临时路径）::

    python tools/metrics/downstream_decal.py fixture --primitive plane \
        --resolution 32 --ripple 0.02 --twist 0.0 --jitter 0.0 --json report.json
    python tools/metrics/downstream_decal.py fixture --primitive cylinder \
        --resolution 32 --twist 0.2 --jitter 0.01 --seed 3 --json report.json

`--json -` 把 JSON 写到 stdout（同时不再打印文本摘要）。没有 `--json`
时只打印文本摘要。退出码：0 成功 / 2 输入或参数错误。

口径提醒
--------
* 这是**几何表面**代理：若输出网格与解析表面完全重合，只是面内参数化、
  顶点分布或 UV 不同，贴花锚点映射仍然是恒等（漂移为 0）。它捕捉的是输出
  表面偏离解析形状（波纹/扭曲/抖动）导致的锚点位移、局部标架旋转与尺度变形。
* 法线全部由网格几何重算：面法线取自多边形（Newell 面积向量），顶点法线取
  相邻面面积加权平均；OBJ 自带的 `vn` 不参与计算。
* 折痕（crease）由两片解析平面翼组成。贴合折痕线的共享顶点，其平滑顶点
  法线是两翼平均，会相对任一翼解析法线报出偏差（这是真实的硬边平滑偏差）；
  面法线与贴花锚点不受影响。
* 圆柱解析最近点法线采用"径向 + 轴向"夹取投影：对贴片内部近表面点精确，
  在端部边缘外为近似参考法线。
* 所有量为双精度、确定性（无时间戳/随机计时）；抖动夹具使用固定 seed 的
  PCG64 单位方向噪声，幅值线性缩放，便于单调性对照。

与 #235 `tools/metrics/hard_surface_metrics.py` 的交叉校验（定义差异与重叠边界）
--------------------------------------------------------------------------------
同行交叉校验见 `tools/metrics/test_downstream_crosscheck.py`（同一套
plane / cylinder / crease 解析夹具的理想与正弦法向波纹网格，同时调用本工具与
HSM，记录两工具版本字段并验证恒等与单调方向一致）。两者重叠与差异：

* 重叠：相对解析曲面/圆柱径向的**面法线角偏差（度）**，以及波纹幅值增大时
  读数单调增大；理想平面/圆柱/分离脊线折痕网格下面法线偏差均为 0。
* 参考面不同：本工具始终相对**固定解析基元**的曲面/法线测量位移与偏差
  （所以整体平移会产生 decal 位移与法向漂移）；HSM 平面度对每个输出块做
  PCA 最佳拟合平面，输出 peak_to_valley 与无量纲 ratio_p2v，对平移/整体倾斜
  不变。两者只在“表面偏离理想平面/圆柱”的扰动部分方向一致。
* 聚合不同：本工具 summary 的 face_normal_rms_deg 是全体面相对解析法线的
  RMS；HSM 的 face_normal_deviation_deg 相对块最佳拟合平面（符号对齐）统计
  count/min/p50/p95/max/mean。边界顶点处理也不同：本工具 summary 的
  vertex_normal_rms_deg 排除边界顶点（另报 vertex_normal_all_rms_deg）；HSM
  把闭合圆柱接缝上的边界顶点计入 vertex_normal_deviation_deg，理想多面体
  圆柱上其值为半个中心角（180 / resolution 度）。这是口径差异，不是缺陷。
* 折痕：本工具折痕为脊线沿 y 轴、两翼对称下倾的 V 形（两张翼面 chart，夹具
  默认脊线顶点分离）；HSM 折痕为脊线沿 x 轴、y>=0 一翼水平与 y<0 一翼折下
  fold_deg 的解析定义，并按 y 符号分两个平面块各自拟合。交叉校验对同一网格
  做刚体旋转以匹配两套坐标约定。分离脊线时 HSM 的 crease_alignment/
  crease_band 因无共享输出锐边而不适用；若焊接脊线为共享顶点，本工具平滑
  顶点法线取两翼平均并报出偏差，而 HSM 块内顶点法线只用本块面，交叉校验
  不使用焊接脊线作为公共重叠口径。
* 非重叠：本工具的贴花锚点位移/切向旋转/尺度漂移、参数线二阶差分，以及
  HSM 的 specular ripple Laplacian、crease alignment/band、junction QEF 各自
  独立，不构成公共指标。
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import mesh_metrics as mm  # noqa: E402  (同目录既有 OBJ/CSR 工具，master 上可用)
import mesh_adjacency as ma  # noqa: E402
import downstream_common as dc  # noqa: E402

TOOL_NAME = "downstream_decal"
TOOL_VERSION = 1

DEFINITIONS = {
    "decal_mapping": (
        "Each analytic chart defines a physical (u, v) parametrization with an "
        "orthonormal tangent frame (E_u, E_v, N). Decal anchors are a regular grid "
        "of (u, v) samples per chart. Each anchor point P(u, v) is mapped to the "
        "nearest point q on the output triangle mesh (exact point-triangle query). "
        "Displacement d = q - P is split into normal d.N and tangential components."
    ),
    "decal_tangent_frame": (
        "Around each anchor, analytic neighbors at (u +- eps, v) and (u, v +- eps) "
        "are mapped to the output surface. Central differences give the 2x2 "
        "differential J of the decal mapping expressed in the analytic (E_u, E_v) "
        "basis. Ideal mapping is identity. Tangential rotation is the polar "
        "rotation angle atan2(J10 - J01, J00 + J11) in degrees; scale drift is "
        "max(|sigma1 - 1|, |sigma2 - 1|) from the singular values of J."
    ),
    "normal_conventions": (
        "Angles are in degrees in [0, 180]. Face normals come from Newell/fan "
        "area vectors of the output polygons; vertex normals are area-weighted "
        "averages of incident face normals. Analytic normals come from the "
        "analytic primitive closest point (for crease, any wing at equal nearest "
        "distance is accepted). Boundary vertices have inherently one-sided "
        "vertex normals; the summary uses non-boundary vertices and the "
        "all-vertex statistics are also reported."
    ),
    "highlight_ripple": (
        "Geometric proxies for specular ripple: RMS/p95 face and vertex normal "
        "deviation from analytic normals, adjacent-face dihedral excess over the "
        "analytic predicted dihedral, and second differences along analytic "
        "u/v lines compared with the analytic second differences of P and N. "
        "Line normals are barycentric interpolations of area-weighted vertex "
        "normals at the mapped surface points. Position/normal second-difference "
        "residuals have units 1/length; *_rel multiplies by the primitive bbox "
        "diagonal to make them dimensionless."
    ),
    "lines": (
        "u-direction lines vary u at fixed v; v-direction lines vary v at fixed u. "
        "On a cylinder, v-direction lines are the meridians/generatrices (straight "
        "in the analytic surface) and u-direction lines are circumferential arcs. "
        "Step size is mesh-resolution aware: at least line_step_edges * median "
        "mesh edge length (capped by sample count)."
    ),
    "normalization": (
        "Relative displacement and line residuals divide/multiply by the "
        "primitive analytic bounding-box diagonal (scale_length)."
    ),
}

LIMITATIONS = [
    "Geometry-only proxy: pure in-plane reparameterization, vertex redistribution or UV change on an identical surface yields zero decal drift.",
    "Exported OBJ vn attributes are ignored; normals are recomputed from geometry.",
    "On a crease, shared-vertex smooth vertex normals average both wings and show deviation from any wing normal; face and decal metrics are unaffected.",
    "Cylinder analytic reference normals use clamped radial+axial projection: exact for near-surface points inside the patch, approximate outside rim extremes.",
    "Boundary vertex normals are one-sided averages of incident faces; they are reported separately (all vertices) and excluded from the summary vertex-normal metric.",
    "Line normal second differences use interpolated geometric vertex normals, so a smoothed shared-vertex crease neighborhood is flagged there and in vertex-normal deviation; planar-wing face normals stay exact.",
    "No renderer, BRDF, normal map or UV tangent simulation; highlight ripple is a geometric proxy only.",
    "Exact point-triangle queries are used for anchors/lines; triangle count affects runtime, not the definition of the metric.",
]

DECAL_DIRECTIONS = {
    "summary.decal_displacement_rms_rel": dc.metric("metrics.decal_displacement_rms_rel", "lower", "bbox_diagonal_ratio", 0.0, "decal_drift", "RMS decal anchor displacement / primitive bbox diagonal."),
    "summary.decal_tangential_displacement_rms_rel": dc.metric("metrics.decal_tangential_displacement_rms_rel", "lower", "bbox_diagonal_ratio", 0.0, "decal_drift", "RMS tangential component of decal displacement."),
    "summary.decal_tangential_rotation_rms_deg": dc.metric("metrics.decal_tangential_rotation_rms_deg", "lower", "degree", 0.0, "decal_drift", "RMS in-plane rotation of the decal differential."),
    "summary.decal_scale_max_dev_rms": dc.metric("metrics.decal_scale_max_dev_rms", "lower", "ratio", 0.0, "decal_drift", "RMS max singular-value deviation from scale 1."),
    "summary.decal_normal_drift_rms_deg": dc.metric("metrics.decal_normal_drift_rms_deg", "lower", "degree", 0.0, "decal_drift", "RMS decal normal drift from the analytic normal."),
    "summary.face_normal_rms_deg": dc.metric("metrics.face_normal_rms_deg", "lower", "degree", 0.0, "normal_fluctuation", "RMS face-normal deviation from analytic normal."),
    "summary.face_normal_p95_deg": dc.metric("metrics.face_normal_p95_deg", "lower", "degree", 0.0, "normal_fluctuation", "p95 face-normal deviation from analytic normal."),
    "summary.vertex_normal_rms_deg": dc.metric("metrics.vertex_normal_rms_deg", "lower", "degree", 0.0, "normal_fluctuation", "RMS interior vertex-normal deviation."),
    "summary.vertex_normal_p95_deg": dc.metric("metrics.vertex_normal_p95_deg", "lower", "degree", 0.0, "normal_fluctuation", "p95 interior vertex-normal deviation."),
    "summary.vertex_normal_all_rms_deg": dc.metric("metrics.vertex_normal_all_rms_deg", "lower", "degree", 0.0, "normal_fluctuation", "RMS vertex-normal deviation including boundary vertices."),
    "summary.adjacent_normal_excess_rms_deg": dc.metric("metrics.adjacent_normal_excess_rms_deg", "lower", "degree", 0.0, "normal_fluctuation", "RMS adjacent-face dihedral excess over analytic prediction."),
    "summary.adjacent_normal_excess_p95_deg": dc.metric("metrics.adjacent_normal_excess_p95_deg", "lower", "degree", 0.0, "normal_fluctuation", "p95 adjacent-face dihedral excess."),
    "summary.line_position_second_diff_rel_rms": dc.metric("metrics.line_position_second_diff_rel_rms", "lower", "dimensionless", 0.0, "normal_fluctuation", "RMS relative position second-difference residual along analytic lines."),
    "summary.line_normal_second_diff_rel_rms": dc.metric("metrics.line_normal_second_diff_rel_rms", "lower", "dimensionless", 0.0, "normal_fluctuation", "RMS relative normal second-difference residual along analytic lines."),
}


# ---------------------------------------------------------------------------
# small numeric helpers
# ---------------------------------------------------------------------------

def _unit(v, axis=-1, eps=1e-300):
    v = np.asarray(v, dtype=np.float64)
    n = np.linalg.norm(v, axis=axis, keepdims=True)
    return v / np.maximum(n, eps)


def _angles_deg(u, v):
    u = _unit(u)
    v = _unit(v)
    dot = np.clip(np.einsum("...i,...i->...", u, v), -1.0, 1.0)
    return np.degrees(np.arccos(dot))


def _stats(values):
    arr = np.asarray(values, dtype=np.float64).ravel()
    arr = arr[np.isfinite(arr)]
    if arr.size == 0:
        return {"count": 0, "mean": None, "rms": None, "p95": None, "max": None, "min": None}
    return {
        "count": int(arr.size),
        "mean": float(arr.mean()),
        "rms": float(math.sqrt(float(np.mean(arr * arr)))),
        "p95": float(np.percentile(arr, 95)),
        "max": float(arr.max()),
        "min": float(arr.min()),
    }


def _stat_or_none(block, key="rms"):
    if not block:
        return None
    return block.get(key)


# ---------------------------------------------------------------------------
# analytic primitives
# ---------------------------------------------------------------------------

class PlaneChart:
    kind = "plane"
    name = "plane"

    def __init__(self, width, height):
        self.width = float(width)
        self.height = float(height)
        self.u_span = self.width
        self.v_span = self.height

    def point(self, u, v):
        u, v = np.broadcast_arrays(np.asarray(u, dtype=np.float64), np.asarray(v, dtype=np.float64))
        return np.stack([u - 0.5 * self.width, v - 0.5 * self.height, np.zeros_like(u)], axis=-1)

    def frame(self, u, v):
        u, v = np.broadcast_arrays(np.asarray(u, dtype=np.float64), np.asarray(v, dtype=np.float64))
        shape = u.shape
        eu = np.zeros(shape + (3,), dtype=np.float64)
        ev = np.zeros(shape + (3,), dtype=np.float64)
        n = np.zeros(shape + (3,), dtype=np.float64)
        eu[..., 0] = 1.0
        ev[..., 1] = 1.0
        n[..., 2] = 1.0
        return eu, ev, n

    def closest(self, points):
        p = np.atleast_2d(np.asarray(points, dtype=np.float64))
        x = np.clip(p[:, 0], -0.5 * self.width, 0.5 * self.width)
        y = np.clip(p[:, 1], -0.5 * self.height, 0.5 * self.height)
        q = np.stack([x, y, np.zeros_like(x)], axis=1)
        n = np.zeros_like(q)
        n[:, 2] = 1.0
        d2 = np.sum((p - q) ** 2, axis=1)
        return q, n, d2


class CylinderChart:
    kind = "cylinder"
    name = "cylinder"

    def __init__(self, radius, height, arc_deg):
        self.radius = float(radius)
        self.height = float(height)
        self.arc_deg = float(arc_deg)
        self.arc = math.radians(self.arc_deg)
        self.theta0 = -0.5 * self.arc
        self.u_span = self.radius * self.arc
        self.v_span = self.height

    def point(self, u, v):
        u, v = np.broadcast_arrays(np.asarray(u, dtype=np.float64), np.asarray(v, dtype=np.float64))
        th = self.theta0 + u / self.radius
        z = v - 0.5 * self.height
        return np.stack([self.radius * np.cos(th), self.radius * np.sin(th), z], axis=-1)

    def frame(self, u, v):
        u, v = np.broadcast_arrays(np.asarray(u, dtype=np.float64), np.asarray(v, dtype=np.float64))
        th = self.theta0 + u / self.radius
        c = np.cos(th)
        s = np.sin(th)
        z = np.zeros_like(c)
        eu = np.stack([-s, c, z], axis=-1)
        ev = np.stack([z, z, np.ones_like(c)], axis=-1)
        n = np.stack([c, s, z], axis=-1)
        return eu, ev, n

    def closest(self, points):
        p = np.atleast_2d(np.asarray(points, dtype=np.float64))
        th = np.arctan2(p[:, 1], p[:, 0])
        th = np.clip(th, self.theta0, self.theta0 + self.arc)
        z = np.clip(p[:, 2], -0.5 * self.height, 0.5 * self.height)
        c = np.cos(th)
        s = np.sin(th)
        q = np.stack([self.radius * c, self.radius * s, z], axis=1)
        n = np.stack([c, s, np.zeros_like(c)], axis=1)
        d2 = np.sum((p - q) ** 2, axis=1)
        return q, n, d2


class CreaseWingChart:
    kind = "crease"
    name = ""

    def __init__(self, name, origin, eu, ev, normal, width, length):
        self.name = name
        self.origin = np.asarray(origin, dtype=np.float64)
        self.eu = np.asarray(eu, dtype=np.float64)
        self.ev = np.asarray(ev, dtype=np.float64)
        self.nr = np.asarray(normal, dtype=np.float64)
        self.width = float(width)
        self.length = float(length)
        self.u_span = self.width
        self.v_span = self.length

    def point(self, u, v):
        u, v = np.broadcast_arrays(np.asarray(u, dtype=np.float64), np.asarray(v, dtype=np.float64))
        return self.origin + u[..., None] * self.eu + v[..., None] * self.ev

    def frame(self, u, v):
        u, v = np.broadcast_arrays(np.asarray(u, dtype=np.float64), np.asarray(v, dtype=np.float64))
        shape = u.shape + (3,)
        bshape = u.shape
        eu = np.broadcast_to(self.eu, shape).copy()
        ev = np.broadcast_to(self.ev, shape).copy()
        n = np.broadcast_to(self.nr, shape).copy()
        return eu, ev, n

    def closest(self, points):
        p = np.atleast_2d(np.asarray(points, dtype=np.float64))
        r = p - self.origin
        a = np.clip(r @ self.eu, 0.0, self.width)
        b = np.clip(r @ self.ev, 0.0, self.length)
        q = self.origin + a[:, None] * self.eu + b[:, None] * self.ev
        n = np.broadcast_to(self.nr, q.shape).copy()
        d2 = np.sum((p - q) ** 2, axis=1)
        return q, n, d2


class AnalyticPrimitive:
    def __init__(self, kind, params, charts):
        self.kind = kind
        self.params = dict(params)
        self.charts = list(charts)
        self.scale_length = self._compute_scale()

    def _compute_scale(self):
        pts = []
        for chart in self.charts:
            us = np.linspace(0.0, chart.u_span, 33)
            vs = np.linspace(0.0, chart.v_span, 33)
            U, V = np.meshgrid(us, vs, indexing="xy")
            pts.append(chart.point(U.ravel(), V.ravel()))
        allp = np.concatenate(pts, axis=0)
        lo = allp.min(axis=0)
        hi = allp.max(axis=0)
        return float(np.linalg.norm(hi - lo))

    def closest(self, points):
        """Nearest point over all charts (exact per chart), tie -> first chart."""
        p = np.atleast_2d(np.asarray(points, dtype=np.float64))
        best_q = np.zeros_like(p)
        best_n = np.zeros_like(p)
        best_d2 = np.full(p.shape[0], np.inf, dtype=np.float64)
        best_c = np.zeros(p.shape[0], dtype=np.int64)
        for ci, chart in enumerate(self.charts):
            q, n, d2 = chart.closest(p)
            mask = d2 < best_d2
            if mask.any():
                best_q[mask] = q[mask]
                best_n[mask] = n[mask]
                best_d2[mask] = d2[mask]
                best_c[mask] = ci
        return best_q, best_n, best_d2, best_c

    def normal_error_deg(self, points, observed, cone_tol_rel=1e-9):
        """Angle between observed normals and analytic normal(s) at the closest
        analytic surface points. On a crease, all wings tied for nearest distance
        are accepted (normal cone at the ridge): split hard-edge vertices match
        their own wing; a smoothed shared ridge vertex reports its real average
        deviation from both wings."""
        p = np.atleast_2d(np.asarray(points, dtype=np.float64))
        obs = np.atleast_2d(np.asarray(observed, dtype=np.float64))
        if len(self.charts) == 1:
            _, n, _ = self.charts[0].closest(p)
            return _angles_deg(obs, n)
        dists = []
        normals = []
        for chart in self.charts:
            _, n, d2 = chart.closest(p)
            dists.append(np.sqrt(np.maximum(d2, 0.0)))
            normals.append(n)
        dists = np.stack(dists, axis=0)           # (C, Q)
        dmin = dists.min(axis=0)
        tol = max(float(cone_tol_rel) * self.scale_length, 1e-12)
        out = np.full(p.shape[0], np.inf, dtype=np.float64)
        for ci in range(len(self.charts)):
            valid = dists[ci] <= dmin + tol
            ang = _angles_deg(obs, normals[ci])
            ang = np.where(valid, ang, np.inf)
            out = np.minimum(out, ang)
        return np.where(np.isfinite(out), out, 180.0)

    def to_json(self):
        return {
            "kind": self.kind,
            "params": dict(self.params),
            "charts": [c.name for c in self.charts],
            "scale_length": float(self.scale_length),
        }


def build_primitive(kind, plane_width=2.0, plane_height=2.0, radius=1.0,
                    arc_deg=180.0, cylinder_height=2.0, crease_width=1.5,
                    crease_length=2.0, crease_angle_deg=90.0):
    if kind == "plane":
        if not (np.isfinite(plane_width) and plane_width > 0 and np.isfinite(plane_height) and plane_height > 0):
            raise ValueError("plane width/height must be finite and > 0")
        chart = PlaneChart(plane_width, plane_height)
        return AnalyticPrimitive("plane", {"width": float(plane_width), "height": float(plane_height)}, [chart])
    if kind == "cylinder":
        if not (np.isfinite(radius) and radius > 0):
            raise ValueError("cylinder radius must be finite and > 0")
        if not (np.isfinite(cylinder_height) and cylinder_height > 0):
            raise ValueError("cylinder height must be finite and > 0")
        if not (np.isfinite(arc_deg) and 0 < arc_deg <= 360.0):
            raise ValueError("cylinder arc_deg must be in (0, 360]")
        chart = CylinderChart(radius, cylinder_height, arc_deg)
        return AnalyticPrimitive(
            "cylinder",
            {"radius": float(radius), "height": float(cylinder_height), "arc_deg": float(arc_deg)},
            [chart],
        )
    if kind == "crease":
        if not (np.isfinite(crease_width) and crease_width > 0):
            raise ValueError("crease width must be finite and > 0")
        if not (np.isfinite(crease_length) and crease_length > 0):
            raise ValueError("crease length must be finite and > 0")
        if not (np.isfinite(crease_angle_deg) and 0 < crease_angle_deg < 180):
            raise ValueError("crease angle_deg must be in (0, 180)")
        half = math.radians(0.5 * crease_angle_deg)
        ca, sa = math.cos(half), math.sin(half)
        # Ridge along the y axis at x=0, z=0; both wings slope downward.
        right = CreaseWingChart(
            "wing_right",
            origin=(0.0, -0.5 * crease_length, 0.0),
            eu=(ca, 0.0, -sa),
            ev=(0.0, 1.0, 0.0),
            normal=(sa, 0.0, ca),
            width=crease_width,
            length=crease_length,
        )
        left = CreaseWingChart(
            "wing_left",
            origin=(0.0, 0.5 * crease_length, 0.0),
            eu=(-ca, 0.0, -sa),
            ev=(0.0, -1.0, 0.0),
            normal=(-sa, 0.0, ca),
            width=crease_width,
            length=crease_length,
        )
        return AnalyticPrimitive(
            "crease",
            {"width": float(crease_width), "length": float(crease_length),
             "angle_deg": float(crease_angle_deg)},
            [right, left],
        )
    raise ValueError("unknown primitive: %s" % kind)


# ---------------------------------------------------------------------------
# mesh construction / queries
# ---------------------------------------------------------------------------

def mesh_from_polygons(verts, faces, path="<memory>"):
    m = mm.Mesh()
    m.path = path
    m.verts = np.asarray(verts, dtype=np.float64)
    if m.verts.ndim != 2 or m.verts.shape[1] != 3:
        raise ValueError("verts must be (N, 3)")
    sizes = []
    flat = []
    for f in faces:
        idx = [int(i) for i in f]
        sizes.append(len(idx))
        flat.extend(idx)
    m.face_sizes = np.asarray(sizes, dtype=np.int64)
    starts = np.zeros(m.face_sizes.size + 1, dtype=np.int64)
    np.cumsum(m.face_sizes, out=starts[1:])
    m.face_starts = starts
    m.face_idx = np.asarray(flat, dtype=np.int64)
    m.raw_face_lines = int(len(sizes))
    m.warnings = []
    return m


def write_obj(path, mesh):
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("# downstream_decal synthetic fixture\n")
        for v in mesh.verts:
            fh.write("v %.17g %.17g %.17g\n" % (float(v[0]), float(v[1]), float(v[2])))
        for f in range(mesh.n_faces):
            a, b = int(mesh.face_starts[f]), int(mesh.face_starts[f + 1])
            fh.write("f " + " ".join(str(int(i) + 1) for i in mesh.face_idx[a:b]) + "\n")


def face_geometry(mesh):
    """Polygon face area vectors/normals/centroids (vectorized, n-gon safe)."""
    F = mesh.n_faces
    if F == 0:
        z = np.zeros((0, 3), dtype=np.float64)
        return z, np.zeros((0,), dtype=np.float64), z, z
    tris = mesh.triangles()
    k2 = np.clip(mesh.face_sizes - 2, 0, None)
    face_of_tri = np.repeat(np.arange(F, dtype=np.int64), k2)
    verts = mesh.verts
    if tris.size:
        v0 = verts[tris[:, 0]]
        v1 = verts[tris[:, 1]]
        v2 = verts[tris[:, 2]]
        cr = np.cross(v1 - v0, v2 - v0)
        area_vec = np.zeros((F, 3), dtype=np.float64)
        np.add.at(area_vec, face_of_tri, cr)
        area_vec *= 0.5
    else:
        area_vec = np.zeros((F, 3), dtype=np.float64)
    areas = np.linalg.norm(area_vec, axis=1)
    normals = area_vec / np.maximum(areas[:, None], 1e-300)
    sums = np.zeros((F, 3), dtype=np.float64)
    corner_face = np.repeat(np.arange(F, dtype=np.int64), mesh.face_sizes)
    if mesh.face_idx.size:
        np.add.at(sums, corner_face, verts[mesh.face_idx])
    centroids = sums / np.maximum(mesh.face_sizes[:, None].astype(np.float64), 1.0)
    return normals, areas, centroids, area_vec


def vertex_normals(mesh, area_vec):
    vn = np.zeros((mesh.n_verts, 3), dtype=np.float64)
    if mesh.face_idx.size:
        contrib = np.repeat(area_vec, mesh.face_sizes, axis=0)
        np.add.at(vn, mesh.face_idx, contrib)
    lens = np.linalg.norm(vn, axis=1)
    out = vn / np.maximum(lens[:, None], 1e-300)
    return out, lens


def edge_topology(mesh):
    """Unique undirected edges, boundary/nonmanifold counts, adjacent face pairs."""
    F = mesh.n_faces
    M = int(mesh.face_idx.size)
    Nv = max(mesh.n_verts, 1)
    empty = {
        "lo": np.zeros(0, dtype=np.int64), "hi": np.zeros(0, dtype=np.int64),
        "counts": np.zeros(0, dtype=np.int64), "face_pairs": np.zeros((0, 2), dtype=np.int64),
        "lengths": np.zeros(0, dtype=np.float64), "n_unique": 0,
        "n_boundary": 0, "n_nonmanifold": 0,
    }
    if F == 0 or M == 0:
        return empty
    sizes = mesh.face_sizes
    a, b, corner_face = ma.face_corner_edges(mesh.face_starts, sizes, mesh.face_idx)
    lo, hi, keys = ma.undirected_edge_keys(a, b, Nv)
    order = np.argsort(keys, kind="stable")
    sk = keys[order]
    slo = lo[order]
    shi = hi[order]
    sface = corner_face[order]
    group_start = np.flatnonzero(np.r_[True, sk[1:] != sk[:-1]])
    group_end = np.r_[group_start[1:], sk.size]
    counts = (group_end - group_start).astype(np.int64)
    ulo = slo[group_start]
    uhi = shi[group_start]
    lengths = np.linalg.norm(mesh.verts[ulo] - mesh.verts[uhi], axis=1) if ulo.size else np.zeros(0)

    pair_list = []
    m2 = counts == 2
    if m2.any():
        first = group_start[m2]
        pair_list.append(np.stack([sface[first], sface[first + 1]], axis=1))
    for k in np.flatnonzero(counts > 2):
        s0 = int(group_start[k])
        fs = sface[s0:s0 + int(counts[k])]
        for i in range(len(fs)):
            for j in range(i + 1, len(fs)):
                pair_list.append(np.array([[fs[i], fs[j]]], dtype=np.int64))
    if pair_list:
        face_pairs = np.concatenate(pair_list, axis=0).astype(np.int64)
    else:
        face_pairs = np.zeros((0, 2), dtype=np.int64)
    return {
        "lo": ulo, "hi": uhi, "counts": counts, "face_pairs": face_pairs,
        "lengths": lengths, "n_unique": int(ulo.size),
        "n_boundary": int((counts == 1).sum()),
        "n_nonmanifold": int((counts > 2).sum()),
    }


class SurfaceHit:
    __slots__ = ("q", "distance", "tri", "parent_face", "face_normal", "smooth_normal", "bary")

    def __init__(self, q, distance, tri, parent_face, face_normal, smooth_normal, bary):
        self.q = q
        self.distance = distance
        self.tri = tri
        self.parent_face = parent_face
        self.face_normal = face_normal
        self.smooth_normal = smooth_normal
        self.bary = bary


class MeshQuery:
    """Exact closest-point queries on the triangle fan of an output mesh.

    Precomputes triangle AABBs. For each query, the nearest mesh vertex gives an
    exact upper bound; triangles whose AABB lower bound exceeds it are skipped
    (exact pruning, no approximation)."""

    def __init__(self, mesh, v_normals=None, edges=None):
        self.mesh = mesh
        verts = mesh.verts
        self.verts = verts
        if v_normals is None:
            v_normals, vn_len = vertex_normals(mesh, face_geometry(mesh)[3])
            self.zero_normal_vertices = int((vn_len <= 1e-15).sum())
        else:
            v_normals = np.asarray(v_normals, dtype=np.float64)
            self.zero_normal_vertices = int((np.linalg.norm(v_normals, axis=1) <= 1e-15).sum())
        self.v_normals = v_normals
        tris_all = mesh.triangles()
        sizes = mesh.face_sizes
        k2 = np.clip(sizes - 2, 0, None)
        face_of_tri = np.repeat(np.arange(mesh.n_faces, dtype=np.int64), k2)
        if tris_all.size:
            a = verts[tris_all[:, 0]]
            b = verts[tris_all[:, 1]]
            c = verts[tris_all[:, 2]]
            cr = np.cross(b - a, c - a)
            crn = np.linalg.norm(cr, axis=1)
        else:
            a = np.zeros((0, 3))
            b = np.zeros((0, 3))
            c = np.zeros((0, 3))
            crn = np.zeros((0,))
        valid = np.isfinite(crn) & (crn > 1e-24)
        self.degenerate_triangles = int((~valid).sum())
        self.tri_idx = tris_all[valid] if tris_all.size else np.zeros((0, 3), dtype=np.int64)
        self.parent_face = face_of_tri[valid] if tris_all.size else np.zeros(0, dtype=np.int64)
        self.a = a[valid]
        self.b = b[valid]
        self.c = c[valid]
        if self.a.size:
            self.bbox_min = np.minimum(np.minimum(self.a, self.b), self.c)
            self.bbox_max = np.maximum(np.maximum(self.a, self.b), self.c)
        else:
            self.bbox_min = np.zeros((0, 3))
            self.bbox_max = np.zeros((0, 3))
        self.valid_count = int(self.a.shape[0])
        if verts.shape[0] == 0 or self.valid_count == 0:
            raise ValueError("mesh has no valid triangles")
        # Only vertices referenced by valid triangles are on the query surface
        # and may serve as an exact upper bound for AABB pruning.
        self.used_vertices = np.zeros(verts.shape[0], dtype=bool)
        self.used_vertices[self.tri_idx.ravel()] = True
        if not self.used_vertices.any():
            raise ValueError("mesh has no valid triangles")
        # median edge length over unique mesh edges (polygon edges)
        if edges is None:
            edges = edge_topology(mesh)
        if edges["lengths"].size:
            self.median_edge = float(np.median(edges["lengths"]))
        else:
            self.median_edge = float(np.median(crn[valid])) if valid.any() else 0.0

    def query(self, p):
        p = np.asarray(p, dtype=np.float64).reshape(3)
        dv = self.verts - p
        dv2 = np.einsum("ij,ij->i", dv, dv)
        dv2[~self.used_vertices] = np.inf
        upper = float(np.min(dv2))
        # AABB lower bound per triangle
        dx = np.maximum(np.maximum(self.bbox_min[:, 0] - p[0], 0.0), p[0] - self.bbox_max[:, 0])
        dy = np.maximum(np.maximum(self.bbox_min[:, 1] - p[1], 0.0), p[1] - self.bbox_max[:, 1])
        dz = np.maximum(np.maximum(self.bbox_min[:, 2] - p[2], 0.0), p[2] - self.bbox_max[:, 2])
        lb = dx * dx + dy * dy + dz * dz
        cand = np.flatnonzero(lb <= upper * (1.0 + 1e-12) + 1e-30)
        if cand.size == 0:
            cand = np.arange(self.valid_count, dtype=np.int64)

        best_d2 = np.inf
        best_q = None
        best_tri = -1
        chunk = 32768
        for s0 in range(0, cand.size, chunk):
            idx = cand[s0:s0 + chunk]
            a = self.a[idx]
            b = self.b[idx]
            c = self.c[idx]
            ab = b - a
            ac = c - a
            n = np.cross(ab, ac)
            n2 = np.einsum("ij,ij->i", n, n)
            ap = p - a
            t = np.einsum("ij,ij->i", ap, n) / np.maximum(n2, 1e-300)
            proj = p - t[:, None] * n
            v0 = ab
            v1 = ac
            v2 = proj - a
            d00 = np.einsum("ij,ij->i", v0, v0)
            d01 = np.einsum("ij,ij->i", v0, v1)
            d11 = np.einsum("ij,ij->i", v1, v1)
            d20 = np.einsum("ij,ij->i", v2, v0)
            d21 = np.einsum("ij,ij->i", v2, v1)
            den = d00 * d11 - d01 * d01
            den_safe = np.where(den > 0.0, den, 1.0)
            bw = (d11 * d20 - d01 * d21) / den_safe
            cw = (d00 * d21 - d01 * d20) / den_safe
            aw = 1.0 - bw - cw
            inside = (den > 0.0) & (aw >= -1e-12) & (bw >= -1e-12) & (cw >= -1e-12)

            def seg_q(px, ax, bx, vx):
                e = bx - ax
                ee = np.einsum("ij,ij->i", e, e)
                tt = np.einsum("ij,ij->i", px - ax, e) / np.maximum(ee, 1e-300)
                tt = np.clip(tt, 0.0, 1.0)
                return ax + tt[:, None] * e

            q_ab = seg_q(p, a, b, ab)
            q_bc = seg_q(p, b, c, ac)
            q_ca = seg_q(p, c, a, ac)
            cand_q = np.stack([proj, q_ab, q_bc, q_ca], axis=1)   # (K,4,3)
            d2 = np.sum((cand_q - p[None, None, :]) ** 2, axis=2)  # (K,4)
            d2[:, 0] = np.where(inside, d2[:, 0], np.inf)
            jbest = np.argmin(d2, axis=1)
            row = np.arange(idx.size)
            tri_best_d2 = d2[row, jbest]
            tri_best_q = cand_q[row, jbest, :]
            k = int(np.argmin(tri_best_d2))
            if float(tri_best_d2[k]) < best_d2:
                best_d2 = float(tri_best_d2[k])
                best_q = tri_best_q[k].copy()
                best_tri = int(idx[k])

        tri = best_tri
        ta = self.a[tri]
        tb = self.b[tri]
        tc = self.c[tri]
        v0 = tb - ta
        v1 = tc - ta
        v2 = best_q - ta
        d00 = float(v0 @ v0)
        d01 = float(v0 @ v1)
        d11 = float(v1 @ v1)
        d20 = float(v2 @ v0)
        d21 = float(v2 @ v1)
        den = d00 * d11 - d01 * d01
        if den > 0.0:
            bw = (d11 * d20 - d01 * d21) / den
            cw = (d00 * d21 - d01 * d20) / den
            aw = 1.0 - bw - cw
        else:
            aw, bw, cw = 1.0, 0.0, 0.0
        bary = np.clip(np.array([aw, bw, cw], dtype=np.float64), 0.0, 1.0)
        s = float(bary.sum())
        if s <= 0.0:
            bary = np.array([1.0, 0.0, 0.0])
        else:
            bary /= s
        face_n = _unit(np.cross(v0, v1))
        ids = self.tri_idx[tri]
        smooth = bary[0] * self.v_normals[ids[0]] + bary[1] * self.v_normals[ids[1]] + bary[2] * self.v_normals[ids[2]]
        sn = float(np.linalg.norm(smooth))
        smooth_normal = smooth / sn if sn > 1e-15 else face_n
        return SurfaceHit(best_q, math.sqrt(max(best_d2, 0.0)), tri,
                          int(self.parent_face[tri]), face_n, smooth_normal, bary)


# ---------------------------------------------------------------------------
# decal mapping evaluation
# ---------------------------------------------------------------------------

def evaluate_decal(primitive, query, anchor_grid=5, anchor_margin=0.15, decal_eps=None, details=False):
    if anchor_grid < 2:
        raise ValueError("anchor_grid must be >= 2")
    if not (0.0 < anchor_margin < 0.5):
        raise ValueError("anchor_margin must be in (0, 0.5)")
    if decal_eps is None:
        decal_eps = 1e-3 * min(min(c.u_span, c.v_span) for c in primitive.charts)
    if not (np.isfinite(decal_eps) and decal_eps > 0):
        raise ValueError("decal_eps must be finite and > 0")

    rows = []
    for ci, chart in enumerate(primitive.charts):
        us = np.linspace(anchor_margin * chart.u_span, (1.0 - anchor_margin) * chart.u_span, anchor_grid)
        vs = np.linspace(anchor_margin * chart.v_span, (1.0 - anchor_margin) * chart.v_span, anchor_grid)
        for v in vs:
            for u in us:
                hit = query.query(chart.point(u, v))
                eu, ev, n = chart.frame(u, v)
                eu = np.asarray(eu, dtype=np.float64).reshape(3)
                ev = np.asarray(ev, dtype=np.float64).reshape(3)
                n = np.asarray(n, dtype=np.float64).reshape(3)
                P = np.asarray(chart.point(u, v), dtype=np.float64).reshape(3)
                d = hit.q - P
                d_n = float(d @ n)
                d_t = d - d_n * n
                # local differential of the mapped (u, v) chart
                up = min(u + decal_eps, chart.u_span)
                um = max(u - decal_eps, 0.0)
                vp = min(v + decal_eps, chart.v_span)
                vm = max(v - decal_eps, 0.0)
                du_scale = up - um
                dv_scale = vp - vm
                q_up = query.query(chart.point(up, v)).q if du_scale > 0 else hit.q
                q_um = query.query(chart.point(um, v)).q if du_scale > 0 else hit.q
                q_vp = query.query(chart.point(u, vp)).q if dv_scale > 0 else hit.q
                q_vm = query.query(chart.point(u, vm)).q if dv_scale > 0 else hit.q
                du_vec = (q_up - q_um) / du_scale if du_scale > 0 else np.zeros(3)
                dv_vec = (q_vp - q_vm) / dv_scale if dv_scale > 0 else np.zeros(3)
                j00 = float(du_vec @ eu)
                j10 = float(du_vec @ ev)
                j01 = float(dv_vec @ eu)
                j11 = float(dv_vec @ ev)
                J = np.array([[j00, j01], [j10, j11]], dtype=np.float64)
                sv = np.linalg.svd(J, compute_uv=False)
                s1, s2 = float(sv[0]), float(sv[1])
                rot = math.degrees(math.atan2(j10 - j01, j00 + j11))
                scale_dev = max(abs(s1 - 1.0), abs(s2 - 1.0))
                area_scale = s1 * s2
                isotropic_scale = math.sqrt(max(s1 * s2, 0.0))
                anisotropy = s1 / max(s2, 1e-12)
                ndrift = float(_angles_deg(hit.smooth_normal, n))
                rows.append({
                    "chart": chart.name,
                    "u": float(u), "v": float(v),
                    "disp_total": float(np.linalg.norm(d)),
                    "disp_normal_signed": d_n,
                    "disp_normal_abs": abs(d_n),
                    "disp_tangential": float(np.linalg.norm(d_t)),
                    "normal_drift_deg": ndrift,
                    "tangent_rotation_deg": rot,
                    "scale_dev": scale_dev,
                    "area_scale": area_scale,
                    "isotropic_scale": isotropic_scale,
                    "anisotropy": anisotropy,
                    "s1": s1, "s2": s2,
                })

    scale_ref = float(primitive.scale_length)

    def agg(rs):
        disp = [r["disp_total"] for r in rs]
        disp_n = [r["disp_normal_abs"] for r in rs]
        disp_t = [r["disp_tangential"] for r in rs]
        rot_abs = [abs(r["tangent_rotation_deg"]) for r in rs]
        rot_signed = [r["tangent_rotation_deg"] for r in rs]
        sdev = [r["scale_dev"] for r in rs]
        area_err = [abs(r["area_scale"] - 1.0) for r in rs]
        aniso = [r["anisotropy"] for r in rs]
        iso = [r["isotropic_scale"] for r in rs]
        nd = [r["normal_drift_deg"] for r in rs]
        return {
            "anchor_count": len(rs),
            "displacement": {
                "total": _stats(disp),
                "total_rel": _stats([x / scale_ref for x in disp]),
                "normal_abs": _stats(disp_n),
                "normal_rel": _stats([x / scale_ref for x in disp_n]),
                "normal_signed_mean": float(np.mean([r["disp_normal_signed"] for r in rs])),
                "tangential": _stats(disp_t),
                "tangential_rel": _stats([x / scale_ref for x in disp_t]),
            },
            "normal_drift_deg": _stats(nd),
            "tangential_rotation_deg": {
                "abs": _stats(rot_abs),
                "signed_mean": float(np.mean(rot_signed)),
                "signed_rms": float(math.sqrt(float(np.mean(np.square(rot_signed))))),
            },
            "scale": {
                "max_dev": _stats(sdev),
                "area_scale_dev": _stats(area_err),
                "area_scale_mean": float(np.mean([r["area_scale"] for r in rs])),
                "isotropic_scale_mean": float(np.mean(iso)),
                "anisotropy": _stats(aniso),
            },
        }

    block = {
        "description": "Closest-point decal anchor mapping with local differential frame comparison.",
        "anchor_grid": int(anchor_grid),
        "anchor_margin": float(anchor_margin),
        "eps": float(decal_eps),
        "scale_length": scale_ref,
    }
    block.update(agg(rows))
    if len(primitive.charts) > 1:
        block["by_chart"] = {
            chart.name: agg([r for r in rows if r["chart"] == chart.name])
            for chart in primitive.charts
        }
    if details:
        block["anchors"] = rows
    return block, rows


EDGE_DEPTH_FRACTIONS = (0.025, 0.05, 0.075, 0.10)
EDGE_ALONG_FRACTIONS = tuple(float(x) for x in np.linspace(0.15, 0.85, 9))


def _validate_edge_distance(value):
    if value is not None and not (math.isfinite(value) and value > 0.0):
        raise ValueError("edge-band-max-distance-rel must be finite and > 0")


def evaluate_edge_bands(primitive, query, max_distance_rel):
    _validate_edge_distance(max_distance_rel)
    bands = []
    scale_length = float(primitive.scale_length)
    for chart in primitive.charts:
        for edge in ("u_min", "u_max", "v_min", "v_max"):
            nearest, normal_angles = [], []
            for depth in EDGE_DEPTH_FRACTIONS:
                across = 1.0 - depth if edge.endswith("_max") else depth
                for along in EDGE_ALONG_FRACTIONS:
                    u_fraction, v_fraction = (across, along) if edge.startswith("u_") else (along, across)
                    u, v = u_fraction * chart.u_span, v_fraction * chart.v_span
                    hit = query.query(chart.point(u, v))
                    distance_rel = hit.distance / scale_length
                    nearest.append(distance_rel)
                    _, _, reference_normal = chart.frame(u, v)
                    if (distance_rel <= max_distance_rel
                            and np.isfinite(hit.smooth_normal).all()
                            and np.linalg.norm(hit.smooth_normal) > 1e-15):
                        normal_angles.append(float(_angles_deg(hit.smooth_normal, reference_normal)))
            bands.append({
                "chart": chart.name,
                "edge": edge,
                "sample_count": len(nearest),
                "matched_count": len(normal_angles),
                "matched_fraction": len(normal_angles) / len(nearest),
                "nearest_distance_rel": _stats(nearest),
                "matched_normal_drift_deg": _stats(normal_angles),
            })
    return {
        "basis": "analytic_chart_rectangle",
        "depth_fractions": list(EDGE_DEPTH_FRACTIONS),
        "along_fractions": list(EDGE_ALONG_FRACTIONS),
        "max_distance_rel": float(max_distance_rel),
        "scale_length": scale_length,
        "bands": bands,
    }


# ---------------------------------------------------------------------------
# normal fluctuation / highlight ripple evaluation
# ---------------------------------------------------------------------------

def _line_residuals(chart, direction, fixed_fracs, line_margin, n_samples, query):
    """Second-difference residuals along analytic lines of one chart."""
    span = chart.u_span if direction == "u" else chart.v_span
    lo = line_margin * span
    hi = (1.0 - line_margin) * span
    if hi <= lo:
        return None
    ts = np.linspace(lo, hi, n_samples)
    h = float(ts[1] - ts[0]) if n_samples > 1 else 0.0
    res_pos = []
    res_nrm = []
    ana_pos = []
    ana_nrm = []
    if h <= 0:
        return None
    for frac in fixed_fracs:
        if direction == "u":
            us = ts
            vs = np.full_like(ts, frac * chart.v_span)
        else:
            us = np.full_like(ts, frac * chart.u_span)
            vs = ts
        P = np.asarray(chart.point(us, vs), dtype=np.float64)
        N = np.asarray(chart.frame(us, vs)[2], dtype=np.float64)
        qs = np.empty_like(P)
        ns = np.empty_like(P)
        for i in range(n_samples):
            hit = query.query(P[i])
            qs[i] = hit.q
            ns[i] = hit.smooth_normal
        d2q = qs[2:] - 2.0 * qs[1:-1] + qs[:-2]
        d2p = P[2:] - 2.0 * P[1:-1] + P[:-2]
        d2n = ns[2:] - 2.0 * ns[1:-1] + ns[:-2]
        d2N = N[2:] - 2.0 * N[1:-1] + N[:-2]
        res_pos.append(np.linalg.norm(d2q - d2p, axis=1) / (h * h))
        res_nrm.append(np.linalg.norm(d2n - d2N, axis=1) / (h * h))
        ana_pos.append(np.linalg.norm(d2p, axis=1) / (h * h))
        ana_nrm.append(np.linalg.norm(d2N, axis=1) / (h * h))
    return {
        "step": h,
        "samples_per_line": int(n_samples),
        "lines": int(len(fixed_fracs)),
        "position": np.concatenate(res_pos),
        "normal": np.concatenate(res_nrm),
        "analytic_position": np.concatenate(ana_pos),
        "analytic_normal": np.concatenate(ana_nrm),
    }


def evaluate_normals(primitive, mesh, query, face_geo, vn_info, frame_info,
                     line_samples=17, line_step_edges=3.0, line_margin=0.1):
    if line_samples < 5:
        raise ValueError("line_samples must be >= 5")
    if not (0.0 <= line_margin < 0.5):
        raise ValueError("line_margin must be in [0, 0.5)")
    face_normals, face_areas, face_centroids, _ = face_geo
    v_normals, vn_len = vn_info
    scale_ref = float(primitive.scale_length)
    mesh_diag = max(float(np.linalg.norm(mesh.verts.max(axis=0) - mesh.verts.min(axis=0))), 1e-30) if mesh.n_verts else 1.0
    area_eps = 1e-14 * max(mesh_diag * mesh_diag, 1e-30)
    valid_faces = face_areas > area_eps
    if valid_faces.any():
        face_dev = primitive.normal_error_deg(face_centroids[valid_faces], face_normals[valid_faces])
    else:
        face_dev = np.zeros(0, dtype=np.float64)
    valid_verts = vn_len > 1e-15
    if valid_verts.any():
        vert_dev = primitive.normal_error_deg(mesh.verts[valid_verts], v_normals[valid_verts])
    else:
        vert_dev = np.zeros(0, dtype=np.float64)

    edges = frame_info["edges"]
    boundary_mask = np.zeros(mesh.n_verts, dtype=bool)
    if edges["counts"].size:
        b_edges = edges["counts"] == 1
        if b_edges.any():
            boundary_mask[edges["lo"][b_edges]] = True
            boundary_mask[edges["hi"][b_edges]] = True
    interior_verts = valid_verts & (~boundary_mask)
    if interior_verts.any():
        interior_dev = primitive.normal_error_deg(mesh.verts[interior_verts], v_normals[interior_verts])
    else:
        interior_dev = np.zeros(0, dtype=np.float64)
    pairs = edges["face_pairs"]
    if pairs.size:
        ok = valid_faces[pairs[:, 0]] & valid_faces[pairs[:, 1]]
        f1 = pairs[ok, 0]
        f2 = pairs[ok, 1]
        obs = _angles_deg(face_normals[f1], face_normals[f2])
        _, ana_n1, _, _ = primitive.closest(face_centroids[f1])
        _, ana_n2, _, _ = primitive.closest(face_centroids[f2])
        predicted = _angles_deg(ana_n1, ana_n2)
        excess = np.maximum(0.0, obs - predicted)
    else:
        obs = np.zeros(0)
        predicted = np.zeros(0)
        excess = np.zeros(0)

    # ---- line second differences (mesh-resolution-aware sampling) ----------
    edge_median = float(frame_info["median_edge"])
    lines_by_chart = {}
    pooled = {"u": [], "v": []}
    for chart in primitive.charts:
        chart_block = {}
        for direction in ("u", "v"):
            span = chart.u_span if direction == "u" else chart.v_span
            base_range = (1.0 - 2.0 * line_margin) * span
            target_h = max(base_range / (line_samples - 1), line_step_edges * edge_median)
            if target_h <= 0:
                n = line_samples
            else:
                n = int(math.floor(base_range / target_h)) + 1
                n = max(5, min(int(line_samples), n))
            fixed = (0.25, 0.5, 0.75)
            res = _line_residuals(chart, direction, fixed, line_margin, n, query)
            if res is None:
                chart_block[direction] = {"count": 0}
                continue
            pooled[direction].append(res)
            chart_block[direction] = {
                "step": float(res["step"]),
                "samples_per_line": int(res["samples_per_line"]),
                "lines": int(res["lines"]),
                "interior_samples": int(res["position"].size),
                "position_residual": _stats(res["position"]),
                "position_residual_rel": _stats(res["position"] * scale_ref),
                "normal_residual": _stats(res["normal"]),
                "normal_residual_rel": _stats(res["normal"] * scale_ref),
                "analytic_position_d2": _stats(res["analytic_position"]),
                "analytic_normal_d2": _stats(res["analytic_normal"]),
            }
        lines_by_chart[chart.name] = chart_block

    def combine(direction_list):
        if not direction_list:
            return {"count": 0}
        pos = np.concatenate([x["position"] for x in direction_list])
        nrm = np.concatenate([x["normal"] for x in direction_list])
        ap = np.concatenate([x["analytic_position"] for x in direction_list])
        an = np.concatenate([x["analytic_normal"] for x in direction_list])
        return {
            "interior_samples": int(pos.size),
            "position_residual": _stats(pos),
            "position_residual_rel": _stats(pos * scale_ref),
            "normal_residual": _stats(nrm),
            "normal_residual_rel": _stats(nrm * scale_ref),
            "analytic_position_d2": _stats(ap),
            "analytic_normal_d2": _stats(an),
        }

    summary_lines = {
        "u": combine(pooled["u"]),
        "v": combine(pooled["v"]),
        "all": combine(pooled["u"] + pooled["v"]),
    }

    block = {
        "description": "Face/vertex normal deviation from analytic normals, adjacent dihedral excess, and line second differences.",
        "face_normal_deviation_deg": _stats(face_dev),
        "vertex_normal_deviation_deg": _stats(vert_dev),
        "vertex_normal_interior_deviation_deg": _stats(interior_dev),
        "adjacent_normal": {
            "face_pairs": int(obs.size),
            "observed_dihedral_deg": _stats(obs),
            "analytic_dihedral_deg": _stats(predicted),
            "excess_deg": _stats(excess),
        },
        "line_second_diff": {
            "definition": "Residuals of discrete second differences of mapped output positions/normals vs analytic P/N along u and v lines, divided by step^2; *_rel = * primitive bbox diagonal.",
            "by_chart": lines_by_chart,
            "summary": summary_lines,
        },
        "counts": {
            "valid_faces": int(valid_faces.sum()),
            "degenerate_faces": int((~valid_faces).sum()),
            "valid_vertex_normals": int(valid_verts.sum()),
            "zero_vertex_normals": int((~valid_verts).sum()),
            "boundary_vertices": int((valid_verts & boundary_mask).sum()),
            "interior_vertex_normals": int(interior_verts.sum()),
            "adjacent_face_pairs": int(obs.size),
        },
    }
    raw = {
        "face_dev": face_dev,
        "vert_dev": vert_dev,
        "interior_dev": interior_dev,
        "excess": excess,
        "line_pos": np.concatenate([x["position"] for x in pooled["u"] + pooled["v"]]) if (pooled["u"] or pooled["v"]) else np.zeros(0),
        "line_nrm": np.concatenate([x["normal"] for x in pooled["u"] + pooled["v"]]) if (pooled["u"] or pooled["v"]) else np.zeros(0),
    }
    return block, raw


# ---------------------------------------------------------------------------
# fixture generation
# ---------------------------------------------------------------------------

def build_fixture_mesh(primitive, resolution=32, ripple=0.0, ripple_cycles=1.5,
                       twist=0.0, jitter=0.0, seed=0):
    resolution = int(resolution)
    if resolution < 2:
        raise ValueError("resolution must be >= 2")
    for name, val in (("ripple", ripple), ("ripple_cycles", ripple_cycles),
                      ("twist", twist), ("jitter", jitter)):
        if not np.isfinite(val):
            raise ValueError("%s must be finite" % name)
    if ripple_cycles <= 0:
        raise ValueError("ripple_cycles must be > 0")

    all_verts = []
    all_faces = []
    offset = 0
    for chart in primitive.charts:
        nu = nv = resolution
        us = np.linspace(0.0, chart.u_span, nu + 1)
        vs = np.linspace(0.0, chart.v_span, nv + 1)
        U, V = np.meshgrid(us, vs, indexing="xy")
        uf = U.ravel()
        vf = V.ravel()
        P = np.asarray(chart.point(uf, vf), dtype=np.float64)
        Eu, Ev, N = chart.frame(uf, vf)
        a = uf / chart.u_span
        b = vf / chart.v_span
        if ripple != 0.0:
            w = ripple * np.sin(2.0 * math.pi * ripple_cycles * a) * np.sin(2.0 * math.pi * ripple_cycles * b)
            P = P + w[:, None] * N
        if twist != 0.0:
            su, sv = chart.u_span, chart.v_span
            center = np.asarray(chart.point(np.array([0.5 * su]), np.array([0.5 * sv])), dtype=np.float64).reshape(3)
            Euc, Evc, Nc = chart.frame(0.5 * su, 0.5 * sv)
            Euc = np.asarray(Euc, dtype=np.float64).reshape(3)
            Evc = np.asarray(Evc, dtype=np.float64).reshape(3)
            Nc = np.asarray(Nc, dtype=np.float64).reshape(3)
            r = P - center
            du_axis = r @ Euc
            vcomp = r @ Evc
            ncomp = r @ Nc
            phi = twist * (2.0 * a - 1.0)
            v2 = vcomp * np.cos(phi) - ncomp * np.sin(phi)
            n2 = vcomp * np.sin(phi) + ncomp * np.cos(phi)
            P = center + du_axis[:, None] * Euc + v2[:, None] * Evc + n2[:, None] * Nc
        all_verts.append(P)
        faces = []
        for j in range(nv):
            for i in range(nu):
                i0 = j * (nu + 1) + i
                i1 = i0 + 1
                i2 = i0 + (nu + 1) + 1
                i3 = i0 + (nu + 1)
                faces.append((offset + i0, offset + i1, offset + i2, offset + i3))
        all_faces.extend(faces)
        offset += P.shape[0]
    verts = np.concatenate(all_verts, axis=0)
    if jitter != 0.0:
        rng = np.random.default_rng(int(seed))
        dirs = rng.standard_normal(verts.shape)
        lens = np.linalg.norm(dirs, axis=1, keepdims=True)
        dirs = dirs / np.maximum(lens, 1e-300)
        verts = verts + float(jitter) * dirs
    return mesh_from_polygons(verts, all_faces)


# ---------------------------------------------------------------------------
# report assembly
# ---------------------------------------------------------------------------

def evaluate_mesh(primitive, mesh, source, anchor_grid=5, anchor_margin=0.15,
                  decal_eps=None, line_samples=17, line_step_edges=3.0,
                  line_margin=0.1, details=False, *, edge_band_max_distance_rel=None):
    _validate_edge_distance(edge_band_max_distance_rel)
    if mesh.n_faces == 0 or mesh.n_verts == 0:
        raise ValueError("mesh has no faces/vertices")
    face_geo = face_geometry(mesh)
    v_normals, vn_len = vertex_normals(mesh, face_geo[3])
    edges = edge_topology(mesh)
    quant = MeshQuery(mesh, v_normals=v_normals, edges=edges)
    query = quant
    decal_block, _rows = evaluate_decal(
        primitive, query, anchor_grid=anchor_grid, anchor_margin=anchor_margin,
        decal_eps=decal_eps, details=details,
    )
    frame_info = {"edges": edges, "median_edge": quant.median_edge}
    normals_block, raw = evaluate_normals(
        primitive, mesh, query, face_geo, (v_normals, vn_len), frame_info,
        line_samples=line_samples, line_step_edges=line_step_edges,
        line_margin=line_margin,
    )
    bbox_diag = float(np.linalg.norm(mesh.verts.max(axis=0) - mesh.verts.min(axis=0))) if mesh.n_verts else 0.0
    area_total = float(face_geo[1].sum())
    mesh_block = {
        "vertices": int(mesh.n_verts),
        "faces": int(mesh.n_faces),
        "triangles": int(mesh.triangles().shape[0]),
        "valid_query_triangles": int(quant.valid_count),
        "degenerate_triangles": int(quant.degenerate_triangles),
        "surface_area": area_total,
        "bbox_diag": bbox_diag,
        "median_edge_length": float(quant.median_edge),
        "edges_unique": int(edges["n_unique"]),
        "edges_boundary": int(edges["n_boundary"]),
        "edges_nonmanifold": int(edges["n_nonmanifold"]),
        "warnings": list(getattr(mesh, "warnings", [])) + (
            ["%d degenerate query triangles skipped" % quant.degenerate_triangles]
            if quant.degenerate_triangles else []
        ),
    }
    summary = {
        "decal_displacement_rms_rel": _stat_or_none(decal_block["displacement"]["total_rel"]),
        "decal_tangential_displacement_rms_rel": _stat_or_none(decal_block["displacement"]["tangential_rel"]),
        "decal_tangential_rotation_rms_deg": _stat_or_none(decal_block["tangential_rotation_deg"]["abs"]),
        "decal_scale_max_dev_rms": _stat_or_none(decal_block["scale"]["max_dev"]),
        "decal_normal_drift_rms_deg": _stat_or_none(decal_block["normal_drift_deg"]),
        "face_normal_rms_deg": _stat_or_none(normals_block["face_normal_deviation_deg"]),
        "face_normal_p95_deg": _stat_or_none(normals_block["face_normal_deviation_deg"], "p95"),
        "vertex_normal_rms_deg": _stat_or_none(normals_block["vertex_normal_interior_deviation_deg"] if normals_block["counts"]["interior_vertex_normals"] else normals_block["vertex_normal_deviation_deg"]),
        "vertex_normal_p95_deg": _stat_or_none(normals_block["vertex_normal_interior_deviation_deg"] if normals_block["counts"]["interior_vertex_normals"] else normals_block["vertex_normal_deviation_deg"], "p95"),
        "vertex_normal_all_rms_deg": _stat_or_none(normals_block["vertex_normal_deviation_deg"]),
        "adjacent_normal_excess_rms_deg": _stat_or_none(normals_block["adjacent_normal"]["excess_deg"]),
        "adjacent_normal_excess_p95_deg": _stat_or_none(normals_block["adjacent_normal"]["excess_deg"], "p95"),
        "line_position_second_diff_rel_rms": _stat_or_none(normals_block["line_second_diff"]["summary"]["all"]["position_residual_rel"]),
        "line_normal_second_diff_rel_rms": _stat_or_none(normals_block["line_second_diff"]["summary"]["all"]["normal_residual_rel"]),
    }
    report = {
        "tool": TOOL_NAME,
        "version": TOOL_VERSION,
        "input": source,
        "primitive": primitive.to_json(),
        "mesh": mesh_block,
        "decal_drift": decal_block,
        "normal_fluctuation": normals_block,
        "summary": summary,
        "definitions": DEFINITIONS,
        "limitations": LIMITATIONS,
    }
    parameters = {
        "anchor_grid": int(anchor_grid),
        "anchor_margin": float(anchor_margin),
        "decal_eps": None if decal_eps is None else float(decal_eps),
        "line_samples": int(line_samples),
        "line_step_edges": float(line_step_edges),
        "line_margin": float(line_margin),
        "details": bool(details),
    }
    if edge_band_max_distance_rel is not None:
        parameters["edge_band_max_distance_rel"] = float(edge_band_max_distance_rel)
        report["decal_edge_bands"] = evaluate_edge_bands(primitive, query, edge_band_max_distance_rel)
    return dc.finalize_success(
        report,
        tool=TOOL_NAME,
        version=TOOL_VERSION,
        input=source,
        parameters=parameters,
        metrics=summary,
        definitions=DEFINITIONS,
        limitations=LIMITATIONS,
        directions=DECAL_DIRECTIONS,
        warnings=list(mesh_block["warnings"]),
    )


def _fmt(x, sig=6):
    if x is None:
        return "-"
    if isinstance(x, (int, np.integer)):
        return str(int(x))
    xf = float(x)
    if not math.isfinite(xf):
        return str(xf)
    if xf == 0.0:
        return "0"
    ax = abs(xf)
    if ax >= 1e5 or ax < 1e-4:
        return ("%." + str(sig - 1) + "e") % xf
    return ("%." + str(sig) + "g") % xf


def format_summary(report):
    lines = []
    inp = report.get("input", {})
    if inp.get("kind") == "mesh":
        name = inp.get("file", "?")
    else:
        name = "fixture"
    lines.append("[downstream_decal] primitive=%s input=%s (%d verts, %d faces)" % (
        report["primitive"]["kind"], name, report["mesh"]["vertices"], report["mesh"]["faces"]))
    s = report["summary"]
    lines.append("  decal drift : disp_rms_rel=%s tang_disp_rms_rel=%s tang_rot_rms_deg=%s scale_dev_rms=%s normal_drift_rms_deg=%s" % (
        _fmt(s["decal_displacement_rms_rel"]), _fmt(s["decal_tangential_displacement_rms_rel"]),
        _fmt(s["decal_tangential_rotation_rms_deg"]), _fmt(s["decal_scale_max_dev_rms"]),
        _fmt(s["decal_normal_drift_rms_deg"])))
    lines.append("  normals     : face_rms/p95=%s/%s deg  vertex_rms/p95=%s/%s deg  adjacent_excess_rms/p95=%s/%s deg" % (
        _fmt(s["face_normal_rms_deg"]), _fmt(s["face_normal_p95_deg"]),
        _fmt(s["vertex_normal_rms_deg"]), _fmt(s["vertex_normal_p95_deg"]),
        _fmt(s["adjacent_normal_excess_rms_deg"]), _fmt(s["adjacent_normal_excess_p95_deg"])))
    lines.append("  line ripple : pos_second_diff_rel_rms=%s normal_second_diff_rel_rms=%s" % (
        _fmt(s["line_position_second_diff_rel_rms"]), _fmt(s["line_normal_second_diff_rel_rms"])))
    for band in report.get("decal_edge_bands", {}).get("bands", []):
        lines.append("  chart edge  : %s/%s matched=%d/%d normal_drift_rms_deg=%s" % (
            band["chart"], band["edge"], band["matched_count"], band["sample_count"],
            _fmt(band["matched_normal_drift_deg"]["rms"])))
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def _add_primitive_args(p):
    p.add_argument("--primitive", choices=("plane", "cylinder", "crease"), required=True,
                   help="analytic test primitive")
    p.add_argument("--plane-width", type=float, default=2.0, help="plane width (u extent)")
    p.add_argument("--plane-height", type=float, default=2.0, help="plane height (v extent)")
    p.add_argument("--radius", type=float, default=1.0, help="cylinder radius")
    p.add_argument("--arc-deg", type=float, default=180.0, help="cylinder arc span in degrees")
    p.add_argument("--cylinder-height", type=float, default=2.0, help="cylinder axial height")
    p.add_argument("--crease-width", type=float, default=1.5, help="crease wing width")
    p.add_argument("--crease-length", type=float, default=2.0, help="crease ridge length")
    p.add_argument("--crease-angle-deg", type=float, default=90.0,
                   help="dihedral angle between crease wing planes (0,180)")


def _add_eval_args(p):
    p.add_argument("--anchor-grid", type=int, default=5,
                   help="decal anchor grid per chart axis (default 5)")
    p.add_argument("--anchor-margin", type=float, default=0.15,
                   help="decal anchor margin fraction (default 0.15)")
    p.add_argument("--edge-band-max-distance-rel", type=float, metavar="RATIO",
                   help="opt in to analytic chart edge bands; max eligible match distance / reference bbox diagonal")
    p.add_argument("--decal-eps", type=float, default=None,
                   help="finite-difference step in chart units (default 1e-3 * min chart span)")
    p.add_argument("--line-samples", type=int, default=17,
                   help="max samples per analytic line (default 17)")
    p.add_argument("--line-step-edges", type=float, default=3.0,
                   help="min line step in median mesh edges (default 3.0)")
    p.add_argument("--line-margin", type=float, default=0.1,
                   help="line sampling margin fraction (default 0.1)")
    p.add_argument("--details", action="store_true",
                   help="include per-anchor decal rows in JSON")
    p.add_argument("--json", default="", metavar="PATH",
                   help="write JSON report to PATH; '-' writes JSON to stdout")
    p.add_argument("--quiet", action="store_true", help="suppress text summary")


def _primitive_from_args(opts):
    return build_primitive(
        opts.primitive,
        plane_width=opts.plane_width, plane_height=opts.plane_height,
        radius=opts.radius, arc_deg=opts.arc_deg,
        cylinder_height=opts.cylinder_height,
        crease_width=opts.crease_width, crease_length=opts.crease_length,
        crease_angle_deg=opts.crease_angle_deg,
    )


def _write_json(report, path):
    text = json.dumps(report, indent=2, sort_keys=True, ensure_ascii=False, allow_nan=False) + "\n"
    if path == "-":
        sys.stdout.write(text)
        sys.stdout.flush()
    else:
        parent = os.path.dirname(os.path.abspath(path))
        if parent and not os.path.isdir(parent):
            os.makedirs(parent, exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)


def _emit_error(code, message, opts=None):
    payload = dc.error_envelope(
        TOOL_NAME, TOOL_VERSION, code, message,
        definitions=DEFINITIONS,
        limitations=LIMITATIONS,
        directions=DECAL_DIRECTIONS,
    )
    if opts is not None and getattr(opts, "json", "") not in ("", "-"):
        try:
            _write_json(payload, opts.json)
        except OSError:
            pass
    sys.stdout.write(dc.json_text(payload))
    sys.stdout.flush()


def build_arg_parser():
    parser = argparse.ArgumentParser(
        prog="downstream_decal.py",
        description="Read-only decal drift + normal fluctuation / highlight ripple proxy benchmark "
                    "(analytic plane/cylinder/crease fixtures, numeric only).",
    )
    sub = parser.add_subparsers(dest="command")
    ev = sub.add_parser("evaluate", help="evaluate an existing output mesh against an analytic primitive")
    _add_primitive_args(ev)
    ev.add_argument("--mesh", required=True, help="output OBJ mesh (read-only)")
    _add_eval_args(ev)
    fx = sub.add_parser("fixture", help="build a perturbed analytic fixture in memory and evaluate it")
    _add_primitive_args(fx)
    fx.add_argument("--resolution", type=int, default=32, help="grid cells per chart direction (default 32)")
    fx.add_argument("--ripple", type=float, default=0.0, help="normal ripple amplitude (default 0)")
    fx.add_argument("--ripple-cycles", type=float, default=1.5,
                    help="ripple cycles across each chart span (default 1.5)")
    fx.add_argument("--twist", type=float, default=0.0,
                    help="twist angle in radians at chart ends around local u axis (default 0)")
    fx.add_argument("--jitter", type=float, default=0.0,
                    help="per-vertex jitter amplitude (default 0)")
    fx.add_argument("--seed", type=int, default=0, help="RNG seed for jitter (default 0)")
    fx.add_argument("--write-obj", default="", metavar="PATH",
                    help="optionally write the perturbed fixture OBJ to PATH")
    _add_eval_args(fx)
    return parser


def main(argv=None):
    parser = build_arg_parser()
    opts = parser.parse_args(argv)
    if not opts.command:
        parser.print_help(sys.stderr)
        sys.stderr.write("downstream_decal: no subcommand\n")
        _emit_error("invalid_arguments", "no subcommand", opts)
        return 2
    try:
        _validate_edge_distance(opts.edge_band_max_distance_rel)
        primitive = _primitive_from_args(opts)
        if opts.command == "evaluate":
            path = opts.mesh
            if not os.path.isfile(path):
                sys.stderr.write("downstream_decal: mesh not found: %s\n" % path)
                _emit_error("input_not_found", "mesh not found: %s" % path, opts)
                return 2
            mesh = mm.load_obj(path, quiet=True)
            source = {"kind": "mesh", "file": os.path.basename(path)}
            report = evaluate_mesh(
                primitive, mesh, source,
                anchor_grid=opts.anchor_grid, anchor_margin=opts.anchor_margin,
                decal_eps=opts.decal_eps, line_samples=opts.line_samples,
                line_step_edges=opts.line_step_edges, line_margin=opts.line_margin,
                details=opts.details, edge_band_max_distance_rel=opts.edge_band_max_distance_rel,
            )
        else:
            params = {
                "resolution": int(opts.resolution),
                "ripple": float(opts.ripple),
                "ripple_cycles": float(opts.ripple_cycles),
                "twist": float(opts.twist),
                "jitter": float(opts.jitter),
                "seed": int(opts.seed),
            }
            mesh = build_fixture_mesh(primitive, **params)
            if opts.write_obj:
                write_obj(opts.write_obj, mesh)
            source = {"kind": "fixture", "parameters": params}
            report = evaluate_mesh(
                primitive, mesh, source,
                anchor_grid=opts.anchor_grid, anchor_margin=opts.anchor_margin,
                decal_eps=opts.decal_eps, line_samples=opts.line_samples,
                line_step_edges=opts.line_step_edges, line_margin=opts.line_margin,
                details=opts.details, edge_band_max_distance_rel=opts.edge_band_max_distance_rel,
            )
    except (ValueError, OSError) as exc:
        sys.stderr.write("downstream_decal: %s\n" % exc)
        code = "io_error" if isinstance(exc, OSError) else "invalid_input"
        _emit_error(code, str(exc), opts)
        return 2
    if opts.json:
        _write_json(report, opts.json)
    if not opts.quiet and opts.json != "-":
        print(format_summary(report))
    return 0


if __name__ == "__main__":
    sys.exit(main())
