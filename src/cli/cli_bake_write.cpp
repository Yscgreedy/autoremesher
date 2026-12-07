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

// The write-back half of a bake run: the .mtl sidecar and the JSON block.

#include "cli_bake_write.h"

#include <fstream>
#include <set>

namespace cli {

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
