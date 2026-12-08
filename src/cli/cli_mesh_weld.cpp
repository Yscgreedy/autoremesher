#include "cli_mesh_weld.h"

#include <AutoRemesher/Vector3>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace cli {

namespace {

    // One cell of the search grid: an integer lattice at the weld tolerance.  Two
    // positions within the tolerance of each other land either in the same cell or
    // in one of the 26 neighbours, which is why the lookup walks them instead of
    // trusting a single bucket: a hash on the quantised position alone would miss a
    // pair that straddles a cell border.
    struct CellKey {
        int64_t x = 0;
        int64_t y = 0;
        int64_t z = 0;

        bool operator==(const CellKey& other) const
        {
            return x == other.x && y == other.y && z == other.z;
        }
    };

    struct CellKeyHash {
        size_t operator()(const CellKey& key) const
        {
            uint64_t hash = 1469598103934665603ull;
            const int64_t values[3] = { key.x, key.y, key.z };
            for (int i = 0; i < 3; ++i) {
                hash ^= static_cast<uint64_t>(values[i]) + 0x9e3779b97f4a7c15ull;
                hash *= 1099511628211ull;
                hash ^= hash >> 29;
            }
            return static_cast<size_t>(hash);
        }
    };

    // Cell coordinate.  floor() rather than a truncating cast: a negative
    // coordinate must round the same way as its positive mirror, or the grid gets a
    // double-width cell at the origin and two vertices 0.4 * tolerance apart weld
    // on one side of it and not on the other.
    int64_t cellIndex(double value, double cellSize)
    {
        const double scaled = value / cellSize;
        if (!std::isfinite(scaled))
            return 0;
        constexpr double limit = 4.0e18;
        if (scaled > limit)
            return static_cast<int64_t>(limit);
        if (scaled < -limit)
            return -static_cast<int64_t>(limit);
        return static_cast<int64_t>(std::floor(scaled));
    }

    // The bounding-box diagonal: the unit the tolerance is stated in, so the same
    // model authored in millimetres and in metres welds to one topology.
    double boundingDiagonal(const std::vector<AutoRemesher::Vector3>& vertices)
    {
        if (vertices.empty())
            return 0.0;
        AutoRemesher::Vector3 minimum = vertices[0];
        AutoRemesher::Vector3 maximum = vertices[0];
        for (const AutoRemesher::Vector3& vertex : vertices) {
            for (int k = 0; k < 3; ++k) {
                minimum[k] = std::min(minimum[k], vertex[k]);
                maximum[k] = std::max(maximum[k], vertex[k]);
            }
        }
        return (maximum - minimum).length();
    }

    // Keep the first source entry that lands on each surviving index.  `stride`
    // scalars per vertex; a block that does not cover the source list is left alone,
    // because clearing it would silently drop a channel the caller still expects.
    template <typename T>
    void compactBlock(std::vector<T>* block, const std::vector<uint32_t>& remap, size_t stride)
    {
        if (nullptr == block || block->empty() || 0 == stride)
            return;
        const size_t vertexCount = remap.size();
        if (block->size() < vertexCount * stride)
            return;
        size_t surviving = 0;
        for (size_t i = 0; i < vertexCount; ++i)
            surviving = std::max<size_t>(surviving, static_cast<size_t>(remap[i]) + 1);
        std::vector<T> compacted(surviving * stride);
        std::vector<char> written(surviving, 0);
        for (size_t i = 0; i < vertexCount; ++i) {
            const size_t target = static_cast<size_t>(remap[i]);
            if (written[target])
                continue;
            for (size_t k = 0; k < stride; ++k)
                compacted[target * stride + k] = (*block)[i * stride + k];
            written[target] = 1;
        }
        block->swap(compacted);
    }

} // namespace

