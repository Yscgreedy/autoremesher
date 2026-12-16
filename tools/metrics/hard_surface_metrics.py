#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""hard_surface_metrics — 硬表面任务标尺 (#235)（只读，numpy + 标准库）。

面向硬表面重拓扑输出的一体化只读量尺：
  * 平面度：平面块（解析 plane/crease/corner 或参考 OBJ 的平面连通块）的输出顶点
    到最佳拟合平面的峰谷（peak-to-valley）与尺寸比，给出逐块与汇总 p50/p95/max；
  * 法线波动与高光波纹代理：面/顶点法线相对最佳拟合平面法线或解析圆柱径向法线的
    角偏差（度），以及高度场图拉普拉斯无量纲代理（平面/圆柱/折痕翼面）；
  * 折痕贴合：输入折痕折线 -> 输出锐边的双向距离（E->P 与 P->E）p50/p95/max，
    同时给出原单位与 bbox 对角线百分比；
  * 折痕带：每条输出锐边两侧相邻面带的宽度与两侧对称性（min/max，1 为对称）；
  * deg3+ junction：源顶点处 >=3 条折痕边汇聚时的 QEF 角点误差：
    由汇聚特征平面构造 QEF，解出 x_qef，并比较最近输出顶点 v_out 的
    corner_error = |v_out - x_qef| 与 qef_residual = sqrt(sum_i (n_i . v_out - d_i)^2)。

模式:
  evaluate --mesh OUT.obj --primitive plane|cylinder|crease|corner [...]
  evaluate --mesh OUT.obj --reference REF.obj [...]
  fixture  --primitive plane|cylinder|crease|corner --write-obj FIXTURE.obj [...]

不依赖任何未合入 PR 的 downstream 工具；只 import numpy 与标准库。
所有长度为网格单位；百分比口径 pct_diag = 100 * value / bbox_diagonal(evaluated mesh)。
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

import numpy as np

TOOL_NAME = "hard_surface_metrics"
SCHEMA_VERSION = "1.0"
PRIMITIVES = ("plane", "cylinder", "crease", "corner")

# Keep this opt-in diagnostic bounded independently of the legacy report.
MAX_ARCLENGTH_DISTANCE_PAIRS = 16_000_000
MAX_ARCLENGTH_SAMPLES = 250_000

DEFAULT_PARAMS = {
    "weld": "exact",
    "reference_crease_deg": 40.0,
    "crease_edge_deg": 40.0,
    "planar_normal_deg": 5.0,
    "cluster_mode": "plane",
    "min_block_faces": 2,
    "min_block_area_frac": 0.0,
    "junction_normal_deg": 5.0,
    "samples_per_segment": 8,
    "radius": 1.0,
    "axis": "z",
    "center": [0.0, 0.0, 0.0],
    "max_items": 100,
    "resolution": 16,
    "size": 1.0,
    "height": 2.0,
    "fold_deg": 60.0,
    "ripple": 0.0,
    "ripple_cycles": 2,
    "bend": 0.0,
    "crease_offset": 0.0,
    "junction_offset": 0.0,
}

DEFINITIONS = {
    "planarity_block": "A planar block is a set of output vertices assigned to one source planar block. Source blocks come from analytic primitives (plane: one; crease: two wing planes; corner: three coordinate planes) or from --reference clustering. Best-fit plane is PCA (SVD smallest singular vector) of the block output vertices; signed residual d = (p - centroid) . n.",
    "planarity_peak_to_valley": "p2v = max(d) - min(d) over block output vertices. size = sqrt(convex-hull area of the block output vertices projected onto the best-fit plane); fallback sqrt(2D bbox area) if hull area is zero. ratio_p2v = p2v / size. Summary ratio_p2v reports p50/p95/max over blocks; area_weighted_ratio_p2v weights block ratio_p2v by projected convex-hull area.",
    "reference_planar_clusters": "Reference faces are clustered over shared manifold edges. cluster-mode=plane: BFS adds a neighbor only if its face normal is within planar_normal_deg of the seed face normal. cluster-mode=loose: BFS adds a neighbor if the adjacent face-normal angle is within planar_normal_deg (angles accumulate along curved regions). Output vertices and face centroids are assigned to the block of the nearest reference triangle (point-to-triangle distance); vertices/faces whose nearest reference face is not in a kept block are excluded. Blocks with fewer than min_block_faces faces or area fraction below min_block_area_frac are skipped.",
    "planar_normal_deviation": "For each planar block, face normal deviation is angle between an assigned output face normal and the block best-fit plane normal (sign-aligned globally to the block orientation); vertex normal deviation is the same for block-local area-weighted vertex normals built only from the block output faces. Values in degrees.",
    "cylinder_normal_deviation": "Analytic cylinder radial normal at a point p is the component of (p - center) perpendicular to the cylinder axis, normalized. Face and vertex normal deviations are angles (degrees) between output face/vertex normals and the radial normal at the face centroid / vertex; the radial normal is sign-aligned globally with the mesh orientation.",
    "specular_ripple_proxy": "Dimensionless local curvature proxy of the out-of-ideal-surface height field h over mesh graph neighbors. Planar blocks: h = signed distance to the block best-fit plane. Cylinder: h = radial distance - radius. For each vertex i with block-local neighbors N(i): L_i = |mean_{j in N(i)} h_j - h_i| / mean_{j in N(i)} |p_i - p_j|. Constant offsets and tilts of a plane cancel; ideal planar/cylinder meshes give 0. Higher values mean stronger short-wavelength normal variation (specular ripple).",
    "source_crease": "Source crease segments are manifold edges of the reference mesh whose angle between adjacent face normals is >= reference_crease_deg (degrees), or the exact analytic crease lines: the x-axis segment for crease (spanning evaluated-mesh x extent), or the three positive coordinate-axis segments from the origin for corner.",
    "output_sharp_edge": "Output sharp edges are manifold edges of the evaluated mesh (exactly two incident faces) whose angle between adjacent face normals is >= crease_edge_deg (degrees). Boundary and non-manifold edges are excluded.",
    "crease_E_to_P": "E->P: for each output sharp edge, the distance is the minimum 3D segment-to-segment distance between that output edge and any source crease segment. Reported as stats (count/min/p50/p95/max/mean) over output sharp edges, raw units and pct_diag.",
    "crease_P_to_E": (
        "P->E: every source crease segment is sampled at samples_per_segment evenly spaced parameters in [0,1] "
        "(endpoints included); for each sample point the distance is the minimum 3D point-to-segment distance "
        "to any output sharp edge. Reported over all sample points with equal weight per point, hence equal "
        "weight per segment, in raw units and pct_diag."
    ),
    "crease_band_width": "For each output sharp edge and each of its two incident faces, the side width is the mean perpendicular distance from the face vertices not on the sharp edge to the infinite supporting line of that sharp edge. width stats aggregate both sides of all output sharp edges; side_width_ratio = min(w1, w2) / max(w1, w2) in [0,1] for each sharp edge (1 means symmetric band widths).",
    "junction_qef": "Source junctions are reference vertices incident to >=3 source crease edges (degree >=3). Incident feature planes are the unique reference face normals incident to the vertex (deduplicated when plane angle <= junction_normal_deg; analytic corner uses planes x=0, y=0, z=0 with normals +x,+y,+z through the origin). With unit plane normals n_i and d_i = n_i . p_source, QEF(x) = sum_i (n_i . x - d_i)^2. x_qef = argmin_x QEF(x) by linear least squares (unit weights). v_out is the evaluated-mesh vertex nearest Euclidean to x_qef. corner_error = |v_out - x_qef|. qef_residual = sqrt(QEF(v_out)). qef_min_residual = sqrt(QEF(x_qef)). Reported over all source junctions, raw units and pct_diag.",
    "units": "All distances are in evaluated mesh units. pct_diag = 100 * distance / bbox_diagonal(evaluated mesh). Angles are in degrees. Weld mode is applied to both evaluated and reference OBJ before topology is built (default exact).",
}


