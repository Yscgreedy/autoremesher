#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AutoRemesher 下游变形/绑定代理基准（#261，numpy-only，只读）。

评估一个四边形网格在确定性线性混合蒙皮（LBS）姿态下的几何保持能力：
体积/面积变化、边长拉伸 p95、四边形畸变（翘曲 + 角变形）以及关节混合区塌陷。

用法
----
合成夹具（默认：闭合方截面梁，z 轴长 4.0）:
    python tools/metrics/downstream_deform.py --mode twist --angle-deg 45
    python tools/metrics/downstream_deform.py --fixture beam --open --mode bend --angle-deg 60
OBJ + 可选 .skin（docs/cli-protocol.md 文本格式；省略 .skin 时按几何主轴生成合成权重）:
    python tools/metrics/downstream_deform.py --obj mesh.obj --skin mesh.skin \
        --mode bend --angle-deg 60 --json out.json
逐关节注入旋转（可重复）:
    --joint-rot 0:10 --joint-rot 1:45

姿态模型（LBS）
---------------
* 每个关节 j 记录单位骨轴 b_j（.skin 的 b 行；合成权重取网格主轴）与权重 w_ij
  （按行归一化，零权重顶点保持不动）。
* 旋转轴：--mode twist 用骨轴 b_j；--mode bend/joint 用与 b_j 正交的铰链轴
  （取与 b_j 最不平行的坐标轴 e，轴 = normalize(cross(b_j, e))；可用 --bend-axis 覆盖）。
* 关节 pivot：默认取混合区加权质心
  p_j = sum_v w_j(v)(1-w_j(v)) p_v / sum_v w_j(v)(1-w_j(v))；退化时退回受影响顶点质心，
  否则整体质心。可用 --joint-pivot J:x,y,z 覆盖。
* 变形：v' = sum_j w_j * (R_j (v - p_j) + p_j)，角度 0 时 R_j = I（零姿态逐位恒等）。
* --weight-gain g (0..1)：把有角度关节的权重乘以 g，释放的权重交给零角度关节
  （若顶点原本没有零角度关节权重，则记到第一个零角度关节——其变换为恒等，效果是
  把该部分位移按 g 缩放）。没有零角度关节时 gain 不生效并给出警告。用于权重注入
  单调性评估；注意 LBS 混合旋转在有效旋转权重 0.5 处收缩最强，gain 在 [0,1] 全区间
  上局部塌陷指标不保证单调，自检测试覆盖 gain∈[0,0.5]。

CLI 侧车桥接（--intent rigged-deform --export-skin）
--------------------------------------------------
* CLI 为输出网格写出的 .skin 只有注释头 + `w <vertex> <joint> <weight> ...` 行
  （src/cli/cli_skin.cpp）；它没有 `b` 骨轴行、也没有 pivot/骨骼位置行，且按格式
  约定不是 CLI 自己的 --skin-map 输入。downstream_deform 通过注释头
  `# AutoRemesher output skin` / `# this sidecar describes the remeshed mesh`
  认出侧车并允许缺少 `b` 行；普通文本 skin 缺少 `b` 行仍报错，二进制 glTF/GLB
  作为 --skin 仍明确报错。
* 权重：每行按 CLI 顺序列出正权重（默认最多 4 对；若头部写明 `up to eight
  influences each`（CLI --max-bone-influences 8）则读取最多 8 对），关节号即源
  glTF `skins[0].joints` 的下标；与现有文本解析一致，逐行丢弃非正权重、合并重复
  关节并归一化，未覆盖的顶点保持不动。
* 骨轴：`b` 行存在时用其单位向量；未声明关节默认 (0, 1, 0)，与 CLI 文本 skin
  解析器的默认一致（cli_mesh_io.cpp loadSkinningFile）。侧车没有 `b` 行，所以
  所有关节默认 (0, 1, 0)；需要贴合源骨架时可在侧车补 `b` 行（解析器照常读取）或
  用 --bend-axis/--joint-pivot 覆盖姿态轴与 pivot。
* pivot：CLI 文本格式不含 pivot；默认取混合区加权质心 w(1-w)（见上文），可用
  --joint-pivot 覆盖。

指标口径（JSON keys）
--------------------
* volume: 仅当闭合流形边条件（每条无向边恰被 2 个面共享）成立时适用；用扇形三角化
  的有向体积取绝对值。开放/非流形网格 volume.applicable=false 且数值为 null。
* area: Newell 面面积求和；change_pct = (posed/rest - 1) * 100。
* edge_stretch: 唯一边（所有面边）l_posed / l_rest；p95 为主指标（1 = 不变），
  另给 p95_abs_dev = p95(|ratio - 1|)、max/min/p50/mean。
* quad_distortion: 仅四边形。warp_deg = 沿对角 (0,2) 两个三角形法线夹角；
  corner_angle_dev_deg = 四个内角相对静止姿态的最大绝对变化；每面畸变
  distortion_deg = max(warp_deg, corner_angle_dev_deg)，主指标 distortion_p95_deg。
* joint_collapse: 混合顶点 = 至少有两个权重 > 1e-6 的顶点；混合四边形 = 含至少一个
  混合顶点的四边形。area_ratio = Newell 面积比（posed/rest），取最小值，
  collapse = max(0, 1 - min area_ratio)（最严重局部面积塌陷比例）。无混合四边形时不适用。

退出码: 0 正常 / 2 输入或参数错误。输出为确定性 JSON（无时间戳/绝对路径依赖）。
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import mesh_metrics as mm  # noqa: E402
import downstream_common as dc  # noqa: E402

TOOL_NAME = "downstream_deform"
TOOL_VERSION = 1
BLEND_WEIGHT_EPS = 1e-6
ROT_EPS = 1e-12

DEFORM_DEFINITIONS = {
    "volume": "Signed volume ratio posed/rest for closed manifold meshes; null and applicable=false for open/non-manifold meshes.",
    "area": "Total Newell surface area ratio posed/rest and percent change.",
    "edge_stretch": "Unique-edge length ratio posed/rest; p95 is primary, p95_abs_dev = p95(|ratio - 1|).",
    "quad_distortion": "Per-quad distortion_deg = max(diagonal warp angle, max corner angle change); distortion_p95_deg is primary.",
    "joint_collapse": "Min area ratio over quads touching blend vertices (>=2 positive weights); collapse = max(0, 1 - min area ratio).",
    "pose": "Deterministic LBS pose: v' = sum_j w_j * (R_j (v - p_j) + p_j), pivots/axes as documented in the tool docstring.",
}

