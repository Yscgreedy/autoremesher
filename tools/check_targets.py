#!/usr/bin/env python3
"""R10 on its own: every .cpp under src/ must be in a CMake source list.

Why this is separate from check_boundaries.py: R10 is about the build graph,
not about the layering, and it is the rule that catches the failure mode
"the file is in the tree, the tests pass, but the compiler never saw it".
A translation unit that no target lists is invisible to every other check:
it cannot fail to compile, its symbols are never linked, and a refactor that
deletes its last caller still looks green.

Sources are read from CMakeLists.txt (add_executable / add_library /
target_sources) and from cmake/*.cmake (set(...) blocks, e.g. the generated
cmake/core_sources.cmake).  Variables are not expanded -- the literal list has
to exist in one of those files, which is exactly what
"tools/gen_sources.py --check" produces.

Usage
    python tools/check_targets.py .            # same as --check
    python tools/check_targets.py . --check    # explicit; exit 1 on a ghost
    python tools/check_targets.py . --list     # print what is registered

Exit codes: 0 clean, 1 a ghost or a missing source, 2 no src/ tree under root.
"""

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from check_boundaries import check_targets, parse_target_sources, resolve_root  # noqa: E402


def main(argv=None):
    parser = argparse.ArgumentParser(description="Check that every src/ .cpp is in a CMake source list.")
    parser.add_argument("root", nargs="?", default=".", help="repo root (or any path inside it)")
    parser.add_argument("--check", action="store_true", help="exit 1 when a source is unregistered (default)")
    parser.add_argument("--list", action="store_true", help="print every registered source and exit")
    args = parser.parse_args(argv)

    root = resolve_root(args.root)
    if not os.path.isdir(os.path.join(root, "src")):
        print("no src/ directory under %s" % root, file=sys.stderr)
        return 2

    registered = parse_target_sources(root)
    if args.list:
        for name in sorted(registered):
            print("%-60s %s" % (name, registered[name]))
        return 0

    violations, stats = check_targets(root)
    print("registered %d source entries, %d .cpp on disk"
          % (stats["registered"], stats["actual"]))
    if stats["ghosts"]:
        print("ghost sources (in the tree, in no target):")
        for name in stats["ghosts"]:
            print("  " + name)
    if stats["missing"]:
        print("listed but missing on disk:")
        for name in stats["missing"]:
            print("  " + name)
    for violation in violations:
        if not any(name in violation for name in stats["ghosts"] + stats["missing"]):
            print("  " + violation)
    print("%d violation(s)" % len(violations))
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())
