#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""face_budget — 四边网格面预算分配与有效分辨率标尺（numpy-only）。

把每个面**互斥地**划入四个区域之一（优先级从高到低）：
  1. open_boundary   开放边界带（接触开放边界边，可用 --boundary-rings 扩环）
  2. crease_junction 折痕/junction 带（接触二面角 >= --crease-deg 的折痕边、
                      非流形边，或接触非规则/多折痕 junction 顶点）
  3. curvature       曲率区（接触二面角在 [--curvature-deg, --crease-deg) 的光滑边）
  4. planar_core     平面核心（其余面）

每个区域报告面数占比、面积分布（min/p50/p95/max）、边长分布、
有效分辨率（bbox 对角/quad 边长、曲率半径内 quad 数、曲率每 quad 角度、
特征链上的 quad 数）以及欠/过采样诊断。输出 JSON。

用法:
  python tools/metrics/face_budget.py MESH.obj
  python tools/metrics/face_budget.py MESH.obj --json out.json --crease-deg 40 --curvature-deg 10
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import mesh_metrics as mm  # noqa: E402

TOOL_VERSION = "1.0"

REGIONS = ("planar_core", "crease_junction", "open_boundary", "curvature")
REGION_LABEL = {"planar_core": 0, "crease_junction": 1, "open_boundary": 2, "curvature": 3}

LIMITS = [
    "Regions are an exclusive partition of faces; precedence: open_boundary > crease_junction > curvature > planar_core.",
    "An edge incident to faces of different regions is counted in each region's incident-edge length distribution; the global edge distribution counts each unique edge once.",
    "Non-manifold edges (incident face count > 2) are treated as crease/junction edges; open boundary means incident face count == 1.",
    "Junction vertices: interior vertices (not on an open boundary) whose incident face count != --junction-valence, or with >= 3 incident crease/non-manifold edges.",
    "Curvature radius is estimated per smooth manifold edge as R = span / dihedral_angle_rad, where span is the distance between the two incident face centroids across the shared edge (perpendicular local scale, not the along-edge length); dihedral is strictly below --crease-deg. Per-face radius is the median over its valid smooth edges. This is a discrete chord estimator: on an N-segment cylinder R_est is slightly below R and approaches R as N grows.",
    "Effective resolution: quads_per_bbox_diagonal = bbox_diag / region edge_len p50; quads_per_curvature_radius = median(R_face / h_face); curvature_angle_deg_per_quad = degrees(median(h_face / R_face)); feature chain quads = number of feature edges along each connected crease/boundary chain.",
    "Sampling diagnosis is local to curvature-region faces (angle per quad vs --curv-angle-deg with --under-ratio/--over-ratio); other faces fall back to --planar-target-quads if > 0, and faces with aspect ratio > --aspect-under are flagged under-sampled; remaining faces are not_applicable.",
    "Metric is a diagnostic ruler, not a pass/fail gate; all thresholds are explicit CLI parameters and recorded in the JSON.",
]


def _stats(values):
    """Return distribution summary for a 1-D array; empty -> count 0 / None."""
    a = np.asarray(values, dtype=np.float64).ravel()
    a = a[np.isfinite(a)]
    if a.size == 0:
        return {"count": 0, "min": None, "p50": None, "p95": None,
                "max": None, "mean": None}
    return {
        "count": int(a.size),
        "min": float(np.min(a)),
        "p50": float(np.percentile(a, 50)),
        "p95": float(np.percentile(a, 95)),
        "max": float(np.max(a)),
        "mean": float(np.mean(a)),
    }


def _ratio(a, b):
    if b is None or b == 0 or not np.isfinite(b):
        return None
    a = float(a)
    return float(a / b) if np.isfinite(a) else None


def _safe_median(a):
    a = np.asarray(a, dtype=np.float64)
    a = a[np.isfinite(a)]
    if a.size == 0:
        return None
    return float(np.median(a))