bool weldSceneVertices(GltfScene* scene, double toleranceFraction, InputWeldStats* stats)
{
    if (nullptr == scene || nullptr == stats)
        return false;
    *stats = InputWeldStats {};
    if (!(toleranceFraction > 0.0))
        return false;
    const size_t sourceVertexCount = scene->vertices.size();
    if (sourceVertexCount < 2)
        return false;

    const double diagonal = boundingDiagonal(scene->vertices);
    if (!(diagonal > 0.0))
        return false;
    // A fraction this coarse would weld the whole model into a point; cap it well
    // below the box so a mistyped number cannot delete the mesh.
    const double tolerance = std::min(toleranceFraction * diagonal, 0.5 * diagonal);
    if (!(tolerance > 0.0))
        return false;

    // Vertices are visited in index order and the first member of a cluster becomes
    // its representative, so the merged index list is a pure function of the input
    // order: the weld is reproducible, and so are the before/after counts.
    std::unordered_map<CellKey, std::vector<uint32_t>, CellKeyHash> grid;
    grid.reserve(sourceVertexCount);
    std::vector<uint32_t> remap(sourceVertexCount, 0);
    std::vector<AutoRemesher::Vector3> welded;
    welded.reserve(sourceVertexCount);
    const double squaredTolerance = tolerance * tolerance;
    for (size_t i = 0; i < sourceVertexCount; ++i) {
        const AutoRemesher::Vector3& position = scene->vertices[i];
        const int64_t cx = cellIndex(position.x(), tolerance);
        const int64_t cy = cellIndex(position.y(), tolerance);
        const int64_t cz = cellIndex(position.z(), tolerance);
        bool merged = false;
        for (int64_t dx = -1; dx <= 1 && !merged; ++dx) {
            for (int64_t dy = -1; dy <= 1 && !merged; ++dy) {
                for (int64_t dz = -1; dz <= 1 && !merged; ++dz) {
                    const auto found = grid.find(CellKey { cx + dx, cy + dy, cz + dz });
                    if (found == grid.end())
                        continue;
                    for (const uint32_t candidate : found->second) {
                        const AutoRemesher::Vector3 delta = welded[candidate] - position;
                        if (delta.lengthSquared() <= squaredTolerance) {
                            remap[i] = candidate;
                            merged = true;
                            break;
                        }
                    }
                }
            }
        }
        if (merged)
            continue;
        const uint32_t index = static_cast<uint32_t>(welded.size());
        welded.push_back(position);
        grid[CellKey { cx, cy, cz }].push_back(index);
        remap[i] = index;
    }

    if (welded.size() == sourceVertexCount)
        return false;

    // Triangles: a corner pair that collapsed onto one vertex leaves a face with no
    // area, and it is dropped here rather than handed to the extractor as a
    // degenerate triangle it would have to clean up again.
    std::vector<std::vector<size_t>> triangles;
    triangles.reserve(scene->triangles.size());
    std::vector<size_t> keptSources;
    keptSources.reserve(scene->triangles.size());
    size_t dropped = 0;
    for (size_t face = 0; face < scene->triangles.size(); ++face) {
        const std::vector<size_t>& triangle = scene->triangles[face];
        if (triangle.size() == 3) {
            const size_t a = remap[triangle[0]];
            const size_t b = remap[triangle[1]];
            const size_t c = remap[triangle[2]];
            if (a == b || b == c || a == c) {
                ++dropped;
                continue;
            }
            triangles.push_back({ a, b, c });
        } else {
            triangles.push_back(triangle);
        }
        keptSources.push_back(face);
    }

    scene->vertices = std::move(welded);
    scene->triangles = std::move(triangles);
    if (dropped > 0 && !keptSources.empty()) {
        // Face-indexed channels follow the surviving faces, in the same order.
        std::vector<int> materials;
        materials.reserve(keptSources.size());
        for (const size_t source : keptSources)
            materials.push_back(source < scene->faceMaterialIds.size() ? scene->faceMaterialIds[source] : -1);
        scene->faceMaterialIds = std::move(materials);
        if (!scene->faceUvs.empty()) {
            std::vector<std::vector<AutoRemesher::Vector2>> cornerUvs;
            cornerUvs.reserve(keptSources.size());
            bool complete = true;
            for (const size_t source : keptSources) {
                if (source >= scene->faceUvs.size()) {
                    complete = false;
                    break;
                }
                cornerUvs.push_back(scene->faceUvs[source]);
            }
            if (complete)
                scene->faceUvs = std::move(cornerUvs);
            else
                scene->faceUvs.clear();
        }
    }

    // Per-vertex channels: one entry per source vertex, compacted to one entry per
    // welded vertex.  The first member of a cluster wins, the same rule the
    // positions follow.
    compactBlock(&scene->normals, remap, 1);
    std::vector<float> flatColors;
    flatColors.reserve(scene->vertexColors.size() * 4);
    for (const std::array<float, 4>& color : scene->vertexColors) {
        for (const float component : color)
            flatColors.push_back(component);
    }
    compactBlock(&flatColors, remap, 4);
    if (flatColors.size() % 4 == 0 && flatColors.size() / 4 == scene->vertices.size()) {
        std::vector<std::array<float, 4>> colors(flatColors.size() / 4);
        for (size_t i = 0; i < colors.size(); ++i) {
            colors[i] = std::array<float, 4> { { flatColors[i * 4], flatColors[i * 4 + 1],
                flatColors[i * 4 + 2], flatColors[i * 4 + 3] } };
        }
        scene->vertexColors = std::move(colors);
    } else if (!scene->vertexColors.empty()) {
        scene->vertexColors.clear();
        scene->vertexColorComponents = 0;
    }
    std::vector<float> flatUvs1;
    flatUvs1.reserve(scene->vertexUvs1.size() * 2);
    for (const std::array<float, 2>& uv : scene->vertexUvs1) {
        flatUvs1.push_back(uv[0]);
        flatUvs1.push_back(uv[1]);
    }
    compactBlock(&flatUvs1, remap, 2);
    if (flatUvs1.size() % 2 == 0 && flatUvs1.size() / 2 == scene->vertices.size()) {
        std::vector<std::array<float, 2>> uvs(flatUvs1.size() / 2);
        for (size_t i = 0; i < uvs.size(); ++i)
            uvs[i] = std::array<float, 2> { { flatUvs1[i * 2], flatUvs1[i * 2 + 1] } };
        scene->vertexUvs1 = std::move(uvs);
    } else {
        scene->vertexUvs1.clear();
    }
    for (GltfCustomAttribute& attribute : scene->customAttributes)
        compactBlock(&attribute.values, remap, attribute.components);
    for (GltfMorphTarget& morph : scene->morphTargets) {
        const auto compactVectors = [&](std::vector<AutoRemesher::Vector3>* block) {
            if (nullptr == block || block->empty())
                return;
            std::vector<float> flattened;
            flattened.reserve(block->size() * 3);
            for (const AutoRemesher::Vector3& value : *block) {
                flattened.push_back(static_cast<float>(value.x()));
                flattened.push_back(static_cast<float>(value.y()));
                flattened.push_back(static_cast<float>(value.z()));
            }
            compactBlock(&flattened, remap, 3);
            std::vector<AutoRemesher::Vector3> compacted(flattened.size() / 3);
            for (size_t i = 0; i < compacted.size(); ++i) {
                compacted[i] = AutoRemesher::Vector3(flattened[i * 3], flattened[i * 3 + 1],
                    flattened[i * 3 + 2]);
            }
            *block = std::move(compacted);
        };
        compactVectors(&morph.positionDeltas);
        compactVectors(&morph.normalDeltas);
        compactVectors(&morph.tangentDeltas);
    }

    // Skin influences: a cluster keeps its first member's list.  Both sets are four
    // scalars per vertex, so they are compacted through a flat copy and read back
    // with the component type they arrived in.
    const auto compactInfluences = [&](auto* joints, auto* weights) {
        if (nullptr == joints || joints->empty() || joints->size() != sourceVertexCount)
            return;
        std::vector<double> flatJoints;
        flatJoints.reserve(sourceVertexCount * 4);
        for (const auto& entry : *joints) {
            for (const auto value : entry)
                flatJoints.push_back(static_cast<double>(value));
        }
        std::vector<double> flatWeights;
        if (nullptr != weights && weights->size() == sourceVertexCount) {
            flatWeights.reserve(sourceVertexCount * 4);
            for (const auto& entry : *weights) {
                for (const auto value : entry)
                    flatWeights.push_back(static_cast<double>(value));
            }
        }
        compactBlock(&flatJoints, remap, 4);
        compactBlock(&flatWeights, remap, 4);
        const size_t mergedCount = flatJoints.size() / 4;
        joints->resize(mergedCount);
        for (size_t i = 0; i < mergedCount; ++i) {
            (*joints)[i][0] = static_cast<int>(std::lround(flatJoints[i * 4]));
            (*joints)[i][1] = static_cast<int>(std::lround(flatJoints[i * 4 + 1]));
            (*joints)[i][2] = static_cast<int>(std::lround(flatJoints[i * 4 + 2]));
            (*joints)[i][3] = static_cast<int>(std::lround(flatJoints[i * 4 + 3]));
        }
        if (nullptr == weights)
            return;
        if (flatWeights.size() == mergedCount * 4) {
            weights->resize(mergedCount);
            for (size_t i = 0; i < mergedCount; ++i) {
                (*weights)[i][0] = flatWeights[i * 4];
                (*weights)[i][1] = flatWeights[i * 4 + 1];
                (*weights)[i][2] = flatWeights[i * 4 + 2];
                (*weights)[i][3] = flatWeights[i * 4 + 3];
            }
        } else {
            weights->clear();
        }
    };
    compactInfluences(&scene->skinning.vertexJoints, &scene->skinning.vertexWeights);
    compactInfluences(&scene->skinning.vertexJoints2, &scene->skinning.vertexWeights2);
    scene->hasSkinning = scene->hasSkinning && scene->skinning.valid(scene->vertices.size());

    stats->inputVertices = sourceVertexCount;
    stats->outputVertices = scene->vertices.size();
    stats->mergedVertices = sourceVertexCount - scene->vertices.size();
    stats->degenerateTrianglesDropped = dropped;
    stats->tolerance = tolerance;
    stats->toleranceFraction = toleranceFraction;
    return true;
}

} // namespace cli
