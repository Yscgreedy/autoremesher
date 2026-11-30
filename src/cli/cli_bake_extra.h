#ifndef AUTO_REMESHER_CLI_BAKE_EXTRA_H
#define AUTO_REMESHER_CLI_BAKE_EXTRA_H

#include "cli_gltf_scene.h"
#include "cli_image_io.h"
#include "cli_internal.h"

#include <AutoRemesher/TextureBaker>

#include <map>
#include <string>
#include <vector>

namespace cli {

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

// Run the whole material bake stage for a finished remesh: base colour,
// tangent-space normal, metallicRoughness, emissive and occlusion per material,
// plus the OBJ/MTL write-back.  A no-op when --bake-textures is absent.
// Returns 0, or the process exit code the CLI should return.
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
    std::map<int, std::string>* materialNormalFiles);

// Write <objStem>.mtl with newmtl/map_Kd/map_Bump from the baked files.
bool writeBakeMtl(const std::string& objStem,
    const std::vector<std::string>& materialNames,
    const std::map<int, std::string>& baseColorFiles,
    const std::map<int, std::string>& normalFiles,
    std::string* error);

}
#endif
