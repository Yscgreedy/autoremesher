#!/usr/bin/env python3
"""Sample delivered AutoRemesher atlas bindings on known-opaque baked assets.

Reads final triangle TEXCOORD_0/material slots from an uncompressed GLB, or an
OBJ's fan-triangulated vt/usemtl faces and sibling MTL maps. Counts nearest
texel samples at seven fixed interior barycentric coordinates. An alpha-zero
sample is a failure only for an explicitly opaque source and an RGBA8 baked
atlas with coverage in alpha. It is not a ray-hit, mipmap or image-quality
metric. The atlas may already include dilation.

Exit 0 = measured/pass; 1 = invalid geometry/binding or uncovered opaque texels;
2 = missing, unsupported, or cannot distinguish coverage from legitimate opacity.
"""

from __future__ import annotations

import argparse
from collections import Counter
from dataclasses import dataclass
import json
import math
from pathlib import Path
import struct
import zlib

from asset_preservation_gate import COMPONENT_SIZE, TYPE_COMPONENTS, accessor_values, read_glb
from png_rgba import UnsupportedPng, read_png_rgba


CHANNELS = {
    "basecolor": ("pbrMetallicRoughness", "baseColorTexture", "map_Kd"),
    "normal": (None, "normalTexture", "map_Bump"),
    "metallicroughness": ("pbrMetallicRoughness", "metallicRoughnessTexture", "map_Pm"),
}
SAMPLE_WEIGHTS = ((1/3, 1/3, 1/3), (.6, .2, .2), (.2, .6, .2), (.2, .2, .6),
                  (.45, .45, .1), (.1, .45, .45), (.45, .1, .45))
EXIT = {"pass": 0, "fail": 1, "invalid": 1, "unmapped": 2, "unsupported": 2, "opacity_unknown": 2}


class Unsupported(ValueError):
    pass


@dataclass
class Part:
    name: str
    triangles: list
    atlases: dict
    opaque: bool
    has_material: bool


def _at(records, index):
    if type(index) is not int or not 0 <= index < len(records):
        raise ValueError("invalid artifact index %s" % index)
    return records[index]


def _sibling(path, name):
    if not name or name.startswith("-") or "/" in name or "\\" in name:
        raise Unsupported("only plain sibling atlas/MTL names are supported: %s" % name)
    sibling = path.with_name(name)
    if sibling.resolve().parent != path.resolve().parent:
        raise Unsupported("atlas/MTL is not a sibling file: %s" % name)
    return sibling


def _lines(path):
    for raw in path.read_text(encoding="utf-8").splitlines():
        item = raw.strip().split(maxsplit=1)
        if len(item) == 2 and not item[0].startswith("#"):
            yield item


def _mtl(path):
    materials = {}
    material = None
    for key, value in _lines(path):
        if key == "newmtl":
            if value in materials:
                raise Unsupported("duplicate MTL material %s" % value)
            material = materials[value] = {}
        elif material is not None:
            if key in material and key in ("d", "Tr", "map_Kd", "map_Bump", "map_Pm"):
                raise Unsupported("ambiguous MTL binding %s" % key)
            material[key] = value
    return materials


def _components(text, size):
    values = tuple(map(float, text.split()))
    if len(values) != size:
        raise Unsupported("unexpected OBJ coordinate layout")
    return values


def _obj_index(vertices, token):
    index = int(token)
    return _at(vertices, index - 1 if index > 0 else len(vertices) + index if index else -1)


