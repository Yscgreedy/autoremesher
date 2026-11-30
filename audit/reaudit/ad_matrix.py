#!/usr/bin/env python3
"""Independence tests and Suh's two measures, on one FR-DP design matrix.

The audited matrix is audit/reaudit/ad_matrix.json (this round's re-derivation).
audit/axiom/matrix.json is read through the same code path with --matrix, so the
difference between the two verdicts is never a difference between two scripts.

Tests
  1  prefix placeability (greedy, the historical reading) - place a row whose
     unplaced columns number <= 1; the historical test, kept for comparability.
  2  prefix placeability (exact) - the same question answered by a search over
     subsets instead of a greedy first fit, so "greedy got stuck" is not reported
     as "impossible".  A row set that can be fully placed is lower triangular in
     some order: decoupled, no change sequence needs a second owner.
  3  leaf elimination - repeatedly remove a DP that exactly one remaining FR
     depends on, with that FR.  It answers "is there a change order in which each
     step has one owner"; it stalls when no column has one owner.
  4  reangularity   R = prod_{i<j} sqrt(1 - cos^2(theta_ij)) over DP columns.
     R = 1 means orthogonal columns (no DP serves two FRs' shared interest).
  5  semangularity  S = prod_i a_i,sigma(i) / ||a_i|| after the best one-to-one
     assignment.  On a 0/1 matrix S only depends on the row degrees once a perfect
     matching exists: S = prod 1/sqrt(rowdeg_i).  Reported only when every row can
     be matched; S = 0 otherwise.  Suh defines S for a square matrix, so the
     assignment is the honest generalisation and the number stays comparable.

Verdict
  uncoupled  every FR depends on at most one DP and no DP is shared
  decoupled  the matrix is triangularisable (test 2 succeeds)
  coupled    neither

Usage
    python audit/reaudit/ad_matrix.py                  # this round's matrix
    python audit/reaudit/ad_matrix.py --compare        # + audit/axiom/matrix.json
    python audit/reaudit/ad_matrix.py --matrix audit/axiom/matrix.json --symbols X
    python audit/reaudit/ad_matrix.py --check          # validate cells and evidence

Exit codes: 0 ran; 1 --check failed; 2 the matrix cannot be read.
"""

import argparse
import itertools
import json
import math
import os
import sys

for _s in (sys.stdout, sys.stderr):
    if hasattr(_s, "reconfigure"):
        _s.reconfigure(encoding="utf-8", errors="replace")

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
MINE = os.path.join(HERE, "ad_matrix.json")
OLD = os.path.join(ROOT, "audit", "axiom", "matrix.json")

EMPTY = "\u00b7"
SYMBOLS = ("X", "D", "C")


def rel(path):
    return os.path.relpath(path, ROOT).replace(os.sep, "/")


def load(path):
    """(document, dp ids, [(fr, name, [symbol per dp])]) for either matrix shape."""
    with open(path, "r", encoding="utf-8") as handle:
        document = json.load(handle)
    dp = document.get("dp") or []
    if not dp:
        raise ValueError("%s: no dp list" % path)
    rows = []
    for row in document["rows"]:
        cells = row["cells"]
        if isinstance(cells, dict):
            cells = [cells.get(dp_id, EMPTY) for dp_id in dp]
        symbols = []
        for cell in cells:
            if isinstance(cell, dict):
                symbols.append(cell.get("symbol", EMPTY))
            else:
                symbols.append(str(cell).strip())
        if len(symbols) != len(dp):
            raise ValueError("%s: %s has %d cells for %d DPs"
                             % (path, row.get("fr"), len(symbols), len(dp)))
        rows.append((row["fr"], row.get("name", ""), symbols))
    return document, dp, rows


def counted(rows, dp, symbols):
    """[(fr, [dp ids with a counted symbol])] - the matrix the tests run on."""
    out = []
    for fr, _name, cells in rows:
        out.append((fr, [dp_id for dp_id, cell in zip(dp, cells) if cell in symbols]))
    return out


def degrees(rows):
    return {fr: len(cols) for fr, cols in rows}


def column_sums(rows, dp):
    sums = {dp_id: 0 for dp_id in dp}
    for _fr, cols in rows:
        for dp_id in cols:
            sums[dp_id] += 1
    return sums