class HSMError(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = str(code)
        self.message = str(message)


def _finite(value):
    try:
        v = float(value)
    except (TypeError, ValueError):
        return False
    return math.isfinite(v)


def stats(values):
    a = np.asarray(values, dtype=np.float64).ravel()
    a = a[np.isfinite(a)]
    if a.size == 0:
        return {"count": 0, "min": None, "p50": None, "p95": None, "max": None, "mean": None}
    return {
        "count": int(a.size),
        "min": float(np.min(a)),
        "p50": float(np.percentile(a, 50)),
        "p95": float(np.percentile(a, 95)),
        "max": float(np.max(a)),
        "mean": float(np.mean(a)),
    }


def _pct_stats(values, diag):
    a = np.asarray(values, dtype=np.float64).ravel()
    if diag is None or diag <= 0:
        return {"count": 0, "min": None, "p50": None, "p95": None, "max": None, "mean": None}
    return stats(a * (100.0 / float(diag)))


def _safe_ratio(a, b):
    if a is None or b is None:
        return None
    a = float(a)
    b = float(b)
    if not (math.isfinite(a) and math.isfinite(b)) or b <= 0:
        return None
    return float(a / b)


def _clean_float_list(values):
    out = []
    for v in values:
        if v is None:
            out.append(None)
        else:
            fv = float(v)
            out.append(fv if math.isfinite(fv) else None)
    return out


def _weld_mesh(verts, faces, weld):
    nv = int(verts.shape[0])
    if weld == "none":
        new_verts = verts
        inverse = np.arange(nv, dtype=np.int64)
    elif weld == "exact":
        uniq, first_idx, inverse = np.unique(verts, axis=0, return_index=True, return_inverse=True)
        new_verts = uniq
    elif weld == "1e-6":
        q = np.round(verts / 1e-6).astype(np.int64)
        uniq_q, first_idx, inverse = np.unique(q, axis=0, return_index=True, return_inverse=True)
        new_verts = verts[first_idx]
    else:
        raise HSMError("invalid_param", "unknown weld mode: %s" % weld)
    new_faces = []
    dropped = 0
    for f in faces:
        arr = inverse[np.asarray(f, dtype=np.int64)]
        if arr.size < 3 or len(set(int(x) for x in arr)) != int(arr.size):
            dropped += 1
            continue
        new_faces.append([int(x) for x in arr])
    if not new_faces:
        raise HSMError("no_faces", "all faces are degenerate after welding")
    return np.asarray(new_verts, dtype=np.float64), new_faces, dropped


def load_obj(path, weld="exact"):
    if not path:
        raise HSMError("missing_input", "mesh path is empty")
    try:
        fh = open(path, "r", encoding="utf-8", errors="replace")
    except OSError as exc:
        raise HSMError("missing_input", "cannot open mesh %s: %s" % (path, exc))
    verts = []
    raw_faces = []
    try:
        with fh:
            for lineno, line in enumerate(fh, 1):
                s = line.split("#", 1)[0].strip()
                if not s:
                    continue
                parts = s.split()
                tag = parts[0]
                if tag == "v":
                    if len(parts) < 4:
                        raise HSMError("invalid_obj", "line %d: vertex needs 3 coordinates" % lineno)
                    try:
                        x, y, z = float(parts[1]), float(parts[2]), float(parts[3])
                    except ValueError:
                        raise HSMError("invalid_obj", "line %d: non-numeric vertex coordinate" % lineno)
                    if not (math.isfinite(x) and math.isfinite(y) and math.isfinite(z)):
                        raise HSMError("invalid_obj", "line %d: non-finite vertex coordinate" % lineno)
                    verts.append((x, y, z))
                elif tag == "f":
                    if len(parts) < 4:
                        raise HSMError("invalid_obj", "line %d: face needs at least 3 vertices" % lineno)
                    face = []
                    for tok in parts[1:]:
                        vtok = tok.split("/")[0]
                        if vtok == "":
                            raise HSMError("invalid_obj", "line %d: empty face vertex token" % lineno)
                        try:
                            vi = int(vtok)
                        except ValueError:
                            raise HSMError("invalid_obj", "line %d: non-integer face index %s" % (lineno, tok))
                        if vi == 0:
                            raise HSMError("invalid_obj", "line %d: face index 0 is invalid" % lineno)
                        if vi < 0:
                            idx = len(verts) + vi
                            if idx < 0:
                                raise HSMError("invalid_obj", "line %d: negative face index out of range" % lineno)
                        else:
                            idx = vi - 1
                        face.append(int(idx))
                    raw_faces.append(face)
                else:
                    continue
    except HSMError:
        raise
    except OSError as exc:
        raise HSMError("missing_input", "cannot read mesh %s: %s" % (path, exc))
    if not verts:
        raise HSMError("invalid_obj", "OBJ has no vertices")
    if not raw_faces:
        raise HSMError("invalid_obj", "OBJ has no faces")
    arr = np.asarray(verts, dtype=np.float64)
    if not np.all(np.isfinite(arr)):
        raise HSMError("invalid_obj", "OBJ has non-finite vertex coordinates")
    nv = int(arr.shape[0])
    for face in raw_faces:
        for idx in face:
            if idx < 0 or idx >= nv:
                raise HSMError("invalid_obj", "face vertex index out of range: %d" % (idx + 1))
    new_verts, new_faces, dropped = _weld_mesh(arr, raw_faces, weld)
    core = MeshCore(new_verts, new_faces)
    return core, dropped


class MeshCore(object):
    def __init__(self, verts, faces):
        self.verts = np.asarray(verts, dtype=np.float64)
        if self.verts.ndim != 2 or self.verts.shape[1] != 3:
            raise HSMError("invalid_mesh", "vertices must be an N x 3 array")
        self.nv = int(self.verts.shape[0])
        clean = []
        for f in faces:
            arr = np.asarray(f, dtype=np.int64).ravel()
            if arr.size >= 3:
                clean.append(arr)
        if not clean:
            raise HSMError("no_faces", "mesh has no faces with at least 3 vertices")
        self.faces = clean
        self.nf = len(clean)
        self.sizes = np.array([len(f) for f in clean], dtype=np.int64)
        self.starts = np.zeros(self.nf, dtype=np.int64)
        if self.nf > 1:
            self.starts[1:] = np.cumsum(self.sizes)[:-1]
        self.idx = np.concatenate(clean).astype(np.int64)
        self.face_of_corner = np.repeat(np.arange(self.nf, dtype=np.int64), self.sizes)
        tri_idx = []
        tri_face = []
        for fi, f in enumerate(clean):
            for k in range(1, len(f) - 1):
                tri_idx.append((int(f[0]), int(f[k]), int(f[k + 1])))
                tri_face.append(fi)
        if tri_idx:
            self.tris = np.array(tri_idx, dtype=np.int64)
            self.tri_face = np.array(tri_face, dtype=np.int64)
            p0 = self.verts[self.tris[:, 0]]
            p1 = self.verts[self.tris[:, 1]]
            p2 = self.verts[self.tris[:, 2]]
            cross = np.cross(p1 - p0, p2 - p0)
            tri_area = 0.5 * np.linalg.norm(cross, axis=1)
            nsum = np.zeros((self.nf, 3), dtype=np.float64)
            np.add.at(nsum, self.tri_face, cross)
            area = np.zeros(self.nf, dtype=np.float64)
            np.add.at(area, self.tri_face, tri_area)
        else:
            self.tris = np.zeros((0, 3), dtype=np.int64)
            self.tri_face = np.zeros(0, dtype=np.int64)
            nsum = np.zeros((self.nf, 3), dtype=np.float64)
            area = np.zeros(self.nf, dtype=np.float64)
        nlen = np.linalg.norm(nsum, axis=1)
        self.face_normals = np.zeros((self.nf, 3), dtype=np.float64)
        ok = nlen > 0
        self.face_normals[ok] = nsum[ok] / nlen[ok, None]
        self.face_area = area
        self.face_normal_valid = ok
        self.face_centroids = np.zeros((self.nf, 3), dtype=np.float64)
        np.add.at(self.face_centroids, self.face_of_corner, self.verts[self.idx])
        self.face_centroids /= self.sizes[:, None].astype(np.float64)
        vn = np.zeros((self.nv, 3), dtype=np.float64)
        w = self.face_normals[self.face_of_corner] * self.face_area[self.face_of_corner, None]
        np.add.at(vn, self.idx, w)
        vl = np.linalg.norm(vn, axis=1)
        self.vertex_normals = np.zeros((self.nv, 3), dtype=np.float64)
        vok = vl > 0
        self.vertex_normals[vok] = vn[vok] / vl[vok, None]
        self.vertex_normal_valid = vok
        edge_map = {}
        for fi, f in enumerate(clean):
            n = len(f)
            for k in range(n):
                a = int(f[k])
                b = int(f[(k + 1) % n])
                if a == b:
                    continue
                key = (a, b) if a < b else (b, a)
                if key in edge_map:
                    edge_map[key].append(fi)
                else:
                    edge_map[key] = [fi]
        keys = sorted(edge_map.keys())
        self.U = len(keys)
        self.e_a = np.array([k[0] for k in keys], dtype=np.int64)
        self.e_b = np.array([k[1] for k in keys], dtype=np.int64)
        self.e_faces = [edge_map[k] for k in keys]
        self.e_counts = np.array([len(edge_map[k]) for k in keys], dtype=np.int64)
        self.e_dihedral = np.zeros(self.U, dtype=np.float64)
        self.e_dihedral_valid = np.zeros(self.U, dtype=bool)
        for e in range(self.U):
            if int(self.e_counts[e]) != 2:
                continue
            f1 = int(self.e_faces[e][0])
            f2 = int(self.e_faces[e][1])
            if f1 == f2:
                continue
            if not (self.face_normal_valid[f1] and self.face_normal_valid[f2]):
                continue
            dot = float(np.dot(self.face_normals[f1], self.face_normals[f2]))
            dot = max(-1.0, min(1.0, dot))
            self.e_dihedral[e] = math.degrees(math.acos(dot))
            self.e_dihedral_valid[e] = True
        vf = [[] for _ in range(self.nv)]
        for fi, f in enumerate(clean):
            for v in f:
                vf[int(v)].append(fi)
        self.vertex_faces = vf


def bbox_diag(verts):
    v = np.asarray(verts, dtype=np.float64)
    if v.size == 0:
        return 0.0
    lo = np.min(v, axis=0)
    hi = np.max(v, axis=0)
    return float(np.linalg.norm(hi - lo))


def best_fit_plane(points):
    pts = np.asarray(points, dtype=np.float64)
    if pts.ndim != 2 or pts.shape[0] < 3:
        return None
    centroid = np.mean(pts, axis=0)
    centered = pts - centroid
    try:
        _, sv, vt = np.linalg.svd(centered, full_matrices=False)
    except np.linalg.LinAlgError:
        return None
    if vt.shape[0] < 3 or sv.shape[0] < 2:
        return None
    if float(sv[0]) <= 0.0 or float(sv[1]) <= 1e-12 * float(sv[0]):
        return None
    normal = np.asarray(vt[-1], dtype=np.float64)
    nlen = float(np.linalg.norm(normal))
    if not math.isfinite(nlen) or nlen <= 0:
        return None
    normal = normal / nlen
    k = int(np.argmax(np.abs(normal)))
    if normal[k] < 0:
        normal = -normal
    u = np.asarray(vt[0], dtype=np.float64)
    ulen = float(np.linalg.norm(u))
    if ulen <= 0:
        return None
    u = u / ulen
    v = np.cross(normal, u)
    vlen = float(np.linalg.norm(v))
    if vlen <= 0:
        return None
    v = v / vlen
    return {
        "centroid": centroid,
        "normal": normal,
        "u": u,
        "v": v,
        "singular_values": [float(x) for x in sv],
    }


def convex_hull_area(pts2d):
    pts = np.asarray(pts2d, dtype=np.float64)
    if pts.ndim != 2 or pts.shape[0] < 3:
        return 0.0
    pts = pts[np.isfinite(pts).all(axis=1)]
    if pts.shape[0] < 3:
        return 0.0
    uniq = np.unique(pts, axis=0)
    if uniq.shape[0] < 3:
        return 0.0
    p = [(float(x), float(y)) for x, y in uniq]
    p.sort()

    def cross(o, a, b):
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

    lower = []
    for q in p:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], q) <= 0.0:
            lower.pop()
        lower.append(q)
    upper = []
    for q in reversed(p):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], q) <= 0.0:
            upper.pop()
        upper.append(q)
    hull = lower[:-1] + upper[:-1]
    if len(hull) < 3:
        return 0.0
    area = 0.0
    for i in range(len(hull)):
        x0, y0 = hull[i]
        x1, y1 = hull[(i + 1) % len(hull)]
        area += x0 * y1 - x1 * y0
    return float(abs(area) * 0.5)


