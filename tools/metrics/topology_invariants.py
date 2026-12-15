#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AutoRemesher 拓扑健康不变量工具（只读，numpy + 标准库）。

对单个 OBJ / glTF (.glb/.gltf) 网格输出一份 JSON 体检报告。位置焊接口径与
tools/boundary_fidelity.py 完全一致（直接只读复用其 weld / welding_quantum /
loops_of / component_count），不修改该文件。

焊接口径 (--weld, 显式参数):
  none   原样（保留文件里的重复位置顶点）
  exact  合并 bit-identical 位置（boundary_fidelity 默认）
  1e-6   合并 bbox 对角线 1e-6 网格内的位置（boundary_fidelity 相对容差）

报告内容（均作用在焊接后的有效网格上）:
  * 重复位置顶点（有效网格上的精确重复；同时记录焊接前的原始重复）
  * 零长度边（位置重合的非自环边）+ 自环边使用次数
  * 退化面（Newell 面积 <= rel * diag^2，或面内出现重复顶点下标）
  * 非流形边（边被 >2 个面角使用）与非流形顶点（link graph 断开 / 分叉 / 邻接非流形边）
  * 边界边、边界顶点、边界走环 vs 连通分量（口径 = boundary_fidelity）
  * 边界顶点度数 != 2、边界分叉、边界 pinch (deg>=4)、boundary bowtie (pinch 且 link 断开)
  * 面经共享边连通的面分量 / 孤立壳（非最大分量）
  * 内部极点：内部顶点（非边界）中价 != 期望价的点；价 !=4 始终单列；
    相邻极点比、最近极点间距（以中位边长为单位，可计算时）、
    极点落在特征线（相邻面法向夹角 > 阈值）或贴边界的比例。

所有阈值均为显式 CLI 参数（--feature-angle-deg / --expected-valence /
--degenerate-area-rel / --zero-length-tol）。只读，不修改输入。

用法:
  python tools/metrics/topology_invariants.py MESH.obj [--weld exact|none|1e-6] \
      [--feature-angle-deg 30] [--expected-valence 4|6|auto] [--json OUT.json]

退出码: 0 正常 / 2 输入或参数错误。
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.dirname(HERE)
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

import boundary_fidelity as bf  # noqa: E402  (master tool, read-only reuse)

TOOL_NAME = "topology_invariants"
TOOL_VERSION = 1
WELD_MODES = ("none", "exact", "1e-6")
EXPECTED_VALENCE_CHOICES = ("4", "6", "auto")
POLE_SAMPLE_LIMIT = 2000

DEFINITIONS = {
    "duplicate_positions": "exact float position triples on the effective (post-weld) mesh; "
                           "excess = vertices - unique positions; duplicate_vertices = vertices sharing a position",
    "edges": "unique undirected edges between distinct vertex ids; multiplicity counts face-corner uses, "
             "self-loop corners (a==b) are excluded and counted separately; "
             "boundary=mult 1, interior=mult 2, non_manifold=mult>2",
    "degenerate_faces": "face Newell area <= degenerate_area_rel * bbox_diag^2, or any repeated vertex index in the face",
    "zero_length_edges": "unique non-self-loop edge whose endpoint distance <= zero_length_tol (default exact 0.0)",
    "non_manifold_vertices": "used vertex whose corner link graph is disconnected (bowtie/pinch), "
                             "branches (max link-node degree > 2), or is incident to a non-manifold edge",
    "boundary": "edges with multiplicity 1; walks = len(boundary_fidelity.loops_of(boundary edges)); "
                "components = boundary_fidelity.component_count(boundary edges); "
                "boundary degree = number of incident boundary edges; "
                "pinch = boundary degree >= 4; bowtie = pinch and vertex link graph disconnected",
    "components": "faces connected through shared edges (multiplicity >= 2); vertex-only contact does not connect shells; "
                  "isolated shells = all components except the largest one",
    "poles": "interior (non-boundary) used vertices whose valence != expected_valence; "
             "valence_ne_4 is always reported; adjacent = poles joined by a unique edge; "
             "touching_boundary = interior pole joined by an edge to a boundary vertex; "
             "on_feature_line = pole is an endpoint of a manifold edge whose two face normals differ by more than feature_angle_deg",
    "pole_spacing": "nearest other pole distance, in model units and in median unique-edge-length units; "
                    "if poles > sample_limit, deterministic linspace sampling is used and sampled=true",
}

