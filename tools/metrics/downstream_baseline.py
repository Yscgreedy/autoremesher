#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""#261 real-asset downstream baseline generator and offline checker.

Pipeline (stdlib only; downstream tools use numpy internally):

    GLB asset -> GLB->OBJ reference (world-space triangles, lightweight stdlib reader)
              -> CLI remesh (fixed targets from the manifest, --threads 1, --intent default)
              -> downstream_subd (control OBJ vs reference OBJ, --non-quad-policy skip)
              -> downstream_uvbake (control OBJ, fixed --resolution 512)
              -> downstream_deform (deterministic synthetic bend 30 deg; static props only,
                 no skin is fabricated; an optional rigged fixture chain exercises real skin)
              -> downstream_report unified report rows (schema autoremesher.downstream.v1)

Tracked output is a compact baseline JSON + Markdown summary under tools/metrics/baselines/.
Large OBJ/GLB work products stay in the untracked workdir (default build/downstream-baseline).
No timestamps or elapsed times are stored in the tracked baseline so repeated runs on the
same CLI binary and assets compare byte-for-byte (except path spellings if --workdir differs).

Usage:
    python tools/metrics/downstream_baseline.py
    python tools/metrics/downstream_baseline.py --assets brass_vase_03,Camera_01
    python tools/metrics/downstream_baseline.py --only brass_vase_03 --category organic
    python tools/metrics/downstream_baseline.py --profile quick
    python tools/metrics/downstream_baseline.py --check
    python tools/metrics/downstream_baseline.py --check --recompute --assets brass_vase_03

Scheduling: work is parallelised at the tool level.  All CLI remesh jobs run first,
then every (case, tool) pair (subd / uvbake / deform) is submitted independently to the
same bounded pool (`--jobs` caps concurrent subprocesses).  Results are always reassembled
in manifest order, so output JSON is byte-stable regardless of --jobs or completion order.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import downstream_common as dc  # noqa: E402
import downstream_report as dr  # noqa: E402

BASELINE_SCHEMA = "autoremesher.downstream_baseline.v1"
CHECK_SCHEMA = "autoremesher.downstream_baseline_check.v1"
DEFAULT_MANIFEST = "tools/metrics/polyhaven_bench_manifest.json"
DEFAULT_OUT_JSON = "tools/metrics/baselines/polyhaven_real_baseline.json"
DEFAULT_OUT_MD = "tools/metrics/baselines/polyhaven_real_baseline.md"
DEFAULT_WORKDIR = "build/downstream-baseline"
DEFAULT_QUICK_WORKDIR = "build/downstream-baseline-quick"
QUICK_OUT_JSON_NAME = "baseline_quick.json"
QUICK_OUT_MD_NAME = "baseline_quick.md"
QUICK_SUBD_SAMPLES = 1024
SUBD_CACHE_DIRNAME = "subd-ref-cache"
SUBD_CACHE_DISPLAY = "<workdir>/" + SUBD_CACHE_DIRNAME
DEFAULT_BIN = "build/cli/dist/autoremesher.exe"
DEFAULT_RIGGED_FIXTURE = "audit/fixtures/skinned_multi_material.glb"
DEFAULT_TARGETS = (2000, 6000)

# Deterministic smoke subset for --profile quick: one or more small assets from every
# manifest category (hard-surface, multi-mesh, organic, open-shell), all of which carry
# the 2000-quad target tier (bronze_shark_statue / fern_02 also exercise 6000).
QUICK_ASSETS = (
    "brass_vase_03",           # hard-surface
    "Drill_01",                # hard-surface
    "bench_vice_01",           # multi-mesh
    "carved_wooden_elephant",  # organic
    "bronze_shark_statue",     # organic (2000 + 6000)
    "fern_02",                 # open-shell (2000 + 6000)
)
QUICK_CATEGORIES_NOTE = "hard-surface, multi-mesh, organic, open-shell"

# Keys that must never be persisted in the tracked baseline: timings belong to
# stdout/progress only so repeated runs serialize byte-identically.
TRACKED_TIMING_KEYS = frozenset({"runtime", "duration_s", "wall_s", "started_at",
                                 "finished_at", "timestamp"})


def _is_timing_key(key):
    return isinstance(key, str) and (key in TRACKED_TIMING_KEYS or key.startswith("elapsed"))


def _timing_field_paths(node, path=""):
    found = []
    if isinstance(node, dict):
        for key, value in node.items():
            child = "%s/%s" % (path, key)
            if _is_timing_key(key):
                found.append(child)
            else:
                found.extend(_timing_field_paths(value, child))
    elif isinstance(node, list):
        for index, value in enumerate(node):
            found.extend(_timing_field_paths(value, "%s/%d" % (path, index)))
    return found

GLTF_COMPONENT = {
    5120: ("b", 1), 5121: ("B", 1), 5122: ("h", 2),
    5123: ("H", 2), 5125: ("I", 4), 5126: ("f", 4),
}
GLTF_TYPE_COUNT = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT2": 4, "MAT3": 9, "MAT4": 16}


# --------------------------------------------------------------------------- paths / hashing

def display_path(path, root=ROOT):
    if path is None:
        return None
    p = str(path)
    if os.path.isabs(p):
        try:
            rel = os.path.relpath(p, root)
        except ValueError:
            return p.replace("\\", "/")
        if not rel.startswith(".."):
            p = rel
    return p.replace("\\", "/")


def resolve_path(path, root=ROOT):
    if path is None:
        return None
    return path if os.path.isabs(path) else os.path.join(root, path)


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_json(path):
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


def write_json(path, obj):
    dc.write_text(path, dc.json_text(obj))


def read_manifest(path):
    data = read_json(path)
    if not isinstance(data, dict) or data.get("schema") != 1 or not isinstance(data.get("assets"), list):
        raise ValueError("manifest %s is not schema 1 with an assets list" % path)
    by_id = {}
    for asset in data["assets"]:
        aid = asset.get("asset_id")
        if not aid or aid in by_id:
            raise ValueError("manifest %s has missing/duplicate asset_id: %r" % (path, aid))
        by_id[aid] = asset
    return data


# --------------------------------------------------------------------------- GLB -> OBJ reference

def _mat_identity():
    return [1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
            0.0, 0.0, 0.0, 1.0]


def _mat_mul(a, b):
    out = [0.0] * 16
    for row in range(4):
        for col in range(4):
            out[row * 4 + col] = sum(a[row * 4 + k] * b[k * 4 + col] for k in range(4))
    return out


def _node_local_matrix(node):
    if "matrix" in node:
        m = node["matrix"]
        if len(m) != 16:
            raise ValueError("glTF node matrix must have 16 values")
        # glTF stores column-major; convert to row-major
        return [float(m[col * 4 + row]) for row in range(4) for col in range(4)]
    tx, ty, tz = node.get("translation", [0.0, 0.0, 0.0])
    qx, qy, qz, qw = node.get("rotation", [0.0, 0.0, 0.0, 1.0])
    sx, sy, sz = node.get("scale", [1.0, 1.0, 1.0])
    n = math.sqrt(qx * qx + qy * qy + qz * qz + qw * qw)
    if n > 0.0:
        qx, qy, qz, qw = qx / n, qy / n, qz / n, qw / n
    r = [
        1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qz * qw), 2 * (qx * qz + qy * qw),
        2 * (qx * qy + qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qx * qw),
        2 * (qx * qz - qy * qw), 2 * (qy * qz + qx * qw), 1 - 2 * (qx * qx + qy * qy),
    ]
    return [
        r[0] * sx, r[1] * sy, r[2] * sz, float(tx),
        r[3] * sx, r[4] * sy, r[5] * sz, float(ty),
        r[6] * sx, r[7] * sy, r[8] * sz, float(tz),
        0.0, 0.0, 0.0, 1.0,
    ]


def _transform_point(m, x, y, z):
    return (
        m[0] * x + m[1] * y + m[2] * z + m[3],
        m[4] * x + m[5] * y + m[6] * z + m[7],
        m[8] * x + m[9] * y + m[10] * z + m[11],
    )


def read_glb_container(path):
    with open(path, "rb") as handle:
        data = handle.read()
    if len(data) < 12:
        raise ValueError("%s is too short to be a GLB" % path)
    magic, version, length = struct.unpack_from("<4sII", data, 0)
    if magic != b"glTF" or version != 2:
        raise ValueError("%s is not a glTF 2.0 GLB" % path)
    offset = 12
    doc = None
    binary = None
    while offset + 8 <= min(length, len(data)):
        chunk_len, chunk_type = struct.unpack_from("<I4s", data, offset)
        payload = data[offset + 8: offset + 8 + chunk_len]
        if chunk_type == b"JSON":
            doc = json.loads(payload.decode("utf-8"))
        elif chunk_type == b"BIN\x00":
            binary = payload
        offset += 8 + chunk_len
    if doc is None:
        raise ValueError("%s has no JSON chunk" % path)
    return doc, binary if binary is not None else b""


def _read_accessor(doc, binary, index):
    accessors = doc.get("accessors", [])
    if not isinstance(index, int) or index < 0 or index >= len(accessors):
        raise ValueError("invalid glTF accessor %r" % (index,))
    acc = accessors[index]
    if acc.get("sparse") is not None:
        raise ValueError("sparse glTF accessors are not supported by the lightweight reader")
    count = int(acc.get("count", 0))
    ncomp = GLTF_TYPE_COUNT.get(acc.get("type"))
    if ncomp is None:
        raise ValueError("unsupported glTF accessor type %r" % (acc.get("type"),))
    ctype = acc.get("componentType")
    if ctype not in GLTF_COMPONENT:
        raise ValueError("unsupported glTF componentType %r" % (ctype,))
    fmt, csize = GLTF_COMPONENT[ctype]
    if acc.get("bufferView") is None:
        return [[0.0] * ncomp for _ in range(count)]
    view = doc["bufferViews"][acc["bufferView"]]
    if view.get("buffer", 0) != 0:
        raise ValueError("only GLB buffer 0 is supported")
    base = int(view.get("byteOffset", 0)) + int(acc.get("byteOffset", 0))
    stride = int(view.get("byteStride", 0)) or csize * ncomp
    out = []
    for i in range(count):
        start = base + i * stride
        if start + csize * ncomp > len(binary):
            raise ValueError("glTF accessor %d reads past the BIN chunk" % index)
        vals = struct.unpack_from("<" + fmt * ncomp, binary, start)
        if acc.get("normalized") and ctype != 5126:
            if ctype in (5120, 5122):
                vals = tuple(max(v / (32767.0 if csize == 2 else 127.0), -1.0) for v in vals)
            else:
                vals = tuple(v / (65535.0 if csize == 2 else 255.0) for v in vals)
        out.append([float(v) if ncomp > 1 or ctype == 5126 else int(v) for v in vals])
    return out


