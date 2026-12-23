#include "cli_bake_extra.h"

#include "cli_vertex_bake_uv.h"

#include "cli_bake_geom.h"
#include "cli_bake_pbr_ext.h"
#include "cli_bake_write.h"
#include "cli_gltf_textures.h"

#include <AutoRemesher/TextureBaker>
#include <core/param/texturebaker_pack.h>

#include <core/base/environment.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace cli {

namespace {

    size_t plannedBakeImages(const GltfScene& scene, const std::set<int>& materials, const Options& options);

    bool hasMirroredBakeOverlap(size_t mirrored,
        const std::vector<std::vector<size_t>>& faces,
        const std::vector<std::vector<AutoRemesher::Vector2>>& uvs,
        const std::vector<int>& materials, const std::set<int>& bakedMaterials)
    {
        if (mirrored == 0 || mirrored > faces.size() / 2 || bakedMaterials.empty()
            || uvs.size() != faces.size() || materials.size() != faces.size())
            return false;

        // With packing off, mirrorHalf's suffix still carries the source material and reversed UVs.
        // The per-vertex values are also copied to the reflected vertices.
        for (size_t face = faces.size() - mirrored; face < faces.size(); ++face) {
            const auto& corners = uvs[face];
            if (corners.size() < 3 || corners.size() != faces[face].size() || !bakedMaterials.contains(materials[face]))
                continue;
            const bool inAtlas = std::ranges::all_of(corners, [](const auto& uv) {
                return isBakeAtlasCoordinate(uv.x()) && isBakeAtlasCoordinate(uv.y());
            });
            if (!inAtlas)
                continue;
            for (size_t i = 2; i < corners.size(); ++i) {
                const auto u = corners[i - 1] - corners.front();
                const auto v = corners[i] - corners.front();
                if (std::abs(u.x() * v.y() - u.y() * v.x()) > 1e-15)
                    return true;
            }
        }
        return false;
    }

    // Where a sidecar PNG goes: the two standalone channels have no glTF slot,
    // so they are written next to the output even when the run only writes a GLB.
    std::string sidecarStem(const Options& options, const std::string& objStem)
    {
        if (!objStem.empty())
            return objStem;
        return std::filesystem::path(options.output).replace_extension().string();
    }

    bool hasAssignedMaterials(const GltfScene& scene)
    {
        return std::ranges::any_of(scene.faceMaterialIds, [](int slot) { return slot >= 0; });
    }

    bool hasBoneIds(const GltfScene& scene)
    {
        return !scene.vertices.empty() && scene.skinning.vertexJoints.size() == scene.vertices.size()
            && scene.skinning.vertexWeights.size() == scene.vertices.size();
    }