def _obj_parts(path, channels):
    vertices, uvs = [], []
    materials, groups = {}, {}
    active = None
    for key, value in _lines(path):
        if key == "v":
            position = _components(value, 3)
            if not all(math.isfinite(c) for c in position):
                raise ValueError("OBJ vertex position is not finite")
            vertices.append(position)
        elif key == "vt":
            uvs.append(_components(value, 2))
        elif key == "mtllib":
            if materials:
                raise Unsupported("only one emitted OBJ material library is supported")
            materials = _mtl(_sibling(path, value))
        elif key == "usemtl":
            active = value
        elif key == "f":
            corners = []
            for corner in value.split():
                ids = corner.split("/")
                uv = _obj_index(uvs, ids[1]) if len(ids) > 1 and ids[1] else None
                corners.append((_obj_index(vertices, ids[0]), uv))
            if len(corners) < 3:
                raise ValueError("OBJ face has fewer than three corners")
            triangles = [(corners[0], corners[i], corners[i+1]) for i in range(1, len(corners)-1)]
            groups.setdefault(active, []).extend(triangles)
    for name, triangles in groups.items():
        if name is not None and name not in materials:
            raise ValueError("OBJ usemtl has no MTL definition: %s" % name)
        material = materials.get(name, {})
        opaque = (float(material.get("d", 1)) == 1 and float(material.get("Tr", 0)) == 0
                  and "map_d" not in material)
        atlases = {c: _sibling(path, material[CHANNELS[c][2]]) for c in channels if CHANNELS[c][2] in material}
        yield Part(name or "(unassigned)", triangles, atlases, opaque, name is not None)


def _storage_int(value, name, minimum=0):
    if type(value) is not int or value < minimum:
        raise ValueError("invalid GLB %s" % name)
    return value


def _glb_view(document, binary, index):
    view = _at(document["bufferViews"], index)
    buffer_index = _storage_int(view["buffer"], "buffer index")
    buffer = _at(document["buffers"], buffer_index)
    if buffer_index != 0 or "uri" in buffer or view.get("extensions"):
        raise Unsupported("compressed/external GLB buffer views are not supported")
    buffer_size = _storage_int(buffer["byteLength"], "buffer byteLength", minimum=1)
    start = _storage_int(view.get("byteOffset", 0), "bufferView byteOffset")
    length = _storage_int(view["byteLength"], "bufferView byteLength", minimum=1)
    if buffer_size > len(binary) or start + length > buffer_size:
        raise ValueError("GLB buffer view exceeds its declared buffer or BIN chunk")
    return view, start, length


def _glb_array(document, binary, index, allowed_types, kind):
    accessor = _at(document["accessors"], index)
    component_type = accessor.get("componentType")
    if component_type not in allowed_types or accessor.get("type") != kind or "sparse" in accessor:
        raise Unsupported("only plain non-sparse %s accessors are supported" % kind)
    if accessor.get("normalized"):
        raise Unsupported("normalized %s accessors are not supported" % kind)
    view, start, view_size = _glb_view(document, binary, accessor.get("bufferView"))
    count = _storage_int(accessor["count"], "accessor count", minimum=1)
    offset = _storage_int(accessor.get("byteOffset", 0), "accessor byteOffset")
    component_size = COMPONENT_SIZE[component_type]
    element_size = component_size * TYPE_COMPONENTS[kind]
    stride = _storage_int(view.get("byteStride", element_size), "bufferView byteStride", minimum=element_size)
    if "byteStride" in view and (stride < 4 or stride > 252 or stride % 4):
        raise ValueError("invalid GLB interleaved byteStride")
    if offset % component_size or (start + offset) % component_size:
        raise ValueError("misaligned GLB %s accessor" % kind)
    if offset + (count - 1) * stride + element_size > view_size:
        raise ValueError("GLB %s accessor exceeds its declared buffer view" % kind)
    failures = []
    values, _accessor = accessor_values(document, binary, index, failures, kind)
    if failures:
        raise ValueError("; ".join(failures))
    return values


def _glb_texture(document, binary, reference):
    if reference.get("texCoord", 0) != 0 or reference.get("extensions"):
        raise Unsupported("only untransformed TEXCOORD_0 texture bindings are supported")
    texture = _at(document["textures"], reference["index"])
    if texture.get("extensions"):
        raise Unsupported("extended GLB texture sources are not supported")
    image = _at(document["images"], texture.get("source"))
    if image.get("mimeType") != "image/png" or "bufferView" not in image:
        raise Unsupported("only embedded PNG atlases are supported")
    view, start, length = _glb_view(document, binary, image["bufferView"])
    if "byteStride" in view:
        raise ValueError("embedded PNG uses a strided GLB buffer view")
    return binary[start:start + length]

