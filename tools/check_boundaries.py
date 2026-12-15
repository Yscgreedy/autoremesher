#!/usr/bin/env python3
"""Enforce the core module layering and the structural budgets around it.

Layout being enforced (each layer may include itself and every layer below it):

    base < contract < geom < numeric < field < cover < param < extract < pipeline

Rules, all machine-checked here:

  R1  no Qt header, anywhere under src/core or src/cli
  R2  no upward include: <AutoRemesher/X> is resolved through the forwarding
      headers to its module, and that module's rank must not exceed the
      includer's; <core/module/file.h> is checked directly.
      src/cli is a *program*, not a layer: it sits above every module on
      purpose (includer_rank() returns len(MODULES)), so a CLI file may include
      any core module and R2 never fires for it.  That is the design, not an
      oversight -- see "Why the CLI is exempt from R2" below.
  R3  no relative includes; only standard headers, the allowed third party
      headers and the two project forms above.  src/cli is one program built
      from several translation units, so a CLI unit may include a header that
      sits next to it ("cli_internal.h"); is_cli_sibling_include() only matches
      a bare *.h that exists in src/cli, so it cannot reach into a module.
  R4  library-side output ratchet: the number of std::cout / std::cerr /
      printf / fprintf / fputs statements per module may not grow past the
      recorded baseline (tools/boundary_baseline.json)
  R5  the core and the CLI must not reach into a user interface directory
      (gui/, legacy/, ui-go/)
  R6  every directory directly under src/core must be a known module
  R7  geom/PositionKey must not use a 32-bit long for its quantised key
  R8  file size budget, scanning src/core/<module> **and src/cli**: a file may
      not exceed SIZE_WARN lines unless listed in the baseline as an exemption,
      and an exempt file may not grow past the size recorded for it
  R9  include/AutoRemesher/* (the public forwarding layer): each alias contains
      exactly one #include, its target exists, is a real src/core/<module>/
      header (never another alias), and is spelled in the relative form
      "../../src/..." -- the angle form <core/...> survives only as a legacy
      spelling and is a violation unless --alias-form=any is passed
  R9a a file name that exists in two modules is an error: forwarder and include
      resolution is by basename, so it would silently pick one of them
  R10 every .cpp under src/ appears in a CMake source list (CMakeLists.txt
      add_executable/add_library/target_sources plus cmake/*.cmake set()
      blocks); a listed file that no longer exists is also a violation.
      tools/check_targets.py runs R10 alone and exits with its own code.

R4 and R8 are ratchets, not bans: the current tree already violates the ideal
("no output from the library", "keep files small") and fixing that is separate
work.  A ratchet makes the debt visible and stops it from growing, and raising
a number is an explicit, reviewable diff of the baseline file.

Why the CLI is exempt from R2
-----------------------------
R2 answers "does a lower layer reach up?".  src/cli is not a layer: it is the
only executable, it is allowed to see every module, and it is the reason the
modules are usable at all.  includer_rank() therefore returns len(MODULES) for
anything outside src/core, and the comparison "LAYER[owner] > len(MODULES)" is false for
every module.  The CLI is still constrained by R3 (no relative include that
escapes src/cli), R5 (no UI directory) and R8 (size), and the reverse direction
(module -> CLI) is caught, because a src/core file that includes a src/cli
header resolves to owner None unless the CLI header is a known module file.
Do not "fix" R2 by giving src/cli a rank: a CLI file including <AutoRemesher/
Pipeline> is correct today and would become a false positive.

Exit codes: 0 clean, 1 violations, 2 the tree does not look like a core tree.
"""

import argparse
import json
import os
import posixpath
import re
import sys

MODULES = ["base", "contract", "geom", "numeric", "field", "cover", "param", "extract", "pipeline"]
LAYER = {name: index for index, name in enumerate(MODULES)}

INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
INCLUDE_RAW = re.compile(r'^\s*#\s*include\s*(<[^>]+>|"[^"]+")')
OUTPUT_CALL = re.compile(r'\b(std::cout|std::cerr|printf|fprintf|fputs)\b')
BARE_LONG = re.compile(r'(?<![\w])long(?![\w])')
CMAKE_BLOCK = re.compile(r'\b(add_executable|add_library|target_sources|set)\s*\(', re.IGNORECASE)
CMAKE_SOURCE = re.compile(r'"?([\w${}/.+-]*src/[\w./+-]+\.(?:cpp|cc|cxx))"?')

ALLOWED_THIRD_PARTY = (
    "Eigen/",
    "tbb/",
    "oneapi/tbb/",
    "meshoptimizer.h",
    "isotropicremesher.h",
    "isotropichalfedgemesh.h",
    "axisalignedboundingboxtree.h",
    "axisalignedboundingbox.h",
    # Optional Intel oneMKL PARDISO backend (AR_WITH_MKL).  The include sits
    # behind AUTO_REMESHER_USE_MKL, but R3 reads the source text rather than the
    # preprocessor, so the SDK header is named here as a vendor header.
    "mkl.h",
)

# Platform headers the core may use on purpose (process CPU time, peak memory and
# friends).  R3 is about third-party and UI leakage, not about the OS API of the
# platform the library is being built for.  sys/resource.h carries a slash, so
# is_standard_header() cannot classify it on its own.
ALLOWED_PLATFORM = ("windows.h", "psapi.h", "sys/resource.h", "mach/mach.h", "unistd.h")

# Image codecs are a CLI concern: the core takes raw RGBA buffers, so stb may
# only be included from src/cli.  Keeping it out of ALLOWED_THIRD_PARTY is what
# makes that a rule instead of a comment.
ALLOWED_CLI_THIRD_PARTY = ("stb_image.h", "stb_image_write.h", "mimalloc-new-delete.h", "mimalloc.h")

UI_DIRECTORIES = ("gui/", "legacy/", "ui-go/", "src/gui/")
SCANNED_ROOTS = ("src/core", "src/cli")
FORWARDER_DIR = os.path.join("include", "AutoRemesher")
SIZE_DIRS = tuple(os.path.join("src", "core", module) for module in MODULES) + (os.path.join("src", "cli"),)
DEFAULT_BASELINE = os.path.join("tools", "boundary_baseline.json")
ALIAS_FORM_RELATIVE = "../../src/"
SIZE_WARN = 1500
POSITIONKEY = os.path.join("src", "core", "base", "positionkey.h")


def is_standard_header(header):
    """Standard headers are angle-bracket names without a slash or a dot."""
    if "/" in header or "." in header:
        return False
    return not (header.startswith("Q") or header.startswith("Qt")
                or header.lower().startswith("windows"))


def strip_comments(text):
    """Drop // and /* */ comments so token rules do not fire on prose."""
    out = []
    index = 0
    length = len(text)
    while index < length:
        if text.startswith("//", index):
            newline = text.find("\n", index)
            if newline < 0:
                break
            out.append("\n")
            index = newline + 1
        elif text.startswith("/*", index):
            end = text.find("*/", index + 2)
            if end < 0:
                break
            out.append("\n" * text.count("\n", index, end))
            index = end + 2
        else:
            out.append(text[index])
            index += 1
    return "".join(out)


def module_files(root):
    """Map every file name under src/core/<module> to its module."""
    mapping = {}
    duplicates = {}
    for module in MODULES:
        directory = os.path.join(root, "src", "core", module)
        if not os.path.isdir(directory):
            continue
        for name in os.listdir(directory):
            if name.endswith((".h", ".cpp")):
                if name in mapping:
                    duplicates.setdefault(name, [mapping[name]]).append(module)
                mapping.setdefault(name, module)
    return mapping, duplicates


def forwarder_targets(root):
    """Map a forwarder name (include/AutoRemesher/X) to the header it names."""
    targets = {}
    include_dir = os.path.join(root, FORWARDER_DIR)
    if not os.path.isdir(include_dir):
        return targets
    for name in os.listdir(include_dir):
        with open(os.path.join(include_dir, name), "r", encoding="utf-8", errors="replace") as handle:
            for line in handle:
                match = INCLUDE.match(line)
                if match:
                    targets[name] = os.path.basename(match.group(1))
                    break
    return targets


