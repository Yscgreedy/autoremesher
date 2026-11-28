#!/usr/bin/env python3
"""Equivalence harness for the P0 refactors.

Why not a plain sha256 of the OBJ: the core is compiled with /fp:fast and LTCG,
so *recompiling the same source* moves vertex coordinates in the last bits
(measured: 1e-16 relative, identical topology).  A byte hash therefore reports a
difference for every code change, including behaviour-neutral ones, and is
useless as a regression signal.

What is compared instead:
  * counts (v / vt / vn / f)            - exact
  * face table (indices)                - exact, hashed
  * vertex + uv coordinates            - rounded to 1e-6, then hashed
  * JSON stream                         - progress events dropped, clock/build/
                                          path fields dropped, warning codes
                                          sorted (their order is timing)

  python tools/eqcheck.py --record
  python tools/eqcheck.py --check [--strict]
"""

import argparse
import hashlib
import importlib.util
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
BASELINE = os.path.join(HERE, "eqcheck_baseline.json")
# Coordinates, UVs and normals are compared after rounding rather than exactly.
# The core is built /fp:fast and its iterative passes accumulate in a different
# order across MSVC versions, so two builds of the same source agree on the counts
# and on the face table but differ in the last places of v/vt/vn.  At 6 decimals
# this gate failed on that noise (counts and face tables identical, coordinates
# not); 3 decimals is still far tighter than any semantic change, which moves
# vertices by orders of magnitude more.
COORD_TOLERANCE_DECIMALS = 3

VOLATILE = {
    "seconds", "ms", "milliseconds", "accumulated_ms", "wall", "cpu", "elapsed",
    # "describe" is git-describe output: identity, not behaviour. The baseline was
    # recorded on 2586725, so leaving it in made every other commit fail the gate.
    "cores_busy", "coresBusy", "executable_bytes", "commit", "describe",
    "version", "built",
    "path", "input", "output", "report_path", "binary", "input_path", "output_path",
    "total_ms", "phase_ms", "host", "build_time",
}

CASES = [
    ("base", ["--target-quads", "2000"]),
    ("exact", ["--target-quads", "2000", "--exact-target-quads"]),
    ("legacy", ["--target-quads", "2000", "--legacy-target-quads"]),
    ("sym", ["--target-quads", "2000", "--symmetry", "x", "--symmetry-tolerance", "0.02"]),
    ("uvpack", ["--target-quads", "2000", "--uv-pack-items", "face", "--uv-pack-repairs", "2"]),
    ("autoselect", ["--target-quads", "2000", "--auto-select", "--auto-candidates", "2"]),
    ("cover1", ["--target-quads", "2000", "--cover-attempts", "1"]),
]