def _primitive_triangles(mode, indices):
    if mode == 4:
        return [(indices[i], indices[i + 1], indices[i + 2]) for i in range(0, len(indices) - 2, 3)]
    if mode == 5:
        tris = []
        for i in range(len(indices) - 2):
            a, b, c = indices[i], indices[i + 1], indices[i + 2]
            tris.append((a, b, c) if i % 2 == 0 else (b, a, c))
        return tris
    if mode == 6:
        return [(indices[0], indices[i], indices[i + 1]) for i in range(1, len(indices) - 1)]
    return None


def glb_to_obj(glb_path, obj_path):
    """Convert a GLB to a world-space triangulated OBJ reference using only stdlib.

    Preserves POSITION and triangle connectivity (flattened across mesh primitives
    and node transforms). UVs/normals/materials are intentionally omitted: the OBJ
    is the geometric reference for downstream_subd, not a render asset.
    """
    doc, binary = read_glb_container(glb_path)
    nodes = doc.get("nodes", [])
    meshes = doc.get("meshes", [])
    scenes = doc.get("scenes", [])
    if scenes:
        scene_idx = doc.get("scene", 0)
        if scene_idx is None or scene_idx < 0 or scene_idx >= len(scenes):
            scene_idx = 0
        roots = list(scenes[scene_idx].get("nodes", []))
    else:
        children = set()
        for n in nodes:
            children.update(n.get("children", []))
        roots = [i for i in range(len(nodes)) if i not in children]
    vertices = []
    triangles = []
    warnings = []
    stats = {"file": display_path(glb_path), "mesh_nodes": 0, "primitives": 0,
             "skipped_primitives": 0, "nodes": len(nodes), "meshes": len(meshes)}
    visited = set()

    def visit(node_index, parent_matrix):
        if node_index in visited:
            warnings.append("node %d referenced more than once; skipped repeat" % node_index)
            return
        visited.add(node_index)
        node = nodes[node_index]
        world = _mat_mul(parent_matrix, _node_local_matrix(node))
        mesh_index = node.get("mesh")
        if isinstance(mesh_index, int) and 0 <= mesh_index < len(meshes):
            stats["mesh_nodes"] += 1
            for prim_index, prim in enumerate(meshes[mesh_index].get("primitives", [])):
                stats["primitives"] += 1
                attrs = prim.get("attributes", {})
                if "POSITION" not in attrs:
                    stats["skipped_primitives"] += 1
                    warnings.append("mesh %d primitive %d has no POSITION" % (mesh_index, prim_index))
                    continue
                pos = _read_accessor(doc, binary, attrs["POSITION"])
                if "indices" in prim:
                    raw_idx = _read_accessor(doc, binary, prim["indices"])
                    indices = [int(row[0]) for row in raw_idx]
                else:
                    indices = list(range(len(pos)))
                tris = _primitive_triangles(prim.get("mode", 4), indices)
                if tris is None:
                    stats["skipped_primitives"] += 1
                    warnings.append("mesh %d primitive %d has unsupported mode %r"
                                    % (mesh_index, prim_index, prim.get("mode")))
                    continue
                base = len(vertices)
                for row in pos:
                    if len(row) < 3:
                        raise ValueError("POSITION accessor must be VEC3")
                    vertices.append(_transform_point(world, row[0], row[1], row[2]))
                for a, b, c in tris:
                    if a < 0 or b < 0 or c < 0 or a >= len(pos) or b >= len(pos) or c >= len(pos):
                        raise ValueError("triangle index out of range in mesh %d primitive %d"
                                         % (mesh_index, prim_index))
                    triangles.append((base + a, base + b, base + c))
        for child in node.get("children", []):
            visit(child, world)

    for root_index in roots:
        if isinstance(root_index, int) and 0 <= root_index < len(nodes):
            visit(root_index, _mat_identity())
        else:
            warnings.append("scene references missing node %r" % (root_index,))
    if not vertices or not triangles:
        raise ValueError("GLB %s produced no triangles" % glb_path)
    lines = ["# downstream_baseline GLB->OBJ reference (world-space triangles, no UV)"]
    for x, y, z in vertices:
        lines.append("v %.9g %.9g %.9g" % (x, y, z))
    for a, b, c in triangles:
        lines.append("f %d %d %d" % (a + 1, b + 1, c + 1))
    dc.write_text(obj_path, "\n".join(lines) + "\n")
    stats.update({"vertices": len(vertices), "triangles": len(triangles),
                  "warnings": warnings})
    return stats


def read_obj_stats(path):
    stats = {"vertices": 0, "uv_vertices": 0, "normal_vertices": 0, "faces": 0,
             "quads": 0, "triangles": 0, "other_faces": 0, "bytes": os.path.getsize(path)}
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.startswith("v "):
                stats["vertices"] += 1
            elif line.startswith("vt "):
                stats["uv_vertices"] += 1
            elif line.startswith("vn "):
                stats["normal_vertices"] += 1
            elif line.startswith("f "):
                corners = len(line.split()) - 1
                stats["faces"] += 1
                if corners == 4:
                    stats["quads"] += 1
                elif corners == 3:
                    stats["triangles"] += 1
                else:
                    stats["other_faces"] += 1
    return stats


# --------------------------------------------------------------------------- subprocess helpers

def _python_env():
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    return env


def run_subprocess(argv, timeout, cwd=ROOT):
    started = time.time()
    try:
        proc = subprocess.run(argv, cwd=cwd, capture_output=True, text=True,
                              encoding="utf-8", errors="replace", env=_python_env(),
                              timeout=timeout)
        return {"returncode": proc.returncode, "stdout": proc.stdout or "",
                "stderr": proc.stderr or "", "elapsed_s": round(time.time() - started, 3),
                "timed_out": False}
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return {"returncode": None, "stdout": out, "stderr": err,
                "elapsed_s": round(time.time() - started, 3), "timed_out": True}
    except OSError as exc:
        return {"returncode": None, "stdout": "", "stderr": str(exc),
                "elapsed_s": round(time.time() - started, 3), "timed_out": False}


def read_cli_info(bin_path):
    resolved = resolve_path(bin_path)
    info = {
        "path": display_path(bin_path),
        "exists": bool(resolved and os.path.isfile(resolved)),
        "version": None,
        "version_line": None,
        "sha256": None,
    }
    if not info["exists"]:
        return info
    info["sha256"] = sha256_file(resolved)
    res = run_subprocess([resolved, "--version"], timeout=30)
    line = (res["stdout"] or res["stderr"]).strip().splitlines()
    if line:
        info["version_line"] = line[0].strip()
        parts = info["version_line"].split()
        info["version"] = parts[1] if len(parts) >= 2 and parts[0].lower() == "autoremesher" else parts[0]
    return info


def _tail(text, limit=600):
    text = (text or "").strip()
    return text[-limit:] if len(text) > limit else text


def run_remesh(cli_path, input_path, output_path, target_quads, threads, intent, timeout):
    argv = [str(resolve_path(cli_path)), "--input", str(input_path),
            "--output", str(output_path), "--target-quads", str(int(target_quads)),
            "--threads", str(threads), "--intent", str(intent), "--log-level", "quiet"]
    res = run_subprocess(argv, timeout=timeout)
    ok = res["returncode"] == 0 and os.path.isfile(output_path)
    out_stat = read_obj_stats(output_path) if ok else None
    return {
        "ok": bool(ok),
        "returncode": res["returncode"],
        "timed_out": res["timed_out"],
        "argv": [display_path(a) if os.path.sep in a or a.endswith(".obj") or a.endswith(".glb")
                 else a for a in argv[1:]],
        "elapsed_s": res["elapsed_s"],
        "output": out_stat,
        "error": None if ok else {"code": "cli_timeout" if res["timed_out"] else "cli_failed",
                                  "message": _tail(res["stderr"]) or _tail(res["stdout"]) or "CLI exited %r" % res["returncode"]},
    }


def run_tool(script, args, json_path, timeout, label):
    script_path = os.path.join(HERE, script)
    argv = [sys.executable, script_path] + [str(a) for a in args] + ["--json", str(json_path)]
    res = run_subprocess(argv, timeout=timeout)
    payload = None
    load_error = None
    if os.path.isfile(json_path):
        try:
            payload = read_json(json_path)
        except (OSError, ValueError) as exc:
            load_error = str(exc)
    if payload is None:
        return {
            "ok": False, "tool": None, "version": None, "schema": None,
            "error": {"code": "no_envelope", "message": load_error or _tail(res["stderr"]) or _tail(res["stdout"]) or "tool produced no JSON"},
            "contract_issues": [], "warnings": [], "rows": [],
            "elapsed_s": res["elapsed_s"], "returncode": res["returncode"],
            "argv": [script] + [display_path(a) if isinstance(a, str) and (a.endswith(".obj") or a.endswith(".json") or a.endswith(".skin")) else str(a) for a in args],
        }
    outcome = summarize_envelope(payload, label)
    outcome.update({"elapsed_s": res["elapsed_s"], "returncode": res["returncode"],
                    "argv": [script] + [display_path(a) if isinstance(a, str) and (a.endswith(".obj") or a.endswith(".json") or a.endswith(".skin")) else str(a) for a in args]})
    if res["returncode"] != 0 and outcome.get("ok"):
        outcome["ok"] = False
        outcome["error"] = {"code": "tool_nonzero_exit", "message": _tail(res["stderr"]) or _tail(res["stdout"])}
    if outcome.get("ok") is False and not outcome.get("error"):
        outcome["error"] = {"code": "tool_failed", "message": _tail(res["stderr"]) or _tail(res["stdout"]) or "tool failed"}
    return outcome


def _compact_rows(report_rows):
    rows = []
    for row in report_rows:
        value = row.get("value")
        if isinstance(value, bool) or isinstance(value, (dict, list)):
            value = None
        elif isinstance(value, float) and not math.isfinite(value):
            value = None
        rows.append({
            "metric": row.get("metric"),
            "value": value,
            "direction": row.get("direction"),
            "ideal": row.get("ideal"),
            "unit": row.get("unit"),
        })
    return rows


def summarize_envelope(payload, label):
    """Run one tool envelope through the unified contract + report layer."""
    issues = dc.validate_envelope(payload)
    tool = payload.get("tool") if isinstance(payload, dict) else None
    version = payload.get("version") if isinstance(payload, dict) else None
    schema = payload.get("schema") if isinstance(payload, dict) else None
    warnings = payload.get("warnings", []) if isinstance(payload, dict) else []
    if not isinstance(payload, dict) or payload.get("ok") is not True:
        err = payload.get("error") if isinstance(payload, dict) else None
        if not isinstance(err, dict):
            err = {"code": "invalid_envelope", "message": "; ".join(issues) or "payload is not ok"}
        return {"ok": False, "tool": tool, "version": version, "schema": schema,
                "error": err, "contract_issues": issues, "warnings": warnings if isinstance(warnings, list) else [],
                "rows": []}
    report = dr.build_report([{"label": label, "report": payload}])
    result = report["results"][0]
    ok = bool(result["ok"]) and not issues
    return {
        "ok": ok,
        "tool": tool,
        "version": version,
        "schema": schema,
        "contract_issues": issues,
        "warnings": warnings if isinstance(warnings, list) else [],
        "rows": _compact_rows(result["rows"]) if ok else [],
        "error": None if ok else {"code": "contract_issue", "message": "; ".join(issues)},
    }