def _mesh_core(mesh):
    """Build per-face / per-edge / per-vertex incidence structures with numpy."""
    nv = mesh.n_verts
    F = mesh.n_faces
    sizes = mesh.face_sizes.astype(np.int64)
    starts = mesh.face_starts.astype(np.int64)
    idx = mesh.face_idx.astype(np.int64)
    verts = np.asarray(mesh.verts, dtype=np.float64)

    total_corners = int(idx.size)
    if F == 0 or total_corners == 0:
        raise ValueError("mesh has no faces")

    face_of_corner = np.repeat(np.arange(F, dtype=np.int64), sizes)
    corner_base = np.repeat(starts[:-1], sizes)
    corner_off = np.arange(total_corners, dtype=np.int64) - corner_base
    size_of_corner = np.repeat(sizes, sizes)
    next_corner = corner_base + (corner_off + 1) % size_of_corner

    v_a = idx
    v_b = idx[next_corner]
    occ_len = np.linalg.norm(verts[v_a] - verts[v_b], axis=1)

    # Unique undirected edges keyed by min*nv+max.
    emin = np.minimum(v_a, v_b)
    emax = np.maximum(v_a, v_b)
    key = emin * np.int64(max(nv, 1)) + emax
    uniq_key, first_occ, occ_inv, edge_counts = np.unique(
        key, return_index=True, return_inverse=True, return_counts=True)
    U = int(uniq_key.size)
    # Recover endpoint vertices from first occurrence of each unique edge.
    e_a = v_a[first_occ]
    e_b = v_b[first_occ]
    # edge_lengths via occurrence -> unique reduction (all occurrences same length).
    edge_len = occ_len[first_occ]
    occ_face = face_of_corner
    occ_edge = occ_inv.astype(np.int64)

    # Face normals / areas via fan triangulation.
    tris = mesh.triangles()
    if tris.shape[0]:
        p0 = verts[tris[:, 0]]
        p1 = verts[tris[:, 1]]
        p2 = verts[tris[:, 2]]
        cross = np.cross(p1 - p0, p2 - p0)
        tri_ids = np.arange(tris.shape[0], dtype=np.int64)
        # Map triangles to faces (fan triangulation gives sizes-2 per face).
        k2 = np.clip(sizes - 2, 0, None)
        face_of_tri = np.repeat(np.arange(F, dtype=np.int64), k2)
        tri_area = 0.5 * np.linalg.norm(cross, axis=1)
        face_area = np.zeros(F, dtype=np.float64)
        np.add.at(face_area, face_of_tri, tri_area)
        nsum = np.zeros((F, 3), dtype=np.float64)
        np.add.at(nsum, face_of_tri, cross)
        nlen = np.linalg.norm(nsum, axis=1)
        normals = np.zeros((F, 3), dtype=np.float64)
        ok_n = nlen > 0
        normals[ok_n] = nsum[ok_n] / nlen[ok_n, None]
        degenerate_normal = ~ok_n
        del tri_ids
    else:
        face_area = np.zeros(F, dtype=np.float64)
        normals = np.zeros((F, 3), dtype=np.float64)
        degenerate_normal = np.ones(F, dtype=bool)

    # Face centroids (used as the local span across an edge for curvature radius).
    face_centroid = np.zeros((F, 3), dtype=np.float64)
    np.add.at(face_centroid, face_of_corner, verts[idx])
    face_centroid /= sizes.astype(np.float64)[:, None]

    # Per-face edge length stats.
    face_sum_len = np.zeros(F, dtype=np.float64)
    np.add.at(face_sum_len, occ_face, occ_len)
    face_h = face_sum_len / sizes.astype(np.float64)
    face_min_e = np.full(F, np.inf, dtype=np.float64)
    face_max_e = np.zeros(F, dtype=np.float64)
    np.minimum.at(face_min_e, occ_face, occ_len)
    np.maximum.at(face_max_e, occ_face, occ_len)
    with np.errstate(divide="ignore", invalid="ignore"):
        face_aspect = np.where(face_min_e > 0, face_max_e / face_min_e, np.inf)

    # --- Edge classification ------------------------------------------------
    open_edge = edge_counts == 1
    nonmanifold_edge = edge_counts > 2
    manifold_edge = edge_counts == 2

    dihedral_deg = np.zeros(U, dtype=np.float64)
    has_dihedral = np.zeros(U, dtype=bool)
    # Span across the shared edge: distance between the two incident face centroids.
    m_span = np.zeros(U, dtype=np.float64)

    # Occurrence ordering gives the incident faces of each unique edge.
    order = np.argsort(occ_edge, kind="stable")
    cum = np.zeros(U + 1, dtype=np.int64)
    np.cumsum(edge_counts, out=cum[1:])
    m_ids = np.nonzero(manifold_edge)[0]
    if m_ids.size:
        o0 = cum[m_ids]
        o1 = o0 + 1
        # Check that the contiguous run truly has 2 entries (it does by construction).
        f1 = occ_face[order[o0]]
        f2 = occ_face[order[o1]]
        d = np.einsum("ij,ij->i", normals[f1], normals[f2])
        d = np.clip(d, -1.0, 1.0)
        ang = np.degrees(np.arccos(d))
        dihedral_deg[m_ids] = ang
        has_dihedral[m_ids] = True
        m_span[m_ids] = np.linalg.norm(face_centroid[f1] - face_centroid[f2], axis=1)
    else:
        f1 = np.zeros(0, dtype=np.int64)
        f2 = np.zeros(0, dtype=np.int64)

    return {
        "nv": nv, "F": F, "sizes": sizes, "starts": starts, "idx": idx,
        "verts": verts, "face_of_corner": face_of_corner,
        "v_a": v_a, "v_b": v_b, "occ_edge": occ_edge, "occ_len": occ_len,
        "U": U, "e_a": e_a, "e_b": e_b, "edge_len": edge_len,
        "edge_counts": edge_counts, "open_edge": open_edge,
        "nonmanifold_edge": nonmanifold_edge, "manifold_edge": manifold_edge,
        "dihedral_deg": dihedral_deg, "has_dihedral": has_dihedral,
        "m_span": m_span, "m_ids": m_ids, "m_f1": f1, "m_f2": f2,
        "face_area": face_area, "normals": normals,
        "degenerate_normal": degenerate_normal,
        "face_h": face_h, "face_aspect": face_aspect,
        "face_min_edge": face_min_e, "face_max_edge": face_max_e,
    }


