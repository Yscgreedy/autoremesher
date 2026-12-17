"""Source-relative boundary correspondence and displacement for nominated asset cases."""

from __future__ import annotations

import math

import boundary_fidelity as bf


# Initial acceptance budget for the nominated public fixtures, in source bbox units.
P95_BUDGET = 0.0025
MAX_BUDGET = 0.005
ASSOCIATION_RADIUS = 0.05
PAIR_SUPPORT = 0.18
UNIQUE_SUPPORT = 0.8
CHANGE_SUPPORT = 0.65
SAMPLES_PER_EDGE = 4
MAX_SAMPLES = 80000
COLLINEAR_ROUNDOFF = 8 * math.ulp(1.0)


def _bbox(points):
    return tuple(min(p[k] for p in points) for k in range(3)), tuple(max(p[k] for p in points) for k in range(3))


def _face_spans_surface(vertices, face):
    # Test the span, not the signed area: a winding problem is not collinearity.
    origin = vertices[face[0]]
    edges = [bf.subtract(vertices[index], origin) for index in face[1:]]
    if not edges:
        return False
    longest = max(edges, key=lambda edge: max(map(abs, edge)))
    scale = max(map(abs, longest))
    if not math.isfinite(scale) or scale == 0.0:
        return False
    ax, ay, az = (v / scale for v in longest)
    for edge in edges:
        bx, by, bz = (v / scale for v in edge)
        if max(abs(ay * bz - az * by), abs(az * bx - ax * bz), abs(ax * by - ay * bx)) > COLLINEAR_ROUNDOFF:
            return True
    return False


def _surface_vertices(state):
    vertices, faces = state["vertices"], state["faces"]
    referenced = {index for face in faces for index in face}
    return [vertices[index] for index in referenced]


def _box_distance(point, lower, upper):
    return sum(max(a - x, x - b, 0.0) ** 2 for x, a, b in zip(point, lower, upper))


class _BorderTree:
    """Exact nearest segment search, optionally excluding all edges of one rim."""

    def __init__(self, segments):
        points = [p for first, last, _ in segments for p in (first, last)]
        self.lower, self.upper = _bbox(points)
        owners = {owner for _, _, owner in segments}
        self.only_rim = next(iter(owners)) if len(owners) == 1 else None
        self.children = ()
        self.segments = segments
        if len(segments) > 8:
            axis = max(range(3), key=lambda k: self.upper[k] - self.lower[k])
            ordered = sorted(segments, key=lambda s: s[0][axis] + s[1][axis])
            middle = len(ordered) // 2
            self.children = (_BorderTree(ordered[:middle]), _BorderTree(ordered[middle:]))
            self.segments = ()

    def nearest(self, point, cutoff=math.inf, exclude=None):
        """Return (distance squared, rim) or (cutoff squared, None)."""
        best = cutoff * cutoff
        rim = None

        def query(node, d_box):
            nonlocal best, rim
            if d_box > best or (exclude is not None and node.only_rim == exclude):
                return
            if node.children:
                order = sorted((_box_distance(point, n.lower, n.upper), i, n)
                               for i, n in enumerate(node.children))
                for d, _, child in order:
                    query(child, d)
                return
            for first, last, owner in node.segments:
                if owner == exclude:
                    continue
                d, _ = bf.point_segment(point, first, last)
                d *= d
                if d < best or (d == best and (rim is None or owner < rim)):
                    best, rim = d, owner

        query(self, _box_distance(point, self.lower, self.upper))
        return best, rim


def _segments(state):
    vertices = state["vertices"]
    return [[(vertices[a], vertices[b], i) for a, b in zip(loop, loop[1:] + loop[:1])]
            for i, loop in enumerate(state["loops"])]


def _probes(segments):
    for a, b, _ in segments:
        length = math.dist(a, b)
        for i in range(SAMPLES_PER_EDGE):
            t = (i + 0.5) / SAMPLES_PER_EDGE
            yield tuple(x + (y - x) * t for x, y in zip(a, b)), length / SAMPLES_PER_EDGE


