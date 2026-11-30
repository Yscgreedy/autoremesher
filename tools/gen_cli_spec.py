#!/usr/bin/env python3
"""Generate --help and the contract's flags array from the one flag table.

src/cli/cli_spec.cpp is the flag list: one FlagSpec row per option parseArgs()
accepts. This tool reads that file (no C++ build needed) and renders the two
published surfaces from it:

  * docs/cli-help.txt        what "autoremesher --help" prints, byte for byte
  * docs/cli-contract.json   the "flags" array (the rest of the file is kept)

Two modes:

    python tools/gen_cli_spec.py --check    # generated == committed, exit 1 if not
    python tools/gen_cli_spec.py --write    # rewrite both files (backs them up)

--check also proves the table is complete: the long flags parseArgs() matches are
compared with the rows of the table as a set, and both counts are printed. A flag
that is parsed but not tabulated (or the other way round) fails the check, so the
table cannot drift away from the parser.

The contract keeps what the table does not carry: "since" (the requirement round
that introduced a flag) is read back from the committed contract by long name and
preserved, and every other top-level key of the file is written back untouched.
Flags are emitted in table order, which is --help order, so the file can be read
side by side with the help text.

Exit codes: 0 clean, 1 drift/completeness failure, 2 the inputs cannot be read.

Layout data lives here on purpose: the eight FlagSpec fields are fixed by P0-3
stage one, so the prologue, the section order and the one-letter argument
placeholder of each flag ("PATH", "N", "F", ...) are renderer data. The
placeholders below are exactly the ones kUsage prints; a valued flag without an
entry, or a Bool with one, fails the check.
"""

import argparse
import difflib
import hashlib
import json
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SPEC = os.path.join(ROOT, "src", "cli", "cli_spec.cpp")
ARGS = os.path.join(ROOT, "src", "cli", "cli_args.cpp")
VERSION_HEADER = os.path.join(ROOT, "src", "cli", "cli_internal.h")
HELP_DOC = os.path.join(ROOT, "docs", "cli-help.txt")
CONTRACT_DOC = os.path.join(ROOT, "docs", "cli-contract.json")
BACKUP_DIR = os.path.join(ROOT, "audit", "backup")
BUDGET_HEADER = os.path.join(ROOT, "src", "core", "contract", "budgetcalibration.h")
PIPELINE_HEADER = os.path.join(ROOT, "src", "core", "pipeline", "autoremesher.h")

# Flags whose documented default is a core constant rather than a number typed
# into the table.  The value that decides behaviour lives in the core (the budget
# ring, the hole policy); this table only states it, and the check below fails when
# the two disagree.  That is what stops a contract edit from moving the geometry:
# before this tie existed, editing a default here changed what a no-flag run did.
DEFAULT_TIES = {
    "--assume-yield": (BUDGET_HEADER, "kDefaultEfficiency"),
    "--graded-holes": (PIPELINE_HEADER, "kDefaultGradedHoleFilling"),
    "--seal-closed-holes": (PIPELINE_HEADER, "kDefaultSealClosedInputHoles"),
    "--cover-attempts": (PIPELINE_HEADER, "kDefaultCoverAttempts"),
}

# The argument placeholder kUsage prints after the flag name. Only non-Bool flags
# take a value, so a Bool must not appear here and every other Kind must.
PLACEHOLDERS = {
    "--input": "PATH",
    "--output": "PATH",
    "--uv-pack-items": "I",
    "--uv-margin": "F",
    "--uv-padding-px": "N",
    "--uv-relax": "N",
    "--bake-res": "R",
    "--min-remesh-faces": "N",
    "--uv-pack-repairs": "N",
    "--uv-overlap-target": "F",
    "--uv-mode": "M",
    "--symmetry": "AXIS",
    "--symmetry-plane": "F",
    "--symmetry-tolerance": "F",
    "--symmetry-mode": "M",
    "--symmetry-keep": "S",
    "--target-quads": "N",
    "--adaptivity": "F",
    "--anisotropy": "F",
    "--sharp-edge": "DEG",
    "--smooth-normal": "DEG",
    "--feature-deg": "F",          # no kUsage line; the placeholder follows its Kind
    "--edge-scaling": "F",
    "--preset": "P",
    "--model-type": "T",
    "--keep-island-fraction": "F",
    "--cover-attempts": "N",
    "--assume-yield": "F",
    "--curl-mode": "M",
    "--max-aspect": "F",
    "--twist-relax": "N",
    "--twist-relax-strength": "F",
    "--threads": "N",
    "--auto-candidates": "N",
    "--density-map": "PATH",
    "--intent": "M",
    "--skin-map": "PATH",
    "--export-skin": "PATH",
    "--preset-file": "PATH",
    "--unit-hint": "U",
    "--report": "PATH",
    "--output-format": "F",
    "--log-level": "L",
}

