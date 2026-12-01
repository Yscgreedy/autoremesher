#!/usr/bin/env python3
"""Read a GLB written by autoremesher and print the polygon list it carries.

glTF 2.0 has no quad primitive, so a stock importer shows triangles.  The writer
keeps the exact faces in the mesh extras (AR_quads: one accessor of per-face
corner counts, one of concatenated corner indices) over the same corner-expanded
vertex list as POSITION.  This reader rebuilds that list, so the quad share of a
.glb can be compared against the .obj it came from instead of guessed from the
triangle count.

Usage:
  python tools/glb_quads.py MODEL.glb                 # face/quad census
  python tools/glb_quads.py MODEL.glb --compare MODEL.obj
"""

from collections import Counter
import json
import struct
import sys


_SCALAR_FORMATS = {5121: "B", 5123: "H", 5125: "I"}


def read_glb(path):
    with open(path, "rb") as handle:
        data = handle.read()
    magic, version, length = struct.unpack_from("<4sII", data, 0)
    if magic != b"glTF" or version != 2:
        raise SystemExit("%s is not a glTF 2.0 container" % path)
    offset = 12
    json_chunk = None
    binary_chunk = None
    while offset < length:
        chunk_length, chunk_type = struct.unpack_from("<I4s", data, offset)
        payload = data[offset + 8:offset + 8 + chunk_length]
        if chunk_type == b"JSON":
            json_chunk = json.loads(payload.decode("utf-8"))
        elif chunk_type == b"BIN\x00":
            binary_chunk = payload
        offset += 8 + chunk_length
    if json_chunk is None or binary_chunk is None:
        raise SystemExit("%s has no JSON or BIN chunk" % path)
    return json_chunk, binary_chunk


def accessor_values(document, binary, index):
    accessor = document["accessors"][index]
    view = document["bufferViews"][accessor["bufferView"]]
    component_type = accessor["componentType"]
    if component_type not in _SCALAR_FORMATS:
        raise SystemExit("accessor %d is not an unsigned integer scalar (%s)" % (index, component_type))
    if accessor["type"] != "SCALAR":
        raise SystemExit("accessor %d is not SCALAR" % index)
    stride = view.get("byteStride", struct.calcsize("<" + _SCALAR_FORMATS[component_type]))
    start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
    count = accessor["count"]
    fmt = "<" + _SCALAR_FORMATS[component_type]
    if stride == struct.calcsize(fmt):
        return list(struct.unpack_from("<%d%s" % (count, _SCALAR_FORMATS[component_type]), binary, start))
    return [struct.unpack_from(fmt, binary, start + i * stride)[0] for i in range(count)]


def accessor_vec3(document, binary, index):
    accessor = document["accessors"][index]
    view = document["bufferViews"][accessor["bufferView"]]
    if accessor["componentType"] != 5126 or accessor["type"] != "VEC3":
        raise SystemExit("accessor %d is not FLOAT VEC3" % index)
    stride = view.get("byteStride", 12)
    start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
    count = accessor["count"]
    return [struct.unpack_from("<3f", binary, start + i * stride) for i in range(count)]


