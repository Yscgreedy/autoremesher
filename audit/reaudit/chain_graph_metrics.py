#!/usr/bin/env python3
"""chain_graph_metrics.py -- dependency-chain metrics for the AutoRemesher C++ core.

Re-audit deliverable for audit/reaudit/01-dependency-chains.md.  Every number in
that document comes from this script; re-run to reproduce:

    python audit/reaudit/chain_graph_metrics.py                    # static graph
    python audit/reaudit/chain_graph_metrics.py --compiler          # + g++ -H (~15 s)
    python audit/reaudit/chain_graph_metrics.py --compiler --emit-tables

Output: audit/reaudit/chains.json (machine readable) + stdout tables.
Stdlib only.  Repo root = three levels above this file.

Model
-----
nodes    every .h/.hpp/.cpp under src/ (38 headers + 41 TUs = 79), plus the 26
         extensionless alias headers under include/AutoRemesher/  -> 105 total.
literal  one edge per resolved #include, deduplicated per (includer, target).
         <tbb/x.h> and <oneapi/tbb/x.h> are one logical header: counted once per
         file even though both spellings sit in #if/#else branches.
logical  literal graph with alias headers collapsed: a.cpp ->
         include/AutoRemesher/Vector3 -> src/core/base/vector3.h becomes ONE edge
         with hops=2.  Modules and closures use this graph, so an alias is never
         counted as a dependency of its own.
modules  src/core/<module>/, src/cli/, and "fwd" for the alias layer.
layers   the declared order base<geom<numeric<field<cover<param<extract<pipeline
         (cli on top); an edge whose target sits higher is a "backward" edge.

Load-bearing test (section C)
-----------------------------
For a module edge A->B with an alternate path, take each file instance u->v,
collect the type names v declares, keep the ones that actually appear in u's code
(comments and #include lines stripped), then ask whether any *other* header in u's
logical closure declares the same name.  A symbol available only in v makes the
edge load-bearing; a symbol already reachable elsewhere makes the direct include
pure path length.  Necessary condition only -- the markdown calls it a judgement.
"""

import argparse
import json
import os
import re
import subprocess
import sys
from collections import defaultdict, deque

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = "src"
INC = "include/AutoRemesher"
CORE_MODULES = ["base", "contract", "geom", "numeric", "field", "cover", "param", "extract", "pipeline"]
LAYER_ORDER = ["base", "geom", "numeric", "field", "cover", "param", "extract", "pipeline", "cli"]

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*(?:<([^>]+)>|"([^"]+)")')
# A definition, not a forward declaration: "class X;" provides no layout, so it
# must not count as "the symbol is available elsewhere".  Keywords are filtered out
# because "class X final :" would otherwise yield "final".
TYPE_RE = re.compile(r'\b(?:class|struct|union)\s+(?:[A-Z_][A-Z0-9_]*\s+)*([A-Za-z_]\w*)\s*(?::|\{)')
KEYWORDS = {"final", "override", "public", "private", "protected", "virtual", "explicit",
            "const", "static", "typedef", "using", "template", "typename", "and", "or"}
ENUM_RE = re.compile(r'\benum\s+(?:class\s+|struct\s+)?([A-Za-z_]\w*)')
USING_RE = re.compile(r'\busing\s+([A-Za-z_]\w*)\s*=')
TYPEDEF_RE = re.compile(r'\btypedef\b[^;{}]*?([A-Za-z_]\w*)\s*;')
COMMENT_RE = re.compile(r'//[^\n]*|/\*.*?\*/', re.S)

EXT_ALIASES = {"oneapi/tbb/": "tbb/"}
TP_DIRS = ("thirdparty/isotropicremesher", "thirdparty/meshoptimizer/src",
           "thirdparty/eigen", "thirdparty/tbb/include")


def posix(p):
    return p.replace(os.sep, "/")


def rel(p):
    try:
        return posix(os.path.relpath(p, ROOT))
    except ValueError:                      # toolchain headers live on another drive
        return posix(p)


def read_text(path):
    with open(path, "rb") as f:
        return f.read().decode("utf-8", "replace")


def canonical(name):
    for a, b in EXT_ALIASES.items():
        if name.startswith(a):
            return b + name[len(a):]
    return name


class Repo:
    def __init__(self):
        self.files, self.kind, self.module, self.text = [], {}, {}, {}
        self._load()

    def _load(self):
        for base in (SRC, "include"):
            for dirpath, _dirs, names in os.walk(os.path.join(ROOT, base)):
                for n in names:
                    r = rel(os.path.join(dirpath, n))
                    if not (n.endswith((".h", ".hpp", ".cpp", ".cc")) or r.startswith(INC + "/")):
                        continue
                    self.files.append(r)
        self.files = sorted(set(self.files))
        for r in self.files:
            n = os.path.basename(r)
            self.kind[r] = "header" if (n.endswith((".h", ".hpp")) or r.startswith(INC + "/")) else "source"
            self.module[r] = self._module_of(r)
            self.text[r] = read_text(os.path.join(ROOT, r))

    @staticmethod
    def _module_of(r):
        if r.startswith(INC + "/"):
            return "fwd"
        p = r.split("/")
        if len(p) >= 4 and p[0] == "src" and p[1] == "core":
            return p[2]
        if len(p) >= 3 and p[0] == "src" and p[1] == "cli":
            return "cli"
        return "other"


