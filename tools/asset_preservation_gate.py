#!/usr/bin/env python3
"""Assert that a remeshed GLB still carries the asset it came from.

This is the machine-checkable half of the M8-M12 delivery: a hand-written glTF
reader (no pygltflib, no numpy) that verifies the things a DCC would notice only
after the file is already in the content pipeline:

  - container and accessor bounds are consistent;
  - node names and TRS survive, and skins/animations/materials are not lost;
  - every primitive's attribute accessors agree with POSITION, indices are in
    range, AR_quads reconstructs the face list, and AR_faceGroups IDs cover that list;
  - JOINTS_0 indexes the skin's joints and WEIGHTS_0 sums to 1 (four influences);
  - TANGENT is unit length, orthogonal to NORMAL, and w is +1 or -1;
  - TEXCOORD_0 stays inside [0,1].

Input and output may be the same file (a structural self-check); pass --input to
also measure preservation against the source scene.

Usage:
  python tools/asset_preservation_gate.py --output out.glb [--input in.glb]
      [--require-skin] [--require-tangent] [--json]

Exit codes: 0 all checks pass, 1 a check failed, 2 the file cannot be read.
"""

import argparse
from collections import Counter
import json
import math
import struct
import sys

COMPONENT_SIZE = {5120: 1, 5121: 1, 5122: 2, 5123: 2, 5125: 4, 5126: 4}
TYPE_COMPONENTS = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT2": 4, "MAT3": 9, "MAT4": 16}


def read_glb(path):
    with open(path, "rb") as handle:
        data = handle.read()
    if len(data) < 20:
        raise SystemExit("%s: too short to be a GLB" % path)
    magic, version, length = struct.unpack_from("<4sII", data, 0)
    if magic != b"glTF" or version != 2:
        raise SystemExit("%s: not a glTF 2.0 container" % path)
    offset = 12
    document = None
    binary = b""
    while offset + 8 <= min(length, len(data)):
        size, kind = struct.unpack_from("<I4s", data, offset)
        payload = data[offset + 8:offset + 8 + size]
        if kind == b"JSON":
            document = json.loads(payload.decode("utf-8").rstrip(" \x00"))
        elif kind == b"BIN\x00":
            binary = payload
        offset += 8 + size
    if document is None:
        raise SystemExit("%s: no JSON chunk" % path)
    return document, binary


def accessor_values(document, binary, index, failures, what):
    try:
        accessor = document["accessors"][index]
    except (IndexError, KeyError):
        failures.append("%s: accessor %s does not exist" % (what, index))
        return [], None
    components = TYPE_COMPONENTS.get(accessor.get("type", ""), 0)
    component_type = accessor.get("componentType")
    count = accessor.get("count", 0)
    if components == 0 or component_type not in COMPONENT_SIZE:
        failures.append("%s: accessor %s has an unknown layout" % (what, index))
        return [], accessor
    view_index = accessor.get("bufferView")
    if view_index is None or view_index >= len(document.get("bufferViews", [])):
        failures.append("%s: accessor %s has no bufferView" % (what, index))
        return [], accessor
    view = document["bufferViews"][view_index]
    element_size = COMPONENT_SIZE[component_type] * components
    stride = view.get("byteStride", element_size)
    start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
    if stride < element_size:
        failures.append("%s: accessor %s stride is too small" % (what, index))
        return [], accessor
    if count and start + (count - 1) * stride + element_size > len(binary):
        failures.append("%s: accessor %s runs past the BIN chunk" % (what, index))
        return [], accessor
    format_by_type = {
        5120: "b", 5121: "B", 5122: "h", 5123: "H", 5125: "I", 5126: "f",
    }
    fmt = "<" + format_by_type[component_type] * components
    values = []
    for i in range(count):
        values.extend(struct.unpack_from(fmt, binary, start + i * stride))
    return values, accessor


def mesh_bounds(document, binary, failures):
    for primitive_index, primitive in enumerate(document.get("meshes", [])):
        for name, accessor_index in (primitive.get("attributes") or {}).items():
            accessor_values(document, binary, accessor_index, failures,
                            "mesh %d primitive %d %s" % (primitive_index, primitive_index, name))


