#!/usr/bin/env python3
"""Measure the dependency chains the separation mechanisms create.

The audit's question is not "is there a cycle" (there is none) but "how far does one
edit travel".  Three measurable planes:

  code    include graph: project headers, include edges, module edges, the longest
          chain, and how many translation units a single header change invalidates.
  compile one static library, one public include path: preprocess cost of the
          umbrella header, and whether the compiler refuses a layered violation.
  runtime the numbers come from the CLI A/B runs recorded in evidence/ (see README
          in this directory); this script only records the compile-side facts.

Writes audit/reaudit/chain_metrics.json.  Read-only with respect to src/, include/,
gui/; the only files it creates live under audit/reaudit/ (probe/ and the JSON).

Usage
    python audit/reaudit/chain_metrics.py                # graph only
    python audit/reaudit/chain_metrics.py --compile      # + syntax-only sweep (40 TUs)
    python audit/reaudit/chain_metrics.py --compile --headers   # + per-TU header counts
"""

import argparse
import json
import os
import re
import subprocess
import sys
import time

for _s in (sys.stdout, sys.stderr):
    if hasattr(_s, "reconfigure"):
        _s.reconfigure(encoding="utf-8", errors="replace")

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(ROOT, "src")
INCLUDE = os.path.join(ROOT, "include")
OUT = os.path.join(HERE, "chain_metrics.json")
PROBE_DIR = os.path.join(HERE, "probe")

MODULES = ["base", "contract", "geom", "numeric", "field", "cover", "param", "extract", "pipeline"]
LAYER = {name: index + 1 for index, name in enumerate(MODULES)}
LAYER["cli"] = 9

CXX = os.environ.get("CXX", "g++")
FLAGS = [
    "-std=c++14", "-fsyntax-only", "-D_USE_MATH_DEFINES", "-DNOMINMAX",
    # The CLI sources fall back to these when the build system does not define them
    # (src/cli/cli_internal.h:42-68); naming them keeps the probe identical to the
    # production compile instead of relying on the fallback path.
    "-DAR_VERSION=\"1.3.1\"", "-DAR_GIT_DESCRIBE=\"local\"",
    "-DAR_APP_NAME=\"AutoRemesher\"", "-DAR_HOMEPAGE_URL=\"local\"",
    "-I" + os.path.join(ROOT, "include"),
    "-I" + os.path.join(ROOT, "src"),
    "-I" + os.path.join(ROOT, "thirdparty", "eigen"),
    "-I" + os.path.join(ROOT, "thirdparty", "meshoptimizer", "src"),
    "-I" + os.path.join(ROOT, "thirdparty", "isotropicremesher"),
    "-I" + os.path.join(ROOT, "thirdparty", "tbb", "include"),
]

INC_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]')


def rel(path):
    return os.path.relpath(path, ROOT).replace(os.sep, "/")


def module_of(path):
    """Module name for src/core/<m>/, src/cli/, or a public forwarding header."""
    path = path.replace(os.sep, "/")
    if path.startswith("src/core/"):
        return path.split("/")[2]
    if path.startswith("src/cli/"):
        return "cli"
    if path.startswith("include/AutoRemesher/"):
        return "public"
    return None


def forwarding_target(path):
    """include/AutoRemesher/X is one #include line: resolve it to the real header."""
    if not path.replace(os.sep, "/").startswith("include/AutoRemesher/"):
        return None
    with open(os.path.join(ROOT, path), "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            match = INC_RE.match(line)
            if match:
                return os.path.normpath(os.path.join(os.path.dirname(path), match.group(2)))
    return None


def resolve(includer, name, delimiter):
    """Project file this include names, or None for a system/third-party header."""
    candidate = None
    if delimiter == "<":
        if name.startswith("AutoRemesher/"):
            candidate = os.path.join("include", name)
        elif name.startswith("core/"):
            candidate = os.path.join("src", name)
        elif name.startswith("cli/"):
            candidate = os.path.join("src", name)
    else:
        candidate = os.path.normpath(os.path.join(os.path.dirname(includer), name))
    if candidate is None:
        return None
    full = os.path.join(ROOT, candidate)
    return candidate.replace(os.sep, "/") if os.path.isfile(full) else None


def scan():
    nodes, edges = set(), set()
    tus = []
    for base, _dirs, files in os.walk(SRC):
        for name in files:
            if name.endswith((".cpp", ".h")):
                path = rel(os.path.join(base, name))
                nodes.add(path)
                if name.endswith(".cpp"):
                    tus.append(path)
    for name in os.listdir(os.path.join(ROOT, "include", "AutoRemesher")):
        nodes.add("include/AutoRemesher/" + name)

    for node in sorted(nodes):
        full = os.path.join(ROOT, node)
        try:
            handle = open(full, "r", encoding="utf-8", errors="replace")
        except OSError:
            continue
        with handle:
            for line in handle:
                match = INC_RE.match(line)
                if not match:
                    continue
                target = resolve(node, match.group(2), match.group(1))
                if target and target in nodes:
                    edges.add((node, target))
    return sorted(nodes), sorted(edges), sorted(tus)


def closure(start, edges, nodes):
    seen, frontier = set(), [start]
    while frontier:
        current = frontier.pop()
        for src, dst in edges:
            if src == current and dst not in seen:
                seen.add(dst)
                frontier.append(dst)
    return seen


def depth_of(start, edges):
    """Longest chain from start to a leaf, in project headers."""
    children = {}
    for src, dst in edges:
        children.setdefault(src, []).append(dst)
    best, stack = 0, [(start, 1)]
    seen = set()
    while stack:
        node, depth = stack.pop()
        best = max(best, depth)
        if node in seen and depth <= 2:
            continue
        for child in children.get(node, []):
            stack.append((child, depth + 1))
        seen.add(node)
    return best


def layer_of(node, nodes):
    mod = module_of(node)
    if mod == "public":
        target = forwarding_target(node)
        mod = module_of(target) if target else None
    return LAYER.get(mod), mod


def run(cmd, cwd=ROOT, timeout=300):
    started = time.perf_counter()
    proc = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=timeout)
    return proc, time.perf_counter() - started


