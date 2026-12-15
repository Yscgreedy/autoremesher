#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AutoRemesher UV 下游与烘焙误差代理评测（纯标准库 + numpy）。

只读解析 OBJ 的 v / vt / vn / f（支持 v/vt/vn、v//vn、n 边形、负索引、首尾重复顶点），
输出 JSON：UV 拉伸、texel density 分布/方差、UV 缝识别与缝对齐/边界特征、
固定分辨率的烘焙误差代理（法线/颜色），以及固定分辨率跨 UV 缝连续性
（缝两侧最近邻 texel 的法线夹角与 baseColor 残差跳变）。

用法:
    python tools/metrics/downstream_uvbake.py MESH.obj [--json OUT.json]
        [--resolution 512] [--sharp-angle 45] [--uv-tol 1e-6]

说明（诚实口径）:
* 烘焙部分明确是**代理**，不是完整的高模到低模光栅化/光线投射烘焙：
  在固定 R x R 的 UV 图集上光栅化 UV 三角形，在每个被覆盖 texel 中心重建 3D 点，
  比较 (a) 角点法线（OBJ vn，缺失时用面积加权顶点法线）重心插值 vs 三角形几何法线，
  和 (b) 顶点采样的解析程序化颜色重心插值 vs 同一 3D 点的解析参考颜色。
* 缝连续性同样是代理：对每条内部流形 UV 缝（共享同一条 3D 边、两端 UV 失配超过
  uv_tol 的相邻两面），在共享 3D 边上取 t=0.25/0.5/0.75 三个采样点，在缝两侧
  各自包含该边的扇形三角形上选重建 3D 位置最近的已覆盖 texel；比较两侧 texel 的
  烘焙法线夹角（度）与 baseColor 残差（烘焙色-解析参考色）的 L∞ 跳变。理想值为 0。
  边界边、非流形边（>2 面）与缺少完整 UV 的面不参与；某一侧没有相邻三角形或
  已覆盖 texel 的缝边跳过并计数；UV 重叠时每个 texel 只保留首个命中，可能使该侧
  没有 texel。固定分辨率下两侧 texel 中心不一定落在同一 3D 点，因此连续曲面通常
  只是接近 0，除非没有缝边（空真 0）或两侧源数据完全一致。
* 输出完全确定（无时间戳/耗时），同一输入同一参数逐字节一致（路径字段除外）。
* 不解析材质/贴图，不模拟 mipmap、接缝膨胀(dilation)/gutter 回填、双线性过滤、
  切线空间法线贴图传递；因此缝连续性读数不代表做了 dilation 后的最终贴图。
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

import downstream_common as dc  # noqa: E402

TOOL_NAME = "downstream_uvbake"
TOOL_VERSION = 2
SEAM_SAMPLE_T = (0.25, 0.5, 0.75)

COLOR_FIELD_FORMULA = (
    "x=(p-bbox_min)/bbox_diag; "
    "c0=0.5+0.5*sin(2*pi*(1.5*x0+0.10)); "
    "c1=0.5+0.5*sin(2*pi*(1.5*x1+0.30)); "
    "c2=0.5+0.5*cos(2*pi*(1.5*x2+0.20))"
)
BAKE_PROXY_DEFINITION = (
    "PROXY ONLY: fixed-resolution (R x R) UV atlas rasterization over [0,1]^2; "
    "per covered texel center, reconstruct the 3D surface point by barycentric "
    "interpolation and compare (a) barycentrically interpolated corner normals "
    "(OBJ vn, or area-weighted vertex normals when vn is absent) against the "
    "triangle geometric normal (angle error in degrees), and (b) barycentrically "
    "interpolated colors sampled at the three triangle vertices against an "
    "analytic procedural color field evaluated at the 3D point. It does not "
    "raycast a high-poly reference, does not do tangent-space normal transfer, "
    "and does not model mipmapping, seam dilation or texture filtering."
)
SEAM_CONTINUITY_DEFINITION = (
    "PROXY ONLY at fixed resolution R: for each interior manifold UV seam edge "
    "(two mapped faces share a 3D edge, its endpoint UVs differ by > uv_tol), "
    "sample the shared 3D edge at t in {0.25, 0.5, 0.75}; on each side find the "
    "fan triangle containing that edge and pick its covered texel whose "
    "reconstructed 3D point is nearest the sample (tie-break: lowest atlas flat "
    "index). Unique (side-A, side-B) texel pairs per edge are compared: "
    "normal_jump_deg is the unsigned angle in degrees between the normalized baked "
    "corner-interpolated normals (zero interpolation falls back to the triangle "
    "geometric normal); normal_error_jump_deg is the absolute difference of the "
    "per-texel normal error angles (baked normal vs triangle geometric normal); "
    "base_color_error_jump is the max-abs RGB difference between bake residuals "
    "(baked procedural color minus analytic reference color at each texel's own "
    "3D point), with base_color_error_jump_l2 its RGB Euclidean norm; "
    "base_color_raw_jump is the max-abs RGB difference of raw baked colors. "
    "Ideal primary jumps are 0. Boundary edges (1 face), non-manifold edges (>2 "
    "faces) and faces without complete UVs are excluded; a seam edge lacking a "
    "unique adjacent fan triangle, or lacking covered texels on one/both sides, "
    "is skipped and counted. Overlapping UVs keep the first raster hit per texel "
    "and can remove a side's texels. No seam dilation/bleed/gutter fill, bilinear "
    "filtering, mipmapping or tangent-space transfer is modeled. At fixed "
    "resolution the paired texel centers need not land on the same 3D point, so a "
    "continuous cut surface is near (not algebraically) 0; with no seam edges the "
    "distribution is vacuous zero."
)
REPORT_LIMITATIONS = [
    "BAKE PROXY ONLY: fixed-resolution UV atlas rasterization, not high-poly "
    "raycast baking, tangent-space normal-map transfer, mipmapping or texture filtering.",
    "SEAM CONTINUITY DOES NOT MODEL SEAM DILATION/GUTTER FILL: only texel centers "
    "already covered inside UV islands are compared; padding pixels, bleed and "
    "post-bake blur/dilation can change a real production seam.",
    "Cross-seam correspondence uses distinct covered texels per side; overlapping "
    "UVs keep the first raster hit and boundary/non-manifold/unmapped elements are "
    "excluded and reported as skipped counts.",
    "Fixed-resolution continuity is resolution- and tessellation-dependent: a "
    "continuous surface is near 0 rather than exactly 0 unless there are no seam "
    "edges (vacuous zero) or the two sides' source data are identical.",
    "base_color_error_jump measures the jump of bake residuals (baked minus "
    "analytic reference) at each texel's own 3D position to remove the smooth "
    "source-field gradient; base_color_raw_jump is also reported for reference.",
]