DEFORM_LIMITATIONS = [
    "LBS linear blend skinning with deterministic synthetic or text .skin weights, not a DCC deformation solver or automatic weight prediction.",
    "Binary .glb/.gltf is not accepted as --skin; CLI-exported .skin text sidecars are bridged by parse_skin_text.",
    "Volume metrics are not applicable to open or non-manifold meshes; joint collapse is not applicable without blend quads.",
    "Weight-gain collapse monotonicity is only tested over gain in [0, 0.5]; LBS blending shrinks most near weight 0.5.",
]

DEFORM_DIRECTIONS = {
    "volume.ratio": dc.metric("metrics.volume.ratio", "ideal", "ratio (posed/rest)", 1.0, "volume", "Volume preservation; 1 means no volume change."),
    "volume.change_pct": dc.metric("metrics.volume.change_pct", "ideal", "percent", 0.0, "volume", "Signed percent volume change; 0 is ideal."),
    "area.ratio": dc.metric("metrics.area.ratio", "ideal", "ratio (posed/rest)", 1.0, "area", "Surface area preservation; 1 is ideal."),
    "area.change_pct": dc.metric("metrics.area.change_pct", "ideal", "percent", 0.0, "area", "Signed percent area change; 0 is ideal."),
    "edge_stretch.p95": dc.metric("metrics.edge_stretch.p95", "ideal", "ratio (posed/rest)", 1.0, "edge_stretch", "95th percentile edge length ratio; 1 is ideal."),
    "edge_stretch.p95_abs_dev": dc.metric("metrics.edge_stretch.p95_abs_dev", "lower", "ratio", 0.0, "edge_stretch", "95th percentile |edge length ratio - 1|."),
    "edge_stretch.max_abs_dev": dc.metric("metrics.edge_stretch.max_abs_dev", "lower", "ratio", 0.0, "edge_stretch", "Max |edge length ratio - 1|."),
    "quad_distortion.distortion_p95_deg": dc.metric("metrics.quad_distortion.distortion_p95_deg", "lower", "degree", 0.0, "quad_distortion", "95th percentile per-quad distortion."),
    "quad_distortion.distortion_max_deg": dc.metric("metrics.quad_distortion.distortion_max_deg", "lower", "degree", 0.0, "quad_distortion", "Max per-quad distortion."),
    "quad_distortion.warp_p95_deg": dc.metric("metrics.quad_distortion.warp_p95_deg", "lower", "degree", 0.0, "quad_distortion", "95th percentile quad diagonal warp."),
    "quad_distortion.corner_angle_dev_p95_deg": dc.metric("metrics.quad_distortion.corner_angle_dev_p95_deg", "lower", "degree", 0.0, "quad_distortion", "95th percentile max corner angle change."),
    "joint_collapse.collapse": dc.metric("metrics.joint_collapse.collapse", "lower", "ratio", 0.0, "joint_collapse", "max(0, 1 - min blend-quad area ratio); 0 means no collapse."),
    "joint_collapse.collapse_pct": dc.metric("metrics.joint_collapse.collapse_pct", "lower", "percent", 0.0, "joint_collapse", "Collapse expressed in percent."),
    "joint_collapse.area_ratio_min": dc.metric("metrics.joint_collapse.area_ratio_min", "ideal", "ratio (posed/rest)", 1.0, "joint_collapse", "Min blend-quad area ratio; 1 is ideal."),
}


# --------------------------------------------------------------------------- #
# 网格容器
# --------------------------------------------------------------------------- #

def make_csr(sizes, idx):
    sizes = np.asarray(sizes, dtype=np.int64)
    idx = np.asarray(idx, dtype=np.int64)
    starts = np.zeros(sizes.size + 1, dtype=np.int64)
    if sizes.size:
        np.cumsum(sizes, out=starts[1:])
    if int(starts[-1]) != int(idx.size):
        raise ValueError("face CSR size mismatch")
    return sizes, starts, idx


def load_obj_mesh(path):
    if not os.path.isfile(path):
        raise ValueError("OBJ not found: %s" % path)
    m = mm.load_obj(path, quiet=True)
    sizes = np.asarray(m.face_sizes, dtype=np.int64)
    idx = np.asarray(m.face_idx, dtype=np.int64)
    starts = np.zeros(sizes.size + 1, dtype=np.int64)
    if sizes.size:
        np.cumsum(sizes, out=starts[1:])
    return {
        "verts": np.asarray(m.verts, dtype=np.float64).copy(),
        "sizes": sizes,
        "starts": starts,
        "idx": idx,
        "warnings": list(m.warnings),
    }


def fixture_beam(segments=16, length=4.0, half_width=0.25, closed=True):
    """方截面梁：沿 z 从 0 到 length，截面 4 边，全四边形；closed 时加两个端盖。"""
    segments = int(segments)
    if segments < 1:
        raise ValueError("--segments must be >= 1")
    if not (length > 0.0) or not (half_width > 0.0):
        raise ValueError("beam length/half-width must be > 0")
    if not (math.isfinite(length) and math.isfinite(half_width)):
        raise ValueError("beam length/half-width must be finite")
    h = float(half_width)
    ring = [(-h, -h), (h, -h), (h, h), (-h, h)]
    verts = []
    for i in range(segments + 1):
        z = float(length) * i / segments
        for x, y in ring:
            verts.append((x, y, z))
    faces = []
    for i in range(segments):
        for k in range(4):
            a = i * 4 + k
            b = i * 4 + (k + 1) % 4
            c = (i + 1) * 4 + (k + 1) % 4
            d = (i + 1) * 4 + k
            faces.append([a, b, c, d])
    if closed:
        faces.append([3, 2, 1, 0])
        top = segments * 4
        faces.append([top, top + 1, top + 2, top + 3])
    verts = np.asarray(verts, dtype=np.float64)
    sizes = np.asarray([len(f) for f in faces], dtype=np.int64)
    idx = np.asarray([v for f in faces for v in f], dtype=np.int64)
    sizes, starts, idx = make_csr(sizes, idx)
    return {"verts": verts, "sizes": sizes, "starts": starts, "idx": idx,
            "warnings": []}


