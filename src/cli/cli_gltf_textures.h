#ifndef AUTO_REMESHER_CLI_GLTF_TEXTURES_H
#define AUTO_REMESHER_CLI_GLTF_TEXTURES_H

#include "cli_gltf_scene.h"
#include "cli_image_io.h"

#include <AutoRemesher/TextureBaker>

#include <map>
#include <string>

namespace cli {

int materialRequiringSecondUv(const GltfScene& scene, size_t meshIndex);

using BakeSourceImages = std::map<int, AutoRemesher::BakeImage>;

// Decode each slot with its source sampler's addressing and glTF's top-first
// row order.  Materials without a texture in the slot are absent.
bool loadMaterialTextureImages(const GltfScene& scene, const std::string& slot,
    BakeSourceImages* images, std::string* error);
bool loadMaterialExtensionTextureImages(const GltfScene& scene,
    const std::string& extensionName,
    const std::string& slot,
    BakeSourceImages* images,
    std::string* error);
bool loadMaterialBaseColorImages(const GltfScene& scene,
    BakeSourceImages* images,
    std::string* error);

}
#endif
