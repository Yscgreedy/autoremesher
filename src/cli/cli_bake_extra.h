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

// Write <objStem>.mtl with newmtl/map_Kd/map_Bump from the baked files.
bool writeBakeMtl(const std::string& objStem,
    const std::vector<std::string>& materialNames,
    const std::map<int, std::string>& baseColorFiles,
    const std::map<int, std::string>& normalFiles,
    std::string* error);

}
#endif
