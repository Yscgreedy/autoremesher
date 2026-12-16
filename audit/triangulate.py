#!/usr/bin/env python3
"""Two independence tests on the FR-DP design matrix.

audit/axiom/matrix.json is the single copy of the matrix (P2-REFACTOR-PLAN.md F9).
--check compares it with the table in ARCHITECTURE.md 2.3 cell by cell, together with the
three 列和 rows and the totals the file declares about itself.

A cell carries the kind of the dependency, not just "filled or not":

    X  implementation coupling - change the DP and the delivered artefact changes
    D  definitional coupling   - the artefact is unchanged, its verdict is not
    C  contract echo           - artefact and verdict are unchanged, verifiability is not
    ·  no dependency

The symbols the two tests count are declared by independence_symbols ("XC").  A D cell
leaves the artefact alone, so it cannot carry an independence claim about the product and
stays out of both tests; --symbols overrides the reading for one run (X, XC, XDC).

Test 1 - prefix (weak lower triangular): can FRs and DPs be ordered so that every counted
cell sits at or below the diagonal?  Greedy: place an FR whose unplaced columns number <= 1.

Test 2 - leaf elimination (unique owner): repeatedly remove a DP that only one remaining FR
depends on, together with that FR.  --appendix prints both tests under all three readings.
Leaf elimination needs a column that exactly one row occupies; this table is dense enough
that none exists, so the test never starts and has no discriminating power here.

The matrix is located by its header row (DP1..DP11), not by a section number, so moving the
table inside the document cannot silently disable the check.  The prose totals the document
prints (the cell count, the per-symbol split, the density) are deliberately not parsed -
only the cells, the three 列和 rows and matrix.json's own filled_total / by_symbol are
compared, so rewording a paragraph cannot turn the check red while the table still agrees.

Usage
    python audit/triangulate.py                 # test 1, test 2, verdict (XC)
    python audit/triangulate.py --symbols X     # implementation cells only
    python audit/triangulate.py --appendix      # both tests for XC / X / XDC
    python audit/triangulate.py --check         # matrix.json == ARCHITECTURE.md table

Exit codes: 0 the requested work ran (the verdict itself is a report, not an exit code);
1 --check found a disagreement; 2 the matrix file, the document or the symbol set cannot
be read.
"""

import argparse
import json
import os
import re
import subprocess
import sys

# The document and the report both carry Chinese; a Windows runner defaults stdout to the
# ANSI code page, which raises UnicodeEncodeError instead of printing.  Reconfigure once.
for _stream in (sys.stdout, sys.stderr):
    if hasattr(_stream, "reconfigure"):
        _stream.reconfigure(encoding="utf-8", errors="replace")

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
MATRIX_PATH = os.path.join(HERE, "axiom", "matrix.json")
VERIFY_DIR = os.path.join(HERE, "axiom", "verify")
DOC_PATH = os.path.join(ROOT, "ARCHITECTURE.md")

X, D, C = "X", "D", "C"
SYMBOLS = (X, D, C)      # most severe first: the order every report prints
EMPTY = "\u00b7"         # the middle dot the document uses for "no dependency"
CELLS = frozenset(SYMBOLS + (EMPTY,))
DEFAULT_SYMBOLS = "XC"   # matrix.json independence_symbols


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
        # "FR1  input parse + measure": the historical label width keeps the report aligned
        rows["%-4s %s" % (row["fr"], row["name"])] = {column: cell for column, cell
                                                     in zip(columns, cells) if cell != EMPTY}
    return document, rows


def parse_symbols(value):
    """'XC' -> 'XC', 'dcx' -> 'XDC'; anything outside X/D/C is a bad argument."""
    text = "".join(value.split()).upper()
    if not text or any(character not in SYMBOLS for character in text):
        raise ValueError("--symbols %r: want a subset of %s" % (value, "".join(SYMBOLS)))
    return "".join(symbol for symbol in SYMBOLS if symbol in text)


def select(matrix, symbols):
    """The DPs each FR depends on, counting only the given symbols."""
    return {name: [dp for dp, symbol in cells.items() if symbol in symbols]
            for name, cells in matrix.items()}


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


