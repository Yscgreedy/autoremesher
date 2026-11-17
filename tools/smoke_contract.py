#!/usr/bin/env python3
"""Contract smoke test: the help text and the JSON envelope are part of the API.

The consumer pins this binary by SHA256 and drives it from scripts, so a flag
that disappears from --help, a default that changes silently, or a JSON field
that stops being emitted is a breaking change that no unit test in src/ can see.
This test asserts the two surfaces against docs/cli-contract.json:

  * every flag the contract lists is in --help (and --help is byte-identical to
    the committed docs/cli-help.txt snapshot, so a help edit is a reviewable
    diff instead of a string buried in a 3,300-line main.cpp);
  * a real run's result event carries every field the contract lists, by dotted
    path, including the morph/flow/uvStats blocks the consumer's gates read.

Usage:
    python tools/smoke_contract.py [path-to-autoremesher]
                                  [--contract docs/cli-contract.json]
                                  [--check-help docs/cli-help.txt]
                                  [--write-help PATH]

Exit codes: 0 all checks passed, 1 a check failed, 2 the contract is unreadable.
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from smoke_cli import write_sphere  # noqa: E402  (same directory, one fixture)


def run(binary, arguments):
    return subprocess.run([binary] + arguments, capture_output=True, text=True)


def load_json_events(stdout):
    events = []
    for line in stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            events.append(json.loads(line))
        except ValueError:
            continue
    return events


def dig(document, dotted):
    """Resolve "uvStats.overlapPct" against a parsed event."""
    node = document
    for part in dotted.split("."):
        if not isinstance(node, dict) or part not in node:
            return False
        node = node[part]
    return True


def normalise_newlines(text):
    return text.replace("\r\n", "\n").replace("\r", "\n")


def help_drift(binary, snapshot_path):
    """Return the unified diff between --help and the committed snapshot."""
    import difflib
    proc = run(binary, ["--help"])
    current = normalise_newlines(proc.stdout)
    with open(snapshot_path, "r", encoding="utf-8") as handle:
        committed = normalise_newlines(handle.read())
    if current == committed:
        return ""
    diff = difflib.unified_diff(committed.splitlines(True), current.splitlines(True),
                                fromfile="docs/cli-help.txt (committed)",
                                tofile="--help (this binary)", n=2)
    return "".join(list(diff)[:120])


REQUIRED_ROUNDS = ["M0"] + ["R%d" % index for index in range(1, 23)]


def contract_field_paths(contract):
    """Every dotted field path the contract lists as JSON."""
    paths = set()
    for block, fields in (contract.get("json") or {}).items():
        for field in fields:
            paths.add(field if block in ("", "result") else "%s.%s" % (block, field))
    return paths


def round_coverage_failures(contract):
    """Rounds that neither ship a flag nor declare why they ship none.

    This is the R20 gate the consumer asks for by name: "--help covers every flag
    R1-R22".  It is checked against the contract, not against a list in this file,
    so the statement lives in the same file a reviewer diffs.
    """
    failures = []
    flags = contract.get("flags", [])
    with_flag = set()
    for entry in flags:
        since = str(entry.get("since", ""))
        with_flag.add(since)
        # "R19 (R18)" introduced a flag for R18 too.
        for token in since.replace("(", " ").replace(")", " ").split():
            if token.startswith("R") or token.startswith("M"):
                with_flag.add(token)
    coverage = contract.get("roundCoverage", {})
    known_fields = contract_field_paths(contract)
    for round_name in REQUIRED_ROUNDS:
        if round_name in coverage:
            entry = coverage[round_name]
            if entry.get("flags"):
                continue
            reason = (entry.get("reason") or "").strip()
            if not reason:
                failures.append("roundCoverage.%s has no reason" % round_name)
            for path in entry.get("fields", []):
                if path not in known_fields:
                    failures.append("roundCoverage.%s names %s, which the json block "
                                    "does not list" % (round_name, path))
            continue
        if round_name in with_flag:
            continue
        failures.append("round %s ships no flag and declares no reason "
                        "(add it to roundCoverage)" % round_name)
    for round_name in coverage:
        if round_name not in REQUIRED_ROUNDS:
            failures.append("roundCoverage declares unknown round %s" % round_name)
    return failures


def main():
    parser = argparse.ArgumentParser(description="CLI help/JSON contract smoke test.")
    parser.add_argument("binary", nargs="?",
                        default=os.path.join("build", "cli", "dist", "autoremesher.exe"))
    parser.add_argument("--contract", default=os.path.join("docs", "cli-contract.json"),
                        help="the contract file listing flags and JSON fields")
    parser.add_argument("--check-help", default=None,
                        help="compare --help against this committed snapshot")
    parser.add_argument("--write-help", default=None,
                        help="write --help to this path and exit (nothing else is checked)")
    options = parser.parse_args()

    binary = options.binary
    if not os.path.isfile(binary):
        print("contract: binary not found: %s" % binary, file=sys.stderr)
        return 1

    if options.write_help:
        proc = run(binary, ["--help"])
        if proc.returncode != 0:
            print("contract: --help exited %d" % proc.returncode, file=sys.stderr)
            return 1
        with open(options.write_help, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(normalise_newlines(proc.stdout))
        print("contract: wrote help snapshot to %s" % options.write_help)
        return 0

    try:
        with open(options.contract, "r", encoding="utf-8") as handle:
            contract = json.load(handle)
    except (OSError, ValueError) as error:
        print("contract: cannot read %s: %s" % (options.contract, error), file=sys.stderr)
        return 2

    failures = []
    notes = []

    # ---- 1. every flag the contract names is in --help ------------------------
    proc = run(binary, ["--help"])
    help_text = proc.stdout
    if proc.returncode != 0:
        failures.append("--help exited %d" % proc.returncode)
    flags = contract.get("flags", [])
    missing = [entry["flag"] for entry in flags if entry["flag"] not in help_text]
    for flag in missing:
        failures.append("--help is missing %s" % flag)
    notes.append("help flags: %d checked, %d missing" % (len(flags), len(missing)))

    # ---- 1b. every requirement round R1-R22 is accounted for ---------------
    # The consumer asks "does --help cover every flag R1-R22 introduced".  A round
    # that introduced no flag is fine, but it has to say so once, in the contract,
    # instead of being silently absent: an undeclared round is either a flag that
    # was promised and never shipped, or a field nobody is checking.
    coverage_failures = round_coverage_failures(contract)
    for failure in coverage_failures:
        failures.append(failure)
    notes.append("round coverage: %d round(s) declared"
                 % len(contract.get("roundCoverage", {})))

    planned = contract.get("plannedFlags", [])
    for entry in planned:
        if entry["flag"] in help_text:
            notes.append("planned flag %s (%s) is now in --help: move it to \"flags\""
                         % (entry["flag"], entry.get("since", "?")))
        else:
            notes.append("planned flag %s (%s) not in this build" % (entry["flag"], entry.get("since", "?")))

    # ---- 2. --help matches the committed snapshot ----------------------------
    if options.check_help:
        if not os.path.isfile(options.check_help):
            failures.append("help snapshot %s is missing (run --write-help)" % options.check_help)
        else:
            drift = help_drift(binary, options.check_help)
            if drift:
                failures.append("--help differs from %s:\n%s" % (options.check_help, drift))
            else:
                notes.append("help snapshot: %s matches" % options.check_help)

    # ---- 3. the JSON envelope carries every contracted field -----------------
    with tempfile.TemporaryDirectory() as workspace:
        model = os.path.join(workspace, "sphere.obj")
        write_sphere(model)
        arguments = ["--input", model, "--output", os.path.join(workspace, "out.obj"),
                     "--target-quads", "800", "--json", "--quiet"]
        arguments.extend(contract.get("runArguments", []))
        proc = run(binary, arguments)
        if proc.returncode != 0:
            failures.append("contract run exited %d: %s" % (proc.returncode, proc.stderr.strip()[:200]))
            result = {}
        else:
            events = load_json_events(proc.stdout)
            result = {}
            for event in events:
                if event.get("type") == "result":
                    result = event
            if not result:
                failures.append("contract run emitted no result event")

        wanted = contract.get("json", {})
        checked = 0
        for block, fields in sorted(wanted.items()):
            for field in fields:
                path = field if block in ("", "result") else "%s.%s" % (block, field)
                checked += 1
                if not dig(result, path):
                    failures.append("result is missing %s" % path)
        notes.append("json fields: %d checked" % checked)

        # The identity trio the consumer pins a build by: git describe, build
        # time and the size of the file it is holding.
        for field in ("version", "describe", "built", "executable_bytes"):
            if not dig(result, "build.%s" % field):
                failures.append("result.build is missing %s" % field)
        described = result.get("build", {}).get("describe", "")
        if described and described == "unknown":
            failures.append("result.build.describe is 'unknown': the build lost its git identity")

    print("contract: %s" % os.path.abspath(binary))
    for note in notes:
        print("  " + note)
    if failures:
        print("contract: FAIL")
        for failure in failures:
            print("  - " + failure)
        return 1
    print("contract: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
