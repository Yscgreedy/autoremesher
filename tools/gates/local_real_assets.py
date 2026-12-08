#!/usr/bin/env python3
"""Categorized local real-asset benchmark and regression gate."""

import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
import time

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


def read_glb_json(path: str) -> dict:
    with open(path, "rb") as f:
        header = f.read(12)
        if len(header) < 12:
            raise ValueError(f"{path}: truncated GLB header")
        magic, version, _ = struct.unpack("<4sII", header)
        if magic != b"glTF" or version != 2:
            raise ValueError(f"{path}: invalid GLB header")
        json_len, json_type = struct.unpack("<II", f.read(8))
        if json_type != 0x4E4F534A:
            raise ValueError(f"{path}: missing JSON chunk")
        return json.loads(f.read(json_len).decode("utf-8"))


def parse_result_event(stdout: str):
    result = None
    for line in stdout.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            ev = json.loads(line)
        except json.JSONDecodeError:
            continue
        if ev.get("type") == "result":
            result = ev
    return result


def run_obj_case(binary: str, asset: dict, in_path: str, target_quads: int, workdir: str, max_seconds: float) -> dict:
    cat = asset["category"]
    name = asset["id"]
    out_path = os.path.join(workdir, f"{name}_{target_quads}.obj")
    cmd = [
        binary,
        "--input", in_path,
        "--output", out_path,
        "--target-quads", str(target_quads),
        "--preset", asset.get("preset", "organic"),
        "--json",
        "--quiet",
    ]
    if cat in ("clean", "ai_stress"):
        cmd.append("--deviation")

    t0 = time.monotonic()
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    elapsed = time.monotonic() - t0
    result = parse_result_event(proc.stdout)

    row = {
        "name": name,
        "category": cat,
        "target_quads": target_quads,
        "ok": False,
        "rc": proc.returncode,
        "seconds": result.get("seconds", elapsed) if result else elapsed,
    }
    if proc.returncode != 0 or result is None:
        row["note"] = f"exit={proc.returncode} no_result"
        return row

    dev = result.get("deviation", {})
    morph = result.get("morph", {})
    flow = result.get("flow", {})
    topo = result.get("topology", {}).get("exported", {})
    row.update({
        "quads": morph.get("quads", result.get("quads", 0)),
        "quad_ratio_pct": morph.get("quadRatioPct", 0.0),
        "budget_err_pct": morph.get("budgetErrPct", 0.0),
        "sym_rms_pct_diag": dev.get("symmetricRmsPctDiag", dev.get("rmsPctDiag")),
        "hausdorff_pct_diag": dev.get("hausdorffPctDiag", dev.get("maxPctDiag")),
        "normal_p95_deg": dev.get("normalP95Deg"),
        "subd1_rms_pct_diag": dev.get("subd1RmsPctDiag"),
        "sj_min": morph.get("scaledJacobianMin"),
        "sj_neg_pct": morph.get("scaledJacobianNegativePct"),
        "angle_60_120_pct": morph.get("quadAngleWithin60To120Pct"),
        "self_intersections": morph.get("selfIntersectingFaces"),
        "non_manifold_edges": topo.get("nonManifoldEdges", 0),
        "boundary_edges": topo.get("boundaryEdges", 0),
        "valence_max": morph.get("valenceMax"),
        "poles_pct": morph.get("irregularVertexPct"),
        "ring_closed_pct": flow.get("ringClosedFacePct"),
    })

    failures = []
    if row["quads"] <= 0:
        failures.append("quads==0")
    if row["non_manifold_edges"] != 0:
        failures.append(f"nonManifold={row['non_manifold_edges']}")
    if row["seconds"] > max_seconds:
        failures.append(f"slow({row['seconds']:.1f}s>{max_seconds:.1f}s)")
    row["ok"] = len(failures) == 0
    row["note"] = ", ".join(failures) if failures else "ok"
    return row


