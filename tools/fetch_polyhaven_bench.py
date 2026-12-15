#!/usr/bin/env python3
"""Fetch and verify the Poly Haven CC0 benchmark asset set for #261.

The script downloads 1k glTF geometry+UV from the Poly Haven public API and
packs each model into a self-contained GLB in build/polyhaven-bench/ using the
same GLB layout as tools/fetch_local_assets.py. Six already-present GLBs under
build/real-assets-polyhaven/ are part of the set: they are copied verbatim when
present (a fresh fetch reproduces the same bytes) and are never modified.

By default all textures are stripped from materials/images/bufferViews unless
an asset is marked textures=True in ASSETS; those assets keep their 1k textures
embedded in the GLB binary chunk (images use bufferView + mimeType, never uri).

The tracked manifest tools/metrics/polyhaven_bench_manifest.json records
asset_id/name/source_url/license/format/triangles/has_uv/sha256/category/
preset/targets/textures plus geometry metadata. `--check` is fully offline: it
re-hashes the local GLBs and re-validates glTF 2.0, TEXCOORD_0, triangle counts
and manifest coverage without touching the network.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import sys
import urllib.error
import urllib.request

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_OUT_DIR = os.path.join(REPO_ROOT, "build", "polyhaven-bench")
DEFAULT_MANIFEST = os.path.join(REPO_ROOT, "tools", "metrics", "polyhaven_bench_manifest.json")
EXISTING_DIR = os.path.join(REPO_ROOT, "build", "real-assets-polyhaven")
HEADERS = {"User-Agent": "AutoRemesher-PolyHavenBench/1.0"}
LICENSE = "CC0-1.0"
LICENSE_URL = "https://polyhaven.com/license"
API_FILES = "https://api.polyhaven.com/files/{asset_id}"
SOURCE_URL = "https://polyhaven.com/a/{asset_id}"
REQUIRED_FIELDS = (
    "asset_id",
    "name",
    "source_url",
    "license",
    "format",
    "triangles",
    "has_uv",
    "sha256",
    "category",
    "preset",
    "targets",
    "textures",
)
COVERAGE_CATEGORIES = ("organic", "hard-surface", "open-shell", "multi-mesh")

# Built-in manifest. Existing assets are copied from build/real-assets-polyhaven
# when available; new assets are fetched from Poly Haven at 1k glTF.
ASSETS = [
    {
        "asset_id": "Camera_01",
        "name": "Camera 01",
        "authors": ["Rajil Jose Macatangay"],
        "origin": "existing",
        "category": "multi-mesh",
        "coverage": ["hard-surface", "multi-mesh"],
        "preset": "hard-surface",
        "textures": False,
    },
    {
        "asset_id": "brass_vase_03",
        "name": "Brass Vase 03",
        "authors": ["Rico Cilliers"],
        "origin": "existing",
        "category": "hard-surface",
        "coverage": ["hard-surface"],
        "preset": "hard-surface",
        "textures": False,
    },
    {
        "asset_id": "fire_hydrant",
        "name": "Fire Hydrant",
        "authors": ["Gon\u00e7alo Fel\u00edcio"],
        "origin": "existing",
        "category": "multi-mesh",
        "coverage": ["hard-surface", "multi-mesh"],
        "preset": "hard-surface",
        "textures": False,
    },
    {
        "asset_id": "horse_statue_01",
        "name": "Horse Statue 01",
        "authors": ["Rico Cilliers"],
        "origin": "existing",
        "category": "organic",
        "coverage": ["organic"],
        "preset": "organic",
        "textures": False,
    },
    {
        "asset_id": "marble_bust_01",
        "name": "Marble Bust 01",
        "authors": ["Rico Cilliers"],
        "origin": "existing",
        "category": "organic",
        "coverage": ["organic"],
        "preset": "organic",
        "textures": False,
    },
    {
        "asset_id": "plastic_monobloc_chair_01",
        "name": "Plastic Monobloc Chair 01",
        "authors": ["Kuutti Siitonen"],
        "origin": "existing",
        "category": "hard-surface",
        "coverage": ["hard-surface"],
        "preset": "hard-surface",
        "textures": False,
    },
    {
        "asset_id": "bronze_shark_statue",
        "name": "Bronze Shark Statue",
        "authors": ["Tina"],
        "origin": "download",
        "category": "organic",
        "coverage": ["organic"],
        "preset": "organic",
        "textures": True,
    },
    {
        "asset_id": "carved_wooden_elephant",
        "name": "Carved Wooden Elephant",
        "authors": ["Greg Zaal"],
        "origin": "download",
        "category": "organic",
        "coverage": ["organic"],
        "preset": "organic",
        "textures": False,
    },
    {
        "asset_id": "concrete_cat_statue",
        "name": "Concrete Cat Statue",
        "authors": ["Rico Cilliers", "Riley Queen"],
        "origin": "download",
        "category": "organic",
        "coverage": ["organic"],
        "preset": "organic",
        "textures": False,
    },
    {
        "asset_id": "horse_head",
        "name": "Horse Head",
        "authors": ["Tina"],
        "origin": "download",
        "category": "organic",
        "coverage": ["organic"],
        "preset": "organic",
        "textures": False,
    },
    {
        "asset_id": "ArmChair_01",
        "name": "Arm Chair 01",
        "authors": ["Kirill Sannikov"],
        "origin": "download",
        "category": "hard-surface",
        "coverage": ["hard-surface"],
        "preset": "hard-surface",
        "textures": True,
    },
    {
        "asset_id": "Drill_01",
        "name": "Drill 01",
        "authors": ["Fernando Quinn"],
        "origin": "download",
        "category": "hard-surface",
        "coverage": ["hard-surface"],
        "preset": "hard-surface",
        "textures": False,
    },
    {
        "asset_id": "SchoolChair_01",
        "name": "School Chair 01",
        "authors": ["Ethan Place"],
        "origin": "download",
        "category": "hard-surface",
        "coverage": ["hard-surface"],
        "preset": "hard-surface",
        "textures": False,
    },
    {
        "asset_id": "bench_vice_01",
        "name": "Bench Vice 01",
        "authors": ["Yann Kervran", "Antanas Kep"],
        "origin": "download",
        "category": "multi-mesh",
        "coverage": ["hard-surface", "multi-mesh"],
        "preset": "hard-surface",
        "textures": False,
    },
    {
        "asset_id": "GothicCommode_01",
        "name": "Gothic Commode 01",
        "authors": ["Kirill Sannikov"],
        "origin": "download",
        "category": "multi-mesh",
        "coverage": ["hard-surface", "multi-mesh"],
        "preset": "hard-surface",
        "textures": False,
    },
    {
        "asset_id": "fern_02",
        "name": "Fern 02",
        "authors": ["Rob Tuytel", "Rico Cilliers"],
        "origin": "download",
        "category": "open-shell",
        "coverage": ["organic", "open-shell"],
        "preset": "organic",
        "textures": False,
    },
    {
        "asset_id": "compost_bag_02",
        "name": "Compost Bag 02",
        "authors": ["Satyaki Mandal"],
        "origin": "download",
        "category": "open-shell",
        "coverage": ["open-shell"],
        "preset": "organic",
        "textures": False,
    },
    {
        "asset_id": "covered_car",
        "name": "Covered Car",
        "authors": ["MP"],
        "origin": "download",
        "category": "open-shell",
        "coverage": ["organic", "open-shell", "multi-mesh"],
        "preset": "organic",
        "textures": False,
    },
    {
        "asset_id": "chemistry_set",
        "name": "Chemistry Set",
        "authors": ["Ji\u0159\u00ed Pt\u00e1\u010dek"],
        "origin": "download",
        "category": "multi-mesh",
        "coverage": ["hard-surface", "multi-mesh"],
        "preset": "hard-surface",
        "textures": False,
    },
]


class AssetError(RuntimeError):
    pass


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch_bytes(url: str, timeout: int = 90) -> bytes:
    req = urllib.request.Request(url, headers=HEADERS)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.read()
    except (urllib.error.URLError, OSError) as exc:
        raise AssetError(f"network fetch failed for {url}: {exc}") from exc


def read_glb_chunks(path: str):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 20:
        raise AssetError(f"{path}: truncated GLB ({len(data)} bytes)")
    magic, version, total_len = struct.unpack_from("<4sII", data, 0)
    if magic != b"glTF" or version != 2:
        raise AssetError(f"{path}: not a glTF 2.0 binary")
    if total_len != len(data):
        raise AssetError(f"{path}: GLB header length {total_len} != file bytes {len(data)}")
    off = 12
    json_len, json_type = struct.unpack_from("<II", data, off)
    off += 8
    if json_type != 0x4E4F534A:
        raise AssetError(f"{path}: expected JSON chunk first")
    if off + json_len > len(data):
        raise AssetError(f"{path}: JSON chunk exceeds file length")
    try:
        gltf = json.loads(data[off:off + json_len].decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise AssetError(f"{path}: invalid JSON chunk: {exc}") from exc
    off += json_len
    bin_bytes = b""
    if off + 8 <= len(data):
        bin_len, bin_type = struct.unpack_from("<II", data, off)
        off += 8
        if bin_type != 0x004E4942:
            raise AssetError(f"{path}: expected BIN chunk second")
        if off + bin_len > len(data):
            raise AssetError(f"{path}: BIN chunk exceeds file length")
        bin_bytes = data[off:off + bin_len]
        off += bin_len
    if off != len(data):
        raise AssetError(f"{path}: trailing {len(data) - off} bytes after GLB chunks")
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
    files = json.loads(fetch_bytes(API_FILES.format(asset_id=asset_id)).decode("utf-8"))
    try:
        g_entry = files["gltf"]["1k"]["gltf"]
    except (KeyError, TypeError) as exc:
        raise AssetError(f"{asset_id}: Poly Haven API has no gltf/1k/gltf entry") from exc
    gltf = json.loads(fetch_bytes(g_entry["url"]).decode("utf-8"))
    includes = g_entry.get("include", {})
    bin_entries = [(k, v) for k, v in includes.items() if k.endswith(".bin")]
    if len(bin_entries) != 1:
        raise AssetError(f"{asset_id}: expected 1 .bin file, got {[k for k, _ in bin_entries]}")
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
            raise AssetError(f"{asset_id}: missing include for image uri '{uri}'")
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


def inspect_glb(path: str, expect_textures: bool | None = None) -> dict:
    gltf, bin_bytes = read_glb_chunks(path)
    errors = []
    version = str(gltf.get("asset", {}).get("version", ""))
    if version != "2.0":
        errors.append(f"asset.version is {version!r}, expected '2.0'")
    buffers = gltf.get("buffers", [])
    if not buffers:
        errors.append("missing buffers")
    else:
        if buffers[0].get("uri") is not None:
            errors.append("buffer[0] must be embedded (uri present)")
        declared = buffers[0].get("byteLength")
        if not isinstance(declared, int) or declared < 0:
            errors.append(f"buffer[0].byteLength is invalid: {declared!r}")
        elif declared > len(bin_bytes) or len(bin_bytes) - declared > 3:
            errors.append(f"buffer[0].byteLength {declared} incompatible with BIN chunk {len(bin_bytes)}")
        elif any(bin_bytes[declared:]):
            errors.append("non-zero GLB padding bytes")
    accs = gltf.get("accessors", [])
    bvs = gltf.get("bufferViews", [])

    def check_accessor(acc_idx, label):
        if not isinstance(acc_idx, int) or not (0 <= acc_idx < len(accs)):
            errors.append(f"{label} references missing accessor {acc_idx}")
            return None
        acc = accs[acc_idx]
        bv_idx = acc.get("bufferView")
        if not isinstance(bv_idx, int) or not (0 <= bv_idx < len(bvs)):
            errors.append(f"{label} accessor {acc_idx} has invalid bufferView {bv_idx}")
            return None
        return acc

    vertices = 0
    triangles = 0
    primitives = 0
    uv_missing = 0
    for mi, mesh in enumerate(gltf.get("meshes", [])):
        for pi, prim in enumerate(mesh.get("primitives", [])):
            primitives += 1
            label = f"mesh[{mi}].primitive[{pi}]"
            attrs = prim.get("attributes", {})
            if prim.get("mode", 4) != 4:
                errors.append(f"{label}: mode {prim.get('mode')} is not TRIANGLES")
            pos = check_accessor(attrs.get("POSITION"), label + ".POSITION")
            if pos is None:
                errors.append(f"{label}: missing POSITION")
            elif pos.get("type") != "VEC3":
                errors.append(f"{label}: POSITION type {pos.get('type')!r} != VEC3")
            uv = check_accessor(attrs.get("TEXCOORD_0"), label + ".TEXCOORD_0")
            if uv is None:
                uv_missing += 1
            elif uv.get("type") != "VEC2":
                errors.append(f"{label}: TEXCOORD_0 type {uv.get('type')!r} != VEC2")
            if pos is not None:
                vertices += int(pos.get("count", 0))
            if "indices" in prim:
                idx = check_accessor(prim.get("indices"), label + ".indices")
                if idx is not None:
                    count = int(idx.get("count", 0))
                    if count % 3:
                        errors.append(f"{label}: index count {count} not divisible by 3")
                    triangles += count // 3
            elif pos is not None:
                count = int(pos.get("count", 0))
                if count % 3:
                    errors.append(f"{label}: vertex count {count} not divisible by 3")
                triangles += count // 3
    if primitives == 0:
        errors.append("no mesh primitives")
    if uv_missing:
        errors.append(f"{uv_missing} primitive(s) missing TEXCOORD_0")

    images = gltf.get("images", [])
    for ii, img in enumerate(images):
        if img.get("uri") is not None:
            errors.append(f"images[{ii}] still has uri; textures must be embedded")
        bv_idx = img.get("bufferView")
        if not isinstance(bv_idx, int) or not (0 <= bv_idx < len(bvs)):
            errors.append(f"images[{ii}] missing bufferView")
        else:
            bv = bvs[bv_idx]
            off = int(bv.get("byteOffset", 0))
            length = int(bv.get("byteLength", 0))
            if off < 0 or length <= 0 or off + length > len(bin_bytes):
                errors.append(f"images[{ii}] bufferView range out of BIN bounds")
        mime = img.get("mimeType", "")
        if not str(mime).startswith("image/"):
            errors.append(f"images[{ii}] missing image/* mimeType")
    if expect_textures is True and not images:
        errors.append("expected embedded 1k textures but images[] is empty")
    if expect_textures is False and images:
        errors.append(f"expected stripped textures but found {len(images)} image(s)")

    if errors:
        raise AssetError(f"{path}: " + "; ".join(errors))
    with open(path, "rb") as f:
        data = f.read()
    return {
        "bytes": len(data),
        "sha256": sha256_bytes(data),
        "triangles": triangles,
        "vertices": vertices,
        "meshes": len(gltf.get("meshes", [])),
        "primitives": primitives,
        "has_uv": uv_missing == 0,
        "images": len(images),
        "materials": len(gltf.get("materials", [])),
        "gltf_version": version,
    }


def targets_for(triangles: int) -> list:
    return [2000, 6000] if triangles >= 6000 else [2000]


def expected_rel_path(asset_id: str) -> str:
    return f"build/polyhaven-bench/{asset_id}.glb"


def build_manifest_record(spec: dict, inspected: dict) -> dict:
    asset_id = spec["asset_id"]
    return {
        "asset_id": asset_id,
        "name": spec["name"],
        "authors": list(spec.get("authors", [])),
        "source_url": SOURCE_URL.format(asset_id=asset_id),
        "license": LICENSE,
        "license_url": LICENSE_URL,
        "format": "glb",
        "path": expected_rel_path(asset_id),
        "bytes": inspected["bytes"],
        "sha256": inspected["sha256"],
        "vertices": inspected["vertices"],
        "triangles": inspected["triangles"],
        "meshes": inspected["meshes"],
        "primitives": inspected["primitives"],
        "materials": inspected["materials"],
        "images": inspected["images"],
        "has_uv": inspected["has_uv"],
        "category": spec["category"],
        "coverage": list(spec["coverage"]),
        "preset": spec["preset"],
        "targets": targets_for(inspected["triangles"]),
        "textures": bool(spec["textures"]),
        "origin": spec["origin"],
    }


def cmd_fetch(out_dir: str, manifest_path: str) -> int:
    os.makedirs(out_dir, exist_ok=True)
    staging = os.path.join(out_dir, f".staging-{os.getpid()}")
    if os.path.isdir(staging):
        shutil.rmtree(staging)
    os.makedirs(staging)
    records = []
    try:
        for spec in ASSETS:
            asset_id = spec["asset_id"]
            staged_path = os.path.join(staging, asset_id + ".glb")
            source = os.path.join(EXISTING_DIR, asset_id + ".glb")
            if spec["origin"] == "existing" and os.path.isfile(source):
                shutil.copyfile(source, staged_path)
            else:
                fetch_polyhaven_glb(asset_id, staged_path, keep_textures=spec["textures"])
            inspected = inspect_glb(staged_path, expect_textures=spec["textures"])
            if not (2000 <= inspected["triangles"] <= 100000):
                raise AssetError(
                    f"{asset_id}: triangles {inspected['triangles']} outside 2k-100k target range"
                )
            rec = build_manifest_record(spec, inspected)
            records.append(rec)
            print(
                f"OK {asset_id}: {inspected['triangles']} tris, "
                f"{inspected['meshes']} mesh(es), {inspected['images']} image(s), "
                f"{inspected['bytes']} bytes"
            )
    except Exception:
        shutil.rmtree(staging, ignore_errors=True)
        raise

    manifest = {
        "schema": 1,
        "generated_by": "tools/fetch_polyhaven_bench.py",
        "license": LICENSE,
        "license_url": LICENSE_URL,
        "format": "glb-1k",
        "out_dir": "build/polyhaven-bench",
        "asset_count": len(records),
        "assets": records,
    }
    for rec in records:
        os.replace(os.path.join(staging, rec["asset_id"] + ".glb"), os.path.join(out_dir, rec["asset_id"] + ".glb"))
    shutil.rmtree(staging, ignore_errors=True)
    os.makedirs(os.path.dirname(manifest_path), exist_ok=True)
    tmp_manifest = manifest_path + f".tmp-{os.getpid()}"
    with open(tmp_manifest, "w", encoding="utf-8", newline="\n") as f:
        json.dump(manifest, f, indent=2, ensure_ascii=False)
        f.write("\n")
    os.replace(tmp_manifest, manifest_path)
    print(f"Wrote {len(records)} assets to {out_dir}")
    print(f"Wrote manifest {manifest_path}")
    return 0


def cmd_check(out_dir: str, manifest_path: str) -> int:
    errors = []
    try:
        with open(manifest_path, "r", encoding="utf-8") as f:
            manifest = json.load(f)
    except FileNotFoundError:
        print(f"ERROR: manifest not found: {manifest_path}", file=sys.stderr)
        return 1
    except (OSError, json.JSONDecodeError) as exc:
        print(f"ERROR: cannot read manifest {manifest_path}: {exc}", file=sys.stderr)
        return 1

    if not isinstance(manifest, dict):
        print("ERROR: manifest root must be a JSON object", file=sys.stderr)
        return 1
    assets = manifest.get("assets")
    if not isinstance(assets, list):
        print("ERROR: manifest.assets must be a list", file=sys.stderr)
        return 1
    if manifest.get("schema") != 1:
        errors.append(f"manifest.schema is {manifest.get('schema')!r}, expected 1")
    if manifest.get("license") != LICENSE:
        errors.append(f"manifest.license is {manifest.get('license')!r}, expected {LICENSE!r}")
    if manifest.get("asset_count") != len(assets):
        errors.append(f"manifest.asset_count {manifest.get('asset_count')} != {len(assets)} assets")
    if len(assets) < 14:
        errors.append(f"manifest has {len(assets)} assets, need at least 14")

    by_id = {}
    for i, rec in enumerate(assets):
        if not isinstance(rec, dict):
            errors.append(f"assets[{i}] is not an object")
            continue
        aid = rec.get("asset_id")
        if not isinstance(aid, str) or not aid:
            errors.append(f"assets[{i}] missing asset_id")
            continue
        if aid in by_id:
            errors.append(f"duplicate asset_id {aid}")
        by_id[aid] = rec

    spec_by_id = {s["asset_id"]: s for s in ASSETS}
    if len(spec_by_id) < 14:
        errors.append("built-in ASSETS has fewer than 14 entries")
    new_count = sum(1 for s in ASSETS if s["origin"] == "download")
    if new_count < 8:
        errors.append(f"built-in ASSETS adds only {new_count} new models, need at least 8")
    if set(spec_by_id) != set(by_id):
        missing = sorted(set(spec_by_id) - set(by_id))
        extra = sorted(set(by_id) - set(spec_by_id))
        if missing:
            errors.append(f"manifest missing built-in assets: {missing}")
        if extra:
            errors.append(f"manifest has assets outside built-in list: {extra}")
    existing_ids = [s["asset_id"] for s in ASSETS if s["origin"] == "existing"]
    for aid in existing_ids:
        if aid not in by_id:
            errors.append(f"existing asset {aid} missing from manifest")
        src = os.path.join(EXISTING_DIR, aid + ".glb")
        if os.path.isfile(src) and aid in by_id:
            src_hash = sha256_file(src)
            if by_id[aid].get("sha256") != src_hash:
                errors.append(f"{aid}: manifest sha256 differs from existing asset {src}")

    coverage = {c: 0 for c in COVERAGE_CATEGORIES}
    texture_count = 0
    verified = 0
    for spec in ASSETS:
        aid = spec["asset_id"]
        rec = by_id.get(aid)
        if rec is None:
            continue
        for field in REQUIRED_FIELDS:
            if field not in rec:
                errors.append(f"{aid}: missing manifest field '{field}'")
        if rec.get("source_url") != SOURCE_URL.format(asset_id=aid):
            errors.append(f"{aid}: source_url mismatch")
        if rec.get("license") != LICENSE:
            errors.append(f"{aid}: license mismatch")
        if rec.get("format") != "glb":
            errors.append(f"{aid}: format must be 'glb'")
        if rec.get("name") != spec["name"]:
            errors.append(f"{aid}: name differs from built-in spec")
        if rec.get("category") != spec["category"]:
            errors.append(f"{aid}: category differs from built-in spec")
        if rec.get("preset") != spec["preset"]:
            errors.append(f"{aid}: preset differs from built-in spec")
        if rec.get("textures") is not bool(spec["textures"]):
            errors.append(f"{aid}: textures flag differs from built-in spec")
        if rec.get("coverage") != list(spec["coverage"]):
            errors.append(f"{aid}: coverage differs from built-in spec")
        if rec.get("path") != expected_rel_path(aid):
            errors.append(f"{aid}: path {rec.get('path')!r} != {expected_rel_path(aid)!r}")
        cat = rec.get("category")
        if cat not in COVERAGE_CATEGORIES:
            errors.append(f"{aid}: category {cat!r} not in {COVERAGE_CATEGORIES}")
        cov = rec.get("coverage")
        if not isinstance(cov, list) or cat not in cov:
            errors.append(f"{aid}: coverage must be a list containing category")
        else:
            for c in cov:
                if c not in coverage:
                    errors.append(f"{aid}: unknown coverage category {c!r}")
                else:
                    coverage[c] += 1
        if rec.get("textures") is True:
            texture_count += 1

        glb_path = os.path.join(out_dir, aid + ".glb")
        if not os.path.isfile(glb_path):
            errors.append(f"{aid}: missing local GLB {glb_path}")
            continue
        try:
            inspected = inspect_glb(glb_path, expect_textures=bool(spec["textures"]))
        except AssetError as exc:
            errors.append(str(exc))
            continue
        for key in ("sha256", "bytes", "triangles", "vertices", "meshes", "primitives", "images", "has_uv"):
            if rec.get(key) != inspected[key]:
                errors.append(f"{aid}: manifest {key} {rec.get(key)!r} != actual {inspected[key]!r}")
        expected_targets = targets_for(inspected["triangles"])
        if rec.get("targets") != expected_targets:
            errors.append(f"{aid}: targets {rec.get('targets')!r} != {expected_targets!r}")
        if not (2000 <= inspected["triangles"] <= 100000):
            errors.append(f"{aid}: triangles {inspected['triangles']} outside 2k-100k range")
        if rec.get("sha256") == inspected["sha256"]:
            verified += 1

    for c in COVERAGE_CATEGORIES:
        if coverage[c] < 2:
            errors.append(f"coverage category {c!r} has {coverage[c]} asset(s), need at least 2")
    if texture_count < 2:
        errors.append(f"only {texture_count} asset(s) have textures=true, need at least 2")

    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        print(f"polyhaven bench check FAILED: {len(errors)} error(s)", file=sys.stderr)
        return 1
    print(
        f"polyhaven bench check OK: {verified}/{len(ASSETS)} assets verified, "
        f"{new_count} new + {len(existing_ids)} existing, "
        f"textured={texture_count}, coverage=" + ", ".join(f"{c}={coverage[c]}" for c in COVERAGE_CATEGORIES)
    )
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="offline verify local GLBs against the tracked manifest")
    parser.add_argument("--out-dir", default=DEFAULT_OUT_DIR, help="local GLB output directory (default: build/polyhaven-bench)")
    parser.add_argument("--manifest", default=DEFAULT_MANIFEST, help="manifest path (default: tools/metrics/polyhaven_bench_manifest.json)")
    args = parser.parse_args(argv)
    if args.check:
        return cmd_check(os.path.abspath(args.out_dir), os.path.abspath(args.manifest))
    try:
        return cmd_fetch(os.path.abspath(args.out_dir), os.path.abspath(args.manifest))
    except (AssetError, OSError, ValueError, KeyError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        print("polyhaven bench fetch FAILED; existing manifest was left untouched", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
