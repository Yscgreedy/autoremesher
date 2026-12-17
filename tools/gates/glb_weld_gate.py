#!/usr/bin/env python3
"""Gate: an exporter-split glTF imports as the closed shell it describes.

A glTF writer splits a vertex whenever two corners disagree on a UV, a normal or
a material slot, so a watertight statue arrives as dozens of open islands and the
pipeline never reaches its closed-input path.  This gate builds exactly that
file - one closed sphere exploded into three unique corners per triangle - and
asserts the four statements the weld is supposed to make:

  1. without --weld-input-tolerance the import reports many shells and boundary
     edges (the defect the flag exists for is reproducible, not hypothetical);
  2. with it, the same file reports one shell, zero boundary edges and exactly
     the vertex count the source sphere had;
  3. the full run names what it did in result.preprocess.weld, and the numbers
     add up (input - merged == output);
  4. a two-node scene welds every target and the report sums the two, and a
     weld that drops every triangle also clears the face-indexed channels.

The fixture is generated here from tools/smoke_cli.py:write_sphere, so the gate
tracks no mesh asset and its verdict does not depend on a download.

Usage
    python tools/gates/glb_weld_gate.py [--exe PATH] [--keep DIR]

Exit codes: 0 all four statements hold, 1 one of them does not, 2 usage/IO.
"""

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
ROOT = os.path.dirname(TOOLS)
DEFAULT_BIN = os.path.join("build", "cli", "dist", "autoremesher.exe")

sys.path.insert(0, TOOLS)
from smoke_cli import write_sphere  # noqa: E402  (the same sphere the other gates use)


def parse_obj(path):
    """Vertices and triangles of an OBJ written by write_sphere."""
    vertices = []
    faces = []
    with open(path, encoding="utf-8") as handle:
        for line in handle:
            parts = line.split()
            if not parts:
                continue
            if parts[0] == "v":
                vertices.append(tuple(float(value) for value in parts[1:4]))
            elif parts[0] == "f":
                faces.append(tuple(int(value.split("/")[0]) - 1 for value in parts[1:4]))
    return vertices, faces


def write_split_glb(path, vertices, faces):
    """One GLB whose every triangle owns three vertices: the exporter split."""
    positions = []
    uvs = []
    indices = []
    for face in faces:
        for corner in face:
            indices.append(len(positions) // 3)
            positions.extend(vertices[corner])
            # A per-corner UV that differs at every corner, which is why the
            # exporter could not share the vertex in the first place.
            uvs.extend((corner * 0.01, corner * 0.02))
    position_bytes = b"".join(struct.pack("<fff", *positions[i:i + 3]) for i in range(0, len(positions), 3))
    uv_bytes = b"".join(struct.pack("<ff", *uvs[i:i + 2]) for i in range(0, len(uvs), 2))
    index_bytes = b"".join(struct.pack("<I", value) for value in indices)
    for chunk in (position_bytes, uv_bytes, index_bytes):
        assert len(chunk) % 4 == 0
    binary = position_bytes + uv_bytes + index_bytes
    document = {
        "asset": {"version": "2.0", "generator": "glb_weld_gate"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": [{
            "attributes": {"POSITION": 0, "TEXCOORD_0": 1},
            "indices": 2,
            "mode": 4,
        }]}],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": len(positions) // 3, "type": "VEC3",
             "min": [min(positions[i::3]) for i in range(3)],
             "max": [max(positions[i::3]) for i in range(3)]},
            {"bufferView": 1, "componentType": 5126, "count": len(uvs) // 2, "type": "VEC2"},
            {"bufferView": 2, "componentType": 5125, "count": len(indices), "type": "SCALAR"},
        ],
        "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": len(position_bytes), "target": 34962},
            {"buffer": 0, "byteOffset": len(position_bytes), "byteLength": len(uv_bytes), "target": 34962},
            {"buffer": 0, "byteOffset": len(position_bytes) + len(uv_bytes),
             "byteLength": len(index_bytes), "target": 34963},
        ],
        "buffers": [{"byteLength": len(binary)}],
    }
    json_bytes = json.dumps(document, separators=(",", ":")).encode("utf-8")
    json_bytes += b" " * ((4 - (len(json_bytes) % 4)) % 4)
    padded = binary + b"\x00" * ((4 - (len(binary) % 4)) % 4)
    total = 12 + 8 + len(json_bytes) + 8 + len(padded)
    with open(path, "wb") as handle:
        handle.write(struct.pack("<III", 0x46546C67, 2, total))
        handle.write(struct.pack("<II", len(json_bytes), 0x4E4F534A))
        handle.write(json_bytes)
        handle.write(struct.pack("<II", len(padded), 0x004E4942))
        handle.write(padded)


