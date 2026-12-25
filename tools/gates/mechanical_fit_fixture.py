#!/usr/bin/env python3
"""Build deterministic indexed GLBs for the #349 paired slide/through-hole gate."""

from collections import Counter, defaultdict
import json
import math
from pathlib import Path
import struct

PARTS = ("base", "cover")
CHANNELS = ((-18.0, 1.7), (-1.0, 2.5), (17.0, 3.6))
PORE_PARTITION = (-10.0, 8.0)
DIVISIONS = 6
MM = 0.001


class Mesh:
    def __init__(self):
        self.vertices = []
        self.triangles = []
        self.indices = {}

    def index(self, point):
        point = tuple(round(x, 9) for x in point)
        if point not in self.indices:
            self.indices[point] = len(self.vertices)
            self.vertices.append(point)
        return self.indices[point]

    def quad(self, a, b, c, d, outward):
        u = tuple(b[i] - a[i] for i in range(3))
        v = tuple(c[i] - a[i] for i in range(3))
        cross = (u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2],
                 u[0] * v[1] - u[1] * v[0])
        sign = sum(x * y for x, y in zip(cross, outward))
        if not sign:
            raise ValueError("degenerate generator facet")
        i, j, k, m = map(self.index, (a, b, c, d))
        self.triangles.extend(((i, j, k), (i, k, m)) if sign > 0 else ((i, k, j), (i, m, k)))

    def verify(self):
        directed = Counter((f[i], f[(i + 1) % 3]) for f in self.triangles for i in range(3))
        if any(n != 1 or directed[b, a] != 1 for (a, b), n in directed.items()):
            raise ValueError("generated surface has unmatched or nonmanifold edges")
        adjacent = defaultdict(list)
        for a, b in directed:
            adjacent[a].append(b)
        pending = [0]
        seen = {0}
        while pending:
            for neighbor in adjacent[pending.pop()]:
                if neighbor not in seen:
                    seen.add(neighbor)
                    pending.append(neighbor)
        if len(seen) != len(self.vertices):
            raise ValueError("generated part is disconnected")
        chi = len(self.vertices) - len(directed) // 2 + len(self.triangles)
        if chi != -4:
            raise ValueError(f"expected a closed genus-3 part, got Euler characteristic {chi}")


def intervals(a, b):
    return [a + (b - a) * i / DIVISIONS for i in range(DIVISIONS)] + [b]


def perimeter(x0, x1, y0, y1):
    x = intervals(x0, x1)
    y = intervals(y0, y1)
    return ([(t, y0) for t in x[:-1]] + [(x1, t) for t in y[:-1]]
            + [(t, y1) for t in x[:0:-1]] + [(x0, t) for t in y[:0:-1]])


def plate(mesh, xs, ys, zs, *, radius_ratios=(1.0, 1.0, 1.0), integrated_rails=False):
    """Tile two perforated faces; never insert a wall along an internal tile edge."""
    y0, y1 = ys
    z0, z1 = zs
    for cell, (x, radius) in enumerate(CHANNELS):
        outer = perimeter(xs[cell], xs[cell + 1], y0, y1)
        inner = []
        for px, py in outer:
            length = math.hypot(px - x, py)
            r = radius * radius_ratios[cell]
            inner.append((x + (px - x) * r / length, py * r / length))
        for k, (a, b) in enumerate(zip(outer, outer[1:] + outer[:1])):
            p, q = inner[k], inner[(k + 1) % len(inner)]
            for z, up in ((z0, -1), (z1, 1)):
                mesh.quad((*a, z), (*b, z), (*q, z), (*p, z), (0, 0, up))
            mesh.quad((*p, z0), (*q, z0), (*q, z1), (*p, z1),
                      (x - (p[0] + q[0]) / 2, -(p[1] + q[1]) / 2, 0))
            normal = None
            if a[0] == b[0] == xs[0]:
                normal = (-1, 0, 0)
            if a[0] == b[0] == xs[-1]:
                normal = (1, 0, 0)
            if not integrated_rails and a[1] == b[1] == y0:
                normal = (0, -1, 0)
            if not integrated_rails and a[1] == b[1] == y1:
                normal = (0, 1, 0)
            if normal:
                mesh.quad((*a, z0), (*b, z0), (*b, z1), (*a, z1), normal)


