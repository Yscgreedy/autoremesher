#!/usr/bin/env python3
"""Boundary fidelity: how far an output quad border is from the border it came from.

Read-only.  Three questions, deliberately separated:

  * position -- does each output boundary edge lie on the input border?
                (edge-midpoint distance to the border polyline, in output edges)
  * shape    -- is the border the same *curve*, or a staircase that happens to
                sit on it?  (perimeter ratios, resampled Hausdorff, and the
                signed perpendicular offset, whose mean says "shifted" while
                its spread says "jagged")
  * counts   -- how many openings are there?  Two numbers, because a walk and a
                connected component answer different questions (see below).

Which number is which
---------------------
The 1.9x this tool was written for belongs to ONE run.  On bunny@2000:

  default path             perimeter_ratio_total 1.552
                           perimeter_ratio_matched 1.703
                           per loop 2.93 / 3.04
  --keep-open-boundaries   perimeter_ratio_total 1.864   <- the "1.9x"
                           perimeter_ratio_matched 1.864
                           per loop 0.53 / 1.33 / 1.64 / 1.94 / 2.93
                           (5 walks / 4 components after welding)

So quoting "1.9x" without saying which run is wrong; the default path is 1.55-1.70
and the 1.864 belongs to the flag.  Under --simplify-target the same outputs measure
1.74x and 2.09x, because the raw comparison also bills the output for a scalloped
border at the input's 1.5 mm resolution.

Three perimeter ratios, three definitions (all in the JSON, under "definitions")
------------------------------------------------------------------------------
* perimeter_ratio_total   -- sum of ALL output boundary loop lengths over the sum of
  ALL input rim lengths.  On a default run the output has sealed some openings, so
  the numerator only contains the loops that survived: the ratio mixes "these two
  rims are drawn too long" with "three rims are not drawn at all".  Read it as a
  whole-mesh summary, never as per-opening fidelity.
* perimeter_ratio_matched -- every output boundary edge is assigned to the rim of the
  nearest input border segment, then assigned lengths are summed and divided by the
  sum of THOSE rims' lengths.  Answers "the openings that were drawn, how long are
  they relative to the border they follow".
* perimeter_ratio_per_loop -- every output loop is paired with the rim owning the
  majority of its edges, then loop lengths are summed over the sum of those rims'
  lengths.  Coarser than the edge assignment (one rim per loop) but it is the number
  a per-loop table adds up to.

Loop counts: walk vs component
------------------------------
A boundary walk splits at a vertex where two rims touch; the connected component of
the boundary graph does not.  bunny@2000 --keep-open-boundaries (after welding) is
5 walks but 4 components, because two openings share a degree-4 border vertex.  A
"the openings were conserved" claim has to quote both, or it is ambiguous.

Welding
-------
An OBJ written with UV seams repeats a vertex once per seam, so the output's border
graph is split where the seam runs through it: bunny --keep-open has 1 such vertex,
the open horse 18.  Both inflate the edge and loop counts and make one rim read as
two.  --weld exact (default) merges bit-identical positions of the OUTPUT before
anything is measured; --weld 1e-6 merges within 1e-6 of the bounding-box diagonal;
--weld none keeps the file as written and warns on stderr.  Every criterion of one
run uses the same convention.

The INPUT is welded separately and is NOT welded by default, because there the
duplicates are not a formatting artifact: the open horse glb carries 1353
seam-duplicated vertices, and the remesher reads them as real edges (its own report
says 2744 boundary edges / 52 loops on that file).  Welding the input would merge
them away - 2744 border edges become 90 - and the output's 39 rims, which follow
those seams, would suddenly be compared against a border that no longer contains
them.  --weld-input exact|1e-6 does it anyway, with that consequence on the record.

Usage
-----
  boundary_fidelity.py --input IN.obj|IN.glb|IN.gltf --output OUT.obj \
                       [--weld exact|1e-6|none] [--simplify-target] \
                       [--samples N] [--json OUT.json]

glTF: .glb and .gltf are both read, node transforms (matrix or TRS, through the
scene graph) are applied to the positions, and primitive modes are limited to
triangles (4), triangle strips (5) and triangle fans (6).  Points (0) and lines
(1,2,3) are an error, not an empty mesh: silently reporting "the input is closed"
for a file whose faces were never read is the failure this guard exists for.

Only the standard library is used: the assets this is pointed at are big, but the
border of one is a few thousand segments and the output border a few thousand
edges, so a per-edge scan is a second of work rather than a reason to require
numpy.
"""

