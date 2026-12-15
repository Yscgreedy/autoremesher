#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Shared mesh adjacency primitives for tools/metrics (numpy-only).

This module is the single source of truth for:
  * union-find component labels (``union_labels``) -- smallest-label per element;
  * undirected edge keys (``undirected_edge_keys`` / ``decode_edge_keys``);
  * face-corner directed edge enumeration (``face_corner_edges``);
  * edge -> adjacent-face pair expansion (``edge_face_pairs``).

All formulas match the prior per-tool implementations bit for bit so metric
values and JSON outputs stay unchanged.
"""

from __future__ import annotations

import numpy as np


def compress(parent, iters=16):
    """Pointer-jump compress a union-find parent array."""
    for _ in range(iters):
        p = parent[parent]
        if np.array_equal(p, parent):
            break
        parent = p
    return parent


def union_labels(n, pairs, max_iter=128):
    """n elements + (K,2) connection pairs -> smallest-label component id per element."""
    parent = np.arange(n, dtype=np.int64)
    if pairs is None or len(pairs) == 0 or n == 0:
        return parent
    a = pairs[:, 0]
    b = pairs[:, 1]
    for _ in range(max_iter):
        pa = parent[a]
        pb = parent[b]
        lo = np.minimum(pa, pb)
        hi = np.maximum(pa, pb)
        m = lo != hi
        if not m.any():
            break
        np.minimum.at(parent, hi[m], lo[m])
        parent = compress(parent)
    return compress(parent)


def undirected_edge_keys(a, b, nv):
    """Return (lo, hi, key) for directed corner endpoints; key = lo*max(nv,1)+hi."""
    maxnv = np.int64(max(int(nv), 1))
    lo = np.minimum(a, b).astype(np.int64, copy=False)
    hi = np.maximum(a, b).astype(np.int64, copy=False)
    key = lo * maxnv + hi
    return lo, hi, key


def decode_edge_keys(keys, nv):
    """Inverse of ``undirected_edge_keys``: keys -> (lo, hi) endpoint arrays."""
    maxnv = np.int64(max(int(nv), 1))
    keys = np.asarray(keys, dtype=np.int64)
    return (keys // maxnv).astype(np.int64), (keys % maxnv).astype(np.int64)


def face_corner_edges(face_starts, face_sizes, face_idx):
    """Per face-corner directed edges in CSR order: (a, b, face_of_corner)."""
    sizes = face_sizes
    if sizes.size == 0:
        z = np.zeros(0, dtype=np.int64)
        return z, z, z
    fs_rep = np.repeat(face_starts[:-1], sizes)
    sz_rep = np.repeat(sizes, sizes)
    local = np.arange(face_idx.size, dtype=np.int64) - fs_rep
    a = face_idx
    b = face_idx[fs_rep + (local + 1) % sz_rep]
    face_of = np.repeat(np.arange(sizes.size, dtype=np.int64), sizes)
    return a, b, face_of


def edge_face_pairs(face_by_sorted_edge, group_starts, group_counts):
    """Expand each edge group (count >= 2) into (first_face, other_face) pairs."""
    group_counts = np.asarray(group_counts, dtype=np.int64)
    multi = group_counts >= 2
    if not multi.any():
        return np.zeros((0, 2), dtype=np.int64)
    first = face_by_sorted_edge[group_starts[multi]]
    counts = group_counts[multi]
    n_each = counts - 1
    total_p = int(n_each.sum())
    if total_p == 0:
        return np.zeros((0, 2), dtype=np.int64)
    seg = np.repeat(np.cumsum(n_each) - n_each, n_each)
    member_pos = np.repeat(group_starts[multi] + 1, n_each) + (
        np.arange(total_p, dtype=np.int64) - seg)
    return np.stack([np.repeat(first, n_each), face_by_sorted_edge[member_pos]], axis=1)