UVBAKE_DIRECTIONS = {
    "stretch.flipped_uv_triangles_pct": dc.metric("metrics.stretch.flipped_uv_triangles_pct", "lower", "percent", 0.0, "stretch", "Percent of valid triangles with flipped UV winding."),
    "stretch.conformal_distortion.mean": dc.metric("metrics.stretch.conformal_distortion.mean", "ideal", "ratio", 1.0, "stretch", "Conformal distortion s1^2/det; 1 is ideal."),
    "stretch.conformal_distortion.p95": dc.metric("metrics.stretch.conformal_distortion.p95", "ideal", "ratio", 1.0, "stretch", "95th percentile conformal distortion; 1 is ideal."),
    "stretch.edge_length_ratio_rel.std": dc.metric("metrics.stretch.edge_length_ratio_rel.std", "lower", "ratio", 0.0, "stretch", "Spread of UV/3D edge ratios after global scale normalization."),
    "texel_density.distribution.mean": dc.metric("metrics.texel_density.distribution.mean", "higher", "texels_per_world_unit", None, "texel_density", "Mean texel density at fixed resolution."),
    "texel_density.distribution.cv": dc.metric("metrics.texel_density.distribution.cv", "lower", "ratio (std/mean)", 0.0, "texel_density", "Coefficient of variation of texel density; 0 is uniform."),
    "texel_density.distribution.p95_over_p05": dc.metric("metrics.texel_density.distribution.p95_over_p05", "ideal", "ratio (p95/p05)", 1.0, "texel_density", "Texel-density spread ratio; 1 is uniform."),
    "seams.seams_per_1k_faces": dc.metric("metrics.seams.seams_per_1k_faces", "lower", "seams_per_1000_faces", 0.0, "seams", "UV seam edges per 1000 mapped faces."),
    "seams.seam_sharp_alignment_ratio_edges": dc.metric("metrics.seams.seam_sharp_alignment_ratio_edges", "higher", "ratio", 1.0, "seams", "Fraction of seam edges aligned with sharp interior edges."),
    "seams.seam_sharp_alignment_ratio_length": dc.metric("metrics.seams.seam_sharp_alignment_ratio_length", "higher", "ratio", 1.0, "seams", "Length-weighted fraction of seam edges aligned with sharp interior edges."),
    "seams.sharp_edge_seam_coverage_ratio_edges": dc.metric("metrics.seams.sharp_edge_seam_coverage_ratio_edges", "higher", "ratio", 1.0, "seams", "Fraction of sharp interior edges covered by seams."),
    "seams.sharp_edge_seam_coverage_ratio_length": dc.metric("metrics.seams.sharp_edge_seam_coverage_ratio_length", "higher", "ratio", 1.0, "seams", "Length-weighted fraction of sharp interior edges covered by seams."),
    "bake_proxy.atlas_coverage": dc.metric("metrics.bake_proxy.atlas_coverage", "higher", "ratio", 1.0, "bake_proxy", "Covered fraction of the fixed-resolution UV atlas."),
    "bake_proxy.unbaked_3d_area_ratio": dc.metric("metrics.bake_proxy.unbaked_3d_area_ratio", "lower", "ratio", 0.0, "bake_proxy", "Fraction of valid 3D area with no covered texel."),
    "bake_proxy.normal.angle_deg.mean": dc.metric("metrics.bake_proxy.normal.angle_deg.mean", "lower", "degree", 0.0, "bake_proxy.normal", "Mean normal angle error over covered texels."),
    "bake_proxy.normal.angle_deg.p95": dc.metric("metrics.bake_proxy.normal.angle_deg.p95", "lower", "degree", 0.0, "bake_proxy.normal", "p95 normal angle error over covered texels."),
    "bake_proxy.color.rmse": dc.metric("metrics.bake_proxy.color.rmse", "lower", "color_l2_error", 0.0, "bake_proxy.color", "RMS procedural base-color error over covered texels."),
    "bake_proxy.color.max_abs": dc.metric("metrics.bake_proxy.color.max_abs", "lower", "color_abs_error", 0.0, "bake_proxy.color", "Max abs procedural base-color error over covered texels."),
    "bake_proxy.seam_continuity.normal_jump_deg.max": dc.metric("metrics.bake_proxy.seam_continuity.normal_jump_deg.max", "lower", "degree", 0.0, "bake_proxy.seam_continuity", "Max baked normal jump across paired seam texels."),
    "bake_proxy.seam_continuity.normal_error_jump_deg.max": dc.metric("metrics.bake_proxy.seam_continuity.normal_error_jump_deg.max", "lower", "degree", 0.0, "bake_proxy.seam_continuity", "Max jump in normal error across paired seam texels."),
    "bake_proxy.seam_continuity.base_color_error_jump.max": dc.metric("metrics.bake_proxy.seam_continuity.base_color_error_jump.max", "lower", "color_abs_error", 0.0, "bake_proxy.seam_continuity", "Max baseColor residual jump across paired seam texels."),
    "bake_proxy.seam_continuity.base_color_error_jump_l2.max": dc.metric("metrics.bake_proxy.seam_continuity.base_color_error_jump_l2.max", "lower", "color_l2_error", 0.0, "bake_proxy.seam_continuity", "Max baseColor residual L2 jump across paired seam texels."),
}


class UVMesh(object):
    """OBJ 网格：面用 CSR 存储，每个角点带顶点/vt/vn 下标。"""

    def __init__(self):
        self.path = ""
        self.verts = np.zeros((0, 3), dtype=np.float64)
        self.uvs = np.zeros((0, 2), dtype=np.float64)
        self.normals = np.zeros((0, 3), dtype=np.float64)
        self.face_sizes = np.zeros(0, dtype=np.int64)
        self.face_starts = np.zeros(1, dtype=np.int64)
        self.corner_v = np.zeros(0, dtype=np.int64)
        self.corner_vt = np.zeros(0, dtype=np.int64)
        self.corner_vn = np.zeros(0, dtype=np.int64)
        self.face_mapped = np.zeros(0, dtype=bool)
        self.warnings = []

    @property
    def n_verts(self):
        return int(self.verts.shape[0])

    @property
    def n_vt(self):
        return int(self.uvs.shape[0])

    @property
    def n_vn(self):
        return int(self.normals.shape[0])

    @property
    def n_faces(self):
        return int(self.face_sizes.shape[0])


def _rows(rows, cols):
    if not rows:
        return np.zeros((0, cols), dtype=np.float64)
    a = np.asarray(rows, dtype=np.float64)
    return a.reshape(-1, cols)


def load_obj(path):
    """只读解析 OBJ（v / vt / vn / f）。负索引按出现时的当前计数解析。"""
    m = UVMesh()
    m.path = os.path.abspath(path)
    verts = []
    uvs = []
    normals = []
    corner_v = []
    corner_vt = []
    corner_vn = []
    face_sizes = []
    face_mapped = []
    nv = nvt = nvn = 0
    dup_closing = 0
    dropped = 0
    missing_uv = 0
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            s = raw.strip()
            if not s or s[0] == "#":
                continue
            parts = s.split()
            tag = parts[0]
            if tag == "v":
                if len(parts) < 4:
                    raise ValueError("bad vertex line: %r" % s)
                vals = [float(parts[1]), float(parts[2]), float(parts[3])]
                if not all(math.isfinite(x) for x in vals):
                    raise ValueError("non-finite vertex coordinate")
                verts.append(vals)
                nv += 1
            elif tag == "vt":
                if len(parts) < 2:
                    raise ValueError("bad vt line: %r" % s)
                u = float(parts[1])
                v = float(parts[2]) if len(parts) > 2 else 0.0
                if not (math.isfinite(u) and math.isfinite(v)):
                    raise ValueError("non-finite UV coordinate")
                uvs.append([u, v])
                nvt += 1
            elif tag == "vn":
                if len(parts) < 4:
                    raise ValueError("bad vn line: %r" % s)
                vals = [float(parts[1]), float(parts[2]), float(parts[3])]
                if not all(math.isfinite(x) for x in vals):
                    raise ValueError("non-finite normal")
                normals.append(vals)
                nvn += 1
            elif tag == "f":
                if len(parts) < 4:
                    dropped += 1
                    continue
                vs = []
                vts = []
                vns = []
                for tok in parts[1:]:
                    bits = tok.split("/")
                    vi = int(bits[0])
                    vi = nv + vi if vi < 0 else vi - 1
                    if vi < 0 or vi >= nv:
                        raise ValueError("face vertex index out of range")
                    ti = -1
                    if len(bits) > 1 and bits[1] != "":
                        ti = int(bits[1])
                        ti = nvt + ti if ti < 0 else ti - 1
                        if ti < 0 or ti >= nvt:
                            raise ValueError("face vt index out of range")
                    ni = -1
                    if len(bits) > 2 and bits[2] != "":
                        ni = int(bits[2])
                        ni = nvn + ni if ni < 0 else ni - 1
                        if ni < 0 or ni >= nvn:
                            raise ValueError("face vn index out of range")
                    vs.append(vi)
                    vts.append(ti)
                    vns.append(ni)
                if len(vs) >= 2 and vs[-1] == vs[0]:
                    vs.pop()
                    vts.pop()
                    vns.pop()
                    dup_closing += 1
                if len(vs) < 3:
                    dropped += 1
                    continue
                mapped = all(t >= 0 for t in vts)
                if not mapped:
                    missing_uv += 1
                face_sizes.append(len(vs))
                corner_v.extend(vs)
                corner_vt.extend(vts if mapped else [-1] * len(vs))
                corner_vn.extend(vns)
                face_mapped.append(mapped)
    m.verts = _rows(verts, 3)
    m.uvs = _rows(uvs, 2)
    m.normals = _rows(normals, 3)
    m.face_sizes = np.asarray(face_sizes, dtype=np.int64)
    starts = np.zeros(m.face_sizes.size + 1, dtype=np.int64)
    np.cumsum(m.face_sizes, out=starts[1:])
    m.face_starts = starts
    m.corner_v = np.asarray(corner_v, dtype=np.int64)
    m.corner_vt = np.asarray(corner_vt, dtype=np.int64)
    m.corner_vn = np.asarray(corner_vn, dtype=np.int64)
    m.face_mapped = np.asarray(face_mapped, dtype=bool)
    if dup_closing:
        m.warnings.append("removed %d duplicated closing vertex indices" % dup_closing)
    if dropped:
        m.warnings.append("dropped %d faces with fewer than 3 vertices" % dropped)
    if missing_uv:
        m.warnings.append("%d faces lack complete vt references and are excluded from UV analysis" % missing_uv)
    return m


