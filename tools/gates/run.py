#!/usr/bin/env python3
"""Single entry point for the registered gates (P0-4, tools/gates/manifest.json).

The registry is the source of truth for three questions that used to have no answer:

  * which gates exist, what each one protects (FR-1..FR-10, see manifest.json
    "fr_legend"; the matrix and its method live in audit/), and whether it runs
    locally, in CI, or nowhere;
  * which gate scripts are actually executed by .github/workflows/gates.yml
    (--check-coverage: a ci=true gate that no run.py invocation selects is a
    silently deleted gate, which is exactly the failure P0-4 exists to stop);
  * in which order they run, and what the first failure was.

This file is orchestration only.  It never parses a gate's output, never
rewrites a command line, and never changes an exit code: the child's stdout and
stderr are inherited (byte-identical, live), and on failure its exit code is
printed and forwarded as-is.

Usage
    python tools/gates/run.py --list
    python tools/gates/run.py --gate structure          # one gate, passthrough
    python tools/gates/run.py --profile ci --runner python
    python tools/gates/run.py --profile local --asset MODEL.obj
    python tools/gates/run.py --check-coverage
    python tools/gates/run.py --profile ci --strict --json build/gates.json

Placeholders in a manifest "cmd": {bin} {asset} {out} {root} {python}.  Defaults:
{bin} = build/cli/dist/autoremesher.exe, {out} = build/gates-tmp, {asset} = none
(pass --asset PATH or set AR_ASSET -- a gate that needs it is reported SKIP, not
as a pass).  A standalone {bin_args} forwards --bin PATH only when supplied.

Statuses: pass, fail, skip (a declared requirement is not available: no binary, no
asset, no cmake), known_failure (requirement listed in the gate's "known_missing"
-- local numpy, for example; it is never reported as a pass), and, with --strict,
skip/known_failure turn the run red.

Exit codes: 0 all selected gates passed (skips allowed unless --strict), 1 a gate
failed, or --check-coverage found a ci=true gate that CI does not run, 2 usage or
manifest error.
"""

import argparse
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
MANIFEST_PATH = os.path.join(HERE, "manifest.json")
DEFAULT_BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")
DEFAULT_OUT = os.path.join("build", "gates-tmp")
WORKFLOW_DIR = os.path.join(ROOT, ".github", "workflows")
PROFILES = ("ci", "local")
RUNNERS = ("python", "binary")
RUN_PY = re.compile(r"tools/gates/run\.py")
ALLOWED_REQUIRES = ("python", "binary", "asset", "numpy", "cmake", "tbb-install",
                    "bash", "clang-format", "go")


class ManifestError(Exception):
    pass


# --------------------------------------------------------------------- manifest


def load_manifest():
    if not os.path.isfile(MANIFEST_PATH):
        raise ManifestError("manifest not found: %s" % MANIFEST_PATH)
    with open(MANIFEST_PATH, "r", encoding="utf-8") as handle:
        document = json.load(handle)
    if not isinstance(document, dict) or "gates" not in document:
        raise ManifestError("manifest must be an object with a \"gates\" array")
    gates = document["gates"]
    legend = document.get("fr_legend") or {}
    fr_ids = sorted(key for key in legend if re.match(r"^FR-\d+$", key))
    if not fr_ids:
        raise ManifestError("manifest has no fr_legend.FR-* entries")
    seen = set()
    for gate in gates:
        gate_id = gate.get("id")
        if not gate_id or not re.match(r"^[a-z0-9][a-z0-9-]*$", gate_id):
            raise ManifestError("bad gate id: %r" % (gate_id,))
        if gate_id in seen:
            raise ManifestError("duplicate gate id: %s" % gate_id)
        seen.add(gate_id)
        if "cmd" not in gate:
            raise ManifestError("%s: missing cmd" % gate_id)
        if not isinstance(gate["ci"], bool):
            raise ManifestError("%s: ci must be true or false" % gate_id)
        profile = gate.get("profile") or []
        if not profile or [value for value in profile if value not in PROFILES]:
            raise ManifestError("%s: profile must be a subset of %s" % (gate_id, PROFILES))
        if gate["ci"]:
            if gate.get("ci_runner") not in RUNNERS:
                raise ManifestError("%s: ci=true needs ci_runner in %s" % (gate_id, RUNNERS))
            if "ci" not in profile:
                raise ManifestError("%s: ci=true but profile does not include ci" % gate_id)
        else:
            if not (gate.get("why_not_ci") or "").strip():
                raise ManifestError("%s: ci=false needs a why_not_ci reason" % gate_id)
        for token in gate.get("requires") or []:
            base = token.split(":", 1)[0]
            if base not in ALLOWED_REQUIRES and base != "file":
                raise ManifestError("%s: unknown requirement %r (known: %s)"
                                    % (gate_id, token, ", ".join(ALLOWED_REQUIRES + ("file:PATH",))))
        for fr in gate.get("protects") or []:
            if fr not in fr_ids:
                raise ManifestError("%s: protects %r is not in fr_legend" % (gate_id, fr))
    for gate in gates:
        for dep in gate.get("after") or []:
            if dep not in seen:
                raise ManifestError("%s: after %r is not a gate" % (gate["id"], dep))
    return document


