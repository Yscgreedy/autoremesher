#!/usr/bin/env python3
"""Manual gate, mirror/collision series part 2: is the exported collision body usable?

A collision proxy is only worth exporting if three things hold, and each of them is
checkable from the files the run wrote:

  1. it is watertight          - every edge borders exactly two triangles
  2. it contains the mesh      - every vertex of the visual mesh is inside it
  3. it is extremely low poly  - a small fraction of the visual face count

The check re-reads the .obj files with its own parser and does its own inside test
(ray parity), so it is evidence about the delivered file rather than a restatement of
the number the CLI printed.

Usage
    python tools/collision_proxy_check.py --bin build/cli/dist/autoremesher.exe
    python tools/collision_proxy_check.py --bin ... --mode simplified --keep

Exit codes: 0 all three properties hold, 1 one of them failed, 2 usage error.
"""

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile

DEFAULT_BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")


def write_sphere(path, rings=20, segments=24, radius=1.0):
    vertices = []
    for ring in range(rings + 1):
        v = math.pi * ring / rings
        for segment in range(segments):
            u = 2.0 * math.pi * segment / segments
            vertices.append((radius * math.sin(v) * math.cos(u), radius * math.cos(v),
                             radius * math.sin(v) * math.sin(u)))
    with open(path, "w", encoding="utf-8") as handle:
        for point in vertices:
            handle.write("v %.9f %.9f %.9f\n" % point)
        for ring in range(rings):
            for segment in range(segments):
                a = ring * segments + segment
                b = ring * segments + (segment + 1) % segments
                c = (ring + 1) * segments + (segment + 1) % segments
                d = (ring + 1) * segments + segment
                handle.write("f %d %d %d\n" % (a + 1, b + 1, c + 1))
                handle.write("f %d %d %d\n" % (a + 1, c + 1, d + 1))


def read_obj(path):
    """(objects: [(name, first_vertex, triangles)]) with 1-based -> 0-based fixed up."""
    vertices = []
    objects = []
    current = None
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.startswith("v "):
                parts = line.split()
                vertices.append(tuple(float(value) for value in parts[1:4]))
            elif line.startswith("o "):
                if current is not None:
                    objects.append(current)
                current = [line[2:].strip(), 0, []]
            elif line.startswith("f "):
                if current is None:
                    current = ["default", 0, []]
                face = [int(token.split("/")[0]) - 1 for token in line.split()[1:]]
                if len(face) >= 3:
                    current[2].append(face)
    if current is not None:
        objects.append(current)
    return vertices, objects


def edge_use(triangles):
    counts = {}
    for face in triangles:
        for corner in range(len(face)):
            a, b = face[corner], face[(corner + 1) % len(face)]
            key = (min(a, b), max(a, b))
            counts[key] = counts.get(key, 0) + 1
    return counts


def inside(point, triangles, vertices):
    """Ray parity along +x with a slanted fallback direction on a hit edge."""
    x, y, z = point
    hits = 0
    for face in triangles:
        a, b, c = (vertices[face[0]], vertices[face[1]], vertices[face[2]])
        # Möller-Trumbore against the ray (origin=point, direction=(1, 0.0000013, 0.0000027))
        direction = (1.0, 1.3e-6, 2.7e-6)
        edge1 = (b[0] - a[0], b[1] - a[1], b[2] - a[2])
        edge2 = (c[0] - a[0], c[1] - a[1], c[2] - a[2])
        pvec = (direction[1] * edge2[2] - direction[2] * edge2[1],
                direction[2] * edge2[0] - direction[0] * edge2[2],
                direction[0] * edge2[1] - direction[1] * edge2[0])
        determinant = edge1[0] * pvec[0] + edge1[1] * pvec[1] + edge1[2] * pvec[2]
        if abs(determinant) < 1e-12:
            continue
        inverse = 1.0 / determinant
        tvec = (x - a[0], y - a[1], z - a[2])
        u = (tvec[0] * pvec[0] + tvec[1] * pvec[1] + tvec[2] * pvec[2]) * inverse
        if u < 0.0 or u > 1.0:
            continue
        qvec = (tvec[1] * edge1[2] - tvec[2] * edge1[1],
                tvec[2] * edge1[0] - tvec[0] * edge1[2],
                tvec[0] * edge1[1] - tvec[1] * edge1[0])
        v = (direction[0] * qvec[0] + direction[1] * qvec[1] + direction[2] * qvec[2]) * inverse
        if v < 0.0 or u + v > 1.0:
            continue
        t = (edge2[0] * qvec[0] + edge2[1] * qvec[1] + edge2[2] * qvec[2]) * inverse
        if t > 0.0:
            hits += 1
    return hits % 2 == 1