def _stats(values):
    """确定性分布统计（总体标准差/方差 ddof=0）。空输入返回 count=0 的 None 字段。"""
    a = np.asarray(values, dtype=np.float64).ravel()
    n = int(a.size)
    if n == 0:
        return {"count": 0, "min": None, "p05": None, "p50": None,
                "p95": None, "p99": None, "max": None, "mean": None,
                "std": None, "variance": None}
    return {
        "count": n,
        "min": float(a.min()),
        "p05": float(np.percentile(a, 5)),
        "p50": float(np.percentile(a, 50)),
        "p95": float(np.percentile(a, 95)),
        "p99": float(np.percentile(a, 99)),
        "max": float(a.max()),
        "mean": float(a.mean()),
        "std": float(a.std()),
        "variance": float(a.var()),
    }


def _stats_zero(values):
    """与 _stats 相同；空样本时分布字段取 0.0，表示空真/无观测跳变（count 仍为 0）。"""
    s = _stats(values)
    if s["count"] == 0:
        for k in s:
            if k != "count":
                s[k] = 0.0
    return s


def _union_labels(n, pairs):
    parent = np.arange(n, dtype=np.int64)
    if pairs is None or len(pairs) == 0 or n == 0:
        return parent
    a = pairs[:, 0]
    b = pairs[:, 1]
    for _ in range(128):
        pa = parent[a]
        pb = parent[b]
        lo = np.minimum(pa, pb)
        hi = np.maximum(pa, pb)
        msk = lo != hi
        if not msk.any():
            break
        np.minimum.at(parent, hi[msk], lo[msk])
        for _ in range(16):
            p = parent[parent]
            if np.array_equal(p, parent):
                break
            parent = p
    for _ in range(64):
        p = parent[parent]
        if np.array_equal(p, parent):
            break
        parent = p
    return parent


def _fan_triangles(sizes, starts):
    """多边形扇形三角化；返回 face_local, c0, c1, c2（角点展平下标）。"""
    if sizes.size == 0:
        z = np.zeros(0, dtype=np.int64)
        return z, z, z, z
    k2 = np.clip(sizes - 2, 0, None)
    total = int(k2.sum())
    if total == 0:
        z = np.zeros(0, dtype=np.int64)
        return z, z, z, z
    face_local = np.repeat(np.arange(sizes.size, dtype=np.int64), k2)
    seg = np.repeat(np.cumsum(k2) - k2, k2)
    local_t = np.arange(total, dtype=np.int64) - seg
    fs = starts[face_local]
    c0 = fs
    c1 = fs + local_t + 1
    c2 = fs + local_t + 2
    return face_local, c0, c1, c2


def _face_normals(V, face_sizes, corner_v, face_starts):
    """Newell 面法线（单位化；退化面为零向量）。"""
    F = int(face_sizes.size)
    out = np.zeros((F, 3), dtype=np.float64)
    if F == 0 or corner_v.size == 0:
        return out
    fs_rep = np.repeat(face_starts[:-1], face_sizes)
    sz_rep = np.repeat(face_sizes, face_sizes)
    local = np.arange(corner_v.size, dtype=np.int64) - fs_rep
    a = corner_v
    b = corner_v[fs_rep + (local + 1) % sz_rep]
    cr = np.cross(V[a], V[b])
    nrm = np.add.reduceat(cr, face_starts[:-1], axis=0)
    ln = np.linalg.norm(nrm, axis=1)
    nz = ln > 0
    out[nz] = nrm[nz] / ln[nz, None]
    return out


def _color_field(p, bmin, bdiag):
    """解析程序化参考颜色场，输入 (N,3) 世界坐标，输出 (N,3) RGB in [0,1]。"""
    x = (p - bmin) / max(bdiag, 1e-12)
    c0 = 0.5 + 0.5 * np.sin(2.0 * math.pi * (1.5 * x[:, 0] + 0.10))
    c1 = 0.5 + 0.5 * np.sin(2.0 * math.pi * (1.5 * x[:, 1] + 0.30))
    c2 = 0.5 + 0.5 * np.cos(2.0 * math.pi * (1.5 * x[:, 2] + 0.20))
    return np.stack([c0, c1, c2], axis=1)


def _edge_top_left(a, b):
    dx = b[0] - a[0]
    dy = b[1] - a[1]
    return (dy > 0.0) or (dy == 0.0 and dx < 0.0)