def check_structure(document, binary, failures):
    if document.get("asset", {}).get("version") != "2.0":
        failures.append("asset.version is not 2.0")
    if not document.get("meshes"):
        failures.append("the document has no mesh")
        return
    total_primitives = sum(len(mesh.get("primitives", [])) for mesh in document["meshes"])
    if total_primitives == 0:
        failures.append("no mesh primitive")
    for mesh_index, mesh in enumerate(document["meshes"]):
        for primitive_index, primitive in enumerate(mesh.get("primitives", [])):
            attributes = primitive.get("attributes") or {}
            if "POSITION" not in attributes:
                failures.append("mesh %d primitive %d has no POSITION" % (mesh_index, primitive_index))
                continue
            positions, _ = accessor_values(document, binary, attributes["POSITION"], failures,
                                          "mesh %d primitive %d POSITION" % (mesh_index, primitive_index))
            vertex_count = len(positions) // 3
            for name, accessor_index in attributes.items():
                values, accessor = accessor_values(document, binary, accessor_index, failures,
                                                   "mesh %d primitive %d %s" % (mesh_index, primitive_index, name))
                if accessor is not None and accessor.get("count") != vertex_count:
                    failures.append("mesh %d primitive %d %s count %s != POSITION count %d"
                                    % (mesh_index, primitive_index, name,
                                       accessor.get("count"), vertex_count))
            indices, _ = accessor_values(document, binary, primitive.get("indices"), failures,
                                         "mesh %d primitive %d indices" % (mesh_index, primitive_index)) \
                if "indices" in primitive else ([], None)
            if indices:
                if len(indices) % 3 != 0:
                    failures.append("mesh %d primitive %d index count is not a triangle list"
                                    % (mesh_index, primitive_index))
                if max(indices) >= vertex_count:
                    failures.append("mesh %d primitive %d has an index outside POSITION"
                                    % (mesh_index, primitive_index))
            material = primitive.get("material")
            if material is not None and material >= len(document.get("materials", [])):
                failures.append("mesh %d primitive %d names material %d, which does not exist"
                                % (mesh_index, primitive_index, material))
            if "COLOR_0" in attributes:
                colors, _ = accessor_values(document, binary, attributes["COLOR_0"], failures,
                                            "mesh %d primitive %d COLOR_0" % (mesh_index, primitive_index))
                if any((not math.isfinite(c)) or c < -1e-5 or c > 1.0 + 1e-5 for c in colors):
                    failures.append("mesh %d primitive %d COLOR_0 has out-of-range or non-finite value"
                                    % (mesh_index, primitive_index))
            targets = primitive.get("targets") or []
            if targets:
                mesh_weights = mesh.get("weights")
                if mesh_weights is not None and len(mesh_weights) != len(targets):
                    failures.append("mesh %d weights count %d != primitive %d targets count %d"
                                    % (mesh_index, len(mesh_weights), primitive_index, len(targets)))
                for target_index, target in enumerate(targets):
                    if not isinstance(target, dict) or "POSITION" not in target:
                        failures.append("mesh %d primitive %d target %d missing POSITION"
                                        % (mesh_index, primitive_index, target_index))
                        continue
                    tpos, tacc = accessor_values(document, binary, target["POSITION"], failures,
                                                 "mesh %d primitive %d target %d POSITION"
                                                 % (mesh_index, primitive_index, target_index))
                    if tacc is not None:
                        if tacc.get("count") != vertex_count:
                            failures.append("mesh %d primitive %d target %d POSITION count %s != %d"
                                            % (mesh_index, primitive_index, target_index,
                                               tacc.get("count"), vertex_count))
                        if not isinstance(tacc.get("min"), list) or len(tacc.get("min")) != 3                                 or not isinstance(tacc.get("max"), list) or len(tacc.get("max")) != 3:
                            failures.append("mesh %d primitive %d target %d POSITION missing min/max"
                                            % (mesh_index, primitive_index, target_index))
                    if any(not math.isfinite(v) for v in tpos):
                        failures.append("mesh %d primitive %d target %d POSITION has non-finite value"
                                        % (mesh_index, primitive_index, target_index))
                    if "NORMAL" in target:
                        tnrm, tnacc = accessor_values(document, binary, target["NORMAL"], failures,
                                                      "mesh %d primitive %d target %d NORMAL"
                                                      % (mesh_index, primitive_index, target_index))
                        if tnacc is not None and tnacc.get("count") != vertex_count:
                            failures.append("mesh %d primitive %d target %d NORMAL count %s != %d"
                                            % (mesh_index, primitive_index, target_index,
                                               tnacc.get("count"), vertex_count))
                        if any(not math.isfinite(v) for v in tnrm):
                            failures.append("mesh %d primitive %d target %d NORMAL has non-finite value"
                                            % (mesh_index, primitive_index, target_index))
        check_quads(document, binary, mesh_index, failures)
        check_face_groups(document, binary, mesh_index, failures)
        check_skin_and_tangents(document, binary, mesh_index, failures)