def resolve_forwarder(name, targets, files, seen=None):
    """Follow a chain of forwarding headers to the module that owns the target."""
    seen = seen or set()
    if name in seen:
        return None
    seen.add(name)
    target = targets.get(name)
    if target is None:
        return None
    if target in files:
        return files[target]
    return resolve_forwarder(target, targets, files, seen)


def includer_rank(location):
    """Rank of the layer a file belongs to; files outside src/core sit on top.

    src/cli deliberately returns len(MODULES): it is a program above every
    module, so R2 can never fire for it (see the module docstring).
    """
    parts = location.split("/")
    if len(parts) > 2 and parts[0] == "src" and parts[1] == "core" and parts[2] in LAYER:
        return LAYER[parts[2]]
    return len(MODULES)


def is_cli_sibling_include(location, header, root):
    """A CLI translation unit may include a header sitting next to it.

    The CLI is a single program split over several files (argument parsing, mesh
    IO, the report), and its private header is not part of the core's forwarding
    scheme.  The allowance is narrow on purpose: it only matches a bare *.h that
    actually exists in src/cli, and the includer has to be a src/cli file, so it
    cannot be used to reach into a module from above.
    """
    if not location.startswith("src/cli/"):
        return False
    if "/" in header or header.startswith(".") or not header.endswith((".h", ".hpp")):
        return False
    return os.path.isfile(os.path.join(root, "src", "cli", header))


def iter_sources(root):
    for scanned in SCANNED_ROOTS:
        directory = os.path.join(root, scanned)
        if not os.path.isdir(directory):
            continue
        for base, _dirs, names in os.walk(directory):
            for name in sorted(names):
                if name.endswith((".h", ".cpp")):
                    yield os.path.join(base, name)


def relative(path, root):
    return os.path.relpath(path, root).replace(os.sep, "/")


# --------------------------------------------------------------------- R9
def forwarder_form(header_raw):
    """Classify the spelling of a forwarding header's single #include."""
    body = header_raw.strip()
    quoted = body.startswith('"')
    name = body[1:-1]
    if quoted and name.startswith(ALIAS_FORM_RELATIVE):
        return "relative"
    if not quoted and name.startswith("core/"):
        return "core"
    return "other"


def forwarder_target_path(header_raw):
    """Repo-relative path the forwarding header names, or None if unparsable."""
    body = header_raw.strip()
    name = body[1:-1]
    if name.startswith("core/"):
        return posixpath.normpath(posixpath.join("src", name))
    if body.startswith('"'):
        return posixpath.normpath(posixpath.join(FORWARDER_DIR.replace(os.sep, "/"), name))
    return None


def check_forwarders(root, alias_form):
    """R9: the forwarding layer itself -- one include, real target, right form."""
    violations = []
    stats = {"count": 0, "relative": 0, "core": 0, "other": 0, "targets": 0}
    directory = os.path.join(root, FORWARDER_DIR)
    if not os.path.isdir(directory):
        return violations, stats
    for name in sorted(os.listdir(directory)):
        path = os.path.join(directory, name)
        if not os.path.isfile(path):
            continue
        stats["count"] += 1
        location = relative(path, root)
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            text = handle.read()
        headers = [(number, match.group(1))
                   for number, line in enumerate(text.splitlines(), 1)
                   for match in [INCLUDE_RAW.match(line)] if match]
        if len(headers) != 1:
            violations.append("%s R9 forwarding header must contain exactly one #include, found %d"
                              % (location, len(headers)))
            if not headers:
                continue
        number, raw = headers[0]
        form = forwarder_form(raw)
        stats[form] += 1
        if form != "relative" and alias_form == "relative":
            violations.append("%s:%d R9 alias uses the %s form %s; spell it \"%s<path>\" "
                              "(legacy <core/...> is not accepted in strict mode)"
                              % (location, number, form, raw, ALIAS_FORM_RELATIVE))
        target = forwarder_target_path(raw)
        if target is None:
            violations.append("%s:%d R9 cannot resolve alias target %s" % (location, number, raw))
            continue
        if target.replace("\\", "/").startswith(FORWARDER_DIR.replace(os.sep, "/") + "/"):
            violations.append("%s:%d R9 alias points at another forwarding header (%s)"
                              % (location, number, target))
            continue
        parts = target.split("/")
        if len(parts) != 4 or parts[0] != "src" or parts[1] != "core" or parts[2] not in LAYER:
            violations.append("%s:%d R9 alias target %s is not a src/core/<module>/ header"
                              % (location, number, target))
            continue
        if not os.path.isfile(os.path.join(root, target)):
            violations.append("%s:%d R9 alias target %s does not exist" % (location, number, target))
            continue
        stats["targets"] += 1
    return violations, stats


