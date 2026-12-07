#include <AutoRemesher/SkinTransfer>

#include <oneapi/tbb/parallel_for.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <unordered_map>
#include <utility>

namespace {

double closestPointOnTriangle(const AutoRemesher::Vector3& point,
    const AutoRemesher::Vector3& a,
    const AutoRemesher::Vector3& b,
    const AutoRemesher::Vector3& c,
    double* weightA, double* weightB, double* weightC)
{
    const AutoRemesher::Vector3 ab = b - a;
    const AutoRemesher::Vector3 ac = c - a;
    const AutoRemesher::Vector3 ap = point - a;
    const double d1 = AutoRemesher::Vector3::dotProduct(ab, ap);
    const double d2 = AutoRemesher::Vector3::dotProduct(ac, ap);
    if (d1 <= 0.0 && d2 <= 0.0) {
        *weightA = 1.0;
        *weightB = 0.0;
        *weightC = 0.0;
        return (point - a).lengthSquared();
    }
    const AutoRemesher::Vector3 bp = point - b;
    const double d3 = AutoRemesher::Vector3::dotProduct(ab, bp);
    const double d4 = AutoRemesher::Vector3::dotProduct(ac, bp);
    if (d3 >= 0.0 && d4 <= d3) {
        *weightA = 0.0;
        *weightB = 1.0;
        *weightC = 0.0;
        return (point - b).lengthSquared();
    }
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
        const double denom = d1 - d3;
        const double v = (denom != 0.0) ? d1 / denom : 0.0;
        *weightA = 1.0 - v;
        *weightB = v;
        *weightC = 0.0;
        return (point - (a + ab * v)).lengthSquared();
    }
    const AutoRemesher::Vector3 cp = point - c;
    const double d5 = AutoRemesher::Vector3::dotProduct(ab, cp);
    const double d6 = AutoRemesher::Vector3::dotProduct(ac, cp);
    if (d6 >= 0.0 && d5 <= d6) {
        *weightA = 0.0;
        *weightB = 0.0;
        *weightC = 1.0;
        return (point - c).lengthSquared();
    }
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
        const double denom = d2 - d6;
        const double w = (denom != 0.0) ? d2 / denom : 0.0;
        *weightA = 1.0 - w;
        *weightB = 0.0;
        *weightC = w;
        return (point - (a + ac * w)).lengthSquared();
    }
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
        const double denom = (d4 - d3) + (d5 - d6);
        const double w = (denom != 0.0) ? (d4 - d3) / denom : 0.0;
        *weightA = 0.0;
        *weightB = 1.0 - w;
        *weightC = w;
        return (point - (b + (c - b) * w)).lengthSquared();
    }
    const double denom = va + vb + vc;
    if (denom == 0.0) {
        *weightA = 1.0;
        *weightB = 0.0;
        *weightC = 0.0;
        return (point - a).lengthSquared();
    }
    const double v = vb / denom;
    const double w = vc / denom;
    *weightA = 1.0 - v - w;
    *weightB = v;
    *weightC = w;
    return (point - (a + ab * v + ac * w)).lengthSquared();
}

struct CellKey {
    int x = 0;
    int y = 0;
    int z = 0;
    bool operator==(const CellKey& other) const
    {
        return x == other.x && y == other.y && z == other.z;
    }
    bool operator<(const CellKey& other) const
    {
        if (x != other.x)
            return x < other.x;
        if (y != other.y)
            return y < other.y;
        return z < other.z;
    }
};

struct CellKeyHash {
    size_t operator()(const CellKey& key) const
    {
        size_t hash = 1469598103934665603ull;
        const auto mix = [&hash](int value) {
            hash ^= static_cast<size_t>(static_cast<unsigned int>(value));
            hash *= 1099511628211ull;
        };
        mix(key.x);
        mix(key.y);
        mix(key.z);
        return hash;
    }
};

struct TriangleGrid {
    AutoRemesher::Vector3 minimum;
    AutoRemesher::Vector3 maximum;
    double cellSize = 1.0;
    int gridMin[3] = { 0, 0, 0 };
    int gridMax[3] = { 0, 0, 0 };
    std::unordered_map<CellKey, std::pair<size_t, size_t>, CellKeyHash> ranges;
    std::vector<size_t> cellTriangles;
};

int cellCoordinate(double value, double origin, double cellSize)
{
    return static_cast<int>(std::floor((value - origin) / cellSize));
}

