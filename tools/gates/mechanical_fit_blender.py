#!/usr/bin/env python3
"""Measure the written mesh, not generator faces or the CLI's quality estimates."""

import json
import math
from pathlib import Path
import sys

import bpy
from mathutils import Vector
from mathutils.bvhtree import BVHTree

PARTS = ("base", "cover")
UP = Vector((0, 0, 1))


def read_parts(path):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    if "FINISHED" not in bpy.ops.import_scene.gltf(filepath=str(path)):
        raise ValueError(f"failed to import {path.name}")
    objects = {ob.name: ob for ob in bpy.context.scene.objects if ob.type == "MESH"}
    if set(objects) != set(PARTS):
        raise ValueError(f"expected exactly base and cover mesh nodes, got {sorted(objects)}")
    result = {}
    for part in PARTS:
        ob = objects[part]
        ob.data.calc_loop_triangles()
        faces = [tuple(f.vertices) for f in ob.data.loop_triangles]
        points = [tuple(ob.matrix_world @ p.co) for p in ob.data.vertices]
        used = sorted({idx for f in faces for idx in f})
        if not used or not all(math.isfinite(v) for idx in used for v in points[idx]):
            raise ValueError(f"empty or nonfinite mesh node: {part}")
        remap = {old: new for new, old in enumerate(used)}
        result[part] = ([points[idx] for idx in used], [tuple(remap[i] for i in face) for face in faces])
    return result


def extents(points):
    return [[1000 * min(col), 1000 * max(col)] for col in zip(*points)]


def tree(part):
    return BVHTree.FromPolygons(*part, all_triangles=True)


def cast_z(bvh, xy, z0, z1):
    return bvh.ray_cast(Vector((*xy, z0)), UP if z1 > z0 else -UP, abs(z1 - z0))[0]


def ray_report(trees, channel, span, rays, should_hit):
    checks = [tuple((cast_z(trees[p], xy, *span) is not None) == should_hit for p in PARTS)
              for xy in channel[rays]]
    return {"passed": sum(all(row) for row in checks), "total": len(checks),
            "byPart": {p: sum(row[i] for row in checks) for i, p in enumerate(PARTS)}}


def pose_report(base, cover, pose, gap):
    points, faces = cover
    sign = -1 if pose["reverse"] else 1
    transformed = [(sign * x + pose["dx"], sign * y, z + pose["dz"]) for x, y, z in points]
    mover = tree((transformed, faces))
    pairs = base.overlap(mover)
    row = {"name": pose["name"], "expectedOverlap": pose["expectedOverlap"],
           "actualOverlap": bool(pairs), "intersectingPairs": len(pairs)}
    if not pose["expectedOverlap"]:
        values = []
        for xy in gap["xy"]:
            top = cast_z(base, xy, 0.008, -0.006)
            bottom = cast_z(mover, xy, -0.006, 0.008)
            if top is not None and bottom is not None:
                values.append(1000 * (bottom.z - top.z))
        low, high = gap["range"]
        row["deckGapMm"] = {"min": min(values) if values else None, "max": max(values) if values else None,
                           "samples": len(values), "expectedSamples": len(gap["xy"]),
                           "passed": len(values) == len(gap["xy"]) and all(low <= x <= high for x in values)}
    return row


def measure(path, spec):
    parts = read_parts(path)
    trees = {p: tree(parts[p]) for p in PARTS}
    channels = [
        {"id": c["id"],
         "throughRayHits": ray_report(trees, c, spec["segmentZ"], "innerRays", False),
         "wallRayHits": ray_report(trees, c, spec["segmentZ"], "wallRays", True)}
        for c in spec["channels"]
    ]
    totals = {key: {k: sum(c[key][k] for c in channels) for k in ("passed", "total")}
              for key in ("throughRayHits", "wallRayHits")}
    poses = [pose_report(trees["base"], parts["cover"], p, spec["deckGapMm"]) for p in spec["poses"]]
    failures = [key for key, count in totals.items() if count["passed"] != count["total"]]
    failures.extend(f"pose:{p['name']}" for p in poses if p["actualOverlap"] != p["expectedOverlap"])
    failures.extend(f"gap:{p['name']}" for p in poses if "deckGapMm" in p and not p["deckGapMm"]["passed"])
    return {**totals, "channels": channels, "poses": poses, "failures": failures,
            "boundsMm": {p: extents(parts[p][0]) for p in PARTS},
            "importedTriangles": {p: len(parts[p][1]) for p in PARTS}}


def main():
    args = sys.argv[sys.argv.index("--") + 1:]
    query, response = map(Path, args)
    request = json.loads(query.read_text(encoding="utf-8"))
    results = {name: measure(Path(path), request["probes"]) for name, path in request["inputs"].items()}
    response.write_text(json.dumps({"blender": bpy.app.version_string, "cases": results},
                                   allow_nan=False, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