def _duplicate_stats(vertices, max_examples=0):
    counts = {}
    for v in vertices:
        counts[v] = counts.get(v, 0) + 1
    groups = [(v, c) for v, c in counts.items() if c > 1]
    groups.sort(key=lambda item: (-item[1], item[0]))
    return {
        "groups": len(groups),
        "duplicate_vertices": int(sum(c for _, c in groups)),
        "excess_vertices": int(len(vertices) - len(counts)),
        "max_stack": int(max(counts.values())) if counts else 0,
        "examples": [
            {"position": [float(v[0]), float(v[1]), float(v[2])], "count": int(c)}
            for v, c in groups[:max(0, int(max_examples))]
        ],
    }


def _normalize_faces(faces, nv):
    out = []
    closing_dups = 0
    dropped_short = 0
    for face in faces:
        f = [int(x) for x in face]
        if len(f) > 1 and f[0] == f[-1]:
            while len(f) > 1 and f[0] == f[-1]:
                f.pop()
            closing_dups += 1
        if len(f) < 3:
            dropped_short += 1
            continue
        for idx in f:
            if idx < 0 or idx >= nv:
                raise ValueError("face index %d out of range (vertices=%d)" % (idx, nv))
        out.append(f)
    return out, closing_dups, dropped_short


def _compress(parent, iters=16):
    for _ in range(iters):
        p = parent[parent]
        if np.array_equal(p, parent):
            break
        parent = p
    return parent


def union_labels(n, pairs, max_iter=128):
    """n elements + (K,2) pairs -> smallest-label component id per element."""
    parent = np.arange(n, dtype=np.int64)
    if pairs is None or len(pairs) == 0 or n == 0:
        return parent
    a = pairs[:, 0]
    b = pairs[:, 1]
    for _ in range(max_iter):
        pa = parent[a]
        pb = parent[b]
        lo = np.minimum(pa, pb)
        hi = np.maximum(pa, pb)
        m = lo != hi
        if not m.any():
            break
        np.minimum.at(parent, hi[m], lo[m])
        parent = _compress(parent)
    return _compress(parent)


def _repeated_index_face_mask(flat, face_of, n_faces):
    mask = np.zeros(n_faces, dtype=bool)
    if flat.size < 2:
        return mask
    order = np.lexsort((flat, face_of))
    f_sorted = face_of[order]
    v_sorted = flat[order]
    dup = (f_sorted[1:] == f_sorted[:-1]) & (v_sorted[1:] == v_sorted[:-1])
    if dup.any():
        mask[f_sorted[1:][dup]] = True
    return mask


def _link_graph_report(flat, prev_v, next_v, nv, nm_edge_vertex_mask, max_examples):
    """Per-vertex corner link graph: disconnected / branching / incident to non-manifold edge."""
    link_disconnected = np.zeros(nv, dtype=bool)
    link_branch = np.zeros(nv, dtype=bool)
    nm_vertex = np.zeros(nv, dtype=bool)
    examples = []
    if flat.size == 0:
        return link_disconnected, link_branch, nm_vertex, examples

    order = np.argsort(flat, kind="stable")
    c_sorted = flat[order]
    p_sorted = prev_v[order]
    q_sorted = next_v[order]
    centers, c_start, c_count = np.unique(c_sorted, return_index=True, return_counts=True)

    for center, start, count in zip(centers.tolist(), c_start.tolist(), c_count.tolist()):
        nodes = {}
        adj = {}
        for k in range(start, start + count):
            x = int(p_sorted[k])
            y = int(q_sorted[k])
            if x == y:
                nodes[x] = nodes.get(x, 0) + 2
            else:
                nodes[x] = nodes.get(x, 0) + 1
                nodes[y] = nodes.get(y, 0) + 1
            adj.setdefault(x, []).append(y)
            adj.setdefault(y, []).append(x)
        visited = set()
        n_components = 0
        for node in nodes:
            if node in visited:
                continue
            n_components += 1
            visited.add(node)
            stack = [node]
            while stack:
                cur = stack.pop()
                for nb in adj.get(cur, ()):
                    if nb not in visited:
                        visited.add(nb)
                        stack.append(nb)
        disconnected = n_components > 1
        max_degree = max(nodes.values()) if nodes else 0
        branch = max_degree > 2
        incident = bool(nm_edge_vertex_mask[center])
        if disconnected:
            link_disconnected[center] = True
        if branch:
            link_branch[center] = True
        if disconnected or branch or incident:
            nm_vertex[center] = True
            if len(examples) < max_examples:
                examples.append({
                    "vertex": int(center),
                    "link_components": int(n_components),
                    "max_link_degree": int(max_degree),
                    "incident_to_non_manifold_edge": incident,
                })
    return link_disconnected, link_branch, nm_vertex, examples


