"""Confirm absent supplemental skin weights mean zero for that primitive only."""

import subprocess
from pathlib import Path

from extended_attributes_check import read_glb, values
from make_glb_fixture import GlbBuilder, write_glb


def _fixture(path, reverse, padded):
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
    write_glb(path, doc, builder.binary)


def _check_weights(path):
    doc, binary = read_glb(path)
    counts = [0, 0]
    for primitive in doc["meshes"][0]["primitives"]:
        attrs = primitive["attributes"]
        positions, _ = values(doc, binary, attrs["POSITION"])
        indices, _ = values(doc, binary, primitive["indices"])
        sets = [(values(doc, binary, attrs[f"JOINTS_{i}"])[0],
                 values(doc, binary, attrs[f"WEIGHTS_{i}"])[0])
                for i in (0, 1) if f"JOINTS_{i}" in attrs]
        for vertex, in set(indices):
            extended = positions[vertex][0] < 0
            expected = [.20, .16, .14, .12, .11, .10, .09, .08] if extended else [.25] * 4 + [0.] * 4
            actual = [0.] * 8
            for joints, weights in sets:
                for joint, weight in zip(joints[vertex], weights[vertex]):
                    actual[joint] += weight
            if not all(abs(a - b) <= 1e-5 for a, b in zip(actual, expected)):
                raise ValueError(f"{path.name}: x={positions[vertex][0]:.2f}, got {actual}, expected {expected}")
            counts[int(extended)] += 1
    if not all(counts):
        raise ValueError(f"{path.name}: missing test region, vertices {counts}")
    return tuple(counts)


def check_mixed_skin(exe, workdir):
    ok = True
    for case, reverse, padded in (("mixed", False, False), ("reverse", True, False), ("padded", False, True)):
        src = Path(workdir, f"mixed_skin_{case}.glb")
        dst = src.with_suffix(".out.glb")
        _fixture(src, reverse, padded)
        try:
            subprocess.run([exe, "--input", str(src), "--output", str(dst), "--threads", "1",
                            "--target-quads", "64", "--max-bone-influences", "8", "--log-level", "quiet"],
                           check=True, capture_output=True, text=True)
            print(f"mixed-skin {case}: 4- / 8-influence vertices {_check_weights(dst)}")
        except (subprocess.CalledProcessError, ValueError) as error:
            print(f"mixed-skin {case}: FAIL: {error} {getattr(error, 'stderr', '')}")
            ok = False
    return ok