def finish_glb(path, document, binary):
    """Write the JSON chunk and the BIN chunk of a GLB."""
    json_bytes = json.dumps(document, separators=(",", ":")).encode("utf-8")
    json_bytes += b" " * ((4 - (len(json_bytes) % 4)) % 4)
    padded = binary + b"\x00" * ((4 - (len(binary) % 4)) % 4)
    total = 12 + 8 + len(json_bytes) + 8 + len(padded)
    with open(path, "wb") as handle:
        handle.write(struct.pack("<III", 0x46546C67, 2, total))
        handle.write(struct.pack("<II", len(json_bytes), 0x4E4F534A))
        handle.write(json_bytes)
        handle.write(struct.pack("<II", len(padded), 0x004E4942))
        handle.write(padded)


def write_multi_split_glb(path, parts):
    """A two-node scene, each node one exporter-split sphere translated in x."""
    document = {
        "asset": {"version": "2.0", "generator": "glb_weld_gate"},
        "scene": 0,
        "scenes": [{"nodes": [0, 1]}],
        "nodes": [{"mesh": 0}, {"mesh": 1}],
        "meshes": [],
        "accessors": [],
        "bufferViews": [],
        "buffers": [{"byteLength": 0}],
    }
    binary = b""
    for vertices, faces, offset_x in parts:
        positions = []
        uvs = []
        indices = []
        for face in faces:
            for corner in face:
                indices.append(len(positions) // 3)
                vertex = vertices[corner]
                positions.extend((vertex[0] + offset_x, vertex[1], vertex[2]))
                uvs.extend((corner * 0.01, corner * 0.02))
        position_bytes = b"".join(struct.pack("<fff", *positions[i:i + 3])
                                  for i in range(0, len(positions), 3))
        uv_bytes = b"".join(struct.pack("<ff", *uvs[i:i + 2]) for i in range(0, len(uvs), 2))
        index_bytes = b"".join(struct.pack("<I", value) for value in indices)
        offset = len(binary)
        view_base = len(document["bufferViews"])
        document["bufferViews"].extend([
            {"buffer": 0, "byteOffset": offset, "byteLength": len(position_bytes), "target": 34962},
            {"buffer": 0, "byteOffset": offset + len(position_bytes), "byteLength": len(uv_bytes),
             "target": 34962},
            {"buffer": 0, "byteOffset": offset + len(position_bytes) + len(uv_bytes),
             "byteLength": len(index_bytes), "target": 34963},
        ])
        binary += position_bytes + uv_bytes + index_bytes
        accessor_base = len(document["accessors"])
        document["accessors"].extend([
            {"bufferView": view_base, "componentType": 5126, "count": len(positions) // 3, "type": "VEC3",
             "min": [min(positions[i::3]) for i in range(3)],
             "max": [max(positions[i::3]) for i in range(3)]},
            {"bufferView": view_base + 1, "componentType": 5126, "count": len(uvs) // 2, "type": "VEC2"},
            {"bufferView": view_base + 2, "componentType": 5125, "count": len(indices), "type": "SCALAR"},
        ])
        document["meshes"].append({"primitives": [{
            "attributes": {"POSITION": accessor_base, "TEXCOORD_0": accessor_base + 1},
            "indices": accessor_base + 2,
            "mode": 4,
        }]})
    document["buffers"][0]["byteLength"] = len(binary)
    finish_glb(path, document, binary)


def write_collapsed_triangle_glb(path):
    """One triangle whose three corners sit within 1e-5: a weld collapses it."""
    positions = [0.0, 0.0, 0.0, 1e-6, 0.0, 0.0, 0.0, 9e-6, 0.0]
    uvs = [0.0, 0.0, 0.1, 0.1, 0.2, 0.2]
    indices = [0, 1, 2]
    position_bytes = b"".join(struct.pack("<fff", *positions[i:i + 3])
                              for i in range(0, len(positions), 3))
    uv_bytes = b"".join(struct.pack("<ff", *uvs[i:i + 2]) for i in range(0, len(uvs), 2))
    index_bytes = b"".join(struct.pack("<I", value) for value in indices)
    binary = position_bytes + uv_bytes + index_bytes
    document = {
        "asset": {"version": "2.0", "generator": "glb_weld_gate"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": [{
            "attributes": {"POSITION": 0, "TEXCOORD_0": 1},
            "indices": 2,
            "mode": 4,
            "material": 0,
        }]}],
        "materials": [{"name": "m0"}],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": len(positions) // 3, "type": "VEC3",
             "min": [min(positions[i::3]) for i in range(3)],
             "max": [max(positions[i::3]) for i in range(3)]},
            {"bufferView": 1, "componentType": 5126, "count": len(uvs) // 2, "type": "VEC2"},
            {"bufferView": 2, "componentType": 5125, "count": len(indices), "type": "SCALAR"},
        ],
        "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": len(position_bytes), "target": 34962},
            {"buffer": 0, "byteOffset": len(position_bytes), "byteLength": len(uv_bytes), "target": 34962},
            {"buffer": 0, "byteOffset": len(position_bytes) + len(uv_bytes),
             "byteLength": len(index_bytes), "target": 34963},
        ],
        "buffers": [{"byteLength": len(binary)}],
    }
    finish_glb(path, document, binary)


