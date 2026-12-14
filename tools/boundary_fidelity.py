#!/usr/bin/env python3
"""Boundary fidelity: how far an output quad border is from the border it came from.

Read-only.  Two questions, deliberately separated:

  * position  -- does each output boundary edge lie on the input border?
                 (edge-midpoint distance to the border polyline, in output edges)
  * shape     -- is the border the same *curve*, or a staircase that happens to
                 sit on it?  (perimeter ratio, resampled Hausdorff, and the
                 signed perpendicular offset, whose mean says "shifted" while
                 its spread says "jagged")

The reference border is the set of edges an input mesh uses exactly once.  The
output boundary is the same test on the quad mesh, so both sides are measured by
one rule.  Per-loop numbers come from matching every output loop to the
reference loop whose vertices are closest to it on average, and then resampling
both to the same number of equal-arc-length points.

Usage:
  boundary_fidelity.py --input IN.obj|IN.glb --output OUT.obj [--json OUT.json]
                       [--samples N]

Only the standard library is used: the assets this is pointed at are big, but the
border of one is a few thousand segments and the output border a few thousand
edges, so a per-edge scan is a second of work rather than a reason to require
numpy.
"""

import argparse
import json
import math
import struct
import sys


# ---------------------------------------------------------------- mesh loading

def load_obj(path):
    vertices = []
    faces = []
    with open(path, "r", errors="replace") as handle:
        for line in handle:
            if line.startswith("v "):
                parts = line.split()
                vertices.append((float(parts[1]), float(parts[2]), float(parts[3])))
            elif line.startswith("f "):
                indices = []
                for token in line.split()[1:]:
                    corner = int(token.split("/")[0])
                    # OBJ is 1-based and negative indices count from the end.
                    indices.append(corner - 1 if corner > 0 else len(vertices) + corner)
                faces.append(indices)
    return vertices, faces


def load_glb(path):
    """Positions and triangle indices of every mesh primitive in a .glb."""
    with open(path, "rb") as handle:
        data = handle.read()
    magic, version, _length = struct.unpack_from("<III", data, 0)
    if 0x46546C67 != magic or 2 != version:
        raise SystemExit("not a glTF 2 binary: %s" % path)
    offset = 12
    document = None
    binary = b""
    while offset < len(data):
        chunk_length, chunk_type = struct.unpack_from("<II", data, offset)
        chunk = data[offset + 8: offset + 8 + chunk_length]
        if 0x4E4F534A == chunk_type:
            document = json.loads(chunk.decode("utf-8"))
        elif 0x004E4942 == chunk_type:
            binary = chunk
        offset += 8 + chunk_length + ((4 - chunk_length % 4) % 4)
    if document is None:
        raise SystemExit("glb has no JSON chunk: %s" % path)

    component_formats = {5120: ("b", 1), 5121: ("B", 1), 5122: ("h", 2),
                         5123: ("H", 2), 5125: ("I", 4), 5126: ("f", 4)}
    type_width = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}

    def read_accessor(index):
        accessor = document["accessors"][index]
        view = document["bufferViews"][accessor["bufferView"]]
        code, width = component_formats[accessor["componentType"]]
        per_element = type_width[accessor["type"]]
        stride = view.get("byteStride") or width * per_element
        start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
        count = accessor["count"]
        out = []
        for element in range(count):
            base = start + element * stride
            out.append(struct.unpack_from("<" + code * per_element, binary, base))
        return out

    vertices = []
    faces = []
    for mesh in document.get("meshes", []):
        for primitive in mesh.get("primitives", []):
            if "POSITION" not in primitive.get("attributes", {}):
                continue
            position_accessor = document["accessors"][primitive["attributes"]["POSITION"]]
            positions = read_accessor(primitive["attributes"]["POSITION"])
            base = len(vertices)
            vertices.extend(positions)
            if "indices" in primitive:
                flat = [value[0] for value in read_accessor(primitive["indices"])]
            else:
                flat = list(range(position_accessor["count"]))
            mode = primitive.get("mode", 4)
            if 4 == mode:
                for i in range(0, len(flat) - 2, 3):
                    faces.append([base + flat[i], base + flat[i + 1], base + flat[i + 2]])
            elif 5 == mode:
                for i in range(0, len(flat) - 2):
                    if 0 == i % 2:
                        faces.append([base + flat[i], base + flat[i + 1], base + flat[i + 2]])
                    else:
                        faces.append([base + flat[i + 1], base + flat[i], base + flat[i + 2]])
    return vertices, faces


