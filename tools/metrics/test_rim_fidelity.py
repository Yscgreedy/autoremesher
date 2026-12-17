"""Deterministic fixture checks for source-rim layout and bidirectional fidelity."""

from pathlib import Path
import tempfile
import unittest

import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import boundary_conservation as bc  # noqa: E402


def square(x=0.0, y=0.0, side=1.0, z=0.0):
    return [(x, y, z), (x + side, y, z), (x + side, y + side, z), (x, y + side, z)]


def compare(points_a, faces_a, points_b, faces_b):
    a = bc.analyze_geometry("source", points_a, faces_a, "exact")
    b = bc.analyze_geometry("output", points_b, faces_b, "exact")
    return bc.rim_fidelity.measure(*a, *b)


class FidelityFixtures(unittest.TestCase):
    def test_reordered_and_resampled_rim_passes(self):
        a = square() + square(3)
        b = square(3) + [(0, 0, 0), (0.5, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
        report = compare(a, [[0, 1, 2, 3], [4, 5, 6, 7]],
                         b, [[0, 1, 2, 3], [8, 7, 6, 5, 4]])
        self.assertEqual(report["status"], "pass", report)
        self.assertEqual([(p["input_rim"], p["output_rim"]) for p in report["pairs"]], [(0, 1), (1, 0)])
        for p in report["pairs"]:
            self.assertAlmostEqual(p["input_to_output"]["p95_pct_input_diag"], 0.0)
            self.assertAlmostEqual(p["output_to_input"]["p95_pct_input_diag"], 0.0)

    def test_equal_count_cannot_hide_a_lost_rim_replaced_far_away(self):
        a, b = square() + square(3), square() + square(6)
        faces = [[0, 1, 2, 3], [4, 5, 6, 7]]
        report = compare(a, faces, b, faces)
        self.assertEqual(report["status"], "fail")
        self.assertEqual(report["input_rims"], report["output_rims"])
        self.assertEqual(report["missing_input_rim_ids"], [1])
        self.assertEqual(report["extra_output_rim_ids"], [1])

    def test_subtle_normal_shift_keeps_identity_but_fails_displacement(self):
        report = compare(square(), [[0, 1, 2, 3]], square(z=0.0045), [[0, 1, 2, 3]])
        self.assertEqual(report["status"], "fail")
        self.assertFalse(report["missing_input_rim_ids"])
        self.assertEqual(len(report["pairs"]), 1)
        pair = report["pairs"][0]
        for axis in ("input_to_output", "output_to_input"):
            row = pair[axis]
            self.assertGreater(row["p95_pct_input_diag"], report["p95_limit_pct_input_diag"])
            self.assertLess(row["sampled_max_pct_input_diag"], report["sampled_max_limit_pct_input_diag"])
            self.assertFalse(row["meets_budget"])

    def test_unreferenced_vertices_cannot_relax_source_displacement_budget(self):
        face = [[0, 1, 2, 3]]
        report = compare(square(), face, square(z=0.01), face)
        self.assertEqual(report["status"], "fail")
        for orphan in ((1000, 1000, 0), (float("nan"), 1000, 0)):
            with self.subTest(orphan=orphan):
                self.assertEqual(compare(square() + [orphan], face, square(z=0.01), face), report)

    def test_collinear_polygon_is_not_a_surface(self):
        line = [(0, 0, 0), (1, 1, 1), (2, 2, 2), (3, 3, 3)]
        face = [[0, 1, 2, 3]]
        self.assertEqual(compare(line, face, line, face)["status"], "unmeasured")
        self.assertEqual(compare(square(), face, line, face)["status"], "fail")
        with_valid_polygon = [[0, 1, 2, 3], [4, 5, 6, 7]]
        points = square(x=5) + line
        self.assertEqual(compare(points, with_valid_polygon, points, with_valid_polygon)["status"], "unmeasured")

    def test_coarse_partial_perimeter_does_not_pass(self):
        b = [(0, 0, 0), (1, 0, 0), (1, .58, 0), (0, .58, 0)]
        report = compare(square(), [[0, 1, 2, 3]], b, [[0, 1, 2, 3]])
        self.assertNotEqual(report["status"], "pass")

    def test_ambiguous_overlapping_proximity_not_reported_as_merge(self):
        faces = [[0, 1, 2, 3], [4, 5, 6, 7]]
        a = square(z=-0.002) + square(z=0.002)
        b = square() + square(x=.002, y=.002, side=.996)
        report = compare(a, faces, b, faces)
        self.assertEqual(report["status"], "ambiguous", report)
        self.assertEqual(report["merged_output_rims"], [])
        self.assertEqual(report["fragmented_input_rims"], [])
        self.assertEqual(report["uncertain_output_rim_ids"], [0, 1])

    def test_merge_and_fragment_need_bilateral_evidence(self):
        separate = square() + square(2)
        joined = [(0, 0, 0), (1, 0, 0), (2, 0, 0), (3, 0, 0), (3, 1, 0), (2, 1, 0), (1, 1, 0), (0, 1, 0)]
        a, b = [[0, 1, 2, 3], [4, 5, 6, 7]], [list(range(8))]
        merge = compare(separate, a, joined, b)
        self.assertEqual(merge["merged_output_rims"], [{"output_rim": 0, "input_rims": [0, 1]}])
        self.assertEqual(merge["missing_input_rim_ids"], [])
        split = compare(joined, b, separate, a)
        self.assertEqual(split["fragmented_input_rims"], [{"input_rim": 0, "output_rims": [0, 1]}])
        self.assertEqual(split["extra_output_rim_ids"], [])

    def test_empty_invalid_and_closed_are_separate_from_green(self):
        closed = [[0, 1, 2], [0, 3, 1], [1, 3, 2], [2, 3, 0]]
        xyz = [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1)]
        self.assertEqual(compare(xyz, closed, xyz, closed)["status"], "no_rims")
        self.assertEqual(compare(xyz, closed, [], [])["status"], "unmeasured")
        invalid = square(z=float("nan"))
        self.assertEqual(compare(invalid, [[0, 1, 2, 3]], square(), [[0, 1, 2, 3]])["status"], "unmeasured")

    def test_exact_weld_cancels_position_duplicate_seam_not_a_real_opening(self):
        with tempfile.TemporaryDirectory() as tmp:
            source, output = Path(tmp, "source.obj"), Path(tmp, "remesh.obj")
            source.write_text(
                "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nv 0 0 0\nv 1 1 0\nf 1 2 3\nf 5 6 4\n",
                encoding="utf-8",
            )
            output.write_text("v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf 1 2 3 4\n", encoding="utf-8")
            case = bc.run_case("seamed", str(source), str(output), "exact", "none", 2.0, source_fidelity=True)
            self.assertEqual(case["input"]["loop_walk_count"], 2)  # Legacy indexed input remains unchanged.
            self.assertEqual(case["source_fidelity"]["input_rims"], 1)
            self.assertEqual(case["source_fidelity"]["status"], "pass")
            self.assertEqual(bc.main(["--input", str(source), "--output", str(output), "--strict-fidelity"]), 0)


if __name__ == "__main__":
    unittest.main()