def _closest_on_triangles(P, A, B, C):
    # P: (m, 1, 3), A/B/C: (1, T, 3) -> squared distances (m, T)
    P3 = P
    ab = B - A
    ac = C - A
    ap = P3 - A
    d1 = np.einsum("mtk,mtk->mt", ab, ap)
    d2 = np.einsum("mtk,mtk->mt", ac, ap)
    bp = P3 - B
    d3 = np.einsum("mtk,mtk->mt", ab, bp)
    d4 = np.einsum("mtk,mtk->mt", ac, bp)
    cp = P3 - C
    d5 = np.einsum("mtk,mtk->mt", ab, cp)
    d6 = np.einsum("mtk,mtk->mt", ac, cp)
    shape = d1.shape + (3,)
    closest = np.broadcast_to(A, shape).copy()
    mA = (d1 <= 0.0) & (d2 <= 0.0)
    mB = (~mA) & (d3 >= 0.0) & (d4 <= d3)
    mC = (~mA) & (~mB) & (d6 >= 0.0) & (d5 <= d6)
    vc = d1 * d4 - d3 * d2
    mAB = (~mA) & (~mB) & (~mC) & (vc <= 0.0) & (d1 >= 0.0) & (d3 <= 0.0)
    vb = d5 * d2 - d1 * d6
    mAC = (~mA) & (~mB) & (~mC) & (~mAB) & (vb <= 0.0) & (d2 >= 0.0) & (d6 <= 0.0)
    va = d3 * d6 - d5 * d4
    mBC = (~mA) & (~mB) & (~mC) & (~mAB) & (~mAC) & (va <= 0.0) & ((d4 - d3) >= 0.0) & ((d5 - d6) >= 0.0)
    mInt = ~(mA | mB | mC | mAB | mAC | mBC)
    closest = np.where(mB[:, :, None], np.broadcast_to(B, shape), closest)
    closest = np.where(mC[:, :, None], np.broadcast_to(C, shape), closest)
    den = d1 - d3
    tAB = np.where(np.abs(den) > 1e-300, d1 / np.where(np.abs(den) > 1e-300, den, 1.0), 0.0)
    pAB = A + tAB[:, :, None] * ab
    closest = np.where(mAB[:, :, None], pAB, closest)
    den = d2 - d6
    tAC = np.where(np.abs(den) > 1e-300, d2 / np.where(np.abs(den) > 1e-300, den, 1.0), 0.0)
    pAC = A + tAC[:, :, None] * ac
    closest = np.where(mAC[:, :, None], pAC, closest)
    den = (d4 - d3) + (d5 - d6)
    tBC = np.where(np.abs(den) > 1e-300, (d4 - d3) / np.where(np.abs(den) > 1e-300, den, 1.0), 0.0)
    pBC = B + tBC[:, :, None] * (C - B)
    closest = np.where(mBC[:, :, None], pBC, closest)
    denom = va + vb + vc
    safe = np.abs(denom) > 1e-300
    v_int = np.where(safe, vb / np.where(safe, denom, 1.0), 0.0)
    w_int = np.where(safe, vc / np.where(safe, denom, 1.0), 0.0)
    pInt = A + v_int[:, :, None] * ab + w_int[:, :, None] * ac
    closest = np.where(mInt[:, :, None], pInt, closest)
    diff = P3 - closest
    d2v = np.einsum("mtk,mtk->mt", diff, diff)
    return np.maximum(d2v, 0.0)