def write_obj(path, verts, sizes, starts, idx):
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("# downstream_deform fixture\n")
        for v in np.asarray(verts, dtype=np.float64):
            fh.write("v %.17g %.17g %.17g\n" % (float(v[0]), float(v[1]), float(v[2])))
        for f in range(int(sizes.size)):
            s = int(starts[f])
            e = int(starts[f + 1])
            fh.write("f " + " ".join(str(int(i) + 1) for i in idx[s:e]) + "\n")


# --------------------------------------------------------------------------- #
# 蒙皮数据
# --------------------------------------------------------------------------- #

def parse_skin_text(path, n_verts, max_influences=4):
    """解析 docs/cli-protocol.md 的 .skin 文本格式。

    b <joint> <dx> <dy> <dz>          关节骨轴（单位化）
    w <vertex> <joint> <weight> ...   每顶点最多 4 对；后续 w 行覆盖前面的同一顶点
    CLI --export-skin 侧车只写注释 + w 行；带 `# AutoRemesher output skin:` 或
    `# this sidecar describes the remeshed mesh` 头时允许无 b 行，未声明关节骨轴
    默认 (0, 1, 0)（与 CLI 文本解析器一致）；头部声明 eight influences 时上限 8。
    返回 (bone_axes (J,3), weights (V,J) 行归一化, info)。
    """
    if not os.path.isfile(path):
        raise ValueError("skin file not found: %s" % path)
    with open(path, "rb") as fh:
        raw = fh.read()
    if len(raw) >= 4 and raw[:4] == b"glTF":
        raise ValueError("binary .glb skin input is not supported; use the text .skin format")
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        raise ValueError("skin file is not valid UTF-8 text: %s" % path)
    sidecar = ("# AutoRemesher output skin:" in text
               or "# this sidecar describes the remeshed mesh" in text)
    effective_max = int(max_influences)
    if sidecar and "up to eight influences each" in text:
        effective_max = max(effective_max, 8)

    bones = {}
    rows = {}
    weight_rows = 0
    for lineno, line in enumerate(text.splitlines(), 1):
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        tok = s.split()
        tag = tok[0]
        if tag == "b":
            if len(tok) != 5:
                raise ValueError("skin line %d: expected 'b <joint> <dx> <dy> <dz>'" % lineno)
            try:
                j = int(tok[1])
                d = np.array([float(tok[2]), float(tok[3]), float(tok[4])], dtype=np.float64)
            except ValueError:
                raise ValueError("skin line %d: invalid bone entry" % lineno)
            if j < 0:
                raise ValueError("skin line %d: negative joint index" % lineno)
            if not np.all(np.isfinite(d)):
                raise ValueError("skin line %d: non-finite bone direction" % lineno)
            if float(np.dot(d, d)) > 1e-12:
                bones[j] = d / math.sqrt(float(np.dot(d, d)))
        elif tag == "w":
            if len(tok) < 4 or (len(tok) - 2) % 2 != 0:
                raise ValueError("skin line %d: expected 'w <vertex> <joint> <weight> ...'" % lineno)
            try:
                v = int(tok[1])
            except ValueError:
                raise ValueError("skin line %d: invalid vertex index" % lineno)
            if v < 0 or v >= n_verts:
                raise ValueError("skin line %d: vertex index %d out of range 0..%d"
                                 % (lineno, v, n_verts - 1))
            pairs = []
            num_tokens = min(len(tok) - 2, 2 * effective_max)
            for k in range(0, num_tokens, 2):
                try:
                    j = int(tok[2 + k])
                    w = float(tok[3 + k])
                except ValueError:
                    raise ValueError("skin line %d: invalid joint/weight pair" % lineno)
                if j < 0:
                    raise ValueError("skin line %d: negative joint index" % lineno)
                if not math.isfinite(w):
                    raise ValueError("skin line %d: non-finite weight" % lineno)
                pairs.append((j, w))
            rows[v] = pairs
            weight_rows += 1
        else:
            raise ValueError("skin line %d: unknown record '%s'" % (lineno, tag))

    if (not bones and not sidecar) or weight_rows == 0:
        raise ValueError("skin map missing bone or weight entries")

    n_joints = max((max(bones.keys()) + 1) if bones else 0,
                   max((j for pairs in rows.values() for j, _ in pairs), default=0) + 1)
    axes = np.zeros((n_joints, 3), dtype=np.float64)
    axes[:, 1] = 1.0  # 与 CLI C++ 解析器一致：未声明的骨轴默认 (0, 1, 0)
    for j, d in bones.items():
        axes[j] = d
    weights = np.zeros((n_verts, n_joints), dtype=np.float64)
    dropped = 0
    duplicates = 0
    zero_rows = 0
    for v, pairs in rows.items():
        merged = {}
        for j, w in pairs:
            if w <= 0.0:
                dropped += 1
                continue
            if j in merged:
                duplicates += 1
            merged[j] = merged.get(j, 0.0) + w
        total = sum(merged.values())
        if total <= 0.0:
            zero_rows += 1
            continue
        for j, w in merged.items():
            weights[v, j] = w / total

    # 记录未被 w 行覆盖的顶点（零权重 -> 保持不动）
    missing = n_verts - len(rows)
    warnings = []
    if missing > 0:
        warnings.append("%d vertices have no weight entry and stay undeformed" % missing)
    if zero_rows > 0:
        warnings.append("%d weight rows sum to <= 0 and stay undeformed" % zero_rows)
    if dropped > 0:
        warnings.append("%d non-positive weights dropped" % dropped)
    if duplicates > 0:
        warnings.append("%d duplicate joint influences merged within a row" % duplicates)
    if sidecar and len(bones) < n_joints:
        warnings.append("CLI skin sidecar declares %d of %d bone axes; %d default to (0, 1, 0)"
                        % (len(bones), n_joints, n_joints - len(bones)))
    info = {
        "joints": int(n_joints),
        "weight_rows": int(weight_rows),
        "missing_vertices": int(missing),
        "zero_weight_rows": int(zero_rows),
        "dropped_nonpositive_weights": int(dropped),
        "duplicate_joint_influences": int(duplicates),
        "max_influences": int(effective_max),
    }
    if sidecar:
        info["sidecar"] = True
        info["default_bone_axes"] = int(n_joints - len(bones))
    return axes, weights, info, warnings


def _axis_vector(name):
    return np.array({"x": (1.0, 0.0, 0.0), "y": (0.0, 1.0, 0.0),
                     "z": (0.0, 0.0, 1.0)}[name], dtype=np.float64)


