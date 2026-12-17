"""Real CLI coverage, material assignment and vertical orientation fixture."""

from __future__ import annotations

import json
from pathlib import Path
import re
import struct
import subprocess

from asset_preservation_gate import read_glb
from bake_artifact_gate import _glb_parts, _obj_parts, audit
from make_glb_fixture import build, write_glb
from png_rgba import make_png


COLORS = (
    (((231, 7, 23), (243, 101, 13)), ((39, 233, 11), (21, 143, 29))),
    (((13, 29, 225), (71, 41, 121)), ((239, 229, 31), (13, 219, 213))),
)
MATERIALS = {"BodyLeft", "BodyRight"}


def _sentinel(_material, point):
    x, y, _z = point
    slot = int(x >= .5)
    split = .25 + .5 * slot
    if abs(x-.5) < .05 or abs(x-split) < .09 or .30 < y < .70:
        return None
    return COLORS[slot][int(y >= .5)][int(x >= split)]


def _write_fixture(path):
    document, data = build()
    binary = bytearray(data)
    document["images"] = []
    document["textures"] = []
    document["samplers"] = [{"wrapS": 33071, "wrapT": 33071}]
    for slot, material in enumerate(document["materials"]):
        x_split = 8 + slot * 16
        atlas = make_png(32, 32, lambda x, y: (*COLORS[slot][int(y >= 16)][int(x >= x_split)], 255))
        binary.extend(b"\x00" * (-len(binary) % 4))
        view_id = len(document["bufferViews"])
        document["bufferViews"].append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(atlas)})
        binary.extend(atlas)
        document["images"].append({"mimeType": "image/png", "bufferView": view_id})
        document["textures"].append({"source": slot, "sampler": 0})
        material.pop("emissiveTexture", None)
        material.pop("occlusionTexture", None)
        material["pbrMetallicRoughness"] = {"baseColorTexture": {"index": slot}}
    document["buffers"][0]["byteLength"] = len(binary)
    write_glb(path, document, bytes(binary))


def _swap_obj_atlases(product, corrupt):
    library = product.with_suffix(".mtl")
    text = library.read_text(encoding="utf-8")
    first, second = re.findall(r"^map_Kd (.+)$", text, re.MULTILINE)
    bad = corrupt.with_suffix(".mtl")
    bad.write_text(re.sub(r"^map_Kd (.+)$",
                          lambda m: "map_Kd " + (second if m[1] == first else first), text,
                          flags=re.MULTILINE), encoding="utf-8")
    mesh = product.read_text(encoding="utf-8")
    corrupt.write_text(mesh.replace("mtllib " + library.name, "mtllib " + bad.name), encoding="utf-8")


def _swap_glb_atlases(product, corrupt):
    document, binary = read_glb(product)
    left, right = (m["pbrMetallicRoughness"]["baseColorTexture"] for m in document["materials"])
    left["index"], right["index"] = right["index"], left["index"]
    write_glb(corrupt, document, binary)


def _flip_glb_v(product, corrupt):
    document, binary = read_glb(product)
    data = bytearray(binary)
    uvs = {primitive["attributes"]["TEXCOORD_0"] for mesh in document["meshes"] for primitive in mesh["primitives"]}
    for uv in uvs:
        a = document["accessors"][uv]
        view = document["bufferViews"][a["bufferView"]]
        offset = view.get("byteOffset", 0) + a.get("byteOffset", 0) + 4
        starts = [offset + view.get("byteStride", 8) * i for i in range(a["count"])]
        values = [struct.unpack_from("<f", data, start)[0] for start in starts]
        # Reflect inside the occupied footprint, so an alpha-only detector
        # cannot stand in for a material/color/axis integrity check.
        mirror = min(values) + max(values)
        for start, v in zip(starts, values):
            struct.pack_into("<f", data, start, mirror-v)
    write_glb(corrupt, document, bytes(data))


def _flip_obj_v(product, corrupt):
    original = product.read_text(encoding="utf-8").splitlines()
    values = [float(line.split()[2]) for line in original if line.startswith("vt ")]
    mirror = min(values) + max(values)
    lines = []
    for line in original:
        if line.startswith("vt "):
            directive, u, v = line.split()
            line = "%s %s %.17g" % (directive, u, mirror-float(v))
        lines.append(line)
    corrupt.write_text("\n".join(lines) + "\n", encoding="utf-8")


def _truncate_uv_view(product, corrupt):
    document, binary = read_glb(product)
    uv = document["meshes"][0]["primitives"][0]["attributes"]["TEXCOORD_0"]
    view = document["accessors"][uv]["bufferView"]
    document["bufferViews"][view]["byteLength"] = 4
    write_glb(corrupt, document, binary)