# ------------------------------------------------------------------ test 1 and 2


def prefix_greedy(rows):
    remaining = dict(rows)
    assigned, placed = set(), []
    while remaining:
        pick = None
        for fr, cols in remaining.items():
            fresh = [c for c in cols if c not in assigned]
            if len(fresh) <= 1:
                pick = (fr, fresh)
                break
        if pick is None:
            break
        fr, fresh = pick
        assigned |= set(fresh)
        placed.append(fr)
        del remaining[fr]
    return placed, list(remaining)


def prefix_exact(rows):
    """Can every row be placed in an order where each adds at most one new column?

    Exhaustive over subsets: state = set of placed rows; the union of their columns
    is a function of the state, so 2^n states settle the question exactly.  n <= 20
    here; the guard only refuses a matrix where the search would be pointless.
    """
    order = list(rows)
    n = len(order)
    if n > 20:
        raise ValueError("prefix_exact: %d rows is beyond the exact search" % n)
    # Columns as bits, so "how many new columns does this row add" is a popcount.
    columns = sorted({dp_id for _fr, cols in order for dp_id in cols})
    position = {dp_id: index for index, dp_id in enumerate(columns)}
    row_masks = [sum(1 << position[dp_id] for dp_id in cols) for _fr, cols in order]
    full = (1 << n) - 1
    union = [0] * (1 << n)
    for mask in range(1, 1 << n):
        low = mask & -mask
        index = low.bit_length() - 1
        union[mask] = union[mask ^ low] | row_masks[index]
    reached = [False] * (1 << n)
    parent = [None] * (1 << n)
    reached[0] = True
    for mask in range(1 << n):
        if not reached[mask]:
            continue
        for index in range(n):
            bit = 1 << index
            if mask & bit:
                continue
            fresh = row_masks[index] & ~union[mask]
            if fresh and fresh & (fresh - 1) == 0 or fresh == 0:
                if not reached[mask | bit]:
                    reached[mask | bit] = True
                    parent[mask | bit] = (mask, index)
    if not reached[full]:
        best, best_mask = 0, 0
        for mask in range(1 << n):
            if reached[mask] and bin(mask).count("1") > best:
                best, best_mask = bin(mask).count("1"), mask
        placed = []
        while best_mask:
            prev, index = parent[best_mask]
            placed.append(order[index][0])
            best_mask = prev
        return list(reversed(placed)), [fr for fr, _ in order if fr not in placed]
    placed, mask = [], full
    while mask:
        prev, index = parent[mask]
        placed.append(order[index][0])
        mask = prev
    return list(reversed(placed)), []


def leaf_elimination(rows):
    remaining = dict(rows)
    order = []
    while remaining:
        owners = {}
        for fr, cols in remaining.items():
            for dp_id in cols:
                owners.setdefault(dp_id, []).append(fr)
        leaf = next(((dp_id, names[0]) for dp_id, names in sorted(owners.items())
                     if len(names) == 1), None)
        if leaf is None:
            break
        dp_id, fr = leaf
        order.append((fr, dp_id))
        del remaining[fr]
    return order, list(remaining)


# ------------------------------------------------------------------ Suh measures


def reangularity(rows, dp, symbols):
    columns = {}
    for dp_id in dp:
        columns[dp_id] = [1 if dp_id in cols else 0 for _fr, cols in rows]
    used = [dp_id for dp_id in dp if any(columns[dp_id])]
    value = 1.0
    worst = None
    pairs = 0
    for left, right in itertools.combinations(used, 2):
        pairs += 1
        a, b = columns[left], columns[right]
        dot = sum(x * y for x, y in zip(a, b))
        na = sum(x * x for x in a) ** 0.5
        nb = sum(y * y for y in b) ** 0.5
        cosine = dot / (na * nb) if na and nb else 0.0
        factor = max(0.0, 1.0 - cosine * cosine) ** 0.5
        if worst is None or factor < worst[1]:
            worst = ((left, right), factor)
        value *= factor
    return value, worst, len(used), pairs


