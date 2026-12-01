#!/usr/bin/env python3
"""Documentation consistency gate (FR-10, the one FR with no gate at all).

Three checks, each one a claim the repository makes about itself:

  A  Every repository-relative path README.md names must exist.  A path that a
     paragraph calls deleted is reported but not required (the Qt GUI section is
     a migration note, README.md:180-189); a path that only exists after a build
     is reported as a build output and not required either, so the check is
     meaningful on a clean clone.
  B  docs/cli-help.txt must still be what the binary prints for --help, and
     docs/cli-help-all.txt what it prints for --help-all: the committed snapshots
     are the API (same normalisation as smoke_contract.py: it compares
     newline-normalised text, so a help edit is a reviewable diff).  The -all path
     is derived from the --help one.  No binary -> SKIP with a reason, never a pass.
  C  A row of a plan document that says 已实现 / 已落地 / 已完成 must be
     locatable: the identifiers it names in `code` spans or as CamelCase/snake_case
     words have to appear in the code tree, and a path it names has to exist.
     Rows that name nothing checkable are counted and skipped.

Usage
    python tools/check_docs.py [--root DIR] [--bin PATH] [--json PATH] [--verbose]

Exit codes: 0 every required claim holds (skips are printed), 1 at least one claim
is broken, 2 usage or IO error.
"""

import argparse
import json
import os
import re
import subprocess
import sys

# Some plan documents this check names have Chinese filenames.  A Windows runner
# defaults stdout to the ANSI code page, so printing such a name raised
# UnicodeEncodeError instead of reporting a skip - the gate crashed rather than
# failing.  Reconfigure once; undecodable characters become replacement marks.
for _stream in (sys.stdout, sys.stderr):
    if hasattr(_stream, "reconfigure"):
        _stream.reconfigure(encoding="utf-8", errors="replace")

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFAULT_BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")
HELP_SNAPSHOT = os.path.join("docs", "cli-help.txt")

# The four plan documents named by P0-REFACTOR-PLAN.md step 4.3.  A missing file is
# SKIP (three of them are hidden by the trailing "docs" rule in .gitignore, so a CI
# checkout has one).
PLAN_DOCS = [
    "docs/能力改进计划_R1-R12_v1.md",
    "docs/算法改进计划_20261125_v1.md",
    "docs/演进计划_多核与工作流增强_20261126_v1.md",
    "docs/技术方案_运动与语义引导拓扑_20261126_v1.md",
]

STATUS_WORDS = ("已实现", "已落地", "已完成")
DRAFT_WORD = re.compile(r"设计草案|草案|Draft|draft|提案")
DELETED_WORDS = ("deleted", "removed", "no longer", "已删除", "不再")

LINK = re.compile(r"!?\[[^\]]*\]\(([^)\s]+)\)")
CODE = re.compile(r"`([^`\n]+)`")
FENCE = re.compile(r"^\s*(```+|~~~+)")
URL = re.compile(r"^[a-zA-Z][a-zA-Z0-9+.-]*://")
WILDCARD = re.compile(r"[\s*<>{}|,\u2026]")
SNAKE_OR_CAMEL = re.compile(r"\b[A-Za-z_][A-Za-z0-9_]{5,}\b")

TOP_LEVEL = ("src", "include", "tools", "gui", "bench", "ci", "cmake", "docs",
             "scripts", "thirdparty", "presets", "resources", "dist", "build",
             "audit", "shaders", ".github", ".agents")
BUILD_OUTPUTS = ("build", "obj", "out", "dist", "gui/dist")
CODE_DIRS = ("src", "include", "tools", "gui", "bench", "cmake", "scripts")
TEXT_SUFFIX = (".cpp", ".h", ".hpp", ".c", ".cc", ".go", ".py", ".cmake", ".mod",
               ".sum", ".json", ".txt", ".md", ".yml", ".yaml", ".sh", ".bat", "")


