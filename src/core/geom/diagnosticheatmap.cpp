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

// The heatmap is a projection, not a measurement: every number it carries comes
// from Deviation (per-vertex surface distance), UvStats' stretch definition, or
// QualityStats' valence convention.  Keeping the projection in geom/ rather than
// in the CLI means the Go GUI and a future exporter read the same normalisation
// window and the same ramp, and a CLI-only copy would only be one of the two.

#include <AutoRemesher/Deviation>
#include <AutoRemesher/DiagnosticHeatmap>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace AutoRemesher {

namespace {

    // 33 stops, each the published map sampled at i/32.  Kept as a plain table so
    // a reviewer can diff a stop against the reference image instead of evaluating
    // a formula; sampleTable() is the only code between the table and a rendered
    // colour.
    constexpr double kViridis[33][3] = {
        { 0.267004, 0.004874, 0.329415 },
        { 0.277018, 0.050344, 0.375715 },
        { 0.282327, 0.094955, 0.417331 },
        { 0.282884, 0.135920, 0.453427 },
        { 0.278826, 0.175490, 0.483397 },
        { 0.270595, 0.214069, 0.507052 },
        { 0.258965, 0.251537, 0.524736 },
        { 0.244972, 0.287675, 0.537260 },
        { 0.229739, 0.322361, 0.545706 },
        { 0.214298, 0.355619, 0.551184 },
        { 0.199430, 0.387607, 0.554642 },
        { 0.185556, 0.418570, 0.556753 },
        { 0.172719, 0.448791, 0.557885 },
        { 0.160665, 0.478540, 0.558115 },
        { 0.149039, 0.508051, 0.557250 },
        { 0.137770, 0.537492, 0.554906 },
        { 0.127568, 0.566949, 0.550556 },
        { 0.121148, 0.592739, 0.544641 },
        { 0.120081, 0.622161, 0.534946 },
        { 0.130067, 0.651384, 0.521608 },
        { 0.153894, 0.680203, 0.504172 },
        { 0.191090, 0.708366, 0.482284 },
        { 0.239374, 0.735588, 0.455688 },
        { 0.296479, 0.761561, 0.424223 },
        { 0.360741, 0.785964, 0.387814 },
        { 0.430983, 0.808473, 0.346476 },
        { 0.506271, 0.828786, 0.300362 },
        { 0.585678, 0.846661, 0.249897 },
        { 0.668054, 0.861999, 0.196293 },
        { 0.751884, 0.874951, 0.143228 },
        { 0.835270, 0.886029, 0.102646 },
        { 0.916242, 0.896091, 0.100717 },
        { 0.993248, 0.906157, 0.143936 }
    };

    constexpr double kTurbo[33][3] = {
        { 0.135700, 0.091400, 0.106700 },
        { 0.241900, 0.164000, 0.444700 },
        { 0.287400, 0.243400, 0.684200 },
        { 0.291100, 0.327300, 0.842100 },
        { 0.269100, 0.413400, 0.933800 },
        { 0.234500, 0.499500, 0.972600 },
        { 0.197800, 0.583600, 0.970400 },
        { 0.167300, 0.663700, 0.937500 },
        { 0.148700, 0.738200, 0.882700 },
        { 0.146000, 0.805500, 0.813600 },
        { 0.161400, 0.864300, 0.736300 },
        { 0.195500, 0.913200, 0.656000 },
        { 0.247500, 0.951300, 0.576500 },
        { 0.315500, 0.977800, 0.501100 },
        { 0.396500, 0.992100, 0.431800 },
        { 0.486800, 0.993900, 0.369900 },
        { 0.582500, 0.983000, 0.316200 },
        { 0.678800, 0.959500, 0.270900 },
        { 0.771200, 0.923900, 0.233400 },
        { 0.855300, 0.876700, 0.203000 },
        { 0.926600, 0.818900, 0.178700 },
        { 0.981600, 0.751700, 0.159200 },
        { 1.000000, 0.676500, 0.143000 },
        { 1.000000, 0.595200, 0.128800 },
        { 1.000000, 0.509900, 0.115300 },
        { 0.992000, 0.423000, 0.101200 },
        { 0.941100, 0.337300, 0.085800 },
        { 0.873700, 0.256000, 0.068600 },
        { 0.795300, 0.182400, 0.049500 },
        { 0.713800, 0.120400, 0.029000 },
        { 0.639300, 0.074300, 0.008500 },
        { 0.584500, 0.048700, 0.000000 },
        { 0.564900, 0.048400, 0.000000 }
    };

