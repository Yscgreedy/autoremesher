#!/usr/bin/env python3
"""Fetch and organize categorized local real-asset test cases into build/local-assets/."""

import argparse
import json
import os
import shutil
import struct
import sys
import urllib.error
import urllib.request

HEADERS = {"User-Agent": "AutoRemesher-LocalAssets/1.0"}

KHRONOS_RIGGED = {
    "Fox.glb": "https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/main/Models/Fox/glTF-Binary/Fox.glb",
    "CesiumMan.glb": "https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/main/Models/CesiumMan/glTF-Binary/CesiumMan.glb",
}

POLYHAVEN_OPEN = ["marble_bust_01", "horse_statue_01"]
POLYHAVEN_MULTIMESH = ["Camera_01", "fire_hydrant"]
POLYHAVEN_TEXTURED = ["marble_bust_01", "brass_vase_03"]

COMMON_CLEAN_MODELS = {
    "spot.obj": "https://raw.githubusercontent.com/alecjacobson/common-3d-test-models/master/data/spot.obj",
    "fandisk.obj": "https://raw.githubusercontent.com/alecjacobson/common-3d-test-models/master/data/fandisk.obj",
    "stanford-bunny.obj": "https://raw.githubusercontent.com/alecjacobson/common-3d-test-models/master/data/stanford-bunny.obj",
    "armadillo.obj": "https://raw.githubusercontent.com/alecjacobson/common-3d-test-models/master/data/armadillo.obj",
}

ISSUE137_AI_STRESS = [
    "rp_prep_solid.obj",
    "head_in.obj",
    "hard_surface_shoe.obj",
    "body_clean.obj",
]
ISSUE137_OPEN = ["open_shell_thin.obj"]

HARD_SURFACE_IDS = {"hard_surface_shoe", "fandisk", "Camera_01", "fire_hydrant"}


def fetch_bytes(url: str, timeout: int = 45) -> bytes:
    req = urllib.request.Request(url, headers=HEADERS)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def read_glb_chunks(path: str):
    with open(path, "rb") as f:
        header = f.read(12)
        if len(header) < 12:
            raise ValueError(f"{path}: truncated GLB header")
        magic, version, _ = struct.unpack("<4sII", header)
        if magic != b"glTF" or version != 2:
            raise ValueError(f"{path}: not a glTF 2.0 binary")
        json_len, json_type = struct.unpack("<II", f.read(8))
        if json_type != 0x4E4F534A:
            raise ValueError(f"{path}: expected JSON chunk first")
        gltf = json.loads(f.read(json_len).decode("utf-8"))
        bin_bytes = b""
        rem = f.read(8)
        if len(rem) == 8:
            bin_len, bin_type = struct.unpack("<II", rem)
            if bin_type == 0x004E4942:
                bin_bytes = f.read(bin_len)
        return gltf, bin_bytes


def write_glb(gltf: dict, bin_bytes: bytes, out_path: str) -> None:
    buffers = gltf.get("buffers", [])
    if not buffers:
        buffers = [{}]
        gltf["buffers"] = buffers
    buffers[0].pop("uri", None)
    buffers[0]["byteLength"] = len(bin_bytes)

    json_bytes = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    json_bytes += b" " * ((4 - (len(json_bytes) % 4)) % 4)
    bin_padded = bin_bytes + b"\x00" * ((4 - (len(bin_bytes) % 4)) % 4)
    total_len = 12 + 8 + len(json_bytes) + 8 + len(bin_padded)

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(struct.pack("<III", 0x46546C67, 2, total_len))
        f.write(struct.pack("<II", len(json_bytes), 0x4E4F534A))
        f.write(json_bytes)
        f.write(struct.pack("<II", len(bin_padded), 0x004E4942))
        f.write(bin_padded)


def strip_textures(obj):
    if isinstance(obj, dict):
        out = {}
        for k, v in obj.items():
            if k == "extensions" and isinstance(v, dict):
                ext_out = strip_textures(v)
                if ext_out:
                    out[k] = ext_out
            elif k.endswith("Texture") or k == "texture":
                continue
            else:
                out[k] = strip_textures(v)
        return out
    if isinstance(obj, list):
        return [strip_textures(x) for x in obj]
    return obj