void buildGrid(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    TriangleGrid* grid)
{
    if (vertices.empty() || triangles.empty())
        return;
    grid->minimum = vertices[0];
    grid->maximum = vertices[0];
    for (const AutoRemesher::Vector3& vertex : vertices) {
        for (int axis = 0; axis < 3; ++axis) {
            grid->minimum[axis] = std::min(grid->minimum[axis], vertex[axis]);
            grid->maximum[axis] = std::max(grid->maximum[axis], vertex[axis]);
        }
    }
    const double diagonal = (grid->maximum - grid->minimum).length();
    const double count = static_cast<double>(triangles.size());
    grid->cellSize = std::max(1e-12, diagonal / std::max(1.0, std::cbrt(count)));
    for (int axis = 0; axis < 3; ++axis) {
        grid->gridMin[axis] = cellCoordinate(grid->minimum[axis], grid->minimum[axis], grid->cellSize);
        grid->gridMax[axis] = cellCoordinate(grid->maximum[axis], grid->minimum[axis], grid->cellSize);
    }
    std::vector<std::pair<CellKey, size_t>> entries;
    entries.reserve(triangles.size() * 2);
    for (size_t triangleIndex = 0; triangleIndex < triangles.size(); ++triangleIndex) {
        const std::vector<size_t>& triangle = triangles[triangleIndex];
        if (triangle.size() != 3)
            continue;
        AutoRemesher::Vector3 low = vertices[triangle[0]];
        AutoRemesher::Vector3 high = low;
        for (size_t corner = 1; corner < 3; ++corner) {
            const AutoRemesher::Vector3& vertex = vertices[triangle[corner]];
            for (int axis = 0; axis < 3; ++axis) {
                low[axis] = std::min(low[axis], vertex[axis]);
                high[axis] = std::max(high[axis], vertex[axis]);
            }
        }
        int lo[3];
        int hi[3];
        for (int axis = 0; axis < 3; ++axis) {
            lo[axis] = cellCoordinate(low[axis], grid->minimum[axis], grid->cellSize);
            hi[axis] = cellCoordinate(high[axis], grid->minimum[axis], grid->cellSize);
        }
        for (int x = lo[0]; x <= hi[0]; ++x) {
            for (int y = lo[1]; y <= hi[1]; ++y) {
                for (int z = lo[2]; z <= hi[2]; ++z)
                    entries.push_back({ CellKey { x, y, z }, triangleIndex });
            }
        }
    }
    std::sort(entries.begin(), entries.end(), [](const std::pair<CellKey, size_t>& first, const std::pair<CellKey, size_t>& second) {
        if (first.first < second.first)
            return true;
        if (second.first < first.first)
            return false;
        return first.second < second.second;
    });
    grid->cellTriangles.reserve(entries.size());
    for (size_t i = 0; i < entries.size();) {
        size_t end = i;
        while (end < entries.size() && entries[end].first == entries[i].first)
            ++end;
        grid->ranges[entries[i].first] = { i, end };
        for (size_t k = i; k < end; ++k)
            grid->cellTriangles.push_back(entries[k].second);
        i = end;
    }
}

struct QueryHit {
    size_t triangle = static_cast<size_t>(-1);
    double weights[3] = { 0.0, 0.0, 0.0 };
    double distanceSquared = std::numeric_limits<double>::infinity();
    bool gated = false;
};

bool betterHit(const QueryHit& candidate, const QueryHit& best)
{
    if (best.triangle == static_cast<size_t>(-1))
        return true;
    if (candidate.distanceSquared < best.distanceSquared - 1e-18)
        return true;
    if (candidate.distanceSquared > best.distanceSquared + 1e-18)
        return false;
    return candidate.triangle < best.triangle;
}

