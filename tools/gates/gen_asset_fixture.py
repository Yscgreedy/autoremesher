#!/usr/bin/env python3
"""End-to-end asset gates: build a fixture, remesh it with the real CLI, assert preservation.

Every check below builds its own glTF/OBJ fixture in memory, runs the built binary
on it, and asserts on the file that came back; a GLB product is handed to
tools/asset_preservation_gate.py for the structural verdict.  Keeping the fixture
generation and the assertions in separate programs is deliberate: the gate must
not trust the code it is measuring.
"""

import argparse
import concurrent.futures
import hashlib
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import traceback
import zlib


def _ensure_sys_path(path):
    if path not in sys.path:
        sys.path.insert(0, path)


def run(command, description):
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        print("FAIL: %s (exit %d)" % (description, result.returncode))
        if result.stdout:
            print(result.stdout)
        if result.stderr:
            print(result.stderr)
        return False
    return True


def _glb_mesh_positions_and_faces(path):
    """POSITION triples plus the AR_quads face list expanded to positions.

    Rebuilt here instead of imported so the assertion below does not depend on the
    reader it is meant to check; the fields are the ones the writer documents
    (mesh.extras.AR_quads.faceSizesAccessor / faceCornersAccessor over POSITION).
    """
    with open(path, "rb") as handle:
        data = handle.read()
    magic, version, length = struct.unpack_from("<4sII", data, 0)
    if magic != b"glTF" or version != 2:
        raise SystemExit("%s is not a glTF 2.0 container" % path)
    offset, document, binary = 12, None, b""
    while offset < length:
        size, kind = struct.unpack_from("<I4s", data, offset)
        payload = data[offset + 8:offset + 8 + size]
        if kind == b"JSON":
            document = json.loads(payload.decode("utf-8").rstrip(" \x00"))
        elif kind == b"BIN\x00":
            binary = payload
        offset += 8 + size
    if document is None:
        raise SystemExit("%s has no JSON chunk" % path)

    def values(index):
        entry = document["accessors"][index]
        view = document["bufferViews"][entry["bufferView"]]
        code = {5125: "I", 5126: "f", 5123: "H"}[entry["componentType"]]
        components = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}[entry["type"]]
        start = view.get("byteOffset", 0) + entry.get("byteOffset", 0)
        stride = view.get("byteStride", struct.calcsize("<" + code) * components)
        out = []
        for i in range(entry["count"]):
            out.extend(struct.unpack_from("<" + code * components, binary, start + i * stride))
        return out

    mesh = next(m for m in document.get("meshes", []) if "AR_quads" in (m.get("extras") or {}))
    block = mesh["extras"]["AR_quads"]
    sizes = values(block["faceSizesAccessor"])
    corners = values(block["faceCornersAccessor"])
    positions = values(mesh["primitives"][0]["attributes"]["POSITION"])
    triples = [tuple(positions[i:i + 3]) for i in range(0, len(positions), 3)]
    faces, cursor = [], 0
    for size in sizes:
        faces.append([triples[c] for c in corners[cursor:cursor + size]])
        cursor += size
    indices = []
    for primitive in mesh["primitives"]:
        if "indices" in primitive:
            indices.extend(values(primitive["indices"]))
    return faces, indices


def _acmr16(indices):
    """Average cache misses per triangle under a 16-entry FIFO vertex cache."""
    cache, misses = [], 0
    for vertex in indices:
        if vertex in cache:
            cache.remove(vertex)
            cache.append(vertex)
            continue
        misses += 1
        cache.append(vertex)
        if len(cache) > 16:
            cache.pop(0)
    return misses / (len(indices) / 3.0) if indices else 0.0


def check_vertex_reorder(fixture, exe, workdir):
    """The M13 export reorder must permute only: same faces, same positions.

    Two runs of the same input, one with the vertex cache / fetch passes turned off
    (AUTO_REMESH_NO_VERTEX_CACHE / AUTO_REMESH_NO_VERTEX_FETCH) and one with them
    on, are compared face by face on the *sorted* corner positions.  Sorting makes
    the comparison independent of the vertex ids the reorder is allowed to move,
    while a corner that names the wrong vertex (the failure mode this guards: an
    index list that was not remapped with the vertex streams) still shows up.
    The same two files are measured for ACMR16, so the speed claim in the report is
    a number this gate prints rather than one a reader has to trust.
    """
    plain = os.path.join(workdir, "reorder_off.glb")
    ordered_obj = os.path.join(workdir, "reorder_on.obj")
    ordered = os.path.join(workdir, "reorder_on.glb")
    off = dict(os.environ)
    off["AUTO_REMESH_NO_VERTEX_CACHE"] = "1"
    off["AUTO_REMESH_NO_VERTEX_FETCH"] = "1"
    for cmd, environment, label in (
        ([exe, "--input", fixture, "--output", plain, "--target-quads", "60", "--quiet"],
         off, "with the reorder off"),
        ([exe, "--input", fixture, "--output", ordered_obj, "--output-format", "both",
          "--target-quads", "60", "--quiet"],
         os.environ, "with the reorder on"),
    ):
        finished = subprocess.run(cmd, capture_output=True, text=True, env=environment)
        if finished.returncode != 0:
            print("FAIL: remesh %s (exit %d)" % (label, finished.returncode))
            if finished.stderr:
                print(finished.stderr)
            return False
    try:
        plain_faces, plain_indices = _glb_mesh_positions_and_faces(plain)
        ordered_faces, ordered_indices = _glb_mesh_positions_and_faces(ordered)
    except SystemExit as error:
        print("FAIL: %s" % error)
        return False
    if len(plain_faces) != len(ordered_faces):
        print("FAIL: the reorder changed the face count: %d -> %d"
              % (len(plain_faces), len(ordered_faces)))
        return False
    for face_index, (before, after) in enumerate(zip(plain_faces, ordered_faces)):
        if sorted(before) != sorted(after):
            print("FAIL: face %d names different positions with the reorder on: %r != %r"
                  % (face_index, before, after))
            return False
    plain_acmr = _acmr16(plain_indices)
    ordered_acmr = _acmr16(ordered_indices)
    print("reorder: %d faces, positions identical face by face (sorted corner multiset)"
          % len(plain_faces))
    print("reorder: ACMR16 %.3f -> %.3f (%d index slots differ)"
          % (plain_acmr, ordered_acmr,
             sum(1 for a, b in zip(plain_indices, ordered_indices) if a != b)))
    if plain_acmr < 0.05:
        print("FAIL: the fixture has no cache pressure to measure (ACMR16 %.3f)" % plain_acmr)
        return False
    if ordered_acmr >= plain_acmr * 0.9:
        print("FAIL: the reorder did not lower ACMR16 (%.3f -> %.3f, expected below %.3f)"
              % (plain_acmr, ordered_acmr, plain_acmr * 0.9))
        return False

    # Positive check: glb_quads.py --compare verifies both face sizes and
    # corner positions against the sibling OBJ on the multi-material + skinned GLB.
    tools_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    glb_quads_tool = os.path.join(tools_dir, "glb_quads.py")
    gate_tool = os.path.join(tools_dir, "asset_preservation_gate.py")
    good_compare = subprocess.run([sys.executable, glb_quads_tool, ordered, "--compare", ordered_obj],
                                  capture_output=True, text=True)
    if good_compare.returncode != 0 or "positions identical: yes" not in good_compare.stdout:
        print("FAIL: glb_quads.py --compare failed on multi-material + skinned reorder_on.glb")
        print(good_compare.stdout)
        print(good_compare.stderr)
        return False

    # Negative checks: A) swaps POSITION only, B) permutes indices out of sync;
    # each mutation has to be rejected by the reader it breaks.
    from asset_preservation_gate import read_glb
    doc, bin_data = read_glb(ordered)
    pos_acc_idx = doc["meshes"][0]["primitives"][0]["attributes"]["POSITION"]
    pos_acc = doc["accessors"][pos_acc_idx]
    pos_view = doc["bufferViews"][pos_acc["bufferView"]]
    pos_start = pos_view.get("byteOffset", 0) + pos_acc.get("byteOffset", 0)
    pos_count = pos_acc["count"]
    stride = pos_view.get("byteStride", 12)
    if pos_count < 2:
        print("FAIL: expected >= 2 vertices in reorder negative fixture")
        return False
    p0 = struct.unpack_from("<3f", bin_data, pos_start)
    other_idx = next((i for i in range(1, pos_count)
                      if struct.unpack_from("<3f", bin_data, pos_start + i * stride) != p0), None)
    if other_idx is None:
        print("FAIL: could not find two distinct vertex positions in reorder negative fixture")
        return False

    def write_mutated_glb(out_path, mutated_bin):
        payload = json.dumps(doc, separators=(",", ":")).encode()
        while len(payload) % 4:
            payload += b" "
        buf = bytearray(mutated_bin)
        while len(buf) % 4:
            buf.append(0)
        total = 12 + 8 + len(payload) + 8 + len(buf)
        with open(out_path, "wb") as handle:
            handle.write(b"glTF")
            handle.write(struct.pack("<II", 2, total))
            handle.write(struct.pack("<I", len(payload)))
            handle.write(b"JSON")
            handle.write(payload)
            handle.write(struct.pack("<I", len(buf)))
            handle.write(b"BIN\x00")
            handle.write(buf)

    # A) Swap two distinct positions in POSITION without updating indices/AR_quads.
    broken_pos = os.path.join(workdir, "reorder_broken_pos.glb")
    mutated_pos = bytearray(bin_data)
    v0 = bytes(mutated_pos[pos_start:pos_start + 12])
    v_other = bytes(mutated_pos[pos_start + other_idx * stride:pos_start + other_idx * stride + 12])
    mutated_pos[pos_start:pos_start + 12] = v_other
    mutated_pos[pos_start + other_idx * stride:pos_start + other_idx * stride + 12] = v0
    write_mutated_glb(broken_pos, mutated_pos)
    probe_pos = subprocess.run([sys.executable, glb_quads_tool, broken_pos, "--compare", ordered_obj],
                               capture_output=True, text=True)
    if probe_pos.returncode == 0:
        print("FAIL: glb_quads.py --compare accepted permuted POSITION with un-remapped indices")
        return False

    # B) Permute primitive 0's index buffer out of sync with POSITION/AR_quads.
    broken_idx = os.path.join(workdir, "reorder_broken_idx.glb")
    mutated_idx = bytearray(bin_data)
    idx_acc_idx = doc["meshes"][0]["primitives"][0]["indices"]
    idx_acc = doc["accessors"][idx_acc_idx]
    idx_view = doc["bufferViews"][idx_acc["bufferView"]]
    idx_start = idx_view.get("byteOffset", 0) + idx_acc.get("byteOffset", 0)
    idx_fmt = {5121: "<B", 5123: "<H", 5125: "<I"}[idx_acc["componentType"]]
    idx_size = struct.calcsize(idx_fmt)
    idx_stride = idx_view.get("byteStride", idx_size)
    for slot in range(idx_acc["count"]):
        cur = struct.unpack_from(idx_fmt, mutated_idx, idx_start + slot * idx_stride)[0]
        struct.pack_into(idx_fmt, mutated_idx, idx_start + slot * idx_stride, (cur + 1) % pos_count)
    write_mutated_glb(broken_idx, mutated_idx)
    for label, cmd in (
        ("glb_quads.py", [sys.executable, glb_quads_tool, broken_idx]),
        ("asset_preservation_gate.py", [sys.executable, gate_tool, "--output", broken_idx]),
    ):
        probe = subprocess.run(cmd, capture_output=True, text=True)
        if probe.returncode == 0:
            print("FAIL: %s accepted a GLB whose primitive indices disagree with AR_quads" % label)
            return False
    return True


