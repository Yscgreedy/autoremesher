#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""downstream_uvbake 自检：解析平面恒等、UV 缩放/扭曲单调性、缝检测、烘焙代理与 CLI。

运行:  python tools/metrics/test_downstream_uvbake.py
依赖: 纯标准库 + numpy（测试夹具在临时目录生成，不依赖外部模型资产）。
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

import downstream_uvbake as du  # noqa: E402

SCRIPT = os.path.join(HERE, "downstream_uvbake.py")
_FAILED = []
_PASSED = []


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


def write_faces_obj(path, verts, faces, face_uvs, face_normals=None):
    """每个面自带 vt（以及可选每面 vn）的 OBJ 写出器；faces 为 0 基顶点下标列表。"""
    vt_rows = []
    vn_rows = []
    f_lines = []
    for fi, face in enumerate(faces):
        uvs = face_uvs[fi]
        assert len(uvs) == len(face)
        vi_tokens = []
        for ci, vi in enumerate(face):
            vt_rows.append(uvs[ci])
            ti = len(vt_rows)
            if face_normals is not None:
                if len(vn_rows) < fi + 1:
                    vn_rows.append(face_normals[fi])
                vi_tokens.append("%d/%d/%d" % (vi + 1, ti, fi + 1))
            else:
                vi_tokens.append("%d/%d" % (vi + 1, ti))
        f_lines.append("f " + " ".join(vi_tokens))
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("# test UV mesh\n")
        for v in verts:
            fh.write("v %.17g %.17g %.17g\n" % (v[0], v[1], v[2]))
        for uv in vt_rows:
            fh.write("vt %.17g %.17g\n" % (uv[0], uv[1]))
        if face_normals is not None:
            for n in vn_rows:
                fh.write("vn %.17g %.17g %.17g\n" % (n[0], n[1], n[2]))
        for ln in f_lines:
            fh.write(ln + "\n")


def plane_grid_arrays(n, size=1.0, uv_fn=None):
    verts = []
    for j in range(n + 1):
        for i in range(n + 1):
            verts.append((size * i / n, size * j / n, 0.0))
    quads = []
    face_uvs = []
    for j in range(n):
        for i in range(n):
            a = j * (n + 1) + i
            b = a + 1
            c = b + (n + 1)
            d = a + (n + 1)
            quads.append([a, b, c, d])
            uv = []
            for idx in (a, b, c, d):
                x, y, _ = verts[idx]
                uv.append(uv_fn(x / size, y / size) if uv_fn else (x / size, y / size))
            face_uvs.append(uv)
    return verts, quads, face_uvs


def write_plane_grid(path, n, size=1.0, uv_fn=None, with_vn=True):
    verts, quads, face_uvs = plane_grid_arrays(n, size=size, uv_fn=uv_fn)
    vns = [[0.0, 0.0, 1.0]] * len(quads) if with_vn else None
    write_faces_obj(path, verts, quads, face_uvs, face_normals=vns)


def metrics_of(path, resolution=64, sharp_angle=45.0, uv_tol=1e-6):
    mesh = du.load_obj(path)
    return du.compute_metrics(mesh, resolution=resolution, sharp_angle=sharp_angle, uv_tol=uv_tol)


def face_normal_of_quad(verts, face):
    p0, p1, p2 = (np.asarray(verts[face[0]]), np.asarray(verts[face[1]]),
                  np.asarray(verts[face[2]]))
    n = np.cross(p1 - p0, p2 - p0)
    ln = float(np.linalg.norm(n))
    return (n / ln).tolist() if ln > 0 else [0.0, 0.0, 1.0]