def preprocess_probe(label, text):
    payload = os.path.join(PROBE_DIR, "tu_%s.cpp" % label)
    os.makedirs(PROBE_DIR, exist_ok=True)
    with open(payload, "w", encoding="utf-8") as handle:
        handle.write(text)
    cmd = [CXX] + [f for f in FLAGS if f != "-fsyntax-only"] + ["-E", "-H", payload]
    proc, seconds = run(cmd)
    headers = 0
    project = set()
    vendored = set()
    deepest = 0
    root = ROOT.replace(os.sep, "/") + "/"
    for line in proc.stderr.decode("utf-8", "replace").splitlines():
        if not line.startswith("."):
            continue
        headers += 1
        deepest = max(deepest, len(line) - len(line.lstrip(".")))
        # The -H line is dots, a space, then the file.  Only a path under this
        # checkout is a project header; "include/" also appears in every libstdc++
        # path, which is why the old regex would have counted 393 of them.
        path = os.path.normpath(line.lstrip(".").strip()).replace(os.sep, "/")
        if root in path:
            path = path.split(root, 1)[1]
        if path.startswith(("src/", "include/AutoRemesher/")):
            project.add(path)
        elif path.startswith("thirdparty/"):
            vendored.add(path.split("/")[1])
    modules = sorted({p.split("/")[2] if p.startswith("src/core/") else
                      ("cli" if p.startswith("src/cli/") else "public")
                      for p in project
                      if p.startswith(("src/core/", "src/cli/", "include/AutoRemesher/"))})
    return {
        "label": label,
        "preprocessed_headers": headers,
        "project_headers": len(project),
        "max_include_depth": deepest,
        "seconds": round(seconds, 3),
        "modules_reached": modules,
        "vendored_libraries": sorted(vendored),
        "project_header_list": sorted(project),
    }


def layer_probe():
    """Compile a TU that violates the layer order with the production include path."""
    os.makedirs(PROBE_DIR, exist_ok=True)
    payload = os.path.join(PROBE_DIR, "upward_include.cpp")
    with open(payload, "w", encoding="utf-8") as handle:
        handle.write("// A base-layer file that includes the top-layer header. R2 forbids it;\n"
                     "// the compiler sees one include path and accepts it.\n"
                     "#include <core/pipeline/autoremesher.h>\n"
                     "int main() { return 0; }\n")
    proc, seconds = run([CXX] + FLAGS + [payload])
    return {
        "probe": rel(payload),
        "include": "<core/pipeline/autoremesher.h> from a base-layer position",
        "compiler_verdict": "accepted" if proc.returncode == 0 else "rejected",
        "seconds": round(seconds, 3),
        "stderr_head": proc.stderr.decode("utf-8", "replace").splitlines()[:3],
    }


