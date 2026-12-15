#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""rigged-deform 真实夹具链路运行器（#261，标准库，只读+临时产物）。

用真实 CLI 的 `--intent rigged-deform --export-skin` 流程对 rigged GLB 重拓扑，
得到 OBJ + 文本 .skin 侧车，再逐姿态调用 downstream_deform.py 测量。
不依赖外部 DCC，不修改仓库资产；输出为可复算 JSON（无时间戳/绝对路径）。

夹具查找/生成顺序（显式 --input 优先）：
  1. <repo>/build/local-assets/rigged/Fox.glb
  2. <repo>/build/local-assets/rigged/CesiumMan.glb
  3. <repo>/audit/fixtures/skinned_multi_material.glb（tracked 小型 rigged GLB）
  4. 若以上都不存在，用 tracked 工具 tools/fixtures/make_glb_fixture.py 在
     workdir 重新生成 skinned_multi_material.glb（确定性、无需网络/外部资产）。

CLI 查找顺序（显式 --bin 优先）：环境变量 AUTOREMESHER_BIN，然后
build/cli/dist/autoremesher[.exe]、build/merged/dist/autoremesher[.exe]。

侧车桥接语义（与 docs/cli-protocol.md / src/cli/cli_skin.cpp 一致）：
  * CLI --export-skin 只写注释头 + `w <vertex> <joint> <weight> ...` 行，不含骨轴
    (`b`) 或 pivot；关节号对应源 GLB `skins[0].joints` 下标。
  * downstream_deform 识别侧车头并允许无 `b` 行：未声明骨轴默认 (0, 1, 0)（与 CLI
    文本 skin 解析器默认一致），权重按行归一化；twist 绕骨轴，bend/joint 绕由骨轴
    确定性生成的正交铰链轴（可用 --bend-axis 覆盖），pivot 默认取混合区质心
    w(1-w)（可用 --joint-pivot 覆盖）。二进制 .glb 仍不能作为 --skin 输入。

用法：
    python tools/metrics/rigged_fixture.py \
        --input audit/fixtures/skinned_multi_material.glb \
        --target-quads 16 --modes twist,bend,joint --angles 0,15,30,45 \
        --json out.json --quiet
    python tools/metrics/rigged_fixture.py --input build/local-assets/rigged/Fox.glb \
        --target-quads 200 --angles 0,30 --json fox.json

退出码: 0 正常 / 2 输入、CLI 或下游工具错误。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(HERE))
DOWNSTREAM_SCRIPT = os.path.join(HERE, "downstream_deform.py")
TOOL_NAME = "rigged_fixture"
TOOL_VERSION = 1

FIXTURE_CANDIDATES = (
    ("build/local-assets/rigged/Fox.glb", "local-assets:Fox.glb"),
    ("build/local-assets/rigged/CesiumMan.glb", "local-assets:CesiumMan.glb"),
    ("audit/fixtures/skinned_multi_material.glb", "tracked:skinned_multi_material.glb"),
)
FIXTURE_GENERATOR = "tools/fixtures/make_glb_fixture.py"
CLI_CANDIDATES = (
    "build/cli/dist/autoremesher.exe",
    "build/cli/dist/autoremesher",
    "build/merged/dist/autoremesher.exe",
    "build/merged/dist/autoremesher",
)
MODES = ("twist", "bend", "joint")


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def display_path(path, root=None):
    root = os.path.abspath(root or REPO_ROOT)
    absolute = os.path.abspath(path)
    try:
        rel = os.path.relpath(absolute, root)
    except ValueError:
        rel = ""
    if rel and not rel.startswith("..") and not os.path.isabs(rel):
        return rel.replace(os.sep, "/")
    return os.path.basename(absolute)


def check_glb(path):
    if not os.path.isfile(path):
        raise ValueError("rigged fixture not found: %s" % path)
    with open(path, "rb") as fh:
        magic = fh.read(4)
    if magic != b"glTF":
        raise ValueError("rigged fixture must be a binary .glb (glTF magic): %s" % path)


def _python_env():
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    return env