def test_plane_identity(tmp):
    p = os.path.join(tmp, "plane_identity.obj")
    write_plane_grid(p, 4, with_vn=True)
    m = metrics_of(p, resolution=64)
    check("plane: faces mapped", m["mesh"]["faces"] == 16 and m["mesh"]["uv_mapped_faces"] == 16,
          str(m["mesh"]))
    check("plane: 32 valid triangles", m["stretch"]["triangles_valid"] == 32,
          str(m["stretch"]["triangles_valid"]))
    check("plane: no degenerate/flipped",
          m["stretch"]["triangles_3d_degenerate"] == 0
          and m["stretch"]["triangles_uv_degenerate"] == 0
          and m["stretch"]["flipped_uv_triangles"] == 0)
    check("plane: global area ratio 1", approx(m["stretch"]["global_area_ratio"], 1.0, 1e-10),
          str(m["stretch"]["global_area_ratio"]))
    ar = m["stretch"]["area_ratio"]
    check("plane: area ratio all 1",
          approx(ar["min"], 1.0, 1e-9) and approx(ar["max"], 1.0, 1e-9), str(ar))
    cf = m["stretch"]["conformal_distortion"]
    check("plane: conformal distortion all 1",
          approx(cf["min"], 1.0, 1e-9) and approx(cf["max"], 1.0, 1e-9), str(cf))
    em = m["stretch"]["edge_ratio_max_min"]
    check("plane: edge ratio max/min all 1", approx(em["max"], 1.0, 1e-9), str(em))
    er = m["stretch"]["edge_length_ratio_rel"]
    check("plane: edge length ratio rel all 1",
          approx(er["min"], 1.0, 1e-9) and approx(er["max"], 1.0, 1e-9), str(er))
    td = m["texel_density"]["distribution"]
    check("plane: texel density = resolution",
          approx(td["mean"], 64.0, 1e-9) and approx(td["median"] if "median" in td else td["p50"], 64.0, 1e-9),
          str(td))
    check("plane: texel density zero variance",
          td["variance"] == 0.0 and td["std"] == 0.0 and td["cv"] == 0.0
          and approx(td["p95_over_p05"], 1.0, 1e-9) and td["log2_std"] == 0.0, str(td))
    sm = m["seams"]
    check("plane: zero seams", sm["seam_edges"] == 0 and sm["seam_length_3d"] == 0.0
          and sm["seams_per_1k_faces"] == 0.0 and sm["seam_components"] == 0, str(sm))
    check("plane: 24 interior + 16 boundary edges",
          sm["interior_edges"] == 24 and sm["boundary_edges"] == 16
          and sm["nonmanifold_edges"] == 0,
          "interior %s boundary %s" % (sm["interior_edges"], sm["boundary_edges"]))
    bp = m["bake_proxy"]
    check("plane: bake proxy tagged proxy", bp["kind"] == "proxy" and len(bp["definition"]) > 20)
    check("plane: raster covers full atlas once",
          bp["total_texels"] == 4096 and bp["covered_texels"] == 4096
          and bp["overlapping_texels"] == 0 and bp["atlas_coverage"] == 1.0,
          "%s/%s overlap %s" % (bp["covered_texels"], bp["total_texels"], bp["overlapping_texels"]))
    check("plane: no unbaked area",
          bp["triangles_with_zero_texels"] == 0 and bp["unbaked_3d_area_ratio"] == 0.0)
    nrm = bp["normal"]
    check("plane: normal error identity 0",
          nrm["source"] == "obj_vn" and approx(nrm["angle_deg"]["max"], 0.0, 1e-9)
          and approx(nrm["angle_deg"]["mean"], 0.0, 1e-9), str(nrm))
    col = bp["color"]
    check("plane: color proxy finite and bounded",
          col["samples"] > 0 and col["mean_abs"] is not None
          and 0.0 <= col["mean_abs"] < 0.05 and col["rmse"] >= col["mean_abs"]
          and col["max_abs"] >= col["p95_abs"], str(col))
    check("plane: uv inside unit square",
          m["mesh"]["uv_outside_unit_square"]["faces"] == 0)