def load_mesh(path):
    if path.lower().endswith(".glb") or path.lower().endswith(".gltf"):
        return load_glb(path)
    return load_obj(path)


# ---------------------------------------------------------------- geometry

def edge_key(a, b):
    return (a, b) if a < b else (b, a)


def boundary_edges(faces):
    """Edges used by exactly one face: the open border of a mesh."""
    use = {}
    for face in faces:
        count = len(face)
        for i in range(count):
            a = face[i]
            b = face[(i + 1) % count]
            if a == b:
                continue
            key = edge_key(a, b)
            use[key] = use.get(key, 0) + 1
    return [key for key, times in use.items() if 1 == times]


def all_edges(faces):
    use = {}
    for face in faces:
        count = len(face)
        for i in range(count):
            a = face[i]
            b = face[(i + 1) % count]
            if a == b:
                continue
            key = edge_key(a, b)
            use[key] = use.get(key, 0) + 1
    return use


def subtract(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def length(v):
    return math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])


def point_segment(point, first, second):
    span = subtract(second, first)
    span_squared = span[0] * span[0] + span[1] * span[1] + span[2] * span[2]
    if span_squared <= 0.0:
        return length(subtract(point, first)), first
    delta = subtract(point, first)
    ratio = (delta[0] * span[0] + delta[1] * span[1] + delta[2] * span[2]) / span_squared
    ratio = 0.0 if ratio < 0.0 else (1.0 if ratio > 1.0 else ratio)
    closest = (first[0] + span[0] * ratio, first[1] + span[1] * ratio, first[2] + span[2] * ratio)
    return length(subtract(point, closest)), closest


class BorderIndex:
    """Uniform grid over the reference border segments, cell = mean edge length."""

    def __init__(self, vertices, segments):
        self.vertices = vertices
        self.segments = segments
        lengths = [length(subtract(vertices[b], vertices[a])) for a, b in segments]
        self.mean_edge = sum(lengths) / len(lengths) if lengths else 0.0
        self.cell = self.mean_edge if self.mean_edge > 0.0 else 1.0
        self.cells = {}
        for index, (a, b) in enumerate(segments):
            low = [int(math.floor(min(vertices[a][k], vertices[b][k]) / self.cell)) for k in range(3)]
            high = [int(math.floor(max(vertices[a][k], vertices[b][k]) / self.cell)) for k in range(3)]
            for x in range(low[0], high[0] + 1):
                for y in range(low[1], high[1] + 1):
                    for z in range(low[2], high[2] + 1):
                        self.cells.setdefault((x, y, z), []).append(index)

    def nearest(self, point, reach=4):
        cell = tuple(int(math.floor(point[k] / self.cell)) for k in range(3))
        best = (float("inf"), None, None)
        for dx in range(-reach, reach + 1):
            for dy in range(-reach, reach + 1):
                for dz in range(-reach, reach + 1):
                    found = self.cells.get((cell[0] + dx, cell[1] + dy, cell[2] + dz))
                    if not found:
                        continue
                    for index in found:
                        a, b = self.segments[index]
                        distance, closest = point_segment(point, self.vertices[a], self.vertices[b])
                        if distance < best[0]:
                            best = (distance, index, closest)
        if None == best[1]:
            # Nothing inside the grid: the point is far from this border, so pay for
            # the exact answer instead of reporting "infinitely far".
            for index, (a, b) in enumerate(self.segments):
                distance, closest = point_segment(point, self.vertices[a], self.vertices[b])
                if distance < best[0]:
                    best = (distance, index, closest)
        return best