def _seam_metrics(V, face_norm, mapped_face_orig, mapping, sharp_angle, uv_tol):
    m_sizes, m_starts, m_v, corner_uv = mapping
    nv = int(V.shape[0])
    Fm = int(m_sizes.size)
    if Fm == 0:
        return None, None
    fs_rep = np.repeat(m_starts[:-1], m_sizes)
    sz_rep = np.repeat(m_sizes, m_sizes)
    local = np.arange(m_v.size, dtype=np.int64) - fs_rep
    nxt = fs_rep + (local + 1) % sz_rep
    a = m_v
    b = m_v[nxt]
    ua = corner_uv
    ub = corner_uv[nxt]
    keep = a != b
    a = a[keep]
    b = b[keep]
    ua = ua[keep]
    ub = ub[keep]
    face_local = np.repeat(np.arange(Fm, dtype=np.int64), m_sizes)[keep]
    swap = a > b
    vlo = np.where(swap, b, a)
    vhi = np.where(swap, a, b)
    uvlo = np.where(swap[:, None], ub, ua)
    uvhi = np.where(swap[:, None], ua, ub)
    key = vlo.astype(np.int64) * max(nv, 1) + vhi.astype(np.int64)
    order = np.argsort(key, kind="stable")
    ks = key[order]
    vlo_s = vlo[order]
    vhi_s = vhi[order]
    uvlo_s = uvlo[order]
    uvhi_s = uvhi[order]
    face_s = face_local[order]
    if ks.size == 0:
        return None, None
    uniq, starts_g, counts = np.unique(ks, return_index=True, return_counts=True)
    elo = vlo_s[starts_g]
    ehi = vhi_s[starts_g]
    elen = np.linalg.norm(V[elo] - V[ehi], axis=1)
    boundary_m = counts == 1
    interior_m = counts == 2
    nonmanifold_m = counts > 2
    boundary_vertices = np.zeros(nv, dtype=bool)
    if boundary_m.any():
        boundary_vertices[elo[boundary_m]] = True
        boundary_vertices[ehi[boundary_m]] = True
    # interior manifold edges: compare UVs at both endpoints
    r1 = starts_g[interior_m]
    r2 = r1 + 1
    mismatch = np.maximum(
        np.linalg.norm(uvlo_s[r1] - uvlo_s[r2], axis=1),
        np.linalg.norm(uvhi_s[r1] - uvhi_s[r2], axis=1),
    )
    face_s_orig = mapped_face_orig[face_s]
    f1 = face_s_orig[r1]
    f2 = face_s_orig[r2]
    n1 = face_norm[f1]
    n2 = face_norm[f2]
    d1 = np.sum(n1 * n2, axis=1)
    dihedral_interior = np.degrees(np.arccos(np.clip(d1, -1.0, 1.0)))
    seam_rel = mismatch > uv_tol
    svlo = elo[interior_m][seam_rel]
    svhi = ehi[interior_m][seam_rel]
    slen = elen[interior_m][seam_rel]
    suvlen = np.linalg.norm(uvhi_s[r1] - uvlo_s[r1], axis=1)[seam_rel]
    sdihedral = dihedral_interior[seam_rel]
    interior_edges = int(interior_m.sum())
    interior_len = float(elen[interior_m].sum())
    sharp = sharp_angle
    interior_sharp = dihedral_interior >= sharp
    seam_sharp = sdihedral >= sharp
    seam_edges = int(seam_rel.sum())
    seam_len = float(slen.sum())
    seam_uv_len = float(suvlen.sum())
    seam_vertices = int(np.unique(np.concatenate([svlo, svhi])).size) if seam_edges else 0
    comp_lengths = np.zeros(0, dtype=np.float64)
    n_components = 0
    n_closed = 0
    endpoints = 0
    odd_vertices = 0
    endpoints_on_boundary = 0
    if seam_edges:
        labels = _union_labels(nv, np.stack([svlo, svhi], axis=1))
        edge_labels = labels[svlo]
        uniq_lab, inv = np.unique(edge_labels, return_inverse=True)
        n_components = int(uniq_lab.size)
        comp_lengths = np.zeros(n_components, dtype=np.float64)
        np.add.at(comp_lengths, inv, slen)
        deg = np.zeros(nv, dtype=np.int64)
        np.add.at(deg, svlo, 1)
        np.add.at(deg, svhi, 1)
        seam_verts = np.unique(np.concatenate([svlo, svhi]))
        vlab = labels[seam_verts]
        vdeg = deg[seam_verts]
        for j, lab in enumerate(uniq_lab):
            dv = vdeg[vlab == lab]
            ev = int((inv == j).sum())
            if dv.size >= 3 and ev == dv.size and bool((dv == 2).all()):
                n_closed += 1
        endpoints = int((deg == 1).sum())
        odd_vertices = int((deg % 2 == 1).sum())
        ends = np.where(deg == 1)[0]
        if ends.size:
            endpoints_on_boundary = int(boundary_vertices[ends].sum())
    sharp_interior_edges = int(interior_sharp.sum())
    sharp_interior_len = float(elen[interior_m][interior_sharp].sum())
    seam_sharp_edges = int(seam_sharp.sum())
    seam_sharp_len = float(slen[seam_sharp].sum())
    result = {
        "mapped_faces": Fm,
        "interior_edges": interior_edges,
        "interior_length_3d": interior_len,
        "boundary_edges": int(boundary_m.sum()),
        "boundary_length_3d": float(elen[boundary_m].sum()),
        "nonmanifold_edges": int(nonmanifold_m.sum()),
        "seam_edges": seam_edges,
        "seams_per_1k_faces": (1000.0 * seam_edges / Fm) if Fm else 0.0,
        "seam_length_3d": seam_len,
        "seam_length_uv": seam_uv_len,
        "seam_length_ratio_of_interior": (seam_len / interior_len) if interior_len > 0 else None,
        "seam_components": n_components,
        "seam_closed_components": n_closed,
        "seam_vertices": seam_vertices,
        "seam_endpoints": endpoints,
        "seam_odd_degree_vertices": odd_vertices,
        "seam_endpoints_on_boundary": endpoints_on_boundary,
        "seam_component_length_3d": _stats(comp_lengths),
        "sharp_angle_deg": float(sharp_angle),
        "seam_sharp_edges": seam_sharp_edges,
        "seam_sharp_length_3d": seam_sharp_len,
        "seam_sharp_alignment_ratio_edges": (seam_sharp_edges / seam_edges) if seam_edges else None,
        "seam_sharp_alignment_ratio_length": (seam_sharp_len / seam_len) if seam_len > 0 else None,
        "sharp_interior_edges": sharp_interior_edges,
        "sharp_interior_length_3d": sharp_interior_len,
        "sharp_edge_seam_coverage_ratio_edges": (seam_sharp_edges / sharp_interior_edges) if sharp_interior_edges else None,
        "sharp_edge_seam_coverage_ratio_length": (seam_sharp_len / sharp_interior_len) if sharp_interior_len > 0 else None,
        "seam_dihedral_deg": _stats(sdihedral),
        "interior_dihedral_deg": _stats(dihedral_interior),
        "uv_tol": float(uv_tol),
    }
    detail = {
        "vlo": svlo.astype(np.int64),
        "vhi": svhi.astype(np.int64),
        "face_a": f1[seam_rel].astype(np.int64),
        "face_b": f2[seam_rel].astype(np.int64),
    }
    return result, detail


