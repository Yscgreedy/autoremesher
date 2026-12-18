#include "cli_bake_geom.h"

#include "cli_bake_write.h"

#include "cli_gltf_textures.h"
#include "cli_image_io.h"
#include "cli_report.h"

#include <AutoRemesher/TextureBaker>

#include <cstdio>
#include <filesystem>
#include <map>

namespace cli {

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
    unsigned long long* sidecarOnlyPixels,
    std::set<int>* coveredEmbeddedMaterials)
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

    BakeSourceImages metallicRoughnessImages;
    BakeSourceImages occlusionImages;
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
        .lowFaceCornerNormals = mesh.faceCornerNormals,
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
        if (mesh.vertexUvs && geom.stats.written == 0)
            return failEmptyVertexBake(options, material, "geometric channels");
        const std::string matPrefix = sidecarBase + "_mat" + std::to_string(material);
        const auto recordCoveredEmbeddedMaterial = [&]() {
            if (nullptr != coveredEmbeddedMaterials && geom.stats.written > 0)
                coveredEmbeddedMaterials->insert(material);
        };

        if (options.bakeGeomAo && geom.geometricAo.valid()) {
            const bool hasSourceOcclusion = occlusionImages.contains(material);
            if (options.bakeOrm && !hasSourceOcclusion) {
                GltfMeshOutput::BakedTexture packed;
                std::vector<uint8_t> objPng;
                if (bakeOrmMaterialChannels(metallicRoughnessImages, occlusionImages, matInput,
                        material, bakeOptions, &geom.geometricAo, &packed, &error, nullptr,
                        targets.writeObj ? &objPng : nullptr)) {
                    if (targets.writeObj) {
                        const std::string ormPath = matPrefix + "_orm.png";
                        if (!writeImageFile(ormPath, objPng, &error)) {
                            if (options.json)
                                emitLine(errorEvent(error));
                            fprintf(stderr, "error: %s\n", error.c_str());
                            return 3;
                        }
                        product->files.orm[material] = std::filesystem::path(ormPath).filename().string();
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
                    recordCoveredEmbeddedMaterial();
                    ++product->stats.geomChannels;
                }
            } else {
                ImageRgba aoImg;
                aoImg.width = static_cast<int>(geom.geometricAo.width);
                aoImg.height = static_cast<int>(geom.geometricAo.height);
                aoImg.pixels = std::move(geom.geometricAo.pixels);
                const int width = aoImg.width;
                const int height = aoImg.height;
                std::vector<uint8_t> aoPng;
                std::vector<uint8_t> objPng;
                const bool embedAo = targets.writeGlb && !hasSourceOcclusion;
                if (!encodeBakeAtlasPng(std::move(aoImg), (!targets.writeObj || embedAo) ? &aoPng : nullptr,
                        targets.writeObj ? &objPng : nullptr, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                const std::string aoPath = matPrefix + "_ao.png";
                if (!writeImageFile(aoPath, targets.writeObj ? objPng : aoPng, &error)) {
                    if (options.json)
                        emitLine(errorEvent(error));
                    fprintf(stderr, "error: %s\n", error.c_str());
                    return 3;
                }
                product->files.ao[material] = std::filesystem::path(aoPath).filename().string();
                if (embedAo) {
                    GltfMeshOutput::BakedTexture tex {
                        .material = material,
                        .width = width,
                        .height = height,
                        .channel = "occlusion",
                        .png = std::move(aoPng),
                    };
                    product->textures.push_back(std::move(tex));
                    recordCoveredEmbeddedMaterial();
                } else if (sidecarOnlyPixels) {
                    *sidecarOnlyPixels += static_cast<unsigned long long>(width)
                        * static_cast<unsigned long long>(height);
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
            const int width = out.width;
            const int height = out.height;
            std::vector<uint8_t> png;
            std::vector<uint8_t> objPng;
            const bool embed = embedThickness && targets.writeGlb;
            if (!encodeBakeAtlasPng(std::move(out), (!targets.writeObj || embed) ? &png : nullptr,
                    targets.writeObj ? &objPng : nullptr, &error))
                return false;
            const std::string path = matPrefix + suffix;
            if (!writeImageFile(path, targets.writeObj ? objPng : png, &error))
                return false;
            if (fileMap)
                (*fileMap)[material] = std::filesystem::path(path).filename().string();
            if (embed) {
                GltfMeshOutput::BakedTexture tex {
                    .material = material,
                    .width = width,
                    .height = height,
                    .channel = "thickness",
                    .thicknessFactor = geom.thicknessMaxDistance,
                    .png = std::move(png),
                };
                product->textures.push_back(std::move(tex));
                recordCoveredEmbeddedMaterial();
            } else if (sidecarOnlyPixels) {
                *sidecarOnlyPixels += static_cast<unsigned long long>(width)
                    * static_cast<unsigned long long>(height);
            }
            ++product->stats.geomChannels;
            return true;
        };

        if ((options.bakeCurvature && !writeSidecarGeom(geom.curvature, "_curvature.png", &product->files.curvature, false))
            || (options.bakeBentNormal && !writeSidecarGeom(geom.bentNormal, "_bentnormal.png", &product->files.bentNormal, false))
            || (options.bakeThickness && !writeSidecarGeom(geom.thickness, "_thickness.png", &product->files.thickness, true))) {
            if (options.json)
                emitLine(errorEvent(error));
            fprintf(stderr, "error: %s\n", error.c_str());
            return 3;
        }
    }
    return 0;
}

} // namespace cli
