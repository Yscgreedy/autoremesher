#!/usr/bin/env python3
"""Diagnostic only: remesh an independent four-port plate, optionally compare cap-stage OBJs.

    python tools/fixtures/cap_passage_witness.py --bin PATH --work-dir NEW_DIRECTORY
    # Optional: --before-cap before.obj --after-cap after.obj
Snapshots must use unchanged fixture coordinates and positive OBJ triangle/quad indices.
A blocked sample is not proof a passage disappeared; a clear one is not proof of topology.
"""

import argparse
import hashlib
import json
import math
import os
import subprocess
from pathlib import Path


def make_plate(path):
    def occupied(x, y):
        return 0 <= x < 5 and 0 <= y < 5 and not (x % 2 and y % 2)

    def vertex(x, y, layer):
        return (layer * 6 + y) * 6 + x + 1

    lines = [f"v {x} {y} {layer * 0.22}"
             for layer in range(2) for y in range(6) for x in range(6)]

    def quad(a, b, c, d):
        lines.extend((f"f {a} {b} {c}", f"f {a} {c} {d}"))

    for y in range(5):
        for x in range(5):
            if not occupied(x, y):
                continue
            ring = ((x, y), (x + 1, y), (x + 1, y + 1), (x, y + 1))
            top = [vertex(a, b, 1) for a, b in ring]
            bottom = [vertex(a, b, 0) for a, b in ring]
            quad(*top)
            quad(*reversed(bottom))
            for i, neighbor in enumerate(((x, y - 1), (x + 1, y), (x, y + 1), (x - 1, y))):
                if not occupied(*neighbor):
                    j = (i + 1) % 4
                    quad(top[j], top[i], bottom[i], bottom[j])
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def sample_hits(path, points):
    vertices, triangles = [], []
    for line_number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        fields = line.split("#", 1)[0].split()
        if not fields:
            continue
        try:
            if fields[0] == "v":
                if len(fields) != 4:
                    raise ValueError("vertex must have exactly three coordinates")
                vertex = tuple(map(float, fields[1:]))
                if not all(map(math.isfinite, vertex)):
                    raise ValueError("vertex coordinates must be finite")
                vertices.append(vertex)
            elif fields[0] == "f":
                if len(fields) not in (4, 5):
                    raise ValueError("only triangular and quadrilateral faces are supported")
                face = [int(corner.split("/", 1)[0]) for corner in fields[1:]]
                if any(i < 1 or i > len(vertices) for i in face):
                    raise ValueError("face must use existing positive one-based vertex indices")
                face = [i - 1 for i in face]
                if len(set(face)) != len(face):
                    raise ValueError("face has repeated vertex indices")
                triangles.extend((face[0], face[i], face[i + 1]) for i in range(1, len(face) - 1))
        except ValueError as error:
            raise ValueError(f"{path.name}:{line_number}: {error}") from error
    if not vertices or not triangles:
        raise ValueError(f"missing triangles in {path.name}")

    def hits(x, y):
        for ia, ib, ic in triangles:
            a, b, c = (vertices[i] for i in (ia, ib, ic))
            bx, by = b[0] - a[0], b[1] - a[1]
            cx, cy = c[0] - a[0], c[1] - a[1]
            x0, y0 = x - a[0], y - a[1]
            determinant = bx * cy - by * cx
            if abs(determinant) <= 1e-10:
                continue
            u, v = (x0 * cy - y0 * cx) / determinant, (bx * y0 - by * x0) / determinant
            z = a[2] + u * (b[2] - a[2]) + v * (c[2] - a[2])
            if u >= -1e-7 and v >= -1e-7 and u + v <= 1 + 1e-7 and -1 <= z <= 1:
                return True
        return False

    return [hits(*point) for point in points]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True, help="new directory for generated local artifacts")
    parser.add_argument("--before-cap", type=Path)
    parser.add_argument("--after-cap", type=Path)
    args = parser.parse_args()
    if (args.before_cap is None) != (args.after_cap is None):
        parser.error("both cap snapshots are required for stage comparison")
    overrides = sorted(name for name in os.environ if name.startswith("AR_") or name == "AUTO_REMESH_PROFILE")
    if overrides:
        parser.error("remove AutoRemesher environment overrides before reproducing defaults: " + ", ".join(overrides))
    binary = args.bin.resolve(strict=True)
    with binary.open("rb") as file:
        binary_sha256 = hashlib.file_digest(file, "sha256").hexdigest()
    ports = [(x + 0.5 + a, y + 0.5 + b) for y in (1, 3) for x in (1, 3)
             for a, b in ((0, 0), (-0.2, 0), (0.2, 0), (0, -0.2), (0, 0.2))]
    offsets = (0.2, 0.35, 0.5, 0.65, 0.8)
    solid = [(x + a, y + b) for y in range(5) for x in range(5) if not (x % 2 and y % 2)
             for a in offsets for b in offsets]
    args.work_dir.mkdir()
    source, output = (args.work_dir / name for name in ("plate.obj", "remeshed.obj"))
    make_plate(source)
    if any(sample_hits(source, ports)) or not all(sample_hits(source, solid)):
        raise RuntimeError("procedural fixture labeled a source ray incorrectly")
    flags = ["--target-quads", "180", "--threads", "4", "--json"]
    run = subprocess.run([str(binary), "--input", str(source), "--output", str(output), *flags],
                         capture_output=True, text=True, check=True, timeout=30)
    with binary.open("rb") as file:
        if hashlib.file_digest(file, "sha256").hexdigest() != binary_sha256:
            raise RuntimeError("CLI binary changed while the diagnostic ran")
    result = next(event for line in run.stdout.splitlines()
                  if (event := json.loads(line)).get("type") == "result")
    topology = result["topology"]
    baseline = topology["input"]
    if (not baseline["genusWellDefined"] or baseline["genus"] != 4 or baseline["components"] != 1
            or baseline["boundaryEdges"] != 0 or baseline["nonManifoldEdges"] != 0):
        raise RuntimeError("procedural source topology differs from the labeled closed genus-four plate")
    report = {"native_cli": {"binary_sha256": binary_sha256, "flags": flags,
                             "build": result["build"], "run_config": result["runConfig"],
                             "effective_parameters": result["effective_params"]},
              "port_samples": len(ports), "solid_samples": len(solid), "target_quads": 180,
              "output_quads": result["quads"], "input_topology": baseline, "output_topology": topology["exported"],
              "output_blocked_port_rays": sum(sample_hits(output, ports)),
              "output_missing_solid_rays": sum(not hit for hit in sample_hits(output, solid)),
              "cap_stage_comparison": "not provided"}
    if args.before_cap is not None:
        pre_port, post_port = (sample_hits(p, ports) for p in (args.before_cap, args.after_cap))
        pre_solid, post_solid = (sample_hits(p, solid) for p in (args.before_cap, args.after_cap))
        report["cap_stage_comparison"] = {
            "source": "caller-provided fixture stage OBJs; stage provenance not validated",
            "newly_blocked_port_rays": sum(not a and b for a, b in zip(pre_port, post_port)),
            "restored_solid_rays": sum(not a and b for a, b in zip(pre_solid, post_solid)),
        }
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
