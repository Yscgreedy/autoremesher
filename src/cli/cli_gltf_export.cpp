#include "cli_bake_pbr_ext.h"
#include "cli_gltf_attributes.h"
#include "cli_gltf_scene.h"
#include "cli_gltf_weld.h"
#include "cli_uv_chart_groups.h"

#include "cli_gltf_compress.h"

#include <AutoRemesher/SkinTransfer>

#include "cli_internal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <meshoptimizer.h>
#include <unordered_map>
#include <utility>

namespace cli {

namespace {

    size_t appendBufferView(JsonValue* document, std::vector<uint8_t>* bin, const void* data, size_t bytes, int target)
    {
        while (bin->size() % 4 != 0)
            bin->push_back(0);
        JsonValue* views = document->find("bufferViews");
        if (nullptr == views || !views->isArray())
            views = &document->set("bufferViews", JsonValue::makeArray());
        const size_t index = views->size();
        JsonValue view = JsonValue::makeObject();
        view.set("buffer", JsonValue::makeInt(0));
        view.set("byteOffset", JsonValue::makeInt(static_cast<long long>(bin->size())));
        view.set("byteLength", JsonValue::makeInt(static_cast<long long>(bytes)));
        if (target > 0)
            view.set("target", JsonValue::makeInt(target));
        views->push(std::move(view));
        const uint8_t* start = static_cast<const uint8_t*>(data);
        bin->insert(bin->end(), start, start + bytes);
        return index;
    }

    size_t appendAccessor(JsonValue* document, size_t bufferView, int componentType, const char* type, size_t count, const double* minimum, const double* maximum, bool normalized = false)
    {
        JsonValue* accessors = document->find("accessors");
        if (nullptr == accessors || !accessors->isArray())
            accessors = &document->set("accessors", JsonValue::makeArray());
        JsonValue accessor = JsonValue::makeObject();
        accessor.set("bufferView", JsonValue::makeInt(static_cast<long long>(bufferView)));
        accessor.set("componentType", JsonValue::makeInt(componentType));
        accessor.set("count", JsonValue::makeInt(static_cast<long long>(count)));
        accessor.set("type", JsonValue::makeString(type));
        if (normalized)
            accessor.set("normalized", JsonValue::makeBool(true));
        if (nullptr != minimum && nullptr != maximum) {
            JsonValue minArray = JsonValue::makeArray();
            JsonValue maxArray = JsonValue::makeArray();
            for (int i = 0; i < 3; ++i) {
                minArray.push(JsonValue::makeNumber(minimum[i]));
                maxArray.push(JsonValue::makeNumber(maximum[i]));
            }
            accessor.set("min", std::move(minArray));
            accessor.set("max", std::move(maxArray));
        }
        accessors->push(std::move(accessor));
        return accessors->size() - 1;
    }

    size_t appendFloatAccessor(JsonValue* document, std::vector<uint8_t>* bin, const std::vector<float>& values, size_t components, const char* type, bool withBounds)
    {
        double minimum[3] = { 0.0, 0.0, 0.0 };
        double maximum[3] = { 0.0, 0.0, 0.0 };
        if (withBounds && !values.empty()) {
            for (size_t c = 0; c < 3 && c < components; ++c) {
                minimum[c] = values[c];
                maximum[c] = values[c];
            }
            for (size_t i = 1; i < values.size() / components; ++i) {
                for (size_t c = 0; c < 3 && c < components; ++c) {
                    minimum[c] = std::min(minimum[c], static_cast<double>(values[i * components + c]));
                    maximum[c] = std::max(maximum[c], static_cast<double>(values[i * components + c]));
                }
            }
        }
        const size_t view = appendBufferView(document, bin, values.data(), values.size() * sizeof(float), 34962);
        return appendAccessor(document, view, 5126, type, values.size() / components,
            withBounds ? minimum : nullptr, withBounds ? maximum : nullptr);
    }

    size_t appendJointAccessor(JsonValue* document, std::vector<uint8_t>* bin, const std::vector<uint16_t>& values)
    {
        const size_t view = appendBufferView(document, bin, values.data(), values.size() * sizeof(uint16_t), 34962);
        return appendAccessor(document, view, 5123, "VEC4", values.size() / 4, nullptr, nullptr);
    }

    size_t appendUint32Accessor(JsonValue* document, std::vector<uint8_t>* bin, const std::vector<uint32_t>& values, const char* type, bool indices)
    {
        const size_t view = appendBufferView(document, bin, values.data(), values.size() * sizeof(uint32_t), indices ? 34963 : 34962);
        return appendAccessor(document, view, 5125, type, values.size(), nullptr, nullptr);
    }

    void markValidIndex(const JsonValue* value, size_t limit, std::vector<bool>* reachable)
    {
        if (nullptr == value || !value->isNumber())
            return;
        const long long index = value->asInt(-1);
        if (index >= 0 && static_cast<size_t>(index) < limit)
            (*reachable)[static_cast<size_t>(index)] = true;
    }

    void remapValidIndex(JsonValue* value, const std::vector<int>& mapping)
    {
        if (nullptr == value || !value->isNumber())
            return;
        const long long oldIndex = value->asInt(-1);
        if (oldIndex < 0 || static_cast<size_t>(oldIndex) >= mapping.size())
            return;
        const int newIndex = mapping[static_cast<size_t>(oldIndex)];
        if (newIndex >= 0)
            *value = JsonValue::makeInt(newIndex);
    }

    bool keyLooksLikeTextureInfo(std::string_view key)
    {
        return key.find("Texture") != std::string_view::npos || key.find("texture") != std::string_view::npos;
    }

    void visitExtensionTextureRefs(JsonValue* node, size_t textureLimit,
        std::vector<bool>* reachable, const std::vector<int>* remap)
    {
        if (nullptr == node)
            return;
        if (node->isObject()) {
            for (auto& [key, val] : node->members) {
                if (keyLooksLikeTextureInfo(key) && val.isObject()) {
                    JsonValue* idx = val.find("index");
                    if (nullptr != reachable)
                        markValidIndex(idx, textureLimit, reachable);
                    if (nullptr != remap)
                        remapValidIndex(idx, *remap);
                }
                visitExtensionTextureRefs(&val, textureLimit, reachable, remap);
            }
        } else if (node->isArray()) {
            for (auto& item : node->items)
                visitExtensionTextureRefs(&item, textureLimit, reachable, remap);
        }
    }

