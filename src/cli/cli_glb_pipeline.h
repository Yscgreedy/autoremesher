#ifndef AUTO_REMESHER_CLI_GLB_PIPELINE_H
#define AUTO_REMESHER_CLI_GLB_PIPELINE_H

#include "cli_gltf_scene.h"
#include "cli_internal.h"
#include "cli_options.h"

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/TangentSpace>

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace cli {

struct BakeStats;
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
    // Optional per-corner normals (#100); null keeps the per-vertex channel.
    const std::vector<std::vector<AutoRemesher::Vector3>>* faceCornerNormals = nullptr;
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
    const std::vector<std::vector<AutoRemesher::UvTangent>>* faceTangents = nullptr;
    // Names for the material placeholders a document without a materials array
    // needs; the GLB writer fills the entries the document is missing.
    const std::vector<std::string>* materialNames = nullptr;
    const std::vector<int>* faceGroupIds = nullptr;
    const std::vector<std::string>* groupNames = nullptr;
    std::string uvMode = "none";
    size_t* uvChartGroupCount = nullptr;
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

} // namespace cli

#endif // AUTO_REMESHER_CLI_GLB_PIPELINE_H
