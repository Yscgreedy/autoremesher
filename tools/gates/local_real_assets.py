#!/usr/bin/env python3
"""Categorized local real-asset benchmark and regression gate.

Two acceptance tiers, on purpose:

  clean      Tier A -- the engineering target set for #131.  A case must hold the
             absolute floors in TIER_A_LIMITS *and* not regress against the
             committed baseline.  The floors come from #131 section 四 and are
             not derived from today's output, so a case that violates one is red
             until the algorithm improves; that red is the point.
  ai_stress  Tier B -- dirty AI input.  Only robustness is asserted: it must run,
             stay inside --max-seconds, and export zero non-manifold edges.
             Quality is measured and compared, never required.

  open / multimesh / textured / rigged select their own structural checks (see
  run_glb_case) plus the same wall-clock guard.

Run with --report-only to measure without failing (used to refresh the baseline),
and --update-baseline to rewrite it after an intentional change.
"""

import argparse
import importlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import time

# Read-only boundary conservation is reported alongside each case but never
# changes `ok` or the exit code (#236): bumping thresholds or treating a new
# opening as a regression belongs to a deliberate gate change, not this report.
TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)
import boundary_conservation  # noqa: E402

METRICS_DIR = os.path.join(TOOLS_DIR, "metrics")


def _import_metric_module(name: str):
    """Import a numpy-based read-only metric tool; raises ImportError if absent."""
    if METRICS_DIR not in sys.path:
        sys.path.insert(0, METRICS_DIR)
    if TOOLS_DIR not in sys.path:
        sys.path.insert(0, TOOLS_DIR)
    return importlib.import_module(name)

PARETO_RULES = [
    ("sym_rms_pct_diag", "lower", 0.02),
    ("hausdorff_pct_diag", "lower", 0.10),
    ("subd1_rms_pct_diag", "lower", 0.03),
    ("sj_neg_pct", "lower", 0.10),
    ("self_intersections", "lower", 0),
    ("non_manifold_edges", "lower", 0),
    ("angle_60_120_pct", "higher", 1.5),
    # #241: ring_closed_pct is a boundary proxy, not ring-flow quality.  It is
    # still recorded in the baseline for reference, but no longer gates a case.
    ("valence_max", "lower", 0),
]

# Tier A floors, taken from #131 section 四 (engineering acceptance targets), not
# from a snapshot of the current output: violating one keeps the case red until
# the algorithm changes.  The rest of the Tier A metrics -- RMS / Hausdorff /
# angle band -- are enforced as Pareto budgets against the committed baseline,
# because their absolute targets depend on the Phase 0 metric rework (bidirectional
# deviation, spiral rings vs anatomical rings) that has not landed yet.
TIER_A_LIMITS = [
    ("self_intersections", "lower", 0),
    ("sj_neg_pct", "lower", 0.0),
    ("valence_max_interior", "lower", 6),
    ("valence_above_six", "lower", 0),
    ("poles_pct", "lower", 4.0),
    ("budget_err_pct", "lower", 2.0),
    ("quad_ratio_pct", "higher", 99.5),
]

# Metrics that never fail a case but are printed as "distance from the floor" so
# progress is visible while a floor is still red.  These go through the same
# (metric, direction, limit) shape as TIER_A_LIMITS.
TIER_A_REPORTED = [
    ("sj_min", "higher", 0.0),
    ("self_intersections", "lower", 0),
    ("valence_max", "lower", 6),
    # #241: ring_closed_pct is deprecated; do not present its floor as a quality
    # target.  A real ring-flow metric gates only after it passes its own P0.
    ("angle_60_120_pct", "higher", 95.0),
    ("sym_rms_pct_diag", "lower", 0.05),
]

# Committed as tools/gates/baselines/local-real-assets.json so a fresh checkout
# compares against the same numbers without passing --check-baseline.
DEFAULT_BASELINE = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "gates",
    "baselines",
    "local-real-assets.json",
)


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