def ordered_gates(gates):
    """Manifest array order, then "after" edges (stable Kahn)."""
    remaining = [gate for gate in gates]
    done = []
    done_ids = set()
    while remaining:
        progressed = False
        for gate in list(remaining):
            blockers = [dep for dep in gate.get("after") or [] if dep not in done_ids]
            if blockers:
                continue
            done.append(gate)
            done_ids.add(gate["id"])
            remaining.remove(gate)
            progressed = True
        if not progressed:
            raise ManifestError("dependency cycle among: %s"
                                % ", ".join(gate["id"] for gate in remaining))
    return done


def steps_of(gate):
    """A gate cmd is either one argv (["python", "x.py"]) or a list of them."""
    cmd = gate["cmd"]
    if not isinstance(cmd, list) or not cmd:
        raise ManifestError("%s: cmd must be a non-empty array" % gate["id"])
    if all(isinstance(item, str) for item in cmd):
        return [cmd]
    if all(isinstance(item, list) and item and all(isinstance(part, str) for part in item)
           for item in cmd):
        return cmd
    raise ManifestError("%s: cmd must be argv or a list of argv arrays" % gate["id"])


def select(gates, profile, explicit, runner):
    if explicit:
        known = {gate["id"]: gate for gate in gates}
        missing = [gate_id for gate_id in explicit if gate_id not in known]
        if missing:
            raise ManifestError("unknown gate id: %s (known: %s)"
                                % (", ".join(missing), ", ".join(gate["id"] for gate in gates)))
        chosen = [gate for gate in gates if gate["id"] in explicit]
    elif profile:
        chosen = [gate for gate in gates
                  if profile == "all" or profile in gate["profile"]]
    else:
        raise ManifestError("select gates with --gate ID or --profile ci|local|all")
    if runner != "all":
        chosen = [gate for gate in chosen if gate.get("ci_runner") == runner]
    return chosen


# ------------------------------------------------------------------ placeholders


def context(arguments):
    binary = arguments.bin or DEFAULT_BIN
    asset = arguments.asset or os.environ.get("AR_ASSET") or os.environ.get("AR_INPUT") or ""
    out = arguments.out or DEFAULT_OUT
    return {
        "root": ROOT,
        "bin": binary,
        "asset": asset,
        "out": out,
        "python": sys.executable,
    }


def expand(step, ctx, explicit_bin):
    expanded = []
    for part in step:
        if part == "{bin_args}":
            if explicit_bin is not None:
                expanded.extend(("--bin", explicit_bin))
            continue
        for key, value in ctx.items():
            part = part.replace("{%s}" % key, value)
        expanded.append(part)
    if expanded and expanded[0] == "python":
        expanded[0] = ctx["python"]
    return expanded


# ------------------------------------------------------------------- preconditions