def compute_metrics(mesh, resolution=512, sharp_angle=45.0, uv_tol=1e-6):
    """计算 OBJ 的 UV 下游指标与烘焙代理，返回 JSON 友好 dict。"""
    resolution = int(resolution)
    if resolution < 1:
        raise ValueError("resolution must be >= 1")
    if not (0.0 <= sharp_angle <= 180.0):
        raise ValueError("sharp_angle must be in [0,180]")
    if uv_tol < 0:
        raise ValueError("uv_tol must be >= 0")
    V = mesh.verts
    F = mesh.n_faces
    if F == 0:
        raise ValueError("no faces parsed")
    mapped = mesh.face_mapped
    Fm = int(mapped.sum())
    if mesh.n_vt == 0 or Fm == 0:
        raise ValueError("OBJ has no complete UV mapping (needs vt and f v/vt tokens)")
    # mapped submesh CSR
    m_sizes = mesh.face_sizes[mapped]
    m_starts = np.zeros(m_sizes.size + 1, dtype=np.int64)
    np.cumsum(m_sizes, out=m_starts[1:])
    c_mask = np.repeat(mapped, mesh.face_sizes)
    m_v = mesh.corner_v[c_mask]
    m_vt = mesh.corner_vt[c_mask]
    m_vn = mesh.corner_vn[c_mask]
    corner_uv = mesh.uvs[m_vt]
    mapped_face_orig = np.where(mapped)[0]
    # full-mesh face normals (needed for dihedral / normals)
    face_norm = _face_normals(V, mesh.face_sizes, mesh.corner_v, mesh.face_starts)
    # triangulate mapped polygons
    face_local, c0, c1, c2 = _fan_triangles(m_sizes, m_starts)
    T = int(face_local.size)
    tri_corners = np.stack([c0, c1, c2], axis=1) if T else np.zeros((0, 3), dtype=np.int64)
    tri_v = m_v[tri_corners] if T else np.zeros((0, 3), dtype=np.int64)
    tri_vt = m_vt[tri_corners] if T else np.zeros((0, 3), dtype=np.int64)
    tri_vn = m_vn[tri_corners] if T else np.zeros((0, 3), dtype=np.int64)
    tri_uv = corner_uv[tri_corners] if T else np.zeros((0, 3, 2), dtype=np.float64)
    # bbox over referenced vertices
    used = np.unique(mesh.corner_v)
    Vused = V[used] if used.size else V
    bmin = Vused.min(axis=0) if Vused.size else np.zeros(3)
    bmax = Vused.max(axis=0) if Vused.size else np.zeros(3)
    bsize = bmax - bmin
    bdiag = float(np.linalg.norm(bsize))
    area_eps = 1e-12 * max(bdiag * bdiag, 1e-30)
    uv_min = corner_uv.min(axis=0)
    uv_max = corner_uv.max(axis=0)
    uv_extent = uv_max - uv_min
    uv_eps = 1e-14 * max(float(np.dot(uv_extent, uv_extent)), 1e-30)
    # triangle geometry
    P = V[tri_v] if T else np.zeros((0, 3, 3), dtype=np.float64)
    e1 = P[:, 1] - P[:, 0] if T else np.zeros((0, 3))
    e2 = P[:, 2] - P[:, 0] if T else np.zeros((0, 3))
    cr3 = np.cross(e1, e2) if T else np.zeros((0, 3))
    nlen = np.linalg.norm(cr3, axis=1) if T else np.zeros(0)
    area3 = 0.5 * nlen
    uv_d = tri_uv[:, 1] - tri_uv[:, 0] if T else np.zeros((0, 2))
    uv_e = tri_uv[:, 2] - tri_uv[:, 0] if T else np.zeros((0, 2))
    uv_cross = uv_d[:, 0] * uv_e[:, 1] - uv_d[:, 1] * uv_e[:, 0] if T else np.zeros(0)
    uv_area_signed = 0.5 * uv_cross
    uv_area = np.abs(uv_area_signed)
    valid3 = area3 > area_eps
    valid_uv = valid3 & (uv_area > uv_eps)
    n_valid3 = int(valid3.sum())
    n_uv_degen = int((valid3 & ~valid_uv).sum())
    n_3d_degen = int((~valid3).sum())
    idx = np.where(valid_uv)[0]
    n_valid = int(idx.size)
    # ---- stretch --------------------------------------------------------
    total_uv_area = float(uv_area[idx].sum()) if n_valid else 0.0
    total_area3 = float(area3[idx].sum()) if n_valid else 0.0
    global_area_ratio = (total_uv_area / total_area3) if total_area3 > 0 else None
    if n_valid:
        e1v = e1[idx]
        e2v = e2[idx]
        L1 = np.linalg.norm(e1v, axis=1)
        nhat = cr3[idx] / nlen[idx, None]
        e1u = e1v / L1[:, None]
        e2u = np.cross(nhat, e1u)
        q2x = np.sum(e2v * e1u, axis=1)
        q2y = np.sum(e2v * e2u, axis=1)
        du1 = uv_d[idx]
        du2 = uv_e[idx]
        J00 = du1[:, 0] / L1
        J10 = du1[:, 1] / L1
        J01 = (-du1[:, 0] * q2x / L1 + du2[:, 0]) / q2y
        J11 = (-du1[:, 1] * q2x / L1 + du2[:, 1]) / q2y
        F2 = J00 * J00 + J01 * J01 + J10 * J10 + J11 * J11
        det_abs = uv_area[idx] / area3[idx]
        disc = np.sqrt(np.maximum(F2 * F2 - 4.0 * det_abs * det_abs, 0.0))
        s1sq = 0.5 * (F2 + disc)
        conformal = s1sq / det_abs
        area_ratio = det_abs
        s_global = math.sqrt(global_area_ratio) if global_area_ratio and global_area_ratio > 0 else 1.0
        # edge length ratios (3 edges per triangle)
        p0 = P[idx, 0]
        p1 = P[idx, 1]
        p2 = P[idx, 2]
        q0 = tri_uv[idx, 0]
        q1 = tri_uv[idx, 1]
        q2 = tri_uv[idx, 2]
        l3 = np.stack([
            np.linalg.norm(p1 - p0, axis=1),
            np.linalg.norm(p2 - p1, axis=1),
            np.linalg.norm(p0 - p2, axis=1),
        ], axis=1)
        luv = np.stack([
            np.linalg.norm(q1 - q0, axis=1),
            np.linalg.norm(q2 - q1, axis=1),
            np.linalg.norm(q0 - q2, axis=1),
        ], axis=1)
        er = luv / l3
        edge_max_min = er.max(axis=1) / er.min(axis=1)
        edge_rel = er.ravel() / s_global
        area_ratio_stats = _stats(area_ratio)
        conf_stats = _stats(conformal)
        conf_stats["mean_3d_area_weighted"] = float(np.sum(area3[idx] * conformal) / total_area3)
        emm_stats = _stats(edge_max_min)
        emm_stats["mean_3d_area_weighted"] = float(np.sum(area3[idx] * edge_max_min) / total_area3)
        stretch = {
            "triangles_valid": n_valid,
            "triangles_3d_degenerate": n_3d_degen,
            "triangles_uv_degenerate": n_uv_degen,
            "flipped_uv_triangles": int((uv_area_signed[idx] < 0).sum()),
            "flipped_uv_triangles_pct": float(100.0 * (uv_area_signed[idx] < 0).sum() / n_valid),
            "global_area_ratio": float(global_area_ratio),
            "area_ratio": area_ratio_stats,
            "conformal_distortion": conf_stats,
            "edge_ratio_max_min": emm_stats,
            "edge_length_ratio_rel": _stats(edge_rel),
        }
    else:
        stretch = {
            "triangles_valid": 0,
            "triangles_3d_degenerate": n_3d_degen,
            "triangles_uv_degenerate": n_uv_degen,
            "flipped_uv_triangles": 0,
            "flipped_uv_triangles_pct": 0.0,
            "global_area_ratio": None,
            "area_ratio": _stats([]),
            "conformal_distortion": _stats([]),
            "edge_ratio_max_min": _stats([]),
            "edge_length_ratio_rel": _stats([]),
        }
    # ---- texel density --------------------------------------------------
    if n_valid:
        td = resolution * np.sqrt(area_ratio)
        td_stats = _stats(td)
        mean_td = td_stats["mean"]
        td_stats["cv"] = (td_stats["std"] / mean_td) if mean_td > 0 else None
        td_stats["p95_over_p05"] = (td_stats["p95"] / td_stats["p05"]) if td_stats["p05"] and td_stats["p05"] > 0 else None
        td_stats["area_weighted_mean"] = float(np.sum(area3[idx] * td) / total_area3)
        td_stats["log2_std"] = float(np.log2(td).std())
        texel_density = {
            "resolution": resolution,
            "unit": "texels per world unit = resolution * sqrt(uv_area / world_area)",
            "triangles": n_valid,
            "atlas_texel_area": float(total_uv_area * resolution * resolution),
            "distribution": td_stats,
        }
    else:
        texel_density = {
            "resolution": resolution,
            "unit": "texels per world unit = resolution * sqrt(uv_area / world_area)",
            "triangles": 0,
            "atlas_texel_area": 0.0,
            "distribution": _stats([]),
        }
    # ---- seams ----------------------------------------------------------
    seams, seam_detail = _seam_metrics(V, face_norm, mapped_face_orig,
                                       (m_sizes, m_starts, m_v, corner_uv),
                                       sharp_angle, uv_tol)
    # ---- bake proxy -----------------------------------------------------
    bake_proxy = _bake_proxy(mesh, V, tri_v, tri_uv, tri_vn, P, area3, valid3, valid_uv,
                             uv_area, resolution=resolution, bmin=bmin, bdiag=bdiag,
                             seam_detail=seam_detail, seams=seams, face_local=face_local,
                             mapped_face_orig=mapped_face_orig, n_faces=F, n_mapped_faces=Fm)
    # uv outside [0,1]
    if T:
        outside_tri = np.any((tri_uv < -1e-9) | (tri_uv > 1.0 + 1e-9), axis=(1, 2))
        out_faces = np.unique(face_local[outside_tri]) if outside_tri.any() else np.zeros(0, dtype=np.int64)
        out_area = float(area3[outside_tri & valid3].sum()) if (outside_tri & valid3).any() else 0.0
        tot_valid3_area = float(area3[valid3].sum()) if n_valid3 else 0.0
        uv_outside = {
            "faces": int(out_faces.size),
            "triangle_area_ratio_of_3d_valid": (out_area / tot_valid3_area) if tot_valid3_area > 0 else 0.0,
        }
    else:
        uv_outside = {"faces": 0, "triangle_area_ratio_of_3d_valid": 0.0}
    result = {
        "tool": TOOL_NAME,
        "version": TOOL_VERSION,
        "file": mesh.path,
        "parameters": {
            "resolution": resolution,
            "sharp_angle_deg": float(sharp_angle),
            "uv_tol": float(uv_tol),
        },
        "warnings": list(mesh.warnings),
        "mesh": {
            "vertices": mesh.n_verts,
            "vt": mesh.n_vt,
            "vn": mesh.n_vn,
            "faces": F,
            "uv_mapped_faces": Fm,
            "unmapped_faces": int(F - Fm),
            "triangles": T,
            "triangles_valid": n_valid,
            "bbox": {"min": [float(x) for x in bmin], "max": [float(x) for x in bmax],
                     "diagonal": bdiag},
            "uv_bbox": {"min": [float(x) for x in uv_min], "max": [float(x) for x in uv_max]},
            "uv_outside_unit_square": uv_outside,
        },
        "stretch": stretch,
        "texel_density": texel_density,
        "seams": seams,
        "bake_proxy": bake_proxy,
        "definitions": {
            "bake_proxy": BAKE_PROXY_DEFINITION,
            "seam_continuity": SEAM_CONTINUITY_DEFINITION,
            "color_field_formula": COLOR_FIELD_FORMULA,
        },
        "limitations": list(REPORT_LIMITATIONS),
    }
    return dc.finalize_success(
        result,
        tool=TOOL_NAME,
        version=TOOL_VERSION,
        input={"mesh": mesh.path, "format": "obj"},
        parameters=result["parameters"],
        metrics={
            "stretch": stretch,
            "texel_density": texel_density,
            "seams": seams,
            "bake_proxy": bake_proxy,
        },
        definitions=result["definitions"],
        limitations=result["limitations"],
        directions=UVBAKE_DIRECTIONS,
        warnings=list(mesh.warnings),
    )


