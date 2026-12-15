#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""boundary_conservation 自检：合成夹具已知答案（纯标准库，无外部资产依赖）。

运行:  python tools/metrics/test_boundary_conservation.py
"""

from __future__ import annotations

import math
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
sys.path.insert(0, TOOLS)

import boundary_conservation as bc  # noqa: E402
import boundary_fidelity as bf  # noqa: E402

_FAILED = []
_PASSED = []
_TMP = tempfile.TemporaryDirectory(prefix="boundary_conservation_test_")
_TMPDIR = _TMP.name
_COUNTER = [0]


def check(name, cond, detail=""):
    if cond:
        _PASSED.append(name)
        print("PASS  %s" % name)
    else:
        _FAILED.append(name)
        print("FAIL  %s  %s" % (name, detail))


def build_state(vertices, loops):
    """Build the stats/internal pair compare() takes from loops of vertex indices."""
    edges = []
    seen = set()
    for loop in loops:
        count = len(loop)
        for i in range(count):
            edge = bf.edge_key(loop[i], loop[(i + 1) % count])
            if edge not in seen:
                seen.add(edge)
                edges.append(edge)
    mean_edge = (sum(bf.length(bf.subtract(vertices[b], vertices[a])) for a, b in edges)
                 / len(edges)) if edges else 0.0
    stats = {
        "loop_walk_count": len(loops),
        "boundary_component_count": bf.component_count(edges),
        "boundary_edges": len(edges),
        "mean_edge_length": mean_edge,
        "loops": [bc._loop_row(vertices, loop, index) for index, loop in enumerate(loops)],
    }
    internal = {"vertices": vertices, "faces": [], "edges": edges, "loops": loops}
    return stats, internal


def compare_states(input_vertices, input_loops, output_vertices, output_loops,
                   match_tolerance=2.0):
    input_stats, input_internal = build_state(input_vertices, input_loops)
    output_stats, output_internal = build_state(output_vertices, output_loops)
    return bc.compare(input_stats, input_internal, output_stats, output_internal,
                      match_tolerance)


def square(x, y, size=1.0):
    return [(x, y, 0.0), (x + size, y, 0.0), (x + size, y + size, 0.0), (x, y + size, 0.0)]


def write_obj(vertices, faces, name):
    _COUNTER[0] += 1
    path = os.path.join(_TMPDIR, "%s_%d.obj" % (name, _COUNTER[0]))
    with open(path, "w", encoding="utf-8") as handle:
        for vertex in vertices:
            handle.write("v %.17g %.17g %.17g\n" % vertex)
        for face in faces:
            handle.write("f " + " ".join(str(index + 1) for index in face) + "\n")
    return path


def test_identical_square_is_green():
    vertices = square(0.0, 0.0)
    conservation = compare_states(vertices, [list(range(4))], vertices, [list(range(4))])
    check("identical_square_green", conservation["status"] == "green",
          str(conservation["red_reasons"]))
    loop = conservation["output_loops"][0]
    check("identical_square_owner", loop["matched_rim"] == 0 and loop["matched_rims"] == [0],
          str(loop))


def test_sealed_rim_is_missing():
    input_vertices = square(0.0, 0.0) + square(2.0, 0.0)
    output_vertices = square(0.0, 0.0)
    conservation = compare_states(input_vertices, [[0, 1, 2, 3], [4, 5, 6, 7]],
                                  output_vertices, [[0, 1, 2, 3]])
    check("sealed_rim_red", conservation["status"] == "red")
    check("sealed_rim_missing", [row["rim"] for row in conservation["missing_rims"]] == [1],
          str(conservation["missing_rims"]))
    check("sealed_rim_no_merge", conservation["merged_rims"] == [])


def test_loop_far_from_border_is_new():
    input_vertices = square(0.0, 0.0)
    output_vertices = square(0.0, 0.0) + square(10.0, 0.0)
    conservation = compare_states(input_vertices, [[0, 1, 2, 3]],
                                  output_vertices, [[0, 1, 2, 3], [4, 5, 6, 7]])
    check("far_loop_red", conservation["status"] == "red")
    check("far_loop_is_new", [row["loop"] for row in conservation["new_loops"]] == [1],
          str(conservation["new_loops"]))
    new_row = conservation["new_loops"][0]
    check("far_loop_not_pinned", new_row["matched_rim"] is None
          and new_row["on_input_border_edges"] == 0 and new_row["rim_votes"] == {"0": 4},
          str(new_row))
    check("far_loop_no_missing", conservation["missing_rims"] == [])


def test_one_walk_merging_two_rims_is_merged_not_missing():
    # Two separate input openings, one output walk tracing around both.
    input_vertices = square(0.0, 0.0) + square(2.0, 0.0)
    output_vertices = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (2.0, 0.0, 0.0), (3.0, 0.0, 0.0),
                       (3.0, 1.0, 0.0), (2.0, 1.0, 0.0), (1.0, 1.0, 0.0), (0.0, 1.0, 0.0)]
    conservation = compare_states(input_vertices, [[0, 1, 2, 3], [4, 5, 6, 7]],
                                  output_vertices, [list(range(8))])
    check("merged_walk_red", conservation["status"] == "red")
    check("merged_walk_no_missing", conservation["missing_rims"] == [],
          str([row["rim"] for row in conservation["missing_rims"]]))
    check("merged_rims_reported", [row["rim"] for row in conservation["merged_rims"]] == [0, 1],
          str([row["rim"] for row in conservation["merged_rims"]]))
    loop = conservation["output_loops"][0]
    check("merged_walk_owners", loop["matched_rims"] == [0, 1] and loop["matched_rim"] == 0,
          str(loop))
    check("merged_red_reason", any("merged" in reason for reason in conservation["red_reasons"]),
          str(conservation["red_reasons"]))


def test_bowtie_contact_is_warn():
    # Input rims are separate components; the output loops share one vertex.
    input_vertices = (square(0.0, 0.0)
                      + [(1.0, 1.0, 0.0), (2.0, 1.0, 0.0), (2.0, 2.0, 0.0), (1.0, 2.0, 0.0)])
    output_vertices = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (1.0, 1.0, 0.0), (0.0, 1.0, 0.0),
                       (2.0, 1.0, 0.0), (2.0, 2.0, 0.0), (1.0, 2.0, 0.0)]
    conservation = compare_states(input_vertices, [[0, 1, 2, 3], [4, 5, 6, 7]],
                                  output_vertices, [[0, 1, 2, 3], [2, 4, 5, 6]])
    check("bowtie_warn", conservation["status"] == "warn",
          "%s %s" % (conservation["status"], conservation["red_reasons"]))
    check("bowtie_component_delta", conservation["component_delta"] == -1
          and conservation["walk_delta"] == 0)
    check("bowtie_owners", [row["matched_rim"] for row in conservation["output_loops"]] == [0, 1],
          str([row["matched_rims"] for row in conservation["output_loops"]]))


def test_primary_owner_uses_on_border_votes_only():
    # Decagon output loop: 5 edges lie on input rims A/C, 5 edges sit just
    # outside tolerance but nearest to rim B.  B has the most raw votes yet no
    # on-border edge, so it must not become the primary owner.
    points = [(math.cos(2.0 * math.pi * i / 10.0), math.sin(2.0 * math.pi * i / 10.0), 0.0)
              for i in range(10)]

    def offset(point, distance):
        radius = math.hypot(point[0], point[1])
        scale = 1.0 + distance / radius
        return (point[0] * scale, point[1] * scale, 0.0)

    input_vertices = []

    def add_loop(positions):
        indices = []
        for position in positions:
            input_vertices.append(position)
            indices.append(len(input_vertices) - 1)
        return indices

    rim_a = add_loop([offset(points[i], 0.005) for i in [0, 1, 2, 3]])
    rim_b = add_loop([offset(points[i], 0.15) for i in [5, 6, 7, 8, 9, 0]])
    rim_c = add_loop([offset(points[i], 0.005) for i in [3, 4, 5]])
    conservation = compare_states(input_vertices, [rim_a, rim_b, rim_c],
                                  list(points), [list(range(10))], match_tolerance=0.05)
    loop = conservation["output_loops"][0]
    check("primary_matched_flag", loop["status"] == "matched", str(loop))
    check("primary_uses_near_votes", loop["matched_rim"] == 0 and loop["matched_rims"] == [0, 2],
          str(loop))
    check("far_rim_kept_diagnostic_only", loop["rim_votes"] == {"0": 3, "1": 5, "2": 2}
          and loop["near_border_rim_votes"] == {"0": 3, "2": 2},
          "%s / %s" % (loop["rim_votes"], loop["near_border_rim_votes"]))
    check("far_rim_missing", [row["rim"] for row in conservation["missing_rims"]] == [1],
          str([row["rim"] for row in conservation["missing_rims"]]))


def test_cli_round_trip_and_strict_exit():
    # Input: two disjoint quads (two boundary rims).  Output: one quad.
    input_vertices = square(0.0, 0.0) + square(2.0, 0.0)
    input_path = write_obj(input_vertices, [[0, 1, 2, 3], [4, 5, 6, 7]], "input")
    output_path = write_obj(square(0.0, 0.0), [[0, 1, 2, 3]], "output")
    case = bc.run_case("cli", input_path, output_path, "exact", "none", 2.0)
    check("cli_two_rims", case["input"]["loop_walk_count"] == 2
          and case["input"]["boundary_component_count"] == 2,
          str(case["input"]))
    check("cli_missing_rim", [row["rim"] for row in case["conservation"]["missing_rims"]] == [1],
          str(case["conservation"]["missing_rims"]))
    report_path = os.path.join(_TMPDIR, "report.json")
    argv = ["--input", input_path, "--output", output_path, "--json", report_path]
    check("cli_default_exit_zero", bc.main(argv) == 0)
    check("cli_strict_exit_one", bc.main(argv + ["--strict"]) == 1)
    check("cli_json_written", os.path.isfile(report_path))


def main():
    test_identical_square_is_green()
    test_sealed_rim_is_missing()
    test_loop_far_from_border_is_new()
    test_one_walk_merging_two_rims_is_merged_not_missing()
    test_bowtie_contact_is_warn()
    test_primary_owner_uses_on_border_votes_only()
    test_cli_round_trip_and_strict_exit()
    print("\n%d passed, %d failed" % (len(_PASSED), len(_FAILED)))
    return 1 if _FAILED else 0


if __name__ == "__main__":
    sys.exit(main())
