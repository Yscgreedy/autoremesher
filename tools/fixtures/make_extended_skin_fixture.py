#!/usr/bin/env python3
"""Build the extended-attribute fixture: an 8-influence, two-UV, morph-normal GLB.

The asset-pipeline tests need an input that exercises the attributes an
influence-limited remesh does not emit, and they need it hand-built so a failure
points at the
reader/writer under test and not at a DCC's exporter:

  - a cylinder tube (16 x 8 quads) with NORMAL and TANGENT (VEC4, w = +1),
  - TEXCOORD_0 (cylindrical) and TEXCOORD_1 (a second, deliberately different
    chart, the Lightmap/Detail one),
  - an eight-bone skin stored the way glTF stores more than four influences:
    JOINTS_0/WEIGHTS_0 carry the four heaviest, JOINTS_1/WEIGHTS_1 the next four,
    and every vertex uses all eight, so a Top-4 reader has to drop something,
  - one morph target with POSITION, NORMAL and TANGENT deltas,
  - two "_"-prefixed custom attributes (_MASK SCALAR, _AO VEC3).

Nothing here is random: the same file is written on every run, so a byte diff in
an output is a behaviour change and not a fixture change.

Usage:
  python tools/fixtures/make_extended_skin_fixture.py [--output PATH]
"""

import argparse
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from make_glb_fixture import GlbBuilder, write_glb  # noqa: E402


SEGMENTS = 16
RINGS = 8
HEIGHT = 2.0
RADIUS = 1.0


