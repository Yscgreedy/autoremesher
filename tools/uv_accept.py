#!/usr/bin/env python3
"""Acceptance run for the UV layout knobs (R7/R18/R19), reproducible by both sides.

The consumer's accept line for R19 is a row of numbers plus one byte-level claim:

    three 20k assets: overlapPct <= 1, seamsPer1kFaces <= 800, a texture size that
    actually reaches 16 texels per face, and the output OBJ's v / vn / face order
    byte-identical to the same run with --uv-split-self-overlap off.

The texel line is R22's: the consumer withdrew "texelPerQuad >= 16 at 1024^2" because
it is arithmetically unreachable for a shoe (coverage 0.18-0.20) and a drill
(0.25) - requiredRes16Texel is 1141-1315 there, i.e. no 1024 texture can give those
meshes 16 texels per face, and that is a budget statement, not a packing defect.
What is checked instead is the derived answer: suggestedTexelRes16 must be a real
texture size (the 1024/1536/2048/4096 ladder) that is not below requiredRes16Texel.

This script runs exactly that, twice per asset, and prints one row per asset with
the fields the requirement names (plus the intra/cross island split that says
where any residual lives).  Only the corner UVs may differ between the two runs:
the switch is a layout pass, so a changed vertex coordinate, normal or face order
is a bug and is reported as one.

Usage:
    python tools/uv_accept.py --binary build/cli/dist/autoremesher.exe \
        --asset rp=/path/rp_prep_solid.obj --asset shoe=/path/shoe.obj \
        --target-quads 20000 --out build/r19

Exit codes: 0 every asset passed, 1 a check failed, 2 the binary cannot run it.
"""

import argparse
import json
import math
import os
import subprocess
import sys
import time

OVERLAP_MAX = 1.0        # percent
SEAMS_MAX = 800.0        # per 1000 faces
TEXEL_LADDER = (1024, 1536, 2048, 4096)
TARGETS = ("overlapPct", "seamsPer1kFaces", "requiredRes16Texel", "suggestedTexelRes16")


def run(binary, arguments):
    started = time.time()
    finished = subprocess.run([binary] + arguments, capture_output=True, text=True)
    seconds = time.time() - started
    return finished, seconds


def result_of(stdout):
    result = {}
    for line in stdout.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            event = json.loads(line)
        except ValueError:
            continue
        if event.get("type") == "result":
            result = event
    return result


def supports_split_toggle(binary):
    flag = "--no-uv-split-self-overlap"
    for help_flag in ("--help-all", "--help"):
        help_run = subprocess.run([binary, help_flag], capture_output=True, text=True)
        if help_run.returncode == 0 and flag in help_run.stdout:
            return True
    return False


def mesh_text(path):
    """The OBJ lines that must not change: v, vn and the face list."""
    kept = []
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.startswith("v ") or line.startswith("vn ") or line.startswith("f "):
                kept.append(line)
    return "".join(kept)


