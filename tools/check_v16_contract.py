#!/usr/bin/env python3
"""v1.6 contract checks: R14 (--uv-margin), R16 (--uv-mode seam), R17, R18/R19.

Every check here is one line of a consumer acceptance clause, run against a real
binary instead of a header:

  R14  three margins produce three different files; an out-of-range margin exits
       non-zero with a range message; a positive margin never collapses the layout.
  R16  --uv-mode seam keeps the topology of --uv-mode corner (shells, boundary
       edges, non-manifold edges) and says so with uv_mode_seam_is_corner.
  R17  morph.poleOnFeaturePct and uv.{areaDistP99, angleDistP99Deg, texelCv,
       itemsPer1kFaces} are emitted as numbers.
  R18  --uv-split-self-overlap reaches overlap<=1 / seams<=800 per 1k faces and
       writes only vt: v, vn and the face order are identical with the pass off.
  R19  splitCharts / splitFacesPct / overlapIntraIslandPct / overlapCrossIslandPct
       are reported, and intra+cross reassembles overlapPct.
  R22  the withdrawn "texelPerQuad >= 16 at 1024^2" line is replaced by the derived
       answer: suggestedTexelRes16 is a real texture size and is not below
       requiredRes16Texel.  tools/uv_accept.py asserts the same thing.

Usage:
    python tools/check_v16_contract.py --binary build/req20261117/cli/dist/autoremesher.exe \
        --asset build/req20261117/rp_prep_solid.obj --target 20000

Exit code 0 when every requested check passes, 1 otherwise.
"""

import argparse
import hashlib
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from smoke_cli import write_sphere  # noqa: E402


def run(binary, arguments):
    return subprocess.run([binary] + arguments, capture_output=True, text=True)


def events(stdout):
    out = []
    for line in stdout.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            out.append(json.loads(line))
        except ValueError:
            continue
    return out


def result_of(proc):
    for event in events(proc.stdout):
        if event.get("type") == "result":
            return event
    return {}


def md5(path):
    digest = hashlib.md5()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def obj_geometry(path):
    """(v lines, vn lines, face order as raw indices) - the channels a UV pass must not touch."""
    vertices, normals, faces = [], [], []
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            if line.startswith("v "):
                vertices.append(line.rstrip())
            elif line.startswith("vn "):
                normals.append(line.rstrip())
            elif line.startswith("f "):
                corners = line.split()[1:]
                faces.append(tuple(corner.split("/")[0] for corner in corners))
    return vertices, normals, faces


class Report(object):
    def __init__(self):
        self.failures = []
        self.passes = 0

    def check(self, name, ok, detail=""):
        if ok:
            self.passes += 1
            print("  PASS %-52s %s" % (name, detail))
        else:
            self.failures.append("%s %s" % (name, detail))
            print("  FAIL %-52s %s" % (name, detail))


def check_margin(binary, report, workspace):
    print("R14 --uv-margin")
    model = os.path.join(workspace, "sphere.obj")
    write_sphere(model)
    digests = {}
    for label, extra in (("default", []), ("rel-0.5", ["--uv-margin", "-0.5"]),
                         ("rel-6", ["--uv-margin", "-6"]), ("abs0.5", ["--uv-margin", "0.5"])):
        out = os.path.join(workspace, "margin_%s.obj" % label.replace(".", "_"))
        proc = run(binary, ["-i", model, "-o", out, "--target-quads", "800", "--json",
                            "--quiet", "--uv-pack-items", "chart"] + extra)
        report.check("margin %s exits 0" % label, proc.returncode == 0,
                     "rc=%d %s" % (proc.returncode, proc.stderr.strip()[:60]))
        if os.path.isfile(out):
            digests[label] = md5(out)
            layout = result_of(proc).get("uvStats", {})
            if label == "abs0.5":
                report.check("margin +0.5 keeps a layout",
                             float(layout.get("coverageAnalytic") or 0) > 0 and
                             float(layout.get("overlapPct") or 0) >= 0,
                             "coverage=%s overlap=%s" % (layout.get("coverageAnalytic"),
                                                         layout.get("overlapPct")))
    distinct = len(set(digests.values()))
    report.check("three margins give three files", distinct >= 3,
                 "%d distinct of %d" % (distinct, len(digests)))
    for value, limit in (("6", "0..0.5"), ("-41", "-40..0")):
        proc = run(binary, ["-i", model, "-o", os.path.join(workspace, "bad.obj"),
                            "--target-quads", "800", "--uv-margin", value, "--quiet"])
        report.check("margin %s is refused" % value, proc.returncode != 0,
                     "rc=%d %s" % (proc.returncode, proc.stderr.strip()[:70]))
        report.check("margin %s error names the range" % value, limit in proc.stderr,
                     proc.stderr.strip()[:70])
    # The old failure mode: +6 wrote a collapsed layout whose statistics were all 0.
    collapsed = os.path.join(workspace, "bad.obj")
    report.check("margin +6 wrote no collapsed layout", not os.path.isfile(collapsed), collapsed)