class Report(object):
    def __init__(self, verbose):
        self.verbose = verbose
        self.failures = []
        self.skips = []
        self.counts = {}

    def begin(self):
        self.section = {}

    def line(self, status, text):
        self.counts[status] = self.counts.get(status, 0) + 1
        self.section[status] = self.section.get(status, 0) + 1
        if status in ("FAIL", "SKIP") or self.verbose:
            print("  %-8s %s" % (status, text))

    def end(self, label):
        parts = ["%d %s" % (count, status) for status, count in sorted(self.section.items())]
        print("  -- %s: %s" % (label, ", ".join(parts) if parts else "nothing to check"))

    def fail(self, text):
        self.failures.append(text)
        self.line("FAIL", text)

    def skip(self, text):
        self.skips.append(text)
        self.line("SKIP", text)


def normalise_newlines(text):
    return text.replace("\r\n", "\n").replace("\r", "\n")


def read_text(path):
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        return handle.read()


# ---------------------------------------------------------------------- check A


def path_claims(text):
    """(line number, token, kind) for every repository-relative path README.md names.

    A markdown link target is a path claim by construction; a code span only when it
    looks like one (it has a separator and starts at a known top-level directory).
    """
    claims = []
    in_fence = False
    for number, line in enumerate(text.splitlines(), start=1):
        if FENCE.match(line):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        for target in LINK.findall(line):
            if URL.match(target) or target.startswith("#"):
                continue
            claims.append((number, target.split("#", 1)[0], "link"))
        for token in CODE.findall(line):
            candidate = token.strip()
            if "/" not in candidate and "\\" not in candidate:
                continue
            if WILDCARD.search(candidate) or candidate.startswith("-"):
                continue
            claims.append((number, candidate, "code"))
    return claims


def normalise(path):
    return path.replace("\\", "/").strip().rstrip("/")


def is_path_claim(normalised, kind):
    if not normalised or normalised.startswith("/"):
        return False
    if kind == "link":
        return True
    return normalised.split("/", 1)[0] in TOP_LEVEL


def looks_like_build_output(normalised):
    if normalised.lower().endswith((".exe", ".dll", ".lib", ".obj", ".pdb", ".appimage")):
        return True
    for prefix in BUILD_OUTPUTS:
        if normalised == prefix or normalised.startswith(prefix + "/"):
            return True
    return False


def paragraphs(text):
    """Blank-line separated blocks, each carrying the line numbers it spans."""
    blocks = []
    current = []
    start = 0
    for number, line in enumerate(text.splitlines(), start=1):
        if not line.strip():
            if current:
                blocks.append({"start": start, "end": number - 1, "lines": current})
                current = []
            continue
        if not current:
            start = number
        current.append(line)
    if current:
        blocks.append({"start": start, "end": start + len(current) - 1, "lines": current})
    return blocks


def block_of(blocks, number):
    for index, block in enumerate(blocks):
        if block["start"] <= number <= block["end"]:
            return index
    return -1


def check_readme(root, report):
    path = os.path.join(root, "README.md")
    print("check_docs: A. README.md path claims")
    report.begin()
    if not os.path.isfile(path):
        report.fail("README.md is missing")
        return
    text = read_text(path)
    blocks = paragraphs(text)
    seen = set()
    for number, token, kind in path_claims(text):
        normalised = normalise(token)
        if not is_path_claim(normalised, kind) or (number, normalised) in seen:
            continue
        seen.add((number, normalised))
        absolute = os.path.join(root, normalised)
        if os.path.exists(absolute):
            report.line("ok", "%s (README.md:%d)" % (normalised, number))
            continue
        index = block_of(blocks, number)
        block_text = "\n".join(blocks[index]["lines"]) if index >= 0 else ""
        if any(word in block_text.lower() for word in DELETED_WORDS):
            report.line("deleted", "%s (README.md:%d; the paragraph says it is gone)"
                        % (normalised, number))
            continue
        if looks_like_build_output(normalised):
            report.line("build", "%s (README.md:%d; produced by the build, not tracked)"
                        % (normalised, number))
            continue
        report.fail("%s does not exist (README.md:%d)" % (normalised, number))
    report.end("A")


# ---------------------------------------------------------------------- check B


