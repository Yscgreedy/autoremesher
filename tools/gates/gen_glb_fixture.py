#!/usr/bin/env python3
"""Write a GLB from one CLI run, then assert its quad block matches that OBJ.

tools/glb_quads.py is the only reader of the AR_quads block the GLB writer emits
(src/cli/cli_mesh_io.cpp, README.md:23), but it needs a .glb on disk and the
repository tracks no mesh assets (git ls-files '*.obj' = 0).  That made the reader
untestable outside a machine that happens to keep assets somewhere -- so this
fixture builds its own:

  1. write the sphere fixture (tools/smoke_cli.py:write_sphere, no asset needed);
  2. run the CLI once with --output-format both, which writes <name>.obj and
     <name>.glb from the same mesh (src/cli/main.cpp:473-490);
  3. run tools/glb_quads.py <name>.glb --compare <name>.obj and require both its
     exit code (quad share within 0.1 pp, glb_quads.py:114-115) and its stronger
     statement "face list identical: yes" (:111-113).

Nothing here re-implements the reader: the pass/fail verdict is glb_quads.py's.

Usage
    python tools/gates/gen_glb_fixture.py [--exe PATH] [--target-quads N] [--keep DIR]

Exit codes: 0 the GLB reproduces the OBJ face list, 1 it does not, 2 usage/IO
(the binary is missing or a run could not be started).
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
ROOT = os.path.dirname(TOOLS)
DEFAULT_BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")
READER = os.path.join(TOOLS, "glb_quads.py")

sys.path.insert(0, TOOLS)
from smoke_cli import write_sphere  # noqa: E402  (one fixture, the same sphere)


def report(stream, text):
    if text:
        stream.write(text if text.endswith("\n") else text + "\n")


def main():
    parser = argparse.ArgumentParser(description="GLB quad-block gate on the built-in fixture.")
    parser.add_argument("--exe", default=DEFAULT_BIN, help="autoremesher binary (default %s)" % DEFAULT_BIN)
    parser.add_argument("--target-quads", type=int, default=2000)
    parser.add_argument("--keep", metavar="DIR", help="keep the artifacts here instead of a temp dir")
    options = parser.parse_args()

    binary = options.exe if os.path.isabs(options.exe) else os.path.join(ROOT, options.exe)
    if not os.path.isfile(binary):
        print("glb-fixture: binary not found: %s" % options.exe, file=sys.stderr)
        return 2

    workspace = options.keep or tempfile.mkdtemp(prefix="glb_fixture_")
    if not os.path.isdir(workspace):
        os.makedirs(workspace)
    try:
        model = os.path.join(workspace, "sphere.obj")
        write_sphere(model)
        output = os.path.join(workspace, "sphere_quads.obj")
        arguments = [binary, "--input", model, "--output", output,
                     "--target-quads", str(options.target_quads),
                     "--output-format", "both", "--quiet"]
        print("glb-fixture: %s" % " ".join(arguments))
        finished = subprocess.run(arguments, capture_output=True, text=True)
        if finished.returncode != 0:
            report(sys.stderr, finished.stdout)
            report(sys.stderr, finished.stderr)
            print("glb-fixture: CLI exited %d" % finished.returncode, file=sys.stderr)
            return 2
        glb = os.path.splitext(output)[0] + ".glb"
        for path in (output, glb):
            if not os.path.isfile(path):
                print("glb-fixture: --output-format both did not write %s" % path, file=sys.stderr)
                return 2

        compared = subprocess.run([sys.executable, READER, glb, "--compare", output],
                                  capture_output=True, text=True)
        report(sys.stdout, compared.stdout)
        report(sys.stderr, compared.stderr)
        if compared.returncode != 0:
            print("glb-fixture: glb_quads.py exited %d" % compared.returncode, file=sys.stderr)
            return 1
        if "face list identical: yes" not in compared.stdout:
            print("glb-fixture: glb_quads.py did not report an identical face list",
                  file=sys.stderr)
            return 1
        print("glb-fixture: PASS (AR_quads reproduces the OBJ face list)")
        return 0
    finally:
        if not options.keep:
            shutil.rmtree(workspace, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