    void visitMaterialTextureRefs(JsonValue* document, size_t textureLimit,
        std::vector<bool>* reachable, const std::vector<int>* remap)
    {
        JsonValue* materials = document->find("materials");
        if (nullptr == materials || !materials->isArray())
            return;
        const auto visitSlot = [&](JsonValue* holder, const char* key) {
            if (nullptr == holder || !holder->isObject())
                return;
            JsonValue* ref = holder->find(key);
            if (nullptr == ref || !ref->isObject())
                return;
            JsonValue* idx = ref->find("index");
            if (nullptr != reachable)
                markValidIndex(idx, textureLimit, reachable);
            if (nullptr != remap)
                remapValidIndex(idx, *remap);
        };
        for (size_t i = 0; i < materials->size(); ++i) {
            JsonValue& material = materials->at(i);
            visitSlot(&material, "normalTexture");
            visitSlot(&material, "occlusionTexture");
            visitSlot(&material, "emissiveTexture");
            JsonValue* pbr = material.find("pbrMetallicRoughness");
            visitSlot(pbr, "baseColorTexture");
            visitSlot(pbr, "metallicRoughnessTexture");
            if (JsonValue* extensions = material.find("extensions"))
                visitExtensionTextureRefs(extensions, textureLimit, reachable, remap);
        }
        if (JsonValue* docExt = document->find("extensions"))
            visitExtensionTextureRefs(docExt, textureLimit, reachable, remap);
    }

    void visitTextureImageRefs(JsonValue* textures, size_t imageLimit,
        std::vector<bool>* reachable, const std::vector<int>* remap)
    {
        if (nullptr == textures || !textures->isArray())
            return;
        for (size_t i = 0; i < textures->size(); ++i) {
            JsonValue& texture = textures->at(i);
            JsonValue* source = texture.find("source");
            if (nullptr != reachable)
                markValidIndex(source, imageLimit, reachable);
            if (nullptr != remap)
                remapValidIndex(source, *remap);
            if (JsonValue* extensions = texture.find("extensions")) {
                if (extensions->isObject()) {
                    for (auto& [extName, extVal] : extensions->members) {
                        (void)extName;
                        if (!extVal.isObject())
                            continue;
                        JsonValue* extSource = extVal.find("source");
                        if (nullptr != reachable)
                            markValidIndex(extSource, imageLimit, reachable);
                        if (nullptr != remap)
                            remapValidIndex(extSource, *remap);
                    }
                }
            }
        }
    }

    void visitAccessorRefs(JsonValue* document, size_t accessorLimit,
        std::vector<bool>* reachable, const std::vector<int>* remap)
    {
        const auto visitField = [&](JsonValue* field) {
            if (nullptr != reachable)
                markValidIndex(field, accessorLimit, reachable);
            if (nullptr != remap)
                remapValidIndex(field, *remap);
        };
        JsonValue* meshes = document->find("meshes");
        if (nullptr != meshes && meshes->isArray()) {
            for (size_t m = 0; m < meshes->size(); ++m) {
                JsonValue& mesh = meshes->at(m);
                JsonValue* primitives = mesh.find("primitives");
                if (nullptr != primitives && primitives->isArray()) {
                    for (size_t p = 0; p < primitives->size(); ++p) {
                        JsonValue& prim = primitives->at(p);
                        JsonValue* attrs = prim.find("attributes");
                        if (nullptr != attrs && attrs->isObject()) {
                            for (auto& [attrName, attrVal] : attrs->members) {
                                (void)attrName;
                                visitField(&attrVal);
                            }
                        }
                        visitField(prim.find("indices"));
                        JsonValue* targets = prim.find("targets");
                        if (nullptr != targets && targets->isArray()) {
                            for (size_t t = 0; t < targets->size(); ++t) {
                                JsonValue& target = targets->at(t);
                                if (target.isObject()) {
                                    for (auto& [attrName, attrVal] : target.members) {
                                        (void)attrName;
                                        visitField(&attrVal);
                                    }
                                }
                            }
                        }
                    }
                }
                JsonValue* extras = mesh.find("extras");
                if (nullptr != extras && extras->isObject()) {
                    JsonValue* quads = extras->find("AR_quads");
                    if (nullptr != quads && quads->isObject()) {
                        visitField(quads->find("faceSizesAccessor"));
                        visitField(quads->find("faceCornersAccessor"));
                    }
                    JsonValue* groups = extras->find("AR_faceGroups");
                    if (nullptr != groups && groups->isObject())
                        visitField(groups->find("faceGroupIdsAccessor"));
                }
            }
        }
        JsonValue* skins = document->find("skins");
        if (nullptr != skins && skins->isArray()) {
            for (size_t s = 0; s < skins->size(); ++s)
                visitField(skins->at(s).find("inverseBindMatrices"));
        }
        JsonValue* animations = document->find("animations");
        if (nullptr != animations && animations->isArray()) {
            for (size_t a = 0; a < animations->size(); ++a) {
                JsonValue* samplers = animations->at(a).find("samplers");
                if (nullptr != samplers && samplers->isArray()) {
                    for (size_t s = 0; s < samplers->size(); ++s) {
                        JsonValue& sampler = samplers->at(s);
                        visitField(sampler.find("input"));
                        visitField(sampler.find("output"));
                    }
                }
            }
        }
        JsonValue* nodes = document->find("nodes");
        if (nullptr != nodes && nodes->isArray()) {
            for (size_t n = 0; n < nodes->size(); ++n) {
                JsonValue* extensions = nodes->at(n).find("extensions");
                if (nullptr == extensions || !extensions->isObject())
                    continue;
                JsonValue* instancing = extensions->find("EXT_mesh_gpu_instancing");
                if (nullptr == instancing || !instancing->isObject())
                    continue;
                JsonValue* attrs = instancing->find("attributes");
                if (nullptr != attrs && attrs->isObject()) {
                    for (auto& [attrName, attrVal] : attrs->members) {
                        (void)attrName;
                        visitField(&attrVal);
                    }
                }
            }
        }
    }

    void visitExtensionBufferViewRefs(JsonValue* node, bool insideExtensions, size_t viewLimit,
        std::vector<bool>* reachable, const std::vector<int>* remap)
    {
        if (nullptr == node)
            return;
        if (node->isObject()) {
            for (auto& [key, val] : node->members) {
                if (insideExtensions && key == "bufferView") {
                    if (nullptr != reachable)
                        markValidIndex(&val, viewLimit, reachable);
                    if (nullptr != remap)
                        remapValidIndex(&val, *remap);
                }
                const bool nextInside = insideExtensions || key == "extensions";
                visitExtensionBufferViewRefs(&val, nextInside, viewLimit, reachable, remap);
            }
        } else if (node->isArray()) {
            for (auto& item : node->items)
                visitExtensionBufferViewRefs(&item, insideExtensions, viewLimit, reachable, remap);
        }
    }

