#!/usr/bin/env python3
"""F11: the two extraction paths must not disagree about what the mesh *is*.

One class, two implementations, one switch.  quadextractor.cpp:137 takes the QEx
lattice walk (src/core/extract/qexextractor.cpp) when AR_LEGACY_EXTRACT is unset
and the legacy graph passes (quadextractor_*.cpp) when it is set; if QEx then
fails its own acceptance gate (quadextractor.cpp:147-205: empty result, coverage
< 0.20 of the cover cells, or more than half the polygons degenerate) the same
run falls back to the legacy extraction and says so through
diagnostics.qexFallbackIslands.  Nothing compared the two, so "which path made
this mesh" was answerable only by reading a log line, and a regression in one of
them could only be seen side by side by hand.

This gate runs the same fixture through both switch positions and asserts the
part of the answer that is not allowed to move:

  * closed input     -> 0 boundary edges on both paths
  * manifold input   -> 0 non-manifold edges on both paths, 1 component out
  * genus 0 / 1      -> the exported OBJ's V-E+F is 2 / 0 on both paths
  * quad-dominance   -> quad ratio >= 0.95 on both, and the two paths within
                        0.05 of each other
  * the budget       -> each path within [0.75, 1.35] x --target-quads, and the
                        two paths within 25% of each other
  * the shape        -> each path's bounding-box extent within 5% of the
                        *input's* per axis, and every coordinate finite

What it deliberately does not assert, and why:

  * face counts equal.  The two paths may spend the budget differently: on the
    closed cylinder fixture the legacy path keeps 29 non-quads and 9 more faces
    than QEx (2111 vs 2102).  Only the bound is a promise; equality is not.
  * per-vertex coordinates.  They differ by construction (QEx traces integer
    lattice points in cover space, the legacy path welds cross points through
    PositionKey), so even where the counts match the bytes do not: sphere-2k is
    2118 faces on both paths with two different sha256 sums.  Comparing
    coordinates would only encode one path's rounding.
  * qexFallbackIslands == 0.  Falling back is a legitimate outcome and every
    verdict below has to hold either way; the value is printed, not judged.
  * that the two outputs differ.  When QEx falls back the two files are
    legitimately identical, so "outputs differ" would be a false red.  The
    header prints bytes=same|different per fixture instead, which is the
    evidence a reader needs to see that the comparison was not two copies of
    one run.

Usage
    python tools/qex_consistency.py [--exe PATH] [--out DIR] [--keep]

--exe defaults to build/cli/dist/autoremesher.exe, the same default the manifest
uses for {bin}, because a bare invocation does not go through run.py.

Exit codes: 0 every item stayed inside its band on every fixture, 1 at least one
item did not (every failure names the fixture, the item, the path and the
measured value), 2 the binary or a fixture is missing.
"""

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_EXE = os.path.join("build", "cli", "dist", "autoremesher.exe")
SWITCH = "AR_LEGACY_EXTRACT"

# The bands.  Each is "what a healthy pair measured, plus room", never a round
# number picked to make today's output fit:
FACE_RATIO_MAX = 0.25        # pairwise faces: measured 0% on sphere/torus, 0.4% on cylinder
BUDGET_LOW = 0.75            # faces / --target-quads: measured 1.03..1.07 on all four fixtures
BUDGET_HIGH = 1.35
QUAD_RATIO_MIN = 0.95        # measured 1.000 on both paths everywhere except cylinder legacy 0.986
QUAD_RATIO_DELTA_MAX = 0.05  # measured 0.000 everywhere except cylinder 0.014
EXTENT_TOLERANCE = 0.05      # bbox extent vs the input's: measured 0.13%..1.9%

FIXTURES = (
    # (name, mesh, --target-quads, genus)
    ("sphere-2k", "sphere", 2000, 0),
    ("sphere-6k", "sphere", 6000, 0),
    ("torus-2k", "torus", 2000, 1),
    ("cylinder-2k", "cylinder", 2000, 0),
)


# ---------------------------------------------------------------------- fixtures


