#!/usr/bin/env python3
"""Gate: high-genus input loses its handles only when --simplify-genus asks. (#190)

Stage 1 item 3 plugs the narrow passages of an AI-generated surface, which is
where its genus comes from.  The fixture is twelve tori in a row: every torus is
one closed shell whose hole is one handle, so the input has genus 12, twelve
shells and no boundary, and a pass that "reduced genus" by deleting the model
would show up immediately as lost shells, lost area or an open surface.

The tori are built here, at a size the voxel pass can resolve, because the real
assets' tunnels sit below any usable grid (that is measured and documented in
docs/features.md).  The gate therefore proves the mechanism, not the assets: the
assertions are that the flag takes the genus down, that the shell count, the
closedness, the manifoldness and the volume all survive, and that the JSON block
counts what actually changed.

Usage
    python tools/gates/genus_gate.py [--exe PATH] [--keep DIR]

Exit codes: 0 every statement holds, 1 one of them does not, 2 usage/IO.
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

# Fixture shape, in median triangles edges: the closing radius below is three
# voxels, so the hole the pass has to see is a little narrower than six and the
# tube wall is comfortably thicker than that.
TORUS_COUNT = 12
RING_RADIUS = 6.5
TUBE_RADIUS = 4.0
RING_SEGMENTS = 44
TUBE_SEGMENTS = 18

# The rollback fixture (section 5) is a sphere-like surface of revolution with a
# thin annular slot cut in at the equator: the slot runs from the rim at
# SLOT_RADIUS inward to SLOT_TIP_RADIUS and the two sheets are joined by a fold,
# so the surface stays one closed shell of genus zero.  At the seal radius below
# the closing seals the slot, the annulus that bounds it is a genuine patch with
# two boundary loops, and excising it cuts that one shell in two.
SLOT_HALF_LENGTH = 12.0
SLOT_RADIUS = 10.0
SLOT_HALF_THICKNESS = 1.15
SLOT_TIP_RADIUS = 1.5
SLOT_RING_SEGMENTS = 48
SLOT_ARC_SEGMENTS = 26
SLOT_WALL_SEGMENTS = 3
SLOT_FOLD_SEGMENTS = 10


def write_torus(handle, centre, ring_radius, tube_radius, ring_segments, tube_segments):
    """One closed torus, quad split into triangles, outward winding."""
    base = len(handle["vertices"])
    for ring in range(ring_segments):
        theta = 2.0 * math.pi * ring / ring_segments
        for tube in range(tube_segments):
            phi = 2.0 * math.pi * tube / tube_segments
            radius = ring_radius + tube_radius * math.cos(phi)
            handle["vertices"].append((
                centre[0] + radius * math.cos(theta),
                centre[1] + radius * math.sin(theta),
                centre[2] + tube_radius * math.sin(phi),
            ))

    def index(ring, tube):
        return base + (ring % ring_segments) * tube_segments + (tube % tube_segments)

    for ring in range(ring_segments):
        for tube in range(tube_segments):
            a = index(ring, tube)
            b = index(ring + 1, tube)
            c = index(ring + 1, tube + 1)
            d = index(ring, tube + 1)
            handle["faces"].append((a, b, c))
            handle["faces"].append((a, c, d))


def slotted_profile():
    """The (x, radius) profile of the slot fixture, from the -x pole to the +x one.

    A point with radius zero is a pole and is emitted as a single vertex.  The
    slot sheets are the two flat rings at x = +-SLOT_HALF_THICKNESS and the fold
    joins them at the slot tip, which is what keeps the shell closed.
    """
    half_length = SLOT_HALF_LENGTH
    radius = SLOT_RADIUS
    half_thickness = SLOT_HALF_THICKNESS
    tip = SLOT_TIP_RADIUS

    def ellipse(theta):
        return (half_length * math.cos(theta), radius * math.sin(theta))

    points = [(-half_length, 0.0)]
    theta_inner = math.acos(-half_thickness / half_length)
    for step in range(1, SLOT_ARC_SEGMENTS + 1):
        theta = math.pi + (theta_inner - math.pi) * step / SLOT_ARC_SEGMENTS
        points.append(ellipse(theta))
    rim = points[-1][1]
    for step in range(1, SLOT_WALL_SEGMENTS + 1):
        points.append((-half_thickness, rim + (tip - rim) * step / SLOT_WALL_SEGMENTS))
    for step in range(1, SLOT_FOLD_SEGMENTS + 1):
        psi = math.pi * step / SLOT_FOLD_SEGMENTS
        points.append((-half_thickness * math.cos(psi), tip - half_thickness * math.sin(psi)))
    for step in range(1, SLOT_WALL_SEGMENTS + 1):
        points.append((half_thickness, tip + (rim - tip) * step / SLOT_WALL_SEGMENTS))
    theta_outer = math.acos(half_thickness / half_length)
    for step in range(0, SLOT_ARC_SEGMENTS + 1):
        theta = theta_outer + (0.0 - theta_outer) * step / SLOT_ARC_SEGMENTS
        points.append(ellipse(theta))
    return points


def write_slotted_sphere(handle):
    """One closed genus-zero shell with a thin annular slot at the equator."""
    rings = []
    for (x, radius) in slotted_profile():
        if radius <= 1e-9:
            handle["vertices"].append((x, 0.0, 0.0))
            rings.append(("pole", len(handle["vertices"]) - 1))
            continue
        base = len(handle["vertices"])
        for segment in range(SLOT_RING_SEGMENTS):
            angle = 2.0 * math.pi * segment / SLOT_RING_SEGMENTS
            handle["vertices"].append((x, radius * math.cos(angle), radius * math.sin(angle)))
        rings.append(("ring", base))

    for index in range(len(rings) - 1):
        kind0, start0 = rings[index]
        kind1, start1 = rings[index + 1]
        if kind0 == "pole" and kind1 == "ring":
            for segment in range(SLOT_RING_SEGMENTS):
                handle["faces"].append((start0, start1 + (segment + 1) % SLOT_RING_SEGMENTS, start1 + segment))
        elif kind0 == "ring" and kind1 == "pole":
            for segment in range(SLOT_RING_SEGMENTS):
                handle["faces"].append((start1, start0 + segment, start0 + (segment + 1) % SLOT_RING_SEGMENTS))
        else:
            for segment in range(SLOT_RING_SEGMENTS):
                next_segment = (segment + 1) % SLOT_RING_SEGMENTS
                v0, v1 = start0 + segment, start0 + next_segment
                v2, v3 = start1 + next_segment, start1 + segment
                handle["faces"].append((v0, v1, v2))
                handle["faces"].append((v0, v2, v3))


def write_obj(path, handle):
    with open(path, "w", encoding="utf-8", newline="\n") as out:
        for vertex in handle["vertices"]:
            out.write("v %.9f %.9f %.9f\n" % vertex)
        for face in handle["faces"]:
            out.write("f %d %d %d\n" % (face[0] + 1, face[1] + 1, face[2] + 1))


def parse_obj(path):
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


def triangle_area(vertices, face):
    p0, p1, p2 = vertices[face[0]], vertices[face[1]], vertices[face[2]]
    u = [p1[axis] - p0[axis] for axis in range(3)]
    v = [p2[axis] - p0[axis] for axis in range(3)]
    cross = [u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]]
    return 0.5 * math.sqrt(sum(component * component for component in cross))


def total_area(vertices, faces):
    return sum(triangle_area(vertices, face) for face in faces)


def signed_volume(vertices, faces):
    total = 0.0
    for face in faces:
        p0, p1, p2 = vertices[face[0]], vertices[face[1]], vertices[face[2]]
        total += (p0[0] * (p1[1] * p2[2] - p1[2] * p2[1])
            - p0[1] * (p1[0] * p2[2] - p1[2] * p2[0])
            + p0[2] * (p1[0] * p2[1] - p1[1] * p2[0]))
    return abs(total / 6.0)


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


def main():
    parser = argparse.ArgumentParser(description="genus reduction gate (#190).")
    parser.add_argument("--exe", default=DEFAULT_BIN, help="autoremesher binary (default %s)" % DEFAULT_BIN)
    parser.add_argument("--keep", metavar="DIR", help="keep the artifacts here instead of a temp dir")
    options = parser.parse_args()

    binary = options.exe if os.path.isabs(options.exe) else os.path.join(ROOT, options.exe)
    if not os.path.isfile(binary):
        print("genus: binary not found: %s" % options.exe, file=sys.stderr)
        return 2

    workspace = options.keep or tempfile.mkdtemp(prefix="genus_gate_")
    os.makedirs(workspace, exist_ok=True)
    failures = []
    try:
        handle = {"vertices": [], "faces": []}
        spacing = 2.0 * (RING_RADIUS + TUBE_RADIUS) + 4.0
        for torus in range(TORUS_COUNT):
            write_torus(handle, (torus * spacing, 0.0, 0.0), RING_RADIUS, TUBE_RADIUS,
                RING_SEGMENTS, TUBE_SEGMENTS)
        source_obj = os.path.join(workspace, "tori.obj")
        write_obj(source_obj, handle)
        vertices, faces = parse_obj(source_obj)
        source_area = total_area(vertices, faces)
        source_volume = signed_volume(vertices, faces)
        print("genus: fixture     %d torus/tori, %d vertices, %d triangles, area %.6f, volume %.6e"
              % (TORUS_COUNT, len(vertices), len(faces), source_area, source_volume))

        def check_only(extra, label, path=None):
            proc = run(binary, ["--input", path or source_obj, "--check-only", "--json", "--quiet"] + extra)
            if proc.returncode != 0:
                failures.append("%s exited %d: %s" % (label, proc.returncode, proc.stderr.strip()[:200]))
            result = last_result(proc.stdout)
            topology = (result.get("topology") or {}).get("input") or {}
            genus = (result.get("preprocess") or {}).get("genus") or {}
            return result, topology, genus

        # 1. As loaded: twelve separate handles, and nothing claiming otherwise.
        raw, raw_topology, raw_genus = check_only([], "the flag-off run")
        print("genus: as loaded   genus %s, %s shell(s), %s boundary edge(s), %s non-manifold edge(s)"
              % (raw_topology.get("genus"), raw_topology.get("components"),
                 raw_topology.get("boundaryEdges"), raw_topology.get("nonManifoldEdges")))
        if (raw_topology.get("boundaryEdges"), raw_topology.get("nonManifoldEdges")) != (0, 0):
            failures.append("the fixture is not closed and edge-manifold: %s boundary, %s non-manifold"
                            % (raw_topology.get("boundaryEdges"), raw_topology.get("nonManifoldEdges")))
        if raw_topology.get("components") != TORUS_COUNT:
            failures.append("the fixture has %s shell(s); %d tori were written"
                            % (raw_topology.get("components"), TORUS_COUNT))
        if abs(float(raw_topology.get("genus") or 0.0) - TORUS_COUNT) > 0.001:
            failures.append("the fixture reports genus %s; one hole per torus is %d"
                            % (raw_topology.get("genus"), TORUS_COUNT))
        if raw_genus:
            failures.append("a run without --simplify-genus reported a genus block")

        # 2. With the flag: every hole plugged, everything else intact.
        plugged, plugged_topology, genus_stats = check_only(
            ["--simplify-genus", "--genus-seal-radius", "3"], "the flagged run")
        print("genus: plugged     genus %s, %s shell(s), %s boundary edge(s), %s non-manifold edge(s), "
              "%s face(s)" % (plugged_topology.get("genus"), plugged_topology.get("components"),
                              plugged_topology.get("boundaryEdges"), plugged_topology.get("nonManifoldEdges"),
                              plugged_topology.get("faces")))
        print("genus: stats       %s" % json.dumps(genus_stats, sort_keys=True))
        if not genus_stats:
            failures.append("--simplify-genus reported no genus block")
        if int(genus_stats.get("tunnels_plugged") or 0) < TORUS_COUNT:
            failures.append("plugged %s tunnel(s); the fixture has %d"
                            % (genus_stats.get("tunnels_plugged"), TORUS_COUNT))
        if float(plugged_topology.get("genus") or 0.0) > 0.001:
            failures.append("genus is %s after the pass; twelve plugged tori are genus 0"
                            % plugged_topology.get("genus"))
        if plugged_topology.get("components") != TORUS_COUNT:
            failures.append("the pass left %s shell(s); the fixture had %d and plugging a tunnel must "
                            "not join or split shells" % (plugged_topology.get("components"), TORUS_COUNT))
        if (plugged_topology.get("boundaryEdges"), plugged_topology.get("nonManifoldEdges")) != (0, 0):
            failures.append("the plugged mesh is not closed and edge-manifold: %s boundary, %s non-manifold"
                            % (plugged_topology.get("boundaryEdges"), plugged_topology.get("nonManifoldEdges")))
        if int(genus_stats.get("faces_removed") or 0) <= 0:
            failures.append("the pass removed no faces, so nothing was excised")
        if int(genus_stats.get("cap_faces_added") or 0) <= 0:
            failures.append("the pass added no cap faces, so no loop was closed")
        if int(genus_stats.get("vertices_added") or 0) != 2 * int(genus_stats.get("tunnels_plugged") or 0):
            failures.append("cap centroids %s and plugged tunnels %s do not agree: every plugged tunnel "
                            "leaves exactly two loops, so it costs two centroids"
                            % (genus_stats.get("vertices_added"), genus_stats.get("tunnels_plugged")))
        if int(genus_stats.get("rejected_shell_split") or 0) != 0:
            failures.append("the pass had to undo itself to keep the shell count")

        # 3. The surface survives.  The plug is a patch where the tube was, so the
        #   area moves by the tube wall it replaced and the enclosed volume hardly
        #   at all: a pass that "reduced genus" by deleting the model fails here.
        source_area = float(raw.get("area") or 0.0)
        source_volume = float(raw.get("volume") or 0.0)
        plugged_area = float(plugged.get("area") or 0.0)
        plugged_volume = float(plugged.get("volume") or 0.0)
        print("genus: surface     area %.6f -> %.6f (%+.3f%%), volume %.6e -> %.6e (%+.3f%%)"
              % (source_area, plugged_area, 100.0 * (plugged_area - source_area) / source_area,
                 source_volume, plugged_volume,
                 100.0 * (plugged_volume - source_volume) / source_volume))
        if abs(plugged_area - source_area) > 0.05 * source_area:
            failures.append("the area moved by %.2f%%; plugging a tunnel replaces the tube wall and "
                            "must not reshape the model"
                            % (100.0 * abs(plugged_area - source_area) / source_area))
        # A plug can only add material, and on a torus the hole it fills is a real
        # share of the volume, so the band is one-sided: never shrink, never more
        # than the hole plus the two cap cones.
        change = (plugged_volume - source_volume) / source_volume
        if change < -0.02 or change > 0.25:
            failures.append("the enclosed volume moved by %+.2f%%, outside the -2%%..+25%% a plug can "
                            "account for" % (100.0 * change))
        if plugged.get("volume_closed") is not True:
            failures.append("the plugged mesh is not closed")

        # 4. Determinism: the same input and flags have to produce the same numbers.
        again, again_topology, again_genus = check_only(
            ["--simplify-genus", "--genus-seal-radius", "3"], "the repeated run")
        if again_genus != genus_stats or again_topology != plugged_topology:
            failures.append("two identical runs disagreed: %s/%s against %s/%s"
                            % (json.dumps(again_genus, sort_keys=True), json.dumps(again_topology, sort_keys=True),
                               json.dumps(genus_stats, sort_keys=True), json.dumps(plugged_topology, sort_keys=True)))

        # 5. Shell-split rollback must leave vertices and faces untouched.  The
        #   pass appends one centroid vertex per cap before it can tell that the
        #   annulus it excised was separating, so a discarded pass that forgets to
        #   take those vertices back out leaves orphaned points behind and the
        #   vertex count moves while the face count does not.  The fixture is the
        #   slotted sphere above: one closed genus-zero shell that the closing
        #   seals along the slot, so the pass has a real patch to reject.
        slot_path = os.path.join(workspace, "slotted.obj")
        slot_handle = {"vertices": [], "faces": []}
        write_slotted_sphere(slot_handle)
        write_obj(slot_path, slot_handle)
        rollback_raw, rollback_raw_topology, rollback_raw_genus = check_only(
            [], "the rollback fixture, flag off", slot_path)
        raw_vertices = rollback_raw.get("vertices")
        raw_faces = rollback_raw_topology.get("faces")
        print("genus: rollback    as loaded, %s vertex/vertices, %s face(s), %s shell(s), genus %s"
              % (raw_vertices, raw_faces, rollback_raw_topology.get("components"),
                 rollback_raw_topology.get("genus")))
        if rollback_raw_genus:
            failures.append("the rollback fixture reported a genus block without --simplify-genus")
        if rollback_raw_topology.get("components") != 1:
            failures.append("the rollback fixture is %s shell(s); the slot has to leave it one closed shell"
                            % rollback_raw_topology.get("components"))
        if (rollback_raw_topology.get("boundaryEdges"), rollback_raw_topology.get("nonManifoldEdges")) != (0, 0):
            failures.append("the rollback fixture is not closed and edge-manifold: %s boundary, %s non-manifold"
                            % (rollback_raw_topology.get("boundaryEdges"), rollback_raw_topology.get("nonManifoldEdges")))
        if abs(float(rollback_raw_topology.get("genus") or 0.0)) > 0.001:
            failures.append("the rollback fixture reports genus %s; a sphere with a slot is genus zero"
                            % rollback_raw_topology.get("genus"))

        rollback_res, rollback_topology, rollback_genus = check_only(
            ["--simplify-genus", "--genus-seal-radius", "3"], "the rollback run", slot_path)
        print("genus: rollback    rejected_shell_split %s, tunnels_plugged %s, vertices_added %s, "
              "vertices %s -> %s, faces %s -> %s"
              % (rollback_genus.get("rejected_shell_split"), rollback_genus.get("tunnels_plugged"),
                 rollback_genus.get("vertices_added"), raw_vertices, rollback_res.get("vertices"),
                 raw_faces, rollback_topology.get("faces")))
        if int(rollback_genus.get("rejected_shell_split") or 0) < 1:
            failures.append("the rollback fixture did not reach the shell-split guard")
        if int(rollback_genus.get("tunnels_plugged") or 0) != 0:
            failures.append("a discarded pass reported %s plugged tunnel(s)"
                            % rollback_genus.get("tunnels_plugged"))
        if int(rollback_genus.get("vertices_added") or 0) != 0:
            failures.append("a discarded pass reported %s added vertices"
                            % rollback_genus.get("vertices_added"))
        if rollback_res.get("vertices") != raw_vertices:
            failures.append("the discarded pass left %s vertex/vertices against %s: the cap centroids it "
                            "appended outlived the faces that referenced them"
                            % (rollback_res.get("vertices"), raw_vertices))
        if rollback_topology.get("faces") != raw_faces:
            failures.append("the discarded pass changed the face count: %s against %s"
                            % (rollback_topology.get("faces"), raw_faces))
        if rollback_topology.get("components") != 1:
            failures.append("the discarded pass left %s shell(s); the fixture is one"
                            % rollback_topology.get("components"))
    finally:
        if options.keep is None:
            shutil.rmtree(workspace, ignore_errors=True)

    if failures:
        for failure in failures:
            print("genus: FAIL: %s" % failure, file=sys.stderr)
        return 1
    print("genus: PASS (twelve handles plugged, shells, closedness, manifoldness, area, volume and "
          "determinism all preserved; the rejected shell split rolled back to the input vertex and "
          "face counts)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
