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

import json
import struct
import sys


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
    if accessor["componentType"] != 5125:
        raise SystemExit("accessor %d is not UNSIGNED_INT" % index)
    if accessor["type"] != "SCALAR":
        raise SystemExit("accessor %d is not SCALAR" % index)
    start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
    count = accessor["count"]
    return list(struct.unpack_from("<%dI" % count, binary, start))


def glb_faces(path):
    document, binary = read_glb(path)
    quad_block = None
    for mesh in document.get("meshes", []):
        extras = mesh.get("extras") or {}
        if "AR_quads" in extras:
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
    return faces, quad_block


def obj_faces(path):
    faces = []
    with open(path, "r", errors="replace") as handle:
        for line in handle:
            if line.startswith("f "):
                faces.append([int(token.split("/")[0]) for token in line.split()[1:]])
    return faces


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
    faces, block = glb_faces(glb)
    quads, tris, other, share = census(faces)
    print("glb   : %s" % glb)
    print("faces : %d (quads %d, triangles %d, other %d)" % (len(faces), quads, tris, other))
    print("quads : %.4f%%" % share)
    print("block : %s" % json.dumps({k: v for k, v in block.items() if k != "note"}))
    if "--compare" in sys.argv:
        obj = sys.argv[sys.argv.index("--compare") + 1]
        obj_faces_list = obj_faces(obj)
        oq, ot, oo, oshare = census(obj_faces_list)
        print("obj   : %s" % obj)
        print("faces : %d (quads %d, triangles %d, other %d)" % (len(obj_faces_list), oq, ot, oo))
        print("quads : %.4f%%" % oshare)
        same_sizes = [len(face) for face in faces] == [len(face) for face in obj_faces_list]
        print("delta : %.4f pp (quad share), face list identical: %s"
              % (share - oshare, "yes" if same_sizes else "no"))
        if abs(share - oshare) > 0.1:
            raise SystemExit("quad share differs by more than 0.1 percentage points")


if __name__ == "__main__":
    main()