def _face_radius(core, smooth_edge_mask):
    """Per-face median curvature radius from smooth manifold edges."""
    F = core["F"]
    U = core["U"]
    dihedral_deg = core["dihedral_deg"]
    m_span = core["m_span"]
    ang = np.radians(dihedral_deg)
    valid = smooth_edge_mask & (ang > 1e-7) & (m_span > 0)

    # Each smooth manifold edge contributes its R to both incident faces.
    pairs_f = []
    pairs_r = []
    for e, fa, fb in zip(core["m_ids"], core["m_f1"], core["m_f2"]):
        if valid[e]:
            r = float(m_span[e] / ang[e])
            pairs_f.append(fa); pairs_r.append(r)
            pairs_f.append(fb); pairs_r.append(r)
    face_R = np.full(F, np.nan, dtype=np.float64)
    if pairs_f:
        pf = np.asarray(pairs_f, dtype=np.int64)
        pr = np.asarray(pairs_r, dtype=np.float64)
        order = np.argsort(pf, kind="stable")
        pf_s = pf[order]
        pr_s = pr[order]
        # contiguous groups
        uniq, starts = np.unique(pf_s, return_index=True)
        ends = np.append(starts[1:], pf_s.size)
        for v, s, e in zip(uniq, starts, ends):
            face_R[v] = np.median(pr_s[s:e])
    return face_R


