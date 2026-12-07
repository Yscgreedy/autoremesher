import json, struct, sys

COMPONENT = {5120: ("b", 1), 5121: ("B", 1), 5122: ("h", 2), 5123: ("H", 2), 5125: ("I", 4), 5126: ("f", 4)}
COUNT = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT2": 4, "MAT3": 9, "MAT4": 16}


def read_glb(path):
    data = open(path, "rb").read()
    off, doc, binary = 12, None, b""
    while off + 8 <= len(data):
        size, kind = struct.unpack_from("<I4s", data, off)
        payload = data[off + 8:off + 8 + size]
        if kind == b"JSON":
            doc = json.loads(payload.decode("utf-8").rstrip(" \x00"))
        elif kind == b"BIN\x00":
            binary = payload
        off += 8 + size
    return doc, binary


def values(doc, binary, index):
    acc = doc["accessors"][index]
    view = doc["bufferViews"][acc["bufferView"]]
    fmt, size = COMPONENT[acc["componentType"]]
    n = COUNT[acc["type"]]
    stride = view.get("byteStride") or size * n
    start = view.get("byteOffset", 0) + acc.get("byteOffset", 0)
    out = []
    for i in range(acc["count"]):
        out.append(struct.unpack_from("<" + fmt * n, binary, start + i * stride))
    return out, acc


def main(path, expect_second_set="yes"):
    doc, binary = read_glb(path)
    failures = []
    joint_count = len(doc["skins"][0]["joints"]) if doc.get("skins") else 0
    for mesh_index, mesh in enumerate(doc.get("meshes", [])):
        for primitive_index, primitive in enumerate(mesh.get("primitives", [])):
            attrs = primitive.get("attributes") or {}
            label = "mesh %d primitive %d" % (mesh_index, primitive_index)
            if "WEIGHTS_0" in attrs:
                w0, acc0 = values(doc, binary, attrs["WEIGHTS_0"])
                j0, j0acc = values(doc, binary, attrs["JOINTS_0"])
                w1 = values(doc, binary, attrs["WEIGHTS_1"])[0] if "WEIGHTS_1" in attrs else []
                j1 = values(doc, binary, attrs["JOINTS_1"])[0] if "JOINTS_1" in attrs else []
                if "WEIGHTS_1" in attrs and "JOINTS_1" not in attrs:
                    failures.append(label + ": WEIGHTS_1 without JOINTS_1")
                if "JOINTS_1" in attrs:
                    j1acc = doc["accessors"][attrs["JOINTS_1"]]
                    if j1acc["componentType"] != j0acc["componentType"]:
                        failures.append(label + ": JOINTS_1 componentType differs from JOINTS_0")
                worst = 0.0
                used_max = 0
                for i, w in enumerate(w0):
                    total = sum(w) + (sum(w1[i]) if w1 else 0.0)
                    worst = max(worst, abs(total - 1.0))
                    used = sum(1 for x in list(w) + (list(w1[i]) if w1 else []) if x > 0.0)
                    used_max = max(used_max, used)
                    for joint in list(j0[i]) + (list(j1[i]) if j1 else []):
                        if joint >= joint_count:
                            failures.append(label + ": joint index out of range")
                print(" %s: weights sum err %.3g, max influences %d, joints1 %s"
                      % (label, worst, used_max, "yes" if j1 else "no"))
                if worst > 1e-6:
                    failures.append("%s: weights sum error %g > 1e-6" % (label, worst))
                # The two modes are both legal files; which one this run asked for
                # is the thing under test, so the expectation is explicit.
                if expect_second_set == "yes" and not j1:
                    failures.append(label + ": expected JOINTS_1/WEIGHTS_1, none written")
                if expect_second_set == "no" and j1:
                    failures.append(label + ": wrote JOINTS_1/WEIGHTS_1 in the four-influence mode")
                if expect_second_set == "no" and used_max > 4:
                    failures.append(label + ": kept more than four influences without a second set")
            else:
                failures.append(label + ": no JOINTS_0/WEIGHTS_0")
            if "TEXCOORD_1" in attrs:
                uv1, acc = values(doc, binary, attrs["TEXCOORD_1"])
                lo = min(min(v) for v in uv1)
                hi = max(max(v) for v in uv1)
                print(" TEXCOORD_1: %d values in [%.3f, %.3f]" % (len(uv1), lo, hi))
            else:
                failures.append(label + ": no TEXCOORD_1")
            targets = primitive.get("targets") or []
            if not targets:
                failures.append(label + ": no morph targets")
            for target in targets:
                for name in ("POSITION", "NORMAL", "TANGENT"):
                    if name not in target:
                        failures.append(label + ": morph target lost " + name)
                if "TANGENT" in target:
                    acc = doc["accessors"][target["TANGENT"]]
                    if acc["type"] != "VEC3":
                        failures.append(label + ": morph TANGENT is %s, must be VEC3" % acc["type"])
            for name in ("_MASK", "_AO"):
                if name not in attrs:
                    failures.append(label + ": custom attribute %s missing" % name)
                else:
                    acc = doc["accessors"][attrs[name]]
                    print(" %s: %s %d values" % (name, acc["type"], acc["count"]))
    print("FAIL" if failures else "PASS")
    for failure in failures:
        print("  -", failure)
    return 1 if failures else 0


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description="Assert the #105 attributes in a remeshed GLB.")
    parser.add_argument("output")
    parser.add_argument("--expect-second-set", choices=("yes", "no"), default="yes",
                        help="whether this run asked for JOINTS_1/WEIGHTS_1")
    options = parser.parse_args()
    sys.exit(main(options.output, options.expect_second_set))
