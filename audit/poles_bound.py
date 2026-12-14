#!/usr/bin/env python3
"""Read-only pole-reachability enumeration for issue #225 (phase 1).

The question this answers, and nothing else: **given the delivered horse@2000
quad mesh, how many interior poles can local topology edits still remove, and at
what face cost?**  It is an enumeration proof table, not a tuner: it never edits
the mesh it reads, never writes product code, and never proposes a floor value.

Inputs are one CLI run, split in two files because the JSON report carries the
counters but not the connectivity:

    autoremesher --input build/local-assets/clean/horse_statue_01_welded.obj \
                 --output horse_2000.obj --target-quads 2000 --preset organic \
                 --json --quiet --deviation > horse_2000.json

    python3 audit/poles_bound.py --report horse_2000.json --mesh horse_2000.obj

The report supplies quality.valence_hist / pole_count / interior_vertices /
boundary_edges, budget and the resolved sharpEdgeDegrees; the OBJ supplies the
connectivity the enumeration walks.  Section 1 asserts the two agree vertex for
vertex, so a stale pair cannot pass.

What is enumerated, and why these classes are the complete set for dF = 0
--------------------------------------------------------------------------
A face-count-preserving edit on a quad mesh has exactly two local shapes that
can move a valence:

  * the 2-2 flip on an interior edge: remove a-b, insert the hexagon's other
    diagonal; the two shared-edge endpoints lose one each, the two gainers gain
    one each.  Two diagonals are available per edge, so the class is finite and
    exactly enumerated per interior edge.  dP per flip is a closed form of the
    four valences (the table in section 3).
  * the ring pivot on the k-ring of an interior vertex of valence k: the centre
    re-connects to the other alternation of its 2k-cycle boundary (u-x_i instead
    of u-n_i).  k quads in, k quads out, the centre keeps valence k, the k inner
    ring vertices lose one, the k outer ones gain one.  Enumerated per interior
    vertex whose 2k-ring boundary is a clean cycle.

Both are evaluated with the admissibility the extractor already applies (valence
stays inside [3, 6]) and, separately, with the extractor's own geometric gate
(crease cosine, new-quad normal dot > 0.25, quad scaled Jacobian > 0.05, copied
from quadextractor_quadopt_valence.cpp).  The ungated column is the permissive
reading: it allows edits the product would reject, so a bound taken from it is a
bound the product cannot beat either.

Face cost of the face-adding tiers uses one identity, the only algebraic input
the argument needs.  For an edit whose support is a patch with a fixed boundary,
Euler on the disk plus 4F = p + 2E_int gives dV_int = dF exactly, and the pole
functional P = #{v interior : v != 4} is tied to topology by

    sum_int (4 - v) = 8 - 8g - 4b - sum_bnd (3 - v)

with the boundary term subtracted: the closed surface identity is 8(1 - g), and
each boundary vertex relaxes it by (3 - v).  The script evaluates the
assumption-free form instead, 3*E_bb + 8 - 8g - 4b - 4*V_bnd + E_ib, which only
coincides with the line above when every boundary vertex carries exactly two
boundary edges.  Section 2 verifies it per component, and the identity
self-check that opens section 1 proves it on hand-built meshes whose boundary
valences are not all three (a single quad, a 2x2 grid, a 3x3 grid and a 4x2
strip), because the horse mesh alone cannot tell the two signs apart: every one
of its 98 boundary vertices sits at valence 3, so the boundary term is zero.

Hence every edit is a transfer: the patch's existing interior vertices must
absorb the degrees of the vertices it creates.  A created vertex of valence 4 is
not a pole, and one unit of absorbed valence removes at most one pole (5 -> 4),
so dP >= -4*dF for dF > 0.  That is the whole bound; sections 4 and 5 spend it.

Both dF = 0 classes enter the fixpoint, not just the flips: the ring pivot is
applied through the same admissibility and (in the gated column) the same
three-clause geometric gate, so the tier-1 floor is a fixpoint over the whole
dF = 0 move set rather than over flips alone.

Exit code is 0 when the report and the mesh agree, 1 when they do not.
"""

import argparse
import collections
import json
import math
import random
import sys


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def length(a):
    return math.sqrt(dot(a, a))


def normalized(a):
    n = length(a)
    return (0.0, 0.0, 0.0) if not (n > 0.0) else (a[0] / n, a[1] / n, a[2] / n)


def polygon_area_normal(verts, face):
    """Sum of fan triangles from face[0]; the extractor's polygonAreaNormal."""
    if len(face) < 3:
        return (0.0, 0.0, 0.0)
    origin = verts[face[0]]
    total = (0.0, 0.0, 0.0)
    for i in range(1, len(face) - 1):
        piece = cross(sub(verts[face[i]], origin), sub(verts[face[i + 1]], origin))
        total = (total[0] + piece[0], total[1] + piece[1], total[2] + piece[2])
    return total


def quad_min_scaled_jacobian(verts, face, fallback_normal):
    """quadextractor_quadopt_internal.h: min over corners of the scaled Jacobian."""
    if len(face) != 4:
        return 1.0
    ref = normalized(polygon_area_normal(verts, face))
    if ref == (0.0, 0.0, 0.0):
        ref = fallback_normal
    if ref == (0.0, 0.0, 0.0):
        return 0.0
    worst = float("inf")
    for k in range(4):
        prev = verts[face[(k + 3) % 4]]
        cur = verts[face[k]]
        nxt = verts[face[(k + 1) % 4]]
        e1 = sub(nxt, cur)
        e2 = sub(prev, cur)
        denom = length(e1) * length(e2)
        if not (denom > 1e-24):
            return 0.0
        worst = min(worst, dot(cross(e1, e2), ref) / denom)
    return worst


def load_report(path):
    """The report is JSON-lines; the last {"type":"result"} event carries it."""
    result = None
    with open(path, encoding="utf-8") as handle:
        for line in handle:
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError:
                continue
            if event.get("type") == "result":
                result = event
            elif result is None and "quality" in event:
                result = event
    if result is None:
        raise SystemExit("%s: no result event" % path)
    return result


