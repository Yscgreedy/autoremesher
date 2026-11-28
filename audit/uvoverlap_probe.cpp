// P1-2 ground truth: do the two overlap measurements agree?
//
// uvcharts_pack.cpp measures a layout with detail::measureLayoutOverlap (an
// ownership grid: a cell claimed twice is an overlap).  collectUvStats measures
// the exported file with detail::rasterizeUvTriangle (a coverage grid: a cell
// painted twice is an overlap).  The headers claim they are the same number, and
// until this probe existed the only thing holding the claim up was a comment.
//
// The repository has no asset whose layout overlaps -- every sphere/grid/sliver
// run reports overlapCells = 0 -- so the comparison is done here, on layouts whose
// overlap is known by construction.
//
//   g++ -std=c++14 -I src -I include audit/uvoverlap_probe.cpp -o build/uvoverlap_probe.exe
//   build/uvoverlap_probe.exe
#include <core/param/uvcharts_internal.h>

#include <cmath>
#include <cstdio>
#include <vector>

using AutoRemesher::Vector2;
using AutoRemesher::detail::UvCoverGridSize;
using AutoRemesher::detail::UvCoverMinDet;

namespace {

struct Layout {
    const char* name;
    std::vector<std::vector<size_t>> faces;
    std::vector<std::vector<Vector2>> faceUvs;
};

// What collectUvStats does for the overlap number: same guards, same fan
// triangulation, coverage grid, no island attribution.
void measureAsStats(const Layout& layout, size_t* coveredCells, size_t* overlappedCells)
{
    std::vector<unsigned char> cells(UvCoverGridSize * UvCoverGridSize, 0);
    *coveredCells = 0;
    *overlappedCells = 0;
    for (size_t faceIndex = 0; faceIndex < layout.faces.size(); ++faceIndex) {
        const auto& face = layout.faces[faceIndex];
        const size_t cornerCount = face.size();
        if (faceIndex >= layout.faceUvs.size() || layout.faceUvs[faceIndex].size() != cornerCount)
            continue;
        const auto& uvs = layout.faceUvs[faceIndex];
        for (size_t k = 1; k + 1 < cornerCount; ++k) {
            const Vector2& a = uvs[0];
            const Vector2& b = uvs[k];
            const Vector2& c = uvs[k + 1];
            if (!AutoRemesher::detail::isFinite(a) || !AutoRemesher::detail::isFinite(b)
                || !AutoRemesher::detail::isFinite(c))
                continue;
            const double det = (b.y() - c.y()) * (a.x() - c.x()) + (c.x() - b.x()) * (a.y() - c.y());
            if (!(std::fabs(det) > UvCoverMinDet))
                continue;
            AutoRemesher::detail::rasterizeUvTriangle(cells, *coveredCells, *overlappedCells,
                a, b, c, det);
        }
    }
}

std::vector<Vector2> quad(double minU, double minV, double maxU, double maxV)
{
    return { Vector2(minU, minV), Vector2(maxU, minV), Vector2(maxU, maxV), Vector2(minU, maxV) };
}

std::vector<Vector2> triangle(double ax, double ay, double bx, double by, double cx, double cy)
{
    return { Vector2(ax, ay), Vector2(bx, by), Vector2(cx, cy) };
}

} // namespace

int main()
{
    std::vector<Layout> layouts;

    // Identical squares: every covered cell is claimed twice, so the answers are
    // 100% and 0% - a mistake in either direction shows up immediately.
    layouts.push_back({ "one square",
        { { 0, 1, 2, 3 } },
        { quad(0.1, 0.1, 0.4, 0.4) } });
    layouts.push_back({ "two identical squares",
        { { 0, 1, 2, 3 }, { 4, 5, 6, 7 } },
        { quad(0.1, 0.1, 0.4, 0.4), quad(0.1, 0.1, 0.4, 0.4) } });
    layouts.push_back({ "two disjoint squares",
        { { 0, 1, 2, 3 }, { 4, 5, 6, 7 } },
        { quad(0.1, 0.1, 0.4, 0.4), quad(0.5, 0.5, 0.9, 0.9) } });
    layouts.push_back({ "half overlap",
        { { 0, 1, 2, 3 }, { 4, 5, 6, 7 } },
        { quad(0.1, 0.1, 0.5, 0.5), quad(0.3, 0.1, 0.7, 0.5) } });
    layouts.push_back({ "one inside another",
        { { 0, 1, 2, 3 }, { 4, 5, 6, 7 } },
        { quad(0.05, 0.05, 0.95, 0.95), quad(0.4, 0.4, 0.6, 0.6) } });
    layouts.push_back({ "two triangles sharing an edge",
        { { 0, 1, 2 }, { 3, 4, 5 } },
        { triangle(0.1, 0.1, 0.5, 0.1, 0.5, 0.5), triangle(0.5, 0.5, 0.1, 0.5, 0.1, 0.1) } });
    layouts.push_back({ "non-finite uv",
        { { 0, 1, 2, 3 } },
        { { Vector2(std::nan(""), 0.1), Vector2(0.4, 0.1), Vector2(0.4, 0.4), Vector2(0.1, 0.4) } } });
    layouts.push_back({ "degenerate face (repeated corner)",
        { { 0, 0, 0, 0 } },
        { quad(0.1, 0.1, 0.4, 0.4) } });
    layouts.push_back({ "uvs missing for a face",
        { { 0, 1, 2, 3 }, { 4, 5, 6, 7 } },
        { quad(0.1, 0.1, 0.4, 0.4) } });

    int mismatches = 0;
    std::printf("%-32s %-22s %-22s %s\n", "layout", "measureLayoutOverlap", "collectUvStats walk", "verdict");
    for (const Layout& layout : layouts) {
        const AutoRemesher::detail::LayoutOverlap pack = AutoRemesher::detail::measureLayoutOverlap(
            layout.faces, layout.faceUvs, nullptr);
        size_t covered = 0;
        size_t overlapped = 0;
        measureAsStats(layout, &covered, &overlapped);
        const bool same = pack.coveredCells == covered && pack.overlappedCells == overlapped;
        if (!same)
            ++mismatches;
        std::printf("%-32s covered=%-6zu over=%-6zu covered=%-6zu over=%-6zu %s\n",
            layout.name, pack.coveredCells, pack.overlappedCells, covered, overlapped,
            same ? "same" : "DIFFERENT");
    }

    std::printf("%s (%d mismatch(es))\n", mismatches == 0 ? "AGREE" : "DISAGREE", mismatches);
    return mismatches == 0 ? 0 : 1;
}
