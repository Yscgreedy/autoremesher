#!/usr/bin/env python3
"""Contract smoke test for the autoremesher CLI.

The CLI is driven by scripts and by the Go GUI over the JSON envelope, so the
envelope is asserted here rather than described in prose: an input event, a
result with topology/holes/patches/phases, warnings for a shell that will keep a
boundary, a silent --quiet, and an --exact-target-quads that lands near the
requested count.

Usage:
    python tools/smoke_cli.py [path-to-autoremesher]

Exit codes: 0 all checks passed, 1 a check failed.
"""

import argparse
import copy
import json
import math
import os
import subprocess
import struct
import sys
import tempfile

from asset_preservation_gate import accessor_values, read_glb


def write_sphere(path, rings=48, segments=96):
    """A closed UV sphere: two unique poles and triangle fans, no coincident ring.

    Returns the number of faces in the top cap, which the open-shell case
    removes to leave exactly one boundary loop.
    """
    vertices = [(0.0, 0.0, 1.0)]
    for ring in range(1, rings):
        phi = math.pi * ring / rings
        for segment in range(segments):
            theta = 2.0 * math.pi * segment / segments
            vertices.append((math.sin(phi) * math.cos(theta),
                             math.sin(phi) * math.sin(theta),
                             math.cos(phi)))
    south = len(vertices) + 1
    vertices.append((0.0, 0.0, -1.0))

    def ring_vertex(ring, segment):
        # The north pole is vertex 1, so the first grid ring starts at 2.  Getting
        # this off by one is what makes a hand-rolled fixture silently non-manifold.
        return 2 + (ring - 1) * segments + segment % segments

    faces = []
    cap_faces = 0
    for segment in range(segments):
        faces.append((1, ring_vertex(1, segment + 1), ring_vertex(1, segment)))
        cap_faces += 1
    for ring in range(1, rings - 1):
        for segment in range(segments):
            first = ring_vertex(ring, segment)
            second = ring_vertex(ring, segment + 1)
            third = ring_vertex(ring + 1, segment + 1)
            fourth = ring_vertex(ring + 1, segment)
            faces.append((first, second, third))
            faces.append((first, third, fourth))
    for segment in range(segments):
        faces.append((south, ring_vertex(rings - 1, segment), ring_vertex(rings - 1, segment + 1)))

    with open(path, "w", encoding="utf-8") as handle:
        for vertex in vertices:
            handle.write("v %.6f %.6f %.6f\n" % vertex)
        for face in faces:
            handle.write("f %d %d %d\n" % face)
    return cap_faces


def write_bent_panel(path, cells=32):
    """An open curved grid whose boundary locks part of the frame field."""
    with open(path, "w", encoding="utf-8") as handle:
        for y in range(cells + 1):
            for x in range(cells + 1):
                u, v = x / cells, y / cells
                z = 0.24 * math.sin(math.pi * u) * math.sin(math.pi * v) + 0.11 * abs(u - 0.5)
                handle.write("v %s %s %s\n" % (u, v, z))
        for y in range(cells):
            for x in range(cells):
                a = y * (cells + 1) + x + 1
                b, d = a + 1, a + cells + 1
                c = d + 1
                handle.write("f %d %d %d\nf %d %d %d\n" % (a, b, c, a, c, d))


def run(binary, arguments, env=None):
    return subprocess.run([binary] + arguments, capture_output=True, text=True, env=env)


def parse_events(stdout):
    return [json.loads(line) for line in stdout.splitlines() if line.strip()]


def count_obj(path):
    counts = {"v": 0, "vt": 0, "vn": 0, "f": 0, "corners": 0, "slashed": 0}
    with open(path, "r", encoding="utf-8") as handle:
        for line in handle:
            if line.startswith("v "):
                counts["v"] += 1
            elif line.startswith("vt "):
                counts["vt"] += 1
            elif line.startswith("vn "):
                counts["vn"] += 1
            elif line.startswith("f "):
                counts["f"] += 1
                counts["corners"] += len(line.split()) - 1
                if "/" in line:
                    counts["slashed"] += 1
    return counts


def check(condition, message, failures):
    if not condition:
        failures.append(message)


def check_obj_polygons(binary, workspace, failures):
    # Triangulating the U from its first corner covers the empty notch and
    # reports area 11; the polygon and its equivalent triangles both have area 7.
    outline = "v 0 0 0\nv 3 0 0\nv 3 3 0\nv 2 3 0\nv 2 1 0\nv 1 1 0\nv 1 3 0\nv 0 3 0\n"
    concave = "f 1 2 3 4 5 6 7 8\n"
    triangles = "f 2 3 4\nf 2 4 5\nf 1 2 5\nf 1 5 6\nf 1 6 7\nf 1 7 8\n"
    collinear = "v 0 0 0\nv 1 0 0\nv 2 0 0\nv 2 1 0\nv 0 1 0\nf 1 2 3 4 5\n"
    # A bow-tie and a repeated corner must not emit any partial triangles.
    valid_with_invalid = ("v 0 0 0\nv 2 0 0\nv 2 2 0\nv 0 2 0\n"
                          "f 1 2 3 4\nf 1 3 2 4\nf 1 2 2 4\n")
    cases = (
        ("concave", outline + concave, 7.0, 6, 0),
        ("reversed", outline + "f -1 -2 -3 -4 -5 -6 -7 -8\n", 7.0, 6, 0),
        ("triangulated", outline + triangles, 7.0, 6, 0),
        ("collinear", collinear, 2.0, 3, 0),
        ("invalid", valid_with_invalid, 4.0, 2, 2),
    )
    for name, contents, area, face_count, skipped in cases:
        path = os.path.join(workspace, name + ".obj")
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(contents)
        proc = run(binary, ["--input", path, "--check-only", "--json", "--log-level", "quiet"])
        events = parse_events(proc.stdout)
        result = next((e for e in events if e.get("type") == "result"), {})
        topo = (result.get("topology") or {}).get("input") or {}
        check(proc.returncode == 0 and result.get("area") == area
              and result.get("triangles") == face_count and topo.get("degenerateFaces") == 0,
              "OBJ %s: expected area %s and %d nondegenerate triangles, got area %r / %r" %
              (name, area, face_count, result.get("area"), topo), failures)
        warnings = [e.get("value") for e in events if e.get("code") == "input_faces_skipped"]
        check(warnings == ([skipped] if skipped else []),
              "OBJ %s: unexpected skipped-face warning %r" % (name, warnings), failures)

    # Also check the delivered surface, not just the input area report.
    output = os.path.join(workspace, "concave-remeshed.obj")
    proc = run(binary, ["--input", os.path.join(workspace, "concave.obj"), "--output", output,
                        "--target-quads", "100", "--threads", "1", "--json", "--log-level", "quiet"])
    check(proc.returncode == 0 and os.path.isfile(output), "concave OBJ remesh failed", failures)
    if not os.path.isfile(output):
        return
    vertices, faces = [], []
    with open(output, encoding="utf-8") as handle:
        for line in handle:
            parts = line.split()
            if parts[:1] == ["v"]:
                vertices.append([float(component) for component in parts[1:3]])
            elif parts[:1] == ["f"]:
                faces.append([int(corner.split("/")[0]) - 1 for corner in parts[1:]])
    in_notch = 0
    for face in faces:
        x, y = (sum(vertices[v][axis] for v in face) / len(face) for axis in (0, 1))
        in_notch += 1.05 < x < 1.95 and y > 1.05
    check(bool(faces) and in_notch == 0,
          "concave OBJ: %d output face centers spilled into the empty notch" % in_notch, failures)


