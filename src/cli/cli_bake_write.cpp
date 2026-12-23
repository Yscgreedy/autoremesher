/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */

#include "cli_bake_write.h"

#include <array>
#include <fstream>
#include <set>
#include <string_view>

namespace cli {

bool encodeBakeAtlasPng(ImageRgba image, std::vector<uint8_t>* gltfPng,
    std::vector<uint8_t>* objPng, std::string* error)
{
    if (gltfPng && !encodePngRgba(image, gltfPng, error))
        return false;
    if (objPng) {
        flipImageVertically(&image);
        if (!encodePngRgba(image, objPng, error))
            return false;
    }
    return true;
}

bool writeBakeMtl(const std::string& objStem,
    const std::vector<std::string>& materialNames,
    const std::map<int, std::string>& baseColorFiles,
    const std::map<int, std::string>& normalFiles,
    std::string* error,
    const std::map<int, std::string>* ormFiles,
    const std::map<int, std::string>* heightFiles,
    const std::map<int, std::string>* idFiles,
    const std::map<int, std::string>* aoFiles,
    const std::map<int, std::string>* curvatureFiles,
    const std::map<int, std::string>* thicknessFiles,
    const std::map<int, std::string>* bentNormalFiles)
{
    std::ofstream materialFile(objStem + ".mtl");
    if (!materialFile) {
        *error = "failed to write " + objStem + ".mtl";
        return false;
    }
    enum class TextureUse {
        Always,
        WhenNoPackedOrm,
    };
    struct MaterialTexture {
        const std::map<int, std::string>* files;
        std::array<std::string_view, 3> directives;
        TextureUse use = TextureUse::Always;
    };

    // Packed ORM stores occlusion (R), roughness (G), and metallic (B) in
    // one file. Standalone AO must not override the packed occlusion channel.
    const std::array textures {
        MaterialTexture { &baseColorFiles, { "map_Kd" } },
        MaterialTexture { &normalFiles, { "map_Bump" } },
        MaterialTexture { ormFiles, { "map_Ka", "map_Pr", "map_Pm" } },
        MaterialTexture { aoFiles, { "map_Ka" }, TextureUse::WhenNoPackedOrm },
        MaterialTexture { heightFiles, { "disp" } },
        MaterialTexture { idFiles, { "# map_id" } },
        MaterialTexture { curvatureFiles, { "# map_curvature" } },
        MaterialTexture { thicknessFiles, { "# map_thickness" } },
        MaterialTexture { bentNormalFiles, { "# map_bentnormal" } },
    };

    std::set<int> materials;
    for (const auto& texture : textures) {
        if (nullptr != texture.files) {
            for (const auto& file : *texture.files)
                materials.insert(file.first);
        }
    }
    for (const int material : materials) {
        const std::string name = (material >= 0 && static_cast<size_t>(material) < materialNames.size())
            ? materialNames[static_cast<size_t>(material)]
            : "material_" + std::to_string(material);
        materialFile << "newmtl " << name << "\nKd 1 1 1\n";

        const bool hasPackedOrm = nullptr != ormFiles && ormFiles->contains(material);
        for (const auto& texture : textures) {
            if (nullptr == texture.files || (hasPackedOrm && texture.use == TextureUse::WhenNoPackedOrm))
                continue;
            const auto file = texture.files->find(material);
            if (file == texture.files->end())
                continue;
            for (const auto directive : texture.directives) {
                if (!directive.empty())
                    materialFile << directive << ' ' << file->second << '\n';
            }
        }
    }
    if (!materialFile) {
        *error = "failed to write " + objStem + ".mtl";
        return false;
    }
    return true;
}

JsonValue bakeStatsJson(const Options& options, const BakeStats& stats)
{
    const bool requested = options.bakeTextures || options.hasGeometricBakeChannels();
    JsonValue out = JsonValue::makeObject();
    out.set("materials", JsonValue::makeUInt(stats.textures));
    out.set("resolution", JsonValue::makeInt(options.bakeResolution));
    out.set("requested", JsonValue::makeBool(requested));
    out.set("geomChannels", JsonValue::makeUInt(stats.geomChannels));
    if (!stats.boneIdImages.empty()) {
        JsonValue images = JsonValue::makeArray();
        for (const auto& image : stats.boneIdImages) {
            JsonValue record = JsonValue::makeObject();
            record.set("filename", JsonValue::makeString(image.filename));
            record.set("resolution", JsonValue::makeUInt(image.resolution));
            images.push(std::move(record));
        }
        out.set("boneIdImages", std::move(images));
    }
    if (stats.sharedUvLevels > 0) {
        out.set("lodBakeMode", JsonValue::makeString("shared"));
        JsonValue shared = JsonValue::makeObject();
        shared.set("levels", JsonValue::makeUInt(stats.sharedUvLevels));
        shared.set("faces", JsonValue::makeUInt(stats.sharedUvFaces));
        shared.set("seamCrossings", JsonValue::makeUInt(stats.sharedUvSeamCrossings));
        shared.set("fallbackFaces", JsonValue::makeUInt(stats.sharedUvFallbackFaces));
        shared.set("clampedCorners", JsonValue::makeUInt(stats.sharedUvClampedCorners));
        shared.set("meanDistortion", JsonValue::makeFixed(stats.sharedUvMeanDistortion, 4));
        shared.set("maxDistortion", JsonValue::makeFixed(stats.sharedUvMaxDistortion, 4));
        out.set("sharedUv", std::move(shared));
    }
    return out;
}

JsonValue bakeRunStatsJson(const Options& options, const BakeStats& stats)
{
    JsonValue out = bakeStatsJson(options, stats);
    out.set("meshes", JsonValue::makeUInt(stats.meshes));
    out.set("pixels", JsonValue::makeUInt(stats.pixels));
    out.set("budget", JsonValue::makeUInt(stats.budgetTexels));
    out.set("truncated", JsonValue::makeBool(stats.truncated));
    return out;
}

} // namespace cli
