#!/usr/bin/env python3
"""TextureBaker multi-channel bake regression tests (#128).

Builds a self-contained, fully textured glTF with every supported PBR
extension slot, runs the real CLI with `--bake-textures` plus the extra
channels, and checks that one-thread and multi-thread runs produce
byte-identical outputs (the cached projection must not change pixels or
depend on worker count).  When AUTOREMESHER_BASELINE_BIN points at a
pre-change binary, the same fixtures are also compared against it.

Run from the repository root:
    python3 -m unittest discover -s tools/tests -p "test_bake_projection_cache.py" -v
"""

from __future__ import annotations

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


def find_binary() -> Path | None:
    env = os.environ.get("AUTOREMESHER_BIN")
    candidates = [Path(env)] if env else []
    candidates += [
        REPO / "build" / "cli" / "dist" / "autoremesher.exe",
        REPO / "build" / "cli" / "dist" / "autoremesher",
    ]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def png_bytes(width: int = 8, height: int = 8) -> bytes:
    rows = []
    for y in range(height):
        row = bytearray(b"\x00")
        for x in range(width):
            row.extend(((x * 31) % 256, (y * 47) % 256, ((x + y) * 19) % 256, 255))
        rows.append(bytes(row))

    def chunk(tag: bytes, data: bytes) -> bytes:
        return (struct.pack(">I", len(data)) + tag + data
                + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(b"".join(rows)))
            + chunk(b"IEND", b""))


def icosphere() -> tuple[list[tuple[float, float, float]], list[tuple[int, int, int]]]:
    phi = (1.0 + math.sqrt(5.0)) / 2.0
    raw = [
        (-1, phi, 0), (1, phi, 0), (-1, -phi, 0), (1, -phi, 0),
        (0, -1, phi), (0, 1, phi), (0, -1, -phi), (0, 1, -phi),
        (phi, 0, -1), (phi, 0, 1), (-phi, 0, -1), (-phi, 0, 1),
    ]
    vertices = []
    for x, y, z in raw:
        length = math.sqrt(x * x + y * y + z * z)
        vertices.append((x / length, y / length, z / length))
    faces = [
        (0, 11, 5), (0, 5, 1), (0, 1, 7), (0, 7, 10), (0, 10, 11),
        (1, 5, 9), (5, 11, 4), (11, 10, 2), (10, 7, 6), (7, 1, 8),
        (3, 9, 4), (3, 4, 2), (3, 2, 6), (3, 6, 8), (3, 8, 9),
        (4, 9, 5), (2, 4, 11), (6, 2, 10), (8, 6, 7), (9, 8, 1),
    ]
    midpoint: dict[tuple[int, int], int] = {}

    def middle(a: int, b: int) -> int:
        key = (a, b) if a < b else (b, a)
        if key not in midpoint:
            x = vertices[a][0] + vertices[b][0]
            y = vertices[a][1] + vertices[b][1]
            z = vertices[a][2] + vertices[b][2]
            length = math.sqrt(x * x + y * y + z * z)
            midpoint[key] = len(vertices)
            vertices.append((x / length, y / length, z / length))
        return midpoint[key]

    subdivided = []
    for a, b, c in faces:
        ab, bc, ca = middle(a, b), middle(b, c), middle(c, a)
        subdivided += [(a, ab, ca), (b, bc, ab), (c, ca, bc), (ab, bc, ca)]
    return vertices, subdivided