void queryGrid(const TriangleGrid& grid,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles,
    const std::vector<int>* sourceFaceMaterials,
    const AutoRemesher::Vector3& point,
    const AutoRemesher::Vector3& normal,
    int targetMaterial,
    const AutoRemesher::SkinTransferOptions& options,
    QueryHit* bestGated,
    QueryHit* bestAny,
    bool* normalRejected,
    bool* materialRejected)
{
    const CellKey center { cellCoordinate(point.x(), grid.minimum.x(), grid.cellSize),
        cellCoordinate(point.y(), grid.minimum.y(), grid.cellSize),
        cellCoordinate(point.z(), grid.minimum.z(), grid.cellSize) };
    int span = 1;
    for (int axis = 0; axis < 3; ++axis)
        span = std::max(span, grid.gridMax[axis] - grid.gridMin[axis] + 1);
    const int maxRing = std::min(64, span);
    for (int ring = 0; ring <= maxRing; ++ring) {
        // A shell at ring r is at least (r-1) cells away; once both searches have
        // a hit closer than that, no later shell can improve either.
        const double lower = std::max(0.0, (ring - 1) * grid.cellSize);
        const double lowerSquared = lower * lower;
        const bool gatedSettled = bestGated->triangle != static_cast<size_t>(-1)
            && bestGated->distanceSquared <= lowerSquared;
        const bool anySettled = bestAny->triangle != static_cast<size_t>(-1)
            && bestAny->distanceSquared <= lowerSquared;
        if (ring > 0 && gatedSettled && anySettled)
            break;
        for (int x = center.x - ring; x <= center.x + ring; ++x) {
            for (int y = center.y - ring; y <= center.y + ring; ++y) {
                for (int z = center.z - ring; z <= center.z + ring; ++z) {
                    const int dx = std::abs(x - center.x);
                    const int dy = std::abs(y - center.y);
                    const int dz = std::abs(z - center.z);
                    if (ring > 0 && std::max(dx, std::max(dy, dz)) != ring)
                        continue;
                    const auto found = grid.ranges.find(CellKey { x, y, z });
                    if (found == grid.ranges.end())
                        continue;
                    for (size_t k = found->second.first; k < found->second.second; ++k) {
                        const size_t triangleIndex = grid.cellTriangles[k];
                        const std::vector<size_t>& triangle = triangles[triangleIndex];
                        const AutoRemesher::Vector3& a = vertices[triangle[0]];
                        const AutoRemesher::Vector3& b = vertices[triangle[1]];
                        const AutoRemesher::Vector3& c = vertices[triangle[2]];
                        QueryHit hit;
                        hit.triangle = triangleIndex;
                        hit.distanceSquared = closestPointOnTriangle(point, a, b, c,
                            &hit.weights[0], &hit.weights[1], &hit.weights[2]);
                        const AutoRemesher::Vector3 faceNormal = AutoRemesher::Vector3::crossProduct(b - a, c - a);
                        const double normalLength = faceNormal.length();
                        // A degenerate face has no usable normal: it must not pass
                        // the gate just because there is nothing to compare.
                        bool normalPass = normalLength > 1e-15
                            && AutoRemesher::Vector3::dotProduct(faceNormal / normalLength, normal) >= options.normalCosine;
                        bool materialPass = true;
                        if (options.requireSameMaterial && nullptr != sourceFaceMaterials
                            && triangleIndex < sourceFaceMaterials->size() && targetMaterial >= 0) {
                            const int sourceMaterial = sourceFaceMaterials->at(triangleIndex);
                            materialPass = sourceMaterial < 0 || sourceMaterial == targetMaterial;
                        }
                        if (!normalPass)
                            *normalRejected = true;
                        if (!materialPass)
                            *materialRejected = true;
                        hit.gated = normalPass && materialPass;
                        if (hit.gated && betterHit(hit, *bestGated))
                            *bestGated = hit;
                        if (betterHit(hit, *bestAny))
                            *bestAny = hit;
                    }
                }
            }
        }
        if (ring == maxRing)
            break;
    }
}

struct Influence {
    int joint = -1;
    double weight = 0.0;
};

// How many four-slot sets the source skin carries: two when the loader filled
// JOINTS_1/WEIGHTS_1 for every vertex, one for every rig that predates #105.
int sourceInfluenceSets(const AutoRemesher::SkinningData& skin)
{
    const bool hasSecondSet = !skin.vertexJoints2.empty()
        && skin.vertexJoints2.size() == skin.vertexJoints.size()
        && skin.vertexWeights2.size() == skin.vertexWeights.size();
    return hasSecondSet ? 2 : 1;
}