def synthetic_skin(verts, mode, band=None, length_axis="auto"):
    """按几何主轴生成两关节线性混合权重（关节 0 静止，关节 1 随 --angle-deg 旋转）。"""
    verts = np.asarray(verts, dtype=np.float64)
    if verts.shape[0] == 0:
        raise ValueError("mesh has no vertices")
    if length_axis == "auto":
        ext = verts.max(axis=0) - verts.min(axis=0)
        axis_idx = int(np.argmax(ext))
    else:
        axis_idx = {"x": 0, "y": 1, "z": 2}[length_axis]
    proj = verts[:, axis_idx]
    lo = float(proj.min())
    hi = float(proj.max())
    extent = hi - lo
    if not (extent > 1e-12):
        raise ValueError("mesh extent along %s is zero; cannot build synthetic skin"
                         % ("x", "y", "z")[axis_idx])
    t = (proj - lo) / extent
    if mode == "twist":
        w1 = t.copy()
    else:
        if band is None:
            band = 0.25 if mode == "bend" else 0.08
        band = float(band)
        if not (0.0 < band <= 0.5):
            raise ValueError("--band must be in (0, 0.5]")
        x = np.clip((t - (0.5 - band)) / (2.0 * band), 0.0, 1.0)
        w1 = x * x * (3.0 - 2.0 * x)
    weights = np.zeros((verts.shape[0], 2), dtype=np.float64)
    weights[:, 0] = 1.0 - w1
    weights[:, 1] = w1
    axes = np.zeros((2, 3), dtype=np.float64)
    axes[:, axis_idx] = 1.0
    info = {"joints": 2, "weight_rows": int(verts.shape[0]), "length_axis": ("x", "y", "z")[axis_idx],
            "band": (None if mode == "twist" else float(band)),
            "weight_profile": ("linear_ramp" if mode == "twist" else "smoothstep_band")}
    return axes, weights, info


def compute_pivots(verts, weights, overrides=None):
    """默认 pivot：混合区质心 w(1-w)；退化时受影响顶点质心，再退回整体质心。"""
    verts = np.asarray(verts, dtype=np.float64)
    n_joints = weights.shape[1]
    pivots = np.zeros((n_joints, 3), dtype=np.float64)
    centroid = verts.mean(axis=0) if verts.shape[0] else np.zeros(3)
    for j in range(n_joints):
        w = weights[:, j]
        b = w * (1.0 - w)
        sb = float(b.sum())
        if sb > 1e-12:
            pivots[j] = (b[:, None] * verts).sum(axis=0) / sb
        else:
            mask = w > 1e-12
            if bool(mask.any()):
                pivots[j] = verts[mask].mean(axis=0)
            else:
                pivots[j] = centroid
    if overrides:
        for j, p in overrides.items():
            if j < 0 or j >= n_joints:
                raise ValueError("--joint-pivot joint %d out of range 0..%d" % (j, n_joints - 1))
            pivots[j] = np.asarray(p, dtype=np.float64)
    return pivots


def _rotation_matrix(axis, angle_rad):
    a = np.asarray(axis, dtype=np.float64)
    n = math.sqrt(float(np.dot(a, a)))
    if not (n > ROT_EPS):
        raise ValueError("rotation axis has zero length")
    a = a / n
    c = math.cos(angle_rad)
    s = math.sin(angle_rad)
    x, y, z = float(a[0]), float(a[1]), float(a[2])
    K = np.array([[0.0, -z, y], [z, 0.0, -x], [-y, x, 0.0]], dtype=np.float64)
    return c * np.eye(3) + s * K + (1.0 - c) * np.outer(a, a)


def _hinge_axes(bone_axes):
    """每个骨轴取确定性正交铰链轴：cross(b, e)，e 为与 b 最不平行的坐标轴。"""
    out = np.zeros_like(bone_axes)
    for j in range(bone_axes.shape[0]):
        b = bone_axes[j]
        n = math.sqrt(float(np.dot(b, b)))
        if not (n > ROT_EPS):
            b = np.array([1.0, 0.0, 0.0])
        else:
            b = b / n
        k = int(np.argmin(np.abs(b)))
        e = np.zeros(3)
        e[k] = 1.0
        h = np.cross(b, e)
        hn = math.sqrt(float(np.dot(h, h)))
        if not (hn > ROT_EPS):
            raise ValueError("failed to build hinge axis from bone axis")
        out[j] = h / hn
    return out


def rotation_axes_for_mode(bone_axes, mode, bend_axis_override=None):
    if mode == "twist":
        axes = np.array(bone_axes, dtype=np.float64, copy=True)
        for j in range(axes.shape[0]):
            n = math.sqrt(float(np.dot(axes[j], axes[j])))
            if not (n > ROT_EPS):
                raise ValueError("bone axis for joint %d is degenerate" % j)
            axes[j] = axes[j] / n
        return axes
    if mode in ("bend", "joint"):
        if bend_axis_override is not None:
            a = np.asarray(bend_axis_override, dtype=np.float64)
            n = math.sqrt(float(np.dot(a, a)))
            if not (n > ROT_EPS):
                raise ValueError("--bend-axis must be non-zero")
            a = a / n
            return np.tile(a, (bone_axes.shape[0], 1))
        return _hinge_axes(bone_axes)
    return np.zeros_like(bone_axes)


def apply_weight_gain(weights, angles_deg, gain):
    """权重注入：有角度关节的权重乘 gain，释放量分给零角度（静止）关节。"""
    gain = float(gain)
    if not (0.0 <= gain <= 1.0):
        raise ValueError("--weight-gain must be in [0, 1]")
    if gain == 1.0:
        return weights
    angles = np.asarray(angles_deg, dtype=np.float64)
    rot = np.abs(angles) > 0.0
    static = ~rot
    if not bool(rot.any()):
        return weights
    out = weights.copy()
    static_idx = np.where(static)[0]
    if static_idx.size == 0:
        # 没有零角度关节可接收释放权重：各行重新归一化后 gain 不改变结果。
        return weights
    w_rot = weights[:, rot]
    w_static = weights[:, static]
    out[:, rot] = gain * w_rot
    released = (1.0 - gain) * w_rot.sum(axis=1)
    static_sum = w_static.sum(axis=1)
    nz = static_sum > ROT_EPS
    if bool(nz.any()):
        out[np.ix_(nz, static)] = (w_static[nz]
                                   + released[nz, None] * (w_static[nz] / static_sum[nz, None]))
    if bool((~nz).any()):
        # 原本没有静止关节权重的顶点：释放量记到第一个零角度关节（其变换为恒等）。
        out[~nz, int(static_idx[0])] = released[~nz]
    return out


