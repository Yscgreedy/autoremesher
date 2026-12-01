#!/usr/bin/env python3
"""Reading-sensitivity probe for the FR-DP design matrix.

Run:  python audit/axiom/probe_matrix_variants.py [--check]

audit/axiom/matrix.json is the only input of this probe: no cell is restated here.  A cell
carries the kind of the dependency:

    X  implementation coupling - change the DP and the delivered artefact changes
    D  definitional coupling   - the artefact is unchanged, its verdict is not
    C  contract echo           - artefact and verdict are unchanged, verifiability is not
    ·  no dependency

Both tests count independence_symbols ("XC"): a D cell leaves the artefact alone, so it
cannot carry an independence claim about the product.  The probe makes that reading, and
the two cells the document argues about, explicit instead of leaving them buried:

  a  XC baseline      the published matrix, counted on independence_symbols (X + C)
  b  X                implementation cells only
  c  XDC              every filled cell, D included
  d  FR2 by delivery  FR2 also reads DP6 and DP8 when its criterion is the number of
                      delivered faces instead of the solve prediction (ARCHITECTURE.md 4.3)
  e  minus FR5 x DP6  the cell that the narrow reading blamed for the whole verdict

What the numbers say: prefix order fails under every reading - no symbol set and neither
FR2 criterion lets every row through - so the axiom-one verdict depends on none of them.
Leaf elimination collapses as soon as C counts: it needs a column that exactly one row
occupies, this table has none, and e does not restore full elimination either.
--check asserts both statements.

Exit codes: 0 the probe ran (including when --check passes); 1 --check failed; 2 the matrix
file cannot be read.
"""

import argparse
import copy
import json
import os
import sys

for _stream in (sys.stdout, sys.stderr):
    if hasattr(_stream, "reconfigure"):
        _stream.reconfigure(encoding="utf-8", errors="replace")

HERE = os.path.dirname(os.path.abspath(__file__))
MATRIX_PATH = os.path.join(HERE, "matrix.json")

X, D, C = "X", "D", "C"
SYMBOLS = (X, D, C)
EMPTY = "\u00b7"
CELLS = frozenset(SYMBOLS + (EMPTY,))

PREFIX_KEYS = ("a", "b", "c", "d")   # every reading must keep failing prefix order
LEAF_KEY = "e"                       # and the retired counterfactual must not recover it


# ------------------------------------------------------------------------ matrix.json


def load_matrix(path):
    """{row label: {DP: symbol}} for the filled cells, plus the parsed document."""
    with open(path, "r", encoding="utf-8") as handle:
        document = json.load(handle)
    columns = document["dp"]
    if not columns:
        raise ValueError("%s: no DP columns" % path)
    rows = {}
    for row in document["rows"]:
        cells = row["cells"]
        if len(cells) != len(columns):
            raise ValueError("%s: %s has %d cell(s) for %d DP(s)"
                             % (path, row["fr"], len(cells), len(columns)))
        for column, cell in zip(columns, cells):
            if cell not in CELLS:
                raise ValueError("%s: %s x %s is %r; a cell is one of %s or %r"
                                 % (path, row["fr"], column, cell, " / ".join(SYMBOLS), EMPTY))
        rows["%-4s %s" % (row["fr"], row["name"])] = {column: cell for column, cell
                                                     in zip(columns, cells) if cell != EMPTY}
    return document, rows


def select(rows, symbols):
    """The DPs each FR depends on, counting only the given symbols."""
    return {name: [dp for dp, symbol in cells.items() if symbol in symbols]
            for name, cells in rows.items()}


def with_cells(rows, fr, add=(), remove=()):
    """One FR's row rewritten, everything else untouched: the probe's only kind of edit."""
    label = next((name for name in rows if name.split()[0] == fr), None)
    if label is None:
        raise ValueError("the matrix has no row %s" % fr)
    edited = copy.deepcopy(rows)
    for dp in add:
        edited[label][dp] = X
    for dp in remove:
        edited[label].pop(dp, None)
    return edited


# ------------------------------------------------------------------------------- tests


