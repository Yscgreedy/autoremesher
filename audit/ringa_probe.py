
import json, os, subprocess, tempfile, sys
sys.path.insert(0, "tools")
import importlib.util
spec = importlib.util.spec_from_file_location("smoke_cli", "tools/smoke_cli.py")
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")

rows = []
with tempfile.TemporaryDirectory() as ws:
    model = os.path.join(ws, "sphere.obj")
    m.write_sphere(model)
    for target in (500, 1000, 2000, 4000, 8000):
        out = os.path.join(ws, "o%d.obj" % target)
        proc = subprocess.run([BIN, "--input", model, "--output", out, "--target-quads", str(target),
                               "--exact-target-quads", "--json", "--quiet"],
                              capture_output=True, text=True)
        ev = [json.loads(l) for l in proc.stdout.splitlines() if l.strip()]
        r = [e for e in ev if e.get("type") == "result"][0]
        b = r.get("budgetSolve") or {}
        old = r.get("budget") or {}
        rows.append({
            "target": target,
            "requested": b.get("requested"),
            "predicted": b.get("predicted"),
            "actual": b.get("actual"),
            "errPct": round(b.get("errorPct", 0.0), 2),
            "assumed": b.get("efficiency"),
            "measured": round(b.get("measuredEfficiency", 0.0), 4),
            "attempts": len(b.get("attempts") or []),
            "diverged": b.get("diverged"),
            "faces": (r.get("topology") or {}).get("output", {}).get("faces"),
            "oldErr": old.get("error"),
        })

print("%-7s %-9s %-9s %-7s %-8s %-9s %-8s %-6s %s" %
      ("target", "predicted", "actual", "err%", "measured", "assumed", "attempts", "faces", "diverged"))
for r in rows:
    print("%-7s %-9s %-9s %-7s %-8s %-9s %-8s %-6s %s" %
          (r["target"], r["predicted"], r["actual"], r["errPct"], r["measured"],
           r["assumed"], r["attempts"], r["faces"], r["diverged"]))
with open("audit/ringa_matrix.json", "w", encoding="utf-8") as fh:
    json.dump(rows, fh, indent=1)
