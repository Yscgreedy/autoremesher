#!/usr/bin/env python3
"""Batch 1 acceptance checks: budget observability, open boundaries, symmetry
plane estimation, and the OBJ group channel.

These are the four features whose behaviour cannot be asserted by the existing
gates (smoke_cli covers the report envelope, eqcheck covers the closed-input
geometry): a new CLI knob that changes the solve, an open input whose border must
survive extraction, a mirror whose plane is estimated rather than assumed, and the
`g`/`o` channel that used to be invisible.

    python tools/batch1_checks.py build\\cli\\dist\\autoremesher.exe
    python tools/batch1_checks.py <exe> --json build\\batch1-results.json

Exit codes: 0 every check passed, 1 at least one check failed, 2 usage/IO error.

Every check runs the real binary on a fixture written into a temporary directory
(except --json, which writes where it is told) and reports the numbers it measured,
so a failure says which value moved, not just which assertion tripped.
"""

import argparse
import json
import math
import os
import subprocess
import sys
import tempfile


def run(binary, arguments):
    return subprocess.run([binary] + arguments, capture_output=True, text=True)


def parse_events(stdout):
    events = []
    for line in stdout.splitlines():
        if not line.strip():
            continue
        try:
            events.append(json.loads(line))
        except ValueError:
            pass
    return events


def result_of(events):
    for event in events:
        if event.get("type") == "result":
            return event
    return {}


def warning_codes(events):
    return [event.get("code") for event in events if event.get("type") == "warning"]


def write_obj(path, vertices, faces, materials=None, groups=None):
    """A minimal OBJ writer: one usemtl/g line before the faces they apply to.

    materials and groups are {first_face_index: name} so a fixture can put a group
    boundary at an exact face, which is what --check-only then reports.
    """
    materials = materials or {}
    groups = groups or {}
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        for vertex in vertices:
            handle.write("v %.6f %.6f %.6f\n" % vertex)
        for index, face in enumerate(faces):
            if index in groups:
                handle.write("g %s\n" % groups[index])
            if index in materials:
                handle.write("usemtl %s\n" % materials[index])
            handle.write("f %s\n" % " ".join(str(corner + 1) for corner in face))


def sphere_fixture(path, rings=16, segments=24, center_x=0.0, open_top=False):
    """The smoke_cli sphere layout, optionally shifted and/or without its top cap.

    open_top drops the whole north fan, which leaves exactly one boundary loop of
    `segments` edges on the top ring - a real opening the hole filler must not cap.
    """
    vertices = [(0.0, 0.0, 1.0)]
    for ring in range(1, rings):
        phi = math.pi * ring / rings
        for segment in range(segments):
            theta = 2.0 * math.pi * segment / segments
            vertices.append((math.sin(phi) * math.cos(theta),
                             math.sin(phi) * math.sin(theta),
                             math.cos(phi)))
    south = len(vertices) + 1
    vertices.append((0.0, 0.0, -1.0))
    if center_x:
        vertices = [(x + center_x, y, z) for x, y, z in vertices]

    def ring_vertex(ring, segment):
        return 2 + (ring - 1) * segments + segment % segments

    faces = []
    if not open_top:
        for segment in range(segments):
            faces.append((1, ring_vertex(1, segment + 1), ring_vertex(1, segment)))
    for ring in range(1, rings - 1):
        for segment in range(segments):
            first = ring_vertex(ring, segment)
            second = ring_vertex(ring, segment + 1)
            third = ring_vertex(ring + 1, segment + 1)
            fourth = ring_vertex(ring + 1, segment)
            faces.append((first, second, third))
            faces.append((first, third, fourth))
    for segment in range(segments):
        faces.append((south, ring_vertex(rings - 1, segment), ring_vertex(rings - 1, segment + 1)))
    write_obj(path, vertices, faces)


class Checks(object):
    def __init__(self):
        self.failures = []
        self.measurements = {}

    def check(self, condition, message):
        if not condition:
            self.failures.append(message)
        return bool(condition)

    def close(self, actual, expected, tolerance, message):
        return self.check(abs(actual - expected) <= tolerance,
                          "%s (measured %r, expected %r +/- %r)"
                          % (message, actual, expected, tolerance))