def write_sphere(path, rings=48, segments=96):
    """The closed UV sphere from tools/smoke_cli.py, same rings/segments.

    Reused rather than reinvented: the CLI envelope gate already runs on this
    exact mesh, so a difference between the two gates is a difference in the
    code, not in the fixture.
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

    def ring_vertex(ring, segment):
        return 2 + (ring - 1) * segments + segment % segments

    faces = []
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


def write_torus(path, major=64, minor=32, big=1.0, small=0.4):
    """A closed genus-1 surface: the fixture whose Euler characteristic is not 2.

    A path that caps the hole, or drops a shell, still passes "closed" and
    "manifold"; it fails V-E+F here, which is why this fixture exists.
    """
    vertices = []
    for i in range(major):
        u = 2.0 * math.pi * i / major
        for j in range(minor):
            v = 2.0 * math.pi * j / minor
            vertices.append(((big + small * math.cos(v)) * math.cos(u),
                             (big + small * math.cos(v)) * math.sin(u),
                             small * math.sin(v)))
    faces = []
    for i in range(major):
        for j in range(minor):
            a = i * minor + j
            b = i * minor + (j + 1) % minor
            c = ((i + 1) % major) * minor + (j + 1) % minor
            d = ((i + 1) % major) * minor + j
            faces.append((a + 1, b + 1, c + 1, d + 1))
    write_obj(path, vertices, faces)


def write_cylinder(path, segments=64, radius=1.0, height=2.0):
    """A closed surface with real features: quad wall, triangle caps.

    This is the fixture where the two paths actually disagree (the legacy path
    leaves 29 non-quads where QEx leaves none), so the quad-ratio band is
    exercised instead of trivially satisfied by a smooth symmetric sphere.
    """
    vertices = []
    for z in (-height / 2.0, height / 2.0):
        for i in range(segments):
            a = 2.0 * math.pi * i / segments
            vertices.append((radius * math.cos(a), radius * math.sin(a), z))
    faces = []
    for i in range(segments):
        j = (i + 1) % segments
        faces.append((i + 1, j + 1, segments + j + 1, segments + i + 1))
    for i in range(1, segments - 1):
        faces.append((1, i + 2, i + 1))
        faces.append((segments + 1, segments + i + 1, segments + i + 2))
    write_obj(path, vertices, faces)


def write_obj(path, vertices, faces):
    """Write an OBJ.  Face indices are emitted exactly as given: OBJ is 1-based,
    so callers must pass 1-based tuples (a 0 here produces a file the loader
    silently reinterprets, which cost an afternoon once)."""
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        for vertex in vertices:
            handle.write("v %.6f %.6f %.6f\n" % vertex)
        for face in faces:
            handle.write("f " + " ".join(str(index) for index in face) + "\n")


def mesh_stats(path):
    """Read an OBJ and report the topology, not the geometry.

    Vertices are shared by index (AutoRemesher writes "f v/vt/vn" with one v
    per position), so V-E+F is the Euler characteristic of the surface rather
    than of the uv chart layout.

    "triangles" is what the CLI's reader will report as input faces: it
    triangulates on import, so a quad costs two.
    """
    vertices = []
    faces = []
    with open(path, "r", encoding="utf-8") as handle:
        for line in handle:
            if line.startswith("v "):
                parts = line.split()
                vertices.append((float(parts[1]), float(parts[2]), float(parts[3])))
            elif line.startswith("f "):
                faces.append([int(token.split("/")[0]) for token in line.split()[1:]])
    edges = {}
    for face in faces:
        count = len(face)
        for index in range(count):
            first, second = face[index], face[(index + 1) % count]
            key = (first, second) if first < second else (second, first)
            edges[key] = edges.get(key, 0) + 1
    boundary = sum(1 for uses in edges.values() if uses == 1)
    non_manifold = sum(1 for uses in edges.values() if uses > 2)
    quads = sum(1 for face in faces if len(face) == 4)
    triangles = sum(1 for face in faces if len(face) == 3)
    extents = []
    for axis in range(3):
        values = [vertex[axis] for vertex in vertices]
        extents.append(max(values) - min(values) if values else 0.0)
    return {
        "vertices": len(vertices),
        "faces": len(faces),
        "triangles": triangles + 2 * quads,
        "edges": len(edges),
        "quads": quads,
        "quadRatio": (quads / float(len(faces))) if faces else 0.0,
        "boundaryEdges": boundary,
        "nonManifoldEdges": non_manifold,
        "euler": len(vertices) - len(edges) + len(faces),
        "extents": extents,
        "finite": all(math.isfinite(value) for vertex in vertices for value in vertex),
    }


# ----------------------------------------------------------------------- fallback
#
# The QEx acceptance gate rejects a cover it could not trace (empty result, less
# than 20% coverage once the cover is big enough to judge, or a majority-degenerate
# polygon set) and serves that island from the legacy path instead.  A fallback that
# is not a clean substitution would ship a third mesh nobody designed, so the
# assertion is exact: with the gate firing, the output must equal the forced-legacy
# run byte for byte.
#
# The fixture is a long box scaled x20.  Scale matters: the coverage test is skipped
# below a cover area of 64, and at x1 this shape traces ~7% of a cover that is too
# small to judge - the gate does not fire and the assertion would be vacuous.

FALLBACK_FIXTURE = ("spike", 80, 20.0)


def write_spike(path, scale):
    """A long box: cover big enough to judge, lattice walk traces ~14% of it.

    The vertex order and winding are part of the fixture.  A semantically identical
    box written with another order does not trigger the gate - it traces a cover the
    walk can follow - so do not "tidy" these lists.
    """
    vertices = [(x * scale, y * scale, z * scale) for x, y, z in (
        (0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (1.0, 1.0, 0.0), (0.0, 1.0, 0.0),
        (0.0, 0.0, 40.0), (1.0, 0.0, 40.0), (1.0, 1.0, 40.0), (0.0, 1.0, 40.0))]
    # write_obj emits the face indices it is given, and OBJ is 1-based.
    faces = [(1, 2, 3, 4), (5, 8, 7, 6), (1, 5, 6, 2), (2, 6, 7, 3), (3, 7, 8, 4), (4, 8, 5, 1)]
    write_obj(path, vertices, faces)


def check_fallback(exe, workspace, timeout):
    name, target, scale = FALLBACK_FIXTURE
    model = os.path.join(workspace, "spike.obj")
    write_spike(model, scale)
    runs = {}
    for label, legacy in (("qex", False), ("legacy", True)):
        output = os.path.join(workspace, "%s-%s.obj" % (name, label))
        code, result, _ = run_path(exe, model, output, target, legacy, timeout)
        runs[label] = (code, result, output)
    qex_code, qex_result, qex_output = runs["qex"]
    legacy_code, legacy_result, legacy_output = runs["legacy"]
    qex_fallback = ((qex_result or {}).get("diagnostics") or {}).get("qexFallbackIslands")
    fired = isinstance(qex_fallback, int) and qex_fallback > 0
    same = (os.path.isfile(qex_output) and os.path.isfile(legacy_output)
            and file_bytes(qex_output) == file_bytes(legacy_output))
    rows = [
        row("fallback-exit", qex_code, legacy_code, qex_code == 0 and legacy_code == 0,
            "both exits 0", "a fixture the gate cannot run is not evidence"),
        row("fallback-triggered", qex_fallback,
            ((legacy_result or {}).get("diagnostics") or {}).get("qexFallbackIslands"), fired,
            "qexFallbackIslands >= 1 on the default path",
            "the equality below is vacuous unless the gate actually fired",
            ("qex",) if not fired else ()),
        row("fallback-identical", "same bytes" if same else "different bytes", "reference", same,
            "byte-identical to the forced legacy run",
            "a fallback that is not a substitution ships a third mesh",
            ("qex",) if not same else ()),
    ]
    return rows, len(runs)


# ------------------------------------------------------------------------ running


def run_path(exe, model, output, target, legacy, timeout):
    """One CLI run.  The switch is set here and nowhere else.

    AR_LEGACY_EXTRACT is popped from the inherited environment first: a gate
    that started with the legacy switch already exported would compare the
    legacy path against itself and pass without ever touching QEx, which is the
    silent vacuity this gate exists to prevent.
    """
    environment = dict(os.environ)
    environment.pop(SWITCH, None)
    environment.pop("AR_TRACE_TOPO", None)
    if legacy:
        environment[SWITCH] = "1"
    argv = [exe, "--input", model, "--output", output,
            "--target-quads", str(target), "--json", "--quiet"]
    finished = subprocess.run(argv, capture_output=True, text=True,
                              encoding="utf-8", errors="replace",
                              env=environment, timeout=timeout)
    result = None
    for line in finished.stdout.splitlines():
        if not line.strip():
            continue
        try:
            event = json.loads(line)
        except ValueError:
            continue
        if event.get("type") == "result":
            result = event
    return finished.returncode, result, finished.stderr or ""


# ------------------------------------------------------------------------- checks


def row(name, qex, legacy, ok, limit, detail="", failed=()):
    """One judged line.  failed names the path(s) that missed the band."""
    return {"item": name, "qex": qex, "legacy": legacy, "ok": ok,
            "limit": limit, "detail": detail, "failed": list(failed)}


def compare(name, target, genus, input_stats, qex, legacy):
    """Every item the two paths are judged on, measured side by side."""
    qex_exit, qex_result, qex_stats = qex
    legacy_exit, legacy_result, legacy_stats = legacy
    rows = []

    rows.append(row(
        "exit", qex_exit, legacy_exit,
        qex_exit == 0 and legacy_exit == 0 and qex_result is not None and legacy_result is not None,
        "0 with a result event",
        "a path that refuses a closed manifold fixture is the defect this gate reports"))

    qex_input = ((qex_result or {}).get("topology") or {}).get("input") or {}
    legacy_input = ((legacy_result or {}).get("topology") or {}).get("input") or {}
    same_input = (qex_input == legacy_input and qex_input != {}
                  and qex_input.get("faces") == input_stats["triangles"])
    rows.append(row(
        "input-faces", qex_input.get("faces"), legacy_input.get("faces"), same_input,
        "identical, and == %d triangulated fixture faces" % input_stats["triangles"],
        "the switch may change the extraction, not what was read (triangles=%d, "
        "boundary=%d on both)" % (input_stats["triangles"], input_stats["boundaryEdges"])))

    rows.append(row(
        "boundaryEdges", qex_stats["boundaryEdges"], legacy_stats["boundaryEdges"],
        qex_stats["boundaryEdges"] == 0 and legacy_stats["boundaryEdges"] == 0,
        "== 0 on both", "closed fixture: a boundary edge is an unsealed hole",
        [side for side, value in (("qex", qex_stats["boundaryEdges"]),
                                  ("legacy", legacy_stats["boundaryEdges"])) if value != 0]))
    rows.append(row(
        "nonManifoldEdges", qex_stats["nonManifoldEdges"], legacy_stats["nonManifoldEdges"],
        qex_stats["nonManifoldEdges"] == 0 and legacy_stats["nonManifoldEdges"] == 0,
        "== 0 on both", "an edge with three faces is not a surface",
        [side for side, value in (("qex", qex_stats["nonManifoldEdges"]),
                                  ("legacy", legacy_stats["nonManifoldEdges"])) if value != 0]))

    qex_components = ((qex_result or {}).get("topology") or {}).get("output", {}).get("components")
    legacy_components = ((legacy_result or {}).get("topology") or {}).get("output", {}).get("components")
    rows.append(row(
        "components", qex_components, legacy_components,
        qex_components == legacy_components == 1, "== 1 on both",
        "one shell in, one shell out, on both paths",
        [side for side, value in (("qex", qex_components), ("legacy", legacy_components))
         if value != 1]))

    expected_euler = 2 - 2 * genus
    rows.append(row(
        "euler", qex_stats["euler"], legacy_stats["euler"],
        qex_stats["euler"] == expected_euler and legacy_stats["euler"] == expected_euler,
        "V-E+F == %d (genus %d)" % (expected_euler, genus),
        "the topology the surface actually has, independent of face count",
        [side for side, value in (("qex", qex_stats["euler"]), ("legacy", legacy_stats["euler"]))
         if value != expected_euler]))

    rows.append(row(
        "quad-ratio", "%.5f" % qex_stats["quadRatio"], "%.5f" % legacy_stats["quadRatio"],
        qex_stats["quadRatio"] >= QUAD_RATIO_MIN and legacy_stats["quadRatio"] >= QUAD_RATIO_MIN,
        ">= %.2f on both" % QUAD_RATIO_MIN, "both paths stay quad-dominant",
        [side for side, value in (("qex", qex_stats["quadRatio"]),
                                  ("legacy", legacy_stats["quadRatio"]))
         if value < QUAD_RATIO_MIN]))
    delta_quads = abs(qex_stats["quadRatio"] - legacy_stats["quadRatio"])
    rows.append(row(
        "quad-ratio-delta", "%.5f" % qex_stats["quadRatio"], "%.5f" % legacy_stats["quadRatio"],
        delta_quads <= QUAD_RATIO_DELTA_MAX,
        "|delta| <= %.2f (measured %.5f)" % (QUAD_RATIO_DELTA_MAX, delta_quads),
        "one path may leave a few non-quads the other closed"))

    budgets = {}
    for side, stats in (("qex", qex_stats), ("legacy", legacy_stats)):
        budgets[side] = stats["faces"] / float(target) if target else 0.0
    rows.append(row(
        "budget", "%d (%.3fx)" % (qex_stats["faces"], budgets["qex"]),
        "%d (%.3fx)" % (legacy_stats["faces"], budgets["legacy"]),
        BUDGET_LOW <= budgets["qex"] <= BUDGET_HIGH
        and BUDGET_LOW <= budgets["legacy"] <= BUDGET_HIGH,
        "faces/target in [%.2f, %.2f]" % (BUDGET_LOW, BUDGET_HIGH),
        "agreement alone would pass if both paths collapsed; the budget pins both",
        [side for side, value in budgets.items()
         if not BUDGET_LOW <= value <= BUDGET_HIGH]))

    largest = max(qex_stats["faces"], legacy_stats["faces"])
    face_delta = abs(qex_stats["faces"] - legacy_stats["faces"]) / float(largest) if largest else 1.0
    rows.append(row(
        "face-delta", qex_stats["faces"], legacy_stats["faces"], face_delta <= FACE_RATIO_MAX,
        "|delta|/max <= %.2f (measured %.4f)" % (FACE_RATIO_MAX, face_delta),
        "the count itself is not a promise; the paths may spend the budget differently"))

    extents = {}
    for side, stats in (("qex", qex_stats), ("legacy", legacy_stats)):
        worst = 0.0
        for axis in range(3):
            base = input_stats["extents"][axis]
            if base > 0.0:
                worst = max(worst, abs(stats["extents"][axis] - base) / base)
        extents[side] = worst
    rows.append(row(
        "extent", "%.4f" % extents["qex"], "%.4f" % extents["legacy"],
        extents["qex"] <= EXTENT_TOLERANCE and extents["legacy"] <= EXTENT_TOLERANCE,
        "bbox extent vs input <= %.2f" % EXTENT_TOLERANCE,
        "per-vertex coordinates cannot be compared; the bounding box can",
        [side for side, value in extents.items() if value > EXTENT_TOLERANCE]))

    rows.append(row(
        "finite", qex_stats["finite"], legacy_stats["finite"],
        qex_stats["finite"] and legacy_stats["finite"], "no nan/inf",
        "a non-finite coordinate poisons every downstream number silently",
        [side for side, value in (("qex", qex_stats["finite"]),
                                  ("legacy", legacy_stats["finite"])) if not value]))
    return rows


# ------------------------------------------------------------------------- report


def display_path(path):
    """Relative to the repo when it can be (a --exe on another drive cannot)."""
    absolute = os.path.abspath(path)
    try:
        return os.path.relpath(absolute, ROOT)
    except ValueError:
        return absolute


def say(message):
    sys.stdout.write(message + "\n")
    sys.stdout.flush()


def fail(message):
    sys.stderr.write(message + "\n")
    sys.stderr.flush()


def show_fixture(name, target, input_stats, qex_result, legacy_result, rows, bytes_same):
    say("")
    say("qex_consistency: %s  target=%d  input faces=%d (triangulated) boundary=%d euler=%d"
        % (name, target, input_stats["triangles"], input_stats["boundaryEdges"],
           input_stats["euler"]))
    diagnostics = (qex_result or {}).get("diagnostics") or {}
    say("  qex path: fallbackIslands=%s coverageMin=%s (printed, not judged); "
        "exported bytes=%s" % (diagnostics.get("qexFallbackIslands"),
                               diagnostics.get("qexCoverageMin"),
                               "same (QEx fell back, or the switch changed nothing)"
                               if bytes_same else "different"))
    header = "  %-18s %-21s %-21s %-9s %s" % ("item", "qex", "legacy", "verdict", "limit")
    say(header)
    say("  " + "-" * (len(header) - 2))
    for entry in rows:
        verdict = "ok" if entry["ok"] else "FAIL"
        if not entry["ok"] and entry["failed"]:
            verdict = "FAIL:" + ",".join(entry["failed"])
        say("  %-18s %-21s %-21s %-9s %s"
            % (entry["item"], str(entry["qex"]), str(entry["legacy"]),
               verdict, entry["limit"]))


def main(argv):
    parser = argparse.ArgumentParser(
        description="Compare the QEx and legacy extraction paths on one input.")
    parser.add_argument("--exe", default=os.path.join(ROOT, DEFAULT_EXE),
                        help="autoremesher CLI (default %s)" % DEFAULT_EXE)
    parser.add_argument("--out", help="scratch directory (default a system temp directory)")
    parser.add_argument("--keep", action="store_true", help="keep the scratch directory")
    parser.add_argument("--timeout", type=float, default=900.0, help="seconds per CLI run")
    arguments = parser.parse_args(argv)

    if not os.path.isfile(arguments.exe):
        fail("qex_consistency: binary not found: %s" % arguments.exe)
        return 2
    workspace = arguments.out or tempfile.mkdtemp(prefix="qex-consistency-")
    if not os.path.isdir(workspace):
        os.makedirs(workspace)
    say("qex_consistency: exe=%s" % display_path(arguments.exe))
    say("qex_consistency: workspace=%s" % workspace)
    say("qex_consistency: qex = %s unset (src/core/extract/qexextractor.cpp); "
        "legacy = %s set (src/core/extract/quadextractor_*.cpp)" % (SWITCH, SWITCH))

    writers = {"sphere": write_sphere, "torus": write_torus, "cylinder": write_cylinder}
    failures = []
    executed = 0
    try:
        prepared = {}
        for mesh, writer in writers.items():
            path = os.path.join(workspace, mesh + ".obj")
            writer(path)
            prepared[mesh] = path
        for name, mesh, target, genus in FIXTURES:
            model = prepared[mesh]
            input_stats = mesh_stats(model)
            if input_stats["boundaryEdges"] or input_stats["nonManifoldEdges"]:
                fail("qex_consistency: fixture %s is not closed/manifold (%d boundary, %d "
                     "non-manifold edges); the fixture is wrong, not the extractor"
                     % (mesh, input_stats["boundaryEdges"], input_stats["nonManifoldEdges"]))
                return 2
            runs = {}
            for label, legacy in (("qex", False), ("legacy", True)):
                output = os.path.join(workspace, "%s-%s.obj" % (name, label))
                code, result, stderr = run_path(arguments.exe, model, output, target,
                                                legacy, arguments.timeout)
                executed += 1
                if code != 0:
                    for line in stderr.splitlines()[-4:]:
                        fail("qex_consistency: %s/%s stderr: %s" % (name, label, line))
                stats = mesh_stats(output) if os.path.isfile(output) else None
                runs[label] = (code, result, stats, output)
            qex, legacy_run = runs["qex"], runs["legacy"]
            if qex[0] != 0 or legacy_run[0] != 0 or qex[2] is None or legacy_run[2] is None:
                rows = compare(name, target, genus, input_stats,
                               (qex[0], qex[1], qex[2] or input_stats),
                               (legacy_run[0], legacy_run[1], legacy_run[2] or input_stats))
                rows = [entry for entry in rows if entry["item"] == "exit"]
                rows.append(row("exported-mesh", "missing" if qex[2] is None else "present",
                                "missing" if legacy_run[2] is None else "present", False,
                                "both present",
                                "a path that exits non-zero or writes no mesh is judged on "
                                "its exit code alone; the rest cannot be read"))
                bytes_same = False
            else:
                rows = compare(name, target, genus, input_stats,
                               (qex[0], qex[1], qex[2]), (legacy_run[0], legacy_run[1], legacy_run[2]))
                bytes_same = file_bytes(qex[3]) == file_bytes(legacy_run[3])
            show_fixture(name, target, input_stats, qex[1], legacy_run[1], rows, bytes_same)
            for entry in rows:
                if not entry["ok"]:
                    failures.append((name, entry))

        say("")
        say("qex_consistency: fallback -- a cover the QEx gate rejects must come from the legacy path")
        fallback_rows, fallback_runs = check_fallback(arguments.exe, workspace, arguments.timeout)
        executed += fallback_runs
        for entry in fallback_rows:
            status = "ok" if entry["ok"] else "FAIL"
            say("  %-20s %-28s %-10s %s" % (entry["item"], entry["qex"], status, entry["limit"]))
            if not entry["ok"]:
                failures.append(("fallback", entry))
    finally:
        if arguments.keep:
            say("qex_consistency: kept %s" % workspace)
        elif not arguments.out:
            shutil.rmtree(workspace, ignore_errors=True)

    say("")
    if failures:
        fail("qex_consistency: FAIL %d item(s) outside their band over %d path run(s)"
             % (len(failures), executed))
        for name, entry in failures:
            failed = ",".join(entry["failed"]) if entry["failed"] else "both"
            fail("  [%s] item=%s path=%s limit=%s measured qex=%s legacy=%s (%s)"
                 % (name, entry["item"], failed, entry["limit"],
                    entry["qex"], entry["legacy"], entry["detail"]))
        return 1
    say("qex_consistency: PASS %d fixture(s) x 2 paths + 1 fallback pair, %d run(s), "
        "every item inside its band" % (len(FIXTURES), executed))
    return 0


def file_bytes(path):
    with open(path, "rb") as handle:
        return handle.read()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