bool mergeWeights(const AutoRemesher::SkinningData& skin,
    const std::vector<size_t>& triangle,
    const double barycentric[3],
    int maxInfluences,
    std::array<int, 4>* joints,
    std::array<double, 4>* weights,
    std::array<int, 4>* joints2,
    std::array<double, 4>* weights2,
    size_t* influenceCount,
    bool* truncated)
{
    const size_t jointCount = skin.boneDirections.size();
    const int sets = sourceInfluenceSets(skin);
    std::vector<Influence> influences;
    influences.reserve(24);
    for (size_t corner = 0; corner < 3; ++corner) {
        const size_t vertex = triangle[corner];
        if (vertex >= skin.vertexJoints.size() || vertex >= skin.vertexWeights.size())
            continue;
        for (int set = 0; set < sets; ++set) {
            const std::array<int, 4>& vertexJoints = 0 == set
                ? skin.vertexJoints[vertex]
                : skin.vertexJoints2[vertex];
            const std::array<double, 4>& vertexWeights = 0 == set
                ? skin.vertexWeights[vertex]
                : skin.vertexWeights2[vertex];
            for (int slot = 0; slot < 4; ++slot) {
                const int joint = vertexJoints[static_cast<size_t>(slot)];
                const double weight = vertexWeights[static_cast<size_t>(slot)];
                if (joint < 0 || static_cast<size_t>(joint) >= jointCount
                    || !(weight > 0.0) || !std::isfinite(weight))
                    continue;
                const double scaled = barycentric[corner] * weight;
                if (!(scaled > 0.0))
                    continue;
                bool merged = false;
                for (Influence& influence : influences) {
                    if (influence.joint == joint) {
                        influence.weight += scaled;
                        merged = true;
                        break;
                    }
                }
                if (!merged)
                    influences.push_back(Influence { joint, scaled });
            }
        }
    }
    if (influences.empty())
        return false;
    std::sort(influences.begin(), influences.end(), [](const Influence& first, const Influence& second) {
        if (first.weight != second.weight)
            return first.weight > second.weight;
        return first.joint < second.joint;
    });
    const size_t limit = static_cast<size_t>(maxInfluences > 4 ? 8 : 4);
    *truncated = influences.size() > limit;
    if (*truncated)
        influences.resize(limit);
    double sum = 0.0;
    for (const Influence& influence : influences)
        sum += influence.weight;
    if (!(sum > 1e-15) || !std::isfinite(sum))
        return false;
    *joints = { { -1, -1, -1, -1 } };
    *weights = { { 0.0, 0.0, 0.0, 0.0 } };
    *joints2 = { { -1, -1, -1, -1 } };
    *weights2 = { { 0.0, 0.0, 0.0, 0.0 } };
    for (size_t i = 0; i < influences.size(); ++i) {
        // The dropped tail is renormalised away: five influences scaled to a sum
        // of 1 is what a Top-4 rig has always meant, and it is the only reading
        // that keeps the weights a legal glTF set.
        if (i < 4) {
            (*joints)[i] = influences[i].joint;
            (*weights)[i] = influences[i].weight / sum;
        } else {
            (*joints2)[i - 4] = influences[i].joint;
            (*weights2)[i - 4] = influences[i].weight / sum;
        }
    }
    *influenceCount = influences.size();
    return true;
}

std::string lowerName(const std::string& name)
{
    std::string result = name;
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return result;
}

bool splitSideSuffix(const std::string& name, std::string* base, int* side)
{
    const std::string lowered = lowerName(name);
    const auto endsWith = [&lowered](std::string_view suffix) {
        return lowered.size() > suffix.size() && lowered.ends_with(suffix);
    };
    if (endsWith(".l")) {
        *base = lowered.substr(0, lowered.size() - 2);
        *side = 0;
        return true;
    }
    if (endsWith(".r")) {
        *base = lowered.substr(0, lowered.size() - 2);
        *side = 1;
        return true;
    }
    if (endsWith("_l")) {
        *base = lowered.substr(0, lowered.size() - 2);
        *side = 0;
        return true;
    }
    if (endsWith("_r")) {
        *base = lowered.substr(0, lowered.size() - 2);
        *side = 1;
        return true;
    }
    if (endsWith("left")) {
        *base = lowered.substr(0, lowered.size() - 4);
        *side = 0;
        return true;
    }
    if (endsWith("right")) {
        *base = lowered.substr(0, lowered.size() - 5);
        *side = 1;
        return true;
    }
    return false;
}

} // namespace

