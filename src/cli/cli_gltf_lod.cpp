/*
 * AutoRemesher headless CLI - the --lods chain (M13).
 *
 * A game pipeline wants one asset at several quad budgets, sharing a skeleton, its
 * animations and its materials.  Doing that with an external script means parsing
 * the high-poly file once per level and rebuilding everything the remesh needs for
 * every level; the CLI already has the input in memory, so the chain belongs here:
 * one import, one GltfScene, one remesh per level, one GLB per level.
 *
 * A level is not a decimation of level 0.  Halving a quad grid cannot be done by
 * merging quads: a 2x1 pair of quads has six boundary vertices, and every weld that
 * would bring it down to four either folds a neighbouring quad that already names
 * both endpoints, or leaves the quad across the removed edge with a T-junction.  The
 * extractor produces a clean quad mesh at any budget, which is what a level is asked
 * to be - so each level re-runs the pipeline at its own --target-quads, and the
 * document (nodes, skins, animations, materials, textures) is the same one, cloned
 * per file so the caller's scene is never patched.
 *
 * Known deviation: the acceleration structures the pipeline builds (the input's
 * AABB tree, the island/field preprocessing) are per-instance, so a level rebuilds
 * them rather than sharing level 0's - only the import and the scene document are
 * reused.  Sharing that state would mean lifting it out of AutoRemesher into a
 * owner the CLI can hold across runs; until then the cost of --lods is one full
 * pipeline pass per level (the extractor dominates: ~0.4 s of a 2000-quad sphere,
 * and the same order as --output on a real asset), plus one embed of the document
 * per file.  What is *not* paid twice is the import, which is the thing an external
 * script would repeat per level.
 *
 * The interface is one function, writeGltfLods(); the per-level configuration and
 * payload assembly are implementation, and the writer stays writeGltfScene() in
 * cli_gltf_export.cpp: a level is written by that writer, not by a second writer
 * that could drift from it.
 */
#include "cli_gltf_scene.h"

#include "cli_bake_extra.h"
#include "cli_gltf_attributes.h"
#include "cli_internal.h"
#include "cli_normals.h"

#include <AutoRemesher/TangentSpace>
#include <AutoRemesher/UvTransfer>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace cli {

namespace {

    // Write one file from a payload, into a clone of the source document.  The clone
    // is what keeps the files independent (each appends its own accessors) and what
    // leaves the caller's scene unpatched.
    bool writeLevel(const std::string& path, const GltfScene& source, const GltfMeshOutput& mesh,
        std::string* error, std::string* uvMode, size_t* writtenUvs, ExportFileError* fileError)
    {
        GltfScene scene = source;
        return writeGltfScene(path, &scene, mesh, error, uvMode, writtenUvs, fileError);
    }

