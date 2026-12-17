#include "cli_vertex_bake_uv.h"

#include <AutoRemesher/TextureBaker>

#include <cstdio>
#include <cstdlib>

int main()
{
    const auto require = [](bool condition, const char* message) {
        if (!condition) {
            std::fprintf(stderr, "%s\n", message);
            std::exit(1);
        }
    };

    using AutoRemesher::Vector2;
    using cli::isBakeAtlasCoordinate;
    using cli::makeVertexBakeAtlas;
    // Supply these encodings directly, so the check is exercised even when the
    // compiler normally assumes finite, unsigned-zero floating-point inputs.
    require(isBakeAtlasCoordinate(std::bit_cast<double>(uint64_t { 0x8000000000000000ULL })), "signed zero rejected");
    require(!isBakeAtlasCoordinate(std::bit_cast<double>(uint64_t { 0x7ff8000000000000ULL })), "NaN accepted");
    require(!isBakeAtlasCoordinate(std::bit_cast<double>(uint64_t { 0x7ff0000000000000ULL })), "infinity accepted");
    require(!isBakeAtlasCoordinate(-0.25) && !isBakeAtlasCoordinate(1.25), "out-of-atlas coordinate accepted");

    const std::vector<std::vector<size_t>> faces { { 0, 1, 2, 3 }, { 1, 4, 3 } };
    const std::vector<Vector2> uv { { 0, 0 }, { 0.5, 0 }, { 0.5, 0.5 }, { 0, 0.5 }, { 1, 0.5 } };
    const auto mapped = makeVertexBakeAtlas(uv, faces, uv.size(), 512);
    require(mapped && mapped->size() == 2 && mapped->at(0).size() == 4, "ordinary vertex atlas rejected");
    require(mapped->at(0)[1].x() == mapped->at(1)[0].x() && mapped->at(0)[1].y() == mapped->at(1)[0].y(),
        "shared vertex lost its shared UV");

    auto collapsedFace = uv;
    collapsedFace[4] = { 0.25, 0.25 };
    require(!makeVertexBakeAtlas(collapsedFace, faces, uv.size(), 512), "one valid face concealed a collapsed face");
    auto collapsedQuadFan = uv;
    collapsedQuadFan[2] = { 0.25, 0 };
    require(!makeVertexBakeAtlas(collapsedQuadFan, faces, uv.size(), 512), "one valid fan concealed a collapsed fan");
    require(!makeVertexBakeAtlas(uv, faces, uv.size() + 1, 512), "missing vertex UVs accepted");
    using AutoRemesher::BakeChannel;
    using AutoRemesher::BakeImage;
    using AutoRemesher::BakeProjectionCache;
    using AutoRemesher::TextureBakeInput;
    using AutoRemesher::TextureBakeOptions;
    using AutoRemesher::TextureBaker;
    using AutoRemesher::TextureBakeStats;
    using AutoRemesher::Vector3;
    constexpr size_t resolution = 32;
    const std::vector<Vector3> positions { { 0, 0, 0 }, { 1, 0, 0 }, { 0, 1, 0 } };
    const std::vector<std::vector<size_t>> triangles { { 0, 1, 2 }, { 0, 1, 2 } };
    const std::vector<int> materials { 0, 1 };
    const auto tiny = [](double x, double y) { return Vector2(x / resolution, y / resolution); };
    const std::vector<Vector2> covered { { 0, 0 }, { 1, 0 }, { 0, 1 } };
    const std::vector<std::vector<Vector2>> atlas { covered, { tiny(.1, .1), tiny(.2, .1), tiny(.1, .2) } };
    const BakeImage transparent { .width = 1, .height = 1, .pixels = { 255, 7, 13, 0 } };
    TextureBakeInput input;
    input.lowVertices = &positions;
    input.lowFaces = &triangles;
    input.lowFaceUvs = &atlas;
    input.lowFaceMaterials = &materials;
    input.highVertices = &positions;
    input.highTriangles = &triangles;
    input.highTriangleUvs = &atlas;
    input.highFaceMaterials = &materials;
    input.source = &transparent;
    const TextureBakeOptions options { .resolution = resolution };
    BakeProjectionCache cache;

    input.material = 1;
    TextureBaker::buildProjectionCache(input, options, &cache);
    require(cache.valid() && !cache.hasProjectedTexels(), "subpixel-only material reported a projection");
    const auto geom = TextureBaker::bakeGeometricMaps(input, options, { .curvature = true });
    require(0 == geom.stats.written, "subpixel-only material reported a geometric write");

    input.material = 0;
    TextureBaker::buildProjectionCache(input, options, &cache);
    require(cache.hasProjectedTexels(), "covered sibling material lost its projections");
    TextureBakeStats stats;
    const auto output = TextureBaker::bakeChannel(BakeChannel::BaseColor, input, options, &stats, &cache);
    require(stats.written > 0 && output.valid() && 0 == output.pixels[3],
        "legitimate transparent artwork did not count as a write");
    return 0;
}
