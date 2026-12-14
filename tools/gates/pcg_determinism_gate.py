#!/usr/bin/env python3
"""Gate: the two least-squares solver paths are comparable, but a PCG run is not a hash.

AUTOREMESHER can solve the normal equations two ways (numeric/constrainedleastsquares):
the direct path (Eigen SimplicialLDLT, or the vendor LLT when MKL/Accelerate is in the
build) and the IC-PCG path that takes over at defaultIterativeThresholdNnz
(1,250,000 non-zeros, AR_SOLVER_PCG_THRESHOLD overrides it, AR_SOLVER_PCG_ALWAYS=1
selects it at every size).  The two agree to solver tolerance and nothing better: the
direct path is bit-for-bit reproducible, the iterative one stops when the residual is
small enough, so its coordinates land a few ULPs away from the direct ones - or, at a
loose tolerance, a whole lot further.

That difference is the reason this gate exists.  It is not allowed to become either of
the two easy mistakes:

  * "the two paths are equal" - they are not, and asserting it would force the iterative
    path out of the product to keep CI green;
  * "anything goes" - the tolerance is a contract, and a regression that changed the
    quad count, resequenced the faces or moved the surface by a visible amount has to
    fail here.

So the assertions are the three a reviewer can check by hand:

  1. v / vt / f counts are exactly equal (counts, per OBJ keyword, not "close");
  2. the face topology table (the OBJ "f" lines, corner for corner) is exactly equal,
     line by line;
  3. every coordinate is within 1e-6, absolute and relative.

Statement 3 is the one that needs its definition written down.  A closed fixture crosses
the coordinate planes, so its vertices carry coordinates near zero (the worst component
this run reports is 5.8e-03), and a bare |a - b| / max(|a|, |b|) turns the correct PCG
run's 2.1e-09 absolute agreement into a 2.2e-05 ratio - a relative error of a component
that is itself almost zero, which says nothing about the surface.  The gate therefore uses the
standard combined form, |a - b| <= atol + rtol * |a| with atol = rtol = 1e-6 (the same
predicate as numpy.allclose), and prints both the worst absolute delta and the worst bare
ratio next to it, so the number a bare ratio would have reported is in the log even
though the absolute floor is what decides.  A real divergence fails both forms by
orders of magnitude (the loose-tolerance case below is off by 2.0 units).

The pairs, all on the same fixture:

  * direct, --threads 1          (reference)
  * PCG,    --threads 1          vs the reference: the solver path, nothing else
  * direct, --threads 8          vs the reference: the TBB worker count, nothing else
  * PCG,    --threads 8          vs PCG --threads 1: both at once
  * PCG at AR_SOLVER_PCG_TOLERANCE=1e-2, --threads 1: the NEGATIVE case

The negative case is run on every pass, not recorded as a fixture: it is the evidence
that the comparison can fail, and it doubles as the liveness probe.  If PCG never
engaged (a changed threshold, a solver that quietly fell back), the loose-tolerance run
would be identical to the direct one and "the paths agree" would be vacuously true.  The
gate requires the loose run to FAIL the same three statements - a green negative case is
a gate failure, not a pass - and separately requires runConfig.solver to show the
iterative path was taken (pcgThreshold 0, pcgFactorizations > 0) in every PCG run and not
taken (pcgFactorizations 0) in every direct one.

Two ways this gate could read green without having measured anything, both closed:

  * a non-finite coordinate.  NaN compares false against every tolerance, so a run that
    wrote nan would pass all three statements by arithmetic accident (max() keeps 0.0,
    and "delta > limit" is false).  Every coordinate of both outputs is therefore
    checked with math.isfinite before any difference is taken, and a nan/inf anywhere
    fails the comparison, naming the output, the vertex and the axis;
  * --threads-a == --threads-b.  The runs are keyed by tag, so the same count would
    overwrite one run and pairs B and C would compare a run with itself and print PASS.
    Two equal counts are a usage error now, not a green gate.

Both guards are exercised by --self-test (it needs no binary), and a normal run executes
that self-test first and aborts if it fails: a guard cannot rot into a comment.

The fixture is built here from tools/smoke_cli.py:write_sphere, like the other gates, so
a clean clone runs it.  Nothing here reads a baseline or writes a golden hash: this gate
states the reproducibility contract of the PCG path, it does not freeze an artifact.

Usage
    python tools/gates/pcg_determinism_gate.py [--exe PATH] [--keep DIR]
                                               [--threads-a N] [--threads-b N]
                                               [--target-quads N]
                                               [--negative-tolerance 1e-2]
    python tools/gates/pcg_determinism_gate.py --self-test   # the guards alone, no binary

Exit codes: 0 every statement holds (the negative case failed as required), 1 one of
them does not or a self-test guard broke, 2 usage/IO -- including two equal worker
counts.
"""

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
ROOT = os.path.dirname(TOOLS)
DEFAULT_BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")