def boundary_conservation_summary(input_path: str, output_path: str) -> dict:
    """Read-only boundary conservation of one input/output pair, never gating."""
    if not os.path.isfile(output_path):
        return {"gating": False, "status": "skipped", "reason": "missing_output"}
    try:
        case = boundary_conservation.run_case(
            "local", input_path, output_path, "exact", "none", 2.0)
    except Exception as problem:  # a diagnostic must never break the benchmark
        return {"gating": False, "status": "error", "error": str(problem)}
    source = case["input"]
    target = case["output"]
    conservation = case["conservation"]
    return {
        "gating": False,
        "status": conservation["status"],
        "input_boundary_edges": source["boundary_edges"],
        "input_loop_walk_count": source["loop_walk_count"],
        "input_boundary_component_count": source["boundary_component_count"],
        "output_boundary_edges": target["boundary_edges"],
        "output_loop_walk_count": target["loop_walk_count"],
        "output_boundary_component_count": target["boundary_component_count"],
        "walk_delta": conservation["walk_delta"],
        "component_delta": conservation["component_delta"],
        "edge_delta": conservation["edge_delta"],
        "matched_rims": conservation["matched_rims"],
        "missing_rims": len(conservation["missing_rims"]),
        "missing_rim_indices": [row["rim"] for row in conservation["missing_rims"]],
        "new_loops": len(conservation["new_loops"]),
        "new_loop_indices": [row["loop"] for row in conservation["new_loops"]],
        "fragmented_rims": len(conservation["fragmented_rims"]),
        "merged_rims": len(conservation.get("merged_rims", [])),
        "merged_rim_indices": [row["rim"] for row in conservation.get("merged_rims", [])],
        "red_reasons": list(conservation["red_reasons"]),
        "warnings": list(conservation["warnings"]),
    }


def topology_invariants_summary(output_path: str) -> dict:
    """Read-only #263 topology health invariants; never gating."""
    base = {"gating": False, "tool": "topology_invariants"}
    if not os.path.isfile(output_path):
        return {**base, "status": "skipped", "reason": "missing_output"}
    try:
        tool = _import_metric_module("topology_invariants")
    except ImportError as problem:
        return {**base, "status": "skipped", "reason": "missing_dependency", "error": str(problem)}
    try:
        report = tool.measure(output_path, weld_mode="exact", expected_valence="4")
    except Exception as problem:  # a diagnostic must never break the benchmark
        return {**base, "status": "error", "error": str(problem)}
    poles = report.get("poles", {})
    spacing = poles.get("spacing", {})
    boundary = report.get("boundary", {})
    return {
        **base,
        "status": "ok",
        "weld": report.get("weld", {}).get("mode"),
        "duplicate_excess_vertices": report.get("duplicate_positions", {}).get("excess_vertices"),
        "degenerate_faces": report.get("degenerate_faces", {}).get("count"),
        "non_manifold_edges": report.get("edges", {}).get("non_manifold"),
        "non_manifold_vertices": report.get("non_manifold", {}).get("vertices"),
        "boundary_edges": boundary.get("edges"),
        "boundary_walks": boundary.get("walks"),
        "boundary_components": boundary.get("components"),
        "boundary_pinch_vertices": boundary.get("pinch_vertices"),
        "boundary_bowtie_vertices": boundary.get("bowtie_vertices"),
        "components": report.get("components", {}).get("count"),
        "poles_pct": (100.0 * poles["ratio"]) if poles.get("ratio") is not None else None,
        "poles_on_feature_or_boundary_pct": (
            100.0 * poles["on_feature_or_touching_boundary_ratio"]
            if poles.get("on_feature_or_touching_boundary_ratio") is not None else None),
        "pole_spacing_p50_edges": spacing.get("nearest_p50_edges"),
    }