def requirement_problem(token, ctx):
    """Return None when the requirement is satisfied, else a human reason."""
    kind, _, argument = token.partition(":")
    if kind == "python":
        return None
    if kind == "binary":
        binary = ctx["bin"]
        if not os.path.isfile(os.path.join(ROOT, binary)):
            return "binary not found: %s (build it, or pass --bin PATH)" % binary
        return None
    if kind == "asset":
        if not ctx["asset"]:
            return "no mesh asset: pass --asset PATH or set AR_ASSET"
        if not os.path.isfile(ctx["asset"]):
            return "asset not found: %s" % ctx["asset"]
        return None
    if kind == "numpy":
        finished = subprocess.run([sys.executable, "-c", "import numpy"],
                                  capture_output=True, text=True)
        if finished.returncode != 0:
            return "numpy is not installed for %s" % sys.executable
        return None
    if kind == "cmake":
        return None if shutil.which("cmake") else "cmake is not on PATH"
    if kind == "tbb-install":
        candidates = (
            os.path.join(ROOT, "build", "tbb", "install", "lib", "cmake", "TBB", "TBBConfig.cmake"),
            os.path.join(ROOT, "build", "tbb", "install", "lib64", "cmake", "TBB", "TBBConfig.cmake"),
        )
        if not any(os.path.isfile(path) for path in candidates):
            return "build/tbb/install/**/TBBConfig.cmake missing (run scripts\\build_tbb.bat)"
        return None
    if kind == "bash":
        return None if shutil.which("bash") else "bash is not on PATH"
    if kind == "go":
        return None if shutil.which("go") else "go is not on PATH (install the Go toolchain)"
    if kind == "clang-format":
        return None if shutil.which("clang-format") else "clang-format is not on PATH"
    if kind == "file":
        path = os.path.join(ROOT, argument) if not os.path.isabs(argument) else argument
        if not os.path.isfile(path):
            return "file not found: %s" % argument
        return None
    return "unknown requirement %r" % token


# ------------------------------------------------------------------------- output


def say(message):
    sys.stderr.write(message + "\n")
    sys.stderr.flush()


def cmd_text(gate):
    return " && ".join(" ".join(step) for step in steps_of(gate))


def show_list(document, gates, verbose):
    legend = document.get("fr_legend") or {}
    print("namespace: %s" % legend.get("namespace", ""))
    print("")
    header = "%-18s %-11s %-6s %-7s %-30s %s" % (
        "ID", "PROFILE", "CI", "RUNNER", "PROTECTS", "CMD")
    print(header)
    print("-" * len(header))
    for gate in gates:
        print("%-18s %-11s %-6s %-7s %-30s %s" % (
            gate["id"],
            ",".join(gate["profile"]),
            "yes" if gate["ci"] else "no",
            gate.get("ci_runner") or "-",
            ",".join(gate.get("protects") or []) or "-",
            cmd_text(gate)))
        if verbose:
            print("                   requires: %s" % (", ".join(gate.get("requires") or []) or "-"))
            if gate.get("negative"):
                negative = gate["negative"]
                if isinstance(negative, str):
                    negative = [negative]
                print("                   negative: %s" % ", ".join(negative))
            if gate.get("known_conflict"):
                print("                   known_conflict: %s" % gate["known_conflict"])
            if gate.get("note"):
                print("                   note: %s" % gate["note"])
            if not gate["ci"]:
                print("                   why_not_ci: %s" % gate["why_not_ci"])
            print("")
    ci_gates = [gate for gate in gates if gate["ci"]]
    local_gates = [gate for gate in gates if not gate["ci"]]
    print("")
    print("%d gate(s): %d ci (%s), %d local-only (%s)" % (
        len(gates),
        len(ci_gates),
        ", ".join("%s %d" % (runner, len([gate for gate in ci_gates
                                          if gate.get("ci_runner") == runner]))
                  for runner in RUNNERS),
        len(local_gates),
        ", ".join(gate["id"] for gate in local_gates)))


# ------------------------------------------------------------------------ running


def run_gate(gate, ctx, arguments):
    for token in gate.get("requires") or []:
        problem = requirement_problem(token, ctx)
        if problem:
            if token.split(":", 1)[0] in (gate.get("known_missing") or []):
                return {"status": "known_failure", "exit": None, "reason": problem, "seconds": 0.0}
            return {"status": "skip", "exit": None, "reason": problem, "seconds": 0.0}
    environment = dict(os.environ)
    for key, value in (gate.get("env") or {}).items():
        environment[key] = value
    started = time.time()
    for step in steps_of(gate):
        argv = expand(step, ctx, arguments.bin)
        if arguments.dry_run:
            say("[gates] %-18s DRY RUN %s" % (gate["id"], " ".join(argv)))
            continue
        finished = subprocess.run(argv, cwd=ROOT, env=environment)
        if finished.returncode != 0:
            return {"status": "fail", "exit": finished.returncode,
                    "reason": "step exited %d: %s" % (finished.returncode, " ".join(argv)),
                    "seconds": time.time() - started}
    return {"status": "pass", "exit": 0, "reason": "", "seconds": time.time() - started}


