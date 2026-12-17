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
# Every translation unit that can carry a "arg == "--flag"" comparison.  The
# parser is split by parameter category, so the literals do not all sit in one
# file: cli_args.cpp holds the dispatcher and the shared helpers, and
# cli_args_parse_groups.cpp holds the categories.  The scan is the union over
# this list, so a category added to either file is still measured against the
# table; a file that disappears is an error, not an empty scan.
ARGS = os.path.join(ROOT, "src", "cli", "cli_args.cpp")
ARGS_PARSE_GROUPS = os.path.join(ROOT, "src", "cli", "cli_args_parse_groups.cpp")
PARSER_SOURCES = [ARGS, ARGS_PARSE_GROUPS]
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
    "--upsample-levels": (PIPELINE_HEADER, "kDefaultUpsampleLevels"),
}

# The argument placeholder kUsage prints after the flag name. Only non-Bool flags
# take a value, so a Bool must not appear here and every other Kind must.
PLACEHOLDERS = {
    "--input": "PATH",
    "--output": "PATH",
    "--uv-pack-items": "I",
    "--auto-groups": "MODE",
    "--uv-margin": "F",
    "--uv-padding-px": "N",
    "--uv-relax": "N",
    "--bake-res": "R",
    "--bake-ao-samples": "N",
    "--bake-ao-distance": "F",
    "--min-remesh-faces": "N",
    "--uv-pack-repairs": "N",
    "--uv-overlap-target": "F",
    "--uv-mode": "M",
    "--normal-mode": "M",
    "--symmetry": "AXIS",
    "--symmetry-plane": "F",
    "--symmetry-tolerance": "F",
    "--symmetry-mode": "M",
    "--symmetry-keep": "S",
    "--symmetry-min-match": "PCT",
    "--target-quads": "N",
    "--adaptivity": "F",
    "--anisotropy": "F",
    "--sharp-edge": "DEG",
    "--smooth-normal": "DEG",
    "--feature-deg": "F",          # no kUsage line; the placeholder follows its Kind
    "--genus-voxel-scale": "F",
    "--genus-seal-radius": "N",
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
    "--intent-map": "SPEC",
    "--max-bone-influences": "N",
    "--skin-map": "PATH",
    "--export-skin": "PATH",
    "--export-collision": "M",
    "--collision-target-faces": "N",
    "--preset-file": "PATH",
    "--unit-hint": "U",
    "--report": "PATH",
    "--output-format": "F",
    "--gltf-compress": "M",
    "--log-level": "L",
    "--upsample-levels": "N",
    "--upsample-mode": "M",
    "--lods": "LIST",
    "--lod-bake": "M",
    "--remove-debris-ratio": "F",
    "--min-island-faces": "N",
    "--fill-small-holes": "N",
    "--stitch-cracks-tolerance": "F",
    "--weld-input-tolerance": "F",
    "--pivot": "M",
    "--up-axis": "A",
    "--normalize-scale": "F",
    "--export-diagnostic": "MODE",
    "--diagnostic-palette": "M",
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

# The two help surfaces.  --help is the core tier: what a daily run needs.  --help-all
# is every row, with a deprecated row annotated by the replacement the run's warning
# names.  Both are generated from the same table and both are committed snapshots,
# so shrinking the core face is a reviewable diff rather than a deletion.
CORE_HINT = [
    "This is the everyday surface: the switches a normal run needs.  Run",
    '"autoremesher --help-all" for every switch this build parses, including the',
    "advanced solver knobs, the legacy algorithms and the deprecated spellings.",
    "",
]
ALL_HINT = [
    'Every switch this build parses.  A row marked "deprecated:" still works, warns',
    "once per run and goes away in a later release; plain --help shows the everyday",
    "subset only.",
    "",
]
HELP_ALL_DOC = os.path.join(ROOT, "docs", "cli-help-all.txt")

# The tier is a field of the row (see FlagSpec in src/cli/cli_spec.h): the ninth
# initialiser when a row is Advanced/Deprecated, and a tenth for a deprecated row's
# replacement.  A row that stops at the eighth is Tier::Core by the struct's default,
# which is read off the header rather than restated here.
TIER_HEADER = os.path.join(ROOT, "src", "cli", "cli_spec.h")
DEFAULT_TIER_RE = re.compile(r"Tier\s+tier\s*=\s*Tier::(Core|Advanced|Deprecated)\s*;")
# The tier spellings are read off tierName() (parse_tier_names), not restated here:
# the C++ is the one place they are written, and the contract and the help text are
# rendered from what it says.
TIER_NAME_RE = re.compile(r'case\s+Tier::(\w+)\s*:\s*\n\s*return\s+"([a-z]+)"\s*;')

# --help is a curated surface, so its size is a ratchet rather than a fact: it may
# shrink freely and grows only with a deliberate bump here.
#
# The two absolute caps are the M15 acceptance criterion ("--help 行数与展示开关数减少
# ≥ 50%") measured against the surface as it was before the split, not against a
# ratio the other surface could drift to meet: before M15 --help printed 240 lines
# and 81 flags, so half of it is 120 lines and 41 flags.  The ratio below is kept as
# well, because a --help-all that grows to 500 lines must not make a 200-line --help
# look acceptable.
HELP_SHRINK_MIN = 0.50
HELP_LINE_BUDGET = 120
CORE_FLAG_BUDGET = 41


def fail(message):
    print("gen_cli_spec: %s" % message, file=sys.stderr)
    return 2


def read_text(path):
    with open(path, "r", encoding="utf-8", newline="") as handle:
        return handle.read()


def normalise(text):
    return text.replace("\r\n", "\n").replace("\r", "\n")


def strip_cpp(text, keep_literals=False):
    """Blank C++ comments (and, unless keep_literals, string/char literals).

    Newlines are kept and the result has the same length as the input, so offsets
    stay valid against the original.  A code-shape check on this text cannot be
    satisfied by prose in a comment or a string literal.
    """
    out = []
    index = 0
    size = len(text)
    while index < size:
        char = text[index]
        if char == "/" and index + 1 < size and text[index + 1] == "/":
            end = index + 2
            while end < size and text[end] != "\n":
                end += 1
            out.append("".join("\n" if ch == "\n" else " " for ch in text[index:end]))
            index = end
        elif char == "/" and index + 1 < size and text[index + 1] == "*":
            end = text.find("*/", index + 2)
            end = size if end < 0 else end + 2
            out.append("".join("\n" if ch == "\n" else " " for ch in text[index:end]))
            index = end
        elif char in ('"', "'"):
            quote = char
            end = index + 1
            while end < size:
                if text[end] == "\\":
                    end += 2
                    continue
                if text[end] == quote:
                    end += 1
                    break
                end += 1
            chunk = text[index:end]
            if keep_literals:
                out.append(chunk)
            else:
                out.append("".join("\n" if ch == "\n" else " " for ch in chunk))
            index = end
        else:
            out.append(char)
            index += 1
    return "".join(out)


def cpp_braced_body(text, open_index):
    """The text between the brace at open_index and its matching close."""
    depth = 0
    for index in range(open_index, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[open_index + 1:index]
    raise ValueError("unterminated brace body at offset %d" % open_index)


def cpp_function_body(text, name):
    marker = re.search(r"\bvoid\s+%s\s*\([^;{}]*\)\s*\{" % re.escape(name), text)
    if not marker:
        raise ValueError("cannot find %s() definition" % name)
    return cpp_braced_body(text, marker.end() - 1)


def member_reads(body, owner):
    """owner.field reads in a stripped body, excluding an assignment target."""
    return set(re.findall(
        r"(?<![\w.])%s\.([A-Za-z_][A-Za-z0-9_]*)\b(?!\s*=[^=])" % re.escape(owner), body))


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


def parse_default_tier(path=TIER_HEADER):
    """The tier a row gets when it does not name one: FlagSpec's default member."""
    text = normalise(read_text(path))
    match = DEFAULT_TIER_RE.search(text)
    if not match:
        raise ValueError("%s: cannot read FlagSpec's default tier" % path)
    return match.group(1).lower()


def parse_spec(path, default_tier=None):
    """Return (rows, sections): rows in table order, sections as (title, [row]).

    Each row carries its tier and (for a Deprecated row) the replacement, read from
    the row's own ninth and tenth initialisers; a row without them is the default.
    """
    if default_tier is None:
        default_tier = parse_default_tier()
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
            elif token.startswith("Tier::"):
                values.append(("tier", token.split("::", 1)[1].lower()))
            elif token in ("true", "false"):
                values.append(("bool", token == "true"))
            else:
                raise ValueError("unexpected token %r in a flag row" % token)
        # 8 fields is the M15-before row: no tier column, so the struct's default
        # applies.  9 adds the tier, 10 adds a deprecated row's replacement.
        if len(values) not in (8, 9, 10):
            raise ValueError("row has %d fields, expected 8, 9 or 10: %r"
                             % (len(values), values))
        if len(values) >= 9 and values[8][0] != "tier":
            raise ValueError("ninth field of %r is %r, expected Tier::"
                             % (values[0][1], values[8][0]))
        if len(values) == 10 and values[9][0] != "str":
            raise ValueError("tenth field of %r is %r, expected the replacement string"
                             % (values[0][1], values[9][0]))
        if len(values) == 9 and values[8][1] == "deprecated":
            raise ValueError("%s is Deprecated without a replacement (tenth field)"
                             % values[0][1])
        row = {
            "long": values[0][1],
            "short": values[1][1],
            "kind": values[2][1],
            "range": values[3][1],
            "default": values[4][1],
            "help": values[5][1],
            "group": values[6][1],
            "pushedToCore": values[7][1],
            "tier": values[8][1] if len(values) >= 9 else default_tier,
            "replacement": values[9][1] if len(values) == 10 else None,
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


def parse_parser_flags(paths):
    """Every long flag the parser compares against, from every parser source.

    parseArgs() is split by parameter category, so the comparisons happen in the
    category functions and the union over the sources is what the table is measured
    against.  Every source must exist
    and the union must be non-empty: a renamed or moved file would otherwise make
    this scan silently empty and every flag look unlisted.  A source that is listed
    but carries no comparison of its own is fine - cli_args.cpp now holds only the
    dispatcher - which is why the emptiness test is on the union, not per file.

    Newlines are normalised first: the file is checked out CRLF on Windows and LF on
    the build host, and a substring search for a "\n}\n" function end silently found
    nothing on the CRLF copy (which surfaced as "substring not found" instead of a
    useful message).
    """
    if isinstance(paths, str):
        paths = [paths]
    found = set()
    for path in paths:
        text = normalise(read_text(path))
        found |= set(re.findall(r'arg == "(--[a-z0-9-]+)"', text))
    if not found:
        raise ValueError("no arg == \"--flag\" comparison in %s; keep PARSER_SOURCES in "
                         "step with the parser"
                         % ", ".join(os.path.basename(path) for path in paths))
    return found


def parse_tier_names(path):
    """The tier vocabulary, in declaration order, read off tierName()."""
    text = normalise(read_text(path))
    marker = "const char* tierName(Tier tier)"
    if marker not in text:
        raise ValueError("%s has no %s definition" % (path, marker))
    start = text.index(marker)
    body = text[start:text.index("\n}\n", start)]
    names = tuple(match.group(2) for match in TIER_NAME_RE.finditer(body))
    if not names:
        raise ValueError("%s: tierName() names no tier" % path)
    return names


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


def render_row(row, mode="core"):
    """One row as --help prints it.

    mode "all" annotates a deprecated row with the replacement the run's warning
    names, so --help-all is the one place a reader can see both that a spelling is
    going away and what to write instead.  The flag column itself is never touched:
    smoke_contract.py matches the contract's column string against the help text,
    and the row's own lines have to stay where a reader expects them.
    """
    prefix = column(row)
    if row["help"].startswith("\n"):
        text = prefix + row["help"]
    else:
        gap = max(2, INDENT - len(prefix))
        text = prefix + " " * gap + row["help"]
    if mode == "all" and row["tier"] == "deprecated":
        # On its own line under the row rather than glued to the first help line:
        # the help text of a wrapped row must stay readable, and the bracket has to
        # stay belongable to the row above it.
        text += "\n" + " " * INDENT + "[deprecated: " + str(row["replacement"]) + "]"
    return text


def row_in_mode(row, mode):
    return mode == "all" or row["tier"] == "core"


def render_help(sections, version, mode="core"):
    lines = [line.replace("{version}", version) for line in PROLOGUE]
    lines.extend(CORE_HINT if mode == "core" else ALL_HINT)
    for title, rows in sections:
        shown = [row for row in rows if row_in_mode(row, mode)]
        if not shown:
            continue
        lines.append(title + ":")
        lines.extend(render_row(row, mode) for row in shown)
        lines.append("")
    lines.extend(EPILOGUE)
    return "\n".join(lines) + "\n"


USAGE_INC = os.path.join(ROOT, "src", "cli", "cli_usage_generated.h")


def help_literal(body, name, version):
    """One help text as a C string literal body, with the AR_VERSION token kept."""
    lines = body.split("\n")
    if lines and lines[-1] == "":
        lines = lines[:-1]
    out = [name]
    literal = []
    for index, line in enumerate(lines):
        escaped = line.replace("\\", "\\\\").replace('"', '\\"')
        if index == 0 and version:
            escaped = escaped.replace(version, '" AR_VERSION "', 1)
        literal.append('    "%s\\n"' % escaped)
    literal[-1] += ";"
    out.extend(literal)
    return out


def render_usage_include(sections, version):
    """Both help texts as one C++ header, so the binary cannot drift from them.

    The alternative - formatting the help in C++ at runtime - duplicates the
    layout rules (indent column, wrapping, section order) in two languages, which
    is the drift this generator exists to remove.  Here the layout lives once, in
    render_help(), and the compiler sees a plain string literal per surface.

    The version is left as the AR_VERSION token so a release bump does not have to
    regenerate this file.
    """
    core = render_help(sections, version, "core")
    every = render_help(sections, version, "all")
    out = [
        "// Generated by tools/gen_cli_spec.py from src/cli/cli_spec.cpp -- do not edit.",
        "// Regenerate: python tools/gen_cli_spec.py --write-inc",
        "// --check fails when this file and the table disagree, so hand edits are caught.",
        "// clang-format off: the wrap positions in this literal are the help layout, so a",
        "// formatter that re-flowed them would change --help while looking like a style fix.",
        "#ifndef AUTO_REMESHER_CLI_USAGE_GENERATED_H",
        "#define AUTO_REMESHER_CLI_USAGE_GENERATED_H",
        "",
        "// --help: the Tier::Core rows only (see kFlagTiers in cli_spec.cpp).",
    ]
    out.extend(help_literal(core, "static const char kUsageText[] =", version))
    out.extend([
        "",
        "// --help-all: every row, a deprecated one annotated with its replacement.",
    ])
    out.extend(help_literal(every, "static const char kUsageAllText[] =", version))
    out.extend(["", "// clang-format on", "", "#endif", ""])
    return "\n".join(out)


# ------------------------------------------------- effective_params coverage (P1-5)
# The report block that is supposed to let a caller reproduce a run.  A block that
# echoes only a subset of the setters a run pushes makes the replay produce a
# different solve, which is what the check below prevents: every flag the table
# marks pushedToCore must either camel-case onto a key the block emits, or be named
# here with the key it feeds (or None for a spelling that only changes how the run
# reports itself).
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
    "--no-upsample-smooth": "upsampleSmooth",
    "--no-subd-limit-fit": "subdLimitFit",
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
    marker = "JsonValue effectiveParamsJson"
    index = text.index(marker)
    body = text[index:text.index("\n}\n", index)]
    return set(re.findall(r'\.set\(\s*"([A-Za-z_][A-Za-z0-9_]*)"', body))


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


# ------------------------------------------------- single configure entry
# Every pushedToCore flag must be consumed in src/cli/cli_configure.cpp and no
# caller path may keep a duplicate AutoRemesher setter chain.
#
# Most parser branches write a single Options field. For the few that write
# several, identify the primary value: a side effect (default axis, raw map
# spelling or log level) must not mask a missing parser write or consumer.
PRIMARY_OPTION_FIELD = {
    "--symmetry": "symmetryAxis",
    "--symmetry-mode": "symmetryMode",
    "--intent-map": "intentMap",
    "--quiet": "quiet",
}

# RemeshRunConfig flags cross the caller's context struct and need an explicit
# link from Options to the field that configureRemesher reads.
CORE_RUN_CONFIG = {
    "--target-quads": "config.targetQuads",
    "--density-from-vertex-color": "config.vertexDensityWeights",
    "--density-map": "config.vertexDensityWeights",
    "--material-boundaries": "config.materialBoundariesActive",
    "--skin-map": "config.skinning",
    "--transfer-skin": "config.transferSkinning",
    "--no-transfer-skin": "config.transferSkinning",
    "--json": "config.emitProgress",
    "--progress": "config.emitProgress",
    "--verbose": "config.reportEnabled",
    "--quiet": "config.reportEnabled",
    "--deviation": "config.measureDeviation",
}


def parse_flag_option_fields(paths):
    """Long flag -> Options fields its parser branch writes.

    Reads the split parser sources (comments blanked, literals kept).  A pushed
    flag is handled in its own comparison branch, so the slice up to the next
    "arg ==" is the branch body; the union covers a flag compared in more than one
    place.
    """
    fields_by_flag = {}
    for path in paths:
        text = strip_cpp(normalise(read_text(path)), keep_literals=True)
        matches = list(re.finditer(r'arg\s*==\s*"(--[a-z0-9-]+)"', text))
        for index, match in enumerate(matches):
            end = matches[index + 1].start() if index + 1 < len(matches) else len(text)
            # Match actual assignments and the parsed intent map insertion.
            # A condition, log message, or read of the previous value is not a write.
            branch = strip_cpp(text[match.end():end])
            fields_by_flag.setdefault(match.group(1), set()).update(
                re.findall(r"\boptions->([A-Za-z_][A-Za-z0-9_]*)\s*(?:\+?=(?!=)|\.insert\s*\()", branch))
    return fields_by_flag


def run_config_usage(paths):
    """RemeshRunConfig fields initialised by callers and Options fields they read."""
    config_fields = set()
    option_fields = set()
    for path in paths:
        if not os.path.isfile(path):
            continue
        text = strip_cpp(normalise(read_text(path)))
        option_fields.update(re.findall(r"\boptions\.([A-Za-z_][A-Za-z0-9_]*)\b", text))
        for match in re.finditer(r"\bRemeshRunConfig\s+[A-Za-z_][A-Za-z0-9_]*\s*\{", text):
            body = cpp_braced_body(text, match.end() - 1)
            config_fields.update(re.findall(r"\.\s*([A-Za-z_][A-Za-z0-9_]*)\s*=(?!=)", body))
    return config_fields, option_fields


def check_core_configure(rows, configure_path, caller_paths, parser_paths=None):
    """Every pushedToCore flag reaches configureRemesher() code, not just a comment.

    Direct flags: the Options field the parser branch writes for the flag must be
    read (not assigned) inside configureRemesher(), with comments and string
    literals blanked first so prose cannot satisfy the check.  RemeshRunConfig
    flags: the config field must be read in configureRemesher(), initialised by a
    RemeshRunConfig construction in a caller, and the flag's primary Options
    field must be referenced by the callers.
    """
    problems = []
    if not os.path.isfile(configure_path):
        return ["missing %s" % configure_path], 0
    configure_text = strip_cpp(normalise(read_text(configure_path)))
    try:
        body = cpp_function_body(configure_text, "configureRemesher")
    except ValueError as error:
        return [str(error)], 0
    options_read = member_reads(body, "options")
    # A helper in the same translation unit may be the one that reads the option
    # (usageIntentOf() owns --intent).  Include bodies of functions the configure
    # body calls, still on comment/literal-stripped text.
    for name in set(re.findall(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(", body)):
        for helper in re.finditer(r"\b%s\s*\([^;{}]*\)\s*\{" % re.escape(name), configure_text):
            options_read |= member_reads(cpp_braced_body(configure_text, helper.end() - 1), "options")
    config_read = member_reads(body, "config")
    parser_fields = parse_flag_option_fields(parser_paths or PARSER_SOURCES)
    caller_config_fields, caller_option_fields = run_config_usage(caller_paths)
    pushed = [row["long"] for row in rows if row.get("pushedToCore")]
    for flag in pushed:
        parsed = parser_fields.get(flag, set())
        primary = PRIMARY_OPTION_FIELD.get(flag)
        if primary:
            if primary not in parsed:
                problems.append("%s parser must write Options.%s" % (flag, primary))
                continue
            parsed = {primary}
        elif len(parsed) > 1:
            problems.append("%s writes multiple Options fields; name the primary field in PRIMARY_OPTION_FIELD"
                            % flag)
            continue
        token = CORE_RUN_CONFIG.get(flag)
        if token is not None:
            match = re.fullmatch(r"config\.([A-Za-z_][A-Za-z0-9_]*)", token)
            if not match:
                problems.append("%s maps to %r, expected config.<field>" % (flag, token))
                continue
            field = match.group(1)
            if field not in config_read:
                problems.append("%s maps to %s but configureRemesher() never reads it as code"
                                % (flag, token))
            if field not in caller_config_fields:
                problems.append("%s maps to %s but no caller's RemeshRunConfig initialises it"
                                % (flag, token))
            if not parsed:
                problems.append("%s maps to %s but its parser branch assigns no Options field"
                                % (flag, token))
            elif not (parsed & caller_option_fields):
                problems.append("%s parses Options field(s) %s, none referenced by the callers"
                                % (flag, ", ".join(sorted(parsed))))
            continue
        if not parsed:
            problems.append("%s is pushedToCore but its parser branch assigns no Options field"
                            % flag)
        elif not (parsed & options_read):
            problems.append("%s is parsed into Options field(s) %s, but configureRemesher() "
                            "reads none of them" % (flag, ", ".join(sorted(parsed))))
    stale = sorted(flag for flag in CORE_RUN_CONFIG if flag not in pushed)
    if stale:
        problems.append("CORE_RUN_CONFIG names flag(s) not marked pushedToCore: %s"
                        % ", ".join(stale))
    cli_dir = os.path.dirname(os.path.abspath(configure_path))
    scan_paths = {os.path.abspath(path) for path in caller_paths}
    if os.path.isdir(cli_dir):
        scan_paths.update(os.path.join(cli_dir, name) for name in os.listdir(cli_dir)
                          if name.endswith(".cpp") and name != os.path.basename(configure_path))
    for path in sorted(scan_paths):
        if not os.path.isfile(path):
            continue
        caller_text = strip_cpp(normalise(read_text(path)))
        if re.search(r"->\s*set(?:TargetTriangleCount|Scaling|GradientAdaptivity|UsageIntent)\s*\(", caller_text):
            problems.append("%s still sets AutoRemesher options directly instead of calling configureRemesher()"
                            % os.path.basename(path))
    return problems, len(pushed)


def contract_flag(row):
    """What --help prints in the flag column, without the layout indent.

    "--input" alone would lose the short spelling and the argument placeholder,
    and smoke_contract.py checks each of these strings against the committed help
    text, so the contract entry is exactly the column a reader sees.
    """
    return column(row).strip()


def build_contract_flags(rows, since_by_flag):
    """The flags array: the row plus what only the contract carries.

    "tier" is here so a consumer (the GUI, a batch runner) can filter on the same
    decision that decides --help instead of re-deriving it from a list of names,
    and "replacement" appears only where there is one.
    """
    flags = []
    for row in rows:
        entry = {
            "flag": contract_flag(row),
            "since": since_by_flag.get(row["long"]),
            "kind": row["kind"],
            "range": row["range"],
            "defaultValue": row["default"],
            "contractGroup": row["group"],
            "pushedToCore": row["pushedToCore"],
            "tier": row["tier"],
        }
        if row["replacement"]:
            entry["replacement"] = row["replacement"]
        flags.append(entry)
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

def validate(rows, sections, parser_flags, default_tier, tier_names):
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

    # ---- the tier fields of the rows ----------------------------------------
    if default_tier not in tier_names:
        problems.append("FlagSpec's default tier %r is not one of %s"
                        % (default_tier, tier_names))
    for row in rows:
        if row["tier"] not in tier_names:
            problems.append("%s has the tier %r, which tierName() does not name (%s)"
                            % (row["long"], row["tier"], ", ".join(tier_names)))
            continue
        if row["tier"] == "deprecated" and not row["replacement"]:
            problems.append("%s is Deprecated but names no replacement (tenth field): a "
                            "deprecation warning that cannot say what to write instead is "
                            "not actionable" % row["long"])
        if row["tier"] != "deprecated" and row["replacement"]:
            problems.append("%s is %s but carries the replacement %r; only a Deprecated row "
                            "has one" % (row["long"], row["tier"], row["replacement"]))
    core_rows = [row["long"] for row in rows if row["tier"] == "core"]
    if len(core_rows) > CORE_FLAG_BUDGET:
        problems.append("--help would list %d flag(s), over the %d-flag absolute budget "
                        "(half of the 81 flags the table had before M15); move one to "
                        "Tier::Advanced or raise CORE_FLAG_BUDGET: %s"
                        % (len(core_rows), CORE_FLAG_BUDGET, ", ".join(sorted(core_rows))))
    if not core_rows:
        problems.append("every flag is hidden from --help: the core tier cannot be empty")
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

def report_summary(rows, sections, version, default_tier, tier_names):
    todo = undocumented(rows)
    groups = {}
    tiers_seen = {}
    for row in rows:
        groups[row["group"]] = groups.get(row["group"], 0) + 1
        tiers_seen[row["tier"]] = tiers_seen.get(row["tier"], 0) + 1
    print("spec: %d flags in %d help sections (version %s)"
          % (len(rows), len(sections), version))
    print("  kinds: " + ", ".join("%s=%d" % (kind, sum(1 for row in rows if row["kind"] == kind))
                                  for kind in ("Bool", "Int", "Double", "String", "Enum", "Path", "Counter")))
    print("  groups: " + ", ".join("%s=%d" % item for item in sorted(groups.items())))
    print("  tiers: " + ", ".join("%s=%d" % (tier, tiers_seen.get(tier, 0)) for tier in tier_names)
          + " (a row without a tier field is %s)" % default_tier)
    print("  pushedToCore: %d of %d" % (sum(1 for row in rows if row["pushedToCore"]), len(rows)))
    print("  TODO help (accepted by parseArgs, never documented): %d %s"
          % (len(todo), ", ".join(row["long"] for row in todo)))


def compare_snapshot(problems, label, generated, path):
    """Compare one generated text with its committed snapshot, LF-normalised."""
    committed = normalise(read_text(path)) if os.path.isfile(path) else ""
    if not committed:
        problems.append("%s is missing (run --write)" % path)
        return
    if generated == committed:
        print("%s: generated == %s (%d line(s), %d byte(s))"
              % (label, os.path.basename(path), generated.count("\n"),
                 len(generated.encode("utf-8"))))
        return
    diff, added, removed = line_diff(committed, generated,
                                     "%s (committed)" % os.path.basename(path),
                                     "%s (generated)" % os.path.basename(path))
    problems.append("generated %s differs from %s (%d line(s) added, %d removed):\n%s"
                    % (label, path, added, removed, diff))


def check_help_shrink(problems, core_help, every_help, core_flags):
    """The M15 acceptance criterion, measured twice instead of asserted in prose.

    The absolute caps answer "is it at most half of what it was" (240 lines and 81
    flags before M15); the ratio answers "did the full surface grow instead", which
    a pure ratio would miss.  Both have to hold.
    """
    core_lines = core_help.count("\n")
    every_lines = every_help.count("\n")
    if every_lines <= 0:
        problems.append("--help-all is empty")
        return
    ratio = float(core_lines) / float(every_lines)
    verdict = "OK"
    if ratio > HELP_SHRINK_MIN or core_lines > HELP_LINE_BUDGET \
            or core_flags > CORE_FLAG_BUDGET:
        verdict = "OVER BUDGET"
    print("shrink: --help %d line(s) / %d flag(s) of --help-all %d line(s) (%.0f%% smaller; "
          "caps %d line(s), %d flag(s), ratio %.0f%%) -- %s"
          % (core_lines, core_flags, every_lines, (1.0 - ratio) * 100.0, HELP_LINE_BUDGET,
             CORE_FLAG_BUDGET, HELP_SHRINK_MIN * 100.0, verdict))
    if ratio > HELP_SHRINK_MIN:
        problems.append("--help is %d of --help-all's %d line(s) (%.0f%% smaller): M15 requires "
                        "at least %.0f%%; move flags to Tier::Advanced"
                        % (core_lines, every_lines, (1.0 - ratio) * 100.0,
                           HELP_SHRINK_MIN * 100.0))
    if core_lines > HELP_LINE_BUDGET:
        problems.append("--help prints %d line(s), over the %d-line absolute budget (half of "
                        "the 240 lines it printed before M15)"
                        % (core_lines, HELP_LINE_BUDGET))


def load_inputs(options):
    """Everything the two modes need, or a ValueError that names the bad input."""
    default_tier = parse_default_tier()
    rows, sections = parse_spec(options.spec, default_tier)
    parser_flags = parse_parser_flags(options.args or PARSER_SOURCES)
    return (rows, sections, parser_flags, default_tier,
            parse_tier_names(options.spec), read_version(options.version))


def cmd_check(options):
    try:
        rows, sections, parser_flags, default_tier, tier_names, version = load_inputs(options)
    except (OSError, ValueError) as error:
        return fail(str(error))

    problems = validate(rows, sections, parser_flags, default_tier, tier_names)
    report_summary(rows, sections, version, default_tier, tier_names)
    print("completeness: parseArgs=%d table=%d -> A %s B"
          % (len(parser_flags), len(rows), "==" if parser_flags == set(row["long"] for row in rows) else "!="))

    core_help = render_help(sections, version, "core")
    every_help = render_help(sections, version, "all")
    compare_snapshot(problems, "--help", core_help, options.help_doc)
    compare_snapshot(problems, "--help-all", every_help, options.help_all_doc)
    check_help_shrink(problems, core_help, every_help,
                      sum(1 for row in rows if row["tier"] == "core"))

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

    configure_problems, configured_count = check_core_configure(
        rows,
        os.path.join(ROOT, "src", "cli", "cli_configure.cpp"),
        [
            os.path.join(ROOT, "src", "cli", "main.cpp"),
            os.path.join(ROOT, "src", "cli", "cli_multi_mesh.cpp"),
            os.path.join(ROOT, "src", "cli", "cli_gltf_lod.cpp"),
            os.path.join(ROOT, "src", "cli", "cli_run_stages.cpp"),
        ],
        parser_paths=options.args,
    )
    if configure_problems:
        problems.extend(configure_problems)
    else:
        print("configure: %d pushed flag(s) consumed in cli_configure.cpp" % configured_count)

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
        print("usage-include: generated == %s (%d line(s), two literals)"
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
            # M15: a flag without a requirement round is metadata debt the contract
            # cannot answer ("which round promised this?"), so it fails instead of
            # being printed and forgotten.  The fix is one string per flag here.
            unknown_since = [row["long"] for row in rows if since_by_flag.get(row["long"]) is None]
            if unknown_since:
                problems.append("%d flag(s) have no \"since\" in %s: %s -- add the requirement "
                                "round that introduced each one"
                                % (len(unknown_since), options.contract_doc,
                                   ", ".join(unknown_since)))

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
        rows, sections, parser_flags, default_tier, tier_names, version = load_inputs(options)
    except (OSError, ValueError) as error:
        return fail(str(error))

    problems = validate(rows, sections, parser_flags, default_tier, tier_names)
    if problems:
        for problem in problems:
            print("DRIFT: %s" % problem)
        return 1

    core_help = render_help(sections, version, "core")
    every_help = render_help(sections, version, "all")
    since_by_flag, same_order = since_from_contract(options.contract_doc)
    if not os.path.isfile(options.contract_doc):
        return fail("contract %s is missing; --write only updates the flags array "
                    "of an existing contract" % options.contract_doc)

    missing_since = [row["long"] for row in rows if since_by_flag.get(row["long"]) is None]
    if missing_since:
        # Writing here would bake the nulls into the committed contract and make the
        # next --check fail for a reason the writer caused.  Say what to add instead.
        return fail("no \"since\" recorded for %d flag(s) in %s: %s -- add the requirement "
                    "round to the contract's flags by hand, then --write"
                    % (len(missing_since), options.contract_doc, ", ".join(missing_since)))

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
    help_text = core_help if newline == "\n" else core_help.replace("\n", "\r\n")
    all_text = every_help if newline == "\n" else every_help.replace("\n", "\r\n")
    committed_all_raw = (read_text(options.help_all_doc)
                         if os.path.isfile(options.help_all_doc) else "")
    committed_contract_raw = read_text(options.contract_doc)

    for path, before, after in ((options.help_doc, committed_help_raw, help_text),
                                (options.help_all_doc, committed_all_raw, all_text),
                                (options.contract_doc, committed_contract_raw, contract_text)):
        if before == after and os.path.isfile(path):
            continue
        saved = backup(path, stamp)
        if saved:
            backups.append((saved, sha256(normalise(before))))
        with open(path, "w", encoding="utf-8", newline="") as handle:
            handle.write(after)

    report_summary(rows, sections, version, default_tier, tier_names)
    print("completeness: parseArgs=%d table=%d -> A %s B"
          % (len(parser_flags), len(rows), "==" if parser_flags == set(row["long"] for row in rows) else "!="))
    added = [row["long"] for row in rows if row["long"] not in set(same_order)]
    print("help: wrote %s (%d lines, newline=%s)"
          % (options.help_doc, core_help.count("\n"), "CRLF" if newline == "\r\n" else "LF"))
    print("help-all: wrote %s (%d lines, newline=%s)"
          % (options.help_all_doc, every_help.count("\n"), "CRLF" if newline == "\r\n" else "LF"))
    check_help_shrink([], core_help, every_help,
                      sum(1 for row in rows if row["tier"] == "core"))
    print("contract: wrote %s (flags %d -> %d, tier on every entry)"
          % (options.contract_doc, len(old_flags), len(expected_flags)))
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
    parser.add_argument("--args", default=None, nargs="+",
                        help="the parser source(s) measured against (default: every file in PARSER_SOURCES)")
    parser.add_argument("--help-doc", default=HELP_DOC, help="the committed --help snapshot")
    parser.add_argument("--help-all-doc", default=HELP_ALL_DOC,
                        help="the committed --help-all snapshot")
    parser.add_argument("--contract-doc", default=CONTRACT_DOC, help="the committed contract")
    parser.add_argument("--report-source",
                        default=os.path.join(ROOT, "src", "cli", "cli_report.cpp"),
                        help="the file that emits effective_params")
    parser.add_argument("--version", default=None, help="override AR_VERSION (default: cli_internal.h)")
    parser.add_argument("--print-help", action="store_true", help="print the generated --help and exit")
    parser.add_argument("--print-help-all", action="store_true",
                        help="print the generated --help-all and exit")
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
    if options.print_help or options.print_help_all:
        default_tier = parse_default_tier()
        rows, sections = parse_spec(options.spec, default_tier)
        mode = "all" if options.print_help_all else "core"
        sys.stdout.write(render_help(sections, read_version(options.version), mode))
        return 0
    if options.write:
        return cmd_write(options)
    return cmd_check(options)


if __name__ == "__main__":
    sys.exit(main())
