#!/usr/bin/env python3
"""Measure what --upsample-smooth did to a low-poly input, reproducibly.

The numbers a smoothing pass is judged on are two facts about the *output* mesh:

  roughness  the distribution of dihedral angles over the manifold edges.  A
             faceted remesh of a low-poly sphere has edges that bend 15-25
             degrees because the quads follow the facets; a remesh of a
             curvature-continuous surface bends 3-8 degrees almost everywhere.
  radius     for a sphere-like input, the coefficient of variation of the vertex
             distance to the centroid.  A lumpy ball shows a spread of several
             percent; a smooth one a fraction of one.

Both are measured on whatever the CLI wrote, so the numbers in a pull request can
be regenerated instead of taken on trust: nothing here is fitted, and every
definition is the one paragraph above.

Usage
    python tools/fixtures/make_lowpoly_fixture.py --out /tmp/lowpoly
    python tools/fixtures/measure_lowpoly.py --binary build/cli/dist/autoremesher.exe \
        --fixtures /tmp/lowpoly --target-quads 4000 [--levels 2]

Exit codes: 0 measured, 1 a run failed, 2 usage/IO error.
"""

import argparse
import math
import os
import subprocess
import sys
import tempfile

FIXTURES = ["sphere80", "sphere320", "sphere196", "organic128", "cube"]
# A bend above this is where a facet boundary shows up as a crease in the output.
ROUGH_DEGREES = 15.0


def read_obj(path):
    verts, faces = [], []
    with open(path, "r", encoding="utf-8") as handle:
        for line in handle:
            if line.startswith("v "):
                parts = line.split()
                verts.append((float(parts[1]), float(parts[2]), float(parts[3])))
            elif line.startswith("f "):
                faces.append([int(token.split("/")[0]) - 1 for token in line.split()[1:]])
    return verts, faces


def face_normal(verts, face):
    normal = [0.0, 0.0, 0.0]
    for corner in range(1, len(face) - 1):
        ax, ay, az = (verts[face[corner]][k] - verts[face[0]][k] for k in range(3))
        bx, by, bz = (verts[face[corner + 1]][k] - verts[face[0]][k] for k in range(3))
        normal[0] += ay * bz - az * by
        normal[1] += az * bx - ax * bz
        normal[2] += ax * by - ay * bx
    length = math.sqrt(sum(c * c for c in normal)) or 1.0
    return [c / length for c in normal]


def dihedrals(verts, faces):
    normals = [face_normal(verts, face) for face in faces]
    owners = {}
    for index, face in enumerate(faces):
        for corner in range(len(face)):
            a, b = face[corner], face[(corner + 1) % len(face)]
            owners.setdefault((min(a, b), max(a, b)), []).append(index)
    angles = []
    for pair, faces_of_edge in owners.items():
        if len(faces_of_edge) != 2:
            continue  # border or non-manifold: no dihedral to speak of
        first, second = normals[faces_of_edge[0]], normals[faces_of_edge[1]]
        dot = max(-1.0, min(1.0, sum(first[k] * second[k] for k in range(3))))
        angles.append(math.degrees(math.acos(dot)))
    angles.sort()
    return angles


def radius_profile(verts):
    count = len(verts) or 1
    centre = tuple(sum(v[k] for v in verts) / count for k in range(3))
    radii = [math.dist(v, centre) for v in verts]
    mean = sum(radii) / count
    if mean <= 0.0:
        return 0.0, 0.0, 0.0
    variance = sum((r - mean) ** 2 for r in radii) / count
    return mean, math.sqrt(variance) / mean, max(radii) / mean


def percentile(values, fraction):
    if not values:
        return 0.0
    return values[min(len(values) - 1, int(fraction * len(values)))]


def measure(path):
    verts, faces = read_obj(path)
    angles = dihedrals(verts, faces)
    mean, spread, tallest = radius_profile(verts)
    quads = sum(1 for face in faces if 4 == len(face))
    return {
        "faces": len(faces),
        "quads_pct": 100.0 * quads / max(1, len(faces)),
        "p50": percentile(angles, 0.50),
        "p95": percentile(angles, 0.95),
        "max": angles[-1] if angles else 0.0,
        "rough_pct": 100.0 * sum(1 for a in angles if a > ROUGH_DEGREES) / max(1, len(angles)),
        "radius": mean,
        "radius_cv_pct": 100.0 * spread,
        "radius_max": tallest,
    }


def run(binary, model, out, target_quads, levels, mode, threads):
    command = [binary, "--input", model, "--output", out, "--quiet",
               "--target-quads", str(target_quads)]
    if mode in ("upsample", "phong"):
        command += ["--upsample-smooth", "--upsample-levels", str(levels)]
        if mode == "phong":
            command += ["--upsample-mode", "phong"]
    if threads:
        command += ["--threads", str(threads)]
    completed = subprocess.run(command, capture_output=True, text=True)
    if 0 != completed.returncode:
        print("run failed (%d): %s" % (completed.returncode, " ".join(command)), file=sys.stderr)
        print(completed.stderr.strip(), file=sys.stderr)
    return 0 == completed.returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--binary", required=True)
    parser.add_argument("--fixtures", required=True, help="directory make_lowpoly_fixture.py wrote")
    parser.add_argument("--target-quads", type=int, default=4000)
    parser.add_argument("--levels", type=int, default=2)
    parser.add_argument("--threads", type=int, default=0, help="0 leaves the CLI default")
    options = parser.parse_args()

    if not os.path.isfile(options.binary):
        print("measure_lowpoly: binary not found: %s" % options.binary, file=sys.stderr)
        return 2

    print("%-12s %-9s %6s %7s %7s %7s %7s %8s %8s %9s"
          % ("fixture", "mode", "faces", "quads%", "p50", "p95", "max", ">15deg%", "radius", "radiusCV%"))
    failed = False
    with tempfile.TemporaryDirectory() as workspace:
        for name in FIXTURES:
            model = os.path.join(options.fixtures, name + ".obj")
            if not os.path.isfile(model):
                print("measure_lowpoly: missing fixture %s" % model, file=sys.stderr)
                return 2
            for mode in ("default", "upsample", "phong"):
                out = os.path.join(workspace, "%s_%s.obj" % (name, mode))
                if not run(options.binary, model, out, options.target_quads, options.levels,
                           mode, options.threads):
                    failed = True
                    continue
                stats = measure(out)
                print("%-12s %-9s %6d %7.1f %7.2f %7.2f %7.2f %8.2f %8.4f %9.2f"
                      % (name, mode, stats["faces"], stats["quads_pct"], stats["p50"], stats["p95"],
                         stats["max"], stats["rough_pct"], stats["radius"], stats["radius_cv_pct"]))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
