#!/usr/bin/env python3
"""Boundary conservation gate: did the remesh keep the open borders it was given?

Read-only.  For every input/output pair this tool reports three counts on each side,
and then lists what changed:

  * boundary_edges            -- edges used by exactly one face
  * loop_walk_count           -- closed boundary walks; a vertex shared by two rims
                                 (degree 4) splits the walk (see boundary_fidelity)
  * boundary_component_count  -- connected components of the boundary edge graph;
                                 two walks touching at one vertex are one component

Conservation is checked per input rim, not only by totals:

  * missing_rims       input rims with no output walk lying on them at all
  * new_loops          output walks not lying on any input rim (new cuts / borders)
  * fragmented_rims    one input rim represented by two or more output walks
  * merged_rims        one output walk lies on two or more input rims at once
                       (two openings merged into a single border walk)

Each output boundary edge midpoint is looked up against the input border with the
same BorderIndex and rim assignment as boundary_fidelity.py.  An edge counts as on
the input border when its distance is <= --match-tolerance output edge lengths
(default 2.0).  An output walk is matched only when at least half of its edges are
on the border.  Its primary rim is the majority among its on-border edge votes (the
edges that actually lie on the border; far edges still feed rim_votes for parity
with boundary_fidelity.py but carry no ownership).  A walk also shares ownership of
another rim when at least a third of its on-border edges vote for that rim (and at
least two edges do), so a walk that stitches two openings together is reported as
merged instead of silently attributing both to the majority rim.  A walk farther
than that is reported as new even though a nearest rim always exists -
bunny@2000 --keep-open-boundaries (fast-math build) has one such 6-edge walk
(median 4.65 output edges from every rim), which must not be silently pinned onto
the nearest opening to make the per-rim totals look conserved.  The input
defaults to --weld-input none for the same reason as boundary_fidelity.py: seam
duplicates in a GLB/OBJ are real edges to the remesher.  Pass --weld-input exact to
compare against geometrically welded input instead.

Status:
  green -- walks, components and per-rim conservation all hold
  warn  -- walks and per-rim conservation hold, but the component count changed
           (e.g. two conserved rims touch at a degree-4 vertex)
  red   -- walk count changed, or a rim is missing/new/fragmented/merged
With --strict any red case exits 1; by default the tool only reports.

Usage
-----
  boundary_conservation.py --input IN.obj|IN.glb --output OUT.obj \
                           [--label NAME] [--weld exact|1e-6|none] \
                           [--weld-input none|exact|1e-6] \
                           [--match-tolerance 2.0] [--json OUT.json] [--strict]

  # several assets in one read-only pass:
  boundary_conservation.py \
      --case bunny-default IN.obj OUT_default.obj \
      --case bunny-keep-open IN.obj OUT_keepopen.obj

Example expectations on the local assets (bunny@2000, fast-math build): input has
5 walks / 5 components; the default path keeps 2 walks (red, 3 rims missing);
--keep-open-boundaries keeps 5 walks / 4 components, but per-rim conservation is
still red: the 6-edge loop is new (it lies on the surface, 4.65 output edges off
the input border) and rims 2/4 are merged into one 58-edge output walk.  The
strict-FP build behaves differently on this asset (2 walks / 2 components for both
default and keep-open), so never compare counts across FP contracts.

Only the standard library is used; mesh loading and boundary conventions are
shared with tools/boundary_fidelity.py.
"""

import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boundary_fidelity as bf
import rim_fidelity


DEFINITIONS = {
    "loop_walk_count":
        "closed boundary walks; a degree-4 boundary vertex (two rims touching) splits "
        "the walk into two simple loops",
    "boundary_component_count":
        "connected components of the boundary edge graph; two walks sharing a vertex "
        "are one component, so quote both counts",
    "missing_rims":
        "input boundary walks with no output walk lying on them",
    "new_loops":
        "output boundary walks that are not on an input rim (fewer than half their "
        "edges within --match-tolerance output edge lengths of the input border)",
    "fragmented_rims":
        "one input rim represented by two or more output walks",
    "merged_rims":
        "input rims whose output walk also lies on another input rim (at least a "
        "third of its on-border edges, minimum two, vote for that rim)",
    "matched_rims":
        "all input rims an attached output walk represents; matched_rim is the "
        "primary rim (majority of its on-border edge votes)",
    "covered_input_segments":
        "input border segments whose nearest output-edge midpoint is within tolerance; "
        "a diagnostic for why a rim is missing, not the matching criterion",
}