def test_prefix(matrix, out, symbols=DEFAULT_SYMBOLS):
    out.append("test 1 - prefix order (weak lower triangular), counting %s" % symbols)
    placed, left = prefix_order(select(matrix, symbols))
    out.append("  placed %d/%d, triangularisable = %s"
               % (len(placed), len(matrix), not left))
    for name, cols in left.items():
        out.append("    stuck: %-34s needs %s" % (name, cols))
    return not left


def test_leaf(matrix, out, symbols=DEFAULT_SYMBOLS):
    out.append("test 2 - leaf elimination (one owner per DP), counting %s" % symbols)
    order, left = leaf_order(select(matrix, symbols))
    out.append("  eliminated %d/%d rows" % (len(order), len(matrix)))
    for fr, dp in order:
        out.append("    %-34s <- last DP %s" % (fr, dp))
    out.append("  remaining rows: %s" % (sorted(left) if left else "none"))
    out.append("")
    if not left:
        verdict = "acyclic unique-owner order exists (decoupled, not strictly lower triangular)"
    elif not order:
        verdict = ("no DP is owned by a single FR, so the test never starts: on a table this "
                   "dense it has no discriminating power")
    else:
        verdict = "an irreducible core remains after %d elimination(s)" % len(order)
    out.append("verdict: " + verdict)
    return not left


def appendix(matrix):
    """Both tests under each reading: prefix holds, leaf elimination degenerates."""
    note = ("叶子消去需要一个只被一行占用的列，稠密表上它没有分辨力")
    titles = {"XC": "X+C", X: "X", "XDC": "X+D+C"}
    out = ["appendix - independence tests under three readings of the table"]
    for reading in ("XC", X, "XDC"):
        rows = select(matrix, reading)
        placed, _ = prefix_order(dict(rows))
        order, left = leaf_order(dict(rows))
        counted = sum(len(cols) for cols in rows.values())
        out.append("  %-5s %2d cells   prefix %d/%d   leaf %d/%d%s"
                   % (titles[reading], counted, len(placed), len(matrix),
                      len(order), len(matrix),
                      "" if not left else "   (leaf leaves %d row(s))" % len(left)))
    out.append("")
    out.append("  " + note)
    return out


# ------------------------------------------------------------- ARCHITECTURE.md, parsed


def split_row(line):
    text = line.strip()
    if not text.startswith("|"):
        return None
    if text.endswith("|"):
        text = text[:-1]
    return [cell.strip() for cell in text[1:].split("|")]


def token(cell):
    """X / D / C, the empty symbol (middle dot, '.', '0', '-'), or the text itself."""
    value = cell.replace("**", "").replace("\\*", "*").strip()
    if value in ("X", "x"):
        return X
    if value in ("D", "d"):
        return D
    if value in ("C", "c"):
        return C
    if value in (EMPTY, ".", "0", "-"):
        return EMPTY
    return value


def sum_symbol(label):
    """'X 列和' / '**D 列和**' -> 'D'; a sum row without a symbol -> None."""
    text = label.replace("*", "").strip()
    for pattern in (r"^([XDC])\s*(?:列和|column\s+sum)$", r"^(?:列和|column\s+sum)\s*([XDC])$"):
        match = re.match(pattern, text, re.IGNORECASE)
        if match:
            return match.group(1).upper()
    return None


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

    rows, sums = [], {}
    for line in lines[start + 1:]:
        cells = split_row(line)
        if cells is None:
            break
        if all(set(cell) <= set("-: ") for cell in cells):
            continue
        first = cells[0].replace("*", "").strip()
        symbol = sum_symbol(cells[0])
        if first.startswith("FR"):
            rows.append((first, [token(cell) for cell in cells[1:]]))
        elif symbol is not None:
            stated = []
            for cell in cells[1:]:
                digits = re.sub(r"[^0-9]", "", cell)
                stated.append(int(digits) if digits else None)
            sums[symbol] = stated
        else:
            break
    return columns, rows, sums