PROLOGUE = [
    "AutoRemesher {version} - automatic quad remeshing (headless)",
    "",
    "Usage:",
    "  autoremesher --input MODEL.obj --output OUT.obj --target-quads 20000 [options]",
    "",
]
EPILOGUE = [
    "Exit codes: 0 success, 1 usage/input error, 2 remeshing failed, 3 output failed.",
]
INDENT = 30


def fail(message):
    print("gen_cli_spec: %s" % message, file=sys.stderr)
    return 2


def read_text(path):
    with open(path, "r", encoding="utf-8", newline="") as handle:
        return handle.read()


def normalise(text):
    return text.replace("\r\n", "\n").replace("\r", "\n")


def sha256(text):
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


# --------------------------------------------------------------------- parsing

def unescape(literal):
    out = []
    index = 0
    while index < len(literal):
        char = literal[index]
        if char != "\\":
            out.append(char)
            index += 1
            continue
        index += 1
        if index >= len(literal):
            break
        code = literal[index]
        index += 1
        if code == "n":
            out.append("\n")
        elif code == "t":
            out.append("\t")
        elif code == "r":
            out.append("\r")
        elif code == '"':
            out.append('"')
        elif code == "\\":
            out.append("\\")
        elif code == "0":
            out.append("\0")
        else:
            out.append(code)
    return "".join(out)


def scan_string(text, index):
    """Read one C++ string literal starting at text[index] == '"'."""
    assert text[index] == '"'
    index += 1
    start = index
    while index < len(text):
        if text[index] == "\\":
            index += 2
            continue
        if text[index] == '"':
            return unescape(text[start:index]), index + 1
        index += 1
    raise ValueError("unterminated string literal")


def skip_blank(text, index):
    """Skip whitespace and comments, returning (index, section markers seen).

    Commas are values, not filler: they are what tells a row's fields apart, and
    adjacent string literals (a help line and its continuation) have none between
    them, which is how the caller tells the two cases apart.
    """
    markers = []
    while index < len(text):
        char = text[index]
        if char in " \t\r\n":
            index += 1
            continue
        if text.startswith("//", index):
            end = text.find("\n", index)
            if end < 0:
                end = len(text)
            match = re.match(r"//\s*@@section:\s*(.+?)\s*$", text[index:end])
            if match:
                markers.append(match.group(1))
            index = end
            continue
        if text.startswith("/*", index):
            end = text.find("*/", index)
            if end < 0:
                raise ValueError("unterminated block comment")
            index = end + 2
            continue
        return index, markers
    return index, markers