def face_budget_summary(output_path: str) -> dict:
    """Read-only #262 face-budget allocation / effective-resolution summary; never gating."""
    base = {"gating": False, "tool": "face_budget"}
    if not output_path.lower().endswith(".obj"):
        return {**base, "status": "skipped", "reason": "non_obj_output"}
    if not os.path.isfile(output_path):
        return {**base, "status": "skipped", "reason": "missing_output"}
    try:
        tool = _import_metric_module("face_budget")
        mesh_metrics = _import_metric_module("mesh_metrics")
    except ImportError as problem:
        return {**base, "status": "skipped", "reason": "missing_dependency", "error": str(problem)}
    try:
        mesh = mesh_metrics.load_obj(output_path, quiet=True)
        report = tool.analyze(mesh, quiet=True)
    except Exception as problem:  # a diagnostic must never break the benchmark
        return {**base, "status": "error", "error": str(problem)}
    glob = report.get("global", {})
    sampling = glob.get("sampling", {})
    resolution = glob.get("effective_resolution", {})
    return {
        **base,
        "status": "ok",
        "region_face_ratios": glob.get("regions", {}).get("face_ratios", {}),
        "region_area_ratios": glob.get("regions", {}).get("area_ratios", {}),
        "sampling_verdict": sampling.get("verdict"),
        "under_sampled_ratio": sampling.get("under_sampled_ratio"),
        "over_sampled_ratio": sampling.get("over_sampled_ratio"),
        "quads_per_bbox_diagonal": resolution.get("quads_per_bbox_diagonal"),
        "curvature_angle_deg_per_quad_p50": resolution.get("curvature_angle_deg_per_quad_p50"),
    }


def downstream_proxy_summary(output_path: str, reference_path: str) -> dict:
    """Read-only #261 downstream task proxies (subd/deform/uvbake); never gating.

    Fixed lightweight settings keep the per-case cost bounded; the results are a
    diagnostic summary of existing tools, not new thresholds or baselines.
    """
    base = {"gating": False, "tool": "downstream_proxies"}
    if not output_path.lower().endswith(".obj") or not reference_path.lower().endswith(".obj"):
        return {**base, "status": "skipped", "reason": "non_obj_output"}
    if not os.path.isfile(output_path) or not os.path.isfile(reference_path):
        return {**base, "status": "skipped", "reason": "missing_output"}

    subd = {"gating": False, "tool": "downstream_subd"}
    try:
        tool = _import_metric_module("downstream_subd")
        report = tool.analyze_files(
            output_path, reference_path=reference_path, max_level=1,
            non_quad_policy="skip", samples_per_level=512, limit_depth=1)
        if not report.get("ok"):
            raise ValueError("tool returned ok=false")
        metrics = report.get("metrics", {})
        level = (metrics.get("levels") or [{}])[0]
        limit = metrics.get("limit", {})
        subd.update({
            "status": "ok",
            "schema": report.get("schema"),
            "settings": {"max_level": 1, "samples": 512, "limit_depth": 1},
            "subd1_deviation_rms_norm": level.get("deviation", {}).get("rms_norm"),
            "subd1_deviation_max_norm": level.get("deviation", {}).get("max_norm"),
            "subd1_normal_p95_deg": level.get("normal", {}).get("continuity", {}).get("p95_deg"),
            "limit_deviation_rms_norm": limit.get("deviation", {}).get("rms_norm"),
            "limit_volume_rel_drift": limit.get("volume", {}).get("rel_drift"),
        })
    except ImportError as problem:
        subd.update({"status": "skipped", "reason": "missing_dependency", "error": str(problem)})
    except Exception as problem:  # a diagnostic must never break the benchmark
        subd.update({"status": "error", "error": str(problem)})

    deform = {"gating": False, "tool": "downstream_deform"}
    try:
        tool = _import_metric_module("downstream_deform")
        args = tool.build_parser().parse_args(
            ["--obj", output_path, "--mode", "bend", "--angle-deg", "30"])
        report = tool.build_report(args)
        if not report.get("ok"):
            raise ValueError("tool returned ok=false")
        metrics = report.get("metrics", {})
        deform.update({
            "status": "ok",
            "schema": report.get("schema"),
            "pose": {"mode": "bend", "angle_deg": 30.0},
            "volume_change_pct": metrics.get("volume", {}).get("change_pct"),
            "area_change_pct": metrics.get("area", {}).get("change_pct"),
            "edge_stretch_p95": metrics.get("edge_stretch", {}).get("p95"),
            "quad_distortion_p95_deg": metrics.get("quad_distortion", {}).get("distortion_p95_deg"),
            "joint_collapse_pct": metrics.get("joint_collapse", {}).get("collapse_pct"),
        })
    except ImportError as problem:
        deform.update({"status": "skipped", "reason": "missing_dependency", "error": str(problem)})
    except Exception as problem:
        deform.update({"status": "error", "error": str(problem)})

    uvbake = {"gating": False, "tool": "downstream_uvbake"}
    try:
        tool = _import_metric_module("downstream_uvbake")
        mesh = tool.load_obj(output_path)
        report = tool.compute_metrics(mesh, resolution=256)
        metrics = report.get("metrics", report)
        stretch = metrics.get("stretch", {})
        bake = metrics.get("bake_proxy", {})
        uvbake.update({
            "status": "ok",
            "schema": report.get("schema"),
            "resolution": 256,
            "flipped_uv_triangles_pct": stretch.get("flipped_uv_triangles_pct"),
            "conformal_distortion_p95": stretch.get("conformal_distortion", {}).get("p95"),
            "atlas_coverage": bake.get("atlas_coverage"),
            "unbaked_3d_area_ratio": bake.get("unbaked_3d_area_ratio"),
            "bake_normal_angle_p95_deg": bake.get("normal", {}).get("angle_deg", {}).get("p95"),
        })
    except ImportError as problem:
        uvbake.update({"status": "skipped", "reason": "missing_dependency", "error": str(problem)})
    except Exception as problem:
        uvbake.update({"status": "error", "error": str(problem)})

    parts = (subd, deform, uvbake)
    statuses = [part.get("status") for part in parts]
    if all(status == "ok" for status in statuses):
        status = "ok"
    elif all(status == "skipped" for status in statuses):
        status = "skipped"
    elif any(status == "ok" for status in statuses):
        status = "partial"
    else:
        status = "error"
    result = {**base, "status": status, "subd": subd, "deform": deform, "uvbake": uvbake}
    if status == "skipped":
        result["reason"] = subd.get("reason", "skipped")
    return result