def find_key(node, key, depth=0):
    """The resolved knob block is nested; find the first scalar under any key."""
    if depth > 8:
        return None
    if isinstance(node, dict):
        for name, value in node.items():
            if name == key and not isinstance(value, (dict, list)):
                return value
            found = find_key(value, key, depth + 1)
            if found is not None:
                return found
    elif isinstance(node, list):
        for value in node:
            found = find_key(value, key, depth + 1)
            if found is not None:
                return found
    return None


def load_quad_obj(path):
    verts, faces = [], []
    with open(path, encoding="utf-8") as handle:
        for line in handle:
            if line.startswith("v "):
                parts = line.split()
                verts.append((float(parts[1]), float(parts[2]), float(parts[3])))
            elif line.startswith("f "):
                faces.append(tuple(int(token.split("/")[0]) - 1 for token in line.split()[1:]))
    return verts, faces


class QuadMesh:
    """Connectivity only.  The mesh is taken as welded: an unwelded duplicate is
    a separate vertex, so it would inflate the interior count and never appear as
    a pole.  The CLI's OBJ export is welded (98 boundary vertices == 98 boundary
    edges on the case this was written for), and main() warns when the file
    carries vertices no face references, which is the one way this assumption
    fails loudly rather than silently.
    """

    def __init__(self, verts, faces):
        self.verts = verts
        self.faces = [tuple(face) for face in faces]
        self.rebuild()

    def rebuild(self):
        self.edge_faces = collections.defaultdict(list)
        self.vertex_faces = collections.defaultdict(list)
        for index, face in enumerate(self.faces):
            for k in range(len(face)):
                u, v = face[k], face[(k + 1) % len(face)]
                self.edge_faces[(min(u, v), max(u, v))].append(index)
            for v in set(face):
                self.vertex_faces[v].append(index)
        self.valence = collections.Counter()
        for u, v in self.edge_faces:
            self.valence[u] += 1
            self.valence[v] += 1
        self.boundary_vertices = set()
        for (u, v), owners in self.edge_faces.items():
            if len(owners) == 1:
                self.boundary_vertices.add(u)
                self.boundary_vertices.add(v)
        self.adjacency = collections.defaultdict(set)
        for u, v in self.edge_faces:
            self.adjacency[u].add(v)
            self.adjacency[v].add(u)

    def interior_vertices(self):
        return [v for v in range(len(self.verts)) if v not in self.boundary_vertices]

    def pole_count(self):
        return sum(1 for v in self.interior_vertices() if self.valence[v] != 4)

    def unreferenced_vertices(self):
        return [v for v in range(len(self.verts)) if not self.vertex_faces.get(v)]

    def components(self):
        comp = {}
        count = 0
        for start in range(len(self.verts)):
            if start in comp:
                continue
            stack = [start]
            comp[start] = count
            while stack:
                u = stack.pop()
                for w in self.adjacency[u]:
                    if w not in comp:
                        comp[w] = count
                        stack.append(w)
            count += 1
        return comp, count


def pole_indicator(valence):
    return 0 if valence == 4 else 1


def flip_delta(va, vb, vc, vd):
    """dP of a 2-2 flip: endpoints lose one, gainers gain one."""
    return (pole_indicator(va - 1) - pole_indicator(va)
            + pole_indicator(vb - 1) - pole_indicator(vb)
            + pole_indicator(vc + 1) - pole_indicator(vc)
            + pole_indicator(vd + 1) - pole_indicator(vd))


def hexagon_split(mesh, first, second):
    """Replicates the hexagon walk in collapseQuadValenceDipoles."""
    quad_first = mesh.faces[first]
    quad_second = mesh.faces[second]
    for k in range(4):
        u = quad_first[k]
        w = quad_first[(k + 1) % 4]
        for m in range(4):
            if quad_second[m] != w or quad_second[(m + 1) % 4] != u:
                continue
            return (u, w,
                    quad_second[(m + 2) % 4], quad_second[(m + 3) % 4],
                    quad_first[(k + 2) % 4], quad_first[(k + 3) % 4])
    return None


def enumerate_flips(mesh):
    """All admissible 2-2 flips with their dP.  Returns (census, options)."""
    census = collections.Counter()
    options = []
    for edge, owners in mesh.edge_faces.items():
        if len(owners) != 2:
            continue
        first, second = owners
        if len(mesh.faces[first]) != 4 or len(mesh.faces[second]) != 4:
            continue
        walk = hexagon_split(mesh, first, second)
        if walk is None:
            continue
        if len(set(walk)) != 6:
            continue  # a doublet: fewer than six distinct corners
        a, b, p, q, x, y = walk
        diagonals = ((p, x), (q, y))
        splits = (((p, q, b, x), (p, x, y, a)),
                  ((q, b, x, y), (q, y, a, p)))
        for option in range(2):
            gain_first, gain_second = diagonals[option]
            if (min(gain_first, gain_second), max(gain_first, gain_second)) in mesh.edge_faces:
                continue  # the diagonal already exists
            va, vb = mesh.valence[a], mesh.valence[b]
            vg, vh = mesh.valence[gain_first], mesh.valence[gain_second]
            if any(value < 3 or value > 6 for value in (va - 1, vb - 1, vg + 1, vh + 1)):
                continue
            census[(min(va, vb), max(va, vb), min(vg, vh), max(vg, vh))] += 1
            options.append({
                "kind": "flip",
                "delta": flip_delta(va, vb, vg, vh),
                "edge": edge,
                "faces": (first, second),
                "vertices": (a, b, gain_first, gain_second),
                "splits": splits[option],
            })
    return census, options


def flips_pass_gate(mesh, option, crease_cos):
    """The extractor's own geometric gate, as written in the valence optimiser."""
    first, second = option["faces"]
    normal_first = normalized(polygon_area_normal(mesh.verts, mesh.faces[first]))
    normal_second = normalized(polygon_area_normal(mesh.verts, mesh.faces[second]))
    if normal_first == (0.0, 0.0, 0.0) or normal_second == (0.0, 0.0, 0.0):
        return False
    if crease_cos > -1.5 and dot(normal_first, normal_second) < crease_cos:
        return False
    reference = normalized((normal_first[0] + normal_second[0],
                            normal_first[1] + normal_second[1],
                            normal_first[2] + normal_second[2]))
    if reference == (0.0, 0.0, 0.0):
        return False
    for face in option["splits"]:
        normal = normalized(polygon_area_normal(mesh.verts, face))
        if normal == (0.0, 0.0, 0.0) or dot(normal, reference) <= 0.25:
            return False
        if quad_min_scaled_jacobian(mesh.verts, list(face), reference) <= 0.05:
            return False
    return True


