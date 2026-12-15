#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""下游细分代理基准（Catmull-Clark subd1/subd2 + 极限曲面，独立于 C++ 实现）。

只读度量：把一个四边控制网格做 Catmull-Clark 细分（支持折痕/边界规则），
逐层计算相对参考网格或解析曲面的偏差、法线连续性/偏离、封闭体积漂移与
折痕保形指标。只依赖 Python 标准库 + numpy（不依赖 scipy/PIL，也不调用
autoremesher 二进制）。

偏差口径：细分曲面的确定性采样点（每个四边面 9 个双线性采样点）到参考
曲面（解析距离或点到三角形最近距离）的距离；归一化统一除以控制网格包围盒
对角线（control bbox diagonal），因此跨尺度可比。

极限曲面层（顶层 "limit"）：
    在控制网格上按与 levels 完全相同的 Catmull-Clark 折痕/边界规则继续细分
    到有效深度 d（默认 --limit-depth 3；为控制内存/耗时，有效深度还受
    LIMIT_FACE_BUDGET 限制：选择满足 faces*4^d <= 131072 的最大 d，且 d >= 1），
    然后对最细一层网格的每个顶点施加 Catmull-Clark 极限顶点模板：
      * 光滑内部顶点（价数 n，n 条内部边且无折痕/边界）：Halstead-Kass-DeRose
        极限点 L = (n^2 v + 4 sum(e_i) + sum(f_i)) / (n (n + 5))，其中 e_i 为
        相邻边顶点，f_i 为各相邻四边面中与 v 相对的对角顶点；要求 n == 相邻面数
        且拓扑为流形内部顶点，否则退化为保持 v。
      * 恰有 2 条折痕/边界边的顶点（含开放边界链内部点）：三次 B 样条曲线极限
        L = (n1 + 4 v + n2) / 6，n1,n2 为两条折痕/边界边的另一端顶点。
      * 1 条或 >=3 条折痕/边界边的顶点（折痕端点、角点）：保持 v（角点规则）。
    折痕边集合随每层细分传播，边界边始终视为折痕边；非四边面策略、法线/体积/
    折痕指标与 levels 使用同一套函数。极限曲面用这些极限顶点之间的双线性四边
    面片近似（顶点位置是精确极限点，面片内部不是闭式双三次极限面），因此结果随
    有效深度收敛；docstring 中的“limit”指该离散极限曲面近似，不声称与某个
    特定 DCC 的极限曲面逐样本一致。开放网格沿用既有策略：边界按折痕规则处理，
    体积漂移 applicable=false；折痕 offset 仍按折痕顶点到原始控制折痕线段的
    距离定义（开放边界角点被边界平滑拉入时 offset 可为正，这是口径而非误差）。
    非流形边、退化控制网格等输入仍按既有错误码拒绝；非四边面按 --non-quad-policy
    的 error/skip 策略处理。适用条件：四边流形控制网格；闭合或开放均可。

与 CLI subd1RmsPctDiag / engineering_bench.subd1_rms_pct_diag 对齐：
    src/core/geom/deviation.cpp 的 subd1 点是输出控制网格做一层 Catmull-Clark
    后得到的全部顶点（面点 + 边点 + 顶点；只对 OBJ 输入表面 BVH 求最近距离），
    顶点/边界规则与 CLI 完全一致：流形边一律光滑（忽略折痕角阈值），边界顶点
    仅在恰好 2 条边界边时用 (6v + sum(boundary neighbors))/8，非流形边端点固定。
    subd1Rms 是这些点距离的未加权 RMS；subd1RmsPctDiag = subd1Rms * 100 /
    reference_bbox_diagonal（分母是输入/参考网格三角形所用顶点的包围盒对角线，
    不是控制网格对角线）。本工具在参考为 OBJ 时输出顶层 "cli_alignment"：
    复算同一控制网格（包括任意多边形面）上的 CLI 点集 RMS 与百分比，并记录与
    本工具 levels[0] 的差异：采样集合不同（CLI 只看一层细分后的顶点；本工具
    levels 每四边面取 9 个双线性采样点，面积偏置且包含面内点）、折痕规则不同
    （CLI 忽略 crease-angle，本工具默认 60 度会保留尖锐折痕）、归一化分母不同
    （CLI 用参考网格对角线并乘 100；本工具用控制网格对角线且输出比例）。因此
    数值只能在 crease-angle=0 且分母一致等条件下趋近，不存在可替换关系。
    结论：作为“补充离线复核”，不替换现有 CLI 运行时指标或工程门禁/基线
    （tools/metrics/engineering_bench.py 的 subd1_rms_pct_diag 门限保持不变）。
    参考网格若含退化三角形，主参考曲面按既有规则跳过并告警，而 CLI 的 BVH
    仍保留退化三角形用于最近距离；cli_alignment 为对齐而保留全部三角形，
    因此两处结果在该病态输入下可能不同（正常网格无差异）。

CLI 示例:
    python tools/metrics/downstream_subd.py control.obj \\
        --analytic sphere --sphere-radius 1.0 --max-level 2 \\
        --crease-angle 0 --json out.json
    python tools/metrics/downstream_subd.py control.obj \\
        --reference highpoly.obj --non-quad-policy error --json out.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import downstream_common as dc  # noqa: E402

SCHEMA = dc.SCHEMA
LEGACY_SCHEMA = "autoremesher.subd_bench.v1"
TOOL_NAME = "downstream_subd"
TOOL_VERSION = 1
REFERENCE_CACHE_VERSION = 1
_REFERENCE_CACHE_REQUIRED = (
    "cache_version", "sha256", "keep_degenerate_triangles", "triangles", "diagonal",
    "degenerate_triangles_skipped", "tri_normals", "cell", "keys", "ustart", "ucount",
    "tri_of", "n_tris", "a", "b", "c",
)

SUBD_DEFINITIONS = {
    "deviation": "Deterministic surface sample (9 bilinear points per quad) to reference mesh/analytic distance; *_norm divides by the control mesh bbox diagonal.",
    "normal": "Face normal continuity across interior edges (degrees) and face-normal deviation from the reference (degrees).",
    "volume": "Signed-volume drift of closed meshes relative to the control signed volume; open meshes report applicable=false.",
    "crease": "Sharp/boundary crease preservation: crease-vertex offset from the original control crease segments (normalized by control bbox diagonal) and dihedral drift from target (degrees).",
    "limit": "Exact Catmull-Clark limit vertex stencils on a face-budget-limited refinement level, evaluated with bilinear quad patches and the same metric definitions as levels.",
    "cli_alignment": "Offline recomputation of CLI subd1Rms/subd1RmsPctDiag (reference OBJ bbox diagonal denominator); comparison only, never replaces CLI metrics or gates.",
}

SUBD_LIMITATIONS = [
    "Deviation is deterministic sampled point-to-reference distance, not a Hausdorff or closed-form limit-surface distance.",
    "The limit layer uses exact limit vertex positions with bilinear quad patches, not a bicubic limit surface; refinement depth is capped by LIMIT_FACE_BUDGET.",
    "Crease handling keeps fully sharp creases/boundaries only; no semi-sharp crease weights.",
    "cli_alignment is an offline supplement: CLI and tool differ in sample set, crease rules and normalization denominator, so no bitwise equivalence is claimed.",
    "Open meshes are supported with boundary crease rules; volume drift is not applicable.",
]


def _surface_directions(prefix, value_prefix, group_prefix):
    base = prefix + "."
    return {
        base + "deviation.rms_norm": dc.metric(value_prefix + ".deviation.rms_norm", "lower", "bbox_diagonal_ratio", 0.0, group_prefix + "deviation", "Normalized RMS distance to reference."),
        base + "deviation.p95_norm": dc.metric(value_prefix + ".deviation.p95_norm", "lower", "bbox_diagonal_ratio", 0.0, group_prefix + "deviation", "Normalized p95 distance to reference."),
        base + "deviation.max_norm": dc.metric(value_prefix + ".deviation.max_norm", "lower", "bbox_diagonal_ratio", 0.0, group_prefix + "deviation", "Normalized max distance to reference."),
        base + "normal.deviation.rms_deg": dc.metric(value_prefix + ".normal.deviation.rms_deg", "lower", "degree", 0.0, group_prefix + "normal", "RMS face-normal deviation from reference (degrees)."),
        base + "normal.deviation.max_deg": dc.metric(value_prefix + ".normal.deviation.max_deg", "lower", "degree", 0.0, group_prefix + "normal", "Max face-normal deviation from reference (degrees)."),
        base + "normal.smooth_continuity.rms_deg": dc.metric(value_prefix + ".normal.smooth_continuity.rms_deg", "lower", "degree", 0.0, group_prefix + "normal", "RMS dihedral angle across smooth interior edges (degrees)."),
        base + "volume.rel_drift": dc.metric(value_prefix + ".volume.rel_drift", "lower", "ratio (abs volumetric drift / |control volume|)", 0.0, group_prefix + "volume", "Relative closed-volume drift; null when not applicable."),
        base + "crease.offset.rms_norm": dc.metric(value_prefix + ".crease.offset.rms_norm", "lower", "bbox_diagonal_ratio", 0.0, group_prefix + "crease", "Normalized RMS crease-vertex offset from original crease segments."),
        base + "crease.dihedral_drift_deg.rms_deg": dc.metric(value_prefix + ".crease.dihedral_drift_deg.rms_deg", "lower", "degree", 0.0, group_prefix + "crease", "RMS sharp-crease dihedral drift from target (degrees)."),
    }


SUBD_DIRECTIONS = {}
SUBD_DIRECTIONS.update(_surface_directions("levels[]", "metrics.levels[*]", "levels."))
SUBD_DIRECTIONS.update(_surface_directions("limit", "metrics.limit", "limit."))
SUBD_DIRECTIONS["cli_alignment.rms_pct_diag"] = dc.metric(
    "metrics.cli_alignment.rms_pct_diag", "lower", "percent_of_reference_bbox_diagonal",
    0.0, "cli_alignment", "CLI-aligned level-1 point RMS as percent of reference bbox diagonal.")


class SubdError(Exception):
    """带稳定错误码的输入/参数错误。"""

    def __init__(self, code, message):
        super().__init__(message)
        self.code = str(code)
        self.message = str(message)


# ---------------------------------------------------------------------------
# OBJ 读取与控制网格校验
# ---------------------------------------------------------------------------


def load_obj(path):
    """读取 OBJ 的 v/f（忽略 vt/vn/材质等），返回 (verts Nx3, faces list[list[int]])。"""
    if not os.path.isfile(path):
        raise SubdError("input_not_found", "OBJ file not found: %s" % path)
    verts = []
    faces = []
    try:
        handle = open(path, "r", encoding="utf-8", errors="replace")
    except OSError as exc:
        raise SubdError("input_unreadable", "cannot open OBJ %s: %s" % (path, exc))
    with handle:
        for lineno, raw in enumerate(handle, 1):
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            tag = parts[0]
            if tag == "v":
                if len(parts) < 4:
                    raise SubdError("invalid_obj", "%s:%d: vertex needs 3 coordinates" % (path, lineno))
                try:
                    verts.append((float(parts[1]), float(parts[2]), float(parts[3])))
                except ValueError:
                    raise SubdError("invalid_obj", "%s:%d: bad vertex coordinate" % (path, lineno))
            elif tag == "f":
                if len(parts) < 4:
                    raise SubdError("invalid_obj", "%s:%d: face has fewer than 3 vertices" % (path, lineno))
                idx = []
                for token in parts[1:]:
                    head = token.split("/")[0]
                    try:
                        value = int(head)
                    except ValueError:
                        raise SubdError("invalid_obj", "%s:%d: bad face index %r" % (path, lineno, token))
                    if value == 0:
                        raise SubdError("invalid_obj", "%s:%d: OBJ indices are 1-based" % (path, lineno))
                    if value > 0:
                        j = value - 1
                    else:
                        j = len(verts) + value
                    if j < 0 or j >= len(verts):
                        raise SubdError("invalid_obj", "%s:%d: vertex index out of range" % (path, lineno))
                    idx.append(j)
                if len(idx) >= 2 and idx[0] == idx[-1]:
                    idx.pop()
                if len(idx) < 3:
                    raise SubdError("invalid_obj", "%s:%d: degenerate face after closing-vertex strip" % (path, lineno))
                if len(set(idx)) != len(idx):
                    raise SubdError("invalid_obj", "%s:%d: face repeats a vertex index" % (path, lineno))
                faces.append(idx)
    if not verts:
        raise SubdError("invalid_obj", "%s: no vertices" % path)
    if not faces:
        raise SubdError("invalid_obj", "%s: no faces" % path)
    return np.asarray(verts, dtype=np.float64), faces


