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
import hashlib
import importlib
import json
import math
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

# Explicit nominations for the existing public profiles (including old downloads).
# Other fixtures may specify boundary_intent in the local asset manifest.
PUBLIC_PRESERVE_RIMS = {
    "horse_statue_01_welded@2000",
    "stanford-bunny@2000",
    "stanford-bunny@6000",
}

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


# #215's public 2k reproductions, not a new acceptance floor. The regular clean
# suite still includes the other manifest cases (including armadillo at 6k).
PUBLIC_SI_CASES = (
    "horse_statue_01_welded@2000",
    "fandisk@2000",
    "armadillo@2000",
)

SI_COUNTS = {
    "face_pairs": "siFacePairCount",
    "faces": "siFaceCount",
    "penetrating_pairs": "siPenetratingFacePairCount",
    "coplanar_overlap_pairs": "siCoplanarOverlapFacePairCount",
    "contact_pairs": "siContactFacePairCount",
    "same_shell_pairs": "siSameShellFacePairCount",
    "cross_shell_pairs": "siCrossShellFacePairCount",
    "same_shell_faces": "siSameShellFaceCount",
    "cross_shell_faces": "siCrossShellFaceCount",
}

SI_DEPTH = "max_penetration_depth_pct_diag"
SI_PARETO = ("face_pairs", "penetrating_pairs", "coplanar_overlap_pairs",
             "same_shell_pairs", "cross_shell_pairs", SI_DEPTH)


def case_id(asset, target):
    return f"{asset['id']}@{target}"


def select_cases(assets, assets_dir, requested):
    """Resolve exact requested cases before running anything; fail closed on ambiguity."""
    available = {}
    for asset in assets:
        source = os.path.join(assets_dir, asset["path"])
        for target in asset.get("targets", [2000]):
            key = case_id(asset, target)
            available.setdefault(key, []).append((asset, source, target))

    def unavailable(key):
        matches = available.get(key, [])
        if not matches:
            return "not in selected suite/manifest"
        if len(matches) > 1:
            return "ambiguous: multiple manifest entries"
        source = matches[0][1]
        if not os.path.isfile(source):
            return "missing file " + source
        if os.path.getsize(source) == 0:
            return "empty file " + source
        return None

    if not requested:
        public_missing = [(key, reason) for key in PUBLIC_SI_CASES if (reason := unavailable(key))]
        return [case for matches in available.values() for case in matches], public_missing

    problems = []
    seen = set()
    for key in requested:
        if key in seen:
            problems.append((key, "requested more than once"))
            continue
        seen.add(key)
        if reason := unavailable(key):
            problems.append((key, reason))
    if problems:
        return [], problems
    return [available[key][0] for key in requested], []


def sha256_file(path):
    """Hash input bytes without loading a large mesh into Python memory."""
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def input_provenance(asset, source, threads):
    return {
        "manifest_path": asset["path"],
        "input_sha256": sha256_file(source) if os.path.isfile(source) else None,
        "input_bytes": os.path.getsize(source) if os.path.isfile(source) else None,
        "preset": asset.get("preset", "organic"),
        "threads": threads,
    }


def si_severity_summary(morph: dict) -> dict:
    """Carry the CLI's native SI fields; never turn older binaries' missing SI into zero."""
    fields = {short: morph.get(field) for short, field in SI_COUNTS.items()}
    if "siMaxPenetrationDepthPct" in morph:
        fields[SI_DEPTH] = morph["siMaxPenetrationDepthPct"]
    return _validated_si(fields)