import argparse
import base64
import json
import math
import os
import struct
import sys


class UnsupportedPrimitive(Exception):
    """A glTF primitive whose topology this tool does not decode."""


class GltfError(Exception):
    """A glTF file this tool cannot read (missing buffer, bad chunk, ...)."""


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


def _identity():
    return [1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
            0.0, 0.0, 0.0, 1.0]


def _multiply(a, b):
    """Column-major 4x4 product, glTF's own layout."""
    out = [0.0] * 16
    for column in range(4):
        for row in range(4):
            total = 0.0
            for k in range(4):
                total += a[k * 4 + row] * b[column * 4 + k]
            out[column * 4 + row] = total
    return out


def _node_matrix(node):
    if "matrix" in node:
        return [float(value) for value in node["matrix"]]
    translation = node.get("translation", [0.0, 0.0, 0.0])
    rotation = node.get("rotation", [0.0, 0.0, 0.0, 1.0])
    scale = node.get("scale", [1.0, 1.0, 1.0])
    x, y, z, w = rotation
    matrix = _identity()
    # rotation * scale
    matrix[0] = (1.0 - 2.0 * (y * y + z * z)) * scale[0]
    matrix[1] = (2.0 * (x * y + z * w)) * scale[0]
    matrix[2] = (2.0 * (x * z - y * w)) * scale[0]
    matrix[4] = (2.0 * (x * y - z * w)) * scale[1]
    matrix[5] = (1.0 - 2.0 * (x * x + z * z)) * scale[1]
    matrix[6] = (2.0 * (y * z + x * w)) * scale[1]
    matrix[8] = (2.0 * (x * z + y * w)) * scale[2]
    matrix[9] = (2.0 * (y * z - x * w)) * scale[2]
    matrix[10] = (1.0 - 2.0 * (x * x + y * y)) * scale[2]
    matrix[12] = float(translation[0])
    matrix[13] = float(translation[1])
    matrix[14] = float(translation[2])
    return matrix


def _apply(matrix, point):
    x, y, z = point
    return (matrix[0] * x + matrix[4] * y + matrix[8] * z + matrix[12],
            matrix[1] * x + matrix[5] * y + matrix[9] * z + matrix[13],
            matrix[2] * x + matrix[6] * y + matrix[10] * z + matrix[14])