def check_budget(checks, binary, workspace):
    model = os.path.join(workspace, "sphere.obj")
    sphere_fixture(model)
    out = os.path.join(workspace, "budget.obj")
    proc = run(binary, ["--input", model, "--output", out, "--target-quads", "1000",
                        "--json", "--quiet"])
    if not checks.check(proc.returncode == 0,
                        "budget run exited %d: %s" % (proc.returncode, proc.stderr.strip())):
        return
    result = result_of(parse_events(proc.stdout))
    solve = result.get("budgetSolve") or {}
    budget = result.get("budget") or {}
    topology = (result.get("topology") or {}).get("output") or {}
    holes = result.get("holes") or {}
    diagnostics = result.get("diagnostics") or {}

    for key in ("extracted", "qexYield", "postGain", "uvArea", "holesFacesAdded",
                "mirrorFacesAdded", "actualIncludesHoleFaces", "actualIncludesMirrorFaces",
                "actualScope"):
        checks.check(key in solve, "budgetSolve is missing %r: %r" % (key, solve))
    for key in ("qex_yield", "post_gain", "extracted", "actual_scope"):
        checks.check(key in budget, "budget is missing %r: %r" % (key, budget))
    checks.check("open_boundary_skipped" in holes,
                 "holes block is missing open_boundary_skipped: %r" % (holes,))
    for key in ("qexFallbackIslands", "qexCoverageMin"):
        checks.check(key in diagnostics,
                     "diagnostics is missing %r: %r" % (key, diagnostics))

    predicted = solve.get("predicted", 0)
    extracted = solve.get("extracted", 0)
    actual = solve.get("actual", 0)
    if predicted > 0 and extracted > 0:
        checks.close(solve.get("qexYield", 0.0), extracted / float(predicted), 1e-3,
                     "budgetSolve.qexYield is not extracted/predicted")
        checks.close(solve.get("postGain", 0.0), actual / float(extracted), 1e-3,
                     "budgetSolve.postGain is not actual/extracted")
    checks.check(solve.get("actual") == topology.get("faces"),
                 "budgetSolve.actual %r != delivered faces %r"
                 % (solve.get("actual"), topology.get("faces")))
    checks.check(bool(solve.get("actualScope")),
                 "budgetSolve.actualScope is empty")
    checks.check(diagnostics.get("qexCoverageMin", 0.0) > 0.0,
                 "qexCoverageMin is not positive: %r" % diagnostics.get("qexCoverageMin"))
    checks.check(diagnostics.get("qexCoverageMin", 9.0) <= 1.5,
                 "qexCoverageMin is implausible: %r" % diagnostics.get("qexCoverageMin"))
    checks.check(diagnostics.get("qexFallbackIslands") == 0,
                 "the QEx gate fell back on a closed sphere: %r" % diagnostics)

    # uvArea is the cover's own cell count; it has to be positive on a solved run.
    checks.check(solve.get("uvArea", 0.0) > 0.0,
                 "budgetSolve.uvArea is not positive: %r" % solve.get("uvArea"))
    checks.measurements["budget"] = {
        "requested": solve.get("requested"),
        "predicted": predicted,
        "extracted": extracted,
        "actual": actual,
        "qexYield": solve.get("qexYield"),
        "postGain": solve.get("postGain"),
        "uvArea": solve.get("uvArea"),
        "holesFacesAdded": solve.get("holesFacesAdded"),
        "mirrorFacesAdded": solve.get("mirrorFacesAdded"),
        "actualScope": solve.get("actualScope"),
        "qexCoverageMin": diagnostics.get("qexCoverageMin"),
    }