def _validated_si(fields: dict) -> dict:
    report = {"gating": False, "source": "cli:morph"}
    counts = {key: fields.get(key) for key in SI_COUNTS}
    depth = fields.get(SI_DEPTH)
    invalid = [SI_COUNTS[key] for key, value in counts.items() if type(value) is not int or value < 0]
    penetrating = counts["penetrating_pairs"]
    if SI_DEPTH not in fields or (depth is None) != (penetrating == 0):
        invalid.append("siMaxPenetrationDepthPct")
    elif depth is not None and (type(depth) not in (float, int) or not math.isfinite(depth) or depth <= 0):
        invalid.append("siMaxPenetrationDepthPct")
    if invalid:
        return {**report, "status": "unavailable", "invalid_or_missing": invalid}
    if (counts["face_pairs"] != penetrating + counts["coplanar_overlap_pairs"]
            or counts["face_pairs"] != counts["same_shell_pairs"] + counts["cross_shell_pairs"]):
        return {**report, "status": "unavailable", "reason": "inconsistent face-pair counts"}
    return {**report, "status": "ok", **counts, SI_DEPTH: depth}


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


def boundary_conservation_summary(input_path: str, output_path: str, source_fidelity=False) -> dict:
    """Retain legacy rim votes and report separate source-relative acceptance evidence."""
    if not os.path.isfile(output_path):
        return {"gating": False, "status": "skipped", "reason": "missing_output"}
    try:
        case = boundary_conservation.run_case(
            "local", input_path, output_path, "exact", "none", 2.0, source_fidelity=source_fidelity)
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
        **({"source_fidelity": case["source_fidelity"]} if source_fidelity else {}),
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
                 max_seconds: float, diagnostics: bool = True, threads=None,
                 si_severity: bool = False, provenance: bool = False) -> dict:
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
    if threads is not None:
        cmd.extend(["--threads", str(threads)])
    evidence = input_provenance(asset, in_path, threads) if provenance else None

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
        "measurement_complete": False,
    }
    if evidence is not None:
        row["provenance"] = evidence
    if proc.returncode != 0 or result is None:
        row["note"] = f"exit={proc.returncode} no_result"
        return row
    if not os.path.isfile(out_path) or os.path.getsize(out_path) == 0:
        row["note"] = f"exit={proc.returncode} missing_or_empty_output"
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

    row["measurement_complete"] = topo.get("faces", 0) > 0
    if evidence is not None:
        evidence["build"] = result.get("build")
        run_config = result.get("runConfig") or {}
        evidence["solver"] = run_config.get("solver")
        evidence["run_env"] = run_config.get("env")
    if si_severity:
        row["si_severity"] = si_severity_summary(morph)
        if row["si_severity"]["status"] == "ok":
            row["si_severity"]["mesh_faces"] = morph.get("faces")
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
    row["boundary_conservation"] = boundary_conservation_summary(
        in_path, out_path, source_fidelity=rim_intent(asset, target_quads)[0] != "observe")
    if diagnostics:
        row["readonly_diagnostics"] = readonly_diagnostics_summary(out_path, in_path)
    return row


def run_glb_case(binary: str, asset: dict, in_path: str, target_quads: int, workdir: str,
                 max_seconds: float, diagnostics: bool = True, threads=None, provenance: bool = False) -> dict:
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

    if threads is not None:
        cmd.extend(["--threads", str(threads)])
    evidence = input_provenance(asset, in_path, threads) if provenance else None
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
        "measurement_complete": False,
    }
    if evidence is not None:
        row["provenance"] = evidence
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

    row["measurement_complete"] = out_tris > 0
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
    row["boundary_conservation"] = boundary_conservation_summary(
        in_path, out_path, source_fidelity=rim_intent(asset, target_quads)[0] != "observe")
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


def _valid_rim_pass(report):
    count = report.get("input_rims")
    if type(count) is not int or count <= 0 or report.get("output_rims") != count:
        return False
    pairs = report.get("pairs")
    if not isinstance(pairs, list) or len(pairs) != count:
        return False
    scale = report.get("input_bbox_diagonal")
    if type(scale) not in (int, float) or not math.isfinite(scale) or scale <= 0:
        return False
    ids = {"input_rim": set(), "output_rim": set()}
    limits = boundary_conservation.rim_fidelity
    for pair in pairs:
        if not isinstance(pair, dict):
            return False
        for key, seen in ids.items():
            value = pair.get(key)
            if type(value) is not int or value in seen or not 0 <= value < count:
                return False
            seen.add(value)
        for direction in ("input_to_output", "output_to_input"):
            row = pair.get(direction)
            if not isinstance(row, dict) or row.get("meets_budget") is not True:
                return False
            for key, limit in (("p95_pct_input_diag", 100 * limits.P95_BUDGET),
                               ("sampled_max_pct_input_diag", 100 * limits.MAX_BUDGET)):
                value = row.get(key)
                if type(value) not in (int, float) or not math.isfinite(value) or not 0 <= value <= limit:
                    return False
    return True