def parse_spec(path):
    """Return (rows, sections): rows in table order, sections as (title, [row])."""
    text = read_text(path)
    marker = "const FlagSpec kFlags[]"
    if marker not in text:
        raise ValueError("%s has no %s definition" % (path, marker))
    index = text.index(marker)
    index = text.index("{", index) + 1
    rows = []
    sections = []
    pending = []
    while True:
        index, markers = skip_blank(text, index)
        pending.extend(markers)
        if index >= len(text):
            raise ValueError("flag table is not closed")
        if text[index] == ",":
            index += 1
            continue
        if text[index] == "}":
            break
        if text[index] != "{":
            raise ValueError("expected '{' at offset %d: %r" % (index, text[index:index + 40]))
        index += 1
        values = []
        while True:
            index, _markers = skip_blank(text, index)
            char = text[index]
            if char == ",":
                index += 1
                continue
            if char == "}":
                index += 1
                break
            if char == '"':
                literal, index = scan_string(text, index)
                # Literals with no comma between them are one value: the help
                # text is written as one quoted line per help line.
                while True:
                    next_index, _ = skip_blank(text, index)
                    if next_index < len(text) and text[next_index] == '"':
                        tail, index = scan_string(text, next_index)
                        literal += tail
                    else:
                        break
                values.append(("str", literal))
                continue
            word = re.match(r"[A-Za-z_:][A-Za-z0-9_:]*", text[index:])
            if not word:
                raise ValueError("cannot read value at offset %d: %r" % (index, text[index:index + 40]))
            token = word.group(0)
            index += len(token)
            if token == "nullptr":
                values.append(("null", None))
            elif token.startswith("Kind::"):
                values.append(("kind", token.split("::", 1)[1]))
            elif token in ("true", "false"):
                values.append(("bool", token == "true"))
            else:
                raise ValueError("unexpected token %r in a flag row" % token)
        if len(values) != 8:
            raise ValueError("row has %d fields, expected 8: %r" % (len(values), values))
        row = {
            "long": values[0][1],
            "short": values[1][1],
            "kind": values[2][1],
            "range": values[3][1],
            "default": values[4][1],
            "help": values[5][1],
            "group": values[6][1],
            "pushedToCore": values[7][1],
            "section": pending[0] if pending else None,
        }
        if len(pending) > 1:
            raise ValueError("several @@section markers before %s: %r" % (row["long"], pending))
        pending = []
        if row["section"] and (not sections or sections[-1][0] != row["section"]):
            sections.append((row["section"], []))
        if not sections:
            raise ValueError("row %s comes before any @@section marker" % row["long"])
        sections[-1][1].append(row)
        rows.append(row)
    if pending:
        raise ValueError("dangling @@section marker: %r" % pending)
    return rows, sections


def parse_parser_flags(path):
    """Every long flag parseArgs compares against, straight from cli_args.cpp.

    Newlines are normalised first: the file is checked out CRLF on Windows and LF on
    the build host, and a substring search for a "\n}\n" function end silently found
    nothing on the CRLF copy (which surfaced as "substring not found" instead of a
    useful message).
    """
    text = normalise(read_text(path))
    start = text.index("bool parseArgs(int argc")
    body = text[start:text.index("\n}\n", start)]
    return set(re.findall(r'arg == "(--[a-z0-9-]+)"', body))


def read_version(override):
    if override:
        return override
    text = read_text(VERSION_HEADER)
    match = re.search(r'#define AR_VERSION "([^"]+)"', text)
    if not match:
        raise ValueError("cannot read AR_VERSION from %s" % VERSION_HEADER)
    return match.group(1)


# -------------------------------------------------------------------- rendering

def column(row):
    """The flag column exactly as kUsage prints it, without the trailing gap."""
    prefix = ("  %s, %s" % (row["short"], row["long"])) if row["short"] else ("      " + row["long"])
    placeholder = PLACEHOLDERS.get(row["long"], "")
    if placeholder:
        prefix += " " + placeholder
    return prefix


def render_row(row):
    prefix = column(row)
    if row["help"].startswith("\n"):
        return prefix + row["help"]
    gap = max(2, INDENT - len(prefix))
    return prefix + " " * gap + row["help"]


def render_help(sections, version):
    lines = [line.replace("{version}", version) for line in PROLOGUE]
    for title, rows in sections:
        lines.append(title + ":")
        lines.extend(render_row(row) for row in rows)
        lines.append("")
    lines.extend(EPILOGUE)
    return "\n".join(lines) + "\n"


USAGE_INC = os.path.join(ROOT, "src", "cli", "cli_usage_generated.h")


