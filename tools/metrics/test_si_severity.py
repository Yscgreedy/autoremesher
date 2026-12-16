#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""si_severity 自检：合成夹具已知答案（numpy-only，无 pytest / 无外部资产依赖）。

运行:  python tools/metrics/test_si_severity.py
"""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import si_severity as si  # noqa: E402

_FAILED = []
_PASSED = []
_TMP = tempfile.TemporaryDirectory(prefix="si_severity_test_")
_TMPDIR = _TMP.name
_COUNTER = [0]


def check(name, cond, detail=""):
    if cond:
        _PASSED.append(name)
        print("PASS  %s" % name)
    else:
        _FAILED.append(name)
        print("FAIL  %s  %s" % (name, detail))


def approx(a, b, tol=1e-7):
    if a is None or b is None:
        return False
    return abs(float(a) - float(b)) <= tol


def write_obj(verts, faces, name=None):
    _COUNTER[0] += 1
    path = os.path.join(_TMPDIR, (name or ("fixture_%d" % _COUNTER[0])) + ".obj")
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("# si_severity synthetic fixture\n")
        for v in verts:
            fh.write("v %.17g %.17g %.17g\n" % (float(v[0]), float(v[1]), float(v[2])))
        for f in faces:
            fh.write("f " + " ".join(str(i + 1) for i in f) + "\n")
    return path


def analyze(verts, faces, name=None, **kw):
    path = write_obj(verts, faces, name=name)
    kw.setdefault("quiet", True)
    return si.analyze_obj(path, **kw)


# ---- shared fixtures ----
# Penetration fixture: big horizontal base triangle in z=0 and a vertical
# triangle crossing it. Its apex is fixed at z=+0.5; base edge at z=-d.
BASE = [(-5.0, -5.0, 0.0), (5.0, -5.0, 0.0), (0.0, 5.0, 0.0)]


def pen_mesh(d):
    verts = BASE + [(0.0, -1.0, -d), (0.0, 1.0, -d), (0.0, 0.0, 0.5)]
    return verts, [[0, 1, 2], [3, 4, 5]]


def torus_mesh(nu=32, nv=64, R=2.0, r=0.6):
    verts = []
    for i in range(nu):
        u = 2.0 * math.pi * i / nu
        for j in range(nv):
            v = 2.0 * math.pi * j / nv
            verts.append((
                (R + r * math.cos(v)) * math.cos(u),
                (R + r * math.cos(v)) * math.sin(u),
                r * math.sin(v),
            ))
    faces = []
    for i in range(nu):
        for j in range(nv):
            a = i * nv + j
            b = ((i + 1) % nu) * nv + j
            c = ((i + 1) % nu) * nv + (j + 1) % nv
            d = i * nv + (j + 1) % nv
            faces.append([a, b, c, d])
    return verts, faces


def main():
    # 1. separated non-adjacent triangles -> no SI, no contact, null depth
    r = analyze([(0, 0, 0), (1, 0, 0), (0, 1, 0),
                 (10, 0, 0), (11, 0, 0), (10, 1, 0)],
                [[0, 1, 2], [3, 4, 5]], name="separated")
    check("separated: SI pair 0", r["counts"]["si_face_pair_count"] == 0, str(r["counts"]))
    check("separated: SI face 0", r["counts"]["si_face_count"] == 0)
    check("separated: contact 0", r["counts"]["contact_face_pair_count"] == 0)
    check("separated: depth max None", r["depth"]["max"] is None and r["depth"]["p95"] is None)
    check("separated: shells 2", r["shell"]["shell_count"] == 2, str(r["shell"]))

    # 2. vertex-on-face touching (distinct vertex indices) -> contact only
    r = analyze([(0, 0, 0), (2, 0, 0), (0, 2, 0),
                 (0.5, 0.5, 0.0), (1.5, 0.5, 1.0), (0.5, 1.5, 1.0)],
                [[0, 1, 2], [3, 4, 5]], name="touch_vertex")
    check("touch vertex: contact pair 1", r["counts"]["contact_face_pair_count"] == 1,
          str(r["counts"]))
    check("touch vertex: SI pair 0", r["counts"]["si_face_pair_count"] == 0)
    check("touch vertex: depth max None", r["depth"]["max"] is None)

    # 3. coplanar edge touch without shared indices -> contact only
    r = analyze([(0, 0, 0), (2, 0, 0), (0, 2, 0),
                 (2, 0, 0), (0, 2, 0), (2, 2, 0)],
                [[0, 1, 2], [3, 4, 5]], name="touch_coplanar_edge")
    check("touch coplanar edge: contact pair 1", r["counts"]["contact_face_pair_count"] == 1,
          str(r["counts"]))
    check("touch coplanar edge: SI pair 0", r["counts"]["si_face_pair_count"] == 0)

    # 4. transversal penetration
    verts, faces = pen_mesh(0.2)
    r = analyze(verts, faces, name="penetrate")
    c = r["counts"]
    check("penetrate: SI face pair 1", c["si_face_pair_count"] == 1, str(c))
    check("penetrate: SI face 2", c["si_face_count"] == 2)
    check("penetrate: penetrating pair 1", c["penetrating_face_pair_count"] == 1)
    check("penetrate: coplanar pair 0", c["coplanar_overlap_face_pair_count"] == 0)
    check("penetrate: contact 0", c["contact_face_pair_count"] == 0)
    check("penetrate: depth_abs == injected 0.2", approx(r["depth"]["max_abs"], 0.2, 1e-9),
          str(r["depth"]))
    diag = r["input"]["bbox"]["diagonal"]
    check("penetrate: depth %diag consistent", approx(r["depth"]["max"], 100.0 * 0.2 / diag, 1e-9),
          "%r vs %r" % (r["depth"]["max"], 100.0 * 0.2 / diag))
    check("penetrate: depth quantiles equal single pair",
          approx(r["depth"]["p50"], r["depth"]["max"], 1e-12)
          and approx(r["depth"]["p95"], r["depth"]["max"], 1e-12)
          and approx(r["depth"]["p99"], r["depth"]["max"], 1e-12))
    check("penetrate: cross-shell 1", r["shell"]["cross_shell_face_pair_count"] == 1
          and r["shell"]["same_shell_face_pair_count"] == 0, str(r["shell"]))
    b = r["boundary"]
    check("penetrate: 6 open boundary edges", b["open_boundary_edge_count"] == 6, str(b))
    check("penetrate: SI pairs adjacent to open boundary 1 (100%)",
          b["si_pairs_adjacent_to_open_boundary"] == 1
          and approx(b["si_pairs_adjacent_to_open_boundary_pct"], 100.0))
    check("penetrate: SI faces adjacent to open boundary 2 (100%)",
          b["si_faces_adjacent_to_open_boundary"] == 2
          and approx(b["si_faces_adjacent_to_open_boundary_pct"], 100.0))
    tp = r["top_pairs"][0]
    check("penetrate: top pair fields",
          tp["face_a"] == 0 and tp["face_b"] == 1 and tp["kind"] == "penetrating"
          and tp["same_shell"] is False and tp["tri_vertices_a"] == [0, 1, 2],
          str(tp))

    # 5. adjacency exclusion: shared edge/vertex/identical faces must not report SI
    r = analyze([(0, 0, 0), (1, 0, 0), (0, 1, 0)], [[0, 1, 2], [1, 0, 2]],
                name="shared_edge_identical")
    check("shared edge identical: no SI/contact",
          r["counts"]["si_face_pair_count"] == 0 and r["counts"]["contact_face_pair_count"] == 0,
          str(r["counts"]))
    # two adjacent quads folded to overlap geometrically; share 2 vertices (edge)
    r = analyze([(0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0)],
                [[0, 1, 2], [0, 1, 3]], name="shared_edge_overlap")
    check("shared edge overlapping: no SI/contact",
          r["counts"]["si_face_pair_count"] == 0 and r["counts"]["contact_face_pair_count"] == 0,
          str(r["counts"]))
    # triangles sharing only one vertex index, drawn overlapping in plane
    r = analyze([(0, 0, 0), (2, 0, 0), (0, 2, 0), (0.5, 0.5, 0), (1.5, 0.5, 0), (0.5, 1.5, 0)],
                [[0, 1, 2], [0, 3, 4], [0, 4, 5]], name="shared_vertex_only")
    check("shared vertex only: no SI",
          r["counts"]["si_face_pair_count"] == 0, str(r["counts"]))
    # fan triangulation of a quad: its two triangles share the diagonal
    r = analyze([(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)], [[0, 1, 2, 3]],
                name="quad_fan")
    check("quad fan: no SI/contact",
          r["counts"]["si_face_pair_count"] == 0 and r["counts"]["contact_face_pair_count"] == 0,
          str(r["counts"]))

    # 6. coplanar positive-area overlap -> SI as coplanar_overlap with depth 0
    r = analyze([(0, 0, 0), (2, 0, 0), (0, 2, 0),
                 (0.2, 0.2, 0), (1.5, 0.2, 0), (0.2, 1.5, 0)],
                [[0, 1, 2], [3, 4, 5]], name="coplanar_overlap")
    c = r["counts"]
    check("coplanar overlap: SI pair 1", c["si_face_pair_count"] == 1, str(c))
    check("coplanar overlap: counted coplanar", c["coplanar_overlap_face_pair_count"] == 1
          and c["penetrating_face_pair_count"] == 0, str(c))
    check("coplanar overlap: no penetration depth stats",
          r["depth"]["max"] is None and r["depth"]["max_abs"] is None,
          str(r["depth"]))
    check("coplanar overlap: top pair depth 0 and area > 0",
          approx(r["top_pairs"][0]["depth"], 0.0)
          and r["top_pairs"][0]["kind"] == "coplanar_overlap"
          and r["top_pairs"][0]["coplanar_overlap_area"] > 0.5,
          str(r["top_pairs"][0]))

    # The same narrow overlap cannot turn into contact by changing length units.
    # Drive the standalone entry point too, including the JSON count reported to scripts.
    for scale in (1e-4, 1.0, 1e3):
        for offset, overlap, contact in ((1.99, 1, 0), (2.0, 0, 1), (2.01, 0, 0)):
            vertices = [(0, 0, 0), (2, 0, 0), (0, 2, 0),
                        (offset, 0, 0), (offset + 2, 0, 0), (offset, 2, 0)]
            points = [tuple(x * scale for x in v) for v in vertices]
            path = write_obj(points, [[0, 1, 2], [3, 4, 5]], name="scaled_coplanar")
            proc = subprocess.run([sys.executable, os.path.join(HERE, "si_severity.py"), path, "--quiet"],
                                  text=True, capture_output=True, check=True)
            counts = json.loads(proc.stdout)["counts"]
            check("coplanar classification at scale %g and offset %g" % (scale, offset),
                  counts["coplanar_overlap_face_pair_count"] == overlap
                  and counts["contact_face_pair_count"] == contact, str(counts))

    # 7. face-level dedupe: two overlapping quads -> 1 face pair, 2 faces
    r = analyze([(0, 0, 0), (2, 0, 0), (2, 2, 0), (0, 2, 0),
                 (0.5, 0.5, 0), (1.5, 0.5, 0), (1.5, 1.5, 0), (0.5, 1.5, 0)],
                [[0, 1, 2, 3], [4, 5, 6, 7]], name="quad_overlap")
    c = r["counts"]
    check("quad overlap: face pair deduped to 1", c["si_face_pair_count"] == 1, str(c))
    check("quad overlap: SI faces 2", c["si_face_count"] == 2)
    check("quad overlap: triangle pairs > 1", c["si_triangle_pair_count"] >= 1, str(c))

    # 7b. AABB overlap but geometrically disjoint coplanar triangles (2-D SAT filters)
    r = analyze([(0, 0, 0), (1, 0, 0), (0, 1, 0),
                 (0.8, 0.8, 0), (1.8, 0.8, 0), (0.8, 1.8, 0)],
                [[0, 1, 2], [3, 4, 5]], name="coplanar_disjoint_aabb")
    check("coplanar disjoint AABB: filtered out",
          r["counts"]["non_adjacent_aabb_overlapping_pairs"] >= 1
          and r["counts"]["si_face_pair_count"] == 0
          and r["counts"]["contact_face_pair_count"] == 0,
          str(r["counts"]))

    # 7c. source face pair that is SI through some triangle pairs and touches through
    # others: SI face pair 1, contact face pair 0 (contact face pairs exclude SI pairs).
    cube_v = [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0),
              (-1, -1, 1), (1, -1, 1), (1, 1, -1), (-1, 1, -1)]
    cube_f = [[0, 1, 2, 3], [4, 5, 6, 7], [0, 1, 5, 4],
              [1, 2, 6, 5], [2, 3, 7, 6], [3, 0, 4, 7]]
    r = analyze(cube_v, cube_f, name="cube_pushed_top")
    check("cube pushed top: same-shell SI face pair 1",
          r["counts"]["si_face_pair_count"] == 1
          and r["shell"]["same_shell_face_pair_count"] == 1
          and r["shell"]["shell_count"] == 1, str(r["shell"]))
    check("cube pushed top: closed shell, contact face pair 0",
          r["boundary"]["open_boundary_edge_count"] == 0
          and r["counts"]["contact_face_pair_count"] == 0,
          str(r["counts"]))

    # 8. monotonic penetration-depth injection (d < fixed apex height 0.5)
    ds = [0.05, 0.1, 0.2, 0.3, 0.4]
    vals = []
    absvals = []
    pair_counts = []
    for d in ds:
        v, f = pen_mesh(d)
        rr = analyze(v, f, name="mono_%g" % d)
        vals.append(rr["depth"]["max"])
        absvals.append(rr["depth"]["max_abs"])
        pair_counts.append(rr["counts"]["si_face_pair_count"])
    check("monotonic: pair count constant 1", all(x == 1 for x in pair_counts), str(pair_counts))
    check("monotonic: depth %diag strictly increasing",
          all(vals[i] < vals[i + 1] for i in range(len(vals) - 1)),
          str(vals))
    check("monotonic: abs depth tracks injection",
          all(approx(absvals[i], ds[i], 1e-9) for i in range(len(ds))),
          str(absvals))

    # 9. same-shell detection on a closed triangular prism with tilted top
    bot = [(0.0, 0.0, 0.0), (2.0, 0.0, 0.0), (0.0, 2.0, 0.0)]
    top = [(0.0, 0.0, 0.2), (2.4, -0.2, -0.2), (-0.2, 2.4, 0.1)]
    r = analyze(bot + top,
                [[0, 1, 2], [3, 4, 5], [0, 1, 4, 3], [1, 2, 5, 4], [2, 0, 3, 5]],
                name="prism_same_shell")
    c = r["counts"]
    check("prism: same shell SI pair 1", c["si_face_pair_count"] == 1
          and r["shell"]["same_shell_face_pair_count"] == 1
          and r["shell"]["cross_shell_face_pair_count"] == 0, str(r["shell"]))
    check("prism: closed shell (0 open boundary)", r["boundary"]["open_boundary_edge_count"] == 0,
          str(r["boundary"]))
    check("prism: SI pairs adjacent boundary 0 (0%)",
          r["boundary"]["si_pairs_adjacent_to_open_boundary"] == 0
          and approx(r["boundary"]["si_pairs_adjacent_to_open_boundary_pct"], 0.0))
    check("prism: depth > 0", r["depth"]["max"] > 0.0, str(r["depth"]))

    # 10. degenerate triangle skipped, no crash
    r = analyze([(0, 0, 0), (1, 0, 0), (2, 0, 0), (0, 1, 0)],
                [[0, 1, 2], [0, 1, 3]], name="degenerate")
    check("degenerate: skipped count 1", r["input"]["degenerate_triangles_skipped"] == 1,
          str(r["input"]))
    check("degenerate: no SI", r["counts"]["si_face_pair_count"] == 0)

    # 11. 2k-face scale: 2048-quad torus + injected detached penetrating pair
    tv, tf = torus_mesh(32, 64)
    base_v = len(tv)
    # small crossing pair at the torus hole (origin); far from torus surface
    extra = [(-0.2, -0.2, 0.0), (0.2, -0.2, 0.0), (0.0, 0.2, 0.0),
             (0.0, -0.1, -0.1), (0.0, 0.1, -0.1), (0.0, 0.0, 0.1)]
    tv2 = tv + extra
    tf2 = tf + [[base_v, base_v + 1, base_v + 2], [base_v + 3, base_v + 4, base_v + 5]]
    t_start = time.perf_counter()
    r = analyze(tv2, tf2, name="torus_2k_injected")
    elapsed = time.perf_counter() - t_start
    c = r["counts"]
    check("2k faces: face count >= 2048", r["input"]["faces"] == 2050, str(r["input"]["faces"]))
    check("2k faces: triangles >= 4096", r["input"]["triangles_analyzed"] == 4096 + 2,
          str(r["input"]["triangles_analyzed"]))
    check("2k faces: detects injected pair only", c["si_face_pair_count"] == 1
          and c["si_face_count"] == 2 and c["contact_face_pair_count"] == 0, str(c))
    check("2k faces: injected pair cross-shell",
          r["shell"]["cross_shell_face_pair_count"] == 1, str(r["shell"]))
    check("2k faces: grid broadphase used",
          r["grid"]["grid_res"] >= 2 and r["grid"]["grid_assignments"] > 0,
          str(r["grid"]))
    check("2k faces: runtime < 15s", r["timing"]["analyze_seconds"] < 15.0,
          "analyze=%ss total=%.3fs" % (r["timing"]["analyze_seconds"], elapsed))
    print("      [2k] analyze_seconds=%s faces=%d tris=%d grid=%s" % (
        r["timing"]["analyze_seconds"], r["input"]["faces"],
        r["input"]["triangles_analyzed"], r["grid"]))

    # 12. determinism (timing excluded)
    v1, f1 = pen_mesh(0.25)
    ra = analyze(v1, f1, name="det_a", top=5)
    rb = analyze(v1, f1, name="det_b", top=5)
    ta = json.dumps({k: ra[k] for k in ("counts", "depth", "shell", "boundary", "top_pairs")},
                    sort_keys=True)
    tb = json.dumps({k: rb[k] for k in ("counts", "depth", "shell", "boundary", "top_pairs")},
                    sort_keys=True)
    check("determinism: stable report payload", ta == tb)
    check("report: schema keys present",
          all(k in ra for k in ("tool", "version", "input", "params", "definitions",
                                "counts", "depth", "shell", "boundary", "top_pairs",
                                "grid", "timing"))
          and all(k in ra["definitions"] for k in ("adjacency", "penetration_depth",
                                                   "contact", "shell", "open_boundary")))

    # 13. CLI: --json file + stdout JSON + exit code 2 for missing input
    cli_path = write_obj(v1, f1, name="cli_pen")
    out_json = os.path.join(_TMPDIR, "cli_out.json")
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    env["PYTHONIOENCODING"] = "utf-8"
    p = subprocess.run([sys.executable, os.path.join(HERE, "si_severity.py"),
                        cli_path, "--json", out_json, "--quiet", "--top", "3"],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    check("cli --json: exit 0 & file written", p.returncode == 0 and os.path.isfile(out_json),
          "rc=%d stderr=%s" % (p.returncode, p.stderr.decode("utf-8", "replace")[:300]))
    if os.path.isfile(out_json):
        with open(out_json, "r", encoding="utf-8") as fh:
            data = json.load(fh)
        check("cli --json: parsed SI pair 1",
              data.get("counts", {}).get("si_face_pair_count") == 1)
        check("cli --json: quiet stdout empty", p.stdout.strip() == b"", repr(p.stdout[:200]))
    p2 = subprocess.run([sys.executable, os.path.join(HERE, "si_severity.py"), cli_path],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    ok_stdout = False
    try:
        data2 = json.loads(p2.stdout.decode("utf-8"))
        ok_stdout = (p2.returncode == 0 and data2["counts"]["si_face_pair_count"] == 1)
    except Exception as exc:
        print("      stdout parse failed:", exc)
    check("cli stdout: pure JSON parseable", ok_stdout,
          "rc=%d stderr=%s" % (p2.returncode, p2.stderr.decode("utf-8", "replace")[:200]))
    p3 = subprocess.run([sys.executable, os.path.join(HERE, "si_severity.py"),
                         os.path.join(_TMPDIR, "does_not_exist.obj")],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    check("cli missing input: exit 2", p3.returncode == 2, "rc=%d" % p3.returncode)

    print("")
    print("passed %d / %d" % (len(_PASSED), len(_PASSED) + len(_FAILED)))
    if _FAILED:
        print("FAILED:")
        for name in _FAILED:
            print("  -", name)
        return 1
    return 0


if __name__ == "__main__":
    try:
        rc = main()
    finally:
        _TMP.cleanup()
    sys.exit(rc)