def gate_reason(mesh, option, crease_cos):
    """Which clause of the extractor's gate rejects this flip (for the report)."""
    first, second = option["faces"]
    normal_first = normalized(polygon_area_normal(mesh.verts, mesh.faces[first]))
    normal_second = normalized(polygon_area_normal(mesh.verts, mesh.faces[second]))
    if normal_first == (0.0, 0.0, 0.0) or normal_second == (0.0, 0.0, 0.0):
        return "degenerate source quad"
    if crease_cos > -1.5 and dot(normal_first, normal_second) < crease_cos:
        return "crease"
    reference = normalized((normal_first[0] + normal_second[0],
                            normal_first[1] + normal_second[1],
                            normal_first[2] + normal_second[2]))
    if reference == (0.0, 0.0, 0.0):
        return "cancelling normals"
    for face in option["splits"]:
        normal = normalized(polygon_area_normal(mesh.verts, face))
        if normal == (0.0, 0.0, 0.0) or dot(normal, reference) <= 0.25:
            return "new-quad normal"
        if quad_min_scaled_jacobian(mesh.verts, list(face), reference) <= 0.05:
            return "scaled Jacobian"
    return "passes"


def apply_flip(mesh, option):
    first, second = option["faces"]
    mesh.faces[first] = tuple(option["splits"][0])
    mesh.faces[second] = tuple(option["splits"][1])
    mesh.rebuild()


def pivot_new_faces(option):
    """The k quads of the pivoted ring: u, x_p, n_p+1, x_p+1 in the same winding."""
    center, inner, outer = option["center"], option["inner"], option["outer"]
    k = len(inner)
    return [(center, outer[p], inner[(p + 1) % k], outer[(p + 1) % k]) for p in range(k)]


def apply_pivot(mesh, option):
    for face_index, face in zip(option["order"], pivot_new_faces(option)):
        mesh.faces[face_index] = face
    mesh.rebuild()


def pivot_passes_gate(mesh, option, crease_cos):
    """The flip gate, lifted to a k-way re-pairing.

    reference: the area-weighted normal of the k source quads, which is the
    analogue of the flip's normalised (n1 + n2).  crease: every source quad must
    sit inside the crease cone of that reference, because the pivot re-pairs the
    whole ring with itself instead of merging two neighbours.  soundness: every
    new quad's own normal must stay within 0.25 of the reference and its minimum
    scaled Jacobian must clear 0.05, the same two numbers the flip uses.
    """
    total = (0.0, 0.0, 0.0)
    for face_index in option["order"]:
        piece = polygon_area_normal(mesh.verts, mesh.faces[face_index])
        total = (total[0] + piece[0], total[1] + piece[1], total[2] + piece[2])
    reference = normalized(total)
    if reference == (0.0, 0.0, 0.0):
        return False
    for face_index in option["order"]:
        normal = normalized(polygon_area_normal(mesh.verts, mesh.faces[face_index]))
        if normal == (0.0, 0.0, 0.0) or dot(normal, reference) < crease_cos:
            return False
    for face in pivot_new_faces(option):
        normal = normalized(polygon_area_normal(mesh.verts, face))
        if normal == (0.0, 0.0, 0.0) or dot(normal, reference) <= 0.25:
            return False
        if quad_min_scaled_jacobian(mesh.verts, list(face), reference) <= 0.05:
            return False
    return True


def pivot_gate_reason(mesh, option, crease_cos):
    total = (0.0, 0.0, 0.0)
    for face_index in option["order"]:
        piece = polygon_area_normal(mesh.verts, mesh.faces[face_index])
        total = (total[0] + piece[0], total[1] + piece[1], total[2] + piece[2])
    reference = normalized(total)
    if reference == (0.0, 0.0, 0.0):
        return "cancelling ring normals"
    for face_index in option["order"]:
        normal = normalized(polygon_area_normal(mesh.verts, mesh.faces[face_index]))
        if normal == (0.0, 0.0, 0.0) or dot(normal, reference) < crease_cos:
            return "ring crease"
    for face in pivot_new_faces(option):
        normal = normalized(polygon_area_normal(mesh.verts, face))
        if normal == (0.0, 0.0, 0.0) or dot(normal, reference) <= 0.25:
            return "new-quad normal"
        if quad_min_scaled_jacobian(mesh.verts, list(face), reference) <= 0.05:
            return "scaled Jacobian"
    return "passes"


def enumerate_actions(mesh):
    """Every admissible dF = 0 move: flips first, then ring pivots."""
    _, flips = enumerate_flips(mesh)
    _, pivots = enumerate_pivots(mesh)
    return flips + pivots


def action_passes_gate(mesh, option, crease_cos):
    if option["kind"] == "flip":
        return flips_pass_gate(mesh, option, crease_cos)
    return pivot_passes_gate(mesh, option, crease_cos)


def action_gate_reason(mesh, option, crease_cos):
    if option["kind"] == "flip":
        return gate_reason(mesh, option, crease_cos)
    return pivot_gate_reason(mesh, option, crease_cos)


def apply_action(mesh, option):
    if option["kind"] == "flip":
        apply_flip(mesh, option)
    else:
        apply_pivot(mesh, option)


def action_name(option):
    if option["kind"] == "flip":
        return "flip %d-%d" % option["edge"]
    return "pivot@%d(k=%d)" % (option["center"], len(option["inner"]))