def render_usage_include(sections, version):
    """The same help text as a C++ header, so the binary cannot drift from it.

    The alternative - formatting the help in C++ at runtime - duplicates the
    layout rules (indent column, wrapping, section order) in two languages, which
    is the drift this generator exists to remove.  Here the layout lives once, in
    render_help(), and the compiler sees a plain string literal.

    The version is left as the AR_VERSION token so a release bump does not have to
    regenerate this file.
    """
    text = render_help(sections, version)
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines = lines[:-1]
    body = []
    for index, line in enumerate(lines):
        escaped = line.replace("\\", "\\\\").replace('"', '\\"')
        if index == 0 and version:
            escaped = escaped.replace(version, '" AR_VERSION "', 1)
        body.append('    "%s\\n"' % escaped)
    body[-1] += ";"
    out = [
        "// Generated by tools/gen_cli_spec.py from src/cli/cli_spec.cpp -- do not edit.",
        "// Regenerate: python tools/gen_cli_spec.py --write-inc",
        "// --check fails when this file and the table disagree, so hand edits are caught.",
        "// clang-format off: the wrap positions in this literal are the help layout, so a",
        "// formatter that re-flowed them would change --help while looking like a style fix.",
        "#ifndef AUTO_REMESHER_CLI_USAGE_GENERATED_H",
        "#define AUTO_REMESHER_CLI_USAGE_GENERATED_H",
        "",
        "static const char kUsageText[] =",
    ]
    out.extend(body)
    out.extend(["", "// clang-format on", "", "#endif", ""])
    return "\n".join(out)


# ------------------------------------------------- effective_params coverage (P1-5)
# The report block that is supposed to let a caller reproduce a run.  It once
# echoed 34 of the 42 setters a run pushes, so replaying it produced a different
# solve.  The check below is what keeps that from happening again: every flag the
# table marks pushedToCore must either camel-case onto a key the block emits, or be
# named here with the key it feeds (or None for a spelling that only changes how the
# run reports itself).
#
# A new knob therefore has exactly two ways to pass: echo it under its own name, or
# classify it here.  Silently pushing it and forgetting the report fails the check.
EFFECTIVE_ALIAS = {
    "--no-uv": "writeUvs",
    "--no-uv-pack": "uvPackItems",
    "--uv-overlap-target": "uvOverlapTarget",
    "--uv-split-self-overlap": "uvSplitSelfOverlap",
    "--no-uv-split-self-overlap": "uvSplitSelfOverlap",
    "--symmetry": "symmetryAxis",
    "--symmetry-keep": "symmetryKeepPositive",
    "--sharp-edge": "sharpEdgeDegrees",
    "--smooth-normal": "smoothNormalDegrees",
    "--feature-deg": "featureDegrees",
    "--legacy-target-quads": "exactTargetQuads",
    "--absolute-tolerance": "relativeTolerance",
    "--keep-all-islands": "keepIslandFraction",
    "--legacy-holes": "gradedHoles",
    "--no-seal-closed-holes": "sealClosedInputHoles",
    "--seal-closed-holes": "sealClosedInputHoles",
    "--no-clean-degenerate": "cleanDegenerate",
    "--cover-attempts": "coverAttempts",
    "--curl-mode": "curlMode",
    "--density-from-vertex-color": "densityMap",
    "--density-map": "densityMap",
    "--material-boundaries": "materialBoundaries",
    "--intent": "intent",
    "--skin-map": "skinMap",
    "--transfer-skin": "transferSkinning",
    "--no-transfer-skin": "transferSkinning",
    "--uv-padding-px": "uvPaddingPx",
    "--uv-relax": "uvRelax",
    "--bake-res": "bakeResolution",
    "--uv-pack-by-material": "uvPackByMaterial",
    "--deviation": "measureDeviation",
    "--no-flow-metrics": "flowMetrics",
    # Spellings that change the report itself, not the geometry.
    "--json": None,
    "--progress": None,
    "--verbose": None,
    "--quiet": None,
}


def camel_case(flag):
    parts = flag.lstrip("-").split("-")
    return parts[0] + "".join(part[:1].upper() + part[1:] for part in parts[1:])


