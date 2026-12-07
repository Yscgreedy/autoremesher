#!/usr/bin/env python3
"""Engineering quality benchmark & Pareto regression gate (Phase 0, #132).

Evaluates AutoRemesher on multi-category engineering geometry using the upgraded
core metrics (bidirectional Hausdorff/RMS, normal deviation, volume error,
Scaled Jacobian, interior corner angles, exact self-intersections, adjacent pole
clustering, spiral rings, and crease tangential alignment) WITHOUT locking
cross-version SHA-256 hashes.

Usage:
  python3 tools/metrics/engineering_bench.py --bin build/cli/dist/autoremesher --out bench.json
  python3 tools/metrics/engineering_bench.py --bin build/cli/dist/autoremesher --input-dir path/to/models --out bench.json
  python3 tools/metrics/engineering_bench.py --compare baseline.json current.json
"""

import argparse
import json
import math
import os
import subprocess
import sys
import tempfile


def write_obj(path, verts, faces):
    with open(path, "w", encoding="utf-8") as f:
        for v in verts:
            f.write(f"v {v[0]:.8f} {v[1]:.8f} {v[2]:.8f}\n")
        for face in faces:
            f.write("f " + " ".join(str(i + 1) for i in face) + "\n")


def make_beveled_box(path):
    """Hard-surface box subdivided on faces with crisp 90-degree edges."""
    verts = []
    faces = []
    n = 6

    def add_face(origin, u_vec, v_vec):
        base = len(verts)
        for j in range(n + 1):
            for i in range(n + 1):
                u = i / n
                v = j / n
                verts.append((
                    origin[0] + u * u_vec[0] + v * v_vec[0],
                    origin[1] + u * u_vec[1] + v * v_vec[1],
                    origin[2] + u * u_vec[2] + v * v_vec[2],
                ))
        for j in range(n):
            for i in range(n):
                a = base + j * (n + 1) + i
                b = a + 1
                c = a + (n + 1) + 1
                d = a + (n + 1)
                faces.append((a, b, c))
                faces.append((a, c, d))

    add_face((-1, -1, 1), (2, 0, 0), (0, 2, 0))
    add_face((1, -1, -1), (-2, 0, 0), (0, 2, 0))
    add_face((1, -1, 1), (0, 0, -2), (0, 2, 0))
    add_face((-1, -1, -1), (0, 0, 2), (0, 2, 0))
    add_face((-1, 1, 1), (2, 0, 0), (0, 0, -2))
    add_face((-1, -1, -1), (2, 0, 0), (0, 0, 2))

    # Weld identical vertices so topology is watertight.
    vmap = {}
    wverts = []
    remap = []
    for v in verts:
        key = (round(v[0], 6), round(v[1], 6), round(v[2], 6))
        if key not in vmap:
            vmap[key] = len(wverts)
            wverts.append(v)
        remap.append(vmap[key])
    wfaces = [(remap[a], remap[b], remap[c]) for a, b, c in faces]
    write_obj(path, wverts, wfaces)


def make_torus(path, nu=48, nv=24, R=1.0, r=0.35):
    """Smooth genus-1 organic torus."""
    verts = []
    faces = []
    for i in range(nu):
        theta = 2.0 * math.pi * i / nu
        ct, st = math.cos(theta), math.sin(theta)
        for j in range(nv):
            phi = 2.0 * math.pi * j / nv
            cp, sp = math.cos(phi), math.sin(phi)
            verts.append(((R + r * cp) * ct, r * sp, (R + r * cp) * st))
    for i in range(nu):
        ni = (i + 1) % nu
        for j in range(nv):
            nj = (j + 1) % nv
            a = i * nv + j
            b = ni * nv + j
            c = ni * nv + nj
            d = i * nv + nj
            faces.append((a, b, c))
            faces.append((a, c, d))
    write_obj(path, verts, faces)


def make_open_shell(path, nx=24, ny=24):
    """Curved thin-walled open saddle patch (tests open boundary + twist)."""
    verts = []
    faces = []
    for j in range(ny + 1):
        for i in range(nx + 1):
            x = -1.0 + 2.0 * i / nx
            y = -1.0 + 2.0 * j / ny
            z = 0.25 * (x * x - y * y) + 0.12 * math.sin(math.pi * x) * math.cos(math.pi * y)
            verts.append((x, y, z))
    for j in range(ny):
        for i in range(nx):
            a = j * (nx + 1) + i
            b = a + 1
            c = a + (nx + 1) + 1
            d = a + (nx + 1)
            faces.append((a, b, c))
            faces.append((a, c, d))
    write_obj(path, verts, faces)


