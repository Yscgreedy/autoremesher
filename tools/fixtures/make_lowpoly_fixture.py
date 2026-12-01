#!/usr/bin/env python3
"""Write the low-poly fixtures the upsample pass is judged on.

The pass only runs on inputs that are below their target density, which means the
shapes it is for are exactly the ones nobody would commit: an 80 face sphere, a
196 face lat/long ball, a 128 face organic blob.  A number quoted in a pull request
that cannot be regenerated is an anecdote, so this script writes them.

Everything here is deterministic and dependency-free (no numpy, no mesh asset):
the same four arguments always produce byte-identical files.

  80 faces   icosphere, 1 subdivision of an icosahedron
  320 faces  icosphere, 2 subdivisions - the same family one octave up
  196 faces  lat/long sphere, 14 rings x 14 segments (a pole-capped quad ball)
  128 faces  octahedron subdivided twice, modulated by two sines (organic)
  12 faces   a cube, the hard-surface control

Usage
    python tools/fixtures/make_lowpoly_fixture.py --out DIR
    python tools/fixtures/make_lowpoly_fixture.py --out DIR --measure BIN

Exit codes: 0 written, 2 usage/IO error.
"""

import argparse
import math
import os
import subprocess
import sys

FIXTURES = {
    "sphere80": ("icosphere", 1, ()),
    "sphere320": ("icosphere", 2, ()),
    "sphere196": ("latlong", 14, ()),
    "organic128": ("organic", 2, ()),
    "cube": ("cube", 0, ()),
}


def normalise(point):
    length = math.sqrt(sum(c * c for c in point))
    return tuple(c / length for c in point)


def icosphere(level):
    """Unit sphere from an icosahedron: 20 * 4**level triangles."""
    phi = (1.0 + 5.0 ** 0.5) / 2.0
    verts = [normalise(v) for v in (
        (-1, phi, 0), (1, phi, 0), (-1, -phi, 0), (1, -phi, 0),
        (0, -1, phi), (0, 1, phi), (0, -1, -phi), (0, 1, -phi),
        (phi, 0, -1), (phi, 0, 1), (-phi, 0, -1), (-phi, 0, 1))]
    faces = [(0, 11, 5), (0, 5, 1), (0, 1, 7), (0, 7, 10), (0, 10, 11),
             (1, 5, 9), (5, 11, 4), (11, 10, 2), (10, 7, 6), (7, 1, 8),
             (3, 9, 4), (3, 4, 2), (3, 2, 6), (3, 6, 8), (3, 8, 9),
             (4, 9, 5), (2, 4, 11), (6, 2, 10), (8, 6, 7), (9, 8, 1)]
    for _ in range(level):
        cache = {}

        def midpoint(first, second):
            key = (min(first, second), max(first, second))
            if key in cache:
                return cache[key]
            index = len(verts)
            verts.append(normalise(tuple((verts[first][k] + verts[second][k]) / 2.0 for k in range(3))))
            cache[key] = index
            return index

        refined = []
        for a, b, c in faces:
            ab, bc, ca = midpoint(a, b), midpoint(b, c), midpoint(c, a)
            refined += [(a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca)]
        faces = refined
    return verts, faces


def latlong(rings):
    """A pole-capped ball: rings * (rings - 2) quads plus 2 * rings triangles."""
    verts, faces = [], []
    for ring in range(1, rings):
        theta = math.pi * ring / rings
        for segment in range(rings):
            phi = 2.0 * math.pi * segment / rings
            verts.append((math.sin(theta) * math.cos(phi), math.cos(theta), math.sin(theta) * math.sin(phi)))
    top, bottom = len(verts), len(verts) + 1
    verts.append((0.0, 1.0, 0.0))
    verts.append((0.0, -1.0, 0.0))
    for ring in range(rings - 2):
        for segment in range(rings):
            a = ring * rings + segment
            b = ring * rings + (segment + 1) % rings
            c = (ring + 1) * rings + (segment + 1) % rings
            d = (ring + 1) * rings + segment
            faces.append((a, b, c, d))
    for segment in range(rings):
        faces.append((top, segment, (segment + 1) % rings))
        base = (rings - 2) * rings
        faces.append((bottom, base + (segment + 1) % rings, base + segment))
    return verts, faces