    std::array<double, 3> sampleTable(const double table[33][3], double t)
    {
        if (!(t > 0.0))
            t = 0.0;
        if (t > 1.0)
            t = 1.0;
        const double scaled = t * 32.0;
        size_t lower = static_cast<size_t>(scaled);
        if (lower > 32)
            lower = 32;
        const size_t upper = lower < 32 ? lower + 1 : 32;
        const double fraction = scaled - static_cast<double>(lower);
        std::array<double, 3> out { 0.0, 0.0, 0.0 };
        for (size_t channel = 0; channel < 3; ++channel) {
            out[channel] = table[lower][channel]
                + fraction * (table[upper][channel] - table[lower][channel]);
        }
        return out;
    }

    // Order statistic at a fraction over a sorted array: index floor(f * (n-1)),
    // no interpolation.  Deliberately the convention DeviationStats uses (and not
    // QualityRange's floor(f * n)), so a percentile quoted here and one quoted
    // from the deviation block are the same number on the same mesh.
    double orderStatistic(const std::vector<double>& sorted, double fraction)
    {
        if (sorted.empty())
            return 0.0;
        const double position = fraction * static_cast<double>(sorted.size() - 1);
        if (!(position > 0.0))
            return sorted.front();
        size_t index = static_cast<size_t>(position);
        if (index >= sorted.size())
            index = sorted.size() - 1;
        return sorted[index];
    }

    // Fills low/high/p05/p50/p95/max from the finite entries and records how many
    // entries were measured.  Returns the sorted sample set.
    std::vector<double> summariseWindow(DiagnosticHeatmap* heatmap)
    {
        std::vector<double> finite;
        finite.reserve(heatmap->values.size());
        for (const double value : heatmap->values) {
            if (std::isfinite(value))
                finite.push_back(value);
        }
        heatmap->measured = finite.size();
        heatmap->skipped = heatmap->values.size() - finite.size();
        std::sort(finite.begin(), finite.end());
        if (finite.empty())
            return finite;
        heatmap->p05 = orderStatistic(finite, 0.05);
        heatmap->p50 = orderStatistic(finite, 0.50);
        heatmap->p95 = orderStatistic(finite, 0.95);
        heatmap->max = finite.back();
        heatmap->low = heatmap->p05;
        heatmap->high = heatmap->p95;
        heatmap->uniform = !(heatmap->high > heatmap->low);
        if (heatmap->uniform) {
            // A perfectly uniform mesh (every vertex at distance 0, every quad at
            // exactly the median stretch) has no window to map through.  Widen it
            // by one unit of the layer's own scale around the shared value instead
            // of dividing by zero, and record why: the whole mesh then sits at
            // t = 0.5, which `uniform` tells a reader not to read as a measurement.
            const double unit = std::max(1.0, std::fabs(heatmap->low) * 0.01);
            heatmap->low = heatmap->low - 0.5 * unit;
            heatmap->high = heatmap->high + 0.5 * unit;
        }
        return finite;
    }

    // Per-face UV stretch, the definition UvStats quotes as medianStretch: per
    // fan triangle (longest UV edge / longest 3D edge), worst triangle of the face.
    // -1 marks a face that cannot be measured (no UVs, mismatched corner count, a
    // degenerate 3D triangle, a non-finite UV).
    void measureFaceStretch(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<Vector2>>& faceUvs,
        std::vector<double>* perFace)
    {
        perFace->assign(faces.size(), -1.0);
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            if (face.size() < 3 || faceIndex >= faceUvs.size()
                || faceUvs[faceIndex].size() != face.size())
                continue;
            const std::vector<Vector2>& uvs = faceUvs[faceIndex];
            double worst = -1.0;
            for (size_t k = 1; k + 1 < face.size(); ++k) {
                const size_t i0 = face[0];
                const size_t i1 = face[k];
                const size_t i2 = face[k + 1];
                if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size())
                    continue;
                const Vector2& a = uvs[0];
                const Vector2& b = uvs[k];
                const Vector2& c = uvs[k + 1];
                if (!std::isfinite(a.x()) || !std::isfinite(a.y())
                    || !std::isfinite(b.x()) || !std::isfinite(b.y())
                    || !std::isfinite(c.x()) || !std::isfinite(c.y()))
                    continue;
                const double uvLongest = std::max((a - b).length(),
                    std::max((b - c).length(), (c - a).length()));
                const double worldLongest = std::max((vertices[i1] - vertices[i0]).length(),
                    std::max((vertices[i2] - vertices[i1]).length(),
                        (vertices[i0] - vertices[i2]).length()));
                // A 3D-degenerate triangle has no ratio to report; leaving it in
                // would put an infinity into a maximum that is then sorted.
                if (!(worldLongest > 0.0) || !std::isfinite(uvLongest))
                    continue;
                worst = std::max(worst, uvLongest / worldLongest);
            }
            (*perFace)[faceIndex] = worst;
        }
    }

    // Valence and boundary membership over the unique undirected edge set.  The
    // same population collectQuality counts: a quad that lists one edge twice
    // gives its endpoints one valence, not two.
    void collectValence(const std::vector<std::vector<size_t>>& faces, size_t vertexCount,
        std::vector<size_t>* valence, std::vector<bool>* onBoundary)
    {
        valence->assign(vertexCount, 0);
        onBoundary->assign(vertexCount, false);
        std::vector<std::pair<size_t, size_t>> edges;
        edges.reserve(faces.size() * 4);
        for (const std::vector<size_t>& face : faces) {
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t from = face[i];
                const size_t to = face[(i + 1) % face.size()];
                if (from == to || from >= vertexCount || to >= vertexCount)
                    continue;
                edges.emplace_back(from < to ? from : to, from < to ? to : from);
            }
        }
        std::sort(edges.begin(), edges.end());
        size_t cursor = 0;
        while (cursor < edges.size()) {
            size_t next = cursor;
            while (next < edges.size() && edges[next] == edges[cursor])
                ++next;
            const size_t count = next - cursor;
            const size_t from = edges[cursor].first;
            const size_t to = edges[cursor].second;
            ++(*valence)[from];
            ++(*valence)[to];
            if (1 == count) {
                (*onBoundary)[from] = true;
                (*onBoundary)[to] = true;
            }
            cursor = next;
        }
    }

} // namespace