def write_extra_node(source, target):
    """Append a second node referencing mesh 0, keeping the rig and animation."""
    _ensure_sys_path(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from asset_preservation_gate import read_glb
    document, binary = read_glb(source)
    document["nodes"].append({"name": "Prop", "mesh": 0, "translation": [5.0, 0.0, 0.0]})
    document["scenes"][0]["nodes"].append(len(document["nodes"]) - 1)
    payload = json.dumps(document, separators=(",", ":")).encode()
    while len(payload) % 4:
        payload += b" "
    binary = bytearray(binary)
    while len(binary) % 4:
        binary.append(0)
    total = 12 + 8 + len(payload) + 8 + len(binary)
    with open(target, "wb") as handle:
        handle.write(b"glTF")
        handle.write(struct.pack("<II", 2, total))
        handle.write(struct.pack("<I", len(payload)))
        handle.write(b"JSON")
        handle.write(payload)
        handle.write(struct.pack("<I", len(binary)))
        handle.write(b"BIN\x00")
        handle.write(binary)



def write_color_and_morph_fixture(source, target):
    """Add normalized UNSIGNED_BYTE COLOR_0 and 2 morph targets + weights/animation."""
    _ensure_sys_path(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from asset_preservation_gate import read_glb
    document, binary = read_glb(source)
    binary = bytearray(binary)

    def append_view(raw_bytes, target_code=34962):
        while len(binary) % 4:
            binary.append(0)
        offset = len(binary)
        binary.extend(raw_bytes)
        idx = len(document["bufferViews"])
        view = {"buffer": 0, "byteOffset": offset, "byteLength": len(raw_bytes)}
        if target_code:
            view["target"] = target_code
        document["bufferViews"].append(view)
        return idx

    def append_acc(view_idx, comp_type, acc_type, count, normalized=False, mins=None, maxs=None):
        idx = len(document["accessors"])
        acc = {"bufferView": view_idx, "componentType": comp_type, "type": acc_type, "count": count}
        if normalized:
            acc["normalized"] = True
        if mins is not None and maxs is not None:
            acc["min"] = mins
            acc["max"] = maxs
        document["accessors"].append(acc)
        return idx

    mesh = document["meshes"][0]
    for primitive in mesh["primitives"]:
        pos_idx = primitive["attributes"]["POSITION"]
        vcount = document["accessors"][pos_idx]["count"]
        # COLOR_0: UNSIGNED_BYTE normalized VEC4 gradient
        color_bytes = bytearray()
        for i in range(vcount):
            r = int(round(255.0 * i / max(1, vcount - 1)))
            g = 255 - r
            color_bytes.extend([r, g, 128, 255])
        c_view = append_view(bytes(color_bytes))
        c_acc = append_acc(c_view, 5121, "VEC4", vcount, normalized=True)
        primitive["attributes"]["COLOR_0"] = c_acc

        # Two morph targets: Smile (+Y shift) and Puff (+X/+Z shift)
        targets = []
        for dx, dy, dz in ((0.0, 0.15, 0.0), (0.08, 0.0, 0.08)):
            deltas = []
            for i in range(vcount):
                scale = (i + 1) / float(vcount)
                deltas.extend([dx * scale, dy * scale, dz * scale])
            xs = deltas[0::3]
            ys = deltas[1::3]
            zs = deltas[2::3]
            t_view = append_view(struct.pack("<%df" % len(deltas), *deltas))
            t_acc = append_acc(t_view, 5126, "VEC3", vcount,
                               mins=[min(xs), min(ys), min(zs)],
                               maxs=[max(xs), max(ys), max(zs)])
            targets.append({"POSITION": t_acc})
        primitive["targets"] = targets

    mesh["weights"] = [0.25, 0.75]
    mesh.setdefault("extras", {})["targetNames"] = ["Smile", "Puff"]

    # Add a weights animation channel to verify animations targeting weights survive.
    t_view = append_view(struct.pack("<2f", 0.0, 1.0), target_code=0)
    t_acc = append_acc(t_view, 5126, "SCALAR", 2, mins=[0.0], maxs=[1.0])
    w_view = append_view(struct.pack("<4f", 0.0, 0.0, 1.0, 0.5), target_code=0)
    w_acc = append_acc(w_view, 5126, "SCALAR", 4)
    anim = document["animations"][0]
    sampler_idx = len(anim["samplers"])
    anim["samplers"].append({"input": t_acc, "interpolation": "LINEAR", "output": w_acc})
    mesh_node = next(i for i, n in enumerate(document["nodes"]) if n.get("mesh") == 0)
    anim["channels"].append({"sampler": sampler_idx, "target": {"node": mesh_node, "path": "weights"}})

    while len(binary) % 4:
        binary.append(0)
    document["buffers"][0]["byteLength"] = len(binary)
    payload = json.dumps(document, separators=(",", ":")).encode()
    while len(payload) % 4:
        payload += b" "
    total = 12 + 8 + len(payload) + 8 + len(binary)
    with open(target, "wb") as handle:
        handle.write(b"glTF")
        handle.write(struct.pack("<II", 2, total))
        handle.write(struct.pack("<I", len(payload)))
        handle.write(b"JSON")
        handle.write(payload)
        handle.write(struct.pack("<I", len(binary)))
        handle.write(b"BIN\x00")
        handle.write(binary)


def png_chunk(kind, payload):
    return (struct.pack(">I", len(payload)) + kind + payload
            + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))


def make_png(width, height, pixel):
    """RGBA8 PNG from a pixel(x, y) -> (r, g, b, a) callable."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            rows += bytes(pixel(x, y))
    return (b"\x89PNG\r\n\x1a\n"
            + png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + png_chunk(b"IDAT", zlib.compress(bytes(rows), 9))
            + png_chunk(b"IEND", b""))


def read_png_rgba(data):
    """Decode the RGBA8 PNG stb_image_write produces (all five filter types)."""
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ValueError("not a PNG")
    offset = 8
    width = height = None
    compressed = bytearray()
    while offset + 8 <= len(data):
        length = struct.unpack(">I", data[offset:offset + 4])[0]
        kind = data[offset + 4:offset + 8]
        payload = data[offset + 8:offset + 8 + length]
        offset += 12 + length
        if kind == b"IHDR":
            width, height, depth, colour, _compression, _filter, interlace = struct.unpack(">IIBBBBB", payload)
            if depth != 8 or colour != 6 or interlace != 0:
                raise ValueError("unsupported PNG (depth=%d colour=%d interlace=%d)"
                                 % (depth, colour, interlace))
        elif kind == b"IDAT":
            compressed += payload
        elif kind == b"IEND":
            break
    if width is None:
        raise ValueError("PNG has no IHDR")
    raw = zlib.decompress(bytes(compressed))
    stride = width * 4
    previous = bytearray(stride)
    pixels = bytearray()
    position = 0
    for _row in range(height):
        filter_type = raw[position]
        position += 1
        line = bytearray(raw[position:position + stride])
        position += stride
        for index in range(stride):
            left = line[index - 4] if index >= 4 else 0
            up = previous[index]
            corner = previous[index - 4] if index >= 4 else 0
            if filter_type == 1:
                line[index] = (line[index] + left) & 0xFF
            elif filter_type == 2:
                line[index] = (line[index] + up) & 0xFF
            elif filter_type == 3:
                line[index] = (line[index] + ((left + up) >> 1)) & 0xFF
            elif filter_type == 4:
                estimate = left + up - corner
                distance_left = abs(estimate - left)
                distance_up = abs(estimate - up)
                distance_corner = abs(estimate - corner)
                if distance_left <= distance_up and distance_left <= distance_corner:
                    predictor = left
                elif distance_up <= distance_corner:
                    predictor = up
                else:
                    predictor = corner
                line[index] = (line[index] + predictor) & 0xFF
        pixels += line
        previous = line
    return width, height, bytes(pixels)


def write_texture_channel_fixture(target, metallic_roughness=True):
    """A UV sphere with a black/white checkerboard base colour plus constant
    occlusion and metallicRoughness maps.

    The checkerboard is the sRGB probe: a bake that mixes the four taps as bytes
    lands on 128, one that decodes to light and encodes back lands on 188.  The
    two PBR maps use three different constants (R 64, G 128, B 200), and 200
    appears in no other channel, so every texel that reads 200 in the packed image
    must also carry R == 64 and G == 128 -- that is what proves the three ORM
    channels are written independently.
    """
    tools_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    _ensure_sys_path(os.path.join(tools_dir, "fixtures"))
    from make_glb_fixture import GlbBuilder, write_glb

    builder = GlbBuilder()
    rings, segments = 24, 48
    positions, normals, uvs, indices = [], [], [], []
    for ring in range(rings + 1):
        phi = math.pi * ring / rings
        for segment in range(segments + 1):
            theta = 2.0 * math.pi * segment / segments
            x = math.sin(phi) * math.cos(theta)
            y = math.sin(phi) * math.sin(theta)
            z = math.cos(phi)
            positions += [x, y, z]
            normals += [x, y, z]
            uvs += [segment / segments, 1.0 - ring / rings]
    stride = segments + 1
    for ring in range(rings):
        for segment in range(segments):
            first = ring * stride + segment
            second = first + 1
            third = first + stride + 1
            fourth = first + stride
            # The pole rows collapse to one point; those triangles have no area
            # and the loader refuses them, so they are not emitted.
            if ring != 0:
                indices += [first, second, third]
            if ring != rings - 1:
                indices += [first, third, fourth]

    position_accessor = builder.floats(positions, "VEC3", 3, 34962, bounds=True)
    normal_accessor = builder.floats(normals, "VEC3", 3, 34962)
    uv_accessor = builder.floats(uvs, "VEC2", 2, 34962)
    index_accessor = builder.uints(indices, 5125, "SCALAR", 1, 34963)

    def checker(x, y):
        value = 255 if (x + y) % 2 == 0 else 0
        return (value, value, value, 255)

    def occlusion(_x, _y):
        return (64, 0, 0, 255)

    def metallic_roughness_pixel(_x, _y):
        return (0, 128, 200, 255)

    checker_view = builder.add_view(make_png(64, 64, checker))
    # Deliberately different source sizes: the ORM pack has to resample the
    # smaller slot onto the larger one instead of walking both by the same texel
    # index, which would read G/B from the wrong texel or past the end.
    metallic_roughness_view = builder.add_view(make_png(4, 4, metallic_roughness_pixel))
    occlusion_view = builder.add_view(make_png(8, 8, occlusion))
    emissive_view = builder.add_view(make_png(64, 64, checker))

    pbr = {
        "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
        "metallicFactor": 1.0,
        "roughnessFactor": 1.0,
        "baseColorTexture": {"index": 0},
    }
    if metallic_roughness:
        pbr["metallicRoughnessTexture"] = {"index": 1}

    document = {
        "asset": {"version": "2.0", "generator": "autoremesher texture-channel fixture"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"name": "Probe", "mesh": 0}],
        "meshes": [{
            "name": "ProbeMesh",
            "primitives": [{
                "attributes": {"POSITION": position_accessor, "NORMAL": normal_accessor,
                               "TEXCOORD_0": uv_accessor},
                "indices": index_accessor,
                "material": 0,
                "mode": 4,
            }],
        }],
        "materials": [{
            "name": "Probe",
            "pbrMetallicRoughness": pbr,
            "occlusionTexture": {"index": 2},
            "emissiveTexture": {"index": 3},
            "emissiveFactor": [1.0, 1.0, 1.0],
        }],
        "textures": [{"source": 0, "sampler": 0}, {"source": 1, "sampler": 0},
                     {"source": 2, "sampler": 0}, {"source": 3, "sampler": 0}],
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 10497}],
        "images": [{"bufferView": checker_view, "mimeType": "image/png"},
                   {"bufferView": metallic_roughness_view, "mimeType": "image/png"},
                   {"bufferView": occlusion_view, "mimeType": "image/png"},
                   {"bufferView": emissive_view, "mimeType": "image/png"}],
        "accessors": builder.accessors,
        "bufferViews": builder.views,
        "buffers": [{"byteLength": len(builder.binary)}],
    }
    write_glb(target, document, bytes(builder.binary))


def glb_image_rgba(document, binary, texture_index):
    """(width, height, pixels) of one glTF texture, or None when it is not embedded."""
    textures = document.get("textures") or []
    images = document.get("images") or []
    if texture_index is None or texture_index >= len(textures):
        return None
    image_index = textures[texture_index].get("source")
    if image_index is None or image_index >= len(images):
        return None
    view_index = images[image_index].get("bufferView")
    views = document.get("bufferViews") or []
    if view_index is None or view_index >= len(views):
        return None
    view = views[view_index]
    offset = view.get("byteOffset", 0)
    payload = binary[offset:offset + view["byteLength"]]
    return read_png_rgba(payload)


def channel_stats(pixels, select):
    """(count, mean red, mean green, mean blue) over the selected RGBA pixels."""
    count = 0
    totals = [0, 0, 0]
    for index in range(0, len(pixels), 4):
        red, green, blue = pixels[index], pixels[index + 1], pixels[index + 2]
        if not select(pixels[index + 3], red, green, blue):
            continue
        count += 1
        totals[0] += red
        totals[1] += green
        totals[2] += blue
    if count == 0:
        return 0, 0.0, 0.0, 0.0
    return count, totals[0] / count, totals[1] / count, totals[2] / count


def check_texture_channels(exe, workdir):
    """sRGB mid grey, one ORM texture behind both glTF slots, the
    two standalone channels, and byte-identical output across thread counts."""
    _ensure_sys_path(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from asset_preservation_gate import read_glb

    ok = True
    fixture = os.path.join(workdir, "texture_channels.glb")
    write_texture_channel_fixture(fixture)
    plain = os.path.join(workdir, "channels_plain.glb")
    single = os.path.join(workdir, "channels_t1.glb")
    multi = os.path.join(workdir, "channels_t3.glb")
    base = [exe, "--input", fixture, "--target-quads", "200", "--bake-textures",
            "--bake-res", "512", "--quiet"]
    ok = run(base + ["--output", plain], "bake the texture-channel fixture") and ok
    ok = run(base + ["--bake-orm", "--bake-height", "--bake-id",
                     "--threads", "1", "--output", single], "bake ORM/height/id (--threads 1)") and ok
    ok = run(base + ["--bake-orm", "--bake-height", "--bake-id",
                     "--threads", "3", "--output", multi], "bake ORM/height/id (--threads 3)") and ok
    if not ok:
        return False

    # 1) Opt-in: without the flag the two PBR slots stay two different textures.
    document, binary = read_glb(plain)
    material = document["materials"][0]
    occlusion = (material.get("occlusionTexture") or {}).get("index")
    metallic = ((material.get("pbrMetallicRoughness") or {}).get("metallicRoughnessTexture")
                or {}).get("index")
    if occlusion is None or metallic is None:
        print("FAIL: the plain bake dropped a PBR slot (occlusion=%s metallicRoughness=%s)"
              % (occlusion, metallic))
        ok = False
    elif occlusion == metallic:
        print("FAIL: --bake-orm was not passed, yet occlusionTexture %d == metallicRoughnessTexture %d"
              % (occlusion, metallic))
        ok = False

    # 2) ORM: one texture index behind both slots, three independent channels.
    document, binary = read_glb(single)
    material = document["materials"][0]
    occlusion = (material.get("occlusionTexture") or {}).get("index")
    metallic = ((material.get("pbrMetallicRoughness") or {}).get("metallicRoughnessTexture")
                or {}).get("index")
    if occlusion is None or metallic is None or occlusion != metallic:
        print("FAIL: --bake-orm wrote occlusionTexture %s and metallicRoughnessTexture %s; "
              "glTF needs one image behind both" % (occlusion, metallic))
        ok = False
    else:
        image = glb_image_rgba(document, binary, occlusion)
        if image is None:
            print("FAIL: the ORM texture has no embedded image")
            ok = False
        else:
            width, height, pixels = image
            covered = 0
            wrong = 0
            for index in range(0, len(pixels), 4):
                red, green, blue = pixels[index], pixels[index + 1], pixels[index + 2]
                if blue != 200:
                    continue  # only a covered texel carries the metallic value
                covered += 1
                if red != 64 or green != 128:
                    wrong += 1
            total = width * height
            if covered < total // 20:
                print("FAIL: the ORM image has only %d of %d texels carrying the metallic value; "
                      "the bake covered almost nothing" % (covered, total))
                ok = False
            elif wrong:
                print("FAIL: %d of %d ORM texels mix channels (expected R=64 occlusion, "
                      "G=128 roughness, B=200 metallic)" % (wrong, covered))
                ok = False

    # 2b) A material that has an occlusion map but no metallicRoughness map: the
    #     pack then holds one bake and one absent slot, the one size mismatch that
    #     occurs in practice, and the missing slot has to contribute its neutral
    #     1.0 instead of reading past the end of an empty image.
    only_occlusion = os.path.join(workdir, "texture_channels_ao.glb")
    write_texture_channel_fixture(only_occlusion, metallic_roughness=False)
    only_occlusion_out = os.path.join(workdir, "channels_ao.glb")
    ok = run([exe, "--input", only_occlusion, "--output", only_occlusion_out,
              "--target-quads", "200", "--bake-textures", "--bake-orm",
              "--bake-res", "512", "--quiet"],
             "bake ORM with only an occlusion source") and ok
    if ok:
        document, binary = read_glb(only_occlusion_out)
        material = document["materials"][0]
        occlusion = (material.get("occlusionTexture") or {}).get("index")
        metallic = ((material.get("pbrMetallicRoughness") or {}).get("metallicRoughnessTexture")
                    or {}).get("index")
        image = glb_image_rgba(document, binary, occlusion) if occlusion is not None else None
        if occlusion is None or metallic is None or occlusion != metallic:
            print("FAIL: an AO-only material did not get one packed ORM texture (%s / %s)"
                  % (occlusion, metallic))
            ok = False
        elif image is None:
            print("FAIL: the AO-only ORM texture has no embedded image")
            ok = False
        else:
            width, height, pixels = image
            covered = 0
            wrong = 0
            for index in range(0, len(pixels), 4):
                if pixels[index] != 64:
                    continue
                covered += 1
                if pixels[index + 1] != 255 or pixels[index + 2] != 255:
                    wrong += 1
            if covered < (width * height) // 20:
                print("FAIL: the AO-only ORM image carries the occlusion value on only %d "
                      "texels" % covered)
                ok = False
            elif wrong:
                print("FAIL: %d AO-only ORM texels do not read 1.0 in G/B; a missing "
                      "metallicRoughness slot must contribute its neutral" % wrong)
                ok = False

    # 3) sRGB: a black/white checkerboard must bake to physical mid grey (188 in
    #    sRGB), not the byte-space average 128.
    for slot in ("baseColorTexture", "emissiveTexture"):
        reference = (((material.get("pbrMetallicRoughness") or {}).get(slot))
                     if slot == "baseColorTexture" else material.get(slot)) or {}
        image = glb_image_rgba(document, binary, reference.get("index"))
        if image is None:
            print("FAIL: the baked %s has no embedded image" % slot)
            ok = False
            continue
        _width, _height, pixels = image
        count, red, _green, _blue = channel_stats(pixels, lambda alpha, _r, _g, _b: alpha == 255)
        if count == 0:
            print("FAIL: the baked %s has no covered texels (alpha 255)" % slot)
            ok = False
        elif not (172.0 <= red <= 204.0):
            print("FAIL: the baked %s averages %.1f; a black/white checkerboard blends to "
                  "188 in light (linear) and to 128 in byte space, so this is neither"
                  % (slot, red))
            ok = False
        else:
            print("  %s: mean %.1f over %d covered texels (sRGB physical mid grey)" % (slot, red, count))

    # 4) The standalone channels: written, non-degenerate, and no NaN can survive
    #    the byte round trip (an out-of-range or NaN texel would fail the range).
    for suffix in ("_mat0_height.png", "_mat0_id.png"):
        path = os.path.join(workdir, "channels_t1" + suffix)
        if not os.path.isfile(path):
            print("FAIL: --bake-orm/--bake-height/--bake-id wrote no %s" % os.path.basename(path))
            ok = False
            continue
        width, height, pixels = read_png_rgba(open(path, "rb").read())
        values = sorted(set(pixels[0::4]))
        if width != height or width == 0:
            print("FAIL: %s is not a square image (%dx%d)" % (suffix, width, height))
            ok = False
        elif suffix.endswith("_height.png"):
            # The encoding is a linear remap of this bake's own [minimum, maximum]
            # onto 0..255, so the two ends have to be the observed extremes and the
            # midpoint has to exist.  Checking the endpoints is how this is pinned
            # from a PNG: a signed "0.5 = on the surface" encoding would put the
            # smallest displacement near 128 on this one-sided fixture (a remeshed
            # sphere is inscribed in the source sphere, so displacement is >= 0),
            # and the minimum would never reach 0.
            if values[0] != 0 or values[-1] != 255:
                print("FAIL: the height map spans %d..%d; it must be the observed range "
                      "remapped onto 0..255 (128 = midpoint of that range, not the surface)"
                      % (values[0], values[-1]))
                ok = False
            elif not any(120 <= value <= 136 for value in values):
                print("FAIL: the height map has no value near the midpoint 128")
                ok = False
        else:
            if len(values) == 1 and values[0] == 128:
                print("FAIL: the color id map is entirely the neutral grey")
                ok = False

    # 5) Determinism: --threads 1 and --threads 3 must agree byte for byte.
    single_stem = single[:-4]
    multi_stem = multi[:-4]
    for name, left, right in (
            ("the GLB", single, multi),
            ("the height map", single_stem + "_mat0_height.png", multi_stem + "_mat0_height.png"),
            ("the color id map", single_stem + "_mat0_id.png", multi_stem + "_mat0_id.png")):
        if not os.path.isfile(left) or not os.path.isfile(right):
            print("FAIL: cannot compare %s across thread counts (missing file)" % name)
            ok = False
            continue
        left_hash = hashlib.sha256(open(left, "rb").read()).hexdigest()
        right_hash = hashlib.sha256(open(right, "rb").read()).hexdigest()
        if left_hash != right_hash:
            print("FAIL: %s differs between --threads 1 (%s) and --threads 3 (%s)"
                  % (name, left_hash[:16], right_hash[:16]))
            ok = False

    # 6) OBJ + .mtl must reference ORM (map_Ka/map_Pr/map_Pm) and Height/ID sidecars.
    obj_out = os.path.join(workdir, "channels_obj.obj")
    ok = run([exe, "--input", fixture, "--output", obj_out,
              "--target-quads", "200", "--bake-textures",
              "--bake-orm", "--bake-height", "--bake-id",
              "--bake-res", "512", "--quiet"],
             "bake ORM + Height/ID to OBJ/.mtl") and ok
    if ok:
        mtl_path = os.path.join(workdir, "channels_obj.mtl")
        if not os.path.isfile(mtl_path):
            print("FAIL: OBJ ORM/sidecar bake wrote no .mtl")
            ok = False
        else:
            mtl = open(mtl_path, encoding="utf-8").read()
            expected_lines = (
                "map_Ka channels_obj_mat0_orm.png",
                "map_Pr channels_obj_mat0_orm.png",
                "map_Pm channels_obj_mat0_orm.png",
                "disp channels_obj_mat0_height.png",
                "# map_id channels_obj_mat0_id.png",
            )
            for expected in expected_lines:
                if expected not in mtl:
                    print("FAIL: channels_obj.mtl is missing %r" % expected)
                    ok = False
            for png_name in (
                "channels_obj_mat0_orm.png",
                "channels_obj_mat0_height.png",
                "channels_obj_mat0_id.png",
            ):
                if not os.path.isfile(os.path.join(workdir, png_name)):
                    print("FAIL: OBJ bake wrote no %s" % png_name)
                    ok = False
    return ok


def solid_texture_png(width, height, rgb):
    """A tiny opaque solid-colour PNG, encoded with the standard library only."""
    import binascii
    import zlib

    def chunk(kind, payload):
        body = kind + payload
        return (struct.pack(">I", len(payload)) + body
                + struct.pack(">I", binascii.crc32(body) & 0xFFFFFFFF))

    row = b"\x00" + bytes((rgb[0], rgb[1], rgb[2], 255)) * width
    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(row * height))
            + chunk(b"IEND", b""))


def read_png_rgba_rows(raw):
    """Decode the 8-bit PNGs this tree produces (colour type 0/2/6, no interlace).

    Returns (width, height, channels, rows) with rows a list of bytearrays in RGBA
    order.  Hand-rolled on purpose: the gate must not share a decoder with the
    writer it is measuring.
    """
    import zlib

    if raw[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    offset = 8
    width = height = depth = colour = None
    idat = bytearray()
    while offset + 8 <= len(raw):
        length = struct.unpack(">I", raw[offset:offset + 4])[0]
        kind = raw[offset + 4:offset + 8]
        payload = raw[offset + 8:offset + 8 + length]
        offset += 12 + length
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", payload)
            if depth != 8 or interlace != 0 or colour not in (0, 2, 6):
                raise ValueError("unsupported PNG (%d bit, colour type %s)" % (depth, colour))
        elif kind == b"IDAT":
            idat += payload
        elif kind == b"IEND":
            break
    channels = {0: 1, 2: 3, 6: 4}[colour]
    stride = width * channels
    plain = zlib.decompress(bytes(idat))
    previous = bytearray(stride)
    rows = []
    position = 0
    for _ in range(height):
        filter_type = plain[position]
        position += 1
        line = bytearray(plain[position:position + stride])
        position += stride
        if filter_type == 1:
            for i in range(channels, stride):
                line[i] = (line[i] + line[i - channels]) & 0xFF
        elif filter_type == 2:
            for i in range(stride):
                line[i] = (line[i] + previous[i]) & 0xFF
        elif filter_type == 3:
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                line[i] = (line[i] + ((left + previous[i]) >> 1)) & 0xFF
        elif filter_type == 4:
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                up = previous[i]
                up_left = previous[i - channels] if i >= channels else 0
                estimate = left + up - up_left
                distances = (abs(estimate - left), abs(estimate - up), abs(estimate - up_left))
                if distances[0] <= distances[1] and distances[0] <= distances[2]:
                    predictor = left
                elif distances[1] <= distances[2]:
                    predictor = up
                else:
                    predictor = up_left
                line[i] = (line[i] + predictor) & 0xFF
        elif filter_type != 0:
            raise ValueError("unknown PNG filter %d" % filter_type)
        previous = line
        rows.append(line)
    return width, height, channels, rows


def mean_rgb_png(raw):
    """Average colour of a PNG, as a 0..1 triple, for a binding assertion."""
    width, height, channels, rows = read_png_rgba_rows(raw)
    totals = [0, 0, 0]
    for line in rows:
        for x in range(width):
            pixel = line[x * channels:(x + 1) * channels]
            totals[0] += pixel[0]
            totals[1] += pixel[1] if channels >= 3 else pixel[0]
            totals[2] += pixel[2] if channels >= 3 else pixel[0]
    texels = max(1, width * height) * 255.0
    return (totals[0] / texels, totals[1] / texels, totals[2] / texels)


def split_atlas_png(width, height):
    """A left-red / right-blue PNG: which half a bake sampled is a colour."""
    import binascii
    import zlib

    def chunk(kind, payload):
        body = kind + payload
        return (struct.pack(">I", len(payload)) + body
                + struct.pack(">I", binascii.crc32(body) & 0xFFFFFFFF))

    left = bytes((255, 0, 0, 255))
    right = bytes((0, 0, 255, 255))
    row = left * (width // 2) + right * (width // 2)
    raw = b"".join(b"\x00" + row for _ in range(height))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw))
            + chunk(b"IEND", b""))


def write_skinned_multi_fixture(source, target):
    """Two skinned meshes drawing ONE textured material, split red | blue.

    Built from the rigged fixture, so the output carries a skin, a bone chain and
    an animation and can go through the real asset gate with --require-skin.  Two
    meshes share material 0, which is the case a node walk has to get right:
    without a per-node copy of the slot the second bake replaces the image the
    first node bound.  Each mesh's source UVs are confined to its own half of the
    atlas, so a wrong binding shows up as a colour, not only as an index.
    """
    _ensure_sys_path(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from asset_preservation_gate import accessor_values, read_glb
    document, binary = read_glb(source)
    binary = bytearray(binary)
    document.setdefault("bufferViews", [])
    document.setdefault("accessors", [])

    def append_bytes(payload):
        while len(binary) % 4:
            binary.append(0)
        document["bufferViews"].append({"buffer": 0, "byteOffset": len(binary),
                                        "byteLength": len(payload)})
        binary.extend(payload)
        return len(document["bufferViews"]) - 1

    # One split atlas, and one image per node per bake: material 0 keeps only its
    # base colour so the walk allocates exactly two textures, not eight.
    document["images"][0] = {"bufferView": append_bytes(split_atlas_png(4, 4)),
                             "mimeType": "image/png", "name": "split_atlas"}
    material = document["materials"][0]
    material.pop("emissiveTexture", None)
    material.pop("occlusionTexture", None)
    material.setdefault("pbrMetallicRoughness", {}).pop("metallicRoughnessTexture", None)

    # A second mesh (same accessors, same skin) makes two unique meshes, which is
    # what the multi-mesh walk keys on; the node keeps a transform to preserve.
    document["meshes"].append(json.loads(json.dumps(document["meshes"][0])))
    document["meshes"][1]["name"] = "PropMesh"
    document["nodes"].append({"name": "Prop", "mesh": len(document["meshes"]) - 1,
                              "skin": 0, "translation": [3.0, 0.0, 0.0]})
    document["scenes"][0]["nodes"].append(len(document["nodes"]) - 1)

    failures = []
    for mesh_index, mesh in enumerate(document.get("meshes", [])):
        for primitive in mesh.get("primitives", []):
            source_uv = primitive.get("attributes", {}).get("TEXCOORD_0")
            if source_uv is None:
                raise ValueError("mesh %d has no TEXCOORD_0 to split" % mesh_index)
            values, _ = accessor_values(document, binary, source_uv, failures,
                                        "mesh %d TEXCOORD_0" % mesh_index)
            if failures:
                raise ValueError(failures[0])
            split = []
            for index in range(0, len(values), 2):
                split.append(0.5 * values[index] + 0.5 * mesh_index)
                split.append(values[index + 1])
            view = append_bytes(struct.pack("<%df" % len(split), *split))
            document["accessors"].append({"bufferView": view, "componentType": 5126,
                                          "count": len(split) // 2, "type": "VEC2"})
            primitive["attributes"]["TEXCOORD_0"] = len(document["accessors"]) - 1

    while len(binary) % 4:
        binary.append(0)
    document["buffers"][0]["byteLength"] = len(binary)
    payload = json.dumps(document, separators=(",", ":")).encode()
    while len(payload) % 4:
        payload += b" "
    total = 12 + 8 + len(payload) + 8 + len(binary)
    with open(target, "wb") as handle:
        handle.write(b"glTF")
        handle.write(struct.pack("<II", 2, total))
        handle.write(struct.pack("<I", len(payload)))
        handle.write(b"JSON")
        handle.write(payload)
        handle.write(struct.pack("<I", len(binary)))
        handle.write(b"BIN\x00")
        handle.write(binary)


def baked_basecolor_image(document, binary, mesh_index):
    """(slot, png) of the first primitive whose material carries a base colour.

    A remeshed node has one textured slot (the baked atlas) and one factor-only
    slot, so the textured primitive identifies the bake without knowing the
    document's material order.
    """
    materials = document.get("materials", [])
    textures = document.get("textures", [])
    images = document.get("images", [])
    views = document.get("bufferViews", [])
    for primitive in document.get("meshes", [])[mesh_index].get("primitives", []):
        slot = primitive.get("material")
        if slot is None or slot < 0 or slot >= len(materials):
            continue
        reference = (materials[slot].get("pbrMetallicRoughness") or {}).get("baseColorTexture")
        if not reference:
            continue
        index = reference.get("index")
        if index is None or index >= len(textures):
            continue
        source = textures[index].get("source")
        if source is None or source >= len(images):
            continue
        view_index = images[source].get("bufferView")
        if view_index is None or view_index >= len(views):
            return slot, None
        view = views[view_index]
        offset = view.get("byteOffset", 0)
        length = view.get("byteLength", 0)
        if length <= 0 or offset + length > len(binary):
            return slot, None
        return slot, bytes(binary[offset:offset + length])
    return None, None


def check_multi_mesh_bake(exe, workdir, rigged_fixture):
    """Bake a two-mesh skinned scene and hand the result to the real asset gate.

    Three failure modes are what this watches: the stage being skipped entirely
    (a multi_mesh_bake_skipped event, or a result block that says no texture was
    produced), the second node's bake replacing the first node's image, and the
    budget guard firing without saying so.
    """
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    gate = os.path.join(root, "tools", "asset_preservation_gate.py")
    textured = os.path.join(workdir, "skinned_textured_multi.glb")
    baked = os.path.join(workdir, "skinned_textured_multi_baked.glb")
    write_skinned_multi_fixture(rigged_fixture, textured)

    def run_json(extra_env=None, output=baked):
        return subprocess.run([exe, "--input", textured, "--output", output,
                               "--target-quads", "60", "--uv-pack-by-material",
                               "--bake-textures", "--bake-res", "512", "--json"],
                              capture_output=True, text=True, env=extra_env)

    def events_of(completed):
        events = []
        for line in completed.stdout.splitlines():
            line = line.strip()
            if line.startswith("{"):
                try:
                    events.append(json.loads(line))
                except ValueError:
                    pass
        return events

    result = run_json()
    if result.returncode != 0:
        print("FAIL: multi-mesh bake exited %d" % result.returncode)
        print(result.stdout)
        print(result.stderr)
        return False
    events = events_of(result)
    ok = True
    if any(event.get("code") == "multi_mesh_bake_skipped" for event in events):
        print("FAIL: the multi-mesh walk still reports multi_mesh_bake_skipped")
        ok = False
    results = [event for event in events if event.get("type") == "result"]
    if len(results) != 1:
        print("FAIL: expected one result event, got %d" % len(results))
        return False
    block = results[0].get("bake")
    if not isinstance(block, dict) or not block.get("requested"):
        print("FAIL: the multi-mesh result carries no bake block")
        return False
    if block.get("meshes") != 2 or block.get("materials", 0) < 2:
        print("FAIL: bake block says %r materials on %r meshes, expected 2 baked nodes"
              % (block.get("materials"), block.get("meshes")))
        ok = False
    if block.get("truncated"):
        print("FAIL: the bake budget truncated a two-node, two-slot fixture")
        ok = False

    # The real gate, on the baked product: structure, AR_quads, textures, skin
    # references, BIN compaction and the input-vs-output scene comparison all run
    # there.  The fixture carries the skin, so --require-skin is meaningful.
    ok = run([sys.executable, gate, "--input", textured, "--output", baked,
              "--require-skin"], "baked multi-mesh asset preservation") and ok

    _ensure_sys_path(os.path.join(root, "tools"))
    from asset_preservation_gate import read_glb
    document, binary = read_glb(baked)
    if len(document.get("meshes", [])) != 2:
        print("FAIL: the baked output lost a mesh")
        return False
    for index, mesh in enumerate(document.get("meshes", [])):
        if "AR_quads" not in (mesh.get("extras") or {}):
            print("FAIL: mesh %d was not remeshed" % index)
            ok = False
    first_slot, first_image = baked_basecolor_image(document, binary, 0)
    second_slot, second_image = baked_basecolor_image(document, binary, 1)
    if first_image is None or second_image is None:
        print("FAIL: a remeshed node has no baked baseColorTexture")
        return False
    if first_slot == second_slot:
        print("FAIL: both nodes share material slot %d, so one bake overwrote the other"
              % first_slot)
        ok = False
    if first_image == second_image:
        print("FAIL: both nodes carry the same baked image")
        ok = False
    first_red, _, first_blue = mean_rgb_png(first_image)
    second_red, _, second_blue = mean_rgb_png(second_image)
    if first_red <= first_blue:
        print("FAIL: the node sampling the red half of the source atlas baked no red "
              "(r %.3f b %.3f)" % (first_red, first_blue))
        ok = False
    if second_blue <= second_red:
        print("FAIL: the node sampling the blue half of the source atlas baked no blue "
              "(r %.3f b %.3f)" % (second_red, second_blue))
        ok = False

    # The budget guard has to be reachable and has to say so: one texel of room
    # cannot hold a single 512^2 image, so nothing may be allocated or embedded.
    budget_output = os.path.join(workdir, "skinned_textured_multi_budget.glb")
    budget_env = dict(os.environ, AR_BAKE_TEXEL_BUDGET="1000")
    budget_run = run_json(extra_env=budget_env, output=budget_output)
    if budget_run.returncode != 0:
        print("FAIL: the over-budget run exited %d" % budget_run.returncode)
        return False
    budget_events = events_of(budget_run)
    if not any(event.get("code") == "bake_pixel_budget_exceeded" for event in budget_events):
        print("FAIL: a run past the bake budget emitted no bake_pixel_budget_exceeded")
        ok = False
    budget_results = [event for event in budget_events if event.get("type") == "result"]
    budget_block = budget_results[0].get("bake", {}) if budget_results else {}
    if budget_block.get("materials") != 0 or budget_block.get("meshes") != 0:
        print("FAIL: the over-budget run still reports %r image(s) on %r mesh(es)"
              % (budget_block.get("materials"), budget_block.get("meshes")))
        ok = False
    if not budget_block.get("truncated"):
        print("FAIL: the over-budget bake block does not say truncated")
        ok = False
    budget_document, _ = read_glb(budget_output)
    source_document, _ = read_glb(textured)
    if len(budget_document.get("images", [])) != len(source_document.get("images", [])):
        print("FAIL: the over-budget run embedded %d image(s); the input carries %d, and a "
              "run the guard stopped must not add one"
              % (len(budget_document.get("images", [])), len(source_document.get("images", []))))
        ok = False

    # (1): a --min-remesh-faces pass-through node sharing material 0 with a
    # remeshed node must keep material 0 and its original atlas untouched; the
    # remeshed node must clone its own slot instead of overwriting slot 0.
    passthrough_in = os.path.join(workdir, "skinned_passthrough_shared.glb")
    passthrough_out = os.path.join(workdir, "skinned_passthrough_shared_baked.glb")
    pt_doc, pt_bin = read_glb(textured)
    pt_bin = bytearray(pt_bin)
    small_indices = struct.pack("<6I", 0, 1, 2, 0, 2, 3)
    while len(pt_bin) % 4:
        pt_bin.append(0)
    pt_view = len(pt_doc["bufferViews"])
    pt_doc["bufferViews"].append({"buffer": 0, "byteOffset": len(pt_bin),
                                  "byteLength": len(small_indices)})
    pt_bin.extend(small_indices)
    pt_acc = len(pt_doc["accessors"])
    pt_doc["accessors"].append({"bufferView": pt_view, "componentType": 5125,
                                "count": 6, "type": "SCALAR"})
    pt_prim = pt_doc["meshes"][1]["primitives"][0]
    pt_prim["indices"] = pt_acc
    pt_prim["material"] = 0
    pt_doc["meshes"][1]["primitives"] = [pt_prim]
    pt_doc["buffers"][0]["byteLength"] = len(pt_bin)
    pt_json = json.dumps(pt_doc, separators=(",", ":")).encode()
    while len(pt_json) % 4:
        pt_json += b" "
    while len(pt_bin) % 4:
        pt_bin.append(0)
    with open(passthrough_in, "wb") as handle:
        handle.write(b"glTF")
        handle.write(struct.pack("<II", 2, 12 + 8 + len(pt_json) + 8 + len(pt_bin)))
        handle.write(struct.pack("<I", len(pt_json)))
        handle.write(b"JSON")
        handle.write(pt_json)
        handle.write(struct.pack("<I", len(pt_bin)))
        handle.write(b"BIN\x00")
        handle.write(pt_bin)

    pt_run = subprocess.run([exe, "--input", passthrough_in, "--output", passthrough_out,
                             "--target-quads", "60", "--min-remesh-faces", "4",
                             "--uv-pack-by-material", "--bake-textures", "--bake-res", "512",
                             "--json"],
                            capture_output=True, text=True)
    if pt_run.returncode != 0:
        print("FAIL: pass-through shared-material bake exited %d" % pt_run.returncode)
        print(pt_run.stderr)
        ok = False
    else:
        pt_results = [e for e in events_of(pt_run) if e.get("type") == "result"]
        if not pt_results or pt_results[0].get("skippedByMinimum") != 1 or pt_results[0].get("meshes") != 1:
            print("FAIL: pass-through run expected meshes=1 skippedByMinimum=1, got %r"
                  % (pt_results,))
            ok = False
        pt_out_doc, pt_out_bin = read_glb(passthrough_out)
        orig_slot, orig_img = baked_basecolor_image(pt_doc, bytes(pt_bin), 1)
        remeshed_slot, remeshed_img = baked_basecolor_image(pt_out_doc, pt_out_bin, 0)
        kept_slot, kept_img = baked_basecolor_image(pt_out_doc, pt_out_bin, 1)
        if remeshed_slot is None or remeshed_slot == 0 or remeshed_img is None:
            print("FAIL: remeshed node overwrote or lost slot 0 instead of cloning (%r)" % remeshed_slot)
            ok = False
        if kept_slot != orig_slot or kept_img != orig_img:
            print("FAIL: pass-through node lost original slot/image (slot %r != %r)"
                  % (kept_slot, orig_slot))
            ok = False

    # (2): a node whose only material is factor-only in a document that has
    # another textured material must estimate 0 base-colour images, not fall back
    # to counting a white bake against the budget.
    partial_in = os.path.join(workdir, "skinned_partial_textured.glb")
    partial_out = os.path.join(workdir, "skinned_partial_textured_baked.glb")
    pm_doc, pm_bin = read_glb(textured)
    pm_doc["materials"].append({
        "name": "FactorOnly",
        "pbrMetallicRoughness": {"baseColorFactor": [0.2, 0.8, 0.2, 1.0]},
    })
    for prim in pm_doc["meshes"][1].get("primitives", []):
        prim["material"] = len(pm_doc["materials"]) - 1
    pm_json = json.dumps(pm_doc, separators=(",", ":")).encode()
    while len(pm_json) % 4:
        pm_json += b" "
    with open(partial_in, "wb") as handle:
        handle.write(b"glTF")
        handle.write(struct.pack("<II", 2, 12 + 8 + len(pm_json) + 8 + len(pm_bin)))
        handle.write(struct.pack("<I", len(pm_json)))
        handle.write(b"JSON")
        handle.write(pm_json)
        handle.write(struct.pack("<I", len(pm_bin)))
        handle.write(b"BIN\x00")
        handle.write(pm_bin)
    exact_one_env = dict(os.environ, AR_BAKE_TEXEL_BUDGET=str(512 * 512))
    pm_run = subprocess.run([exe, "--input", partial_in, "--output", partial_out,
                             "--target-quads", "60", "--uv-pack-by-material",
                             "--bake-textures", "--bake-res", "512", "--json"],
                            capture_output=True, text=True, env=exact_one_env)
    if pm_run.returncode != 0:
        print("FAIL: partial-textured exact-budget run exited %d" % pm_run.returncode)
        ok = False
    else:
        pm_events = events_of(pm_run)
        if any(e.get("code") == "bake_pixel_budget_exceeded" for e in pm_events):
            print("FAIL: factor-only node triggered false bake_pixel_budget_exceeded")
            ok = False
        pm_res = [e for e in pm_events if e.get("type") == "result"]
        pm_bake = pm_res[0].get("bake", {}) if pm_res else {}
        if pm_bake.get("truncated") or pm_bake.get("materials") != 1:
            print("FAIL: expected 1 baked material without truncation, got %r" % (pm_bake,))
            ok = False

    # (3): bake_no_source_uvs must be emitted once per multi-mesh run, not per node.
    nouv_in = os.path.join(workdir, "skinned_multi_nouv.glb")
    nouv_out = os.path.join(workdir, "skinned_multi_nouv_baked.glb")
    nu_doc, nu_bin = read_glb(textured)
    for mesh in nu_doc.get("meshes", []):
        for prim in mesh.get("primitives", []):
            prim.get("attributes", {}).pop("TEXCOORD_0", None)
    nu_json = json.dumps(nu_doc, separators=(",", ":")).encode()
    while len(nu_json) % 4:
        nu_json += b" "
    with open(nouv_in, "wb") as handle:
        handle.write(b"glTF")
        handle.write(struct.pack("<II", 2, 12 + 8 + len(nu_json) + 8 + len(nu_bin)))
        handle.write(struct.pack("<I", len(nu_json)))
        handle.write(b"JSON")
        handle.write(nu_json)
        handle.write(struct.pack("<I", len(nu_bin)))
        handle.write(b"BIN\x00")
        handle.write(nu_bin)
    nu_run = subprocess.run([exe, "--input", nouv_in, "--output", nouv_out,
                             "--target-quads", "60", "--bake-textures", "--json"],
                            capture_output=True, text=True)
    if nu_run.returncode != 0:
        print("FAIL: no-UV multi-mesh run exited %d" % nu_run.returncode)
        ok = False
    else:
        nu_warns = [e for e in events_of(nu_run) if e.get("code") == "bake_no_source_uvs"]
        if len(nu_warns) != 1:
            print("FAIL: expected 1 bake_no_source_uvs warning, got %d" % len(nu_warns))
            ok = False
    return ok


def check_branching_rig_intent(exe, workdir, gate):
    """Branching + leaf rigged GLB with --intent rigged-deform is deterministic and preserves skin."""
    _ensure_sys_path(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from asset_preservation_gate import read_glb

    base_glb = os.path.join(workdir, "rig_branch_base.glb")
    make_tool = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                             "fixtures", "make_glb_fixture.py")
    if not run([sys.executable, make_tool, "--output", base_glb],
               "generate base GLB for branching rig test"):
        return False
    document, binary = read_glb(base_glb)
    # Replace nodes 0..3 with a rotated Armature -> Pelvis (branching to Thigh_L, Thigh_R, Spine)
    # and angled leaf Head + horizontal leaf Hand_L, while keeping Body at node 7.
    s45 = math.sin(math.pi / 4.0)
    mesh_node = next(n for n in document["nodes"] if "mesh" in n)
    document["nodes"] = [
        {"name": "Armature", "rotation": [0.0, 0.0, s45, s45], "children": [1]},
        {"name": "Pelvis", "translation": [0.0, 0.0, 0.0], "children": [2, 3, 4]},
        {"name": "Thigh_L", "translation": [-0.5, -1.0, 0.0]},
        {"name": "Thigh_R", "translation": [0.5, -1.0, 0.0]},
        {"name": "Spine", "translation": [0.0, 1.0, 0.0], "children": [5, 6]},
        {"name": "Head", "translation": [0.3, 0.4, 0.0]},
        {"name": "Hand_L", "translation": [-1.0, 0.0, 0.0]},
        {"name": mesh_node.get("name", "Body"), "mesh": mesh_node["mesh"], "skin": 0},
    ]
    document["scenes"][0]["nodes"] = [0, 7]
    # Expand inverseBindMatrices to 6 joints (indices 1..6) using identity matrices.
    binary = bytearray(binary)
    while len(binary) % 4:
        binary.append(0)
    ibm_offset = len(binary)
    identity = [1.0, 0.0, 0.0, 0.0,
                0.0, 1.0, 0.0, 0.0,
                0.0, 0.0, 1.0, 0.0,
                0.0, 0.0, 0.0, 1.0]
    binary.extend(struct.pack("<96f", *(identity * 6)))
    ibm_view = len(document["bufferViews"])
    document["bufferViews"].append({"buffer": 0, "byteOffset": ibm_offset, "byteLength": 96 * 4})
    ibm_acc = len(document["accessors"])
    document["accessors"].append({
        "bufferView": ibm_view, "componentType": 5126, "count": 6, "type": "MAT4"
    })
    document["skins"][0]["joints"] = [1, 2, 3, 4, 5, 6]
    document["skins"][0]["skeleton"] = 1
    document["skins"][0]["inverseBindMatrices"] = ibm_acc
    document["animations"] = [{
        "name": "PelvisSpin",
        "samplers": document["animations"][0]["samplers"],
        "channels": [{"sampler": 0, "target": {"node": 1, "path": "rotation"}}],
    }]
    document["buffers"][0]["byteLength"] = len(binary)

    branch_in = os.path.join(workdir, "rig_branch_in.glb")
    out_t1 = os.path.join(workdir, "rig_branch_t1.glb")
    out_t4 = os.path.join(workdir, "rig_branch_t4.glb")
    payload = json.dumps(document, separators=(",", ":")).encode()
    while len(payload) % 4:
        payload += b" "
    total = 12 + 8 + len(payload) + 8 + len(binary)
    with open(branch_in, "wb") as handle:
        handle.write(b"glTF")
        handle.write(struct.pack("<II", 2, total))
        handle.write(struct.pack("<I", len(payload)))
        handle.write(b"JSON")
        handle.write(payload)
        handle.write(struct.pack("<I", len(binary)))
        handle.write(b"BIN\x00")
        handle.write(binary)

    if not run([exe, "--input", branch_in, "--output", out_t1,
                "--target-quads", "16", "--intent", "rigged-deform", "--threads", "1", "--quiet"],
               "branching rig rigged-deform (--threads 1)"):
        return False
    if not run([exe, "--input", branch_in, "--output", out_t4,
                "--target-quads", "16", "--intent", "rigged-deform", "--threads", "4", "--quiet"],
               "branching rig rigged-deform (--threads 4)"):
        return False
    h1 = hashlib.sha256(open(out_t1, "rb").read()).hexdigest()
    h4 = hashlib.sha256(open(out_t4, "rb").read()).hexdigest()
    if h1 != h4:
        print("FAIL: branching rig --threads 1 (%s) != --threads 4 (%s)" % (h1, h4))
        return False
    return run([sys.executable, gate, "--input", branch_in, "--output", out_t1, "--require-skin"],
               "branching rig asset_preservation_gate")


def check_intent_map_overrides(exe, workdir, gate, rigged_multi):
    # 1. Single-mesh 2-material OBJ: skin + cloth split cube/prism.
    obj_in = os.path.join(workdir, "intent_split.obj")
    obj_out = os.path.join(workdir, "intent_split_out.obj")
    with open(obj_in, "w", encoding="utf-8") as handle:
        # Closed 2-segment rectangular prism along Y: bottom [0, 1], middle ring [1], top [2]
        ring_y = [0.0, 1.0, 2.0]
        for y in ring_y:
            for x, z in ((-0.5, -0.5), (0.5, -0.5), (0.5, 0.5), (-0.5, 0.5)):
                handle.write(f"v {x} {y} {z}\n")
        # Bottom cap (skin)
        handle.write("usemtl skin\n")
        handle.write("f 1 3 2\nf 1 4 3\n")
        # Lower ring (skin)
        for s in range(4):
            a = 1 + s
            b = 1 + (s + 1) % 4
            c = 5 + (s + 1) % 4
            d = 5 + s
            handle.write(f"f {a} {b} {c}\nf {a} {c} {d}\n")
        # Upper ring + top cap (cloth)
        handle.write("usemtl cloth\n")
        for s in range(4):
            a = 5 + s
            b = 5 + (s + 1) % 4
            c = 9 + (s + 1) % 4
            d = 9 + s
            handle.write(f"f {a} {b} {c}\nf {a} {c} {d}\n")
        handle.write("f 9 10 11\nf 9 11 12\n")

    spec = "skin=rigged-deform,cloth=cloth-sim"
    proc = subprocess.run(
        [exe, "--input", obj_in, "--output", obj_out,
         "--target-quads", "40", "--material-boundaries",
         "--intent-map", spec, "--json", "--quiet"],
        capture_output=True, text=True, check=False)
    if proc.returncode != 0 or not os.path.exists(obj_out):
        print(f"FAIL: --intent-map single-mesh OBJ failed ({proc.returncode}): {proc.stderr}")
        return False
    events = [json.loads(line) for line in proc.stdout.splitlines() if line.strip().startswith("{")]
    result = next((ev for ev in reversed(events) if ev.get("type") == "result"), {})
    ep = result.get("effective_params", {})
    if ep.get("intentMap") != spec:
        print(f"FAIL: effective_params.intentMap={ep.get('intentMap')!r} != {spec!r}")
        return False

    # 2. Multi-mesh rigged GLB with node + material intent overrides.
    mm_out = os.path.join(workdir, "intent_multi_out.glb")
    mm_spec = "mat:*=cloth-sim,node:*=rigged-deform"
    proc_mm = subprocess.run(
        [exe, "--input", rigged_multi, "--output", mm_out,
         "--target-quads", "60", "--intent-map", mm_spec, "--json", "--quiet"],
        capture_output=True, text=True, check=False)
    if proc_mm.returncode != 0 or not os.path.exists(mm_out):
        print(f"FAIL: --intent-map multi-mesh GLB failed ({proc_mm.returncode}): {proc_mm.stderr}")
        return False
    if not run([sys.executable, gate, "--output", mm_out],
               "multi-mesh --intent-map BIN compaction"):
        return False
    print("intent-map: PASS")
    return True


def check_lods_enhanced(exe, workdir, gate, rigged_multi):
    from asset_preservation_gate import read_glb
    # 1. Multi-mesh rigged GLB with --lods 100%,50%,25% (--threads 1 vs --threads 2).
    mm_t1 = os.path.join(workdir, "mm_lod_t1.glb")
    mm_t2 = os.path.join(workdir, "mm_lod_t2.glb")
    if not run([exe, "--input", rigged_multi, "--output", mm_t1,
                "--target-quads", "80", "--lods", "100%,50%,25%", "--threads", "1", "--quiet"],
               "multi-mesh --lods (--threads 1)"):
        return False
    if not run([exe, "--input", rigged_multi, "--output", mm_t2,
                "--target-quads", "80", "--lods", "100%,50%,25%", "--threads", "2", "--quiet"],
               "multi-mesh --lods (--threads 2)"):
        return False
    for level in range(3):
        p1 = os.path.join(workdir, f"mm_lod_t1_LOD{level}.glb")
        p2 = os.path.join(workdir, f"mm_lod_t2_LOD{level}.glb")
        if not os.path.exists(p1) or not os.path.exists(p2):
            print(f"FAIL: multi-mesh LOD{level} output missing")
            return False
        if not run([sys.executable, gate, "--output", p1],
                   f"multi-mesh LOD{level} asset gate"):
            return False
        doc, _ = read_glb(p1)
        if not doc.get("skins") or not doc.get("animations") or len(doc.get("nodes", [])) != 5:
            print(f"FAIL: multi-mesh LOD{level} lost nodes/skins/animations")
            return False
        if "AR_quads" not in (doc.get("meshes", [{}])[0].get("extras") or {}):
            print(f"FAIL: multi-mesh LOD{level} missing AR_quads")
            return False
        h1 = hashlib.sha256(open(p1, "rb").read()).hexdigest()
        h2 = hashlib.sha256(open(p2, "rb").read()).hexdigest()
        if h1 != h2:
            print(f"FAIL: multi-mesh LOD{level} --threads 1 ({h1}) != --threads 2 ({h2})")
            return False

    # 2. Per-level texture baking (--bake-textures --lod-bake --bake-res 256).
    tex_in = os.path.join(workdir, "lod_bake_in.glb")
    tex_out = os.path.join(workdir, "lod_bake_out.glb")
    write_texture_channel_fixture(tex_in)
    if not run([exe, "--input", tex_in, "--output", tex_out,
                "--target-quads", "120", "--bake-textures", "--lod-bake",
                "--bake-res", "512", "--lods", "100%,50%,25%", "--quiet"],
               "single-mesh --lods --bake-textures --lod-bake"):
        return False
    expected_res = [(512, 512), (256, 256), (128, 128)]
    for level, exp_wh in enumerate(expected_res):
        lp = os.path.join(workdir, f"lod_bake_out_LOD{level}.glb")
        if not os.path.exists(lp):
            print(f"FAIL: lod-bake LOD{level} missing")
            return False
        doc, binary = read_glb(lp)
        images = doc.get("images", [])
        if not images:
            print(f"FAIL: lod-bake LOD{level} has no embedded images")
            return False
        mat0 = (doc.get("materials") or [{}])[0]
        base_tex = (mat0.get("pbrMetallicRoughness") or {}).get("baseColorTexture")
        if not isinstance(base_tex, dict) or "index" not in base_tex:
            print(f"FAIL: lod-bake LOD{level} missing baseColorTexture binding")
            return False
        tex_obj = doc["textures"][base_tex["index"]]
        img_obj = images[tex_obj["source"]]
        bv = doc["bufferViews"][img_obj["bufferView"]]
        offset = bv.get("byteOffset", 0)
        png_bytes = binary[offset:offset + bv["byteLength"]]
        if len(png_bytes) < 24 or png_bytes[:8] != b"\x89PNG\r\n\x1a\n":
            print(f"FAIL: lod-bake LOD{level} baseColor image is not a valid PNG")
            return False
        w, h = struct.unpack(">II", png_bytes[16:24])
        if (w, h) != exp_wh:
            print(f"FAIL: lod-bake LOD{level} PNG size {(w, h)} != expected {exp_wh}")
            return False

    print("lods-enhanced: PASS")
    return True


def check_lods_shared_bake(exe, workdir, gate, rigged_fixture):
    """Verify --lod-bake shared across single-mesh and multi-mesh LOD chains."""
    from asset_preservation_gate import read_glb

    def extract_basecolor_pngs(glb_path):
        doc, binary = read_glb(glb_path)
        out = {}
        for mat_idx, mat in enumerate(doc.get("materials", [])):
            tex_ref = (mat.get("pbrMetallicRoughness") or {}).get("baseColorTexture")
            if not isinstance(tex_ref, dict) or "index" not in tex_ref:
                continue
            tex_obj = doc["textures"][tex_ref["index"]]
            img_obj = doc["images"][tex_obj["source"]]
            bv = doc["bufferViews"][img_obj["bufferView"]]
            off = bv.get("byteOffset", 0)
            out[mat_idx] = binary[off:off + bv["byteLength"]]
        return doc, binary, out

    def check_uv_bounds(doc, binary, label):
        for mi, mesh in enumerate(doc.get("meshes", [])):
            for pi, prim in enumerate(mesh.get("primitives", [])):
                acc_idx = (prim.get("attributes") or {}).get("TEXCOORD_0")
                if acc_idx is None:
                    print(f"FAIL: {label} mesh {mi} prim {pi} missing TEXCOORD_0")
                    return False
                acc = doc["accessors"][acc_idx]
                bv = doc["bufferViews"][acc["bufferView"]]
                off = bv.get("byteOffset", 0) + acc.get("byteOffset", 0)
                cnt = acc["count"]
                vals = struct.unpack_from(f"<{cnt * 2}f", binary, off)
                for v in vals:
                    if not math.isfinite(v) or v < -1e-4 or v > 1.0 + 1e-4:
                        print(f"FAIL: {label} mesh {mi} prim {pi} UV out of [0,1]: {v}")
                        return False
        return True

    # 1. Single-mesh --lods 100%,50%,25% --bake-textures --lod-bake shared
    tex_in = os.path.join(workdir, "lod_shared_in.glb")
    write_texture_channel_fixture(tex_in)
    s_t1 = os.path.join(workdir, "lod_shared_t1.glb")
    s_t3 = os.path.join(workdir, "lod_shared_t3.glb")
    p1 = subprocess.run(
        [exe, "--input", tex_in, "--output", s_t1, "--target-quads", "120",
         "--bake-textures", "--lod-bake", "shared", "--bake-res", "512",
         "--lods", "100%,50%,25%", "--threads", "1", "--json", "--quiet"],
        capture_output=True, text=True, check=False)
    p3 = subprocess.run(
        [exe, "--input", tex_in, "--output", s_t3, "--target-quads", "120",
         "--bake-textures", "--lod-bake", "shared", "--bake-res", "512",
         "--lods", "100%,50%,25%", "--threads", "3", "--json", "--quiet"],
        capture_output=True, text=True, check=False)
    if p1.returncode != 0 or p3.returncode != 0:
        print("FAIL: single-mesh --lod-bake shared failed", p1.stderr, p3.stderr)
        return False

    events = [json.loads(l) for l in p1.stdout.splitlines() if l.strip().startswith("{")]
    results = [e for e in events if e.get("type") == "result"]
    if not results:
        print("FAIL: single-mesh --lod-bake shared emitted no result event")
        return False
    bake_blk = results[0].get("bake", {})
    shared_uv = bake_blk.get("sharedUv", {})
    if bake_blk.get("lodBakeMode") != "shared" or shared_uv.get("levels") != 2 or shared_uv.get("faces", 0) <= 0:
        print("FAIL: single-mesh --lod-bake shared result.bake unexpected: %r" % (bake_blk,))
        return False

    lod0_doc, lod0_bin, lod0_pngs = extract_basecolor_pngs(os.path.join(workdir, "lod_shared_t1_LOD0.glb"))
    if 0 not in lod0_pngs:
        print("FAIL: lod-bake shared LOD0 has no baseColorTexture")
        return False
    lod0_hash = hashlib.sha256(lod0_pngs[0]).hexdigest()
    for level in range(3):
        lp1 = os.path.join(workdir, f"lod_shared_t1_LOD{level}.glb")
        lp3 = os.path.join(workdir, f"lod_shared_t3_LOD{level}.glb")
        if not run([sys.executable, gate, "--output", lp1], f"single-mesh shared LOD{level} asset gate"):
            return False
        if hashlib.sha256(open(lp1, "rb").read()).hexdigest() != hashlib.sha256(open(lp3, "rb").read()).hexdigest():
            print(f"FAIL: single-mesh shared LOD{level} --threads 1 != --threads 3")
            return False
        ldoc, lbin, lpngs = extract_basecolor_pngs(lp1)
        if 0 not in lpngs or hashlib.sha256(lpngs[0]).hexdigest() != lod0_hash:
            print(f"FAIL: single-mesh shared LOD{level} did not reuse LOD0 baseColorTexture PNG")
            return False
        if not check_uv_bounds(ldoc, lbin, f"single-mesh shared LOD{level}"):
            return False

    # 2. Multi-mesh rigged textured GLB with --lods 100%,50%,25% --bake-textures --lod-bake shared
    mm_in = os.path.join(workdir, "skinned_textured_multi.glb")
    if not os.path.isfile(mm_in):
        write_skinned_multi_fixture(rigged_fixture, mm_in)
    mm_t1 = os.path.join(workdir, "mm_shared_t1.glb")
    mm_t2 = os.path.join(workdir, "mm_shared_t2.glb")
    if not run([exe, "--input", mm_in, "--output", mm_t1, "--target-quads", "80",
                "--bake-textures", "--lod-bake", "shared", "--bake-res", "512",
                "--lods", "100%,50%,25%", "--threads", "1", "--quiet"],
               "multi-mesh --lods --bake-textures --lod-bake shared (--threads 1)"):
        return False
    if not run([exe, "--input", mm_in, "--output", mm_t2, "--target-quads", "80",
                "--bake-textures", "--lod-bake", "shared", "--bake-res", "512",
                "--lods", "100%,50%,25%", "--threads", "2", "--quiet"],
               "multi-mesh --lods --bake-textures --lod-bake shared (--threads 2)"):
        return False

    _, _, mm0_pngs = extract_basecolor_pngs(os.path.join(workdir, "mm_shared_t1_LOD0.glb"))
    if len(mm0_pngs) < 2:
        print(f"FAIL: multi-mesh shared LOD0 expected >= 2 baked materials, got {len(mm0_pngs)}")
        return False
    mm0_hashes = {k: hashlib.sha256(v).hexdigest() for k, v in mm0_pngs.items()}
    for level in range(3):
        mp1 = os.path.join(workdir, f"mm_shared_t1_LOD{level}.glb")
        mp2 = os.path.join(workdir, f"mm_shared_t2_LOD{level}.glb")
        if not run([sys.executable, gate, "--input", mm_in, "--output", mp1, "--require-skin"],
                   f"multi-mesh shared LOD{level} asset gate"):
            return False
        if hashlib.sha256(open(mp1, "rb").read()).hexdigest() != hashlib.sha256(open(mp2, "rb").read()).hexdigest():
            print(f"FAIL: multi-mesh shared LOD{level} --threads 1 != --threads 2")
            return False
        mdoc, mbin, mpngs = extract_basecolor_pngs(mp1)
        for mat_id, expected_hash in mm0_hashes.items():
            if mat_id not in mpngs or hashlib.sha256(mpngs[mat_id]).hexdigest() != expected_hash:
                print(f"FAIL: multi-mesh shared LOD{level} mat {mat_id} did not reuse LOD0 texture")
                return False
        if not check_uv_bounds(mdoc, mbin, f"multi-mesh shared LOD{level}"):
            return False

    print("lods-shared-bake: PASS")
    return True


def check_geometric_bake(exe, workdir, gate, rigged_multi):
    """Verify geometric BVH baking: AO, Curvature, Thickness, Bent Normal, ORM packing, and budget guard."""
    import glob

    def write_l_block_obj(path, n=6):
        # Watertight L-shaped solid extruded along Z in [0, 1.0]:
        # R0: [0, 0.2] x [0, 0.5], R1: [0.2, 1.0] x [0, 0.5], R2: [0, 0.2] x [0.5, 1.2]
        # Grid vertices shared along shared edges -> zero T-junctions, closed manifold.
        xs0 = [0.2 * i / n for i in range(n + 1)]
        xs1 = [0.2 + 0.8 * i / n for i in range(n + 1)]
        ys0 = [0.5 * i / n for i in range(n + 1)]
        ys1 = [0.5 + 0.7 * i / n for i in range(n + 1)]
        zs = [1.0 * i / n for i in range(n + 1)]

        verts = []
        vmap = {}

        def vid(x, y, z):
            key = (round(x, 6), round(y, 6), round(z, 6))
            idx = vmap.get(key)
            if idx is None:
                idx = len(verts) + 1
                vmap[key] = idx
                verts.append((key[0], key[1], key[2]))
            return idx

        faces = []

        def add_quad(a, b, c, d):
            faces.append((a, b, c))
            faces.append((a, c, d))

        # Top (z=1, +Z) and Bottom (z=0, -Z) caps over R0, R1, R2
        for x_grid, y_grid in ((xs0, ys0), (xs1, ys0), (xs0, ys1)):
            for i in range(len(x_grid) - 1):
                for j in range(len(y_grid) - 1):
                    x0, x1 = x_grid[i], x_grid[i + 1]
                    y0, y1 = y_grid[j], y_grid[j + 1]
                    add_quad(vid(x0, y0, 1.0), vid(x1, y0, 1.0), vid(x1, y1, 1.0), vid(x0, y1, 1.0))
                    add_quad(vid(x0, y0, 0.0), vid(x0, y1, 0.0), vid(x1, y1, 0.0), vid(x1, y0, 0.0))

        # Perimeter loop of the L-polygon in CCW order:
        loop = []
        for i in range(n):
            loop.append((xs0[i], 0.0))
        for i in range(n):
            loop.append((xs1[i], 0.0))
        for j in range(n):
            loop.append((1.0, ys0[j]))
        for i in range(n, 0, -1):
            loop.append((xs1[i], 0.5))
        for j in range(n):
            loop.append((0.2, ys1[j]))
        for i in range(n, 0, -1):
            loop.append((xs0[i], 1.2))
        for j in range(n, 0, -1):
            loop.append((0.0, ys1[j]))
        for j in range(n, 0, -1):
            loop.append((0.0, ys0[j]))

        for k in range(len(loop)):
            x0, y0 = loop[k]
            x1, y1 = loop[(k + 1) % len(loop)]
            for kz in range(n):
                z0, z1 = zs[kz], zs[kz + 1]
                add_quad(vid(x0, y0, z0), vid(x1, y1, z0), vid(x1, y1, z1), vid(x0, y0, z1))

        with open(path, "w", encoding="utf-8") as f:
            for vx, vy, vz in verts:
                f.write("v %.6f %.6f %.6f\n" % (vx, vy, vz))
            for a, b, c in faces:
                f.write("f %d %d %d\n" % (a, b, c))

    def run_json(cmd, label, env=None):
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False, env=env)
        if proc.returncode != 0:
            print("FAIL: %s (exit %d)" % (label, proc.returncode))
            if proc.stdout:
                print(proc.stdout)
            if proc.stderr:
                print(proc.stderr)
            return None, []
        events = []
        for line in proc.stdout.splitlines():
            line = line.strip()
            if line.startswith("{"):
                events.append(json.loads(line))
        return proc, events

    ok = True
    lblock = os.path.join(workdir, "lblock.obj")
    write_l_block_obj(lblock)

    out_t1 = os.path.join(workdir, "geom_t1.glb")
    out_t3 = os.path.join(workdir, "geom_t3.glb")
    base_cmd = [exe, "--input", lblock, "--target-quads", "600",
                "--bake-geom-ao", "--bake-curvature", "--bake-thickness", "--bake-bent-normal",
                "--bake-ao-samples", "16", "--bake-res", "512", "--json", "--quiet"]
    _, events_t1 = run_json(base_cmd + ["--threads", "1", "--output", out_t1],
                            "geometric bake (--threads 1)")
    _, events_t3 = run_json(base_cmd + ["--threads", "3", "--output", out_t3],
                            "geometric bake (--threads 3)")
    if not events_t1 or not events_t3:
        return False

    results_t1 = [e for e in events_t1 if e.get("type") == "result"]
    if not results_t1:
        print("FAIL: geometric bake emitted no result event")
        return False
    bake_block = results_t1[0].get("bake", {})
    if not bake_block.get("requested") or bake_block.get("geomChannels") != 4:
        print("FAIL: geometric bake result.bake unexpected: %r" % (bake_block,))
        ok = False

    # Verify GLB preservation + KHR_materials_volume + occlusionTexture
    ok = run([sys.executable, gate, "--output", out_t1], "geometric bake GLB preservation") and ok
    _ensure_sys_path(os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "tools"))
    from asset_preservation_gate import read_glb
    doc, _ = read_glb(out_t1)
    if "KHR_materials_volume" not in doc.get("extensionsUsed", []):
        print("FAIL: extensionsUsed missing KHR_materials_volume: %r" % doc.get("extensionsUsed"))
        ok = False
    mat0 = (doc.get("materials") or [{}])[0]
    if "occlusionTexture" not in mat0:
        print("FAIL: materials[0] missing occlusionTexture from --bake-geom-ao")
        ok = False
    vol = ((mat0.get("extensions") or {}).get("KHR_materials_volume") or {})
    if "thicknessTexture" not in vol or vol.get("thicknessFactor", 0) <= 0:
        print("FAIL: materials[0].extensions.KHR_materials_volume invalid: %r" % (vol,))
        ok = False

    # Verify determinism between --threads 1 and --threads 3 for embedded textures + all 4 sidecar PNGs
    doc3, bin3 = read_glb(out_t3)
    _, bin1 = read_glb(out_t1)
    for tex_label, tex1, tex3 in (
            ("occlusionTexture", mat0.get("occlusionTexture", {}).get("index"),
             (doc3.get("materials") or [{}])[0].get("occlusionTexture", {}).get("index")),
            ("thicknessTexture", vol.get("thicknessTexture", {}).get("index"),
             (((doc3.get("materials") or [{}])[0].get("extensions") or {}).get("KHR_materials_volume") or {}).get("thicknessTexture", {}).get("index"))):
        img1 = glb_image_rgba(doc, bin1, tex1) if tex1 is not None else None
        img3 = glb_image_rgba(doc3, bin3, tex3) if tex3 is not None else None
        if img1 is None or img3 is None or img1 != img3:
            print("FAIL: embedded %s differs between --threads 1 and --threads 3" % tex_label)
            ok = False
    for suffix in ("_mat0_ao.png", "_mat0_curvature.png", "_mat0_thickness.png", "_mat0_bentnormal.png"):
        p1 = os.path.join(workdir, "geom_t1" + suffix)
        p3 = os.path.join(workdir, "geom_t3" + suffix)
        if not os.path.isfile(p1) or not os.path.isfile(p3):
            print("FAIL: missing sidecar %s" % suffix)
            ok = False
            continue
        if hashlib.sha256(open(p1, "rb").read()).hexdigest() != hashlib.sha256(open(p3, "rb").read()).hexdigest():
            print("FAIL: sidecar %s differs between --threads 1 and --threads 3" % suffix)
            ok = False
            continue
        w, h, pixels = read_png_rgba(open(p1, "rb").read())
        if w != 512 or h != 512:
            print("FAIL: %s size %dx%d != 512x512" % (suffix, w, h))
            ok = False
            continue
        r_vals = pixels[0::4]
        g_vals = pixels[1::4]
        b_vals = pixels[2::4]
        if suffix == "_mat0_ao.png":
            if min(r_vals) >= 200 or max(r_vals) < 245:
                print("FAIL: AO range unexpected min=%d max=%d" % (min(r_vals), max(r_vals)))
                ok = False
        elif suffix == "_mat0_curvature.png":
            sorted_r = sorted(r_vals)
            p50 = sorted_r[len(sorted_r) // 2]
            if max(r_vals) <= 170 or min(r_vals) >= 95 or not (115 <= p50 <= 141):
                print("FAIL: Curvature range unexpected min=%d p50=%d max=%d" % (min(r_vals), p50, max(r_vals)))
                ok = False
        elif suffix == "_mat0_thickness.png":
            if min(r_vals) >= 75 or max(r_vals) <= 125 or (max(r_vals) - min(r_vals)) < 50:
                print("FAIL: Thickness range unexpected min=%d max=%d" % (min(r_vals), max(r_vals)))
                ok = False
        elif suffix == "_mat0_bentnormal.png":
            sorted_z = sorted(b_vals)
            p50_z = sorted_z[len(sorted_z) // 2]
            if p50_z <= 128 or (min(r_vals) >= 120 and max(r_vals) <= 136 and min(g_vals) >= 120 and max(g_vals) <= 136):
                print("FAIL: BentNormal unexpected z_p50=%d x=[%d,%d] y=[%d,%d]"
                      % (p50_z, min(r_vals), max(r_vals), min(g_vals), max(g_vals)))
                ok = False

    # ORM packing with geometric AO on untextured white-model OBJ
    orm_out = os.path.join(workdir, "geom_orm.glb")
    if run([exe, "--input", lblock, "--output", orm_out, "--target-quads", "600",
            "--bake-geom-ao", "--bake-orm", "--bake-ao-samples", "16", "--bake-res", "512", "--quiet"],
           "geometric AO + ORM on untextured OBJ"):
        odoc, obin = read_glb(orm_out)
        omat = (odoc.get("materials") or [{}])[0]
        occ_idx = (omat.get("occlusionTexture") or {}).get("index")
        mr_idx = ((omat.get("pbrMetallicRoughness") or {}).get("metallicRoughnessTexture") or {}).get("index")
        if occ_idx is None or mr_idx is None or occ_idx != mr_idx:
            print("FAIL: white-model --bake-geom-ao --bake-orm did not share ORM texture (%s vs %s)" % (occ_idx, mr_idx))
            ok = False
        else:
            img = glb_image_rgba(odoc, obin, occ_idx)
            if img is None:
                print("FAIL: white-model ORM has no image")
                ok = False
            else:
                _, _, px = img
                rs = px[0::4]
                if min(rs) >= 200 or max(rs) < 245:
                    print("FAIL: white-model ORM R channel AO range unexpected min=%d max=%d" % (min(rs), max(rs)))
                    ok = False
    else:
        ok = False

    # Test B: GLB with metallicRoughnessTexture (G=128, B=200) and NO source occlusionTexture
    no_ao_in = os.path.join(workdir, "geom_orm_no_ao_in.glb")
    write_texture_channel_fixture(no_ao_in, metallic_roughness=True)
    ndoc, nbin = read_glb(no_ao_in)
    ndoc["materials"][0].pop("occlusionTexture", None)
    njson = json.dumps(ndoc, separators=(",", ":")).encode("utf-8")
    while len(njson) % 4:
        njson += b" "
    nb = bytes(nbin)
    while len(nb) % 4:
        nb += b"\x00"
    with open(no_ao_in, "wb") as fh:
        fh.write(struct.pack("<III", 0x46546C67, 2, 12 + 8 + len(njson) + 8 + len(nb)))
        fh.write(struct.pack("<II", len(njson), 0x4E4F534A))
        fh.write(njson)
        fh.write(struct.pack("<II", len(nb), 0x004E4942))
        fh.write(nb)
    no_ao_t1 = os.path.join(workdir, "geom_orm_no_ao_t1.glb")
    no_ao_t3 = os.path.join(workdir, "geom_orm_no_ao_t3.glb")
    if (run([exe, "--input", no_ao_in, "--output", no_ao_t1, "--target-quads", "200",
             "--bake-textures", "--bake-geom-ao", "--bake-orm", "--bake-ao-samples", "16",
             "--bake-res", "512", "--threads", "1", "--quiet"],
            "mixed MR + geometric AO -> ORM (--threads 1)")
        and run([exe, "--input", no_ao_in, "--output", no_ao_t3, "--target-quads", "200",
                 "--bake-textures", "--bake-geom-ao", "--bake-orm", "--bake-ao-samples", "16",
                 "--bake-res", "512", "--threads", "3", "--quiet"],
                "mixed MR + geometric AO -> ORM (--threads 3)")):
        if hashlib.sha256(open(no_ao_t1, "rb").read()).hexdigest() != hashlib.sha256(open(no_ao_t3, "rb").read()).hexdigest():
            print("FAIL: mixed MR + geometric AO GLB differs between --threads 1 and --threads 3")
            ok = False
        mdoc, mbin = read_glb(no_ao_t1)
        mmat = (mdoc.get("materials") or [{}])[0]
        mocc = (mmat.get("occlusionTexture") or {}).get("index")
        mmr = ((mmat.get("pbrMetallicRoughness") or {}).get("metallicRoughnessTexture") or {}).get("index")
        if mocc is None or mmr is None or mocc != mmr:
            print("FAIL: mixed MR + geometric AO did not share ORM (%s vs %s)" % (mocc, mmr))
            ok = False
        else:
            mimg = glb_image_rgba(mdoc, mbin, mocc)
            if mimg is None:
                print("FAIL: mixed MR + geometric AO ORM has no image")
                ok = False
            else:
                _, _, mpx = mimg
                mr_covered = [i for i in range(0, len(mpx), 4) if mpx[i + 1] == 128 and mpx[i + 2] == 200]
                if len(mr_covered) < (512 * 512) // 20:
                    print("FAIL: mixed MR + geometric AO lost source MR G=128/B=200 (%d texels)" % len(mr_covered))
                    ok = False
                elif max(mpx[i] for i in mr_covered) < 200:
                    print("FAIL: mixed MR + geometric AO R channel too dark")
                    ok = False
    else:
        ok = False

    # Budget guard with geometric channels on multi-mesh fixture
    multi_out = os.path.join(workdir, "geom_multi_budget_out.glb")
    budget_env = dict(os.environ, AR_BAKE_TEXEL_BUDGET="1000")
    _, b_events = run_json([exe, "--input", rigged_multi, "--output", multi_out, "--target-quads", "100",
                            "--bake-geom-ao", "--bake-curvature", "--bake-thickness",
                            "--bake-ao-samples", "8", "--bake-res", "512", "--json", "--quiet"],
                           "geometric bake budget guard", env=budget_env)
    if not any(e.get("code") == "bake_pixel_budget_exceeded" for e in b_events):
        print("FAIL: geometric bake over budget did not emit bake_pixel_budget_exceeded")
        ok = False
    b_results = [e for e in b_events if e.get("type") == "result"]
    if not b_results or not (b_results[0].get("bake") or {}).get("truncated"):
        print("FAIL: geometric bake over budget result.bake.truncated != True")
        ok = False

    return ok


def check_mirrored_bake(exe: str, workdir: str, fixture: str) -> bool:
    """Warn once for shared mirrored bake charts, not for mirroring or raw UVs alone."""
    output = os.path.join(workdir, "mirror.glb")
    command = [exe, "--input", fixture, "--output", output, "--target-quads", "64",
               "--threads", "1", "--json", "--quiet", "--symmetry", "y", "--symmetry-plane", "0.5"]
    bake = ["--bake-textures", "--bake-normal", "--bake-res", "512"]
    raw = ["--no-uv-pack"]
    for mode, flags, expect_warning in [
        ("mirror", bake + raw, True), ("pre-mirror", bake + raw, True),
        ("mirror", bake + ["--uv-mode", "vertex"], True),
        ("mirror", bake + ["--uv-mode", "hybrid"], False),
        ("mirror", bake, False), ("check", bake + raw, False), ("mirror", raw, False),
    ]:
        proc = subprocess.run(command + ["--symmetry-mode", mode] + flags, capture_output=True, text=True)
        if proc.returncode:
            print("FAIL: mirrored bake", mode, flags, proc.stderr, file=sys.stderr)
            return False
        events = [json.loads(line) for line in proc.stdout.splitlines() if line.startswith("{")]
        result = next(event for event in events if event["type"] == "result")
        if "--bake-textures" in flags and not result["bake"]["materials"]:
            print("FAIL: mirrored bake produced no textures", mode, flags, file=sys.stderr)
            return False
        warnings = [event for event in events if event.get("code") == "bake_mirrored_uv_overlap"]
        suggestion = warnings[0].get("suggestion", "") if warnings else ""
        actionable = "--no-uv-pack" in suggestion and "--uv-mode corner" in suggestion
        if len(warnings) != int(expect_warning) or (expect_warning and not actionable):
            print("FAIL: unexpected mirrored bake diagnostics", mode, flags, warnings, file=sys.stderr)
            return False
    return True


def check_core_preservation(exe, workdir, gate, fixture):
    from asset_preservation_gate import read_glb

    output = os.path.join(workdir, "remeshed.glb")
    no_skin_output = os.path.join(workdir, "no_skin.glb")
    ok = True
    ok = run([exe, "--input", fixture, "--output", output,
              "--target-quads", "8", "--quiet"], "remesh the fixture") and ok
    if ok:
        ok = run([sys.executable, gate, "--input", fixture, "--output", output,
                  "--require-skin", "--require-tangent"], "asset preservation") and ok
    baked_output = os.path.join(workdir, "baked.glb")
    ok = run([exe, "--input", fixture, "--output", baked_output,
              "--target-quads", "8", "--uv-pack-by-material",
              "--bake-textures", "--bake-normal", "--bake-res", "512", "--quiet"],
             "remesh and bake materials") and ok
    if ok:
        ok = run([sys.executable, gate, "--input", fixture, "--output", baked_output,
                  "--require-skin", "--require-tangent"], "baked asset preservation") and ok
    if ok:
        # The fixture has one material with a baseColorTexture and one with a
        # factor only.  The bake must not hand the second slot a sibling's
        # image (it would multiply the factor by the wrong colours), and it
        # must not drop the first slot's map either.
        document, _ = read_glb(baked_output)
        materials = document.get("materials", [])
        if len(materials) < 2:
            print("FAIL: baked output lost a material")
            ok = False
        elif "baseColorTexture" in (materials[1].get("pbrMetallicRoughness") or {}):
            print("FAIL: the factor-only material received a baked baseColorTexture")
            ok = False
        elif "baseColorTexture" not in (materials[0].get("pbrMetallicRoughness") or {}):
            print("FAIL: the textured material has no baked baseColorTexture")
            ok = False
    baked_obj = os.path.join(workdir, "baked.obj")
    ok = run([exe, "--input", fixture, "--output", baked_obj,
              "--target-quads", "8", "--uv-pack-by-material",
              "--bake-textures", "--bake-normal", "--bake-res", "512", "--quiet"],
             "remesh and bake to OBJ") and ok
    if ok:
        mtl_path = os.path.join(workdir, "baked.mtl")
        if not os.path.isfile(mtl_path):
            print("FAIL: OBJ bake wrote no .mtl")
            ok = False
        else:
            mtl = open(mtl_path, encoding="utf-8").read()
            if "newmtl" not in mtl or "map_Kd" not in mtl or "map_Bump" not in mtl:
                print("FAIL: .mtl is missing newmtl/map_Kd/map_Bump")
                ok = False
        obj_head = open(baked_obj, encoding="utf-8", errors="replace").read(200)
        if "mtllib baked.mtl" not in obj_head:
            print("FAIL: OBJ has no mtllib line")
            ok = False
        if not any(name.endswith("_basecolor.png") for name in os.listdir(workdir)):
            print("FAIL: OBJ bake wrote no basecolor PNG")
            ok = False
    ok = run([exe, "--input", fixture, "--output", no_skin_output,
              "--target-quads", "8", "--no-transfer-skin", "--quiet"],
             "remesh without skin transfer") and ok
    if ok:
        # The detach path is part of the contract: no weights means no skin
        # reference, not a node pointing at a skin the mesh cannot drive.
        document, _ = read_glb(no_skin_output)
        nodes_with_skin = [node for node in document.get("nodes", []) if "skin" in node]
        if nodes_with_skin:
            print("FAIL: --no-transfer-skin left a node.skin reference")
            ok = False
        if not document.get("skins"):
            print("FAIL: --no-transfer-skin dropped the skins[] block")
            ok = False
    if ok:
        ok = run([sys.executable, gate, "--output", no_skin_output],
                 "no-skin BIN compaction") and ok
    return ok


def check_rigged_and_multi_scene(exe, workdir, gate, rigged_multi, multi_fixture):
    from asset_preservation_gate import read_glb

    rigged_multi_out = os.path.join(workdir, "rigged_multi_out.glb")
    ok = run([exe, "--input", rigged_multi, "--output", rigged_multi_out,
              "--target-quads", "60", "--quiet"], "remesh a rigged multi-node scene")
    if ok:
        document, _ = read_glb(rigged_multi_out)
        if len(document.get("nodes", [])) != 5 or not document.get("skins") or not document.get("animations"):
            print("FAIL: rigged multi-node scene lost nodes/skin/animation")
            ok = False
        if "AR_quads" not in (document.get("meshes", [{}])[0].get("extras") or {}):
            print("FAIL: rigged multi-node scene did not remesh the skinned mesh")
            ok = False
        if [5.0, 0.0, 0.0] not in [node.get("translation") for node in document.get("nodes", [])]:
            print("FAIL: rigged multi-node scene lost the added node translation")
            ok = False

    multi_output = os.path.join(workdir, "multi_out.glb")
    ok = run([exe, "--input", multi_fixture, "--output", multi_output,
              "--target-quads", "60", "--bake-textures", "--quiet"],
             "remesh the multi-mesh fixture (bake skipped by contract)") and ok
    if ok:
        document, _ = read_glb(multi_output)
        if len(document.get("meshes", [])) != 2:
            print("FAIL: multi-mesh output lost a mesh")
            ok = False
        for mesh in document.get("meshes", []):
            if "AR_quads" not in (mesh.get("extras") or {}):
                print("FAIL: multi-mesh output has an unremeshed mesh")
                ok = False
        translations = [node.get("translation") for node in document.get("nodes", [])]
        if [3.0, 0.0, 0.0] not in translations:
            print("FAIL: multi-mesh output lost the node translation")
            ok = False
    if ok:
        ok = run([sys.executable, gate, "--output", rigged_multi_out],
                 "rigged multi-node BIN compaction") and ok
        ok = run([sys.executable, gate, "--output", multi_output],
                 "multi-mesh BIN compaction") and ok
    return ok


def check_determinism_and_color_morph(exe, workdir, gate, fixture, cm_fixture):
    ok = True
    det_t1 = os.path.join(workdir, "det_t1.glb")
    det_t2 = os.path.join(workdir, "det_t2.glb")
    ok = run([exe, "--input", fixture, "--output", det_t1,
              "--target-quads", "8", "--threads", "1", "--quiet"],
             "deterministic export (--threads 1)") and ok
    ok = run([exe, "--input", fixture, "--output", det_t2,
              "--target-quads", "8", "--threads", "2", "--quiet"],
             "deterministic export (--threads 2)") and ok
    if ok:
        h1 = hashlib.sha256(open(det_t1, "rb").read()).hexdigest()
        h2 = hashlib.sha256(open(det_t2, "rb").read()).hexdigest()
        if h1 != h2:
            print("FAIL: --threads 1 (%s) and --threads 2 (%s) GLB outputs differ" % (h1, h2))
            ok = False

    cm_out_t1 = os.path.join(workdir, "color_morph_t1.glb")
    cm_out_t2 = os.path.join(workdir, "color_morph_t2.glb")
    cm_noskin = os.path.join(workdir, "color_morph_noskin.glb")
    ok = run([exe, "--input", cm_fixture, "--output", cm_out_t1,
              "--target-quads", "8", "--threads", "1", "--quiet"],
             "remesh COLOR_0 + morph targets (--threads 1)") and ok
    ok = run([exe, "--input", cm_fixture, "--output", cm_out_t2,
              "--target-quads", "8", "--threads", "2", "--quiet"],
             "remesh COLOR_0 + morph targets (--threads 2)") and ok
    ok = run([exe, "--input", cm_fixture, "--output", cm_noskin,
              "--target-quads", "8", "--no-transfer-skin", "--quiet"],
             "remesh COLOR_0 + morph targets without skin") and ok
    if ok:
        ok = run([sys.executable, gate, "--input", cm_fixture, "--output", cm_out_t1,
                  "--require-skin", "--require-tangent", "--require-color", "--require-morph-targets", "2"],
                 "COLOR_0 + morph targets preservation (skinned)") and ok
        ok = run([sys.executable, gate, "--input", cm_fixture, "--output", cm_noskin,
                  "--require-color", "--require-morph-targets", "2"],
                 "COLOR_0 + morph targets preservation (unskinned)") and ok
        ch1 = hashlib.sha256(open(cm_out_t1, "rb").read()).hexdigest()
        ch2 = hashlib.sha256(open(cm_out_t2, "rb").read()).hexdigest()
        if ch1 != ch2:
            print("FAIL: COLOR_0 + morph --threads 1 (%s) != --threads 2 (%s)" % (ch1, ch2))
            ok = False
    return ok



def _parse_glb_chunks(path):
    raw = open(path, "rb").read()
    magic, version, length = struct.unpack_from("<III", raw, 0)
    if magic != 0x46546C67 or version != 2 or length != len(raw):
        raise AssertionError("invalid GLB header: %s" % path)
    json_len, json_type = struct.unpack_from("<II", raw, 12)
    if json_type != 0x4E4F534A:
        raise AssertionError("missing JSON chunk: %s" % path)
    doc = json.loads(raw[20:20 + json_len].decode("utf-8"))
    bin_off = 20 + json_len
    bin_len, bin_type = struct.unpack_from("<II", raw, bin_off)
    if bin_type != 0x004E4942:
        raise AssertionError("missing BIN chunk: %s" % path)
    return doc, raw[bin_off + 8:bin_off + 8 + bin_len]


def _validate_compressed_glb(doc, bin_data, expect_quant, expect_meshopt):
    used = doc.get("extensionsUsed", [])
    req = doc.get("extensionsRequired", [])
    if expect_quant:
        assert "KHR_mesh_quantization" in used and "KHR_mesh_quantization" in req
    else:
        assert "KHR_mesh_quantization" not in used and "KHR_mesh_quantization" not in req
    if expect_meshopt:
        assert "EXT_meshopt_compression" in used and "EXT_meshopt_compression" in req
    else:
        assert "EXT_meshopt_compression" not in used and "EXT_meshopt_compression" not in req
    buffers = doc["buffers"]
    assert buffers[0]["byteLength"] == len(bin_data)
    for bv in doc.get("bufferViews", []):
        ext = (bv.get("extensions") or {}).get("EXT_meshopt_compression")
        if ext:
            assert bv["buffer"] >= 1
            assert ext["buffer"] == 0
            assert ext["byteOffset"] % 4 == 0
            assert ext["byteOffset"] + ext["byteLength"] <= len(bin_data)
            fb = buffers[bv["buffer"]]
            assert (fb.get("extensions") or {}).get("EXT_meshopt_compression", {}).get("fallback") is True
            assert bv.get("byteOffset", 0) + bv["byteLength"] <= fb["byteLength"]
        elif bv["buffer"] == 0:
            assert bv.get("byteOffset", 0) % 4 == 0
            assert bv.get("byteOffset", 0) + bv["byteLength"] <= len(bin_data)
    for acc in doc.get("accessors", []):
        if "min" in acc and "max" in acc:
            for lo, hi in zip(acc["min"], acc["max"]):
                assert lo <= hi
                if acc.get("normalized") and acc["componentType"] in (5120, 5121, 5122, 5123):
                    assert isinstance(lo, int) and isinstance(hi, int)


def check_gltf_quantize_and_meshopt(exe, workdir, fixture, multi_fixture):
    def _run_json(args):
        proc = subprocess.run([exe] + args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if proc.returncode != 0:
            raise AssertionError("CLI failed (%d): %s\n%s" % (proc.returncode, args, proc.stderr))
        events = [json.loads(line) for line in proc.stdout.splitlines() if line.startswith("{") and '"type":"result"' in line]
        if not events:
            raise AssertionError("missing result event for %s" % (args,))
        return events[-1]

    cube_obj = os.path.join(workdir, "cube.obj")
    verts = [(-1,-1,-1),(1,-1,-1),(1,1,-1),(-1,1,-1),(-1,-1,1),(1,-1,1),(1,1,1),(-1,1,1)]
    tris = [(1,2,3),(1,3,4),(5,7,6),(5,8,7),(1,5,6),(1,6,2),(2,6,7),(2,7,3),(3,7,8),(3,8,4),(4,8,5),(4,5,1)]
    with open(cube_obj, "w", encoding="utf-8") as handle:
        for v in verts:
            handle.write("v %d %d %d\n" % v)
        for t in tris:
            handle.write("f %d %d %d\n" % t)

    base_glb = os.path.join(workdir, "cube_base.glb")
    quant_glb = os.path.join(workdir, "cube_quant.glb")
    both_glb = os.path.join(workdir, "cube_both.glb")
    r_base = _run_json(["-i", cube_obj, "-o", base_glb, "--output-format", "glb", "-q", "400", "--json"])
    assert "bin_bytes_raw" not in r_base["asset"]
    _run_json(["-i", cube_obj, "-o", quant_glb, "--output-format", "glb", "-q", "400", "--gltf-quantize", "--json"])
    r_both = _run_json(["-i", cube_obj, "-o", both_glb, "--output-format", "glb", "-q", "400",
                        "--gltf-quantize", "--gltf-compress", "meshopt", "--json"])

    doc_b, bin_b = _parse_glb_chunks(base_glb)
    doc_q, bin_q = _parse_glb_chunks(quant_glb)
    doc_c, bin_c = _parse_glb_chunks(both_glb)
    _validate_compressed_glb(doc_b, bin_b, False, False)
    _validate_compressed_glb(doc_q, bin_q, True, False)
    _validate_compressed_glb(doc_c, bin_c, True, True)
    assert len(bin_c) < len(bin_b) * 0.5, "expected >=50%% BIN reduction (%d vs %d)" % (len(bin_c), len(bin_b))
    assert r_both["asset"]["bin_bytes_final"] == len(bin_c)
    assert r_both["asset"]["bin_bytes_raw"] >= len(bin_b)
    assert r_both["topology"]["exported"] == r_base["topology"]["exported"]

    # Check decoded quantized POSITION tolerance against float32 baseline.
    acc_b = doc_b["accessors"][doc_b["meshes"][0]["primitives"][0]["attributes"]["POSITION"]]
    bv_b = doc_b["bufferViews"][acc_b["bufferView"]]
    off_b = bv_b.get("byteOffset", 0) + acc_b.get("byteOffset", 0)
    acc_q = doc_q["accessors"][doc_q["meshes"][0]["primitives"][0]["attributes"]["POSITION"]]
    bv_q = doc_q["bufferViews"][acc_q["bufferView"]]
    off_q = bv_q.get("byteOffset", 0) + acc_q.get("byteOffset", 0)
    stride_q = bv_q.get("byteStride", 8)
    node_q = doc_q["nodes"][0]
    t_q, s_q = node_q["translation"], node_q["scale"]
    max_err = 0.0
    for i in range(acc_b["count"]):
        bx, by, bz = struct.unpack_from("<fff", bin_b, off_b + i * 12)
        qx, qy, qz = struct.unpack_from("<HHH", bin_q, off_q + i * stride_q)
        dx = (t_q[0] + s_q[0] * qx / 65535.0) - bx
        dy = (t_q[1] + s_q[1] * qy / 65535.0) - by
        dz = (t_q[2] + s_q[2] * qz / 65535.0) - bz
        err = (dx * dx + dy * dy + dz * dz) ** 0.5
        if err > max_err:
            max_err = err
    assert max_err < 1e-4, "quantized POSITION error too high: %.6e" % max_err

    # Rigged & multi-mesh GLB compression check.
    rig_out = os.path.join(workdir, "rig_compressed.glb")
    r_rig = _run_json(["-i", fixture, "-o", rig_out, "--output-format", "glb", "-q", "300",
                       "--gltf-quantize", "--gltf-compress", "meshopt", "--json"])
    doc_r, bin_r = _parse_glb_chunks(rig_out)
    _validate_compressed_glb(doc_r, bin_r, True, True)
    assert len(doc_r.get("skins", [])) >= 1 and len(doc_r.get("animations", [])) >= 1
    assert r_rig["asset"]["bin_bytes_final"] == len(bin_r)

    multi_out = os.path.join(workdir, "multi_compressed.glb")
    r_multi = _run_json(["-i", multi_fixture, "-o", multi_out, "--output-format", "glb", "-q", "300",
                         "--gltf-quantize", "--gltf-compress", "meshopt", "--json"])
    doc_m, bin_m = _parse_glb_chunks(multi_out)
    _validate_compressed_glb(doc_m, bin_m, True, True)
    assert r_multi["asset"]["bin_bytes_final"] == len(bin_m)
    print("gltf-quantize-compress: PASS (cube BIN %d -> %d, pos err %.2e)" % (len(bin_b), len(bin_c), max_err))
    return True


def check_extended_skin(exe, workdir, gate):
    """Remesh the extended-attributes fixture and require every attribute to survive.

    The fixture carries what a four-influence path cannot represent: an eight-bone skin split
    over JOINTS_0/JOINTS_1, a second UV channel, a morph target with NORMAL and
    TANGENT deltas, and two '_'-prefixed attributes.  Two runs are checked, because
    the switch is the feature: eight influences must write the second set, four
    must not write it and must still normalise to 1.
    """
    import make_extended_skin_fixture

    fixture = os.path.join(workdir, "extended_skin.glb")
    document, binary, _vertex_count, _triangle_count = make_extended_skin_fixture.build()
    make_extended_skin_fixture.write_glb(fixture, document, binary)
    checker = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                           "extended_attributes_check.py")
    ok = True
    for label, extra, expected in (("eight_influences", ["--max-bone-influences", "8"], "yes"),
                                   ("four_influences", [], "no")):
        output = os.path.join(workdir, "extended_%s.glb" % label)
        result = subprocess.run([exe, "--input", fixture, "--output", output,
                                 "--target-quads", "800", "--quiet"] + extra,
                                capture_output=True, text=True)
        if result.returncode != 0:
            print("extended-skin: %s run failed (%d)" % (label, result.returncode))
            print(result.stderr[-2000:])
            ok = False
            continue
        preserved = subprocess.run([sys.executable, gate, "--output", output, "--input", fixture,
                                    "--require-skin", "--require-tangent", "--require-morph-targets", "1"],
                                   capture_output=True, text=True)
        if preserved.returncode != 0:
            print("extended-skin: %s asset gate failed" % label)
            print(preserved.stdout[-2000:])
            ok = False
        attributes = subprocess.run([sys.executable, checker, output,
                                     "--expect-second-set", expected],
                                    capture_output=True, text=True)
        print(attributes.stdout.strip())
        if attributes.returncode != 0:
            print(attributes.stderr[-2000:])
            ok = False
        # The report has to name the limit the run used: it is the one place a
        # caller can see that eight influences were asked for, and how much a
        # four-influence run had to drop.
        reported = subprocess.run([exe, "--input", fixture, "--output", output,
                                   "--target-quads", "800", "--json", "--quiet"] + extra,
                                  capture_output=True, text=True)
        skin = None
        for line in reported.stdout.splitlines():
            try:
                event = json.loads(line)
            except ValueError:
                continue
            if event.get("type") == "result":
                skin = event.get("skin")
        if skin is None:
            print("extended-skin: %s run emitted no result event" % label)
            ok = False
        else:
            wanted = 8 if expected == "yes" else 4
            if skin.get("max_influences") != wanted:
                print("extended-skin: %s reported max_influences %r, wanted %d"
                      % (label, skin.get("max_influences"), wanted))
                ok = False
            if expected == "yes" and not skin.get("second_set"):
                print("extended-skin: %s reported no second set" % label)
                ok = False
    print("extended-skin: %s" % ("PASS" if ok else "FAIL"))
    return ok

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True)
    parser.add_argument("--keep", action="store_true", help="keep the temporary directory")
    parser.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1),
                        help="parallel worker threads for independent fixture checks")
    arguments = parser.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    _ensure_sys_path(os.path.join(root, "tools"))
    _ensure_sys_path(os.path.join(root, "tools", "fixtures"))
    # Eagerly import shared helper modules on the main thread before spawning workers.
    import asset_preservation_gate  # noqa: F401
    import make_glb_fixture  # noqa: F401
    import make_extended_skin_fixture  # noqa: F401

    fixture_tool = os.path.join(root, "tools", "fixtures", "make_glb_fixture.py")
    multi_tool = os.path.join(root, "tools", "fixtures", "make_multi_fixture.py")
    gate = os.path.join(root, "tools", "asset_preservation_gate.py")
    workdir = tempfile.mkdtemp(prefix="ar-assets-")
    fixtures_dir = os.path.join(workdir, "fixtures")
    os.makedirs(fixtures_dir, exist_ok=True)
    fixture = os.path.join(fixtures_dir, "skinned_multi_material.glb")
    rigged_multi = os.path.join(fixtures_dir, "rigged_multi.glb")
    multi_fixture = os.path.join(fixtures_dir, "multi.glb")
    cm_fixture = os.path.join(fixtures_dir, "color_morph.glb")
    ok = True
    try:
        ok = run([sys.executable, fixture_tool, "--output", fixture], "generate the fixture") and ok
        ok = run([sys.executable, multi_tool, "--output", multi_fixture], "generate the multi-mesh fixture") and ok
        if ok:
            write_extra_node(fixture, rigged_multi)
            write_color_and_morph_fixture(fixture, cm_fixture)
        if not ok:
            print("asset gate: FAIL")
            return 1

        tasks = [
            ("geometric_bake", lambda d: check_geometric_bake(arguments.exe, d, gate, rigged_multi)),
            ("lods_shared_bake", lambda d: check_lods_shared_bake(arguments.exe, d, gate, fixture)),
            ("multi_mesh_bake", lambda d: check_multi_mesh_bake(arguments.exe, d, fixture)),
            ("texture_channels", lambda d: check_texture_channels(arguments.exe, d)),
            ("lods_enhanced", lambda d: check_lods_enhanced(arguments.exe, d, gate, rigged_multi)),
            ("mirrored_bake", lambda d: check_mirrored_bake(arguments.exe, d, fixture)),
            ("core_preservation", lambda d: check_core_preservation(arguments.exe, d, gate, fixture)),
            ("vertex_reorder", lambda d: check_vertex_reorder(fixture, arguments.exe, d)),
            ("determinism_color_morph", lambda d: check_determinism_and_color_morph(
                arguments.exe, d, gate, fixture, cm_fixture)),
            ("scenes_multi", lambda d: check_rigged_and_multi_scene(
                arguments.exe, d, gate, rigged_multi, multi_fixture)),
            ("intent_map_overrides", lambda d: check_intent_map_overrides(arguments.exe, d, gate, rigged_multi)),
            ("branching_rig_intent", lambda d: check_branching_rig_intent(arguments.exe, d, gate)),
            ("gltf_quantize_compress", lambda d: check_gltf_quantize_and_meshopt(arguments.exe, d, fixture, multi_fixture)),
            ("extended_skin", lambda d: check_extended_skin(arguments.exe, d, gate)),
        ]

        def _run_task(name, fn):
            sub = os.path.join(workdir, name)
            os.makedirs(sub, exist_ok=True)
            try:
                return name, bool(fn(sub))
            except Exception as exc:
                traceback.print_exc()
                print("FAIL: %s raised %s" % (name, exc))
                return name, False

        max_workers = max(1, arguments.jobs)
        with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
            futures = [pool.submit(_run_task, name, fn) for name, fn in tasks]
            for future in concurrent.futures.as_completed(futures):
                _name, passed = future.result()
                ok = ok and passed
    finally:
        if not arguments.keep:
            import shutil
            shutil.rmtree(workdir, ignore_errors=True)
        else:
            print("kept:", workdir)
    print("asset gate: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())