def display_path(path):
    return path.replace(os.sep, "/") if os.sep != "/" else path


def check_help(root, binary, snapshot_relative, report):
    print("check_docs: B. %s and its -all sibling" % display_path(snapshot_relative))
    report.begin()
    try:
        # Both help surfaces: since M15 --help prints the core tier and --help-all the
        # full one, so checking only the short snapshot leaves every advanced and
        # deprecated row unverified.  The second path is derived ("cli-help.txt" ->
        # "cli-help-all.txt") so the caller and the gate manifest keep one argument.
        stem, suffix = os.path.splitext(snapshot_relative)
        for path, flag in ((snapshot_relative, "--help"),
                           (stem + "-all" + suffix, "--help-all")):
            _check_help_body(root, binary, path, flag, report)
    finally:
        report.end("B")


def _check_help_body(root, binary, snapshot_relative, flag, report):
    snapshot = snapshot_relative if os.path.isabs(snapshot_relative) \
        else os.path.join(root, snapshot_relative)
    if not os.path.isfile(snapshot):
        report.fail("%s is missing" % snapshot_relative)
        return
    resolved = binary if os.path.isabs(binary) else os.path.join(root, binary)
    if not os.path.isfile(resolved):
        report.skip("%s not compared: %s is missing (build it, or pass --bin)" % (flag, binary))
        return
    try:
        finished = subprocess.run([resolved, flag], capture_output=True, text=True)
    except OSError as error:
        report.fail("cannot run %s %s: %s" % (binary, flag, error))
        return
    if finished.returncode != 0:
        report.fail("%s exited %d" % (flag, finished.returncode))
        return
    current = normalise_newlines(finished.stdout)
    committed = normalise_newlines(read_text(snapshot))
    if current == committed:
        report.line("ok", "%s == %s (%d B)"
                    % (flag, display_path(snapshot_relative), len(committed.encode("utf-8"))))
        return
    import difflib
    diff = "".join(list(difflib.unified_diff(
        committed.splitlines(True), current.splitlines(True),
        fromfile=display_path(snapshot_relative), tofile="%s (this binary)" % flag, n=1))[:40])
    report.fail("%s differs from %s:\n%s" % (flag, display_path(snapshot_relative), diff.rstrip()))





# ---------------------------------------------------------------------- check C


def build_code_index(root):
    """Every path and text body under the code directories, plus the help snapshot."""
    blobs = []
    paths = []
    for directory in CODE_DIRS:
        base = os.path.join(root, directory)
        if not os.path.isdir(base):
            continue
        for current, _, names in os.walk(base):
            relative_dir = os.path.relpath(current, root).replace(os.sep, "/")
            for name in names:
                if not name.lower().endswith(TEXT_SUFFIX):
                    continue
                relative = relative_dir + "/" + name
                paths.append(relative)
                try:
                    if os.path.getsize(os.path.join(current, name)) > 4 * 1024 * 1024:
                        continue
                    blobs.append(read_text(os.path.join(current, name)))
                except OSError:
                    continue
    for extra in (HELP_SNAPSHOT, "docs/cli-contract.json"):
        candidate = os.path.join(root, extra)
        if os.path.isfile(candidate):
            blobs.append(read_text(candidate))
            paths.append(extra)
    return "\n".join(paths) + "\n" + "\n".join(blobs), set(paths)


CAMEL = re.compile(r"[a-z][A-Z]")


def claim_tokens(line):
    """Identifiers a status row claims: code spans plus code-shaped bare words.

    A bare English word ("boundary", "aspect", "written") is prose, not a claim:
    it is kept only when it is snake_case or camelCase, i.e. shaped like a symbol.
    """
    tokens = []
    for span in CODE.findall(line):
        span = span.strip()
        if span:
            tokens.append(span)
    for word in SNAKE_OR_CAMEL.findall(CODE.sub(" ", line)):
        if word.upper() == word:              # R1, UV, CLI: not a symbol claim
            continue
        if "_" not in word and not CAMEL.search(word):
            continue
        tokens.append(word)
    return tokens