def check_seam(binary, report, workspace, asset, target):
    print("R16 --uv-mode seam on %s" % os.path.basename(asset))
    topologies = {}
    for mode in ("corner", "seam"):
        out = os.path.join(workspace, "seam_%s.obj" % mode)
        proc = run(binary, ["-i", asset, "-o", out, "--target-quads", str(target),
                            "--preset", "hard-surface", "--uv-mode", mode, "--json", "--quiet"])
        report.check("seam run %s exits 0" % mode, proc.returncode == 0,
                     "rc=%d" % proc.returncode)
        result = result_of(proc)
        topo = result.get("topology", {}).get("output", {})
        topologies[mode] = topo
        if mode == "seam":
            codes = [event.get("code") for event in events(proc.stdout) if event.get("type") == "warning"]
            report.check("seam warns uv_mode_seam_is_corner",
                         "uv_mode_seam_is_corner" in codes, ",".join(str(c) for c in codes[:4]))
    corner, seam = topologies.get("corner", {}), topologies.get("seam", {})
    for field in ("components", "boundaryEdges", "nonManifoldEdges", "vertices", "faces"):
        report.check("seam %s == corner" % field, corner.get(field) == seam.get(field),
                     "%s vs %s" % (corner.get(field), seam.get(field)))


def check_fields(report, result, label):
    morph = result.get("morph", {})
    uv = result.get("uvStats", {})
    wanted = [("morph.poleOnFeaturePct", morph.get("poleOnFeaturePct")),
              ("uv.areaDistP99", uv.get("areaDistP99")),
              ("uv.angleDistP99Deg", uv.get("angleDistP99Deg")),
              ("uv.texelCv", uv.get("texelCv")),
              ("uv.itemsPer1kFaces", uv.get("itemsPer1kFaces")),
              ("uv.splitCharts", uv.get("splitCharts")),
              ("uv.splitFacesPct", uv.get("splitFacesPct")),
              ("uv.overlapIntraIslandPct", uv.get("overlapIntraIslandPct")),
              ("uv.overlapCrossIslandPct", uv.get("overlapCrossIslandPct")),
              ("uv.overlapTarget", uv.get("overlapTarget")),
              ("uv.overlapTargetReached", uv.get("overlapTargetReached")),
              ("flow.creaseCoverageSourceToOutputPct", result.get("flow", {}).get("creaseCoverageSourceToOutputPct")),
              ("flow.creaseCoverageOutputToSourcePct", result.get("flow", {}).get("creaseCoverageOutputToSourcePct"))]
    for name, value in wanted:
        report.check("%s present (%s)" % (name, label), value is not None, str(value))


