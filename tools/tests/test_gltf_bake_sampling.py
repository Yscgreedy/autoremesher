#!/usr/bin/env python3
"""Exercise source address modes and output row order through the real CLI."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from collections import Counter

from test_bake_projection_cache import find_binary, make_fixture

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "gates"))
from gen_asset_fixture import read_png_rgba  # noqa: E402


def embedded_base_color(path):
    raw = path.read_bytes()
    json_length = struct.unpack_from("<I", raw, 12)[0]
    doc = json.loads(raw[20:20 + json_length])
    binary = raw[28 + json_length:]
    slot = doc["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]
    texture = doc["textures"][slot["index"]]
    view = doc["bufferViews"][doc["images"][texture["source"]]["bufferView"]]
    start = view.get("byteOffset", 0)
    return read_png_rgba(binary[start:start + view["byteLength"]])


class GltfBakeSamplingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.binary = find_binary()
        if cls.binary is None:
            raise unittest.SkipTest("built autoremesher CLI not found; set AUTOREMESHER_BIN")

    def bake(self, fixture, output, both=False):
        command = [
            str(self.binary), "-i", str(fixture), "-o", str(output), "-q", "100",
            "--bake-textures", "--bake-res", "512", "--threads", "1", "--json",
        ]
        if both:
            command += ["--output-format", "both"]
        result = subprocess.run(command, capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        return embedded_base_color(output)

    def test_gltf_source_uv_address_modes(self):
        # The fixture's source bytes at column x, row y are (31*x, 47*y,19*(x+y))
        # modulo 256. Sample texel centres except for the bilinear seam case.
        cases = [
            ("top_origin", (.1875, .1875), None, (31, 47, 38)),
            ("bottom", (.1875, .8125), None, (31, 26, 133)),
            ("default_repeat", (-.8125, 1.1875), None, (31, 47, 38)),
            ("mixed_explicit", (1.8125, -.8125), (33648, 10497), (31, 47, 38)),
            ("mirror_vertical", (.1875, 1.1875), (33071, 33648), (31, 26, 133)),
            ("clamp", (1.1875, -.8125), (33071, 33071), (217, 0, 133)),
            # Linear-light midpoint of edge texels (217,47,152) and (0,47,19).
            ("repeat_tap_at_tile_edge", (1, .1875), None, (159, 47, 111)),
        ]
        with tempfile.TemporaryDirectory(prefix="gltf_bake_uv_") as path:
            root = Path(path)
            for name, uv, wraps, expected in cases:
                with self.subTest(case=name):
                    fixture, output = root / f"{name}.glb", root / f"{name}_out.glb"
                    make_fixture(fixture, source_uv=uv, wraps=wraps)
                    _, _, raw = self.bake(fixture, output)
                    opaque = Counter(raw[i:i + 3] for i in range(0, len(raw), 4) if raw[i + 3])
                    self.assertGreater(sum(opaque.values()), 0)
                    self.assertEqual(list(opaque), [bytes(expected)])

    def test_glb_atlas_and_obj_sidecar_use_opposite_row_origins(self):
        with tempfile.TemporaryDirectory(prefix="gltf_bake_atlas_") as path:
            root = Path(path)
            fixture, output = root / "source.glb", root / "out.glb"
            make_fixture(fixture)
            width, height, embedded = self.bake(fixture, output, both=True)
            obj_width, obj_height, sidecar = read_png_rgba((root / "out_mat0_basecolor.png").read_bytes())
            self.assertEqual((obj_width, obj_height), (width, height))
            self.assertNotEqual(embedded, sidecar, "asymmetric fixture must distinguish row order")
            stride = 4 * width
            self.assertEqual(embedded, b"".join(sidecar[i:i + stride]
                                               for i in range((height - 1) * stride, -1, -stride)))


if __name__ == "__main__":
    unittest.main()
