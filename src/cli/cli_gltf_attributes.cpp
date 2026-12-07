#include "cli_gltf_attributes.h"

#include <AutoRemesher/SkinTransfer>

#include <algorithm>
#include <cmath>

namespace cli {

namespace {

    // The source triangle a hit names, or nullptr when the hit is unset or the
    // triangle is not a triangle.  Every channel below starts here, so the four
    // "is this index usable" checks exist once.
    const std::vector<size_t>* hitTriangle(const AutoRemesher::VertexSourceHit& hit,
        const std::vector<std::vector<size_t>>& triangles)
    {
        if (hit.triangle >= triangles.size())
            return nullptr;
        const std::vector<size_t>& triangle = triangles[hit.triangle];
        if (triangle.size() != 3)
            return nullptr;
        return &triangle;
    }

    double barycentricValue(const double* barycentric, const double a, const double b, const double c)
    {
        return barycentric[0] * a + barycentric[1] * b + barycentric[2] * c;
    }

} // namespace

void transferGltfVertexAttributes(const GltfScene& scene,
    const std::vector<AutoRemesher::Vector3>& remeshedVertices,
    const std::vector<AutoRemesher::Vector3>& remeshedNormals,
    const std::vector<std::vector<size_t>>& remeshedFaces,
    const std::vector<int>* remeshedFaceMaterials,
    const std::vector<AutoRemesher::VertexSourceHit>* existingHits,
    bool transferTexcoord1,
    GltfTransferredAttributes* out)
{
    if (nullptr == out)
        return;
    *out = GltfTransferredAttributes {};
    const bool needColors = !scene.vertexColors.empty()
        && scene.vertexColors.size() == scene.vertices.size()
        && (scene.vertexColorComponents == 3 || scene.vertexColorComponents == 4);
    const bool needMorphs = !scene.morphTargets.empty();
    // An unrequested channel is not merely skipped: leaving vertexUvs1 empty is
    // what tells the writer not to emit TEXCOORD_1 at all.
    const bool needUv1 = transferTexcoord1
        && !scene.vertexUvs1.empty() && scene.vertexUvs1.size() == scene.vertices.size();
    const bool needCustom = !scene.customAttributes.empty()
        && scene.customAttributes.front().values.size() == scene.vertices.size() * scene.customAttributes.front().components;
    if ((!needColors && !needMorphs && !needUv1 && !needCustom)
        || remeshedVertices.empty() || scene.vertices.empty() || scene.triangles.empty())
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
        out->vertexColorComponents = scene.vertexColorComponents;
        out->vertexColors.assign(remeshedVertices.size(), std::array<float, 4> { { 1.0f, 1.0f, 1.0f, 1.0f } });
        for (size_t v = 0; v < remeshedVertices.size(); ++v) {
            const AutoRemesher::VertexSourceHit& hit = hits->at(v);
            const std::vector<size_t>* tri = hitTriangle(hit, scene.triangles);
            if (nullptr == tri || (*tri)[0] >= scene.vertexColors.size()
                || (*tri)[1] >= scene.vertexColors.size() || (*tri)[2] >= scene.vertexColors.size())
                continue;
            std::array<float, 4> rgba { { 0.0f, 0.0f, 0.0f, 1.0f } };
            for (size_t c = 0; c < 4; ++c) {
                const double val = barycentricValue(hit.barycentric,
                    scene.vertexColors[(*tri)[0]][c], scene.vertexColors[(*tri)[1]][c],
                    scene.vertexColors[(*tri)[2]][c]);
                rgba[c] = std::isfinite(val) ? static_cast<float>(std::clamp(val, 0.0, 1.0)) : 0.0f;
            }
            out->vertexColors[v] = rgba;
        }
    }

    if (needUv1) {
        out->vertexUvs1.assign(remeshedVertices.size(), std::array<float, 2> { { 0.0f, 0.0f } });
        for (size_t v = 0; v < remeshedVertices.size(); ++v) {
            const AutoRemesher::VertexSourceHit& hit = hits->at(v);
            const std::vector<size_t>* tri = hitTriangle(hit, scene.triangles);
            if (nullptr == tri || (*tri)[0] >= scene.vertexUvs1.size()
                || (*tri)[1] >= scene.vertexUvs1.size() || (*tri)[2] >= scene.vertexUvs1.size())
                continue;
            // TEXCOORD_1 is a position on a chart, so it interpolates exactly like
            // the 3D position does: three corners weighted by the barycentric
            // coordinates.  It is NOT re-unwrapped - a lightmap channel that has
            // been through a UV packer is not the same chart any more.
            for (size_t c = 0; c < 2; ++c) {
                const double val = barycentricValue(hit.barycentric,
                    scene.vertexUvs1[(*tri)[0]][c], scene.vertexUvs1[(*tri)[1]][c],
                    scene.vertexUvs1[(*tri)[2]][c]);
                out->vertexUvs1[v][c] = std::isfinite(val) ? static_cast<float>(val) : 0.0f;
            }
        }
    }