def check_assume_yield(checks, binary, workspace):
    model = os.path.join(workspace, "sphere.obj")
    sphere_fixture(model)
    default_out = os.path.join(workspace, "yield_default.obj")
    proc = run(binary, ["--input", model, "--output", default_out,
                        "--target-quads", "1000", "--json", "--quiet"])
    default_result = result_of(parse_events(proc.stdout))
    default_solve = default_result.get("budgetSolve") or {}
    checks.check(default_solve.get("calibration") == "default",
                 "an absent --assume-yield changed the calibration provenance: %r"
                 % default_solve.get("calibration"))

    out = os.path.join(workspace, "yield_090.obj")
    proc = run(binary, ["--input", model, "--output", out, "--target-quads", "1000",
                        "--assume-yield", "0.90", "--json", "--quiet"])
    if not checks.check(proc.returncode == 0,
                        "--assume-yield 0.90 exited %d: %s"
                        % (proc.returncode, proc.stderr.strip())):
        return
    result = result_of(parse_events(proc.stdout))
    solve = result.get("budgetSolve") or {}
    params = result.get("effective_params") or {}
    checks.close(solve.get("efficiency", 0.0), 0.90, 1e-9,
                 "--assume-yield 0.90 did not reach the cover calibration")
    checks.check(solve.get("calibration") == "caller",
                 "--assume-yield was not reported as caller-supplied: %r"
                 % solve.get("calibration"))
    checks.close(params.get("assumeYield", 0.0), 0.90, 1e-9,
                 "effective_params.assumeYield does not echo the flag")
    checks.check(solve.get("predicted") != default_solve.get("predicted"),
                 "changing the assumed yield did not move the prediction "
                 "(%r -> %r)" % (default_solve.get("predicted"), solve.get("predicted")))
    checks.measurements["assumeYield"] = {
        "defaultPredicted": default_solve.get("predicted"),
        "callerPredicted": solve.get("predicted"),
        "calibration": solve.get("calibration"),
        "efficiency": solve.get("efficiency"),
    }

    # Out of the documented interval: a usage error, and nothing written.
    rejected = os.path.join(workspace, "yield_rejected.obj")
    proc = run(binary, ["--input", model, "--output", rejected, "--target-quads", "1000",
                        "--assume-yield", "1.5", "--json", "--quiet"])
    checks.check(proc.returncode == 1,
                 "--assume-yield 1.5 exited %d, expected 1" % proc.returncode)
    checks.check("out of range" in (proc.stderr or ""),
                 "--assume-yield 1.5 did not explain the range: %r" % proc.stderr)
    checks.check(not os.path.exists(rejected),
                 "--assume-yield 1.5 still wrote an output file")


def check_open_boundary(checks, binary, workspace):
    open_model = os.path.join(workspace, "sphere_open.obj")
    sphere_fixture(open_model, open_top=True)
    out = os.path.join(workspace, "open_out.obj")
    proc = run(binary, ["--input", open_model, "--output", out, "--target-quads", "800",
                        "--json", "--quiet"])
    if not checks.check(proc.returncode == 0,
                        "open-input run exited %d: %s"
                        % (proc.returncode, proc.stderr.strip())):
        return
    result = result_of(parse_events(proc.stdout))
    holes = result.get("holes") or {}
    topology = (result.get("topology") or {}).get("output") or {}
    skipped = holes.get("open_boundary_skipped", 0)
    boundary = topology.get("boundaryEdges", 0)
    checks.check(skipped > 0,
                 "no loop was recognised as lying on the input border: holes=%r" % holes)
    checks.check(boundary > 0,
                 "the opening of the input was sealed: output has %r boundary edge(s)"
                 % boundary)
    checks.measurements["openBoundary"] = {
        "openBoundarySkipped": skipped,
        "outputBoundaryEdges": boundary,
        "outputFaces": topology.get("faces"),
    }