def mime_from_uri(uri: str) -> str:
    lower = uri.lower()
    if lower.endswith(".png"):
        return "image/png"
    if lower.endswith(".webp"):
        return "image/webp"
    return "image/jpeg"


def fetch_polyhaven_glb(asset_id: str, out_path: str, keep_textures: bool) -> None:
    info = json.loads(fetch_bytes(f"https://api.polyhaven.com/files/{asset_id}").decode("utf-8"))
    g_entry = info["gltf"]["1k"]["gltf"]
    gltf = json.loads(fetch_bytes(g_entry["url"]).decode("utf-8"))
    includes = g_entry.get("include", {})
    bin_entries = [(k, v) for k, v in includes.items() if k.endswith(".bin")]
    if len(bin_entries) != 1:
        raise RuntimeError(f"{asset_id}: expected 1 .bin file, got {[k for k, _ in bin_entries]}")
    bin_bytes = bytearray(fetch_bytes(bin_entries[0][1]["url"]))

    if not keep_textures:
        gltf.pop("images", None)
        gltf.pop("textures", None)
        gltf.pop("samplers", None)
        if "materials" in gltf:
            gltf["materials"] = [strip_textures(m) for m in gltf["materials"]]
        write_glb(gltf, bytes(bin_bytes), out_path)
        return

    norm_includes = {k.replace("\\", "/").lstrip("./"): v for k, v in includes.items()}
    buffer_views = gltf.setdefault("bufferViews", [])
    for img in gltf.get("images", []):
        uri = img.get("uri")
        if not uri:
            continue
        norm_uri = uri.replace("\\", "/").lstrip("./")
        entry = norm_includes.get(norm_uri)
        if entry is None:
            basename = os.path.basename(norm_uri)
            for k, v in norm_includes.items():
                if os.path.basename(k) == basename:
                    entry = v
                    break
        if entry is None:
            raise RuntimeError(f"{asset_id}: missing include for image uri '{uri}'")
        img_bytes = fetch_bytes(entry["url"])
        pad = (4 - (len(bin_bytes) % 4)) % 4
        if pad:
            bin_bytes.extend(b"\x00" * pad)
        offset = len(bin_bytes)
        bin_bytes.extend(img_bytes)
        bv_idx = len(buffer_views)
        buffer_views.append({
            "buffer": 0,
            "byteOffset": offset,
            "byteLength": len(img_bytes),
        })
        img.pop("uri", None)
        img["bufferView"] = bv_idx
        img["mimeType"] = mime_from_uri(uri)

    write_glb(gltf, bytes(bin_bytes), out_path)


def weld_glb_to_obj(glb_path: str, obj_path: str, tol: float = 1e-5) -> None:
    gltf, blob = read_glb_chunks(glb_path)
    accs = gltf.get("accessors", [])
    bvs = gltf.get("bufferViews", [])

    vmap = {}
    verts = []
    tris = []

    def read_indices(acc_idx: int):
        acc = accs[acc_idx]
        bv = bvs[acc["bufferView"]]
        off = bv.get("byteOffset", 0) + acc.get("byteOffset", 0)
        ctype = acc["componentType"]
        fmt = {5121: "<B", 5123: "<H", 5125: "<I"}[ctype]
        step = struct.calcsize(fmt)
        stride = bv.get("byteStride", step)
        return [struct.unpack_from(fmt, blob, off + i * stride)[0] for i in range(acc["count"])]

    for mesh in gltf.get("meshes", []):
        for prim in mesh.get("primitives", []):
            if prim.get("mode", 4) != 4:
                continue
            attrs = prim.get("attributes", {})
            if "POSITION" not in attrs:
                continue
            pos_acc = accs[attrs["POSITION"]]
            pos_bv = bvs[pos_acc["bufferView"]]
            pos_off = pos_bv.get("byteOffset", 0) + pos_acc.get("byteOffset", 0)
            pos_stride = pos_bv.get("byteStride", 12)

            local_remap = []
            for i in range(pos_acc["count"]):
                x, y, z = struct.unpack_from("<fff", blob, pos_off + i * pos_stride)
                key = (round(x / tol), round(y / tol), round(z / tol))
                idx = vmap.get(key)
                if idx is None:
                    idx = len(verts)
                    vmap[key] = idx
                    verts.append((x, y, z))
                local_remap.append(idx)

            if "indices" in prim:
                indices = read_indices(prim["indices"])
            else:
                indices = list(range(pos_acc["count"]))
            for i in range(0, len(indices) - 2, 3):
                a = local_remap[indices[i]]
                b = local_remap[indices[i + 1]]
                c = local_remap[indices[i + 2]]
                if a != b and b != c and a != c:
                    tris.append((a, b, c))

    os.makedirs(os.path.dirname(obj_path), exist_ok=True)
    with open(obj_path, "w", encoding="utf-8") as f:
        for x, y, z in verts:
            f.write(f"v {x:.8f} {y:.8f} {z:.8f}\n")
        for a, b, c in tris:
            f.write(f"f {a + 1} {b + 1} {c + 1}\n")