def _feature_chains(core, mask):
    """Connected components of a subset of unique edges (by shared vertices)."""
    U = core["U"]
    nv = core["nv"]
    ids = np.nonzero(mask)[0]
    if ids.size == 0:
        return {"kind": None, "count": 0, "quads_p50": None, "quads_max": None,
                "quads_min": None, "length_p50": None, "length_max": None,
                "length_total": 0.0}
    parent = np.arange(nv, dtype=np.int64)

    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    for e in ids:
        a = find(int(core["e_a"][e]))
        b = find(int(core["e_b"][e]))
        if a != b:
            if a < b:
                parent[b] = a
            else:
                parent[a] = b
    roots = np.array([find(int(core["e_a"][e])) for e in ids], dtype=np.int64)
    lengths = core["edge_len"][ids]
    uniq_roots = np.unique(roots)
    chain_quads = []
    chain_lens = []
    for r in uniq_roots:
        sel = roots == r
        chain_quads.append(float(sel.sum()))
        chain_lens.append(float(lengths[sel].sum()))
    cq = np.asarray(chain_quads, dtype=np.float64)
    cl = np.asarray(chain_lens, dtype=np.float64)
    return {
        "kind": "feature",
        "count": int(cq.size),
        "quads_min": float(np.min(cq)),
        "quads_p50": float(np.median(cq)),
        "quads_max": float(np.max(cq)),
        "length_p50": float(np.median(cl)),
        "length_max": float(np.max(cl)),
        "length_total": float(np.sum(cl)),
    }