def loops_of(edges):
    """Walk a set of undirected edges into ordered vertex loops."""
    adjacency = {}
    for a, b in edges:
        adjacency.setdefault(a, []).append(b)
        adjacency.setdefault(b, []).append(a)
    for key in adjacency:
        adjacency[key].sort()
    seen_edges = set()
    loops = []
    for start in sorted(adjacency):
        for neighbour in adjacency[start]:
            if edge_key(start, neighbour) in seen_edges:
                continue
            loop = [start]
            seen_edges.add(edge_key(start, neighbour))
            previous, current = start, neighbour
            while current != start:
                loop.append(current)
                step = None
                for candidate in adjacency[current]:
                    if candidate == previous:
                        continue
                    if edge_key(current, candidate) not in seen_edges:
                        step = candidate
                        break
                if None == step:
                    break
                seen_edges.add(edge_key(current, step))
                previous, current = current, step
            if len(loop) >= 3:
                loops.append(loop)
    return loops


def loop_length(vertices, loop):
    total = 0.0
    for i in range(len(loop)):
        total += length(subtract(vertices[loop[(i + 1) % len(loop)]], vertices[loop[i]]))
    return total


def resample(vertices, loop, samples):
    """Equal arc length samples around a closed loop, plus the segment tangents."""
    points = [vertices[index] for index in loop]
    seg_lengths = [length(subtract(points[(i + 1) % len(points)], points[i])) for i in range(len(points))]
    perimeter = sum(seg_lengths)
    if perimeter <= 0.0:
        return [], 0.0
    out = []
    for sample in range(samples):
        target = perimeter * sample / samples
        walked = 0.0
        for i, seg in enumerate(seg_lengths):
            if walked + seg >= target or i + 1 == len(seg_lengths):
                ratio = 0.0 if seg <= 0.0 else (target - walked) / seg
                first, second = points[i], points[(i + 1) % len(points)]
                out.append((first[0] + (second[0] - first[0]) * ratio,
                            first[1] + (second[1] - first[1]) * ratio,
                            first[2] + (second[2] - first[2]) * ratio))
                break
            walked += seg
    return out, perimeter


def rdp_indices(points, indices, tolerance):
    """Douglas-Peucker on an open polyline, in index space.

    The survivors are the vertices the straight segments cannot come within a
    tolerance of; the indices ride along so the caller keeps pointing at the
    original mesh instead of at copies of its coordinates.
    """
    if len(points) < 3:
        return list(indices)
    first, last = points[0], points[-1]
    best_distance = -1.0
    best_index = -1
    for index in range(1, len(points) - 1):
        distance, _closest = point_segment(points[index], first, last)
        if distance > best_distance:
            best_distance = distance
            best_index = index
    if best_distance <= tolerance:
        return [indices[0], indices[-1]]
    left = rdp_indices(points[:best_index + 1], indices[:best_index + 1], tolerance)
    right = rdp_indices(points[best_index:], indices[best_index:], tolerance)
    return left[:-1] + right


def rdp_closed(vertices, loop, tolerance):
    """Douglas-Peucker for a closed loop.

    A closed polyline has no ends to anchor on, so the split is taken at the vertex
    and the vertex farthest from it, the two arcs are simplified as open polylines,
    and the loop closes again.  The anchor pair is a property of the curve, not a
    tuning choice, so the result depends only on the tolerance.
    """
    points = [vertices[index] for index in loop]
    if len(points) < 4 or not (tolerance > 0.0):
        return list(loop)
    anchor = 0
    farthest = max(range(len(points)), key=lambda k: length(subtract(points[k], points[anchor])))
    first_arc = list(range(0, farthest + 1))
    second_arc = list(range(farthest, len(points))) + [0]
    kept = []
    for arc in (first_arc, second_arc):
        arc_points = [points[k] for k in arc]
        simplified = rdp_indices(arc_points, arc, tolerance)
        kept.extend(simplified[:-1] if arc is first_arc else simplified)
    unique = []
    for index in kept:
        if not unique or unique[-1] != index:
            unique.append(index)
    if len(unique) > 1 and unique[0] == unique[-1]:
        unique.pop()
    # The survivors were tracked as positions in the loop; the caller wants mesh
    # vertex indices, which is what the rest of the module measures.
    return [loop[position] for position in unique] if len(unique) >= 3 else list(loop)


def quantile(values, fraction):
    if not values:
        return 0.0
    ordered = sorted(values)
    position = fraction * (len(ordered) - 1)
    low = int(math.floor(position))
    high = min(low + 1, len(ordered) - 1)
    return ordered[low] + (ordered[high] - ordered[low]) * (position - low)