def collect_tool_meta(payload, store):
    if not isinstance(payload, dict) or not payload.get("ok"):
        return
    tool = payload.get("tool")
    if not tool or tool in store:
        return
    store[tool] = {
        "tool": tool,
        "version": payload.get("version"),
        "schema": payload.get("schema"),
        "script": "tools/metrics/" + os.path.basename(dc.script_for_tool(tool)),
        "definitions": payload.get("definitions", {}),
        "directions": payload.get("directions", {}),
        "limitations": payload.get("limitations", []),
    }


# --------------------------------------------------------------------------- baseline build

def _unique(seq):
    out = []
    for item in seq:
        if item not in out:
            out.append(item)
    return out


def _parse_csv(value):
    if not value:
        return []
    if isinstance(value, (list, tuple)):
        items = value
    else:
        items = str(value).split(",")
    out = []
    for item in items:
        for part in str(item).split(","):
            part = part.strip()
            if part and part not in out:
                out.append(part)
    return out


def run_rigged_section(cli_path, workdir, fixture_path, target_quads, timeout):
    fixture = resolve_path(fixture_path)
    runner = {"tool": "rigged_fixture", "version": 1, "script": "tools/metrics/rigged_fixture.py"}
    if not fixture or not os.path.isfile(fixture):
        return {"status": "skipped", "reason": "rigged fixture absent: %s" % display_path(fixture_path),
                "runner": runner, "poses": []}
    script = os.path.join(HERE, "rigged_fixture.py")
    if not os.path.isfile(script):
        return {"status": "skipped", "reason": "rigged_fixture.py absent", "runner": runner, "poses": []}
    out_dir = os.path.join(workdir, "rigged")
    if os.path.isdir(out_dir):
        shutil.rmtree(out_dir, ignore_errors=True)
    os.makedirs(out_dir, exist_ok=True)
    json_path = os.path.join(out_dir, "rigged_fixture.json")
    argv = [sys.executable, script, "--input", fixture, "--bin", str(resolve_path(cli_path)),
            "--workdir", out_dir, "--target-quads", str(target_quads), "--intent", "rigged-deform",
            "--threads", "1", "--modes", "twist,bend,joint", "--angles", "30",
            "--json", json_path, "--quiet"]
    res = run_subprocess(argv, timeout=timeout)
    if not os.path.isfile(json_path):
        return {"status": "failed", "reason": "rigged_fixture produced no JSON (rc=%r): %s"
                % (res["returncode"], _tail(res["stderr"]) or _tail(res["stdout"])),
                "runner": runner, "elapsed_s": res["elapsed_s"], "poses": []}
    try:
        data = read_json(json_path)
    except (OSError, ValueError) as exc:
        return {"status": "failed", "reason": "rigged_fixture JSON unreadable: %s" % exc,
                "runner": runner, "poses": []}
    poses = []
    for pose in data.get("poses", []):
        env = pose.get("report")
        summary = summarize_envelope(env, "rigged:%s" % pose.get("mode"))
        poses.append({
            "mode": pose.get("mode"),
            "angle_deg": pose.get("angle_deg"),
            "ok": bool(env.get("ok")) if isinstance(env, dict) else False,
            "rows": summary.get("rows", []),
            "warnings": summary.get("warnings", []),
            "error": summary.get("error"),
        })
    fixture_meta = data.get("fixture", {})
    remesh = data.get("remesh", {})
    if isinstance(fixture_meta.get("input"), str):
        fixture_meta["input"] = display_path(fixture_meta["input"])
    return {
        "status": "ok" if res["returncode"] == 0 and all(p["ok"] for p in poses) else "partial",
        "runner": runner,
        "fixture": {k: fixture_meta.get(k) for k in ("input", "sha256", "bytes", "lookup") if k in fixture_meta},
        "remesh": {k: remesh.get(k) for k in ("cli_version", "cli_args", "intent", "target_quads", "threads", "obj", "skin") if k in remesh},
        "poses": poses,
        "reason": None if res["returncode"] == 0 else _tail(res["stderr"]) or _tail(res["stdout"]),
        "elapsed_s": res["elapsed_s"],
    }


