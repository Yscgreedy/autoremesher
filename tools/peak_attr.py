#!/usr/bin/env python3
"""Attribute a run's peak working set to pipeline phases.

Why this exists: twice in the memory series a structure was flattened because it
looked big in the source, and A/B runs then showed the peak had not moved (#118).
A phase can hold a lot of data, or allocate a lot for an instant; only the trace
says which phase pushed the high-water mark, and by how much.

The input is what ``arbench`` or ``autoremesher`` prints under ``AR_TRACE=1``: one line per progress
status, with the working set at that moment and the process peak so far::

    [trace 0.150 | ws 266.9 MB / peak 284.4 MB] Splitting long edges

Two numbers, two meanings:
  * peak climb   - the peak rose by this much between two status lines, so an
                   allocation of that size lived somewhere in between
  * max ws       - the largest working set sampled while a phase was current,
                   i.e. what that phase kept resident

A phase that climbs but stays light in ws is a transient; a phase that is heavy
in ws is residency.  They need different fixes, which is why both are printed.

  python tools/peak_attr.py trace.txt
  AR_TRACE=1 arbench --input model.obj --target-quads 150000 --threads 1 \\
      2>&1 | grep -E "^\\[trace" > trace.txt
  AR_TRACE=1 autoremesher --input model.obj --output out.obj --target-quads 150000 --threads 1 \\
      2>&1 | grep -E "^\\[trace" > trace.txt
"""

import argparse
import json
import re
import sys

TRACE = re.compile(r"\[trace ([0-9.]+) \| ws ([0-9.]+) MB / peak ([0-9.]+) MB\] (.*)")

# A climb smaller than this is sampling noise between two status lines.
DEFAULT_MIN_CLIMB_MB = 1.0


def parse_trace(lines):
    """Return (progress, ws, peak, name) for every trace line, in order."""
    rows = []
    for line in lines:
        match = TRACE.search(line)
        if match:
            rows.append((float(match.group(1)), float(match.group(2)),
                         float(match.group(3)), match.group(4).strip()))
    return rows


def climbs(rows, min_climb_mb):
    """Every status line where the process peak moved by more than the noise floor."""
    out = []
    previous = 0.0
    for progress, ws, peak, name in rows:
        if peak > previous + min_climb_mb:
            out.append({"progress": progress, "ws_mb": ws, "peak_mb": peak,
                        "delta_mb": peak - previous, "phase": name})
        previous = max(previous, peak)
    return out


def max_ws_per_phase(rows):
    """Largest working set seen while each status text was current.

    Statuses repeat across passes ("Splitting long edges" runs once per
    iteration), so a phase is its name: the number is the worst of its passes.
    """
    out = {}
    for _, ws, _, name in rows:
        out[name] = max(out.get(name, 0.0), ws)
    return out


def attribute(rows, min_climb_mb=DEFAULT_MIN_CLIMB_MB):
    if not rows:
        return None
    per_phase = max_ws_per_phase(rows)
    final_ws, final_peak = rows[-1][1], rows[-1][2]
    return {
        "status_lines": len(rows),
        "final_ws_mb": final_ws,
        "final_peak_mb": final_peak,
        "peak_to_final_ratio": (final_peak / final_ws) if final_ws else None,
        "climbs": climbs(rows, min_climb_mb),
        "max_ws_per_phase": [
            {"phase": name, "ws_mb": ws}
            for name, ws in sorted(per_phase.items(), key=lambda item: -item[1])
        ],
    }


def print_report(result, top):
    print("status lines: %d" % result["status_lines"])
    print("final ws %.1f MB   peak %.1f MB   ratio %.2fx"
          % (result["final_ws_mb"], result["final_peak_mb"],
             result["peak_to_final_ratio"] or 0.0))

    print("\n== where the peak climbed ==")
    print("  %-7s %10s %10s %10s  %s" % ("progress", "ws", "peak", "+delta", "phase"))
    for row in result["climbs"]:
        print("  %-7.3f %8.1f MB %8.1f MB %+8.1f MB  %s"
              % (row["progress"], row["ws_mb"], row["peak_mb"],
                 row["delta_mb"], row["phase"]))

    print("\n== max working set per phase (top %d) ==" % top)
    for row in result["max_ws_per_phase"][:top]:
        print("  %8.1f MB  %s" % (row["ws_mb"], row["phase"]))


def read_lines(path):
    if path == "-":
        return sys.stdin.read().splitlines()
    # errors="replace": the trace shares stderr with whatever else the run prints.
    with open(path, encoding="utf-8", errors="replace") as handle:
        return handle.read().splitlines()


def main():
    parser = argparse.ArgumentParser(
        description="Attribute peak working set to pipeline phases from an AR_TRACE capture.")
    parser.add_argument("trace", nargs="+",
                        help="arbench trace file(s), or - for stdin")
    parser.add_argument("--top", type=int, default=12,
                        help="how many phases to list by max working set (default 12)")
    parser.add_argument("--min-climb", type=float, default=DEFAULT_MIN_CLIMB_MB,
                        help="ignore peak climbs smaller than this many MB (default 1.0)")
    parser.add_argument("--json", action="store_true", dest="as_json",
                        help="print one JSON object per input instead of the tables")
    args = parser.parse_args()

    results = {}
    for path in args.trace:
        result = attribute(parse_trace(read_lines(path)), args.min_climb)
        if result is None:
            print("%s: no [trace ...] line found" % path, file=sys.stderr)
            return 1
        results[path] = result
        if not args.as_json:
            if len(args.trace) > 1:
                print("== %s ==" % path)
            print_report(result, args.top)
            print()

    if args.as_json:
        json.dump(results if len(args.trace) > 1 else results[args.trace[0]],
                  sys.stdout, indent=2, ensure_ascii=False)
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