# --------------------------------------------------------------------- R10
def cmake_files(root):
    """CMake files that may list sources: the top-level list plus cmake/*.cmake."""
    paths = []
    top = os.path.join(root, "CMakeLists.txt")
    if os.path.isfile(top):
        paths.append(top)
    cmake_dir = os.path.join(root, "cmake")
    if os.path.isdir(cmake_dir):
        for name in sorted(os.listdir(cmake_dir)):
            if name.endswith(".cmake"):
                paths.append(os.path.join(cmake_dir, name))
    return paths


def strip_hash_comments(text):
    return "\n".join(line.split("#", 1)[0] for line in text.splitlines())


def parse_target_sources(root):
    """Every .cpp that some CMake target or source variable names.

    Catches add_executable/add_library/target_sources blocks in CMakeLists.txt
    and set(...) blocks in cmake/*.cmake.  Variables such as ${AR_CORE_SOURCES}
    are expanded by CMake at configure time, so the literal list has to appear
    in one of those files -- for this tree it is cmake/core_sources.cmake.
    """
    registered = {}
    for path in cmake_files(root):
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            text = strip_hash_comments(handle.read())
        for match in CMAKE_BLOCK.finditer(text):
            depth = 1
            index = match.end()
            while index < len(text) and depth:
                if text[index] == "(":
                    depth += 1
                elif text[index] == ")":
                    depth -= 1
                index += 1
            body = text[match.end():index]
            for source in CMAKE_SOURCE.findall(body):
                source = source.replace("${CMAKE_CURRENT_SOURCE_DIR}/", "")
                source = source.replace("${CMAKE_SOURCE_DIR}/", "").replace("\\", "/")
                source = posixpath.normpath(source.lstrip("./"))
                registered.setdefault(source, relative(path, root))
    return registered


def check_targets(root):
    """R10: no .cpp under src/ may be missing from every CMake source list."""
    registered = parse_target_sources(root)
    actual = set()
    for base, _dirs, names in os.walk(os.path.join(root, "src")):
        for name in names:
            if name.endswith((".cpp", ".cc", ".cxx")):
                actual.add(relative(os.path.join(base, name), root))
    ghosts = sorted(actual - set(registered))
    missing = sorted(name for name in registered
                     if name.startswith("src/") and name not in actual)
    violations = ["%s R10 translation unit is not in any CMake source list "
                  "(add it to CMakeLists.txt or cmake/core_sources.cmake)" % name
                  for name in ghosts]
    violations += ["%s R10 listed in %s but missing on disk"
                   % (name, registered[name]) for name in missing]
    stats = {"registered": len(registered), "actual": len(actual),
             "ghosts": ghosts, "missing": missing}
    return violations, stats