def test_analytic_affine_uv(tmp):
    p = os.path.join(tmp, "plane_rect.obj")
    write_plane_grid(p, 2, uv_fn=lambda x, y: (2.0 * x, y))
    m = metrics_of(p, resolution=100)
    ar = m["stretch"]["area_ratio"]
    cf = m["stretch"]["conformal_distortion"]
    check("affine: area ratio = det = 2",
          approx(m["stretch"]["global_area_ratio"], 2.0, 1e-9)
          and approx(ar["min"], 2.0, 1e-9) and approx(ar["max"], 2.0, 1e-9), str(ar))
    check("affine: conformal distortion = 2",
          approx(cf["min"], 2.0, 1e-9) and approx(cf["max"], 2.0, 1e-9), str(cf))
    td = m["texel_density"]["distribution"]
    check("affine: texel density = res*sqrt(2)",
          approx(td["mean"], 100.0 * math.sqrt(2.0), 1e-7), str(td))
    check("affine: uv outside unit square detected",
          m["mesh"]["uv_outside_unit_square"]["faces"] > 0)


def test_uv_scaling_monotonic(tmp):
    prev_area = -1.0
    prev_td = -1.0
    ok_area = True
    ok_td = True
    ok_inv = True
    for k in (0.5, 1.0, 2.0):
        p = os.path.join(tmp, "plane_scale_%s.obj" % k)
        write_plane_grid(p, 2, uv_fn=lambda x, y, k=k: (k * x, k * y))
        m = metrics_of(p, resolution=64)
        area = m["stretch"]["global_area_ratio"]
        td = m["texel_density"]["distribution"]["mean"]
        cf = m["stretch"]["conformal_distortion"]["max"]
        cv = m["texel_density"]["distribution"]["cv"]
        if not approx(area, k * k, 1e-9):
            ok_area = False
        if not approx(td, 64.0 * k, 1e-7):
            ok_td = False
        if not (approx(cf, 1.0, 1e-9) and cv == 0.0):
            ok_inv = False
        if not (area > prev_area and td > prev_td):
            ok_area = False
        prev_area = area
        prev_td = td
    check("uv scale: area ratio = k^2 monotonic", ok_area)
    check("uv scale: texel density = res*k monotonic", ok_td)
    check("uv scale: conformal distortion & CV invariant", ok_inv)


def test_uv_shear_monotonic(tmp):
    conf_means = []
    edge_means = []
    ok_area = True
    for s in (0.0, 0.5, 1.0):
        p = os.path.join(tmp, "plane_shear_%s.obj" % s)
        write_plane_grid(p, 3, uv_fn=lambda x, y, s=s: (0.25 * (x + s * y), 0.25 * y))
        m = metrics_of(p, resolution=32)
        ar = m["stretch"]["global_area_ratio"]
        if not approx(ar, 0.0625, 1e-9):
            ok_area = False
        conf_means.append(m["stretch"]["conformal_distortion"]["mean"])
        edge_means.append(m["stretch"]["edge_ratio_max_min"]["mean"])
    check("uv shear: area ratio constant det=1/16", ok_area)
    check("uv shear: conformal distortion increases monotonically",
          conf_means[0] < conf_means[1] < conf_means[2], str(conf_means))
    check("uv shear: edge ratio max/min increases monotonically",
          edge_means[0] < edge_means[1] < edge_means[2], str(edge_means))


def two_quad_uv_obj(path, width_right):
    verts = [(0.0, 0.0, 0.0), (0.5, 0.0, 0.0), (1.0, 0.0, 0.0),
             (0.0, 1.0, 0.0), (0.5, 1.0, 0.0), (1.0, 1.0, 0.0)]
    faces = [[0, 1, 4, 3], [1, 2, 5, 4]]
    face_uvs = [
        [(0.0, 0.0), (0.25, 0.0), (0.25, 1.0), (0.0, 1.0)],
        [(0.25, 0.0), (0.25 + width_right, 0.0), (0.25 + width_right, 1.0), (0.25, 1.0)],
    ]
    vns = [[0.0, 0.0, 1.0], [0.0, 0.0, 1.0]]
    write_faces_obj(path, verts, faces, face_uvs, face_normals=vns)