def build_baseline(manifest_path, bin_path=DEFAULT_BIN, workdir=DEFAULT_WORKDIR,
                   assets_filter=None, targets_filter=None, threads=1, intent="default",
                   subd_max_level=2, subd_non_quad_policy="skip", uvbake_resolution=512,
                   deform_mode="bend", deform_angle_deg=30, timeout=300,
                   include_rigged=True, rigged_fixture=DEFAULT_RIGGED_FIXTURE,
                   rigged_target_quads=200, log=None, jobs=1,
                   profile="full", only_filter=None, category_filter=None,
                   subd_samples=None):
    started = time.time()
    profile_name = str(profile or "full").lower()
    if profile_name not in ("full", "quick"):
        raise ValueError("unknown profile %r (expected full or quick)" % (profile,))
    manifest_abs = resolve_path(manifest_path)
    manifest = read_manifest(manifest_abs)
    manifest_sha = sha256_file(manifest_abs)
    cli_info = read_cli_info(bin_path)
    workdir_abs = resolve_path(workdir)
    os.makedirs(workdir_abs, exist_ok=True)

    wanted_assets = _parse_csv(assets_filter)
    wanted_only = _parse_csv(only_filter)
    wanted_categories = _parse_csv(category_filter)
    try:
        wanted_targets = [int(t) for t in _parse_csv(targets_filter)] if targets_filter else None
    except (TypeError, ValueError):
        raise ValueError("invalid --targets value: %r (expected comma-separated integers)" % (targets_filter,))
    if wanted_targets is not None:
        if not wanted_targets or any(t <= 0 for t in wanted_targets):
            raise ValueError("invalid --targets value: %r (expected positive integers)" % (targets_filter,))
    manifest_ids = {a["asset_id"] for a in manifest["assets"]}
    unknown_only = [a for a in wanted_only if a not in manifest_ids]
    if unknown_only:
        raise ValueError("unknown asset id(s) in --only: %s" % ", ".join(unknown_only))
    manifest_categories = sorted({str(a.get("category")) for a in manifest["assets"] if a.get("category")})
    unknown_categories = [c for c in wanted_categories if c not in manifest_categories]
    if unknown_categories:
        raise ValueError("unknown category value(s) in --category: %s (manifest categories: %s)"
                         % (", ".join(unknown_categories), ", ".join(manifest_categories)))

    effective_subd_samples = None
    if subd_samples is not None:
        try:
            effective_subd_samples = int(subd_samples)
        except (TypeError, ValueError):
            raise ValueError("invalid --subd-samples value: %r" % (subd_samples,))
        if effective_subd_samples < 1:
            raise ValueError("invalid --subd-samples value: %r (expected >= 1)" % (subd_samples,))
    elif profile_name == "quick":
        effective_subd_samples = QUICK_SUBD_SAMPLES

    quick_ids = set(QUICK_ASSETS)
    selected_assets = []
    for asset in manifest["assets"]:
        aid = asset["asset_id"]
        if profile_name == "quick" and aid not in quick_ids:
            continue
        if wanted_only and aid not in wanted_only:
            continue
        if wanted_assets and aid not in wanted_assets:
            continue
        if wanted_categories and asset.get("category") not in wanted_categories:
            continue
        targets = [int(t) for t in asset.get("targets", [])]
        if wanted_targets is not None:
            targets = [t for t in targets if t in wanted_targets]
        if not targets and wanted_targets is not None:
            continue
        selected_assets.append((asset, targets))
    selected_ids = {x[0]["asset_id"] for x in selected_assets}
    if wanted_assets:
        missing = [a for a in wanted_assets if a not in selected_ids]
        if missing:
            raise ValueError("requested asset(s) not in manifest or without selected targets: %s" % ", ".join(missing))
    if wanted_only:
        missing = [a for a in wanted_only if a not in selected_ids]
        if missing:
            raise ValueError("requested --only asset(s) not selected (profile/filter/target mismatch): %s"
                             % ", ".join(missing))
    if not selected_assets:
        raise ValueError("selection matched no assets/cases (profile=%s, only=%s, category=%s, targets=%s)"
                         % (profile_name, wanted_only or None, wanted_categories or None, wanted_targets))
    filters_active = bool(wanted_assets or wanted_only or wanted_categories or wanted_targets is not None)
    filter_record = None
    if filters_active:
        filter_record = {
            "assets": list(wanted_assets),
            "only": list(wanted_only),
            "category": list(wanted_categories),
            "targets": list(wanted_targets) if wanted_targets is not None else None,
            "profile": profile_name,
            "selected_assets": [x[0]["asset_id"] for x in selected_assets],
            "selected_cases": ["%s@%d" % (x[0]["asset_id"], t) for x in selected_assets for t in x[1]],
        }

    assets_meta = []
    skipped = []
    tasks = []
    warnings = []
    timing = {"cli_calls": [], "subd": 0.0, "uvbake": 0.0, "deform": 0.0}
    log_lock = threading.Lock()

    def log_msg(msg):
        if log:
            with log_lock:
                log(msg)

    for asset, targets in selected_assets:
        aid = asset["asset_id"]
        asset_path = resolve_path(asset.get("path"))
        assets_meta.append({
            "asset_id": aid,
            "name": asset.get("name"),
            "category": asset.get("category"),
            "origin": asset.get("origin"),
            "path": display_path(asset.get("path")),
            "sha256": asset.get("sha256"),
            "bytes": asset.get("bytes"),
            "vertices": asset.get("vertices"),
            "triangles": asset.get("triangles"),
            "meshes": asset.get("meshes"),
            "has_uv": asset.get("has_uv"),
            "targets": [int(t) for t in asset.get("targets", [])],
            "preset": asset.get("preset"),
            "license": asset.get("license"),
            "source_url": asset.get("source_url"),
        })
        if not os.path.isfile(asset_path):
            for target in targets:
                skipped.append({"asset_id": aid, "target_quads": target, "stage": "asset",
                                "reason": "asset file absent: %s" % display_path(asset.get("path"))})
            continue
        actual_sha = sha256_file(asset_path)
        if asset.get("sha256") and actual_sha != asset["sha256"]:
            for target in targets:
                skipped.append({"asset_id": aid, "target_quads": target, "stage": "asset",
                                "reason": "sha256 mismatch: manifest %s actual %s" % (asset["sha256"], actual_sha)})
            continue
        asset_dir = os.path.join(workdir_abs, aid)
        os.makedirs(asset_dir, exist_ok=True)
        # Reference OBJ (world-space triangles). GLB -> OBJ; OBJ taken as-is.
        ref_obj = os.path.join(asset_dir, "reference.obj")
        try:
            if asset_path.lower().endswith(".glb"):
                ref_stats = glb_to_obj(asset_path, ref_obj)
                reference = {"format": "obj", "converter": "glb_to_obj_stdlib_v1",
                             "vertices": ref_stats["vertices"], "triangles": ref_stats["triangles"],
                             "mesh_nodes": ref_stats["mesh_nodes"], "primitives": ref_stats["primitives"]}
                if ref_stats.get("warnings"):
                    warnings.extend("%s reference: %s" % (aid, w) for w in ref_stats["warnings"])
            else:
                ref_stats = read_obj_stats(asset_path)
                ref_obj = asset_path
                reference = {"format": "obj", "converter": "native_obj",
                             "vertices": ref_stats["vertices"], "triangles": ref_stats["triangles"]}
        except (ValueError, OSError, struct.error) as exc:
            for target in targets:
                skipped.append({"asset_id": aid, "target_quads": target, "stage": "reference",
                                "reason": "reference conversion failed: %s" % exc})
            continue
        for target in targets:
            case_dir = os.path.join(asset_dir, str(target))
            os.makedirs(case_dir, exist_ok=True)
            tasks.append({
                "label": "%s@%d" % (aid, target),
                "asset_id": aid,
                "target_quads": target,
                "asset_sha256": actual_sha,
                "asset_path": asset_path,
                "ref_obj": ref_obj,
                "reference": reference,
                "case_dir": case_dir,
                "out_obj": os.path.join(case_dir, "remesh.obj"),
            })

    def run_remesh_task(task):
        log_msg("running %s (cli)" % task["label"])
        return run_remesh(bin_path, task["asset_path"], task["out_obj"],
                          task["target_quads"], threads, intent, timeout)

    def run_tool_task(task, tool_key):
        label = task["label"]
        case_dir = task["case_dir"]
        out_obj = task["out_obj"]
        ref_obj = task["ref_obj"]
        log_msg("running %s:%s" % (label, tool_key))
        if tool_key == "subd":
            # subd: control output vs reference OBJ
            subd_args = [out_obj, "--reference", ref_obj,
                         "--max-level", str(subd_max_level),
                         "--non-quad-policy", subd_non_quad_policy]
            if effective_subd_samples is not None:
                subd_args += ["--samples", str(effective_subd_samples)]
            subd_args += ["--reference-cache-dir", subd_cache_dir]
            # Same asset (2000 / 6000) shares the reference cache.  Serialise subd per
            # asset so the first target builds the cache and later targets hit it;
            # subd for different assets and all uvbake/deform tasks stay parallel.
            with subd_locks[task["asset_id"]]:
                result = run_tool("downstream_subd.py", subd_args,
                                  os.path.join(case_dir, "subd.json"), timeout, label + ":subd")
            if isinstance(result.get("argv"), list):
                result["argv"] = [SUBD_CACHE_DISPLAY if str(arg) == subd_cache_dir else arg
                                  for arg in result["argv"]]
            return result
        if tool_key == "uvbake":
            # uvbake: control output OBJ with vt
            return run_tool("downstream_uvbake.py",
                            [out_obj, "--resolution", str(uvbake_resolution)],
                            os.path.join(case_dir, "uvbake.json"), timeout, label + ":uvbake")
        # deform: deterministic synthetic bend (static prop, no skin)
        deform = run_tool("downstream_deform.py",
                          ["--obj", out_obj, "--mode", deform_mode,
                           "--angle-deg", str(deform_angle_deg)],
                          os.path.join(case_dir, "deform_bend.json"), timeout, label + ":deform_bend")
        deform["scope"] = "synthetic-static-bend-no-skin"
        deform["limitation"] = ("static asset has no skin; synthetic bend weights test downstream "
                                "deformation response only and are not rigged-binding evidence")
        return deform

    jobs_int = int(jobs)
    if jobs_int < 1:
        raise ValueError("invalid --jobs value: %r (expected >= 1)" % (jobs,))
    # Reference mesh/index cache shared by all targets of the same asset; lives in the
    # untracked workdir and is recorded in metadata only as a placeholder.
    subd_cache_dir = os.path.join(workdir_abs, SUBD_CACHE_DIRNAME)
    subd_locks = {task["asset_id"]: threading.Lock() for task in tasks}
    # Phase 1: every CLI remesh job in parallel (bounded by --jobs).
    if tasks:
        if jobs_int > 1:
            with ThreadPoolExecutor(max_workers=jobs_int) as executor:
                remesh_results = list(executor.map(run_remesh_task, tasks))
        else:
            remesh_results = [run_remesh_task(task) for task in tasks]
    else:
        remesh_results = []
    # Phase 2: every (case, tool) subtask is independent and submitted to the same pool.
    tool_keys = ("subd", "uvbake", "deform_bend")
    tool_jobs = [(idx, key) for idx, remesh in enumerate(remesh_results) if remesh["ok"]
                 for key in tool_keys]
    tool_results = {}
    if tool_jobs:
        if jobs_int > 1:
            with ThreadPoolExecutor(max_workers=jobs_int) as executor:
                tool_outcomes = list(executor.map(lambda job: run_tool_task(tasks[job[0]], job[1]), tool_jobs))
        else:
            tool_outcomes = [run_tool_task(tasks[job[0]], job[1]) for job in tool_jobs]
        tool_results = {job: outcome for job, outcome in zip(tool_jobs, tool_outcomes)}

    # Reassemble strictly in task / tool declaration order so JSON bytes do not depend on
    # completion order or --jobs.
    cases = []
    tool_meta = {}
    for idx, task in enumerate(tasks):
        label = task["label"]
        aid = task["asset_id"]
        target = task["target_quads"]
        case_dir = task["case_dir"]
        out_obj = task["out_obj"]
        remesh = remesh_results[idx]
        timing_local = {"cli": remesh.get("elapsed_s") or 0.0,
                        "subd": 0.0, "uvbake": 0.0, "deform": 0.0}
        if not remesh["ok"]:
            skipped.append({"asset_id": aid, "target_quads": target, "stage": "remesh",
                            "reason": (remesh.get("error") or {}).get("message", "CLI failed")})
            case_record = {
                "label": label, "asset_id": aid, "asset_sha256": task["asset_sha256"],
                "target_quads": target, "status": "failed", "reference": task["reference"],
                "remesh": {k: remesh.get(k) for k in ("ok", "returncode", "timed_out", "error")},
                "runs": {},
            }
            cases.append(case_record)
            timing["cli_calls"].append((label, timing_local["cli"]))
            continue
        remesh_record = {"ok": True, "argv": remesh["argv"], "output": remesh["output"]}
        runs = {}
        meta_payloads = []
        json_paths = {
            "subd": os.path.join(case_dir, "subd.json"),
            "uvbake": os.path.join(case_dir, "uvbake.json"),
            "deform_bend": os.path.join(case_dir, "deform_bend.json"),
        }
        for key in tool_keys:
            run = tool_results[(idx, key)]
            runs[key] = run
            timing_local["deform" if key == "deform_bend" else key] = run.get("elapsed_s") or 0.0
            if run.get("ok") and os.path.isfile(json_paths[key]):
                try:
                    meta_payloads.append(read_json(json_paths[key]))
                except (OSError, ValueError):
                    pass
            if not run.get("ok"):
                skipped.append({"asset_id": aid, "target_quads": target, "stage": key,
                                "reason": (run.get("error") or {}).get("message", "tool failed")})
        for payload in meta_payloads:
            collect_tool_meta(payload, tool_meta)
        ok_runs = sum(1 for key in tool_keys if runs[key].get("ok"))
        case_record = {
            "label": label,
            "asset_id": aid,
            "asset_sha256": task["asset_sha256"],
            "target_quads": target,
            "status": "ok" if ok_runs == 3 else ("partial" if ok_runs else "failed"),
            "reference": task["reference"],
            "remesh": remesh_record,
            "runs": runs,
        }
        cases.append(case_record)
        timing["cli_calls"].append((label, timing_local["cli"]))
        for k in ("subd", "uvbake", "deform"):
            timing[k] += timing_local.get(k, 0.0)

    timing["wall"] = round(time.time() - started, 3)

    rigged = {"status": "skipped", "reason": "disabled", "runner": {"tool": "rigged_fixture", "version": 1,
                                                                     "script": "tools/metrics/rigged_fixture.py"},
              "poses": []}
    if include_rigged:
        if not cli_info["exists"]:
            rigged["reason"] = "CLI binary absent: %s" % display_path(bin_path)
        else:
            rigged = run_rigged_section(bin_path, workdir_abs, rigged_fixture, rigged_target_quads, timeout)
            for pose in rigged.get("poses", []):
                if pose.get("mode") == "bend":
                    pass
            timing["rigged"] = rigged.get("elapsed_s", 0.0)

    timing["wall"] = round(time.time() - started, 3)

    ok_case_count = sum(1 for c in cases if c["status"] == "ok")
    total_runs = sum(len(c.get("runs", {})) for c in cases)
    ok_runs = sum(1 for c in cases for run in c.get("runs", {}).values() if run.get("ok"))
    tool_versions = {}
    if cli_info.get("version") is not None:
        tool_versions["cli"] = cli_info["version"]
    for tool, meta in sorted(tool_meta.items()):
        tool_versions[tool] = meta.get("version")

    params = {
        "threads": int(threads),
        "intent": str(intent),
        "cli_args": ["--threads", str(threads), "--intent", str(intent)],
        "targets": "manifest targets per asset (default 2000 and/or 6000; truncated for small assets)",
        "subd": {"max_level": int(subd_max_level), "non_quad_policy": str(subd_non_quad_policy),
                 "reference": "world-space triangulated OBJ converted from the source GLB",
                 "non_quad_policy_note": "skip: non-quad control faces are skipped by the Catmull-Clark control; CLI output is expected all-quad"},
        "uvbake": {"resolution": int(uvbake_resolution), "input": "CLI remeshed OBJ (with vt)"},
        "deform": {"mode": str(deform_mode), "angle_deg": float(deform_angle_deg),
                   "skin": None, "scope": "synthetic-static-bend-no-skin",
                   "applicability": "static assets: synthetic bend only; rigged binding is covered only by the separate rigged fixture chain"},
        "rigged": {"fixture": display_path(rigged_fixture), "target_quads": int(rigged_target_quads),
                   "intent": "rigged-deform", "threads": 1, "modes": ["twist", "bend", "joint"],
                   "angles": [30.0]},
    }
    if profile_name == "quick":
        params["profile"] = "quick"
        params["subd"]["samples"] = int(effective_subd_samples)

    filter_flags = []
    if wanted_assets:
        filter_flags += ["--assets", ",".join(wanted_assets)]
    if wanted_only:
        filter_flags += ["--only", ",".join(wanted_only)]
    if wanted_categories:
        filter_flags += ["--category", ",".join(wanted_categories)]
    if wanted_targets is not None:
        filter_flags += ["--targets", ",".join(str(t) for t in wanted_targets)]
    if profile_name == "quick":
        command = ("python tools/metrics/downstream_baseline.py --profile quick --manifest %s --workdir %s"
                   % (display_path(manifest_path), display_path(workdir)))
        check_command = ("python tools/metrics/downstream_baseline.py --check --baseline %s"
                         % display_path(os.path.join(workdir, QUICK_OUT_JSON_NAME)))
    else:
        command = ("python tools/metrics/downstream_baseline.py --manifest %s --out-json %s --out-md %s"
                   % (display_path(manifest_path), display_path(DEFAULT_OUT_JSON), display_path(DEFAULT_OUT_MD)))
        check_command = "python tools/metrics/downstream_baseline.py --check --baseline %s" % display_path(DEFAULT_OUT_JSON)
    if filter_flags:
        command += " " + " ".join(filter_flags)
    subd_invocation = ("python tools/metrics/downstream_subd.py <remesh.obj> --reference <reference.obj> "
                       "--max-level %d --non-quad-policy %s%s --reference-cache-dir %s --json <subd.json>"
                       % (int(subd_max_level), subd_non_quad_policy,
                          (" --samples %d" % effective_subd_samples) if effective_subd_samples is not None else "",
                          SUBD_CACHE_DISPLAY))
    reproduce = {
        "command": command,
        "check_command": check_command,
        "recommended_recompute_command": "python tools/metrics/downstream_baseline.py --check --recompute --assets <small-asset-id>",
        "workdir": display_path(workdir),
        "workdir_policy": "large reference/remesh OBJ and tool JSON live under the untracked workdir; tracked baseline stores compact rows only",
        "tool_invocation": {
            "cli": "autoremesher --input <asset> --output <workdir>/<asset>/<target>/remesh.obj --target-quads <target> --threads 1 --intent default --log-level quiet",
            "subd": subd_invocation,
            "uvbake": "python tools/metrics/downstream_uvbake.py <remesh.obj> --resolution 512 --json <uvbake.json>",
            "deform": "python tools/metrics/downstream_deform.py --obj <remesh.obj> --mode bend --angle-deg 30 --json <deform_bend.json>",
            "report": "tools/metrics/downstream_report.py build_report over each validated autoremesher.downstream.v1 envelope",
        },
        "determinism": "fixed --threads 1 and --intent default; no timestamps/elapsed times stored; rows keep declaration order",
    }
    global_limitations = [
        "Reference OBJ is a world-space triangulated extraction of the source GLB (POSITION + indices + node transforms); UVs, normals and materials are omitted, so subd deviation is a geometric reference comparison.",
        "subd is invoked with --non-quad-policy skip; if the CLI emits any non-quad face it is skipped in the subd control rather than failing the baseline (warning recorded on the run).",
        "Static props have no skin: deform_bend uses deterministic synthetic weights and is not evidence of rigged binding quality; rigged evidence comes only from the separate rigged fixture chain.",
        "uvbake is a fixed-resolution bake/diagnostic proxy, not a high-poly texture bake.",
        "Metrics are downstream diagnostics with declared directions; no QF target or pass/fail gate is applied and no QF value is used as a goal.",
        "Exit status of the baseline generator is 0 when the baseline document is written; failed cases/tools are recorded in status/failed/skipped (use --strict to fail the process).",
    ]
    if profile_name == "quick":
        global_limitations.append(
            "Quick profile (%s) is a deterministic smoke subset (%d curated assets, every manifest category, "
            "subd --samples %d); it is not a full baseline pass condition and its default outputs stay "
            "outside the tracked full baseline files." % (profile_name, len(QUICK_ASSETS), effective_subd_samples))
    doc = {
        "schema": BASELINE_SCHEMA,
        "generated_by": "tools/metrics/downstream_baseline.py",
        "manifest": {
            "path": display_path(manifest_path),
            "sha256": manifest_sha,
            "asset_count": manifest.get("asset_count"),
            "license": manifest.get("license"),
            "source_generated_by": manifest.get("generated_by"),
        },
        "cli": cli_info,
        "parameters": params,
        "tools": {
            "available": dict(tool_meta),
            "versions": tool_versions,
        },
        "definitions": {
            "directions_scope": "every run row carries direction/ideal/unit copied from the tool envelope directions metadata; full metric definitions and limitations are under tools.available.<tool>",
        },
        "limitations": global_limitations,
        "reproduce": reproduce,
        "summary": {
            "assets_selected": len(assets_meta),
            "assets_with_cases": len({c["asset_id"] for c in cases}),
            "cases": len(cases),
            "cases_ok": ok_case_count,
            "cases_failed_or_partial": len(cases) - ok_case_count,
            "runs": total_runs,
            "runs_ok": ok_runs,
            "skipped": len(skipped),
            "rigged_status": rigged.get("status"),
        },
        "assets": assets_meta,
        "cases": cases,
        "skipped": skipped,
        "rigged": {k: rigged.get(k) for k in ("status", "runner", "fixture", "remesh", "poses", "reason") if k in rigged},
        "warnings": warnings,
        "runtime": {"seconds": round(time.time() - started, 3),
                    "stages_seconds": {k: round(v, 3) for k, v in timing.items()
                                       if isinstance(v, (int, float))}},
    }
    if profile_name == "quick":
        doc["profile"] = "quick"
    if filter_record is not None:
        doc["filter"] = filter_record
    _strip_runtime(doc)
    log_msg("done: %d cases (%d ok), %d skipped, %.1fs"
            % (len(cases), ok_case_count, len(skipped), time.time() - started))
    return doc, timing


