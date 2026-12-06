#ifndef AUTO_REMESHER_CLI_GLTF_TEXTURES_H
#define AUTO_REMESHER_CLI_GLTF_TEXTURES_H

#include "cli_gltf_scene.h"
#include "cli_image_io.h"

#include <map>
#include <string>

namespace cli {

// Decode each material's baseColorTexture into RGBA (already flipped to the
// bottom-left origin the baker uses).  Materials without a texture are absent.
bool loadMaterialTextureImages(const GltfScene& scene, const std::string& slot,
    std::map<int, ImageRgba>* images, std::string* error);
bool loadMaterialExtensionTextureImages(const GltfScene& scene,
    const std::string& extensionName,
    const std::string& slot,
    std::map<int, ImageRgba>* images,
    std::string* error);
bool loadMaterialBaseColorImages(const GltfScene& scene,
    std::map<int, ImageRgba>* images,
    std::string* error);

}
#endif
