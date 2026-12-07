#include "cli_bake_extra.h"

#include "cli_bake_pbr_ext.h"
#include "cli_gltf_attributes.h"
#include "cli_gltf_textures.h"

#include <AutoRemesher/TangentSpace>
#include <AutoRemesher/TextureBaker>
#include <core/param/texturebaker_pack.h>

#include <core/base/environment.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace cli {

namespace {

    // Where a sidecar PNG goes: the two standalone channels have no glTF slot,
    // so they are written next to the output even when the run only writes a GLB.
    std::string sidecarStem(const Options& options, const std::string& objStem)
    {
        if (!objStem.empty())
            return objStem;
        return std::filesystem::path(options.output).replace_extension().string();
    }

    // One deterministic id per high triangle for the Color ID channel: the
    // material slot when the source has one, otherwise the top-1 joint of the
    // triangle (the corner carrying the largest weight, ties going to the lower
    // joint index).  -1 means "unknown" and bakes to the neutral grey.
    std::vector<int> colorIdSourceIds(const GltfScene& scene)
    {
        std::vector<int> ids(scene.triangles.size(), -1);
        if (!scene.faceMaterialIds.empty()) {
            for (size_t triangle = 0; triangle < ids.size() && triangle < scene.faceMaterialIds.size(); ++triangle)
                ids[triangle] = scene.faceMaterialIds[triangle];
            return ids;
        }
        const std::vector<std::array<int, 4>>& joints = scene.skinning.vertexJoints;
        const std::vector<std::array<double, 4>>& weights = scene.skinning.vertexWeights;
        if (joints.size() != scene.vertices.size() || weights.size() != scene.vertices.size())
            return ids;
        std::vector<int> vertexJoint(scene.vertices.size(), -1);
        std::vector<double> vertexWeight(scene.vertices.size(), 0.0);
        for (size_t vertex = 0; vertex < scene.vertices.size(); ++vertex) {
            for (int slot = 0; slot < 4; ++slot) {
                const int joint = joints[vertex][static_cast<size_t>(slot)];
                const double weight = weights[vertex][static_cast<size_t>(slot)];
                if (joint < 0 || !(weight > 0.0))
                    continue;
                const bool better = weight > vertexWeight[vertex]
                    || (weight == vertexWeight[vertex]
                        && (vertexJoint[vertex] < 0 || joint < vertexJoint[vertex]));
                if (better) {
                    vertexWeight[vertex] = weight;
                    vertexJoint[vertex] = joint;
                }
            }
        }
        for (size_t triangle = 0; triangle < scene.triangles.size(); ++triangle) {
            int best = -1;
            double bestWeight = -1.0;
            for (const size_t corner : scene.triangles[triangle]) {
                if (corner >= vertexJoint.size() || vertexJoint[corner] < 0)
                    continue;
                if (vertexWeight[corner] > bestWeight
                    || (vertexWeight[corner] == bestWeight && (best < 0 || vertexJoint[corner] < best))) {
                    bestWeight = vertexWeight[corner];
                    best = vertexJoint[corner];
                }
            }
            ids[triangle] = best;
        }
        return ids;
    }

    // A bake -> a glTF-bound texture: flipped (glTF row 0 is the top) and encoded
    // once, so the same bytes reach the GLB or a file.
    bool encodeBakedTexture(AutoRemesher::BakeImage& baked, const char* channel, int material,
        GltfMeshOutput::BakedTexture* texture, std::string* error)
    {
        if (!baked.valid())
            return false;
        ImageRgba image;
        image.width = static_cast<int>(baked.width);
        image.height = static_cast<int>(baked.height);
        image.pixels = std::move(baked.pixels);
        flipImageVertically(&image);
        std::vector<uint8_t> png;
        if (!encodePngRgba(image, &png, error))
            return false;
        texture->material = material;
        texture->width = image.width;
        texture->height = image.height;
        texture->channel = channel;
        texture->png = std::move(png);
        return true;
    }

    // #34: occlusion + metallicRoughness as one image (R = occlusion, G =
    // roughness, B = metallic), which is the shape glTF expects and what lets
    // occlusionTexture and metallicRoughnessTexture share one texture index.
    // False when neither source slot exists for this material, so a material with
    // no PBR maps is left alone.
    bool bakeOrmMaterialChannels(const std::map<int, ImageRgba>& metallicRoughnessImages,
        const std::map<int, ImageRgba>& occlusionImages,
        const AutoRemesher::TextureBakeInput& input,
        int material,
        const AutoRemesher::TextureBakeOptions& bakeOptions,
        const AutoRemesher::BakeImage* fallbackOcclusion,
        GltfMeshOutput::BakedTexture* packed,
        std::string* error)
    {
        AutoRemesher::BakeImage metallicRoughnessSource;
        AutoRemesher::BakeImage occlusionSource;
        const auto mrImage = metallicRoughnessImages.find(material);
        if (mrImage != metallicRoughnessImages.end()) {
            metallicRoughnessSource.width = static_cast<size_t>(mrImage->second.width);
            metallicRoughnessSource.height = static_cast<size_t>(mrImage->second.height);
            metallicRoughnessSource.pixels = mrImage->second.pixels;
        }
        const auto occlusionImage = occlusionImages.find(material);
        if (occlusionImage != occlusionImages.end()) {
            occlusionSource.width = static_cast<size_t>(occlusionImage->second.width);
            occlusionSource.height = static_cast<size_t>(occlusionImage->second.height);
            occlusionSource.pixels = occlusionImage->second.pixels;
        }
        const bool haveFallbackOcclusion = nullptr != fallbackOcclusion && fallbackOcclusion->valid();
        if (!metallicRoughnessSource.valid() && !occlusionSource.valid() && !haveFallbackOcclusion)
            return false;
        AutoRemesher::TextureBakeInput channelInput = input;
        channelInput.material = material;
        AutoRemesher::BakeImage metallicRoughnessBake;
        if (metallicRoughnessSource.valid()) {
            channelInput.source = &metallicRoughnessSource;
            metallicRoughnessBake = AutoRemesher::TextureBaker::bakeChannel(
                AutoRemesher::BakeChannel::MetallicRoughness, channelInput, bakeOptions, nullptr);
        }
        AutoRemesher::BakeImage occlusionBake;
        if (occlusionSource.valid()) {
            channelInput.source = &occlusionSource;
            occlusionBake = AutoRemesher::TextureBaker::bakeChannel(
                AutoRemesher::BakeChannel::Occlusion, channelInput, bakeOptions, nullptr);
        } else if (haveFallbackOcclusion) {
            occlusionBake = *fallbackOcclusion;
        }
        AutoRemesher::BakeImage orm = AutoRemesher::packOcclusionMetallicRoughness(occlusionBake, metallicRoughnessBake);
        if (!orm.valid())
            return false;
        return encodeBakedTexture(orm, "occlusionMetallicRoughness", material, packed, error);
    }

