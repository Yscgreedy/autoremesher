#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/SkinTransfer>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <vector>

namespace AutoRemesher {

namespace {

    // Area-weighted vertex normals of the target mesh.  SkinTransfer gates a
    // candidate face by the target normal, and the CLI's own normal array is not
    // available inside the pipeline, so the transfer computes its own instead of
    // comparing against a second, slightly different set.
    std::vector<Vector3> areaWeightedNormals(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces)
    {
        std::vector<Vector3> normals(vertices.size(), Vector3(0.0, 0.0, 0.0));
        for (const std::vector<size_t>& face : faces) {
            if (face.size() < 3)
                continue;
            for (size_t i = 1; i + 1 < face.size(); ++i) {
                const size_t a = face[0];
                const size_t b = face[i];
                const size_t c = face[i + 1];
                if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size())
                    continue;
                const Vector3 cross = Vector3::crossProduct(vertices[b] - vertices[a], vertices[c] - vertices[a]);
                normals[a] = normals[a] + cross;
                normals[b] = normals[b] + cross;
                normals[c] = normals[c] + cross;
            }
        }
        for (Vector3& normal : normals) {
            if (normal.lengthSquared() > 1e-24)
                normal = normal.normalized();
            else
                normal = Vector3(0.0, 1.0, 0.0);
        }
        return normals;
    }

} // namespace

void AutoRemesher::applySkinTransfer()
{
    m_remeshedVertexJoints.clear();
    m_remeshedVertexWeights.clear();
    m_remeshedVertexSourceHits.clear();
    m_skinTransferStats = SkinTransferStats();
    if (m_remeshedVertices.empty() || m_remeshedQuads.empty()
        || m_vertices.empty() || m_triangles.empty())
        return;

    const std::vector<Vector3> targetNormals = areaWeightedNormals(m_remeshedVertices, m_remeshedQuads);
    std::vector<int> targetMaterials;
    if (!m_remeshedFaceMaterialIds.empty() && m_remeshedFaceMaterialIds.size() == m_remeshedQuads.size()) {
        targetMaterials.assign(m_remeshedVertices.size(), -1);
        for (size_t face = 0; face < m_remeshedQuads.size(); ++face) {
            for (const size_t vertex : m_remeshedQuads[face]) {
                if (vertex < targetMaterials.size() && targetMaterials[vertex] < 0)
                    targetMaterials[vertex] = m_remeshedFaceMaterialIds[face];
            }
        }
    }

    const std::vector<int>* sourceMaterials = nullptr;
    if (m_skinningFaceMaterials.size() == m_triangles.size())
        sourceMaterials = &m_skinningFaceMaterials;
    else if (m_faceMaterialIds.size() == m_triangles.size())
        sourceMaterials = &m_faceMaterialIds;

    SkinTransferOptions options;
    const SkinTransferIndex* sharedSkinIndex = (m_sharedPreprocess && m_sharedPreprocess->skinIndex
                                                   && m_sharedPreprocess->sourceVertexCount == m_vertices.size()
                                                   && m_sharedPreprocess->sourceTriangleCount == m_triangles.size())
        ? m_sharedPreprocess->skinIndex.get()
        : nullptr;
    SkinTransferResult result = SkinTransfer::transfer(m_vertices, m_triangles,
        sourceMaterials, m_skinningData, m_remeshedVertices, targetNormals,
        &m_remeshedQuads, targetMaterials.empty() ? nullptr : &targetMaterials, options,
        sharedSkinIndex);
    m_skinTransferStats = result.stats;
    m_remeshedVertexSourceHits = std::move(result.sourceHits);
    if (!result.valid)
        return;

    // Mirror-half repair, only for a single-sided source.  When the source is
    // already symmetric the spatial transfer lands on the correct side by
    // itself, and swapping again would move every weight to the wrong bone.
    if ((0 == m_symmetryMode || 4 == m_symmetryMode) && m_symmetryAxis >= 1 && m_symmetryAxis <= 3
        && (!m_skinningData.jointNames.empty() || !m_skinningData.jointPositions.empty())) {
        const int axis = m_symmetryAxis - 1;
        const double plane = m_symmetryStats.plane;
        Vector3 minimum = m_vertices[0];
        Vector3 maximum = m_vertices[0];
        for (const Vector3& vertex : m_vertices) {
            for (int i = 0; i < 3; ++i) {
                minimum[i] = std::min(minimum[i], vertex[i]);
                maximum[i] = std::max(maximum[i], vertex[i]);
            }
        }
        const double diagonal = (maximum - minimum).length();
        const double epsilon = 1e-6 * std::max(diagonal, 1e-12);
        const bool positiveOnly = minimum[axis] >= plane - epsilon;
        const bool negativeOnly = maximum[axis] <= plane + epsilon;
        if (positiveOnly != negativeOnly) {
            double jointDiagonal = 0.0;
            if (!m_skinningData.jointPositions.empty()) {
                Vector3 jointMinimum = m_skinningData.jointPositions[0];
                Vector3 jointMaximum = jointMinimum;
                for (const Vector3& position : m_skinningData.jointPositions) {
                    for (int i = 0; i < 3; ++i) {
                        jointMinimum[i] = std::min(jointMinimum[i], position[i]);
                        jointMaximum[i] = std::max(jointMaximum[i], position[i]);
                    }
                }
                jointDiagonal = (jointMaximum - jointMinimum).length();
            }
            std::vector<std::pair<int, int>> pairs;
            buildMirrorJointPairs(m_skinningData.jointNames, m_skinningData.jointPositions,
                m_symmetryAxis, plane, 1e-3 * std::max(jointDiagonal, 1e-12), &pairs);
            if (!pairs.empty()) {
                std::map<int, int> swap;
                for (const std::pair<int, int>& pair : pairs) {
                    swap[pair.first] = pair.second;
                    swap[pair.second] = pair.first;
                }
                for (size_t vertex = 0; vertex < m_remeshedVertices.size(); ++vertex) {
                    const double coordinate = m_remeshedVertices[vertex][axis];
                    const bool mirroredSide = positiveOnly ? (coordinate < plane - epsilon)
                                                           : (coordinate > plane + epsilon);
                    if (!mirroredSide)
                        continue;
                    for (int slot = 0; slot < 4; ++slot) {
                        const auto found = swap.find(result.joints[vertex][static_cast<size_t>(slot)]);
                        if (found != swap.end())
                            result.joints[vertex][static_cast<size_t>(slot)] = found->second;
                    }
                }
            }
        }
    }

    m_remeshedVertexJoints = std::move(result.joints);
    m_remeshedVertexWeights = std::move(result.weights);
}

} // namespace AutoRemesher
