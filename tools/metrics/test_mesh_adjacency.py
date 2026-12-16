#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""mesh_adjacency 自检：已知答案锁定共享邻接/并查集原语（unittest）。"""

from __future__ import annotations

import os
import subprocess
import sys
import unittest

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import mesh_adjacency as ma  # noqa: E402


class TestToolEntrypoints(unittest.TestCase):
    def test_module_and_direct_script_help(self):
        # This test module adjusts sys.path; launch fresh interpreters so it
        # cannot mask a broken sibling import in either command-line mode.
        root = os.path.dirname(os.path.dirname(HERE))
        env = os.environ.copy()
        env.pop("PYTHONPATH", None)
        for name in ("mesh_metrics", "topology_invariants"):
            for args in (["-m", "tools.metrics." + name], [os.path.join(HERE, name + ".py")]):
                with self.subTest(args=args):
                    result = subprocess.run(
                        [sys.executable, *args, "--help"], cwd=root, env=env, capture_output=True,
                        encoding="utf-8", errors="replace", timeout=60)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(name, result.stdout)


class TestUnionLabels(unittest.TestCase):
    def test_components_small_label(self):
        pairs = np.array([[0, 1], [3, 4], [1, 2], [4, 5]], dtype=np.int64)
        np.testing.assert_array_equal(ma.union_labels(6, pairs), [0, 0, 0, 3, 3, 3])

    def test_isolated_and_edge_cases(self):
        pairs = np.array([[1, 2]], dtype=np.int64)
        np.testing.assert_array_equal(ma.union_labels(4, pairs), [0, 1, 1, 3])
        np.testing.assert_array_equal(ma.union_labels(3, None), [0, 1, 2])
        np.testing.assert_array_equal(ma.union_labels(0, pairs), np.zeros(0, dtype=np.int64))

    def test_long_chain_collapses_to_zero(self):
        pairs = np.stack([np.arange(39), np.arange(1, 40)], axis=1)
        np.testing.assert_array_equal(ma.union_labels(40, pairs), np.zeros(40, dtype=np.int64))

    def test_tool_aliases_share_implementation(self):
        import mesh_metrics as mm
        import topology_invariants as ti
        self.assertIs(mm.union_labels, ma.union_labels)
        self.assertIs(ti.union_labels, ma.union_labels)


class TestEdgePrimitives(unittest.TestCase):
    def test_face_corner_edges_tri_and_quad(self):
        starts = np.array([0, 3, 7], dtype=np.int64)
        sizes = np.array([3, 4], dtype=np.int64)
        idx = np.array([0, 1, 2, 2, 3, 1, 0], dtype=np.int64)
        a, b, face_of = ma.face_corner_edges(starts, sizes, idx)
        np.testing.assert_array_equal(a, [0, 1, 2, 2, 3, 1, 0])
        np.testing.assert_array_equal(b, [1, 2, 0, 3, 1, 0, 2])
        np.testing.assert_array_equal(face_of, [0, 0, 0, 1, 1, 1, 1])

    def test_face_corner_edges_empty(self):
        a, b, face_of = ma.face_corner_edges(
            np.zeros(1, dtype=np.int64), np.zeros(0, dtype=np.int64),
            np.zeros(0, dtype=np.int64))
        self.assertEqual((a.size, b.size, face_of.size), (0, 0, 0))

    def test_undirected_keys_and_decode(self):
        lo, hi, key = ma.undirected_edge_keys(
            np.array([2, 0, 1], dtype=np.int64),
            np.array([0, 2, 1], dtype=np.int64), 4)
        np.testing.assert_array_equal(lo, [0, 0, 1])
        np.testing.assert_array_equal(hi, [2, 2, 1])
        np.testing.assert_array_equal(key, [2, 2, 5])
        dlo, dhi = ma.decode_edge_keys(np.unique(key), 4)
        np.testing.assert_array_equal(dlo, [0, 1])
        np.testing.assert_array_equal(dhi, [2, 1])
        # nv=0 is clamped to 1 so keys stay non-degenerate.
        _, _, key0 = ma.undirected_edge_keys(np.array([0]), np.array([0]), 0)
        np.testing.assert_array_equal(key0, [0])

    def test_edge_face_pairs(self):
        faces = np.array([0, 1, 2, 3, 4, 5], dtype=np.int64)
        pairs = ma.edge_face_pairs(faces, np.array([0, 2, 5]), np.array([2, 3, 1]))
        np.testing.assert_array_equal(pairs, [[0, 1], [2, 3], [2, 4]])
        empty = ma.edge_face_pairs(faces, np.zeros(0, dtype=np.int64), np.zeros(0, dtype=np.int64))
        self.assertEqual(empty.shape, (0, 2))


if __name__ == "__main__":
    unittest.main(verbosity=2)