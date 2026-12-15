#!/usr/bin/env python3
"""Read-only quad-mesh regularity metrics (#241 / #256).

The tool answers two questions that the existing morphology / flow blocks do
not measure directly:

  * does the quad grid wrap into long helical strips or self-crossing strips
    instead of closing as short edge loops?  (helix_face_pct,
    strip_len_p95_norm)
  * is the quad flow locally straight and locally uniform?  (flow_turn_p95_deg,
    size_grad_p95)

Only the Python standard library is used.  The output is deterministic
(type-7 percentiles, the same linear interpolation numpy.percentile uses by
default) and does not depend on locale.

Definitions (also emitted in the JSON under "definitions")
---------------------------------------------------------
Input
    OBJ vertices and faces are read as written.  Faces with exactly four
    distinct vertices are quads (the only faces measured); triangles and
    polygons are kept as barriers so a strip that runs into one is treated as
    boundary-terminated, and the count is reported as non_quad_faces.
    --weld none keeps OBJ indices.  --weld exact (default) merges vertices at
    bit-identical positions.  --weld 1e-6 merges vertices within 1e-6 of the
    input bounding-box diagonal (same convention as tools/boundary_fidelity.py);
    for a merged cluster the lowest-index position is kept.  Quads that collapse
    to fewer than four distinct vertices after welding are dropped and counted.

Opposite-edge continuation and strips
    Every quad has two pairs of opposite edges: (e0,e2) and (e1,e3).  A "link"
    is one such opposite pair inside one quad.  Two links meet at an edge when
    that edge belongs to exactly two quad faces; an edge with 1 incident quad
    (mesh boundary, or shared with a non-quad face) or >2 incident faces
    terminates the walk.  A connected component of links is one strip:
      * closed / internal strip : every link endpoint edge has exactly two
        incident quad faces; the component is a cycle with no boundary or
        non-manifold termination.
      * boundary-terminated strip: open path ending at a mesh boundary,
        non-quad face or non-manifold edge.  Excluded from helix and internal
        strip-length statistics.
      * strip length L = number of links in the component = number of quad
        occurrences traversed (an axis's two links in one quad count as two
        occurrences when a strip revisits the quad).
      * self-intersecting (self-crossing) strip: the same quad occurs more
        than once in one strip, i.e. the strip visits the quad along both axes.
    The traversal is a single linear pass over the 2*F links (F = quad count),
    O(F); the finite link graph cannot loop forever, so no arbitrary step cap
    is needed.  (The issue's L_max = max(64, 4*sqrt(F)) is the safety threshold
    for the divergent case; here the full component is walked and every strip
    with L > 2*sqrt(F) or a repeated face is classified as divergent/helical.)

Metrics
    helix_face_pct
        Percentage of quad faces covered by closed (internal) strips that are
        helical: L > 2*sqrt(F) OR self-intersecting.  Coverage is the union
        over faces: a face belongs to two strips (one per axis) and is counted
        once if either of its strips is helical.  Balanced closed regular
        sphere / cylinder / torus grids give 0%; twisting raises it monotonically on
        the synthetic helical-cylinder fixture.
    strip_len_p95_norm
        p95 of L over closed/internal strips divided by sqrt(F).  null when no
        closed strip exists (e.g. an open planar sheet) or F == 0.
    flow_turn_p95_deg
        For every internal, valence-4 (regular) vertex v, take the four unit
        vectors e0..e3 to its neighbours in counter-clockwise order around the
        vertex normal, and
            theta(v) = max(acos(clamp(-e0.e2)), acos(clamp(-e1.e3)))
        i.e. the larger deviation of the two continuation pairs from a
        straight line, in degrees.  Boundary / non-manifold / non-quad-adjacent
        vertices, non-4-valent vertices and vertices with undefined normal are
        skipped (counts are reported).  Besides the all-mesh p50/p95, the
        "block" variant excludes vertices incident to a crease edge (dihedral
        >= --crease-deg, default 35 degrees).
    size_grad_p95
        For every internal edge shared by two quads that is not a crease edge
        (dihedral < --crease-deg), let A1, A2 be the two adjacent quad areas
        (sum of two triangle areas).  g(e) = max(A1/A2, A2/A1) - 1.  The metric
        is p95 (and p50) of g over those non-crease internal edges.  Edges with
        a zero / non-finite area are skipped and counted.  The all-edge variant
        (crease edges included) is reported separately as size_grad_all_*.
    Dihedral angles use the raw OBJ face winding; consistently oriented faces
    are assumed.  Inconsistent winding can turn a dihedral angle into its
    supplement and change the crease mask.

CLI
    python3 tools/quad_regularity.py MESH.obj [--weld none|exact|1e-6]
        [--crease-deg 35] [--format json|table] [--json OUT.json]

    --format json (default) prints JSON to stdout.  --format table prints a
    human-readable key/value table.  --json PATH always writes the JSON object
    to PATH (stdout still follows --format).  The tool is read-only: it never
    modifies the input mesh or any repository file other than --json PATH.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from collections import defaultdict


class QuadRegularityError(Exception):
    """Bad input or unreadable mesh."""


DEFINITIONS = {
    "weld": {
        "none": "keep OBJ vertex indices as written",
        "exact": "merge bit-identical positions (default)",
        "1e-6": "merge positions within 1e-6 of the input bbox diagonal; lowest-index position wins",
    },
    "quad_face": "face with exactly four distinct vertices after welding",
    "strip": "connected component of opposite-edge links (e0,e2)/(e1,e3) across quads with exactly 2 incident quad faces",
    "closed_strip": "strip whose every link-endpoint edge has exactly 2 incident quad faces (internal, no boundary/non-manifold termination)",
    "strip_length": "number of links / quad occurrences traversed in the strip",
    "self_intersect": "same quad occurs more than once in one strip (visited along both axes)",
    "helix_face_pct": "100 * quad faces covered by closed strips with length > 2*sqrt(F) or self-intersect / F; union over both axes of a face",
    "strip_len_p95_norm": "p95 of strip length over closed/internal strips divided by sqrt(F); null if no closed strip",
    "flow_turn_p95_deg": "p95 over internal valence-4 vertices of max(acos(-dot(e0,e2)), acos(-dot(e1,e3))) in degrees, neighbours in CCW order around the vertex normal",
    "flow_turn_block": "same as flow_turn over regular internal vertices not incident to a crease edge",
    "crease_edge": "internal edge whose two adjacent quad normals differ by at least --crease-deg degrees",
    "size_grad_p95": "p95 over non-crease internal quad edges of max(A1/A2, A2/A1)-1, quad area = sum of two triangle areas",
    "percentile": "type-7 linear interpolation, q in [0,1]",
}


# --------------------------------------------------------------------------- io

def load_obj(path):
    """Read OBJ vertices and faces (v / f only). Returns (positions, faces)."""
    vertices = []
    faces = []
    try:
        handle = open(path, "r", encoding="utf-8", errors="replace")
    except OSError as exc:
        raise QuadRegularityError("cannot read %s: %s" % (path, exc))
    with handle:
        for line_no, raw in enumerate(handle, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split()
            tag = parts[0]
            if tag == "v":
                if len(parts) < 4:
                    raise QuadRegularityError("%s:%d: vertex needs 3 coordinates" % (path, line_no))
                try:
                    vertices.append((float(parts[1]), float(parts[2]), float(parts[3])))
                except ValueError:
                    raise QuadRegularityError("%s:%d: bad vertex coordinate" % (path, line_no))
            elif tag == "f":
                if len(parts) < 4:
                    raise QuadRegularityError("%s:%d: face needs at least 3 vertices" % (path, line_no))
                indices = []
                for token in parts[1:]:
                    head = token.split("/", 1)[0]
                    try:
                        idx = int(head)
                    except ValueError:
                        raise QuadRegularityError("%s:%d: bad face index %r" % (path, line_no, token))
                    if idx > 0:
                        idx -= 1
                    elif idx < 0:
                        idx += len(vertices)
                    else:
                        raise QuadRegularityError("%s:%d: OBJ index 0 is invalid" % (path, line_no))
                    if idx < 0 or idx >= len(vertices):
                        raise QuadRegularityError("%s:%d: face index out of range" % (path, line_no))
                    indices.append(idx)
                faces.append(tuple(indices))
            # o / g / s / vn / vt / usemtl / mtllib / l / p / # are ignored
    if not vertices:
        raise QuadRegularityError("%s: no vertices" % path)
    if not faces:
        raise QuadRegularityError("%s: no faces" % path)
    return vertices, faces


# ----------------------------------------------------------------------- weld

class UnionFind:
    def __init__(self, n):
        self.parent = list(range(n))
        self.rank = [0] * n

    def find(self, x):
        parent = self.parent
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def union(self, a, b):
        ra, rb = self.find(a), self.find(b)
        if ra == rb:
            return
        if self.rank[ra] < self.rank[rb]:
            ra, rb = rb, ra
        self.parent[rb] = ra
        if self.rank[ra] == self.rank[rb]:
            self.rank[ra] += 1


def bbox_diagonal(positions):
    if not positions:
        return 0.0
    xs = [p[0] for p in positions]
    ys = [p[1] for p in positions]
    zs = [p[2] for p in positions]
    return math.sqrt((max(xs) - min(xs)) ** 2 + (max(ys) - min(ys)) ** 2 + (max(zs) - min(zs)) ** 2)


def weld_vertices(positions, mode):
    """Return (remap, welded_positions, effective_tolerance)."""
    n = len(positions)
    if mode == "none":
        return list(range(n)), list(positions), 0.0
    if mode == "exact":
        lookup = {}
        remap = [0] * n
        welded = []
        for i, p in enumerate(positions):
            key = (p[0], p[1], p[2])
            idx = lookup.get(key)
            if idx is None:
                idx = len(welded)
                lookup[key] = idx
                welded.append(p)
            remap[i] = idx
        return remap, welded, 0.0
    if mode == "1e-6":
        tol = 1e-6 * bbox_diagonal(positions)
        if not math.isfinite(tol) or tol <= 0.0:
            return weld_vertices(positions, "exact")
        uf = UnionFind(n)
        grid = defaultdict(list)
        tol2 = tol * tol
        for i, p in enumerate(positions):
            cx = math.floor(p[0] / tol)
            cy = math.floor(p[1] / tol)
            cz = math.floor(p[2] / tol)
            # Compare against vertices already hashed (j < i) in the 27 cells.
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    for dz in (-1, 0, 1):
                        for j in grid.get((cx + dx, cy + dy, cz + dz), ()):
                            q = positions[j]
                            ddx = p[0] - q[0]
                            ddy = p[1] - q[1]
                            ddz = p[2] - q[2]
                            if ddx * ddx + ddy * ddy + ddz * ddz <= tol2:
                                uf.union(i, j)
            grid[(cx, cy, cz)].append(i)
        root_to_new = {}
        remap = [0] * n
        welded = []
        for i, p in enumerate(positions):
            root = uf.find(i)
            idx = root_to_new.get(root)
            if idx is None:
                idx = len(welded)
                root_to_new[root] = idx
                welded.append(p)
            remap[i] = idx
        return remap, welded, tol
    raise QuadRegularityError("unknown weld mode: %s" % mode)


def remap_faces(faces, remap):
    """Split welded faces into valid quads and barrier polygons.

    Returns (quads, nonquad_polygons, dropped_degenerate, non_quad_input).
    Faces that are not 4-gons are non_quad_input even when kept as barriers;
    collapsed quads are in dropped_degenerate.
    """
    quads = []
    barriers = []
    dropped = 0
    non_quad_input = 0
    for face in faces:
        mapped = [remap[i] for i in face]
        if len(mapped) != 4:
            non_quad_input += 1
            # Keep the polygon as a barrier only if it still has >= 3 distinct
            # vertices; consecutive duplicates make it degenerate.
            if len(mapped) >= 3 and len(set(mapped)) >= 3:
                barriers.append(tuple(mapped))
            else:
                dropped += 1
            continue
        # A valid quad has four distinct vertices and no zero-length edge.
        ok = len(set(mapped)) == 4 and all(mapped[k] != mapped[(k + 1) % 4] for k in range(4))
        if not ok:
            dropped += 1
            continue
        quads.append(tuple(mapped))
    return quads, barriers, dropped, non_quad_input


# ------------------------------------------------------------------- geometry

def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def cross(a, b):
    return (
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    )


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def norm(a):
    return math.sqrt(dot(a, a))


def normalize(a):
    length = norm(a)
    if not math.isfinite(length) or length <= 1e-300:
        return None
    return (a[0] / length, a[1] / length, a[2] / length)


def quad_geometry(pos, quad):
    """Return (area, unit_normal_or_None).  Area = two triangle areas."""
    p0, p1, p2, p3 = (pos[i] for i in quad)
    c1 = cross(sub(p1, p0), sub(p2, p0))
    c2 = cross(sub(p2, p0), sub(p3, p0))
    area = 0.5 * (norm(c1) + norm(c2))
    # Vector area: robust for a planar quad and the best available normal for a
    # slightly warped quad.
    nvec = (
        c1[0] + c2[0],
        c1[1] + c2[1],
        c1[2] + c2[2],
    )
    return area, normalize(nvec)


def edge_key(a, b):
    return (a, b) if a < b else (b, a)


def clamp(value, lo, hi):
    if value < lo:
        return lo
    if value > hi:
        return hi
    return value


def quantile(sorted_values, q):
    """Type-7 quantile over an already sorted non-empty list."""
    n = len(sorted_values)
    if n == 1:
        return float(sorted_values[0])
    h = (n - 1) * q
    lo = int(math.floor(h))
    hi = int(math.ceil(h))
    if lo == hi:
        return float(sorted_values[lo])
    frac = h - lo
    return float(sorted_values[lo] * (1.0 - frac) + sorted_values[hi] * frac)


def angle_deg_from_dot(value):
    return math.degrees(math.acos(clamp(value, -1.0, 1.0)))


# -------------------------------------------------------------------- metrics


def analyse(positions, faces, weld="exact", crease_deg=35.0):
    remap, welded_pos, tol = weld_vertices(positions, weld)
    quads, barriers, dropped, non_quad_input = remap_faces(faces, remap)
    F = len(quads)
    if F == 0:
        raise QuadRegularityError(
            "no quad faces after welding (non-quad input faces: %d, dropped: %d)"
            % (non_quad_input, dropped)
        )

    # ---- edge incidence (quads + barrier polygons) ------------------------
    # edge -> [(kind, face_id, local_edge_index)] ; kind True for quad.
    edge_inc = defaultdict(list)
    for fi, quad in enumerate(quads):
        for k in range(4):
            key = edge_key(quad[k], quad[(k + 1) % 4])
            edge_inc[key].append((True, fi, k))
    for bi, poly in enumerate(barriers):
        m = len(poly)
        for k in range(m):
            key = edge_key(poly[k], poly[(k + 1) % m])
            edge_inc[key].append((False, bi, k))

    boundary_edges = 0
    nonmanifold_edges = 0
    internal_quad_edges = 0
    edge_is_internal_quad = {}
    for key, inc in edge_inc.items():
        n = len(inc)
        if n == 1:
            boundary_edges += 1
        elif n > 2:
            nonmanifold_edges += 1
        if n == 2 and inc[0][0] and inc[1][0]:
            internal_quad_edges += 1
            edge_is_internal_quad[key] = (inc[0][1], inc[1][1])

    # ---- face geometry ----------------------------------------------------
    areas = [0.0] * F
    normals = [None] * F
    zero_area_faces = 0
    for fi, quad in enumerate(quads):
        area, normal = quad_geometry(welded_pos, quad)
        areas[fi] = area
        normals[fi] = normal
        if not (area > 0.0) or not math.isfinite(area):
            zero_area_faces += 1

    def dihedral_deg(face_a, face_b):
        na, nb = normals[face_a], normals[face_b]
        if na is None or nb is None:
            return 180.0
        return angle_deg_from_dot(dot(na, nb))

    # ---- opposite-edge continuation / strips ------------------------------
    # One link per face and per opposite pair: (edge_a, edge_b, face_id).
    links = []
    edge_links = defaultdict(list)
    for fi, quad in enumerate(quads):
        keys = [edge_key(quad[k], quad[(k + 1) % 4]) for k in range(4)]
        for a in (0, 1):
            lid = len(links)
            links.append((keys[a], keys[a + 2], fi))
            edge_links[keys[a]].append(lid)
            edge_links[keys[a + 2]].append(lid)

    num_links = len(links)
    neighbors = [[] for _ in range(num_links)]
    # At an edge with exactly two incident quad faces, the two links continue
    # through each other.  Any other degree (mesh boundary, non-quad barrier,
    # non-manifold edge) terminates the walk.
    for key, lids in edge_links.items():
        if key in edge_is_internal_quad and len(lids) == 2 and lids[0] != lids[1]:
            a, b = lids
            neighbors[a].append(b)
            neighbors[b].append(a)

    visited = [False] * num_links
    closed_strips = []
    open_strips = []
    helix_faces = set()
    helix_strips = 0
    helix_face_occurrences = 0
    self_intersect_closed = 0
    boundary_terminated_strips = 0
    nonquad_terminated_strips = 0
    nonmanifold_terminated_strips = 0
    max_strip_len = 0
    sqrt_f = math.sqrt(F)
    helix_len_threshold = 2.0 * sqrt_f

    # A link endpoint is terminal when edge_links has != 2 links.  Distinguish
    # boundary (1 quad incidence), nonmanifold (>2) and non-quad barriers (the
    # edge's total incidence included a barrier face, giving only 1 quad link).
    def endpoint_termination(edge):
        if edge in edge_is_internal_quad:
            return None
        inc = edge_inc[edge]
        if len(inc) > 2 or len(edge_links[edge]) > 2:
            return "nonmanifold"
        if len(inc) == 1:
            return "boundary"
        # One quad + one non-quad face sharing the edge: the non-quad face is
        # a barrier, so the strip terminates here.
        return "nonquad"

    for start in range(num_links):
        if visited[start]:
            continue
        stack = [start]
        visited[start] = True
        component = []
        while stack:
            lid = stack.pop()
            component.append(lid)
            for nb in neighbors[lid]:
                if not visited[nb]:
                    visited[nb] = True
                    stack.append(nb)
        face_occurrences = [links[lid][2] for lid in component]
        length = len(component)
        max_strip_len = max(max_strip_len, length)
        terminals = []
        for lid in component:
            ea, eb, _ = links[lid]
            for edge in (ea, eb):
                term = endpoint_termination(edge)
                if term is not None:
                    terminals.append(term)
        is_closed = len(terminals) == 0
        face_set = set(face_occurrences)
        self_intersect = len(face_set) < len(face_occurrences)
        if is_closed:
            closed_strips.append(length)
            if self_intersect:
                self_intersect_closed += 1
            is_helix = length > helix_len_threshold or self_intersect
            if is_helix:
                helix_strips += 1
                helix_faces.update(face_set)
                helix_face_occurrences += length
        else:
            open_strips.append(length)
            boundary_terminated_strips += 1
            # Per-strip termination class (a path has two ends); only closed
            # strips enter helix / strip-length metrics.
            if any(t == "nonmanifold" for t in terminals):
                nonmanifold_terminated_strips += 1
            elif any(t == "nonquad" for t in terminals):
                nonquad_terminated_strips += 1

    helix_face_pct = 100.0 * len(helix_faces) / F
    helix_step_pct = 100.0 * helix_face_occurrences / (2.0 * F)
    if closed_strips:
        sorted_lengths = sorted(closed_strips)
        strip_p50 = quantile(sorted_lengths, 0.50) / sqrt_f
        strip_p95 = quantile(sorted_lengths, 0.95) / sqrt_f
        strip_max = max(closed_strips) / sqrt_f
        strip_mean = (sum(closed_strips) / len(closed_strips)) / sqrt_f
    else:
        strip_p50 = strip_p95 = strip_max = strip_mean = None

    # ---- vertex topology / flow turn --------------------------------------
    vertex_quads = defaultdict(list)
    for fi, quad in enumerate(quads):
        for v in quad:
            vertex_quads[v].append(fi)
    vertex_edges = defaultdict(set)
    for key in edge_inc:
        vertex_edges[key[0]].add(key)
        vertex_edges[key[1]].add(key)

    # crease per internal quad edge
    crease_edges = set()
    for key, (fa, fb) in edge_is_internal_quad.items():
        ang = dihedral_deg(fa, fb)
        if ang >= crease_deg:
            crease_edges.add(key)

    flow_values = []
    flow_block_values = []
    regular_internal_vertices = 0
    skipped_normal = 0
    skipped_geometry = 0
    for v, pos_v in enumerate(welded_pos):
        incident_quads = vertex_quads.get(v)
        if not incident_quads or len(incident_quads) != 4:
            continue
        inc_edges = vertex_edges.get(v, ())
        # Internal vertex: every incident edge is shared by exactly two quads
        # (no boundary, non-manifold, or non-quad incidence).
        if any(edge not in edge_is_internal_quad for edge in inc_edges):
            continue
        neigh = set()
        for edge in inc_edges:
            a, b = edge
            neigh.add(b if a == v else a)
        if len(neigh) != 4:
            continue
        regular_internal_vertices += 1
        # Average (area-weighted) normal of the incident quads.
        nsum = (0.0, 0.0, 0.0)
        ok_normal = True
        for fi in incident_quads:
            nf = normals[fi]
            if nf is None:
                ok_normal = False
                break
            w = areas[fi] if areas[fi] > 0.0 else 1.0
            nsum = (nsum[0] + nf[0] * w, nsum[1] + nf[1] * w, nsum[2] + nf[2] * w)
        nrm = normalize(nsum) if ok_normal else None
        if nrm is None:
            skipped_normal += 1
            continue
        # Tangent basis around nrm.
        ref = (1.0, 0.0, 0.0) if abs(nrm[0]) < 0.9 else (0.0, 1.0, 0.0)
        u_axis = cross(nrm, ref)
        u_axis = normalize(u_axis)
        if u_axis is None:
            skipped_geometry += 1
            continue
        w_axis = cross(nrm, u_axis)
        w_axis = normalize(w_axis)
        if w_axis is None:
            skipped_geometry += 1
            continue
        ordered = []
        for nb in neigh:
            d = sub(welded_pos[nb], pos_v)
            unit = normalize(d)
            if unit is None:
                ordered = None
                break
            px = dot(d, u_axis)
            py = dot(d, w_axis)
            ordered.append((math.atan2(py, px), unit))
        if ordered is None:
            skipped_geometry += 1
            continue
        ordered.sort(key=lambda item: item[0])
        e = [item[1] for item in ordered]
        t0 = angle_deg_from_dot(-dot(e[0], e[2]))
        t1 = angle_deg_from_dot(-dot(e[1], e[3]))
        theta = max(t0, t1)
        if not math.isfinite(theta):
            skipped_geometry += 1
            continue
        flow_values.append(theta)
        if not any(edge in crease_edges for edge in inc_edges):
            flow_block_values.append(theta)

    def summary(values):
        if not values:
            return None, None
        vals = sorted(values)
        return quantile(vals, 0.50), quantile(vals, 0.95)

    flow_p50, flow_p95 = summary(flow_values)
    flow_block_p50, flow_block_p95 = summary(flow_block_values)

    # ---- size gradient on internal edges ----------------------------------
    grad_values = []
    grad_all_values = []
    grad_skipped_zero_area = 0
    for key, (fa, fb) in edge_is_internal_quad.items():
        a1, a2 = areas[fa], areas[fb]
        if not (a1 > 0.0 and a2 > 0.0 and math.isfinite(a1) and math.isfinite(a2)):
            grad_skipped_zero_area += 1
            continue
        ratio = a1 / a2 if a1 >= a2 else a2 / a1
        g = ratio - 1.0
        grad_all_values.append(g)
        if key not in crease_edges:
            grad_values.append(g)
    grad_p50, grad_p95 = summary(grad_values)
    grad_all_p50, grad_all_p95 = summary(grad_all_values)

    result = {
        "file": None,
        "weld": weld,
        "weld_tolerance": tol,
        "crease_deg": crease_deg,
        "counts": {
            "input_vertices": len(positions),
            "welded_vertices": len(welded_pos),
            "input_faces": len(faces),
            "quad_faces": F,
            "non_quad_faces": non_quad_input,
            "degenerate_faces_dropped": dropped,
            "barrier_faces": len(barriers),
            "edges": len(edge_inc),
            "boundary_edges": boundary_edges,
            "nonmanifold_edges": nonmanifold_edges,
            "internal_quad_edges": internal_quad_edges,
            "crease_edges": len(crease_edges),
            "zero_area_faces": zero_area_faces,
            "regular_internal_vertices": regular_internal_vertices,
            "skipped_normal_vertices": skipped_normal,
            "skipped_geometry_vertices": skipped_geometry,
            "strips_total": len(closed_strips) + len(open_strips),
            "closed_strips": len(closed_strips),
            "boundary_terminated_strips": boundary_terminated_strips,
            "nonquad_terminated_strips": nonquad_terminated_strips,
            "nonmanifold_terminated_strips": nonmanifold_terminated_strips,
            "helix_strips": helix_strips,
            "self_intersect_closed_strips": self_intersect_closed,
            "max_strip_length": max_strip_len,
            "zero_area_grad_edges_skipped": grad_skipped_zero_area,
            "helix_len_threshold_steps": helix_len_threshold,
            "safety_step_limit": max(64.0, 4.0 * sqrt_f),
        },
        "helix_face_pct": helix_face_pct,
        "strip_len_p95_norm": strip_p95,
        "flow_turn_p95_deg": flow_p95,
        "size_grad_p95": grad_p95,
        "flow_turn_p50_deg": flow_p50,
        "flow_turn_block_p50_deg": flow_block_p50,
        "flow_turn_block_p95_deg": flow_block_p95,
        "strip_len_p50_norm": strip_p50,
        "strip_len_max_norm": strip_max,
        "strip_len_mean_norm": strip_mean,
        "size_grad_p50": grad_p50,
        "size_grad_all_p50": grad_all_p50,
        "size_grad_all_p95": grad_all_p95,
        "helix_step_pct": helix_step_pct,
        "definitions": DEFINITIONS,
    }
    return result


# ------------------------------------------------------------------ reporting

def format_table(result):
    rows = [
        ("file", result.get("file")),
        ("weld", result.get("weld")),
        ("weld_tolerance", result.get("weld_tolerance")),
        ("crease_deg", result.get("crease_deg")),
        ("quad_faces", result["counts"]["quad_faces"]),
        ("boundary_edges", result["counts"]["boundary_edges"]),
        ("nonmanifold_edges", result["counts"]["nonmanifold_edges"]),
        ("closed_strips", result["counts"]["closed_strips"]),
        ("helix_strips", result["counts"]["helix_strips"]),
        ("regular_internal_vertices", result["counts"]["regular_internal_vertices"]),
        ("helix_face_pct", result.get("helix_face_pct")),
        ("strip_len_p95_norm", result.get("strip_len_p95_norm")),
        ("flow_turn_p95_deg", result.get("flow_turn_p95_deg")),
        ("size_grad_p95", result.get("size_grad_p95")),
    ]
    width = max(len(k) for k, _ in rows)
    lines = []
    for key, value in rows:
        if value is None:
            text = "null"
        elif isinstance(value, float):
            text = "%.6g" % value
        else:
            text = str(value)
        lines.append("%-*s  %s" % (width, key, text))
    return "\n".join(lines)


def build_arg_parser():
    parser = argparse.ArgumentParser(
        description="Read-only quad regularity metrics for OBJ quad meshes (#241/#256).",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Metrics: helix_face_pct, strip_len_p95_norm, flow_turn_p95_deg, size_grad_p95.\n"
            "See the module docstring and the JSON 'definitions' object for exact formulas."
        ),
    )
    parser.add_argument("mesh", help="input OBJ quad mesh")
    parser.add_argument("--weld", choices=("none", "exact", "1e-6"), default="exact",
                        help="position welding mode (default: exact)")
    parser.add_argument("--crease-deg", type=float, default=35.0,
                        help="dihedral threshold in degrees for a crease edge (default: 35)")
    parser.add_argument("--format", choices=("json", "table"), default="json",
                        help="stdout format (default: json)")
    parser.add_argument("--json", dest="json_path", default=None,
                        help="write the JSON report to this path as well")
    return parser


def main(argv=None):
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    try:
        if not math.isfinite(args.crease_deg) or args.crease_deg < 0.0 or args.crease_deg > 180.0:
            raise QuadRegularityError("--crease-deg must be in [0, 180]")
        positions, faces = load_obj(args.mesh)
        result = analyse(positions, faces, weld=args.weld, crease_deg=args.crease_deg)
        result["file"] = args.mesh
    except QuadRegularityError as exc:
        print("quad_regularity: %s" % exc, file=sys.stderr)
        return 2
    text = json.dumps(result, ensure_ascii=False, indent=2, sort_keys=False, allow_nan=False)
    if args.json_path:
        try:
            with open(args.json_path, "w", encoding="utf-8") as handle:
                handle.write(text + "\n")
        except OSError as exc:
            print("quad_regularity: cannot write %s: %s" % (args.json_path, exc), file=sys.stderr)
            return 2
    if args.format == "json":
        print(text)
    else:
        print(format_table(result))
    return 0


if __name__ == "__main__":
    sys.exit(main())