def annotate_rim_policy(row, intent, reason, acceptance):
    """A declared preserve case cannot pass on missing, empty or ambiguous evidence."""
    if intent == "observe":
        return None
    boundary = row.get("boundary_conservation")
    if not isinstance(boundary, dict):
        boundary = row["boundary_conservation"] = {"gating": False, "status": "skipped"}
    result = boundary.get("source_fidelity")
    if not isinstance(result, dict):
        error = "invalid rim report" if "source_fidelity" in boundary else "missing rim report"
        result = boundary["source_fidelity"] = {"status": "unmeasured", "reasons": [error]}
    result.update(intent=intent, intent_reason=reason, gating=acceptance and intent == "preserve")
    if intent == "preserve":
        status = result.get("status")
        if status == "no_rims":
            result.update(status="unmeasured", reasons=["declared open-rim case contains no measurable rims"])
        elif status == "pass" and not _valid_rim_pass(result):
            result.update(status="unmeasured", reasons=["incomplete or invalid reciprocal rim measurements"])
        elif status not in ("pass", "fail", "ambiguous", "unmeasured") or not isinstance(result.get("reasons"), list):
            result.update(status="unmeasured", reasons=["invalid rim report"])
    return result


def rim_intent(asset, target):
    """Read the declared preservation policy; intentional repair is a separate lane."""
    nominated = asset["category"] == "clean" and case_id(asset, target) in PUBLIC_PRESERVE_RIMS
    default = "preserve" if nominated else "observe"
    intent = asset.get("boundary_intent", default)
    reason = asset.get("boundary_reason", "")
    if not isinstance(intent, str) or intent not in ("observe", "preserve", "repair"):
        raise ValueError(f"{asset['id']}: boundary_intent must be observe, preserve or repair")
    if intent == "preserve" and asset["category"] not in ("clean", "open"):
        raise ValueError(f"{asset['id']}: preserve-rim acceptance requires a clean or open asset")
    if not isinstance(reason, str) or (intent == "repair" and not reason.strip()):
        raise ValueError(f"{asset['id']}: intentional repair requires a nonempty boundary_reason")
    return intent, reason


def print_rim_fidelity(rows):
    """Separate the opt-in acceptance policy from the legacy proximity proxy."""
    nominated = [(r, r.get("boundary_conservation", {}).get("source_fidelity")) for r in rows]
    nominated = [(r, m) for r, m in nominated if m and m.get("intent") != "observe"]
    if not nominated:
        return
    print("\nSource rim fidelity (exact positional weld, both directions):")
    for row, metric in nominated:
        label = f"{row['name']}@{row['target_quads']}"
        intent = metric["intent"]
        status = metric["status"].upper()
        if intent == "repair":
            print(f"  {label}: intentional repair, not gated ({metric['intent_reason']}); measured {status}")
            continue
        scope = "acceptance" if metric["gating"] else "report only"
        print(f"  {label}: {status} ({scope}) {', '.join(metric['reasons'])}")


def _num(value, fmt: str) -> str:
    if value is None:
        return "n/a"
    try:
        return fmt % float(value)
    except (TypeError, ValueError):
        return "n/a"


