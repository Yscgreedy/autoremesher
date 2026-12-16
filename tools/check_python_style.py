#!/usr/bin/env python3
"""Lightweight stdlib-only hygiene and line-width gate for tools/**/*.py.

Checks every Python source under tools/ (skipping __pycache__) with ast:

  * every file parses as Python (ast.parse);
  * no bare ``except:`` handler;
  * no wildcard ``from module import *``;
  * no tab characters in leading indentation;
  * physical lines wider than 120 columns are ratcheted against
    tools/gates/baselines/python_style.json (per-file count + fingerprints).

The baseline records the exact overlong lines that already existed when the
gate was introduced.  A new overlong line - or a changed overlong line whose
fingerprint is not in the baseline - fails the gate even when the per-file
count did not grow.  Fix the line, or if it is genuinely unavoidable run
``python tools/check_python_style.py --update-baseline`` and state the
rationale in the commit message; the baseline diff then stays reviewable.

No third-party imports.  Exit codes: 0 clean, 1 violations, 2 cannot run
(missing or malformed baseline, or no tools/ directory).
"""

import argparse
import ast
import hashlib
import json
import os
import sys

DEFAULT_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE_RELATIVE = "tools/gates/baselines/python_style.json"
BASELINE_GENERATOR = "tools/check_python_style.py --update-baseline"
MAX_LINE_LENGTH = 120
SKIP_DIRECTORIES = ("__pycache__",)


class BaselineError(Exception):
    pass


def fingerprint(line):
    """Stable short identity for one overlong line (trailing space ignored)."""
    return hashlib.sha256(line.rstrip().encode("utf-8")).hexdigest()[:16]


def python_files(root):
    tools_dir = os.path.join(root, "tools")
    found = []
    for directory, dirnames, filenames in os.walk(tools_dir):
        dirnames[:] = sorted(name for name in dirnames if name not in SKIP_DIRECTORIES)
        for name in sorted(filenames):
            if name.endswith(".py"):
                path = os.path.join(directory, name)
                found.append(os.path.relpath(path, root).replace(os.sep, "/"))
    return sorted(found)


def analyze_file(root, relative):
    """Return (violations, overlong) for one file; overlong is (line, width, fingerprint)."""
    path = os.path.join(root, *relative.split("/"))
    violations = []
    overlong = []
    try:
        with open(path, "r", encoding="utf-8-sig", newline=None) as handle:
            source = handle.read()
    except (OSError, UnicodeDecodeError) as error:
        return ["%s: cannot read UTF-8 source: %s" % (relative, error)], overlong
    for number, line in enumerate(source.split("\n"), 1):
        indent = line[:len(line) - len(line.lstrip(" \t\f"))]
        if "\t" in indent:
            violations.append("%s:%d: tab indentation" % (relative, number))
        if len(line) > MAX_LINE_LENGTH:
            overlong.append((number, len(line), fingerprint(line)))
    try:
        tree = ast.parse(source, filename=relative)
    except SyntaxError as error:
        violations.append("%s:%s:%s: cannot ast.parse: %s"
                          % (relative, error.lineno or 0, error.offset or 0, error.msg))
        return violations, overlong
    for node in ast.walk(tree):
        if isinstance(node, ast.ExceptHandler) and node.type is None:
            violations.append("%s:%d: bare except" % (relative, node.lineno))
        elif isinstance(node, ast.ImportFrom) and any(alias.name == "*" for alias in node.names):
            module = "." * node.level + (node.module or "")
            violations.append("%s:%d: wildcard import from %s" % (relative, node.lineno, module))
    return violations, overlong


def scan_tree(root):
    reports = {}
    violations = []
    for relative in python_files(root):
        file_violations, overlong = analyze_file(root, relative)
        violations.extend(file_violations)
        reports[relative] = overlong
    return reports, violations


def baseline_path(root):
    return os.path.join(root, *BASELINE_RELATIVE.split("/"))


