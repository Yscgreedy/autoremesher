#include "cli_bake_pbr_ext.h"

#include "cli_gltf_textures.h"

#include <cstring>
#include <string_view>

namespace cli {

const std::vector<ExtendedPbrSlotSpec>& extendedPbrSlots()
{
    static const std::vector<ExtendedPbrSlotSpec> slots = {
        { "KHR_materials_sheen", "sheenColorTexture",
            "ext:KHR_materials_sheen:sheenColorTexture",
            "extensions.KHR_materials_sheen.sheenColorTexture",
            AutoRemesher::BakeChannel::Emissive },
        { "KHR_materials_sheen", "sheenRoughnessTexture",
            "ext:KHR_materials_sheen:sheenRoughnessTexture",
            "extensions.KHR_materials_sheen.sheenRoughnessTexture",
            AutoRemesher::BakeChannel::MetallicRoughness },
        { "KHR_materials_clearcoat", "clearcoatTexture",
            "ext:KHR_materials_clearcoat:clearcoatTexture",
            "extensions.KHR_materials_clearcoat.clearcoatTexture",
            AutoRemesher::BakeChannel::MetallicRoughness },
        { "KHR_materials_clearcoat", "clearcoatRoughnessTexture",
            "ext:KHR_materials_clearcoat:clearcoatRoughnessTexture",
            "extensions.KHR_materials_clearcoat.clearcoatRoughnessTexture",
            AutoRemesher::BakeChannel::MetallicRoughness },
        { "KHR_materials_clearcoat", "clearcoatNormalTexture",
            "ext:KHR_materials_clearcoat:clearcoatNormalTexture",
            "extensions.KHR_materials_clearcoat.clearcoatNormalTexture",
            AutoRemesher::BakeChannel::TangentNormalTransfer },
        { "KHR_materials_transmission", "transmissionTexture",
            "ext:KHR_materials_transmission:transmissionTexture",
            "extensions.KHR_materials_transmission.transmissionTexture",
            AutoRemesher::BakeChannel::MetallicRoughness },
        { "KHR_materials_volume", "thicknessTexture",
            "ext:KHR_materials_volume:thicknessTexture",
            "extensions.KHR_materials_volume.thicknessTexture",
            AutoRemesher::BakeChannel::MetallicRoughness },
        { "KHR_materials_specular", "specularTexture",
            "ext:KHR_materials_specular:specularTexture",
            "extensions.KHR_materials_specular.specularTexture",
            AutoRemesher::BakeChannel::MetallicRoughness },
        { "KHR_materials_specular", "specularColorTexture",
            "ext:KHR_materials_specular:specularColorTexture",
            "extensions.KHR_materials_specular.specularColorTexture",
            AutoRemesher::BakeChannel::Emissive },
        { "KHR_materials_anisotropy", "anisotropyTexture",
            "ext:KHR_materials_anisotropy:anisotropyTexture",
            "extensions.KHR_materials_anisotropy.anisotropyTexture",
            AutoRemesher::BakeChannel::AnisotropyTransfer },
    };
    return slots;
}

bool loadExtendedPbrTextureImages(const GltfScene& scene,
    std::vector<std::map<int, ImageRgba>>* slotImages,
    std::string* error)
{
    const std::vector<ExtendedPbrSlotSpec>& slots = extendedPbrSlots();
    slotImages->assign(slots.size(), {});
    for (size_t i = 0; i < slots.size(); ++i) {
        if (!loadMaterialExtensionTextureImages(scene, slots[i].extensionName,
                slots[i].slotName, &(*slotImages)[i], error)) {
            return false;
        }
    }
    return true;
}

bool bakeExtendedPbrChannels(const Options& options,
    const std::vector<std::map<int, ImageRgba>>& slotImages,
    const AutoRemesher::TextureBakeInput& baseInput,
    int material,
    const AutoRemesher::TextureBakeOptions& bakeOptions,
    std::vector<GltfMeshOutput::BakedTexture>* textures,
    std::string* error,
    const AutoRemesher::BakeProjectionCache* projectionCache)
{
    const std::vector<ExtendedPbrSlotSpec>& slots = extendedPbrSlots();
    if (slotImages.size() != slots.size() || nullptr == textures)
        return true;

    AutoRemesher::TextureBakeInput input = baseInput;
    input.material = material;

    for (size_t i = 0; i < slots.size(); ++i) {
        if (options.bakeThickness
            && 0 == std::strcmp(slots[i].extensionName, "KHR_materials_volume")
            && 0 == std::strcmp(slots[i].slotName, "thicknessTexture")) {
            continue;
        }
        const auto found = slotImages[i].find(material);
        if (found == slotImages[i].end())
            continue;
        const AutoRemesher::BakeImage source {
            .width = static_cast<size_t>(found->second.width),
            .height = static_cast<size_t>(found->second.height),
            .pixels = found->second.pixels,
        };
        input.source = &source;
        AutoRemesher::TextureBakeStats stats;
        AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeChannel(
            slots[i].bakeChannel, input, bakeOptions, &stats, projectionCache);
        if (!baked.valid())
            continue;
        ImageRgba output;
        output.width = static_cast<int>(baked.width);
        output.height = static_cast<int>(baked.height);
        output.pixels = std::move(baked.pixels);
        flipImageVertically(&output);
        std::vector<uint8_t> png;
        if (!encodePngRgba(output, &png, error))
            return false;
        GltfMeshOutput::BakedTexture texture {
            .material = material,
            .width = output.width,
            .height = output.height,
            .channel = slots[i].bakedChannelName,
            .png = std::move(png),
        };
        textures->push_back(std::move(texture));
    }
    return true;
}

bool bindExtendedPbrBakedTexture(JsonValue* material,
    const std::string& channel,
    long long textureIndex,
    std::string* usedExtension)
{
    if (nullptr == material || !material->isObject())
        return false;
    const std::string_view view(channel);
    if (!view.starts_with("ext:"))
        return false;
    const size_t sep = view.find(':', 4);
    if (sep == std::string_view::npos || sep <= 4 || sep + 1 >= view.size())
        return false;
    const std::string_view extensionName = view.substr(4, sep - 4);
    const std::string_view slotName = view.substr(sep + 1);

    JsonValue* matExt = material->find("extensions");
    if (nullptr == matExt || !matExt->isObject())
        matExt = &material->set("extensions", JsonValue::makeObject());
    JsonValue* extObj = matExt->find(extensionName);
    if (nullptr == extObj || !extObj->isObject())
        extObj = &matExt->set(extensionName, JsonValue::makeObject());

    JsonValue* slotObj = extObj->find(slotName);
    if (nullptr != slotObj && slotObj->isObject()) {
        slotObj->set("index", JsonValue::makeInt(textureIndex));
        // Re-baked atlases always live in TEXCOORD_0 without UV transforms.
        slotObj->remove("texCoord");
        if (JsonValue* slotExt = slotObj->find("extensions"); nullptr != slotExt && slotExt->isObject()) {
            slotExt->remove("KHR_texture_transform");
            if (slotExt->members.empty())
                slotObj->remove("extensions");
        }
    } else {
        JsonValue reference = JsonValue::makeObject();
        reference.set("index", JsonValue::makeInt(textureIndex));
        extObj->set(slotName, std::move(reference));
    }

    if (nullptr != usedExtension)
        *usedExtension = std::string(extensionName);
    return true;
}

void recordGltfExtensionsUsed(JsonValue* document,
    const std::vector<std::string>& usedExtensions)
{
    if (nullptr == document || !document->isObject() || usedExtensions.empty())
        return;
    JsonValue* extUsed = document->find("extensionsUsed");
    if (nullptr == extUsed || !extUsed->isArray())
        extUsed = &document->set("extensionsUsed", JsonValue::makeArray());
    for (const std::string& extName : usedExtensions) {
        if (extName.empty())
            continue;
        bool hasExt = false;
        for (size_t ei = 0; ei < extUsed->size(); ++ei) {
            if (extUsed->at(ei).isString() && extUsed->at(ei).text == extName) {
                hasExt = true;
                break;
            }
        }
        if (!hasExt)
            extUsed->push(JsonValue::makeString(extName));
    }
}

} // namespace cli