def parse_echoed_keys(path):
    """The keys effectiveParamsJson() emits, read off the source."""
    # Newlines normalised for the same reason as parse_parser_flags: a Windows
    # checkout is CRLF and the "\n}\n" function end would not be found.
    text = normalise(read_text(path))
    marker = "std::string effectiveParamsJson"
    index = text.index(marker)
    body = text[index:text.index("\n}\n", index)]
    return set(re.findall(r'\\"([A-Za-z_][A-Za-z0-9_]*)\\":', body))


def check_default_ties(rows):
    """Every tied flag must state the value the core actually uses."""
    problems = []
    by_long = {row["long"]: row for row in rows}
    for flag, (path, name) in DEFAULT_TIES.items():
        row = by_long.get(flag)
        if row is None:
            problems.append("%s is tied to %s but the table has no such row" % (flag, name))
            continue
        try:
            text = normalise(read_text(path))
        except OSError as error:
            problems.append(str(error))
            continue
        match = re.search(r"\b%s\s*=\s*([^;]+);" % re.escape(name), text)
        if not match:
            problems.append("%s: %s not found" % (os.path.basename(path), name))
            continue
        core_value = match.group(1).strip()
        if row["default"] != core_value:
            problems.append("%s documents default %r but %s says %s"
                            % (flag, row["default"], name, core_value))
    return problems, len(DEFAULT_TIES)


def check_effective_params(rows, report_path):
    """Every pushed flag must land in a key the report emits, or be classified."""
    problems = []
    echoed = parse_echoed_keys(report_path)
    pushed = [row["long"] for row in rows if row.get("pushedToCore")]
    unclassified = []
    for flag in pushed:
        key = camel_case(flag) if camel_case(flag) in echoed else EFFECTIVE_ALIAS.get(flag)
        if key is None and flag not in EFFECTIVE_ALIAS:
            unclassified.append(flag)
        elif key is not None and key not in echoed:
            problems.append("%s is classified as %r but effective_params has no such key"
                            % (flag, key))
    if unclassified:
        problems.append("pushed to a core setter but not echoed in effective_params and not "
                        "classified in EFFECTIVE_ALIAS: %s" % ", ".join(sorted(unclassified)))
    stale = sorted(flag for flag in EFFECTIVE_ALIAS if flag not in pushed)
    if stale:
        problems.append("EFFECTIVE_ALIAS names flag(s) the table does not mark pushedToCore: %s"
                        % ", ".join(stale))
    return problems, len(pushed), len(echoed)


def contract_flag(row):
    """What --help prints in the flag column, without the layout indent.

    "--input" alone would lose the short spelling and the argument placeholder,
    and smoke_contract.py checks each of these strings against the committed help
    text, so the contract entry is exactly the column a reader sees.
    """
    return column(row).strip()


def build_contract_flags(rows, since_by_flag):
    flags = []
    for row in rows:
        flags.append({
            "flag": contract_flag(row),
            "since": since_by_flag.get(row["long"]),
            "kind": row["kind"],
            "range": row["range"],
            "defaultValue": row["default"],
            "contractGroup": row["group"],
            "pushedToCore": row["pushedToCore"],
        })
    return flags


def since_from_contract(path):
    """Carry the requirement round of every flag the committed contract knows."""
    if not os.path.isfile(path):
        return {}, []
    try:
        with open(path, "r", encoding="utf-8") as handle:
            document = json.load(handle)
    except (OSError, ValueError):
        return {}, []
    mapping = {}
    order = []
    for entry in document.get("flags") or []:
        match = re.search(r"--[a-z0-9-]+", entry.get("flag", ""))
        if not match:
            continue
        mapping[match.group(0)] = entry.get("since")
        order.append(match.group(0))
    return mapping, order


# ------------------------------------------------------------------ validation