def _face_sizes(faces):
    hist = {}
    for face in faces:
        hist[len(face)] = hist.get(len(face), 0) + 1
    return hist


def _edge_incidence(faces):
    """无向边 -> 相邻面索引列表（按键 (min,max) 排序后的字典）。"""
    inc = {}
    for fi, face in enumerate(faces):
        count = len(face)
        for k in range(count):
            a = int(face[k])
            b = int(face[(k + 1) % count])
            key = (a, b) if a < b else (b, a)
            inc.setdefault(key, []).append(fi)
    return inc


def prepare_control(verts, faces, non_quad_policy):
    """校验控制网格并按策略处理非四边面；返回 (V, F_quads, meta, warnings)。"""
    if non_quad_policy not in ("error", "skip"):
        raise SubdError("invalid_arguments", "unknown non-quad policy: %r" % (non_quad_policy,))
    warnings = []
    input_face_count = len(faces)
    non_quad = [face for face in faces if len(face) != 4]
    if non_quad and non_quad_policy == "error":
        hist = _face_sizes(faces)
        raise SubdError(
            "non_quad_face",
            "control mesh has %d non-quad face(s) (face-size histogram %s); "
            "supply an all-quad cage or pass --non-quad-policy skip"
            % (len(non_quad), json.dumps({str(k): v for k, v in sorted(hist.items())})),
        )
    kept = [face for face in faces if len(face) == 4]
    skipped = len(faces) - len(kept)
    if non_quad and skipped:
        warnings.append("skipped %d non-quad face(s) by --non-quad-policy skip" % skipped)
    if not kept:
        raise SubdError("no_quad_faces", "no quad faces remain after applying the non-quad policy")

    used = np.unique(np.concatenate([np.asarray(face, dtype=np.int64) for face in kept]))
    v_count = len(verts)
    if used.size and (used.min() < 0 or used.max() >= v_count):
        raise SubdError("invalid_obj", "control face references a vertex index out of range")
    remap = np.full(v_count, -1, dtype=np.int64)
    remap[used] = np.arange(used.size, dtype=np.int64)
    V = np.asarray(verts, dtype=np.float64)[used]
    F = np.asarray(kept, dtype=np.int64)
    F = remap[F]
    dropped = int(v_count - used.size)
    if dropped:
        warnings.append("dropped %d unreferenced control vertices" % dropped)

    diagonal = float(np.linalg.norm(V.max(axis=0) - V.min(axis=0)))
    if not np.isfinite(diagonal) or diagonal <= 1e-12:
        raise SubdError("degenerate_control", "control mesh has zero/near-zero bounding-box diagonal")

    edge_inc = _edge_incidence(F)
    non_manifold = [key for key, inc in edge_inc.items() if len(inc) > 2]
    if non_manifold:
        key, inc = non_manifold[0], edge_inc[non_manifold[0]]
        raise SubdError(
            "non_manifold_edge",
            "control mesh has %d non-manifold edge(s) (edge %s shared by %d faces); "
            "Catmull-Clark rules need manifold input"
            % (len(non_manifold), key, len(inc)),
        )
    boundary_edges = sum(1 for inc in edge_inc.values() if len(inc) == 1)
    unit, areas = face_normals_areas(V, F)
    degenerate = int(np.sum(areas <= 1e-14 * diagonal * diagonal))
    if degenerate:
        warnings.append("control mesh has %d near-degenerate quad face(s)" % degenerate)

    meta = {
        "vertices": int(V.shape[0]),
        "faces": int(F.shape[0]),
        "quads": int(F.shape[0]),
        "input_faces": int(input_face_count),
        "non_quad_faces": int(len(non_quad)),
        "skipped_non_quads": int(skipped),
        "edges": int(len(edge_inc)),
        "boundary_edges": int(boundary_edges),
        "interior_edges": int(sum(1 for inc in edge_inc.values() if len(inc) == 2)),
        "is_closed": bool(boundary_edges == 0),
        "diagonal": diagonal,
        "bbox": {"min": [float(x) for x in V.min(axis=0)], "max": [float(x) for x in V.max(axis=0)]},
        "degenerate_faces": degenerate,
        "unreferenced_vertices_dropped": dropped,
    }
    return V, F, meta, warnings, edge_inc


# ---------------------------------------------------------------------------
# 几何基础：面法线/面积、体积、统计
# ---------------------------------------------------------------------------


def face_normals_areas(verts, faces):
    """Newell 面法线（单位向量）与多边形面积；退化面法线为 0。"""
    V = np.asarray(verts, dtype=np.float64)
    F = np.asarray(faces, dtype=np.int64)
    pts = V[F]  # (F, m, 3)
    nxt = np.roll(pts, -1, axis=1)
    nvec = np.cross(pts, nxt).sum(axis=1)  # 2 * area_vector
    length = np.linalg.norm(nvec, axis=1)
    unit = np.zeros_like(nvec)
    ok = length > 1e-30
    unit[ok] = nvec[ok] / length[ok, None]
    areas = 0.5 * length
    return unit, areas


def face_centroids(verts, faces):
    V = np.asarray(verts, dtype=np.float64)
    F = np.asarray(faces, dtype=np.int64)
    return V[F].mean(axis=1)


def signed_volume(verts, faces):
    """散度定理求有向体积（多边形从首顶点扇形三角化）。"""
    V = np.asarray(verts, dtype=np.float64)
    F = np.asarray(faces, dtype=np.int64)
    pts = V[F]
    v0 = pts[:, 0]
    total = 0.0
    for i in range(1, pts.shape[1] - 1):
        cr = np.cross(pts[:, i], pts[:, i + 1])
        total += float(np.sum(v0 * cr))
    return total / 6.0


def _stats(values):
    arr = np.asarray(values, dtype=np.float64)
    arr = arr[np.isfinite(arr)]
    if arr.size == 0:
        return {"metric_samples": 0, "mean": None, "rms": None, "p95": None, "max": None}
    return {
        "metric_samples": int(arr.size),
        "mean": float(arr.mean()),
        "rms": float(np.sqrt(np.mean(arr * arr))),
        "p95": float(np.percentile(arr, 95.0)),
        "max": float(arr.max()),
    }


def _degree_stats(angles):
    arr = np.asarray(angles, dtype=np.float64)
    arr = arr[np.isfinite(arr)]
    if arr.size == 0:
        return {"mean_deg": None, "rms_deg": None, "p95_deg": None, "max_deg": None}
    return {
        "mean_deg": float(arr.mean()),
        "rms_deg": float(np.sqrt(np.mean(arr * arr))),
        "p95_deg": float(np.percentile(arr, 95.0)),
        "max_deg": float(arr.max()),
    }


def _sample_indices(count, limit):
    if count <= limit:
        return np.arange(count, dtype=np.int64)
    return np.unique(np.round(np.linspace(0, count - 1, limit)).astype(np.int64))


# ---------------------------------------------------------------------------
# Catmull-Clark 细分（含折痕/边界规则）
# ---------------------------------------------------------------------------


def subdivide(verts, faces, crease_edges, crease_targets):
    """做一层 Catmull-Clark 细分。

    crease_edges: set[(a,b)] 无向折痕边（含边界边），折痕边使用 (a+b)/2 边点规则；
    crease_targets: dict[(a,b)] -> 目标二面角（度），边界边无目标。
    返回 (new_verts, new_faces, new_crease_edges, new_crease_targets)。
    """
    V = np.asarray(verts, dtype=np.float64)
    F = np.asarray(faces, dtype=np.int64)
    if F.ndim != 2 or F.shape[1] != 4:
        raise SubdError("internal_error", "subdivision expects a quad face array")
    n = int(V.shape[0])
    edge_faces = _edge_incidence(F)
    keys = sorted(edge_faces.keys())
    E = len(keys)
    if E == 0:
        raise SubdError("internal_error", "mesh has no edges")
    key_index = {key: i for i, key in enumerate(keys)}
    ea = np.array([key[0] for key in keys], dtype=np.int64)
    eb = np.array([key[1] for key in keys], dtype=np.int64)
    counts = np.array([len(edge_faces[key]) for key in keys], dtype=np.int64)
    inc0 = np.array([edge_faces[key][0] for key in keys], dtype=np.int64)
    inc1 = np.array([edge_faces[key][1] if len(edge_faces[key]) == 2 else -1 for key in keys], dtype=np.int64)

    crease_mask = np.array(
        [(key in crease_edges) or (counts[i] == 1) for i, key in enumerate(keys)], dtype=bool
    )
    face_points = V[F].mean(axis=1)

    mid = 0.5 * (V[ea] + V[eb])
    edge_points = mid.copy()
    smooth_edge = (counts == 2) & (~crease_mask)
    if smooth_edge.any():
        a = ea[smooth_edge]
        b = eb[smooth_edge]
        f0 = inc0[smooth_edge]
        f1 = inc1[smooth_edge]
        edge_points[smooth_edge] = 0.25 * (V[a] + V[b] + face_points[f0] + face_points[f1])

    sum_edges = np.zeros_like(V)
    deg_edges = np.zeros(n, dtype=np.int64)
    np.add.at(sum_edges, ea, mid)
    np.add.at(sum_edges, eb, mid)
    np.add.at(deg_edges, ea, 1)
    np.add.at(deg_edges, eb, 1)

    sum_faces = np.zeros_like(V)
    face_deg = np.zeros(n, dtype=np.int64)
    np.add.at(sum_faces, F.ravel(), np.repeat(face_points, 4, axis=0))
    np.add.at(face_deg, F.ravel(), np.ones(F.size, dtype=np.int64))

    crease_count = np.zeros(n, dtype=np.int64)
    crease_neigh = np.zeros_like(V)
    crease_idx = np.nonzero(crease_mask)[0]
    if crease_idx.size:
        ca = ea[crease_idx]
        cb = eb[crease_idx]
        np.add.at(crease_count, ca, 1)
        np.add.at(crease_count, cb, 1)
        np.add.at(crease_neigh, ca, V[cb])
        np.add.at(crease_neigh, cb, V[ca])

    new_V = V.copy()
    smooth_vertex = (crease_count == 0) & (face_deg > 0) & (deg_edges > 0)
    if smooth_vertex.any():
        nf = face_deg[smooth_vertex].astype(np.float64)
        r_avg = sum_edges[smooth_vertex] / deg_edges[smooth_vertex, None]
        f_avg = sum_faces[smooth_vertex] / nf[:, None]
        p = V[smooth_vertex]
        new_V[smooth_vertex] = (f_avg + 2.0 * r_avg + (nf[:, None] - 3.0) * p) / nf[:, None]
    crease_two = crease_count == 2
    new_V[crease_two] = (crease_neigh[crease_two] + 6.0 * V[crease_two]) / 8.0
    # 其余顶点（≥3 折痕的角点、单折痕端点、无面顶点）保持不动。

    new_verts = np.vstack([new_V, edge_points, face_points])

    # 新面：每个旧面角点生成 [v, out_edge_point, face_point, in_edge_point]。
    lo = np.minimum(F, np.roll(F, -1, axis=1))
    hi = np.maximum(F, np.roll(F, -1, axis=1))
    face_edge_idx = np.empty((F.shape[0], 4), dtype=np.int64)
    for k in range(4):
        face_edge_idx[:, k] = [
            key_index[(int(lo[i, k]), int(hi[i, k]))] for i in range(F.shape[0])
        ]
    offset_ep = n
    offset_fp = n + E
    centers = offset_fp + np.arange(F.shape[0], dtype=np.int64)
    blocks = []
    for k in range(4):
        e_out = offset_ep + face_edge_idx[:, k]
        e_in = offset_ep + face_edge_idx[:, (k - 1) % 4]
        blocks.append(np.stack([F[:, k], e_out, centers, e_in], axis=1))
    new_faces = np.stack(blocks, axis=1).reshape(-1, 4).astype(np.int64)

    new_crease_edges = set()
    new_crease_targets = {}
    for e_i in crease_idx:
        i = int(e_i)
        a = int(ea[i])
        b = int(eb[i])
        ep = offset_ep + i
        k1 = (a, ep) if a < ep else (ep, a)
        k2 = (ep, b) if ep < b else (b, ep)
        new_crease_edges.add(k1)
        new_crease_edges.add(k2)
        target = crease_targets.get((a, b))
        if target is not None:
            new_crease_targets[k1] = target
            new_crease_targets[k2] = target
    return new_verts, new_faces, new_crease_edges, new_crease_targets