def prefix_order(rows):
    """Greedy: place a row whose unplaced columns number at most one. Returns (placed, left)."""
    assigned, placed = set(), []
    while rows:
        pick = None
        for name, cols in rows.items():
            fresh = [column for column in cols if column not in assigned]
            if len(fresh) <= 1:
                pick = (name, fresh)
                break
        if pick is None:
            break
        name, fresh = pick
        assigned |= set(fresh)
        placed.append(name)
        del rows[name]
    return placed, rows


def leaf_order(rows):
    """Remove a DP with exactly one remaining owner together with that owner. (order, left)."""
    order = []
    while rows:
        owners = {}
        for name, cols in rows.items():
            for column in cols:
                owners.setdefault(column, []).append(name)
        leaf = next(((column, names[0]) for column, names in sorted(owners.items())
                     if len(names) == 1), None)
        if leaf is None:
            break
        dp, fr = leaf
        order.append((fr, dp))
        del rows[fr]
    return order, rows


def variants(document, matrix):
    """The readings, in the order the report prints them."""
    published = document.get("independence_symbols") or "XC"
    return [
        ("a", "XC baseline (published matrix)", published, matrix),
        ("b", "X only", X, matrix),
        ("c", "XDC (every filled cell)", "XDC", matrix),
        ("d", "FR2 by delivery count (+DP6, DP8)", published,
         with_cells(matrix, "FR2", add=("DP6", "DP8"))),
        ("e", "baseline minus FR5 x DP6", published,
         with_cells(matrix, "FR5", remove=("DP6",))),
    ]


# ----------------------------------------------------------------------------- report


def check(results):
    """a/b/c/d keep failing prefix order; e does not bring leaf elimination back."""
    problems = []
    for key, symbols, placed, total, eliminated in results:
        if key in PREFIX_KEYS and placed >= total:
            problems.append("%s (%s): prefix order placed %d/%d - this reading made the "
                            "matrix triangularisable" % (key, symbols, placed, total))
        if key == LEAF_KEY and eliminated >= total:
            problems.append("%s (%s): leaf elimination recovered %d/%d - the retired control "
                            "line is back" % (key, symbols, eliminated, total))

    if problems:
        print("check: FAIL")
        for item in problems:
            print("  " + item)
        return 1

    prefix = ", ".join("%s %d/%d" % (key, placed, total)
                       for key, _, placed, total, _ in results if key in PREFIX_KEYS)
    eliminated, total = next((eliminated, total) for key, _, _, total, eliminated in results
                             if key == LEAF_KEY)
    print("check: OK")
    print("  prefix order fails under every reading (%s): the axiom-one verdict does not "
          "depend on the symbol set or on FR2's criterion" % prefix)
    print("  %s: leaf elimination %d/%d, %d/%d is not restored"
          % (LEAF_KEY, eliminated, total, total, total))
    return 0


def main():
    parser = argparse.ArgumentParser(
        description="Reading-sensitivity probe for the FR-DP design matrix.")
    parser.add_argument("--check", action="store_true",
                        help="assert that no reading moves the independence verdict")
    parser.add_argument("--matrix", default=MATRIX_PATH,
                        help="matrix JSON (default %(default)s)")
    options = parser.parse_args()

    try:
        document, matrix = load_matrix(options.matrix)
    except (OSError, ValueError, KeyError) as error:
        print("probe: %s" % error, file=sys.stderr)
        return 2

    print("%-3s %-38s %5s  %-12s %-12s %s"
          % ("", "variant", "cells", "prefix", "leaf", "counting"))
    results = []
    for key, title, symbols, rows in variants(document, matrix):
        counted = sum(len(cols) for cols in select(rows, symbols).values())
        placed, stuck_prefix = prefix_order(select(rows, symbols))
        order, stuck_leaf = leaf_order(select(rows, symbols))
        results.append((key, symbols, len(placed), len(rows), len(order)))
        print("%-3s %-38s %5d  %-12s %-12s %s"
              % (key, title, counted,
                 "%d/%d %s" % (len(placed), len(rows), "pass" if not stuck_prefix else "FAIL"),
                 "%d/%d %s" % (len(order), len(rows), "pass" if not stuck_leaf else "FAIL"),
                 symbols))
    print()
    print("cells: filled cells counted by that reading.  (d) and (e) are edits of the "
          "published matrix; the other three read the same cells through a different symbol set.")

    if options.check:
        print()
        return check(results)
    return 0


if __name__ == "__main__":
    sys.exit(main())