def nearest_triangle_points(points, tri_verts, pair_budget=400000):
    P = np.asarray(points, dtype=np.float64)
    tri = np.asarray(tri_verts, dtype=np.float64)
    M = int(P.shape[0])
    T = int(tri.shape[0])
    if M == 0 or T == 0:
        return np.zeros(M, dtype=np.float64), np.zeros(M, dtype=np.int64)
    A = tri[:, 0, :][None, :, :]
    B = tri[:, 1, :][None, :, :]
    C = tri[:, 2, :][None, :, :]
    chunk = max(1, int(pair_budget // max(T, 1)))
    min_d2 = np.empty(M, dtype=np.float64)
    arg = np.empty(M, dtype=np.int64)
    for start in range(0, M, chunk):
        end = min(M, start + chunk)
        Pc = P[start:end, None, :]
        d2 = _closest_on_triangles(Pc, A, B, C)
        idx = np.argmin(d2, axis=1)
        min_d2[start:end] = d2[np.arange(end - start), idx]
        arg[start:end] = idx
    return np.sqrt(np.maximum(min_d2, 0.0)), arg


def _point_segment_dist2(P, A, B):
    # P (M,1,3), A/B (1,S,3) -> (M,S) squared distances
    ab = B - A
    ab2 = np.einsum("msk,msk->ms", ab, ab)
    ap = P - A
    t = np.einsum("msk,msk->ms", ap, ab)
    safe = ab2 > 1e-300
    t = np.where(safe, t / np.where(safe, ab2, 1.0), 0.0)
    t = np.clip(t, 0.0, 1.0)
    closest = A + t[:, :, None] * ab
    diff = P - closest
    return np.maximum(np.einsum("msk,msk->ms", diff, diff), 0.0)


def min_point_to_segments(points, seg_a, seg_b, pair_budget=400000):
    P = np.asarray(points, dtype=np.float64)
    A = np.asarray(seg_a, dtype=np.float64)
    B = np.asarray(seg_b, dtype=np.float64)
    M = int(P.shape[0])
    S = int(A.shape[0])
    if M == 0:
        return np.zeros(0, dtype=np.float64)
    if S == 0:
        return np.full(M, np.inf, dtype=np.float64)
    chunk = max(1, int(pair_budget // max(S, 1)))
    out = np.empty(M, dtype=np.float64)
    A1 = A[None, :, :]
    B1 = B[None, :, :]
    for start in range(0, M, chunk):
        end = min(M, start + chunk)
        Pc = P[start:end, None, :]
        d2 = _point_segment_dist2(Pc, A1, B1)
        out[start:end] = np.sqrt(np.min(d2, axis=1))
    return out


def _segment_segment_dist_matrix(A1, B1, A2, B2):
    # A1,B1: (N,3); A2,B2: (M,3) -> (N,M) distances
    d1 = B1 - A1
    d2 = B2 - A2
    A1b = A1[:, None, :]
    B1b = B1[:, None, :]
    A2b = A2[None, :, :]
    B2b = B2[None, :, :]
    d1b = d1[:, None, :]
    d2b = d2[None, :, :]
    r = A1b - A2b
    a = np.einsum("nmk,nmk->nm", d1b, d1b)
    e = np.einsum("nmk,nmk->nm", d2b, d2b)
    f = np.einsum("nmk,nmk->nm", d2b, r)
    c = np.einsum("nmk,nmk->nm", d1b, r)
    b = np.einsum("nmk,nmk->nm", d1b, d2b)
    eps = 1e-24
    s = np.zeros(a.shape, dtype=np.float64)
    t = np.zeros(a.shape, dtype=np.float64)
    a_ok = a > eps
    e_ok = e > eps
    both = a_ok & e_ok
    only_a = a_ok & (~e_ok)
    only_e = (~a_ok) & e_ok
    # only one non-degenerate segment
    s = np.where(only_e, 0.0, s)
    t = np.where(only_e, np.clip(np.where(e_ok, f / np.where(e_ok, e, 1.0), 0.0), 0.0, 1.0), t)
    t = np.where(only_a, 0.0, t)
    s = np.where(only_a, np.clip(np.where(a_ok, -c / np.where(a_ok, a, 1.0), 0.0), 0.0, 1.0), s)
    # general case
    denom = a * e - b * b
    good = both & (np.abs(denom) > 1e-14 * a * e)
    safe_denom = np.where(good, denom, 1.0)
    s_gen = np.where(good, (b * f - c * e) / safe_denom, 0.0)
    s_gen = np.clip(s_gen, 0.0, 1.0)
    e_safe = np.where(e_ok, e, 1.0)
    t_raw = (b * s_gen + f) / e_safe
    t_gen = np.clip(t_raw, 0.0, 1.0)
    low_t = t_raw < 0.0
    high_t = t_raw > 1.0
    a_safe = np.where(a_ok, a, 1.0)
    s_gen = np.where(low_t, np.clip(-c / a_safe, 0.0, 1.0), s_gen)
    s_gen = np.where(high_t, np.clip((b - c) / a_safe, 0.0, 1.0), s_gen)
    s = np.where(both, s_gen, s)
    t = np.where(both, t_gen, t)
    c1 = A1b + s[:, :, None] * d1b
    c2 = A2b + t[:, :, None] * d2b
    diff = c1 - c2
    dist2 = np.einsum("nmk,nmk->nm", diff, diff)
    return np.sqrt(np.maximum(dist2, 0.0))


def min_segment_to_segments(A1, B1, A2, B2, pair_budget=300000):
    A1 = np.asarray(A1, dtype=np.float64)
    B1 = np.asarray(B1, dtype=np.float64)
    A2 = np.asarray(A2, dtype=np.float64)
    B2 = np.asarray(B2, dtype=np.float64)
    N = int(A1.shape[0])
    M = int(A2.shape[0])
    if N == 0:
        return np.zeros(0, dtype=np.float64)
    if M == 0:
        return np.full(N, np.inf, dtype=np.float64)
    chunk = max(1, int(pair_budget // max(M, 1)))
    out = np.empty(N, dtype=np.float64)
    for start in range(0, N, chunk):
        end = min(N, start + chunk)
        d = _segment_segment_dist_matrix(A1[start:end], B1[start:end], A2, B2)
        out[start:end] = np.min(d, axis=1)
    return out


def extract_sharp_segments(core, threshold_deg):
    mask = core.e_dihedral_valid & (core.e_dihedral >= float(threshold_deg)) & (core.e_counts == 2)
    ids = np.nonzero(mask)[0]
    if ids.size == 0:
        return ids, np.zeros((0, 3), dtype=np.float64), np.zeros((0, 3), dtype=np.float64)
    a_pts = core.verts[core.e_a[ids]]
    b_pts = core.verts[core.e_b[ids]]
    return ids, a_pts, b_pts


def subset_laplacian(core, vertex_ids, face_ids, heights, eps=1e-30):
    vids = [int(v) for v in np.unique(np.asarray(vertex_ids, dtype=np.int64))]
    if not vids:
        return np.zeros(0, dtype=np.float64)
    vset = set(vids)
    neigh = dict((v, set()) for v in vids)
    for fi in np.unique(np.asarray(face_ids, dtype=np.int64)):
        f = core.faces[int(fi)]
        n = len(f)
        for k in range(n):
            a = int(f[k])
            b = int(f[(k + 1) % n])
            if a != b and a in vset and b in vset:
                neigh[a].add(b)
                neigh[b].add(a)
    vals = []
    for v in vids:
        js = sorted(neigh[v])
        if not js:
            continue
        p = core.verts[v]
        lens = [float(np.linalg.norm(core.verts[j] - p)) for j in js]
        mean_len = float(np.mean(lens))
        if mean_len <= eps:
            continue
        mean_h = float(np.mean([float(heights[j]) for j in js]))
        vals.append(abs(mean_h - float(heights[v])) / mean_len)
    return np.asarray(vals, dtype=np.float64)


def full_laplacian(core, heights, eps=1e-30):
    vals = []
    # build neighbor lists from edges
    nbr = [[] for _ in range(core.nv)]
    for e in range(core.U):
        a = int(core.e_a[e])
        b = int(core.e_b[e])
        if a != b:
            nbr[a].append(b)
            nbr[b].append(a)
    for v in range(core.nv):
        js = nbr[v]
        if not js:
            continue
        p = core.verts[v]
        lens = [float(np.linalg.norm(core.verts[j] - p)) for j in js]
        mean_len = float(np.mean(lens))
        if mean_len <= eps:
            continue
        mean_h = float(np.mean([float(heights[j]) for j in js]))
        vals.append(abs(mean_h - float(heights[v])) / mean_len)
    return np.asarray(vals, dtype=np.float64)


def _validate_fixture_params(primitive, resolution, size, radius, height, fold_deg, ripple, cycles, bend, crease_offset, junction_offset):
    if primitive not in PRIMITIVES:
        raise HSMError("invalid_param", "unknown primitive: %s" % primitive)
    if not isinstance(resolution, (int, np.integer)) or int(resolution) < 1:
        raise HSMError("invalid_param", "resolution must be an integer >= 1")
    resolution = int(resolution)
    for name, val in (("size", size), ("radius", radius), ("height", height), ("fold_deg", fold_deg), ("ripple", ripple), ("bend", bend), ("crease_offset", crease_offset), ("junction_offset", junction_offset)):
        if not _finite(val):
            raise HSMError("invalid_param", "%s must be finite" % name)
    if float(size) <= 0:
        raise HSMError("invalid_param", "size must be > 0")
    if float(radius) <= 0:
        raise HSMError("invalid_param", "radius must be > 0")
    if float(height) <= 0:
        raise HSMError("invalid_param", "height must be > 0")
    if not isinstance(cycles, (int, np.integer)) or int(cycles) < 1:
        raise HSMError("invalid_param", "ripple_cycles must be an integer >= 1")
    if float(ripple) < 0:
        raise HSMError("invalid_param", "ripple amplitude must be >= 0")
    if float(bend) < 0:
        raise HSMError("invalid_param", "bend must be >= 0")
    if float(junction_offset) < 0:
        raise HSMError("invalid_param", "junction_offset must be >= 0")
    if float(fold_deg) <= 0 or float(fold_deg) >= 90:
        raise HSMError("invalid_param", "fold_deg must be in (0, 90)")
    if primitive == "cylinder":
        if resolution < 3:
            raise HSMError("invalid_param", "cylinder resolution must be >= 3")
        if float(ripple) >= float(radius):
            raise HSMError("invalid_param", "ripple must be < radius for cylinder")
    if primitive == "crease":
        if resolution < 2 or resolution % 2 != 0:
            raise HSMError("invalid_param", "crease resolution must be an even integer >= 2")
    return resolution


def make_fixture(primitive, resolution=16, size=1.0, radius=1.0, height=2.0, fold_deg=60.0, ripple=0.0, ripple_cycles=2, bend=0.0, crease_offset=0.0, junction_offset=0.0):
    resolution = _validate_fixture_params(primitive, resolution, size, radius, height, fold_deg, ripple, ripple_cycles, bend, crease_offset, junction_offset)
    size = float(size)
    meta = {
        "primitive": primitive,
        "resolution": int(resolution),
        "size": size,
        "radius": float(radius),
        "height": float(height),
        "fold_deg": float(fold_deg),
        "ripple": float(ripple),
        "ripple_cycles": int(ripple_cycles),
        "bend": float(bend),
        "crease_offset": float(crease_offset),
        "junction_offset": float(junction_offset),
    }
    verts = []
    faces = []
    if primitive == "plane":
        n = resolution
        for j in range(n + 1):
            y = -size + 2.0 * size * j / n
            for i in range(n + 1):
                x = -size + 2.0 * size * i / n
                z = float(ripple) * math.sin(math.pi * ripple_cycles * x / size) * math.sin(math.pi * ripple_cycles * y / size)
                z += float(bend) * size * (x / size) ** 2
                verts.append((x, y, z))
        stride = n + 1
        for j in range(n):
            for i in range(n):
                a = j * stride + i
                b = a + 1
                c = b + stride
                d = a + stride
                faces.append([a, b, c, d])
        meta["cell_size"] = 2.0 * size / n
    elif primitive == "cylinder":
        ntheta = resolution
        nz = max(2, resolution // 2)
        theta = np.arange(ntheta, dtype=np.float64) * (2.0 * math.pi / ntheta)
        zvals = np.arange(nz + 1, dtype=np.float64) * (height / nz)
        for k in range(nz + 1):
            z = float(zvals[k])
            for i in range(ntheta):
                th = float(theta[i])
                r = float(radius) + float(ripple) * math.sin(int(ripple_cycles) * th) * math.sin(math.pi * z / float(height))
                r = max(r, 1e-12)
                verts.append((r * math.cos(th), r * math.sin(th), z))
        for k in range(nz):
            for i in range(ntheta):
                i1 = (i + 1) % ntheta
                a = k * ntheta + i
                b = k * ntheta + i1
                c = (k + 1) * ntheta + i1
                d = (k + 1) * ntheta + i
                faces.append([a, b, c, d])
        meta["ntheta"] = int(ntheta)
        meta["nz"] = int(nz)
    elif primitive == "crease":
        n = resolution
        beta = math.radians(float(fold_deg))
        hy = 2.0 * size / n
        half = n // 2
        if abs(float(crease_offset)) >= 0.5 * hy * math.cos(beta):
            raise HSMError("invalid_param", "crease_offset must satisfy |crease_offset| < 0.5 * cell_size * cos(fold_deg)")
        stride = n + 1
        for r in range(n + 1):
            if r <= half:
                s = (half - r) * hy
                yy = -s * math.cos(beta)
                zz = -s * math.sin(beta)
                yy += float(crease_offset)
            else:
                yy = (r - half) * hy
                zz = 0.0
            for i in range(n + 1):
                xx = -size + 2.0 * size * i / n
                verts.append((xx, yy, zz))
        for r in range(n):
            for i in range(n):
                a = r * stride + i
                b = a + 1
                c = (r + 1) * stride + i + 1
                d = (r + 1) * stride + i
                faces.append([a, b, c, d])
        meta["cell_size"] = hy
        meta["crease_half_length"] = size
    else:
        n = resolution
        cell = size / n
        vmap = {}
        vlist = []

        def vid(px, py, pz):
            key = (round(float(px), 12), round(float(py), 12), round(float(pz), 12))
            if key not in vmap:
                vmap[key] = len(vlist)
                vlist.append((float(px), float(py), float(pz)))
            return vmap[key]

        for j in range(n):
            for i in range(n):
                x0 = i * cell
                x1 = (i + 1) * cell
                y0 = j * cell
                y1 = (j + 1) * cell
                p00 = vid(x0, y0, 0.0)
                p01 = vid(x0, y1, 0.0)
                p11 = vid(x1, y1, 0.0)
                p10 = vid(x1, y0, 0.0)
                faces.append([p00, p01, p11, p10])
        for j in range(n):
            for i in range(n):
                x0 = i * cell
                x1 = (i + 1) * cell
                z0 = j * cell
                z1 = (j + 1) * cell
                p00 = vid(x0, 0.0, z0)
                p10 = vid(x1, 0.0, z0)
                p11 = vid(x1, 0.0, z1)
                p01 = vid(x0, 0.0, z1)
                faces.append([p00, p10, p11, p01])
        for j in range(n):
            for i in range(n):
                y0 = i * cell
                y1 = (i + 1) * cell
                z0 = j * cell
                z1 = (j + 1) * cell
                p00 = vid(0.0, y0, z0)
                p01 = vid(0.0, y0, z1)
                p11 = vid(0.0, y1, z1)
                p10 = vid(0.0, y1, z0)
                faces.append([p00, p01, p11, p10])
        origin_key = (0.0, 0.0, 0.0)
        oi = vmap[origin_key]
        shift = float(junction_offset) * cell / math.sqrt(3.0)
        vx, vy, vz = vlist[oi]
        vlist[oi] = (vx + shift, vy + shift, vz + shift)
        verts = vlist
        meta["cell_size"] = cell
    arr = np.asarray(verts, dtype=np.float64)
    if arr.size == 0:
        raise HSMError("invalid_mesh", "fixture generated no vertices")
    meta["vertex_count"] = int(arr.shape[0])
    meta["face_count"] = int(len(faces))
    meta["bbox_min"] = [float(x) for x in np.min(arr, axis=0)]
    meta["bbox_max"] = [float(x) for x in np.max(arr, axis=0)]
    meta["bbox_diag"] = bbox_diag(arr)
    return arr, faces, meta


def write_obj(path, verts, faces, header_lines=None):
    lines = []
    for h in (header_lines or []):
        lines.append("# " + str(h))
    for v in verts:
        lines.append("v %.17g %.17g %.17g" % (float(v[0]), float(v[1]), float(v[2])))
    for f in faces:
        lines.append("f " + " ".join(str(int(i) + 1) for i in f))
    text = "\n".join(lines) + "\n"
    try:
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
    except OSError as exc:
        raise HSMError("io_error", "cannot write OBJ %s: %s" % (path, exc))


def _angle_abs_deg(n1, n2):
    d = float(np.dot(n1, n2))
    d = max(-1.0, min(1.0, d))
    return math.degrees(math.acos(abs(d)))


def _empty_stats():
    return stats([])


def _metric_with_pct(values, diag):
    raw = stats(values)
    pct = _pct_stats(values, diag)
    return {
        "distance": raw,
        "pct_diag": pct,
        "p50_pct_diag": pct["p50"],
        "p95_pct_diag": pct["p95"],
    }


def _build_face_adjacency(core):
    adj = [[] for _ in range(core.nf)]
    for e in range(core.U):
        if int(core.e_counts[e]) != 2:
            continue
        f1 = int(core.e_faces[e][0])
        f2 = int(core.e_faces[e][1])
        if f1 == f2:
            continue
        adj[f1].append(f2)
        adj[f2].append(f1)
    return adj


def derive_reference_blocks(ref_core, planar_normal_deg, cluster_mode, min_block_faces, min_block_area_frac):
    tol = float(planar_normal_deg)
    adj = _build_face_adjacency(ref_core)
    visited = np.zeros(ref_core.nf, dtype=bool)
    comps = []
    for seed in range(ref_core.nf):
        if visited[seed] or not ref_core.face_normal_valid[seed]:
            continue
        visited[seed] = True
        stack = [seed]
        comp = [seed]
        seed_n = ref_core.face_normals[seed]
        while stack:
            f = stack.pop()
            for nb in adj[f]:
                if visited[nb] or not ref_core.face_normal_valid[nb]:
                    continue
                if cluster_mode == "plane":
                    ok = _angle_abs_deg(ref_core.face_normals[nb], seed_n) <= tol
                else:
                    ok = _angle_abs_deg(ref_core.face_normals[nb], ref_core.face_normals[f]) <= tol
                if ok:
                    visited[nb] = True
                    stack.append(nb)
                    comp.append(nb)
        comps.append(sorted(comp))
    total_area = float(np.sum(ref_core.face_area))
    if total_area <= 0:
        total_area = 1.0
    kept = []
    for comp in comps:
        if len(comp) < int(min_block_faces):
            continue
        area = float(np.sum(ref_core.face_area[comp]))
        if area < float(min_block_area_frac) * total_area:
            continue
        kept.append(comp)
    return kept


def assign_output_to_reference(out_core, ref_core, ref_blocks):
    ref_face_to_block = np.full(ref_core.nf, -1, dtype=np.int64)
    for bi, comp in enumerate(ref_blocks):
        for f in comp:
            ref_face_to_block[int(f)] = bi
    tri = ref_core.verts[ref_core.tris]
    cross = np.cross(tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0])
    areas = np.linalg.norm(cross, axis=1)
    keep = areas > 1e-30
    if not np.any(keep):
        raise HSMError("invalid_reference", "reference mesh has no non-degenerate triangles")
    tri = tri[keep]
    tri_face = ref_core.tri_face[keep]
    tri_block = ref_face_to_block[tri_face]
    _, idx_v = nearest_triangle_points(out_core.verts, tri)
    v_block = tri_block[idx_v]
    _, idx_f = nearest_triangle_points(out_core.face_centroids, tri)
    f_block = tri_block[idx_f]
    out_blocks = []
    for bi, comp in enumerate(ref_blocks):
        vids = np.nonzero(v_block == bi)[0].astype(np.int64)
        fids = np.nonzero(f_block == bi)[0].astype(np.int64)
        out_blocks.append({
            "id": bi,
            "source": "reference",
            "source_face_count": int(len(comp)),
            "source_area": float(np.sum(ref_core.face_area[comp])),
            "vertex_ids": vids,
            "face_ids": fids,
        })
    return out_blocks


def evaluate_planarity(core, blocks, max_items):
    record_list = []
    ratio_list = []
    p2v_list = []
    size_list = []
    area_list = []
    all_face_angles = []
    all_vertex_angles = []
    all_lap = []
    skipped = 0
    for block in blocks:
        bi = block.get("id")
        source = block.get("source")
        src_faces = block.get("source_face_count")
        vids = np.unique(np.asarray(block.get("vertex_ids", []), dtype=np.int64))
        fids = np.unique(np.asarray(block.get("face_ids", []), dtype=np.int64))
        base = {
            "id": bi,
            "source": source,
            "source_face_count": (int(src_faces) if src_faces is not None else None),
            "output_vertex_count": int(len(vids)),
            "output_face_count": int(len(fids)),
        }
        if len(vids) < 3:
            skipped += 1
            base["skipped"] = "insufficient_vertices"
            record_list.append(base)
            continue
        fit = best_fit_plane(core.verts[vids])
        if fit is None:
            skipped += 1
            base["skipped"] = "fit_plane_failed"
            record_list.append(base)
            continue
        c = fit["centroid"]
        n = fit["normal"]
        u = fit["u"]
        v = fit["v"]
        pts = core.verts[vids]
        d = (pts - c) @ n
        signed_min = float(np.min(d))
        signed_max = float(np.max(d))
        p2v = signed_max - signed_min
        absd = np.abs(d)
        max_abs = float(np.max(absd))
        rms = float(np.sqrt(np.mean(d * d)))
        p50_abs = float(np.percentile(absd, 50))
        p95_abs = float(np.percentile(absd, 95))
        proj2 = np.stack([(pts - c) @ u, (pts - c) @ v], axis=1)
        hull_area = convex_hull_area(proj2)
        bbox2_area = float((np.max(proj2[:, 0]) - np.min(proj2[:, 0])) * (np.max(proj2[:, 1]) - np.min(proj2[:, 1])))
        if hull_area > 1e-24:
            area = hull_area
            size_source = "convex_hull"
        elif bbox2_area > 1e-24:
            area = bbox2_area
            size_source = "bbox2d"
        else:
            area = 0.0
            size_source = "none"
        size = float(math.sqrt(area)) if area > 0 else None
        ratio_p2v = _safe_ratio(p2v, size)
        ratio_max_abs = _safe_ratio(max_abs, size)
        valid_f = [int(fi) for fi in fids if int(fi) >= 0 and int(fi) < core.nf and core.face_normal_valid[int(fi)]]
        face_ang = np.zeros(0, dtype=np.float64)
        vertex_ang = np.zeros(0, dtype=np.float64)
        n_signed = n
        if valid_f:
            fn = core.face_normals[valid_f]
            dots = fn @ n
            sign = 1.0 if float(np.mean(dots)) >= 0.0 else -1.0
            n_signed = n * sign
            dots2 = np.clip(fn @ n_signed, -1.0, 1.0)
            face_ang = np.degrees(np.arccos(dots2))
            all_face_angles.append(face_ang)
            local_index = dict((int(g), i) for i, g in enumerate(vids))
            acc = np.zeros((len(vids), 3), dtype=np.float64)
            for fi in valid_f:
                f = core.faces[fi]
                wvec = core.face_normals[fi] * core.face_area[fi]
                for vtx in f:
                    li = local_index.get(int(vtx))
                    if li is not None:
                        acc[li] += wvec
            lens = np.linalg.norm(acc, axis=1)
            okv = lens > 0
            if np.any(okv):
                vn = acc[okv] / lens[okv, None]
                dotsv = np.clip(vn @ n_signed, -1.0, 1.0)
                vertex_ang = np.degrees(np.arccos(dotsv))
                all_vertex_angles.append(vertex_ang)
        heights = np.zeros(core.nv, dtype=np.float64)
        heights[vids] = d
        lap = subset_laplacian(core, vids, fids, heights)
        if lap.size:
            all_lap.append(lap)
        rec = dict(base)
        rec.update({
            "hull_area": float(area),
            "size": size,
            "size_source": size_source,
            "peak_to_valley": float(p2v),
            "signed_min": signed_min,
            "signed_max": signed_max,
            "max_abs": max_abs,
            "rms": rms,
            "p50_abs": p50_abs,
            "p95_abs": p95_abs,
            "ratio_p2v": ratio_p2v,
            "ratio_max_abs": ratio_max_abs,
            "face_normal_deviation_deg": stats(face_ang),
            "vertex_normal_deviation_deg": stats(vertex_ang),
            "specular_ripple_proxy": stats(lap),
        })
        record_list.append(rec)
        p2v_list.append(p2v)
        if size is not None:
            size_list.append(size)
        if ratio_p2v is not None:
            ratio_list.append(ratio_p2v)
            area_list.append(area)
    face_cat = np.concatenate(all_face_angles) if all_face_angles else np.zeros(0, dtype=np.float64)
    vert_cat = np.concatenate(all_vertex_angles) if all_vertex_angles else np.zeros(0, dtype=np.float64)
    lap_cat = np.concatenate(all_lap) if all_lap else np.zeros(0, dtype=np.float64)
    area_weighted = None
    if ratio_list and float(np.sum(area_list)) > 0:
        area_weighted = float(np.sum(np.asarray(ratio_list) * np.asarray(area_list)) / np.sum(area_list))
    limit = max(0, int(max_items))
    shown = record_list[:limit] if limit > 0 else []
    planarity = {
        "applicable": bool(ratio_list),
        "block_count": int(len(blocks)),
        "evaluated_block_count": int(len(ratio_list)),
        "skipped_block_count": int(skipped),
        "blocks": shown,
        "blocks_omitted": int(max(0, len(record_list) - len(shown))),
        "ratio_p2v": stats(ratio_list),
        "peak_to_valley": stats(p2v_list),
        "block_size": stats(size_list),
        "area_weighted_ratio_p2v": area_weighted,
        "reason": (None if ratio_list else "no_planar_blocks"),
    }
    planar_normals = {
        "applicable": bool(ratio_list),
        "face_normal_deviation_deg": stats(face_cat),
        "vertex_normal_deviation_deg": stats(vert_cat),
        "specular_ripple_proxy": stats(lap_cat),
        "reason": (None if ratio_list else "no_planar_blocks"),
    }
    return planarity, planar_normals


def evaluate_cylinder(core, radius, axis_name, center, diag=None):
    axes = {"x": np.array([1.0, 0.0, 0.0]), "y": np.array([0.0, 1.0, 0.0]), "z": np.array([0.0, 0.0, 1.0])}
    if axis_name not in axes:
        raise HSMError("invalid_param", "axis must be x, y or z")
    axisv = axes[axis_name]
    cvec = np.asarray(center, dtype=np.float64)
    rel = core.verts - cvec[None, :]
    axial = rel @ axisv
    radial_vec = rel - axial[:, None] * axisv[None, :]
    rho = np.linalg.norm(radial_vec, axis=1)
    valid_v = rho > 1e-12
    ideal_v = np.zeros((core.nv, 3), dtype=np.float64)
    ideal_v[valid_v] = radial_vec[valid_v] / rho[valid_v, None]
    crel = core.face_centroids - cvec[None, :]
    caxial = crel @ axisv
    crad = crel - caxial[:, None] * axisv[None, :]
    crho = np.linalg.norm(crad, axis=1)
    valid_f = (crho > 1e-12) & core.face_normal_valid
    ideal_f = np.zeros((core.nf, 3), dtype=np.float64)
    ideal_f[valid_f] = crad[valid_f] / crho[valid_f, None]
    face_ang = np.zeros(0, dtype=np.float64)
    if np.any(valid_f):
        dots = np.einsum("ij,ij->i", core.face_normals[valid_f], ideal_f[valid_f])
        sign = 1.0 if float(np.mean(dots)) >= 0.0 else -1.0
        d2 = np.clip(sign * dots, -1.0, 1.0)
        face_ang = np.degrees(np.arccos(d2))
    vertex_ang = np.zeros(0, dtype=np.float64)
    vmask = valid_v & core.vertex_normal_valid
    if np.any(vmask):
        dots = np.einsum("ij,ij->i", core.vertex_normals[vmask], ideal_v[vmask])
        sign = 1.0 if float(np.mean(dots)) >= 0.0 else -1.0
        d2 = np.clip(sign * dots, -1.0, 1.0)
        vertex_ang = np.degrees(np.arccos(d2))
    dev = rho - float(radius)
    absdev = np.abs(dev)
    heights = dev.copy()
    lap = full_laplacian(core, heights)
    return {
        "applicable": True,
        "radius": float(radius),
        "axis": axis_name,
        "center": [float(x) for x in cvec],
        "radial_deviation": stats(dev),
        "radial_deviation_abs": stats(absdev),
        "radial_deviation_abs_pct_diag": _pct_stats(absdev, diag) if diag is not None else _empty_stats(),
        "face_normal_deviation_deg": stats(face_ang),
        "vertex_normal_deviation_deg": stats(vertex_ang),
        "specular_ripple_proxy": stats(lap),
    }


def evaluate_crease_alignment(src_a, src_b, out_ids, out_a, out_b, samples_per_segment, diag):
    src_a = np.asarray(src_a, dtype=np.float64)
    src_b = np.asarray(src_b, dtype=np.float64)
    out_a = np.asarray(out_a, dtype=np.float64)
    out_b = np.asarray(out_b, dtype=np.float64)
    M = int(src_a.shape[0])
    Q = int(out_a.shape[0])
    base = {
        "applicable": False,
        "source_segment_count": M,
        "output_sharp_edge_count": Q,
        "samples_per_segment": int(samples_per_segment),
        "sample_point_count": 0,
        "E_to_P": _metric_with_pct(np.zeros(0), diag),
        "P_to_E": _metric_with_pct(np.zeros(0), diag),
    }
    if M == 0:
        base["reason"] = "no_source_creases"
        return base
    if Q == 0:
        base["reason"] = "no_output_sharp_edges"
        return base
    K = int(samples_per_segment)
    ts = np.linspace(0.0, 1.0, K)
    pts = src_a[:, None, :] * (1.0 - ts[None, :, None]) + src_b[:, None, :] * ts[None, :, None]
    pts = pts.reshape(-1, 3)
    e2p = min_segment_to_segments(out_a, out_b, src_a, src_b)
    p2e = min_point_to_segments(pts, out_a, out_b)
    base["applicable"] = True
    base["sample_point_count"] = int(pts.shape[0])
    base["E_to_P"] = _metric_with_pct(e2p, diag)
    base["P_to_E"] = _metric_with_pct(p2e, diag)
    base["reason"] = None
    return base


def _positive_length_segments(a, b):
    lengths = np.linalg.norm(b - a, axis=1)
    keep = np.isfinite(lengths) & (lengths > 0)
    return a[keep], b[keep], lengths[keep]


def _sampled_crease_direction(a, b, lengths, target_a, target_b, samples_per_segment, diag):
    # Midpoints of equal subsegments approximate distance over arc length without
    # double-counting shared endpoints; each segment contributes its own length.
    t = (np.arange(samples_per_segment, dtype=np.float64) + 0.5) / samples_per_segment
    points = a[:, None, :] + t[None, :, None] * (b - a)[:, None, :]
    distances = min_point_to_segments(points.reshape(-1, 3), target_a, target_b)
    weights = np.repeat(lengths / samples_per_segment, samples_per_segment)
    order = np.argsort(distances, kind="stable")
    sorted_distances = distances[order]
    cumulative = np.cumsum(weights[order])
    total = cumulative[-1]

    def percentile(fraction):
        return float(sorted_distances[np.searchsorted(cumulative, fraction * total)])

    raw = {
        "count": int(distances.size),
        "min": float(sorted_distances[0]),
        "p50": percentile(0.50),
        "p95": percentile(0.95),
        "max": float(sorted_distances[-1]),
        "mean": float(np.dot(distances, weights / total)),
    }
    normalized = None if diag is None else {
        key: val if key == "count" else 100.0 * val / diag for key, val in raw.items()
    }
    return {"distance": raw, "pct_diag": normalized}


def evaluate_crease_arclength(src_a, src_b, out_a, out_b, samples_per_segment, diag, diag_source):
    src_a, src_b, src_lengths = _positive_length_segments(src_a, src_b)
    out_a, out_b, out_lengths = _positive_length_segments(out_a, out_b)
    n_samples = samples_per_segment * (len(src_a) + len(out_a))
    n_pairs = 2 * samples_per_segment * len(src_a) * len(out_a)
    diag = float(diag) if diag is not None and math.isfinite(diag) and diag > 0 else None
    result = {
        "applicable": False,
        "samples_per_segment": samples_per_segment,
        "sample_count_requested": n_samples,
        "sample_limit": MAX_ARCLENGTH_SAMPLES,
        "distance_pairs_requested": n_pairs,
        "distance_pair_limit": MAX_ARCLENGTH_DISTANCE_PAIRS,
        "source_arclength": float(np.sum(src_lengths)),
        "output_arclength": float(np.sum(out_lengths)),
        "normalization": {"bbox_diagonal": diag, "source": diag_source},
        "E_to_P": None,
        "P_to_E": None,
        "reason": None,
    }
    if not len(src_a):
        result["reason"] = "no_source_creases"
    elif not len(out_a):
        result["reason"] = "no_output_sharp_edges"
    elif n_samples > MAX_ARCLENGTH_SAMPLES or n_pairs > MAX_ARCLENGTH_DISTANCE_PAIRS:
        result["reason"] = "sampling_budget_exceeded"
    else:
        result["applicable"] = True
        result["E_to_P"] = _sampled_crease_direction(
            out_a, out_b, out_lengths, src_a, src_b, samples_per_segment, diag
        )
        result["P_to_E"] = _sampled_crease_direction(
            src_a, src_b, src_lengths, out_a, out_b, samples_per_segment, diag
        )
    return result


def evaluate_crease_band(core, sharp_ids, diag):
    widths = []
    ratios = []
    evaluated = 0
    for eid in sharp_ids:
        faces = core.e_faces[int(eid)]
        if len(faces) != 2:
            continue
        f1 = int(faces[0])
        f2 = int(faces[1])
        if f1 == f2:
            continue
        a = core.verts[int(core.e_a[int(eid)])]
        b = core.verts[int(core.e_b[int(eid)])]
        ab = b - a
        l2 = float(np.dot(ab, ab))
        if l2 <= 1e-30:
            continue
        va = int(core.e_a[int(eid)])
        vb = int(core.e_b[int(eid)])
        ws = []
        for fi in (f1, f2):
            seen = set()
            opp = []
            for vtx in core.faces[fi]:
                vi = int(vtx)
                if vi == va or vi == vb or vi in seen:
                    continue
                seen.add(vi)
                opp.append(vi)
            if not opp:
                continue
            dists = []
            for vi in opp:
                p = core.verts[vi] - a
                t = float(np.dot(p, ab)) / l2
                closest = a + t * ab
                dists.append(float(np.linalg.norm(core.verts[vi] - closest)))
            ws.append(float(np.mean(dists)))
        if len(ws) == 2:
            evaluated += 1
            widths.extend(ws)
            mx = max(ws[0], ws[1])
            mn = min(ws[0], ws[1])
            if mx > 1e-30:
                ratios.append(mn / mx)
    w = np.asarray(widths, dtype=np.float64)
    r = np.asarray(ratios, dtype=np.float64)
    if evaluated == 0:
        return {
            "applicable": False,
            "evaluated_edge_count": 0,
            "band_width": stats([]),
            "band_width_pct_diag": _pct_stats([], diag),
            "side_width_ratio": stats([]),
            "side_width_imbalance": stats([]),
            "reason": "no_output_sharp_edges" if len(sharp_ids) == 0 else "no_band_faces",
        }
    return {
        "applicable": True,
        "evaluated_edge_count": int(evaluated),
        "band_width": stats(w),
        "band_width_pct_diag": _pct_stats(w, diag),
        "side_width_ratio": stats(r),
        "side_width_imbalance": stats(1.0 - r),
        "reason": None,
    }


def evaluate_junctions(core, junctions, diag, max_items):
    items = []
    corner_errors = []
    qef_residuals = []
    qef_min_residuals = []
    for j in junctions:
        p_src = np.asarray(j["point"], dtype=np.float64)
        planes = np.asarray(j["planes"], dtype=np.float64)
        if planes.size == 0:
            continue
        planes = planes.reshape(-1, 3)
        nlen = np.linalg.norm(planes, axis=1)
        ok = nlen > 0
        planes = planes[ok] / nlen[ok, None]
        if planes.shape[0] == 0:
            continue
        A = planes
        b = A @ p_src
        try:
            x_qef, _, rank, _ = np.linalg.lstsq(A, b, rcond=None)
        except np.linalg.LinAlgError:
            x_qef = p_src.copy()
            rank = int(np.linalg.matrix_rank(A)) if A.size else 0
        e_min = float(np.linalg.norm(A @ x_qef - b))
        d2 = np.sum((core.verts - x_qef[None, :]) ** 2, axis=1)
        out_idx = int(np.argmin(d2))
        v_out = core.verts[out_idx]
        corner_error = float(np.linalg.norm(v_out - x_qef))
        qef_res = float(np.linalg.norm(A @ v_out - b))
        corner_errors.append(corner_error)
        qef_residuals.append(qef_res)
        qef_min_residuals.append(e_min)
        items.append({
            "source_index": j.get("source_index"),
            "source_point": [float(x) for x in p_src],
            "valence": (int(j["valence"]) if j.get("valence") is not None else None),
            "plane_count": int(planes.shape[0]),
            "qef_rank": int(rank),
            "qef_solution": [float(x) for x in x_qef],
            "qef_min_residual": e_min,
            "output_vertex": out_idx,
            "output_point": [float(x) for x in v_out],
            "corner_error": corner_error,
            "corner_error_to_source": float(np.linalg.norm(v_out - p_src)),
            "qef_residual": qef_res,
        })
    limit = max(0, int(max_items))
    shown = items[:limit] if limit > 0 else []
    if not items:
        return {
            "applicable": False,
            "junction_count": 0,
            "junctions": [],
            "junctions_omitted": 0,
            "corner_error": stats([]),
            "corner_error_pct_diag": _pct_stats([], diag),
            "qef_residual": stats([]),
            "qef_residual_pct_diag": _pct_stats([], diag),
            "qef_min_residual": stats([]),
            "reason": "no_source_junctions",
        }
    return {
        "applicable": True,
        "junction_count": int(len(items)),
        "junctions": shown,
        "junctions_omitted": int(max(0, len(items) - len(shown))),
        "corner_error": stats(corner_errors),
        "corner_error_pct_diag": _pct_stats(corner_errors, diag),
        "qef_residual": stats(qef_residuals),
        "qef_residual_pct_diag": _pct_stats(qef_residuals, diag),
        "qef_min_residual": stats(qef_min_residuals),
        "reason": None,
    }



def reference_source_features(ref_core, reference_crease_deg, junction_normal_deg):
    sharp_ids, src_a, src_b = extract_sharp_segments(ref_core, reference_crease_deg)
    counts = np.zeros(ref_core.nv, dtype=np.int64)
    for eid in sharp_ids:
        counts[int(ref_core.e_a[int(eid)])] += 1
        counts[int(ref_core.e_b[int(eid)])] += 1
    junctions = []
    for v in range(ref_core.nv):
        if int(counts[v]) < 3:
            continue
        p = ref_core.verts[v]
        planes = []
        seen_faces = sorted(set(int(fi) for fi in ref_core.vertex_faces[v]))
        for fi in seen_faces:
            if not ref_core.face_normal_valid[fi]:
                continue
            n = ref_core.face_normals[fi]
            dup = False
            for existing in planes:
                if _angle_abs_deg(n, existing) <= float(junction_normal_deg):
                    dup = True
                    break
            if not dup:
                planes.append(n.copy())
        if not planes:
            continue
        junctions.append({
            "source_index": int(v),
            "point": p.copy(),
            "planes": np.asarray(planes, dtype=np.float64),
            "valence": int(counts[v]),
        })
    return src_a, src_b, junctions


def _analytic_blocks_and_features(core, primitive, params):
    blocks = []
    src_a = np.zeros((0, 3), dtype=np.float64)
    src_b = np.zeros((0, 3), dtype=np.float64)
    junctions = []
    if primitive == "plane":
        blocks.append({
            "id": 0,
            "source": "plane",
            "source_face_count": int(core.nf),
            "vertex_ids": np.arange(core.nv, dtype=np.int64),
            "face_ids": np.arange(core.nf, dtype=np.int64),
        })
    elif primitive == "cylinder":
        pass
    elif primitive == "crease":
        yv = core.verts[:, 1]
        yf = core.face_centroids[:, 1]
        blocks.append({
            "id": 0,
            "source": "crease_wing_plus",
            "source_face_count": None,
            "vertex_ids": np.nonzero(yv >= 0.0)[0].astype(np.int64),
            "face_ids": np.nonzero(yf >= 0.0)[0].astype(np.int64),
        })
        blocks.append({
            "id": 1,
            "source": "crease_wing_minus",
            "source_face_count": None,
            "vertex_ids": np.nonzero(yv < 0.0)[0].astype(np.int64),
            "face_ids": np.nonzero(yf < 0.0)[0].astype(np.int64),
        })
        xmin = float(np.min(core.verts[:, 0]))
        xmax = float(np.max(core.verts[:, 0]))
        if xmax - xmin > 1e-30:
            src_a = np.array([[xmin, 0.0, 0.0]], dtype=np.float64)
            src_b = np.array([[xmax, 0.0, 0.0]], dtype=np.float64)
    elif primitive == "corner":
        labels = np.argmin(core.face_centroids, axis=1)
        for axis_i in range(3):
            fids = np.nonzero(labels == axis_i)[0].astype(np.int64)
            vset = set()
            for fi in fids:
                for vtx in core.faces[int(fi)]:
                    vset.add(int(vtx))
            vids = np.array(sorted(vset), dtype=np.int64)
            blocks.append({
                "id": axis_i,
                "source": "corner_plane_" + ("xyz"[axis_i]),
                "source_face_count": None,
                "vertex_ids": vids,
                "face_ids": fids,
            })
        pts = [[0.0, 0.0, 0.0]]
        segs = []
        maxs = [float(np.max(core.verts[:, k])) for k in range(3)]
        for k in range(3):
            if maxs[k] > 1e-12:
                end = [0.0, 0.0, 0.0]
                end[k] = maxs[k]
                segs.append(([0.0, 0.0, 0.0], end))
        if segs:
            src_a = np.array([s[0] for s in segs], dtype=np.float64)
            src_b = np.array([s[1] for s in segs], dtype=np.float64)
        junctions.append({
            "source_index": None,
            "point": np.array([0.0, 0.0, 0.0], dtype=np.float64),
            "planes": np.array([[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]], dtype=np.float64),
            "valence": 3,
        })
    return blocks, src_a, src_b, junctions


def _validate_eval_params(params, primitive):
    weld = params.get("weld")
    if weld not in ("none", "exact", "1e-6"):
        raise HSMError("invalid_param", "weld must be none, exact or 1e-6")
    for key in ("reference_crease_deg", "crease_edge_deg"):
        val = params.get(key)
        if not _finite(val) or float(val) <= 0 or float(val) >= 180:
            raise HSMError("invalid_param", "%s must be in (0, 180)" % key)
    for key in ("planar_normal_deg", "junction_normal_deg"):
        val = params.get(key)
        if not _finite(val) or float(val) <= 0 or float(val) > 90:
            raise HSMError("invalid_param", "%s must be in (0, 90]" % key)
    mode = params.get("cluster_mode")
    if mode not in ("plane", "loose"):
        raise HSMError("invalid_param", "cluster_mode must be plane or loose")
    mbf = params.get("min_block_faces")
    if not isinstance(mbf, (int, np.integer)) or int(mbf) < 1:
        raise HSMError("invalid_param", "min_block_faces must be an integer >= 1")
    maf = params.get("min_block_area_frac")
    if not _finite(maf) or float(maf) < 0 or float(maf) > 1:
        raise HSMError("invalid_param", "min_block_area_frac must be in [0, 1]")
    sps = params.get("samples_per_segment")
    if not isinstance(sps, (int, np.integer)) or int(sps) < 1:
        raise HSMError("invalid_param", "samples_per_segment must be an integer >= 1")
    mi = params.get("max_items")
    if not isinstance(mi, (int, np.integer)) or int(mi) < 0:
        raise HSMError("invalid_param", "max_items must be an integer >= 0")
    axis = params.get("axis")
    if axis not in ("x", "y", "z"):
        raise HSMError("invalid_param", "axis must be x, y or z")
    center = params.get("center")
    if not isinstance(center, (list, tuple)) or len(center) != 3 or not all(_finite(x) for x in center):
        raise HSMError("invalid_param", "center must be 3 finite numbers")
    if not _finite(params.get("radius")) or float(params["radius"]) <= 0:
        raise HSMError("invalid_param", "radius must be > 0")
    if primitive == "cylinder" and float(params["radius"]) <= 0:
        raise HSMError("invalid_param", "radius must be > 0")


def evaluate_report(
    core, primitive=None, reference_core=None, params=None, dropped_faces=0, reference_dropped_faces=0,
    *, crease_arclength=False,
):
    if primitive is not None and reference_core is not None:
        raise HSMError("conflicting_target", "primitive and reference are mutually exclusive")
    if primitive is None and reference_core is None:
        raise HSMError("missing_target", "provide exactly one of primitive or reference")
    if primitive is not None and primitive not in PRIMITIVES:
        raise HSMError("invalid_param", "unknown primitive: %s" % primitive)
    merged = dict(DEFAULT_PARAMS)
    if params:
        for k, v in params.items():
            if k not in DEFAULT_PARAMS:
                raise HSMError("invalid_param", "unknown parameter: %s" % k)
            merged[k] = v
    merged["center"] = [float(x) for x in merged["center"]]
    _validate_eval_params(merged, primitive)
    diag = bbox_diag(core.verts)
    if not math.isfinite(diag) or diag <= 1e-15:
        raise HSMError("degenerate_mesh", "evaluated mesh has zero bounding-box diagonal")
    warnings = []
    if int(dropped_faces) > 0:
        warnings.append("dropped_degenerate_faces:%d" % int(dropped_faces))
    if int(reference_dropped_faces) > 0:
        warnings.append("reference_dropped_degenerate_faces:%d" % int(reference_dropped_faces))
    mode = "reference" if primitive is None else "primitive"
    if primitive is not None:
        blocks, src_a, src_b, junctions = _analytic_blocks_and_features(core, primitive, merged)
    else:
        ref_blocks = derive_reference_blocks(
            reference_core,
            merged["planar_normal_deg"],
            merged["cluster_mode"],
            merged["min_block_faces"],
            merged["min_block_area_frac"],
        )
        blocks = assign_output_to_reference(core, reference_core, ref_blocks)
        src_a, src_b, junctions = reference_source_features(
            reference_core,
            merged["reference_crease_deg"],
            merged["junction_normal_deg"],
        )
    planarity, planar_normals = evaluate_planarity(core, blocks, merged["max_items"])
    if primitive == "cylinder":
        cyl = evaluate_cylinder(core, merged["radius"], merged["axis"], merged["center"], diag=diag)
        cyl["applicable"] = True
    elif primitive is None:
        cyl = {
            "applicable": False,
            "reason": "reference_mode_no_analytic_cylinder",
            "radial_deviation": _empty_stats(),
            "radial_deviation_abs": _empty_stats(),
            "radial_deviation_abs_pct_diag": _empty_stats(),
            "face_normal_deviation_deg": _empty_stats(),
            "vertex_normal_deviation_deg": _empty_stats(),
            "specular_ripple_proxy": _empty_stats(),
        }
    else:
        cyl = {
            "applicable": False,
            "reason": "primitive_not_cylinder",
            "radial_deviation": _empty_stats(),
            "radial_deviation_abs": _empty_stats(),
            "radial_deviation_abs_pct_diag": _empty_stats(),
            "face_normal_deviation_deg": _empty_stats(),
            "vertex_normal_deviation_deg": _empty_stats(),
            "specular_ripple_proxy": _empty_stats(),
        }
    out_ids, out_a, out_b = extract_sharp_segments(core, merged["crease_edge_deg"])
    crease_align = evaluate_crease_alignment(
        src_a, src_b, out_ids, out_a, out_b, merged["samples_per_segment"], diag
    )
    definitions = DEFINITIONS
    if crease_arclength:
        norm_diag = bbox_diag(reference_core.verts) if reference_core is not None else diag
        norm_source = "reference_mesh" if reference_core is not None else "evaluated_mesh"
        crease_align["arclength_sampled"] = evaluate_crease_arclength(
            src_a, src_b, out_a, out_b, merged["samples_per_segment"], norm_diag, norm_source
        )
        definitions = {
            **DEFINITIONS,
            "crease_arclength_sampled": (
                "Optional symmetric distance distributions from subsegment midpoints to the other crease set. "
                "Each sample is weighted by its subsegment length; p50/p95 are weighted empirical inverse-CDF "
                "quantiles. Finite sampling approximates arc-length distributions; maxima are sampled, not exact. "
                "Normalized distances use the reference-mesh diagonal if available, otherwise the evaluated mesh. "
                "No legacy crease fields or gates use this diagnostic."
            ),
        }
    if src_a.shape[0] == 0:
        crease_band = {
            "applicable": False,
            "evaluated_edge_count": 0,
            "band_width": stats([]),
            "band_width_pct_diag": _pct_stats([], diag),
            "side_width_ratio": stats([]),
            "side_width_imbalance": stats([]),
            "reason": "no_source_creases",
        }
    else:
        crease_band = evaluate_crease_band(core, out_ids, diag)
    junctions_metrics = evaluate_junctions(core, junctions, diag, merged["max_items"])
    lo = np.min(core.verts, axis=0)
    hi = np.max(core.verts, axis=0)
    report = {
        "schema_version": SCHEMA_VERSION,
        "tool": TOOL_NAME,
        "ok": True,
        "mode": mode,
        "primitive": primitive,
        "mesh": {
            "vertices": int(core.nv),
            "faces": int(core.nf),
            "triangles": int(core.tris.shape[0]),
            "edges": int(core.U),
            "boundary_edges": int(np.sum(core.e_counts == 1)),
            "nonmanifold_edges": int(np.sum(core.e_counts > 2)),
            "bbox_min": [float(x) for x in lo],
            "bbox_max": [float(x) for x in hi],
            "bbox_diag": float(diag),
            "weld": merged["weld"],
            "dropped_degenerate_faces": int(dropped_faces),
        },
        "parameters": merged,
        "metrics": {
            "planarity": planarity,
            "normal_fluctuation": {
                "planar": planar_normals,
                "cylinder": cyl,
            },
            "crease_alignment": crease_align,
            "crease_band": crease_band,
            "junctions": junctions_metrics,
        },
        "definitions": definitions,
        "warnings": warnings,
    }
    return report


def _json_dumps(obj):
    return json.dumps(obj, indent=2, sort_keys=True, ensure_ascii=False, allow_nan=False) + "\n"


def _write_text(path, text):
    try:
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
    except OSError as exc:
        raise HSMError("io_error", "cannot write JSON %s: %s" % (path, exc))


def build_parser():
    ap = argparse.ArgumentParser(
        prog="hard_surface_metrics.py",
        description="硬表面任务标尺 (#235): 平面度/法线波动/高光波纹代理/折痕双向贴合/折痕带/junction QEF",
    )
    sub = ap.add_subparsers(dest="command")
    ev = sub.add_parser("evaluate", help="评估输出 OBJ（解析 primitive 或参考 OBJ）")
    ev.add_argument("--mesh", required=True, help="待评估的输出 OBJ")
    ev.add_argument("--primitive", choices=PRIMITIVES, default=None, help="解析真值 primitive")
    ev.add_argument("--reference", default=None, help="参考输入 OBJ（由它推导平面块/折痕/junction）")
    ev.add_argument("--weld", choices=("none", "exact", "1e-6"), default=DEFAULT_PARAMS["weld"])
    ev.add_argument("--reference-crease-deg", type=float, default=DEFAULT_PARAMS["reference_crease_deg"])
    ev.add_argument("--crease-edge-deg", type=float, default=DEFAULT_PARAMS["crease_edge_deg"])
    ev.add_argument("--planar-normal-deg", type=float, default=DEFAULT_PARAMS["planar_normal_deg"])
    ev.add_argument("--cluster-mode", choices=("plane", "loose"), default=DEFAULT_PARAMS["cluster_mode"])
    ev.add_argument("--min-block-faces", type=int, default=DEFAULT_PARAMS["min_block_faces"])
    ev.add_argument("--min-block-area-frac", type=float, default=DEFAULT_PARAMS["min_block_area_frac"])
    ev.add_argument("--junction-normal-deg", type=float, default=DEFAULT_PARAMS["junction_normal_deg"])
    ev.add_argument("--samples-per-segment", type=int, default=DEFAULT_PARAMS["samples_per_segment"])
    ev.add_argument(
        "--crease-arclength", action="store_true", help="also measure symmetric length-weighted crease distances",
    )
    ev.add_argument("--radius", type=float, default=DEFAULT_PARAMS["radius"], help="解析圆柱半径")
    ev.add_argument("--axis", choices=("x", "y", "z"), default=DEFAULT_PARAMS["axis"])
    ev.add_argument("--center", nargs=3, type=float, default=list(DEFAULT_PARAMS["center"]))
    ev.add_argument("--max-items", type=int, default=DEFAULT_PARAMS["max_items"])
    ev.add_argument("--json", default=None, help="额外写入 JSON 文件；stdout 始终输出 JSON")
    fx = sub.add_parser("fixture", help="生成解析夹具 OBJ")
    fx.add_argument("--primitive", choices=PRIMITIVES, required=True)
    fx.add_argument("--write-obj", required=True, help="夹具 OBJ 输出路径")
    fx.add_argument("--resolution", type=int, default=DEFAULT_PARAMS["resolution"])
    fx.add_argument("--size", type=float, default=DEFAULT_PARAMS["size"])
    fx.add_argument("--radius", type=float, default=DEFAULT_PARAMS["radius"])
    fx.add_argument("--height", type=float, default=DEFAULT_PARAMS["height"])
    fx.add_argument("--fold-deg", type=float, default=DEFAULT_PARAMS["fold_deg"])
    fx.add_argument("--ripple", type=float, default=DEFAULT_PARAMS["ripple"])
    fx.add_argument("--ripple-cycles", type=int, default=DEFAULT_PARAMS["ripple_cycles"])
    fx.add_argument("--bend", type=float, default=DEFAULT_PARAMS["bend"])
    fx.add_argument("--crease-offset", type=float, default=DEFAULT_PARAMS["crease_offset"])
    fx.add_argument("--junction-offset", type=float, default=DEFAULT_PARAMS["junction_offset"])
    fx.add_argument("--json", default=None, help="额外写入 JSON 文件；stdout 始终输出 JSON")
    return ap


def run_fixture(args):
    verts, faces, meta = make_fixture(
        args.primitive,
        resolution=args.resolution,
        size=args.size,
        radius=args.radius,
        height=args.height,
        fold_deg=args.fold_deg,
        ripple=args.ripple,
        ripple_cycles=args.ripple_cycles,
        bend=args.bend,
        crease_offset=args.crease_offset,
        junction_offset=args.junction_offset,
    )
    header = ["hard_surface_metrics fixture", "primitive=" + str(args.primitive)]
    write_obj(args.write_obj, verts, faces, header)
    return {
        "schema_version": SCHEMA_VERSION,
        "tool": TOOL_NAME,
        "ok": True,
        "command": "fixture",
        "fixture": meta,
    }


def run_evaluate(args):
    if args.primitive is not None and args.reference is not None:
        raise HSMError("conflicting_target", "use either --primitive or --reference, not both")
    if args.primitive is None and args.reference is None:
        raise HSMError("missing_target", "provide exactly one of --primitive or --reference")
    params = {
        "weld": args.weld,
        "reference_crease_deg": args.reference_crease_deg,
        "crease_edge_deg": args.crease_edge_deg,
        "planar_normal_deg": args.planar_normal_deg,
        "cluster_mode": args.cluster_mode,
        "min_block_faces": args.min_block_faces,
        "min_block_area_frac": args.min_block_area_frac,
        "junction_normal_deg": args.junction_normal_deg,
        "samples_per_segment": args.samples_per_segment,
        "radius": args.radius,
        "axis": args.axis,
        "center": list(args.center),
        "max_items": args.max_items,
    }
    _validate_eval_params(params, args.primitive)
    core, dropped = load_obj(args.mesh, weld=args.weld)
    ref_core = None
    ref_dropped = 0
    if args.reference is not None:
        ref_core, ref_dropped = load_obj(args.reference, weld=args.weld)
    return evaluate_report(
        core, primitive=args.primitive, reference_core=ref_core, params=params,
        dropped_faces=dropped, reference_dropped_faces=ref_dropped, crease_arclength=args.crease_arclength,
    )


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if getattr(args, "command", None) is None:
        parser.print_help(sys.stderr)
        return 2
    try:
        if args.command == "fixture":
            report = run_fixture(args)
        else:
            report = run_evaluate(args)
        text = _json_dumps(report)
        if args.json:
            _write_text(args.json, text)
        sys.stdout.write(text)
        return 0
    except HSMError as exc:
        err = {
            "schema_version": SCHEMA_VERSION,
            "tool": TOOL_NAME,
            "ok": False,
            "error": {"code": exc.code, "message": exc.message},
        }
        text = _json_dumps(err)
        jp = getattr(args, "json", None)
        if jp:
            try:
                _write_text(jp, text)
            except HSMError:
                pass
        sys.stdout.write(text)
        return 2
    except ValueError as exc:
        err = {
            "schema_version": SCHEMA_VERSION,
            "tool": TOOL_NAME,
            "ok": False,
            "error": {"code": "nonfinite_output", "message": str(exc)},
        }
        sys.stdout.write(_json_dumps(err))
        return 2


if __name__ == "__main__":
    sys.exit(main())
