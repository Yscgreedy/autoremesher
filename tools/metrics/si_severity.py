#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AutoRemesher SI 穿透深度严重度只读基线工具（numpy-only，不依赖 scipy）。

只读分析 OBJ 网格（三角/四边/多边形，扇形三角化）中**非邻接面**的自交，输出：
  * SI 面对 / 面计数（与接触 contact 分离统计）
  * 穿透深度 max / p50 / p90 / p95 / p99 / mean（按包围盒对角线 %）
  * same-shell / cross-shell 分类（shell 按共享边连通定义）
  * 邻开放边界（含开放边界边 / 仅接触边界顶点）的 SI 面对与面数量/比例
  * 命中对的 top-N 明细

口径（详见 JSON 的 "definitions" 字段）：
  * 邻接排除：按 OBJ 顶点下标，源面共享任意一个顶点即视为邻接并排除
    （共享边 / 共享顶点不误报；同一面扇形三角化出的三角形也共享顶点）。
    注意：不做按位置焊接，重复点几何重合仍会被当作非邻接面检测。
  * 接触（contact）：三角形在容差内只于点/边贴合、顶点落在对面内、
    零长度交弦、共面边界贴合；不计入 SI，单独报告。
  * SI（穿透）：非共面三角形相交且交弦长度 > eps（transversal penetration），
    或共面重叠面积 > eps*diag（coplanar overlap，深度记 0）。
  * 穿透深度（plane-wise depth）：对相交的非共面三角形 A/B，分别求
    h_A = min(A 顶点到平面 B 的最大正/负距离)，h_B = min(B 顶点到平面 A 的
    最大正/负距离)，depth = min(h_A, h_B)。它衡量“最小平面侧贯穿幅度”，
    对称、无量纲归一后跨尺度可比；不是碰撞检测的精确 MTV。
  * 面级汇总：源面对 depth 取该面对所有相交三角形对的最大值；coplanar 记 0。
  * 相对容差 eps_rel 默认 1e-7；eps = eps_rel * bbox 对角线。

用法：
    python tools/metrics/si_severity.py TARGET.obj
    python tools/metrics/si_severity.py TARGET.obj --json out.json
    python tools/metrics/si_severity.py TARGET.obj --json out.json --top 20 --quiet
    python tools/metrics/si_severity.py TARGET.obj --eps 1e-7 --grid-res 32

退出码: 0 正常 / 2 输入错误。
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

try:
    import mesh_metrics as _mm
except Exception as exc:  # pragma: no cover - mesh_metrics is part of master
    sys.stderr.write("[si_severity] cannot import tools/metrics/mesh_metrics.py: %s\n" % exc)
    raise

TOOL_NAME = "si_severity"
TOOL_VERSION = 2

DEFINITIONS = {
    "adjacency": (
        "Two source faces are adjacent and excluded when they share at least one OBJ "
        "vertex index (shared edge or shared vertex). Fan triangles of the same source "
        "face share vertices and are excluded too. No positional welding is applied."
    ),
    "tolerance": (
        "eps = eps_rel * bbox_diagonal. Plane-side distances, chord overlap lengths and "
        "AABB/SAT separation checks use eps; coplanar overlap area threshold is eps * diag."
    ),
    "contact": (
        "Non-adjacent faces that intersect only within tolerance without positive "
        "penetration: point/edge touch, vertex-on-face touch, zero-length intersection "
        "chord, or coplanar boundary touch. Contacts are NOT counted in SI pair/face counts."
        " contact_triangle_pair_count is the raw count of touching triangle pairs (it may "
        "include a touching triangle pair whose source face pair is otherwise SI); "
        "contact_face_pair_count and contact shell/boundary stats count only face pairs "
        "that are not already counted as SI."
    ),
    "si_pair": (
        "Non-adjacent source face pairs whose triangulated surfaces either cross "
        "transversally with intersection-chord overlap length > eps (penetrating), or "
        "are coplanar and overlap in positive area > eps*diag (coplanar_overlap)."
    ),
    "penetration_depth": (
        "For a penetrating non-coplanar triangle pair (A,B): let dA be signed distances "
        "of A's vertices to plane(B), dB of B's vertices to plane(A). "
        "h_A = min(max(dA), -min(dA)), h_B = min(max(dB), -min(dB)), "
        "depth = min(h_A, h_B) in world units; reported as 100*depth/diag (% diag). "
        "It is the minimum plane-side straddle extent among the two triangles; "
        "a symmetric, scale-normalized severity score, not an exact minimum translation "
        "vector. Transversal penetration requires both triangles to straddle the other's "
        "plane strictly (both side extents > eps); a triangle whose plane supports the "
        "other along an edge/vertex is contact. Coplanar overlaps carry no penetration "
        "depth (0 in top_pairs) and are excluded from depth quantiles."
    ),
    "face_pair_aggregation": (
        "SI counts are source-face pairs (deduplicated). A face pair's depth is the "
        "maximum depth over its intersecting triangle pairs; its kind is 'penetrating' "
        "if any triangle pair penetrates, else 'coplanar_overlap'."
    ),
    "shell": (
        "Shells are connected components of faces connected through shared edges "
        "(same definition as mesh_metrics components): faces sharing only a vertex are "
        "not merged. SI/contact pairs are same-shell when both faces lie in one component."
    ),
    "open_boundary": (
        "An open boundary edge is an undirected edge incident to exactly one face "
        "(non-manifold edges with >2 faces are not open boundary). A face is adjacent to "
        "the open boundary when it contains an open boundary edge; the broader "
        "touching_boundary_vertex variant also includes faces merely sharing a boundary vertex."
    ),
    "depth_percentiles": (
        "Percentiles use numpy.percentile linear interpolation over penetrating SI "
        "face pairs only (coplanar overlaps excluded). Null when there are no "
        "penetrating SI face pairs."
    ),
    "detection": (
        "Triangles are fan-triangulated per source face; zero-area triangles are skipped. "
        "A uniform spatial grid over triangle AABBs (adaptive resolution, raw-pair cap) "
        "plus exact AABB-overlap and shared-vertex adjacency filters yields candidate "
        "pairs. Candidates pass an 11-axis 3-D SAT (two face normals + 9 edge cross "
        "products); non-coplanar intersections are classified by projecting each "
        "triangle's plane chord onto the plane-pair intersection line, and coplanar "
        "pairs by 2-D SAT plus Sutherland-Hodgman clipping area."
    ),
}


def _log(msg, quiet=False):
    if not quiet:
        sys.stderr.write("[si_severity] " + msg + "\n")
        sys.stderr.flush()


