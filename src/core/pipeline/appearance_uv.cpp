/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the Software), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED AS IS, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */

#include <AutoRemesher/UvCharts>
#include <AutoRemesher/UvUnwrap>
#include <core/base/environment.h>
#include <core/pipeline/appearance_uv.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace AutoRemesher::detail {

namespace {

    struct UvFingerprint {
        uint64_t value = 1469598103934665603ull;

        void addU64(uint64_t operand)
        {
            const auto* bytes = reinterpret_cast<const unsigned char*>(&operand);
            for (size_t i = 0; i < sizeof(operand); ++i) {
                value ^= bytes[i];
                value *= 1099511628211ull;
            }
        }

        void addSize(size_t operand)
        {
            addU64(static_cast<uint64_t>(operand));
        }

        void addDouble(double operand)
        {
            static_assert(sizeof(uint64_t) == sizeof(operand));
            static_assert(std::is_trivially_copyable_v<double>);
            addU64(std::bit_cast<uint64_t>(operand));
        }

        void addUv(const Vector2& uv)
        {
            addDouble(uv.x());
            addDouble(uv.y());
        }
    };

    void normalizeChannels(std::vector<std::vector<Vector2>>& faceUvs,
        std::vector<Vector2>& vertexUvs)
    {
        bool haveUv = false;
        double minU = 0.0;
        double maxU = 0.0;
        double minV = 0.0;
        double maxV = 0.0;
        const auto consider = [&](const Vector2& uv) {
            minU = haveUv ? std::min(minU, uv.x()) : uv.x();
            maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
            minV = haveUv ? std::min(minV, uv.y()) : uv.y();
            maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
            haveUv = true;
        };
        for (const auto& uv : vertexUvs)
            consider(uv);
        for (const auto& faceUv : faceUvs)
            for (const auto& uv : faceUv)
                consider(uv);
        const double extent = haveUv ? std::max(maxU - minU, maxV - minV) : 0.0;
        if (extent > 0.0) {
            const auto normalize = [&](Vector2* uv) {
                uv->setX((uv->x() - minU) / extent);
                uv->setY((uv->y() - minV) / extent);
            };
            for (auto& uv : vertexUvs)
                normalize(&uv);
            for (auto& faceUv : faceUvs)
                for (auto& uv : faceUv)
                    normalize(&uv);
        }
    }

    uint64_t layoutFingerprint(const AppearanceUvSettings& settings, const AppearanceUvLayout& layout)
    {
        UvFingerprint fingerprint;
        fingerprint.addU64(settings.exportUvs ? 1 : 0);
        fingerprint.addU64(settings.uvPacking ? 1 : 0);
        fingerprint.addDouble(settings.uvPackMargin.value_or(-1.0));
        fingerprint.addSize(settings.uvPackItemFaces);
        fingerprint.addSize(settings.uvPackRepairAttempts);
        fingerprint.addU64(settings.uvSplitSelfOverlap ? 1 : 0);
        fingerprint.addDouble(settings.uvOverlapTarget);
        fingerprint.addDouble(settings.uvPaddingPixels);
        fingerprint.addSize(settings.bakeResolution);
        fingerprint.addU64(settings.uvPackByMaterial ? 1 : 0);
        const auto& quads = *layout.quads;
        fingerprint.addSize(quads.size());
        for (const auto& quad : quads) {
            fingerprint.addSize(quad.size());
            for (const size_t corner : quad)
                fingerprint.addSize(corner);
        }
        const auto& faceUvs = *layout.faceUvs;
        fingerprint.addSize(faceUvs.size());
        for (const auto& faceUv : faceUvs) {
            fingerprint.addSize(faceUv.size());
            for (const auto& uv : faceUv)
                fingerprint.addUv(uv);
        }
        const auto& vertexUvs = *layout.vertexUvs;
        fingerprint.addSize(vertexUvs.size());
        for (const auto& uv : vertexUvs)
            fingerprint.addUv(uv);
        const auto& faceCharts = *layout.faceCharts;
        fingerprint.addSize(faceCharts.size());
        for (const int chart : faceCharts)
            fingerprint.addU64(static_cast<uint64_t>(static_cast<int64_t>(chart)));
        const auto& faceMaterials = *layout.faceMaterials;
        fingerprint.addSize(faceMaterials.size());
        for (const int material : faceMaterials)
            fingerprint.addU64(static_cast<uint64_t>(static_cast<int64_t>(material)));
        return fingerprint.value;
    }

} // namespace

AppearanceUv::AppearanceUv(const AppearanceUvSettings& settings, const AppearanceUvLayout& layout)
    : m_settings(settings)
    , m_layout(layout)
{
}

AppearanceUvIsland AppearanceUv::unwrapIsland(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& quads,
    const std::vector<int>* faceMaterials) const
{
    AppearanceUvIsland island;
    if (!m_settings.exportUvs || environmentPresent(EnvironmentVariable::LegacyUv))
        return island;

    std::vector<Vector2> decoupledVertexUvs;
    const bool ok = unwrapAppearanceUvs(vertices, quads, m_settings.sharpEdgeDegrees,
                        &island.faceUvs, &decoupledVertexUvs, faceMaterials,
                        &island.charts, m_settings.uvRelaxIterations)
        && island.faceUvs.size() == quads.size()
        && island.charts.size() == quads.size();
    if (!ok)
        return AppearanceUvIsland();

    island.valid = true;
    if (m_settings.uvPacking && decoupledVertexUvs.size() == vertices.size()) {
        island.vertexUvs = std::move(decoupledVertexUvs);
        island.hasDecoupledVertexUvs = true;
    }
    return island;
}

