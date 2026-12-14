/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTO_REMESHER_DIAGNOSTICHEATMAP_H
#define AUTO_REMESHER_DIAGNOSTICHEATMAP_H

#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace AutoRemesher {

// Where a per-vertex quality number comes from.  The numbers themselves are
// already measured by the modules that own them (Deviation, QualityStats,
// UvStats); this header only turns one of them into something a viewer can show,
// so a caller cannot invent a third definition of "deviation" here.
//
// The three layers answer three questions a reviewer asks about one asset, which
// is why one heatmap is not enough:
//   Deviation  - "where did the quads leave the original surface?"  Needs the
//                input mesh, measured against it, so it covers the whole output.
//   UvStretch  - "where would a texture smear?"  Needs the written UV layout,
//                measured per face and expanded to vertices, so it is defined
//                even when the input mesh is gone.
//   Valence    - "where does the edge flow break?"  Purely topological and
//                discrete: it is never interpolated, because 3 and 5 are not
//                "half a pole apart".
enum class DiagnosticLayer {
    Deviation,
    UvStretch,
    Valence,
};

// The colour ramp a heatmap is drawn with.  Both tables are 33 stops sampled from
// the published 256-entry maps (viridis: Smith & van der Walt 2015, the table
// matplotlib ships; turbo: Google's 2019 improved rainbow), and every sample in
// between is a linear interpolation of the two neighbouring stops.
//
// Why a table and not a formula: turbo has a published polynomial that is exact
// to its curve, viridis has none at all, and the point of quoting a named ramp is
// that a consumer's own renderer draws the same colour.  A 33-stop table is one
// eighth of the source data and lands within 1/255 of it after rounding, which is
// below what an 8-bit COLOR_0 can carry anyway.
enum class DiagnosticPalette {
    Viridis,
    Turbo,
};

// One heatmap: the values, the window they are mapped through, and the ramp.
//
// Normalisation is the part that decides whether two runs are comparable, so it
// is stated here rather than left to the renderer:
//   - The window is [p05, p95] of the measured values, not [min, max].  A single
//     collapsed face at 40x the median sets a max, and mapping through it paints
//     95% of the mesh one colour; clipping at p95 keeps the gradient where the
//     mesh actually is.  Values beyond the window clamp to the end stops, so the
//     worst spot is still the end colour - it is just not the whole story.
//   - p05/p95 are order statistics at floor(fraction*(n-1)), the convention
//     DeviationStats uses - not QualityRange's floor(fraction*n) - so a percentile
//     quoted here and one quoted from the deviation block are the same number on
//     the same mesh.
//   - A degenerate window (p95 <= p05, a perfectly uniform mesh) widens to one
//     unit of the layer's own scale instead of dividing by zero; uniform records
//     that, so a consumer does not read "everything at t=0.5" as a bug.
//   - Valence is the exception to [p05, p95], and deliberately: mapping that layer
//     through its own percentiles would put the whole healthy grid at t=0 and only
//     the poles in colour.  Its window is pinned to [min(4, p05), max(4, p95)] so
//     the quad value sits mid-ramp and a 3 and a 5 are both visible; the quoted
//     p05/p50/p95/max stay the measured distribution either way.
struct DiagnosticHeatmap {
    DiagnosticLayer layer = DiagnosticLayer::Deviation;
    DiagnosticPalette palette = DiagnosticPalette::Viridis;
    // One value per vertex of the mesh the caller measured, in that mesh's own
    // vertex order.  A layer with nothing to say leaves this empty rather than
    // filling it with zeros: empty means "not measured", and a zero-filled array
    // would paint the mesh as perfect.
    std::vector<double> values;
    // The window values are mapped through, in the layer's own units.
    double low = 0.0;
    double high = 1.0;
    // The percentiles the window came from, kept so a report can print them next
    // to the colour bar: p50 is where the middle of the mesh sits, and low/high
    // are what the bar's ends are labelled with.
    double p05 = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double max = 0.0;
    // True when p95 <= p05, i.e. the window had to be widened artificially.
    bool uniform = false;
    // How many entries are a measurement and how many are NaN.  A layer that
    // covers part of the mesh reports both: `skipped` is the count the heatmap
    // does NOT colour, which is what a reader needs before believing "every
    // vertex is at t=0.2".
    size_t measured = 0;
    size_t skipped = 0;

    bool empty() const { return values.empty(); }
    // The normalized position of a value in [0, 1], clamped at both ends.  A NaN
    // (an entry the layer could not measure) returns 0, and diagnosticRamp() draws
    // it as the neutral grey below rather than as the ramp's first stop: painting
    // an unmeasured vertex deep blue would read as "measured, and perfect".
    // Public because the sidecar writer and any consumer drawing its own bar have
    // to agree on the mapping, and a second copy elsewhere would drift.
    double normalize(double value) const;
};

// Maps values through the palette and returns 0..1 RGB triples, one per entry.
// Rows line up with heatmap.values, so index i is the colour of vertex i.
std::vector<std::array<double, 3>> diagnosticRamp(const DiagnosticHeatmap& heatmap);

// The palette evaluated at t in [0, 1]: a call outside that range clamps, so a
// caller drawing a legend cannot index past the table.
std::array<double, 3> diagnosticPaletteColor(DiagnosticPalette palette, double t);

// The layer as it is spelled on the command line and in the report ("deviation",
// "uv-stretch", "valence").  One spelling for both, so a report reader can pass
// the value it just read back to --export-diagnostic.
const char* diagnosticLayerName(DiagnosticLayer layer);
bool parseDiagnosticLayer(const std::string& name, DiagnosticLayer* layer);
const char* diagnosticPaletteName(DiagnosticPalette palette);
bool parseDiagnosticPalette(const std::string& name, DiagnosticPalette* palette);

// Builds a heatmap over meshVertices.  vertices/faces describe the mesh the
// values are indexed by; the layer decides what is measured:
//   Deviation  needs referenceVertices/referenceFaces (the input surface); an
//              empty reference leaves the heatmap empty.
//   UvStretch  needs faceUvs; measured per face and expanded to its corners (a
//              vertex takes the worst face that touches it, because the bake
//              problem is where the smear is, and averaging would hide it).
//   Valence    uses vertices/faces only; interior vertices (no boundary edge) are
//              the ones measured, matching QualityStats::poleCount.
// palette only decides the colours diagnosticRamp() returns; the values and the
// window are palette independent.
DiagnosticHeatmap buildDiagnosticHeatmap(DiagnosticLayer layer,
    DiagnosticPalette palette,
    const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces);

}

#endif
