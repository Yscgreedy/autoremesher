#include "cli_normals.h"

#include "cli_mesh_io.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <unordered_map>
#include <utility>

namespace cli {

namespace {

    AutoRemesher::Vector3 newellNormal(
        std::span<const AutoRemesher::Vector3> vertices,
        const std::vector<size_t>& face)
    {
        AutoRemesher::Vector3 normal;
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t next = (i + 1) % face.size();
            if (face[i] >= vertices.size() || face[next] >= vertices.size())
                continue;
            const AutoRemesher::Vector3& current = vertices[face[i]];
            const AutoRemesher::Vector3& following = vertices[face[next]];
            normal = normal + AutoRemesher::Vector3((current.y() - following.y()) * (current.z() + following.z()), (current.z() - following.z()) * (current.x() + following.x()), (current.x() - following.x()) * (current.y() + following.y()));
        }
        return normal;
    }

    struct EdgeKey {
        size_t a = 0;
        size_t b = 0;
        bool operator==(const EdgeKey& other) const { return a == other.a && b == other.b; }
    };

    struct EdgeKeyHash {
        size_t operator()(const EdgeKey& key) const
        {
            size_t seed = std::hash<size_t> {}(key.a);
            seed ^= std::hash<size_t> {}(key.b) + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
            return seed;
        }
    };

    struct EdgeRecord {
        size_t faceA = std::numeric_limits<size_t>::max();
        size_t faceB = std::numeric_limits<size_t>::max();
        size_t count = 0;
    };

    size_t findRoot(std::vector<size_t>& parent, size_t value)
    {
        while (parent[value] != value) {
            parent[value] = parent[parent[value]];
            value = parent[value];
        }
        return value;
    }

    void unite(std::vector<size_t>& parent, size_t a, size_t b)
    {
        a = findRoot(parent, a);
        b = findRoot(parent, b);
        if (a == b)
            return;
        if (a < b)
            parent[b] = a;
        else
            parent[a] = b;
    }

    struct SmoothingPartition {
        std::vector<int> groupOfFace;
        std::vector<AutoRemesher::Vector3> newell;
        std::vector<AutoRemesher::Vector3> unitNormals;
        size_t groupCount = 0;
        size_t hardEdgeCount = 0;
    };

    // Shared by hard-edge and face-weighted: an edge is a crease when its two
    // faces meet at >= featureDegrees, when it has more than two faces
    // (non-manifold cannot have one consistent shading fan), or when a face
    // normal is degenerate.  Face order fixes the deterministic 1-based ids.
    SmoothingPartition buildSmoothingPartition(
        std::span<const AutoRemesher::Vector3> vertices,
        std::span<const std::vector<size_t>> faces,
        double featureDegrees)
    {
        SmoothingPartition partition;
        const size_t faceCount = faces.size();
        if (0 == faceCount)
            return partition;

        partition.newell.resize(faceCount);
        partition.unitNormals.resize(faceCount);
        for (size_t f = 0; f < faceCount; ++f) {
            partition.newell[f] = faces[f].size() >= 3 ? newellNormal(vertices, faces[f]) : AutoRemesher::Vector3();
            const double length = partition.newell[f].length();
            if (length > 1e-30)
                partition.unitNormals[f] = partition.newell[f] * (1.0 / length);
        }

        std::unordered_map<EdgeKey, EdgeRecord, EdgeKeyHash> edges;
        edges.reserve(faceCount * 4);
        for (size_t f = 0; f < faceCount; ++f) {
            const auto& face = faces[f];
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t a = face[i];
                const size_t b = face[(i + 1) % face.size()];
                if (a == b)
                    continue;
                EdgeKey key { std::min(a, b), std::max(a, b) };
                EdgeRecord& record = edges[key];
                if (0 == record.count)
                    record.faceA = f;
                else if (1 == record.count)
                    record.faceB = f;
                ++record.count;
            }
        }

        std::vector<size_t> parent(faceCount);
        for (size_t f = 0; f < faceCount; ++f)
            parent[f] = f;
        for (const auto& entry : edges) {
            const EdgeRecord& record = entry.second;
            bool hard = false;
            if (record.count == 2 && record.faceA < faceCount && record.faceB < faceCount) {
                const double aLength = partition.unitNormals[record.faceA].length();
                const double bLength = partition.unitNormals[record.faceB].length();
                if (aLength > 0.5 && bLength > 0.5) {
                    const double cosine = std::clamp(
                        AutoRemesher::Vector3::dotProduct(partition.unitNormals[record.faceA], partition.unitNormals[record.faceB]), -1.0, 1.0);
                    const double degrees = std::acos(cosine) * (180.0 / std::numbers::pi);
                    hard = degrees >= featureDegrees;
                } else {
                    hard = true;
                }
            } else if (record.count > 2) {
                hard = true;
            }
            if (hard) {
                ++partition.hardEdgeCount;
                continue;
            }
            if (record.count == 2)
                unite(parent, record.faceA, record.faceB);
        }

