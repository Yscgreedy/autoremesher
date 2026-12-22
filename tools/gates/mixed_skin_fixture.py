"""Confirm absent supplemental skin weights mean zero for that primitive only."""

import subprocess
from pathlib import Path

from extended_attributes_check import read_glb, values
from make_glb_fixture import GlbBuilder, write_glb


def _fixture(path, reverse, padded, multiple_meshes=False):
    builder = GlbBuilder()
    indices = builder.uints([0, 1, 2, 0, 2, 3], 5123, "SCALAR", 1, 34963)
    primitives = []
    for is_extended, center in ((True, -3), (False, 3)):
        positions = [v for x, y in ((-1, -1), (1, -1), (1, 1), (-1, 1))
                     for v in (center + x, y, 0)]
        attrs = {
            "POSITION": builder.floats(positions, "VEC3", 3, 34962, bounds=True),
            "JOINTS_0": builder.uints([0, 1, 2, 3] * 4, 5121, "VEC4", 4, 34962),
            "WEIGHTS_0": builder.floats(([.20, .16, .14, .12] if is_extended
                                         else [.25] * 4) * 4, "VEC4", 4, 34962),
        }
        if is_extended or padded:
            attrs["JOINTS_1"] = builder.uints(([4, 5, 6, 7] if is_extended else [0] * 4) * 4,
                                                5121, "VEC4", 4, 34962)
            attrs["WEIGHTS_1"] = builder.floats(([.11, .10, .09, .08] if is_extended
                                                else [0.] * 4) * 4, "VEC4", 4, 34962)
        primitives.append({"attributes": attrs, "indices": indices})
    doc = {
        "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 1]}],
        "nodes": [{"mesh": 0, "skin": 0}, {"children": list(range(2, 10))}]
                 + [{"name": f"joint_{i}"} for i in range(8)],
        "skins": [{"skeleton": 1, "joints": list(range(2, 10))}],
        "meshes": [{"primitives": primitives[::-1] if reverse else primitives}],
        "bufferViews": builder.views, "accessors": builder.accessors,
        "buffers": [{"byteLength": len(builder.binary)}],
    }
    if multiple_meshes:
        doc["meshes"].append({"primitives": primitives[::-1]})
        doc["scenes"][0]["nodes"].append(len(doc["nodes"]))
        doc["nodes"].append({"mesh": 1, "skin": 1, "translation": [0, 0, 2]})
        doc["skins"].append({"skeleton": 1, "joints": list(range(9, 1, -1))})
    write_glb(path, doc, builder.binary)


def _check_weights(path, quantized=False, tolerance=1e-5, mesh_index=0, limit=8):
    doc, binary = read_glb(path)
    counts = [0, 0]
    for primitive in doc["meshes"][mesh_index]["primitives"]:
        attrs = primitive["attributes"]
        if limit == 4 and ("JOINTS_1" in attrs or "WEIGHTS_1" in attrs):
            raise ValueError(f"{path.name}: unexpected secondary skin in top-four output")
        positions, _ = values(doc, binary, attrs["POSITION"])
        indices, _ = values(doc, binary, primitive["indices"])
        sets = []
        for i in (0, 1):
            if f"JOINTS_{i}" not in attrs:
                continue
            joints, _ = values(doc, binary, attrs[f"JOINTS_{i}"])
            weights, accessor = values(doc, binary, attrs[f"WEIGHTS_{i}"])
            if quantized and (accessor["componentType"] != 5123 or not accessor.get("normalized")):
                raise ValueError(f"{path.name}: WEIGHTS_{i} is not normalized ushort")
            sets.append((joints, weights))
        for vertex, in set(indices):
            extended = positions[vertex][0] < 0
            expected = [.20, .16, .14, .12, .11, .10, .09, .08] if extended else [.25] * 4 + [0.] * 4
            if limit == 4:
                total = sum(expected[:4])
                expected = [w / total for w in expected[:4]] + [0.] * 4
            actual = [0.] * 8
            for joints, weights in sets:
                for joint, weight in zip(joints[vertex], weights[vertex]):
                    actual[joint] += weight
            if quantized:
                if sum(actual) != 65535:
                    raise ValueError(f"{path.name}: integer weight total {sum(actual)} at {vertex}")
                actual = [a / 65535 for a in actual]
            if not all(abs(a - b) <= tolerance for a, b in zip(actual, expected)):
                raise ValueError(f"{path.name}: x={positions[vertex][0]:.2f}, got {actual}, expected {expected}")
            counts[int(extended)] += 1
    if not all(counts):
        raise ValueError(f"{path.name}: missing test region, vertices {counts}")
    return tuple(counts)