def semangularity(rows, dp):
    """Max-cardinality matching of rows to distinct columns, then prod 1/sqrt(rowdeg)."""
    filled = [[dp_id for dp_id in cols] for _fr, cols in rows]
    match = {}          # dp -> row index

    def augment(row, seen):
        for dp_id in filled[row]:
            if dp_id in seen:
                continue
            seen.add(dp_id)
            if dp_id not in match or augment(match[dp_id], seen):
                match[dp_id] = row
                return True
        return False

    matched = sum(1 for row in range(len(rows)) if augment(row, set()))
    if matched < len(rows):
        return 0.0, matched, len(rows)
    value = 1.0
    for _fr, cols in rows:
        value *= 1.0 / (len(cols) ** 0.5) if cols else 0.0
    return value, matched, len(rows)


# ------------------------------------------------------------------------ report


def analyse(path, symbols, excluded=()):
    document, dp, rows = load(path)
    if excluded:
        rows = [(fr, name, [EMPTY if dp_id in excluded else cell
                            for dp_id, cell in zip(dp, cells)])
                for fr, name, cells in rows]
    counted_rows = counted(rows, dp, symbols)
    filled = sum(len(cols) for _fr, cols in counted_rows)
    total_cells = len(rows) * len(dp)
    col_sums = column_sums(counted_rows, dp)
    row_degrees = degrees(counted_rows)

    greedy_placed, greedy_left = prefix_greedy(counted_rows)
    exact_placed, exact_left = prefix_exact(counted_rows)
    leaf_order, leaf_left = leaf_elimination(counted_rows)
    reang, worst, used_columns, pairs = reangularity(counted_rows, dp, symbols)
    semang, matched, nrows = semangularity(counted_rows, dp)

    single_owner = all(degree <= 1 for degree in row_degrees.values()) and \
        all(sum_ <= 1 for sum_ in col_sums.values())
    if single_owner:
        verdict = "uncoupled"
    elif not exact_left:
        verdict = "decoupled"
    else:
        verdict = "coupled"

    return {
        "matrix": rel(path),
        "dp_count": len(dp),
        "fr_count": len(rows),
        "symbols_counted": "".join(symbols),
        "excluded_dp": list(excluded),
        "filled": filled,
        "density": round(100.0 * filled / total_cells, 1),
        "cells_total": total_cells,
        "row_degrees": row_degrees,
        "column_sums": col_sums,
        "greedy_prefix": {"placed": len(greedy_placed), "stuck": greedy_left},
        "exact_prefix": {"placed": len(exact_placed), "stuck": exact_left,
                         "order": exact_placed},
        "leaf": {"eliminated": len(leaf_order), "order": leaf_order,
                 "remaining": leaf_left},
        "reangularity": round(reang, 6),
        # Suh's R is a product of one factor per column pair, so it shrinks with the
        # matrix size alone.  The geometric mean of those factors is the size-free
        # reading: 1.0 = orthogonal columns, 0 = two columns identical.
        "reangularity_log10": (round(math.log10(reang), 3) if reang > 0 else None),
        "reangularity_pair_geomean": (round(reang ** (1.0 / pairs), 6) if pairs else None),
        "reangularity_pairs": pairs,
        "reangularity_worst_pair": worst,
        "reangularity_columns": used_columns,
        "semangularity": round(semang, 6),
        "semangularity_log10": (round(math.log10(semang), 3) if semang > 0 else None),
        "semangularity_matched": "%d/%d" % (matched, nrows),
        "verdict": verdict,
    }


