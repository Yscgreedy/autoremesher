#include "cli_gltf_scene.h"

#include <AutoRemesher/SkinTransfer>

#include "cli_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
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

    int32_t quantizeNormal(double value)
    {
        return static_cast<int32_t>(std::llround(value * 100000.0));
    }

    int64_t quantizeUv(double value)
    {
        return static_cast<int64_t>(std::llround(value * 1000000.0));
    }

    struct WeldKey {
        uint32_t vertex = 0;
        int32_t nx = 0;
        int32_t ny = 0;
        int32_t nz = 0;
        int64_t u = 0;
        int64_t v = 0;
        int32_t material = -1;
        int32_t tx = 0;
        int32_t ty = 0;
        int32_t tz = 0;
        int32_t tangentW = 0;

        bool operator==(const WeldKey& other) const
        {
            return vertex == other.vertex && nx == other.nx && ny == other.ny && nz == other.nz
                && u == other.u && v == other.v && material == other.material
                && tx == other.tx && ty == other.ty && tz == other.tz && tangentW == other.tangentW;
        }
    };

    struct WeldKeyHash {
        size_t operator()(const WeldKey& key) const
        {
            size_t hash = 1469598103934665603ull;
            const auto mix = [&hash](long long value) {
                hash ^= static_cast<size_t>(value);
                hash *= 1099511628211ull;
            };
            mix(key.vertex);
            mix(key.nx);
            mix(key.ny);
            mix(key.nz);
            mix(key.u);
            mix(key.v);
            mix(key.material);
            mix(key.tx);
            mix(key.ty);
            mix(key.tz);
            mix(key.tangentW);
            return hash;
        }
    };

    struct WeldResult {
        std::vector<float> positions;
        std::vector<float> normals;
        std::vector<float> uvs;
        std::vector<float> tangents;
        std::vector<uint16_t> joints;
        std::vector<float> weights;
        std::vector<float> colors;
        size_t colorComponents = 0;
        std::vector<std::vector<float>> morphPositions;
        std::vector<std::vector<float>> morphNormals;
        std::vector<uint32_t> faceSizes;
        std::vector<uint32_t> faceCorners;
        std::map<int, std::vector<uint32_t>> indicesByMaterial;
        size_t uniqueVertices = 0;
        bool wroteUv = false;
        bool wroteCornerUv = false;
        bool wroteVertexUv = false;
    };

    bool weldMesh(const GltfMeshOutput& mesh, WeldResult* result, std::string* error)
    {
        if (nullptr == mesh.vertices || nullptr == mesh.faces) {
            *error = "nothing to write: the mesh arrays are null";
            return false;
        }
        const std::vector<AutoRemesher::Vector3>& vertices = *mesh.vertices;
        const std::vector<std::vector<size_t>>& faces = *mesh.faces;
        if (vertices.empty() || faces.empty()) {
            *error = "nothing to write: the mesh is empty";
            return false;
        }
        const bool cornerUvRequested = mesh.uvMode == "corner" || mesh.uvMode == "hybrid";
        const bool vertexUvRequested = mesh.uvMode != "corner";
        const bool hasVertexUvs = vertexUvRequested && nullptr != mesh.vertexUvs && mesh.vertexUvs->size() == vertices.size();
        const bool hasFaceUvs = cornerUvRequested && nullptr != mesh.faceUvs && mesh.faceUvs->size() == faces.size();
        const bool hasNormals = nullptr != mesh.normals && mesh.normals->size() == vertices.size();
        const bool hasVertexTangents = nullptr != mesh.tangents && mesh.tangents->size() == vertices.size();
        const bool hasFaceTangents = nullptr != mesh.faceTangents && mesh.faceTangents->size() == faces.size();
        const bool hasTangents = hasVertexTangents || hasFaceTangents;
        const bool hasJoints = nullptr != mesh.joints && nullptr != mesh.weights
            && mesh.joints->size() == vertices.size() && mesh.weights->size() == vertices.size();
        const size_t colorComponents = (nullptr != mesh.vertexColors && mesh.vertexColors->size() == vertices.size()
                                           && (mesh.vertexColorComponents == 3 || mesh.vertexColorComponents == 4))
            ? mesh.vertexColorComponents
            : 0;
        result->colorComponents = colorComponents;
        const bool hasMorphTargets = nullptr != mesh.morphTargets && !mesh.morphTargets->empty();
        if (hasMorphTargets) {
            result->morphPositions.resize(mesh.morphTargets->size());
            result->morphNormals.resize(mesh.morphTargets->size());
        }
        bool anyUv = false;
        bool tangentComplete = true;
        std::unordered_map<WeldKey, uint32_t, WeldKeyHash> unique;
        unique.reserve(vertices.size() * 2);
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::vector<size_t>& face = faces[faceIndex];
            if (face.size() < 3)
                continue;
            const bool faceHasCornerUvs = hasFaceUvs && mesh.faceUvs->at(faceIndex).size() == face.size();
            const int material = (nullptr != mesh.faceMaterialIds && mesh.faceMaterialIds->size() == faces.size())
                ? mesh.faceMaterialIds->at(faceIndex)
                : -1;
            std::vector<uint32_t> corners;
            corners.reserve(face.size());
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t vertexIndex = face[corner];
                if (vertexIndex >= vertices.size()) {
                    *error = "face corner is out of range while welding";
                    return false;
                }
                WeldKey key;
                key.vertex = static_cast<uint32_t>(vertexIndex);
                key.material = material;
                if (hasNormals) {
                    const AutoRemesher::Vector3& normal = mesh.normals->at(vertexIndex);
                    key.nx = quantizeNormal(normal.x());
                    key.ny = quantizeNormal(normal.y());
                    key.nz = quantizeNormal(normal.z());
                }
                AutoRemesher::Vector2 uv;
                bool haveUv = false;
                if (faceHasCornerUvs) {
                    uv = mesh.faceUvs->at(faceIndex)[corner];
                    haveUv = true;
                } else if (hasVertexUvs) {
                    uv = mesh.vertexUvs->at(vertexIndex);
                    haveUv = true;
                }
                if (haveUv) {
                    key.u = quantizeUv(uv.x());
                    key.v = quantizeUv(uv.y());
                    anyUv = true;
                }
                std::array<double, 4> cornerTangent { { 0.0, 0.0, 0.0, 1.0 } };
                bool haveTangent = false;
                if (hasFaceTangents && mesh.faceTangents->at(faceIndex).size() == face.size()) {
                    cornerTangent = mesh.faceTangents->at(faceIndex)[corner];
                    haveTangent = true;
                } else if (hasVertexTangents) {
                    cornerTangent = mesh.tangents->at(vertexIndex);
                    haveTangent = true;
                }
                if (hasTangents && !haveTangent)
                    tangentComplete = false;
                if (haveTangent) {
                    key.tx = quantizeNormal(cornerTangent[0]);
                    key.ty = quantizeNormal(cornerTangent[1]);
                    key.tz = quantizeNormal(cornerTangent[2]);
                    key.tangentW = cornerTangent[3] < 0.0 ? -1 : 1;
                }
                const auto found = unique.find(key);
                uint32_t index = 0;
                if (found != unique.end()) {
                    index = found->second;
                } else {
                    index = static_cast<uint32_t>(result->uniqueVertices++);
                    unique.emplace(key, index);
                    const AutoRemesher::Vector3& position = vertices[vertexIndex];
                    result->positions.push_back(static_cast<float>(position.x()));
                    result->positions.push_back(static_cast<float>(position.y()));
                    result->positions.push_back(static_cast<float>(position.z()));
                    if (hasNormals) {
                        const AutoRemesher::Vector3& normal = mesh.normals->at(vertexIndex);
                        result->normals.push_back(static_cast<float>(normal.x()));
                        result->normals.push_back(static_cast<float>(normal.y()));
                        result->normals.push_back(static_cast<float>(normal.z()));
                    }
                    if (haveUv) {
                        result->uvs.push_back(static_cast<float>(uv.x()));
                        result->uvs.push_back(static_cast<float>(uv.y()));
                        result->wroteUv = true;
                        if (faceHasCornerUvs)
                            result->wroteCornerUv = true;
                        else
                            result->wroteVertexUv = true;
                    }
                    if (haveTangent) {
                        result->tangents.push_back(static_cast<float>(cornerTangent[0]));
                        result->tangents.push_back(static_cast<float>(cornerTangent[1]));
                        result->tangents.push_back(static_cast<float>(cornerTangent[2]));
                        result->tangents.push_back(static_cast<float>(cornerTangent[3]));
                    }
                    if (hasJoints) {
                        const std::array<int, 4>& joints = mesh.joints->at(vertexIndex);
                        const std::array<double, 4>& weights = mesh.weights->at(vertexIndex);
                        for (int s = 0; s < 4; ++s) {
                            const int joint = joints[static_cast<size_t>(s)];
                            result->joints.push_back(static_cast<uint16_t>(joint < 0 ? 0 : std::min(joint, 65535)));
                            result->weights.push_back(static_cast<float>(std::max(0.0, weights[static_cast<size_t>(s)])));
                        }
                    }
                    if (colorComponents > 0) {
                        const std::array<float, 4>& rgba = mesh.vertexColors->at(vertexIndex);
                        for (size_t c = 0; c < colorComponents; ++c) {
                            const float v = std::isfinite(rgba[c]) ? std::max(0.0f, std::min(1.0f, rgba[c])) : 0.0f;
                            result->colors.push_back(v);
                        }
                    }
                    if (hasMorphTargets) {
                        for (size_t t = 0; t < mesh.morphTargets->size(); ++t) {
                            const GltfMorphTarget& morph = mesh.morphTargets->at(t);
                            AutoRemesher::Vector3 dp(0.0, 0.0, 0.0);
                            if (vertexIndex < morph.positionDeltas.size())
                                dp = morph.positionDeltas[vertexIndex];
                            result->morphPositions[t].push_back(std::isfinite(dp.x()) ? static_cast<float>(dp.x()) : 0.0f);
                            result->morphPositions[t].push_back(std::isfinite(dp.y()) ? static_cast<float>(dp.y()) : 0.0f);
                            result->morphPositions[t].push_back(std::isfinite(dp.z()) ? static_cast<float>(dp.z()) : 0.0f);
                            if (morph.normalDeltas.size() == vertices.size()) {
                                const AutoRemesher::Vector3& dn = morph.normalDeltas[vertexIndex];
                                result->morphNormals[t].push_back(std::isfinite(dn.x()) ? static_cast<float>(dn.x()) : 0.0f);
                                result->morphNormals[t].push_back(std::isfinite(dn.y()) ? static_cast<float>(dn.y()) : 0.0f);
                                result->morphNormals[t].push_back(std::isfinite(dn.z()) ? static_cast<float>(dn.z()) : 0.0f);
                            }
                        }
                    }
                }
                corners.push_back(index);
                result->faceCorners.push_back(index);
            }
            result->faceSizes.push_back(static_cast<uint32_t>(face.size()));
            std::vector<uint32_t>& bucket = result->indicesByMaterial[material];
            for (size_t k = 1; k + 1 < corners.size(); ++k) {
                // A face whose two corners welded together has no area in the
                // exported triangle; emitting it would be a validator warning.
                if (corners[0] == corners[k] || corners[k] == corners[k + 1] || corners[0] == corners[k + 1])
                    continue;
                bucket.push_back(corners[0]);
                bucket.push_back(corners[k]);
                bucket.push_back(corners[k + 1]);
            }
        }
        if (result->uniqueVertices == 0 || result->faceSizes.empty()) {
            *error = "the mesh has no face with at least three corners";
            return false;
        }
        if (!anyUv)
            result->uvs.clear();
        // A channel covered for only some corners cannot be written: the accessor
        // count would no longer match POSITION and every reader would mis-index it.
        if (!tangentComplete)
            result->tangents.clear();
        return true;
    }

    // --------------------------------------------------------------- GPU order (M13)
    //
    // A quad mesh is welded in face order, which is the worst order a GPU can be
    // given: each face names four vertices no earlier face touched, so the
    // post-transform cache misses on almost every triangle.  Two passes fix the
    // order - vertex cache for the index buffers, vertex fetch for the vertex
    // streams - and both only permute.  AR_quads' corner list and the per-material
    // triangle buckets are remapped together with the vertices, which is what keeps
    // the polygon block equal to the face list the OBJ writer produced
    // (tools/glb_quads.py and tools/asset_preservation_gate.py compare positions,
    // not vertex ids).
    //
    // The vendored meshoptimizer is the simplifier/index-generator subset
    // (thirdparty/meshoptimizer/src holds indexgenerator.cpp and simplifier.cpp
    // only), so its optimizer translation units are not linkable here.  The two
    // passes below are the same greedy shape as meshopt_optimizeVertexCache /
    // meshopt_optimizeVertexFetchRemap: a 32-entry FIFO vertex cache, the candidate
    // triangle that hits the most resident vertices, first-use order for the vertex
    // streams.  The reorder is deterministic, so --threads cannot change the bytes.
    //
    // The two switches are environment variables rather than flags: they exist so
    // the reorder can be compared against itself, which is the only way to prove the
    // positions did not move.  Unset means "reorder".
    bool reorderDisabled(const char* name)
    {
        return nullptr != std::getenv(name);
    }

    // Copy one stream from the old vertex order to the new one.  oldToNew follows
    // the meshopt convention: an entry at or past newCount marks a vertex no face
    // names any more, and it is dropped.
    template <typename T>
    void remapVertexStream(std::vector<T>* values, size_t components, T fill,
        const std::vector<uint32_t>& oldToNew, size_t newCount)
    {
        if (0 == components || values->empty() || values->size() % components != 0)
            return;
        const size_t oldCount = values->size() / components;
        if (oldCount != oldToNew.size())
            return;
        std::vector<T> moved(newCount * components, fill);
        for (size_t vertex = 0; vertex < oldCount; ++vertex) {
            const uint32_t target = oldToNew[vertex];
            if (target >= newCount)
                continue;
            for (size_t component = 0; component < components; ++component)
                moved[target * components + component] = (*values)[vertex * components + component];
        }
        *values = std::move(moved);
    }

    // Greedy FIFO cache order for one primitive.  Emitting the triangle that hits
    // the most vertices still resident in a 32-entry cache keeps the working set
    // small; ties resolve to the earliest candidate met in cache order, so the pass
    // is a pure function of its input.
    std::vector<uint32_t> cacheOrderedIndices(const std::vector<uint32_t>& indices, size_t vertexCount)
    {
        const size_t triangleCount = indices.size() / 3;
        if (triangleCount < 2 || 0 == vertexCount)
            return indices;
        constexpr size_t cacheSize = 32;
        std::vector<std::vector<uint32_t>> byVertex(vertexCount);
        for (size_t triangle = 0; triangle < triangleCount; ++triangle) {
            for (size_t corner = 0; corner < 3; ++corner) {
                const uint32_t vertex = indices[triangle * 3 + corner];
                if (vertex < vertexCount)
                    byVertex[vertex].push_back(static_cast<uint32_t>(triangle));
            }
        }
        std::vector<char> resident(vertexCount, 0);
        std::vector<char> emitted(triangleCount, 0);
        std::deque<uint32_t> cache;
        std::vector<uint32_t> output;
        output.reserve(indices.size());
        const auto admit = [&](uint32_t vertex) {
            if (resident[vertex])
                return;
            if (cache.size() >= cacheSize) {
                resident[cache.front()] = 0;
                cache.pop_front();
            }
            cache.push_back(vertex);
            resident[vertex] = 1;
        };
        const auto emit = [&](size_t triangle) {
            for (size_t corner = 0; corner < 3; ++corner)
                admit(indices[triangle * 3 + corner]);
            for (size_t corner = 0; corner < 3; ++corner)
                output.push_back(indices[triangle * 3 + corner]);
            emitted[triangle] = 1;
        };
        size_t fallback = 0;
        emit(0);
        while (output.size() < indices.size()) {
            size_t best = static_cast<size_t>(-1);
            size_t bestHits = 0;
            for (const uint32_t vertex : cache) {
                for (const uint32_t other : byVertex[vertex]) {
                    if (emitted[other])
                        continue;
                    size_t hits = 0;
                    for (size_t corner = 0; corner < 3; ++corner)
                        hits += resident[indices[other * 3 + corner]] ? 1 : 0;
                    if (hits > bestHits) {
                        best = other;
                        bestHits = hits;
                    }
                }
            }
            if (static_cast<size_t>(-1) == best) {
                // Nothing in the cache touches an unemitted triangle: take the next
                // one in index order and let the cache refill.
                while (fallback < triangleCount && emitted[fallback])
                    ++fallback;
                if (fallback >= triangleCount)
                    break;
                best = fallback;
            }
            emit(best);
        }
        return output.size() == indices.size() ? output : indices;
    }

    void reorderIndices(WeldResult* weld)
    {
        if (reorderDisabled("AUTO_REMESH_NO_VERTEX_CACHE"))
            return;
        for (auto& bucket : weld->indicesByMaterial)
            bucket.second = cacheOrderedIndices(bucket.second, weld->uniqueVertices);
    }

    // Apply a vertex permutation to every stream the weld produced - the attributes,
    // the AR_quads corner list and the triangle buckets, which all index the same
    // welded vertex list and must move together.
    void applyVertexOrder(WeldResult* weld, const std::vector<uint32_t>& oldToNew, size_t newCount)
    {
        remapVertexStream(&weld->positions, 3, 0.0f, oldToNew, newCount);
        remapVertexStream(&weld->normals, 3, 0.0f, oldToNew, newCount);
        remapVertexStream(&weld->uvs, 2, 0.0f, oldToNew, newCount);
        remapVertexStream(&weld->tangents, 4, 0.0f, oldToNew, newCount);
        remapVertexStream(&weld->weights, 4, 0.0f, oldToNew, newCount);
        remapVertexStream(&weld->colors, weld->colorComponents, 0.0f, oldToNew, newCount);
        remapVertexStream(&weld->joints, 4, static_cast<uint16_t>(0), oldToNew, newCount);
        for (size_t target = 0; target < weld->morphPositions.size(); ++target)
            remapVertexStream(&weld->morphPositions[target], 3, 0.0f, oldToNew, newCount);
        for (size_t target = 0; target < weld->morphNormals.size(); ++target)
            remapVertexStream(&weld->morphNormals[target], 3, 0.0f, oldToNew, newCount);
        remapVertexStream(&weld->faceCorners, 1, 0u, oldToNew, newCount);
        for (auto& bucket : weld->indicesByMaterial)
            remapVertexStream(&bucket.second, 1, 0u, oldToNew, newCount);
        weld->uniqueVertices = newCount;
    }

    // First-use order over the primitive buckets, then over the corner list.  The
    // buckets come first because they carry the cache-ordered index stream, so the
    // vertex buffer ends up in the order the GPU asks for it; the corners add the
    // vertices only a skipped degenerate triangle used, which AR_quads may still
    // name.
    void reorderVertices(WeldResult* weld)
    {
        if (reorderDisabled("AUTO_REMESH_NO_VERTEX_FETCH") || 0 == weld->uniqueVertices)
            return;
        const uint32_t unseen = static_cast<uint32_t>(-1);
        std::vector<uint32_t> oldToNew(weld->uniqueVertices, unseen);
        std::vector<uint32_t> order;
        order.reserve(weld->uniqueVertices);
        const auto visit = [&](uint32_t vertex) {
            if (vertex < weld->uniqueVertices && unseen == oldToNew[vertex]) {
                oldToNew[vertex] = static_cast<uint32_t>(order.size());
                order.push_back(vertex);
            }
        };
        for (const auto& bucket : weld->indicesByMaterial) {
            for (const uint32_t index : bucket.second)
                visit(index);
        }
        for (const uint32_t corner : weld->faceCorners)
            visit(corner);
        if (order.empty() || order.size() == weld->uniqueVertices)
            return; // nothing to reorder, or already in first-use order
        applyVertexOrder(weld, oldToNew, order.size());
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

    bool keyLooksLikeTextureInfo(const std::string& key)
    {
        return key.find("Texture") != std::string::npos || key.find("texture") != std::string::npos;
    }

    void visitExtensionTextureRefs(JsonValue* node, size_t textureLimit,
        std::vector<bool>* reachable, const std::vector<int>* remap)
    {
        if (nullptr == node)
            return;
        if (node->isObject()) {
            for (auto& member : node->members) {
                if (keyLooksLikeTextureInfo(member.first) && member.second.isObject()) {
                    JsonValue* idx = member.second.find("index");
                    if (nullptr != reachable)
                        markValidIndex(idx, textureLimit, reachable);
                    if (nullptr != remap)
                        remapValidIndex(idx, *remap);
                }
                visitExtensionTextureRefs(&member.second, textureLimit, reachable, remap);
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
                    for (auto& ext : extensions->members) {
                        if (!ext.second.isObject())
                            continue;
                        JsonValue* extSource = ext.second.find("source");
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
                            for (auto& attr : attrs->members)
                                visitField(&attr.second);
                        }
                        visitField(prim.find("indices"));
                        JsonValue* targets = prim.find("targets");
                        if (nullptr != targets && targets->isArray()) {
                            for (size_t t = 0; t < targets->size(); ++t) {
                                JsonValue& target = targets->at(t);
                                if (target.isObject()) {
                                    for (auto& attr : target.members)
                                        visitField(&attr.second);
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
                    for (auto& attr : attrs->members)
                        visitField(&attr.second);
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
            for (auto& member : node->members) {
                if (insideExtensions && member.first == "bufferView") {
                    if (nullptr != reachable)
                        markValidIndex(&member.second, viewLimit, reachable);
                    if (nullptr != remap)
                        remapValidIndex(&member.second, *remap);
                }
                const bool nextInside = insideExtensions || member.first == "extensions";
                visitExtensionBufferViewRefs(&member.second, nextInside, viewLimit, reachable, remap);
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

} // namespace

void transferGltfVertexAttributes(const GltfScene& scene,
    const std::vector<AutoRemesher::Vector3>& remeshedVertices,
    const std::vector<AutoRemesher::Vector3>& remeshedNormals,
    const std::vector<std::vector<size_t>>& remeshedFaces,
    const std::vector<int>* remeshedFaceMaterials,
    const std::vector<AutoRemesher::VertexSourceHit>* existingHits,
    std::vector<std::array<float, 4>>* outColors,
    std::vector<GltfMorphTarget>* outMorphTargets)
{
    if (nullptr != outColors)
        outColors->clear();
    if (nullptr != outMorphTargets)
        outMorphTargets->clear();
    const bool needColors = nullptr != outColors && !scene.vertexColors.empty()
        && scene.vertexColors.size() == scene.vertices.size()
        && (scene.vertexColorComponents == 3 || scene.vertexColorComponents == 4);
    const bool needMorphs = nullptr != outMorphTargets && !scene.morphTargets.empty();
    if ((!needColors && !needMorphs) || remeshedVertices.empty() || scene.vertices.empty() || scene.triangles.empty())
        return;

    std::vector<AutoRemesher::VertexSourceHit> computedHits;
    const std::vector<AutoRemesher::VertexSourceHit>* hits = existingHits;
    if (nullptr == hits || hits->size() != remeshedVertices.size()) {
        std::vector<int> targetVertexMaterials;
        if (nullptr != remeshedFaceMaterials && remeshedFaceMaterials->size() == remeshedFaces.size()) {
            targetVertexMaterials.assign(remeshedVertices.size(), -1);
            for (size_t f = 0; f < remeshedFaces.size(); ++f) {
                for (const size_t v : remeshedFaces[f]) {
                    if (v < targetVertexMaterials.size() && targetVertexMaterials[v] < 0)
                        targetVertexMaterials[v] = remeshedFaceMaterials->at(f);
                }
            }
        }
        const std::vector<int>* sourceMaterials = scene.faceMaterialIds.size() == scene.triangles.size()
            ? &scene.faceMaterialIds
            : nullptr;
        AutoRemesher::SkinTransferOptions options;
        computedHits = AutoRemesher::SkinTransfer::mapVertices(scene.vertices, scene.triangles,
            sourceMaterials, remeshedVertices, remeshedNormals,
            targetVertexMaterials.empty() ? nullptr : &targetVertexMaterials, options);
        hits = &computedHits;
    }

    if (needColors) {
        outColors->assign(remeshedVertices.size(), std::array<float, 4> { { 1.0f, 1.0f, 1.0f, 1.0f } });
        for (size_t v = 0; v < remeshedVertices.size(); ++v) {
            const AutoRemesher::VertexSourceHit& hit = hits->at(v);
            if (hit.triangle >= scene.triangles.size())
                continue;
            const std::vector<size_t>& tri = scene.triangles[hit.triangle];
            if (tri.size() != 3 || tri[0] >= scene.vertexColors.size()
                || tri[1] >= scene.vertexColors.size() || tri[2] >= scene.vertexColors.size())
                continue;
            std::array<float, 4> rgba { { 0.0f, 0.0f, 0.0f, 1.0f } };
            for (size_t c = 0; c < 4; ++c) {
                const double val = hit.barycentric[0] * scene.vertexColors[tri[0]][c]
                    + hit.barycentric[1] * scene.vertexColors[tri[1]][c]
                    + hit.barycentric[2] * scene.vertexColors[tri[2]][c];
                rgba[c] = std::isfinite(val) ? static_cast<float>(std::max(0.0, std::min(1.0, val))) : 0.0f;
            }
            (*outColors)[v] = rgba;
        }
    }

    if (needMorphs) {
        outMorphTargets->resize(scene.morphTargets.size());
        for (size_t t = 0; t < scene.morphTargets.size(); ++t) {
            const GltfMorphTarget& srcMorph = scene.morphTargets[t];
            GltfMorphTarget& dstMorph = (*outMorphTargets)[t];
            dstMorph.positionDeltas.assign(remeshedVertices.size(), AutoRemesher::Vector3(0.0, 0.0, 0.0));
            const bool hasNorm = srcMorph.normalDeltas.size() == scene.vertices.size();
            if (hasNorm)
                dstMorph.normalDeltas.assign(remeshedVertices.size(), AutoRemesher::Vector3(0.0, 0.0, 0.0));
            for (size_t v = 0; v < remeshedVertices.size(); ++v) {
                const AutoRemesher::VertexSourceHit& hit = hits->at(v);
                if (hit.triangle >= scene.triangles.size())
                    continue;
                const std::vector<size_t>& tri = scene.triangles[hit.triangle];
                if (tri.size() != 3)
                    continue;
                if (tri[0] < srcMorph.positionDeltas.size() && tri[1] < srcMorph.positionDeltas.size()
                    && tri[2] < srcMorph.positionDeltas.size()) {
                    const AutoRemesher::Vector3 dp = srcMorph.positionDeltas[tri[0]] * hit.barycentric[0]
                        + srcMorph.positionDeltas[tri[1]] * hit.barycentric[1]
                        + srcMorph.positionDeltas[tri[2]] * hit.barycentric[2];
                    if (std::isfinite(dp.x()) && std::isfinite(dp.y()) && std::isfinite(dp.z()))
                        dstMorph.positionDeltas[v] = dp;
                }
                if (hasNorm && tri[0] < srcMorph.normalDeltas.size() && tri[1] < srcMorph.normalDeltas.size()
                    && tri[2] < srcMorph.normalDeltas.size()) {
                    const AutoRemesher::Vector3 dn = srcMorph.normalDeltas[tri[0]] * hit.barycentric[0]
                        + srcMorph.normalDeltas[tri[1]] * hit.barycentric[1]
                        + srcMorph.normalDeltas[tri[2]] * hit.barycentric[2];
                    if (std::isfinite(dn.x()) && std::isfinite(dn.y()) && std::isfinite(dn.z()))
                        dstMorph.normalDeltas[v] = dn;
                }
            }
        }
    }
}

bool writeGltfScene(const std::string& path, GltfScene* scene, const GltfMeshOutput& mesh, std::string* error,
    std::string* uvMode, size_t* writtenUvs)
{
    if (nullptr == scene)
        return false;
    WeldResult weld;
    if (!weldMesh(mesh, &weld, error))
        return false;
    // Both passes only permute the arrays the weld produced; the AR_quads corner
    // list moves with the vertices, so the polygon block still names the right
    // positions (see the GPU-order notes above).
    reorderVertices(&weld);
    reorderIndices(&weld);

    JsonValue& document = scene->json;
    if (nullptr == document.find("accessors"))
        document.set("accessors", JsonValue::makeArray());
    if (nullptr == document.find("bufferViews"))
        document.set("bufferViews", JsonValue::makeArray());

    const size_t positionAccessor = appendFloatAccessor(&document, &scene->bin, weld.positions, 3, "VEC3", true);
    size_t normalAccessor = static_cast<size_t>(-1);
    if (!weld.normals.empty())
        normalAccessor = appendFloatAccessor(&document, &scene->bin, weld.normals, 3, "VEC3", false);
    size_t uvAccessor = static_cast<size_t>(-1);
    if (!weld.uvs.empty())
        uvAccessor = appendFloatAccessor(&document, &scene->bin, weld.uvs, 2, "VEC2", false);
    size_t tangentAccessor = static_cast<size_t>(-1);
    if (!weld.tangents.empty())
        tangentAccessor = appendFloatAccessor(&document, &scene->bin, weld.tangents, 4, "VEC4", false);
    size_t jointsAccessor = static_cast<size_t>(-1);
    size_t weightsAccessor = static_cast<size_t>(-1);
    const bool exportSkin = !weld.joints.empty() && !weld.weights.empty() && scene->skinIndex >= 0;
    if (exportSkin) {
        jointsAccessor = appendJointAccessor(&document, &scene->bin, weld.joints);
        weightsAccessor = appendFloatAccessor(&document, &scene->bin, weld.weights, 4, "VEC4", false);
    }
    size_t colorAccessor = static_cast<size_t>(-1);
    if (!weld.colors.empty() && (weld.colorComponents == 3 || weld.colorComponents == 4)) {
        colorAccessor = appendFloatAccessor(&document, &scene->bin, weld.colors, weld.colorComponents,
            weld.colorComponents == 3 ? "VEC3" : "VEC4", false);
    }
    std::vector<size_t> morphPosAccessors;
    std::vector<size_t> morphNormAccessors;
    for (size_t t = 0; t < weld.morphPositions.size(); ++t) {
        morphPosAccessors.push_back(appendFloatAccessor(&document, &scene->bin, weld.morphPositions[t], 3, "VEC3", true));
        if (t < weld.morphNormals.size() && weld.morphNormals[t].size() == weld.uniqueVertices * 3)
            morphNormAccessors.push_back(appendFloatAccessor(&document, &scene->bin, weld.morphNormals[t], 3, "VEC3", false));
        else
            morphNormAccessors.push_back(static_cast<size_t>(-1));
    }

    std::map<int, size_t> indexAccessors;
    for (const auto& entry : weld.indicesByMaterial)
        indexAccessors[entry.first] = appendUint32Accessor(&document, &scene->bin, entry.second, "SCALAR", true);
    const size_t faceSizesAccessor = appendUint32Accessor(&document, &scene->bin, weld.faceSizes, "SCALAR", false);
    const size_t faceCornersAccessor = appendUint32Accessor(&document, &scene->bin, weld.faceCorners, "SCALAR", false);

    // Material slots: keep the ones the document already carries, and add the
    // placeholder entries an OBJ material table needs.
    const std::vector<std::string>* names = mesh.materialNames;
    size_t neededMaterials = nullptr != names ? names->size() : 0;
    for (const auto& entry : weld.indicesByMaterial) {
        if (entry.first >= 0)
            neededMaterials = std::max(neededMaterials, static_cast<size_t>(entry.first) + 1);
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
    for (const auto& entry : weld.indicesByMaterial) {
        if (entry.second.empty())
            continue;
        triangleCount += entry.second.size() / 3;
        JsonValue primitive = JsonValue::makeObject();
        JsonValue attributes = JsonValue::makeObject();
        attributes.set("POSITION", JsonValue::makeInt(static_cast<long long>(positionAccessor)));
        if (normalAccessor != static_cast<size_t>(-1))
            attributes.set("NORMAL", JsonValue::makeInt(static_cast<long long>(normalAccessor)));
        if (uvAccessor != static_cast<size_t>(-1))
            attributes.set("TEXCOORD_0", JsonValue::makeInt(static_cast<long long>(uvAccessor)));
        if (tangentAccessor != static_cast<size_t>(-1))
            attributes.set("TANGENT", JsonValue::makeInt(static_cast<long long>(tangentAccessor)));
        if (exportSkin) {
            attributes.set("JOINTS_0", JsonValue::makeInt(static_cast<long long>(jointsAccessor)));
            attributes.set("WEIGHTS_0", JsonValue::makeInt(static_cast<long long>(weightsAccessor)));
        }
        if (colorAccessor != static_cast<size_t>(-1))
            attributes.set("COLOR_0", JsonValue::makeInt(static_cast<long long>(colorAccessor)));
        primitive.set("attributes", std::move(attributes));
        if (!morphPosAccessors.empty()) {
            JsonValue targets = JsonValue::makeArray();
            for (size_t t = 0; t < morphPosAccessors.size(); ++t) {
                JsonValue targetObj = JsonValue::makeObject();
                targetObj.set("POSITION", JsonValue::makeInt(static_cast<long long>(morphPosAccessors[t])));
                if (morphNormAccessors[t] != static_cast<size_t>(-1))
                    targetObj.set("NORMAL", JsonValue::makeInt(static_cast<long long>(morphNormAccessors[t])));
                targets.push(std::move(targetObj));
            }
            primitive.set("targets", std::move(targets));
        }
        primitive.set("indices", JsonValue::makeInt(static_cast<long long>(indexAccessors[entry.first])));
        primitive.set("mode", JsonValue::makeInt(4));
        if (entry.first >= 0)
            primitive.set("material", JsonValue::makeInt(entry.first));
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

    if (nullptr != mesh.bakedTextures && !mesh.bakedTextures->empty()) {
        JsonValue* materials = document.find("materials");
        if (nullptr == materials || !materials->isArray())
            materials = &document.set("materials", JsonValue::makeArray());
        JsonValue* images = document.find("images");
        if (nullptr == images || !images->isArray())
            images = &document.set("images", JsonValue::makeArray());
        JsonValue* textures = document.find("textures");
        if (nullptr == textures || !textures->isArray())
            textures = &document.set("textures", JsonValue::makeArray());
        JsonValue* samplers = document.find("samplers");
        if (nullptr == samplers || !samplers->isArray())
            samplers = &document.set("samplers", JsonValue::makeArray());
        if (samplers->size() == 0) {
            JsonValue sampler = JsonValue::makeObject();
            sampler.set("magFilter", JsonValue::makeInt(9729)); // LINEAR
            sampler.set("minFilter", JsonValue::makeInt(9987)); // LINEAR_MIPMAP_LINEAR
            sampler.set("wrapS", JsonValue::makeInt(10497)); // REPEAT
            sampler.set("wrapT", JsonValue::makeInt(10497));
            samplers->push(std::move(sampler));
        }
        for (const GltfMeshOutput::BakedTexture& baked : *mesh.bakedTextures) {
            if (baked.png.empty() || baked.material < 0)
                continue;
            while (materials->size() <= static_cast<size_t>(baked.material)) {
                JsonValue material = JsonValue::makeObject();
                material.set("name", JsonValue::makeString("material_" + std::to_string(materials->size())));
                materials->push(std::move(material));
            }
            const size_t view = appendBufferView(&document, &scene->bin,
                baked.png.data(), baked.png.size(), 0);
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
            } else
                pbr->set("baseColorTexture", std::move(reference));
        }
    }

    compactGltfBinary(&document, &scene->bin);

    while (scene->bin.size() % 4 != 0)
        scene->bin.push_back(0);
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
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        *error = "failed to write " + displayPath(path);
        return false;
    }
    const auto putUint32 = [&file](uint32_t value) {
        uint8_t bytes[4] = { static_cast<uint8_t>(value & 0xff), static_cast<uint8_t>((value >> 8) & 0xff),
            static_cast<uint8_t>((value >> 16) & 0xff), static_cast<uint8_t>((value >> 24) & 0xff) };
        fwrite(bytes, 1, 4, file);
    };
    fwrite("glTF", 1, 4, file);
    putUint32(2);
    putUint32(static_cast<uint32_t>(totalLength));
    putUint32(static_cast<uint32_t>(jsonText.size()));
    putUint32(0x4e4f534a);
    fwrite(jsonText.data(), 1, jsonText.size(), file);
    putUint32(static_cast<uint32_t>(scene->bin.size()));
    putUint32(0x004e4942);
    if (!scene->bin.empty())
        fwrite(scene->bin.data(), 1, scene->bin.size(), file);
    const bool writeOk = 0 == ferror(file);
    fclose(file);
    if (!writeOk) {
        *error = "failed to write " + displayPath(path);
        remove(temporaryPath.c_str());
        return false;
    }
    if (!replaceFile(temporaryPath, path)) {
        *error = "failed to replace " + displayPath(path);
        return false;
    }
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