def build():
    builder = GlbBuilder()

    def vertex_index(ring, segment):
        return ring * SEGMENTS + (segment % SEGMENTS)

    positions = []
    normals = []
    tangents = []
    uvs0 = []
    uvs1 = []
    masks = []
    ao = []
    for ring in range(RINGS):
        y = -HEIGHT * 0.5 + HEIGHT * ring / (RINGS - 1.0)
        for segment in range(SEGMENTS):
            angle = 2.0 * math.pi * segment / SEGMENTS
            cos_a = math.cos(angle)
            sin_a = math.sin(angle)
            positions += [RADIUS * cos_a, y, RADIUS * sin_a]
            normals += [cos_a, 0.0, sin_a]
            tangents += [-sin_a, 0.0, cos_a, 1.0]
            uvs0 += [segment / SEGMENTS, ring / (RINGS - 1.0)]
            # A second chart that is not a permutation of the first: the lightmap
            # channel has to be recognisably its own data after the remesh.
            uvs1 += [ring / (RINGS - 1.0) * 0.5, segment / SEGMENTS * 0.5 + 0.25]
            masks += [segment / SEGMENTS]
            ao += [ring / (RINGS - 1.0), segment / SEGMENTS, 0.5]

    position_accessor = builder.floats(positions, "VEC3", 3, 34962, bounds=True)
    normal_accessor = builder.floats(normals, "VEC3", 3, 34962)
    tangent_accessor = builder.floats(tangents, "VEC4", 4, 34962)
    uv0_accessor = builder.floats(uvs0, "VEC2", 2, 34962)
    uv1_accessor = builder.floats(uvs1, "VEC2", 2, 34962)
    mask_accessor = builder.floats(masks, "SCALAR", 1, 34962)
    ao_accessor = builder.floats(ao, "VEC3", 3, 34962)

    vertex_count = RINGS * SEGMENTS
    joint_y = [-HEIGHT * 0.5 + HEIGHT * index / 7.0 for index in range(8)]
    joints0 = []
    weights0 = []
    joints1 = []
    weights1 = []
    for ring in range(RINGS):
        y = -HEIGHT * 0.5 + HEIGHT * ring / (RINGS - 1.0)
        for segment in range(SEGMENTS):
            del segment
            # An inverse-square falloff over the eight bones, normalised: every
            # vertex uses all eight, so the Top-4 truncation is lossy by
            # construction and the second set carries real weight.
            raw = [1.0 / ((y - joint) ** 2 + 0.02) for joint in joint_y]
            total = sum(raw)
            scaled = [value / total for value in raw]
            order = sorted(range(8), key=lambda index: (-scaled[index], index))
            first = order[:4]
            second = order[4:]
            joints0 += first
            weights0 += [scaled[index] for index in first]
            joints1 += second
            weights1 += [scaled[index] for index in second]

    joints0_accessor = builder.uints(joints0, 5123, "VEC4", 4, 34962)
    weights0_accessor = builder.floats(weights0, "VEC4", 4, 34962)
    joints1_accessor = builder.uints(joints1, 5123, "VEC4", 4, 34962)
    weights1_accessor = builder.floats(weights1, "VEC4", 4, 34962)

    indices = []
    for ring in range(RINGS - 1):
        for segment in range(SEGMENTS):
            a = vertex_index(ring, segment)
            b = vertex_index(ring, segment + 1)
            c = vertex_index(ring + 1, segment + 1)
            d = vertex_index(ring + 1, segment)
            indices += [a, b, c, a, c, d]
    # Outward winding: the first triangle's face normal must agree with the
    # radial normal of its first corner, otherwise every normal gate downstream
    # rejects the surface and the fixture measures the wrong thing.
    ax, ay, az = positions[a * 3:a * 3 + 3]
    bx, by, bz = positions[b * 3:b * 3 + 3]
    cx, cy, cz = positions[c * 3:c * 3 + 3]
    ux, uy, uz = bx - ax, by - ay, bz - az
    vx, vy, vz = cx - ax, cy - ay, cz - az
    nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
    if nx * normals[a * 3] + ny * normals[a * 3 + 1] + nz * normals[a * 3 + 2] < 0.0:
        indices = []
        for ring in range(RINGS - 1):
            for segment in range(SEGMENTS):
                a = vertex_index(ring, segment)
                b = vertex_index(ring, segment + 1)
                c = vertex_index(ring + 1, segment + 1)
                d = vertex_index(ring + 1, segment)
                indices += [a, c, b, a, d, c]
    index_accessor = builder.uints(indices, 5125, "SCALAR", 1, 34963)

    # One morph target: a radial bulge whose normal and tangent move with it.
    delta_positions = []
    delta_normals = []
    delta_tangents = []
    for ring in range(RINGS):
        for segment in range(SEGMENTS):
            angle = 2.0 * math.pi * segment / SEGMENTS
            bulge = 0.08 * math.sin(2.0 * math.pi * segment / SEGMENTS)
            delta_positions += [bulge * math.cos(angle), 0.0, bulge * math.sin(angle)]
            delta_normals += [0.05 * math.cos(angle), 0.0, 0.05 * math.sin(angle)]
            # A VEC3 delta: the base TANGENT keeps its own handedness in w.
            delta_tangents += [0.02 * math.sin(angle), 0.0, -0.02 * math.cos(angle)]
    morph_position_accessor = builder.floats(delta_positions, "VEC3", 3, None)
    morph_normal_accessor = builder.floats(delta_normals, "VEC3", 3, None)
    morph_tangent_accessor = builder.floats(delta_tangents, "VEC3", 3, None)

    inverse_bind = []
    for index in range(8):
        inverse_bind += [1.0, 0.0, 0.0, 0.0,
                         0.0, 1.0, 0.0, 0.0,
                         0.0, 0.0, 1.0, 0.0,
                         0.0, -joint_y[index], 0.0, 1.0]
    builder.add_accessor(struct.pack("<128f", *inverse_bind), 5126, "MAT4", 8)

    nodes = [{"name": "Armature", "children": list(range(1, 9))}]
    for index in range(8):
        nodes.append({"name": "Bone_%d" % index, "translation": [0.0, joint_y[index], 0.0]})
    nodes.append({"name": "Body", "mesh": 0, "skin": 0})

    document = {
        "asset": {"version": "2.0", "generator": "autoremesher extended skin fixture"},
        "scene": 0,
        "scenes": [{"nodes": [0, 9]}],
        "nodes": nodes,
        "meshes": [{
            "name": "TubeMesh",
            "primitives": [{
                "attributes": {
                    "POSITION": position_accessor,
                    "NORMAL": normal_accessor,
                    "TANGENT": tangent_accessor,
                    "TEXCOORD_0": uv0_accessor,
                    "TEXCOORD_1": uv1_accessor,
                    "JOINTS_0": joints0_accessor,
                    "WEIGHTS_0": weights0_accessor,
                    "JOINTS_1": joints1_accessor,
                    "WEIGHTS_1": weights1_accessor,
                    "_MASK": mask_accessor,
                    "_AO": ao_accessor,
                },
                "targets": [{
                    "POSITION": morph_position_accessor,
                    "NORMAL": morph_normal_accessor,
                    "TANGENT": morph_tangent_accessor,
                }],
                "weights": [0.0],
                "indices": index_accessor,
                "material": 0,
                "mode": 4,
            }],
        }],
        "materials": [{
            "name": "TubeSkin",
            "pbrMetallicRoughness": {"baseColorFactor": [0.7, 0.7, 0.7, 1.0]},
            "extras": {"occlusionUvSet": 1},
        }],
        "skins": [{
            "name": "TubeSkin",
            "joints": list(range(1, 9)),
            "skeleton": 1,
            "inverseBindMatrices": len(builder.accessors) - 1,
        }],
        "accessors": builder.accessors,
        "bufferViews": builder.views,
        "buffers": [{"byteLength": len(builder.binary)}],
    }
    return document, bytes(builder.binary), vertex_count, len(indices) // 3


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", default=os.path.join("build", "fixtures", "extended_skin.glb"))
    arguments = parser.parse_args()
    document, binary, vertex_count, triangle_count = build()
    directory = os.path.dirname(os.path.abspath(arguments.output))
    if directory and not os.path.isdir(directory):
        os.makedirs(directory)
    size = write_glb(arguments.output, document, binary)
    print("wrote %s (%d bytes, %d vertices, %d triangles, 8 joints)"
          % (arguments.output, size, vertex_count, triangle_count))
    print("attributes: TEXCOORD_0 TEXCOORD_1 JOINTS_0 WEIGHTS_0 JOINTS_1 WEIGHTS_1 _MASK _AO; "
          "targets: POSITION NORMAL TANGENT")


if __name__ == "__main__":
    main()