def _loop_row(vertices, loop, index):
    count = len(loop)
    row = {
        "loop": index,
        "edges": count,
        "length": bf.loop_length(vertices, loop),
        "center": [sum(vertices[vertex][axis] for vertex in loop) / count for axis in range(3)]
            if count else [0.0, 0.0, 0.0],
    }
    return row


def analyze_mesh(path, weld_mode):
    """Load, weld (if requested) and measure the boundary graph of one mesh."""
    return analyze_geometry(path, *bf.load_mesh(path), weld_mode)


def analyze_geometry(path, vertices, faces, weld_mode):
    """Analyze an already-loaded mesh without mutating its geometry."""
    if "none" == weld_mode:
        weld_info = {"mode": weld_mode,
                     "duplicate_positions": bf.count_position_duplicates(vertices)}
    else:
        vertices, faces, merged, dropped = bf.weld(vertices, faces, weld_mode)
        weld_info = {"mode": weld_mode, "merged_vertices": merged,
                     "dropped_faces": dropped}
    edges = bf.boundary_edges(faces)
    loops = bf.loops_of(edges)
    components = bf.component_count(edges)

    degree = {}
    for a, b in edges:
        degree[a] = degree.get(a, 0) + 1
        degree[b] = degree.get(b, 0) + 1
    histogram = {}
    for value in degree.values():
        histogram[str(value)] = histogram.get(str(value), 0) + 1
    histogram = {key: histogram[key] for key in sorted(histogram, key=int)}
    non_degree2 = sorted(vertex for vertex, value in degree.items() if value != 2)

    all_edge_use = bf.all_edges(faces)
    lengths = [bf.length(bf.subtract(vertices[b], vertices[a])) for a, b in all_edge_use]
    mean_edge = sum(lengths) / len(lengths) if lengths else 0.0

    loop_rows = [_loop_row(vertices, loop, index) for index, loop in enumerate(loops)]
    stats = {
        "path": path,
        "vertices": len(vertices),
        "faces": len(faces),
        "weld": weld_info,
        "boundary_edges": len(edges),
        "loop_walk_count": len(loops),
        "boundary_component_count": components,
        "walk_component_gap": len(loops) - components,
        "boundary_vertex_degree_histogram": histogram,
        "non_degree2_boundary_vertices": len(non_degree2),
        "mean_edge_length": mean_edge,
        "loops": loop_rows,
    }
    internal = {"vertices": vertices, "faces": faces, "edges": edges, "loops": loops}
    return stats, internal


