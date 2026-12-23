#ifndef AUTO_REMESHER_CLI_BAKE_EXTRA_H
#define AUTO_REMESHER_CLI_BAKE_EXTRA_H

#include "cli_glb_pipeline.h"
#include "cli_gltf_textures.h"
#include "cli_image_io.h"
#include "cli_internal.h"

#include <AutoRemesher/TextureBaker>

#include <array>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cli {

// ---------------------------------------------------------------- the bake stage
// One remeshed mesh's contribution to the bake.  Every array is borrowed for the
// call; remeshedMaterials is null when the faces carry no material slot (there
// is then nothing to bake per material).
struct BakeMeshInput {
    BakeMeshInput(AutoRemesher::AutoRemesher& remesher,
        const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
        const std::vector<AutoRemesher::Vector3>& normals,
        const std::vector<int>* remeshedMaterials = nullptr)
        : remesher(&remesher)
        , faceUvs(&faceUvs)
        , normals(&normals)
        , remeshedMaterials(remeshedMaterials)
    {
    }

    // Non-const: the remeshed accessors the bake reads are non-const members.
    AutoRemesher::AutoRemesher* remesher;
    const std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs;
    // When the writer binds per-vertex UVs, these take precedence over faceUvs.
    const std::vector<AutoRemesher::Vector2>* vertexUvs = nullptr;
    const std::vector<AutoRemesher::Vector3>* normals;
    // Optional split low-mesh normals (#100), aligned with the remeshed faces.
    const std::vector<std::vector<AutoRemesher::Vector3>>* faceCornerNormals = nullptr;
    const std::vector<int>* remeshedMaterials;
    // Optional high-poly fallback for untextured OBJ/GLB inputs (used by geometric bake channels).
    const std::vector<AutoRemesher::Vector3>* highVertices = nullptr;
    const std::vector<std::vector<size_t>>* highTriangles = nullptr;
    const std::vector<int>* highFaceMaterials = nullptr;
};

// Where a bake writes.  objPath is the OBJ the caller also writes: the .mtl and
// the PNGs sit next to it, and an empty path means this run writes no OBJ.
// glbInput says the source was a glTF document, which is what supplies the
// high-poly UVs the projection needs.
struct BakeTargets {
    std::string objPath;
    std::string sidecarStemOverride;
    bool writeObj = false;
    bool writeGlb = false;
    bool glbInput = false;
};

// The image model the budget estimates from: one row per image the run can
// allocate.  It is NOT read by the channel loop itself - bakeMaterialTextures
// carries its own hand-written hunks - so a new channel needs a row here AND its
// hunk there, and the two are kept in step by hand.  What the list buys is that
// the estimate is data instead of a second copy of the branch logic.
//
// A row costs resolution^2 RGBA texels whether the GLB can bind it or it lands as
// a sidecar PNG, which is why height / colour-ID belong here even though no
// material slot points at them.
//
//   sourceSlots    the material slots that make the row run for a material (any
//                  one of them); null means every material.
//   sceneFallback  keep the row on - with the white source - while no material in
//                  the document carries a source slot at all: the historical
//                  base-colour rule.
//   gate           the Options flag that turns the row on; null means "whenever a
//                  source slot is there".  A pointer to member keeps the gate in
//                  the same row instead of spreading it over the loop.
//   consumedSlots  slots this image already carries, so the rows gated by them
//                  stop allocating an image of their own: one ORM texel triple
//                  (R occlusion, G roughness, B metallic) is one image, not two.
struct BakeChannelSpec {
    const char* const* sourceSlots;
    bool sceneFallback;
    bool Options::*gate;
    const char* const* consumedSlots;
};

// The images the stage can write, in write order.
const std::vector<BakeChannelSpec>& bakeChannels();