def check_tree(root, baseline, alias_form="relative", targets=True):
    files, duplicate_names = module_files(root)
    targets_map = forwarder_targets(root)
    if not files:
        print("no modules found under src/core", file=sys.stderr)
        return 2, {}

    violations = []
    output_counts = {}
    oversized = {}
    checked = 0

    for path in iter_sources(root):
        checked += 1
        location = relative(path, root)
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            text = handle.read()
        bare = strip_comments(text)

        for number, line in enumerate(text.splitlines(), 1):
            match = INCLUDE.match(line)
            if not match:
                continue
            header = match.group(1)
            if header.startswith("Q") or header.startswith("Qt"):
                violations.append("%s:%d R1 includes Qt header <%s>" % (location, number, header))
                continue
            if header.startswith("AutoRemesher/"):
                owner = resolve_forwarder(header.split("/", 1)[1], targets_map, files)
                if owner is None:
                    violations.append("%s:%d R2 unknown forwarder <%s>" % (location, number, header))
                elif LAYER[owner] > includer_rank(location):
                    violations.append("%s:%d R2 %s includes upward into %s (<%s>)"
                                      % (location, number, location, owner, header))
                continue
            if header.startswith("core/"):
                parts = header.split("/")
                if len(parts) != 3 or parts[1] not in LAYER:
                    violations.append("%s:%d R3 malformed core include <%s>" % (location, number, header))
                elif LAYER[parts[1]] > includer_rank(location):
                    violations.append("%s:%d R2 %s includes upward into %s (<%s>)"
                                      % (location, number, location, parts[1], header))
                continue
            if is_cli_sibling_include(location, header, root):
                continue
            if header.startswith(UI_DIRECTORIES):
                violations.append("%s:%d R5 includes a user interface header <%s>" % (location, number, header))
                continue
            if header in ALLOWED_PLATFORM or header.startswith(ALLOWED_THIRD_PARTY) or is_standard_header(header):
                continue
            if location.startswith("src/cli/") and header in ALLOWED_CLI_THIRD_PARTY:
                continue
            violations.append("%s:%d R3 unexpected include <%s>" % (location, number, header))

        if location.startswith("src/core/"):
            module = location.split("/")[2]
            hits = len(OUTPUT_CALL.findall(bare))
            if hits:
                output_counts[module] = output_counts.get(module, 0) + hits

    core_dirs = [name for name in os.listdir(os.path.join(root, "src", "core"))
                 if os.path.isdir(os.path.join(root, "src", "core", name))]
    for name in core_dirs:
        if name not in LAYER:
            violations.append("src/core/%s R6 directory is not a known module" % name)

    for name, owners in sorted(duplicate_names.items()):
        violations.append("%s R9a same file name in modules %s; forwarder and include "
                          "resolution is by basename and would pick %s"
                          % (name, ", ".join(owners), owners[0]))

    positionkey = os.path.join(root, POSITIONKEY)
    if os.path.isfile(positionkey):
        with open(positionkey, "r", encoding="utf-8", errors="replace") as handle:
            for number, line in enumerate(strip_comments(handle.read()).splitlines(), 1):
                if not BARE_LONG.search(line):
                    continue
                if re.search(r'\blong\s+long\b', line):
                    line = re.sub(r'\blong\s+long\b', "", line)
                if BARE_LONG.search(line):
                    violations.append("%s/%s:%d R7 32-bit long in the quantised key"
                                      % ("src/core/base", os.path.basename(positionkey), number))

    recorded_outputs = baseline.get("r4_output_counts", {})
    for module, count in sorted(output_counts.items()):
        allowed = recorded_outputs.get(module, 0)
        if count > allowed:
            violations.append("src/core/%s R4 %d library-side output calls, baseline allows %d"
                              % (module, count, allowed))

    recorded_sizes = baseline.get("r8_exempt_files", {})
    size_checked = 0
    largest = ("", 0)
    for directory in SIZE_DIRS:
        absolute = os.path.join(root, directory)
        if not os.path.isdir(absolute):
            continue
        for name in sorted(os.listdir(absolute)):
            if not name.endswith((".cpp", ".h")):
                continue
            path = os.path.join(absolute, name)
            location = relative(path, root)
            size_checked += 1
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                text = handle.read()
            lines = text.count("\n") + (0 if text.endswith("\n") else 1)
            if lines > largest[1]:
                largest = (location, lines)
            if lines > SIZE_WARN:
                oversized[location] = lines
            allowed = recorded_sizes.get(location)
            if allowed is None and lines > SIZE_WARN:
                violations.append("%s R8 %d lines exceeds the %d line budget (add it to "
                                  "r8_exempt_files after reviewing the size)" % (location, lines, SIZE_WARN))
            elif allowed is not None and lines > allowed:
                violations.append("%s R8 grew to %d lines, baseline allows %d" % (location, lines, allowed))

    forwarder_violations, forwarder_stats = check_forwarders(root, alias_form)
    violations.extend(forwarder_violations)

    target_stats = {"registered": 0, "actual": 0, "ghosts": [], "missing": []}
    if targets:
        target_violations, target_stats = check_targets(root)
        violations.extend(target_violations)

    print("checked %d files under %s; %d forwarding headers (%d relative, %d <core/...>); "
          "%d files under R8 scope (src/core + src/cli, largest %s %d lines, budget %d)"
          % (checked, " + ".join(SCANNED_ROOTS), forwarder_stats["count"],
             forwarder_stats["relative"], forwarder_stats["core"], size_checked,
             largest[0], largest[1], SIZE_WARN))
    if targets:
        print("R10: %d CMake source entries, %d .cpp on disk, %d ghost(s), %d missing"
              % (target_stats["registered"], target_stats["actual"],
                 len(target_stats["ghosts"]), len(target_stats["missing"])))
        if target_stats["ghosts"]:
            print("R10 ghosts: " + ", ".join(target_stats["ghosts"]))
    print("checked %d files, %d violation(s)" % (checked + forwarder_stats["count"], len(violations)))
    for violation in violations:
        print("  " + violation)
    return (1 if violations else 0), {"r4_output_counts": output_counts, "r8_exempt_files": oversized}