def compile_sweep(tus, headers):
    results = []
    total = 0.0
    for tu in tus:
        cmd = [CXX] + FLAGS + (["-H"] if headers else []) + [os.path.join(ROOT, tu)]
        proc, seconds = run(cmd, timeout=600)
        total += seconds
        entry = {"tu": tu, "ok": proc.returncode == 0, "seconds": round(seconds, 3)}
        if headers:
            count = 0
            deepest = 0
            for line in proc.stderr.decode("utf-8", "replace").splitlines():
                if line.startswith("."):
                    count += 1
                    deepest = max(deepest, len(line) - len(line.lstrip(".")))
            entry["headers"] = count
            entry["max_depth"] = deepest
        results.append(entry)
        print("  %-52s %5.2fs %s" % (tu, seconds, "" if entry["ok"] else "FAILED"))
    return results, total


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compile", action="store_true", help="syntax-only sweep over every TU")
    parser.add_argument("--headers", action="store_true", help="count headers per TU (-H)")
    parser.add_argument("--json", default=OUT)
    args = parser.parse_args()

    nodes, edges, tus = scan()
    children = {}
    for src, dst in edges:
        children.setdefault(src, []).append(dst)

    fanout = {}
    for header in [n for n in nodes if n.endswith(".h") or n.startswith("include/")]:
        fanout[header] = sum(1 for tu in tus if header in closure(tu, edges, nodes))

    upward = []
    module_edges = set()
    for src, dst in edges:
        src_layer, src_mod = layer_of(src, nodes)
        dst_layer, dst_mod = layer_of(dst, nodes)
        if src_mod and dst_mod and src_mod != dst_mod and src_mod != "public" and dst_mod != "public":
            module_edges.add((src_mod, dst_mod))
        if src_layer and dst_layer and src_layer < dst_layer:
            upward.append({"from": src, "to": dst, "from_layer": src_layer, "to_layer": dst_layer})

    # Every edge that lands in base from another module: a change to a base header
    # is broadcast along each of them.
    base_inbound = [(src, dst) for src, dst in edges
                    if module_of(dst) == "base" and module_of(src) not in (None, "base")]

    per_tu = {}
    max_depth = 0
    deepest_tu = None
    for tu in tus:
        depth = depth_of(tu, edges)
        per_tu[tu] = {"project_headers": len(closure(tu, edges, nodes)), "depth": depth}
        if depth > max_depth:
            max_depth, deepest_tu = depth, tu

    report = {
        "generated_by": "audit/reaudit/chain_metrics.py",
        "tree": {"tu_count": len(tus), "project_files": len(nodes), "include_edges": len(edges)},
        "modules": MODULES + ["cli"],
        "module_edges": sorted([list(edge) for edge in module_edges]),
        "upward_edges_by_layer": len(upward),
        "upward_edge_list": upward[:20],
        "base_inbound_edges": len(base_inbound),
        "base_inbound_sources": len({module_of(src) for src, _ in base_inbound}),
        "max_chain_depth": max_depth,
        "deepest_tu": deepest_tu,
        "per_tu": per_tu,
        "header_fanout_tus": dict(sorted(fanout.items(), key=lambda kv: -kv[1])),
        "top_fanout": sorted(fanout.items(), key=lambda kv: -kv[1])[:15],
    }

    print("TUs %d, project files %d, include edges %d" % (len(tus), len(nodes), len(edges)))
    print("upward edges by layer: %d, edges landing in base from other modules: %d"
          % (len(upward), len(base_inbound)))
    print("longest chain: %d headers, from %s" % (max_depth, deepest_tu))
    print("top header fan-out (TUs invalidated by a change):")
    for name, count in report["top_fanout"][:10]:
        print("  %-46s %2d / %d TUs" % (name, count, len(tus)))

    report["umbrella"] = [
        preprocess_probe("umbrella", "#include <AutoRemesher/AutoRemesher>\nint main(){return 0;}\n"),
        preprocess_probe("leaf", "#include <AutoRemesher/Vector3>\nint main(){return 0;}\n"),
    ]
    for item in report["umbrella"]:
        print("preprocess %-8s: %4d header inclusions, %2d project headers from %d modules, "
              "depth %2d, %.2fs"
              % (item["label"], item["preprocessed_headers"], item["project_headers"],
                 len(item["modules_reached"]), item["max_include_depth"], item["seconds"]))

    report["layer_probe"] = layer_probe()
    print("layer probe: %s (%s)" % (report["layer_probe"]["compiler_verdict"],
                                    report["layer_probe"]["include"]))

    if args.compile:
        print("syntax-only sweep over %d TUs:" % len(tus))
        results, total = compile_sweep(tus, args.headers)
        report["compile"] = {
            "tu_count": len(results),
            "failed": [r["tu"] for r in results if not r["ok"]],
            "total_seconds": round(total, 2),
            "median_seconds": round(sorted(r["seconds"] for r in results)[len(results) // 2], 3),
            "results": results,
        }
        print("compile: %d/%d ok, total %.1fs" % (len(results) - len(report["compile"]["failed"]),
                                                  len(results), total))

    with open(args.json, "w", encoding="utf-8") as handle:
        json.dump(report, handle, ensure_ascii=False, indent=2)
        handle.write("\n")
    print("wrote %s" % rel(args.json))
    return 0


if __name__ == "__main__":
    sys.exit(main())