def check_split(binary, report, workspace, asset, target):
    print("R18/R19 --uv-split-self-overlap on %s" % os.path.basename(asset))
    runs = {}
    for label, extra in (("on", []), ("off", ["--no-uv-split-self-overlap"])):
        out = os.path.join(workspace, "split_%s.obj" % label)
        proc = run(binary, ["-i", asset, "-o", out, "--target-quads", str(target),
                            "--preset", "hard-surface", "--uv-pack-items", "chart",
                            "--json", "--quiet"] + extra)
        report.check("split %s exits 0" % label, proc.returncode == 0, "rc=%d" % proc.returncode)
        runs[label] = (out, result_of(proc))
    out_on, result_on = runs["on"]
    out_off, _ = runs["off"]
    uv = result_on.get("uvStats", {})
    report.check("overlapPct <= 1", float(uv.get("overlapPct") or 100) <= 1.0, str(uv.get("overlapPct")))
    report.check("seamsPer1kFaces <= 800", float(uv.get("seamsPer1kFaces") or 1e9) <= 800.0,
                 str(uv.get("seamsPer1kFaces")))
    # R22 withdrew "texelPerQuad >= 16 at 1024^2": on these assets coverage is
    # 0.18-0.25, so 16 texels per face needs a texture of 1141-1315 beside it and no
    # 1024 texture can provide it.  That is a budget statement, not a packing defect,
    # so the requirement asks for the derived answer instead: the suggested
    # resolution must be a real texture size and must not be below what 16 texels per
    # face requires.  tools/uv_accept.py asserts the same line in its R22 section;
    # the two used to contradict each other and the manifest said so.
    required_texel = float(uv.get("requiredRes16Texel") or 0)
    suggested_texel = float(uv.get("suggestedTexelRes16") or 0)
    texel_ladder = (1024.0, 1536.0, 2048.0, 4096.0)
    report.check("suggestedTexelRes16 >= requiredRes16Texel", suggested_texel >= required_texel,
                 "suggested %s, required %s" % (suggested_texel, required_texel))
    report.check("suggestedTexelRes16 is a texture size",
                 suggested_texel in texel_ladder or suggested_texel > 4096.0,
                 "%s of %s (or above the ladder)" % (suggested_texel, texel_ladder))
    intra = float(uv.get("overlapIntraIslandPct") or 0)
    cross = float(uv.get("overlapCrossIslandPct") or 0)
    report.check("intra + cross == overlapPct", abs(intra + cross - float(uv.get("overlapPct") or 0)) <= 0.15,
                 "%.3f + %.3f vs %.3f" % (intra, cross, float(uv.get("overlapPct") or 0)))
    if os.path.isfile(out_on) and os.path.isfile(out_off):
        on_v, on_vn, on_f = obj_geometry(out_on)
        off_v, off_vn, off_f = obj_geometry(out_off)
        report.check("v identical with the pass off", on_v == off_v, "%d lines" % len(on_v))
        report.check("vn identical with the pass off", on_vn == off_vn, "%d lines" % len(on_vn))
        report.check("face order identical with the pass off", on_f == off_f, "%d faces" % len(on_f))
    check_fields(report, result_on, os.path.basename(asset))


def main():
    parser = argparse.ArgumentParser(description="v1.6 contract checks (R14/R16/R17/R18/R19).")
    parser.add_argument("--binary", default=os.path.join("build", "cli", "dist", "autoremesher.exe"))
    parser.add_argument("--asset", action="append", default=[],
                        help="OBJ to run the seam/split checks on (repeatable)")
    parser.add_argument("--target", type=int, default=20000)
    parser.add_argument("--skip-margin", action="store_true")
    options = parser.parse_args()

    report = Report()
    workspace = tempfile.mkdtemp(prefix="v16_contract_")
    print("binary: %s" % os.path.abspath(options.binary))
    if not options.skip_margin:
        check_margin(options.binary, report, workspace)
    for asset in options.asset:
        check_seam(options.binary, report, workspace, asset, options.target)
        check_split(options.binary, report, workspace, asset, options.target)
    print("")
    if report.failures:
        print("contract: FAIL (%d passed, %d failed)" % (report.passes, len(report.failures)))
        for failure in report.failures:
            print("  - " + failure)
        return 1
    print("contract: PASS (%d checks)" % report.passes)
    return 0


if __name__ == "__main__":
    sys.exit(main())