def make_fixture(path: Path, *, source_uv=None, wraps=None) -> None:
    vertices, faces = icosphere()
    positions, normals, uvs = [], [], []
    for x, y, z in vertices:
        positions += [x, y, z]
        normals += [x, y, z]
        uvs += [0.5 + math.atan2(z, x) / (2.0 * math.pi),
                0.5 + math.asin(max(-1.0, min(1.0, y))) / math.pi]
    if source_uv is not None:
        uvs = list(source_uv) * len(vertices)
    indices = [index for face in faces for index in face]
    chunks: list[bytes] = []
    views: list[dict] = []

    def add_view(data: bytes, target: int | None = None) -> int:
        chunks.append(b"\x00" * ((4 - len(chunks_blob()) % 4) % 4))
        offset = len(chunks_blob())
        chunks.append(data)
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(data)}
        if target is not None:
            view["target"] = target
        views.append(view)
        return len(views) - 1

    def chunks_blob() -> bytes:
        return b"".join(chunks)

    pos_view = add_view(struct.pack("<%df" % len(positions), *positions), 34962)
    nrm_view = add_view(struct.pack("<%df" % len(normals), *normals), 34962)
    uv_view = add_view(struct.pack("<%df" % len(uvs), *uvs), 34962)
    idx_view = add_view(struct.pack("<%dH" % len(indices), *indices), 34963)
    img_view = add_view(png_bytes())
    binary = bytearray(chunks_blob())
    binary.extend(b"\x00" * ((4 - len(binary) % 4) % 4))
    material = {
        "name": "fixture",
        "pbrMetallicRoughness": {
            "baseColorTexture": {"index": 0},
            "metallicRoughnessTexture": {"index": 0},
        },
        "normalTexture": {"index": 0},
        "emissiveTexture": {"index": 0},
        "occlusionTexture": {"index": 0},
        "extensions": {
            "KHR_materials_sheen": {
                "sheenColorTexture": {"index": 0},
                "sheenRoughnessTexture": {"index": 0},
            },
            "KHR_materials_clearcoat": {
                "clearcoatTexture": {"index": 0},
                "clearcoatRoughnessTexture": {"index": 0},
                "clearcoatNormalTexture": {"index": 0},
            },
            "KHR_materials_transmission": {"transmissionTexture": {"index": 0}},
            "KHR_materials_volume": {"thicknessTexture": {"index": 0}},
            "KHR_materials_specular": {
                "specularTexture": {"index": 0},
                "specularColorTexture": {"index": 0},
            },
            "KHR_materials_anisotropy": {"anisotropyTexture": {"index": 0}},
        },
    }
    document = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}],
        "meshes": [{
            "primitives": [{
                "attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2},
                "indices": 3,
                "material": 0,
            }],
        }],
        "materials": [material],
        "textures": [{"sampler": 0, "source": 0}],
        "samplers": [{"magFilter": 9729, "minFilter": 9987}],
        "images": [{"bufferView": img_view, "mimeType": "image/png"}],
        "accessors": [
            {"bufferView": pos_view, "componentType": 5126, "count": len(vertices),
             "type": "VEC3", "min": [-1.0, -1.0, -1.0], "max": [1.0, 1.0, 1.0]},
            {"bufferView": nrm_view, "componentType": 5126, "count": len(vertices), "type": "VEC3"},
            {"bufferView": uv_view, "componentType": 5126, "count": len(vertices), "type": "VEC2"},
            {"bufferView": idx_view, "componentType": 5123, "count": len(indices), "type": "SCALAR"},
        ],
        "bufferViews": views,
        "buffers": [{"byteLength": len(binary)}],
        "extensionsUsed": [
            "KHR_materials_sheen", "KHR_materials_clearcoat",
            "KHR_materials_transmission", "KHR_materials_volume",
            "KHR_materials_specular", "KHR_materials_anisotropy",
        ],
    }
    if source_uv is not None:
        # A base-color-only GLB exercises the loader's actual per-texture sampler.
        document["materials"] = [{"pbrMetallicRoughness": {"baseColorTexture": {"index": 0}}}]
        document.pop("extensionsUsed")
        if wraps is None:
            document["textures"][0].pop("sampler")
        else:
            document["samplers"][0].update(wrapS=wraps[0], wrapT=wraps[1])
    json_bytes = json.dumps(document, separators=(",", ":")).encode("utf-8")
    json_bytes += b" " * ((4 - len(json_bytes) % 4) % 4)
    body = (struct.pack("<I4s", len(json_bytes), b"JSON") + json_bytes
            + struct.pack("<I4s", len(binary), b"BIN\x00") + bytes(binary))
    path.write_bytes(struct.pack("<4sII", b"glTF", 2, 12 + len(body)) + body)


def run_bake(binary: Path, fixture: Path, out_dir: Path, threads: int, orm: bool) -> dict[str, bytes]:
    out_dir.mkdir(parents=True, exist_ok=True)
    output = out_dir / "out.glb"
    command = [
        str(binary), "-i", str(fixture), "-o", str(output), "-q", "100",
        "--bake-textures", "--bake-normal", "--bake-height", "--bake-id",
        "--bake-res", "512", "--threads", str(threads), "--json",
    ]
    if orm:
        command.append("--bake-orm")
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if result.returncode != 0:
        raise AssertionError("bake failed (%d): %s\n%s" % (result.returncode, " ".join(command), result.stderr))
    files = {output.name: output.read_bytes()}
    for path in sorted(out_dir.glob("out_mat0_*.png")):
        files[path.name] = path.read_bytes()
    return files


class BakeProjectionCacheTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.binary = find_binary()
        if cls.binary is None:
            raise unittest.SkipTest("built autoremesher CLI not found; set AUTOREMESHER_BIN")
        cls.tmp = tempfile.TemporaryDirectory(prefix="bake_cache_128_")
        cls.root = Path(cls.tmp.name)
        cls.fixture = cls.root / "fixture.glb"
        make_fixture(cls.fixture)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def _check(self, orm: bool) -> None:
        multi = run_bake(self.binary, self.fixture, self.root / ("multi_orm" if orm else "multi"), 4, orm)
        single = run_bake(self.binary, self.fixture, self.root / ("single_orm" if orm else "single"), 1, orm)
        self.assertEqual(sorted(multi), sorted(single))
        self.assertIn("out.glb", multi)
        self.assertIn("out_mat0_height.png", multi)
        self.assertIn("out_mat0_id.png", multi)
        for name in multi:
            self.assertEqual(multi[name], single[name], name + " differs by thread count")
        baseline = os.environ.get("AUTOREMESHER_BASELINE_BIN")
        if baseline:
            reference = run_bake(Path(baseline), self.fixture, self.root / ("baseline_orm" if orm else "baseline"), 4, orm)
            for name in multi:
                self.assertEqual(multi[name], reference.get(name), name + " differs from baseline")

    def test_cached_orm_bake_matches_across_threads_and_baseline(self):
        self._check(orm=True)

    def test_cached_non_orm_bake_matches_across_threads_and_baseline(self):
        self._check(orm=False)


if __name__ == "__main__":
    unittest.main()