def print_report(result):
    print("matrix      %s  (%d FR x %d DP, counting %s)"
          % (result["matrix"], result["fr_count"], result["dp_count"],
             result["symbols_counted"]))
    print("filled      %d / %d cells, density %.1f%%"
          % (result["filled"], result["cells_total"], result["density"]))
    print("row degrees %s" % ", ".join("%s=%d" % item for item in result["row_degrees"].items()))
    print("column sums %s" % ", ".join("%s=%d" % item for item in result["column_sums"].items()))
    print("test 1 prefix greedy : placed %d/%d%s"
          % (result["greedy_prefix"]["placed"], result["fr_count"],
             "" if not result["greedy_prefix"]["stuck"] else
             "  stuck: " + ", ".join(result["greedy_prefix"]["stuck"])))
    print("test 2 prefix exact  : placed %d/%d%s"
          % (result["exact_prefix"]["placed"], result["fr_count"],
             "" if not result["exact_prefix"]["stuck"] else
             "  stuck: " + ", ".join(result["exact_prefix"]["stuck"])))
    if result["exact_prefix"]["order"]:
        print("            order: " + " -> ".join(result["exact_prefix"]["order"]))
    print("test 3 leaf          : eliminated %d/%d, remaining %s"
          % (result["leaf"]["eliminated"], result["fr_count"],
             ", ".join(result["leaf"]["remaining"]) or "none"))
    print("reangularity  R = %.3g over %d columns / %d pairs, log10 %s, "
          "per-pair geometric mean %.4f, worst pair %s"
          % (result["reangularity"], result["reangularity_columns"],
             result["reangularity_pairs"], result["reangularity_log10"],
             result["reangularity_pair_geomean"] or 0.0,
             result["reangularity_worst_pair"]))
    print("semangularity S = %.3g (log10 %s, rows matched %s)"
          % (result["semangularity"], result["semangularity_log10"],
             result["semangularity_matched"]))
    print("verdict     %s" % result["verdict"].upper())


def validate(path):
    document, dp, rows = load(path)
    problems = []
    evidence = document.get("evidence", {})
    evidenced = 0
    for fr, _name, cells in rows:
        for dp_id, cell in zip(dp, cells):
            if cell == EMPTY:
                continue
            text = evidence.get(fr, {}).get(dp_id, "")
            if not text:
                problems.append("%s x %s: %s without evidence" % (fr, dp_id, cell))
            else:
                evidenced += 1
    print("%s: %d filled cells, %d with evidence" % (rel(path), sum(
        1 for _fr, _n, cells in rows for cell in cells if cell != EMPTY), evidenced))
    for problem in problems:
        print("  " + problem)
    return 0 if not problems else 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--matrix", default=MINE)
    parser.add_argument("--symbols", default=None,
                        help="subset of XDC to count (default: the file's independence_symbols)")
    parser.add_argument("--exclude-dp", default="",
                        help="comma separated DP ids left out of the tests (a shared "
                             "constraint channel is not a design parameter)")
    parser.add_argument("--compare", action="store_true",
                        help="also run audit/axiom/matrix.json through the same tests")
    parser.add_argument("--check", action="store_true", help="validate cells and evidence")
    parser.add_argument("--json", default=None, help="write the result(s) here")
    args = parser.parse_args()

    if args.check:
        return validate(args.matrix)

    try:
        document, dp, rows = load(args.matrix)
    except (OSError, ValueError, KeyError) as error:
        print("cannot read %s: %s" % (args.matrix, error), file=sys.stderr)
        return 2
    symbols = args.symbols or document.get("independence_symbols", "XC")
    symbols = tuple(s for s in SYMBOLS if s in symbols.upper())

    excluded = tuple(part.strip() for part in args.exclude_dp.split(",") if part.strip())
    if excluded:
        print("excluding %s from the tests (kept in the matrix above)" % ", ".join(excluded))
    result = analyse(args.matrix, symbols, excluded)
    print_report(result)
    results = [result]

    if args.compare:
        print("")
        old_symbols = "XC"
        old = analyse(OLD, tuple(s for s in SYMBOLS if s in old_symbols))
        print_report(old)
        results.append(old)
        print("")
        print("difference  %s: %s (filled %d, R %.4f, S %.4f)"
              % (result["matrix"], result["verdict"], result["filled"],
                 result["reangularity"], result["semangularity"]))
        print("            %s: %s (filled %d, R %.4f, S %.4f)"
              % (old["matrix"], old["verdict"], old["filled"],
                 old["reangularity"], old["semangularity"]))
        shared = set(result["row_degrees"]) & set(old["row_degrees"])
        print("            shared FR ids: %d of %d/%d (labels are not comparable cell by cell)"
              % (len(shared), len(result["row_degrees"]), len(old["row_degrees"])))

    if args.json:
        with open(args.json, "w", encoding="utf-8") as handle:
            json.dump(results, handle, ensure_ascii=False, indent=2)
            handle.write("\n")
        print("wrote %s" % rel(args.json))
    return 0


if __name__ == "__main__":
    sys.exit(main())