def check_symmetry_plane(checks, binary, workspace):
    model = os.path.join(workspace, "sphere_offset.obj")
    sphere_fixture(model, center_x=1.5)
    out = os.path.join(workspace, "sym_auto.obj")
    proc = run(binary, ["--input", model, "--output", out, "--target-quads", "600",
                        "--symmetry", "x", "--json", "--quiet"])
    if not checks.check(proc.returncode == 0,
                        "offset-symmetry run exited %d: %s"
                        % (proc.returncode, proc.stderr.strip())):
        return
    result = result_of(parse_events(proc.stdout))
    symmetry = result.get("symmetry") or {}
    estimate = symmetry.get("plane_estimate")
    used = symmetry.get("plane")
    checks.check(symmetry.get("plane_explicit") is False,
                 "plane_explicit is not false for an estimated plane: %r" % symmetry)
    # The mirror must cut at the sphere's own plane, not at 0: the sphere is centred
    # at 1.5, so a run that still uses the coordinate plane reports plane 0.
    if isinstance(used, (int, float)):
        checks.close(used, 1.5, 0.05,
                     "mirrorHalf did not use the estimated input plane")
    checks.check(symmetry.get("mirroredFaces", 0) > 0,
                 "the mirror did not run: %r" % symmetry)
    checks.measurements["symmetryEstimated"] = {
        "plane": used,
        "planeEstimate": estimate,
        "planeExplicit": symmetry.get("plane_explicit"),
        "mirroredFaces": symmetry.get("mirroredFaces"),
        "clippedFaces": symmetry.get("clippedFaces"),
    }

    # An explicit 0 is a choice, not "unset": it must win over the estimate.
    out = os.path.join(workspace, "sym_zero.obj")
    proc = run(binary, ["--input", model, "--output", out, "--target-quads", "600",
                        "--symmetry", "x", "--symmetry-plane", "0", "--json", "--quiet"])
    result = result_of(parse_events(proc.stdout))
    symmetry = result.get("symmetry") or {}
    checks.check(symmetry.get("plane_explicit") is True,
                 "an explicit --symmetry-plane 0 was treated as unset: %r" % symmetry)
    checks.close(symmetry.get("plane", 99.0), 0.0, 1e-9,
                 "an explicit --symmetry-plane 0 did not select the coordinate plane")
    checks.measurements["symmetryExplicitZero"] = {
        "plane": symmetry.get("plane"),
        "planeExplicit": symmetry.get("plane_explicit"),
    }


def check_obj_groups(checks, binary, workspace):
    model = os.path.join(workspace, "grouped.obj")
    # A sphere with two material groups and two face groups, one spelled `g` and
    # one `o`: the three channels are clearly separate namespaces.  The sphere (not
    # a hand-made tetrahedron) keeps the remesh below on familiar ground.
    sphere_fixture(model)
    with open(model, "r", encoding="utf-8") as handle:
        lines = handle.readlines()
    face_lines = [index for index, line in enumerate(lines) if line.startswith("f ")]
    middle = face_lines[len(face_lines) // 2]
    injected = []
    for index, line in enumerate(lines):
        if index == face_lines[0]:
            injected.append("o body\n")
            injected.append("usemtl skin\n")
        if index == middle:
            injected.append("g limb\n")
            injected.append("usemtl sole\n")
        injected.append(line)
    with open(model, "w", encoding="utf-8", newline="\n") as handle:
        handle.writelines(injected)

    proc = run(binary, ["--input", model, "--check-only", "--json", "--quiet"])
    checks.check(proc.returncode == 0,
                 "--check-only on a grouped file exited %d: %s"
                 % (proc.returncode, proc.stderr.strip()))
    events = parse_events(proc.stdout)
    result = result_of(events)
    groups = result.get("groups") or {}
    checks.check(groups.get("material") == 2,
                 "check-only counted %r material group(s), expected 2: %r"
                 % (groups.get("material"), groups))
    checks.check(groups.get("objects") == 2,
                 "check-only counted %r g/o group(s), expected 2: %r"
                 % (groups.get("objects"), groups))
    checks.check(groups.get("material_boundaries") is False,
                 "check-only did not report --material-boundaries as off: %r" % groups)
    checks.check("material_groups_ignored" in warning_codes(events),
                 "no hint was emitted for materials without --material-boundaries: %r"
                 % warning_codes(events))

    proc = run(binary, ["--input", model, "--check-only", "--json", "--quiet",
                        "--material-boundaries"])
    events = parse_events(proc.stdout)
    groups = (result_of(events) or {}).get("groups") or {}
    checks.check("material_groups_ignored" not in warning_codes(events),
                 "the material hint fired even with --material-boundaries")
    checks.check(groups.get("material_boundaries") is True,
                 "check-only did not report --material-boundaries as on: %r" % groups)

    # A remeshed output has no group partition; it must not invent one from the
    # input's ids (a stale `g` line pointing at another mesh's faces).
    out = os.path.join(workspace, "grouped_out.obj")
    proc = run(binary, ["--input", model, "--output", out, "--target-quads", "200",
                        "--json", "--quiet"])
    checks.check(proc.returncode == 0,
                 "remeshing a grouped file exited %d: %s"
                 % (proc.returncode, proc.stderr.strip()))
    if os.path.isfile(out):
        with open(out, "r", encoding="utf-8", errors="replace") as handle:
            group_lines = [line.strip() for line in handle if line.startswith("g ")]
        checks.check(not group_lines,
                     "the remeshed file invented group lines: %r" % group_lines[:4])
    checks.measurements["objGroups"] = {
        "material": groups.get("material"),
        "objects": groups.get("objects"),
    }


def check_candidate_gate(checks, binary, workspace):
    model = os.path.join(workspace, "sphere.obj")
    sphere_fixture(model)
    proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "auto.obj"),
                        "--target-quads", "400", "--auto-select", "--auto-candidates", "2",
                        "--json", "--quiet"])
    if not checks.check(proc.returncode == 0,
                        "--auto-select exited %d: %s"
                        % (proc.returncode, proc.stderr.strip())):
        return
    auto = (result_of(parse_events(proc.stdout)) or {}).get("auto_select") or {}
    checks.check(auto.get("budgetGate") is False,
                 "the candidate budget gate defaulted to on: %r" % auto)
    plain = result_of(parse_events(proc.stdout))
    plain_solve = plain.get("budgetSolve") or {}
    plain_rows = auto.get("candidates") or []

    proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "auto_gate.obj"),
                        "--target-quads", "400", "--auto-select", "--auto-candidates", "2",
                        "--candidate-budget-gate", "--json", "--quiet"])
    if not checks.check(proc.returncode == 0,
                        "--candidate-budget-gate run exited %d: %s"
                        % (proc.returncode, proc.stderr.strip())):
        return
    gated = result_of(parse_events(proc.stdout))
    auto = gated.get("auto_select") or {}
    checks.check(auto.get("budgetGate") is True,
                 "the candidate budget gate was not reported: %r" % auto)
    rows = auto.get("candidates") or []
    checks.check(bool(rows), "the gated auto-select reported no candidates")
    for row in rows:
        checks.check(row.get("hardPenalty", 0.0) < 1e8,
                     "a candidate was disqualified rather than penalised: %r" % row)
    # The A/B the gate exists for: the delivered count's error, with and without
    # the policy.  Recorded rather than asserted - which side is better depends on
    # the model - so a reviewer sees the measured delta instead of a claim.
    gated_solve = gated.get("budgetSolve") or {}
    checks.measurements["candidateGate"] = {
        "budgetGate": auto.get("budgetGate"),
        "winner": auto.get("winner"),
        "winnerWithoutGate": plain.get("auto_select", {}).get("winner"),
        "penalties": [row.get("hardPenalty") for row in rows],
        "penaltiesWithoutGate": [row.get("hardPenalty") for row in plain_rows],
        "errorPctWithoutGate": plain_solve.get("errorPct"),
        "errorPctWithGate": gated_solve.get("errorPct"),
        "quadsWithoutGate": plain.get("quads"),
        "quadsWithGate": gated.get("quads"),
    }


