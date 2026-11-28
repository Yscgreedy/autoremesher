#!/usr/bin/env python3
"""Two independence tests on the FR-DP design matrix.

Where the matrix comes from (P2-REFACTOR-PLAN.md F9, 2026-11-28): audit/axiom/matrix.json,
one copy.  --check compares that file cell by cell with the table in ARCHITECTURE.md.
Before this, the matrix was a Python literal in this file, so the two "tests" re-tested a
hand-typed table and could not notice the document drifting away from it.

Test 1 - prefix (weak lower triangular): can FRs and DPs be ordered so that every X sits
at or below the diagonal?  Greedy: place an FR whose unplaced columns number <= 1.

Test 2 - leaf elimination (unique owner): repeatedly remove a DP that only one remaining
FR depends on, together with that FR.  If every row goes, no DP is shared as the *last*
thing to change for two FRs, i.e. the dependencies can be ordered without a cycle.

The matrix is located by its header row (DP1..DP11), not by a section number, so moving
the table inside the document cannot silently disable the check.

Usage
    python audit/triangulate.py            # test 1, test 2, verdict
    python audit/triangulate.py --check    # matrix.json == ARCHITECTURE.md table

Exit codes: 0 the requested work ran (the verdict itself is a report, not an exit code);
1 --check found a disagreement; 2 the matrix file or the document cannot be parsed.
"""

import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
MATRIX_PATH = os.path.join(HERE, "axiom", "matrix.json")
DOC_PATH = os.path.join(ROOT, "ARCHITECTURE.md")

FILLED = "X"
EMPTY = "\u00b7"  # the middle dot the document uses for "no dependency"


# ------------------------------------------------------------------------ matrix.json


def load_matrix(path):
    with open(path, "r", encoding="utf-8") as handle:
        document = json.load(handle)
    columns = document["dp"]
    rows = {}
    for row in document["rows"]:
        cells = row["cells"]
        if len(cells) != len(columns):
            raise ValueError("%s: %s has %d cell(s) for %d DP(s)"
                             % (path, row["fr"], len(cells), len(columns)))
        for cell in cells:
            if cell not in (FILLED, EMPTY):
                raise ValueError("%s: %s has an unknown cell %r (want %r or %r)"
                                 % (path, row["fr"], cell, FILLED, EMPTY))
        # "FR1  input parse + measure": the historical label width keeps the report aligned
        rows["%-4s %s" % (row["fr"], row["name"])] = [column for column, cell
                                                      in zip(columns, cells) if cell == FILLED]
    return document, rows


# --------------------------------------------------------------- the tests (unchanged)


def test_prefix(matrix, out):
    out.append("test 1 - prefix order (weak lower triangular)")
    rows, assigned, placed = dict(matrix), set(), []
    while rows:
        pick = None
        for name, cols in rows.items():
            fresh = [c for c in cols if c not in assigned]
            if len(fresh) <= 1:
                pick = (name, fresh)
                break
        if pick is None:
            break
        name, fresh = pick
        assigned |= set(fresh)
        placed.append(name)
        del rows[name]
    out.append("  placed %d/%d, triangularisable = %s"
               % (len(placed), len(matrix), not rows))
    for name, cols in rows.items():
        out.append("    stuck: %-34s needs %s" % (name, cols))
    return not rows


def test_leaf(matrix, out):
    out.append("test 2 - leaf elimination (one owner per DP)")
    rows, order = dict(matrix), []
    while rows:
        owners = {}
        for name, cols in rows.items():
            for c in cols:
                owners.setdefault(c, []).append(name)
        leaf = next(((c, names[0]) for c, names in sorted(owners.items()) if len(names) == 1), None)
        if leaf is None:
            break
        dp, fr = leaf
        order.append((fr, dp))
        del rows[fr]
    out.append("  eliminated %d/%d rows" % (len(order), len(matrix)))
    for fr, dp in order:
        out.append("    %-34s <- last DP %s" % (fr, dp))
    out.append("  remaining rows: %s" % (sorted(rows) if rows else "none"))
    out.append("")
    out.append("verdict: %s" % ("acyclic unique-owner order exists (decoupled, not strictly "
                                "lower triangular)" if not rows
                                else "an irreducible core remains"))
    return not rows


# ------------------------------------------------------------- ARCHITECTURE.md, parsed


def split_row(line):
    text = line.strip()
    if not text.startswith("|"):
        return None
    if text.endswith("|"):
        text = text[:-1]
    return [cell.strip() for cell in text[1:].split("|")]


def token(cell):
    """A filled cell -> X, an empty one (middle dot, '.', '0', '-') -> nothing, else as-is."""
    value = cell.replace("**", "").replace("\\*", "*").strip()
    if value.lower() == "x":
        return FILLED
    if value in (EMPTY, ".", "0", "-"):
        return EMPTY
    return value