def readonly_diagnostics_summary(output_path: str, reference_path: str) -> dict:
    """Read-only #261/#262/#263 diagnostics summary; never changes ok or the exit code."""
    return {
        "gating": False,
        "topology_invariants": topology_invariants_summary(output_path),
        "face_budget": face_budget_summary(output_path),
        "downstream_proxies": downstream_proxy_summary(output_path, reference_path),
    }


def check_tier_a(row: dict) -> list:
    """Absolute Tier A floors; returns human-readable violations, empty when none."""
    failures = []
    for metric, direction, limit in TIER_A_LIMITS:
        value = row.get(metric)
        if value is None:
            failures.append(f"missing:{metric}")
        elif direction == "lower" and value > limit:
            failures.append(f"{metric}={value:.4g}>{limit:g}")
        elif direction == "higher" and value < limit:
            failures.append(f"{metric}={value:.4g}<{limit:g}")
    return failures


def run_obj_case(binary: str, asset: dict, in_path: str, target_quads: int, workdir: str,
                 max_seconds: float, diagnostics: bool = True) -> dict:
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
        "valence_max_interior": morph.get("valenceMaxInterior"),
        "valence_max_boundary": morph.get("valenceMaxBoundary"),
        "valence_above_six": morph.get("valenceAboveSix"),
        "poles_pct": morph.get("irregularVertexPct"),
        "ring_closed_pct": flow.get("ringClosedFacePct"),
        # #241: the explicit open-boundary ring metric. null on closed outputs;
        # boundary_edge_count == 0 is what makes the table print N/A (closed).
        "boundary_pierced_ring_pct": flow.get("boundaryPiercedRingPct"),
        "boundary_edge_count": flow.get("boundaryEdgeCount"),
        "boundary_loop_count": flow.get("boundaryLoopCount"),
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
    # Tier A floors are kept separate from robustness on purpose: "the run worked
    # and did not regress" and "the output meets the engineering target" are two
    # different questions, and only --acceptance turns the second into a failure.
    row["tierA"] = check_tier_a(row) if cat == "clean" else []
    row["boundary_conservation"] = boundary_conservation_summary(in_path, out_path)
    if diagnostics:
        row["readonly_diagnostics"] = readonly_diagnostics_summary(out_path, in_path)
    return row


def run_glb_case(binary: str, asset: dict, in_path: str, target_quads: int, workdir: str,
                 max_seconds: float, diagnostics: bool = True) -> dict:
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
    row["boundary_conservation"] = boundary_conservation_summary(in_path, out_path)
    if diagnostics:
        row["readonly_diagnostics"] = readonly_diagnostics_summary(out_path, in_path)
    return row


