#!/usr/bin/env python3
"""What the budget's extraction-yield constant is worth, measured across shapes.

quadparameterizer.cpp solves the cover against a fixed "quads per UV cell" yield
(BudgetCalibration::efficiency, 0.955).  The header calls it model dependent and
the repository tracks no .obj to check that against, so this script generates
structurally different assets instead -- closed smooth, open, hard surface, thin --
and reports, for each:

  actual         quads delivered for a 5000 target
  miss           how far that is from the request
  measured       budgetSolve.measuredEfficiency: the yield this run actually got
  warnings       whether the run says so (budget_calibration_stale)

The relation to read: the loop converges on its own prediction, not on the count,
so a wrong constant shows up as a systematic miss that the loop cannot see.

    python audit/efficiency_spread.py [--target 5000] [--asset PATH ...]

Exit codes: 0 measured, 2 usage or IO error.  The assets are generated under
build/efficiency and are not tracked.
"""
import argparse
import importlib.util
import json
import math
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "build", "cli", "dist", "autoremesher.exe")
OUT = os.path.join(ROOT, "build", "efficiency")
INTERESTING = ("budget_calibration_stale", "target_quads_off")


def write_obj(name, verts, faces):
    path = os.path.join(OUT, name + ".obj")
    with open(path, "w", encoding="utf-8") as handle:
        for v in verts:
            handle.write("v %.6f %.6f %.6f\n" % v)
        for f in faces:
            handle.write("f " + " ".join(str(i + 1) for i in f) + "\n")
    return path


def grid(n, wrinkle=0.0):
    verts, faces = [], []
    for j in range(n):
        for i in range(n):
            x, y = i / (n - 1.0), j / (n - 1.0)
            z = wrinkle * math.sin(6.0 * math.pi * x) * math.sin(4.0 * math.pi * y)
            verts.append((x, y, z))
    for j in range(n - 1):
        for i in range(n - 1):
            a = j * n + i
            faces.append((a, a + 1, a + n + 1))
            faces.append((a, a + n + 1, a + n))
    return verts, faces


def box(n):
    verts, faces = [], []
    for axis in range(3):
        for sign in (-1, 1):
            base = len(verts)
            for j in range(n):
                for i in range(n):
                    u, v = i / (n - 1.0), j / (n - 1.0)
                    p = [0.0, 0.0, 0.0]
                    p[axis] = 0.5 * sign
                    p[(axis + 1) % 3] = u - 0.5
                    p[(axis + 2) % 3] = v - 0.5
                    verts.append(tuple(p))
            for j in range(n - 1):
                for i in range(n - 1):
                    a = base + j * n + i
                    faces.append((a, a + 1, a + n + 1, a + n))
    return verts, faces


def torus(nu, nv, big=1.0, small=0.35):
    verts, faces = [], []
    for j in range(nv):
        for i in range(nu):
            a = 2.0 * math.pi * i / nu
            b = 2.0 * math.pi * j / nv
            verts.append(((big + small * math.cos(b)) * math.cos(a),
                          (big + small * math.cos(b)) * math.sin(a),
                          small * math.sin(b)))
    for j in range(nv):
        for i in range(nu):
            a = j * nu + i
            b = j * nu + (i + 1) % nu
            c = ((j + 1) % nv) * nu + (i + 1) % nu
            d = ((j + 1) % nv) * nu + i
            faces.append((a, b, c, d))
    return verts, faces


def cylinder(n, height=2.0, radius=0.5):
    verts, faces = [], []
    for i in range(n):
        a = 2.0 * math.pi * i / n
        verts.append((radius * math.cos(a), radius * math.sin(a), -height / 2))
        verts.append((radius * math.cos(a), radius * math.sin(a), height / 2))
    for i in range(n):
        a = 2 * i
        b = 2 * ((i + 1) % n)
        faces.append((a, b, b + 1, a + 1))
    return verts, faces


def sliver(n=60):
    verts, faces = [], []
    for j in range(2):
        for i in range(n):
            verts.append((i * 0.1, j * 0.002, 0.0))
    for i in range(n - 1):
        faces.append((i, i + 1, i + n + 1, i + n))
    return verts, faces


def sphere():
    spec = importlib.util.spec_from_file_location(
        "smoke_cli", os.path.join(ROOT, "tools", "smoke_cli.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    path = os.path.join(OUT, "sphere.obj")
    module.write_sphere(path)
    return path


def builtin_assets():
    os.makedirs(OUT, exist_ok=True)
    paths = {
        "sphere": sphere(),
        "torus": write_obj("torus", *torus(48, 24)),
        "grid20": write_obj("grid20", *grid(20)),
        "cyl": write_obj("cyl", *cylinder(48)),
        "terrain": write_obj("terrain", *grid(40, wrinkle=0.08)),
        "box8": write_obj("box8", *box(8)),
        "sliver": write_obj("sliver", *sliver()),
    }
    return paths


def measure(binary, asset, path, target):
    out = os.path.join(OUT, asset + "-out.obj")
    report = out + ".json"
    with open(report, "w", encoding="utf-8") as handle:
        code = subprocess.call([binary, "--input", path, "--output", out,
                                "--json", "--target-quads", str(target)],
                               stdout=handle, stderr=subprocess.DEVNULL)
    events = []
    with open(report, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.strip().startswith("{"):
                events.append(json.loads(line))
    if code != 0 or not events:
        return None
    solve = events[-1].get("budgetSolve") or {}
    codes = [e.get("code") for e in events if e.get("type") == "warning"]
    return {
        "actual": solve.get("actual"),
        "miss_pct": solve.get("errorPct"),
        "measured": solve.get("measuredEfficiency"),
        "assumed": solve.get("assumedEfficiency") or solve.get("efficiency"),
        "said": [c for c in codes if c in INTERESTING],
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--target", type=int, default=5000)
    parser.add_argument("--bin", default=BIN)
    parser.add_argument("--asset", action="append", default=[], metavar="NAME=PATH")
    options = parser.parse_args()

    assets = {}
    for entry in options.asset:
        if "=" not in entry:
            print("--asset wants NAME=PATH, got %r" % entry)
            return 2
        name, path = entry.split("=", 1)
        assets[name] = path
    if not assets:
        assets = builtin_assets()

    print("target %d, %d asset(s)" % (options.target, len(assets)))
    print("%-10s %-8s %-8s %-10s %s" % ("asset", "actual", "miss%", "measured", "says"))
    measured = []
    for name in sorted(assets):
        row = measure(options.bin, name, assets[name], options.target)
        if row is None:
            print("%-10s failed" % name)
            continue
        if row["actual"] is None:
            print("%-10s %-8s %-8s %-10s %s" % (name, "none", "-", "-",
                                                ",".join(row["said"]) or "-"))
            continue
        print("%-10s %-8s %-8.1f %-10.4f %s" % (
            name, row["actual"], row["miss_pct"] or 0.0, row["measured"] or 0.0,
            ",".join(row["said"]) or "-"))
        if row["measured"]:
            measured.append(row["measured"])
    if measured:
        measured.sort()
        median = measured[len(measured) // 2]
        assumed = 0.955
        print()
        print("measured yield: min %.4f / median %.4f / max %.4f (spread %.1f%%)"
              % (measured[0], median, measured[-1],
                 100.0 * (measured[-1] - measured[0]) / measured[0]))
        print("assumed %.3f is %.1f%% below the median" % (assumed, 100.0 * (median / assumed - 1.0)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
