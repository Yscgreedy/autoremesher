#!/usr/bin/env python3
"""Project include graph for AutoRemesher: edges, layers, and what did not resolve.

This is the *descriptive* counterpart to tools/check_boundaries.py (which is the
gate).  It resolves every include form the tree actually uses:

    <AutoRemesher/X>        the public forwarding header, followed to its target
    <core/<mod>/<file>.h>   the module path form
    "../../src/core/..."    the relative form used inside include/AutoRemesher
    "cli_internal.h"        a bare file name, resolved next to the includer
    "cli_spec.h"            same, for the CLI's own headers

Anything that does not resolve is printed under "unresolved" with file:line.
A standard header (no slash, no dot), an allowed third-party header or an
allowed platform header is classified as external, not unresolved -- the point
of the list is to catch project headers the graph would otherwise drop.

Usage
    python audit/include_graph.py                     # human summary
    python audit/include_graph.py --out build/g.json  # also write the edge list
    python audit/include_graph.py --no-write          # print only
    python audit/include_graph.py /path/to/tree       # any checkout

The edge list is written to build/ by default and never into the tree, so a
read-only inspection cannot show up as a working-tree diff.
Exit codes: 0 graph built (unresolved entries are reported, not fatal),
2 no src/ under the root.
"""

import argparse
import collections
import json
import os
import posixpath
import re
import sys

MODULES = ["base", "contract", "geom", "numeric", "field", "cover", "param", "extract", "pipeline"]
LAYER = {name: index for index, name in enumerate(MODULES)}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')

ALLOWED_THIRD_PARTY = (
    "Eigen/", "tbb/", "oneapi/tbb/", "meshoptimizer.h", "isotropicremesher.h",
    "isotropichalfedgemesh.h", "axisalignedboundingboxtree.h", "axisalignedboundingbox.h",
)
ALLOWED_PLATFORM = ("windows.h", "psapi.h")


def repo_root(argument):
    if argument:
        return os.path.abspath(argument)
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def rel(path, root):
    return os.path.relpath(path, root).replace(os.sep, "/")


def module_of(location):
    parts = location.replace("\\", "/").split("/")
    if len(parts) > 2 and parts[0] == "src" and parts[1] == "core" and parts[2] in LAYER:
        return parts[2]
    if len(parts) > 1 and parts[0] == "src" and parts[1] == "cli":
        return "cli"
    return "?"


def rank(module):
    """CLI sits above every module: it is a program, not a layer."""
    return LAYER.get(module, len(MODULES))


def alias_map(root):
    """include/AutoRemesher/<name> -> repo-relative target path."""
    targets = {}
    directory = os.path.join(root, "include", "AutoRemesher")
    if not os.path.isdir(directory):
        return targets
    for name in sorted(os.listdir(directory)):
        path = os.path.join(directory, name)
        if not os.path.isfile(path):
            continue
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            for line in handle:
                match = INCLUDE.match(line)
                if not match:
                    continue
                header = match.group(1)
                if header.startswith("core/"):
                    targets[name] = posixpath.normpath(posixpath.join("src", header))
                else:
                    targets[name] = posixpath.normpath(
                        posixpath.join("include/AutoRemesher", header))
                break
    return targets


def is_external(header):
    if "/" not in header and "." not in header:
        return True
    return header in ALLOWED_PLATFORM or header.startswith(ALLOWED_THIRD_PARTY)


def resolve(header, includer, root, aliases):
    """Return (repo-relative target or None, form)."""
    here = posixpath.dirname(includer)
    if header.startswith("AutoRemesher/"):
        target = aliases.get(header.split("/", 1)[1])
        if target and os.path.isfile(os.path.join(root, target)):
            return target, "alias"
        return None, "alias-missing"
    if header.startswith("core/"):
        candidate = posixpath.normpath(posixpath.join("src", header))
        if os.path.isfile(os.path.join(root, candidate)):
            return candidate, "module"
        return None, "module-missing"
    candidates = [
        posixpath.normpath(posixpath.join(here, header)),
        posixpath.normpath(header),
        posixpath.normpath(os.path.join("src", header)),
        posixpath.normpath(os.path.join("include", header)),
    ]
    for candidate in candidates:
        if candidate.startswith(".."):
            continue
        if os.path.isfile(os.path.join(root, candidate)):
            return candidate, "relative" if header.startswith((".", "/")) else "bare"
    return None, "external" if is_external(header) else "unresolved"


def walk_sources(root):
    for base, _dirs, names in os.walk(os.path.join(root, "src")):
        for name in sorted(names):
            if name.endswith((".h", ".cpp")):
                yield rel(os.path.join(base, name), root)