def resolve_fixture(explicit=None, root=None, workdir=None, generator=None):
    """按文档顺序返回 {"path", "lookup", "input"}；必要时从 tracked 工具重建。"""
    root = os.path.abspath(root or REPO_ROOT)
    if explicit:
        path = os.path.abspath(explicit)
        check_glb(path)
        return {"path": path, "lookup": "explicit",
                "input": display_path(path, root)}
    for rel, label in FIXTURE_CANDIDATES:
        path = os.path.join(root, rel)
        if os.path.isfile(path):
            check_glb(path)
            return {"path": path, "lookup": label,
                    "input": rel.replace(os.sep, "/")}
    if workdir is None:
        raise ValueError("no rigged fixture found and no workdir available to generate one")
    gen = generator or os.path.join(root, FIXTURE_GENERATOR)
    if not os.path.isfile(gen):
        raise ValueError("no rigged fixture found and tracked generator missing: %s" % gen)
    os.makedirs(workdir, exist_ok=True)
    out = os.path.join(workdir, "skinned_multi_material.glb")
    proc = subprocess.run([sys.executable, gen, "--output", out],
                          cwd=workdir, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", env=_python_env())
    if proc.returncode != 0 or not os.path.isfile(out):
        detail = (proc.stderr or proc.stdout or "").strip()[-400:]
        raise ValueError("fixture generation failed (rc=%d): %s" % (proc.returncode, detail))
    check_glb(out)
    return {"path": out, "lookup": "generated:" + FIXTURE_GENERATOR,
            "input": "generated:skinned_multi_material.glb"}


def find_cli_bin(explicit=None, root=None):
    root = os.path.abspath(root or REPO_ROOT)
    if explicit:
        if not os.path.isfile(explicit):
            raise ValueError("CLI binary not found: %s" % explicit)
        return os.path.abspath(explicit)
    env_bin = os.environ.get("AUTOREMESHER_BIN")
    if env_bin:
        if not os.path.isfile(env_bin):
            raise ValueError("AUTOREMESHER_BIN points to a missing file: %s" % env_bin)
        return os.path.abspath(env_bin)
    for rel in CLI_CANDIDATES:
        path = os.path.join(root, rel)
        if os.path.isfile(path):
            return path
    return None


def read_cli_version(bin_path, cwd):
    try:
        proc = subprocess.run([bin_path, "--version"], cwd=cwd,
                              capture_output=True, text=True, encoding="utf-8",
                              errors="replace", env=_python_env())
    except OSError:
        return None
    text = (proc.stdout or "") + (proc.stderr or "")
    match = re.search(r"AutoRemesher\s+(\S+)", text)
    return match.group(1) if match else None


def run_remesh(cli_bin, workdir, source_glb, target_quads, intent, threads):
    """复制输入为 workdir/input.glb，运行真实 CLI，返回 (cli_args, obj_info, skin_info)。"""
    if target_quads < 1:
        raise ValueError("--target-quads must be >= 1")
    if threads < 1:
        raise ValueError("--threads must be >= 1")
    if not intent:
        raise ValueError("--intent must be non-empty")
    os.makedirs(workdir, exist_ok=True)
    input_copy = os.path.join(workdir, "input.glb")
    if os.path.abspath(source_glb) != os.path.abspath(input_copy):
        shutil.copyfile(source_glb, input_copy)
    obj_name = "remeshed.obj"
    skin_name = "remeshed.skin"
    for name in (obj_name, skin_name):
        stale = os.path.join(workdir, name)
        if os.path.exists(stale):
            os.remove(stale)
    cli_args = ["--input", "input.glb", "--output", obj_name,
                "--target-quads", str(int(target_quads)), "--intent", intent,
                "--export-skin", skin_name, "--threads", str(int(threads)),
                "--log-level", "quiet"]
    proc = subprocess.run([cli_bin] + cli_args, cwd=workdir,
                          capture_output=True, text=True, encoding="utf-8",
                          errors="replace", env=_python_env())
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()[-400:]
        raise ValueError("CLI remesh failed (rc=%d): %s" % (proc.returncode, detail))
    obj_path = os.path.join(workdir, obj_name)
    skin_path = os.path.join(workdir, skin_name)
    if not os.path.isfile(obj_path):
        raise ValueError("CLI did not write the output OBJ")
    if not os.path.isfile(skin_path):
        raise ValueError("--export-skin produced no sidecar (skin transfer may have failed)")
    with open(skin_path, "r", encoding="utf-8") as fh:
        header = fh.read(256)
    if "# AutoRemesher output skin" not in header or "# w <vertex> <joint> <weight>" not in header:
        raise ValueError("exported .skin is not an AutoRemesher output sidecar")
    obj_info = {"name": obj_name, "sha256": sha256_file(obj_path),
                "bytes": os.path.getsize(obj_path)}
    skin_info = {"name": skin_name, "sha256": sha256_file(skin_path),
                 "bytes": os.path.getsize(skin_path),
                 "has_bone_axes": any(line.startswith("b ") for line in header.splitlines())}
    return cli_args, obj_info, skin_info


def strict_loads(text):
    def bad(token):
        raise ValueError("non-finite JSON token: %s" % token)
    return json.loads(text, parse_constant=bad)


def angle_token(angle):
    value = float(angle)
    if not math.isfinite(value):
        raise ValueError("--angles must be finite")
    text = ("%.12g" % value)
    return text, value


def run_downstream_pose(workdir, mode, angle_arg, report_name, joint=None,
                        bend_axis=None, joint_pivots=None):
    cmd = [sys.executable, DOWNSTREAM_SCRIPT, "--obj", "remeshed.obj",
           "--skin", "remeshed.skin", "--mode", mode, "--angle-deg", angle_arg]
    if joint is not None:
        cmd += ["--joint", str(int(joint))]
    if bend_axis:
        cmd += ["--bend-axis", bend_axis]
    for pivot in joint_pivots or []:
        cmd += ["--joint-pivot", pivot]
    cmd += ["--quiet", "--json", report_name]
    proc = subprocess.run(cmd, cwd=workdir, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", env=_python_env())
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()[-400:]
        raise ValueError("downstream_deform failed for %s %s (rc=%d): %s"
                         % (mode, angle_arg, proc.returncode, detail))
    path = os.path.join(workdir, report_name)
    with open(path, "r", encoding="utf-8") as fh:
        return strict_loads(fh.read())


def pose_summary(mode, angle, report):
    metrics = report["metrics"]
    return {
        "mode": mode,
        "angle_deg": angle,
        "volume_ratio": metrics["volume"]["ratio"],
        "area_ratio": metrics["area"]["ratio"],
        "edge_stretch_p95": metrics["edge_stretch"]["p95"],
        "edge_stretch_p95_abs_dev": metrics["edge_stretch"]["p95_abs_dev"],
        "distortion_p95_deg": metrics["quad_distortion"]["distortion_p95_deg"],
        "collapse": metrics["joint_collapse"]["collapse"],
    }


def parse_modes(text):
    modes = [token.strip() for token in str(text).split(",") if token.strip()]
    if not modes:
        raise ValueError("--modes must list at least one mode")
    for mode in modes:
        if mode not in MODES:
            raise ValueError("unsupported mode '%s' (choose twist|bend|joint)" % mode)
    return modes


def parse_angles(text):
    tokens = [token.strip() for token in str(text).split(",") if token.strip()]
    if not tokens:
        raise ValueError("--angles must list at least one angle")
    out = []
    for token in tokens:
        arg, value = angle_token(token)
        out.append((arg, value))
    return out


def build_report(args):
    workdir_arg = os.path.abspath(args.workdir) if args.workdir else None
    if workdir_arg:
        os.makedirs(workdir_arg, exist_ok=True)
        workdir = workdir_arg
        cleanup = False
    else:
        workdir = tempfile.mkdtemp(prefix="rigged_fixture_")
        cleanup = True
    try:
        modes = parse_modes(args.modes)
        angles = parse_angles(args.angles)
        if args.target_quads < 1:
            raise ValueError("--target-quads must be >= 1")
        if args.threads < 1:
            raise ValueError("--threads must be >= 1")
        fixture = resolve_fixture(explicit=args.input, root=REPO_ROOT,
                                  workdir=workdir)
        cli_bin = find_cli_bin(explicit=args.bin, root=REPO_ROOT)
        if cli_bin is None:
            raise ValueError("CLI binary not found (build the CLI or pass --bin; "
                             "searched: AUTOREMESHER_BIN, %s)" % ", ".join(CLI_CANDIDATES))
        fixture_sha = sha256_file(fixture["path"])
        fixture_bytes = os.path.getsize(fixture["path"])
        cli_args, obj_info, skin_info = run_remesh(
            cli_bin, workdir, fixture["path"], int(args.target_quads),
            args.intent, int(args.threads))
        cli_version = read_cli_version(cli_bin, workdir)
        poses = []
        summary = []
        index = 0
        for mode in modes:
            for angle_arg, angle in angles:
                index += 1
                report_name = "report_%03d.json" % index
                report = run_downstream_pose(
                    workdir, mode, angle_arg, report_name, joint=args.joint,
                    bend_axis=args.bend_axis, joint_pivots=args.joint_pivot)
                poses.append({"mode": mode, "angle_deg": angle, "report": report})
                summary.append(pose_summary(mode, angle, report))
        record = {
            "tool": TOOL_NAME,
            "version": TOOL_VERSION,
            "fixture": {
                "input": fixture["input"],
                "lookup": fixture["lookup"],
                "sha256": fixture_sha,
                "bytes": fixture_bytes,
            },
            "remesh": {
                "intent": args.intent,
                "target_quads": int(args.target_quads),
                "threads": int(args.threads),
                "cli_version": cli_version,
                "cli_args": cli_args,
                "obj": obj_info,
                "skin": skin_info,
            },
            "downstream_options": {
                "joint": args.joint,
                "bend_axis": args.bend_axis,
                "joint_pivot": list(args.joint_pivot or []),
            },
            "poses": poses,
            "summary": summary,
        }
        return record
    finally:
        if cleanup:
            shutil.rmtree(workdir, ignore_errors=True)


def render_json(record):
    return json.dumps(record, ensure_ascii=False, indent=2, sort_keys=True,
                      allow_nan=False) + "\n"


def build_parser():
    parser = argparse.ArgumentParser(
        prog="rigged_fixture.py",
        description="rigged GLB -> 真实 CLI --intent rigged-deform --export-skin -> "
                    "OBJ+.skin -> downstream_deform 姿态测量（确定性 JSON）。")
    parser.add_argument("--input", default=None,
                        help="rigged GLB；省略时按 Fox -> CesiumMan -> tracked fixture -> 生成")
    parser.add_argument("--bin", default=None, help="autoremesher CLI 路径")
    parser.add_argument("--workdir", default=None, help="保留产物的目录（默认临时目录并清理）")
    parser.add_argument("--target-quads", type=int, default=200, help="目标四边面数（默认 200）")
    parser.add_argument("--intent", default="rigged-deform", help="CLI --intent（默认 rigged-deform）")
    parser.add_argument("--threads", type=int, default=1, help="CLI --threads（默认 1，保确定性）")
    parser.add_argument("--modes", default="twist,bend,joint",
                        help="逗号分隔姿态模式（twist,bend,joint）")
    parser.add_argument("--angles", default="0,15,30",
                        help="逗号分隔角度（度），对每个 mode 逐一测量")
    parser.add_argument("--joint", type=int, default=None,
                        help="传给 downstream_deform 的 --joint（默认其最后一个关节）")
    parser.add_argument("--bend-axis", default=None, metavar="X,Y,Z",
                        help="传给 downstream_deform 的 --bend-axis")
    parser.add_argument("--joint-pivot", action="append", default=[], metavar="J:X,Y,Z",
                        help="传给 downstream_deform 的 --joint-pivot，可重复")
    parser.add_argument("--json", default=None, metavar="PATH", help="写入 JSON 文件")
    parser.add_argument("--quiet", action="store_true", help="不输出到 stdout（配合 --json）")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        record = build_report(args)
        text = render_json(record)
        if args.json:
            out_dir = os.path.dirname(os.path.abspath(args.json))
            if out_dir and not os.path.isdir(out_dir):
                raise ValueError("output directory does not exist: %s" % out_dir)
            with open(args.json, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(text)
        if not args.quiet:
            sys.stdout.write(text)
    except (ValueError, OSError) as exc:
        sys.stderr.write("[rigged_fixture] error: %s\n" % exc)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
