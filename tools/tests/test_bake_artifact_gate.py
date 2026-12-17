from pathlib import Path
import tempfile
import unittest
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from bake_artifact_gate import audit  # noqa: E402
from png_rgba import make_png  # noqa: E402


class BakeArtifactGateTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.obj = self.root / "mesh.obj"

    def fixture(self, uv="vt .2 .2\nvt .7 .2\nvt .2 .8\n", face="1/1 2/2 3/3", opacity="", alpha=255):
        self.obj.write_text(f"mtllib mesh.mtl\nusemtl Skin\nv 0 0 0\nv 1 0 0\nv 0 1 0\n{uv}f {face}\n",
                            encoding="utf-8")
        (self.root / "mesh.mtl").write_text(f"newmtl Skin\nmap_Kd atlas.png\n{opacity}", encoding="utf-8")
        (self.root / "atlas.png").write_bytes(make_png(4, 4, lambda _x, _y: (80, 90, 100, alpha)))

    def check(self, **kwargs):
        options = {"channels": ("basecolor",), "opaque_source": True}
        return audit(self.obj, **(options | kwargs))

    def test_zero_and_sample_population_are_explicit(self):
        self.fixture(face="1/-3 2/-2 3/-1")
        report = self.check()
        self.assertEqual(report["status"], "pass")
        self.assertEqual(report["parts"][0]["samples"], 7)
        self.assertEqual(report["parts"][0]["zero_alpha_samples"], 0)

    def test_transparent_pixels_require_proven_opaque_source(self):
        self.fixture(alpha=0)
        self.assertEqual(self.check(opaque_source=False)["status"], "opacity_unknown")
        report = self.check()
        self.assertEqual(report["status"], "fail")
        self.assertEqual(report["parts"][0]["zero_alpha_samples"], 7)
        self.fixture(alpha=0, opacity="d 0.5\n")
        self.assertEqual(self.check()["status"], "opacity_unknown")

    def test_missing_channel_or_uv_is_not_an_empty_pass(self):
        self.fixture(face="1 2 3")
        report = self.check()
        self.assertEqual(report["status"], "unmapped")
        self.assertEqual(report["parts"][0]["unmapped_triangles"], 1)
        self.assertEqual(report["parts"][0]["samples"], 0)
        self.assertEqual(self.check(channels=("normal",))["missing_channels"], ["normal"])

    def test_missing_material_is_not_factor_only(self):
        self.fixture()
        text = self.obj.read_text(encoding="utf-8")
        self.obj.write_text(text.replace("usemtl Skin\n", ""), encoding="utf-8")
        self.assertEqual(self.check()["parts"][0]["status"], "unmapped")

    def test_invalid_and_degenerate_uvs_are_not_sampled(self):
        for vt_line, counter in (("0 0", "degenerate_uv_triangles"), ("NaN 0", "invalid_uv_triangles"),
                                 ("1.001 0", "invalid_uv_triangles")):
            with self.subTest(vt_line=vt_line):
                self.fixture(uv=f"vt 0 0\nvt .5 0\nvt {vt_line}\n")
                report = self.check()
                self.assertEqual(report["status"], "fail")
                self.assertEqual(report["parts"][0][counter], 1)
                self.assertEqual(report["parts"][0]["samples"], 0)

    def test_nonfinite_position_is_not_measurable(self):
        self.fixture()
        text = self.obj.read_text(encoding="utf-8")
        self.obj.write_text(text.replace("v 0 0 0", "v nan 0 0"), encoding="utf-8")
        report = self.check()
        self.assertEqual(report["status"], "invalid")
        self.assertIn("position is not finite", report["reason"])

    def test_corrupt_idat_checksum_is_not_measurable(self):
        self.fixture()
        png = self.root / "atlas.png"
        data = bytearray(png.read_bytes())
        offset = data.index(b"IDAT")
        payload_size = int.from_bytes(data[offset-4:offset], "big")
        data[offset + 4 + payload_size] ^= 1
        png.write_bytes(data)
        report = self.check()
        self.assertEqual(report["status"], "invalid")
        self.assertIn("IDAT CRC mismatch", report["reason"])

    def test_unknown_atlas_format_does_not_pass(self):
        self.fixture()
        (self.root / "atlas.png").write_bytes(b"not rgba8")
        self.assertEqual(self.check()["status"], "unsupported")


if __name__ == "__main__":
    unittest.main()