def analyze(mesh, crease_deg=40.0, curvature_deg=10.0, boundary_rings=1,
            junction_valence=4, use_junction=True, curv_angle_deg=10.0,
            under_ratio=1.5, over_ratio=0.5, aspect_under=4.0,
            planar_target_quads=0, quiet=False):
    t0 = time.perf_counter()
    core = _mesh_core(mesh)
    F = core["F"]
    U = core["U"]
    nv = core["nv"]
    verts = core["verts"]
    sizes = core["sizes"]
    surf_area = core["face_area"]
    face_h = core["face_h"]

    dihedral_deg = core["dihedral_deg"]
    has_dihedral = core["has_dihedral"]

    crease_edge = (core["manifold_edge"] & has_dihedral & (dihedral_deg >= crease_deg)) | core["nonmanifold_edge"]
    curvature_edge = (core["manifold_edge"] & has_dihedral &
                      (dihedral_deg >= curvature_deg) & (dihedral_deg < crease_deg))
    smooth_edge = core["manifold_edge"] & has_dihedral & (dihedral_deg > 0) & (dihedral_deg < crease_deg)

    # --- Vertices -----------------------------------------------------------
    # Unique (vertex, face) incidences via key = face*nv + vertex.
    vf_key = core["face_of_corner"] * np.int64(max(nv, 1)) + core["idx"]
    vf_uniq = np.unique(vf_key)
    vf_face = vf_uniq // np.int64(max(nv, 1))
    vf_vert = vf_uniq % np.int64(max(nv, 1))
    # vf_uniq already deduplicates (vertex, face) pairs; count faces per vertex.
    vertex_face_count = np.bincount(vf_vert, minlength=nv).astype(np.int64)

    boundary_vertex = np.zeros(nv, dtype=bool)
    open_ids = np.nonzero(core["open_edge"])[0]
    if open_ids.size:
        boundary_vertex[core["e_a"][open_ids]] = True
        boundary_vertex[core["e_b"][open_ids]] = True

    # Vertex crease incidence for junction detection.
    cj_edge = crease_edge  # sharp + nonmanifold
    cj_ids = np.nonzero(cj_edge)[0]
    vertex_cj_inc = np.zeros(nv, dtype=np.int64)
    if cj_ids.size:
        ea = core["e_a"][cj_ids]
        eb = core["e_b"][cj_ids]
        vertex_cj_inc += np.bincount(ea, minlength=nv)
        vertex_cj_inc += np.bincount(eb, minlength=nv)
    junction_vertex = (~boundary_vertex) & (vertex_cj_inc >= 3)
    if use_junction:
        junction_vertex |= (~boundary_vertex) & (vertex_face_count != junction_valence)
    junction_vertex &= ~boundary_vertex

    # --- Face labels (exclusive partition) ----------------------------------
    labels = np.zeros(F, dtype=np.int64)  # 0 planar_core

    # 1) open boundary band with ring expansion across manifold edges.
    face_open = np.zeros(F, dtype=bool)
    open_occ = core["open_edge"][core["occ_edge"]]
    face_open[core["face_of_corner"][open_occ]] = True
    # ring expansion to boundary_rings total rings
    f1 = core["m_f1"]
    f2 = core["m_f2"]
    for _ in range(max(0, int(boundary_rings) - 1)):
        new = face_open.copy()
        if f1.size:
            new[f2[face_open[f1]]] = True
            new[f1[face_open[f2]]] = True
        if np.array_equal(new, face_open):
            break
        face_open = new

    # 2) crease/junction band.
    face_crease = np.zeros(F, dtype=bool)
    cj_occ = cj_edge[core["occ_edge"]]
    face_crease[core["face_of_corner"][cj_occ]] = True
    if use_junction:
        junc_face = junction_vertex[vf_vert]
        if junc_face.any():
            face_crease[vf_face[junc_face]] = True

    # 3) curvature faces.
    face_curv = np.zeros(F, dtype=bool)
    curv_occ = curvature_edge[core["occ_edge"]]
    face_curv[core["face_of_corner"][curv_occ]] = True

    face_crease &= ~face_open
    face_curv &= ~(face_open | face_crease)
    labels[face_open] = REGION_LABEL["open_boundary"]
    labels[face_crease] = REGION_LABEL["crease_junction"]
    labels[face_curv] = REGION_LABEL["curvature"]
    # remaining are 0 planar_core

    # --- Global geometry ----------------------------------------------------
    bmin = verts.min(axis=0)
    bmax = verts.max(axis=0)
    bbox_diag = float(np.linalg.norm(bmax - bmin)) if nv else 0.0
    total_area = float(np.sum(surf_area))
    edge_len = core["edge_len"]
    face_R = _face_radius(core, smooth_edge)
    face_R_valid = np.isfinite(face_R) & (face_R > 0)

    # Feature chains (crease/nonmanifold edges, open boundary edges).
    crease_chains = _feature_chains(core, cj_edge)
    crease_chains["kind"] = "crease"
    boundary_chains = _feature_chains(core, core["open_edge"])
    boundary_chains["kind"] = "boundary"

    # --- Sampling diagnosis (per face) --------------------------------------
    # status codes: 0 ok, 1 under, 2 over, 3 not_applicable
    status = np.full(F, 3, dtype=np.int64)
    curv_faces = (labels == REGION_LABEL["curvature"]) & face_R_valid & (face_h > 0)
    if curv_faces.any():
        theta = np.degrees(face_h[curv_faces] / face_R[curv_faces])
        ratio = theta / float(curv_angle_deg)
        st = np.zeros(theta.size, dtype=np.int64)
        st[ratio > under_ratio] = 1
        st[(ratio < over_ratio) & (st == 0)] = 2
        status[curv_faces] = st

    handled = curv_faces.copy()
    # Aspect-ratio fallback for remaining non-curvature faces (and curvature faces without R).
    aspect_bad = (core["face_aspect"] > aspect_under) & (~handled)
    status[aspect_bad] = 1
    handled |= aspect_bad
    # Optional planar target density.
    if planar_target_quads and planar_target_quads > 0 and bbox_diag > 0:
        h_target = bbox_diag / float(planar_target_quads)
        rest = ~handled & (face_h > 0) & np.isfinite(face_h)
        ratio = face_h[rest] / h_target
        st = np.zeros(int(rest.sum()), dtype=np.int64)
        st[ratio > under_ratio] = 1
        st[(ratio < over_ratio) & (st == 0)] = 2
        idx_rest = np.nonzero(rest)[0]
        status[idx_rest] = st
        handled |= rest

    def _sampling_summary(mask):
        n = int(mask.sum())
        sub = status[mask]
        under = int((sub == 1).sum())
        over = int((sub == 2).sum())
        ok = int((sub == 0).sum())
        na = int((sub == 3).sum())
        diagnosable = under + over + ok
        if n == 0 or diagnosable == 0:
            verdict = "not_applicable"
        elif under > 0 and over > 0:
            verdict = "mixed"
        elif under > 0:
            verdict = "under_sampled"
        elif over > 0:
            verdict = "over_sampled"
        else:
            verdict = "balanced"
        return {
            "faces": n,
            "under_sampled_faces": under,
            "over_sampled_faces": over,
            "ok_faces": ok,
            "not_applicable_faces": na,
            "under_sampled_ratio": _ratio(under, n),
            "over_sampled_ratio": _ratio(over, n),
            "diagnosable_faces": diagnosable,
            "verdict": verdict,
        }

    # --- Region reports -----------------------------------------------------
    occ_edge = core["occ_edge"]
    occ_face = core["face_of_corner"]
    regions_out = {}
    for rname in REGIONS:
        rid = REGION_LABEL[rname]
        fmask = labels == rid
        nf = int(fmask.sum())
        f_idx = np.nonzero(fmask)[0]
        if nf == 0:
            regions_out[rname] = {
                "face_count": 0, "face_ratio": 0.0, "face_ratio_pct": 0.0,
                "area_total": 0.0, "area_ratio": 0.0,
                "face_areas": _stats([]), "edge_lengths": _stats([]),
                "aspect_ratio": _stats([]),
                "curvature_radius": _stats([]),
                "effective_resolution": {
                    "quad_edge_len_p50": None,
                    "quads_per_bbox_diagonal": None,
                    "quads_per_curvature_radius_p50": None,
                    "curvature_angle_deg_per_quad_p50": None,
                    "feature_chains": None,
                },
                "sampling": _sampling_summary(fmask),
            }
            continue

        # Unique mesh edges incident to this region's faces.
        occ_in_region = fmask[occ_face]
        e_region = np.unique(occ_edge[occ_in_region])
        e_lens = edge_len[e_region]
        areas = surf_area[f_idx]
        h_r = face_h[f_idx]
        R_r = face_R[f_idx]
        rv = np.isfinite(R_r) & (R_r > 0) & (h_r > 0)
        if rv.any():
            quads_per_r = R_r[rv] / h_r[rv]
            theta_r = np.degrees(h_r[rv] / R_r[rv])
        else:
            quads_per_r = np.zeros(0)
            theta_r = np.zeros(0)
        e_p50 = _safe_median(e_lens)
        feature = None
        if rname == "crease_junction":
            feature = crease_chains
        elif rname == "open_boundary":
            feature = boundary_chains
        regions_out[rname] = {
            "face_count": nf,
            "face_ratio": _ratio(nf, F),
            "face_ratio_pct": _ratio(100.0 * nf, F),
            "area_total": float(np.sum(areas)),
            "area_ratio": _ratio(float(np.sum(areas)), total_area),
            "face_areas": _stats(areas),
            "edge_lengths": _stats(e_lens),
            "aspect_ratio": _stats(core["face_aspect"][f_idx]),
            "curvature_radius": _stats(R_r),
            "effective_resolution": {
                "quad_edge_len_p50": e_p50,
                "quads_per_bbox_diagonal": _ratio(bbox_diag, e_p50),
                "quads_per_curvature_radius_p50": _safe_median(quads_per_r),
                "curvature_angle_deg_per_quad_p50": _safe_median(theta_r),
                "feature_chains": feature,
            },
            "sampling": _sampling_summary(fmask),
        }

    face_size_hist = {}
    for s, c in zip(*np.unique(sizes, return_counts=True)):
        face_size_hist[str(int(s))] = int(c)

    result = {
        "tool": "face_budget",
        "version": TOOL_VERSION,
        "input": {
            "path": os.path.abspath(mesh.path),
            "bytes": int(mesh.bytes),
            "vertices": int(nv),
            "faces": int(F),
            "quads": int((sizes == 4).sum()),
            "non_quads": int((sizes != 4).sum()),
            "face_size_histogram": face_size_hist,
        },
        "parameters": {
            "crease_deg": float(crease_deg),
            "curvature_deg": float(curvature_deg),
            "boundary_rings": int(boundary_rings),
            "junction_valence": int(junction_valence),
            "use_junction": bool(use_junction),
            "curv_angle_deg": float(curv_angle_deg),
            "under_ratio": float(under_ratio),
            "over_ratio": float(over_ratio),
            "aspect_under": float(aspect_under),
            "planar_target_quads": int(planar_target_quads),
        },
        "global": {
            "bbox_min": [float(x) for x in bmin],
            "bbox_max": [float(x) for x in bmax],
            "bbox_diag": bbox_diag,
            "total_area": total_area,
            "edge_count": int(U),
            "edge_lengths": _stats(edge_len),
            "face_areas": _stats(surf_area),
            "topology": {
                "open_boundary_edges": int(core["open_edge"].sum()),
                "nonmanifold_edges": int(core["nonmanifold_edge"].sum()),
                "manifold_edges": int(core["manifold_edge"].sum()),
                "crease_edges": int((core["manifold_edge"] & has_dihedral &
                                     (dihedral_deg >= crease_deg)).sum()),
                "crease_or_nonmanifold_edges": int(cj_edge.sum()),
                "curvature_edges": int(curvature_edge.sum()),
                "junction_vertices": int(junction_vertex.sum()),
                "open_boundary_vertices": int(boundary_vertex.sum()),
                "degenerate_normal_faces": int(core["degenerate_normal"].sum()),
            },
            "regions": {
                "face_counts": {r: regions_out[r]["face_count"] for r in REGIONS},
                "face_ratios": {r: regions_out[r]["face_ratio"] for r in REGIONS},
                "area_totals": {r: regions_out[r]["area_total"] for r in REGIONS},
                "area_ratios": {r: regions_out[r]["area_ratio"] for r in REGIONS},
            },
            "effective_resolution": {
                "quads_per_bbox_diagonal": _ratio(bbox_diag, _safe_median(edge_len)),
                "quad_edge_len_p50": _safe_median(edge_len),
                "quads_per_curvature_radius_p50": _safe_median(
                    face_R[face_R_valid] / face_h[face_R_valid]
                    if face_R_valid.any() else np.zeros(0)),
                "curvature_angle_deg_per_quad_p50": _safe_median(
                    np.degrees(face_h[face_R_valid] / face_R[face_R_valid])
                    if face_R_valid.any() else np.zeros(0)),
                "crease_feature_chains": crease_chains,
                "boundary_feature_chains": boundary_chains,
            },
            "sampling": _sampling_summary(np.ones(F, dtype=bool)),
        },
        "regions": regions_out,
        "limits": LIMITS,
    }
    result["metrics_seconds"] = float(time.perf_counter() - t0)
    if not quiet:
        sys.stderr.write("face_budget: %d faces, regions=%s in %.3fs\n" % (
            F, json.dumps(result["global"]["regions"]["face_counts"]), result["metrics_seconds"]))
    return result