double DiagnosticHeatmap::normalize(double value) const
{
    if (!std::isfinite(value) || !(high > low))
        return 0.5;
    const double t = (value - low) / (high - low);
    if (!(t > 0.0))
        return 0.0;
    if (t > 1.0)
        return 1.0;
    return t;
}

std::array<double, 3> diagnosticPaletteColor(DiagnosticPalette palette, double t)
{
    if (DiagnosticPalette::Turbo == palette)
        return sampleTable(kTurbo, t);
    return sampleTable(kViridis, t);
}

std::vector<std::array<double, 3>> diagnosticRamp(const DiagnosticHeatmap& heatmap)
{
    std::vector<std::array<double, 3>> colors;
    colors.reserve(heatmap.values.size());
    for (const double value : heatmap.values) {
        if (!std::isfinite(value)) {
            // Neutral grey, not the ramp's first stop: an unmeasured vertex is a
            // gap in the data, and deep blue would read as "measured and perfect".
            colors.push_back({ 0.42, 0.44, 0.47 });
            continue;
        }
        colors.push_back(diagnosticPaletteColor(heatmap.palette, heatmap.normalize(value)));
    }
    return colors;
}

const char* diagnosticLayerName(DiagnosticLayer layer)
{
    switch (layer) {
    case DiagnosticLayer::Deviation:
        return "deviation";
    case DiagnosticLayer::UvStretch:
        return "uv-stretch";
    case DiagnosticLayer::Valence:
        return "valence";
    }
    return "deviation";
}

bool parseDiagnosticLayer(const std::string& name, DiagnosticLayer* layer)
{
    if (nullptr == layer)
        return false;
    if (name == "deviation") {
        *layer = DiagnosticLayer::Deviation;
        return true;
    }
    if (name == "uv-stretch" || name == "uv_stretch" || name == "uv") {
        *layer = DiagnosticLayer::UvStretch;
        return true;
    }
    if (name == "valence") {
        *layer = DiagnosticLayer::Valence;
        return true;
    }
    return false;
}

const char* diagnosticPaletteName(DiagnosticPalette palette)
{
    return DiagnosticPalette::Turbo == palette ? "turbo" : "viridis";
}

bool parseDiagnosticPalette(const std::string& name, DiagnosticPalette* palette)
{
    if (nullptr == palette)
        return false;
    if (name == "viridis") {
        *palette = DiagnosticPalette::Viridis;
        return true;
    }
    if (name == "turbo") {
        *palette = DiagnosticPalette::Turbo;
        return true;
    }
    return false;
}

