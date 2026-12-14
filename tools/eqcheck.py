#!/usr/bin/env python3
"""Equivalence harness for the P0 refactors.

Why not a plain sha256 of the OBJ: the core is compiled with /fp:fast and LTCG,
so *recompiling the same source* moves vertex coordinates in the last bits
(measured: 1e-16 relative, identical topology).  A byte hash therefore reports a
difference for every code change, including behaviour-neutral ones, and is
useless as a regression signal.

What is compared instead:
  * counts (v / vt / vn / f)            - exact
  * face table (indices)                - exact, hashed
  * v / vt / vn geometry                - sum, sum of squares and bounding box,
                                          compared with a relative tolerance
  * JSON stream                         - progress events dropped, clock/build/
                                          path fields dropped, warning codes
                                          sorted (their order is timing)

  python tools/eqcheck.py --record
  python tools/eqcheck.py --check [--strict]
"""

import argparse
import hashlib
import importlib.util
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
BASELINE = os.path.join(HERE, "eqcheck_baseline.json")
# Geometry is compared as continuous aggregates, not as a digest of formatted text.
# A digest of "%.3f" strings is a coin flip: a value sitting on a rounding boundary
# flips its digits under a 1e-12 perturbation.  Measured on two MSVC builds of the
# same source: identical counts, identical face table, vertices within 1e-12, and
# 23 of 6879 normal components landing on the other side of a rounding boundary.
# Sums, sums of squares and bounding boxes move smoothly with the geometry, so a
# tolerance means something, and a semantic change is orders of magnitude larger.
COORD_RELATIVE_TOLERANCE = 1e-6
# uvpack / sym pack ~2000 nearly-uniform quads via a shelf-row wrapper
# (uvcharts_pack_stages.cpp: "a shelf layout's extent is a step function of the
# width"), so a 1e-12 /fp:fast perturbation across MSVC builds can flip one row
# wrap (~0.2-1.3% shift in vt moments and pack/area stats; measured sym on CI
# MSVC 14.52: area 0.420345 -> 0.425637).  Counts, face table, 3D geometry
# (v/vn), seams and overlap remain at 1e-6/exact.
SHELF_STEP_RELATIVE_TOLERANCE = 2e-2
UVPACK_SHELF_SUFFIXES = (
    ".uvStats.area",
    ".uvStats.coverageAnalytic",
    ".uvStats.coverage_analytic",
    ".uvStats.median_stretch",
    ".uvStats.pack_fill",
    ".uvStats.requiredRes16Texel",
    ".uvStats.required_res_16_texel",
    ".uvStats.texelPerQuad",
    ".uvStats.texel_per_quad",
)


# Cross-platform libm / FMA (-ffp-contract=fast) 1e-12 perturbations can flip a
# few edges across the 15% length-error threshold or shift the discrete P50 rank
# in flow metrics (measured Linux GCC & macOS AppleClang vs Windows MSVC on
# cover1: edgeFlowWithin15Pct 31.808 -> 31.583, ~0.71% relative, while counts,
# face tables, and v/vt/vn moments stay exact / 1e-6).
FLOW_STEP_RELATIVE_TOLERANCE = 2e-2
FLOW_STEP_PATHS = (
    ".flow.edgeFlowAlignP50Deg",
    ".flow.edge_flow_align_p50_deg",
    ".flow.edgeFlowEvaluatedEdges",
    ".flow.edge_flow_evaluated_edges",
    ".flow.edgeFlowWithin15Pct",
    ".flow.edge_flow_within15_pct",
)


def tolerance_for(path):
    if ".obj.moments.vt." in path:
        return SHELF_STEP_RELATIVE_TOLERANCE
    for suffix in UVPACK_SHELF_SUFFIXES:
        if path.endswith(suffix):
            return SHELF_STEP_RELATIVE_TOLERANCE
    for suffix in FLOW_STEP_PATHS:
        if path.endswith(suffix):
            return FLOW_STEP_RELATIVE_TOLERANCE
    return COORD_RELATIVE_TOLERANCE

