#include "cli_gltf_textures.h"

#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace cli {

namespace {

    bool materialUsesSecondUv(const JsonValue& node)
    {
        for (const auto& [key, child] : node.members) {
            if (key == "extras")
                continue;
            if ((key.ends_with("Texture") || key == "texture") && child.find("index")) {
                const JsonValue* uv = child.find("texCoord");
                const JsonValue* extensions = child.find("extensions");
                const JsonValue* transform = extensions ? extensions->find("KHR_texture_transform") : nullptr;
                const JsonValue* overrideUv = transform ? transform->find("texCoord") : nullptr;
                // Keep both the base coordinate set and the transform-aware one valid.
                if ((uv && uv->asInt() == 1) || (overrideUv && overrideUv->asInt() == 1))
                    return true;
            }
            if (materialUsesSecondUv(child))
                return true;
        }
        for (const auto& child : node.items) {
            if (materialUsesSecondUv(child))
                return true;
        }
        return false;
    }

    bool decodeDataUri(std::string_view uri, std::vector<uint8_t>* bytes)
    {
        const size_t marker = uri.find(";base64,");
        if (marker == std::string_view::npos)
            return false;
        const std::string_view text = uri.substr(marker + 8);
        static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        int values[256];
        for (int i = 0; i < 256; ++i)
            values[i] = -1;
        for (int i = 0; i < 64; ++i)
            values[static_cast<unsigned char>(alphabet[i])] = i;
        int accumulator = 0;
        int bits = 0;
        for (const char c : text) {
            if (c == '=')
                break;
            const int value = values[static_cast<unsigned char>(c)];
            if (value < 0)
                continue;
            accumulator = (accumulator << 6) | value;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                bytes->push_back(static_cast<uint8_t>((accumulator >> bits) & 0xFF));
            }
        }
        return true;
    }

}

namespace {

    bool decodeMaterialTextureReference(const GltfScene& scene,
        size_t materialIndex,
        const JsonValue* reference,
        const JsonValue* textures,
        const JsonValue* sourceImages,
        BakeSourceImages* images,
        std::string* error)
    {
        if (nullptr == reference || !reference->isObject())
            return true;
        const JsonValue* textureIndex = reference->find("index");
        if (nullptr == textureIndex || nullptr == textures || !textures->isArray())
            return true;
        const size_t texture = static_cast<size_t>(textureIndex->asInt(-1));
        if (texture >= textures->size())
            return true;
        const JsonValue* source = textures->at(texture).find("source");
        if (nullptr == source || nullptr == sourceImages || !sourceImages->isArray())
            return true;
        const size_t imageIndex = static_cast<size_t>(source->asInt(-1));
        if (imageIndex >= sourceImages->size())
            return true;
        const JsonValue& image = sourceImages->at(imageIndex);
        std::vector<uint8_t> decodedUriBytes;
        std::span<const uint8_t> imageBytes;
        const JsonValue* viewIndex = image.find("bufferView");
        if (nullptr != viewIndex) {
            const JsonValue* views = scene.json.find("bufferViews");
            if (nullptr == views || !views->isArray() || static_cast<size_t>(viewIndex->asInt(-1)) >= views->size())
                return true;
            const JsonValue& view = views->at(static_cast<size_t>(viewIndex->asInt(-1)));
            const long long offset = nullptr != view.find("byteOffset") ? view.find("byteOffset")->asInt(0) : 0;
            const long long length = nullptr != view.find("byteLength") ? view.find("byteLength")->asInt(0) : 0;
            if (offset < 0 || length <= 0 || static_cast<size_t>(offset + length) > scene.bin.size())
                return true;
            imageBytes = std::span<const uint8_t>(scene.bin).subspan(
                static_cast<size_t>(offset), static_cast<size_t>(length));
        } else {
            const JsonValue* uri = image.find("uri");
            if (nullptr == uri || !uri->isString())
                return true;
            if (std::string_view(uri->text).starts_with("data:")) {
                if (!decodeDataUri(uri->text, &decodedUriBytes))
                    return true;
                imageBytes = decodedUriBytes;
            } else {
                *error = "external image URIs are not supported for baking (" + uri->text + ")";
                return false;
            }
        }
        ImageRgba decoded;
        std::string decodeError;
        if (!decodeImageRgba(imageBytes, &decoded, &decodeError)) {
            *error = "material " + std::to_string(materialIndex) + ": " + decodeError;
            return false;
        }
        const JsonValue* samplers = scene.json.find("samplers");
        const JsonValue* samplerIndex = textures->at(texture).find("sampler");
        const auto samplerId = static_cast<size_t>(samplerIndex ? samplerIndex->asInt(-1) : -1);
        const JsonValue* sampler = samplers && samplers->isArray() && samplerId < samplers->size()
            ? &samplers->at(samplerId)
            : nullptr;
        const auto wrapMode = [sampler](const char* axis) {
            using AutoRemesher::BakeAddressMode;
            const JsonValue* value = sampler ? sampler->find(axis) : nullptr;
            switch (value ? value->asInt(10497) : 10497) {
            case 33071:
                return BakeAddressMode::ClampToEdge;
            case 33648:
                return BakeAddressMode::MirroredRepeat;
            default:
                return BakeAddressMode::Repeat;
            }
        };
        // glTF maps v=0 to the first (top) row.  Match the unmodified TEXCOORD
        // values passed to the baker rather than flipping the decoded pixels.
        (*images)[static_cast<int>(materialIndex)] = AutoRemesher::BakeImage {
            .width = static_cast<size_t>(decoded.width),
            .height = static_cast<size_t>(decoded.height),
            .pixels = std::move(decoded.pixels),
            .wrapU = wrapMode("wrapS"),
            .wrapV = wrapMode("wrapT"),
        };
        return true;
    }

}

