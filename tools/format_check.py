#!/usr/bin/env python3
"""Report C++ files that are not clang-formatted; never rewrite them.

The C++ gate covers every repository-owned .cpp and .h file: src/, bench/, and
tools/ (including tools/tests/, tools/d4b_probe/, and tools/link_consumer/).
thirdparty/, build trees, and generator outputs are excluded.  ci/lint.sh is an
in-place convenience, not the gate; this tool checks with the repository
.clang-format, dry run, and --Werror, matching the pinned clang-format==18.1.8
CI job in development.yml.

    python tools/format_check.py                    # changed C++ files since the base
    python tools/format_check.py --base 8a1dccb     # ... since a specific ref
    python tools/format_check.py --all              # every covered C++ source file

The base is origin/$GITHUB_BASE_REF on a pull request, HEAD~1 otherwise, which is
what development.yml does; pass --base to override.  Exit codes: 0 clean, 1 at
least one file is not formatted, 2 the check could not run (no clang-format, or a
base ref that does not resolve).
"""

import argparse
import os
import subprocess
import sys
import sysconfig

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXCLUDED_DIRS = (".git", "thirdparty", "build")
EXCLUDED_FILES = ("src/cli/cli_usage_generated.h",)
CPP_EXTENSIONS = (".cpp", ".h")


def is_covered(path):
    normalized = path.replace(os.sep, "/")
    if normalized in EXCLUDED_FILES or not normalized.endswith(CPP_EXTENSIONS):
        return False
    parts = normalized.split("/")
    return not any(part in EXCLUDED_DIRS for part in parts[:-1])


def find_clang_format(explicit):
    candidates = []
    if explicit:
        candidates.append(explicit)
    candidates.append("clang-format")
    scripts = sysconfig.get_path("scripts")
    if scripts:
        candidates.append(os.path.join(scripts, "clang-format"))
        candidates.append(os.path.join(scripts, "clang-format.exe"))
    for candidate in candidates:
        try:
            probe = subprocess.run([candidate, "--version"], capture_output=True, text=True)
        except OSError:
            continue
        if probe.returncode == 0:
            return candidate, probe.stdout.strip()
    return None, None


def default_base():
    branch = os.environ.get("GITHUB_BASE_REF")
    if branch:
        return "origin/" + branch
    return "HEAD~1"


def changed_files(base):
    command = ["git", "-C", ROOT, "diff", "--name-only", "--diff-filter=AM", "-M",
               base + "...HEAD", "--", "."]
    finished = subprocess.run(command, capture_output=True, text=True)
    if finished.returncode != 0:
        return None, finished.stderr.strip()
    return [path for path in finished.stdout.splitlines() if is_covered(path)], None


def all_files():
    found = []
    for directory, dirnames, names in os.walk(ROOT):
        dirnames[:] = sorted(name for name in dirnames if name not in EXCLUDED_DIRS)
        for name in names:
            path = os.path.relpath(os.path.join(directory, name), ROOT).replace(os.sep, "/")
            if is_covered(path):
                found.append(path)
    return sorted(found)


def main():
    parser = argparse.ArgumentParser(description="Check clang-format compliance without rewriting.")
    parser.add_argument("--base", default=None, help="git ref to diff against (default: %s)" % default_base())
    parser.add_argument("--all", action="store_true", help="check every covered C++ source file instead of the changed set")
    parser.add_argument("--clang-format", default=None, help="path to clang-format")
    options = parser.parse_args()

    binary, version = find_clang_format(options.clang_format)
    if binary is None:
        print("format_check: no clang-format found (pip install \"clang-format==18.1.8\", or pass --clang-format)",
              file=sys.stderr)
        return 2

    if options.all:
        files, reason = all_files(), None
    else:
        base = options.base or default_base()
        files, reason = changed_files(base)
        if files is None:
            print("format_check: cannot diff against %s: %s" % (base, reason), file=sys.stderr)
            print("format_check: pass --base REF, or --all", file=sys.stderr)
            return 2

    if not files:
        print("format_check: no changed C++ files; nothing to check (%s)" % (version or binary))
        return 0

    finished = subprocess.run([binary, "-style=file", "--dry-run", "--Werror"] + files,
                              cwd=ROOT, capture_output=True, text=True)
    if finished.returncode == 0:
        print("format_check: %d file(s) clean (%s)" % (len(files), version or binary))
        return 0
    report = (finished.stderr or finished.stdout).strip()
    print("format_check: %d file(s) checked, not all formatted:" % len(files))
    for line in report.splitlines():
        print("  " + line)
    return 1


if __name__ == "__main__":
    sys.exit(main())