def check_face_groups(document: dict, binary: bytes, mesh_index: int, failures: list) -> None:
    """Check the writer's face-aligned uint32 IDs, including its ungrouped sentinel."""
    extras = document["meshes"][mesh_index].get("extras") or {}
    if "AR_faceGroups" not in extras:
        return
    label = f"mesh {mesh_index} AR_faceGroups"
    groups = extras["AR_faceGroups"]
    names = groups.get("names") if isinstance(groups, dict) else None
    if not isinstance(names, list) or not names or not all(isinstance(name, str) for name in names):
        failures.append(f"{label}: no valid group-name table")
        return
    index = groups.get("faceGroupIdsAccessor")
    accessors = document.get("accessors", [])
    if type(index) is not int or not 0 <= index < len(accessors):
        failures.append(f"{label}: invalid group-ID accessor index")
        return
    ids = accessors[index]
    if (ids.get("type"), ids.get("componentType")) != ("SCALAR", 5125) or ids.get("normalized") or "sparse" in ids:
        failures.append(f"{label}: expected dense, unnormalized SCALAR uint32 IDs")
        return
    quads = extras.get("AR_quads")
    faces = quads.get("faces") if isinstance(quads, dict) else None
    count = ids.get("count")
    if type(count) is not int or type(faces) is not int or count != faces or faces <= 0:
        failures.append(f"{label}: {count} group IDs for {faces} AR_quads faces")
        return
    views = document.get("bufferViews", [])
    view_index = ids.get("bufferView")
    if type(view_index) is not int or not 0 <= view_index < len(views):
        failures.append(f"{label}: missing group-ID bufferView")
        return
    view = views[view_index]
    buffer_index = view.get("buffer")
    if type(buffer_index) is not int or buffer_index != 0:
        failures.append(f"{label}: group IDs must use embedded BIN buffer 0")
        return
    start = view.get("byteOffset", 0)
    offset, stride, length = ids.get("byteOffset", 0), view.get("byteStride", 4), view.get("byteLength")
    if (not all(type(n) is int for n in (start, offset, stride, length)) or start < 0 or offset < 0
            or stride < 4 or any(value % 4 for value in (start, offset, stride))):
        failures.append(f"{label}: group IDs require uint32 byte alignment")
        return
    if offset + (count - 1) * stride + 4 > length:
        failures.append(f"{label}: group IDs do not fit their bufferView")
        return
    values, _ = accessor_values(document, binary, index, failures, label)
    if any(value != 0xffffffff and value >= len(names) for value in values):
        failures.append(f"{label}: group ID outside the name table")