    // One deterministic id per high triangle for the Color ID channel: the
    // material slot when the source has one, otherwise the top-1 joint of the
    // triangle (the corner carrying the largest weight, ties going to the lower
    // joint index).  -1 means "unknown" and bakes to the neutral grey.
    std::vector<int> colorIdSourceIds(const GltfScene& scene)
    {
        std::vector<int> ids(scene.triangles.size(), -1);
        if (hasAssignedMaterials(scene)) {
            for (size_t triangle = 0; triangle < ids.size() && triangle < scene.faceMaterialIds.size(); ++triangle)
                ids[triangle] = scene.faceMaterialIds[triangle];
            return ids;
        }
        if (!hasBoneIds(scene))
            return ids;
        std::vector<int> vertexJoint(scene.vertices.size(), -1);
        std::vector<double> vertexWeight(scene.vertices.size(), 0.0);
        auto rankSet = [&](const auto& joints, const auto& weights) {
            if (joints.size() != scene.vertices.size() || weights.size() != scene.vertices.size())
                return;
            for (size_t v = 0; v < joints.size(); ++v) {
                for (size_t k = 0; k < joints[v].size(); ++k) {
                    const int joint = joints[v][k];
                    const double weight = weights[v][k];
                    if (joint >= 0 && weight > 0.0 && (weight > vertexWeight[v] || (weight == vertexWeight[v] && joint < vertexJoint[v]))) {
                        vertexWeight[v] = weight;
                        vertexJoint[v] = joint;
                    }
                }
            }
        };
        rankSet(scene.skinning.vertexJoints, scene.skinning.vertexWeights);
        rankSet(scene.skinning.vertexJoints2, scene.skinning.vertexWeights2);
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

    // An ORM atlas can be embedded, written as an OBJ sidecar, or both.
    bool encodeBakedTexture(AutoRemesher::BakeImage& baked, const char* channel, int material,
        GltfMeshOutput::BakedTexture* texture, std::vector<uint8_t>* objPng, std::string* error)
    {
        if (!baked.valid())
            return false;
        ImageRgba image;
        image.width = static_cast<int>(baked.width);
        image.height = static_cast<int>(baked.height);
        image.pixels = std::move(baked.pixels);
        std::vector<uint8_t> png;
        if (!encodeBakeAtlasPng(std::move(image), &png, objPng, error))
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

    std::string emptyVertexBakeError(int material, std::string_view channels)
    {
        return "vertex-mode bake wrote no texels for " + std::string(channels) + " on material "
            + std::to_string(material) + "; mesh export was stopped (earlier sidecars may exist). "
                                         "Increase --bake-res, use --uv-mode corner, or check the source surface.";
    }

    // #34: Height and Color ID, the two channels the glTF material model has no
    // slot for.  Both are written as sidecar PNGs next to the output, so they are
    // inspectable (and usable by a displacement or lookdev pass) without
    // inventing a non-standard extension.
    bool writeStandaloneChannelImages(const Options& options,
        const AutoRemesher::TextureBakeInput& input,
        int material,
        const AutoRemesher::TextureBakeOptions& bakeOptions,
        const AutoRemesher::BakeProjectionCache* projectionCache,
        const std::string& stem,
        const std::string& fileDirectory, bool objSidecar,
        std::map<int, std::string>* heightFiles,
        std::map<int, std::string>* idFiles,
        bool vertexAtlas, std::string* error)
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
        if (options.bakeHeight && material >= 0)
            channels.push_back(StandaloneChannel {
                AutoRemesher::BakeChannel::Height, "_height.png", "height", "bake_height_empty", heightFiles });
        if (options.bakeColorId)
            channels.push_back(StandaloneChannel {
                AutoRemesher::BakeChannel::ColorId, "_id.png", "color id", "bake_id_empty", idFiles });
        AutoRemesher::TextureBakeInput channelInput = input;
        channelInput.material = material;
        const std::string prefix = material < 0 ? stem + "_skin" : stem + "_mat" + std::to_string(material);
        for (const StandaloneChannel& channel : channels) {
            AutoRemesher::TextureBakeStats stats;
            AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeChannel(
                channel.channel, channelInput, bakeOptions, &stats, projectionCache);
            // The raster's covered count is not this channel's yield: a Height or
            // ColorId pass can cover the whole atlas and still match no texel, so
            // the warning has to read the channel's own write count.
            if (!baked.valid() || 0 == stats.written) {
                if (vertexAtlas) {
                    *error = emptyVertexBakeError(material, channel.name);
                    return false;
                }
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
            std::vector<uint8_t> png;
            if (!encodeBakeAtlasPng(std::move(image), objSidecar ? nullptr : &png,
                    objSidecar ? &png : nullptr, error))
                return false;
            const std::string path = prefix + channel.suffix;
            const bool published = material < 0 ? publishNewImage(path, png, error) : writeImageFile(path, png, error);
            if (!published)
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
    const char* override = AutoRemesher::getEnvironment(AutoRemesher::EnvironmentVariable::BakeTexelBudget);
    if (nullptr != override) {
        char* end = nullptr;
        const unsigned long long value = std::strtoull(override, &end, 10);
        if (nullptr != end && end != override && value > 0)
            budget.limitTexels = value;
    }
    return budget;
}

bool bakeExtraMaterialChannels(const ExtraChannelRequest& request)
{
    const BakeSurfacePair& surfaces = request.surfaces;
    const int material = request.material;
    // The channel decides the colour space: emissive is an sRGB texture and is
    // decoded before the taps are blended, occlusion is linear data and is copied
    // through (#34).
    struct ChannelSlot {
        const BakeSourceImages* images;
        AutoRemesher::BakeChannel channel;
        const char* name;
    };
    const ChannelSlot channels[] = {
        { &request.emissiveImages, AutoRemesher::BakeChannel::Emissive, "emissive" },
        { &request.occlusionImages, AutoRemesher::BakeChannel::Occlusion, "occlusion" },
    };
    AutoRemesher::TextureBakeInput input {
        .lowVertices = &surfaces.lowVertices,
        .lowFaces = &surfaces.lowFaces,
        .lowFaceUvs = &surfaces.lowFaceUvs,
        .lowFaceMaterials = &surfaces.lowMaterials,
        .material = material,
        .highVertices = &surfaces.highVertices,
        .highTriangles = &surfaces.highTriangles,
        .highTriangleUvs = &surfaces.highFaceUvs,
        .highFaceMaterials = &surfaces.highFaceMaterials,
    };
    for (const auto& channel : channels) {
        const auto found = channel.images->find(material);
        if (found == channel.images->end())
            continue;
        input.source = &found->second;
        AutoRemesher::TextureBakeStats stats;
        AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeChannel(
            channel.channel, input, request.bakeOptions, &stats, request.projectionCache);
        if (!baked.valid())
            continue;
        ImageRgba output;
        output.width = static_cast<int>(baked.width);
        output.height = static_cast<int>(baked.height);
        output.pixels = std::move(baked.pixels);
        std::vector<uint8_t> png;
        if (!encodePngRgba(output, &png, request.error))
            return false;
        GltfMeshOutput::BakedTexture texture {
            .material = material,
            .width = output.width,
            .height = output.height,
            .channel = channel.name,
            .png = std::move(png),
        };
        request.textures.push_back(std::move(texture));
    }
    return true;
}

int failEmptyVertexBake(const Options& options, int material, std::string_view channels)
{
    const std::string error = emptyVertexBakeError(material, channels);
    if (options.json)
        emitLine(errorEvent(error));
    fprintf(stderr, "error: %s\n", error.c_str());
    return 3;
}

bool needsSourceBoneIds(const Options& options, const GltfScene& scene)
{
    return options.bakeTextures && options.bakeColorId && !scene.faceUvs.empty()
        && !hasAssignedMaterials(scene) && hasBoneIds(scene);
}

int bakeMaterialTextures(const MaterialBakeRequest& request)
{
    const Options& options = request.options;
    const GltfScene& scene = request.scene;
    AutoRemesher::AutoRemesher& remesher = request.remesher;
    const std::vector<int>& remeshedMaterials = request.remeshedMaterials;
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs = request.faceUvs;
    const std::vector<AutoRemesher::Vector3>& normals = request.normals;
    const std::string& objStem = request.objStem;
    const std::string& objDirectory = request.objDirectory;
    const std::vector<std::string>& materialNames = request.materialNames;
    // The loop writes only the channels the caller asked for; a null file set
    // means this run points at none of them (a GLB-only bake).
    BakedFileSet noFiles;
    BakedFileSet& files = (nullptr != request.files) ? *request.files : noFiles;
    if (nullptr != request.wroteMtl)
        *request.wroteMtl = false;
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
    if (!request.glbInput || (!request.writeGlbFile && !request.writeObjFile)) {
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
    BakeSourceImages materialImages;
    BakeSourceImages metallicRoughnessImages;
    BakeSourceImages emissiveImages;
    BakeSourceImages occlusionImages;
    std::vector<BakeSourceImages> extPbrImages;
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
    if (request.haveRemeshedMaterials) {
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
        .lowFaceCornerNormals = request.faceCornerNormals,
        .highFaceIds = &colorIds,
        .lowFaceTangents = request.faceTangents,
    };
    // ORM / Height / Color ID keep their own shorthand: each is written to disk
    // only under --bake-orm / --bake-height / --bake-id, and the MTL's entry
    // check reads the same map it writes.
    std::map<int, std::string>& ormFiles = files.orm;
    std::map<int, std::string>& heightFiles = files.height;
    std::map<int, std::string>& idFiles = files.colorId;
    const std::string channelStem = sidecarStem(options, objStem);
    if (needsSourceBoneIds(options, scene)) {
        const std::string& stem = request.sidecarStemOverride.empty() ? channelStem : request.sidecarStemOverride;
        const AutoRemesher::TextureBakeOptions bakeOptions { .resolution = options.bakeResolution };
        if (!writeStandaloneChannelImages(options, bakeInput, -1, bakeOptions, nullptr, stem,
                objDirectory, request.writeObjFile, nullptr, &idFiles, request.vertexAtlas, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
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
        const AutoRemesher::TextureBakeOptions bakeOptions {
            .resolution = options.bakeResolution,
        };
        // Every channel of this material shares the same UV raster and nearest
        // high-poly projection.  Build it once here; the channel helpers only
        // swap the source image and channel encoding.
        AutoRemesher::TextureBakeInput materialInput = bakeInput;
        materialInput.material = material;
        AutoRemesher::BakeProjectionCache projectionCache;
        AutoRemesher::TextureBaker::buildProjectionCache(materialInput, bakeOptions, &projectionCache);
        if (request.vertexAtlas && !projectionCache.hasProjectedTexels()) {
            Options pbrOnly = options;
            pbrOnly.bakeGeomAo = false;
            pbrOnly.bakeCurvature = false;
            pbrOnly.bakeThickness = false;
            pbrOnly.bakeBentNormal = false;
            if (plannedBakeImages(scene, { material }, pbrOnly) != 0)
                return failEmptyVertexBake(options, material, "material textures");
            continue;
        }
        if (bakeBaseColor) {
            // With no base-colour textures anywhere, bake neutral white.
            const AutoRemesher::BakeImage white {
                .width = 1,
                .height = 1,
                .pixels = { 255, 255, 255, 255 },
            };
            AutoRemesher::TextureBakeStats bakeStats;
            AutoRemesher::TextureBakeInput baseColorInput = materialInput;
            baseColorInput.source = found != materialImages.end() ? &found->second : &white;
            AutoRemesher::BakeImage baked = AutoRemesher::TextureBaker::bakeChannel(
                AutoRemesher::BakeChannel::BaseColor, baseColorInput, bakeOptions, &bakeStats,
                &projectionCache);
            if (request.vertexAtlas && bakeStats.written == 0)
                return failEmptyVertexBake(options, material, "base color");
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
            const int width = encodedImage.width;
            const int height = encodedImage.height;
            std::vector<uint8_t> png;
            std::vector<uint8_t> objPng;
            if (!encodeBakeAtlasPng(std::move(encodedImage), &png,
                    request.writeObjFile ? &objPng : nullptr, &error)) {
                if (options.json)
                    emitLine(errorEvent(error));
                fprintf(stderr, "error: %s\n", error.c_str());
                return 3;
            }
            GltfMeshOutput::BakedTexture texture {
                .material = material,
                .width = width,
                .height = height,
                .png = std::move(png),
            };
            if (request.writeObjFile) {
                const std::string path = objStem + "_mat" + std::to_string(material) + "_basecolor.png";
                if (!writeImageFile(path, objPng, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                files.baseColor[material] = std::filesystem::path(path).filename().string();
            }
            request.bakedTextures->push_back(std::move(texture));
        }

        if (options.bakeNormal) {
            AutoRemesher::TextureBakeStats normalStats;
            AutoRemesher::BakeImage normal = AutoRemesher::TextureBaker::bakeChannel(
                AutoRemesher::BakeChannel::Normal, materialInput, bakeOptions, &normalStats,
                &projectionCache);
            if (request.vertexAtlas && normalStats.written == 0)
                return failEmptyVertexBake(options, material, "normal");
            if (!normal.valid()) {
                emitWarning(options, "bake_normal_failed",
                    "material " + std::to_string(material) + " produced no normal texels", material);
            } else {
                ImageRgba normalImage;
                normalImage.width = static_cast<int>(normal.width);
                normalImage.height = static_cast<int>(normal.height);
                normalImage.pixels = std::move(normal.pixels);
                const int width = normalImage.width;
                const int height = normalImage.height;
                std::vector<uint8_t> normalPng;
                std::vector<uint8_t> objPng;
                if (!encodeBakeAtlasPng(std::move(normalImage), &normalPng,
                        request.writeObjFile ? &objPng : nullptr, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                GltfMeshOutput::BakedTexture normalTexture {
                    .material = material,
                    .width = width,
                    .height = height,
                    .channel = "normal",
                    .png = std::move(normalPng),
                };
                if (request.writeObjFile) {
                    const std::string path = objStem + "_mat" + std::to_string(material) + "_normal.png";
                    if (!writeImageFile(path, objPng, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    files.normal[material] = std::filesystem::path(path).filename().string();
                }
                request.bakedTextures->push_back(std::move(normalTexture));
            }
        }

        const auto mrImage = metallicRoughnessImages.find(material);
        // In ORM mode both slots are written once, by the packed image below; a
        // standalone bake here would race the pack for the same material slot.
        if (!options.bakeOrm && mrImage != metallicRoughnessImages.end()) {
            AutoRemesher::TextureBakeInput mrInput = bakeInput;
            mrInput.material = material;
            mrInput.source = &mrImage->second;
            AutoRemesher::TextureBakeStats mrStats;
            AutoRemesher::BakeImage mrBaked = AutoRemesher::TextureBaker::bakeChannel(
                AutoRemesher::BakeChannel::MetallicRoughness, mrInput, bakeOptions, &mrStats,
                &projectionCache);
            if (mrBaked.valid()) {
                ImageRgba mrImageOut;
                mrImageOut.width = static_cast<int>(mrBaked.width);
                mrImageOut.height = static_cast<int>(mrBaked.height);
                mrImageOut.pixels = std::move(mrBaked.pixels);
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
                request.bakedTextures->push_back(std::move(mrTexture));
            }
        }

        if (options.bakeOrm) {
            GltfMeshOutput::BakedTexture packed;
            std::vector<uint8_t> objPng;
            if (bakeOrmMaterialChannels(metallicRoughnessImages, occlusionImages, bakeInput,
                    material, bakeOptions, nullptr, &packed, &error, &projectionCache,
                    request.writeObjFile ? &objPng : nullptr)) {
                if (request.writeObjFile) {
                    const std::string path = objStem + "_mat" + std::to_string(material) + "_orm.png";
                    if (!writeImageFile(path, objPng, &error)) {
                        if (options.json)
                            emitLine(errorEvent(error));
                        fprintf(stderr, "error: %s\n", error.c_str());
                        return 3;
                    }
                    ormFiles[material] = std::filesystem::path(path).filename().string();
                }
                request.bakedTextures->push_back(std::move(packed));
            }
        }

        // ORM mode owns the occlusion slot, so the standalone bake must not run.
        const BakeSourceImages noOcclusion;
        const BakeSurfacePair surfaces {
            .lowVertices = remesher.remeshedVertices(),
            .lowFaces = remesher.remeshedQuads(),
            .lowFaceUvs = faceUvs,
            .lowMaterials = remeshedMaterials,
            .highVertices = scene.vertices,
            .highTriangles = scene.triangles,
            .highFaceUvs = scene.faceUvs,
            .highFaceMaterials = scene.faceMaterialIds,
        };
        if (!bakeExtraMaterialChannels(ExtraChannelRequest {
                .options = options,
                .emissiveImages = emissiveImages,
                .occlusionImages = options.bakeOrm ? noOcclusion : occlusionImages,
                .surfaces = surfaces,
                .material = material,
                .bakeOptions = bakeOptions,
                .projectionCache = &projectionCache,
                .textures = *request.bakedTextures,
                .error = &error })
            || !bakeExtendedPbrChannels(options, extPbrImages, bakeInput, material,
                bakeOptions, request.bakedTextures, &error, &projectionCache)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }

        if (!writeStandaloneChannelImages(options, bakeInput, material, bakeOptions,
                &projectionCache,
                channelStem, request.writeObjFile ? objDirectory : std::string(), request.writeObjFile,
                request.writeObjFile ? &heightFiles : nullptr,
                request.writeObjFile ? &idFiles : nullptr,
                request.vertexAtlas, &error)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }

    // Only the five channels an MTL can name: the base colour, the normal, and
    // the three packed/standalone maps.  The geometric channels have their own
    // write-back decision one level up.
    const bool hasMtlEntries = !files.baseColor.empty() || !files.normal.empty()
        || !ormFiles.empty() || !heightFiles.empty() || !idFiles.empty();
    if (request.writeObjFile && hasMtlEntries) {
        if (!writeBakeMtl(objStem, materialNames, files.baseColor, files.normal, &error,
                &ormFiles, &heightFiles, &idFiles)) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
        if (nullptr != request.wroteMtl)
            *request.wroteMtl = true;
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
        size_t images = needsSourceBoneIds(options, scene) ? 1 : 0;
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

} // namespace

bool bakeOrmMaterialChannels(const BakeSourceImages& metallicRoughnessImages,
    const BakeSourceImages& occlusionImages,
    const AutoRemesher::TextureBakeInput& input,
    int material,
    const AutoRemesher::TextureBakeOptions& bakeOptions,
    const AutoRemesher::BakeImage* fallbackOcclusion,
    GltfMeshOutput::BakedTexture* packed,
    std::string* error,
    const AutoRemesher::BakeProjectionCache* projectionCache,
    std::vector<uint8_t>* objPng)
{
    const auto mrImage = metallicRoughnessImages.find(material);
    const auto occlusionImage = occlusionImages.find(material);
    const bool haveMr = mrImage != metallicRoughnessImages.end() && mrImage->second.valid();
    const bool haveOcclusion = occlusionImage != occlusionImages.end() && occlusionImage->second.valid();
    const bool haveFallbackOcclusion = nullptr != fallbackOcclusion && fallbackOcclusion->valid();
    if (!haveMr && !haveOcclusion && !haveFallbackOcclusion)
        return false;
    AutoRemesher::TextureBakeInput channelInput = input;
    channelInput.material = material;
    AutoRemesher::BakeImage metallicRoughnessBake;
    if (haveMr) {
        channelInput.source = &mrImage->second;
        metallicRoughnessBake = AutoRemesher::TextureBaker::bakeChannel(
            AutoRemesher::BakeChannel::MetallicRoughness, channelInput, bakeOptions, nullptr,
            projectionCache);
    }
    AutoRemesher::BakeImage occlusionBake;
    if (haveOcclusion) {
        channelInput.source = &occlusionImage->second;
        occlusionBake = AutoRemesher::TextureBaker::bakeChannel(
            AutoRemesher::BakeChannel::Occlusion, channelInput, bakeOptions, nullptr,
            projectionCache);
    } else if (haveFallbackOcclusion) {
        occlusionBake = *fallbackOcclusion;
    }
    AutoRemesher::BakeImage orm = AutoRemesher::packOcclusionMetallicRoughness(occlusionBake, metallicRoughnessBake);
    if (!orm.valid())
        return false;
    return encodeBakedTexture(orm, "occlusionMetallicRoughness", material, packed, objPng, error);
}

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
    const std::vector<AutoRemesher::Vector3> noNormals;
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

    if (mesh.vertexUvs) {
        auto vertexAtlas = options.writeUvs
            ? makeVertexBakeAtlas(*mesh.vertexUvs, mesh.remesher->remeshedQuads(),
                  mesh.remesher->remeshedVertices().size(), options.bakeResolution)
            : std::nullopt;
        if (!vertexAtlas) {
            const std::string message = "vertex-mode baking needs complete, finite UVs in [0,1] with no collapsed "
                                        "UV triangles; enable UV export or use --uv-mode corner";
            if (options.json)
                emitLine(errorEvent(message));
            fprintf(stderr, "error: %s\n", message.c_str());
            return 3;
        }
        product->vertexAtlasCorners = std::move(*vertexAtlas);
    }
    const std::vector<std::vector<AutoRemesher::Vector2>> noFaceUvs;
    const auto* atlasCorners = mesh.vertexUvs ? &product->vertexAtlasCorners : mesh.faceUvs;
    const auto& faceUvs = atlasCorners ? *atlasCorners : noFaceUvs;

    const bool unpacked = !options.uvPacking || options.uvMode == "vertex";
    const bool usesRemesherUvs = mesh.vertexUvs
        ? mesh.vertexUvs == &mesh.remesher->remeshedVertexUvs()
        : mesh.faceUvs == &mesh.remesher->remeshedFaceUvs();
    const bool checkMirroredOverlap = unpacked && usesRemesherUvs
        && mesh.remeshedMaterials == &mesh.remesher->remeshedFaceMaterialIds()
        && mesh.remesher->symmetryStats().mirroredFaces > 0;
    std::set<int> coveredBakeMaterials;
    if (runPbrSourceBake) {
        if (targets.writeGlb && !faceUvs.empty() && !normals.empty()) {
            product->faceTangents = AutoRemesher::TangentSpace::computeFaceCorners(mesh.remesher->remeshedVertices(),
                mesh.remesher->remeshedQuads(), faceUvs, mesh.remesher->remeshedVertexUvs(),
                normals, mesh.faceCornerNormals);
        }
        const int exitCode = bakeMaterialTextures(MaterialBakeRequest {
            .options = options,
            .scene = scene,
            .remesher = *mesh.remesher,
            .remeshedMaterials = remeshedMaterials,
            .haveRemeshedMaterials = !materials.empty(),
            .faceUvs = faceUvs,
            .normals = normals,
            .faceCornerNormals = mesh.faceCornerNormals,
            .faceTangents = product->faceTangents.empty() ? nullptr : &product->faceTangents,
            .objStem = objStem,
            .objDirectory = objDirectory,
            .sidecarStemOverride = targets.sidecarStemOverride,
            .materialNames = materialNames,
            .files = &product->files,
            .bakedTextures = &product->textures,
            .glbInput = targets.glbInput,
            .writeObjFile = targets.writeObj,
            .writeGlbFile = targets.writeGlb,
            .wroteMtl = &product->wroteMtl,
            .vertexAtlas = nullptr != mesh.vertexUvs,
        });
        if (0 != exitCode)
            return exitCode;
        if (checkMirroredOverlap) {
            for (const auto& texture : product->textures)
                coveredBakeMaterials.insert(texture.material);
        }
    }
    unsigned long long sidecarOnlyPixels = 0;
    if (options.hasGeometricBakeChannels()) {
        const std::string sidecarBase = !targets.sidecarStemOverride.empty()
            ? targets.sidecarStemOverride
            : sidecarStem(options, objStem);
        const int geomExit = bakeGeometricChannelsForMesh(options, scene, mesh, targets,
            remeshedMaterials, materials, faceUvs, normals, sidecarBase, product, &sidecarOnlyPixels,
            checkMirroredOverlap && targets.writeGlb ? &coveredBakeMaterials : nullptr);
        if (0 != geomExit)
            return geomExit;
    }
    if (checkMirroredOverlap
        && hasMirroredBakeOverlap(mesh.remesher->symmetryStats().mirroredFaces,
            mesh.remesher->remeshedQuads(), faceUvs, remeshedMaterials, coveredBakeMaterials)) {
        emitWarning(options, "bake_mirrored_uv_overlap",
            "mirrored faces share UVs in the same material; baked texels may overlap and lose differences between sides",
            0, "use --uv-mode corner and omit --no-uv-pack to pack the mirrored charts separately");
    }
    if (targets.writeObj && product->files.any()) {
        std::string mtlError;
        if (!writeBakeMtl(objStem, materialNames, product->files.baseColor,
                product->files.normal, &mtlError, &product->files.orm,
                &product->files.height, &product->files.colorId,
                &product->files.ao, &product->files.curvature,
                &product->files.thickness, &product->files.bentNormal)) {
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
    const bool wroteBoneId = product->files.colorId.contains(-1);
    if (wroteBoneId)
        product->stats.boneIdImages.push_back({ product->files.colorId.at(-1), options.bakeResolution });
    product->stats.pixels += sidecarOnlyPixels + (wroteBoneId ? texelsPerImage : 0);
    product->stats.textures = product->textures.size();
    product->stats.meshes = (!product->textures.empty() || product->stats.geomChannels > 0 || wroteBoneId) ? 1 : 0;
    if (nullptr != budget)
        budget->usedTexels += product->stats.pixels;
    return 0;
}

} // namespace cli