void AppearanceUv::placeIslandStripe(std::vector<std::vector<Vector2>>& faceUvs, bool includeFaceUvs,
    std::vector<Vector2>& vertexUvs, bool includeVertexUvs,
    double* uvCursor) const
{
    double minU = 0.0;
    double maxU = 0.0;
    double minV = 0.0;
    double maxV = 0.0;
    bool haveUv = false;
    const auto consider = [&](const Vector2& uv) {
        minU = haveUv ? std::min(minU, uv.x()) : uv.x();
        maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
        minV = haveUv ? std::min(minV, uv.y()) : uv.y();
        maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
        haveUv = true;
    };
    if (includeVertexUvs) {
        for (const auto& uv : vertexUvs)
            consider(uv);
    }
    if (includeFaceUvs) {
        for (const auto& faceUv : faceUvs)
            for (const auto& uv : faceUv)
                consider(uv);
    }
    double shiftU = 0.0;
    double shiftV = 0.0;
    if (haveUv) {
        shiftU = *uvCursor - minU;
        shiftV = -minV;
        *uvCursor += (maxU - minU) * 1.1 + 1e-6;
    }
    if (includeVertexUvs) {
        for (auto& uv : vertexUvs) {
            uv.setX(uv.x() + shiftU);
            uv.setY(uv.y() + shiftV);
        }
    }
    if (includeFaceUvs) {
        for (auto& faceUv : faceUvs) {
            for (auto& uv : faceUv) {
                uv.setX(uv.x() + shiftU);
                uv.setY(uv.y() + shiftV);
            }
        }
    }
}

void AppearanceUv::finish(const std::vector<Vector3>& vertices,
    bool unwrapMissing,
    bool normalizeExisting) const
{
    auto& result = m_layout;
    const auto& quads = *result.quads;
    auto& faceUvs = *result.faceUvs;
    auto& vertexUvs = *result.vertexUvs;
    bool normaliseNow = normalizeExisting;
    if (unwrapMissing && m_settings.exportUvs && faceUvs.empty()) {
        std::vector<Vector2> decoupledVertexUvs;
        result.faceCharts->clear();
        const std::vector<int>* faceMaterials = result.faceMaterials->size() == quads.size()
            ? result.faceMaterials
            : nullptr;
        if (unwrapAppearanceUvs(vertices, quads, m_settings.sharpEdgeDegrees,
                &faceUvs, &decoupledVertexUvs, faceMaterials,
                result.faceCharts, m_settings.uvRelaxIterations)
            && faceUvs.size() == quads.size()) {
            if (m_settings.uvPacking && decoupledVertexUvs.size() == vertices.size())
                vertexUvs = std::move(decoupledVertexUvs);
            normaliseNow = true;
        }
    } else if (normalizeExisting && *result.packedValid && result.packResult->packedCharts > 0
        && *result.packedFingerprint == layoutFingerprint(m_settings, result)) {
        // Normalizing a packed atlas would remove its margin and trigger a
        // different pack on every call. A skipped pack also caches a fingerprint,
        // but must not suppress the first requested normalization.
        return;
    }
    if (normaliseNow)
        normalizeChannels(faceUvs, vertexUvs);
    packIfChanged();
}

void AppearanceUv::pack() const
{
    packIfChanged();
}

void AppearanceUv::packIfChanged() const
{
    auto& result = *m_layout.packResult;
    bool& packedValid = *m_layout.packedValid;
    unsigned long long& packedFingerprint = *m_layout.packedFingerprint;

    const uint64_t fingerprint = layoutFingerprint(m_settings, m_layout);
    if (packedValid && packedFingerprint == fingerprint)
        return;

    result = UvPackResult();
    const auto& quads = *m_layout.quads;
    auto& faceUvs = *m_layout.faceUvs;
    auto& vertexUvs = *m_layout.vertexUvs;
    const auto& faceCharts = *m_layout.faceCharts;
    const auto& faceMaterials = *m_layout.faceMaterials;
    if (m_settings.exportUvs && m_settings.uvPacking && !faceUvs.empty()) {
        const double margin = m_settings.uvPackMargin.value_or(-1.0);
        const std::vector<int>* charts = faceCharts.size() == quads.size()
            ? &faceCharts
            : nullptr;
        const std::vector<int>* materials = (m_settings.uvPackByMaterial
                                                && faceMaterials.size() == quads.size())
            ? &faceMaterials
            : nullptr;
        result = packUvCharts(quads, &faceUvs,
            &vertexUvs, margin,
            m_settings.uvPackItemFaces, m_settings.uvPackRepairAttempts,
            m_settings.uvSplitSelfOverlap, m_settings.uvOverlapTarget, charts,
            m_settings.uvPaddingPixels, m_settings.bakeResolution, materials, nullptr != materials);
    }

    // Packing mutates the channels, so fingerprint the layout that was actually
    // returned.  A repeat call with the same mesh, uvs and settings then skips
    // packing; a mirror or any other layout change has a new fingerprint.
    packedFingerprint = layoutFingerprint(m_settings, m_layout);
    packedValid = true;
}

} // namespace AutoRemesher::detail
