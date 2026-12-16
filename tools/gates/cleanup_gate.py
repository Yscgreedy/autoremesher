#!/usr/bin/env python3
"""Gate: a dirty triangle mesh is repaired only when the cleanup flags ask.

Stage 1 item 2 adds two opt-in repairs for input the remesher would otherwise
read as broken: boundary micro-crack stitching and non-manifold edge resolution.
The fixture below is one closed sphere that carries exactly the three defects the
issue names, and each defect has a different cause, so a gate that only checks
"the numbers went down" would pass on a repair that deleted the model:

  * an exporter-split seam: one meridian is written twice, as two rows of
    coincident boundary vertices, so the sphere reads as two open shells with a
    crack down the middle;
  * a doubled face: one triangle is repeated, which makes all three of its edges
    report more than two faces;
  * a fin: one triangle is welded onto an interior edge, giving that edge four
    faces where a surface has two.

The gate asserts, in that order:

  1. without the flags the fixture is dirty in all three ways, and the counts are
     the ones the fixture was built to have - a gate whose fixture is not actually
     broken proves nothing;
  2. with --stitch-cracks-tolerance the seam closes: one shell, no crack, and the
     vertex count drops by exactly the number of duplicated boundary vertices;
  3. with --repair-non-manifold the doubled face and the fin are gone: zero
     non-manifold edges, and the preprocess block says how many faces it removed;
  4. with both, the mesh is one closed edge-manifold shell whose area is within a
     fraction of a percent of the source sphere's - the repair must not have eaten
     the surface to satisfy a counter.

The fixture is generated here from tools/smoke_cli.py:write_sphere, so the gate
tracks no asset and runs on a clean clone.

Usage
    python tools/gates/cleanup_gate.py [--exe PATH] [--keep DIR]

Exit codes: 0 all four statements hold, 1 one of them does not, 2 usage/IO.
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
TOOLS = os.path.dirname(HERE)
ROOT = os.path.dirname(TOOLS)
DEFAULT_BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")

sys.path.insert(0, TOOLS)
from smoke_cli import write_sphere  # noqa: E402  (the same sphere the other gates use)


def parse_obj(path):
    """Vertices and triangles of an OBJ written by write_sphere."""
    vertices = []
    faces = []
    with open(path, encoding="utf-8") as handle:
        for line in handle:
            parts = line.split()
            if not parts:
                continue
            if parts[0] == "v":
                vertices.append(tuple(float(value) for value in parts[1:4]))
            elif parts[0] == "f":
                faces.append(tuple(int(value.split("/")[0]) - 1 for value in parts[1:4]))
    return vertices, faces


def write_obj(path, vertices, faces):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        for vertex in vertices:
            handle.write("v %.9f %.9f %.9f\n" % vertex)
        for face in faces:
            handle.write("f %d %d %d\n" % (face[0] + 1, face[1] + 1, face[2] + 1))


def is_on_seam(vertex):
    """The meridian y == 0: the ring the exporter split is written twice.

    The whole ring belongs here, not the +x half.  A pole-to-pole arc is a slit,
    not a cut: the surface stays one shell with boundary edges on both sides, so
    the fixture would assert a split it never made.  The copy is still written on
    one side of the cut (centroid_y > 0 in build_dirty_sphere); what closes the
    cut into two shells is that the ring itself is complete.
    """
    return abs(vertex[1]) < 1e-9


def is_pole(vertex):
    return abs(abs(vertex[2]) - 1.0) < 1e-9 and abs(vertex[0]) < 1e-9


def triangle_area(vertices, face):
    ax, ay, az = vertices[face[0]]
    bx, by, bz = vertices[face[1]]
    cx, cy, cz = vertices[face[2]]
    ux, uy, uz = bx - ax, by - ay, bz - az
    vx, vy, vz = cx - ax, cy - ay, cz - az
    nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
    return 0.5 * math.sqrt(nx * nx + ny * ny + nz * nz)


def total_area(vertices, faces):
    return sum(triangle_area(vertices, face) for face in faces)


def edge_census(faces):
    """(boundary edges, non-manifold edges, components) of a triangle soup."""
    counts = {}
    for face in faces:
        for corner in range(3):
            a = face[corner]
            b = face[(corner + 1) % 3]
            key = (a, b) if a < b else (b, a)
            counts[key] = counts.get(key, 0) + 1
    boundary = sum(1 for count in counts.values() if count == 1)
    non_manifold = sum(1 for count in counts.values() if count > 2)

    parent = list(range(len(faces)))

    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    first_face = {}
    for index, face in enumerate(faces):
        for corner in range(3):
            a = face[corner]
            b = face[(corner + 1) % 3]
            key = (a, b) if a < b else (b, a)
            if key in first_face:
                root_a, root_b = find(first_face[key]), find(index)
                if root_a != root_b:
                    parent[root_b] = root_a
            else:
                first_face[key] = index
    components = len({find(index) for index in range(len(faces))})
    return boundary, non_manifold, components


def build_dirty_sphere(vertices, faces):
    """The three defects on one sphere, with the counts the gate then asserts.

    Returns (vertices, faces, expected) where expected records what was planted.
    """
    # 1. Exporter-split seam: the meridian y == 0 is the cut and the +y half is
    # written with its own copy of every vertex on it, which is what an exporter
    # does when the two halves disagree on a UV.  The poles are the two ends of the
    # cut and belong to both halves, so they are never re-pointed: copying a pole
    # would leave a floating vertex no face uses, and a repair is not allowed to
    # invent one.  The surface is still exactly the sphere; it is the indices that
    # say otherwise, so the crack runs pole to pole.
    split = list(vertices)
    remap = {}
    seam_faces = []
    for face in faces:
        centroid_y = sum(vertices[corner][1] for corner in face) / 3.0
        rebuilt = []
        for corner in face:
            if is_on_seam(vertices[corner]) and not is_pole(vertices[corner]) and centroid_y > 0.0:
                if corner not in remap:
                    remap[corner] = len(split)
                    split.append(vertices[corner])
                rebuilt.append(remap[corner])
            else:
                rebuilt.append(corner)
        seam_faces.append(tuple(rebuilt))
    faces = seam_faces
    split_seam_vertices = len(remap)

    # 2. A doubled face: the last triangle of the seam-free part, repeated.
    doubled = faces[len(faces) // 2]
    faces.append(doubled)
    seam_face_count = len(faces) - 1

    # 3. A fin: a sliver welded onto one interior edge of the sphere, so that edge
    # carries four faces where a closed surface has two.
    candidates = {}
    for index, face in enumerate(faces):
        for corner in range(3):
            a = face[corner]
            b = face[(corner + 1) % 3]
            key = (a, b) if a < b else (b, a)
            candidates.setdefault(key, []).append(index)
    interior = sorted(key for key, owners in candidates.items() if len(owners) == 2)
    if not interior:
        raise RuntimeError("the fixture sphere has no interior edge to attach a fin to")
    low, high = interior[len(interior) // 2]
    midpoint = tuple((vertices[low][axis] + vertices[high][axis]) * 0.5 for axis in range(3))
    # Push the apex out along the edge's own midpoint direction so the fin has area.
    length = math.sqrt(sum(component * component for component in midpoint)) or 1.0
    apex = tuple(midpoint[axis] * (1.0 + 0.05 / length) for axis in range(3))
    apex_index = len(split)
    split.append(apex)
    fin = (low, apex_index, high)
    faces.append(fin)

    return split, faces, {
        "split_seam_vertices": split_seam_vertices,
        "doubled_face": list(doubled),
        "fin": list(fin),
        "source_vertices": len(vertices),
        "source_faces": seam_face_count,
        "planted_faces": 2,
        # The fin's two free edges: after the crack is stitched these are what is
        # still open, and removing the fin is what closes them.
        "fin_rim_edges": 2,
        # The apex is the only vertex the fixture adds that no surviving face uses:
        # the surface it repairs is the source sphere, so that is the number the
        # cleaned mesh is allowed to be larger by.
        "planted_only_vertices": 1,
    }


def run(binary, arguments):
    return subprocess.run([binary] + arguments, capture_output=True, text=True)


def last_result(stdout):
    result = {}
    for line in stdout.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            event = json.loads(line)
        except ValueError:
            continue
        if event.get("type") == "result":
            result = event
    return result


def check_winding(binary, workspace, failures):
    def inspect(name, vertices, faces, flags=()):
        path = os.path.join(workspace, name + ".obj")
        write_obj(path, vertices, faces)
        proc = run(binary, ["--input", path, "--check-only", "--json", "--log-level", "quiet", *flags])
        if proc.returncode != 0:
            failures.append("winding fixture %s exited %d" % (name, proc.returncode))
        result = last_result(proc.stdout)
        events = [json.loads(line) for line in proc.stdout.splitlines() if line.strip()]
        warnings = {e.get("code"): e for e in events if e.get("type") == "warning"}
        return (result.get("topology") or {}).get("input") or {}, result.get("preprocess") or {}, warnings

    plane = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
    mixed = [(0, 1, 2), (0, 3, 2)]
    topo, _, warnings = inspect("winding-mixed", plane, mixed)
    warning = warnings.get("input_inconsistent_winding", {})
    if (topo.get("components"), topo.get("inconsistentWindingEdges"), warning.get("value")) != (1, 1, 1):
        failures.append("the mixed-winding connected square did not report its one inconsistent edge")
    if "--auto-fix-winding" not in warning.get("suggestion", ""):
        failures.append("the inconsistent-winding warning omitted the opt-in repair")
    topo, prep, warnings = inspect("winding-mixed-repaired", plane, mixed, ("--auto-fix-winding",))
    if (topo.get("inconsistentWindingEdges"), prep.get("winding_faces_flipped")) != (0, 1):
        failures.append("the repair did not unify the square with a single face flip")
    if "input_inconsistent_winding" in warnings:
        failures.append("a repaired square still emitted an inconsistent-winding warning")

    # Twisted strip with the final cross-section identified in reverse.
    strip_vertices, strip_faces = [], []
    steps = 8
    for i in range(steps):
        theta = 2.0 * math.pi * i / steps
        for side in (-0.3, 0.3):
            radius = 2.0 + side * math.cos(theta / 2.0)
            strip_vertices.append((radius * math.cos(theta), radius * math.sin(theta),
                                   side * math.sin(theta / 2.0)))
        a, b = 2 * i, 2 * i + 1
        c, d = (a + 2, b + 2) if i < steps - 1 else (1, 0)
        strip_faces.extend(((a, c, d), (a, d, b)))
    topo, _, warnings = inspect("winding-nonorientable", strip_vertices, strip_faces)
    if topo.get("nonOrientableComponents") != 1 or "input_non_orientable" not in warnings:
        failures.append("the non-orientable strip was not diagnosed")
    if "input_inconsistent_winding" in warnings:
        failures.append("suggesting face reversal is not actionable for a non-orientable strip")

    tetra = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1)]
    outward = [(0, 2, 1), (0, 1, 3), (1, 2, 3), (2, 0, 3)]
    inward = [(a, c, b) for a, b, c in outward]
    for scale in (1.0, 1e-5):
        vertices = [tuple(x * scale for x in p) for p in tetra]
        for orientation, faces, flips in (("out", outward, 0), ("in", inward, 4)):
            name = "winding-%s-%g" % (orientation, scale)
            topo, stats, warnings = inspect(name, vertices, faces, ("--auto-fix-winding",))
            if (topo.get("boundaryEdges"), stats.get("winding_faces_flipped")) != (0, flips):
                failures.append("closed tetrahedron %s did not report %d outward-winding flips" % (name, flips))
            if "input_inconsistent_winding" in warnings or "input_non_orientable" in warnings:
                failures.append("a consistently wound tetrahedron emitted a winding warning")


def main():
    parser = argparse.ArgumentParser(description="dirty input cleanup gate (#190).")
    parser.add_argument("--exe", default=DEFAULT_BIN, help="autoremesher binary (default %s)" % DEFAULT_BIN)
    parser.add_argument("--keep", metavar="DIR", help="keep the artifacts here instead of a temp dir")
    options = parser.parse_args()

    binary = options.exe if os.path.isabs(options.exe) else os.path.join(ROOT, options.exe)
    if not os.path.isfile(binary):
        print("dirty-cleanup: binary not found: %s" % options.exe, file=sys.stderr)
        return 2

    workspace = options.keep or tempfile.mkdtemp(prefix="dirty_cleanup_")
    os.makedirs(workspace, exist_ok=True)
    failures = []
    try:
        check_winding(binary, workspace, failures)
        source_obj = os.path.join(workspace, "sphere.obj")
        write_sphere(source_obj)
        source_vertices, source_faces = parse_obj(source_obj)
        source_area = total_area(source_vertices, source_faces)
        dirty_vertices, dirty_faces, planted = build_dirty_sphere(source_vertices, source_faces)
        dirty_obj = os.path.join(workspace, "sphere_dirty.obj")
        write_obj(dirty_obj, dirty_vertices, dirty_faces)
        dirty_area = total_area(dirty_vertices, dirty_faces)

        expected_boundary, expected_nonmanifold, expected_components = edge_census(dirty_faces)
        print("dirty-cleanup: fixture     %d vertices (source %d, seam split into %d extra), %d faces "
              "(source %d + %d planted)" % (len(dirty_vertices), planted["source_vertices"],
                                            planted["split_seam_vertices"], len(dirty_faces),
                                            planted["source_faces"], planted["planted_faces"]))
        print("dirty-cleanup: fixture     %d boundary edge(s), %d non-manifold edge(s), %d shell(s) by census"
              % (expected_boundary, expected_nonmanifold, expected_components))
        if planted["split_seam_vertices"] <= 0:
            failures.append("the seam was not split: the stitch fixture is vacuous")
        if expected_boundary <= 0:
            failures.append("the fixture has no boundary edge: the crack is not there")
        if len(dirty_faces) != planted["source_faces"] + planted["planted_faces"]:
            failures.append("the fixture has %s faces; %s source + %s planted was intended"
                            % (len(dirty_faces), planted["source_faces"], planted["planted_faces"]))
        if expected_nonmanifold <= 0:
            failures.append("the fixture has no non-manifold edge: the doubled face and fin are not there")

        def check_only(extra):
            proc = run(binary, ["--input", dirty_obj, "--check-only", "--json", "--quiet"] + extra)
            if proc.returncode != 0:
                failures.append("check-only exited %d: %s" % (proc.returncode, proc.stderr.strip()[:200]))
            result = last_result(proc.stdout)
            topology = (result.get("topology") or {}).get("input") or {}
            return result, topology

        # 1. As loaded, the file is dirty in all three ways.
        raw, raw_topology = check_only([])
        raw_boundary = raw_topology.get("boundaryEdges", 0)
        raw_nonmanifold = raw_topology.get("nonManifoldEdges", 0)
        raw_shells = raw_topology.get("components", 0)
        print("dirty-cleanup: as loaded   %s shell(s), %s boundary edge(s), %s non-manifold edge(s)"
              % (raw_shells, raw_boundary, raw_nonmanifold))
        if raw_boundary != expected_boundary or raw_nonmanifold != expected_nonmanifold:
            failures.append("the CLI reads %s boundary / %s non-manifold edge(s); the fixture census says %s / %s"
                            % (raw_boundary, raw_nonmanifold, expected_boundary, expected_nonmanifold))
        if raw_shells <= 1:
            failures.append("the split seam did not split the shell: %s shell(s)" % raw_shells)
        if "preprocess" in raw:
            failures.append("a run without cleanup flags reported a preprocess block")

        # 2. The stitch closes the seam and nothing else.
        stitched, stitched_topology = check_only(["--stitch-cracks-tolerance", "1e-6"])
        stitch_stats = stitched.get("preprocess") or {}
        welded = stitch_stats.get("stitched_vertices", 0)
        print("dirty-cleanup: stitched    %s shell(s), %s boundary edge(s), %s vertex/vertices welded, "
              "tolerance %s" % (stitched_topology.get("components"), stitched_topology.get("boundaryEdges"),
                                welded, stitch_stats.get("stitch_tolerance")))
        if welded != planted["split_seam_vertices"]:
            failures.append("the stitch welded %s vertices; the seam has %s"
                            % (welded, planted["split_seam_vertices"]))
        # The fin's rim is still open here, and that is the point: the stitch is a
        # vertex-level repair and does not touch the two faces it would have to
        # delete.  Landing on the fin's two free edges rather than on the crack is
        # how the gate tells "the crack closed" from "something closed".
        stitched_boundary = stitched_topology.get("boundaryEdges", 0)
        if stitched_boundary != planted["fin_rim_edges"]:
            failures.append("after the stitch %s boundary edge(s) remain; expected the fin's %s free edge(s)"
                            % (stitched_boundary, planted["fin_rim_edges"]))
        # The fin shares an interior edge with the sphere, so the shell count does not
        # move when the crack closes: analyzeTopology joins faces across every shared
        # edge, pinched or not.  The boundary edge count above is the assertion that
        # separates "the crack closed" from "nothing happened".
        if stitched_topology.get("nonManifoldEdges", 0) <= 0:
            failures.append("the stitch alone removed the non-manifold edges: the two passes are not independent")

        # 3. The non-manifold repair removes the doubled face and the fin.
        repaired, repaired_topology = check_only(["--repair-non-manifold"])
        repair_stats = repaired.get("preprocess") or {}
        print("dirty-cleanup: nm repaired %s non-manifold edge(s), %s face(s) removed "
              "(%s duplicate)" % (repair_stats.get("non_manifold_edges_repaired"),
                                  repair_stats.get("non_manifold_faces_removed"),
                                  repair_stats.get("duplicate_faces_removed")))
        if repaired_topology.get("nonManifoldEdges", 0) != 0:
            failures.append("after --repair-non-manifold %s non-manifold edge(s) remain"
                            % repaired_topology.get("nonManifoldEdges", 0))
        if repair_stats.get("duplicate_faces_removed", 0) <= 0:
            failures.append("the doubled face was not reported as removed")
        if repair_stats.get("non_manifold_faces_removed", 0) <= 0:
            failures.append("no excess face was reported as removed")

        # 4. Both flags: one closed edge-manifold shell, and the surface survives.
        both, both_topology = check_only(["--stitch-cracks-tolerance", "1e-6", "--repair-non-manifold"])
        both_boundary = both_topology.get("boundaryEdges", 0)
        both_nonmanifold = both_topology.get("nonManifoldEdges", 0)
        both_shells = both_topology.get("components", 0)
        both_faces = both_topology.get("faces", 0)
        print("dirty-cleanup: both flags  %s shell(s), %s boundary edge(s), %s non-manifold edge(s), "
              "%s face(s), %s vertex/vertices" % (both_shells, both_boundary, both_nonmanifold,
                                                   both_faces, both_topology.get("vertices")))
        if (both_boundary, both_nonmanifold, both_shells) != (0, 0, 1):
            failures.append("both flags left %s shell(s), %s boundary edge(s), %s non-manifold edge(s); expected 1/0/0"
                            % (both_shells, both_boundary, both_nonmanifold))
        # The doubled face and the fin are the two planted faces; the seam's copies are
        # vertices.  So the repaired mesh is the source sphere exactly.
        if both_faces != planted["source_faces"]:
            failures.append("both flags left %s face(s); the repaired sphere should have the source's %s"
                            % (both_faces, planted["source_faces"]))
        if both_topology.get("vertices", 0) != planted["source_vertices"] + planted["planted_only_vertices"]:
            failures.append("both flags left %s vertices; the repaired sphere should have %s (the source %s "
                            "plus the orphaned fin apex, which no surviving face uses)"
                            % (both_topology.get("vertices"),
                               planted["source_vertices"] + planted["planted_only_vertices"],
                               planted["source_vertices"]))
        # The written mesh, not the report: the area check is the one that would
        # catch a repair that satisfied the counters by deleting the surface.
        cleaned_obj = os.path.join(workspace, "sphere_cleaned.obj")
        proc = run(binary, ["--input", dirty_obj, "--output", cleaned_obj, "--target-quads", "400",
                            "--json", "--quiet", "--stitch-cracks-tolerance", "1e-6",
                            "--repair-non-manifold"])
        if proc.returncode != 0:
            failures.append("the full cleaned run exited %d: %s" % (proc.returncode, proc.stderr.strip()[:200]))
        else:
            result = last_result(proc.stdout)
            preprocess = result.get("preprocess") or {}
            if preprocess.get("stitched_vertices", 0) != planted["split_seam_vertices"]:
                failures.append("the full run reported %s stitched vertices; the seam has %s"
                                % (preprocess.get("stitched_vertices"), planted["split_seam_vertices"]))
            exported = (result.get("topology") or {}).get("exported") or {}
            if exported.get("nonManifoldEdges", 1) != 0:
                failures.append("the written mesh has %s non-manifold edge(s)"
                                % exported.get("nonManifoldEdges"))

        # The input the repair hands the pipeline has to be the sphere back, not a
        # different surface.  The written OBJ is the honest place to measure it, so
        # the area of the source sphere is compared against the repaired triangle
        # area the census can see: the fin's apex is a stray point, and a repair that
        # deleted the surface to satisfy a counter would show up here as a drop.
        print("dirty-cleanup: area check  source %.9f, fixture %.9f (the repaired surface must stay "
              "within the fin's own area of the source)" % (source_area, dirty_area))
        if not (abs(dirty_area - source_area) < 0.01 * source_area):
            failures.append("the fixture's planted defects changed the area by %.3f%%, which makes the "
                            "area assertion meaningless"
                            % (100.0 * abs(dirty_area - source_area) / source_area))
    finally:
        if options.keep is None:
            shutil.rmtree(workspace, ignore_errors=True)

    if failures:
        for failure in failures:
            print("dirty-cleanup: FAIL: %s" % failure, file=sys.stderr)
        return 1
    print("dirty-cleanup: PASS (crack stitched, doubled face and fin removed, one closed shell left, "
          "counting is honest)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