    // Materialise one remeshed level: the same channels the base run writes
    // (positions, normals, UVs, tangents, skin, COLOR_0, morph targets, and
    // optional per-level baked textures).
    bool exportLevel(const Options& levelOptions, const std::string& path, const GltfScene& source,
        bool glbInput, AutoRemesher::AutoRemesher* remesher,
        const std::vector<std::string>* materialNames, std::string* error, ExportFileError* fileError, BakeStats* runBakeStats,
        const GltfMeshOutput* sharedSource = nullptr,
        AutoRemesher::SharedUvTransferStats* sharedStats = nullptr)
    {
        NormalMode normalMode = NormalMode::Smooth;
        parseNormalMode(levelOptions.normalMode, &normalMode);
        const NormalField normalField = computeNormalField(
            remesher->remeshedVertices(), remesher->remeshedQuads(), normalMode, levelOptions.featureDegrees);
        const std::vector<AutoRemesher::Vector3>& normals = normalField.vertexNormals;
        std::vector<std::vector<AutoRemesher::Vector2>> sharedFaceUvs;
        const std::vector<int>& materials = remesher->remeshedFaceMaterialIds();
        const bool haveMaterials = materials.size() == remesher->remeshedQuads().size();
        const bool useSharedUvs = nullptr != sharedSource && nullptr != sharedSource->vertices
            && nullptr != sharedSource->faces && nullptr != sharedSource->faceUvs
            && !sharedSource->faceUvs->empty();
        if (useSharedUvs) {
            sharedFaceUvs = AutoRemesher::UvTransfer::transferSharedAtlasUvs(
                *sharedSource->vertices, *sharedSource->faces, *sharedSource->faceUvs,
                sharedSource->faceMaterialIds,
                remesher->remeshedVertices(), remesher->remeshedQuads(),
                haveMaterials ? &materials : nullptr, sharedStats);
        }
        const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = useSharedUvs
            ? sharedFaceUvs
            : remesher->remeshedFaceUvs();
        const std::vector<AutoRemesher::Vector2>& vertexUvs = remesher->remeshedVertexUvs();
        const std::vector<std::array<int, 4>>& joints = remesher->remeshedVertexJoints();
        const std::vector<std::array<double, 4>>& weights = remesher->remeshedVertexWeights();
        const bool haveSkin = !joints.empty() && joints.size() == remesher->remeshedVertices().size()
            && weights.size() == joints.size();
        GltfMeshOutput mesh {
            .vertices = &remesher->remeshedVertices(),
            .faces = &remesher->remeshedQuads(),
            .vertexUvs = &vertexUvs,
            .faceUvs = &faceUvs,
            .normals = &normals,
            .faceCornerNormals = normalField.faceCornerNormals.empty() ? nullptr : &normalField.faceCornerNormals,
            .faceMaterialIds = haveMaterials ? &materials : nullptr,
            .materialNames = (nullptr != materialNames && !materialNames->empty()) ? materialNames : nullptr,
            .joints = haveSkin ? &joints : nullptr,
            .weights = haveSkin ? &weights : nullptr,
            .gltfQuantize = levelOptions.gltfQuantize,
            .gltfCompress = levelOptions.gltfCompress,
        };
        std::vector<std::vector<std::array<double, 4>>> faceTangents;
        if (!faceUvs.empty() && !normals.empty()) {
            const auto cornerTangents = AutoRemesher::TangentSpace::computeFaceCorners(
                remesher->remeshedVertices(), remesher->remeshedQuads(), faceUvs, vertexUvs, normals,
                normalField.faceCornerNormals.empty() ? nullptr : &normalField.faceCornerNormals);
            if (cornerTangents.size() == remesher->remeshedQuads().size()) {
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
                mesh.faceTangents = &faceTangents;
            }
        }
        // COLOR_0 and the morph targets come from the source surface through the same
        // barycentric mapping the base run uses; an unskinned or untextured scene
        // simply produces nothing here.
        GltfTransferredAttributes transferred;
        transferGltfVertexAttributes(source, remesher->remeshedVertices(), normals,
            remesher->remeshedQuads(), haveMaterials ? &materials : nullptr,
            &remesher->remeshedVertexSourceHits(), levelOptions.transferTexcoord1, &transferred);
        if (!transferred.vertexColors.empty()) {
            mesh.vertexColors = &transferred.vertexColors;
            mesh.vertexColorComponents = transferred.vertexColorComponents;
        }
        if (!transferred.morphTargets.empty())
            mesh.morphTargets = &transferred.morphTargets;
        // A LOD level carries the same second UV channel as the base run: the
        // lightmap a level is baked against is a property of the asset, and a
        // level without TEXCOORD_1 would export one UV set where the base has two.
        if (!transferred.vertexUvs1.empty())
            mesh.vertexUvs1 = &transferred.vertexUvs1;
        if (!transferred.customAttributes.empty())
            mesh.customAttributes = &transferred.customAttributes;
        BakeProduct bake;
        if (!useSharedUvs && (levelOptions.bakeTextures || levelOptions.hasGeometricBakeChannels()) && levelOptions.lodBakePerLevel()) {
            BakeTargets bakeTargets;
            bakeTargets.writeGlb = true;
            bakeTargets.glbInput = glbInput;
            bakeTargets.sidecarStemOverride = std::filesystem::path(path).replace_extension().string();
            BakeBudget levelBakeBudget = bakeBudgetForRun();
            BakeMeshInput bakeMeshInput(*remesher, faceUvs, normals, haveMaterials ? &materials : nullptr);
            bakeMeshInput.faceCornerNormals = normalField.faceCornerNormals.empty()
                ? nullptr
                : &normalField.faceCornerNormals;
            const int bakeExit = bakeMeshTextures(levelOptions, source,
                bakeMeshInput,
                bakeTargets,
                nullptr != materialNames ? *materialNames : std::vector<std::string>(),
                &levelBakeBudget, &bake);
            if (0 != bakeExit) {
                *error = "failed to bake textures for " + displayPath(path);
                return false;
            }
            if (runBakeStats) {
                auto& images = runBakeStats->boneIdImages;
                images.insert(images.end(), bake.stats.boneIdImages.begin(), bake.stats.boneIdImages.end());
            }
            if (!bake.textures.empty())
                mesh.bakedTextures = &bake.textures;
        }
        mesh.uvMode = "corner";
        return writeLevel(path, source, mesh, error, nullptr, nullptr, fileError);
    }