def validate(rows, sections, parser_flags):
    """Everything that must hold before a single byte is written."""
    problems = []

    names = [row["long"] for row in rows]
    duplicates = sorted({name for name in names if names.count(name) > 1})
    if duplicates:
        problems.append("duplicate rows: %s" % duplicates)

    missing = sorted(parser_flags - set(names))
    extra = sorted(set(names) - parser_flags)
    if missing:
        problems.append("parseArgs accepts %d flag(s) the table does not list: %s"
                        % (len(missing), ", ".join(missing)))
    if extra:
        problems.append("the table lists %d flag(s) parseArgs does not accept: %s"
                        % (len(extra), ", ".join(extra)))

    for row in rows:
        placeholder = PLACEHOLDERS.get(row["long"], "")
        if row["kind"] == "Bool" and placeholder:
            problems.append("%s is a Bool but has the placeholder %r" % (row["long"], placeholder))
        if row["kind"] != "Bool" and not placeholder:
            problems.append("%s takes a value but has no placeholder in PLACEHOLDERS" % row["long"])
        if not row["help"].strip():
            problems.append("%s has no help text" % row["long"])
        if row["group"] not in ("geometry", "uv", "output", "hole",
                                "symmetry", "report", "io", "misc"):
            problems.append("%s has an unknown contractGroup %r" % (row["long"], row["group"]))
    unknown = sorted(set(PLACEHOLDERS) - set(names))
    if unknown:
        problems.append("PLACEHOLDERS names flags the table does not have: %s" % ", ".join(unknown))

    covered = set()
    for title, section_rows in sections:
        for row in section_rows:
            covered.add(row["long"])
        if not section_rows:
            problems.append("section %r is empty" % title)
    if covered != set(names):
        problems.append("sections do not cover the table: %s" % sorted(set(names) - covered))
    if len(sections) < 2:
        problems.append("expected at least two help sections, found %d" % len(sections))
    return problems


def undocumented(rows):
    return [row for row in rows if row["help"].startswith("TODO:")]


# ---------------------------------------------------------------- diff helpers

def line_diff(old, new, old_name, new_name, context=2):
    diff = list(difflib.unified_diff(old.splitlines(True), new.splitlines(True),
                                     fromfile=old_name, tofile=new_name, n=context))
    added = sum(1 for line in diff if line.startswith("+") and not line.startswith("+++"))
    removed = sum(1 for line in diff if line.startswith("-") and not line.startswith("---"))
    return "".join(diff[:200]), added, removed


def dump_json(document):
    return json.dumps(document, indent=2, ensure_ascii=False) + "\n"


# ---------------------------------------------------------------------- modes

def report_summary(rows, sections, version):
    todo = undocumented(rows)
    groups = {}
    for row in rows:
        groups[row["group"]] = groups.get(row["group"], 0) + 1
    print("spec: %d flags in %d help sections (version %s)"
          % (len(rows), len(sections), version))
    print("  kinds: " + ", ".join("%s=%d" % (kind, sum(1 for row in rows if row["kind"] == kind))
                                  for kind in ("Bool", "Int", "Double", "String", "Enum", "Path", "Counter")))
    print("  groups: " + ", ".join("%s=%d" % item for item in sorted(groups.items())))
    print("  pushedToCore: %d of %d" % (sum(1 for row in rows if row["pushedToCore"]), len(rows)))
    print("  TODO help (accepted by parseArgs, never documented): %d %s"
          % (len(todo), ", ".join(row["long"] for row in todo)))