def test_nonuniform_density_monotonic(tmp):
    cvs = []
    vars_ = []
    ok_seams = True
    for c in (0.25, 0.15, 0.05):
        p = os.path.join(tmp, "density_%s.obj" % c)
        two_quad_uv_obj(p, c)
        m = metrics_of(p, resolution=64)
        td = m["texel_density"]["distribution"]
        cvs.append(td["cv"])
        vars_.append(td["variance"])
        if m["seams"]["seam_edges"] != 0:
            ok_seams = False
    check("density: uniform c=0.25 gives CV 0", approx(cvs[0], 0.0, 1e-9), str(cvs))
    check("density: texel density CV increases monotonically",
          cvs[0] < cvs[1] < cvs[2], str(cvs))
    check("density: texel density variance increases monotonically",
          vars_[0] < vars_[1] < vars_[2], str(vars_))
    check("density: continuous UVs (duplicate vt but same coords) have 0 seams", ok_seams)


def test_seam_planar_split(tmp):
    def split_obj(path, shift):
        verts, quads, face_uvs = plane_grid_arrays(2)
        for fi, face in enumerate(quads):
            xs = [verts[vi][0] for vi in face]
            shift_here = shift if min(xs) >= 0.5 else 0.0
            face_uvs[fi] = [(0.4 * u + shift_here, 0.4 * v) for (u, v) in face_uvs[fi]]
        vns = [[0.0, 0.0, 1.0]] * len(quads)
        write_faces_obj(path, verts, quads, face_uvs, face_normals=vns)

    p = os.path.join(tmp, "seam_split.obj")
    split_obj(p, 0.3)
    m = metrics_of(p, resolution=32)
    sm = m["seams"]
    check("seam split: 2 seam edges", sm["seam_edges"] == 2, str(sm["seam_edges"]))
    check("seam split: total seam length 1.0", approx(sm["seam_length_3d"], 1.0, 1e-9),
          str(sm["seam_length_3d"]))
    check("seam split: 500 per 1k faces", approx(sm["seams_per_1k_faces"], 500.0, 1e-9),
          str(sm["seams_per_1k_faces"]))
    check("seam split: 1 open component with 2 boundary endpoints",
          sm["seam_components"] == 1 and sm["seam_closed_components"] == 0
          and sm["seam_endpoints"] == 2 and sm["seam_endpoints_on_boundary"] == 2,
          str({k: sm[k] for k in ("seam_components", "seam_closed_components",
                                  "seam_endpoints", "seam_endpoints_on_boundary")}))
    check("seam split: planar seam not aligned to sharp edges",
          sm["seam_sharp_edges"] == 0 and sm["seam_sharp_alignment_ratio_edges"] == 0.0
          and sm["seam_sharp_alignment_ratio_length"] == 0.0, str(sm))
    # tolerance behavior: below tol is not a seam, above tol is
    p_lo = os.path.join(tmp, "seam_tol_lo.obj")
    split_obj(p_lo, 1e-9)
    m_lo = metrics_of(p_lo, resolution=32, uv_tol=1e-6)
    p_hi = os.path.join(tmp, "seam_tol_hi.obj")
    split_obj(p_hi, 1e-3)
    m_hi = metrics_of(p_hi, resolution=32, uv_tol=1e-6)
    check("seam tol: mismatch below uv_tol ignored", m_lo["seams"]["seam_edges"] == 0,
          str(m_lo["seams"]["seam_edges"]))
    check("seam tol: mismatch above uv_tol detected", m_hi["seams"]["seam_edges"] == 2,
          str(m_hi["seams"]["seam_edges"]))


