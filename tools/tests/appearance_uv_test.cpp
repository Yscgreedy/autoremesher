// Regression for the merge and finalize entry points sharing a packed UV layout.
#include <core/pipeline/appearance_uv.h>

#include <cstddef>
#include <cstdio>
#include <vector>

using AutoRemesher::UvPackResult;
using AutoRemesher::Vector2;
using AutoRemesher::Vector3;
using AutoRemesher::detail::AppearanceUv;
using AutoRemesher::detail::AppearanceUvLayout;
using AutoRemesher::detail::AppearanceUvSettings;

namespace {
int failures = 0;

void check(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

struct Fixture {
    std::vector<Vector3> vertices = { { 0, 0, 0 }, { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 },
        { 2, 0, 0 }, { 3, 0, 0 }, { 3, 1, 0 }, { 2, 1, 0 } };
    std::vector<std::vector<size_t>> faces = { { 0, 1, 2, 3 }, { 4, 5, 6, 7 } };
    std::vector<std::vector<Vector2>> faceUvs = {
        { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } },
        { { 1.2, 0 }, { 2.2, 0 }, { 2.2, 1 }, { 1.2, 1 } }
    };
    std::vector<Vector2> vertexUvs;
    std::vector<int> charts = { 0, 1 };
    std::vector<int> materials;
    UvPackResult pack;
    bool valid = false;
    unsigned long long fingerprint = 0;
    AppearanceUvSettings settings;

    AppearanceUv pipeline()
    {
        return AppearanceUv(settings, AppearanceUvLayout { &faces, &faceUvs, &vertexUvs, &charts, &materials, &pack, &valid, &fingerprint });
    }
};

void testRepeatAndInvalidate()
{
    Fixture f;
    f.settings.uvPackMargin = 0.05;
    f.pipeline().finish(f.vertices, false, true);
    check(f.valid && f.pack.packedCharts == 2, "two charts packed");
    const auto first = f.fingerprint;
    const double u = f.faceUvs[0][1].x();
    f.pipeline().finish(f.vertices, false, true);
    check(f.fingerprint == first && f.faceUvs[0][1].x() == u, "repeat merge preserves packed UVs");
    f.pipeline().finish(f.vertices, true, false);
    check(f.fingerprint == first, "finalize reuses merge layout");

    f.settings.uvPackMargin = 0.1;
    f.pipeline().finish(f.vertices, false, true);
    check(f.fingerprint != first && f.faceUvs[0][1].x() != u, "another margin repacks");
    const auto second = f.fingerprint;
    f.faceUvs[0][1].setX(0.25);
    f.pipeline().finish(f.vertices, false, true);
    check(f.fingerprint != second, "changed UVs invalidate the cached layout");
}

void testSkippedPackAndMissingUvs()
{
    Fixture f;
    f.settings.uvPacking = false;
    f.pipeline().finish(f.vertices, false, false);
    check(f.faceUvs[1][1].x() > 1.0, "no normalization requested");
    f.pipeline().finish(f.vertices, false, true);
    check(f.faceUvs[1][1].x() == 1.0, "skipped pack does not suppress normalization");

    f.faceUvs.clear();
    f.settings.uvPacking = true;
    f.pipeline().finish(f.vertices, false, true);
    check(f.faceUvs.empty(), "merge does not unwrap missing UVs");
    f.pipeline().finish(f.vertices, true, false);
    check(f.faceUvs.size() == f.faces.size() && f.pack.packedCharts > 0, "finalize unwraps missing UVs");
}
} // namespace

int main()
{
    testRepeatAndInvalidate();
    testSkippedPackAndMissingUvs();
    return failures ? 1 : 0;
}