def _bake_proxy(mesh, V, tri_v, tri_uv, tri_vn, P, area3, valid3, valid_uv,
                uv_area, resolution, bmin, bdiag, seam_detail=None, seams=None,
                face_local=None, mapped_face_orig=None, n_faces=0, n_mapped_faces=0):
    R = int(resolution)
    T = int(tri_v.shape[0])
    r_idx = np.where(valid_uv)[0]
    N = int(r_idx.size)
    # reference geometric normal per valid triangle (original winding)
    rP = P[r_idx] if N else np.zeros((0, 3, 3))
    ruv = tri_uv[r_idx].copy() if N else np.zeros((0, 3, 2))
    cr = np.cross(rP[:, 1] - rP[:, 0], rP[:, 2] - rP[:, 0]) if N else np.zeros((0, 3))
    cl = np.linalg.norm(cr, axis=1) if N else np.zeros(0)
    ref_norm = np.zeros((N, 3))
    if N:
        ref_norm = cr / cl[:, None]
    # corner normals: use OBJ vn when every corner of every triangulated face has one
    use_obj_vn = bool(mesh.n_vn > 0 and tri_vn.size > 0 and int((tri_vn < 0).sum()) == 0)
    if use_obj_vn:
        corner_normals = mesh.normals[tri_vn] if T else np.zeros((0, 3, 3))
        normal_source = "obj_vn"
    else:
        fcross = np.zeros((mesh.n_faces, 3), dtype=np.float64)
        fs_rep = np.repeat(mesh.face_starts[:-1], mesh.face_sizes)
        sz_rep = np.repeat(mesh.face_sizes, mesh.face_sizes)
        local = np.arange(mesh.corner_v.size, dtype=np.int64) - fs_rep
        aa = mesh.corner_v
        bb = mesh.corner_v[fs_rep + (local + 1) % sz_rep]
        face_edges = np.cross(V[aa], V[bb])
        if mesh.n_faces:
            fcross = np.add.reduceat(face_edges, mesh.face_starts[:-1], axis=0)
        vacc = np.zeros((mesh.n_verts, 3), dtype=np.float64)
        np.add.at(vacc, mesh.corner_v, np.repeat(fcross, mesh.face_sizes, axis=0))
        vl = np.linalg.norm(vacc, axis=1)
        vn_unit = np.zeros_like(vacc)
        nz = vl > 0
        vn_unit[nz] = vacc[nz] / vl[nz, None]
        corner_normals = vn_unit[tri_v] if T else np.zeros((0, 3, 3))
        normal_source = "computed_vertex_normals"
    rN = corner_normals[r_idx].copy() if N else np.zeros((0, 3, 3))
    # orient UV triangles CCW for top-left rasterization; carry corners along
    if N:
        sign = (uv_area[r_idx] <= 0) | (
            (ruv[:, 1, 0] - ruv[:, 0, 0]) * (ruv[:, 2, 1] - ruv[:, 0, 1])
            - (ruv[:, 1, 1] - ruv[:, 0, 1]) * (ruv[:, 2, 0] - ruv[:, 0, 0]) < 0)
        sw = np.where(sign)[0]
        if sw.size:
            tmp = ruv[sw, 1].copy()
            ruv[sw, 1] = ruv[sw, 2]
            ruv[sw, 2] = tmp
            tmp = rP[sw, 1].copy()
            rP[sw, 1] = rP[sw, 2]
            rP[sw, 2] = tmp
            tmp = rN[sw, 1].copy()
            rN[sw, 1] = rN[sw, 2]
            rN[sw, 2] = tmp
    # vertex-sampled colors for raster triangles
    vcol = _color_field(rP.reshape(-1, 3), bmin, bdiag).reshape(N, 3, 3) if N else np.zeros((0, 3, 3))
    tri_chunks = []
    flat_chunks = []
    w0_chunks = []
    w1_chunks = []
    w2_chunks = []
    eps_w = 1e-9
    for k in range(N):
        u0, v0 = ruv[k, 0]
        u1, v1 = ruv[k, 1]
        u2, v2 = ruv[k, 2]
        denom = (u1 - u0) * (v2 - v0) - (u2 - u0) * (v1 - v0)
        if denom <= 0:
            continue
        umin = min(u0, u1, u2)
        umax = max(u0, u1, u2)
        vmin = min(v0, v1, v2)
        vmax = max(v0, v1, v2)
        i0 = max(0, int(math.floor(umin * R - 0.5)))
        i1 = min(R - 1, int(math.ceil(umax * R - 0.5)))
        j0 = max(0, int(math.floor(vmin * R - 0.5)))
        j1 = min(R - 1, int(math.ceil(vmax * R - 0.5)))
        if i0 > i1 or j0 > j1:
            continue
        ii = np.arange(i0, i1 + 1, dtype=np.int64)
        jj = np.arange(j0, j1 + 1, dtype=np.int64)
        U = ((ii + 0.5) / R)[None, :]
        Vv = ((jj + 0.5) / R)[:, None]
        w0 = ((u1 - U) * (v2 - Vv) - (v1 - Vv) * (u2 - U)) / denom
        w1 = ((u2 - U) * (v0 - Vv) - (v2 - Vv) * (u0 - U)) / denom
        w2 = 1.0 - w0 - w1
        ok = (w0 >= -eps_w) & (w1 >= -eps_w) & (w2 >= -eps_w)
        if not ok.any():
            continue
        tl0 = _edge_top_left((u1, v1), (u2, v2))
        tl1 = _edge_top_left((u2, v2), (u0, v0))
        tl2 = _edge_top_left((u0, v0), (u1, v1))
        for w, tl in ((w0, tl0), (w1, tl1), (w2, tl2)):
            if not tl:
                ok &= ~(np.abs(w) <= eps_w)
        if not ok.any():
            continue
        flat = (jj[:, None] * R + ii[None, :]).astype(np.int64)
        tri_chunks.append(np.full(int(ok.sum()), k, dtype=np.int64))
        flat_chunks.append(flat[ok])
        w0_chunks.append(w0[ok])
        w1_chunks.append(w1[ok])
        w2_chunks.append(w2[ok])
    if tri_chunks:
        tri_all = np.concatenate(tri_chunks)
        flat_all = np.concatenate(flat_chunks)
        wa_all = np.concatenate(w0_chunks)
        wb_all = np.concatenate(w1_chunks)
        wc_all = np.concatenate(w2_chunks)
    else:
        tri_all = np.zeros(0, dtype=np.int64)
        flat_all = np.zeros(0, dtype=np.int64)
        wa_all = np.zeros(0)
        wb_all = np.zeros(0)
        wc_all = np.zeros(0)
    total_texels = R * R
    if flat_all.size:
        order = np.argsort(flat_all, kind="stable")
        sf = flat_all[order]
        first = np.empty(sf.size, dtype=bool)
        first[0] = True
        first[1:] = sf[1:] != sf[:-1]
        sel = order[first]
        covered = int(first.sum())
        dup = sf[~first]
        overlapping = int(np.unique(dup).size) if dup.size else 0
    else:
        sel = np.zeros(0, dtype=np.int64)
        covered = 0
        overlapping = 0
    hit_tris = np.unique(tri_all) if tri_all.size else np.zeros(0, dtype=np.int64)
    hit_area = float(area3[r_idx[hit_tris]].sum()) if hit_tris.size else 0.0
    tot_valid3_area = float(area3[valid3].sum()) if bool(valid3.any()) else 0.0
    unbaked_area = max(tot_valid3_area - hit_area, 0.0)
    triangles_zero = int(valid3.sum()) - int(hit_tris.size)
    if sel.size:
        tri = tri_all[sel]
        w0 = wa_all[sel]
        w1 = wb_all[sel]
        w2 = wc_all[sel]
        pos = w0[:, None] * rP[tri, 0] + w1[:, None] * rP[tri, 1] + w2[:, None] * rP[tri, 2]
        nc = w0[:, None] * rN[tri, 0] + w1[:, None] * rN[tri, 1] + w2[:, None] * rN[tri, 2]
        ncl = np.linalg.norm(nc, axis=1)
        n_ok = ncl > 1e-12
        nunit = np.zeros_like(nc)
        nunit[n_ok] = nc[n_ok] / ncl[n_ok, None]
        rn = ref_norm[tri]
        fallback = ~n_ok
        nunit[fallback] = rn[fallback]
        dot = np.clip(np.sum(nunit * rn, axis=1), -1.0, 1.0)
        angle = np.degrees(np.arccos(dot))
        baked_col = (w0[:, None] * vcol[tri, 0] + w1[:, None] * vcol[tri, 1]
                     + w2[:, None] * vcol[tri, 2])
        ref_col = _color_field(pos, bmin, bdiag)
        err = baked_col - ref_col
        abs_err = np.abs(err)
        color_stats = {
            "samples": int(tri.size),
            "reference": "procedural_sine_field",
            "formula": COLOR_FIELD_FORMULA,
            "mean_abs": float(abs_err.mean()),
            "rmse": float(np.sqrt(np.mean(err * err))),
            "p95_abs": float(np.percentile(abs_err, 95)),
            "max_abs": float(abs_err.max()),
            "per_channel_mean_abs": [float(x) for x in abs_err.mean(axis=0)],
        }
        normal_stats = {
            "source": normal_source,
            "samples": int(tri.size),
            "fallback_texels": int(fallback.sum()),
            "reference": "triangle_geometric_normal",
            "angle_deg": _stats(angle),
        }
        texel_data = {
            "flat": flat_all[sel],
            "full_tri": r_idx[tri],
            "pos": pos,
            "nunit": nunit,
            "angle": angle,
            "err": err,
            "baked_col": baked_col,
        }
    else:
        color_stats = {
            "samples": 0,
            "reference": "procedural_sine_field",
            "formula": COLOR_FIELD_FORMULA,
            "mean_abs": None, "rmse": None, "p95_abs": None, "max_abs": None,
            "per_channel_mean_abs": [None, None, None],
        }
        normal_stats = {
            "source": normal_source,
            "samples": 0,
            "fallback_texels": 0,
            "reference": "triangle_geometric_normal",
            "angle_deg": _stats([]),
        }
        texel_data = None
    # texel world footprint on valid UV triangles
    if N:
        fp = np.sqrt(area3[r_idx] / uv_area[r_idx]) / R
        fp_stats = _stats(fp)
        fp_stats["area_weighted_mean"] = float(np.sum(area3[r_idx] * fp) / float(area3[r_idx].sum()))
    else:
        fp_stats = _stats([])
        fp_stats["area_weighted_mean"] = None
    expected_texel_area = float(uv_area[r_idx].sum()) * R * R if N else 0.0
    seam_continuity = _seam_continuity(
        V, tri_v, face_local, mapped_face_orig, seam_detail, seams, resolution,
        texel_data, n_faces, n_mapped_faces)
    return {
        "kind": "proxy",
        "definition": BAKE_PROXY_DEFINITION,
        "resolution": R,
        "total_texels": total_texels,
        "covered_texels": covered,
        "overlapping_texels": overlapping,
        "atlas_coverage": (covered / total_texels) if total_texels else 0.0,
        "raster_area_coverage": (covered / expected_texel_area) if expected_texel_area > 0 else None,
        "triangles_with_texels": int(hit_tris.size),
        "triangles_with_zero_texels": triangles_zero,
        "unbaked_3d_area_ratio": (unbaked_area / tot_valid3_area) if tot_valid3_area > 0 else 0.0,
        "normal": normal_stats,
        "color": color_stats,
        "texel_world_footprint": fp_stats,
        "seam_continuity": seam_continuity,
    }