def _overrun_atlas_view(product, corrupt):
    document, binary = read_glb(product)
    texture = document["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]["index"]
    image = document["textures"][texture]["source"]
    view = document["bufferViews"][document["images"][image]["bufferView"]]
    view["byteLength"] = len(binary) + 1
    write_glb(corrupt, document, binary)


def _extend_container_length(product, corrupt):
    data = bytearray(product.read_bytes())
    struct.pack_into("<I", data, 8, len(data) + 4)
    corrupt.write_bytes(data)


def _bake(exe, source, output, mode, *extra, json_events=True):
    command = [exe, "-i", str(source), "-o", str(output), "--output-format", "both", "--target-quads", "64",
               "--threads", "1", "--uv-mode", mode, "--bake-textures", "--bake-normal", "--bake-res", "512",
               "--log-level", "quiet", *extra]
    if json_events:
        command.append("--json")
    return subprocess.run(command, capture_output=True, text=True)


def _vertex_uvs_agree_across_formats(obj, glb):
    # GLB builds its own indexed/welded vertex table and may reorder triangles.
    # Compare the 32-bit values actually emitted per position and material.
    def points(parts):
        return {(part.name, struct.pack("<5f", *position, *uv))
                for part in parts for triangle in part.triangles for position, uv in triangle}

    return points(_obj_parts(obj, ("basecolor",))) == points(_glb_parts(glb, ("basecolor",)))


def _audit_baked_pair(product, mode):
    for suffix in (".glb", ".obj"):
        accepted = audit(product.with_suffix(suffix), opaque_source=True, sentinel=_sentinel)
        covered = {(row["material"], row["channel"]) for row in accepted["parts"] if row["status"] == "pass"}
        expected = {(material, channel) for material in MATERIALS for channel in ("basecolor", "normal")}
        base = [row for row in accepted["parts"] if row["channel"] == "basecolor"]
        if (accepted["status"] != "pass" or covered != expected
                or any(row.get("sentinel_samples", 0) == 0 for row in base)):
            print("FAIL: bake atlas fixture %s %s: %s" % (mode, suffix, json.dumps(accepted)))
            return False
        print("bake atlas bindings %s: PASS (%s)" % (suffix, mode))
    return True


def check_bake_atlas_bindings(exe, workdir):
    """Real corner and vertex products, plus mutations that change no atlas bytes."""
    root = Path(workdir)
    source = root / "asymmetric.glb"
    _write_fixture(source)
    product = root / "corner.glb"
    corner = _bake(exe, source, product, "corner", "--uv-pack-by-material")
    if corner.returncode:
        print("FAIL: bake atlas fixture (corner)", corner.returncode, corner.stderr)
        return False
    if not _audit_baked_pair(product, "corner"):
        return False

    vertex_glb = root / "vertex.glb"
    vertex = _bake(exe, source, vertex_glb, "vertex")
    if vertex.returncode or not _audit_baked_pair(vertex_glb, "vertex"):
        print("FAIL: bake atlas fixture (vertex)", vertex.returncode, vertex.stderr)
        return False
    result = next(json.loads(line) for line in vertex.stdout.splitlines() if '"type":"result"' in line)
    vertex_obj = vertex_glb.with_suffix(".obj")
    obj_faces = [line.split()[1:] for line in vertex_obj.read_text(encoding="utf-8").splitlines()
                 if line.startswith("f ")]
    def is_shared_uv(reference):
        vertex_index, _slash, remainder = reference.partition("/")
        return remainder.partition("/")[0] == vertex_index

    if (result.get("uvStats", {}).get("mode") != "vertex" or not obj_faces
            or not all(is_shared_uv(reference) for face in obj_faces for reference in face)
            or not _vertex_uvs_agree_across_formats(vertex_obj, vertex_glb)):
        print("FAIL: vertex baking did not keep the same shared UVs in OBJ and GLB")
        return False

    absent = root / "missing-uv.glb"
    no_uv = _bake(exe, source, absent, "vertex", "--no-uv", "--report", str(root / "missing-uv-report.json"),
                  json_events=False)
    if (no_uv.returncode != 3 or "vertex-mode baking needs" not in no_uv.stderr
            or any(root.glob("missing-uv*"))):
        print("FAIL: quiet UV-less baking must stop without mesh or report", no_uv.returncode, no_uv.stderr)
        return False

    for suffix, swap, flip in ((".glb", _swap_glb_atlases, _flip_glb_v), (".obj", _swap_obj_atlases, _flip_obj_v)):
        good = product.with_suffix(suffix)
        for label, mutate in (("swapped", swap), ("v-flipped", flip)):
            bad = root / (label + suffix)
            mutate(good, bad)
            rejected = audit(bad, opaque_source=True, sentinel=_sentinel)
            color_errors = sum(row.get("wrong_color_samples", 0) for row in rejected["parts"])
            if rejected["status"] != "fail" or not color_errors:
                print("FAIL: bake atlas fixture %s %s: %s" % (suffix, label, json.dumps(rejected)))
                return False
        print("bake atlas bindings %s: rejected swapped material and reversed V" % suffix)
    for label, mutate, reason in (
        ("truncated-uv-view", _truncate_uv_view, "accessor exceeds its declared buffer view"),
        ("overrun-atlas-view", _overrun_atlas_view, "buffer view exceeds its declared buffer or BIN chunk"),
        ("wrong-container-length", _extend_container_length, "invalid GLB header length"),
    ):
        malformed = root / (label + ".glb")
        mutate(product, malformed)
        result = audit(malformed, opaque_source=True)
        if result["status"] != "invalid" or reason not in result.get("reason", ""):
            print("FAIL: bake atlas fixture %s: %s" % (label, json.dumps(result)))
            return False
        print("bake atlas bindings .glb: rejected %s with unchanged BIN" % label)
    return True