def _strip_runtime(doc):
    # Tracked baseline must be deterministic: timing belongs to stdout/progress only.
    # Remove runtime/elapsed fields recursively (cases[].runs.*.elapsed_s, rigged, etc.),
    # never metric rows or ordering/hash fields.
    def scrub(node):
        if isinstance(node, dict):
            for key in list(node.keys()):
                if _is_timing_key(key):
                    node.pop(key, None)
                else:
                    scrub(node[key])
        elif isinstance(node, list):
            for item in node:
                scrub(item)
    scrub(doc)
    return doc


# --------------------------------------------------------------------------- determinism helper for tests

def serialize_baseline(doc):
    clean = copy.deepcopy(doc)
    _strip_runtime(clean)
    return dc.json_text(clean)


# --------------------------------------------------------------------------- Markdown summary

KEY_METRICS = {
    "subd": [
        "limit.deviation.rms_norm",
        "limit.deviation.p95_norm",
        "limit.normal.deviation.rms_deg",
        "limit.crease.offset.rms_norm",
        "limit.volume.rel_drift",
        "cli_alignment.rms_pct_diag",
    ],
    "uvbake": [
        "stretch.conformal_distortion.p95",
        "stretch.edge_length_ratio_rel.std",
        "texel_density.distribution.cv",
        "seams.seams_per_1k_faces",
        "bake_proxy.atlas_coverage",
        "bake_proxy.normal.angle_deg.p95",
    ],
    "deform_bend": [
        "area.ratio",
        "edge_stretch.p95",
        "edge_stretch.max_abs_dev",
        "quad_distortion.distortion_p95_deg",
        "joint_collapse.collapse",
        "volume.ratio",
    ],
}


def _fmt_num(value):
    if value is None:
        return "-"
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        if not math.isfinite(value):
            return "-"
        return "%.6g" % value
    return str(value)


def _md_cell(text):
    return str(text).replace("|", "\\|").replace("\n", " ")


def _row_map(rows):
    return {row.get("metric"): row for row in rows or []}