def load_gltf(path):
    """Positions and triangle indices of every mesh primitive, world-transformed.

    Handles .glb (binary container) and .gltf (JSON plus buffers, either external
    files or data URIs).  The node graph is walked so that a mesh instanced under a
    rotated or scaled node lands where the renderer would put it.
    """
    document = None
    binary_chunk = b""
    if path.lower().endswith(".glb"):
        with open(path, "rb") as handle:
            data = handle.read()
        magic, version, _length = struct.unpack_from("<III", data, 0)
        if 0x46546C67 != magic or 2 != version:
            raise GltfError("not a glTF 2 binary: %s" % path)
        offset = 12
        while offset < len(data):
            chunk_length, chunk_type = struct.unpack_from("<II", data, offset)
            chunk = data[offset + 8: offset + 8 + chunk_length]
            if 0x4E4F534A == chunk_type:
                document = json.loads(chunk.decode("utf-8"))
            elif 0x004E4942 == chunk_type:
                binary_chunk = chunk
            offset += 8 + chunk_length + ((4 - chunk_length % 4) % 4)
        if document is None:
            raise GltfError("glb has no JSON chunk: %s" % path)
    else:
        with open(path, "r", encoding="utf-8") as handle:
            document = json.load(handle)

    buffers = []
    for index, buffer in enumerate(document.get("buffers", [])):
        uri = buffer.get("uri")
        if uri is None:
            if index != 0 or not binary_chunk:
                raise GltfError("buffer %d has no uri and there is no binary chunk" % index)
            buffers.append(binary_chunk)
        elif uri.startswith("data:"):
            marker = uri.find("base64,")
            if marker < 0:
                raise GltfError("buffer %d is a data uri without base64 payload" % index)
            buffers.append(base64.b64decode(uri[marker + 7:]))
        else:
            resolved = os.path.join(os.path.dirname(os.path.abspath(path)), uri)
            if not os.path.isfile(resolved):
                raise GltfError("buffer %d points at a missing file: %s" % (index, uri))
            with open(resolved, "rb") as handle:
                buffers.append(handle.read())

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
        payload = buffers[view["buffer"]]
        out = []
        for element in range(accessor["count"]):
            base_offset = start + element * stride
            out.append(struct.unpack_from("<" + code * per_element, payload, base_offset))
        return out

    def primitive_faces(primitive, base):
        mode = primitive.get("mode", 4)
        position_accessor = document["accessors"][primitive["attributes"]["POSITION"]]
        if "indices" in primitive:
            flat = [value[0] for value in read_accessor(primitive["indices"])]
        else:
            flat = list(range(position_accessor["count"]))
        faces = []
        if 4 == mode:
            for i in range(0, len(flat) - 2, 3):
                faces.append([base + flat[i], base + flat[i + 1], base + flat[i + 2]])
        elif 5 == mode:
            for i in range(0, len(flat) - 2):
                if 0 == i % 2:
                    faces.append([base + flat[i], base + flat[i + 1], base + flat[i + 2]])
                else:
                    faces.append([base + flat[i + 1], base + flat[i], base + flat[i + 2]])
        elif 6 == mode:
            for i in range(1, len(flat) - 1):
                faces.append([base + flat[0], base + flat[i], base + flat[i + 1]])
        else:
            raise UnsupportedPrimitive(
                "unsupported primitive mode %d (only triangles 4, strips 5 and fans 6); "
                "the file was not measured instead of being reported as a closed input" % mode)
        return faces

    nodes = document.get("nodes", [])
    roots = []
    if "scenes" in document and document.get("scenes"):
        scene = document.get("scene", 0)
        roots = document["scenes"][scene].get("nodes", [])
    else:
        children = set()
        for node in nodes:
            children.update(node.get("children", []))
        roots = [index for index in range(len(nodes)) if index not in children]

    vertices = []
    faces = []
    visited = 0

    def walk(node_index, parent):
        nonlocal visited
        node = nodes[node_index]
        world = _multiply(parent, _node_matrix(node))
        if "mesh" in node:
            mesh = document["meshes"][node["mesh"]]
            for primitive in mesh.get("primitives", []):
                if "POSITION" not in primitive.get("attributes", {}):
                    continue
                positions = read_accessor(primitive["attributes"]["POSITION"])
                base = len(vertices)
                for position in positions:
                    vertices.append(_apply(world, position[:3]))
                faces.extend(primitive_faces(primitive, base))
                visited += 1
        for child in node.get("children", []):
            walk(child, world)

    for root in roots:
        walk(root, _identity())
    if 0 == visited:
        raise UnsupportedPrimitive("no triangle primitive was found in %s" % path)
    return vertices, faces


def load_mesh(path):
    if path.lower().endswith(".glb") or path.lower().endswith(".gltf"):
        return load_gltf(path)
    return load_obj(path)


# ---------------------------------------------------------------- welding

def welding_quantum(vertices, mode):
    """Grid size for the position key; 0.0 means "the float triple itself" (exact)."""
    if "exact" == mode:
        return 0.0
    # 1e-6 of the bounding-box diagonal: a relative tolerance, so it means the same
    # thing on a 3 mm ring and a 3 m statue.
    low = [min(vertex[axis] for vertex in vertices) for axis in range(3)] if vertices else [0.0] * 3
    high = [max(vertex[axis] for vertex in vertices) for axis in range(3)] if vertices else [0.0] * 3
    diagonal = math.sqrt(sum((high[axis] - low[axis]) ** 2 for axis in range(3)))
    return 1e-6 * diagonal if diagonal > 0.0 else 1e-6