namespace AutoRemesher {

struct SkinTransferIndex {
    size_t sourceVertexCount = 0;
    size_t sourceTriangleCount = 0;
    TriangleGrid grid;
};

std::shared_ptr<const SkinTransferIndex> SkinTransfer::buildIndex(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceTriangles)
{
    if (sourceVertices.empty() || sourceTriangles.empty())
        return nullptr;
    auto index = std::make_shared<SkinTransferIndex>();
    index->sourceVertexCount = sourceVertices.size();
    index->sourceTriangleCount = sourceTriangles.size();
    buildGrid(sourceVertices, sourceTriangles, &index->grid);
    if (index->grid.ranges.empty())
        return nullptr;
    return index;
}

SkinTransferResult SkinTransfer::transfer(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceTriangles,
    const std::vector<int>* sourceFaceMaterials,
    const SkinningData& sourceSkin,
    const std::vector<Vector3>& targetVertices,
    const std::vector<Vector3>& targetNormals,
    const std::vector<std::vector<size_t>>* targetFaces,
    const std::vector<int>* targetVertexMaterials,
    const SkinTransferOptions& options,
    const SkinTransferIndex* prebuiltIndex)
{
    SkinTransferResult result;
    const int maxInfluences = options.resolvedMaxInfluences();
    result.stats.outputVertices = targetVertices.size();
    result.joints.assign(targetVertices.size(), std::array<int, 4> { { -1, -1, -1, -1 } });
    result.weights.assign(targetVertices.size(), std::array<double, 4> { { 0.0, 0.0, 0.0, 0.0 } });
    if (maxInfluences > 4) {
        result.joints2.assign(targetVertices.size(), std::array<int, 4> { { -1, -1, -1, -1 } });
        result.weights2.assign(targetVertices.size(), std::array<double, 4> { { 0.0, 0.0, 0.0, 0.0 } });
    }
    result.sourceHits.assign(targetVertices.size(), VertexSourceHit {});
    if (sourceVertices.empty() || sourceTriangles.empty() || targetVertices.empty())
        return result;
    if (!sourceSkin.valid(sourceVertices.size()))
        return result;

    const TriangleGrid* activeGrid = nullptr;
    TriangleGrid localGrid;
    if (nullptr != prebuiltIndex
        && prebuiltIndex->sourceVertexCount == sourceVertices.size()
        && prebuiltIndex->sourceTriangleCount == sourceTriangles.size()
        && !prebuiltIndex->grid.ranges.empty()) {
        activeGrid = &prebuiltIndex->grid;
    } else {
        buildGrid(sourceVertices, sourceTriangles, &localGrid);
        if (localGrid.ranges.empty())
            return result;
        activeGrid = &localGrid;
    }
    const TriangleGrid& grid = *activeGrid;

    std::atomic<size_t> matched { 0 };
    std::atomic<size_t> fallback { 0 };
    std::atomic<size_t> normalRejected { 0 };
    std::atomic<size_t> materialRejected { 0 };
    std::atomic<size_t> unmatched { 0 };
    std::atomic<size_t> truncated { 0 };
    std::vector<unsigned char> failed(targetVertices.size(), 0);
    std::vector<size_t> influenceCounts(targetVertices.size(), 0);

    tbb::parallel_for(tbb::blocked_range<size_t>(0, targetVertices.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t vertexIndex = range.begin(); vertexIndex < range.end(); ++vertexIndex) {
                const Vector3& point = targetVertices[vertexIndex];
                Vector3 normal = vertexIndex < targetNormals.size() ? targetNormals[vertexIndex] : Vector3(0, 1, 0);
                const double normalLength = normal.length();
                if (normalLength > 1e-15)
                    normal = normal / normalLength;
                else
                    normal = Vector3(0, 1, 0);
                const int material = (nullptr != targetVertexMaterials && vertexIndex < targetVertexMaterials->size())
                    ? targetVertexMaterials->at(vertexIndex)
                    : -1;
                QueryHit gated;
                QueryHit any;
                bool sawNormalReject = false;
                bool sawMaterialReject = false;
                queryGrid(grid, sourceVertices, sourceTriangles, sourceFaceMaterials, point, normal,
                    material, options, &gated, &any, &sawNormalReject, &sawMaterialReject);
                const QueryHit* chosen = gated.triangle != static_cast<size_t>(-1) ? &gated
                                                                                   : (any.triangle != static_cast<size_t>(-1) ? &any : nullptr);
                if (nullptr == chosen) {
                    failed[vertexIndex] = 1;
                    ++unmatched;
                    continue;
                }
                result.sourceHits[vertexIndex].triangle = chosen->triangle;
                result.sourceHits[vertexIndex].barycentric[0] = chosen->weights[0];
                result.sourceHits[vertexIndex].barycentric[1] = chosen->weights[1];
                result.sourceHits[vertexIndex].barycentric[2] = chosen->weights[2];
                const std::vector<size_t>& triangle = sourceTriangles[chosen->triangle];
                std::array<int, 4> joints;
                std::array<double, 4> weights;
                std::array<int, 4> joints2;
                std::array<double, 4> weights2;
                size_t influenceCount = 0;
                bool wasTruncated = false;
                if (!mergeWeights(sourceSkin, triangle, chosen->weights, maxInfluences,
                        &joints, &weights, &joints2, &weights2, &influenceCount, &wasTruncated)) {
                    failed[vertexIndex] = 1;
                    ++unmatched;
                    continue;
                }
                result.joints[vertexIndex] = joints;
                result.weights[vertexIndex] = weights;
                if (!result.joints2.empty()) {
                    result.joints2[vertexIndex] = joints2;
                    result.weights2[vertexIndex] = weights2;
                }
                if (wasTruncated)
                    ++truncated;
                influenceCounts[vertexIndex] = influenceCount;
                if (gated.triangle != static_cast<size_t>(-1))
                    ++matched;
                else
                    ++fallback;
                if (sawNormalReject)
                    ++normalRejected;
                if (sawMaterialReject)
                    ++materialRejected;
            }
        });