    // #34: Height and Color ID, the two channels the glTF material model has no
    // slot for.  Both are written as sidecar PNGs next to the output, so they are
    // inspectable (and usable by a displacement or lookdev pass) without
    // inventing a non-standard extension.
    bool writeStandaloneChannelImages(const Options& options,
        const AutoRemesher::TextureBakeInput& input,
        int material,
        const AutoRemesher::TextureBakeOptions& bakeOptions,
        const std::string& stem,
        const std::string& fileDirectory,
        std::map<int, std::string>* heightFiles,
        std::map<int, std::string>* idFiles,
        std::string* error)
    {
        if (!options.bakeHeight && !options.bakeColorId)
            return true;
        struct StandaloneChannel {
            AutoRemesher::BakeChannel channel;
            const char* suffix;
            const char* name;
            const char* code;
            std::map<int, std::string>* recorded;
        };
        std::vector<StandaloneChannel> channels;
        if (options.bakeHeight)
            channels.push_back(StandaloneChannel {
                AutoRemesher::BakeChannel::Height, "_height.png", "height", "bake_height_empty", heightFiles });
        if (options.bakeColorId)
            channels.push_back(StandaloneChannel {
                AutoRemesher::BakeChannel::ColorId, "_id.png", "color id", "bake_id_empty", idFiles });
        AutoRemesher::TextureBakeInput channelInput = input;
        channelInput.material = material;
        const std::string prefix = stem + "_mat" + std::to_string(material);
        for (const StandaloneChannel& channel : channels) {
            AutoRemesher::TextureBakeStats stats;
            AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeChannel(
                channel.channel, channelInput, bakeOptions, &stats);
            // The raster's covered count is not this channel's yield: a Height or
            // ColorId pass can cover the whole atlas and still match no texel, so
            // the warning has to read the channel's own write count.
            if (!baked.valid() || 0 == stats.written) {
                emitWarning(options, channel.code,
                    "material " + std::to_string(material) + " produced no texels for the "
                        + channel.name + " channel",
                    material, "check that the material has a UV layout and source triangles");
                continue;
            }
            ImageRgba image;
            image.width = static_cast<int>(baked.width);
            image.height = static_cast<int>(baked.height);
            image.pixels = std::move(baked.pixels);
            flipImageVertically(&image);
            std::vector<uint8_t> png;
            if (!encodePngRgba(image, &png, error))
                return false;
            const std::string path = prefix + channel.suffix;
            if (!writeImageFile(path, png, error))
                return false;
            if (nullptr != channel.recorded)
                (*channel.recorded)[material] = std::filesystem::path(path).filename().string();
        }
        return true;
    }

    const char* const kBaseColorSlots[] = { "baseColorTexture", nullptr };
    const char* const kMetallicRoughnessSlots[] = { "metallicRoughnessTexture", nullptr };
    const char* const kOrmSlots[] = { "occlusionTexture", "metallicRoughnessTexture", nullptr };
    const char* const kEmissiveSlots[] = { "emissiveTexture", nullptr };
    const char* const kOcclusionSlots[] = { "occlusionTexture", nullptr };

    bool listsSlot(const char* const* slots, const char* slot)
    {
        if (nullptr == slots)
            return false;
        for (const char* const* entry = slots; nullptr != *entry; ++entry) {
            if (0 == std::strcmp(*entry, slot))
                return true;
        }
        return false;
    }

}

// The image list the budget estimates from.  bakeMaterialTextures has its own
// hand-written channel hunks and does not read this, so a new channel is a row
// HERE and a hunk THERE.  #34's ORM / height / colour-ID are included here:
//   ORM      carries occlusionTexture + metallicRoughnessTexture as one packed
//            image, so rowPackedAway() skips the two standalone rows when active.
//   height   and colourID are sidecar PNGs with no glTF slot, still one
//            resolution^2 allocation each.
// Dropping the sidecar rows from this list would let a --bake-height run cross the
// budget threshold without a warning, which is the whole point of the guard.
const std::vector<BakeChannelSpec>& bakeChannels()
{
    static const std::vector<BakeChannelSpec> channels = [] {
        static std::vector<std::array<const char*, 2>> extSlotArrays;
        const std::vector<ExtendedPbrSlotSpec>& extSlots = extendedPbrSlots();
        extSlotArrays.reserve(extSlots.size());
        std::vector<BakeChannelSpec> list = {
            { kBaseColorSlots, true, nullptr, nullptr },
            { nullptr, false, &Options::bakeNormal, nullptr },
            { kMetallicRoughnessSlots, false, nullptr, nullptr },
            { kOrmSlots, false, &Options::bakeOrm, kOrmSlots },
            { kEmissiveSlots, false, nullptr, nullptr },
            { kOcclusionSlots, false, nullptr, nullptr },
            { nullptr, false, &Options::bakeHeight, nullptr },
            { nullptr, false, &Options::bakeColorId, nullptr },
            { nullptr, false, &Options::bakeGeomAo, nullptr },
            { nullptr, false, &Options::bakeCurvature, nullptr },
            { nullptr, false, &Options::bakeThickness, nullptr },
            { nullptr, false, &Options::bakeBentNormal, nullptr },
        };
        for (const ExtendedPbrSlotSpec& spec : extSlots) {
            extSlotArrays.push_back({ spec.budgetSlotKey, nullptr });
            list.push_back({ extSlotArrays.back().data(), false, nullptr, nullptr });
        }
        return list;
    }();
    return channels;
}

namespace {

    // A row is packed away when an active row that carries its source slot
    // already produced the image (ORM).  The packing row itself never packs
    // away: it consumes the same slots it is gated by.
    bool rowPackedAway(size_t channel, const std::set<std::string>& packedSlots)
    {
        const BakeChannelSpec& spec = bakeChannels()[channel];
        if (nullptr == spec.sourceSlots)
            return false;
        for (const char* const* slot = spec.sourceSlots; nullptr != *slot; ++slot) {
            if (packedSlots.contains(*slot) && !listsSlot(spec.consumedSlots, *slot))
                return true;
        }
        return false;
    }