        partition.groupOfFace.assign(faceCount, 0);
        std::unordered_map<size_t, int> groupOfRoot;
        int nextGroup = 1;
        for (size_t f = 0; f < faceCount; ++f) {
            const size_t root = findRoot(parent, f);
            auto found = groupOfRoot.find(root);
            if (found == groupOfRoot.end())
                found = groupOfRoot.emplace(root, nextGroup++).first;
            partition.groupOfFace[f] = found->second;
        }
        partition.groupCount = static_cast<size_t>(nextGroup - 1);
        return partition;
    }

} // namespace

bool parseNormalMode(std::string_view text, NormalMode* mode)
{
    if (nullptr == mode)
        return false;
    if (text == "smooth") {
        *mode = NormalMode::Smooth;
        return true;
    }
    if (text == "hard-edge") {
        *mode = NormalMode::HardEdge;
        return true;
    }
    if (text == "face-weighted") {
        *mode = NormalMode::FaceWeighted;
        return true;
    }
    return false;
}

std::vector<AutoRemesher::Vector3> computeFaceWeightedVertexNormals(
    std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> faces)
{
    std::vector<AutoRemesher::Vector3> normals(vertices.size());
    std::vector<double> areas(vertices.size(), 0.0);
    for (const auto& face : faces) {
        if (face.size() < 3)
            continue;
        const AutoRemesher::Vector3 newell = newellNormal(vertices, face);
        const double length = newell.length();
        if (!(length > 1e-30))
            continue;
        const AutoRemesher::Vector3 unit = newell * (1.0 / length);
        const double area = 0.5 * length;
        for (const size_t corner : face) {
            if (corner < normals.size()) {
                normals[corner] = normals[corner] + unit * area;
                areas[corner] += area;
            }
        }
    }
    for (size_t vertex = 0; vertex < normals.size(); ++vertex) {
        const double length = normals[vertex].length();
        if (length > 0.0)
            normals[vertex] = normals[vertex] * (1.0 / length);
        else if (areas[vertex] > 0.0)
            normals[vertex] = AutoRemesher::Vector3(0.0, 0.0, 1.0);
    }
    return normals;
}

NormalField computeNormalField(
    std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> faces,
    NormalMode mode,
    double featureDegrees)
{
    NormalField field;
    if (NormalMode::Smooth == mode) {
        field.vertexNormals = computeVertexNormals(vertices, faces);
        return field;
    }
    if (NormalMode::FaceWeighted == mode) {
        field.vertexNormals = computeFaceWeightedVertexNormals(vertices, faces);
        const SmoothingPartition partition = buildSmoothingPartition(vertices, faces, featureDegrees);
        field.faceSmoothingGroups = partition.groupOfFace;
        field.smoothingGroupCount = partition.groupCount;
        field.hardEdgeCount = partition.hardEdgeCount;
        return field;
    }
    // Smooth and hard-edge share the historical per-vertex channel: hard-edge
    // adds the corner split on top and never changes the legacy fallback.
    field.vertexNormals = computeVertexNormals(vertices, faces);

    const size_t faceCount = faces.size();
    field.faceCornerNormals.resize(faceCount);
    if (0 == faceCount)
        return field;
    const SmoothingPartition partition = buildSmoothingPartition(vertices, faces, featureDegrees);
    field.faceSmoothingGroups = partition.groupOfFace;
    field.smoothingGroupCount = partition.groupCount;
    field.hardEdgeCount = partition.hardEdgeCount;
    const std::vector<int>& groupOfFace = partition.groupOfFace;
    const std::vector<AutoRemesher::Vector3>& newell = partition.newell;
    const std::vector<AutoRemesher::Vector3>& unitNormals = partition.unitNormals;

    // For every (vertex, smoothing group) accumulate the Newell normals of the
    // faces in that group at that vertex.  A crease corner belongs to one group
    // only, so the two sides never bleed into each other.
    std::vector<std::vector<std::pair<int, AutoRemesher::Vector3>>> accumulators(vertices.size());
    for (size_t f = 0; f < faceCount; ++f) {
        const int group = groupOfFace[f];
        for (const size_t corner : faces[f]) {
            if (corner >= accumulators.size())
                continue;
            auto& entries = accumulators[corner];
            auto found = std::find_if(entries.begin(), entries.end(),
                [group](const std::pair<int, AutoRemesher::Vector3>& entry) { return entry.first == group; });
            if (found == entries.end())
                entries.emplace_back(group, newell[f]);
            else
                found->second = found->second + newell[f];
        }
    }

    for (size_t f = 0; f < faceCount; ++f) {
        const auto& face = faces[f];
        const int group = groupOfFace[f];
        auto& corners = field.faceCornerNormals[f];
        corners.resize(face.size());
        for (size_t c = 0; c < face.size(); ++c) {
            const size_t vertex = face[c];
            AutoRemesher::Vector3 normal;
            if (vertex < accumulators.size()) {
                for (const auto& entry : accumulators[vertex]) {
                    if (entry.first == group) {
                        normal = entry.second;
                        break;
                    }
                }
            }
            const double length = normal.length();
            if (length > 1e-30)
                corners[c] = normal * (1.0 / length);
            else if (unitNormals[f].length() > 0.5)
                corners[c] = unitNormals[f];
            else
                corners[c] = AutoRemesher::Vector3(0.0, 0.0, 1.0);
        }
    }
    return field;
}

} // namespace cli
