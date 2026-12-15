#!/usr/bin/env python3
"""Deterministic synthetic quad-mesh fixtures for tools/quad_regularity.py.

Three families exercise the four metrics independently:

  helical_cylinder(k)
      S1 / helix_face_pct + strip_len_p95_norm (issue #241 / #256).
      A closed quad mesh with two components:
        * "regular_reference": a fixed 6-quad cube-topology closed cell
          (3 closed strips of length 4; not helical);
        * "helical_band": a closed quad cylinder band of W=7 rows around its
          tube and L = 4*W + k columns along its long (helical) direction.
          The seam receives k extra cells of helical misalignment: k=0 is the
          aligned band (L=4W, its long strips are exactly at the regular
          threshold and are not helical); k=1,2,4 lengthen every long strip
          by k cells.  Because the regular reference cell keeps the global
          face count from being dominated by the band, the fraction of faces
          on helical strips rises strictly with k instead of saturating at
          0/100%.
      k is also used in the test as the number of misaligned seam cells
      (0, 1, 2, 4).

  oblique_shear(t)
      S2 / flow_turn_p95_deg.  A planar 12x12 quad sheet whose alternate rows
      are shifted in x by t edge lengths.  At every interior valence-4 vertex
      the two continuation edges kink by 2*atan(t); t=0 is the regular grid.

  dense_band(ratio)
      S3 / size_grad_p95.  A planar 12x12 quad sheet whose column 5 is
      compressed to width 1/ratio (all other columns keep width 1).  The two
      internal grid lines on either side of the band see an area ratio of
      ratio and therefore g = ratio - 1; ratio=1 is the uniform grid.

Usage:
  python3 tools/fixtures/make_quad_regularity_fixtures.py [--outdir DIR]

Without --outdir the OBJ files are written next to this script in
tools/fixtures/quad_regularity/.
"""

from __future__ import annotations

import argparse
import math
import os


def _torus_grid(n_long, n_tube, center=(0.0, 0.0, 0.0), major=3.5, minor=0.9):
    """Closed quad torus: n_long columns (long direction), n_tube rows."""
    cx, cy, cz = center
    positions = []
    for i in range(n_tube):
        phi = 2.0 * math.pi * i / n_tube
        for j in range(n_long):
            theta = 2.0 * math.pi * j / n_long
            ring = major + minor * math.cos(phi)
            positions.append(
                (
                    cx + ring * math.cos(theta),
                    cy + ring * math.sin(theta),
                    cz + minor * math.sin(phi),
                )
            )

    def vid(i, j):
        return (i % n_tube) * n_long + (j % n_long)

    faces = []
    for i in range(n_tube):
        for j in range(n_long):
            faces.append((vid(i, j), vid(i, j + 1), vid(i + 1, j + 1), vid(i + 1, j)))
    return positions, faces


def _cube_reference(center=(-5.0, 0.0, 0.0), size=1.0):
    cx, cy, cz = center
    h = 0.5 * size
    positions = [
        (cx - h, cy - h, cz - h),
        (cx + h, cy - h, cz - h),
        (cx + h, cy + h, cz - h),
        (cx - h, cy + h, cz - h),
        (cx - h, cy - h, cz + h),
        (cx + h, cy - h, cz + h),
        (cx + h, cy + h, cz + h),
        (cx - h, cy + h, cz + h),
    ]
    faces = [
        (0, 3, 2, 1),  # bottom (outward -z)
        (4, 5, 6, 7),  # top (outward +z)
        (0, 1, 5, 4),  # front (-y)
        (2, 3, 7, 6),  # back (+y)
        (1, 2, 6, 5),  # right (+x)
        (3, 0, 4, 7),  # left (-x)
    ]
    return positions, faces


HELIX_TUBE_ROWS = 7