def _claims(groups, other_tree, radius, proof_radius, epsilon):
    claims = []
    for segments in groups:
        weights = {}
        close_weights = {}
        unclear = far = length = 0.0
        for point, weight in _probes(segments):
            length += weight
            d, owner = other_tree.nearest(point, radius) if other_tree else (math.inf, None)
            if owner is None:
                far += weight
                continue
            distance = math.sqrt(d)
            cap = min(radius, distance + max(epsilon, 0.10 * distance))
            _, rival = other_tree.nearest(point, cap, exclude=owner)
            if rival is not None:
                unclear += weight
            else:
                weights[owner] = weights.get(owner, 0.0) + weight
                if distance <= proof_radius:
                    close_weights[owner] = close_weights.get(owner, 0.0) + weight
        claims.append({
            "length": length,
            "fractions": {owner: weight / length for owner, weight in weights.items()},
            "close_fractions": {owner: weight / length for owner, weight in close_weights.items()},
            "ambiguous_fraction": unclear / length,
            "unassociated_fraction": far / length,
        })
    return claims


def _distance_row(segments, box, scale):
    distances = []
    max_sample = 0.0
    covered = total = 0.0
    for p, w in _probes(segments):
        d, _ = box.nearest(p)
        relative = math.sqrt(d) / scale
        distances.append((relative, w))
        total += w
        if relative <= P95_BUDGET:
            covered += w
        max_sample = max(max_sample, relative)
    for a, _, _ in segments:
        d, _ = box.nearest(a)
        max_sample = max(max_sample, math.sqrt(d) / scale)
    acc = 0.0
    p95 = distances[-1][0]
    for d, w in sorted(distances):
        acc += w
        if acc >= 0.95 * total:
            p95 = d
            break
    return {
        "p95_pct_input_diag": 100 * p95,
        "sampled_max_pct_input_diag": 100 * max_sample,
        "length_within_p95_budget_pct": 100 * covered / total,
        "meets_budget": p95 <= P95_BUDGET and max_sample <= MAX_BUDGET,
    }


def _valid_rims(stats, groups):
    expected = sum(len(segments) for segments in groups)
    lengths = [math.dist(a, b) for segments in groups for a, b, _ in segments]
    return (math.isfinite(sum(lengths))
            and expected == stats["boundary_edges"]
            and not stats["non_degree2_boundary_vertices"]
            and all(math.isfinite(edge) and edge > 0.0 for edge in lengths))


def _partition(source, target):
    pairings = {i: [] for i in range(len(source))}
    reverse = {j: [] for j in range(len(target))}
    for i, a in enumerate(source):
        for j, a_fraction in a["fractions"].items():
            b_fraction = target[j]["fractions"].get(i, 0.0)
            if min(a_fraction, b_fraction) >= PAIR_SUPPORT:
                pairings[i].append(j)
                reverse[j].append(i)
    matched = {}
    for i, outputs in pairings.items():
        if len(outputs) == 1:
            j = outputs[0]
            if (len(reverse[j]) == 1 and source[i]["fractions"][j] >= UNIQUE_SUPPORT
                    and target[j]["fractions"][i] >= UNIQUE_SUPPORT):
                matched[i] = j
    return pairings, reverse, matched