def _check_glb_envelope(path):
    # The shared glTF reader is permissive for inspection. Absolute acceptance
    # must measure only data within the delivered GLB container and its chunks.
    with path.open("rb") as stream:
        file_size = stream.seek(0, 2)
        stream.seek(0)
        magic, version, length = struct.unpack("<4sII", stream.read(12))
        if magic != b"glTF" or version != 2 or length != file_size or length < 20:
            raise ValueError("invalid GLB header length or version")
        while stream.tell() < length:
            chunk_size, _kind = struct.unpack("<I4s", stream.read(8))
            end = stream.tell() + chunk_size
            if end > length or chunk_size % 4:
                raise ValueError("GLB chunk exceeds container bounds or alignment")
            stream.seek(end)


def _glb_parts(path, channels):
    _check_glb_envelope(path)
    document, binary = read_glb(path)
    for mesh in document.get("meshes", []):
        for primitive in mesh.get("primitives", []):
            if primitive.get("mode", 4) != 4 or primitive.get("extensions"):
                raise Unsupported("only plain GLB triangle primitives are supported")
            material_index = primitive.get("material")
            material = (_at(document["materials"], material_index) if material_index is not None else {})
            name = material.get("name") or ("#%s" % material_index if material_index is not None else "(unassigned)")
            pbr = material.get("pbrMetallicRoughness", {})
            opaque = material.get("alphaMode", "OPAQUE") == "OPAQUE" and pbr.get("baseColorFactor", [1]*4)[3] == 1
            references = {}
            for c in channels:
                section, key, _mtl_key = CHANNELS[c]
                binding = (material.get(section, {}) if section else material).get(key)
                if binding is not None:
                    references[c] = _glb_texture(document, binary, binding)

            attributes = primitive["attributes"]
            positions = _glb_array(document, binary, attributes["POSITION"], (5126,), "VEC3")
            if not all(math.isfinite(c) for c in positions):
                raise ValueError("GLB vertex position is not finite")
            count = len(positions) // 3
            indices = (_glb_array(document, binary, primitive["indices"], (5121, 5123, 5125), "SCALAR")
                       if "indices" in primitive else range(count))
            if len(indices) % 3 or any(not 0 <= i < count for i in indices):
                raise ValueError("GLB triangle indices do not match POSITION")
            uv = []
            if references and "TEXCOORD_0" in attributes:
                uv = _glb_array(document, binary, attributes["TEXCOORD_0"], (5126,), "VEC2")
                if len(uv) != count * 2:
                    raise ValueError("GLB TEXCOORD_0 count does not match POSITION")
            corners = [(tuple(positions[i*3:i*3+3]), tuple(uv[i*2:i*2+2]) if uv else None) for i in indices]
            triangles = list(zip(corners[::3], corners[1::3], corners[2::3]))
            yield Part(name, triangles, references, opaque, material_index is not None)


def _blend(points, weights):
    return tuple(sum(p * w for p, w in zip(coordinates, weights)) for coordinates in zip(*points))


def _uv_status(uv):
    if any(point is None for point in uv):
        return "unmapped_triangles"
    if any(not math.isfinite(v) or not 0 <= v <= 1 for point in uv for v in point):
        return "invalid_uv_triangles"
    (a, b), (c, d), (e, f) = uv
    if abs((c-a)*(f-b) - (d-b)*(e-a)) <= 1e-14:
        return "degenerate_uv_triangles"
    return None


