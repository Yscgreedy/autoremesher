#!/usr/bin/env python3
"""Synthetic two-part mechanical-fit acceptance (#349). Exit 1 on a failed invariant."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

from mechanical_fit_fixture import PARTS, probe_spec, write_fixture

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE.parent))
from glb_quads import accessor_values, read_glb  # noqa: E402

DEFAULT_EXECUTABLE = ROOT / "build" / "cli" / "dist" / ("autoremesher.exe" if os.name == "nt" else "autoremesher")
MODES = {
    "default": (),
    "weld": ("--weld-input-tolerance", "0.000001"),
    "weld-hard-surface": ("--weld-input-tolerance", "0.000001", "--preset", "hard-surface"),
}
CONTROLS = {
    "blocked": "throughRayHits",
    "missing-wall": "wallRayHits",
    "jammed": "pose:slide-0mm",
    "tight-clearance": "gap:slide-0mm",
    "reversible": "pose:reversed",
    "no-lift-stop": "pose:illegal-lift",
}


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def remesh(cli, source, output, target, mode):
    args = [str(cli), "--input", str(source), "--output", str(output), "--target-quads", str(target),
            "--threads", "1", "--json", *MODES[mode]]
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("AR_", "AUTO_REMESH_"))}
    result = subprocess.run(args, env=env, capture_output=True, text=True, encoding="utf-8",
                            errors="replace", timeout=120)
    output.with_suffix(".stdout.log").write_text(result.stdout, encoding="utf-8")
    output.with_suffix(".stderr.log").write_text(result.stderr, encoding="utf-8")
    if result.returncode or not output.is_file():
        raise ValueError(f"{mode}: CLI did not write a GLB (exit {result.returncode}): {result.stderr[-1000:]}")
    events = [row for row in map(json.loads, result.stdout.splitlines()) if row.get("type") == "result"]
    if len(events) != 1:
        raise ValueError(f"{mode}: missing or ambiguous CLI result")
    return actual_quads(output)


def actual_quads(path):
    try:
        doc, binary = read_glb(path)
    except SystemExit as exc:
        raise ValueError(str(exc)) from exc
    meshes = {n["name"]: n["mesh"] for n in doc["nodes"] if "mesh" in n}
    if set(meshes) != set(PARTS) or len(set(meshes.values())) != 2:
        raise ValueError("expected two independent written parts")
    counts = {}
    for name, index in meshes.items():
        block = doc["meshes"][index]["extras"]["AR_quads"]
        try:
            sizes = accessor_values(doc, binary, block["faceSizesAccessor"])
        except SystemExit as exc:
            raise ValueError(str(exc)) from exc
        if len(sizes) != block["faces"] or sizes.count(4) != block["quads"]:
            raise ValueError(f"invalid {name} polygon counts in AR_quads")
        counts[name] = sizes.count(4)
    return counts


def evaluate(blender, workspace, spec, inputs):
    query = workspace / "probe-request.json"
    response = workspace / "probe-response.json"
    write_json(query, {"probes": spec, "inputs": {name: str(path) for name, path in inputs.items()}})
    command = [blender, "--background", "--factory-startup", "--threads", "1", "--python-exit-code", "2",
               "--python", str(HERE / "mechanical_fit_blender.py"), "--", str(query), str(response)]
    proc = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
    (workspace / "blender.log").write_text(proc.stdout + proc.stderr, encoding="utf-8")
    if proc.returncode or not response.is_file():
        raise ValueError(f"Blender probe did not run (exit {proc.returncode}): {(proc.stdout + proc.stderr)[-1400:]}")
    return json.loads(response.read_text(encoding="utf-8"))


def dimensions(bounds, reference):
    return {
        name: [(b[1] - b[0]) - (a[1] - a[0]) for a, b in zip(reference[name], bounds[name])]
        for name in PARTS
    }


def run(args, workspace):
    source, repeat = (workspace / name for name in ("source.glb", "repeat.glb"))
    write_fixture(source)
    write_fixture(repeat)
    if source.read_bytes() != repeat.read_bytes():
        raise ValueError("fixture generator is nondeterministic")
    spec = probe_spec()
    write_json(workspace / "probes.json", spec)
    inputs = {"source": source}
    for name in CONTROLS:
        path = workspace / f"{name}.glb"
        write_fixture(path, name)
        inputs[name] = path

    cli_sha = None
    chosen = tuple(MODES) if args.mode == "all" else (args.mode,)
    cases = {}
    if not args.self_test:
        cli_sha = hashlib.sha256(args.exe.read_bytes()).hexdigest()
        for mode in chosen:
            path = workspace / f"{mode}.glb"
            quads = remesh(args.exe.resolve(), source, path, args.target_quads, mode)
            cases[mode] = {"requestedQuads": args.target_quads,
                           "actualQuads": sum(quads.values()), "actualQuadsByPart": quads,
                           "outputSha256": hashlib.sha256(path.read_bytes()).hexdigest()}
            inputs[mode] = path

    measured = evaluate(args.blender, workspace, spec, inputs)
    report = {"fixtureSha256": hashlib.sha256(source.read_bytes()).hexdigest(), "blender": measured["blender"],
              "cliSha256": cli_sha, "cases": measured["cases"], "controls": {}}
    source_report = report["cases"]["source"]
    if source_report["failures"]:
        raise ValueError(f"original fixture failed: {source_report['failures']}")
    if (source_report["throughRayHits"]["total"], source_report["wallRayHits"]["total"]) != (72, 60):
        raise ValueError("original fixture does not cover 72 through and 60 wall rays")
    for name, intended in CONTROLS.items():
        failures = report["cases"][name]["failures"]
        if intended not in failures:
            raise ValueError(f"negative {name} missed its intended failure {intended}: {failures}")
        if name == "missing-wall" and "throughRayHits" in failures:
            raise ValueError("missing-wall control must leave all through rays open")
        if name == "tight-clearance" and any(f.startswith("pose:slide") for f in failures):
            raise ValueError("tight-clearance control must not depend on a legal-pose overlap")
        report["controls"][name] = intended
    for name, values in report["cases"].items():
        values["dimensionDeltaMm"] = dimensions(values["boundsMm"], source_report["boundsMm"])
        values.update(cases.get(name, {}))
    report["passed"] = not any(report["cases"][key]["failures"] for key in cases)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        write_json(args.json, report)
    for name in ("source", *cases):
        values = report["cases"][name]
        through, wall = values["throughRayHits"], values["wallRayHits"]
        print(f"{name}: through {through['passed']}/{through['total']}; "
              f"wall {wall['passed']}/{wall['total']}; "
              f"quads {values.get('actualQuads', 'source triangles')}; failures {values['failures']}")
    print(f"mechanical-fit: {len(CONTROLS)}/{len(CONTROLS)} negative controls detected")
    return int(not report["passed"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=DEFAULT_EXECUTABLE)
    parser.add_argument("--blender", default=os.environ.get("BLENDER", "blender"))
    parser.add_argument("--target-quads", type=int, default=2048)
    parser.add_argument("--mode", choices=["all", *MODES], default="all")
    parser.add_argument("--self-test", action="store_true", help="test generator and oracle without AutoRemesher")
    parser.add_argument("--keep", type=Path, help="write intermediate GLBs, probe spec and logs to a new directory")
    parser.add_argument("--json", type=Path, help="write a machine-readable report on pass or geometry failure")
    args = parser.parse_args()
    if args.target_quads < 1:
        parser.error("--target-quads must be positive")
    if not shutil.which(args.blender):
        parser.error("Blender executable required; use --blender or BLENDER")
    if not args.self_test and not args.exe.is_file():
        parser.error("AutoRemesher executable required; use --exe")
    try:
        if args.keep:
            args.keep.mkdir(parents=True)
            return run(args, args.keep.resolve())
        with tempfile.TemporaryDirectory(prefix="ar-mechanical-fit-") as workspace:
            return run(args, Path(workspace))
    except (KeyError, OSError, ValueError, struct.error, subprocess.SubprocessError) as exc:
        print(f"mechanical-fit: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