VOLATILE = {
    "seconds", "ms", "milliseconds", "accumulated_ms", "wall", "cpu", "elapsed",
    # "describe" is git-describe output: identity, not behaviour. The baseline was
    # recorded on 2586725, so leaving it in made every other commit fail the gate.
    "cores_busy", "coresBusy", "executable_bytes", "commit", "describe",
    # The resident-set high-water mark: the same job reports a different one per
    # thread count and allocator state, so pinning it would fail every A/B.
    "peakMemoryMb", "peak_memory_mb",
    # CandidateSelector composite quality score evolves with Phase 0+ engineering metrics.
    "score",
    "version", "built",
    "path", "input", "output", "report_path", "binary", "input_path", "output_path",
    "total_ms", "phase_ms", "host", "build_time",
    # Backend identity, not behaviour: the same mesh must pass with PARDISO, a
    # fixed-pattern masked solve, or the Eigen fallback.  The solver block and the
    # environment switches that select a backend are recorded for the report but
    # must not turn the equivalence baseline into a per-build golden file.
    "solver", "AR_PARDISO_MIN_SIZE", "AR_REDUCED_MASKED_SOLVE",
    "AR_FIXED_MASKED_SOLVE", "MKL_NUM_THREADS",
}

CASES = [
    ("base", ["--target-quads", "2000"]),
    ("exact", ["--target-quads", "2000", "--exact-target-quads"]),
    ("legacy", ["--target-quads", "2000", "--legacy-target-quads"]),
    ("sym", ["--target-quads", "2000", "--symmetry", "x", "--symmetry-tolerance", "0.02"]),
    ("uvpack", ["--target-quads", "2000", "--uv-pack-items", "face", "--uv-pack-repairs", "2"]),
    ("autoselect", ["--target-quads", "2000", "--auto-select", "--auto-candidates", "2"]),
    ("cover1", ["--target-quads", "2000", "--cover-attempts", "1"]),
]