def tally(columns, rows):
    """{symbol: {column: count}} over the raw cells of the matrix file."""
    counts = {symbol: {column: 0 for column in columns} for symbol in SYMBOLS}
    for _, cells in rows:
        for column, cell in zip(columns, cells):
            if cell in counts:
                counts[cell][column] += 1
    return counts


def display_path(path):
    """'audit/axiom/matrix.json' when it is under ROOT; the absolute path otherwise.

    os.path.relpath raises on Windows when the two paths sit on different drives, which is
    exactly what a --matrix/--doc fixture outside the checkout does.
    """
    try:
        return os.path.relpath(path, ROOT).replace(os.sep, "/")
    except ValueError:
        return os.path.abspath(path).replace(os.sep, "/")


LINE_SPEC = r"[0-9]+(?:-[0-9]+)?(?:(?:[,/]:?|:)[0-9]+(?:-[0-9]+)?)*"
FALSIFIER_REF = re.compile(r"([A-Za-z0-9_./-]+\.(?:cpp|h|hpp|py|json|md|go|txt|yml|yaml|sh)):([0-9][0-9/:,.-]*)")
_FILES = None
_LINE_COUNTS = {}


def parse_line_numbers(spec):
    numbers = []
    for match in re.finditer(r"\d+(?:-\d+)?", spec):
        token = match.group(0)
        if "-" in token:
            first, last = token.split("-", 1)
            numbers.extend((int(first), int(last)))
        else:
            numbers.append(int(token))
    return numbers


def repository_files():
    global _FILES
    if _FILES is None:
        _FILES = []
        # Evidence must resolve to a file present in other checkouts, not a local copy.
        listing = subprocess.run(["git", "-C", ROOT, "ls-files", "-z", "--cached"],
                                 capture_output=True)
        if listing.returncode:
            raise ValueError("cannot enumerate tracked files: " + os.fsdecode(listing.stderr))
        for raw in listing.stdout.split(b"\0"):
            path = os.fsdecode(raw)
            if not path or {"build", "thirdparty"}.intersection(path.split("/")):
                continue
            if os.path.isfile(os.path.join(ROOT, path)):
                _FILES.append(path)
    return _FILES


def resolve_file(token):
    token = token.replace("\\", "/")
    files = repository_files()
    if token in files:
        return token
    suffix = [name for name in files if name.endswith("/" + token)]
    if len(suffix) == 1:
        return suffix[0]
    # A bare basename is already a suffix; never discard a supplied directory.
    return None


def line_count(path):
    if path not in _LINE_COUNTS:
        with open(os.path.join(ROOT, path), "rb") as handle:
            _LINE_COUNTS[path] = sum(1 for _ in handle)
    return _LINE_COUNTS[path]


def check_reference(token, spec, location, problems):
    resolved = resolve_file(token)
    if resolved is None:
        problems.append("%s: file not found or ambiguous: %s" % (location, token))
        return
    if spec is None:
        return
    if not re.fullmatch(LINE_SPEC, spec):
        problems.append("%s: invalid line specification %r" % (location, spec))
        return
    for start, end in re.findall(r"([0-9]+)-([0-9]+)", spec):
        if int(end) < int(start):
            problems.append("%s: reversed line range %s-%s" % (location, start, end))
    total = line_count(resolved)
    for number in parse_line_numbers(spec):
        if number < 1 or number > total:
            problems.append("%s: %s:%s line %d outside 1..%d"
                            % (location, token, spec, number, total))


def check_repo_head(relpath, document, problems):
    head = document.get("repo_head")
    if not isinstance(head, str) or not head.strip():
        problems.append("%s: repo_head is missing" % relpath)
        return
    if not re.fullmatch(r"[0-9a-fA-F]{7,40}", head):
        problems.append("%s: repo_head %r must be a commit SHA" % (relpath, head))
        return
    resolved = subprocess.run(
        ["git", "-C", ROOT, "rev-parse", "--verify", "--quiet", head + "^{commit}"],
        capture_output=True, text=True)
    commit = resolved.stdout.strip()
    if resolved.returncode != 0 or not commit:
        problems.append("%s: repo_head %r is not a git commit" % (relpath, head))
        return
    ancestor = subprocess.run(
        ["git", "-C", ROOT, "merge-base", "--is-ancestor", commit, "HEAD"],
        capture_output=True, text=True)
    if ancestor.returncode != 0:
        problems.append("%s: repo_head %s is not an ancestor of HEAD" % (relpath, head))