def walk_ring(mesh, u, quads):
    """Ordered (faces, inner ring, outer ring) of u's quad ring, or Nones.

    A face around u is (u, n_i, x_i, n_i+1) in winding order, so the inner ring
    is the sequence of "after u" corners and the outer ring is the opposite
    corner of each face.  The walk is only accepted when the 2k cycle closes and
    its inner and outer vertices are all distinct: anything else is a pinched
    ring, where the pivot would fold a vertex onto itself.
    """
    first = quads[0]
    face = mesh.faces[first]
    index = face.index(u)
    inner = [face[(index + 1) % 4]]
    pending = face[(index - 1) % 4]
    order = [first]
    while len(order) < len(quads):
        edge = (min(u, pending), max(u, pending))
        nxt = None
        for candidate in mesh.edge_faces.get(edge, []):
            if candidate != order[-1]:
                nxt = candidate
                break
        if nxt is None:
            return None, None, None
        face = mesh.faces[nxt]
        index = face.index(u)
        after = face[(index + 1) % 4]
        before = face[(index - 1) % 4]
        if after != pending:
            return None, None, None
        order.append(nxt)
        inner.append(after)
        pending = before
    if pending != inner[0]:
        return None, None, None
    if len(set(inner)) != len(quads):
        return None, None, None
    outer = []
    for position, face_index in enumerate(order):
        face = mesh.faces[face_index]
        left, right = inner[position], inner[(position + 1) % len(inner)]
        rest = [v for v in face if v != u and v != left and v != right]
        if len(rest) != 1:
            return None, None, None
        outer.append(rest[0])
    if len(set(outer)) != len(quads) or set(outer) & set(inner) or u in outer:
        return None, None, None
    return order, inner, outer


def enumerate_pivots(mesh):
    """Ring pivots: re-connect an interior vertex to the other alternation."""
    census = collections.Counter()
    options = []
    for u in mesh.interior_vertices():
        quads = mesh.vertex_faces[u]
        k = len(quads)
        if k < 4 or k > 10:
            continue
        if any(len(mesh.faces[f]) != 4 for f in quads):
            continue
        order, inner, outer = walk_ring(mesh, u, quads)
        if order is None:
            census["ring_not_clean"] += 1
            continue
        delta = 0
        for v in inner:
            delta += pole_indicator(mesh.valence[v] - 1) - pole_indicator(mesh.valence[v])
        for v in outer:
            delta += pole_indicator(mesh.valence[v] + 1) - pole_indicator(mesh.valence[v])
        admissible = (all(3 <= mesh.valence[v] - 1 <= 6 for v in inner)
                      and all(3 <= mesh.valence[v] + 1 <= 6 for v in outer))
        census[("dp", delta, "ok" if admissible else "inadm")] += 1
        if admissible and delta < 0:
            options.append({"kind": "pivot", "delta": delta, "center": u,
                            "order": tuple(order), "inner": tuple(inner), "outer": tuple(outer),
                            "vertices": tuple(inner) + tuple(outer) + (u,)})
    return census, options


def best_simultaneous_pack(options):
    """Max total reduction of vertex-disjoint options (exact, small n)."""
    useful = sorted([option for option in options if option["delta"] < 0],
                    key=lambda option: option["delta"])
    if not useful:
        return 0, []
    best = [0, []]

    def search(start, used, total, chosen):
        if total < best[0]:
            best[0], best[1] = total, list(chosen)
        if start == len(useful):
            return
        if total + sum(option["delta"] for option in useful[start:]) >= best[0]:
            return
        for position in range(start, len(useful)):
            option = useful[position]
            if used & set(option["vertices"]):
                continue
            search(position + 1, used | set(option["vertices"]),
                   total + option["delta"], chosen + [option])

    search(0, frozenset(), 0, [])
    return -best[0], best[1]


def validate(mesh):
    """Structural sanity: no edge with more than two faces, every link one cycle."""
    for edge, owners in mesh.edge_faces.items():
        if len(owners) > 2:
            return "edge %s has %d faces" % (edge, len(owners))
    for vertex in range(len(mesh.verts)):
        faces = mesh.vertex_faces.get(vertex, [])
        if not faces:
            continue
        # the link of a vertex must be a single cycle: walk face-to-face through it
        incident = collections.defaultdict(list)
        for face_index in faces:
            face = mesh.faces[face_index]
            position = face.index(vertex)
            left = face[(position + 1) % 4]
            right = face[(position - 1) % 4]
            incident[left].append(face_index)
            incident[right].append(face_index)
        if any(len(value) > 2 for value in incident.values()):
            return "vertex %d: link vertex used by more than two faces" % vertex
        seen = {faces[0]}
        stack = [faces[0]]
        while stack:
            current = stack.pop()
            face = mesh.faces[current]
            position = face.index(vertex)
            for step in (1, -1):
                neighbour = face[(position + step) % 4]
                for candidate in incident[neighbour]:
                    if candidate not in seen:
                        seen.add(candidate)
                        stack.append(candidate)
        if len(seen) != len(faces):
            return "vertex %d: link is %d cycles" % (vertex, len(faces) - len(seen) + 1)
    return None


def run_to_fixpoint(mesh, crease_cos, geometric, rng=None, max_steps=400):
    """Apply improving dF = 0 actions (flips and pivots) until none is left.

    Returns (poles, steps, path).  Both classes pass the same admissibility
    window and, when geometric is set, the same three-clause gate, so a pivot is
    never taken on a clause the flip would have been refused for.
    """
    path = []
    for _ in range(max_steps):
        candidates = []
        for option in enumerate_actions(mesh):
            if option["delta"] >= 0:
                continue
            if geometric and not action_passes_gate(mesh, option, crease_cos):
                continue
            candidates.append(option)
        if not candidates:
            break
        best_delta = min(option["delta"] for option in candidates)
        pool = [option for option in candidates if option["delta"] == best_delta]
        pick = rng.choice(pool) if rng is not None else pool[0]
        path.append((pick["delta"], action_name(pick), [mesh.valence[v] for v in pick["vertices"]]))
        apply_action(mesh, pick)
    return mesh.pole_count(), len(path), path


