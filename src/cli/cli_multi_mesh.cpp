#include "cli_internal.h"

#include "cli_bake_extra.h"
#include "cli_gltf_scene.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <set>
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

    // A copy of the input material, for the second and later node that draws it.
    // Taken from the document *as the input had it*, so the copy keeps the source
    // textures and factors: a copy of a sibling's baked slot would arrive with a
    // sibling's image already in it.
    int appendBakedMaterialSlot(GltfScene* scene, const JsonValue& sourceMaterials, int material)
    {
        JsonValue* materials = scene->json.find("materials");
        if (nullptr == materials || !materials->isArray())
            materials = &scene->json.set("materials", JsonValue::makeArray());
        JsonValue copy = JsonValue::makeObject();
        if (sourceMaterials.isArray() && material >= 0
            && static_cast<size_t>(material) < sourceMaterials.size())
            copy = sourceMaterials.at(static_cast<size_t>(material));
        const JsonValue* name = copy.find("name");
        const std::string stem = (nullptr != name && name->isString() && !name->text.empty())
            ? name->text
            : ("material_" + std::to_string(material));
        // The same material baked for a different node; the suffix keeps the two
        // distinguishable in a viewer that lists material names.
        copy.set("name", JsonValue::makeString(stem + "_baked" + std::to_string(materials->size())));
        materials->push(std::move(copy));
        return static_cast<int>(materials->size() - 1);
    }

}

int runMultiMesh(const Options& options, GltfScene* scene, const std::string& outputPath)
{
    if (nullptr == scene || scene->targets.size() < 2) {
        fprintf(stderr, "error: multi-mesh needs a scene with at least two mesh nodes\n");
        return 1;
    }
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
    // The material array as the input had it: a cloned slot is a copy of the
    // source material, not of a sibling node's bake, so the copy keeps its
    // source textures and factors.  bakedSlots remembers which slots a node has
    // already claimed; the budget and the stats are shared by the whole walk.
    JsonValue sourceMaterials = JsonValue::makeArray();
    if (const JsonValue* materials = scene->json.find("materials")) {
        if (materials->isArray())
            sourceMaterials = *materials;
    }
    std::set<int> bakedSlots;
    BakeBudget bakeBudget = bakeBudgetForRun();
    BakeStats bakeStats;
    // The bake must read its source textures from a document pinned to the INPUT.
    // Writing one node re-textures the live document: its baked atlas replaces the
    // material's source map, and the next bake there would resample that atlas
    // instead of the input, so every node after the first would inherit the first
    // node's colours.  Only a run that actually bakes pays for the copy.
    GltfScene bakeSource;
    if (options.bakeTextures)
        bakeSource = *scene;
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
        const std::vector<int>& materials = remesher.remeshedFaceMaterialIds();
        const bool haveMaterials = !scene->faceMaterialIds.empty()
            && materials.size() == remesher.remeshedQuads().size();

        // The bake stage is the same entry the single-mesh run uses; only the
        // source document (pinned to the input) and the targets differ (this path
        // writes the GLB and no OBJ sidecars).  A mesh the run-wide budget cannot
        // afford is skipped with a warning and keeps its input materials.
        const GltfScene* bakeDocument = scene;
        if (options.bakeTextures) {
            bakeSource.vertices = scene->vertices;
            bakeSource.triangles = scene->triangles;
            bakeSource.faceUvs = scene->faceUvs;
            bakeSource.faceMaterialIds = scene->faceMaterialIds;
            bakeSource.normals = scene->normals;
            bakeDocument = &bakeSource;
        }
        BakeProduct bake;
        const int bakeExit = bakeMeshTextures(options, *bakeDocument,
            BakeMeshInput(remesher, faceUvs, normals, haveMaterials ? &materials : nullptr),
            BakeTargets(std::string(), false, true, true),
            scene->materialNames, &bakeBudget, &bake);
        if (0 != bakeExit) {
            remove(stagingPath.c_str());
            return bakeExit;
        }
        bakeStats.textures += bake.stats.textures;
        bakeStats.meshes += bake.stats.meshes;
        bakeStats.pixels += bake.stats.pixels;
        bakeStats.truncated = bakeStats.truncated || bake.stats.truncated;

        // A material slot is one atlas.  Two nodes that draw the same slot would
        // share it, and this node's bake would replace the image the earlier node
        // already bound; every slot after the first claimant gets its own copy.
        // Only a slot that actually produced an image is claimed: a node the
        // budget skipped keeps its input material instead of taking a new slot.
        std::vector<int> boundMaterials = materials;
        if (!bake.textures.empty()) {
            std::set<int> bakedMaterials;
            for (const GltfMeshOutput::BakedTexture& texture : bake.textures) {
                if (texture.material >= 0)
                    bakedMaterials.insert(texture.material);
            }
            std::map<int, int> resolved;
            for (const int material : bakedMaterials) {
                resolved[material] = bakedSlots.insert(material).second
                    ? material
                    : appendBakedMaterialSlot(scene, sourceMaterials, material);
            }
            for (int& material : boundMaterials) {
                const auto found = resolved.find(material);
                if (found != resolved.end())
                    material = found->second;
            }
            for (GltfMeshOutput::BakedTexture& texture : bake.textures) {
                const auto found = resolved.find(texture.material);
                if (found != resolved.end())
                    texture.material = found->second;
            }
        }

        GlbMeshStage stage(remesher, faceUvs, normals);
        if (haveMaterials)
            stage.faceMaterialIds = &boundMaterials;
        stage.materialNames = &scene->materialNames;
        const std::vector<std::array<int, 4>>& joints = remesher.remeshedVertexJoints();
        const std::vector<std::array<double, 4>>& weights = remesher.remeshedVertexWeights();
        if (!joints.empty() && joints.size() == remesher.remeshedVertices().size()
            && weights.size() == joints.size()) {
            stage.joints = &joints;
            stage.weights = &weights;
        }
        if (!bake.textures.empty())
            stage.bakedTextures = &bake.textures;
        stage.uvMode = "corner";
        std::string uvMode;
        size_t uvCount = 0;
        const int writeExit = writeRemeshedGlb(options, scene, true, stage,
            stagingPath, &uvMode, &uvCount);
        if (0 != writeExit) {
            remove(stagingPath.c_str());
            return writeExit;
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

    bakeStats.budgetTexels = bakeBudget.limitTexels;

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
                << ",\"weight_max_error\":" << std::setprecision(9) << maxWeightError << "}"
                // The bake block is the single-mesh one, summed over the nodes:
                // same field names, so a caller that gates on result.bake does
                // not have to special-case this path.
                << ",\"bake\":" << bakeRunStatsJson(options, bakeStats) << "}";
        emitLine(payload.str());
    }
    if (!options.quiet && !options.json) {
        printf("multi-mesh result: %s\n", displayPath(outputPath).c_str());
        printf("  meshes remeshed: %zu, passed through: %zu, below --min-remesh-faces: %zu\n",
            remeshedMeshes, passedThrough, skippedByMinimum);
        printf("  quads: %zu (requested %zu)\n", totalQuads, options.targetQuads);
        if (options.bakeTextures) {
            printf("  baked textures: %zu across %zu mesh(es)%s\n", bakeStats.textures,
                bakeStats.meshes, bakeStats.truncated ? " (budget stopped the bake)" : "");
        }
        fputs(human.str().c_str(), stdout);
    }
    return 0;
}

} // namespace cli
