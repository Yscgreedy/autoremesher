#include "cli_internal.h"

#include "cli_bake_extra.h"
#include "cli_bake_write.h"
#include "cli_gltf_scene.h"
#include "cli_mesh_weld.h"
#include "cli_normals.h"

#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvTransfer>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>

namespace cli {

namespace {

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

    struct MultiMeshPassSummary {
        size_t totalQuads = 0;
        size_t remeshedMeshes = 0;
        size_t passedThrough = 0;
        double maxWeightError = 0.0;
        BakeStats bakeStats;
        InputWeldStats weldStats;
        bool weldedInput = false;
        std::string humanLines;
    };

    bool copyBinaryFile(const std::string& fromPath, const std::string& toPath)
    {
        std::error_code ec;
        return std::filesystem::copy_file(fromPath, toPath,
            std::filesystem::copy_options::overwrite_existing, ec);
    }

    struct MultiMeshLod0Target {
        std::vector<AutoRemesher::Vector3> vertices;
        std::vector<std::vector<size_t>> faces;
        std::vector<std::vector<AutoRemesher::Vector2>> faceUvs;
        std::vector<int> boundMaterials;
        std::map<int, int> materialRemap;
        bool valid = false;
    };

    int runMultiMeshPass(const Options& options,
        GltfScene* scene,
        const GltfScene* bakeSourceTemplate,
        const std::vector<size_t>& uniqueTargets,
        const std::map<size_t, size_t>& targetOfMesh,
        size_t totalTriangles,
        std::vector<std::shared_ptr<const AutoRemesher::SharedPreprocessContext>>* sharedContexts,
        const std::string& outputPath,
        MultiMeshPassSummary* summary,
        std::vector<MultiMeshLod0Target>* lod0CacheOut = nullptr,
        const std::vector<MultiMeshLod0Target>* lod0CacheIn = nullptr)
    {
        size_t totalQuads = 0;
        size_t remeshedMeshes = 0;
        size_t passedThrough = 0;
        double maxWeightError = 0.0;
        JsonValue sourceMaterials = JsonValue::makeArray();
        if (const JsonValue* materials = scene->json.find("materials")) {
            if (materials->isArray())
                sourceMaterials = *materials;
        }
        std::set<int> bakedSlots;
        if (const JsonValue* meshes = scene->json.find("meshes")) {
            if (meshes->isArray()) {
                for (size_t meshIndex = 0; meshIndex < meshes->size(); ++meshIndex) {
                    if (targetOfMesh.contains(meshIndex))
                        continue;
                    const JsonValue* primitives = meshes->at(meshIndex).find("primitives");
                    if (nullptr == primitives || !primitives->isArray())
                        continue;
                    for (size_t primIndex = 0; primIndex < primitives->size(); ++primIndex) {
                        const JsonValue* mat = primitives->at(primIndex).find("material");
                        if (nullptr != mat && mat->isNumber() && mat->asInt(-1) >= 0)
                            bakedSlots.insert(static_cast<int>(mat->asInt(-1)));
                    }
                }
            }
        }
        BakeBudget bakeBudget = bakeBudgetForRun();
        BakeStats bakeStats;
        InputWeldStats weldStats;
        bool weldedInput = false;
        GltfScene bakeSource;
        if (options.bakeTextures)
            bakeSource = (nullptr != bakeSourceTemplate) ? *bakeSourceTemplate : *scene;
        double sharedDistortionSum = 0.0;
        size_t sharedDistortionWeight = 0;
        std::ostringstream human;
        ProgressSink cancelSink;
        cancelSink.json = options.json;
        const std::string stagingPath = outputPath + ".partial";
        cancelSink.temporaryOutput = stagingPath;
        for (size_t uIdx = 0; uIdx < uniqueTargets.size(); ++uIdx) {
            const size_t targetIndex = uniqueTargets[uIdx];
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
            if (options.weldInputTolerance > 0.0) {
                InputWeldStats targetWeld;
                if (weldSceneVertices(scene, options.weldInputTolerance, &targetWeld)) {
                    weldStats.inputVertices += targetWeld.inputVertices;
                    weldStats.outputVertices += targetWeld.outputVertices;
                    weldStats.mergedVertices += targetWeld.mergedVertices;
                    weldStats.degenerateTrianglesDropped += targetWeld.degenerateTrianglesDropped;
                    weldStats.tolerance = std::max(weldStats.tolerance, targetWeld.tolerance);
                    weldStats.toleranceFraction = options.weldInputTolerance;
                    weldedInput = true;
                }
            }
            const bool transferSkinning = options.transferSkinning && scene->hasSkinning;
            std::shared_ptr<const AutoRemesher::SharedPreprocessContext> sharedPreprocess;
            if (nullptr != sharedContexts && uIdx < sharedContexts->size()) {
                if (!(*sharedContexts)[uIdx]) {
                    (*sharedContexts)[uIdx] = AutoRemesher::AutoRemesher::buildSharedPreprocess(
                        scene->vertices, scene->triangles, transferSkinning);
                }
                sharedPreprocess = (*sharedContexts)[uIdx];
            }
            AutoRemesher::AutoRemesher remesher(scene->vertices, scene->triangles);
            std::string nodeName;
            std::string meshName;
            gltfTargetNames(*scene, targetIndex, &nodeName, &meshName);
            const RemeshRunConfig config {
                .targetQuads = budget,
                .vertexCount = scene->vertices.size(),
                .triangleCount = scene->triangles.size(),
                .materialBoundariesActive = !scene->faceMaterialIds.empty(),
                .faceMaterialIds = &scene->faceMaterialIds,
                .materialNames = &scene->materialNames,
                .nodeName = std::move(nodeName),
                .meshName = std::move(meshName),
                .skinning = &scene->skinning,
                .transferSkinning = transferSkinning,
                .measureDeviation = false,
                .reportEnabled = false,
                .progressSink = &cancelSink,
                .emitProgress = false,
                .sharedPreprocess = sharedPreprocess,
                .inputVertexNormals = (scene->normals.size() == scene->vertices.size() && !scene->normals.empty())
                    ? &scene->normals
                    : nullptr,
            };
            Options nodeOptions = options;
            if (nodeOptions.symmetryAxis != 0 && nodeOptions.symmetryMode != "check"
                && nodeOptions.symmetryMinMatch > 0.0 && !scene->vertices.empty()) {
                AutoRemesher::Vector3 mn = scene->vertices[0];
                AutoRemesher::Vector3 mx = scene->vertices[0];
                for (const auto& v : scene->vertices) {
                    for (int k = 0; k < 3; ++k) {
                        mn[k] = std::min(mn[k], v[k]);
                        mx[k] = std::max(mx[k], v[k]);
                    }
                }
                const double diag = (mx - mn).length();
                const double tol = std::max(1e-12, nodeOptions.symmetryTolerance * (diag > 0.0 ? diag : 1.0));
                const AutoRemesher::SymmetryCheck check = AutoRemesher::evaluateSymmetry(
                    scene->vertices, scene->triangles, nodeOptions.symmetryAxis,
                    nodeOptions.symmetryPlane.value_or(0.0), !nodeOptions.symmetryPlane.has_value(), tol);
                if (check.matchPct < nodeOptions.symmetryMinMatch) {
                    std::ostringstream msg;
                    msg.setf(std::ios::fixed);
                    msg.precision(1);
                    msg << "mesh node " << targetIndex << " symmetry match " << check.matchPct
                        << "% < " << nodeOptions.symmetryMinMatch << "%; skipping symmetry for this node";
                    emitWarning(nodeOptions, "multi_mesh_symmetry_skipped", msg.str(),
                        static_cast<long long>(target.node));
                    nodeOptions.symmetryAxis = 0;
                }
            }
            configureRemesher(&remesher, nodeOptions, config);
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

            NormalMode normalMode = NormalMode::Smooth;
            parseNormalMode(options.normalMode, &normalMode);
            const NormalField normalField = computeNormalField(
                remesher.remeshedVertices(), remesher.remeshedQuads(), normalMode, options.featureDegrees);
            const std::vector<AutoRemesher::Vector3>& normals = normalField.vertexNormals;
            std::vector<std::vector<AutoRemesher::Vector2>> sharedFaceUvs;
            const std::vector<int>& materials = remesher.remeshedFaceMaterialIds();
            const bool haveMaterials = !scene->faceMaterialIds.empty()
                && materials.size() == remesher.remeshedQuads().size();

            const bool useSharedLod0 = nullptr != lod0CacheIn && uIdx < lod0CacheIn->size()
                && (*lod0CacheIn)[uIdx].valid;
            std::vector<int> boundMaterials = materials;
            if (useSharedLod0) {
                const MultiMeshLod0Target& cached = (*lod0CacheIn)[uIdx];
                if (haveMaterials) {
                    for (int& mat : boundMaterials) {
                        const auto found = cached.materialRemap.find(mat);
                        if (found != cached.materialRemap.end())
                            mat = found->second;
                    }
                }
                AutoRemesher::SharedUvTransferStats uvStats;
                sharedFaceUvs = AutoRemesher::UvTransfer::transferSharedAtlasUvs(
                    cached.vertices, cached.faces, cached.faceUvs,
                    cached.boundMaterials.size() == cached.faces.size() ? &cached.boundMaterials : nullptr,
                    remesher.remeshedVertices(), remesher.remeshedQuads(),
                    haveMaterials ? &boundMaterials : nullptr, &uvStats);
                bakeStats.sharedUvFaces += uvStats.faces;
                bakeStats.sharedUvSeamCrossings += uvStats.seamCrossings;
                bakeStats.sharedUvFallbackFaces += uvStats.fallbackFaces;
                bakeStats.sharedUvClampedCorners += uvStats.clampedCorners;
                sharedDistortionSum += uvStats.meanDistortion * static_cast<double>(uvStats.faces);
                sharedDistortionWeight += uvStats.faces;
                bakeStats.sharedUvMaxDistortion = std::max(bakeStats.sharedUvMaxDistortion, uvStats.maxDistortion);
            }
            const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = useSharedLod0
                ? sharedFaceUvs
                : remesher.remeshedFaceUvs();

            const GltfScene* bakeDocument = scene;
            if (options.bakeTextures || options.hasGeometricBakeChannels()) {
                bakeSource.vertices = scene->vertices;
                bakeSource.triangles = scene->triangles;
                bakeSource.faceUvs = scene->faceUvs;
                bakeSource.faceMaterialIds = scene->faceMaterialIds;
                if (needsSourceBoneIds(options, *scene))
                    bakeSource.skinning = scene->skinning;
                else if (options.bakeColorId)
                    bakeSource.skinning = {};
                bakeSource.normals = scene->normals;
                bakeDocument = &bakeSource;
            }
            BakeTargets bakeTargets;
            bakeTargets.writeGlb = true;
            bakeTargets.glbInput = true;
            if (scene->targets.size() > 1) {
                bakeTargets.sidecarStemOverride = std::filesystem::path(outputPath).replace_extension().string()
                    + "_node" + std::to_string(targetIndex);
            }
            BakeProduct bake;
            if (!useSharedLod0) {
                BakeMeshInput bakeMeshInput(remesher, faceUvs, normals, haveMaterials ? &materials : nullptr);
                bakeMeshInput.faceCornerNormals = normalField.faceCornerNormals.empty()
                    ? nullptr
                    : &normalField.faceCornerNormals;
                bakeMeshInput.highVertices = &scene->vertices;
                bakeMeshInput.highTriangles = &scene->triangles;
                bakeMeshInput.highFaceMaterials = &scene->faceMaterialIds;
                const int bakeExit = bakeMeshTextures(options, *bakeDocument,
                    bakeMeshInput,
                    bakeTargets,
                    scene->materialNames, &bakeBudget, &bake);
                if (0 != bakeExit) {
                    remove(stagingPath.c_str());
                    return bakeExit;
                }
                bakeStats.boneIdImages.insert(bakeStats.boneIdImages.end(),
                    bake.stats.boneIdImages.begin(), bake.stats.boneIdImages.end());
                bakeStats.textures += bake.stats.textures;
                bakeStats.meshes += bake.stats.meshes;
                bakeStats.geomChannels += bake.stats.geomChannels;
                bakeStats.pixels += bake.stats.pixels;
                bakeStats.truncated = bakeStats.truncated || bake.stats.truncated;
            }

            std::map<int, int> resolved;
            if (!haveMaterials && !bake.textures.empty())
                boundMaterials.assign(remesher.remeshedQuads().size(), 0);
            if (!useSharedLod0 && !bake.textures.empty()) {
                std::set<int> bakedMaterials;
                for (const GltfMeshOutput::BakedTexture& texture : bake.textures) {
                    if (texture.material >= 0)
                        bakedMaterials.insert(texture.material);
                }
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
            if (nullptr != lod0CacheOut && uIdx < lod0CacheOut->size()) {
                MultiMeshLod0Target& cached = (*lod0CacheOut)[uIdx];
                cached.vertices = remesher.remeshedVertices();
                cached.faces = remesher.remeshedQuads();
                cached.faceUvs = faceUvs;
                cached.boundMaterials = boundMaterials;
                cached.materialRemap = resolved;
                cached.valid = true;
            }

            GlbMeshStage stage(remesher, faceUvs, normals);
            if (!bake.faceTangents.empty())
                stage.faceTangents = &bake.faceTangents;
            stage.faceCornerNormals = normalField.faceCornerNormals.empty()
                ? nullptr
                : &normalField.faceCornerNormals;
            if (haveMaterials || !bake.textures.empty())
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
            if (!copyBinaryFile(options.input, outputPath)) {
                fprintf(stderr, "error: failed to copy %s to %s\n", displayPath(options.input).c_str(),
                    displayPath(outputPath).c_str());
                return 3;
            }
        } else {
            errno = 0;
            if (!replaceFile(stagingPath, outputPath)) {
                const ExportFileError failure { ExportFileStage::ReplaceOutput, errno };
                remove(stagingPath.c_str());
                emitExportError(options, "failed to replace " + displayPath(outputPath), failure);
                return 3;
            }
        }

        if (sharedDistortionWeight > 0)
            bakeStats.sharedUvMeanDistortion = sharedDistortionSum / static_cast<double>(sharedDistortionWeight);
        bakeStats.budgetTexels = bakeBudget.limitTexels;
        summary->totalQuads = totalQuads;
        summary->remeshedMeshes = remeshedMeshes;
        summary->passedThrough = passedThrough;
        summary->maxWeightError = maxWeightError;
        summary->bakeStats = bakeStats;
        summary->weldStats = weldStats;
        summary->weldedInput = weldedInput;
        summary->humanLines = human.str();
        return 0;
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

    GltfScene originalScene;
    std::vector<std::shared_ptr<const AutoRemesher::SharedPreprocessContext>> sharedContexts;
    std::vector<MultiMeshLod0Target> lod0Cache;
    if (!options.lodRatios.empty()) {
        originalScene = *scene;
        sharedContexts.resize(uniqueTargets.size());
        if (options.lodBakeShared())
            lod0Cache.resize(uniqueTargets.size());
    }

    MultiMeshPassSummary baseSummary;
    const int baseExit = runMultiMeshPass(options, scene,
        options.lodRatios.empty() ? nullptr : &originalScene,
        uniqueTargets, targetOfMesh, totalTriangles,
        options.lodRatios.empty() ? nullptr : &sharedContexts,
        outputPath, &baseSummary,
        lod0Cache.empty() ? nullptr : &lod0Cache, nullptr);
    if (0 != baseExit)
        return baseExit;

    if (!options.lodRatios.empty()) {
        if (options.bakeTextures && !options.lodBakePerLevel() && !options.lodBakeShared()) {
            emitWarning(options, "lods_bake_not_shared",
                "--bake-textures re-bakes against one UV layout, so only level 0 carries the re-baked maps; <stem>_LOD<i>.glb keeps the material textures the input itself carried, which is a different texture set rather than a dropped one",
                0, "pass --lod-bake per-level or --lod-bake shared");
        }
        double sharedDistortionSum = 0.0;
        size_t sharedDistortionWeight = 0;
        for (size_t level = 0; level < options.lodRatios.size(); ++level) {
            const std::string path = lodOutputPath(outputPath, level);
            const double entry = options.lodRatios[level];
            if (entry >= 1.0) {
                if (!copyBinaryFile(outputPath, path)) {
                    fprintf(stderr, "error: failed to copy %s to %s\n",
                        displayPath(outputPath).c_str(), displayPath(path).c_str());
                    return 3;
                }
                continue;
            }
            bool clamped = false;
            const size_t budget = lodLevelBudget(options, entry, &clamped);
            if (clamped) {
                std::ostringstream message;
                message << "level " << level << " asked for "
                        << static_cast<long long>(entry < 0.0 ? -entry : entry)
                        << " quads, above --target-quads " << options.targetQuads
                        << ": the level was capped at the base budget, because a level denser than level 0 is not a level";
                emitWarning(options, "lod_budget_clamped", message.str(),
                    static_cast<long long>(options.targetQuads), "raise --target-quads, or lower this level");
            }
            Options levelOptions = options;
            levelOptions.targetQuads = budget;
            const bool sharedMode = options.lodBakeShared();
            if (sharedMode) {
                levelOptions.bakeTextures = false;
                levelOptions.lodBake = false;
                levelOptions.lodBakeMode = "off";
            } else if (options.bakeTextures && options.lodBakePerLevel()) {
                levelOptions.bakeTextures = true;
                levelOptions.bakeResolution = lodBakeResolution(options.bakeResolution, level);
            } else {
                levelOptions.bakeTextures = false;
            }
            GltfScene levelScene = sharedMode ? *scene : originalScene;
            MultiMeshPassSummary levelSummary;
            const int levelExit = runMultiMeshPass(levelOptions, &levelScene, &originalScene,
                uniqueTargets, targetOfMesh, totalTriangles,
                &sharedContexts, path, &levelSummary,
                nullptr, sharedMode ? &lod0Cache : nullptr);
            if (0 != levelExit)
                return levelExit;
            auto& images = baseSummary.bakeStats.boneIdImages;
            images.insert(images.end(), levelSummary.bakeStats.boneIdImages.begin(), levelSummary.bakeStats.boneIdImages.end());
            if (sharedMode) {
                ++baseSummary.bakeStats.sharedUvLevels;
                baseSummary.bakeStats.sharedUvFaces += levelSummary.bakeStats.sharedUvFaces;
                baseSummary.bakeStats.sharedUvSeamCrossings += levelSummary.bakeStats.sharedUvSeamCrossings;
                baseSummary.bakeStats.sharedUvFallbackFaces += levelSummary.bakeStats.sharedUvFallbackFaces;
                baseSummary.bakeStats.sharedUvClampedCorners += levelSummary.bakeStats.sharedUvClampedCorners;
                sharedDistortionSum += levelSummary.bakeStats.sharedUvMeanDistortion
                    * static_cast<double>(levelSummary.bakeStats.sharedUvFaces);
                sharedDistortionWeight += levelSummary.bakeStats.sharedUvFaces;
                baseSummary.bakeStats.sharedUvMaxDistortion = std::max(
                    baseSummary.bakeStats.sharedUvMaxDistortion, levelSummary.bakeStats.sharedUvMaxDistortion);
            }
            if (levelSummary.totalQuads * 4 < budget * 3 || levelSummary.totalQuads * 3 > budget * 4) {
                std::ostringstream message;
                message << "level " << level << " (" << displayPath(path) << ") landed on "
                        << levelSummary.totalQuads << " quads for a budget of " << budget
                        << ", outside the 0.75x..1.33x band";
                emitWarning(options, "lod_budget_off", message.str(),
                    static_cast<long long>(levelSummary.totalQuads - budget),
                    "raise --target-quads so this level's budget stays in the extractor's range");
            }
        }
        if (sharedDistortionWeight > 0) {
            baseSummary.bakeStats.sharedUvMeanDistortion = sharedDistortionSum / static_cast<double>(sharedDistortionWeight);
        }
    }

    const size_t totalQuads = baseSummary.totalQuads;
    const size_t remeshedMeshes = baseSummary.remeshedMeshes;
    const size_t passedThrough = baseSummary.passedThrough;
    const double maxWeightError = baseSummary.maxWeightError;
    const BakeStats& bakeStats = baseSummary.bakeStats;

    if (options.json || !options.reportPath.empty()) {
        // The asset block is part of the result contract on every path: a caller
        // that gates on result.asset must not have to special-case multi-mesh.
        const auto arraySize = [](const JsonValue* value) {
            return (nullptr != value && value->isArray()) ? value->size() : static_cast<size_t>(0);
        };
        JsonValue payload = JsonValue::makeObject();
        payload.set("type", JsonValue::makeString("result"));
        payload.set("multiMesh", JsonValue::makeBool(true));
        payload.set("output", JsonValue::makeString(displayPath(outputPath)));
        payload.set("meshes", JsonValue::makeUInt(remeshedMeshes));
        payload.set("passedThrough", JsonValue::makeUInt(passedThrough));
        payload.set("skippedByMinimum", JsonValue::makeUInt(skippedByMinimum));
        payload.set("quads", JsonValue::makeUInt(totalQuads));
        payload.set("requestedQuads", JsonValue::makeUInt(options.targetQuads));
        JsonValue asset = JsonValue::makeObject();
        asset.set("applicable", JsonValue::makeBool(true));
        asset.set("nodes", JsonValue::makeUInt(arraySize(scene->json.find("nodes"))));
        asset.set("skins", JsonValue::makeUInt(arraySize(scene->json.find("skins"))));
        asset.set("animations", JsonValue::makeUInt(arraySize(scene->json.find("animations"))));
        asset.set("materials", JsonValue::makeUInt(arraySize(scene->json.find("materials"))));
        asset.set("weight_max_error", JsonValue::makeFixed(maxWeightError, 9));
        if (options.gltfQuantize || options.gltfCompress != "none") {
            asset.set("bin_bytes_raw", JsonValue::makeUInt(scene->binBytesRaw));
            asset.set("bin_bytes_final", JsonValue::makeUInt(scene->binBytesFinal));
        }
        payload.set("asset", std::move(asset));
        // The bake block is the single-mesh one, summed over the nodes:
        // same field names, so a caller that gates on result.bake does
        // not have to special-case this path.
        payload.set("bake", bakeRunStatsJson(options, bakeStats));
        if (baseSummary.weldedInput) {
            payload.set("preprocess", preprocessJson(AutoRemesher::PreprocessCleanupStats {}, OutputNormalizationStats {}, &baseSummary.weldStats));
        }
        if (const int exitCode = emitResult(options, payload))
            return exitCode;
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
        fputs(baseSummary.humanLines.c_str(), stdout);
    }
    return 0;
}

} // namespace cli
