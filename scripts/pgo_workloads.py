#!/usr/bin/env python3
"""Generate the lightweight, dependency-free fixtures used for PGO training.

Everything here is deterministic and lives outside git (the work directory is
normally build/pgo-work).  The mesh families match the hot paths the PGO build
is meant to specialize:

  hard_surface.obj   L-shaped prism with sharp creases and flat caps
  organic.obj        deformed UV sphere (branchy parameterisation/extraction)
  multi_island.obj   eight disconnected, transformed primitives
  ico5.obj / ico6.obj  closed single-island icospheres for arbench
  textured.glb       textured UV sphere for UV unwrap + PBR bake commands

Usage:
  python scripts/pgo_workloads.py --out build/pgo-work
"""

import argparse
import importlib.util
import math
import os
import sys


def write_obj(path, vertices, faces, header):
    with open(path, "w", encoding="utf-8", newline="\n") as sink:
        sink.write("# %s\n" % header)
        for x, y, z in vertices:
            sink.write("v %.6f %.6f %.6f\n" % (x, y, z))
        for face in faces:
            sink.write("f %s\n" % " ".join(str(index + 1) for index in face))


def box_mesh(nx, ny, nz, lo, hi):
    """A closed axis-aligned box with shared vertices and outward quads."""
    verts = []
    index = {}

    def vertex(ix, iy, iz):
        key = (ix, iy, iz)
        if key not in index:
            index[key] = len(verts)
            verts.append((
                lo[0] + (hi[0] - lo[0]) * ix / nx,
                lo[1] + (hi[1] - lo[1]) * iy / ny,
                lo[2] + (hi[2] - lo[2]) * iz / nz,
            ))
        return index[key]

    faces = []
    for ix in range(nx):
        for iy in range(ny):
            faces.append((vertex(ix, iy, 0), vertex(ix, iy + 1, 0),
                          vertex(ix + 1, iy + 1, 0), vertex(ix + 1, iy, 0)))
            faces.append((vertex(ix, iy, nz), vertex(ix + 1, iy, nz),
                          vertex(ix + 1, iy + 1, nz), vertex(ix, iy + 1, nz)))
    for ix in range(nx):
        for iz in range(nz):
            faces.append((vertex(ix, 0, iz), vertex(ix + 1, 0, iz),
                          vertex(ix + 1, 0, iz + 1), vertex(ix, 0, iz + 1)))
            faces.append((vertex(ix, ny, iz), vertex(ix, ny, iz + 1),
                          vertex(ix + 1, ny, iz + 1), vertex(ix + 1, ny, iz)))
    for iy in range(ny):
        for iz in range(nz):
            faces.append((vertex(0, iy, iz), vertex(0, iy, iz + 1),
                          vertex(0, iy + 1, iz + 1), vertex(0, iy + 1, iz)))
            faces.append((vertex(nx, iy, iz), vertex(nx, iy + 1, iz),
                          vertex(nx, iy + 1, iz + 1), vertex(nx, iy, iz + 1)))
    return verts, faces


def l_prism():
    """L-shaped extrusion on a 32x32 grid, notch [20,32] x [16,32], height 2."""
    size = 32
    height = 2.0
    layers = 12
    cells = []
    for i in range(size):
        for j in range(size):
            if not (i >= 20 and j >= 16):
                cells.append((i, j))
    cell_set = set(cells)

    bottom = {}
    top = {}
    verts = []

    def cap_vertex(store, i, j, z):
        key = (i, j)
        if key not in store:
            store[key] = len(verts)
            verts.append((i * 2.0 / size, j * 2.0 / size, z))
        return store[key]

    faces = []
    directed = {}
    for i, j in cells:
        corners = [(i, j), (i + 1, j), (i + 1, j + 1), (i, j + 1)]
        for corner in corners:
            cap_vertex(bottom, corner[0], corner[1], 0.0)
            cap_vertex(top, corner[0], corner[1], height)
        faces.append((bottom[corners[0]], bottom[corners[3]],
                      bottom[corners[2]], bottom[corners[1]]))
        faces.append((top[corners[0]], top[corners[1]],
                      top[corners[2]], top[corners[3]]))
        for k in range(4):
            directed[(corners[k], corners[(k + 1) % 4])] = True
    boundary = []
    for (a, b) in list(directed):
        if (b, a) not in directed:
            boundary.append((a, b))

    rings = {}
    for a, b in boundary:
        for point in (a, b):
            if point not in rings:
                levels = [None] * (layers + 1)
                for k in range(1, layers):
                    levels[k] = len(verts)
                    verts.append((point[0] * 2.0 / size, point[1] * 2.0 / size,
                                  height * k / layers))
                rings[point] = levels
    for point, levels in rings.items():
        levels[0] = bottom[point]
        levels[layers] = top[point]
    for a, b in boundary:
        ra = rings[a]
        rb = rings[b]
        for k in range(layers):
            faces.append((ra[k], rb[k], rb[k + 1], ra[k + 1]))
    return verts, faces