def print_floor_gaps(rows: list) -> None:
    """Print how far each Tier A case is from the floor, so progress is visible."""
    clean = [r for r in rows if r.get("tierA")]
    if not clean:
        return
    print("")
    print("Tier A floors still missed:")
    for r in clean:
        label = "%s@%d" % (r["name"], r["target_quads"])
        print("  " + label + ": " + ", ".join(r["tierA"]))


def print_boundary_conservation(rows: list) -> None:
    """Print the read-only per-case boundary report; it never changes the verdict."""
    measured = [r for r in rows if r.get("boundary_conservation")]
    if not measured:
        return
    print("")
    print("Boundary conservation (read-only, not gating):")
    for r in measured:
        report = r["boundary_conservation"]
        label = "%s@%d" % (r["name"], r["target_quads"])
        if report["status"] in ("error", "skipped"):
            print("  %s: %s %s" % (label, report["status"],
                                    report.get("error", report.get("reason", ""))))
            continue
        print("  %s: %s edges %d->%d walks %d->%d comps %d->%d "
              "missing=%d new=%d fragmented=%d merged=%d" % (
                  label, report["status"].upper(),
                  report["input_boundary_edges"], report["output_boundary_edges"],
                  report["input_loop_walk_count"], report["output_loop_walk_count"],
                  report["input_boundary_component_count"],
                  report["output_boundary_component_count"],
                  report["missing_rims"], report["new_loops"],
                  report["fragmented_rims"], report["merged_rims"]))


def _num(value, fmt: str) -> str:
    if value is None:
        return "n/a"
    try:
        return fmt % float(value)
    except (TypeError, ValueError):
        return "n/a"


def print_readonly_diagnostics(rows: list) -> None:
    """Print the read-only #261/#262/#263 summaries; they never change the verdict."""
    measured = [r for r in rows if r.get("readonly_diagnostics")]
    if not measured:
        return
    print("")
    print("Read-only diagnostics (#261/#262/#263, not gating):")
    for r in measured:
        label = "%s@%d" % (r["name"], r["target_quads"])
        diag = r["readonly_diagnostics"]
        topo = diag.get("topology_invariants", {})
        budget = diag.get("face_budget", {})
        proxy = diag.get("downstream_proxies", {})
        if topo.get("status") == "ok":
            topo_text = "topo ok dup=%s nm=%s bowtie=%s poles=%s%%" % (
                topo.get("duplicate_excess_vertices"), topo.get("non_manifold_edges"),
                topo.get("boundary_bowtie_vertices"), _num(topo.get("poles_pct"), "%.3f"))
        else:
            topo_text = "topo %s" % topo.get("status", "unknown")
        if budget.get("status") == "ok":
            ratios = budget.get("region_face_ratios", {})
            budget_text = "budget ok core=%s%% crease=%s%% curv=%s%% under=%s%% over=%s%%" % (
                _num(None if ratios.get("planar_core") is None else 100.0 * ratios.get("planar_core"), "%.1f"),
                _num(None if ratios.get("crease_junction") is None else 100.0 * ratios.get("crease_junction"), "%.1f"),
                _num(None if ratios.get("curvature") is None else 100.0 * ratios.get("curvature"), "%.1f"),
                _num(None if budget.get("under_sampled_ratio") is None else 100.0 * budget.get("under_sampled_ratio"), "%.1f"),
                _num(None if budget.get("over_sampled_ratio") is None else 100.0 * budget.get("over_sampled_ratio"), "%.1f"))
        else:
            budget_text = "budget %s" % budget.get("status", "unknown")
        if proxy.get("status") == "ok":
            subd = proxy.get("subd", {})
            deform = proxy.get("deform", {})
            uvbake = proxy.get("uvbake", {})
            proxy_text = "proxy ok subd1_rms=%s deform_vol=%s%% uv_flip=%s%%" % (
                _num(subd.get("subd1_deviation_rms_norm"), "%.5f"),
                _num(deform.get("volume_change_pct"), "%.2f"),
                _num(uvbake.get("flipped_uv_triangles_pct"), "%.2f"))
        else:
            proxy_text = "proxy %s" % proxy.get("status", "unknown")
        print("  %s: %s | %s | %s" % (label, topo_text, budget_text, proxy_text))


