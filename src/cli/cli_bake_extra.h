#ifndef AUTO_REMESHER_CLI_BAKE_EXTRA_H
#define AUTO_REMESHER_CLI_BAKE_EXTRA_H

#include "cli_gltf_scene.h"
#include "cli_image_io.h"
#include "cli_internal.h"

#include <AutoRemesher/TextureBaker>

#include <array>
#include <map>
#include <string>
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
    const std::vector<AutoRemesher::Vector3>* normals;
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

// What one bake call produced.  The textures are the PNGs the GLB writer embeds
// and binds to textures[i].material; the two maps are the files an OBJ run
// points at, relative to the OBJ's own directory.
struct BakeProduct {
    std::vector<GltfMeshOutput::BakedTexture> textures;
    std::map<int, std::string> materialBaseFiles;
    std::map<int, std::string> materialNormalFiles;
    std::map<int, std::string> materialOrmFiles;
    std::map<int, std::string> materialHeightFiles;
    std::map<int, std::string> materialIdFiles;
    std::map<int, std::string> materialAoFiles;
    std::map<int, std::string> materialCurvatureFiles;
    std::map<int, std::string> materialThicknessFiles;
    std::map<int, std::string> materialBentNormalFiles;
    std::string mtlName;
    bool wroteMtl = false;
    BakeStats stats;
};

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

// The bake block the single-mesh result carries - the three fields the contract
// (docs/cli-contract.json, json.bake) pins.  Reverting a wider block to this
// shape is deliberate: #33 aligns the multi-mesh result to the single-mesh one,
// not the other way round.
std::string bakeStatsJson(const Options& options, const BakeStats& stats);

// The multi-mesh block: the same three fields plus what only a node walk can
// report - how many meshes baked, how many texels went out, and whether the
// run-wide budget stopped it.  Built from bakeStatsJson so the shared fields are
// spelled once.
std::string bakeRunStatsJson(const Options& options, const BakeStats& stats);

// -------------------------------------------------------------- the export stage
// One remeshed mesh, written into a scene document.  The single-mesh run and the
// multi-mesh node walk both go through here, so the per-corner TANGENT frame,
// the transferred COLOR_0/morph targets, the baked textures and the skin detach
// are this stage's business instead of each caller's.
struct GlbMeshStage {
    GlbMeshStage(AutoRemesher::AutoRemesher& remesher,
        const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
        const std::vector<AutoRemesher::Vector3>& normals)
        : remesher(&remesher)
        , faceUvs(&faceUvs)
        , normals(&normals)
    {
    }

    AutoRemesher::AutoRemesher* remesher;
    const std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs;
    const std::vector<AutoRemesher::Vector3>* normals;
    // Per face material slot; null leaves every primitive unassigned.
    const std::vector<int>* faceMaterialIds = nullptr;
    const std::vector<std::array<int, 4>>* joints = nullptr;
    const std::vector<std::array<double, 4>>* weights = nullptr;
    // Influences five to eight (#105); both null in the historical Top-4 mode.
    const std::vector<std::array<int, 4>>* joints2 = nullptr;
    const std::vector<std::array<double, 4>>* weights2 = nullptr;
    // false when the run asked for --no-transfer-texcoord1: the second UV
    // channel is then left behind, and nothing else about the export changes.
    bool transferTexcoord1 = true;
    const std::vector<GltfMeshOutput::BakedTexture>* bakedTextures = nullptr;
    // Names for the material placeholders a document without a materials array
    // needs; the GLB writer fills the entries the document is missing.
    const std::vector<std::string>* materialNames = nullptr;
    const std::vector<int>* faceGroupIds = nullptr;
    const std::vector<std::string>* groupNames = nullptr;
    std::string uvMode = "none";
};

// Patch the stage into the scene and write the GLB to glbPath.  uvMode and
// writtenUvs report what the writer actually emitted (both optional).  When lods
// is non-null and --lods is non-empty, delegates to writeGltfLods so the output
// and its _LOD<i> siblings share the same stage payload.  Emits the error event
// and returns 3 when the write fails.
int writeRemeshedGlb(const Options& options,
    GltfScene* scene,
    bool glbInput,
    const GlbMeshStage& stage,
    const std::string& glbPath,
    std::string* uvMode,
    size_t* writtenUvs,
    const LodInput* lods = nullptr,
    BakeStats* bakeStats = nullptr);

// Re-bake the emissive and occlusion slots for one material.  Kept out of
// main.cpp so the CLI stays inside the R8 size budget; the call site passes the
// same low/high arrays and bake options every other channel uses.
bool bakeExtraMaterialChannels(const Options& options,
    const std::map<int, ImageRgba>& emissiveImages,
    const std::map<int, ImageRgba>& occlusionImages,
    const std::vector<AutoRemesher::Vector3>& lowVertices,
    const std::vector<std::vector<size_t>>& lowFaces,
    const std::vector<std::vector<AutoRemesher::Vector2>>& lowFaceUvs,
    const std::vector<int>& lowMaterials,
    int material,
    const std::vector<AutoRemesher::Vector3>& highVertices,
    const std::vector<std::vector<size_t>>& highTriangles,
    const std::vector<std::vector<AutoRemesher::Vector2>>& highFaceUvs,
    const std::vector<int>& highFaceMaterials,
    const AutoRemesher::TextureBakeOptions& bakeOptions,
    std::vector<GltfMeshOutput::BakedTexture>* textures,
    std::string* error);

// Run the five channels for every material of one finished remesh, plus the
// OBJ/MTL write-back.  bakeMeshTextures() is the entry a caller wants: this is
// the channel loop underneath it, kept separate so an export option stays one
// hunk instead of threading through the orchestration.
int bakeMaterialTextures(const Options& options,
    const GltfScene& scene,
    AutoRemesher::AutoRemesher& remesher,
    bool glbInput,
    bool writeObjFile,
    bool writeGlbFile,
    const std::vector<int>& remeshedMaterials,
    bool haveRemeshedMaterials,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& normals,
    const std::string& objStem,
    const std::string& objDirectory,
    const std::vector<std::string>& materialNames,
    std::vector<GltfMeshOutput::BakedTexture>* bakedTextures,
    std::map<int, std::string>* materialBaseFiles,
    std::map<int, std::string>* materialNormalFiles,
    std::map<int, std::string>* materialOrmFiles = nullptr,
    std::map<int, std::string>* materialHeightFiles = nullptr,
    std::map<int, std::string>* materialIdFiles = nullptr,
    bool* wroteMtl = nullptr);

// Write <objStem>.mtl with newmtl/map_Kd/map_Bump (and map_Ka/map_Pr/map_Pm
// for ORM, disp / # map_id for standalone channels) from the baked files.
bool writeBakeMtl(const std::string& objStem,
    const std::vector<std::string>& materialNames,
    const std::map<int, std::string>& baseColorFiles,
    const std::map<int, std::string>& normalFiles,
    std::string* error,
    const std::map<int, std::string>* ormFiles = nullptr,
    const std::map<int, std::string>* heightFiles = nullptr,
    const std::map<int, std::string>* idFiles = nullptr,
    const std::map<int, std::string>* aoFiles = nullptr,
    const std::map<int, std::string>* curvatureFiles = nullptr,
    const std::map<int, std::string>* thicknessFiles = nullptr,
    const std::map<int, std::string>* bentNormalFiles = nullptr);

}
#endif