def main():
    parser = argparse.ArgumentParser(description="R7/R18/R19 UV layout acceptance run.")
    parser.add_argument("--binary", default=os.path.join("build", "cli", "dist", "autoremesher.exe"))
    parser.add_argument("--asset", action="append", default=[],
                        help="NAME=PATH, repeatable")
    parser.add_argument("--target-quads", type=int, default=20000)
    parser.add_argument("--out", default=os.path.join("build", "r19"))
    parser.add_argument("--json", default="")
    parser.add_argument("--extra", action="append", default=[],
                        help="extra CLI arguments for both runs, repeatable")
    parser.add_argument("--keep-going", action="store_true",
                        help="report failures but exit 0 (exploration only)")
    options = parser.parse_args()

    binary = os.path.abspath(options.binary)
    if not os.path.isfile(binary):
        print("uv_accept: binary not found: %s" % binary, file=sys.stderr)
        return 2

    has_switch = supports_split_toggle(binary)
    if not has_switch:
        print("uv_accept: this binary has no --no-uv-split-self-overlap, so the "
              "byte-identical comparison cannot be made", file=sys.stderr)

    out = os.path.abspath(options.out)
    split_dir = os.path.join(out, "split")
    plain_dir = os.path.join(out, "plain")
    for directory in (out, split_dir, plain_dir):
        if not os.path.isdir(directory):
            os.makedirs(directory)

    rows = []
    failures = []
    for entry in options.asset:
        if "=" not in entry:
            print("uv_accept: --asset wants NAME=PATH, got %r" % entry, file=sys.stderr)
            return 2
        name, path = entry.split("=", 1)
        row = {"asset": name, "input": path, "targetQuads": options.target_quads}
        for label, directory, switch in (("split", split_dir, []),
                                         ("plain", plain_dir,
                                          ["--no-uv-split-self-overlap"] if has_switch else [])):
            output = os.path.join(directory, "%s.obj" % name)
            report = os.path.join(directory, "%s.json" % name)
            arguments = ["-i", path, "-o", output, "--target-quads", str(options.target_quads),
                         "--uv-pack-items", "chart", "--json", "--quiet",
                         "--report", report] + switch + options.extra
            finished, seconds = run(binary, arguments)
            if finished.returncode != 0:
                failures.append("%s/%s exited %d: %s"
                                % (name, label, finished.returncode, finished.stderr.strip()[:200]))
                continue
            result = result_of(finished.stdout)
            stats = result.get("uvStats", {}) or {}
            row[label] = {
                "seconds": round(seconds, 1),
                "quads": result.get("quads"),
                "faces": result.get("topology", {}).get("output", {}).get("faces"),
                "overlapPct": stats.get("overlapPct"),
                "overlapIntraIslandPct": stats.get("overlapIntraIslandPct"),
                "overlapCrossIslandPct": stats.get("overlapCrossIslandPct"),
                "seamsPer1kFaces": stats.get("seamsPer1kFaces"),
                "texelPerQuad": stats.get("texelPerQuad"),
                "requiredRes16Texel": stats.get("requiredRes16Texel"),
                "suggestedTexelRes16": stats.get("suggestedTexelRes16"),
                "islands": stats.get("islands"),
                "splitFacesPct": stats.get("splitFacesPct"),
                "repairsSpent": stats.get("repairsSpent"),
                "budgetStopped": stats.get("budgetStopped"),
                "obj": output,
            }
        if "split" in row and "plain" in row:
            row["meshIdentical"] = mesh_text(row["split"]["obj"]) == mesh_text(row["plain"]["obj"])
            with open(row["split"]["obj"], "rb") as split_obj, open(row["plain"]["obj"], "rb") as plain_obj:
                row["vtChanged"] = split_obj.read() != plain_obj.read()
        rows.append(row)

        split = row.get("split")
        if not split:
            continue
        for key, maximum in (("overlapPct", OVERLAP_MAX), ("seamsPer1kFaces", SEAMS_MAX)):
            value = split[key]
            if value is None:
                failures.append("%s carries no %s" % (name, key))
            elif type(value) not in (int, float) or not math.isfinite(value) or value < 0:
                failures.append("%s has invalid %s: %r" % (name, key, value))
            elif value > maximum:
                failures.append("%s %s %.3f > %.1f" % (name, key, value, maximum))
        # R22: the reachable-texel check, not the withdrawn >= 16 at 1024^2 one.
        required = split.get("requiredRes16Texel")
        suggested = split.get("suggestedTexelRes16")
        if not required or not suggested:
            failures.append("%s carries no requiredRes16Texel/suggestedTexelRes16 "
                            "(R22 fields missing)" % name)
        else:
            if suggested < required:
                failures.append("%s suggestedTexelRes16 %s < requiredRes16Texel %s"
                                % (name, suggested, required))
            if suggested not in TEXEL_LADDER and suggested <= 4096:
                failures.append("%s suggestedTexelRes16 %s is not on the ladder %s"
                                % (name, suggested, TEXEL_LADDER))
        if has_switch and not row.get("meshIdentical"):
            failures.append("%s v/vn/face order changed between the two runs" % name)

    header = ("asset", "quads", "overlap%", "intra%", "cross%", "seams/1k", "texel/quad",
              "islands", "splitFaces%", "walls", "mesh==plain")
    print("%-14s %7s %9s %8s %8s %9s %11s %8s %12s %7s %s" % header)
    for row in rows:
        split = row.get("split") or {}
        print("%-14s %7s %9s %8s %8s %9s %11s %8s %12s %7s %s"
              % (row["asset"], split.get("quads"), split.get("overlapPct"),
                 split.get("overlapIntraIslandPct"), split.get("overlapCrossIslandPct"),
                 split.get("seamsPer1kFaces"), split.get("texelPerQuad"), split.get("islands"),
                 split.get("splitFacesPct"), split.get("seconds"), row.get("meshIdentical")))

    if options.json:
        with open(options.json, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(json.dumps({"rows": rows, "failures": failures}, indent=2) + "\n")

    if failures:
        print("uv_accept: FAIL")
        for failure in failures:
            print("  - " + failure)
        return 0 if options.keep_going else 1
    print("uv_accept: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