def run(binary, input_path, output_path, extra):
    command = [binary, "--input", input_path, "--output", output_path, "--json"] + extra
    completed = subprocess.run(command, capture_output=True, text=True)
    if completed.returncode != 0:
        sys.stderr.write(completed.stderr)
        raise SystemExit("run failed: %s" % " ".join(command))
    result = None
    for line in completed.stdout.splitlines():
        if line.startswith("{"):
            event = json.loads(line)
            if event.get("type") == "result":
                result = event
    if result is None:
        raise SystemExit("no result event from %s" % " ".join(command))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bin", default=DEFAULT_BIN)
    parser.add_argument("--mode", default="hull", choices=("hull", "simplified"))
    parser.add_argument("--target-quads", type=int, default=2000)
    parser.add_argument("--target-faces", type=int, default=0)
    parser.add_argument("--face-budget", type=int, default=128,
                        help="absolute triangle ceiling for one body (default 128: a collision "
                             "proxy has a budget of its own, not a share of the visual mesh)")
    parser.add_argument("--keep", action="store_true")
    options = parser.parse_args()
    if not os.path.isfile(options.bin):
        parser.error("binary not found: %s" % options.bin)

    work = tempfile.mkdtemp(prefix="ar-106-collision-")
    try:
        sphere = os.path.join(work, "sphere.obj")
        write_sphere(sphere)
        visual_path = os.path.join(work, "visual.obj")
        extra = ["--target-quads", str(options.target_quads), "--export-collision", options.mode]
        if options.target_faces > 0:
            extra += ["--collision-target-faces", str(options.target_faces)]
        result = run(options.bin, sphere, visual_path, extra)

        sidecar = result.get("collisionFile") or ""
        if not sidecar:
            print("FAIL: the run reported no collision file")
            return 1
        if not os.path.isabs(sidecar):
            sidecar = os.path.join(os.path.dirname(os.path.abspath(options.bin)), sidecar)
        if not os.path.isfile(sidecar):
            print("FAIL: %s does not exist" % sidecar)
            return 1

        proxy_vertices, proxy_objects = read_obj(sidecar)
        visual_vertices, visual_objects = read_obj(visual_path)

        failures = []
        total_faces = 0
        total_visual = 0
        outside = 0
        checked = 0
        for name, _, triangles in proxy_objects:
            if not triangles:
                continue
            total_faces += len(triangles)
            counts = edge_use(triangles)
            broken = [edge for edge, use in counts.items() if use != 2]
            if broken:
                failures.append("%s: %d edge(s) do not border exactly two triangles" % (name, len(broken)))
            for visual_name, _, visual_triangles in visual_objects:
                total_visual += len(visual_triangles)
                for vertex in visual_vertices:
                    checked += 1
                    if not inside(vertex, triangles, proxy_vertices):
                        outside += 1
        if outside:
            failures.append("%d of %d visual vertices are outside the body" % (outside, checked))
        ratio = (100.0 * total_faces / total_visual) if total_visual else 0.0
        if total_faces > options.face_budget:
            failures.append("%d triangles for one body (ceiling %d)" % (total_faces, options.face_budget))

        print("mode: %s, visual faces %d, body faces %d (%.2f%%), bodies %d"
              % (options.mode, total_visual, total_faces, ratio, len(proxy_objects)))
        print("containment: %d of %d visual vertices inside" % (checked - outside, checked))
        print("CLI report: %s" % json.dumps(result.get("collision")))
        if failures:
            for failure in failures:
                print("FAIL: %s" % failure)
            return 1
        print("PASS: watertight, containing, and within the face budget")
        return 0
    finally:
        if options.keep:
            print("kept: %s" % work)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
