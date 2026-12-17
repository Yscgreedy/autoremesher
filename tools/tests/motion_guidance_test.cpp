#include <AutoRemesher/MotionGuidance>
#include <AutoRemesher/SurfaceMesh>

#include <cstddef>
#include <iostream>
#include <string>
#include <vector>

namespace {

using AutoRemesher::MotionGuidance;
using AutoRemesher::MotionGuidanceFields;
using AutoRemesher::SkinningData;
using AutoRemesher::SurfaceMesh;
using AutoRemesher::UsageIntent;

int failures = 0;

void check(bool ok, const std::string& label)
{
    if (!ok) {
        std::cerr << "FAIL: " << label << '\n';
        ++failures;
    }
}

SkinningData skinFor(const SurfaceMesh& mesh)
{
    SkinningData skin;
    skin.boneDirections = { { 1, 0, 0 }, { 0, 1, 0 } };
    skin.vertexJoints.assign(mesh.vertexCount(), { 0, 1, -1, -1 });
    skin.vertexWeights.assign(mesh.vertexCount(), { 0.5, 0.5, 0, 0 });
    return skin;
}

bool sameCue(const MotionGuidanceFields& a, const MotionGuidanceFields& b, size_t f)
{
    return a.guideWeights.at(f) == b.guideWeights.at(f)
        && (a.guideDirections.at(f) - b.guideDirections.at(f)).lengthSquared() == 0.0;
}

void checkAxes(const SurfaceMesh& mesh)
{
    const auto unnamed = skinFor(mesh);
    const auto original = MotionGuidance::compute(mesh, UsageIntent::RiggedDeform, &unnamed);
    auto limbOnly = unnamed;
    limbOnly.boneDirections[1] = {};
    const auto expected = MotionGuidance::compute(mesh, UsageIntent::RiggedDeform, &limbOnly);
    check(!sameCue(original, expected, 0) && expected.guideWeights[0] > 0, "fixture separates limb and blended cues");

    auto named = unnamed;
    for (const auto* label : { "Skirt", "LeftCapeTip", "DEF-cloth_02", "rig:SKIRT.L", "rig|Cape01" }) {
        named.jointNames = { "LeftArm", label };
        const auto fields = MotionGuidance::compute(mesh, UsageIntent::RiggedDeform, &named);
        for (size_t f = 0; f < mesh.faceCount(); ++f)
            check(sameCue(fields, expected, f), label);
        check(fields.faceDensityMultipliers == original.faceDensityMultipliers
                && fields.vertexSingularityPenalty == original.vertexSingularityPenalty,
            "garment classification must not change bend zones");
    }
    for (const auto* label : { "", "Bone.001", "Elbow", "Landscape", "Skirted", "Clothing", "Cape:Spine", "Cloth|Head" }) {
        named.jointNames = { "LeftArm", label };
        const auto fields = MotionGuidance::compute(mesh, UsageIntent::RiggedDeform, &named);
        for (size_t f = 0; f < mesh.faceCount(); ++f)
            check(sameCue(fields, original, f), label);
    }
    named.jointNames = { "Cape" };
    const auto incomplete = MotionGuidance::compute(mesh, UsageIntent::RiggedDeform, &named);
    check(sameCue(incomplete, original, 0), "ignore incomplete joint metadata");
    named.jointNames = { "Cape", "Skirt" };
    const auto garment = MotionGuidance::compute(mesh, UsageIntent::RiggedDeform, &named);
    check(garment.guideWeights.at(0) == 0, "no rigid cue on a garment-only face");
    check(named.vertexWeights == unnamed.vertexWeights && named.vertexJoints == unnamed.vertexJoints,
        "skinning preserved");
}

void checkIntentScope(const SurfaceMesh& mesh)
{
    const auto unnamed = skinFor(mesh);
    auto named = unnamed;
    named.jointNames = { "LeftArm", "Cape" };
    for (auto intent : { UsageIntent::Default, UsageIntent::StaticDetail, UsageIntent::ClothSim }) {
        const auto before = MotionGuidance::compute(mesh, intent, &unnamed);
        const auto after = MotionGuidance::compute(mesh, intent, &named);
        for (size_t f = 0; f < mesh.faceCount(); ++f)
            check(sameCue(before, after, f), "non-rigged intent");
    }

    const std::vector<UsageIntent> intents {
        UsageIntent::RiggedDeform, UsageIntent::Default, UsageIntent::ClothSim, UsageIntent::StaticDetail
    };
    const AutoRemesher::MotionGuidanceOptions options { .faceIntents = &intents };
    auto limbOnly = unnamed;
    limbOnly.boneDirections[1] = {};
    const auto before = MotionGuidance::compute(mesh, UsageIntent::Default, &unnamed, options);
    const auto after = MotionGuidance::compute(mesh, UsageIntent::Default, &named, options);
    const auto filtered = MotionGuidance::compute(mesh, UsageIntent::Default, &limbOnly, options);
    check(sameCue(after, filtered, 0) && !sameCue(after, before, 0), "rigged override receives the filtered axis");
    for (size_t f = 1; f < mesh.faceCount(); ++f)
        check(sameCue(after, before, f), "adjacent non-rigged face keeps its own axis");
}

}

int main()
{
    const SurfaceMesh mesh({ { 0, 0, 0 }, { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } },
        { { 0, 2, 1 }, { 0, 1, 3 }, { 1, 2, 3 }, { 2, 0, 3 } });
    checkAxes(mesh);
    checkIntentScope(mesh);
    return failures == 0 ? 0 : 1;
}