def check_pregrouped_glb_writes(binary: str, workspace: str, source: str, failures: list) -> None:
    """Never rebind old face IDs to new polygons, but preserve meshes untouched by the export."""
    import copy
    from pathlib import Path
    from fixtures.make_glb_fixture import write_glb

    doc, body = read_glb(source)
    target = Path(workspace, "protected-groups.glb")
    sentinel = b"pre-existing output"
    target.write_bytes(sentinel)

    def rejects(src, target_count=72):
        proc = run(binary, ["--input", str(src), "--output", str(target), "--threads", "1",
                            "--target-quads", str(target_count), "--json", "--log-level", "quiet"])
        events = parse_events(proc.stdout)
        check(proc.returncode == 1 and events and "existing AR_faceGroups" in json.dumps(events[-1])
              and all(event.get("type") != "result" for event in events) and target.read_bytes() == sentinel,
              f"stale face groups were not rejected without replacing {target.name}: {src}", failures)

    rejects(source)
    rejects(source, doc["meshes"][0]["extras"]["AR_quads"]["faces"])
    for invalid in (None, {}, {"names": [], "faceGroupIdsAccessor": -1}):
        bad = copy.deepcopy(doc)
        bad["meshes"][0]["extras"]["AR_faceGroups"] = invalid
        src = Path(workspace, "invalid-groups.glb")
        write_glb(src, bad, body)
        rejects(src)
    for flags in ([], ["--auto-groups", "crease"]):
        result = run(binary, ["--input", source, "--output", str(target), "--check-only", "--json", *flags])
        check(result.returncode == 0 and target.read_bytes() == sentinel, "read-only group preflight failed", failures)

    both = copy.deepcopy(doc)
    both["meshes"].append(copy.deepcopy(both["meshes"][0]))
    both["meshes"][1]["extras"]["auditTag"] = "untouched"
    del both["meshes"][0]["extras"]["AR_faceGroups"]
    both["meshes"][0]["extras"]["auditTag"] = "remeshed"
    both["nodes"].append({"mesh": 1})
    both["scenes"][both.get("scene", 0)]["nodes"].append(len(both["nodes"]) - 1)
    src = Path(workspace, "groups-on-second.glb")
    write_glb(src, both, body)
    rejects(src)

    # A dual export named .obj rewrites only the selected mesh, NOT its grouped sibling.
    obj = Path(workspace, "groups-untouched.obj")
    result = run(binary, ["--input", str(src), "--output", str(obj), "--output-format", "both",
                          "--target-quads", "72", "--threads", "1", "--json"])
    if result.returncode != 0:
        check(False, "non-target groups blocked a selective GLB rewrite: " + result.stderr[:400], failures)
        return

    def check_preserved(path):
        after, data = read_glb(path)
        named = {m.get("extras", {}).get("auditTag"): m["extras"] for m in after["meshes"]}
        before = doc["meshes"][0]["extras"]["AR_faceGroups"]
        preserved = named.get("untouched", {}).get("AR_faceGroups", {})
        check("remeshed" in named and "AR_faceGroups" not in named["remeshed"]
              and preserved.get("names") == before["names"]
              and accessor_values(after, data, preserved["faceGroupIdsAccessor"], failures, "unchanged group IDs")
              == accessor_values(doc, body, before["faceGroupIdsAccessor"], failures, "original group IDs"),
              "selective GLB rewrite altered a passthrough mesh or unrelated extras", failures)

    check_preserved(obj.with_suffix(".glb"))

    # One extra, disjoint triangle makes only the ungrouped mesh eligible for remeshing.
    del both["meshes"][0]["extras"]["AR_quads"]
    points = struct.pack("<9f", 100., 0., 0., 101., 0., 0., 100., 1., 0.)
    face_count = sum(both["accessors"][p["indices"]]["count"] // 3 for p in both["meshes"][1]["primitives"])
    both["bufferViews"].append({"buffer": 0, "byteOffset": len(body), "byteLength": len(points), "target": 34962})
    both["accessors"].append({"bufferView": len(both["bufferViews"]) - 1, "componentType": 5126, "type": "VEC3",
                              "count": 3, "min": [100, 0, 0], "max": [101, 1, 0]})
    both["meshes"][0]["primitives"].append({"attributes": {"POSITION": len(both["accessors"]) - 1}})
    both["buffers"][0]["byteLength"] = len(body) + len(points)
    write_glb(src, both, body + points)
    filtered = Path(workspace, "groups-filtered.glb")
    result = run(binary, ["--input", str(src), "--output", str(filtered), "--min-remesh-faces", str(face_count + 1),
                          "--target-quads", "72", "--threads", "1", "--json"])
    events = parse_events(result.stdout)
    if result.returncode or not events or events[-1].get("skippedByMinimum") != 1:
        check(False, "minimum-face passthrough rejected or modified a grouped sibling", failures)
    else:
        check_preserved(filtered)


def check_face_group_gate(source: str, workspace: str, failures: list) -> None:
    """Exercise the asset checker's public JSON result against valid and stale face metadata."""
    import base64
    import copy
    from pathlib import Path
    from fixtures.make_glb_fixture import write_glb

    original, binary = read_glb(source)
    gate = Path(__file__).with_name("asset_preservation_gate.py")
    path = Path(workspace, "group-integrity.glb")
    for case in ("original", "ungrouped-sentinel", "stale-count", "unknown-id", "missing-order", "bad-index",
                 "normalized", "short-view", "null-groups", "foreign-buffer", "unaligned-offset",
                 "unaligned-stride"):
        doc, data = copy.deepcopy(original), bytearray(binary)
        extras = doc["meshes"][0]["extras"]
        group = extras["AR_faceGroups"]
        ids = doc["accessors"][group["faceGroupIdsAccessor"]]
        view = doc["bufferViews"][ids["bufferView"]]
        if case in ("ungrouped-sentinel", "unknown-id"):
            offset = view.get("byteOffset", 0) + ids.get("byteOffset", 0)
            struct.pack_into("<I", data, offset, 0xffffffff if case == "ungrouped-sentinel" else len(group["names"]))
        elif case == "stale-count":
            ids["count"] -= 1
        elif case == "missing-order":
            del extras["AR_quads"]
        elif case == "bad-index":
            group["faceGroupIdsAccessor"] = -1
        elif case == "normalized":
            ids["normalized"] = True
        elif case == "short-view":
            view["byteLength"] -= 4
        elif case == "null-groups":
            extras["AR_faceGroups"] = None
        elif case == "foreign-buffer":
            foreign_bytes = bytes(ids["count"] * 4)
            doc["buffers"].append({"byteLength": len(foreign_bytes),
                                   "uri": "data:application/octet-stream;base64,"
                                   + base64.b64encode(foreign_bytes).decode("ascii")})
            view.update(buffer=1, byteOffset=0, byteLength=len(foreign_bytes))
        elif case == "unaligned-offset":
            ids["byteOffset"] = 1
        elif case == "unaligned-stride":
            view["byteStride"] = 5
        write_glb(path, doc, data)
        result = subprocess.run([sys.executable, str(gate), "--output", str(path), "--json"],
                                capture_output=True, text=True)
        report = json.loads(result.stdout)
        valid = case in ("original", "ungrouped-sentinel")
        reason = any("AR_faceGroups" in reason for reason in report["failures"])
        check(result.returncode == (0 if valid else 1) and report["passed"] == valid and reason != valid,
              f"asset gate did not classify {case}: {report}", failures)


def check_crease_group_exports(binary, workspace, failures):
    # Two separated planar grids make the connected-component result unambiguous.
    lines = []
    face_starts = []
    size = 5
    for island in range(2):
        for y in range(size):
            for x in range(size):
                lines.append(f"v {x + island * 12} {y} 0")
        face_starts.append(len(lines))
        for y in range(size - 1):
            for x in range(size - 1):
                a = island * size * size + y * size + x + 1
                lines += [f"f {a} {a + 1} {a + size + 1}", f"f {a} {a + size + 1} {a + size}"]
    source = os.path.join(workspace, "crease-input.obj")
    named = os.path.join(workspace, "crease-named.obj")
    for file, prefix in ((source, ""), (named, "g retained\n")):
        with open(file, "w", encoding="utf-8") as f:
            f.write(prefix + "\n".join(lines) + "\n")

    def export(stem, src, *args):
        obj = os.path.join(workspace, stem + ".obj")
        result = run(binary, ["--input", src, "--output", obj, "--output-format", "both",
                              "--target-quads", "48", "--threads", "1", "--no-uv",
                              "--json", "--log-level", "quiet", *args])
        check(result.returncode == 0, f"auto-groups {stem} failed: {result.stderr[:400]}", failures)
        if result.returncode:
            return None
        with open(obj, "rb") as f:
            obj_bytes = f.read()
        with open(os.path.splitext(obj)[0] + ".glb", "rb") as f:
            glb_bytes = f.read()
        return obj_bytes, glb_bytes, parse_events(result.stdout)[-1]

    reference = None
    for label, group_sep, object_sep in (("space", " ", " "), ("tab", "\t", "\t"),
                                         ("mixed", " \t", "\t ")):
        grouped = lines.copy()
        grouped.insert(face_starts[1], f"o{object_sep}right")
        grouped.insert(face_starts[0], f"g{group_sep}left")
        group_input = os.path.join(workspace, f"groups-{label}.obj")
        with open(group_input, "w", encoding="utf-8") as f:
            f.write("\n".join(grouped) + "\n")
        result = export(f"groups-{label}-export", group_input, "--auto-groups", "crease")
        if result is None:
            continue
        names = {line for line in result[0].splitlines() if line.startswith(b"g ")}
        check(names == {b"g left", b"g right"}, f"{label} OBJ changed the input face-group names", failures)
        if label == "space":
            reference = result[:2]
        elif reference is not None:
            check(result[:2] == reference, f"{label} OBJ and GLB differ from space-delimited output", failures)

    default = export("groups-default", source)
    disabled = export("groups-default", source, "--auto-groups", "off")
    enabled = export("groups-default", source, "--auto-groups", "crease")
    kept = export("groups-kept", named, "--auto-groups", "crease")
    if not all((default, disabled, enabled, kept)):
        return
    check(default[:2] == disabled[:2], "explicit off changed default OBJ/GLB bytes", failures)
    obj, glb, report = enabled
    check([line for line in obj.splitlines() if not line.startswith(b"g ")] == default[0].splitlines(),
          "crease mode changed OBJ data outside group lines", failures)
    check("autoGroups" not in default[2] and "autoGroups" not in disabled[2],
          "default/off added an autoGroups report block", failures)
    expected = [b"g crease_0", b"g crease_1"]
    check(sorted(set(line for line in obj.splitlines() if line.startswith(b"g "))) == expected,
          "crease groups did not separate disconnected grids", failures)
    check(b"g retained" in kept[0].splitlines() and b"g crease_" not in kept[0],
          "auto-groups replaced an input group", failures)
    def check_glb_face_groups(obj, glb):
        size = struct.unpack_from("<I", glb, 12)[0]
        document = json.loads(glb[20:20 + size])
        extras = next((mesh["extras"] for mesh in document["meshes"]
                       if "AR_faceGroups" in mesh.get("extras", {})), {})
        groups = extras.get("AR_faceGroups")
        check(groups is not None, "GLB did not write face group extras", failures)
        if groups is not None:
            accessor = document["accessors"][groups["faceGroupIdsAccessor"]]
            view = document["bufferViews"][accessor["bufferView"]]
            offset = 20 + size + 8 + view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
            ids = struct.unpack_from(f"<{accessor['count']}I", glb, offset)
            obj_ids = []
            group_id = -1
            name_to_id = {name.encode(): index for index, name in enumerate(groups["names"])}
            for line in obj.splitlines():
                if line.startswith(b"g "):
                    group_id = name_to_id.get(line[2:], -1)
                elif line.startswith(b"f "):
                    obj_ids.append(group_id)
            check(groups["names"] == ["crease_0", "crease_1"]
                  and extras["AR_quads"]["faces"] == accessor["count"]
                  and tuple(obj_ids) == ids and set(ids) == {0, 1},
                  "GLB names/IDs do not match the OBJ face order", failures)

    check_glb_face_groups(obj, glb)
    plain_glb = os.path.join(workspace, "groups-plain-input.glb")
    pregrouped_glb = os.path.join(workspace, "groups-pregrouped-input.glb")
    for file, contents in ((plain_glb, default[1]), (pregrouped_glb, glb)):
        with open(file, "wb") as f:
            f.write(contents)
    check_pregrouped_glb_writes(binary, workspace, pregrouped_glb, failures)
    check_face_group_gate(pregrouped_glb, workspace, failures)
    from_glb = export("groups-from-glb", plain_glb, "--auto-groups", "crease")
    if from_glb is not None:
        check_glb_face_groups(*from_glb[:2])
        check(from_glb[2]["autoGroups"]["applied"] is True,
              "fresh GLB did not apply crease grouping", failures)

    rejected = os.path.join(workspace, "groups-rejected.glb")
    rerun = run(binary, ["--input", pregrouped_glb, "--output", rejected,
                         "--target-quads", "72", "--threads", "1", "--auto-groups", "crease",
                         "--json", "--log-level", "quiet"])
    rejected_events = parse_events(rerun.stdout)
    check(rerun.returncode == 1 and not os.path.exists(rejected) and rejected_events
          and all(event.get("type") != "result" for event in rejected_events)
          and "existing AR_faceGroups" in json.dumps(rejected_events[-1]),
          "pregrouped GLB remesh did not reject stale face IDs before writing", failures)
    check(report["autoGroups"]["generatedGroups"] == 2
          and kept[2]["autoGroups"]["applied"] is False,
          "auto-groups omitted applied/group-count report", failures)
    for label, args, message in (
            ("LOD", ["--output-format", "both", "--lods", "100%,50%"], "GLB LOD output"),
            ("invalid angle", ["--sharp-edge", "nan"], "--sharp-edge")):
        path = os.path.join(workspace, "crease-unsupported.obj")
        result = run(binary, ["--input", source, "--output", path, "--auto-groups", "crease", *args])
        check(result.returncode == 1 and message in result.stderr and not os.path.exists(path)
              and not os.path.exists(os.path.splitext(path)[0] + ".glb"),
              f"auto-groups accepted {label} or wrote an artifact", failures)
    bad = run(binary, ["--auto-groups", "bone"])
    check(bad.returncode != 0 and "off, crease or uv-chart" in bad.stderr,
          "unimplemented auto-groups mode was accepted", failures)


def check_uv_chart_group_export(binary, workspace, failures):
    def run_obj(mode, source, *extra, pack_items="face"):
        path = os.path.join(workspace, "uv-groups-out.obj")
        proc = run(binary, ["--input", source, "--output", path, "--target-quads", "60",
                            "--threads", "1", "--uv-pack-items", pack_items, "--log-level", "quiet",
                            "--json", "--auto-groups", mode, *extra])
        return proc, path

    # A real curved mesh, packed per face so every shared mesh edge is an
    # output UV seam. Read the serialized vt references instead of chart stats.
    source = os.path.join(workspace, "uv-groups-sphere.obj")
    write_sphere(source, rings=8, segments=12)
    baseline, path = run_obj("off", source)
    check(baseline.returncode == 0, "UV groups baseline failed: " + baseline.stderr[:300], failures)
    if baseline.returncode:
        return
    with open(path, encoding="utf-8") as f:
        before = f.read().splitlines()
    enabled, path = run_obj("uv-chart", source)
    check(enabled.returncode == 0, "UV groups run failed: " + enabled.stderr[:300], failures)
    if enabled.returncode:
        return
    with open(path, encoding="utf-8") as f:
        after = f.read().splitlines()
    check([line for line in after if not line.startswith("g ")] == before,
          "UV chart grouping changed non-group OBJ data", failures)
    def read_groups(lines):
        uv = [tuple(map(float, line.split()[1:3])) for line in lines if line.startswith("vt ")]
        group = ""
        labels = []
        edge_uses = {}
        for line in lines:
            if line.startswith("g "):
                group = line[2:]
            elif line.startswith("f "):
                labels.append(group)
                corners = [token.split("/")[:2] for token in line.split()[1:]]
                for a, b in zip(corners, corners[1:] + corners[:1]):
                    endpoints = sorted(((int(a[0]), uv[int(a[1]) - 1]), (int(b[0]), uv[int(b[1]) - 1])))
                    edge_uses.setdefault(tuple(v for v, _ in endpoints), []).append(
                        (tuple(point for _, point in endpoints), group))
        return labels, [uses for uses in edge_uses.values() if len(uses) == 2]

    def joined(uses):
        return all(abs(a - b) <= 1e-6 for u, v in zip(uses[0][0], uses[1][0])
                   for a, b in zip(u, v))

    labels, shared = read_groups(after)
    check(bool(shared) and not any(joined(uses) for uses in shared),
          "fixture does not contain per-face UV seams in the serialized OBJ", failures)
    report = parse_events(enabled.stdout)[-1]
    check(labels == [f"chart_{i}" for i in range(len(labels))]
          and report.get("autoGroups", {}).get("generatedGroups") == len(labels),
          "UV islands did not round-trip to per-face chart groups", failures)
    continuous, path = run_obj("uv-chart", source, pack_items="chart")
    check(continuous.returncode == 0, "continuous UV groups run failed: " + continuous.stderr[:300], failures)
    if continuous.returncode:
        return
    with open(path, encoding="utf-8") as f:
        labels, shared = read_groups(f.read().splitlines())
    joined_edges = [uses for uses in shared if joined(uses)]
    report = parse_events(continuous.stdout)[-1]
    group_count = report.get("autoGroups", {}).get("generatedGroups")
    check(bool(joined_edges) and all(uses[0][1] == uses[1][1] for uses in joined_edges)
          and "" not in labels and group_count == len(set(labels)) < len(labels),
          "serialized OBJ faces with matching UVs did not share a chart group", failures)
    def export_glb(stem, mode, pack_items, *extra, input_path=source):
        output = os.path.join(workspace, stem + ".glb")
        process = run(binary, ["--input", input_path, "--output", output, "--target-quads", "60",
                               "--threads", "1", "--uv-pack-items", pack_items, "--auto-groups", mode,
                               "--log-level", "quiet", "--json", *extra])
        return process, output

    def glb_groups(path):
        document, body = read_glb(path)
        mesh = document["meshes"][0]
        extra = mesh["extras"]
        quad_data = extra["AR_quads"]
        attrs = mesh["primitives"][0]["attributes"]
        check(len(document["nodes"]) == 1
              and all(primitive["attributes"].get("TEXCOORD_0") == attrs["TEXCOORD_0"]
                      and primitive["attributes"].get("POSITION") == attrs["POSITION"]
                      for primitive in mesh["primitives"]),
              "GLB polygon and chart extras do not share node-wide position/UV streams", failures)

        def stream(index, width, kind):
            values, item = accessor_values(document, body, index, failures, "UV chart smoke")
            check(item is not None and item["componentType"] == kind,
                  "GLB chart fixture has an unexpected accessor type", failures)
            return [tuple(values[i:i + width]) for i in range(0, len(values), width)]

        groups = extra.get("AR_faceGroups")
        ids = [] if groups is None else [row[0] for row in stream(groups["faceGroupIdsAccessor"], 1, 5125)]
        return (ids, groups, len(mesh["primitives"]), stream(quad_data["faceSizesAccessor"], 1, 5125),
                stream(quad_data["faceCornersAccessor"], 1, 5125), stream(attrs["POSITION"], 3, 5126),
                stream(attrs["TEXCOORD_0"], 2, 5126))

    material_source = os.path.join(workspace, "uv-groups-material-sphere.obj")
    with open(source, encoding="utf-8") as f, open(material_source, "w", encoding="utf-8") as target:
        heights = []
        last_material = ""
        for line in f:
            if line.startswith("v "):
                heights.append(float(line.split()[3]))
            if line.startswith("f "):
                height = sum(heights[int(index) - 1] for index in line.split()[1:])
                material = "north" if height >= 0 else "south"
                if last_material != material:
                    target.write(f"usemtl {material}\n")
                    last_material = material
            target.write(line)

    for packing, input_path, extra in (
            ("face", source, []), ("chart", source, []),
            ("chart", material_source, ["--material-boundaries"])):
        off, off_path = export_glb("uv-glb-off", "off", packing, *extra, input_path=input_path)
        grouped, group_path = export_glb("uv-glb-groups", "uv-chart", packing, *extra, input_path=input_path)
        check(off.returncode == 0 and grouped.returncode == 0,
              "GLB UV group run failed: " + grouped.stderr[:400], failures)
        if off.returncode or grouped.returncode:
            return
        ids, groups, primitive_count, sizes, corners, positions, coords = glb_groups(group_path)
        old_ids, old_groups, *old_streams = glb_groups(off_path)
        check(not old_ids and old_groups is None
              and [primitive_count, sizes, corners, positions, coords] == old_streams
              and primitive_count == (2 if extra else 1),
              "GLB grouping changed primitive UV/geometry or added groups when off", failures)
        check(groups is not None and len(ids) == len(sizes)
              and groups["names"] == [f"chart_{i}" for i in range(len(set(ids)))]
              and parse_events(grouped.stdout)[-1].get("autoGroups", {}).get("generatedGroups") == len(set(ids)),
              "GLB chart accessor count, names or report did not match serialized faces", failures)
        if not groups or len(ids) != len(sizes):
            return
        pairs = {}
        offset = 0
        for face_index, (size,) in enumerate(sizes):
            indices = [row[0] for row in corners[offset:offset + size]]
            offset += size
            for a, b in zip(indices, indices[1:] + indices[:1]):
                endpoints = sorted(((positions[a], coords[a]), (positions[b], coords[b])))
                pairs.setdefault(tuple(point for point, _ in endpoints), []).append(
                    (tuple(uv for _, uv in endpoints), face_index))
        shared = [uses for uses in pairs.values() if len(uses) == 2]
        joined_edges = [uses for uses in shared if joined(uses)]
        neighbors = [set() for _ in sizes]
        for (_, a), (_, b) in joined_edges:
            neighbors[a].add(b)
            neighbors[b].add(a)
        expected = [-1] * len(sizes)
        component = 0
        for seed in range(len(sizes)):
            if expected[seed] >= 0:
                continue
            stack = [seed]
            while stack:
                face = stack.pop()
                if expected[face] < 0:
                    expected[face] = component
                    stack.extend(neighbors[face])
            component += 1
        check(bool(shared) and (bool(joined_edges) == (packing == "chart")) and ids == expected,
              "GLB face group IDs did not match actual serialized UV components", failures)
        check((len(set(ids)) == len(ids)) == (packing == "face"),
              "GLB packed face/chart modes did not distinguish connectivity", failures)

    for args in (["--output-format", "both"], ["--lods", "100%,50%"],
                 ["--gltf-quantize"], ["--gltf-compress", "meshopt"], ["--bake-textures"]):
        bad, output = export_glb("uv-glb-rejected", "uv-chart", "chart", *args)
        check(bad.returncode == 1 and not os.path.exists(output)
              and not os.path.exists(os.path.splitext(output)[0] + ".obj")
              and "requires primary unbaked GLB" in json.dumps(parse_events(bad.stdout)),
              f"unsupported GLB chart variant was not cleanly rejected: {args}", failures)
    for suffix in (".obj", ".glb"):
        sentinel_path = os.path.join(workspace, "uv-glb-alias-rejected" + suffix)
        with open(sentinel_path, "wb") as file:
            file.write(b"existing output")
    alias_obj = os.path.join(workspace, "uv-glb-alias-rejected.obj")
    alias = run(binary, ["--input", source, "--output", alias_obj, "--output-format", "glb",
                         "--auto-groups", "uv-chart", "--json"])
    check(alias.returncode == 1 and "with a .glb output path" in json.dumps(parse_events(alias.stdout)),
          "GLB chart mode accepted the OBJ plus GLB alias", failures)
    for suffix in (".obj", ".glb"):
        with open(os.path.join(workspace, "uv-glb-alias-rejected" + suffix), "rb") as file:
            check(file.read() == b"existing output", "rejected GLB chart mode overwrote an output", failures)
    foreign, output = export_glb("uv-glb-input-rejected", "uv-chart", "face", input_path=off_path)
    check(foreign.returncode == 1 and not os.path.exists(output)
          and "one node, one mesh and one primitive" in json.dumps(parse_events(foreign.stdout)),
          "unsupported multi-primitive GLB input was not cleanly rejected", failures)
    named_source = os.path.join(workspace, "uv-groups-named-sphere.obj")
    with open(source, encoding="utf-8") as f, open(named_source, "w", encoding="utf-8") as target:
        target.write("g authored_chart_group\n" + f.read())
    named, output = export_glb("uv-glb-named", "uv-chart", "face", input_path=named_source)
    check(named.returncode == 0, "authored GLB chart group export failed", failures)
    if not named.returncode:
        named_ids, named_groups, *_ = glb_groups(output)
        check(named_groups and named_groups["names"] == ["authored_chart_group"] and set(named_ids) == {0}
              and parse_events(named.stdout)[-1].get("autoGroups", {}).get("applied") is False,
              "GLB UV chart mode replaced an authored group", failures)

    os.remove(path)
    invalid, _ = run_obj("uv-chart", source, "--no-uv")
    check(invalid.returncode == 1 and not os.path.exists(path)
          and "requires corner or seam UVs" in json.dumps(parse_events(invalid.stdout)),
          "UV chart grouping without UVs silently wrote an artifact", failures)



def check_glb_input_uv_chart_groups(binary, workspace, failures):
    from fixtures.make_glb_fixture import GlbBuilder, build, write_glb

    obj = os.path.join(workspace, "glb-uv-input-sphere.obj")
    write_sphere(obj, rings=8, segments=12)
    vertices, indices = [], []
    with open(obj, encoding="utf-8") as file:
        for line in file:
            if line.startswith("v "):
                vertices.extend(map(float, line.split()[1:]))
            elif line.startswith("f "):
                indices.extend(int(i) - 1 for i in line.split()[1:])
    builder = GlbBuilder()
    positions = builder.floats(vertices, "VEC3", 3, 34962, bounds=True)
    normals = builder.floats(vertices, "VEC3", 3, 34962)
    triangles = builder.uints(indices, 5123, "SCALAR", 1, 34963)
    primitive = {"attributes": {"POSITION": positions, "NORMAL": normals},
                 "indices": triangles, "material": 0}
    doc = {
        "asset": {"version": "2.0"},
        "scenes": [{"nodes": [0]}], "scene": 0,
        "nodes": [{"mesh": 0, "name": "static chart fixture", "extras": {"marker": "keep"}}],
        "meshes": [{"name": "sphere", "primitives": [primitive], "extras": {"marker": "keep"}}],
        "materials": [{"name": "existing material", "pbrMetallicRoughness": {"metallicFactor": 0}}],
        "accessors": builder.accessors, "bufferViews": builder.views,
        "buffers": [{"byteLength": len(builder.binary)}],
    }

    def fixture(stem, document, data=None):
        path = os.path.join(workspace, stem + ".glb")
        write_glb(path, document, bytes(builder.binary) if data is None else data)
        return path

    plain = fixture("uv-input-plain", doc)
    transformed = copy.deepcopy(doc)
    transform = {
        "translation": [1.25, -0.5, 2],
        "rotation": [0, 0, 0.3826834323650898, 0.9238795325112867],
        "scale": [2, 0.7, 1.4],
    }
    transformed["nodes"][0].update(transform)
    posed = fixture("uv-input-transformed", transformed)

    def export(stem, src, mode, packing, layout, extra=(), env=None):
        path = os.path.join(workspace, stem + ".glb")
        args = ["--input", src, "--output", path, "--target-quads", "60", "--threads", "1",
                "--uv-pack-items", packing, "--uv-mode", layout, "--auto-groups", mode,
                "--log-level", "quiet", "--json", *extra]
        return run(binary, args, env=env), path

    def expected_chart_ids(document, body):
        mesh = document["meshes"][0]
        quad = mesh["extras"]["AR_quads"]
        prim = mesh["primitives"][0]
        label = "GLB input UV group smoke"

        def values(index):
            return accessor_values(document, body, index, failures, label)[0]

        sizes = values(quad["faceSizesAccessor"])
        corners = values(quad["faceCornersAccessor"])
        flat_positions = values(prim["attributes"]["POSITION"])
        flat_uvs = values(prim["attributes"]["TEXCOORD_0"])
        xyz = [tuple(flat_positions[i:i+3]) for i in range(0, len(flat_positions), 3)]
        uv = [tuple(flat_uvs[i:i+2]) for i in range(0, len(flat_uvs), 2)]
        adjacent = {}
        offset = 0
        for face, size in enumerate(sizes):
            ids = corners[offset:offset + size]
            offset += size
            for a, b in zip(ids, ids[1:] + ids[:1]):
                ends = sorted(((xyz[a], uv[a]), (xyz[b], uv[b])))
                edge = tuple(point for point, _ in ends)
                adjacent.setdefault(edge, []).append((face, tuple(v for _, v in ends)))
        check(offset == len(corners), label + " corner count differs from face sizes", failures)
        neighbors = [set() for _ in sizes]
        joined = 0
        shared = 0
        for uses in adjacent.values():
            if len(uses) != 2 or uses[0][0] == uses[1][0]:
                continue
            shared += 1
            (a, u), (b, v) = uses
            if all(abs(x - y) <= 1e-6 for p, q in zip(u, v) for x, y in zip(p, q)):
                joined += 1
                neighbors[a].add(b)
                neighbors[b].add(a)
        groups = [-1] * len(sizes)
        component = 0
        for seed in range(len(sizes)):
            if groups[seed] >= 0:
                continue
            stack = [seed]
            while stack:
                face = stack.pop()
                if groups[face] < 0:
                    groups[face] = component
                    stack.extend(neighbors[face])
            component += 1
        return groups, shared, joined

    grouped_input = None
    for case, source, source_doc, packing, layout, env in (
            ("plain-chart", plain, doc, "chart", "corner", None),
            ("plain-face", plain, doc, "face", "seam", None),
            ("transformed-chart", posed, transformed, "chart", "seam", None),
            ("transformed-face-no-reorder", posed, transformed, "face", "corner",
             dict(os.environ, AUTO_REMESH_NO_VERTEX_FETCH="1"))):
        off, old_path = export("uv-input-" + case + "-off", source, "off", packing, layout, env=env)
        on, new_path = export("uv-input-" + case + "-on", source, "uv-chart", packing, layout, env=env)
        check(off.returncode == 0 and on.returncode == 0,
              "GLB input " + case + " chart mode failed: " + on.stderr[:400], failures)
        if off.returncode or on.returncode:
            continue
        before, old_bin = read_glb(old_path)
        after, new_bin = read_glb(new_path)
        extra = after["meshes"][0]["extras"]
        groups = extra.get("AR_faceGroups")
        check(groups is not None, case + " missing generated GLB face groups", failures)
        if groups is None:
            continue
        group_ids, accessor = accessor_values(after, new_bin, groups["faceGroupIdsAccessor"],
                                              failures, "GLB input chart groups")
        group_ids = list(group_ids)
        expected, shared, joined = expected_chart_ids(after, new_bin)
        group_count = len(set(expected))
        check(accessor["componentType"] == 5125 and group_ids == expected
              and groups["names"] == ["chart_" + str(i) for i in range(group_count)],
              case + " GLB group components differ from serialized UV and polygon adjacency", failures)
        check(shared > 0 and (joined > 0) == (packing == "chart"),
              case + " GLB emitted wrong connectivity class", failures)
        check(parse_events(on.stdout)[-1].get("autoGroups") ==
              {"mode": "uv-chart", "applied": True, "generatedGroups": group_count}
              and "autoGroups" not in parse_events(off.stdout)[-1],
              case + " GLB UV group report incorrect", failures)
        check(before["nodes"] == after["nodes"] == source_doc["nodes"]
              and before["materials"] == after["materials"] == source_doc["materials"],
              case + " GLB node transform or material changed", failures)
        group_index = groups["faceGroupIdsAccessor"]
        group_view = accessor["bufferView"]
        check(group_index == len(after["accessors"]) - 1
              and group_view == len(after["bufferViews"]) - 1,
              case + " groups introduced unexpected accessor layout", failures)
        extra.pop("AR_faceGroups")
        after["accessors"].pop(group_index)
        after["bufferViews"].pop(group_view)
        after["buffers"][0]["byteLength"] = before["buffers"][0]["byteLength"]
        check(before == after and new_bin[:len(old_bin)] == old_bin
              and len(new_bin) == len(old_bin) + 4 * len(group_ids),
              case + " grouping altered existing serialized GLB payload", failures)
        grouped_input = new_path

    bad_inputs = []
    multi_node = copy.deepcopy(doc)
    multi_node["nodes"].append({"mesh": 0, "name": "second instance"})
    multi_node["scenes"][0]["nodes"].append(1)
    bad_inputs.append(("multi-node", fixture("uv-input-instances", multi_node)))
    multi_mesh = copy.deepcopy(doc)
    multi_mesh["meshes"].append(copy.deepcopy(doc["meshes"][0]))
    bad_inputs.append(("multi-mesh", fixture("uv-input-unused-mesh", multi_mesh)))
    multi_primitive = copy.deepcopy(doc)
    multi_primitive["meshes"][0]["primitives"].append(copy.deepcopy(primitive))
    bad_inputs.append(("multi-primitive", fixture("uv-input-primitives", multi_primitive)))
    morph = copy.deepcopy(doc)
    morph["meshes"][0]["primitives"][0]["targets"] = [{"POSITION": positions}]
    morph["meshes"][0]["weights"] = [0]
    bad_inputs.append(("morph", fixture("uv-input-morph", morph)))
    skin_doc, skin_bin = build()
    bad_inputs.append(("skin", fixture("uv-input-skinned", skin_doc, skin_bin)))
    time = builder.add_accessor(struct.pack("<2f", 0, 1), 5126, "SCALAR", 2,
                                bounds=([0], [1]))
    translation = builder.floats([0, 0, 0, 1, 0, 0], "VEC3", 3)
    animated = copy.deepcopy(doc)
    animated["buffers"][0]["byteLength"] = len(builder.binary)
    animated["animations"] = [{
        "channels": [{"sampler": 0, "target": {"node": 0, "path": "translation"}}],
        "samplers": [{"input": time, "output": translation}],
    }]
    bad_inputs.append(("animation", fixture("uv-input-animation", animated)))
    if grouped_input is not None:
        bad_inputs.append(("existing groups", grouped_input))
    text_path = os.path.join(workspace, "uv-input-text.gltf")
    with open(text_path, "w", encoding="utf-8") as file:
        json.dump(doc, file)
    bad_inputs.append(("text glTF", text_path))

    reject_glb = os.path.join(workspace, "uv-input-reject.glb")
    reject_obj = os.path.join(workspace, "uv-input-reject.obj")

    def reject(label, source, flags=(), target=reject_glb):
        for path in (reject_obj, reject_glb):
            with open(path, "wb") as file:
                file.write(b"existing output")
        result = run(binary, ["--input", source, "--output", target, "--target-quads", "60",
                              "--auto-groups", "uv-chart", "--json", *flags])
        expected = "AR_faceGroups" if label == "existing groups" else "--auto-groups uv-chart"
        check(result.returncode == 1 and expected in json.dumps(parse_events(result.stdout)),
              label + " unsupported GLB UV grouping was not rejected", failures)
        for path in (reject_obj, reject_glb):
            with open(path, "rb") as file:
                check(file.read() == b"existing output", label + " overwrote a protected output", failures)

    for label, source in bad_inputs:
        reject(label, source)
    for label, args in (
            ("dual", ["--output-format", "both"]), ("LOD", ["--lods", "100%,50%"]),
            ("baked", ["--bake-textures"]), ("geometric bake", ["--bake-geom-ao"]),
            ("quantize", ["--gltf-quantize"]), ("compress", ["--gltf-compress", "meshopt"]),
            ("no UV", ["--no-uv"]), ("vertex UV", ["--uv-mode", "vertex"]),
            ("hybrid UV", ["--uv-mode", "hybrid"]), ("auto select", ["--auto-select"]),
            ("check only", ["--check-only"])):
        reject(label, plain, args)
    reject("OBJ output", plain, target=reject_obj)
    reject("GLB sidecar", plain, ["--output-format", "glb"], target=reject_obj)


def check_report_contract(binary, workspace, failures):
    source = os.path.join(workspace, "report-source.obj")
    mesh = os.path.join(workspace, "report-mesh.obj")
    report = os.path.join(workspace, "receipt.json")
    write_sphere(source, rings=8, segments=16)
    open(report, "wb").close()
    command = ["--input", source, "--output", mesh, "--target-quads", "100", "--log-level", "quiet"]

    preflight = run(binary, command + ["--check-only", "--report", report])
    check(preflight.returncode == 0 and os.path.getsize(report) > 0 and not os.path.exists(mesh),
          "report-only preflight did not deliver a report without a mesh", failures)
    if os.path.getsize(report) > 0:
        with open(report, encoding="utf-8") as handle:
            receipt = json.load(handle)
        check(receipt.get("checkOnly") is True and receipt.get("output") is None,
              "preflight report does not identify input-only analysis", failures)

    remesh = run(binary, command + ["--json", "--report", report])
    result_lines = remesh.stdout.splitlines()
    check(remesh.returncode == 0 and result_lines and os.path.isfile(report) and os.path.isfile(mesh),
          "single-mesh run failed to replace an earlier report", failures)
    if result_lines and os.path.isfile(report):
        with open(report, "rb") as handle:
            check(handle.read() == (result_lines[-1] + "\n").encode(),
                  "report file differs from the terminal result line", failures)

    missing = os.path.join(workspace, "missing-directory", "receipt.json")
    failed = run(binary, command + ["--json", "--report", missing])
    events = [event.get("type") for event in parse_events(failed.stdout)]
    check(failed.returncode == 3 and events and events[-1] == "error" and "result" not in events
          and not os.path.exists(missing) and os.path.isfile(mesh),
          "failed report was not the sole terminal error or removed a mesh", failures)

    for report_alias in (source, os.path.join(workspace, ".", "report-mesh.obj")):
        with open(report_alias, "rb") as handle:
            original = handle.read()
        rejected = run(binary, command + ["--json", "--report", report_alias])
        with open(report_alias, "rb") as handle:
            check(rejected.returncode == 1 and handle.read() == original,
                  "report aliased an input or output", failures)

    unrelated = os.path.join(workspace, "unrelated.json")
    with open(unrelated, "wb") as handle:
        handle.write(b'{"other":"data"}')
    rejected = run(binary, command + ["--check-only", "--json", "--report", unrelated])
    with open(unrelated, "rb") as handle:
        check(rejected.returncode == 3 and handle.read() == b'{"other":"data"}',
              "preflight report overwrote an unrelated file", failures)
    check(not any(name.startswith(".ar-report-") for name in os.listdir(workspace)),
          "report left its staging files behind", failures)


def check_material_variants(binary: str, workspace: str, failures: list) -> None:
    """Keep live variant assignments or fail before rewriting a primitive."""
    import copy
    from pathlib import Path
    from fixtures.make_glb_fixture import build, write_glb

    variant = "KHR_materials_variants"
    doc, buf = build()
    doc["materials"][1]["pbrMetallicRoughness"]["baseColorTexture"] = {"index": 0}
    doc["extensionsUsed"] = [variant]
    doc["extensions"] = {variant: {"variants": [{"name": "Detail"}]}}
    doc["meshes"].append(copy.deepcopy(doc["meshes"][0]))
    doc["nodes"].append({"mesh": 1, "skin": 0})
    doc["scenes"][0]["nodes"].append(len(doc["nodes"]) - 1)
    sibling = doc["meshes"][1]["primitives"]
    sibling.pop()
    binding = {"mappings": [{"material": 1, "variants": [0]}]}
    sibling[0]["extensions"] = {variant: binding}
    src, target = Path(workspace, "variants.glb"), Path(workspace, "variants-out.glb")
    sentinel = b"existing mesh"

    def export(*flags):
        write_glb(src, doc, buf)
        target.write_bytes(sentinel)
        proc = run(binary, ["-i", str(src), "-o", str(target), "-q", "64", "--threads", "1", "--json", *flags])
        return proc.returncode, parse_events(proc.stdout)

    code, events = export()
    check(code == 1 and events[-1]["type"] == "error" and variant in events[-1]["message"]
          and target.read_bytes() == sentinel, "all-node GLB silently discarded primitive variants", failures)
    code, events = export("--check-only")
    check(code == 0 and target.read_bytes() == sentinel, "read-only variant preflight failed", failures)
    code, events = export("--min-remesh-faces", "5")
    if code or events[-1].get("skippedByMinimum") != 1:
        check(False, "an untouched variant-bearing sibling blocked export", failures)
    else:
        result, _ = read_glb(target)
        material = result["meshes"][1]["primitives"][0]["extensions"][variant]
        check(material == binding and result["extensions"][variant] == doc["extensions"][variant]
              and result["materials"][1] == doc["materials"][1], "passthrough variant mapping changed", failures)
    def variant_texture(gltf, data, index):
        tex = gltf["materials"][index]["pbrMetallicRoughness"]["baseColorTexture"]["index"]
        texture = gltf["textures"][tex]
        image = gltf["images"][texture["source"]]
        view = gltf["bufferViews"][image["bufferView"]]
        start = view.get("byteOffset", 0)
        return data[start:start + view["byteLength"]], gltf["samplers"][texture["sampler"]]

    def check_bake(variant_slot):
        code, events = export("--min-remesh-faces", "5", "--bake-textures", "--bake-res", "512")
        if code or events[-1].get("skippedByMinimum") != 1:
            check(False, "selective bake blocked a passthrough variant", failures)
            return
        result, baked_buf = read_glb(target)
        check(result["meshes"][1]["primitives"][0]["extensions"][variant] == binding
              and result["materials"][variant_slot] == doc["materials"][variant_slot]
              and variant_texture(result, baked_buf, variant_slot) == variant_texture(doc, buf, variant_slot),
              "passthrough variant mapping, material, image or sampler changed during baking", failures)
        if variant_slot == 1:
            cooked = [prim["material"] for prim in result["meshes"][0]["primitives"]]
            check(variant_slot not in cooked and len(set(cooked)) == 2,
                  "rebaked mesh did not get a dedicated material", failures)

    check_bake(1)
    code, events = export("--auto-select", "--bake-textures", "--bake-res", "512")
    check(code == 1 and variant in events[-1].get("message", "") and target.read_bytes() == sentinel,
          "single-target bake altered an untouched variant", failures)
    doc["materials"].append(copy.deepcopy(doc["materials"][1]))
    binding["mappings"][0]["material"] = 2
    check_bake(2)
    for prim in doc["meshes"][0]["primitives"]:
        del prim["material"]
    sibling[0]["material"] = 1
    binding["mappings"][0]["material"] = 0
    code, events = export("--auto-select", "--bake-geom-ao", "--bake-res", "512")
    check(code == 1 and variant in events[-1].get("message", "") and target.read_bytes() == sentinel,
          "implicit geometric slot zero replaced the untouched variant's material", failures)
    code, events = export("--auto-select", "--bake-textures", "--bake-res", "512")
    check(code == 0 and read_glb(target)[0]["materials"][0] == doc["materials"][0],
          "a texture-only bake without any bound surfaces blocked an untouched variant", failures)
    del sibling[0]["extensions"]
    code, events = export()
    check(code == 0 and events[-1].get("meshes") == 2, "an unused global variant list blocked export", failures)


def check_export_file_errors(binary, workspace, failures):
    source = os.path.join(workspace, "export-error-source.obj")
    write_sphere(source, rings=8, segments=16)
    parent_file = os.path.join(workspace, "export-parent-is-file")
    with open(parent_file, "xb") as handle:
        handle.write(b"not a directory")
    report = os.path.join(workspace, "unexpected-export-error-report.json")
    for extension in ("obj", "glb"):
        output = os.path.join(parent_file, "out." + extension)
        proc = run(binary, ["--input", source, "--output", output, "--target-quads", "100",
                            "--report", report, "--json", "--log-level", "quiet"])
        events = parse_events(proc.stdout)
        terminal = [event for event in events if event.get("type") in ("result", "error")]
        failure = terminal[0] if len(terminal) == 1 else {}
        details = failure.get("fileError", {})
        number = details.get("errno")
        check(proc.returncode == 3 and failure.get("type") == "error"
              and failure.get("message", "").startswith("failed to write ")
              and details.get("stage") == "open-temp"
              and type(number) is int and number > 0 and details.get("osMessage"),
              "missing export open error context for " + extension + ": " + repr(terminal), failures)
        check(not os.path.exists(output) and not os.path.exists(output + ".tmp") and not os.path.exists(report),
              "failed export published an output or report for " + extension, failures)
    with open(parent_file, "rb") as handle:
        check(handle.read() == b"not a directory", "failed export changed its non-directory parent", failures)

    multi = os.path.join(workspace, "export-multi.glb")
    fixture_tool = os.path.join(os.path.dirname(__file__), "fixtures", "make_multi_fixture.py")
    subprocess.run([sys.executable, fixture_tool, "--output", multi], check=True, capture_output=True)
    dest = os.path.join(workspace, "multi-destination.glb")
    os.mkdir(dest)
    keep = os.path.join(dest, "keep.txt")
    with open(keep, "xb") as handle:
        handle.write(b"existing destination")
    proc = run(binary, ["--input", multi, "--output", dest, "--target-quads", "60",
                        "--report", report, "--json", "--log-level", "quiet"])
    terminal = [event for event in parse_events(proc.stdout) if event.get("type") in ("result", "error")]
    failure = terminal[0] if len(terminal) == 1 else {}
    check(proc.returncode == 3 and failure.get("type") == "error"
          and failure.get("message", "").startswith("failed to replace ")
          and failure.get("fileError", {}).get("stage") == "replace-output",
          "multi-mesh final publication did not emit its sole staged error: " + repr(terminal), failures)
    with open(keep, "rb") as handle:
        check(handle.read() == b"existing destination" and not os.path.exists(dest + ".partial")
              and not os.path.exists(report),
              "failed multi-mesh publication changed its target or left output staging", failures)


def main():
    parser = argparse.ArgumentParser(description="CLI JSON contract smoke test.")
    parser.add_argument("binary", nargs="?",
                        default=os.path.join("build", "cli", "dist", "autoremesher.exe"))
    options = parser.parse_args()
    binary = options.binary
    if not os.path.isfile(binary):
        print("smoke: binary not found: %s" % binary, file=sys.stderr)
        return 1

    failures = []
    with tempfile.TemporaryDirectory() as workspace:
        check_material_variants(binary, workspace, failures)
        from gates.bone_color_id import check_bone_color_id
        check_bone_color_id(binary, workspace, failures)
        check_export_file_errors(binary, workspace, failures)
        check_report_contract(binary, workspace, failures)
        check_obj_polygons(binary, workspace, failures)
        check_crease_group_exports(binary, workspace, failures)
        check_uv_chart_group_export(binary, workspace, failures)
        check_glb_input_uv_chart_groups(binary, workspace, failures)
        model = os.path.join(workspace, "sphere.obj")
        write_sphere(model)

        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "out.obj"),
                            "--target-quads", "2000", "--json", "--quiet"])
        check(proc.returncode == 0, "exit code %d" % proc.returncode, failures)
        # --quiet silences the run's narration, and since M15 one line is exempt from
        # that: the deprecation notice --quiet itself now triggers (docs/cli-protocol.md,
        # "Deprecated flags").  Everything else on stderr is still a failure, so this
        # stays a check on --quiet rather than an amnesty.
        narration = [line for line in proc.stderr.splitlines()
                     if " is deprecated; " not in line]
        check(not narration, "--quiet printed to stderr: %r" % proc.stderr[:200], failures)

        events = parse_events(proc.stdout)
        types = [event.get("type") for event in events]
        check(bool(events), "no JSON events", failures)
        check(types[-1] == "result",
              "stream ended with %r, not result" % (types[-1] if types else None), failures)
        check("input" in types, "no input event", failures)
        input_codes = [event.get("code") for event in events
                       if event.get("type") == "warning"
                       and str(event.get("code", "")).startswith("input_")]
        check(not input_codes, "closed sphere flagged as unhealthy: %r" % input_codes, failures)

        result = events[-1] if events else {}
        for key in ("output", "seconds", "vertices", "quads", "nonQuads", "triangles",
                    "requestedQuads", "quadsError", "exactTargetQuads", "preset",
                    "islands", "coresBusy", "peakMemoryMb", "topology", "holes",
                    "patches", "phases"):
            check(key in result, "result is missing %r" % key, failures)
        topology = result.get("topology", {})
        for side in ("input", "output"):
            block = topology.get(side, {})
            for field in ("vertices", "faces", "quads", "nonQuads", "triangles",
                          "boundaryEdges", "boundaryLoops", "nonManifoldEdges",
                          "components", "degenerateFaces"):
                check(field in block, "topology.%s is missing %r" % (side, field), failures)
        for field in ("filled", "ignored", "facesAdded"):
            check(field in result.get("holes", {}), "holes is missing %r" % field, failures)
        for field in ("kept", "dropped"):
            check(field in result.get("patches", {}), "patches is missing %r" % field, failures)
        phases = result.get("phases", [])
        check(bool(phases), "phases is empty", failures)
        for phase in phases:
            if not all(key in phase for key in ("name", "ms", "accumulated")):
                failures.append("phase entry is missing a field: %r" % phase)
                break
        check(topology.get("output", {}).get("boundaryLoops", 1) == 0,
              "closed sphere came back open", failures)

        # UVs and normals are what makes the output usable downstream: a quad mesh
        # without vt has to be re-unwrapped before it can be textured.
        obj = count_obj(os.path.join(workspace, "out.obj"))
        check(result.get("uvs") is True, "result does not report uvs", failures)
        mode = result.get("uvMode")
        check(mode in ("vertex", "corner", "hybrid"), "unknown uvMode %r" % mode, failures)
        if mode == "corner":
            check(obj["vt"] == obj["corners"],
                  "vt lines %d for %d face corners (corner mode)" % (obj["vt"], obj["corners"]), failures)
        else:
            # vertex mode: one vt per vertex; hybrid: vertex ones plus corners for the
            # faces the vertex UVs would stretch.
            check(obj["vt"] >= obj["v"] and obj["vt"] <= obj["v"] + obj["corners"],
                  "vt lines %d outside [%d, %d] for mode %r"
                  % (obj["vt"], obj["v"], obj["v"] + obj["corners"], mode), failures)
        check(obj["vn"] == obj["v"], "vn lines %d for %d vertices" % (obj["vn"], obj["v"]), failures)
        check(obj["slashed"] == obj["f"], "faces are missing the vt/vn references", failures)

        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "bare.obj"),
                            "--target-quads", "500", "--no-uv", "--no-normals", "--quiet"])
        bare = count_obj(os.path.join(workspace, "bare.obj"))
        check(proc.returncode == 0 and bare["vt"] == 0 and bare["vn"] == 0,
              "--no-uv/--no-normals still wrote vt=%d vn=%d" % (bare["vt"], bare["vn"]), failures)

        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "exact.obj"),
                            "--target-quads", "2000", "--exact-target-quads", "--json", "--quiet"])
        check(proc.returncode == 0, "exact run exit code %d" % proc.returncode, failures)
        exact = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
        quads = exact.get("quads", 0)
        error = abs(quads - 2000) / 2000.0
        check(error <= 0.15,
              "exact solve landed %d quads for 2000 (%.1f%%)" % (quads, error * 100.0), failures)

        shell = os.path.join(workspace, "shell.obj")
        kept = []
        with open(model, "r", encoding="utf-8") as handle:
            for line in handle:
                if line.startswith("f "):
                    indices = [int(token) for token in line.split()[1:]]
                    if any(index < 50 for index in indices):
                        continue
                kept.append(line)
        with open(shell, "w", encoding="utf-8") as handle:
            handle.writelines(kept)
        proc = run(binary, ["--input", shell, "--output", os.path.join(workspace, "shell_out.obj"),
                            "--target-quads", "800", "--json", "--quiet"])
        codes = [event.get("code") for event in parse_events(proc.stdout)
                 if event.get("type") == "warning"]
        check("input_open_boundary" in codes,
              "open shell did not warn about its boundary (codes: %r)" % codes, failures)

        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "dev.obj"),
                            "--target-quads", "500", "--deviation", "--json", "--quiet"])
        deviation = (parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}).get("deviation", {})
        check(proc.returncode == 0 and deviation.get("samples", 0) > 0,
              "deviation did not report samples: %r" % deviation, failures)
        check(deviation.get("max", 0.0) < 0.5,
              "deviation max %r is implausibly large" % deviation.get("max"), failures)

        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "uvmode.obj"),
                            "--target-quads", "500", "--uv-mode", "vertex", "--json", "--quiet"])
        vertex_mode = (parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}).get("uvMode")
        check(proc.returncode == 0 and vertex_mode == "vertex",
              "uv-mode vertex not honoured: %r" % vertex_mode, failures)

        # Symmetry cuts and mirrors: the result has to say what it cut and welded.
        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "sym.obj"),
                            "--target-quads", "800", "--symmetry", "x", "--json", "--quiet"])
        check(proc.returncode == 0, "symmetry run exit code %d" % proc.returncode, failures)
        sym_events = parse_events(proc.stdout)
        sym_result = sym_events[-1] if sym_events else {}
        symmetry = sym_result.get("symmetry", {})
        check(symmetry.get("axis") == "x", "symmetry axis missing: %r" % symmetry, failures)
        check(symmetry.get("seamVertices", 0) > 0, "symmetry welded no seam: %r" % symmetry, failures)
        check(symmetry.get("mirroredFaces", 0) > 0, "symmetry mirrored no faces: %r" % symmetry, failures)
        mirror = count_obj(os.path.join(workspace, "sym.obj"))
        check(mirror["v"] == symmetry.get("verticesAfter"),
              "symmetry vertex count %d vs reported %r" % (mirror["v"], symmetry.get("verticesAfter")),
              failures)
        check(symmetry.get("plane") == 0.0, "symmetry plane missing: %r" % symmetry, failures)

        # A plane off the origin: the report has to carry the coordinate it used.
        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "sym_off.obj"),
                            "--target-quads", "500", "--symmetry", "x", "--symmetry-plane", "0.25",
                            "--json", "--quiet"])
        off_events = parse_events(proc.stdout)
        off = (off_events[-1] if off_events else {}).get("symmetry", {})
        check(proc.returncode == 0 and abs(off.get("plane", 0.0) - 0.25) < 1e-9,
              "symmetry plane not honoured: %r" % off, failures)
        check(off.get("seamVertices", 0) > 0, "plane-shifted symmetry welded no seam: %r" % off, failures)

        # P0-2: the auto-select winner row must describe the *delivered* mesh.
        # The search measures every candidate with symmetry and UV export switched
        # off; the winner is then reconfigured and post-processed (mirroring adds
        # and drops faces).  Before the row was re-measured, candidates[winner]
        # and the topology block described two different meshes.
        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "auto_sym.obj"),
                            "--target-quads", "1000", "--auto-select", "--auto-candidates", "2",
                            "--symmetry", "x", "--json", "--quiet"])
        check(proc.returncode == 0, "auto-select+symmetry exit code %d" % proc.returncode, failures)
        auto_events = parse_events(proc.stdout)
        auto_result = auto_events[-1] if auto_events else {}
        auto_select = auto_result.get("auto_select") or {}
        winner = auto_select.get("winner", 0)
        rows = auto_select.get("candidates") or []
        check(bool(rows), "auto-select reported no candidates", failures)
        if rows and winner < len(rows):
            row = rows[winner]
            morph = auto_result.get("morph") or {}
            topology = (auto_result.get("topology") or {}).get("output") or {}
            check(auto_select.get("scoresRefreshed") is True,
                  "auto-select did not re-measure its winner", failures)
            check(row.get("quads") == morph.get("quads"),
                  "winner row quads %r != delivered morph.quads %r"
                  % (row.get("quads"), morph.get("quads")), failures)
            check(row.get("quads", 0) + row.get("nonQuads", 0) == topology.get("faces"),
                  "winner row faces %r+%r != topology.faces %r"
                  % (row.get("quads"), row.get("nonQuads"), topology.get("faces")), failures)

        # #255: every row carries the downstream surface metrics it was ranked on,
        # the declared feature policy, and the surfacePenalty formula itself.
        for index, row in enumerate(rows):
            check(row.get("featurePolicy") in ("organic", "hard-surface"),
                  "auto-select candidate %d has no featurePolicy: %r" % (index, row), failures)
            expected_surface = 500.0 * (row.get("selfIntersectingFaces") or 0) \
                + 1000.0 * (row.get("scaledJacobianNegativePct") or 0.0)
            check(isinstance(row.get("surfacePenalty"), (int, float))
                  and abs(row.get("surfacePenalty", 0.0) - expected_surface) < 0.05,
                  "auto-select candidate %d surfacePenalty %r != %r"
                  % (index, row.get("surfacePenalty"), expected_surface), failures)

        # Hard-surface keeps its same-policy base/crease-tight/smooth-rings rows
        # and adds an explicit cross-policy organic-fallback from candidate 4.
        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "auto_fallback.obj"),
                            "--target-quads", "800", "--preset", "hard-surface",
                            "--auto-select", "--auto-candidates", "4", "--json", "--quiet"])
        check(proc.returncode == 0, "hard-surface auto-select exit code %d" % proc.returncode, failures)
        fallback_result = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
        fallback_auto = fallback_result.get("auto_select") or {}
        fallback_rows = fallback_auto.get("candidates") or []
        by_label = {row.get("label"): row for row in fallback_rows}
        check(by_label.get("base", {}).get("featurePolicy") == "hard-surface",
              "hard-surface base lost its inherited policy: %r" % by_label.get("base"), failures)
        check(by_label.get("crease-tight", {}).get("featurePolicy") == "hard-surface",
              "hard-surface crease-tight lost its inherited policy: %r" % by_label.get("crease-tight"), failures)
        check(by_label.get("smooth-rings", {}).get("featurePolicy") == "hard-surface",
              "hard-surface smooth-rings lost its inherited policy: %r" % by_label.get("smooth-rings"), failures)
        check(by_label.get("organic-fallback", {}).get("featurePolicy") == "organic",
              "organic-fallback missing or mislabelled: %r" % by_label.get("organic-fallback"), failures)
        if fallback_rows:
            winner_index = fallback_auto.get("winner", 0)
            best_surface = min(row.get("surfacePenalty", 0.0) for row in fallback_rows)
            check(0 <= winner_index < len(fallback_rows)
                  and fallback_rows[winner_index].get("surfacePenalty", 0.0) <= best_surface + 0.05,
                  "auto-select winner %r does not minimize surfacePenalty %r"
                  % (winner_index, best_surface), failures)

        # P0-1: the budgetSolve block has to say what the promise was solved against
        # and what came out, without an environment variable turning the trace on.
        # It is not called "budget": the report already has a budget object with a
        # different schema (requested/actual/error/suggestion) that a consumer reads.
        budget = auto_result.get("budgetSolve") or {}
        check(budget.get("requested", 0) > 0,
              "budget block missing the requested count: %r" % budget, failures)
        check(budget.get("actual") == (auto_result.get("topology") or {}).get("output", {}).get("faces"),
              "budget.actual %r != delivered faces %r"
              % (budget.get("actual"), (auto_result.get("topology") or {}).get("output", {}).get("faces")),
              failures)
        check(budget.get("attempts"), "budget block lost the search samples", failures)
        check(budget.get("calibration") in ("default", "measured", "caller"),
              "budget calibration source missing: %r" % budget.get("calibration"), failures)

        # P1-5: effective_params has to describe the run instead of a subset of it.
        # tools/gen_cli_spec.py --check proves at source level that every flag marked
        # pushedToCore is classified; this proves the binary actually prints it.
        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "ep.obj"),
                            "--target-quads", "400", "--cover-attempts", "2",
                            "--curl-mode", "angle-v", "--feature-deg", "40",
                            "--uv-overlap-target", "2", "--intent", "rigged-deform",
                            "--json", "--quiet"])
        result = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
        params = result.get("effective_params", {})
        # D6: what argv does not show.  The environment the core read and the
        # applied post-process fingerprint are part of the report's claim that
        # the run can be reproduced.
        config = result.get("runConfig") or {}
        check(isinstance(config.get("env"), dict), "runConfig.env missing", failures)
        check("AR_LEGACY_EXTRACT" in (config.get("env") or {}),
              "runConfig.env does not name the geometry environment", failures)
        check(isinstance(config.get("postProcessFingerprint"), int),
              "runConfig.postProcessFingerprint is not an integer", failures)
        for key in ("coverAttempts", "curlMode", "featureDegrees", "uvOverlapTarget",
                    "uvSplitSelfOverlap", "measureDeviation", "materialBoundaries",
                    "intent", "densityMap", "skinMap"):
            check(key in params, "effective_params is missing %r" % key, failures)
        check(params.get("coverAttempts") == 2,
              "coverAttempts not echoed: %r" % params.get("coverAttempts"), failures)
        check(params.get("curlMode") == "angle-v",
              "curlMode not echoed as its flag spelling: %r" % params.get("curlMode"), failures)
        check(params.get("intent") == "rigged-deform",
              "intent not echoed: %r" % params.get("intent"), failures)

        # --check-only never solves a system. Its reported PCG threshold still
        # comes from a registry read, so the same result must include that read.
        env = os.environ.copy()
        env.pop("AR_SOLVER_PCG_ALWAYS", None)
        for configured, expected in (("4567890", 4567890), ("off", -1)):
            env["AR_SOLVER_PCG_THRESHOLD"] = configured
            proc = run(binary, ["--input", model, "--check-only", "--json"], env=env)
            check(proc.returncode == 0, "check-only exit code %d (PCG %s)" %
                  (proc.returncode, configured), failures)
            checked = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
            check_config = checked.get("runConfig") or {}
            check((check_config.get("solver") or {}).get("pcgThreshold") == expected,
                  "check-only did not report PCG threshold %d (%s)" % (expected, configured), failures)
            check((check_config.get("env") or {}).get("AR_SOLVER_PCG_THRESHOLD") == configured,
                  "check-only omitted PCG threshold %s from runConfig.env" % configured, failures)

        # A deliberately short PCG run may recover or fail, but it must never
        # turn total parameterization failure into a successfully written empty OBJ.
        panel = os.path.join(workspace, "bent_panel.obj")
        write_bent_panel(panel)
        short_pcg = dict(os.environ, AR_SOLVER_PCG_ALWAYS="1", AR_SOLVER_PCG_ITERATIONS="1",
                         AR_SOLVER_PCG_TOLERANCE="1e-10")
        panel_args = ["--input", panel, "--target-quads", "250", "--threads", "1", "--json"]
        checked = run(binary, panel_args + ["--check-only"], env=short_pcg)
        check(checked.returncode == 0 and any(event.get("type") == "result" for event in parse_events(checked.stdout)),
              "check-only incorrectly tried to solve the frame field", failures)
        for extra in ([], ["--auto-select", "--auto-candidates", "2"]):
            panel_out = os.path.join(workspace, "panel_auto.obj" if extra else "panel.obj")
            proc = run(binary, panel_args + ["--output", panel_out] + extra, env=short_pcg)
            events = parse_events(proc.stdout)
            if proc.returncode == 0:
                check(os.path.isfile(panel_out) and count_obj(panel_out)["f"] > 0,
                      "nonconverged solve returned success but wrote no faces (%r)" % extra, failures)
            else:
                check(proc.returncode == 2
                      and any(event.get("type") == "error"
                              and "parameterization failed for all" in event.get("message", "")
                              for event in events)
                      and not any(event.get("type") == "result" for event in events)
                      and not os.path.exists(panel_out),
                      "total solve failure did not report an error without output (%r): %r" % (extra, events), failures)

        # The recoveries the pipeline absorbs are counted and named.  A clean
        # run must report a block of zeros (so a consumer can tell "nothing happened"
        # from "nobody filled this in"), and each recovery must actually fire.
        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "diag.obj"),
                            "--target-quads", "400", "--json", "--quiet"])
        clean_result = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
        upsample_off = clean_result.get("upsample")
        check(isinstance(upsample_off, dict) and upsample_off.get("applied") is False
              and upsample_off.get("levels") == 0
              and upsample_off.get("trianglesBefore") == 0
              and upsample_off.get("trianglesAfter") == 0
              and upsample_off.get("creaseEdges") == 0,
              "default run should report zero upsample stats: %r" % upsample_off, failures)
        diag = clean_result.get("diagnostics")
        check(isinstance(diag, dict), "result has no diagnostics block: %r" % diag, failures)
        if isinstance(diag, dict):
            # The two uv-channel recoveries are the easiest to report by accident,
            # so a run that asked for UVs and got them must not claim otherwise (a
            # false positive here would train the reader to ignore the warning).
            check(diag.get("vertexUvsDropped") == 0 and diag.get("materialFacesDropped") == 0
                  and diag.get("uvPackSkipped") is False
                  and diag.get("uvVertexChannelIncomplete") is False
                  and diag.get("uvFaceChannelIncomplete") is False,
                  "a clean run reported a recovery: %r" % diag, failures)

        # --upsample-smooth on a coarse cube/octahedron must report non-zero upsample stats.
        coarse = os.path.join(workspace, "coarse_octa.obj")
        with open(coarse, "w", encoding="utf-8") as handle:
            handle.write("v 1 0 0\nv -1 0 0\nv 0 1 0\nv 0 -1 0\nv 0 0 1\nv 0 0 -1\n")
            handle.write("f 1 3 5\nf 3 2 5\nf 2 4 5\nf 4 1 5\nf 3 1 6\nf 2 3 6\nf 4 2 6\nf 1 4 6\n")
        proc = run(binary, ["--input", coarse, "--output", os.path.join(workspace, "upsample.obj"),
                            "--target-quads", "200", "--upsample-smooth", "--upsample-levels", "2",
                            "--json", "--quiet"])
        up_result = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
        up_stats = up_result.get("upsample")
        check(proc.returncode == 0 and isinstance(up_stats, dict)
              and up_stats.get("applied") is True
              and up_stats.get("mode") == "loop"
              and up_stats.get("levels", 0) > 0
              and up_stats.get("islandsSubdivided", 0) >= 1
              and up_stats.get("trianglesBefore", 0) == 8
              and up_stats.get("trianglesAfter", 0) > 8,
              "upsample run did not report expected stats: %r" % up_stats, failures)

        # --upsample-mode phong with explicit vn normals on a coarse octahedron:
        # Phong must preserve unit radius better than Loop and report mode == "phong".
        coarse_vn = os.path.join(workspace, "coarse_octa_vn.obj")
        with open(coarse_vn, "w", encoding="utf-8") as handle:
            for vx, vy, vz in ((1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)):
                handle.write("v %d %d %d\nvn %d %d %d\n" % (vx, vy, vz, vx, vy, vz))
            for a, b, c in ((1, 3, 5), (3, 2, 5), (2, 4, 5), (4, 1, 5),
                            (3, 1, 6), (2, 3, 6), (4, 2, 6), (1, 4, 6)):
                handle.write("f %d//%d %d//%d %d//%d\n" % (a, a, b, b, c, c))
        phong_obj = os.path.join(workspace, "upsample_phong.obj")
        proc = run(binary, ["--input", coarse_vn, "--output", phong_obj,
                            "--target-quads", "200", "--upsample-smooth",
                            "--upsample-mode", "phong", "--upsample-levels", "2",
                            "--json", "--quiet"])
        phong_result = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
        phong_stats = phong_result.get("upsample")
        check(proc.returncode == 0 and isinstance(phong_stats, dict)
              and phong_stats.get("applied") is True
              and phong_stats.get("mode") == "phong"
              and phong_stats.get("trianglesAfter", 0) > 8,
              "phong upsample run did not report expected stats: %r" % phong_stats, failures)

        def mean_radius(obj_path):
            radii = []
            with open(obj_path, encoding="utf-8") as f:
                for line in f:
                    if line.startswith("v "):
                        parts = [float(x) for x in line.split()[1:4]]
                        check(all(math.isfinite(x) for x in parts),
                              "non-finite vertex in %s: %r" % (obj_path, parts), failures)
                        radii.append(math.sqrt(sum(x * x for x in parts)))
            return sum(radii) / max(1, len(radii))

        loop_rad = mean_radius(os.path.join(workspace, "upsample.obj"))
        phong_rad = mean_radius(phong_obj)
        check(abs(1.0 - phong_rad) < abs(1.0 - loop_rad),
              "phong mean radius %.4f should be closer to 1.0 than loop %.4f" % (phong_rad, loop_rad),
              failures)

        # Dirty-topology negative fixture: duplicate-index face, zero-area face, and a
        # single-island bowtie vertex (vertex 1 touches two disconnected fans bridged at 2-3-4-5).
        dirty = os.path.join(workspace, "dirty_bowtie.obj")
        with open(dirty, "w", encoding="utf-8") as handle:
            handle.write("v 0 0 0\n")        # 1: bowtie vertex
            handle.write("v -1 -1 0\n")      # 2
            handle.write("v -0.2 -1 0.5\n")  # 3
            handle.write("v 0.2 -1 -0.5\n")  # 4
            handle.write("v 1 -1 0\n")       # 5
            handle.write("v 0.5 -0.5 0\n")   # 6: collinear midpoint between 1 and 5
            # Single edge-connected island with bowtie at vertex 1
            handle.write("f 1 2 3\n")
            handle.write("f 1 5 4\n")
            handle.write("f 2 4 3\n")
            handle.write("f 3 4 5\n")
            # Injected dirty faces: duplicate index + zero-area collinear face
            handle.write("f 1 1 2\n")
            handle.write("f 1 6 5\n")
        for umode in ("loop", "phong"):
            dirty_out = os.path.join(workspace, "dirty_%s.obj" % umode)
            proc = run(binary, ["--input", dirty, "--output", dirty_out,
                                "--target-quads", "120", "--upsample-smooth",
                                "--upsample-mode", umode, "--upsample-levels", "2",
                                "--json", "--quiet"])
            dirty_res = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
            d_stats = dirty_res.get("upsample") or {}
            check(proc.returncode == 0
                  and d_stats.get("applied") is True
                  and d_stats.get("filteredTriangles", 0) >= 2
                  and d_stats.get("bowtieVertices", 0) >= 1,
                  "dirty-topology %s upsample failed or missed stats: rc=%d stats=%r"
                  % (umode, proc.returncode, d_stats), failures)
            if os.path.isfile(dirty_out):
                _ = mean_radius(dirty_out)

        # Invalid --upsample-mode must be rejected with exit code 1.
        proc = run(binary, ["--input", coarse, "--output", os.path.join(workspace, "bad_mode.obj"),
                            "--upsample-smooth", "--upsample-mode", "bogus"])
        check(proc.returncode == 1, "invalid --upsample-mode should exit 1, got %d" % proc.returncode, failures)

        # --no-uv drops both channels on purpose.  That is a choice, not a
        # degradation, so the counters must stay clean there too.
        proc = run(binary, ["--input", model, "--output", os.path.join(workspace, "nouv.obj"),
                            "--target-quads", "400", "--json", "--quiet", "--no-uv"])
        nouv_result = parse_events(proc.stdout)[-1] if proc.stdout.strip() else {}
        nouv_diag = nouv_result.get("diagnostics") or {}
        check(nouv_diag.get("uvVertexChannelIncomplete") is False
              and nouv_diag.get("uvFaceChannelIncomplete") is False,
              "--no-uv was reported as a lost channel: %r" % nouv_diag, failures)

        # A face that names a vertex past the end of the file: the reader drops that
        # corner to keep going, and the report has to say so instead of quietly
        # remeshing less surface than the file describes.
        broken = os.path.join(workspace, "broken.obj")
        with open(model, encoding="utf-8") as source, open(broken, "w", encoding="utf-8") as sink:
            sink.write(source.read())
            sink.write("f 1 2 99999 3\n")
        proc = run(binary, ["--input", broken, "--output", os.path.join(workspace, "broken_out.obj"),
                            "--target-quads", "400", "--json", "--quiet"])
        codes = [event.get("code") for event in parse_events(proc.stdout)
                 if event.get("type") == "warning"]
        check("input_corners_dropped" in codes,
              "a face with a missing vertex index did not warn (codes: %r)" % codes, failures)

        # Two material groups, before and after the mirror.  The mirror is 1:1 per
        # source face, so the ids are carried through rather than dropped: both groups
        # must reach the file, and nothing may be reported as lost.  (Before the ids
        # were threaded through, this case exported no material groups at all.)
        textured = os.path.join(workspace, "textured.obj")
        with open(model, encoding="utf-8") as source:
            lines = source.readlines()
        face_lines = [index for index, line in enumerate(lines) if line.startswith("f ")]
        first_face = face_lines[0]
        half = face_lines[len(face_lines) // 2]
        with open(textured, "w", encoding="utf-8") as sink:
            for index, line in enumerate(lines):
                if index == first_face:
                    sink.write("usemtl skin\n")
                if index == half:
                    sink.write("usemtl sole\n")
                sink.write(line)

        for label, arguments in (("plain", ["--material-boundaries"]),
                                 ("mirror", ["--material-boundaries", "--symmetry", "x"])):
            out = os.path.join(workspace, "mat_%s.obj" % label)
            proc = run(binary, ["--input", textured, "--output", out, "--target-quads", "400",
                                "--json", "--quiet"] + arguments)
            events = parse_events(proc.stdout)
            result = events[-1] if events else {}
            diag = result.get("diagnostics") or {}
            codes = [event.get("code") for event in events if event.get("type") == "warning"]
            check(diag.get("materialFacesDropped") == 0,
                  "%s: material ids were dropped: %r" % (label, diag), failures)
            check("material_boundaries_dropped" not in codes,
                  "%s: warned about dropped materials (codes: %r)" % (label, codes), failures)
            written = set()
            with open(out, encoding="utf-8") as handle:
                for line in handle:
                    if line.startswith("usemtl "):
                        written.add(line.split(None, 1)[1].strip())
            check(written == {"skin", "sole"},
                  "%s: the file carries %r, expected both groups" % (label, sorted(written)),
                  failures)

        # Thread determinism across closed sphere and open-boundary shell fixtures.
        for label, src in (("sphere", model), ("open_shell", shell)):
            out_t1 = os.path.join(workspace, "det_%s_t1.obj" % label)
            out_t4 = os.path.join(workspace, "det_%s_t4.obj" % label)
            p1 = run(binary, ["--input", src, "--output", out_t1,
                              "--target-quads", "500", "--threads", "1", "--quiet"])
            p4 = run(binary, ["--input", src, "--output", out_t4,
                              "--target-quads", "500", "--threads", "4", "--quiet"])
            check(p1.returncode == 0 and p4.returncode == 0,
                  "%s: thread determinism run failed (t1=%d, t4=%d)" % (label, p1.returncode, p4.returncode),
                  failures)
            if p1.returncode == 0 and p4.returncode == 0:
                with open(out_t1, "rb") as f1, open(out_t4, "rb") as f4:
                    check(f1.read() == f4.read(),
                          "%s: --threads 1 and --threads 4 produced different output bytes" % label,
                          failures)

    if failures:
        print("smoke: FAIL")
        for failure in failures:
            print("  - " + failure)
        return 1
    print("smoke: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