def weld(vertices, faces, mode):
    """Merge positions and report how many vertices and faces that removed.

    Returns (vertices, faces, merged_vertices, dropped_faces).  A face that collapses
    to fewer than three distinct corners is dropped: it has no edges to count and
    would otherwise invent boundary edges that are not there.
    """
    if "none" == mode:
        return vertices, faces, 0, 0
    quantum = welding_quantum(vertices, mode)
    index_of = {}
    new_vertices = []
    remap = [0] * len(vertices)
    for index, vertex in enumerate(vertices):
        if quantum > 0.0:
            key = (int(round(vertex[0] / quantum)), int(round(vertex[1] / quantum)),
                   int(round(vertex[2] / quantum)))
        else:
            key = vertex
        target = index_of.get(key)
        if target is None:
            target = len(new_vertices)
            index_of[key] = target
            new_vertices.append(vertex)
        remap[index] = target
    new_faces = []
    dropped = 0
    for face in faces:
        merged = []
        for vertex in face:
            mapped = remap[vertex] if 0 <= vertex < len(remap) else vertex
            if not merged or merged[-1] != mapped:
                merged.append(mapped)
        if len(merged) > 1 and merged[0] == merged[-1]:
            merged.pop()
        if len(merged) < 3 or len(set(merged)) != len(merged):
            dropped += 1
            continue
        new_faces.append(merged)
    return new_vertices, new_faces, len(vertices) - len(new_vertices), dropped


def count_position_duplicates(vertices):
    return len(vertices) - len(set(vertices))


# ---------------------------------------------------------------- geometry

def edge_key(a, b):
    return (a, b) if a < b else (b, a)


def boundary_edges_with_face(faces):
    """(a, b, face) for every edge used by exactly one face, in input order."""
    use = {}
    for face_index, face in enumerate(faces):
        count = len(face)
        for i in range(count):
            a = face[i]
            b = face[(i + 1) % count]
            if a == b:
                continue
            key = edge_key(a, b)
            if key in use:
                use[key] = (use[key][0] + 1, use[key][1], use[key][2])
            else:
                use[key] = (1, face_index, 0)
    out = []
    for (a, b), (times, face_index, _) in use.items():
        if 1 == times and face_index >= 0:
            out.append((a, b, faces[face_index]))
    return out


def boundary_edges(faces):
    """Edges used by exactly one face: the open border of a mesh."""
    return [(a, b) for a, b, _face in boundary_edges_with_face(faces)]


def face_normal(vertices, face):
    """Newell normal, normalized; the sign convention OBJ faces already use."""
    nx = ny = nz = 0.0
    count = len(face)
    for i in range(count):
        first = vertices[face[i]]
        second = vertices[face[(i + 1) % count]]
        nx += (first[1] - second[1]) * (first[2] + second[2])
        ny += (first[2] - second[2]) * (first[0] + second[0])
        nz += (first[0] - second[0]) * (first[1] + second[1])
    norm = math.sqrt(nx * nx + ny * ny + nz * nz)
    if norm <= 0.0:
        return (0.0, 0.0, 0.0)
    return (nx / norm, ny / norm, nz / norm)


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


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def point_segment(point, first, second):
    span = subtract(second, first)
    span_squared = dot(span, span)
    if span_squared <= 0.0:
        return length(subtract(point, first)), first
    delta = subtract(point, first)
    ratio = dot(delta, span) / span_squared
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
    """Walk a set of undirected edges into ordered vertex loops.

    A vertex carrying four boundary edges (two rims touching) is walked as two loops:
    the walk is the thing that splits, which is why the component count is reported
    next to it.
    """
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


def component_count(edges):
    """Connected components of the boundary edge graph (what "how many openings" asks)."""
    parent = {}

    def find(node):
        root = node
        while parent[root] != root:
            root = parent[root]
        while parent[node] != root:
            parent[node], node = root, parent[node]
        return root

    for a, b in edges:
        parent.setdefault(a, a)
        parent.setdefault(b, b)
        root_a = find(a)
        root_b = find(b)
        if root_a != root_b:
            parent[root_b] = root_a
    return len({find(node) for node in parent})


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