def compare(input_stats, input_internal, output_stats, output_internal, match_tolerance):
    """Match output walks to input rims and list missing/new/fragmented borders."""
    input_vertices = input_internal["vertices"]
    output_vertices = output_internal["vertices"]
    reference_segments = input_internal["edges"]
    reference_loops = input_internal["loops"]
    output_loops = output_internal["loops"]
    output_edges = output_internal["edges"]

    mean_output_edge = output_stats["mean_edge_length"]
    tolerance = match_tolerance * mean_output_edge if mean_output_edge > 0.0 else 0.0

    segment_rim = {}
    for rim_index, loop in enumerate(reference_loops):
        count = len(loop)
        for i in range(count):
            segment_rim[bf.edge_key(loop[i], loop[(i + 1) % count])] = rim_index
    rim_of_segment = [segment_rim.get(segment, -1) for segment in reference_segments]

    border = bf.BorderIndex(input_vertices, reference_segments) if reference_segments else None
    covered_segments = [set() for _ in reference_loops]
    rim_to_output_loops = {rim: [] for rim in range(len(reference_loops))}
    loop_matched_rims = {}
    output_loop_rows = []
    new_loops = []

    for loop_index, loop in enumerate(output_loops):
        count = len(loop)
        distances = []
        votes = {}
        near_votes = {}
        on_border = 0
        for i in range(count):
            a = loop[i]
            b = loop[(i + 1) % count]
            pa, pb = output_vertices[a], output_vertices[b]
            midpoint = ((pa[0] + pb[0]) * 0.5, (pa[1] + pb[1]) * 0.5, (pa[2] + pb[2]) * 0.5)
            if None == border:
                continue
            distance, segment_index, _closest = border.nearest(midpoint)
            distances.append(distance)
            if None == segment_index:
                continue
            rim = rim_of_segment[segment_index] if segment_index < len(rim_of_segment) else -1
            if rim >= 0:
                # Vote with every edge, exactly like boundary_fidelity.py's per-loop
                # majority; the tolerance only decides whether a walk lies on the
                # input border at all (a sealed opening can leave a loop far away).
                votes[rim] = votes.get(rim, 0) + 1
                if distance <= tolerance:
                    on_border += 1
                    near_votes[rim] = near_votes.get(rim, 0) + 1
                    covered_segments[rim].add(segment_index)

        on_border_fraction = on_border / count if count else 0.0
        attached = bool(near_votes) and on_border * 2 >= count
        best_rim = None
        matched_rims = []
        if attached:
            # Ownership is decided by the edges that actually lie on the border;
            # edges beyond the tolerance must not steal the majority from the
            # rim this walk really follows.
            best_rim = max(near_votes, key=lambda rim: (near_votes[rim], -rim))
            minimum_shared_votes = max(2, (on_border + 2) // 3)
            matched_rims = sorted(
                rim for rim, value in near_votes.items()
                if rim == best_rim or value >= minimum_shared_votes)
        distance_in_edges = ([value / mean_output_edge if mean_output_edge > 0.0 else 0.0
                              for value in distances] if distances else [])
        row = {
            "loop": loop_index,
            "edges": count,
            "length": bf.loop_length(output_vertices, loop),
            "center": [sum(output_vertices[vertex][axis] for vertex in loop) / count
                       for axis in range(3)] if count else [0.0, 0.0, 0.0],
            "on_input_border_edges": on_border,
            "on_border_fraction": on_border_fraction,
            "distance_p50_in_output_edges": bf.quantile(distance_in_edges, 0.50)
                if distance_in_edges else None,
            "distance_p95_in_output_edges": bf.quantile(distance_in_edges, 0.95)
                if distance_in_edges else None,
            "distance_max_in_output_edges": max(distance_in_edges)
                if distance_in_edges else None,
            "matched_rim": best_rim,
            "matched_rims": matched_rims,
            "rim_votes": {str(rim): votes[rim] for rim in sorted(votes)},
            "near_border_rim_votes": {str(rim): near_votes[rim] for rim in sorted(near_votes)},
            "status": "matched" if attached else "new",
        }
        output_loop_rows.append(row)
        if attached:
            loop_matched_rims[loop_index] = matched_rims
            for rim in matched_rims:
                rim_to_output_loops[rim].append(loop_index)
        else:
            reason = "closed_input" if None == border else (
                "no_on_border_edge" if not on_border else "below_half_on_border")
            new_row = dict(row)
            new_row["reason"] = reason
            new_loops.append(new_row)

    missing_rims = []
    fragmented_rims = []
    merged_rims = []
    rim_rows = []
    for rim_index, loop in enumerate(reference_loops):
        loop_row = input_stats["loops"][rim_index]
        loop_indices = rim_to_output_loops.get(rim_index, [])
        shared_loops = [index for index in loop_indices
                        if len(loop_matched_rims.get(index, [])) > 1]
        covered = len(covered_segments[rim_index])
        covered_fraction = covered / len(loop) if loop else 0.0
        row = {
            "rim": rim_index,
            "input_edges": len(loop),
            "input_length": loop_row["length"],
            "input_center": loop_row["center"],
            "output_loops": loop_indices,
            "shared_output_loops": shared_loops,
            "covered_input_segments": covered,
            "covered_fraction": covered_fraction,
        }
        rim_rows.append(row)
        if not loop_indices:
            missing_rims.append(row)
        elif len(loop_indices) > 1:
            fragmented_rims.append(row)
        if shared_loops:
            merged_rims.append(row)

    # Boundary graph vertices of degree != 2 are what make a walk split or touch.
    red_reasons = []
    walk_delta = output_stats["loop_walk_count"] - input_stats["loop_walk_count"]
    component_delta = (output_stats["boundary_component_count"]
                       - input_stats["boundary_component_count"])
    edge_delta = output_stats["boundary_edges"] - input_stats["boundary_edges"]
    if walk_delta != 0:
        red_reasons.append("walk count %d -> %d" % (
            input_stats["loop_walk_count"], output_stats["loop_walk_count"]))
    if missing_rims:
        red_reasons.append("%d input rim(s) missing" % len(missing_rims))
    if new_loops:
        red_reasons.append("%d new output loop(s)" % len(new_loops))
    if fragmented_rims:
        red_reasons.append("%d input rim(s) fragmented" % len(fragmented_rims))
    if merged_rims:
        red_reasons.append("%d input rim(s) merged into a shared output walk"
                           % len(merged_rims))

    warnings = []
    if red_reasons:
        status = "red"
    elif component_delta != 0:
        status = "warn"
        warnings.append("component count %d -> %d while walks are conserved" % (
            input_stats["boundary_component_count"], output_stats["boundary_component_count"]))
    else:
        status = "green"

    conservation = {
        "status": status,
        "red_reasons": red_reasons,
        "warnings": warnings,
        "walk_delta": walk_delta,
        "component_delta": component_delta,
        "edge_delta": edge_delta,
        "matched_rims": len(reference_loops) - len(missing_rims),
        "missing_rims": missing_rims,
        "new_loops": new_loops,
        "fragmented_rims": fragmented_rims,
        "merged_rims": merged_rims,
        "rims": rim_rows,
        "output_loops": output_loop_rows,
        "match_tolerance_output_edges": match_tolerance,
        "match_tolerance_distance": tolerance,
    }
    return conservation


def _public(stats):
    return {key: value for key, value in stats.items() if not key.startswith("_")}


def run_case(label, input_path, output_path, weld_mode, weld_input_mode, match_tolerance, *, source_fidelity=False):
    source = bf.load_mesh(input_path)
    target = bf.load_mesh(output_path)
    input_stats, input_internal = analyze_geometry(input_path, *source, weld_input_mode)
    output_stats, output_internal = analyze_geometry(output_path, *target, weld_mode)
    conservation = compare(input_stats, input_internal, output_stats, output_internal,
                           match_tolerance)
    result = {
        "label": label,
        "input": _public(input_stats),
        "output": _public(output_stats),
        "conservation": conservation,
    }
    if source_fidelity:
        raw = (input_stats, input_internal) if weld_input_mode == "exact" else analyze_geometry(
            input_path, *source, "exact")
        remesh = (output_stats, output_internal) if weld_mode == "exact" else analyze_geometry(
            output_path, *target, "exact")
        result["source_fidelity"] = rim_fidelity.measure(*raw, *remesh)
    return result


def print_case(case):
    label = case["label"]
    source = case["input"]
    target = case["output"]
    conservation = case["conservation"]
    status = conservation["status"].upper()
    print("[%s] %s  input edges=%d walk=%d comp=%d  ->  output edges=%d walk=%d comp=%d  "
          "delta edges=%+d walk=%+d comp=%+d" % (
              label, status,
              source["boundary_edges"], source["loop_walk_count"],
              source["boundary_component_count"],
              target["boundary_edges"], target["loop_walk_count"],
              target["boundary_component_count"],
              conservation["edge_delta"], conservation["walk_delta"],
              conservation["component_delta"]))
    for reason in conservation["red_reasons"]:
        print("    red: %s" % reason)
    for warning in conservation["warnings"]:
        print("    warn: %s" % warning)
    for row in conservation["missing_rims"]:
        print("    missing rim %d: edges=%d length=%.6g covered=%d/%d segments (%.0f%%) "
              "no output walk" % (
                  row["rim"], row["input_edges"], row["input_length"],
                  row["covered_input_segments"], row["input_edges"],
                  100.0 * row["covered_fraction"]))
    for row in conservation["fragmented_rims"]:
        print("    fragmented rim %d: edges=%d length=%.6g -> output loops %s "
              "(covered=%d/%d segments)" % (
                  row["rim"], row["input_edges"], row["input_length"],
                  row["output_loops"], row["covered_input_segments"],
                  row["input_edges"]))
    for row in conservation.get("merged_rims", []):
        print("    merged rim %d: edges=%d length=%.6g -> output loops %s share "
              "a walk with another input rim (covered=%d/%d segments)" % (
                  row["rim"], row["input_edges"], row["input_length"],
                  row["output_loops"], row["covered_input_segments"],
                  row["input_edges"]))
    for row in conservation["new_loops"]:
        p50 = row["distance_p50_in_output_edges"]
        p50_text = "n/a" if p50 is None else "%.2f" % p50
        print("    new output loop %d: edges=%d length=%.6g on_border=%d/%d "
              "p50dist=%s output_edges reason=%s" % (
                  row["loop"], row["edges"], row["length"],
                  row["on_input_border_edges"], row["edges"], p50_text, row["reason"]))


    if "source_fidelity" in case:
        fidelity = case["source_fidelity"]
        print(f"    Source rim fidelity: {fidelity['status'].upper()}")
        for reason in fidelity["reasons"]:
            print(f"      {reason}")


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--input", help="the asset handed to the remesher")
    parser.add_argument("--output", help="the quad mesh it produced")
    parser.add_argument("--label", help="name for the single --input/--output case")
    parser.add_argument("--case", nargs=3, action="append",
                        metavar=("LABEL", "INPUT", "OUTPUT"),
                        help="repeatable: compare one named input/output pair")
    parser.add_argument("--weld", choices=("exact", "1e-6", "none"), default="exact",
                        help="merge duplicate positions of the OUTPUT before measuring "
                             "(default exact, matching boundary_fidelity.py)")
    parser.add_argument("--weld-input", choices=("none", "exact", "1e-6"),
                        default="none",
                        help="weld the INPUT too (default none: seam duplicates are "
                             "real border edges to the remesher)")
    parser.add_argument("--match-tolerance", type=float, default=2.0,
                        help="distance in output edge lengths for an edge to count as "
                             "on the input border (default 2.0)")
    parser.add_argument("--json", help="write the per-asset report here")
    parser.add_argument("--strict-fidelity", action="store_true",
                        help="require measured one-to-one rim correspondence and displacement")
    parser.add_argument("--strict", action="store_true",
                        help="exit 1 if any case is red")
    args = parser.parse_args(argv)

    if args.case:
        if args.input or args.output:
            parser.error("use either --input/--output or --case, not both")
        cases = list(args.case)
    else:
        if not args.input or not args.output:
            parser.error("provide --input and --output, or one or more --case LABEL INPUT OUTPUT")
        label = args.label or ("%s -> %s" % (os.path.basename(args.input),
                                               os.path.basename(args.output)))
        cases = [(label, args.input, args.output)]

    try:
        results = [run_case(label, input_path, output_path, args.weld, args.weld_input,
                            args.match_tolerance, source_fidelity=args.strict_fidelity)
                   for label, input_path, output_path in cases]
    except (OSError, ValueError, IndexError, bf.UnsupportedPrimitive, bf.GltfError) as problem:
        print("boundary_conservation: %s" % problem, file=sys.stderr)
        return 2

    for case in results:
        print_case(case)

    if args.json:
        report = {
            "weld": args.weld,
            "weld_input": args.weld_input,
            "match_tolerance_output_edges": args.match_tolerance,
            "definitions": DEFINITIONS,
            "cases": results,
        }
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(report, handle, indent=2)

    if args.strict and any(case["conservation"]["status"] == "red" for case in results):
        return 1
    if args.strict_fidelity and any(case["source_fidelity"]["status"] != "pass" for case in results):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