    if (options.smoothOneRing && nullptr != targetFaces && options.smoothingIterations > 0) {
        // A light, normal-protected Laplacian over the target mesh.  Weights are
        // merged and renormalised after every pass, so smoothing cannot produce
        // an illegal skin.
        std::vector<std::vector<uint32_t>> neighbours(targetVertices.size());
        for (const std::vector<size_t>& face : *targetFaces) {
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t first = face[corner];
                const size_t second = face[(corner + 1) % face.size()];
                if (first >= neighbours.size() || second >= neighbours.size())
                    continue;
                neighbours[first].push_back(static_cast<uint32_t>(second));
                neighbours[second].push_back(static_cast<uint32_t>(first));
            }
        }
        for (size_t vertex = 0; vertex < neighbours.size(); ++vertex) {
            std::sort(neighbours[vertex].begin(), neighbours[vertex].end());
            neighbours[vertex].erase(std::unique(neighbours[vertex].begin(), neighbours[vertex].end()),
                neighbours[vertex].end());
        }
        const size_t smoothingLimit = static_cast<size_t>(maxInfluences);
        for (int iteration = 0; iteration < options.smoothingIterations; ++iteration) {
            std::vector<std::array<int, 4>> smoothedJoints = result.joints;
            std::vector<std::array<double, 4>> smoothedWeights = result.weights;
            std::vector<std::array<int, 4>> smoothedJoints2 = result.joints2;
            std::vector<std::array<double, 4>> smoothedWeights2 = result.weights2;
            for (size_t vertex = 0; vertex < targetVertices.size(); ++vertex) {
                if (failed[vertex] || neighbours[vertex].empty())
                    continue;
                // Slot i of one vertex is usually a different joint than slot i of
                // its neighbour (slot 0 of an arm vertex is the upper arm, slot 0
                // of the adjacent leg vertex is the thigh).  Blend by joint id and
                // take the four heaviest back out; blending slot by slot would add
                // one bone's weight to another bone's influence.
                std::vector<Influence> merged;
                merged.reserve(12);
                const auto addInfluence = [&merged](int joint, double weight) {
                    if (joint < 0 || !(weight > 0.0))
                        return;
                    for (Influence& influence : merged) {
                        if (influence.joint == joint) {
                            influence.weight += weight;
                            return;
                        }
                    }
                    merged.push_back(Influence { joint, weight });
                };
                for (int slot = 0; slot < 4; ++slot) {
                    addInfluence(result.joints[vertex][static_cast<size_t>(slot)],
                        0.5 * result.weights[vertex][static_cast<size_t>(slot)]);
                    if (!result.joints2.empty())
                        addInfluence(result.joints2[vertex][static_cast<size_t>(slot)],
                            0.5 * result.weights2[vertex][static_cast<size_t>(slot)]);
                }
                size_t count = 0;
                for (const uint32_t neighbour : neighbours[vertex]) {
                    if (failed[neighbour])
                        continue;
                    if (AutoRemesher::Vector3::dotProduct(targetNormals[vertex], targetNormals[neighbour]) < 0.5)
                        continue;
                    ++count;
                }
                if (0 == count)
                    continue;
                const double share = 0.5 / static_cast<double>(count);
                for (const uint32_t neighbour : neighbours[vertex]) {
                    if (failed[neighbour])
                        continue;
                    if (AutoRemesher::Vector3::dotProduct(targetNormals[vertex], targetNormals[neighbour]) < 0.5)
                        continue;
                    for (int slot = 0; slot < 4; ++slot) {
                        addInfluence(result.joints[neighbour][static_cast<size_t>(slot)],
                            share * result.weights[neighbour][static_cast<size_t>(slot)]);
                        if (!result.joints2.empty())
                            addInfluence(result.joints2[neighbour][static_cast<size_t>(slot)],
                                share * result.weights2[neighbour][static_cast<size_t>(slot)]);
                    }
                }
                std::sort(merged.begin(), merged.end(), [](const Influence& first, const Influence& second) {
                    if (first.weight != second.weight)
                        return first.weight > second.weight;
                    return first.joint < second.joint;
                });
                if (merged.size() > smoothingLimit)
                    merged.resize(smoothingLimit);
                double sum = 0.0;
                for (const Influence& influence : merged)
                    sum += influence.weight;
                if (!(sum > 1e-15)) {
                    failed[vertex] = 1;
                    continue;
                }
                std::array<int, 4> joints { { -1, -1, -1, -1 } };
                std::array<double, 4> weights { { 0.0, 0.0, 0.0, 0.0 } };
                std::array<int, 4> joints2 { { -1, -1, -1, -1 } };
                std::array<double, 4> weights2 { { 0.0, 0.0, 0.0, 0.0 } };
                for (size_t i = 0; i < merged.size(); ++i) {
                    if (i < 4) {
                        joints[i] = merged[i].joint;
                        weights[i] = merged[i].weight / sum;
                    } else {
                        joints2[i - 4] = merged[i].joint;
                        weights2[i - 4] = merged[i].weight / sum;
                    }
                }
                smoothedJoints[vertex] = joints;
                smoothedWeights[vertex] = weights;
                if (!result.joints2.empty()) {
                    smoothedJoints2[vertex] = joints2;
                    smoothedWeights2[vertex] = weights2;
                }
            }
            result.joints.swap(smoothedJoints);
            result.weights.swap(smoothedWeights);
            result.joints2.swap(smoothedJoints2);
            result.weights2.swap(smoothedWeights2);
        }
    }

    result.stats.matched = matched.load();
    result.stats.fallback = fallback.load();
    result.stats.normalRejected = normalRejected.load();
    result.stats.materialRejected = materialRejected.load();
    result.stats.unmatched = unmatched.load();
    result.stats.verticesTruncatedToLimit = truncated.load();
    double maximumError = 0.0;
    size_t maximumInfluences = 0;
    bool allValid = true;
    for (size_t vertex = 0; vertex < targetVertices.size(); ++vertex) {
        if (failed[vertex]) {
            allValid = false;
            continue;
        }
        double sum = 0.0;
        size_t used = 0;
        // Both sets are one skin: a slot that is negative in the first set and
        // positive in the second is a legal vertex, so the checks run over the
        // eight slots together and the sum over them has to be 1.
        for (int slot = 0; slot < 4; ++slot) {
            const double weight = result.weights[vertex][static_cast<size_t>(slot)];
            if (!std::isfinite(weight) || weight < 0.0) {
                allValid = false;
                break;
            }
            if (weight > 0.0)
                ++used;
            sum += weight;
        }
        if (allValid && !result.weights2.empty()) {
            for (int slot = 0; slot < 4; ++slot) {
                const double weight = result.weights2[vertex][static_cast<size_t>(slot)];
                if (!std::isfinite(weight) || weight < 0.0) {
                    allValid = false;
                    break;
                }
                if (weight > 0.0)
                    ++used;
                sum += weight;
            }
        }
        if (!allValid)
            continue;
        maximumError = std::max(maximumError, std::fabs(sum - 1.0));
        maximumInfluences = std::max(maximumInfluences, used);
        if (used < 1 || used > static_cast<size_t>(maxInfluences))
            allValid = false;
    }
    result.stats.maximumNormalizationError = maximumError;
    result.stats.maximumInfluenceCount = maximumInfluences;
    result.valid = allValid && unmatched.load() == 0;
    if (!result.valid) {
        result.joints.assign(targetVertices.size(), std::array<int, 4> { { -1, -1, -1, -1 } });
        result.weights.assign(targetVertices.size(), std::array<double, 4> { { 0.0, 0.0, 0.0, 0.0 } });
        result.joints2.clear();
        result.weights2.clear();
    }
    return result;
}