sys.path.insert(0, TOOLS)
from smoke_cli import write_sphere  # noqa: E402  (the same sphere the other gates use)

# The reproducibility contract this gate enforces, in the units the docs use.
ATOL = 1e-6
RTOL = 1e-6

# A closed sphere at this target reaches about 2000 quads in about a second per run,
# and the solve systems are large enough that the iterative path really iterates
# (14 factorizations on this fixture) instead of converging in one step.
TARGET_QUADS = 2000
THREADS_A = 1
THREADS_B = 8

# The loose tolerance the negative case has to be caught at.
NEGATIVE_TOLERANCE = "1e-2"


def clean_environment(extra):
    """The host's own AR_* knobs must not decide what this gate measures."""
    environment = {key: value for key, value in os.environ.items()
                   if not key.startswith(("AR_", "AUTO_REMESH_", "MKL_", "OMP_"))}
    environment.update(extra)
    return environment


def run(binary, model, output, threads, extra_env, target_quads):
    argv = [binary, "--input", model, "--output", output,
            "--target-quads", str(target_quads), "--threads", str(threads),
            "--log-level", "quiet", "--json"]
    proc = subprocess.run(argv, capture_output=True, text=True, env=clean_environment(extra_env))
    return proc


def last_result(stdout):
    result = {}
    for line in stdout.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            event = json.loads(line)
        except ValueError:
            continue
        if event.get("type") == "result":
            result = event
    return result


def parse_obj(path):
    """Counts per OBJ keyword, the face table verbatim, and the vertex coordinates.

    The face table keeps the raw corner tokens ("1/1/1"), not just the vertex indices:
    "the topology table is exactly equal" has to include the UV and normal indices, or
    an exporter change that resequenced vt would pass as identical.
    """
    counts = {"v": 0, "vt": 0, "vn": 0, "f": 0}
    faces = []
    vertices = []
    with open(path, "r", encoding="utf-8") as handle:
        for line in handle:
            parts = line.split()
            if not parts:
                continue
            keyword = parts[0]
            if keyword == "v":
                counts["v"] += 1
                vertices.append(tuple(float(value) for value in parts[1:4]))
            elif keyword in ("vt", "vn"):
                counts[keyword] += 1
            elif keyword == "f":
                counts["f"] += 1
                faces.append(tuple(parts[1:]))
    return counts, faces, vertices


def first_non_finite(label, vertices):
    """The first coordinate that cannot be compared at all: (label, vertex, axis, value).

    A non-finite value has to be caught before any arithmetic: nan makes every
    comparison false (so the tolerance would pass by accident) and inf makes the
    differences meaningless.  Both outputs are checked, not just the candidate.
    """
    for index, vertex in enumerate(vertices):
        for axis in range(3):
            value = vertex[axis]
            if not math.isfinite(value):
                return (label, index + 1, axis, value)
    return None