bool loadMaterialTextureImages(const GltfScene& scene, const std::string& slot,
    BakeSourceImages* images,
    std::string* error)
{
    images->clear();
    const JsonValue* materials = scene.json.find("materials");
    const JsonValue* textures = scene.json.find("textures");
    const JsonValue* sourceImages = scene.json.find("images");
    if (nullptr == materials || !materials->isArray())
        return true;
    for (size_t materialIndex = 0; materialIndex < materials->size(); ++materialIndex) {
        const JsonValue* pbr = materials->at(materialIndex).find("pbrMetallicRoughness");
        // glTF puts baseColor and metallicRoughness inside pbrMetallicRoughness,
        // normalTexture and occlusionTexture on the material itself.
        const JsonValue* reference = nullptr != pbr ? pbr->find(slot) : nullptr;
        if (nullptr == reference)
            reference = materials->at(materialIndex).find(slot);
        if (!decodeMaterialTextureReference(scene, materialIndex, reference, textures, sourceImages, images, error))
            return false;
    }
    return true;
}

bool loadMaterialExtensionTextureImages(const GltfScene& scene,
    const std::string& extensionName,
    const std::string& slot,
    BakeSourceImages* images,
    std::string* error)
{
    images->clear();
    const JsonValue* materials = scene.json.find("materials");
    const JsonValue* textures = scene.json.find("textures");
    const JsonValue* sourceImages = scene.json.find("images");
    if (nullptr == materials || !materials->isArray())
        return true;
    for (size_t materialIndex = 0; materialIndex < materials->size(); ++materialIndex) {
        const JsonValue* extensions = materials->at(materialIndex).find("extensions");
        if (nullptr == extensions || !extensions->isObject())
            continue;
        const JsonValue* extObj = extensions->find(extensionName);
        if (nullptr == extObj || !extObj->isObject())
            continue;
        const JsonValue* reference = extObj->find(slot);
        if (!decodeMaterialTextureReference(scene, materialIndex, reference, textures, sourceImages, images, error))
            return false;
    }
    return true;
}

int materialRequiringSecondUv(const GltfScene& scene, size_t meshIndex)
{
    const JsonValue* meshes = scene.json.find("meshes");
    const JsonValue* materials = scene.json.find("materials");
    if (!meshes || meshIndex >= meshes->size() || !materials)
        return -1;
    const JsonValue* primitives = meshes->at(meshIndex).find("primitives");
    if (!primitives)
        return -1;
    for (const auto& primitive : primitives->items) {
        const auto* material = primitive.find("material");
        const auto index = material ? material->asInt(-1) : -1;
        if (index >= 0 && static_cast<size_t>(index) < materials->size()
            && materialUsesSecondUv(materials->at(static_cast<size_t>(index))))
            return static_cast<int>(index);
    }
    return -1;
}

bool loadMaterialBaseColorImages(const GltfScene& scene,
    BakeSourceImages* images,
    std::string* error)
{
    return loadMaterialTextureImages(scene, "baseColorTexture", images, error);
}

} // namespace cli
