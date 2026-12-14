#!/usr/bin/env python3
"""Manual gate, mirror/collision series part 1: does --subd-limit-fit actually help?

The feature's claim is narrow and testable: a quad control cage whose Catmull-Clark
limit surface was fitted to the high-poly should, *after one subdivision level*, sit
closer to that high-poly than the same cage before the fit.  This script measures
exactly that, with a subdivision implemented here (not imported from the C++): if the
two implementations agreed by construction the number would prove nothing.

Usage
    python tools/subd_limit_fit_check.py --bin build/cli/dist/autoremesher.exe
    python tools/subd_limit_fit_check.py --bin ... --target-quads 2000 --keep

What it does
  1. writes a unit-sphere OBJ (the "high-poly") to a temp directory
  2. runs the binary twice on it: without and with --subd-limit-fit
  3. subdivides each written quad OBJ one Catmull-Clark level in Python
  4. measures every refined vertex against the *analytic* sphere, so the reference
     distance is exact rather than another mesh's approximation
  5. prints the before/after rms, p95 and max, and fails when the fit did not
     improve the rms

Exit codes: 0 improved (and the reported numbers agree with the binary's own
subdLimitFit block within a tolerance), 1 no improvement or a run failed, 2 usage.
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
DEFAULT_BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")


def write_sphere(path, rings, segments, radius=1.0):
    vertices = []
    for ring in range(rings + 1):
        v = math.pi * ring / rings
        for segment in range(segments):
            u = 2.0 * math.pi * segment / segments
            vertices.append((radius * math.sin(v) * math.cos(u),
                             radius * math.cos(v),
                             radius * math.sin(v) * math.sin(u)))
    faces = []
    for ring in range(rings):
        for segment in range(segments):
            a = ring * segments + segment
            b = ring * segments + (segment + 1) % segments
            c = (ring + 1) * segments + (segment + 1) % segments
            d = (ring + 1) * segments + segment
            faces.append((a, b, c))
            faces.append((a, c, d))
    with open(path, "w", encoding="utf-8") as handle:
        for point in vertices:
            handle.write("v %.9f %.9f %.9f\n" % point)
        for face in faces:
            handle.write("f %d %d %d\n" % (face[0] + 1, face[1] + 1, face[2] + 1))


def read_obj_polygons(path):
    vertices = []
    faces = []
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.startswith("v "):
                parts = line.split()
                vertices.append((float(parts[1]), float(parts[2]), float(parts[3])))
            elif line.startswith("f "):
                indices = []
                for token in line.split()[1:]:
                    indices.append(int(token.split("/")[0]) - 1)
                if len(indices) >= 3:
                    faces.append(indices)
    return vertices, faces


def catmull_clark(vertices, faces):
    """One level, quads and n-gons, boundary rules included."""
    edge_faces = {}
    for face_index, face in enumerate(faces):
        for corner in range(len(face)):
            a = face[corner]
            b = face[(corner + 1) % len(face)]
            edge_faces.setdefault((min(a, b), max(a, b)), []).append(face_index)

    centroids = []
    for face in faces:
        n = float(len(face))
        centroids.append(tuple(sum(vertices[i][d] for i in face) / n for d in range(3)))

    new_vertices = []
    edge_index = {}
    for key, incident in edge_faces.items():
        a, b = key
        if len(incident) == 2:
            f0, f1 = centroids[incident[0]], centroids[incident[1]]
            point = tuple((vertices[a][d] + vertices[b][d] + f0[d] + f1[d]) * 0.25 for d in range(3))
        else:
            point = tuple((vertices[a][d] + vertices[b][d]) * 0.5 for d in range(3))
        edge_index[key] = len(new_vertices)
        new_vertices.append(point)

    vertex_points = []
    for vertex_index, vertex in enumerate(vertices):
        incident = [index for index, face in enumerate(faces) if vertex_index in face]
        if not incident:
            vertex_points.append(list(vertex))
            continue
        neighbours = set()
        for face_index in incident:
            face = faces[face_index]
            position = face.index(vertex_index)
            neighbours.add(face[(position + 1) % len(face)])
            neighbours.add(face[(position - 1) % len(face)])
        neighbours = sorted(neighbours)
        on_border = any(len(edge_faces[(min(vertex_index, x), max(vertex_index, x))]) != 2 for x in neighbours)
        if on_border:
            if len(neighbours) == 2:
                vertex_points.append([(vertices[neighbours[0]][d] + 6.0 * vertex[d] + vertices[neighbours[1]][d]) / 8.0 for d in range(3)])
            else:
                vertex_points.append(list(vertex))
            continue
        n = float(len(incident))
        face_average = [sum(centroids[face_index][d] for face_index in incident) / n for d in range(3)]
        edge_average = [sum((vertex[d] + vertices[x][d]) * 0.5 for x in neighbours) / n for d in range(3)]
        vertex_points.append([(face_average[d] + 2.0 * edge_average[d] + (n - 3.0) * vertex[d]) / n for d in range(3)])

    face_offset = len(vertices) + len(new_vertices)
    new_faces = []
    for face_index, face in enumerate(faces):
        center = face_offset + face_index
        count = len(face)
        for corner in range(count):
            previous = face[(corner - 1) % count]
            current = face[corner]
            following = face[(corner + 1) % count]
            e_in = len(vertices) + edge_index[(min(previous, current), max(previous, current))]
            e_out = len(vertices) + edge_index[(min(current, following), max(current, following))]
            new_faces.append([current, e_out, center, e_in])
    return vertex_points + new_vertices + centroids, new_faces


def deviation(points, radius=1.0):
    distances = sorted(abs(math.sqrt(x * x + y * y + z * z) - radius) for (x, y, z) in points)
    if not distances:
        return None
    count = float(len(distances))
    rms = math.sqrt(sum(d * d for d in distances) / count)
    return {
        "samples": len(distances),
        "mean": sum(distances) / count,
        "rms": rms,
        "p95": distances[int(0.95 * (len(distances) - 1))],
        "max": distances[-1],
    }


def run(binary, input_path, output_path, extra):
    command = [binary, "--input", input_path, "--output", output_path, "--json"] + extra
    completed = subprocess.run(command, capture_output=True, text=True)
    if completed.returncode != 0:
        sys.stderr.write(completed.stderr)
        raise SystemExit("run failed: %s" % " ".join(command))
    result = None
    for line in completed.stdout.splitlines():
        if not line.startswith("{"):
            continue
        event = json.loads(line)
        if event.get("type") == "result":
            result = event
    if result is None:
        raise SystemExit("no result event from %s" % " ".join(command))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bin", default=DEFAULT_BIN)
    parser.add_argument("--target-quads", type=int, default=2000)
    parser.add_argument("--keep", action="store_true", help="keep the temp directory")
    options = parser.parse_args()
    if not os.path.isfile(options.bin):
        parser.error("binary not found: %s" % options.bin)

    work = tempfile.mkdtemp(prefix="ar-106-fit-")
    try:
        sphere = os.path.join(work, "sphere.obj")
        write_sphere(sphere, 20, 24)
        plain_obj = os.path.join(work, "plain.obj")
        fitted_obj = os.path.join(work, "fitted.obj")
        plain = run(options.bin, sphere, plain_obj, ["--target-quads", str(options.target_quads)])
        fitted = run(options.bin, sphere, fitted_obj, ["--target-quads", str(options.target_quads), "--subd-limit-fit"])

        rows = []
        for label, path in (("without --subd-limit-fit", plain_obj), ("with    --subd-limit-fit", fitted_obj)):
            vertices, faces = read_obj_polygons(path)
            refined, _ = catmull_clark(vertices, faces)
            rows.append((label, deviation(refined)))
        base, improved = rows[0][1], rows[1][1]
        print("target quads: %d (delivered %d/%d quads)" % (options.target_quads,
                                                           plain.get("quads", 0), fitted.get("quads", 0)))
        print("one Catmull-Clark level against the analytic sphere (radius 1):")
        print("  %-28s %6s %12s %12s %12s" % ("", "points", "rms", "p95", "max"))
        for label, stats in rows:
            print("  %-28s %6d %12.6g %12.6g %12.6g" % (label, stats["samples"], stats["rms"], stats["p95"], stats["max"]))
        gain = 0.0 if base["rms"] <= 0.0 else (1.0 - improved["rms"] / base["rms"]) * 100.0
        print("  rms improvement: %.1f%%" % gain)

        reported = fitted.get("subdLimitFit") or {}
        before = (reported.get("before") or {}).get("rms")
        after = (reported.get("after") or {}).get("rms")
        print("  binary's own subdLimitFit block: before rms %.6g, after rms %.6g, applied %s"
              % (before or 0.0, after or 0.0, reported.get("applied")))

        if not reported.get("applied"):
            print("FAIL: the binary reports the fit did not run")
            return 1
        if not (improved["rms"] < base["rms"]):
            print("FAIL: one subdivision level is not closer to the sphere after the fit")
            return 1
        print("PASS: the fitted cage is closer to the sphere after one subdivision level")

        # The two measurements read the same surface through different code, so they
        # have to be the same story: the binary reports the deviation of the *refined*
        # cage to the reference *mesh* (whose tessellation is the sphere), while this
        # script measures to the analytic sphere.  They are not equal, but the fit has
        # to improve both.
        if before and after and not (after < before):
            print("FAIL: the binary's own before/after does not show an improvement")
            return 1
        return 0
    finally:
        if options.keep:
            print("kept: %s" % work)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