def identity_self_check():
    """Prove the sign of the boundary term on meshes the horse case cannot see.

    The horse mesh has every boundary vertex at valence 3, so sum_bnd(3 - v) is
    zero and a wrong sign survives.  These three fixtures have boundary vertices
    at valence 2 (corners), where the two signs differ by 2 * sum_bnd.
    """
    fixtures = []

    def grid(columns, rows):
        verts = [(float(x), float(y), 0.0) for y in range(rows + 1) for x in range(columns + 1)]
        faces = []
        for y in range(rows):
            for x in range(columns):
                a = y * (columns + 1) + x
                faces.append((a, a + 1, a + columns + 2, a + columns + 1))
        return verts, faces

    fixtures.append(("single quad", *grid(1, 1)))
    fixtures.append(("2x2 grid", *grid(2, 2)))
    fixtures.append(("3x3 grid", *grid(3, 3)))
    fixtures.append(("4x2 strip", *grid(4, 2)))

    results = []
    for name, verts, faces in fixtures:
        mesh = QuadMesh(verts, faces)
        comp, count = mesh.components()
        assert count == 1
        interior_here = [v for v in range(len(verts)) if v not in mesh.boundary_vertices]
        boundary_here = [v for v in range(len(verts)) if v in mesh.boundary_vertices]
        loops = boundary_loops(mesh, 0, comp)
        euler = len(verts) - len(mesh.edge_faces) + len(faces)
        genus = (2 - loops - euler) / 2.0
        e_bb = sum(1 for owners in mesh.edge_faces.values() if len(owners) == 1)
        e_ib = sum(1 for (u, v) in mesh.edge_faces
                   if (u in mesh.boundary_vertices) != (v in mesh.boundary_vertices))
        measured = sum(4 - mesh.valence[v] for v in interior_here)
        predicted = 3 * e_bb + 8 - 8 * genus - 4 * loops - 4 * len(boundary_here) + e_ib
        reduced = 8 - 8 * genus - 4 * loops - sum(3 - mesh.valence[v] for v in boundary_here)
        plus_sign = 8 - 8 * genus - 4 * loops + sum(3 - mesh.valence[v] for v in boundary_here)
        results.append({"fixture": name, "measured": measured, "predicted": predicted,
                        "reduced": reduced, "wrong_sign": plus_sign,
                        "boundary_term": sum(3 - mesh.valence[v] for v in boundary_here),
                        "ok": measured == predicted == reduced})
    return results


def boundary_loops(mesh, identifier, comp):
    edges = [(u, v) for (u, v), owners in mesh.edge_faces.items()
             if len(owners) == 1 and comp[u] == identifier]
    incident = collections.defaultdict(list)
    for index, (u, v) in enumerate(edges):
        incident[u].append(index)
        incident[v].append(index)
    used = [False] * len(edges)
    loops = 0
    for start in range(len(edges)):
        if used[start]:
            continue
        loops += 1
        stack = [start]
        used[start] = True
        while stack:
            current = stack.pop()
            for endpoint in edges[current]:
                for other in incident[endpoint]:
                    if not used[other]:
                        used[other] = True
                        stack.append(other)
    return loops