def cmd_check(options):
    try:
        rows, sections = parse_spec(options.spec)
        parser_flags = parse_parser_flags(options.args)
        version = read_version(options.version)
    except (OSError, ValueError) as error:
        return fail(str(error))

    problems = validate(rows, sections, parser_flags)
    report_summary(rows, sections, version)
    print("completeness: parseArgs=%d table=%d -> A %s B"
          % (len(parser_flags), len(rows), "==" if parser_flags == set(row["long"] for row in rows) else "!="))

    generated_help = render_help(sections, version)
    committed_help = normalise(read_text(options.help_doc)) if os.path.isfile(options.help_doc) else ""
    if generated_help != committed_help:
        diff, added, removed = line_diff(committed_help, generated_help,
                                         "%s (committed)" % os.path.basename(options.help_doc),
                                         "--help (generated)")
        problems.append("generated --help differs from %s (%d line(s) added, %d removed):\n%s"
                        % (options.help_doc, added, removed, diff))
    else:
        print("help: generated == %s (%d line(s), %d byte(s))"
              % (options.help_doc, generated_help.count("\n"), len(generated_help.encode("utf-8"))))

    tie_problems, tied_count = check_default_ties(rows)
    if tie_problems:
        problems.extend(tie_problems)
    else:
        print("defaults: %d flag default(s) restate a core constant" % tied_count)

    coverage_problems, pushed_count, echoed_count = check_effective_params(rows, options.report_source)
    if coverage_problems:
        problems.extend(coverage_problems)
    else:
        print("effective_params: %d pushed flag(s) covered by %d echoed key(s)"
              % (pushed_count, echoed_count))

    # The binary prints the header, not the table: if they disagree the compiled
    # --help is a stale copy of the contract, which is the exact failure the
    # table exists to prevent.
    generated_inc = render_usage_include(sections, version)
    committed_inc = normalise(read_text(USAGE_INC)) if os.path.isfile(USAGE_INC) else ""
    if not committed_inc:
        problems.append("%s is missing (run --write-inc)" % USAGE_INC)
    elif generated_inc != committed_inc:
        diff, added, removed = line_diff(committed_inc, generated_inc,
                                         "%s (committed)" % os.path.basename(USAGE_INC),
                                         "%s (generated)" % os.path.basename(USAGE_INC))
        problems.append("generated help header differs (%d line(s) added, %d removed):\n%s"
                        % (added, removed, diff))
    else:
        print("usage-include: generated == %s (%d line(s))"
              % (USAGE_INC, generated_inc.count("\n")))

    if not os.path.isfile(options.contract_doc):
        problems.append("contract %s is missing" % options.contract_doc)
    else:
        try:
            with open(options.contract_doc, "r", encoding="utf-8") as handle:
                committed_contract = json.load(handle)
        except (OSError, ValueError) as error:
            problems.append("cannot read %s: %s" % (options.contract_doc, error))
            committed_contract = None
        if committed_contract is not None:
            since_by_flag, _order = since_from_contract(options.contract_doc)
            expected_flags = build_contract_flags(rows, since_by_flag)
            committed_flags = committed_contract.get("flags") or []
            if committed_flags != expected_flags:
                old_text = dump_json({"flags": committed_flags})
                new_text = dump_json({"flags": expected_flags})
                diff, added, removed = line_diff(old_text, new_text,
                                                 "%s flags (committed)" % os.path.basename(options.contract_doc),
                                                 "flags (generated)", context=1)
                problems.append("contract flags differ (%d added, %d removed):\n%s"
                                % (added, removed, diff))
            else:
                print("contract: flags == %s (%d entries)"
                      % (options.contract_doc, len(committed_flags)))
            unknown_since = [row["long"] for row in rows if since_by_flag.get(row["long"]) is None]
            if unknown_since:
                print("  since=null (round never recorded): %d %s"
                      % (len(unknown_since), ", ".join(unknown_since)))

    if problems:
        for problem in problems:
            print("DRIFT: %s" % problem)
        return 1
    print("gen_cli_spec: OK")
    return 0


def backup(path, stamp):
    if not os.path.isfile(path):
        return None
    os.makedirs(BACKUP_DIR, exist_ok=True)
    name = "%s.%s.bak" % (os.path.basename(path), stamp)
    target = os.path.join(BACKUP_DIR, name)
    with open(path, "rb") as source, open(target, "wb") as sink:
        sink.write(source.read())
    return target