def measure(input_stats, input_state, output_stats, output_state):
    """Measure one-to-one rim preservation from geometrically welded mesh states."""
    report = {
        "status": "unmeasured",
        "position_weld": "exact",
        "input_rims": input_stats["loop_walk_count"],
        "output_rims": output_stats["loop_walk_count"],
        "input_boundary_components": input_stats["boundary_component_count"],
        "output_boundary_components": output_stats["boundary_component_count"],
        "p95_limit_pct_input_diag": 100 * P95_BUDGET,
        "sampled_max_limit_pct_input_diag": 100 * MAX_BUDGET,
        "association_radius_pct_input_diag": 100 * ASSOCIATION_RADIUS,
        "missing_input_rim_ids": [],
        "extra_output_rim_ids": [],
        "merged_output_rims": [],
        "fragmented_input_rims": [],
        "uncertain_input_rim_ids": [],
        "uncertain_output_rim_ids": [],
        "pairs": [],
        "reasons": [],
    }

    def finish(status, reason=None):
        report["status"] = status
        if reason:
            report["reasons"].append(reason)
        return report

    if input_stats["weld"]["dropped_faces"] or output_stats["weld"]["dropped_faces"]:
        return finish("unmeasured", "exact position weld created degenerate faces")
    for side, state in (("source", input_state), ("output", output_state)):
        points = _surface_vertices(state)
        if not points:
            return finish("unmeasured", f"{side} has no measurable mesh faces")
        if not all(math.isfinite(value) for p in points for value in p):
            return finish("unmeasured", f"{side} contains nonfinite face coordinates")
        if side == "source":
            scale = math.dist(*_bbox(points))
            if not math.isfinite(scale) or scale <= 0.0:
                return finish("unmeasured", "invalid source surface bbox diagonal")
            report["input_bbox_diagonal"] = scale
        if any(not _face_spans_surface(state["vertices"], face) for face in state["faces"]):
            return finish("unmeasured" if side == "source" else "fail", f"{side} contains a collinear polygon")
    source, target = _segments(input_state), _segments(output_state)
    if not _valid_rims(input_stats, source):
        return finish("unmeasured", "source boundary is not a set of simple, nondegenerate walks")
    if not _valid_rims(output_stats, target):
        return finish("fail", "output boundary is not a set of simple, nondegenerate walks")
    if not source and not target:
        return finish("no_rims")
    if (input_stats["boundary_edges"] + output_stats["boundary_edges"]) * SAMPLES_PER_EDGE > MAX_SAMPLES:
        return finish("unmeasured", "rim sample budget exceeded")

    t_source = _BorderTree([e for group in source for e in group]) if source else None
    t_target = _BorderTree([e for group in target for e in group]) if target else None
    radius = ASSOCIATION_RADIUS * scale
    epsilon = 1e-8 * scale
    proof_radius = MAX_BUDGET * scale
    a = _claims(source, t_target, radius, proof_radius, epsilon)
    b = _claims(target, t_source, radius, proof_radius, epsilon)
    report["input_ownership"] = a
    report["output_ownership"] = b
    direct, reverse, matched = _partition(a, b)
    fail = report["reasons"]
    missing = report["missing_input_rim_ids"]
    extra = report["extra_output_rim_ids"]
    fragmented = report["fragmented_input_rims"]
    merged = report["merged_output_rims"]
    unknown_in = report["uncertain_input_rim_ids"]
    unknown_out = report["uncertain_output_rim_ids"]
    matched_out = set(matched.values())
    # Proximity for assignment is deliberately looser than proof of a split/merge.
    # Neither count loss nor a nearby survivor implies that the two curves joined.
    fragment_members = {
        i: [j for j in js if (b[j]["close_fractions"].get(i, 0.0) >= CHANGE_SUPPORT
                             and a[i]["close_fractions"].get(j, 0.0) >= PAIR_SUPPORT)]
        for i, js in direct.items()
    }
    merge_members = {
        j: [i for i in ids if (a[i]["close_fractions"].get(j, 0.0) >= CHANGE_SUPPORT
                              and b[j]["close_fractions"].get(i, 0.0) >= PAIR_SUPPORT)]
        for j, ids in reverse.items()
    }
    fragment_members = {i: js for i, js in fragment_members.items() if len(js) > 1}
    merge_members = {j: ids for j, ids in merge_members.items() if len(ids) > 1}
    merged_inputs = {i for ids in merge_members.values() for i in ids}
    fragmented_outputs = {j for js in fragment_members.values() for j in js}

    for i in range(len(source)):
        if i in fragment_members:
            fragmented.append({"input_rim": i, "output_rims": sorted(fragment_members[i])})
        elif not direct[i] and a[i]["unassociated_fraction"] >= UNIQUE_SUPPORT:
            missing.append(i)
        elif i not in matched and i not in merged_inputs:
            unknown_in.append(i)
    for j in range(len(target)):
        if j in merge_members:
            merged.append({"output_rim": j, "input_rims": sorted(merge_members[j])})
        elif not reverse[j] and b[j]["unassociated_fraction"] >= UNIQUE_SUPPORT:
            extra.append(j)
        elif j not in matched_out and j not in fragmented_outputs:
            unknown_out.append(j)

    for i, j in sorted(matched.items()):
        io = _distance_row(source[i], _BorderTree(target[j]), scale)
        oi = _distance_row(target[j], _BorderTree(source[i]), scale)
        report["pairs"].append({"input_rim": i, "output_rim": j, "input_to_output": io, "output_to_input": oi})
        if not io["meets_budget"] or not oi["meets_budget"]:
            fail.append(f"rim {i} → {j} exceeds the bidirectional displacement budget")
    if len(source) != len(target):
        fail.append(f"rim walks {len(source)} → {len(target)}")
    if report["input_boundary_components"] != report["output_boundary_components"]:
        fail.append("boundary component count changed")
    for key, value in (("missing input", missing), ("extra output", extra),
                       ("fragmented input", fragmented), ("merged output", merged)):
        if value:
            fail.append(f"{key} rims: {value}")
    if fail:
        return finish("fail")
    if unknown_in or unknown_out or len(matched) != len(source):
        return finish("ambiguous", "cannot establish unique, reciprocal rim ownership")
    return finish("pass")