def is_symbol_claim(token):
    if WILDCARD.search(token):
        return False
    if token.startswith("-") or "::" in token or " " in token:
        return False
    return True


def check_plan_docs(root, index, report):
    print("check_docs: C. plan documents: implemented claims are locatable")
    report.begin()
    index_text, index_paths = index
    status_rows = 0
    checked_rows = 0
    checked_claims = 0
    for relative in PLAN_DOCS:
        absolute = os.path.join(root, relative)
        if not os.path.isfile(absolute):
            report.skip("%s is not in this checkout" % relative)
            continue
        lines = read_text(absolute).splitlines()
        header = "\n".join(lines[:20])
        if DRAFT_WORD.search(header):
            # A document that says it is a draft cannot claim anything shipped:
            # its "已落地" rows describe the API it proposes, not the API in the tree.
            report.skip("%s declares itself a draft (%s): no implemented claim to locate"
                        % (relative, DRAFT_WORD.search(header).group(0)))
            continue
        for number, line in enumerate(lines, start=1):
            if not any(word in line for word in STATUS_WORDS):
                continue
            status_rows += 1
            tokens = [token for token in claim_tokens(line) if is_symbol_claim(token)]
            if not tokens:
                continue
            checked_rows += 1
            for token in tokens:
                normalised = normalise(token)
                is_path = "/" in normalised and bool(os.path.splitext(normalised)[1])
                checked_claims += 1
                if is_path:
                    if os.path.exists(os.path.join(root, normalised.lstrip("./"))):
                        report.line("ok", "%s exists (%s:%d)" % (normalised, relative, number))
                    else:
                        report.fail("%s:%d names %s, which is not in the tree"
                                    % (relative, number, normalised))
                    continue
                if token in index_text or normalised in index_paths:
                    report.line("ok", "%s is in the code tree (%s:%d)" % (token, relative, number))
                else:
                    report.fail("%s:%d says %s is implemented, but it is not in the code tree"
                                % (relative, number, token))
    print("  %d of %d status row(s) carry a checkable claim; %d claim(s) checked"
          % (checked_rows, status_rows, checked_claims))
    if checked_rows < status_rows:
        print("  (the rest are prose: they name no symbol, file or flag, so there is "
              "nothing to locate -- see audit/findings-gov.md:210)")
    report.end("C")


# ------------------------------------------------------------------------- main


def main():
    parser = argparse.ArgumentParser(description="Documentation consistency gate (FR-10).")
    parser.add_argument("--root", default=ROOT,
                        help="repository root (default %s)" % ROOT)
    parser.add_argument("--bin", default=DEFAULT_BIN,
                        help="binary whose --help is compared (default %s)" % DEFAULT_BIN)
    parser.add_argument("--help-snapshot", default=HELP_SNAPSHOT, metavar="PATH",
                        help="committed --help snapshot (default %s)" % HELP_SNAPSHOT)
    parser.add_argument("--json", metavar="PATH", help="write the result as JSON")
    parser.add_argument("--verbose", action="store_true",
                        help="print every claim, not only failures and skips")
    options = parser.parse_args()

    root = os.path.abspath(options.root)
    if not os.path.isdir(root):
        print("check_docs: not a directory: %s" % root, file=sys.stderr)
        return 2

    report = Report(options.verbose)
    check_readme(root, report)
    check_help(root, options.bin, options.help_snapshot, report)
    check_plan_docs(root, build_code_index(root), report)

    print("")
    print("check_docs: %d failure(s), %d skip(s) -- %s"
          % (len(report.failures), len(report.skips),
             "FAIL" if report.failures else "PASS"))
    if options.json:
        directory = os.path.dirname(os.path.abspath(options.json))
        if directory and not os.path.isdir(directory):
            os.makedirs(directory)
        with open(options.json, "w", encoding="utf-8", newline="\n") as handle:
            json.dump({"failures": report.failures, "skips": report.skips,
                       "counts": report.counts, "root": root}, handle,
                      indent=2, sort_keys=True)
            handle.write("\n")
    return 1 if report.failures else 0


if __name__ == "__main__":
    sys.exit(main())