    if (needCustom) {
        out->customAttributes.resize(scene.customAttributes.size());
        for (size_t a = 0; a < scene.customAttributes.size(); ++a) {
            const GltfCustomAttribute& source = scene.customAttributes[a];
            GltfCustomAttribute& target = out->customAttributes[a];
            target.name = source.name;
            target.components = source.components;
            const bool usable = source.components >= 1 && source.components <= 4
                && source.values.size() == scene.vertices.size() * source.components;
            if (!usable)
                continue;
            target.values.assign(remeshedVertices.size() * source.components, 0.0f);
            for (size_t v = 0; v < remeshedVertices.size(); ++v) {
                const AutoRemesher::VertexSourceHit& hit = hits->at(v);
                const std::vector<size_t>* tri = hitTriangle(hit, scene.triangles);
                if (nullptr == tri)
                    continue;
                for (size_t c = 0; c < source.components; ++c) {
                    const double val = barycentricValue(hit.barycentric,
                        source.values[(*tri)[0] * source.components + c],
                        source.values[(*tri)[1] * source.components + c],
                        source.values[(*tri)[2] * source.components + c]);
                    target.values[v * source.components + c] = std::isfinite(val) ? static_cast<float>(val) : 0.0f;
                }
            }
        }
        // A block the source could not describe (a component count glTF forbids)
        // is dropped instead of written as a column of zeros.
        out->customAttributes.erase(
            std::remove_if(out->customAttributes.begin(), out->customAttributes.end(),
                [](const GltfCustomAttribute& attribute) { return attribute.values.empty(); }),
            out->customAttributes.end());
    }

    if (needMorphs) {
        out->morphTargets.resize(scene.morphTargets.size());
        for (size_t t = 0; t < scene.morphTargets.size(); ++t) {
            const GltfMorphTarget& srcMorph = scene.morphTargets[t];
            GltfMorphTarget& dstMorph = out->morphTargets[t];
            dstMorph.positionDeltas.assign(remeshedVertices.size(), AutoRemesher::Vector3(0.0, 0.0, 0.0));
            const bool hasNorm = srcMorph.normalDeltas.size() == scene.vertices.size();
            const bool hasTangent = srcMorph.tangentDeltas.size() == scene.vertices.size();
            if (hasNorm)
                dstMorph.normalDeltas.assign(remeshedVertices.size(), AutoRemesher::Vector3(0.0, 0.0, 0.0));
            if (hasTangent)
                dstMorph.tangentDeltas.assign(remeshedVertices.size(), AutoRemesher::Vector3(0.0, 0.0, 0.0));
            for (size_t v = 0; v < remeshedVertices.size(); ++v) {
                const AutoRemesher::VertexSourceHit& hit = hits->at(v);
                const std::vector<size_t>* tri = hitTriangle(hit, scene.triangles);
                if (nullptr == tri)
                    continue;
                if ((*tri)[0] < srcMorph.positionDeltas.size() && (*tri)[1] < srcMorph.positionDeltas.size()
                    && (*tri)[2] < srcMorph.positionDeltas.size()) {
                    const AutoRemesher::Vector3 dp = srcMorph.positionDeltas[(*tri)[0]] * hit.barycentric[0]
                        + srcMorph.positionDeltas[(*tri)[1]] * hit.barycentric[1]
                        + srcMorph.positionDeltas[(*tri)[2]] * hit.barycentric[2];
                    if (std::isfinite(dp.x()) && std::isfinite(dp.y()) && std::isfinite(dp.z()))
                        dstMorph.positionDeltas[v] = dp;
                }
                if (hasNorm && (*tri)[0] < srcMorph.normalDeltas.size() && (*tri)[1] < srcMorph.normalDeltas.size()
                    && (*tri)[2] < srcMorph.normalDeltas.size()) {
                    const AutoRemesher::Vector3 dn = srcMorph.normalDeltas[(*tri)[0]] * hit.barycentric[0]
                        + srcMorph.normalDeltas[(*tri)[1]] * hit.barycentric[1]
                        + srcMorph.normalDeltas[(*tri)[2]] * hit.barycentric[2];
                    if (std::isfinite(dn.x()) && std::isfinite(dn.y()) && std::isfinite(dn.z()))
                        dstMorph.normalDeltas[v] = dn;
                }
                if (hasTangent && (*tri)[0] < srcMorph.tangentDeltas.size() && (*tri)[1] < srcMorph.tangentDeltas.size()
                    && (*tri)[2] < srcMorph.tangentDeltas.size()) {
                    // A tangent delta is a change of direction, so it is moved like
                    // a vector - the base TANGENT keeps its own w.  Interpolating
                    // the handedness would average +1 and -1 into 0, which no
                    // consumer can read.
                    const AutoRemesher::Vector3 dt = srcMorph.tangentDeltas[(*tri)[0]] * hit.barycentric[0]
                        + srcMorph.tangentDeltas[(*tri)[1]] * hit.barycentric[1]
                        + srcMorph.tangentDeltas[(*tri)[2]] * hit.barycentric[2];
                    if (std::isfinite(dt.x()) && std::isfinite(dt.y()) && std::isfinite(dt.z()))
                        dstMorph.tangentDeltas[v] = dt;
                }
            }
        }
    }
}

} // namespace cli
