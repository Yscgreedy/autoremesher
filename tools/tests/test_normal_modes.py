#!/usr/bin/env python3
"""End-to-end checks for #100: hard-edge split normals, weighted normals, OBJ s.

Run from the repository root after building the CLI:
    python3 -m unittest discover -s tools/tests -p "test_normal_modes.py" -v

Pass --bin PATH when running this file directly to require that exact binary.
Without it, use AR_BIN or the worktree build output; discovery in an
unbuilt clone can still skip these CLI tests.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def find_binary():
    env = os.environ.get("AR_BIN")
    candidates = [Path(env)] if env else []
    candidates += [
        REPO / "build" / "cli" / "dist" / "autoremesher.exe",
        REPO / "build" / "cli" / "dist" / "autoremesher",
    ]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


BINARY = find_binary()


def write_cube(path: Path):
    # Unit cube [-1,1]^3, counter-clockwise quads from outside.
    vertices = [
        (-1, -1, -1),
        (1, -1, -1),
        (1, 1, -1),
        (-1, 1, -1),
        (-1, -1, 1),
        (1, -1, 1),
        (1, 1, 1),
        (-1, 1, 1),
    ]
    faces = [
        (1, 4, 3, 2),
        (5, 6, 7, 8),
        (1, 2, 6, 5),
        (2, 3, 7, 6),
        (3, 4, 8, 7),
        (4, 1, 5, 8),
    ]
    lines = ["v %g %g %g" % vertex for vertex in vertices]
    lines += ["f " + " ".join(str(i) for i in face) for face in faces]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def write_plane_glb(path: Path):
    # One flat quad in XY at z=0 with UVs and +Z normals: the simplest high-poly
    # source a normal bake can rasterise onto a remeshed low-poly plane.
    positions = [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0)]
    normals = [(0, 0, 1)] * 4
    uvs = [(0, 0), (1, 0), (1, 1), (0, 1)]
    indices = [0, 1, 2, 0, 2, 3]
    buffer = bytearray()
    views = []
    accessors = []

    def add_view(data, target=None):
        while len(buffer) % 4:
            buffer.append(0)
        offset = len(buffer)
        buffer.extend(data)
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(data)}
        if target is not None:
            view["target"] = target
        views.append(view)
        return len(views) - 1

    def add_accessor(view, component, count, kind, minimum=None, maximum=None):
        accessor = {"bufferView": view, "componentType": component, "count": count, "type": kind}
        if minimum is not None:
            accessor["min"] = minimum
            accessor["max"] = maximum
        accessors.append(accessor)
        return len(accessors) - 1

    pos_view = add_view(b"".join(struct.pack("<3f", *p) for p in positions), 34962)
    nrm_view = add_view(b"".join(struct.pack("<3f", *p) for p in normals), 34962)
    uv_view = add_view(b"".join(struct.pack("<2f", *p) for p in uvs), 34962)
    idx_view = add_view(b"".join(struct.pack("<H", i) for i in indices), 34963)
    pos_acc = add_accessor(pos_view, 5126, 4, "VEC3", [-1, -1, 0], [1, 1, 0])
    nrm_acc = add_accessor(nrm_view, 5126, 4, "VEC3")
    uv_acc = add_accessor(uv_view, 5126, 4, "VEC2")
    idx_acc = add_accessor(idx_view, 5123, 6, "SCALAR")
    document = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}],
        "meshes": [
            {
                "primitives": [
                    {
                        "attributes": {"POSITION": pos_acc, "NORMAL": nrm_acc, "TEXCOORD_0": uv_acc},
                        "indices": idx_acc,
                        "material": 0,
                    }
                ]
            }
        ],
        "materials": [{"name": "plane", "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1]}}],
        "buffers": [{"byteLength": len(buffer)}],
        "bufferViews": views,
        "accessors": accessors,
    }
    encoded = json.dumps(document, separators=(",", ":")).encode("utf-8")
    encoded += b" " * ((-len(encoded)) % 4)
    while len(buffer) % 4:
        buffer.append(0)
    total = 12 + 8 + len(encoded) + 8 + len(buffer)
    blob = bytearray(struct.pack("<III", 0x46546C67, 2, total))
    blob += struct.pack("<II", len(encoded), 0x4E4F534A) + encoded
    blob += struct.pack("<II", len(buffer), 0x004E4942) + bytes(buffer)
    path.write_bytes(bytes(blob))


def write_cube_glb(path: Path, copies: int = 1):
    # One triangulated cube mesh per copy, offset along X, each drawn by its own
    # node.  Two copies make the glTF multi-mesh walk trigger; one copy drives
    # the single-mesh --lods chain.  Positions and indices only: the fixture is
    # about output normals.
    corners = [
        (-1, -1, -1), (1, -1, -1), (1, 1, -1), (-1, 1, -1),
        (-1, -1, 1), (1, -1, 1), (1, 1, 1), (-1, 1, 1),
    ]
    quads = [
        (0, 3, 2, 1), (4, 5, 6, 7), (0, 1, 5, 4),
        (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7),
    ]
    triangles = []
    for a, b, c, d in quads:
        triangles += [(a, b, c), (a, c, d)]
    buffer = bytearray()
    views = []
    accessors = []

    def add_view(data, target=None):
        while len(buffer) % 4:
            buffer.append(0)
        offset = len(buffer)
        buffer.extend(data)
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(data)}
        if target is not None:
            view["target"] = target
        views.append(view)
        return len(views) - 1

    def add_accessor(view, component, count, kind, minimum=None, maximum=None):
        accessor = {"bufferView": view, "componentType": component, "count": count, "type": kind}
        if minimum is not None:
            accessor["min"] = minimum
            accessor["max"] = maximum
        accessors.append(accessor)
        return len(accessors) - 1

    index_view = add_view(b"".join(struct.pack("<3H", *tri) for tri in triangles), 34963)
    index_accessor = add_accessor(index_view, 5123, len(triangles) * 3, "SCALAR")
    meshes = []
    nodes = []
    for copy in range(copies):
        positions = [(x + 3.0 * copy, y, z) for x, y, z in corners]
        pos_view = add_view(b"".join(struct.pack("<3f", *p) for p in positions), 34962)
        pos_accessor = add_accessor(pos_view, 5126, len(positions), "VEC3",
            [3.0 * copy - 1.0, -1.0, -1.0], [3.0 * copy + 1.0, 1.0, 1.0])
        meshes.append({"primitives": [{"attributes": {"POSITION": pos_accessor}, "indices": index_accessor}]})
        nodes.append({"mesh": copy})
    document = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": list(range(copies))}],
        "nodes": nodes,
        "meshes": meshes,
        "buffers": [{"byteLength": len(buffer)}],
        "bufferViews": views,
        "accessors": accessors,
    }
    encoded = json.dumps(document, separators=(",", ":")).encode("utf-8")
    encoded += b" " * ((-len(encoded)) % 4)
    while len(buffer) % 4:
        buffer.append(0)
    total = 12 + 8 + len(encoded) + 8 + len(buffer)
    blob = bytearray(struct.pack("<III", 0x46546C67, 2, total))
    blob += struct.pack("<II", len(encoded), 0x4E4F534A) + encoded
    blob += struct.pack("<II", len(buffer), 0x004E4942) + bytes(buffer)
    path.write_bytes(bytes(blob))


def parse_obj(path: Path):
    vertices = []
    normals = []
    faces = []
    smoothing_directives = []
    current_group = 0
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("v "):
            vertices.append(tuple(float(x) for x in line.split()[1:4]))
        elif line.startswith("vn "):
            normals.append(tuple(float(x) for x in line.split()[1:4]))
        elif line.startswith("s "):
            value = line.split()[1]
            current_group = 0 if value in ("off", "0") else int(value)
            smoothing_directives.append(value)
        elif line.startswith("f "):
            corners = []
            for token in line.split()[1:]:
                parts = token.split("/")
                vi = int(parts[0]) - 1
                ni = int(parts[2]) - 1 if len(parts) > 2 and parts[2] else None
                corners.append((vi, ni))
            faces.append({"group": current_group, "corners": corners})
    return vertices, normals, faces, smoothing_directives


def newell(vertices, corner_indices):
    nx = ny = nz = 0.0
    for i, a in enumerate(corner_indices):
        b = corner_indices[(i + 1) % len(corner_indices)]
        ax, ay, az = vertices[a]
        bx, by, bz = vertices[b]
        nx += (ay - by) * (az + bz)
        ny += (az - bz) * (ax + bx)
        nz += (ax - bx) * (ay + by)
    length = math.sqrt(nx * nx + ny * ny + nz * nz)
    if length <= 1e-30:
        return (0.0, 0.0, 0.0)
    return (nx / length, ny / length, nz / length)


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def parse_glb(path: Path):
    data = path.read_bytes()
    magic, version, _ = struct.unpack_from("<III", data, 0)
    assert magic == 0x46546C67 and version == 2
    json_length, json_type = struct.unpack_from("<II", data, 12)
    assert json_type == 0x4E4F534A
    document = json.loads(data[20 : 20 + json_length])
    offset = 20 + json_length
    bin_length, bin_type = struct.unpack_from("<II", data, offset)
    assert bin_type == 0x004E4942
    binary = data[offset + 8 : offset + 8 + bin_length]
    return document, binary


def read_accessor(document, binary, index):
    accessor = document["accessors"][index]
    view = document["bufferViews"][accessor["bufferView"]]
    base = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
    component = accessor["componentType"]
    components = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}[accessor["type"]]
    fmt = {5126: "f", 5123: "H", 5125: "I", 5121: "B"}[component]
    stride = view.get("byteStride", struct.calcsize(fmt) * components)
    values = []
    for i in range(accessor["count"]):
        values.append(struct.unpack_from("<" + fmt * components, binary, base + i * stride))
    return values


def png_center_pixel(data: bytes):
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    pos = 8
    width = height = bit_depth = color_type = None
    idat = bytearray()
    while pos < len(data):
        length, kind = struct.unpack_from(">I4s", data, pos)
        chunk = data[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height, bit_depth, color_type, _, _, interlace = struct.unpack(">IIBBBBB", chunk)
            assert bit_depth == 8 and interlace == 0
        elif kind == b"IDAT":
            idat.extend(chunk)
        elif kind == b"IEND":
            break
    channels = {2: 3, 6: 4}[color_type]
    raw = zlib.decompress(bytes(idat))
    stride = width * channels
    previous = bytearray(stride)
    filter_type = 0
    cursor = 0
    rows = []
    for _ in range(height):
        filter_type = raw[cursor]
        cursor += 1
        row = bytearray(raw[cursor : cursor + stride])
        cursor += stride
        for x in range(stride):
            left = row[x - channels] if x >= channels else 0
            up = previous[x]
            up_left = previous[x - channels] if x >= channels else 0
            if filter_type == 1:
                row[x] = (row[x] + left) & 0xFF
            elif filter_type == 2:
                row[x] = (row[x] + up) & 0xFF
            elif filter_type == 3:
                row[x] = (row[x] + ((left + up) >> 1)) & 0xFF
            elif filter_type == 4:
                p = left + up - up_left
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - up_left)
                predictor = left if (pa <= pb and pa <= pc) else (up if pb <= pc else up_left)
                row[x] = (row[x] + predictor) & 0xFF
        rows.append(row)
        previous = row
    center = rows[height // 2]
    x = width // 2
    return tuple(center[x * channels : x * channels + 3])


class NormalModeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if BINARY is None:
            raise unittest.SkipTest("autoremesher CLI binary not built (set AR_BIN)")
        cls.tmp = tempfile.TemporaryDirectory(prefix="ar_normal_modes_")
        cls.dir = Path(cls.tmp.name)
        cls.cube = cls.dir / "cube.obj"
        write_cube(cls.cube)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cli(self, *arguments, expect=0):
        finished = subprocess.run(
            [str(BINARY)] + [str(a) for a in arguments],
            cwd=str(REPO),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if expect is not None:
            self.assertEqual(
                finished.returncode,
                expect,
                "command failed: %s\nstdout: %s\nstderr: %s"
                % (" ".join(str(a) for a in arguments), finished.stdout, finished.stderr),
            )
        return finished

    def remesh_cube(self, output_name, *extra):
        output = self.dir / output_name
        self.run_cli(
            "-i", self.cube, "-o", output, "--target-quads", "6", "--no-uv",
            "--log-level", "quiet", *extra,
        )
        return output

    def test_default_is_smooth_and_unchanged(self):
        default_out = self.remesh_cube("default.obj")
        smooth_out = self.remesh_cube("smooth.obj", "--normal-mode", "smooth")
        self.assertEqual(default_out.read_bytes(), smooth_out.read_bytes())

    def test_face_weighted_mode(self):
        output = self.remesh_cube(
            "weighted.obj", "--normal-mode", "face-weighted", "--feature-deg", "30"
        )
        vertices, normals, faces, directives = parse_obj(output)
        self.assertTrue(normals)
        self.assertEqual(len(normals), len(vertices))
        self.assertTrue(directives)
        self.assertTrue(all(face["group"] > 0 for face in faces))
        for normal in normals:
            self.assertAlmostEqual(dot(normal, normal), 1.0, places=5)

    def test_no_normals_still_writes_smoothing_groups(self):
        for mode in ("hard-edge", "face-weighted"):
            full = self.remesh_cube(
                "no_normals_full_" + mode + ".obj",
                "--normal-mode", mode, "--feature-deg", "30",
            )
            bare = self.remesh_cube(
                "no_normals_bare_" + mode + ".obj",
                "--normal-mode", mode, "--feature-deg", "30", "--no-normals",
            )
            _, full_normals, full_faces, full_directives = parse_obj(full)
            _, bare_normals, bare_faces, bare_directives = parse_obj(bare)
            self.assertTrue(full_normals)
            self.assertEqual(bare_normals, [])
            self.assertTrue(bare_directives, mode + " --no-normals must keep the s groups")
            self.assertEqual(bare_directives, full_directives)
            self.assertEqual(
                [face["group"] for face in bare_faces],
                [face["group"] for face in full_faces],
            )
            raw = bare.read_text(encoding="utf-8")
            self.assertNotIn("vn ", raw)
            for line in raw.splitlines():
                if line.startswith("f "):
                    self.assertNotIn("/", line)

        # The default smooth mode has no smoothing-group channel to write.
        default_bare = self.remesh_cube("no_normals_smooth.obj", "--no-normals")
        _, normals, _, directives = parse_obj(default_bare)
        self.assertEqual(normals, [])
        self.assertEqual(directives, [])

    def test_hard_edge_splits_normals_and_writes_smoothing_groups(self):
        output = self.remesh_cube(
            "hard.obj", "--normal-mode", "hard-edge", "--feature-deg", "30"
        )
        vertices, normals, faces, directives = parse_obj(output)
        self.assertTrue(directives, "hard-edge mode must write s groups")
        self.assertTrue(all(int(value) > 0 for value in directives))
        self.assertTrue(all(face["group"] > 0 for face in faces))
        for normal in normals:
            self.assertAlmostEqual(dot(normal, normal), 1.0, places=5)

        face_normals = []
        for face in faces:
            face_normals.append(newell(vertices, [corner[0] for corner in face["corners"]]))
            for corner_vertex, normal_index in face["corners"]:
                self.assertIsNotNone(normal_index)
                self.assertLess(normal_index, len(normals))

        # Every edge shared by two faces with dihedral >= 30 degrees must carry
        # different corner normals on its two sides.
        edges = {}
        for face_index, face in enumerate(faces):
            corners = face["corners"]
            for i, (vertex, normal_index) in enumerate(corners):
                j = (i + 1) % len(corners)
                other_vertex, other_normal_index = corners[j]
                key = (min(vertex, other_vertex), max(vertex, other_vertex))
                entries = edges.setdefault(key, [])
                entries.append(
                    (
                        face_index,
                        vertex,
                        normals[normal_index],
                        other_vertex,
                        normals[other_normal_index],
                    )
                )
        hard_edges = 0
        for entries in edges.values():
            if len(entries) != 2:
                continue
            first, second = entries
            angle = math.degrees(math.acos(max(-1.0, min(1.0, dot(face_normals[first[0]], face_normals[second[0]])))))
            if angle < 30.0 - 1e-6:
                continue
            hard_edges += 1
            # Match the normal each face assigns to each shared endpoint.
            def normal_at(entry, vertex):
                if entry[1] == vertex:
                    return entry[2]
                if entry[3] == vertex:
                    return entry[4]
                raise AssertionError("edge endpoint missing")

            for vertex in (first[1], first[3]):
                side_a = normal_at(first, vertex)
                side_b = normal_at(second, vertex)
                self.assertLessEqual(dot(side_a, side_b), math.cos(math.radians(30.0)) + 1e-4)
                self.assertLess(dot(side_a, side_b), 1.0 - 1e-6)
        self.assertGreater(hard_edges, 0, "fixture should produce at least one hard edge")

    def test_high_feature_threshold_keeps_one_smoothing_group(self):
        output = self.remesh_cube(
            "hard179.obj", "--normal-mode", "hard-edge", "--feature-deg", "179"
        )
        _, normals, faces, directives = parse_obj(output)
        self.assertTrue(normals)
        self.assertEqual(set(face["group"] for face in faces), {1})
        self.assertEqual(set(directives), {"1"})

    def test_threads_are_byte_identical(self):
        output_one = self.remesh_cube(
            "hard_t1.obj", "--normal-mode", "hard-edge", "--feature-deg", "30", "--threads", "1"
        )
        output_many = self.remesh_cube(
            "hard_t4.obj", "--normal-mode", "hard-edge", "--feature-deg", "30", "--threads", "4"
        )
        self.assertEqual(output_one.read_bytes(), output_many.read_bytes())

    def test_glb_hard_edge_normals_follow_faces(self):
        obj_output = self.remesh_cube(
            "hard_for_glb.obj", "--normal-mode", "hard-edge", "--feature-deg", "30"
        )
        output = self.dir / "hard.glb"
        self.run_cli(
            "-i", self.cube, "-o", output, "--normal-mode", "hard-edge",
            "--feature-deg", "30", "--target-quads", "6", "--log-level", "quiet",
        )
        obj_vertices, obj_normals, obj_faces, _ = parse_obj(obj_output)
        document, binary = parse_glb(output)
        glb_corners = set()
        normals_by_position = {}
        for primitive in document["meshes"][0]["primitives"]:
            positions = read_accessor(document, binary, primitive["attributes"]["POSITION"])
            normals = read_accessor(document, binary, primitive["attributes"]["NORMAL"])
            for position, normal in zip(positions, normals):
                key = tuple(round(value, 5) for value in position)
                glb_corners.add((key, tuple(round(value, 5) for value in normal)))
                normals_by_position.setdefault(key, set()).add(
                    tuple(round(value, 5) for value in normal)
                )
        self.assertTrue(glb_corners)
        for face in obj_faces:
            for vertex_index, normal_index in face["corners"]:
                position = tuple(round(value, 5) for value in obj_vertices[vertex_index])
                normal = tuple(round(value, 5) for value in obj_normals[normal_index])
                self.assertIn((position, normal), glb_corners)
        # A hard edge shares a position between two vertices with different normals.
        self.assertTrue(any(len(values) > 1 for values in normals_by_position.values()))

    def test_flat_plane_normal_bake_stays_neutral(self):
        plane = self.dir / "plane.glb"
        write_plane_glb(plane)
        for mode in ("smooth", "hard-edge"):
            output = self.dir / ("plane_" + mode + ".glb")
            self.run_cli(
                "-i", plane, "-o", output, "--bake-textures", "--bake-normal",
                "--bake-res", "512", "--normal-mode", mode,
                "--target-quads", "4", "--log-level", "quiet",
            )
            document, binary = parse_glb(output)
            material = document["materials"][0]
            self.assertIn("normalTexture", material)
            texture = document["textures"][material["normalTexture"]["index"]]
            image = document["images"][texture["source"]]
            view = document["bufferViews"][image["bufferView"]]
            offset = view.get("byteOffset", 0)
            png = binary[offset : offset + view["byteLength"]]
            pixel = png_center_pixel(png)
            self.assertLessEqual(abs(pixel[0] - 127), 2)
            self.assertLessEqual(abs(pixel[1] - 127), 2)
            self.assertGreaterEqual(pixel[2], 253)

    def test_help_lists_normal_mode(self):
        finished = self.run_cli("--help-all")
        self.assertIn("--normal-mode", finished.stdout)

    def check_glb_has_split_normals(self, path):
        document, binary = parse_glb(path)
        total_vertices = 0
        split_position = False
        for mesh in document.get("meshes", []):
            for primitive in mesh.get("primitives", []):
                attributes = primitive["attributes"]
                self.assertIn("NORMAL", attributes)
                positions = read_accessor(document, binary, attributes["POSITION"])
                normals = read_accessor(document, binary, attributes["NORMAL"])
                total_vertices += len(positions)
                by_position = {}
                for position, normal in zip(positions, normals):
                    self.assertAlmostEqual(dot(normal, normal), 1.0, places=4)
                    key = tuple(round(value, 5) for value in position)
                    normalized = tuple(round(value, 5) for value in normal)
                    by_position.setdefault(key, set()).add(normalized)
                if any(len(values) > 1 for values in by_position.values()):
                    split_position = True
        self.assertGreater(total_vertices, 0)
        self.assertTrue(split_position, "hard-edge output should carry split normals")

    def test_multi_mesh_hard_edge_glb(self):
        source = self.dir / "multi.glb"
        write_cube_glb(source, 2)
        hard = self.dir / "multi_hard.glb"
        self.run_cli(
            "-i", source, "-o", hard, "--normal-mode", "hard-edge",
            "--feature-deg", "30", "--target-quads", "6", "--log-level", "quiet",
        )
        document, _ = parse_glb(hard)
        self.assertGreaterEqual(len(document.get("meshes", [])), 2)
        self.check_glb_has_split_normals(hard)

        default = self.dir / "multi_default.glb"
        smooth = self.dir / "multi_smooth.glb"
        for output, extra in ((default, ()), (smooth, ("--normal-mode", "smooth"))):
            self.run_cli(
                "-i", source, "-o", output, "--target-quads", "6",
                "--log-level", "quiet", *extra,
            )
        self.assertEqual(default.read_bytes(), smooth.read_bytes())

    def test_lod_hard_edge_glb(self):
        source = self.dir / "single.glb"
        write_cube_glb(source, 1)
        output = self.dir / "lod_hard.glb"
        self.run_cli(
            "-i", source, "-o", output, "--normal-mode", "hard-edge",
            "--feature-deg", "30", "--target-quads", "64",
            "--lods", "100%,50%", "--log-level", "quiet",
        )
        lod1 = self.dir / "lod_hard_LOD1.glb"
        self.assertTrue(output.is_file())
        self.assertTrue(lod1.is_file(), "LOD1 sidecar should be written next to the base GLB")
        self.check_glb_has_split_normals(output)
        self.check_glb_has_split_normals(lod1)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument("--bin", type=Path)
    arguments, unittest_args = parser.parse_known_args()
    if arguments.bin is not None:
        BINARY = arguments.bin.resolve()
        if not BINARY.is_file():
            parser.error(f"CLI binary not found: {BINARY}")
    unittest.main(argv=[sys.argv[0], *unittest_args])