def deformed_sphere(rings, segments, amplitude=1.0):
    verts = [(0.0, 0.0, 1.0)]
    ring_start = []
    for ring in range(1, rings):
        phi = math.pi * ring / rings
        ring_start.append(len(verts))
        for seg in range(segments):
            theta = 2.0 * math.pi * seg / segments
            radius = 1.0 + amplitude * (0.12 * math.sin(3.0 * theta) * math.sin(2.0 * phi)
                                        + 0.05 * math.sin(5.0 * theta + 0.7)
                                        * math.sin(3.0 * phi))
            radius *= 1.0 + 0.06 * math.sin(4.0 * phi)
            verts.append((radius * math.sin(phi) * math.cos(theta),
                          radius * math.sin(phi) * math.sin(theta),
                          radius * math.cos(phi)))
    south_index = len(verts)
    verts.append((0.0, 0.0, -1.0))
    faces = []

    def ring_index(ring, seg):
        return ring_start[ring - 1] + (seg % segments)

    for seg in range(segments):
        faces.append((0, ring_index(1, seg), ring_index(1, seg + 1)))
    for ring in range(1, rings - 1):
        for seg in range(segments):
            faces.append((ring_index(ring, seg), ring_index(ring + 1, seg),
                          ring_index(ring + 1, seg + 1), ring_index(ring, seg + 1)))
    for seg in range(segments):
        faces.append((ring_index(rings - 1, seg), south_index,
                      ring_index(rings - 1, seg + 1)))
    return verts, faces


def append_mesh(vertices, faces, mesh, offset):
    local_verts, local_faces = mesh
    base = len(vertices)
    for x, y, z in local_verts:
        vertices.append((x + offset[0], y + offset[1], z + offset[2]))
    for face in local_faces:
        faces.append(tuple(base + i for i in face))


def multi_island():
    vertices = []
    faces = []
    part = 0
    for ix in (-1, 0, 1):
        for iy in (-1, 0, 1):
            if part >= 8:
                break
            offset = (ix * 2.6, iy * 2.6, 0.0)
            if part % 2 == 0:
                mesh = box_mesh(4, 4, 4, (-0.6, -0.6, -0.6), (0.6, 0.6, 0.6))
            else:
                mesh = deformed_sphere(12, 20, amplitude=0.6)
            append_mesh(vertices, faces, mesh, offset)
            part += 1
    return vertices, faces


def icosphere(level):
    t = (1.0 + math.sqrt(5.0)) / 2.0
    raw = [(-1, t, 0), (1, t, 0), (-1, -t, 0), (1, -t, 0),
           (0, -1, t), (0, 1, t), (0, -1, -t), (0, 1, -t),
           (t, 0, -1), (t, 0, 1), (-t, 0, -1), (-t, 0, 1)]

    def normalise(p):
        length = math.sqrt(sum(c * c for c in p))
        return (p[0] / length, p[1] / length, p[2] / length)

    vertices = [normalise(p) for p in raw]
    faces = [(0, 11, 5), (0, 5, 1), (0, 1, 7), (0, 7, 10), (0, 10, 11),
             (1, 5, 9), (5, 11, 4), (11, 10, 2), (10, 7, 6), (7, 1, 8),
             (3, 9, 4), (3, 4, 2), (3, 2, 6), (3, 6, 8), (3, 8, 9),
             (4, 9, 5), (2, 4, 11), (6, 2, 10), (8, 6, 7), (9, 8, 1)]
    faces = [tuple(reversed(face)) if sum(face) % 2 else face for face in faces]
    for _ in range(level):
        cache = {}
        next_faces = []

        def midpoint(a, b):
            key = (a, b) if a < b else (b, a)
            if key not in cache:
                va = vertices[a]
                vb = vertices[b]
                cache[key] = len(vertices)
                vertices.append(normalise(((va[0] + vb[0]) / 2.0,
                                           (va[1] + vb[1]) / 2.0,
                                           (va[2] + vb[2]) / 2.0)))
            return cache[key]

        for a, b, c in faces:
            ab = midpoint(a, b)
            bc = midpoint(b, c)
            ca = midpoint(c, a)
            next_faces += [(a, ab, ca), (b, bc, ab), (c, ca, bc), (ab, bc, ca)]
        faces = next_faces
    # Make every face outward: the centroid dot face normal is positive.
    fixed = []
    for a, b, c in faces:
        va, vb, vc = vertices[a], vertices[b], vertices[c]
        ux, uy, uz = vb[0] - va[0], vb[1] - va[1], vb[2] - va[2]
        vx, vy, vz = vc[0] - va[0], vc[1] - va[1], vc[2] - va[2]
        nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
        if nx * (va[0] + vb[0] + vc[0]) + ny * (va[1] + vb[1] + vc[1]) \
                + nz * (va[2] + vb[2] + vc[2]) < 0.0:
            fixed.append((a, c, b))
        else:
            fixed.append((a, b, c))
    return vertices, fixed


def write_textured_glb(path):
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    tools_dir = os.path.join(root, "tools")
    sys.path.insert(0, tools_dir)
    sys.path.insert(0, os.path.join(tools_dir, "gates"))
    from gen_asset_fixture import write_texture_channel_fixture
    write_texture_channel_fixture(path)


def generate(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    outputs = []

    path = os.path.join(out_dir, "hard_surface.obj")
    write_obj(path, *l_prism(), "PGO hard-surface L-prism")
    outputs.append(path)

    path = os.path.join(out_dir, "organic.obj")
    write_obj(path, *deformed_sphere(48, 96), "PGO organic deformed sphere")
    outputs.append(path)

    path = os.path.join(out_dir, "multi_island.obj")
    write_obj(path, *multi_island(), "PGO multi-island primitives")
    outputs.append(path)

    for level in (5, 6):
        path = os.path.join(out_dir, "ico%d.obj" % level)
        write_obj(path, *icosphere(level), "PGO icosphere level %d" % level)
        outputs.append(path)

    path = os.path.join(out_dir, "textured.glb")
    write_textured_glb(path)
    outputs.append(path)
    return outputs


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", default=os.path.join("build", "pgo-work"),
                        help="output directory for the generated fixtures")
    options = parser.parse_args()
    for path in generate(options.out):
        print(path)


if __name__ == "__main__":
    main()
