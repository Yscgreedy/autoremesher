#include "cli_bake_extra.h"

#include <AutoRemesher/TextureBaker>

#include <fstream>
#include <set>

namespace cli {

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
    std::string* error)
{
    const std::pair<const std::map<int, ImageRgba>*, const char*> channels[] = {
        { &emissiveImages, "emissive" },
        { &occlusionImages, "occlusion" },
    };
    for (const auto& channel : channels) {
        const auto found = channel.first->find(material);
        if (found == channel.first->end())
            continue;
        AutoRemesher::BakeImage source;
        source.width = static_cast<size_t>(found->second.width);
        source.height = static_cast<size_t>(found->second.height);
        source.pixels = found->second.pixels;
        AutoRemesher::TextureBakeStats stats;
        AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeBaseColor(
            lowVertices, lowFaces, lowFaceUvs, lowMaterials, material,
            highVertices, highTriangles, highFaceUvs, highFaceMaterials,
            source, bakeOptions, &stats);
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
        GltfMeshOutput::BakedTexture texture;
        texture.material = material;
        texture.width = output.width;
        texture.height = output.height;
        texture.channel = channel.second;
        texture.png = std::move(png);
        textures->push_back(std::move(texture));
    }
    return true;
}

bool writeBakeMtl(const std::string& objStem,
    const std::vector<std::string>& materialNames,
    const std::map<int, std::string>& baseColorFiles,
    const std::map<int, std::string>& normalFiles,
    std::string* error)
{
    std::ofstream materialFile(objStem + ".mtl");
    if (!materialFile) {
        *error = "failed to write " + objStem + ".mtl";
        return false;
    }
    std::set<int> materials;
    for (const auto& entry : baseColorFiles)
        materials.insert(entry.first);
    for (const auto& entry : normalFiles)
        materials.insert(entry.first);
    for (const int material : materials) {
        const std::string name = (material >= 0 && static_cast<size_t>(material) < materialNames.size())
            ? materialNames[static_cast<size_t>(material)]
            : "material_" + std::to_string(material);
        materialFile << "newmtl " << name << "\nKd 1 1 1\n";
        const auto base = baseColorFiles.find(material);
        if (base != baseColorFiles.end())
            materialFile << "map_Kd " << base->second << "\n";
        const auto normal = normalFiles.find(material);
        if (normal != normalFiles.end())
            materialFile << "map_Bump " << normal->second << "\n";
    }
    if (!materialFile) {
        *error = "failed to write " + objStem + ".mtl";
        return false;
    }
    return true;
}


} // namespace cli