def _seam_continuity(V, tri_v, face_local, mapped_face_orig, seam_detail, seams,
                     resolution, texel_data, n_faces, n_mapped_faces):
    """固定分辨率跨 UV 缝连续性代理；详见 SEAM_CONTINUITY_DEFINITION。"""
    skipped = {
        "boundary_edges_excluded": int(seams["boundary_edges"]) if seams else 0,
        "nonmanifold_edges_excluded": int(seams["nonmanifold_edges"]) if seams else 0,
        "unmapped_faces_excluded": int(n_faces - n_mapped_faces),
        "missing_adjacent_triangle": 0,
        "missing_texel_one_side": 0,
        "missing_texel_both_sides": 0,
    }
    if seam_detail is None:
        vlo = np.zeros(0, dtype=np.int64)
        vhi = np.zeros(0, dtype=np.int64)
        face_a = np.zeros(0, dtype=np.int64)
        face_b = np.zeros(0, dtype=np.int64)
    else:
        vlo = seam_detail["vlo"]
        vhi = seam_detail["vhi"]
        face_a = seam_detail["face_a"]
        face_b = seam_detail["face_b"]
    normal_jumps = []
    normal_err_jumps = []
    color_err_jumps = []
    color_err_l2_jumps = []
    color_raw_jumps = []
    measured_edges = 0
    if (vlo.size and texel_data is not None and face_local is not None
            and mapped_face_orig is not None):
        full_tri = texel_data["full_tri"]
        order = np.argsort(full_tri, kind="stable")
        ft_sorted = full_tri[order]
        uniq_ft, tstart, tcount = np.unique(ft_sorted, return_index=True, return_counts=True)
        by_tri = {int(t): (int(s), int(c)) for t, s, c in zip(uniq_ft, tstart, tcount)}
        orig_to_local = np.full(max(int(n_faces), 0), -1, dtype=np.int64)
        if mapped_face_orig.size:
            orig_to_local[mapped_face_orig] = np.arange(mapped_face_orig.size, dtype=np.int64)
        pos = texel_data["pos"]
        nunit = texel_data["nunit"]
        angle = texel_data["angle"]
        err = texel_data["err"]
        baked_col = texel_data["baked_col"]
        flat = texel_data["flat"]

        def edge_triangle(face_orig, va, vb):
            if face_orig < 0 or face_orig >= orig_to_local.size:
                return -1
            fl = int(orig_to_local[face_orig])
            if fl < 0:
                return -1
            s = int(np.searchsorted(face_local, fl, side="left"))
            e = int(np.searchsorted(face_local, fl, side="right"))
            found = -1
            count = 0
            for k in range(s, e):
                tri = tri_v[k]
                if bool(np.any(tri == va)) and bool(np.any(tri == vb)):
                    found = k
                    count += 1
            return found if count == 1 else -1

        for i in range(int(vlo.size)):
            va = int(vlo[i])
            vb = int(vhi[i])
            fa = int(face_a[i])
            fb = int(face_b[i])
            ta = edge_triangle(fa, va, vb)
            tb = edge_triangle(fb, va, vb)
            if ta < 0 or tb < 0 or ta == tb:
                skipped["missing_adjacent_triangle"] += 1
                continue
            ga = by_tri.get(ta)
            gb = by_tri.get(tb)
            if ga is None and gb is None:
                skipped["missing_texel_both_sides"] += 1
                continue
            if ga is None or gb is None:
                skipped["missing_texel_one_side"] += 1
                continue
            rows_a = order[ga[0]:ga[0] + ga[1]]
            rows_b = order[gb[0]:gb[0] + gb[1]]
            pa = V[va]
            delta = V[vb] - pa
            seen = set()
            edge_pairs = 0
            for t in SEAM_SAMPLE_T:
                q = pa + t * delta
                da = np.sum((pos[rows_a] - q) ** 2, axis=1)
                db = np.sum((pos[rows_b] - q) ** 2, axis=1)
                ra = int(rows_a[int(np.argmin(da))])
                rb = int(rows_b[int(np.argmin(db))])
                key = (int(flat[ra]), int(flat[rb]))
                if key in seen:
                    continue
                seen.add(key)
                spec = float(np.dot(nunit[ra], nunit[rb]))
                spec = max(-1.0, min(1.0, spec))
                normal_jumps.append(math.degrees(math.acos(spec)))
                normal_err_jumps.append(abs(float(angle[ra]) - float(angle[rb])))
                derr = err[ra] - err[rb]
                color_err_jumps.append(float(np.max(np.abs(derr))))
                color_err_l2_jumps.append(float(np.linalg.norm(derr)))
                dcol = baked_col[ra] - baked_col[rb]
                color_raw_jumps.append(float(np.max(np.abs(dcol))))
                edge_pairs += 1
            if edge_pairs:
                measured_edges += 1
    pairs = len(normal_jumps)
    return {
        "kind": "proxy",
        "definition": SEAM_CONTINUITY_DEFINITION,
        "resolution": int(resolution),
        "ideal": {"normal_jump_deg": 0.0, "base_color_error_jump": 0.0},
        "sample_t": [float(t) for t in SEAM_SAMPLE_T],
        "seam_edges_total": int(vlo.size),
        "seam_edges_measured": int(measured_edges),
        "pairs": int(pairs),
        "vacuous_zero": bool(pairs == 0),
        "normal_jump_deg": _stats_zero(normal_jumps),
        "normal_error_jump_deg": _stats_zero(normal_err_jumps),
        "base_color_error_jump": _stats_zero(color_err_jumps),
        "base_color_error_jump_l2": _stats_zero(color_err_l2_jumps),
        "base_color_raw_jump": _stats_zero(color_raw_jumps),
        "skipped": skipped,
    }