def render_markdown(doc):
    s = doc.get("summary", {})
    cli = doc.get("cli", {})
    params = doc.get("parameters", {})
    tools = doc.get("tools", {})
    lines = [
        "# #261 Downstream Real-Asset Baseline",
        "",
        "Generated by `tools/metrics/downstream_baseline.py` from the tracked Poly Haven CC0 manifest.",
        "Tracked JSON is compact and deterministic (no timestamps/elapsed); large OBJ/GLB stay in the untracked workdir.",
        "",
        "## Provenance and fixed parameters",
        "",
        "| Field | Value |",
        "|---|---|",
        "| baseline schema | `%s` |" % doc.get("schema"),
        "| manifest | `%s` (sha256 `%s`) |" % (
            doc.get("manifest", {}).get("path"), doc.get("manifest", {}).get("sha256")),
        "| CLI path | `%s` |" % cli.get("path"),
        "| CLI version | `%s` |" % cli.get("version_line"),
        "| CLI sha256 | `%s` |" % cli.get("sha256"),
        "| fixed parameters | threads=%s, intent=%s, subd max-level=%s non-quad-policy=%s, uvbake resolution=%s, deform bend=%s deg (no skin) |" % (
            params.get("threads"), params.get("intent"),
            params.get("subd", {}).get("max_level"), params.get("subd", {}).get("non_quad_policy"),
            params.get("uvbake", {}).get("resolution"), params.get("deform", {}).get("angle_deg")),
        "| tool versions | %s |" % _md_cell(", ".join("%s=%s" % (k, v) for k, v in sorted(tools.get("versions", {}).items()))),
        "| cases | %d (ok=%d, failed/partial=%d), runs ok=%d/%d, skipped=%d |" % (
            s.get("cases", 0), s.get("cases_ok", 0), s.get("cases_failed_or_partial", 0),
            s.get("runs_ok", 0), s.get("runs", 0), s.get("skipped", 0)),
        "| rigged fixture chain | %s |" % s.get("rigged_status"),
        "",
    ]
    if doc.get("profile") or doc.get("filter"):
        lines += ["## Profile and selection", ""]
        if doc.get("profile"):
            lines.append("- profile: `%s`" % _md_cell(doc.get("profile")))
        if doc.get("profile") == "quick":
            lines.append("- quick smoke only: curated subset with reduced subd sampling; it is not a full baseline pass condition")
        flt = doc.get("filter") or {}
        if flt:
            lines.append("- filter: only=`%s`, category=`%s`, targets=`%s`, assets=`%s`" % (
                _md_cell(",".join(flt.get("only") or [])),
                _md_cell(",".join(flt.get("category") or [])),
                _md_cell(",".join(str(t) for t in flt.get("targets") or []) if flt.get("targets") is not None else ""),
                _md_cell(",".join(flt.get("assets") or []))))
            lines.append("- selected cases: `%s`" % _md_cell(",".join(flt.get("selected_cases") or [])))
        lines.append("")
    lines += [
        "## Asset inventory",
        "",
        "| Asset | Category | Triangles | Targets | SHA-256 | Origin |",
        "|---|---|---:|---|---|---|",
    ]
    for asset in doc.get("assets", []):
        lines.append("| %s | %s | %s | %s | `%s` | %s |" % (
            _md_cell(asset.get("asset_id")), _md_cell(asset.get("category")),
            _md_cell(asset.get("triangles")), _md_cell(",".join(str(t) for t in asset.get("targets", []))),
            asset.get("sha256"), _md_cell(asset.get("origin"))))
    lines += [
        "",
        "## Case highlights (value and direction; full per-metric rows are in the JSON)",
        "",
    ]
    for tool_key, title in (("subd", "Subdivision (control vs reference OBJ)"),
                            ("uvbake", "UV/bake proxy (fixed resolution)"),
                            ("deform_bend", "Static synthetic bend (no skin; not rigged-binding evidence)")):
        metrics = KEY_METRICS[tool_key]
        # directions from tool metadata
        tool_name = {"subd": "downstream_subd", "uvbake": "downstream_uvbake",
                     "deform_bend": "downstream_deform"}[tool_key]
        dirs = tools.get("available", {}).get(tool_name, {}).get("directions", {})
        header = "| Case | Status |"
        sep = "|---|---|"
        for m in metrics:
            d = dirs.get(m, {}).get("direction", "?")
            arrow = {"lower": "lower is better", "higher": "higher is better",
                     "ideal": "ideal=%s" % _fmt_num(dirs.get(m, {}).get("ideal"))}.get(d, d)
            header += " %s (%s) |" % (m, arrow)
            sep += "---|"
        lines += ["### " + title, "", header, sep]
        for case in doc.get("cases", []):
            run = case.get("runs", {}).get(tool_key)
            cells = "| %s | %s |" % (case.get("label"), case.get("status"))
            if run and run.get("ok"):
                rmap = _row_map(run.get("rows"))
                for m in metrics:
                    row = rmap.get(m)
                    cells += " %s%s |" % (
                        _fmt_num(row.get("value")) if row else "-",
                        " [%s]" % row.get("direction") if row else "")
                lines.append(cells)
            else:
                err = (run or {}).get("error") or {}
                cells += " " + _md_cell("FAILED: %s" % err.get("message", "run missing"))
                for _ in metrics:
                    cells += " - |"
                lines.append(cells)
        lines.append("")
    if doc.get("skipped"):
        lines += ["## Skipped / failed stages", "",
                  "| Asset | Target | Stage | Reason |", "|---|---:|---|---|"]
        for item in doc["skipped"]:
            lines.append("| %s | %s | %s | %s |" % (
                _md_cell(item.get("asset_id")), _md_cell(item.get("target_quads")),
                _md_cell(item.get("stage")), _md_cell(item.get("reason"))))
        lines.append("")
    rig = doc.get("rigged") or {}
    if rig:
        lines += ["## Rigged fixture chain (real skin binding)", ""]
        lines.append("- status: %s" % rig.get("status"))
        if rig.get("reason"):
            lines.append("- reason: %s" % _md_cell(rig.get("reason")))
        if rig.get("fixture"):
            lines.append("- fixture: `%s` sha256 `%s`" % (
                rig["fixture"].get("input"), rig["fixture"].get("sha256")))
        if rig.get("remesh"):
            rm = rig["remesh"]
            lines.append("- CLI intent=%s target=%s threads=%s skin=%s" % (
                rm.get("intent"), rm.get("target_quads"), rm.get("threads"),
                _fmt_num((rm.get("skin") or {}).get("bytes"))))
        if rig.get("poses"):
            lines += ["", "| Mode | Angle (deg) | area.ratio | edge_stretch.p95 | collapse | distortion.p95 (deg) |",
                      "|---|---:|---|---|---|---|"]
            for pose in rig["poses"]:
                rmap = _row_map(pose.get("rows"))
                def val(m):
                    r = rmap.get(m)
                    return _fmt_num(r.get("value")) if r else "-"
                lines.append("| %s | %s | %s | %s | %s | %s |" % (
                    pose.get("mode"), _fmt_num(pose.get("angle_deg")),
                    val("area.ratio"), val("edge_stretch.p95"),
                    val("joint_collapse.collapse"), val("quad_distortion.distortion_p95_deg")))
        lines.append("")
    lines += ["## Limitations and non-applicable items", ""]
    for item in doc.get("limitations", []):
        lines.append("- " + item)
    lines.append("")
    lines += ["## Reproduce and check", "", "```bash",
              doc.get("reproduce", {}).get("command", ""),
              doc.get("reproduce", {}).get("check_command", ""),
              doc.get("reproduce", {}).get("recommended_recompute_command", ""),
              "```", ""]
    inv = doc.get("reproduce", {}).get("tool_invocation", {})
    if inv:
        lines.append("Tool invocation templates (fixed):")
        lines.append("")
        for key, val in inv.items():
            lines.append("- %s: `%s`" % (key, val))
        lines.append("")
    return "\n".join(lines) + "\n"


# --------------------------------------------------------------------------- offline checks

def _check(is_check, name, status, details):
    return {"name": name, "status": status, "details": details}