def print_si_severity(rows: list, check: bool = False) -> None:
    """Print native measurements and distinguish an explicit relative check from the default report."""
    mode = "matched Pareto check" if check else "read-only, not gating"
    print(f"\nTier A self-intersection severity ({mode}):")
    for row in rows:
        if row["category"] != "clean":
            continue
        label = f"{row['name']}@{row['target_quads']}"
        si = row.get("si_severity")
        if not si or si.get("status") != "ok":
            detail = si or {"reason": row.get("note", "no result")}
            why = detail.get("reason") or ", ".join(detail.get("invalid_or_missing", []))
            print(f"  {label}: unavailable: {why}")
            continue
        depth = _num(si["max_penetration_depth_pct_diag"], "%.6f")
        print(f"  {label}: legacy faces={row['self_intersections']} | "
              f"{si['face_pairs']} pair(s), {si['faces']} face(s), "
              f"penetrating={si['penetrating_pairs']} coplanar={si['coplanar_overlap_pairs']} "
              f"contact={si['contact_pairs']} same shell={si['same_shell_pairs']} "
              f"cross shell={si['cross_shell_pairs']} max depth %diag={depth}")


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


def _si_comparison_row(row: dict) -> dict:
    if row.get("category") != "clean" or type(row.get("target_quads")) is not int:
        raise ValueError("expected a clean case with an integer quad target")
    if type(row.get("rc")) is not int or row["rc"] != 0:
        raise ValueError("missing or invalid CLI exit status; expected integer rc=0")
    if row.get("measurement_complete") is not True or row.get("ok") is not True:
        raise ValueError("incomplete measurement or failed robustness")
    for metric, _, _ in PARETO_RULES:
        value = row.get(metric)
        if type(value) not in (int, float) or not math.isfinite(value):
            raise ValueError(f"invalid or missing {metric}")
    if type(row["self_intersections"]) is not int or row["self_intersections"] < 0:
        raise ValueError("invalid legacy SI face count")
    si = row.get("si_severity")
    if not isinstance(si, dict) or si.get("status") != "ok" or si.get("source") != "cli:morph":
        raise ValueError("native SI severity unavailable")
    checked = _validated_si(si)
    if checked["status"] != "ok":
        raise ValueError("invalid native SI counts or depth")
    # A measured absence of penetrating pairs ranks below any positive depth.
    if checked[SI_DEPTH] is None:
        checked[SI_DEPTH] = 0.0
    return {**row, **{f"si.{metric}": checked[metric] for metric in SI_PARETO}}


def _check_si_pair(before: dict, after: dict) -> None:
    a, b = before.get("provenance"), after.get("provenance")
    if not isinstance(a, dict) or not isinstance(b, dict):
        raise ValueError("missing input provenance")
    for field in ("input_sha256", "preset", "threads", "run_env"):
        if a.get(field) is None or type(a[field]) is not type(b.get(field)) or a[field] != b[field]:
            raise ValueError(f"missing or mismatched {field}")
    solver_a, solver_b = a.get("solver"), b.get("solver")
    if not isinstance(solver_a, dict) or not isinstance(solver_b, dict):
        raise ValueError("missing solver settings")
    for field in ("name", "threads", "minSize", "pcgThreshold"):
        lhs, rhs = solver_a.get(field), solver_b.get(field)
        if lhs is None or type(lhs) is not type(rhs) or lhs != rhs:
            raise ValueError(f"missing or mismatched solver.{field}")