std::vector<VertexSourceHit> SkinTransfer::mapVertices(
    const std::vector<Vector3>& sourceVertices,
    const std::vector<std::vector<size_t>>& sourceTriangles,
    const std::vector<int>* sourceFaceMaterials,
    const std::vector<Vector3>& targetVertices,
    const std::vector<Vector3>& targetNormals,
    const std::vector<int>* targetVertexMaterials,
    const SkinTransferOptions& options,
    const SkinTransferIndex* prebuiltIndex)
{
    std::vector<VertexSourceHit> hits(targetVertices.size(), VertexSourceHit {});
    if (sourceVertices.empty() || sourceTriangles.empty() || targetVertices.empty())
        return hits;
    const TriangleGrid* activeGrid = nullptr;
    TriangleGrid localGrid;
    if (nullptr != prebuiltIndex
        && prebuiltIndex->sourceVertexCount == sourceVertices.size()
        && prebuiltIndex->sourceTriangleCount == sourceTriangles.size()
        && !prebuiltIndex->grid.ranges.empty()) {
        activeGrid = &prebuiltIndex->grid;
    } else {
        buildGrid(sourceVertices, sourceTriangles, &localGrid);
        if (localGrid.ranges.empty())
            return hits;
        activeGrid = &localGrid;
    }
    const TriangleGrid& grid = *activeGrid;

    tbb::parallel_for(tbb::blocked_range<size_t>(0, targetVertices.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t vertexIndex = range.begin(); vertexIndex < range.end(); ++vertexIndex) {
                const Vector3& point = targetVertices[vertexIndex];
                Vector3 normal = vertexIndex < targetNormals.size() ? targetNormals[vertexIndex] : Vector3(0, 1, 0);
                const double normalLength = normal.length();
                if (normalLength > 1e-15)
                    normal = normal / normalLength;
                else
                    normal = Vector3(0, 1, 0);
                const int material = (nullptr != targetVertexMaterials && vertexIndex < targetVertexMaterials->size())
                    ? targetVertexMaterials->at(vertexIndex)
                    : -1;
                QueryHit gated;
                QueryHit any;
                bool sawNormalReject = false;
                bool sawMaterialReject = false;
                queryGrid(grid, sourceVertices, sourceTriangles, sourceFaceMaterials, point, normal,
                    material, options, &gated, &any, &sawNormalReject, &sawMaterialReject);
                const QueryHit* chosen = gated.triangle != static_cast<size_t>(-1) ? &gated
                                                                                   : (any.triangle != static_cast<size_t>(-1) ? &any : nullptr);
                if (nullptr == chosen)
                    continue;
                hits[vertexIndex].triangle = chosen->triangle;
                hits[vertexIndex].barycentric[0] = chosen->weights[0];
                hits[vertexIndex].barycentric[1] = chosen->weights[1];
                hits[vertexIndex].barycentric[2] = chosen->weights[2];
            }
        });
    return hits;
}