def _percentile_stats(values):
    """values: 1-D array. Returns dict with max/min/mean/p50/p90/p95/p99 or Nones."""
    keys = ("max", "min", "mean", "p50", "p90", "p95", "p99")
    if values is None or len(values) == 0:
        return {k: None for k in keys}
    v = np.asarray(values, dtype=np.float64)
    return {
        "max": float(np.max(v)),
        "min": float(np.min(v)),
        "mean": float(np.mean(v)),
        "p50": float(np.percentile(v, 50)),
        "p90": float(np.percentile(v, 90)),
        "p95": float(np.percentile(v, 95)),
        "p99": float(np.percentile(v, 99)),
    }


def _pct(num, den):
    if den is None or int(den) == 0:
        return None
    return 100.0 * float(num) / float(den)


def _obj_triangles(mesh):
    """Fan-triangulate polygons; return (tris (T,3) int64, tri_face (T,) int64)."""
    sizes = mesh.face_sizes
    if sizes.size == 0:
        return np.zeros((0, 3), dtype=np.int64), np.zeros(0, dtype=np.int64)
    k2 = np.clip(sizes - 2, 0, None)
    total = int(k2.sum())
    if total == 0:
        return np.zeros((0, 3), dtype=np.int64), np.zeros(0, dtype=np.int64)
    face_of_tri = np.repeat(np.arange(sizes.size, dtype=np.int64), k2)
    seg = np.repeat(np.cumsum(k2) - k2, k2)
    local_t = np.arange(total, dtype=np.int64) - seg
    fs = mesh.face_starts[face_of_tri]
    v0 = mesh.face_idx[fs]
    v1 = mesh.face_idx[fs + local_t + 1]
    v2 = mesh.face_idx[fs + local_t + 2]
    return np.stack([v0, v1, v2], axis=1), face_of_tri


def _shells_and_boundary(mesh):
    """Union-find shells via shared edges; open boundary edges/faces/vertices.

    Returns dict with labels (F,), shell_count, open_boundary_edge_count,
    open_boundary_edges list, boundary_face (F,) bool, boundary_vertex_mask (n_verts,).
    """
    F = int(mesh.n_faces)
    parent = list(range(F))

    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def union(a, b):
        ra, rb = find(a), find(b)
        if ra != rb:
            parent[rb] = ra

    edge_faces = {}
    starts = mesh.face_starts
    fidx = mesh.face_idx
    for f in range(F):
        s = int(starts[f])
        e = int(starts[f + 1])
        if e - s < 2:
            continue
        vs = fidx[s:e]
        m = int(vs.size)
        seen_in_face = set()
        for k in range(m):
            a = int(vs[k])
            b = int(vs[(k + 1) % m])
            if a == b:
                continue
            key = (a, b) if a < b else (b, a)
            if key in seen_in_face:
                continue
            seen_in_face.add(key)
            lst = edge_faces.get(key)
            if lst is None:
                edge_faces[key] = [f]
            else:
                lst.append(f)

    boundary_face = np.zeros(F, dtype=bool)
    boundary_vertex_mask = np.zeros(int(mesh.n_verts), dtype=bool)
    open_edges = []
    for (a, b), faces in edge_faces.items():
        if len(faces) == 1:
            boundary_face[faces[0]] = True
            boundary_vertex_mask[a] = True
            boundary_vertex_mask[b] = True
            open_edges.append((a, b))
        else:
            f0 = faces[0]
            for f1 in faces[1:]:
                union(f0, f1)
    roots = [find(f) for f in range(F)]
    remap = {}
    labels = np.zeros(F, dtype=np.int64)
    for f, r in enumerate(roots):
        if r not in remap:
            remap[r] = len(remap)
        labels[f] = remap[r]
    return {
        "labels": labels,
        "shell_count": len(remap),
        "open_boundary_edge_count": len(open_edges),
        "open_boundary_edges": open_edges,
        "boundary_face": boundary_face,
        "boundary_vertex_mask": boundary_vertex_mask,
    }


def _face_touches_boundary_vertex(mesh, boundary_vertex_mask):
    F = int(mesh.n_faces)
    out = np.zeros(F, dtype=bool)
    if F == 0 or mesh.face_idx.size == 0:
        return out
    hit = boundary_vertex_mask[mesh.face_idx]
    face_of = np.repeat(np.arange(F, dtype=np.int64), mesh.face_sizes)
    np.logical_or.at(out, face_of, hit)
    return out