    size_t quadCount(const std::vector<std::vector<size_t>>& faces)
    {
        size_t quads = 0;
        for (const std::vector<size_t>& face : faces) {
            if (4 == face.size())
                ++quads;
        }
        return quads;
    }

} // namespace

std::string lodOutputPath(const std::string& base, size_t level)
{
    std::filesystem::path basePath(base);
    std::string ext = basePath.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    std::string stem = (ext == ".glb") ? basePath.replace_extension().string() : base;
    return stem + "_LOD" + std::to_string(level) + ".glb";
}

size_t lodLevelBudget(const Options& options, double entry, bool* clamped)
{
    const double asked = entry > 0.0 ? static_cast<double>(options.targetQuads) * entry : -entry;
    const size_t rounded = static_cast<size_t>(std::llround(std::max(1.0, asked)));
    const size_t capped = std::max<size_t>(1, std::min(rounded, std::max<size_t>(1, options.targetQuads)));
    if (nullptr != clamped)
        *clamped = capped != rounded;
    return capped;
}

size_t lodBakeResolution(size_t baseResolution, size_t level)
{
    const size_t floorRes = std::min<size_t>(128, baseResolution);
    size_t res = baseResolution;
    for (size_t i = 0; i < level; ++i)
        res = std::max(floorRes, res / 2);
    return std::max<size_t>(1, res);
}