def inspect_asset(path: str, category: str, rel_path: str) -> dict:
    asset_id = os.path.splitext(os.path.basename(path))[0]
    ext = os.path.splitext(path)[1].lower().lstrip(".")
    preset = "hard-surface" if asset_id in HARD_SURFACE_IDS else "organic"
    if asset_id in ("rp_prep_solid", "stanford-bunny", "armadillo"):
        targets = [2000, 6000]
    elif asset_id == "open_shell_thin":
        targets = [200]
    else:
        targets = [2000]

    info = {
        "id": asset_id,
        "category": category,
        "path": rel_path.replace("\\", "/"),
        "format": ext,
        "bytes": os.path.getsize(path),
        "vertices": 0,
        "triangles": 0,
        "meshes": 1,
        "materials": 0,
        "images": 0,
        "skins": 0,
        "animations": 0,
        "preset": preset,
        "targets": targets,
    }
    if ext == "obj":
        v_cnt = 0
        f_cnt = 0
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            for line in f:
                if line.startswith("v "):
                    v_cnt += 1
                elif line.startswith("f "):
                    f_cnt += 1
        info["vertices"] = v_cnt
        info["triangles"] = f_cnt
    elif ext == "glb":
        gltf, _ = read_glb_chunks(path)
        accs = gltf.get("accessors", [])
        verts = 0
        tris = 0
        for m in gltf.get("meshes", []):
            for pr in m.get("primitives", []):
                attrs = pr.get("attributes", {})
                if "POSITION" in attrs:
                    verts += accs[attrs["POSITION"]]["count"]
                if "indices" in pr:
                    tris += accs[pr["indices"]]["count"] // 3
                elif "POSITION" in attrs:
                    tris += accs[attrs["POSITION"]]["count"] // 3
        info["vertices"] = verts
        info["triangles"] = tris
        info["meshes"] = len(gltf.get("meshes", []))
        info["materials"] = len(gltf.get("materials", []))
        info["images"] = len(gltf.get("images", []))
        info["skins"] = len(gltf.get("skins", []))
        info["animations"] = len(gltf.get("animations", []))
    return info