def test_seam_closed_loop(tmp):
    verts, quads, face_uvs = plane_grid_arrays(3)
    for fi, face in enumerate(quads):
        if fi == 4:  # center quad of a 3x3 grid: shift its UVs to cut a closed seam loop
            face_uvs[fi] = [(u + 0.5, v + 0.5) for (u, v) in face_uvs[fi]]
    p = os.path.join(tmp, "seam_closed_loop.obj")
    write_faces_obj(p, verts, quads, face_uvs, face_normals=[[0.0, 0.0, 1.0]] * len(quads))
    m = metrics_of(p, resolution=32)
    sm = m["seams"]
    check("seam loop: 4 seam edges around center quad",
          sm["seam_edges"] == 4 and approx(sm["seam_length_3d"], 4.0 / 3.0, 1e-9), str(sm))
    check("seam loop: one closed component, no endpoints",
          sm["seam_components"] == 1 and sm["seam_closed_components"] == 1
          and sm["seam_endpoints"] == 0 and sm["seam_odd_degree_vertices"] == 0,
          str({k: sm[k] for k in ("seam_edges", "seam_components", "seam_closed_components",
                                  "seam_endpoints", "seam_odd_degree_vertices")}))

def cube_arrays():
    verts = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0),
             (0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1)]
    faces_1 = [[1, 4, 3, 2], [5, 6, 7, 8], [1, 2, 6, 5],
               [2, 3, 7, 6], [3, 4, 8, 7], [4, 1, 5, 8]]
    faces = [[v - 1 for v in f] for f in faces_1]
    face_uvs = [[(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)] for _ in faces]
    return verts, faces, face_uvs


def test_seam_cube_sharp_alignment(tmp):
    verts, faces, face_uvs = cube_arrays()
    vns = [face_normal_of_quad(verts, f) for f in faces]
    p = os.path.join(tmp, "cube_split_uv.obj")
    write_faces_obj(p, verts, faces, face_uvs, face_normals=vns)
    m = metrics_of(p, resolution=32)
    sm = m["seams"]
    check("cube seam: all 12 edges are UV seams",
          sm["seam_edges"] == 12 and approx(sm["seam_length_3d"], 12.0, 1e-9)
          and approx(sm["seams_per_1k_faces"], 2000.0, 1e-9), str(sm))
    check("cube seam: no boundary / nonmanifold edges",
          sm["boundary_edges"] == 0 and sm["nonmanifold_edges"] == 0
          and sm["interior_edges"] == 12, str(sm))
    check("cube seam: one graph component, 8 odd-degree vertices",
          sm["seam_components"] == 1 and sm["seam_closed_components"] == 0
          and sm["seam_odd_degree_vertices"] == 8 and sm["seam_endpoints"] == 0,
          str(sm))
    check("cube seam: all seams align with sharp edges",
          sm["seam_sharp_edges"] == 12 and approx(sm["seam_sharp_alignment_ratio_edges"], 1.0, 1e-9)
          and approx(sm["seam_sharp_alignment_ratio_length"], 1.0, 1e-9)
          and approx(sm["sharp_edge_seam_coverage_ratio_edges"], 1.0, 1e-9), str(sm))
    check("cube seam: dihedral mean ~90 deg",
          approx(sm["seam_dihedral_deg"]["mean"], 90.0, 1e-6)
          and approx(sm["interior_dihedral_deg"]["mean"], 90.0, 1e-6),
          "seam %s all %s" % (sm["seam_dihedral_deg"]["mean"], sm["interior_dihedral_deg"]["mean"]))
    # same cube faces with distinct vt indices but identical coordinates is already the case;
    # continuous coordinates would need an unwrap, covered by plane duplicate-vt test.