def rails(mesh, xs, *, lips):
    """Extrude the union of rail cells, leaving the joined deck wall internal."""
    y = (-15.0, -8.25, -6.5, 8.5, 10.25, 15.5)
    z = (-3.0, 0.0, 2.5, 4.0)
    occupied = {(j, k) for j in (0, 4) for k in range(3)}
    if lips:
        occupied.update(((1, 2), (3, 2)))
    deck = {(j, 0) for j in (1, 2, 3)}
    knots = [x for a, b in zip(xs, xs[1:]) for x in intervals(a, b)[:-1]] + [xs[-1]]
    spans = list(zip(knots, knots[1:]))
    for j, k in sorted(occupied):
        a, b, c, d = y[j], y[j + 1], z[k], z[k + 1]
        for x, direction in ((xs[0], -1), (xs[-1], 1)):
            mesh.quad((x, a, c), (x, b, c), (x, b, d), (x, a, d), (direction, 0, 0))
        for p, q in spans:
            for edge, neighbor, normal in (
                (((a, c), (a, d)), (j - 1, k), (0, -1, 0)),
                (((b, c), (b, d)), (j + 1, k), (0, 1, 0)),
                (((a, c), (b, c)), (j, k - 1), (0, 0, -1)),
                (((a, d), (b, d)), (j, k + 1), (0, 0, 1)),
            ):
                if neighbor not in occupied and neighbor not in deck:
                    u, v = edge
                    mesh.quad((p, *u), (q, *u), (q, *v), (p, *v), normal)


def build(variant="source"):
    base, cover = Mesh(), Mesh()
    base_x = (-38.0, *PORE_PARTITION, 38.0)
    plate(base, base_x, (-8.25, 10.25), (-3.0, 0.0), integrated_rails=True)
    rails(base, base_x, lips=variant != "no-lift-stop")
    y = (-7.4, 7.4) if variant == "reversible" else (-8.0, 10.0)
    dz = {"jammed": 0.6, "tight-clearance": -0.2}.get(variant, 0.0)
    radii = {"blocked": (0.50, 1.0, 1.0), "missing-wall": (1.50, 1.0, 1.0)}
    plate(cover, (-32.0, *PORE_PARTITION, 32.0), y, (0.25 + dz, 2.25 + dz),
          radius_ratios=radii.get(variant, (1.0, 1.0, 1.0)))
    base.verify()
    cover.verify()
    return base, cover


def probe_spec():
    def rays(cx, radius, count, phase):
        angles = (math.tau * (i + phase) / count for i in range(count))
        return [[(cx + radius * math.cos(theta)) * MM, radius * math.sin(theta) * MM] for theta in angles]

    return {
        "coordinateSystem": "Z-up, meters",
        "segmentZ": [-0.006, 0.008],
        "channels": [
            {"id": f"channel-{i + 1}", "radiusMm": r, "centerXMm": cx,
             "innerRays": rays(cx, 0.78 * r, 24, 0.37),
             "wallRays": rays(cx, r + 0.4, 20, 0.23)}
            for i, (cx, r) in enumerate(CHANNELS)
        ],
        "deckGapMm": {"range": [0.10, 0.40],
                      "xy": [[x * MM, y * MM] for x in (-23, -10, 7, 23) for y in (-5, 5)]},
        "poses": [
            {"name": f"slide-{x}mm", "dx": x * MM, "dz": 0, "reverse": False, "expectedOverlap": False}
            for x in (0, 1, 2, 3, 4, 5)
        ] + [
            {"name": "reversed", "dx": 0, "dz": 0, "reverse": True, "expectedOverlap": True},
            {"name": "illegal-lift", "dx": 0, "dz": 0.0006, "reverse": False, "expectedOverlap": True},
        ],
    }


def write_fixture(path: Path, variant="source"):
    meshes = build(variant)
    data = bytearray()
    views, accessors, gltf_meshes = [], [], []

    def accessor(blob, count, component, kind, **ranges):
        views.append({"buffer": 0, "byteOffset": len(data), "byteLength": len(blob)})
        data.extend(blob)
        accessors.append({"bufferView": len(views) - 1, "componentType": component,
                          "count": count, "type": kind, **ranges})
        return len(accessors) - 1

    for name, mesh in zip(PARTS, meshes):
        # Right-handed Z-up fixture -> right-handed glTF Y-up.
        xyz = [(x * MM, z * MM, -y * MM) for x, y, z in mesh.vertices]
        pos = accessor(b"".join(struct.pack("<3f", *v) for v in xyz), len(xyz), 5126, "VEC3",
                       min=[min(col) for col in zip(*xyz)], max=[max(col) for col in zip(*xyz)])
        idx = accessor(b"".join(struct.pack("<3I", *f) for f in mesh.triangles),
                       3 * len(mesh.triangles), 5125, "SCALAR")
        gltf_meshes.append({"name": name, "primitives": [{"attributes": {"POSITION": pos}, "indices": idx}]})

    doc = {"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 1]}],
           "nodes": [{"name": n, "mesh": i} for i, n in enumerate(PARTS)], "meshes": gltf_meshes,
           "buffers": [{"byteLength": len(data)}], "bufferViews": views, "accessors": accessors}
    raw = json.dumps(doc, separators=(",", ":"), allow_nan=False).encode()
    raw += b" " * (-len(raw) % 4)
    path.write_bytes(struct.pack("<4sII", b"glTF", 2, 28 + len(raw) + len(data))
                     + struct.pack("<I4s", len(raw), b"JSON") + raw
                     + struct.pack("<I4s", len(data), b"BIN\0") + data)