DiagnosticHeatmap buildDiagnosticHeatmap(DiagnosticLayer layer,
    DiagnosticPalette palette,
    const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces)
{
    DiagnosticHeatmap heatmap;
    heatmap.layer = layer;
    heatmap.palette = palette;
    if (vertices.empty() || faces.empty())
        return heatmap;

    if (DiagnosticLayer::Deviation == layer) {
        // An empty reference is "the caller has no input surface to measure
        // against", not "deviation is zero": the heatmap stays empty, and the CLI
        // says why instead of writing a mesh painted perfect.
        if (referenceVertices.empty() || referenceFaces.empty())
            return heatmap;
        // measureDeviationPerPoint, not a local nearest-triangle scan: Deviation
        // owns the only exact BVH in the tree, and a second implementation here
        // would measure a slightly different number than the report quotes.
        heatmap.values = measureDeviationPerPoint(vertices, referenceVertices, referenceFaces);
        // The deviation pass reports "no reference surface found" as a negative
        // sentinel; the heatmap's own convention for unmeasurable is NaN, and a
        // finite -1.0 would enter the percentile window and drag `low` below zero.
        for (double& value : heatmap.values) {
            if (value < 0.0)
                value = std::numeric_limits<double>::quiet_NaN();
        }
    } else if (DiagnosticLayer::UvStretch == layer) {
        std::vector<double> perFace;
        measureFaceStretch(vertices, faces, faceUvs, &perFace);
        // Divided by the median of the measurable faces, exactly as UvStats defines
        // maxStretch: the raw ratio (UV length / 3D length) carries the layout's
        // global scale, so 0.17 means nothing on its own and two meshes cannot be
        // compared through it.  Dividing by the median cancels that scale, so 1.0
        // reads "as dense as this model's typical face" and 4.0 "squeezed four
        // times harder", whatever the UV layout was normalised to.
        std::vector<double> ratioSample;
        ratioSample.reserve(perFace.size());
        for (const double ratio : perFace) {
            if (ratio > 0.0 && std::isfinite(ratio))
                ratioSample.push_back(ratio);
        }
        double median = 0.0;
        if (!ratioSample.empty()) {
            std::sort(ratioSample.begin(), ratioSample.end());
            const size_t middle = ratioSample.size() / 2;
            median = (ratioSample.size() % 2) != 0
                ? ratioSample[middle]
                : 0.5 * (ratioSample[middle - 1] + ratioSample[middle]);
        }
        if (!(median > 0.0)) {
            // No measurable face at all: leave the values empty rather than filling
            // them with ratios that were never divided by anything.
            return heatmap;
        }
        for (double& ratio : perFace) {
            if (ratio > 0.0 && std::isfinite(ratio))
                ratio /= median;
            else
                ratio = -1.0;
        }
        // Expanded to the vertices, taking the worst face that touches a vertex:
        // the bake problem is where the smear is, and averaging a stretched corner
        // against three clean ones would hide exactly the spot a reviewer is
        // looking for.  Numeric value, per the definition above.
        heatmap.values.assign(vertices.size(), std::numeric_limits<double>::quiet_NaN());
        for (size_t faceIndex = 0; faceIndex < faces.size() && faceIndex < perFace.size(); ++faceIndex) {
            const double stretch = perFace[faceIndex];
            if (!(stretch > 0.0))
                continue;
            for (const size_t vertex : faces[faceIndex]) {
                if (vertex >= heatmap.values.size())
                    continue;
                double& slot = heatmap.values[vertex];
                if (!std::isfinite(slot) || stretch > slot)
                    slot = stretch;
            }
        }
    } else {
        std::vector<size_t> valence;
        std::vector<bool> onBoundary;
        collectValence(faces, vertices.size(), &valence, &onBoundary);
        heatmap.values.assign(vertices.size(), std::numeric_limits<double>::quiet_NaN());
        for (size_t vertex = 0; vertex < valence.size(); ++vertex) {
            // The interior convention QualityStats::poleCount uses: a boundary
            // vertex is low valence by construction (2-3), and an isolated one has
            // no valence at all, so neither is a pole and neither is coloured.
            if (0 == valence[vertex] || onBoundary[vertex])
                continue;
            heatmap.values[vertex] = static_cast<double>(valence[vertex]);
        }
    }

    summariseWindow(&heatmap);
    if (DiagnosticLayer::Valence == layer && heatmap.measured > 0) {
        // A valence heatmap mapped through its own [p05, p95] would paint the whole
        // healthy grid at t = 0 whenever 95% of the vertices are valence 4 (which
        // is the normal case) and put every pole at the top: the picture would say
        // "everything is fine except three dots" and lose the 3/5 asymmetry that
        // says which way the flow leans.  The window is therefore fixed at [3, 5],
        // the narrowest range that shows a triangle fan, the grid, and a pole, with
        // anything beyond 5 clamped to the top stop - the exact count for those is
        // in the hotspot list, which is where a valence of 14 belongs anyway.  A
        // fixed window is also what makes two models comparable through the same
        // colour, which a percentile window cannot promise.
        heatmap.low = 3.0;
        heatmap.high = 5.0;
        heatmap.uniform = false;
    }
    return heatmap;
}

} // namespace AutoRemesher
