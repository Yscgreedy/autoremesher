#include <AutoRemesher/TangentSpace>
#include <AutoRemesher/TextureBaker>

#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace AutoRemesher;

namespace {

struct Fixture {
    std::vector<Vector3> low { { 0, 0, 0 }, { 1, 0, 0 }, { 0, 1, 0 } };
    std::vector<Vector3> high { { 0, 0, 0 }, { 1, 0, -0.5 }, { 0, 1, -1 } };
    std::vector<std::vector<size_t>> faces { { 0, 1, 2 } };
    std::vector<std::vector<Vector2>> positive { { { 0, 0 }, { 1, 0 }, { 0, 1 } } };
    std::vector<Vector3> lowNormals = std::vector<Vector3>(3, Vector3(0, 0, 1));
    TextureBakeOptions options { .resolution = 1, .dilationPixels = 0 };

    TextureBakeInput input(const std::vector<std::vector<Vector2>>& lowUvs) const
    {
        return { .lowVertices = &low, .lowFaces = &faces, .lowFaceUvs = &lowUvs, .highVertices = &high, .highTriangles = &faces, .highTriangleUvs = &positive, .lowVertexNormals = &lowNormals };
    }
};

Vector3 decodeNormal(const BakeImage& image)
{
    return Vector3(image.pixels[0] * (2.0 / 255.0) - 1.0,
        image.pixels[1] * (2.0 / 255.0) - 1.0,
        image.pixels[2] * (2.0 / 255.0) - 1.0);
}

Vector3 toWorld(const Vector3& tangentNormal, const UvTangent& tangent, const Vector3& normal)
{
    const Vector3 bitangent = Vector3::crossProduct(normal, tangent.direction) * tangent.handedness;
    return (tangent.direction * tangentNormal.x() + bitangent * tangentNormal.y() + normal * tangentNormal.z()).normalized();
}

bool matches(const BakeImage& image, const UvTangent& tangent, const Vector3& world, const char* caseName)
{
    if (image.valid() && image.covered(0) && image.pixels[3] == 255) {
        const Vector3 decoded = toWorld(decodeNormal(image), tangent, Vector3(0, 0, 1));
        if ((decoded - world).length() < 0.02)
            return true;
        std::fprintf(stderr, "%s: decoded (%.4f, %.4f, %.4f), expected (%.4f, %.4f, %.4f)\n",
            caseName, decoded.x(), decoded.y(), decoded.z(), world.x(), world.y(), world.z());
    } else {
        std::fprintf(stderr, "%s: no valid pixel\n", caseName);
    }
    return false;
}

}

int main()
{
    const Fixture mesh;
    const Vector3 highNormal = Vector3(0.5, 1, 1).normalized();
    const Vector3 smoothNormal = Vector3(-0.5, 0.25, 1).normalized();
    const std::vector<Vector3> smooth(3, smoothNormal);
    const std::vector<Vector3> zero(3);
    const std::array<const std::vector<Vector3>*, 3> normalChannels { nullptr, &smooth, &zero };
    const std::array<std::vector<std::vector<Vector2>>, 4> layouts {
        mesh.positive,
        std::vector<std::vector<Vector2>> { { { 1, 0 }, { 0, 0 }, { 1, 1 } } },
        std::vector<std::vector<Vector2>> { { { 0, 1 }, { 1, 1 }, { 0, 0 } } },
        std::vector<std::vector<Vector2>> { { { 0, 0 }, { 0, 1 }, { 1, 0 } } },
    };
    const BakeImage source { .width = 1, .height = 1, .pixels = { 217, 163, 217, 255 } };
    bool ok = true;
    Vector3 expectedBent;
    for (size_t i = 0; i < layouts.size(); ++i) {
        const auto& uvs = layouts[i];
        const UvTangent tangent = TangentSpace::computeFaceCorners(mesh.low, mesh.faces, uvs, {}, mesh.lowNormals)[0][0];
        auto input = mesh.input(uvs);
        BakeProjectionCache cache;
        TextureBaker::buildProjectionCache(input, mesh.options, &cache);
        if (!cache.valid()) {
            std::fprintf(stderr, "projection cache did not build\n");
            return 1;
        }
        for (const auto* normals : normalChannels) {
            input.highVertexNormals = normals;
            const Vector3 expected = normals == &smooth ? smoothNormal : highNormal;
            const auto plain = TextureBaker::bakeNormalMap({ input, mesh.options });
            const auto cached = TextureBaker::bakeNormalMap({ input, mesh.options, &cache });
            ok = matches(plain.image, tangent, expected, "normal without cache") && ok;
            ok = matches(cached.image, tangent, expected, "normal with cache") && ok;
        }

        input.highVertexNormals = nullptr;
        input.highTriangleUvs = &uvs;
        input.source = &source;
        const std::vector<Vector3> highNormals(3, highNormal);
        const UvTangent highTangent = TangentSpace::computeFaceCorners(mesh.high, mesh.faces, uvs, {}, highNormals)[0][0];
        const Vector3 expectedTransfer = toWorld(decodeNormal(source), highTangent, highNormal);
        const auto transferred = TextureBaker::bakeChannel(BakeChannel::TangentNormalTransfer, input, mesh.options, nullptr, &cache);
        ok = matches(transferred, tangent, expectedTransfer, "transferred tangent normal") && ok;

        const auto bent = TextureBaker::bakeGeometricMaps(input, mesh.options, { .bentNormal = true }).bentNormal;
        if (0 == i && bent.valid() && bent.covered(0))
            expectedBent = toWorld(decodeNormal(bent), tangent, Vector3(0, 0, 1));
        ok = matches(bent, tangent, expectedBent, "bent normal") && ok;
    }
    return ok ? 0 : 1;
}
