#include "cli_bake_extra.h"

#include "cli_gltf_textures.h"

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
    std::map<int, std::string>* materialNormalFiles)
{
    if (!options.bakeTextures)
        return 0;
    std::string error;
    if (!glbInput || (!writeGlbFile && !writeObjFile)) {
        emitWarning(options, "bake_textures_requires_glb",
            "--bake-textures needs a textured .glb input and a .glb or .obj output; nothing was baked",
            0, "pass --output out.glb or out.obj");
        return 0;
    }
    if (scene.triangles.empty() || scene.faceUvs.empty()) {
        emitWarning(options, "bake_no_source_uvs",
            "the input scene carries no high-poly UVs, so there is nothing to resample",
            0, "export the source with TEXCOORD_0 (the GLB importer reads it)");
        return 0;
    }
    std::map<int, ImageRgba> materialImages;
    std::map<int, ImageRgba> metallicRoughnessImages;
    std::map<int, ImageRgba> emissiveImages;
    std::map<int, ImageRgba> occlusionImages;
    if (!loadMaterialBaseColorImages(scene, &materialImages, &error)
        || !loadMaterialTextureImages(scene, "metallicRoughnessTexture",
            &metallicRoughnessImages, &error)
        || !loadMaterialTextureImages(scene, "emissiveTexture",
            &emissiveImages, &error)
        || !loadMaterialTextureImages(scene, "occlusionTexture",
            &occlusionImages, &error)) {
        if (options.json)
            emitLine(errorEvent(error));
        fprintf(stderr, "error: %s\n", error.c_str());
        return 3;
    }
    std::set<int> materials;
    if (haveRemeshedMaterials) {
        for (const int material : remeshedMaterials)
            materials.insert(material);
    }
    for (const int material : materials) {
        if (material < 0)
            continue;
        const auto found = materialImages.find(material);
        // A slot with no baseColorTexture of its own keeps its baseColorFactor:
        // resampling a sibling's image onto it would multiply that factor by
        // another material's colours.  Only the base-colour section is skipped,
        // so a slot that has a normal or an MR map but no base colour still gets
        // those baked.
        const bool bakeBaseColor = found != materialImages.end() || materialImages.empty();
        // Shared by every channel of this material, so it outlives the
        // base-colour section.
        AutoRemesher::TextureBakeOptions bakeOptions;
        bakeOptions.resolution = options.bakeResolution;
        if (bakeBaseColor) {
            ImageRgba source;
            if (found != materialImages.end()) {
                source = found->second;
            } else {
                // A scene with no baseColorTexture anywhere keeps the historical
                // white bake: white multiplied by any factor is that factor, so
                // the material is unchanged.
                source.width = 1;
                source.height = 1;
                source.pixels = { 255, 255, 255, 255 };
            }
            AutoRemesher::BakeImage sourceBake;
            sourceBake.width = static_cast<size_t>(source.width);
            sourceBake.height = static_cast<size_t>(source.height);
            sourceBake.pixels = source.pixels;
            AutoRemesher::TextureBakeStats bakeStats;
            AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeBaseColor(
                remesher.remeshedVertices(), remesher.remeshedQuads(), faceUvs,
                remeshedMaterials, material,
                scene.vertices, scene.triangles, scene.faceUvs,
                scene.faceMaterialIds, sourceBake, bakeOptions, &bakeStats);
            if (!baked.valid()) {
                emitWarning(options, "bake_material_failed",
                    "material " + std::to_string(material) + " produced no bakeable texels", material,
                    "check that the material has a UV layout and source triangles");
                continue;
            }
            ImageRgba encodedImage;
            encodedImage.width = static_cast<int>(baked.width);
            encodedImage.height = static_cast<int>(baked.height);
            encodedImage.pixels = std::move(baked.pixels);
            // The baker works bottom-left; PNG/glTF store the first row at the top.
            flipImageVertically(&encodedImage);
            std::vector<uint8_t> png;
            if (!encodePngRgba(encodedImage, &png, &error)) {
                if (options.json)
                    emitLine(errorEvent(error));
                fprintf(stderr, "error: %s\n", error.c_str());
                return 3;
            }
            GltfMeshOutput::BakedTexture texture;
            texture.material = material;
            texture.width = encodedImage.width;
            texture.height = encodedImage.height;
            texture.png = std::move(png);
            if (writeObjFile) {
                const std::string path = objStem + "_mat" + std::to_string(material) + "_basecolor.png";
                if (!writeImageFile(path, texture.png, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                (*materialBaseFiles)[material] = path.substr(objDirectory.size());
            }
            bakedTextures->push_back(std::move(texture));
        }

        if (options.bakeNormal) {
            AutoRemesher::TextureBakeStats normalStats;
            AutoRemesher::BakeImage normal = AutoRemesher::TextureBaker::bakeNormalMap(
                remesher.remeshedVertices(), remesher.remeshedQuads(), faceUvs,
                remeshedMaterials, material,
                scene.vertices, scene.triangles, scene.faceUvs,
                scene.faceMaterialIds, scene.normals, normals, bakeOptions, &normalStats);
            if (!normal.valid()) {
                emitWarning(options, "bake_normal_failed",
                    "material " + std::to_string(material) + " produced no normal texels", material);
            } else {
                ImageRgba normalImage;
                normalImage.width = static_cast<int>(normal.width);
                normalImage.height = static_cast<int>(normal.height);
                normalImage.pixels = std::move(normal.pixels);
                flipImageVertically(&normalImage);
                std::vector<uint8_t> normalPng;
                if (!encodePngRgba(normalImage, &normalPng, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                GltfMeshOutput::BakedTexture normalTexture;
                normalTexture.material = material;
                normalTexture.width = normalImage.width;
                normalTexture.height = normalImage.height;
                normalTexture.channel = "normal";
                normalTexture.png = std::move(normalPng);
                if (writeObjFile) {
                    const std::string path = objStem + "_mat" + std::to_string(material) + "_normal.png";
                    if (!writeImageFile(path, normalTexture.png, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    (*materialNormalFiles)[material] = path.substr(objDirectory.size());
                }
                bakedTextures->push_back(std::move(normalTexture));
            }
        }

        const auto mrImage = metallicRoughnessImages.find(material);
        if (mrImage != metallicRoughnessImages.end()) {
            AutoRemesher::BakeImage mrSource;
            mrSource.width = static_cast<size_t>(mrImage->second.width);
            mrSource.height = static_cast<size_t>(mrImage->second.height);
            mrSource.pixels = mrImage->second.pixels;
            AutoRemesher::TextureBakeStats mrStats;
            AutoRemesher::BakeImage mrBaked = AutoRemesher::TextureBaker::bakeBaseColor(
                remesher.remeshedVertices(), remesher.remeshedQuads(), faceUvs,
                remeshedMaterials, material, scene.vertices, scene.triangles,
                scene.faceUvs, scene.faceMaterialIds, mrSource, bakeOptions, &mrStats);
            if (mrBaked.valid()) {
                ImageRgba mrImageOut;
                mrImageOut.width = static_cast<int>(mrBaked.width);
                mrImageOut.height = static_cast<int>(mrBaked.height);
                mrImageOut.pixels = std::move(mrBaked.pixels);
                flipImageVertically(&mrImageOut);
                std::vector<uint8_t> mrPng;
                if (!encodePngRgba(mrImageOut, &mrPng, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                GltfMeshOutput::BakedTexture mrTexture;
                mrTexture.material = material;
                mrTexture.width = mrImageOut.width;
                mrTexture.height = mrImageOut.height;
                mrTexture.channel = "metallicRoughness";
                mrTexture.png = std::move(mrPng);
                bakedTextures->push_back(std::move(mrTexture));
            }
        }

        if (!bakeExtraMaterialChannels(options, emissiveImages, occlusionImages,
                remesher.remeshedVertices(), remesher.remeshedQuads(), faceUvs,
                remeshedMaterials, material, scene.vertices, scene.triangles,
                scene.faceUvs, scene.faceMaterialIds, bakeOptions,
                bakedTextures, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    if (writeObjFile && (!materialBaseFiles->empty() || !materialNormalFiles->empty())) {
        if (!writeBakeMtl(objStem, materialNames, *materialBaseFiles, *materialNormalFiles, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }
    return 0;
}

} // namespace cli