int writeGltfLods(const Options& options, const std::string& outputPath, const GltfScene& source,
    const LodInput& input, const GltfMeshOutput& mesh, std::string* error,
    std::string* uvMode, size_t* writtenUvs, BakeStats* bakeStats, ExportFileError* fileError)
{
    if (nullptr == input.vertices || nullptr == input.triangles
        || input.vertices->empty() || input.triangles->empty()) {
        *error = "--lods needs the input mesh the run remeshed";
        return 3;
    }
    if (options.bakeTextures && !options.lodBakePerLevel() && !options.lodBakeShared())
        // Said up front and in these words because the alternative reading is "the
        // chain dropped my textures": nothing is dropped.  A bake is tied to the UV
        // layout it was baked for, so level 0 carries the re-baked maps and every
        // other level stays textured by whatever the input document itself carried
        // (no map at all when the input is an OBJ, which has no textures to carry).
        emitWarning(options, "lods_bake_not_shared",
            "--bake-textures re-bakes against one UV layout, so only level 0 carries the re-baked maps; <stem>_LOD<i>.glb keeps the material textures the input itself carried (and an OBJ input carries none), which is a different texture set rather than a dropped one",
            0, "pass --lod-bake per-level or --lod-bake shared");
    // Every file, level 0 included, comes from this one emit call shape: clone the
    // document, weld the level's payload, write.  Level 0 is the run's own mesh, so
    // --output and <stem>_LOD0.glb are the same bytes by construction.
    GltfScene lod0Scene = source;
    if (!writeGltfScene(outputPath, &lod0Scene, mesh, error, uvMode, writtenUvs, fileError))
        return 3;
    std::shared_ptr<const AutoRemesher::SharedPreprocessContext> sharedPreprocess = input.sharedPreprocess;
    if (!sharedPreprocess) {
        sharedPreprocess = AutoRemesher::AutoRemesher::buildSharedPreprocess(
            *input.vertices, *input.triangles, input.transferSkinning);
    }
    ProgressSink cancelSink;
    cancelSink.json = options.json;
    double distortionSum = 0.0;
    size_t distortionWeight = 0;
    for (size_t level = 0; level < options.lodRatios.size(); ++level) {
        const std::string path = lodOutputPath(outputPath, level);
        const double entry = options.lodRatios[level];
        if (entry >= 1.0) {
            if (!writeLevel(path, source, mesh, error, nullptr, nullptr, fileError))
                return 3;
            continue;
        }
        bool clamped = false;
        const size_t budget = lodLevelBudget(options, entry, &clamped);
        if (clamped) {
            std::ostringstream message;
            message << "level " << level << " asked for " << static_cast<long long>(entry < 0.0 ? -entry : entry)
                    << " quads, above --target-quads " << options.targetQuads
                    << ": the level was capped at the base budget, because a level denser than level 0 is not a level";
            emitWarning(options, "lod_budget_clamped", message.str(),
                static_cast<long long>(options.targetQuads), "raise --target-quads, or lower this level");
        }
        Options levelOptions = options;
        const bool sharedMode = options.lodBakeShared();
        if (sharedMode) {
            levelOptions.bakeTextures = false;
            levelOptions.lodBake = false;
            levelOptions.lodBakeMode = "off";
        } else if (options.bakeTextures && options.lodBakePerLevel()) {
            levelOptions.bakeResolution = lodBakeResolution(options.bakeResolution, level);
        }
        AutoRemesher::AutoRemesher remesher(*input.vertices, *input.triangles);
        const RemeshRunConfig config {
            .targetQuads = budget,
            .vertexCount = input.vertices->size(),
            .triangleCount = input.triangles->size(),
            .materialBoundariesActive = input.materialBoundariesActive,
            .faceMaterialIds = input.faceMaterialIds,
            .materialNames = input.materialNames,
            .nodeName = input.nodeName,
            .meshName = input.meshName,
            .vertexDensityWeights = input.vertexDensityWeights,
            .skinning = input.skinning,
            .transferSkinning = input.transferSkinning,
            .measureDeviation = false,
            .reportEnabled = false,
            .progressSink = &cancelSink,
            .emitProgress = false,
            .sharedPreprocess = sharedPreprocess,
            .inputVertexNormals = input.inputVertexNormals,
            .inputFaceCornerNormals = input.inputFaceCornerNormals,
        };
        configureRemesher(&remesher, levelOptions, config);
        if (!remesher.remesh()) {
            *error = "level " + std::to_string(level) + " (" + displayPath(path)
                + ") could not be remeshed: " + remesher.lastError();
            return 3;
        }
        AutoRemesher::SharedUvTransferStats levelUvStats;
        if (!exportLevel(levelOptions, path, sharedMode ? lod0Scene : source, input.glbInput,
                &remesher, input.materialNames, error, fileError, bakeStats,
                sharedMode ? &mesh : nullptr,
                sharedMode ? &levelUvStats : nullptr))
            return 3;
        if (sharedMode && bakeStats) {
            ++bakeStats->sharedUvLevels;
            bakeStats->sharedUvFaces += levelUvStats.faces;
            bakeStats->sharedUvSeamCrossings += levelUvStats.seamCrossings;
            bakeStats->sharedUvFallbackFaces += levelUvStats.fallbackFaces;
            bakeStats->sharedUvClampedCorners += levelUvStats.clampedCorners;
            distortionSum += levelUvStats.meanDistortion * static_cast<double>(levelUvStats.faces);
            distortionWeight += levelUvStats.faces;
            bakeStats->sharedUvMaxDistortion = std::max(bakeStats->sharedUvMaxDistortion, levelUvStats.maxDistortion);
        }
        // The budget is what the flag promised.  A level that misses it is still a
        // valid file, so say what was measured instead of failing the chain.
        const size_t quads = quadCount(remesher.remeshedQuads());
        if (quads * 4 < budget * 3 || quads * 3 > budget * 4) {
            std::ostringstream message;
            message << "level " << level << " (" << displayPath(path) << ") landed on " << quads
                    << " quads for a budget of " << budget << ", outside the 0.75x..1.33x band";
            emitWarning(options, "lod_budget_off", message.str(), static_cast<long long>(quads - budget),
                "raise --target-quads so this level's budget stays in the extractor's range");
        }
    }
    if (bakeStats && distortionWeight > 0)
        bakeStats->sharedUvMeanDistortion = distortionSum / static_cast<double>(distortionWeight);
    return 0;
}

} // namespace cli
