#!/usr/bin/env python3
"""Exercise a source-backed thin aperture through the actual CLI and rim gate."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import boundary_conservation  # noqa: E402


def write_two_apertures(path: Path, scaled: bool = False) -> None:
    """Triangulate a level grid with two one-cell openings and a one-cell bridge."""
    if scaled:
        rows = [f"v {5 + x / 8} {-4 + y / 8} 1\n" for y in range(6) for x in range(8)]
    else:
        rows = [f"v {x} {y} 0\n" for y in range(6) for x in range(8)]
    for y in range(5):
        for x in range(7):
            if (x, y) in ((1, 2), (3, 2)):
                continue
            a = 8 * y + x + 1
            rows.extend((f"f {a} {a + 1} {a + 9}\n", f"f {a} {a + 9} {a + 8}\n"))
    path.write_text("".join(rows), encoding="utf-8", newline="\n")


def ascii_diagnostic(message: str) -> str:
    """Keep both local and nested messages printable on legacy Windows consoles."""
    return message.replace("\N{RIGHTWARDS ARROW}", "->").encode("ascii", "backslashreplace").decode("ascii")


def run_case(cli: Path, source: Path, target: int, explicit_keep: bool) -> list[str]:
    """Return output quality and budget failures for one requested remesh."""
    mode = "keep" if explicit_keep else "default"
    label = f"{source.stem}/{target}/{mode}"
    output = source.with_name(f"two-apertures-{target}-{mode}.obj")
    command = [str(cli), "--input", str(source), "--output", str(output), "--target-quads", str(target),
               "--preset", "organic", "--threads", "1", "--deviation", "--json"]
    if explicit_keep:
        command.append("--keep-open-boundaries")
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("AR_", "AUTO_REMESH_"))}
    proc = subprocess.run(command, env=env, capture_output=True, text=True, timeout=60)
    if proc.returncode != 0:
        return [f"CLI failed ({proc.returncode}): {proc.stderr.strip()}"]

    result = next((row for row in map(json.loads, proc.stdout.splitlines()) if row.get("type") == "result"), None)
    if result is None:
        return ["missing result event"]
    report = boundary_conservation.run_case(mode, str(source), str(output), "exact", "none", 2.0,
                                            source_fidelity=True)["source_fidelity"]
    failures = []
    if report["status"] != "pass" or (report["input_rims"], report["output_rims"]) != (3, 3):
        failures.append(f"rim status {report['status']}: {report['input_rims']}->{report['output_rims']}; "
                        f"{', '.join(report['reasons'])}")
    if result["budget"]["requested"] != target or (target == 16 and not 0 < result["quads"] <= target):
        failures.append(f"changed request or exceeded tiny budget: {result['budget']}")
    for field in ("selfIntersectingFaces", "scaledJacobianNegativeCount", "quadBowtieCount"):
        if result["morph"].get(field) != 0:
            failures.append(f"{field}: {result['morph'].get(field)}")
    if result["quality"].get("degenerate_faces") != 0 or result["morph"].get("scaledJacobianMin", 0.0) <= 0.0:
        failures.append("nonpositive or degenerate output")
    print(ascii_diagnostic(f"{label}: {result['quads']} quads, "
                           f"{report['input_rims']}->{report['output_rims']} rims, {report['status']}"))
    return failures


def main() -> int:
    """Run the two budgets and both preservation modes."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    args = parser.parse_args()
    failed = False
    with tempfile.TemporaryDirectory(prefix="ar_open_rim_") as tmp:
        for scaled, targets in ((False, (16, 24)), (True, (16,))):
            label = "scaled-apertures" if scaled else "two-apertures"
            source = Path(tmp, f"{label}.obj")
            write_two_apertures(source, scaled)
            for target in targets:
                for keep in (False, True):
                    for failure in run_case(args.exe.resolve(), source, target, keep):
                        message = f"{label}/{target}/{'keep' if keep else 'default'}: {failure}"
                        print(ascii_diagnostic(message), file=sys.stderr)
                        failed = True
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