def _grid_candidates(tmin, tmax, res, assign_cap=4_000_000, raw_cap=6_000_000):
    """Spatial uniform-grid broadphase on triangle AABBs.

    Returns (cand_a, cand_b, info). cand pairs are unique (a < b), not filtered by
    exact AABB overlap or adjacency yet.
    """
    T = int(tmin.shape[0])
    info = {
        "grid_res": int(res), "grid_dims": [1, 1, 1], "grid_cells": 1,
        "grid_cell_size": None, "grid_assignments": 0, "grid_raw_pairs": 0,
        "grid_retries": 0,
    }
    if T < 2:
        return np.zeros(0, dtype=np.int64), np.zeros(0, dtype=np.int64), info
    bmin = tmin.min(axis=0)
    bmax = tmax.max(axis=0)
    ext = bmax - bmin
    max_ext = float(ext.max())
    if max_ext <= 0.0:
        ext = np.ones(3, dtype=np.float64)
        max_ext = 1.0
    cur = max(2, int(res))
    retries = 0
    while True:
        cell = max_ext / float(cur)
        dims = np.maximum(1, np.ceil(ext / cell - 1e-12).astype(np.int64))
        imin = np.floor((tmin - bmin) / cell).astype(np.int64)
        imax = np.floor((tmax - bmin) / cell).astype(np.int64)
        imin = np.clip(imin, 0, dims - 1)
        imax = np.clip(imax, 0, dims - 1)
        sizes = imax - imin + 1
        counts = sizes[:, 0] * sizes[:, 1] * sizes[:, 2]
        total = int(counts.sum())
        if total > assign_cap and cur > 2:
            cur = max(2, cur // 2)
            retries += 1
            continue

        # occupancy of each cell (for raw pair count) without building full pairs yet
        tri_rep = np.repeat(np.arange(T, dtype=np.int64), counts)
        starts_rep = np.repeat(np.cumsum(counts) - counts, counts)
        offs = np.arange(total, dtype=np.int64) - starts_rep
        sx = sizes[tri_rep, 0]
        sy = sizes[tri_rep, 1]
        sz = sizes[tri_rep, 2]
        dz = offs % sz
        tmp = offs // sz
        dy = tmp % sy
        dx = tmp // sy
        cx = imin[tri_rep, 0] + dx
        cy = imin[tri_rep, 1] + dy
        cz = imin[tri_rep, 2] + dz
        cell_id = (cx * dims[1] + cy) * dims[2] + cz
        order = np.argsort(cell_id, kind="stable")
        cid_s = cell_id[order]
        tri_s = tri_rep[order]
        n_cells = int(dims[0] * dims[1] * dims[2])
        occupancy = np.bincount(cid_s, minlength=n_cells)
        raw_pairs = int((occupancy.astype(np.int64) * (occupancy.astype(np.int64) - 1) // 2).sum())
        if raw_pairs > raw_cap and cur > 2:
            cur = max(2, cur // 2)
            retries += 1
            continue
        info.update({
            "grid_res": int(cur),
            "grid_dims": [int(dims[0]), int(dims[1]), int(dims[2])],
            "grid_cells": int(n_cells),
            "grid_cell_size": float(cell),
            "grid_assignments": int(total),
            "grid_raw_pairs": int(raw_pairs),
            "grid_retries": int(retries),
        })
        if raw_pairs == 0:
            return np.zeros(0, dtype=np.int64), np.zeros(0, dtype=np.int64), info

        change = np.flatnonzero(cid_s[1:] != cid_s[:-1]) + 1
        starts = np.concatenate(([0], change))
        ends = np.concatenate((change, [total]))
        m = ends - starts
        sel = np.flatnonzero(m >= 2)
        pa_list = []
        pb_list = []
        for s, e in zip(starts[sel], ends[sel]):
            ids = tri_s[s:e]
            k = int(ids.size)
            if k == 2:
                pa_list.append(ids[0:1])
                pb_list.append(ids[1:2])
            else:
                ia, ib = np.triu_indices(k, k=1)
                pa_list.append(ids[ia])
                pb_list.append(ids[ib])
        if not pa_list:
            return np.zeros(0, dtype=np.int64), np.zeros(0, dtype=np.int64), info
        ca = np.concatenate(pa_list)
        cb = np.concatenate(pb_list)
        lo = np.minimum(ca, cb)
        hi = np.maximum(ca, cb)
        keys = lo.astype(np.int64) * T + hi.astype(np.int64)
        uniq = np.unique(keys)
        return uniq // T, uniq % T, info


def _chord_interval(t, d, eps):
    """Interval [lo, hi] of triangle chord on a plane, projected on unit line dir.

    t: (n,3) projected vertex params on line direction; d: (n,3) signed distances
    to the plane. Caller guarantees strict straddle (both sides > eps).
    """
    n = t.shape[0]
    lo = np.full(n, np.inf, dtype=np.float64)
    hi = np.full(n, -np.inf, dtype=np.float64)
    for k in range(3):
        mk = np.abs(d[:, k]) <= eps
        lo = np.where(mk, np.minimum(lo, t[:, k]), lo)
        hi = np.where(mk, np.maximum(hi, t[:, k]), hi)
    for i, j in ((0, 1), (1, 2), (2, 0)):
        di = d[:, i]
        dj = d[:, j]
        mk = ((di > eps) & (dj < -eps)) | ((di < -eps) & (dj > eps))
        denom = np.where(mk, di - dj, 1.0)
        s = np.where(mk, di / denom, 0.0)
        tt = t[:, i] + s * (t[:, j] - t[:, i])
        lo = np.where(mk, np.minimum(lo, tt), lo)
        hi = np.where(mk, np.maximum(hi, tt), hi)
    return lo, hi


def _clip_area(a2, b2):
    """Area of 2-D triangle intersection via Sutherland-Hodgman clipping."""
    bx = b2[:, 0]
    by = b2[:, 1]
    signed = 0.0
    for i in range(3):
        j = (i + 1) % 3
        signed += float(bx[i] * by[j] - bx[j] * by[i])
    clip = b2 if signed >= 0 else b2[::-1]
    poly = [(float(p[0]), float(p[1])) for p in a2]
    for i in range(3):
        if not poly:
            return 0.0
        c0x, c0y = float(clip[i, 0]), float(clip[i, 1])
        c1x, c1y = float(clip[(i + 1) % 3, 0]), float(clip[(i + 1) % 3, 1])
        ex = c1x - c0x
        ey = c1y - c0y
        out = []
        px, py = poly[-1]
        dp = ex * (py - c0y) - ey * (px - c0x)
        for cx0, cy0 in poly:
            dc = ex * (cy0 - c0y) - ey * (cx0 - c0x)
            if dc >= 0.0:
                if dp < 0.0:
                    t = dp / (dp - dc)
                    out.append((px + t * (cx0 - px), py + t * (cy0 - py)))
                out.append((cx0, cy0))
            elif dp >= 0.0:
                t = dp / (dp - dc)
                out.append((px + t * (cx0 - px), py + t * (cy0 - py)))
            px, py, dp = cx0, cy0, dc
        poly = out
    if len(poly) < 3:
        return 0.0
    area2 = 0.0
    for i in range(len(poly)):
        x0, y0 = poly[i]
        x1, y1 = poly[(i + 1) % len(poly)]
        area2 += x0 * y1 - x1 * y0
    return abs(area2) * 0.5


def _coplanar_classify(A, B, nA, eps, diag):
    """2-D classify coplanar triangle pairs: 0 none, 1 contact, 3 coplanar_overlap."""
    m = A.shape[0]
    kind = np.zeros(m, dtype=np.int8)
    area = np.zeros(m, dtype=np.float64)
    if m == 0:
        return kind, area
    drop = np.argmax(np.abs(nA), axis=1)
    idx3 = np.array([[1, 2], [0, 2], [0, 1]], dtype=np.int64)
    k0 = idx3[drop, 0]
    k1 = idx3[drop, 1]
    ar = np.arange(m)
    A2 = np.stack([A[ar, :, k0], A[ar, :, k1]], axis=2)
    B2 = np.stack([B[ar, :, k0], B[ar, :, k1]], axis=2)

    def _axes2(T2):
        e = np.stack([T2[:, 1] - T2[:, 0], T2[:, 2] - T2[:, 1], T2[:, 0] - T2[:, 2]], axis=1)
        ax = np.stack([-e[:, :, 1], e[:, :, 0]], axis=2)
        ln = np.linalg.norm(ax, axis=2)
        ok = ln > 1e-15
        return np.where(ok[:, :, None], ax / np.where(ok, ln, 1.0)[:, :, None], 0.0)

    axes = np.concatenate([_axes2(A2), _axes2(B2)], axis=1)
    pa = np.einsum("mvc,mac->mva", A2, axes)
    pb = np.einsum("mvc,mac->mva", B2, axes)
    ov = np.minimum(pa.max(axis=1), pb.max(axis=1)) - np.maximum(pa.min(axis=1), pb.min(axis=1))
    inter = np.all(ov >= -eps, axis=1)
    # eps is an absolute length; the product with diag has units of area.
    area_eps = eps * diag
    for j in np.flatnonzero(inter):
        a = _clip_area(A2[j], B2[j])
        if a > area_eps:
            kind[j] = 3
            area[j] = a
        else:
            kind[j] = 1
    return kind, area


def _classify_chunk(P, nrm, edges, ci, cj, eps, diag):
    """Classify candidate triangle pairs.

    Returns dict of arrays aligned to positions in ci/cj:
      local_pos (positions in ci/cj with kind != 0), kind, depth, overlap, area.
    kind: 0 none, 1 contact, 2 penetrating, 3 coplanar_overlap.
    """
    A = P[ci]
    B = P[cj]
    nA = nrm[ci]
    nB = nrm[cj]
    n = A.shape[0]
    if n == 0:
        return {"local_pos": np.zeros(0, np.int64), "kind": np.zeros(0, np.int8),
                "depth": np.zeros(0), "overlap": np.zeros(0), "area": np.zeros(0)}
    eA = edges[ci]
    eB = edges[cj]
    axes = np.empty((n, 11, 3), dtype=np.float64)
    axes[:, 0] = nA
    axes[:, 1] = nB
    k = 2
    for a in range(3):
        for b in range(3):
            c = np.cross(eA[:, a], eB[:, b])
            ln = np.linalg.norm(c, axis=1)
            ok = ln > 1e-15
            axes[:, k] = np.where(ok[:, None], c / np.where(ok, ln, 1.0)[:, None], 0.0)
            k += 1
    pA = np.einsum("nvc,nac->nva", A, axes)
    pB = np.einsum("nvc,nac->nva", B, axes)
    ov_ax = np.minimum(pA.max(axis=1), pB.max(axis=1)) - np.maximum(pA.min(axis=1), pB.min(axis=1))
    inter = np.all(ov_ax >= -eps, axis=1)
    ii = np.flatnonzero(inter)
    if ii.size == 0:
        return {"local_pos": np.zeros(0, np.int64), "kind": np.zeros(0, np.int8),
                "depth": np.zeros(0), "overlap": np.zeros(0), "area": np.zeros(0)}
    As = A[ii]
    Bs = B[ii]
    nAs = nA[ii]
    nBs = nB[ii]
    m = ii.size
    kind = np.zeros(m, dtype=np.int8)
    depth = np.zeros(m, dtype=np.float64)
    overlap = np.zeros(m, dtype=np.float64)
    area = np.zeros(m, dtype=np.float64)

    sin_ang = np.linalg.norm(np.cross(nAs, nBs), axis=1)
    parallel = sin_ang <= 1e-9
    dB = np.einsum("nvc,nc->nv", Bs - As[:, 0:1, :], nAs)  # B verts vs plane A
    dA = np.einsum("nvc,nc->nv", As - Bs[:, 0:1, :], nBs)  # A verts vs plane B
    max_abs_dA = np.abs(dA).max(axis=1)
    max_abs_dB = np.abs(dB).max(axis=1)
    coplanar = parallel & (max_abs_dA <= eps) & (max_abs_dB <= eps)

    # Non-parallel transversal cases
    sel = ~parallel
    posA = dA.max(axis=1)
    negA = -dA.min(axis=1)
    posB = dB.max(axis=1)
    negB = -dB.min(axis=1)
    strictA = (posA > eps) & (negA > eps)
    strictB = (posB > eps) & (negB > eps)
    both = sel & strictA & strictB
    contact_only = sel & ~both
    kind[contact_only] = 1

    idxb = np.flatnonzero(both)
    if idxb.size:
        Ab = As[idxb]
        Bb = Bs[idxb]
        dAb = dA[idxb]
        dBb = dB[idxb]
        D = np.cross(nAs[idxb], nBs[idxb])
        D = D / np.linalg.norm(D, axis=1)[:, None]
        tA = np.einsum("nvc,nc->nv", Ab, D)
        tB = np.einsum("nvc,nc->nv", Bb, D)
        loA, hiA = _chord_interval(tA, dAb, eps)
        loB, hiB = _chord_interval(tB, dBb, eps)
        ov = np.minimum(hiA, hiB) - np.maximum(loA, loB)
        pen = ov > eps
        cont = (ov >= -eps) & ~pen
        dep = np.minimum(np.minimum(posA[idxb], negA[idxb]),
                         np.minimum(posB[idxb], negB[idxb]))
        gp = idxb[pen]
        kind[gp] = 2
        depth[gp] = dep[pen]
        overlap[gp] = ov[pen]
        kind[idxb[cont]] = 1

    idxc = np.flatnonzero(coplanar)
    if idxc.size:
        kc, ac = _coplanar_classify(As[idxc], Bs[idxc], nAs[idxc], eps, diag)
        kind[idxc] = kc
        area[idxc] = ac

    nz = np.flatnonzero(kind != 0)
    return {
        "local_pos": ii[nz],
        "kind": kind[nz],
        "depth": depth[nz],
        "overlap": overlap[nz],
        "area": area[nz],
    }


def analyze_mesh(mesh, eps=1e-7, grid_res=None, top=10):
    """Analyze a mesh_metrics.Mesh object; returns report dict."""
    t0 = time.perf_counter()
    eps = float(eps)
    if not (eps > 0.0):
        eps = 1e-7
    n_faces = int(mesh.n_faces)
    n_verts = int(mesh.n_verts)

    # bbox from vertices referenced by faces (consistent with mesh_metrics)
    if mesh.face_idx.size > 0:
        used = np.unique(mesh.face_idx)
        rv = mesh.verts[used]
        bmin = rv.min(axis=0)
        bmax = rv.max(axis=0)
        diag = float(np.linalg.norm(bmax - bmin))
    else:
        bmin = np.zeros(3)
        bmax = np.zeros(3)
        diag = 0.0
    eps_abs = eps * diag if diag > 0 else 0.0

    # shells / open boundary on original source faces
    sh = _shells_and_boundary(mesh)
    shell_labels = sh["labels"]
    boundary_face = sh["boundary_face"]
    boundary_vmask = sh["boundary_vertex_mask"]
    face_touch_bnd_vert = _face_touches_boundary_vertex(mesh, boundary_vmask)

    tris_all, tri_face_all = _obj_triangles(mesh)
    n_tris_all = int(tris_all.shape[0])
    tris = tris_all
    tri_face = tri_face_all
    degenerate_tris = 0

    empty_depth = _percentile_stats(np.zeros(0))
    report = {
        "tool": TOOL_NAME,
        "version": TOOL_VERSION,
        "input": {
            "path": os.path.abspath(mesh.path) if getattr(mesh, "path", "") else None,
            "bytes": int(getattr(mesh, "bytes", 0)),
            "vertices": n_verts,
            "faces": n_faces,
            "quads": int(np.sum(mesh.face_sizes == 4)) if n_faces else 0,
            "triangles_in_input": int(np.sum(mesh.face_sizes == 3)) if n_faces else 0,
            "ngons": int(np.sum(mesh.face_sizes > 4)) if n_faces else 0,
            "triangles_total": n_tris_all,
            "triangles_analyzed": 0,
            "degenerate_triangles_skipped": 0,
            "bbox": {
                "min": [float(x) for x in bmin],
                "max": [float(x) for x in bmax],
                "size": [float(x) for x in (bmax - bmin)],
                "diagonal": float(diag),
            },
        },
        "params": {
            "eps_rel_diag": eps,
            "eps_abs": float(eps_abs),
            "grid_res": int(grid_res) if grid_res else None,
            "top_n": int(top),
            "adjacency": "shared_vertex_index",
        },
        "definitions": DEFINITIONS,
        "counts": {},
        "depth": {},
        "shell": {},
        "boundary": {},
        "top_pairs": [],
        "grid": {},
        "timing": {},
    }

    if n_tris_all == 0 or diag <= 0.0 or n_faces == 0:
        report["counts"] = {
            "candidate_pairs_after_broadphase": 0,
            "non_adjacent_aabb_overlapping_pairs": 0,
            "sat_intersecting_triangle_pairs": 0,
            "si_triangle_pair_count": 0,
            "si_face_pair_count": 0,
            "si_face_count": 0,
            "penetrating_face_pair_count": 0,
            "coplanar_overlap_face_pair_count": 0,
            "contact_triangle_pair_count": 0,
            "contact_face_pair_count": 0,
        }
        report["depth"] = {
            "unit": "% of bbox diagonal",
            "pair_set": "penetrating SI face pairs (coplanar_overlap excluded; coplanar overlaps have no penetration depth)",
            "abs_unit": "world units",
            "max": None, "min": None, "mean": None, "p50": None, "p90": None,
            "p95": None, "p99": None,
            "max_abs": None,
        }
        report["shell"] = {
            "shell_count": int(sh["shell_count"]),
            "same_shell_face_pair_count": 0,
            "cross_shell_face_pair_count": 0,
            "same_shell_face_pair_pct": None,
            "cross_shell_face_pair_pct": None,
            "same_shell_si_face_count": 0,
            "cross_shell_si_face_count": 0,
            "contact_same_shell_face_pair_count": 0,
            "contact_cross_shell_face_pair_count": 0,
        }
        report["boundary"] = {
            "open_boundary_edge_count": int(sh["open_boundary_edge_count"]),
            "open_boundary_vertex_count": int(boundary_vmask.sum()),
            "open_boundary_face_count": int(boundary_face.sum()),
            "si_pairs_adjacent_to_open_boundary": 0,
            "si_pairs_adjacent_to_open_boundary_pct": None,
            "si_pairs_both_adjacent_to_open_boundary": 0,
            "si_faces_adjacent_to_open_boundary": 0,
            "si_faces_adjacent_to_open_boundary_pct": None,
            "si_pairs_touching_open_boundary_vertex": 0,
            "si_pairs_touching_open_boundary_vertex_pct": None,
            "si_faces_touching_open_boundary_vertex": 0,
            "si_faces_touching_open_boundary_vertex_pct": None,
            "contact_pairs_adjacent_to_open_boundary": 0,
        }
        report["grid"] = {"grid_res": 0, "grid_dims": [0, 0, 0], "grid_cells": 0,
                          "grid_cell_size": None, "grid_assignments": 0,
                          "grid_raw_pairs": 0, "grid_retries": 0}
        report["timing"] = {
            "load_seconds": None,
            "analyze_seconds": float(time.perf_counter() - t0),
        }
        return report

    P_all = mesh.verts[tris].astype(np.float64, copy=False)
    cr = np.cross(P_all[:, 1] - P_all[:, 0], P_all[:, 2] - P_all[:, 0])
    area2 = np.linalg.norm(cr, axis=1)
    deg_eps2 = 2e-12 * diag * diag
    valid = area2 > deg_eps2
    degenerate_tris = int((~valid).sum())
    if not valid.any():
        # fall through to empty report with metadata
        report["input"]["degenerate_triangles_skipped"] = degenerate_tris
        report["counts"] = {
            "candidate_pairs_after_broadphase": 0,
            "non_adjacent_aabb_overlapping_pairs": 0,
            "sat_intersecting_triangle_pairs": 0,
            "si_triangle_pair_count": 0,
            "si_face_pair_count": 0,
            "si_face_count": 0,
            "penetrating_face_pair_count": 0,
            "coplanar_overlap_face_pair_count": 0,
            "contact_triangle_pair_count": 0,
            "contact_face_pair_count": 0,
        }
        report["depth"] = {
            "unit": "% of bbox diagonal",
            "pair_set": "penetrating SI face pairs (coplanar_overlap excluded; coplanar overlaps have no penetration depth)",
            "abs_unit": "world units",
            **empty_depth, "max_abs": None,
        }
        report["shell"] = {
            "shell_count": int(sh["shell_count"]),
            "same_shell_face_pair_count": 0, "cross_shell_face_pair_count": 0,
            "same_shell_face_pair_pct": None, "cross_shell_face_pair_pct": None,
            "same_shell_si_face_count": 0, "cross_shell_si_face_count": 0,
            "contact_same_shell_face_pair_count": 0,
            "contact_cross_shell_face_pair_count": 0,
        }
        report["boundary"] = {
            "open_boundary_edge_count": int(sh["open_boundary_edge_count"]),
            "open_boundary_vertex_count": int(boundary_vmask.sum()),
            "open_boundary_face_count": int(boundary_face.sum()),
            "si_pairs_adjacent_to_open_boundary": 0,
            "si_pairs_adjacent_to_open_boundary_pct": None,
            "si_pairs_both_adjacent_to_open_boundary": 0,
            "si_faces_adjacent_to_open_boundary": 0,
            "si_faces_adjacent_to_open_boundary_pct": None,
            "si_pairs_touching_open_boundary_vertex": 0,
            "si_pairs_touching_open_boundary_vertex_pct": None,
            "si_faces_touching_open_boundary_vertex": 0,
            "si_faces_touching_open_boundary_vertex_pct": None,
            "contact_pairs_adjacent_to_open_boundary": 0,
        }
        report["grid"] = {"grid_res": 0, "grid_dims": [0, 0, 0], "grid_cells": 0,
                          "grid_cell_size": None, "grid_assignments": 0,
                          "grid_raw_pairs": 0, "grid_retries": 0}
        report["timing"] = {"load_seconds": None,
                            "analyze_seconds": float(time.perf_counter() - t0)}
        return report

    if not np.all(valid):
        idx_valid = np.flatnonzero(valid)
        P = P_all[idx_valid]
        tris = tris[idx_valid]
        tri_face = tri_face[idx_valid]
        cr = cr[idx_valid]
        area2 = area2[idx_valid]
    else:
        P = P_all
    nrm = cr / area2[:, None]
    edges = np.stack([P[:, 1] - P[:, 0], P[:, 2] - P[:, 1], P[:, 0] - P[:, 2]], axis=1)
    T = int(P.shape[0])
    report["input"]["triangles_analyzed"] = T
    report["input"]["degenerate_triangles_skipped"] = degenerate_tris

    tmin = P.min(axis=1)
    tmax = P.max(axis=1)
    if grid_res is None or int(grid_res) <= 0:
        res = int(max(4, min(48, round(2.0 * (max(T, 1) ** (1.0 / 3.0))))))
    else:
        res = max(2, int(grid_res))
    ca, cb, ginfo = _grid_candidates(tmin, tmax, res)
    report["grid"] = ginfo
    cand_total = int(ca.size)

    # exact AABB overlap filter (with eps tolerance so touching stays)
    if cand_total:
        aabb_ok = np.all((tmin[ca] <= tmax[cb] + eps_abs) & (tmin[cb] <= tmax[ca] + eps_abs), axis=1)
        ca = ca[aabb_ok]
        cb = cb[aabb_ok]
    # adjacency exclusion: triangles sharing any vertex index (vectorized chunked)
    if ca.size:
        keep = np.ones(ca.size, dtype=bool)
        chunk = 200000
        for s in range(0, ca.size, chunk):
            e = min(ca.size, s + chunk)
            va = tris[ca[s:e]]
            vb = tris[cb[s:e]]
            shared = (va[:, :, None] == vb[:, None, :]).any(axis=(1, 2))
            keep[s:e] = ~shared
        ca = ca[keep]
        cb = cb[keep]
    non_adj = int(ca.size)

    # classify in chunks
    all_pos = []
    all_kind = []
    all_depth = []
    all_ov = []
    all_area = []
    chunk_sz = 12000
    for s in range(0, non_adj, chunk_sz):
        e = min(non_adj, s + chunk_sz)
        d = _classify_chunk(P, nrm, edges, ca[s:e], cb[s:e], eps_abs, diag)
        if d["kind"].size:
            all_pos.append(d["local_pos"] + s)
            all_kind.append(d["kind"])
            all_depth.append(d["depth"])
            all_ov.append(d["overlap"])
            all_area.append(d["area"])
    if all_pos:
        pos = np.concatenate(all_pos)
        kind = np.concatenate(all_kind)
        depth = np.concatenate(all_depth)
        overlap = np.concatenate(all_ov)
        area = np.concatenate(all_area)
    else:
        pos = np.zeros(0, np.int64)
        kind = np.zeros(0, np.int8)
        depth = np.zeros(0)
        overlap = np.zeros(0)
        area = np.zeros(0)

    # triangle indices per result
    ti = ca[pos] if pos.size else np.zeros(0, np.int64)
    tj = cb[pos] if pos.size else np.zeros(0, np.int64)
    fa_tri = tri_face[ti] if pos.size else np.zeros(0, np.int64)
    fb_tri = tri_face[tj] if pos.size else np.zeros(0, np.int64)

    si_sel = kind >= 2
    ct_sel = kind == 1
    n_si_tri = int(si_sel.sum())

    # --- SI face-pair aggregation ---
    depth_fp = np.zeros(0)
    fp_a = np.zeros(0, np.int64)
    fp_b = np.zeros(0, np.int64)
    rep_tri_i = np.zeros(0, np.int64)
    rep_tri_j = np.zeros(0, np.int64)
    fp_is_pen = np.zeros(0, dtype=bool)
    fp_area = np.zeros(0)
    fp_ov = np.zeros(0)
    si_faces = np.zeros(0, np.int64)
    if n_si_tri:
        f_a = fa_tri[si_sel]
        f_b = fb_tri[si_sel]
        a_fp = np.minimum(f_a, f_b)
        b_fp = np.maximum(f_a, f_b)
        keys = a_fp.astype(np.int64) * np.int64(n_faces) + b_fp.astype(np.int64)
        uniq, inv = np.unique(keys, return_inverse=True)
        U = int(uniq.size)
        fp_a = uniq // np.int64(n_faces)
        fp_b = uniq % np.int64(n_faces)
        d_si = depth[si_sel]
        kind_si = kind[si_sel]
        ov_si = overlap[si_sel]
        ar_si = area[si_sel]
        ti_si = ti[si_sel]
        tj_si = tj[si_sel]
        depth_fp = np.zeros(U, dtype=np.float64)
        np.maximum.at(depth_fp, inv, d_si)
        fp_is_pen = np.zeros(U, dtype=bool)
        np.logical_or.at(fp_is_pen, inv, kind_si == 2)
        fp_area = np.zeros(U, dtype=np.float64)
        np.maximum.at(fp_area, inv, ar_si)
        fp_ov = np.zeros(U, dtype=np.float64)
        np.maximum.at(fp_ov, inv, ov_si)
        # representative triangle pair: max depth, then coplanar area, then overlap
        order = np.lexsort((ov_si, ar_si, d_si, inv))
        sinv = inv[order]
        last = np.concatenate((sinv[1:] != sinv[:-1], [True])) if sinv.size else np.zeros(0, bool)
        rep = order[last]
        rep_tri_i = ti_si[rep]
        rep_tri_j = tj_si[rep]
        si_faces = np.unique(np.concatenate([fp_a, fp_b]))

    n_fp = int(fp_a.size)

    # --- contact: raw triangle-pair count; face-pair classification excludes SI ---
    ct_fa = np.zeros(0, np.int64)
    ct_fb = np.zeros(0, np.int64)
    n_ct_tri = int(ct_sel.sum())
    if n_ct_tri:
        c_a = fa_tri[ct_sel]
        c_b = fb_tri[ct_sel]
        c_min = np.minimum(c_a, c_b).astype(np.int64)
        c_max = np.maximum(c_a, c_b).astype(np.int64)
        c_keys = c_min * np.int64(n_faces) + c_max
        if n_fp:
            c_keys = c_keys[~np.isin(c_keys, keys)]
        if c_keys.size:
            ct_uniq = np.unique(c_keys)
            ct_fa = ct_uniq // np.int64(n_faces)
            ct_fb = ct_uniq % np.int64(n_faces)
    n_ct_fp = int(ct_fa.size)

    # --- shell classification ---
    same_fp = shell_labels[fp_a] == shell_labels[fp_b] if n_fp else np.zeros(0, bool)
    same_ct = shell_labels[ct_fa] == shell_labels[ct_fb] if n_ct_fp else np.zeros(0, bool)
    same_si_faces = 0
    cross_si_faces = 0
    if n_fp:
        same_mask = shell_labels[fp_a] == shell_labels[fp_b]
        fs_same = np.unique(np.concatenate([fp_a[same_mask], fp_b[same_mask]]))
        fs_cross = np.unique(np.concatenate([fp_a[~same_mask], fp_b[~same_mask]]))
        same_si_faces = int(fs_same.size)
        cross_si_faces = int(fs_cross.size)

    # --- boundary adjacency ---
    bnd_fp_edge = (boundary_face[fp_a] | boundary_face[fp_b]) if n_fp else np.zeros(0, bool)
    bnd_fp_both = (boundary_face[fp_a] & boundary_face[fp_b]) if n_fp else np.zeros(0, bool)
    bnd_fp_vert = (face_touch_bnd_vert[fp_a] | face_touch_bnd_vert[fp_b]) if n_fp else np.zeros(0, bool)
    si_face_bnd_edge = int(boundary_face[si_faces].sum()) if si_faces.size else 0
    si_face_bnd_vert = int(face_touch_bnd_vert[si_faces].sum()) if si_faces.size else 0
    ct_bnd_edge = int((boundary_face[ct_fa] | boundary_face[ct_fb]).sum()) if n_ct_fp else 0

    # --- depth stats (penetrating face pairs only; coplanar overlaps have no depth) ---
    pen_depth_fp = depth_fp[fp_is_pen] if n_fp else np.zeros(0)
    pct_depth = 100.0 * pen_depth_fp / diag if pen_depth_fp.size else np.zeros(0)
    stats = _percentile_stats(pct_depth)
    report["depth"] = {
        "unit": "% of bbox diagonal",
        "pair_set": "penetrating SI face pairs (coplanar_overlap excluded; coplanar overlaps have no penetration depth)",
        "abs_unit": "world units",
        **stats,
        "max_abs": float(pen_depth_fp.max()) if pen_depth_fp.size else None,
    }

    report["counts"] = {
        "candidate_pairs_after_broadphase": int(cand_total),
        "non_adjacent_aabb_overlapping_pairs": non_adj,
        "sat_intersecting_triangle_pairs": int(pos.size),
        "si_triangle_pair_count": n_si_tri,
        "si_face_pair_count": n_fp,
        "si_face_count": int(si_faces.size),
        "penetrating_face_pair_count": int(fp_is_pen.sum()) if n_fp else 0,
        "coplanar_overlap_face_pair_count": int(n_fp - int(fp_is_pen.sum())) if n_fp else 0,
        "contact_triangle_pair_count": n_ct_tri,
        "contact_face_pair_count": n_ct_fp,
    }

    report["shell"] = {
        "shell_count": int(sh["shell_count"]),
        "same_shell_face_pair_count": int(same_fp.sum()) if n_fp else 0,
        "cross_shell_face_pair_count": int((~same_fp).sum()) if n_fp else 0,
        "same_shell_face_pair_pct": _pct(int(same_fp.sum()) if n_fp else 0, n_fp),
        "cross_shell_face_pair_pct": _pct(int((~same_fp).sum()) if n_fp else 0, n_fp),
        "same_shell_si_face_count": same_si_faces,
        "cross_shell_si_face_count": cross_si_faces,
        "contact_same_shell_face_pair_count": int(same_ct.sum()) if n_ct_fp else 0,
        "contact_cross_shell_face_pair_count": int((~same_ct).sum()) if n_ct_fp else 0,
    }

    report["boundary"] = {
        "open_boundary_edge_count": int(sh["open_boundary_edge_count"]),
        "open_boundary_vertex_count": int(boundary_vmask.sum()),
        "open_boundary_face_count": int(boundary_face.sum()),
        "si_pairs_adjacent_to_open_boundary": int(bnd_fp_edge.sum()) if n_fp else 0,
        "si_pairs_adjacent_to_open_boundary_pct": _pct(int(bnd_fp_edge.sum()) if n_fp else 0, n_fp),
        "si_pairs_both_adjacent_to_open_boundary": int(bnd_fp_both.sum()) if n_fp else 0,
        "si_faces_adjacent_to_open_boundary": si_face_bnd_edge,
        "si_faces_adjacent_to_open_boundary_pct": _pct(si_face_bnd_edge, int(si_faces.size)),
        "si_pairs_touching_open_boundary_vertex": int(bnd_fp_vert.sum()) if n_fp else 0,
        "si_pairs_touching_open_boundary_vertex_pct": _pct(int(bnd_fp_vert.sum()) if n_fp else 0, n_fp),
        "si_faces_touching_open_boundary_vertex": si_face_bnd_vert,
        "si_faces_touching_open_boundary_vertex_pct": _pct(si_face_bnd_vert, int(si_faces.size)),
        "contact_pairs_adjacent_to_open_boundary": ct_bnd_edge,
    }

    # --- top pairs ---
    top_n = max(0, int(top))
    if n_fp and top_n > 0:
        order_top = np.lexsort((fp_b, fp_a, -fp_ov, -fp_area, -depth_fp))
        for idx in order_top[:top_n]:
            i = int(idx)
            ti_ = int(rep_tri_i[i])
            tj_ = int(rep_tri_j[i])
            is_pen = bool(fp_is_pen[i])
            rec = {
                "face_a": int(fp_a[i]),
                "face_b": int(fp_b[i]),
                "kind": "penetrating" if is_pen else "coplanar_overlap",
                "depth": float(depth_fp[i]),
                "depth_pct_diag": float(100.0 * depth_fp[i] / diag),
                "intersection_length": float(fp_ov[i]),
                "intersection_length_pct_diag": float(100.0 * fp_ov[i] / diag),
                "coplanar_overlap_area": float(fp_area[i]) if not is_pen else 0.0,
                "same_shell": bool(shell_labels[fp_a[i]] == shell_labels[fp_b[i]]),
                "face_a_adjacent_to_open_boundary": bool(boundary_face[fp_a[i]]),
                "face_b_adjacent_to_open_boundary": bool(boundary_face[fp_b[i]]),
                "tri_vertices_a": [int(x) for x in tris[ti_]],
                "tri_vertices_b": [int(x) for x in tris[tj_]],
            }
            report["top_pairs"].append(rec)

    report["timing"] = {
        "load_seconds": getattr(mesh, "parse_seconds", None),
        "analyze_seconds": float(time.perf_counter() - t0),
    }
    return report


def analyze_obj(path, eps=1e-7, grid_res=None, top=10, quiet=False):
    t0 = time.perf_counter()
    mesh = _mm.load_obj(path, quiet=True)
    t_load = time.perf_counter() - t0
    _log("loaded %s: %d verts, %d faces (%.3fs)" % (path, mesh.n_verts, mesh.n_faces, t_load), quiet)
    report = analyze_mesh(mesh, eps=eps, grid_res=grid_res, top=top)
    report["timing"]["load_seconds"] = float(t_load)
    _log("analyzed: %d SI face pairs, %d contacts (%.3fs)" % (
        report["counts"].get("si_face_pair_count", 0),
        report["counts"].get("contact_face_pair_count", 0),
        report["timing"].get("analyze_seconds", 0.0)), quiet)
    return report


def format_summary(rep):
    inp = rep["input"]
    cnt = rep["counts"]
    dep = rep["depth"]
    shl = rep["shell"]
    bnd = rep["boundary"]
    grid = rep["grid"]

    def f(x, nd=6):
        if x is None:
            return "-"
        if isinstance(x, (int, np.integer)):
            return str(int(x))
        try:
            xf = float(x)
        except (TypeError, ValueError):
            return str(x)
        if math.isnan(xf) or math.isinf(xf):
            return str(xf)
        return ("%." + str(nd) + "g") % xf

    lines = []
    lines.append("si_severity: %s" % (inp.get("path") or "-"))
    lines.append("  verts=%d faces=%d quads=%d tris_analyzed=%d degenerate_skipped=%d diag=%s" % (
        inp["vertices"], inp["faces"], inp["quads"], inp["triangles_analyzed"],
        inp["degenerate_triangles_skipped"], f(inp["bbox"]["diagonal"])))
    lines.append("  SI: face_pairs=%d faces=%d (penetrating=%d, coplanar_overlap=%d)" % (
        cnt["si_face_pair_count"], cnt["si_face_count"],
        cnt["penetrating_face_pair_count"], cnt["coplanar_overlap_face_pair_count"]))
    lines.append("  contact: face_pairs=%d triangle_pairs=%d  | SI triangle_pairs=%d" % (
        cnt["contact_face_pair_count"], cnt["contact_triangle_pair_count"],
        cnt["si_triangle_pair_count"]))
    lines.append("  depth %%diag: max=%s p99=%s p95=%s p50=%s mean=%s (max_abs=%s)" % (
        f(dep["max"]), f(dep["p99"]), f(dep["p95"]), f(dep["p50"]), f(dep["mean"]),
        f(dep["max_abs"])))
    lines.append("  shells=%d: same_pairs=%d cross_pairs=%d" % (
        shl["shell_count"], shl["same_shell_face_pair_count"],
        shl["cross_shell_face_pair_count"]))
    lines.append("  open_boundary: edges=%d verts=%d faces=%d | SI pairs adjacent=%d (%s%%) faces adjacent=%d (%s%%)" % (
        bnd["open_boundary_edge_count"], bnd["open_boundary_vertex_count"],
        bnd["open_boundary_face_count"],
        bnd["si_pairs_adjacent_to_open_boundary"], f(bnd["si_pairs_adjacent_to_open_boundary_pct"]),
        bnd["si_faces_adjacent_to_open_boundary"], f(bnd["si_faces_adjacent_to_open_boundary_pct"])))
    lines.append("  grid: res=%d dims=%s cells=%d assignments=%d raw_pairs=%d retries=%d | non_adj_aabb_pairs=%d" % (
        grid.get("grid_res", 0), grid.get("grid_dims"), grid.get("grid_cells", 0),
        grid.get("grid_assignments", 0), grid.get("grid_raw_pairs", 0),
        grid.get("grid_retries", 0), cnt["non_adjacent_aabb_overlapping_pairs"]))
    lines.append("  timing: analyze=%ss load=%ss" % (
        f(rep["timing"].get("analyze_seconds"), 4), f(rep["timing"].get("load_seconds"), 4)))
    return "\n".join(lines)


def write_json(path, obj, quiet=False):
    d = os.path.dirname(os.path.abspath(path))
    if d and not os.path.isdir(d):
        os.makedirs(d, exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(obj, fh, ensure_ascii=False, indent=2)
        fh.write("\n")
    _log("wrote %s" % path, quiet)


def build_parser():
    ap = argparse.ArgumentParser(
        prog="si_severity.py",
        description="AutoRemesher SI 穿透深度严重度只读基线工具（numpy-only）。",
        epilog="口径见脚本 docstring 或输出 JSON 的 definitions 字段。",
    )
    ap.add_argument("target", help="OBJ 输入路径")
    ap.add_argument("--json", nargs="?", const=True, default=None,
                    help="写 JSON 到指定路径；不带路径时为 <target>.si_severity.json")
    ap.add_argument("--eps", type=float, default=1e-7,
                    help="相对包围盒对角线的容差 eps_rel（默认 1e-7）")
    ap.add_argument("--grid-res", type=int, default=None,
                    help="空间网格最长轴分辨率；默认按三角形数启发式")
    ap.add_argument("--top", type=int, default=10,
                    help="top-N 最严重面对明细条数（默认 10；0 关闭）")
    ap.add_argument("--quiet", action="store_true", help="静默：不打印摘要/日志")
    return ap


def _default_json_path(target):
    root, ext = os.path.splitext(target)
    return root + ".si_severity.json"


def main(argv=None):
    args = build_parser().parse_args(argv)
    if not os.path.isfile(args.target):
        sys.stderr.write("[si_severity] input not found: %s\n" % args.target)
        return 2
    try:
        rep = analyze_obj(args.target, eps=args.eps, grid_res=args.grid_res,
                          top=args.top, quiet=args.quiet)
    except Exception as exc:
        sys.stderr.write("[si_severity] failed to analyze %s: %s\n" % (args.target, exc))
        return 2
    if args.json is not None:
        path = _default_json_path(args.target) if args.json is True else args.json
        write_json(path, rep, quiet=args.quiet)
        if not args.quiet:
            print(format_summary(rep))
        return 0
    # no --json: emit JSON to stdout (ASCII-safe so cp936 consoles do not break)
    sys.stdout.write(json.dumps(rep, ensure_ascii=True, indent=2) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