def compare(reference, candidate, reference_label, candidate_label):
    """The three statements, measured.  Nothing here raises: the caller decides."""
    ref_counts, ref_faces, ref_vertices = reference
    cand_counts, cand_faces, cand_vertices = candidate
    report = {
        "counts_equal": ref_counts == cand_counts,
        "counts": (ref_counts, cand_counts),
        "faces_equal": False,
        "face_mismatches": 0,
        "first_face_mismatch": None,
        "non_finite": None,
        "max_abs": None,
        "max_bare_ratio": None,
        "max_limit_fraction": None,
        "worst_vertex": None,
        "coordinates_measurable": len(ref_vertices) == len(cand_vertices) and bool(ref_vertices),
    }
    if len(ref_faces) == len(cand_faces):
        report["faces_equal"] = ref_faces == cand_faces
        if not report["faces_equal"]:
            report["face_mismatches"] = sum(1 for a, b in zip(ref_faces, cand_faces) if a != b)
            for index, (a, b) in enumerate(zip(ref_faces, cand_faces)):
                if a != b:
                    report["first_face_mismatch"] = (index + 1, " ".join(a), " ".join(b))
                    break
    else:
        report["face_mismatches"] = abs(len(ref_faces) - len(cand_faces))

    for label, vertices in ((reference_label, ref_vertices), (candidate_label, cand_vertices)):
        problem = first_non_finite(label, vertices)
        if problem is not None:
            report["non_finite"] = problem
            report["coordinates_measurable"] = False
            return report
    if not report["coordinates_measurable"]:
        return report
    max_abs = 0.0
    max_ratio = 0.0
    max_fraction = 0.0
    worst = None
    for index, (a, b) in enumerate(zip(ref_vertices, cand_vertices)):
        for axis in range(3):
            delta = abs(a[axis] - b[axis])
            limit = ATOL + RTOL * abs(a[axis])
            ratio = delta / max(abs(a[axis]), abs(b[axis])) if max(abs(a[axis]), abs(b[axis])) else 0.0
            fraction = delta / limit
            if fraction > max_fraction:
                max_fraction = fraction
                worst = (index + 1, axis, a[axis], b[axis])
            max_abs = max(max_abs, delta)
            max_ratio = max(max_ratio, ratio)
    report["max_abs"] = max_abs
    report["max_bare_ratio"] = max_ratio
    report["max_limit_fraction"] = max_fraction
    report["worst_vertex"] = worst
    return report


def holds(report):
    """True when the candidate may be reported as agreeing with the reference."""
    if not report["counts_equal"] or not report["faces_equal"]:
        return False
    if report["non_finite"] is not None:
        return False
    if not report["coordinates_measurable"]:
        return False
    return report["max_limit_fraction"] is not None and report["max_limit_fraction"] <= 1.0


def describe(prefix, report, emit=True):
    """Print one measured comparison; return the list of broken statements."""
    broken = []
    ref_counts, cand_counts = report["counts"]
    if not report["counts_equal"]:
        broken.append("v/vt/vn/f counts are %r, not %r" % (cand_counts, ref_counts))
    if not report["faces_equal"]:
        first = report["first_face_mismatch"]
        if first is None:
            broken.append("%d face line(s) differ from the reference in count" % report["face_mismatches"])
        else:
            broken.append("%d face line(s) differ from the reference; the first is line %d: "
                          "%r vs %r" % (report["face_mismatches"], first[0], first[1], first[2]))

    counts_text = "equal" if report["counts_equal"] else "DIFFER"
    faces_text = ("exact" if report["faces_equal"]
                  else "DIFFER %d line(s)" % report["face_mismatches"])

    if report["non_finite"] is not None:
        label, vertex, axis, value = report["non_finite"]
        text = ("counts %s, faces %s; output %r vertex %d axis %s is %r, which is not a finite "
                "coordinate, so the three statements cannot be evaluated"
                % (counts_text, faces_text, label, vertex, "xyz"[axis], value))
        broken.append("output %r vertex %d axis %s is %r: a non-finite coordinate agrees with "
                      "nothing and is never a pass" % (label, vertex, "xyz"[axis], value))
    elif report["coordinates_measurable"] and report["max_limit_fraction"] is not None:
        note = ""
        if report["max_bare_ratio"] is not None and report["max_bare_ratio"] > RTOL:
            vertex, axis, a, b = report["worst_vertex"]
            note = (" (a bare |d|/|a| peaks at %.3e: that is a component near zero, "
                    "|a| = %.3e, held by the absolute floor)" % (report["max_bare_ratio"], abs(a)))
        text = ("counts %s, faces %s, max|d| %.3e, worst delta/limit %.4f of 1e-6%s"
                % (counts_text, faces_text, report["max_abs"],
                   report["max_limit_fraction"], note))
        if report["max_limit_fraction"] > 1.0:
            vertex, axis, a, b = report["worst_vertex"]
            broken.append("coordinate %d axis %s moved %s -> %s, %.3e absolute, past the "
                          "1e-6 absolute/relative tolerance"
                          % (vertex, "xyz"[axis], a, b, abs(a - b)))
    else:
        text = "counts %s, faces %s; the vertex lists are not comparable (%d vs %d), so " \
               "coordinates cannot be paired" % (counts_text, faces_text,
                                                 ref_counts["v"], cand_counts["v"])
        broken.append("the vertex lists are not comparable (%d vs %d vertices), so coordinates "
                      "cannot be paired" % (ref_counts["v"], cand_counts["v"]))

    if emit:
        print("%s %s" % (prefix, text))
    return broken