def check_evidence_file(path, problems):
    relpath = display_path(path)
    try:
        with open(path, "r", encoding="utf-8") as handle:
            document = json.load(handle)
    except (OSError, ValueError) as error:
        problems.append("%s: %s" % (relpath, error))
        return 0
    if not isinstance(document, dict):
        problems.append("%s: top-level JSON is not an object" % relpath)
        return 0
    check_repo_head(relpath, document, problems)
    references = 0
    for section in ("cells", "extras"):
        entries = document.get(section, [])
        if not isinstance(entries, list):
            problems.append("%s: %s is not a list" % (relpath, section))
            continue
        if section == "cells" and not entries:
            problems.append("%s: cells is missing or empty" % relpath)
        for index, entry in enumerate(entries):
            if not isinstance(entry, dict):
                problems.append("%s: %s[%d] is not an object" % (relpath, section, index))
                continue
            label = "%s %s[%d] %s x %s" % (
                relpath, section, index, entry.get("fr"), entry.get("dp"))
            evidence = entry.get("evidence")
            if not isinstance(evidence, list) or not evidence:
                problems.append("%s: evidence must be a nonempty list" % label)
            else:
                for item_index, item in enumerate(evidence):
                    if not isinstance(item, str):
                        problems.append("%s evidence[%d] is not a string" % (label, item_index))
                        continue
                    item = item.strip()
                    token, separator, spec = item.partition(":")
                    if not separator:
                        spec = None
                    location = "%s evidence[%d] %r" % (label, item_index, item)
                    check_reference(token, spec, location, problems)
                    references += 1
            falsifier = entry.get("falsifier")
            if isinstance(falsifier, str):
                for match in FALSIFIER_REF.finditer(falsifier):
                    location = "%s falsifier %r" % (label, match.group(0))
                    check_reference(match.group(1), match.group(2).rstrip(",."), location, problems)
                    references += 1
    return references


def check_verify_files(verify_dir, problems):
    if not os.path.isdir(verify_dir):
        problems.append("%s: verify directory not found" % display_path(verify_dir))
        return 0, 0
    names = sorted(name for name in os.listdir(verify_dir) if name.endswith(".json"))
    if not names:
        problems.append("%s: no verify/*.json files" % display_path(verify_dir))
        return 0, 0
    references = 0
    for name in names:
        references += check_evidence_file(os.path.join(verify_dir, name), problems)
    return len(names), references