def make_noisy_sphere(path, nu=36, nv=18):
    """Subdivided sphere with deterministic high-frequency scan-like noise."""
    verts = [(0.0, 1.0, 0.0)]
    for j in range(1, nv):
        phi = math.pi * j / nv
        sp, cp = math.sin(phi), math.cos(phi)
        for i in range(nu):
            theta = 2.0 * math.pi * i / nu
            noise = 0.015 * math.sin(7.0 * theta) * math.cos(5.0 * phi)
            rad = 1.0 + noise
            verts.append((rad * sp * math.cos(theta), rad * cp, rad * sp * math.sin(theta)))
    south = len(verts)
    verts.append((0.0, -1.0, 0.0))

    faces = []
    for i in range(nu):
        ni = (i + 1) % nu
        faces.append((0, 1 + ni, 1 + i))
    for j in range(nv - 2):
        row0 = 1 + j * nu
        row1 = row0 + nu
        for i in range(nu):
            ni = (i + 1) % nu
            faces.append((row0 + i, row0 + ni, row1 + ni))
            faces.append((row0 + i, row1 + ni, row1 + i))
    last = 1 + (nv - 2) * nu
    for i in range(nu):
        ni = (i + 1) % nu
        faces.append((last + i, last + ni, south))
    write_obj(path, verts, faces)


def run_case(binary, name, input_path, target_quads, extra_args, workdir):
    out_path = os.path.join(workdir, f"{name}_{target_quads}.obj")
    cmd = [
        binary,
        "--input", input_path,
        "--output", out_path,
        "--target-quads", str(target_quads),
        "--deviation",
        "--json",
        "--quiet",
    ] + extra_args
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    result = None
    for line in proc.stdout.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        ev = json.loads(line)
        if ev.get("type") == "result":
            result = ev
    if proc.returncode != 0 or result is None:
        return {"name": name, "target_quads": target_quads, "ok": False, "rc": proc.returncode, "stderr": proc.stderr[-500:]}

    dev = result.get("deviation", {})
    morph = result.get("morph", {})
    flow = result.get("flow", {})
    topo = result.get("topology", {}).get("exported", {})
    return {
        "name": name,
        "target_quads": target_quads,
        "ok": True,
        "quads": morph.get("quads", 0),
        "quad_ratio_pct": morph.get("quadRatioPct", 0.0),
        "budget_err_pct": morph.get("budgetErrPct", 0.0),
        "sym_rms_pct_diag": dev.get("symmetricRmsPctDiag", dev.get("rmsPctDiag", 0.0)),
        "hausdorff_pct_diag": dev.get("hausdorffPctDiag", dev.get("maxPctDiag", 0.0)),
        "normal_p95_deg": dev.get("normalP95Deg"),
        "volume_err_pct": dev.get("volumeErrorPct"),
        "subd1_rms_pct_diag": dev.get("subd1RmsPctDiag"),
        "sj_min": morph.get("scaledJacobianMin", 0.0),
        "sj_p05": morph.get("scaledJacobianP05", 0.0),
        "sj_neg_pct": morph.get("scaledJacobianNegativePct", 0.0),
        "angle_60_120_pct": morph.get("quadAngleWithin60To120Pct", 0.0),
        "aspect_p95": morph.get("quadAspectP95", 0.0),
        "twist_p95_deg": morph.get("quadTwistP95Deg", 0.0),
        "self_intersections": morph.get("selfIntersectingFaces", 0),
        "non_manifold_edges": topo.get("nonManifoldEdges", 0),
        "valence_max": morph.get("valenceMax", 0),
        "poles_pct": morph.get("irregularVertexPct", 0.0),
        "adj_pole_ratio": morph.get("adjacentPoleRatio", 0.0),
        "ring_closed_pct": flow.get("ringClosedFacePct", 0.0),
        "spiral_ring_pct": flow.get("spiralRingFacePct", 0.0),
        "crease_cov_pct": flow.get("creaseCoveragePct"),
        "crease_align_within15_pct": flow.get("creaseAlignWithin15Pct"),
        "seconds": result.get("seconds", 0.0),
    }


def print_table(rows):
    header = (
        f"{'Case':<20} {'Quads':>6} {'RMS%':>6} {'Haus%':>6} {'Norm95':>6} "
        f"{'SJmin':>6} {'SJ<0%':>6} {'Ang%':>6} {'SI':>3} {'Vmax':>4} "
        f"{'Pole%':>6} {'AdjP':>5} {'Ring%':>6} {'Spir%':>6}"
    )
    print(header)
    print("-" * len(header))
    for r in rows:
        if not r.get("ok"):
            print(f"{r['name']:<20} FAILED rc={r.get('rc')}")
            continue
        norm_s = f"{r['normal_p95_deg']:6.1f}" if r.get("normal_p95_deg") is not None else "   n/a"
        print(
            f"{r['name'] + '@' + str(r['target_quads']):<20} "
            f"{r['quads']:>6d} {r['sym_rms_pct_diag']:>6.3f} {r['hausdorff_pct_diag']:>6.3f} {norm_s} "
            f"{r['sj_min']:>6.3f} {r['sj_neg_pct']:>6.2f} {r['angle_60_120_pct']:>6.1f} "
            f"{r['self_intersections']:>3d} {r['valence_max']:>4d} "
            f"{r['poles_pct']:>6.2f} {r['adj_pole_ratio']:>5.2f} "
            f"{r['ring_closed_pct']:>6.1f} {r['spiral_ring_pct']:>6.1f}"
        )