def analyze_mesh(vertices, faces, weld_mode="exact", feature_angle_deg=30.0,
                 expected_valence="4", degenerate_area_rel=1e-12,
                 zero_length_tol=0.0, max_examples=20):
    """Compute the topology invariants report for an in-memory mesh (returns JSON-safe dict)."""
    t0 = time.perf_counter()
    if weld_mode not in WELD_MODES:
        raise ValueError("weld mode must be one of %s" % (WELD_MODES,))
    expected_valence = str(expected_valence)
    if expected_valence not in EXPECTED_VALENCE_CHOICES:
        raise ValueError("expected_valence must be one of %s" % (EXPECTED_VALENCE_CHOICES,))
    feature_angle_deg = float(feature_angle_deg)
    if not (0.0 <= feature_angle_deg <= 180.0):
        raise ValueError("feature_angle_deg must be in [0, 180]")
    degenerate_area_rel = float(degenerate_area_rel)
    zero_length_tol = float(zero_length_tol)
    if degenerate_area_rel < 0.0 or zero_length_tol < 0.0:
        raise ValueError("degenerate_area_rel and zero_length_tol must be >= 0")
    if int(max_examples) < 0:
        raise ValueError("max_examples must be >= 0")
    max_examples = int(max_examples)

    vertices = [(float(v[0]), float(v[1]), float(v[2])) for v in vertices]
    norm_faces, closing_dups, dropped_short = _normalize_faces(faces, len(vertices))
    raw_dup = _duplicate_stats(vertices, max_examples)

    # ---- welding (same convention as tools/boundary_fidelity.py) ----------
    if weld_mode == "none":
        eff_v, eff_f, merged, dropped = vertices, norm_faces, 0, 0
        quantum = 0.0
    else:
        eff_v, eff_f, merged, dropped = bf.weld(vertices, norm_faces, weld_mode)
        eff_v = [(float(v[0]), float(v[1]), float(v[2])) for v in eff_v]
        quantum = bf.welding_quantum(vertices, "1e-6") if weld_mode == "1e-6" else 0.0

    nv = len(eff_v)
    F = len(eff_f)
    V = np.array(eff_v, dtype=np.float64) if nv else np.zeros((0, 3), dtype=np.float64)

    sizes = np.fromiter((len(f) for f in eff_f), dtype=np.int64, count=F) if F else np.zeros(0, dtype=np.int64)
    starts = np.zeros(F + 1, dtype=np.int64)
    if F:
        np.cumsum(sizes, out=starts[1:])
    M = int(starts[-1]) if F else 0
    flat = np.fromiter((idx for f in eff_f for idx in f), dtype=np.int64, count=M) if M else np.zeros(0, dtype=np.int64)
    face_of = np.repeat(np.arange(F, dtype=np.int64), sizes) if F else np.zeros(0, dtype=np.int64)
    if M:
        base_rep = np.repeat(starts[:-1], sizes)
        size_rep = np.repeat(sizes, sizes)
        local = np.arange(M, dtype=np.int64) - base_rep
        prev_v = flat[base_rep + (local - 1) % size_rep]
        next_v = flat[base_rep + (local + 1) % size_rep]
    else:
        prev_v = np.zeros(0, dtype=np.int64)
        next_v = np.zeros(0, dtype=np.int64)

    # ---- used vertices / bbox --------------------------------------------
    if M:
        used_idx = np.unique(flat)
        used_mask = np.zeros(nv, dtype=bool)
        used_mask[used_idx] = True
    else:
        used_mask = np.zeros(nv, dtype=bool)
    n_used = int(used_mask.sum())
    if n_used:
        Vu = V[used_mask]
        bmin = Vu.min(axis=0)
        bmax = Vu.max(axis=0)
    else:
        bmin = np.zeros(3)
        bmax = np.zeros(3)
    bsize = bmax - bmin
    diag = float(np.linalg.norm(bsize))
    diag2 = diag * diag if diag > 0.0 else 1.0

    # ---- faces: area / normals / repeated indices ------------------------
    if M:
        directed_a = flat
        directed_b = next_v
        cr = np.cross(V[directed_a], V[directed_b])
        nrm = np.add.reduceat(cr, starts[:-1], axis=0)
        nlen = np.linalg.norm(nrm, axis=1)
        area = 0.5 * nlen
        face_norm = np.zeros((F, 3), dtype=np.float64)
        nz = nlen > 0.0
        face_norm[nz] = nrm[nz] / nlen[nz, None]
        self_loop_corner = directed_a == directed_b
    else:
        area = np.zeros(0, dtype=np.float64)
        face_norm = np.zeros((0, 3), dtype=np.float64)
        self_loop_corner = np.zeros(0, dtype=bool)

    repeated = _repeated_index_face_mask(flat, face_of, F)
    area_degenerate = area <= (degenerate_area_rel * diag2)
    degenerate = area_degenerate | repeated
    deg_examples = []
    for fi in np.nonzero(degenerate)[0].tolist():
        if len(deg_examples) >= max_examples:
            break
        reason = "both" if (area_degenerate[fi] and repeated[fi]) else (
            "repeated_index" if repeated[fi] else "area")
        deg_examples.append({"face": int(fi), "reason": reason})

    # ---- edges ------------------------------------------------------------
    keep = ~self_loop_corner
    maxnv = max(nv, 1)
    lo = np.minimum(directed_a[keep], directed_b[keep]) if M else np.zeros(0, dtype=np.int64)
    hi = np.maximum(directed_a[keep], directed_b[keep]) if M else np.zeros(0, dtype=np.int64)
    key = lo.astype(np.int64) * maxnv + hi.astype(np.int64)
    owner = face_of[keep]
    order = np.argsort(key, kind="stable") if key.size else np.zeros(0, dtype=np.int64)
    ks = key[order]
    fs = owner[order]
    if ks.size:
        uniq, ustart, ucount = np.unique(ks, return_index=True, return_counts=True)
        u = (uniq // maxnv).astype(np.int64)
        w = (uniq % maxnv).astype(np.int64)
        elen = np.linalg.norm(V[w] - V[u], axis=1)
    else:
        u = np.zeros(0, dtype=np.int64)
        w = np.zeros(0, dtype=np.int64)
        ucount = np.zeros(0, dtype=np.int64)
        ustart = np.zeros(0, dtype=np.int64)
        elen = np.zeros(0, dtype=np.float64)
        fs = np.zeros(0, dtype=np.int64)
    E = int(u.size)

    zero_vec = np.zeros(0, dtype=np.int64)
    boundary_mask = ucount == 1
    interior_edge_mask = ucount == 2
    nonmanifold_edge_mask = ucount > 2
    bu = u[boundary_mask] if E else zero_vec
    bw = w[boundary_mask] if E else zero_vec
    nmu = u[nonmanifold_edge_mask] if E else zero_vec
    nmw = w[nonmanifold_edge_mask] if E else zero_vec

    base_used = used_mask
    valence = np.bincount(np.concatenate([u, w]), minlength=nv) if E else np.zeros(nv, dtype=np.int64)
    boundary_vertex_mask = np.zeros(nv, dtype=bool)
    if E and boundary_mask.any():
        boundary_vertex_mask[bu] = True
        boundary_vertex_mask[bw] = True
    boundary_vertices = int(boundary_vertex_mask.sum())

    boundary_edge_list = [(int(x), int(y)) for x, y in zip(bu.tolist(), bw.tolist())] if E else []
    b_components = bf.component_count(boundary_edge_list) if boundary_edge_list else 0
    b_walks = len(bf.loops_of(boundary_edge_list)) if boundary_edge_list else 0
    bdeg = np.bincount(np.concatenate([bu, bw]), minlength=nv) if boundary_edge_list else np.zeros(nv, dtype=np.int64)
    bdeg_vals = bdeg[boundary_vertex_mask]
    bdeg_hist = {}
    if bdeg_vals.size:
        kk, cc = np.unique(bdeg_vals, return_counts=True)
        bdeg_hist = {str(int(k)): int(c) for k, c in zip(kk, cc)}
    deg_ne_2 = int((bdeg_vals != 2).sum()) if bdeg_vals.size else 0
    b_branch = int((bdeg_vals >= 3).sum()) if bdeg_vals.size else 0
    b_pinch = int((bdeg_vals >= 4).sum()) if bdeg_vals.size else 0
    b_deg1 = int((bdeg_vals == 1).sum()) if bdeg_vals.size else 0
    boundary_examples = []
    if bdeg_vals.size:
        bad = np.nonzero(boundary_vertex_mask & (bdeg != 2))[0].tolist()
        for vi in bad[:max_examples]:
            boundary_examples.append({"vertex": int(vi), "boundary_degree": int(bdeg[vi])})

    # ---- non-manifold vertices (corner link graph) -----------------------
    nm_edge_vertex_mask = np.zeros(nv, dtype=bool)
    if E and nonmanifold_edge_mask.any():
        nm_edge_vertex_mask[nmu] = True
        nm_edge_vertex_mask[nmw] = True
    link_disconnected, link_branch, nm_vertex_mask, nm_vertex_examples = _link_graph_report(
        flat, prev_v, next_v, nv, nm_edge_vertex_mask, max_examples)
    nm_vertex_total = int(nm_vertex_mask.sum())
    nm_edge_count = int(nonmanifold_edge_mask.sum()) if E else 0
    nm_edge_examples = [[int(x), int(y)] for x, y in zip(nmu[:max_examples].tolist(), nmw[:max_examples].tolist())]

    # ---- face components --------------------------------------------------
    multi = ucount >= 2 if E else np.zeros(0, dtype=bool)
    if E and multi.any():
        cnt = ucount[multi]
        st = ustart[multi]
        n_each = cnt - 1
        total_p = int(n_each.sum())
        seg = np.repeat(np.cumsum(n_each) - n_each, n_each)
        member_pos = np.repeat(st + 1, n_each) + (np.arange(total_p, dtype=np.int64) - seg)
        pairs = np.stack([np.repeat(fs[st], n_each), fs[member_pos]], axis=1)
    else:
        pairs = np.zeros((0, 2), dtype=np.int64)
    labels = union_labels(F, pairs)
    if F:
        _, fcounts = np.unique(labels, return_counts=True)
        desc = np.sort(fcounts)[::-1]
    else:
        desc = np.zeros(0, dtype=np.int64)
    n_components = int(desc.size)
    if F:
        largest_ratio = float(desc[0]) / float(F)
        top2_ratio = float(desc[:2].sum()) / float(F)
        top3_ratio = float(desc[:3].sum()) / float(F)
        isolated = desc[1:]
        small_shells = int((desc <= 3).sum())
        isolated_shells = int(isolated.size)
        isolated_face_total = int(isolated.sum())
        isolated_ratio = float(isolated.sum()) / float(F)
        isolated_small = int((isolated <= 3).sum())
        isolated_range = [int(isolated.min()), int(isolated.max())] if isolated.size else []
    else:
        largest_ratio = top2_ratio = top3_ratio = 0.0
        small_shells = isolated_shells = isolated_face_total = isolated_small = 0
        isolated_ratio = 0.0
        isolated_range = []

    # ---- poles ------------------------------------------------------------
    interior_mask = base_used & ~boundary_vertex_mask
    interior_count = int(interior_mask.sum())
    ival = valence[interior_mask]
    interior_hist = {}
    if ival.size:
        kk, cc = np.unique(ival, return_counts=True)
        interior_hist = {str(int(k)): int(c) for k, c in zip(kk, cc)}
    ne4 = int((ival != 4).sum()) if ival.size else 0
    quads = int((sizes == 4).sum()) if F else 0
    if expected_valence == "auto":
        expected_val = 4 if quads >= (F - quads) else 6
    else:
        expected_val = int(expected_valence)
    pole_mask = interior_mask & (valence != expected_val)
    pole_count = int(pole_mask.sum())
    lower = int((pole_mask & (valence < expected_val)).sum())
    higher = int((pole_mask & (valence > expected_val)).sum())
    pole_idx = np.nonzero(pole_mask)[0]

    adj_pairs = 0
    adj_poles = 0
    if E and pole_count:
        pm = pole_mask[u] & pole_mask[w]
        adj_pairs = int(pm.sum())
        if adj_pairs:
            adj_vertex_mask = np.zeros(nv, dtype=bool)
            adj_vertex_mask[u[pm]] = True
            adj_vertex_mask[w[pm]] = True
            adj_poles = int((adj_vertex_mask & pole_mask).sum())

    near_boundary_mask = np.zeros(nv, dtype=bool)
    if E and boundary_vertices:
        touch = boundary_vertex_mask[u] | boundary_vertex_mask[w]
        if touch.any():
            near_boundary_mask[u[touch]] = True
            near_boundary_mask[w[touch]] = True
    poles_touch_boundary = int((pole_mask & near_boundary_mask).sum()) if pole_count else 0

    # feature edges: manifold edge (2 corner uses, distinct faces) with normal angle > threshold
    feature_edge_mask = np.zeros(E, dtype=bool)
    if E:
        two_idx = np.nonzero(interior_edge_mask)[0]
        if two_idx.size:
            f1 = fs[ustart[two_idx]]
            f2 = fs[ustart[two_idx] + 1]
            n1 = face_norm[f1] if F else np.zeros((0, 3))
            n2 = face_norm[f2] if F else np.zeros((0, 3))
            ok = (f1 != f2) & (np.linalg.norm(n1, axis=1) > 0.0) & (np.linalg.norm(n2, axis=1) > 0.0)
            if ok.any():
                dots = np.clip(np.einsum("ij,ij->i", n1[ok], n2[ok]), -1.0, 1.0)
                angles = np.degrees(np.arccos(dots))
                sel = angles > feature_angle_deg
                feature_edge_mask[two_idx[ok][sel]] = True
    feature_edges = int(feature_edge_mask.sum()) if E else 0
    feature_vertex_mask = np.zeros(nv, dtype=bool)
    if feature_edges:
        feature_vertex_mask[u[feature_edge_mask]] = True
        feature_vertex_mask[w[feature_edge_mask]] = True
    poles_on_feature = int((pole_mask & feature_vertex_mask).sum()) if pole_count else 0
    poles_feature_or_boundary = int((pole_mask & (feature_vertex_mask | near_boundary_mask)).sum()) if pole_count else 0

    # pole spacing
    if E:
        edge_length_stats = {
            "min": float(elen.min()),
            "p05": float(np.percentile(elen, 5)),
            "median": float(np.median(elen)),
            "mean": float(elen.mean()),
            "p95": float(np.percentile(elen, 95)),
            "max": float(elen.max()),
        }
        median_edge = float(np.median(elen))
    else:
        edge_length_stats = {}
        median_edge = 0.0
    if median_edge > 0.0:
        unit = median_edge
        unit_source = "median_edge_length"
    elif diag > 0.0:
        unit = diag / 100.0
        unit_source = "bbox_diagonal/100"
    else:
        unit = 1.0
        unit_source = "1.0"

    spacing = {
        "referenced_poles": pole_count,
        "used_samples": 0,
        "sampled": False,
        "sample_limit": POLE_SAMPLE_LIMIT,
        "unit": float(unit),
        "unit_source": unit_source,
        "nearest_p50": None,
        "nearest_p95": None,
        "nearest_max": None,
        "nearest_p50_edges": None,
        "nearest_p95_edges": None,
    }
    if pole_count >= 2:
        if pole_count > POLE_SAMPLE_LIMIT:
            pick = np.linspace(0, pole_count - 1, POLE_SAMPLE_LIMIT).astype(np.int64)
            sample_idx = pole_idx[pick]
            sampled = True
        else:
            sample_idx = pole_idx
            sampled = False
        pos = V[sample_idx]
        ns = int(pos.shape[0])
        nearest = np.full(ns, np.inf, dtype=np.float64)
        step = 128
        for s0 in range(0, ns, step):
            block = pos[s0:s0 + step]
            diff = block[:, None, :] - pos[None, :, :]
            dist = np.sqrt(np.einsum("ijk,ijk->ij", diff, diff))
            rows = np.arange(dist.shape[0])
            dist[rows, s0 + rows] = np.inf
            nearest[s0:s0 + dist.shape[0]] = dist.min(axis=1)
        finite = nearest[np.isfinite(nearest)]
        if finite.size:
            p50 = float(np.median(finite))
            p95 = float(np.percentile(finite, 95))
            pmax = float(finite.max())
            spacing.update({
                "used_samples": ns,
                "sampled": bool(sampled),
                "nearest_p50": p50,
                "nearest_p95": p95,
                "nearest_max": pmax,
                "nearest_p50_edges": p50 / unit,
                "nearest_p95_edges": p95 / unit,
            })

    zero_len_mask = elen <= zero_length_tol if E else np.zeros(0, dtype=bool)
    zero_len_count = int(zero_len_mask.sum()) if E else 0
    zero_len_examples = []
    if zero_len_count:
        zi = np.nonzero(zero_len_mask)[0][:max_examples]
        zero_len_examples = [[int(u[i]), int(w[i])] for i in zi.tolist()]
    mult_hist = {}
    if E:
        kk, cc = np.unique(ucount, return_counts=True)
        mult_hist = {str(int(k)): int(c) for k, c in zip(kk, cc)}

    # effective duplicate stats (after welding)
    dup_stats = _duplicate_stats(eff_v, max_examples)

    # boundary pinch/bowtie
    boundary_pinch_mask = boundary_vertex_mask & (bdeg >= 4)
    b_bowtie = int((boundary_pinch_mask & link_disconnected).sum())
    boundary_nm_vertices = int((boundary_vertex_mask & nm_vertex_mask).sum())
    pinch_examples = []
    if b_pinch:
        pi = np.nonzero(boundary_pinch_mask)[0].tolist()
        for vi in pi[:max_examples]:
            pinch_examples.append({
                "vertex": int(vi),
                "boundary_degree": int(bdeg[vi]),
                "link_disconnected": bool(link_disconnected[vi]),
            })

    report = {
        "tool": TOOL_NAME,
        "version": TOOL_VERSION,
        "parameters": {
            "weld": weld_mode,
            "feature_angle_deg": feature_angle_deg,
            "expected_valence": expected_valence,
            "degenerate_area_rel": degenerate_area_rel,
            "zero_length_tol": zero_length_tol,
            "max_examples": max_examples,
        },
        "weld": {
            "mode": weld_mode,
            "quantum": float(quantum),
            "quantum_definition": "0 for none/exact; 1e-6 * input bbox diagonal for 1e-6",
            "input_vertices": len(vertices),
            "input_faces": len(norm_faces),
            "vertices": nv,
            "faces": F,
            "merged_vertices": int(merged),
            "dropped_faces": int(dropped),
            "input_duplicate_position_excess": int(raw_dup["excess_vertices"]),
        },
        "mesh": {
            "vertices": nv,
            "vertices_used": n_used,
            "unreferenced_vertices": int(nv - n_used),
            "faces": F,
            "face_size_histogram": {str(int(k)): int(c) for k, c in
                                    zip(*np.unique(sizes, return_counts=True))} if F else {},
            "quads": quads,
            "triangles": int((sizes == 3).sum()) if F else 0,
            "ngons": int((sizes > 4).sum()) if F else 0,
            "quad_ratio": (float(quads) / float(F)) if F else 0.0,
            "closing_duplicate_faces_normalized": int(closing_dups),
            "dropped_short_faces": int(dropped_short),
            "bbox": {
                "min": [float(x) for x in bmin],
                "max": [float(x) for x in bmax],
                "size": [float(x) for x in bsize],
                "diagonal": diag,
            },
        },
        "duplicate_positions": {
            "groups": int(dup_stats["groups"]),
            "duplicate_vertices": int(dup_stats["duplicate_vertices"]),
            "excess_vertices": int(dup_stats["excess_vertices"]),
            "max_stack": int(dup_stats["max_stack"]),
            "examples": dup_stats["examples"],
            "input_groups": int(raw_dup["groups"]),
            "input_duplicate_vertices": int(raw_dup["duplicate_vertices"]),
            "input_excess_vertices": int(raw_dup["excess_vertices"]),
            "input_max_stack": int(raw_dup["max_stack"]),
        },
        "degenerate_faces": {
            "count": int(degenerate.sum()),
            "ratio": (float(degenerate.sum()) / float(F)) if F else 0.0,
            "area_degenerate": int(area_degenerate.sum()),
            "repeated_index": int(repeated.sum()),
            "area_only": int((area_degenerate & ~repeated).sum()),
            "repeated_only": int((repeated & ~area_degenerate).sum()),
            "both": int((area_degenerate & repeated).sum()),
            "zero_area": int((area == 0.0).sum()) if F else 0,
            "area_rel_threshold": degenerate_area_rel,
            "examples": deg_examples,
        },
        "edges": {
            "unique": E,
            "boundary": int(boundary_mask.sum()) if E else 0,
            "interior": int(interior_edge_mask.sum()) if E else 0,
            "non_manifold": nm_edge_count,
            "multiplicity_max": int(ucount.max()) if E else 0,
            "multiplicity_histogram": mult_hist,
            "feature": feature_edges,
            "self_loop_edge_uses": int(self_loop_corner.sum()) if M else 0,
            "zero_length": zero_len_count,
            "zero_length_tolerance": zero_length_tol,
            "zero_length_examples": zero_len_examples,
            "length": edge_length_stats,
            "median_length": median_edge,
        },
        "non_manifold": {
            "edges": nm_edge_count,
            "edge_multiplicity_max": int(ucount.max()) if E else 0,
            "edge_examples": nm_edge_examples,
            "vertices": nm_vertex_total,
            "link_disconnected_vertices": int(link_disconnected.sum()),
            "link_branch_vertices": int(link_branch.sum()),
            "incident_to_non_manifold_edge_vertices": int(nm_edge_vertex_mask.sum()),
            "vertex_examples": nm_vertex_examples,
        },
        "boundary": {
            "edges": int(boundary_mask.sum()) if E else 0,
            "vertices": boundary_vertices,
            "walks": int(b_walks),
            "components": int(b_components),
            "walks_minus_components": int(b_walks - b_components),
            "degree_histogram": bdeg_hist,
            "vertices_degree_ne_2": deg_ne_2,
            "degree1_vertices": b_deg1,
            "branch_vertices": b_branch,
            "pinch_vertices": b_pinch,
            "bowtie_vertices": b_bowtie,
            "non_manifold_vertices": boundary_nm_vertices,
            "degree_ne_2_examples": boundary_examples,
            "pinch_examples": pinch_examples,
        },
        "components": {
            "count": n_components,
            "largest_face_ratio": largest_ratio,
            "top2_face_ratio": top2_ratio,
            "top3_face_ratio": top3_ratio,
            "face_count_histogram_top10": [int(x) for x in desc[:10]],
            "small_shells_le_3_faces": small_shells,
            "isolated_shells": isolated_shells,
            "isolated_shell_face_total": isolated_face_total,
            "isolated_shell_face_ratio": isolated_ratio,
            "isolated_shell_small_count": isolated_small,
            "isolated_shell_face_count_range": isolated_range,
        },
        "poles": {
            "expected_valence": int(expected_val),
            "expected_valence_mode": expected_valence,
            "interior_vertices": interior_count,
            "interior_valence_histogram": interior_hist,
            "interior_valence_ne_4": ne4,
            "interior_valence_ne_4_ratio": (float(ne4) / interior_count) if interior_count else 0.0,
            "count": pole_count,
            "ratio": (float(pole_count) / interior_count) if interior_count else 0.0,
            "per_1000_faces": (1000.0 * pole_count / F) if F else 0.0,
            "lower_valence_than_expected": lower,
            "higher_valence_than_expected": higher,
            "touching_boundary": poles_touch_boundary,
            "touching_boundary_ratio": (float(poles_touch_boundary) / pole_count) if pole_count else 0.0,
            "adjacent_pairs": adj_pairs,
            "poles_with_adjacent_pole": adj_poles,
            "adjacent_ratio": (float(adj_poles) / pole_count) if pole_count else 0.0,
            "feature_edges": feature_edges,
            "feature_angle_deg": feature_angle_deg,
            "on_feature_line": poles_on_feature,
            "on_feature_line_ratio": (float(poles_on_feature) / pole_count) if pole_count else 0.0,
            "on_feature_or_touching_boundary": poles_feature_or_boundary,
            "on_feature_or_touching_boundary_ratio": (
                float(poles_feature_or_boundary) / pole_count) if pole_count else 0.0,
            "spacing": spacing,
            "examples": [int(x) for x in pole_idx[:max_examples].tolist()],
        },
        "definitions": DEFINITIONS,
        "seconds": round(time.perf_counter() - t0, 3),
    }
    return report


def measure(path, weld_mode="exact", feature_angle_deg=30.0, expected_valence="4",
            degenerate_area_rel=1e-12, zero_length_tol=0.0, max_examples=20):
    """Load a mesh (OBJ/GLB/GLTF via boundary_fidelity.load_mesh) and return its report."""
    vertices, faces = bf.load_mesh(path)
    report = analyze_mesh(
        vertices, faces, weld_mode=weld_mode, feature_angle_deg=feature_angle_deg,
        expected_valence=expected_valence, degenerate_area_rel=degenerate_area_rel,
        zero_length_tol=zero_length_tol, max_examples=max_examples)
    report["file"] = os.path.abspath(path)
    report["bytes"] = os.path.getsize(path)
    return report


def build_parser():
    parser = argparse.ArgumentParser(
        prog="topology_invariants.py",
        description="Read-only topology health invariants for one OBJ/GLB/GLTF mesh (numpy-only).")
    parser.add_argument("mesh", help="input mesh path (.obj, .glb, .gltf)")
    parser.add_argument("--weld", choices=WELD_MODES, default="exact",
                        help="position weld convention before measuring (default: exact)")
    parser.add_argument("--feature-angle-deg", type=float, default=30.0,
                        help="normal-angle threshold (deg) for a manifold edge to count as a feature line")
    parser.add_argument("--expected-valence", choices=EXPECTED_VALENCE_CHOICES, default="4",
                        help="interior vertex valence expected to be regular (default: 4)")
    parser.add_argument("--degenerate-area-rel", type=float, default=1e-12,
                        help="face area <= rel * bbox_diag^2 counts as degenerate (default: 1e-12)")
    parser.add_argument("--zero-length-tol", type=float, default=0.0,
                        help="edge length <= tol counts as zero-length (default: 0.0, exact)")
    parser.add_argument("--max-examples", type=int, default=20,
                        help="cap on example vertex/edge/face ids in the JSON (default: 20)")
    parser.add_argument("--json", dest="json_path", metavar="OUT.json", default=None,
                        help="also write the JSON report to this path")
    parser.add_argument("--quiet", action="store_true", help="suppress the stdout JSON")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        report = measure(
            args.mesh, weld_mode=args.weld, feature_angle_deg=args.feature_angle_deg,
            expected_valence=args.expected_valence,
            degenerate_area_rel=args.degenerate_area_rel,
            zero_length_tol=args.zero_length_tol, max_examples=args.max_examples)
        text = json.dumps(report, ensure_ascii=False, indent=2) + "\n"
        if args.json_path:
            with open(args.json_path, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(text)
        if not args.quiet:
            sys.stdout.write(text)
    except (OSError, ValueError, bf.UnsupportedPrimitive, bf.GltfError) as exc:
        sys.stderr.write("topology_invariants: %s\n" % exc)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
