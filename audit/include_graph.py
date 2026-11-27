
import os, re, sys, json, collections

ROOT = r"E:/AI/autoremesher"
MODULES = ["base","geom","numeric","field","cover","param","extract","pipeline"]
LAYER = {m:i for i,m in enumerate(MODULES)}
INC = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')

# forwarder map: include/AutoRemesher/X -> basename of target header
fwd = {}
incdir = os.path.join(ROOT, "include", "AutoRemesher")
for name in os.listdir(incdir):
    with open(os.path.join(incdir, name), encoding="utf-8", errors="replace") as f:
        for line in f:
            m = INC.match(line)
            if m:
                fwd[name] = os.path.basename(m.group(1)); break

# file -> module
filemod = {}
for m in MODULES:
    d = os.path.join(ROOT, "src", "core", m)
    for n in os.listdir(d):
        if n.endswith((".h",".cpp")):
            filemod.setdefault(n, m)
for n in os.listdir(os.path.join(ROOT,"src","cli")):
    if n.endswith((".h",".cpp")): filemod.setdefault(n, "cli")

def resolve_fwd(name, seen=None):
    seen = seen or set()
    if name in seen: return None
    seen.add(name)
    t = fwd.get(name)
    if t is None: return None
    if t in filemod: return t
    return resolve_fwd(t, seen)

edges = collections.defaultdict(set)   # module -> set(module)
fileedges = []                          # (includer_file, includer_mod, included_file, included_mod)
unresolved = []
for base, dirs, names in os.walk(os.path.join(ROOT,"src")):
    for n in sorted(names):
        if not n.endswith((".h",".cpp")): continue
        p = os.path.join(base, n)
        loc = os.path.relpath(p, ROOT).replace("\\","/")
        inc_mod = filemod.get(n, "?")
        with open(p, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = INC.match(line)
                if not m: continue
                h = m.group(1)
                tgt = None
                if h.startswith("AutoRemesher/"):
                    tgt = resolve_fwd(h.split("/",1)[1])
                elif h.startswith("core/"):
                    parts = h.split("/")
                    if len(parts)==3 and parts[1] in LAYER: tgt = parts[2]
                if tgt:
                    tgt_mod = filemod.get(tgt, "?")
                    edges[inc_mod].add(tgt_mod)
                    fileedges.append((loc, tgt, inc_mod, tgt_mod))

print("== module-level edges (includer -> included) ==")
for a in MODULES + ["cli"]:
    if a in edges:
        print("  %-9s -> %s" % (a, ", ".join(sorted(edges[a]))))

# upward edges (violations) - should be none
up = [(f,t,a,b) for (f,t,a,b) in fileedges if a in LAYER and b in LAYER and LAYER[b] > LAYER[a]]
print("\n== upward edges (R2 violations) ==", len(up))
for e in up[:20]: print("  ", e)

# same-module sharing: how many distinct files include the *_internal.h
print("\n== internal header fan-in ==")
fan = collections.Counter()
fansrc = collections.defaultdict(list)
for (f,t,a,b) in fileedges:
    if "_internal.h" in t:
        fan[t]+=1; fansrc[t].append(f)
for h,c in fan.most_common():
    print("  %-40s %d  <- %s" % (h, c, ", ".join(fansrc[h])))

# count of cross-module include edges per module
print("\n== per-file fan-out (top 15) ==")
fo = collections.Counter()
for (f,t,a,b) in fileedges: fo[f]+=1
for f,c in fo.most_common(15): print("  %-52s %d" % (f,c))

# how many core headers does cli include
cli_inc = sorted(set(t for (f,t,a,b) in fileedges if a=="cli"))
print("\n== CLI directly includes %d distinct core cannot-exclude headers ==" % len(cli_inc))
print("  ", ", ".join(cli_inc))

# total distinct file edges
print("\n total distinct file edges:", len(set((f,t) for (f,t,a,b) in fileedges)))
json.dump({"fileedges": sorted(set((f,t,a,b) for (f,t,a,b) in fileedges))}, open(os.path.join(ROOT,"audit","include_edges.json"),"w"), indent=1)
print()
print("== module edge summary ==")
semantic = [(a, sorted(b - {"base"})) for a, b in sorted(edges.items())]
pairs = [(a, c) for a, cs in edges.items() for c in cs if c != a]
print("  total directed module edges (incl. self, incl. base):", len(pairs))
to_base = [p for p in pairs if p[1] == "base"]
print("  edges into base (type layer):", len(to_base))
between = sorted(p for p in pairs if p[1] not in ("base",) and p[1] != p[0])
print("  edges between non-base modules:", len(between))
for a, b in between:
    print("    %-9s -> %s" % (a, b))