def _remesh(exe, src, dst, *options):
    subprocess.run([exe, "--input", str(src), "--output", str(dst), "--threads", "1",
                    "--target-quads", "64", "--max-bone-influences", "8", "--log-level", "quiet", *options],
                   check=True, capture_output=True, text=True)


def _check_multi_mesh(exe, workdir):
    src = Path(workdir, "two_rigs.glb")
    _fixture(src, reverse=False, padded=False, multiple_meshes=True)
    before, _ = read_glb(src)
    for name, flags, limit, quantized in (("float", [], 8, False),
                                           ("packed", ["--gltf-quantize"], 8, True),
                                           ("top4", ["--max-bone-influences", "4"], 4, False)):
        dst = src.with_suffix(f".{name}.glb")
        _remesh(exe, src, dst, *flags)
        doc, _ = read_glb(dst)
        if doc["nodes"] != before["nodes"] or doc["skins"] != before["skins"]:
            raise ValueError(f"{dst.name}: mesh instances or skin bindings changed")
        for mesh_index, mesh in enumerate(doc["meshes"]):
            if not mesh.get("extras", {}).get("AR_quads", {}).get("faces"):
                raise ValueError(f"{dst.name}: mesh {mesh_index} was not remeshed")
            counts = _check_weights(dst, quantized, 4 / 65535 if quantized else 1e-5, mesh_index, limit)
            print(f"multi-skin {name} mesh {mesh_index}: 4- / 8-influence source regions {counts}")


def _check_lods(exe, workdir):
    src = Path(workdir, "skin_chain.glb")
    _fixture(src, reverse=False, padded=False)
    for name, flags, limit, quantized in (("float", [], 8, False), ("top4", ["--max-bone-influences", "4"], 4, False),
                                           ("packed", ["--gltf-quantize"], 8, True)):
        dst = src.with_suffix(f".{name}.glb")
        _remesh(exe, src, dst, "--lods", "100%,50%", *flags)
        counts = []
        for path in (dst, dst.with_name(dst.stem + "_LOD0.glb"), dst.with_name(dst.stem + "_LOD1.glb")):
            doc, _ = read_glb(path)
            counts.append(doc["meshes"][0]["extras"]["AR_quads"]["faces"])
            _check_weights(path, quantized, 4 / 65535 if quantized else 1e-5, limit=limit)
        if counts[0] != counts[1] or not 0 < counts[2] < counts[1]:
            raise ValueError(f"{dst.name}: expected a separate coarser mesh, got {counts}")
        print(f"skin LOD {name} verified weights at {counts} faces")


def check_mixed_skin(exe, workdir):
    ok = True
    for case, reverse, padded in (("mixed", False, False), ("reverse", True, False), ("padded", False, True)):
        src = Path(workdir, f"mixed_skin_{case}.glb")
        dst = src.with_suffix(".out.glb")
        _fixture(src, reverse, padded)
        try:
            _remesh(exe, src, dst)
            print(f"mixed-skin {case}: 4- / 8-influence vertices {_check_weights(dst)}")
            if padded:
                packed = src.with_suffix(".quant.glb")
                _remesh(exe, src, packed, "--gltf-quantize")
                print(f"mixed-skin quantized: {_check_weights(packed, quantized=True, tolerance=4 / 65535)}")
                reread = src.with_suffix(".reread.glb")
                _remesh(exe, packed, reread)
                print(f"mixed-skin quantized to float: {_check_weights(reread, tolerance=4 / 65535)}")
        except (subprocess.CalledProcessError, ValueError) as error:
            print(f"mixed-skin {case}: FAIL: {error} {getattr(error, 'stderr', '')}")
            ok = False
    try:
        _check_multi_mesh(exe, workdir)
        _check_lods(exe, workdir)
    except (subprocess.CalledProcessError, ValueError) as error:
        print(f"skin export FAIL: {error} {getattr(error, 'stderr', '')}")
        ok = False
    return ok