def solver_of(result):
    return ((result.get("runConfig") or {}).get("solver") or {})


def environment_of(result):
    return ((result.get("runConfig") or {}).get("env") or {})


def effective_of(result):
    return result.get("effective_params") or {}


def validate_threads(threads_a, threads_b):
    """Two equal worker counts are a usage error, not a green gate.

    The runs are keyed by tag ("pcg-t%d" % threads), so with two equal counts the second
    run overwrites the first: pairs B and C would compare a run with itself, print exact
    counts and zero deltas, and report PASS without having measured the worker count.
    """
    if threads_a == threads_b:
        return ("--threads-a and --threads-b are both %d: the worker-count pairs would compare "
                "a run with itself, which passes without measuring anything" % threads_a)
    return None


def synthetic_run(vertices, faces=None):
    """A parse_obj-shaped tuple for the self-test: (counts, faces, vertices)."""
    faces = faces if faces is not None else [("1/1/1", "2/2/2", "3/3/3", "4/4/4")]
    counts = {"v": len(vertices), "vt": 4 * len(vertices), "vn": len(vertices), "f": len(faces)}
    return (counts, faces, vertices)


def self_test(verbose=True):
    """Exercise both closed fake-green paths in-process.  Returns the failure list.

    No binary and no fixture: this is the check that the guard itself can fail, so it
    runs on every pass (a normal run aborts when it does not hold).
    """
    nan = float("nan")
    clean = synthetic_run([(0.0, 0.0, 0.0), (1.0, 0.0, 0.0)])
    nan_candidate = synthetic_run([(0.0, 0.0, 0.0), (nan, 0.0, 0.0)])
    inf_reference = synthetic_run([(float("inf"), 0.0, 0.0), (1.0, 0.0, 0.0)])
    problems = []

    def case(name, condition, detail):
        if condition:
            if verbose:
                print("pcg-determinism: self-test PASS %s" % name)
        else:
            problems.append("%s: %s" % (name, detail))

    report = compare(clean, nan_candidate, "clean-t1", "nan-t1")
    case("a nan coordinate in the candidate fails",
         holds(report) is False and report["non_finite"] is not None
         and report["non_finite"][0] == "nan-t1" and report["non_finite"][1] == 2,
         "holds()=%r non_finite=%r" % (holds(report), report["non_finite"]))
    described = " ".join(describe("pcg-determinism: self-test  ", report, emit=verbose))
    case("and the failure names the output, the vertex and the axis",
         "nan-t1" in described and "vertex 2" in described and "axis x" in described
         and "nan" in described,
         "the description does not name the offending coordinate: %r" % described)

    report = compare(inf_reference, clean, "inf-t1", "clean-t1")
    case("an inf coordinate in the reference fails",
         holds(report) is False and report["non_finite"] is not None
         and report["non_finite"][0] == "inf-t1",
         "holds()=%r non_finite=%r" % (holds(report), report["non_finite"]))

    report = compare(clean, clean, "a-t1", "a-t1")
    case("two identical finite runs still pass (the guard is not always red)",
         holds(report) is True,
         "an identical pair no longer passes: non_finite=%r max_limit_fraction=%r"
         % (report["non_finite"], report["max_limit_fraction"]))

    case("two equal worker counts are rejected",
         validate_threads(1, 1) is not None and validate_threads(8, 8) is not None,
         "validate_threads accepted two equal counts")
    case("two different worker counts are accepted",
         validate_threads(1, 8) is None and validate_threads(8, 1) is None,
         "validate_threads rejected a usable pair")
    return problems