def _inspect(part, channel, image, flipped, sentinel):
    width, height, rgba = image
    result = Counter({key: 0 for key in (
        "sampled_triangles", "samples", "zero_alpha_samples", "sentinel_samples", "wrong_color_samples",
        "unmapped_triangles", "invalid_uv_triangles", "degenerate_uv_triangles",
    )})
    for corners in part.triangles:
        positions, uv = zip(*corners)
        problem = _uv_status(uv)
        if problem:
            result[problem] += 1
            continue
        result["sampled_triangles"] += 1
        for weight in SAMPLE_WEIGHTS:
            u, v = _blend(uv, weight)
            # At exactly 1, the nearest in-atlas texel is the final row/column;
            # triangle coordinates outside the atlas were already rejected.
            x = min(width - 1, int(u * width))
            y = min(height - 1, int(v * height))
            if flipped:
                y = height - 1 - y
            index = 4 * (y * width + x)
            result["samples"] += 1
            if rgba[index + 3] == 0:
                result["zero_alpha_samples"] += 1
                continue
            if channel == "basecolor" and sentinel is not None:
                color = sentinel(part.name, _blend(positions, weight))
                if color is not None:
                    result["sentinel_samples"] += 1
                    if tuple(rgba[index:index+3]) != color:
                        result["wrong_color_samples"] += 1
    return result


def audit(path, channels=("basecolor", "normal"), opaque_source=False, sentinel=None):
    """Audit nominated slots, allowing factor-only material parts, not missing formats."""
    path = Path(path)
    suffix = path.suffix.lower()
    if suffix not in (".obj", ".glb"):
        return {"status": "unsupported", "reason": "expected .obj or .glb", "parts": []}
    if not channels or any(c not in CHANNELS for c in channels):
        raise ValueError("nominate at least one supported texture channel")
    channels = tuple(dict.fromkeys(channels))
    cache = {}
    bound = set()
    readings = []
    try:
        parts = _obj_parts(path, channels) if suffix == ".obj" else _glb_parts(path, channels)
        for part in parts:
            for channel in channels:
                atlas = part.atlases.get(channel)
                row = {"material": part.name, "channel": channel, "triangles": len(part.triangles)}
                readings.append(row)
                if atlas is None:
                    row["status"] = "not_bound" if part.has_material else "unmapped"
                    continue
                bound.add(channel)
                if not opaque_source or not part.opaque:
                    row["status"] = "opacity_unknown"
                    row["reason"] = ("opaque source was not asserted" if not opaque_source
                                     else "material declares non-opaque rendering")
                    continue
                if atlas not in cache:
                    data = atlas.read_bytes() if isinstance(atlas, Path) else atlas
                    try:
                        cache[atlas] = read_png_rgba(data)
                    except UnsupportedPng as error:
                        raise Unsupported("not a supported baked RGBA8 atlas: %s" % error) from error
                    except (OverflowError, struct.error, ValueError, zlib.error) as error:
                        raise ValueError("invalid baked PNG: %s" % error) from error
                counts = _inspect(part, channel, cache[atlas], suffix == ".obj", sentinel)
                fail = any(counts[k] for k in ("invalid_uv_triangles", "degenerate_uv_triangles",
                                                "zero_alpha_samples", "wrong_color_samples"))
                if fail:
                    status = "fail"
                elif counts["unmapped_triangles"] or not counts["samples"]:
                    status = "unmapped"
                else:
                    status = "pass"
                row.update(counts, status=status)
    except Unsupported as error:
        return {"status": "unsupported", "reason": str(error), "parts": readings}
    except (IndexError, KeyError, OSError, SystemExit, TypeError, ValueError, struct.error) as error:
        return {"status": "invalid", "reason": str(error), "parts": readings}

    states = {row["status"] for row in readings}
    missing = sorted(set(channels) - bound)
    status = next((s for s in ("fail", "unmapped", "opacity_unknown") if s in states), "pass")
    if status == "pass" and missing:
        status = "unmapped"
    return {"status": status, "missing_channels": missing, "parts": readings}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("artifact", type=Path)
    parser.add_argument("--channel", action="append", choices=CHANNELS,
                        help="check this channel; repeat (default: basecolor and normal)")
    parser.add_argument("--opaque-source", action="store_true",
                        help="assert known-opaque bake input; alpha-zero then means unwritten atlas coverage")
    options = parser.parse_args()
    report = audit(options.artifact, options.channel or ("basecolor", "normal"), options.opaque_source)
    print(json.dumps(report, indent=2, sort_keys=True))
    return EXIT[report["status"]]


if __name__ == "__main__":
    raise SystemExit(main())
