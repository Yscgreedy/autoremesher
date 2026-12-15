#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""下游细分代理基准（Catmull-Clark subd1/subd2，独立于 C++ 实现）。

只读度量：把一个四边控制网格做 Catmull-Clark 细分（支持折痕/边界规则），
逐层计算相对参考网格或解析曲面的偏差、法线连续性/偏离、封闭体积漂移与
折痕保形指标。只依赖 Python 标准库 + numpy（不依赖 scipy/PIL，也不调用
autoremesher 二进制）。

偏差口径：细分曲面的确定性采样点（每个四边面 9 个双线性采样点）到参考
曲面（解析距离或点到三角形最近距离）的距离；归一化统一除以控制网格包围盒
对角线（control bbox diagonal），因此跨尺度可比。

CLI 示例:
    python tools/metrics/downstream_subd.py control.obj \\
        --analytic sphere --sphere-radius 1.0 --max-level 2 \\
        --crease-angle 0 --json out.json
    python tools/metrics/downstream_subd.py control.obj \\
        --reference highpoly.obj --non-quad-policy error --json out.json
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

import numpy as np

SCHEMA = "autoremesher.subd_bench.v1"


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
    dseg = np.minimum(
        np.minimum(_seg_dist(p, a, b), _seg_dist(p, b, c)),
        _seg_dist(p, c, a),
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
    return np.linalg.norm(p - (a + t[:, None] * ab), axis=1)


class TriGrid(object):
    """均匀网格哈希：点到参考三角网格最近距离（精确点到三角形距离）。"""

    def __init__(self, verts, tris):
        self.empty = True
        self.keys = np.zeros(0, dtype=np.int64)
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

    def nearest(self, pts, max_ring=8, margin=1, block=12000):
        pts = np.asarray(pts, dtype=np.float64)
        P = int(pts.shape[0])
        best = np.full(P, np.inf, dtype=np.float64)
        best_tri = np.full(P, -1, dtype=np.int64)
        if self.empty or P == 0:
            return best, best_tri
        pc = np.floor(pts / self.cell).astype(np.int64)
        hit = np.full(P, -1, dtype=np.int64)
        for r in range(max_ring + 1):
            active = (hit < 0) | (hit >= r - margin)
            if not active.any():
                break
            offs = self._ring_offsets(r)
            C = offs.shape[0]
            blk = max(256, min(block, int(1_200_000 // max(C, 1))))
            for s in range(0, P, blk):
                e = min(P, s + blk)
                loc = np.nonzero(active[s:e])[0]
                if loc.size == 0:
                    continue
                idx = loc + s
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
                order = np.lexsort((d, pidx))
                p_s = pidx[order]
                d_s = d[order]
                t_s = tid[order]
                first = np.ones(p_s.size, dtype=bool)
                first[1:] = p_s[1:] != p_s[:-1]
                p_u = p_s[first]
                d_u = d_s[first]
                t_u = t_s[first]
                better = d_u < best[p_u]
                if better.any():
                    upd = p_u[better]
                    best[upd] = d_u[better]
                    best_tri[upd] = t_u[better]
            newly = (hit < 0) & np.isfinite(best)
            if newly.any():
                hit[newly] = r

        unresolved = ~np.isfinite(best)
        n_unres = int(unresolved.sum())
        if n_unres and n_unres <= 2048:
            idxs = np.nonzero(unresolved)[0]
            bd, bt = self._bruteforce(pts[idxs])
            best[idxs] = bd
            best_tri[idxs] = bt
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
    def from_obj(cls, path, warnings):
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
        keep = area2 > max(1e-30, 1e-14 * diag * diag)
        skipped = int((~keep).sum())
        if skipped:
            warnings.append("reference mesh had %d degenerate triangle(s) skipped" % skipped)
        T = T[keep]
        if T.shape[0] == 0:
            raise SubdError("reference_degenerate", "reference mesh has only degenerate triangles: %s" % path)
        cr = cr[keep]
        tn = cr / np.linalg.norm(cr, axis=1)[:, None]
        ref = cls("obj", os.path.basename(path), path=path)
        ref.grid = TriGrid(verts, T)
        ref.tri_normals = tn
        ref.triangles = int(T.shape[0])
        ref.diagonal = diag
        ref.degenerate_triangles_skipped = skipped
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
    interior_angles = []
    smooth_angles = []
    for key, inc in edge_inc.items():
        if len(inc) != 2:
            continue
        n0 = unit[inc[0]]
        n1 = unit[inc[1]]
        if np.linalg.norm(n0) < 0.5 or np.linalg.norm(n1) < 0.5:
            continue
        dot = float(np.clip(np.dot(n0, n1), -1.0, 1.0))
        ang = math.degrees(math.acos(dot))
        interior_angles.append(ang)
        if key not in crease_set:
            smooth_angles.append(ang)
    all_arr = np.asarray(interior_angles, dtype=np.float64)
    smooth_arr = np.asarray(smooth_angles, dtype=np.float64)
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
    best = np.full(P, np.inf, dtype=np.float64)
    for i in range(seg_a.shape[0]):
        a = seg_a[i]
        b = seg_b[i]
        ab = b - a
        den = float(np.dot(ab, ab))
        if den <= 1e-30:
            d = np.linalg.norm(points - a[None, :], axis=1)
        else:
            t = np.clip(((points - a[None, :]) @ ab) / den, 0.0, 1.0)
            d = np.linalg.norm(points - (a[None, :] + t[:, None] * ab[None, :]), axis=1)
        np.minimum(best, d, out=best)
    return best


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
# 主分析流程与 CLI
# ---------------------------------------------------------------------------


def analyze_files(control_path, reference_path=None, analytic=None, analytic_params=None,
                  max_level=2, crease_angle_deg=60.0, non_quad_policy="error",
                  samples_per_level=4096):
    if int(max_level) < 1:
        raise SubdError("invalid_arguments", "--max-level must be >= 1")
    if int(samples_per_level) < 1:
        raise SubdError("invalid_arguments", "--samples must be >= 1")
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
        reference = ReferenceSurface.from_obj(reference_path, warnings)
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

        deviation = None
        if reference is not None:
            pts, available = sample_surface(cur_V, cur_F, int(samples_per_level))
            dist, _, unresolved = reference.evaluate(pts, want_normals=False)
            finite = np.isfinite(dist)
            valid = dist[finite]
            stats = _stats(valid)
            if unresolved:
                warnings.append("level %d: %d surface sample(s) unresolved against reference" % (level, unresolved))
            deviation = {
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

    report = {
        "schema": SCHEMA,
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
        },
        "normalization": {
            "diagonal": float(diagonal),
            "source": "control_bbox_diagonal",
            "description": "deviation_*_norm = deviation / control bbox diagonal",
        },
        "levels": levels,
        "warnings": warnings,
    }
    return report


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
    parser.add_argument("--json", metavar="PATH", help="把 JSON 报告同时写入该路径")
    return parser


def _write_json(path, payload):
    try:
        with open(path, "w", encoding="utf-8") as handle:
            json.dump(payload, handle, ensure_ascii=False, indent=2)
            handle.write("\n")
    except OSError as exc:
        raise SubdError("json_write_failed", "cannot write JSON to %s: %s" % (path, exc))


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if bool(args.control_pos) == bool(args.control_opt):
        parser.error("give exactly one control OBJ (positional or --control)")
    control_path = args.control_opt or args.control_pos
    json_path = args.json
    try:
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
        )
        if json_path:
            _write_json(json_path, report)
        sys.stdout.write(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
        return 0
    except SubdError as exc:
        payload = {
            "schema": SCHEMA,
            "ok": False,
            "error": {"code": exc.code, "message": exc.message},
        }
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