def signed_perpendicular_offset(point, closest, tangent, normal):
    """How far the point sits off the border, with a sign.

    The component of (point - closest) perpendicular to the border tangent, projected
    on the input surface normal of the border face.  Positive means the output sits on
    the outside of the border surface, negative on the inside.  The magnitude can be
    smaller than the plain distance (the tangential part is removed), which is why the
    distance and this number are reported side by side instead of one replacing the
    other.  A --simplify-target chord has no face of its own, so it borrows the normal
    of the nearest raw border segment rather than reporting a silent zero.
    """
    delta = subtract(point, closest)
    along = dot(delta, tangent)
    off = (delta[0] - tangent[0] * along, delta[1] - tangent[1] * along, delta[2] - tangent[2] * along)
    if 0.0 == dot(normal, normal):
        return 0.0
    return dot(off, normal)


def measure(input_path, output_path, samples, simplify_factor=None, weld_mode="exact",
            weld_input_mode="none"):
    input_vertices, input_faces = load_mesh(input_path)
    output_vertices, output_faces = load_mesh(output_path)

    weld_report = {"output": weld_mode, "input": weld_input_mode}
    if "none" == weld_mode:
        duplicates = count_position_duplicates(output_vertices)
        if duplicates:
            print("boundary_fidelity: warning: --weld none and the output carries %d duplicate "
                  "position(s); edge and loop counts are inflated and a rim can read as two"
                  % duplicates, file=sys.stderr)
        weld_report["output_duplicate_positions"] = duplicates
    else:
        output_vertices, output_faces, output_merged, output_dropped = weld(output_vertices, output_faces, weld_mode)
        weld_report["output_merged_vertices"] = output_merged
        weld_report["output_dropped_faces"] = output_dropped
    if "none" == weld_input_mode:
        weld_report["input_duplicate_positions"] = count_position_duplicates(input_vertices)
    else:
        input_vertices, input_faces, input_merged, input_dropped = weld(input_vertices, input_faces, weld_input_mode)
        weld_report["input_merged_vertices"] = input_merged
        weld_report["input_dropped_faces"] = input_dropped

    reference_border = boundary_edges_with_face(input_faces)
    reference_segments = [(a, b) for a, b, _face in reference_border]
    reference_normals = [face_normal(input_vertices, face) for _a, _b, face in reference_border]
    # Looked up per sample below, so the map is built once instead of scanning the
    # border for every resampled point.
    normal_of_segment = {edge_key(a, b): reference_normals[index]
                         for index, (a, b, _face) in enumerate(reference_border)}
    output_segments = boundary_edges(output_faces)
    if not reference_segments:
        output_walk_count = len(loops_of(output_segments))
        output_component_count = component_count(output_segments)
        return {"input": input_path, "output": output_path,
                "reference_boundary_edges": 0, "closed_input": True,
                "reference_loop_walk_count": 0, "reference_boundary_component_count": 0,
                "output_boundary_edges": len(output_segments),
                "output_boundary_loops": output_walk_count,
                "loop_walk_count": output_walk_count,
                "boundary_component_count": output_component_count,
                "weld": weld_mode,
                "weld_input": weld_input_mode, "weld_report": weld_report,
                "note": "input has no open border: nothing to be faithful to"}
    if not output_segments:
        return {"input": input_path, "output": output_path,
                "reference_boundary_edges": len(reference_segments), "closed_input": False,
                "output_boundary_edges": 0,
                "loop_walk_count": 0, "boundary_component_count": 0,
                "output_boundary_loops": 0, "weld": weld_mode, "weld_input": weld_input_mode,
                "weld_report": weld_report,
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
    walk_count = len(output_loops)
    component_count_value = component_count(output_segments)
    reference_walk_count = len(reference_loops)
    reference_component_count = component_count(reference_segments)

    # The target the output is really being asked to follow.  A scalloped border is
    # drawn at the input's own resolution (bunny: 1.5 mm edges), and a quad edge of
    # 5.2 mm cannot express that scallop at all: comparing against the raw polyline
    # charges the output for detail it could not carry.  --simplify-target runs
    # Douglas-Peucker on the border at a tolerance of half an output edge first, so
    # the ratio answers "did the quads follow the border they *could* follow".
    tolerance = 0.0
    target_loops = reference_loops
    if simplify_factor is not None:
        tolerance = simplify_factor * mean_output_edge
        target_loops = [rdp_closed(input_vertices, loop, tolerance) for loop in reference_loops]
    target_perimeter = sum(loop_length(input_vertices, loop) for loop in target_loops)
    target_lengths = [loop_length(input_vertices, loop) for loop in target_loops]

    # Which rim every border segment belongs to, so an output edge can be assigned to
    # the rim it is following rather than to "the border" as a whole.  That is what
    # makes the matched ratio readable: a rim the hole policy sealed contributes
    # nothing, a rim drawn as a staircase contributes its own length, and the two do
    # not average into a number neither of them has.
    segment_rim = {}
    for rim_index, reference_loop in enumerate(reference_loops):
        for i in range(len(reference_loop)):
            segment_rim[edge_key(reference_loop[i], reference_loop[(i + 1) % len(reference_loop)])] = rim_index
    rim_of_segment = [segment_rim.get(segment, -1) for segment in reference_segments]

    covered_length = [0.0] * len(reference_loops)
    covered_edges = [0] * len(reference_loops)
    unassigned_edges = 0
    for a, b in output_segments:
        pa, pb = output_vertices[a], output_vertices[b]
        midpoint = ((pa[0] + pb[0]) * 0.5, (pa[1] + pb[1]) * 0.5, (pa[2] + pb[2]) * 0.5)
        _distance, segment_index, _closest = border.nearest(midpoint)
        rim = -1 if None == segment_index else rim_of_segment[segment_index]
        if rim < 0:
            unassigned_edges += 1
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
    # signed offset is reported with its own spread: a mean that moves is a shift, a
    # sigma that grows is a zigzag on the same line.
    reference_indexes = []
    for target_loop in target_loops:
        loop_segments = [edge_key(target_loop[i], target_loop[(i + 1) % len(target_loop)])
                         for i in range(len(target_loop))]
        reference_indexes.append(BorderIndex(input_vertices, loop_segments))
    loop_rows = []
    loops_without_rim = 0
    per_loop_output = 0.0
    per_loop_reference = 0.0
    for output_loop in output_loops:
        votes = {}
        for i in range(len(output_loop)):
            a = output_loop[i]
            b = output_loop[(i + 1) % len(output_loop)]
            pa, pb = output_vertices[a], output_vertices[b]
            midpoint = ((pa[0] + pb[0]) * 0.5, (pa[1] + pb[1]) * 0.5, (pa[2] + pb[2]) * 0.5)
            _distance, segment_index, _closest = border.nearest(midpoint)
            rim = -1 if None == segment_index else rim_of_segment[segment_index]
            votes[rim] = votes.get(rim, 0) + 1
        best_rim = max(votes, key=lambda key: (votes[key], key))
        if best_rim < 0:
            # Every edge of this loop was too far from the border to be assigned to a
            # rim.  Skipping is the honest answer; indexing with -1 would silently pair
            # the loop with the last rim in the file.
            loops_without_rim += 1
            continue
        rim_index = best_rim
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
                segment = loop_index.segments[segment_index]
                normal = normal_of_segment.get(edge_key(*segment))
                if normal is None:
                    # A --simplify-target chord joins two border vertices that are not
                    # neighbours in the file, so it has no face of its own: borrow the
                    # normal of the nearest raw border segment instead of reporting a
                    # silent zero sign.
                    _raw_distance, raw_index, _raw_closest = border.nearest(point)
                    normal = reference_normals[raw_index] if None != raw_index else (0.0, 0.0, 0.0)
                offsets.append(signed_perpendicular_offset(point, closest,
                    tangent_at(input_vertices, segment), normal))
        # Hausdorff both ways: one direction alone calls a staircase "close".
        backward = [output_index.nearest(point)[0] for point in reference_samples]
        hausdorff = max(max(forward), max(backward))
        offset_mean = (sum(offsets) / len(offsets)) if offsets else 0.0
        offset_sigma = (math.sqrt(sum((o - offset_mean) ** 2 for o in offsets) / len(offsets))) if offsets else 0.0
        per_loop_output += output_length
        per_loop_reference += reference_length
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
            "signed_offset_in_output_edges": offset_mean / mean_output_edge,
            "signed_offset_sigma_in_output_edges": offset_sigma / mean_output_edge,
            # Deprecated aliases: same numbers, old names.  Before this change they were
            # the UNSIGNED distance under a name that promised a sign; keeping the keys
            # means an old reader gets a number instead of a KeyError, and the
            # "deprecated_fields" block says what changed.
            "mean_normal_offset_in_output_edges": offset_mean / mean_output_edge,
            "normal_offset_sigma_in_output_edges": offset_sigma / mean_output_edge,
        })

    definitions = {
        "perimeter_ratio_total":
            "sum of all output boundary loop lengths over the sum of all input rim lengths. "
            "The numerator only contains the loops the output kept, so a run that sealed "
            "openings mixes 'drawn too long' with 'not drawn at all'; it is a whole-mesh "
            "summary, not per-opening fidelity.",
        "perimeter_ratio_matched":
            "each output boundary edge is assigned to the rim of the nearest input border "
            "segment; assigned lengths are summed and divided by the sum of those rims' "
            "lengths (edge assignment, one rim per edge).",
        "perimeter_ratio_per_loop":
            "each output loop is paired with the rim owning the majority of its edges; loop "
            "lengths are summed and divided by the sum of those rims' lengths (majority "
            "vote, one rim per loop).",
        "perimeter_ratio_unsimplified":
            "perimeter_ratio_total computed against the raw input border, whatever "
            "--simplify-target is set to.",
        "loop_walk_count":
            "boundary loops found by walking the border graph; a vertex where two rims touch "
            "splits the walk, so this is the number of walks, not of openings.",
        "boundary_component_count":
            "connected components of the border graph; two rims sharing one vertex are one "
            "component.  Quote this next to loop_walk_count for 'the openings were conserved'.",
        "signed_offset_in_output_edges":
            "mean of the border-perpendicular offset projected on the input face normal at "
            "the closest border point: positive = outside the border surface, negative = "
            "inside.  Its sigma is the zig-zag on top of that shift.",
        "weld":
            "positions are merged before anything is measured (exact: bit-identical; 1e-6: "
            "within 1e-6 of the bounding-box diagonal; none: as written, with a warning).",
    }
    deprecated_fields = {
        "output_boundary_loops": "kept as an alias of loop_walk_count; quote boundary_component_count too",
        "reference_boundary_loops": "kept as an alias of the input's walk count",
        "mean_normal_offset_in_output_edges": "alias of signed_offset_in_output_edges; the old "
                                              "name carried an unsigned distance despite promising a sign",
        "normal_offset_sigma_in_output_edges": "alias of signed_offset_sigma_in_output_edges",
    }

    return {
        "input": input_path,
        "output": output_path,
        "closed_input": False,
        "weld": weld_mode,
        "weld_input": weld_input_mode,
        "weld_report": weld_report,
        "reference_boundary_edges": len(reference_segments),
        "reference_boundary_loops": reference_walk_count,
        "reference_loop_walk_count": reference_walk_count,
        "reference_boundary_component_count": reference_component_count,
        "reference_perimeter": raw_reference_perimeter,
        "simplify_tolerance": tolerance,
        "target_perimeter": target_perimeter,
        "target_boundary_edges": sum(len(loop) for loop in target_loops),
        "output_boundary_edges": len(output_segments),
        "output_boundary_loops": walk_count,
        "loop_walk_count": walk_count,
        "boundary_component_count": component_count_value,
        "unassigned_output_edges": unassigned_edges,
        "loops_without_rim": loops_without_rim,
        "output_perimeter": output_perimeter,
        "mean_output_edge": mean_output_edge,
        "perimeter_ratio_total": output_perimeter / target_perimeter if target_perimeter > 0.0 else 0.0,
        "perimeter_ratio_unsimplified": (output_perimeter / raw_reference_perimeter
                                         if raw_reference_perimeter > 0.0 else 0.0),
        "perimeter_ratio_matched": matched_output / matched_reference if matched_reference > 0.0 else 0.0,
        "perimeter_ratio_per_loop": (per_loop_output / per_loop_reference
                                     if per_loop_reference > 0.0 else 0.0),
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
        "definitions": definitions,
        "deprecated_fields": deprecated_fields,
    }


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--input", required=True, help="the asset handed to the remesher")
    parser.add_argument("--output", required=True, help="the quad OBJ it produced")
    parser.add_argument("--samples", type=int, default=512, help="resamples per loop")
    parser.add_argument("--weld", choices=("exact", "1e-6", "none"), default="exact",
                        help="merge duplicate positions of the OUTPUT before measuring "
                             "(default exact); none keeps the file as written and warns")
    parser.add_argument("--weld-input", choices=("none", "exact", "1e-6"), default="none",
                        help="also weld the INPUT (default none: the remesher reads seam "
                             "duplicates as real border edges, and merging them removes the "
                             "border the output actually follows)")
    parser.add_argument("--simplify-target", action="store_true",
                        help="douglas-peucker the input border at --simplify-tolerance "
                             "output edges before measuring, so the target is the border "
                             "the quads could have followed")
    parser.add_argument("--simplify-tolerance", type=float, default=0.5,
                        help="douglas-peucker tolerance in output edge lengths (default 0.5)")
    parser.add_argument("--json", help="write the measurement here")
    args = parser.parse_args(argv)

    try:
        result = measure(args.input, args.output, max(8, args.samples),
                         args.simplify_tolerance if args.simplify_target else None,
                         args.weld, args.weld_input)
    except (UnsupportedPrimitive, GltfError) as problem:
        print("boundary_fidelity: %s" % problem, file=sys.stderr)
        return 2

    if args.json:
        with open(args.json, "w") as handle:
            json.dump(result, handle, indent=2)
    if result.get("closed_input") or not result.get("output_boundary_edges"):
        print("%-34s %s" % (os.path.basename(args.output), result.get("note", "no boundary")))
        return 0
    target_note = ""
    if args.simplify_target:
        target_note = "  [target: %d -> %d border edges at %.3f output edges]" % (
            result["reference_boundary_edges"], result["target_boundary_edges"],
            result["simplify_tolerance"] / result["mean_output_edge"])
    weld_note = ""
    merged = result["weld_report"].get("output_merged_vertices", 0)
    if merged:
        weld_note += "  [welded %d output vertex position(s)]" % merged
    merged_input = result["weld_report"].get("input_merged_vertices", 0)
    if merged_input:
        weld_note += "  [welded %d input vertex position(s)]" % merged_input
    print("%-30s edges=%4d  loops=%2d walk / %2d comp  perimeter=%8.5f  "
          "(total %5.3fx, matched %5.3fx, per-loop %5.3fx, unsimplified %5.3fx)%s%s"
          "  dist/edge p50=%4.2f p95=%4.2f max=%4.2f" % (
              os.path.basename(args.output),
              result["output_boundary_edges"], result["loop_walk_count"],
              result["boundary_component_count"],
              result["output_perimeter"], result["perimeter_ratio_total"],
              result["perimeter_ratio_matched"], result["perimeter_ratio_per_loop"],
              result["perimeter_ratio_unsimplified"], target_note, weld_note,
              result["distance_in_output_edges"]["p50"],
              result["distance_in_output_edges"]["p95"],
              result["distance_in_output_edges"]["max"]))
    if result["loops_without_rim"] or result["unassigned_output_edges"]:
        print("    %d loop(s) and %d edge(s) could not be assigned to a rim (skipped, not guessed)"
              % (result["loops_without_rim"], result["unassigned_output_edges"]))
    for row in result["loops"]:
        print("    loop %4d edges -> rim %-4d  ratio=%5.2f  hausdorff=%5.2f edges  "
              "signed offset=%+5.2f  sigma=%5.2f edges" % (
                  row["output_loop_edges"], row["rim"],
                  row["perimeter_ratio"], row["hausdorff_in_output_edges"],
                  row["signed_offset_in_output_edges"],
                  row["signed_offset_sigma_in_output_edges"]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