void buildMirrorJointPairs(const std::vector<std::string>& jointNames,
    const std::vector<Vector3>& jointPositions,
    int symmetryAxis,
    double plane,
    double tolerance,
    std::vector<std::pair<int, int>>* pairs)
{
    if (nullptr == pairs)
        return;
    pairs->clear();
    std::map<std::string, std::pair<int, int>> named;
    for (size_t i = 0; i < jointNames.size(); ++i) {
        std::string base;
        int side = -1;
        if (!splitSideSuffix(jointNames[i], &base, &side))
            continue;
        // A pair that is only half named must stay empty: operator[] would
        // default-construct {0, 0}, and 0 is a valid joint index, so a lone
        // Arm_L would be paired with the root bone.
        std::pair<int, int>& entry = named.emplace(base, std::make_pair(-1, -1)).first->second;
        if (0 == side)
            entry.first = static_cast<int>(i);
        else
            entry.second = static_cast<int>(i);
    }
    std::vector<char> used(jointNames.size(), 0);
    for (const auto& [baseName, pair] : named) {
        (void)baseName;
        const auto [leftJoint, rightJoint] = pair;
        if (leftJoint >= 0 && rightJoint >= 0) {
            pairs->push_back({ leftJoint, rightJoint });
            used[static_cast<size_t>(leftJoint)] = 1;
            used[static_cast<size_t>(rightJoint)] = 1;
        }
    }
    // Bind-pose pairing for whatever the names did not cover: mirror the point
    // about the plane and take the nearest unused joint.
    if (symmetryAxis >= 1 && symmetryAxis <= 3 && !jointPositions.empty()) {
        const double limitSquared = tolerance * tolerance;
        for (size_t i = 0; i < jointPositions.size(); ++i) {
            if (used[i])
                continue;
            Vector3 mirrored = jointPositions[i];
            mirrored[symmetryAxis - 1] = 2.0 * plane - mirrored[symmetryAxis - 1];
            size_t best = jointPositions.size();
            double bestDistance = limitSquared;
            for (size_t j = 0; j < jointPositions.size(); ++j) {
                if (j == i || used[j])
                    continue;
                const double distance = (jointPositions[j] - mirrored).lengthSquared();
                if (distance < bestDistance - 1e-18
                    || (std::fabs(distance - bestDistance) <= 1e-18 && j < best)) {
                    best = j;
                    bestDistance = distance;
                }
            }
            if (best < jointPositions.size()) {
                pairs->push_back({ static_cast<int>(i), static_cast<int>(best) });
                used[i] = 1;
                used[best] = 1;
            }
        }
    }
    std::sort(pairs->begin(), pairs->end(), [](const std::pair<int, int>& first, const std::pair<int, int>& second) {
        if (first.first != second.first)
            return first.first < second.first;
        return first.second < second.second;
    });
    pairs->erase(std::unique(pairs->begin(), pairs->end()), pairs->end());
}

} // namespace AutoRemesher