    bool rowEnabled(size_t channel, const Options& options)
    {
        const BakeChannelSpec& spec = bakeChannels()[channel];
        return nullptr == spec.gate || options.*(spec.gate);
    }

    std::set<std::string> packedSlots(const Options& options)
    {
        std::set<std::string> slots;
        const std::vector<BakeChannelSpec>& channels = bakeChannels();
        for (size_t channel = 0; channel < channels.size(); ++channel) {
            if (!rowEnabled(channel, options))
                continue;
            for (const char* const* slot = channels[channel].consumedSlots;
                 nullptr != slot && nullptr != *slot; ++slot)
                slots.insert(*slot);
        }
        return slots;
    }

}

BakeBudget bakeBudgetForRun()
{
    BakeBudget budget;
    const char* override = AutoRemesher::getEnvironment("AR_BAKE_TEXEL_BUDGET");
    if (nullptr != override) {
        char* end = nullptr;
        const unsigned long long value = std::strtoull(override, &end, 10);
        if (nullptr != end && end != override && value > 0)
            budget.limitTexels = value;
    }
    return budget;
}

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
    // The channel decides the colour space: emissive is an sRGB texture and is
    // decoded before the taps are blended, occlusion is linear data and is copied
    // through (#34).
    struct ChannelSlot {
        const std::map<int, ImageRgba>* images;
        AutoRemesher::BakeChannel channel;
        const char* name;
    };
    const ChannelSlot channels[] = {
        { &emissiveImages, AutoRemesher::BakeChannel::Emissive, "emissive" },
        { &occlusionImages, AutoRemesher::BakeChannel::Occlusion, "occlusion" },
    };
    AutoRemesher::TextureBakeInput input {
        .lowVertices = &lowVertices,
        .lowFaces = &lowFaces,
        .lowFaceUvs = &lowFaceUvs,
        .lowFaceMaterials = &lowMaterials,
        .material = material,
        .highVertices = &highVertices,
        .highTriangles = &highTriangles,
        .highTriangleUvs = &highFaceUvs,
        .highFaceMaterials = &highFaceMaterials,
    };
    for (const auto& channel : channels) {
        const auto found = channel.images->find(material);
        if (found == channel.images->end())
            continue;
        const AutoRemesher::BakeImage source {
            .width = static_cast<size_t>(found->second.width),
            .height = static_cast<size_t>(found->second.height),
            .pixels = found->second.pixels,
        };
        input.source = &source;
        AutoRemesher::TextureBakeStats stats;
        AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeChannel(
            channel.channel, input, bakeOptions, &stats);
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
            .channel = channel.name,
            .png = std::move(png),
        };
        textures->push_back(std::move(texture));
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
    std::set<int> materials;
    const auto collectIds = [&](const std::map<int, std::string>* files) {
        if (nullptr == files)
            return;
        for (const auto& [matId, path] : *files) {
            (void)path;
            materials.insert(matId);
        }
    };
    collectIds(&baseColorFiles);
    collectIds(&normalFiles);
    collectIds(ormFiles);
    collectIds(heightFiles);
    collectIds(idFiles);
    collectIds(aoFiles);
    collectIds(curvatureFiles);
    collectIds(thicknessFiles);
    collectIds(bentNormalFiles);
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
        bool hasOrm = false;
        if (nullptr != ormFiles) {
            const auto orm = ormFiles->find(material);
            if (orm != ormFiles->end()) {
                hasOrm = true;
                // One packed ORM PNG carries occlusion (R), roughness (G) and
                // metallic (B), so all three Wavefront PBR/ambient slots point
                // to that single file.
                materialFile << "map_Ka " << orm->second << "\n"
                             << "map_Pr " << orm->second << "\n"
                             << "map_Pm " << orm->second << "\n";
            }
        }
        if (!hasOrm && nullptr != aoFiles) {
            const auto ao = aoFiles->find(material);
            if (ao != aoFiles->end())
                materialFile << "map_Ka " << ao->second << "\n";
        }
        if (nullptr != heightFiles) {
            const auto height = heightFiles->find(material);
            if (height != heightFiles->end())
                materialFile << "disp " << height->second << "\n";
        }
        if (nullptr != idFiles) {
            const auto id = idFiles->find(material);
            if (id != idFiles->end())
                materialFile << "# map_id " << id->second << "\n";
        }
        if (nullptr != curvatureFiles) {
            const auto curv = curvatureFiles->find(material);
            if (curv != curvatureFiles->end())
                materialFile << "# map_curvature " << curv->second << "\n";
        }
        if (nullptr != thicknessFiles) {
            const auto thick = thicknessFiles->find(material);
            if (thick != thicknessFiles->end())
                materialFile << "# map_thickness " << thick->second << "\n";
        }
        if (nullptr != bentNormalFiles) {
            const auto bent = bentNormalFiles->find(material);
            if (bent != bentNormalFiles->end())
                materialFile << "# map_bentnormal " << bent->second << "\n";
        }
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
    std::map<int, std::string>* materialNormalFiles,
    std::map<int, std::string>* materialOrmFiles,
    std::map<int, std::string>* materialHeightFiles,
    std::map<int, std::string>* materialIdFiles,
    bool* wroteMtl)
{
    if (nullptr != wroteMtl)
        *wroteMtl = false;
    if (!options.bakeTextures) {
        // The three channel switches only shape a bake that is already running;
        // silently ignoring them looks like the flag did nothing.
        if (options.bakeOrm || options.bakeHeight || options.bakeColorId) {
            emitWarning(options, "bake_channels_require_bake",
                "--bake-orm/--bake-height/--bake-id need --bake-textures; nothing was baked",
                0, "add --bake-textures with a textured .glb input and a .glb/.obj output");
        }
        return 0;
    }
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
    std::vector<std::map<int, ImageRgba>> extPbrImages;
    if (!loadMaterialBaseColorImages(scene, &materialImages, &error)
        || !loadMaterialTextureImages(scene, "metallicRoughnessTexture",
            &metallicRoughnessImages, &error)
        || !loadMaterialTextureImages(scene, "emissiveTexture",
            &emissiveImages, &error)
        || !loadMaterialTextureImages(scene, "occlusionTexture",
            &occlusionImages, &error)
        || !loadExtendedPbrTextureImages(scene, &extPbrImages, &error)) {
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
    // ColorId reads one id per high triangle (material slot, else top-1 joint).
    const std::vector<int> colorIds = (options.bakeHeight || options.bakeColorId)
        ? colorIdSourceIds(scene)
        : std::vector<int>();
    // One input for every channel of every material: they all read the same
    // low/high pair, so a channel call only swaps the source image and the enum.
    const AutoRemesher::TextureBakeInput bakeInput {
        .lowVertices = &remesher.remeshedVertices(),
        .lowFaces = &remesher.remeshedQuads(),
        .lowFaceUvs = &faceUvs,
        .lowFaceMaterials = &remeshedMaterials,
        .highVertices = &scene.vertices,
        .highTriangles = &scene.triangles,
        .highTriangleUvs = &scene.faceUvs,
        .highFaceMaterials = &scene.faceMaterialIds,
        .highVertexNormals = &scene.normals,
        .lowVertexNormals = &normals,
        .highFaceIds = &colorIds,
    };
    std::map<int, std::string> localOrmFiles;
    std::map<int, std::string> localHeightFiles;
    std::map<int, std::string> localIdFiles;
    std::map<int, std::string>* ormFiles = nullptr != materialOrmFiles ? materialOrmFiles : &localOrmFiles;
    std::map<int, std::string>* heightFiles = nullptr != materialHeightFiles ? materialHeightFiles : &localHeightFiles;
    std::map<int, std::string>* idFiles = nullptr != materialIdFiles ? materialIdFiles : &localIdFiles;
    const std::string channelStem = sidecarStem(options, objStem);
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
        const AutoRemesher::TextureBakeOptions bakeOptions {
            .resolution = options.bakeResolution,
        };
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
            const AutoRemesher::BakeImage sourceBake {
                .width = static_cast<size_t>(source.width),
                .height = static_cast<size_t>(source.height),
                .pixels = source.pixels,
            };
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
            GltfMeshOutput::BakedTexture texture {
                .material = material,
                .width = encodedImage.width,
                .height = encodedImage.height,
                .png = std::move(png),
            };
            if (writeObjFile) {
                const std::string path = objStem + "_mat" + std::to_string(material) + "_basecolor.png";
                if (!writeImageFile(path, texture.png, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                (*materialBaseFiles)[material] = std::filesystem::path(path).filename().string();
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
                GltfMeshOutput::BakedTexture normalTexture {
                    .material = material,
                    .width = normalImage.width,
                    .height = normalImage.height,
                    .channel = "normal",
                    .png = std::move(normalPng),
                };
                if (writeObjFile) {
                    const std::string path = objStem + "_mat" + std::to_string(material) + "_normal.png";
                    if (!writeImageFile(path, normalTexture.png, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    (*materialNormalFiles)[material] = std::filesystem::path(path).filename().string();
                }
                bakedTextures->push_back(std::move(normalTexture));
            }
        }

        const auto mrImage = metallicRoughnessImages.find(material);
        // In ORM mode both slots are written once, by the packed image below; a
        // standalone bake here would race the pack for the same material slot.
        if (!options.bakeOrm && mrImage != metallicRoughnessImages.end()) {
            const AutoRemesher::BakeImage mrSource {
                .width = static_cast<size_t>(mrImage->second.width),
                .height = static_cast<size_t>(mrImage->second.height),
                .pixels = mrImage->second.pixels,
            };
            AutoRemesher::TextureBakeInput mrInput = bakeInput;
            mrInput.material = material;
            mrInput.source = &mrSource;
            AutoRemesher::TextureBakeStats mrStats;
            AutoRemesher::BakeImage mrBaked = AutoRemesher::TextureBaker::bakeChannel(
                AutoRemesher::BakeChannel::MetallicRoughness, mrInput, bakeOptions, &mrStats);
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
                GltfMeshOutput::BakedTexture mrTexture {
                    .material = material,
                    .width = mrImageOut.width,
                    .height = mrImageOut.height,
                    .channel = "metallicRoughness",
                    .png = std::move(mrPng),
                };
                bakedTextures->push_back(std::move(mrTexture));
            }
        }

        if (options.bakeOrm) {
            GltfMeshOutput::BakedTexture packed;
            if (bakeOrmMaterialChannels(metallicRoughnessImages, occlusionImages, bakeInput,
                    material, bakeOptions, nullptr, &packed, &error)) {
                if (writeObjFile) {
                    const std::string path = objStem + "_mat" + std::to_string(material) + "_orm.png";
                    if (!writeImageFile(path, packed.png, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    (*ormFiles)[material] = std::filesystem::path(path).filename().string();
                }
                bakedTextures->push_back(std::move(packed));
            }
        }

        // ORM mode owns the occlusion slot, so the standalone bake must not run.
        const std::map<int, ImageRgba> noOcclusion;
        if (!bakeExtraMaterialChannels(options, emissiveImages,
                options.bakeOrm ? noOcclusion : occlusionImages,
                remesher.remeshedVertices(), remesher.remeshedQuads(), faceUvs,
                remeshedMaterials, material, scene.vertices, scene.triangles,
                scene.faceUvs, scene.faceMaterialIds, bakeOptions,
                bakedTextures, &error)
            || !bakeExtendedPbrChannels(options, extPbrImages, bakeInput, material,
                bakeOptions, bakedTextures, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }

        if (!writeStandaloneChannelImages(options, bakeInput, material, bakeOptions,
                channelStem, writeObjFile ? objDirectory : std::string(),
                writeObjFile ? heightFiles : nullptr,
                writeObjFile ? idFiles : nullptr, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    const bool hasMtlEntries = !materialBaseFiles->empty() || !materialNormalFiles->empty()
        || !ormFiles->empty() || !heightFiles->empty() || !idFiles->empty();
    if (writeObjFile && hasMtlEntries) {
        if (!writeBakeMtl(objStem, materialNames, *materialBaseFiles, *materialNormalFiles, &error,
                ormFiles, heightFiles, idFiles)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
        if (nullptr != wroteMtl)
            *wroteMtl = true;
    }
    return 0;
}

namespace {

    bool materialHasSlot(const JsonValue& material, const char* slot)
    {
        const std::string_view key(slot);
        if (key.starts_with("extensions.")) {
            const size_t dot = key.find('.', 11);
            if (dot == std::string_view::npos || dot <= 11 || dot + 1 >= key.size())
                return false;
            const JsonValue* extensions = material.find("extensions");
            if (nullptr == extensions || !extensions->isObject())
                return false;
            const JsonValue* extObj = extensions->find(key.substr(11, dot - 11));
            if (nullptr == extObj || !extObj->isObject())
                return false;
            const JsonValue* ref = extObj->find(key.substr(dot + 1));
            return nullptr != ref && ref->isObject() && nullptr != ref->find("index");
        }
        const JsonValue* pbr = material.find("pbrMetallicRoughness");
        if (nullptr != pbr && nullptr != pbr->find(slot))
            return true;
        return nullptr != material.find(slot);
    }

    // How many images baking this material set will allocate, derived from the
    // one channel list bakeChannels() owns - the budget has to be decided before
    // the first allocation, so nothing here may decode an image or restate a
    // channel that list already names.
    size_t plannedBakeImages(const GltfScene& scene, const std::set<int>& materials, const Options& options)
    {
        if (!options.bakeTextures && options.hasGeometricBakeChannels()) {
            const size_t matCount = materials.empty() ? 1 : materials.size();
            size_t perMat = 0;
            const bool ormTakesAo = options.bakeOrm && options.bakeGeomAo;
            if (ormTakesAo)
                ++perMat;
            else if (options.bakeGeomAo)
                ++perMat;
            if (options.bakeCurvature)
                ++perMat;
            if (options.bakeThickness)
                ++perMat;
            if (options.bakeBentNormal)
                ++perMat;
            return matCount * perMat;
        }
        const std::vector<BakeChannelSpec>& channels = bakeChannels();
        const std::set<std::string> packed = packedSlots(options);
        const JsonValue* materialList = scene.json.find("materials");
        const bool haveDocument = nullptr != materialList && materialList->isArray();
        const auto slotOf = [&](int material) -> const JsonValue* {
            if (!haveDocument || material < 0 || static_cast<size_t>(material) >= materialList->size())
                return nullptr;
            return &materialList->at(static_cast<size_t>(material));
        };
        const auto carriesAny = [&](const JsonValue* slots, const char* const* sourceSlots) {
            if (nullptr == slots || nullptr == sourceSlots)
                return false;
            for (const char* const* source = sourceSlots; nullptr != *source; ++source) {
                if (materialHasSlot(*slots, *source))
                    return true;
            }
            return false;
        };
        // A row with a scene fallback runs everywhere while no material in the
        // document carries a source slot (matching bakeMaterialTextures()'s
        // materialImages.empty() check rather than just the current node's subset).
        std::vector<bool> fallbackOn(channels.size(), false);
        for (size_t channel = 0; channel < channels.size(); ++channel) {
            if (!rowEnabled(channel, options) || rowPackedAway(channel, packed))
                continue;
            if (nullptr == channels[channel].sourceSlots)
                continue;
            bool anyCarries = false;
            if (haveDocument) {
                for (size_t docMat = 0; docMat < materialList->size(); ++docMat) {
                    if (carriesAny(&materialList->at(docMat), channels[channel].sourceSlots)) {
                        anyCarries = true;
                        break;
                    }
                }
            }
            fallbackOn[channel] = channels[channel].sceneFallback && !anyCarries;
        }
        size_t images = 0;
        for (const int material : materials) {
            const JsonValue* slots = slotOf(material);
            for (size_t channel = 0; channel < channels.size(); ++channel) {
                if (!rowEnabled(channel, options) || rowPackedAway(channel, packed))
                    continue;
                if (nullptr == channels[channel].sourceSlots || fallbackOn[channel]
                    || carriesAny(slots, channels[channel].sourceSlots))
                    ++images;
            }
        }
        return images;
    }

    // glTF wants a TANGENT on a normal-mapped mesh, and the frame at a UV seam
    // belongs to the corner, not the vertex.  Computed from the same arrays the
    // OBJ writer emits, so the two outputs agree.
    std::vector<std::vector<std::array<double, 4>>> computeFaceTangents(
        const std::vector<AutoRemesher::Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<AutoRemesher::Vector2>& vertexUvs,
        const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
        const std::vector<AutoRemesher::Vector3>& normals)
    {
        std::vector<std::vector<std::array<double, 4>>> faceTangents;
        if (faceUvs.empty() || normals.empty())
            return faceTangents;
        const auto cornerTangents = AutoRemesher::TangentSpace::computeFaceCorners(
            vertices, faces, faceUvs, vertexUvs, normals);
        if (cornerTangents.size() != faces.size())
            return faceTangents;
        faceTangents.resize(cornerTangents.size());
        for (size_t face = 0; face < cornerTangents.size(); ++face) {
            faceTangents[face].resize(cornerTangents[face].size());
            for (size_t corner = 0; corner < cornerTangents[face].size(); ++corner) {
                faceTangents[face][corner] = { { cornerTangents[face][corner].direction.x(),
                    cornerTangents[face][corner].direction.y(),
                    cornerTangents[face][corner].direction.z(),
                    cornerTangents[face][corner].handedness } };
            }
        }
        return faceTangents;
    }

}

int writeRemeshedGlb(const Options& options,
    GltfScene* scene,
    bool glbInput,
    const GlbMeshStage& stage,
    const std::string& glbPath,
    std::string* uvMode,
    size_t* writtenUvs,
    const LodInput* lods,
    BakeStats* bakeStats)
{
    if (nullptr == scene || nullptr == stage.remesher || nullptr == stage.faceUvs || nullptr == stage.normals)
        return 3;
    const std::vector<AutoRemesher::Vector3>& vertices = stage.remesher->remeshedVertices();
    const std::vector<std::vector<size_t>>& faces = stage.remesher->remeshedQuads();
    const std::vector<AutoRemesher::Vector2>& vertexUvs = stage.remesher->remeshedVertexUvs();
    const std::vector<std::vector<std::array<double, 4>>> faceTangents = computeFaceTangents(
        vertices, faces, vertexUvs, *stage.faceUvs, *stage.normals);

    GltfMeshOutput meshOut {
        .vertices = &vertices,
        .faces = &faces,
        .vertexUvs = &vertexUvs,
        .faceUvs = stage.faceUvs,
        .normals = stage.normals,
        .faceMaterialIds = stage.faceMaterialIds,
        .materialNames = (nullptr != stage.materialNames && !stage.materialNames->empty())
            ? stage.materialNames
            : nullptr,
        .faceGroupIds = stage.faceGroupIds,
        .groupNames = (nullptr != stage.groupNames && !stage.groupNames->empty())
            ? stage.groupNames
            : nullptr,
        .joints = (nullptr != stage.joints && nullptr != stage.weights) ? stage.joints : nullptr,
        .weights = (nullptr != stage.joints && nullptr != stage.weights) ? stage.weights : nullptr,
        .joints2 = (nullptr != stage.joints2 && nullptr != stage.weights2) ? stage.joints2 : nullptr,
        .weights2 = (nullptr != stage.joints2 && nullptr != stage.weights2) ? stage.weights2 : nullptr,
        .faceTangents = !faceTangents.empty() ? &faceTangents : nullptr,
        .bakedTextures = (nullptr != stage.bakedTextures && !stage.bakedTextures->empty())
            ? stage.bakedTextures
            : nullptr,
        .uvMode = stage.uvMode,
        .gltfQuantize = options.gltfQuantize,
        .gltfCompress = options.gltfCompress,
    };
    // COLOR_0 and the morph targets are re-derived from the source document on
    // every write, so they belong to this stage: the two callers used to carry
    // the same three blocks of glue to get them here.
    GltfTransferredAttributes transferred;
    if (glbInput) {
        transferGltfVertexAttributes(*scene, vertices, *stage.normals, faces,
            stage.faceMaterialIds, &stage.remesher->remeshedVertexSourceHits(),
            stage.transferTexcoord1, &transferred);
        if (!transferred.vertexColors.empty()) {
            meshOut.vertexColors = &transferred.vertexColors;
            meshOut.vertexColorComponents = transferred.vertexColorComponents;
        }
        if (!transferred.morphTargets.empty())
            meshOut.morphTargets = &transferred.morphTargets;
        if (!transferred.vertexUvs1.empty())
            meshOut.vertexUvs1 = &transferred.vertexUvs1;
        if (!transferred.customAttributes.empty())
            meshOut.customAttributes = &transferred.customAttributes;
    }

    std::string error;
    std::string localUvMode = "none";
    size_t localUvs = 0;
    std::string* outUvMode = nullptr != uvMode ? uvMode : &localUvMode;
    size_t* outWrittenUvs = nullptr != writtenUvs ? writtenUvs : &localUvs;
    bool wroteGlb = false;
    if (nullptr == lods || options.lodRatios.empty()) {
        wroteGlb = writeGltfScene(glbPath, scene, meshOut, &error, outUvMode, outWrittenUvs);
    } else {
        // The chain re-remeshes the input this run already holds, and clones the
        // document per level, so scene stays unpatched here.
        wroteGlb = 0 == writeGltfLods(options, glbPath, *scene, *lods, meshOut, &error, outUvMode, outWrittenUvs, bakeStats);
    }
    if (!wroteGlb) {
        if (options.json)
            emitLine(errorEvent(error));
        fprintf(stderr, "error: %s\n", error.c_str());
        return 3;
    }
    // glTF requires JOINTS_0/WEIGHTS_0 on a mesh a node draws through a skin.
    // A mesh without them detaches the target node's skin (the skins[] and
    // animations[] blocks stay intact); say so, because a silent detach reads as
    // "the exporter lost my rig".
    if (glbInput && scene->hasSkinning && nullptr == stage.joints) {
        emitWarning(options, "glb_skin_reference_detached",
            "the output mesh has no transferred skin weights yet, so node.skin was detached; "
            "the skins[] and animations[] blocks are preserved verbatim",
            0, "expect JOINTS_0/WEIGHTS_0 and a re-bound node in the skin-transfer milestone");
    }
    return 0;
}

namespace {

    int bakeGeometricChannelsForMesh(const Options& options,
        const GltfScene& scene,
        const BakeMeshInput& mesh,
        const BakeTargets& targets,
        const std::vector<int>& remeshedMaterials,
        const std::set<int>& materials,
        const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
        const std::vector<AutoRemesher::Vector3>& normals,
        const std::string& sidecarBase,
        BakeProduct* product,
        unsigned long long* sidecarOnlyPixels)
    {
        if (!options.hasGeometricBakeChannels())
            return 0;
        const std::vector<AutoRemesher::Vector3>& highVerts = !scene.vertices.empty()
            ? scene.vertices
            : (mesh.highVertices ? *mesh.highVertices : std::vector<AutoRemesher::Vector3>());
        const std::vector<std::vector<size_t>>& highTris = !scene.triangles.empty()
            ? scene.triangles
            : (mesh.highTriangles ? *mesh.highTriangles : std::vector<std::vector<size_t>>());
        const std::vector<int>& highMats = !scene.faceMaterialIds.empty()
            ? scene.faceMaterialIds
            : (mesh.highFaceMaterials ? *mesh.highFaceMaterials : std::vector<int>());
        if (highVerts.empty() || highTris.empty()) {
            emitWarning(options, "bake_geom_no_high_poly",
                "geometric bake requested but high-poly geometry is empty; nothing was baked",
                0);
            return 0;
        }
        const std::vector<AutoRemesher::Vector3>* highNorms = !scene.normals.empty() ? &scene.normals : nullptr;

        std::map<int, ImageRgba> metallicRoughnessImages;
        std::map<int, ImageRgba> occlusionImages;
        std::string error;
        if (options.bakeOrm && options.bakeGeomAo && targets.glbInput && !scene.faceUvs.empty()) {
            if (!loadMaterialTextureImages(scene, "metallicRoughnessTexture", &metallicRoughnessImages, &error)
                || !loadMaterialTextureImages(scene, "occlusionTexture", &occlusionImages, &error)) {
                if (options.json)
                    emitLine(errorEvent(error));
                fprintf(stderr, "error: %s\n", error.c_str());
                return 3;
            }
        }

        const bool implicitMaterial = materials.empty();
        const std::set<int> effectiveMaterials = implicitMaterial ? std::set<int> { 0 } : materials;
        const std::vector<int> emptyMaterials;
        const AutoRemesher::TextureBakeInput baseInput {
            .lowVertices = &mesh.remesher->remeshedVertices(),
            .lowFaces = &mesh.remesher->remeshedQuads(),
            .lowFaceUvs = &faceUvs,
            .lowFaceMaterials = implicitMaterial ? &emptyMaterials : &remeshedMaterials,
            .highVertices = &highVerts,
            .highTriangles = &highTris,
            .highTriangleUvs = &scene.faceUvs,
            .highFaceMaterials = &highMats,
            .highVertexNormals = highNorms,
            .lowVertexNormals = &normals,
        };
        const AutoRemesher::TextureBakeOptions bakeOptions {
            .resolution = options.bakeResolution,
            .requireSameMaterial = !implicitMaterial,
            .raySamples = options.bakeAoSamples,
            .rayMaxDistance = options.bakeAoDistance,
        };
        const AutoRemesher::GeometricBakeRequest request {
            .geometricAo = options.bakeGeomAo,
            .bentNormal = options.bakeBentNormal,
            .curvature = options.bakeCurvature,
            .thickness = options.bakeThickness,
        };

        for (const int material : effectiveMaterials) {
            if (material < 0)
                continue;
            AutoRemesher::TextureBakeInput matInput = baseInput;
            matInput.material = material;
            AutoRemesher::GeometricBakeResult geom = AutoRemesher::TextureBaker::bakeGeometricMaps(
                matInput, bakeOptions, request);
            const std::string matPrefix = sidecarBase + "_mat" + std::to_string(material);

            if (options.bakeGeomAo && geom.geometricAo.valid()) {
                const bool hasSourceOcclusion = occlusionImages.find(material) != occlusionImages.end();
                if (options.bakeOrm && !hasSourceOcclusion) {
                    GltfMeshOutput::BakedTexture packed;
                    if (bakeOrmMaterialChannels(metallicRoughnessImages, occlusionImages, matInput,
                            material, bakeOptions, &geom.geometricAo, &packed, &error)) {
                        if (targets.writeObj) {
                            const std::string ormPath = matPrefix + "_orm.png";
                            if (!writeImageFile(ormPath, packed.png, &error)) {
                                if (options.json)
                                    emitLine(errorEvent(error));
                                fprintf(stderr, "error: %s\n", error.c_str());
                                return 3;
                            }
                            product->materialOrmFiles[material] = std::filesystem::path(ormPath).filename().string();
                        }
                        bool replaced = false;
                        for (GltfMeshOutput::BakedTexture& existing : product->textures) {
                            if (existing.material == material && existing.channel == "occlusionMetallicRoughness") {
                                existing = std::move(packed);
                                replaced = true;
                                break;
                            }
                        }
                        if (!replaced)
                            product->textures.push_back(std::move(packed));
                        ++product->stats.geomChannels;
                    }
                } else {
                    ImageRgba aoImg;
                    aoImg.width = static_cast<int>(geom.geometricAo.width);
                    aoImg.height = static_cast<int>(geom.geometricAo.height);
                    aoImg.pixels = std::move(geom.geometricAo.pixels);
                    flipImageVertically(&aoImg);
                    std::vector<uint8_t> aoPng;
                    if (!encodePngRgba(aoImg, &aoPng, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    const std::string aoPath = matPrefix + "_ao.png";
                    if (!writeImageFile(aoPath, aoPng, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    product->materialAoFiles[material] = std::filesystem::path(aoPath).filename().string();
                    if (targets.writeGlb && !hasSourceOcclusion) {
                        GltfMeshOutput::BakedTexture tex {
                            .material = material,
                            .width = aoImg.width,
                            .height = aoImg.height,
                            .channel = "occlusion",
                            .png = std::move(aoPng),
                        };
                        product->textures.push_back(std::move(tex));
                    } else if (sidecarOnlyPixels) {
                        *sidecarOnlyPixels += static_cast<unsigned long long>(aoImg.width)
                            * static_cast<unsigned long long>(aoImg.height);
                    }
                    ++product->stats.geomChannels;
                }
            }

            const auto writeSidecarGeom = [&](AutoRemesher::BakeImage& img, const char* suffix,
                                              std::map<int, std::string>* fileMap, bool embedThickness) -> bool {
                if (!img.valid())
                    return true;
                ImageRgba out;
                out.width = static_cast<int>(img.width);
                out.height = static_cast<int>(img.height);
                out.pixels = std::move(img.pixels);
                flipImageVertically(&out);
                std::vector<uint8_t> png;
                if (!encodePngRgba(out, &png, &error))
                    return false;
                const std::string path = matPrefix + suffix;
                if (!writeImageFile(path, png, &error))
                    return false;
                if (fileMap)
                    (*fileMap)[material] = std::filesystem::path(path).filename().string();
                if (embedThickness && targets.writeGlb) {
                    GltfMeshOutput::BakedTexture tex {
                        .material = material,
                        .width = out.width,
                        .height = out.height,
                        .channel = "thickness",
                        .thicknessFactor = geom.thicknessMaxDistance,
                        .png = std::move(png),
                    };
                    product->textures.push_back(std::move(tex));
                } else if (sidecarOnlyPixels) {
                    *sidecarOnlyPixels += static_cast<unsigned long long>(out.width)
                        * static_cast<unsigned long long>(out.height);
                }
                ++product->stats.geomChannels;
                return true;
            };

            if ((options.bakeCurvature && !writeSidecarGeom(geom.curvature, "_curvature.png", &product->materialCurvatureFiles, false))
                || (options.bakeBentNormal && !writeSidecarGeom(geom.bentNormal, "_bentnormal.png", &product->materialBentNormalFiles, false))
                || (options.bakeThickness && !writeSidecarGeom(geom.thickness, "_thickness.png", &product->materialThicknessFiles, true))) {
                if (options.json)
                    emitLine(errorEvent(error));
                fprintf(stderr, "error: %s\n", error.c_str());
                return 3;
            }
        }
        return 0;
    }

} // namespace

int bakeMeshTextures(const Options& options,
    const GltfScene& scene,
    const BakeMeshInput& mesh,
    const BakeTargets& targets,
    const std::vector<std::string>& materialNames,
    BakeBudget* budget,
    BakeProduct* product)
{
    if (nullptr == product)
        return 0;
    // A null budget is "no ceiling": the single-mesh run bakes one mesh at the
    // resolution the caller named, and that request is the limit.  The guard
    // exists for a node walk that multiplies it by the node count.
    if (nullptr != budget)
        product->stats.budgetTexels = budget->limitTexels;
    if (!options.bakeTextures && !options.hasGeometricBakeChannels())
        return 0;

    const bool runPbrSourceBake = options.bakeTextures && targets.glbInput
        && (targets.writeGlb || targets.writeObj)
        && !scene.triangles.empty() && !scene.faceUvs.empty();
    if (options.bakeTextures) {
        if (!targets.glbInput || (!targets.writeGlb && !targets.writeObj)) {
            emitWarning(options, "bake_textures_requires_glb",
                "--bake-textures needs a textured .glb input and a .glb or .obj output; nothing was baked",
                0, "pass --output out.glb or out.obj");
            if (!options.hasGeometricBakeChannels())
                return 0;
        } else if (scene.triangles.empty() || scene.faceUvs.empty()) {
            if (nullptr == budget || !budget->warnedNoSourceUvs) {
                if (nullptr != budget)
                    budget->warnedNoSourceUvs = true;
                emitWarning(options, "bake_no_source_uvs",
                    "the input scene carries no high-poly UVs, so there is nothing to resample",
                    0, "export the source with TEXCOORD_0 (the GLB importer reads it)");
            }
            if (!options.hasGeometricBakeChannels())
                return 0;
        }
    }

    std::string objStem;
    std::string objDirectory;
    if (targets.writeObj) {
        const std::filesystem::path objPath(targets.objPath);
        objStem = std::filesystem::path(targets.objPath).replace_extension().string();
        objDirectory = objPath.parent_path().string();
        product->mtlName = objPath.stem().string() + ".mtl";
    }

    const std::vector<int> noMaterials;
    const std::vector<int>& remeshedMaterials = (nullptr != mesh.remeshedMaterials)
        ? *mesh.remeshedMaterials
        : noMaterials;
    std::set<int> materials;
    for (const int material : remeshedMaterials) {
        if (material >= 0)
            materials.insert(material);
    }
    const std::vector<std::vector<AutoRemesher::Vector2>> noFaceUvs;
    const std::vector<AutoRemesher::Vector3> noNormals;
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = (nullptr != mesh.faceUvs)
        ? *mesh.faceUvs
        : noFaceUvs;
    const std::vector<AutoRemesher::Vector3>& normals = (nullptr != mesh.normals)
        ? *mesh.normals
        : noNormals;

    // The budget is decided before an image is allocated: a mesh that would
    // cross the line keeps its input materials, and the run says why once.
    const unsigned long long texelsPerImage = static_cast<unsigned long long>(options.bakeResolution)
        * static_cast<unsigned long long>(options.bakeResolution);
    const unsigned long long planned = static_cast<unsigned long long>(
                                           plannedBakeImages(scene, materials, options))
        * texelsPerImage;
    if (nullptr != budget && budget->usedTexels + planned > budget->limitTexels) {
        product->stats.truncated = true;
        if (!budget->warned) {
            budget->warned = true;
            std::ostringstream message;
            message << "the bake stopped at " << budget->usedTexels << " of " << budget->limitTexels
                    << " texels: this mesh alone would add " << planned << " at --bake-res "
                    << options.bakeResolution << ", so it keeps its input materials instead of "
                    << "allocating past the budget";
            emitWarning(options, "bake_pixel_budget_exceeded", message.str(),
                static_cast<long long>(budget->usedTexels),
                "lower --bake-res, or bake fewer meshes per run");
        }
        return 0;
    }

    if (nullptr == mesh.remesher)
        return 0;

    if (runPbrSourceBake) {
        const int exitCode = bakeMaterialTextures(options, scene, *mesh.remesher,
            targets.glbInput, targets.writeObj, targets.writeGlb,
            remeshedMaterials, !materials.empty(), faceUvs, normals,
            objStem, objDirectory, materialNames,
            &product->textures, &product->materialBaseFiles, &product->materialNormalFiles,
            &product->materialOrmFiles, &product->materialHeightFiles, &product->materialIdFiles,
            &product->wroteMtl);
        if (0 != exitCode)
            return exitCode;
    }
    unsigned long long sidecarOnlyPixels = 0;
    if (options.hasGeometricBakeChannels()) {
        const std::string sidecarBase = !targets.sidecarStemOverride.empty()
            ? targets.sidecarStemOverride
            : sidecarStem(options, objStem);
        const int geomExit = bakeGeometricChannelsForMesh(options, scene, mesh, targets,
            remeshedMaterials, materials, faceUvs, normals, sidecarBase, product, &sidecarOnlyPixels);
        if (0 != geomExit)
            return geomExit;
    }
    const bool hasAnyMtlEntries = !product->materialBaseFiles.empty()
        || !product->materialNormalFiles.empty()
        || !product->materialOrmFiles.empty()
        || !product->materialHeightFiles.empty()
        || !product->materialIdFiles.empty()
        || !product->materialAoFiles.empty()
        || !product->materialCurvatureFiles.empty()
        || !product->materialThicknessFiles.empty()
        || !product->materialBentNormalFiles.empty();
    if (targets.writeObj && hasAnyMtlEntries) {
        std::string mtlError;
        if (!writeBakeMtl(objStem, materialNames, product->materialBaseFiles,
                product->materialNormalFiles, &mtlError, &product->materialOrmFiles,
                &product->materialHeightFiles, &product->materialIdFiles,
                &product->materialAoFiles, &product->materialCurvatureFiles,
                &product->materialThicknessFiles, &product->materialBentNormalFiles)) {
            if (options.json)
                emitLine(errorEvent(mtlError));
            fprintf(stderr, "error: %s\n", mtlError.c_str());
            return 3;
        }
        product->wroteMtl = true;
    }
    for (const GltfMeshOutput::BakedTexture& texture : product->textures) {
        product->stats.pixels += static_cast<unsigned long long>(texture.width)
            * static_cast<unsigned long long>(texture.height);
    }
    product->stats.pixels += sidecarOnlyPixels;
    product->stats.textures = product->textures.size();
    product->stats.meshes = (!product->textures.empty() || product->stats.geomChannels > 0) ? 1 : 0;
    if (nullptr != budget)
        budget->usedTexels += product->stats.pixels;
    return 0;
}

JsonValue bakeStatsJson(const Options& options, const BakeStats& stats)
{
    const bool requested = options.bakeTextures || options.hasGeometricBakeChannels();
    JsonValue out = JsonValue::makeObject();
    out.set("materials", JsonValue::makeUInt(stats.textures));
    out.set("resolution", JsonValue::makeInt(options.bakeResolution));
    out.set("requested", JsonValue::makeBool(requested));
    out.set("geomChannels", JsonValue::makeUInt(stats.geomChannels));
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
