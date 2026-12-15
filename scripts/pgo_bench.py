#!/usr/bin/env python3
"""A/B wall-clock comparison of two arbench binaries (baseline vs PGO).

Runs the same generated workload set from scripts/pgo_workloads.py, alternating
baseline and PGO each round so a slow background task hits both sides equally.
Reports the median of per-round best times plus the min, and checks that the
result hashes stay identical (PGO must not change the topology output).

Usage:
  python scripts/pgo_bench.py --baseline build/baseline/dist/arbench.exe ^
      --pgo build/pgo/dist/arbench.exe --work-dir build/pgo-work \
      --threads 1 --repeat 5 --rounds 3
"""

import argparse
import json
import os
import re
import statistics
import subprocess
import sys


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TASKS = [
    ("ico6", "ico6.obj", 6000),
    ("organic", "organic.obj", 3000),
    ("hard-surface", "hard_surface.obj", 2000),
    ("multi-island", "multi_island.obj", 2000),
]


def run_bench(binary, model, target_quads, threads, repeat):
    command = [binary, "--input", model, "--target-quads", str(target_quads),
               "--repeat", str(repeat), "--threads", str(threads)]
    result = subprocess.run(command, capture_output=True, text=True, timeout=1800,
                            encoding="utf-8", errors="replace")
    if result.returncode != 0:
        raise SystemExit("bench failed (exit %d): %s\n%s"
                         % (result.returncode, " ".join(command), result.stderr[-2000:]))
    text = result.stdout + result.stderr
    best = re.search(r"best:\s*([0-9.]+)\s*s", text)
    median = re.search(r"median:\s*([0-9.]+)\s*s", text)
    hashes = sorted(set(re.findall(r"hash\s+([0-9a-fA-F]+)", text)))
    if not best or not median:
        raise SystemExit("could not parse arbench output:\n" + text[-2000:])
    return float(best.group(1)), float(median.group(1)), hashes


def main():
    exe = "arbench.exe" if os.name == "nt" else "arbench"
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--baseline", default=os.path.join(ROOT, "build", "baseline",
                                                           "dist", exe))
    parser.add_argument("--pgo", default=os.path.join(ROOT, "build", "pgo",
                                                      "dist", exe))
    parser.add_argument("--work-dir", default=os.path.join(ROOT, "build", "pgo-work"))
    parser.add_argument("--threads", type=int, default=0)
    parser.add_argument("--repeat", type=int, default=5,
                        help="ar-bench --repeat inside each invocation")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--json", default=None, help="optional JSON report path")
    options = parser.parse_args()
    for label, path in (("baseline", options.baseline), ("pgo", options.pgo)):
        if not os.path.isfile(path):
            raise SystemExit("%s binary not found: %s" % (label, path))

    rows = []
    for name, filename, target_quads in TASKS:
        model = os.path.join(options.work_dir, filename)
        if not os.path.isfile(model):
            raise SystemExit("missing fixture %s; run scripts/pgo_workloads.py" % model)
        bests = {"baseline": [], "pgo": []}
        medians = {"baseline": [], "pgo": []}
        hashes = {"baseline": set(), "pgo": set()}
        for round_index in range(options.rounds):
            order = ("baseline", "pgo") if round_index % 2 == 0 else ("pgo", "baseline")
            for label in order:
                binary = options.baseline if label == "baseline" else options.pgo
                best, median, digest = run_bench(binary, model, target_quads,
                                                 options.threads, options.repeat)
                bests[label].append(best)
                medians[label].append(median)
                hashes[label].update(digest)
        base = statistics.median(bests["baseline"])
        pgo = statistics.median(bests["pgo"])
        speedup = (base / pgo) if pgo > 0 else float("nan")
        row = {
            "task": name,
            "target_quads": target_quads,
            "baseline_median_s": round(base, 4),
            "pgo_median_s": round(pgo, 4),
            "baseline_min_s": round(min(bests["baseline"]), 4),
            "pgo_min_s": round(min(bests["pgo"]), 4),
            "speedup_median": round(speedup, 4),
            "extra_percent_median": round((speedup - 1.0) * 100.0, 2),
            "hashes_match": hashes["baseline"] == hashes["pgo"],
            "hashes": sorted(hashes["pgo"]),
        }
        rows.append(row)
        print("%-13s base %.3fs  pgo %.3fs  x%.3f (%+.2f%%)  hashes=%s"
              % (name, base, pgo, speedup, (speedup - 1.0) * 100.0,
                 "match" if row["hashes_match"] else "DIFFER"), flush=True)
    report = {
        "threads": options.threads,
        "repeat": options.repeat,
        "rounds": options.rounds,
        "binary_baseline": options.baseline,
        "binary_pgo": options.pgo,
        "rows": rows,
    }
    if options.json:
        with open(options.json, "w", encoding="utf-8") as sink:
            json.dump(report, sink, indent=1)
        print("json: " + options.json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