def test_bake_normals(tmp):
    p = os.path.join(tmp, "plane_normals.obj")
    write_plane_grid(p, 2, with_vn=True)
    m = metrics_of(p, resolution=32)
    nrm = m["bake_proxy"]["normal"]
    check("bake normal: plane vn identity 0",
          nrm["source"] == "obj_vn" and approx(nrm["angle_deg"]["max"], 0.0, 1e-9), str(nrm))
    verts, faces, face_uvs = cube_arrays()
    vns = [face_normal_of_quad(verts, f) for f in faces]
    pc = os.path.join(tmp, "cube_flat_vn.obj")
    write_faces_obj(pc, verts, faces, face_uvs, face_normals=vns)
    mc = metrics_of(pc, resolution=32)
    nf = mc["bake_proxy"]["normal"]
    check("bake normal: cube flat vn identity 0",
          nf["source"] == "obj_vn" and approx(nf["angle_deg"]["max"], 0.0, 1e-9), str(nf))
    pn = os.path.join(tmp, "cube_no_vn.obj")
    write_faces_obj(pn, verts, faces, face_uvs, face_normals=None)
    mn = metrics_of(pn, resolution=32)
    nn = mn["bake_proxy"]["normal"]
    check("bake normal: cube without vn uses computed vertex normals",
          nn["source"] == "computed_vertex_normals", str(nn["source"]))
    check("bake normal: smooth normals show positive angle error",
          nn["angle_deg"]["mean"] > 1.0 and nn["angle_deg"]["p95"] > 1.0
          and nn["angle_deg"]["max"] <= 180.0 and nn["samples"] > 0, str(nn))


def test_bake_color_refinement_and_resolution(tmp):
    p1 = os.path.join(tmp, "color_n1.obj")
    p4 = os.path.join(tmp, "color_n4.obj")
    write_plane_grid(p1, 1, with_vn=True)
    write_plane_grid(p4, 4, with_vn=True)
    m1 = metrics_of(p1, resolution=64)
    m4 = metrics_of(p4, resolution=64)
    c1 = m1["bake_proxy"]["color"]
    c4 = m4["bake_proxy"]["color"]
    check("bake color: nonlinear field has positive error on coarse mesh",
          c1["mean_abs"] > 0.0, str(c1))
    check("bake color: error decreases with finer triangles",
          c1["mean_abs"] > c4["mean_abs"] > 0.0, "%s vs %s" % (c1["mean_abs"], c4["mean_abs"]))
    covs = []
    ok = True
    for res in (8, 16, 32):
        m = metrics_of(p1, resolution=res)
        bp = m["bake_proxy"]
        covs.append(bp["covered_texels"])
        if bp["total_texels"] != res * res or bp["covered_texels"] != res * res:
            ok = False
        if bp["triangles_with_zero_texels"] != 0 or bp["unbaked_3d_area_ratio"] != 0.0:
            ok = False
    check("bake res: covers full atlas at each fixed resolution", ok and covs == [64, 256, 1024],
          str(covs))
    check("bake res: covered texels grow with resolution", covs[0] < covs[1] < covs[2], str(covs))
    # squeezed UV island produces unbaked 3D area at fixed resolution
    ps = os.path.join(tmp, "color_squeezed.obj")
    two_quad_uv_obj(ps, 1e-7)
    ms = metrics_of(ps, resolution=32)
    bps = ms["bake_proxy"]
    check("bake res: squeezed UV leaves unbaked 3D area",
          bps["unbaked_3d_area_ratio"] > 0.4 and bps["triangles_with_zero_texels"] >= 2,
          "unbaked %s zero %s" % (bps["unbaked_3d_area_ratio"], bps["triangles_with_zero_texels"]))
    # overlapping UVs on two disjoint 3D triangles
    po = os.path.join(tmp, "overlap_uv.obj")
    verts = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1), (1, 0, 1), (0, 1, 1)]
    faces = [[0, 1, 2], [3, 4, 5]]
    face_uvs = [[(0.1, 0.1), (0.9, 0.1), (0.1, 0.9)],
                [(0.1, 0.1), (0.9, 0.1), (0.1, 0.9)]]
    write_faces_obj(po, verts, faces, face_uvs, face_normals=[[0, 0, 1], [0, 0, 1]])
    mo = metrics_of(po, resolution=32)
    bpo = mo["bake_proxy"]
    check("bake overlap: overlapping texels detected",
          bpo["overlapping_texels"] > 0 and bpo["covered_texels"] > 0, str(bpo))