// The numbers the result's bake block reports.  Both paths fill one, so the
// single-mesh and the multi-mesh block cannot disagree about a field's meaning.
struct BakeStats {
    // The image count, under the name the single-mesh block has always used for
    // it (materials has counted baked textures since that block existed).
    size_t textures = 0;
    // Meshes that produced at least one image, not meshes that were walked.
    size_t meshes = 0;
    size_t geomChannels = 0;
    struct BoneIdImage {
        std::string filename;
        size_t resolution;
    };
    std::vector<BoneIdImage> boneIdImages;
    unsigned long long pixels = 0;
    unsigned long long budgetTexels = 0;
    bool truncated = false;
    // Shared-atlas LOD UV transfer summary (--lod-bake shared).
    size_t sharedUvLevels = 0;
    size_t sharedUvFaces = 0;
    size_t sharedUvSeamCrossings = 0;
    size_t sharedUvFallbackFaces = 0;
    size_t sharedUvClampedCorners = 0;
    double sharedUvMeanDistortion = 0.0;
    double sharedUvMaxDistortion = 0.0;
};

// The run-wide texture budget.  A 4096x4096 RGBA8 image is 16.8 Mi texels
// (67 MB), one image per channel per material, and the multi-mesh walk bakes
// every node in turn: without a ceiling a 20-node scene asked for 4096 crosses
// into gigabytes.  The guard is checked before an image is allocated, so a mesh
// that would cross the line is not baked at all and its input materials stand -
// a warning with numbers instead of an allocation failure.
struct BakeBudget {
    unsigned long long limitTexels = 64ull * 1024ull * 1024ull;
    unsigned long long usedTexels = 0;
    bool warned = false;
    bool warnedNoSourceUvs = false;
};

// The budget a node walk starts with.  AR_BAKE_TEXEL_BUDGET overrides the
// compiled ceiling (the repo's other AR_* variables are read through the same
// funnel), which is what lets a fixture drive the guard without a mesh big
// enough to reach 64 Mi texels on its own.
BakeBudget bakeBudgetForRun();

// The sidecar PNGs an OBJ run writes, one map per channel: material slot ->
// file name relative to the OBJ's own directory.  Nine maps nothing else shares
// an owner with, which is why they are one member instead of nine out-params on
// every entry point that can add to one of them.
struct BakedFileSet {
    std::map<int, std::string> baseColor;
    std::map<int, std::string> normal;
    std::map<int, std::string> orm;
    std::map<int, std::string> height;
    std::map<int, std::string> colorId;
    std::map<int, std::string> ao;
    std::map<int, std::string> curvature;
    std::map<int, std::string> thickness;
    std::map<int, std::string> bentNormal;

    // Whether an OBJ/MTL write-back has anything to point at.  One predicate so
    // the three call sites cannot drift apart on which channels count.
    bool any() const
    {
        return !baseColor.empty() || !normal.empty() || !orm.empty() || !height.empty()
            || !colorId.empty() || !ao.empty() || !curvature.empty() || !thickness.empty()
            || !bentNormal.empty();
    }
};

// What one bake call produced.  The textures are the PNGs the GLB writer embeds
// and binds to textures[i].material; files are the sidecars an OBJ run points at.
struct BakeProduct {
    // The rasterizer and shared LOD transfer both consume face-corner arrays.
    std::vector<std::vector<AutoRemesher::Vector2>> vertexAtlasCorners;
    std::vector<std::vector<AutoRemesher::UvTangent>> faceTangents;
    std::vector<GltfMeshOutput::BakedTexture> textures;
    BakedFileSet files;
    std::string mtlName;
    bool wroteMtl = false;
    BakeStats stats;
};

int failEmptyVertexBake(const Options& options, int material, std::string_view channels);

// Run the whole material bake stage for one remeshed mesh: base colour,
// tangent-space normal, metallicRoughness, emissive and occlusion per material,
// plus the OBJ/MTL write-back.  A no-op when --bake-textures is absent, which is
// why both call sites can run it unconditionally.
// Returns 0, or the process exit code the CLI should return.
int bakeMeshTextures(const Options& options,
    const GltfScene& scene,
    const BakeMeshInput& mesh,
    const BakeTargets& targets,
    const std::vector<std::string>& materialNames,
    BakeBudget* budget,
    BakeProduct* product);