# Pareto regression checks: (metric_key, direction, tolerance)
# direction = "lower" means higher than baseline + tol is a regression;
# direction = "higher" means lower than baseline - tol is a regression.
PARETO_RULES = [
    ("sym_rms_pct_diag", "lower", 0.02),
    ("hausdorff_pct_diag", "lower", 0.10),
    ("subd1_rms_pct_diag", "lower", 0.03),
    ("sj_neg_pct", "lower", 0.10),
    ("self_intersections", "lower", 0),
    ("non_manifold_edges", "lower", 0),
    ("angle_60_120_pct", "higher", 1.5),
    ("ring_closed_pct", "higher", 2.0),
    ("valence_max", "lower", 0),
]


def compare_reports(base_path, curr_path):
    with open(base_path, encoding="utf-8") as f:
        base = {f"{r['name']}@{r['target_quads']}": r for r in json.load(f)["cases"]}
    if isinstance(curr_path, dict):
        curr = {f"{r['name']}@{r['target_quads']}": r for r in curr_path["cases"]}
    else:
        with open(curr_path, encoding="utf-8") as f:
            curr = {f"{r['name']}@{r['target_quads']}": r for r in json.load(f)["cases"]}

    regressions = []
    improvements = []
    for key, c in curr.items():
        if key not in base:
            continue
        b = base[key]
        if not c.get("ok"):
            regressions.append(f"{key}: FAILED")
            continue
        for metric, direction, tol in PARETO_RULES:
            bv, cv = b.get(metric), c.get(metric)
            if bv is None or cv is None:
                continue
            if direction == "lower":
                if cv > bv + tol:
                    regressions.append(f"{key}.{metric}: {bv} -> {cv} (worse, tol {tol})")
                elif cv < bv - tol:
                    improvements.append(f"{key}.{metric}: {bv} -> {cv} (better)")
            else:
                if cv < bv - tol:
                    regressions.append(f"{key}.{metric}: {bv} -> {cv} (worse, tol {tol})")
                elif cv > bv + tol:
                    improvements.append(f"{key}.{metric}: {bv} -> {cv} (better)")

    print(f"Pareto comparison: {len(improvements)} improvement(s), {len(regressions)} regression(s)")
    for line in improvements:
        print("  + " + line)
    for line in regressions:
        print("  - " + line)
    return 1 if regressions else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", help="Path to autoremesher binary")
    ap.add_argument("--input-dir", help="Optional directory of real .obj/.glb assets")
    ap.add_argument("--targets", default="1000,2000", help="Comma-separated target quad budgets")
    ap.add_argument("--out", help="Write JSON report to this path")
    ap.add_argument("--compare", nargs=2, metavar=("BASELINE", "CURRENT"), help="Pareto-compare two JSON reports")
    ap.add_argument("--check-baseline", metavar="BASELINE", help="Run benchmark and Pareto-compare against BASELINE")
    args = ap.parse_args()

    if args.compare:
        return compare_reports(args.compare[0], args.compare[1])
    if not args.bin:
        ap.error("--bin is required unless --compare is used")

    targets = [int(x.strip()) for x in args.targets.split(",") if x.strip()]
    rows = []
    with tempfile.TemporaryDirectory(prefix="ar_eng_bench_") as tmp:
        cases = []
        if args.input_dir:
            for fname in sorted(os.listdir(args.input_dir)):
                if fname.lower().endswith((".obj", ".glb")):
                    cases.append((os.path.splitext(fname)[0], os.path.join(args.input_dir, fname), []))
        else:
            p_box = os.path.join(tmp, "beveled_box.obj")
            p_torus = os.path.join(tmp, "torus_organic.obj")
            p_shell = os.path.join(tmp, "open_shell.obj")
            p_noisy = os.path.join(tmp, "noisy_sphere.obj")
            make_beveled_box(p_box)
            make_torus(p_torus)
            make_open_shell(p_shell)
            make_noisy_sphere(p_noisy)
            cases = [
                ("beveled_box", p_box, ["--preset", "hard-surface"]),
                ("torus_organic", p_torus, ["--preset", "organic"]),
                ("open_shell", p_shell, ["--preset", "organic"]),
                ("noisy_sphere", p_noisy, ["--preset", "organic"]),
            ]

        for name, path, extra in cases:
            for tq in targets:
                rows.append(run_case(args.bin, name, path, tq, extra, tmp))

    print_table(rows)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            json.dump({"cases": rows}, f, indent=2)
    if not all(r.get("ok") for r in rows):
        return 1
    if args.check_baseline:
        return compare_reports(args.check_baseline, {"cases": rows})
    return 0


if __name__ == "__main__":
    sys.exit(main())
