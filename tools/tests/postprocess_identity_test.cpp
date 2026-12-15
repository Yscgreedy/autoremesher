/*
 * Focused regression for post-process "already applied" state: every setting and
 * input the destructive post-process reads must invalidate the cached result.
 */
#include <AutoRemesher/AutoRemesher>

#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

using AutoRemesher::SkinningData;
using AutoRemesher::Vector3;
using Remesher = AutoRemesher::AutoRemesher;

namespace {
int failures = 0;

void check(bool condition, const char* what)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

void makeSphere(std::vector<Vector3>& vertices, std::vector<std::vector<size_t>>& triangles)
{
    constexpr int rings = 6;
    constexpr int segments = 12;
    const double pi = 3.14159265358979323846;
    vertices.emplace_back(0.0, 0.0, 1.0);
    for (int ring = 1; ring < rings; ++ring) {
        const double phi = pi * ring / rings;
        for (int segment = 0; segment < segments; ++segment) {
            const double theta = 2.0 * pi * segment / segments;
            vertices.emplace_back(std::sin(phi) * std::cos(theta),
                std::sin(phi) * std::sin(theta), std::cos(phi));
        }
    }
    const size_t south = vertices.size();
    vertices.emplace_back(0.0, 0.0, -1.0);

    const auto ringVertex = [&](int ring, int segment) -> size_t {
        const int wrapped = ((segment % segments) + segments) % segments;
        return 1 + static_cast<size_t>(ring - 1) * segments + static_cast<size_t>(wrapped);
    };
    for (int segment = 0; segment < segments; ++segment)
        triangles.push_back({ 0, ringVertex(1, segment + 1), ringVertex(1, segment) });
    for (int ring = 1; ring < rings - 1; ++ring) {
        for (int segment = 0; segment < segments; ++segment) {
            const size_t first = ringVertex(ring, segment);
            const size_t second = ringVertex(ring, segment + 1);
            const size_t third = ringVertex(ring + 1, segment + 1);
            const size_t fourth = ringVertex(ring + 1, segment);
            triangles.push_back({ first, second, third });
            triangles.push_back({ first, third, fourth });
        }
    }
    for (int segment = 0; segment < segments; ++segment)
        triangles.push_back({ south, ringVertex(rings - 1, segment), ringVertex(rings - 1, segment + 1) });
}

bool prepareRemesher(Remesher& remesher, bool transferSkinning)
{
    remesher.setTargetTriangleCount(200);
    remesher.setTransferSkinning(transferSkinning);
    if (!remesher.remesh()) {
        check(false, "sphere remesh succeeds");
        return false;
    }
    return true;
}

void testBoneInfluencesInvalidateAppliedState(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
{
    Remesher remesher(vertices, triangles);
    if (!prepareRemesher(remesher, false))
        return;
    const unsigned long long four = remesher.appliedPostProcessFingerprint();
    remesher.setMaximumBoneInfluences(2);
    check(remesher.finalizePostProcess(), "finalize after 4 -> 2 influences");
    const unsigned long long two = remesher.appliedPostProcessFingerprint();
    check(two != four, "4 -> 2 maximumBoneInfluences changes the post-process identity");
    remesher.setMaximumBoneInfluences(3);
    check(remesher.finalizePostProcess(), "finalize after 2 -> 3 influences");
    const unsigned long long three = remesher.appliedPostProcessFingerprint();
    check(three != two, "2 -> 3 maximumBoneInfluences changes the post-process identity");
    check(remesher.finalizePostProcess(), "unchanged repeat finalize succeeds");
    check(remesher.appliedPostProcessFingerprint() == three, "unchanged repeat keeps the identity");
}

void testSubdLimitFitSettingsInvalidateAppliedState(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
{
    Remesher remesher(vertices, triangles);
    if (!prepareRemesher(remesher, false))
        return;
    const unsigned long long off = remesher.appliedPostProcessFingerprint();
    remesher.setSubdLimitFit(true);
    check(remesher.finalizePostProcess(), "finalize after enabling subd limit fit");
    const unsigned long long on = remesher.appliedPostProcessFingerprint();
    check(on != off, "enabling subdLimitFit changes the post-process identity");
    remesher.setSubdLimitFitIterations(2);
    check(remesher.finalizePostProcess(), "finalize after subd iterations change");
    const unsigned long long iterations2 = remesher.appliedPostProcessFingerprint();
    check(iterations2 != on, "subdLimitFitIterations changes the post-process identity");
    remesher.setSubdLimitFitDamping(0.5);
    check(remesher.finalizePostProcess(), "finalize after subd damping change");
    const unsigned long long damping = remesher.appliedPostProcessFingerprint();
    check(damping != iterations2, "subdLimitFitDamping changes the post-process identity");
    remesher.setSubdLimitFit(false);
    check(remesher.finalizePostProcess(), "finalize after disabling subd limit fit");
    check(remesher.appliedPostProcessFingerprint() != damping,
        "disabling subdLimitFit changes the post-process identity");
}

void testInputChangesInvalidateAppliedState(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
{
    Remesher remesher(vertices, triangles);
    if (!prepareRemesher(remesher, true))
        return;
    check(remesher.remeshedFaceGroupIds().empty(), "no face groups before the setter is called");

    const size_t triangleCount = remesher.inputTriangles().size();
    std::vector<int> groups(triangleCount, 0);
    for (size_t i = 0; i < triangleCount; ++i)
        groups[i] = (i % 2 == 0) ? 0 : 1;
    remesher.setFaceGroupIds(groups);
    check(remesher.finalizePostProcess(), "finalize after faceGroupIds change");
    check(!remesher.remeshedFaceGroupIds().empty()
            && remesher.remeshedFaceGroupIds().size() == remesher.remeshedQuads().size(),
        "faceGroupIds set after remesh is mapped by the re-run post-process");

    const size_t vertexCount = remesher.inputVertices().size();
    SkinningData skinning;
    skinning.boneDirections.push_back(Vector3(0.0, 0.0, 1.0));
    skinning.vertexJoints.assign(vertexCount, std::array<int, 4> { 0, 0, 0, 0 });
    skinning.vertexWeights.assign(vertexCount, std::array<double, 4> { 1.0, 0.0, 0.0, 0.0 });
    remesher.setSkinningData(skinning);
    check(remesher.finalizePostProcess(), "finalize after skinning input change");
    check(!remesher.remeshedVertexJoints().empty()
            && remesher.remeshedVertexJoints().size() == remesher.remeshedVertices().size(),
        "skinning data set after remesh is transferred by the re-run post-process");
}
}

int main()
{
    std::vector<Vector3> vertices;
    std::vector<std::vector<size_t>> triangles;
    makeSphere(vertices, triangles);
    testBoneInfluencesInvalidateAppliedState(vertices, triangles);
    testSubdLimitFitSettingsInvalidateAppliedState(vertices, triangles);
    testInputChangesInvalidateAppliedState(vertices, triangles);
    if (failures != 0) {
        std::fprintf(stderr, "%d post-process identity check(s) failed\n", failures);
        return 1;
    }
    std::printf("post-process identity: all checks passed\n");
    return 0;
}
