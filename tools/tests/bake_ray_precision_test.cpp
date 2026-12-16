#include <AutoRemesher/TextureBaker>

#include <array>
#include <cstdio>
#include <vector>

using namespace AutoRemesher;

namespace {

GeometricBakeResult bake(const Vector3& offset)
{
    // Oppositely wound lower wall catches thickness rays.  The upper lid
    // occludes part of the front wall's outward hemisphere.
    std::vector<Vector3> high {
        { 0, 0, 0 },
        { 1, 0, 0 },
        { 0, 1, 0 },
        { 0, 0, -0.25 },
        { 1, 0, -0.25 },
        { 0, 1, -0.25 },
        { 0, 0, 0.25 },
        { 2, 0, 0.25 },
        { 0, 2, 0.25 },
    };
    for (auto& vertex : high)
        vertex += offset;
    const std::vector<Vector3> low(high.begin(), high.begin() + 3);
    const std::vector<std::vector<size_t>> lowFaces { { 0, 1, 2 } };
    const std::vector<std::vector<size_t>> highFaces { { 0, 1, 2 }, { 3, 5, 4 }, { 6, 7, 8 } };
    const std::vector<std::vector<Vector2>> uv { { { 0, 0 }, { 1, 0 }, { 0, 1 } } };
    const TextureBakeInput input {
        .lowVertices = &low,
        .lowFaces = &lowFaces,
        .lowFaceUvs = &uv,
        .highVertices = &high,
        .highTriangles = &highFaces,
    };
    return TextureBaker::bakeGeometricMaps(input, { .resolution = 1, .dilationPixels = 0 },
        { .geometricAo = true, .bentNormal = true, .thickness = true });
}

}

int main()
{
    const auto reference = bake(Vector3());
    if (!reference.thickness.valid() || reference.thickness.pixels[0] >= 255
        || !reference.geometricAo.valid() || reference.geometricAo.pixels[0] >= 255
        || reference.stats.projected != 1) {
        std::fprintf(stderr, "fixture did not exercise both ray paths\n");
        return 1;
    }
    const std::array<Vector3, 3> offsets {
        Vector3(0, 0, 1e7),
        Vector3(0, 0, 1e8),
        Vector3(-1e8, 1e8, -1e8),
    };
    bool ok = true;
    for (const auto& offset : offsets) {
        const auto displaced = bake(offset);
        if (displaced.thickness.pixels != reference.thickness.pixels
            || displaced.geometricAo.pixels != reference.geometricAo.pixels
            || displaced.bentNormal.pixels != reference.bentNormal.pixels
            || displaced.thicknessMaxDistance != reference.thicknessMaxDistance
            || displaced.stats.projected != reference.stats.projected) {
            std::fprintf(stderr, "ray bakes changed after translation by (%g, %g, %g)\n",
                offset.x(), offset.y(), offset.z());
            ok = false;
        }
    }
    return ok ? 0 : 1;
}
