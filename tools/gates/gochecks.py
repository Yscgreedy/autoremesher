#!/usr/bin/env python3
"""Go GUI gate: formatting, JS syntax, vet and race tests (manifest id "gui").

Four checks, run in gui/, in this order, stopping at the first failure:

  1  gofmt -l .             must print nothing.  Every listed file is a formatting
                            diff that "gofmt -w" would rewrite.  clang-format is
                            gated in development.yml, but nothing did this for Go,
                            so a gofmt regression was invisible to every gate.
  2  node --check web/*.js  every hand-written browser script must parse. No
                            bundler or transpiler sits between source and browser,
                            so this check is the build. Missing node is a local SKIP
                            with a notice; in CI it is an error, so a runner without Node
                            cannot pass green. gates.yml installs
                            Node explicitly.
  3  go vet ./...           the analysed half of the build; a failure here means
                            the GUI compiles into a defect.
  4  go test ./... -race    the race detector belongs to the gate, not to the
                            workflow: .github/workflows/gates.yml ran the bare
                            "go test ./..." step, so a data race in the job stream
                            reader passed CI (P2-REFACTOR-PLAN.md F12).

Why a script and not bare "run:" steps: a gate registered in
tools/gates/manifest.json is selected by "run.py --profile ci --runner python", so
deleting or narrowing it fails --check-coverage instead of quietly shrinking CI
(tools/gates/README.md, P0-4).  Bare steps cannot fail that way once written as prose.

No options: the gate runs the same checks locally and in CI, so there is no
"--no-race" switch that could make a red build look green.

Usage
    python tools/gates/gochecks.py

Exit codes: 0 all checks passed, 1 a check failed (the failing step is named), 2 the
Go toolchain or gui/ is missing, or node is missing in CI.
"""

import glob
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
GUI = os.path.join(ROOT, "gui")


def say(message):
    sys.stdout.write(message + "\n")
    sys.stdout.flush()


def fail(message):
    sys.stderr.write(message + "\n")
    sys.stderr.flush()


def in_ci():
    """True under CI, where a missing node must not be skipped."""
    ci = os.environ.get("CI", "").strip().lower()
    actions = os.environ.get("GITHUB_ACTIONS", "").strip().lower()
    return ci in ("1", "true", "yes") or actions in ("1", "true")


def find_gofmt(go):
    """gofmt is a sibling of go in GOROOT/bin; PATH usually has it, GOROOT always does."""
    found = shutil.which("gofmt")
    if found:
        return found
    finished = subprocess.run([go, "env", "GOROOT"], capture_output=True, text=True,
                              encoding="utf-8", errors="replace")
    root = (finished.stdout or "").strip()
    if not root:
        return None
    candidate = os.path.join(root, "bin", "gofmt" + (".exe" if os.name == "nt" else ""))
    return candidate if os.path.isfile(candidate) else None


def step_gofmt(gofmt):
    """Clean stdout is the pass condition: any path in it is a file gofmt would rewrite."""
    finished = subprocess.run([gofmt, "-l", "."], cwd=GUI, capture_output=True, text=True,
                              encoding="utf-8", errors="replace")
    listed = [line for line in (finished.stdout or "").splitlines() if line.strip()]
    if finished.returncode != 0:
        fail("gochecks: gofmt -l . exited %d" % finished.returncode)
        for line in (finished.stderr or "").splitlines():
            fail("  " + line)
        return finished.returncode
    if listed:
        say("gochecks: needs gofmt -w:")
        for line in listed:
            shown = line.strip()
            say("  gui/" + (shown[2:] if shown.startswith("./") else shown))
        fail("gochecks: %d file(s) need gofmt -w (run it in gui/)" % len(listed))
        return 1
    return 0


def step_node(node):
    """node --check every web script; any syntax error fails the step."""
    scripts = sorted(glob.glob(os.path.join(GUI, "web", "*.js")))
    if not scripts:
        fail("gochecks: no web/*.js files under gui/ to syntax-check")
        return 1
    failed = 0
    for script in scripts:
        rel = os.path.relpath(script, GUI).replace(os.sep, "/")
        finished = subprocess.run([node, "--check", rel], cwd=GUI, capture_output=True,
                                  text=True, encoding="utf-8", errors="replace")
        if finished.returncode != 0:
            failed += 1
            fail("gochecks: node --check %s exited %d" % (rel, finished.returncode))
            for line in (finished.stderr or "").splitlines():
                fail("  " + line)
    if failed:
        fail("gochecks: %d web script(s) failed node --check" % failed)
        return 1
    return 0


def step_passthrough(argv):
    """vet and test stream their own output: run.py forwards a gate's stdout unchanged."""
    return subprocess.run(argv, cwd=GUI).returncode


def main(argv):
    if argv:
        fail("gochecks: takes no arguments (the gate is fixed); got: %s" % " ".join(argv))
        return 2
    if not os.path.isdir(GUI):
        fail("gochecks: no gui/ directory under %s" % ROOT)
        return 2
    go = shutil.which("go")
    if not go:
        fail("gochecks: go is not on PATH (the manifest's requires: [\"python\", \"go\"] "
             "should have reported SKIP instead)")
        return 2
    gofmt = find_gofmt(go)
    if not gofmt:
        fail("gochecks: gofmt is neither on PATH nor in $(go env GOROOT)/bin")
        return 2

    steps = [("gofmt -l .", lambda: step_gofmt(gofmt))]
    node = shutil.which("node")
    if node:
        steps.append(("node --check web/*.js", lambda: step_node(node)))
    elif in_ci():
        fail("gochecks: node is not on PATH in CI; the JS syntax check cannot be skipped")
        return 2
    else:
        say("gochecks: SKIP node --check web/*.js (node is not on PATH; install Node.js)")
    steps.extend([
        ("go vet ./...", lambda: step_passthrough([go, "vet", "./..."])),
        ("go test ./... -race", lambda: step_passthrough([go, "test", "./...", "-race"])),
    ])
    for index, (label, run) in enumerate(steps, 1):
        say("gochecks: %d/%d %s  (cwd gui/)" % (index, len(steps), label))
        code = run()
        if code != 0:
            fail("gochecks: FAIL at step %d/%d: %s exited %d"
                 % (index, len(steps), label, code))
            return 1
    say("gochecks: PASS %d/%d" % (len(steps), len(steps)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