def build(root):
    aliases = alias_map(root)
    file_edges = set()
    module_edges = collections.defaultdict(set)
    unresolved = []
    forms = collections.Counter()
    alias_uses = collections.Counter()
    directives = 0

    for location in walk_sources(root):
        with open(os.path.join(root, location), "r", encoding="utf-8", errors="replace") as handle:
            lines = handle.read().splitlines()
        for number, line in enumerate(lines, 1):
            match = INCLUDE.match(line)
            if not match:
                continue
            directives += 1
            header = match.group(1)
            target, form = resolve(header, location, root, aliases)
            forms[form] += 1
            if target is None:
                if form == "unresolved":
                    unresolved.append((location, number, header))
                elif form.endswith("-missing"):
                    unresolved.append((location, number, header))
                continue
            if form == "alias":
                alias_uses[header.split("/", 1)[1]] += 1
            file_edges.add((location, target))
            module_edges[module_of(location)].add(module_of(target))

    return {
        "edges": sorted(file_edges), "module_edges": module_edges,
        "unresolved": unresolved, "forms": forms, "alias_uses": alias_uses,
        "directives": directives,
    }


def is_upward_core_edge(includer, included):
    source = module_of(includer)
    target = module_of(included)
    return source in LAYER and target in LAYER and rank(target) > rank(source)


def print_layer_dependencies(module_edges, edges):
    print("\n== module-level edges (includer -> included) ==")
    for module in MODULES + ["cli"]:
        if module in module_edges:
            print("  %-9s -> %s" % (module, ", ".join(sorted(module_edges[module]))))

    upward = [edge for edge in edges if is_upward_core_edge(*edge)]
    print("\n== upward edges (R2 violations) == %d" % len(upward))
    for edge in upward[:20]:
        print("  %s -> %s" % edge)


def print_header_dependencies(edges):
    internal_includers = collections.defaultdict(list)
    fan_out = collections.Counter()
    for source, target in edges:
        fan_out[source] += 1
        if target.endswith("_internal.h"):
            internal_includers[target].append(source)

    print("\n== internal header fan-in ==")
    # Preserve first occurrence for equally popular headers, as Counter.most_common does.
    by_fan_in = sorted(internal_includers.items(), key=lambda pair: len(pair[1]), reverse=True)
    for header, includers in by_fan_in:
        print("  %-46s %d  <- %s" % (header, len(includers), ", ".join(sorted(includers))))

    print("\n== per-file fan-out (top 15) ==")
    for source, count in fan_out.most_common(15):
        print("  %-56s %d" % (source, count))


def print_cli_dependencies(edges):
    cli_headers = {target for source, target in edges if module_of(source) == "cli"}
    cli_core = sorted(header for header in cli_headers if module_of(header) in LAYER)
    cli_local = sorted(header for header in cli_headers if module_of(header) == "cli")
    print("\n== CLI directly includes %d distinct core headers, %d CLI-local headers =="
          % (len(cli_core), len(cli_local)))
    print("  core: " + ", ".join(cli_core))
    print("  cli : " + ", ".join(cli_local))


def print_resolution_summary(alias_uses, unresolved):
    print("\n== alias layer ==")
    print("  %d aliases used %d times (top: %s)"
          % (len(alias_uses), sum(alias_uses.values()),
             ", ".join("%s=%d" % item for item in alias_uses.most_common(3))))

    print("\n== unresolved (%d) ==" % len(unresolved))
    for location, number, header in unresolved[:40]:
        print("  %s:%d <%s>" % (location, number, header))
    if len(unresolved) > 40:
        print("  ... %d more" % (len(unresolved) - 40))


def write_edge_list(root, data, out_path):
    payload = {
        "root": root.replace(os.sep, "/"),
        "edges": [{"from": source, "to": target, "from_module": module_of(source),
                   "to_module": module_of(target)} for source, target in data["edges"]],
        "unresolved": [{"file": location, "line": number, "header": header}
                       for location, number, header in data["unresolved"]],
        "forms": dict(sorted(data["forms"].items())),
        "alias_uses": dict(sorted(data["alias_uses"].items())),
    }
    destination = os.path.join(root, out_path)
    directory = os.path.dirname(destination)
    if directory:
        os.makedirs(directory, exist_ok=True)
    with open(destination, "w", encoding="utf-8") as handle:
        json.dump(payload, handle, indent=1)
        handle.write("\n")


def report(root, data, out_path):
    edges = data["edges"]
    print("root: %s" % root.replace(os.sep, "/"))
    print("include directives scanned: %d, distinct project edges: %d"
          % (data["directives"], len(edges)))
    print("forms: " + ", ".join("%s=%d" % (name, count)
                                for name, count in sorted(data["forms"].items())))

    print_layer_dependencies(data["module_edges"], edges)
    print_header_dependencies(edges)
    print_cli_dependencies(edges)
    print_resolution_summary(data["alias_uses"], data["unresolved"])

    if out_path:
        write_edge_list(root, data, out_path)
        print("\nwrote %s" % out_path)
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description="Build the project include graph and report it.")
    parser.add_argument("root", nargs="?", default=None, help="repo root (default: this checkout)")
    parser.add_argument("--out", default=os.path.join("build", "include_edges.json"),
                        help="edge list output (default build/include_edges.json; never a tracked file)")
    parser.add_argument("--no-write", action="store_true", help="print only, write no file")
    args = parser.parse_args(argv)

    root = repo_root(args.root)
    if not os.path.isdir(os.path.join(root, "src")):
        print("no src/ directory under %s" % root, file=sys.stderr)
        return 2
    data = build(root)
    return report(root, data, None if args.no_write else args.out)


if __name__ == "__main__":
    sys.exit(main())