def run(binary, arguments):
    return subprocess.run([binary] + arguments, capture_output=True, text=True)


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


def write_seam_control_glb(
    path: str,
    parts: list[tuple[list[tuple[float, float, float]], list[tuple[int, int, int]], int, float]],
    *,
    separate_meshes: bool = False,
) -> None:
    """Use shared indices within each primitive; only the primitive joins are split."""
    meshes: list[dict] = []
    primitives: list[dict] = []
    binary = bytearray()
    views: list[dict] = []
    accessors: list[dict] = []

    def add_accessor(blob: bytes, count: int, shape: str, component: int) -> int:
        index = len(views)
        views.append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(blob)})
        accessors.append({"bufferView": index, "count": count, "type": shape, "componentType": component})
        binary.extend(blob)
        return index

    for vertices, faces, material, uv_offset in parts:
        positions = b"".join(struct.pack("<3f", *v) for v in vertices)
        uvs = b"".join(struct.pack("<2f", v[0] + uv_offset, v[1]) for v in vertices)
        indices = b"".join(struct.pack("<3I", *face) for face in faces)
        position_accessor = add_accessor(positions, len(vertices), "VEC3", 5126)
        accessors[position_accessor]["min"] = [min(axis) for axis in zip(*vertices)]
        accessors[position_accessor]["max"] = [max(axis) for axis in zip(*vertices)]
        primitive = {
            "attributes": {"POSITION": position_accessor, "TEXCOORD_0": add_accessor(uvs, len(vertices), "VEC2", 5126)},
            "indices": add_accessor(indices, len(faces) * 3, "SCALAR", 5125),
            "mode": 4, "material": material,
        }
        if separate_meshes:
            meshes.append({"primitives": [primitive]})
        else:
            primitives.append(primitive)
    if not separate_meshes:
        meshes.append({"primitives": primitives})

    document = {
        "asset": {"version": "2.0", "generator": "glb_weld_gate"},
        "scene": 0,
        "scenes": [{"nodes": list(range(len(meshes)))}],
        "nodes": [{"mesh": i} for i in range(len(meshes))],
        "meshes": meshes,
        "materials": [{"name": "outer"}, {"name": "inner"}],
        "accessors": accessors, "bufferViews": views, "buffers": [{"byteLength": len(binary)}],
    }
    finish_glb(path, document, bytes(binary))


