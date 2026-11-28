
import json, os, subprocess
import importlib.util
spec = importlib.util.spec_from_file_location("s", "tools/smoke_cli.py")
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")
ws = "build/_eqprobe"
model = os.path.join(ws, "s.obj")
m.write_sphere(model)

print("%-12s %-9s %-9s %-9s %-8s %-7s" % ("adaptivity", "predicted", "actual", "err%", "measured", "att."))
for adaptivity in (0.0, 0.5, 1.0):
    out = os.path.join(ws, "ad_%s.obj" % adaptivity)
    proc = subprocess.run([BIN, "--input", model, "--output", out, "--target-quads", "2000",
                           "--exact-target-quads", "--adaptivity", str(adaptivity),
                           "--json", "--quiet"], capture_output=True, text=True)
    ev = [json.loads(l) for l in proc.stdout.splitlines() if l.strip()]
    r = [e for e in ev if e.get("type") == "result"][0]
    b = r.get("budgetSolve") or {}
    print("%-12s %-9s %-9s %-9s %-8s %-7s" % (
        adaptivity, b.get("predicted"), b.get("actual"), round(b.get("errorPct", 0), 2),
        round(b.get("measuredEfficiency", 0), 4), len(b.get("attempts") or [])))