def check_baseline(baseline_path, manifest_path=DEFAULT_MANIFEST,
                   verify_assets=True, recompute_assets=None, bin_path=DEFAULT_BIN,
                   workdir=DEFAULT_WORKDIR, timeout=300, rel_tol=1e-9, abs_tol=1e-12):
    """Offline baseline validation.

    Structural checks + manifest/asset sha256 checks (asset files absent locally are
    skipped and reported) + reproduction metadata checks.  When recompute_assets is
    given, the small selected assets are re-run through the full real pipeline and
    compared metric-by-metric against the stored baseline (missing CLI/assets are
    reported as skipped).
    """
    results = []
    info = {"schema": CHECK_SCHEMA, "ok": True, "baseline": display_path(baseline_path),
            "checks": results, "summary": {}, "profile": "full", "full_baseline": True}

    def add(ok_status, name, details):
        results.append(_check(True, name, ok_status, details))

    try:
        doc = read_json(baseline_path)
    except (OSError, ValueError) as exc:
        results.append(_check(True, "baseline_json", "fail", "cannot read baseline: %s" % exc))
        info["ok"] = False
        info["summary"] = {"pass": 0, "fail": 1, "skip": 0}
        return info
    quick_profile = isinstance(doc, dict) and doc.get("profile") == "quick"
    info["profile"] = "quick" if quick_profile else "full"
    info["full_baseline"] = not quick_profile
    if quick_profile:
        info["note"] = "quick smoke profile: curated subset with reduced subd sampling; not a full baseline pass condition"
    add("pass" if isinstance(doc, dict) and doc.get("schema") == BASELINE_SCHEMA else "fail",
        "schema", "schema=%r" % (doc.get("schema") if isinstance(doc, dict) else None))
    required = ("generated_by", "manifest", "cli", "parameters", "tools", "reproduce",
                "summary", "assets", "cases", "skipped", "limitations")
    missing = [k for k in required if not isinstance(doc, dict) or k not in doc]
    add("pass" if not missing else "fail", "required_keys",
        "all present" if not missing else "missing: %s" % ", ".join(missing))
    timing_paths = _timing_field_paths(doc) if isinstance(doc, dict) else []
    add("pass" if not timing_paths else "fail", "no_timing_fields",
        "no elapsed/runtime fields in tracked baseline" if not timing_paths
        else "found timing fields: %s" % ", ".join(timing_paths[:6]))

    # manifest integrity
    manifest_doc = None
    manifest_abs = resolve_path(manifest_path)
    if not os.path.isfile(manifest_abs):
        add("skip", "manifest_file", "manifest absent: %s" % display_path(manifest_path))
    else:
        try:
            manifest_doc = read_manifest(manifest_abs)
            actual_sha = sha256_file(manifest_abs)
            recorded_sha = (doc.get("manifest") or {}).get("sha256")
            if recorded_sha == actual_sha:
                add("pass", "manifest_sha256", actual_sha)
            else:
                add("fail", "manifest_sha256", "recorded %s actual %s" % (recorded_sha, actual_sha))
        except (ValueError, OSError) as exc:
            add("fail", "manifest_file", str(exc))
    manifest_by_id = {a["asset_id"]: a for a in (manifest_doc or {}).get("assets", [])}

    # assets metadata/hashes
    assets = doc.get("assets") if isinstance(doc.get("assets"), list) else []
    asset_ids = set()
    for asset in assets:
        aid = asset.get("asset_id")
        if not aid:
            add("fail", "asset_entry", "asset entry without asset_id")
            continue
        asset_ids.add(aid)
        if manifest_doc is not None:
            ma = manifest_by_id.get(aid)
            if ma is None:
                add("fail", "asset_manifest:%s" % aid, "asset not in manifest")
            else:
                fields = [("sha256", "sha256"), ("bytes", "bytes"), ("triangles", "triangles")]
                diffs = [f for f, mf in fields if asset.get(f) != ma.get(mf)]
                if diffs:
                    add("fail", "asset_manifest:%s" % aid, "differs from manifest: %s" % ", ".join(diffs))
                elif [int(t) for t in asset.get("targets", [])] != [int(t) for t in ma.get("targets", [])]:
                    add("fail", "asset_manifest:%s" % aid, "targets differ from manifest")
                else:
                    add("pass", "asset_manifest:%s" % aid, "sha256/bytes/triangles/targets match manifest")
        if verify_assets:
            path = resolve_path(asset.get("path"))
            if path and os.path.isfile(path):
                actual = sha256_file(path)
                if asset.get("sha256") and actual == asset.get("sha256"):
                    add("pass", "asset_file:%s" % aid, "local asset sha256 matches (%s)" % display_path(asset.get("path")))
                else:
                    add("fail", "asset_file:%s" % aid, "sha256 mismatch: recorded %s actual %s" % (asset.get("sha256"), actual))
            else:
                add("skip", "asset_file:%s" % aid,
                    "local asset file absent (%s); large/download assets are untracked" % asset.get("path"))

    # parameter / reproducibility metadata
    params = doc.get("parameters") or {}
    repro = doc.get("reproduce") or {}
    tools_meta = doc.get("tools") or {}
    cli = doc.get("cli") or {}
    param_missing = [k for k in ("threads", "intent", "subd", "uvbake", "deform") if k not in params]
    add("pass" if not param_missing else "fail", "parameters",
        "threads=%s intent=%s" % (params.get("threads"), params.get("intent"))
        if not param_missing else "missing: %s" % ", ".join(param_missing))
    profile_issues = []
    raw_profile = doc.get("profile")
    if raw_profile not in (None, "full", "quick"):
        profile_issues.append("invalid profile %r" % (raw_profile,))
    if quick_profile:
        if params.get("profile") != "quick":
            profile_issues.append("parameters.profile must be 'quick'")
        if not isinstance(params.get("subd", {}).get("samples"), int) or params.get("subd", {}).get("samples", 0) < 1:
            profile_issues.append("parameters.subd.samples missing/invalid for quick profile")
        non_curated = sorted(aid for aid in asset_ids if aid not in set(QUICK_ASSETS))
        if non_curated:
            profile_issues.append("quick profile contains non-curated asset(s): %s" % ", ".join(non_curated))
    else:
        if raw_profile not in (None, "full"):
            profile_issues.append("unexpected profile %r" % (raw_profile,))
    if quick_profile:
        profile_details = ("quick smoke profile: curated subset, subd samples=%s; not a full baseline pass condition"
                           % params.get("subd", {}).get("samples"))
    else:
        profile_details = "full baseline profile"
    add("pass" if not profile_issues else "fail", "profile",
        profile_details if not profile_issues else "; ".join(profile_issues))
    repro_issues = []
    if not isinstance(repro.get("command"), str) or "downstream_baseline.py" not in repro.get("command", ""):
        repro_issues.append("reproduce.command missing/does not invoke downstream_baseline.py")
    if not isinstance(repro.get("tool_invocation"), dict) or not all(
            k in repro.get("tool_invocation", {}) for k in ("cli", "subd", "uvbake", "deform")):
        repro_issues.append("reproduce.tool_invocation must record cli/subd/uvbake/deform templates")
    if not isinstance(repro.get("workdir_policy"), str) or not repro.get("workdir_policy"):
        repro_issues.append("reproduce.workdir_policy missing")
    if not cli.get("path") or not cli.get("version_line"):
        repro_issues.append("cli path/version_line missing")
    for tool_key, script in (("subd", "downstream_subd.py"), ("uvbake", "downstream_uvbake.py"),
                             ("deform", "downstream_deform.py")):
        if not os.path.isfile(os.path.join(HERE, script)):
            repro_issues.append("tool script missing: %s" % script)
    if not isinstance(tools_meta.get("versions"), dict) or not tools_meta.get("versions"):
        repro_issues.append("tools.versions missing")
    if repro.get("determinism") is None:
        repro_issues.append("reproduce.determinism missing")
    add("pass" if not repro_issues else "fail", "recompute_metadata",
        "fixed parameters, CLI/tool versions, invocation templates and workdir policy recorded"
        if not repro_issues else "; ".join(repro_issues))

    # cases and rows
    cases = doc.get("cases") if isinstance(doc.get("cases"), list) else []
    if not cases:
        add("fail", "cases", "baseline has no cases")
    valid_dirs = set(dc.VALID_DIRECTIONS)
    case_issues = []
    skipped_keys = {(s.get("asset_id"), s.get("target_quads")) for s in doc.get("skipped", [])
                    if isinstance(s, dict)}
    for case in cases:
        label = case.get("label") or "?"
        aid = case.get("asset_id")
        target = case.get("target_quads")
        if aid not in asset_ids:
            case_issues.append("%s: asset_id not in assets" % label)
        if isinstance(target, bool) or not isinstance(target, int) or target <= 0:
            case_issues.append("%s: invalid target_quads %r" % (label, target))
        if manifest_doc is not None:
            ma = manifest_by_id.get(aid)
            if ma is None or int(target) not in [int(t) for t in ma.get("targets", [])]:
                case_issues.append("%s: target %r not in manifest targets" % (label, target))
            if ma is not None and case.get("asset_sha256") != ma.get("sha256"):
                case_issues.append("%s: asset_sha256 does not match manifest" % label)
        if not isinstance(case.get("remesh"), dict):
            case_issues.append("%s: missing remesh block" % label)
        runs = case.get("runs")
        if not isinstance(runs, dict) or not runs:
            case_issues.append("%s: no runs" % label)
            continue
        for run_key in ("subd", "uvbake", "deform_bend"):
            run = runs.get(run_key)
            if not isinstance(run, dict):
                case_issues.append("%s: missing run %s" % (label, run_key))
                continue
            if run.get("ok"):
                tool_name = run.get("tool")
                if tool_name not in tools_meta.get("available", {}):
                    case_issues.append("%s.%s: tool metadata missing for %r" % (label, run_key, tool_name))
                if run.get("schema") != dc.SCHEMA:
                    case_issues.append("%s.%s: schema %r != %s" % (label, run_key, run.get("schema"), dc.SCHEMA))
                rows = run.get("rows")
                if not isinstance(rows, list) or not rows:
                    case_issues.append("%s.%s: no metric rows" % (label, run_key))
                    continue
                dir_table = tools_meta.get("available", {}).get(tool_name, {}).get("directions", {})
                for row in rows:
                    if not isinstance(row, dict) or not isinstance(row.get("metric"), str) or not row.get("metric"):
                        case_issues.append("%s.%s: malformed row" % (label, run_key))
                        continue
                    if row.get("direction") not in valid_dirs:
                        case_issues.append("%s.%s: row %s invalid direction %r"
                                           % (label, run_key, row.get("metric"), row.get("direction")))
                    if not isinstance(row.get("unit"), str) or not row.get("unit"):
                        case_issues.append("%s.%s: row %s missing unit" % (label, run_key, row.get("metric")))
                    val = row.get("value")
                    if val is not None and (isinstance(val, bool) or not isinstance(val, (int, float))
                                            or not math.isfinite(float(val))):
                        case_issues.append("%s.%s: row %s non-finite/invalid value %r"
                                           % (label, run_key, row.get("metric"), val))
                    meta = dir_table.get(row.get("metric"))
                    if isinstance(meta, dict) and meta.get("direction") != row.get("direction"):
                        case_issues.append("%s.%s: row %s direction disagrees with tool metadata"
                                           % (label, run_key, row.get("metric")))
            elif run.get("ok") is False:
                if not isinstance(run.get("error"), dict):
                    case_issues.append("%s.%s: failed run lacks error{code,message}" % (label, run_key))
        if case.get("status") != "ok" and (aid, target) not in skipped_keys:
            case_issues.append("%s: non-ok case not listed in skipped" % label)
    add("pass" if not case_issues else "fail", "cases_and_rows",
        "%d cases, all required runs/rows/directions valid" % len(cases)
        if not case_issues else "; ".join(case_issues[:12]) + (" (+%d more)" % (len(case_issues) - 12) if len(case_issues) > 12 else ""))

    # skipped entries
    skipped_issues = []
    for item in doc.get("skipped", []) if isinstance(doc.get("skipped"), list) else []:
        if not isinstance(item, dict) or not item.get("asset_id") or not item.get("stage") or not item.get("reason"):
            skipped_issues.append("malformed skipped entry")
    add("pass" if not skipped_issues else "fail", "skipped_entries",
        "%d recorded" % len(doc.get("skipped", []) or []) if not skipped_issues else "; ".join(skipped_issues))
    rig = doc.get("rigged")
    if isinstance(rig, dict):
        rig_issues = []
        if rig.get("status") not in ("ok", "partial", "skipped", "failed"):
            rig_issues.append("invalid rigged status %r" % rig.get("status"))
        if rig.get("status") == "ok":
            if not rig.get("poses"):
                rig_issues.append("ok rigged section has no poses")
            for pose in rig.get("poses", []):
                if not pose.get("rows"):
                    rig_issues.append("pose %r has no rows" % pose.get("mode"))
        add("pass" if not rig_issues else "fail", "rigged_section",
            "status=%s poses=%d" % (rig.get("status"), len(rig.get("poses", []) or []))
            if not rig_issues else "; ".join(rig_issues))
    else:
        add("skip", "rigged_section", "no rigged section in baseline")

    # optional real recompute comparison
    recompute_info = None
    if recompute_assets:
        recompute_info = {"assets": list(recompute_assets), "cases": [], "status": "ok"}
        cli_abs = resolve_path(bin_path)
        if not os.path.isfile(cli_abs):
            recompute_info["status"] = "skipped"
            recompute_info["reason"] = "CLI binary absent: %s" % display_path(bin_path)
            add("skip", "recompute", recompute_info["reason"])
        else:
            try:
                with tempfile.TemporaryDirectory(prefix="ar-baseline-recompute-") as tmp:
                    fresh, _timing = build_baseline(
                        manifest_path, bin_path=bin_path, workdir=tmp,
                        assets_filter=list(recompute_assets),
                        threads=params.get("threads", 1), intent=params.get("intent", "default"),
                        subd_max_level=params.get("subd", {}).get("max_level", 2),
                        subd_non_quad_policy=params.get("subd", {}).get("non_quad_policy", "skip"),
                        uvbake_resolution=params.get("uvbake", {}).get("resolution", 512),
                        deform_mode=params.get("deform", {}).get("mode", "bend"),
                        deform_angle_deg=params.get("deform", {}).get("angle_deg", 30),
                        timeout=timeout, include_rigged=False, log=None,
                        subd_samples=params.get("subd", {}).get("samples"))
                stored_by_label = {c.get("label"): c for c in cases}
                for fcase in fresh.get("cases", []):
                    label = fcase.get("label")
                    scase = stored_by_label.get(label)
                    if scase is None:
                        recompute_info["cases"].append({"label": label, "status": "fail", "reason": "stored case missing"})
                        continue
                    diffs = compare_cases(scase, fcase, rel_tol=rel_tol, abs_tol=abs_tol)
                    if diffs:
                        recompute_info["cases"].append({"label": label, "status": "fail", "diffs": diffs[:10]})
                    else:
                        recompute_info["cases"].append({"label": label, "status": "pass", "rows": sum(len(r.get("rows", [])) for r in fcase.get("runs", {}).values())})
                fresh_skipped = fresh.get("skipped", [])
                for item in fresh_skipped:
                    recompute_info["cases"].append({"label": "%s@%s" % (item.get("asset_id"), item.get("target_quads")),
                                                    "status": "skip", "reason": item.get("reason")})
                if any(c["status"] == "fail" for c in recompute_info["cases"]):
                    recompute_info["status"] = "fail"
                    add("fail", "recompute", "metric mismatch for: %s" % ", ".join(c["label"] for c in recompute_info["cases"] if c["status"] == "fail"))
                elif recompute_info["cases"] and all(c["status"] == "pass" for c in recompute_info["cases"]):
                    add("pass", "recompute", "recomputed %s match stored metrics" % ", ".join(c["label"] for c in recompute_info["cases"]))
                else:
                    recompute_info["status"] = "skip"
                    add("skip", "recompute", "recompute skipped: %s" % "; ".join(c.get("reason", "") for c in recompute_info["cases"] if c["status"] == "skip"))
            except Exception as exc:  # noqa: BLE001 - report failure cleanly
                recompute_info["status"] = "fail"
                recompute_info["reason"] = str(exc)
                add("fail", "recompute", "recompute failed: %s" % exc)
    else:
        add("pass", "recompute_contract",
            "offline structure/hash/metadata checked; pass --recompute to re-run selected assets and compare metrics")
    counts = {"pass": 0, "fail": 0, "skip": 0}
    for r in results:
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    info["ok"] = counts["fail"] == 0
    info["summary"] = {"pass": counts["pass"], "fail": counts["fail"], "skip": counts["skip"],
                       "cases": len(cases), "assets": len(assets)}
    if recompute_info is not None:
        info["recompute"] = recompute_info
    return info