def build_parser():
    ap = argparse.ArgumentParser(
        prog="face_budget.py",
        description="四边网格面预算分配与有效分辨率标尺（numpy-only，输出 JSON）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="划分优先级: open_boundary > crease_junction > curvature > planar_core\n"
               "示例: python tools/metrics/face_budget.py mesh.obj --crease-deg 40 --curvature-deg 10 --json out.json")
    ap.add_argument("mesh", help="输入四边网格 OBJ 路径")
    ap.add_argument("--json", metavar="PATH", help="输出 JSON 文件路径（默认打印到 stdout）")
    ap.add_argument("--crease-deg", type=float, default=40.0,
                    help="折痕二面角阈值（度，>= 判为折痕），默认 40")
    ap.add_argument("--curvature-deg", type=float, default=10.0,
                    help="曲率二面角阈值（度，>= 且 < crease-deg 判为曲率），默认 10")
    ap.add_argument("--boundary-rings", type=int, default=1,
                    help="开放边界带扩环数（1 = 仅接触开放边界的面），默认 1")
    ap.add_argument("--junction-valence", type=int, default=4,
                    help="内部规则顶点 valence（不等于该值的内部顶点判为 junction），默认 4")
    ap.add_argument("--no-junction", action="store_true",
                    help="关闭 valence junction 检测（仍检测 >=3 条折痕边汇聚的 junction）")
    ap.add_argument("--curv-angle-deg", type=float, default=10.0,
                    help="曲率区每个 quad 的目标圆心角（度），默认 10")
    ap.add_argument("--under-ratio", type=float, default=1.5,
                    help="欠采样判定：实际/目标边长约 > 该倍数，默认 1.5")
    ap.add_argument("--over-ratio", type=float, default=0.5,
                    help="过采样判定：实际/目标边长约 < 该倍数，默认 0.5")
    ap.add_argument("--aspect-under", type=float, default=4.0,
                    help="非曲率面的长宽比欠采样阈值，默认 4.0")
    ap.add_argument("--planar-target-quads", type=int, default=0,
                    help="可选的平面核心目标密度（沿 bbox 对角线 quad 数；0=关闭），默认 0")
    ap.add_argument("--quiet", action="store_true", help="不输出 stderr 进度行")
    return ap


