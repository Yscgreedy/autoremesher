#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Tests for the #261 real-asset downstream baseline generator/checker.

Run from the repository root::

    PYTHONUTF8=1 python tools/metrics/test_downstream_baseline.py

All synthetic tests use only temporary files and the Python standard library.
The real CLI integration test runs only when AUTOREMESHER_BIN (or --bin PATH on
the command line) points at an existing autoremesher binary; otherwise it is
skipped with a clear message and never depends on build/ assets or the network.
"""

from __future__ import annotations

import contextlib
import copy
import hashlib
import io
import json
import os
import struct
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import downstream_baseline as db  # noqa: E402
import downstream_common as dc  # noqa: E402


# --------------------------------------------------------------------------- synthetic fixtures

def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


TEST_TIMING_KEYS = frozenset({"elapsed_s", "elapsed", "runtime", "duration_s", "wall_s",
                              "started_at", "finished_at", "timestamp"})


def find_timing_fields(node, path=""):
    """Recursively find timing keys (independent of the production helper)."""
    found = []
    if isinstance(node, dict):
        for key, value in node.items():
            child = "%s/%s" % (path, key)
            if isinstance(key, str) and (key in TEST_TIMING_KEYS or key.startswith("elapsed")):
                found.append(child)
            else:
                found.extend(find_timing_fields(value, child))
    elif isinstance(node, list):
        for index, value in enumerate(node):
            found.extend(find_timing_fields(value, "%s/%d" % (path, index)))
    return found


def write_tiny_glb(path, *, translation=(1.0, 2.0, 3.0), mode=4, indices=None,
                   include_uv=True, rotation=None):
    """Write a tiny two-node GLB: root translated, child rotated (optional)."""
    positions = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (1.0, 1.0, 0.0)]
    if indices is None:
        indices = [0, 1, 2, 1, 3, 2]
    pos_bytes = b"".join(struct.pack("<3f", *p) for p in positions)
    idx_fmt = "H" if max(indices) < 65536 else "I"
    idx_ctype = 5123 if idx_fmt == "H" else 5125
    idx_bytes = b"".join(struct.pack("<" + idx_fmt, i) for i in indices)
    pad_bin = lambda b: b + b"\x00" * ((4 - len(b) % 4) % 4)
    pad_json = lambda b: b + b" " * ((4 - len(b) % 4) % 4)
    pos_padded = pad_bin(pos_bytes)
    idx_padded = pad_bin(idx_bytes)
    bin_parts = [pos_padded, idx_padded]
    views = [
        {"buffer": 0, "byteOffset": 0, "byteLength": len(pos_bytes)},
        {"buffer": 0, "byteOffset": len(pos_padded), "byteLength": len(idx_bytes)},
    ]
    accessors = [
        {"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3"},
        {"bufferView": 1, "componentType": idx_ctype, "count": len(indices), "type": "SCALAR"},
    ]
    attrs = {"POSITION": 0}
    if include_uv:
        uv_bytes = b"".join(struct.pack("<2f", (i % 2), (i // 2)) for i in range(4))
        uv_padded = pad_bin(uv_bytes)
        uv_off = sum(len(b) for b in bin_parts)
        bin_parts.append(uv_padded)
        views.append({"buffer": 0, "byteOffset": uv_off, "byteLength": len(uv_bytes)})
        accessors.append({"bufferView": len(views) - 1, "componentType": 5126,
                          "count": 4, "type": "VEC2"})
        attrs["TEXCOORD_0"] = len(accessors) - 1
    binary = b"".join(bin_parts)
    node0 = {"mesh": 0, "translation": list(translation), "children": [1]}
    node1 = {"mesh": 0, "translation": [0.0, 0.0, 0.0]}
    if rotation is not None:
        node1["rotation"] = list(rotation)
    doc = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [node0, node1],
        "meshes": [{"primitives": [{"attributes": attrs, "indices": 1, "mode": mode}]}],
        "buffers": [{"byteLength": len(binary)}],
        "bufferViews": views,
        "accessors": accessors,
    }
    json_bytes = pad_json(json.dumps(doc, separators=(",", ":")).encode("utf-8"))
    total = 12 + 8 + len(json_bytes) + 8 + len(binary)
    with open(path, "wb") as handle:
        handle.write(struct.pack("<4sII", b"glTF", 2, total))
        handle.write(struct.pack("<I4s", len(json_bytes), b"JSON"))
        handle.write(json_bytes)
        handle.write(struct.pack("<I4s", len(binary), b"BIN\x00"))
        handle.write(binary)


def write_toy_obj(path, with_uv=True, quads=True):
    verts = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0),
             (0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1)]
    faces = [(1, 4, 3, 2), (5, 6, 7, 8), (1, 2, 6, 5),
             (4, 8, 7, 3), (1, 5, 8, 4), (2, 3, 7, 6)]
    lines = []
    for v in verts:
        lines.append("v %g %g %g" % v)
    if with_uv:
        uvs = [(0, 0), (1, 0), (1, 1), (0, 1), (0, 0), (1, 0), (1, 1), (0, 1)]
        for uv in uvs:
            lines.append("vt %g %g" % uv)
    for f in faces:
        if quads:
            if with_uv:
                lines.append("f " + " ".join("%d/%d" % (i, i) for i in f))
            else:
                lines.append("f " + " ".join(str(i) for i in f))
        else:
            for tri in ((f[0], f[1], f[2]), (f[0], f[2], f[3])):
                if with_uv:
                    lines.append("f " + " ".join("%d/%d" % (i, i) for i in tri))
                else:
                    lines.append("f " + " ".join(str(i) for i in tri))
    db.dc.write_text(path, "\n".join(lines) + "\n")


def write_torus_obj(path, nu=24, nv=12, R=1.0, r=0.4):
    lines = []
    for j in range(nv):
        for i in range(nu):
            u = 2.0 * 3.141592653589793 * i / nu
            v = 2.0 * 3.141592653589793 * j / nv
            x = (R + r * __import__("math").cos(v)) * __import__("math").cos(u)
            y = (R + r * __import__("math").cos(v)) * __import__("math").sin(u)
            z = r * __import__("math").sin(v)
            lines.append("v %.8g %.8g %.8g" % (x, y, z))
    for j in range(nv):
        for i in range(nu):
            lines.append("vt %.8g %.8g" % (i / float(nu), j / float(nv)))
    for j in range(nv):
        for i in range(nu):
            a = j * nu + i + 1
            b = j * nu + ((i + 1) % nu) + 1
            c = ((j + 1) % nv) * nu + ((i + 1) % nu) + 1
            d = ((j + 1) % nv) * nu + i + 1
            lines.append("f %d/%d %d/%d %d/%d %d/%d" % (a, a, b, b, c, c, d, d))
    db.dc.write_text(path, "\n".join(lines) + "\n")


def make_manifest(tmpdir, asset_path, asset_id="toy", targets=(2000,)):
    with open(asset_path, "rb") as handle:
        data = handle.read()
    obj_res = db.read_obj_stats(asset_path)
    asset = {
        "asset_id": asset_id,
        "name": asset_id,
        "category": "synthetic",
        "origin": "synthetic",
        "format": "obj",
        "path": asset_path,
        "bytes": len(data),
        "sha256": sha256_bytes(data),
        "vertices": obj_res["vertices"],
        "triangles": obj_res["triangles"] + 2 * obj_res["quads"],
        "meshes": 1,
        "has_uv": obj_res["uv_vertices"] > 0,
        "targets": list(targets),
        "preset": "organic",
        "license": "CC0-1.0",
        "source_url": "local://synthetic",
    }
    manifest = {
        "schema": 1,
        "generated_by": "test",
        "license": "CC0-1.0",
        "asset_count": 1,
        "assets": [asset],
    }
    manifest_path = os.path.join(tmpdir, "manifest.json")
    db.write_json(manifest_path, manifest)
    return manifest_path, asset


def make_envelope(tool_name, metrics, directions, version=1):
    return dc.finalize_success(
        {"metrics": metrics},
        tool=tool_name,
        version=version,
        input={"fixture": "synthetic"},
        parameters={"threads": 1},
        metrics=metrics,
        definitions={"note": "synthetic test metric"},
        limitations=["synthetic test limitation"],
        directions=directions,
        warnings=[],
    )


def write_multi_asset_manifest(tmpdir, specs):
    """Write a manifest with multiple toy OBJ assets: specs = [(id, category, targets), ...]."""
    assets = []
    for asset_id, category, targets in specs:
        path = os.path.join(tmpdir, asset_id + ".obj")
        write_toy_obj(path)
        with open(path, "rb") as handle:
            data = handle.read()
        stats = db.read_obj_stats(path)
        assets.append({
            "asset_id": asset_id, "name": asset_id, "category": category,
            "origin": "synthetic", "format": "obj", "path": path,
            "bytes": len(data), "sha256": sha256_bytes(data),
            "vertices": stats["vertices"], "triangles": stats["triangles"],
            "meshes": 1, "has_uv": stats["uv_vertices"] > 0,
            "targets": list(targets), "preset": "organic",
            "license": "CC0-1.0", "source_url": "local://synthetic",
        })
    manifest_path = os.path.join(tmpdir, "manifest_multi.json")
    db.write_json(manifest_path, {
        "schema": 1, "generated_by": "test", "license": "CC0-1.0",
        "asset_count": len(assets), "assets": assets,
    })
    return manifest_path, assets


# Specs matching the curated quick profile asset ids plus one non-curated asset.
QUICK_TEST_SPECS = [
    ("brass_vase_03", "hard-surface", [2000]),
    ("Drill_01", "hard-surface", [2000]),
    ("bench_vice_01", "multi-mesh", [2000]),
    ("carved_wooden_elephant", "organic", [2000]),
    ("bronze_shark_statue", "organic", [2000, 6000]),
    ("fern_02", "open-shell", [2000, 6000]),
    ("Camera_01", "multi-mesh", [2000, 6000]),
]

SYNTHETIC_CLI_INFO = {
    "path": "synthetic/autoremesher", "exists": True, "version": "9.9.9",
    "version_line": "AutoRemesher 9.9.9 synthetic", "sha256": "0" * 64,
}

TOOL_FOR_SCRIPT = {
    "downstream_subd.py": "downstream_subd",
    "downstream_uvbake.py": "downstream_uvbake",
    "downstream_deform.py": "downstream_deform",
}


class FakePipeline:
    """Context manager patching CLI and downstream tools with fast synthetic workers."""

    def __init__(self, delay=0.0, fail_remesh_ids=(), fail_tool_labels=(), variable_elapsed=False):
        self.delay = delay
        self.fail_remesh_ids = set(fail_remesh_ids)
        self.fail_tool_labels = set(fail_tool_labels)
        self.variable_elapsed = variable_elapsed
        self.elapsed_values = []
        self._elapsed_seq = 0
        self.events = []
        self.calls = []
        self.active = {"cli": 0, "tool": 0}
        self.max_active = {"cli": 0, "tool": 0}
        self.subd_active = {}
        self.max_subd_per_asset = {}
        self.subd_cache_events = []
        self.subd_cache_dirs = []
        self.lock = threading.Lock()
        self._patches = []

    def _elapsed(self):
        with self.lock:
            self._elapsed_seq += 1
            value = (0.003 + 0.137 * self._elapsed_seq) if self.variable_elapsed else 0.01
            self.elapsed_values.append(value)
            return value

    def _enter(self, kind):
        with self.lock:
            self.active[kind] += 1
            self.max_active[kind] = max(self.max_active[kind], self.active[kind])
            self.events.append(("start", kind))

    def _exit(self, kind):
        with self.lock:
            self.active[kind] -= 1
            self.events.append(("end", kind))

    def fake_remesh(self, cli_path, input_path, output_path, target_quads, threads, intent, timeout):
        aid = os.path.splitext(os.path.basename(input_path))[0]
        self._enter("cli")
        try:
            if self.delay:
                time.sleep(self.delay)
            with self.lock:
                self.calls.append(("remesh", "%s@%d" % (aid, target_quads)))
            elapsed = self._elapsed()
            if aid in self.fail_remesh_ids:
                return {"ok": False, "returncode": None, "timed_out": True, "argv": [],
                        "elapsed_s": elapsed, "output": None,
                        "error": {"code": "cli_timeout", "message": "synthetic CLI timeout"}}
            return {"ok": True, "returncode": 0, "timed_out": False,
                    "argv": ["--input", aid + ".obj", "--target-quads", str(target_quads)],
                    "elapsed_s": elapsed, "output": {"vertices": 8, "faces": 6,
                                                     "quads": 6, "triangles": 0},
                    "error": None}
        finally:
            self._exit("cli")

    def fake_tool(self, script, args, json_path, timeout, label):
        tool_name = TOOL_FOR_SCRIPT.get(script, script)
        is_subd = script == "downstream_subd.py"
        asset_id = label.split("@")[0] if is_subd else None
        self._enter("tool")
        if is_subd:
            with self.lock:
                self.subd_active[asset_id] = self.subd_active.get(asset_id, 0) + 1
                self.max_subd_per_asset[asset_id] = max(self.max_subd_per_asset.get(asset_id, 0),
                                                        self.subd_active[asset_id])
        try:
            if self.delay:
                time.sleep(self.delay)
            with self.lock:
                self.calls.append((script, list(args)))
            if is_subd and "--reference-cache-dir" in args and "--reference" in args:
                cache_dir = args[args.index("--reference-cache-dir") + 1]
                ref_path = args[args.index("--reference") + 1]
                with self.lock:
                    self.subd_cache_dirs.append(cache_dir)
                if os.path.isfile(ref_path):
                    with open(ref_path, "rb") as handle:
                        cache_key = sha256_bytes(handle.read())
                else:
                    cache_key = sha256_bytes(ref_path.encode("utf-8"))
                os.makedirs(cache_dir, exist_ok=True)
                marker = os.path.join(cache_dir, cache_key + ".marker")
                with self.lock:
                    if os.path.isfile(marker):
                        self.subd_cache_events.append("hit")
                    else:
                        with open(marker, "w", encoding="utf-8") as handle:
                            handle.write("cached\n")
                        self.subd_cache_events.append("miss")
            elapsed = self._elapsed()
            if label in self.fail_tool_labels:
                return {"ok": False, "tool": tool_name, "version": 1, "schema": dc.SCHEMA,
                        "error": {"code": "synthetic_fail", "message": "synthetic tool failure"},
                        "contract_issues": [], "warnings": [], "rows": [],
                        "elapsed_s": elapsed, "returncode": 1, "argv": [script] + list(args)}
            db.write_json(json_path, {
                "ok": True, "tool": tool_name, "version": 1, "schema": dc.SCHEMA,
                "definitions": {"synthetic.metric": {"description": "synthetic"}},
                "directions": {"synthetic.metric": {"direction": "lower", "ideal": 0.0,
                                                      "unit": "ratio"}},
                "limitations": ["synthetic"],
            })
            return {"ok": True, "tool": tool_name, "version": 1, "schema": dc.SCHEMA,
                    "contract_issues": [], "warnings": [],
                    "rows": [{"metric": "synthetic.metric", "value": 1.0,
                              "direction": "lower", "ideal": 0.0, "unit": "ratio"}],
                    "error": None, "elapsed_s": elapsed, "returncode": 0,
                    "argv": [script] + list(args)}
        finally:
            if is_subd:
                with self.lock:
                    self.subd_active[asset_id] -= 1
            self._exit("tool")

    def __enter__(self):
        self._patches = [
            mock.patch.object(db, "run_remesh", self.fake_remesh),
            mock.patch.object(db, "run_tool", self.fake_tool),
            mock.patch.object(db, "read_cli_info", return_value=dict(SYNTHETIC_CLI_INFO)),
        ]
        for patch in self._patches:
            patch.start()
        return self

    def __exit__(self, exc_type, exc, tb):
        for patch in reversed(self._patches):
            patch.stop()
        return False


def make_synthetic_baseline(tmpdir, manifest_path, asset):
    with open(manifest_path, "rb") as handle:
        manifest_sha = sha256_bytes(handle.read())
    subd_dirs = {"limit.deviation.rms_norm": dc.metric(
        "metrics.rms", "lower", "ratio", 0.0, "subd", "synthetic rms")}
    # metric paths must exist so downstream_report resolves them
    subd_env = make_envelope("downstream_subd", {"rms": 0.125}, subd_dirs, version=1)
    uv_dirs = {"bake_proxy.atlas_coverage": dc.metric(
        "metrics.coverage", "higher", "ratio", 1.0, "uv", "synthetic coverage")}
    uv_env = make_envelope("downstream_uvbake", {"coverage": 0.5}, uv_dirs, version=2)
    def_dirs = {"area.ratio": dc.metric(
        "metrics.area_ratio", "ideal", "ratio", 1.0, "deform", "synthetic area ratio")}
    def_env = make_envelope("downstream_deform", {"area_ratio": 0.98}, def_dirs, version=1)
    subd_rows = db.summarize_envelope(subd_env, "toy@2000:subd")["rows"]
    uv_rows = db.summarize_envelope(uv_env, "toy@2000:uvbake")["rows"]
    def_rows = db.summarize_envelope(def_env, "toy@2000:deform_bend")["rows"]
    tools_available = {}
    db.collect_tool_meta(subd_env, tools_available)
    db.collect_tool_meta(uv_env, tools_available)
    db.collect_tool_meta(def_env, tools_available)
    asset_meta = {k: asset.get(k) for k in (
        "asset_id", "name", "category", "origin", "path", "sha256", "bytes",
        "vertices", "triangles", "meshes", "has_uv", "targets", "preset", "license", "source_url")}
    doc = {
        "schema": db.BASELINE_SCHEMA,
        "generated_by": "tools/metrics/downstream_baseline.py",
        "manifest": {"path": manifest_path, "sha256": manifest_sha, "asset_count": 1,
                     "license": "CC0-1.0"},
        "cli": {"path": "synthetic/autoremesher", "exists": True, "version": "9.9.9",
                "version_line": "AutoRemesher 9.9.9 synthetic", "sha256": "0" * 64},
        "parameters": {
            "threads": 1, "intent": "default",
            "subd": {"max_level": 2, "non_quad_policy": "skip"},
            "uvbake": {"resolution": 512},
            "deform": {"mode": "bend", "angle_deg": 30.0, "skin": None,
                       "scope": "synthetic-static-bend-no-skin"},
        },
        "tools": {
            "available": tools_available,
            "versions": {"cli": "9.9.9", "downstream_subd": 1,
                         "downstream_uvbake": 2, "downstream_deform": 1},
        },
        "definitions": {"directions_scope": "synthetic"},
        "limitations": ["synthetic limitation"],
        "reproduce": {
            "command": "python tools/metrics/downstream_baseline.py",
            "check_command": "python tools/metrics/downstream_baseline.py --check",
            "tool_invocation": {"cli": "autoremesher ...", "subd": "downstream_subd.py ...",
                                "uvbake": "downstream_uvbake.py ...", "deform": "downstream_deform.py ..."},
            "workdir_policy": "large outputs untracked",
            "determinism": "fixed threads",
        },
        "summary": {"assets_selected": 1, "assets_with_cases": 1, "cases": 1, "cases_ok": 1,
                    "cases_failed_or_partial": 0, "runs": 3, "runs_ok": 3, "skipped": 0,
                    "rigged_status": "skipped"},
        "assets": [asset_meta],
        "cases": [{
            "label": "toy@2000", "asset_id": "toy", "asset_sha256": asset["sha256"],
            "target_quads": 2000, "status": "ok",
            "reference": {"format": "obj", "converter": "native_obj", "vertices": 8, "triangles": 12},
            "remesh": {"ok": True, "argv": [], "output": {"vertices": 8, "faces": 6, "quads": 2}},
            "runs": {
                "subd": {"ok": True, "tool": "downstream_subd", "version": 1,
                         "schema": dc.SCHEMA, "warnings": [], "rows": subd_rows},
                "uvbake": {"ok": True, "tool": "downstream_uvbake", "version": 2,
                           "schema": dc.SCHEMA, "warnings": [], "rows": uv_rows},
                "deform_bend": {"ok": True, "tool": "downstream_deform", "version": 1,
                                "schema": dc.SCHEMA, "warnings": [], "rows": def_rows,
                                "scope": "synthetic-static-bend-no-skin"},
            },
        }],
        "skipped": [],
        "rigged": {"status": "skipped", "reason": "disabled", "runner": {
            "tool": "rigged_fixture", "version": 1, "script": "tools/metrics/rigged_fixture.py"},
            "poses": []},
        "warnings": [],
    }
    return doc


# --------------------------------------------------------------------------- tests

class GlbToObjTests(unittest.TestCase):
    def test_glb_reference_preserves_vertices_triangles_and_transforms(self):
        with tempfile.TemporaryDirectory() as tmp:
            glb = os.path.join(tmp, "toy.glb")
            write_tiny_glb(glb, translation=(1.0, 2.0, 3.0),
                           rotation=(0.0, 0.0, 0.7071067811865476, 0.7071067811865476))
            out = os.path.join(tmp, "ref.obj")
            stats = db.glb_to_obj(glb, out)
            self.assertEqual(stats["vertices"], 8)
            self.assertEqual(stats["triangles"], 4)
            self.assertEqual(stats["mesh_nodes"], 2)
            self.assertEqual(stats["primitives"], 2)
            self.assertEqual(stats["warnings"], [])
            self.assertEqual(db.read_obj_stats(out)["vertices"], 8)
            self.assertEqual(db.read_obj_stats(out)["triangles"], 4)
            # parse verts: node0 (translation 1,2,3) = (1,2,3),(2,2,3),(1,3,3),(2,3,3)
            # node1 = T(1,2,3) * Rz(90): (x,y)->(-y,x) then + translation
            verts = []
            with open(out, "r", encoding="utf-8") as handle:
                for line in handle:
                    if line.startswith("v "):
                        verts.append(tuple(round(float(v), 6) for v in line.split()[1:4]))
            self.assertEqual(verts[0], (1.0, 2.0, 3.0))
            self.assertEqual(verts[1], (2.0, 2.0, 3.0))
            self.assertEqual(verts[4], (1.0, 2.0, 3.0))
            self.assertEqual(verts[5], (1.0, 3.0, 3.0))
            self.assertEqual(verts[6], (0.0, 2.0, 3.0))

    def test_conversion_is_deterministic(self):
        with tempfile.TemporaryDirectory() as tmp:
            glb = os.path.join(tmp, "toy.glb")
            write_tiny_glb(glb)
            a = os.path.join(tmp, "a.obj")
            b = os.path.join(tmp, "b.obj")
            db.glb_to_obj(glb, a)
            db.glb_to_obj(glb, b)
            with open(a, "rb") as ha, open(b, "rb") as hb:
                self.assertEqual(ha.read(), hb.read())

    def test_triangle_strip_and_fan_modes(self):
        with tempfile.TemporaryDirectory() as tmp:
            glb = os.path.join(tmp, "strip.glb")
            write_tiny_glb(glb, mode=5, indices=[0, 1, 2, 3], include_uv=False)
            out = os.path.join(tmp, "strip.obj")
            stats = db.glb_to_obj(glb, out)
            self.assertEqual(stats["triangles"], 4)  # 2 nodes * 2 triangles
            glb2 = os.path.join(tmp, "fan.glb")
            write_tiny_glb(glb2, mode=6, indices=[0, 1, 2, 3], include_uv=False)
            out2 = os.path.join(tmp, "fan.obj")
            stats2 = db.glb_to_obj(glb2, out2)
            self.assertEqual(stats2["triangles"], 4)

    def test_unsupported_mode_and_native_obj_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            glb = os.path.join(tmp, "bad.glb")
            with open(glb, "wb") as handle:
                handle.write(b"not a glb")
            with self.assertRaises(ValueError):
                db.glb_to_obj(glb, os.path.join(tmp, "x.obj"))
            obj = os.path.join(tmp, "toy.obj")
            write_toy_obj(obj, with_uv=True, quads=False)
            stats = db.read_obj_stats(obj)
            self.assertEqual(stats["triangles"], 12)
            self.assertEqual(stats["quads"], 0)
            self.assertEqual(stats["uv_vertices"], 8)

    def test_manifest_validation(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "m.json")
            db.write_json(path, {"schema": 1, "assets": [
                {"asset_id": "a", "targets": [2000]}, {"asset_id": "a", "targets": [2000]}]})
            with self.assertRaises(ValueError):
                db.read_manifest(path)
            db.write_json(path, {"schema": 2, "assets": []})
            with self.assertRaises(ValueError):
                db.read_manifest(path)


class EnvelopeAndRowTests(unittest.TestCase):
    def test_summarize_envelope_rows_and_directions(self):
        directions = {
            "rms": dc.metric("metrics.rms", "lower", "ratio", 0.0, "subd", "rms"),
            "coverage": dc.metric("metrics.coverage", "higher", "ratio", 1.0, "uv", "coverage"),
        }
        env = make_envelope("downstream_subd", {"rms": 0.25, "coverage": 0.75}, directions)
        self.assertEqual(dc.validate_envelope(env), [])
        summary = db.summarize_envelope(env, "x")
        self.assertTrue(summary["ok"])
        self.assertEqual(summary["schema"], dc.SCHEMA)
        self.assertEqual(summary["tool"], "downstream_subd")
        self.assertEqual(len(summary["rows"]), 2)
        row = {r["metric"]: r for r in summary["rows"]}
        self.assertEqual(row["rms"]["value"], 0.25)
        self.assertEqual(row["rms"]["direction"], "lower")
        self.assertEqual(row["rms"]["ideal"], 0.0)
        self.assertEqual(row["rms"]["unit"], "ratio")
        self.assertNotIn("description", row["rms"])

    def test_invalid_or_failed_envelope_is_not_ok(self):
        env = {"schema": dc.SCHEMA, "tool": "downstream_subd", "version": 1, "ok": False,
               "input": {}, "parameters": {}, "metrics": {}, "definitions": {},
               "limitations": [], "directions": {}, "warnings": [],
               "error": {"code": "bad_mesh", "message": "synthetic failure"}}
        summary = db.summarize_envelope(env, "x")
        self.assertFalse(summary["ok"])
        self.assertEqual(summary["rows"], [])
        self.assertEqual(summary["error"]["code"], "bad_mesh")
        broken = dict(env)
        broken.pop("schema")
        broken["ok"] = True
        summary2 = db.summarize_envelope(broken, "x")
        self.assertFalse(summary2["ok"])
        self.assertTrue(summary2["contract_issues"])

    def test_collect_tool_meta_dedupes(self):
        directions = {"rms": dc.metric("metrics.rms", "lower", "ratio", 0.0)}
        env = make_envelope("downstream_subd", {"rms": 0.1}, directions)
        store = {}
        db.collect_tool_meta(env, store)
        db.collect_tool_meta(env, store)
        self.assertEqual(list(store), ["downstream_subd"])
        self.assertEqual(store["downstream_subd"]["version"], 1)
        self.assertEqual(store["downstream_subd"]["schema"], dc.SCHEMA)
        self.assertIn("rms", store["downstream_subd"]["directions"])
        self.assertTrue(store["downstream_subd"]["script"].endswith("downstream_subd.py"))


class CheckBaselineTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name
        self.asset_path = os.path.join(self.dir, "toy.obj")
        write_toy_obj(self.asset_path)
        self.manifest_path, asset = make_manifest(self.dir, self.asset_path)
        asset["path"] = db.display_path(self.asset_path)
        self.doc = make_synthetic_baseline(self.dir, self.manifest_path, asset)
        self.baseline_path = os.path.join(self.dir, "baseline.json")
        db.write_json(self.baseline_path, self.doc)

    def tearDown(self):
        self.tmp.cleanup()

    def run_check(self, doc=None, manifest_path=None, verify_assets=True):
        path = self.baseline_path
        if doc is not None:
            path = os.path.join(self.dir, "candidate.json")
            db.write_json(path, doc)
        return db.check_baseline(path, manifest_path=manifest_path or self.manifest_path,
                                 verify_assets=verify_assets)

    def test_valid_synthetic_baseline_passes(self):
        info = self.run_check()
        self.assertTrue(info["ok"], [c for c in info["checks"] if c["status"] == "fail"])
        self.assertEqual(info["schema"], db.CHECK_SCHEMA)
        self.assertEqual(info["summary"]["fail"], 0)
        names = {c["name"]: c for c in info["checks"]}
        self.assertEqual(names["schema"]["status"], "pass")
        self.assertEqual(names["manifest_sha256"]["status"], "pass")
        self.assertEqual(names["asset_file:toy"]["status"], "pass")
        self.assertEqual(names["no_timing_fields"]["status"], "pass")
        self.assertEqual(names["recompute_contract"]["status"], "pass")

    def test_missing_asset_file_is_skipped_and_reported(self):
        os.remove(self.asset_path)
        info = self.run_check()
        self.assertTrue(info["ok"])
        names = {c["name"]: c for c in info["checks"]}
        self.assertEqual(names["asset_file:toy"]["status"], "skip")
        self.assertIn("absent", names["asset_file:toy"]["details"])
        self.assertGreaterEqual(info["summary"]["skip"], 1)

    def test_missing_manifest_is_skipped(self):
        os.remove(self.manifest_path)
        info = self.run_check()
        self.assertTrue(info["ok"])
        names = {c["name"]: c for c in info["checks"]}
        self.assertEqual(names["manifest_file"]["status"], "skip")

    def test_tampered_asset_sha_fails(self):
        bad = copy.deepcopy(self.doc)
        bad["assets"][0]["sha256"] = "deadbeef" * 8
        info = self.run_check(bad)
        self.assertFalse(info["ok"])
        names = {c["name"]: c for c in info["checks"]}
        self.assertEqual(names["asset_manifest:toy"]["status"], "fail")
        self.assertEqual(names["asset_file:toy"]["status"], "fail")

    def test_tampered_manifest_sha_and_schema_fail(self):
        bad = copy.deepcopy(self.doc)
        bad["manifest"]["sha256"] = "0" * 64
        info = self.run_check(bad)
        self.assertFalse(info["ok"])
        self.assertEqual({c["name"]: c for c in info["checks"]}["manifest_sha256"]["status"], "fail")
        bad2 = copy.deepcopy(self.doc)
        bad2["schema"] = "wrong"
        self.assertFalse(self.run_check(bad2)["ok"])

    def test_bad_row_direction_value_and_missing_run_fail(self):
        bad = copy.deepcopy(self.doc)
        bad["cases"][0]["runs"]["subd"]["rows"][0]["direction"] = "sideways"
        self.assertFalse(self.run_check(bad)["ok"])
        bad2 = copy.deepcopy(self.doc)
        bad2["cases"][0]["runs"]["deform_bend"]["rows"][0]["value"] = None
        # None is allowed for not-applicable metrics; use a non-finite marker-like string instead
        bad2["cases"][0]["runs"]["deform_bend"]["rows"][0]["value"] = "NaN"
        self.assertFalse(self.run_check(bad2)["ok"])
        bad3 = copy.deepcopy(self.doc)
        del bad3["cases"][0]["runs"]["uvbake"]
        self.assertFalse(self.run_check(bad3)["ok"])
        bad4 = copy.deepcopy(self.doc)
        bad4["cases"][0]["runs"]["subd"]["rows"][0]["direction"] = "higher"
        # direction disagreeing with tool metadata is a failure
        self.assertFalse(self.run_check(bad4)["ok"])

    def test_missing_reproduce_metadata_fails(self):
        bad = copy.deepcopy(self.doc)
        bad["reproduce"].pop("tool_invocation")
        info = self.run_check(bad)
        self.assertFalse(info["ok"])
        self.assertEqual({c["name"]: c for c in info["checks"]}["recompute_metadata"]["status"], "fail")
        bad2 = copy.deepcopy(self.doc)
        bad2["parameters"].pop("uvbake")
        self.assertFalse(self.run_check(bad2)["ok"])

    def test_timing_fields_fail_check_and_serialization_strips_them(self):
        bad = copy.deepcopy(self.doc)
        bad["cases"][0]["runs"]["subd"]["elapsed_s"] = 12.345
        bad["cases"][0]["runs"]["uvbake"]["elapsed"] = 0.25
        bad["rigged"]["elapsed_s"] = 0.75
        bad["runtime"] = {"seconds": 3.0}
        info = self.run_check(bad)
        self.assertFalse(info["ok"])
        names = {c["name"]: c for c in info["checks"]}
        self.assertEqual(names["no_timing_fields"]["status"], "fail")
        self.assertIn("/cases/0/runs/subd/elapsed_s", names["no_timing_fields"]["details"])
        self.assertIn("/runtime", names["no_timing_fields"]["details"])
        # The serialization layer strips timing recursively and keeps metric rows/args intact.
        clean = json.loads(db.serialize_baseline(bad))
        self.assertEqual(find_timing_fields(clean), [])
        self.assertEqual(clean["cases"][0]["runs"]["subd"]["rows"],
                         bad["cases"][0]["runs"]["subd"]["rows"])
        self.assertEqual(clean["cases"][0]["runs"]["subd"]["tool"],
                         bad["cases"][0]["runs"]["subd"]["tool"])
        # _strip_runtime mutates in place and removes all nested timing keys.
        stripped = db._strip_runtime(copy.deepcopy(bad))
        self.assertEqual(find_timing_fields(stripped), [])

    def test_check_main_exit_codes(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = db.main(["--check", "--baseline", self.baseline_path,
                          "--manifest", self.manifest_path])
        self.assertEqual(rc, 0)
        self.assertIn("check summary: ok=True", out.getvalue())
        bad = copy.deepcopy(self.doc)
        bad["cases"][0]["runs"]["subd"]["rows"][0]["direction"] = "nope"
        bad_path = os.path.join(self.dir, "bad.json")
        db.write_json(bad_path, bad)
        out2 = io.StringIO()
        with contextlib.redirect_stdout(out2):
            rc2 = db.main(["--check", "--baseline", bad_path,
                           "--manifest", self.manifest_path])
        self.assertEqual(rc2, 1)

    def test_compare_cases_detects_value_direction_and_row_diffs(self):
        fresh = copy.deepcopy(self.doc["cases"][0])
        self.assertEqual(db.compare_cases(self.doc["cases"][0], fresh), [])
        changed = copy.deepcopy(fresh)
        changed["runs"]["subd"]["rows"][0]["value"] = 0.126
        self.assertTrue(any("value" in d for d in db.compare_cases(fresh, changed)))
        changed2 = copy.deepcopy(fresh)
        changed2["runs"]["subd"]["rows"][0]["direction"] = "higher"
        self.assertTrue(any("direction" in d for d in db.compare_cases(fresh, changed2)))
        changed3 = copy.deepcopy(fresh)
        changed3["runs"]["uvbake"]["rows"] = []
        self.assertTrue(any("row set" in d for d in db.compare_cases(fresh, changed3)))
        # tiny float difference within tolerance is not a difference
        changed4 = copy.deepcopy(fresh)
        changed4["runs"]["subd"]["rows"][0]["value"] = 0.125 + 1e-13
        self.assertEqual(db.compare_cases(fresh, changed4), [])


class BuildAndMarkdownTests(unittest.TestCase):
    def test_missing_asset_records_skip_without_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            absent = os.path.join(tmp, "absent.obj")
            write_toy_obj(absent)
            manifest_path, asset = make_manifest(tmp, absent)
            os.remove(absent)  # manifest now references a missing asset
            # manifest references a file that does not exist
            doc, timing = db.build_baseline(manifest_path, bin_path=os.path.join(tmp, "no-cli"),
                                            workdir=os.path.join(tmp, "work"), include_rigged=False)
            self.assertEqual(doc["schema"], db.BASELINE_SCHEMA)
            self.assertEqual(doc["cases"], [])
            self.assertEqual(len(doc["skipped"]), 1)
            self.assertEqual(doc["skipped"][0]["stage"], "asset")
            self.assertIn("absent", doc["skipped"][0]["reason"])
            self.assertNotIn("runtime", doc)
            # deterministic across two runs
            doc2, _ = db.build_baseline(manifest_path, bin_path=os.path.join(tmp, "no-cli"),
                                        workdir=os.path.join(tmp, "work"), include_rigged=False)
            self.assertEqual(db.serialize_baseline(doc), db.serialize_baseline(doc2))

    def test_manifest_sha_mismatch_is_skipped(self):
        with tempfile.TemporaryDirectory() as tmp:
            asset_path = os.path.join(tmp, "toy.obj")
            write_toy_obj(asset_path)
            manifest_path, asset = make_manifest(tmp, asset_path)
            asset["sha256"] = "bad" * 21 + "0"
            db.write_json(manifest_path, db.read_json(manifest_path) | {"assets": [asset]})
            doc, _ = db.build_baseline(manifest_path, bin_path=os.path.join(tmp, "no-cli"),
                                       workdir=os.path.join(tmp, "work"), include_rigged=False)
            self.assertEqual(doc["cases"], [])
            self.assertEqual(doc["skipped"][0]["stage"], "asset")
            self.assertIn("sha256 mismatch", doc["skipped"][0]["reason"])

    def test_render_markdown_is_deterministic_and_has_required_sections(self):
        with tempfile.TemporaryDirectory() as tmp:
            asset_path = os.path.join(tmp, "toy.obj")
            write_toy_obj(asset_path)
            manifest_path, asset = make_manifest(tmp, asset_path)
            doc = make_synthetic_baseline(tmp, manifest_path, asset)
            md1 = db.render_markdown(doc)
            md2 = db.render_markdown(copy.deepcopy(doc))
            self.assertEqual(md1, md2)
            for needle in ("#261 Downstream Real-Asset Baseline", "Provenance and fixed parameters",
                           "Asset inventory", "Case highlights", "Limitations",
                           "Reproduce and check", asset["sha256"], "lower is better",
                           "ideal=1", "Static synthetic bend"):
                self.assertIn(needle, md1)
            self.assertEqual(db.serialize_baseline(doc), db.serialize_baseline(copy.deepcopy(doc)))

    def test_parse_csv_and_display_path(self):
        self.assertEqual(db._parse_csv("a,b, a"), ["a", "b"])
        self.assertEqual(db._parse_csv(["x,y", "z"]), ["x", "y", "z"])
        self.assertEqual(db.display_path(os.path.join(ROOT, "tools", "metrics")), "tools/metrics")


class SchedulingFilteringProfileTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name
        self.manifest_path, self.assets = write_multi_asset_manifest(self.dir, QUICK_TEST_SPECS)
        self.workdir = os.path.join(self.dir, "work")

    def tearDown(self):
        self.tmp.cleanup()

    def test_tool_level_scheduling_is_parallel_and_deterministic(self):
        subset = ["brass_vase_03", "Drill_01", "bench_vice_01"]
        with FakePipeline(delay=0.03) as serial:
            doc1, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, jobs=1, only_filter=subset)
        with FakePipeline(delay=0.03) as parallel:
            doc4, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, jobs=4, only_filter=subset)
        self.assertEqual(db.serialize_baseline(doc1), db.serialize_baseline(doc4))
        self.assertEqual([c["label"] for c in doc4["cases"]],
                         ["brass_vase_03@2000", "Drill_01@2000", "bench_vice_01@2000"])
        self.assertEqual(serial.max_active, {"cli": 1, "tool": 1})
        self.assertGreaterEqual(parallel.max_active["cli"], 2)
        self.assertGreaterEqual(parallel.max_active["tool"], 2)
        # All CLI remesh jobs complete before any tool subtask starts.
        last_cli_end = max(i for i, (action, kind) in enumerate(parallel.events)
                           if kind == "cli" and action == "end")
        first_tool_start = min(i for i, (action, kind) in enumerate(parallel.events)
                               if kind == "tool" and action == "start")
        self.assertGreater(first_tool_start, last_cli_end)

    def test_failure_and_timeout_semantics_preserved(self):
        with FakePipeline(fail_remesh_ids={"Drill_01"},
                          fail_tool_labels={"brass_vase_03@2000:subd"}) as fp:
            doc, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, jobs=4, category_filter=["hard-surface"])
        by_label = {c["label"]: c for c in doc["cases"]}
        self.assertEqual(by_label["brass_vase_03@2000"]["status"], "partial")
        self.assertFalse(by_label["brass_vase_03@2000"]["runs"]["subd"]["ok"])
        self.assertTrue(by_label["brass_vase_03@2000"]["runs"]["uvbake"]["ok"])
        self.assertEqual(by_label["Drill_01@2000"]["status"], "failed")
        self.assertEqual(by_label["Drill_01@2000"]["runs"], {})
        self.assertIsNone(by_label["Drill_01@2000"]["remesh"]["returncode"])
        self.assertTrue(by_label["Drill_01@2000"]["remesh"]["timed_out"])
        stages = {(s["asset_id"], s["stage"]) for s in doc["skipped"]}
        self.assertIn(("Drill_01", "remesh"), stages)
        self.assertIn(("brass_vase_03", "subd"), stages)
        first_subd_args = [args for script, args in fp.calls if script == "downstream_subd.py"][0]
        self.assertTrue(first_subd_args[0].endswith("remesh.obj"))
        # No tool subtasks were dispatched for the failed remesh case.
        tool_case_calls = [c for c in fp.calls if c[0] != "remesh"]
        self.assertEqual(len(tool_case_calls), 3)
        self.assertFalse(any("Drill_01" in str(c) for c in tool_case_calls))

    def test_only_category_and_targets_filters_recorded(self):
        with FakePipeline():
            only_doc, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, only_filter=["brass_vase_03"], targets_filter="2000")
        self.assertEqual([a["asset_id"] for a in only_doc["assets"]], ["brass_vase_03"])
        self.assertEqual([c["label"] for c in only_doc["cases"]], ["brass_vase_03@2000"])
        self.assertEqual(only_doc["filter"], {
            "assets": [], "only": ["brass_vase_03"], "category": [], "targets": [2000],
            "profile": "full", "selected_assets": ["brass_vase_03"],
            "selected_cases": ["brass_vase_03@2000"],
        })
        md = db.render_markdown(only_doc)
        self.assertIn("## Profile and selection", md)
        self.assertIn("only=`brass_vase_03`", md)
        self.assertIn("brass_vase_03@2000", md)

        with FakePipeline():
            cat_doc, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, category_filter=["organic", "open-shell"])
        self.assertEqual([a["asset_id"] for a in cat_doc["assets"]],
                         ["carved_wooden_elephant", "bronze_shark_statue", "fern_02"])
        self.assertEqual([c["label"] for c in cat_doc["cases"]], [
            "carved_wooden_elephant@2000", "bronze_shark_statue@2000",
            "bronze_shark_statue@6000", "fern_02@2000", "fern_02@6000"])
        self.assertEqual(cat_doc["filter"]["category"], ["organic", "open-shell"])

        with FakePipeline():
            target_doc, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, targets_filter="2000")
        self.assertEqual(len(target_doc["assets"]), 7)
        self.assertEqual([c["label"] for c in target_doc["cases"]],
                         [a["asset_id"] + "@2000" for a in self.assets])
        self.assertEqual(target_doc["filter"]["targets"], [2000])

    def test_unknown_or_empty_selection_errors_exit_2(self):
        with self.assertRaises(ValueError) as ctx:
            db.build_baseline(self.manifest_path, bin_path="x", workdir=self.workdir,
                              include_rigged=False, only_filter=["does_not_exist"])
        self.assertIn("unknown asset id", str(ctx.exception))
        with self.assertRaises(ValueError) as ctx2:
            db.build_baseline(self.manifest_path, bin_path="x", workdir=self.workdir,
                              include_rigged=False, category_filter=["no-such-category"])
        self.assertIn("unknown category", str(ctx2.exception))
        with self.assertRaises(ValueError) as ctx3:
            db.build_baseline(self.manifest_path, bin_path="x", workdir=self.workdir,
                              include_rigged=False, category_filter=["open-shell"], targets_filter="9999")
        self.assertIn("selection matched no assets", str(ctx3.exception))

        out_json = os.path.join(self.dir, "should_not_exist.json")
        out_md = os.path.join(self.dir, "should_not_exist.md")
        base = ["--manifest", self.manifest_path, "--bin", os.path.join(self.dir, "no-cli"),
                "--workdir", self.workdir, "--out-json", out_json, "--out-md", out_md,
                "--no-rigged", "--quiet"]
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = db.main(base + ["--only", "does_not_exist"])
        self.assertEqual(rc, 2)
        self.assertIn("unknown asset id", err.getvalue())
        self.assertFalse(os.path.exists(out_json))
        err2 = io.StringIO()
        with contextlib.redirect_stderr(err2):
            rc2 = db.main(base + ["--category", "open-shell", "--targets", "9999"])
        self.assertEqual(rc2, 2)
        self.assertIn("selection matched no assets", err2.getvalue())
        err3 = io.StringIO()
        with contextlib.redirect_stderr(err3):
            rc3 = db.main(base + ["--category", "bogus"])
        self.assertEqual(rc3, 2)
        self.assertIn("unknown category", err3.getvalue())

    def test_quick_profile_curated_and_full_default_unchanged(self):
        with FakePipeline() as fp_quick:
            quick, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=os.path.join(self.dir, "quick"),
                include_rigged=False, profile="quick", jobs=1)
        self.assertEqual(quick.get("profile"), "quick")
        self.assertEqual(quick["parameters"]["profile"], "quick")
        self.assertEqual(quick["parameters"]["subd"]["samples"], 1024)
        self.assertNotIn("filter", quick)
        quick_ids = [a["asset_id"] for a in quick["assets"]]
        self.assertEqual(quick_ids, list(db.QUICK_ASSETS))
        self.assertNotIn("Camera_01", quick_ids)
        self.assertEqual({a["category"] for a in quick["assets"]},
                         {"hard-surface", "multi-mesh", "organic", "open-shell"})
        self.assertTrue(any(c["target_quads"] == 2000 for c in quick["cases"]))
        self.assertEqual(len(quick["cases"]), 8)
        self.assertIn("quick", quick["limitations"][-1])
        self.assertIn("not a full baseline pass condition", quick["limitations"][-1])
        subd_calls = [args for script, args in fp_quick.calls if script == "downstream_subd.py"]
        self.assertEqual(len(subd_calls), 8)
        for args in subd_calls:
            self.assertIn("--samples", args)
            self.assertEqual(args[args.index("--samples") + 1], "1024")
        quick_md = db.render_markdown(quick)
        self.assertIn("- profile: `quick`", quick_md)
        self.assertIn("not a full baseline pass condition", quick_md)
        self.assertIn("--samples 1024", quick["reproduce"]["tool_invocation"]["subd"])
        self.assertIn("--reference-cache-dir <workdir>/subd-ref-cache",
                      quick["reproduce"]["tool_invocation"]["subd"])
        self.assertIn("--profile quick", quick["reproduce"]["command"])

        with FakePipeline() as fp_full:
            full_default, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, jobs=1)
            full_explicit, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, jobs=1, profile="full")
        self.assertEqual(db.serialize_baseline(full_default), db.serialize_baseline(full_explicit))
        self.assertNotIn("profile", full_default)
        self.assertNotIn("filter", full_default)
        self.assertNotIn("profile", full_default["parameters"])
        self.assertNotIn("samples", full_default["parameters"]["subd"])
        self.assertEqual(len(full_default["assets"]), 7)
        self.assertEqual(len(full_default["cases"]), 10)
        full_subd_calls = [args for script, args in fp_full.calls if script == "downstream_subd.py"]
        self.assertEqual(len(full_subd_calls), 20)  # default + explicit full runs
        self.assertTrue(all("--samples" not in args for args in full_subd_calls))
        self.assertEqual(full_default["reproduce"]["command"],
                         "python tools/metrics/downstream_baseline.py --manifest %s --out-json %s --out-md %s"
                         % (db.display_path(self.manifest_path), db.display_path(db.DEFAULT_OUT_JSON),
                            db.display_path(db.DEFAULT_OUT_MD)))
        self.assertEqual(
            full_default["reproduce"]["tool_invocation"]["subd"],
            "python tools/metrics/downstream_subd.py <remesh.obj> --reference <reference.obj> "
            "--max-level 2 --non-quad-policy skip --reference-cache-dir <workdir>/subd-ref-cache "
            "--json <subd.json>")
        # Default full output keeps the pre-cache schema/structure: no new top-level or
        # parameters.subd keys, and no temporary absolute cache path recorded.
        self.assertEqual(set(full_default.keys()), {
            "schema", "generated_by", "manifest", "cli", "parameters", "tools",
            "definitions", "limitations", "reproduce", "summary", "assets", "cases",
            "skipped", "rigged", "warnings"})
        self.assertEqual(set(full_default["parameters"]["subd"].keys()), {
            "max_level", "non_quad_policy", "reference", "non_quad_policy_note"})
        self.assertTrue(all("--reference-cache-dir" in args for args in full_subd_calls))
        temp_cache = os.path.join(self.workdir, "subd-ref-cache")
        self.assertNotIn(temp_cache, db.serialize_baseline(full_default))
        self.assertNotIn(db.display_path(temp_cache), db.serialize_baseline(full_default))
        self.assertNotIn("Profile and selection", db.render_markdown(full_default))

    def test_subd_cache_dir_reuse_serialisation_and_sanitised_argv(self):
        workdir = os.path.join(self.dir, "cache_work")
        with FakePipeline(delay=0.03) as fp:
            doc, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=workdir,
                include_rigged=False, jobs=4, only_filter=["bronze_shark_statue"])
        self.assertEqual([c["label"] for c in doc["cases"]],
                         ["bronze_shark_statue@2000", "bronze_shark_statue@6000"])
        expected_cache = os.path.join(workdir, "subd-ref-cache")
        subd_calls = [args for script, args in fp.calls if script == "downstream_subd.py"]
        self.assertEqual(len(subd_calls), 2)
        for args in subd_calls:
            self.assertIn("--reference-cache-dir", args)
            self.assertEqual(args[args.index("--reference-cache-dir") + 1], expected_cache)
        self.assertEqual(fp.subd_cache_dirs, [expected_cache, expected_cache])
        # Same asset/same reference: first subd builds the cache, second hits it.
        self.assertEqual(fp.subd_cache_events, ["miss", "hit"])
        # subd for the same asset is serialised so the cache is reusable even with --jobs 4
        self.assertEqual(fp.max_subd_per_asset.get("bronze_shark_statue"), 1)
        # Recorded argv and reproduction metadata use the stable placeholder only.
        serialized = db.serialize_baseline(doc)
        self.assertNotIn(expected_cache, serialized)
        self.assertIn("--reference-cache-dir <workdir>/subd-ref-cache", serialized)
        for case in doc["cases"]:
            self.assertIn("<workdir>/subd-ref-cache", case["runs"]["subd"]["argv"])
        self.assertIn("--reference-cache-dir <workdir>/subd-ref-cache",
                      doc["reproduce"]["tool_invocation"]["subd"])

    def test_variable_elapsed_is_stripped_and_output_bytes_stable_across_jobs(self):
        subset = ["brass_vase_03", "Drill_01", "bench_vice_01"]
        with FakePipeline(delay=0.01, variable_elapsed=True) as serial:
            doc1, timing1 = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, jobs=1, only_filter=subset)
        with FakePipeline(delay=0.01, variable_elapsed=True) as parallel:
            doc4, timing4 = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False, jobs=4, only_filter=subset)
        # The fake workers really return varying elapsed values (not a fixed 0.01 constant).
        self.assertGreater(len(set(serial.elapsed_values)), 1)
        self.assertGreater(len(set(parallel.elapsed_values)), 1)
        self.assertTrue(all(v != 0.01 for v in serial.elapsed_values))
        self.assertEqual(find_timing_fields(doc1), [])
        self.assertEqual(find_timing_fields(doc4), [])
        self.assertNotIn("runtime", doc1)
        self.assertEqual(db.serialize_baseline(doc1), db.serialize_baseline(doc4))
        self.assertNotIn("elapsed_s", db.serialize_baseline(doc1))
        # Progress/timing is still collected and returned separately for stdout.
        self.assertIn("subd", timing1)
        self.assertIn("wall", timing1)
        self.assertGreater(timing4.get("wall", 0.0), 0.0)
        # Injecting timing fields at arbitrary depths is scrubbed recursively on serialization.
        injected = copy.deepcopy(doc1)
        injected["cases"][0]["runs"]["subd"]["elapsed_s"] = 777.0
        injected["cases"][0]["runs"]["uvbake"]["duration_s"] = 3.5
        injected["rigged"]["elapsed_s"] = 2.0
        injected["runtime"] = {"seconds": 9.5}
        clean = json.loads(db.serialize_baseline(injected))
        self.assertEqual(find_timing_fields(clean), [])
        self.assertEqual(clean["cases"][0]["runs"]["subd"]["rows"],
                         doc1["cases"][0]["runs"]["subd"]["rows"])
        self.assertEqual(clean["summary"], doc1["summary"])

    def test_quick_combines_with_only_filter(self):
        with FakePipeline():
            doc, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=os.path.join(self.dir, "quick_only"),
                include_rigged=False, profile="quick", only_filter=["brass_vase_03"])
        self.assertEqual(doc["profile"], "quick")
        self.assertEqual([a["asset_id"] for a in doc["assets"]], ["brass_vase_03"])
        self.assertEqual(doc["filter"]["only"], ["brass_vase_03"])
        self.assertEqual(doc["filter"]["profile"], "quick")

    def test_quick_check_is_recognised_and_marked_not_full(self):
        with FakePipeline():
            quick, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=os.path.join(self.dir, "quick_chk"),
                include_rigged=False, profile="quick")
            full, _ = db.build_baseline(
                self.manifest_path, bin_path="x", workdir=self.workdir,
                include_rigged=False)
        quick_path = os.path.join(self.dir, "quick_baseline.json")
        db.write_json(quick_path, quick)
        info = db.check_baseline(quick_path, manifest_path=self.manifest_path, verify_assets=True)
        self.assertTrue(info["ok"], [c for c in info["checks"] if c["status"] == "fail"])
        self.assertEqual(info["profile"], "quick")
        self.assertFalse(info["full_baseline"])
        self.assertIn("not a full baseline", info["note"])
        names = {c["name"]: c for c in info["checks"]}
        self.assertEqual(names["profile"]["status"], "pass")
        self.assertIn("not a full baseline pass condition", names["profile"]["details"])
        self.assertEqual(names["cases_and_rows"]["status"], "pass")
        # quick doc missing quick metadata fails the profile check
        bad = copy.deepcopy(quick)
        bad["parameters"].pop("profile")
        bad_path = os.path.join(self.dir, "bad_quick.json")
        db.write_json(bad_path, bad)
        info_bad = db.check_baseline(bad_path, manifest_path=self.manifest_path, verify_assets=False)
        self.assertFalse(info_bad["ok"])
        self.assertEqual({c["name"]: c for c in info_bad["checks"]}["profile"]["status"], "fail")

        full_path = os.path.join(self.dir, "full_baseline.json")
        db.write_json(full_path, full)
        info_full = db.check_baseline(full_path, manifest_path=self.manifest_path, verify_assets=True)
        self.assertTrue(info_full["ok"], [c for c in info_full["checks"] if c["status"] == "fail"])
        self.assertEqual(info_full["profile"], "full")
        self.assertTrue(info_full["full_baseline"])
        self.assertEqual({c["name"]: c for c in info_full["checks"]}["profile"]["details"],
                         "full baseline profile")

    def test_quick_main_default_outputs_stay_out_of_tracked_baseline(self):
        tracked_json = db.resolve_path(db.DEFAULT_OUT_JSON)
        tracked_md = db.resolve_path(db.DEFAULT_OUT_MD)
        before = {}
        for path in (tracked_json, tracked_md):
            if os.path.isfile(path):
                with open(path, "rb") as handle:
                    before[path] = handle.read()
        quick_work = os.path.join(self.dir, "quick_main")
        with FakePipeline():
            with contextlib.redirect_stdout(io.StringIO()):
                rc = db.main(["--profile", "quick", "--manifest", self.manifest_path,
                              "--bin", "x", "--workdir", quick_work, "--no-rigged", "--quiet", "--jobs", "2"])
        self.assertEqual(rc, 0)
        q_json = os.path.join(quick_work, db.QUICK_OUT_JSON_NAME)
        q_md = os.path.join(quick_work, db.QUICK_OUT_MD_NAME)
        self.assertTrue(os.path.isfile(q_json))
        self.assertTrue(os.path.isfile(q_md))
        with open(q_json, "r", encoding="utf-8") as handle:
            loaded = json.load(handle)
        self.assertEqual(loaded["profile"], "quick")
        with open(q_md, "r", encoding="utf-8") as handle:
            self.assertIn("- profile: `quick`", handle.read())
        for path, data in before.items():
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), data, "quick profile must not overwrite tracked baseline")

        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc_check = db.main(["--check", "--baseline", q_json,
                                "--manifest", self.manifest_path, "--workdir", quick_work])
        self.assertEqual(rc_check, 0)
        self.assertIn("profile=quick full_baseline=False", out.getvalue())

        err = io.StringIO()
        with FakePipeline():
            with contextlib.redirect_stderr(err):
                rc_bad = db.main(["--profile", "quick", "--manifest", self.manifest_path,
                                  "--bin", "x", "--workdir", quick_work,
                                  "--out-json", db.DEFAULT_OUT_JSON, "--no-rigged", "--quiet"])
        self.assertEqual(rc_bad, 2)
        self.assertIn("refuses to write the tracked full baseline path", err.getvalue())
        for path, data in before.items():
            with open(path, "rb") as handle:
                self.assertEqual(handle.read(), data)


@unittest.skipUnless(
    os.environ.get("AUTOREMESHER_BIN") and os.path.isfile(os.environ.get("AUTOREMESHER_BIN", "")),
    "AUTOREMESHER_BIN not set to an existing CLI binary; real CLI integration skipped")
class RealCliIntegrationTests(unittest.TestCase):
    def test_synthetic_asset_end_to_end_and_recompute(self):
        bin_path = os.environ["AUTOREMESHER_BIN"]
        with tempfile.TemporaryDirectory() as tmp:
            asset_path = os.path.join(tmp, "torus.obj")
            write_torus_obj(asset_path)
            manifest_path, asset = make_manifest(tmp, asset_path, asset_id="torus", targets=(200,))
            asset["path"] = db.display_path(asset_path)
            asset["triangles"] = 24 * 12 * 2
            db.write_json(manifest_path, db.read_json(manifest_path) | {"assets": [asset]})
            workdir = os.path.join(tmp, "work")
            doc, timing = db.build_baseline(
                manifest_path, bin_path=bin_path, workdir=workdir, include_rigged=True,
                rigged_fixture=os.path.join(ROOT, "audit", "fixtures", "skinned_multi_material.glb"),
                rigged_target_quads=200, timeout=120)
            self.assertEqual(doc["summary"]["cases"], 1)
            self.assertEqual(doc["summary"]["cases_ok"], 1, doc["skipped"])
            case = doc["cases"][0]
            self.assertEqual(case["status"], "ok")
            for key in ("subd", "uvbake", "deform_bend"):
                self.assertTrue(case["runs"][key]["ok"], case["runs"][key].get("error"))
                self.assertEqual(case["runs"][key]["schema"], dc.SCHEMA)
                self.assertTrue(case["runs"][key]["rows"])
            self.assertIn(doc["rigged"]["status"], ("ok", "skipped", "failed", "partial"))
            baseline_path = os.path.join(tmp, "baseline.json")
            db.write_json(baseline_path, doc)
            info = db.check_baseline(baseline_path, manifest_path=manifest_path,
                                     recompute_assets=["torus"], bin_path=bin_path,
                                     workdir=os.path.join(tmp, "recompute"), timeout=120)
            self.assertTrue(info["ok"], [c for c in info["checks"] if c["status"] == "fail"])
            self.assertEqual(info["recompute"]["cases"][0]["status"], "pass")
            # markdown renders without timing fields
            md = db.render_markdown(doc)
            self.assertIn("torus@200", md)


if __name__ == "__main__":
    args = sys.argv[1:]
    if "--bin" in args:
        idx = args.index("--bin")
        if idx + 1 >= len(args):
            sys.stderr.write("--bin requires a path\n")
            sys.exit(2)
        os.environ["AUTOREMESHER_BIN"] = args[idx + 1]
        del args[idx: idx + 2]
    unittest.main(argv=[sys.argv[0]] + args)