    void visitBufferViewRefs(JsonValue* document, size_t viewLimit,
        std::vector<bool>* reachable, const std::vector<int>* remap)
    {
        const auto visitField = [&](JsonValue* field) {
            if (nullptr != reachable)
                markValidIndex(field, viewLimit, reachable);
            if (nullptr != remap)
                remapValidIndex(field, *remap);
        };
        JsonValue* accessors = document->find("accessors");
        if (nullptr != accessors && accessors->isArray()) {
            for (size_t i = 0; i < accessors->size(); ++i) {
                JsonValue& acc = accessors->at(i);
                visitField(acc.find("bufferView"));
                JsonValue* sparse = acc.find("sparse");
                if (nullptr != sparse && sparse->isObject()) {
                    JsonValue* indices = sparse->find("indices");
                    if (nullptr != indices && indices->isObject())
                        visitField(indices->find("bufferView"));
                    JsonValue* values = sparse->find("values");
                    if (nullptr != values && values->isObject())
                        visitField(values->find("bufferView"));
                }
            }
        }
        JsonValue* images = document->find("images");
        if (nullptr != images && images->isArray()) {
            for (size_t i = 0; i < images->size(); ++i)
                visitField(images->at(i).find("bufferView"));
        }
        visitExtensionBufferViewRefs(document, false, viewLimit, reachable, remap);
    }

    // Garbage-collect orphaned textures, images, accessors and bufferViews, then
    // repack reachable buffer 0 slices tightly with 4-byte alignment in ascending
    // document-index order so output GLBs are compact and byte-for-byte deterministic.
    void compactGltfBinary(JsonValue* document, std::vector<uint8_t>* bin)
    {
        if (nullptr == document || nullptr == bin)
            return;

        // 1. Collect and compact textures referenced by materials or extensions.
        JsonValue* textures = document->find("textures");
        if (nullptr != textures && textures->isArray()) {
            const size_t oldCount = textures->size();
            std::vector<bool> reachable(oldCount, false);
            visitMaterialTextureRefs(document, oldCount, &reachable, nullptr);
            std::vector<int> remap(oldCount, -1);
            JsonValue compacted = JsonValue::makeArray();
            for (size_t i = 0; i < oldCount; ++i) {
                if (!reachable[i])
                    continue;
                remap[i] = static_cast<int>(compacted.size());
                compacted.push(std::move(textures->at(i)));
            }
            visitMaterialTextureRefs(document, oldCount, nullptr, &remap);
            if (compacted.size() > 0)
                document->set("textures", std::move(compacted));
            else
                document->remove("textures");
        }

        // 2. Collect and compact images referenced by surviving textures.
        JsonValue* images = document->find("images");
        if (nullptr != images && images->isArray()) {
            const size_t oldCount = images->size();
            std::vector<bool> reachable(oldCount, false);
            JsonValue* textures = document->find("textures");
            visitTextureImageRefs(textures, oldCount, &reachable, nullptr);
            std::vector<int> remap(oldCount, -1);
            JsonValue compacted = JsonValue::makeArray();
            for (size_t i = 0; i < oldCount; ++i) {
                if (!reachable[i])
                    continue;
                remap[i] = static_cast<int>(compacted.size());
                compacted.push(std::move(images->at(i)));
            }
            visitTextureImageRefs(textures, oldCount, nullptr, &remap);
            if (compacted.size() > 0)
                document->set("images", std::move(compacted));
            else
                document->remove("images");
        }

        // 3. Collect and compact accessors referenced by meshes, AR_quads, skins,
        //    animations, morph targets, and instancing extensions.
        JsonValue* accessors = document->find("accessors");
        if (nullptr != accessors && accessors->isArray()) {
            const size_t oldCount = accessors->size();
            std::vector<bool> reachable(oldCount, false);
            visitAccessorRefs(document, oldCount, &reachable, nullptr);
            std::vector<int> remap(oldCount, -1);
            JsonValue compacted = JsonValue::makeArray();
            for (size_t i = 0; i < oldCount; ++i) {
                if (!reachable[i])
                    continue;
                remap[i] = static_cast<int>(compacted.size());
                compacted.push(std::move(accessors->at(i)));
            }
            visitAccessorRefs(document, oldCount, nullptr, &remap);
            if (compacted.size() > 0)
                document->set("accessors", std::move(compacted));
            else
                document->remove("accessors");
        }

        // 4. Collect reachable bufferViews, repack buffer 0 slices with 4-byte
        //    alignment in strictly ascending index order, and remap all references.
        JsonValue* views = document->find("bufferViews");
        if (nullptr != views && views->isArray()) {
            const size_t oldCount = views->size();
            std::vector<bool> reachable(oldCount, false);
            visitBufferViewRefs(document, oldCount, &reachable, nullptr);
            std::vector<int> remap(oldCount, -1);
            JsonValue compacted = JsonValue::makeArray();
            std::vector<uint8_t> newBin;
            newBin.reserve(bin->size());
            for (size_t i = 0; i < oldCount; ++i) {
                if (!reachable[i])
                    continue;
                JsonValue view = std::move(views->at(i));
                const JsonValue* bufferField = view.find("buffer");
                const long long bufferIndex = (nullptr != bufferField && bufferField->isNumber())
                    ? bufferField->asInt(0)
                    : 0;
                if (bufferIndex == 0) {
                    const JsonValue* offsetField = view.find("byteOffset");
                    const JsonValue* lengthField = view.find("byteLength");
                    const long long rawOffset = (nullptr != offsetField && offsetField->isNumber())
                        ? offsetField->asInt(0)
                        : 0;
                    const long long rawLength = (nullptr != lengthField && lengthField->isNumber())
                        ? lengthField->asInt(0)
                        : 0;
                    const size_t oldOffset = rawOffset > 0 ? static_cast<size_t>(rawOffset) : 0;
                    const size_t sliceLength = rawLength > 0 ? static_cast<size_t>(rawLength) : 0;
                    while (newBin.size() % 4 != 0)
                        newBin.push_back(0);
                    const size_t newOffset = newBin.size();
                    if (oldOffset < bin->size() && sliceLength > 0) {
                        const size_t available = bin->size() - oldOffset;
                        const size_t copyBytes = std::min(sliceLength, available);
                        newBin.insert(newBin.end(),
                            bin->begin() + static_cast<ptrdiff_t>(oldOffset),
                            bin->begin() + static_cast<ptrdiff_t>(oldOffset + copyBytes));
                    }
                    view.set("byteOffset", JsonValue::makeInt(static_cast<long long>(newOffset)));
                } else if (JsonValue* viewExt = view.find("extensions"); nullptr != viewExt && viewExt->isObject()) {
                    if (JsonValue* mo = viewExt->find("EXT_meshopt_compression"); nullptr != mo && mo->isObject()) {
                        const long long extBuf = nullptr != mo->find("buffer") ? mo->find("buffer")->asInt(0) : 0;
                        const long long extOff = nullptr != mo->find("byteOffset") ? mo->find("byteOffset")->asInt(0) : 0;
                        const long long extLen = nullptr != mo->find("byteLength") ? mo->find("byteLength")->asInt(0) : 0;
                        if (extBuf == 0 && extOff >= 0 && extLen > 0) {
                            while (newBin.size() % 4 != 0)
                                newBin.push_back(0);
                            const size_t newOffset = newBin.size();
                            if (static_cast<size_t>(extOff) < bin->size()) {
                                const size_t copyBytes = std::min(static_cast<size_t>(extLen), bin->size() - static_cast<size_t>(extOff));
                                newBin.insert(newBin.end(),
                                    bin->begin() + static_cast<ptrdiff_t>(extOff),
                                    bin->begin() + static_cast<ptrdiff_t>(extOff + copyBytes));
                            }
                            mo->set("byteOffset", JsonValue::makeInt(static_cast<long long>(newOffset)));
                        }
                    }
                }
                remap[i] = static_cast<int>(compacted.size());
                compacted.push(std::move(view));
            }
            visitBufferViewRefs(document, oldCount, nullptr, &remap);
            if (compacted.size() > 0)
                document->set("bufferViews", std::move(compacted));
            else
                document->remove("bufferViews");
            while (newBin.size() % 4 != 0)
                newBin.push_back(0);
            *bin = std::move(newBin);
        }
    }