def organic(level):
    """An octahedron subdivided twice (128 triangles) with a smooth radial wave."""
    verts = [(1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)]
    faces = [(0, 2, 4), (2, 1, 4), (1, 3, 4), (3, 0, 4),
             (2, 0, 5), (1, 2, 5), (3, 1, 5), (0, 3, 5)]
    for _ in range(level):
        cache = {}

        def midpoint(first, second):
            key = (min(first, second), max(first, second))
            if key in cache:
                return cache[key]
            index = len(verts)
            verts.append(normalise(tuple((verts[first][k] + verts[second][k]) / 2.0 for k in range(3))))
            cache[key] = index
            return index

        refined = []
        for a, b, c in faces:
            ab, bc, ca = midpoint(a, b), midpoint(b, c), midpoint(c, a)
            refined += [(a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca)]
        faces = refined
    shaped = []
    for x, y, z in verts:
        # Deterministic, no noise: two low-frequency sine terms plus a gentle
        # anisotropy, so the organic fixture has real curvature everywhere and no
        # crease a threshold could mistake for a feature.
        radius = 1.0 + 0.10 * math.sin(3.0 * x) * math.cos(2.0 * y) + 0.05 * math.sin(4.0 * z)
        shaped.append((x * radius, y * radius * 0.85, z * radius))
    return shaped, faces


def cube(half=1.0):
    verts = [(-half, -half, -half), (half, -half, -half), (half, half, -half), (-half, half, -half),
             (-half, -half, half), (half, -half, half), (half, half, half), (-half, half, half)]
    faces = [(0, 2, 1), (0, 3, 2), (4, 5, 6), (4, 6, 7),
             (0, 1, 5), (0, 5, 4), (3, 7, 6), (3, 6, 2),
             (0, 4, 7), (0, 7, 3), (1, 2, 6), (1, 6, 5)]
    return verts, faces


def build(name):
    kind, count, _ = FIXTURES[name]
    if "icosphere" == kind:
        return icosphere(count)
    if "latlong" == kind:
        return latlong(count)
    if "organic" == kind:
        return organic(count)
    return cube()


def write_obj(path, verts, faces):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        for vertex in verts:
            handle.write("v %.9f %.9f %.9f\n" % vertex)
        for face in faces:
            handle.write("f " + " ".join(str(index + 1) for index in face) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", required=True, help="directory the OBJ files are written to")
    parser.add_argument("--measure", default=None,
                        help="binary to run tools/fixtures/measure_lowpoly.py with afterwards")
    parser.add_argument("--target-quads", type=int, default=4000)
    options = parser.parse_args()

    try:
        os.makedirs(options.out, exist_ok=True)
    except OSError as error:
        print("make_lowpoly_fixture: %s" % error, file=sys.stderr)
        return 2

    written = []
    for name in FIXTURES:
        verts, faces = build(name)
        path = os.path.join(options.out, name + ".obj")
        write_obj(path, verts, faces)
        written.append(path)
        print("%-16s %6d verts %6d faces" % (os.path.basename(path), len(verts), len(faces)))

    if options.measure:
        tool = os.path.join(os.path.dirname(os.path.abspath(__file__)), "measure_lowpoly.py")
        command = [sys.executable, tool, "--binary", options.measure,
                   "--target-quads", str(options.target_quads), "--fixtures", options.out]
        print("measuring with: %s" % " ".join(command))
        return subprocess.call(command)
    return 0


if __name__ == "__main__":
    sys.exit(main())