def deform_vertices(verts, weights, axes, pivots, angles_deg, weight_gain=1.0):
    """线性混合蒙皮：v' = sum_j w_j * (R_j (v - p_j) + p_j)，行归一权重。"""
    verts = np.asarray(verts, dtype=np.float64)
    angles = np.asarray(angles_deg, dtype=np.float64)
    n_joints = weights.shape[1]
    if angles.shape[0] != n_joints or axes.shape[0] != n_joints or pivots.shape[0] != n_joints:
        raise ValueError("skin/pose joint count mismatch")
    w_used = apply_weight_gain(weights, angles, weight_gain)
    posed = np.zeros_like(verts)
    row_sum = w_used.sum(axis=1)
    for j in range(n_joints):
        wv = w_used[:, j]
        if not bool(np.any(wv > 0.0)):
            continue
        angle = float(angles[j])
        if abs(angle) < 1e-15:
            part = verts
        else:
            R = _rotation_matrix(axes[j], math.radians(angle))
            p = pivots[j]
            part = (verts - p) @ R.T + p
        posed += wv[:, None] * part
    zero = row_sum <= ROT_EPS
    if bool(zero.any()):
        posed[zero] = verts[zero]
    return posed, w_used


# --------------------------------------------------------------------------- #
# 几何指标
# --------------------------------------------------------------------------- #

def _diag(verts):
    if verts.shape[0] == 0:
        return 0.0
    return float(np.linalg.norm(verts.max(axis=0) - verts.min(axis=0)))