def glb_mesh_data(path):
    document, binary = read_glb(path)
    target_mesh = None
    quad_block = None
    for mesh in document.get("meshes", []):
        extras = mesh.get("extras") or {}
        if "AR_quads" in extras:
            target_mesh = mesh
            quad_block = extras["AR_quads"]
            break
    if quad_block is None:
        raise SystemExit("%s carries no AR_quads block (was it written by --output-format glb?)" % path)
    sizes = accessor_values(document, binary, quad_block["faceSizesAccessor"])
    corners = accessor_values(document, binary, quad_block["faceCornersAccessor"])
    faces = []
    cursor = 0
    for size in sizes:
        faces.append(corners[cursor:cursor + size])
        cursor += size
    if cursor != len(corners):
        raise SystemExit("AR_quads is inconsistent: %d corners for %d faces" % (cursor, len(sizes)))

    primitives = target_mesh.get("primitives") or []
    if not primitives or "POSITION" not in (primitives[0].get("attributes") or {}):
        raise SystemExit("%s mesh carrying AR_quads has no POSITION attribute" % path)
    positions = accessor_vec3(document, binary, primitives[0]["attributes"]["POSITION"])

    # Verify AR_quads and primitive triangle indices refer to the same vertex
    # positions (guards against permuting POSITION without indices or AR_quads).
    quad_triangles = Counter()
    for face in faces:
        for k in range(1, len(face) - 1):
            a, b, c = face[0], face[k], face[k + 1]
            if a == b or b == c or a == c:
                continue
            quad_triangles[tuple(sorted((positions[a], positions[b], positions[c])))] += 1

    prim_triangles = Counter()
    have_indices = False
    for primitive in primitives:
        if "indices" not in primitive:
            continue
        have_indices = True
        prim_pos = accessor_vec3(document, binary, primitive["attributes"]["POSITION"])
        indices = accessor_values(document, binary, primitive["indices"])
        for i in range(0, len(indices) - 2, 3):
            a, b, c = indices[i], indices[i + 1], indices[i + 2]
            prim_triangles[tuple(sorted((prim_pos[a], prim_pos[b], prim_pos[c])))] += 1

    if have_indices and quad_triangles != prim_triangles:
        raise SystemExit("%s: AR_quads corner positions do not match primitive triangle indices" % path)
    return faces, positions, quad_block


def glb_faces(path):
    faces, _, quad_block = glb_mesh_data(path)
    return faces, quad_block


def obj_mesh(path):
    vertices = []
    faces = []
    with open(path, "r", errors="replace") as handle:
        for line in handle:
            if line.startswith("v "):
                parts = line.split()
                vertices.append((float(parts[1]), float(parts[2]), float(parts[3])))
            elif line.startswith("f "):
                faces.append([int(token.split("/")[0]) for token in line.split()[1:]])
    return vertices, faces


def obj_faces(path):
    _, faces = obj_mesh(path)
    return faces


def _positions_match(glb_faces_list, glb_positions, obj_faces_list, obj_vertices):
    if len(glb_faces_list) != len(obj_faces_list):
        return False
    for gface, oface in zip(glb_faces_list, obj_faces_list):
        if len(gface) != len(oface):
            return False
        g_corners = sorted(glb_positions[idx] for idx in gface)
        o_corners = sorted(obj_vertices[idx - 1 if idx > 0 else idx] for idx in oface)
        for gp, op in zip(g_corners, o_corners):
            for gv, ov in zip(gp, op):
                tol = max(1e-4, 1e-5 * max(abs(gv), abs(ov)))
                if abs(gv - ov) > tol:
                    return False
    return True


def census(faces):
    quads = sum(1 for face in faces if len(face) == 4)
    tris = sum(1 for face in faces if len(face) == 3)
    other = len(faces) - quads - tris
    share = 100.0 * quads / len(faces) if faces else 0.0
    return quads, tris, other, share


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    glb = sys.argv[1]
    faces, glb_positions, block = glb_mesh_data(glb)
    quads, tris, other, share = census(faces)
    print("glb   : %s" % glb)
    print("faces : %d (quads %d, triangles %d, other %d)" % (len(faces), quads, tris, other))
    print("quads : %.4f%%" % share)
    print("block : %s" % json.dumps({k: v for k, v in block.items() if k != "note"}))
    if "--compare" in sys.argv:
        obj = sys.argv[sys.argv.index("--compare") + 1]
        obj_vertices, obj_faces_list = obj_mesh(obj)
        oq, ot, oo, oshare = census(obj_faces_list)
        print("obj   : %s" % obj)
        print("faces : %d (quads %d, triangles %d, other %d)" % (len(obj_faces_list), oq, ot, oo))
        print("quads : %.4f%%" % oshare)
        same_sizes = [len(face) for face in faces] == [len(face) for face in obj_faces_list]
        same_positions = same_sizes and _positions_match(faces, glb_positions, obj_faces_list, obj_vertices)
        print("delta : %.4f pp (quad share), face list identical: %s, positions identical: %s"
              % (share - oshare, "yes" if same_sizes else "no", "yes" if same_positions else "no"))
        if abs(share - oshare) > 0.1:
            raise SystemExit("quad share differs by more than 0.1 percentage points")
        if not same_positions:
            raise SystemExit("face corner positions differ between GLB and OBJ")


if __name__ == "__main__":
    main()