def parse_document(path):
    """The table is found by its DP header, so a section renumber cannot hide it."""
    with open(path, "r", encoding="utf-8") as handle:
        lines = handle.read().splitlines()
    start = None
    columns = None
    for index, line in enumerate(lines):
        cells = split_row(line)
        if not cells:
            continue
        ids = [match.group(1) for match in (re.match(r"^(DP\d+)", cell) for cell in cells) if match]
        if len(ids) >= 2 and ids == ["DP%d" % (n + 1) for n in range(len(ids))]:
            start, columns = index, ids
            break
    if start is None:
        raise ValueError("%s: no table whose header is DP1..DPn" % path)

    rows, sums = [], None
    for line in lines[start + 1:]:
        cells = split_row(line)
        if cells is None:
            break
        if all(set(cell) <= set("-: ") for cell in cells):
            continue
        first = cells[0].replace("*", "").strip()
        if first.startswith("FR"):
            rows.append((first, [token(cell) for cell in cells[1:]]))
        elif first.startswith("\u5217\u548c") or first.startswith("column sum"):
            sums = []
            for cell in cells[1:]:
                digits = re.sub(r"[^0-9]", "", cell)
                sums.append(int(digits) if digits else None)
        else:
            break
    return columns, rows, sums


def column_totals(columns, rows):
    totals = {column: 0 for column in columns}
    for _, cells in rows:
        for column, cell in zip(columns, cells):
            if cell == FILLED:
                totals[column] += 1
    return totals


def check(matrix_path, doc_path):
    with open(matrix_path, "r", encoding="utf-8") as handle:
        document = json.load(handle)
    json_columns = document["dp"]
    json_rows = [(row["fr"], row["cells"]) for row in document["rows"]]
    doc_columns, doc_rows, doc_sums = parse_document(doc_path)

    problems = []
    if json_columns != doc_columns:
        problems.append("DP columns: matrix.json %s, %s %s"
                        % (json_columns, os.path.basename(doc_path), doc_columns))
    json_ids = [fr for fr, _ in json_rows]
    doc_ids = [fr for fr, _ in doc_rows]
    if json_ids != doc_ids:
        problems.append("FR rows: matrix.json %s, %s %s"
                        % (json_ids, os.path.basename(doc_path), doc_ids))
    if not problems:
        for (fr, cells), (_, doc_cells) in zip(json_rows, doc_rows):
            for column, cell, doc_cell in zip(json_columns, cells, doc_cells):
                if cell != doc_cell:
                    problems.append("%s x %s: matrix.json %r, document %r"
                                    % (fr, column, cell, doc_cell))
        totals = column_totals(json_columns, json_rows)
        if doc_sums is not None:
            for column, total, stated in zip(json_columns, [totals[c] for c in json_columns],
                                             doc_sums):
                if stated is not None and stated != total:
                    problems.append("%s column sum: matrix.json %d, document %d"
                                    % (column, total, stated))
        total = sum(totals.values())
        if document.get("x_total") is not None and document["x_total"] != total:
            problems.append("x_total: matrix.json says %r, its cells hold %d"
                            % (document["x_total"], total))
        with open(doc_path, "r", encoding="utf-8") as handle:
            prose = re.search("X \u5171 \\*\\*(\\d+)\\*\\*", handle.read())
        if prose and int(prose.group(1)) != total:
            problems.append("X total in the prose: document says %s, the cells hold %d"
                            % (prose.group(1), total))

    print("check: %s vs %s" % (os.path.relpath(matrix_path, ROOT).replace(os.sep, "/"),
                               os.path.basename(doc_path)))
    print("  %d FR x %d DP, %d X" % (len(json_rows), len(json_columns),
                                     sum(column_totals(json_columns, json_rows).values())))
    if problems:
        print("check: FAIL")
        for item in problems:
            print("  " + item)
        return 1
    print("check: OK (cells, column sums and X total agree)")
    return 0


# ------------------------------------------------------------------------------ report


def main():
    parser = argparse.ArgumentParser(description="Independence tests on the FR-DP matrix.")
    parser.add_argument("--check", action="store_true",
                        help="compare audit/axiom/matrix.json with the ARCHITECTURE.md table")
    parser.add_argument("--matrix", default=MATRIX_PATH, help="matrix JSON (default %(default)s)")
    parser.add_argument("--doc", default=DOC_PATH, help="document (default %(default)s)")
    options = parser.parse_args()

    try:
        if options.check:
            return check(options.matrix, options.doc)
        _, matrix = load_matrix(options.matrix)
    except (OSError, ValueError, KeyError) as error:
        print("triangulate: %s" % error, file=sys.stderr)
        return 2

    out = []
    test_prefix(matrix, out)
    out.append("")
    test_leaf(matrix, out)
    out.append("")
    out.append("matrix: %s (%d FR x %d X); --check compares it with the document"
               % (os.path.relpath(options.matrix, ROOT).replace(os.sep, "/"),
                  len(matrix), sum(len(cols) for cols in matrix.values())))
    print("\n".join(out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