class Graph:
    def __init__(self, repo):
        self.repo = repo
        self.edges = defaultdict(dict)       # u -> {v: edgeinfo}  project targets only
        self.external = defaultdict(set)     # canonical external header -> includers
        self.missing = []                    # (includer, line, canonical)
        self.thirdparty = defaultdict(set)   # in-repo thirdparty path -> includers
        self.external_raw = 0
        self.raw = 0
        self.dup = 0
        self._parse()

    def _cands(self, cur, spelling, angled):
        out = []
        if angled:
            if spelling.startswith("AutoRemesher/"):
                out.append("%s/%s" % (INC, spelling.split("/", 1)[1]))
            if spelling.startswith(("core/", "cli/")):
                out.append("%s/%s" % (SRC, spelling))
            if spelling.startswith(("src/", "include/")):
                out.append(spelling)
        else:
            here = posix(os.path.dirname(cur))
            out.append(posix(os.path.normpath(os.path.join(here, spelling))))
            out.append(posix(os.path.normpath(spelling)))
        out += [posix(os.path.normpath(os.path.join(d, spelling))) for d in (SRC, "include") + TP_DIRS]
        return out

    def _thirdparty(self, spelling):
        for sp in (spelling, canonical(spelling)):
            for d in TP_DIRS:
                cand = posix(os.path.join(d, sp))
                if os.path.isfile(os.path.join(ROOT, cand)):
                    return cand
        return None

    def _parse(self):
        for cur in self.repo.files:
            seen, cond = set(), 0
            for lineno, line in enumerate(self.repo.text[cur].splitlines(), 1):
                s = line.strip()
                if s.startswith("#if"):
                    cond += 1
                elif s.startswith("#endif"):
                    cond = max(0, cond - 1)
                m = INCLUDE_RE.match(line)
                if not m:
                    continue
                self.raw += 1
                spelling = (m.group(1) or m.group(2)).strip()
                angled = m.group(1) is not None
                target = next((c for c in self._cands(cur, spelling, angled)
                               if c in self.repo.kind), None)
                if target is None:
                    self.external_raw += 1
                    tp = self._thirdparty(spelling)
                    if tp:
                        self.thirdparty[tp].add(cur)
                    else:
                        c = canonical(spelling)
                        self.external[c].add(cur)
                        self.missing.append((cur, lineno, c))
                    continue
                if target in seen:
                    self.dup += 1
                    continue
                seen.add(target)
                self.edges[cur][target] = {
                    "line": lineno, "spelling": spelling, "angled": angled,
                    "cond_depth": cond,
                    "via": "forward" if target.startswith(INC + "/") else "direct",
                }

    def forward_map(self):
        fm = {}
        for u, outs in self.edges.items():
            if not u.startswith(INC + "/"):
                continue
            real = [v for v in outs if not v.startswith(INC + "/")]
            if len(real) == 1:
                fm[u] = real[0]
        return fm

    def logical_succ(self):
        fm = self.forward_map()
        succ = defaultdict(dict)
        for u, outs in self.edges.items():
            if u.startswith(INC + "/"):
                continue
            for v, info in outs.items():
                if v.startswith(INC + "/"):
                    if v not in fm:
                        continue
                    tgt, hops = fm[v], 2
                else:
                    tgt, hops = v, 1
                prev = succ[u].get(tgt)
                if prev is None or hops < prev["hops"]:
                    succ[u][tgt] = dict(info, hops=hops)
        return succ


# ---------------------------------------------------------------- algorithms
def reach(succ, start, skip_edge=None):
    seen, dq = {start}, deque([start])
    while dq:
        u = dq.popleft()
        for v in succ.get(u, {}):
            if skip_edge and (u, v) == skip_edge:
                continue
            if v not in seen:
                seen.add(v)
                dq.append(v)
    seen.discard(start)
    return seen


def scc(succ, nodes):
    index, low, on, stack, out, c = {}, {}, set(), [], [], [0]
    sys.setrecursionlimit(10000)

    def strong(v):
        index[v] = low[v] = c[0]; c[0] += 1
        stack.append(v); on.add(v)
        for w in succ.get(v, {}):
            if w not in index:
                strong(w); low[v] = min(low[v], low[w])
            elif w in on:
                low[v] = min(low[v], index[w])
        if low[v] == index[v]:
            comp = []
            while True:
                w = stack.pop(); on.discard(w); comp.append(w)
                if w == v:
                    break
            if len(comp) > 1:
                out.append(sorted(comp))

    for n in nodes:
        if n not in index:
            strong(n)
    return out