    bool haveWeldableChartUvs(const GltfMeshOutput& mesh)
    {
        if (nullptr == mesh.faces || nullptr == mesh.faceUvs
            || mesh.faces->size() != mesh.faceUvs->size() || mesh.uvMode != "corner")
            return false;
        const auto coordinateFitsWeldKey = [](double value) {
            // Inspect binary64 so /fp:fast cannot assume away nonfinite inputs.
            static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == sizeof(uint64_t));
            constexpr uint64_t absoluteMask = (uint64_t { 1 } << 63) - 1;
            constexpr double weldUvLimit = static_cast<double>(std::numeric_limits<int64_t>::max()) / 1000000.0;
            return (std::bit_cast<uint64_t>(value) & absoluteMask) < std::bit_cast<uint64_t>(weldUvLimit);
        };
        for (size_t i = 0; i < mesh.faces->size(); ++i) {
            const auto& face = (*mesh.faces)[i];
            const auto& uv = (*mesh.faceUvs)[i];
            if (face.size() < 3 || uv.size() != face.size())
                return false;
            for (const auto& corner : uv) {
                if (!coordinateFitsWeldKey(corner.x()) || !coordinateFitsWeldKey(corner.y()))
                    return false;
            }
        }
        return true;
    }

} // namespace

bool writeGltfScene(const std::string& path, GltfScene* scene, const GltfMeshOutput& mesh, std::string* error,
    std::string* uvMode, size_t* writtenUvs, ExportFileError* fileError)
{
    if (nullptr == scene)
        return false;
    if (nullptr != mesh.uvChartGroupCount && !haveWeldableChartUvs(mesh)) {
        *error = "--auto-groups uv-chart requires complete finite GLB corner UVs in the supported weld range";
        return false;
    }
    GltfWeldResult weld;
    if (!gltfWeldMesh(mesh, &weld, error))
        return false;
    // Both passes only permute the arrays the weld produced: the AR_quads corner
    // list and the triangle buckets move with the vertices, so the polygon block
    // still names the right positions (GPU-order notes: cli_gltf_weld.cpp).  Order
    // matters - the fetch pass reads the cache pass's index stream, else it is a no-op.
    gltfReorderIndices(&weld);
    gltfReorderVertices(&weld);

    std::vector<int> uvChartIds;
    std::vector<std::string> uvChartNames;
    const auto* faceGroupIds = mesh.faceGroupIds;
    const auto* groupNames = mesh.groupNames;
    if (nullptr != mesh.uvChartGroupCount) {
        if (mesh.faces->size() != weld.faceSizes.size()
            || !weld.wroteCornerUv || weld.wroteVertexUv
            || weld.uvs.size() % 2 != 0 || weld.uvs.size() / 2 != weld.uniqueVertices) {
            *error = "--auto-groups uv-chart requires complete exported GLB corner UVs";
            return false;
        }
        std::vector<std::vector<AutoRemesher::Vector2>> uv;
        uv.reserve(weld.faceSizes.size());
        size_t offset = 0;
        for (size_t f = 0; f < weld.faceSizes.size(); ++f) {
            const size_t count = weld.faceSizes[f];
            if (count != (*mesh.faces)[f].size() || count > weld.faceCorners.size() - offset) {
                *error = "--auto-groups uv-chart could not match exported GLB polygon corners";
                return false;
            }
            auto& corners = uv.emplace_back();
            corners.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                const size_t vertex = weld.faceCorners[offset++];
                if (vertex >= weld.uniqueVertices) {
                    *error = "--auto-groups uv-chart encountered an invalid exported GLB UV index";
                    return false;
                }
                corners.emplace_back(weld.uvs[vertex * 2], weld.uvs[vertex * 2 + 1]);
            }
        }
        if (offset != weld.faceCorners.size()) {
            *error = "--auto-groups uv-chart could not match exported GLB polygon corners";
            return false;
        }
        auto groups = uvChartFaceGroups(*mesh.faces, uv);
        if (!groups) {
            *error = "--auto-groups uv-chart requires finite, nondegenerate exported GLB corner UVs";
            return false;
        }
        uvChartIds = std::move(*groups);
        const int last = *std::max_element(uvChartIds.begin(), uvChartIds.end());
        for (int id = 0; id <= last; ++id)
            uvChartNames.push_back("chart_" + std::to_string(id));
        faceGroupIds = &uvChartIds;
        groupNames = &uvChartNames;
    }

    JsonValue& document = scene->json;
    if (nullptr == document.find("accessors"))
        document.set("accessors", JsonValue::makeArray());
    if (nullptr == document.find("bufferViews"))
        document.set("bufferViews", JsonValue::makeArray());

    const bool exportSkin = !weld.joints.empty() && !weld.weights.empty() && scene->skinIndex >= 0;
    const size_t targetMeshIndex = !scene->targets.empty() ? scene->targets[scene->selected].mesh : 0;
    const bool useQuantize = mesh.gltfQuantize;
    GltfPositionQuantization posQuant;
    bool usedMeshQuantization = false;
    size_t meshQuantSaved = 0;

    size_t positionAccessor = static_cast<size_t>(-1);
    if (useQuantize && canQuantizeMeshPositions(document, targetMeshIndex, exportSkin)) {
        const size_t rawBytes = weld.positions.size() * sizeof(float);
        const size_t qBytes = weld.uniqueVertices * 8;
        positionAccessor = appendQuantizedPositionAccessor(&document, &scene->bin, weld.positions, weld.morphPositions, &posQuant);
        usedMeshQuantization = true;
        if (rawBytes > qBytes)
            meshQuantSaved += rawBytes - qBytes;
    } else {
        positionAccessor = appendFloatAccessor(&document, &scene->bin, weld.positions, 3, "VEC3", true);
    }

    size_t normalAccessor = static_cast<size_t>(-1);
    if (!weld.normals.empty()) {
        if (useQuantize) {
            const size_t rawBytes = weld.normals.size() * sizeof(float);
            const size_t qBytes = weld.uniqueVertices * 4;
            normalAccessor = appendQuantizedNormalAccessor(&document, &scene->bin, weld.normals);
            usedMeshQuantization = true;
            if (rawBytes > qBytes)
                meshQuantSaved += rawBytes - qBytes;
        } else {
            normalAccessor = appendFloatAccessor(&document, &scene->bin, weld.normals, 3, "VEC3", false);
        }
    }

    size_t uvAccessor = static_cast<size_t>(-1);
    if (!weld.uvs.empty()) {
        if (useQuantize && canQuantizeUvs(weld.uvs)) {
            const size_t rawBytes = weld.uvs.size() * sizeof(float);
            const size_t qBytes = weld.uniqueVertices * 4;
            uvAccessor = appendQuantizedUvAccessor(&document, &scene->bin, weld.uvs);
            if (rawBytes > qBytes)
                meshQuantSaved += rawBytes - qBytes;
        } else {
            uvAccessor = appendFloatAccessor(&document, &scene->bin, weld.uvs, 2, "VEC2", false);
        }
    }

    // TEXCOORD_1 (#105) stays FLOAT even with KHR_mesh_quantization on: the channel
    // it carries is a lightmap chart, whose precision the quantization table was
    // never chosen for, and a quantized second UV pair buys 4 bytes per vertex.
    size_t uv1Accessor = static_cast<size_t>(-1);
    if (!weld.uvs1.empty())
        uv1Accessor = appendFloatAccessor(&document, &scene->bin, weld.uvs1, 2, "VEC2", false);

    size_t tangentAccessor = static_cast<size_t>(-1);
    if (!weld.tangents.empty()) {
        if (useQuantize) {
            const size_t rawBytes = weld.tangents.size() * sizeof(float);
            const size_t qBytes = weld.uniqueVertices * 4;
            tangentAccessor = appendQuantizedTangentAccessor(&document, &scene->bin, weld.tangents);
            usedMeshQuantization = true;
            if (rawBytes > qBytes)
                meshQuantSaved += rawBytes - qBytes;
        } else {
            tangentAccessor = appendFloatAccessor(&document, &scene->bin, weld.tangents, 4, "VEC4", false);
        }
    }

    size_t jointsAccessor = static_cast<size_t>(-1);
    size_t weightsAccessor = static_cast<size_t>(-1);
    if (exportSkin) {
        jointsAccessor = appendJointAccessor(&document, &scene->bin, weld.joints);
        if (useQuantize) {
            const size_t rawBytes = weld.weights.size() * sizeof(float);
            const size_t qBytes = weld.uniqueVertices * 8;
            weightsAccessor = appendQuantizedWeightsAccessor(&document, &scene->bin, weld.weights);
            if (rawBytes > qBytes)
                meshQuantSaved += rawBytes - qBytes;
        } else {
            weightsAccessor = appendFloatAccessor(&document, &scene->bin, weld.weights, 4, "VEC4", false);
        }
    }

    // JOINTS_1/WEIGHTS_1 (#105).  WEIGHTS_1 stays FLOAT while WEIGHTS_0 may be a
    // normalized ushort: the sum of the two sets is the 1.0 the skin contract
    // promises, and quantizing the second half would spread its error over the
    // first, so the pair is only rounded where the historical writer rounded it.
    size_t joints2Accessor = static_cast<size_t>(-1);
    size_t weights2Accessor = static_cast<size_t>(-1);
    if (exportSkin && !weld.joints2.empty() && weld.joints2.size() == weld.joints.size()) {
        joints2Accessor = appendJointAccessor(&document, &scene->bin, weld.joints2);
        weights2Accessor = appendFloatAccessor(&document, &scene->bin, weld.weights2, 4, "VEC4", false);
    }

    // "_"-prefixed attributes are application data, so they are copied out with
    // the type the source used (SCALAR..VEC4, FLOAT only) and no bounds: min/max
    // is required for POSITION, and appendAccessor writes three components of it.
    std::vector<size_t> customAccessors(weld.customValues.size(), static_cast<size_t>(-1));
    const size_t namedCustomAttributes = nullptr != mesh.customAttributes ? mesh.customAttributes->size() : 0;
    for (size_t a = 0; a < weld.customValues.size() && a < namedCustomAttributes; ++a) {
        if (weld.customValues[a].empty() || 0 == weld.uniqueVertices)
            continue;
        const size_t components = weld.customValues[a].size() / weld.uniqueVertices;
        const char* type = components == 1 ? "SCALAR" : (components == 2 ? "VEC2" : (components == 3 ? "VEC3" : "VEC4"));
        if (components < 1 || components > 4)
            continue;
        customAccessors[a] = appendFloatAccessor(&document, &scene->bin, weld.customValues[a], components, type, false);
    }

    size_t colorAccessor = static_cast<size_t>(-1);
    if (!weld.colors.empty() && (weld.colorComponents == 3 || weld.colorComponents == 4)) {
        if (useQuantize) {
            const size_t rawBytes = weld.colors.size() * sizeof(float);
            const size_t qBytes = weld.uniqueVertices * 4;
            colorAccessor = appendQuantizedColorAccessor(&document, &scene->bin, weld.colors, weld.colorComponents);
            if (rawBytes > qBytes)
                meshQuantSaved += rawBytes - qBytes;
        } else {
            colorAccessor = appendFloatAccessor(&document, &scene->bin, weld.colors, weld.colorComponents,
                weld.colorComponents == 3 ? "VEC3" : "VEC4", false);
        }
    }

    std::vector<size_t> morphPosAccessors;
    std::vector<size_t> morphNormAccessors;
    std::vector<size_t> morphTangentAccessors;
    for (size_t t = 0; t < weld.morphPositions.size(); ++t) {
        if (posQuant.applied) {
            const size_t rawBytes = weld.morphPositions[t].size() * sizeof(float);
            const size_t qBytes = weld.uniqueVertices * 8;
            morphPosAccessors.push_back(appendQuantizedMorphPositionAccessor(&document, &scene->bin, weld.morphPositions[t], posQuant.scale));
            usedMeshQuantization = true;
            if (rawBytes > qBytes)
                meshQuantSaved += rawBytes - qBytes;
        } else {
            morphPosAccessors.push_back(appendFloatAccessor(&document, &scene->bin, weld.morphPositions[t], 3, "VEC3", true));
        }
        // A morph TANGENT target is VEC3 in glTF: the base TANGENT carries the
        // handedness in w, and a delta of a sign would be meaningless.  The
        // migration therefore keeps xyz only (cli_gltf_attributes.cpp) and the
        // consumer applies the base w unchanged.
        if (t < weld.morphTangents.size() && weld.morphTangents[t].size() == weld.uniqueVertices * 3)
            morphTangentAccessors.push_back(appendFloatAccessor(&document, &scene->bin, weld.morphTangents[t], 3, "VEC3", false));
        else
            morphTangentAccessors.push_back(static_cast<size_t>(-1));
        if (t < weld.morphNormals.size() && weld.morphNormals[t].size() == weld.uniqueVertices * 3) {
            if (useQuantize) {
                const size_t rawBytes = weld.morphNormals[t].size() * sizeof(float);
                const size_t qBytes = weld.uniqueVertices * 4;
                morphNormAccessors.push_back(appendQuantizedNormalAccessor(&document, &scene->bin, weld.morphNormals[t]));
                usedMeshQuantization = true;
                if (rawBytes > qBytes)
                    meshQuantSaved += rawBytes - qBytes;
            } else {
                morphNormAccessors.push_back(appendFloatAccessor(&document, &scene->bin, weld.morphNormals[t], 3, "VEC3", false));
            }
        } else {
            morphNormAccessors.push_back(static_cast<size_t>(-1));
        }
    }

    std::map<int, size_t> indexAccessors;
    for (const auto& [matId, indices] : weld.indicesByMaterial) {
        if (useQuantize) {
            const size_t rawBytes = indices.size() * sizeof(uint32_t);
            const size_t qBytes = weld.uniqueVertices < 65535 ? indices.size() * sizeof(uint16_t) : rawBytes;
            indexAccessors[matId] = appendCompactIndexAccessor(&document, &scene->bin, indices, weld.uniqueVertices, true);
            if (rawBytes > qBytes)
                meshQuantSaved += rawBytes - qBytes;
        } else {
            indexAccessors[matId] = appendUint32Accessor(&document, &scene->bin, indices, "SCALAR", true);
        }
    }
    const size_t faceSizesAccessor = appendUint32Accessor(&document, &scene->bin, weld.faceSizes, "SCALAR", false);
    const size_t faceCornersAccessor = appendUint32Accessor(&document, &scene->bin, weld.faceCorners, "SCALAR", false);
    scene->quantizeSavedBytes += meshQuantSaved;

    // Material slots: keep the ones the document already carries, and add the
    // placeholder entries an OBJ material table needs.
    const std::vector<std::string>* names = mesh.materialNames;
    size_t neededMaterials = nullptr != names ? names->size() : 0;
    for (const auto& [matId, indices] : weld.indicesByMaterial) {
        (void)indices;
        if (matId >= 0)
            neededMaterials = std::max(neededMaterials, static_cast<size_t>(matId) + 1);
    }
    if (neededMaterials > 0) {
        JsonValue* materials = document.find("materials");
        if (nullptr == materials || !materials->isArray())
            materials = &document.set("materials", JsonValue::makeArray());
        for (size_t i = 0; i < neededMaterials; ++i) {
            if (i >= materials->size()) {
                JsonValue material = JsonValue::makeObject();
                const std::string name = (nullptr != names && i < names->size()) ? names->at(i) : ("material_" + std::to_string(i));
                material.set("name", JsonValue::makeString(name));
                materials->push(std::move(material));
            } else if (nullptr != names && i < names->size()) {
                JsonValue& material = materials->at(i);
                const JsonValue* name = material.find("name");
                if (nullptr == name || !name->isString() || name->text.empty())
                    material.set("name", JsonValue::makeString(names->at(i)));
            }
        }
    }

    JsonValue primitives = JsonValue::makeArray();
    size_t triangleCount = 0;
    for (const auto& [matId, indices] : weld.indicesByMaterial) {
        if (indices.empty())
            continue;
        triangleCount += indices.size() / 3;
        JsonValue primitive = JsonValue::makeObject();
        JsonValue attributes = JsonValue::makeObject();
        attributes.set("POSITION", JsonValue::makeInt(static_cast<long long>(positionAccessor)));
        if (normalAccessor != static_cast<size_t>(-1))
            attributes.set("NORMAL", JsonValue::makeInt(static_cast<long long>(normalAccessor)));
        if (uvAccessor != static_cast<size_t>(-1))
            attributes.set("TEXCOORD_0", JsonValue::makeInt(static_cast<long long>(uvAccessor)));
        if (uv1Accessor != static_cast<size_t>(-1))
            attributes.set("TEXCOORD_1", JsonValue::makeInt(static_cast<long long>(uv1Accessor)));
        if (tangentAccessor != static_cast<size_t>(-1))
            attributes.set("TANGENT", JsonValue::makeInt(static_cast<long long>(tangentAccessor)));
        if (exportSkin) {
            attributes.set("JOINTS_0", JsonValue::makeInt(static_cast<long long>(jointsAccessor)));
            attributes.set("WEIGHTS_0", JsonValue::makeInt(static_cast<long long>(weightsAccessor)));
            // The second set goes on every primitive that carries the first: glTF
            // reads JOINTS_1/WEIGHTS_1 as a continuation of the same skin, so a
            // primitive with only four influences would quietly drop the ones the
            // caller asked to keep.
            if (joints2Accessor != static_cast<size_t>(-1) && weights2Accessor != static_cast<size_t>(-1)) {
                attributes.set("JOINTS_1", JsonValue::makeInt(static_cast<long long>(joints2Accessor)));
                attributes.set("WEIGHTS_1", JsonValue::makeInt(static_cast<long long>(weights2Accessor)));
            }
        }
        if (colorAccessor != static_cast<size_t>(-1))
            attributes.set("COLOR_0", JsonValue::makeInt(static_cast<long long>(colorAccessor)));
        for (size_t a = 0; a < customAccessors.size(); ++a) {
            if (customAccessors[a] == static_cast<size_t>(-1))
                continue;
            attributes.set(mesh.customAttributes->at(a).name,
                JsonValue::makeInt(static_cast<long long>(customAccessors[a])));
        }
        primitive.set("attributes", std::move(attributes));
        if (!morphPosAccessors.empty()) {
            JsonValue targets = JsonValue::makeArray();
            for (size_t t = 0; t < morphPosAccessors.size(); ++t) {
                JsonValue targetObj = JsonValue::makeObject();
                targetObj.set("POSITION", JsonValue::makeInt(static_cast<long long>(morphPosAccessors[t])));
                if (morphNormAccessors[t] != static_cast<size_t>(-1))
                    targetObj.set("NORMAL", JsonValue::makeInt(static_cast<long long>(morphNormAccessors[t])));
                if (morphTangentAccessors[t] != static_cast<size_t>(-1))
                    targetObj.set("TANGENT", JsonValue::makeInt(static_cast<long long>(morphTangentAccessors[t])));
                targets.push(std::move(targetObj));
            }
            primitive.set("targets", std::move(targets));
        }
        primitive.set("indices", JsonValue::makeInt(static_cast<long long>(indexAccessors[matId])));
        primitive.set("mode", JsonValue::makeInt(4));
        if (matId >= 0)
            primitive.set("material", JsonValue::makeInt(matId));
        primitives.push(std::move(primitive));
    }

    JsonValue* meshes = document.find("meshes");
    if (nullptr == meshes || !meshes->isArray() || scene->targets.empty()) {
        *error = "the document has no mesh to patch";
        return false;
    }
    const size_t meshIndex = scene->targets[scene->selected].mesh;
    if (meshIndex >= meshes->size()) {
        *error = "target mesh index is out of range while patching";
        return false;
    }
    JsonValue& meshEntry = meshes->at(meshIndex);
    meshEntry.set("primitives", std::move(primitives));
    if (posQuant.applied)
        applyPositionQuantizationToNodes(&document, meshIndex, posQuant);
    if (usedMeshQuantization)
        addGltfExtension(&document, "KHR_mesh_quantization", true);
    if (!exportSkin) {
        // A node whose skin index survives but whose primitives carry no
        // JOINTS_0/WEIGHTS_0 is invalid glTF (a validator rejects it).  The
        // remeshed mesh is not skinned yet, so the reference is detached; the
        // skins[] block itself stays, so nothing else in the document loses data
        // and a later pass can rebind just by supplying joints/weights.
        JsonValue* nodes = document.find("nodes");
        if (nullptr != nodes && nodes->isArray()) {
            // Every node that draws this mesh, not just the one the pipeline
            // imported: a prop node can share the same meshIndex, and leaving
            // its skin bound would point it at primitives without JOINTS_0
            // (a glTF validator error, and a dangling rig in the DCC).
            for (size_t nodeIndex = 0; nodeIndex < nodes->size(); ++nodeIndex) {
                JsonValue& node = nodes->at(nodeIndex);
                const JsonValue* nodeMesh = node.find("mesh");
                if (nullptr != nodeMesh && nodeMesh->isNumber()
                    && static_cast<size_t>(nodeMesh->asInt(-1)) == meshIndex)
                    node.remove("skin");
            }
        }
    }
    JsonValue* extras = meshEntry.find("extras");
    if (nullptr == extras || !extras->isObject())
        extras = &meshEntry.set("extras", JsonValue::makeObject());
    JsonValue quadBlock = JsonValue::makeObject();
    size_t quadCount = 0;
    for (const uint32_t size : weld.faceSizes) {
        if (size == 4)
            ++quadCount;
    }
    quadBlock.set("note", JsonValue::makeString("glTF primitives are triangles only; this block is the exact polygon list over the deduplicated vertex list"));
    quadBlock.set("faces", JsonValue::makeInt(static_cast<long long>(weld.faceSizes.size())));
    quadBlock.set("quads", JsonValue::makeInt(static_cast<long long>(quadCount)));
    quadBlock.set("faceSizesAccessor", JsonValue::makeInt(static_cast<long long>(faceSizesAccessor)));
    quadBlock.set("faceCornersAccessor", JsonValue::makeInt(static_cast<long long>(faceCornersAccessor)));
    quadBlock.set("triangles", JsonValue::makeInt(static_cast<long long>(triangleCount)));
    extras->set("AR_quads", std::move(quadBlock));
    if (nullptr != faceGroupIds && nullptr != groupNames && !groupNames->empty()
        && faceGroupIds->size() == weld.faceSizes.size()) {
        std::vector<uint32_t> groupIdsU32(faceGroupIds->size(), 0xffffffffu);
        for (size_t f = 0; f < faceGroupIds->size(); ++f) {
            const int gid = (*faceGroupIds)[f];
            if (gid >= 0 && static_cast<size_t>(gid) < groupNames->size())
                groupIdsU32[f] = static_cast<uint32_t>(gid);
        }
        const size_t groupIdsAccessor = appendUint32Accessor(&document, &scene->bin, groupIdsU32, "SCALAR", false);
        JsonValue groupBlock = JsonValue::makeObject();
        JsonValue nameList = JsonValue::makeArray();
        for (const std::string& gname : *groupNames)
            nameList.push(JsonValue::makeString(gname));
        groupBlock.set("names", std::move(nameList));
        groupBlock.set("faceGroupIdsAccessor", JsonValue::makeInt(static_cast<long long>(groupIdsAccessor)));
        extras->set("AR_faceGroups", std::move(groupBlock));
    }

    if (nullptr != mesh.bakedTextures && !mesh.bakedTextures->empty()) {
        const auto ensureArray = [&document](const char* key) {
            JsonValue* value = document.find(key);
            if (nullptr == value || !value->isArray())
                document.set(key, JsonValue::makeArray());
        };
        ensureArray("materials");
        ensureArray("images");
        ensureArray("textures");
        ensureArray("samplers");
        ensureArray("bufferViews");
        if (JsonValue* samplers = document.find("samplers"); nullptr != samplers && samplers->size() == 0) {
            JsonValue sampler = JsonValue::makeObject();
            sampler.set("magFilter", JsonValue::makeInt(9729)); // LINEAR
            sampler.set("minFilter", JsonValue::makeInt(9987)); // LINEAR_MIPMAP_LINEAR
            sampler.set("wrapS", JsonValue::makeInt(10497)); // REPEAT
            sampler.set("wrapT", JsonValue::makeInt(10497));
            samplers->push(std::move(sampler));
        }
        std::vector<std::string> usedExtensions;
        for (const GltfMeshOutput::BakedTexture& baked : *mesh.bakedTextures) {
            if (baked.png.empty() || baked.material < 0)
                continue;
            const size_t view = appendBufferView(&document, &scene->bin,
                baked.png.data(), baked.png.size(), 0);
            JsonValue* materials = document.find("materials");
            JsonValue* images = document.find("images");
            JsonValue* textures = document.find("textures");
            while (materials->size() <= static_cast<size_t>(baked.material)) {
                JsonValue material = JsonValue::makeObject();
                material.set("name", JsonValue::makeString("material_" + std::to_string(materials->size())));
                materials->push(std::move(material));
            }
            JsonValue image = JsonValue::makeObject();
            image.set("bufferView", JsonValue::makeInt(static_cast<long long>(view)));
            image.set("mimeType", JsonValue::makeString("image/png"));
            image.set("name", JsonValue::makeString("baked_" + std::to_string(baked.material)));
            images->push(std::move(image));
            JsonValue texture = JsonValue::makeObject();
            texture.set("sampler", JsonValue::makeInt(0));
            texture.set("source", JsonValue::makeInt(static_cast<long long>(images->size() - 1)));
            texture.set("name", JsonValue::makeString("baked_" + std::to_string(baked.material)));
            textures->push(std::move(texture));
            JsonValue& material = materials->at(static_cast<size_t>(baked.material));
            JsonValue* pbr = material.find("pbrMetallicRoughness");
            if (nullptr == pbr || !pbr->isObject())
                pbr = &material.set("pbrMetallicRoughness", JsonValue::makeObject());
            JsonValue reference = JsonValue::makeObject();
            reference.set("index", JsonValue::makeInt(static_cast<long long>(textures->size() - 1)));
            if (baked.channel == "normal")
                material.set("normalTexture", std::move(reference));
            else if (baked.channel == "occlusion")
                material.set("occlusionTexture", std::move(reference));
            else if (baked.channel == "emissive")
                material.set("emissiveTexture", std::move(reference));
            else if (baked.channel == "metallicRoughness")
                pbr->set("metallicRoughnessTexture", std::move(reference));
            else if (baked.channel == "occlusionMetallicRoughness") {
                // glTF packs occlusion/roughness/metallic into one image and reads
                // it through two slots, so both references carry the same texture
                // index (#34); the material keeps its factors either way.
                pbr->set("metallicRoughnessTexture", reference);
                material.set("occlusionTexture", std::move(reference));
            } else if (baked.channel == "thickness") {
                JsonValue* matExt = material.find("extensions");
                if (nullptr == matExt || !matExt->isObject())
                    matExt = &material.set("extensions", JsonValue::makeObject());
                JsonValue* volume = matExt->find("KHR_materials_volume");
                if (nullptr == volume || !volume->isObject())
                    volume = &matExt->set("KHR_materials_volume", JsonValue::makeObject());
                volume->set("thicknessTexture", std::move(reference));
                const JsonValue* existingFactor = volume->find("thicknessFactor");
                if (nullptr == existingFactor || !existingFactor->isNumber()
                    || existingFactor->asNumber(0.0) <= 0.0) {
                    const double factor = baked.thicknessFactor > 0.0 ? baked.thicknessFactor : 1.0;
                    volume->set("thicknessFactor", JsonValue::makeNumber(factor));
                }
                usedExtensions.emplace_back("KHR_materials_volume");
            } else {
                std::string usedExt;
                if (bindExtendedPbrBakedTexture(&material, baked.channel,
                        static_cast<long long>(textures->size() - 1), &usedExt)) {
                    if (!usedExt.empty())
                        usedExtensions.push_back(std::move(usedExt));
                } else {
                    pbr->set("baseColorTexture", std::move(reference));
                }
            }
        }
        recordGltfExtensionsUsed(&document, usedExtensions);
    }

    compactGltfBinary(&document, &scene->bin);

    size_t uncompressedViewsBytes = 0;
    if (const JsonValue* views = document.find("bufferViews"); nullptr != views && views->isArray()) {
        for (size_t vi = 0; vi < views->size(); ++vi) {
            const JsonValue* len = views->at(vi).find("byteLength");
            const size_t bytes = (nullptr != len && len->isNumber() && len->asInt(0) > 0)
                ? static_cast<size_t>(len->asInt(0))
                : 0;
            uncompressedViewsBytes += (bytes + 3u) & ~static_cast<size_t>(3u);
        }
    }
    scene->binBytesRaw = uncompressedViewsBytes + scene->quantizeSavedBytes;

    if (mesh.gltfCompress == "meshopt") {
        if (!applyMeshoptCompression(&document, &scene->bin, meshIndex, error))
            return false;
    }

    while (scene->bin.size() % 4 != 0)
        scene->bin.push_back(0);
    scene->binBytesFinal = scene->bin.size();
    JsonValue* buffers = document.find("buffers");
    if (nullptr == buffers || !buffers->isArray() || buffers->size() == 0) {
        JsonValue fresh = JsonValue::makeArray();
        JsonValue buffer = JsonValue::makeObject();
        buffer.set("byteLength", JsonValue::makeInt(static_cast<long long>(scene->bin.size())));
        fresh.push(std::move(buffer));
        document.set("buffers", std::move(fresh));
    } else {
        buffers->at(0).set("byteLength", JsonValue::makeInt(static_cast<long long>(scene->bin.size())));
    }

    std::string jsonText = dumpJson(document);
    while (jsonText.size() % 4 != 0)
        jsonText.push_back(' ');
    const bool fits = jsonText.size() < 0xFFFFFFF0ull && scene->bin.size() < 0xFFFFFFF0ull;
    if (!fits) {
        *error = "the glTF document is too large for a 32-bit GLB length";
        return false;
    }
    const size_t totalLength = 12 + 8 + jsonText.size() + 8 + scene->bin.size();
    const std::string temporaryPath = path + ".tmp";
    ExportStream file(temporaryPath);
    if (file.failed()) {
        if (nullptr != fileError)
            *fileError = file.error();
        *error = "failed to write " + displayPath(path);
        return false;
    }
    const auto putUint32 = [&file](uint32_t value) {
        uint8_t bytes[4] = { static_cast<uint8_t>(value & 0xff), static_cast<uint8_t>((value >> 8) & 0xff),
            static_cast<uint8_t>((value >> 16) & 0xff), static_cast<uint8_t>((value >> 24) & 0xff) };
        file.write(bytes, sizeof(bytes));
    };
    file.write("glTF", 4);
    putUint32(2);
    putUint32(static_cast<uint32_t>(totalLength));
    putUint32(static_cast<uint32_t>(jsonText.size()));
    putUint32(0x4e4f534a);
    file.write(jsonText.data(), jsonText.size());
    putUint32(static_cast<uint32_t>(scene->bin.size()));
    putUint32(0x004e4942);
    if (!scene->bin.empty())
        file.write(scene->bin.data(), scene->bin.size());
    file.close();
    if (file.failed()) {
        if (nullptr != fileError)
            *fileError = file.error();
        *error = "failed to write " + displayPath(path);
        remove(temporaryPath.c_str());
        return false;
    }
    errno = 0;
    if (!replaceFile(temporaryPath, path)) {
        if (nullptr != fileError)
            *fileError = { ExportFileStage::ReplaceOutput, errno };
        *error = "failed to replace " + displayPath(path);
        return false;
    }
    if (nullptr != mesh.uvChartGroupCount)
        *mesh.uvChartGroupCount = uvChartNames.size();
    if (nullptr != uvMode) {
        if (weld.wroteCornerUv && weld.wroteVertexUv)
            *uvMode = "hybrid";
        else if (weld.wroteCornerUv)
            *uvMode = "corner";
        else if (weld.wroteVertexUv)
            *uvMode = "vertex";
        else
            *uvMode = "none";
    }
    if (nullptr != writtenUvs)
        *writtenUvs = weld.wroteUv ? weld.uniqueVertices : 0;
    return true;
}

} // namespace cli