def resolve_root(argument):
    """Accept a repo root, a src directory, or the core directory itself."""
    root = os.path.abspath(argument)
    candidates = [root, os.path.dirname(root), os.path.dirname(os.path.dirname(root))]
    for candidate in candidates:
        if os.path.isdir(os.path.join(candidate, "src", "core")):
            return candidate
    return root


def load_baseline(path):
    if not os.path.isfile(path):
        return {"r4_output_counts": {}, "r8_exempt_files": {}}
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


def write_baseline(path, baseline):
    directory = os.path.dirname(path)
    if directory:
        os.makedirs(directory, exist_ok=True)
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(baseline, handle, indent=2, sort_keys=True)
        handle.write("\n")
    print("wrote %s" % path)


def main(argv=None):
    parser = argparse.ArgumentParser(description="Check the src/core layering and its budgets.")
    parser.add_argument("root", nargs="?", default=".", help="repo root (or any path inside it)")
    parser.add_argument("--write-baseline", action="store_true",
                        help="record the current R4/R8 numbers instead of comparing against them")
    parser.add_argument("--baseline", default=None, help="baseline file (default tools/boundary_baseline.json)")
    parser.add_argument("--alias-form", choices=("relative", "any"), default="relative",
                        help="R9 spelling rule for include/AutoRemesher/*: 'relative' (default) requires "
                             "../../src/..., 'any' accepts the legacy <core/...> form and only counts it")
    parser.add_argument("--no-targets", action="store_true", help="skip R10 (CMake source registration)")
    args = parser.parse_args(argv)

    root = resolve_root(args.root)
    baseline_path = args.baseline or os.path.join(root, DEFAULT_BASELINE)
    baseline = load_baseline(baseline_path)

    if args.write_baseline:
        _status, measured = check_tree(root, {"r4_output_counts": {}, "r8_exempt_files": {}},
                                      alias_form=args.alias_form, targets=not args.no_targets)
        write_baseline(baseline_path, measured)
        return 0

    status, _measured = check_tree(root, baseline, alias_form=args.alias_form,
                                   targets=not args.no_targets)
    return status


if __name__ == "__main__":
    sys.exit(main())
