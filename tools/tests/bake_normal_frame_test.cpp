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

bool sharedCornerFrames()
{
    constexpr size_t resolution = 128;
    const std::vector<Vector3> vertices { { 0, 0, 0 }, { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 } };
    const std::vector<std::vector<size_t>> faces { { 0, 1, 2 }, { 0, 2, 3 } };
    const std::vector<int> materials { 0, 1 };
    const Vector3 normal(0, 0, 1);
    const Vector3 sourceNormal(1.0 / 3, 2.0 / 3, 2.0 / 3);
    const std::vector<Vector3> normals(vertices.size(), normal);
    const std::vector<Vector3> sourceNormals(vertices.size(), sourceNormal);
    const TextureBakeOptions options { .resolution = resolution, .dilationPixels = 0 };
    const std::vector<std::vector<Vector2>> sourceUvs {
        { { 0, 0 }, { 1, 0 }, { 1, 1 } }, { { 0, 0 }, { 1, 1 }, { 0, 1 } }
    };
    const BakeImage source { .width = 1, .height = 1, .pixels = { 217, 163, 217, 255 } };
    const Vector3 expectedTransfer = decodeNormal(source).normalized();
    bool ok = true;
    for (bool mirrored : { false, true }) {
        std::vector<Vector2> uv { { 0.05, 0.2 }, { 0.85, 0.65 }, { 0.9, 0.85 }, { 0.15, 0.95 } };
        if (mirrored) {
            for (auto& corner : uv)
                corner = Vector2(1.0 - corner.x(), corner.y());
        }
        const std::vector<std::vector<Vector2>> faceUvs { { uv[0], uv[1], uv[2] }, { uv[0], uv[2], uv[3] } };
        const auto tangents = TangentSpace::computeFaceCorners(vertices, faces, faceUvs, uv, normals);
        for (size_t face = 0; face < faces.size(); ++face) {
            TextureBakeInput input {
                .lowVertices = &vertices,
                .lowFaces = &faces,
                .lowFaceUvs = &faceUvs,
                .lowFaceMaterials = &materials,
                .material = static_cast<int>(face),
                .highVertices = &vertices,
                .highTriangles = &faces,
                .highTriangleUvs = &sourceUvs,
                .highVertexNormals = &sourceNormals,
                .lowVertexNormals = &normals,
                .lowFaceTangents = &tangents,
            };
            BakeProjectionCache cache;
            TextureBaker::buildProjectionCache(input, options, &cache);
            const auto plain = TextureBaker::bakeChannel(BakeChannel::Normal, input, options, nullptr);
            const auto cached = TextureBaker::bakeChannel(BakeChannel::Normal, input, options, nullptr, &cache);
            const Vector2 origin = faceUvs[face][0];
            const Vector2 u = faceUvs[face][1] - origin;
            const Vector2 v = faceUvs[face][2] - origin;
            const Vector2 center = origin + (u + v) * (1.0 / 3.0);
            const size_t x = static_cast<size_t>(center.x() * resolution);
            const size_t y = static_cast<size_t>(center.y() * resolution);
            const size_t texel = y * resolution + x;
            if (!cache.valid() || !plain.valid() || !plain.covered(texel)
                || plain.pixels != cached.pixels || plain.coverage != cached.coverage) {
                std::fprintf(stderr, "shared corner fixture: missing texel or unequal cached pixels\n");
                return false;
            }
            const Vector2 q = Vector2((x + 0.5) / resolution, (y + 0.5) / resolution) - origin;
            const double determinant = u.x() * v.y() - u.y() * v.x();
            const double w1 = (q.x() * v.y() - q.y() * v.x()) / determinant;
            const double w2 = (u.x() * q.y() - u.y() * q.x()) / determinant;
            const auto& corners = tangents[face];
            const UvTangent tangent {
                (corners[0].direction * (1.0 - w1 - w2) + corners[1].direction * w1 + corners[2].direction * w2).normalized(),
                corners[0].handedness,
            };
            const auto worldAt = [&](const BakeImage& image) {
                const auto* rgb = &image.pixels[texel * 4];
                const Vector3 local(rgb[0] / 127.5 - 1.0, rgb[1] / 127.5 - 1.0, rgb[2] / 127.5 - 1.0);
                return toWorld(local, tangent, normal);
            };
            const double error = (worldAt(plain) - sourceNormal).length();
            if (error > 0.01745 || (tangent.handedness < 0.0) != mirrored) {
                std::fprintf(stderr, "shared corner face=%zu mirror=%d: world normal error %.5f\n", face, mirrored, error);
                ok = false;
            }

            input.source = &source;
            input.highVertexNormals = &normals;
            const auto transferred = TextureBaker::bakeChannel(BakeChannel::TangentNormalTransfer, input, options, nullptr);
            const auto transferredCached = TextureBaker::bakeChannel(BakeChannel::TangentNormalTransfer, input, options, nullptr, &cache);
            if (!transferred.valid() || !transferred.covered(texel) || transferred.pixels != transferredCached.pixels
                || (worldAt(transferred) - expectedTransfer).length() > 0.01745) {
                std::fprintf(stderr, "shared corner face=%zu mirror=%d: tangent normal transfer mismatch\n", face, mirrored);
                ok = false;
            }
        }
    }
    return ok;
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
    return sharedCornerFrames() && ok ? 0 : 1;
}
