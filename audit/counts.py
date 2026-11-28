
import re, os, json
ROOT = r"E:/AI/autoremesher"
def read(p):
    return open(os.path.join(ROOT,p), encoding="utf-8", errors="replace").read()

ar = read("src/core/pipeline/autoremesher.h")
setters = re.findall(r'\bvoid\s+(set\w+)\s*\(', ar)
mems = re.findall(r'\bm_[A-Za-z0-9_]+\b', ar)
uniq_mems = sorted(set(mems))
print("autoremesher.h: setters=%d, unique m_ members=%d" % (len(setters), len(uniq_mems)))
print("  setters:", ", ".join(sorted(set(setters))))

cli = read("src/cli/cli_internal.h")
m = re.search(r'struct Options\s*\{(.*?)\n\};', cli, re.S)
opts = re.findall(r'^\s{4}(?:std::)?[A-Za-z_][A-Za-z0-9_:<>, ]*\s+([a-zA-Z_][A-Za-z0-9_]*)\s*(?:=|;)', m.group(1), re.M) if m else []
print("\ncli Options fields: %d" % len(opts))
print("  ", ", ".join(opts))

args = read("src/cli/cli_args.cpp")
flags = sorted(set(re.findall(r'"(?:--)[a-z0-9\-]+"', args)))
print("\ncli_args.cpp distinct --flag string literals: %d" % len(flags))

contract = json.load(open(os.path.join(ROOT,"docs/cli-contract.json"), encoding="utf-8"))
def keys(o, out, prefix=""):
    if isinstance(o, dict):
        for k,v in o.items():
            out.append(prefix+k)
            keys(v, out, prefix+k+".")
    elif isinstance(o, list) and o and isinstance(o[0], dict):
        keys(o[0], out, prefix+"[0].")
    return out
print("\ncli-contract.json top keys:", list(contract.keys()))
allk = keys(contract, [])
print("  total keys:", len(allk))

bench = read("bench/main.cpp")
print("\nbench/main.cpp: set calls =", len(re.findall(r'\bset[A-Z]\w+\s*\(', bench)))
print("bench includes core internals:", len(re.findall(r'#\s*include\s*[<"]core/', bench)))