def check_seam_diagnostic(binary: str, workspace: str) -> list[str]:
    """Check warning-only behavior with matched, open and ambiguous controls."""
    v = [(0., 0., 0.), (1., 0., 0.), (0., 1., 0.), (0., 0., 1.)]
    faces = [(0, 2, 1), (0, 1, 3), (0, 3, 2), (1, 2, 3)]
    top = (v, faces[1:], 0, 0.)
    cap = (v, faces[:1], 1, 0.)
    shifted = ([(x + 1e-7, y, z) for x, y, z in v], faces[:1], 1, 0.)
    card = [(0., 0., 0.), (1., 0., 1.), (1., 1., 2.), (0., 1., 1.)]
    opposite_card_sides = [(card, [(0, 1, 2), (0, 2, 3)], 0, 0.),
                           (card, [(0, 3, 1), (1, 3, 2)], 1, 0.)]
    thin = [(x, y, 1e-5 * z) for x, y, z in v]
    cases = [
        ("material-seam", [top, cap], False, True),
        ("uv-seam", [top, (v, faces[:1], 0, .25)], False, True),
        ("thin-closed-shell", [(thin, faces[:1], 1, 0.), (thin, faces[1:], 0, 0.)], False, True),
        ("coplanar-card-opposite-diagonals", opposite_card_sides, False, False),
        ("genuine-open", [top], False, False),
        ("genuine-open-with-splits", [(v, faces[1:3], 0, 0.), cap], False, False),
        ("separate-mesh-objects", [top, cap], True, False),
        ("near-but-not-coincident", [top, shifted], False, False),
        ("no-attribute-difference", [top, (v, faces[:1], 0, 0.)], False, False),
        ("overlapping-opposite-triangles", [cap, (v, [(0, 1, 2)], 0, 0.)], False, False),
        ("same-winding-join", [top, (v, [(0, 1, 2)], 1, 0.)], False, False),
    ]
    warning = "input_gltf_possible_attribute_seams"
    failures = []
    for name, parts, separate, expected in cases:
        path = os.path.join(workspace, name + ".glb")
        write_seam_control_glb(path, parts, separate_meshes=separate)
        args = ["--input", path, "--check-only", "--json", "--quiet"]
        check = run(binary, args)
        if check.returncode != 0:
            failures.append(f"{name}: check-only exited {check.returncode}: {check.stderr[:200]}")
            continue
        events = [json.loads(line) for line in check.stdout.splitlines() if line.strip()]
        raw = next((event["topology"] for event in events if event["type"] == "input"), {})
        messages = [event for event in events if event.get("code") == warning]
        if len(messages) != int(expected) or not raw.get("boundaryEdges"):
            failures.append(f"{name}: unexpected diagnostic count or missing raw boundary evidence")
        if expected and messages:
            if raw["boundaryEdges"] != 6 or messages[0].get("value") != 6:
                failures.append(f"{name}: expected unchanged six indexed boundary edges")
            if "--weld-input-tolerance" not in messages[0].get("suggestion", ""):
                failures.append(f"{name}: warning did not include an actionable comparison")
            weld = run(binary, args + ["--weld-input-tolerance", "0.000001"])
            welded = last_result(weld.stdout)
            if weld.returncode or warning in weld.stdout or welded.get("boundary_edges") != 0:
                failures.append(f"{name}: explicit weld changed or still warns, expected zero boundaries")
    return failures