def run_negatives(gate, ctx, arguments):
    """Opt-in: the negative fixtures recorded for a gate (.agents/*.sh)."""
    negative = gate.get("negative")
    if not negative:
        return []
    if isinstance(negative, str):
        negative = [negative]
    results = []
    for script in negative:
        path = os.path.join(ROOT, script)
        if not os.path.isfile(path):
            results.append({"script": script, "status": "skip",
                            "reason": "not tracked: .agents/ is in .gitignore, so a checkout has no fixture"})
            continue
        if not shutil.which("bash"):
            results.append({"script": script, "status": "skip", "reason": "bash is not on PATH"})
            continue
        if arguments.dry_run:
            say("[gates] %-18s DRY RUN negative %s" % (gate["id"], script))
            continue
        say("[gates] %-18s negative %s" % (gate["id"], script))
        finished = subprocess.run(["bash", path], cwd=ROOT)
        results.append({"script": script, "exit": finished.returncode,
                        "status": "pass" if finished.returncode == 0 else "fail"})
        if finished.returncode != 0:
            break
    return results


def describe(result):
    if result["status"] in ("skip", "known_failure"):
        return "%-13s %s" % (result["status"].upper(), result["reason"])
    return "%-13s %5.1fs" % (result["status"].upper(), result["seconds"])


def run_selected(gates, ctx, arguments):
    results = []
    first_failure = None
    for gate in gates:
        say("[gates] %-18s %s" % (gate["id"], " ".join(steps_of(gate)[0])))
        entry = run_gate(gate, ctx, arguments)
        entry["id"] = gate["id"]
        entry["argv"] = [expand(step, ctx, arguments.bin) for step in steps_of(gate)]
        entry["protects"] = gate.get("protects") or []
        entry["ci"] = gate["ci"]
        if arguments.negative:
            entry["negatives"] = run_negatives(gate, ctx, arguments)
        results.append(entry)
        say("[gates] %-18s %s" % (gate["id"], describe(entry)))
        failing_negative = [item for item in entry.get("negatives") or []
                            if item.get("status") == "fail"]
        if entry["status"] == "fail" or failing_negative:
            if first_failure is None:
                first_failure = entry["exit"] or (failing_negative[0].get("exit") or 1)
            if not arguments.keep_going:
                if entry["status"] == "fail":
                    say("[gates] stopped at %s (fail fast); the gate's own exit code follows"
                        % gate["id"])
                else:
                    say("[gates] stopped at %s: negative fixture %s failed"
                        % (gate["id"], failing_negative[0]["script"]))
                return results, first_failure
    if first_failure is not None:
        return results, first_failure
    return results, None


def summary(results, strict):
    counts = {"pass": 0, "fail": 0, "skip": 0, "known_failure": 0}
    for entry in results:
        counts[entry["status"]] = counts.get(entry["status"], 0) + 1
    say("[gates] %d pass, %d fail, %d skip, %d known_failure"
        % (counts["pass"], counts["fail"], counts["skip"], counts["known_failure"]))
    red = counts["fail"] > 0 or (strict and (counts["skip"] or counts["known_failure"]))
    if not red:
        for entry in results:
            if entry["status"] in ("skip", "known_failure"):
                say("[gates] %-18s %s (not a pass)" % (entry["id"], entry["status"]))
    return 1 if red else 0


def write_json(path, document, selected, results, exit_code):
    with open(MANIFEST_PATH, "rb") as handle:
        manifest_sha = hashlib.sha256(handle.read()).hexdigest()
    report = {
        "schema": 1,
        "registry": os.path.relpath(MANIFEST_PATH, ROOT).replace(os.sep, "/"),
        "registry_sha256": manifest_sha,
        "generated_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "selection": document,
        "selected": [gate["id"] for gate in selected],
        "results": results,
        "exit": exit_code,
    }
    directory = os.path.dirname(os.path.abspath(path))
    if directory and not os.path.isdir(directory):
        os.makedirs(directory)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(report, handle, indent=2, sort_keys=True)
        handle.write("\n")
    say("[gates] report: %s" % path)