def compare_reports(base_path: str, curr_cases: list, check_si: bool = False) -> int:
    """Compare ordinary Pareto metrics and, on request, a complete matched native SI cohort."""
    def index(rows: list) -> dict:
        return {f"{r['category']}:{r['name']}@{r['target_quads']}": r for r in rows}

    with open(base_path, encoding="utf-8") as f:
        base_cases = json.load(f)["cases"]
    base, curr = index(base_cases), index(curr_cases)
    rules = PARETO_RULES
    if check_si:
        if not curr or base.keys() != curr.keys() or len(base) != len(base_cases) or len(curr) != len(curr_cases):
            print("SI check requires identical nonempty case sets without duplicates", file=sys.stderr)
            return 1
        for key in curr:
            try:
                _check_si_pair(base[key], curr[key])
                base[key] = _si_comparison_row(base[key])
                curr[key] = _si_comparison_row(curr[key])
            except ValueError as problem:
                print(f"{key}: cannot compare SI: {problem}", file=sys.stderr)
                return 1
        rules = PARETO_RULES + [(f"si.{metric}", "lower", 0) for metric in SI_PARETO]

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
        for metric, direction, tol in rules:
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
    ap.add_argument("--report-only", action="store_true",
                    help="Measure without quality failures; required cases still must run")
    ap.add_argument("--acceptance", action="store_true",
                    help="Also require Tier A floors and source fidelity for explicitly nominated preserve-rim cases")
    ap.add_argument("--max-seconds", type=float, default=45.0, help="Per-case wall-clock guard in seconds")
    ap.add_argument("--no-diagnostics", action="store_true",
                    help="Skip the read-only #261/#262/#263 diagnostic summaries (they never gate)")
    ap.add_argument("--case", action="append", default=[], metavar="ASSET@QUADS",
                    help="Run only this exact manifest case; repeat to require every listed case")
    ap.add_argument("--si-severity", action="store_true",
                    help="Report native SI severity for clean cases without changing the verdict")
    ap.add_argument("--check-si-severity", action="store_true",
                    help="Include native pair counts and penetration depth in a matched clean-case Pareto check")
    ap.add_argument("--threads", type=int, help="Pin the remesher worker count for comparable measurements")
    args = ap.parse_args()
    if args.threads is not None and args.threads < 1:
        ap.error("--threads must be positive")
    if args.update_baseline and (args.case or args.acceptance):
        ap.error("--update-baseline cannot be used with --case or --acceptance")

    if args.check_si_severity:
        if args.suite != "clean" or not args.case or not args.threads or not args.check_baseline:
            ap.error("--check-si-severity requires --suite clean, --case, --threads and --check-baseline")
        if args.report_only or args.no_baseline or args.update_baseline:
            ap.error("--check-si-severity cannot skip or replace the baseline comparison")
        if not os.path.isfile(args.check_baseline):
            ap.error(f"missing SI reference report {args.check_baseline}")
        if args.out and (os.path.realpath(args.out) == os.path.realpath(args.check_baseline)
                         or os.path.exists(args.out) and os.path.samefile(args.out, args.check_baseline)):
            ap.error("--out cannot overwrite the SI reference report")
        args.si_severity = True

    manifest_path = os.path.join(args.assets_dir, "manifest.json")
    if not os.path.isfile(manifest_path):
        print(f"missing {manifest_path}; run python tools/fetch_local_assets.py first", file=sys.stderr)
        return 2

    try:
        with open(manifest_path, encoding="utf-8") as f:
            manifest = json.load(f)
        entries = manifest["assets"]
        if not isinstance(entries, list):
            raise ValueError("assets must be a list")
        for asset in entries:
            if any(not isinstance(asset[k], str) or not asset[k].strip() for k in ("id", "category", "path")):
                raise ValueError("asset ID, category and path must be nonempty strings")
            targets = asset.get("targets", [2000])
            if not isinstance(targets, list) or not targets or any(type(t) is not int or t <= 0 for t in targets):
                raise ValueError("targets must be a nonempty list of positive integers")
            for target in targets:
                rim_intent(asset, target)
    except (OSError, ValueError, TypeError, KeyError) as problem:
        print(f"invalid asset manifest: {problem}", file=sys.stderr)
        return 2

    assets = [a for a in entries if args.suite == "all" or a["category"] == args.suite]
    if not assets:
        print(f"no assets matched suite '{args.suite}'", file=sys.stderr)
        return 2

    cases, unavailable = select_cases(assets, args.assets_dir, args.case)
    if args.case and unavailable:
        for key, reason in unavailable:
            print(f"required case {key}: {reason}", file=sys.stderr)
        print("required selection incomplete; no cases were run", file=sys.stderr)
        return 2
    if args.suite in ("all", "clean") and not args.case and unavailable:
        missing = ", ".join(f"{key} ({reason})" for key, reason in unavailable)
        print(f"warning: public #215 Tier A subset incomplete: {missing}", file=sys.stderr)

    policies = [rim_intent(asset, target) for asset, _path, target in cases]
    if args.acceptance and not args.report_only and args.suite in ("all", "clean") and not args.case:
        if manifest.get("generated_by") == "tools/fetch_local_assets.py":
            _, missing = select_cases(assets, args.assets_dir, sorted(PUBLIC_PRESERVE_RIMS))
            if missing:
                for key, reason in missing:
                    print(f"required preserve-rim case {key}: {reason}", file=sys.stderr)
                return 2

    preserve_keys = [case_id(a, target) for (a, _path, target), (intent, _reason) in zip(cases, policies, strict=True)
                     if intent == "preserve"]
    if args.acceptance and not args.report_only and preserve_keys:
        _, missing = select_cases(assets, args.assets_dir, preserve_keys)
        if missing:
            for key, reason in missing:
                print(f"required preserve-rim case {key}: {reason}", file=sys.stderr)
            return 2

    track_input = bool(args.case) or args.si_severity or bool(preserve_keys)
    rows = []
    with tempfile.TemporaryDirectory(prefix="ar_local_assets_") as tmp:
        for asset, in_path, tq in cases:
            options = {"diagnostics": not args.no_diagnostics, "threads": args.threads,
                       "provenance": (bool(args.case) or (args.si_severity and asset["category"] == "clean")
                                      or rim_intent(asset, tq)[0] == "preserve")}
            if asset["category"] in ("clean", "ai_stress", "open"):
                rows.append(run_obj_case(args.bin, asset, in_path, tq, tmp, args.max_seconds,
                                         si_severity=args.si_severity and asset["category"] == "clean",
                                         **options))
            else:
                rows.append(run_glb_case(args.bin, asset, in_path, tq, tmp, args.max_seconds, **options))

    for row, (intent, reason) in zip(rows, policies, strict=True):
        annotate_rim_policy(row, intent, reason, args.acceptance and not args.report_only)

    incomplete = [f"{r['name']}@{r['target_quads']}" for r in rows if not r["measurement_complete"]]
    print_table(rows)
    print_floor_gaps(rows)
    print_boundary_conservation(rows)
    print_rim_fidelity(rows)
    print_readonly_diagnostics(rows)
    if args.si_severity:
        if args.check_si_severity:
            for row in rows:
                if "si_severity" in row:
                    row["si_severity"]["gating"] = True
        print_si_severity(rows, args.check_si_severity)
    if args.out:
        report = {"cases": rows}
        if track_input:
            report["measurement"] = {
                "suite": args.suite,
                "required_cases": args.case,
                "incomplete_cases": incomplete,
                "binary_sha256": sha256_file(args.bin) if os.path.isfile(args.bin) else None,
            }
            if args.si_severity:
                report["measurement"]["unavailable_si_cases"] = [
                    f"{row['name']}@{row['target_quads']}" for row in rows
                    if row["category"] == "clean" and (row.get("si_severity") or {}).get("status") != "ok"
                ]
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8", newline="\n") as f:
            json.dump(report, f, indent=2)

    if args.case and incomplete:
        print("required cases did not produce measurable output: " + ", ".join(incomplete), file=sys.stderr)
        return 1

    if args.update_baseline:
        path = args.update_baseline
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        # A baseline is a set of measurements, not a run log: the wall clock, the
        # exit status and the failure note would only add noise to every diff.
        volatile = ("seconds", "rc", "ok", "note", "boundary_conservation", "readonly_diagnostics",
                    "measurement_complete", "provenance", "si_severity")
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
        try:
            rc = compare_reports(baseline, rows, args.check_si_severity)
        except (ValueError, KeyError, TypeError, OverflowError, OSError) as problem:
            print(f"invalid baseline {baseline}: {problem}", file=sys.stderr)
            return 2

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
        for row in rows:
            metric = row.get("boundary_conservation", {}).get("source_fidelity")
            if metric and metric["gating"] and metric["status"] != "pass":
                reasons = "; ".join(metric["reasons"]) or "source rim preservation not demonstrated"
                print(f"  {row['name']}@{row['target_quads']} preserve rims: {metric['status']} ({reasons})",
                      file=sys.stderr)
                rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