def helical_cylinder_mesh(misalign_cells):
    """S1 fixture -> (positions, faces, labels, face_offsets).

    faces are returned as one list; labels/face_offsets map the two
    components so the OBJ writer can emit one object per component.
    """
    if misalign_cells < 0:
        raise ValueError("misalign_cells must be >= 0")
    ref_v, ref_f = _cube_reference()
    long_cells = 4 * HELIX_TUBE_ROWS + misalign_cells
    band_v, band_f = _torus_grid(long_cells, HELIX_TUBE_ROWS, center=(5.0, 0.0, 0.0))
    offset = len(ref_v)
    faces = list(ref_f) + [tuple(i + offset for i in q) for q in band_f]
    return ref_v + band_v, faces, ("regular_reference", "helical_band"), (0, len(ref_f))


SHEET_COLS = 12
SHEET_ROWS = 12


def oblique_shear_mesh(t):
    """S2 fixture: planar quad sheet, alternating rows shifted by t edges."""
    if t < 0:
        raise ValueError("t must be >= 0")
    positions = []
    for j in range(SHEET_ROWS + 1):
        shift = t if (j % 2 == 1) else 0.0
        for i in range(SHEET_COLS + 1):
            positions.append((float(i) + shift, float(j), 0.0))

    def vid(i, j):
        return j * (SHEET_COLS + 1) + i

    faces = []
    for j in range(SHEET_ROWS):
        for i in range(SHEET_COLS):
            faces.append((vid(i, j), vid(i + 1, j), vid(i + 1, j + 1), vid(i, j + 1)))
    return positions, faces


DENSE_BAND_COLUMN = 5


def dense_band_mesh(ratio):
    """S3 fixture: planar quad sheet with one column compressed by ratio."""
    if ratio < 1.0:
        raise ValueError("ratio must be >= 1")
    xs = [0.0]
    for i in range(SHEET_COLS):
        width = 1.0 / ratio if i == DENSE_BAND_COLUMN else 1.0
        xs.append(xs[-1] + width)
    positions = []
    for j in range(SHEET_ROWS + 1):
        for i in range(SHEET_COLS + 1):
            positions.append((xs[i], float(j), 0.0))

    def vid(i, j):
        return j * (SHEET_COLS + 1) + i

    faces = []
    for j in range(SHEET_ROWS):
        for i in range(SHEET_COLS):
            faces.append((vid(i, j), vid(i + 1, j), vid(i + 1, j + 1), vid(i, j + 1)))
    return positions, faces


def write_obj(path, components):
    """Write components [(name, positions, faces)], faces 0-based."""
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    lines = ["# generated by tools/fixtures/make_quad_regularity_fixtures.py"]
    vertex_offset = 0
    for name, positions, faces in components:
        lines.append("o %s" % name)
        for p in positions:
            lines.append("v %.17g %.17g %.17g" % (p[0], p[1], p[2]))
        for face in faces:
            lines.append("f " + " ".join(str(i + 1 + vertex_offset) for i in face))
        vertex_offset += len(positions)
    text = "\n".join(lines) + "\n"
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    return path


def write_all(outdir):
    written = []
    for k in (0, 1, 2, 4):
        ref_v, ref_f = _cube_reference()
        long_cells = 4 * HELIX_TUBE_ROWS + k
        band_v, band_f = _torus_grid(long_cells, HELIX_TUBE_ROWS, center=(5.0, 0.0, 0.0))
        comps = [("regular_reference", ref_v, ref_f), ("helical_band", band_v, band_f)]
        path = os.path.join(outdir, "helical_cylinder_k%d.obj" % k)
        written.append(write_obj(path, comps))
    for tag, t in (("0", 0.0), ("0p1", 0.1), ("0p25", 0.25), ("0p5", 0.5)):
        v, f = oblique_shear_mesh(t)
        path = os.path.join(outdir, "oblique_shear_t%s.obj" % tag)
        written.append(write_obj(path, [("oblique_shear", v, f)]))
    for tag, ratio in (("1", 1.0), ("1p5", 1.5), ("2p5", 2.5), ("4", 4.0)):
        v, f = dense_band_mesh(ratio)
        path = os.path.join(outdir, "dense_band_r%s.obj" % tag)
        written.append(write_obj(path, [("dense_band", v, f)]))
    return written


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    default_out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "quad_regularity")
    parser.add_argument("--outdir", default=default_out, help="output directory (default: %(default)s)")
    args = parser.parse_args(argv)
    paths = write_all(args.outdir)
    for path in paths:
        print(path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
