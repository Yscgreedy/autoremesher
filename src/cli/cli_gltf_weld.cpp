#include "cli_gltf_weld.h"

#include <core/base/environment.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <meshoptimizer.h>
#include <unordered_map>
#include <utility>

namespace cli {

namespace {

    int32_t quantizeNormal(double value)
    {
        return static_cast<int32_t>(std::llround(value * 100000.0));
    }

    int64_t quantizeUv(double value)
    {
        return static_cast<int64_t>(std::llround(value * 1000000.0));
    }

    struct GltfWeldKey {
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

        bool operator==(const GltfWeldKey& other) const
        {
            return vertex == other.vertex && nx == other.nx && ny == other.ny && nz == other.nz
                && u == other.u && v == other.v && material == other.material
                && tx == other.tx && ty == other.ty && tz == other.tz && tangentW == other.tangentW;
        }
    };

    struct GltfWeldKeyHash {
        size_t operator()(const GltfWeldKey& key) const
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

    bool weldMeshImpl(const GltfMeshOutput& mesh, GltfWeldResult* result, std::string* error)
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
        bool hasFaceCornerNormals = nullptr != mesh.faceCornerNormals && mesh.faceCornerNormals->size() == faces.size();
        if (hasFaceCornerNormals) {
            for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
                if (faces[faceIndex].size() >= 3 && mesh.faceCornerNormals->at(faceIndex).size() != faces[faceIndex].size()) {
                    hasFaceCornerNormals = false;
                    break;
                }
            }
        }
        const bool hasAnyNormals = hasNormals || hasFaceCornerNormals;
        const bool hasVertexTangents = nullptr != mesh.tangents && mesh.tangents->size() == vertices.size();
        const bool hasFaceTangents = nullptr != mesh.faceTangents && mesh.faceTangents->size() == faces.size();
        const bool hasTangents = hasVertexTangents || hasFaceTangents;
        const bool hasJoints = nullptr != mesh.joints && nullptr != mesh.weights
            && mesh.joints->size() == vertices.size() && mesh.weights->size() == vertices.size();
        // The second influence set is written only when it is complete: glTF reads
        // JOINTS_1 as the continuation of JOINTS_0 on the same vertex, so a
        // partial array would bind the wrong bones rather than fewer of them.
        const bool hasJoints2 = hasJoints && nullptr != mesh.joints2 && nullptr != mesh.weights2
            && mesh.joints2->size() == vertices.size() && mesh.weights2->size() == vertices.size();
        const bool hasUv1 = nullptr != mesh.vertexUvs1 && mesh.vertexUvs1->size() == vertices.size();
        bool customComplete = nullptr != mesh.customAttributes && !mesh.customAttributes->empty();
        if (customComplete) {
            for (const GltfCustomAttribute& attribute : *mesh.customAttributes) {
                if (attribute.components < 1 || attribute.components > 4
                    || attribute.values.size() != vertices.size() * attribute.components) {
                    customComplete = false;
                    break;
                }
            }
        }
        const size_t colorComponents = (nullptr != mesh.vertexColors && mesh.vertexColors->size() == vertices.size()
                                           && (mesh.vertexColorComponents == 3 || mesh.vertexColorComponents == 4))
            ? mesh.vertexColorComponents
            : 0;
        result->colorComponents = colorComponents;
        const bool hasMorphTargets = nullptr != mesh.morphTargets && !mesh.morphTargets->empty();
        if (hasMorphTargets) {
            result->morphPositions.resize(mesh.morphTargets->size());
            result->morphNormals.resize(mesh.morphTargets->size());
            result->morphTangents.resize(mesh.morphTargets->size());
        }
        if (customComplete)
            result->customValues.resize(mesh.customAttributes->size());
        bool anyUv = false;
        bool tangentComplete = true;
        std::unordered_map<GltfWeldKey, uint32_t, GltfWeldKeyHash> unique;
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
                GltfWeldKey key;
                key.vertex = static_cast<uint32_t>(vertexIndex);
                key.material = material;
                const AutoRemesher::Vector3* cornerNormal = nullptr;
                if (hasFaceCornerNormals && mesh.faceCornerNormals->at(faceIndex).size() == face.size())
                    cornerNormal = &mesh.faceCornerNormals->at(faceIndex)[corner];
                if (hasAnyNormals) {
                    const AutoRemesher::Vector3& normal = cornerNormal
                        ? *cornerNormal
                        : mesh.normals->at(vertexIndex);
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
                    if (hasAnyNormals) {
                        const AutoRemesher::Vector3& normal = cornerNormal
                            ? *cornerNormal
                            : mesh.normals->at(vertexIndex);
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
                        if (hasJoints2) {
                            // Slots five to eight.  An unused slot keeps joint 0 and
                            // weight 0, like the first set: glTF requires the joint
                            // index to stay in range even when its weight is zero.
                            const std::array<int, 4>& joints2 = mesh.joints2->at(vertexIndex);
                            const std::array<double, 4>& weights2 = mesh.weights2->at(vertexIndex);
                            for (int s = 0; s < 4; ++s) {
                                const int joint = joints2[static_cast<size_t>(s)];
                                result->joints2.push_back(static_cast<uint16_t>(joint < 0 ? 0 : std::min(joint, 65535)));
                                result->weights2.push_back(static_cast<float>(std::max(0.0, weights2[static_cast<size_t>(s)])));
                            }
                        }
                    }
                    if (hasUv1) {
                        const std::array<float, 2>& uv1 = mesh.vertexUvs1->at(vertexIndex);
                        result->uvs1.push_back(std::isfinite(uv1[0]) ? uv1[0] : 0.0f);
                        result->uvs1.push_back(std::isfinite(uv1[1]) ? uv1[1] : 0.0f);
                    }
                    if (customComplete) {
                        for (size_t a = 0; a < mesh.customAttributes->size(); ++a) {
                            const GltfCustomAttribute& attribute = mesh.customAttributes->at(a);
                            for (size_t c = 0; c < attribute.components; ++c) {
                                const float value = attribute.values[vertexIndex * attribute.components + c];
                                result->customValues[a].push_back(std::isfinite(value) ? value : 0.0f);
                            }
                        }
                    }
                    if (colorComponents > 0) {
                        const std::array<float, 4>& rgba = mesh.vertexColors->at(vertexIndex);
                        for (size_t c = 0; c < colorComponents; ++c) {
                            const float v = std::isfinite(rgba[c]) ? std::clamp(rgba[c], 0.0f, 1.0f) : 0.0f;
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
                            // A TANGENT target is VEC4 on disk; only xyz is a delta,
                            // so the stream written back is xyz and the writer fills
                            // w from the base TANGENT (see writeGltfScene).
                            if (morph.tangentDeltas.size() == vertices.size()) {
                                const AutoRemesher::Vector3& dt = morph.tangentDeltas[vertexIndex];
                                result->morphTangents[t].push_back(std::isfinite(dt.x()) ? static_cast<float>(dt.x()) : 0.0f);
                                result->morphTangents[t].push_back(std::isfinite(dt.y()) ? static_cast<float>(dt.y()) : 0.0f);
                                result->morphTangents[t].push_back(std::isfinite(dt.z()) ? static_cast<float>(dt.z()) : 0.0f);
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
    // post-transform cache misses on almost every triangle.  Two meshoptimizer
    // passes fix the order - meshopt_optimizeVertexCache for the index buffers,
    // meshopt_optimizeVertexFetchRemap for the vertex streams - and both only
    // permute.  AR_quads' corner list and the per-material triangle buckets are
    // remapped with the vertices, so the polygon block still names the same
    // positions; tools/gates/gen_asset_fixture.py compares those positions face by
    // face with the pass off and on, and both tools/glb_quads.py and
    // tools/asset_preservation_gate.py check triangle/quad corner positions against
    // POSITION so an un-remapped index or corner buffer fails the gate.
    //
    // The vendored copy carries both optimizer translation units at the same 1.2
    // version as the rest of the library (thirdparty/meshoptimizer/src), so the
    // export path uses the upstream passes and adds no dependency.  The two switches
    // are registered test-only environment variables rather than flags: they exist
    // so the reorder can be compared against itself, which is the only way to prove
    // the positions did not move.  Unset means "reorder".

    // Copy one per-vertex stream into the new vertex order.  `vertexCount` is the
    // number of vertices the stream is indexed by, which the caller knows; deriving it
    // from the element count instead is how a 4-corners-per-face buffer first got
    // mistaken for a vertex buffer and silently skipped.
    template <typename T>
    void remapVertexStream(std::vector<T>* values, size_t components, T fill, size_t vertexCount,
        const std::vector<uint32_t>& oldToNew, size_t newCount)
    {
        if (0 == components || 0 == vertexCount || values->empty() || vertexCount != oldToNew.size())
            return;
        if (values->size() != vertexCount * components)
            return; // not that stream: leave it untouched instead of mis-indexing it
        std::vector<T> moved(newCount * components, fill);
        for (size_t vertex = 0; vertex < vertexCount; ++vertex) {
            const uint32_t target = oldToNew[vertex];
            if (target >= newCount)
                continue;
            for (size_t component = 0; component < components; ++component)
                moved[target * components + component] = (*values)[vertex * components + component];
        }
        *values = std::move(moved);
    }

    // Rewrite an index list (AR_quads' corners, a primitive's triangle bucket) with the
    // same permutation.  These are vertex ids, not vertex records: they have no
    // component count and their length says nothing about the vertex count, so they
    // must not go through the stream helper above.
    void remapIndexList(std::vector<uint32_t>* indices, const std::vector<uint32_t>& oldToNew, size_t newCount)
    {
        if (oldToNew.empty())
            return;
        for (const uint32_t index : *indices) {
            if (index >= oldToNew.size())
                return; // names a vertex outside the weld: leave the list untouched
        }
        for (uint32_t& index : *indices) {
            const uint32_t target = oldToNew[index];
            if (target < newCount)
                index = target;
        }
    }

    // Apply one vertex permutation to everything the weld produced: the per-vertex
    // streams and both index lists (the corner list and the triangle buckets), which
    // all name the same welded vertices and have to move together.
    void applyVertexOrder(GltfWeldResult* weld, const std::vector<uint32_t>& oldToNew, size_t newCount)
    {
        const size_t vertexCount = oldToNew.size();
        remapVertexStream(&weld->positions, 3, 0.0f, vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->normals, 3, 0.0f, vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->uvs, 2, 0.0f, vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->uvs1, 2, 0.0f, vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->tangents, 4, 0.0f, vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->weights, 4, 0.0f, vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->weights2, 4, 0.0f, vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->colors, weld->colorComponents, 0.0f, vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->joints, 4, static_cast<uint16_t>(0), vertexCount, oldToNew, newCount);
        remapVertexStream(&weld->joints2, 4, static_cast<uint16_t>(0), vertexCount, oldToNew, newCount);
        for (size_t target = 0; target < weld->morphPositions.size(); ++target)
            remapVertexStream(&weld->morphPositions[target], 3, 0.0f, vertexCount, oldToNew, newCount);
        for (size_t target = 0; target < weld->morphNormals.size(); ++target)
            remapVertexStream(&weld->morphNormals[target], 3, 0.0f, vertexCount, oldToNew, newCount);
        for (size_t target = 0; target < weld->morphTangents.size(); ++target)
            remapVertexStream(&weld->morphTangents[target], 3, 0.0f, vertexCount, oldToNew, newCount);
        // One component count per custom attribute, which is why the stream
        // helper takes it: a VEC3 mask and a scalar mask cannot share a guess.
        for (size_t index = 0; index < weld->customValues.size(); ++index) {
            const size_t components = 0 == vertexCount ? 0 : weld->customValues[index].size() / vertexCount;
            remapVertexStream(&weld->customValues[index], components, 0.0f, vertexCount, oldToNew, newCount);
        }
        remapIndexList(&weld->faceCorners, oldToNew, newCount);
        for (auto& [matId, indices] : weld->indicesByMaterial) {
            (void)matId;
            remapIndexList(&indices, oldToNew, newCount);
        }
        weld->uniqueVertices = newCount;
    }

    // Per primitive, because the primitives of one mesh share a vertex buffer: the
    // cache pass may only change an index order, never the vertex list.
    void reorderIndicesImpl(GltfWeldResult* weld)
    {
        if (AutoRemesher::environmentPresent(AutoRemesher::EnvironmentVariable::NoVertexCache))
            return;
        std::vector<uint32_t> optimized;
        for (auto& [matId, indices] : weld->indicesByMaterial) {
            (void)matId;
            if (indices.size() < 3)
                continue;
            optimized.resize(indices.size());
            meshopt_optimizeVertexCache(optimized.data(), indices.data(), indices.size(), weld->uniqueVertices);
            indices = optimized;
        }
    }

    // The fetch pass must see the index stream the primitives will actually carry,
    // which is why it runs after the cache pass: over the unoptimised stream the weld
    // order already *is* first-use order, so the pass would be a no-op.  The AR_quads
    // corner list is appended because it may name a vertex only a skipped degenerate
    // triangle used, and dropping that vertex would leave the polygon block pointing
    // past POSITION.
    void reorderVerticesImpl(GltfWeldResult* weld)
    {
        if (AutoRemesher::environmentPresent(AutoRemesher::EnvironmentVariable::NoVertexFetch) || 0 == weld->uniqueVertices)
            return;
        std::vector<uint32_t> stream;
        stream.reserve(weld->faceCorners.size());
        for (const auto& [matId, indices] : weld->indicesByMaterial) {
            (void)matId;
            stream.insert(stream.end(), indices.begin(), indices.end());
        }
        stream.insert(stream.end(), weld->faceCorners.begin(), weld->faceCorners.end());
        if (stream.empty())
            return;
        std::vector<uint32_t> oldToNew(weld->uniqueVertices, 0u);
        const size_t newCount = meshopt_optimizeVertexFetchRemap(oldToNew.data(), stream.data(),
            stream.size(), weld->uniqueVertices);
        if (0 == newCount || newCount > weld->uniqueVertices)
            return;
        applyVertexOrder(weld, oldToNew, newCount);
    }

} // namespace

bool gltfWeldMesh(const GltfMeshOutput& mesh, GltfWeldResult* result, std::string* error)
{
    return weldMeshImpl(mesh, result, error);
}

void gltfReorderIndices(GltfWeldResult* weld)
{
    reorderIndicesImpl(weld);
}

void gltfReorderVertices(GltfWeldResult* weld)
{
    reorderVerticesImpl(weld);
}

} // namespace cli