def cmd_write(options):
    try:
        rows, sections = parse_spec(options.spec)
        parser_flags = parse_parser_flags(options.args)
        version = read_version(options.version)
    except (OSError, ValueError) as error:
        return fail(str(error))

    problems = validate(rows, sections, parser_flags)
    if problems:
        for problem in problems:
            print("DRIFT: %s" % problem)
        return 1

    generated_help = render_help(sections, version)
    since_by_flag, same_order = since_from_contract(options.contract_doc)
    if not os.path.isfile(options.contract_doc):
        return fail("contract %s is missing; --write only updates the flags array "
                    "of an existing contract" % options.contract_doc)

    with open(options.contract_doc, "r", encoding="utf-8") as handle:
        contract = json.load(handle)
    expected_flags = build_contract_flags(rows, since_by_flag)
    old_flags = contract.get("flags") or []
    contract["flags"] = expected_flags
    contract_text = dump_json(contract)

    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    backups = []
    # The snapshot keeps the file's own line endings: it is compared after
    # normalising them (tools/smoke_contract.py does the same), but rewriting a
    # CRLF checkout with LF would put 184 unrelated lines in the diff.
    committed_help_raw = read_text(options.help_doc) if os.path.isfile(options.help_doc) else ""
    newline = "\r\n" if "\r\n" in committed_help_raw else "\n"
    help_text = generated_help if newline == "\n" else generated_help.replace("\n", "\r\n")
    committed_contract_raw = read_text(options.contract_doc)

    for path, before, after in ((options.help_doc, committed_help_raw, help_text),
                                (options.contract_doc, committed_contract_raw, contract_text)):
        if before == after and os.path.isfile(path):
            continue
        saved = backup(path, stamp)
        if saved:
            backups.append((saved, sha256(normalise(before))))
        with open(path, "w", encoding="utf-8", newline="") as handle:
            handle.write(after)

    report_summary(rows, sections, version)
    print("completeness: parseArgs=%d table=%d -> A %s B"
          % (len(parser_flags), len(rows), "==" if parser_flags == set(row["long"] for row in rows) else "!="))
    added = [row["long"] for row in rows if row["long"] not in set(same_order)]
    print("help: wrote %s (%d lines, newline=%s)"
          % (options.help_doc, generated_help.count("\n"), "CRLF" if newline == "\r\n" else "LF"))
    print("contract: wrote %s (flags %d -> %d)" % (options.contract_doc, len(old_flags), len(expected_flags)))
    if added:
        print("  flags the committed contract did not list: %d %s" % (len(added), ", ".join(added)))
    if backups:
        for path, digest in backups:
            print("backup: %s (sha256 %s of the original, newline-normalised)" % (path, digest[:16]))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true", help="verify the committed files (default)")
    parser.add_argument("--write", action="store_true", help="rewrite the committed files")
    parser.add_argument("--spec", default=SPEC, help="the flag table (src/cli/cli_spec.cpp)")
    parser.add_argument("--args", default=ARGS, help="the parser measured against (src/cli/cli_args.cpp)")
    parser.add_argument("--help-doc", default=HELP_DOC, help="the committed --help snapshot")
    parser.add_argument("--contract-doc", default=CONTRACT_DOC, help="the committed contract")
    parser.add_argument("--report-source",
                        default=os.path.join(ROOT, "src", "cli", "cli_report.cpp"),
                        help="the file that emits effective_params")
    parser.add_argument("--version", default=None, help="override AR_VERSION (default: cli_internal.h)")
    parser.add_argument("--print-help", action="store_true", help="print the generated help and exit")
    parser.add_argument("--write-inc", action="store_true",
                        help="rewrite the generated help header (src/cli/cli_usage_generated.h)")
    options = parser.parse_args()
    if options.write and options.check:
        return fail("--write and --check are separate modes")
    if options.write_inc:
        rows, sections = parse_spec(options.spec)
        text = render_usage_include(sections, read_version(options.version))
        before = read_text(USAGE_INC) if os.path.isfile(USAGE_INC) else ""
        if normalise(before) == normalise(text):
            print("usage-include: %s is already up to date" % USAGE_INC)
            return 0
        with open(USAGE_INC, "w", encoding="utf-8", newline="") as handle:
            handle.write(text)
        print("usage-include: wrote %s (%d lines, var: %s)"
              % (USAGE_INC, text.count("\n"), "AR_VERSION"))
        return 0
    if options.print_help:
        rows, sections = parse_spec(options.spec)
        sys.stdout.write(render_help(sections, read_version(options.version)))
        return 0
    if options.write:
        return cmd_write(options)
    return cmd_check(options)


if __name__ == "__main__":
    sys.exit(main())