def _validate_args(ap, args):
    if args.crease_deg <= 0 or args.crease_deg > 180:
        ap.error("--crease-deg must be in (0, 180]")
    if args.curvature_deg <= 0 or args.curvature_deg > args.crease_deg:
        ap.error("--curvature-deg must be in (0, --crease-deg]")
    if args.boundary_rings < 1:
        ap.error("--boundary-rings must be >= 1")
    if args.junction_valence < 1:
        ap.error("--junction-valence must be >= 1")
    if args.curv_angle_deg <= 0 or args.curv_angle_deg >= 180:
        ap.error("--curv-angle-deg must be in (0, 180)")
    if args.under_ratio <= 0 or args.over_ratio <= 0:
        ap.error("--under-ratio and --over-ratio must be > 0")
    if args.over_ratio >= args.under_ratio:
        ap.error("--over-ratio must be < --under-ratio")
    if args.aspect_under <= 1.0:
        ap.error("--aspect-under must be > 1")
    if args.planar_target_quads < 0:
        ap.error("--planar-target-quads must be >= 0")


def main(argv=None):
    ap = build_parser()
    args = ap.parse_args(argv)
    _validate_args(ap, args)
    if not os.path.isfile(args.mesh):
        ap.error("input OBJ not found: %s" % args.mesh)
    try:
        mesh = mm.load_obj(args.mesh, quiet=args.quiet)
    except Exception as exc:  # noqa: BLE001
        ap.error("failed to read OBJ: %s" % exc)
    try:
        report = analyze(
            mesh,
            crease_deg=args.crease_deg,
            curvature_deg=args.curvature_deg,
            boundary_rings=args.boundary_rings,
            junction_valence=args.junction_valence,
            use_junction=not args.no_junction,
            curv_angle_deg=args.curv_angle_deg,
            under_ratio=args.under_ratio,
            over_ratio=args.over_ratio,
            aspect_under=args.aspect_under,
            planar_target_quads=args.planar_target_quads,
            quiet=args.quiet,
        )
    except Exception as exc:  # noqa: BLE001
        ap.error("analysis failed: %s" % exc)
    text = json.dumps(report, indent=2, sort_keys=True, ensure_ascii=False,
                      allow_nan=False)
    if args.json:
        out_dir = os.path.dirname(os.path.abspath(args.json))
        if out_dir and not os.path.isdir(out_dir):
            os.makedirs(out_dir, exist_ok=True)
        with open(args.json, "w", encoding="utf-8") as fh:
            fh.write(text)
            fh.write("\n")
        if not args.quiet:
            sys.stderr.write("face_budget: wrote %s\n" % args.json)
    else:
        sys.stdout.write(text + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