def depth_to_leaf(succ, start, memo, stack=()):
    if start in stack:
        return -1
    if start in memo:
        return memo[start]
    best = 0
    for v in succ.get(start, {}):
        best = max(best, depth_to_leaf(succ, v, memo, stack + (start,)) + 1)
    memo[start] = best
    return best


def longest_path(succ, start):
    best = [start]
    for v in succ.get(start, {}):
        cand = [start] + longest_path(succ, v)
        if len(cand) > len(best):
            best = cand
    return best


def system_probe(headers):
    if not headers:
        return {"headers": [], "all_system": True, "exit_code": 0}
    body = "\n".join("#include <%s>" % h for h in headers) + "\n"
    cmd = ["g++", "-std=c++17", "-fsyntax-only", "-x", "c++", "-"]
    try:
        p = subprocess.run(cmd, input=body.encode(), stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=180)
    except (OSError, subprocess.SubprocessError) as exc:
        return {"headers": headers, "all_system": None, "error": str(exc)}
    return {"command": "g++ -std=c++17 -fsyntax-only -x c++ - (one #include per header)",
            "headers": headers, "exit_code": p.returncode,
            "all_system": p.returncode == 0,
            "errors": [l for l in p.stderr.decode("utf-8", "replace").splitlines()
                       if "error" in l][:5]}


def strip_code(text):
    text = COMMENT_RE.sub(" ", text)
    return "\n".join(l for l in text.splitlines() if not l.strip().startswith("#"))


def declared_types(text):
    names = set()
    for rx in (TYPE_RE, ENUM_RE, USING_RE, TYPEDEF_RE):
        names.update(rx.findall(text))
    return {n for n in names if len(n) > 2 and n not in KEYWORDS
            and n not in ("AutoRemesher", "detail")}


def compile_probe(repo, tu, outdir):
    incs = ["-Iinclude", "-Isrc", "-Ithirdparty/eigen", "-Ithirdparty/tbb/include",
            "-Ithirdparty/meshoptimizer/src", "-Ithirdparty/isotropicremesher"]
    cmd = ["g++", "-std=c++17", "-fsyntax-only", "-H", "-D_USE_MATH_DEFINES",
           "-DNOMINMAX"] + incs + [tu]
    os.makedirs(os.path.join(ROOT, outdir), exist_ok=True)
    log = os.path.join(outdir, "gpp_h_%s.txt" % tu.replace("/", "_"))
    with open(os.path.join(ROOT, log), "w", encoding="utf-8") as fh:
        p = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.DEVNULL, stderr=fh, timeout=900)
    trace = read_text(os.path.join(ROOT, log)).splitlines()
    rows = []
    for ln in trace:
        m = re.match(r'^(\.+)\s+(.*)$', ln)
        if not m:
            continue
        path = m.group(2).strip()
        full = os.path.normpath(path if os.path.isabs(path) else os.path.join(ROOT, path))
        rows.append((len(m.group(1)), rel(full)))
    project = [(d, p) for d, p in rows if p in repo.kind]
    real = [(d, p) for d, p in project if not p.startswith(INC + "/")]
    alias = [(d, p) for d, p in project if p.startswith(INC + "/")]
    return {
        "tu": tu, "command": " ".join(cmd), "exit_code": p.returncode,
        "errors": [l for l in trace if "error:" in l][:5], "log": log,
        "trace_include_lines": len(rows),
        "unique_files": len({p for _d, p in rows}),
        "project_files_total": len({p for _d, p in project}),
        "real_headers": len({p for _d, p in real}),
        "alias_headers": len({p for _d, p in alias}),
        "max_depth_all": max((d for d, _ in rows), default=0),
        "max_depth_project": max((d for d, _ in project), default=0),
        "real_header_list": sorted({p for _d, p in real}),
        "deepest": [{"depth": d, "file": p} for d, p in sorted(project, reverse=True)[:6]],
    }