// Pack occlusion + roughness + metallic into one ORM texture for a material.
bool bakeOrmMaterialChannels(const BakeSourceImages& metallicRoughnessImages,
    const BakeSourceImages& occlusionImages,
    const AutoRemesher::TextureBakeInput& bakeInput,
    int material,
    const AutoRemesher::TextureBakeOptions& bakeOptions,
    const AutoRemesher::BakeImage* precomputedAo,
    GltfMeshOutput::BakedTexture* outTexture,
    std::string* error,
    const AutoRemesher::BakeProjectionCache* projectionCache = nullptr,
    std::vector<uint8_t>* objPng = nullptr);

// The two surfaces a channel bakes between, plus the UVs and slots that pick the
// material: every entry point below takes the same pair, so it travels as one
// named borrow instead of a positional run of vectors.
struct BakeSurfacePair {
    const std::vector<AutoRemesher::Vector3>& lowVertices;
    const std::vector<std::vector<size_t>>& lowFaces;
    const std::vector<std::vector<AutoRemesher::Vector2>>& lowFaceUvs;
    const std::vector<int>& lowMaterials;
    const std::vector<AutoRemesher::Vector3>& highVertices;
    const std::vector<std::vector<size_t>>& highTriangles;
    const std::vector<std::vector<AutoRemesher::Vector2>>& highFaceUvs;
    const std::vector<int>& highFaceMaterials;
};

// Re-bake the emissive and occlusion slots for one material.  Kept out of
// main.cpp so the CLI stays inside the R8 size budget; the request passes the
// same low/high arrays and bake options every other channel uses.
struct ExtraChannelRequest {
    const Options& options;
    // The already decoded source slots; a material missing from a map skips the
    // channel it belongs to.
    const BakeSourceImages& emissiveImages;
    const BakeSourceImages& occlusionImages;
    const BakeSurfacePair& surfaces;
    int material;
    const AutoRemesher::TextureBakeOptions& bakeOptions;
    // Shared geometry cache for every channel of this material (may be null).
    const AutoRemesher::BakeProjectionCache* projectionCache = nullptr;
    // Appended to, never replaced: the caller owns the accumulated texture list.
    std::vector<GltfMeshOutput::BakedTexture>& textures;
    // Set when a PNG could not be encoded; the caller reports and exits 3.
    std::string* error;
};
bool bakeExtraMaterialChannels(const ExtraChannelRequest& request);

// Run the five channels for every material of one finished remesh, plus the
// OBJ/MTL write-back.  bakeMeshTextures() is the entry a caller wants: this is
// the channel loop underneath it, kept separate so an export option stays one
// hunk instead of threading through the orchestration.
bool needsSourceBoneIds(const Options& options, const GltfScene& scene);

struct MaterialBakeRequest {
    const Options& options;
    const GltfScene& scene;
    // Non-const: the remeshed accessors the channel loop reads are non-const.
    AutoRemesher::AutoRemesher& remesher;
    // Source meshes and slots: remeshedMaterials / faceUvs / normals are empty
    // stands-in when the run has none.
    const std::vector<int>& remeshedMaterials;
    bool haveRemeshedMaterials;
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs;
    const std::vector<AutoRemesher::Vector3>& normals;
    const std::vector<std::vector<AutoRemesher::Vector3>>* faceCornerNormals = nullptr;
    const std::vector<std::vector<AutoRemesher::UvTangent>>* faceTangents = nullptr;
    // Where the sidecars go: the OBJ stem is the file-name prefix, the directory
    // is where the standalone Height / Color ID PNGs land (empty when the run
    // writes no OBJ).  objStem empty means a GLB-only run.
    const std::string& objStem;
    const std::string& objDirectory;
    const std::string& sidecarStemOverride;
    const std::vector<std::string>& materialNames;
    // What the loop may write, and what it must not: only the file channels the
    // caller asked for are touched, so a GLB run leaves all of them alone.
    BakedFileSet* files;
    std::vector<GltfMeshOutput::BakedTexture>* bakedTextures;
    bool glbInput = false;
    bool writeObjFile = false;
    bool writeGlbFile = false;
    // Optional: filled with the MTL write-back outcome.
    bool* wroteMtl = nullptr;
    // Only the vertex-layout bake requires a nonempty result for every applicable slot.
    bool vertexAtlas = false;
};
int bakeMaterialTextures(const MaterialBakeRequest& request);

}
#endif