# ---------------------------------------------------------------- coverage check


def strip_comment(line):
    quote = None
    for index, character in enumerate(line):
        if quote:
            if character == quote:
                quote = None
            continue
        if character in ("'", '"'):
            quote = character
            continue
        if character == "#":
            return line[:index]
    return line


def workflow_texts():
    if not os.path.isdir(WORKFLOW_DIR):
        return []
    found = []
    for name in sorted(os.listdir(WORKFLOW_DIR)):
        if not name.endswith((".yml", ".yaml")):
            continue
        path = os.path.join(WORKFLOW_DIR, name)
        with open(path, "r", encoding="utf-8") as handle:
            lines = [strip_comment(line).rstrip() for line in handle.read().splitlines()]
        found.append((os.path.relpath(path, ROOT).replace(os.sep, "/"), "\n".join(lines)))
    return found


def invocations():
    """Every live (uncommented) tools/gates/run.py command line in the workflows."""
    found = []
    for name, text in workflow_texts():
        for number, line in enumerate(text.splitlines(), start=1):
            match = RUN_PY.search(line)
            if not match:
                continue
            try:
                tokens = shlex.split(line[match.start():], posix=True)
            except ValueError:
                tokens = line[match.start():].split()
            invocation = {"file": name, "line": number, "profile": None,
                          "runner": "all", "gates": [], "text": line.strip()}
            index = 0
            while index < len(tokens):
                token = tokens[index]
                value = None
                if "=" in token and token.startswith("--"):
                    token, _, value = token.partition("=")
                if token == "--profile" and value is None and index + 1 < len(tokens):
                    index += 1
                    value = tokens[index]
                elif token == "--runner" and value is None and index + 1 < len(tokens):
                    index += 1
                    value = tokens[index]
                elif token == "--gate" and value is None and index + 1 < len(tokens):
                    index += 1
                    invocation["gates"].append(tokens[index])
                    index += 1
                    continue
                if value is not None:
                    if token == "--profile":
                        invocation["profile"] = value
                    elif token == "--runner":
                        invocation["runner"] = value
                index += 1
            found.append(invocation)
    return found


def invocation_selects(invocation, gate):
    if invocation["gates"]:
        return gate["id"] in invocation["gates"]
    profile = invocation["profile"]
    if profile not in ("ci", "local", "all"):
        return False
    if profile == "all":
        selected = True
    else:
        selected = profile in gate["profile"]
    if invocation["runner"] != "all":
        selected = selected and gate.get("ci_runner") == invocation["runner"]
    return selected


def check_coverage(gates, verbose):
    ci_gates = [gate for gate in gates if gate["ci"]]
    print("manifest: %d gate(s), %d ci=true, %d local-only"
          % (len(gates), len(ci_gates), len(gates) - len(ci_gates)))
    found = invocations()
    workflow_names = sorted({item["file"] for item in found}) or ["(none)"]
    print("workflow: %s -> %d live tools/gates/run.py invocation(s)"
          % (", ".join(workflow_names), len(found)))
    for invocation in found:
        print("  %s:%d  %s" % (invocation["file"], invocation["line"], invocation["text"]))
    print("")
    uncovered = []
    for gate in ci_gates:
        covering = [item for item in found if invocation_selects(item, gate)]
        if not covering:
            uncovered.append(gate)
            continue
        if verbose:
            print("  covered   %-18s ci_runner=%s  by %s:%d"
                  % (gate["id"], gate.get("ci_runner"),
                     covering[0]["file"], covering[0]["line"]))
    for gate in uncovered:
        print("  MISSING   %-18s ci=true but no run.py invocation selects it (ci_runner=%s)"
              % (gate["id"], gate.get("ci_runner")))
    print("")
    for gate in gates:
        if gate["ci"]:
            continue
        print("  local-only %-17s %s" % (gate["id"], gate["why_not_ci"]))
    print("")
    if uncovered:
        print("coverage: FAIL (%d/%d ci gate(s) referenced by a workflow)"
              % (len(ci_gates) - len(uncovered), len(ci_gates)))
        return 1
    print("coverage: OK (%d/%d ci gate(s) referenced by a workflow)"
          % (len(ci_gates), len(ci_gates)))
    return 0


# --------------------------------------------------------------------------- main