def print_tables(out):
    c = out["meta"]["counts"]
    print("\n<!-- table: graph scale -->")
    print("| 量 | 值 |")
    print("|---|---|")
    for k in ("nodes_total", "alias_headers", "project_headers", "tus",
              "edges_literal", "edges_logical", "include_directives",
              "external_headers_distinct", "external_edges_deduped",
              "thirdparty_files_touched"):
        print("| %s | %d |" % (k, c[k]))
    print("| cycles (file SCC) | %d |" % out["A_include_graph"]["cycle_count"])
    print("| not project-resolvable | %d (system, probe all_system=%s) |" % (
        out["A_include_graph"]["not_project_resolvable_count"],
        out["A_include_graph"]["system_probe"].get("all_system")))

    print("\n<!-- table: modules -->")
    print("| 模块 | 头 | TU | 直接依赖模块 | 文件边 | 头→头边 | 闭包 | 比 | 最长链 | 到 base(短/长) |")
    print("|---|---:|---:|---|---:|---:|---:|---:|---|---|")
    for m, v in out["C_per_module"]["per_module"].items():
        print("| %s | %d | %d | %s | %d | %d | %d | %.2f | %s | %s/%s |" % (
            m, v["headers"], v["tus"], ",".join(v["direct_modules"]) or "—",
            v["direct_edge_count"], v["direct_header_edges"], v["closure_size"],
            v["closure_ratio"], "→".join(v["longest_chain"]),
            v["hops_to_base_shortest"], v["hops_to_base_longest"]))

    print("\n<!-- table: redundant -->")
    print("| 模块边 | 文件边 | 头→头 | 绕行 | 独有符号 | 符号 |")
    print("|---|---:|---:|---:|---|---|")
    for r in out["C_per_module"]["redundant_edges"]:
        print("| %s→%s | %d | %d | %s | %s | %s |" % (
            r["edge"][0], r["edge"][1], r["file_edges"], r["header_edges"],
            r["alternate_path_len"], "是" if r["load_bearing"] else "否",
            ", ".join(r["symbols_only_here"][:3]) or "—"))

    print("\n<!-- table: amplification -->")
    print("| 头文件 | TU 闭包含 | 直接 include | 字面路径 | 放大 |")
    print("|---|---:|---:|---:|---:|")
    for a in out["D_amplification"]["top15"]:
        print("| %s | %d | %d | %d | %s |" % (a["header"], a["tus_reaching"],
                                              a["direct_includers"], a["direct_literal"],
                                              a["amplification"]))
    print("\n<!-- table: named -->")
    print("| 头文件 | TU | 直接 | 字面 | 放大 |")
    print("|---|---:|---:|---:|---:|")
    for k, v in out["D_amplification"]["named"].items():
        if v:
            print("| %s | %d | %d | %d | %s |" % (k, v["tus_reaching"], v["direct_includers"],
                                                  v["direct_literal"], v["amplification"]))

    print("\n<!-- table: tu coverage -->")
    print("| TU | 闭包头 / %d | 比 | 深度 |" % out["B_per_file"]["denominator_project_headers"])
    print("|---|---:|---:|---:|")
    for t, n, r, d in out["B_per_file"]["tu_table"][:8]:
        print("| %s | %d | %.3f | %d |" % (t, n, r, d))

    g = out.get("G_compiler", {})
    if "trace_include_lines" in g:
        print("\n<!-- table: compiler -->")
        print("| 量 | g++ -H | 静态闭包 |")
        print("|---|---:|---:|")
        print("| 项目头（真实） | %d | %d |" % (g["real_headers"], g["static_closure_headers"]))
        print("| 别名头 | %d | %d |" % (g["alias_headers"],
                                        out["B_per_file"]["files"][g["tu"]]["alias_nodes_in_closure"]))
        print("| 深度 | %d（项目）/ %d（全部） | %d |" % (
            g["max_depth_project"], g["max_depth_all"],
            out["B_per_file"]["files"][g["tu"]]["depth_to_leaf"]))
        print("| 预处理文件数 | %d | %d |" % (g["unique_files"], g["static_closure_all"]))
        print("| 与静态闭包一致 | %s | — |" % g["static_matches_compiler"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--compiler", action="store_true", help="run g++ -H on the heaviest TU")
    ap.add_argument("--emit-tables", action="store_true", help="print markdown tables")
    ap.add_argument("--json", default="audit/reaudit/chains.json")
    args = ap.parse_args()
    try:                                  # make the tables readable when piped to a file
        sys.stdout.reconfigure(encoding="utf-8")
    except (AttributeError, ValueError):
        pass

    repo = Repo()
    g = Graph(repo)
    fm = g.forward_map()
    succ = g.logical_succ()
    nodes = sorted(repo.kind)
    logical = [n for n in nodes if not n.startswith(INC + "/")]
    headers = [n for n in logical if repo.kind[n] == "header"]
    tus = [n for n in logical if repo.kind[n] == "source"]
    closures = {n: reach(succ, n) for n in logical}
    memo = {}
    lit_edges = sum(len(v) for v in g.edges.values())
    log_edges = sum(len(v) for v in succ.values())

    out = {"meta": {
        "repo_root": posix(ROOT),
        "script": "audit/reaudit/chain_graph_metrics.py",
        "python": sys.version.split()[0],
        "counts": {
            "nodes_total": len(nodes), "alias_headers": len(fm),
            "logical_nodes": len(logical), "project_headers": len(headers),
            "tus": len(tus), "edges_literal": lit_edges, "edges_logical": log_edges,
            "include_directives": g.raw, "duplicate_project_edges": g.dup,
            "external_headers_distinct": len(g.external),
            "external_raw_include_lines": g.external_raw,
            "external_edges_deduped": sum(len(v) for v in g.external.values()),
            "thirdparty_files_touched": len(g.thirdparty),
        },
        "counts_by_module": {m: {"headers": sum(1 for n in headers if repo.module[n] == m),
                                 "tus": sum(1 for n in tus if repo.module[n] == m)}
                             for m in CORE_MODULES + ["cli"]},
    }}

    # A ---------------------------------------------------------------
    cyc = scc(succ, logical)
    unresolved = sorted({c for _u, _l, c in g.missing})
    quoted = [(u, info["spelling"]) for u, outs in g.edges.items() for info in outs.values()
              if not info["angled"]]
    relative = [(u, s) for u, s in quoted if s.startswith(".")]
    out["A_include_graph"] = {
        "quoted_edges": len(quoted), "relative_edges": len(relative),
        "relative_spellings": sorted({s for _u, s in relative})[:5],
        "nodes": len(nodes), "logical_nodes": len(logical),
        "edges_literal": lit_edges, "edges_logical": log_edges,
        "cycles": cyc, "cycle_count": len(cyc), "is_dag": not cyc,
        "not_project_resolvable": unresolved,
        "not_project_resolvable_count": len(unresolved),
        "system_probe": system_probe(unresolved),
        "non_project_include_lines": g.external_raw,
        "external_edges_after_dedup": sum(len(v) for v in g.external.values()),
        "thirdparty_edge_count": sum(len(v) for v in g.thirdparty.values()),
        "thirdparty_resolved": {k: sorted(v) for k, v in sorted(g.thirdparty.items())},
        "tbb_rule": "<oneapi/tbb/x> canonicalises to <tbb/x>: one edge per file",
    }

    # B ---------------------------------------------------------------
    per_file = {}
    for n in logical:
        per_file[n] = {"module": repo.module[n], "kind": repo.kind[n],
                       "out_degree": len(succ.get(n, {})),
                       "closure_size": len(closures[n]),
                       "depth_to_leaf": depth_to_leaf(succ, n, memo)}
    denom = len(headers)
    lit_closures = {n: reach(g.edges, n) for n in logical}
    tu_rows = []
    for t in tus:
        h = [x for x in closures[t] if repo.kind[x] == "header"]
        per_file[t]["closure_headers"] = len(h)
        per_file[t]["closure_header_ratio"] = round(len(h) / denom, 3)
        per_file[t]["closure_all_literal"] = len(lit_closures[t])
        per_file[t]["alias_nodes_in_closure"] = len(
            [x for x in lit_closures[t] if x.startswith(INC + "/")])
        per_file[t]["longest_chain"] = longest_path(succ, t)
        tu_rows.append((t, len(h), round(len(h) / denom, 3), per_file[t]["depth_to_leaf"]))
    tu_rows.sort(key=lambda r: -r[1])
    out["B_per_file"] = {
        "denominator_project_headers": denom,
        "tu_over_70pct": [r for r in tu_rows if r[2] > 0.7],
        "tu_over_50pct": [r for r in tu_rows if 0.5 < r[2] <= 0.7],
        "tu_table": tu_rows,
        "max_depth": max(v["depth_to_leaf"] for v in per_file.values()),
        "depth_histogram": {str(d): sum(1 for v in per_file.values() if v["depth_to_leaf"] == d)
                            for d in range(0, max(v["depth_to_leaf"] for v in per_file.values()) + 1)},
        "top_out_degree": sorted(((n, v["out_degree"]) for n, v in per_file.items()),
                                 key=lambda x: -x[1])[:10],
        "deepest_chain": max((per_file[t]["longest_chain"] for t in tus), key=len),
        "alias_nodes_total_in_closure": sum(per_file[t]["alias_nodes_in_closure"] for t in tus),
        "files": per_file,
    }

    # C ---------------------------------------------------------------
    mods = CORE_MODULES + ["cli"]
    mg, mg_hdr, mfiles = (defaultdict(lambda: defaultdict(int)),
                          defaultdict(lambda: defaultdict(int)),
                          defaultdict(list))
    for u in logical:
        for v, info in succ.get(u, {}).items():
            a, b = repo.module[u], repo.module[v]
            if a == b or "fwd" in (a, b):
                continue
            mg[a][b] += 1
            mfiles[(a, b)].append((u, v, info["line"], info["hops"], info["via"]))
            if repo.kind[u] == "header":
                mg_hdr[a][b] += 1

    mclosure = {a: sorted(reach(mg, a)) for a in mods}

    # header fan-in across module boundaries (compare: ARCHITECTURE.md "27")
    inbound = defaultdict(set)
    for u in logical:
        for v in succ.get(u, {}):
            if repo.kind[v] == "header" and repo.module[u] != repo.module[v]:
                inbound[v].add(repo.module[u])
    multi_module = {h: sorted(m) for h, m in sorted(inbound.items()) if len(m) >= 2}
    inbound_own = defaultdict(set)      # same count but crediting the owning module too
    for u in logical:
        for v in succ.get(u, {}):
            if repo.kind[v] == "header":
                inbound_own[v].add(repo.module[u])
    multi_module_own = {h: sorted(m) for h, m in sorted(inbound_own.items()) if len(m) >= 2}

    def longest_chain(a, path=()):
        best = [a]
        for b in mg.get(a, {}):
            if b in path or b == a:
                continue
            cand = [a] + longest_chain(b, path + (a,))
            if len(cand) > len(best):
                best = cand
        return best

    def hops_to(a, target, longest=False, skip=None):
        if a == target:
            return 0
        paths, dq = [], deque([(a, [a])])
        while dq:
            u, path = dq.popleft()
            for v in mg.get(u, {}):
                if v in path or (skip and (u, v) == skip):
                    continue
                if v == target:
                    paths.append(len(path))
                    continue
                dq.append((v, path + [v]))
        if not paths:
            return None
        return max(paths) if longest else min(paths)

    rank = {m: i for i, m in enumerate(LAYER_ORDER)}
    per_module = {}
    for m in mods:
        direct = sorted(mg.get(m, {}))
        chain = longest_chain(m)
        per_module[m] = {
            "headers": sum(1 for n in headers if repo.module[n] == m),
            "tus": sum(1 for n in tus if repo.module[n] == m),
            "direct_modules": direct,
            "direct_edge_count": sum(mg[m].values()),
            "direct_header_edges": sum(mg_hdr[m].values()),
            "closure_modules": mclosure[m], "closure_size": len(mclosure[m]),
            "closure_ratio": round(len(mclosure[m]) / (len(mods) - 1), 3),
            "longest_chain": chain, "longest_chain_len": len(chain),
            "hops_to_base_shortest": hops_to(m, "base"),
            "hops_to_base_longest": hops_to(m, "base", longest=True),
            "backward_edges": [(m, b, mg[m][b]) for b in direct if rank.get(b, 99) > rank.get(m, 99)],
        }

    def adjudicate(u, v):
        tgt = declared_types(repo.text[v])
        body = strip_code(repo.text[u])
        used = sorted(n for n in tgt if re.search(r'\b%s\b' % re.escape(n), body))
        elsewhere = set()
        for h in closures.get(u, ()):
            if h == v or repo.kind[h] != "header":
                continue
            elsewhere |= declared_types(repo.text[h])
        return {"from": u, "to": v, "declared": len(tgt), "used": used,
                "used_count": len(used),
                "only_reachable_here": [s for s in used if s not in elsewhere]}

    redundant = []
    for (a, b), insts in sorted(mfiles.items()):
        if b not in reach(mg, a, skip_edge=(a, b)):
            continue
        adj = [adjudicate(u, v) for (u, v, _l, _h, _v) in insts]
        redundant.append({
            "edge": [a, b], "file_edges": len(insts),
            "header_edges": mg_hdr[a].get(b, 0),
            "alternate_path_len": hops_to(a, b, skip=(a, b)),
            "instances": adj,
            "load_bearing": any(x["only_reachable_here"] for x in adj),
            "symbols_only_here": sorted({s for x in adj for s in x["only_reachable_here"]}),
        })
    out["C_per_module"] = {
        "module_graph_edges": {"%s->%s" % (a, b): n for a in sorted(mg) for b, n in sorted(mg[a].items())},
        "module_graph_header_edges": {"%s->%s" % (a, b): n for a in sorted(mg_hdr) for b, n in sorted(mg_hdr[a].items())},
        "module_graph_edge_count": sum(sum(d.values()) for d in mg.values()),
        "module_graph_header_edge_count": sum(sum(d.values()) for d in mg_hdr.values()),
        "per_module": per_module,
        "redundant_edges": redundant, "redundant_count": len(redundant),
        "redundant_load_bearing": sum(1 for r in redundant if r["load_bearing"]),
        "redundant_path_only": sum(1 for r in redundant if not r["load_bearing"]),
        "headers_inbound_from_2plus_modules": len(multi_module),
        "multi_module_headers": multi_module,
        "headers_inbound_from_2plus_modules_incl_own": len(multi_module_own),
        "layer_order": LAYER_ORDER,
        "backward_edge_total": sum(len(v["backward_edges"]) for v in per_module.values()),
    }

    # D ---------------------------------------------------------------
    direct_alias, direct_literal = defaultdict(set), defaultdict(set)
    for u, outs in g.edges.items():
        for v in outs:
            if v in fm:
                direct_alias[v].add(u)
                direct_alias[fm[v]].add(u)
            else:
                direct_alias[v].add(u)
                direct_literal[v].add(u)
    amp = []
    for h in headers + [n for n in nodes if n.startswith(INC + "/")]:
        n_tu = sum(1 for t in tus if h in closures[t])
        da = len(direct_alias.get(h, ()))
        amp.append({"header": h, "module": repo.module[h], "tus_reaching": n_tu,
                    "direct_includers": da, "direct_literal": len(direct_literal.get(h, ())),
                    "amplification": round(n_tu / da, 2) if da else None})
    amp.sort(key=lambda x: (-x["tus_reaching"], -x["direct_includers"]))
    named = ["src/core/base/vector3.h", "src/core/base/logging.h",
             "src/core/geom/surfacemesh.h", "src/core/cover/budgetcalibration.h",
             "src/core/extract/extractionoptions.h"]
    vals = sorted(a["amplification"] for a in amp if a["amplification"] is not None)
    out["D_amplification"] = {
        "top15": amp[:15],
        "named": {n: next((a for a in amp if a["header"] == n), None) for n in named},
        "reaching_all_tus": [a["header"] for a in amp if a["tus_reaching"] == len(tus)],
        "median": vals[len(vals) // 2] if vals else None,
    }

    # E ---------------------------------------------------------------
    alias_edges = sum(1 for u, outs in g.edges.items() for v in outs if v.startswith(INC + "/"))
    alias_by_module = {m: sum(1 for u, outs in g.edges.items() for v in outs
                              if v.startswith(INC + "/") and repo.module[u] == m)
                       for m in CORE_MODULES + ["cli"]}
    internal = [n for n in headers if n.endswith("_internal.h")]
    internal_users = {}
    for h in internal:
        users = sorted(u for u, outs in g.edges.items() if h in outs)
        own = repo.module[h]
        internal_users[h] = {"module": own, "users": users,
                             "foreign_users": [u for u in users if repo.module[u] != own],
                             "tu_users": [u for u in users if repo.kind[u] == "source"]}
    misplaced = {}
    for h in ["src/core/extract/extractionoptions.h", "src/core/cover/budgetcalibration.h"]:
        users = sorted(u for u, outs in g.edges.items() if h in outs)
        misplaced[h] = {"own_module": repo.module[h], "direct_users": users,
                        "user_modules": sorted({repo.module[u] for u in users}),
                        "public_alias": [k for k, v in fm.items() if v == h],
                        "tus_reaching": sum(1 for t in tus if h in closures[t])}
    agg = INC + "/AutoRemesher"
    agg_target = fm.get(agg)
    agg_closure = closures.get(agg_target, set())
    alias_rel = {"self_module": 0, "cross_module": 0}
    for u, outs in g.edges.items():
        for v in outs:
            if v not in fm:
                continue
            if repo.module[u] == repo.module[fm[v]]:
                alias_rel["self_module"] += 1
            else:
                alias_rel["cross_module"] += 1
    out["E_decoupling_artefacts"] = {
        "forwarding": {"count": len(fm), "alias_edges": alias_edges, "alias_relation": alias_rel,
                       "hops_per_public_include": 2, "extra_hops": alias_edges,
                       "alias_uses_by_module": alias_by_module,
                       "per_alias": dict(sorted(fm.items()))},
        "internal_headers": internal_users, "internal_header_count": len(internal),
        "internal_foreign_users": sum(len(v["foreign_users"]) for v in internal_users.values()),
        "misplaced_contracts": misplaced,
        "aggregate_header": {
            "node": agg, "target": agg_target,
            "closure_project_headers": len([x for x in agg_closure if repo.kind[x] == "header"]),
            "closure_all_files": len(agg_closure),
            "closure_modules": sorted({repo.module[x] for x in agg_closure}),
            "direct_includers": sorted(direct_alias.get(agg_target, ())),
        },
    }

    # F ---------------------------------------------------------------
    crossing = sum(sum(d.values()) for d in mg.values())
    intra = sum(1 for u in logical for v in succ.get(u, {}) if repo.module[u] == repo.module[v])
    out["F_merged_baseline"] = {
        "cross_module_edges": crossing,
        "cross_module_header_edges": sum(sum(d.values()) for d in mg_hdr.values()),
        "intra_module_edges": intra,
        "cross_share": round(crossing / (crossing + intra), 3),
        "edges_removed_by_merge": crossing,
        "module_pairs": len({(a, b) for a in mg for b in mg[a]}),
        "module_chain_today": max(v["longest_chain_len"] for v in per_module.values()),
        "module_chain_merged": 1,
        "mean_module_closure_today": round(sum(v["closure_size"] for v in per_module.values()) / len(per_module), 2),
        "mean_module_closure_merged": 0,
        "file_edges_today": log_edges, "file_edges_merged": log_edges,
        "tu_include_count_today": sum(per_file[t]["closure_size"] for t in tus),
        "tu_include_count_merged": sum(per_file[t]["closure_size"] for t in tus),
        "extra_hop_layer": {"alias_files": len(fm), "alias_edges": alias_edges},
    }

    # G ---------------------------------------------------------------
    if args.compiler:
        heavy = max(tus, key=lambda t: len([x for x in closures[t] if repo.kind[x] == "header"]))
        out["G_compiler"] = compile_probe(repo, heavy, "audit/reaudit/chain-probe")
        static = sorted(x for x in closures[heavy] if repo.kind[x] == "header")
        out["G_compiler"]["static_closure_headers"] = len(static)
        out["G_compiler"]["static_closure_all"] = len(closures[heavy])
        out["G_compiler"]["static_vs_compiler_headers"] = {
            "only_static": sorted(set(static) - set(out["G_compiler"]["real_header_list"])),
            "only_compiler": sorted(set(out["G_compiler"]["real_header_list"]) - set(static)),
        }
        out["G_compiler"]["static_matches_compiler"] = (
            not out["G_compiler"]["static_vs_compiler_headers"]["only_static"]
            and not out["G_compiler"]["static_vs_compiler_headers"]["only_compiler"])
    else:
        out["G_compiler"] = {"skipped": "run with --compiler"}

    if args.emit_tables:
        print_tables(out)

    path = os.path.join(ROOT, args.json)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(out, fh, indent=1)
    print("wrote %s" % args.json)

    # console ---------------------------------------------------------
    print("\n== counts ==")
    print(json.dumps(out["meta"]["counts"], indent=1))
    print("\n== A == cycles=%d dag=%s unresolved=%d all_system=%s" % (
        len(cyc), not cyc, len(unresolved),
        out["A_include_graph"]["system_probe"].get("all_system")))
    print("\n== B: max depth %d, histogram %s" % (
        out["B_per_file"]["max_depth"], out["B_per_file"]["depth_histogram"]))
    print("   deepest chain:", " -> ".join(out["B_per_file"]["deepest_chain"]))
    print("   alias nodes summed over TU closures:", out["B_per_file"]["alias_nodes_total_in_closure"])
    print("\n== C: module edges ==")
    for a in sorted(mg):
        print("   %-8s %s" % (a, ", ".join("%s(%d/%dh)" % (b, mg[a][b], mg_hdr[a].get(b, 0))
                                          for b in sorted(mg[a]))))
    print("   total cross=%d header=%d backward=%d" % (
        out["C_per_module"]["module_graph_edge_count"],
        out["C_per_module"]["module_graph_header_edge_count"],
        out["C_per_module"]["backward_edge_total"]))
    print("\n== C: redundant %d (load-bearing %d / path-only %d) ==" % (
        out["C_per_module"]["redundant_count"], out["C_per_module"]["redundant_load_bearing"],
        out["C_per_module"]["redundant_path_only"]))
    for r in redundant:
        print("   %-18s f=%d h=%d alt=%s lb=%s %s" % (
            "%s->%s" % tuple(r["edge"]), r["file_edges"], r["header_edges"],
            r["alternate_path_len"], r["load_bearing"], r["symbols_only_here"][:3]))
    print("\n== D: top 10 ==")
    for a in amp[:10]:
        print("   %-46s tus=%2d direct=%2d lit=%2d amp=%s" % (
            a["header"], a["tus_reaching"], a["direct_includers"], a["direct_literal"],
            a["amplification"]))
    print("\n== E == aliases=%d alias_edges=%d rel=%s by_module=%s internal=%d foreign=%d" % (
        len(fm), alias_edges, alias_rel, alias_by_module, len(internal),
        out["E_decoupling_artefacts"]["internal_foreign_users"]))
    print("   headers inbound from >=2 modules: %d" % len(multi_module))
    for h, v in misplaced.items():
        print("   %-44s own=%s users=%s modules=%s tus=%d" % (
            h, v["own_module"], v["direct_users"], v["user_modules"], v["tus_reaching"]))
    print("   aggregate: headers=%d files=%d modules=%s" % (
        out["E_decoupling_artefacts"]["aggregate_header"]["closure_project_headers"],
        out["E_decoupling_artefacts"]["aggregate_header"]["closure_all_files"],
        out["E_decoupling_artefacts"]["aggregate_header"]["closure_modules"]))
    print("\n== F ==")
    print(json.dumps(out["F_merged_baseline"], indent=1))
    if args.compiler:
        gc = dict(out["G_compiler"])
        gc.pop("real_header_list", None)
        print("\n== G ==")
        print(json.dumps(gc, indent=1))


if __name__ == "__main__":
    main()