def main():
    parser = argparse.ArgumentParser(description="glTF import weld gate (#190).")
    parser.add_argument("--exe", default=DEFAULT_BIN, help="autoremesher binary (default %s)" % DEFAULT_BIN)
    parser.add_argument("--keep", metavar="DIR", help="keep the artifacts here instead of a temp dir")
    options = parser.parse_args()

    binary = options.exe if os.path.isabs(options.exe) else os.path.join(ROOT, options.exe)
    if not os.path.isfile(binary):
        print("glb-weld: binary not found: %s" % options.exe, file=sys.stderr)
        return 2

    workspace = options.keep or tempfile.mkdtemp(prefix="glb_weld_")
    os.makedirs(workspace, exist_ok=True)
    failures = []
    try:
        failures.extend(check_seam_diagnostic(binary, workspace))
        source_obj = os.path.join(workspace, "sphere.obj")
        write_sphere(source_obj)
        source_vertices, source_faces = parse_obj(source_obj)
        split_glb = os.path.join(workspace, "sphere_split.glb")
        write_split_glb(split_glb, source_vertices, source_faces)

        def check_only(extra):
            proc = run(binary, ["--input", split_glb, "--check-only", "--json", "--quiet"] + extra)
            if proc.returncode != 0:
                failures.append("check-only exited %d: %s" % (proc.returncode, proc.stderr.strip()[:200]))
            return last_result(proc.stdout)

        split = check_only([])
        split_shells = split.get("shell_count", 0)
        split_boundary = split.get("boundary_edges", 0)
        print("glb-weld: as exported   %s shell(s), %s boundary edge(s), %s vertex/vertices"
              % (split_shells, split_boundary, split.get("vertices")))
        if split_shells <= 1 or split_boundary <= 0:
            failures.append("the split fixture is not split: %s shell(s), %s boundary edge(s) - the gate would be vacuous"
                            % (split_shells, split_boundary))

        welded = check_only(["--weld-input-tolerance", "1e-6"])
        welded_shells = welded.get("shell_count", 0)
        welded_boundary = welded.get("boundary_edges", 0)
        welded_vertices = welded.get("vertices", 0)
        print("glb-weld: welded        %s shell(s), %s boundary edge(s), %s vertex/vertices"
              % (welded_shells, welded_boundary, welded_vertices))
        if welded_shells != 1:
            failures.append("after the weld the sphere is %s shell(s), not 1" % welded_shells)
        if welded_boundary != 0:
            failures.append("after the weld %s boundary edge(s) remain, not 0" % welded_boundary)
        if welded_vertices != len(source_vertices):
            failures.append("the weld left %s vertices; the source sphere has %s - the tolerance merged distinct points"
                            % (welded_vertices, len(source_vertices)))

        full = run(binary, ["--input", split_glb, "--output", os.path.join(workspace, "out.obj"),
                            "--target-quads", "800", "--json", "--quiet",
                            "--weld-input-tolerance", "1e-6"])
        if full.returncode != 0:
            failures.append("full run exited %d: %s" % (full.returncode, full.stderr.strip()[:200]))
        result = last_result(full.stdout)
        weld = (result.get("preprocess") or {}).get("weld") or {}
        if not weld:
            failures.append("result.preprocess.weld is absent after a welded run")
        else:
            print("glb-weld: reported      %s -> %s vertices, %s merged, %s degenerate triangle(s) dropped"
                  % (weld.get("input_vertices"), weld.get("output_vertices"),
                     weld.get("merged_vertices"), weld.get("degenerate_triangles_dropped")))
            if weld.get("input_vertices", 0) - weld.get("merged_vertices", 0) != weld.get("output_vertices"):
                failures.append("the reported weld numbers do not add up")
            if weld.get("merged_vertices", 0) <= 0:
                failures.append("the weld reported nothing merged on a fully split input")

        # The weld is per target, so a two-node scene must weld both and
        # report the sum; the exported scene must then be closed geometry.
        two_glb = os.path.join(workspace, "two_spheres_split.glb")
        write_multi_split_glb(two_glb, [(source_vertices, source_faces, 0.0),
                                        (source_vertices, source_faces, 4.0)])
        two_out = os.path.join(workspace, "two_spheres_out.glb")
        multi = run(binary, ["--input", two_glb, "--output", two_out,
                             "--target-quads", "800", "--json", "--quiet",
                             "--weld-input-tolerance", "1e-6"])
        if multi.returncode != 0:
            failures.append("multi-mesh run exited %d: %s" % (multi.returncode, multi.stderr.strip()[:200]))
        multi_result = last_result(multi.stdout)
        if multi_result.get("multiMesh") is not True:
            failures.append("the two-node run is not reported as multiMesh")
        if multi_result.get("meshes") != 2:
            failures.append("the two-node run remeshed %s mesh(es), not 2" % multi_result.get("meshes"))
        multi_weld = (multi_result.get("preprocess") or {}).get("weld") or {}
        merged_per_sphere = 3 * len(source_faces) - len(source_vertices)
        if not multi_weld:
            failures.append("result.preprocess.weld is absent after a welded multi-mesh run")
        else:
            print("glb-weld: multi-mesh     %s -> %s vertices, %s merged (expected %s), %s degenerate triangle(s) dropped"
                  % (multi_weld.get("input_vertices"), multi_weld.get("output_vertices"),
                     multi_weld.get("merged_vertices"), 2 * merged_per_sphere,
                     multi_weld.get("degenerate_triangles_dropped")))
            if multi_weld.get("merged_vertices") != 2 * merged_per_sphere:
                failures.append("the multi-mesh weld merged %s vertices, not 2 * %s"
                                % (multi_weld.get("merged_vertices"), merged_per_sphere))
            if multi_weld.get("input_vertices", 0) - multi_weld.get("merged_vertices", 0) != multi_weld.get("output_vertices"):
                failures.append("the multi-mesh weld numbers do not add up")
        # The export splits vertices along per-corner UV chart seams; welding
        # them back is what states "one closed remeshed shell" about the file.
        exported = run(binary, ["--input", two_out, "--check-only", "--json", "--quiet",
                                "--weld-input-tolerance", "1e-6"])
        if exported.returncode != 0:
            failures.append("check-only on the exported multi-mesh GLB exited %d: %s"
                            % (exported.returncode, exported.stderr.strip()[:200]))
        exported_result = last_result(exported.stdout)
        print("glb-weld: exported      %s shell(s), %s boundary edge(s) on the selected mesh"
              % (exported_result.get("shell_count"), exported_result.get("boundary_edges")))
        if exported_result.get("shell_count") != 1:
            failures.append("the exported multi-mesh GLB selects %s shell(s), not 1"
                            % exported_result.get("shell_count"))
        if exported_result.get("boundary_edges") != 0:
            failures.append("the exported multi-mesh GLB has %s boundary edge(s), not 0"
                            % exported_result.get("boundary_edges"))

        # A weld that drops every triangle must clear the face-indexed
        # channels too; a stale material/UV list would outlive the face it named.
        collapsed_glb = os.path.join(workspace, "collapsed_triangle.glb")
        write_collapsed_triangle_glb(collapsed_glb)
        intact = run(binary, ["--input", collapsed_glb, "--check-only", "--json", "--quiet"])
        intact_result = last_result(intact.stdout)
        if intact.returncode != 0 or intact_result.get("triangles") != 1:
            failures.append("the collapsed-triangle fixture does not start with 1 triangle")
        collapsed = run(binary, ["--input", collapsed_glb, "--check-only", "--json", "--quiet",
                                 "--weld-input-tolerance", "0.4"])
        collapsed_result = last_result(collapsed.stdout)
        collapsed_faces = (collapsed_result.get("topology") or {}).get("input", {}).get("faces")
        print("glb-weld: collapsed     exit %d, %s triangle(s), topology input faces %s"
              % (collapsed.returncode, collapsed_result.get("triangles"), collapsed_faces))
        if collapsed.returncode != 0:
            failures.append("check-only on the fully collapsed weld exited %d: %s"
                            % (collapsed.returncode, collapsed.stderr.strip()[:200]))
        if collapsed_result.get("triangles") != 0:
            failures.append("the fully collapsed weld left %s triangle(s), not 0"
                            % collapsed_result.get("triangles"))
        if collapsed_faces != 0:
            failures.append("the fully collapsed weld reports %s input face(s), not 0" % collapsed_faces)
    finally:
        if options.keep is None:
            shutil.rmtree(workspace, ignore_errors=True)

    if failures:
        for failure in failures:
            print("glb-weld: FAIL: %s" % failure, file=sys.stderr)
        return 1
    print("glb-weld: PASS (split import repaired to one closed shell; the report names what it merged)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