def crease_edges_from_control(verts, faces, edge_inc, crease_angle_deg):
    """按二面角检测尖锐折痕边；边界边始终作为折痕边。返回 (set, targets)。"""
    unit, _ = face_normals_areas(verts, faces)
    crease = set()
    targets = {}
    for key, inc in edge_inc.items():
        if len(inc) == 1:
            crease.add(key)
        elif len(inc) == 2 and crease_angle_deg > 0.0:
            n0 = unit[inc[0]]
            n1 = unit[inc[1]]
            if np.linalg.norm(n0) < 0.5 or np.linalg.norm(n1) < 0.5:
                continue
            dot = float(np.clip(np.dot(n0, n1), -1.0, 1.0))
            ang = math.degrees(math.acos(dot))
            if ang > crease_angle_deg:
                crease.add(key)
                targets[key] = ang
    return crease, targets


# ---------------------------------------------------------------------------
# 参考曲面：解析夹具与 OBJ 网格距离查询
# ---------------------------------------------------------------------------


def _point_tri_dist(p, a, b, c):
    ab = b - a
    ac = c - a
    ap = p - a
    n = np.cross(ab, ac)
    nn = np.einsum("ij,ij->i", n, n)
    d_plane = np.full(p.shape[0], np.inf, dtype=np.float64)
    ok = nn > 1e-30
    outside = np.ones(p.shape[0], dtype=bool)
    if ok.any():
        n_ok = n[ok]
        ab_ok = ab[ok]
        ac_ok = ac[ok]
        ap_ok = ap[ok]
        t = np.einsum("ij,ij->i", n_ok, ap_ok) / nn[ok]
        q = ap_ok - t[:, None] * n_ok
        d00 = np.einsum("ij,ij->i", ab_ok, ab_ok)
        d01 = np.einsum("ij,ij->i", ab_ok, ac_ok)
        d11 = np.einsum("ij,ij->i", ac_ok, ac_ok)
        d20 = np.einsum("ij,ij->i", q, ab_ok)
        d21 = np.einsum("ij,ij->i", q, ac_ok)
        denom = d00 * d11 - d01 * d01
        safe = denom > 1e-30
        v = np.zeros_like(denom)
        w = np.zeros_like(denom)
        v[safe] = (d11[safe] * d20[safe] - d01[safe] * d21[safe]) / denom[safe]
        w[safe] = (d00[safe] * d21[safe] - d01[safe] * d20[safe]) / denom[safe]
        inside = safe & (v >= 0) & (w >= 0) & (v + w <= 1)
        # t is the parameter along the unnormalized normal n; Euclidean distance is |t|*|n|.
        n_len = np.sqrt(nn[ok])
        d_plane[ok] = np.where(inside, np.abs(t) * n_len, np.inf)
        outside[ok] = ~inside
    # 投影落在三角形内部的点只需平面距离；仅对其余点计算三条边段距离。
    dseg = np.full(p.shape[0], np.inf, dtype=np.float64)
    if outside.any():
        po = p[outside]
        ao = a[outside]
        bo = b[outside]
        co = c[outside]
        dseg[outside] = np.minimum(
            np.minimum(_seg_dist(po, ao, bo), _seg_dist(po, bo, co)),
            _seg_dist(po, co, ao),
        )
    return np.minimum(d_plane, dseg)


def _seg_dist(p, a, b):
    ab = b - a
    ap = p - a
    den = np.einsum("ij,ij->i", ab, ab)
    t = np.zeros(p.shape[0], dtype=np.float64)
    ok = den > 1e-30
    t[ok] = np.einsum("ij,ij->i", ap[ok], ab[ok]) / den[ok]
    np.clip(t, 0.0, 1.0, out=t)
    dv = p - (a + t[:, None] * ab)
    return np.sqrt(np.einsum("ij,ij->i", dv, dv))