def main():
    parser = argparse.ArgumentParser(
        description="Run the gates registered in tools/gates/manifest.json.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Exit codes: 0 pass, 1 gate failure or coverage gap, 2 usage/manifest error.")
    parser.add_argument("--list", action="store_true", help="list every registered gate")
    parser.add_argument("--gate", action="append", metavar="ID",
                        help="run this gate (repeatable)")
    parser.add_argument("--profile", choices=("ci", "local", "all"),
                        help="run every gate whose profile includes this value")
    parser.add_argument("--runner", choices=("python", "binary", "all"), default="all",
                        help="with ci gates: only those assigned to this CI runner")
    parser.add_argument("--check-coverage", action="store_true",
                        help="fail when a ci=true gate is not referenced by a workflow")
    parser.add_argument("--json", metavar="PATH",
                        help="write the run report as JSON (PATH; use - only with --list/--check-coverage)")
    parser.add_argument("--bin", metavar="PATH", help="binary under test (default %s)" % DEFAULT_BIN)
    parser.add_argument("--asset", metavar="PATH", help="mesh asset for the acceptance gates (or AR_ASSET)")
    parser.add_argument("--out", metavar="DIR", help="scratch directory (default %s)" % DEFAULT_OUT)
    parser.add_argument("--negative", action="store_true",
                        help="also run the negative fixtures a gate declares (local, opt-in)")
    parser.add_argument("--strict", action="store_true",
                        help="treat skip/known_failure as failures (CI uses this)")
    parser.add_argument("--keep-going", action="store_true",
                        help="diagnostic only: keep running after a failure instead of "
                             "stopping at it (the exit code still reports the first failure)")
    parser.add_argument("--verbose", action="store_true", help="print requires/why_not_ci detail")
    parser.add_argument("--dry-run", action="store_true", help="print the command lines, run nothing")
    arguments = parser.parse_args()

    try:
        document = load_manifest()
        gates = ordered_gates(document["gates"])
    except (ManifestError, ValueError) as error:
        print("gates: %s" % error, file=sys.stderr)
        return 2

    if arguments.list:
        if arguments.json:
            payload = {"gates": gates, "fr_legend": document.get("fr_legend") or {}}
            if arguments.json == "-":
                print(json.dumps(payload, indent=2, sort_keys=True))
            else:
                directory = os.path.dirname(os.path.abspath(arguments.json))
                if directory and not os.path.isdir(directory):
                    os.makedirs(directory)
                with open(arguments.json, "w", encoding="utf-8", newline="\n") as handle:
                    json.dump(payload, handle, indent=2, sort_keys=True)
                    handle.write("\n")
            if arguments.verbose:
                show_list(document, gates, True)
            return 0
        show_list(document, gates, arguments.verbose)
        return 0

    if arguments.check_coverage:
        return check_coverage(gates, arguments.verbose)

    try:
        selected = select(gates, arguments.profile, arguments.gate, arguments.runner)
    except ManifestError as error:
        print("gates: %s" % error, file=sys.stderr)
        return 2
    if not selected:
        print("gates: no gate matches profile=%s runner=%s" % (arguments.profile, arguments.runner),
              file=sys.stderr)
        return 2
    if arguments.json == "-":
        print("gates: --json - would mix the report with the gates' own stdout; "
              "use --json PATH (or --list --json -)", file=sys.stderr)
        return 2

    ctx = context(arguments)
    if not os.path.isdir(os.path.join(ROOT, ctx["out"])):
        os.makedirs(os.path.join(ROOT, ctx["out"]), exist_ok=True)
    say("[gates] %d gate(s) selected: profile=%s runner=%s bin=%s asset=%s"
        % (len(selected), arguments.profile or "(gates)", arguments.runner,
           ctx["bin"], ctx["asset"] or "(none)"))

    results, failure = run_selected(selected, ctx, arguments)
    exit_code = summary(results, arguments.strict) if failure is None else failure
    if failure is not None and arguments.keep_going:
        summary(results, arguments.strict)
    if arguments.json:
        write_json(arguments.json, {
            "profile": arguments.profile,
            "runner": arguments.runner,
            "gates": arguments.gate,
            "strict": arguments.strict,
            "bin": ctx["bin"],
            "asset": ctx["asset"],
            "out": ctx["out"],
        }, selected, results, exit_code)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
