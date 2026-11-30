#!/usr/bin/env python3
"""Build a two-mesh GLB scene used by the multi-mesh gate.

Two independent 2x2 grids with different material slots and one node translated;
no skins/animations, so a failure isolates the multi-mesh node walk from rigging.

Usage: python tools/fixtures/make_multi_fixture.py [--output PATH]
"""
import argparse
import json
import struct


class Builder:
    def __init__(self):
        self.binary = bytearray()
        self.views = []
        self.accessors = []

    def view(self, payload, target=None):
        while len(self.binary) % 4:
            self.binary.append(0)
        offset = len(self.binary)
        self.binary += payload
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(payload)}
        if target:
            view["target"] = target
        self.views.append(view)
        return len(self.views) - 1

    def accessor(self, payload, component_type, accessor_type, count, target=None, bounds=False):
        view = self.view(payload, target)
        accessor = {"bufferView": view, "componentType": component_type,
                    "count": count, "type": accessor_type}
        if bounds:
            accessor["min"] = [0.0, 0.0, 0.0]
            accessor["max"] = [2.0, 2.0, 0.0]
        self.accessors.append(accessor)
        return len(self.accessors) - 1


def build():
    builder = Builder()
    positions = []
    uvs = []
    for j in range(3):
        for i in range(3):
            positions += [float(i), float(j), 0.0]
            uvs += [i / 2.0, j / 2.0]
    position = builder.accessor(struct.pack("<%df" % len(positions), *positions),
                                5126, "VEC3", 9, 34962, True)
    uv = builder.accessor(struct.pack("<%df" % len(uvs), *uvs), 5126, "VEC2", 9, 34962)
    indices = []
    for j in range(2):
        for i in range(2):
            a = j * 3 + i
            indices += [a, a + 1, a + 4, a, a + 4, a + 3]
    index = builder.accessor(struct.pack("<%dI" % len(indices), *indices),
                             5125, "SCALAR", len(indices), 34963)
    document = {
        "asset": {"version": "2.0", "generator": "autoremesher multi fixture"},
        "scene": 0,
        "scenes": [{"nodes": [0, 1]}],
        "nodes": [
            {"name": "Left", "mesh": 0},
            {"name": "Right", "mesh": 1, "translation": [3.0, 0.0, 0.0]},
        ],
        "meshes": [
            {"name": "LeftMesh", "primitives": [{"attributes": {"POSITION": position, "TEXCOORD_0": uv},
                                                 "indices": index, "mode": 4, "material": 0}]},
            {"name": "RightMesh", "primitives": [{"attributes": {"POSITION": position, "TEXCOORD_0": uv},
                                                  "indices": index, "mode": 4, "material": 1}]},
        ],
        "materials": [{"name": "A"}, {"name": "B"}],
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", default="audit/fixtures/multi_mesh.glb")
    arguments = parser.parse_args()
    document, binary = build()
    write_glb(arguments.output, document, binary)
    print("wrote %s (%d meshes)" % (arguments.output, len(document["meshes"])))


if __name__ == "__main__":
    main()