def print_table(rows: list) -> None:
    header = (
        f"{'Cat':<10} {'Case':<28} {'St':<4} {'Sec':>6} {'Quads':>6} "
        f"{'RMS%':>6} {'SJmin':>6} {'SI':>4} {'Vmax':>4} {'Pierced%':>12}  {'Detail'}"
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
        boundary_edges = r.get("boundary_edge_count", r.get("boundary_edges"))
        pierced = r.get("boundary_pierced_ring_pct")
        if boundary_edges == 0:
            pierced_text = f"{'N/A (closed)':>12}"
        elif pierced is None:
            pierced_text = f"{'n/a':>12}"
        else:
            pierced_text = f"{pierced:>11.1f}%"
        print(
            f"{r['category']:<10} {case:<28} {st:<4} {r['seconds']:>6.2f} "
            f"{quads} {rms} {sj} {si} {vmax} {pierced_text}  {r.get('note', '')}"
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
            # A case below its floor has no meaningful Pareto signal; the floor
            # violations are listed by main() instead of being counted twice.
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
    ap.add_argument("--check-baseline", help="Pareto baseline JSON (default tools/gates/baselines/local-real-assets.json)")
    ap.add_argument("--no-baseline", action="store_true", help="Skip the Pareto comparison entirely")
    ap.add_argument("--update-baseline", metavar="PATH", help="Write the current run as the Pareto baseline and exit 0")
    ap.add_argument("--report-only", action="store_true", help="Measure and print, never fail on a violation")
    ap.add_argument("--acceptance", action="store_true",
                    help="Also fail on the Tier A (#131) floors; by default the gate judges robustness and Pareto only")
    ap.add_argument("--max-seconds", type=float, default=45.0, help="Per-case wall-clock guard in seconds")
    ap.add_argument("--no-diagnostics", action="store_true",
                    help="Skip the read-only #261/#262/#263 diagnostic summaries (they never gate)")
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
                    rows.append(run_obj_case(args.bin, asset, in_path, tq, tmp, args.max_seconds,
                                             diagnostics=not args.no_diagnostics))
                else:
                    rows.append(run_glb_case(args.bin, asset, in_path, tq, tmp, args.max_seconds,
                                             diagnostics=not args.no_diagnostics))

    print_table(rows)
    print_floor_gaps(rows)
    print_boundary_conservation(rows)
    print_readonly_diagnostics(rows)
    if args.out:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8", newline="\n") as f:
            json.dump({"cases": rows}, f, indent=2)

    if args.update_baseline:
        path = args.update_baseline
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        # A baseline is a set of measurements, not a run log: the wall clock, the
        # exit status and the failure note would only add noise to every diff.
        volatile = ("seconds", "rc", "ok", "note", "boundary_conservation", "readonly_diagnostics")
        keep = [{k: v for k, v in r.items() if k not in volatile} for r in rows]
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            json.dump({"cases": keep}, f, indent=2)
        print(f"baseline written: {path}")
        return 0

    if args.report_only:
        return 0

    baseline = "" if args.no_baseline else (args.check_baseline or DEFAULT_BASELINE)
    rc = 0
    if baseline:
        if not os.path.isfile(baseline):
            print(f"missing baseline {baseline}; pass --update-baseline to create it", file=sys.stderr)
            return 2
        rc = compare_reports(baseline, rows)

    failing = [r for r in rows if not r.get("ok")]
    if failing:
        print(f"{len(failing)} case(s) failed the robustness checks:", file=sys.stderr)
        for r in failing:
            print(f"  {r['category']}:{r['name']}@{r['target_quads']}  {r.get('note', '')}", file=sys.stderr)
        rc = 1

    if args.acceptance:
        below = [r for r in rows if r.get("tierA")]
        if below:
            print(f"{len(below)} Tier A case(s) below the #131 floors:", file=sys.stderr)
            for r in below:
                print(f"  {r['name']}@{r['target_quads']}  {', '.join(r['tierA'])}", file=sys.stderr)
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