def _metric_value_diff(a, b, rel_tol, abs_tol):
    if a is None and b is None:
        return False
    if a is None or b is None:
        return True
    if isinstance(a, bool) or isinstance(b, bool):
        return a != b
    if not isinstance(a, (int, float)) or not isinstance(b, (int, float)):
        return a != b
    tol = max(abs_tol, rel_tol * max(abs(float(a)), abs(float(b))))
    return abs(float(a) - float(b)) > tol


def compare_cases(stored, fresh, rel_tol=1e-9, abs_tol=1e-12):
    diffs = []
    if stored.get("asset_sha256") != fresh.get("asset_sha256"):
        diffs.append("asset_sha256 differs")
    sruns = stored.get("runs", {})
    fruns = fresh.get("runs", {})
    for key in ("subd", "uvbake", "deform_bend"):
        srun, frun = sruns.get(key), fruns.get(key)
        if not isinstance(srun, dict) or not isinstance(frun, dict):
            diffs.append("%s: missing run" % key)
            continue
        if bool(srun.get("ok")) != bool(frun.get("ok")):
            diffs.append("%s: ok differs (%r vs %r)" % (key, srun.get("ok"), frun.get("ok")))
            continue
        if not srun.get("ok"):
            continue
        srows = {r.get("metric"): r for r in srun.get("rows", [])}
        frows = {r.get("metric"): r for r in frun.get("rows", [])}
        if set(srows) != set(frows):
            missing = sorted(set(srows) - set(frows))
            extra = sorted(set(frows) - set(srows))
            diffs.append("%s: row set differs (missing=%s extra=%s)" % (key, missing[:3], extra[:3]))
        for metric in sorted(set(srows) & set(frows)):
            if srows[metric].get("direction") != frows[metric].get("direction"):
                diffs.append("%s.%s: direction differs" % (key, metric))
            if _metric_value_diff(srows[metric].get("value"), frows[metric].get("value"), rel_tol, abs_tol):
                diffs.append("%s.%s: value %r vs %r" % (key, metric, srows[metric].get("value"), frows[metric].get("value")))
    return diffs


# --------------------------------------------------------------------------- CLI

def build_parser():
    p = argparse.ArgumentParser(
        prog="downstream_baseline.py",
        description="#261 real-asset downstream baseline generator and offline checker.")
    p.add_argument("--manifest", default=DEFAULT_MANIFEST, help="polyhaven benchmark manifest path")
    p.add_argument("--bin", "--cli", dest="bin", default=os.environ.get("AUTOREMESHER_BIN", DEFAULT_BIN),
                   help="autoremesher CLI path (or AUTOREMESHER_BIN)")
    p.add_argument("--workdir", default=None,
                   help="untracked workdir for large OBJ/JSON outputs (default %s; quick profile %s)"
                        % (DEFAULT_WORKDIR, DEFAULT_QUICK_WORKDIR))
    p.add_argument("--assets", action="append", default=[], metavar="ID[,ID...]",
                   help="restrict to asset ids (comma-separated or repeatable; legacy alias for --only)")
    p.add_argument("--only", action="append", default=[], metavar="ID[,ID...]",
                   help="restrict to asset ids (comma-separated or repeatable); unknown ids exit 2")
    p.add_argument("--category", action="append", default=[], metavar="CAT[,CAT...]",
                   help="restrict to manifest category/categories (comma-separated or repeatable); unknown categories exit 2")
    p.add_argument("--targets", default=None, metavar="N[,N...]",
                   help="restrict to manifest targets (comma-separated, e.g. 2000,6000)")
    p.add_argument("--profile", choices=["full", "quick"], default="full",
                   help="full (default; tracked baseline scope 19 assets/30 cases) or quick (deterministic 6-asset smoke "
                        "subset with subd --samples 1024; writes to workdir, never the tracked full baseline files)")
    p.add_argument("--subd-samples", type=int, default=None,
                   help="override downstream_subd --samples (quick default %d; full leaves subd default)" % QUICK_SUBD_SAMPLES)
    p.add_argument("--threads", type=int, default=1)
    p.add_argument("--intent", default="default")
    p.add_argument("--subd-max-level", type=int, default=2)
    p.add_argument("--subd-non-quad-policy", choices=["skip", "error"], default="skip")
    p.add_argument("--uvbake-resolution", type=int, default=512)
    p.add_argument("--deform-mode", default="bend")
    p.add_argument("--deform-angle-deg", type=float, default=30.0)
    p.add_argument("--timeout", type=float, default=300.0, help="per subprocess timeout in seconds")
    p.add_argument("--rigged", dest="include_rigged", action="store_true", default=True)
    p.add_argument("--no-rigged", dest="include_rigged", action="store_false")
    p.add_argument("--rigged-fixture", default=DEFAULT_RIGGED_FIXTURE)
    p.add_argument("--rigged-target-quads", type=int, default=200)
    p.add_argument("--out-json", default=None,
                   help="baseline JSON output path (full default %s; quick default <workdir>/%s)"
                        % (DEFAULT_OUT_JSON, QUICK_OUT_JSON_NAME))
    p.add_argument("--out-md", default=None,
                   help="baseline Markdown output path (full default %s; quick default <workdir>/%s)"
                        % (DEFAULT_OUT_MD, QUICK_OUT_MD_NAME))
    p.add_argument("--strict", action="store_true", help="exit 1 if any case is failed/partial or skipped")
    p.add_argument("--jobs", type=int, default=1,
                   help="max concurrent subprocesses in the tool-level scheduler: all CLI remesh jobs run first, "
                        "then per-case subd/uvbake/deform subtasks are dispatched independently; affects wall-clock "
                        "only, output order/JSON bytes stay deterministic")
    p.add_argument("--quiet", action="store_true")
    p.add_argument("--check", action="store_true", help="validate an existing baseline offline")
    p.add_argument("--baseline", default=DEFAULT_OUT_JSON, help="baseline JSON to validate with --check")
    p.add_argument("--recompute", action="store_true",
                   help="with --check: re-run selected assets (--assets, default smallest) and compare metrics")
    p.add_argument("--check-json", default=None, help="write check result JSON to PATH")
    p.add_argument("--rel-tol", type=float, default=1e-9)
    p.add_argument("--abs-tol", type=float, default=1e-12)
    return p


def _print_check(info):
    for check in info.get("checks", []):
        print("[%s] %s: %s" % (check["status"], check["name"], check["details"]))
    s = info.get("summary", {})
    print("check summary: ok=%s pass=%d fail=%d skip=%d cases=%d assets=%d profile=%s full_baseline=%s"
          % (info.get("ok"), s.get("pass", 0), s.get("fail", 0), s.get("skip", 0),
             s.get("cases", 0), s.get("assets", 0), info.get("profile", "full"),
             info.get("full_baseline", True)))


def main(argv=None):
    args = build_parser().parse_args(argv)
    if args.check:
        workdir = args.workdir or DEFAULT_WORKDIR
        recompute_assets = None
        if args.recompute:
            recompute_assets = _parse_csv(args.assets)
            if not recompute_assets:
                try:
                    doc = read_json(args.baseline)
                    assets = [a for a in doc.get("assets", []) if isinstance(a, dict)]
                    present = [a for a in assets
                               if os.path.isfile(resolve_path(a.get("path")))]
                    pool = present or assets
                    if pool:
                        smallest = min(pool, key=lambda a: (a.get("bytes") or 0))
                        recompute_assets = [smallest["asset_id"]]
                except (OSError, ValueError):
                    recompute_assets = []
            if not recompute_assets:
                recompute_assets = None
        info = check_baseline(args.baseline, manifest_path=args.manifest,
                              verify_assets=True, recompute_assets=recompute_assets,
                              bin_path=args.bin, workdir=workdir, timeout=args.timeout,
                              rel_tol=args.rel_tol, abs_tol=args.abs_tol)
        if args.check_json:
            write_json(args.check_json, info)
        _print_check(info)
        return 0 if info["ok"] else 1
    try:
        if args.profile == "quick":
            workdir = args.workdir or DEFAULT_QUICK_WORKDIR
            out_json = args.out_json or os.path.join(workdir, QUICK_OUT_JSON_NAME)
            out_md = args.out_md or os.path.join(workdir, QUICK_OUT_MD_NAME)
            tracked_paths = {os.path.normcase(os.path.abspath(resolve_path(p)))
                             for p in (DEFAULT_OUT_JSON, DEFAULT_OUT_MD)}
            for out_path in (out_json, out_md):
                if os.path.normcase(os.path.abspath(resolve_path(out_path))) in tracked_paths:
                    raise ValueError("quick profile refuses to write the tracked full baseline path %s; "
                                     "use an independent --out-json/--out-md or workdir" % display_path(out_path))
        else:
            workdir = args.workdir or DEFAULT_WORKDIR
            out_json = args.out_json or DEFAULT_OUT_JSON
            out_md = args.out_md or DEFAULT_OUT_MD
        doc, timing = build_baseline(
            args.manifest, bin_path=args.bin, workdir=workdir,
            assets_filter=args.assets, targets_filter=args.targets,
            threads=args.threads, intent=args.intent,
            subd_max_level=args.subd_max_level, subd_non_quad_policy=args.subd_non_quad_policy,
            uvbake_resolution=args.uvbake_resolution,
            deform_mode=args.deform_mode, deform_angle_deg=args.deform_angle_deg,
            timeout=args.timeout, include_rigged=args.include_rigged,
            rigged_fixture=args.rigged_fixture, rigged_target_quads=args.rigged_target_quads,
            jobs=args.jobs, log=(None if args.quiet else (lambda m: sys.stderr.write("[baseline] %s\n" % m))),
            profile=args.profile, only_filter=args.only, category_filter=args.category,
            subd_samples=args.subd_samples,
        )
    except (ValueError, OSError, json.JSONDecodeError) as exc:
        sys.stderr.write("downstream_baseline: %s\n" % exc)
        return 2
    dc.write_text(out_json, serialize_baseline(doc))
    dc.write_text(out_md, render_markdown(doc))
    s = doc["summary"]
    print("[baseline] profile=%s schema=%s assets=%d cases=%d ok=%d failed/partial=%d runs=%d/%d skipped=%d rigged=%s"
          % (doc.get("profile", "full"), doc["schema"], s["assets_selected"], s["cases"], s["cases_ok"],
             s["cases_failed_or_partial"], s["runs_ok"], s["runs"], s["skipped"], s["rigged_status"]))
    print("[baseline] wrote %s and %s" % (display_path(out_json), display_path(out_md)))
    print("[baseline] elapsed: total=%.3fs cli=%.3fs subd=%.3fs uvbake=%.3fs deform=%.3fs rigged=%.3fs"
          % (timing.get("wall", sum(v for v in timing.values() if isinstance(v, (int, float)))),
             sum(v for _, v in timing.get("cli_calls", []) if isinstance(v, (int, float))),
             timing.get("subd", 0.0), timing.get("uvbake", 0.0), timing.get("deform", 0.0),
             timing.get("rigged", 0.0)))
    if args.strict and (s["cases_failed_or_partial"] or s["skipped"]):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