class TriGrid(object):
    """均匀网格哈希 + 惰性 BVH 精确兜底：点到参考三角网格最近距离（精确点到三角形距离）。

    细网格负责近邻点的快速筛选：逐环搜索点所在单元的 Chebyshev 邻域，直到当前最优
    距离严格小于“尚未搜索区域”的几何下界（best < bound），即证明全局最优；在
    max_ring 环内没有证明最优的点（远点、跨多个网格环）交给惰性构建的三角形 BVH
    做精确分支限界查询，不再有 O(U×T) 的暴力回退。两条路径都按 (距离, 三角形索引)
    取最小，距离与三角形索引在浮点容差内与精确暴力枚举一致且确定。
    """

    def __init__(self, verts, tris):
        self.empty = True
        self.keys = np.zeros(0, dtype=np.int64)
        self._bvh = None
        if tris is None or len(tris) == 0:
            return
        self.empty = False
        tris = np.asarray(tris, dtype=np.int64)
        tv = np.asarray(verts, dtype=np.float64)[tris]
        self.a = np.ascontiguousarray(tv[:, 0])
        self.b = np.ascontiguousarray(tv[:, 1])
        self.c = np.ascontiguousarray(tv[:, 2])
        e0 = np.linalg.norm(self.b - self.a, axis=1)
        e1 = np.linalg.norm(self.c - self.b, axis=1)
        e2 = np.linalg.norm(self.a - self.c, axis=1)
        avg_e = float(np.mean(np.concatenate([e0, e1, e2]))) if len(tris) else 1.0
        self.cell = max(2.0 * avg_e, 1e-9)
        guard = 0
        while True:
            cmin = np.floor(tv.min(axis=1) / self.cell).astype(np.int64)
            cmax = np.floor(tv.max(axis=1) / self.cell).astype(np.int64)
            span = cmax - cmin + 1
            total = int(np.prod(span, axis=1, dtype=np.int64).sum())
            if total <= 40_000_000 or guard >= 8:
                break
            self.cell *= 1.5
            guard += 1
        T = int(tris.shape[0])
        cnt = np.prod(span, axis=1, dtype=np.int64)
        total = int(cnt.sum())
        tri_id = np.repeat(np.arange(T, dtype=np.int64), cnt)
        seg = np.repeat(np.cumsum(cnt) - cnt, cnt)
        lin = np.arange(total, dtype=np.int64) - seg
        sz = span[tri_id, 2]
        sy = span[tri_id, 1]
        iz = lin % sz
        rem = lin // sz
        iy = rem % sy
        ix = rem // sy
        keys = self._pack(cmin[tri_id, 0] + ix, cmin[tri_id, 1] + iy, cmin[tri_id, 2] + iz)
        order = np.argsort(keys, kind="stable")
        ks = keys[order]
        uniq, ustart, ucount = np.unique(ks, return_index=True, return_counts=True)
        self.keys = uniq
        self.ustart = ustart
        self.ucount = ucount
        self.tri_of = tri_id[order]
        self.n_tris = T

    @staticmethod
    def _pack(gx, gy, gz):
        off = 1 << 20
        x = (gx + off) & 0x1FFFFF
        y = (gy + off) & 0x1FFFFF
        z = (gz + off) & 0x1FFFFF
        return (x << 42) | (y << 21) | z

    @staticmethod
    def _ring_offsets(r):
        rng = np.arange(-r, r + 1, dtype=np.int64)
        gx, gy, gz = np.meshgrid(rng, rng, rng, indexing="ij")
        offs = np.stack([gx.ravel(), gy.ravel(), gz.ravel()], axis=1)
        if r > 0:
            offs = offs[np.abs(offs).max(axis=1) == r]
        return offs

    @staticmethod
    def _aabb_dist2(pts, mn, mx):
        q = np.maximum(np.maximum(mn - pts, pts - mx), 0.0)
        return np.einsum("ij,ij->i", q, q)

    def _build_bvh(self, leaf_size=8):
        tmin = np.minimum(np.minimum(self.a, self.b), self.c)
        tmax = np.maximum(np.maximum(self.a, self.b), self.c)
        cen = 0.5 * (tmin + tmax)
        bmin = []
        bmax = []
        left = []
        right = []
        bstart = []
        bcount = []
        leaf_ids = []

        def new_node():
            bmin.append(None)
            bmax.append(None)
            left.append(-1)
            right.append(-1)
            bstart.append(0)
            bcount.append(0)
            leaf_ids.append(None)
            return len(bmin) - 1

        root = new_node()
        stack = [(root, np.arange(self.n_tris, dtype=np.int64))]
        while stack:
            ni, ids = stack.pop()
            bmin[ni] = tmin[ids].min(axis=0)
            bmax[ni] = tmax[ids].max(axis=0)
            if ids.size <= leaf_size:
                leaf_ids[ni] = np.sort(ids)
                continue
            ext = bmax[ni] - bmin[ni]
            axis = int(np.argmax(ext))
            cvals = cen[ids, axis]
            mid = ids.size // 2
            part = np.argpartition(cvals, mid)
            lid = ids[part[:mid]]
            rid = ids[part[mid:]]
            lnode = new_node()
            rnode = new_node()
            left[ni] = lnode
            right[ni] = rnode
            stack.append((rnode, rid))
            stack.append((lnode, lid))

        leaf_order = []
        for ni in range(len(bmin)):
            ids = leaf_ids[ni]
            if ids is None:
                continue
            bstart[ni] = len(leaf_order)
            bcount[ni] = int(ids.size)
            leaf_order.extend(ids.tolist())
        return (
            np.asarray(bmin, dtype=np.float64),
            np.asarray(bmax, dtype=np.float64),
            np.asarray(left, dtype=np.int64),
            np.asarray(right, dtype=np.int64),
            np.asarray(bstart, dtype=np.int64),
            np.asarray(bcount, dtype=np.int64),
            np.asarray(leaf_order, dtype=np.int64),
        )

    def _ensure_bvh(self):
        if self._bvh is None:
            self._bvh = self._build_bvh()
        return self._bvh

    def _bvh_nearest(self, pts, best, best_tri):
        """对子集点做精确 BVH 分支限界查询，原地更新 (best, best_tri)。"""
        if pts.shape[0] == 0:
            return best, best_tri
        bmin, bmax, left, right, bstart, bcount, leaf_order = self._ensure_bvh()
        a, b, c = self.a, self.b, self.c
        stack = [(0, np.arange(pts.shape[0], dtype=np.int64))]
        while stack:
            ni, ids = stack.pop()
            if ids.size == 0:
                continue
            dd2 = self._aabb_dist2(pts[ids], bmin[ni], bmax[ni])
            # <=: 与当前最优等距的节点里仍可能有索引更小的等距三角形，保证 tie-break 一致。
            # 相对容差吸收平方距离比较的舍入误差，避免把等距节点的 tie-break 剪掉。
            best2 = np.square(best[ids])
            ids = ids[dd2 <= best2 + 1e-12 * np.maximum(best2, 1e-300)]
            if ids.size == 0:
                continue
            lnode = int(left[ni])
            if lnode < 0:
                cnt = int(bcount[ni])
                if cnt <= 0:
                    continue
                tids = leaf_order[int(bstart[ni]):int(bstart[ni]) + cnt]
                step = max(1, min(ids.size, int(200_000 // max(cnt, 1))))
                for cs in range(0, ids.size, step):
                    sub = ids[cs:cs + step]
                    m = sub.size
                    pp = np.repeat(pts[sub], cnt, axis=0)
                    aa = np.tile(a[tids], (m, 1))
                    bb = np.tile(b[tids], (m, 1))
                    cc = np.tile(c[tids], (m, 1))
                    d = _point_tri_dist(pp, aa, bb, cc).reshape(m, cnt)
                    local = np.argmin(d, axis=1)
                    rows = np.arange(m, dtype=np.int64)
                    ld = d[rows, local]
                    lt = tids[local]
                    better = (ld < best[sub]) | ((ld == best[sub]) & (lt < best_tri[sub]))
                    if better.any():
                        upd = sub[better]
                        best[upd] = ld[better]
                        best_tri[upd] = lt[better]
                continue
            rnode = int(right[ni])
            dl2 = self._aabb_dist2(pts[ids], bmin[lnode], bmax[lnode])
            dr2 = self._aabb_dist2(pts[ids], bmin[rnode], bmax[rnode])
            best2 = np.square(best[ids])
            tol = 1e-12 * np.maximum(best2, 1e-300)
            ml = dl2 <= best2 + tol
            mr = dr2 <= best2 + tol
            lid = ids[ml]
            rid = ids[mr]
            if lid.size and rid.size:
                # 先弹出更近的子节点，尽早收紧 best，后续节点剪枝更强。
                if float(np.mean(dl2[ml])) <= float(np.mean(dr2[mr])):
                    stack.append((rnode, rid))
                    stack.append((lnode, lid))
                else:
                    stack.append((lnode, lid))
                    stack.append((rnode, rid))
            else:
                if lid.size:
                    stack.append((lnode, lid))
                if rid.size:
                    stack.append((rnode, rid))
        return best, best_tri

    def nearest(self, pts, max_ring=8, margin=1, block=12000):
        # margin 仅为兼容旧调用签名保留；精确停止由 best < bound 判定，不依赖启发式余量。
        pts = np.asarray(pts, dtype=np.float64)
        P = int(pts.shape[0])
        best = np.full(P, np.inf, dtype=np.float64)
        best_tri = np.full(P, -1, dtype=np.int64)
        if self.empty or P == 0:
            return best, best_tri
        pc = np.floor(pts / self.cell).astype(np.int64)
        pending = np.arange(P, dtype=np.int64)
        # 细网格只用少量环（默认最多 2 环）给出高质量初始上界，剩余点交给 BVH 精确剪枝；
        # 更大的环数在均匀网格上要枚举 O(r^3) 单元且收益递减，max_ring 参数仍保留。
        ring_handoff = min(int(max_ring), 1)
        for r in range(max(0, ring_handoff) + 1):
            if pending.size == 0:
                break
            offs = self._ring_offsets(r)
            C = offs.shape[0]
            blk = max(256, min(block, int(1_200_000 // max(C, 1))))
            for s in range(0, pending.size, blk):
                idx = pending[s:s + blk]
                cells = pc[idx][:, None, :] + offs[None, :, :]
                qk = self._pack(
                    cells[:, :, 0].ravel(), cells[:, :, 1].ravel(), cells[:, :, 2].ravel()
                )
                pos = np.searchsorted(self.keys, qk)
                vpos = pos < self.keys.size
                vpos[vpos] = self.keys[pos[vpos]] == qk[vpos]
                if not vpos.any():
                    continue
                pid = np.repeat(idx, C)[vpos]
                tstart = self.ustart[pos[vpos]]
                tcnt = self.ucount[pos[vpos]]
                tot = int(tcnt.sum())
                pidx = np.repeat(pid, tcnt)
                seg = np.repeat(np.cumsum(tcnt) - tcnt, tcnt)
                tid = np.repeat(tstart, tcnt) + (np.arange(tot, dtype=np.int64) - seg)
                tid = self.tri_of[tid]
                d = _point_tri_dist(pts[pidx], self.a[tid], self.b[tid], self.c[tid])
                order = np.lexsort((tid, d, pidx))
                p_s = pidx[order]
                d_s = d[order]
                t_s = tid[order]
                first = np.ones(p_s.size, dtype=bool)
                first[1:] = p_s[1:] != p_s[:-1]
                p_u = p_s[first]
                d_u = d_s[first]
                t_u = t_s[first]
                better = (d_u < best[p_u]) | ((d_u == best[p_u]) & (t_u < best_tri[p_u]))
                if better.any():
                    upd = p_u[better]
                    best[upd] = d_u[better]
                    best_tri[upd] = t_u[better]
            # 已搜索区域为 pc±r 的单元立方体；任一未搜索三角形都在该立方体之外，
            # 其到点的距离不小于点到立方体补集的几何下界 bound。
            pp = pts[pending]
            low = (pc[pending] - r) * self.cell
            high = (pc[pending] + (r + 1)) * self.cell
            bound = np.min(np.minimum(pp - low, high - pp), axis=1)
            bpend = best[pending]
            satisfied = np.isfinite(bpend) & (bpend < bound)
            pending = pending[~satisfied]
        if pending.size:
            subbest = best[pending].copy()
            subtri = best_tri[pending].copy()
            self._bvh_nearest(pts[pending], subbest, subtri)
            best[pending] = subbest
            best_tri[pending] = subtri
        return best, best_tri

    def _bruteforce(self, pts):
        T = self.n_tris
        P = pts.shape[0]
        out_d = np.full(P, np.inf, dtype=np.float64)
        out_t = np.full(P, -1, dtype=np.int64)
        chunk = max(1, min(P, int(400_000 // max(T, 1))))
        for s in range(0, P, chunk):
            e = min(P, s + chunk)
            pc = pts[s:e]
            m = pc.shape[0]
            pp = np.repeat(pc, T, axis=0)
            aa = np.tile(self.a, (m, 1))
            bb = np.tile(self.b, (m, 1))
            cc = np.tile(self.c, (m, 1))
            d = _point_tri_dist(pp, aa, bb, cc).reshape(m, T)
            local = np.argmin(d, axis=1)
            out_d[s:e] = d[np.arange(m), local]
            out_t[s:e] = local
        return out_d, out_t

class _CacheInvalid(Exception):
    pass


def _file_sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        while True:
            block = handle.read(1 << 20)
            if not block:
                break
            digest.update(block)
    return digest.hexdigest()


def _reference_cache_filename(cache_dir, sha256, keep_degenerate_triangles):
    variant = "keepdeg" if keep_degenerate_triangles else "skipdeg"
    return os.path.join(
        cache_dir, "%s_v%d_%s.refcache.npz" % (sha256, REFERENCE_CACHE_VERSION, variant)
    )


def reference_cache_path(cache_dir, reference_path, keep_degenerate_triangles=False):
    """返回参考文件对应的缓存文件路径（键 = 内容 sha256 + 缓存格式版本 + 退化三角形策略）。"""
    sha = _file_sha256(reference_path)
    return _reference_cache_filename(cache_dir, sha, bool(keep_degenerate_triangles))


def _cache_int_scalar(data, key):
    arr = np.asarray(data[key])
    if arr.size != 1 or arr.dtype.kind not in "iu":
        raise _CacheInvalid("field %s is not an integer scalar" % key)
    return int(arr.reshape(-1)[0])


def _load_reference_cache(cache_path, expected_sha, keep_degenerate_triangles, path, warnings):
    try:
        with np.load(cache_path, allow_pickle=False) as data:
            files = set(data.files)
            if "cache_version" not in files:
                raise _CacheInvalid("missing cache_version")
            version = _cache_int_scalar(data, "cache_version")
            if version != REFERENCE_CACHE_VERSION:
                raise _CacheInvalid(
                    "cache version mismatch: found %d, expected %d"
                    % (version, REFERENCE_CACHE_VERSION)
                )
            if "sha256" not in files:
                raise _CacheInvalid("missing sha256")
            sha_arr = np.asarray(data["sha256"])
            if sha_arr.size != 1:
                raise _CacheInvalid("sha256 is not a scalar")
            sha = str(sha_arr.reshape(-1)[0])
            if sha != expected_sha:
                raise _CacheInvalid("sha256 mismatch: cache is for a different reference file")
            if "keep_degenerate_triangles" not in files:
                raise _CacheInvalid("missing keep_degenerate_triangles")
            kd = bool(_cache_int_scalar(data, "keep_degenerate_triangles"))
            if kd != bool(keep_degenerate_triangles):
                raise _CacheInvalid("keep_degenerate_triangles flag mismatch")
            missing = [key for key in _REFERENCE_CACHE_REQUIRED if key not in files]
            if missing:
                raise _CacheInvalid("missing fields: %s" % ", ".join(sorted(missing)))
            a = np.asarray(data["a"])
            b = np.asarray(data["b"])
            c = np.asarray(data["c"])
            if (a.ndim != 2 or a.shape[1] != 3 or a.shape != b.shape or a.shape != c.shape
                    or a.dtype.kind != "f" or b.dtype.kind != "f" or c.dtype.kind != "f"):
                raise _CacheInvalid("invalid triangle vertex arrays")
            T = int(a.shape[0])
            if T <= 0:
                raise _CacheInvalid("empty triangle arrays")
            tri_normals = np.asarray(data["tri_normals"])
            if tri_normals.shape != (T, 3) or tri_normals.dtype.kind != "f":
                raise _CacheInvalid("invalid tri_normals")
            if _cache_int_scalar(data, "triangles") != T or _cache_int_scalar(data, "n_tris") != T:
                raise _CacheInvalid("inconsistent triangle count")
            skipped = _cache_int_scalar(data, "degenerate_triangles_skipped")
            if skipped < 0:
                raise _CacheInvalid("negative degenerate_triangles_skipped")
            diagonal = float(np.asarray(data["diagonal"]).reshape(-1)[0]) if np.asarray(data["diagonal"]).size == 1 else float("nan")
            cell = float(np.asarray(data["cell"]).reshape(-1)[0]) if np.asarray(data["cell"]).size == 1 else float("nan")
            if not math.isfinite(diagonal) or diagonal < 0.0:
                raise _CacheInvalid("invalid diagonal")
            if not math.isfinite(cell) or cell <= 0.0:
                raise _CacheInvalid("invalid cell size")
            keys = np.asarray(data["keys"])
            ustart = np.asarray(data["ustart"])
            ucount = np.asarray(data["ucount"])
            tri_of = np.asarray(data["tri_of"])
            if (keys.ndim != 1 or ustart.ndim != 1 or ucount.ndim != 1 or tri_of.ndim != 1
                    or keys.dtype.kind not in "iu" or ustart.dtype.kind not in "iu"
                    or ucount.dtype.kind not in "iu" or tri_of.dtype.kind not in "iu"):
                raise _CacheInvalid("invalid grid array shapes/dtypes")
            if keys.size == 0 or keys.size != ustart.size or keys.size != ucount.size:
                raise _CacheInvalid("inconsistent grid key arrays")
            if keys.size > 1 and not bool(np.all(keys[1:] > keys[:-1])):
                raise _CacheInvalid("grid keys are not strictly sorted")
            if tri_of.size == 0:
                raise _CacheInvalid("empty tri_of")
            ustart64 = np.asarray(ustart, dtype=np.int64)
            ucount64 = np.asarray(ucount, dtype=np.int64)
            tri_of64 = np.asarray(tri_of, dtype=np.int64)
            if (np.any(ustart64 < 0) or np.any(ucount64 <= 0)
                    or np.any(ustart64 + ucount64 > tri_of64.size)):
                raise _CacheInvalid("grid offsets out of range")
            if np.any(tri_of64 < 0) or np.any(tri_of64 >= T):
                raise _CacheInvalid("tri_of index out of range")
            if not np.all(np.isfinite(a)) or not np.all(np.isfinite(b)) or not np.all(np.isfinite(c)):
                raise _CacheInvalid("non-finite triangle vertices")
            grid_arrays = {
                "a": np.ascontiguousarray(a, dtype=np.float64),
                "b": np.ascontiguousarray(b, dtype=np.float64),
                "c": np.ascontiguousarray(c, dtype=np.float64),
                "keys": np.ascontiguousarray(keys, dtype=np.int64),
                "ustart": np.ascontiguousarray(ustart64),
                "ucount": np.ascontiguousarray(ucount64),
                "tri_of": np.ascontiguousarray(tri_of64),
                "cell": cell,
                "n_tris": T,
            }
            tn = np.ascontiguousarray(tri_normals, dtype=np.float64)
    except _CacheInvalid:
        raise
    except Exception as exc:  # 损坏的 npz、截断文件、非 zip 等一律回退重建并告警
        raise _CacheInvalid("unreadable cache file: %s" % exc)
    ref = ReferenceSurface("obj", os.path.basename(path), path=path)
    grid = TriGrid.__new__(TriGrid)
    grid.empty = False
    grid._bvh = None
    grid.cell = grid_arrays["cell"]
    grid.keys = grid_arrays["keys"]
    grid.ustart = grid_arrays["ustart"]
    grid.ucount = grid_arrays["ucount"]
    grid.tri_of = grid_arrays["tri_of"]
    grid.n_tris = grid_arrays["n_tris"]
    grid.a = grid_arrays["a"]
    grid.b = grid_arrays["b"]
    grid.c = grid_arrays["c"]
    ref.grid = grid
    ref.tri_normals = tn
    ref.triangles = T
    ref.diagonal = diagonal
    ref.degenerate_triangles_skipped = skipped
    return ref


def _save_reference_cache(cache_path, ref, sha256, keep_degenerate_triangles):
    os.makedirs(os.path.dirname(cache_path), exist_ok=True)
    grid = ref.grid
    payload = {
        "cache_version": np.int64(REFERENCE_CACHE_VERSION),
        "sha256": np.asarray(sha256),
        "keep_degenerate_triangles": np.int64(1 if keep_degenerate_triangles else 0),
        "triangles": np.int64(ref.triangles),
        "diagonal": np.float64(ref.diagonal),
        "degenerate_triangles_skipped": np.int64(ref.degenerate_triangles_skipped),
        "tri_normals": np.ascontiguousarray(ref.tri_normals, dtype=np.float64),
        "cell": np.float64(grid.cell),
        "keys": np.ascontiguousarray(grid.keys, dtype=np.int64),
        "ustart": np.ascontiguousarray(grid.ustart, dtype=np.int64),
        "ucount": np.ascontiguousarray(grid.ucount, dtype=np.int64),
        "tri_of": np.ascontiguousarray(grid.tri_of, dtype=np.int64),
        "n_tris": np.int64(grid.n_tris),
        "a": np.ascontiguousarray(grid.a, dtype=np.float64),
        "b": np.ascontiguousarray(grid.b, dtype=np.float64),
        "c": np.ascontiguousarray(grid.c, dtype=np.float64),
    }
    tmp = cache_path + ".tmp-%d" % os.getpid()
    try:
        with open(tmp, "wb") as handle:
            np.savez(handle, **payload)
        os.replace(tmp, cache_path)
    finally:
        if os.path.exists(tmp):
            try:
                os.remove(tmp)
            except OSError:
                pass



def _validate_analytic_params(analytic, params):
    p = dict(params or {})
    if analytic == "sphere":
        r = float(p.get("radius", 1.0))
        if not math.isfinite(r) or r <= 0.0:
            raise SubdError("invalid_analytic_param", "sphere radius must be > 0")
        return {"radius": r}
    if analytic == "cylinder":
        r = float(p.get("radius", 1.0))
        h = float(p.get("height", 2.0))
        if not math.isfinite(r) or r <= 0.0 or not math.isfinite(h) or h <= 0.0:
            raise SubdError("invalid_analytic_param", "cylinder radius and height must be > 0")
        return {"radius": r, "height": h}
    if analytic == "box":
        size = [float(x) for x in p.get("size", [1.0, 1.0, 1.0])]
        if len(size) != 3 or any((not math.isfinite(x)) or x <= 0.0 for x in size):
            raise SubdError("invalid_analytic_param", "box size must have 3 positive extents")
        return {"size": size}
    if analytic == "plane":
        return {}
    raise SubdError("invalid_arguments", "unknown analytic reference: %r" % (analytic,))


def analytic_distance_normal(analytic, params, points):
    """返回 (distance, unit_normal)；解析曲面的表面距离（非实体内外距离）。"""
    pts = np.asarray(points, dtype=np.float64)
    P = pts.shape[0]
    if analytic == "plane":
        dist = np.abs(pts[:, 2])
        normal = np.zeros_like(pts)
        normal[:, 2] = 1.0
        return dist, normal
    if analytic == "sphere":
        radius = params["radius"]
        r = np.linalg.norm(pts, axis=1)
        dist = np.abs(r - radius)
        normal = np.zeros_like(pts)
        ok = r > 1e-15
        normal[ok] = pts[ok] / r[ok, None]
        normal[~ok, 2] = 1.0
        return dist, normal
    if analytic == "cylinder":
        radius = params["radius"]
        half_h = 0.5 * params["height"]
        x = pts[:, 0]
        y = pts[:, 1]
        z = pts[:, 2]
        r = np.hypot(x, y)
        az = np.abs(z)
        dr = r - radius
        d_lat = np.where(az <= half_h, np.abs(dr), np.sqrt(dr * dr + (az - half_h) ** 2))
        d_cap = np.where(r <= radius, np.abs(az - half_h), np.sqrt(dr * dr + (az - half_h) ** 2))
        use_lat = d_lat <= d_cap
        dist = np.minimum(d_lat, d_cap)
        normal = np.zeros_like(pts)
        radial = np.zeros_like(pts)
        ok_r = r > 1e-15
        radial[ok_r, 0] = x[ok_r] / r[ok_r]
        radial[ok_r, 1] = y[ok_r] / r[ok_r]
        radial[~ok_r, 0] = 1.0
        cap = np.zeros_like(pts)
        cap[:, 2] = np.where(z >= 0.0, 1.0, -1.0)
        normal = np.where(use_lat[:, None], radial, cap)
        return dist, normal
    if analytic == "box":
        half = 0.5 * np.asarray(params["size"], dtype=np.float64)
        q = np.abs(pts) - half[None, :]
        outside_d = np.linalg.norm(np.maximum(q, 0.0), axis=1)
        inside_d = -np.max(q, axis=1)
        inside = np.all(q <= 0.0, axis=1)
        dist = np.where(inside, inside_d, outside_d)
        clamped = np.clip(pts, -half[None, :], half[None, :])
        diff = pts - clamped
        dn = np.linalg.norm(diff, axis=1)
        normal = np.zeros_like(pts)
        out = dn > 1e-15
        if out.any():
            normal[out] = diff[out] / dn[out, None]
        ins = ~out
        if ins.any():
            qq = np.abs(pts[ins]) - half[None, :]
            axis = np.argmax(qq, axis=1)
            rows = np.arange(pts[ins].shape[0])
            signs = np.sign(pts[ins][rows, axis])
            signs[signs == 0.0] = 1.0
            vec = np.zeros((pts[ins].shape[0], 3), dtype=np.float64)
            vec[rows, axis] = signs
            normal[ins] = vec
        return dist, normal
    raise SubdError("invalid_arguments", "unknown analytic reference: %r" % (analytic,))


class ReferenceSurface(object):
    def __init__(self, kind, name, params=None, path=None):
        self.kind = kind
        self.name = name
        self.params = params or {}
        self.path = path
        self.grid = None
        self.tri_normals = None
        self.triangles = None
        self.diagonal = None
        self.degenerate_triangles_skipped = 0

    @classmethod
    def analytic(cls, name, params):
        params = _validate_analytic_params(name, params)
        return cls("analytic", name, params=params)

    @classmethod
    def from_obj(cls, path, warnings, keep_degenerate_triangles=False, cache_dir=None):
        sha256 = None
        cache_path = None
        if cache_dir:
            try:
                sha256 = _file_sha256(path)
                cache_path = _reference_cache_filename(cache_dir, sha256, keep_degenerate_triangles)
            except OSError:
                # 文件读取失败由随后的 load_obj 报原有错误；缓存不介入。
                cache_path = None
        if cache_path is not None and os.path.isfile(cache_path):
            try:
                cached = _load_reference_cache(
                    cache_path, sha256, bool(keep_degenerate_triangles), path, warnings
                )
            except _CacheInvalid as exc:
                warnings.append(
                    "reference cache ignored (%s); rebuilding from %s"
                    % (exc, os.path.basename(path))
                )
            else:
                skipped = cached.degenerate_triangles_skipped
                if skipped and not keep_degenerate_triangles:
                    warnings.append(
                        "reference mesh had %d degenerate triangle(s) skipped" % skipped
                    )
                return cached
        verts, faces = load_obj(path)
        tris = []
        for face in faces:
            if len(face) == 3:
                tris.append(face)
            else:
                for i in range(1, len(face) - 1):
                    tris.append([face[0], face[i], face[i + 1]])
        if not tris:
            raise SubdError("reference_no_triangles", "reference mesh has no triangles: %s" % path)
        T = np.asarray(tris, dtype=np.int64)
        a = verts[T[:, 0]]
        b = verts[T[:, 1]]
        c = verts[T[:, 2]]
        cr = np.cross(b - a, c - a)
        area2 = np.linalg.norm(cr, axis=1)
        used_ref = np.unique(T.ravel())
        diag = float(np.linalg.norm(verts[used_ref].max(axis=0) - verts[used_ref].min(axis=0)))
        if keep_degenerate_triangles:
            keep = np.ones(T.shape[0], dtype=bool)
        else:
            keep = area2 > max(1e-30, 1e-14 * diag * diag)
        skipped = int((~keep).sum())
        if skipped and not keep_degenerate_triangles:
            warnings.append("reference mesh had %d degenerate triangle(s) skipped" % skipped)
        T = T[keep]
        if T.shape[0] == 0:
            raise SubdError("reference_degenerate", "reference mesh has only degenerate triangles: %s" % path)
        cr = cr[keep]
        norms = np.linalg.norm(cr, axis=1)
        tn = np.zeros_like(cr)
        ok_n = norms > 0.0
        tn[ok_n] = cr[ok_n] / norms[ok_n, None]
        ref = cls("obj", os.path.basename(path), path=path)
        ref.grid = TriGrid(verts, T)
        ref.tri_normals = tn
        ref.triangles = int(T.shape[0])
        ref.diagonal = diag
        ref.degenerate_triangles_skipped = skipped
        if cache_path is not None:
            try:
                _save_reference_cache(cache_path, ref, sha256, bool(keep_degenerate_triangles))
            except Exception as exc:
                warnings.append(
                    "reference cache write failed (%s); continuing without cache" % exc
                )
        return ref

    def meta(self):
        if self.kind == "analytic":
            return {"kind": "analytic", "name": self.name, "params": dict(self.params)}
        return {
            "kind": "obj",
            "name": self.name,
            "path": self.path,
            "triangles": int(self.triangles),
            "diagonal": float(self.diagonal),
            "degenerate_triangles_skipped": int(self.degenerate_triangles_skipped),
        }

    def evaluate(self, points, want_normals=False):
        pts = np.asarray(points, dtype=np.float64)
        if self.kind == "analytic":
            dist, normal = analytic_distance_normal(self.name, self.params, pts)
            return dist, (normal if want_normals else None), 0
        dist, tri = self.grid.nearest(pts)
        unresolved = int(np.sum(~np.isfinite(dist)))
        normal = None
        if want_normals:
            normal = np.zeros_like(pts)
            ok = tri >= 0
            normal[ok] = self.tri_normals[tri[ok]]
        return dist, normal, unresolved


# ---------------------------------------------------------------------------
# 曲面采样与各项指标
# ---------------------------------------------------------------------------


_SAMPLE_UV = (
    (0.0, 0.0), (0.5, 0.0), (1.0, 0.0),
    (0.0, 0.5), (0.5, 0.5), (1.0, 0.5),
    (0.0, 1.0), (0.5, 1.0), (1.0, 1.0),
)


def _quad_points(verts, faces, uv):
    p = verts[faces]  # (F, 4, 3)
    u, v = uv
    w0 = (1.0 - u) * (1.0 - v)
    w1 = u * (1.0 - v)
    w2 = u * v
    w3 = (1.0 - u) * v
    return w0 * p[:, 0] + w1 * p[:, 1] + w2 * p[:, 2] + w3 * p[:, 3]


def sample_surface(verts, faces, max_samples):
    """确定性双线性采样：每四边面 9 个固定 (u,v) 点；超出上限用等距抽样。"""
    F = np.asarray(faces, dtype=np.int64)
    per = len(_SAMPLE_UV)
    available = int(F.shape[0] * per)
    if available <= max_samples:
        pts = np.concatenate([_quad_points(verts, F, uv) for uv in _SAMPLE_UV], axis=0)
        return pts, available
    sel = np.unique(np.round(np.linspace(0, available - 1, max_samples)).astype(np.int64))
    pts = np.empty((sel.size, 3), dtype=np.float64)
    for pidx, uv in enumerate(_SAMPLE_UV):
        mask = (sel % per) == pidx
        if mask.any():
            pts[mask] = _quad_points(verts, F[sel[mask] // per], uv)
    return pts, available


def _norm_continuity_metrics(unit, edge_inc, crease_set):
    f0 = []
    f1 = []
    smooth = []
    for key, inc in edge_inc.items():
        if len(inc) != 2:
            continue
        f0.append(inc[0])
        f1.append(inc[1])
        smooth.append(key not in crease_set)
    if f0:
        i0 = np.asarray(f0, dtype=np.int64)
        i1 = np.asarray(f1, dtype=np.int64)
        n0 = unit[i0]
        n1 = unit[i1]
        ln0 = np.sqrt(np.einsum("ij,ij->i", n0, n0))
        ln1 = np.sqrt(np.einsum("ij,ij->i", n1, n1))
        valid = ~((ln0 < 0.5) | (ln1 < 0.5))
        dots = np.clip(np.einsum("ij,ij->i", n0[valid], n1[valid]), -1.0, 1.0)
        all_arr = np.degrees(np.arccos(dots))
        smask = np.asarray(smooth, dtype=bool)
        smooth_arr = all_arr[smask[valid]]
    else:
        all_arr = np.zeros(0, dtype=np.float64)
        smooth_arr = np.zeros(0, dtype=np.float64)
    all_stats = _degree_stats(all_arr)
    all_stats["edges"] = int(all_arr.size)
    all_stats["over_10deg"] = int(np.sum(all_arr > 10.0)) if all_arr.size else 0
    all_stats["over_30deg"] = int(np.sum(all_arr > 30.0)) if all_arr.size else 0
    smooth_stats = _degree_stats(smooth_arr)
    smooth_stats["edges"] = int(smooth_arr.size)
    smooth_stats["over_10deg"] = int(np.sum(smooth_arr > 10.0)) if smooth_arr.size else 0
    smooth_stats["over_30deg"] = int(np.sum(smooth_arr > 30.0)) if smooth_arr.size else 0
    return all_stats, smooth_stats


def _normal_deviation_metrics(level_V, level_F, face_unit, face_centroid, reference, max_samples):
    if reference is None:
        return None
    F_count = int(level_F.shape[0])
    idx = _sample_indices(F_count, max_samples)
    pts = face_centroid[idx]
    dist, normal, unresolved = reference.evaluate(pts, want_normals=True)
    units = face_unit[idx]
    valid = (
        np.isfinite(dist)
        & (np.linalg.norm(units, axis=1) > 0.5)
        & (np.linalg.norm(normal, axis=1) > 0.5)
    )
    angles = np.zeros(0, dtype=np.float64)
    if valid.any():
        dots = np.clip(np.einsum("ij,ij->i", units[valid], normal[valid]), -1.0, 1.0)
        angles = np.degrees(np.arccos(dots))
    stats = _degree_stats(angles)
    stats.update(
        {
            "samples": int(idx.size),
            "resolved": int(valid.sum()),
            "unresolved": int(unresolved),
        }
    )
    return stats


def _point_segments_distance(points, seg_a, seg_b):
    P = points.shape[0]
    best2 = np.full(P, np.inf, dtype=np.float64)
    for i in range(seg_a.shape[0]):
        a = seg_a[i]
        ab = seg_b[i] - a
        diff = points - a[None, :]
        den = float(np.dot(ab, ab))
        if den <= 1e-30:
            d2 = np.einsum("ij,ij->i", diff, diff)
        else:
            t = np.clip((diff @ ab) / den, 0.0, 1.0)
            dv = diff - t[:, None] * ab[None, :]
            d2 = np.einsum("ij,ij->i", dv, dv)
        np.minimum(best2, d2, out=best2)
    return np.sqrt(best2)


def _crease_metrics(level_V, level_F, crease_set, crease_targets, edge_inc, unit, diagonal,
                    original_crease_edges, control_V):
    crease_edges = set(crease_set)
    boundary_creases = 0
    for key in crease_edges:
        inc = edge_inc.get(key)
        if inc is not None and len(inc) == 1:
            boundary_creases += 1
    sharp_edges = sum(1 for key in crease_edges if key in crease_targets)
    if not crease_edges:
        return {
            "applicable": False,
            "reason": "control mesh has no sharp crease or boundary edges",
            "crease_edges": 0,
            "sharp_crease_edges": 0,
            "boundary_crease_edges": 0,
            "crease_vertices": 0,
            "offset": None,
            "dihedral_drift_deg": {"edges": 0, "mean_deg": None, "rms_deg": None, "p95_deg": None, "max_deg": None},
        }
    crease_vertices = sorted({v for key in crease_edges for v in key})
    cpts = level_V[np.asarray(crease_vertices, dtype=np.int64)]
    orig_keys = sorted(original_crease_edges)
    seg_a = np.array([control_V[k[0]] for k in orig_keys], dtype=np.float64)
    seg_b = np.array([control_V[k[1]] for k in orig_keys], dtype=np.float64)
    offsets = _point_segments_distance(cpts, seg_a, seg_b)
    off_norm = offsets / diagonal
    off_stats = _stats(offsets)
    offset = {
        "mean": off_stats["mean"],
        "rms": off_stats["rms"],
        "p95": off_stats["p95"],
        "max": off_stats["max"],
        "mean_norm": None if off_stats["mean"] is None else float(off_stats["mean"] / diagonal),
        "rms_norm": None if off_stats["rms"] is None else float(off_stats["rms"] / diagonal),
        "p95_norm": None if off_stats["p95"] is None else float(off_stats["p95"] / diagonal),
        "max_norm": None if off_stats["max"] is None else float(off_stats["max"] / diagonal),
        "energy": float(np.mean(off_norm * off_norm)) if off_norm.size else None,
    }
    drifts = []
    for key, target in crease_targets.items():
        if key not in crease_edges:
            continue
        inc = edge_inc.get(key)
        if inc is None or len(inc) != 2:
            continue
        n0 = unit[inc[0]]
        n1 = unit[inc[1]]
        if np.linalg.norm(n0) < 0.5 or np.linalg.norm(n1) < 0.5:
            continue
        dot = float(np.clip(np.dot(n0, n1), -1.0, 1.0))
        actual = math.degrees(math.acos(dot))
        drifts.append(abs(actual - float(target)))
    drift_arr = np.asarray(drifts, dtype=np.float64)
    drift_arr = drift_arr[np.isfinite(drift_arr)]
    drift_stats = _degree_stats(drift_arr)
    drift_stats["edges"] = int(drift_arr.size)
    return {
        "applicable": True,
        "crease_edges": int(len(crease_edges)),
        "sharp_crease_edges": int(sharp_edges),
        "boundary_crease_edges": int(boundary_creases),
        "crease_vertices": int(len(crease_vertices)),
        "offset": offset,
        "dihedral_drift_deg": drift_stats,
    }


def _volume_metrics(level_V, level_F, control_signed, diagonal, level_closed, boundary_edges):
    if not level_closed or control_signed is None:
        return {
            "applicable": False,
            "reason": "mesh is open (boundary_edges=%d) or control is not closed" % boundary_edges,
        }
    if abs(control_signed) <= 1e-15 * diagonal ** 3:
        return {"applicable": False, "reason": "control signed volume is near zero"}
    level_signed = signed_volume(level_V, level_F)
    abs_drift = abs(level_signed - control_signed)
    return {
        "applicable": True,
        "signed": float(level_signed),
        "control_signed": float(control_signed),
        "abs_drift": float(abs_drift),
        "rel_drift": float(abs_drift / abs(control_signed)),
        "change_ratio": float((level_signed - control_signed) / abs(control_signed)),
        "drift_norm": float(abs_drift / (diagonal ** 3)),
    }


# ---------------------------------------------------------------------------
# Catmull-Clark 极限顶点位置与 CLI subd1RmsPctDiag 对齐
# ---------------------------------------------------------------------------


LIMIT_FACE_BUDGET = 131072


def catmull_clark_limit_positions(verts, faces, crease_edges):
    """对全四边网格的顶点施加 Catmull-Clark 极限位置模板（折痕/边界同 subdivide）。

    返回 (limit_verts Nx3)。说明见模块 docstring 的“极限曲面层”：
    光滑内部顶点用 Halstead-Kass-DeRose 模板，2 条折痕/边界边顶点用三次 B 样条
    曲线极限 (n1 + 4v + n2)/6，角点/端点保持不动。连续规则与 subdivide 一致。
    """
    V = np.asarray(verts, dtype=np.float64)
    F = np.asarray(faces, dtype=np.int64)
    if F.ndim != 2 or F.shape[1] != 4:
        raise SubdError("internal_error", "limit positions expect a quad face array")
    n = int(V.shape[0])
    edge_inc = _edge_incidence(F)
    keys = sorted(edge_inc.keys())
    if not keys:
        raise SubdError("internal_error", "mesh has no edges")
    ea = np.array([key[0] for key in keys], dtype=np.int64)
    eb = np.array([key[1] for key in keys], dtype=np.int64)
    mid = 0.5 * (V[ea] + V[eb])
    deg_edges = np.zeros(n, dtype=np.int64)
    sum_edges = np.zeros_like(V)
    np.add.at(deg_edges, ea, 1)
    np.add.at(deg_edges, eb, 1)
    np.add.at(sum_edges, ea, mid)
    np.add.at(sum_edges, eb, mid)

    crease_count = np.zeros(n, dtype=np.int64)
    crease_sum = np.zeros_like(V)
    bad_vertex = np.zeros(n, dtype=bool)
    for key in keys:
        inc = edge_inc[key]
        a, b = key
        if len(inc) != 2:
            bad_vertex[a] = True
            bad_vertex[b] = True
        if len(inc) == 1 or key in crease_edges:
            crease_count[a] += 1
            crease_count[b] += 1
            crease_sum[a] += V[b]
            crease_sum[b] += V[a]

    face_points = V[F].mean(axis=1)
    sum_faces = np.zeros_like(V)
    face_deg = np.zeros(n, dtype=np.int64)
    diag_sum = np.zeros_like(V)
    for k in range(4):
        np.add.at(sum_faces, F[:, k], face_points)
        np.add.at(face_deg, F[:, k], 1)
        np.add.at(diag_sum, F[:, k], V[F[:, (k + 2) % 4]])

    limit = V.copy()
    smooth = (crease_count == 0) & (~bad_vertex) & (face_deg > 0) & (deg_edges == face_deg)
    if smooth.any():
        nf = face_deg[smooth].astype(np.float64)
        limit[smooth] = (
            nf[:, None] * nf[:, None] * V[smooth]
            + 4.0 * sum_edges[smooth]
            + diag_sum[smooth]
        ) / (nf * (nf + 5.0))[:, None]
    crease_two = crease_count == 2
    if crease_two.any():
        limit[crease_two] = (4.0 * V[crease_two] + crease_sum[crease_two]) / 6.0
    return limit


def cli_subd1_points(verts, faces):
    """复算 src/core/geom/deviation.cpp subd1 点集（任意多边形面，规则逐条对齐）。

    点集 = 所有面点 + 所有边点 + 所有顶点一层更新点；流形边一律光滑（无折痕角
    检测），边界顶点仅在 boundaryCount==2 时用边界规则，非流形边端点保持不动。
    返回 (points Nx3, counts dict)。
    """
    V = np.asarray(verts, dtype=np.float64)
    n = int(V.shape[0])
    face_list = [[int(x) for x in face] for face in faces]
    face_points = np.zeros((len(face_list), 3), dtype=np.float64)
    raw_edges = []
    for fi, face in enumerate(face_list):
        valid = [vi for vi in face if 0 <= vi < n]
        if valid:
            face_points[fi] = V[valid].mean(axis=0)
        m = len(face)
        for k in range(m):
            a = face[k]
            b = face[(k + 1) % m]
            if a == b or a < 0 or b < 0 or a >= n or b >= n:
                continue
            key = (a, b) if a < b else (b, a)
            raw_edges.append((key[0], key[1], fi))
    raw_edges.sort()
    edge_face_sum = np.zeros_like(V)
    edge_mid_sum = np.zeros_like(V)
    edge_count = np.zeros(n, dtype=np.int64)
    boundary_nbr_sum = np.zeros_like(V)
    boundary_count = np.zeros(n, dtype=np.int64)
    is_nonmanifold = np.zeros(n, dtype=bool)
    edge_points = []
    i = 0
    total = len(raw_edges)
    while i < total:
        u, v = raw_edges[i][0], raw_edges[i][1]
        j = i + 1
        while j < total and raw_edges[j][0] == u and raw_edges[j][1] == v:
            j += 1
        mid = 0.5 * (V[u] + V[v])
        mult = j - i
        if mult == 2:
            f0 = raw_edges[i][2]
            f1 = raw_edges[i + 1][2]
            edge_points.append(0.25 * (V[u] + V[v] + face_points[f0] + face_points[f1]))
            fp_avg = 0.5 * (face_points[f0] + face_points[f1])
            edge_face_sum[u] += fp_avg
            edge_face_sum[v] += fp_avg
            edge_mid_sum[u] += mid
            edge_mid_sum[v] += mid
            edge_count[u] += 1
            edge_count[v] += 1
        else:
            edge_points.append(mid)
            if mult == 1:
                boundary_nbr_sum[u] += V[v]
                boundary_nbr_sum[v] += V[u]
                boundary_count[u] += 1
                boundary_count[v] += 1
            elif mult > 2:
                is_nonmanifold[u] = True
                is_nonmanifold[v] = True
            if mult <= 2:
                edge_count[u] += 1
                edge_count[v] += 1
        i = j
    vertex_points = V.copy()
    for v in range(n):
        if is_nonmanifold[v]:
            continue
        if boundary_count[v] == 2:
            vertex_points[v] = (6.0 * V[v] + boundary_nbr_sum[v]) / 8.0
        elif boundary_count[v] == 0 and edge_count[v] >= 3:
            nf = float(edge_count[v])
            f_avg = edge_face_sum[v] / nf
            r_avg = edge_mid_sum[v] / nf
            vertex_points[v] = (f_avg + 2.0 * r_avg + (nf - 3.0) * V[v]) / nf
    edge_arr = np.asarray(edge_points, dtype=np.float64).reshape(-1, 3)
    points = np.vstack([face_points, edge_arr, vertex_points])
    counts = {
        "face_points": int(face_points.shape[0]),
        "edge_points": int(edge_arr.shape[0]),
        "vertex_points": int(n),
    }
    return points, counts


def cli_subd1_stats(verts, faces, reference):
    """在给定控制网格上复算 CLI 的 subd1Rms/subd1RmsPctDiag（reference 须为 OBJ）。"""
    if reference is None or reference.kind != "obj":
        raise SubdError("invalid_arguments", "cli_subd1_stats requires an OBJ reference surface")
    points, counts = cli_subd1_points(verts, faces)
    dist, _, _ = reference.evaluate(points, want_normals=False)
    finite = np.isfinite(dist)
    valid = dist[finite]
    stats = _stats(valid)
    diag = float(reference.diagonal)
    rms = stats["rms"]
    max_v = stats["max"]
    if diag > 1e-20 and rms is not None:
        rms_pct = float(rms * 100.0 / diag)
        max_pct = float(max_v * 100.0 / diag)
    else:
        rms_pct = 0.0 if rms is not None else None
        max_pct = 0.0 if max_v is not None else None
    return {
        "method": "cli_subd1_point_cloud",
        "diag": diag,
        "diag_source": "reference_bbox_diagonal",
        "samples": int(valid.size),
        "total_points": int(points.shape[0]),
        "unresolved": int((~finite).sum()),
        "point_counts": counts,
        "mean": stats["mean"],
        "rms": rms,
        "max": max_v,
        "rms_pct_diag": rms_pct,
        "max_pct_diag": max_pct,
    }


def _deviation_block(verts, faces, reference, diagonal, samples_limit, warnings, label):
    if reference is None:
        return None
    pts, available = sample_surface(verts, faces, int(samples_limit))
    dist, _, unresolved = reference.evaluate(pts, want_normals=False)
    finite = np.isfinite(dist)
    valid = dist[finite]
    stats = _stats(valid)
    if unresolved:
        warnings.append("%s: %d surface sample(s) unresolved against reference" % (label, unresolved))
    return {
        "samples": int(pts.shape[0]),
        "available": int(available),
        "resolved": int(valid.size),
        "unresolved": int(unresolved),
        "mean": stats["mean"],
        "rms": stats["rms"],
        "p95": stats["p95"],
        "max": stats["max"],
        "mean_norm": None if stats["mean"] is None else float(stats["mean"] / diagonal),
        "rms_norm": None if stats["rms"] is None else float(stats["rms"] / diagonal),
        "p95_norm": None if stats["p95"] is None else float(stats["p95"] / diagonal),
        "max_norm": None if stats["max"] is None else float(stats["max"] / diagonal),
    }


# ---------------------------------------------------------------------------
# 主分析流程与 CLI
# ---------------------------------------------------------------------------


def analyze_files(control_path, reference_path=None, analytic=None, analytic_params=None,
                  max_level=2, crease_angle_deg=60.0, non_quad_policy="error",
                  samples_per_level=4096, limit_depth=3, reference_cache_dir=None):
    if int(max_level) < 1:
        raise SubdError("invalid_arguments", "--max-level must be >= 1")
    if int(samples_per_level) < 1:
        raise SubdError("invalid_arguments", "--samples must be >= 1")
    if int(limit_depth) < 1:
        raise SubdError("invalid_arguments", "--limit-depth must be >= 1")
    if reference_path is not None and analytic is not None:
        raise SubdError("reference_conflict", "give either --reference or --analytic, not both")
    if not math.isfinite(float(crease_angle_deg)) or float(crease_angle_deg) < 0.0:
        raise SubdError("invalid_arguments", "--crease-angle must be >= 0 (0 disables angular detection)")

    warnings = []
    verts, faces = load_obj(control_path)
    V0, F0, control_meta, prep_warnings, control_edge_inc = prepare_control(
        verts, faces, non_quad_policy
    )
    warnings.extend(prep_warnings)
    diagonal = control_meta["diagonal"]

    reference = None
    if reference_path is not None:
        reference = ReferenceSurface.from_obj(
            reference_path, warnings, cache_dir=reference_cache_dir
        )
    elif analytic is not None:
        reference = ReferenceSurface.analytic(analytic, analytic_params or {})
    else:
        warnings.append("no reference supplied; deviation and normal deviation are omitted")

    control_crease, control_targets = crease_edges_from_control(
        V0, F0, control_edge_inc, float(crease_angle_deg)
    )
    control_meta["crease_edges"] = int(len(control_crease))
    control_meta["sharp_crease_edges"] = int(len(control_targets))
    control_meta["boundary_crease_edges"] = int(
        sum(1 for key in control_crease if len(control_edge_inc[key]) == 1)
    )
    control_closed = bool(control_meta["is_closed"])
    control_signed = signed_volume(V0, F0) if control_closed else None
    control_meta["signed_volume"] = None if control_signed is None else float(control_signed)
    control_meta["path"] = control_path

    original_crease_edges = set(control_crease)
    cur_V, cur_F = V0, F0
    cur_crease, cur_targets = set(control_crease), dict(control_targets)
    levels = []
    for level in range(1, int(max_level) + 1):
        cur_V, cur_F, cur_crease, cur_targets = subdivide(cur_V, cur_F, cur_crease, cur_targets)
        edge_inc = _edge_incidence(cur_F)
        boundary_edges = int(sum(1 for inc in edge_inc.values() if len(inc) == 1))
        non_manifold_edges = int(sum(1 for inc in edge_inc.values() if len(inc) > 2))
        level_closed = bool(boundary_edges == 0 and non_manifold_edges == 0)
        unit, areas = face_normals_areas(cur_V, cur_F)
        centroids = face_centroids(cur_V, cur_F)

        deviation = _deviation_block(
            cur_V, cur_F, reference, diagonal, samples_per_level, warnings, "level %d" % level
        )

        all_cont, smooth_cont = _norm_continuity_metrics(unit, edge_inc, cur_crease)
        normal_dev = _normal_deviation_metrics(
            cur_V, cur_F, unit, centroids, reference, int(samples_per_level)
        )
        normal = {
            "interior_edges": int(all_cont["edges"]),
            "continuity": all_cont,
            "smooth_continuity": smooth_cont,
            "deviation": normal_dev,
        }

        volume = _volume_metrics(
            cur_V, cur_F, control_signed, diagonal, level_closed, boundary_edges
        )
        crease = _crease_metrics(
            cur_V, cur_F, cur_crease, cur_targets, edge_inc, unit, diagonal,
            original_crease_edges, V0,
        )
        levels.append(
            {
                "level": int(level),
                "vertices": int(cur_V.shape[0]),
                "faces": int(cur_F.shape[0]),
                "edges": int(len(edge_inc)),
                "interior_edges": int(sum(1 for inc in edge_inc.values() if len(inc) == 2)),
                "boundary_edges": boundary_edges,
                "non_manifold_edges": non_manifold_edges,
                "is_closed": level_closed,
                "deviation": deviation,
                "normal": normal,
                "volume": volume,
                "crease": crease,
            }
        )

    limit_requested = int(limit_depth)
    control_faces = int(F0.shape[0])
    limit_effective = 1
    while (limit_effective < limit_requested
           and control_faces * (4 ** (limit_effective + 1)) <= LIMIT_FACE_BUDGET):
        limit_effective += 1
    if limit_effective < limit_requested:
        warnings.append(
            "limit: refinement depth reduced from %d to %d to respect face budget %d (control quads %d)"
            % (limit_requested, limit_effective, LIMIT_FACE_BUDGET, control_faces)
        )
    lim_V, lim_F = V0, F0
    lim_crease, lim_targets = set(control_crease), dict(control_targets)
    for _ in range(limit_effective):
        lim_V, lim_F, lim_crease, lim_targets = subdivide(lim_V, lim_F, lim_crease, lim_targets)
    limit_V = catmull_clark_limit_positions(lim_V, lim_F, lim_crease)
    lim_edge_inc = _edge_incidence(lim_F)
    lim_boundary = int(sum(1 for inc in lim_edge_inc.values() if len(inc) == 1))
    lim_nonmanifold = int(sum(1 for inc in lim_edge_inc.values() if len(inc) > 2))
    lim_closed = bool(lim_boundary == 0 and lim_nonmanifold == 0)
    lim_unit, _ = face_normals_areas(limit_V, lim_F)
    lim_centroids = face_centroids(limit_V, lim_F)
    lim_all, lim_smooth = _norm_continuity_metrics(lim_unit, lim_edge_inc, lim_crease)
    lim_normal_dev = _normal_deviation_metrics(
        limit_V, lim_F, lim_unit, lim_centroids, reference, int(samples_per_level)
    )
    limit_layer = {
        "refinement_depth": int(limit_effective),
        "requested_depth": int(limit_requested),
        "face_budget": int(LIMIT_FACE_BUDGET),
        "surface_model": "exact_catmull_clark_limit_vertex_stencils_with_bilinear_quad_patches",
        "vertices": int(limit_V.shape[0]),
        "faces": int(lim_F.shape[0]),
        "edges": int(len(lim_edge_inc)),
        "interior_edges": int(sum(1 for inc in lim_edge_inc.values() if len(inc) == 2)),
        "boundary_edges": lim_boundary,
        "non_manifold_edges": lim_nonmanifold,
        "is_closed": lim_closed,
        "deviation": _deviation_block(
            limit_V, lim_F, reference, diagonal, samples_per_level, warnings, "limit"
        ),
        "normal": {
            "interior_edges": int(lim_all["edges"]),
            "continuity": lim_all,
            "smooth_continuity": lim_smooth,
            "deviation": lim_normal_dev,
        },
        "volume": _volume_metrics(limit_V, lim_F, control_signed, diagonal, lim_closed, lim_boundary),
        "crease": _crease_metrics(
            limit_V, lim_F, lim_crease, lim_targets, lim_edge_inc, lim_unit, diagonal,
            original_crease_edges, V0,
        ),
    }

    if reference is None:
        cli_alignment = {
            "applicable": False,
            "reason": "no reference supplied; CLI subd1 compares a control mesh against an OBJ input surface",
            "conclusion": "supplement",
        }
    elif reference.kind != "obj":
        cli_alignment = {
            "applicable": False,
            "reason": "CLI subd1RmsPctDiag compares an OBJ control mesh against an OBJ input surface; analytic references are outside the CLI contract",
            "conclusion": "supplement",
        }
    else:
        if reference.degenerate_triangles_skipped:
            align_ref = ReferenceSurface.from_obj(
                reference_path, [], keep_degenerate_triangles=True,
                cache_dir=reference_cache_dir,
            )
        else:
            align_ref = reference
        cli_alignment = cli_subd1_stats(V0, F0, align_ref)
        lvl1_dev = levels[0]["deviation"] if levels else None
        tool_rms = None if lvl1_dev is None else lvl1_dev["rms"]
        tool_norm = None if lvl1_dev is None else lvl1_dev["rms_norm"]
        diag_match = bool(
            abs(diagonal - cli_alignment["diag"]) <= 1e-12 * max(1.0, diagonal, cli_alignment["diag"])
        )
        cli_alignment.update(
            {
                "applicable": True,
                "reference": "src/core/geom/deviation.cpp subd1 -> src/cli/cli_report.cpp deviation.subd1RmsPctDiag / tools/metrics/engineering_bench.py subd1_rms_pct_diag",
                "comparison": {
                    "tool_level1_rms": tool_rms,
                    "tool_level1_rms_norm": tool_norm,
                    "tool_normalization_diagonal": float(diagonal),
                    "cli_normalization_diagonal": float(cli_alignment["diag"]),
                    "normalization_denominator_matches": diag_match,
                    "sample_sets_match": False,
                    "rms_delta_cli_minus_tool": None if (tool_rms is None or cli_alignment["rms"] is None)
                    else float(cli_alignment["rms"] - tool_rms),
                },
                "difference_notes": [
                    "sample_set: CLI subd1 uses only the level-1 refined vertices (face+edge+vertex points, unweighted); tool levels[0].deviation samples 9 bilinear points per level-1 quad",
                    "crease_rules: CLI ignores crease-angle (all manifold edges smooth) while tool applies --crease-angle crease detection; boundary vertices with exactly 2 boundary edges use matching rules",
                    "normalization: CLI subd1RmsPctDiag = 100 * rms / reference bbox diagonal; tool deviation.*_norm = distance / control bbox diagonal",
                    "reference_degenerate: CLI BVH keeps degenerate reference triangles for nearest distance; cli_alignment also keeps them, while the main tool reference surface skips them with a warning",
                ],
                "conclusion": "supplement",
                "conclusion_note": "补充离线复核：本层用于对照/复核 CLI subd1_rms_pct_diag 与 engineering_bench.json 的既有基线值，不替换现有运行时指标或门禁。",
            }
        )

    report = {
        "schema": LEGACY_SCHEMA,
        "ok": True,
        "control": control_meta,
        "reference": reference.meta() if reference is not None else {"kind": "none", "name": None},
        "settings": {
            "levels": list(range(1, int(max_level) + 1)),
            "max_level": int(max_level),
            "crease_angle_deg": float(crease_angle_deg),
            "non_quad_policy": non_quad_policy,
            "boundary_policy": "open boundaries are supported: boundary edges use crease/boundary rules and volume drift is disabled (applicable=false)",
            "samples": int(samples_per_level),
            "subdivision": "catmull_clark_with_crease_boundary_rules",
            "limit_depth": limit_requested,
            "limit_refinement_depth": int(limit_effective),
            "limit_face_budget": int(LIMIT_FACE_BUDGET),
            "limit_surface_model": "exact_catmull_clark_limit_vertex_stencils_with_bilinear_quad_patches",
        },
        "normalization": {
            "diagonal": float(diagonal),
            "source": "control_bbox_diagonal",
            "description": "deviation_*_norm = deviation / control bbox diagonal (applies to levels and limit)",
        },
        "levels": levels,
        "limit": limit_layer,
        "cli_alignment": cli_alignment,
        "warnings": warnings,
    }
    input_block = {
        "control": control_path,
        "reference": reference_path,
        "analytic": analytic,
        "reference_kind": reference.meta().get("kind") if reference is not None else "none",
    }
    return dc.finalize_success(
        report,
        tool=TOOL_NAME,
        version=TOOL_VERSION,
        input=input_block,
        parameters=report["settings"],
        metrics={"levels": levels, "limit": limit_layer, "cli_alignment": cli_alignment},
        definitions=SUBD_DEFINITIONS,
        limitations=SUBD_LIMITATIONS,
        directions=SUBD_DIRECTIONS,
        warnings=warnings,
    )


def build_parser():
    parser = argparse.ArgumentParser(
        description="下游细分代理基准：Catmull-Clark subd1/subd2 对参考曲面/网格的偏差、法线、体积与折痕指标（numpy-only）。",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("control_pos", nargs="?", metavar="CONTROL.obj", help="四边控制网格 OBJ")
    parser.add_argument("--control", dest="control_opt", metavar="CONTROL.obj", help="四边控制网格 OBJ（替代位置参数）")
    parser.add_argument("--reference", metavar="REF.obj", help="参考网格 OBJ（与 --analytic 二选一）")
    parser.add_argument("--analytic", choices=["plane", "sphere", "cylinder", "box"],
                        help="解析参考夹具（与 --reference 二选一）")
    parser.add_argument("--sphere-radius", type=float, default=1.0)
    parser.add_argument("--cylinder-radius", type=float, default=1.0)
    parser.add_argument("--cylinder-height", type=float, default=2.0)
    parser.add_argument("--box-size", nargs=3, type=float, metavar=("X", "Y", "Z"), default=[1.0, 1.0, 1.0])
    parser.add_argument("--crease-angle", type=float, default=60.0,
                        help="控制网格尖锐折痕的二面角阈值（度，> 阈值算折痕；0 关闭角度检测，边界边始终按折痕处理）")
    parser.add_argument("--max-level", type=int, default=2, help="细分层数（默认 2，即同时输出 subd1/subd2）")
    parser.add_argument("--non-quad-policy", choices=["error", "skip"], default="error",
                        help="控制网格出现非四边面时：error 报错退出（默认）或 skip 跳过")
    parser.add_argument("--samples", type=int, default=4096, help="每层曲面偏差采样的上限（默认 4096）")
    parser.add_argument("--limit-depth", type=int, default=3,
                        help="极限曲面层在控制网格上的细分深度（默认 3；受面数预算 131072 限制自动下调）")
    parser.add_argument("--reference-cache-dir", metavar="PATH", default=None,
                        help="可选：按参考文件内容 sha256 + 缓存版本持久化解析结果与 TriGrid 索引（默认不启用）")
    parser.add_argument("--json", metavar="PATH", help="把 JSON 报告同时写入该路径")
    return parser


def _write_json(path, payload):
    try:
        with open(path, "w", encoding="utf-8", newline="\n") as handle:
            json.dump(payload, handle, ensure_ascii=False, indent=2)
            handle.write("\n")
    except OSError as exc:
        raise SubdError("json_write_failed", "cannot write JSON to %s: %s" % (path, exc))


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    control_path = args.control_opt or args.control_pos
    json_path = args.json
    try:
        if bool(args.control_pos) == bool(args.control_opt):
            raise SubdError("invalid_arguments", "give exactly one control OBJ (positional or --control)")
        analytic_params = None
        if args.analytic is not None:
            if args.analytic == "sphere":
                analytic_params = {"radius": args.sphere_radius}
            elif args.analytic == "cylinder":
                analytic_params = {"radius": args.cylinder_radius, "height": args.cylinder_height}
            elif args.analytic == "box":
                analytic_params = {"size": list(args.box_size)}
            else:
                analytic_params = {}
        report = analyze_files(
            control_path,
            reference_path=args.reference,
            analytic=args.analytic,
            analytic_params=analytic_params,
            max_level=args.max_level,
            crease_angle_deg=args.crease_angle,
            non_quad_policy=args.non_quad_policy,
            samples_per_level=args.samples,
            limit_depth=args.limit_depth,
            reference_cache_dir=args.reference_cache_dir,
        )
        if json_path:
            _write_json(json_path, report)
        sys.stdout.write(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
        return 0
    except SubdError as exc:
        payload = dc.error_envelope(
            TOOL_NAME, TOOL_VERSION, exc.code, exc.message,
            input={"control": control_path} if control_path else {},
            definitions=SUBD_DEFINITIONS,
            limitations=SUBD_LIMITATIONS,
            directions=SUBD_DIRECTIONS,
            legacy_schema=LEGACY_SCHEMA,
        )
        sys.stderr.write("downstream_subd: error [%s]: %s\n" % (exc.code, exc.message))
        if json_path:
            try:
                _write_json(json_path, payload)
            except SubdError as write_exc:
                sys.stderr.write("downstream_subd: error [%s]: %s\n" % (write_exc.code, write_exc.message))
        sys.stdout.write(json.dumps(payload, ensure_ascii=False, indent=2) + "\n")
        return 2


if __name__ == "__main__":
    sys.exit(main())