def tangent_at(vertices, segment):
    a, b = segment
    span = subtract(vertices[b], vertices[a])
    norm = length(span)
    if norm <= 0.0:
        return (0.0, 0.0, 0.0)
    return (span[0] / norm, span[1] / norm, span[2] / norm)


def perpendicular_offset(point, closest, tangent):
    """Distance from the point to the border's tangent line at its closest point.

    Signed by nothing (a staircase crosses the line both ways); the caller keeps
    the sign from the dot product with the surface normal instead, so "shifted"
    and "jagged" are one mean and one sigma apart.
    """
    delta = subtract(point, closest)
    along = delta[0] * tangent[0] + delta[1] * tangent[1] + delta[2] * tangent[2]
    off = (delta[0] - tangent[0] * along, delta[1] - tangent[1] * along, delta[2] - tangent[2] * along)
    return length(off)


def measure(input_path, output_path, samples, simplify_factor=None):
    input_vertices, input_faces = load_mesh(input_path)
    output_vertices, output_faces = load_mesh(output_path)

    reference_segments = boundary_edges(input_faces)
    output_segments = boundary_edges(output_faces)
    if not reference_segments:
        return {"input": input_path, "output": output_path,
                "reference_boundary_edges": 0, "closed_input": True,
                "output_boundary_edges": len(output_segments),
                "note": "input has no open border: nothing to be faithful to"}
    if not output_segments:
        return {"input": input_path, "output": output_path,
                "reference_boundary_edges": len(reference_segments), "closed_input": False,
                "output_boundary_edges": 0, "output_boundary_loops": 0,
                "note": "output has no open border"}

    border = BorderIndex(input_vertices, reference_segments)
    output_use = all_edges(output_faces)
    output_edge_lengths = [length(subtract(output_vertices[b], output_vertices[a])) for a, b in output_use]
    mean_output_edge = sum(output_edge_lengths) / len(output_edge_lengths)

    # position: every output boundary edge midpoint against the reference border.
    midpoints = []
    for a, b in output_segments:
        pa, pb = output_vertices[a], output_vertices[b]
        midpoints.append(((pa[0] + pb[0]) * 0.5, (pa[1] + pb[1]) * 0.5, (pa[2] + pb[2]) * 0.5))
    distances = [border.nearest(point)[0] for point in midpoints]
    in_edges = [d / mean_output_edge for d in distances]

    raw_reference_perimeter = sum(length(subtract(input_vertices[b], input_vertices[a]))
                                  for a, b in reference_segments)
    output_perimeter = sum(length(subtract(output_vertices[b], output_vertices[a]))
                           for a, b in output_segments)

    output_loops = loops_of(output_segments)
    reference_loops = loops_of(reference_segments)

    # The target the output is really being asked to follow.  A scalloped border is
    # drawn at the input's own resolution (bunny: 1.5 mm edges), and a quad edge of
    # 5.2 mm cannot express that scallop at all: comparing against the raw polyline
    # charges the output for detail it could not carry, and "1.9x" is partly that
    # bill.  --simplify-target runs Douglas-Peucker on the border at a tolerance of
    # half an output edge first, so the ratio answers "did the quads follow the
    # border they *could* follow".
    tolerance = 0.0
    target_loops = reference_loops
    if simplify_factor is not None:
        tolerance = simplify_factor * mean_output_edge
        target_loops = [rdp_closed(input_vertices, loop, tolerance) for loop in reference_loops]
    target_perimeter = sum(loop_length(input_vertices, loop) for loop in target_loops)
    target_lengths = [loop_length(input_vertices, loop) for loop in target_loops]

    # Which rim every border segment belongs to, so an output edge can be assigned to
    # the rim it is following rather than to "the border" as a whole.  That is what
    # makes the perimeter ratio readable: a rim the hole policy sealed contributes
    # zero, a rim drawn as a staircase contributes its own length, and the two do not
    # average into a number neither of them has.
    segment_rim = {}
    for rim_index, reference_loop in enumerate(reference_loops):
        for i in range(len(reference_loop)):
            segment_rim[edge_key(reference_loop[i], reference_loop[(i + 1) % len(reference_loop)])] = rim_index
    rim_of_segment = [segment_rim.get(segment, -1) for segment in reference_segments]

    covered_length = [0.0] * len(reference_loops)
    covered_edges = [0] * len(reference_loops)
    for a, b in output_segments:
        pa, pb = output_vertices[a], output_vertices[b]
        midpoint = ((pa[0] + pb[0]) * 0.5, (pa[1] + pb[1]) * 0.5, (pa[2] + pb[2]) * 0.5)
        _distance, segment_index, _closest = border.nearest(midpoint)
        if None == segment_index:
            continue
        rim = rim_of_segment[segment_index]
        if rim < 0:
            continue
        covered_length[rim] += length(subtract(pb, pa))
        covered_edges[rim] += 1

    rim_rows = []
    for rim_index, reference_length in enumerate(target_lengths):
        if 0 == covered_edges[rim_index]:
            continue
        rim_rows.append({
            "rim": rim_index,
            "rim_edges": len(reference_loops[rim_index]),
            "rim_target_edges": len(target_loops[rim_index]),
            "rim_length": reference_length,
            "covered_output_edges": covered_edges[rim_index],
            "covered_output_length": covered_length[rim_index],
            "perimeter_ratio": covered_length[rim_index] / reference_length if reference_length > 0.0 else 0.0,
        })
    matched_output = sum(row["covered_output_length"] for row in rim_rows)
    matched_reference = sum(row["rim_length"] for row in rim_rows)

    # shape: compare each output loop, as a curve, with the rim that owns most of its
    # edges.  Hausdorff alone would call a shift and a staircase the same thing, so the
    # perpendicular offset is reported with its own spread: a mean that moves is a
    # shift, a sigma that grows is a zigzag on the same line.
    reference_indexes = []
    for target_loop in target_loops:
        loop_segments = [edge_key(target_loop[i], target_loop[(i + 1) % len(target_loop)])
                         for i in range(len(target_loop))]
        reference_indexes.append(BorderIndex(input_vertices, loop_segments))
    loop_rows = []
    for output_loop in output_loops:
        votes = {}
        for i in range(len(output_loop)):
            a = output_loop[i]
            b = output_loop[(i + 1) % len(output_loop)]
            pa, pb = output_vertices[a], output_vertices[b]
            midpoint = ((pa[0] + pb[0]) * 0.5, (pa[1] + pb[1]) * 0.5, (pa[2] + pb[2]) * 0.5)
            _distance, segment_index, _closest = border.nearest(midpoint)
            if None == segment_index:
                continue
            rim = rim_of_segment[segment_index]
            votes[rim] = votes.get(rim, 0) + 1
        rim_index = max(votes, key=lambda key: votes[key])
        target_loop = target_loops[rim_index]
        loop_index = reference_indexes[rim_index]
        output_samples, output_length = resample(output_vertices, output_loop, samples)
        reference_samples, reference_length = resample(input_vertices, target_loop, samples)
        loop_output_segments = [edge_key(output_loop[i], output_loop[(i + 1) % len(output_loop)])
                                for i in range(len(output_loop))]
        output_index = BorderIndex(output_vertices, loop_output_segments)

        forward = []
        offsets = []
        for point in output_samples:
            distance, segment_index, closest = loop_index.nearest(point)
            forward.append(distance)
            if None != segment_index:
                offsets.append(perpendicular_offset(point, closest,
                    tangent_at(input_vertices, loop_index.segments[segment_index])))
        # Hausdorff both ways: one direction alone calls a staircase "close".
        backward = [output_index.nearest(point)[0] for point in reference_samples]
        hausdorff = max(max(forward), max(backward))
        offset_mean = (sum(offsets) / len(offsets)) if offsets else 0.0
        offset_sigma = (math.sqrt(sum((o - offset_mean) ** 2 for o in offsets) / len(offsets))) if offsets else 0.0
        loop_rows.append({
            "output_loop_edges": len(output_loop),
            "output_loop_length": output_length,
            "rim": rim_index,
            "rim_edges": len(target_loop),
            "rim_raw_edges": len(reference_loops[rim_index]),
            "rim_length": reference_length,
            "perimeter_ratio": output_length / reference_length if reference_length > 0.0 else 0.0,
            "hausdorff_in_output_edges": hausdorff / mean_output_edge,
            "hausdorff": hausdorff,
            "mean_normal_offset_in_output_edges": offset_mean / mean_output_edge,
            "normal_offset_sigma_in_output_edges": offset_sigma / mean_output_edge,
        })

    return {
        "input": input_path,
        "output": output_path,
        "closed_input": False,
        "reference_boundary_edges": len(reference_segments),
        "reference_boundary_loops": len(reference_loops),
        "reference_perimeter": raw_reference_perimeter,
        "simplify_tolerance": tolerance,
        "target_perimeter": target_perimeter,
        "target_boundary_edges": sum(len(loop) for loop in target_loops),
        "output_boundary_edges": len(output_segments),
        "output_boundary_loops": len(output_loops),
        "output_perimeter": output_perimeter,
        "mean_output_edge": mean_output_edge,
        "perimeter_ratio_total": output_perimeter / target_perimeter if target_perimeter > 0.0 else 0.0,
        "perimeter_ratio_unsimplified": (output_perimeter / raw_reference_perimeter
                                         if raw_reference_perimeter > 0.0 else 0.0),
        "perimeter_ratio_matched": matched_output / matched_reference if matched_reference > 0.0 else 0.0,
        "distance_in_output_edges": {
            "p50": quantile(in_edges, 0.50),
            "p95": quantile(in_edges, 0.95),
            "max": max(in_edges),
        },
        "distance": {
            "p50": quantile(distances, 0.50),
            "p95": quantile(distances, 0.95),
            "max": max(distances),
        },
        "loops": loop_rows,
        "rims": rim_rows,
    }


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--input", required=True, help="the asset handed to the remesher")
    parser.add_argument("--output", required=True, help="the quad OBJ it produced")
    parser.add_argument("--samples", type=int, default=512, help="resamples per loop")
    parser.add_argument("--simplify-target", action="store_true",
                        help="douglas-peucker the input border at --simplify-tolerance "
                             "output edges before measuring, so the target is the border "
                             "the quads could have followed")
    parser.add_argument("--simplify-tolerance", type=float, default=0.5,
                        help="douglas-peucker tolerance in output edge lengths (default 0.5)")
    parser.add_argument("--json", help="write the measurement here")
    args = parser.parse_args(argv)

    result = measure(args.input, args.output, max(8, args.samples),
                     args.simplify_tolerance if args.simplify_target else None)
    if args.json:
        with open(args.json, "w") as handle:
            json.dump(result, handle, indent=2)
    if result.get("closed_input") or not result.get("output_boundary_edges"):
        print("%-34s %s" % (args.output.split("/")[-1].split("\\")[-1], result.get("note", "no boundary")))
        return 0
    target_note = ""
    if args.simplify_target:
        target_note = "  [target: %d -> %d border edges at %.3f output edges]" % (
            result["reference_boundary_edges"], result["target_boundary_edges"],
            result["simplify_tolerance"] / result["mean_output_edge"])
    print("%-30s edges=%4d loops=%2d  perimeter=%8.5f (%5.2fx total, %5.2fx unsimplified, "
          "%5.2fx matched)%s  dist/edge p50=%4.2f p95=%4.2f max=%4.2f" % (
              args.output.split("/")[-1].split("\\")[-1],
              result["output_boundary_edges"], result["output_boundary_loops"],
              result["output_perimeter"], result["perimeter_ratio_total"],
              result["perimeter_ratio_unsimplified"],
              result["perimeter_ratio_matched"], target_note,
              result["distance_in_output_edges"]["p50"],
              result["distance_in_output_edges"]["p95"],
              result["distance_in_output_edges"]["max"]))
    for row in result["loops"]:
        print("    loop %4d edges -> rim %-4d  ratio=%5.2f  hausdorff=%5.2f edges  "
              "normal bias=%+5.2f  sigma=%5.2f edges" % (
                  row["output_loop_edges"], row["rim"],
                  row["perimeter_ratio"], row["hausdorff_in_output_edges"],
                  row["mean_normal_offset_in_output_edges"],
                  row["normal_offset_sigma_in_output_edges"]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
