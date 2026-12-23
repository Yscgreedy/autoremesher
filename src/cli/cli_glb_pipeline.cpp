#include "cli_glb_pipeline.h"

#include "cli_gltf_attributes.h"
#include "cli_report.h"

#include <AutoRemesher/TangentSpace>

#include <cstdio>

namespace cli {

namespace {

    // glTF wants a TANGENT on a normal-mapped mesh, and the frame at a UV seam
    // belongs to the corner, not the vertex.  Computed from the same arrays the
    // OBJ writer emits, so the two outputs agree.
    std::vector<std::vector<std::array<double, 4>>> computeFaceTangents(
        const std::vector<AutoRemesher::Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<AutoRemesher::Vector2>& vertexUvs,
        const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
        const std::vector<AutoRemesher::Vector3>& normals,
        const std::vector<std::vector<AutoRemesher::Vector3>>* faceCornerNormals,
        const std::vector<std::vector<AutoRemesher::UvTangent>>* bakedTangents)
    {
        std::vector<std::vector<std::array<double, 4>>> faceTangents;
        if (faceUvs.empty() || normals.empty())
            return faceTangents;
        const auto computedTangents = bakedTangents ? std::vector<std::vector<AutoRemesher::UvTangent>>()
                                                    : AutoRemesher::TangentSpace::computeFaceCorners(
                                                          vertices, faces, faceUvs, vertexUvs, normals, faceCornerNormals);
        const auto& cornerTangents = bakedTangents ? *bakedTangents : computedTangents;
        if (cornerTangents.size() != faces.size())
            return faceTangents;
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
        return faceTangents;
    }

}

void GltfMeshOutput::bindSkinFrom(const AutoRemesher::AutoRemesher& remesher)
{
    const size_t count = vertices ? vertices->size() : 0;
    const bool primary = count != 0 && remesher.remeshedVertexJoints().size() == count
        && remesher.remeshedVertexWeights().size() == count;
    const bool secondary = primary && remesher.remeshedVertexJoints2().size() == count
        && remesher.remeshedVertexWeights2().size() == count;
    joints = primary ? &remesher.remeshedVertexJoints() : nullptr;
    weights = primary ? &remesher.remeshedVertexWeights() : nullptr;
    joints2 = secondary ? &remesher.remeshedVertexJoints2() : nullptr;
    weights2 = secondary ? &remesher.remeshedVertexWeights2() : nullptr;
}

int writeRemeshedGlb(const Options& options,
    GltfScene* scene,
    bool glbInput,
    const GlbMeshStage& stage,
    const std::string& glbPath,
    std::string* uvMode,
    size_t* writtenUvs,
    const LodInput* lods,
    BakeStats* bakeStats)
{
    if (nullptr == scene || nullptr == stage.remesher || nullptr == stage.faceUvs || nullptr == stage.normals)
        return 3;
    const std::vector<AutoRemesher::Vector3>& vertices = stage.remesher->remeshedVertices();
    const std::vector<std::vector<size_t>>& faces = stage.remesher->remeshedQuads();
    const std::vector<AutoRemesher::Vector2>& vertexUvs = stage.remesher->remeshedVertexUvs();
    const std::vector<std::vector<std::array<double, 4>>> faceTangents = computeFaceTangents(
        vertices, faces, vertexUvs, *stage.faceUvs, *stage.normals, stage.faceCornerNormals, stage.faceTangents);

    GltfMeshOutput meshOut {
        .vertices = &vertices,
        .faces = &faces,
        .vertexUvs = &vertexUvs,
        .faceUvs = stage.faceUvs,
        .normals = stage.normals,
        .faceCornerNormals = stage.faceCornerNormals,
        .faceMaterialIds = stage.faceMaterialIds,
        .materialNames = (nullptr != stage.materialNames && !stage.materialNames->empty())
            ? stage.materialNames
            : nullptr,
        .faceGroupIds = stage.faceGroupIds,
        .groupNames = (nullptr != stage.groupNames && !stage.groupNames->empty())
            ? stage.groupNames
            : nullptr,
        .faceTangents = !faceTangents.empty() ? &faceTangents : nullptr,
        .bakedTextures = (nullptr != stage.bakedTextures && !stage.bakedTextures->empty())
            ? stage.bakedTextures
            : nullptr,
        .uvMode = stage.uvMode,
        .gltfQuantize = options.gltfQuantize,
        .gltfCompress = options.gltfCompress,
        .uvChartGroupCount = stage.uvChartGroupCount,
    };
    meshOut.bindSkinFrom(*stage.remesher);
    // COLOR_0 and the morph targets are re-derived from the source document on
    // every write, so they belong to this stage: the two callers used to carry
    // the same three blocks of glue to get them here.
    GltfTransferredAttributes transferred;
    if (glbInput) {
        transferGltfVertexAttributes(*scene, vertices, *stage.normals, faces,
            stage.faceMaterialIds, &stage.remesher->remeshedVertexSourceHits(),
            options.transferTexcoord1, &transferred);
        if (!transferred.vertexColors.empty()) {
            meshOut.vertexColors = &transferred.vertexColors;
            meshOut.vertexColorComponents = transferred.vertexColorComponents;
        }
        if (!transferred.morphTargets.empty())
            meshOut.morphTargets = &transferred.morphTargets;
        if (!transferred.vertexUvs1.empty())
            meshOut.vertexUvs1 = &transferred.vertexUvs1;
        if (!transferred.customAttributes.empty())
            meshOut.customAttributes = &transferred.customAttributes;
    }

    std::string error;
    ExportFileError fileError;
    std::string localUvMode = "none";
    size_t localUvs = 0;
    std::string* outUvMode = nullptr != uvMode ? uvMode : &localUvMode;
    size_t* outWrittenUvs = nullptr != writtenUvs ? writtenUvs : &localUvs;
    bool wroteGlb = false;
    if (nullptr == lods || options.lodRatios.empty()) {
        wroteGlb = writeGltfScene(glbPath, scene, meshOut, &error, outUvMode, outWrittenUvs, &fileError);
    } else {
        // The chain re-remeshes the input this run already holds, and clones the
        // document per level, so scene stays unpatched here.
        wroteGlb = 0 == writeGltfLods(options, glbPath, *scene, *lods, meshOut, &error, outUvMode, outWrittenUvs, bakeStats, &fileError);
    }
    if (!wroteGlb) {
        emitExportError(options, error, fileError);
        return 3;
    }
    // glTF requires JOINTS_0/WEIGHTS_0 on a mesh a node draws through a skin.
    // A mesh without them detaches the target node's skin (the skins[] and
    // animations[] blocks stay intact); say so, because a silent detach reads as
    // "the exporter lost my rig".
    if (glbInput && scene->hasSkinning && nullptr == meshOut.joints) {
        emitWarning(options, "glb_skin_reference_detached",
            "the output mesh has no transferred skin weights yet, so node.skin was detached; "
            "the skins[] and animations[] blocks are preserved verbatim",
            0, "expect JOINTS_0/WEIGHTS_0 and a re-bound node in the skin-transfer milestone");
    }
    return 0;
}

} // namespace cli
