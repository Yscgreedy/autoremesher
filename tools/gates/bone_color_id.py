"""Verify the actual palette stored in material-free Color ID sidecars."""

import copy
import json
import os
import struct
import subprocess
from collections import Counter
from pathlib import Path

from asset_preservation_gate import read_glb
from fixtures.make_glb_fixture import build, write_glb
from gates.gen_asset_fixture import read_png_rgba_rows


def check_bone_color_id(binary, workspace, failures):
    directory = Path(workspace, "bone-color-id")
    directory.mkdir()
    gltf, data = build()
    binary_data = bytearray(data)
    for p in gltf["meshes"][0]["primitives"]:
        del p["material"]
    for name in ("materials", "textures", "images", "samplers"):
        del gltf[name]

    def add(rows, kind, component):
        while len(binary_data) % 4:
            binary_data.append(0)
        start = len(binary_data)
        for row in rows:
            binary_data.extend(struct.pack("<4" + kind, *row))
        view = len(gltf["bufferViews"])
        gltf["bufferViews"].append({"buffer": 0, "byteOffset": start,
                                    "byteLength": len(binary_data) - start, "target": 34962})
        gltf["accessors"].append({"componentType": component, "type": "VEC4", "count": len(rows), "bufferView": view})
        return len(gltf["accessors"]) - 1

    def set_influences(mesh, j0, w0, j1, w1):
        attrs = {
            "JOINTS_0": add([(j0, 0, 0, 0)] * 9, "H", 5123), "WEIGHTS_0": add([(w0, 0, 0, 0)] * 9, "f", 5126),
            "JOINTS_1": add([(j1, 0, 0, 0)] * 9, "H", 5123), "WEIGHTS_1": add([(w1, 0, 0, 0)] * 9, "f", 5126),
        }
        for prim in mesh["primitives"]:
            prim["attributes"].update(attrs)

    def export(stem, flags=(), env=None, expected=0):
        gltf["buffers"][0]["byteLength"] = len(binary_data)
        src, dst = directory / "input.glb", directory / (stem + ".glb")
        write_glb(src, gltf, bytes(binary_data))
        run = subprocess.run([binary, "-i", str(src), "-o", str(dst), "-q", "64", "--threads", "1",
                              "--bake-textures", "--bake-res", "512", "--json", *flags], capture_output=True, env=env)
        assert run.returncode == expected, run.stderr[-800:]
        event = json.loads(run.stdout.splitlines()[-1])
        return event, read_glb(dst)[0] if expected == 0 else None

    def only_joint(path, blue, size=512):
        width, height, channels, rows = read_png_rgba_rows(path.read_bytes())
        assert (width, height) == (size, size) and channels >= 3, (path.name, width, height, channels)
        colors = Counter(tuple(row[x:x + 3]) for row in rows for x in range(0, len(row), channels))
        red = sum(n for (r, g, b), n in colors.items() if r - b > 100)
        blue_count = sum(n for (r, g, b), n in colors.items() if b - r > 100)
        dominant, forbidden = (blue_count, red) if blue else (red, blue_count)
        assert dominant > 2000 and forbidden == 0, (path.name, colors.most_common(4))

    try:
        set_influences(gltf["meshes"][0], 0, .4, 1, .6)
        result, delivered = export("single", ["--bake-id", "--lods", "100%,50%", "--lod-bake", "per-level"])
        assert result["bake"]["materials"] == 0 and not delivered.get("materials")
        assert result["bake"]["boneIdImages"] == [
            {"filename": "single_skin_id.png", "resolution": 512},
            {"filename": "single_LOD1_skin_id.png", "resolution": 256},
        ]
        only_joint(directory / "single_skin_id.png", blue=True)
        only_joint(directory / "single_LOD1_skin_id.png", blue=True, size=256)
        sentinel = directory / "collision_skin_id.png"
        sentinel.write_bytes(b"existing, user-authored image")
        error, _ = export("collision", ["--bake-id"], expected=3)
        assert error.get("type") == "error" and "without replacing" in error.get("message", "")
        assert sentinel.read_bytes() == b"existing, user-authored image" and not (directory / "collision.glb").exists()
        assert not list(directory.glob(".ar-image-*"))
        off, _ = export("off")
        assert "boneIdImages" not in off["bake"]
        assert not (directory / "off_skin_id.png").exists()
        gltf["materials"] = [{"name": "authored", "pbrMetallicRoughness": {"baseColorFactor": [0.5, 0.2, 0.7, 1.0]}}]
        for primitive in gltf["meshes"][0]["primitives"]:
            primitive["material"] = 0
        export("assigned", ["--bake-id"])
        only_joint(directory / "assigned_mat0_id.png", blue=False)
        assert not (directory / "assigned_skin_id.png").exists()
        for primitive in gltf["meshes"][0]["primitives"]:
            del primitive["material"]
        mesh2 = copy.deepcopy(gltf["meshes"][0])
        set_influences(mesh2, 1, .5, 0, .5)
        gltf["meshes"].append(mesh2)
        gltf["nodes"].append({"mesh": 1, "skin": 0})
        gltf["scenes"][0]["nodes"].append(len(gltf["nodes"]) - 1)
        report, _ = export("multi", ["--bake-id"])
        assert report["bake"]["materials"] == 0 and report["bake"]["meshes"] == 2
        assert report["bake"]["pixels"] == 2 * 512 * 512
        assert report["bake"]["boneIdImages"] == [
            {"filename": "multi_node0_skin_id.png", "resolution": 512},
            {"filename": "multi_node1_skin_id.png", "resolution": 512},
        ]
        only_joint(directory / "multi_node0_skin_id.png", blue=True)
        only_joint(directory / "multi_node1_skin_id.png", blue=False)
        report, _ = export("budget", ["--bake-id"], dict(os.environ, AR_BAKE_TEXEL_BUDGET=str(512 * 512)))
        assert report["bake"]["truncated"] and len(list(directory.glob("budget*_skin_id.png"))) == 1
        assert report["bake"]["boneIdImages"] == [{"filename": "budget_node0_skin_id.png", "resolution": 512}]
        for node in gltf["nodes"]:
            node.pop("skin", None)
        for mesh in gltf["meshes"]:
            for prim in mesh["primitives"]:
                for key in ("JOINTS_0", "WEIGHTS_0", "JOINTS_1", "WEIGHTS_1"):
                    prim["attributes"].pop(key, None)
        report, _ = export("unskinned", ["--bake-id"])
        assert report["bake"]["materials"] == 0 and not list(directory.glob("unskinned*_skin_id.png"))
    except (AssertionError, IndexError, KeyError, OSError, ValueError) as exc:
        failures.append("material-free skinned Color ID bake: " + repr(exc))