def run_glb_case(binary: str, asset: dict, in_path: str, target_quads: int, workdir: str, max_seconds: float) -> dict:
    cat = asset["category"]
    name = asset["id"]
    out_path = os.path.join(workdir, f"{name}_{target_quads}.glb")
    cmd = [
        binary,
        "--input", in_path,
        "--output", out_path,
        "--target-quads", str(target_quads),
        "--preset", asset.get("preset", "organic"),
        "--quiet",
    ]
    if cat == "textured":
        cmd.extend(["--bake-textures", "--bake-normal", "--bake-res", "512"])

    t0 = time.monotonic()
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    elapsed = time.monotonic() - t0

    row = {
        "name": name,
        "category": cat,
        "target_quads": target_quads,
        "ok": False,
        "rc": proc.returncode,
        "seconds": elapsed,
    }
    if proc.returncode != 0 or not os.path.isfile(out_path):
        row["note"] = f"exit={proc.returncode} missing_out"
        return row

    gltf = read_glb_json(out_path)
    accs = gltf.get("accessors", [])
    out_meshes = len(gltf.get("meshes", []))
    out_tris = 0
    has_skin_attrs = False
    for m in gltf.get("meshes", []):
        for pr in m.get("primitives", []):
            attrs = pr.get("attributes", {})
            if "JOINTS_0" in attrs and "WEIGHTS_0" in attrs:
                has_skin_attrs = True
            if "indices" in pr:
                out_tris += accs[pr["indices"]]["count"] // 3
            elif "POSITION" in attrs:
                out_tris += accs[attrs["POSITION"]]["count"] // 3

    out_images = len(gltf.get("images", []))
    out_skins = len(gltf.get("skins", []))
    out_anims = len(gltf.get("animations", []))
    has_base_tex = any(
        isinstance(m.get("pbrMetallicRoughness"), dict)
        and "baseColorTexture" in m["pbrMetallicRoughness"]
        for m in gltf.get("materials", [])
    )

    row.update({
        "meshes": out_meshes,
        "output_triangles": out_tris,
        "images": out_images,
        "skins": out_skins,
        "animations": out_anims,
    })

    failures = []
    if out_tris <= 0:
        failures.append("tris==0")
    if cat == "multimesh" and out_meshes != asset.get("meshes", out_meshes):
        failures.append(f"meshes={out_meshes}!={asset.get('meshes')}")
    if cat == "textured":
        if out_images < 1:
            failures.append("images==0")
        if not has_base_tex:
            failures.append("no_baseColorTexture")
    if cat == "rigged":
        if out_skins < 1:
            failures.append("skins==0")
        if out_anims < 1:
            failures.append("anims==0")
        if not has_skin_attrs:
            failures.append("no_JOINTS_0/WEIGHTS_0")
    if elapsed > max_seconds:
        failures.append(f"slow({elapsed:.1f}s>{max_seconds:.1f}s)")

    row["ok"] = len(failures) == 0
    if row["ok"]:
        if cat == "multimesh":
            row["note"] = f"meshes={out_meshes} tris={out_tris}"
        elif cat == "textured":
            row["note"] = f"imgs={out_images} tris={out_tris}"
        elif cat == "rigged":
            row["note"] = f"skins={out_skins} anims={out_anims} tris={out_tris}"
        else:
            row["note"] = "ok"
    else:
        row["note"] = ", ".join(failures)
    return row


def print_table(rows: list) -> None:
    header = (
        f"{'Cat':<10} {'Case':<28} {'St':<4} {'Sec':>6} {'Quads':>6} "
        f"{'RMS%':>6} {'SJmin':>6} {'SI':>4} {'Vmax':>4}  {'Detail'}"
    )
    print(header)
    print("-" * len(header))
    for r in rows:
        st = "PASS" if r.get("ok") else "FAIL"
        case = f"{r['name']}@{r['target_quads']}"
        quads = f"{r['quads']:>6d}" if r.get("quads") is not None else "   n/a"
        rms = f"{r['sym_rms_pct_diag']:>6.3f}" if r.get("sym_rms_pct_diag") is not None else "   n/a"
        sj = f"{r['sj_min']:>6.3f}" if r.get("sj_min") is not None else "   n/a"
        si = f"{r['self_intersections']:>4d}" if r.get("self_intersections") is not None else " n/a"
        vmax = f"{r['valence_max']:>4d}" if r.get("valence_max") is not None else " n/a"
        print(
            f"{r['category']:<10} {case:<28} {st:<4} {r['seconds']:>6.2f} "
            f"{quads} {rms} {sj} {si} {vmax}  {r.get('note', '')}"
        )


def compare_reports(base_path: str, curr_cases: list) -> int:
    with open(base_path, encoding="utf-8") as f:
        base = {f"{r['category']}:{r['name']}@{r['target_quads']}": r for r in json.load(f)["cases"]}
    curr = {f"{r['category']}:{r['name']}@{r['target_quads']}": r for r in curr_cases}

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


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", default="build/cli/dist/autoremesher.exe", help="Path to autoremesher binary")
    ap.add_argument("--assets-dir", default="build/local-assets", help="Path to organized local assets dir")
    ap.add_argument("--suite", default="all", choices=["clean", "ai_stress", "open", "multimesh", "textured", "rigged", "all"])
    ap.add_argument("--out", help="Optional JSON report output path")
    ap.add_argument("--check-baseline", help="Optional Pareto baseline JSON to compare against")
    ap.add_argument("--max-seconds", type=float, default=45.0, help="Per-case wall-clock guard in seconds")
    args = ap.parse_args()

    manifest_path = os.path.join(args.assets_dir, "manifest.json")
    if not os.path.isfile(manifest_path):
        print(f"missing {manifest_path}; run python tools/fetch_local_assets.py first", file=sys.stderr)
        return 2

    with open(manifest_path, encoding="utf-8") as f:
        manifest = json.load(f)

    assets = [
        a for a in manifest.get("assets", [])
        if args.suite == "all" or a["category"] == args.suite
    ]
    if not assets:
        print(f"no assets matched suite '{args.suite}'", file=sys.stderr)
        return 2

    rows = []
    with tempfile.TemporaryDirectory(prefix="ar_local_assets_") as tmp:
        for asset in assets:
            in_path = os.path.join(args.assets_dir, asset["path"])
            for tq in asset.get("targets", [2000]):
                if asset["category"] in ("clean", "ai_stress", "open"):
                    rows.append(run_obj_case(args.bin, asset, in_path, tq, tmp, args.max_seconds))
                else:
                    rows.append(run_glb_case(args.bin, asset, in_path, tq, tmp, args.max_seconds))

    print_table(rows)
    if args.out:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8") as f:
            json.dump({"cases": rows}, f, indent=2)

    if not all(r.get("ok") for r in rows):
        return 1
    if args.check_baseline:
        return compare_reports(args.check_baseline, rows)
    return 0


if __name__ == "__main__":
    sys.exit(main())
