#!/usr/bin/env python3
"""Build a small rigged, multi-material GLB used by the asset-pipeline tests.

The fixture is deliberately hand-built (no Blender, no exporter quirks) so a
failure points at the reader/writer under test and not at a DCC's idea of glTF:

  - one 3x3 plane (8 triangles) split into two material primitives (left/right),
  - TEXCOORD_0, NORMAL and a two-bone skin (JOINTS_0/WEIGHTS_0) whose weights
    blend along x,
  - an armature node chain Armature -> Bone -> Bone.001, an inverse bind matrix
    per joint, and a one-second rotation animation on Bone.001,
  - names on every material and node, so "did the writer keep them" is checkable.

Usage:
  python tools/fixtures/make_glb_fixture.py [--output PATH]
"""

import argparse
import json
import math
import struct
import zlib


class GlbBuilder:
    def __init__(self):
        self.binary = bytearray()
        self.views = []
        self.accessors = []

    def _align(self):
        while len(self.binary) % 4:
            self.binary.append(0)

    def add_view(self, payload, target=None):
        self._align()
        offset = len(self.binary)
        self.binary += payload
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(payload)}
        if target:
            view["target"] = target
        self.views.append(view)
        return len(self.views) - 1

    def add_accessor(self, payload, component_type, accessor_type, count,
                     target=None, bounds=None, normalized=False):
        view = self.add_view(payload, target)
        accessor = {
            "bufferView": view,
            "componentType": component_type,
            "count": count,
            "type": accessor_type,
        }
        if bounds and bounds[0] is not None:
            accessor["min"], accessor["max"] = bounds
        if normalized:
            accessor["normalized"] = True
        self.accessors.append(accessor)
        return len(self.accessors) - 1

    def floats(self, values, accessor_type, components, target=None, bounds=False):
        payload = struct.pack("<%df" % len(values), *values)
        count = len(values) // components
        low = high = None
        if bounds:
            lows = [min(values[i::components]) for i in range(components)]
            highs = [max(values[i::components]) for i in range(components)]
            low, high = lows, highs
            if components < 3:
                low = lows + [0.0] * (3 - components)
                high = highs + [0.0] * (3 - components)
        return self.add_accessor(payload, 5126, accessor_type, count, target, (low, high))

    def uints(self, values, component_type, accessor_type, components, target=None):
        if component_type == 5123:
            payload = struct.pack("<%dH" % len(values), *values)
        elif component_type == 5121:
            payload = bytes(values)
        else:
            payload = struct.pack("<%dI" % len(values), *values)
        return self.add_accessor(payload, component_type, accessor_type,
                                 len(values) // components, target)


def build():
    builder = GlbBuilder()

    positions = []
    uvs = []
    normals = []
    for j in range(3):
        for i in range(3):
            positions += [i * 0.5, j * 0.5, 0.0]
            uvs += [i * 0.5, j * 0.5]
            normals += [0.0, 0.0, 1.0]
    position_accessor = builder.floats(positions, "VEC3", 3, 34962, bounds=True)
    normal_accessor = builder.floats(normals, "VEC3", 3, 34962)
    uv_accessor = builder.floats(uvs, "VEC2", 2, 34962)

    joints = []
    weights = []
    for index in range(9):
        x = (index % 3) * 0.5
        joints += [0, 1, 0, 0]
        weights += [1.0 - x, x, 0.0, 0.0]
    joints_accessor = builder.uints(joints, 5123, "VEC4", 4, 34962)
    weights_accessor = builder.floats(weights, "VEC4", 4, 34962)

    left_indices = []
    right_indices = []
    for j in range(2):
        for i in range(2):
            a = j * 3 + i
            b = a + 1
            c = a + 4
            d = a + 3
            target = left_indices if i == 0 else right_indices
            target += [a, b, c, a, c, d]
    left_accessor = builder.uints(left_indices, 5125, "SCALAR", 1, 34963)
    right_accessor = builder.uints(right_indices, 5125, "SCALAR", 1, 34963)

    identity = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
    inverse_bind = identity + [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -1, 0, 0, 1]
    builder.add_accessor(struct.pack("<32f", *inverse_bind), 5126, "MAT4", 2)

    # A tiny checkerboard PNG, embedded the same way a real asset carries its
    # base colour: bufferView -> image -> texture -> material.baseColorTexture.
    def png_chunk(kind, payload):
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF)

    size = 8
    rows = bytearray()
    for y in range(size):
        rows.append(0)
        for x in range(size):
            red = 200 if (x // 2 + y // 2) % 2 == 0 else 30
            rows += bytes([red, 40, 255 - red, 255])
    png = (b"\x89PNG\r\n\x1a\n"
           + png_chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
           + png_chunk(b"IDAT", zlib.compress(bytes(rows), 9))
           + png_chunk(b"IEND", b""))
    checker_view = builder.add_view(png)

    times = builder.floats([0.0, 1.0], "SCALAR", 1, None)
    angle = math.radians(30.0)
    quaternions = [0.0, 0.0, 0.0, 1.0, 0.0, 0.0, math.sin(angle / 2.0), math.cos(angle / 2.0)]
    rotations = builder.floats(quaternions, "VEC4", 4, None)

    document = {
        "asset": {"version": "2.0", "generator": "autoremesher fixture builder"},
        "scene": 0,
        "scenes": [{"nodes": [0, 3]}],
        "nodes": [
            {"name": "Armature", "children": [1]},
            {"name": "Bone", "translation": [0.0, 0.0, 0.0], "children": [2]},
            {"name": "Bone.001", "translation": [1.0, 0.0, 0.0]},
            {"name": "Body", "mesh": 0, "skin": 0},
        ],
        "meshes": [{
            "name": "BodyMesh",
            "primitives": [
                {
                    "attributes": {
                        "POSITION": position_accessor,
                        "NORMAL": normal_accessor,
                        "TEXCOORD_0": uv_accessor,
                        "JOINTS_0": joints_accessor,
                        "WEIGHTS_0": weights_accessor,
                    },
                    "indices": left_accessor,
                    "material": 0,
                    "mode": 4,
                },
                {
                    "attributes": {
                        "POSITION": position_accessor,
                        "NORMAL": normal_accessor,
                        "TEXCOORD_0": uv_accessor,
                        "JOINTS_0": joints_accessor,
                        "WEIGHTS_0": weights_accessor,
                    },
                    "indices": right_accessor,
                    "material": 1,
                    "mode": 4,
                },
            ],
        }],
        "materials": [
            {"name": "BodyLeft", "pbrMetallicRoughness": {"baseColorFactor": [0.8, 0.2, 0.2, 1.0], "baseColorTexture": {"index": 0}, "metallicRoughnessTexture": {"index": 0}},
         "emissiveTexture": {"index": 0}, "occlusionTexture": {"index": 0}},
            {"name": "BodyRight", "pbrMetallicRoughness": {"baseColorFactor": [0.2, 0.4, 0.8, 1.0]}},
        ],
        "skins": [{
            "name": "ArmatureSkin",
            "joints": [1, 2],
            "skeleton": 1,
            "inverseBindMatrices": 6,
        }],
        "animations": [{
            "name": "BoneSpin",
            "channels": [{"sampler": 0, "target": {"node": 2, "path": "rotation"}}],
            "samplers": [{"input": 7, "output": 8, "interpolation": "LINEAR"}],
        }],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 10497}],
        "images": [{"bufferView": checker_view, "mimeType": "image/png"}],
        "accessors": builder.accessors,
        "bufferViews": builder.views,
        "buffers": [{"byteLength": len(builder.binary)}],
    }
    return document, bytes(builder.binary)


def write_glb(path, document, binary):
    json_bytes = json.dumps(document, separators=(",", ":")).encode("utf-8")
    while len(json_bytes) % 4:
        json_bytes += b" "
    while len(binary) % 4:
        binary += b"\x00"
    total = 12 + 8 + len(json_bytes) + 8 + len(binary)
    with open(path, "wb") as handle:
        handle.write(b"glTF")
        handle.write(struct.pack("<II", 2, total))
        handle.write(struct.pack("<I", len(json_bytes)))
        handle.write(b"JSON")
        handle.write(json_bytes)
        handle.write(struct.pack("<I", len(binary)))
        handle.write(b"BIN\x00")
        handle.write(binary)
    return total


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", default="audit/fixtures/skinned_multi_material.glb")
    arguments = parser.parse_args()
    document, binary = build()
    size = write_glb(arguments.output, document, binary)
    print("wrote %s (%d bytes, %d triangles)" % (arguments.output, size, 8))
    print("nodes=%d skins=%d animations=%d materials=%d"
          % (len(document["nodes"]), len(document["skins"]),
             len(document["animations"]), len(document["materials"])))


if __name__ == "__main__":
    main()