def unique_edges(sizes, starts, idx, n_verts):
    total = int(idx.size)
    if total == 0:
        return np.zeros((0, 2), dtype=np.int64), np.zeros(0, dtype=np.int64)
    rep_sizes = np.repeat(sizes, sizes)
    rep_starts = np.repeat(starts[:-1], sizes)
    pos = np.arange(total, dtype=np.int64) - rep_starts
    nxt = rep_starts + (pos + 1) % rep_sizes
    e0 = idx
    e1 = idx[nxt]
    lo = np.minimum(e0, e1)
    hi = np.maximum(e0, e1)
    v = max(int(n_verts), 1)
    keys = lo * v + hi
    uniq, counts = np.unique(keys, return_counts=True)
    edges = np.stack([uniq // v, uniq % v], axis=1)
    return edges, counts


def _fan_triangles(sizes, starts, idx):
    k2 = sizes - 2
    total = int(k2.sum())
    if total <= 0:
        return np.zeros((0, 3), dtype=np.int64)
    face_of = np.repeat(np.arange(sizes.size, dtype=np.int64), k2)
    seg = np.repeat(np.cumsum(k2) - k2, k2)
    local = np.arange(total, dtype=np.int64) - seg
    fs = starts[face_of]
    v0 = idx[fs]
    v1 = idx[fs + local + 1]
    v2 = idx[fs + local + 2]
    return np.stack([v0, v1, v2], axis=1)


def signed_volume(verts, sizes, starts, idx):
    tris = _fan_triangles(sizes, starts, idx)
    if tris.shape[0] == 0:
        return 0.0
    a = verts[tris[:, 0]]
    b = verts[tris[:, 1]]
    c = verts[tris[:, 2]]
    return float(np.einsum("ij,ij->", a, np.cross(b, c)) / 6.0)


def newell_areas(verts, sizes, starts, idx):
    if sizes.size == 0:
        return np.zeros(0, dtype=np.float64)
    total = int(idx.size)
    rep_sizes = np.repeat(sizes, sizes)
    rep_starts = np.repeat(starts[:-1], sizes)
    pos = np.arange(total, dtype=np.int64) - rep_starts
    nxt = rep_starts + (pos + 1) % rep_sizes
    cross = np.cross(verts[idx], verts[idx[nxt]])
    vec = np.add.reduceat(cross, starts[:-1], axis=0) * 0.5
    return np.linalg.norm(vec, axis=1)


def extract_quads(sizes, starts, idx):
    qmask = sizes == 4
    if not bool(qmask.any()):
        return np.zeros((0, 4), dtype=np.int64)
    qs = starts[:-1][qmask]
    return np.stack([idx[qs], idx[qs + 1], idx[qs + 2], idx[qs + 3]], axis=1)


def _quad_warp_and_angles(verts, quads, eps):
    """返回 (warp_deg, corner_angle_deg (Q,4), valid (Q,))。"""
    q = quads
    p0 = verts[q[:, 0]]
    p1 = verts[q[:, 1]]
    p2 = verts[q[:, 2]]
    p3 = verts[q[:, 3]]
    n1 = np.cross(p1 - p0, p2 - p0)
    n2 = np.cross(p2 - p0, p3 - p0)
    l1 = np.linalg.norm(n1, axis=1)
    l2 = np.linalg.norm(n2, axis=1)
    valid = (l1 > eps) & (l2 > eps)
    warp = np.zeros(q.shape[0], dtype=np.float64)
    if bool(valid.any()):
        c = np.einsum("ij,ij->i", n1[valid], n2[valid]) / (l1[valid] * l2[valid])
        warp[valid] = np.degrees(np.arccos(np.clip(c, -1.0, 1.0)))
    angles = np.zeros((q.shape[0], 4), dtype=np.float64)
    corner_ok = np.ones(q.shape[0], dtype=bool)
    for k in range(4):
        p = verts[q[:, k]]
        u = verts[q[:, (k - 1) % 4]] - p
        v = verts[q[:, (k + 1) % 4]] - p
        lu = np.linalg.norm(u, axis=1)
        lv = np.linalg.norm(v, axis=1)
        ok = (lu > eps) & (lv > eps)
        corner_ok &= ok
        safe = np.where(ok, lu * lv, 1.0)
        c = np.einsum("ij,ij->i", u, v) / safe
        ang = np.zeros(q.shape[0], dtype=np.float64)
        ang[ok] = np.degrees(np.arccos(np.clip(c[ok], -1.0, 1.0)))
        angles[:, k] = ang
    return warp, angles, valid & corner_ok


def _pctl(a, q):
    a = np.asarray(a, dtype=np.float64)
    if a.size == 0:
        return None
    return float(np.percentile(a, q))


def _f(x):
    if x is None:
        return None
    x = float(x)
    if not math.isfinite(x):
        return None
    return x


def evaluate(verts_rest, verts_posed, sizes, starts, idx, w_used):
    verts_rest = np.asarray(verts_rest, dtype=np.float64)
    verts_posed = np.asarray(verts_posed, dtype=np.float64)
    n_verts = int(verts_rest.shape[0])
    diag = _diag(verts_rest)
    area_eps = 1e-12 * max(diag * diag, 1e-300)
    len_eps = 1e-9 * max(diag, 1e-300)

    edges, counts = unique_edges(sizes, starts, idx, n_verts)
    boundary_edges = int((counts == 1).sum()) if counts.size else 0
    nonmanifold_edges = int((counts > 2).sum()) if counts.size else 0
    closed = bool(sizes.size > 0 and counts.size > 0
                  and bool((counts == 2).all()))

    # ---- volume ----
    vol_block = {"applicable": closed, "reason": None, "rest": None, "posed": None,
                 "ratio": None, "change_pct": None}
    if closed:
        v_rest = abs(signed_volume(verts_rest, sizes, starts, idx))
        v_posed = abs(signed_volume(verts_posed, sizes, starts, idx))
        vol_block["rest"] = _f(v_rest)
        vol_block["posed"] = _f(v_posed)
        if v_rest > 0.0:
            vol_block["ratio"] = _f(v_posed / v_rest)
            vol_block["change_pct"] = _f((v_posed / v_rest - 1.0) * 100.0)
        else:
            vol_block["reason"] = "rest_volume_zero"
    else:
        vol_block["reason"] = "open_or_nonmanifold_mesh"

    # ---- area ----
    areas_rest = newell_areas(verts_rest, sizes, starts, idx)
    areas_posed = newell_areas(verts_posed, sizes, starts, idx)
    a_rest = float(areas_rest.sum())
    a_posed = float(areas_posed.sum())
    area_block = {
        "rest": _f(a_rest), "posed": _f(a_posed),
        "ratio": _f(a_posed / a_rest) if a_rest > 0.0 else None,
        "change_pct": _f((a_posed / a_rest - 1.0) * 100.0) if a_rest > 0.0 else None,
    }

    # ---- edge stretch ----
    e_rest = np.zeros(0, dtype=np.float64)
    e_posed = np.zeros(0, dtype=np.float64)
    if edges.shape[0]:
        e_rest = np.linalg.norm(verts_rest[edges[:, 0]] - verts_rest[edges[:, 1]], axis=1)
        e_posed = np.linalg.norm(verts_posed[edges[:, 0]] - verts_posed[edges[:, 1]], axis=1)
    valid_e = e_rest > len_eps
    ratio_e = e_posed[valid_e] / e_rest[valid_e]
    edge_block = {
        "count": int(ratio_e.size),
        "zero_rest_edges": int((~valid_e).sum()),
        "p50": _pctl(ratio_e, 50),
        "p95": _pctl(ratio_e, 95),
        "min": _f(ratio_e.min()) if ratio_e.size else None,
        "max": _f(ratio_e.max()) if ratio_e.size else None,
        "mean": _f(ratio_e.mean()) if ratio_e.size else None,
        "p95_pct": _f((float(np.percentile(ratio_e, 95)) - 1.0) * 100.0) if ratio_e.size else None,
        "p95_abs_dev": _pctl(np.abs(ratio_e - 1.0), 95) if ratio_e.size else None,
        "max_abs_dev": _f(np.abs(ratio_e - 1.0).max()) if ratio_e.size else None,
    }

    # ---- quad distortion ----
    quads = extract_quads(sizes, starts, idx)
    n_quads = int(quads.shape[0])
    quad_block = {
        "applicable": False, "quads": n_quads, "valid_quads": 0, "degenerate_quads": 0,
        "warp_rest_p95_deg": None, "warp_p95_deg": None, "warp_max_deg": None,
        "corner_angle_dev_p95_deg": None, "corner_angle_dev_mean_deg": None,
        "corner_angle_dev_max_deg": None,
        "distortion_p95_deg": None, "distortion_mean_deg": None, "distortion_max_deg": None,
        "area_ratio_min": None, "area_ratio_p50": None,
        "area_ratio_p95": None, "area_ratio_max": None,
    }
    q_rest_area = areas_rest[sizes == 4] if n_quads else np.zeros(0)
    q_posed_area = areas_posed[sizes == 4] if n_quads else np.zeros(0)
    q_area_ratio = np.full(n_quads, np.nan, dtype=np.float64)
    q_area_ok = q_rest_area > area_eps
    if n_quads and bool(q_area_ok.any()):
        q_area_ratio[q_area_ok] = q_posed_area[q_area_ok] / q_rest_area[q_area_ok]
    if n_quads:
        w_rest, a_rest_q, ok_rest = _quad_warp_and_angles(verts_rest, quads, area_eps)
        w_posed, a_posed_q, ok_posed = _quad_warp_and_angles(verts_posed, quads, area_eps)
        valid_q = ok_rest & ok_posed
        n_valid = int(valid_q.sum())
        quad_block["valid_quads"] = n_valid
        quad_block["degenerate_quads"] = int(n_quads - n_valid)
        if n_valid:
            warp_p = w_posed[valid_q]
            warp_r = w_rest[valid_q]
            cdev = np.abs(a_posed_q[valid_q] - a_rest_q[valid_q]).max(axis=1)
            distortion = np.maximum(warp_p, cdev)
            quad_block.update({
                "applicable": True,
                "warp_rest_p95_deg": _f(np.percentile(warp_r, 95)),
                "warp_p95_deg": _f(np.percentile(warp_p, 95)),
                "warp_max_deg": _f(warp_p.max()),
                "corner_angle_dev_p95_deg": _f(np.percentile(cdev, 95)),
                "corner_angle_dev_mean_deg": _f(cdev.mean()),
                "corner_angle_dev_max_deg": _f(cdev.max()),
                "distortion_p95_deg": _f(np.percentile(distortion, 95)),
                "distortion_mean_deg": _f(distortion.mean()),
                "distortion_max_deg": _f(distortion.max()),
            })
        ar = q_area_ratio[~np.isnan(q_area_ratio)]
        if ar.size:
            quad_block.update({
                "area_ratio_min": _f(ar.min()),
                "area_ratio_p50": _f(np.percentile(ar, 50)),
                "area_ratio_p95": _f(np.percentile(ar, 95)),
                "area_ratio_max": _f(ar.max()),
            })

    # ---- joint collapse ----
    joint_block = {
        "applicable": False, "blend_vertices": 0, "blend_quads": 0,
        "area_ratio_min": None, "area_ratio_p50": None,
        "collapse": None, "collapse_pct": None,
    }
    if w_used is not None and w_used.shape[0] == n_verts and w_used.shape[1] > 0:
        positive = w_used > BLEND_WEIGHT_EPS
        n_influences = positive.sum(axis=1)
        blend_vert = n_influences >= 2
        joint_block["blend_vertices"] = int(blend_vert.sum())
        if n_quads and bool(blend_vert.any()):
            quad_blend = blend_vert[quads].any(axis=1)
            choose = quad_blend & q_area_ok
            joint_block["blend_quads"] = int(quad_blend.sum())
            if bool(choose.any()):
                ratios = q_posed_area[choose] / q_rest_area[choose]
                rmin = float(ratios.min())
                collapse = max(0.0, 1.0 - rmin)
                joint_block.update({
                    "applicable": True,
                    "area_ratio_min": _f(rmin),
                    "area_ratio_p50": _f(np.percentile(ratios, 50)),
                    "collapse": _f(collapse),
                    "collapse_pct": _f(collapse * 100.0),
                })

    info = {
        "vertices": n_verts,
        "faces": int(sizes.size),
        "quads": n_quads,
        "triangles": int((sizes == 3).sum()),
        "ngons": int((sizes > 4).sum()),
        "unique_edges": int(edges.shape[0]),
        "boundary_edges": boundary_edges,
        "nonmanifold_edges": nonmanifold_edges,
        "closed": closed,
    }
    metrics = {
        "volume": vol_block,
        "area": area_block,
        "edge_stretch": edge_block,
        "quad_distortion": quad_block,
        "joint_collapse": joint_block,
    }
    return info, metrics


# --------------------------------------------------------------------------- #
# 报告
# --------------------------------------------------------------------------- #

def parse_joint_rot(items):
    out = {}
    for item in items or []:
        if ":" not in item:
            raise ValueError("--joint-rot expects J:DEG, got '%s'" % item)
        j_s, deg_s = item.split(":", 1)
        try:
            j = int(j_s)
            deg = float(deg_s)
        except ValueError:
            raise ValueError("--joint-rot expects J:DEG, got '%s'" % item)
        if j < 0:
            raise ValueError("--joint-rot joint index must be >= 0")
        if not math.isfinite(deg):
            raise ValueError("--joint-rot angle must be finite")
        out[j] = deg
    return out


def parse_joint_pivots(items):
    out = {}
    for item in items or []:
        if ":" not in item:
            raise ValueError("--joint-pivot expects J:x,y,z, got '%s'" % item)
        j_s, vec_s = item.split(":", 1)
        parts = vec_s.split(",")
        if len(parts) != 3:
            raise ValueError("--joint-pivot expects J:x,y,z, got '%s'" % item)
        try:
            j = int(j_s)
            vec = [float(p) for p in parts]
        except ValueError:
            raise ValueError("--joint-pivot expects J:x,y,z, got '%s'" % item)
        if j < 0 or not all(math.isfinite(v) for v in vec):
            raise ValueError("--joint-pivot has invalid index/value: '%s'" % item)
        out[j] = vec
    return out


def parse_bend_axis(s):
    if s is None:
        return None
    parts = s.split(",")
    if len(parts) != 3:
        raise ValueError("--bend-axis expects x,y,z")
    try:
        vec = [float(p) for p in parts]
    except ValueError:
        raise ValueError("--bend-axis expects numeric x,y,z")
    if not all(math.isfinite(v) for v in vec) or float(np.dot(vec, vec)) <= 1e-24:
        raise ValueError("--bend-axis must be a finite non-zero vector")
    return vec


def build_report(args):
    if args.obj and args.fixture:
        raise ValueError("--obj and --fixture are mutually exclusive")
    if args.skin and not args.obj:
        raise ValueError("--skin requires --obj")
    gain = float(args.weight_gain)
    if not (0.0 <= gain <= 1.0):
        raise ValueError("--weight-gain must be in [0, 1]")
    if not math.isfinite(float(args.angle_deg)):
        raise ValueError("--angle-deg must be finite")
    mode = args.mode
    joint_rot = parse_joint_rot(args.joint_rot)
    pivots_override = parse_joint_pivots(args.joint_pivot)
    bend_axis_override = parse_bend_axis(args.bend_axis)

    warnings = []
    fixture_info = None
    if args.obj:
        mesh = load_obj_mesh(args.obj)
        warnings.extend(mesh["warnings"])
        mesh_source = "obj:%s" % args.obj
    else:
        fixture = args.fixture or "beam"
        if fixture != "beam":
            raise ValueError("unsupported fixture '%s' (only 'beam')" % fixture)
        mesh = fixture_beam(segments=args.segments, length=args.length,
                            half_width=args.half_width, closed=not args.open)
        mesh_source = "fixture:%s" % fixture
        fixture_info = {"type": "beam", "segments": int(args.segments),
                        "length": float(args.length), "half_width": float(args.half_width),
                        "closed": bool(not args.open)}
    verts = mesh["verts"]
    sizes, starts, idx = mesh["sizes"], mesh["starts"], mesh["idx"]
    n_verts = int(verts.shape[0])
    if n_verts == 0 or sizes.size == 0:
        raise ValueError("mesh has no faces")

    if args.obj and args.skin:
        bone_axes, weights, skin_info, skin_warnings = parse_skin_text(
            args.skin, n_verts, max_influences=4)
        skin_source = "file:%s" % args.skin
        warnings.extend(skin_warnings)
    else:
        synth_mode = mode if mode != "none" else "twist"
        bone_axes, weights, skin_info = synthetic_skin(
            verts, synth_mode, band=args.band, length_axis=args.length_axis)
        skin_source = "synthetic:fixture" if not args.obj else "synthetic:geometry"
        if args.band is not None and mode == "twist":
            warnings.append("--band has no effect in twist mode")

    n_joints = int(weights.shape[1])
    if mode == "none":
        if any(abs(v) > 0.0 for v in joint_rot.values()) or abs(float(args.angle_deg)) > 0.0:
            raise ValueError("--mode none is the identity pose; remove --angle-deg/--joint-rot")
        angles = np.zeros(n_joints, dtype=np.float64)
        rot_axes = np.zeros((n_joints, 3), dtype=np.float64)
    else:
        rot_axes = rotation_axes_for_mode(bone_axes, mode, bend_axis_override)
        angles = np.zeros(n_joints, dtype=np.float64)
        default_joint = n_joints - 1 if args.joint is None else int(args.joint)
        if default_joint < 0 or default_joint >= n_joints:
            raise ValueError("--joint %d out of range 0..%d" % (default_joint, n_joints - 1))
        angles[default_joint] = float(args.angle_deg)
        for j, deg in joint_rot.items():
            if j >= n_joints:
                raise ValueError("--joint-rot joint %d out of range 0..%d" % (j, n_joints - 1))
            angles[j] = deg
        for j in pivots_override:
            if j >= n_joints:
                raise ValueError("--joint-pivot joint %d out of range 0..%d" % (j, n_joints - 1))

    if gain != 1.0:
        if not bool((np.abs(angles) > 0.0).any()):
            warnings.append("--weight-gain has no effect at zero angles")
        elif bool((np.abs(angles) > 0.0).all()):
            warnings.append("--weight-gain has no effect: all joints rotate "
                            "(no zero-angle joint receives released weight)")

    pivots = compute_pivots(verts, weights, pivots_override)
    posed, w_used = deform_vertices(verts, weights, rot_axes, pivots, angles,
                                    weight_gain=gain)
    # 零姿态恒等保障：所有角度为 0 时直接用静止顶点（理论上逐位相等）。
    if not bool((np.abs(angles) > 0.0).any()):
        posed = verts.copy()
    info, metrics = evaluate(verts, posed, sizes, starts, idx, w_used)

    joints_report = []
    for j in range(n_joints):
        joints_report.append({
            "index": j,
            "angle_deg": _f(angles[j]),
            "rotation_axis": [_f(x) for x in rot_axes[j]],
            "pivot": [_f(x) for x in pivots[j]],
            "influenced_vertices": int((weights[:, j] > 0.0).sum()),
        })

    report = {
        "tool": TOOL_NAME,
        "version": TOOL_VERSION,
        "input": {
            "mesh": mesh_source,
            "skin": skin_source,
            "fixture": fixture_info,
            "skin_info": skin_info,
            "warnings": warnings,
        },
        "pose": {
            "mode": mode,
            "weight_gain": _f(gain),
            "joints": joints_report,
        },
        "mesh": info,
        "metrics": metrics,
    }
    parameters = {
        "mode": mode,
        "weight_gain": _f(gain),
        "joints": joints_report,
    }
    return dc.finalize_success(
        report,
        tool=TOOL_NAME,
        version=TOOL_VERSION,
        input=report["input"],
        parameters=parameters,
        metrics=metrics,
        definitions=DEFORM_DEFINITIONS,
        limitations=DEFORM_LIMITATIONS,
        directions=DEFORM_DIRECTIONS,
        warnings=warnings,
    )


# --------------------------------------------------------------------------- #
# CLI
# --------------------------------------------------------------------------- #

def build_parser():
    p = argparse.ArgumentParser(
        prog="downstream_deform.py",
        description="AutoRemesher 下游变形/绑定代理基准（LBS，numpy-only）："
                    "体积/面积变化、边长拉伸 p95、四边形畸变、关节塌陷。")
    p.add_argument("--obj", default=None, help="输入 OBJ（四边形网格）；省略时使用合成夹具")
    p.add_argument("--skin", default=None, help=".skin 文本权重（需配合 --obj；格式见 docs/cli-protocol.md）")
    p.add_argument("--fixture", default=None, choices=["beam"],
                   help="合成夹具类型（省略 --obj 时默认 beam）")
    p.add_argument("--open", action="store_true", help="夹具梁去掉端盖（开放网格）")
    p.add_argument("--segments", type=int, default=16, help="夹具梁沿长度分段数（默认 16）")
    p.add_argument("--length", type=float, default=4.0, help="夹具梁长度（默认 4.0）")
    p.add_argument("--half-width", type=float, default=0.25, help="夹具梁截面半宽（默认 0.25）")
    p.add_argument("--mode", default="none", choices=["none", "twist", "bend", "joint"],
                   help="姿态模式：none=恒等，twist=绕骨轴扭转，bend/joint=正交铰链弯曲")
    p.add_argument("--angle-deg", type=float, default=0.0, help="--joint 指定关节的旋转角（度，默认 0）")
    p.add_argument("--joint", type=int, default=None, help="--angle-deg 作用的关节（默认最后一个）")
    p.add_argument("--joint-rot", action="append", default=[], metavar="J:DEG",
                   help="逐关节旋转角（度），可重复，覆盖 --angle-deg")
    p.add_argument("--weight-gain", type=float, default=1.0,
                   help="权重注入增益 [0,1]：有角度关节权重乘该值，释放量给零角度关节")
    p.add_argument("--band", type=float, default=None,
                   help="合成权重 bend/joint 混合半宽（占长度比例；默认 bend 0.25 / joint 0.08）")
    p.add_argument("--length-axis", default="auto", choices=["auto", "x", "y", "z"],
                   help="合成权重的主轴（默认 auto=包围盒最长轴）")
    p.add_argument("--bend-axis", default=None, metavar="X,Y,Z",
                   help="覆盖 bend/joint 的铰链轴（默认由骨轴确定性正交生成）")
    p.add_argument("--joint-pivot", action="append", default=[], metavar="J:X,Y,Z",
                   help="覆盖关节 pivot，可重复")
    p.add_argument("--json", default=None, metavar="PATH", help="同时写入 JSON 文件")
    p.add_argument("--quiet", action="store_true", help="不输出到 stdout（配合 --json）")
    return p


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        report = build_report(args)
        text = json.dumps(report, ensure_ascii=False, indent=2, sort_keys=True) + "\n"
        if args.json:
            out_dir = os.path.dirname(os.path.abspath(args.json))
            if out_dir and not os.path.isdir(out_dir):
                raise ValueError("output directory does not exist: %s" % out_dir)
            with open(args.json, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(text)
        if not args.quiet:
            sys.stdout.write(text)
    except (ValueError, OSError) as exc:
        code = "io_error" if isinstance(exc, OSError) else "invalid_input"
        payload = dc.error_envelope(
            TOOL_NAME, TOOL_VERSION, code, str(exc),
            definitions=DEFORM_DEFINITIONS,
            limitations=DEFORM_LIMITATIONS,
            directions=DEFORM_DIRECTIONS,
        )
        sys.stderr.write("[downstream_deform] error: %s\n" % exc)
        sys.stdout.write(dc.json_text(payload))
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