def check(matrix_path, doc_path, verify_dir=VERIFY_DIR):
    document, _ = load_matrix(matrix_path)
    columns = document["dp"]
    rows = [(row["fr"], row["cells"]) for row in document["rows"]]
    doc_columns, doc_rows, doc_sums = parse_document(doc_path)
    doc_name = os.path.basename(doc_path)

    problems = []
    if columns != doc_columns:
        problems.append("DP columns: matrix.json %s, %s %s"
                        % (columns, doc_name, doc_columns))
    json_ids = [fr for fr, _ in rows]
    doc_ids = [fr for fr, _ in doc_rows]
    if json_ids != doc_ids:
        problems.append("FR rows: matrix.json %s, %s %s" % (json_ids, doc_name, doc_ids))

    counts = tally(columns, rows)
    filled = sum(sum(per_column.values()) for per_column in counts.values())
    by_symbol = {symbol: sum(counts[symbol].values()) for symbol in SYMBOLS}

    if not problems:
        for (fr, cells), (_, doc_cells) in zip(rows, doc_rows):
            if len(cells) != len(doc_cells):
                problems.append("%s: matrix.json has %d cell(s), %s has %d"
                                % (fr, len(cells), doc_name, len(doc_cells)))
                continue
            for column, cell, doc_cell in zip(columns, cells, doc_cells):
                if cell != doc_cell:
                    problems.append("%s x %s: matrix.json %r, document %r"
                                    % (fr, column, cell, doc_cell))
        for symbol in SYMBOLS:
            stated = doc_sums.get(symbol)
            if stated is None:
                problems.append("%s column-sum row: missing from %s (want a row labelled "
                                "'%s 列和')" % (symbol, doc_name, symbol))
                continue
            for column, total, want in zip(columns, [counts[symbol][c] for c in columns], stated):
                if want is not None and want != total:
                    problems.append("%s 列和 x %s: matrix.json %d, document %d"
                                    % (symbol, column, total, want))

    if document.get("filled_total") != filled:
        problems.append("filled_total: matrix.json says %r, its cells hold %d"
                        % (document.get("filled_total"), filled))
    declared = document.get("by_symbol") or {}
    for symbol in SYMBOLS:
        if declared.get(symbol) != by_symbol[symbol]:
            problems.append("by_symbol[%s]: matrix.json says %r, its cells hold %d"
                            % (symbol, declared.get(symbol), by_symbol[symbol]))

    verify_count, verify_refs = check_verify_files(verify_dir, problems)

    print("check: %s vs %s" % (display_path(matrix_path), doc_name))
    print("  %d FR x %d DP, %d cells (%s)"
          % (len(rows), len(columns), filled,
             " / ".join("%s %d" % (symbol, by_symbol[symbol]) for symbol in SYMBOLS)))
    print("  verify: %d file(s), %d reference(s) checked (repo_head ancestry, file and line bounds)"
          % (verify_count, verify_refs))
    if problems:
        shallow = subprocess.run(
            ["git", "-C", ROOT, "rev-parse", "--is-shallow-repository"],
            capture_output=True, text=True)
        if shallow.stdout.strip() == "true":
            problems.append("shallow checkout: fetch full history to verify repo_head ancestry")
        print("check: FAIL")
        for item in problems:
            print("  " + item)
        return 1
    print("check: OK (cells, X/D/C 列和, filled_total, by_symbol and verify evidence agree)")
    return 0


# ------------------------------------------------------------------------------ report


def main():
    parser = argparse.ArgumentParser(description="Independence tests on the FR-DP matrix.")
    parser.add_argument("--check", action="store_true",
                        help="compare audit/axiom/matrix.json with the ARCHITECTURE.md table")
    parser.add_argument("--appendix", action="store_true",
                        help="both tests under all three readings (XC, X, XDC)")
    parser.add_argument("--symbols", metavar="SET", default=None,
                        help="cells the tests count: X, XC (default) or XDC")
    parser.add_argument("--matrix", default=MATRIX_PATH, help="matrix JSON (default %(default)s)")
    parser.add_argument("--doc", default=DOC_PATH, help="document (default %(default)s)")
    parser.add_argument("--verify-dir", default=VERIFY_DIR,
                        help="verify JSON directory (default %(default)s)")
    options = parser.parse_args()

    try:
        if options.check:
            return check(options.matrix, options.doc, options.verify_dir)
        document, matrix = load_matrix(options.matrix)
        declared = document.get("independence_symbols") or DEFAULT_SYMBOLS
        symbols = parse_symbols(declared if options.symbols is None else options.symbols)
    except (OSError, ValueError, KeyError) as error:
        print("triangulate: %s" % error, file=sys.stderr)
        return 2

    if options.appendix:
        print("\n".join(appendix(matrix)))
        return 0

    counted = sum(len(cols) for cols in select(matrix, symbols).values())
    out = ["counting %s (%s)" % (symbols, "independence_symbols" if options.symbols is None
                                 else "--symbols"), ""]
    test_prefix(matrix, out, symbols)
    out.append("")
    test_leaf(matrix, out, symbols)
    out.append("")
    out.append("matrix: %s (%d FR, %d %s cell(s)); --check compares it with the document, "
               "--appendix prints both tests under XC, X and XDC"
               % (display_path(options.matrix), len(matrix), counted, symbols))
    print("\n".join(out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