def load_baseline(path):
    try:
        with open(path, "r", encoding="utf-8-sig") as handle:
            document = json.load(handle)
    except OSError as error:
        raise BaselineError("cannot read baseline %s: %s (run --update-baseline)" % (path, error))
    except ValueError as error:
        raise BaselineError("baseline is not valid JSON: %s" % error)
    if not isinstance(document, dict) or document.get("schema") != 1:
        raise BaselineError("baseline schema must be 1")
    if document.get("max_line_length") != MAX_LINE_LENGTH:
        raise BaselineError("baseline max_line_length must be %d" % MAX_LINE_LENGTH)
    files = document.get("files")
    if not isinstance(files, dict):
        raise BaselineError("baseline files must be an object")
    parsed = {}
    for relative, entry in files.items():
        if not isinstance(entry, dict):
            raise BaselineError("baseline entry for %s must be an object" % relative)
        count = entry.get("count")
        fingerprints = entry.get("fingerprints")
        if not isinstance(count, int) or isinstance(count, bool) or count < 0:
            raise BaselineError("baseline count for %s must be a non-negative integer" % relative)
        if (not isinstance(fingerprints, list)
                or not all(isinstance(item, str) for item in fingerprints)
                or len(fingerprints) != count):
            raise BaselineError("baseline fingerprints for %s must be a list of length count" % relative)
        parsed[relative] = list(fingerprints)
    return parsed


def check_overlong(reports, baseline):
    violations = []
    for relative in sorted(reports):
        allowed = {}
        for fingerprint_value in baseline.get(relative, []):
            allowed[fingerprint_value] = allowed.get(fingerprint_value, 0) + 1
        for number, width, fingerprint_value in reports[relative]:
            if allowed.get(fingerprint_value, 0) > 0:
                allowed[fingerprint_value] -= 1
            else:
                violations.append(
                    "%s:%d: line is %d columns (> %d) and not in the baseline; shorten it "
                    "or run --update-baseline and record the rationale"
                    % (relative, number, width, MAX_LINE_LENGTH))
    return violations


def build_baseline(reports):
    files = {}
    for relative in sorted(reports):
        overlong = reports[relative]
        if not overlong:
            continue
        files[relative] = {
            "count": len(overlong),
            "fingerprints": sorted(item[2] for item in overlong),
        }
    return {
        "schema": 1,
        "max_line_length": MAX_LINE_LENGTH,
        "generator": BASELINE_GENERATOR,
        "files": files,
    }


def write_baseline(root, reports):
    path = baseline_path(root)
    directory = os.path.dirname(path)
    if directory:
        os.makedirs(directory, exist_ok=True)
    document = build_baseline(reports)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(document, handle, indent=2)
        handle.write("\n")
    count = sum(entry["count"] for entry in document["files"].values())
    return path, len(document["files"]), count


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Check tools/**/*.py hygiene and the overlong-line baseline (stdlib only).")
    parser.add_argument("--root", default=DEFAULT_ROOT, help="repository root (default: this checkout)")
    parser.add_argument("--update-baseline", action="store_true",
                        help="rewrite the overlong-line baseline from the current tree")
    arguments = parser.parse_args(argv)
    root = os.path.abspath(arguments.root)
    if not os.path.isdir(os.path.join(root, "tools")):
        print("python-style: no tools/ directory under %s" % root, file=sys.stderr)
        return 2
    reports, violations = scan_tree(root)
    scanned = len(reports)
    overlong_files = sum(1 for entries in reports.values() if entries)
    overlong_total = sum(len(entries) for entries in reports.values())
    if arguments.update_baseline:
        _, updated_files, updated_lines = write_baseline(root, reports)
        print("wrote %s: %d overlong line(s) in %d file(s)"
              % (BASELINE_RELATIVE, updated_lines, updated_files))
    else:
        try:
            baseline = load_baseline(baseline_path(root))
        except BaselineError as error:
            print("python-style: %s" % error, file=sys.stderr)
            return 2
        violations.extend(check_overlong(reports, baseline))
    if violations:
        for violation in violations:
            print(violation)
        print("python-style: FAIL: %d violation(s) across %d file(s) scanned" % (len(violations), scanned))
        return 1
    if arguments.update_baseline:
        print("python-style: OK: %d file(s) scanned; baseline updated" % scanned)
    else:
        print("python-style: OK: %d file(s) parsed, no bare except/wildcard import/tab indentation; "
              "%d overlong line(s) in %d file(s) match the baseline"
              % (scanned, overlong_total, overlong_files))
    return 0


if __name__ == "__main__":
    sys.exit(main())
