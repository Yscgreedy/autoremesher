#include "cli_internal.h"

#include "cli_gltf_scene.h"

#include <AutoRemesher/TangentSpace>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <sstream>

namespace cli {

namespace {

    AutoRemesher::UsageIntent usageIntentOf(const Options& options)
    {
        if (options.intent == "static-detail")
            return AutoRemesher::UsageIntent::StaticDetail;
        if (options.intent == "rigged-deform")
            return AutoRemesher::UsageIntent::RiggedDeform;
        if (options.intent == "cloth-sim")
            return AutoRemesher::UsageIntent::ClothSim;
        return AutoRemesher::UsageIntent::Default;
    }

    void configure(AutoRemesher::AutoRemesher* remesher, const Options& options, size_t quads,
        const std::vector<int>& faceMaterialIds, const AutoRemesher::SkinningData& skinning,
        bool transferSkinning)
    {
        remesher->setTargetTriangleCount(quads * 2);
        remesher->setScaling(options.edgeScaling);
        remesher->setGradientAdaptivity(options.adaptivity);
        remesher->setAnisotropy(options.anisotropy);
        remesher->setSharpEdgeDegrees(options.sharpEdgeDegrees);
        remesher->setSmoothNormalDegrees(options.smoothNormalDegrees);
        remesher->setUsageIntent(usageIntentOf(options));
        remesher->setExactTargetQuads(options.exactTargetQuads);
        remesher->setRelativePositionTolerance(options.relativeTolerance);
        remesher->setIslandAreaFraction(options.keepIslandFraction);
        remesher->setWeldPatches(options.weldPatches);
        // An absent flag keeps the pipeline default (the same rule main.cpp
        // follows); only an explicitly named knob is forwarded.
        if (options.gradedHolesSet)
            remesher->setGradedHoleFilling(options.gradedHoles);
        if (options.sealClosedInputHolesSet)
            remesher->setSealClosedInputHoles(options.sealClosedInputHoles);
        remesher->setLocalRemesh(options.localRemesh);
        remesher->setProjectedHoleCaps(options.projectedCaps);
        remesher->setCleanDegenerate(options.cleanDegenerate);
        remesher->setMaximumAspect(options.maxAspect);
        remesher->setCoverAttempts(options.coverAttempts);
        remesher->setCurlMode(options.curlMode);
        remesher->setExportUvs(options.writeUvs);
        remesher->setUvPacking(options.uvPacking && options.uvMode != "vertex");
        remesher->setUvPackItemFaces(options.uvPackItemFaces);
        if (options.uvMarginSet)
            remesher->setUvPackMargin(options.uvMargin > 0.0 ? -20.0 * options.uvMargin : options.uvMargin);
        remesher->setUvPackRepairAttempts(options.uvPackRepairs);
        remesher->setUvSplitSelfOverlap(options.uvSplitSelfOverlap);
        remesher->setUvOverlapTarget(options.uvOverlapTarget);
        remesher->setUvPackByMaterial(options.uvPackByMaterial);
        remesher->setUvPaddingPixels(options.uvPaddingPx);
        remesher->setBakeResolution(options.bakeResolution);
        remesher->setUvRelaxIterations(options.uvRelax);
        if (!faceMaterialIds.empty())
            remesher->setFaceMaterialIds(faceMaterialIds);
        if (!faceMaterialIds.empty())
            remesher->setSkinningFaceMaterials(faceMaterialIds);
        if (skinning.valid(0) || !skinning.vertexJoints.empty())
            remesher->setSkinningData(skinning);
        remesher->setTransferSkinning(transferSkinning);
        if (options.symmetryAxis > 0) {
            remesher->setSymmetryAxis(options.symmetryAxis);
            remesher->setSymmetryMode(options.symmetryMode == "check" ? 1
                                                                      : (options.symmetryMode == "snap" ? 2 : 0));
            remesher->setSymmetryTolerance(options.symmetryTolerance);
            if (options.symmetryPlaneSet)
                remesher->setSymmetryPlane(options.symmetryPlane);
            remesher->setSymmetryKeepPositive(options.symmetryKeepPositive);
        }
        remesher->setMeasureDeviation(false);
        remesher->setTwistRelaxIterations(options.twistRelax);
        remesher->setTwistRelaxStrength(options.twistRelaxStrength);
        remesher->setMeasureFlow(options.measureFlow);
        remesher->setFeatureDegrees(options.featureDegrees);
    }

}

int runMultiMesh(const Options& options, GltfScene* scene, const std::string& outputPath)
{
    if (nullptr == scene || scene->targets.size() < 2) {
        fprintf(stderr, "error: multi-mesh needs a scene with at least two mesh nodes\n");
        return 1;
    }
    if (options.bakeTextures)
        emitWarning(options, "multi_mesh_bake_skipped",
            "--bake-textures is not wired into the multi-mesh path yet; the meshes are remeshed without baked textures (not a failure)", 0);

    // Several nodes may draw the same mesh (a prop that shares the body
    // geometry).  Remeshing it once per node would let the later pass overwrite
    // the earlier one, and when the two nodes disagree about having a skin the
    // result is a node.skin pointing at primitives with no JOINTS_0 - invalid
    // glTF.  Walk unique meshes instead, and let the node that binds a skin
    // stand for the mesh.
    const JsonValue* nodes = scene->json.find("nodes");
    const auto nodeSkin = [nodes](int node) -> int {
        if (nullptr == nodes || !nodes->isArray() || node < 0 || static_cast<size_t>(node) >= nodes->size())
            return -1;
        const JsonValue* skin = nodes->at(static_cast<size_t>(node)).find("skin");
        return (nullptr != skin && skin->isNumber()) ? static_cast<int>(skin->asInt(-1)) : -1;
    };
    std::vector<size_t> uniqueTargets;
    std::map<size_t, size_t> targetOfMesh;
    size_t skippedByMinimum = 0;
    for (size_t targetIndex = 0; targetIndex < scene->targets.size(); ++targetIndex) {
        const GltfMeshTarget& target = scene->targets[targetIndex];
        if (options.minRemeshFaces > 0 && target.triangleCount < options.minRemeshFaces) {
            ++skippedByMinimum;
            continue;
        }
        const auto found = targetOfMesh.find(target.mesh);
        if (found == targetOfMesh.end()) {
            targetOfMesh.emplace(target.mesh, uniqueTargets.size());
            uniqueTargets.push_back(targetIndex);
            continue;
        }
        const size_t representative = uniqueTargets[found->second];
        if (nodeSkin(scene->targets[representative].node) < 0 && nodeSkin(target.node) >= 0)
            uniqueTargets[found->second] = targetIndex;
    }
    if (uniqueTargets.empty())
        return 1;

    // The budget is split over the meshes that are actually remeshed: counting
    // the nodes --min-remesh-faces skipped would hand out less than requested.
    size_t totalTriangles = 0;
    for (const size_t targetIndex : uniqueTargets)
        totalTriangles += scene->targets[targetIndex].triangleCount;
    if (0 == totalTriangles)
        return 1;

    size_t totalQuads = 0;
    size_t remeshedMeshes = 0;
    size_t passedThrough = 0;
    double maxWeightError = 0.0;
    std::ostringstream human;
    // Each pass patches the in-memory document and serialises it again; the
    // rename at the end is what makes the result visible, so a failure in the
    // middle of the walk cannot leave a half-remeshed output file behind.
    const std::string stagingPath = outputPath + ".partial";
    for (const size_t targetIndex : uniqueTargets) {
        const GltfMeshTarget target = scene->targets[targetIndex];
        const double share = static_cast<double>(target.triangleCount) / static_cast<double>(totalTriangles);
        size_t budget = static_cast<size_t>(std::llround(static_cast<double>(options.targetQuads) * share));
        budget = std::max<size_t>(16, budget);
        budget = std::min(budget, options.targetQuads);

        std::string error;
        if (!importGltfMesh(scene, targetIndex, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
        AutoRemesher::AutoRemesher remesher(scene->vertices, scene->triangles);
        configure(&remesher, options, budget, scene->faceMaterialIds, scene->skinning,
            options.transferSkinning && scene->hasSkinning);
        if (!remesher.remesh()) {
            emitWarning(options, "multi_mesh_node_failed",
                "mesh node " + std::to_string(targetIndex) + " could not be remeshed and passes through: "
                    + remesher.lastError(),
                static_cast<long long>(target.node));
            ++passedThrough;
            continue;
        }
        size_t quads = 0;
        for (const std::vector<size_t>& face : remesher.remeshedQuads()) {
            if (4 == face.size())
                ++quads;
        }
        totalQuads += quads;
        ++remeshedMeshes;
        maxWeightError = std::max(maxWeightError, remesher.skinTransferStats().maximumNormalizationError);

        const std::vector<AutoRemesher::Vector3>& normals = computeVertexNormals(
            remesher.remeshedVertices(), remesher.remeshedQuads());
        const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = remesher.remeshedFaceUvs();
        const std::vector<AutoRemesher::Vector2>& vertexUvs = remesher.remeshedVertexUvs();
        GltfMeshOutput output;
        output.vertices = &remesher.remeshedVertices();
        output.faces = &remesher.remeshedQuads();
        output.vertexUvs = &vertexUvs;
        output.faceUvs = &faceUvs;
        output.normals = &normals;
        const std::vector<int>& materials = remesher.remeshedFaceMaterialIds();
        if (!scene->faceMaterialIds.empty() && materials.size() == remesher.remeshedQuads().size())
            output.faceMaterialIds = &materials;
        output.materialNames = &scene->materialNames;
        const std::vector<std::array<int, 4>>& joints = remesher.remeshedVertexJoints();
        const std::vector<std::array<double, 4>>& weights = remesher.remeshedVertexWeights();
        if (!joints.empty() && joints.size() == remesher.remeshedVertices().size()
            && weights.size() == joints.size()) {
            output.joints = &joints;
            output.weights = &weights;
        }
        std::vector<std::vector<std::array<double, 4>>> faceTangents;
        if (!faceUvs.empty() && !normals.empty()) {
            const auto cornerTangents = AutoRemesher::TangentSpace::computeFaceCorners(
                remesher.remeshedVertices(), remesher.remeshedQuads(), faceUvs, vertexUvs, normals);
            if (cornerTangents.size() == remesher.remeshedQuads().size()) {
                faceTangents.resize(cornerTangents.size());
                for (size_t face = 0; face < cornerTangents.size(); ++face) {
                    faceTangents[face].resize(cornerTangents[face].size());
                    for (size_t corner = 0; corner < cornerTangents[face].size(); ++corner) {
                        faceTangents[face][corner] = { { cornerTangents[face][corner].direction.x(),
                            cornerTangents[face][corner].direction.y(),
                            cornerTangents[face][corner].direction.z(),
                            cornerTangents[face][corner].handedness } };
                    }
                }
                output.faceTangents = &faceTangents;
            }
        }
        std::vector<std::array<float, 4>> transferredColors;
        std::vector<GltfMorphTarget> transferredMorphs;
        transferGltfVertexAttributes(*scene, remesher.remeshedVertices(), normals,
            remesher.remeshedQuads(),
            (!scene->faceMaterialIds.empty() && materials.size() == remesher.remeshedQuads().size()) ? &materials : nullptr,
            &remesher.remeshedVertexSourceHits(), &transferredColors, &transferredMorphs);
        if (!transferredColors.empty()) {
            output.vertexColors = &transferredColors;
            output.vertexColorComponents = scene->vertexColorComponents;
        }
        if (!transferredMorphs.empty())
            output.morphTargets = &transferredMorphs;
        output.uvMode = "corner";
        std::string uvMode;
        size_t uvCount = 0;
        if (!writeGltfScene(stagingPath, scene, output, &error, &uvMode, &uvCount)) {
            remove(stagingPath.c_str());
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
        human << "  mesh " << targetIndex << ": " << quads << " quads (budget " << budget << ")\n";
    }

    if (0 == remeshedMeshes) {
        // Nothing was replaced: the output is the input document unchanged, which
        // a byte copy expresses exactly (and keeps every node/skin/animation).
        std::ifstream source(options.input, std::ios::binary);
        std::ofstream destination(outputPath, std::ios::binary);
        if (!source || !destination) {
            fprintf(stderr, "error: failed to copy %s to %s\n", displayPath(options.input).c_str(),
                displayPath(outputPath).c_str());
            return 3;
        }
        destination << source.rdbuf();
    } else if (!replaceFile(stagingPath, outputPath)) {
        remove(stagingPath.c_str());
        fprintf(stderr, "error: failed to replace %s\n", displayPath(outputPath).c_str());
        return 3;
    }

    if (options.json) {
        // The asset block is part of the result contract on every path: a caller
        // that gates on result.asset must not have to special-case multi-mesh.
        const auto arraySize = [](const JsonValue* value) {
            return (nullptr != value && value->isArray()) ? value->size() : static_cast<size_t>(0);
        };
        std::ostringstream payload;
        payload.setf(std::ios::fixed);
        payload << "{\"type\":\"result\",\"multiMesh\":true,\"output\":\""
                << jsonEscape(displayPath(outputPath)) << "\",\"meshes\":" << remeshedMeshes
                << ",\"passedThrough\":" << passedThrough
                << ",\"skippedByMinimum\":" << skippedByMinimum
                << ",\"quads\":" << totalQuads
                << ",\"requestedQuads\":" << options.targetQuads
                << ",\"asset\":{\"applicable\":true"
                << ",\"nodes\":" << arraySize(scene->json.find("nodes"))
                << ",\"skins\":" << arraySize(scene->json.find("skins"))
                << ",\"animations\":" << arraySize(scene->json.find("animations"))
                << ",\"materials\":" << arraySize(scene->json.find("materials"))
                << ",\"weight_max_error\":" << std::setprecision(9) << maxWeightError << "}}";
        emitLine(payload.str());
    }
    if (!options.quiet && !options.json) {
        printf("multi-mesh result: %s\n", displayPath(outputPath).c_str());
        printf("  meshes remeshed: %zu, passed through: %zu, below --min-remesh-faces: %zu\n",
            remeshedMeshes, passedThrough, skippedByMinimum);
        printf("  quads: %zu (requested %zu)\n", totalQuads, options.targetQuads);
        fputs(human.str().c_str(), stdout);
    }
    return 0;
}

} // namespace cli
