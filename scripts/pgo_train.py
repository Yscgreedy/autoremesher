#!/usr/bin/env python3
"""One-command PGO closed loop: GENERATE build -> train -> USE relink.

Supported compilers:
  * MSVC: /GL + /LTCG:PGI -> run instrumented binaries (.pgc next to .pgd)
    -> /LTCG:PGO relink.  The linker merges the .pgc files automatically.
  * Clang/AppleClang: -fprofile-generate=DIR -> llvm-profdata merge
    -> merged.profdata -> -fprofile-use=merged.profdata.
  * GCC: -fprofile-generate=DIR -> .gcda in DIR -> -fprofile-use=DIR.

The script configures the build directory twice (GENERATE, then USE), builds
Release both times, generates the lightweight fixtures with
scripts/pgo_workloads.py, runs the training commands (hard surface, organic,
multi-island, textured UV/bake, plus arbench when built) and verifies that the
USE binary starts.

Typical use (MSVC, Visual Studio generator):
  python scripts/pgo_train.py --build-dir build/pgo --parallel 6 ^
      --tbb-install-dir E:/AI/autoremesher/build/tbb/install

Typical use (Unix, Ninja):
  python3 scripts/pgo_train.py --build-dir build/pgo --generator Ninja --parallel 6
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def run(command, cwd=None, timeout=1800, quiet=False, env=None):
    if not quiet:
        printable = command if isinstance(command, str) else " ".join(str(c) for c in command)
        print("[pgo] " + printable, flush=True)
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True,
                            timeout=timeout, encoding="utf-8", errors="replace", env=env)
    if result.returncode != 0:
        print("[pgo] command failed (exit %d)" % result.returncode, file=sys.stderr)
        if result.stdout:
            sys.stderr.write(result.stdout[-8000:])
            if not result.stdout.endswith("\n"):
                sys.stderr.write("\n")
        if result.stderr:
            sys.stderr.write(result.stderr[-8000:])
            if not result.stderr.endswith("\n"):
                sys.stderr.write("\n")
        raise SystemExit(result.returncode)
    return result


def find_binary(build_dir, name):
    suffix = ".exe" if os.name == "nt" else ""
    candidate = os.path.join(build_dir, "dist", name + suffix)
    if os.path.isfile(candidate):
        return candidate
    return None


def compiler_id(build_dir):
    files = glob.glob(os.path.join(build_dir, "CMakeFiles", "*", "CMakeCXXCompiler.cmake"))
    for path in files:
        try:
            text = open(path, encoding="utf-8").read()
        except OSError:
            continue
        match = re.search(r'set\(CMAKE_CXX_COMPILER_ID\s+"([^"]+)"\)', text)
        if match:
            return match.group(1)
    return "MSVC" if os.name == "nt" else "GNU"


def compiler_bin_dir(build_dir):
    files = glob.glob(os.path.join(build_dir, "CMakeFiles", "*", "CMakeCXXCompiler.cmake"))
    for path in files:
        try:
            text = open(path, encoding="utf-8").read()
        except OSError:
            continue
        match = re.search(r'set\(CMAKE_CXX_COMPILER\s+"([^"]+)"\)', text)
        if match:
            compiler = match.group(1).strip()
            if os.path.isfile(compiler):
                return os.path.dirname(compiler)
    return None


def training_environment(build_dir, compiler):
    env = os.environ.copy()
    if compiler == "MSVC":
        # The instrumented binaries import pgort140.dll from the MSVC toolchain
        # bin directory; a plain shell does not have that on PATH.
        bin_dir = compiler_bin_dir(build_dir)
        if bin_dir:
            env["PATH"] = bin_dir + os.pathsep + env.get("PATH", "")
    return env


def find_llvm_profdata(explicit):
    candidates = []
    if explicit:
        candidates.append(explicit)
    env = os.environ.get("AR_LLVM_PROFDATA")
    if env:
        candidates.append(env)
    for name in ("llvm-profdata", "llvm-profdata-20", "llvm-profdata-19",
                 "llvm-profdata-18", "llvm-profdata-17", "llvm-profdata-16"):
        found = shutil.which(name)
        if found:
            candidates.append(found)
    for candidate in candidates:
        if candidate and (os.path.isfile(candidate) or shutil.which(candidate)):
            return candidate
    if sys.platform == "darwin" and shutil.which("xcrun"):
        return "xcrun llvm-profdata"
    return None


def configure_command(options, mode):
    command = [
        "cmake",
        "-S", ROOT,
        "-B", options.build_dir,
        "-DCMAKE_BUILD_TYPE=" + options.config,
        "-DAR_PGO_MODE=" + mode,
        "-DAR_PGO_PROFILE_DIR=" + options.profile_dir,
        "-DAR_SIMD_ARCH=" + options.simd_arch,
        "-DAR_BUILD_BENCH=" + ("OFF" if options.no_bench else "ON"),
    ]
    if options.generator:
        command += ["-G", options.generator]
    if options.tbb_install_dir:
        command.append("-DAR_TBB_INSTALL_DIR=" + os.path.abspath(options.tbb_install_dir))
    for extra in options.cmake_arg or []:
        command.append(extra)
    return command


def build_command(options):
    return ["cmake", "--build", options.build_dir, "--config", options.config,
            "--parallel", str(options.parallel)]


def build_outputs(options):
    run(configure_command(options, options.mode_for_configure), timeout=600)
    run(build_command(options), timeout=options.build_timeout)


def training_commands(options, cli, bench, work_dir):
    files = {name: os.path.join(work_dir, name) for name in (
        "hard_surface.obj", "organic.obj", "multi_island.obj",
        "ico5.obj", "ico6.obj", "textured.glb")}
    out_dir = os.path.join(work_dir, "out")
    os.makedirs(out_dir, exist_ok=True)
    commands = [
        [cli, "--input", files["hard_surface.obj"],
         "--output", os.path.join(out_dir, "hard_surface.obj"),
         "--target-quads", "4000", "--preset", "hard-surface"],
        [cli, "--input", files["organic.obj"],
         "--output", os.path.join(out_dir, "organic.obj"),
         "--target-quads", "5000", "--preset", "organic"],
        [cli, "--input", files["multi_island.obj"],
         "--output", os.path.join(out_dir, "multi_island.obj"),
         "--target-quads", "4000", "--output-format", "obj"],
        [cli, "--input", files["textured.glb"],
         "--output", os.path.join(out_dir, "textured.glb"),
         "--target-quads", "800", "--bake-textures", "--bake-res", "512"],
    ]
    if bench:
        commands += [
            [bench, "--input", files["ico6.obj"], "--target-quads", "6000",
             "--repeat", "1", "--threads", "0"],
            [bench, "--input", files["ico5.obj"], "--target-quads", "3000",
             "--repeat", "1", "--threads", "0"],
        ]
    return commands


def merge_profiles(options, build_dir, compiler):
    profile_dir = options.profile_dir
    if compiler == "MSVC":
        pgds = glob.glob(os.path.join(profile_dir, "*.pgd"))
        pgcs = sorted(glob.glob(os.path.join(build_dir, "dist", "*.pgc"))
                      + glob.glob(os.path.join(profile_dir, "*.pgc")))
        if not pgcs:
            raise SystemExit("[pgo] MSVC training produced no .pgc files under "
                             + os.path.join(build_dir, "dist"))
        bin_dir = compiler_bin_dir(build_dir)
        pgomgr = shutil.which("pgomgr")
        if not pgomgr and bin_dir:
            candidate = os.path.join(bin_dir, "pgomgr.exe" if os.name == "nt" else "pgomgr")
            if os.path.isfile(candidate):
                pgomgr = candidate
        if not pgomgr:
            raise SystemExit("[pgo] pgomgr not found next to the MSVC compiler; "
                             "run from a Visual Studio developer prompt")
        merged = 0
        for pgc in pgcs:
            stem = os.path.basename(pgc).split("!", 1)[0]
            target_pgd = os.path.join(profile_dir, stem + ".pgd")
            if not os.path.isfile(target_pgd):
                raise SystemExit("[pgo] training data %s has no matching %s"
                                 % (pgc, target_pgd))
            run([pgomgr, "/merge", pgc, target_pgd], timeout=300, quiet=True)
            os.remove(pgc)
            merged += 1
        print("[pgo] MSVC merged %d .pgc into %d .pgd via pgomgr"
              % (merged, len(pgds)), flush=True)
        return
    if compiler in ("Clang", "AppleClang"):
        raw = sorted(glob.glob(os.path.join(profile_dir, "**", "*.profraw"), recursive=True))
        if not raw:
            raise SystemExit("[pgo] Clang training produced no .profraw files in " + profile_dir)
        tool = find_llvm_profdata(options.llvm_profdata)
        if not tool:
            raise SystemExit("[pgo] llvm-profdata not found; pass --llvm-profdata PATH")
        output = os.path.join(profile_dir, "merged.profdata")
        prefix = tool.split() if " " in tool else [tool]
        run(prefix + ["merge", "-output", output] + raw, timeout=600)
        print("[pgo] merged %d .profraw -> %s" % (len(raw), output), flush=True)
        return
    if compiler == "GNU":
        gcda = glob.glob(os.path.join(profile_dir, "**", "*.gcda"), recursive=True)
        if not gcda:
            raise SystemExit("[pgo] GCC training produced no .gcda files in " + profile_dir)
        print("[pgo] GCC collected %d .gcda files in %s" % (len(gcda), profile_dir), flush=True)
        return
    raise SystemExit("[pgo] unsupported compiler for profile merge: " + compiler)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--build-dir", default=os.path.join(ROOT, "build", "pgo"))
    parser.add_argument("--profile-dir", default=None,
                        help="profile directory (default: <build-dir>/pgo-profile)")
    parser.add_argument("--work-dir", default=os.path.join(ROOT, "build", "pgo-work"))
    parser.add_argument("--config", default="Release")
    parser.add_argument("--generator", default=None,
                        help="CMake generator (default: CMake's platform default)")
    parser.add_argument("--parallel", type=int, default=6)
    parser.add_argument("--simd-arch", default="AVX2", choices=["OFF", "AVX2", "NATIVE"])
    parser.add_argument("--tbb-install-dir", default=None,
                        help="oneTBB install prefix (default: repo build/tbb/install)")
    parser.add_argument("--llvm-profdata", default=None,
                        help="llvm-profdata executable (Clang only)")
    parser.add_argument("--repeat", type=int, default=1,
                        help="run each training command this many times")
    parser.add_argument("--no-bench", action="store_true",
                        help="do not build/train arbench (CLI workloads only)")
    parser.add_argument("--build-timeout", type=int, default=3600,
                        help="seconds allowed for each build step")
    parser.add_argument("--cmake-arg", action="append", default=[],
                        help="extra -D... argument forwarded to both configures")
    options = parser.parse_args()
    options.build_dir = os.path.abspath(options.build_dir)
    if options.profile_dir is None:
        options.profile_dir = os.path.join(options.build_dir, "pgo-profile")
    options.profile_dir = os.path.abspath(options.profile_dir)
    options.work_dir = os.path.abspath(options.work_dir)
    options.mode_for_configure = "GENERATE"

    print("[pgo] build dir:   " + options.build_dir)
    print("[pgo] profile dir: " + options.profile_dir)
    print("[pgo] work dir:    " + options.work_dir)

    if os.path.isdir(options.profile_dir):
        shutil.rmtree(options.profile_dir)
    os.makedirs(options.profile_dir, exist_ok=True)
    if os.path.isdir(options.work_dir):
        shutil.rmtree(options.work_dir)
    os.makedirs(options.work_dir, exist_ok=True)

    fixtures = [sys.executable, os.path.join(ROOT, "scripts", "pgo_workloads.py"),
                "--out", options.work_dir]
    run(fixtures, timeout=600)

    options.mode_for_configure = "GENERATE"
    # A cleaned profile directory needs a fresh /LTCG:PGI link so the .pgd is
    # recreated; removing the executable is enough and keeps all .obj files.
    for name in ("autoremesher",) + (() if options.no_bench else ("arbench",)):
        stale = find_binary(options.build_dir, name)
        if stale:
            os.remove(stale)
    for stale_pgc in glob.glob(os.path.join(options.build_dir, "dist", "*.pgc")):
        os.remove(stale_pgc)
    build_outputs(options)
    compiler = compiler_id(options.build_dir)
    print("[pgo] compiler: " + compiler, flush=True)

    cli = find_binary(options.build_dir, "autoremesher")
    if not cli:
        raise SystemExit("[pgo] autoremesher binary not found under " + options.build_dir)
    bench = None if options.no_bench else find_binary(options.build_dir, "arbench")
    if not options.no_bench and not bench:
        raise SystemExit("[pgo] arbench binary not found under " + options.build_dir)

    commands = training_commands(options, cli, bench, options.work_dir)
    env = training_environment(options.build_dir, compiler)
    for _ in range(max(1, options.repeat)):
        for command in commands:
            run(command, cwd=options.work_dir, timeout=900, quiet=True, env=env)
            print("[pgo] trained: " + os.path.basename(command[0]) + " "
                  + " ".join(os.path.basename(part) if os.path.isabs(part) else part
                             for part in command[1:6]), flush=True)

    merge_profiles(options, options.build_dir, compiler)

    options.mode_for_configure = "USE"
    run(configure_command(options, "USE"), timeout=600)
    run(build_command(options), timeout=options.build_timeout)

    result = run([cli, "--version"], cwd=options.work_dir, timeout=120)
    print("[pgo] USE binary: " + (result.stdout.strip() or cli), flush=True)
    print("[pgo] PGO closed loop complete", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