def main():
    parser = argparse.ArgumentParser(description="Batch 1 acceptance checks.")
    parser.add_argument("binary", nargs="?",
                        default=os.path.join("build", "cli", "dist", "autoremesher.exe"))
    parser.add_argument("--json", default=None,
                        help="write the measured numbers to this path")
    options = parser.parse_args()

    binary = options.binary
    if not os.path.isfile(binary):
        print("batch1: binary not found: %s" % binary, file=sys.stderr)
        return 2

    checks = Checks()
    with tempfile.TemporaryDirectory() as workspace:
        check_budget(checks, binary, workspace)
        check_assume_yield(checks, binary, workspace)
        check_open_boundary(checks, binary, workspace)
        check_symmetry_plane(checks, binary, workspace)
        check_obj_groups(checks, binary, workspace)
        check_candidate_gate(checks, binary, workspace)

    if options.json:
        with open(options.json, "w", encoding="utf-8") as handle:
            json.dump({"measurements": checks.measurements,
                       "failures": checks.failures}, handle, indent=2)
            handle.write("\n")
        print("batch1: measurements -> %s" % options.json)

    if checks.failures:
        print("batch1: FAIL")
        for failure in checks.failures:
            print("  - " + failure)
        return 1
    print("batch1: PASS")
    for name, values in checks.measurements.items():
        print("  %s: %s" % (name, json.dumps(values, sort_keys=True)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
