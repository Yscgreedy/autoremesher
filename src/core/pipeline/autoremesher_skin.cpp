#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/SkinTransfer>
#include <core/pipeline/autoremesher_impl.h>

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
    m_impl->result.remeshedVertexJoints.clear();
    m_impl->result.remeshedVertexWeights.clear();
    m_impl->result.remeshedVertexJoints2.clear();
    m_impl->result.remeshedVertexWeights2.clear();
    m_impl->result.remeshedVertexSourceHits.clear();
    m_impl->result.skinTransferStats = SkinTransferStats();
    if (!m_impl->postConfig.transferSkinning || !m_impl->input.skinningData.valid(m_impl->input.vertices.size())
        || m_impl->result.remeshedVertices.empty() || m_impl->result.remeshedQuads.empty()
        || m_impl->input.vertices.empty() || m_impl->input.triangles.empty())
        return;

    const std::vector<Vector3> targetNormals = areaWeightedNormals(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads);
    std::vector<int> targetMaterials;
    if (!m_impl->result.remeshedFaceMaterialIds.empty() && m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size()) {
        targetMaterials.assign(m_impl->result.remeshedVertices.size(), -1);
        for (size_t face = 0; face < m_impl->result.remeshedQuads.size(); ++face) {
            for (const size_t vertex : m_impl->result.remeshedQuads[face]) {
                if (vertex < targetMaterials.size() && targetMaterials[vertex] < 0)
                    targetMaterials[vertex] = m_impl->result.remeshedFaceMaterialIds[face];
            }
        }
    }

    const std::vector<int>* sourceMaterials = nullptr;
    if (m_impl->input.skinningFaceMaterials.size() == m_impl->input.triangles.size())
        sourceMaterials = &m_impl->input.skinningFaceMaterials;
    else if (m_impl->input.faceMaterialIds.size() == m_impl->input.triangles.size())
        sourceMaterials = &m_impl->input.faceMaterialIds;

    SkinTransferOptions options;
    options.maxInfluences = m_impl->postConfig.maximumBoneInfluences;
    const SkinTransferIndex* sharedSkinIndex = (m_impl->input.sharedPreprocess && m_impl->input.sharedPreprocess->skinIndex
                                                   && m_impl->input.sharedPreprocess->sourceVertexCount == m_impl->input.vertices.size()
                                                   && m_impl->input.sharedPreprocess->sourceTriangleCount == m_impl->input.triangles.size())
        ? m_impl->input.sharedPreprocess->skinIndex.get()
        : nullptr;
    SkinTransferResult result = SkinTransfer::transfer(m_impl->input.vertices, m_impl->input.triangles,
        sourceMaterials, m_impl->input.skinningData, m_impl->result.remeshedVertices, targetNormals,
        &m_impl->result.remeshedQuads, targetMaterials.empty() ? nullptr : &targetMaterials, options,
        sharedSkinIndex);
    m_impl->result.skinTransferStats = result.stats;
    m_impl->result.remeshedVertexSourceHits = std::move(result.sourceHits);
    if (!result.valid)
        return;

    // Mirror-half repair, only for a single-sided source.  When the source is
    // already symmetric the spatial transfer lands on the correct side by
    // itself, and swapping again would move every weight to the wrong bone.
    if ((0 == m_impl->postConfig.symmetryMode || 4 == m_impl->postConfig.symmetryMode) && m_impl->postConfig.symmetryAxis >= 1 && m_impl->postConfig.symmetryAxis <= 3
        && (!m_impl->input.skinningData.jointNames.empty() || !m_impl->input.skinningData.jointPositions.empty())) {
        const int axis = m_impl->postConfig.symmetryAxis - 1;
        const double plane = m_impl->result.symmetryStats.plane;
        Vector3 minimum = m_impl->input.vertices[0];
        Vector3 maximum = m_impl->input.vertices[0];
        for (const Vector3& vertex : m_impl->input.vertices) {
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
            if (!m_impl->input.skinningData.jointPositions.empty()) {
                Vector3 jointMinimum = m_impl->input.skinningData.jointPositions[0];
                Vector3 jointMaximum = jointMinimum;
                for (const Vector3& position : m_impl->input.skinningData.jointPositions) {
                    for (int i = 0; i < 3; ++i) {
                        jointMinimum[i] = std::min(jointMinimum[i], position[i]);
                        jointMaximum[i] = std::max(jointMaximum[i], position[i]);
                    }
                }
                jointDiagonal = (jointMaximum - jointMinimum).length();
            }
            std::vector<std::pair<int, int>> pairs;
            buildMirrorJointPairs(m_impl->input.skinningData.jointNames, m_impl->input.skinningData.jointPositions,
                m_impl->postConfig.symmetryAxis, plane, 1e-3 * std::max(jointDiagonal, 1e-12), &pairs);
            if (!pairs.empty()) {
                std::map<int, int> swap;
                for (const auto& [leftJoint, rightJoint] : pairs) {
                    swap[leftJoint] = rightJoint;
                    swap[rightJoint] = leftJoint;
                }
                for (size_t vertex = 0; vertex < m_impl->result.remeshedVertices.size(); ++vertex) {
                    const double coordinate = m_impl->result.remeshedVertices[vertex][axis];
                    const bool mirroredSide = positiveOnly ? (coordinate < plane - epsilon)
                                                           : (coordinate > plane + epsilon);
                    if (!mirroredSide)
                        continue;
                    for (int slot = 0; slot < 4; ++slot) {
                        if (const auto found = swap.find(result.joints[vertex][static_cast<size_t>(slot)]);
                            found != swap.end())
                            result.joints[vertex][static_cast<size_t>(slot)] = found->second;
                        // The second set names the same rig, so a vertex whose
                        // fifth influence is Arm_L needs the same swap as its
                        // first four; missing it splits one vertex across both
                        // sides of the mirror.
                        if (vertex < result.joints2.size()) {
                            const auto foundSecond = swap.find(result.joints2[vertex][static_cast<size_t>(slot)]);
                            if (foundSecond != swap.end())
                                result.joints2[vertex][static_cast<size_t>(slot)] = foundSecond->second;
                        }
                    }
                }
            }
        }
    }

    m_impl->result.remeshedVertexJoints = std::move(result.joints);
    m_impl->result.remeshedVertexWeights = std::move(result.weights);
    m_impl->result.remeshedVertexJoints2 = std::move(result.joints2);
    m_impl->result.remeshedVertexWeights2 = std::move(result.weights2);
}

} // namespace AutoRemesher