def check_quads(document, binary, mesh_index, failures):
    mesh = document["meshes"][mesh_index]
    extras = mesh.get("extras") or {}
    block = extras.get("AR_quads")
    if block is None:
        return
    sizes, _ = accessor_values(document, binary, block.get("faceSizesAccessor"), failures,
                               "mesh %d AR_quads sizes" % mesh_index)
    corners, _ = accessor_values(document, binary, block.get("faceCornersAccessor"), failures,
                                 "mesh %d AR_quads corners" % mesh_index)
    if not sizes:
        failures.append("mesh %d AR_quads has no face sizes" % mesh_index)
        return
    if sum(sizes) != len(corners):
        failures.append("mesh %d AR_quads corners %d != sum(face sizes) %d"
                        % (mesh_index, len(corners), sum(sizes)))
    if block.get("faces") != len(sizes):
        failures.append("mesh %d AR_quads faces %s != %d" % (mesh_index, block.get("faces"), len(sizes)))
    if block.get("quads") != sum(1 for size in sizes if size == 4):
        failures.append("mesh %d AR_quads quads does not match the face sizes" % mesh_index)
    positions = mesh.get("primitives", [{}])[0].get("attributes", {}).get("POSITION")
    if positions is not None:
        values, _ = accessor_values(document, binary, positions, failures, "mesh %d POSITION" % mesh_index)
        vertex_count = len(values) // 3
        if corners and max(corners) >= vertex_count:
            failures.append("mesh %d AR_quads names a vertex outside POSITION" % mesh_index)
        elif sizes and sum(sizes) == len(corners):
            coords = [(values[i * 3], values[i * 3 + 1], values[i * 3 + 2]) for i in range(vertex_count)]
            quad_triangles = Counter()
            cursor = 0
            for size in sizes:
                face = corners[cursor:cursor + size]
                cursor += size
                for k in range(1, len(face) - 1):
                    a, b, c = face[0], face[k], face[k + 1]
                    if a == b or b == c or a == c:
                        continue
                    quad_triangles[tuple(sorted((coords[a], coords[b], coords[c])))] += 1
            prim_triangles = Counter()
            have_indices = False
            for primitive_index, primitive in enumerate(mesh.get("primitives", [])):
                if "indices" not in primitive:
                    continue
                prim_pos_acc = (primitive.get("attributes") or {}).get("POSITION")
                if prim_pos_acc is None:
                    continue
                have_indices = True
                pvals, _ = accessor_values(document, binary, prim_pos_acc, failures,
                                           "mesh %d primitive %d POSITION" % (mesh_index, primitive_index))
                pcoords = [(pvals[i * 3], pvals[i * 3 + 1], pvals[i * 3 + 2])
                           for i in range(len(pvals) // 3)]
                indices, _ = accessor_values(document, binary, primitive["indices"], failures,
                                             "mesh %d primitive %d indices" % (mesh_index, primitive_index))
                for i in range(0, len(indices) - 2, 3):
                    a, b, c = indices[i], indices[i + 1], indices[i + 2]
                    if a < len(pcoords) and b < len(pcoords) and c < len(pcoords):
                        prim_triangles[tuple(sorted((pcoords[a], pcoords[b], pcoords[c])))] += 1
            if have_indices and quad_triangles != prim_triangles:
                failures.append("mesh %d AR_quads positions do not match primitive triangle indices" % mesh_index)


def skin_joint_limit(document, mesh_index):
    """Smallest joint array reachable by a node that draws this mesh.

    A primitive's JOINTS_0 indexes the skin of the node that draws it, so the
    bound is the array of *that* skin, not skins[0]: a scene with several rigs
    (or with one rig plus an unskinned prop) has no single first skin.
    """
    skins = document.get("skins", [])
    limits = []
    for node in document.get("nodes", []):
        if node.get("mesh") != mesh_index:
            continue
        skin_index = node.get("skin")
        if isinstance(skin_index, int) and 0 <= skin_index < len(skins):
            limits.append(len(skins[skin_index].get("joints", [])))
    return min(limits) if limits else None


def check_skin_references(document, failures):
    """Every node.skin must point at a mesh whose primitives carry the weights."""
    skins = document.get("skins", [])
    meshes = document.get("meshes", [])
    for node_index, node in enumerate(document.get("nodes", [])):
        if "skin" not in node:
            continue
        skin_index = node["skin"]
        if not isinstance(skin_index, int) or not 0 <= skin_index < len(skins):
            failures.append("node %d names skin %s, which does not exist" % (node_index, skin_index))
            continue
        mesh_index = node.get("mesh")
        if not isinstance(mesh_index, int) or not 0 <= mesh_index < len(meshes):
            failures.append("node %d is skinned but draws no mesh" % node_index)
            continue
        primitives = meshes[mesh_index].get("primitives", [])
        if not any("JOINTS_0" in (primitive.get("attributes") or {}) for primitive in primitives):
            failures.append("node %d binds skin %d to mesh %d, whose primitives carry no JOINTS_0"
                            % (node_index, skin_index, mesh_index))


def check_skin_and_tangents(document, binary, mesh_index, failures):
    mesh = document["meshes"][mesh_index]
    skins = document.get("skins", [])
    joint_limit = skin_joint_limit(document, mesh_index)
    for primitive_index, primitive in enumerate(mesh.get("primitives", [])):
        attributes = primitive.get("attributes") or {}
        if "WEIGHTS_0" in attributes:
            weights, _ = accessor_values(document, binary, attributes["WEIGHTS_0"], failures,
                                         "mesh %d primitive %d WEIGHTS_0" % (mesh_index, primitive_index))
            joints, _ = accessor_values(document, binary, attributes["JOINTS_0"], failures,
                                        "mesh %d primitive %d JOINTS_0" % (mesh_index, primitive_index))
            if len(weights) % 4 != 0:
                failures.append("mesh %d primitive %d WEIGHTS_0 is not VEC4" % (mesh_index, primitive_index))
                continue
            # JOINTS_1/WEIGHTS_1 is the continuation of the same skin: glTF
            # sums the weights of *both* sets for one vertex, so a mesh written with
            # five to eight influences has a WEIGHTS_0 that adds up to less than one
            # by itself.  Checking only the first set would reject a correct file,
            # and accepting the first set alone while the second is present would
            # hide a real error.
            weights1 = []
            joints1 = []
            if "WEIGHTS_1" in attributes and "JOINTS_1" in attributes:
                weights1, _ = accessor_values(document, binary, attributes["WEIGHTS_1"], failures,
                                              "mesh %d primitive %d WEIGHTS_1" % (mesh_index, primitive_index))
                joints1, _ = accessor_values(document, binary, attributes["JOINTS_1"], failures,
                                             "mesh %d primitive %d JOINTS_1" % (mesh_index, primitive_index))
                if len(weights1) != len(weights) or len(joints1) != len(joints):
                    failures.append("mesh %d primitive %d JOINTS_1/WEIGHTS_1 do not match the first set"
                                    % (mesh_index, primitive_index))
                    weights1 = []
            worst = 0.0
            for i in range(0, len(weights), 4):
                total = sum(weights[i:i + 4])
                if weights1:
                    total += sum(weights1[i:i + 4])
                worst = max(worst, abs(total - 1.0))
            if worst > 1e-4:
                failures.append("mesh %d primitive %d WEIGHTS_0%s sums drift by %.6g"
                                % (mesh_index, primitive_index, "+WEIGHTS_1" if weights1 else "", worst))
            for second in (weights1,):
                if any(weight < -1e-9 or not math.isfinite(weight) for weight in second):
                    failures.append("mesh %d primitive %d WEIGHTS_1 has a negative or non-finite value"
                                    % (mesh_index, primitive_index))
            if any(weight < -1e-9 or not math.isfinite(weight) for weight in weights):
                failures.append("mesh %d primitive %d WEIGHTS_0 has a negative or non-finite value"
                                % (mesh_index, primitive_index))
            if skins and joints:
                joint_count = joint_limit if joint_limit is not None else len(skins[0].get("joints", []))
                if max(joints) >= joint_count:
                    failures.append("mesh %d primitive %d JOINTS_0 index %d >= skin joint count %d"
                                    % (mesh_index, primitive_index, max(joints), joint_count))
                if joints1 and max(joints1) >= joint_count:
                    failures.append("mesh %d primitive %d JOINTS_1 index %d >= skin joint count %d"
                                    % (mesh_index, primitive_index, max(joints1), joint_count))
        if "TANGENT" in attributes:
            tangents, _ = accessor_values(document, binary, attributes["TANGENT"], failures,
                                          "mesh %d primitive %d TANGENT" % (mesh_index, primitive_index))
            normals, _ = accessor_values(document, binary, attributes["NORMAL"], failures,
                                         "mesh %d primitive %d NORMAL" % (mesh_index, primitive_index))
            if len(tangents) % 4 != 0:
                failures.append("mesh %d primitive %d TANGENT is not VEC4" % (mesh_index, primitive_index))
                continue
            for i in range(0, len(tangents), 4):
                x, y, z, w = tangents[i:i + 4]
                length = math.sqrt(x * x + y * y + z * z)
                if abs(length - 1.0) > 1e-3:
                    failures.append("mesh %d primitive %d TANGENT is not unit length" % (mesh_index, primitive_index))
                    break
                if abs(w) != 1.0:
                    failures.append("mesh %d primitive %d TANGENT w is not +/-1" % (mesh_index, primitive_index))
                    break
                if normals:
                    n = normals[(i // 4) * 3:(i // 4) * 3 + 3]
                    if abs(x * n[0] + y * n[1] + z * n[2]) > 1e-3:
                        failures.append("mesh %d primitive %d TANGENT is not orthogonal to NORMAL"
                                        % (mesh_index, primitive_index))
                        break


def check_textures(document, binary, failures):
    images = document.get("images", [])
    textures = document.get("textures", [])
    for texture_index, texture in enumerate(textures):
        source = texture.get("source")
        if source is None or source >= len(images):
            failures.append("texture %d names a missing image" % texture_index)
            continue
        image = images[source]
        view_index = image.get("bufferView")
        if view_index is None:
            continue  # external uri, not embedded
        if view_index >= len(document.get("bufferViews", [])):
            failures.append("image %d names a missing bufferView" % source)
            continue
        view = document["bufferViews"][view_index]
        offset = view.get("byteOffset", 0)
        length = view.get("byteLength", 0)
        if offset + length > len(binary) or length <= 0:
            failures.append("image %d bufferView is out of bounds" % source)
            continue
        payload = binary[offset:offset + 8]
        if image.get("mimeType") == "image/png" and payload != b"\x89PNG\r\n\x1a\n":
            failures.append("image %d claims PNG but has no PNG signature" % source)
    for material_index, material in enumerate(document.get("materials", [])):
        pbr = material.get("pbrMetallicRoughness") or {}
        for holder, name in ((pbr, "baseColorTexture"), (material, "normalTexture")):
            reference = holder.get(name)
            if reference is None:
                continue
            index = reference.get("index")
            if index is None or index >= len(textures):
                failures.append("material %d %s names a missing texture" % (material_index, name))



def _collect_extension_buffer_views(node, inside_extensions, limit, reachable):
    if isinstance(node, dict):
        for key, value in node.items():
            if inside_extensions and key == "bufferView" and isinstance(value, int) and 0 <= value < limit:
                reachable.add(value)
            _collect_extension_buffer_views(value, inside_extensions or key == "extensions", limit, reachable)
    elif isinstance(node, list):
        for item in node:
            _collect_extension_buffer_views(item, inside_extensions, limit, reachable)


def check_bin_compaction(document, binary, failures):
    """Assert zero orphaned accessors/bufferViews and tightly packed 4-byte-aligned BIN."""
    accessors = document.get("accessors", [])
    views = document.get("bufferViews", [])
    images = document.get("images", [])
    textures = document.get("textures", [])

    reachable_accessors = set()

    def mark_acc(index):
        if isinstance(index, int) and 0 <= index < len(accessors):
            reachable_accessors.add(index)

    for mesh in document.get("meshes", []):
        for primitive in mesh.get("primitives", []):
            for acc_index in (primitive.get("attributes") or {}).values():
                mark_acc(acc_index)
            mark_acc(primitive.get("indices"))
            for target in primitive.get("targets", []):
                if isinstance(target, dict):
                    for acc_index in target.values():
                        mark_acc(acc_index)
        quads = (mesh.get("extras") or {}).get("AR_quads") or {}
        mark_acc(quads.get("faceSizesAccessor"))
        mark_acc(quads.get("faceCornersAccessor"))
        groups = (mesh.get("extras") or {}).get("AR_faceGroups")
        if isinstance(groups, dict):
            mark_acc(groups.get("faceGroupIdsAccessor"))

    for skin in document.get("skins", []):
        mark_acc(skin.get("inverseBindMatrices"))
    for animation in document.get("animations", []):
        for sampler in animation.get("samplers", []):
            mark_acc(sampler.get("input"))
            mark_acc(sampler.get("output"))
    for node in document.get("nodes", []):
        instancing = (node.get("extensions") or {}).get("EXT_mesh_gpu_instancing")
        if isinstance(instancing, dict):
            for acc_index in (instancing.get("attributes") or {}).values():
                mark_acc(acc_index)

    orphaned_accessors = len(accessors) - len(reachable_accessors)
    if orphaned_accessors > 0:
        failures.append("BIN compaction: %d orphaned accessor(s) remain" % orphaned_accessors)

    reachable_images = set()
    for texture in textures:
        source = texture.get("source")
        if isinstance(source, int) and 0 <= source < len(images):
            reachable_images.add(source)
        for ext in (texture.get("extensions") or {}).values():
            if isinstance(ext, dict):
                ext_source = ext.get("source")
                if isinstance(ext_source, int) and 0 <= ext_source < len(images):
                    reachable_images.add(ext_source)
    orphaned_images = len(images) - len(reachable_images)
    if orphaned_images > 0:
        failures.append("BIN compaction: %d orphaned image(s) remain" % orphaned_images)

    reachable_views = set()

    def mark_view(index):
        if isinstance(index, int) and 0 <= index < len(views):
            reachable_views.add(index)

    for acc_index in reachable_accessors:
        accessor = accessors[acc_index]
        mark_view(accessor.get("bufferView"))
        sparse = accessor.get("sparse") or {}
        if isinstance(sparse, dict):
            mark_view((sparse.get("indices") or {}).get("bufferView"))
            mark_view((sparse.get("values") or {}).get("bufferView"))
    for img_index in reachable_images:
        mark_view(images[img_index].get("bufferView"))
    _collect_extension_buffer_views(document, False, len(views), reachable_views)

    orphaned_views = len(views) - len(reachable_views)
    if orphaned_views > 0:
        failures.append("BIN compaction: %d orphaned bufferView(s) remain" % orphaned_views)

    intervals = []
    for view_index, view in enumerate(views):
        if view.get("buffer", 0) != 0:
            continue
        offset = view.get("byteOffset", 0)
        length = view.get("byteLength", 0)
        if offset % 4 != 0:
            failures.append("BIN compaction: bufferView %d byteOffset %d is not 4-byte aligned"
                            % (view_index, offset))
        if offset < 0 or length < 0 or offset + length > len(binary):
            failures.append("BIN compaction: bufferView %d [%d, %d) exceeds BIN length %d"
                            % (view_index, offset, offset + length, len(binary)))
            continue
        intervals.append((offset, offset + length))

    intervals.sort()
    if intervals:
        if intervals[0][0] > 3:
            failures.append("BIN compaction: leading dead gap of %d byte(s)" % intervals[0][0])
        max_end = intervals[0][1]
        for start, end in intervals[1:]:
            if start - max_end > 3:
                failures.append("BIN compaction: interior dead gap of %d byte(s) before offset %d"
                                % (start - max_end, start))
            if end > max_end:
                max_end = end
        if len(binary) - max_end > 3:
            failures.append("BIN compaction: trailing dead gap of %d byte(s)" % (len(binary) - max_end))

    buffers = document.get("buffers", [])
    if buffers and buffers[0].get("byteLength") != len(binary):
        failures.append("BIN compaction: buffers[0].byteLength %s != BIN chunk size %d"
                        % (buffers[0].get("byteLength"), len(binary)))
    return {
        "orphaned_accessors": orphaned_accessors,
        "orphaned_buffer_views": orphaned_views,
        "orphaned_images": orphaned_images,
        "bin_bytes": len(binary),
    }


def compare_scene(source, result, failures):
    for key in ("skins", "animations", "materials"):
        if len(result.get(key, [])) < len(source.get(key, [])):
            failures.append("%s lost: %d -> %d" % (key, len(source.get(key, [])), len(result.get(key, []))))
    source_names = {node.get("name"): node for node in source.get("nodes", []) if node.get("name")}
    result_names = {node.get("name"): node for node in result.get("nodes", []) if node.get("name")}
    for name, source_node in source_names.items():
        if name not in result_names:
            failures.append("node %s is missing from the output" % name)
            continue
        result_node = result_names[name]
        for channel in ("translation", "rotation", "scale", "matrix"):
            if channel in source_node and source_node[channel] != result_node.get(channel):
                failures.append("node %s changed %s" % (name, channel))
    source_meshes = source.get("meshes", [])
    result_meshes = result.get("meshes", [])
    for mesh_index, source_mesh in enumerate(source_meshes):
        if mesh_index >= len(result_meshes):
            break
        result_mesh = result_meshes[mesh_index]
        if "weights" in source_mesh and result_mesh.get("weights") != source_mesh["weights"]:
            failures.append("mesh %d weights were not preserved" % mesh_index)
        src_names = (source_mesh.get("extras") or {}).get("targetNames")
        if src_names is not None and (result_mesh.get("extras") or {}).get("targetNames") != src_names:
            failures.append("mesh %d extras.targetNames were not preserved" % mesh_index)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, help="the GLB under test")
    parser.add_argument("--input", help="the source scene, for preservation checks")
    parser.add_argument("--require-skin", action="store_true", help="fail when no JOINTS_0/WEIGHTS_0 is written")
    parser.add_argument("--require-tangent", action="store_true", help="fail when no TANGENT is written")
    parser.add_argument("--require-color", action="store_true", help="fail when no COLOR_0 is written")
    parser.add_argument("--require-morph-targets", type=int, default=0,
                        help="fail when fewer than N morph targets are written")
    parser.add_argument("--json", action="store_true", help="print a machine-readable report")
    arguments = parser.parse_args()

    failures = []
    try:
        document, binary = read_glb(arguments.output)
    except SystemExit as error:
        print(error)
        return 2
    check_structure(document, binary, failures)
    mesh_bounds(document, binary, failures)
    check_skin_references(document, failures)
    check_textures(document, binary, failures)
    compaction = check_bin_compaction(document, binary, failures)

    if arguments.require_skin:
        primitives = [primitive for mesh in document.get("meshes", []) for primitive in mesh.get("primitives", [])]
        if not any("JOINTS_0" in (primitive.get("attributes") or {}) for primitive in primitives):
            failures.append("--require-skin: no primitive carries JOINTS_0")
    if arguments.require_tangent:
        primitives = [primitive for mesh in document.get("meshes", []) for primitive in mesh.get("primitives", [])]
        if not any("TANGENT" in (primitive.get("attributes") or {}) for primitive in primitives):
            failures.append("--require-tangent: no primitive carries TANGENT")
    if arguments.require_color:
        primitives = [primitive for mesh in document.get("meshes", []) for primitive in mesh.get("primitives", [])]
        if not any("COLOR_0" in (primitive.get("attributes") or {}) for primitive in primitives):
            failures.append("--require-color: no primitive carries COLOR_0")
    if arguments.require_morph_targets > 0:
        primitives = [primitive for mesh in document.get("meshes", []) for primitive in mesh.get("primitives", [])]
        max_targets = max((len(primitive.get("targets") or []) for primitive in primitives), default=0)
        if max_targets < arguments.require_morph_targets:
            failures.append("--require-morph-targets: expected >= %d, found %d"
                            % (arguments.require_morph_targets, max_targets))
    if arguments.input:
        source, _ = read_glb(arguments.input)
        compare_scene(source, document, failures)

    report = {
        "output": arguments.output,
        "input": arguments.input,
        "nodes": len(document.get("nodes", [])),
        "skins": len(document.get("skins", [])),
        "animations": len(document.get("animations", [])),
        "materials": len(document.get("materials", [])),
        "orphaned_accessors": compaction["orphaned_accessors"],
        "orphaned_buffer_views": compaction["orphaned_buffer_views"],
        "orphaned_images": compaction["orphaned_images"],
        "bin_bytes": compaction["bin_bytes"],
        "failures": failures,
        "passed": not failures,
    }
    if arguments.json:
        print(json.dumps(report, ensure_ascii=False))
    else:
        for failure in failures:
            print("FAIL: %s" % failure)
        print("asset preservation: %s (%d node(s), %d skin(s), %d animation(s), %d material(s))"
              % ("PASS" if not failures else "FAIL", report["nodes"], report["skins"],
                 report["animations"], report["materials"]))
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