def main():
    parser = argparse.ArgumentParser(
        description="Solver-path determinism gate: direct vs IC-PCG, and 1 vs N threads.")
    parser.add_argument("--exe", default=DEFAULT_BIN,
                        help="autoremesher binary (default %s)" % DEFAULT_BIN)
    parser.add_argument("--keep", metavar="DIR", help="keep the artifacts here instead of a temp dir")
    parser.add_argument("--threads-a", type=int, default=THREADS_A,
                        help="reference worker count (default %d)" % THREADS_A)
    parser.add_argument("--threads-b", type=int, default=THREADS_B,
                        help="comparison worker count (default %d)" % THREADS_B)
    parser.add_argument("--target-quads", type=int, default=TARGET_QUADS,
                        help="target quads of the fixture run (default %d)" % TARGET_QUADS)
    parser.add_argument("--negative-tolerance", default=NEGATIVE_TOLERANCE,
                        help="AR_SOLVER_PCG_TOLERANCE of the negative case (default %s); pass "
                             "the solver's own default (1e-10) to watch this gate fail, which "
                             "is how its failure path is demonstrated" % NEGATIVE_TOLERANCE)
    parser.add_argument("--self-test", action="store_true",
                        help="run only the in-process guards (non-finite coordinates, equal "
                             "worker counts) and exit; needs no binary")
    options = parser.parse_args()

    if options.self_test:
        problems = self_test()
        for item in problems:
            print("pcg-determinism: FAIL self-test %s" % item)
        return 1 if problems else 0

    # The guards that keep this gate from reading green without measuring anything run
    # on every pass: if one of them rots, this gate fails instead of reporting a pass.
    guard_problems = self_test(verbose=False)
    if guard_problems:
        for item in guard_problems:
            print("pcg-determinism: FAIL self-test %s" % item)
        print("pcg-determinism: FAIL %d self-test(s) broken, so no comparison below can be "
              "trusted" % len(guard_problems))
        return 1
    print("pcg-determinism: self-test PASS (a non-finite coordinate and two equal worker counts "
          "are both refused)")

    # Usage errors first: a misconfigured run must not be reported as "no binary".
    if options.threads_a <= 0 or options.threads_b <= 0:
        print("pcg-determinism: --threads-a/--threads-b must be positive", file=sys.stderr)
        return 2
    thread_problem = validate_threads(options.threads_a, options.threads_b)
    if thread_problem:
        print("pcg-determinism: %s" % thread_problem, file=sys.stderr)
        return 2
    binary = options.exe if os.path.isabs(options.exe) else os.path.join(ROOT, options.exe)
    if not os.path.isfile(binary):
        print("pcg-determinism: binary not found: %s" % options.exe, file=sys.stderr)
        return 2

    workspace = options.keep or tempfile.mkdtemp(prefix="pcg_determinism_")
    os.makedirs(workspace, exist_ok=True)
    failures = []
    try:
        model = os.path.join(workspace, "sphere.obj")
        write_sphere(model)

        runs = {}

        def one(tag, threads, extra_env):
            output = os.path.join(workspace, "out_%s.obj" % tag)
            proc = run(binary, model, output, threads, extra_env, options.target_quads)
            if proc.returncode != 0:
                failures.append("%s exited %d: %s" % (tag, proc.returncode,
                                                     proc.stderr.strip()[:300]))
            if not os.path.isfile(output):
                failures.append("%s wrote no output: %s" % (tag, output))
                return None
            result = last_result(proc.stdout)
            solver = solver_of(result)
            parsed = parse_obj(output)
            runs[tag] = {"tag": tag, "threads": threads, "path": output, "obj": parsed,
                         "result": result, "solver": solver, "env": environment_of(result),
                         "effective": effective_of(result)}
            v, vt, vn, f = (parsed[0]["v"], parsed[0]["vt"], parsed[0]["vn"], parsed[0]["f"])
            print("pcg-determinism: run %-12s threads=%d  v=%d vt=%d vn=%d f=%d  "
                  "solver=%s threshold=%s factorizations=%s"
                  % (tag, threads, v, vt, vn, f, solver.get("name"),
                     solver.get("pcgThreshold"), solver.get("pcgFactorizations")))
            return runs[tag]

        reference = one("direct-t%d" % options.threads_a, options.threads_a, {})
        one("pcg-t%d" % options.threads_a, options.threads_a, {"AR_SOLVER_PCG_ALWAYS": "1"})
        one("direct-t%d" % options.threads_b, options.threads_b, {})
        one("pcg-t%d" % options.threads_b, options.threads_b, {"AR_SOLVER_PCG_ALWAYS": "1"})
        one("pcg-loose-t%d" % options.threads_a, options.threads_a,
            {"AR_SOLVER_PCG_ALWAYS": "1",
             "AR_SOLVER_PCG_TOLERANCE": options.negative_tolerance})

        # The fixture has to be worth measuring: a run that solved nothing would make
        # every comparison below an identity on an empty file.
        if reference is not None:
            counts = reference["obj"][0]
            if counts["v"] <= 0 or counts["f"] <= 0 or counts["vt"] <= 0:
                failures.append("the reference run wrote %d vertices, %d faces, %d vt: "
                                "nothing to compare" % (counts["v"], counts["f"], counts["vt"]))

        # The solver liveness evidence: the two paths must actually be two paths.
        def expect_path(tag, iterative):
            entry = runs.get(tag)
            if entry is None:
                return
            solver = entry["solver"]
            factorizations = solver.get("pcgFactorizations")
            threshold = solver.get("pcgThreshold")
            env = entry["env"]
            recorded = env.get("AR_SOLVER_PCG_ALWAYS")
            if iterative:
                if factorizations is None or factorizations <= 0:
                    failures.append("%s: pcgFactorizations=%r, so the iterative path never ran"
                                    % (tag, factorizations))
                if threshold != 0:
                    failures.append("%s: pcgThreshold=%r, so the always-on switch did not reach "
                                    "the solver" % (tag, threshold))
                if recorded != "1":
                    failures.append("%s: runConfig.env.AR_SOLVER_PCG_ALWAYS=%r, so the run did not "
                                    "record the switch it was given" % (tag, recorded))
            else:
                if factorizations not in (0, None):
                    failures.append("%s: pcgFactorizations=%r on the direct path" % (tag, factorizations))
                if threshold is not None and threshold <= 0:
                    failures.append("%s: pcgThreshold=%r, so the direct reference did not use the "
                                    "size threshold" % (tag, threshold))
                if recorded is not None:
                    failures.append("%s: runConfig.env.AR_SOLVER_PCG_ALWAYS=%r leaked into the "
                                    "direct reference" % (tag, recorded))
            # runConfig.solver.threads is the solver backend's own thread count (Eigen's),
            # not the TBB worker count this run was given: effective_params.threads is the
            # field that says the --threads value reached the run.
            if entry["effective"].get("threads") != entry["threads"]:
                failures.append("%s: effective_params.threads=%r for --threads %d, so the worker "
                                "count never reached the run"
                                % (tag, entry["effective"].get("threads"), entry["threads"]))

        expect_path("direct-t%d" % options.threads_a, iterative=False)
        expect_path("pcg-t%d" % options.threads_a, iterative=True)
        expect_path("direct-t%d" % options.threads_b, iterative=False)
        expect_path("pcg-t%d" % options.threads_b, iterative=True)

        def pair(label, short, candidate_tag, reference_entry):
            candidate = runs.get(candidate_tag)
            if candidate is None or reference_entry is None:
                failures.append("%s: a run is missing" % short)
                return False
            report = compare(reference_entry["obj"], candidate["obj"],
                             reference_entry["tag"], candidate["tag"])
            print("pcg-determinism: %s" % label)
            for item in describe("pcg-determinism:   ", report):
                failures.append("%s: %s" % (short, item))
            same_bytes = False
            try:
                with open(reference_entry["path"], "rb") as handle:
                    ref_bytes = handle.read()
                with open(candidate["path"], "rb") as handle:
                    same_bytes = ref_bytes == handle.read()
            except OSError:
                pass
            if same_bytes:
                print("pcg-determinism:   the two files are also byte-identical")
            return holds(report)

        # 1. The solver path, nothing else: the reference threads.
        pair("pair A  pcg-t%d vs direct-t%d (the solver path)"
             % (options.threads_a, options.threads_a),
             "pair A (the solver path)", "pcg-t%d" % options.threads_a, reference)
        # 2. The worker count, nothing else: the direct path.
        pair("pair B  direct-t%d vs direct-t%d (the TBB worker count)"
             % (options.threads_b, options.threads_a),
             "pair B (the worker count, direct)", "direct-t%d" % options.threads_b, reference)
        # 3. Both at once: the PCG path must be reproducible across thread counts too.
        pair("pair C  pcg-t%d vs pcg-t%d (the PCG path across worker counts)"
             % (options.threads_b, options.threads_a),
             "pair C (the worker count, PCG)", "pcg-t%d" % options.threads_b,
             runs.get("pcg-t%d" % options.threads_a))

        # The negative case: a loose tolerance has to be caught by the same statements.
        # A pass here would mean the contract above cannot see the solver at all.
        loose_entry = runs.get("pcg-loose-t%d" % options.threads_a)
        if loose_entry is None or reference is None:
            failures.append("negative case: a run is missing")
        else:
            factorizations = loose_entry["solver"].get("pcgFactorizations")
            if factorizations is None or factorizations <= 0:
                failures.append("negative case: pcgFactorizations=%r, so the loose run never "
                                "iterated and cannot be a negative case" % (factorizations,))
            if loose_entry["env"].get("AR_SOLVER_PCG_TOLERANCE") != options.negative_tolerance:
                failures.append("negative case: runConfig.env.AR_SOLVER_PCG_TOLERANCE=%r, not %s"
                                % (loose_entry["env"].get("AR_SOLVER_PCG_TOLERANCE"),
                                   options.negative_tolerance))
            report = compare(reference["obj"], loose_entry["obj"],
                             reference["tag"], loose_entry["tag"])
            print("pcg-determinism: negative  pcg-t%d at AR_SOLVER_PCG_TOLERANCE=%s vs direct-t%d"
                  % (options.threads_a, options.negative_tolerance, options.threads_a))
            broken = describe("pcg-determinism:   ", report)
            if not holds(report):
                print("pcg-determinism:   FAILS AS REQUIRED (%d statement(s) broken; this is the "
                      "proof that the three statements can fail, and that the PCG path is live)"
                      % len(broken))
                for item in broken:
                    print("pcg-determinism:     would fail: %s" % item)
            else:
                failures.append("negative case at AR_SOLVER_PCG_TOLERANCE=%s agreed within "
                                "tolerance: the gate cannot see the solver, so a green run "
                                "would prove nothing" % options.negative_tolerance)

        if failures:
            print("")
            for item in failures:
                print("pcg-determinism: FAIL %s" % item)
            print("pcg-determinism: FAIL %d statement(s) broken" % len(failures))
            return 1
        print("")
        print("pcg-determinism: PASS  direct vs PCG agree to 1e-6 with identical counts and face "
              "table; threads %d and %d agree on both paths; the loose-tolerance negative case "
              "fails as required" % (options.threads_a, options.threads_b))
        return 0
    finally:
        if options.keep is None:
            shutil.rmtree(workspace, ignore_errors=True)
        else:
            print("pcg-determinism: artifacts kept in %s" % workspace)


if __name__ == "__main__":
    sys.exit(main())
