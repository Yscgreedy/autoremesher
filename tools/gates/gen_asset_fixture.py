#!/usr/bin/env python3
"""End-to-end asset gate: build the rigged fixture, remesh it, assert preservation.

Runs the real CLI twice (default and --no-transfer-skin) on the hand-built
two-material, two-bone fixture and then hands the output to
tools/asset_preservation_gate.py.  Keeping the fixture generation and the
assertions in separate programs is deliberate: the gate must not trust the code
it is measuring.
"""

import argparse
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile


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


def write_extra_node(source, target):
    """Append a second node referencing mesh 0, keeping the rig and animation."""
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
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
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True)
    parser.add_argument("--keep", action="store_true", help="keep the temporary directory")
    arguments = parser.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    fixture_tool = os.path.join(root, "tools", "fixtures", "make_glb_fixture.py")
    multi_tool = os.path.join(root, "tools", "fixtures", "make_multi_fixture.py")
    gate = os.path.join(root, "tools", "asset_preservation_gate.py")
    workdir = tempfile.mkdtemp(prefix="ar-assets-")
    fixture = os.path.join(workdir, "skinned_multi_material.glb")
    output = os.path.join(workdir, "remeshed.glb")
    no_skin_output = os.path.join(workdir, "no_skin.glb")
    ok = True
    try:
        ok = run([sys.executable, fixture_tool, "--output", fixture], "generate the fixture") and ok
        ok = run([arguments.exe, "--input", fixture, "--output", output,
                     "--target-quads", "8", "--quiet"], "remesh the fixture") and ok
        if ok:
            ok = run([sys.executable, gate, "--input", fixture, "--output", output,
                         "--require-skin", "--require-tangent"], "asset preservation") and ok
        baked_output = os.path.join(workdir, "baked.glb")
        ok = run([arguments.exe, "--input", fixture, "--output", baked_output,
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
            sys.path.insert(0, os.path.join(root, "tools"))
            from asset_preservation_gate import read_glb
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
        ok = run([arguments.exe, "--input", fixture, "--output", baked_obj,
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

        rigged_multi = os.path.join(workdir, "rigged_multi.glb")
        rigged_multi_out = os.path.join(workdir, "rigged_multi_out.glb")
        write_extra_node(fixture, rigged_multi)
        ok = run([arguments.exe, "--input", rigged_multi, "--output", rigged_multi_out,
                     "--target-quads", "60", "--quiet"], "remesh a rigged multi-node scene") and ok
        if ok:
            sys.path.insert(0, os.path.join(root, "tools"))
            from asset_preservation_gate import read_glb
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

        multi_fixture = os.path.join(workdir, "multi.glb")
        multi_output = os.path.join(workdir, "multi_out.glb")
        ok = run([sys.executable, multi_tool, "--output", multi_fixture], "generate the multi-mesh fixture") and ok
        ok = run([arguments.exe, "--input", multi_fixture, "--output", multi_output,
                     "--target-quads", "60", "--bake-textures", "--quiet"],
                    "remesh the multi-mesh fixture (bake skipped by contract)") and ok
        if ok:
            sys.path.insert(0, os.path.join(root, "tools"))
            from asset_preservation_gate import read_glb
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
        ok = run([arguments.exe, "--input", fixture, "--output", no_skin_output,
                     "--target-quads", "8", "--no-transfer-skin", "--quiet"],
                    "remesh without skin transfer") and ok
        if ok:
            # The detach path is part of the contract: no weights means no skin
            # reference, not a node pointing at a skin the mesh cannot drive.
            sys.path.insert(0, os.path.join(root, "tools"))
            from asset_preservation_gate import read_glb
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
            ok = run([sys.executable, gate, "--output", rigged_multi_out],
                     "rigged multi-node BIN compaction") and ok
            ok = run([sys.executable, gate, "--output", multi_output],
                     "multi-mesh BIN compaction") and ok
        det_t1 = os.path.join(workdir, "det_t1.glb")
        det_t2 = os.path.join(workdir, "det_t2.glb")
        ok = run([arguments.exe, "--input", fixture, "--output", det_t1,
                  "--target-quads", "8", "--threads", "1", "--quiet"],
                 "deterministic export (--threads 1)") and ok
        ok = run([arguments.exe, "--input", fixture, "--output", det_t2,
                  "--target-quads", "8", "--threads", "2", "--quiet"],
                 "deterministic export (--threads 2)") and ok
        if ok:
            h1 = hashlib.sha256(open(det_t1, "rb").read()).hexdigest()
            h2 = hashlib.sha256(open(det_t2, "rb").read()).hexdigest()
            if h1 != h2:
                print("FAIL: --threads 1 (%s) and --threads 2 (%s) GLB outputs differ" % (h1, h2))
                ok = False

        cm_fixture = os.path.join(workdir, "color_morph.glb")
        cm_out_t1 = os.path.join(workdir, "color_morph_t1.glb")
        cm_out_t2 = os.path.join(workdir, "color_morph_t2.glb")
        cm_noskin = os.path.join(workdir, "color_morph_noskin.glb")
        write_color_and_morph_fixture(fixture, cm_fixture)
        ok = run([arguments.exe, "--input", cm_fixture, "--output", cm_out_t1,
                  "--target-quads", "8", "--threads", "1", "--quiet"],
                 "remesh COLOR_0 + morph targets (--threads 1)") and ok
        ok = run([arguments.exe, "--input", cm_fixture, "--output", cm_out_t2,
                  "--target-quads", "8", "--threads", "2", "--quiet"],
                 "remesh COLOR_0 + morph targets (--threads 2)") and ok
        ok = run([arguments.exe, "--input", cm_fixture, "--output", cm_noskin,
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
