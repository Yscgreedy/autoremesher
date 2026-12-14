#!/usr/bin/env python3
"""Contract smoke test: the help text and the JSON envelope are part of the API.

The consumer pins this binary by SHA256 and drives it from scripts, so a flag
that disappears from --help, a default that changes silently, or a JSON field
that stops being emitted is a breaking change that no unit test in src/ can see.
This test asserts the surfaces against docs/cli-contract.json:

  * every flag the contract lists is in --help-all, and --help shows exactly the
    entries the contract marks "tier": "core" -- the tier decides the split, so
    shrinking --help cannot silently drop a switch from the documentation;
  * --help is byte-identical to docs/cli-help.txt and --help-all to the sibling
    -all snapshot, so a help edit is a reviewable diff instead of a string buried
    in the C++ that formats it;
  * --help is at most half the lines of --help-all (the M15 acceptance criterion,
    measured on the binary rather than on the generator);
  * a deprecated spelling still runs and emits warning/deprecated_flag with the
    replacement as the suggestion;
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


# The contract's "flag" value is the column --help prints ("-i, --input PATH").
# A row line is that column at the left margin: two spaces before a short spelling,
# six before a lone long one.  Matching the line instead of the bare substring is
# what makes "this flag is not in --help" a statement about the listing rather than
# about a mention in some other flag's help text.
ROW_INDENT = r"^\s{2,6}"


def row_pattern(column_text):
    import re
    return re.compile(ROW_INDENT + re.escape(column_text.strip()) + r"(\s|$)", re.MULTILINE)


def long_name_of(entry):
    """The long spelling in a contract column: "-i, --input PATH" -> "--input"."""
    import re
    match = re.search(r"--[a-z0-9-]+", entry.get("flag", ""))
    return match.group(0) if match else ""


def rows_in(help_text, flags, tier=None):
    """Contract entries whose --help row appears in this text, optionally by tier."""
    return [entry for entry in flags
            if (tier is None or entry.get("tier") == tier)
            and row_pattern(entry["flag"]).search(help_text)]


# M15 budgets: --help stays at most half the lines of --help-all, and at most half of
# the surface it had before the core/full split (240 lines, 81 flags -> the caps of 120
# and 41).  The numbers have one definition - the generator's, which also fails
# --check - imported rather than restated, so the generator and this binary gate
# cannot disagree about "small enough".
from gen_cli_spec import (CORE_FLAG_BUDGET,  # noqa: E402  (same directory, one definition)
                          HELP_LINE_BUDGET, HELP_SHRINK_MIN)


def help_drift(binary, snapshot_path, flag="--help"):
    """Return the unified diff between one help surface and its snapshot."""
    import difflib
    proc = run(binary, [flag])
    current = normalise_newlines(proc.stdout)
    with open(snapshot_path, "r", encoding="utf-8") as handle:
        committed = normalise_newlines(handle.read())
    if current == committed:
        return ""
    diff = difflib.unified_diff(committed.splitlines(True), current.splitlines(True),
                                fromfile="%s (committed)" % os.path.basename(snapshot_path),
                                tofile="%s (this binary)" % flag, n=2)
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
        # Both surfaces, because section 2 compares both: writing only --help would
        # leave the --help-all snapshot stale and the next run red for a reason the
        # writer caused.
        stem, suffix = os.path.splitext(options.write_help)
        targets = [(options.write_help, "--help"),
                   (stem + "-all" + suffix, "--help-all")]
        for target, flag in targets:
            proc = run(binary, [flag])
            if proc.returncode != 0:
                print("contract: %s exited %d" % (flag, proc.returncode), file=sys.stderr)
                return 1
            with open(target, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(normalise_newlines(proc.stdout))
            print("contract: wrote %s snapshot to %s" % (flag, target))
        return 0

    try:
        with open(options.contract, "r", encoding="utf-8") as handle:
            contract = json.load(handle)
    except (OSError, ValueError) as error:
        print("contract: cannot read %s: %s" % (options.contract, error), file=sys.stderr)
        return 2

    failures = []
    notes = []

    # ---- 1. every flag the contract names is in --help-all, and the tier decides
    # ----    which of them --help lists ---------------------------------------
    core = run(binary, ["--help"])
    if core.returncode != 0:
        failures.append("--help exited %d" % core.returncode)
    every = run(binary, ["--help-all"])
    if every.returncode != 0:
        failures.append("--help-all exited %d" % every.returncode)
    help_text = every.stdout
    flags = contract.get("flags", [])
    untiered = [entry["flag"] for entry in flags if not entry.get("tier")]
    if untiered:
        failures.append("%d contract flag(s) carry no tier: %s"
                        % (len(untiered), ", ".join(untiered[:5])))
    missing = [entry["flag"] for entry in flags
               if not row_pattern(entry["flag"]).search(help_text)]
    for flag in missing:
        failures.append("--help-all is missing %s" % flag)
    notes.append("help-all flags: %d checked, %d missing" % (len(flags), len(missing)))

    core_flags = rows_in(core.stdout, flags, "core")
    listed = rows_in(core.stdout, flags)
    wanted = [entry["flag"] for entry in flags if entry.get("tier") == "core"]
    for flag in wanted:
        if flag not in [entry["flag"] for entry in core_flags]:
            failures.append("--help is missing the core flag %s" % flag)
    for entry in listed:
        if entry.get("tier") != "core":
            failures.append("--help lists %s, whose tier is %r: --help-all is where a "
                            "non-core flag belongs" % (entry["flag"], entry.get("tier")))
    notes.append("help flags: %d core of %d, %d row(s) listed"
                 % (len(core_flags), len(wanted), len(listed)))

    core_lines = core.stdout.count("\n")
    every_lines = every.stdout.count("\n")
    core_count = len(wanted)
    if every_lines:
        ratio = float(core_lines) / float(every_lines)
        notes.append("help size: --help %d line(s) / %d flag(s) of --help-all %d (%.0f%% "
                     "smaller; caps %d line(s), %d flag(s))"
                     % (core_lines, core_count, every_lines, (1.0 - ratio) * 100.0,
                        HELP_LINE_BUDGET, CORE_FLAG_BUDGET))
        if ratio > HELP_SHRINK_MIN:
            failures.append("--help is %d of --help-all's %d line(s): M15 requires at least "
                            "%.0f%% smaller" % (core_lines, every_lines, HELP_SHRINK_MIN * 100.0))
        if core_lines > HELP_LINE_BUDGET:
            failures.append("--help prints %d line(s), over the %d-line absolute budget (half "
                            "of the 240 it printed before M15)" % (core_lines, HELP_LINE_BUDGET))
    if core_count > CORE_FLAG_BUDGET:
        failures.append("--help lists %d flag(s), over the %d-flag absolute budget (half of the "
                        "81 the table had before M15)" % (core_count, CORE_FLAG_BUDGET))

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

    # ---- 1c. a deprecated spelling still runs and says so -------------------
    # The point of Tier::Deprecated is that a pinned script keeps producing the same
    # mesh while the run tells its caller which spelling to move to.  Both halves are
    # asserted here: the exit code and the structured event, plus the negative case,
    # because a warning that fires on every run is noise nobody can act on.
    deprecated = [entry for entry in flags if entry.get("tier") == "deprecated"]
    without_suggestion = [entry["flag"] for entry in deprecated if not entry.get("replacement")]
    if not deprecated:
        failures.append("the contract marks no flag as deprecated: the tier is unused")
    if without_suggestion:
        failures.append("deprecated flag(s) with no replacement in the contract: %s"
                        % ", ".join(without_suggestion))
    if deprecated:
        # Two spellings: a Bool (no value to supply) and a valued alias, because the
        # deprecation path must hold for both shapes and --model-type is the one a
        # script written before --preset still carries.
        bools = [entry for entry in deprecated if entry.get("kind") == "Bool"]
        first = next((entry for entry in bools if long_name_of(entry) == "--exact-target-quads"),
                     bools[0] if bools else deprecated[0])
        spelling = long_name_of(first)
        valued = [entry for entry in deprecated if entry.get("kind") != "Bool"]
        valued_name = long_name_of(valued[0]) if valued else ""
        with tempfile.TemporaryDirectory() as workspace:
            model = os.path.join(workspace, "sphere.obj")
            write_sphere(model)
            base = ["--input", model, "--output", os.path.join(workspace, "out.obj"),
                    "--target-quads", "400", "--json", "--log-level", "quiet"]
            clean_run = run(binary, base)
            deprecated_run = run(binary, base + [spelling])
            hush_run = run(binary, ["--input", model, "--output",
                                    os.path.join(workspace, "hush.obj"),
                                    "--target-quads", "400", "--exact-target-quads", "--quiet"])
            valued_run = run(binary, base + [valued_name, "organic"]) if valued_name else None
        if clean_run.returncode != 0 or deprecated_run.returncode != 0:
            failures.append("the deprecated-flag run exited %d/%d (a deprecated spelling must "
                            "still run)" % (clean_run.returncode, deprecated_run.returncode))
        else:
            plain_codes = [event.get("code") for event in load_json_events(clean_run.stdout)
                           if event.get("type") == "warning"]
            if "deprecated_flag" in plain_codes:
                failures.append("a run with no deprecated spelling still emitted "
                                "deprecated_flag: %r" % plain_codes)
            warned = [event for event in load_json_events(deprecated_run.stdout)
                      if event.get("type") == "warning" and event.get("code") == "deprecated_flag"]
            if not warned:
                failures.append("%s ran but emitted no warning with code deprecated_flag"
                                % spelling)
            elif spelling not in (warned[0].get("message") or ""):
                failures.append("the deprecated_flag event does not name %s: %r"
                                % (spelling, warned[0].get("message")))
            elif not warned[0].get("suggestion"):
                failures.append("the deprecated_flag event for %s carries no suggestion"
                                % spelling)
            else:
                notes.append("deprecated flag: %s runs and warns (%s)"
                             % (spelling, warned[0]["suggestion"]))

        # --quiet silences narration, not the notice that the command line will stop
        # working: it is exempt from the log level by code (cli_report.cpp), so a
        # script that passes only --quiet still sees it on stderr.
        if hush_run.returncode != 0:
            failures.append("the --quiet deprecated-flag run exited %d" % hush_run.returncode)
        elif "deprecated_flag" not in hush_run.stderr and "deprecated;" not in hush_run.stderr:
            failures.append("--quiet swallowed the deprecation warning: stderr was %r"
                            % hush_run.stderr.strip()[:200])
        else:
            notes.append("deprecated flag: --quiet does not suppress the warning")

        if valued_run is not None:
            events = load_json_events(valued_run.stdout) if valued_run.returncode == 0 else []
            named = [event for event in events if event.get("type") == "warning"
                     and event.get("code") == "deprecated_flag"
                     and valued_name in (event.get("message") or "")]
            if valued_run.returncode != 0:
                failures.append("the valued deprecated alias %s exited %d"
                                % (valued_name, valued_run.returncode))
            elif not named:
                failures.append("%s (a valued alias) ran without a deprecated_flag event"
                                % valued_name)
            else:
                notes.append("deprecated alias: %s runs and warns (%s)"
                             % (valued_name, named[0].get("suggestion")))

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
            # The full surface snapshot sits next to it (docs/cli-help-all.txt); the
            # path is derived rather than passed so the registered gate command in
            # tools/gates/manifest.json keeps checking both with one argument.
            stem, suffix = os.path.splitext(options.check_help)
            all_snapshot = stem + "-all" + suffix
            if not os.path.isfile(all_snapshot):
                failures.append("help snapshot %s is missing (run --write-help-all)" % all_snapshot)
            else:
                all_drift = help_drift(binary, all_snapshot, "--help-all")
                if all_drift:
                    failures.append("--help-all differs from %s:\n%s" % (all_snapshot, all_drift))
                else:
                    notes.append("help snapshot: %s matches" % all_snapshot)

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

        # ---- 4. GUI knobs argv accepted by the real binary -----------------
        gui_default_args = [
            "--input", model, "--output", os.path.join(workspace, "gui_def.obj"),
            "--target-quads", "20000", "--adaptivity", "0.5", "--anisotropy", "0",
            "--sharp-edge", "60", "--smooth-normal", "0", "--edge-scaling", "1",
            "--keep-island-fraction", "0", "--preset", "organic",
            "--threads", "0", "--deviation",
            "--uv-padding-px", "0", "--uv-relax", "0", "--bake-res", "2048",
            "--min-remesh-faces", "0", "--json", "--log-level", "debug", "--check-only",
        ]
        gui_toggled_args = [
            "--input", model, "--output", os.path.join(workspace, "gui_tog.obj"),
            "--target-quads", "8000", "--adaptivity", "0.25", "--anisotropy", "0.5",
            "--sharp-edge", "45", "--smooth-normal", "30", "--edge-scaling", "1.2",
            "--keep-island-fraction", "0.1", "--preset", "hard-surface",
            "--symmetry", "x", "--symmetry-mode", "soft-snap",
            "--symmetry-plane", "0.5", "--symmetry-tolerance", "0.01",
            "--threads", "2", "--upsample-levels", "2", "--upsample-mode", "phong",
            "--legacy-target-quads", "--weld-patches", "--legacy-holes",
            "--projected-caps", "--local-remesh", "--upsample-smooth",
            "--no-transfer-skin", "--uv-pack-by-material",
            "--uv-padding-px", "4", "--uv-relax", "2", "--bake-res", "1024",
            "--bake-textures", "--bake-normal", "--bake-orm", "--bake-height", "--bake-id",
            "--lods", "100%,50%", "--min-remesh-faces", "100",
            "--json", "--log-level", "debug", "--check-only",
        ]
        for label, gui_args in (("default", gui_default_args), ("toggled", gui_toggled_args)):
            gui_proc = run(binary, gui_args)
            if gui_proc.returncode != 0:
                failures.append("gui %s argv rejected by --check-only (rc=%d): %s"
                                % (label, gui_proc.returncode, gui_proc.stderr.strip()[:200]))
        notes.append("gui argv: default & toggled knob sets accepted by --check-only")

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