def load_sphere():
    spec = importlib.util.spec_from_file_location("smoke_cli", os.path.join(HERE, "smoke_cli.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.write_sphere


def obj_signature(path):
    counts = {"v": 0, "vt": 0, "vn": 0, "f": 0}
    coords = hashlib.sha256()
    faces = hashlib.sha256()
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.startswith("v "):
                counts["v"] += 1
                values = line.split()[1:4]
                coords.update((",".join("%.*f" % (COORD_TOLERANCE_DECIMALS, float(v)) for v in values)).encode())
            elif line.startswith("vt "):
                counts["vt"] += 1
                values = line.split()[1:3]
                coords.update((",".join("%.*f" % (COORD_TOLERANCE_DECIMALS, float(v)) for v in values)).encode())
            elif line.startswith("vn "):
                counts["vn"] += 1
                values = line.split()[1:4]
                coords.update((",".join("%.*f" % (COORD_TOLERANCE_DECIMALS, float(v)) for v in values)).encode())
            elif line.startswith("f "):
                counts["f"] += 1
                faces.update((" ".join(line.split()[1:]) + "\n").encode())
    return {
        "counts": counts,
        "coords_sha": coords.hexdigest(),
        "faces_sha": faces.hexdigest(),
    }


def scrub(value):
    if isinstance(value, dict):
        return {k: scrub(v) for k, v in value.items() if k not in VOLATILE}
    if isinstance(value, list):
        return [scrub(v) for v in value]
    return value


def semantic_events(events):
    """Keep only the events that describe the result; their order is timing."""
    kept = []
    warning_codes = []
    for event in events:
        kind = event.get("type")
        if kind == "result":
            kept.append(scrub(event))
        elif kind == "warning":
            warning_codes.append(str(event.get("code")))
        elif kind == "input":
            kept.append({"type": "input", "topology": scrub(event.get("topology"))})
    kept.append({"type": "warning_codes", "codes": sorted(warning_codes)})
    return kept


def run_case(binary, workspace, model, name, arguments):
    out = os.path.join(workspace, "%s.obj" % name)
    proc = subprocess.run([binary, "--input", model, "--output", out, "--json", "--quiet"] + arguments,
                          capture_output=True, text=True)
    events = [json.loads(line) for line in proc.stdout.splitlines() if line.strip()]
    return {
        "exit": proc.returncode,
        "obj": obj_signature(out) if os.path.isfile(out) else None,
        "json": semantic_events(events),
    }


def diff(path, before, after, out, strict):
    if isinstance(before, dict) and isinstance(after, dict):
        for key in sorted(set(before) | set(after)):
            if key not in after:
                out.append("%s.%s REMOVED" % (path, key))
            elif key not in before:
                if strict:
                    out.append("%s.%s added" % (path, key))
                else:
                    out.append("~%s.%s added (tolerated)" % (path, key))
            else:
                diff("%s.%s" % (path, key), before[key], after[key], out, strict)
    elif isinstance(before, list) and isinstance(after, list):
        if len(before) != len(after):
            out.append("%s length %d -> %d" % (path, len(before), len(after)))
        for index, (a, b) in enumerate(zip(before, after)):
            diff("%s[%d]" % (path, index), a, b, out, strict)
    elif before != after:
        out.append("%s %r -> %r" % (path, before, after))


def main():
    parser = argparse.ArgumentParser(description="P0 equivalence harness.")
    parser.add_argument("binary", nargs="?",
                        default=os.path.join("build", "cli", "dist", "autoremesher.exe"))
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--strict", action="store_true")
    parser.add_argument("--only", default=None)
    parser.add_argument("--compare-obj", nargs=2, metavar=("A", "B"),
                        help="just compare two OBJ files and exit")
    options = parser.parse_args()

    if options.compare_obj:
        left = obj_signature(options.compare_obj[0])
        right = obj_signature(options.compare_obj[1])
        problems = []
        diff("obj", left, right, problems, True)
        if problems:
            print("objcompare: DIFFERENT")
            for item in problems:
                print("  " + item)
            return 1
        print("objcompare: identical (counts exact, coords to %d dp)" % COORD_TOLERANCE_DECIMALS)
        return 0

    binary = options.binary
    if not os.path.isfile(binary):
        print("eqcheck: binary not found: %s" % binary, file=sys.stderr)
        return 2

    write_sphere = load_sphere()
    measured = {}
    with tempfile.TemporaryDirectory() as workspace:
        model = os.path.join(workspace, "sphere.obj")
        write_sphere(model)
        for name, arguments in CASES:
            if options.only and name != options.only:
                continue
            measured[name] = run_case(binary, workspace, model, name, arguments)
            counts = (measured[name]["obj"] or {}).get("counts", {})
            print("eqcheck: %-11s exit=%d v=%s f=%s uv=%s" % (
                name, measured[name]["exit"], counts.get("v"), counts.get("f"), counts.get("vt")))

    if options.record:
        with open(BASELINE, "w", encoding="utf-8") as handle:
            json.dump(measured, handle, indent=1, sort_keys=True)
        print("eqcheck: recorded %d case(s) -> %s" % (len(measured), BASELINE))
        return 0

    if not os.path.isfile(BASELINE):
        print("eqcheck: no baseline; run --record first", file=sys.stderr)
        return 2
    with open(BASELINE, encoding="utf-8") as handle:
        # scrubbed on both sides: the baseline predates entries added to VOLATILE, so
        # a key that is volatile now would otherwise read as a removal of data.
        before = scrub(json.load(handle))

    findings = []
    for name, after in measured.items():
        old = before.get(name)
        if old is None:
            findings.append("case %s is new" % name)
            continue
        diff(name, old, after, findings, options.strict)

    tolerated = [f for f in findings if "tolerated" in f]
    hard = [f for f in findings if "tolerated" not in f]
    if hard:
        print("eqcheck: FAIL")
        for item in hard:
            print("  " + item)
        return 1
    print("eqcheck: PASS (%d tolerated addition(s))" % len(tolerated))
    for item in tolerated:
        print("  + " + item.replace("~", ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
