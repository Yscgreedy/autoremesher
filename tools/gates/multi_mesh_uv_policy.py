"""Exercise TEXCOORD_1 transfer and passthrough through the native all-node CLI path."""

import copy
import json
import subprocess
from pathlib import Path

from extended_attributes_check import read_glb, values
from make_extended_skin_fixture import build
from make_glb_fixture import build as textured_fixture, write_glb


def _check_material_bindings(exe: str, workdir: str) -> bool:
    source = Path(workdir, "uv_material.glb")
    output = Path(workdir, "uv_material_result.obj")
    glb = output.with_suffix(".glb")
    sentinel = b"existing destination"
    for texcoord, override, allow in ((1, None, False), (0, 1, False), (1, 0, False), (0, 0, True)):
        doc, body = textured_fixture()
        for primitive in doc["meshes"][0]["primitives"]:
            primitive["attributes"]["TEXCOORD_1"] = primitive["attributes"]["TEXCOORD_0"]
        reference = doc["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]
        reference["texCoord"] = texcoord
        if override is not None:
            doc["extensionsUsed"] = ["KHR_texture_transform"]
            reference["extensions"] = {"KHR_texture_transform": {"texCoord": override}}
        doc["materials"][0]["extras"] = {"exampleTexture": {"index": 0, "texCoord": 1}}
        write_glb(source, doc, body)
        for target in (output, glb):
            target.write_bytes(sentinel)
        proc = subprocess.run([exe, "-i", str(source), "-o", str(output), "--output-format", "both",
                               "--no-transfer-texcoord1", "--threads", "1", "-q", "64", "--json"],
                              capture_output=True, text=True)
        event = json.loads(proc.stdout.splitlines()[-1])
        if allow:
            if proc.returncode or event.get("type") != "result":
                return False
            after, _ = read_glb(glb)
            texture = after["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]
            if texture != reference or any("TEXCOORD_1" in p["attributes"] for p in after["meshes"][0]["primitives"]):
                return False
        elif (proc.returncode != 1 or event.get("type") != "error" or "TEXCOORD_1" not in event.get("message", "")
              or any(target.read_bytes() != sentinel for target in (output, glb))):
            return False
    return True


def check_multi_mesh_uv_policy(exe: str, workdir: str) -> bool:
    """An explicit opt-out affects every rewritten mesh, never its passthrough siblings."""
    doc, body, _, _ = build()
    doc["meshes"].append(copy.deepcopy(doc["meshes"][0]))
    original_node = next(node for node in doc["nodes"] if node.get("mesh") == 0)
    doc["scenes"][doc["scene"]]["nodes"].append(len(doc["nodes"]))
    doc["nodes"].append({**original_node, "mesh": 1, "translation": [4, 0, 0]})
    source = Path(workdir, "two_uv_meshes.glb")
    for name, flags, expected in (("default", [], (True, True)),
                                  ("drop_uv1", ["--no-transfer-texcoord1"], (False, False)),
                                  ("filtered", ["--no-transfer-texcoord1", "--min-remesh-faces", "2"], (False, True))):
        if name == "filtered":
            sibling = doc["meshes"][1]["primitives"][0]
            doc["accessors"].append({**doc["accessors"][sibling["indices"]], "count": 3})
            sibling["indices"] = len(doc["accessors"]) - 1
        write_glb(source, doc, body)
        out = source.with_suffix(f".{name}.glb")
        proc = subprocess.run([exe, "--input", str(source), "--output", str(out), "--target-quads", "64",
                               "--threads", "1", "--json", "--log-level", "quiet", *flags],
                              capture_output=True, text=True)
        if proc.returncode:
            print(f"{name}: CLI failed: {proc.stdout[-400:]} {proc.stderr[-400:]}")
            return False
        report = json.loads(proc.stdout.splitlines()[-1])
        skipped = int(name == "filtered")
        counts = report.get("meshes"), report.get("skippedByMinimum")
        if not report.get("multiMesh") or counts != (2 - skipped, skipped):
            print(f"{name}: unexpected remesh counts {counts}")
            return False
        result, binary = read_glb(out)
        for i, mesh in enumerate(result["meshes"]):
            untouched = name == "filtered" and i == 1
            remeshed = "AR_quads" in mesh.get("extras", {})
            if remeshed != (not untouched):
                print(f"{name}: incorrect identity for mesh {i}: remeshed={remeshed}")
                return False
            for prim in mesh["primitives"]:
                attrs = prim["attributes"]
                required = {"POSITION", "TEXCOORD_0", "_MASK", "_AO", "JOINTS_0", "WEIGHTS_0"}
                if not required.issubset(attrs):
                    print(f"{name}: mesh {i} missing {required.difference(attrs)}")
                    return False
                if ("TEXCOORD_1" in attrs) != expected[i]:
                    print(f"{name}: mesh {i} has unexpected second UV transfer policy")
                    return False
                if untouched:
                    src_attrs = doc["meshes"][i]["primitives"][0]["attributes"]
                    if values(result, binary, attrs["TEXCOORD_1"])[0] != values(doc, body, src_attrs["TEXCOORD_1"])[0]:
                        print(f"{name}: passthrough UV1 values changed")
                        return False
        print(f"multi-UV {name}: TEXCOORD_1 {expected}, untouched meshes {skipped}")
    return _check_material_bindings(exe, workdir)