def test_cli_reproducible_and_errors(tmp):
    p = os.path.join(tmp, "cli_plane.obj")
    write_plane_grid(p, 2, with_vn=True)
    out1 = os.path.join(tmp, "a.json")
    out2 = os.path.join(tmp, "b.json")
    cmd = [sys.executable, SCRIPT, p, "--resolution", "32", "--json"]
    r1 = subprocess.run(cmd + [out1], capture_output=True, text=True)
    r2 = subprocess.run(cmd + [out2], capture_output=True, text=True)
    check("cli: exit 0", r1.returncode == 0 and r2.returncode == 0,
          "rc %s/%s stderr %s" % (r1.returncode, r2.returncode, r1.stderr[:200]))
    ok_json = False
    if r1.returncode == 0 and r2.returncode == 0:
        t1 = open(out1, "r", encoding="utf-8").read()
        t2 = open(out2, "r", encoding="utf-8").read()
        d = json.loads(t1)
        stdout_d = json.loads(r1.stdout)
        required = ("tool", "version", "parameters", "mesh", "stretch",
                    "texel_density", "seams", "bake_proxy")
        ok_json = (t1 == t2 and stdout_d == d
                   and all(k in d for k in required)
                   and d["tool"] == "downstream_uvbake"
                   and d["bake_proxy"]["resolution"] == 32)
    check("cli: deterministic JSON file + stdout JSON with required sections", ok_json)
    # direct compute determinism
    d1 = json.dumps(du.compute_metrics(du.load_obj(p), resolution=24), sort_keys=True)
    d2 = json.dumps(du.compute_metrics(du.load_obj(p), resolution=24), sort_keys=True)
    check("compute: repeated calls byte-identical", d1 == d2)
    # error: OBJ without UVs
    pn = os.path.join(tmp, "no_uv.obj")
    with open(pn, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n")
    rn = subprocess.run([sys.executable, SCRIPT, pn], capture_output=True, text=True)
    check("cli: OBJ without UV exits 2 with message",
          rn.returncode == 2 and "UV" in rn.stderr, "rc %s err %s" % (rn.returncode, rn.stderr[:120]))
    # error: face with partial/missing vt reference
    pm = os.path.join(tmp, "missing_vt.obj")
    with open(pm, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("v 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\n")
        fh.write("f 1/1 2/2 3\n")
    rm = subprocess.run([sys.executable, SCRIPT, pm], capture_output=True, text=True)
    check("cli: faces without complete vt exit 2", rm.returncode == 2, "rc %s" % rm.returncode)
    # parse features: negative indices, duplicate closing vertex, v//vn
    pf = os.path.join(tmp, "parse_features.obj")
    with open(pf, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n")
        fh.write("vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n")
        fh.write("vn 0 0 1\n")
        fh.write("f -4/-4/-1 -3/-3/-1 -2/-2/-1 -1/-1/-1 -4/-4/-1\n")
    mf = metrics_of(pf, resolution=32)
    check("parse: negative indices + closing duplicate vertex",
          mf["mesh"]["faces"] == 1 and mf["mesh"]["uv_mapped_faces"] == 1
          and mf["stretch"]["triangles_valid"] == 2
          and approx(mf["stretch"]["global_area_ratio"], 1.0, 1e-9)
          and mf["bake_proxy"]["normal"]["source"] == "obj_vn",
          str(mf["mesh"]))


def main():
    tests = [
        test_plane_identity,
        test_analytic_affine_uv,
        test_uv_scaling_monotonic,
        test_uv_shear_monotonic,
        test_nonuniform_density_monotonic,
        test_seam_planar_split,
        test_seam_closed_loop,
        test_seam_cube_sharp_alignment,
        test_bake_normals,
        test_bake_color_refinement_and_resolution,
        test_cli_reproducible_and_errors,
    ]
    with tempfile.TemporaryDirectory(prefix="uvbake_test_") as tmp:
        for fn in tests:
            fn(tmp)
    print("passed %d / %d" % (len(_PASSED), len(_PASSED) + len(_FAILED)))
    if _FAILED:
        print("FAILED: " + ", ".join(_FAILED))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())