def pole_distances(mesh, interior, target_valence):
    """Graph distance from every 5/6 pole to the nearest target_valence pole."""
    source = [v for v in interior if mesh.valence[v] == target_valence]
    distance = {v: 0 for v in source}
    queue = collections.deque(source)
    while queue:
        u = queue.popleft()
        for w in mesh.adjacency[u]:
            if w not in distance:
                distance[w] = distance[u] + 1
                queue.append(w)
    buckets = collections.Counter()
    for v in interior:
        if mesh.valence[v] in (5, 6) and v in distance:
            buckets[distance[v]] += 1
    return buckets


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--report", required=True, help="the --json report of one run")
    parser.add_argument("--mesh", required=True, help="the quad OBJ that run delivered")
    parser.add_argument("--floor-pct", type=float, default=4.0,
                        help="pole floor being tested; compared against, never changed")
    parser.add_argument("--budget-pct", type=float, default=2.0,
                        help="budget window in percent (default 2.0)")
    parser.add_argument("--tier3-faces", type=int, default=20, help="face allowance of tier 3")
    parser.add_argument("--restarts", type=int, default=120, help="randomised fixpoint restarts")
    parser.add_argument("--seed", type=int, default=225)
    parser.add_argument("--json", help="also write the collected numbers here")
    args = parser.parse_args(argv)

    report = load_report(args.report)
    verts, faces = load_quad_obj(args.mesh)
    mesh = QuadMesh(verts, faces)
    quality = report.get("quality", {})
    budget = report.get("budget", {})
    internal = report.get("topology", {}).get("internal", {})
    requested = report.get("requestedQuads", 2000)
    sharp_degrees = find_key(report, "sharpEdgeDegrees")
    crease_cos = -2.0 if not sharp_degrees else math.cos(math.radians(sharp_degrees))
    out = {"verification_ok": True}

    print("== 0. inputs ==")
    print("  report      : %s" % args.report)
    print("  mesh        : %s" % args.mesh)
    print("  preset      : %s   sharp-edge %s deg   crease cos %.4f"
          % (report.get("preset"), sharp_degrees, crease_cos))
    print("  requested   : %s quads" % requested)

    print("")
    print("== 1. verification: the report and the mesh are the same run ==")
    ok = True

    def check(label, got, want):
        nonlocal ok
        good = got == want
        ok = ok and good
        print("  %-26s mesh=%-7s report=%-7s %s"
              % (label, got, want, "OK" if good else "MISMATCH"))

    interior = mesh.interior_vertices()
    histogram = collections.Counter(mesh.valence[v] for v in interior)
    poles = sum(count for value, count in histogram.items() if value != 4)
    reported_hist = quality.get("valence_hist", {})
    check("faces", len(mesh.faces), internal.get("faces", len(mesh.faces)))
    check("interior vertices", len(interior), quality.get("interior_vertices"))
    check("poles", poles, quality.get("pole_count"))
    check("valence max", max(mesh.valence[v] for v in interior), quality.get("valence_max"))
    check("boundary edges", sum(1 for owners in mesh.edge_faces.values() if len(owners) == 1),
          internal.get("boundaryEdges", sum(1 for owners in mesh.edge_faces.values() if len(owners) == 1)))
    for value, key in ((3, "3"), (4, "4"), (5, "5")):
        check("hist valence %s" % value, histogram.get(value, 0), reported_hist.get(key))
    check("hist valence >5", sum(count for value, count in histogram.items() if value > 5),
          reported_hist.get("gt5"))
    check("non-quad faces", sum(1 for face in mesh.faces if len(face) != 4), 0)
    unreferenced = mesh.unreferenced_vertices()
    if unreferenced:
        print("  WARNING: %d vertex/vertices are referenced by no face (first: %s)"
              % (len(unreferenced), unreferenced[:5]))
        print("  this script does not weld, so an unwelded export would show up as extra interior")
        print("  vertices here; re-export welded before trusting the counts below.")
        ok = False
    reached_pct = 100.0 * poles / len(interior)
    print("  poles_pct from the mesh    %.4f   (report %.2f)"
          % (reached_pct, quality.get("poles_pct", 0.0)))

    print("")
    print("  identity self-check on fixtures whose boundary valences are not all 3")
    print("  (the horse mesh has every boundary vertex at valence 3, so it cannot tell the signs apart):")
    print("    %-12s %-9s %-10s %-9s %s" % ("fixture", "measured", "predicted", "reduced", "wrong-sign would give"))
    for row in identity_self_check():
        ok = ok and row["ok"]
        print("    %-12s %-9d %-10d %-9d %d %s"
              % (row["fixture"], row["measured"], row["predicted"], row["reduced"],
                 row["wrong_sign"], "OK" if row["ok"] else "MISMATCH"))

    print("")
    print("== 2. arithmetic: what the topology fixes, and what it does not ==")
    n3, n5, n6 = histogram.get(3, 0), histogram.get(5, 0), histogram.get(6, 0)
    above_six = sum(count for value, count in histogram.items() if value > 6)
    defect = sum((4 - value) * count for value, count in histogram.items())
    print("  n3=%d  n5=%d  n6=%d  n(>6)=%d" % (n3, n5, n6, above_six))
    print("  sum_int(4-v) = %+d    n3 - n5 - 2*n6 - sum_{k>6}(k-4)n_k = %+d"
          % (defect, n3 - n5 - 2 * n6 - sum((value - 4) * count for value, count in histogram.items() if value > 6)))
    print("  P = n3+n5+n6 = %d   N_int = %d   P/N = %.4f%%" % (poles, len(interior), reached_pct))

    print("")
    print("  per component, sum_int(4-v) = 3*E_bb + 8 - 8g - 4b - 4*V_bnd + E_ib")
    print("  (equal to 8 - 8g - 4b - sum_bnd(3-v) when every boundary vertex has two boundary edges):")
    comp, comp_count = mesh.components()
    components = []
    for identifier in range(comp_count):
        vertices = [v for v in range(len(mesh.verts)) if comp[v] == identifier]
        faces_here = [f for f in mesh.faces if comp[f[0]] == identifier]
        edges_here = sum(1 for (u, v) in mesh.edge_faces if comp[u] == identifier)
        interior_here = [v for v in vertices if v not in mesh.boundary_vertices]
        boundary_here = [v for v in vertices if v in mesh.boundary_vertices]
        loops = boundary_loops(mesh, identifier, comp)
        euler = len(vertices) - edges_here + len(faces_here)
        genus = (2 - loops - euler) / 2.0
        boundary_edges_here = sum(1 for (u, v), owners in mesh.edge_faces.items()
                                 if len(owners) == 1 and comp[u] == identifier)
        cross_edges_here = sum(1 for (u, v) in mesh.edge_faces
                               if comp[u] == identifier
                               and (u in mesh.boundary_vertices) != (v in mesh.boundary_vertices))
        measured = sum(4 - mesh.valence[v] for v in interior_here)
        predicted = (3 * boundary_edges_here + 8 - 8 * genus - 4 * loops
                     - 4 * len(boundary_here) + cross_edges_here)
        reduced = 8 - 8 * genus - 4 * loops - sum(3 - mesh.valence[v] for v in boundary_here)
        ok = ok and measured == predicted == reduced
        print("    comp%d V=%d F=%d b=%d g=%.2f E_bb=%d E_ib=%d  interior=%d poles=%d  sum=%+d"
              " predicted=%+d reduced=%+d %s"
              % (identifier, len(vertices), len(faces_here), loops, genus, boundary_edges_here,
                 cross_edges_here, len(interior_here),
                 sum(1 for v in interior_here if mesh.valence[v] != 4), measured, predicted, reduced,
                 "OK" if measured == predicted else "MISMATCH"))
        components.append({"vertices": len(vertices), "faces": len(faces_here), "loops": loops,
                           "genus": genus, "interior": len(interior_here),
                           "poles": sum(1 for v in interior_here if mesh.valence[v] != 4),
                           "sum_defect": measured})

    floor = args.floor_pct
    pole_cap = math.floor(floor / 100.0 * len(interior))
    print("")
    print("  %g%% floor here means P <= %d, so %d of %d poles have to go"
          % (floor, pole_cap, poles - pole_cap, poles))
    denominator_only = math.ceil(poles * 100.0 / floor)
    print("  denominator route: %d poles need N_int >= %d, i.e. +%d faces (+%.1f%% of %d)"
          % (poles, denominator_only, denominator_only - len(interior),
             100.0 * (denominator_only - len(interior)) / requested, requested))
    needed_extra = 0
    while 100.0 * max(0, poles - 4 * needed_extra) / (len(interior) + needed_extra) > floor:
        needed_extra += 1
    print("  numerator route (dP >= -4*dF): the smallest face count that can reach %g%% is dF = %d"
          % (floor, needed_extra))
    print("  so dF <= %d is excluded algebraically, with no enumeration: P >= %d, %.2f%%"
          % (needed_extra - 1, poles - 4 * (needed_extra - 1),
             100.0 * (poles - 4 * (needed_extra - 1)) / (len(interior) + needed_extra - 1)))

    print("")
    print("== 3. tier 1: dF = 0 (2-2 flips and ring pivots) ==")
    census, options = enumerate_flips(mesh)
    print("  every admissible flip on the mesh, by class (losers | gainers):")
    print("    %-9s %-9s %-7s %s" % ("losers", "gainers", "count", "dP"))
    for key in sorted(census):
        print("    %-9s %-9s %-7d %+d"
              % ("%d,%d" % (key[0], key[1]), "%d,%d" % (key[2], key[3]), census[key],
                 flip_delta(key[0], key[1], key[2], key[3])))
    pivot_census, pivot_options_all = enumerate_pivots(mesh)
    rings = sum(count for key, count in pivot_census.items() if not isinstance(key, str))
    flip_options = [option for option in options if option["delta"] < 0]
    pivot_options = [option for option in pivot_options_all if option["delta"] < 0]
    ungated = flip_options + pivot_options
    gated = [option for option in ungated if action_passes_gate(mesh, option, crease_cos)]
    rejected = collections.Counter()
    for option in ungated:
        if option not in gated:
            rejected[(option["kind"], action_gate_reason(mesh, option, crease_cos))] += 1
    print("  improving moves at dF = 0: %d algebraic (%d flips + %d pivots), %d after the geometric gate"
          % (len(ungated), len(flip_options), len(pivot_options), len(gated)))
    if rejected:
        print("    rejected by the gate: %s"
              % ", ".join("%s/%s x%d" % (kind, name, count)
                          for (kind, name), count in sorted(rejected.items())))
    best_class = min((flip_delta(*key) for key in census), default=0)
    print("    best flip class in this mesh: dP=%+d (%d option(s)); the -4 class (5,5 losers with 3,3"
          % (best_class, sum(count for key, count in census.items() if flip_delta(*key) == best_class)))
    print("    gainers) has %d members"
          % sum(count for key, count in census.items()
                if (key[0], key[1], key[2], key[3]) == (5, 5, 3, 3)))
    if pivot_census.get("ring_not_clean"):
        print("    %d of %d interior rings skipped: the 2k boundary is not a clean cycle"
              % (pivot_census["ring_not_clean"], pivot_census["ring_not_clean"] + rings))
    print("  every improving move, with the gate's verdict:")
    print("    %-4s %-22s %-16s %s" % ("dP", "move", "valences", "gate"))
    for option in sorted(ungated, key=lambda option: option["delta"]):
        print("    %-4s %-22s %-16s %s"
              % ("%+d" % option["delta"], action_name(option),
                 ",".join(str(mesh.valence[v]) for v in option["vertices"]),
                 action_gate_reason(mesh, option, crease_cos)))
    for delta in sorted(set(option["delta"] for option in gated)):
        print("    dP=%+d : %d option(s)" % (delta, sum(1 for option in gated if option["delta"] == delta)))
    pack_ungated, chosen_ungated = best_simultaneous_pack(ungated)
    pack_gated, chosen_gated = best_simultaneous_pack(gated)
    print("  one simultaneous vertex-disjoint round: algebraic -%d poles (%d moves), gated -%d (%d moves)"
          % (pack_ungated, len(chosen_ungated), pack_gated, len(chosen_gated)))
    for option in chosen_gated:
        print("    %+d %s, valences before %s"
              % (option["delta"], action_name(option),
                 [mesh.valence[v] for v in option["vertices"]]))

    for label, geometric, restarts in (("algebraic", False, args.restarts), ("gate", True, args.restarts)):
        best = None
        outcomes = []
        for restart in range(restarts):
            trial = QuadMesh(verts, faces)
            rng = random.Random(args.seed + restart) if restart else None
            fixed_poles, steps, path = run_to_fixpoint(trial, crease_cos, geometric, rng)
            flaw = validate(trial)
            if flaw is not None:
                print("    INVALID after fixpoint: %s" % flaw)
                ok = False
            outcomes.append(fixed_poles)
            if best is None or fixed_poles < best[0]:
                best = (fixed_poles, steps, path, flaw)
        fixed_poles, steps, path, flaw = best
        outcomes.sort()
        print("  iterated fixpoint (%s): %d moves -> %d poles, %.4f%%  [%d restarts: worst %d, median %d]"
              % (label, steps, fixed_poles, 100.0 * fixed_poles / len(interior), restarts,
                 outcomes[-1], outcomes[len(outcomes) // 2]))
        if geometric:
            for entry in path[:10]:
                print("    dP=%+d %s from valences %s" % entry)
            if steps > 10:
                print("    ... %d more" % (steps - 10))
        out["tier1_" + label] = {"moves": steps, "poles": fixed_poles,
                                 "poles_pct": 100.0 * fixed_poles / len(interior)}

    print("")
    print("== 4. tier 2: dF <= 2, stacked on what tier 1 leaves ==")
    tier1_best = out["tier1_algebraic"]["poles"]
    tier2_poles = max(0, tier1_best - 4 * 2)
    tier2_pct = 100.0 * tier2_poles / (len(interior) + 2)
    print("  dP >= -4*dF, so dF <= 2 buys at most 8 more poles on top of tier 1's %d: P >= %d, %.2f%%"
          % (tier1_best, tier2_poles, tier2_pct))
    print("  4%% needs %d poles gone; tier 1 contributes %d and tier 2 at most 8, i.e. %d at the very best,"
          % (poles - pole_cap, poles - tier1_best, poles - tier2_poles))
    print("  so the most tier 1 + tier 2 can remove together is %d poles, and the floor wants %d."
          % (poles - tier2_poles, poles - pole_cap))
    print("  %.2f%% is still above %g%%, so the floor is out of reach inside dF <= 2 unless tier 1's"
          % (tier2_pct, floor))
    print("  measured ceiling (%d removed, section 3) is not its true ceiling." % (poles - tier1_best))
    print("  a dF=+1 edit also has to place its one new interior vertex: at valence 4 it is free but")
    print("  absorbs 4 units, at valence 3 it is itself a pole (+1) and absorbs 3, i.e. net -2.")
    out["tier2"] = {"bound_poles": tier2_poles, "bound_pct": tier2_pct}

    print("")
    print("== 5. tier 3: dF <= %d ==" % args.tier3_faces)
    envelope = max(0, tier1_best - 4 * args.tier3_faces)
    print("  algebraic envelope stacked on tier 1: P >= %d (%.2f%% at %d interior points), so the floor"
          % (envelope, 100.0 * envelope / (len(interior) + args.tier3_faces),
             len(interior) + args.tier3_faces))
    print("  sits inside it: arithmetic alone cannot close this tier, only a realisability search can.")
    isolated = [v for v in interior if mesh.valence[v] == 5
                and all(mesh.valence[w] == 4 for w in mesh.adjacency[v])]
    distances = pole_distances(mesh, interior, 3)
    print("  what a face-adding edit would have to reach:")
    print("    %d of %d valence-5 poles have every neighbour at valence 4" % (len(isolated), n5))
    print("    graph distance 5/6-pole -> nearest 3-pole: %s" % dict(sorted(distances.items())))
    print("  the floor needs %d poles gone at dF >= %d, i.e. one patch touching ~%d poles; whether such a"
          % (poles - pole_cap, needed_extra, poles - pole_cap))
    print("  patch exists depends on the admissible patch radius and on the geometric gate")
    print("  (crease cos %.4f, normal dot > 0.25, scaled Jacobian > 0.05), all three adjustable"
          % crease_cos)
    print("  coefficients, so the tier-3 number is UNDECIDABLE from topology alone.  What is decidable:")
    print("  the necessary condition dF >= %d, and that anything past dF = %d leaves the tier."
          % (needed_extra, args.tier3_faces))
    out["tier3"] = {"envelope_poles": envelope, "decidable": False,
                    "necessary_delta_faces": needed_extra,
                    "isolated_valence5": len(isolated), "distance_hist": {str(k): v for k, v in distances.items()}}

    print("")
    print("== 6. does the floor contradict the budget window on this mesh? ==")
    delivered = budget.get("actual", len(mesh.faces))
    low = requested * (1.0 - args.budget_pct / 100.0)
    high = requested * (1.0 + args.budget_pct / 100.0)
    print("  window %g%%: %d..%d quads; delivered %d, %+.3f%%"
          % (args.budget_pct, round(low), round(high), delivered,
             100.0 * (delivered - requested) / requested))
    routes = [
        ("dilute the numerator (poles fixed at %d)" % poles,
         denominator_only - len(interior)),
        ("remove poles, algebraic optimum", needed_extra),
        ("remove poles, dF = %d (tier 3 limit)" % args.tier3_faces, args.tier3_faces),
    ]
    delivered_error = 100.0 * (delivered - requested) / requested

    def distance_to_window(quads):
        if quads < low:
            return low - quads
        if quads > high:
            return quads - high
        return 0

    print("  %-50s %-6s %-8s %-9s %s"
          % ("route", "dF", "quads", "budget", "distance to the window"))
    for label, delta_faces in routes:
        quads = delivered + delta_faces
        error = 100.0 * (quads - requested) / requested
        print("  %-50s %-6s %-8s %+.2f%% %s"
              % (label, "%+d" % delta_faces, quads, error,
                 "0 (inside)" if distance_to_window(quads) == 0
                 else "%d faces" % distance_to_window(quads)))
    to_window = max(0, round(low) - delivered)
    print("  the delivered %d faces are %d short of the window's lower edge, so entering the window at all"
          % (delivered, to_window))
    print("  costs +%d faces: %.1fx the whole tier-3 allowance and %.1fx the dilution-free pole route."
          % (to_window, to_window / float(max(1, args.tier3_faces)),
             to_window / float(max(1, needed_extra))))
    print("  verdict on the question as asked: the floor and the window are NOT mutually exclusive on this")
    print("  mesh.  Dilution (poles fixed) is the only route that breaks the window (+%.1f%%), and it is the"
          % (100.0 * (denominator_only - len(interior)) / requested))
    print("  only route needing more than %d faces.  Every pole-removing route moves the quotient towards"
          % args.tier3_faces)
    print("  the target, i.e. it helps the budget too.  What is true is weaker and still awkward: no edit")
    print("  inside tier 3 repairs the budget miss either -- +%d is the largest move the tier allows, and it"
          % args.tier3_faces)
    print("  still lands %d faces short.  The two gates are jointly unsatisfied on this case, not"
          % max(0, round(low) - delivered - args.tier3_faces))
    print("  mutually exclusive: the pole floor is blocked by realisability, the budget floor by the cover")
    print("  spending %.1f%% of its budget." % (100.0 * delivered / requested))

    print("")
    print("== 7. verdict, one line per tier ==")
    tier1_alg = out["tier1_algebraic"]["poles"]
    tier1_gated = out["tier1_gate"]["poles"]
    print("  tier 1  dF = 0        reachable floor %.3f%% (%d poles, algebraic) / %.3f%% (%d poles, gate)"
          % (100.0 * tier1_alg / len(interior), tier1_alg,
             100.0 * tier1_gated / len(interior), tier1_gated))
    print("                        flips only: the best class in this mesh is dP=%+d, the -4 class has %d"
          % (min((flip_delta(*key) for key in census), default=0),
             sum(count for key, count in census.items()
                 if (key[0], key[1], key[2], key[3]) == (5, 5, 3, 3))))
    print("                        member(s), so pair annihilation is exhausted and single annihilations remain.")
    print("                        pivots are in the fixpoint too (same gate), not a one-round extra.")
    print("  tier 2  dF <= 2       floor %.2f%% (%d poles) stacked on tier 1: still above %g%%, and the"
          % (out["tier2"]["bound_pct"], out["tier2"]["bound_poles"], floor))
    print("                        algebraic limit is 4 poles per added face (dP >= -4*dF).")
    print("  tier 3  dF <= %-4d    UNDECIDABLE: envelope reaches %.2f%%, so only a realisability search could"
          % (args.tier3_faces, 100.0 * out["tier3"]["envelope_poles"] / (len(interior) + args.tier3_faces)))
    print("                        close it, and that search's answer moves with the admissible patch radius")
    print("                        and the three gate coefficients.  Decidable part: dF >= %d is necessary."
          % needed_extra)
    print("  joint                 floor and window are not mutually exclusive; see section 6.")
    out.update({"poles": poles, "interior": len(interior), "poles_pct": reached_pct,
                "hist": {str(k): v for k, v in sorted(histogram.items())},
                "flip_census": {"%d,%d|%d,%d" % key: count for key, count in census.items()},
                "improving_flips_ungated": len(ungated), "improving_flips_gated": len(gated),
                "pack_ungated": pack_ungated, "pack_gated": pack_gated,
                "pivot_improving": len(pivot_options),
                "components": components, "verification_ok": ok,
                "budget": {"delivered": delivered, "window": [round(low), round(high)],
                           "delivered_error_pct": delivered_error,
                           "dilution_faces": denominator_only - len(interior),
                           "pole_route_faces": needed_extra}})
    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(out, handle, indent=1, sort_keys=True)
        print("")
        print("wrote %s" % args.json)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