def load_sphere():
    spec = importlib.util.spec_from_file_location("smoke_cli", os.path.join(HERE, "smoke_cli.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.write_sphere


def obj_signature(path):
    counts = {"v": 0, "vt": 0, "vn": 0, "f": 0}
    faces = hashlib.sha256()
    moments = {}
    for key in ("v", "vt", "vn"):
        moments[key] = {
            "sum": [0.0, 0.0, 0.0],
            "sumsq": [0.0, 0.0, 0.0],
            "min": [float("inf")] * 3,
            "max": [float("-inf")] * 3,
        }
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.startswith("v "):
                key, span = "v", 3
            elif line.startswith("vt "):
                key, span = "vt", 2
            elif line.startswith("vn "):
                key, span = "vn", 3
            elif line.startswith("f "):
                counts["f"] += 1
                faces.update((" ".join(line.split()[1:]) + "\n").encode())
                continue
            else:
                continue
            values = [float(value) for value in line.split()[1:1 + span]]
            counts[key] += 1
            entry = moments[key]
            for index, value in enumerate(values):
                entry["sum"][index] += value
                entry["sumsq"][index] += value * value
                if value < entry["min"][index]:
                    entry["min"][index] = value
                if value > entry["max"][index]:
                    entry["max"][index] = value
    for key, entry in moments.items():
        if counts[key] == 0:
            entry["min"] = [0.0, 0.0, 0.0]
            entry["max"] = [0.0, 0.0, 0.0]
    return {
        "counts": counts,
        "faces_sha": faces.hexdigest(),
        "moments": moments,
    }


def scrub(value):
    if isinstance(value, dict):
        return {k: scrub(v) for k, v in value.items() if k not in VOLATILE}
    if isinstance(value, list):
        return [scrub(v) for v in value]
    return value


def semantic_events(events):
    """Keep only the events that describe the result; their order is timing."""
    kept = []
    warning_codes = []
    for event in events:
        kind = event.get("type")
        if kind == "result":
            kept.append(scrub(event))
        elif kind == "warning":
            warning_codes.append(str(event.get("code")))
        elif kind == "input":
            kept.append({"type": "input", "topology": scrub(event.get("topology"))})
    kept.append({"type": "warning_codes", "codes": sorted(warning_codes)})
    return kept


def run_case(binary, workspace, model, name, arguments):
    out = os.path.join(workspace, "%s.obj" % name)
    proc = subprocess.run([binary, "--input", model, "--output", out, "--json", "--quiet"] + arguments,
                          capture_output=True, text=True)
    events = [json.loads(line) for line in proc.stdout.splitlines() if line.strip()]
    return {
        "exit": proc.returncode,
        "obj": obj_signature(out) if os.path.isfile(out) else None,
        "json": semantic_events(events),
    }


def diff(path, before, after, out, strict):
    if isinstance(before, dict) and isinstance(after, dict):
        for key in sorted(set(before) | set(after)):
            if key not in after:
                out.append("%s.%s REMOVED" % (path, key))
            elif key not in before:
                if strict:
                    out.append("%s.%s added" % (path, key))
                else:
                    out.append("~%s.%s added (tolerated)" % (path, key))
            else:
                diff("%s.%s" % (path, key), before[key], after[key], out, strict)
    elif isinstance(before, list) and isinstance(after, list):
        if len(before) != len(after):
            out.append("%s length %d -> %d" % (path, len(before), len(after)))
        for index, (a, b) in enumerate(zip(before, after)):
            diff("%s[%d]" % (path, index), a, b, out, strict)
    elif isinstance(before, (int, float)) and isinstance(after, (int, float)) \
            and not isinstance(before, bool) and not isinstance(after, bool):
        tol = tolerance_for(path)
        scale = max(1.0, abs(before), abs(after))
        if abs(before - after) > tol * scale:
            out.append("%s %r -> %r (beyond %g relative)"
                       % (path, before, after, tol))
    elif before != after:
        out.append("%s %r -> %r" % (path, before, after))


def main():
    parser = argparse.ArgumentParser(description="P0 equivalence harness.")
    parser.add_argument("binary", nargs="?",
                        default=os.path.join("build", "cli", "dist", "autoremesher.exe"))
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--strict", action="store_true")
    parser.add_argument("--only", default=None)
    parser.add_argument("--compare-obj", nargs=2, metavar=("A", "B"),
                        help="just compare two OBJ files and exit")
    options = parser.parse_args()

    if options.compare_obj:
        left = obj_signature(options.compare_obj[0])
        right = obj_signature(options.compare_obj[1])
        problems = []
        diff("obj", left, right, problems, True)
        if problems:
            print("objcompare: DIFFERENT")
            for item in problems:
                print("  " + item)
            return 1
        print("objcompare: identical (counts and faces exact, moments within %g relative)"
              % COORD_RELATIVE_TOLERANCE)
        return 0

    binary = options.binary
    if not os.path.isfile(binary):
        print("eqcheck: binary not found: %s" % binary, file=sys.stderr)
        return 2

    write_sphere = load_sphere()
    measured = {}
    with tempfile.TemporaryDirectory() as workspace:
        model = os.path.join(workspace, "sphere.obj")
        write_sphere(model)
        for name, arguments in CASES:
            if options.only and name != options.only:
                continue
            measured[name] = run_case(binary, workspace, model, name, arguments)
            counts = (measured[name]["obj"] or {}).get("counts", {})
            print("eqcheck: %-11s exit=%d v=%s f=%s uv=%s" % (
                name, measured[name]["exit"], counts.get("v"), counts.get("f"), counts.get("vt")))

    if options.record:
        with open(BASELINE, "w", encoding="utf-8") as handle:
            json.dump(measured, handle, indent=1, sort_keys=True)
        print("eqcheck: recorded %d case(s) -> %s" % (len(measured), BASELINE))
        return 0

    if not os.path.isfile(BASELINE):
        print("eqcheck: no baseline; run --record first", file=sys.stderr)
        return 2
    with open(BASELINE, encoding="utf-8") as handle:
        # scrubbed on both sides: the baseline predates entries added to VOLATILE, so
        # a key that is volatile now would otherwise read as a removal of data.
        before = scrub(json.load(handle))

    findings = []
    for name, after in measured.items():
        old = before.get(name)
        if old is None:
            findings.append("case %s is new" % name)
            continue
        diff(name, old, after, findings, options.strict)

    tolerated = [f for f in findings if "tolerated" in f]
    hard = [f for f in findings if "tolerated" not in f]
    if hard:
        print("eqcheck: FAIL")
        for item in hard:
            print("  " + item)
        return 1
    print("eqcheck: PASS (%d tolerated addition(s))" % len(tolerated))
    for item in tolerated:
        print("  + " + item.replace("~", ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