def write_json(path, obj):
    path = os.path.abspath(path)
    d = os.path.dirname(path)
    if d:
        os.makedirs(d, exist_ok=True)
    text = json.dumps(obj, ensure_ascii=False, indent=2, allow_nan=False) + "\n"
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    return path


def build_parser():
    ap = argparse.ArgumentParser(
        prog="downstream_uvbake.py",
        description="AutoRemesher UV 下游指标与固定分辨率烘焙误差代理（numpy-only，输出 JSON）。",
    )
    ap.add_argument("mesh", help="input OBJ with v / vt / f v/vt corners")
    ap.add_argument("--json", default=None, metavar="PATH",
                    help="also write the metrics JSON to PATH")
    ap.add_argument("--resolution", type=int, default=512,
                    help="fixed texture/raster resolution R (default 512)")
    ap.add_argument("--sharp-angle", type=float, default=45.0,
                    help="dihedral threshold in degrees for sharp-edge seam alignment (default 45)")
    ap.add_argument("--uv-tol", type=float, default=1e-6,
                    help="UV mismatch tolerance in UV units for seam detection (default 1e-6)")
    return ap


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        mesh = load_obj(args.mesh)
        result = compute_metrics(mesh, resolution=args.resolution,
                                 sharp_angle=args.sharp_angle, uv_tol=args.uv_tol)
    except (OSError, ValueError) as exc:
        code = "io_error" if isinstance(exc, OSError) else "invalid_input"
        payload = dc.error_envelope(
            TOOL_NAME, TOOL_VERSION, code, str(exc),
            definitions={"bake_proxy": BAKE_PROXY_DEFINITION, "seam_continuity": SEAM_CONTINUITY_DEFINITION, "color_field_formula": COLOR_FIELD_FORMULA},
            limitations=list(REPORT_LIMITATIONS),
            directions=UVBAKE_DIRECTIONS,
        )
        sys.stderr.write("downstream_uvbake: %s\n" % exc)
        sys.stdout.write(dc.json_text(payload))
        return 2
    text = json.dumps(result, ensure_ascii=False, indent=2, allow_nan=False)
    if args.json:
        try:
            write_json(args.json, result)
        except OSError as exc:
            sys.stderr.write("downstream_uvbake: cannot write json %s: %s\n" % (args.json, exc))
            payload = dc.error_envelope(
                TOOL_NAME, TOOL_VERSION, "io_error", "cannot write json %s: %s" % (args.json, exc),
                definitions={"bake_proxy": BAKE_PROXY_DEFINITION, "seam_continuity": SEAM_CONTINUITY_DEFINITION, "color_field_formula": COLOR_FIELD_FORMULA},
                limitations=list(REPORT_LIMITATIONS),
                directions=UVBAKE_DIRECTIONS,
            )
            sys.stdout.write(dc.json_text(payload))
            return 2
    sys.stdout.write(text + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
