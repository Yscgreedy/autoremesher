#ifndef AUTO_REMESHER_CLI_BAKE_PBR_EXT_H
#define AUTO_REMESHER_CLI_BAKE_PBR_EXT_H

#include "cli_gltf_scene.h"
#include "cli_image_io.h"
#include "cli_internal.h"
#include "cli_json.h"

#include <AutoRemesher/TextureBaker>

#include <map>
#include <string>
#include <vector>

namespace cli {

// Descriptor for one glTF 2.0 PBR material extension texture slot re-baked onto
// the remeshed UV atlas (#101).
struct ExtendedPbrSlotSpec {
    const char* extensionName;
    const char* slotName;
    // Encoded in GltfMeshOutput::BakedTexture::channel as "ext:<extension>:<slot>".
    const char* bakedChannelName;
    // Key used by bakeChannels() / plannedBakeImages() for BakeBudget accounting.
    const char* budgetSlotKey;
    AutoRemesher::BakeChannel bakeChannel;
};

// Single source of truth for all supported glTF 2.0 extended PBR texture slots.
const std::vector<ExtendedPbrSlotSpec>& extendedPbrSlots();

// Decode every extended PBR texture present on any material in `scene`.
// Indexed in lockstep with extendedPbrSlots(); materials without a source texture
// in a given slot are absent from that slot's map.
bool loadExtendedPbrTextureImages(const GltfScene& scene,
    std::vector<std::map<int, ImageRgba>>* slotImages,
    std::string* error);

// Re-bake all present extended PBR texture slots for one material using
// TextureBaker::bakeChannel().  Skips slots with no source texture (factor-only
// extensions are untouched).  When options.bakeThickness is active, skips
// KHR_materials_volume.thicknessTexture so the geometric thickness pass owns it.
bool bakeExtendedPbrChannels(const Options& options,
    const std::vector<std::map<int, ImageRgba>>& slotImages,
    const AutoRemesher::TextureBakeInput& baseInput,
    int material,
    const AutoRemesher::TextureBakeOptions& bakeOptions,
    std::vector<GltfMeshOutput::BakedTexture>* textures,
    std::string* error,
    const AutoRemesher::BakeProjectionCache* projectionCache = nullptr);

// Bind a baked extended PBR texture ("ext:<extension>:<slot>") onto `material`.
// Returns true if `channel` matched an extended PBR slot; sets `usedExtension`
// to the extension name so the exporter can ensure it appears in extensionsUsed.
// Preserves non-UV properties on an existing textureInfo (e.g. clearcoatNormal
// scale) while updating `index` and clearing stale `texCoord` / UV transforms.
bool bindExtendedPbrBakedTexture(JsonValue* material,
    const std::string& channel,
    long long textureIndex,
    std::string* usedExtension);

// Ensure every non-empty extension name in `usedExtensions` appears once in
// `document["extensionsUsed"]`.
void recordGltfExtensionsUsed(JsonValue* document,
    const std::vector<std::string>& usedExtensions);

} // namespace cli
#endif
