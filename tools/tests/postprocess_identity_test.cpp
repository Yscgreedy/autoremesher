/*
 * Focused regression for post-process "already applied" state: every setting and
 * input the destructive post-process reads must invalidate the cached result.
 */
#include <AutoRemesher/AutoRemesher>

#include <algorithm>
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
    // Force the destructive fit to move vertices: a second pass on an
    // already-finished cage must not be hidden by a stationary fixture.
    remesher.setSubdLimitFit(true);
    remesher.setSubdLimitFitIterations(1);
    remesher.setSharpEdgeDegrees(179.0);
    if (!prepareRemesher(remesher, true))
        return;
    check(remesher.remeshedFaceGroupIds().empty(), "no face groups before the setter is called");

    check(remesher.subdLimitFitStats().movedVertices > 0, "fixture exercises the destructive limit fit");
    const auto cage = remesher.remeshedVertices();
    const auto quads = remesher.remeshedQuads();
    const auto faceUvs = remesher.remeshedFaceUvs();
    const auto vertexUvs = remesher.remeshedVertexUvs();
    const auto sameUvs = [](const auto& before, const auto& after) {
        return std::equal(before.begin(), before.end(), after.begin(), after.end(),
            [](const auto& a, const auto& b) { return a.x() == b.x() && a.y() == b.y(); });
    };
    const auto finalizeWithoutGeometryChange = [&](const char* message) {
        check(remesher.finalizePostProcess(), message);
        const auto& after = remesher.remeshedVertices();
        bool unchanged = cage.size() == after.size();
        for (size_t i = 0; unchanged && i < cage.size(); ++i)
            for (size_t k = 0; k < 3; ++k)
                unchanged = unchanged && cage[i][k] == after[i][k];
        check(unchanged && remesher.remeshedQuads() == quads, "metadata leaves vertex coordinates and faces unchanged");
        const auto& currentUvs = remesher.remeshedFaceUvs();
        check(sameUvs(vertexUvs, remesher.remeshedVertexUvs())
                && std::equal(faceUvs.begin(), faceUvs.end(), currentUvs.begin(), currentUvs.end(), sameUvs),
            "metadata leaves UVs unchanged");
    };

    const size_t triangleCount = remesher.inputTriangles().size();
    std::vector<int> groups(triangleCount, 0);
    for (size_t i = 0; i < triangleCount; ++i)
        groups[i] = (i % 2 == 0) ? 0 : 1;
    remesher.setFaceGroupIds(groups);
    finalizeWithoutGeometryChange("finalize after faceGroupIds change");
    check(!remesher.remeshedFaceGroupIds().empty()
            && remesher.remeshedFaceGroupIds().size() == remesher.remeshedQuads().size(),
        "faceGroupIds set after remesh is mapped onto the finished cage");

    const auto mappedGroups = remesher.remeshedFaceGroupIds();
    const size_t vertexCount = remesher.inputVertices().size();
    SkinningData skinning;
    skinning.boneDirections.push_back(Vector3(0.0, 0.0, 1.0));
    skinning.vertexJoints.assign(vertexCount, std::array<int, 4> { 0, 0, 0, 0 });
    skinning.vertexWeights.assign(vertexCount, std::array<double, 4> { 1.0, 0.0, 0.0, 0.0 });
    remesher.setSkinningData(skinning);
    finalizeWithoutGeometryChange("finalize after skinning input change");
    check(!remesher.remeshedVertexJoints().empty()
            && remesher.remeshedVertexJoints().size() == remesher.remeshedVertices().size(),
        "skinning data set after remesh is transferred onto the finished cage");
    check(!remesher.remeshedVertexSourceHits().empty(), "transfer records source hits");

    check(remesher.remeshedFaceGroupIds() == mappedGroups, "skin update preserves mapped groups");
    const auto joints = remesher.remeshedVertexJoints();
    const auto weights = remesher.remeshedVertexWeights();
    remesher.setFaceGroupIds(std::vector<int>(triangleCount, 3));
    finalizeWithoutGeometryChange("finalize after replacing groups");
    check(remesher.remeshedVertexJoints() == joints && remesher.remeshedVertexWeights() == weights,
        "group update preserves mapped skin");

    remesher.setMaximumBoneInfluences(2);
    finalizeWithoutGeometryChange("finalize after skinning option change");
    remesher.setSkinningData({});
    finalizeWithoutGeometryChange("finalize after removing skinning data");
    check(remesher.remeshedVertexJoints().empty() && remesher.remeshedVertexWeights().empty()
            && remesher.remeshedVertexSourceHits().empty(),
        "removing skinning clears weights and source hits");
    remesher.setSkinningData(skinning);
    finalizeWithoutGeometryChange("finalize after restoring skinning");
    check(!remesher.remeshedVertexSourceHits().empty(), "restored skinning restores source hits");
    remesher.setTransferSkinning(false);
    remesher.setFaceGroupIds({});
    finalizeWithoutGeometryChange("finalize after disabling transfer and clearing groups");
    check(remesher.remeshedFaceGroupIds().empty() && remesher.remeshedVertexSourceHits().empty(),
        "disabled transfer and cleared groups leave no stale metadata");

    remesher.setMeasureDeviation(true);
    finalizeWithoutGeometryChange("finalize after enabling deviation");
    check(remesher.deviationStats().samples > 0, "measurements refresh on the same geometry");
    finalizeWithoutGeometryChange("repeat finalize");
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
