#include <AutoRemesher/TextureBaker>

#include <cstdio>
#include <vector>

using namespace AutoRemesher;

int main()
{
    const std::vector<Vector3> low { { -0.5, -0.5, 0 }, { 0.5, -0.5, 0 }, { -0.5, 0.5, 0 } };
    const std::vector<std::vector<size_t>> faces { { 0, 1, 2 } };
    const std::vector<std::vector<Vector2>> uv { { { 0, 0 }, { 1, 0 }, { 0, 1 } } };
    // 64 faces and the last vertex set the grid spacing just below 1.
    // Face 1 is in ring 1, but face 2 in ring 2 is closer to the origin.
    std::vector<Vector3> high {
        { 0, 0, 0 },
        { 0.1, 0, 0 },
        { 0, 0.1, 0 },
        { 1.8, 1.8, 0 },
        { 1.81, 1.8, 0 },
        { 1.8, 1.81, 0 },
        { 2.01, 0, 0 },
        { 2.02, 0, 0 },
        { 2.01, 0.01, 0 },
        { 2.8, 2.8, 0 },
    };
    std::vector<std::vector<size_t>> triangles(64, { 0, 2, 1 });
    triangles[1] = { 3, 4, 5 };
    triangles[2] = { 6, 7, 8 };
    std::vector<int> materials(64, 0);
    std::vector<int> ids(64, 0);
    ids[1] = 1;
    ids[2] = 2;
    const TextureBakeInput input {
        .lowVertices = &low,
        .lowFaces = &faces,
        .lowFaceUvs = &uv,
        .material = 0,
        .highVertices = &high,
        .highTriangles = &triangles,
        .highFaceMaterials = &materials,
        .highFaceIds = &ids,
    };
    const TextureBakeOptions options { .resolution = 1, .normalCosine = 0.1, .dilationPixels = 0 };
    bool ok = true;
    auto check = [&](const char* name, const std::vector<uint8_t>& expected, bool fallback) {
        BakeProjectionCache cache;
        TextureBaker::buildProjectionCache(input, options, &cache);
        for (bool cached : { false, true }) {
            TextureBakeStats stats;
            const auto image = TextureBaker::bakeChannel(BakeChannel::ColorId, input, options, &stats,
                cached ? &cache : nullptr);
            if (!cache.valid() || !image.valid() || image.pixels != expected
                || stats.projected != size_t(!fallback) || stats.fallback != size_t(fallback)) {
                std::fprintf(stderr, "%s (cached=%d): unexpected projection\n", name, cached);
                ok = false;
            }
        }
    };
    check("nearest normal match", { 157, 242, 36, 255 }, false);
    materials[2] = 1;
    check("material mismatch", { 36, 96, 242, 255 }, false);
    materials[1] = 1;
    check("nearest fallback", { 242, 36, 36, 255 }, true);
    materials[1] = materials[2] = 0;
    high[3] = { 2.1875, 0, 0 };
    high[4] = { 2.2, 0, 0 };
    high[5] = { 2.1875, 0.01, 0 };
    high[6] = { 1.3125, 1.75, 0 };
    high[7] = { 1.32, 1.75, 0 };
    high[8] = { 1.3125, 1.76, 0 };
    check("equal distance, lower index in later ring", { 36, 96, 242, 255 }, false);
    return ok ? 0 : 1;
}
