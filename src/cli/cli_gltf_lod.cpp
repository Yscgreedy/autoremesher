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

#include "cli_internal.h"

#include <AutoRemesher/TangentSpace>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace cli {

namespace {

    // Write one file from a payload, into a clone of the source document.  The clone
    // is what keeps the files independent (each appends its own accessors) and what
    // leaves the caller's scene unpatched.
    bool writeLevel(const std::string& path, const GltfScene& source, const GltfMeshOutput& mesh,
        std::string* error, std::string* uvMode, size_t* writtenUvs)
    {
        GltfScene scene = source;
        return writeGltfScene(path, &scene, mesh, error, uvMode, writtenUvs);
    }

    // Materialise one remeshed level: the same channels the base run writes
    // (positions, normals, UVs, tangents, skin, COLOR_0, morph targets).
    bool exportLevel(const std::string& path, const GltfScene& source, AutoRemesher::AutoRemesher* remesher,
        const std::vector<std::string>* materialNames, std::string* error)
    {
        const std::vector<AutoRemesher::Vector3>& normals = computeVertexNormals(
            remesher->remeshedVertices(), remesher->remeshedQuads());
        const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = remesher->remeshedFaceUvs();
        const std::vector<AutoRemesher::Vector2>& vertexUvs = remesher->remeshedVertexUvs();
        GltfMeshOutput mesh;
        mesh.vertices = &remesher->remeshedVertices();
        mesh.faces = &remesher->remeshedQuads();
        mesh.vertexUvs = &vertexUvs;
        mesh.faceUvs = &faceUvs;
        mesh.normals = &normals;
        const std::vector<int>& materials = remesher->remeshedFaceMaterialIds();
        const bool haveMaterials = materials.size() == remesher->remeshedQuads().size();
        if (haveMaterials)
            mesh.faceMaterialIds = &materials;
        if (nullptr != materialNames && !materialNames->empty())
            mesh.materialNames = materialNames;
        const std::vector<std::array<int, 4>>& joints = remesher->remeshedVertexJoints();
        const std::vector<std::array<double, 4>>& weights = remesher->remeshedVertexWeights();
        if (!joints.empty() && joints.size() == remesher->remeshedVertices().size()
            && weights.size() == joints.size()) {
            mesh.joints = &joints;
            mesh.weights = &weights;
        }
        std::vector<std::vector<std::array<double, 4>>> faceTangents;
        if (!faceUvs.empty() && !normals.empty()) {
            const auto cornerTangents = AutoRemesher::TangentSpace::computeFaceCorners(
                remesher->remeshedVertices(), remesher->remeshedQuads(), faceUvs, vertexUvs, normals);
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
        std::vector<std::array<float, 4>> transferredColors;
        std::vector<GltfMorphTarget> transferredMorphs;
        transferGltfVertexAttributes(source, remesher->remeshedVertices(), normals,
            remesher->remeshedQuads(), haveMaterials ? &materials : nullptr,
            &remesher->remeshedVertexSourceHits(), &transferredColors, &transferredMorphs);
        if (!transferredColors.empty()) {
            mesh.vertexColors = &transferredColors;
            mesh.vertexColorComponents = source.vertexColorComponents;
        }
        if (!transferredMorphs.empty())
            mesh.morphTargets = &transferredMorphs;
        mesh.uvMode = "corner";
        return writeLevel(path, source, mesh, error, nullptr, nullptr);
    }

    std::string lodPath(const std::string& base, size_t level)
    {
        std::string stem = base;
        if (stem.size() >= 4) {
            std::string tail = stem.substr(stem.size() - 4);
            std::transform(tail.begin(), tail.end(), tail.begin(), ::tolower);
            if (tail == ".glb")
                stem = stem.substr(0, stem.size() - 4);
        }
        return stem + "_LOD" + std::to_string(level) + ".glb";
    }

    // The quad budget one --lods entry asks for: a share of --target-quads or an
    // absolute count, never below one quad and never above the base budget (a level
    // denser than level 0 is not a level).
    size_t levelBudget(const Options& options, double entry, bool* clamped)
    {
        const double asked = entry > 0.0 ? static_cast<double>(options.targetQuads) * entry : -entry;
        const size_t rounded = static_cast<size_t>(std::llround(std::max(1.0, asked)));
        const size_t capped = std::max<size_t>(1, std::min(rounded, std::max<size_t>(1, options.targetQuads)));
        *clamped = capped != rounded;
        return capped;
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

int writeGltfLods(const Options& options, const std::string& outputPath, const GltfScene& source,
    const LodInput& input, const GltfMeshOutput& mesh, std::string* error,
    std::string* uvMode, size_t* writtenUvs)
{
    if (nullptr == input.vertices || nullptr == input.triangles
        || input.vertices->empty() || input.triangles->empty()) {
        *error = "--lods needs the input mesh the run remeshed";
        return 3;
    }
    if (options.bakeTextures)
        // Said up front and in these words because the alternative reading is "the
        // chain dropped my textures": nothing is dropped.  A bake is tied to the UV
        // layout it was baked for, so level 0 carries the re-baked maps and every
        // other level stays textured by whatever the input document itself carried
        // (no map at all when the input is an OBJ, which has no textures to carry).
        emitWarning(options, "lods_bake_not_shared",
            "--bake-textures re-bakes against one UV layout, so only level 0 carries the re-baked maps; <stem>_LOD<i>.glb keeps the material textures the input itself carried (and an OBJ input carries none), which is a different texture set rather than a dropped one",
            0, "give the level that needs it its own run when it has to have a map projected onto its own UV layout");
    // Every file, level 0 included, comes from this one emit call shape: clone the
    // document, weld the level's payload, write.  Level 0 is the run's own mesh, so
    // --output and <stem>_LOD0.glb are the same bytes by construction.
    if (!writeLevel(outputPath, source, mesh, error, uvMode, writtenUvs))
        return 3;
    ProgressSink cancelSink;
    cancelSink.json = options.json;
    for (size_t level = 0; level < options.lodRatios.size(); ++level) {
        const std::string path = lodPath(outputPath, level);
        const double entry = options.lodRatios[level];
        if (entry >= 1.0) {
            if (!writeLevel(path, source, mesh, error, nullptr, nullptr))
                return 3;
            continue;
        }
        bool clamped = false;
        const size_t budget = levelBudget(options, entry, &clamped);
        if (clamped) {
            std::ostringstream message;
            message << "level " << level << " asked for " << static_cast<long long>(entry < 0.0 ? -entry : entry)
                    << " quads, above --target-quads " << options.targetQuads
                    << ": the level was capped at the base budget, because a level denser than level 0 is not a level";
            emitWarning(options, "lod_budget_clamped", message.str(),
                static_cast<long long>(options.targetQuads), "raise --target-quads, or lower this level");
        }
        AutoRemesher::AutoRemesher remesher(*input.vertices, *input.triangles);
        RemeshRunConfig config;
        config.targetQuads = budget;
        config.vertexCount = input.vertices->size();
        config.triangleCount = input.triangles->size();
        config.materialBoundariesActive = input.materialBoundariesActive;
        config.faceMaterialIds = input.faceMaterialIds;
        config.materialNames = input.materialNames;
        config.nodeName = input.nodeName;
        config.meshName = input.meshName;
        config.vertexDensityWeights = input.vertexDensityWeights;
        config.skinning = input.skinning;
        config.transferSkinning = input.transferSkinning;
        config.measureDeviation = false;
        config.reportEnabled = false;
        config.progressSink = &cancelSink;
        config.emitProgress = false;
        configureRemesher(&remesher, options, config);
        if (!remesher.remesh()) {
            *error = "level " + std::to_string(level) + " (" + displayPath(path)
                + ") could not be remeshed: " + remesher.lastError();
            return 3;
        }
        if (!exportLevel(path, source, &remesher, input.materialNames, error))
            return 3;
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
    return 0;
}

} // namespace cli