def copy_if_present(src: str, dst: str, force: bool) -> bool:
    if not os.path.isfile(src):
        return False
    if os.path.isfile(dst) and not force:
        return True
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", default="build/local-assets", help="Target directory for organized local assets")
    ap.add_argument("--issue137-dir", default="build/issue137-real-assets", help="Existing issue137 real assets dir")
    ap.add_argument("--polyhaven-dir", default="build/real-assets-polyhaven", help="Existing PolyHaven assets dir")
    ap.add_argument("--skip-network", action="store_true", help="Do not download missing assets over HTTP")
    ap.add_argument("--force", action="store_true", help="Re-copy, re-weld, and re-download existing files")
    args = ap.parse_args()

    out_dir = args.out_dir
    categories = ("clean", "ai_stress", "open", "multimesh", "textured", "rigged")
    for sub in categories:
        os.makedirs(os.path.join(out_dir, sub), exist_ok=True)

    # 1. Copy existing issue137 assets into ai_stress (Tier B) and open
    for name in ISSUE137_AI_STRESS:
        src = os.path.join(args.issue137_dir, name)
        dst = os.path.join(out_dir, "ai_stress", name)
        if not copy_if_present(src, dst, args.force):
            print(f"[warn] missing local asset: {src}")

    for name in ISSUE137_OPEN:
        src = os.path.join(args.issue137_dir, name)
        dst = os.path.join(out_dir, "open", name)
        if not copy_if_present(src, dst, args.force):
            print(f"[warn] missing local asset: {src}")

    # 2. Copy or fetch PolyHaven open & multimesh GLBs
    for cat, ids in (("open", POLYHAVEN_OPEN), ("multimesh", POLYHAVEN_MULTIMESH)):
        for aid in ids:
            fname = f"{aid}.glb"
            dst = os.path.join(out_dir, cat, fname)
            if os.path.isfile(dst) and not args.force:
                continue
            src = os.path.join(args.polyhaven_dir, fname)
            if copy_if_present(src, dst, args.force):
                continue
            if args.skip_network:
                print(f"[warn] skipped network fetch for {fname}")
                continue
            try:
                print(f"[fetch] PolyHaven {aid} -> {dst}")
                fetch_polyhaven_glb(aid, dst, keep_textures=False)
            except (urllib.error.URLError, RuntimeError, OSError) as exc:
                print(f"[warn] failed to fetch {aid}: {exc}")

    # 3. Generate position-welded watertight OBJs from PolyHaven sculptures -> clean (Tier A)
    for aid in POLYHAVEN_OPEN:
        glb_src = os.path.join(out_dir, "open", f"{aid}.glb")
        obj_dst = os.path.join(out_dir, "clean", f"{aid}_welded.obj")
        if os.path.isfile(glb_src) and (args.force or not os.path.isfile(obj_dst)):
            print(f"[weld] {glb_src} -> {obj_dst}")
            weld_glb_to_obj(glb_src, obj_dst)

    # 3b. Fetch clean low-genus academic/CAD test models -> clean (Tier A)
    for fname, url in COMMON_CLEAN_MODELS.items():
        dst = os.path.join(out_dir, "clean", fname)
        if os.path.isfile(dst) and not args.force:
            continue
        if args.skip_network:
            print(f"[warn] skipped network fetch for {fname}")
            continue
        try:
            print(f"[fetch] Common3D {fname} -> {dst}")
            data = fetch_bytes(url)
            with open(dst, "wb") as f:
                f.write(data)
        except (urllib.error.URLError, OSError) as exc:
            print(f"[warn] failed to fetch {fname}: {exc}")

    # 4. Fetch textured 1k PolyHaven GLBs (with embedded images for baking tests)
    for aid in POLYHAVEN_TEXTURED:
        dst = os.path.join(out_dir, "textured", f"{aid}_textured.glb")
        if os.path.isfile(dst) and not args.force:
            continue
        if args.skip_network:
            print(f"[warn] skipped network fetch for {dst}")
            continue
        try:
            print(f"[fetch] PolyHaven 1k textured {aid} -> {dst}")
            fetch_polyhaven_glb(aid, dst, keep_textures=True)
        except (urllib.error.URLError, RuntimeError, OSError) as exc:
            print(f"[warn] failed to fetch textured {aid}: {exc}")

    # 5. Fetch rigged/animated Khronos glTF-Sample-Assets
    for fname, url in KHRONOS_RIGGED.items():
        dst = os.path.join(out_dir, "rigged", fname)
        if os.path.isfile(dst) and not args.force:
            continue
        if args.skip_network:
            print(f"[warn] skipped network fetch for {fname}")
            continue
        try:
            print(f"[fetch] Khronos {fname} -> {dst}")
            data = fetch_bytes(url)
            with open(dst, "wb") as f:
                f.write(data)
        except (urllib.error.URLError, OSError) as exc:
            print(f"[warn] failed to fetch {fname}: {exc}")

    # 6. Build manifest.json
    assets = []
    for cat in categories:
        cat_dir = os.path.join(out_dir, cat)
        for fname in sorted(os.listdir(cat_dir)):
            if not fname.lower().endswith((".obj", ".glb")):
                continue
            full = os.path.join(cat_dir, fname)
            rel = os.path.join(cat, fname)
            assets.append(inspect_asset(full, cat, rel))

    manifest = {
        "schema": 1,
        "generated_by": "tools/fetch_local_assets.py",
        "assets": assets,
    }
    manifest_path = os.path.join(out_dir, "manifest.json")
    with open(manifest_path, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
    print(f"Wrote {manifest_path} ({len(assets)} assets)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
